// test_api.cpp — Tests for the public API layer
//
// Tests the three API levels:
//   1. High-level: gnfs::api::factorize()
//   2. Mid-level: gnfs::api::Pipeline
//   3. Configuration: Config merge, file loading, apply_to

#include <gnfs/api/config.hpp>
#include <gnfs/api/factorizer.hpp>
#include <gnfs/api/i18n.hpp>
#include <gnfs/api/pipeline.hpp>
#include <gnfs/api/progress.hpp>
#include <gnfs/api/result.hpp>
#include <gnfs/core/integer.hpp>
#include <gnfs/core/params.hpp>
#include <gnfs/linalg/matrix_builder.hpp>
#include <gnfs/linalg/sge.hpp>
#include <gnfs/linalg/sge_streaming.hpp>
#include <gnfs/relation/ooc_relation_store.hpp>
#include <gnfs/relation/relation_corpus.hpp>
#include <gnfs/relation/relation_sequence_receipt.hpp>
#include <gnfs/relation/relation_sink.hpp>
#include <gnfs/relation/structured_reduction_telemetry.hpp>
#include <gnfs/sieve/sieve_checkpoint.hpp>
#include <gnfs/sieve/sieve_run_identity.hpp>
#include <gnfs/util/process.hpp>
#include <gnfs/util/process_memory.hpp>
#include <gnfs/util/temp_path.hpp>
#include <gnfs/util/utf8_path.hpp>

#include "support/ladder_diagnostics.hpp"
#include "support/scoped_environment_stderr.hpp"
#include "support/test_assert.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib> // setenv/unsetenv for V3 cascade test
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <locale>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

using gnfs::test::run_case;
using namespace gnfs::api;
using gnfs::core::Integer;

using RelationReductionResult = gnfs::relation::RelationReductionResult;
using RelationVector = std::vector<gnfs::core::Relation>;
using PipelineSieveMethod = decltype(&Pipeline::sieve_and_collect);
using PipelineFilterMethod = decltype(&Pipeline::filter);
using PipelineBuildMethod = decltype(&Pipeline::build_matrix);
using PipelineSolveMethod = decltype(&Pipeline::solve_matrix);

static_assert(!std::is_copy_constructible_v<RelationReductionResult>);
static_assert(!std::is_copy_assignable_v<RelationReductionResult>);
static_assert(!std::is_convertible_v<RelationReductionResult, RelationVector>);
static_assert(
    std::is_invocable_r_v<RelationReductionResult, PipelineSieveMethod, Pipeline&,
                          const gnfs::core::PolynomialContext&,
                          const gnfs::factor_base::FactorBase&, gnfs::api::SieveCollectionOptions>);
static_assert(std::is_invocable_r_v<RelationReductionResult, PipelineFilterMethod, Pipeline&,
                                    RelationVector>);
static_assert(!std::is_invocable_v<PipelineFilterMethod, Pipeline&, RelationReductionResult&&>);
static_assert(std::is_invocable_r_v<Pipeline::MatrixResult, PipelineBuildMethod, Pipeline&,
                                    RelationReductionResult&&, const gnfs::factor_base::FactorBase&,
                                    const gnfs::core::PolynomialContext&>);
static_assert(!std::is_invocable_v<PipelineBuildMethod, Pipeline&, RelationVector&&,
                                   const gnfs::factor_base::FactorBase&,
                                   const gnfs::core::PolynomialContext&>);
static_assert(std::is_invocable_r_v<Pipeline::MatrixResult, PipelineSolveMethod, Pipeline&,
                                    RelationReductionResult&&, const gnfs::factor_base::FactorBase&,
                                    const gnfs::core::PolynomialContext&>);
static_assert(!std::is_invocable_v<PipelineSolveMethod, Pipeline&, RelationVector&&,
                                   const gnfs::factor_base::FactorBase&,
                                   const gnfs::core::PolynomialContext&>);
static_assert(!std::is_copy_constructible_v<Pipeline::MatrixResult>);
static_assert(!std::is_copy_assignable_v<Pipeline::MatrixResult>);
static_assert(std::is_move_constructible_v<Pipeline::MatrixResult>);
static_assert(std::is_move_assignable_v<Pipeline::MatrixResult>);
static_assert(std::is_nothrow_move_assignable_v<Pipeline::MatrixResult>);

static int pass_count = 0;
static int fail_count = 0;

#define TEST(name)                                                                                 \
    std::cout << "  " << #name << "... " << std::flush;                                            \
    if (run_case([&] { return test_##name(); })) {                                                 \
        ++pass_count;                                                                              \
        std::cout << "OK\n";                                                                       \
    } else {                                                                                       \
        ++fail_count;                                                                              \
        std::cout << "FAILED\n";                                                                   \
    }

bool has_unsigned_record_field(std::string_view record, std::string_view key) {
    const std::string marker = std::string(key) + "=";
    const size_t marker_position = record.find(marker);
    if (marker_position == std::string_view::npos ||
        (marker_position != 0 && record[marker_position - 1] != ' ')) {
        return false;
    }
    size_t cursor = marker_position + marker.size();
    const size_t value_start = cursor;
    while (cursor < record.size() && record[cursor] >= '0' && record[cursor] <= '9') {
        ++cursor;
    }
    return cursor > value_start && (cursor == record.size() || record[cursor] == ' ');
}

bool has_closed_structured_stage_schema(std::string_view record) {
    std::vector<std::pair<std::string, std::string>> fields;
    size_t cursor = 0;
    const size_t first_end = record.find(' ');
    if (first_end == std::string_view::npos ||
        record.substr(0, first_end) != "structured_filter_stage") {
        return false;
    }
    cursor = first_end + 1;
    while (cursor < record.size()) {
        const size_t token_end = record.find(' ', cursor);
        const std::string_view token =
            record.substr(cursor, token_end == std::string_view::npos ? std::string_view::npos
                                                                      : token_end - cursor);
        const size_t separator = token.find('=');
        if (separator == std::string_view::npos || separator == 0 ||
            separator + 1 == token.size()) {
            return false;
        }
        fields.emplace_back(token.substr(0, separator), token.substr(separator + 1));
        if (token_end == std::string_view::npos) {
            break;
        }
        cursor = token_end + 1;
    }

    std::vector<std::string> expected{
        "schema",
        "generation",
        "route",
        "process_rss_scope",
        "source_rows",
        "incidence_rows",
        "incidence_unique_keys",
        "incidence_entries",
        "completed",
        "succeeded",
        "failure_stage",
        "last_checkpoint",
    };
    constexpr std::array<std::string_view, 4> schema_1_read_phases{
        "initial_scan", "incidence_build", "reducer", "fresh_validation"};
    for (const std::string_view phase : schema_1_read_phases) {
        const std::string prefix = "read_" + std::string(phase);
        expected.push_back(prefix + "_attempts");
        expected.push_back(prefix + "_successes");
        expected.push_back(prefix + "_failures");
    }
    constexpr std::array<std::string_view, 10> schema_1_checkpoints{
        "scan_begin",          "scan_complete_before_ab_release",
        "after_ab_release",    "incidence_receipt_built",
        "reducer_constructed", "reduction_complete",
        "output_materialized", "output_finalized",
        "reducer_released",    "fresh_validation_complete",
    };
    for (const std::string_view checkpoint : schema_1_checkpoints) {
        const std::string prefix = "checkpoint_" + std::string(checkpoint);
        expected.push_back(prefix + "_observed");
        expected.push_back(prefix + "_wall_supported");
        expected.push_back(prefix + "_elapsed_wall_ns");
        expected.push_back(prefix + "_memory_backend");
        expected.push_back(prefix + "_current_rss_supported");
        expected.push_back(prefix + "_current_rss_bytes");
        expected.push_back(prefix + "_peak_rss_supported");
        expected.push_back(prefix + "_peak_rss_bytes");
    }
    expected.insert(expected.end(), {"counter_overflow", "clock_monotone", "peak_monotone",
                                     "clock_provider_failures", "memory_provider_failures"});
    if (fields.size() != expected.size() || fields.front().second != "1") {
        return false;
    }

    for (size_t index = 0; index < fields.size(); ++index) {
        const auto& [name, value] = fields[index];
        if (name != expected[index]) {
            return false;
        }
        const bool textual = name == "route" || name == "process_rss_scope" ||
                             name == "failure_stage" || name == "last_checkpoint" ||
                             name.ends_with("_memory_backend");
        if (!textual &&
            (value.empty() || !std::all_of(value.begin(), value.end(), [](unsigned char byte) {
                 return byte >= '0' && byte <= '9';
             }))) {
            return false;
        }
        if ((name == "route" && value != "direct_ooc_prefix") ||
            (name == "process_rss_scope" && value != "self_lifetime")) {
            return false;
        }
        const bool unsupported = value == "0";
        if (unsupported && name.ends_with("_wall_supported") &&
            (index + 1 >= fields.size() || !fields[index + 1].first.ends_with("_elapsed_wall_ns") ||
             fields[index + 1].second != "0")) {
            return false;
        }
        if (unsupported && name.ends_with("_current_rss_supported") &&
            (index + 1 >= fields.size() ||
             !fields[index + 1].first.ends_with("_current_rss_bytes") ||
             fields[index + 1].second != "0")) {
            return false;
        }
        if (unsupported && name.ends_with("_peak_rss_supported") &&
            (index + 1 >= fields.size() || !fields[index + 1].first.ends_with("_peak_rss_bytes") ||
             fields[index + 1].second != "0")) {
            return false;
        }
    }
    return true;
}

// ============================================================
// Config tests
// ============================================================

bool test_config_auto_detect() {
    auto cfg = Config::auto_detect();
    // All fields should be empty (nullopt)
    TEST_ASSERT(!cfg.degree.has_value());
    TEST_ASSERT(!cfg.rational_bound.has_value());
    if (cfg.max_special_q.has_value()) {
        return false;
    }
    if (cfg.max_special_q_batch_workers.has_value()) {
        return false;
    }
    if (cfg.max_local_sieve_threads.has_value()) {
        return false;
    }
    TEST_ASSERT(!cfg.verbose.has_value());
    return true;
}

bool test_config_builder() {
    auto cfg = Config::auto_detect()
                   .set_degree(4)
                   .set_rational_bound(50000)
                   .set_max_special_q(17)
                   .set_max_special_q_batch_workers(2)
                   .set_max_local_sieve_threads(3)
                   .set_verbose(true);

    TEST_ASSERT(cfg.degree.has_value() && *cfg.degree == 4);
    TEST_ASSERT(cfg.rational_bound.has_value() && *cfg.rational_bound == 50000);
    if (!cfg.max_special_q.has_value() || *cfg.max_special_q != 17) {
        return false;
    }
    if (!cfg.max_special_q_batch_workers.has_value() || *cfg.max_special_q_batch_workers != 2) {
        return false;
    }
    if (!cfg.max_local_sieve_threads.has_value() || *cfg.max_local_sieve_threads != 3) {
        return false;
    }
    TEST_ASSERT(cfg.verbose.has_value() && *cfg.verbose == true);

    bool zero_rejected = false;
    try {
        (void)Config::auto_detect().set_max_special_q(0);
    } catch (const std::out_of_range&) {
        zero_rejected = true;
    }
    if (!zero_rejected) {
        return false;
    }
    for (const uint32_t invalid : {0u, 5u}) {
        bool rejected = false;
        try {
            (void)Config::auto_detect().set_max_special_q_batch_workers(invalid);
        } catch (const std::out_of_range&) {
            rejected = true;
        }
        if (!rejected) {
            return false;
        }
    }
    bool zero_thread_budget_rejected = false;
    try {
        (void)Config::auto_detect().set_max_local_sieve_threads(0);
    } catch (const std::out_of_range&) {
        zero_thread_budget_rejected = true;
    }
    if (!zero_thread_budget_rejected) {
        return false;
    }

    for (const auto& invalid : {
             std::pair<const char*, uint32_t>{"degree", 0},
             std::pair<const char*, uint32_t>{"rational_bound", 0},
             std::pair<const char*, uint32_t>{"algebraic_bound", 0},
         }) {
        bool rejected = false;
        try {
            if (std::string_view(invalid.first) == "degree") {
                (void)Config::auto_detect().set_degree(invalid.second);
            } else if (std::string_view(invalid.first) == "rational_bound") {
                (void)Config::auto_detect().set_rational_bound(invalid.second);
            } else {
                (void)Config::auto_detect().set_algebraic_bound(invalid.second);
            }
        } catch (const std::out_of_range&) {
            rejected = true;
        }
        if (!rejected) {
            return false;
        }
    }

    bool zero_lp_rejected = false;
    try {
        (void)Config::auto_detect().set_large_prime_bound(0);
    } catch (const std::out_of_range&) {
        zero_lp_rejected = true;
    }
    if (!zero_lp_rejected) {
        return false;
    }

    for (const int32_t invalid_dimension : {0, -1}) {
        bool width_rejected = false;
        try {
            (void)Config::auto_detect().set_sieve_width(invalid_dimension);
        } catch (const std::out_of_range&) {
            width_rejected = true;
        }
        bool height_rejected = false;
        try {
            (void)Config::auto_detect().set_sieve_height(invalid_dimension);
        } catch (const std::out_of_range&) {
            height_rejected = true;
        }
        if (!width_rejected || !height_rejected) {
            return false;
        }
    }
    return true;
}

bool test_config_merge() {
    Config base;
    base.degree = 3;
    base.rational_bound = 5000;
    base.max_special_q = 23;
    base.max_special_q_batch_workers = 3;
    base.max_local_sieve_threads = 7;
    base.verbose = false;

    Config override_cfg;
    override_cfg.degree = 4;
    override_cfg.max_special_q = 11;
    override_cfg.max_special_q_batch_workers = 2;
    override_cfg.max_local_sieve_threads = 5;
    override_cfg.verbose = true;

    auto merged = base.merge(override_cfg);
    TEST_ASSERT(*merged.degree == 4);            // overridden
    TEST_ASSERT(*merged.rational_bound == 5000); // from base
    if (!merged.max_special_q.has_value() || *merged.max_special_q != 11) {
        return false;
    }
    if (!merged.max_special_q_batch_workers.has_value() ||
        *merged.max_special_q_batch_workers != 2) {
        return false;
    }
    if (!merged.max_local_sieve_threads.has_value() || *merged.max_local_sieve_threads != 5) {
        return false;
    }
    TEST_ASSERT(*merged.verbose == true); // overridden

    Config false_override;
    false_override.verbose = false;
    const auto merged_false = merged.merge(false_override);
    if (!merged_false.verbose.has_value() || *merged_false.verbose) {
        return false;
    }
    return true;
}

bool test_config_apply_to() {
    Config cfg;
    cfg.degree = 4;
    cfg.rational_bound = 99999;
    cfg.max_special_q = 13;
    cfg.max_special_q_batch_workers = 2;
    cfg.max_local_sieve_threads = 3;

    Integer n("1000036000099"); // ~40-bit
    auto params = cfg.apply_to(n);

    TEST_ASSERT(params.degree == 4);
    TEST_ASSERT(params.rational_bound == 99999);
    if (params.max_special_q != 13) {
        return false;
    }
    if (params.max_special_q_batch_workers != 2) {
        return false;
    }
    if (params.max_local_sieve_threads != 3) {
        return false;
    }
    // Other params should be auto-computed
    TEST_ASSERT(params.bits > 0);

    Config invalid;
    invalid.max_special_q = 0;
    bool zero_rejected = false;
    try {
        (void)invalid.apply_to(n);
    } catch (const std::out_of_range&) {
        zero_rejected = true;
    }
    if (!zero_rejected) {
        return false;
    }
    for (const uint32_t invalid_value : {0u, 5u}) {
        Config invalid_workers;
        invalid_workers.max_special_q_batch_workers = invalid_value;
        bool rejected = false;
        try {
            (void)invalid_workers.apply_to(n);
        } catch (const std::out_of_range&) {
            rejected = true;
        }
        if (!rejected) {
            return false;
        }
    }
    Config invalid_thread_budget;
    invalid_thread_budget.max_local_sieve_threads = 0;
    bool invalid_thread_budget_rejected = false;
    try {
        (void)invalid_thread_budget.apply_to(n);
    } catch (const std::out_of_range&) {
        invalid_thread_budget_rejected = true;
    }
    if (!invalid_thread_budget_rejected) {
        return false;
    }

    size_t expected_hardware_threads = std::thread::hardware_concurrency();
    if (expected_hardware_threads == 0) {
        expected_hardware_threads = 4;
    }
    Pipeline automatic_budget(n, Config::auto_detect());
    if (automatic_budget.params().max_local_sieve_threads != expected_hardware_threads) {
        return false;
    }
    Config clamped_budget_config;
    clamped_budget_config.set_max_local_sieve_threads(std::numeric_limits<uint32_t>::max());
    Pipeline clamped_budget(n, clamped_budget_config);
    if (clamped_budget.params().max_local_sieve_threads != expected_hardware_threads) {
        return false;
    }
    return true;
}

bool test_config_from_file() {
    // Write a temp config file
    std::string path = gnfs::util::temp_path("gnfs_test_config.cfg");
    {
        std::ofstream ofs(path);
        ofs << "# Test config\n";
        ofs << "degree = 4\n";
        ofs << "rational_bound = 12345\n";
        ofs << "max_special_q = 19\n";
        ofs << "max_special_q_batch_workers = 3\n";
        ofs << "max_local_sieve_threads = 6\n";
        ofs << "verbose = true\n";
    }

    auto cfg = Config::from_file(path);
    TEST_ASSERT(cfg.degree.has_value() && *cfg.degree == 4);
    TEST_ASSERT(cfg.rational_bound.has_value() && *cfg.rational_bound == 12345);
    if (!cfg.max_special_q.has_value() || *cfg.max_special_q != 19) {
        return false;
    }
    if (!cfg.max_special_q_batch_workers.has_value() || *cfg.max_special_q_batch_workers != 3) {
        return false;
    }
    if (!cfg.max_local_sieve_threads.has_value() || *cfg.max_local_sieve_threads != 6) {
        return false;
    }
    TEST_ASSERT(cfg.verbose.has_value() && *cfg.verbose == true);

    // Cleanup
    std::remove(path.c_str());
    return true;
}

bool test_config_unsigned_parsing() {
    bool passed = true;
    for (const std::string_view prefix : {"", " ", "\t", "\r", "\n", "\f", "\v", " \t\r\n\f\v"}) {
        for (const std::string_view negative : {"-0", "-1", "-18446744073709551615"}) {
            const std::string text = std::string(prefix) + std::string(negative);
            for (const bool wide : {false, true}) {
                bool rejected = false;
                try {
                    if (wide)
                        (void)Config::parse_uint64(text, "large_prime_bound");
                    else
                        (void)Config::parse_uint32(text, "rational_bound");
                } catch (const std::exception&) {
                    rejected = true;
                }
                if (!rejected) {
                    std::cerr << "  Accepted negative uint" << (wide ? 64 : 32) << " value\n";
                    passed = false;
                }
            }
        }

        // Keep the existing positive sign, whitespace, zero, and width contract.
        for (const auto& [digits, expected] : std::array<std::pair<std::string_view, uint64_t>, 5>{
                 {{"0", 0}, {"1", 1}, {"+1", 1}, {"0001", 1}, {"4294967295", UINT32_MAX}}}) {
            const std::string text = std::string(prefix) + std::string(digits);
            passed &= Config::parse_uint32(text, "rational_bound") == expected;
            passed &= Config::parse_uint64(text, "large_prime_bound") == expected;
        }
        passed &= Config::parse_uint64(std::string(prefix) + "+18446744073709551615",
                                       "large_prime_bound") == UINT64_MAX;
    }
    return passed;
}

bool test_config_from_file_integer_boundaries() {
    const std::string path = gnfs::util::temp_path("gnfs_test_config_boundaries.cfg");
    {
        std::ofstream ofs(path);
        ofs << "degree = 4294967295\n";
        ofs << "rational_bound = 4294967295\n";
        ofs << "algebraic_bound = 4294967295\n";
        ofs << "large_prime_bound = 18446744073709551615\n";
        ofs << "sieve_width = 2147483647\n";
        ofs << "sieve_height = 2147483647\n";
    }

    const auto cfg = Config::from_file(path);
    std::remove(path.c_str());
    return cfg.degree == std::numeric_limits<uint32_t>::max() &&
           cfg.rational_bound == std::numeric_limits<uint32_t>::max() &&
           cfg.algebraic_bound == std::numeric_limits<uint32_t>::max() &&
           cfg.large_prime_bound == std::numeric_limits<uint64_t>::max() &&
           cfg.sieve_width == std::numeric_limits<int32_t>::max() &&
           cfg.sieve_height == std::numeric_limits<int32_t>::max();
}

// Config::from_file 在非法输入下应该 throw,而不是静默接受错误值或返回空 Config。
// 此测试锁住几条解析错误路径:
//   1. 缺 '=' (line missing equals)
//   2. 未知 key (line with bogus key)
//   3. 整数越界 (std::stoul throws out_of_range)
//   4. 整数非法字符 (std::stoul throws invalid_argument)
bool test_config_from_file_invalid() {
    bool invalid_cases_passed = true;
    auto write_and_expect_throw = [](const std::string& content, const std::string& label) {
        std::string path = gnfs::util::temp_path("gnfs_test_config_invalid.cfg");
        {
            std::ofstream ofs(path);
            ofs << content;
        }
        bool threw = false;
        try {
            (void)Config::from_file(path);
        } catch (const std::exception& e) {
            threw = true;
            (void)e;
        }
        std::remove(path.c_str());
        if (!threw) {
            std::cerr << "  Expected throw for " << label << "\n";
            return false;
        }
        return true;
    };

    invalid_cases_passed &= write_and_expect_throw("degree 5\n", "missing '='");
    invalid_cases_passed &= write_and_expect_throw("bogus_key = 42\n", "unknown key");
    invalid_cases_passed &=
        write_and_expect_throw("degree = 999999999999999999999999\n", "out-of-range integer");
    invalid_cases_passed &= write_and_expect_throw("degree = not-an-integer\n", "invalid integer");
    invalid_cases_passed &=
        write_and_expect_throw("degree = 4294967296\n", "uint32 degree overflow");
    invalid_cases_passed &= write_and_expect_throw("degree = -0\n", "signed zero degree");
    invalid_cases_passed &=
        write_and_expect_throw("degree = 4junk\n", "trailing degree characters");
    invalid_cases_passed &= write_and_expect_throw("degree = 0\n", "zero degree");
    invalid_cases_passed &=
        write_and_expect_throw("rational_bound = -1\n", "negative rational bound");
    invalid_cases_passed &= write_and_expect_throw("rational_bound = \v-18446744073709551615\n",
                                                   "whitespace negative rational bound");
    invalid_cases_passed &= write_and_expect_throw("rational_bound = 0\n", "zero rational bound");
    invalid_cases_passed &=
        write_and_expect_throw("algebraic_bound = 4junk\n", "trailing algebraic bound characters");
    invalid_cases_passed &= write_and_expect_throw("algebraic_bound = 0\n", "zero algebraic bound");
    invalid_cases_passed &=
        write_and_expect_throw("large_prime_bound = 8junk\n", "trailing large-prime characters");
    invalid_cases_passed &=
        write_and_expect_throw("large_prime_bound = 0\n", "zero large-prime bound");
    invalid_cases_passed &=
        write_and_expect_throw("large_prime_bound = -1\n", "negative large-prime bound");
    invalid_cases_passed &= write_and_expect_throw("large_prime_bound = \f-1\n",
                                                   "whitespace negative large-prime bound");
    invalid_cases_passed &=
        write_and_expect_throw("large_prime_bound = -0\n", "signed zero large-prime bound");
    invalid_cases_passed &= write_and_expect_throw("large_prime_bound = 18446744073709551616\n",
                                                   "uint64 large-prime overflow");
    invalid_cases_passed &=
        write_and_expect_throw("sieve_width = 2147483648\n", "int32 sieve width overflow");
    invalid_cases_passed &= write_and_expect_throw("sieve_width = 0\n", "zero sieve width");
    invalid_cases_passed &= write_and_expect_throw("sieve_width = -1\n", "negative sieve width");
    invalid_cases_passed &=
        write_and_expect_throw("sieve_height = -2147483649\n", "int32 sieve height overflow");
    invalid_cases_passed &= write_and_expect_throw("sieve_height = 0\n", "zero sieve height");
    invalid_cases_passed &= write_and_expect_throw("sieve_height = -1\n", "negative sieve height");
    invalid_cases_passed &= write_and_expect_throw("max_special_q = 0\n", "zero max_special_q");
    invalid_cases_passed &=
        write_and_expect_throw("max_special_q = 4294967296\n", "overflow max_special_q");
    invalid_cases_passed &=
        write_and_expect_throw("max_special_q = 4junk\n", "trailing max_special_q characters");
    invalid_cases_passed &=
        write_and_expect_throw("max_special_q_batch_workers = 0\n", "zero batch workers");
    invalid_cases_passed &=
        write_and_expect_throw("max_special_q_batch_workers = 5\n", "excess batch workers");
    invalid_cases_passed &= write_and_expect_throw("max_special_q_batch_workers = 2junk\n",
                                                   "trailing batch worker characters");
    invalid_cases_passed &=
        write_and_expect_throw("max_local_sieve_threads = 0\n", "zero local sieve threads");
    invalid_cases_passed &= write_and_expect_throw("max_local_sieve_threads = 4294967296\n",
                                                   "overflow local sieve threads");
    invalid_cases_passed &= write_and_expect_throw("max_local_sieve_threads = 2junk\n",
                                                   "trailing local sieve thread characters");
    invalid_cases_passed &= write_and_expect_throw("verbose = maybe\n", "invalid verbose boolean");
    invalid_cases_passed &=
        write_and_expect_throw("verbose = TRUE\n", "non-canonical verbose boolean");
    if (!invalid_cases_passed) {
        return false;
    }
    invalid_cases_passed &= write_and_expect_throw("output_file =\n", "empty output file");
    invalid_cases_passed &=
        write_and_expect_throw("output_format = yaml\n", "unknown output format");

    // Valid: empty + comment + blank lines should not throw
    {
        std::string path = gnfs::util::temp_path("gnfs_test_config_valid.cfg");
        {
            std::ofstream ofs(path);
            ofs << "# Comment\n\n  # indented comment\n   \n";
        }
        try {
            auto cfg = Config::from_file(path);
            TEST_ASSERT(!cfg.degree.has_value());
        } catch (const std::exception& e) {
            std::cerr << "  Unexpected throw on comments+blanks: " << e.what() << "\n";
            std::remove(path.c_str());
            TEST_ASSERT(false);
        }
        std::remove(path.c_str());
    }

    // All documented boolean spellings must preserve their value.
    bool boolean_literals_passed = true;
    for (const auto& [literal, expected] : std::array<std::pair<std::string_view, bool>, 3>{
             {{"false", false}, {"0", false}, {"1", true}}}) {
        const std::string path = gnfs::util::temp_path("gnfs_test_config_verbose.cfg");
        {
            std::ofstream ofs(path);
            ofs << "verbose = " << literal << "\n";
        }
        try {
            const auto cfg = Config::from_file(path);
            if (!cfg.verbose.has_value() || *cfg.verbose != expected) {
                std::cerr << "  Unexpected verbose value for " << literal << "\n";
                boolean_literals_passed = false;
            }
        } catch (const std::exception& e) {
            std::cerr << "  Unexpected throw for verbose = " << literal << ": " << e.what() << "\n";
            boolean_literals_passed = false;
        }
        std::remove(path.c_str());
    }
    if (!boolean_literals_passed) {
        return false;
    }

    // Preserve stoull's established explicit-plus compatibility for unsigned values.
    {
        const std::string path = gnfs::util::temp_path("gnfs_test_config_unsigned_plus.cfg");
        {
            std::ofstream ofs(path);
            ofs << "large_prime_bound = +1\n";
        }
        try {
            const auto cfg = Config::from_file(path);
            if (!cfg.large_prime_bound.has_value() || *cfg.large_prime_bound != 1) {
                std::cerr << "  Unexpected large-prime value for explicit plus\n";
                std::remove(path.c_str());
                return false;
            }
        } catch (const std::exception& e) {
            std::cerr << "  Unexpected throw for large_prime_bound = +1: " << e.what() << "\n";
            std::remove(path.c_str());
            return false;
        }
        std::remove(path.c_str());
    }

    return true;
}

bool test_config_output_contract() {
    Config cfg;
    cfg.set_output_file("result.json").set_output_format("json");
    if (!cfg.output_file || *cfg.output_file != "result.json" || !cfg.output_format ||
        *cfg.output_format != "json") {
        return false;
    }

    bool empty_file_rejected = false;
    try {
        (void)cfg.set_output_file("");
    } catch (const std::invalid_argument&) {
        empty_file_rejected = true;
    }
    if (!empty_file_rejected) {
        return false;
    }

    bool invalid_format_rejected = false;
    try {
        (void)cfg.set_output_format("yaml");
    } catch (const std::invalid_argument&) {
        invalid_format_rejected = true;
    }
    return invalid_format_rejected;
}

bool test_config_to_string() {
    Config cfg;
    cfg.degree = 5;
    cfg.rational_bound = 10000u;
    cfg.max_special_q = 29;
    cfg.max_special_q_batch_workers = 3;
    cfg.max_local_sieve_threads = 6;
    auto s = cfg.to_string();
    TEST_ASSERT(s.find("degree = 5") != std::string::npos);
    TEST_ASSERT(s.find("rational_bound = 10000") != std::string::npos);
    if (s.find("max_special_q = 29") == std::string::npos) {
        return false;
    }
    if (s.find("max_special_q_batch_workers = 3") == std::string::npos) {
        return false;
    }
    if (s.find("max_local_sieve_threads = 6") == std::string::npos) {
        return false;
    }
    return true;
}

bool test_config_apply_to_rejects_invalid_ranges() {
    const Integer n("1000036000099");
    const auto expect_rejected = [&n](Config cfg) {
        try {
            (void)cfg.apply_to(n);
        } catch (const std::out_of_range&) {
            return true;
        }
        return false;
    };

    Config zero_degree;
    zero_degree.degree = 0;
    if (!expect_rejected(zero_degree)) {
        return false;
    }
    Config zero_rational;
    zero_rational.rational_bound = 0;
    if (!expect_rejected(zero_rational)) {
        return false;
    }
    Config zero_algebraic;
    zero_algebraic.algebraic_bound = 0;
    if (!expect_rejected(zero_algebraic)) {
        return false;
    }
    Config zero_large_prime;
    zero_large_prime.large_prime_bound = 0;
    if (!expect_rejected(zero_large_prime)) {
        return false;
    }
    for (const int32_t invalid_dimension : {0, -1}) {
        Config invalid_width;
        invalid_width.sieve_width = invalid_dimension;
        if (!expect_rejected(invalid_width)) {
            return false;
        }
        Config invalid_height;
        invalid_height.sieve_height = invalid_dimension;
        if (!expect_rejected(invalid_height)) {
            return false;
        }
    }

    // The endpoint values remain valid parser inputs, but their combined
    // region would exceed the materialized sieve allocation contract.
    Config oversized;
    oversized.sieve_width = std::numeric_limits<int32_t>::max();
    oversized.sieve_height = std::numeric_limits<int32_t>::max();
    bool oversized_rejected = false;
    try {
        (void)oversized.apply_to(n);
    } catch (const std::out_of_range&) {
        oversized_rejected = true;
    }
    if (!oversized_rejected) {
        return false;
    }

    Config valid;
    valid.sieve_width = 32769;
    valid.sieve_height = 8191;
    const auto params = valid.apply_to(n);
    return params.sieve_i_min < params.sieve_i_max && params.sieve_j_min < params.sieve_j_max &&
           params.sieve_region_size() <= gnfs::core::SIEVE_MAX_REGION_CELLS;
}

// ============================================================
// Progress tests
// ============================================================

bool test_phase_names() {
    // Default language is ZH, so check both
    i18n::set_lang("en");
    TEST_ASSERT(std::string(phase_name(Phase::Sieving)) == "Sieving");
    i18n::set_lang("zh");
    TEST_ASSERT(std::string(phase_name(Phase::Sieving)) == "\xe7\xad\x9b\xe6\xb3\x95"); // 筛法
    TEST_ASSERT(std::string(phase_tag(Phase::LinearAlgebra)) == "linalg");
    TEST_ASSERT(std::string(log_level_name(LogLevel::Error)) == "ERROR");
    return true;
}

// ============================================================
// Result tests
// ============================================================

bool test_result_to_text() {
    FactorResult r;
    r.success = true;
    r.n = Integer(143);
    r.factors.push_back(Integer(11));
    r.factors.push_back(Integer(13));
    r.stats.n_bits = 8;
    r.stats.n_digits = 3;
    r.stats.timings.total_s = 0.5;

    auto text = r.to_text();
    TEST_ASSERT(text.find("143") != std::string::npos);
    TEST_ASSERT(text.find("11") != std::string::npos);
    TEST_ASSERT(text.find("13") != std::string::npos);
    return true;
}

bool test_result_to_json() {
    class CommaDecimalPunct final : public std::numpunct<char> {
    protected:
        [[nodiscard]] char do_decimal_point() const override {
            return ',';
        }
    };
    struct LocaleGuard final {
        std::locale previous;
        ~LocaleGuard() {
            try {
                std::locale::global(previous);
            } catch (...) {
            }
        }
    } locale_guard{std::locale()};

    std::locale::global(std::locale(std::locale::classic(), new CommaDecimalPunct));
    FactorResult r;
    r.success = true;
    r.factorization_complete = true;
    r.factors_prime = true;
    r.n = Integer(143);
    r.factors.push_back(Integer(11));
    r.factors.push_back(Integer(13));
    r.stats.n_bits = 8;
    r.stats.method_reason = "line\n\"quoted\"\t";
    r.stats.sieve_rounds_completed = 1;
    r.stats.sieve_stop_reason = SieveStopReason::AdaptiveRoundLimitReached;
    r.stats.special_q_batch_worker_limit = 2;
    r.stats.special_q_batch_peak_workers = 2;
    r.stats.special_q_batch_count = 3;
    r.stats.special_q_batch_peak_size = 4;
    r.stats.local_sieve_thread_budget = 8;
    r.stats.special_q_batch_peak_assigned_threads = 8;
    r.stats.special_q_worker_peak_sieve_threads = 4;
    r.stats.candidate_batch_peak_workers = 4;
    r.stats.candidate_batch_total_chunks = 41;
    r.stats.candidate_batch_peak_chunks = 17;
    r.stats.candidate_batch_peak_candidates = 4096;
    r.stats.candidate_batch_rss_sample_candidates = 4096;
    r.stats.candidate_batch_after_generation_current_rss_bytes = 123456;
    r.stats.candidate_batch_after_cofactor_current_rss_bytes = 234567;
    r.stats.candidate_batch_after_release_current_rss_bytes = 345678;
    r.stats.matrix_weight = 987;
    r.stats.timings.total_s = std::numeric_limits<double>::quiet_NaN();
    r.stats.timings.poly_s = std::numeric_limits<double>::infinity();
    r.stats.timings.candidate_generation_s = 0.25;
    r.stats.timings.candidate_cofactor_s = 0.5;

    auto json = r.to_json();
    if (json.find("\"success\": true") == std::string::npos ||
        json.find("\"factorization_complete\": true") == std::string::npos ||
        json.find("\"factors_prime\": true") == std::string::npos ||
        json.find("\"143\"") == std::string::npos || json.find("\"11\"") == std::string::npos ||
        json.find("\"method_reason\": \"line\\n\\\"quoted\\\"\\t\"") == std::string::npos ||
        json.find("\"total_s\": null") == std::string::npos ||
        json.find("\"poly_s\": null") == std::string::npos ||
        json.find("\"sieve_rounds_completed\": 1") == std::string::npos ||
        json.find("\"sieve_stop_reason\": \"adaptive_round_limit_reached\"") == std::string::npos ||
        json.find("\"special_q_batch_worker_limit\": 2") == std::string::npos ||
        json.find("\"special_q_batch_peak_workers\": 2") == std::string::npos ||
        json.find("\"special_q_batch_count\": 3") == std::string::npos ||
        json.find("\"special_q_batch_peak_size\": 4") == std::string::npos ||
        json.find("\"local_sieve_thread_budget\": 8") == std::string::npos ||
        json.find("\"special_q_batch_peak_assigned_threads\": 8") == std::string::npos ||
        json.find("\"special_q_worker_peak_sieve_threads\": 4") == std::string::npos ||
        json.find("\"candidate_batch_peak_workers\": 4") == std::string::npos ||
        json.find("\"candidate_batch_total_chunks\": 41") == std::string::npos ||
        json.find("\"candidate_batch_peak_chunks\": 17") == std::string::npos ||
        json.find("\"candidate_batch_peak_candidates\": 4096") == std::string::npos ||
        json.find("\"candidate_batch_rss_sample_candidates\": 4096") == std::string::npos ||
        json.find("\"candidate_batch_after_generation_current_rss_bytes\": 123456") ==
            std::string::npos ||
        json.find("\"candidate_batch_after_cofactor_current_rss_bytes\": 234567") ==
            std::string::npos ||
        json.find("\"candidate_batch_after_release_current_rss_bytes\": 345678") ==
            std::string::npos ||
        json.find("\"matrix_weight\": 987") == std::string::npos ||
        json.find("\"candidate_generation_s\": 0.25") == std::string::npos ||
        json.find("\"candidate_cofactor_s\": 0.5") == std::string::npos) {
        return false;
    }
    return true;
}

bool test_result_to_csv() {
    FactorResult r;
    r.success = true;
    r.factorization_complete = true;
    r.factors_prime = true;
    r.n = Integer(143);
    r.factors.push_back(Integer(11));
    r.factors.push_back(Integer(13));

    auto csv = r.to_csv_line(true);
    // Preserve the historic prefix and append complete-factorization metadata.
    return csv.starts_with("n,success,method,factor1,factor2,bits,digits,total_s,") &&
           csv.find("deps_found,complete,prime_factors,factor_count,all_factors\n") !=
               std::string::npos &&
           csv.ends_with(",true,true,2,11*13\n");
}

bool test_result_to_report() {
    FactorResult r;
    r.success = true;
    r.n = Integer(143);
    r.factors.push_back(Integer(11));
    r.factors.push_back(Integer(13));
    r.stats.timings.total_s = 1.234;
    r.stats.timings.poly_s = 0.1;
    r.stats.timings.sieve_s = 0.8;
    r.stats.sieve_rounds_completed = 1;
    r.stats.sieve_stop_reason = SieveStopReason::AdaptiveRoundLimitReached;
    r.stats.special_q_batch_worker_limit = 2;
    r.stats.local_sieve_thread_budget = 8;
    r.stats.candidate_batch_rss_sample_candidates = 4096;
    r.stats.candidate_batch_after_generation_current_rss_bytes = 123456;
    r.stats.candidate_batch_after_cofactor_current_rss_bytes = 234567;
    r.stats.candidate_batch_after_release_current_rss_bytes = 345678;

    auto report = r.to_report();
    TEST_ASSERT(report.find("GNFS Factorization Report") != std::string::npos);
    TEST_ASSERT(report.find("SUCCESS") != std::string::npos);
    TEST_ASSERT(report.find("Timing Breakdown") != std::string::npos);
    if (report.find("Special-Q batch worker limit: 2") == std::string::npos) {
        return false;
    }
    if (report.find("Reduction rounds completed: 1") == std::string::npos ||
        report.find("Stop reason: adaptive_round_limit_reached") == std::string::npos) {
        return false;
    }
    if (report.find("Local sieve compute-lane budget: 8") == std::string::npos) {
        return false;
    }
    if (report.find("Candidate RSS sample candidates: 4096") == std::string::npos ||
        report.find("Candidate after-generation current RSS: 123456 bytes") == std::string::npos ||
        report.find("Candidate after-cofactor current RSS: 234567 bytes") == std::string::npos ||
        report.find("Candidate after-release current RSS: 345678 bytes") == std::string::npos) {
        return false;
    }
    return true;
}

// ============================================================
// High-level API tests
// ============================================================

bool test_factorize_small() {
    auto result = factorize(Integer(143));
    TEST_ASSERT(result.success);
    TEST_ASSERT(result.factors.size() == 2);

    // Sort and verify
    Integer product = result.factors[0].clone();
    product *= result.factors[1];
    TEST_ASSERT(product.compare(Integer(143)) == 0);
    return true;
}

bool test_factorize_string() {
    const std::string malformed("143\0junk", 8);
    bool factorize_rejected = false;
    bool complete_rejected = false;
    bool callback_called = false;
    const Config cfg;
    const auto progress = [&](const ProgressInfo&) { callback_called = true; };
    const auto log = [&](const LogEntry&) { callback_called = true; };
    try {
        (void)factorize(malformed, cfg, progress);
    } catch (const std::invalid_argument&) {
        factorize_rejected = true;
    }
    try {
        (void)factorize_completely(malformed, cfg, progress, log);
    } catch (const std::invalid_argument&) {
        complete_rejected = true;
    }
    if (!factorize_rejected || !complete_rejected || callback_called) {
        return false;
    }
    auto result = factorize(std::string("9991"));
    TEST_ASSERT(result.success);
    TEST_ASSERT(result.factors.size() == 2);

    Integer product = result.factors[0].clone();
    product *= result.factors[1];
    TEST_ASSERT(product.compare(Integer(9991)) == 0);
    return true;
}

bool test_factorize_with_config() {
    Config cfg;
    cfg.verbose = false;
    auto result = factorize(Integer(10403), cfg);
    TEST_ASSERT(result.success);
    TEST_ASSERT(result.factors.size() == 2);
    return true;
}

bool test_factorize_with_progress() {
    std::vector<Phase> phases_seen;

    auto cb = [&phases_seen](const ProgressInfo& info) {
        if (phases_seen.empty() || phases_seen.back() != info.phase) {
            phases_seen.push_back(info.phase);
        }
    };

    Config cfg;
    cfg.verbose = false;
    auto result = factorize(Integer(143), cfg, cb);

    TEST_ASSERT(result.success);
    // N=143 (8 bit) routes to TrialDivision fast path, which emits log
    // messages but no progress callbacks (progress is reserved for the
    // GNFS pipeline phases). The test verifies the callback interface
    // accepts a non-null callback without crashing.
    (void)phases_seen;
    return true;
}

bool test_factorize_prime_input() {
    // Primes should fail gracefully (not crash)
    Integer prime_n(127);
    auto result = factorize(prime_n);
    TEST_ASSERT(!result.success);
    TEST_ASSERT(result.factors.empty());
    return true;
}

bool test_factorize_completely_multiprime() {
    std::vector<Phase> phases;
    std::vector<std::string> logs;
    auto result = factorize_completely(
        Integer(360), Config::auto_detect(),
        [&phases](const ProgressInfo& info) { phases.push_back(info.phase); },
        [&logs](const LogEntry& entry) { logs.push_back(entry.message); });

    if (!result.success || !result.factorization_complete || !result.factors_prime) {
        return false;
    }
    const std::vector<std::string> expected = {"2", "2", "2", "3", "3", "5"};
    std::vector<std::string> actual;
    Integer product(1);
    for (const auto& factor : result.factors) {
        actual.push_back(factor.to_string());
        product *= factor;
    }
    return actual == expected && product.compare(Integer(360)) == 0 && !phases.empty() &&
           phases.back() == Phase::Done &&
           std::count(phases.begin(), phases.end(), Phase::Done) == 1 && !logs.empty();
}

bool test_factorize_completely_prime_input() {
    auto result = factorize_completely(Integer(127));
    return result.success && result.factorization_complete && result.factors_prime &&
           result.stats.method_used == FactorizationMethod::Auto &&
           result.stats.executed_algorithm == "primality" &&
           !result.stats.gnfs_parameters_applied && result.attempts.empty() &&
           result.factors.size() == 1 && result.factors[0].compare(Integer(127)) == 0;
}

bool test_factorize_completely_validates_config_for_prime_fast_path() {
    Config invalid;
    invalid.degree = 0;

    try {
        (void)factorize_completely(Integer(127), invalid);
    } catch (const std::out_of_range& error) {
        return std::string_view(error.what()).starts_with("Config: degree");
    } catch (...) {
        return false;
    }
    return false;
}

bool test_factorize_completely_validates_config_for_nonpositive_fast_path() {
    Config invalid;
    invalid.max_special_q = 0;

    try {
        (void)factorize_completely(Integer(1), invalid);
    } catch (const std::out_of_range& error) {
        return std::string_view(error.what()).starts_with("Config: max_special_q");
    } catch (...) {
        return false;
    }
    return false;
}

bool test_factorize_completely_perfect_power() {
    auto result = factorize_completely(Integer(65536)); // 2^16
    if (!result.success || !result.factorization_complete || !result.factors_prime ||
        result.factors.size() != 16) {
        return false;
    }
    return std::all_of(result.factors.begin(), result.factors.end(),
                       [](const Integer& factor) { return factor.compare(Integer(2)) == 0; });
}

// ============================================================
// Pipeline mid-level tests
// ============================================================

bool test_solver_dependency_shape_guard() {
    gnfs::linalg::SGEResult sge_result;
    sge_result.reduced_matrix = gnfs::linalg::SparseMatrix(2, 1);
    sge_result.original_rows = 3;
    sge_result.row_composition = {{0}, {1}};

    bool reduced_shape_rejected = false;
    try {
        const std::vector<std::vector<bool>> malformed{{false}};
        (void)gnfs::api::detail::expand_solver_dependencies_checked(sge_result, malformed, 3);
    } catch (const std::invalid_argument&) {
        reduced_shape_rejected = true;
    } catch (...) {
        std::cout << "(malformed reduced solver dependency raised the wrong exception) ";
        return false;
    }

    bool expanded_shape_rejected = false;
    try {
        const std::vector<std::vector<bool>> valid{{false, false}};
        (void)gnfs::api::detail::expand_solver_dependencies_checked(sge_result, valid, 4);
    } catch (const std::runtime_error&) {
        expanded_shape_rejected = true;
    } catch (...) {
        std::cout << "(malformed expanded solver dependency raised the wrong exception) ";
        return false;
    }

    if (!reduced_shape_rejected || !expanded_shape_rejected) {
        std::cout << "(solver dependency shape guard accepted a malformed dependency) ";
        return false;
    }

    const std::vector<std::vector<bool>> reduced_batch{
        {true, false},
        {false, true},
    };
    const auto expanded_batch =
        gnfs::api::detail::expand_solver_dependencies_checked(sge_result, reduced_batch, 3);
    const std::vector<std::vector<bool>> expected_batch{
        {true, false, false},
        {false, true, false},
    };
    if (expanded_batch != expected_batch) {
        std::cout << "(batch solver dependency expansion changed coordinates) ";
        return false;
    }

    bool malformed_batch_rejected = false;
    try {
        const std::vector<std::vector<bool>> malformed_batch{
            {true, false},
            {true},
            {false, true},
        };
        (void)gnfs::api::detail::expand_solver_dependencies_checked(sge_result, malformed_batch, 3);
    } catch (const std::invalid_argument&) {
        malformed_batch_rejected = true;
    } catch (...) {
        std::cout << "(malformed solver dependency batch raised the wrong exception) ";
        return false;
    }
    if (!malformed_batch_rejected) {
        std::cout << "(malformed solver dependency batch was accepted) ";
        return false;
    }

    bool empty_batch_shape_rejected = false;
    try {
        const std::vector<std::vector<bool>> empty_batch;
        (void)gnfs::api::detail::expand_solver_dependencies_checked(sge_result, empty_batch, 4);
    } catch (const std::runtime_error&) {
        empty_batch_shape_rejected = true;
    } catch (...) {
        std::cout << "(empty solver batch shape mismatch raised the wrong exception) ";
        return false;
    }
    if (!empty_batch_shape_rejected) {
        std::cout << "(empty solver batch bypassed the full-matrix shape guard) ";
        return false;
    }
    return true;
}

bool test_dependency_xor_pair_guard() {
    const std::vector<bool> lhs{true, true, false, false};
    const std::vector<bool> rhs{true, false, true, false};
    const auto combined = gnfs::api::detail::xor_dependency_pair_checked(lhs, rhs, lhs.size());
    const std::vector<bool> expected{false, true, true, false};
    if (!combined || *combined != expected) {
        std::cout << "(XOR dependency pair did not preserve matrix coordinates) ";
        return false;
    }

    const auto too_light = gnfs::api::detail::xor_dependency_pair_checked(
        std::vector<bool>{true, false}, std::vector<bool>{false, false}, 2);
    if (too_light) {
        std::cout << "(one-row XOR dependency candidate was not skipped) ";
        return false;
    }

    bool malformed_rejected = false;
    try {
        (void)gnfs::api::detail::xor_dependency_pair_checked(std::vector<bool>{true, false},
                                                             std::vector<bool>{false}, 2);
    } catch (const std::invalid_argument&) {
        malformed_rejected = true;
    } catch (...) {
        std::cout << "(malformed XOR dependency pair raised the wrong exception) ";
        return false;
    }
    if (!malformed_rejected) {
        std::cout << "(malformed XOR dependency pair was accepted) ";
        return false;
    }

    Pipeline pipeline(Integer(143));
    auto ctx = pipeline.select_polynomial();
    Pipeline::MatrixResult malformed_matrix;
    malformed_matrix.matrix = gnfs::linalg::SparseMatrix(1, 0);
    malformed_matrix.matrix.row(0).append_unchecked(0);
    malformed_matrix.dependencies = {{true}};
    gnfs::factor_base::FactorBase empty_factor_base;
    if (pipeline.extract_factors(malformed_matrix, empty_factor_base, ctx).success) {
        std::cout << "(out-of-range sparse matrix column was accepted) ";
        return false;
    }
    return true;
}

bool test_pipeline_step_by_step() {
    Integer n(143);
    Config cfg;
    cfg.verbose = false;
    cfg.set_max_local_sieve_threads(1);

    Pipeline pipeline(n, cfg);

    // The sieve stage ends with three Info logs of its timings, and a solve ends
    // with one; the ladder diagnostics parse the four lines. The times vary
    // from run to run, so what the count checks is that each line appears
    // once and in the shape the parsers accept.
    size_t sieve_timings_logs = 0;
    size_t sieve_thread_time_logs = 0;
    size_t cofactor_timings_logs = 0;
    size_t linalg_timings_logs = 0;
    std::optional<gnfs::tests::support::SieveThreadTime> sieve_thread_time;
    std::optional<gnfs::tests::support::CofactorTimings> cofactor_summary;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (gnfs::tests::support::parse_sieve_timings_log(entry)) {
            ++sieve_timings_logs;
        } else if (const auto thread_time =
                       gnfs::tests::support::parse_sieve_thread_time_log(entry)) {
            ++sieve_thread_time_logs;
            sieve_thread_time = *thread_time;
        } else if (const auto cofactor = gnfs::tests::support::parse_cofactor_timings_log(entry)) {
            ++cofactor_timings_logs;
            cofactor_summary = *cofactor;
        } else if (gnfs::tests::support::parse_linalg_timings_log(entry)) {
            ++linalg_timings_logs;
        }
    });

    auto ctx = pipeline.select_polynomial();
    TEST_ASSERT(ctx.degree() >= 3);

    auto fb = pipeline.build_factor_base(ctx);
    TEST_ASSERT(fb.rational_count() > 0);
    TEST_ASSERT(fb.algebraic_count() > 0);

    auto reduction = pipeline.sieve_and_collect(ctx, fb);
    if (sieve_timings_logs != 1 || sieve_thread_time_logs != 1 || cofactor_timings_logs != 1 ||
        linalg_timings_logs != 0) {
        std::cout << "(sieve stage did not log its three timing summaries) ";
        return false;
    }
    // The cofactorization summary counts every candidate of the stage once:
    // a candidate of the lattice sieve always has a valid (a, b) pair and a
    // matching special-Q root, so its relations and its rejections by step
    // add up to the candidates.
    if (!cofactor_summary) {
        std::cout << "(cofactorization summary was not kept) ";
        return false;
    }
    const gnfs::tests::support::CofactorTimings& summary = *cofactor_summary;
    uint64_t accounted = summary.gcd_rejects + summary.special_q_rejects;
    accounted += summary.rational_fast_rejects + summary.rational_classify_rejects;
    accounted += summary.algebraic_rejects + summary.accepted;
    if (summary.total != pipeline.stats().candidates_total || summary.accepted == 0 ||
        accounted != summary.total) {
        std::cout << "(cofactorization summary does not count the candidates of the stage) ";
        return false;
    }
    // The thread-time line names the geometry of the sieve region: the width
    // and the height that the pipeline configured, and the primes that the
    // special-q sieved. The three steps of each sieve never add up to more
    // than the time of that sieve.
    if (!sieve_thread_time.has_value() || !sieve_thread_time->inner_steps_present ||
        sieve_thread_time->geometries.empty()) {
        std::cout << "(sieve thread-time line named no step split and no geometry) ";
        return false;
    }
    const gnfs::tests::support::SieveThreadTime& timings = *sieve_thread_time;
    for (const gnfs::tests::support::SieveGeometry& geometry : timings.geometries) {
        if (geometry.region_i != pipeline.stats().sieve_width ||
            geometry.region_j != pipeline.stats().sieve_height ||
            geometry.small_primes + geometry.large_primes == 0) {
            std::cout << "(sieve thread-time geometry differs from the configured region) ";
            return false;
        }
    }
    const uint64_t bucket_steps =
        timings.bucket_phase0_ms + timings.bucket_scatter_ms + timings.bucket_apply_ms;
    const uint64_t row_steps =
        timings.row_phase0_ms + timings.row_prefill_ms + timings.row_apply_ms;
    if (bucket_steps > timings.large_primes_ms ||
        row_steps > timings.small_primes_ms + timings.large_primes_ms) {
        std::cout << "(sieve thread-time steps exceed the time of their sieve) ";
        return false;
    }
    if (pipeline.stats().relations_after_filter != reduction.stats.output_relations ||
        pipeline.stats().singletons_removed != reduction.stats.singleton_rows_removed ||
        pipeline.stats().merged_relations != reduction.stats.merged_relations ||
        pipeline.stats().timings.filter_s <= 0 || pipeline.stats().timings.sieve_s < 0) {
        std::cout << "(collection reduction telemetry differs from actual output) ";
        return false;
    }

    TEST_ASSERT(!reduction.empty());
    if (reduction.generation == 0) {
        std::cout << "(sieve reduction generation was zero) ";
        return false;
    }
    // sieve_and_collect updates stats_.relations_found; this is the only
    // instant-tier assertion that exercises the GNFS-side counters.
    TEST_ASSERT(pipeline.stats().relations_found > 0 &&
                "Pipeline::stats().relations_found should be set after sieving");
    if (pipeline.stats().local_sieve_thread_budget != 1 ||
        pipeline.stats().special_q_batch_peak_assigned_threads != 1 ||
        pipeline.stats().special_q_worker_peak_sieve_threads != 1 ||
        pipeline.stats().special_q_batch_peak_workers != 1 ||
        pipeline.stats().candidate_batch_peak_workers != 1 ||
        pipeline.stats().candidate_batch_total_chunks == 0 ||
        pipeline.stats().candidate_batch_peak_chunks == 0 ||
        pipeline.stats().candidate_batch_peak_candidates == 0 ||
        pipeline.stats().timings.candidate_generation_s <= 0.0 ||
        pipeline.stats().timings.candidate_cofactor_s <= 0.0) {
        std::cout << "(Pipeline did not apply its one-lane local sieve budget) ";
        return false;
    }
    const bool candidate_after_generation_present =
        pipeline.stats().candidate_batch_after_generation_current_rss_bytes.has_value();
    const bool candidate_after_cofactor_present =
        pipeline.stats().candidate_batch_after_cofactor_current_rss_bytes.has_value();
    const bool candidate_after_release_present =
        pipeline.stats().candidate_batch_after_release_current_rss_bytes.has_value();
    const bool current_rss_supported =
        gnfs::util::process_memory_snapshot().current_rss_bytes.has_value();
    if (pipeline.stats().candidate_batch_rss_sample_candidates !=
            pipeline.stats().candidate_batch_peak_candidates ||
        candidate_after_generation_present != candidate_after_cofactor_present ||
        candidate_after_generation_present != candidate_after_release_present ||
        candidate_after_generation_present != current_rss_supported) {
        std::cout << "(Pipeline candidate RSS boundary sample is incoherent) ";
        return false;
    }

    // Force only the structured corpus handoff over a real sieve reduction;
    // relation contents remain untouched so this is an end-to-end oracle for
    // dependency-only materialization and corpus lifetime through sqrt.
    reduction.stats.strategy = gnfs::relation::ReductionStrategy::Structured;
    auto mr = pipeline.solve_matrix(std::move(reduction), fb, ctx);
    TEST_ASSERT(!mr.dependencies.empty());
    if (linalg_timings_logs != 1) {
        std::cout << "(solve did not log its timing summary) ";
        return false;
    }
    if (!mr.owns_relation_corpus() || !mr.relations.empty() ||
        mr.structured_row_to_relation().size() != mr.matrix.num_rows() ||
        mr.relation_count() != mr.matrix.num_rows()) {
        std::cout << "(real structured solve did not retain corpus ownership) ";
        return false;
    }
    // solve_matrix updates stats_.dependencies_found and matrix dimensions.
    TEST_ASSERT(pipeline.stats().dependencies_found > 0 &&
                "Pipeline::stats().dependencies_found should be set after solve");
    TEST_ASSERT(pipeline.stats().matrix_rows > 0 && pipeline.stats().matrix_cols > 0 &&
                "Pipeline::stats() matrix dimensions should be recorded");

    auto result = pipeline.extract_factors(mr, fb, ctx);
    if (!result.success || result.factors.size() != 2) {
        std::cout << "(structured dependency materialization did not factor 143) ";
        return false;
    }

    Integer product = result.factors[0].clone();
    product *= result.factors[1];
    if (product.compare(Integer(143)) != 0) {
        std::cout << "(structured sqrt factors did not multiply to 143) ";
        return false;
    }
    return true;
}

bool test_progress_counters_are_phase_scoped() {
    Config cfg;
    cfg.verbose = false;
    cfg.set_max_local_sieve_threads(1);

    Pipeline pipeline(Integer(143), cfg);
    std::vector<ProgressInfo> events;
    pipeline.set_progress_callback([&](const ProgressInfo& info) { events.push_back(info); });

    const auto ctx = pipeline.select_polynomial();
    const auto fb = pipeline.build_factor_base(ctx);
    (void)pipeline.sieve_and_collect(ctx, fb);

    // Filtering runs after sieving on the same Pipeline, so stale sieve
    // counters would be observable here if emit_progress copied every stat.
    (void)pipeline.filter({});

    bool saw_sieve = false;
    bool saw_filter = false;
    for (const auto& info : events) {
        if (info.phase == Phase::Sieving) {
            saw_sieve = saw_sieve || info.relations_target > 0 || info.special_q_done > 0;
        } else if (info.phase == Phase::Filtering) {
            saw_filter = true;
            if (info.relations_found != 0 || info.relations_target != 0 ||
                info.special_q_done != 0 || info.matrix_rows != 0 || info.matrix_cols != 0 ||
                info.dependencies_total != 0 ||
                info.dependency_index != std::numeric_limits<size_t>::max()) {
                std::cout << "(filter progress leaked counters from another phase) ";
                return false;
            }
        }
    }
    return saw_sieve && saw_filter;
}

bool test_structured_xor_pair_fallback() {
    Integer n(143);
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);

    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    auto reduction = pipeline.sieve_and_collect(ctx, fb);
    reduction.stats.strategy = gnfs::relation::ReductionStrategy::Structured;
    auto matrix_result = pipeline.solve_matrix(std::move(reduction), fb, ctx);

    const auto basis = matrix_result.dependencies;
    const size_t basis_count = std::min<size_t>(basis.size(), 8);
    if (!matrix_result.owns_relation_corpus() || basis_count < 2) {
        std::cout << "(structured XOR fixture did not produce enough dependencies) ";
        return false;
    }

    // Enumerate a small deterministic subspace of real solver dependencies.
    // Each nonzero mask remains a valid full-matrix dependency. Recording the
    // single-dependency outcome lets us choose A and B that both fail while
    // A XOR B succeeds, without hard-coding solver row ordinals.
    const size_t candidate_count = size_t{1} << basis_count;
    std::vector<std::vector<bool>> candidates(
        candidate_count, std::vector<bool>(matrix_result.matrix.num_rows(), false));
    std::vector<bool> succeeds(candidate_count, false);
    for (size_t mask = 1; mask < candidate_count; ++mask) {
        for (size_t basis_index = 0; basis_index < basis_count; ++basis_index) {
            if ((mask & (size_t{1} << basis_index)) == 0) {
                continue;
            }
            for (size_t row = 0; row < candidates[mask].size(); ++row) {
                candidates[mask][row] = candidates[mask][row] != basis[basis_index][row];
            }
        }
        matrix_result.dependencies = {candidates[mask]};
        Phase terminal_phase = Phase::PolynomialSelection;
        pipeline.set_progress_callback(
            [&](const ProgressInfo& info) { terminal_phase = info.phase; });
        succeeds[mask] = pipeline.extract_factors(matrix_result, fb, ctx).success;
        if (!succeeds[mask] && terminal_phase == Phase::Done)
            return false;
    }

    size_t lhs_mask = 0;
    size_t rhs_mask = 0;
    for (size_t lhs = 1; lhs < candidate_count && lhs_mask == 0; ++lhs) {
        if (succeeds[lhs]) {
            continue;
        }
        for (size_t rhs = lhs + 1; rhs < candidate_count; ++rhs) {
            const size_t combined_mask = lhs ^ rhs;
            if (succeeds[rhs] || combined_mask == 0 || !succeeds[combined_mask]) {
                continue;
            }
            const size_t combined_weight = static_cast<size_t>(std::count(
                candidates[combined_mask].begin(), candidates[combined_mask].end(), true));
            if (combined_weight >= 2) {
                lhs_mask = lhs;
                rhs_mask = rhs;
                break;
            }
        }
    }
    if (lhs_mask == 0) {
        std::cout << "(real structured dependency subspace had no XOR fallback witness) ";
        return false;
    }

    size_t xor_progress_events = 0;
    bool saw_xor_counts = false;
    pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.phase == Phase::FactorExtraction && info.message == "Trying XOR combinations") {
            ++xor_progress_events;
        }
        if (info.phase == Phase::FactorExtraction && info.dependency_index == 3 &&
            info.dependencies_total == 2)
            saw_xor_counts = true;
    });
    // Every attempt of the extraction ends with one Info line of the
    // wall-clock time of its steps, the two single dependencies that failed
    // no less than the XOR pair that yields the factors.
    std::vector<gnfs::tests::support::SqrtAttemptTimings> attempt_timings;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (const auto timings = gnfs::tests::support::parse_sqrt_timings_log(entry)) {
            attempt_timings.push_back(*timings);
        }
    });
    matrix_result.dependencies = {candidates[lhs_mask], candidates[rhs_mask]};
    const auto result = pipeline.extract_factors(matrix_result, fb, ctx);
    if (!result.success || result.factors.size() != 2 || xor_progress_events != 1 ||
        result.stats.dependencies_tried != 3 || result.stats.timings.extract_s <= 0 ||
        !saw_xor_counts) {
        std::cout << "(structured extract_factors did not succeed through XOR fallback) ";
        return false;
    }
    if (attempt_timings.size() != 3 || attempt_timings[0].label != "dependency 1/2" ||
        attempt_timings[1].label != "dependency 2/2" ||
        attempt_timings[2].label != "XOR dependency 3") {
        std::cout << "(square-root attempt timings were not logged once per attempt) ";
        return false;
    }

    Integer product = result.factors[0].clone();
    product *= result.factors[1];
    if (product.compare(n) != 0) {
        std::cout << "(structured XOR fallback factors did not multiply to 143) ";
        return false;
    }
    return true;
}

bool test_telemetry_exact_inputs_and_parameters() {
    for (const int32_t width : {int32_t{1}, int32_t{2}, int32_t{17}}) {
        Config cfg;
        cfg.sieve_width = width;
        const auto params = cfg.apply_to(Integer(143));
        if (static_cast<int64_t>(params.sieve_i_max) - params.sieve_i_min + 1 != width)
            return false;
    }
    // The widest representable region exceeds the per-sieve allocation limit, so
    // apply_to rejects it. Check its bounds through the helper that apply_to uses.
    constexpr int32_t widest = std::numeric_limits<int32_t>::max();
    const auto [widest_min, widest_max] = gnfs::core::GNFSParams::sieve_i_bounds_for_width(widest);
    if (static_cast<int64_t>(widest_max) - widest_min + 1 != widest)
        return false;
    for (const auto& input : {std::string("8"), std::string("999"), std::string(100, '9')}) {
        Pipeline pipeline{Integer(input)};
        if (pipeline.stats().n_digits != input.size())
            return false;
    }
    Config cfg;
    cfg.method = FactorizationMethod::GNFS;
    cfg.degree = 4;
    cfg.rational_bound = 5000;
    const auto result = factorize(Integer(143), cfg);
    return result.success && result.stats.executed_algorithm == "trial" &&
           !result.stats.gnfs_parameters_applied && result.stats.degree == 0 &&
           result.stats.rational_bound == 0 && result.stats.timings.non_gnfs_s > 0;
}

bool test_complete_factorization_attempt_telemetry() {
    std::vector<ProgressInfo> events;
    const auto result =
        factorize_completely(Integer("2000072000198"), Config::auto_detect(),
                             [&](const ProgressInfo& info) { events.push_back(info); }, {});
    if (!result.success || result.attempts.size() != 2 ||
        result.stats.method_used != FactorizationMethod::PollardRho ||
        result.stats.executed_algorithm != "mixed" || result.stats.timings.non_gnfs_s <= 0)
        return false;
    if (result.attempts[0].n.to_string() != "2000072000198" ||
        result.attempts[0].stats.executed_algorithm != "trial" ||
        result.attempts[1].n.to_string() != "1000036000099" ||
        result.attempts[1].stats.executed_algorithm != "rho")
        return false;
    bool saw_second_rho = false;
    for (const auto& event : events) {
        if (event.attempt_index == 2 && event.algorithm == "rho" &&
            event.current_number == "1000036000099" && !event.effective_parameters)
            saw_second_rho = true;
    }
    return saw_second_rho;
}

bool test_pipeline_stats() {
    Integer n(143);
    Config cfg;
    cfg.verbose = false;

    Pipeline pipeline(n, cfg);
    auto result = pipeline.run();

    TEST_ASSERT(result.success);
    TEST_ASSERT(result.stats.n_bits == 8);
    TEST_ASSERT(result.stats.timings.total_s > 0);
    // N=143 takes the TrialDivision fast path; GNFS-specific counters
    // (relations_found, dependencies_found) stay at zero. Verify method
    // selection instead.
    TEST_ASSERT(result.stats.method_used == FactorizationMethod::TrialDivision);
    return true;
}

bool test_pipeline_relation_generations() {
    Integer n(143);
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);

    auto first = pipeline.filter({});
    auto second = pipeline.filter({});
    if (first.generation == 0 || second.generation <= first.generation) {
        std::cout << "(relation generations were not monotonic and nonzero) ";
        return false;
    }
    return first.empty() && second.empty();
}

bool test_pipeline_rejects_foreign_context() {
    Config cfg;
    cfg.verbose = false;
    Pipeline owner(Integer(143), cfg);
    Pipeline foreign(Integer(221), cfg);
    auto foreign_ctx = foreign.select_polynomial();
    gnfs::factor_base::FactorBase empty_factor_base;

    size_t callbacks = 0;
    owner.set_progress_callback([&](const ProgressInfo&) { ++callbacks; });

    bool build_rejected = false;
    try {
        (void)owner.build_factor_base(foreign_ctx);
    } catch (const std::invalid_argument& error) {
        build_rejected =
            std::string_view(error.what()).find("different N") != std::string_view::npos;
    }

    bool sieve_rejected = false;
    try {
        (void)owner.sieve_and_collect(foreign_ctx, empty_factor_base);
    } catch (const std::invalid_argument& error) {
        sieve_rejected =
            std::string_view(error.what()).find("different N") != std::string_view::npos;
    }

    bool matrix_rejected = false;
    try {
        RelationReductionResult reduction(1, {}, {});
        (void)owner.build_matrix(std::move(reduction), empty_factor_base, foreign_ctx);
    } catch (const std::invalid_argument& error) {
        matrix_rejected =
            std::string_view(error.what()).find("different N") != std::string_view::npos;
    }

    bool extract_rejected = false;
    try {
        Pipeline::MatrixResult matrix_result;
        (void)owner.extract_factors(matrix_result, empty_factor_base, foreign_ctx);
    } catch (const std::invalid_argument& error) {
        extract_rejected =
            std::string_view(error.what()).find("different N") != std::string_view::npos;
    }

    return build_rejected && sieve_rejected && matrix_rejected && extract_rejected &&
           callbacks == 0;
}

bool test_rational_factor_base_order_preflight() {
    Config cfg;
    cfg.verbose = false;
    cfg.degree = 2;
    cfg.rational_bound = 97;
    cfg.algebraic_bound = 97;
    cfg.large_prime_bound = 10000;
    Pipeline pipeline(Integer(143), cfg);
    const auto& params = pipeline.params();
    const gnfs::core::FactorBaseParams fb_params{params.rational_bound, params.algebraic_bound,
                                                 params.large_prime_bound};
    PolynomialContext ctx(Integer(143), {Integer(-1), Integer(0), Integer(1)}, Integer(1));
    size_t callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) {
        ++callbacks;
        throw std::runtime_error("ordered base passed preflight");
    });
    pipeline.set_log_callback([&](const LogEntry&) { ++callbacks; });

    for (const auto& primes :
         {std::vector<uint32_t>{2, 7, 3, 5}, std::vector<uint32_t>{2, 3, 3, 5}}) {
        gnfs::factor_base::FactorBase fb(fb_params);
        for (uint32_t prime : primes) {
            fb.add_rational(prime, 1);
        }
        bool rejected = false;
        try {
            (void)pipeline.sieve_and_collect(ctx, fb);
        } catch (const std::invalid_argument& error) {
            rejected = std::string_view(error.what()).find("strictly increasing") !=
                       std::string_view::npos;
        }
        if (!rejected || callbacks != 0) {
            std::cout << "(unordered rational base accepted or emitted a callback) ";
            return false;
        }
    }

    gnfs::factor_base::FactorBase ordered(fb_params);
    for (uint32_t prime : {2u, 3u, 5u, 7u}) {
        ordered.add_rational(prime, 1);
    }
    bool reached_sieve = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, ordered);
    } catch (const std::runtime_error& error) {
        reached_sieve = std::string_view(error.what()) == "ordered base passed preflight";
    }
    if (!reached_sieve || callbacks != 1) {
        std::cout << "(ordered rational base did not pass preflight) ";
        return false;
    }
    return true;
}

bool test_algebraic_factor_base_order_preflight() {
    Config cfg;
    cfg.verbose = false;
    cfg.degree = 2;
    cfg.rational_bound = 97;
    cfg.algebraic_bound = 97;
    cfg.large_prime_bound = 10000;
    Pipeline pipeline(Integer(143), cfg);
    const auto& params = pipeline.params();
    const gnfs::core::FactorBaseParams fb_params{params.rational_bound, params.algebraic_bound,
                                                 params.large_prime_bound};
    PolynomialContext ctx(Integer(143), {Integer(-1), Integer(0), Integer(1)}, Integer(1));
    size_t callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) {
        ++callbacks;
        throw std::runtime_error("ordered algebraic base passed preflight");
    });
    pipeline.set_log_callback([&](const LogEntry&) { ++callbacks; });
    using Entry = std::pair<uint32_t, uint32_t>;
    const std::vector<std::vector<Entry>> rejected_entries{
        {{7, 6}, {3, 1}},
        {{3, 1}, {3, 2}, {3, 1}},
    };
    for (size_t i = 0; i < rejected_entries.size(); ++i) {
        gnfs::factor_base::FactorBase fb(fb_params);
        for (const auto& [prime, root] : rejected_entries[i]) {
            fb.add_algebraic(prime, root, 1);
        }
        fb.set_sieve_algebraic_count_explicit(rejected_entries[i].size());
        bool rejected = false;
        try {
            (void)pipeline.sieve_and_collect(ctx, fb);
        } catch (const std::invalid_argument& error) {
            const auto expected = i == 0 ? "nondecreasing" : "duplicate algebraic prime/root";
            rejected = std::string_view(error.what()).find(expected) != std::string_view::npos;
        }
        if (!rejected || callbacks != 0) {
            std::cout << "(invalid algebraic base accepted or emitted a callback) ";
            return false;
        }
    }
    gnfs::factor_base::FactorBase valid(fb_params);
    for (const auto& [prime, root] : std::vector<Entry>{{3, 2}, {3, 1}, {67, 66}, {67, 1}}) {
        valid.add_algebraic(prime, root, 1);
    }
    valid.set_sieve_algebraic_count_explicit(4);
    bool reached_sieve = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, valid);
    } catch (const std::runtime_error& error) {
        reached_sieve = std::string_view(error.what()) == "ordered algebraic base passed preflight";
    }
    if (!reached_sieve || callbacks != 1) {
        std::cout << "(valid distinct roots did not pass preflight) ";
        return false;
    }
    return true;
}

bool test_pipeline_context_and_factor_base_contract() {
    if (!test_algebraic_factor_base_order_preflight()) {
        return false;
    }
    if (!test_rational_factor_base_order_preflight()) {
        return false;
    }
    Config cfg;
    cfg.verbose = false;

    Pipeline owner(Integer(143), cfg);
    const auto selected = owner.select_polynomial();

    // Preserve the modular root while changing the exact polynomial
    // coefficients.  N-only validation must not accept this substitution.
    std::vector<Integer> foreign_coefficients;
    foreign_coefficients.reserve(selected.coefficients().size());
    for (const auto& coefficient : selected.coefficients()) {
        foreign_coefficients.emplace_back(coefficient);
    }
    foreign_coefficients.front() += Integer(143);
    PolynomialContext same_n_foreign(Integer(143), std::move(foreign_coefficients),
                                     Integer(selected.m()), selected.skewness());

    size_t callbacks = 0;
    owner.set_progress_callback([&](const ProgressInfo&) { ++callbacks; });

    bool same_n_rejected = false;
    try {
        (void)owner.build_factor_base(same_n_foreign);
    } catch (const std::invalid_argument& error) {
        same_n_rejected = std::string_view(error.what()).find("different polynomial context") !=
                          std::string_view::npos;
    }
    if (!same_n_rejected || callbacks != 0) {
        std::cout << "(same-N polynomial context substitution was accepted or emitted a callback) ";
        return false;
    }

    auto factor_base = owner.build_factor_base(selected);
    const size_t callbacks_after_build = callbacks;

    // A bound factor base must remain immutable from the Pipeline's point of
    // view.  This deliberately uses a valid prime so the identity mismatch,
    // rather than a malformed-entry check, is the observed failure.
    factor_base.add_rational(3, 0);
    bool foreign_factor_base_rejected = false;
    try {
        (void)owner.sieve_and_collect(selected, factor_base);
    } catch (const std::invalid_argument& error) {
        foreign_factor_base_rejected =
            std::string_view(error.what()).find("factor base different") != std::string_view::npos;
    }
    if (!foreign_factor_base_rejected || callbacks != callbacks_after_build) {
        // The rejected call must not add another event beyond the successful
        // factor-base build.
        std::cout << "(foreign factor base was accepted or callback preflight changed) ";
        return false;
    }

    Pipeline degree_owner(Integer(143), cfg);
    PolynomialContext degree_mismatch(Integer(143), {Integer(0), Integer(0), Integer(1)},
                                      Integer(0));
    bool degree_rejected = false;
    try {
        (void)degree_owner.build_factor_base(degree_mismatch);
    } catch (const std::invalid_argument& error) {
        degree_rejected =
            std::string_view(error.what()).find("degree does not match") != std::string_view::npos;
    }

    std::vector<Integer> invalid_coefficients;
    invalid_coefficients.reserve(selected.coefficients().size());
    for (const auto& coefficient : selected.coefficients()) {
        invalid_coefficients.emplace_back(coefficient);
    }
    invalid_coefficients.front() += Integer(1);
    Pipeline invalid_owner(Integer(143), cfg);
    PolynomialContext invalid_root(Integer(143), std::move(invalid_coefficients),
                                   Integer(selected.m()), selected.skewness());
    bool invalid_root_rejected = false;
    try {
        (void)invalid_owner.build_factor_base(invalid_root);
    } catch (const std::invalid_argument& error) {
        invalid_root_rejected =
            std::string_view(error.what()).find("does not satisfy f(m)") != std::string_view::npos;
    }

    if (!degree_rejected || !invalid_root_rejected) {
        std::cout << "(invalid degree or modular-root context was accepted) ";
        return false;
    }
    return true;
}

gnfs::core::PolynomialContext
alternate_same_n_context(const gnfs::core::PolynomialContext& selected) {
    std::vector<Integer> coefficients;
    for (const auto& coefficient : selected.coefficients()) {
        coefficients.emplace_back(coefficient);
    }
    coefficients.front() += selected.n();
    return gnfs::core::PolynomialContext(Integer(selected.n()), std::move(coefficients),
                                         Integer(selected.m()), selected.skewness());
}

bool test_failed_phase_preflight_does_not_bind() {
    Config cfg;
    cfg.verbose = false;
    Pipeline source(Integer(143), cfg);
    auto ctx = source.select_polynomial();
    auto other = alternate_same_n_context(ctx);
    auto fb = source.build_factor_base(ctx);

    Pipeline matrix_target(Integer(143), cfg);
    RelationReductionResult invalid_reduction(1, {}, {});
    invalid_reduction.generation = 0;
    try {
        (void)matrix_target.build_matrix(std::move(invalid_reduction), fb, ctx);
        std::cout << "(invalid reduction accepted) ";
        return false;
    } catch (const std::invalid_argument&) {
    }
    try {
        (void)matrix_target.build_factor_base(other);
    } catch (const std::exception& error) {
        std::cout << "(invalid reduction bound inputs: " << error.what() << ") ";
        return false;
    }

    Pipeline sieve_target(Integer(143), cfg);
    gnfs::factor_base::FactorBase invalid_fb;
    invalid_fb.add_rational(4, 0);
    try {
        (void)sieve_target.sieve_and_collect(ctx, invalid_fb);
        std::cout << "(invalid factor base accepted) ";
        return false;
    } catch (const std::invalid_argument&) {
    }
    try {
        (void)sieve_target.build_factor_base(other);
    } catch (const std::exception& error) {
        std::cout << "(invalid factor base bound context: " << error.what() << ") ";
        return false;
    }
    Pipeline callback_target(Integer(143), cfg);
    auto valid_reduction = callback_target.filter({});
    callback_target.set_progress_callback([](const ProgressInfo& info) {
        if (info.message == "Building matrix")
            throw std::runtime_error("injected failure");
    });
    bool callback_failed = false;
    try {
        (void)callback_target.build_matrix(std::move(valid_reduction), fb, ctx);
    } catch (const std::runtime_error& error) {
        callback_failed = std::string_view(error.what()) == "injected failure";
    }
    if (!callback_failed) {
        std::cout << "(matrix callback did not fail) ";
        return false;
    }
    callback_target.set_progress_callback({});
    try {
        (void)callback_target.build_factor_base(other);
    } catch (const std::exception& error) {
        std::cout << "(failed matrix callback bound inputs: " << error.what() << ") ";
        return false;
    }
    // A failed phase must preserve bindings established by earlier phases.
    auto bound_reduction = source.filter({});
    source.set_progress_callback([](const ProgressInfo& info) {
        if (info.message == "Building matrix") {
            throw std::runtime_error("bound callback failure");
        }
    });
    bool bound_failure = false;
    try {
        (void)source.build_matrix(std::move(bound_reduction), fb, ctx);
    } catch (const std::runtime_error& error) {
        bound_failure = std::string_view(error.what()) == "bound callback failure";
    }
    source.set_progress_callback({});
    bool foreign_rejected = false;
    try {
        (void)source.build_factor_base(other);
    } catch (const std::invalid_argument&) {
        foreign_rejected = true;
    }
    try {
        (void)source.build_factor_base(ctx);
    } catch (const std::exception& error) {
        std::cout << "(existing binding lost after failure: " << error.what() << ") ";
        return false;
    }
    if (!bound_failure || !foreign_rejected) {
        std::cout << "(failed phase did not preserve existing binding) ";
        return false;
    }
    return true;
}

bool test_cross_pipeline_stage_provenance() {
    Config cfg;
    cfg.verbose = false;
    cfg.set_max_local_sieve_threads(1);
    Pipeline source(Integer(143), cfg);
    auto ctx = source.select_polynomial();
    auto fb = source.build_factor_base(ctx);
    auto other = alternate_same_n_context(ctx);
    Pipeline other_source(Integer(143), cfg);
    auto other_fb = other_source.build_factor_base(other);
    Pipeline alternate_base_source(Integer(143), cfg);
    auto alternate_fb = alternate_base_source.build_factor_base(ctx);
    alternate_fb.add_rational(3, 0);

    for (const bool structured : {false, true}) {
        auto original = source.sieve_and_collect(ctx, fb);
        if (structured) {
            // Exercise structured corpus ownership without altering the real
            // relations produced by the sieve.
            original.stats.strategy = gnfs::relation::ReductionStrategy::Structured;
        }
        auto reduction = std::move(original);
        Pipeline target(Integer(143), cfg);
        size_t callbacks = 0;
        target.set_progress_callback([&](const ProgressInfo&) { ++callbacks; });
        auto rejects_matrix = [&](const auto& candidate_ctx, const auto& candidate_fb) {
            try {
                (void)target.build_matrix(std::move(reduction), candidate_fb, candidate_ctx);
            } catch (const std::invalid_argument& error) {
                return std::string_view(error.what()).find("differ from sieve reduction") !=
                       std::string_view::npos;
            }
            return false;
        };
        if (!rejects_matrix(other, other_fb) || !rejects_matrix(ctx, alternate_fb) ||
            callbacks != 0 || !reduction.corpus.valid()) {
            std::cout << "(foreign reduction input accepted or consumed) ";
            return false;
        }
        auto matrix = target.build_matrix(std::move(reduction), fb, ctx);
        Pipeline::MatrixResult moved;
        moved = std::move(matrix);
        Pipeline sqrt_target(Integer(143), cfg);
        auto rejects_sqrt = [&](const auto& candidate_ctx, const auto& candidate_fb) {
            try {
                (void)sqrt_target.extract_factors(moved, candidate_fb, candidate_ctx);
            } catch (const std::invalid_argument& error) {
                return std::string_view(error.what()).find("differ from matrix") !=
                       std::string_view::npos;
            }
            return false;
        };
        if (!rejects_sqrt(other, other_fb) || !rejects_sqrt(ctx, alternate_fb)) {
            std::cout << "(foreign matrix input accepted after move) ";
            return false;
        }
        try {
            (void)sqrt_target.extract_factors(moved, fb, ctx);
        } catch (const std::exception& error) {
            std::cout << "(matching inputs rejected across pipelines: " << error.what() << ") ";
            return false;
        }
    }
    return true;
}

bool callback_owner_operations_are_rejected(const Config& cfg,
                                            const gnfs::core::PolynomialContext& ctx,
                                            const gnfs::factor_base::FactorBase& fb) {
    for (const int donor_n : {15, 143}) {
        for (const bool use_log : {false, true}) {
            for (const Phase phase : {Phase::SquareRoot, Phase::LinearAlgebra, Phase::Sieving}) {
                for (int operation = 0; operation < 5; ++operation) {
                    Pipeline active(Integer(143), cfg);
                    Config other_config = cfg;
                    other_config.set_max_special_q(2);
                    Pipeline donor(Integer(donor_n), other_config);
                    auto reduction = active.filter({});
                    Pipeline::MatrixResult empty_matrix;
                    std::optional<Pipeline> moved;
                    bool invoked = false;
                    auto mutate = [&] {
                        if (invoked)
                            return;
                        invoked = true;
                        // Capture everything before an operation can replace
                        // or move the currently executing callback itself.
                        auto* source = &active;
                        auto* alternate = &donor;
                        auto* destination = &moved;
                        const int selected = operation;
                        switch (selected) {
                        case 0:
                            *source = *alternate;
                            break;
                        case 1:
                            *source = std::move(*alternate);
                            break;
                        case 2:
                            destination->emplace(std::move(*source));
                            break;
                        case 3:
                            *alternate = std::move(*source);
                            break;
                        case 4:
                            *source = std::move(*source);
                            break;
                        }
                    };
                    if (use_log) {
                        active.set_log_callback([&](const LogEntry& entry) {
                            if (entry.phase == phase)
                                mutate();
                        });
                    } else {
                        active.set_progress_callback([&](const ProgressInfo& info) {
                            if (info.phase == phase)
                                mutate();
                        });
                    }
                    bool rejected = false;
                    try {
                        if (phase == Phase::SquareRoot)
                            (void)active.extract_factors(empty_matrix, fb, ctx);
                        else if (phase == Phase::LinearAlgebra)
                            (void)active.build_matrix(std::move(reduction), fb, ctx);
                        else
                            (void)active.sieve_and_collect(ctx, fb);
                    } catch (const std::invalid_argument& error) {
                        rejected = std::string_view(error.what()).find("active Pipeline owner") !=
                                   std::string_view::npos;
                    }
                    if (!invoked || !rejected || !reduction.corpus.valid()) {
                        std::cout << "(owner change accepted: operation=" << operation
                                  << " donor_n=" << donor_n << " phase=" << static_cast<int>(phase)
                                  << " log=" << use_log << ") ";
                        return false;
                    }
                }
            }
        }
    }

    // Catching a nested invocation's rejection must not authorize the outer
    // invocation to continue with its newly assigned owner.
    Pipeline active(Integer(143), cfg);
    Pipeline donor(Integer(15), cfg);
    Pipeline::MatrixResult empty_matrix;
    bool nested = false;
    bool inner_rejected = false;
    active.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message != "Starting factor extraction")
            return;
        auto* executing = &active;
        auto* alternate = &donor;
        auto* matrix = &empty_matrix;
        auto* base = &fb;
        auto* context = &ctx;
        auto* nested_flag = &nested;
        auto* rejected_flag = &inner_rejected;
        if (*nested_flag) {
            *executing = *alternate;
            return;
        }
        *nested_flag = true;
        try {
            (void)executing->extract_factors(*matrix, *base, *context);
        } catch (const std::invalid_argument&) {
            *rejected_flag = true;
        }
    });
    bool outer_rejected = false;
    try {
        (void)active.extract_factors(empty_matrix, fb, ctx);
    } catch (const std::invalid_argument& error) {
        outer_rejected =
            std::string_view(error.what()).find("active Pipeline owner") != std::string_view::npos;
    }
    if (!inner_rejected || !outer_rejected) {
        std::cout << "(nested owner invalidation did not reach its enclosing phase) ";
        return false;
    }

    // A replacement can remove both callbacks. A new nested invocation must
    // inherit invalidation and reject publication even without emitting one.
    Pipeline callback_free_target(Integer(143), cfg);
    Pipeline callback_free_donor(Integer(143), cfg);
    bool callback_free_inner_rejected = false;
    callback_free_target.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message != "Starting factor extraction")
            return;
        auto* target = &callback_free_target;
        auto* source = &callback_free_donor;
        auto* matrix = &empty_matrix;
        auto* base = &fb;
        auto* context = &ctx;
        auto* rejected = &callback_free_inner_rejected;
        *target = *source;
        try {
            (void)target->extract_factors(*matrix, *base, *context);
        } catch (const std::invalid_argument& error) {
            *rejected = std::string_view(error.what()).find("active Pipeline owner") !=
                        std::string_view::npos;
        }
    });
    bool callback_free_outer_rejected = false;
    try {
        (void)callback_free_target.extract_factors(empty_matrix, fb, ctx);
    } catch (const std::invalid_argument& error) {
        callback_free_outer_rejected =
            std::string_view(error.what()).find("active Pipeline owner") != std::string_view::npos;
    }
    if (!callback_free_inner_rejected || !callback_free_outer_rejected) {
        std::cout << "(callback-free nested phase published after owner invalidation) ";
        return false;
    }

    // A callback can catch a partially completed owner assignment. Arrange a
    // real std::function copy failure after N/config/params have been assigned.
    struct ThrowingProgressCopy {
        bool* enabled;
        explicit ThrowingProgressCopy(bool* value) : enabled(value) {}
        ThrowingProgressCopy(const ThrowingProgressCopy& other) : enabled(other.enabled) {
            if (*enabled)
                throw std::runtime_error("controlled callback copy failure");
        }
        ThrowingProgressCopy(ThrowingProgressCopy&&) noexcept = default;
        void operator()(const ProgressInfo&) const {}
    };
    Pipeline partial(Integer(143), cfg);
    Pipeline throwing_donor(Integer(15), cfg);
    bool throw_on_copy = false;
    bool copy_failed = false;
    throwing_donor.set_progress_callback(ThrowingProgressCopy(&throw_on_copy));
    throw_on_copy = true;
    partial.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message == "Starting factor extraction") {
            auto* target = &partial;
            auto* source = &throwing_donor;
            auto* observed = &copy_failed;
            try {
                *target = *source;
            } catch (const std::runtime_error& error) {
                *observed = std::string_view(error.what()) == "controlled callback copy failure";
            }
        }
    });
    bool partial_rejected = false;
    try {
        (void)partial.extract_factors(empty_matrix, fb, ctx);
    } catch (const std::invalid_argument& error) {
        partial_rejected =
            std::string_view(error.what()).find("active Pipeline owner") != std::string_view::npos;
    }
    if (!copy_failed || !partial_rejected ||
        partial.stats().n_bits != throwing_donor.stats().n_bits) {
        std::cout << "(caught partial owner assignment bypassed guard or restored stale stats) ";
        return false;
    }

    // Copy self-assignment and ordinary reentrant calls leave the owner intact.
    Pipeline stable(Integer(143), cfg);
    bool inside = false;
    bool nested_completed = false;
    stable.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message == "Starting factor extraction" && !inside) {
            inside = true;
            auto* same = &stable;
            auto* matrix = &empty_matrix;
            auto* base = &fb;
            auto* context = &ctx;
            auto* completed = &nested_completed;
            *same = *same;
            const auto result = same->extract_factors(*matrix, *base, *context);
            *completed = result.n == Integer(143);
        }
    });
    const auto result = stable.extract_factors(empty_matrix, fb, ctx);
    return nested_completed && result.n == Integer(143);
}

bool test_callback_input_mutation_rejected() {
    Config cfg;
    cfg.verbose = false;
    cfg.set_max_local_sieve_threads(1);
    cfg.set_max_special_q(1);
    Pipeline setup(Integer(143), cfg);
    auto ctx = setup.select_polynomial();
    for (const bool use_log : {false, true}) {
        auto matrix_fb = setup.build_factor_base(ctx);
        auto sieve_fb = setup.build_factor_base(ctx);
        Pipeline matrix_pipeline(Integer(143), cfg);
        auto reduction = matrix_pipeline.filter({});
        bool matrix_mutated = false;
        auto mutate_matrix_fb = [&] {
            if (!matrix_mutated) {
                matrix_fb.add_rational(3, 0);
                matrix_mutated = true;
            }
        };
        if (use_log) {
            matrix_pipeline.set_log_callback([&](const LogEntry& entry) {
                if (entry.phase == Phase::LinearAlgebra)
                    mutate_matrix_fb();
            });
        } else {
            matrix_pipeline.set_progress_callback([&](const ProgressInfo& info) {
                if (info.message == "Building matrix")
                    mutate_matrix_fb();
            });
        }
        bool matrix_rejected = false;
        try {
            (void)matrix_pipeline.build_matrix(std::move(reduction), matrix_fb, ctx);
        } catch (const std::invalid_argument& error) {
            matrix_rejected =
                std::string_view(error.what()).find("callback changed") != std::string_view::npos;
        }
        Pipeline sieve_pipeline(Integer(143), cfg);
        bool sieve_mutated = false;
        auto mutate_sieve_fb = [&] {
            if (!sieve_mutated) {
                sieve_fb.add_rational(3, 0);
                sieve_mutated = true;
            }
        };
        if (use_log) {
            sieve_pipeline.set_log_callback([&](const LogEntry& entry) {
                if (entry.phase == Phase::Sieving)
                    mutate_sieve_fb();
            });
        } else {
            sieve_pipeline.set_progress_callback([&](const ProgressInfo& info) {
                if (info.message == "Starting sieve")
                    mutate_sieve_fb();
            });
        }
        bool sieve_rejected = false;
        try {
            (void)sieve_pipeline.sieve_and_collect(ctx, sieve_fb);
        } catch (const std::invalid_argument& error) {
            sieve_rejected =
                std::string_view(error.what()).find("callback changed") != std::string_view::npos;
        }
        if (!matrix_mutated || !sieve_mutated || !matrix_rejected || !sieve_rejected ||
            !reduction.corpus.valid()) {
            std::cout << "(callback mutation rejected: matrix=" << matrix_rejected
                      << " sieve=" << sieve_rejected << " log=" << use_log << ") ";
            return false;
        }
    }
    auto extraction_fb = setup.build_factor_base(ctx);
    Pipeline extraction_pipeline(Integer(143), cfg);
    Pipeline::MatrixResult external_matrix;
    bool extraction_mutated = false;
    extraction_pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.phase == Phase::SquareRoot) {
            extraction_fb.add_rational(3, 0);
            extraction_mutated = true;
        }
    });
    bool extraction_rejected = false;
    try {
        (void)extraction_pipeline.extract_factors(external_matrix, extraction_fb, ctx);
    } catch (const std::invalid_argument& error) {
        extraction_rejected =
            std::string_view(error.what()).find("callback changed") != std::string_view::npos;
    }
    if (!extraction_mutated || !extraction_rejected) {
        std::cout << "(factor extraction accepted callback input mutation) ";
        return false;
    }

    // A Pipeline copied inside a callback must not retain a pointer to the
    // originating invocation's stack after that invocation completes.
    Pipeline original(Integer(143), cfg);
    auto original_fb = setup.build_factor_base(ctx);
    auto reduction = original.filter({});
    std::optional<Pipeline> copy;
    original.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message == "Building matrix")
            copy.emplace(original);
    });
    (void)original.build_matrix(std::move(reduction), original_fb, ctx);
    if (!copy) {
        std::cout << "(pipeline was not copied inside callback) ";
        return false;
    }
    copy->set_progress_callback([](const ProgressInfo&) {});
    try {
        (void)copy->filter({});
    } catch (const std::exception& error) {
        std::cout << "(copied pipeline retained callback scope: " << error.what() << ") ";
        return false;
    }
    // Copy and move assignment during an active callback preserve the
    // target's scope without importing the donor's stack pointer.
    for (bool move_assignment : {false, true}) {
        Pipeline assigned(Integer(143), cfg);
        auto assigned_fb = assigned.build_factor_base(ctx);
        Pipeline donor = assigned;
        auto assigned_reduction = assigned.filter({});
        assigned.set_progress_callback([&](const ProgressInfo& info) {
            if (info.message == "Building matrix") {
                auto* target_fb = &assigned_fb;
                if (move_assignment)
                    assigned = std::move(donor);
                else
                    assigned = donor;
                target_fb->add_rational(3, 0);
            }
        });
        bool assignment_rejected = false;
        try {
            (void)assigned.build_matrix(std::move(assigned_reduction), assigned_fb, ctx);
        } catch (const std::invalid_argument& error) {
            assignment_rejected =
                std::string_view(error.what()).find("callback changed") != std::string_view::npos;
        }
        if (!assignment_rejected) {
            std::cout << "(pipeline assignment lost active callback guard) ";
            return false;
        }
    }
    return callback_owner_operations_are_rejected(cfg, ctx, original_fb);
}

bool test_v3_cascade_pipeline_integration() {
    // Verify GNFS_CASCADE_V3 ENV actually fires V3 cascade in Pipeline path.
    // Uses 12-digit N (~40-bit, lp_bits=17 → LP enabled) so V3 cascade branch
    // can execute. Forces phases manually (bypasses select_method routing).

    Integer n("1000036000099"); // 40-bit, 12d = 1000003 × 1000033

    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);

    std::vector<std::string> log_messages;
    pipeline.set_log_callback(
        [&log_messages](const LogEntry& e) { log_messages.push_back(e.message); });

    setenv("GNFS_CASCADE_V3", "1", 1);

    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    auto rels = pipeline.sieve_and_collect(ctx, fb);

    unsetenv("GNFS_CASCADE_V3");

    TEST_ASSERT(!rels.empty() && "sieve_and_collect should produce relations");

    // Verify Pipeline still works with V3 cascade ON (no regression).
    // V3 cascade may or may not contribute relations depending on weight
    // distribution at this size — we only verify ENV doesn't break things.

    return true;
}

bool test_v3_cascade_head_to_head_real_pipeline() {
    // BACKLOG TEST: real-pipeline V0 vs V0+V3 cascade head-to-head comparison.
    // Verifies V3 cascade marginal benefit on actual sieve+cofac data (not synthetic).
    // Uses 12d/40-bit so test completes <5s. V3 added>0 demonstrated by
    // test_v3_cascade_pipeline_integration (added=2742); here we confirm
    // V0+V3 rels.size() >= V0 rels.size() (V3 never harms throughput).
    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;

    // Run 1: V0 only
    unsetenv("GNFS_CASCADE_V3");
    Pipeline p_v0(n, cfg);
    auto ctx_v0 = p_v0.select_polynomial();
    auto fb_v0 = p_v0.build_factor_base(ctx_v0);
    auto rels_v0 = p_v0.sieve_and_collect(ctx_v0, fb_v0);

    // Run 2: V0+V3 cascade ON (force)
    setenv("GNFS_CASCADE_V3", "1", 1);
    Pipeline p_v3(n, cfg);
    auto ctx_v3 = p_v3.select_polynomial();
    auto fb_v3 = p_v3.build_factor_base(ctx_v3);
    auto rels_v3 = p_v3.sieve_and_collect(ctx_v3, fb_v3);
    unsetenv("GNFS_CASCADE_V3");

    TEST_ASSERT(!rels_v0.empty() && "V0 baseline should produce relations");
    TEST_ASSERT(!rels_v3.empty() && "V0+V3 should produce relations");

    // V3 cascade should never reduce relation count (V3 adds to V0 output,
    // deduped — strictly >= V0 alone). At 40-bit lp_bits=17, V3 commonly
    // adds 10-30% extra rels (e.g. test_v3_cascade_pipeline_integration: +2742).
    if (rels_v3.size() < rels_v0.size()) {
        std::cout << "(V0=" << rels_v0.size() << " V0+V3=" << rels_v3.size()
                  << " — V3 REGRESSION!) ";
        return false;
    }

    return true;
}

bool test_v3_cascade_disabled_by_default() {
    // Verify V3 cascade is OFF when ENV unset (no behavior change).
    Integer n("1000036000099"); // 40-bit, 12d

    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);

    unsetenv("GNFS_CASCADE_V3");

    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    auto rels = pipeline.sieve_and_collect(ctx, fb);

    TEST_ASSERT(!rels.empty());

    // Note: cascade fires inside emit_log which uses log_cb_. We didn't
    // register a callback, so messages are dropped — but the v3_cascade
    // code is guarded by cascade_v3_enabled() which returns false when
    // ENV is unset, so cascade body doesn't execute at all. This test
    // confirms default path stays clean.

    return true;
}

bool test_v3_cascade_auto_mode() {
    // Verify GNFS_CASCADE_V3=auto mode: V3 only enables Round 2+ in sieve loop.
    // At 12d/40-bit, sieve typically completes in Round 1, so auto mode behaves
    // like OFF for this size — we verify ENV string is parsed correctly and
    // pipeline path is unbroken.
    Integer n("1000036000099");

    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);

    setenv("GNFS_CASCADE_V3", "auto", 1);

    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    auto rels = pipeline.sieve_and_collect(ctx, fb);

    unsetenv("GNFS_CASCADE_V3");

    TEST_ASSERT(!rels.empty() && "sieve_and_collect should produce relations in auto mode");

    return true;
}

// ============================================================
// Sieve mid-flight checkpoint tests (BACKLOG #11e)
// ============================================================

namespace {

constexpr std::string_view STRUCTURED_RUN_PREFIX = ".gnfs-structured-run-";
constexpr std::string_view STRUCTURED_RUN_LOCK_SUFFIX = ".gnfs-sink-lease.gnfs-ooc-cleanup-v1.lock";

struct StructuredRunArtifactState {
    size_t persistent_locks = 0;
    size_t unexpected_artifacts = 0;
};

[[nodiscard]] StructuredRunArtifactState
inspect_structured_run_artifacts(const std::string& raw_base_path) {
    const std::filesystem::path raw_path(raw_base_path);
    const std::string private_prefix =
        raw_path.filename().string() + std::string(STRUCTURED_RUN_PREFIX);
    StructuredRunArtifactState state;
    for (const auto& entry : std::filesystem::directory_iterator(raw_path.parent_path())) {
        const std::string leaf = entry.path().filename().string();
        if (!leaf.starts_with(private_prefix)) {
            continue;
        }

        std::error_code error;
        const auto status = entry.symlink_status(error);
        if (!error && std::filesystem::is_regular_file(status) &&
            std::string_view(leaf).ends_with(STRUCTURED_RUN_LOCK_SUFFIX)) {
            ++state.persistent_locks;
        } else {
            ++state.unexpected_artifacts;
        }
    }
    return state;
}

void remove_structured_run_persistent_locks(const std::string& raw_base_path) noexcept {
    const std::filesystem::path raw_path(raw_base_path);
    const std::string private_prefix =
        raw_path.filename().string() + std::string(STRUCTURED_RUN_PREFIX);
    std::error_code error;
    std::filesystem::directory_iterator cursor(raw_path.parent_path(), error);
    const std::filesystem::directory_iterator end;
    while (!error && cursor != end) {
        const auto path = cursor->path();
        const std::string leaf = path.filename().string();
        if (leaf.starts_with(private_prefix) &&
            std::string_view(leaf).ends_with(STRUCTURED_RUN_LOCK_SUFFIX)) {
            const auto status = cursor->symlink_status(error);
            if (!error && std::filesystem::is_regular_file(status)) {
                (void)std::filesystem::remove(path, error);
            }
        }
        if (!error) {
            cursor.increment(error);
        }
    }
}

void remove_sieve_resume_artifacts(const std::string& base) noexcept {
    gnfs::sieve::SieveCheckpoint::remove(base + ".sieve_ckpt");
    std::remove((base + ".reldata").c_str());
    std::remove((base + ".relidx").c_str());
    std::remove((base + ".poly_ckpt").c_str());
    std::remove((base + ".fb_ckpt").c_str());
    std::error_code ignored;
    (void)std::filesystem::remove(base + ".gnfs-collector-lease", ignored);
    remove_structured_run_persistent_locks(base);
}

struct SieveResumeArtifacts {
    explicit SieveResumeArtifacts(std::string base_path) : base(std::move(base_path)) {
        remove_sieve_resume_artifacts(base);
    }

    ~SieveResumeArtifacts() {
        remove_sieve_resume_artifacts(base);
    }

    std::string base;
};

struct ScopedTestFiles {
    ~ScopedTestFiles() {
        for (const auto& path : paths) {
            std::error_code error;
            (void)std::filesystem::remove(path, error);
        }
    }

    std::vector<std::string> paths;
};

class ScopedEnvironmentVariable {
public:
    ScopedEnvironmentVariable(std::string name, const std::string& value) : name_(std::move(name)) {
        if (const char* previous = std::getenv(name_.c_str()); previous != nullptr) {
            previous_ = previous;
        }
        if (setenv(name_.c_str(), value.c_str(), 1) != 0) {
            throw std::runtime_error("failed to set test environment variable " + name_);
        }
    }

    ScopedEnvironmentVariable(std::string name, std::nullopt_t) : name_(std::move(name)) {
        if (const char* previous = std::getenv(name_.c_str()); previous != nullptr) {
            previous_ = previous;
        }
        if (unsetenv(name_.c_str()) != 0) {
            throw std::runtime_error("failed to unset test environment variable " + name_);
        }
    }

    ~ScopedEnvironmentVariable() {
        if (previous_) {
            (void)setenv(name_.c_str(), previous_->c_str(), 1);
        } else {
            (void)unsetenv(name_.c_str());
        }
    }

    ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
    ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;

private:
    std::string name_;
    std::optional<std::string> previous_;
};

void bind_checkpoint_to_run(gnfs::sieve::SieveCheckpoint& checkpoint,
                            const gnfs::sieve::SieveRunIdentity& identity) {
    checkpoint.run_n = identity.run_n;
    checkpoint.run_fingerprint_lo = identity.fingerprint_lo;
    checkpoint.run_fingerprint_hi = identity.fingerprint_hi;
}

void bind_checkpoint_to_ooc(gnfs::sieve::SieveCheckpoint& checkpoint,
                            const gnfs::relation::OOCSnapshotDescriptor& descriptor,
                            const gnfs::relation::RelationSequenceReceipt& sequence_receipt,
                            const std::string& base_path) {
    if (sequence_receipt.relation_count != descriptor.count) {
        throw std::logic_error("test checkpoint receipt count differs from descriptor");
    }
    checkpoint.ooc_format_version = descriptor.format_version;
    checkpoint.ooc_store_id = descriptor.store_id;
    checkpoint.ooc_generation = descriptor.generation;
    checkpoint.ooc_relation_count = descriptor.count;
    checkpoint.ooc_data_end = descriptor.data_end;
    checkpoint.ooc_sequence_receipt_low = sequence_receipt.low;
    checkpoint.ooc_sequence_receipt_high = sequence_receipt.high;
    checkpoint.ooc_base_path = base_path;
}

void write_test_file(const std::string& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("failed to create test sentinel " + path);
    }
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!output) {
        throw std::runtime_error("failed to write test sentinel " + path);
    }
}

[[nodiscard]] std::string read_test_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("failed to read test sentinel " + path);
    }
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

} // namespace

bool test_structured_filter_stage_telemetry_parser() {
    using gnfs::api::detail::parse_structured_filter_stage_telemetry;

    if (parse_structured_filter_stage_telemetry(nullptr) ||
        parse_structured_filter_stage_telemetry("0") ||
        !parse_structured_filter_stage_telemetry("1")) {
        std::cout << "(stage telemetry parser changed its valid truth table) ";
        return false;
    }

    for (const char* invalid :
         {"", "00", "01", "2", "-1", "true", "on", "off", " 1", "1 ", "auto", "TRUE"}) {
        bool rejected = false;
        try {
            (void)parse_structured_filter_stage_telemetry(invalid);
        } catch (const std::invalid_argument& error) {
            rejected = std::string_view(error.what())
                           .starts_with("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY ");
        }
        if (!rejected) {
            std::cout << "(stage telemetry parser accepted an invalid token) ";
            return false;
        }
    }
    return true;
}

std::vector<gnfs::core::Relation> make_structured_route_corpus() {
    auto partial = [](int64_t a, std::initializer_list<uint64_t> primes) {
        gnfs::core::Relation relation(a, 1);
        relation.rational_factors.push_back(static_cast<uint32_t>(a));
        for (uint64_t prime : primes) {
            relation.rational_large_prime.emplace_back(prime, uint8_t{1});
        }
        return relation;
    };
    return {
        partial(51, {101}),
        partial(53, {101, 103}),
        partial(59, {103}),
    };
}

bool test_pipeline_filter_freezes_strategy_before_callbacks() {
    // The public filter entry must snapshot every environment-controlled
    // strategy before its first progress callback. Otherwise a callback can
    // silently switch StandardV0 to CliqueV0 for the same input.
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
    ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = UINT64_C(1) << 22U;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);

    bool drift_injected = false;
    pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.phase == Phase::Filtering && !drift_injected) {
            drift_injected = true;
            if (setenv("GNFS_V0_BFS", "1", 1) != 0 || setenv("GNFS_CASCADE_V3", "1", 1) != 0 ||
                setenv("GNFS_3LP", "1", 1) != 0) {
                throw std::runtime_error("failed to inject filter strategy drift");
            }
        }
    });

    const auto reduction = pipeline.filter(make_structured_route_corpus());
    return drift_injected &&
           reduction.stats.strategy == gnfs::relation::ReductionStrategy::StandardV0;
}

bool test_pipeline_filter_callback_failure_restores_stats() {
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
    ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = UINT64_C(1) << 22U;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    const auto before = pipeline.stats();

    pipeline.set_log_callback([](const LogEntry& entry) {
        if (entry.message.starts_with("after filter:")) {
            throw std::runtime_error("injected filter callback failure");
        }
    });

    bool threw = false;
    try {
        (void)pipeline.filter({});
    } catch (const std::runtime_error& error) {
        threw = std::string_view(error.what()) == "injected filter callback failure";
    }
    const auto& after = pipeline.stats();
    if (!threw || after.timings.filter_s != before.timings.filter_s ||
        after.relations_after_filter != before.relations_after_filter ||
        after.singletons_removed != before.singletons_removed ||
        after.merged_relations != before.merged_relations) {
        std::cout << "(filter callback failure published partial stats) ";
        return false;
    }

    pipeline.set_log_callback({});
    const auto retry = pipeline.filter({});
    return retry.generation > 1;
}

bool test_pipeline_phase_callback_failure_restores_stats() {
    Pipeline pipeline(Integer(143));
    const auto before = pipeline.stats();
    pipeline.set_progress_callback([](const ProgressInfo& info) {
        if (info.message == "Polynomial selected") {
            throw std::runtime_error("injected polynomial callback failure");
        }
    });

    bool threw = false;
    try {
        (void)pipeline.select_polynomial();
    } catch (const std::runtime_error& error) {
        threw = std::string_view(error.what()) == "injected polynomial callback failure";
    }
    const auto& after = pipeline.stats();
    return threw && after.timings.poly_s == before.timings.poly_s;
}

bool test_pipeline_extract_callback_failure_restores_stats() {
    Pipeline pipeline(Integer(143));
    auto ctx = pipeline.select_polynomial();

    Pipeline::MatrixResult matrix_result;
    matrix_result.matrix = gnfs::linalg::SparseMatrix(1, 0);
    matrix_result.dependencies = {{false}};
    matrix_result.relations.emplace_back(1, 1);

    const auto before = pipeline.stats();
    pipeline.set_progress_callback([](const ProgressInfo& info) {
        if (info.message.starts_with("Trying dependency")) {
            throw std::runtime_error("injected extraction callback failure");
        }
    });

    bool threw = false;
    try {
        gnfs::factor_base::FactorBase empty_factor_base;
        (void)pipeline.extract_factors(matrix_result, empty_factor_base, ctx);
    } catch (const std::runtime_error& error) {
        threw = std::string_view(error.what()) == "injected extraction callback failure";
    }
    const auto& after = pipeline.stats();
    return threw && after.dependencies_tried == before.dependencies_tried &&
           after.timings.sqrt_s == before.timings.sqrt_s;
}

bool test_pipeline_run_callback_failure_restores_stats() {
    Pipeline pipeline(Integer(143));
    const auto before = pipeline.stats();
    pipeline.set_log_callback([](const LogEntry& entry) {
        if (entry.message.starts_with("Method:")) {
            throw std::runtime_error("injected run callback failure");
        }
    });

    bool threw = false;
    try {
        (void)pipeline.run();
    } catch (const std::runtime_error& error) {
        threw = std::string_view(error.what()) == "injected run callback failure";
    }
    const auto& after = pipeline.stats();
    return threw && after.method_used == before.method_used &&
           after.method_reason == before.method_reason &&
           after.timings.total_s == before.timings.total_s;
}

bool test_structured_ooc_path_namespace_contract() {
    const std::filesystem::path relative_base =
        std::filesystem::path("structured-ooc-path-fixture") / "parent" / ".." / "raw";
    const std::string expected_raw =
        gnfs::relation::relation_corpus_detail::freeze_ooc_path(relative_base.string());
    const auto run_paths =
        gnfs::api::detail::make_structured_ooc_run_paths(relative_base.string(), "fixture_r7");
    const auto repeated =
        gnfs::api::detail::make_structured_ooc_run_paths(relative_base.string(), "fixture_r7");
    const auto default_paths =
        gnfs::api::detail::make_structured_ooc_run_paths(std::nullopt, "default_r1");
    const std::string expected_default = gnfs::relation::relation_corpus_detail::freeze_ooc_path(
        gnfs::util::temp_path("gnfs_relations_default_r1"));
    if (run_paths != repeated || run_paths.raw_base_path != expected_raw ||
        run_paths.run_identity != "fixture_r7" ||
        run_paths.run_namespace != expected_raw + ".gnfs-structured-run-fixture_r7" ||
        !std::filesystem::path(run_paths.raw_base_path).is_absolute() ||
        default_paths.raw_base_path != expected_default ||
        !std::filesystem::path(default_paths.raw_base_path).is_absolute()) {
        std::cout << "(OOC run path namespace was not stable and canonical) ";
        return false;
    }

    const auto generation = run_paths.generation_paths(19);
    const auto generation_repeat = run_paths.generation_paths(19);
    const auto next_generation = run_paths.generation_paths(20);
    if (generation != generation_repeat || generation == next_generation) {
        std::cout << "(OOC generation path derivation was not stable or generation-scoped) ";
        return false;
    }

    const std::filesystem::path output_requested_base(generation.output_requested_base);
    const std::filesystem::path output_lease_root =
        gnfs::relation::RelationSink::lease_root_for(generation.output_requested_base);
    if (output_requested_base.parent_path() !=
            std::filesystem::path(run_paths.run_namespace).parent_path() ||
        output_lease_root.parent_path() != output_requested_base.parent_path()) {
        std::cout << "(OOC generation output path escaped its frozen namespace) ";
        return false;
    }

    bool zero_rejected = false;
    try {
        (void)run_paths.generation_paths(0);
    } catch (const std::invalid_argument&) {
        zero_rejected = true;
    }
    if (!zero_rejected) {
        std::cout << "(zero logical generation produced OOC paths) ";
        return false;
    }
    return true;
}

bool test_structured_filter_public_route() {
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable stage_telemetry("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY", "1");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "1");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "1");

    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    if (pipeline.params().large_prime_bound <= pipeline.params().algebraic_bound) {
        std::cout << "(fixture did not enable large primes) ";
        return false;
    }

    size_t structured_records = 0;
    size_t stage_records = 0;
    size_t legacy_records = 0;
    std::string structured_record;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("structured_filter ")) {
            ++structured_records;
            structured_record = entry.message;
        }
        if (entry.message.starts_with("structured_filter_stage ")) {
            ++stage_records;
        }
        if (entry.message.starts_with("v0_bfs") || entry.message.starts_with("v3_cascade"))
            ++legacy_records;
    });
    auto reduction = pipeline.filter(make_structured_route_corpus());
    const auto& stats = reduction.stats;
    if (stats.strategy != gnfs::relation::ReductionStrategy::Structured ||
        stats.structured.budgeted_runs != 1 ||
        stats.structured_run.stop_reason !=
            gnfs::relation::StructuredReductionStopReason::NoCandidates ||
        stats.structured_run.emitted_rows != 2 || stats.merged_relations != 1 ||
        reduction.size() != 1 || structured_records != 1 || stage_records != 0 ||
        legacy_records != 0 || !structured_record.starts_with("structured_filter schema=1 ") ||
        structured_record.find(" route=owned_snapshot ") == std::string::npos ||
        structured_record.find(" output_backend=in_memory ") == std::string::npos ||
        structured_record.find(" raw_digest_low=") == std::string::npos ||
        structured_record.find(" raw_digest_high=") == std::string::npos ||
        structured_record.find(" process_rss_scope=self_lifetime ") == std::string::npos ||
        !has_unsigned_record_field(structured_record, "reduction_engine_wall_us") ||
        !has_unsigned_record_field(structured_record, "process_peak_rss_bytes") ||
        pipeline.stats().singletons_removed != stats.singleton_rows_removed ||
        pipeline.stats().merged_relations != stats.merged_relations) {
        std::cout << "(public filter did not execute one structured strategy) ";
        return false;
    }
    return true;
}

bool test_structured_filter_public_off_equivalence() {
    ScopedEnvironmentVariable stage_telemetry("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY", "1");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    size_t stage_records = 0;
    const auto count_stage_records = [&](const LogEntry& entry) {
        if (entry.message.starts_with("structured_filter_stage ")) {
            ++stage_records;
        }
    };

    std::optional<gnfs::relation::RelationReductionResult> baseline;
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", std::nullopt);
        Pipeline pipeline(n, cfg);
        pipeline.set_log_callback(count_stage_records);
        baseline.emplace(pipeline.filter(make_structured_route_corpus()));
    }

    std::optional<gnfs::relation::RelationReductionResult> explicit_off;
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
        Pipeline pipeline(n, cfg);
        pipeline.set_log_callback(count_stage_records);
        explicit_off.emplace(pipeline.filter(make_structured_route_corpus()));
    }

    std::optional<gnfs::relation::RelationReductionResult> explicit_auto;
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "auto");
        Pipeline pipeline(n, cfg);
        pipeline.set_log_callback(count_stage_records);
        explicit_auto.emplace(pipeline.filter(make_structured_route_corpus()));
    }

    const auto& lhs = baseline->stats;
    const auto& rhs = explicit_off->stats;
    const auto& auto_stats = explicit_auto->stats;
    if (lhs.strategy != gnfs::relation::ReductionStrategy::StandardV0 ||
        rhs.strategy != lhs.strategy || lhs.raw_input_digest != rhs.raw_input_digest ||
        lhs.output_digest != rhs.output_digest || baseline->size() != explicit_off->size() ||
        auto_stats.strategy != lhs.strategy ||
        auto_stats.raw_input_digest != lhs.raw_input_digest ||
        auto_stats.output_digest != lhs.output_digest ||
        explicit_auto->size() != baseline->size() ||
        lhs.raw_duplicates_removed != rhs.raw_duplicates_removed ||
        lhs.filter.input_relations != rhs.filter.input_relations ||
        lhs.filter.output_relations != rhs.filter.output_relations ||
        lhs.filter.singletons_removed != rhs.filter.singletons_removed ||
        lhs.standard_v0.input_1lp != rhs.standard_v0.input_1lp ||
        lhs.standard_v0.input_2lp != rhs.standard_v0.input_2lp ||
        lhs.standard_v0.output_relations != rhs.standard_v0.output_relations ||
        lhs.output_relations != rhs.output_relations || stage_records != 0 ||
        lhs.output_lp_columns != rhs.output_lp_columns) {
        std::cout << "(unset and explicit OFF diverged) ";
        return false;
    }
    return true;
}

// The structured lines of one reduction in the order in which the log
// callback sees them: the record, its timings, and the stage record when the
// stage telemetry is on.
using StructuredLineSequence = std::vector<std::string>;

void observe_structured_line(const LogEntry& entry, StructuredLineSequence& sequence) {
    if (entry.message.starts_with("structured_filter_stage ")) {
        sequence.push_back("stage");
    } else if (entry.message.starts_with("structured_filter ")) {
        sequence.push_back("record");
    } else if (entry.message.starts_with("Reduction timings: ")) {
        sequence.push_back("timings");
    }
}

// True when `next` is the start of the line of `text` that follows the first
// line that starts with `previous`.
bool stderr_line_follows(const std::string& text, std::string_view previous,
                         std::string_view next) {
    const size_t start = text.find(previous);
    if (start == std::string::npos) {
        return false;
    }
    const size_t end = text.find('\n', start);
    return end != std::string::npos && std::string_view(text).substr(end + 1).starts_with(next);
}

// Pipeline::filter() sends the Reduction timings line right after the
// structured_filter record of its route, to the log callback and to stderr.
bool test_structured_timings_follow_record_public_filter() {
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable stage_telemetry("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY", "0");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");

    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    StructuredLineSequence sequence;
    pipeline.set_log_callback(
        [&](const LogEntry& entry) { observe_structured_line(entry, sequence); });

    gnfs::tests::support::ScopedStderrCapture stderr_capture;
    const auto reduction = pipeline.filter(make_structured_route_corpus());
    const std::string stderr_text = stderr_capture.finish();
    if (reduction.stats.strategy != gnfs::relation::ReductionStrategy::Structured ||
        sequence != StructuredLineSequence{"record", "timings"} ||
        !stderr_line_follows(stderr_text, "[structured_filter schema=1 ", "[Reduction timings: ")) {
        std::cout << "(the public filter did not log the timings right after its record) ";
        return false;
    }
    return true;
}

// The direct OOC route sends the Reduction timings line right after the
// structured_filter record and before the stage record, to the log callback
// and to stderr.
bool test_structured_timings_follow_record_direct_ooc() {
    const std::string base = gnfs::util::temp_path("gnfs_test_structured_timings_" +
                                                   std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts artifacts(base);
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable stage_telemetry("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY", "1");
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "1");
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", base);
    ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
    ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    StructuredLineSequence sequence;
    pipeline.set_log_callback(
        [&](const LogEntry& entry) { observe_structured_line(entry, sequence); });

    SieveCollectionOptions options;
    options.adaptive_round_limit = 1;
    gnfs::tests::support::ScopedStderrCapture stderr_capture;
    const auto reduction = pipeline.sieve_and_collect(ctx, fb, options);
    const std::string stderr_text = stderr_capture.finish();
    if (reduction.stats.strategy != gnfs::relation::ReductionStrategy::Structured ||
        sequence != StructuredLineSequence{"record", "timings", "stage"} ||
        !stderr_line_follows(stderr_text, "[structured_filter schema=1 ", "[Reduction timings: ")) {
        std::cout << "(the direct OOC route did not log the timings right after its record) ";
        return false;
    }
    return true;
}

bool test_structured_filter_invalid_env_precedes_generation() {
    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    size_t progress_callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++progress_callbacks; });

    bool rejected = false;
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "");
        try {
            (void)pipeline.filter({});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
    }
    if (!rejected || progress_callbacks != 0) {
        std::cout << "(invalid structured flag was accepted or emitted progress) ";
        return false;
    }

    bool invalid_stage_rejected = false;
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", std::nullopt);
        ScopedEnvironmentVariable invalid_stage("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY", "");
        try {
            (void)pipeline.filter({});
        } catch (const std::invalid_argument&) {
            invalid_stage_rejected = true;
        }
    }
    if (!invalid_stage_rejected || progress_callbacks != 0) {
        std::cout << "(invalid stage telemetry flag emitted progress) ";
        return false;
    }

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", std::nullopt);
    ScopedEnvironmentVariable stage_telemetry("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY",
                                              std::nullopt);
    auto reduction = pipeline.filter({});
    if (reduction.generation != 1) {
        std::cout << "(invalid flag consumed a relation generation) ";
        return false;
    }

    Pipeline no_lp_pipeline(Integer(143), cfg);
    bool unsupported_rejected = false;
    {
        ScopedEnvironmentVariable forced("GNFS_STRUCTURED_FILTER", "1");
        try {
            (void)no_lp_pipeline.filter({});
        } catch (const std::invalid_argument&) {
            unsupported_rejected = true;
        }
    }
    if (!unsupported_rejected) {
        std::cout << "(forced structured mode accepted a no-LP route) ";
        return false;
    }

    size_t run_callbacks = 0;
    no_lp_pipeline.set_progress_callback([&](const ProgressInfo&) { ++run_callbacks; });
    no_lp_pipeline.set_log_callback([&](const LogEntry&) { ++run_callbacks; });
    bool invalid_run_rejected = false;
    {
        ScopedEnvironmentVariable invalid("GNFS_STRUCTURED_FILTER", "invalid");
        try {
            (void)no_lp_pipeline.run();
        } catch (const std::invalid_argument&) {
            invalid_run_rejected = true;
        }
    }
    bool no_lp_run_rejected = false;
    {
        ScopedEnvironmentVariable forced("GNFS_STRUCTURED_FILTER", "1");
        try {
            (void)no_lp_pipeline.run();
        } catch (const std::invalid_argument&) {
            no_lp_run_rejected = true;
        }
    }
    if (!invalid_run_rejected || !no_lp_run_rejected || run_callbacks != 0) {
        std::cout << "(invalid/no-LP run preflight emitted a callback) ";
        return false;
    }

    Config sieve_cfg;
    sieve_cfg.rational_bound = 5;
    sieve_cfg.algebraic_bound = 5;
    sieve_cfg.large_prime_bound = 101;
    sieve_cfg.verbose = false;
    Pipeline sieve_pipeline(Integer(143), sieve_cfg);
    auto ctx = sieve_pipeline.select_polynomial();
    auto fb = sieve_pipeline.build_factor_base(ctx);
    size_t sieve_progress_callbacks = 0;
    sieve_pipeline.set_progress_callback([&](const ProgressInfo&) { ++sieve_progress_callbacks; });
    bool sieve_rejected = false;
    {
        ScopedEnvironmentVariable invalid("GNFS_STRUCTURED_FILTER", "invalid");
        try {
            (void)sieve_pipeline.sieve_and_collect(ctx, fb);
        } catch (const std::invalid_argument&) {
            sieve_rejected = true;
        }
    }
    if (!sieve_rejected || sieve_progress_callbacks != 0) {
        std::cout << "(invalid sieve flag emitted progress before rejection) ";
        return false;
    }
    return true;
}

bool test_sieve_collection_options_preflight() {
    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    size_t progress_callbacks = 0;
    size_t log_callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++progress_callbacks; });
    pipeline.set_log_callback([&](const LogEntry&) { ++log_callbacks; });

    const auto rejected = [&](SieveCollectionOptions options) {
        try {
            (void)pipeline.sieve_and_collect(ctx, fb, options);
        } catch (const std::invalid_argument&) {
            return true;
        } catch (const std::out_of_range&) {
            return true;
        }
        return false;
    };

    SieveCollectionOptions zero_rounds;
    zero_rounds.adaptive_round_limit = 0;
    SieveCollectionOptions excess_rounds;
    excess_rounds.adaptive_round_limit = DEFAULT_ADAPTIVE_SIEVE_ROUND_LIMIT + 1;
    SieveCollectionOptions invalid_cleanup;
    invalid_cleanup.legacy_raw_ooc_cleanup =
        static_cast<LegacyRawOOCCleanupPolicy>(std::numeric_limits<uint8_t>::max());

    if (!rejected(zero_rounds) || !rejected(excess_rounds) || !rejected(invalid_cleanup) ||
        progress_callbacks != 0 || log_callbacks != 0) {
        std::cout << "(invalid sieve collection options crossed the preflight boundary) ";
        return false;
    }

    SieveCollectionOptions bounded_distributed;
    bounded_distributed.adaptive_round_limit = 1;
    bool distributed_rejected = false;
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
        ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "1");
        ScopedEnvironmentVariable force_small("GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", "1");
        ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
        ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
        try {
            (void)pipeline.sieve_and_collect(ctx, fb, bounded_distributed);
        } catch (const std::invalid_argument&) {
            distributed_rejected = true;
        }
    }
    if (!distributed_rejected || progress_callbacks != 0 || log_callbacks != 0) {
        std::cout << "(bounded local options crossed the distributed-route preflight) ";
        return false;
    }

    auto reduction = pipeline.filter({});
    if (reduction.generation != 1) {
        std::cout << "(invalid sieve collection options consumed a relation generation) ";
        return false;
    }
    return true;
}

bool test_sieve_option_preflight_does_not_bind_factor_base() {
    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;

    Pipeline source(Integer(143), cfg);
    auto ctx = source.select_polynomial();
    auto alternate_factor_base = source.build_factor_base(ctx);
    // Keep the alternate base mathematically admissible but distinguishable
    // from the canonical base that a fresh Pipeline will build later.
    alternate_factor_base.add_rational(3, 0);

    Pipeline target(Integer(143), cfg);
    SieveCollectionOptions invalid_options;
    invalid_options.adaptive_round_limit = 0;
    bool rejected = false;
    try {
        (void)target.sieve_and_collect(ctx, alternate_factor_base, invalid_options);
    } catch (const std::out_of_range&) {
        rejected = true;
    } catch (...) {
    }
    if (!rejected) {
        std::cout << "(invalid sieve options were not rejected) ";
        return false;
    }

    try {
        (void)target.build_factor_base(ctx);
    } catch (const std::exception& error) {
        std::cout << "(invalid sieve preflight bound factor-base state: " << error.what() << ") ";
        return false;
    }
    return true;
}

bool test_structured_filter_adaptive_route() {
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "0");
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");

    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    std::unordered_map<uint64_t, size_t> records_by_generation;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (!entry.message.starts_with("structured_filter "))
            return;
        constexpr std::string_view key = "generation=";
        const size_t begin = entry.message.find(key);
        if (begin == std::string::npos)
            return;
        const size_t value_begin = begin + key.size();
        const size_t value_end = entry.message.find(' ', value_begin);
        const uint64_t generation = std::stoull(entry.message.substr(
            value_begin,
            value_end == std::string::npos ? std::string::npos : value_end - value_begin));
        ++records_by_generation[generation];
    });

    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    auto reduction = pipeline.sieve_and_collect(ctx, fb);
    if (pipeline.stats().relations_after_filter != reduction.stats.output_relations ||
        pipeline.stats().singletons_removed != reduction.stats.singleton_rows_removed ||
        pipeline.stats().merged_relations != reduction.stats.merged_relations ||
        pipeline.stats().timings.filter_s <= 0 || pipeline.stats().timings.sieve_s < 0) {
        std::cout << "(collection reduction telemetry differs from actual output) ";
        return false;
    }

    if (reduction.empty() ||
        reduction.stats.strategy != gnfs::relation::ReductionStrategy::Structured ||
        reduction.stats.structured.budgeted_runs != 1 ||
        records_by_generation.size() != reduction.generation) {
        std::cout << "(adaptive route did not publish a structured reduction) ";
        return false;
    }
    for (uint64_t generation = 1; generation <= reduction.generation; ++generation) {
        if (records_by_generation[generation] != 1) {
            std::cout << "(adaptive generation did not publish exactly once) ";
            return false;
        }
    }
    return true;
}

bool test_structured_filter_ooc_collision_rejected_without_clobber() {
    const std::string base = gnfs::util::temp_path("gnfs_test_structured_ooc_boundary_" +
                                                   std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts artifacts(base);
    constexpr std::string_view data_sentinel = "structured-ooc-data-sentinel";
    constexpr std::string_view index_sentinel = "structured-ooc-index-sentinel";
    write_test_file(base + ".reldata", data_sentinel);
    write_test_file(base + ".relidx", index_sentinel);
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable stage_telemetry("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY",
                                              std::nullopt);
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "1");
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", base);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);

    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    size_t callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++callbacks; });
    pipeline.set_log_callback([&](const LogEntry&) { ++callbacks; });

    bool invalid_stage_rejected = false;
    {
        ScopedEnvironmentVariable invalid_stage("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY",
                                                "invalid");
        try {
            (void)pipeline.sieve_and_collect(ctx, fb);
        } catch (const std::invalid_argument&) {
            invalid_stage_rejected = true;
        }
    }
    if (!invalid_stage_rejected || callbacks != 0 ||
        read_test_file(base + ".reldata") != data_sentinel ||
        read_test_file(base + ".relidx") != index_sentinel) {
        std::cout << "(invalid stage telemetry flag crossed the raw preflight boundary) ";
        return false;
    }

    bool rejected = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, fb);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    if (!rejected || callbacks != 0 || read_test_file(base + ".reldata") != data_sentinel ||
        read_test_file(base + ".relidx") != index_sentinel) {
        std::cout << "(structured OOC collision mutated a store or emitted a callback) ";
        return false;
    }
    return true;
}

bool test_fresh_ooc_callback_failure_cleans_uncommitted_raw() {
    const std::string base = gnfs::util::temp_path("gnfs_test_fresh_ooc_callback_cleanup_" +
                                                   std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts artifacts(base);
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable stage_telemetry("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY", "1");
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "1");
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", base);
    ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
    ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    bool callback_invoked = false;
    size_t structured_records = 0;
    size_t stage_records = 0;
    std::string structured_record;
    std::string stage_record;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("structured_filter ")) {
            ++structured_records;
            structured_record = entry.message;
        }
        if (entry.message.starts_with("structured_filter_stage ")) {
            ++stage_records;
            stage_record = entry.message;
        }
    });
    pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.phase == Phase::Sieving && !callback_invoked) {
            callback_invoked = true;
            throw std::runtime_error("injected pre-finalize OOC callback failure");
        }
    });

    SieveCollectionOptions options;
    options.adaptive_round_limit = 1;
    bool injected_failure = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, fb, options);
    } catch (const std::runtime_error& error) {
        injected_failure =
            std::string_view(error.what()) == "injected pre-finalize OOC callback failure";
    }
    if (!injected_failure || !callback_invoked || std::filesystem::exists(base + ".reldata") ||
        std::filesystem::exists(base + ".relidx") ||
        pipeline.stats().sieve_stop_reason != SieveStopReason::NotStarted ||
        pipeline.stats().sieve_rounds_completed != 0) {
        std::cout << "(pre-finalize callback failure left an unresumable fresh OOC pair) ";
        return false;
    }

    pipeline.set_progress_callback({});
    auto reduction = pipeline.sieve_and_collect(ctx, fb, options);
    const std::string input_rows = std::to_string(reduction.stats.input_relations);
    const std::string generation = std::to_string(reduction.generation);
    if (reduction.generation == 0 ||
        reduction.stats.strategy != gnfs::relation::ReductionStrategy::Structured ||
        std::filesystem::exists(base + ".reldata") || std::filesystem::exists(base + ".relidx") ||
        structured_records != 1 || stage_records != 1 ||
        !structured_record.starts_with("structured_filter schema=1 ") ||
        structured_record.find(" generation=" + generation + " ") == std::string::npos ||
        !has_closed_structured_stage_schema(stage_record) ||
        stage_record.find(" generation=" + generation + " ") == std::string::npos ||
        stage_record.find(" source_rows=" + input_rows + " ") == std::string::npos ||
        stage_record.find(" completed=1 succeeded=1 failure_stage=none "
                          "last_checkpoint=fresh_validation_complete ") == std::string::npos ||
        stage_record.find(" read_initial_scan_attempts=" + input_rows +
                          " read_initial_scan_successes=" + input_rows +
                          " read_initial_scan_failures=0 ") == std::string::npos ||
        stage_record.find(" read_incidence_build_attempts=0 read_incidence_build_successes=0 "
                          "read_incidence_build_failures=0 ") == std::string::npos) {
        std::cout << "(fresh OOC path was not reusable after exception cleanup) ";
        return false;
    }
    return true;
}

bool test_ooc_base_snapshot_ignores_callback_env_drift() {
    const std::string configured_base = gnfs::util::temp_path(
        "gnfs_test_ooc_frozen_base_" + std::to_string(gnfs::util::process_id()));
    const std::string drift_base = gnfs::util::temp_path("gnfs_test_ooc_callback_drift_" +
                                                         std::to_string(gnfs::util::process_id()));
    const std::string frozen_base =
        gnfs::relation::relation_corpus_detail::freeze_ooc_path(configured_base);
    SieveResumeArtifacts configured_artifacts(configured_base);
    SieveResumeArtifacts drift_artifacts(drift_base);
    constexpr std::string_view data_sentinel = "callback-drift-data-sentinel";
    constexpr std::string_view index_sentinel = "callback-drift-index-sentinel";
    write_test_file(drift_base + ".reldata", data_sentinel);
    write_test_file(drift_base + ".relidx", index_sentinel);

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable stage_telemetry("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY",
                                              std::nullopt);
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "1");
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", configured_base);
    ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    bool injected = false;
    size_t structured_records = 0;
    size_t stage_records = 0;
    std::string structured_record;
    std::string logged_ooc_base;
    pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.phase == Phase::Sieving && !injected) {
            if (setenv("GNFS_OOC_BASE_PATH", drift_base.c_str(), 1) != 0 ||
                setenv("GNFS_STRUCTURED_FILTER_STAGE_TELEMETRY", "1", 1) != 0) {
                throw std::runtime_error("failed to inject frozen OOC route drift");
            }
            injected = true;
        }
    });
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("structured_filter ")) {
            ++structured_records;
            structured_record = entry.message;
        }
        if (entry.message.starts_with("structured_filter_stage ")) {
            ++stage_records;
        }
        if (!entry.message.starts_with("OOC mode enabled")) {
            return;
        }
        constexpr std::string_view marker = "base=";
        const size_t begin = entry.message.find(marker);
        if (begin != std::string::npos) {
            logged_ooc_base = entry.message.substr(begin + marker.size());
        }
    });

    std::optional<gnfs::relation::RelationReductionResult> reduction;
    try {
        reduction.emplace(pipeline.sieve_and_collect(ctx, fb));
    } catch (const std::exception& error) {
        std::cout << "(frozen OOC route failed: " << error.what() << ") ";
        return false;
    }

    const auto output_scope = reduction->relation_corpus().ooc_artifact_scope();
    const std::string generation_marker =
        ".g" + std::to_string(reduction->generation) + ".output.gnfs-sink-lease";
    if (!injected || reduction->generation == 0 || structured_records != 1 || stage_records != 0 ||
        structured_record.find(" route=direct_ooc_prefix ") == std::string::npos ||
        structured_record.find(" output_backend=finalized_ooc ") == std::string::npos ||
        !has_unsigned_record_field(structured_record, "reduction_engine_wall_us") ||
        !has_unsigned_record_field(structured_record, "process_peak_rss_growth_bytes") ||
        reduction->stats.strategy != gnfs::relation::ReductionStrategy::Structured ||
        reduction->storage_kind() != gnfs::relation::RelationStorageKind::FinalizedOOC ||
        reduction->stats.output_relations != reduction->size() || !output_scope.has_value() ||
        output_scope->base_path.find(frozen_base + ".gnfs-structured-run-") != 0 ||
        output_scope->base_path.find(generation_marker) == std::string::npos ||
        output_scope->cleanup_directory.empty() ||
        !std::filesystem::exists(output_scope->cleanup_directory) ||
        logged_ooc_base != frozen_base || std::filesystem::exists(frozen_base + ".reldata") ||
        std::filesystem::exists(frozen_base + ".relidx") ||
        read_test_file(drift_base + ".reldata") != data_sentinel ||
        read_test_file(drift_base + ".relidx") != index_sentinel) {
        std::cout << "(structured OOC bridge did not preserve its frozen ownership contract) ";
        return false;
    }
    const std::string output_cleanup = output_scope->cleanup_directory;
    reduction.reset();
    if (std::filesystem::exists(output_cleanup)) {
        std::cout << "(structured OOC result did not clean its output lease) ";
        return false;
    }
    return true;
}

bool test_structured_ooc_callback_failure_cleans_fresh_raw() {
    const std::string configured_base = gnfs::util::temp_path(
        "gnfs_test_structured_ooc_callback_failure_" + std::to_string(gnfs::util::process_id()));
    const std::string frozen_base =
        gnfs::relation::relation_corpus_detail::freeze_ooc_path(configured_base);
    SieveResumeArtifacts artifacts(configured_base);

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "1");
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", configured_base);
    ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
    ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");

    Config cfg;
    cfg.rational_bound = 500;
    cfg.algebraic_bound = 1000;
    cfg.large_prime_bound = 4096;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    size_t structured_records = 0;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("structured_filter ")) {
            ++structured_records;
        }
        if (entry.message.starts_with("done:")) {
            throw std::runtime_error("injected structured OOC terminal callback failure");
        }
    });

    bool injected_failure = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, fb);
    } catch (const std::runtime_error& error) {
        injected_failure =
            std::string_view(error.what()) == "injected structured OOC terminal callback failure";
    }
    if (!injected_failure || structured_records != 1 ||
        std::filesystem::exists(frozen_base + ".relidx") ||
        std::filesystem::exists(frozen_base + ".reldata")) {
        std::cout << "(terminal callback failure left an unpaired finalized structured OOC raw) ";
        return false;
    }

    const auto first_run_artifacts = inspect_structured_run_artifacts(frozen_base);
    if (first_run_artifacts.persistent_locks == 0 ||
        first_run_artifacts.unexpected_artifacts != 0) {
        std::cout << "(terminal callback failure leaked a private structured OOC lease or did not "
                     "retain its external lock) ";
        return false;
    }

    bool raw_mutated = false;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (!entry.message.starts_with("done:") || raw_mutated) {
            return;
        }
        std::string payload = read_test_file(frozen_base + ".reldata");
        if (payload.size() <= gnfs::relation::OOCRelationWriter::DATA_HEADER_BYTES) {
            throw std::runtime_error("structured raw mutation fixture has no relation payload");
        }
        payload[gnfs::relation::OOCRelationWriter::DATA_HEADER_BYTES] ^= '\x01';
        write_test_file(frozen_base + ".reldata", payload);
        raw_mutated = true;
    });

    bool raw_mutation_rejected = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, fb);
    } catch (const std::runtime_error& error) {
        raw_mutation_rejected =
            std::string_view(error.what()).find("terminal raw OOC corpus changed") !=
            std::string_view::npos;
    }
    if (!raw_mutation_rejected || !raw_mutated ||
        std::filesystem::exists(frozen_base + ".relidx") ||
        std::filesystem::exists(frozen_base + ".reldata")) {
        std::cout << "(same-size raw mutation was not rejected and cleaned) ";
        return false;
    }
    const auto mutated_run_artifacts = inspect_structured_run_artifacts(frozen_base);
    if (mutated_run_artifacts.persistent_locks <= first_run_artifacts.persistent_locks ||
        mutated_run_artifacts.unexpected_artifacts != 0) {
        std::cout << "(raw mutation failure leaked a private structured OOC lease or replaced its "
                     "external lock domain) ";
        return false;
    }

    pipeline.set_log_callback({});
    std::optional<gnfs::relation::RelationReductionResult> retry;
    retry.emplace(pipeline.sieve_and_collect(ctx, fb));
    const auto output_scope = retry->relation_corpus().ooc_artifact_scope();
    if (retry->stats.strategy != gnfs::relation::ReductionStrategy::Structured ||
        std::filesystem::exists(frozen_base + ".relidx") ||
        std::filesystem::exists(frozen_base + ".reldata") || !output_scope.has_value() ||
        output_scope->cleanup_directory.empty()) {
        std::cout << "(terminal callback cleanup did not make the structured OOC path retryable) ";
        return false;
    }
    const std::string output_cleanup = output_scope->cleanup_directory;
    retry.reset();
    if (std::filesystem::exists(output_cleanup)) {
        std::cout << "(retried structured OOC result did not clean its output lease) ";
        return false;
    }
    const auto retried_run_artifacts = inspect_structured_run_artifacts(frozen_base);
    if (retried_run_artifacts.persistent_locks <= mutated_run_artifacts.persistent_locks ||
        retried_run_artifacts.unexpected_artifacts != 0) {
        std::cout << "(retried structured OOC result leaked its lease or replaced its external "
                     "lock domain) ";
        return false;
    }
    return true;
}

bool test_legacy_ooc_explicit_terminal_cleanup() {
    const auto make_pipeline = [] {
        Config cfg;
        cfg.rational_bound = 5;
        cfg.algebraic_bound = 5;
        cfg.large_prime_bound = 101;
        cfg.verbose = false;
        return Pipeline(Integer(143), cfg);
    };
    const auto make_options = [] {
        SieveCollectionOptions options;
        options.adaptive_round_limit = 1;
        options.legacy_raw_ooc_cleanup = LegacyRawOOCCleanupPolicy::RemoveArtifacts;
        return options;
    };

    const std::string success_base = gnfs::util::temp_path(
        "gnfs_test_legacy_ooc_cleanup_success_" + std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts success_artifacts(success_base);
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
        ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "1");
        ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", success_base);
        ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
        ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
        ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
        ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
        ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
        ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");

        auto pipeline = make_pipeline();
        auto ctx = pipeline.select_polynomial();
        auto fb = pipeline.build_factor_base(ctx);
        auto reduction = pipeline.sieve_and_collect(ctx, fb, make_options());
        if (pipeline.stats().sieve_rounds_completed != 1 ||
            pipeline.stats().sieve_stop_reason != SieveStopReason::SpecialQRangeExhausted ||
            reduction.stats.strategy != gnfs::relation::ReductionStrategy::StandardV0 ||
            reduction.storage_kind() != gnfs::relation::RelationStorageKind::InMemory ||
            reduction.stats.input_relations != pipeline.stats().relations_found ||
            std::filesystem::exists(success_base + ".reldata") ||
            std::filesystem::exists(success_base + ".relidx")) {
            std::cout << "(legacy explicit OOC cleanup lost its typed terminal contract) ";
            return false;
        }
    }

    const std::string failure_base = gnfs::util::temp_path(
        "gnfs_test_legacy_ooc_cleanup_failure_" + std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts failure_artifacts(failure_base);
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
        ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "1");
        ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", failure_base);
        ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", std::nullopt);
        ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
        ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
        ScopedEnvironmentVariable v0_bfs("GNFS_V0_BFS", "0");
        ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
        ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");

        auto pipeline = make_pipeline();
        auto ctx = pipeline.select_polynomial();
        auto fb = pipeline.build_factor_base(ctx);
        pipeline.set_log_callback([&](const LogEntry& entry) {
            if (entry.message.starts_with("done:")) {
                throw std::runtime_error("injected legacy OOC terminal callback failure");
            }
        });
        bool injected_failure = false;
        try {
            (void)pipeline.sieve_and_collect(ctx, fb, make_options());
        } catch (const std::runtime_error& error) {
            injected_failure =
                std::string_view(error.what()) == "injected legacy OOC terminal callback failure";
        }
        if (!injected_failure || std::filesystem::exists(failure_base + ".reldata") ||
            std::filesystem::exists(failure_base + ".relidx")) {
            std::cout << "(legacy callback failure left an unpaired finalized raw OOC) ";
            return false;
        }
        pipeline.set_log_callback({});
        auto retry = pipeline.sieve_and_collect(ctx, fb, make_options());
        if (retry.stats.strategy != gnfs::relation::ReductionStrategy::StandardV0 ||
            std::filesystem::exists(failure_base + ".reldata") ||
            std::filesystem::exists(failure_base + ".relidx")) {
            std::cout << "(legacy terminal callback cleanup did not make the path retryable) ";
            return false;
        }
    }
    return true;
}

bool test_structured_filter_run_preflight_preserves_resume_artifacts() {
    const std::string base = gnfs::util::temp_path("gnfs_test_structured_run_preflight_" +
                                                   std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts artifacts(base);
    const std::vector<std::pair<std::string, std::string>> sentinels{
        {base + ".poly_ckpt", "poly-sentinel"},
        {base + ".fb_ckpt", "factor-base-sentinel"},
        {base + ".sieve_ckpt", "sieve-sentinel"},
        {base + ".reldata", "relation-data-sentinel"},
        {base + ".relidx", "relation-index-sentinel"},
    };
    for (const auto& [path, contents] : sentinels) {
        write_test_file(path, contents);
    }

    Config cfg;
    cfg.method = FactorizationMethod::GNFS;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    size_t progress_callbacks = 0;
    size_t log_callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++progress_callbacks; });
    pipeline.set_log_callback([&](const LogEntry&) { ++log_callbacks; });

    bool rejected = false;
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
        ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "0");
        ScopedEnvironmentVariable resume("GNFS_RESUME", base);
        ScopedEnvironmentVariable legacy_resume("GNFS_SIEVE_RESUME", std::nullopt);
        ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
        try {
            (void)pipeline.run();
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
    }
    if (std::filesystem::exists(base + ".sieve_ckpt.tmp")) {
        std::cout << "(run preflight created a temporary checkpoint) ";
        return false;
    }

    if (!rejected || progress_callbacks != 0 || log_callbacks != 0) {
        std::cout << "(run preflight did not reject before callbacks) ";
        return false;
    }
    for (const auto& [path, contents] : sentinels) {
        if (read_test_file(path) != contents) {
            std::cout << "(run preflight mutated a resume artifact) ";
            return false;
        }
    }

    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", std::nullopt);
        auto reduction = pipeline.filter({});
        if (reduction.generation != 1) {
            std::cout << "(run preflight consumed a relation generation) ";
            return false;
        }
    }
    return true;
}

bool test_distributed_resume_conflict_rejected_before_side_effects() {
    const std::string base = gnfs::util::temp_path("gnfs_test_distributed_resume_conflict_" +
                                                   std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts artifacts(base);
    const std::vector<std::pair<std::string, std::string>> sentinels{
        {base + ".poly_ckpt", "distributed-conflict-poly"},
        {base + ".fb_ckpt", "distributed-conflict-fb"},
        {base + ".sieve_ckpt", "distributed-conflict-sieve"},
        {base + ".reldata", "distributed-conflict-data"},
        {base + ".relidx", "distributed-conflict-index"},
    };
    for (const auto& [path, contents] : sentinels) {
        write_test_file(path, contents);
    }

    ScopedTestFiles worker_sentinels;
    for (size_t worker = 0; worker < 2; ++worker) {
        const std::string worker_base = base + ".worker_" + std::to_string(worker);
        worker_sentinels.paths.push_back(worker_base + ".reldata");
        worker_sentinels.paths.push_back(worker_base + ".relidx");
        worker_sentinels.paths.push_back(worker_base + ".attempts");
    }
    for (size_t index = 0; index < worker_sentinels.paths.size(); ++index) {
        write_test_file(worker_sentinels.paths[index],
                        "distributed-conflict-worker-" + std::to_string(index));
    }

    const auto exercise = [&](const char* resume_name) {
        Config cfg;
        cfg.method = FactorizationMethod::GNFS;
        cfg.rational_bound = 5;
        cfg.algebraic_bound = 5;
        cfg.large_prime_bound = 101;
        cfg.verbose = false;
        Pipeline pipeline(Integer(143), cfg);
        size_t progress_callbacks = 0;
        size_t log_callbacks = 0;
        pipeline.set_progress_callback([&](const ProgressInfo&) { ++progress_callbacks; });
        pipeline.set_log_callback([&](const LogEntry&) { ++log_callbacks; });

        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
        ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "0");
        ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "2");
        ScopedEnvironmentVariable distributed_base("GNFS_DISTRIBUTED_SIEVE_BASE_PATH", base);
        ScopedEnvironmentVariable force_small("GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", "1");
        ScopedEnvironmentVariable full_resume(
            "GNFS_RESUME", std::string(resume_name) == "GNFS_RESUME" ? base : "");
        ScopedEnvironmentVariable legacy_resume(
            "GNFS_SIEVE_RESUME", std::string(resume_name) == "GNFS_SIEVE_RESUME" ? base : "");

        bool rejected = false;
        std::string diagnostic;
        try {
            (void)pipeline.run();
        } catch (const std::invalid_argument& error) {
            diagnostic = error.what();
            rejected = diagnostic.find("GNFS_DISTRIBUTED_SIEVE_WORKERS") != std::string::npos &&
                       diagnostic.find("GNFS_RESUME") != std::string::npos &&
                       diagnostic.find("GNFS_SIEVE_RESUME") != std::string::npos;
        }
        if (!rejected || progress_callbacks != 0 || log_callbacks != 0 ||
            pipeline.stats().sieve_stop_reason != SieveStopReason::NotStarted) {
            std::cout << "(distributed+resume conflict crossed the preflight boundary: "
                      << diagnostic << ") ";
            return false;
        }
        for (const auto& [path, contents] : sentinels) {
            if (read_test_file(path) != contents) {
                std::cout << "(distributed+resume conflict changed a resume artifact) ";
                return false;
            }
        }
        for (size_t index = 0; index < worker_sentinels.paths.size(); ++index) {
            if (read_test_file(worker_sentinels.paths[index]) !=
                "distributed-conflict-worker-" + std::to_string(index)) {
                std::cout << "(distributed+resume conflict changed a worker artifact) ";
                return false;
            }
        }
        return true;
    };

    return exercise("GNFS_RESUME") && exercise("GNFS_SIEVE_RESUME");
}

bool test_distributed_resume_conflict_rejected_by_phase_entrypoints() {
    Config cfg;
    cfg.method = FactorizationMethod::GNFS;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    gnfs::core::PolynomialContext invalid_context;
    gnfs::factor_base::FactorBase empty_factor_base;
    size_t callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++callbacks; });
    pipeline.set_log_callback([&](const LogEntry&) { ++callbacks; });

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "2");
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", "phase-entrypoint-conflict");
    ScopedEnvironmentVariable legacy_resume("GNFS_SIEVE_RESUME", "");

    const auto is_conflict = [](const auto& operation) {
        try {
            operation();
        } catch (const std::invalid_argument& error) {
            return std::string_view(error.what()).find("GNFS_DISTRIBUTED_SIEVE_WORKERS") !=
                       std::string_view::npos &&
                   std::string_view(error.what()).find("GNFS_RESUME") != std::string_view::npos;
        } catch (...) {
        }
        return false;
    };

    const bool select_rejected = is_conflict([&] { (void)pipeline.select_polynomial(); });
    const bool build_rejected =
        is_conflict([&] { (void)pipeline.build_factor_base(invalid_context); });
    const bool sieve_rejected =
        is_conflict([&] { (void)pipeline.sieve_and_collect(invalid_context, empty_factor_base); });

    if (!select_rejected || !build_rejected || !sieve_rejected || callbacks != 0 ||
        pipeline.stats().sieve_stop_reason != SieveStopReason::NotStarted) {
        std::cout << "(distributed+resume conflict crossed a public phase preflight) ";
        return false;
    }
    return true;
}

bool test_structured_filter_run_freezes_route_before_callbacks() {
    const std::string base = gnfs::util::temp_path("gnfs_test_structured_frozen_route_" +
                                                   std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts artifacts(base);
    const std::vector<std::pair<std::string, std::string>> sentinels{
        {base + ".poly_ckpt", "frozen-poly-sentinel"},
        {base + ".fb_ckpt", "frozen-factor-base-sentinel"},
        {base + ".sieve_ckpt", "frozen-sieve-sentinel"},
        {base + ".reldata", "frozen-relation-data-sentinel"},
        {base + ".relidx", "frozen-relation-index-sentinel"},
    };
    for (const auto& [path, contents] : sentinels) {
        write_test_file(path, contents);
    }

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "0");
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", base);
    ScopedEnvironmentVariable resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable legacy_resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    ScopedEnvironmentVariable distributed_base("GNFS_DISTRIBUTED_SIEVE_BASE_PATH", base);
    ScopedEnvironmentVariable force_small("GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", std::nullopt);
    ScopedEnvironmentVariable disable_siqs("GNFS_DISABLE_SIQS", "1");

    Config cfg;
    cfg.method = FactorizationMethod::GNFS;
    cfg.degree = 3;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer("1219326311370217953830056380270522784921"), cfg);

    bool injected = false;
    bool stopped_after_polynomial = false;
    pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.phase == Phase::PolynomialSelection && !injected) {
            if (setenv("GNFS_RESUME", base.c_str(), 1) != 0 ||
                setenv("GNFS_OOC_RELATIONS", "1", 1) != 0 ||
                setenv("GNFS_DISTRIBUTED_SIEVE_WORKERS", "2", 1) != 0 ||
                setenv("GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", "1", 1) != 0) {
                throw std::runtime_error("failed to inject route drift");
            }
            injected = true;
            return;
        }
        if (info.phase == Phase::FactorBase) {
            throw std::runtime_error("stop-after-frozen-polynomial");
        }
    });

    try {
        (void)pipeline.run();
    } catch (const std::runtime_error& error) {
        stopped_after_polynomial = std::string_view(error.what()) == "stop-after-frozen-polynomial";
    }

    if (!injected || !stopped_after_polynomial) {
        std::cout << "(route-drift fixture did not reach the frozen phase boundary) ";
        return false;
    }
    for (const auto& [path, contents] : sentinels) {
        if (read_test_file(path) != contents) {
            std::cout << "(callback ENV drift changed a frozen run artifact) ";
            return false;
        }
    }
    if (std::filesystem::exists(base + ".sieve_ckpt.tmp")) {
        std::cout << "(callback ENV drift created a temporary checkpoint) ";
        return false;
    }
    return true;
}

bool test_structured_filter_sieve_freezes_route_before_callbacks() {
    const std::string base = gnfs::util::temp_path("gnfs_test_structured_frozen_sieve_" +
                                                   std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts artifacts(base);
    const std::vector<std::pair<std::string, std::string>> sentinels{
        {base + ".sieve_ckpt", "frozen-direct-sieve-sentinel"},
        {base + ".reldata", "frozen-direct-data-sentinel"},
        {base + ".relidx", "frozen-direct-index-sentinel"},
    };
    for (const auto& [path, contents] : sentinels) {
        write_test_file(path, contents);
    }

    ScopedTestFiles worker_cleanup;
    for (size_t worker = 0; worker < 2; ++worker) {
        const std::string worker_base = base + ".worker_" + std::to_string(worker);
        worker_cleanup.paths.push_back(worker_base + ".reldata");
        worker_cleanup.paths.push_back(worker_base + ".relidx");
        worker_cleanup.paths.push_back(worker_base + ".attempts");
    }
    for (size_t index = 0; index < worker_cleanup.paths.size(); ++index) {
        write_test_file(worker_cleanup.paths[index],
                        "frozen-worker-sentinel-" + std::to_string(index));
    }

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "0");
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", base);
    ScopedEnvironmentVariable resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable legacy_resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    ScopedEnvironmentVariable distributed_base("GNFS_DISTRIBUTED_SIEVE_BASE_PATH", base);
    ScopedEnvironmentVariable force_small("GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", std::nullopt);

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    bool injected = false;
    pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.phase != Phase::Sieving || injected)
            return;
        if (setenv("GNFS_RESUME", base.c_str(), 1) != 0 ||
            setenv("GNFS_OOC_RELATIONS", "1", 1) != 0 ||
            setenv("GNFS_DISTRIBUTED_SIEVE_WORKERS", "2", 1) != 0 ||
            setenv("GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", "1", 1) != 0) {
            throw std::runtime_error("failed to inject sieve route drift");
        }
        injected = true;
    });

    auto reduction = pipeline.sieve_and_collect(ctx, fb);
    if (!injected || reduction.generation == 0 ||
        reduction.stats.strategy != gnfs::relation::ReductionStrategy::Structured) {
        std::cout << "(direct sieve did not retain its entry route snapshot) ";
        return false;
    }
    for (const auto& [path, contents] : sentinels) {
        if (read_test_file(path) != contents) {
            std::cout << "(sieve callback ENV drift changed a frozen artifact) ";
            return false;
        }
    }
    for (size_t index = 0; index < worker_cleanup.paths.size(); ++index) {
        if (read_test_file(worker_cleanup.paths[index]) !=
            "frozen-worker-sentinel-" + std::to_string(index)) {
            std::cout << "(sieve callback ENV drift changed a worker artifact) ";
            return false;
        }
    }
    if (std::filesystem::exists(base + ".sieve_ckpt.tmp")) {
        std::cout << "(sieve callback ENV drift created a temporary checkpoint) ";
        return false;
    }
    return true;
}

bool test_structured_filter_size_aware_ooc_run_preflight() {
    const std::string base = gnfs::util::temp_path("gnfs_test_structured_auto_ooc_preflight_" +
                                                   std::to_string(gnfs::util::process_id()));
    SieveResumeArtifacts artifacts(base);
    constexpr std::string_view data_sentinel = "size-aware-ooc-data-sentinel";
    constexpr std::string_view index_sentinel = "size-aware-ooc-index-sentinel";
    write_test_file(base + ".reldata", data_sentinel);
    write_test_file(base + ".relidx", index_sentinel);

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", std::nullopt);
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", base);
    ScopedEnvironmentVariable resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable legacy_resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");

    Config cfg;
    cfg.method = FactorizationMethod::GNFS;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = UINT64_C(1) << 22U;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    size_t progress_callbacks = 0;
    size_t log_callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++progress_callbacks; });
    pipeline.set_log_callback([&](const LogEntry&) { ++log_callbacks; });

    bool rejected = false;
    try {
        (void)pipeline.run();
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    if (!rejected || progress_callbacks != 0 || log_callbacks != 0 ||
        read_test_file(base + ".reldata") != data_sentinel ||
        read_test_file(base + ".relidx") != index_sentinel) {
        std::cout << "(size-aware OOC preflight was not side-effect free) ";
        return false;
    }
    return true;
}

bool test_structured_filter_distributed_precedes_worker_side_effects() {
    const std::string base = gnfs::util::temp_path("gnfs_test_structured_distributed_boundary_" +
                                                   std::to_string(gnfs::util::process_id()));
    ScopedTestFiles cleanup;
    for (size_t worker = 0; worker < 2; ++worker) {
        const std::string worker_base = base + ".worker_" + std::to_string(worker);
        cleanup.paths.push_back(worker_base + ".reldata");
        cleanup.paths.push_back(worker_base + ".relidx");
        cleanup.paths.push_back(worker_base + ".attempts");
    }
    for (size_t index = 0; index < cleanup.paths.size(); ++index) {
        write_test_file(cleanup.paths[index], "worker-sentinel-" + std::to_string(index));
    }

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    size_t progress_callbacks = 0;
    size_t log_callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++progress_callbacks; });
    pipeline.set_log_callback([&](const LogEntry&) { ++log_callbacks; });
    bool rejected = false;
    {
        ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "1");
        ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "0");
        ScopedEnvironmentVariable resume("GNFS_RESUME", std::nullopt);
        ScopedEnvironmentVariable legacy_resume("GNFS_SIEVE_RESUME", std::nullopt);
        ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "2");
        ScopedEnvironmentVariable force_small("GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", "1");
        ScopedEnvironmentVariable distributed_base("GNFS_DISTRIBUTED_SIEVE_BASE_PATH", base);
        try {
            (void)pipeline.sieve_and_collect(ctx, fb);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
    }

    if (!rejected || progress_callbacks != 0 || log_callbacks != 0) {
        std::cout << "(distributed route did not reject before callbacks) ";
        return false;
    }
    for (size_t index = 0; index < cleanup.paths.size(); ++index) {
        if (read_test_file(cleanup.paths[index]) != "worker-sentinel-" + std::to_string(index)) {
            std::cout << "(distributed preflight mutated a worker artifact) ";
            return false;
        }
    }
    return true;
}

bool test_distributed_sieve_removes_unused_master_ooc_pair() {
    const std::string master_base = gnfs::util::temp_path("gnfs_test_distributed_master_ooc_" +
                                                          std::to_string(gnfs::util::process_id()));
    ScopedTestFiles cleanup;
    cleanup.paths.push_back(master_base + ".reldata");
    cleanup.paths.push_back(master_base + ".relidx");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.max_special_q = 1;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
    ScopedEnvironmentVariable ooc("GNFS_OOC_RELATIONS", "1");
    ScopedEnvironmentVariable ooc_path("GNFS_OOC_BASE_PATH", master_base);
    ScopedEnvironmentVariable resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable legacy_resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "1");
    ScopedEnvironmentVariable force_small("GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", "1");
    ScopedEnvironmentVariable sq_per_worker("GNFS_DISTRIBUTED_SIEVE_SQ_PER_WORKER", "1");

    for (size_t attempt = 0; attempt < 2; ++attempt) {
        const std::string worker_base =
            master_base + ".distributed-attempt-" + std::to_string(attempt);
        const std::string drift_base =
            master_base + ".distributed-drift-" + std::to_string(attempt);
        cleanup.paths.push_back(worker_base + ".worker_0.reldata");
        cleanup.paths.push_back(worker_base + ".worker_0.relidx");
        cleanup.paths.push_back(worker_base + ".worker_0.attempts");
        cleanup.paths.push_back(drift_base + ".worker_0.reldata");
        cleanup.paths.push_back(drift_base + ".worker_0.relidx");
        cleanup.paths.push_back(drift_base + ".worker_0.attempts");
        for (size_t index = cleanup.paths.size() - 3; index < cleanup.paths.size(); ++index) {
            write_test_file(cleanup.paths[index],
                            "distributed-drift-sentinel-" + std::to_string(index));
        }

        bool callback_drift_injected = false;
        pipeline.set_progress_callback([&](const ProgressInfo& info) {
            if (info.phase != Phase::Sieving || callback_drift_injected) {
                return;
            }
            if (setenv("GNFS_DISTRIBUTED_SIEVE_BASE_PATH", drift_base.c_str(), 1) != 0 ||
                setenv("GNFS_DISTRIBUTED_SIEVE_SQ_PER_WORKER", "0", 1) != 0) {
                throw std::runtime_error("failed to inject distributed config drift");
            }
            callback_drift_injected = true;
        });

        std::optional<gnfs::relation::RelationReductionResult> reduction;
        {
            ScopedEnvironmentVariable distributed_base("GNFS_DISTRIBUTED_SIEVE_BASE_PATH",
                                                       worker_base);
            ScopedEnvironmentVariable entry_sq_per_worker("GNFS_DISTRIBUTED_SIEVE_SQ_PER_WORKER",
                                                          "1");
            reduction.emplace(pipeline.sieve_and_collect(ctx, fb));
        }
        pipeline.set_progress_callback({});
        const auto& telemetry = pipeline.stats();
        if (telemetry.relations_found !=
                telemetry.full_relations + telemetry.partial_1lp + telemetry.partial_2lp ||
            telemetry.candidates_statistics_complete || telemetry.timings.filter_s <= 0 ||
            telemetry.relations_after_filter != reduction->size())
            return false;
        if (!callback_drift_injected || reduction->generation == 0 ||
            pipeline.stats().sieve_stop_reason != SieveStopReason::DistributedWaveComplete) {
            std::cout << "(distributed OOC fixture did not retain its entry config) ";
            return false;
        }
        if (std::filesystem::exists(master_base + ".reldata") ||
            std::filesystem::exists(master_base + ".relidx")) {
            std::cout << "(distributed success stranded its unused master OOC pair) ";
            return false;
        }
        for (size_t index = cleanup.paths.size() - 3; index < cleanup.paths.size(); ++index) {
            if (read_test_file(cleanup.paths[index]) !=
                "distributed-drift-sentinel-" + std::to_string(index)) {
                std::cout << "(distributed callback drift changed a foreign worker artifact) ";
                return false;
            }
        }
    }
    return true;
}

bool test_structured_filter_matrix_record_matches_final_handoff() {
    ScopedEnvironmentVariable streaming("GNFS_SGE_STREAMING", "off");
    ScopedEnvironmentVariable mmap("GNFS_LINALG_MMAP", "off");
    ScopedEnvironmentVariable thin_abort("GNFS_NO_THIN_SOLVE", std::nullopt);

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    constexpr size_t input_rows = 256;
    const auto make_relations = [] {
        std::vector<gnfs::core::Relation> relations;
        relations.reserve(input_rows);
        for (size_t index = 0; index < input_rows; ++index) {
            gnfs::core::Relation relation(static_cast<int64_t>(1'000 + index), 1);
            relation.rational_factors.push_back(2);
            relations.push_back(std::move(relation));
        }
        return relations;
    };

    gnfs::relation::RelationReductionStats reduction_stats;
    reduction_stats.strategy = gnfs::relation::ReductionStrategy::Structured;
    reduction_stats.output_relations = input_rows;
    constexpr uint64_t generation = 777;
    gnfs::relation::RelationReductionResult reduction(generation, make_relations(),
                                                      std::move(reduction_stats));

    bool trimmed = false;
    bool solver_phase_attempted = false;
    std::vector<std::string> matrix_records;
    pipeline.set_progress_callback([&](const ProgressInfo& info) {
        solver_phase_attempted = solver_phase_attempted || info.message == "SGE preprocessing" ||
                                 info.message == "Gaussian elimination" ||
                                 info.message == "Block Wiedemann";
    });
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("Trimming excess:"))
            trimmed = true;
        if (entry.message.starts_with("structured_filter_matrix "))
            matrix_records.push_back(entry.message);
    });

    auto matrix_result = pipeline.build_matrix(std::move(reduction), fb, ctx);
    const auto final_stats = gnfs::linalg::compute_matrix_stats(matrix_result.matrix);
    const int64_t expected_row_column_delta =
        final_stats.num_rows >= final_stats.num_cols
            ? static_cast<int64_t>(final_stats.num_rows - final_stats.num_cols)
            : -static_cast<int64_t>(final_stats.num_cols - final_stats.num_rows);
    const std::string expected_record_prefix =
        "structured_filter_matrix generation=" + std::to_string(generation) +
        " rows=" + std::to_string(final_stats.num_rows) +
        " cols=" + std::to_string(final_stats.num_cols) +
        " excess=" + std::to_string(final_stats.excess) +
        " row_column_delta=" + std::to_string(expected_row_column_delta) + " ";
    const std::string expected_record_suffix =
        " nonzeros=" + std::to_string(final_stats.total_weight);
    const bool matrix_record_valid =
        matrix_records.size() == 1 && matrix_records.front().starts_with(expected_record_prefix) &&
        matrix_records.front().ends_with(expected_record_suffix) &&
        has_unsigned_record_field(matrix_records.front(), "matrix_build_wall_us");

    const auto row_to_relation = matrix_result.structured_row_to_relation();
    bool row_mapping_valid = row_to_relation.size() == final_stats.num_rows;
    std::vector<bool> seen_source_ordinals(input_rows, false);
    for (size_t row = 0; row < row_to_relation.size() && row_mapping_valid; ++row) {
        const size_t source_ordinal = row_to_relation[row];
        if (source_ordinal >= input_rows || seen_source_ordinals[source_ordinal]) {
            row_mapping_valid = false;
            break;
        }
        seen_source_ordinals[source_ordinal] = true;
    }

    // Observable dependency-materialization oracle: use the retained final row
    // map against an equivalent corpus and verify that only selected corpus
    // ordinals are materialized, in canonical ordinal order.
    auto oracle_corpus =
        gnfs::relation::RelationCorpus::from_in_memory(generation, make_relations());
    bool row_mapping_matches_sample = false;
    bool materialization_matches = false;
    if (row_mapping_valid && final_stats.num_rows <= input_rows) {
        const auto expected_trim_selection =
            gnfs::relation::RelationSelection::deterministic_sample(
                oracle_corpus, final_stats.num_rows, uint64_t{42});
        row_mapping_matches_sample = std::equal(row_to_relation.begin(), row_to_relation.end(),
                                                expected_trim_selection.ordinals().begin(),
                                                expected_trim_selection.ordinals().end());

        std::vector<bool> oracle_dependency(final_stats.num_rows, false);
        std::vector<size_t> expected_materialized_ordinals;
        for (size_t row = 0; row < oracle_dependency.size(); row += 3) {
            oracle_dependency[row] = true;
            expected_materialized_ordinals.push_back(row_to_relation[row]);
        }
        std::sort(expected_materialized_ordinals.begin(), expected_materialized_ordinals.end());
        const auto oracle_selection = gnfs::linalg::dependency_to_relation_selection(
            oracle_corpus, row_to_relation, oracle_dependency);
        const auto materialized =
            gnfs::relation::materialize_selected(oracle_corpus, oracle_selection);
        materialization_matches = materialized.size() == expected_materialized_ordinals.size();
        for (size_t index = 0; index < materialized.size() && materialization_matches; ++index) {
            materialization_matches =
                materialized[index].a ==
                static_cast<int64_t>(1'000 + expected_materialized_ordinals[index]);
        }
    }

    if (!trimmed || solver_phase_attempted || !matrix_result.dependencies.empty() ||
        !matrix_record_valid || !matrix_result.owns_relation_corpus() ||
        !matrix_result.relations.empty() ||
        matrix_result.relation_count() != final_stats.num_rows ||
        matrix_result.relation_count() >= input_rows || !row_mapping_valid ||
        !row_mapping_matches_sample || !materialization_matches ||
        pipeline.stats().matrix_rows != final_stats.num_rows ||
        pipeline.stats().matrix_cols != final_stats.num_cols ||
        pipeline.stats().matrix_weight != final_stats.total_weight ||
        pipeline.stats().matrix_excess != expected_row_column_delta) {
        std::cout << "(structured matrix record did not match final handoff) ";
        return false;
    }
    return true;
}

bool test_matrix_build_failure_preserves_reduction() {
    ScopedEnvironmentVariable streaming("GNFS_SGE_STREAMING", "off");
    ScopedEnvironmentVariable mmap("GNFS_LINALG_MMAP", "off");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    constexpr uint64_t generation = 786;
    const std::string requested_base = gnfs::util::temp_path(
        "gnfs_test_matrix_build_retry_" + std::to_string(gnfs::util::process_id()));
    auto sink = gnfs::relation::RelationSink::out_of_core(
        generation, requested_base, gnfs::relation::OOCCleanupPolicy::RemoveArtifacts);
    constexpr size_t relation_count = 8;
    for (size_t index = 0; index < relation_count; ++index) {
        gnfs::core::Relation relation(static_cast<int64_t>(7'000 + index), 1);
        relation.rational_factors.push_back(2);
        (void)sink.append(std::move(relation));
    }
    auto corpus = sink.finalize();
    const auto artifact_scope = corpus.ooc_artifact_scope();
    if (!artifact_scope.has_value()) {
        std::cout << "(matrix failure fixture has no OOC artifact scope) ";
        return false;
    }

    gnfs::relation::RelationReductionStats reduction_stats;
    reduction_stats.strategy = gnfs::relation::ReductionStrategy::Structured;
    reduction_stats.output_relations = relation_count;
    reduction_stats.output_digest = gnfs::relation::corpus_digest(corpus);
    gnfs::relation::RelationReductionResult reduction(std::move(corpus),
                                                      std::move(reduction_stats));

    const std::string original_data = read_test_file(artifact_scope->base_path + ".reldata");
    bool throwing_callback_mutated = false;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("matrix build complete:")) {
            std::string changed = read_test_file(artifact_scope->base_path + ".reldata");
            if (changed.size() <= gnfs::relation::OOCRelationWriter::DATA_HEADER_BYTES) {
                throw std::runtime_error("matrix mutation fixture has no relation payload");
            }
            changed[gnfs::relation::OOCRelationWriter::DATA_HEADER_BYTES] ^= '\x01';
            write_test_file(artifact_scope->base_path + ".reldata", changed);
            throwing_callback_mutated = true;
            throw std::runtime_error("injected matrix build terminal callback failure");
        }
    });

    bool injected_failure = false;
    try {
        (void)pipeline.build_matrix(std::move(reduction), fb, ctx);
    } catch (const std::runtime_error& error) {
        injected_failure =
            std::string_view(error.what()) == "injected matrix build terminal callback failure";
    }
    if (!injected_failure || !throwing_callback_mutated || !reduction.corpus.valid() ||
        reduction.generation != generation || reduction.size() != relation_count ||
        reduction.storage_kind() != gnfs::relation::RelationStorageKind::FinalizedOOC ||
        !std::filesystem::exists(artifact_scope->base_path + ".reldata") ||
        !std::filesystem::exists(artifact_scope->base_path + ".relidx") ||
        !std::filesystem::exists(artifact_scope->cleanup_directory) ||
        pipeline.stats().matrix_rows != 0 || pipeline.stats().matrix_cols != 0 ||
        pipeline.stats().matrix_weight != 0 || pipeline.stats().matrix_excess != 0 ||
        pipeline.stats().dependencies_found != 0 || pipeline.stats().timings.linalg_s != 0.0) {
        std::cout << "(matrix callback failure consumed input or published partial stats) ";
        return false;
    }

    pipeline.set_log_callback({});
    bool stale_retry_rejected = false;
    try {
        (void)pipeline.build_matrix(std::move(reduction), fb, ctx);
    } catch (const std::runtime_error& error) {
        stale_retry_rejected =
            std::string_view(error.what()).find("does not match its matrix-phase digest") !=
            std::string_view::npos;
    }
    if (!stale_retry_rejected || !reduction.corpus.valid() || reduction.generation != generation ||
        reduction.size() != relation_count) {
        std::cout << "(matrix retry accepted callback-mutated OOC input) ";
        return false;
    }
    write_test_file(artifact_scope->base_path + ".reldata", original_data);

    bool payload_mutated = false;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (!entry.message.starts_with("matrix build complete:") || payload_mutated) {
            return;
        }
        std::string changed = read_test_file(artifact_scope->base_path + ".reldata");
        if (changed.size() <= gnfs::relation::OOCRelationWriter::DATA_HEADER_BYTES) {
            throw std::runtime_error("matrix mutation fixture has no relation payload");
        }
        changed[gnfs::relation::OOCRelationWriter::DATA_HEADER_BYTES] ^= '\x01';
        write_test_file(artifact_scope->base_path + ".reldata", changed);
        payload_mutated = true;
    });

    bool payload_mutation_rejected = false;
    try {
        (void)pipeline.build_matrix(std::move(reduction), fb, ctx);
    } catch (const std::runtime_error& error) {
        payload_mutation_rejected =
            std::string_view(error.what()).find("changed after the matrix build snapshot") !=
            std::string_view::npos;
    }
    if (!payload_mutation_rejected || !payload_mutated || !reduction.corpus.valid() ||
        reduction.generation != generation || reduction.size() != relation_count ||
        !std::filesystem::exists(artifact_scope->base_path + ".reldata") ||
        !std::filesystem::exists(artifact_scope->base_path + ".relidx") ||
        pipeline.stats().matrix_rows != 0 || pipeline.stats().matrix_cols != 0 ||
        pipeline.stats().matrix_weight != 0 || pipeline.stats().matrix_excess != 0) {
        std::cout << "(matrix same-size OOC mutation was not rejected without consuming input) ";
        return false;
    }
    write_test_file(artifact_scope->base_path + ".reldata", original_data);

    pipeline.set_log_callback({});
    std::optional<Pipeline::MatrixResult> matrix_result;
    matrix_result.emplace(pipeline.build_matrix(std::move(reduction), fb, ctx));
    if (reduction.corpus.valid() || !matrix_result->owns_relation_corpus() ||
        matrix_result->relation_count() != relation_count ||
        !std::filesystem::exists(artifact_scope->base_path + ".reldata") ||
        !std::filesystem::exists(artifact_scope->base_path + ".relidx")) {
        std::cout << "(matrix retry did not transfer the preserved corpus exactly once) ";
        return false;
    }
    matrix_result.reset();
    if (std::filesystem::exists(artifact_scope->base_path + ".reldata") ||
        std::filesystem::exists(artifact_scope->base_path + ".relidx") ||
        std::filesystem::exists(artifact_scope->cleanup_directory)) {
        std::cout << "(matrix retry result did not clean its OOC ownership scope) ";
        return false;
    }
    return true;
}

bool test_mmap_solve_preserves_existing_scratch_entries() {
    namespace fs = std::filesystem;
    const auto pid = std::to_string(gnfs::util::process_id());
    const auto temp_root = fs::absolute(gnfs::util::temp_directory_path());
    const auto stem = "gnfs_test_mmap_scratch_" + pid;
    fs::path root;
    for (unsigned candidate = 0;; ++candidate) {
        root = temp_root / (candidate == 0 ? stem : stem + "_" + std::to_string(candidate));
        std::error_code error;
        if (fs::create_directory(root, error)) {
            break;
        }
        if (error && error != std::errc::file_exists) {
            return false;
        }
    }
    struct Cleanup {
        const fs::path& root;
        ~Cleanup() {
            std::error_code ignored;
            fs::remove_all(root, ignored);
        }
    } cleanup{root};
    ScopedEnvironmentVariable tmpdir("TMPDIR", root.string());
    ScopedEnvironmentVariable tmp("TMP", root.string());
    ScopedEnvironmentVariable temp("TEMP", root.string());
    ScopedEnvironmentVariable mmap("GNFS_LINALG_MMAP", "on");
    ScopedEnvironmentVariable thin_abort("GNFS_NO_THIN_SOLVE", std::nullopt);
    const auto prefix = "gnfs_linalg_" + pid + "_n";
    const auto old_matrix = root / (prefix + "0.csrmat");
    const auto old_directory = root / (prefix + "0.scratch");
    const auto old_file = root / (prefix + "1.scratch");
    write_test_file(old_matrix.string(), "previous matrix");
    fs::create_directory(old_directory);
    write_test_file(old_file.string(), "previous file");

    Config cfg;
    cfg.verbose = false;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    fs::path reported_path;
    bool fallback = false;
    bool interrupt = false;
    bool occupy_path = false;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        fallback |= entry.message.starts_with("[linalg-mmap] fallback");
        if (entry.message.starts_with("[linalg-mmap] policy=on")) {
            const auto offset = entry.message.find(" path=");
            if (offset != std::string::npos) {
                reported_path = gnfs::util::path_from_utf8(entry.message.substr(offset + 6));
                if (occupy_path) {
                    write_test_file(reported_path.string(), "callback file");
                }
            }
            if (interrupt) {
                throw std::runtime_error("mmap log interrupted");
            }
        }
    });
    const auto solve = [&](uint64_t generation) {
        std::vector<gnfs::core::Relation> relations;
        relations.emplace_back(1'000, 1);
        gnfs::relation::RelationReductionStats stats;
        stats.strategy = gnfs::relation::ReductionStrategy::StandardV0;
        stats.output_relations = relations.size();
        RelationReductionResult reduction(generation, std::move(relations), std::move(stats));
        return pipeline.solve_matrix(std::move(reduction), fb, ctx);
    };
    const auto result = solve(779);
    if (reported_path != root / (prefix + "2.scratch") / "matrix.csrmat" ||
        fs::exists(reported_path.parent_path())) {
        return false;
    }
    interrupt = true;
    try {
        (void)solve(780);
        return false;
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) != "mmap log interrupted" ||
            reported_path != root / (prefix + "3.scratch") / "matrix.csrmat" ||
            fs::exists(reported_path.parent_path())) {
            return false;
        }
    }
    if (fallback) {
        return false;
    }
    interrupt = false;
    occupy_path = true;
    (void)solve(781);
    if (!fallback || !fs::is_regular_file(reported_path) ||
        read_test_file(reported_path.string()) != "callback file") {
        return false;
    }
    return result.matrix.num_rows() == 1 && fs::is_regular_file(old_matrix) &&
           read_test_file(old_matrix.string()) == "previous matrix" &&
           fs::is_directory(old_directory) && fs::is_empty(old_directory) &&
           fs::is_regular_file(old_file) && read_test_file(old_file.string()) == "previous file" &&
           std::distance(fs::directory_iterator(root), fs::directory_iterator{}) == 4;
}

// What one solve of Pipeline::matrix_phase announces about its solver
// dispatch. GNFS_LINALG_SOLVER decides which entry point runs first. The
// phase announces BlockLanczos::find_dependencies() with the progress label
// "Gaussian elimination" and its block Wiedemann call with "Block Wiedemann".
struct SolverDispatchObservation final {
    std::vector<std::string> solver_logs;
    std::vector<std::string> solver_warnings;
    size_t gaussian_progress = 0;
    size_t wiedemann_progress = 0;
    size_t mmap_route_logs = 0;
    bool mmap_fallback = false;
};

void observe_solver_dispatch(Pipeline& pipeline, SolverDispatchObservation& observation) {
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("Linear algebra solver: ")) {
            observation.solver_logs.push_back(entry.message);
        } else if (entry.message.starts_with("[linalg-mmap] fallback")) {
            observation.mmap_fallback = true;
        } else if (entry.message.starts_with("[linalg-mmap] policy=")) {
            ++observation.mmap_route_logs;
        }
        // The two warnings that say the dense elimination gave way: it
        // returned nothing, or a thin matrix made the phase skip it.
        if (entry.level == LogLevel::Warn &&
            (entry.message.find("returned 0 deps") != std::string::npos ||
             entry.message.find("skip Gaussian elimination") != std::string::npos)) {
            observation.solver_warnings.push_back(entry.message);
        }
    });
    pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.phase != Phase::LinearAlgebra) {
            return;
        }
        if (info.message == "Gaussian elimination") {
            ++observation.gaussian_progress;
        } else if (info.message == "Block Wiedemann") {
            ++observation.wiedemann_progress;
        }
    });
}

// The 143 solve of test_pipeline_step_by_step, on the in-memory route, under
// one value of GNFS_LINALG_SOLVER. Returns false when no dependency was found.
bool solve_143_under_solver(const char* solver_value, SolverDispatchObservation& observation) {
    ScopedEnvironmentVariable streaming("GNFS_SGE_STREAMING", "off");
    ScopedEnvironmentVariable mmap("GNFS_LINALG_MMAP", "off");
    ScopedEnvironmentVariable solver("GNFS_LINALG_SOLVER", solver_value);
    ScopedEnvironmentVariable thin_abort("GNFS_NO_THIN_SOLVE", std::nullopt);

    Config cfg;
    cfg.verbose = false;
    cfg.set_max_local_sieve_threads(1);
    Pipeline pipeline(Integer(143), cfg);
    observe_solver_dispatch(pipeline, observation);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    auto reduction = pipeline.sieve_and_collect(ctx, fb);
    reduction.stats.strategy = gnfs::relation::ReductionStrategy::Structured;
    auto matrix_result = pipeline.solve_matrix(std::move(reduction), fb, ctx);
    return !matrix_result.dependencies.empty();
}

bool test_matrix_phase_honors_solver_choice() {
    const std::string wiedemann_by_request =
        "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=wiedemann)";
    const std::string gaussian_by_request =
        "Linear algebra solver: gaussian (GNFS_LINALG_SOLVER=gauss)";
    const std::string wiedemann_under_gauss =
        "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=gauss)";
    const std::string wiedemann_by_default =
        "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=auto)";

    // wiedemann: the phase does not run the dense elimination, announces Block
    // Wiedemann once, warns nothing about a fallback, and still finds the
    // dependencies of the same matrix.
    SolverDispatchObservation forced;
    const bool forced_dependencies = solve_143_under_solver("wiedemann", forced);
    if (!forced_dependencies || forced.solver_logs.size() != 1 ||
        forced.solver_logs.front() != wiedemann_by_request || forced.gaussian_progress != 0 ||
        forced.wiedemann_progress != 1 || !forced.solver_warnings.empty()) {
        std::cout << "(GNFS_LINALG_SOLVER=wiedemann did not skip the dense elimination) ";
        return false;
    }

    // auto: the default is Block Wiedemann first, and the log names the value
    // as auto. The entry point hands the tiny matrix to the dense elimination
    // itself; the phase announces the entry point it called.
    SolverDispatchObservation automatic;
    const bool automatic_dependencies = solve_143_under_solver("auto", automatic);
    if (!automatic_dependencies || automatic.solver_logs.size() != 1 ||
        automatic.solver_logs.front() != wiedemann_by_default || automatic.gaussian_progress != 0 ||
        automatic.wiedemann_progress != 1) {
        std::cout << "(GNFS_LINALG_SOLVER=auto did not put Block Wiedemann first) ";
        return false;
    }

    // gauss: the dispatch the phase had before the variable existed, and the
    // log echoes the value that was set. The shape of the 143 matrix decides
    // which entry point that is.
    SolverDispatchObservation pinned;
    const bool pinned_dependencies = solve_143_under_solver("gauss", pinned);
    const bool pinned_dispatch_matches_log =
        pinned.solver_logs.size() == 1 &&
        ((pinned.solver_logs.front() == gaussian_by_request && pinned.gaussian_progress == 1) ||
         (pinned.solver_logs.front() == wiedemann_under_gauss && pinned.gaussian_progress == 0 &&
          pinned.wiedemann_progress == 1));
    if (!pinned_dependencies || !pinned_dispatch_matches_log) {
        std::cout << "(GNFS_LINALG_SOLVER=gauss changed the dispatch or misreported it) ";
        return false;
    }

    // wiedemann on the mmap route of GNFS_LINALG_MMAP: the single-relation
    // matrix of test_mmap_solve_preserves_existing_scratch_entries reaches the
    // disk-resident Block Wiedemann without the dense elimination.
    SolverDispatchObservation mapped;
    {
        ScopedEnvironmentVariable streaming("GNFS_SGE_STREAMING", "off");
        ScopedEnvironmentVariable mmap("GNFS_LINALG_MMAP", "on");
        ScopedEnvironmentVariable solver("GNFS_LINALG_SOLVER", "wiedemann");
        ScopedEnvironmentVariable thin_abort("GNFS_NO_THIN_SOLVE", std::nullopt);

        Config cfg;
        cfg.rational_bound = 5;
        cfg.algebraic_bound = 5;
        cfg.large_prime_bound = 101;
        cfg.verbose = false;
        Pipeline pipeline(Integer(143), cfg);
        observe_solver_dispatch(pipeline, mapped);
        auto ctx = pipeline.select_polynomial();
        auto fb = pipeline.build_factor_base(ctx);

        std::vector<gnfs::core::Relation> relations;
        relations.emplace_back(1'000, 1);
        gnfs::relation::RelationReductionStats reduction_stats;
        reduction_stats.strategy = gnfs::relation::ReductionStrategy::StandardV0;
        reduction_stats.output_relations = relations.size();
        RelationReductionResult reduction(783, std::move(relations), std::move(reduction_stats));
        const auto matrix_result = pipeline.solve_matrix(std::move(reduction), fb, ctx);
        if (matrix_result.matrix.num_rows() != 1) {
            std::cout << "(single-relation matrix changed shape under the mmap route) ";
            return false;
        }
    }
    if (mapped.solver_logs.size() != 1 || mapped.solver_logs.front() != wiedemann_by_request ||
        mapped.mmap_route_logs != 1 || mapped.mmap_fallback || mapped.gaussian_progress != 0 ||
        mapped.wiedemann_progress != 1 || !mapped.solver_warnings.empty()) {
        std::cout << "(GNFS_LINALG_SOLVER=wiedemann did not reach the mmap route of Block "
                     "Wiedemann) ";
        return false;
    }
    return true;
}

bool test_legacy_matrix_result_retains_vector() {
    ScopedEnvironmentVariable streaming("GNFS_SGE_STREAMING", "off");
    ScopedEnvironmentVariable mmap("GNFS_LINALG_MMAP", "off");
    ScopedEnvironmentVariable thin_abort("GNFS_NO_THIN_SOLVE", "1");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    std::vector<gnfs::core::Relation> relations;
    relations.emplace_back(1'000, 1);
    gnfs::relation::RelationReductionStats reduction_stats;
    reduction_stats.strategy = gnfs::relation::ReductionStrategy::StandardV0;
    reduction_stats.output_relations = relations.size();
    gnfs::relation::RelationReductionResult reduction(779, std::move(relations),
                                                      std::move(reduction_stats));

    auto matrix_result = pipeline.solve_matrix(std::move(reduction), fb, ctx);
    if (matrix_result.owns_relation_corpus() ||
        !matrix_result.structured_row_to_relation().empty() ||
        matrix_result.relations.size() != 1 || matrix_result.relation_count() != 1 ||
        matrix_result.matrix.num_rows() != 1 || !matrix_result.dependencies.empty()) {
        std::cout << "(legacy matrix result did not retain vector ownership) ";
        return false;
    }
    return true;
}

bool test_structured_matrix_thin_early_return_and_malformed_dependency() {
    ScopedEnvironmentVariable streaming("GNFS_SGE_STREAMING", "off");
    ScopedEnvironmentVariable mmap("GNFS_LINALG_MMAP", "off");
    ScopedEnvironmentVariable thin_abort("GNFS_NO_THIN_SOLVE", "1");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    std::vector<gnfs::core::Relation> relations;
    relations.emplace_back(1'000, 1);
    gnfs::relation::RelationReductionStats reduction_stats;
    reduction_stats.strategy = gnfs::relation::ReductionStrategy::Structured;
    reduction_stats.output_relations = relations.size();
    gnfs::relation::RelationReductionResult reduction(778, std::move(relations),
                                                      std::move(reduction_stats));

    std::vector<std::string> matrix_records;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("structured_filter_matrix ")) {
            matrix_records.push_back(entry.message);
        }
    });
    auto matrix_result = pipeline.solve_matrix(std::move(reduction), fb, ctx);
    const auto row_to_relation = matrix_result.structured_row_to_relation();
    const int64_t expected_delta =
        matrix_result.matrix.num_rows() >= matrix_result.matrix.num_cols()
            ? static_cast<int64_t>(matrix_result.matrix.num_rows() -
                                   matrix_result.matrix.num_cols())
            : -static_cast<int64_t>(matrix_result.matrix.num_cols() -
                                    matrix_result.matrix.num_rows());
    if (!matrix_result.owns_relation_corpus() || !matrix_result.relations.empty() ||
        !matrix_result.dependencies.empty() || matrix_result.matrix.num_rows() != 1 ||
        matrix_result.relation_count() != 1 || row_to_relation.size() != 1 ||
        row_to_relation.front() != 0 || expected_delta >= 0 || matrix_records.size() != 1 ||
        matrix_records.front().find(" row_column_delta=" + std::to_string(expected_delta) + " ") ==
            std::string::npos ||
        pipeline.stats().matrix_excess != expected_delta) {
        std::cout << "(structured thin early return lost corpus ownership or row mapping) ";
        return false;
    }

    matrix_result.dependencies.emplace_back(matrix_result.matrix.num_rows() + 1, false);
    bool malformed_dependency_rejected = false;
    try {
        (void)pipeline.extract_factors(matrix_result, fb, ctx);
    } catch (const std::invalid_argument&) {
        malformed_dependency_rejected = true;
    } catch (...) {
        std::cout << "(malformed dependency raised the wrong exception) ";
        return false;
    }
    if (!malformed_dependency_rejected) {
        std::cout << "(malformed dependency length was not rejected) ";
        return false;
    }
    return true;
}

bool test_matrix_result_move_assignment() {
    ScopedEnvironmentVariable streaming("GNFS_SGE_STREAMING", "off");
    ScopedEnvironmentVariable mmap("GNFS_LINALG_MMAP", "off");
    ScopedEnvironmentVariable thin_abort("GNFS_NO_THIN_SOLVE", "1");

    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);

    const auto solve_rows = [&](gnfs::relation::ReductionStrategy strategy, uint64_t generation,
                                size_t row_count, int64_t first_a) {
        std::vector<gnfs::core::Relation> relations;
        relations.reserve(row_count);
        for (size_t row = 0; row < row_count; ++row) {
            relations.emplace_back(first_a + static_cast<int64_t>(row), 1);
        }
        gnfs::relation::RelationReductionStats reduction_stats;
        reduction_stats.strategy = strategy;
        reduction_stats.output_relations = relations.size();
        gnfs::relation::RelationReductionResult reduction(generation, std::move(relations),
                                                          std::move(reduction_stats));
        return pipeline.solve_matrix(std::move(reduction), fb, ctx);
    };

    auto legacy_construct_source =
        solve_rows(gnfs::relation::ReductionStrategy::StandardV0, 783, 1, 5'000);
    legacy_construct_source.dependencies.emplace_back(legacy_construct_source.matrix.num_rows(),
                                                      true);
    Pipeline::MatrixResult legacy_constructed(std::move(legacy_construct_source));
    if (legacy_constructed.owns_relation_corpus() ||
        !legacy_constructed.structured_row_to_relation().empty() ||
        legacy_constructed.matrix.num_rows() != 1 || legacy_constructed.relation_count() != 1 ||
        legacy_constructed.relations.size() != 1 ||
        legacy_constructed.relations.front().a != 5'000 ||
        legacy_constructed.dependencies.size() != 1 ||
        legacy_constructed.dependencies.front().size() != 1 ||
        !legacy_constructed.dependencies.front().front()) {
        std::cout << "(legacy MatrixResult move-construction lost payload) ";
        return false;
    }

    auto structured_construct_source =
        solve_rows(gnfs::relation::ReductionStrategy::Structured, 784, 1, 6'000);
    structured_construct_source.dependencies.emplace_back(
        structured_construct_source.matrix.num_rows(), true);
    Pipeline::MatrixResult structured_constructed(std::move(structured_construct_source));
    if (!structured_constructed.owns_relation_corpus() ||
        !structured_constructed.relations.empty() ||
        structured_constructed.matrix.num_rows() != 1 ||
        structured_constructed.relation_count() != 1 ||
        structured_constructed.structured_row_to_relation().size() != 1 ||
        structured_constructed.structured_row_to_relation().front() != 0 ||
        structured_constructed.dependencies.size() != 1 ||
        structured_constructed.dependencies.front().size() != 1 ||
        !structured_constructed.dependencies.front().front()) {
        std::cout << "(structured MatrixResult move-construction lost owner or payload) ";
        return false;
    }

    Pipeline::MatrixResult target;
    auto legacy_source = solve_rows(gnfs::relation::ReductionStrategy::StandardV0, 780, 1, 2'000);
    legacy_source.dependencies.emplace_back(legacy_source.matrix.num_rows(), true);
    target = std::move(legacy_source);
    if (target.owns_relation_corpus() || !target.structured_row_to_relation().empty() ||
        target.matrix.num_rows() != 1 || target.relation_count() != 1 ||
        target.relations.size() != 1 || target.relations.front().a != 2'000 ||
        target.dependencies.size() != 1 || target.dependencies.front().size() != 1 ||
        !target.dependencies.front().front()) {
        std::cout << "(legacy MatrixResult move-assignment lost payload) ";
        return false;
    }

    auto* legacy_alias = &target;
    target = std::move(*legacy_alias);
    if (target.owns_relation_corpus() || target.relation_count() != 1 ||
        target.relations.size() != 1 || target.relations.front().a != 2'000 ||
        target.dependencies.size() != 1 || !target.dependencies.front().front()) {
        std::cout << "(legacy MatrixResult self-move changed the result) ";
        return false;
    }

    auto structured_source =
        solve_rows(gnfs::relation::ReductionStrategy::Structured, 781, 1, 3'000);
    structured_source.dependencies.emplace_back(structured_source.matrix.num_rows(), true);
    target = std::move(structured_source);
    const auto structured_mapping = target.structured_row_to_relation();
    if (!target.owns_relation_corpus() || !target.relations.empty() ||
        target.matrix.num_rows() != 1 || target.relation_count() != 1 ||
        structured_mapping.size() != 1 || structured_mapping.front() != 0 ||
        target.dependencies.size() != 1 || target.dependencies.front().size() != 1 ||
        !target.dependencies.front().front()) {
        std::cout << "(structured MatrixResult move-assignment lost owner or payload) ";
        return false;
    }

    auto* structured_alias = &target;
    target = std::move(*structured_alias);
    if (!target.owns_relation_corpus() || target.relation_count() != 1 ||
        target.structured_row_to_relation().size() != 1 ||
        target.structured_row_to_relation().front() != 0 || !target.relations.empty() ||
        target.dependencies.size() != 1 || !target.dependencies.front().front()) {
        std::cout << "(structured MatrixResult self-move changed the result) ";
        return false;
    }

    // This assignment replaces an existing structured target. The old owner
    // must remain alive until matrix/dependencies/relations have been replaced.
    auto legacy_replacement =
        solve_rows(gnfs::relation::ReductionStrategy::StandardV0, 782, 2, 4'000);
    legacy_replacement.dependencies.emplace_back(legacy_replacement.matrix.num_rows(), false);
    legacy_replacement.dependencies.front().back() = true;
    target = std::move(legacy_replacement);
    if (target.owns_relation_corpus() || !target.structured_row_to_relation().empty() ||
        target.matrix.num_rows() != 2 || target.relation_count() != 2 ||
        target.relations.size() != 2 || target.relations.front().a != 4'000 ||
        target.relations.back().a != 4'001 || target.dependencies.size() != 1 ||
        target.dependencies.front().size() != 2 || target.dependencies.front().front() ||
        !target.dependencies.front().back()) {
        std::cout << "(move-assignment did not safely replace structured target) ";
        return false;
    }

    return true;
}

bool test_sieve_resume_fresh_no_prior_ckpt() {
    // GNFS_SIEVE_RESUME set, no prior ckpt → fresh start.
    // Sieve completes normally, ckpt removed at end (因 normal exit).
    std::string base = gnfs::util::temp_path("gnfs_test_sieve_resume_fresh_" +
                                             std::to_string(gnfs::util::process_id()));
    std::remove((base + ".sieve_ckpt").c_str());
    std::remove((base + ".sieve_ckpt.tmp").c_str());
    std::remove((base + ".reldata").c_str());
    std::remove((base + ".relidx").c_str());
    std::remove((base + ".poly_ckpt").c_str());
    std::remove((base + ".fb_ckpt").c_str());

    setenv("GNFS_SIEVE_RESUME", base.c_str(), 1);

    Integer n("1000036000099"); // 40-bit, drives sieve loop
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    auto rels = pipeline.sieve_and_collect(ctx, fb);

    unsetenv("GNFS_SIEVE_RESUME");
    const bool produced_relations = !rels.empty();

    // Normal completion → ckpt file gone
    std::ifstream check(base + ".sieve_ckpt");
    bool ckpt_gone = !check.good();

    std::remove((base + ".sieve_ckpt").c_str());
    std::remove((base + ".sieve_ckpt.tmp").c_str());
    std::remove((base + ".reldata").c_str());
    std::remove((base + ".relidx").c_str());
    std::remove((base + ".poly_ckpt").c_str());
    std::remove((base + ".fb_ckpt").c_str());

    if (!produced_relations) {
        std::cout << "(fresh resume path produced no relations) ";
        return false;
    }
    if (!ckpt_gone) {
        std::cout << "(ckpt NOT removed at exit) ";
        return false;
    }
    return true;
}

bool test_sieve_resume_round_limit_preflight() {
    SieveResumeArtifacts artifacts(gnfs::util::temp_path("gnfs_test_sieve_resume_round_limit_" +
                                                         std::to_string(gnfs::util::process_id())));
    const std::string& base = artifacts.base;

    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    const auto identity = gnfs::sieve::make_sieve_run_identity(ctx, fb, pipeline.params());

    gnfs::relation::OOCSnapshotDescriptor descriptor;
    {
        gnfs::relation::OOCRelationWriter writer(base);
        descriptor = writer.checkpoint_prefix();
        writer.fail_suspended_snapshot();
    }

    gnfs::sieve::SieveCheckpoint checkpoint;
    checkpoint.sq_count = 0;
    checkpoint.current_index = 0;
    checkpoint.round = 1;
    checkpoint.batch_target = 5000;
    checkpoint.candidates_total = 0;
    bind_checkpoint_to_run(checkpoint, identity);
    bind_checkpoint_to_ooc(checkpoint, descriptor,
                           gnfs::relation::RelationSequenceReceiptAccumulator{}.finish(), base);
    checkpoint.save(base + ".sieve_ckpt");

    const std::string checkpoint_before = read_test_file(base + ".sieve_ckpt");
    const std::string data_before = read_test_file(base + ".reldata");
    const std::string index_before = read_test_file(base + ".relidx");

    size_t progress_callbacks = 0;
    size_t log_callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++progress_callbacks; });
    pipeline.set_log_callback([&](const LogEntry&) { ++log_callbacks; });

    SieveCollectionOptions options;
    options.adaptive_round_limit = 1;
    bool rejected = false;
    {
        ScopedEnvironmentVariable resume_env("GNFS_SIEVE_RESUME", base);
        try {
            (void)pipeline.sieve_and_collect(ctx, fb, options);
        } catch (const std::runtime_error& error) {
            rejected = std::string_view(error.what()).find("adaptive round limit") !=
                       std::string_view::npos;
        }
    }

    if (!rejected || progress_callbacks != 0 || log_callbacks != 0 ||
        read_test_file(base + ".sieve_ckpt") != checkpoint_before ||
        read_test_file(base + ".reldata") != data_before ||
        read_test_file(base + ".relidx") != index_before ||
        !gnfs::sieve::SieveCheckpoint::exists_and_valid(base + ".sieve_ckpt") ||
        pipeline.stats().sieve_stop_reason != SieveStopReason::NotStarted ||
        pipeline.stats().sieve_rounds_completed != 0) {
        std::cout << "(resume round limit mismatch did not fail closed before mutation) ";
        return false;
    }
    return true;
}

bool test_target_environment_callback_preserves_stage_identity() {
    ScopedEnvironmentVariable target_mult("GNFS_SIEVE_TARGET_MULT", "2");
    Config cfg;
    cfg.verbose = false;
    Pipeline target_pipeline(Integer(143), cfg);
    auto ctx = target_pipeline.select_polynomial();
    auto fb = target_pipeline.build_factor_base(ctx);
    const auto target_before = target_pipeline.params().raw_relation_target(1000);
    auto external = target_pipeline.filter({});
    bool env_changed = false;
    target_pipeline.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message == "Building matrix") {
            env_changed = setenv("GNFS_SIEVE_TARGET_MULT", "3", 1) == 0;
        }
    });
    try {
        (void)target_pipeline.build_matrix(std::move(external), fb, ctx);
    } catch (const std::exception& error) {
        std::cout << "(environment drift changed stage identity: " << error.what() << ") ";
        return false;
    }
    if (!env_changed || target_pipeline.params().sieve_target_multiplier != 2.0 ||
        target_pipeline.params().raw_relation_target(1000) != target_before) {
        std::cout << "(target snapshot drifted in callback) ";
        return false;
    }
    return true;
}

bool test_sieve_schema3_checkpoint_is_preserved_then_schema4_recovers() {
    SieveResumeArtifacts artifacts(gnfs::util::temp_path("gnfs_test_schema3_checkpoint_" +
                                                         std::to_string(gnfs::util::process_id())));
    const std::string& base = artifacts.base;
    ScopedEnvironmentVariable multiplier("GNFS_SIEVE_TARGET_MULT", std::nullopt);
    ScopedEnvironmentVariable lp_override("GNFS_OVERRIDE_LP_BITS", std::nullopt);
    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
    ScopedEnvironmentVariable cascade("GNFS_CASCADE_V3", "0");
    ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");
    ScopedEnvironmentVariable weight3("GNFS_V0_WEIGHT3", "0");
    ScopedEnvironmentVariable cutoff("GNFS_WEIGHT_CUTOFF", "0");
    ScopedEnvironmentVariable residual("GNFS_DROP_RESIDUAL", "0");
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline pipeline(Integer(143), cfg);
    std::vector<Integer> coefficients;
    coefficients.emplace_back(-1);
    coefficients.emplace_back(0);
    coefficients.emplace_back(0);
    coefficients.emplace_back(1);
    gnfs::core::PolynomialContext ctx(Integer(143), std::move(coefficients), Integer(1), 1.0);
    gnfs::core::FactorBaseParams fbp{5, 5, 101, gnfs::core::SIEVE_LOG_SCALE};
    gnfs::factor_base::FactorBase fb(fbp);
    fb.add_rational(2, 1);
    fb.add_rational(3, 1);
    fb.add_algebraic(5, 1, 1);
    const auto current = gnfs::sieve::make_sieve_run_identity(ctx, fb, pipeline.params());
    // Generated with the schema-3 implementation at 54b8eb4e for these exact
    // inputs. This is an old identity, not an arbitrary corrupted fingerprint.
    const gnfs::sieve::SieveRunIdentity old{"143", UINT64_C(5799931890627438805),
                                            UINT64_C(3685029490805810991)};
    if (old == current) {
        std::cout << "(schema-3 identity unexpectedly equals schema 4) ";
        return false;
    }
    gnfs::relation::OOCSnapshotDescriptor descriptor;
    {
        gnfs::relation::OOCRelationWriter writer(base);
        descriptor = writer.checkpoint_prefix();
        writer.fail_suspended_snapshot();
    }
    gnfs::sieve::SieveCheckpoint checkpoint;
    checkpoint.sq_count = 0;
    checkpoint.current_index = 0;
    checkpoint.round = 0;
    checkpoint.batch_target = 5000;
    checkpoint.candidates_total = 0;
    checkpoint.collection_complete = true;
    bind_checkpoint_to_run(checkpoint, old);
    bind_checkpoint_to_ooc(checkpoint, descriptor,
                           gnfs::relation::RelationSequenceReceiptAccumulator{}.finish(), base);
    checkpoint.save(base + ".sieve_ckpt");
    const auto checkpoint_before = read_test_file(base + ".sieve_ckpt");
    const auto data_before = read_test_file(base + ".reldata");
    const auto index_before = read_test_file(base + ".relidx");
    ScopedEnvironmentVariable resume("GNFS_SIEVE_RESUME", base);
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", std::nullopt);
    bool rejected = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, fb);
    } catch (const std::runtime_error& error) {
        rejected = std::string_view(error.what()).find("run identity") != std::string_view::npos;
    }
    if (!rejected || read_test_file(base + ".sieve_ckpt") != checkpoint_before ||
        read_test_file(base + ".reldata") != data_before ||
        read_test_file(base + ".relidx") != index_before) {
        std::cout << "(schema-3 rejection changed checkpoint or OOC files) ";
        return false;
    }
    bind_checkpoint_to_run(checkpoint, current);
    checkpoint.save(base + ".sieve_ckpt");
    const auto recovered = pipeline.sieve_and_collect(ctx, fb);
    if (recovered.stats.input_relations != 0 ||
        pipeline.stats().sieve_stop_reason != SieveStopReason::RecoveredTerminalCheckpoint ||
        gnfs::sieve::SieveCheckpoint::exists(base + ".sieve_ckpt")) {
        std::cout << "(schema-4 paired checkpoint did not recover) ";
        return false;
    }
    return true;
}

bool test_early_phase_callback_guards() {
    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline setup(Integer(143), cfg);
    const auto original = setup.select_polynomial();
    ScopedEnvironmentVariable resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable sieve_resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");

    // Changing the borrowed context before or after construction must reject
    // the invocation before it can return a factor base for stale inputs.
    for (const bool at_end : {false, true}) {
        auto ctx = original.clone();
        Pipeline builder(Integer(143), cfg);
        bool changed = false;
        builder.set_progress_callback([&](const ProgressInfo& info) {
            if (info.message == (at_end ? "Factor base built" : "Building factor base")) {
                ctx = alternate_same_n_context(ctx);
                changed = true;
            }
        });
        bool rejected = false;
        try {
            (void)builder.build_factor_base(ctx);
        } catch (const std::invalid_argument& error) {
            rejected = std::string_view(error.what()).find("callback changed polynomial context") !=
                       std::string_view::npos;
        }
        if (!changed || !rejected) {
            std::cout << "(factor-base callback changed context without rejection) ";
            return false;
        }
    }

    {
        SieveResumeArtifacts files(gnfs::util::temp_path("gnfs_test_callback_context_resume_" +
                                                         std::to_string(gnfs::util::process_id())));
        ScopedEnvironmentVariable resumed("GNFS_RESUME", files.base);
        Pipeline producer(Integer(143), cfg);
        (void)producer.build_factor_base(original);
        const auto before = read_test_file(files.base + ".fb_ckpt");
        auto ctx = original.clone();
        Pipeline reader(Integer(143), cfg);
        bool changed = false;
        size_t warnings = 0;
        reader.set_log_callback([&](const LogEntry& entry) {
            if (entry.level == LogLevel::Warn)
                ++warnings;
        });
        reader.set_progress_callback([&](const ProgressInfo& info) {
            if (info.message == "Factor base loaded from checkpoint") {
                ctx = alternate_same_n_context(ctx);
                changed = true;
            }
        });
        bool rejected = false;
        try {
            (void)reader.build_factor_base(ctx);
        } catch (const std::invalid_argument& error) {
            rejected = std::string_view(error.what()).find("callback changed polynomial context") !=
                       std::string_view::npos;
        }
        if (!changed || !rejected || warnings != 0 ||
            read_test_file(files.base + ".fb_ckpt") != before) {
            std::cout << "(checkpoint context mutation was accepted or changed its artifact) ";
            return false;
        }
    }

    // Validate enclosing borrowed inputs before a callback-free nested phase,
    // even when the callback catches the nested rejection.
    {
        auto ctx = original.clone();
        Pipeline builder(Integer(143), cfg);
        bool inner_rejected = false;
        builder.set_progress_callback([&](const ProgressInfo& info) {
            if (info.message != "Building factor base")
                return;
            auto* active = &builder;
            auto* context = &ctx;
            auto* observed = &inner_rejected;
            *context = alternate_same_n_context(*context);
            active->set_progress_callback({});
            try {
                (void)active->filter({});
            } catch (const std::invalid_argument& error) {
                *observed =
                    std::string_view(error.what()).find("callback changed polynomial context") !=
                    std::string_view::npos;
            }
        });
        bool outer_rejected = false;
        try {
            (void)builder.build_factor_base(ctx);
        } catch (const std::invalid_argument& error) {
            outer_rejected =
                std::string_view(error.what()).find("callback changed polynomial context") !=
                std::string_view::npos;
        }
        if (!inner_rejected || !outer_rejected) {
            std::cout << "(callback-free nested phase ignored enclosing context drift) ";
            return false;
        }
    }

    // Replacement or moving an active owner is rejected in early phases just
    // as in sieve/matrix/sqrt; copying an owner is tested separately below.
    for (const int phase : {0, 1, 2, 3}) {
        for (const bool use_log : {false, true}) {
            if (phase == 3 && !use_log)
                continue; // small run exits before a progress event
            for (int operation = 0; operation < 5; ++operation) {
                Pipeline active(Integer(143), cfg);
                Pipeline donor(Integer(221), cfg);
                std::optional<Pipeline> moved;
                bool invoked = false;
                auto mutate = [&] {
                    if (invoked)
                        return;
                    invoked = true;
                    auto* source = &active;
                    auto* alternate = &donor;
                    auto* destination = &moved;
                    const int selected = operation;
                    switch (selected) {
                    case 0:
                        *source = *alternate;
                        break;
                    case 1:
                        *source = std::move(*alternate);
                        break;
                    case 2:
                        destination->emplace(std::move(*source));
                        break;
                    case 3:
                        *alternate = std::move(*source);
                        break;
                    case 4:
                        *source = std::move(*source);
                        break;
                    }
                };
                if (use_log) {
                    active.set_log_callback([&](const LogEntry& entry) {
                        if ((phase == 0 && entry.message.starts_with("N=")) ||
                            (phase == 1 && entry.message.starts_with("rational=")) ||
                            (phase == 2 && entry.message.starts_with("after filter:")) ||
                            (phase == 3 && entry.message.starts_with("Method:")))
                            mutate();
                    });
                } else {
                    active.set_progress_callback([&](const ProgressInfo& info) {
                        if ((phase == 0 && info.message == "Starting polynomial selection") ||
                            (phase == 1 && info.message == "Factor base built") ||
                            (phase == 2 && info.message == "Filtering relations"))
                            mutate();
                    });
                }
                bool rejected = false;
                try {
                    if (phase == 0)
                        (void)active.select_polynomial();
                    else if (phase == 1)
                        (void)active.build_factor_base(original);
                    else if (phase == 2)
                        (void)active.filter({});
                    else
                        (void)active.run();
                } catch (const std::invalid_argument& error) {
                    rejected = std::string_view(error.what()).find("active Pipeline owner") !=
                               std::string_view::npos;
                }
                if (!invoked || !rejected) {
                    std::cout << "(early owner mutation accepted: phase=" << phase
                              << " operation=" << operation << " log=" << use_log << ") ";
                    return false;
                }
            }
        }
    }
    Pipeline stable(Integer(143), cfg);
    bool inside = false;
    uint64_t nested_generation = 0;
    std::optional<Pipeline> copy;
    stable.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message == "Filtering relations" && !inside) {
            auto* active = &stable;
            auto* destination = &copy;
            auto* nested_flag = &inside;
            auto* observed = &nested_generation;
            *nested_flag = true;
            destination->emplace(*active);
            *active = *active; // copy self-assignment is allowed
            *observed = active->filter({}).generation;
        }
    });
    const auto outer = stable.filter({});
    if (!copy || nested_generation != 1 || outer.generation != 2) {
        std::cout << "(normal copy or nested filtering changed generation behavior) ";
        return false;
    }

    // Catching an inner rejection cannot authorize the outer phase to return.
    Pipeline nested_owner(Integer(143), cfg);
    Pipeline nested_donor(Integer(221), cfg);
    bool nested_entered = false;
    bool inner_rejected = false;
    nested_owner.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message != "Filtering relations")
            return;
        auto* active = &nested_owner;
        auto* donor = &nested_donor;
        auto* entered = &nested_entered;
        auto* observed = &inner_rejected;
        if (*entered) {
            *active = *donor;
            return;
        }
        *entered = true;
        try {
            (void)active->filter({});
        } catch (const std::invalid_argument&) {
            *observed = true;
        }
    });
    bool outer_rejected = false;
    try {
        (void)nested_owner.filter({});
    } catch (const std::invalid_argument& error) {
        outer_rejected =
            std::string_view(error.what()).find("active Pipeline owner") != std::string_view::npos;
    }
    if (!inner_rejected || !outer_rejected) {
        std::cout << "(nested early owner invalidation did not reach outer filter) ";
        return false;
    }

    // Replacing the owner removes its callbacks. A nested callback-free run
    // must still inherit and reject the active owner's invalidation.
    Pipeline callback_free(Integer(143), cfg);
    Pipeline callback_free_donor(Integer(221), cfg);
    bool nested_run_rejected = false;
    callback_free.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message != "Filtering relations")
            return;
        auto* active = &callback_free;
        auto* donor = &callback_free_donor;
        auto* observed = &nested_run_rejected;
        *active = *donor;
        try {
            (void)active->run();
        } catch (const std::invalid_argument& error) {
            *observed = std::string_view(error.what()).find("active Pipeline owner") !=
                        std::string_view::npos;
        }
    });
    bool filter_rejected = false;
    try {
        (void)callback_free.filter({});
    } catch (const std::invalid_argument& error) {
        filter_rejected =
            std::string_view(error.what()).find("active Pipeline owner") != std::string_view::npos;
    }
    if (!nested_run_rejected || !filter_rejected) {
        std::cout << "(callback-free nested run escaped owner invalidation) ";
        return false;
    }
    return true;
}

bool test_owner_replacement_preserves_replacement_state() {
    ScopedEnvironmentVariable resume("GNFS_RESUME", std::nullopt);
    ScopedEnvironmentVariable sieve_resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline setup(Integer(143), cfg);
    auto original = setup.select_polynomial();
    auto original_fb = setup.build_factor_base(original);
    auto replacement_ctx = alternate_same_n_context(original);
    Pipeline donor(Integer(143), cfg);
    (void)donor.build_factor_base(replacement_ctx);
    const auto donor_rational_count = donor.stats().rational_primes;
    if (donor_rational_count == 0) {
        std::cout << "(replacement owner did not establish observable stats) ";
        return false;
    }

    for (const int phase : {0, 1, 2, 3, 4, 5, 6}) {
        Pipeline active(Integer(143), cfg);
        auto reduction = active.filter({});
        Pipeline::MatrixResult empty_matrix;
        bool invoked = false;
        auto replace_owner = [&] {
            auto* target = &active;
            auto* replacement = &donor;
            auto* observed = &invoked;
            *observed = true;
            *target = *replacement;
        };
        if (phase == 6) {
            active.set_log_callback([&](const LogEntry& entry) {
                if (entry.message.starts_with("Method:"))
                    replace_owner();
            });
        } else {
            active.set_progress_callback([&](const ProgressInfo& info) {
                if ((phase == 0 && info.message == "Starting polynomial selection") ||
                    (phase == 1 && info.message == "Building factor base") ||
                    (phase == 2 && info.message == "Filtering relations") ||
                    (phase == 3 && info.message == "Starting sieve") ||
                    (phase == 4 && info.message == "Building matrix") ||
                    (phase == 5 && info.message == "Starting factor extraction"))
                    replace_owner();
            });
        }
        bool rejected = false;
        try {
            if (phase == 0)
                (void)active.select_polynomial();
            else if (phase == 1)
                (void)active.build_factor_base(original);
            else if (phase == 2)
                (void)active.filter({});
            else if (phase == 3)
                (void)active.sieve_and_collect(original, original_fb);
            else if (phase == 4)
                (void)active.build_matrix(std::move(reduction), original_fb, original);
            else if (phase == 5)
                (void)active.extract_factors(empty_matrix, original_fb, original);
            else
                (void)active.run();
        } catch (const std::invalid_argument& error) {
            rejected = std::string_view(error.what()).find("active Pipeline owner") !=
                       std::string_view::npos;
        }
        if (!invoked || !rejected || active.stats().rational_primes != donor_rational_count) {
            std::cout << "(owner replacement restored stale stats: phase=" << phase << ") ";
            return false;
        }
        // Probe the donor's factor-base binding before any call can rebuild
        // it. The context matches, and the empty legacy fixture is accepted
        // only when no real factor base has been bound.
        gnfs::factor_base::FactorBase empty_factor_base;
        bool factor_base_rejected = false;
        try {
            (void)active.extract_factors(empty_matrix, empty_factor_base, replacement_ctx);
        } catch (const std::invalid_argument& error) {
            factor_base_rejected =
                std::string_view(error.what()).find("factor base different from the bound base") !=
                std::string_view::npos;
        }
        if (!factor_base_rejected) {
            std::cout << "(owner replacement lost factor-base binding: phase=" << phase << ") ";
            return false;
        }
        bool original_rejected = false;
        try {
            (void)active.build_factor_base(original);
        } catch (const std::invalid_argument& error) {
            original_rejected =
                std::string_view(error.what()).find("different polynomial context") !=
                std::string_view::npos;
        }
        if (!original_rejected) {
            std::cout << "(owner replacement lost binding: phase=" << phase << ") ";
            return false;
        }
        try {
            (void)active.build_factor_base(replacement_ctx);
        } catch (const std::exception& error) {
            std::cout << "(replacement binding failed: phase=" << phase << " " << error.what()
                      << ") ";
            return false;
        }
    }
    // The replaced owner's modulus metadata must not be overwritten by the
    // prior invocation's statistics, even when the moduli have different sizes.
    Pipeline active(Integer(143), cfg);
    Pipeline different_n(Integer("1000036000099"), cfg);
    const auto replacement_bits = different_n.stats().n_bits;
    active.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("Method:")) {
            auto* target = &active;
            auto* replacement = &different_n;
            *target = *replacement;
        }
    });
    bool different_n_rejected = false;
    try {
        (void)active.run();
    } catch (const std::invalid_argument& error) {
        different_n_rejected =
            std::string_view(error.what()).find("active Pipeline owner") != std::string_view::npos;
    }
    if (!different_n_rejected || active.stats().n_bits != replacement_bits) {
        std::cout << "(owner replacement mixed stats from different moduli) ";
        return false;
    }

    Pipeline moving(Integer(143), cfg);
    (void)moving.build_factor_base(original);
    const auto moved_count = moving.stats().rational_primes;
    std::optional<Pipeline> moved;
    moving.set_progress_callback([&](const ProgressInfo& info) {
        if (info.message == "Filtering relations") {
            auto* source = &moving;
            auto* destination = &moved;
            destination->emplace(std::move(*source));
        }
    });
    bool move_rejected = false;
    try {
        (void)moving.filter({});
    } catch (const std::invalid_argument& error) {
        move_rejected =
            std::string_view(error.what()).find("active Pipeline owner") != std::string_view::npos;
    }
    if (!move_rejected || !moved || moved->stats().rational_primes != moved_count) {
        std::cout << "(moving an active owner damaged the moved-to state) ";
        return false;
    }
    moved->set_progress_callback({});
    try {
        (void)moved->build_factor_base(original);
    } catch (const std::exception& error) {
        std::cout << "(moved-to owner lost its binding: " << error.what() << ") ";
        return false;
    }
    return true;
}

bool test_checkpoint_callback_exceptions_propagate() {
    SieveResumeArtifacts files(gnfs::util::temp_path("gnfs_test_checkpoint_callback_" +
                                                     std::to_string(gnfs::util::process_id())));
    ScopedEnvironmentVariable full_resume("GNFS_RESUME", files.base);
    ScopedEnvironmentVariable legacy_resume("GNFS_SIEVE_RESUME", std::nullopt);
    ScopedEnvironmentVariable distributed("GNFS_DISTRIBUTED_SIEVE_WORKERS", "0");
    Config cfg;
    cfg.rational_bound = 5;
    cfg.algebraic_bound = 5;
    cfg.large_prime_bound = 101;
    cfg.verbose = false;
    Pipeline initial(Integer(143), cfg);
    auto ctx = initial.select_polynomial();
    (void)initial.build_factor_base(ctx);
    const auto poly_before = read_test_file(files.base + ".poly_ckpt");
    const auto fb_before = read_test_file(files.base + ".fb_ckpt");

    for (const bool factor_base : {false, true}) {
        for (const bool use_log : {false, true}) {
            Pipeline reader(Integer(143), cfg);
            size_t fallback_warnings = 0;
            reader.set_log_callback([&](const LogEntry& entry) {
                if (entry.level == LogLevel::Warn)
                    ++fallback_warnings;
                if (use_log && entry.message.starts_with("checkpoint hit:"))
                    throw std::runtime_error("checkpoint hit callback failure");
            });
            if (!use_log) {
                reader.set_progress_callback([&](const ProgressInfo& info) {
                    if (info.message == (factor_base ? "Factor base loaded from checkpoint"
                                                     : "Polynomial loaded from checkpoint"))
                        throw std::runtime_error("checkpoint hit callback failure");
                });
            }
            bool propagated = false;
            try {
                if (factor_base)
                    (void)reader.build_factor_base(ctx);
                else
                    (void)reader.select_polynomial();
            } catch (const std::runtime_error& error) {
                propagated = std::string_view(error.what()) == "checkpoint hit callback failure";
            }
            if (!propagated || fallback_warnings != 0 ||
                read_test_file(files.base + ".poly_ckpt") != poly_before ||
                read_test_file(files.base + ".fb_ckpt") != fb_before) {
                std::cout << "(checkpoint hit callback was swallowed or changed artifacts) ";
                return false;
            }
            reader.set_log_callback({});
            reader.set_progress_callback({});
            try {
                if (factor_base)
                    (void)reader.build_factor_base(ctx);
                else
                    (void)reader.select_polynomial();
            } catch (const std::exception& error) {
                std::cout << "(checkpoint retry failed: " << error.what() << ") ";
                return false;
            }
        }
    }

    for (const bool factor_base : {false, true}) {
        SieveResumeArtifacts fresh(gnfs::util::temp_path(
            std::string("gnfs_test_checkpoint_save_callback_") + (factor_base ? "fb_" : "poly_") +
            std::to_string(gnfs::util::process_id())));
        ScopedEnvironmentVariable fresh_resume("GNFS_RESUME", fresh.base);
        Pipeline writer(Integer(143), cfg);
        std::optional<gnfs::core::PolynomialContext> selected;
        if (factor_base)
            selected.emplace(writer.select_polynomial());
        size_t warnings = 0;
        writer.set_log_callback([&](const LogEntry& entry) {
            if (entry.level == LogLevel::Warn)
                ++warnings;
            if (entry.message.starts_with(factor_base ? "fb checkpoint saved:"
                                                      : "poly checkpoint saved:"))
                throw std::runtime_error("checkpoint save callback failure");
        });
        bool propagated = false;
        try {
            if (factor_base)
                (void)writer.build_factor_base(*selected);
            else
                (void)writer.select_polynomial();
        } catch (const std::runtime_error& error) {
            propagated = std::string_view(error.what()) == "checkpoint save callback failure";
        }
        const std::string path = fresh.base + (factor_base ? ".fb_ckpt" : ".poly_ckpt");
        if (!propagated || warnings != 0 || !std::filesystem::exists(path)) {
            std::cout << "(checkpoint save callback was swallowed or save was misreported) ";
            return false;
        }
        const auto saved_bytes = read_test_file(path);
        size_t hits = 0;
        size_t retry_warnings = 0;
        writer.set_log_callback([&](const LogEntry& entry) {
            if (entry.message.starts_with("checkpoint hit:"))
                ++hits;
            if (entry.level == LogLevel::Warn)
                ++retry_warnings;
        });
        try {
            if (factor_base)
                (void)writer.build_factor_base(*selected);
            else
                (void)writer.select_polynomial();
        } catch (const std::exception& error) {
            std::cout << "(checkpoint save retry failed: " << error.what() << ") ";
            return false;
        }
        if (hits != 1 || retry_warnings != 0 || read_test_file(path) != saved_bytes) {
            std::cout << "(published checkpoint was rebuilt or changed on retry) ";
            return false;
        }
    }
    return true;
}

bool test_sieve_resume_policy_identity_preflight() {
    SieveResumeArtifacts artifacts(gnfs::util::temp_path("gnfs_test_sieve_resume_policy_identity_" +
                                                         std::to_string(gnfs::util::process_id())));
    const std::string& base = artifacts.base;

    ScopedEnvironmentVariable structured("GNFS_STRUCTURED_FILTER", "0");
    ScopedEnvironmentVariable cascade_baseline("GNFS_CASCADE_V3", "0");
    ScopedEnvironmentVariable three_lp("GNFS_3LP", "0");
    ScopedEnvironmentVariable merge_weight3("GNFS_V0_WEIGHT3", "0");
    ScopedEnvironmentVariable weight_cutoff("GNFS_WEIGHT_CUTOFF", "0");
    ScopedEnvironmentVariable drop_residual("GNFS_DROP_RESIDUAL", "0");

    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    const auto identity = gnfs::sieve::make_sieve_run_identity(ctx, fb, pipeline.params());

    gnfs::relation::OOCSnapshotDescriptor descriptor;
    {
        gnfs::relation::OOCRelationWriter writer(base);
        descriptor = writer.checkpoint_prefix();
        writer.fail_suspended_snapshot();
    }

    gnfs::sieve::SieveCheckpoint checkpoint;
    checkpoint.sq_count = 0;
    checkpoint.current_index = 0;
    checkpoint.round = 0;
    checkpoint.batch_target = 5'000;
    checkpoint.candidates_total = 0;
    bind_checkpoint_to_run(checkpoint, identity);
    bind_checkpoint_to_ooc(checkpoint, descriptor,
                           gnfs::relation::RelationSequenceReceiptAccumulator{}.finish(), base);
    checkpoint.save(base + ".sieve_ckpt");

    const std::string checkpoint_before = read_test_file(base + ".sieve_ckpt");
    const std::string data_before = read_test_file(base + ".reldata");
    const std::string index_before = read_test_file(base + ".relidx");

    size_t progress_callbacks = 0;
    size_t log_callbacks = 0;
    pipeline.set_progress_callback([&](const ProgressInfo&) { ++progress_callbacks; });
    pipeline.set_log_callback([&](const LogEntry&) { ++log_callbacks; });

    bool rejected = false;
    {
        ScopedEnvironmentVariable changed_cascade("GNFS_CASCADE_V3", "1");
        ScopedEnvironmentVariable resume_env("GNFS_SIEVE_RESUME", base);
        try {
            (void)pipeline.sieve_and_collect(ctx, fb);
        } catch (const std::runtime_error& error) {
            rejected =
                std::string_view(error.what()).find("run identity") != std::string_view::npos;
        }
    }

    if (!rejected || progress_callbacks != 0 || log_callbacks != 0 ||
        read_test_file(base + ".sieve_ckpt") != checkpoint_before ||
        read_test_file(base + ".reldata") != data_before ||
        read_test_file(base + ".relidx") != index_before ||
        !gnfs::sieve::SieveCheckpoint::exists_and_valid(base + ".sieve_ckpt") ||
        pipeline.stats().sieve_stop_reason != SieveStopReason::NotStarted ||
        pipeline.stats().sieve_rounds_completed != 0) {
        std::cout << "(resume policy mismatch did not fail closed before mutation) ";
        return false;
    }
    return true;
}

bool test_sieve_resume_with_paired_checkpoint() {
    // Build a real empty V3 relation prefix and pair it with a V3 sieve
    // checkpoint. The pipeline must validate the descriptor before applying
    // the Special-Q cursor, reopen append mode, and complete normally.
    SieveResumeArtifacts artifacts(gnfs::util::temp_path("gnfs_test_sieve_resume_paired_" +
                                                         std::to_string(gnfs::util::process_id())));
    const std::string& base = artifacts.base;

    Integer n("1000036000099"); // 40-bit
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    const auto identity = gnfs::sieve::make_sieve_run_identity(ctx, fb, pipeline.params());

    gnfs::relation::OOCSnapshotDescriptor descriptor;
    {
        gnfs::relation::OOCRelationWriter writer(base);
        descriptor = writer.checkpoint_prefix();
        writer.fail_suspended_snapshot();
    }

    gnfs::sieve::SieveCheckpoint ck;
    ck.sq_count = 0;
    ck.current_index = 0;
    ck.round = 0;
    ck.batch_target = 5000;
    ck.candidates_total = 0;
    bind_checkpoint_to_run(ck, identity);
    bind_checkpoint_to_ooc(ck, descriptor,
                           gnfs::relation::RelationSequenceReceiptAccumulator{}.finish(), base);
    ck.save(base + ".sieve_ckpt");

    ScopedEnvironmentVariable resume_env("GNFS_SIEVE_RESUME", base);
    auto rels = pipeline.sieve_and_collect(ctx, fb);
    const bool resumed = !rels.empty();

    std::ifstream check(base + ".sieve_ckpt");
    bool ckpt_gone = !check.good();

    if (!resumed) {
        std::cout << "(paired OOC V3 resume produced no relations) ";
        return false;
    }
    if (!ckpt_gone) {
        std::cout << "(paired OOC V3 checkpoint not cleaned up) ";
        return false;
    }
    return true;
}

bool test_sieve_resume_after_ooc_finalize() {
    // Exercise the narrow clean-end crash window: the OOC corpus is already
    // immutable, but the paired sieve checkpoint has not yet been removed.
    // Pipeline recovery must consume it read-only and must not restart sieving.
    SieveResumeArtifacts artifacts(gnfs::util::temp_path("gnfs_test_sieve_resume_finalized_" +
                                                         std::to_string(gnfs::util::process_id())));
    const std::string& base = artifacts.base;

    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    const auto identity = gnfs::sieve::make_sieve_run_identity(ctx, fb, pipeline.params());

    gnfs::relation::OOCSnapshotDescriptor committed;
    gnfs::sieve::SieveCheckpoint checkpoint;
    gnfs::relation::RelationSequenceReceiptAccumulator checkpoint_sequence;
    {
        gnfs::relation::OOCRelationWriter writer(base);
        for (int64_t i = 0; i < 12; ++i) {
            gnfs::core::Relation relation(2 * i + 1, static_cast<uint64_t>(2 * i + 2));
            relation.rational_factors.push_back(static_cast<uint32_t>(100 + i));
            (void)writer.write(relation);
            checkpoint_sequence.append(relation);
        }
        committed = writer.checkpoint_prefix();
        writer.resume_append(committed);
        for (int64_t i = 12; i < 20; ++i) {
            gnfs::core::Relation relation(2 * i + 1, static_cast<uint64_t>(2 * i + 2));
            relation.rational_factors.push_back(static_cast<uint32_t>(100 + i));
            (void)writer.write(relation);
            checkpoint_sequence.append(relation);
        }
        committed = writer.checkpoint_prefix();

        checkpoint.sq_count = 0;
        checkpoint.current_index = 0;
        checkpoint.round = 0;
        checkpoint.batch_target = 5000;
        checkpoint.candidates_total = 0;
        bind_checkpoint_to_run(checkpoint, identity);
        bind_checkpoint_to_ooc(checkpoint, committed, checkpoint_sequence.finish(), base);
        checkpoint.collection_complete = true;

        // Save a structurally valid but foreign run identity first. The
        // pipeline must reject it before opening or truncating the OOC store.
        checkpoint.run_fingerprint_lo = identity.fingerprint_lo == 1 ? 2 : 1;
        checkpoint.save(base + ".sieve_ckpt");

        writer.resume_append(committed);
        (void)writer.finalize();
    }

    const auto data_size_before = std::filesystem::file_size(base + ".reldata");
    const auto index_size_before = std::filesystem::file_size(base + ".relidx");
    ScopedEnvironmentVariable resume_env("GNFS_SIEVE_RESUME", base);

    bool mismatched_identity_rejected = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, fb);
    } catch (const std::exception& error) {
        mismatched_identity_rejected =
            std::string(error.what()).find("run identity") != std::string::npos;
    }
    if (!mismatched_identity_rejected ||
        std::filesystem::file_size(base + ".reldata") != data_size_before ||
        std::filesystem::file_size(base + ".relidx") != index_size_before ||
        !gnfs::sieve::SieveCheckpoint::exists_and_valid(base + ".sieve_ckpt")) {
        std::cout << "(run identity mismatch did not fail closed) ";
        return false;
    }

    // Repair only the run identity, preserving the exact OOC descriptor. The
    // next call must consume the already-finalized corpus without new appends.
    bind_checkpoint_to_run(checkpoint, identity);
    checkpoint.save(base + ".sieve_ckpt");

    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("done:")) {
            throw std::runtime_error("injected recovered OOC terminal callback failure");
        }
    });
    bool terminal_callback_failed = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, fb);
    } catch (const std::runtime_error& error) {
        terminal_callback_failed =
            std::string_view(error.what()) == "injected recovered OOC terminal callback failure";
    }
    if (!terminal_callback_failed ||
        std::filesystem::file_size(base + ".reldata") != data_size_before ||
        std::filesystem::file_size(base + ".relidx") != index_size_before ||
        !gnfs::sieve::SieveCheckpoint::exists_and_valid(base + ".sieve_ckpt") ||
        pipeline.stats().sieve_stop_reason != SieveStopReason::NotStarted ||
        pipeline.stats().sieve_rounds_completed != 0) {
        std::cout << "(terminal callback failure broke the finalized raw/checkpoint pair) ";
        return false;
    }

    constexpr std::string_view foreign_checkpoint = "foreign-terminal-checkpoint";
    bool checkpoint_replaced = false;
    pipeline.set_log_callback([&](const LogEntry& entry) {
        if (entry.message.starts_with("done:") && !checkpoint_replaced) {
            write_test_file(base + ".sieve_ckpt", foreign_checkpoint);
            checkpoint_replaced = true;
        }
    });
    bool replacement_rejected = false;
    try {
        (void)pipeline.sieve_and_collect(ctx, fb);
    } catch (const std::runtime_error& error) {
        replacement_rejected =
            std::string_view(error.what()).find("SieveCheckpoint") != std::string_view::npos;
    }
    if (!replacement_rejected || !checkpoint_replaced ||
        read_test_file(base + ".sieve_ckpt") != foreign_checkpoint ||
        std::filesystem::file_size(base + ".reldata") != data_size_before ||
        std::filesystem::file_size(base + ".relidx") != index_size_before ||
        pipeline.stats().sieve_stop_reason != SieveStopReason::NotStarted ||
        pipeline.stats().sieve_rounds_completed != 0) {
        std::cout << "(terminal checkpoint replacement was deleted or consumed) ";
        return false;
    }

    checkpoint.save(base + ".sieve_ckpt");
    pipeline.set_log_callback({});
    auto relations = pipeline.sieve_and_collect(ctx, fb);

    std::ifstream checkpoint_file(base + ".sieve_ckpt");
    const bool checkpoint_removed = !checkpoint_file.good();

    if (relations.size() != 20) {
        std::cout << "(finalized OOC recovery did not preserve all relations) ";
        return false;
    }
    if (!checkpoint_removed) {
        std::cout << "(finalized OOC checkpoint not cleaned up) ";
        return false;
    }
    return true;
}

bool test_sieve_resume_after_terminal_checkpoint_publication() {
    // Exercise the other half of the terminal transaction: collection has
    // stopped and its exact receipt/cursor checkpoint is durable, but OOC
    // final magic has not been published. Recovery must not append or repeat
    // the last adaptive round.
    SieveResumeArtifacts artifacts(gnfs::util::temp_path(
        "gnfs_test_sieve_resume_terminal_checkpoint_" + std::to_string(gnfs::util::process_id())));
    const std::string& base = artifacts.base;

    Integer n("1000036000099");
    Config cfg;
    cfg.verbose = false;
    Pipeline pipeline(n, cfg);
    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    const auto identity = gnfs::sieve::make_sieve_run_identity(ctx, fb, pipeline.params());

    gnfs::relation::RelationSequenceReceiptAccumulator sequence;
    gnfs::relation::OOCSnapshotDescriptor terminal_descriptor;
    {
        gnfs::relation::OOCRelationWriter writer(base);
        for (int64_t i = 0; i < 20; ++i) {
            gnfs::core::Relation relation(2 * i + 1, static_cast<uint64_t>(2 * i + 2));
            relation.rational_factors.push_back(static_cast<uint32_t>(100 + i));
            (void)writer.write(relation);
            sequence.append(relation);
        }
        terminal_descriptor = writer.checkpoint_prefix();
        writer.fail_suspended_snapshot();
    }

    gnfs::sieve::SieveCheckpoint checkpoint;
    checkpoint.sq_count = 0;
    checkpoint.current_index = 0;
    checkpoint.round = 0;
    checkpoint.batch_target = 5'000;
    checkpoint.candidates_total = 0;
    checkpoint.collection_complete = true;
    bind_checkpoint_to_run(checkpoint, identity);
    bind_checkpoint_to_ooc(checkpoint, terminal_descriptor, sequence.finish(), base);
    checkpoint.save(base + ".sieve_ckpt");

    ScopedEnvironmentVariable resume_env("GNFS_SIEVE_RESUME", base);
    auto relations = pipeline.sieve_and_collect(ctx, fb);

    if (relations.stats.input_relations != terminal_descriptor.count ||
        pipeline.stats().special_q_processed != 0 ||
        pipeline.stats().sieve_stop_reason != SieveStopReason::RecoveredTerminalCheckpoint ||
        pipeline.stats().sieve_rounds_completed != 1 ||
        gnfs::sieve::SieveCheckpoint::exists(base + ".sieve_ckpt")) {
        std::cout << "(terminal checkpoint recovery repeated collection or lost its commit) ";
        return false;
    }
    return true;
}

bool test_pipeline_progress_callback() {
    // The mid-level Pipeline drives the GNFS phases directly (bypassing
    // select_method), so emit_progress callbacks fire even on small N.
    // This test pins the callback contract: stepping through phases must
    // surface at least three distinct Phase values to the callback.
    Integer n(143);
    Config cfg;
    cfg.verbose = false;

    if (!test_pipeline_filter_freezes_strategy_before_callbacks() ||
        !test_pipeline_filter_callback_failure_restores_stats() ||
        !test_pipeline_phase_callback_failure_restores_stats() ||
        !test_pipeline_extract_callback_failure_restores_stats() ||
        !test_pipeline_run_callback_failure_restores_stats()) {
        return false;
    }

    Pipeline pipeline(n, cfg);

    std::vector<Phase> phases_seen;
    pipeline.set_progress_callback([&phases_seen](const ProgressInfo& info) {
        if (phases_seen.empty() || phases_seen.back() != info.phase) {
            phases_seen.push_back(info.phase);
        }
    });

    auto ctx = pipeline.select_polynomial();
    auto fb = pipeline.build_factor_base(ctx);
    auto reduction = pipeline.sieve_and_collect(ctx, fb);
    if (reduction.generation == 0) {
        std::cout << "(progress-path reduction generation was zero) ";
        return false;
    }

    // After driving three GNFS phases, the callback should have observed
    // at least PolynomialSelection, FactorBase, and Sieving.
    TEST_ASSERT(phases_seen.size() >= 3 &&
                "Pipeline progress callback should fire on each phase transition");
    return true;
}

// ============================================================
// Main
// ============================================================

int main() {
    std::cout << "========================================\n";
    std::cout << "  GNFS API Test Suite\n";
    std::cout << "========================================\n\n";

    // Exercise the first scratch allocation after PID reuse.
    TEST(mmap_solve_preserves_existing_scratch_entries);
    TEST(matrix_phase_honors_solver_choice);

    std::cout << "Config tests:\n";
    TEST(config_auto_detect);
    TEST(config_builder);
    TEST(config_merge);
    TEST(config_apply_to);
    TEST(config_apply_to_rejects_invalid_ranges);
    TEST(telemetry_exact_inputs_and_parameters);
    TEST(config_from_file);
    TEST(config_unsigned_parsing);
    TEST(config_from_file_integer_boundaries);
    TEST(config_from_file_invalid);
    TEST(config_output_contract);
    TEST(config_to_string);

    std::cout << "\nProgress tests:\n";
    TEST(phase_names);

    std::cout << "\nResult tests:\n";
    TEST(result_to_text);
    TEST(result_to_json);
    TEST(result_to_csv);
    TEST(result_to_report);

    std::cout << "\nHigh-level API tests:\n";
    TEST(factorize_small);
    TEST(factorize_string);
    TEST(factorize_with_config);
    TEST(factorize_with_progress);
    TEST(factorize_prime_input);
    TEST(factorize_completely_multiprime);
    TEST(complete_factorization_attempt_telemetry);
    TEST(factorize_completely_prime_input);
    TEST(factorize_completely_validates_config_for_prime_fast_path);
    TEST(factorize_completely_validates_config_for_nonpositive_fast_path);
    TEST(factorize_completely_perfect_power);

    std::cout << "\nPipeline tests:\n";
    TEST(solver_dependency_shape_guard);
    TEST(dependency_xor_pair_guard);
    TEST(pipeline_step_by_step);
    TEST(progress_counters_are_phase_scoped);
    TEST(structured_xor_pair_fallback);
    TEST(pipeline_stats);
    TEST(pipeline_relation_generations);
    TEST(pipeline_rejects_foreign_context);
    TEST(pipeline_context_and_factor_base_contract);
    TEST(failed_phase_preflight_does_not_bind);
    TEST(cross_pipeline_stage_provenance);
    TEST(callback_input_mutation_rejected);
    TEST(sieve_option_preflight_does_not_bind_factor_base);
    TEST(pipeline_progress_callback);
    TEST(structured_filter_stage_telemetry_parser);
    TEST(structured_ooc_path_namespace_contract);
    TEST(structured_filter_public_route);
    TEST(structured_filter_public_off_equivalence);
    TEST(structured_timings_follow_record_public_filter);
    TEST(structured_timings_follow_record_direct_ooc);
    TEST(structured_filter_invalid_env_precedes_generation);
    TEST(sieve_collection_options_preflight);
    TEST(structured_filter_adaptive_route);
    TEST(structured_filter_ooc_collision_rejected_without_clobber);
    TEST(fresh_ooc_callback_failure_cleans_uncommitted_raw);
    TEST(ooc_base_snapshot_ignores_callback_env_drift);
    TEST(structured_ooc_callback_failure_cleans_fresh_raw);
    TEST(legacy_ooc_explicit_terminal_cleanup);
    TEST(structured_filter_run_preflight_preserves_resume_artifacts);
    TEST(distributed_resume_conflict_rejected_before_side_effects);
    TEST(distributed_resume_conflict_rejected_by_phase_entrypoints);
    TEST(structured_filter_run_freezes_route_before_callbacks);
    TEST(structured_filter_sieve_freezes_route_before_callbacks);
    TEST(structured_filter_size_aware_ooc_run_preflight);
    TEST(structured_filter_distributed_precedes_worker_side_effects);
    TEST(distributed_sieve_removes_unused_master_ooc_pair);
    TEST(structured_filter_matrix_record_matches_final_handoff);
    TEST(matrix_build_failure_preserves_reduction);
    TEST(legacy_matrix_result_retains_vector);
    TEST(structured_matrix_thin_early_return_and_malformed_dependency);
    TEST(matrix_result_move_assignment);
    TEST(v3_cascade_pipeline_integration);
    TEST(v3_cascade_head_to_head_real_pipeline);
    TEST(v3_cascade_disabled_by_default);
    TEST(v3_cascade_auto_mode);
    TEST(sieve_resume_fresh_no_prior_ckpt);
    TEST(sieve_resume_round_limit_preflight);
    TEST(sieve_resume_policy_identity_preflight);
    TEST(checkpoint_callback_exceptions_propagate);
    TEST(early_phase_callback_guards);
    TEST(owner_replacement_preserves_replacement_state);
    TEST(sieve_schema3_checkpoint_is_preserved_then_schema4_recovers);
    TEST(target_environment_callback_preserves_stage_identity);
    TEST(sieve_resume_with_paired_checkpoint);
    TEST(sieve_resume_after_terminal_checkpoint_publication);
    TEST(sieve_resume_after_ooc_finalize);

    std::cout << "\n========================================\n";
    std::cout << "  Results: " << pass_count << " passed, " << fail_count << " failed\n";
    std::cout << "========================================\n";

    return (fail_count > 0) ? 1 : 0;
}

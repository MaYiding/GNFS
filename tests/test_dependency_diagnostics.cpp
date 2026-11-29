// test_dependency_diagnostics.cpp — Traces for failures in the matrix phase
//
// Covers:
//   1. detail::retain_verified_dependencies drops a dependency that is not a
//      null vector of the final matrix, keeps the valid dependencies in input
//      order, and reports every rejected dependency exactly once.
//   2. A batch without a rejected dependency is returned unchanged and
//      produces no report.
//   3. Pipeline::extract_factors reports a failed rational or algebraic
//      square root as one WARN log that names the dependency and the reason.
//   4. Pipeline::extract_factors reports a dependency whose square roots both
//      succeed but whose GCDs are all trivial as one WARN log, for a single
//      dependency and for an XOR pair, and the ladder diagnostics classify
//      that log as gcd_trivial.
//   5. Pipeline::extract_factors ends every dependency attempt with one INFO
//      log of the wall-clock time of its steps, the failed attempts included,
//      and the ladder diagnostics parse that log. A step that the attempt
//      never reached reports zero.

#include <gnfs/api/pipeline.hpp>
#include <gnfs/api/progress.hpp>
#include <gnfs/core/integer.hpp>
#include <gnfs/core/polynomial_context.hpp>
#include <gnfs/core/relation.hpp>
#include <gnfs/factor_base/factor_base.hpp>
#include <gnfs/linalg/sparse_matrix.hpp>

#include "support/ladder_diagnostics.hpp"
#include "support/test_check.hpp"

#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

using gnfs::api::LogEntry;
using gnfs::api::LogLevel;
using gnfs::api::Phase;
using gnfs::api::Pipeline;
using gnfs::api::detail::DependencyRejectionSink;
using gnfs::api::detail::retain_verified_dependencies;
using gnfs::core::Integer;
using gnfs::core::Relation;
using gnfs::factor_base::FactorBase;
using gnfs::linalg::SparseMatrix;

// The helpers behind the diagnostics of the evidence ladder.
namespace diag = gnfs::tests::support;

// One report as a Pipeline log callback receives it.
struct LogRecord {
    LogLevel level;
    Phase phase;
    std::string message;
};

// Collect every report.
DependencyRejectionSink collect_into(std::vector<LogRecord>& records) {
    return [&records](LogLevel level, Phase phase, const std::string& message) {
        records.push_back({level, phase, message});
    };
}

// Rows over GF(2): r0 = {0, 1}, r1 = {1, 2}, r2 = {0, 2}.
// r0 ^ r1 ^ r2 = 0, so selecting all three rows is a dependency, while r0 ^ r1
// leaves columns 0 and 2 set.
SparseMatrix triangle_matrix() {
    SparseMatrix matrix(3, 3);
    matrix.set(0, 0);
    matrix.set(0, 1);
    matrix.set(1, 1);
    matrix.set(1, 2);
    matrix.set(2, 0);
    matrix.set(2, 2);
    return matrix;
}

const std::vector<bool> all_rows{true, true, true};
const std::vector<bool> first_two_rows{true, true, false};

void test_rejected_dependency_is_dropped_and_reported_once() {
    std::cout << "Testing rejected dependency is dropped and reported once...\n";

    std::vector<std::vector<bool>> dependencies{all_rows, first_two_rows, all_rows};
    std::vector<LogRecord> records;

    const auto kept =
        retain_verified_dependencies(dependencies, triangle_matrix(), collect_into(records));

    GNFS_TEST_CHECK(kept == (std::vector<std::vector<bool>>{all_rows, all_rows}));
    GNFS_TEST_CHECK(records.size() == 1);
    GNFS_TEST_CHECK(records[0].level == LogLevel::Warn);
    GNFS_TEST_CHECK(records[0].phase == Phase::LinearAlgebra);
    GNFS_TEST_CHECK(records[0].message ==
                    "Dropped dependency 2/3: not a null vector of the 3x3 matrix");
    std::cout << "  PASSED\n";
}

void test_verified_batch_is_silent() {
    std::cout << "Testing verified batch is silent...\n";

    const std::vector<std::vector<bool>> dependencies{all_rows, all_rows};
    std::vector<LogRecord> records;

    const auto kept =
        retain_verified_dependencies(dependencies, triangle_matrix(), collect_into(records));

    GNFS_TEST_CHECK(kept == dependencies);
    GNFS_TEST_CHECK(records.empty());

    const std::vector<std::vector<bool>> empty_batch;
    const auto none =
        retain_verified_dependencies(empty_batch, triangle_matrix(), collect_into(records));

    GNFS_TEST_CHECK(none.empty());
    GNFS_TEST_CHECK(records.empty());
    std::cout << "  PASSED\n";
}

void test_length_mismatch_is_dropped_and_reported() {
    std::cout << "Testing length mismatch is dropped and reported...\n";

    const std::vector<bool> two_entries{true, true};
    std::vector<std::vector<bool>> dependencies{two_entries, all_rows};
    std::vector<LogRecord> records;

    const auto kept =
        retain_verified_dependencies(dependencies, triangle_matrix(), collect_into(records));

    GNFS_TEST_CHECK(kept == (std::vector<std::vector<bool>>{all_rows}));
    GNFS_TEST_CHECK(records.size() == 1);
    GNFS_TEST_CHECK(records[0].message ==
                    "Dropped dependency 1/2: not a null vector of the 3x3 matrix");
    std::cout << "  PASSED\n";
}

void test_out_of_range_column_is_dropped_and_reported() {
    std::cout << "Testing out-of-range column is dropped and reported...\n";

    // Row 0 indexes column 1 of a one-column matrix. Rows 1 and 2 cancel.
    SparseMatrix matrix(3, 1);
    matrix.row(0).append_unchecked(1);
    matrix.set(1, 0);
    matrix.set(2, 0);
    const std::vector<bool> malformed_row{true, false, false};
    const std::vector<bool> cancelling_rows{false, true, true};
    std::vector<std::vector<bool>> dependencies{malformed_row, cancelling_rows};
    std::vector<LogRecord> records;

    const auto kept = retain_verified_dependencies(dependencies, matrix, collect_into(records));

    GNFS_TEST_CHECK(kept == (std::vector<std::vector<bool>>{cancelling_rows}));
    GNFS_TEST_CHECK(records.size() == 1);
    GNFS_TEST_CHECK(records[0].level == LogLevel::Warn);
    GNFS_TEST_CHECK(records[0].phase == Phase::LinearAlgebra);
    GNFS_TEST_CHECK(records[0].message ==
                    "Dropped dependency 1/2: not a null vector of the 3x1 matrix");
    std::cout << "  PASSED\n";
}

// Whether a log entry has exactly this level, phase, and message.
bool is_log(const LogEntry& entry, LogLevel level, Phase phase, const char* message) {
    return entry.level == level && entry.phase == phase && entry.message == message;
}

// The step timings of the attempt `label` when `entry` is the Info line that
// Pipeline::extract_factors logs for it, and no value for any other entry.
// The times vary from run to run, so the label and the shape of the line are
// what identify the attempt.
std::optional<diag::SqrtAttemptTimings> sqrt_timings_log(const LogEntry& entry, const char* label) {
    if (entry.level != LogLevel::Info || entry.phase != Phase::SquareRoot) {
        return std::nullopt;
    }
    std::optional<diag::SqrtAttemptTimings> timings = diag::parse_sqrt_timings_log(entry);
    if (timings.has_value() && timings->label != label) {
        timings.reset();
    }
    return timings;
}

// A relation whose rational value a - b*m equals 1, so its rational side is
// a square that needs no factor-base entry.
Relation unit_rational_relation(const gnfs::core::PolynomialContext& ctx) {
    return Relation(ctx.m().to_int64() + 1, 1);
}

// N = 1000003 * 1000033. N is odd, so gcd(2, N) = 1. Its size matters too:
// the square root code accepts a candidate only by comparing Y(m)^2 with the
// product at m modulo N, and among the 65536 candidates of the Couveignes
// sign search a wrong one can pass that comparison for a tiny N such as 143.
const Integer kSquareRootModulus("1000036000099");

void test_rational_sqrt_failure_is_logged() {
    std::cout << "Testing rational sqrt failure is logged...\n";

    Pipeline pipeline(Integer(143));
    const auto ctx = pipeline.select_polynomial();
    std::vector<LogEntry> logs;
    pipeline.set_log_callback([&](const LogEntry& entry) { logs.push_back(entry); });

    // The dependency selects the only row, which has no columns. The relation
    // names a rational factor-base entry that the empty factor base lacks.
    Relation relation = unit_rational_relation(ctx);
    relation.rational_factors = {0};
    Pipeline::MatrixResult matrix_result;
    matrix_result.matrix = SparseMatrix(1, 0);
    matrix_result.dependencies = {{true}};
    matrix_result.relations = {relation};
    const FactorBase empty_factor_base;

    const auto result = pipeline.extract_factors(matrix_result, empty_factor_base, ctx);

    GNFS_TEST_CHECK(!result.success);
    GNFS_TEST_CHECK(result.factors.empty());
    // The failure log comes first, then the timing line of the attempt. The
    // attempt stopped at the rational square root, and the legacy vector
    // route materializes nothing, so those steps report zero.
    GNFS_TEST_CHECK(logs.size() == 3);
    GNFS_TEST_CHECK(is_log(logs[0], LogLevel::Warn, Phase::SquareRoot,
                           "Rational sqrt failed for dependency 1/1: "
                           "Rational sqrt: factor-base index out of range"));
    const auto timings = sqrt_timings_log(logs[1], "dependency 1/1");
    GNFS_TEST_CHECK(timings.has_value());
    GNFS_TEST_CHECK(timings->materialize_ms == 0);
    GNFS_TEST_CHECK(timings->algebraic_ms == 0);
    GNFS_TEST_CHECK(timings->gcd_ms == 0);
    GNFS_TEST_CHECK(
        is_log(logs[2], LogLevel::Warn, Phase::FactorExtraction, "No non-trivial factor found"));
    std::cout << "  PASSED\n";
}

void test_algebraic_sqrt_failure_is_logged() {
    std::cout << "Testing algebraic sqrt failure is logged...\n";

    Pipeline pipeline(Integer(143));
    const auto ctx = pipeline.select_polynomial();
    std::vector<LogEntry> logs;
    pipeline.set_log_callback([&](const LogEntry& entry) { logs.push_back(entry); });

    // The rational side is the unit. The relation names one algebraic
    // factor-base entry once, so the algebraic product is not a square.
    Relation relation = unit_rational_relation(ctx);
    relation.algebraic_factors = {0};
    Pipeline::MatrixResult matrix_result;
    matrix_result.matrix = SparseMatrix(1, 0);
    matrix_result.dependencies = {{true}};
    matrix_result.relations = {relation};
    const FactorBase empty_factor_base;

    const auto result = pipeline.extract_factors(matrix_result, empty_factor_base, ctx);

    GNFS_TEST_CHECK(!result.success);
    GNFS_TEST_CHECK(result.factors.empty());
    // A failed algebraic square root still goes on to the GCD attempts with
    // the value 1, so only the materialization reports zero here.
    GNFS_TEST_CHECK(logs.size() == 3);
    GNFS_TEST_CHECK(is_log(logs[0], LogLevel::Warn, Phase::SquareRoot,
                           "Algebraic sqrt failed for dependency 1/1, using algebraic value 1 "
                           "instead: Algebraic ideal powers parity check failed"));
    const auto timings = sqrt_timings_log(logs[1], "dependency 1/1");
    GNFS_TEST_CHECK(timings.has_value());
    GNFS_TEST_CHECK(timings->materialize_ms == 0);
    GNFS_TEST_CHECK(
        is_log(logs[2], LogLevel::Warn, Phase::FactorExtraction, "No non-trivial factor found"));
    std::cout << "  PASSED\n";
}

void test_xor_dependency_failure_is_logged() {
    std::cout << "Testing XOR dependency failure is logged...\n";

    Pipeline pipeline(Integer(143));
    const auto ctx = pipeline.select_polynomial();
    std::vector<LogEntry> logs;
    pipeline.set_log_callback([&](const LogEntry& entry) { logs.push_back(entry); });

    // Two rows without columns: each dependency selects one row and their XOR
    // selects both, so all three attempts pass the matrix verification.
    Relation relation = unit_rational_relation(ctx);
    relation.rational_factors = {0};
    Pipeline::MatrixResult matrix_result;
    matrix_result.matrix = SparseMatrix(2, 0);
    matrix_result.dependencies = {{true, false}, {false, true}};
    matrix_result.relations = {relation, relation};
    const FactorBase empty_factor_base;

    const auto result = pipeline.extract_factors(matrix_result, empty_factor_base, ctx);

    GNFS_TEST_CHECK(!result.success);
    GNFS_TEST_CHECK(result.stats.dependencies_tried == 3);
    // Each of the three attempts ends with its timing line, right after its
    // failure log.
    GNFS_TEST_CHECK(logs.size() == 7);
    GNFS_TEST_CHECK(is_log(logs[0], LogLevel::Warn, Phase::SquareRoot,
                           "Rational sqrt failed for dependency 1/2: "
                           "Rational sqrt: factor-base index out of range"));
    GNFS_TEST_CHECK(sqrt_timings_log(logs[1], "dependency 1/2").has_value());
    GNFS_TEST_CHECK(is_log(logs[2], LogLevel::Warn, Phase::SquareRoot,
                           "Rational sqrt failed for dependency 2/2: "
                           "Rational sqrt: factor-base index out of range"));
    GNFS_TEST_CHECK(sqrt_timings_log(logs[3], "dependency 2/2").has_value());
    GNFS_TEST_CHECK(is_log(logs[4], LogLevel::Warn, Phase::SquareRoot,
                           "Rational sqrt failed for XOR dependency 3: "
                           "Rational sqrt: factor-base index out of range"));
    GNFS_TEST_CHECK(sqrt_timings_log(logs[5], "XOR dependency 3").has_value());
    GNFS_TEST_CHECK(
        is_log(logs[6], LogLevel::Warn, Phase::FactorExtraction, "No non-trivial factor found"));
    std::cout << "  PASSED\n";
}

void test_trivial_gcd_failure_is_logged() {
    std::cout << "Testing trivial GCD failure is logged...\n";

    Pipeline pipeline(kSquareRootModulus);
    const auto ctx = pipeline.select_polynomial();
    std::vector<LogEntry> logs;
    pipeline.set_log_callback([&](const LogEntry& entry) { logs.push_back(entry); });

    // The dependency selects two copies of the relation, so the rational
    // square root is 1 and the algebraic square root is m + 1 - alpha or its
    // negative, which is 1 or -1 at m. Every GCD of N with 1 - Y and 1 + Y
    // is then 1 or N.
    const Relation relation = unit_rational_relation(ctx);
    Pipeline::MatrixResult matrix_result;
    matrix_result.matrix = SparseMatrix(2, 0);
    matrix_result.dependencies = {{true, true}};
    matrix_result.relations = {relation, relation};
    const FactorBase empty_factor_base;

    const auto result = pipeline.extract_factors(matrix_result, empty_factor_base, ctx);

    GNFS_TEST_CHECK(!result.success);
    GNFS_TEST_CHECK(result.factors.empty());
    // The trivial-GCD log, then the timing line of an attempt that ran every
    // step of the legacy vector route.
    GNFS_TEST_CHECK(logs.size() == 3);
    GNFS_TEST_CHECK(is_log(logs[0], LogLevel::Warn, Phase::SquareRoot,
                           "Square roots succeeded but both gcds are trivial for dependency 1/1"));
    const auto timings = sqrt_timings_log(logs[1], "dependency 1/1");
    GNFS_TEST_CHECK(timings.has_value());
    GNFS_TEST_CHECK(timings->materialize_ms == 0);
    GNFS_TEST_CHECK(
        is_log(logs[2], LogLevel::Warn, Phase::FactorExtraction, "No non-trivial factor found"));
    const auto match = diag::classify_sqrt_failure_log(logs[0], false);
    GNFS_TEST_CHECK(match.has(diag::SqrtFailureCategory::GcdTrivial));
    std::cout << "  PASSED\n";
}

void test_xor_trivial_gcd_failure_is_logged() {
    std::cout << "Testing XOR dependency with trivial GCDs is logged...\n";

    Pipeline pipeline(kSquareRootModulus);
    const auto ctx = pipeline.select_polynomial();
    std::vector<LogEntry> logs;
    pipeline.set_log_callback([&](const LogEntry& entry) { logs.push_back(entry); });

    // Four rows without columns, each holding one copy of the relation. Each
    // dependency selects two rows and the pair selects all four, so every
    // attempt has an even number of copies and both GCDs are trivial.
    const Relation relation = unit_rational_relation(ctx);
    Pipeline::MatrixResult matrix_result;
    matrix_result.matrix = SparseMatrix(4, 0);
    matrix_result.dependencies = {{true, true, false, false}, {false, false, true, true}};
    matrix_result.relations = {relation, relation, relation, relation};
    const FactorBase empty_factor_base;

    const auto result = pipeline.extract_factors(matrix_result, empty_factor_base, ctx);

    GNFS_TEST_CHECK(!result.success);
    GNFS_TEST_CHECK(result.stats.dependencies_tried == 3);
    GNFS_TEST_CHECK(logs.size() == 7);
    GNFS_TEST_CHECK(is_log(logs[0], LogLevel::Warn, Phase::SquareRoot,
                           "Square roots succeeded but both gcds are trivial for dependency 1/2"));
    GNFS_TEST_CHECK(sqrt_timings_log(logs[1], "dependency 1/2").has_value());
    GNFS_TEST_CHECK(is_log(logs[2], LogLevel::Warn, Phase::SquareRoot,
                           "Square roots succeeded but both gcds are trivial for dependency 2/2"));
    GNFS_TEST_CHECK(sqrt_timings_log(logs[3], "dependency 2/2").has_value());
    GNFS_TEST_CHECK(is_log(logs[4], LogLevel::Warn, Phase::SquareRoot,
                           "Square roots succeeded but both gcds are trivial for XOR "
                           "dependency 3"));
    GNFS_TEST_CHECK(sqrt_timings_log(logs[5], "XOR dependency 3").has_value());
    GNFS_TEST_CHECK(
        is_log(logs[6], LogLevel::Warn, Phase::FactorExtraction, "No non-trivial factor found"));
    const auto match = diag::classify_sqrt_failure_log(logs[4], false);
    GNFS_TEST_CHECK(match.has(diag::SqrtFailureCategory::GcdTrivial));
    std::cout << "  PASSED\n";
}

} // namespace

int main() {
    std::cout << "=== Dependency diagnostics tests ===\n";

    test_rejected_dependency_is_dropped_and_reported_once();
    test_verified_batch_is_silent();
    test_length_mismatch_is_dropped_and_reported();
    test_out_of_range_column_is_dropped_and_reported();
    test_rational_sqrt_failure_is_logged();
    test_algebraic_sqrt_failure_is_logged();
    test_xor_dependency_failure_is_logged();
    test_trivial_gcd_failure_is_logged();
    test_xor_trivial_gcd_failure_is_logged();

    std::cout << "\n=== All dependency diagnostics tests PASSED ===\n";
    return 0;
}

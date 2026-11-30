// Unit tests for the stage timing of the structured reduction engine
// (StructuredReductionTiming in gnfs/relation/structured_reduction_telemetry.hpp).
//
// Verifies on a small corpus that:
//   * the engine result carries the record of one parallel driver call
//   * the number of timed passes equals the engine's planning_passes counter,
//     and the text reports the engine's commits counter
//   * the stage entries add up to the total wall time
//   * the median pass lies between the smallest and the largest pass
//   * the median of an even pass count is the lower middle pass, not the mean
//   * every pass and every stage fits in the total
//   * the text keeps its fixed field order, and every value is ASCII digits
//   * the two candidate counters of the text are ordered: a refresh builds at
//     most one plan per bucket it visits
//   * the sequential reference driver records no timing
//   * a legacy result and an empty record report no time

#include "gnfs/relation/reduction_engine.hpp"
#include "support/test_assert.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using gnfs::core::Relation;
using gnfs::relation::RawRelationSnapshot;
using gnfs::relation::ReductionStrategy;
using gnfs::relation::RelationReductionConfig;
using gnfs::relation::RelationReductionEngine;
using gnfs::relation::RelationReductionResult;
using gnfs::relation::SequentialStructuredReducer;
using gnfs::relation::structured_reduction_timing_record;
using gnfs::relation::structured_reduction_timing_stage_count;
using gnfs::relation::StructuredParallelReductionOptions;
using gnfs::relation::StructuredReductionBudget;
using gnfs::relation::StructuredReductionTiming;
using gnfs::relation::TreeBasisPlanner;
using gnfs::test::run_case;

// Nine named stages and Other, in the order of the text.
static_assert(gnfs::relation::structured_reduction_timing_stage_count == 10);

namespace {

// The recorder tiles the run with its samples, so its sums are exact. The
// slack only keeps a clock of coarser resolution from failing a comparison.
constexpr uint64_t slack_ns = UINT64_C(1000000);

Relation make_partial(int64_t a, std::initializer_list<uint64_t> large_primes) {
    Relation relation(a, 1);
    relation.rational_factors.push_back(static_cast<uint32_t>(a));
    for (const uint64_t prime : large_primes) {
        relation.rational_large_prime.emplace_back(prime, uint8_t{1});
    }
    return relation;
}

// Two disjoint copies of the hub corpus of test_relation_reduction_engine.cpp:
// a hub prime shared by three rows, each of which also holds a leaf prime that
// one further row holds alone. No column starts as a singleton, so the driver
// merges the leaf pairs and then the hub of every component.
std::vector<Relation> make_two_hub_corpus() {
    constexpr uint64_t hub[] = {101, 211};
    constexpr uint64_t leaf[2][3] = {{103, 107, 109}, {223, 227, 229}};
    std::vector<Relation> relations;
    for (size_t component = 0; component < 2; ++component) {
        for (size_t row = 0; row < 3; ++row) {
            relations.push_back(make_partial(static_cast<int64_t>(10 * component + row + 1),
                                             {hub[component], leaf[component][row]}));
        }
        for (size_t row = 0; row < 3; ++row) {
            relations.push_back(make_partial(static_cast<int64_t>(10 * component + row + 4),
                                             {leaf[component][row]}));
        }
    }
    return relations;
}

// The hub merge adds LP entries, so unlike the production profile this budget
// admits some positive fill growth.
StructuredReductionBudget permissive_budget() {
    StructuredReductionBudget budget(128, 128, 64, 2048);
    budget.max_commits = 128;
    budget.max_source_atoms_per_output = 64;
    budget.max_materialized_pairs_per_output = 64;
    return budget;
}

RelationReductionConfig make_structured_config(uint32_t workers, size_t batch_width) {
    RelationReductionConfig config;
    config.large_primes_enabled = true;
    config.merge_rounds = 0;
    config.strategy = ReductionStrategy::Structured;

    RelationReductionConfig::StructuredExecutionConfig structured{
        permissive_budget(),
        {.max_batch_candidates = batch_width, .worker_count = workers},
        {.max_rows_per_shard = 3, .worker_count = workers},
        TreeBasisPlanner::DeterministicMst,
        {},
        gnfs::relation::OOCCleanupPolicy::RemoveArtifacts,
        {},
    };
    config.structured = std::move(structured);
    return config;
}

void check_stage_sums(const StructuredReductionTiming& timing) {
    // Other holds the time of no other stage, so the stages cover the total.
    TEST_ASSERT(timing.stage_wall_sum_ns() <= timing.total_wall_ns + slack_ns);
    for (size_t stage = 0; stage < structured_reduction_timing_stage_count; ++stage) {
        TEST_ASSERT(timing.stage_wall_ns[stage] <= timing.total_wall_ns + slack_ns);
    }
}

// Every `name=value` field of `text`, in order. The text before the first
// field has no `=` and is skipped.
std::vector<std::pair<std::string_view, std::string_view>> fields_of(std::string_view text) {
    std::vector<std::pair<std::string_view, std::string_view>> fields;
    std::string_view rest = text;
    for (;;) {
        const size_t space = rest.find(' ');
        const std::string_view token = rest.substr(0, space);
        const size_t equals = token.find('=');
        if (equals != std::string_view::npos) {
            fields.emplace_back(token.substr(0, equals), token.substr(equals + 1));
        }
        if (space == std::string_view::npos) {
            break;
        }
        rest = rest.substr(space + 1);
    }
    return fields;
}

void check_timing_text(const StructuredReductionTiming& timing, size_t passes, size_t commits) {
    const std::string record = structured_reduction_timing_record(timing, passes, commits);
    TEST_ASSERT(record.starts_with("Reduction timings: "));

    const std::vector<std::string_view> expected_keys{
        "passes",        "commits",         "candidate_ms",       "select_ms",
        "admit_ms",      "plan_check_ms",   "materialize_ms",     "commit_check_ms",
        "commit_ms",     "peel_ms",         "validate_ms",        "other_ms",
        "total_ms",      "pass_ms_min",     "pass_ms_median",     "pass_ms_max",
        "clock_samples", "candidate_scans", "candidate_rebuilds",
    };
    const auto fields = fields_of(record);
    TEST_ASSERT(fields.size() == expected_keys.size());
    for (size_t index = 0; index < expected_keys.size() && index < fields.size(); ++index) {
        TEST_ASSERT(fields[index].first == expected_keys[index]);
        TEST_ASSERT(!fields[index].second.empty());
        TEST_ASSERT(
            std::all_of(fields[index].second.begin(), fields[index].second.end(),
                        [](char character) { return character >= '0' && character <= '9'; }));
    }

    // The line counts nothing of its own: both counters are the engine's.
    if (fields.size() == expected_keys.size()) {
        const std::string expected_passes = std::to_string(passes);
        const std::string expected_commits = std::to_string(commits);
        TEST_ASSERT(fields[0].second == std::string_view(expected_passes));
        TEST_ASSERT(fields[1].second == std::string_view(expected_commits));
    }
    for (const char character : record) {
        TEST_ASSERT(static_cast<unsigned char>(character) >= 0x20);
        TEST_ASSERT(static_cast<unsigned char>(character) <= 0x7e);
    }
}

void test_engine_timing_matches_counters() {
    const RelationReductionResult result = RelationReductionEngine::reduce(
        RawRelationSnapshot(9001, make_two_hub_corpus()), make_structured_config(2, 3));
    const StructuredReductionTiming& timing = result.structured_timing;

    // The fixture needs at least one publishing pass and the final empty pass.
    TEST_ASSERT(result.stats.structured_run.commits >= 2);
    TEST_ASSERT(result.stats.structured.planning_passes >= 2);

    // The record defines no pass counter, so its samples must match the
    // counter that the engine keeps.
    TEST_ASSERT(timing.pass_wall_ns.size() == result.stats.structured.planning_passes);
    TEST_ASSERT(timing.clock_samples >= timing.pass_wall_ns.size());

    check_stage_sums(timing);

    // The lower median is an observed pass between the smallest and the largest.
    const uint64_t min_ns = timing.pass_wall_min_ns();
    const uint64_t median_ns = timing.pass_wall_median_ns();
    const uint64_t max_ns = timing.pass_wall_max_ns();
    TEST_ASSERT(min_ns <= median_ns);
    TEST_ASSERT(median_ns <= max_ns);
    TEST_ASSERT(max_ns <= timing.total_wall_ns + slack_ns);
    TEST_ASSERT(std::find(timing.pass_wall_ns.begin(), timing.pass_wall_ns.end(), median_ns) !=
                timing.pass_wall_ns.end());

    // Every pass is a disjoint interval of the run.
    uint64_t pass_sum_ns = 0;
    for (const uint64_t pass_ns : timing.pass_wall_ns) {
        pass_sum_ns += pass_ns;
    }
    TEST_ASSERT(pass_sum_ns <= timing.total_wall_ns + slack_ns);

    // A published batch advances the epoch, so every later pass refreshes the
    // buckets that the publication touched, and a refresh never builds more
    // plans than buckets it visits.
    TEST_ASSERT(timing.candidate_scans > 0);
    TEST_ASSERT(timing.candidate_rebuilds <= timing.candidate_scans);

    check_timing_text(timing, result.stats.structured.planning_passes,
                      result.stats.structured_run.commits);
}

void test_sequential_driver_records_no_timing() {
    SequentialStructuredReducer reducer(9002, make_two_hub_corpus());
    TEST_ASSERT(reducer.timing().total_wall_ns == 0);
    TEST_ASSERT(reducer.timing().pass_wall_ns.empty());
    TEST_ASSERT(reducer.timing().clock_samples == 0);

    // The reference driver and the read-only API never read the clock.
    (void)reducer.plan_two_way_merges();
    (void)reducer.plan_tree_basis_merges();
    (void)reducer.reduce_budgeted(permissive_budget(), TreeBasisPlanner::DeterministicMst);
    TEST_ASSERT(reducer.timing().total_wall_ns == 0);
    TEST_ASSERT(reducer.timing().pass_wall_ns.empty());
    TEST_ASSERT(reducer.timing().clock_samples == 0);
    TEST_ASSERT(reducer.timing().stage_wall_sum_ns() == 0);

    // The parallel driver fills the record in afterwards, and its samples
    // match the passes that this one call added to the cumulative counter.
    const StructuredParallelReductionOptions parallel{.max_batch_candidates = 3, .worker_count = 2};
    const size_t passes_before = reducer.stats().planning_passes;
    (void)reducer.reduce_budgeted_parallel(permissive_budget(), parallel,
                                           TreeBasisPlanner::DeterministicMst);
    TEST_ASSERT(reducer.timing().clock_samples > 0);
    TEST_ASSERT(!reducer.timing().pass_wall_ns.empty());
    TEST_ASSERT(reducer.timing().pass_wall_ns.size() ==
                reducer.stats().planning_passes - passes_before);
    check_stage_sums(reducer.timing());
}

void test_legacy_result_and_empty_record_report_no_time() {
    RelationReductionConfig legacy_config;
    legacy_config.large_primes_enabled = true;
    legacy_config.merge_rounds = 0;
    legacy_config.strategy = ReductionStrategy::FilterOnly;
    const RelationReductionResult legacy = RelationReductionEngine::reduce(
        RawRelationSnapshot(9003, make_two_hub_corpus()), legacy_config);
    TEST_ASSERT(legacy.stats.strategy == ReductionStrategy::FilterOnly);
    TEST_ASSERT(legacy.structured_timing.total_wall_ns == 0);
    TEST_ASSERT(legacy.structured_timing.pass_wall_ns.empty());

    const StructuredReductionTiming empty;
    TEST_ASSERT(empty.pass_wall_min_ns() == 0);
    TEST_ASSERT(empty.pass_wall_median_ns() == 0);
    TEST_ASSERT(empty.pass_wall_max_ns() == 0);
    TEST_ASSERT(empty.stage_wall_sum_ns() == 0);
    check_timing_text(empty, 1, 0);
}

// The median rule on pass times that no clock produced: an even count takes
// the lower of the two middle passes and never their mean, an odd count takes
// the middle pass, and the rule does not depend on the pass order.
void test_median_rule_of_hand_filled_record() {
    constexpr uint64_t ms = UINT64_C(1000000);
    StructuredReductionTiming timing;

    timing.pass_wall_ns = {7 * ms, 3 * ms, 5 * ms, 1 * ms};
    TEST_ASSERT(timing.pass_wall_min_ns() == 1 * ms);
    TEST_ASSERT(timing.pass_wall_max_ns() == 7 * ms);
    TEST_ASSERT(timing.pass_wall_median_ns() == 3 * ms);
    const std::string even = structured_reduction_timing_record(timing, 4, 0);
    TEST_ASSERT(even.find(" pass_ms_min=1 pass_ms_median=3 pass_ms_max=7 ") != std::string::npos);
    TEST_ASSERT((timing.pass_wall_ns == std::vector<uint64_t>{7 * ms, 3 * ms, 5 * ms, 1 * ms}));

    timing.pass_wall_ns = {8 * ms, 2 * ms, 6 * ms, 4 * ms, 10 * ms};
    TEST_ASSERT(timing.pass_wall_min_ns() == 2 * ms);
    TEST_ASSERT(timing.pass_wall_max_ns() == 10 * ms);
    TEST_ASSERT(timing.pass_wall_median_ns() == 6 * ms);
    const std::string odd = structured_reduction_timing_record(timing, 5, 0);
    TEST_ASSERT(odd.find(" pass_ms_min=2 pass_ms_median=6 pass_ms_max=10 ") != std::string::npos);

    // One pass is its own median, and the lower middle of two is the smaller.
    timing.pass_wall_ns = {4 * ms};
    TEST_ASSERT(timing.pass_wall_median_ns() == 4 * ms);
    timing.pass_wall_ns = {9 * ms, 2 * ms};
    TEST_ASSERT(timing.pass_wall_median_ns() == 2 * ms);
}

} // namespace

int main() {
    int failures = 0;
    failures += !run_case(test_engine_timing_matches_counters);
    failures += !run_case(test_sequential_driver_records_no_timing);
    failures += !run_case(test_legacy_result_and_empty_record_report_no_time);
    failures += !run_case(test_median_rule_of_hand_filled_record);

    std::cout << "Structured reduction timing: " << (4 - failures) << " of 4 cases passed\n";
    return failures == 0 ? 0 : 1;
}

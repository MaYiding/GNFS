// Unit tests for the incremental candidate enumeration of the structured
// reduction engine (IncrementalSchedule and FullRebuildSchedule in
// src/relation/structured_reduction.cpp).
//
// The parallel driver keeps one sort key per LP bucket. Its first planning pass
// enumerates every bucket; a later pass rebuilds only the candidates of the
// buckets that the previous publication and its peel touched. The test build
// keeps the per-pass full enumeration as a reference schedule behind the test
// hooks. On corpora that need several planning passes the tests check that:
//   * every published batch, the rows it appended, and the rows that the peel
//     after it removed are the same on both paths, pass by pass
//   * the final state and every statistic are the same on both paths
//   * the width-one run of the incremental path agrees with the sequential
//     reference driver
//   * randomized overlapping corpora agree under every budget profile,
//     including the profiles that end a wave without a publication
//   * the candidate counters of the timing record equal a count made from the
//     published batches alone, and equal the numbers traced by hand

#include "gnfs/relation/structured_reduction.hpp"

#if !defined(GNFS_STRUCTURED_REDUCTION_TEST_HOOKS)
#error "test_structured_candidate_index requires GNFS_STRUCTURED_REDUCTION_TEST_HOOKS"
#endif

#include "support/test_assert.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <random>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

using gnfs::core::Relation;
using gnfs::relation::LargePrimeKey;
using gnfs::relation::SequentialStructuredReducer;
using gnfs::relation::SourceCombination;
using gnfs::relation::structured_reduction_timing_record;
using gnfs::relation::StructuredParallelReductionOptions;
using gnfs::relation::StructuredReductionBudget;
using gnfs::relation::StructuredReductionRunResult;
using gnfs::relation::StructuredReductionStats;
using gnfs::relation::StructuredReductionStopReason;
using gnfs::relation::StructuredRowId;
using gnfs::relation::structured_reduction_testing::CommitTrace;
using gnfs::relation::structured_reduction_testing::CommitTraceEntry;
using gnfs::relation::structured_reduction_testing::CommitTraceSlot;
using gnfs::relation::structured_reduction_testing::Hook;
using gnfs::relation::structured_reduction_testing::reduce_budgeted_parallel_with_hook;
using gnfs::test::run_case;

namespace {

constexpr uint64_t fixture_generation = 61'001;

[[nodiscard]] constexpr LargePrimeKey rational_key(uint64_t prime) noexcept {
    return LargePrimeKey{prime, 0, false};
}

[[nodiscard]] Relation make_relation(int64_t a, std::initializer_list<LargePrimeKey> lp_keys) {
    Relation relation(a, 1);
    for (const auto& key : lp_keys)
        relation.rational_large_prime.emplace_back(key.prime, uint8_t{1});
    return relation;
}

[[nodiscard]] StructuredReductionBudget generous_budget() {
    StructuredReductionBudget budget(64, 64, 64, 1024);
    budget.max_commits = 64;
    budget.max_pivot_weight = 8;
    budget.max_source_atoms_per_output = 16;
    budget.max_odd_lp_keys_per_output = 32;
    budget.max_output_lp_nnz_per_commit =
        7 * static_cast<size_t>(Relation::MAX_SERIALIZED_LARGE_PRIMES) * 2;
    budget.max_materialized_pairs_per_output = 32;
    budget.max_factor_entries_per_side = 32;
    budget.max_persisted_lp_entries_per_side = Relation::MAX_SERIALIZED_LARGE_PRIMES;
    return budget;
}

[[nodiscard]] StructuredParallelReductionOptions parallel_options(size_t width, uint32_t workers) {
    StructuredParallelReductionOptions options;
    options.max_batch_candidates = width;
    options.worker_count = workers;
    return options;
}

// Eleven LP columns and seventeen rows. No column has active degree one, so
// the initial singleton peel removes nothing.
//
//   rows  0, 1 : {s1}                       rows  8, 9 : {p, q}
//   rows  2, 3 : {s2}                       row  10     : {q}
//   rows  4..7 : {a,x} {a,y} {b,x} {b,y}    rows 11..13 : {h,k1} {h,k2} {h,k3}
//                                           rows 14..16 : {k1,k2} {k2,k3} {k3,k1}
//
// The two-way merges of a and b leave rows {x,y} that pair again, the hub h
// and the triangle k1,k2,k3 hold tree-basis candidates, and q drops to degree
// one as soon as p has merged.
[[nodiscard]] std::vector<Relation> chain_fixture() {
    const LargePrimeKey s1 = rational_key(101);
    const LargePrimeKey s2 = rational_key(103);
    const LargePrimeKey p = rational_key(107);
    const LargePrimeKey q = rational_key(109);
    const LargePrimeKey a = rational_key(113);
    const LargePrimeKey b = rational_key(127);
    const LargePrimeKey x = rational_key(131);
    const LargePrimeKey y = rational_key(137);
    const LargePrimeKey h = rational_key(139);
    const LargePrimeKey k1 = rational_key(149);
    const LargePrimeKey k2 = rational_key(151);
    const LargePrimeKey k3 = rational_key(157);
    return {
        make_relation(1, {s1}),      make_relation(2, {s1}),      make_relation(3, {s2}),
        make_relation(4, {s2}),      make_relation(5, {a, x}),    make_relation(6, {a, y}),
        make_relation(7, {b, x}),    make_relation(8, {b, y}),    make_relation(9, {p, q}),
        make_relation(10, {p, q}),   make_relation(11, {q}),      make_relation(12, {h, k1}),
        make_relation(13, {h, k2}),  make_relation(14, {h, k3}),  make_relation(15, {k1, k2}),
        make_relation(16, {k2, k3}), make_relation(17, {k3, k1}),
    };
}

// Everything that a run leaves behind: its result, the active flag, the
// sources, and the LP support of every row, and every statistic.
struct StateSnapshot final {
    StructuredReductionRunResult run;
    uint64_t incidence_epoch = 0;
    std::vector<uint8_t> active;
    std::vector<SourceCombination> sources;
    std::vector<std::vector<LargePrimeKey>> lp_keys;
    StructuredReductionStats stats;
};

[[nodiscard]] StateSnapshot capture_state(const SequentialStructuredReducer& reducer,
                                          const StructuredReductionRunResult& run) {
    StateSnapshot state;
    state.run = run;
    state.incidence_epoch = reducer.incidence_epoch();
    for (size_t row = 0; row < reducer.total_row_count(); ++row) {
        const StructuredRowId id{static_cast<uint64_t>(row)};
        state.active.push_back(reducer.is_active(id) ? uint8_t{1} : uint8_t{0});
        state.sources.push_back(reducer.sources(id));
        const auto keys = reducer.lp_keys(id);
        state.lp_keys.emplace_back(keys.begin(), keys.end());
    }
    state.stats = reducer.stats();
    return state;
}

[[nodiscard]] bool same_state(const StateSnapshot& lhs, const StateSnapshot& rhs) {
    return lhs.run == rhs.run && lhs.incidence_epoch == rhs.incidence_epoch &&
           lhs.active == rhs.active && lhs.sources == rhs.sources && lhs.lp_keys == rhs.lp_keys &&
           lhs.stats == rhs.stats;
}

struct TracedRun final {
    StructuredReductionRunResult run;
    CommitTrace trace;
};

// Runs the parallel driver on `reducer` and returns its result together with
// the trace of its published batches. `full_rebuild` selects the reference
// schedule.
[[nodiscard]] TracedRun run_with_trace(SequentialStructuredReducer& reducer,
                                       const StructuredReductionBudget& budget,
                                       const StructuredParallelReductionOptions& options,
                                       bool full_rebuild) {
    TracedRun traced;
    Hook hook;
    hook.commit_trace = &traced.trace;
    hook.full_rebuild_schedule = full_rebuild;
    traced.run = reduce_budgeted_parallel_with_hook(reducer, budget, options, hook);
    return traced;
}

// The trace lists the publishing passes in order, every slot of a batch is
// one commit, and the rows of the trace add up to the run result.
void check_trace_shape(const CommitTrace& trace, const StructuredReductionRunResult& run) {
    size_t passes = 0;
    size_t slots = 0;
    size_t output_rows = 0;
    for (const CommitTraceEntry& entry : trace) {
        TEST_ASSERT(entry.pass > passes);
        passes = entry.pass;
        TEST_ASSERT(!entry.slots.empty());
        slots += entry.slots.size();
        output_rows += entry.output_rows.size();
        for (const CommitTraceSlot& slot : entry.slots)
            TEST_ASSERT(slot.members.size() >= 2);
    }
    TEST_ASSERT(slots == run.commits);
    TEST_ASSERT(output_rows == run.emitted_rows);
}

struct RefreshCount final {
    size_t scans = 0;
    size_t rebuilds = 0;
};

// Counts the incremental refreshes from the published batches alone, with a
// model that knows nothing about buckets: a row is a set of LP columns, a
// publication consumes the members of its slots and appends its output rows,
// a peel removes the unique active row of every column of degree one until
// none is left, and the next pass refreshes exactly the columns of the rows
// that changed. `row_keys` holds the LP support of every row of the finished
// run; a row never changes after its creation.
[[nodiscard]] RefreshCount count_refreshes(const CommitTrace& trace,
                                           const std::vector<std::vector<LargePrimeKey>>& row_keys,
                                           size_t source_rows) {
    std::vector<bool> active(row_keys.size(), false);
    for (size_t row = 0; row < source_rows; ++row)
        active[row] = true;
    const auto column_degree = [&](const LargePrimeKey& key) {
        size_t degree = 0;
        for (size_t row = 0; row < active.size(); ++row) {
            if (active[row] &&
                std::binary_search(row_keys[row].begin(), row_keys[row].end(), key)) {
                ++degree;
            }
        }
        return degree;
    };
    const auto peel = [&]() {
        std::vector<size_t> peeled;
        bool removed = true;
        while (removed) {
            removed = false;
            for (size_t row = 0; row < active.size(); ++row) {
                if (!active[row])
                    continue;
                for (const LargePrimeKey& key : row_keys[row]) {
                    if (column_degree(key) == 1) {
                        active[row] = false;
                        peeled.push_back(row);
                        removed = true;
                        break;
                    }
                }
            }
        }
        return peeled;
    };

    RefreshCount count;
    (void)peel();
    for (const CommitTraceEntry& entry : trace) {
        std::set<LargePrimeKey> dirty;
        const auto touch = [&](size_t row) {
            dirty.insert(row_keys[row].begin(), row_keys[row].end());
        };
        for (const CommitTraceSlot& slot : entry.slots) {
            for (const StructuredRowId member : slot.members) {
                const size_t row = static_cast<size_t>(member.value);
                TEST_ASSERT(row < active.size());
                TEST_ASSERT(active[row]);
                active[row] = false;
                touch(row);
            }
        }
        for (const StructuredRowId output : entry.output_rows) {
            const size_t row = static_cast<size_t>(output.value);
            TEST_ASSERT(row < active.size());
            TEST_ASSERT(!active[row]);
            active[row] = true;
            touch(row);
        }
        const std::vector<size_t> peeled = peel();
        std::set<size_t> traced_peeled;
        for (const StructuredRowId row : entry.peeled_rows)
            traced_peeled.insert(static_cast<size_t>(row.value));
        TEST_ASSERT(std::set<size_t>(peeled.begin(), peeled.end()) == traced_peeled);
        for (const size_t row : peeled)
            touch(row);

        count.scans += dirty.size();
        for (const LargePrimeKey& key : dirty) {
            const size_t degree = column_degree(key);
            if (degree >= 2 && degree <= 8)
                ++count.rebuilds;
        }
    }
    return count;
}

// One run per path on the same corpus. The incremental path must publish the
// batches of the reference path pass by pass, leave the same state, and
// report the refreshes that the published batches imply.
void check_both_paths(const std::vector<Relation>& relations,
                      const StructuredReductionBudget& budget, size_t width, uint32_t workers) {
    SequentialStructuredReducer reference(fixture_generation, relations);
    const TracedRun reference_run =
        run_with_trace(reference, budget, parallel_options(width, workers), true);
    check_trace_shape(reference_run.trace, reference_run.run);

    SequentialStructuredReducer incremental(fixture_generation, relations);
    const TracedRun incremental_run =
        run_with_trace(incremental, budget, parallel_options(width, workers), false);

    // The reference schedule enumerates every bucket again and reports no
    // incremental refresh.
    TEST_ASSERT(reference.timing().candidate_scans == 0);
    TEST_ASSERT(reference.timing().candidate_rebuilds == 0);
    TEST_ASSERT(incremental_run.trace == reference_run.trace);
    TEST_ASSERT(same_state(capture_state(incremental, incremental_run.run),
                           capture_state(reference, reference_run.run)));
    TEST_ASSERT(incremental.timing().pass_wall_ns.size() == incremental.stats().planning_passes);

    std::vector<std::vector<LargePrimeKey>> row_keys;
    for (size_t row = 0; row < incremental.total_row_count(); ++row) {
        const auto keys = incremental.lp_keys(StructuredRowId{static_cast<uint64_t>(row)});
        row_keys.emplace_back(keys.begin(), keys.end());
    }
    const RefreshCount count = count_refreshes(reference_run.trace, row_keys, relations.size());
    TEST_ASSERT(incremental.timing().candidate_scans == count.scans);
    TEST_ASSERT(incremental.timing().candidate_rebuilds == count.rebuilds);
}

[[nodiscard]] CommitTraceSlot two_way_slot(uint64_t witness, std::initializer_list<uint64_t> rows) {
    CommitTraceSlot slot;
    slot.pivot = rational_key(witness);
    for (const uint64_t row : rows)
        slot.members.push_back(StructuredRowId{row});
    return slot;
}

[[nodiscard]] CommitTraceSlot tree_slot(uint64_t pivot, std::initializer_list<uint64_t> rows) {
    CommitTraceSlot slot = two_way_slot(pivot, rows);
    slot.tree_basis = true;
    return slot;
}

[[nodiscard]] CommitTraceEntry traced_entry(size_t pass,
                                            std::initializer_list<CommitTraceSlot> slots,
                                            std::initializer_list<uint64_t> output_rows,
                                            std::initializer_list<uint64_t> peeled_rows) {
    CommitTraceEntry entry;
    entry.pass = pass;
    for (const CommitTraceSlot& slot : slots)
        entry.slots.push_back(slot);
    for (const uint64_t row : output_rows)
        entry.output_rows.push_back(StructuredRowId{row});
    for (const uint64_t row : peeled_rows)
        entry.peeled_rows.push_back(StructuredRowId{row});
    return entry;
}

// The batches of the chain corpus at width four, traced by hand. Candidates
// order by (output LP keys, output source atoms, pivot), two-way merges
// before tree-basis merges, and a wave takes the first four whose rows are
// free.
//
//   pass 1  s1 s2 p a  -> rows 17..20 ; q has degree one, so the peel takes 10
//   pass 2  b, h       -> rows 21..23
//   pass 3  x, k2      -> rows 24..26
//   pass 4  k1         -> rows 27, 28
//   pass 5  no candidate: NoCandidates
//
// The pass that follows a publication refreshes the columns of every row that
// the batch consumed, the rows it appended, and the rows that the peel after
// it removed, and rebuilds a plan for each column whose active degree is
// still in [2,8]:
//
//   after pass 1  rows 0..5, 8..10, 20         a p q s1 s2 x y    7 columns, x y:          2
//   after pass 2  rows 6, 7, 11..13, 21..23    b h k1 k2 k3 x y   7 columns, x y k1 k2 k3:  5
//   after pass 3  rows 14, 15, 20..22, 24..26  k1 k2 k3 x y       5 columns, k1 k3:         2
//   after pass 4  rows 16, 23, 26..28          k1 k3              2 columns, none:          0
//
// so the run reports 21 scanned columns and 9 rebuilt plans.
void test_chain_corpus_matches_full_rebuild() {
    const std::vector<Relation> relations = chain_fixture();
    for (const size_t width : std::array<size_t, 4>{1, 2, 3, 4})
        check_both_paths(relations, generous_budget(), width, 4);

    // Width one keeps the oracle of the sequential reference driver.
    SequentialStructuredReducer sequential(fixture_generation, relations);
    const auto sequential_run = sequential.reduce_budgeted(generous_budget());
    SequentialStructuredReducer width_one(fixture_generation, relations);
    const auto width_one_run =
        width_one.reduce_budgeted_parallel(generous_budget(), parallel_options(1, 2));
    TEST_ASSERT(same_state(capture_state(width_one, width_one_run),
                           capture_state(sequential, sequential_run)));

    // Width four: every batch, every statistic, and both candidate counters.
    SequentialStructuredReducer reducer(fixture_generation, relations);
    const TracedRun traced =
        run_with_trace(reducer, generous_budget(), parallel_options(4, 4), false);

    const CommitTraceSlot s1 = two_way_slot(101, {0, 1});
    const CommitTraceSlot s2 = two_way_slot(103, {2, 3});
    const CommitTraceSlot p = two_way_slot(107, {8, 9});
    const CommitTraceSlot a = two_way_slot(113, {4, 5});
    const CommitTraceSlot b = two_way_slot(127, {6, 7});
    const CommitTraceSlot h = tree_slot(139, {11, 12, 13});
    const CommitTraceSlot x = two_way_slot(131, {20, 21});
    const CommitTraceSlot k2 = tree_slot(151, {14, 15, 22});
    const CommitTraceSlot k1 = tree_slot(149, {16, 23, 26});
    const CommitTrace expected_trace{
        traced_entry(1, {s1, s2, p, a}, {17, 18, 19, 20}, {10}),
        traced_entry(2, {b, h}, {21, 22, 23}, {}),
        traced_entry(3, {x, k2}, {24, 25, 26}, {}),
        traced_entry(4, {k1}, {27, 28}, {}),
    };
    TEST_ASSERT(traced.trace == expected_trace);

    StructuredReductionRunResult expected_run;
    expected_run.singleton_rows_removed = 1;
    expected_run.commits = 9;
    expected_run.emitted_rows = 12;
    expected_run.stop_reason = StructuredReductionStopReason::NoCandidates;
    TEST_ASSERT(traced.run == expected_run);
    TEST_ASSERT(reducer.incidence_epoch() == 6);
    TEST_ASSERT(reducer.total_row_count() == 29);
    constexpr std::array<uint64_t, 7> expected_active_rows{17, 18, 19, 24, 25, 27, 28};
    std::vector<StructuredRowId> expected_active;
    for (const uint64_t row : expected_active_rows)
        expected_active.push_back(StructuredRowId{row});
    TEST_ASSERT(reducer.active_row_ids() == expected_active);
    const StructuredReductionStats& stats = reducer.stats();
    TEST_ASSERT(stats.input_rows == 17);
    TEST_ASSERT(stats.singleton_rows_removed == 1);
    TEST_ASSERT(stats.two_way_merges == 6);
    TEST_ASSERT(stats.tree_basis_batches == 3);
    TEST_ASSERT(stats.tree_basis_rows_consumed == 9);
    TEST_ASSERT(stats.tree_basis_rows_emitted == 6);
    TEST_ASSERT(stats.persistence_limited_plans == 0);
    TEST_ASSERT(stats.persistence_cache_hits == 0);
    TEST_ASSERT(stats.budgeted_runs == 1);
    TEST_ASSERT(stats.planning_passes == 5);
    TEST_ASSERT(stats.candidate_plans_considered == 9);
    TEST_ASSERT(stats.budget_limited_plans == 0);
    TEST_ASSERT(stats.candidate_limit_stops == 0);
    TEST_ASSERT(stats.commit_limit_stops == 0);
    TEST_ASSERT(stats.budget_limit_stops == 0);
    TEST_ASSERT(stats.budget_rejections == gnfs::relation::StructuredReductionRejectionStats{});
    TEST_ASSERT(stats.accepted_lp_fill_growth == 0);
    TEST_ASSERT(stats.output_rows == 7);
    TEST_ASSERT(stats.stop_reason == StructuredReductionStopReason::NoCandidates);

    const auto& timing = reducer.timing();
    TEST_ASSERT(timing.pass_wall_ns.size() == 5);
    TEST_ASSERT(timing.candidate_scans == 21);
    TEST_ASSERT(timing.candidate_rebuilds == 9);
    const std::string record =
        structured_reduction_timing_record(timing, stats.planning_passes, traced.run.commits);
    TEST_ASSERT(record.ends_with(" candidate_scans=21 candidate_rebuilds=9"));
}

enum class RandomBudgetProfile : uint8_t {
    Normal,
    Commit,
    Candidate,
    Emitted,
    Fill,
    Materialization,
    Persistence,
};

constexpr std::array<RandomBudgetProfile, 7> random_budget_profiles{
    RandomBudgetProfile::Normal,      RandomBudgetProfile::Commit,
    RandomBudgetProfile::Candidate,   RandomBudgetProfile::Emitted,
    RandomBudgetProfile::Fill,        RandomBudgetProfile::Materialization,
    RandomBudgetProfile::Persistence,
};
constexpr std::array<uint64_t, 3> random_property_seeds{
    0x0000'0000'00c0'ffeeULL,
    0x0000'0000'4d33'6332ULL,
    0x9e37'79b9'7f4a'7c15ULL,
};

template <typename T> void deterministic_shuffle(std::vector<T>& values, std::mt19937_64& rng) {
    for (size_t upper = values.size(); upper > 1; --upper) {
        const size_t selected = static_cast<size_t>(rng() % upper);
        std::swap(values[upper - 1], values[selected]);
    }
}

[[nodiscard]] Relation make_relation_from_support(int64_t a, std::span<const LargePrimeKey> lp_keys,
                                                  std::span<const size_t> support) {
    Relation relation(a, 1);
    for (const size_t index : support)
        relation.rational_large_prime.emplace_back(lp_keys[index].prime, uint8_t{1});
    return relation;
}

[[nodiscard]] Relation persistence_heavy_relation(int64_t a, const LargePrimeKey& pivot) {
    Relation relation(a, 1);
    for (size_t i = 0; i < 9; ++i)
        relation.rational_large_prime.emplace_back(pivot.prime, 0, uint8_t{255});
    return relation;
}

// The randomized overlapping corpus of test_structured_parallel_driver.cpp: a
// weight-three fan over a cycle through three bridges, with four random extra
// keys, so waves meet conflicts, duplicates, and later candidates that earlier
// publications created.
[[nodiscard]] std::vector<Relation> randomized_overlapping_fixture(uint64_t seed,
                                                                   RandomBudgetProfile profile) {
    std::mt19937_64 rng(seed);
    std::vector<LargePrimeKey> keys{
        rational_key(101), rational_key(103), rational_key(107), rational_key(109),
        rational_key(113), rational_key(127), rational_key(131), rational_key(137),
    };
    deterministic_shuffle(keys, rng);

    // Every key has degree at least two, so construction does not erase the
    // randomized graph through singleton peeling before the scheduler sees it.
    std::vector<std::vector<size_t>> supports{
        {0, 1}, {0, 2}, {0, 3}, {1, 2, 3}, {1, 2, 3}, {4, 5},
        {5, 6}, {6, 7}, {7, 4}, {1, 4},    {2, 5},    {3, 6},
    };
    for (size_t extra = 0; extra < 4; ++extra) {
        auto& support = supports[static_cast<size_t>(rng() % supports.size())];
        const size_t key = static_cast<size_t>(rng() % keys.size());
        if (std::find(support.begin(), support.end(), key) == support.end())
            support.push_back(key);
    }
    for (auto& support : supports)
        std::sort(support.begin(), support.end());
    deterministic_shuffle(supports, rng);

    std::vector<Relation> relations;
    relations.reserve(supports.size() + (profile == RandomBudgetProfile::Persistence ? 2U : 0U));
    for (size_t index = 0; index < supports.size(); ++index) {
        Relation relation =
            make_relation_from_support(1'000 + static_cast<int64_t>(index), keys, supports[index]);
        if (profile == RandomBudgetProfile::Materialization)
            relation.rational_factors.push_back(0);
        relations.push_back(std::move(relation));
    }

    if (profile == RandomBudgetProfile::Persistence) {
        const auto persistence_pivot = rational_key(83);
        Relation lhs = persistence_heavy_relation(2'000, persistence_pivot);
        lhs.rational_large_prime.emplace_back(keys[1].prime, uint8_t{1});
        Relation rhs = persistence_heavy_relation(2'001, persistence_pivot);
        rhs.rational_large_prime.emplace_back(keys[5].prime, uint8_t{1});
        relations.push_back(std::move(lhs));
        relations.push_back(std::move(rhs));
    }
    return relations;
}

[[nodiscard]] StructuredReductionBudget random_budget(RandomBudgetProfile profile) {
    auto budget = generous_budget();
    switch (profile) {
    case RandomBudgetProfile::Normal:
    case RandomBudgetProfile::Persistence:
        break;
    case RandomBudgetProfile::Commit:
        budget.max_commits = 1;
        break;
    case RandomBudgetProfile::Candidate:
        budget.max_candidate_examinations_per_pass = 1;
        budget.max_source_atoms_per_output = 1;
        break;
    case RandomBudgetProfile::Emitted:
        budget.max_emitted_rows = 1;
        break;
    case RandomBudgetProfile::Fill:
        budget.max_total_lp_fill_growth = 0;
        break;
    case RandomBudgetProfile::Materialization:
        budget.max_factor_entries_per_side = 0;
        break;
    }
    return budget;
}

// Every budget profile, at a width that takes one candidate per wave and at a
// width that meets conflicts. The Commit, Candidate, Emitted, Fill,
// Materialization, and Persistence profiles end waves without a publication,
// so processed candidates leave the pass and later waves select again.
void test_randomized_budget_profiles_match_full_rebuild() {
    for (const RandomBudgetProfile profile : random_budget_profiles) {
        for (const uint64_t seed : random_property_seeds) {
            const std::vector<Relation> relations = randomized_overlapping_fixture(seed, profile);
            for (const size_t width : std::array<size_t, 2>{1, 3})
                check_both_paths(relations, random_budget(profile), width, 4);
        }
    }
}

} // namespace

int main() {
    int failures = 0;
    failures += !run_case(test_chain_corpus_matches_full_rebuild);
    failures += !run_case(test_randomized_budget_profiles_match_full_rebuild);

    std::cout << "Structured candidate index: " << (2 - failures) << " of 2 cases passed\n";
    return failures == 0 ? 0 : 1;
}

// Unit tests for the stage accounting of gnfs::linalg::SGE::preprocess().
//
// SGEResult carries the time of the weight-1 cascade and of the weight-2
// merge stage, the time spent elsewhere in the call, the weight that the
// merges brought into their surviving rows, and the batch-pivot size that
// drove the pass loop. Pipeline::matrix_phase() prints them as one
// `SGE timings` log line, which is read on matrices of about 200,000 rows
// where nobody can check the numbers by hand. So the counters are pinned
// here on matrices small enough to walk through: every expected value below
// is the result of that walk, and the comment above it shows the walk.
//
// The times are wall-clock readings, so a test can only check that they are
// non-negative and finite, and that a stage which did not run reports zero.

#include "support/test_assert.hpp"
#include <gnfs/linalg/sge.hpp>
#include <gnfs/linalg/sge_batch_pivots.hpp>
#include <gnfs/linalg/sparse_matrix.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>

using gnfs::linalg::kSGEBatchPivotsMax;
using gnfs::linalg::SGE;
using gnfs::linalg::SGEConfig;
using gnfs::linalg::SGEResult;
using gnfs::linalg::SparseMatrix;
using gnfs::test::run_case;

namespace {

// The sequential driver, pinned by an explicit batch size so that the
// expected values do not depend on GNFS_SGE_BATCH_PIVOTS in the environment.
SGEConfig sequential_config() {
    SGEConfig config;
    config.batch_pivots = 1;
    return config;
}

// The three times are readings of the steady clock in nanoseconds. A reading
// is never negative, and the two stages are intervals inside the call, so
// the remainder that lands in other_ns is never negative either.
void check_times(const SGEResult& result) {
    for (const std::int64_t nanoseconds :
         {result.weight1_cascade_ns, result.weight2_merge_ns, result.other_ns}) {
        TEST_ASSERT(nanoseconds >= 0);
        TEST_ASSERT(std::isfinite(static_cast<double>(nanoseconds)));
    }
}

// A matrix for both stages:
//   row 0: {0}          column 0: row 0
//   row 1: {1, 2}       column 1: rows 1, 2
//   row 2: {1, 2, 3}    column 2: rows 1, 2, 3
//   row 3: {3, 4}       column 3: rows 2, 3, 4
//   row 4: {3, 4}       column 4: rows 3, 4
SparseMatrix mixed_5x5() {
    SparseMatrix matrix(5, 5);
    matrix.set(0, 0);
    matrix.set(1, 1);
    matrix.set(1, 2);
    matrix.set(2, 1);
    matrix.set(2, 2);
    matrix.set(2, 3);
    matrix.set(3, 3);
    matrix.set(3, 4);
    matrix.set(4, 3);
    matrix.set(4, 4);
    return matrix;
}

// 1) The weight-1 cascade on its own:
//   row 0: {0}        column 0: rows 0, 1
//   row 1: {0, 1}     column 1: rows 1, 2
//   row 2: {1, 2}     column 2: row 2
void test_weight1_cascade() {
    std::cout << "Testing SGE timings: weight-1 cascade..." << std::endl;
    SparseMatrix matrix(3, 3);
    matrix.set(0, 0);
    matrix.set(1, 0);
    matrix.set(1, 1);
    matrix.set(2, 1);
    matrix.set(2, 2);

    SGEConfig config = sequential_config();
    config.eliminate_weight2 = false;
    const SGEResult result = SGE::preprocess(matrix, config);

    // Pass 1: the scan finds column 2. The worklist then removes row 2, which
    // leaves column 1 to row 1 alone, then row 1, which leaves column 0 to
    // row 0 alone, then row 0. Pass 2 finds nothing and ends the loop.
    TEST_ASSERT(result.passes == 2);
    TEST_ASSERT(result.weight1_eliminated == 3);
    TEST_ASSERT(result.weight2_merged == 0);
    TEST_ASSERT(result.weight2_skipped_cap == 0);
    TEST_ASSERT(result.weight2_merged_weight == 0);
    TEST_ASSERT(result.effective_batch_pivots == 1);
    TEST_ASSERT(result.reduced_matrix.num_rows() == 0);
    TEST_ASSERT(result.reduced_matrix.num_cols() == 0);
    // The merge stage never ran, so its clock was never read.
    TEST_ASSERT(result.weight2_merge_ns == 0);
    check_times(result);
    std::cout << "  PASS" << std::endl;
}

// 2) The weight-2 merges on their own:
//   row 0: {0, 1, 2, 3}   column 4: rows 1, 2
//   row 1: {0, 2, 4}      column 5: rows 3, 4
//   row 2: {1, 3, 4}      the other four columns have weight 3
//   row 3: {0, 1, 5}
//   row 4: {2, 3, 5}
void test_weight2_merges() {
    std::cout << "Testing SGE timings: weight-2 merges..." << std::endl;
    SparseMatrix matrix(5, 6);
    matrix.set(0, 0);
    matrix.set(0, 1);
    matrix.set(0, 2);
    matrix.set(0, 3);
    matrix.set(1, 0);
    matrix.set(1, 2);
    matrix.set(1, 4);
    matrix.set(2, 1);
    matrix.set(2, 3);
    matrix.set(2, 4);
    matrix.set(3, 0);
    matrix.set(3, 1);
    matrix.set(3, 5);
    matrix.set(4, 2);
    matrix.set(4, 3);
    matrix.set(4, 5);

    SGEConfig config = sequential_config();
    config.eliminate_weight1 = false;
    config.row_composition_cap = 0;
    const SGEResult result = SGE::preprocess(matrix, config);

    // Pass 1 merges row 2 into row 1 over column 4, and row 4 into row 3
    // over column 5. Both merged-away rows have weight 3 at that moment, and
    // the rows of equal weight keep their order. No column becomes a column
    // of weight 1 or 2, so pass 2 removes nothing and ends the loop.
    TEST_ASSERT(result.passes == 2);
    TEST_ASSERT(result.weight1_eliminated == 0);
    TEST_ASSERT(result.weight2_merged == 2);
    TEST_ASSERT(result.weight2_skipped_cap == 0);
    TEST_ASSERT(result.weight2_merged_weight == 3 + 3);
    TEST_ASSERT(result.effective_batch_pivots == 1);
    TEST_ASSERT(result.reduced_matrix.num_rows() == 3);
    TEST_ASSERT(result.reduced_matrix.num_cols() == 4);
    // The cascade never ran, so its clock was never read.
    TEST_ASSERT(result.weight1_cascade_ns == 0);
    check_times(result);
    std::cout << "  PASS" << std::endl;
}

// 3) Both stages, over passes that alternate between them, on mixed_5x5().
void test_mixed_stages() {
    std::cout << "Testing SGE timings: both stages over several passes..." << std::endl;
    const SparseMatrix matrix = mixed_5x5();
    const SGEResult result = SGE::preprocess(matrix, sequential_config());

    // Pass 1: the cascade removes row 0 over column 0. The merge stage takes
    // column 1, where row 2 is the heavier row, so row 1 (weight 2) is merged
    // into row 2; column 2 lay in both rows and loses both. It then takes
    // column 4 and merges row 4 (weight 2) into row 3; column 3 lay in both
    // rows too and is left with row 2 alone.
    // Pass 2: the cascade removes row 2 over column 3.
    // Pass 3: nothing is left, so the loop ends.
    TEST_ASSERT(result.passes == 3);
    TEST_ASSERT(result.weight1_eliminated == 2);
    TEST_ASSERT(result.weight2_merged == 2);
    TEST_ASSERT(result.weight2_skipped_cap == 0);
    TEST_ASSERT(result.weight2_merged_weight == 2 + 2);
    TEST_ASSERT(result.effective_batch_pivots == 1);
    // Row 3 survives with no entry left.
    TEST_ASSERT(result.reduced_matrix.num_rows() == 1);
    TEST_ASSERT(result.reduced_matrix.num_cols() == 0);
    check_times(result);
    std::cout << "  PASS" << std::endl;
}

// 4) Skips of the composition cap on mixed_5x5(). A cap of one rejects every
// merge, because two rows of one entry each make two entries. preprocess()
// prints its warning about the cap to stderr here, as for any capped run.
void test_cap_skips() {
    std::cout << "Testing SGE timings: skips of the composition cap..." << std::endl;
    const SparseMatrix matrix = mixed_5x5();
    SGEConfig config = sequential_config();
    config.row_composition_cap = 1;
    const SGEResult result = SGE::preprocess(matrix, config);

    // Pass 1: the cascade removes row 0, then columns 1, 2, and 4 each skip
    // once. Pass 2: the cascade finds nothing, and the same three columns
    // skip once more. Nothing was removed in pass 2, so the loop ends there.
    // A skip is counted per attempt, so a column that stays at weight 2 is
    // counted once per pass.
    TEST_ASSERT(result.passes == 2);
    TEST_ASSERT(result.weight1_eliminated == 1);
    TEST_ASSERT(result.weight2_merged == 0);
    TEST_ASSERT(result.weight2_skipped_cap == 3 + 3);
    TEST_ASSERT(result.weight2_merged_weight == 0);
    TEST_ASSERT(result.reduced_matrix.num_rows() == 4);
    TEST_ASSERT(result.reduced_matrix.num_cols() == 4);
    check_times(result);
    std::cout << "  PASS" << std::endl;
}

// 5) The batch size that drove the loop. A positive SGEConfig.batch_pivots
// is used as given and cut to kSGEBatchPivotsMax. Zero delegates to
// GNFS_SGE_BATCH_PIVOTS, which this test leaves alone and only bounds.
void test_effective_batch_pivots() {
    std::cout << "Testing SGE timings: the effective batch size..." << std::endl;
    const SparseMatrix matrix = mixed_5x5();
    for (const int batch : {1, 2, 8, kSGEBatchPivotsMax, 999}) {
        SGEConfig config;
        config.batch_pivots = batch;
        const SGEResult result = SGE::preprocess(matrix, config);
        TEST_ASSERT(result.effective_batch_pivots == std::min(batch, kSGEBatchPivotsMax));
        // The sequential and the batched driver leave the same shape.
        TEST_ASSERT(result.reduced_matrix.num_rows() == 1);
        TEST_ASSERT(result.reduced_matrix.num_cols() == 0);
        check_times(result);
    }

    SGEConfig delegated;
    const SGEResult result = SGE::preprocess(matrix, delegated);
    TEST_ASSERT(result.effective_batch_pivots >= 1);
    TEST_ASSERT(result.effective_batch_pivots <= kSGEBatchPivotsMax);
    check_times(result);
    std::cout << "  PASS" << std::endl;
}

// 6) Inputs that return before the pass loop: no stage runs, no clock is
// read, and the batch size is not resolved.
void test_degenerate_inputs() {
    std::cout << "Testing SGE timings: inputs without rows or columns..." << std::endl;
    const auto check_degenerate = [](size_t rows, size_t cols) {
        const SGEResult result = SGE::preprocess(SparseMatrix(rows, cols));
        TEST_ASSERT(result.passes == 0);
        TEST_ASSERT(result.weight1_cascade_ns == 0);
        TEST_ASSERT(result.weight2_merge_ns == 0);
        TEST_ASSERT(result.other_ns == 0);
        TEST_ASSERT(result.weight2_merged_weight == 0);
        TEST_ASSERT(result.effective_batch_pivots == 0);
    };
    check_degenerate(0, 0);
    check_degenerate(3, 0);
    check_degenerate(0, 3);
    std::cout << "  PASS" << std::endl;
}

} // namespace

int main() {
    int failed = 0;

    std::cout << "=== linalg/SGE stage accounting tests ===" << std::endl;

    failed += !run_case(test_weight1_cascade);
    failed += !run_case(test_weight2_merges);
    failed += !run_case(test_mixed_stages);
    failed += !run_case(test_cap_skips);
    failed += !run_case(test_effective_batch_pivots);
    failed += !run_case(test_degenerate_inputs);

    if (failed != 0) {
        std::cout << failed << " test case(s) failed" << std::endl;
        return 1;
    }

    std::cout << "\n=== All linalg/SGE stage accounting tests PASSED ===" << std::endl;
    return 0;
}

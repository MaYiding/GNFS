// test_linalg_solver_choice.cpp - GNFS_LINALG_SOLVER parser and dispatch
//
// Pipeline::matrix_phase reads GNFS_LINALG_SOLVER through
// parse_linalg_solver_env() and asks first_solver() which solver entry point
// to call first on the SGE-reduced matrix. This binary pins:
//   * the parse of the three accepted spellings and of the values that fall
//     back to auto, which is the rule of GNFS_BW_ALGORITHM,
//   * the dispatch table of first_solver() for the three parsed values,
//   * the exact text of the Info log that precedes the first solver,
//   * that both solvers return valid left kernel vectors of one small sparse
//     matrix, each vector checked with v^T * M = 0.
//
// The matrix case runs the dense elimination (BlockLanczos::find_dependencies),
// the in-memory entry point that the phase calls for Block Wiedemann
// (BlockWiedemann::find_dependencies), and the Wiedemann algorithm itself
// through the seeded view boundary, which reads no environment variable.

#include <gnfs/linalg/block_lanczos.hpp>
#include <gnfs/linalg/block_wiedemann.hpp>
#include <gnfs/linalg/solver_choice.hpp>
#include <gnfs/linalg/sparse_matrix.hpp>

#include "support/scoped_environment_stderr.hpp"
#include "support/test_assert.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

using gnfs::linalg::BlockLanczos;
using gnfs::linalg::BlockWiedemann;
using gnfs::linalg::CSRMatrix;
using gnfs::linalg::first_solver;
using gnfs::linalg::linalg_solver_name;
using gnfs::linalg::LinalgSolver;
using gnfs::linalg::parse_linalg_solver;
using gnfs::linalg::parse_linalg_solver_env;
using gnfs::linalg::solver_choice_message;
using gnfs::linalg::SparseMatrix;
using gnfs::test::run_case;
using gnfs::tests::support::ScopedEnvironmentVariable;

namespace {

// True when `value` parses to `expected`. A mismatch is printed first, so a
// failing assertion names the value.
bool parses_as(const char* value, LinalgSolver expected) {
    const LinalgSolver parsed = parse_linalg_solver(value);
    if (parsed == expected) {
        return true;
    }
    std::cout << "  \"" << (value == nullptr ? "<unset>" : value) << "\" parsed as "
              << linalg_solver_name(parsed) << ", expected " << linalg_solver_name(expected)
              << std::endl;
    return false;
}

// `agreed` stays true only while every value parses as expected.
void expect_parse(bool& agreed, const char* value, LinalgSolver expected) {
    agreed = parses_as(value, expected) && agreed;
}

void test_parse_accepts_three_spellings() {
    bool agreed = true;
    // An unset variable is auto.
    expect_parse(agreed, nullptr, LinalgSolver::Auto);
    // auto
    expect_parse(agreed, "auto", LinalgSolver::Auto);
    expect_parse(agreed, "AUTO", LinalgSolver::Auto);
    expect_parse(agreed, "Auto", LinalgSolver::Auto);
    expect_parse(agreed, "aUtO", LinalgSolver::Auto);
    // gauss
    expect_parse(agreed, "gauss", LinalgSolver::Gaussian);
    expect_parse(agreed, "GAUSS", LinalgSolver::Gaussian);
    expect_parse(agreed, "Gauss", LinalgSolver::Gaussian);
    expect_parse(agreed, "gAuSs", LinalgSolver::Gaussian);
    // wiedemann
    expect_parse(agreed, "wiedemann", LinalgSolver::Wiedemann);
    expect_parse(agreed, "WIEDEMANN", LinalgSolver::Wiedemann);
    expect_parse(agreed, "Wiedemann", LinalgSolver::Wiedemann);
    expect_parse(agreed, "wIeDeMaNn", LinalgSolver::Wiedemann);
    TEST_ASSERT(agreed);
    std::cout << "  auto, gauss, and wiedemann parse, whatever the case: PASSED" << std::endl;
}

void test_parse_falls_back_to_auto() {
    // Like GNFS_BW_ALGORITHM, the whole value has to match. Nothing else is a
    // value: not the empty string, not another spelling of the same solver,
    // not surrounding whitespace, and not a misspelling.
    bool agreed = true;
    // the empty value
    expect_parse(agreed, "", LinalgSolver::Auto);
    // surrounding whitespace
    expect_parse(agreed, " gaussian", LinalgSolver::Auto);
    expect_parse(agreed, "gauss ", LinalgSolver::Auto);
    expect_parse(agreed, " gauss ", LinalgSolver::Auto);
    expect_parse(agreed, "wiedemann\n", LinalgSolver::Auto);
    // another spelling of the same solver
    expect_parse(agreed, "gaussian", LinalgSolver::Auto);
    expect_parse(agreed, "GAUSSIAN", LinalgSolver::Auto);
    // a misspelling
    expect_parse(agreed, "wiedeman", LinalgSolver::Auto);
    // values of other switches
    expect_parse(agreed, "block", LinalgSolver::Auto);
    expect_parse(agreed, "scalar", LinalgSolver::Auto);
    expect_parse(agreed, "lanczos", LinalgSolver::Auto);
    expect_parse(agreed, "1", LinalgSolver::Auto);
    expect_parse(agreed, "0", LinalgSolver::Auto);
    expect_parse(agreed, "on", LinalgSolver::Auto);
    expect_parse(agreed, "off", LinalgSolver::Auto);
    expect_parse(agreed, "true", LinalgSolver::Auto);
    expect_parse(agreed, "yes", LinalgSolver::Auto);
    expect_parse(agreed, "auto=1", LinalgSolver::Auto);
    TEST_ASSERT(agreed);
    std::cout << "  every other value is auto: PASSED" << std::endl;
}

void test_env_reader_follows_the_variable() {
    ScopedEnvironmentVariable unset("GNFS_LINALG_SOLVER", nullptr);
    TEST_ASSERT(parse_linalg_solver_env() == LinalgSolver::Auto);
    {
        ScopedEnvironmentVariable forced("GNFS_LINALG_SOLVER", "Wiedemann");
        TEST_ASSERT(parse_linalg_solver_env() == LinalgSolver::Wiedemann);
    }
    {
        ScopedEnvironmentVariable forced("GNFS_LINALG_SOLVER", "gauss");
        TEST_ASSERT(parse_linalg_solver_env() == LinalgSolver::Gaussian);
    }
    {
        ScopedEnvironmentVariable forced("GNFS_LINALG_SOLVER", "bogus");
        TEST_ASSERT(parse_linalg_solver_env() == LinalgSolver::Auto);
    }
    // The variable is read on every call, so no copy outlives a change.
    TEST_ASSERT(parse_linalg_solver_env() == LinalgSolver::Auto);
    std::cout << "  parse_linalg_solver_env() follows GNFS_LINALG_SOLVER: PASSED" << std::endl;
}

// `agreed` stays true only while the three parsed values dispatch for this
// shape as the table below describes.
void expect_dispatch(bool& agreed, size_t rows, size_t cols) {
    // wiedemann and auto put Block Wiedemann first, whatever the shape: on the
    // ladder rungs it took a fifth to a ninth of the dense elimination time
    // (Nightly 46317022242), and its entry point hands a small matrix to the
    // dense elimination itself.
    agreed = first_solver(LinalgSolver::Wiedemann, rows, cols) == LinalgSolver::Wiedemann && agreed;
    agreed = first_solver(LinalgSolver::Auto, rows, cols) == LinalgSolver::Wiedemann && agreed;
    // gauss keeps the dispatch the phase had before the variable existed:
    // BlockLanczos::find_dependencies() for a matrix with excess, Block
    // Wiedemann otherwise. Which solver that entry point then runs is its own
    // decision; this table is about the entry point only.
    const LinalgSolver dispatch = rows > cols ? LinalgSolver::Gaussian : LinalgSolver::Wiedemann;
    agreed = first_solver(LinalgSolver::Gaussian, rows, cols) == dispatch && agreed;
}

void test_first_solver_table() {
    bool agreed = true;
    // Degenerate shapes.
    expect_dispatch(agreed, 0, 0);
    expect_dispatch(agreed, 1, 1);
    // A difference of one row or column, either way.
    expect_dispatch(agreed, 2, 1);
    expect_dispatch(agreed, 1, 2);
    expect_dispatch(agreed, 4999, 5000);
    expect_dispatch(agreed, 5000, 4999);
    expect_dispatch(agreed, 5000, 5000);
    expect_dispatch(agreed, 100000, 100001);
    // The three ladder sizes and a larger one.
    expect_dispatch(agreed, 9821, 8839);
    expect_dispatch(agreed, 16044, 14455);
    expect_dispatch(agreed, 19242, 17381);
    expect_dispatch(agreed, 99103, 75096);
    TEST_ASSERT(agreed);
    std::cout << "  first_solver() dispatch table: PASSED" << std::endl;
}

void test_choice_message_text() {
    TEST_ASSERT(solver_choice_message(LinalgSolver::Auto, LinalgSolver::Gaussian) ==
                "Linear algebra solver: gaussian (GNFS_LINALG_SOLVER=auto)");
    TEST_ASSERT(solver_choice_message(LinalgSolver::Auto, LinalgSolver::Wiedemann) ==
                "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=auto)");
    TEST_ASSERT(solver_choice_message(LinalgSolver::Gaussian, LinalgSolver::Gaussian) ==
                "Linear algebra solver: gaussian (GNFS_LINALG_SOLVER=gauss)");
    TEST_ASSERT(solver_choice_message(LinalgSolver::Gaussian, LinalgSolver::Wiedemann) ==
                "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=gauss)");
    TEST_ASSERT(solver_choice_message(LinalgSolver::Wiedemann, LinalgSolver::Wiedemann) ==
                "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=wiedemann)");
    // The message of the phase, composed the way Pipeline::matrix_phase
    // composes it.
    const auto compose = [](LinalgSolver choice, size_t rows, size_t cols) {
        return solver_choice_message(choice, first_solver(choice, rows, cols));
    };
    TEST_ASSERT(compose(LinalgSolver::Wiedemann, 9821, 8839) ==
                "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=wiedemann)");
    TEST_ASSERT(compose(LinalgSolver::Auto, 9821, 8839) ==
                "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=auto)");
    TEST_ASSERT(compose(LinalgSolver::Gaussian, 9821, 8839) ==
                "Linear algebra solver: gaussian (GNFS_LINALG_SOLVER=gauss)");
    TEST_ASSERT(compose(LinalgSolver::Gaussian, 9000, 40000) ==
                "Linear algebra solver: wiedemann (GNFS_LINALG_SOLVER=gauss)");
    std::cout << "  solver choice log text: PASSED" << std::endl;
}

// 210 x 150 matrix whose left kernel has dimension 60. Rows 0..149 are in
// echelon form: the leading entry of row i is in column i and its other
// entries lie to the right of it, so the rows are independent and the rank of
// the matrix is 150. Row 150 + j is row j XOR row j + 37, so
// e_(150 + j) + e_j + e_(j + 37) lies in the left kernel. These 60 vectors are
// independent because each is the only one with a nonzero coordinate 150 + j.
SparseMatrix build_matrix_with_known_kernel() {
    constexpr size_t kBaseRows = 150;
    constexpr size_t kCols = 150;
    constexpr size_t kExtraRows = 60;
    constexpr size_t kStride = 37;
    SparseMatrix matrix(kBaseRows + kExtraRows, kCols);
    const size_t offsets[] = {0, 7, 21, 49};
    for (size_t row = 0; row < kBaseRows; ++row) {
        for (const size_t offset : offsets) {
            if (row + offset < kCols) {
                matrix.row(row).set(static_cast<uint32_t>(row + offset));
            }
        }
    }
    for (size_t extra = 0; extra < kExtraRows; ++extra) {
        matrix.row(kBaseRows + extra).xor_with(matrix.row(extra));
        matrix.row(kBaseRows + extra).xor_with(matrix.row(extra + kStride));
    }
    return matrix;
}

// v^T * M = 0 over GF(2) for a nonzero v of the right length: every column of
// M gathers an even number of entries from the rows that v selects.
bool is_left_kernel_vector(const SparseMatrix& matrix, const std::vector<bool>& v) {
    if (v.size() != matrix.num_rows()) {
        return false;
    }
    std::vector<uint8_t> parity(matrix.num_cols(), uint8_t{0});
    bool nonzero = false;
    for (size_t row = 0; row < matrix.num_rows(); ++row) {
        if (!v[row]) {
            continue;
        }
        nonzero = true;
        for (const uint32_t column : matrix.row(row).indices()) {
            parity[column] ^= uint8_t{1};
        }
    }
    return nonzero && std::find(parity.begin(), parity.end(), uint8_t{1}) == parity.end();
}

// Gaussian elimination over the dependencies as rows. Returns false when a
// vector is zero or lies in the span of the vectors before it.
bool are_independent(const std::vector<std::vector<bool>>& dependencies, size_t width) {
    std::vector<bool> has_pivot(width, false);
    std::vector<std::vector<bool>> pivots(width, std::vector<bool>(width, false));
    for (const auto& dependency : dependencies) {
        if (dependency.size() != width) {
            return false;
        }
        std::vector<bool> reduced = dependency;
        bool inserted = false;
        for (size_t bit = 0; bit < width && !inserted; ++bit) {
            if (!reduced[bit]) {
                continue;
            }
            if (!has_pivot[bit]) {
                has_pivot[bit] = true;
                pivots[bit] = reduced;
                inserted = true;
            } else {
                for (size_t column = bit; column < width; ++column) {
                    reduced[column] = reduced[column] != pivots[bit][column];
                }
            }
        }
        if (!inserted) {
            return false;
        }
    }
    return true;
}

bool all_are_kernel_vectors(const SparseMatrix& matrix,
                            const std::vector<std::vector<bool>>& dependencies) {
    for (const auto& dependency : dependencies) {
        if (!is_left_kernel_vector(matrix, dependency)) {
            return false;
        }
    }
    return true;
}

constexpr size_t kDependencyBudget = 16;

void test_dense_elimination_dependencies() {
    SparseMatrix matrix = build_matrix_with_known_kernel();
    const auto dependencies = BlockLanczos{}.find_dependencies(matrix, kDependencyBudget);
    // The kernel has dimension 60 and the solver is exact, so it fills the
    // budget with independent vectors.
    TEST_ASSERT(dependencies.size() == kDependencyBudget);
    TEST_ASSERT(all_are_kernel_vectors(matrix, dependencies));
    TEST_ASSERT(are_independent(dependencies, matrix.num_rows()));
    std::cout << "  dense elimination: " << dependencies.size()
              << " valid independent dependencies: PASSED" << std::endl;
}

void test_wiedemann_entry_point_dependencies() {
    // This is the call that Pipeline::matrix_phase makes on the in-memory
    // route. A matrix below 5000 x 5000 is handed to the dense elimination
    // inside BlockWiedemann::find_dependencies(); the next case runs the
    // Wiedemann algorithm itself.
    SparseMatrix matrix = build_matrix_with_known_kernel();
    const auto dependencies = BlockWiedemann{}.find_dependencies(matrix, kDependencyBudget);
    TEST_ASSERT(!dependencies.empty());
    TEST_ASSERT(dependencies.size() <= kDependencyBudget);
    TEST_ASSERT(all_are_kernel_vectors(matrix, dependencies));
    std::cout << "  Block Wiedemann in-memory entry point: " << dependencies.size()
              << " valid dependencies: PASSED" << std::endl;
}

void test_wiedemann_algorithm_dependencies() {
    // The seeded view boundary runs the same block solver as the entry point
    // above, never delegates to the dense elimination, and returns an
    // independent subset of the verified candidates.
    SparseMatrix matrix = build_matrix_with_known_kernel();
    BlockWiedemann::SeededPolicy policy;
    policy.pool_threads = 1;
    const CSRMatrix view(matrix);
    const auto dependencies =
        BlockWiedemann{}.find_dependencies_view_seeded(view, kDependencyBudget, 42, 3, policy);
    TEST_ASSERT(!dependencies.empty());
    TEST_ASSERT(dependencies.size() <= kDependencyBudget);
    TEST_ASSERT(all_are_kernel_vectors(matrix, dependencies));
    TEST_ASSERT(are_independent(dependencies, matrix.num_rows()));
    std::cout << "  Block Wiedemann algorithm: " << dependencies.size()
              << " valid independent dependencies: PASSED" << std::endl;
}

} // namespace

int main() {
    int failed = 0;

    std::cout << "=== GNFS_LINALG_SOLVER Solver Choice Tests ===" << std::endl << std::endl;

    failed += !run_case(test_parse_accepts_three_spellings);
    failed += !run_case(test_parse_falls_back_to_auto);
    failed += !run_case(test_env_reader_follows_the_variable);
    failed += !run_case(test_first_solver_table);
    failed += !run_case(test_choice_message_text);
    failed += !run_case(test_dense_elimination_dependencies);
    failed += !run_case(test_wiedemann_entry_point_dependencies);
    failed += !run_case(test_wiedemann_algorithm_dependencies);

    if (failed != 0) {
        std::cout << failed << " test case(s) failed" << std::endl;
        return 1;
    }

    std::cout << std::endl << "=== All Solver Choice Tests PASSED ===" << std::endl;
    return 0;
}

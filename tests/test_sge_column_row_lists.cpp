// Unit tests for the column-to-row index of gnfs::linalg::SGE::preprocess().
//
// preprocess() keeps, for every column, the rows that hold an entry in it, in
// the order in which they joined the column. The first row of a column of
// weight one is the row that the cascade eliminates, and the first two rows of
// a column of weight two are the two rows of a merge, so the order of the lists
// decides the reduced matrix. Up to 2026-11-30 every list was a
// std::vector<size_t> and a removal scanned the list. The lists are linked now
// (include/gnfs/linalg/sge_column_row_lists.hpp).
//
// This test pins that the output did not move. preprocess_with_vectors() below
// is the vector version of preprocess() as it stood at commit a9a4a48e, copied
// without the stage times, the verbose output, and the warning about the
// composition cap, which the elimination does not read. Every run passes the
// same matrix and the same SGEConfig to both and requires the same reduced
// matrix, row compositions, column map, and counters, entry by entry and in
// order.
//
// The matrices cover what fixes the order of a list and the path through it:
// empty columns, duplicated rows, one column of the weight of the whole matrix,
// merges that chain along a path, entries outside the matrix, and inputs
// without rows or without columns. Every matrix runs under both drivers (a
// batch of one pivot and a larger batch), with each stage on its own, and with
// and without the composition cap.

#include "support/test_assert.hpp"
#include <gnfs/linalg/sge.hpp>
#include <gnfs/linalg/sge_batch_pivots.hpp>
#include <gnfs/linalg/sge_column_row_lists.hpp>
#include <gnfs/linalg/sparse_matrix.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <utility>
#include <vector>

using gnfs::linalg::SGE;
using gnfs::linalg::SGEColumnRowLists;
using gnfs::linalg::SGEConfig;
using gnfs::linalg::SGEResult;
using gnfs::linalg::SparseMatrix;
using gnfs::linalg::SparseRow;
using gnfs::test::run_case;

namespace {

using Row = SparseRow::IndexList;

// ---------------------------------------------------------------------------
// The reference
// ---------------------------------------------------------------------------

// SGE::preprocess() as it stood at commit a9a4a48e, with one
// std::vector<size_t> per column. Keep this copy as it is: it is the fixed
// point that the linked lists are held against, not a second implementation to
// maintain.
SGEResult preprocess_with_vectors(const SparseMatrix& matrix, const SGEConfig& config) {
    using gnfs::linalg::kSGEBatchPivotsMax;
    using gnfs::linalg::sge_batch_pivots_size;

    const size_t n_rows = matrix.num_rows();
    const size_t n_cols = matrix.num_cols();

    SGEResult result;
    result.original_rows = n_rows;
    result.original_cols = n_cols;

    if (n_rows == 0) {
        result.reduced_matrix = SparseMatrix(0, 0);
        return result;
    }
    if (n_cols == 0) {
        result.reduced_matrix = SparseMatrix(n_rows, 0);
        result.row_composition.resize(n_rows);
        for (size_t row = 0; row < n_rows; ++row) {
            result.row_composition[row] = {row};
        }
        return result;
    }

    const int effective_batch = [&]() noexcept {
        int raw = config.batch_pivots > 0 ? config.batch_pivots : sge_batch_pivots_size();
        if (raw < 1)
            raw = 1;
        if (raw > kSGEBatchPivotsMax)
            raw = kSGEBatchPivotsMax;
        return raw;
    }();
    result.effective_batch_pivots = effective_batch;

    std::vector<SparseRow> working_rows(n_rows);
    for (size_t r = 0; r < n_rows; ++r) {
        working_rows[r] = SparseRow(SparseRow::IndexList(matrix.row(r).indices()));
    }

    std::vector<std::vector<size_t>> composition(n_rows);
    for (size_t r = 0; r < n_rows; ++r) {
        composition[r] = {r};
    }

    std::vector<bool> row_alive(n_rows, true);
    std::vector<bool> col_alive(n_cols, true);
    size_t alive_rows = n_rows;
    size_t alive_cols = n_cols;

    std::vector<std::vector<size_t>> col_to_rows(n_cols);
    for (size_t r = 0; r < n_rows; ++r) {
        if (!row_alive[r])
            continue;
        for (auto c : working_rows[r].indices()) {
            if (c < n_cols && col_alive[c]) {
                col_to_rows[c].push_back(r);
            }
        }
    }

    std::vector<uint32_t> w1_work;
    w1_work.reserve(n_cols / 8);

    auto apply_w1_pivot = [&](uint32_t c) -> bool {
        if (c >= n_cols || !col_alive[c])
            return false;
        if (col_to_rows[c].size() != 1)
            return false;

        const size_t r = col_to_rows[c][0];
        if (!row_alive[r])
            return false;

        row_alive[r] = false;
        col_alive[c] = false;
        --alive_rows;
        --alive_cols;

        for (auto c2 : working_rows[r].indices()) {
            if (c2 >= n_cols || !col_alive[c2])
                continue;
            auto& rows = col_to_rows[c2];
            rows.erase(std::remove(rows.begin(), rows.end(), r), rows.end());
            if (rows.size() == 1 && col_alive[c2])
                w1_work.push_back(c2);
            else if (rows.empty() && col_alive[c2]) {
                col_alive[c2] = false;
                --alive_cols;
            }
        }
        ++result.weight1_eliminated;
        return true;
    };

    auto apply_w2_pivot = [&](uint32_t c) -> bool {
        if (!col_alive[c])
            return false;
        if (col_to_rows[c].size() != 2)
            return false;

        size_t r1 = col_to_rows[c][0];
        size_t r2 = col_to_rows[c][1];
        if (!row_alive[r1] || !row_alive[r2])
            return false;

        if (working_rows[r1].weight() < working_rows[r2].weight())
            std::swap(r1, r2);

        if (config.row_composition_cap > 0) {
            size_t prospective = composition[r1].size() + composition[r2].size();
            if (prospective > config.row_composition_cap) {
                ++result.weight2_skipped_cap;
                return false;
            }
        }

        auto old_r1_indices = working_rows[r1].indices();
        auto old_r2_indices = working_rows[r2].indices();

        working_rows[r1].xor_with(working_rows[r2]);

        auto& comp1 = composition[r1];
        auto& comp2 = composition[r2];
        comp1.reserve(comp1.size() + comp2.size());
        comp1.insert(comp1.end(), comp2.begin(), comp2.end());
        std::sort(comp1.begin(), comp1.end());
        std::vector<size_t> deduped;
        deduped.reserve(comp1.size());
        for (size_t i = 0; i < comp1.size();) {
            size_t val = comp1[i];
            size_t count = 1;
            while (i + count < comp1.size() && comp1[i + count] == val)
                ++count;
            if (count % 2 == 1)
                deduped.push_back(val);
            i += count;
        }
        comp1 = std::move(deduped);

        auto it1 = old_r1_indices.begin();
        for (auto c2_raw : old_r2_indices) {
            if (c2_raw >= n_cols)
                continue;
            size_t c2 = static_cast<size_t>(c2_raw);
            if (!col_alive[c2])
                continue;

            while (it1 != old_r1_indices.end() && *it1 < c2_raw)
                ++it1;
            bool was_in_r1 = (it1 != old_r1_indices.end() && *it1 == c2_raw);

            auto& rows = col_to_rows[c2];

            rows.erase(std::remove(rows.begin(), rows.end(), r2), rows.end());

            if (was_in_r1) {
                rows.erase(std::remove(rows.begin(), rows.end(), r1), rows.end());
            } else {
                rows.push_back(r1);
            }

            if (rows.empty() && col_alive[c2] && c2 != c) {
                col_alive[c2] = false;
                --alive_cols;
            }
        }

        row_alive[r2] = false;
        col_alive[c] = false;
        --alive_rows;
        --alive_cols;
        ++result.weight2_merged;
        result.weight2_merged_weight += working_rows[r2].weight();
        return true;
    };

    for (size_t pass = 0; pass < config.max_passes; ++pass) {
        size_t eliminated_this_pass = 0;

        if (config.eliminate_weight1) {
            w1_work.clear();
            for (uint32_t c = 0; c < n_cols; ++c) {
                if (col_alive[c] && col_to_rows[c].size() == 1)
                    w1_work.push_back(c);
            }

            if (effective_batch == 1) {
                while (!w1_work.empty()) {
                    uint32_t c = w1_work.back();
                    w1_work.pop_back();
                    if (apply_w1_pivot(c)) {
                        ++eliminated_this_pass;
                    }
                }
            } else {
                std::vector<uint32_t> batch_cols;
                batch_cols.reserve(static_cast<size_t>(effective_batch));
                std::vector<size_t> used_rows;
                used_rows.reserve(static_cast<size_t>(effective_batch));
                std::vector<uint32_t> deferred;
                deferred.reserve(static_cast<size_t>(effective_batch));

                while (!w1_work.empty()) {
                    batch_cols.clear();
                    used_rows.clear();
                    deferred.clear();

                    while (!w1_work.empty() &&
                           batch_cols.size() < static_cast<size_t>(effective_batch)) {
                        uint32_t c = w1_work.back();
                        w1_work.pop_back();
                        if (c >= n_cols || !col_alive[c])
                            continue;
                        if (col_to_rows[c].size() != 1)
                            continue;
                        size_t r = col_to_rows[c][0];
                        if (!row_alive[r])
                            continue;
                        bool conflict = false;
                        for (size_t ur : used_rows) {
                            if (ur == r) {
                                conflict = true;
                                break;
                            }
                        }
                        if (conflict) {
                            deferred.push_back(c);
                        } else {
                            used_rows.push_back(r);
                            batch_cols.push_back(c);
                        }
                    }

                    for (auto c : deferred) {
                        w1_work.push_back(c);
                    }

                    if (batch_cols.empty()) {
                        break;
                    }

                    for (auto c : batch_cols) {
                        if (apply_w1_pivot(c)) {
                            ++eliminated_this_pass;
                        }
                    }
                }
            }
        }

        if (config.eliminate_weight2) {
            if (effective_batch == 1) {
                for (uint32_t c = 0; c < n_cols; ++c) {
                    if (apply_w2_pivot(c)) {
                        ++eliminated_this_pass;
                    }
                }
            } else {
                std::vector<uint32_t> batch_cols;
                batch_cols.reserve(static_cast<size_t>(effective_batch));
                std::vector<size_t> used_rows;
                used_rows.reserve(static_cast<size_t>(effective_batch) * 2);
                std::vector<uint32_t> deferred;
                deferred.reserve(n_cols / 16);

                uint32_t c = 0;
                while (c < n_cols) {
                    batch_cols.clear();
                    used_rows.clear();

                    for (; c < n_cols && batch_cols.size() < static_cast<size_t>(effective_batch);
                         ++c) {
                        if (!col_alive[c])
                            continue;
                        if (col_to_rows[c].size() != 2)
                            continue;
                        size_t r1 = col_to_rows[c][0];
                        size_t r2 = col_to_rows[c][1];
                        if (!row_alive[r1] || !row_alive[r2])
                            continue;

                        bool conflict = false;
                        for (size_t ur : used_rows) {
                            if (ur == r1 || ur == r2) {
                                conflict = true;
                                break;
                            }
                        }
                        if (conflict) {
                            deferred.push_back(c);
                            continue;
                        }
                        used_rows.push_back(r1);
                        used_rows.push_back(r2);
                        batch_cols.push_back(c);
                    }

                    if (batch_cols.empty()) {
                        continue;
                    }

                    for (auto cb : batch_cols) {
                        if (apply_w2_pivot(cb)) {
                            ++eliminated_this_pass;
                        }
                    }
                }

                for (auto cd : deferred) {
                    if (apply_w2_pivot(cd)) {
                        ++eliminated_this_pass;
                    }
                }
            }
        }

        ++result.passes;

        if (eliminated_this_pass == 0)
            break;
    }

    result.col_map.reserve(alive_cols);
    std::vector<uint32_t> old_to_new_col(n_cols, UINT32_MAX);
    for (uint32_t c = 0; c < n_cols; ++c) {
        if (col_alive[c]) {
            old_to_new_col[c] = static_cast<uint32_t>(result.col_map.size());
            result.col_map.push_back(c);
        }
    }

    result.reduced_matrix = SparseMatrix(alive_rows, alive_cols);
    result.row_composition.reserve(alive_rows);

    size_t new_row = 0;
    for (size_t r = 0; r < n_rows; ++r) {
        if (!row_alive[r])
            continue;

        for (auto old_col : working_rows[r].indices()) {
            if (old_col < n_cols && old_to_new_col[old_col] != UINT32_MAX) {
                result.reduced_matrix.row(new_row).set(old_to_new_col[old_col]);
            }
        }

        result.row_composition.push_back(std::move(composition[r]));
        ++new_row;
    }

    return result;
}

// ---------------------------------------------------------------------------
// Comparison
// ---------------------------------------------------------------------------

// Returns an empty string when both results agree, and a description of the
// first difference otherwise. The stage times are wall-clock readings and are
// not part of the comparison.
std::string first_difference(const SGEResult& actual, const SGEResult& reference) {
    std::string difference;
    const auto check = [&](const char* field, size_t got, size_t want) {
        if (difference.empty() && got != want) {
            difference = std::string(field) + ": " + std::to_string(got);
            difference += " instead of " + std::to_string(want);
        }
    };
    check("original_rows", actual.original_rows, reference.original_rows);
    check("original_cols", actual.original_cols, reference.original_cols);
    check("passes", actual.passes, reference.passes);
    check("effective_batch_pivots", static_cast<size_t>(actual.effective_batch_pivots),
          static_cast<size_t>(reference.effective_batch_pivots));
    check("weight1_eliminated", actual.weight1_eliminated, reference.weight1_eliminated);
    check("weight2_merged", actual.weight2_merged, reference.weight2_merged);
    check("weight2_skipped_cap", actual.weight2_skipped_cap, reference.weight2_skipped_cap);
    check("weight2_merged_weight", actual.weight2_merged_weight, reference.weight2_merged_weight);
    check("reduced rows", actual.reduced_matrix.num_rows(), reference.reduced_matrix.num_rows());
    check("reduced cols", actual.reduced_matrix.num_cols(), reference.reduced_matrix.num_cols());
    check("row_composition.size()", actual.row_composition.size(),
          reference.row_composition.size());
    if (!difference.empty()) {
        return difference;
    }
    if (actual.col_map != reference.col_map) {
        return "col_map";
    }
    for (size_t row = 0; row < actual.reduced_matrix.num_rows(); ++row) {
        if (actual.reduced_matrix.row(row).indices() !=
            reference.reduced_matrix.row(row).indices()) {
            return "reduced row " + std::to_string(row);
        }
    }
    for (size_t row = 0; row < actual.row_composition.size(); ++row) {
        if (actual.row_composition[row] != reference.row_composition[row]) {
            return "row composition " + std::to_string(row);
        }
    }
    return difference;
}

// ---------------------------------------------------------------------------
// Matrices
// ---------------------------------------------------------------------------

// A matrix from explicit rows. add_row() takes whatever columns a row names,
// so a row may hold an entry outside the matrix, which preprocess() ignores.
SparseMatrix matrix_from_rows(size_t num_cols, const std::vector<Row>& rows) {
    SparseMatrix matrix(0, num_cols);
    for (const Row& row : rows) {
        matrix.add_row(SparseRow(SparseRow::IndexList(row)));
    }
    return matrix;
}

// The weight of every column, entries outside the matrix left out.
std::vector<size_t> column_weights(const SparseMatrix& matrix) {
    std::vector<size_t> weights(matrix.num_cols(), 0);
    for (const SparseRow& row : matrix.rows()) {
        for (uint32_t col : row.indices()) {
            if (col < matrix.num_cols()) {
                ++weights[col];
            }
        }
    }
    return weights;
}

// Rows 0 .. count-1 around a path: row i holds column i-1 and column i, so
// every column has weight two and the merges chain along the path.
SparseMatrix chain_matrix(size_t count) {
    std::vector<Row> rows;
    for (size_t r = 0; r < count; ++r) {
        Row row;
        if (r > 0) {
            row.push_back(static_cast<uint32_t>(r - 1));
        }
        if (r < count - 1) {
            row.push_back(static_cast<uint32_t>(r));
        }
        rows.push_back(std::move(row));
    }
    return matrix_from_rows(count == 0 ? 0 : count - 1, rows);
}

// What a random matrix looks like.
struct Shape {
    size_t rows = 0;
    size_t cols = 0;
    // A row draws up to this many distinct columns.
    size_t max_entries = 0;
    // The last columns of the matrix get no entry.
    size_t empty_columns = 0;
    // Column 0 is in every row.
    bool heavy_column = false;
    // This many rows are overwritten with a copy of another row.
    size_t duplicated_rows = 0;
    // This many entries name a column outside the matrix.
    size_t outside_entries = 0;
};

SparseMatrix random_matrix(const Shape& shape, std::uint64_t seed) {
    using Column = std::uniform_int_distribution<std::uint32_t>;
    using Count = std::uniform_int_distribution<std::size_t>;

    std::mt19937_64 rng(seed);
    const size_t used_columns = shape.cols - shape.empty_columns;
    // The distributions carry state, so they are not const.
    Column column_dist(0, static_cast<std::uint32_t>(used_columns - 1));
    Count count_dist(0, shape.max_entries);
    Count row_dist(0, shape.rows - 1);
    // Beyond the matrix, but not far: the columns stay uint32_t.
    Column outside_dist(static_cast<std::uint32_t>(shape.cols),
                        static_cast<std::uint32_t>(shape.cols + 7));

    std::vector<Row> rows(shape.rows);
    for (Row& row : rows) {
        if (shape.heavy_column) {
            row.push_back(0);
        }
        const size_t count = count_dist(rng);
        for (size_t k = 0; k < count; ++k) {
            row.push_back(column_dist(rng));
        }
        std::sort(row.begin(), row.end());
        row.erase(std::unique(row.begin(), row.end()), row.end());
    }
    for (size_t k = 0; k < shape.duplicated_rows; ++k) {
        rows[row_dist(rng)] = rows[row_dist(rng)];
    }
    for (size_t k = 0; k < shape.outside_entries; ++k) {
        Row& row = rows[row_dist(rng)];
        row.push_back(outside_dist(rng));
        std::sort(row.begin(), row.end());
    }
    return matrix_from_rows(shape.cols, rows);
}

// ---------------------------------------------------------------------------
// The driver
// ---------------------------------------------------------------------------

struct Totals {
    size_t matrices = 0;
    size_t runs = 0;
    size_t empty_columns = 0;
    size_t max_column_weight = 0;
    size_t original_rows = 0;
    size_t reduced_rows = 0;
    size_t weight1_eliminated = 0;
    size_t weight2_merged = 0;
    size_t weight2_skipped_cap = 0;
};

// Runs both implementations on `matrix` under every configuration. The counts
// come from the reference, so the totals tell at the end which paths ran.
void compare_all_configs(const SparseMatrix& matrix, const char* label, Totals& totals) {
    ++totals.matrices;
    for (const size_t weight : column_weights(matrix)) {
        if (weight == 0) {
            ++totals.empty_columns;
        }
        totals.max_column_weight = std::max(totals.max_column_weight, weight);
    }

    for (const int batch : {0, 1, 2, 8}) {
        for (const size_t cap : {size_t{0}, size_t{2}, size_t{16384}}) {
            for (const int stages : {0, 1, 2, 3}) {
                SGEConfig config;
                config.batch_pivots = batch;
                config.row_composition_cap = cap;
                config.eliminate_weight1 = (stages & 1) != 0;
                config.eliminate_weight2 = (stages & 2) != 0;

                const SGEResult reference = preprocess_with_vectors(matrix, config);
                const SGEResult actual = SGE::preprocess(matrix, config);

                ++totals.runs;
                totals.original_rows += reference.original_rows;
                totals.reduced_rows += reference.reduced_matrix.num_rows();
                totals.weight1_eliminated += reference.weight1_eliminated;
                totals.weight2_merged += reference.weight2_merged;
                totals.weight2_skipped_cap += reference.weight2_skipped_cap;

                const std::string difference = first_difference(actual, reference);
                if (!difference.empty()) {
                    std::cerr << "  " << label << ": batch_pivots=" << batch
                              << " row_composition_cap=" << cap
                              << " eliminate_weight1=" << config.eliminate_weight1
                              << " eliminate_weight2=" << config.eliminate_weight2 << ": "
                              << difference << "\n";
                }
                TEST_ASSERT(difference.empty());
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

// The lists themselves: the order of the appends survives every removal,
// wherever the removed row stands, and the node of a removed entry is handed
// out again by the next append.
void test_list_order() {
    std::cout << "Testing SGE column row lists: order of a list..." << std::endl;

    SGEColumnRowLists lists(2);
    TEST_ASSERT(lists.size(0) == 0);
    TEST_ASSERT(lists.size(1) == 0);

    const SGEColumnRowLists::NodeId three = lists.push_back(0, 3);
    const SGEColumnRowLists::NodeId seven = lists.push_back(0, 7);
    const SGEColumnRowLists::NodeId nine = lists.push_back(0, 9);
    lists.push_back(1, 7);

    TEST_ASSERT(lists.size(0) == 3);
    TEST_ASSERT(lists.first_row(0) == 3);
    TEST_ASSERT(lists.second_row(0) == 7);

    // The middle node goes, and the others keep their order.
    lists.erase(0, seven);
    TEST_ASSERT(lists.size(0) == 2);
    TEST_ASSERT(lists.first_row(0) == 3);
    TEST_ASSERT(lists.second_row(0) == 9);

    // The node of the removed entry went back to the pool, and the next
    // append takes it instead of growing the pool.
    TEST_ASSERT(lists.push_back(0, 11) == seven);
    TEST_ASSERT(lists.size(0) == 3);
    TEST_ASSERT(lists.first_row(0) == 3);
    TEST_ASSERT(lists.second_row(0) == 9);
    lists.erase(0, seven);

    // The head goes: an append still lands behind the rest.
    lists.erase(0, three);
    const SGEColumnRowLists::NodeId one = lists.push_back(0, 1);
    TEST_ASSERT(lists.size(0) == 2);
    TEST_ASSERT(lists.first_row(0) == 9);
    TEST_ASSERT(lists.second_row(0) == 1);

    // The tail goes, then the list is empty and starts over at its head.
    lists.erase(0, one);
    lists.erase(0, nine);
    TEST_ASSERT(lists.size(0) == 0);
    lists.push_back(0, 5);
    TEST_ASSERT(lists.size(0) == 1);
    TEST_ASSERT(lists.first_row(0) == 5);

    // The other column was not touched.
    TEST_ASSERT(lists.size(1) == 1);
    TEST_ASSERT(lists.first_row(1) == 7);

    std::cout << "  PASS" << std::endl;
}

// Matrices small enough to walk through, plus the inputs without rows or
// without columns.
void test_hand_made_matrices() {
    std::cout << "Testing SGE column row lists: hand-made matrices..." << std::endl;
    Totals totals;

    // Both stages over three passes (the matrix of test_sge_timings):
    //   row 0: {0}          column 0: row 0
    //   row 1: {1, 2}       column 1: rows 1, 2
    //   row 2: {1, 2, 3}    column 2: rows 1, 2, 3
    //   row 3: {3, 4}       column 3: rows 2, 3, 4
    //   row 4: {3, 4}       column 4: rows 3, 4
    const SparseMatrix mixed = matrix_from_rows(5, {{0}, {1, 2}, {1, 2, 3}, {3, 4}, {3, 4}});
    compare_all_configs(mixed, "mixed 5x5", totals);

    // A column of weight one behind a column of weight two:
    //   row 0: {0}        column 0: rows 0, 1
    //   row 1: {0, 1}     column 1: rows 1, 2
    //   row 2: {1, 2}     column 2: row 2
    const SparseMatrix cascade = matrix_from_rows(3, {{0}, {0, 1}, {1, 2}});
    compare_all_configs(cascade, "cascade 3x3", totals);

    // Two merges and four columns of weight three:
    //   row 0: {0, 1, 2, 3}   column 4: rows 1, 2
    //   row 1: {0, 2, 4}      column 5: rows 3, 4
    //   row 2: {1, 3, 4}
    //   row 3: {0, 1, 5}
    //   row 4: {2, 3, 5}
    compare_all_configs(
        matrix_from_rows(6, {{0, 1, 2, 3}, {0, 2, 4}, {1, 3, 4}, {0, 1, 5}, {2, 3, 5}}),
        "merges 5x6", totals);

    // A chain of five rows and four columns. Every column has weight two and
    // shares a row with the next column, so the batched driver has to defer
    // most of the pivots to a later batch.
    const SparseMatrix chain = matrix_from_rows(4, {{0}, {0, 1}, {1, 2}, {2, 3}, {3}});
    compare_all_configs(chain, "chain 5x4", totals);
    compare_all_configs(chain_matrix(10), "chain 10x9", totals);
    compare_all_configs(chain_matrix(400), "chain 400x399", totals);

    // The same chain with its rows in the other order, so that every list is
    // built the other way round.
    {
        const SparseMatrix path = chain_matrix(25);
        std::vector<Row> rows;
        for (const SparseRow& row : path.rows()) {
            rows.push_back(Row(row.indices().rbegin(), row.indices().rend()));
        }
        std::reverse(rows.begin(), rows.end());
        compare_all_configs(matrix_from_rows(24, rows), "chain 25x24 reversed", totals);
    }

    // Duplicated rows. The first two rows of the first matrix are equal and
    // the last two share a column of weight two; in the second one the two
    // equal rows are the pair of a merge, which leaves an empty row.
    const SparseMatrix duplicated = matrix_from_rows(4, {{0, 1}, {0, 1}, {0, 2}, {1, 2}});
    compare_all_configs(duplicated, "duplicated rows 4x4", totals);
    const SparseMatrix equal_rows = matrix_from_rows(3, {{0, 1}, {0, 1}, {2}});
    compare_all_configs(equal_rows, "equal rows 3x3", totals);

    // One column in every row, and one more entry in most of them: the heavy
    // column loses a row at every elimination.
    {
        std::vector<Row> rows;
        for (std::uint32_t r = 0; r < 40; ++r) {
            Row row{0};
            if (r % 3 != 0) {
                row.push_back(1 + r % 20);
            }
            if (r % 5 == 0) {
                row.push_back(1 + (r * 7) % 20);
            }
            std::sort(row.begin(), row.end());
            row.erase(std::unique(row.begin(), row.end()), row.end());
            rows.push_back(std::move(row));
        }
        compare_all_configs(matrix_from_rows(21, rows), "heavy column 40x21", totals);
    }

    // Entries outside the matrix. In the first matrix the heavier row of the
    // merge holds the outside entry and keeps it. In the second one the lighter
    // row holds it, so the merge brings an outside entry into the surviving
    // row; the last two rows of that matrix are equal and merge into an empty
    // row. In the third one the outside entry is the whole of a row.
    const SparseMatrix kept = matrix_from_rows(2, {{0}, {0, 1}, {0, 5}});
    compare_all_configs(kept, "outside entry kept", totals);
    const SparseMatrix brought = matrix_from_rows(4, {{0, 1, 2}, {0, 8}, {1, 2, 3}, {1, 2, 3}});
    compare_all_configs(brought, "outside entry merged", totals);
    const SparseMatrix alone = matrix_from_rows(1, {{9}, {0}, {0}});
    compare_all_configs(alone, "outside entry alone", totals);

    // No entry at all, then the identity, then one row and one column.
    compare_all_configs(SparseMatrix(6, 4), "zero 6x4", totals);
    compare_all_configs(SparseMatrix(1, 1), "zero 1x1", totals);
    {
        SparseMatrix identity(7, 7);
        for (size_t i = 0; i < 7; ++i) {
            identity.set(i, i);
        }
        compare_all_configs(identity, "identity 7x7", totals);
    }
    const SparseMatrix one_row = matrix_from_rows(9, {{0, 3, 7}});
    compare_all_configs(one_row, "one row", totals);
    const SparseMatrix one_column = matrix_from_rows(1, {{0}, {0}, {0}, {0}});
    compare_all_configs(one_column, "one column", totals);
    compare_all_configs(SparseMatrix(3, 0), "rows only", totals);
    compare_all_configs(SparseMatrix(0, 4), "columns only", totals);
    compare_all_configs(SparseMatrix(0, 0), "empty", totals);

    std::cout << "  matrices=" << totals.matrices << " runs=" << totals.runs
              << " w1=" << totals.weight1_eliminated << " w2=" << totals.weight2_merged
              << " cap_skips=" << totals.weight2_skipped_cap << std::endl;
    TEST_ASSERT(totals.runs == totals.matrices * 48);
    TEST_ASSERT(totals.weight1_eliminated > 0);
    TEST_ASSERT(totals.weight2_merged > 0);
    TEST_ASSERT(totals.weight2_skipped_cap > 0);
    std::cout << "  PASS" << std::endl;
}

// Random matrices of every shape, under fixed seeds.
void test_random_matrices() {
    std::cout << "Testing SGE column row lists: random matrices..." << std::endl;
    Totals totals;

    const Shape shapes[] = {
        {.rows = 60, .cols = 40, .max_entries = 3},
        {.rows = 80, .cols = 50, .max_entries = 2, .empty_columns = 5},
        {.rows = 70, .cols = 45, .max_entries = 3, .empty_columns = 3, .duplicated_rows = 20},
        {.rows = 120, .cols = 90, .max_entries = 1, .empty_columns = 4, .heavy_column = true},
        {.rows = 150, .cols = 60, .max_entries = 3, .heavy_column = true, .duplicated_rows = 30},
        {.rows = 90, .cols = 120, .max_entries = 4, .empty_columns = 8, .outside_entries = 6},
        {.rows = 200, .cols = 80, .max_entries = 2, .heavy_column = true, .outside_entries = 12},
        {.rows = 45, .cols = 30, .max_entries = 6, .duplicated_rows = 15, .outside_entries = 4},
    };
    size_t index = 0;
    for (const Shape& shape : shapes) {
        for (const std::uint64_t seed : {0x20261130ULL, 0xC0FFEEULL}) {
            const std::string label =
                "random shape " + std::to_string(index) + " seed " + std::to_string(seed);
            compare_all_configs(random_matrix(shape, seed), label.c_str(), totals);
            ++index;
        }
    }

    std::cout << "  runs=" << totals.runs << " w1=" << totals.weight1_eliminated
              << " w2=" << totals.weight2_merged << " cap_skips=" << totals.weight2_skipped_cap
              << " empty_columns=" << totals.empty_columns
              << " max_column_weight=" << totals.max_column_weight << std::endl;
    TEST_ASSERT(totals.matrices == 16);
    TEST_ASSERT(totals.runs == 16 * 48);
    TEST_ASSERT(totals.empty_columns > 0);
    TEST_ASSERT(totals.max_column_weight >= 100);
    TEST_ASSERT(totals.weight1_eliminated > 0);
    TEST_ASSERT(totals.weight2_merged > 0);
    TEST_ASSERT(totals.weight2_skipped_cap > 0);
    TEST_ASSERT(totals.reduced_rows < totals.original_rows);
    std::cout << "  PASS" << std::endl;
}

} // namespace

int main() {
    int failed = 0;

    std::cout << "=== linalg/SGE column row lists tests ===" << std::endl;

    failed += !run_case(test_list_order);
    failed += !run_case(test_hand_made_matrices);
    failed += !run_case(test_random_matrices);

    if (failed != 0) {
        std::cout << failed << " test case(s) failed" << std::endl;
        return 1;
    }

    std::cout << "\n=== All linalg/SGE column row lists tests PASSED ===" << std::endl;
    return 0;
}

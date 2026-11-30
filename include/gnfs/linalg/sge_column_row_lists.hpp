#pragma once

// Column-to-row index of SGE::preprocess().
//
// The elimination keeps, for every column, the rows that still hold an entry in
// that column, in the order in which they joined the column. The order is part
// of the result: a column of weight one loses its only row, and a column of
// weight two merges the row that stands behind the other one into it. So the
// index answers three questions (the length of a column, its first row, and its
// second row) and performs two edits (remove one row, append one row).
//
// A `std::vector<size_t>` per column, which preprocess() used up to 2026-11-30,
// removes a row with erase(remove()): a scan and a shift over the whole list,
// and the lists grow heavier while the merges go on. On the 50-digit matrix
// measured on that day (211,865 rows, 189,838 columns, 17,030,030 entries) a
// single thread spent 144 seconds in the weight-1 cascade and 148 seconds in
// the weight-2 merges, and columns of more than 70,000 rows were still
// standing after the elimination.
//
// Every list is a doubly linked list here, so a removal unlinks one node
// wherever that node stands:
//
//   - One node per matrix entry, in one pool. A node is three `uint32_t`: the
//     row and the ids of the previous and the next node of its column. Ids
//     index the pool, so the pool can grow without invalidating them, and
//     erase() returns its node to a free list from which the next append takes
//     one.
//   - One head, one tail, and one length per column. An append goes to the
//     tail, which is the order of the former `push_back`.
//   - The caller finds the node of an entry without a search. preprocess()
//     keeps, for every row, the node ids of its entries in an array parallel
//     to the sorted column indices of that row.
//
// So every edit is O(1), and removing a row from the w columns of its row
// costs O(w), the weight of the row, where the vectors cost the sum of the
// weights of those columns.
//
// Memory. The pool never holds more nodes than the matrix has entries.
// preprocess() reserves that count before it builds the index, and from then
// on it allocates a node only right after it freed one: a merge unlinks the
// node of the merged-away row in a column before it links the node that the
// surviving row adds in that column. So the free nodes cover every later
// append, and the pool is never reallocated: no larger buffer is ever built
// next to the old one, whatever growth a standard library would pick. A node
// is 12 bytes. preprocess() also releases the row array of a row when the row
// dies, so the arrays hold at most one 4-byte id per entry as well. The index
// therefore takes at most 16 bytes per entry of the matrix, about 272 MB for
// the matrix above, plus a small header per column and per row. The vectors
// took 8 bytes per entry, kept their capacity after every erase, and grew by
// doubling.
//
// Node ids fit in 32 bits because the pool holds at most 2^32 - 1 nodes. A
// matrix with that many entries holds 17 GB of column indices before the index
// is built, and allocate() throws std::length_error rather than hand out one
// node more. Row numbers are 32-bit as well, and SGE::preprocess() rejects a
// matrix with more rows than that.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace gnfs::linalg {

/// The rows of every column of the SGE working matrix, as linked lists.
class SGEColumnRowLists {
public:
    using NodeId = std::uint32_t;

    /// Id of no node. The pool stops before it could hand out this id.
    static constexpr NodeId kNone = std::numeric_limits<NodeId>::max();

    explicit SGEColumnRowLists(std::uint32_t num_cols) : columns_(num_cols) {}

    /// Reserve room for `count` nodes. With the count of matrix entries, the
    /// pool is never reallocated: once the index is built, a node is allocated
    /// only after one was freed.
    void reserve_nodes(std::size_t count) {
        nodes_.reserve(count);
    }

    /// The number of rows in column `col`: the former `col_to_rows[col].size()`.
    [[nodiscard]] std::uint32_t size(std::uint32_t col) const noexcept {
        return columns_[col].size;
    }

    /// The first row of column `col`: the former `col_to_rows[col][0]`. The
    /// column must hold at least one row.
    [[nodiscard]] std::size_t first_row(std::uint32_t col) const noexcept {
        return nodes_[columns_[col].head].row;
    }

    /// The row behind the first one: the former `col_to_rows[col][1]`. The
    /// column must hold exactly two rows.
    [[nodiscard]] std::size_t second_row(std::uint32_t col) const noexcept {
        return nodes_[nodes_[columns_[col].head].next].row;
    }

    /// Append `row` at the end of column `col`, where preprocess() used
    /// `push_back`, and return the node of the new entry.
    NodeId push_back(std::uint32_t col, std::size_t row) {
        const NodeId node = allocate(row);
        link_tail(col, node);
        return node;
    }

    /// Remove the entry of `node` from column `col`, where preprocess() used
    /// `erase(std::remove(...))`. The node must belong to an entry of column
    /// `col`, which has exactly one node per entry. The node goes back to the
    /// pool and the next `push_back` hands it out again, so its id must not be
    /// used after the call.
    void erase(std::uint32_t col, NodeId node) noexcept {
        Node& entry = nodes_[node];
        Column& column = columns_[col];
        const NodeId previous = entry.previous;
        const NodeId next = entry.next;
        if (previous == kNone) {
            column.head = next;
        } else {
            nodes_[previous].next = next;
        }
        if (next == kNone) {
            column.tail = previous;
        } else {
            nodes_[next].previous = previous;
        }
        entry.previous = kNone;
        entry.next = free_head_;
        free_head_ = node;
        --column.size;
    }

private:
    struct Node {
        NodeId row = 0;
        NodeId previous = kNone;
        NodeId next = kNone;
    };

    struct Column {
        NodeId head = kNone;
        NodeId tail = kNone;
        std::uint32_t size = 0;
    };

    /// Return one unlinked node for `row`: the node that erase() freed last,
    /// or a new one at the end of the pool while none is free.
    NodeId allocate(std::size_t row) {
        NodeId node = free_head_;
        if (node == kNone) {
            if (nodes_.size() >= static_cast<std::size_t>(kNone)) {
                throw std::length_error("SGEColumnRowLists: node pool is full (2^32 - 1 nodes)");
            }
            nodes_.push_back(Node{static_cast<NodeId>(row), kNone, kNone});
            return static_cast<NodeId>(nodes_.size() - 1);
        }
        free_head_ = nodes_[node].next;
        nodes_[node] = Node{static_cast<NodeId>(row), kNone, kNone};
        return node;
    }

    /// Link the unlinked `node` at the end of column `col`.
    void link_tail(std::uint32_t col, NodeId node) noexcept {
        Column& column = columns_[col];
        nodes_[node].previous = column.tail;
        nodes_[node].next = kNone;
        if (column.tail == kNone) {
            column.head = node;
        } else {
            nodes_[column.tail].next = node;
        }
        column.tail = node;
        ++column.size;
    }

    std::vector<Column> columns_;
    std::vector<Node> nodes_;
    /// The free nodes, chained through their `next` field.
    NodeId free_head_ = kNone;
};

} // namespace gnfs::linalg

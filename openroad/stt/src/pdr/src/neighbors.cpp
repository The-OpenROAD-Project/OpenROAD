// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "neighbors.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

#include "boost/container/small_vector.hpp"
#include "odb/geom.h"

namespace pdr {

using boost::container::small_vector;
using odb::Point;
using std::vector;

// This is based on the double monotone chains algorithm described in
// "Provably Optimal Planar Pareto Nearest Neighbor Search with Double
// Monotone Chains" (Guo et al, DATE'26).  As in the paper, the nodes are
// swept in increasing x and the left neighbors of each node form a
// monotone staircase above and below it that is walked one neighbor at
// a time.
//
// The paper assumes distinct coordinates.  Shared x or y values are
// common here (pins on rows and sites) so this differs from it:
//  - Coincident nodes are merged and linked to the first node at
//    their location.
//  - Nodes are swept a column (equal x) at a time.  Nodes in a column
//    are linked to their adjacent column mates and bound the rows in
//    which their left neighbors can lie.
//  - Only the rightmost swept node in each row is a candidate.  For small
//    row counts a direct stack array is scanned; for larger counts a
//    segment tree over the rows finds each staircase step in O(log n)
//    instead of following the paper's chain pointers.  With ties, a
//    column of k nodes can force O(k) chain pointer updates per inserted
//    node.

namespace {

constexpr int kLinearRowLimit = 32;

// Stack-resident row tracker for small row counts (the common signal-net case).
class LinearRowMax
{
 public:
  explicit LinearRowMax(const int num_rows)
  {
    std::fill_n(row_x_.begin(), num_rows, std::numeric_limits<int>::min());
  }

  int x(const int row) const { return row_x_[row]; }
  void set(const int row, const int x_val) { row_x_[row] = x_val; }

  template <typename Fn>
  void walkUpper(const int lo, const int hi, int& min_x, const Fn& fn) const
  {
    for (int row = lo; row < hi; ++row) {
      if (row_x_[row] > min_x) {
        fn(row);
        min_x = row_x_[row];
      }
    }
  }

  template <typename Fn>
  void walkLower(const int lo, const int hi, int& min_x, const Fn& fn) const
  {
    for (int row = hi - 1; row >= lo; --row) {
      if (row_x_[row] > min_x) {
        fn(row);
        min_x = row_x_[row];
      }
    }
  }

 private:
  std::array<int, kLinearRowLimit> row_x_;
};

// Max segment tree over y rows holding the x of the rightmost pin swept
// so far in each row.
class RowMaxTree
{
 public:
  explicit RowMaxTree(const int num_rows)
  {
    while (size_ < num_rows) {
      size_ *= 2;
    }
    max_x_.assign(2 * static_cast<std::size_t>(size_),
                  std::numeric_limits<int>::min());
  }

  int x(const int row) const { return max_x_[size_ + row]; }

  // Row x values only increase as the sweep moves right.
  void set(const int row, const int x_val)
  {
    std::size_t node = static_cast<std::size_t>(size_) + row;
    max_x_[node] = x_val;
    for (node >>= 1; node > 0; node >>= 1) {
      const int merged = std::max(max_x_[2 * node], max_x_[2 * node + 1]);
      if (max_x_[node] == merged) {
        break;
      }
      max_x_[node] = merged;
    }
  }

  // Visit every row r in [lo, hi) in increasing order with x[r] > min_x,
  // updating min_x = x[r] on each hit (single-pass upper staircase).
  template <typename Fn>
  void walkUpper(const int lo, const int hi, int& min_x, const Fn& fn) const
  {
    walk<true>(lo, hi, min_x, fn);
  }

  // Visit every row r in [lo, hi) in decreasing order with x[r] > min_x,
  // updating min_x = x[r] on each hit (single-pass lower staircase).
  template <typename Fn>
  void walkLower(const int lo, const int hi, int& min_x, const Fn& fn) const
  {
    walk<false>(lo, hi, min_x, fn);
  }

 private:
  template <bool kUpper, typename Fn>
  void walk(const int lo, const int hi, int& min_x, const Fn& fn) const
  {
    if (lo >= hi || max_x_[1] <= min_x) {
      return;
    }
    struct Frame
    {
      int node;
      int node_lo;
      int node_hi;
    };
    std::array<Frame, 64> stack;
    int top = 0;
    stack[top++] = {.node = 1, .node_lo = 0, .node_hi = size_};
    const int* const max_x = max_x_.data();
    while (top > 0) {
      const Frame frame = stack[--top];
      const int node_x = max_x[frame.node];
      if (node_x <= min_x) {
        continue;
      }
      if (frame.node_hi - frame.node_lo == 1) {
        fn(frame.node_lo);
        min_x = node_x;
        continue;
      }
      const int mid = (frame.node_lo + frame.node_hi) / 2;
      const int left_node = 2 * frame.node;
      const int right_node = left_node + 1;
      if constexpr (kUpper) {
        if (mid < hi && max_x[right_node] > min_x) {
          stack[top++]
              = {.node = right_node, .node_lo = mid, .node_hi = frame.node_hi};
        }
        if (lo < mid && max_x[left_node] > min_x) {
          stack[top++]
              = {.node = left_node, .node_lo = frame.node_lo, .node_hi = mid};
        }
      } else {
        if (lo < mid && max_x[left_node] > min_x) {
          stack[top++]
              = {.node = left_node, .node_lo = frame.node_lo, .node_hi = mid};
        }
        if (mid < hi && max_x[right_node] > min_x) {
          stack[top++]
              = {.node = right_node, .node_lo = mid, .node_hi = frame.node_hi};
        }
      }
    }
  }

  int size_ = 1;
  vector<int> max_x_;
};

// Sweep order: columns left to right, each column bottom to top.
// Coincident points are adjacent with the lowest index first.
small_vector<int, kInlineNodes> sortPointIndices(
    const std::span<const Point> pts)
{
  small_vector<int, kInlineNodes> sorted(pts.size());
  std::iota(sorted.begin(), sorted.end(), 0);
  std::ranges::sort(sorted, [pts](const int i, const int j) {
    const Point& a = pts[i];
    const Point& b = pts[j];
    if (a.getX() != b.getX()) {
      return a.getX() < b.getX();
    }
    if (a.getY() != b.getY()) {
      return a.getY() < b.getY();
    }
    return i < j;
  });
  return sorted;
}

small_vector<int, kInlineNodes> collectUniqueRowYs(
    const std::span<const Point> pts,
    const small_vector<int, kInlineNodes>& unique_pts)
{
  small_vector<int, kInlineNodes> row_ys(unique_pts.size());
  for (std::size_t i = 0; i < unique_pts.size(); ++i) {
    row_ys[i] = pts[unique_pts[i]].getY();
  }
  std::ranges::sort(row_ys);
  const auto [first_dup, end_it] = std::ranges::unique(row_ys);
  row_ys.erase(first_dup, end_it);
  return row_ys;
}

template <typename RowTracker, typename LinkFn>
void sweepColumns(const std::span<const Point> pts,
                  const small_vector<int, kInlineNodes>& unique_pts,
                  const small_vector<int, kInlineNodes>& row_ys,
                  RowTracker& swept,
                  const LinkFn& link)
{
  const int unique_count = static_cast<int>(unique_pts.size());
  const int num_rows = static_cast<int>(row_ys.size());
  const auto row_of = [&row_ys](const int y) -> int {
    return static_cast<int>(std::ranges::lower_bound(row_ys, y)
                            - row_ys.begin());
  };

  small_vector<int, kInlineNodes> row_pt(num_rows, -1);
  small_vector<int, kInlineNodes> col_rows;

  for (int col_begin = 0; col_begin < unique_count;) {
    const int col_x = pts[unique_pts[col_begin]].getX();
    int col_end = col_begin;
    col_rows.clear();
    while (col_end < unique_count && pts[unique_pts[col_end]].getX() == col_x) {
      col_rows.push_back(row_of(pts[unique_pts[col_end]].getY()));
      ++col_end;
    }

    for (int k = col_begin; k < col_end; ++k) {
      const int pt = unique_pts[k];
      const int row = col_rows[k - col_begin];
      // Points in the same column bound the rows that can hold a neighbor.
      const bool has_below = k > col_begin;
      const bool has_above = k + 1 < col_end;
      const int lo_row = has_below ? col_rows[k - col_begin - 1] + 1 : 0;
      const int hi_row = has_above ? col_rows[k - col_begin + 1] : num_rows;
      if (has_above) {
        link(pt, unique_pts[k + 1]);
      }

      // Upper left staircase, starting with the point in the same row.
      // Each step must be strictly closer in x than the last or the last
      // lies in its bbox.
      int min_x = std::numeric_limits<int>::min();
      swept.walkUpper(row, hi_row, min_x, [&](const int target_row) {
        link(pt, row_pt[target_row]);
      });

      // Lower left staircase.  A point in the same row bounds it too.
      min_x = swept.x(row);
      swept.walkLower(lo_row, row, min_x, [&](const int target_row) {
        link(pt, row_pt[target_row]);
      });
    }

    for (int k = col_begin; k < col_end; ++k) {
      const int row = col_rows[k - col_begin];
      swept.set(row, col_x);
      row_pt[row] = unique_pts[k];
    }
    col_begin = col_end;
  }
}

template <typename LinkFn>
void computeNearestNeighborEdges(const std::span<const Point> pts,
                                 const LinkFn& link)
{
  const small_vector<int, kInlineNodes> sorted = sortPointIndices(pts);

  // A coincident point only needs a zero-length edge to the first point
  // at its location, which stands in for it in the sweep.
  small_vector<int, kInlineNodes> unique_pts;
  for (const int pt : sorted) {
    if (!unique_pts.empty() && pts[unique_pts.back()] == pts[pt]) {
      link(unique_pts.back(), pt);
    } else {
      unique_pts.push_back(pt);
    }
  }

  const small_vector<int, kInlineNodes> row_ys
      = collectUniqueRowYs(pts, unique_pts);
  const int num_rows = static_cast<int>(row_ys.size());
  if (num_rows <= kLinearRowLimit) {
    LinearRowMax swept(num_rows);
    sweepColumns(pts, unique_pts, row_ys, swept, link);
  } else {
    // Only the rightmost swept point in a row can neighbor a later point
    // as any other point in that row lies on the bbox boundary.
    RowMaxTree swept(num_rows);
    sweepColumns(pts, unique_pts, row_ys, swept, link);
  }
}

}  // namespace

void getNearestNeighborsFlat(const std::span<const Point> pts,
                             FlatNeighbors& out)
{
  const int pt_count = static_cast<int>(pts.size());
  out.offsets.resize(static_cast<std::size_t>(pt_count) + 1);
  if (pt_count == 0) {
    out.offsets[0] = 0;
    out.adj.clear();
    return;
  }

  small_vector<int, kInlineNodes> deg(pt_count, 0);
  small_vector<std::pair<int, int>, kInlineNodes * 3> edges;
  const auto link = [&deg, &edges](const int a, const int b) {
    ++deg[a];
    ++deg[b];
    edges.emplace_back(a, b);
  };
  computeNearestNeighborEdges(pts, link);

  int total = 0;
  for (int i = 0; i < pt_count; ++i) {
    out.offsets[i] = total;
    total += deg[i];
  }
  out.offsets[pt_count] = total;
  out.adj.resize(static_cast<std::size_t>(total));

  small_vector<int, kInlineNodes> cursor(out.offsets.begin(),
                                         out.offsets.begin() + pt_count);
  for (const auto [u, v] : edges) {
    out.adj[cursor[u]++] = v;
    out.adj[cursor[v]++] = u;
  }

  // Make the search order independent of the sweep order.
  int* const adj = out.adj.data();
  for (int i = 0; i < pt_count; ++i) {
    std::sort(adj + out.offsets[i], adj + out.offsets[i + 1]);
  }
}

}  // namespace pdr

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

#include "Index.h"
#include "Surroundings.h"
#include "gtest/gtest.h"
#include "odb/geom.h"
#include "odb/isotropy.h"

namespace pex {
namespace {

// Three layers like a routed block's: horizontal, vertical, horizontal,
// pitch 100. Wires on tracks, short and long; wires off their track; via
// pads; and obstructions spanning many tracks.
std::vector<IndexBox> randomBlock(std::mt19937& rng)
{
  std::uniform_int_distribution<int> track(0, 60);
  std::uniform_int_distribution<int> pos(0, 6000);
  std::uniform_int_distribution<int> len(10, 400);
  std::uniform_int_distribution<int> longer(400, 6000);
  std::uniform_int_distribution<int> kind(0, 9);
  std::uniform_int_distribution<int> offset(-60, 60);
  std::vector<IndexBox> boxes;
  for (int i = 0; i < 3000; i++) {
    const int layer = i % 3;
    const odb::Orientation2D along
        = layer == 1 ? odb::vertical : odb::horizontal;
    const int k = kind(rng);
    int center = track(rng) * 100;
    int half = 20;
    int length = len(rng);
    if (k == 0) {
      center += offset(rng);  // off its track
    } else if (k == 1) {
      length = longer(rng);  // a long route or a rail
    } else if (k == 2) {
      half = 25;  // a via pad
      length = 50;
    } else if (k == 3) {
      half = 300 + offset(rng);  // an obstruction across many lanes
    }
    const int start = pos(rng);
    odb::Rect rect;
    rect.set(along, odb::low, start);
    rect.set(along, odb::high, start + length);
    rect.set(along.turn_90(), odb::low, center - half);
    rect.set(along.turn_90(), odb::high, center + half);
    boxes.push_back({.layer = layer, .rect = rect});
  }
  return boxes;
}

TEST(Index, QueriesEqualABruteForceScan)
{
  std::mt19937 rng(7);
  const std::vector<IndexBox> boxes = randomBlock(rng);
  const Index one(boxes, 3, 1, Index::Layout::kTracks);
  const Index four(boxes, 3, 4, Index::Layout::kTrees);
  std::uniform_int_distribution<int> pos(-200, 6200);
  std::uniform_int_distribution<int> size(0, 800);
  for (int q = 0; q < 2000; q++) {
    const int x = pos(rng);
    const int y = pos(rng);
    const odb::Rect r(x, y, x + size(rng), y + size(rng));
    std::vector<int> expected;
    for (int i = 0; std::cmp_less(i, boxes.size()); i++) {
      if (boxes[i].rect.intersects(r)) {
        expected.push_back(i);
      }
    }
    ASSERT_EQ(one.query(r), expected) << "query " << q;
    ASSERT_EQ(four.query(r), expected) << "query " << q;
    // One layer's query.
    std::vector<int> layer;
    one.query(1, r, layer);
    std::ranges::sort(layer);
    std::vector<int> expected_layer;
    for (const int i : expected) {
      if (boxes[i].layer == 1) {
        expected_layer.push_back(i);
      }
    }
    ASSERT_EQ(layer, expected_layer) << "query " << q;
  }
}

// BesideQuery's answer by its definition, ascending.
std::vector<int> besideByScan(const std::vector<IndexBox>& boxes,
                              const int layer,
                              const BesideQuery& q)
{
  struct Found
  {
    int64_t gap;
    int id;
    int lo;
    int hi;
  };
  const odb::Orientation2D a = q.axis;
  const odb::Orientation2D p = a.turn_90();
  std::vector<Found> found;
  for (int i = 0; std::cmp_less(i, boxes.size()); i++) {
    const odb::Rect& r = boxes[i].rect;
    const int64_t gap = q.high ? int64_t{r.low(p)} - q.rect.high(p)
                               : int64_t{q.rect.low(p)} - r.high(p);
    const int o0 = std::max(q.rect.low(a), r.low(a));
    const int o1 = std::min(q.rect.high(a), r.high(a));
    if (boxes[i].layer == layer && gap >= q.min_gap && gap <= q.reach && o1 > o0
        && q.within.intersects(r)) {
      found.push_back({.gap = gap, .id = i, .lo = o0, .hi = o1});
    }
  }
  std::vector<int> out;
  for (const Found& n : found) {
    const bool covered = std::ranges::any_of(found, [&](const Found& m) {
      return std::pair{m.gap, m.id} < std::pair{n.gap, n.id} && m.lo <= n.lo
             && m.hi >= n.hi;
    });
    if (!covered) {
      out.push_back(n.id);
    }
  }
  return out;
}

// PastQuery's answer by its definition, ascending.
std::vector<int> pastByScan(const std::vector<IndexBox>& boxes,
                            const int layer,
                            const PastQuery& q)
{
  const odb::Orientation2D a = q.axis;
  const odb::Orientation2D p = a.turn_90();
  std::vector<std::pair<int64_t, int>> found;  // gap, id
  for (int i = 0; std::cmp_less(i, boxes.size()); i++) {
    const odb::Rect& r = boxes[i].rect;
    const int64_t gap = q.high ? int64_t{r.low(a)} - q.rect.high(a)
                               : int64_t{q.rect.low(a)} - r.high(a);
    const int overlap = std::min(q.rect.high(p), r.high(p))
                        - std::max(q.rect.low(p), r.low(p));
    if (boxes[i].layer == layer && gap >= 0 && gap <= q.reach
        && overlap >= q.overlap) {
      found.emplace_back(gap, i);
    }
  }
  std::vector<int> out;
  if (!found.empty()) {
    const int64_t nearest = std::ranges::min(found).first;
    for (const auto& [gap, id] : found) {
      if (gap == nearest) {
        out.push_back(id);
      }
    }
  }
  return out;
}

// The boxes beside a box and past its ends, around boxes of the block and
// around arbitrary ones, along both axes of each layer, are those of the
// queries' definitions however the layers are held.
TEST(Index, BesideAndPastEqualABruteForceScan)
{
  std::mt19937 rng(11);  // NOLINT(bugprone-random-generator-seed)
  const std::vector<IndexBox> boxes = randomBlock(rng);
  std::uniform_int_distribution<int> pick(0,
                                          static_cast<int>(boxes.size()) - 1);
  std::uniform_int_distribution<int> pos(-200, 6200);
  std::uniform_int_distribution<int> size(1, 800);
  std::uniform_int_distribution<int> reach(0, 700);
  std::uniform_int_distribution<int> coin(0, 1);
  std::uniform_real_distribution<double> share(0, 1.2);
  for (const Index::Layout layout :
       {Index::Layout::kTracks, Index::Layout::kTrees}) {
    const Index index(boxes, 3, 2, layout);
    Index::Scratch scratch;
    for (int q = 0; q < 6000; q++) {
      const int layer = q % 3;
      odb::Rect rect = boxes[pick(rng)].rect;
      if (q % 4 == 0) {
        const int x = pos(rng);
        const int y = pos(rng);
        rect = odb::Rect(x, y, x + size(rng), y + size(rng));
      }
      const odb::Orientation2D axis
          = coin(rng) == 0 ? odb::horizontal : odb::vertical;
      const bool high = coin(rng) == 1;
      odb::Rect within = rect;
      within.bloat(reach(rng), within);
      const BesideQuery beside{
          .rect = rect,
          .axis = axis,
          .high = high,
          .min_gap = coin(rng),
          .reach = reach(rng),
          .within = within,
      };
      std::vector<int> out;
      index.beside(layer, beside, scratch, out);
      std::ranges::sort(out);
      ASSERT_EQ(out, besideByScan(boxes, layer, beside)) << "query " << q;
      const PastQuery past{
          .rect = rect,
          .axis = axis,
          .high = high,
          .reach = reach(rng),
          .overlap
          = share(rng) * (rect.high(axis.turn_90()) - rect.low(axis.turn_90())),
      };
      out.clear();
      index.past(layer, past, scratch, out);
      std::ranges::sort(out);
      const auto [first, last] = std::ranges::unique(out);
      out.erase(first, last);
      ASSERT_EQ(out, pastByScan(boxes, layer, past)) << "query " << q;
    }
  }
}

// A layer of wires is held by track, and one whose boxes would each lie in
// many slots, or that has no wires, in a tree.
TEST(Index, TracksWhereTheSlotsAreFew)
{
  std::vector<IndexBox> boxes;
  for (int i = 0; i < 2000; i++) {
    boxes.push_back(
        {.layer = 0, .rect = odb::Rect(0, 40 * i, 500, 40 * i + 20)});
    // Wires among shapes that span fifty of the wires' pitches.
    boxes.push_back(
        {.layer = 1, .rect = odb::Rect(0, 40 * i, 500, 40 * i + 20)});
    boxes.push_back(
        {.layer = 1, .rect = odb::Rect(600, 40 * i, 2600, 40 * i + 2000)});
    boxes.push_back({
        .layer = 2,
        .rect = odb::Rect(40 * i, 40 * i, 40 * i + 30, 40 * i + 30),
    });
  }
  const Index index(boxes, 4);
  EXPECT_TRUE(index.tracked(0));
  EXPECT_FALSE(index.tracked(1));
  EXPECT_FALSE(index.tracked(2));
  EXPECT_FALSE(index.tracked(3));  // empty
  const Index trees(boxes, 4, 1, Index::Layout::kTrees);
  EXPECT_FALSE(trees.tracked(0));
  const Index tracks(boxes, 4, 1, Index::Layout::kTracks);
  EXPECT_TRUE(tracks.tracked(1));
  EXPECT_TRUE(tracks.tracked(2));
  const odb::Rect all(-10, -10, 100000, 100000);
  EXPECT_EQ(tracks.query(all).size(), boxes.size());
  EXPECT_EQ(index.query(all).size(), boxes.size());
}

// A box whose extent across the axis lies farther from a layer's boxes
// than an int holds has none of them past its end, however the layer is
// held.
TEST(Index, PastFarAcross)
{
  const std::vector<IndexBox> boxes{
      {.layer = 0, .rect = odb::Rect(100, -1000000000, 500, -999999900)},
      {.layer = 0, .rect = odb::Rect(600, -1000000000, 1000, -999999900)},
  };
  for (const Index::Layout layout :
       {Index::Layout::kTracks, Index::Layout::kTrees}) {
    const Index index(boxes, 1, 1, layout);
    Index::Scratch scratch;
    std::vector<int> out;
    index.past(0,
               {
                   .rect = odb::Rect(0, 1500000000, 90, 1500000100),
                   .axis = odb::horizontal,
                   .high = true,
                   .reach = 200,
                   .overlap = 50.0,
               },
               scratch,
               out);
    EXPECT_TRUE(out.empty());
  }
}

// An index with no boxes, or a layer with none, finds nothing.
TEST(Index, Empty)
{
  const odb::Rect all(-1000, -1000, 1000, 1000);
  EXPECT_EQ(Index({}, 0).query(all), (std::vector<int>{}));
  const Index index({{.layer = 1, .rect = odb::Rect(0, 0, 10, 10)}}, 3);
  std::vector<int> out;
  index.query(0, all, out);
  index.query(2, all, out);
  EXPECT_EQ(out, (std::vector<int>{}));
  EXPECT_EQ(index.query(all), (std::vector<int>{0}));
}

// Queries that only touch a box's edge or corner find it.
TEST(Index, Edges)
{
  const std::vector<IndexBox> boxes{
      {.layer = 0, .rect = odb::Rect(0, 80, 1000, 120)},
      {.layer = 0, .rect = odb::Rect(0, 130, 1000, 170)},
      {.layer = 1, .rect = odb::Rect(2000, 0, 2010, 10)},
  };
  const Index index(boxes, 2);
  EXPECT_EQ(index.query(odb::Rect(1000, 120, 1100, 125)),
            (std::vector<int>{0}));  // touching the corner
  EXPECT_EQ(index.query(odb::Rect(500, 151, 501, 152)), (std::vector<int>{1}));
  EXPECT_EQ(index.query(odb::Rect(500, 125, 501, 129)), (std::vector<int>{}));
  EXPECT_EQ(index.query(odb::Rect(1990, -5, 2000, 0)), (std::vector<int>{2}));
  EXPECT_EQ(index.query(odb::Rect(0, 0, 3000, 3000)),
            (std::vector<int>{0, 1, 2}));
  EXPECT_THROW(Index({}, -1), std::invalid_argument);
  EXPECT_THROW(Index({{.layer = 1, .rect = odb::Rect(0, 0, 1, 1)}}, 1),
               std::invalid_argument);
  EXPECT_THROW(Index({{.layer = 0, .rect = odb::Rect(0, 0, 0, 1)}}, 1),
               std::invalid_argument);
}

}  // namespace
}  // namespace pex

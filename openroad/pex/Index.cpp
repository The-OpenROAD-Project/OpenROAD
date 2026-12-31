// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/Index.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "boost/geometry/index/predicates.hpp"
#include "boost/iterator/function_output_iterator.hpp"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "openroad/pex/Surroundings.h"
#include "openroad/pex/Tracks.h"
#include "utl/ThreadPool.h"

namespace pex {

namespace {

using Span = std::pair<int, int>;
using Hit = Index::Scratch::Hit;

int clamped(const int64_t value)
{
  return static_cast<int>(std::clamp<int64_t>(
      value, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

// The rectangle over [along_lo, along_hi] along `axis` and [across_lo,
// across_hi] across it.
odb::Rect along(const odb::Orientation2D axis,
                const int along_lo,
                const int along_hi,
                const int across_lo,
                const int across_hi)
{
  return axis == odb::horizontal
             ? odb::Rect(along_lo, across_lo, along_hi, across_hi)
             : odb::Rect(across_lo, along_lo, across_hi, along_hi);
}

// Whether a span of `front`, whose spans ascend with none within another,
// holds [lo, hi].
bool held(const std::vector<Span>& front, const int lo, const int hi)
{
  const auto after = std::ranges::upper_bound(front, lo, {}, &Span::first);
  return after != front.begin() && std::prev(after)->second >= hi;
}

// Adds [lo, hi], which no span of `front` holds, in place of those it holds.
void add(std::vector<Span>& front, const int lo, const int hi)
{
  const auto first = std::ranges::lower_bound(front, lo, {}, &Span::first);
  auto last = first;
  while (last != front.end() && last->second <= hi) {
    ++last;
  }
  front.insert(front.erase(first, last), {lo, hi});
}

// Gives the hits that no nearer one, or one as near with a lower id, holds
// along the axis, and adds them to the front. Returns whether one box now
// holds all of [along_lo, along_hi], which every farther box lies behind.
bool takeNearest(Index::Scratch& scratch,
                 const int along_lo,
                 const int along_hi,
                 std::vector<int>& out)
{
  std::vector<Hit>& hits = scratch.hits;
  if (hits.size() > 1) {
    std::ranges::sort(hits, [](const Hit& a, const Hit& b) {
      return std::pair{a.gap, a.id} < std::pair{b.gap, b.id};
    });
  }
  for (const Hit& hit : hits) {
    if (!held(scratch.front, hit.lo, hit.hi)) {
      out.push_back(hit.id);
      add(scratch.front, hit.lo, hit.hi);
    }
  }
  return scratch.front.size() == 1
         && scratch.front.front() == Span{along_lo, along_hi};
}

// Gives the nearest of the hits and every one as near.
void takeFirst(const std::vector<Hit>& hits, std::vector<int>& out)
{
  if (hits.empty()) {
    return;
  }
  const int64_t nearest = std::ranges::min_element(hits, {}, &Hit::gap)->gap;
  for (const Hit& hit : hits) {
    if (hit.gap == nearest) {
      out.push_back(hit.id);
    }
  }
}

struct Lanes
{
  odb::Orientation2D axis;
  int pitch;
};

// The axis a layer's wires run along and a slot width for them: twice the
// median width of the boxes at least twice as long as wide along the axis
// that holds more of their length, widened until the slots are no more
// than a few per box. None unless `always` when the layer has no such
// boxes or its boxes would take many slots each.
std::optional<Lanes> lanes(const std::vector<std::pair<odb::Rect, int>>& boxes,
                           const bool always)
{
  std::array<int64_t, 2> length{};
  std::array<std::vector<int>, 2> widths;
  std::array<int64_t, 2> first;
  std::array<int64_t, 2> last;
  first.fill(std::numeric_limits<int64_t>::max());
  last.fill(std::numeric_limits<int64_t>::min());
  for (const auto& [rect, id] : boxes) {
    for (const odb::Orientation2D dir : {odb::horizontal, odb::vertical}) {
      first[dir] = std::min<int64_t>(first[dir], rect.low(dir));
      last[dir] = std::max<int64_t>(last[dir], rect.high(dir));
    }
    if (rect.maxDXDY() >= 2 * int64_t{rect.minDXDY()}) {
      const odb::Orientation2D long_axis = rect.getDir();
      length[long_axis] += rect.maxDXDY();
      widths[long_axis].push_back(rect.minDXDY());
    }
  }
  const odb::Orientation2D axis
      = length[odb::horizontal] >= length[odb::vertical] ? odb::horizontal
                                                         : odb::vertical;
  if (!always && widths[axis].empty()) {
    return std::nullopt;
  }
  int64_t pitch = 1;
  if (!widths[axis].empty()) {
    const auto median = widths[axis].begin() + (widths[axis].size() / 2);
    std::ranges::nth_element(widths[axis], median);
    pitch = 2 * int64_t{*median};
  }
  const int64_t many = (4 * static_cast<int64_t>(boxes.size())) + 1024;
  if (!boxes.empty()) {
    const odb::Orientation2D across = axis.turn_90();
    pitch = std::max(pitch, ((last[across] - first[across]) / many) + 1);
  }
  const Lanes result{.axis = axis, .pitch = clamped(pitch)};
  if (!always && Tracks::slotItems(boxes, axis, result.pitch) > many) {
    return std::nullopt;
  }
  return result;
}

}  // namespace

Index::Index(const std::vector<IndexBox>& boxes,
             const int layers,
             const int threads,
             const Layout layout)
{
  if (layers < 0) {
    throw std::invalid_argument("pex: a negative layer count");
  }
  trees_.resize(layers);
  tracks_.resize(layers);
  std::vector<std::vector<Value>> values(layers);
  for (int id = 0; std::cmp_less(id, boxes.size()); id++) {
    const IndexBox& box = boxes[id];
    if (box.layer < 0 || box.layer >= layers) {
      throw std::invalid_argument("pex: box " + std::to_string(id)
                                  + " is on no indexed layer");
    }
    if (box.rect.xMin() >= box.rect.xMax()
        || box.rect.yMin() >= box.rect.yMax()) {
      throw std::invalid_argument("pex: box " + std::to_string(id)
                                  + " has no area");
    }
    values[box.layer].emplace_back(box.rect, id);
  }
  std::vector<int> work(layers);
  for (int layer = 0; layer < layers; layer++) {
    work[layer] = layer;
  }
  utl::ThreadPool pool(std::max(1, threads));
  pool.parallelFor(work, [&](const int layer) {
    build(layer, values[layer], layout);
    // A layer's copy is freed as soon as it is built.
    std::vector<Value>().swap(values[layer]);
  });
}

void Index::build(const int layer,
                  const std::vector<Value>& values,
                  const Layout layout)
{
  const std::optional<Lanes> found
      = layout == Layout::kTrees ? std::nullopt
                                 : lanes(values, layout == Layout::kTracks);
  if (found.has_value()) {
    tracks_[layer].emplace(values, found->axis, found->pitch);
    return;
  }
  // The range constructor packs the tree, which is deterministic for a given
  // order of values.
  trees_[layer] = Tree(values.begin(), values.end());
}

template <class F>
void Index::visit(const int layer, const odb::Rect& rect, F&& f) const
{
  if (const std::optional<Tracks>& tracks = tracks_[layer]) {
    const odb::Orientation2D axis = tracks->axis();
    const odb::Orientation2D across = axis.turn_90();
    tracks->visit(
        rect.low(axis),
        rect.high(axis),
        rect.low(across),
        rect.high(across),
        [&](const Tracks::Item& item) { f(tracks->rect(item), item.id); });
    return;
  }
  trees_[layer].query(
      boost::geometry::index::intersects(rect),
      boost::make_function_output_iterator(
          [&](const Value& value) { f(value.first, value.second); }));
}

void Index::query(const int layer,
                  const odb::Rect& rect,
                  std::vector<int>& out) const
{
  visit(
      layer, rect, [&](const odb::Rect&, const int id) { out.push_back(id); });
}

std::vector<int> Index::query(const odb::Rect& rect) const
{
  std::vector<int> out;
  for (int layer = 0; std::cmp_less(layer, trees_.size()); layer++) {
    query(layer, rect, out);
  }
  std::ranges::sort(out);
  return out;
}

void Index::beside(const int layer,
                   const BesideQuery& query,
                   Scratch& scratch,
                   std::vector<int>& out) const
{
  if (query.reach < query.min_gap) {
    return;
  }
  const std::optional<Tracks>& tracks = tracks_[layer];
  if (tracks.has_value() && tracks->axis() == query.axis) {
    besideOnTracks(*tracks, query, scratch, out);
    return;
  }
  const odb::Orientation2D axis = query.axis;
  const odb::Orientation2D across = axis.turn_90();
  const int along_lo = query.rect.low(axis);
  const int along_hi = query.rect.high(axis);
  const int64_t edge
      = query.high ? query.rect.high(across) : query.rect.low(across);
  const int near
      = clamped(query.high ? edge + query.min_gap : edge - query.min_gap);
  const int far = clamped(query.high ? edge + query.reach : edge - query.reach);
  scratch.hits.clear();
  scratch.front.clear();
  visit(
      layer,
      along(axis, along_lo, along_hi, std::min(near, far), std::max(near, far)),
      [&](const odb::Rect& rect, const int id) {
        const int64_t gap
            = query.high ? rect.low(across) - edge : edge - rect.high(across);
        const int overlap_lo = std::max(along_lo, rect.low(axis));
        const int overlap_hi = std::min(along_hi, rect.high(axis));
        if (gap >= query.min_gap && gap <= query.reach
            && overlap_hi > overlap_lo && query.within.intersects(rect)) {
          scratch.hits.push_back(
              {.gap = gap, .id = id, .lo = overlap_lo, .hi = overlap_hi});
        }
      });
  takeNearest(scratch, along_lo, along_hi, out);
}

void Index::besideOnTracks(const Tracks& tracks,
                           const BesideQuery& query,
                           Scratch& scratch,
                           std::vector<int>& out) const
{
  const odb::Orientation2D axis = query.axis;
  const odb::Orientation2D across = axis.turn_90();
  const int along_lo = query.rect.low(axis);
  const int along_hi = query.rect.high(axis);
  const int64_t edge
      = query.high ? query.rect.high(across) : query.rect.low(across);
  const odb::Rect& within = query.within;
  const int step = query.high ? 1 : -1;
  const int last = tracks.slot(edge + (step * int64_t{query.reach}));
  scratch.front.clear();
  // Outward slot by slot: a box counts in the slot of its edge nearer the
  // query's, so each slot's boxes are nearer than the next slot's.
  for (int slot = tracks.slot(edge + (step * int64_t{query.min_gap}));
       step * (last - slot) >= 0;
       slot += step) {
    scratch.hits.clear();
    tracks.scan(slot, along_lo, along_hi, [&](const Tracks::Item& item) {
      const int64_t gap
          = query.high ? item.across_lo - edge : edge - item.across_hi;
      const int overlap_lo = std::max(along_lo, item.lo);
      const int overlap_hi = std::min(along_hi, item.hi);
      if (tracks.slot(query.high ? item.across_lo : item.across_hi) == slot
          && gap >= query.min_gap && gap <= query.reach
          && overlap_hi > overlap_lo && within.intersects(tracks.rect(item))) {
        scratch.hits.push_back(
            {.gap = gap, .id = item.id, .lo = overlap_lo, .hi = overlap_hi});
      }
    });
    if (takeNearest(scratch, along_lo, along_hi, out)) {
      return;
    }
  }
}

void Index::past(const int layer,
                 const PastQuery& query,
                 Scratch& scratch,
                 std::vector<int>& out) const
{
  if (query.reach < 0) {
    return;
  }
  if (const std::optional<Tracks>& tracks = tracks_[layer]) {
    if (tracks->axis() == query.axis) {
      pastAlongTracks(*tracks, query, scratch, out);
    } else {
      pastAcrossTracks(*tracks, query, scratch, out);
    }
    return;
  }
  const odb::Orientation2D axis = query.axis;
  const odb::Orientation2D across = axis.turn_90();
  const int across_lo = query.rect.low(across);
  const int across_hi = query.rect.high(across);
  const int64_t end = query.high ? query.rect.high(axis) : query.rect.low(axis);
  const int far = clamped(query.high ? end + query.reach : end - query.reach);
  const int near = static_cast<int>(end);
  scratch.hits.clear();
  visit(
      layer,
      along(
          axis, std::min(near, far), std::max(near, far), across_lo, across_hi),
      [&](const odb::Rect& rect, const int id) {
        const int64_t gap
            = query.high ? rect.low(axis) - end : end - rect.high(axis);
        const int64_t overlap = int64_t{std::min(across_hi, rect.high(across))}
                                - std::max(across_lo, rect.low(across));
        if (gap >= 0 && gap <= query.reach && !(overlap < query.overlap)) {
          scratch.hits.push_back({.gap = gap, .id = id, .lo = 0, .hi = 0});
        }
      });
  takeFirst(scratch.hits, out);
}

void Index::pastAcrossTracks(const Tracks& tracks,
                             const PastQuery& query,
                             Scratch& scratch,
                             std::vector<int>& out) const
{
  const odb::Orientation2D axis = query.axis;
  const odb::Orientation2D across = axis.turn_90();
  const int across_lo = query.rect.low(across);
  const int across_hi = query.rect.high(across);
  const int64_t end = query.high ? query.rect.high(axis) : query.rect.low(axis);
  const int step = query.high ? 1 : -1;
  const int last = tracks.slot(end + (step * int64_t{query.reach}));
  // Outward from the end slot by slot; the first slot with a box that
  // counts holds the nearest.
  scratch.hits.clear();
  for (int slot = tracks.slot(end);
       step * (last - slot) >= 0 && scratch.hits.empty();
       slot += step) {
    tracks.scan(slot, across_lo, across_hi, [&](const Tracks::Item& item) {
      const int64_t gap
          = query.high ? item.across_lo - end : end - item.across_hi;
      const int64_t overlap = int64_t{std::min(across_hi, item.hi)}
                              - std::max(across_lo, item.lo);
      if (tracks.slot(query.high ? item.across_lo : item.across_hi) == slot
          && gap >= 0 && gap <= query.reach && !(overlap < query.overlap)) {
        scratch.hits.push_back({.gap = gap, .id = item.id, .lo = 0, .hi = 0});
      }
    });
  }
  takeFirst(scratch.hits, out);
}

void Index::pastAlongTracks(const Tracks& tracks,
                            const PastQuery& query,
                            Scratch& scratch,
                            std::vector<int>& out) const
{
  const odb::Orientation2D axis = query.axis;
  const odb::Orientation2D across = axis.turn_90();
  const int across_lo = query.rect.low(across);
  const int across_hi = query.rect.high(across);
  const int64_t end = query.high ? query.rect.high(axis) : query.rect.low(axis);
  const int far = clamped(query.high ? end + query.reach : end - query.reach);
  const int near = static_cast<int>(end);
  scratch.hits.clear();
  for (int slot = tracks.slot(across_lo); slot <= tracks.slot(across_hi);
       slot++) {
    tracks.scan(
        slot,
        std::min(near, far),
        std::max(near, far),
        [&](const Tracks::Item& item) {
          const int64_t gap = query.high ? item.lo - end : end - item.hi;
          const int64_t overlap = int64_t{std::min(across_hi, item.across_hi)}
                                  - std::max(across_lo, item.across_lo);
          if (gap >= 0 && gap <= query.reach && !(overlap < query.overlap)) {
            scratch.hits.push_back(
                {.gap = gap, .id = item.id, .lo = 0, .hi = 0});
          }
        });
  }
  takeFirst(scratch.hits, out);
}

}  // namespace pex

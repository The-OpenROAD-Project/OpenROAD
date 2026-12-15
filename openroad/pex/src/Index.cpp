// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "Index.h"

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

#include "Surroundings.h"
#include "Tracks.h"
#include "boost/geometry/index/predicates.hpp"
#include "boost/iterator/function_output_iterator.hpp"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "utl/ThreadPool.h"

namespace pex {

namespace {

using Span = std::pair<int, int>;
using Hit = Index::Scratch::Hit;

int clamped(const int64_t v)
{
  return static_cast<int>(std::clamp<int64_t>(
      v, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

// The rectangle over [a0, a1] along `axis` and [c0, c1] across it.
odb::Rect along(const odb::Orientation2D axis,
                const int a0,
                const int a1,
                const int c0,
                const int c1)
{
  return axis == odb::horizontal ? odb::Rect(a0, c0, a1, c1)
                                 : odb::Rect(c0, a0, c1, a1);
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
// holds all of [a0, a1], which every farther box lies behind.
bool takeNearest(Index::Scratch& scratch,
                 const int a0,
                 const int a1,
                 std::vector<int>& out)
{
  std::vector<Hit>& hits = scratch.hits;
  if (hits.size() > 1) {
    std::ranges::sort(hits, [](const Hit& a, const Hit& b) {
      return std::pair{a.gap, a.id} < std::pair{b.gap, b.id};
    });
  }
  for (const Hit& h : hits) {
    if (!held(scratch.front, h.lo, h.hi)) {
      out.push_back(h.id);
      add(scratch.front, h.lo, h.hi);
    }
  }
  return scratch.front.size() == 1 && scratch.front.front() == Span{a0, a1};
}

// Gives the nearest of the hits and every one as near.
void takeFirst(const std::vector<Hit>& hits, std::vector<int>& out)
{
  if (hits.empty()) {
    return;
  }
  const int64_t nearest = std::ranges::min_element(hits, {}, &Hit::gap)->gap;
  for (const Hit& h : hits) {
    if (h.gap == nearest) {
      out.push_back(h.id);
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
    for (const odb::Orientation2D a : {odb::horizontal, odb::vertical}) {
      first[a] = std::min<int64_t>(first[a], rect.low(a));
      last[a] = std::max<int64_t>(last[a], rect.high(a));
    }
    if (rect.maxDXDY() >= 2 * int64_t{rect.minDXDY()}) {
      const odb::Orientation2D a = rect.getDir();
      length[a] += rect.maxDXDY();
      widths[a].push_back(rect.minDXDY());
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
    pitch = std::max(
        pitch, ((last[axis.turn_90()] - first[axis.turn_90()]) / many) + 1);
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
    const IndexBox& b = boxes[id];
    if (b.layer < 0 || b.layer >= layers) {
      throw std::invalid_argument("pex: box " + std::to_string(id)
                                  + " is on no indexed layer");
    }
    if (b.rect.xMin() >= b.rect.xMax() || b.rect.yMin() >= b.rect.yMax()) {
      throw std::invalid_argument("pex: box " + std::to_string(id)
                                  + " has no area");
    }
    values[b.layer].emplace_back(b.rect, id);
  }
  std::vector<int> work(layers);
  for (int l = 0; l < layers; l++) {
    work[l] = l;
  }
  utl::ThreadPool pool(std::max(1, threads));
  pool.parallelFor(work, [&](const int l) {
    build(l, values[l], layout);
    // A layer's copy is freed as soon as it is built.
    std::vector<Value>().swap(values[l]);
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
    const odb::Orientation2D a = tracks->axis();
    const odb::Orientation2D p = a.turn_90();
    tracks->visit(rect.low(a),
                  rect.high(a),
                  rect.low(p),
                  rect.high(p),
                  [&](const Tracks::Item& i) { f(tracks->rect(i), i.id); });
    return;
  }
  trees_[layer].query(boost::geometry::index::intersects(rect),
                      boost::make_function_output_iterator(
                          [&](const Value& v) { f(v.first, v.second); }));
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
  const odb::Orientation2D a = query.axis;
  const odb::Orientation2D p = a.turn_90();
  const int a0 = query.rect.low(a);
  const int a1 = query.rect.high(a);
  const int64_t edge = query.high ? query.rect.high(p) : query.rect.low(p);
  const int near
      = clamped(query.high ? edge + query.min_gap : edge - query.min_gap);
  const int far = clamped(query.high ? edge + query.reach : edge - query.reach);
  scratch.hits.clear();
  scratch.front.clear();
  visit(layer,
        along(a, a0, a1, std::min(near, far), std::max(near, far)),
        [&](const odb::Rect& r, const int id) {
          const int64_t gap = query.high ? r.low(p) - edge : edge - r.high(p);
          const int o0 = std::max(a0, r.low(a));
          const int o1 = std::min(a1, r.high(a));
          if (gap >= query.min_gap && gap <= query.reach && o1 > o0
              && query.within.intersects(r)) {
            scratch.hits.push_back({.gap = gap, .id = id, .lo = o0, .hi = o1});
          }
        });
  takeNearest(scratch, a0, a1, out);
}

void Index::besideOnTracks(const Tracks& tracks,
                           const BesideQuery& query,
                           Scratch& scratch,
                           std::vector<int>& out) const
{
  const odb::Orientation2D a = query.axis;
  const odb::Orientation2D p = a.turn_90();
  const int a0 = query.rect.low(a);
  const int a1 = query.rect.high(a);
  const int64_t edge = query.high ? query.rect.high(p) : query.rect.low(p);
  const odb::Rect& within = query.within;
  const int step = query.high ? 1 : -1;
  const int last = tracks.slot(edge + (step * int64_t{query.reach}));
  scratch.front.clear();
  // Outward slot by slot: a box counts in the slot of its edge nearer the
  // query's, so each slot's boxes are nearer than the next slot's.
  for (int k = tracks.slot(edge + (step * int64_t{query.min_gap}));
       step * (last - k) >= 0;
       k += step) {
    scratch.hits.clear();
    tracks.scan(k, a0, a1, [&](const Tracks::Item& i) {
      const int64_t gap = query.high ? i.across_lo - edge : edge - i.across_hi;
      const int o0 = std::max(a0, i.lo);
      const int o1 = std::min(a1, i.hi);
      if (tracks.slot(query.high ? i.across_lo : i.across_hi) == k
          && gap >= query.min_gap && gap <= query.reach && o1 > o0
          && within.intersects(tracks.rect(i))) {
        scratch.hits.push_back({.gap = gap, .id = i.id, .lo = o0, .hi = o1});
      }
    });
    if (takeNearest(scratch, a0, a1, out)) {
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
  const odb::Orientation2D a = query.axis;
  const odb::Orientation2D p = a.turn_90();
  const int p0 = query.rect.low(p);
  const int p1 = query.rect.high(p);
  const int64_t end = query.high ? query.rect.high(a) : query.rect.low(a);
  const int far = clamped(query.high ? end + query.reach : end - query.reach);
  const int near = static_cast<int>(end);
  scratch.hits.clear();
  visit(layer,
        along(a, std::min(near, far), std::max(near, far), p0, p1),
        [&](const odb::Rect& r, const int id) {
          const int64_t gap = query.high ? r.low(a) - end : end - r.high(a);
          const int64_t overlap
              = int64_t{std::min(p1, r.high(p))} - std::max(p0, r.low(p));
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
  const odb::Orientation2D a = query.axis;
  const odb::Orientation2D p = a.turn_90();
  const int p0 = query.rect.low(p);
  const int p1 = query.rect.high(p);
  const int64_t end = query.high ? query.rect.high(a) : query.rect.low(a);
  const int step = query.high ? 1 : -1;
  const int last = tracks.slot(end + (step * int64_t{query.reach}));
  // Outward from the end slot by slot; the first slot with a box that
  // counts holds the nearest.
  scratch.hits.clear();
  for (int k = tracks.slot(end); step * (last - k) >= 0 && scratch.hits.empty();
       k += step) {
    tracks.scan(k, p0, p1, [&](const Tracks::Item& i) {
      const int64_t gap = query.high ? i.across_lo - end : end - i.across_hi;
      const int64_t overlap = int64_t{std::min(p1, i.hi)} - std::max(p0, i.lo);
      if (tracks.slot(query.high ? i.across_lo : i.across_hi) == k && gap >= 0
          && gap <= query.reach && !(overlap < query.overlap)) {
        scratch.hits.push_back({.gap = gap, .id = i.id, .lo = 0, .hi = 0});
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
  const odb::Orientation2D a = query.axis;
  const odb::Orientation2D p = a.turn_90();
  const int p0 = query.rect.low(p);
  const int p1 = query.rect.high(p);
  const int64_t end = query.high ? query.rect.high(a) : query.rect.low(a);
  const int far = clamped(query.high ? end + query.reach : end - query.reach);
  const int near = static_cast<int>(end);
  scratch.hits.clear();
  for (int k = tracks.slot(p0); k <= tracks.slot(p1); k++) {
    tracks.scan(
        k,
        std::min(near, far),
        std::max(near, far),
        [&](const Tracks::Item& i) {
          const int64_t gap = query.high ? i.lo - end : end - i.hi;
          const int64_t overlap
              = int64_t{std::min(p1, i.across_hi)} - std::max(p0, i.across_lo);
          if (gap >= 0 && gap <= query.reach && !(overlap < query.overlap)) {
            scratch.hits.push_back({.gap = gap, .id = i.id, .lo = 0, .hi = 0});
          }
        });
  }
  takeFirst(scratch.hits, out);
}

}  // namespace pex

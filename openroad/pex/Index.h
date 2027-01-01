// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The conductor boxes of a block, indexed per layer, for the queries
// extraction makes around each wire.

#pragma once

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "boost/geometry/index/rtree.hpp"
#include "odb/geom.h"
#include "odb/geom_boost.h"  // IWYU pragma: keep
#include "openroad/pex/Surroundings.h"
#include "openroad/pex/Tracks.h"

namespace pex {

// A box in database units on a layer (an index of the caller's layers).
struct IndexBox
{
  int layer;
  odb::Rect rect;
};

// Each layer's boxes with their ids (their positions in the boxes given),
// by track where that takes no more than a few slots per box and in a
// bulk-loaded rtree where it takes more, as on a layer of large shapes.
// Built once and read-only afterwards, so queries may run in parallel.
class Index
{
 public:
  // How the layers' boxes are held: by what lies on each, or all one way.
  enum class Layout
  {
    kByLayer,
    kTrees,
    kTracks,
  };

  // The working space of beside() and past(), kept between calls; one per
  // thread.
  struct Scratch
  {
    // A box beside the query's: its gap and its overlap along the axis.
    struct Hit
    {
      int64_t gap;
      int id;
      int lo;
      int hi;
    };
    std::vector<Hit> hits;
    // Spans along the axis, none within another, ascending.
    std::vector<std::pair<int, int>> front;
  };

  // Throws std::invalid_argument for a negative layer count, a box on a layer
  // outside [0, layers), or a box without area. Layers are built on `threads`
  // threads.
  Index(const std::vector<IndexBox>& boxes,
        int layers,
        int threads = 1,
        Layout layout = Layout::kByLayer);

  // Whether `layer` is held by track.
  bool tracked(const int layer) const { return tracks_[layer].has_value(); }

  // Appends to `out` the ids of the boxes on `layer` that overlap `rect`,
  // edges touching included, each once, in an unspecified order.
  void query(int layer, const odb::Rect& rect, std::vector<int>& out) const;
  // The ids of the boxes on every layer that overlap `rect`, ascending.
  std::vector<int> query(const odb::Rect& rect) const;

  // Appends to `out` the ids of the boxes on `layer` that answer `query`,
  // each once, in an unspecified order.
  void beside(int layer,
              const BesideQuery& query,
              Scratch& scratch,
              std::vector<int>& out) const;
  // Appends to `out` the ids of the boxes on `layer` that answer `query`; a
  // box may be given more than once.
  void past(int layer,
            const PastQuery& query,
            Scratch& scratch,
            std::vector<int>& out) const;

 private:
  using Value = std::pair<odb::Rect, int>;  // a box and its id
  using Tree
      = boost::geometry::index::rtree<Value,
                                      boost::geometry::index::quadratic<16>>;

  // Builds a layer from its boxes: tracks when `layout` or the boxes say so.
  void build(int layer, const std::vector<Value>& values, Layout layout);

  // Calls f(rect, id) once for each box on `layer` that overlaps `rect`,
  // edges touching included.
  template <class F>
  void visit(int layer, const odb::Rect& rect, F&& f) const;

  void besideOnTracks(const Tracks& tracks,
                      const BesideQuery& query,
                      Scratch& scratch,
                      std::vector<int>& out) const;
  void pastAcrossTracks(const Tracks& tracks,
                        const PastQuery& query,
                        Scratch& scratch,
                        std::vector<int>& out) const;
  void pastAlongTracks(const Tracks& tracks,
                       const PastQuery& query,
                       Scratch& scratch,
                       std::vector<int>& out) const;

  // Per layer, one or the other.
  std::vector<Tree> trees_;
  std::vector<std::optional<Tracks>> tracks_;
};

}  // namespace pex

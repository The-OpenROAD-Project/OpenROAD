// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <list>
#include <string>
#include <utility>

#include "boost/geometry/geometry.hpp"
#include "odb/geom.h"
#include "odb/geom_boost.h"  // IWYU pragma: export (odb::Point/Rect traits)

namespace drc {

// These are the same types as drt's, so values cross between the two
// without conversion.
using frLayerNum = int;
using frCoord = int;
using frSquaredDistance = uint64_t;
using frString = std::string;
template <typename T>
using frList = std::list<T>;

namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;

using point_t = bg::model::d2::point_xy<frCoord, bg::cs::cartesian>;
using box_t = bg::model::box<point_t>;
using segment_t = bg::model::segment<point_t>;
template <typename T>
using rq_box_value_t = std::pair<odb::Rect, T>;

template <typename T, typename Key = odb::Rect>
using RTree = bgi::rtree<std::pair<Key, T>, bgi::quadratic<16>>;

// The kind of a GC object.
enum gcBlockObjectEnum
{
  gccNet,
  gccPin,
  gccEdge,
  gccRect,
  gccPolygon,
};

enum class frCornerDirEnum
{
  UNKNOWN,
  NE,
  SE,
  SW,
  NW,
};

constexpr int OPPOSITEDIR = 7;

enum class frDirEnum
{
  UNKNOWN = 0,
  D = 1,
  S = 2,
  W = 3,
  E = 4,
  N = 5,
  U = 6,
};

}  // namespace drc

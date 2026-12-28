// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

#pragma once

#include <utility>

#include "boost/geometry/algorithms/covered_by.hpp"
#include "boost/geometry/algorithms/equals.hpp"
#include "boost/geometry/geometry.hpp"
#include "db/infra/frBox.h"
#include "frBaseTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"  // IWYU pragma: export (odb::Point/Rect traits)
#include "serialization.h"

namespace bgi = boost::geometry::index;

namespace drt {

template <typename T, typename Key = odb::Rect>
using RTree = bgi::rtree<std::pair<Key, T>, bgi::quadratic<16>>;

}  // namespace drt

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "boost/polygon/polygon.hpp"
#include "db/gcObj/gcBlockObject.h"
#include "db/gcObj/gcShape.h"
#include "frBaseTypes.h"
#include "gc/GeometryRing.h"

namespace drt {
class gcNet;
class gcPin : public gcBlockObject
{
 public:
  // constructors
  gcPin() = default;
  gcPin(const gtl::polygon_90_with_holes_data<frCoord>& shapeIn,
        frLayerNum layerNumIn,
        gcNet* netIn)
      : polygon_(std::make_unique<gcPolygon>(shapeIn, layerNumIn, this, netIn)),
        net_(netIn)
  {
  }
  // setters
  void setNet(gcNet* in) { net_ = in; }
  void addPolygonEdges(std::vector<std::unique_ptr<gcSegment>>& in)
  {
    polygon_edges_.emplace_back(std::move(in));
  }
  void addPolygonCorners(std::vector<std::unique_ptr<gcCorner>>& in)
  {
    polygon_corners_.emplace_back(std::move(in));
  }
  void addMaxRectangle(std::unique_ptr<gcRect> in)
  {
    max_rectangles_.push_back(std::move(in));
  }

  std::pair<std::span<gcSegment>, std::span<gcCorner>> addContiguousRing(
      size_t count)
  {
    return addGeometryRing(GeometryRing<gcSegment>(count),
                           GeometryRing<gcCorner>(count));
  }

  // getters
  gcPolygon* getPolygon() const { return polygon_.get(); }
  const std::vector<GeometryRing<gcSegment>>& getPolygonEdges() const
  {
    return polygon_edges_;
  }
  const std::vector<GeometryRing<gcCorner>>& getPolygonCorners() const
  {
    return polygon_corners_;
  }
  const std::vector<std::unique_ptr<gcRect>>& getMaxRectangles() const
  {
    return max_rectangles_;
  }

  gcNet* getNet() { return net_; }
  // others
  frBlockObjectEnum typeId() const override { return gccPin; }

 private:
  friend class gcNet;
  // Returns the edges and corners of the rings as spans, so both rings must
  // be contiguous (an array or a slab view, never an Individual ring); only
  // addContiguousRing and gcNet::addGeometryRing call this.
  std::pair<std::span<gcSegment>, std::span<gcCorner>> addGeometryRing(
      GeometryRing<gcSegment> edges,
      GeometryRing<gcCorner> corners)
  {
    const size_t count = edges.size();
    gcSegment* first_edge = count ? edges.front().get() : nullptr;
    gcCorner* first_corner = count ? corners.front().get() : nullptr;
    polygon_edges_.push_back(std::move(edges));
    polygon_corners_.push_back(std::move(corners));
    return {std::span<gcSegment>(first_edge, count),
            std::span<gcCorner>(first_corner, count)};
  }

  std::unique_ptr<gcPolygon> polygon_;
  gcNet* net_{nullptr};
  // assisting structures
  std::vector<GeometryRing<gcSegment>> polygon_edges_;
  std::vector<GeometryRing<gcCorner>> polygon_corners_;
  std::vector<std::unique_ptr<gcRect>> max_rectangles_;
};
}  // namespace drt

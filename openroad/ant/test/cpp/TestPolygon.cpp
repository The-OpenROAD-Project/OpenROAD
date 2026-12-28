// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <vector>

#include "Polygon.hh"
#include "boost/polygon/polygon.hpp"
#include "gtest/gtest.h"
#include "odb/geom.h"

namespace ant::test {
namespace {

Polygon makeRect(int x0, int y0, int x1, int y1)
{
  return rectToPolygon(odb::Rect(x0, y0, x1, y1));
}

Polygon makePoly(const std::vector<std::pair<int, int>>& coords)
{
  std::vector<Point> pts;
  pts.reserve(coords.size());
  for (const auto& [x, y] : coords) {
    pts.push_back(gtl::construct<Point>(x, y));
  }
  Polygon pol;
  gtl::set_points(pol, pts.begin(), pts.end());
  return pol;
}

// Reference implementation using Boost.Polygon 1-DBU bloat + boolean area.
std::vector<int> referenceFindNodesWithIntersection(const GraphNodes& nodes,
                                                    const Polygon& pol)
{
  using gtl::operators::operator+=;
  using gtl::operators::operator&;

  PolygonSet obj;
  obj += pol;
  obj += 1;
  if (obj.empty()) {
    return {};
  }
  const Polygon& scaled_pol = obj[0];
  std::vector<int> ids;
  for (int i = 0; i < static_cast<int>(nodes.size()); ++i) {
    if (gtl::area(nodes[i]->pol & scaled_pol) > 0) {
      ids.push_back(i);
    }
  }
  return ids;
}

void expectMatchesReference(const GraphNodes& nodes,
                            const Polygon& query,
                            const std::vector<int>& expected)
{
  const std::vector<int> actual = findNodesWithIntersection(nodes, query);
  const std::vector<int> ref = referenceFindNodesWithIntersection(nodes, query);
  EXPECT_EQ(actual, expected);
  EXPECT_EQ(actual, ref);
}

TEST(PolygonIntersectionTest, SharedEdgeAndSharedCornerHit)
{
  GraphNodes nodes;
  nodes.push_back(
      std::make_unique<GraphNode>(0, false, makeRect(0, 0, 10, 10)));

  expectMatchesReference(nodes, makeRect(10, 0, 20, 10), {0});
  expectMatchesReference(nodes, makeRect(0, 10, 10, 20), {0});
  expectMatchesReference(nodes, makeRect(10, 10, 20, 20), {0});
}

TEST(PolygonIntersectionTest, OneDbuGapMisses)
{
  GraphNodes nodes;
  nodes.push_back(
      std::make_unique<GraphNode>(0, false, makeRect(0, 0, 10, 10)));

  expectMatchesReference(nodes, makeRect(11, 0, 20, 10), {});
  expectMatchesReference(nodes, makeRect(0, 11, 10, 20), {});
  expectMatchesReference(nodes, makeRect(11, 11, 20, 20), {});
}

TEST(PolygonIntersectionTest, IdenticalAndContainmentHit)
{
  GraphNodes nodes;
  nodes.push_back(
      std::make_unique<GraphNode>(0, false, makeRect(0, 0, 20, 20)));

  expectMatchesReference(nodes, makeRect(0, 0, 20, 20), {0});
  expectMatchesReference(nodes, makeRect(5, 5, 15, 15), {0});
  expectMatchesReference(nodes, makeRect(-5, -5, 25, 25), {0});
}

TEST(PolygonIntersectionTest, ZeroWidthAndZeroHeightDegenerateShapes)
{
  GraphNodes nodes;
  nodes.push_back(
      std::make_unique<GraphNode>(0, false, makeRect(0, 0, 10, 10)));
  // Zero-width degenerate node
  nodes.push_back(std::make_unique<GraphNode>(
      1, false, makePoly({{5, 0}, {5, 10}, {5, 10}, {5, 0}})));
  // Zero-height degenerate node
  nodes.push_back(std::make_unique<GraphNode>(
      2, false, makePoly({{0, 5}, {10, 5}, {10, 5}, {0, 5}})));

  // Must match Boost.Polygon reference exactly across valid + flat nodes
  expectMatchesReference(nodes, makeRect(2, 2, 8, 8), {0, 2});

  // Zero-width, zero-height, and empty queries fall back to Boost.Polygon
  expectMatchesReference(nodes, makePoly({{5, 2}, {5, 8}, {5, 8}, {5, 2}}), {});
  expectMatchesReference(nodes, makePoly({{2, 5}, {8, 5}, {8, 5}, {2, 5}}), {});
  expectMatchesReference(nodes, makeRect(5, 2, 5, 8), {});
  expectMatchesReference(nodes, makeRect(2, 5, 8, 5), {});
  expectMatchesReference(nodes, Polygon{}, {});
}

TEST(PolygonIntersectionTest, ConcaveLShapeCutout)
{
  Polygon l_shape
      = makePoly({{0, 0}, {20, 0}, {20, 10}, {10, 10}, {10, 20}, {0, 20}});
  GraphNodes nodes;
  nodes.push_back(std::make_unique<GraphNode>(0, false, l_shape));

  expectMatchesReference(nodes, makeRect(12, 12, 18, 18), {});
  expectMatchesReference(nodes, makeRect(11, 11, 18, 18), {});
  expectMatchesReference(nodes, makeRect(10, 10, 18, 18), {0});
}

TEST(PolygonIntersectionTest, PolygonWithHole)
{
  using gtl::operators::operator-=;

  gtl::polygon_90_set_data<int> pset;
  pset.insert(gtl::construct<GtlRect>(0, 0, 30, 30));
  pset -= gtl::construct<GtlRect>(10, 10, 20, 20);
  PolygonSet extracted;
  pset.get(extracted);
  ASSERT_EQ(extracted.size(), 1);

  GraphNodes nodes;
  for (int i = 0; i < static_cast<int>(extracted.size()); ++i) {
    nodes.push_back(std::make_unique<GraphNode>(i, false, extracted[i]));
  }

  expectMatchesReference(nodes, makeRect(12, 12, 18, 18), {});
  expectMatchesReference(nodes, makeRect(11, 11, 19, 19), {});
  const auto actual
      = findNodesWithIntersection(nodes, makeRect(10, 12, 18, 18));
  const auto ref
      = referenceFindNodesWithIntersection(nodes, makeRect(10, 12, 18, 18));
  EXPECT_FALSE(actual.empty());
  EXPECT_EQ(actual, ref);

  Polygon keyhole = makePoly({{0, 0},
                              {30, 0},
                              {30, 30},
                              {0, 30},
                              {0, 15},
                              {10, 15},
                              {10, 20},
                              {20, 20},
                              {20, 10},
                              {10, 10},
                              {10, 15},
                              {0, 15}});
  GraphNodes keyhole_nodes;
  keyhole_nodes.push_back(std::make_unique<GraphNode>(0, false, keyhole));
  expectMatchesReference(keyhole_nodes, makeRect(12, 12, 18, 18), {});
  expectMatchesReference(keyhole_nodes, makeRect(11, 11, 19, 19), {});
  expectMatchesReference(keyhole_nodes, makeRect(10, 12, 18, 18), {0});
}

}  // namespace
}  // namespace ant::test

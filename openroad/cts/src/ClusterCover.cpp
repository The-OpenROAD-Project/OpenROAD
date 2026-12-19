// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "ClusterCover.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>
#include <vector>

#include "Util.h"
#include "boost/geometry/geometries/point_xy.hpp"
#include "boost/geometry/geometry.hpp"
#include "boost/geometry/index/rtree.hpp"

namespace cts {

// Points with an index each, for nearest neighbor queries.
class ClusterCover::PointIndex
{
 public:
  explicit PointIndex(const std::vector<Point<double>>& points);

  void remove(unsigned index, const Point<double>& point);
  // Up to `count` points closest to `point`, in no particular order.
  std::vector<unsigned> nearest(const Point<double>& point, size_t count) const;

 private:
  using TreePoint = boost::geometry::model::d2::point_xy<double>;
  using Entry = std::pair<TreePoint, unsigned>;
  using Tree
      = boost::geometry::index::rtree<Entry,
                                      boost::geometry::index::quadratic<16>>;

  static Entry makeEntry(unsigned index, const Point<double>& point);
  static std::vector<Entry> makeEntries(
      const std::vector<Point<double>>& points);

  Tree tree_;
};

ClusterCover::PointIndex::PointIndex(const std::vector<Point<double>>& points)
    : tree_(makeEntries(points))
{
}

ClusterCover::PointIndex::Entry ClusterCover::PointIndex::makeEntry(
    const unsigned index,
    const Point<double>& point)
{
  return {TreePoint(point.getX(), point.getY()), index};
}

std::vector<ClusterCover::PointIndex::Entry>
ClusterCover::PointIndex::makeEntries(const std::vector<Point<double>>& points)
{
  std::vector<Entry> entries;
  entries.reserve(points.size());
  for (unsigned i = 0; i < points.size(); ++i) {
    entries.push_back(makeEntry(i, points[i]));
  }
  return entries;
}

void ClusterCover::PointIndex::remove(const unsigned index,
                                      const Point<double>& point)
{
  tree_.remove(makeEntry(index, point));
}

std::vector<unsigned> ClusterCover::PointIndex::nearest(
    const Point<double>& point,
    const size_t count) const
{
  const TreePoint treePoint(point.getX(), point.getY());
  std::vector<unsigned> indices;
  indices.reserve(count);
  for (auto it
       = tree_.qbegin(boost::geometry::index::nearest(treePoint, count));
       it != tree_.qend();
       ++it) {
    indices.push_back(it->second);
  }
  return indices;
}

ClusterCover::ClusterCover(const std::vector<Point<double>>& sinks,
                           const std::vector<float>& sinkCaps,
                           const ClusterLimits& limits)
    : sinks_(sinks), sinkCaps_(sinkCaps), limits_(limits)
{
}

ClusterCover::Clusters ClusterCover::run() const
{
  std::vector<std::pair<double, unsigned>> order;
  order.reserve(sinks_.size());
  for (unsigned i = 0; i < sinks_.size(); ++i) {
    order.emplace_back(sinks_[i].getX() + sinks_[i].getY(), i);
  }
  std::ranges::sort(order);

  PointIndex unassigned(sinks_);
  std::vector<bool> assigned(sinks_.size(), false);
  Clusters clusters;
  for (const auto& [position, sink] : order) {
    if (assigned[sink]) {
      continue;
    }
    clusters.push_back(growCluster(sink, unassigned).sinks);
    for (const unsigned member : clusters.back()) {
      assigned[member] = true;
    }
  }
  return clusters;
}

ClusterCover::Cluster ClusterCover::growCluster(const unsigned firstSink,
                                                PointIndex& unassigned) const
{
  Cluster cluster;
  const auto addSink = [&](const unsigned sink) {
    if (!tryAdd(cluster, sink)) {
      return false;
    }
    unassigned.remove(sink, sinks_[sink]);
    return true;
  };
  addSink(firstSink);

  // Wire that each candidate would add, and the candidate.
  std::vector<std::pair<double, unsigned>> candidates;
  bool grown = true;
  while (grown) {
    grown = false;
    if (candidates.empty()) {
      for (const unsigned sink :
           unassigned.nearest(sinks_[firstSink], kMaxCandidates)) {
        candidates.emplace_back(wireTo(cluster, sink), sink);
      }
    }
    const auto triesEnd
        = candidates.begin() + std::min(kMaxCandidateTries, candidates.size());
    std::ranges::partial_sort(candidates, triesEnd);
    for (auto it = candidates.begin(); it != triesEnd; ++it) {
      const unsigned sink = it->second;
      if (addSink(sink)) {
        grown = true;
        candidates.erase(it);
        for (auto& [wire, candidate] : candidates) {
          wire += sinks_[candidate].computeDist(sinks_[sink]);
        }
        break;
      }
    }
  }
  return cluster;
}

bool ClusterCover::tryAdd(Cluster& cluster, const unsigned sink) const
{
  const size_t size = cluster.sinks.size();
  if (size > 0 && limits_.maxSize && size >= *limits_.maxSize) {
    return false;
  }
  std::vector<double> wiresToSink;
  wiresToSink.reserve(size);
  double sinkStarWire = 0.0;
  for (const unsigned member : cluster.sinks) {
    const double wire = sinks_[sink].computeDist(sinks_[member]);
    if (limits_.maxDiameter && wire > *limits_.maxDiameter) {
      return false;
    }
    wiresToSink.push_back(wire);
    sinkStarWire += wire;
  }
  if (limits_.maxCap
      && !fitsCapLimit(cluster, sink, wiresToSink, sinkStarWire)) {
    return false;
  }
  for (size_t i = 0; i < size; ++i) {
    cluster.starWires[i] += wiresToSink[i];
  }
  cluster.sinks.push_back(sink);
  cluster.starWires.push_back(sinkStarWire);
  cluster.pinCap += sinkCaps_[sink];
  return true;
}

bool ClusterCover::fitsCapLimit(const Cluster& cluster,
                                const unsigned sink,
                                const std::vector<double>& wiresToSink,
                                double sinkStarWire) const
{
  double pinCap = cluster.pinCap + sinkCaps_[sink];
  const auto passes = [&](const double starWire) {
    return pinCap + starWire * limits_.capPerUnit <= *limits_.maxCap;
  };
  if (passes(sinkStarWire)) {
    return true;
  }
  // The new sink cannot join last. Look for an order backward: take out a sink
  // that can join after all the others, until the new sink can join last among
  // those that are left. The choice does not matter when several sinks can,
  // because each sink only gets easier to add when there are fewer others.
  std::vector<unsigned> members = cluster.sinks;
  std::vector<double> wires = wiresToSink;
  std::vector<double> starWires = cluster.starWires;
  for (size_t i = 0; i < members.size(); ++i) {
    starWires[i] += wires[i];
  }
  while (!members.empty()) {
    const size_t last
        = std::distance(starWires.begin(), std::ranges::min_element(starWires));
    if (!passes(starWires[last])) {
      return false;
    }
    const unsigned lastSink = members[last];
    pinCap -= sinkCaps_[lastSink];
    sinkStarWire -= wires[last];
    if (passes(sinkStarWire)) {
      return true;
    }
    members.erase(members.begin() + last);
    wires.erase(wires.begin() + last);
    starWires.erase(starWires.begin() + last);
    for (size_t i = 0; i < members.size(); ++i) {
      starWires[i] -= sinks_[members[i]].computeDist(sinks_[lastSink]);
    }
  }
  // A cluster can always have one sink.
  return true;
}

double ClusterCover::wireTo(const Cluster& cluster, const unsigned sink) const
{
  double wire = 0.0;
  for (const unsigned member : cluster.sinks) {
    wire += sinks_[sink].computeDist(sinks_[member]);
  }
  return wire;
}

}  // namespace cts

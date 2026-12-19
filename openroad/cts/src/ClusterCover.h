// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "Util.h"

namespace cts {

// Limits on a cluster of sinks. A limit without a value does not apply.
struct ClusterLimits
{
  std::optional<unsigned> maxSize = std::nullopt;
  // Manhattan distance between any two sinks.
  std::optional<double> maxDiameter = std::nullopt;
  // Capacitance tested for each sink that joins a cluster: the pins of the
  // cluster, that sink included, plus a straight wire from that sink to each of
  // the others.
  std::optional<double> maxCap = std::nullopt;
  // Wire capacitance per unit of distance.
  double capPerUnit = 0.0;
};

// Groups sinks into clusters that share a leaf buffer by covering the plane.
//
// A cluster starts from the sink closest to the lower left corner that has no
// cluster yet, and takes nearby sinks, least added wire first, until none of
// them fits the limits.
class ClusterCover
{
 public:
  // Indices of the sinks in each cluster.
  using Clusters = std::vector<std::vector<unsigned>>;

  // The distances in `limits` are in the units of `sinks`.
  ClusterCover(const std::vector<Point<double>>& sinks,
               const std::vector<float>& sinkCaps,
               const ClusterLimits& limits);

  Clusters run() const;

 private:
  class PointIndex;

  struct Cluster
  {
    std::vector<unsigned> sinks;
    // Straight wire from each sink to all the others.
    std::vector<double> starWires;
    double pinCap = 0.0;
  };

  Cluster growCluster(unsigned firstSink, PointIndex& unassigned) const;

  // Adds the sink if the cluster stays within the limits.
  bool tryAdd(Cluster& cluster, unsigned sink) const;
  // Whether there is an order in which the sinks of the cluster and the new
  // sink can join one by one without exceeding the capacitance limit. The
  // cluster is known to have such an order without the new sink.
  bool fitsCapLimit(const Cluster& cluster,
                    unsigned sink,
                    const std::vector<double>& wiresToSink,
                    double sinkStarWire) const;

  double wireTo(const Cluster& cluster, unsigned sink) const;

  // Sinks considered at a time for a cluster: the ones nearest to its first.
  static constexpr size_t kMaxCandidates = 63;
  // Candidates tried, least added wire first, before a cluster is closed.
  static constexpr size_t kMaxCandidateTries = 8;

  const std::vector<Point<double>> sinks_;
  const std::vector<float> sinkCaps_;
  const ClusterLimits limits_;
};

}  // namespace cts

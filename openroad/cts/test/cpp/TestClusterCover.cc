// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <limits>
#include <random>
#include <vector>

#include "ClusterCover.h"
#include "Util.h"
#include "gtest/gtest.h"

namespace cts {

namespace {

using Points = std::vector<Point<double>>;
using Clusters = ClusterCover::Clusters;

// Sinks at pseudo-random places of a region.
Points scatterSinks(const unsigned count,
                    const unsigned width,
                    const unsigned height,
                    const unsigned seed)
{
  std::mt19937 generator(seed);
  Points sinks;
  for (unsigned i = 0; i < count; ++i) {
    const double x = generator() % width;
    const double y = generator() % height;
    sinks.emplace_back(x, y);
  }
  return sinks;
}

std::vector<float> unitCaps(const Points& sinks)
{
  return std::vector<float>(sinks.size(), 1.0);
}

void expectEachSinkOnce(const Clusters& clusters, const size_t numSinks)
{
  std::vector<int> count(numSinks, 0);
  for (const std::vector<unsigned>& cluster : clusters) {
    EXPECT_FALSE(cluster.empty());
    for (const unsigned sink : cluster) {
      ++count.at(sink);
    }
  }
  EXPECT_EQ(std::ranges::count(count, 1), numSinks);
}

size_t largestSize(const Clusters& clusters)
{
  size_t size = 0;
  for (const std::vector<unsigned>& cluster : clusters) {
    size = std::max(size, cluster.size());
  }
  return size;
}

double largestDiameter(const Points& sinks, const Clusters& clusters)
{
  double diameter = 0;
  for (const std::vector<unsigned>& cluster : clusters) {
    for (const unsigned from : cluster) {
      for (const unsigned to : cluster) {
        diameter = std::max(diameter, sinks[from].computeDist(sinks[to]));
      }
    }
  }
  return diameter;
}

// Tries every order in which the sinks of a cluster can join. The pins have a
// capacitance of 1.
bool someOrderFitsCap(const Points& sinks,
                      const std::vector<unsigned>& cluster,
                      const ClusterLimits& limits)
{
  const double maxCap
      = limits.maxCap.value_or(std::numeric_limits<double>::max());
  // Whether some order works for the subset of the cluster given by the bits.
  std::vector<bool> fits(size_t{1} << cluster.size(), false);
  fits[0] = true;
  for (size_t subset = 1; subset < fits.size(); ++subset) {
    for (size_t last = 0; last < cluster.size(); ++last) {
      const size_t others = subset & ~(size_t{1} << last);
      if (others == subset || !fits[others]) {
        continue;
      }
      double cap = 1;
      for (size_t i = 0; i < cluster.size(); ++i) {
        if ((others >> i) & 1) {
          cap += 1
                 + limits.capPerUnit
                       * sinks[cluster[last]].computeDist(sinks[cluster[i]]);
        }
      }
      if (others == 0 || cap <= maxCap) {
        fits[subset] = true;
      }
    }
  }
  return fits.back();
}

TEST(ClusterCoverTest, FillsClustersToTheSizeLimit)
{
  const Points sinks = scatterSinks(100, 1000, 1000, 1);
  const Clusters clusters
      = ClusterCover(sinks, unitCaps(sinks), {.maxSize = 8}).run();

  expectEachSinkOnce(clusters, sinks.size());
  EXPECT_EQ(largestSize(clusters), 8);
  EXPECT_EQ(clusters.size(), 13);
}

TEST(ClusterCoverTest, KeepsTheDiameterLimitInANarrowRegion)
{
  const Points sinks = scatterSinks(500, 8000, 500, 2);
  const ClusterLimits limits{.maxDiameter = 300};
  const Clusters clusters = ClusterCover(sinks, unitCaps(sinks), limits).run();

  expectEachSinkOnce(clusters, sinks.size());
  EXPECT_LE(largestDiameter(sinks, clusters), 300);
  EXPECT_GT(largestSize(clusters), 1);
}

TEST(ClusterCoverTest, KeepsTheCapLimit)
{
  const Points sinks = scatterSinks(300, 1000, 1000, 3);
  const ClusterLimits limits{.maxCap = 12, .capPerUnit = 0.01};
  const Clusters clusters = ClusterCover(sinks, unitCaps(sinks), limits).run();

  expectEachSinkOnce(clusters, sinks.size());
  ASSERT_LE(largestSize(clusters), 12);
  for (const std::vector<unsigned>& cluster : clusters) {
    EXPECT_TRUE(someOrderFitsCap(sinks, cluster, limits));
  }
}

// The sink between two others can only join last.
TEST(ClusterCoverTest, FindsTheOrderThatFitsTheCapLimit)
{
  const Points sinks{{0, 0}, {10, 0}, {20, 0}};
  const ClusterLimits limits{.maxCap = 23, .capPerUnit = 1};

  EXPECT_EQ(ClusterCover(sinks, unitCaps(sinks), limits).run().size(), 1);
}

// Few enough sinks for the cover to try all of them: it puts them in one
// cluster exactly when some order fits.
TEST(ClusterCoverTest, CapLimitDoesNotDependOnTheOrder)
{
  int numFitting = 0;
  constexpr int kNumTrials = 200;
  for (int seed = 0; seed < kNumTrials; ++seed) {
    const Points sinks = scatterSinks(8, 100, 100, seed);
    const ClusterLimits limits{.maxCap = 37, .capPerUnit = 0.1};
    const bool fits = someOrderFitsCap(sinks, {0, 1, 2, 3, 4, 5, 6, 7}, limits);
    const Clusters clusters
        = ClusterCover(sinks, unitCaps(sinks), limits).run();
    EXPECT_EQ(clusters.size() == 1, fits) << "seed " << seed;
    numFitting += fits;
  }
  EXPECT_GT(numFitting, 0);
  EXPECT_LT(numFitting, kNumTrials);
}

TEST(ClusterCoverTest, SinkAboveTheCapLimitIsAlone)
{
  const Points sinks{{0, 0}, {1, 0}, {2, 0}};
  const ClusterLimits limits{.maxCap = 5, .capPerUnit = 0.1};
  const Clusters clusters = ClusterCover(sinks, {1, 9, 1}, limits).run();

  EXPECT_EQ(clusters, (Clusters{{0, 2}, {1}}));
}

TEST(ClusterCoverTest, TakesAllSinksWithoutLimits)
{
  const Points sinks = scatterSinks(300, 1000, 1000, 4);
  const Clusters clusters = ClusterCover(sinks, unitCaps(sinks), {}).run();

  expectEachSinkOnce(clusters, sinks.size());
  EXPECT_EQ(clusters.size(), 1);
}

TEST(ClusterCoverTest, SplitsSinksAtOneLocation)
{
  const Points sinks(10, {5, 5});
  const ClusterLimits limits{.maxSize = 4, .maxDiameter = 1};
  const Clusters clusters = ClusterCover(sinks, unitCaps(sinks), limits).run();

  expectEachSinkOnce(clusters, sinks.size());
  EXPECT_EQ(clusters.size(), 3);
}

}  // namespace

}  // namespace cts

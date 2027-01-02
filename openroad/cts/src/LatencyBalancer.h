// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Clock.h"
#include "CtsOptions.h"
#include "TechChar.h"
#include "TreeBuilder.h"
#include "Util.h"
#include "odb/db.h"
#include "sta/Delay.hh"
#include "utl/Logger.h"

namespace sta {
class dbSta;
class dbNetwork;
class LibertyCell;
class Vertex;
class Graph;
}  // namespace sta

namespace cts {

struct GraphNode
{
  GraphNode(int id,
            std::string name,
            odb::dbITerm* inputTerm,
            odb::dbITerm* driverTerm = nullptr)
      : id(id),
        name(std::move(name)),
        inputTerm(inputTerm),
        driverTerm(driverTerm)
  {
  }

  int id;
  std::string name;
  std::vector<int> childrenIds;
  std::optional<double> arrival;
  std::optional<int64_t> dlyNeeded;
  int nBuffInsert = -1;
  odb::dbITerm* inputTerm = nullptr;
  odb::dbITerm* driverTerm = nullptr;
};

struct DPResult
{
  std::vector<std::string> buffers;  // selected buffers, left → right
  int64_t achievedDelay = 0;
};

class LatencyBalancer
{
 public:
  LatencyBalancer(TreeBuilder* root,
                  const CtsOptions* options,
                  utl::Logger* logger,
                  odb::dbDatabase* db,
                  sta::dbNetwork* network,
                  sta::dbSta* sta,
                  TechChar* techChar,
                  double capPerDBU,
                  double resPerDBU,
                  bool useful_skew)
      : root_(root),
        options_(options),
        logger_(logger),
        db_(db),
        network_(network),
        openSta_(sta),
        techChar_(techChar),
        wireSegmentUnit_(techChar->getLengthUnit()),
        capPerDBU_(capPerDBU),
        resPerDBU_(resPerDBU),
        useful_skew_(useful_skew),
        worseDelay_(std::numeric_limits<float>::min())
  {
  }

  int run();
  sta::ArcDelay computeBufferDelay(double extra_out_cap);
  std::optional<double> usefulSkewTarget(odb::dbInst* inst) const;

 private:
  void initSta();
  // Fills dlyBuffers_ and buffersDelay_, skipping cells with no usable delay.
  void computeBuffersDelay(double extra_out_cap);
  void findLeafBuilders(TreeBuilder* builder);
  int64_t computeWireLumpedDelay(const std::string& load,
                                 double wl,
                                 double& wireCap);
  int64_t computeWireLumpedDelay(const std::vector<odb::dbITerm*>& loads,
                                 double extraLoadCap,
                                 double wl,
                                 double& wireCap);
  void buildGraph(odb::dbNet* clkInputNet);
  odb::dbITerm* getFirstInput(odb::dbInst* inst) const;
  // Returns connected output pins reachable from inputTerm, filtered to active
  // non-constant clock arcs on multi-output cells.
  std::vector<odb::dbITerm*> clockOutputs(odb::dbITerm* inputTerm) const;
  float getVertexClkArrival(sta::Vertex* sinkVertex,
                            odb::dbNet* topNet,
                            odb::dbITerm* iterm);
  float computeAveSinkArrivals(
      TreeBuilder* builder,
      const std::unordered_set<odb::dbNet*>& ancestorNets);
  void computeSinkArrivalRecur(odb::dbNet* topClokcNet,
                               odb::dbITerm* iterm,
                               float& sumArrivals,
                               unsigned& numSinks,
                               std::unordered_set<odb::dbNet*>& activeNets);

  static int backtrackCount(const std::vector<int>& dp_elements,
                            const std::vector<int64_t>& bufDelays,
                            int64_t target);
  DPResult solveDP(int64_t target,
                   double wl,
                   const std::vector<odb::dbITerm*>& sinks,
                   const std::vector<std::string>& dlyBuffers,
                   double loadPinsHwpl);
  std::vector<std::string> computeNumberOfDelayBuffers(
      int64_t delayNeeded,
      int srcX,
      int srcY,
      const std::vector<odb::dbITerm*>& sinks);
  // DFS search throw the tree graph to insert delay buffers. At each node,
  // evaluate the delay of the its children, if the children need delay buffers
  // and need different ammount of delay buffers, isert this difference, to the
  // child that need more buffers.
  std::vector<odb::dbITerm*> balanceLatencies(int nodeId);
  odb::dbITerm* insertDelayBuffers(
      int srcX,
      int srcY,
      const std::vector<std::string>& buffersMaster,
      const std::vector<odb::dbITerm*>& sinksInput);
  bool propagateClock(odb::dbITerm* input);
  bool isSink(odb::dbITerm* iterm);

  void showGraph();

  TreeBuilder* root_ = nullptr;
  const CtsOptions* options_ = nullptr;
  utl::Logger* logger_ = nullptr;
  odb::dbDatabase* db_ = nullptr;
  sta::dbNetwork* network_ = nullptr;
  sta::dbSta* openSta_ = nullptr;
  sta::Graph* timingGraph_ = nullptr;
  TechChar* techChar_ = nullptr;
  double wireSegmentUnit_;
  double capPerDBU_;
  double resPerDBU_;
  bool useful_skew_;
  double dpUnit_ = std::pow(10, 12);  // pico seconds
  float worseDelay_;
  int delayBufIndex_{0};
  // Delay buffer candidates with a usable delay, and their delay in dpUnit_
  std::vector<std::string> dlyBuffers_;
  std::vector<int64_t> buffersDelay_;
  std::vector<GraphNode> graph_;
  std::map<std::string, TreeBuilder*> inst2builder_;
};

}  // namespace cts

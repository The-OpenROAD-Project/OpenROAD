// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace est {
class EstimateParasitics;
}

namespace rsz {
class Resizer;
}

namespace sta {
class dbSta;
class Clock;
class dbNetwork;
class Unit;
class LibertyCell;
class Vertex;
class Graph;
class Pin;
class Instance;
}  // namespace sta

namespace stt {
class SteinerTreeBuilder;
struct Tree;
}  // namespace stt

namespace cts {

class ClockInst;
class CtsOptions;
class TechChar;
class StaEngine;
class TreeBuilder;
class Clock;
class ClockSubNet;
class HTreeBuilder;
class ClockDelayModel;
class DelayBalancedTreeBuilder;
struct ClockPinModel;
struct NetWire;

class TritonCTS
{
 public:
  TritonCTS(utl::Logger* logger,
            odb::dbDatabase* db,
            sta::dbNetwork* network,
            sta::dbSta* sta,
            stt::SteinerTreeBuilder* st_builder,
            rsz::Resizer* resizer,
            est::EstimateParasitics* estimate_parasitics);
  ~TritonCTS();

  void runTritonCts();
  void reportCtsMetrics();
  CtsOptions* getParms() { return options_; }
  TechChar* getCharacterization() { return techChar_.get(); }
  odb::dbBlock* getBlock() { return db_->getChip()->getBlock(); }
  int setClockNets(const char* names);
  void setBufferList(const char* buffers);
  void setRootBuffer(const char* buffers);
  std::string getRootBufferToString();
  void resetRootBuffer() { rootBuffers_.clear(); }
  void setSinkBuffer(const char* buffers);
  // Register clock pins of each leaf net CTS would build. A leaf net driven by
  // a clock gate sink lists the gate output first.
  std::vector<std::vector<odb::dbITerm*>> predictSinkClusters(
      const std::vector<odb::dbNet*>& nets);

 private:
  void inferBufferList(std::vector<std::string>& buffers);
  std::string selectRootBuffer(std::vector<std::string>& buffers);
  std::string selectSinkBuffer(std::vector<std::string>& buffers);
  std::string selectBestMaxCapBuffer(const std::vector<std::string>& buffers,
                                     float totalCap);
  TreeBuilder* addBuilder(CtsOptions* options,
                          Clock& net,
                          odb::dbNet* topInputNet,
                          TreeBuilder* parent,
                          utl::Logger* logger,
                          odb::dbDatabase* db);
  void forEachBuilder(
      const std::function<void(const TreeBuilder*)>& func) const;

  int getBufferFanoutLimit(const std::string& bufferName);
  void setupCharacterization();
  void checkCharacterization();
  struct ClusteringContext;
  bool setupSinkClustering(ClusteringContext& ctx);
  void predictSinkClusters(odb::dbNet* net,
                           const ClusteringContext& ctx,
                           std::vector<std::vector<odb::dbITerm*>>& clusters);
  void findClockRoots();
  void buildClockTrees();
  void writeDataToDb();

  // NDR functions
  // Levels of one whole clock tree, numbered from its root toward its leaves
  // across tree builder boundaries, so that the sub trees hanging off clock
  // gaters (or a register tree forked from a macro tree) continue the parent
  // numbering instead of restarting at the root level.
  struct ClockTreeLevels
  {
    // Nets that may take a NDR (leaf nets excluded) with their level, in the
    // order they were walked from the root.  Level 0 is the root trunk.
    std::vector<std::pair<odb::dbNet*, int>> nets;
    // Deepest level held by a net in 'nets', -1 when there is none.
    int maxLevel = -1;
  };
  std::vector<ClockTreeLevels> computeClockTreeLevels();
  odb::dbTechNonDefaultRule* createClockNDR();

  // db functions
  bool masterExists(const std::string& master) const;
  void populateTritonCTS();
  void destroyClockModNet(sta::Pin* pin_driver);
  void writeClockNetsToDb(TreeBuilder* builder,
                          odb::PtrSet<odb::dbNet>& clkLeafNets);
  void writeClockNDRsToDb();
  void incrementNumClocks() { ++numberOfClocks_; }
  void clearNumClocks() { numberOfClocks_ = 0; }
  unsigned getNumClocks() const { return numberOfClocks_; }
  void cloneClockGaters(odb::dbNet* clkNet,
                        std::set<odb::Point>& occupiedPositions,
                        std::unordered_set<odb::dbNet*>& visitedNets);
  void findLongEdges(
      stt::Tree& clkSteiner,
      odb::Point driverPt,
      std::map<odb::Point, std::vector<odb::dbITerm*>>& point2pin,
      std::set<odb::Point>& occupiedPositions);
  void resolveLocationCollision(odb::dbInst* clone,
                                odb::Point location,
                                std::set<odb::Point>& occupiedPositions);
  void connectClone(odb::dbInst* original,
                    odb::dbInst* clone,
                    odb::dbNet* outputNet);
  void moveSinkToClone(odb::dbITerm* sink,
                       odb::dbInst* clone,
                       sta::Instance* scope);
  void initOneClockTree(odb::dbNet* driverNet,
                        odb::dbNet* clkInputNet,
                        const std::string& sdcClockName,
                        TreeBuilder* parent);
  TreeBuilder* initClock(odb::dbNet* firstNet,
                         odb::dbNet* clkInputNet,
                         const std::string& sdcClock,
                         TreeBuilder* parentBuilder);
  void checkDontTouchSinks(odb::dbNet* net, const Clock& clockNet);
  void disconnectAllSinksFromNet(odb::dbNet* net);
  void disconnectAllPinsFromNet(odb::dbNet* net);
  void checkUpstreamConnections(odb::dbNet* net);
  void createClockBuffers(Clock& clockNet, odb::dbModule* parent);
  TreeBuilder* initClockTreeForMacrosAndRegs(
      odb::dbNet*& firstNet,
      odb::dbNet* clkInputNet,
      const std::unordered_set<odb::dbMaster*>& buffer_masters,
      Clock& ClockNet,
      TreeBuilder* parentBuilder);
  bool separateMacroRegSinks(
      odb::dbNet*& net,
      Clock& clockNet,
      const std::unordered_set<odb::dbMaster*>& buffer_masters,
      std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& registerSinks,
      std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& macroSinks);
  TreeBuilder* addClockSinks(
      Clock& clockNet,
      odb::dbNet* topInputNet,
      odb::dbNet* physicalNet,
      const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& sinks,
      TreeBuilder* parentBuilder,
      const std::string& macrosOrRegs);
  bool needsSeparateTrees(
      const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& macroSinks,
      const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& registerSinks)
      const;
  void addNetSinks(Clock& clockNet, odb::dbNet* net);
  void addClockSink(Clock& clockNet, odb::dbITerm* iterm);
  Clock forkRegisterClockNetwork(
      Clock& clockNet,
      const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& registerSinks,
      odb::dbNet*& firstNet,
      odb::dbNet*& secondNet,
      std::string& topBufferName);
  void computeITermPosition(odb::dbITerm* term, int& x, int& y) const;
  void countSinksPostDbWrite(TreeBuilder* builder,
                             odb::dbNet* net,
                             unsigned& sinks_cnt,
                             unsigned& leafSinks,
                             unsigned currWireLength,
                             double& sinkWireLength,
                             int& minDepth,
                             int& maxDepth,
                             int depth,
                             bool fullTree,
                             const std::unordered_set<odb::dbITerm*>& sinks,
                             const std::unordered_set<odb::dbInst*>& dummies,
                             std::unordered_set<odb::dbNet*>& visitedNets);
  std::pair<int, int> branchBufferCount(ClockInst* inst,
                                        int bufCounter,
                                        Clock& clockNet);
  odb::dbITerm* getFirstInput(odb::dbInst* inst) const;
  odb::dbITerm* getSingleOutput(odb::dbInst* inst, odb::dbITerm* input) const;
  void findClockRoots(sta::Clock* clk, odb::PtrSet<odb::dbNet>& clockNets);
  float getInputPinCap(odb::dbITerm* iterm);
  bool isSink(odb::dbITerm* iterm);
  ClockInst* getClockFromInst(odb::dbInst* inst);
  bool hasInsertionDelay(odb::dbInst* inst, odb::dbMTerm* mterm);
  double computeInsertionDelay(const std::string& name,
                               odb::dbInst* inst,
                               odb::dbMTerm* mterm);
  int writeDummyLoadsToDb(Clock& clockNet,
                          std::unordered_set<odb::dbInst*>& dummies);
  bool computeIdealOutputCaps(Clock& clockNet);
  void findCandidateDummyCells(std::vector<sta::LibertyCell*>& dummyCandidates);
  odb::dbInst* insertDummyCell(
      Clock& clockNet,
      ClockInst* inst,
      const std::vector<sta::LibertyCell*>& dummyCandidates);
  ClockInst& placeDummyCell(Clock& clockNet,
                            const ClockInst* inst,
                            const sta::LibertyCell* dummyCell,
                            odb::dbInst*& dummyInst);
  void connectDummyCell(const ClockInst* inst,
                        odb::dbInst* dummyInst,
                        ClockSubNet& subNet,
                        ClockInst& dummyClock);
  void printClockNetwork(const Clock& clockNet) const;
  void setAllClocksPropagated();
  void repairClockNets();
  void balanceMacroRegisterLatencies();
  // Runs a LatencyBalancer over every top-level builder tree and returns the
  // total number of delay buffers inserted. useful_skew selects classic vs.
  // useful-skew balancing.
  int runLatencyBalancers(double capPerDBU, double resPerDBU, bool useful_skew);
  // Largest usable delay across the delay-buffer list, used to size the
  // useful-skew max_skew before computeSkewBudget. Returns 0 when no buffer
  // has a usable delay.
  double getMaxDelayBufferDelay(double extra_out_cap);

  // ---- clock gate sinks ----
  using ClockPins = std::vector<std::pair<odb::Point, odb::dbITerm*>>;
  ClockPins registerClockPins(odb::dbITerm* gateClockPin);
  static odb::Rect boundingBox(const ClockPins& clockPins,
                               size_t begin,
                               size_t end);
  bool fitsSinkCluster(const CtsOptions& options,
                       size_t count,
                       const odb::Rect& bbox) const;
  struct ClockPinPart
  {
    size_t begin;
    size_t end;
    odb::Rect box;
  };
  std::vector<ClockPinPart> partitionClockPins(ClockPins& clockPins,
                                               const CtsOptions& options) const;
  void markClockGateSinks(Clock& clockNet);
  std::vector<sta::LibertyCell*> clockGateCells(odb::dbInst* gate);
  bool isClockGateSink(odb::dbITerm* gateClockPin);
  bool isFrozenClockNet(odb::dbNet* net);
  bool isClockSource(odb::dbITerm* pin);
  void splitClockGatesToClusters(odb::dbNet* clkNet,
                                 std::set<odb::Point>& occupiedPositions,
                                 std::unordered_set<odb::dbNet*>& visitedNets);
  void splitClockGateToClusters(odb::dbITerm* gateClockPin,
                                std::set<odb::Point>& occupiedPositions);
  void resizeClockGateSinks();

  // ---- delay-balanced trees ----
  // Builds the tree of each net after the trees behind its sinks, so that a
  // clock gate is a sink with a known delay behind it.
  void buildDelayBalancedTrees();
  void buildDelayBalancedTree(
      DelayBalancedTreeBuilder* builder,
      std::unordered_set<DelayBalancedTreeBuilder*>& built);
  // Gives the builder the delay behind each of its sinks that has one.
  void setSinkModels(DelayBalancedTreeBuilder* builder);
  // Gives the builder of a root net the timer's slew at its driver, and the
  // clock's port when the driver is all that the port drives.
  void setClockSource(DelayBalancedTreeBuilder* builder);
  // Gives the builder of a root net the latency set on its clock, less the
  // delay from the clock's port to the net's driver.
  void setLatencyTarget(DelayBalancedTreeBuilder* builder);
  // The wire of the net `output` drives as placed, and its `loads`.
  NetWire placedWire(odb::dbITerm* output, std::vector<odb::dbITerm*>& loads);
  // The timing of clock pin `pin` when clock logic stands behind it; false
  // for a register's.
  bool clockPinModel(odb::dbITerm* pin, ClockPinModel& model, int depth);
  // The delay model's cell for the arc by which the clock reaches `output`,
  // and the `input` it comes in by; negative when there is no such arc.
  int clockArc(odb::dbITerm* output, odb::dbITerm*& input);
  // Modeled clock arrival at `pin`, an input of a cell on the clock network,
  // over the nets above it as placed.
  double clockArrival(odb::dbITerm* pin, int depth);
  // The trees behind `pin`, an input of a cell on the clock network.
  void buildersBehind(odb::dbITerm* pin,
                      std::vector<DelayBalancedTreeBuilder*>& behind,
                      int depth);
  // Connects what the driver of a delay-balanced tree drives, with the
  // buffers to the net's ports and from the clock's port.
  void connectRootLoads(TreeBuilder* builder);

  sta::dbSta* openSta_ = nullptr;
  sta::dbNetwork* network_ = nullptr;
  utl::Logger* logger_ = nullptr;
  CtsOptions* options_ = nullptr;
  std::unique_ptr<TechChar> techChar_;
  rsz::Resizer* resizer_ = nullptr;
  est::EstimateParasitics* estimate_parasitics_ = nullptr;
  std::vector<std::unique_ptr<TreeBuilder>> builders_;
  std::unique_ptr<ClockDelayModel> delay_model_;
  odb::PtrMap<odb::dbNet, DelayBalancedTreeBuilder*> delay_builders_;
  odb::PtrSet<odb::dbNet> staClockNets_;
  odb::PtrSet<odb::dbNet> visitedClockNets_;
  odb::PtrMap<odb::dbInst, ClockInst*> inst2clkbuf_;
  std::map<ClockInst*, ClockSubNet*> driver2subnet_;
  odb::PtrMap<odb::dbNet, TreeBuilder*> net2builder_;

  // ---- clock gate sinks ----
  odb::PtrSet<odb::dbInst> clockGateSinks_;
  odb::PtrSet<odb::dbNet> clockRootNets_;
  int splitGateCount_ = 0;
  int splitGateCloneCount_ = 0;

  // db vars
  odb::dbDatabase* db_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  unsigned numberOfClocks_ = 0;
  unsigned numClkNets_ = 0;
  unsigned numFixedNets_ = 0;
  unsigned dummyLoadIndex_ = 0;

  // root buffer and sink bufer candidates
  std::vector<std::string> rootBuffers_;
  std::vector<std::string> sinkBuffers_;

  // register tree root buffer indices
  unsigned regTreeRootBufIndex_ = 0;
  // index for delay buffer added for latency adjustment
  unsigned delayBufIndex_ = 0;
};

}  // namespace cts

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "cts/TritonCTS.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Clock.h"
#include "ClockDelayModel.h"
#include "CtsOptions.h"
#include "HTreeBuilder.h"
#include "LatencyBalancer.h"
#include "LevelBuffering.h"
#include "TechChar.h"
#include "TreeBuilder.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "fmt/format.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PathEnd.hh"
#include "sta/PatternMatch.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/Transition.hh"
#include "stt/SteinerTreeBuilder.h"
#include "utl/Logger.h"
#include "utl/timer.h"

namespace cts {

using utl::CTS;

TritonCTS::TritonCTS(utl::Logger* logger,
                     odb::dbDatabase* db,
                     sta::dbNetwork* network,
                     sta::dbSta* sta,
                     stt::SteinerTreeBuilder* st_builder,
                     rsz::Resizer* resizer,
                     est::EstimateParasitics* estimate_parasitics)
{
  logger_ = logger;
  db_ = db;
  network_ = network;
  openSta_ = sta;
  resizer_ = resizer;
  estimate_parasitics_ = estimate_parasitics;

  options_ = new CtsOptions(logger_, st_builder);
}

TritonCTS::~TritonCTS()
{
  delete options_;
}

void TritonCTS::runTritonCts()
{
  utl::Timer timer;
  odb::dbChip* chip = db_->getChip();
  odb::dbBlock* block = chip->getBlock();
  options_->addOwner(block);

  setupCharacterization();
  findClockRoots();
  populateTritonCTS();
  if (builders_.empty()) {
    logger_->warn(CTS, 82, "No valid clock nets in the design.");
  } else {
    if (!options_->isModelBuffering()) {
      // Walks the LUT, which model mode does not build.
      checkCharacterization();
    }
    buildClockTrees();
    writeDataToDb();
    setAllClocksPropagated();
    if (options_->getRepairClockNets()) {
      repairClockNets();
    }
    balanceMacroRegisterLatencies();
  }

  // reset
  techChar_.reset();
  builders_.clear();
  staClockNets_.clear();
  visitedClockNets_.clear();
  inst2clkbuf_.clear();
  driver2subnet_.clear();
  numberOfClocks_ = 0;
  numClkNets_ = 0;
  numFixedNets_ = 0;
  dummyLoadIndex_ = 0;
  rootBuffers_.clear();
  sinkBuffers_.clear();
  regTreeRootBufIndex_ = 0;
  delayBufIndex_ = 0;
  clockGateSinks_.clear();
  clockRootNets_.clear();
  options_->setMaxWl(0);
  options_->removeOwner();
  logger_->info(CTS, 500, "Runtime: {:.2f}s", timer.elapsed());
}

TreeBuilder* TritonCTS::addBuilder(CtsOptions* options,
                                   Clock& net,
                                   odb::dbNet* topInputNet,
                                   TreeBuilder* parent,
                                   utl::Logger* logger,
                                   odb::dbDatabase* db)
{
  markClockGateSinks(net);
  auto builder
      = std::make_unique<HTreeBuilder>(options, net, parent, logger, db);

  builder->setTopInputNet(topInputNet);
  builders_.emplace_back(std::move(builder));
  return builders_.back().get();
}

int TritonCTS::getBufferFanoutLimit(const std::string& bufferName)
{
  int fanout = std::numeric_limits<int>::max();
  float tempFanout;
  bool existMaxFanout;

  // Get the tightest limit for the design across all modes.
  sta::Cell* top_cell = network_->cell(network_->topInstance());
  for (sta::Mode* mode : openSta_->modes()) {
    mode->sdc()->fanoutLimit(
        top_cell, sta::MinMax::max(), tempFanout, existMaxFanout);
    if (existMaxFanout) {
      fanout = std::min(fanout, (int) tempFanout);
    }
  }

  odb::dbMaster* bufferMaster = db_->findMaster(bufferName.c_str());
  sta::Cell* bufferCell = network_->dbToSta(bufferMaster);
  sta::Port* buffer_port = nullptr;
  for (odb::dbMTerm* mterm : bufferMaster->getMTerms()) {
    odb::dbSigType sig_type = mterm->getSigType();
    if (sig_type == odb::dbSigType::GROUND
        || sig_type == odb::dbSigType::POWER) {
      continue;
    }
    odb::dbIoType io_type = mterm->getIoType();
    if (io_type == odb::dbIoType::OUTPUT) {
      buffer_port = network_->dbToSta(mterm);
      break;
    }
  }
  if (buffer_port == nullptr) {
    return fanout == std::numeric_limits<int>::max() ? 0 : fanout;
  }

  // Get the tightest limit for the buffer across all modes.
  for (sta::Mode* mode : openSta_->modes()) {
    sta::Sdc* sdc = mode->sdc();

    sdc->fanoutLimit(
        buffer_port, sta::MinMax::max(), tempFanout, existMaxFanout);
    if (existMaxFanout) {
      fanout = std::min(fanout, (int) tempFanout);
    }

    sdc->fanoutLimit(
        bufferCell, sta::MinMax::max(), tempFanout, existMaxFanout);
    if (existMaxFanout) {
      fanout = std::min(fanout, (int) tempFanout);
    }
  }

  // Get the tightest limit from liberty, falling back to the library default.
  sta::LibertyPort* port = network_->libertyPort(buffer_port);
  port->fanoutLimit(sta::MinMax::max(), tempFanout, existMaxFanout);
  if (existMaxFanout) {
    fanout = std::min(fanout, (int) tempFanout);
  } else {
    port->libertyLibrary()->defaultMaxFanout(tempFanout, existMaxFanout);
    if (existMaxFanout) {
      fanout = std::min(fanout, (int) tempFanout);
    }
  }
  return fanout == std::numeric_limits<int>::max() ? 0 : fanout;
}

void TritonCTS::setupCharacterization()
{
  // Check if CTS library is valid
  if (options_->isCtsLibrarySet()) {
    sta::Library* lib = network_->findLibrary(options_->getCtsLibrary());
    if (lib == nullptr) {
      logger_->error(CTS,
                     209,
                     "Library {} cannot be found because it is not "
                     "loaded or name is incorrect",
                     options_->getCtsLibrary());
    } else {
      logger_->info(CTS,
                    210,
                    "Clock buffers will be chosen from library {}",
                    options_->getCtsLibrary());
    }
  }

  block_ = db_->getChip()->getBlock();
  options_->setDbUnits(block_->getDbUnitsPerMicron());

  openSta_->checkFanoutPreamble();
  // Finalize root/sink buffers
  std::string rootBuffer = selectRootBuffer(rootBuffers_);
  options_->setRootBuffer(rootBuffer);
  std::string sinkBuffer = selectSinkBuffer(sinkBuffers_);
  options_->setSinkBuffer(sinkBuffer);

  int sinkMaxFanout = getBufferFanoutLimit(sinkBuffer);
  int rootMaxFanout = getBufferFanoutLimit(rootBuffer);

  if (rootMaxFanout && (options_->getNumMaxLeafSinks() > rootMaxFanout)) {
    options_->setMaxFanout(rootMaxFanout);
  }

  if (sinkMaxFanout) {
    options_->limitSinkClusteringSizes(sinkMaxFanout);
    if (sinkMaxFanout < options_->getMaxFanout()) {
      options_->setMaxFanout(sinkMaxFanout);
    }
  }

  double maxWlMicrons
      = resizer_->findMaxWireLength(/* don't issue error */ false) * 1e+6;
  if (maxWlMicrons > 0) {
    options_->setMaxWl(block_->micronsToDbu(maxWlMicrons));
  }

  // A new characteriztion is always created.
  techChar_ = std::make_unique<TechChar>(options_,
                                         db_,
                                         openSta_,
                                         resizer_,
                                         estimate_parasitics_,
                                         network_,
                                         logger_);
  if (options_->isModelBuffering()) {
    // Model mode does not use the characterization table.
    techChar_->createGeometryOnly();
  } else {
    techChar_->create();
  }

  // Also resets metrics everytime the setup is done
  options_->setNumSinks(0);
  options_->setNumBuffersInserted(0);
  options_->setNumClockRoots(0);
  options_->setNumClockSubnets(0);
}

void TritonCTS::checkCharacterization()
{
  std::unordered_set<std::string> visitedMasters;
  techChar_->forEachWireSegment([&](unsigned idx, const WireSegment& wireSeg) {
    for (int buf = 0; buf < wireSeg.getNumBuffers(); ++buf) {
      const std::string& master = wireSeg.getBufferMaster(buf);
      if (!visitedMasters.contains(master)) {
        if (masterExists(master)) {
          visitedMasters.insert(master);
        } else {
          logger_->error(CTS, 81, "Buffer {} is not in the loaded DB.", master);
        }
      }
    }
  });

  logger_->info(CTS,
                97,
                "Characterization used {} buffer(s) types.",
                visitedMasters.size());
}

// Sink clustering settings from set_cts_config
struct TritonCTS::ClusteringContext
{
  std::unique_ptr<CtsOptions> options;
  std::unique_ptr<TechChar> techChar;
  std::unordered_set<odb::dbMaster*> bufferMasters;
};

bool TritonCTS::setupSinkClustering(ClusteringContext& ctx)
{
  std::vector<std::string> buffers = options_->getBufferList();
  bool inferred = options_->isBufferListInferred();
  if (buffers.empty()) {
    inferBufferList(buffers);
    if (buffers.empty()) {
      return false;
    }
    inferred = true;
  }
  auto findBuffer = [this](const std::string& name) -> odb::dbMaster* {
    odb::dbMaster* master = db_->findMaster(name.c_str());
    if (master == nullptr
        || network_->libertyCell(network_->dbToSta(master)) == nullptr) {
      return nullptr;
    }
    return master;
  };
  for (const std::string& name : buffers) {
    odb::dbMaster* master = findBuffer(name);
    if (master == nullptr) {
      return false;
    }
    ctx.bufferMasters.insert(master);
  }
  std::vector<std::string> roots
      = rootBuffers_.empty() ? buffers : rootBuffers_;
  std::vector<std::string> sinks
      = sinkBuffers_.empty() ? buffers : sinkBuffers_;
  const std::string rootBuffer = selectRootBuffer(roots);
  const std::string sinkBuffer = selectSinkBuffer(sinks);
  odb::dbMaster* rootMaster = findBuffer(rootBuffer);
  if (rootMaster == nullptr || findBuffer(sinkBuffer) == nullptr) {
    return false;
  }
  ctx.bufferMasters.insert(rootMaster);

  // computeInsertionDelay reads block_ before runTritonCts sets it.
  block_ = db_->getChip()->getBlock();
  const int dbUnits = block_->getDbUnitsPerMicron();
  ctx.options
      = std::make_unique<CtsOptions>(logger_, options_->getSttBuilder());
  CtsOptions& options = *ctx.options;
  options.setDbUnits(dbUnits);
  options.setBufferListInferred(inferred);
  options.setRootBuffer(rootBuffer);
  options.setSinkBuffer(sinkBuffer);
  if (options_->isSinkClusteringSizeSet()) {
    options.setSinkClusteringSize(options_->getSinkClusteringSize());
  }
  if (const int sinkMaxFanout = getBufferFanoutLimit(sinkBuffer)) {
    options.limitSinkClusteringSizes(sinkMaxFanout);
  }
  if (options_->isMaxDiameterSet()) {
    options.setMaxDiameter(options_->getMaxDiameter());
  }
  options.setMaxCharSlew(options_->getMaxCharSlew());
  options.setMaxCharCap(options_->getMaxCharCap());
  options.setSinkBufferInputCap(options_->getSinkBufferInputCap());

  ctx.techChar = std::make_unique<TechChar>(&options,
                                            db_,
                                            openSta_,
                                            resizer_,
                                            estimate_parasitics_,
                                            network_,
                                            logger_);
  ctx.techChar->initClockLayerResCap(dbUnits);
  ctx.techChar->trimSortBufferList(buffers);
  if (!ctx.techChar->initCharBuffer(buffers).empty()) {
    return false;
  }
  ctx.techChar->initSinkBufferInputCap();
  return ctx.techChar->getLengthUnit() > 0;
}

std::vector<std::vector<odb::dbITerm*>> TritonCTS::predictSinkClusters(
    const std::vector<odb::dbNet*>& nets)
{
  std::vector<std::vector<odb::dbITerm*>> clusters;
  ClusteringContext ctx;
  if (!setupSinkClustering(ctx)) {
    return clusters;
  }
  // As splitClockGatesToClusters, without cloning: each part of a clock gate
  // sink is a leaf net of its own, and the gate a sink of its parent tree.
  odb::PtrSet<odb::dbNet> gateNets;
  for (odb::dbNet* net : nets) {
    if (!options_->getSinkClustering() || isFrozenClockNet(net)) {
      continue;
    }
    for (odb::dbITerm* iterm : net->getITerms()) {
      if (!iterm->isInputSignal() || isSink(iterm)) {
        continue;
      }
      ClockPins clockPins = registerClockPins(iterm);
      if (clockPins.empty()) {
        continue;
      }
      const std::vector<ClockPinPart> parts
          = partitionClockPins(clockPins, *ctx.options);
      if (parts.empty()) {
        continue;
      }
      odb::dbInst* gate = iterm->getInst();
      odb::dbITerm* out = gate->getFirstOutput();
      clockGateSinks_.insert(gate);
      gateNets.insert(out->getNet());
      for (const ClockPinPart& part : parts) {
        std::vector<odb::dbITerm*>& pins = clusters.emplace_back();
        pins.push_back(out);
        for (size_t i = part.begin; i < part.end; i++) {
          pins.push_back(clockPins[i].second);
        }
      }
    }
  }
  const std::vector<odb::dbNet*> skipNets = options_->getSkipNets();
  for (odb::dbNet* net : nets) {
    if (!net->isSpecial() && !gateNets.contains(net)
        && std::ranges::find(skipNets, net) == skipNets.end()) {
      predictSinkClusters(net, ctx, clusters);
    }
  }
  clockGateSinks_.clear();
  return clusters;
}

void TritonCTS::markClockGateSinks(Clock& clockNet)
{
  clockNet.forEachSink([this](ClockInst& sink) {
    odb::dbITerm* pin = sink.getDbInputPin();
    if (pin && clockGateSinks_.contains(pin->getInst())) {
      sink.setClockGateSink();
    }
  });
}

void TritonCTS::predictSinkClusters(
    odb::dbNet* net,
    const ClusteringContext& ctx,
    std::vector<std::vector<odb::dbITerm*>>& clusters)
{
  Clock clockNet(net->getConstName(), "", "", 0, 0);
  std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>> macroSinks;
  std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>> registerSinks;
  if (!separateMacroRegSinks(
          net, clockNet, ctx.bufferMasters, registerSinks, macroSinks)) {
    return;
  }
  if (needsSeparateTrees(macroSinks, registerSinks)) {
    for (const auto& [inst, mterm] : registerSinks) {
      addClockSink(clockNet, inst->getITerm(mterm));
    }
  } else {
    addNetSinks(clockNet, net);
  }
  markClockGateSinks(clockNet);

  HTreeBuilder tree(ctx.options.get(), clockNet, nullptr, logger_, db_);
  tree.setTechChar(*ctx.techChar);
  for (const std::vector<const ClockInst*>& cluster :
       tree.predictSinkClusters()) {
    std::vector<odb::dbITerm*>& pins = clusters.emplace_back();
    for (const ClockInst* sink : cluster) {
      pins.push_back(sink->getDbInputPin());
    }
  }
}

void TritonCTS::findClockRoots()
{
  if (!options_->getClockNets().empty()) {
    logger_->info(CTS,
                  1,
                  "Running TritonCTS with user-specified clock roots: {}.",
                  options_->getClockNets());
  }
}

void TritonCTS::buildClockTrees()
{
  // One delay model and candidate list shared by all trees.
  std::unique_ptr<ClockDelayModel> model;
  std::unique_ptr<LevelBuffering> buffering;
  if (options_->isModelBuffering()) {
    // -tree_buf, when set, is the only candidate.
    std::vector<std::string> names = options_->getBufferList();
    if (!options_->getTreeBuffer().empty()) {
      names = {options_->getTreeBuffer()};
    }
    std::vector<sta::LibertyCell*> buffers;
    for (const std::string& name : names) {
      sta::LibertyCell* cell = network_->findLibertyCell(name);
      if (cell != nullptr && cell->isBuffer()) {
        buffers.push_back(cell);
      }
    }
    if (buffers.empty()) {
      logger_->error(CTS, 547, "No usable clock buffers for -buffering model.");
    }
    model = std::make_unique<ClockDelayModel>(
        resizer_, openSta_, estimate_parasitics_, logger_);
    buffering = std::make_unique<LevelBuffering>(model.get(), buffers);
    logger_->info(CTS,
                  548,
                  "Load-driven level buffering enabled with {} candidate "
                  "buffer(s).",
                  buffers.size());
  }

  for (auto& builder : builders_) {
    builder->setTechChar(*techChar_);
    builder->setDb(db_);
    builder->setLogger(logger_);
    builder->setLevelBuffering(buffering.get());
    builder->initBlockages();
    builder->run();
  }
}

void TritonCTS::initOneClockTree(odb::dbNet* driverNet,
                                 odb::dbNet* clkInputNet,
                                 const std::string& sdcClockName,
                                 TreeBuilder* parent)
{
  TreeBuilder* clockBuilder = nullptr;
  std::vector<odb::dbNet*> skipNets = options_->getSkipNets();
  if (driverNet->isSpecial()) {
    logger_->info(
        CTS, 116, "Special net \"{}\" skipped.", driverNet->getName());
  } else if (std::ranges::find(skipNets, driverNet) != skipNets.end()) {
    logger_->warn(CTS,
                  44,
                  "Skipping net {}, specified by the user...",
                  driverNet->getName());
  } else {
    clockBuilder = initClock(driverNet, clkInputNet, sdcClockName, parent);
  }
  if (clockBuilder != nullptr && net2builder_[clkInputNet] == nullptr) {
    net2builder_[clkInputNet] = clockBuilder;
  }
  // Treat gated clocks as separate clock trees
  // TODO: include sinks from gated clocks together with other sinks and build
  // one clock tree
  visitedClockNets_.insert(driverNet);
  odb::dbITerm* driver = driverNet->getFirstOutput();
  odb::dbSet<odb::dbITerm> iterms = driverNet->getITerms();
  for (odb::dbITerm* iterm : iterms) {
    if (iterm != driver && iterm->isInputSignal()) {
      if (!isSink(iterm) && !clockGateSinks_.contains(iterm->getInst())) {
        odb::dbITerm* outputPin = getSingleOutput(iterm->getInst(), iterm);
        if (outputPin && outputPin->getNet()) {
          odb::dbNet* outputNet = outputPin->getNet();
          if (visitedClockNets_.find(outputNet) == visitedClockNets_.end()) {
            bool isLeafPin = false;
            sta::Pin* staPin = network_->dbToSta(outputPin);
            for (sta::Mode* mode : openSta_->modes()) {
              if (mode->sdc()->isLeafPinClock(staPin)) {
                isLeafPin = true;
                break;
              }
            }
            if (isLeafPin) {
              continue;
            }
            if (clockBuilder == nullptr
                && net2builder_[clkInputNet] != nullptr) {
              initOneClockTree(outputNet,
                               clkInputNet,
                               sdcClockName,
                               net2builder_[clkInputNet]);
            } else {
              initOneClockTree(
                  outputNet, clkInputNet, sdcClockName, clockBuilder);
            }
          }
        }
      }
    }
  }
}

void TritonCTS::countSinksPostDbWrite(
    TreeBuilder* builder,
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
    std::unordered_set<odb::dbNet*>& visitedNets)
{
  if (net->getSigType() != odb::dbSigType::CLOCK) {
    logger_->error(CTS,
                   369,
                   "Unexpected data net '{}' found during clock tree traversal",
                   net->getName());
  }
  if (!visitedNets.insert(net).second) {
    return;  // cycle detected: this net was already visited on this path
  }
  odb::dbSet<odb::dbITerm> iterms = net->getITerms();
  int driverX = 0;
  int driverY = 0;
  for (odb::dbITerm* iterm : iterms) {
    if (iterm->getIoType() != odb::dbIoType::INPUT) {
      iterm->getAvgXY(&driverX, &driverY);
      break;
    }
  }
  odb::dbSet<odb::dbBTerm> bterms = net->getBTerms();
  for (odb::dbBTerm* bterm : bterms) {
    if (bterm->getIoType() == odb::dbIoType::INPUT) {
      for (odb::dbBPin* pin : bterm->getBPins()) {
        odb::dbPlacementStatus status = pin->getPlacementStatus();
        if (status == odb::dbPlacementStatus::NONE
            || status == odb::dbPlacementStatus::UNPLACED) {
          continue;
        }
        for (odb::dbBox* box : pin->getBoxes()) {
          if (box) {
            driverX = box->xMin();
            driverY = box->yMin();
            break;
          }
        }
        break;
      }
    }
  }
  for (odb::dbITerm* iterm : iterms) {
    if (iterm->getIoType() == odb::dbIoType::INPUT) {
      std::string name = iterm->getInst()->getName();
      int receiverX, receiverY;
      iterm->getAvgXY(&receiverX, &receiverY);
      unsigned dist = abs(driverX - receiverX) + abs(driverY - receiverY);
      odb::dbInst* inst = iterm->getInst();
      bool terminate = fullTree
                           ? (sinks.find(iterm) != sinks.end())
                           : !builder->isAnyTreeBuffer(getClockFromInst(inst));
      bool trueSink = true;

      // Macro tree top net also drives the register tree top buffer,
      // avoid the recursion going into the register tree.
      if (builder->getTreeType() != TreeType::RegisterTree) {
        if (!depth && builder->getTopBufferName() != inst->getName()) {
          terminate = true;
          trueSink = false;
        }
      }

      odb::dbITerm* outputPin = iterm->getInst()->getFirstOutput();
      if (outputPin && outputPin->getNet() == net) {
        // Skip feedback loop.  When input pin and output pin are
        // connected to the same net this can lead to infinite recursion. For
        // example, some designs have Q pin connected to SI pin.
        terminate = true;
        trueSink = false;
      }

      if (!terminate) {
        // ignore dummy buffer and inverters added to balance loads
        if (outputPin && outputPin->getNet() != nullptr) {
          countSinksPostDbWrite(builder,
                                outputPin->getNet(),
                                sinks_cnt,
                                leafSinks,
                                (currWireLength + dist),
                                sinkWireLength,
                                minDepth,
                                maxDepth,
                                depth + 1,
                                fullTree,
                                sinks,
                                dummies,
                                visitedNets);
        } else {
          std::string cellType = "Complex cell";
          odb::dbInst* inst = iterm->getInst();
          sta::Cell* masterCell = network_->dbToSta(inst->getMaster());
          if (masterCell) {
            sta::LibertyCell* libCell = network_->libertyCell(masterCell);
            if (libCell) {
              if (libCell->isInverter()) {
                cellType = "Inverter";
              } else if (libCell->isBuffer()) {
                cellType = "Buffer";
              }
            }
          }

          if (dummies.find(inst) == dummies.end()) {
            logger_->info(CTS,
                          121,
                          "{} '{}' has unconnected output pin.",
                          cellType,
                          name);
          }
        }
        if (builder->isLeafBuffer(getClockFromInst(iterm->getInst()))) {
          leafSinks++;
        }
      } else if (trueSink) {
        sinks_cnt++;
        double currSinkWl
            = (dist + currWireLength) / double(options_->getDbUnits());
        sinkWireLength += currSinkWl;
        maxDepth = std::max(depth, maxDepth);
        if ((minDepth > 0 && depth < minDepth) || (minDepth == 0)) {
          minDepth = depth;
        }
      }
    }
  }  // ignoring block pins/feedthrus
}

ClockInst* TritonCTS::getClockFromInst(odb::dbInst* inst)
{
  auto it = inst2clkbuf_.find(inst);
  return it != inst2clkbuf_.end() ? it->second : nullptr;
}

void TritonCTS::writeDataToDb()
{
  odb::PtrSet<odb::dbNet> clkLeafNets;
  std::unordered_set<odb::dbInst*> clkDummies;

  for (auto& builder : builders_) {
    writeClockNetsToDb(builder.get(), clkLeafNets);
    if (options_->dummyLoadEnabled()) {
      int nDummies = writeDummyLoadsToDb(builder->getClock(), clkDummies);
      builder->setNDummies(nDummies);
    }
  }

  // NDRs are applied only after every tree has been written to the db, so
  // that clock tree levels can be numbered across tree builder boundaries.
  if (options_->getApplyNdr() != CtsOptions::NdrStrategy::NONE) {
    writeClockNDRsToDb();
  }

  for (auto& builder : builders_) {
    odb::dbNet* topClockNet = builder->getClock().getNetObj();
    unsigned sinkCount = 0;
    unsigned leafSinks = 0;
    double allSinkDistance = 0.0;
    int minDepth = 0;
    int maxDepth = 0;
    bool reportFullTree
        = !builder->getParent() && !builder->getChildren().empty();

    std::unordered_set<odb::dbITerm*> sinks;
    builder->getClock().forEachSink([&sinks](const ClockInst& inst) {
      sinks.insert(inst.getDbInputPin());
    });
    if (sinks.size() < 2) {
      logger_->info(
          CTS, 124, "Clock net \"{}\"", builder->getClock().getName());
      logger_->info(CTS, 125, " Sinks {}", sinks.size());
    } else {
      std::unordered_set<odb::dbNet*> visitedNets;
      countSinksPostDbWrite(builder.get(),
                            topClockNet,
                            sinkCount,
                            leafSinks,
                            0,
                            allSinkDistance,
                            minDepth,
                            maxDepth,
                            0,
                            reportFullTree,
                            sinks,
                            clkDummies,
                            visitedNets);
      logger_->info(CTS, 98, "Clock net \"{}\"", builder->getClock().getName());
      logger_->info(CTS, 99, " Sinks {}", sinkCount);
      logger_->info(CTS, 100, " Leaf buffers {}", leafSinks);
      if (sinkCount > 0) {
        double avgWL = allSinkDistance / sinkCount;
        logger_->info(CTS, 101, " Average sink wire length {:.2f} um", avgWL);
      }
      logger_->info(CTS, 102, " Path depth {} - {}", minDepth, maxDepth);
      if (options_->dummyLoadEnabled()) {
        logger_->info(
            CTS, 207, " Dummy loads inserted {}", builder->getNDummies());
      }
    }
  }
}

void TritonCTS::forEachBuilder(
    const std::function<void(const TreeBuilder*)>& func) const
{
  for (const auto& builder : builders_) {
    func(builder.get());
  }
}

void TritonCTS::reportCtsMetrics()
{
  std::string filename = options_->getMetricsFile();

  if (!filename.empty()) {
    std::ofstream file(filename.c_str());

    if (!file.is_open()) {
      logger_->error(
          CTS, 87, "Could not open output metric file {}.", filename.c_str());
    }

    file << "Total number of Clock Roots: " << options_->getNumClockRoots()
         << ".\n";
    file << "Total number of Buffers Inserted: "
         << options_->getNumBuffersInserted() << ".\n";
    file << "Total number of Clock Subnets: " << options_->getNumClockSubnets()
         << ".\n";
    file << "Total number of Sinks: " << options_->getNumSinks() << ".\n";

    file << "Buffers used:\n";
    for (const auto& [master, count] : options_->getBufferCount()) {
      file << "  " << master->getName() << ": " << count << "\n";
    }
    if (!options_->getDummyCount().empty()) {
      file << "Dummys used:\n";
      for (const auto& [master, count] : options_->getDummyCount()) {
        file << "  " << master->getName() << ": " << count << "\n";
      }
    }
    file.close();

  } else {
    logger_->report("Total number of Clock Roots: {}.",
                    options_->getNumClockRoots());
    logger_->report("Total number of Buffers Inserted: {}.",
                    options_->getNumBuffersInserted());
    logger_->report("Total number of Clock Subnets: {}.",
                    options_->getNumClockSubnets());
    logger_->report("Total number of Sinks: {}.", options_->getNumSinks());

    logger_->report("Cells used:");
    for (const auto& [master, count] : options_->getBufferCount()) {
      logger_->report("  {}: {}", master->getName(), count);
    }
    if (!options_->getDummyCount().empty()) {
      logger_->report("Dummys used:");
      for (const auto& [master, count] : options_->getDummyCount()) {
        logger_->report("  {}: {}", master->getName(), count);
      }
    }
  }
}

int TritonCTS::setClockNets(const char* names)
{
  odb::dbChip* chip = db_->getChip();
  odb::dbBlock* block = chip->getBlock();

  options_->setClockNets(names);
  std::stringstream ss(names);
  std::istream_iterator<std::string> begin(ss);
  std::istream_iterator<std::string> end;
  std::vector<std::string> nets(begin, end);

  std::vector<odb::dbNet*> netObjects;

  for (const std::string& name : nets) {
    odb::dbNet* net = block->findNet(name.c_str());
    bool netFound = false;
    if (net != nullptr) {
      // Since a set is unique, only the nets not found by dbSta are added.
      netObjects.push_back(net);
      netFound = true;
    } else {
      // User input was a pin, transform it into an iterm if possible
      odb::dbITerm* iterm = block->findITerm(name.c_str());
      if (iterm != nullptr) {
        net = iterm->getNet();
        if (net != nullptr) {
          // Since a set is unique, only the nets not found by dbSta are added.
          netObjects.push_back(net);
          netFound = true;
        }
      }
    }
    if (!netFound) {
      return 1;
    }
  }
  options_->setClockNetsObjs(netObjects);
  return 0;
}

void TritonCTS::setBufferList(const char* buffers)
{
  // Put the buffer list into a string vector
  std::stringstream ss(buffers);
  std::istream_iterator<std::string> begin(ss);
  std::istream_iterator<std::string> end;
  std::vector<std::string> bufferList(begin, end);
  // If the vector is empty, then the buffers are inferred
  if (bufferList.empty()) {
    inferBufferList(bufferList);
    options_->setBufferListInferred(true);
  } else {
    // Iterate the user-defined buffer list
    std::vector<sta::LibertyCell*> selected_buffers;
    for (const std::string& buffer : bufferList) {
      odb::dbMaster* buffer_master = db_->findMaster(buffer.c_str());
      if (buffer_master == nullptr) {
        logger_->error(
            CTS, 126, "No physical master cell found for buffer {}.", buffer);
      } else {
        // Get the buffer and add to the vector
        sta::Cell* master_cell = network_->dbToSta(buffer_master);
        if (master_cell) {
          sta::LibertyCell* lib_cell = network_->libertyCell(master_cell);
          selected_buffers.push_back(lib_cell);
        }
      }
    }
    // Add found buffer to RSZ
    resizer_->setClockBuffersList(selected_buffers);
  }
  options_->setBufferList(bufferList);
}

void TritonCTS::inferBufferList(std::vector<std::string>& buffers)
{
  const char* lib_name
      = options_->isCtsLibrarySet() ? options_->getCtsLibrary() : nullptr;
  resizer_->inferClockBufferList(lib_name, buffers);
}

std::string TritonCTS::getRootBufferToString()
{
  std::ostringstream buffer_names;
  for (const auto& buf : rootBuffers_) {
    buffer_names << buf << " ";
  }
  return buffer_names.str();
}

void TritonCTS::setRootBuffer(const char* buffers)
{
  std::stringstream ss(buffers);
  std::istream_iterator<std::string> begin(ss);
  std::istream_iterator<std::string> end;
  std::vector<std::string> bufferList(begin, end);
  for (const std::string& buffer : bufferList) {
    if (db_->findMaster(buffer.c_str()) == nullptr) {
      logger_->error(
          CTS, 127, "No physical master cell found for buffer {}.", buffer);
    }
  }
  rootBuffers_ = std::move(bufferList);
}

std::string TritonCTS::selectRootBuffer(std::vector<std::string>& buffers)
{
  // if -root_buf is not specified, choose from the buffer list
  if (buffers.empty()) {
    buffers = options_->getBufferList();
  }

  if (buffers.size() == 1) {
    return buffers.front();
  }

  options_->setRootBufferInferred(true);
  // estimate wire cap for root buffer
  // assume sink buffer needs to drive clk buffers at two far ends of chip
  // at midpoint
  //
  //  --------------
  //  |      .     |
  //  |   ===x===  |
  //  |      .     |
  //  --------------
  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::Rect coreArea = block->getCoreArea();
  float sinkWireLength
      = static_cast<float>(std::max(coreArea.dx(), coreArea.dy()))
        / block->getDbUnitsPerMicron();
  sta::Scene* corner = openSta_->cmdScene();
  float rootWireCap = estimate_parasitics_->wireSignalCapacitance(corner) * 1e-6
                      * sinkWireLength / 2.0;
  constexpr double kRootBufferMaxCapDerate = 0.01;
  return selectBestMaxCapBuffer(
      buffers,
      rootWireCap,
      kRootBufferMaxCapDerate * options_->getSinkBufferMaxCapDerate(),
      std::numeric_limits<double>::infinity());
}

void TritonCTS::setSinkBuffer(const char* buffers)
{
  std::stringstream ss(buffers);
  std::istream_iterator<std::string> begin(ss);
  std::istream_iterator<std::string> end;
  std::vector<std::string> bufferList(begin, end);
  sinkBuffers_ = std::move(bufferList);
}

namespace {

sta::LibertyCell* maxSceneCell(sta::LibertyCell* cell, sta::Scene* corner)
{
  auto* sc = (cell && corner) ? cell->sceneCell(corner, sta::MinMax::max())
                              : nullptr;
  return sc ? sc : cell;
}

double steadyStateSlew(sta::LibertyCell* scCell,
                       sta::LibertyPort* in,
                       sta::LibertyPort* out,
                       const sta::Pvt* pvt,
                       double loadCap)
{
  if (!scCell || !in || !out) {
    return std::numeric_limits<double>::infinity();
  }
  std::array<double, sta::RiseFall::index_count> slew{0.0, 0.0};
  bool foundArc = false;
  for (int iter = 0; iter < 3; ++iter) {
    std::array<double, sta::RiseFall::index_count> nextSlew{0.0, 0.0};
    for (sta::TimingArcSet* arcSet : scCell->timingArcSets(in, out)) {
      for (sta::TimingArc* arc : arcSet->arcs()) {
        auto* model = dynamic_cast<sta::GateTimingModel*>(arc->model());
        const sta::RiseFall* inRf = arc->fromEdge()->asRiseFall();
        const sta::RiseFall* outRf = arc->toEdge()->asRiseFall();
        if (!model || !inRf || !outRf) {
          continue;
        }
        float arcDelay = 0.0, arcSlew = 0.0;
        model->gateDelay(pvt, slew[inRf->index()], loadCap, arcDelay, arcSlew);
        nextSlew[outRf->index()]
            = std::max<double>(nextSlew[outRf->index()], arcSlew);
        foundArc = true;
      }
    }
    slew = nextSlew;
  }
  return foundArc ? std::max(slew[0], slew[1])
                  : std::numeric_limits<double>::infinity();
}

}  // namespace

double TritonCTS::estimateSinkClusterCap(odb::dbBlock* block) const
{
  const odb::Rect coreArea = block->getCoreArea();
  const double dbuPerUm = block->getDbUnitsPerMicron();
  const double chipSpanUm
      = static_cast<double>(std::max(coreArea.dx(), coreArea.dy())) / dbuPerUm;
  sta::Scene* corner = openSta_->cmdScene();

  std::unordered_map<odb::dbMaster*, std::pair<odb::dbMTerm*, double>> clkPins;
  std::vector<odb::Rect> macroBoxes;
  odb::Rect sinksBbox;
  sinksBbox.mergeInit();
  double totalPinCap = 0.0;
  unsigned numSinks = 0, numPlacedSinks = 0;
  for (odb::dbInst* inst : block->getInsts()) {
    if (inst->isBlock()) {
      if (inst->isPlaced()) {
        macroBoxes.push_back(inst->getBBox()->getBox());
      }
      continue;
    }
    odb::dbMaster* master = inst->getMaster();
    auto [it, inserted] = clkPins.try_emplace(master, nullptr, 0.0);
    if (inserted) {
      sta::LibertyCell* cell = maxSceneCell(
          network_->libertyCell(network_->dbToSta(master)), corner);
      if (cell && !cell->isBuffer() && !cell->isInverter()
          && !cell->isClockGate()) {
        for (odb::dbMTerm* mterm : master->getMTerms()) {
          sta::LibertyPort* port
              = mterm->getIoType() == odb::dbIoType::INPUT
                    ? cell->findLibertyPort(mterm->getConstName())
                    : nullptr;
          if (port && port->isClock()) {
            it->second = {mterm, port->capacitance()};
            break;
          }
        }
      }
    }
    const auto [mterm, pinCap] = it->second;
    if (odb::dbITerm* iterm = mterm ? inst->getITerm(mterm) : nullptr;
        iterm && iterm->getNet()) {
      totalPinCap += pinCap;
      ++numSinks;
      if (inst->isPlaced()) {
        sinksBbox.merge(inst->getLocation());
        ++numPlacedSinks;
      }
    }
  }
  const unsigned clusterSize
      = numSinks > 0 ? std::min(options_->getSinkClusteringSize(), numSinks)
                     : options_->getSinkClusteringSize();

  double clusterSpanUm = std::min(options_->getMaxDiameter(), chipSpanUm);
  if (!options_->isMaxDiameterSet() && numPlacedSinks > 0) {
    const odb::Rect region = sinksBbox.intersects(coreArea)
                                 ? sinksBbox.intersect(coreArea)
                                 : sinksBbox;
    int64_t macroArea = 0;
    for (const odb::Rect& box : macroBoxes) {
      if (box.intersects(region)) {
        macroArea += box.intersect(region).area();
      }
    }
    const double availUm2
        = static_cast<double>(std::max<int64_t>(0, region.area() - macroArea))
          / (dbuPerUm * dbuPerUm);
    if (availUm2 > 0.0) {
      const double densitySpan
          = 2.0 * std::sqrt(clusterSize * availUm2 / numPlacedSinks);
      clusterSpanUm
          = std::min(chipSpanUm, std::max(clusterSpanUm, densitySpan));
    }
  }

  double wireCap = estimate_parasitics_->wireClkCapacitance(corner);
  if (wireCap == 0.0) {
    wireCap = estimate_parasitics_->wireSignalCapacitance(corner);
  }
  const double wireLenUm
      = clusterSize >= 2
            ? std::max(1.0, 0.5 * std::sqrt(static_cast<double>(clusterSize)))
                  * clusterSpanUm
            : 0.0;
  return (numSinks > 0 ? clusterSize * (totalPinCap / numSinks) : 0.0)
         + wireCap * 1e-6 * wireLenUm;
}

double TritonCTS::findSinkTargetSlew(
    const std::vector<std::string>& buffers) const
{
  // Cap leaf clock slew at 15% of library max transition (for RC headroom) and
  // clock period when no tighter SDC clock transition limit is set.
  constexpr double kTargetSlewFraction = 0.15;
  sta::Scene* corner = openSta_->cmdScene();
  double targetSlew = options_->getMaxCharSlew() > 0.0
                          ? options_->getMaxCharSlew() * kTargetSlewFraction
                          : std::numeric_limits<double>::infinity();
  if (!std::isfinite(targetSlew)) {
    float libMaxSlew = 0.0;
    for (const std::string& name : buffers) {
      odb::dbMaster* m = db_->findMaster(name.c_str());
      sta::LibertyCell* cell = maxSceneCell(
          m ? network_->libertyCell(network_->dbToSta(m)) : nullptr, corner);
      if (!cell) {
        continue;
      }
      sta::LibertyPort *in = nullptr, *out = nullptr;
      cell->bufferPorts(in, out);
      float s = 0.0;
      bool ok = false;
      if (out) {
        out->slewLimit(sta::MinMax::max(), s, ok);
      }
      if (!ok && in) {
        in->slewLimit(sta::MinMax::max(), s, ok);
      }
      if (!ok) {
        cell->libertyLibrary()->defaultMaxSlew(s, ok);
      }
      if (ok) {
        libMaxSlew = std::max(libMaxSlew, s);
      }
    }
    if (libMaxSlew > 0.0) {
      targetSlew = libMaxSlew * kTargetSlewFraction;
    }
  }

  sta::Sdc* sdc = corner->sdc();
  float limit = 0.0;
  bool ok = false;
  sdc->slewLimit(
      network_->cell(network_->topInstance()), sta::MinMax::max(), limit, ok);
  if (ok && limit > 0.0) {
    targetSlew = std::min<double>(targetSlew, limit);
  }
  for (const sta::Clock* clk : sdc->clocks()) {
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      sdc->slewLimit(
          clk, rf, sta::PathClkOrData::clk, sta::MinMax::max(), limit, ok);
      if (ok && limit > 0.0) {
        targetSlew = std::min<double>(targetSlew, limit);
      }
    }
    if (!clk->isVirtual() && clk->period() > 0.0) {
      targetSlew = std::min(targetSlew, clk->period() * kTargetSlewFraction);
    }
  }
  return targetSlew;
}

std::string TritonCTS::selectSinkBuffer(std::vector<std::string>& buffers)
{
  // if -sink_clustering_buf is not specified, choose from the buffer list
  if (buffers.empty()) {
    buffers = options_->getBufferList();
  }
  if (buffers.size() == 1) {
    return buffers.front();
  }
  options_->setSinkBufferInferred(true);
  const double clusterCap = estimateSinkClusterCap(db_->getChip()->getBlock());
  const double targetSlew = findSinkTargetSlew(buffers);
  std::string sinkBuf = selectBestMaxCapBuffer(
      buffers, clusterCap, options_->getSinkBufferMaxCapDerate(), targetSlew);
  // clang-format off
  debugPrint(logger_, CTS, "buffering", 1, "{} has been selected as sink "
             "buffer to drive sink cluster cap of {:0.2e} (target slew {:0.2e})",
             sinkBuf, clusterCap, targetSlew);
  // clang-format on
  return sinkBuf;
}

// pick the smallest buffer that can drive total cap (and meet targetSlew when
// finite); if none qualifies, pick the one with the largest max cap
std::string TritonCTS::selectBestMaxCapBuffer(
    const std::vector<std::string>& buffers,
    double totalCap,
    double derate,
    double targetSlew)
{
  sta::Scene* corner = openSta_->cmdScene();
  const sta::Pvt* pvt = corner->sdc()->operatingConditions(sta::MinMax::max());
  const bool checkSlew = std::isfinite(targetSlew);
  std::string bestBuf, nextBestBuf;
  float bestArea = std::numeric_limits<float>::max();
  float bestCap = 0.0;

  for (const std::string& name : buffers) {
    odb::dbMaster* master = db_->findMaster(name.c_str());
    if (master == nullptr) {
      logger_->error(
          CTS, 117, "Physical master could not be found for cell '{}'", name);
    }
    sta::LibertyCell* libCell
        = network_->libertyCell(network_->dbToSta(master));
    if (libCell == nullptr) {
      logger_->error(
          CTS, 112, "Liberty cell could not be found for cell '{}'", name);
    }
    sta::LibertyCell* scCell = maxSceneCell(libCell, corner);
    sta::LibertyPort *in = nullptr, *out = nullptr;
    scCell->bufferPorts(in, out);
    float maxCap = 0.0;
    bool maxCapExists = false;
    if (out != nullptr) {
      out->capacitanceLimit(sta::MinMax::max(), maxCap, maxCapExists);
    }
    if (!maxCapExists) {
      maxCap = 0.0;
    }
    const double slew
        = checkSlew ? steadyStateSlew(scCell, in, out, pvt, totalCap) : 0.0;
    // clang-format off
    debugPrint(logger_, CTS, "buffering", 1,
               "{} has cap limit:{:0.2e}, derate:{}, slew:{:0.2e} vs. "
               "total cap:{:0.2e}", name, maxCap * derate, derate, slew,
               totalCap);
    // clang-format on
    if (maxCapExists && maxCap * derate > totalCap
        && (!checkSlew || slew <= targetSlew) && libCell->area() < bestArea) {
      bestBuf = name;
      bestArea = libCell->area();
    }
    if (maxCap > bestCap) {
      nextBestBuf = name;
      bestCap = maxCap;
    }
  }

  if (nextBestBuf.empty()) {
    logger_->error(CTS,
                   2,
                   "Characterization could not select a buffer: candidate "
                   "buffers lack max capacitance information.");
  }
  return bestBuf.empty() ? nextBestBuf : bestBuf;
}

// db functions

void TritonCTS::cloneClockGaters(odb::dbNet* clkNet,
                                 std::set<odb::Point>& occupiedPositions,
                                 std::unordered_set<odb::dbNet*>& visitedNets)
{
  if (!visitedNets.insert(clkNet).second) {
    return;  // cycle detected: this net was already visited
  }

  odb::dbITerm* driver = clkNet->getFirstOutput();
  std::vector<int> xs;
  std::vector<int> ys;
  std::map<odb::Point, std::vector<odb::dbITerm*>> point2pin;
  odb::dbSet<odb::dbITerm> iterms = clkNet->getITerms();
  for (odb::dbITerm* iterm : iterms) {
    if (iterm != driver && iterm->isInputSignal()) {
      int TestX, TestY;
      iterm->getAvgXY(&TestX, &TestY);
      xs.push_back(TestX);
      ys.push_back(TestY);
      point2pin[{TestX, TestY}].push_back(iterm);
      if (isSink(iterm)) {
        continue;
      }
      odb::dbITerm* outputPin = getSingleOutput(iterm->getInst(), iterm);
      if (!outputPin || !outputPin->getNet()) {
        continue;
      }
      odb::dbInst* icg = iterm->getInst();
      odb::dbNet* outputNet = outputPin->getNet();
      sta::Cell* masterCell = network_->dbToSta(icg->getMaster());
      sta::LibertyCell* libertyCell = network_->libertyCell(masterCell);

      if (!libertyCell) {
        continue;
      }
      // Clock tree buffers or inverters
      if (libertyCell->isInverter() || libertyCell->isBuffer()) {
        continue;
      }
      cloneClockGaters(outputNet, occupiedPositions, visitedNets);
    }
  }
  if (!driver) {
    return;
  }

  // xs is empty if the fanout is a bterm
  if (isSink(driver) || driver->getInst()->isFixed()
      || driver->getInst()->isPad() || xs.empty()) {
    return;
  }

  int drvrX, drvrY;
  driver->getAvgXY(&drvrX, &drvrY);
  point2pin[{drvrX, drvrY}].push_back(driver);
  stt::Tree ftree
      = options_->getSttBuilder()->makeSteinerTree(clkNet, xs, ys, 0);
  findLongEdges(ftree, {drvrX, drvrY}, point2pin, occupiedPositions);
}

void TritonCTS::findLongEdges(
    stt::Tree& clkSteiner,
    odb::Point driverPt,
    std::map<odb::Point, std::vector<odb::dbITerm*>>& point2pin,
    std::set<odb::Point>& occupiedPositions)
{
  const int threshold = options_->getMaxWl();
  debugPrint(
      logger_, CTS, "clock gate cloning", 1, "Threshold = {}", threshold);

  std::map<int, int> iterm2cluster;
  std::vector<std::vector<int>> clusters;
  odb::dbNet* icgNet = point2pin[driverPt][0]->getNet();
  odb::dbITerm* icgTerm = icgNet->getFirstOutput();
  std::string icgName = icgTerm->getInst()->getName();

  for (int b = 0; b < clkSteiner.branchCount(); b++) {
    const stt::Branch branch = clkSteiner.branch[b];
    const stt::Branch* neighbor = &clkSteiner.branch[branch.n];
    odb::Point branchPt = {branch.x, branch.y};

    odb::Point neighborPt = {neighbor->x, neighbor->y};
    int64_t dist = odb::Point::manhattanDistance(branchPt, neighborPt);
    const int clusterFrom
        = iterm2cluster.find(b) == iterm2cluster.end() ? -1 : iterm2cluster[b];
    const int clusterTo = iterm2cluster.find(branch.n) == iterm2cluster.end()
                              ? -1
                              : iterm2cluster[branch.n];

    if (b == branch.n) {
      continue;
    }

    if (dist >= threshold) {
      if (clusterFrom == -1) {
        int newClusterID = clusters.size();
        iterm2cluster[b] = newClusterID;
        clusters.push_back({b});
      }
      if (clusterTo == -1) {
        int newClusterID = clusters.size();
        iterm2cluster[branch.n] = newClusterID;
        clusters.push_back({branch.n});
      }
      continue;
    }

    if (clusterFrom != -1 && clusterTo != -1) {
      int mantainedCLuster
          = (clusters[clusterFrom].size() >= clusters[clusterTo].size())
                ? clusterFrom
                : clusterTo;
      int removedCLuster
          = (clusters[clusterFrom].size() < clusters[clusterTo].size())
                ? clusterFrom
                : clusterTo;

      clusters[mantainedCLuster].insert(clusters[mantainedCLuster].end(),
                                        clusters[removedCLuster].begin(),
                                        clusters[removedCLuster].end());
      for (int point : clusters[removedCLuster]) {
        iterm2cluster[point] = mantainedCLuster;
      }
      clusters[removedCLuster].clear();

    } else if (clusterFrom != -1) {
      iterm2cluster[branch.n] = clusterFrom;
      clusters[clusterFrom].push_back(branch.n);
    } else if (clusterTo != -1) {
      iterm2cluster[b] = clusterTo;
      clusters[clusterTo].push_back(b);
    } else {
      int newClusterID = clusters.size();
      iterm2cluster[b] = newClusterID;
      iterm2cluster[branch.n] = newClusterID;
      clusters.push_back({b, branch.n});
    }
  }

  // Find closest cluster to original ICG
  int driverClusterID = -1;
  int64_t minDist2Driver = std::numeric_limits<int64_t>::max();
  int validClusters = 0;
  for (int n = 0; n < clusters.size(); n++) {
    const std::vector<int>& cluster = clusters[n];
    if (cluster.empty()) {
      continue;
    }
    bool validCluster = false;
    odb::Rect sinksBbox = odb::Rect();
    sinksBbox.mergeInit();
    for (int branch : cluster) {
      odb::Point branchPt
          = {clkSteiner.branch[branch].x, clkSteiner.branch[branch].y};
      for (auto sink : point2pin[branchPt]) {
        if (!sink->isInputSignal()) {
          continue;
        }
        validCluster = true;
        int sinkX, sinkY;
        sink->getAvgXY(&sinkX, &sinkY);
        sinksBbox.merge({sinkX, sinkY});
      }
    }
    if (validCluster) {
      validClusters += 1;
      int64_t dist2Driver
          = odb::Point::manhattanDistance(sinksBbox.center(), driverPt);
      if (dist2Driver < minDist2Driver) {
        driverClusterID = n;
        minDist2Driver = dist2Driver;
      }
    }
  }

  debugPrint(logger_,
             CTS,
             "clock gate cloning",
             1,
             "Found {} clusters",
             validClusters);

  // Insert original ICG to its closest cluster, create clones to drive the
  // other clusters.
  int nClones = 0;
  // hierarchy fix, make the clone net in the right scope
  sta::Pin* driver = nullptr;
  odb::dbModule* module
      = network_->getNetDriverParentModule(network_->dbToSta(icgNet), driver);
  if (module == nullptr) {
    // if none put in top level
    module = block_->getTopModule();
  }
  sta::Instance* scope
      = (module == nullptr || (module == block_->getTopModule()))
            ? network_->topInstance()
            : (sta::Instance*) (module->getModInst());

  for (int n = 0; n < clusters.size(); n++) {
    const std::vector<int>& cluster = clusters[n];
    if (cluster.empty()) {
      continue;
    }
    odb::dbInst* clone = nullptr;
    odb::dbNet* cloneNet = nullptr;
    bool disconectNets = true;
    odb::Rect sinksBbox = odb::Rect();
    sinksBbox.mergeInit();
    if (driverClusterID == n) {
      cloneNet = icgNet;
      clone = icgTerm->getInst();
      disconectNets = false;
      debugPrint(logger_,
                 CTS,
                 "clock gate cloning",
                 1,
                 "Original cell {}",
                 clone->getName());
      debugPrint(logger_,
                 CTS,
                 "clock gate cloning",
                 2,
                 " Original net {}",
                 cloneNet->getName());
    } else {
      // Create the ICG clone
      // Create a new input net
      std::string newNetName
          = "clonenet_" + std::to_string(++nClones) + "_" + icgNet->getName();

      cloneNet = network_->staToDb(network_->makeNet(
          newNetName.c_str(), scope, odb::dbNameUniquifyType::IF_NEEDED));

      cloneNet->setSigType(odb::dbSigType::CLOCK);

      staClockNets_.insert(cloneNet);

      // Create a new clone instance
      // The name of the gate inside its module, so that the name of the
      // clone starts with the path of the module it is created in.
      const std::string icgLocalName
          = network_->name(network_->dbToSta(icgTerm->getInst()));
      std::string newBufName
          = "clone_" + std::to_string(nClones) + "_" + icgLocalName;
      odb::dbMaster* master = icgTerm->getInst()->getMaster();

      // fix: make buffer in same hierarchical module as driver
      const odb::dbNameUniquifyType uniquify
          = odb::dbNameUniquifyType::IF_NEEDED;
      clone = odb::dbInst::create(
          block_, master, newBufName.c_str(), uniquify, module);

      clone->setSourceType(odb::dbSourceType::TIMING);

      debugPrint(logger_,
                 CTS,
                 "clock gate cloning",
                 1,
                 "Creating clone {} from {}",
                 newBufName,
                 icgName);
      debugPrint(logger_,
                 CTS,
                 "clock gate cloning",
                 2,
                 " New clone net {}",
                 cloneNet->getName());

      connectClone(icgTerm->getInst(), clone, cloneNet);
    }

    // Compute cluster center
    for (int branch : cluster) {
      odb::Point branchPt
          = {clkSteiner.branch[branch].x, clkSteiner.branch[branch].y};
      for (auto sink : point2pin[branchPt]) {
        if (!sink->isInputSignal()) {
          continue;
        }
        debugPrint(logger_,
                   CTS,
                   "clock gate cloning",
                   2,
                   "  Connects sink {}",
                   sink->getName());
        int sinkX, sinkY;
        sink->getAvgXY(&sinkX, &sinkY);
        sinksBbox.merge({sinkX, sinkY});
        if (disconectNets) {
          moveSinkToClone(sink, clone, scope);
        }
      }
    }

    // Resolve location collision and finalize placement.
    resolveLocationCollision(
        clone, {sinksBbox.xCenter(), sinksBbox.yCenter()}, occupiedPositions);
  }
  debugPrint(
      logger_, CTS, "clock gate cloning", 1, "Created {} clones", nClones);
}

void TritonCTS::connectClone(odb::dbInst* original,
                             odb::dbInst* clone,
                             odb::dbNet* outputNet)
{
  for (odb::dbITerm* iterm : clone->getITerms()) {
    if (iterm->isInputSignal()) {
      odb::dbITerm* parentITerm
          = original->findITerm(iterm->getMTerm()->getConstName());
      odb::dbNet* parentNet = parentITerm->getNet();
      odb::dbModNet* parentModNet
          = network_->hierNet(network_->dbToSta(parentITerm));
      if (parentNet) {
        iterm->connect(parentNet);
        if (parentModNet) {
          iterm->connect(parentModNet);
        }
      }
    } else if (iterm->isOutputSignal()) {
      iterm->connect(outputNet);
    }
  }
}

void TritonCTS::moveSinkToClone(odb::dbITerm* sink,
                                odb::dbInst* clone,
                                sta::Instance* scope)
{
  odb::dbITerm* output = clone->getFirstOutput();
  sink->disconnect();
  sink->connect(output->getNet());
  if (!network_->hasHierarchy()) {
    return;
  }
  // Also for a sink in the module of the clone: once a sink in another
  // module has given the net of the clone a hierarchical net there, every
  // later sink in that module has to join it.
  output->getNet()->hierarchicalConnect(
      output, sink, output->getNet()->getConstName());
}

void TritonCTS::resolveLocationCollision(
    odb::dbInst* clone,
    odb::Point location,
    std::set<odb::Point>& occupiedPositions)
{
  // Ensure position is unique among both other clones and pre-existing
  // instances to prevent mapLocationToSink_ key collision.
  odb::Point cloneLoc = location;
  // Shift by 1 DBU to guarantee unique coordinates on collision case.
  // Site-legal placement is handled by downstream DPL.
  int shift = 1;
  while (occupiedPositions.contains(cloneLoc)) {
    cloneLoc.setX(cloneLoc.getX() + shift);
  }
  occupiedPositions.insert(cloneLoc);
  clone->setLocation(cloneLoc.getX(), cloneLoc.getY());
  clone->setPlacementStatus(odb::dbPlacementStatus::PLACED);
}

void TritonCTS::populateTritonCTS()
{
  clearNumClocks();

  // Use dbSta to find all clock nets in the design.
  std::vector<std::pair<odb::PtrSet<odb::dbNet>, std::string>> clockNetsInfo;

  // Checks the user input in case there are other nets that need to be added to
  // the set.
  std::vector<odb::dbNet*> inputClkNets = options_->getClockNetsObjs();

  odb::PtrSet<odb::dbNet> allClkNets;
  if (!inputClkNets.empty()) {
    odb::PtrSet<odb::dbNet> clockNets;
    for (odb::dbNet* net : inputClkNets) {
      // Since a set is unique, only the nets not found by dbSta are added.
      clockNets.insert(net);
    }
    allClkNets.insert(clockNets.begin(), clockNets.end());
    clockNetsInfo.emplace_back(clockNets, "");
  } else {
    staClockNets_.clear();
    for (sta::Mode* mode : openSta_->modes()) {
      odb::PtrSet<odb::dbNet> modeStaClkNets = openSta_->findClkNets(mode);
      staClockNets_.insert(modeStaClkNets.begin(), modeStaClkNets.end());
    }
    for (sta::Mode* mode : openSta_->modes()) {
      sta::Sdc* sdc = mode->sdc();
      // Modes share clock roots, so overlap is an error only within a mode.
      odb::PtrSet<odb::dbNet> modeClkNets;
      for (auto clk : sdc->clocks()) {
        std::string clkName = clk->name();
        odb::PtrSet<odb::dbNet> clkNets;
        findClockRoots(clk, clkNets);
        odb::PtrSet<odb::dbNet> newClkNets;
        for (auto net : clkNets) {
          if (modeClkNets.find(net) != modeClkNets.end()) {
            logger_->error(
                CTS, 114, "Clock {} overlaps a previous clock.", clkName);
          }
          if (allClkNets.find(net) == allClkNets.end()) {
            newClkNets.insert(net);
          }
        }
        modeClkNets.insert(clkNets.begin(), clkNets.end());
        if (newClkNets.empty()) {
          continue;
        }
        clockNetsInfo.emplace_back(newClkNets, clkName);
        allClkNets.insert(newClkNets.begin(), newClkNets.end());
      }
    }
  }
  // Seed with all existing instance positions to prevent clones from
  // landing on a pre-existing cell and causing mapLocationToSink_
  // key collision in HTreeBuilder.
  std::set<odb::Point> occupiedPositions;
  for (odb::dbInst* inst : block_->getInsts()) {
    int x, y;
    inst->getLocation(x, y);
    occupiedPositions.emplace(x, y);
  }

  std::unordered_set<odb::dbNet*> clkGateCloneVisitedNets;
  clockRootNets_ = allClkNets;
  for (const auto& [clockNets, clkName] : clockNetsInfo) {
    for (odb::dbNet* net : clockNets) {
      if (net != nullptr) {
        cloneClockGaters(net, occupiedPositions, clkGateCloneVisitedNets);
        if (options_->getSinkClustering()) {
          std::unordered_set<odb::dbNet*> splitVisitedNets;
          splitClockGatesToClusters(net, occupiedPositions, splitVisitedNets);
        }
      }
    }
  }
  if (splitGateCount_ > 0) {
    logger_->info(CTS,
                  233,
                  "Split {} clock gates into {} copies, one per sink cluster.",
                  splitGateCount_,
                  splitGateCount_ + splitGateCloneCount_);
  }
  splitGateCount_ = 0;
  splitGateCloneCount_ = 0;
  // Sink clustering reads the gates' clock pin caps.
  resizeClockGateSinks();

  // Iterate over all the nets found by the user-input and dbSta
  for (const auto& clockInfo : clockNetsInfo) {
    odb::PtrSet<odb::dbNet> clockNets = clockInfo.first;
    std::string clkName = clockInfo.second;
    for (odb::dbNet* net : clockNets) {
      if (net != nullptr) {
        if (clkName.empty()) {
          logger_->info(CTS, 95, "Net \"{}\" found.", net->getName());
        } else {
          logger_->info(CTS,
                        7,
                        "Net \"{}\" found for clock \"{}\".",
                        net->getName(),
                        clkName);
        }
        // Initializes the net in TritonCTS. If the number of sinks is less than
        // 2, the net is discarded.
        if (visitedClockNets_.find(net) == visitedClockNets_.end()) {
          initOneClockTree(net, net, clkName, nullptr);
        }
      } else {
        logger_->warn(
            CTS,
            40,
            "Net was not found in the design for {}, please check. Skipping...",
            clkName);
      }
    }
  }

  if (getNumClocks() == 0) {
    logger_->warn(CTS, 83, "No clock nets have been found.");
  }

  logger_->info(CTS, 8, "TritonCTS found {} clock nets.", getNumClocks());
  options_->setNumClockRoots(getNumClocks());
}

TreeBuilder* TritonCTS::initClock(odb::dbNet* firstNet,
                                  odb::dbNet* clkInputNet,
                                  const std::string& sdcClock,
                                  TreeBuilder* parentBuilder)
{
  std::string driver;
  odb::dbITerm* iterm = firstNet->getFirstOutput();
  int xPin, yPin;
  if (iterm == nullptr) {
    odb::dbBTerm* bterm = firstNet->get1stBTerm();  // Clock pin
    if (bterm == nullptr) {
      logger_->info(
          CTS,
          122,
          "Clock net \"{}\" is skipped for CTS because it is not "
          "connected to any output instance pin or input block terminal.",
          firstNet->getName());
      return nullptr;
    }
    driver = bterm->getConstName();
    bterm->getFirstPinLocation(xPin, yPin);
  } else {
    odb::dbInst* inst = iterm->getInst();
    odb::dbMTerm* mterm = iterm->getMTerm();
    driver = std::string(inst->getConstName()) + "/"
             + std::string(mterm->getConstName());
    int xTmp, yTmp;
    computeITermPosition(iterm, xTmp, yTmp);
    xPin = xTmp;
    yPin = yTmp;
  }

  // Initialize clock net
  Clock clockNet(firstNet->getConstName(), driver, sdcClock, xPin, yPin);
  clockNet.setDriverPin(iterm);
  clockNet.setInstNamePrefix(driverModulePath(firstNet));

  // Build a set of all the clock buffers' masters
  std::unordered_set<odb::dbMaster*> buffer_masters;
  for (const std::string& name : options_->getBufferList()) {
    auto master = db_->findMaster(name.c_str());
    if (master) {
      buffer_masters.insert(master);
    }
  }

  // Add the root buffer
  {
    const std::string& name = options_->getRootBuffer();
    auto master = db_->findMaster(name.c_str());
    if (master) {
      buffer_masters.insert(master);
    }
  }

  // Build a clock tree to drive macro cells with insertion delays
  // separated from registers or leaves without insertion delays
  TreeBuilder* builder = initClockTreeForMacrosAndRegs(
      firstNet, clkInputNet, buffer_masters, clockNet, parentBuilder);
  return builder;
}

// Build a separate clock tree to pull macro cells with insertion delays
// ahead of cells without insertion delays.  If sinks consist of
// both macros and FFs, clock tree for macros is built first.  A new net and a
// new buffer are created to drive cells without insertion delays.   New
// buffer will be sized later based on macro cell insertion delays.
//
//                |----|>----[] cells with insertion delays
//       firstNet |
//            |   |----|>----[]
//            v   |
//   [root]-------|                  |---|>----[] cells without insertion
//                |
//                |----|>------------|
//                      ^        ^   |
//                      |        |   |
//               new buffer secondNet|---|>----[]
//
TreeBuilder* TritonCTS::initClockTreeForMacrosAndRegs(
    odb::dbNet*& firstNet,
    odb::dbNet* clkInputNet,
    const std::unordered_set<odb::dbMaster*>& buffer_masters,
    Clock& clockNet,
    TreeBuilder* parentBuilder)
{
  // Separate sinks into two buckets: one with insertion delays and another
  // without
  std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>> macroSinks;
  std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>> registerSinks;
  if (!separateMacroRegSinks(
          firstNet, clockNet, buffer_masters, registerSinks, macroSinks)) {
    return nullptr;
  }

  if (!needsSeparateTrees(macroSinks, registerSinks)) {
    // There is no need for separate clock trees
    addNetSinks(clockNet, firstNet);
    if (clockNet.getNumSinks() < 2) {
      logger_->warn(CTS,
                    41,
                    "Net \"{}\" has {} sinks. Skipping...",
                    clockNet.getName(),
                    clockNet.getNumSinks());
      return nullptr;
    }
    checkDontTouchSinks(firstNet, clockNet);
    logger_->info(CTS,
                  10,
                  " Clock net \"{}\" has {} sinks.",
                  firstNet->getConstName(),
                  clockNet.getNumSinks());
    int totalSinks = options_->getNumSinks() + clockNet.getNumSinks();
    options_->setNumSinks(totalSinks);
    incrementNumClocks();
    clockNet.setNetObj(firstNet);
    return addBuilder(
        options_, clockNet, clkInputNet, parentBuilder, logger_, db_);
  }

  checkDontTouchSinks(firstNet, clockNet);

  // add macro sinks to existing firstNet
  TreeBuilder* firstBuilder = addClockSinks(
      clockNet, clkInputNet, firstNet, macroSinks, parentBuilder, "macros");
  if (firstBuilder) {
    firstBuilder->setTreeType(TreeType::MacroTree);
  }

  // create a new net 'secondNet' to drive register sinks
  odb::dbNet* secondNet;
  std::string topBufferName;
  Clock clockNet2 = forkRegisterClockNetwork(
      clockNet, registerSinks, firstNet, secondNet, topBufferName);

  // add register sinks to secondNet
  TreeBuilder* secondBuilder
      = addClockSinks(clockNet2,
                      clkInputNet,
                      secondNet,
                      registerSinks,
                      firstBuilder ? firstBuilder : parentBuilder,
                      "registers");
  if (secondBuilder) {
    secondBuilder->setTreeType(TreeType::RegisterTree);
    secondBuilder->setTopBufferName(std::move(topBufferName));
    secondBuilder->setDrivingNet(firstNet);
  }

  return firstBuilder;
}

// Separate sinks into registers (no insertion delay) and macros (insertion
// delay)
bool TritonCTS::separateMacroRegSinks(
    odb::dbNet*& net,
    Clock& clockNet,
    const std::unordered_set<odb::dbMaster*>& buffer_masters,
    std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& registerSinks,
    std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& macroSinks)
{
  odb::dbInst* skippedTimingBuf = nullptr;

  for (odb::dbITerm* iterm : net->getITerms()) {
    odb::dbInst* inst = iterm->getInst();

    const bool isTimingBuffer
        = buffer_masters.find(inst->getMaster()) != buffer_masters.end()
          && inst->getSourceType() == odb::dbSourceType::TIMING;

    if (iterm->isOutputSignal() && isTimingBuffer) {
      logger_->warn(CTS,
                    105,
                    "Net \"{}\" already has clock buffer {}. Skipping...",
                    clockNet.getName(),
                    inst->getName());
      return false;
    }

    // TIMING buffer sinks are traversed via initOneClockTree, not as sinks.
    if (iterm->isInputSignal() && isTimingBuffer) {
      skippedTimingBuf = inst;
      continue;
    }

    if (iterm->isInputSignal() && inst->isPlaced()) {
      // Cells with insertion delay, macros, clock gaters and inverters that
      // do not drive a single register are put in the macro sinks.
      odb::dbMTerm* mterm = iterm->getMTerm();

      bool nonSinkMacro = !isSink(iterm) && !clockGateSinks_.contains(inst);
      sta::Cell* masterCell = network_->dbToSta(mterm->getMaster());
      sta::LibertyCell* libertyCell = network_->libertyCell(masterCell);
      if (libertyCell && libertyCell->isInverter()) {
        odb::dbITerm* invertedOutput = inst->getFirstOutput();
        odb::dbNet* invertedNet
            = invertedOutput ? invertedOutput->getNet() : nullptr;
        odb::dbITerm* invertedTerm = nullptr;
        int invertedLoads = 0;
        if (invertedNet) {
          // Ports count as loads.
          invertedLoads = invertedNet->getBTerms().size();
          for (odb::dbITerm* loadTerm : invertedNet->getITerms()) {
            if (invertedLoads > 1) {
              break;  // already settles the classification
            }
            if (loadTerm->isInputSignal()) {
              ++invertedLoads;
              invertedTerm = loadTerm;
            }
          }
        }
        if (invertedLoads == 1) {
          // Register sink only when the lone load is a register; a macro or
          // a clock gater keeps the inverter on the macro side.
          if (invertedTerm) {
            nonSinkMacro
                &= invertedTerm->getInst()->isBlock() || !isSink(invertedTerm);
          } else {
            // Single port load: leaf, no tree below.
            nonSinkMacro = false;
          }
        } else if (invertedLoads == 0) {
          logger_->warn(CTS,
                        136,
                        "Inverter {} output net has no signal input; "
                        "treating as a dangling clock inverter.",
                        inst->getName());
        }
      }

      if (hasInsertionDelay(inst, mterm) || nonSinkMacro || inst->isBlock()) {
        macroSinks.emplace_back(inst, mterm);
      } else {
        registerSinks.emplace_back(inst, mterm);
      }
    }
  }
  if (skippedTimingBuf && (registerSinks.size() + macroSinks.size()) < 2) {
    logger_->warn(CTS,
                  110,
                  "Net \"{}\" already has clock buffer {}. Skipping...",
                  clockNet.getName(),
                  skippedTimingBuf->getName());
    return false;
  }

  return true;
}

TreeBuilder* TritonCTS::addClockSinks(
    Clock& clockNet,
    odb::dbNet* topInputNet,
    odb::dbNet* physicalNet,
    const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& sinks,
    TreeBuilder* parentBuilder,
    const std::string& macrosOrRegs)
{
  for (const auto& [inst, mterm] : sinks) {
    addClockSink(clockNet, inst->getITerm(mterm));
  }
  logger_->info(CTS,
                11,
                " Clock net \"{}\" for {} has {} sinks.",
                physicalNet->getConstName(),
                macrosOrRegs,
                clockNet.getNumSinks());
  int totalSinks = options_->getNumSinks() + clockNet.getNumSinks();
  options_->setNumSinks(totalSinks);
  incrementNumClocks();
  clockNet.setNetObj(physicalNet);
  return addBuilder(
      options_, clockNet, topInputNet, parentBuilder, logger_, db_);
}

// Registers get their own tree when macros carry insertion delays.
bool TritonCTS::needsSeparateTrees(
    const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& macroSinks,
    const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& registerSinks)
    const
{
  return options_->insertionDelayEnabled() && !macroSinks.empty()
         && !registerSinks.empty();
}

void TritonCTS::addNetSinks(Clock& clockNet, odb::dbNet* net)
{
  for (odb::dbITerm* iterm : net->getITerms()) {
    if (iterm->isInputSignal() && iterm->getInst()->isPlaced()) {
      addClockSink(clockNet, iterm);
    }
  }
}

void TritonCTS::addClockSink(Clock& clockNet, odb::dbITerm* iterm)
{
  odb::dbInst* inst = iterm->getInst();
  odb::dbMTerm* mterm = iterm->getMTerm();
  std::string name = std::string(inst->getConstName()) + "/"
                     + std::string(mterm->getConstName());
  int x, y;
  computeITermPosition(iterm, x, y);
  float insDelay = computeInsertionDelay(name, inst, mterm);
  clockNet.addSink(name, x, y, iterm, getInputPinCap(iterm), insDelay);
}

Clock TritonCTS::forkRegisterClockNetwork(
    Clock& clockNet,
    const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& registerSinks,
    odb::dbNet*& firstNet,
    odb::dbNet*& secondNet,
    std::string& topBufferName)
{
  // The new buffer goes in the module of the driver of the first net, as the
  // buffers of the two trees do.  Its input is then on the first net inside
  // that module.  In another module it would be on a net with no port to
  // reach it, and the hierarchical netlist would leave it undriven.
  sta::Pin* first_pin_driver = nullptr;
  odb::dbModule* target_module = network_->getNetDriverParentModule(
      network_->dbToSta(firstNet), first_pin_driver);
  (void) first_pin_driver;

  // create a new clock net to drive register sinks
  std::string newClockName = clockNet.getName() + "_regs";
  secondNet = makeClockNet(newClockName, target_module);
  secondNet->setSigType(odb::dbSigType::CLOCK);

  // move register sinks from previous clock net to new clock net
  for (auto elem : registerSinks) {
    odb::dbInst* inst = elem.first;
    odb::dbMTerm* mterm = elem.second;
    odb::dbITerm* iterm = inst->getITerm(mterm);
    iterm->disconnect();
    iterm->connect(secondNet);
  }

  // create a new clock buffer
  odb::dbMaster* master = db_->findMaster(options_->getRootBuffer().c_str());
  topBufferName = "clkbuf_regs_" + std::to_string(regTreeRootBufIndex_++) + "_"
                  + clockNet.getSdcName();
  const odb::dbNameUniquifyType uniquify = odb::dbNameUniquifyType::IF_NEEDED;
  odb::dbInst* clockBuf = odb::dbInst::create(
      block_, master, topBufferName.c_str(), uniquify, target_module);
  // The name in the database starts with the path of the module.
  topBufferName = clockBuf->getName();

  // place new clock buffer near center of mass for registers
  odb::Rect bbox = secondNet->getTermBBox();
  clockBuf->setSourceType(odb::dbSourceType::TIMING);
  clockBuf->setLocation(bbox.xCenter(), bbox.yCenter());
  clockBuf->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // connect root buffer to clock net
  odb::dbITerm* inputTerm = getFirstInput(clockBuf);
  odb::dbITerm* outputTerm = clockBuf->getFirstOutput();
  inputTerm->connect(firstNet);
  outputTerm->connect(secondNet);

  // initialize new clock net
  std::string driver = std::string(clockBuf->getConstName()) + "/"
                       + std::string(outputTerm->getMTerm()->getConstName());
  int xPin, yPin;
  computeITermPosition(outputTerm, xPin, yPin);
  // The name of the clock does not get the path of the module, as the names
  // of the buffers of this clock start with that path already.
  Clock clockNet2(newClockName, driver, clockNet.getSdcName(), xPin, yPin);
  clockNet2.setDriverPin(outputTerm);
  clockNet2.setInstNamePrefix(driverModulePath(secondNet));

  return clockNet2;
}

void TritonCTS::computeITermPosition(odb::dbITerm* term, int& x, int& y) const
{
  odb::dbITermShapeItr itr;

  odb::dbShape shape;
  x = 0;
  y = 0;
  unsigned numShapes = 0;
  for (itr.begin(term); itr.next(shape);) {
    if (!shape.isVia()) {
      x += shape.xMin() + (shape.xMax() - shape.xMin()) / 2;
      y += shape.yMin() + (shape.yMax() - shape.yMin()) / 2;
      ++numShapes;
    }
  }
  if (numShapes > 0) {
    x /= numShapes;
    y /= numShapes;
  }
};

std::string TritonCTS::driverModulePath(odb::dbNet* net) const
{
  sta::Pin* driver = nullptr;
  odb::dbModule* module
      = network_->getNetDriverParentModule(network_->dbToSta(net), driver);
  odb::dbModInst* mod_inst = module != nullptr ? module->getModInst() : nullptr;
  if (mod_inst == nullptr) {
    return "";
  }
  return fmt::format(
      "{}{}", mod_inst->getHierarchicalName(), block_->getHierarchyDelimiter());
}

odb::dbNet* TritonCTS::makeClockNet(const std::string& name,
                                    odb::dbModule* module)
{
  if (module == nullptr || module->getModInst() == nullptr) {
    return odb::dbNet::create(block_, name.c_str());
  }
  // The net is driven inside a module instance, so its name starts with the
  // path of that module instance.
  const odb::dbNameUniquifyType uniquify = odb::dbNameUniquifyType::IF_NEEDED;
  const std::string full_name
      = block_->makeNewNetName(module, name.c_str(), uniquify);
  return odb::dbNet::create(block_, full_name.c_str());
}

void TritonCTS::destroyClockModNet(sta::Pin* pin_driver)
{
  if (pin_driver == nullptr || !network_->hasHierarchy()) {
    return;
  }

  odb::dbModNet* mod_net = network_->hierNet(pin_driver);
  if (mod_net) {
    odb::dbModNet::destroy(mod_net);
  }
}

void TritonCTS::writeClockNetsToDb(TreeBuilder* builder,
                                   odb::PtrSet<odb::dbNet>& clkLeafNets)
{
  Clock& clockNet = builder->getClock();
  odb::dbNet* topClockNet = clockNet.getNetObj();
  // gets the module for the driver for the net
  sta::Pin* pin_driver = nullptr;
  odb::dbModule* top_module = network_->getNetDriverParentModule(
      network_->dbToSta(topClockNet), pin_driver);
  (void) pin_driver;

  disconnectAllSinksFromNet(topClockNet);

  // If exists, remove the dangling dbModNet related to the topClockNet because
  // topClockNet has no load pin now.
  // After CTS, the driver pin will drive only a few of root clock buffers.
  // So the hierarchical net (dbModNet) is not needed any more.
  destroyClockModNet(pin_driver);

  // re-connect top buffer that separates macros from registers
  if (builder->getTreeType() == TreeType::RegisterTree) {
    odb::dbInst* topRegBuffer
        = block_->findInst(builder->getTopBufferName().c_str());
    if (topRegBuffer) {
      odb::dbITerm* topRegBufferInputPin = getFirstInput(topRegBuffer);
      topRegBufferInputPin->connect(builder->getDrivingNet());
    }
  }

  createClockBuffers(clockNet, top_module);

  // connect top buffer on the clock pin
  std::string topClockInstName
      = clockNet.getInstNamePrefix() + "clkbuf_0_" + clockNet.getName();
  odb::dbInst* topClockInst = block_->findInst(topClockInstName.c_str());
  odb::dbITerm* topClockInstInputPin = getFirstInput(topClockInst);
  topClockInstInputPin->connect(topClockNet);
  topClockNet->setSigType(odb::dbSigType::CLOCK);

  std::map<int, int> fanoutcount;

  // create subNets
  numClkNets_ = 0;
  numFixedNets_ = 0;
  ClockSubNet* rootSubNet = nullptr;
  std::set<ClockInst*> removedSinks;
  clockNet.forEachSubNet([&](ClockSubNet& subNet) {
    bool outputPinFound = true;
    bool inputPinFound = true;
    bool leafLevelNet = subNet.isLeafLevel();
    if (("clknet_0_" + clockNet.getName()) == subNet.getName()) {
      rootSubNet = &subNet;
    }
    odb::dbNet* clkSubNet = makeClockNet(subNet.getName(), top_module);
    subNet.setNetObj(clkSubNet);

    ++numClkNets_;
    clkSubNet->setSigType(odb::dbSigType::CLOCK);

    odb::dbInst* driver = subNet.getDriver()->getDbInst();
    odb::dbITerm* driverInputPin = getFirstInput(driver);
    odb::dbNet* inputNet = driverInputPin->getNet();
    odb::dbITerm* outputPin = driver->getFirstOutput();
    if (outputPin == nullptr) {
      outputPinFound = false;
    }
    if (outputPinFound) {
      outputPin->connect(clkSubNet);
    }

    if (subNet.getNumSinks() == 0) {
      inputPinFound = false;
    }

    subNet.forEachSink([&](ClockInst* inst) {
      odb::dbITerm* inputPin = nullptr;
      if (inst->isClockBuffer()) {
        odb::dbInst* sink = inst->getDbInst();
        inputPin = getFirstInput(sink);
      } else {
        inputPin = inst->getDbInputPin();
      }
      if (inputPin == nullptr) {
        inputPinFound = false;
      } else {
        if (!inputPin->getInst()->isPlaced()) {
          inputPinFound = false;
        }
      }

      if (inputPinFound) {
        inputPin->connect(clkSubNet);
        // get module for input pin
        // resolve connection in hierarchy
        if (network_->hasHierarchy()) {
          clkSubNet->hierarchicalConnect(
              outputPin, inputPin, clkSubNet->getConstName());
        }
      }
    });

    if (leafLevelNet) {
      // Report fanout values only for sink nets
      if (fanoutcount.find(subNet.getNumSinks()) == fanoutcount.end()) {
        fanoutcount[subNet.getNumSinks()] = 0;
      }
      fanoutcount[subNet.getNumSinks()] = fanoutcount[subNet.getNumSinks()] + 1;
      clkLeafNets.insert(clkSubNet);
    }

    if (!inputPinFound || !outputPinFound) {
      // Net not fully connected. Removing it.
      disconnectAllPinsFromNet(clkSubNet);
      odb::dbNet::destroy(clkSubNet);
      // Drop the dangling reference, odb may hand this slot to another net.
      subNet.setNetObj(nullptr);
      ++numFixedNets_;
      --numClkNets_;
      odb::dbInst::destroy(driver);
      removedSinks.insert(subNet.getDriver());
      checkUpstreamConnections(inputNet);
    }
  });

  if (!rootSubNet) {
    logger_->error(
        CTS, 85, "Could not find the root of {}", clockNet.getName());
  }

  int minPath = std::numeric_limits<int>::max();
  int maxPath = std::numeric_limits<int>::min();
  rootSubNet->forEachSink([&](ClockInst* inst) {
    // skip removed sinks
    if (removedSinks.find(inst) == removedSinks.end()) {
      if (inst->isClockBuffer()) {
        std::pair<int, int> resultsForBranch
            = branchBufferCount(inst, 1, clockNet);
        minPath = std::min(resultsForBranch.first, minPath);
        maxPath = std::max(resultsForBranch.second, maxPath);
      }
    } else {
      rootSubNet->removeSinks(removedSinks);
    }
  });

  logger_->info(
      CTS, 12, "    Minimum number of buffers in the clock path: {}.", minPath);
  logger_->info(
      CTS, 13, "    Maximum number of buffers in the clock path: {}.", maxPath);

  if (numFixedNets_ > 0) {
    logger_->info(
        CTS, 14, "    {} clock nets were removed/fixed.", numFixedNets_);
  }

  logger_->info(CTS, 15, "    Created {} clock nets.", numClkNets_);
  int totalNets = options_->getNumClockSubnets() + numClkNets_;
  options_->setNumClockSubnets(totalNets);

  std::string fanout;
  for (auto const& x : fanoutcount) {
    fanout += std::to_string(x.first) + ':' + std::to_string(x.second) + ", ";
  }

  logger_->info(CTS,
                16,
                "    Fanout distribution for the current clock = {}.",
                fanout.substr(0, fanout.size() - 2) + ".");
  logger_->info(
      CTS, 17, "    Max level of the clock tree: {}.", clockNet.getMaxLevel());
}

// Number the levels of every clock tree in the design, going from the root
// toward the leaves.  Level numbering crosses tree builder boundaries: the sub
// tree hanging off a clock gater, or a register tree forked from a macro tree,
// continues the numbering of the tree that feeds it instead of restarting at
// the root level.
//
// A level is a level of the tree, not a buffer stage: the level only goes up
// on a branching point, so all the repeater segments of one trunk share the
// level of that trunk.  The input net of a tree shares the level of the nets
// driven by its root buffer, since they are the same trunk split by that
// buffer.
std::vector<TritonCTS::ClockTreeLevels> TritonCTS::computeClockTreeLevels()
{
  // All nets that belong to a clock tree built by CTS: the sub nets of every
  // tree, mapped to their sub net so leaf nets can be told apart, plus the
  // input net at the top of every tree, mapped to null.
  std::unordered_map<odb::dbNet*, ClockSubNet*> treeNets;
  // Input nets at the top of each tree, where a sub tree starts.
  std::unordered_set<odb::dbNet*> subTreeRoots;
  for (const auto& builder : builders_) {
    Clock& clockNet = builder->getClock();
    odb::dbNet* rootNet = clockNet.getNetObj();
    if (rootNet) {
      treeNets.emplace(rootNet, nullptr);
      subTreeRoots.insert(rootNet);
    }
    clockNet.forEachSubNet([&](ClockSubNet& subNet) {
      if (subNet.getNetObj()) {
        treeNets[subNet.getNetObj()] = &subNet;
      }
    });
  }

  std::vector<ClockTreeLevels> trees;
  std::unordered_set<odb::dbNet*> visited;

  // Traverse one whole clock tree, breadth first, from 'rootNet'.
  auto walkTree = [&](odb::dbNet* rootNet) {
    std::vector<std::pair<odb::dbNet*, int>> netLevels;
    // Nets that feed a sub tree.  They are trunks even when the tree builder
    // that owns them flagged them as leaf level, because the clock tree keeps
    // going below them.
    std::unordered_set<odb::dbNet*> feedsSubTree;
    std::deque<std::pair<odb::dbNet*, int>> queue;
    queue.emplace_back(rootNet, 0);
    visited.insert(rootNet);

    while (!queue.empty()) {
      const auto [net, level] = queue.front();
      queue.pop_front();
      netLevels.emplace_back(net, level);

      // Collect the nets one step below this one, still inside the clock tree.
      std::unordered_set<odb::dbNet*> childNets;
      for (odb::dbITerm* iterm : net->getITerms()) {
        if (!iterm->isInputSignal()) {
          continue;
        }
        for (odb::dbITerm* outTerm : iterm->getInst()->getITerms()) {
          if (!outTerm->isOutputSignal()) {
            continue;
          }
          odb::dbNet* outNet = outTerm->getNet();
          if (outNet == nullptr || !treeNets.contains(outNet)) {
            // Not part of a clock tree built by CTS: a sink, or a gater whose
            // fanin was too small for a tree of its own.
            continue;
          }
          if (subTreeRoots.contains(outNet)) {
            feedsSubTree.insert(net);
          }
          childNets.insert(outNet);
        }
      }

      // Every net driven by the input net of a tree is still the root trunk of
      // that tree: the nets driven by its root buffer, and the roots of the
      // trees forked from it to hold the sinks without insertion delay.
      const bool rootTrunk = subTreeRoots.contains(net);
      for (odb::dbNet* childNet : childNets) {
        // Stay on the same level while the tree neither branches nor goes
        // through a gater, so that a trunk broken up by repeaters is not
        // spread over several levels.
        const bool oneLevelDown
            = !rootTrunk
              && (childNets.size() > 1 || subTreeRoots.contains(childNet));
        if (visited.insert(childNet).second) {
          queue.emplace_back(childNet, oneLevelDown ? level + 1 : level);
        }
      }
    }

    ClockTreeLevels tree;
    for (const auto& [net, level] : netLevels) {
      const ClockSubNet* subNet = treeNets.at(net);
      if (subNet && subNet->isLeafLevel() && !feedsSubTree.contains(net)) {
        // Leaf net: it only drives sinks, so it never takes a NDR.
        continue;
      }
      tree.nets.emplace_back(net, level);
      tree.maxLevel = std::max(tree.maxLevel, level);
    }
    if (!tree.nets.empty()) {
      trees.push_back(std::move(tree));
    }
  };

  // Each top level tree is a tree of its own.  Sub trees are picked up by the
  // traversal, but seed any that the traversal could not reach so that they
  // still get a NDR.
  for (const auto& builder : builders_) {
    if (builder->getParent() == nullptr && builder->getClock().getNetObj()
        && !visited.contains(builder->getClock().getNetObj())) {
      walkTree(builder->getClock().getNetObj());
    }
  }
  for (const auto& builder : builders_) {
    odb::dbNet* rootNet = builder->getClock().getNetObj();
    if (rootNet && !visited.contains(rootNet)) {
      // clang-format off
      debugPrint(logger_, CTS, "ndr", 1, "Clock net {} is not reachable from "
          "the root of its clock tree, numbering its levels from 0",
          rootNet->getName());
      // clang-format on
      walkTree(rootNet);
    }
  }

  return trees;
}

// Create the 2X spacing non-default rule in *block*, not tech
odb::dbTechNonDefaultRule* TritonCTS::createClockNDR()
{
  char ruleName[64];
  int ruleIndex = 0;
  odb::dbTechNonDefaultRule* clockNDR = nullptr;

  while (ruleIndex >= 0) {
    snprintf(ruleName, 64, "CTS_NDR_%d", ruleIndex++);
    clockNDR = odb::dbTechNonDefaultRule::create(block_, ruleName);
    if (clockNDR) {
      break;
    }
  }
  assert(clockNDR != nullptr);

  // define NDR for all routing layers
  odb::dbTech* tech = db_->getTech();
  for (int i = 1; i <= tech->getRoutingLayerCount(); i++) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(i);
    // Backside routing layers (BPR, BM*, BRDL) are not clock-routing
    // targets; clock trees live on the frontside. Skip them so we do
    // not create NDR rules whose widths/spacings are derived from
    // backside design rules and would never apply to a clock net.
    if (layer->isBackside()) {
      continue;
    }
    odb::dbTechLayerRule* layerRule = clockNDR->getLayerRule(layer);
    if (!layerRule) {
      layerRule = odb::dbTechLayerRule::create(clockNDR, layer);
    }
    assert(layerRule != nullptr);

    const int default_width = layer->getWidth();
    const int default_space = layer->getPitch() - default_width;

    // If width or space is 0, something is not right
    if (default_width <= 0 || default_space <= 0) {
      logger_->error(CTS,
                     208,
                     "Clock NDR settings for layer {}: defaultSpace: {}, "
                     "defaultWidth: {}",
                     layer->getName(),
                     default_space,
                     default_width);
    }

    // Set NDR settings
    const int ndr_width = default_width;
    layerRule->setWidth(ndr_width);
    const int ndr_space = 2 * default_space;
    layerRule->setSpacing(ndr_space);

    debugPrint(logger_,
               CTS,
               "ndr",
               1,
               "  NDR rule set to layer {} {} as space={} width={} vs. default "
               "space={} width={}",
               i,
               layer->getName(),
               layerRule->getSpacing(),
               layerRule->getWidth(),
               default_space,
               default_width);
  }

  return clockNDR;
}

// Apply the 2X spacing non-default rule to the clock nets selected by the
// strategy in use.  Levels are counted from the root of each clock tree, so
// the deeper a net sits the less likely it is to get a NDR.
void TritonCTS::writeClockNDRsToDb()
{
  const std::vector<ClockTreeLevels> trees = computeClockTreeLevels();
  odb::dbTechNonDefaultRule* clockNDR = nullptr;
  int clkNets = 0;

  for (const ClockTreeLevels& tree : trees) {
    int maxNdrLevel = 0;
    switch (options_->getApplyNdr()) {
      case CtsOptions::NdrStrategy::ROOT_ONLY:
        // Root trunk only.
        maxNdrLevel = 0;
        break;
      case CtsOptions::NdrStrategy::HALF:
        // First half of the levels, rounded up on an odd level count.
        maxNdrLevel = (tree.maxLevel + 2) / 2 - 1;
        break;
      case CtsOptions::NdrStrategy::FULL:
        // Everything but the leaf nets.
        maxNdrLevel = tree.maxLevel;
        break;
      case CtsOptions::NdrStrategy::NONE:
        // Should not be called
        return;
    }

    // clang-format off
    debugPrint(logger_, CTS, "ndr", 1, "Clock tree rooted at {} has {} levels "
        "without the leaf nets, applying NDR to levels 0-{}",
        tree.nets.front().first->getName(), tree.maxLevel + 1, maxNdrLevel);
    // clang-format on

    for (const auto& [net, level] : tree.nets) {
      if (level > maxNdrLevel) {
        continue;
      }
      if (clockNDR == nullptr) {
        clockNDR = createClockNDR();
      }
      net->setNonDefaultRule(clockNDR);
      ++clkNets;
      // clang-format off
      debugPrint(logger_, CTS, "ndr", 1,
          "Applied NDR to: {} (level {})", net->getName(), level);
      // clang-format on
    }
  }

  if (clockNDR) {
    debugPrint(logger_,
               CTS,
               "ndr",
               1,
               "Non-default rule {} for double spacing has been applied to {} "
               "clock nets",
               clockNDR->getName(),
               clkNets);
  }
}

std::pair<int, int> TritonCTS::branchBufferCount(ClockInst* inst,
                                                 int bufCounter,
                                                 Clock& clockNet)
{
  odb::dbInst* sink = inst->getDbInst();
  odb::dbITerm* outITerm = sink->getFirstOutput();
  int minPath = std::numeric_limits<int>::max();
  int maxPath = std::numeric_limits<int>::min();
  for (odb::dbITerm* sinkITerms : outITerm->getNet()->getITerms()) {
    if (sinkITerms != outITerm) {
      ClockInst* clockInst
          = clockNet.findClockByName(sinkITerms->getInst()->getName());
      if (clockInst == nullptr) {
        int newResult = bufCounter + 1;
        maxPath = std::max(newResult, maxPath);
        minPath = std::min(newResult, minPath);
      } else {
        std::pair<int, int> newResults
            = branchBufferCount(clockInst, bufCounter + 1, clockNet);
        minPath = std::min(newResults.first, minPath);
        maxPath = std::max(newResults.second, maxPath);
      }
    }
  }
  std::pair<int, int> results(minPath, maxPath);
  return results;
}

// Called once CTS has decided to build a tree on the net and before it
// changes it. Every input pin on the net is disconnected when the tree is
// written (disconnectAllSinksFromNet), and odb refuses to disconnect a pin
// of a dont_touch instance (ODB-0370). Say so here rather than fail in odb
// with the tree half built.
void TritonCTS::checkDontTouchSinks(odb::dbNet* net, const Clock& clockNet)
{
  std::vector<odb::dbITerm*> dont_touch_pins;
  for (odb::dbITerm* iterm : net->getITerms()) {
    if (iterm->getIoType() == odb::dbIoType::INPUT
        && iterm->getInst()->isDoNotTouch()) {
      dont_touch_pins.push_back(iterm);
    }
  }
  if (!dont_touch_pins.empty()) {
    logger_->error(CTS,
                   137,
                   "Clock net {} has {} input pin(s) of dont_touch instances, "
                   "which clock tree synthesis would have to reconnect; the "
                   "first is {}. Remove dont_touch from them, or skip the net "
                   "with -skip_nets.",
                   clockNet.getName(),
                   dont_touch_pins.size(),
                   dont_touch_pins.front()->getName());
  }
}

void TritonCTS::disconnectAllSinksFromNet(odb::dbNet* net)
{
  odb::dbSet<odb::dbITerm> iterms = net->getITerms();
  for (odb::dbITerm* iterm : iterms) {
    if (iterm->getIoType() == odb::dbIoType::INPUT) {
      iterm->disconnect();
    }
  }
}

void TritonCTS::disconnectAllPinsFromNet(odb::dbNet* net)
{
  odb::dbSet<odb::dbITerm> iterms = net->getITerms();
  for (odb::dbITerm* iterm : iterms) {
    iterm->disconnect();
  }
}

void TritonCTS::checkUpstreamConnections(odb::dbNet* net)
{
  while (net->getITermCount() <= 1) {
    // Net is incomplete, only 1 pin.
    odb::dbITerm* firstITerm = net->get1stITerm();
    if (firstITerm == nullptr) {
      disconnectAllPinsFromNet(net);
      odb::dbNet::destroy(net);
      break;
    }
    odb::dbInst* bufferInst = firstITerm->getInst();
    odb::dbITerm* driverInputPin = getFirstInput(bufferInst);
    disconnectAllPinsFromNet(net);
    odb::dbNet::destroy(net);
    net = driverInputPin->getNet();
    ++numFixedNets_;
    --numClkNets_;
    odb::dbInst::destroy(bufferInst);
  }
}

void TritonCTS::createClockBuffers(Clock& clockNet, odb::dbModule* parent)
{
  unsigned numBuffers = 0;
  clockNet.forEachClockBuffer([&](ClockInst& inst) {
    odb::dbMaster* master = db_->findMaster(inst.getMaster().c_str());
    odb::dbInst* newInst = odb::dbInst::create(
        block_, master, inst.getName().c_str(), false, parent);
    newInst->setSourceType(odb::dbSourceType::TIMING);
    inst.setInstObj(newInst);
    inst2clkbuf_[newInst] = &inst;
    inst.setInputPinObj(getFirstInput(newInst));
    newInst->setLocation(inst.getX(), inst.getY());
    newInst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    ++numBuffers;
  });
  logger_->info(CTS, 18, "    Created {} clock buffers.", numBuffers);
  int totalBuffers = options_->getNumBuffersInserted() + numBuffers;
  options_->setNumBuffersInserted(totalBuffers);
}

odb::dbITerm* TritonCTS::getFirstInput(odb::dbInst* inst) const
{
  odb::dbSet<odb::dbITerm> iterms = inst->getITerms();
  for (odb::dbITerm* iterm : iterms) {
    if (iterm->isInputSignal()) {
      return iterm;
    }
  }

  return nullptr;
}

odb::dbITerm* TritonCTS::getSingleOutput(odb::dbInst* inst,
                                         odb::dbITerm* input) const
{
  odb::dbSet<odb::dbITerm> iterms = inst->getITerms();
  odb::dbITerm* output = nullptr;
  for (odb::dbITerm* iterm : iterms) {
    if (iterm != input && iterm->isOutputSignal()) {
      odb::dbNet* net = iterm->getNet();
      if (net) {
        if (staClockNets_.find(net) != staClockNets_.end()) {
          output = iterm;
          break;
        }
      }
    }
  }
  return output;
}
bool TritonCTS::masterExists(const std::string& master) const
{
  return db_->findMaster(master.c_str());
};

void TritonCTS::findClockRoots(sta::Clock* clk,
                               odb::PtrSet<odb::dbNet>& clockNets)
{
  std::vector<odb::dbNet*> skipNets = options_->getSkipNets();
  for (const sta::Pin* pin : clk->leafPins()) {
    odb::dbITerm* instTerm;
    odb::dbBTerm* port;
    odb::dbModITerm* moditerm;
    network_->staToDb(pin, instTerm, port, moditerm);
    odb::dbNet* net = instTerm ? instTerm->getNet() : port->getNet();
    if (std::ranges::find(skipNets, net) != skipNets.end()) {
      logger_->warn(CTS,
                    42,
                    "Skipping root net {}, specified by the user...",
                    net->getName());
      continue;
    }
    clockNets.insert(net);
  }
}

float TritonCTS::getInputPinCap(odb::dbITerm* iterm)
{
  odb::dbInst* inst = iterm->getInst();
  sta::Cell* masterCell = network_->dbToSta(inst->getMaster());
  sta::LibertyCell* libertyCell = network_->libertyCell(masterCell);
  if (!libertyCell) {
    return 0.0;
  }

  sta::LibertyPort* inputPort
      = libertyCell->findLibertyPort(iterm->getMTerm()->getConstName());
  if (inputPort) {
    return inputPort->capacitance();
  }

  return 0.0;
}

// ---- clock gate sinks ----

// The register clock pins a placed clock gate drives; empty when it drives
// anything else, or CTS cannot size the gate or must leave it or its output
// net alone.
TritonCTS::ClockPins TritonCTS::registerClockPins(odb::dbITerm* gateClockPin)
{
  odb::dbInst* gate = gateClockPin->getInst();
  sta::LibertyCell* cell
      = network_->libertyCell(network_->dbToSta(gate->getMaster()));
  if (!gate->isPlaced() || gate->isFixed() || gate->isDoNotTouch()
      || cell == nullptr || !cell->isClockGate()
      || clockGateCells(gate).empty()) {
    return {};
  }
  sta::LibertyPort* port
      = cell->findLibertyPort(gateClockPin->getMTerm()->getConstName());
  odb::dbITerm* out = gate->getFirstOutput();
  odb::dbNet* net = out ? out->getNet() : nullptr;
  if (port == nullptr || !port->isClockGateClock() || net == nullptr
      || !net->getBTerms().empty() || clockRootNets_.contains(net)
      || isFrozenClockNet(net) || isClockSource(out)) {
    return {};
  }
  ClockPins clockPins;
  for (odb::dbITerm* load : net->getITerms()) {
    if (load == out) {
      continue;
    }
    if (!load->isInputSignal() || load->getInst()->isBlock() || !isSink(load)) {
      return {};
    }
    int x, y;
    computeITermPosition(load, x, y);
    clockPins.emplace_back(odb::Point(x, y), load);
  }
  return clockPins;
}

odb::Rect TritonCTS::boundingBox(const ClockPins& clockPins,
                                 size_t begin,
                                 size_t end)
{
  odb::Rect bbox;
  bbox.mergeInit();
  for (size_t i = begin; i < end; i++) {
    bbox.merge(clockPins[i].first);
  }
  return bbox;
}

bool TritonCTS::fitsSinkCluster(const CtsOptions& options,
                                size_t count,
                                const odb::Rect& bbox) const
{
  return count <= options.getSinkClusteringSize()
         && bbox.dx() + bbox.dy()
                <= options.getMaxDiameter() * block_->getDbUnitsPerMicron();
}

// Halves the register clock pins along the longer bbox side until each part
// fits a sink cluster. Empty when a single pin does not fit.
std::vector<TritonCTS::ClockPinPart> TritonCTS::partitionClockPins(
    ClockPins& clockPins,
    const CtsOptions& options) const
{
  std::vector<ClockPinPart> parts;
  std::vector<std::pair<size_t, size_t>> todo{{0, clockPins.size()}};
  while (!todo.empty()) {
    const auto [lo, hi] = todo.back();
    todo.pop_back();
    const odb::Rect bbox = boundingBox(clockPins, lo, hi);
    if (fitsSinkCluster(options, hi - lo, bbox)) {
      parts.push_back({.begin = lo, .end = hi, .box = bbox});
      continue;
    }
    // Only a cluster size of 0 rejects a single pin.
    if (hi - lo == 1) {
      return {};
    }
    const bool byX = bbox.dx() >= bbox.dy();
    const size_t mid = lo + (hi - lo) / 2;
    std::nth_element(clockPins.begin() + lo,
                     clockPins.begin() + mid,
                     clockPins.begin() + hi,
                     [byX](const auto& a, const auto& b) {
                       return byX ? a.first.x() < b.first.x()
                                  : a.first.y() < b.first.y();
                     });
    todo.emplace_back(lo, mid);
    todo.emplace_back(mid, hi);
  }
  return parts;
}

// A placed clock gate that fits one sink cluster with its register clock pins
// becomes a sink of its parent tree and drives them directly, instead of
// rooting a subtree of its own.
bool TritonCTS::isClockGateSink(odb::dbITerm* gateClockPin)
{
  const ClockPins clockPins = registerClockPins(gateClockPin);
  if (clockPins.empty()) {
    return false;
  }
  odb::Rect bbox = boundingBox(clockPins, 0, clockPins.size());
  bbox.merge(gateClockPin->getInst()->getLocation());
  return fitsSinkCluster(*options_, clockPins.size(), bbox);
}

bool TritonCTS::isFrozenClockNet(odb::dbNet* net)
{
  const std::vector<odb::dbNet*> skipNets = options_->getSkipNets();
  return net->isDoNotTouch() || net->isSpecial()
         || std::ranges::find(skipNets, net) != skipNets.end();
}

// Like initOneClockTree, stops at a pin that an SDC clock is defined on.
bool TritonCTS::isClockSource(odb::dbITerm* pin)
{
  const sta::Pin* staPin = network_->dbToSta(pin);
  return std::ranges::any_of(openSta_->modes(), [staPin](sta::Mode* mode) {
    return mode->sdc()->isLeafPinClock(staPin);
  });
}

void TritonCTS::splitClockGatesToClusters(
    odb::dbNet* clkNet,
    std::set<odb::Point>& occupiedPositions,
    std::unordered_set<odb::dbNet*>& visitedNets)
{
  if (!visitedNets.insert(clkNet).second || isFrozenClockNet(clkNet)) {
    return;
  }
  const auto nonSinkLoads = [this, clkNet] {
    std::vector<odb::dbITerm*> loads;
    for (odb::dbITerm* iterm : clkNet->getITerms()) {
      if (iterm->isInputSignal() && !isSink(iterm)) {
        loads.push_back(iterm);
      }
    }
    return loads;
  };
  for (odb::dbITerm* iterm : nonSinkLoads()) {
    splitClockGateToClusters(iterm, occupiedPositions);
  }
  // Clones were connected to clkNet, so collect its loads again.
  for (odb::dbITerm* iterm : nonSinkLoads()) {
    if (isClockGateSink(iterm)) {
      clockGateSinks_.insert(iterm->getInst());
      continue;
    }
    odb::dbITerm* out = getSingleOutput(iterm->getInst(), iterm);
    if (out && out->getNet() && !isClockSource(out)) {
      splitClockGatesToClusters(out->getNet(), occupiedPositions, visitedNets);
    }
  }
}

// The gate keeps the part nearest to it, moving to its center when out of
// reach, and a clone at the center of each other part drives that part.
void TritonCTS::splitClockGateToClusters(
    odb::dbITerm* gateClockPin,
    std::set<odb::Point>& occupiedPositions)
{
  odb::dbInst* gate = gateClockPin->getInst();
  ClockPins clockPins = registerClockPins(gateClockPin);
  if (clockPins.empty()) {
    return;
  }
  for (odb::dbITerm* iterm : gate->getITerms()) {
    if (iterm->isInputSignal() && iterm->getNet()
        && iterm->getNet()->isDoNotTouch()) {
      return;
    }
  }
  for (const auto& [point, pin] : clockPins) {
    if (pin->getInst()->isDoNotTouch()) {
      return;
    }
  }

  const std::vector<ClockPinPart> parts
      = partitionClockPins(clockPins, *options_);
  if (parts.empty()) {
    return;
  }

  const odb::Point gatePos = gate->getLocation();
  const ClockPinPart& kept = *std::ranges::min_element(
      parts, {}, [gatePos](const ClockPinPart& part) {
        return odb::Point::manhattanDistance(part.box.center(), gatePos);
      });
  odb::Rect reach = kept.box;
  reach.merge(gatePos);
  if (!fitsSinkCluster(*options_, kept.end - kept.begin, reach)) {
    resolveLocationCollision(gate, kept.box.center(), occupiedPositions);
  }
  if (parts.size() < 2) {
    return;
  }

  odb::dbModule* module
      = gate->getModule() ? gate->getModule() : block_->getTopModule();
  sta::Instance* scope = network_->getOwningInstanceParent(
      network_->dbToSta(gate->getFirstOutput()));
  const std::string localName = network_->name(network_->dbToSta(gate));
  const odb::dbNameUniquifyType uniquify
      = odb::dbNameUniquifyType::ALWAYS_WITH_UNDERSCORE;
  for (const ClockPinPart& part : parts) {
    if (&part == &kept) {
      continue;
    }
    odb::dbNet* cloneNet = network_->staToDb(
        network_->makeNet("splitnet_" + localName, scope, uniquify));
    cloneNet->setSigType(odb::dbSigType::CLOCK);
    staClockNets_.insert(cloneNet);
    odb::dbInst* clone = odb::dbInst::create(block_,
                                             gate->getMaster(),
                                             ("splitgate_" + localName).c_str(),
                                             uniquify,
                                             module);
    clone->setSourceType(odb::dbSourceType::TIMING);
    connectClone(gate, clone, cloneNet);
    for (size_t i = part.begin; i < part.end; i++) {
      moveSinkToClone(clockPins[i].second, clone, scope);
    }
    resolveLocationCollision(clone, part.box.center(), occupiedPositions);
  }
  splitGateCount_++;
  splitGateCloneCount_ += parts.size() - 1;
}

// Cells equivalent to the gate's that CTS may put in its place, regardless of
// the rsz sizing limits.
std::vector<sta::LibertyCell*> TritonCTS::clockGateCells(odb::dbInst* gate)
{
  std::vector<sta::LibertyCell*> cells;
  sta::LibertyCell* cell = network_->libertyCell(network_->dbToSta(gate));
  sta::LibertyCellSeq* equivs = cell ? resizer_->equivCells(cell) : nullptr;
  if (equivs == nullptr) {
    return cells;
  }
  for (sta::LibertyCell* equiv : *equivs) {
    odb::dbMaster* master = network_->staToDb(equiv);
    if (master != nullptr && !resizer_->dontUse(equiv)
        && master->getSite() == gate->getMaster()->getSite()
        && (!resizer_->matchCellFootprint()
            || equiv->footprint() == cell->footprint())
        && (cell->userFunctionClass().empty()
            || equiv->userFunctionClass() == cell->userFunctionClass())) {
      cells.push_back(equiv);
    }
  }
  return cells;
}

// Sizes each clock gate sink to the smallest equivalent cell whose drive
// resistance on its cluster matches the sink buffer's on a full cluster, in
// the sink buffer's VT when available.
void TritonCTS::resizeClockGateSinks()
{
  odb::dbMaster* sinkMaster
      = db_->findMaster(options_->getSinkBuffer().c_str());
  sta::LibertyCell* sinkCell
      = sinkMaster ? network_->libertyCell(network_->dbToSta(sinkMaster))
                   : nullptr;
  if (clockGateSinks_.empty() || sinkCell == nullptr || !sinkCell->isBuffer()) {
    return;
  }
  const float sinkRes = resizer_->bufferDriveResistance(sinkCell);
  const int sinkVt = resizer_->cellVTType(sinkMaster).vt_index;
  const double wireCapPerDbu
      = estimate_parasitics_->wireClkCapacitance(openSta_->cmdScene())
        / (block_->getDbUnitsPerMicron() * 1e6);
  const double fullSpan
      = options_->getMaxDiameter() * block_->getDbUnitsPerMicron();

  const auto vtOf = [this](sta::LibertyCell* cell) {
    return resizer_->cellVTType(network_->staToDb(cell)).vt_index;
  };

  int resized = 0;
  for (odb::dbInst* gate : clockGateSinks_) {
    sta::Instance* staInst = network_->dbToSta(gate);
    sta::LibertyCell* cell = network_->libertyCell(staInst);
    if (cell == nullptr || gate->isDoNotTouch() || gate->isFixed()) {
      continue;
    }
    odb::dbITerm* out = gate->getFirstOutput();
    double pinCap = 0;
    odb::Rect bbox;
    bbox.mergeInit();
    for (odb::dbITerm* iterm : out->getNet()->getITerms()) {
      int x, y;
      computeITermPosition(iterm, x, y);
      bbox.merge(odb::Point(x, y));
      if (iterm != out) {
        pinCap += getInputPinCap(iterm);
      }
    }
    const int loads = out->getNet()->getITermCount() - 1;
    const double loadCap = pinCap + wireCapPerDbu * (bbox.dx() + bbox.dy());
    const double fullCap = options_->getSinkClusteringSize() * pinCap / loads
                           + wireCapPerDbu * fullSpan;
    const double targetRes = sinkRes * fullCap / loadCap;

    // Like clock buffers, gate sinks take the tree's VT.
    const std::vector<sta::LibertyCell*> candidates = clockGateCells(gate);
    const bool hasSinkVt = std::ranges::any_of(
        candidates, [&](sta::LibertyCell* c) { return vtOf(c) == sinkVt; });
    const int vt = hasSinkVt ? sinkVt : vtOf(cell);
    sta::LibertyCell* best = nullptr;
    int64_t bestArea = 0;
    sta::LibertyCell* strongest = nullptr;
    float strongestRes = 0;
    for (sta::LibertyCell* candidate : candidates) {
      if (vtOf(candidate) != vt) {
        continue;
      }
      const float res = resizer_->cellDriveResistance(candidate);
      const int64_t area = network_->staToDb(candidate)->getArea();
      if (strongest == nullptr || res < strongestRes) {
        strongest = candidate;
        strongestRes = res;
      }
      if (res <= targetRes && (best == nullptr || area < bestArea)) {
        best = candidate;
        bestArea = area;
      }
    }
    if (best == nullptr) {
      best = strongest;
    }
    if (best != nullptr && best != cell
        && resizer_->replaceCell(staInst, best, false)) {
      resized++;
    }
  }
  logger_->info(CTS,
                232,
                "Resized {} of {} clock gate sinks to drive like {}.",
                resized,
                clockGateSinks_.size(),
                sinkCell->name());
}

bool TritonCTS::isSink(odb::dbITerm* iterm)
{
  odb::dbInst* inst = iterm->getInst();
  sta::Cell* masterCell = network_->dbToSta(inst->getMaster());
  sta::LibertyCell* libertyCell = network_->libertyCell(masterCell);
  if (!libertyCell) {
    return true;
  }

  if (inst->isBlock()) {
    return true;
  }

  sta::LibertyPort* inputPort
      = libertyCell->findLibertyPort(iterm->getMTerm()->getConstName());
  if (inputPort) {
    return inputPort->isRegClk();
  }

  return false;
}

bool TritonCTS::hasInsertionDelay(odb::dbInst* inst, odb::dbMTerm* mterm)
{
  if (options_->insertionDelayEnabled()) {
    sta::LibertyCell* libCell = network_->libertyCell(network_->dbToSta(inst));
    if (libCell) {
      sta::LibertyPort* libPort
          = libCell->findLibertyPort(mterm->getConstName());
      if (libPort) {
        const float rise = libPort->clkTreeDelay(
            0.0, sta::RiseFall::rise(), sta::MinMax::max());
        const float fall = libPort->clkTreeDelay(
            0.0, sta::RiseFall::fall(), sta::MinMax::max());

        if (rise != 0 || fall != 0) {
          return true;
        }
      }
    }
  }
  return false;
}

double TritonCTS::computeInsertionDelay(const std::string& name,
                                        odb::dbInst* inst,
                                        odb::dbMTerm* mterm)
{
  double insDelayPerMicron = 0.0;

  if (!options_->insertionDelayEnabled()) {
    return insDelayPerMicron;
  }

  sta::LibertyCell* libCell = network_->libertyCell(network_->dbToSta(inst));
  if (libCell) {
    sta::LibertyPort* libPort = libCell->findLibertyPort(mterm->getConstName());
    if (libPort) {
      const float rise = libPort->clkTreeDelay(
          0.0, sta::RiseFall::rise(), sta::MinMax::max());
      const float fall = libPort->clkTreeDelay(
          0.0, sta::RiseFall::fall(), sta::MinMax::max());

      if (rise != 0 || fall != 0) {
        // use average of max rise and max fall
        // TODO: do we need to look at min insertion delays?
        double delayPerSec = (rise + fall);
        if (rise != 0 && fall != 0) {
          delayPerSec /= 2.0;
        }
        // convert delay to length because HTree uses lengths
        sta::Scene* corner = openSta_->cmdScene();
        double capPerMicron
            = estimate_parasitics_->wireSignalCapacitance(corner) * 1e-6;
        double resPerMicron
            = estimate_parasitics_->wireSignalResistance(corner) * 1e-6;
        if (sta::fuzzyEqual(capPerMicron, 1e-18)
            || sta::fuzzyEqual(resPerMicron, 1e-18)) {
          logger_->warn(CTS,
                        203,
                        "Insertion delay cannot be used because unit "
                        "capacitance or unit resistance is zero.  Check "
                        "layer RC settings.");
          return 0.0;
        }
        insDelayPerMicron = delayPerSec / (capPerMicron * resPerMicron);
        // clang-format off
          debugPrint(logger_, CTS, "clustering", 1, "sink {} has ins "
                     "delay={:.2e} and micron leng={:0.1f} dbUnits/um={}",
                     name, delayPerSec, insDelayPerMicron,
                     block_->getDbUnitsPerMicron());
          debugPrint(logger_, CTS, "clustering", 1, "capPerMicron={:.2e} "
                     "resPerMicron={:.2e}", capPerMicron, resPerMicron);
        // clang-format on
      }
    }
  }
  return insDelayPerMicron;
}

static float getInputCap(const sta::LibertyCell* cell)
{
  sta::LibertyPort *in, *out;
  cell->bufferPorts(in, out);
  if (in != nullptr) {
    return in->capacitance();
  }
  return 0.0;
}

static sta::LibertyCell* findBestDummyCell(
    const std::vector<sta::LibertyCell*>& dummyCandidates,
    float deltaCap)
{
  float minDiff = std::numeric_limits<float>::max();
  sta::LibertyCell* bestCell = nullptr;
  for (sta::LibertyCell* cell : dummyCandidates) {
    float diff = std::abs(getInputCap(cell) - deltaCap);
    if (diff < minDiff) {
      minDiff = diff;
      bestCell = cell;
    }
  }
  return bestCell;
}

int TritonCTS::writeDummyLoadsToDb(Clock& clockNet,
                                   std::unordered_set<odb::dbInst*>& dummies)
{
  // Traverse clock tree and compute ideal output caps for clock
  // buffers in the same level
  if (!computeIdealOutputCaps(clockNet)) {
    // No cap adjustment is needed
    return 0;
  }

  // Find suitable candidate cells for dummy loads
  std::vector<sta::LibertyCell*> dummyCandidates;
  findCandidateDummyCells(dummyCandidates);

  int nDummies = 0;
  clockNet.forEachSubNet([&](ClockSubNet& subNet) {
    subNet.forEachSink([&](ClockInst* inst) {
      if (inst->isClockBuffer()
          && !sta::fuzzyEqual(inst->getOutputCap(),
                              inst->getIdealOutputCap())) {
        odb::dbInst* dummyInst
            = insertDummyCell(clockNet, inst, dummyCandidates);
        if (dummyInst != nullptr) {
          dummies.insert(dummyInst);
          nDummies++;
        }
      }
    });
  });

  if (logger_->debugCheck(utl::CTS, "dummy load", 1)) {
    printClockNetwork(clockNet);
  }
  return nDummies;
}

// Return true if any clock buffers need cap adjustment; false otherwise
bool TritonCTS::computeIdealOutputCaps(Clock& clockNet)
{
  bool needAdjust = false;

  // pass 1: compute actual output caps seen by each clock instance
  clockNet.forEachSubNet([&](ClockSubNet& subNet) {
    // build driver -> subNet map
    ClockInst* driver = subNet.getDriver();
    driver2subnet_[driver] = &subNet;
    float sinkCapTotal = 0.0;
    subNet.forEachSink([&](ClockInst* inst) {
      odb::dbITerm* inputPin = inst->isClockBuffer()
                                   ? getFirstInput(inst->getDbInst())
                                   : inst->getDbInputPin();
      float cap = getInputPinCap(inputPin);
      // TODO: include wire caps?
      sinkCapTotal += cap;
    });
    driver->setOutputCap(sinkCapTotal);
  });

  // pass 2: compute ideal output caps for perfectly balanced tree
  clockNet.forEachSubNet([&](const ClockSubNet& subNet) {
    ClockInst* driver = subNet.getDriver();
    float maxCap = std::numeric_limits<float>::min();
    subNet.forEachSink([&](ClockInst* inst) {
      if (inst->isClockBuffer() && inst->getOutputCap() > maxCap) {
        maxCap = inst->getOutputCap();
      }
    });
    subNet.forEachSink([&](ClockInst* inst) {
      if (inst->isClockBuffer()) {
        inst->setIdealOutputCap(maxCap);
        float cap = inst->getOutputCap();
        if (!sta::fuzzyEqual(cap, maxCap)) {
          needAdjust = true;
          // clang-format off
          debugPrint(logger_, CTS, "dummy load", 1, "{} => {} "
                     "cap:{:0.2e} idealCap:{:0.2e} delCap:{:0.2e}",
                     driver->getName(), inst->getName(), cap, maxCap,
                     maxCap-cap);
          // clang-format on
        }
      }
    });
  });

  return needAdjust;
}

// Find clock buffers and inverters to use as dummy loads
void TritonCTS::findCandidateDummyCells(
    std::vector<sta::LibertyCell*>& dummyCandidates)
{
  // Add existing buffer list
  for (const std::string& buffer : options_->getBufferList()) {
    odb::dbMaster* master = db_->findMaster(buffer.c_str());

    if (master) {
      sta::Cell* masterCell = network_->dbToSta(master);
      if (masterCell) {
        sta::LibertyCell* libCell = network_->libertyCell(masterCell);
        if (libCell) {
          dummyCandidates.emplace_back(libCell);
        }
      }
    }
  }

  // Add additional inverter cells
  // first, look for inverters with "is_clock_cell: true" cell attribute
  std::vector<sta::LibertyCell*> inverters;
  sta::LibertyLibraryIterator* lib_iter = network_->libertyLibraryIterator();
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    for (sta::LibertyCell* inv : *lib->inverters()) {
      if (inv->isClockCell() && resizer_->isClockCellCandidate(inv)) {
        inverters.emplace_back(inv);
        dummyCandidates.emplace_back(inv);
      }
    }
  }
  delete lib_iter;

  // second, look for all inverters with name CLKINV or clkinv
  if (inverters.empty()) {
    sta::PatternMatch patternClkInv("*CLKINV*",
                                    /* is_regexp */ true,
                                    /* nocase */ true,
                                    /* Tcl_interp* */ nullptr);
    lib_iter = network_->libertyLibraryIterator();
    while (lib_iter->hasNext()) {
      sta::LibertyLibrary* lib = lib_iter->next();
      for (sta::LibertyCell* inv :
           lib->findLibertyCellsMatching(&patternClkInv)) {
        if (inv->isInverter() && resizer_->isClockCellCandidate(inv)) {
          inverters.emplace_back(inv);
          dummyCandidates.emplace_back(inv);
        }
      }
    }
    delete lib_iter;
  }

  // third, look for all inverters with name INV or inv
  if (inverters.empty()) {
    sta::PatternMatch patternInv("*INV*",
                                 /* is_regexp */ true,
                                 /* nocase */ true,
                                 /* Tcl_interp* */ nullptr);
    lib_iter = network_->libertyLibraryIterator();
    while (lib_iter->hasNext()) {
      sta::LibertyLibrary* lib = lib_iter->next();
      for (sta::LibertyCell* inv : lib->findLibertyCellsMatching(&patternInv)) {
        if (inv->isInverter() && resizer_->isClockCellCandidate(inv)) {
          inverters.emplace_back(inv);
          dummyCandidates.emplace_back(inv);
        }
      }
    }
    delete lib_iter;
  }

  // abandon attributes & name patterns, just look for all inverters
  if (inverters.empty()) {
    lib_iter = network_->libertyLibraryIterator();
    while (lib_iter->hasNext()) {
      sta::LibertyLibrary* lib = lib_iter->next();
      for (sta::LibertyCell* inv : *lib->inverters()) {
        if (resizer_->isClockCellCandidate(inv)) {
          inverters.emplace_back(inv);
          dummyCandidates.emplace_back(inv);
        }
      }
    }
    delete lib_iter;
  }

  // Sort cells in ascending order of input cap
  std::ranges::sort(
      dummyCandidates,
      [](const sta::LibertyCell* cell1, const sta::LibertyCell* cell2) {
        const float cap1 = getInputCap(cell1);
        const float cap2 = getInputCap(cell2);
        if (cap1 != cap2) {
          return cap1 < cap2;
        }
        return cell1->id() < cell2->id();
      });

  if (logger_->debugCheck(utl::CTS, "dummy load", 1)) {
    for (const sta::LibertyCell* libCell : dummyCandidates) {
      // clang-format off
      logger_->debug(CTS, "dummy load",
                     "  {} is a dummy cell candidate with input cap={:0.3e}",
                     libCell->name(), getInputCap(libCell));
      // clang-format on
    }
  }
}

odb::dbInst* TritonCTS::insertDummyCell(
    Clock& clockNet,
    ClockInst* inst,
    const std::vector<sta::LibertyCell*>& dummyCandidates)
{
  ClockSubNet* subNet = driver2subnet_[inst];
  if (subNet->getNumSinks() == options_->getMaxFanout()) {
    return nullptr;
  }
  float deltaCap = inst->getIdealOutputCap() - inst->getOutputCap();
  sta::LibertyCell* dummyCell = findBestDummyCell(dummyCandidates, deltaCap);
  // clang-format off
  debugPrint(logger_, CTS, "dummy load", 1, "insertDummyCell {} at {}",
             inst->getName(), dummyCell->name());
  // clang-format on
  odb::dbInst* dummyInst = nullptr;
  ClockInst& dummyClock = placeDummyCell(clockNet, inst, dummyCell, dummyInst);
  if (driver2subnet_.find(inst) == driver2subnet_.end()) {
    logger_->error(
        CTS, 120, "Subnet was not found for clock buffer {}.", inst->getName());
    return nullptr;
  }
  connectDummyCell(inst, dummyInst, *subNet, dummyClock);
  return dummyInst;
}

ClockInst& TritonCTS::placeDummyCell(Clock& clockNet,
                                     const ClockInst* inst,
                                     const sta::LibertyCell* dummyCell,
                                     odb::dbInst*& dummyInst)
{
  odb::dbMaster* master = network_->staToDb(dummyCell);
  if (master == nullptr) {
    logger_->error(CTS,
                   118,
                   "No phyiscal master cell found for dummy cell {}.",
                   dummyCell->name());
  }
  std::string cellName
      = options_->getDummyLoadPrefix() + std::to_string(dummyLoadIndex_++);
  // In the module of the buffer it loads, so that it joins the buffer's
  // output net there instead of across a module boundary.
  // Its name starts with the path of that module.
  const odb::dbNameUniquifyType uniquify = odb::dbNameUniquifyType::IF_NEEDED;
  dummyInst = odb::dbInst::create(block_,
                                  master,
                                  cellName.c_str(),
                                  uniquify,
                                  inst->getDbInst()->getModule());
  dummyInst->setSourceType(odb::dbSourceType::TIMING);
  dummyInst->setLocation(inst->getX(), inst->getY());
  dummyInst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  ClockInst& dummyClock = clockNet.addClockBuffer(
      cellName, master->getName(), inst->getX(), inst->getY());
  // clang-format off
  debugPrint(logger_, CTS, "dummy load", 1, "  placed dummy instance {} at {}",
             dummyInst->getName(), dummyInst->getLocation());
  return dummyClock;
  // clang-format on
}

void TritonCTS::connectDummyCell(const ClockInst* inst,
                                 odb::dbInst* dummyInst,
                                 ClockSubNet& subNet,
                                 ClockInst& dummyClock)
{
  odb::dbInst* sinkInst = inst->getDbInst();
  if (sinkInst == nullptr) {
    logger_->error(
        CTS, 119, "Phyiscal instance {} is not found.", inst->getName());
  }
  odb::dbITerm* iTerm = sinkInst->getFirstOutput();
  odb::dbNet* sinkNet = iTerm->getNet();
  odb::dbITerm* dummyInputPin = getFirstInput(dummyInst);
  dummyInputPin->connect(sinkNet);
  // As for a sink: without it the hierarchical view leaves the dummy
  // load off the net, and its capacitance is not seen once the database
  // is read back.
  if (network_->hasHierarchy()) {
    sinkNet->hierarchicalConnect(iTerm, dummyInputPin, sinkNet->getConstName());
  }
  dummyClock.setInputPinObj(dummyInputPin);
  subNet.addInst(dummyClock);
}

void TritonCTS::printClockNetwork(const Clock& clockNet) const
{
  clockNet.forEachSubNet([&](const ClockSubNet& subNet) {
    ClockInst* driver = subNet.getDriver();
    logger_->report("{} has {} sinks", driver->getName(), subNet.getNumSinks());
    subNet.forEachSink([&](const ClockInst* inst) {
      logger_->report("{} -> {}", driver->getName(), inst->getName());
    });
  });
}

void TritonCTS::setAllClocksPropagated()
{
  for (sta::Mode* mode : openSta_->modes()) {
    sta::Sdc* sdc = mode->sdc();
    for (sta::Clock* clk : sdc->clocks()) {
      // Virtual clocks model external timing and must keep their latency.
      if (clk->isVirtual()) {
        continue;
      }
      openSta_->setPropagatedClock(clk, mode);
    }
  }

  estimate_parasitics_->estimateParasitics(est::ParasiticsSrc::kPlacement);
}

void TritonCTS::repairClockNets()
{
  double max_wire_length
      = resizer_->findMaxWireLength(/* don't issue error */ false);
  if (max_wire_length > 0.0) {
    resizer_->repairClkNets(max_wire_length);
  }
}

int TritonCTS::runLatencyBalancers(double capPerDBU,
                                   double resPerDBU,
                                   bool useful_skew)
{
  int totalDelayBuff = 0;
  for (auto& builder : std::ranges::reverse_view(builders_)) {
    // Classic balancing only matters between stacked trees. Useful skew also
    // runs on a root tree without children (a flat tree, or one whose clock
    // gates are sinks), since each register has its own delay target.
    if (builder->getParent() == nullptr
        && (useful_skew || !builder->getChildren().empty())) {
      est::IncrementalParasiticsGuard parasitics_guard(estimate_parasitics_);
      LatencyBalancer balancer = LatencyBalancer(builder.get(),
                                                 options_,
                                                 logger_,
                                                 db_,
                                                 network_,
                                                 openSta_,
                                                 techChar_.get(),
                                                 capPerDBU,
                                                 resPerDBU,
                                                 useful_skew);
      totalDelayBuff += balancer.run();
    }
  }
  return totalDelayBuff;
}

double TritonCTS::getMaxDelayBufferDelay(double extra_out_cap)
{
  double max_delay = 0.0;
  for (const std::string& buffer : options_->getDlyBufferList()) {
    if (db_->findMaster(buffer.c_str()) == nullptr) {
      continue;  // liberty-only cell, cannot be instantiated
    }
    const double delay
        = techChar_->computeBufferDelay(buffer, buffer, extra_out_cap);
    if (delay <= 0.0) {
      continue;  // skip cells with no usable delay
    }
    max_delay = std::max(max_delay, delay);
  }
  return max_delay;
}

// Balance macro cell latencies with register latencies.
// This is needed only if special insertion delay handling
// is invoked.
void TritonCTS::balanceMacroRegisterLatencies()
{
  if (!options_->insertionDelayEnabled()) {
    return;
  }

  // Visit builders from bottom up such that latencies are adjusted near bottom
  // trees first
  int totalDelayBuff = 0;

  sta::Scene* corner = openSta_->cmdScene();
  // convert from per meter to per dbu
  double capPerDBU = estimate_parasitics_->wireClkCapacitance(corner) * 1e-6
                     / block_->getDbUnitsPerMicron();
  double resPerDBU = estimate_parasitics_->wireClkResistance(corner) * 1e-6
                     / block_->getDbUnitsPerMicron();

  const bool useful_skew = options_->applyUsefulSkew();

  // Pass 1: classic latency balancing (always runs).
  totalDelayBuff += runLatencyBalancers(capPerDBU, resPerDBU, false);

  if (useful_skew) {
    // Calculate useful skew for all registers on RSZ
    const double max_buf_delay = getMaxDelayBufferDelay(0.0);
    if (max_buf_delay <= 0.0) {
      logger_->warn(CTS, 300, "No usable delay buffer; skipping useful skew.");
    } else {
      rsz::Resizer::SkewBudgetOptions budget_opts;
      budget_opts.one_sided = true;
      budget_opts.paths_per_endpoint = 200;
      budget_opts.quantum = 0;
      budget_opts.max_skew = 8.0f * max_buf_delay;
      resizer_->computeSkewBudget(budget_opts);

      // Pass 2: realize the useful-skew schedule.
      const int useful_skew_buffers
          = runLatencyBalancers(capPerDBU, resPerDBU, true);
      totalDelayBuff += useful_skew_buffers;
      if (useful_skew_buffers == 0) {
        logger_->warn(CTS, 231, "No useful skew delay buffers were inserted.");
      }
    }
  }
  if (totalDelayBuff) {
    logger_->info(CTS, 37, "Total number of delay buffers: {}", totalDelayBuff);
  }
}

}  // namespace cts

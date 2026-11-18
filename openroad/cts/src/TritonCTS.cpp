// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "cts/TritonCTS.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <chrono>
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
#include "sta/PowerClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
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

  const auto cts_start = std::chrono::steady_clock::now();
  const auto char_start = std::chrono::steady_clock::now();
  setupCharacterization();
  const double char_s = std::chrono::duration<double>(
                            std::chrono::steady_clock::now() - char_start)
                            .count();
  findClockRoots();
  populateTritonCTS();
  if (builders_.empty()) {
    logger_->warn(CTS, 82, "No valid clock nets in the design.");
  } else {
    if (!options_->isModelBuffering()) {
      // Walks the LUT, which model mode does not build.
      checkCharacterization();
    }
    validateDelayModel();
    buildClockTrees();
    writeDataToDb();
    setAllClocksPropagated();
    // After parasitics are estimated, before repairClockNets() alters the tree.
    reportLoadModelAccuracy();
    reportShadowBuffering();
    if (options_->getRepairClockNets()) {
      repairClockNets();
    }
    balanceMacroRegisterLatencies();
  }

  const double cts_s = std::chrono::duration<double>(
                           std::chrono::steady_clock::now() - cts_start)
                           .count();
  // Debug rather than info: this is a wall-clock measurement, so emitting it
  // unconditionally puts a nondeterministic line into every golden log and
  // fails all 55 cts regression tests on timing noise alone.
  debugPrint(logger_,
             CTS,
             "profile",
             1,
             "CTS took {:.1f}s, of which characterization {:.1f}s ({:.0f}%).",
             cts_s,
             char_s,
             cts_s > 0.0 ? 100.0 * char_s / cts_s : 0.0);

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
  net.forEachSink([this](ClockInst& sink) {
    odb::dbITerm* pin = sink.getDbInputPin();
    if (pin && clockGateSinks_.contains(pin->getInst())) {
      sink.setClockGateSink();
    }
  });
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
    // The model path reads nothing the sweep produces; see the TechChar audit
    // in LoadDrivenBufferingPlan.md.  Characterization is 44% - 83% of CTS
    // runtime.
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
  // Built once and shared: the delay model memoizes per-cell results that are
  // expensive to recompute (maxWireLength is ~3000x a bufferDelay), and the
  // candidate list is the same for every tree.
  std::unique_ptr<ClockDelayModel> model;
  std::unique_ptr<LevelBuffering> buffering;
  if (options_->isModelBuffering()) {
    std::vector<sta::LibertyCell*> buffers;
    for (const std::string& name : options_->getBufferList()) {
      if (sta::LibertyCell* cell = network_->findLibertyCell(name.c_str())) {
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
    for (sta::LibertyCell* cell : buffers) {
      debugPrint(logger_,
                 CTS,
                 "shadow",
                 1,
                 "candidate {}: in_cap {:.4e} maxLoad {:.4e} maxWireLen {:.0f} "
                 "maxSlew {:.4e} area {:.1f}",
                 cell->name(),
                 model->inputCap(cell),
                 model->maxLoad(cell),
                 model->maxWireLength(cell),
                 model->maxSlew(cell),
                 model->area(cell));
    }
  }

  for (auto& builder : builders_) {
    builder->setTechChar(*techChar_);
    builder->setDb(db_);
    builder->setLogger(logger_);
    builder->setLevelBuffering(buffering.get());
    builder->initBlockages();
    builder->run();
  }
  if (model && logger_->debugCheck(CTS, "shadow", 1)) {
    model->reportStageUsage();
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
    const char* lib_name
        = options_->isCtsLibrarySet() ? options_->getCtsLibrary() : nullptr;
    resizer_->inferClockBufferList(lib_name, bufferList);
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
  std::string rootBuf = selectBestMaxCapBuffer(buffers, rootWireCap);
  return rootBuf;
}

void TritonCTS::setSinkBuffer(const char* buffers)
{
  std::stringstream ss(buffers);
  std::istream_iterator<std::string> begin(ss);
  std::istream_iterator<std::string> end;
  std::vector<std::string> bufferList(begin, end);
  sinkBuffers_ = std::move(bufferList);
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
  // estimate wire cap for sink buffer
  // assume sink buffer needs to drive clk buffers at two far ends of chip
  // to account for unknown pin caps
  //
  //  --------------
  //  |======x=====|
  //  |      .     |
  //  |----- .-----|
  //  |      .     |
  //  --------------
  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::Rect coreArea = block->getCoreArea();
  float sinkWireLength
      = static_cast<float>(std::max(coreArea.dx(), coreArea.dy()))
        / block->getDbUnitsPerMicron();
  sta::Scene* corner = openSta_->cmdScene();
  float sinkWireCap = estimate_parasitics_->wireSignalCapacitance(corner) * 1e-6
                      * sinkWireLength;

  std::string sinkBuf = selectBestMaxCapBuffer(buffers, sinkWireCap);
  // clang-format off
  debugPrint(logger_, CTS, "buffering", 1, "{} has been selected as sink "
             "buffer to drive sink wire cap of {:0.2e}", sinkBuf, sinkWireCap);
  // clang-format on
  return sinkBuf;
}

// pick the smallest buffer that can drive total cap
// if no such buffer exists, pick one that has the largest max cap
std::string TritonCTS::selectBestMaxCapBuffer(
    const std::vector<std::string>& buffers,
    float totalCap)
{
  std::string bestBuf, nextBestBuf;
  float bestArea = std::numeric_limits<float>::max();
  float bestCap = 0.0;

  for (const std::string& name : buffers) {
    odb::dbMaster* master = db_->findMaster(name.c_str());
    if (master == nullptr) {
      logger_->error(
          CTS, 117, "Physical master could not be found for cell '{}'", name);
    }
    sta::Cell* masterCell = network_->dbToSta(master);
    sta::LibertyCell* libCell = network_->libertyCell(masterCell);
    if (libCell == nullptr) {
      logger_->error(
          CTS, 112, "Liberty cell could not be found for cell '{}'", name);
    }
    sta::LibertyPort *in, *out;
    libCell->bufferPorts(in, out);
    float area = libCell->area();
    float maxCap = 0.0;
    bool maxCapExists = false;
    out->capacitanceLimit(sta::MinMax::max(), maxCap, maxCapExists);
    if (!maxCapExists) {
      // capacitanceLimit leaves maxCap undefined when there is no limit
      maxCap = 0.0;
    }
    // clang-format off
    debugPrint(logger_, CTS, "buffering", 1, "{} has cap limit:{}"
               " vs. total cap:{}, derate:{}", name,
               maxCap * (float) options_->getSinkBufferMaxCapDerate(), totalCap,
               options_->getSinkBufferMaxCapDerate());
    // clang-format on
    if (maxCapExists
        && ((maxCap * options_->getSinkBufferMaxCapDerate()) > totalCap)
        && area < bestArea) {
      bestBuf = name;
      bestArea = area;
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
  if (bestBuf.empty()) {
    bestBuf = std::move(nextBestBuf);
  }

  return bestBuf;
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
      std::string newBufName
          = "clone_" + std::to_string(nClones) + "_" + icgName;
      odb::dbMaster* master = icgTerm->getInst()->getMaster();

      // fix: make buffer in same hierarchical module as driver
      clone = odb::dbInst::create(
          block_, master, newBufName.c_str(), false, module);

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
  if (network_->getOwningInstanceParent(network_->dbToSta(sink)) != scope) {
    network_->hierarchicalConnect(
        output, sink, output->getNet()->getName().c_str());
  }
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

  if (!options_->insertionDelayEnabled() || macroSinks.empty()
      || registerSinks.empty()) {
    // There is no need for separate clock trees
    for (odb::dbITerm* iterm : firstNet->getITerms()) {
      odb::dbInst* inst = iterm->getInst();
      if (iterm->isInputSignal() && inst->isPlaced()) {
        odb::dbMTerm* mterm = iterm->getMTerm();
        std::string name = std::string(inst->getConstName()) + "/"
                           + std::string(mterm->getConstName());
        int x, y;
        computeITermPosition(iterm, x, y);
        float insDelay = computeInsertionDelay(name, inst, mterm);
        clockNet.addSink(name, x, y, iterm, getInputPinCap(iterm), insDelay);
      }
    }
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
  for (auto elem : sinks) {
    odb::dbInst* inst = elem.first;
    odb::dbMTerm* mterm = elem.second;
    std::string name = std::string(inst->getConstName()) + "/"
                       + std::string(mterm->getConstName());
    int x, y;
    odb::dbITerm* iterm = inst->getITerm(mterm);
    computeITermPosition(iterm, x, y);
    float insDelay = computeInsertionDelay(name, inst, mterm);
    clockNet.addSink(name, x, y, iterm, getInputPinCap(iterm), insDelay);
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

Clock TritonCTS::forkRegisterClockNetwork(
    Clock& clockNet,
    const std::vector<std::pair<odb::dbInst*, odb::dbMTerm*>>& registerSinks,
    odb::dbNet*& firstNet,
    odb::dbNet*& secondNet,
    std::string& topBufferName)
{
  // create a new clock net to drive register sinks
  std::string newClockName = clockNet.getName() + "_regs";
  secondNet = odb::dbNet::create(block_, newClockName.c_str());
  secondNet->setSigType(odb::dbSigType::CLOCK);

  sta::Pin* first_pin_driver = nullptr;
  odb::dbModule* first_net_module = network_->getNetDriverParentModule(
      network_->dbToSta(firstNet), first_pin_driver);
  (void) first_pin_driver;
  sta::Pin* second_pin_driver = nullptr;
  odb::dbModule* second_net_module = network_->getNetDriverParentModule(
      network_->dbToSta(secondNet), second_pin_driver);
  (void) second_pin_driver;
  odb::dbModule* target_module = nullptr;
  if ((first_net_module != nullptr)
      && (first_net_module == second_net_module)) {
    target_module = first_net_module;
  }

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
  odb::dbInst* clockBuf = odb::dbInst::create(
      block_, master, topBufferName.c_str(), false, target_module);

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
  Clock clockNet2(
      secondNet->getConstName(), driver, clockNet.getSdcName(), xPin, yPin);
  clockNet2.setDriverPin(outputTerm);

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
  std::string topClockInstName = "clkbuf_0_" + clockNet.getName();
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
    odb::dbNet* clkSubNet
        = odb::dbNet::create(block_, subNet.getName().c_str());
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
          network_->hierarchicalConnect(
              outputPin, inputPin, clkSubNet->getName().c_str());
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

bool TritonCTS::fitsSinkCluster(size_t count, const odb::Rect& bbox) const
{
  return count <= options_->getSinkClusteringSize()
         && bbox.dx() + bbox.dy()
                <= options_->getMaxDiameter() * block_->getDbUnitsPerMicron();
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
  return fitsSinkCluster(clockPins.size(), bbox);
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

// Halves the register clock pins along the longer bbox side until each part
// fits a sink cluster. The gate keeps the part nearest to it, moving to its
// center when out of reach, and a clone at the center of each other part
// drives that part.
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

  struct Part
  {
    size_t begin;
    size_t end;
    odb::Rect box;
  };
  std::vector<Part> parts;
  std::vector<std::pair<size_t, size_t>> todo{{0, clockPins.size()}};
  while (!todo.empty()) {
    const auto [lo, hi] = todo.back();
    todo.pop_back();
    const odb::Rect bbox = boundingBox(clockPins, lo, hi);
    if (fitsSinkCluster(hi - lo, bbox)) {
      parts.push_back({.begin = lo, .end = hi, .box = bbox});
      continue;
    }
    // Only a cluster size of 0 rejects a single pin.
    if (hi - lo == 1) {
      return;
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

  const odb::Point gatePos = gate->getLocation();
  const Part& kept
      = *std::ranges::min_element(parts, {}, [gatePos](const Part& part) {
          return odb::Point::manhattanDistance(part.box.center(), gatePos);
        });
  odb::Rect reach = kept.box;
  reach.merge(gatePos);
  if (!fitsSinkCluster(kept.end - kept.begin, reach)) {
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
  for (const Part& part : parts) {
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
  dummyInst = odb::dbInst::create(
      block_, master, cellName.c_str(), false, inst->getDbInst()->getModule());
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
    network_->hierarchicalConnect(
        iTerm, dummyInputPin, sinkNet->getConstName());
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
    if (builder->getParent() == nullptr && !builder->getChildren().empty()) {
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

// The load the timer sees on subNet: downstream pin caps plus wire parasitics.
// Returns -1 if it cannot be determined, which is not the same as a load of 0.
//
// Deliberately goes through the net's driving iterm rather than
// getSingleOutput(), which filters on staClockNets_ -- that set holds the
// pre-CTS clock nets, so it rejects every subnet CTS just created.
double TritonCTS::driverLoadCap(ClockSubNet& subNet) const
{
  odb::dbNet* net = subNet.getNetObj();
  if (net == nullptr) {
    return -1.0;
  }

  odb::dbITerm* driver = net->getFirstOutput();
  if (driver == nullptr) {
    return -1.0;
  }

  const sta::Pin* pin = network_->dbToSta(driver);
  if (pin == nullptr) {
    return -1.0;
  }

  return openSta_->graphDelayCalc()->loadCap(
      pin, openSta_->cmdScene(), sta::MinMax::max());
}

// Instrumentation for the load-driven buffering work; see
// LoadDrivenBufferingPlan.md.
//
// HTreeBuilder picks buffers top-down, before the subtree under a level
// exists, so the load a level drives is never derived from the tree:
// computeMinDelaySegment() sweeps the LUT's load axis and keeps whichever
// bucket minimizes delay (HTreeBuilder.cpp:1650,1732), and
// computeLevelTopology() then feeds that number forward as the next level's
// input cap (:1596).  There is no fanout term, no downstream wire cap and no
// sink cap anywhere in that path.  This reports the load each level was
// assumed to drive against the load actually on the tree once it is built.
//
// Must run after setAllClocksPropagated(), which writes the tree to the db and
// estimates parasitics -- both are needed before the timer can report a load.
// Must run before repairClockNets(), which would otherwise change the tree
// being measured.
void TritonCTS::reportLoadModelAccuracy()
{
  if (!logger_->debugCheck(CTS, "load model", 1)) {
    return;
  }

  for (auto& builder : builders_) {
    const std::vector<float> predicted = builder->getPredictedLevelLoads();
    if (predicted.empty()) {
      continue;
    }

    // Actual load per tree level, one entry per driver at that level.  This is
    // the timer's own number, so it includes wire parasitics and needs no
    // wirelength model of our own.
    //
    // Only one subnet per level chain gets a tree level in createClockSubNets()
    // (it is set once, on the first branch to reach that level).  Everything
    // else -- the intra-chain nets between buffers and the leaf nets feeding
    // the sinks -- comes back as level -1.  Those are bucketed separately
    // rather than dropped, because the leaf nets carry the largest loads in
    // the tree and silently omitting them would overstate the coverage here.
    std::map<int, std::vector<double>> actual;
    std::vector<double> unleveled;
    unsigned total = 0, unknown = 0;
    builder->getClock().forEachSubNet([&](ClockSubNet& subNet) {
      ++total;
      const double cap = driverLoadCap(subNet);
      if (cap < 0.0) {
        ++unknown;
        return;
      }
      const int level = subNet.getTreeLevel();
      if (level < 0) {
        unleveled.push_back(cap);
      } else {
        actual[level].push_back(cap);
      }
    });

    logger_->report("Load model accuracy, clock {} (farads):",
                    builder->getClock().getName());
    logger_->report("{:>5} {:>12} {:>6} {:>12} {:>12} {:>12} {:>10}",
                    "level",
                    "predicted",
                    "drivers",
                    "actual min",
                    "actual mean",
                    "actual max",
                    "mean/pred");

    for (int level = 0; level < static_cast<int>(predicted.size()); ++level) {
      const auto it = actual.find(level);
      if (it == actual.end() || it->second.empty()) {
        continue;
      }
      const std::vector<double>& loads = it->second;
      double lo = loads[0], hi = loads[0], sum = 0.0;
      for (const double load : loads) {
        lo = std::min(lo, load);
        hi = std::max(hi, load);
        sum += load;
      }
      const double mean = sum / loads.size();
      const double pred = predicted[level];
      logger_->report(
          "{:>5} {:>12.4e} {:>6} {:>12.4e} {:>12.4e} {:>12.4e} "
          "{:>10.2f}",
          level,
          pred,
          loads.size(),
          lo,
          mean,
          hi,
          pred > 0.0 ? mean / pred : 0.0);
    }

    if (!unleveled.empty()) {
      double lo = unleveled[0], hi = unleveled[0], sum = 0.0;
      for (const double load : unleveled) {
        lo = std::min(lo, load);
        hi = std::max(hi, load);
        sum += load;
      }
      logger_->report(
          "{:>5} {:>12} {:>6} {:>12.4e} {:>12.4e} {:>12.4e} "
          "{:>10}",
          "n/a",
          "none",
          unleveled.size(),
          lo,
          sum / unleveled.size(),
          hi,
          "-");
    }

    logger_->report(
        "  {} subnets total: {} leveled, {} unleveled (intra-chain and leaf), "
        "{} with no timer load",
        total,
        total - unleveled.size() - unknown,
        unleveled.size(),
        unknown);
  }
}

// Where does clock skew actually come from?  Level plans are uniform per
// level, so trunk branches should match each other and any spread ought to be
// in the leaf region.  Measure it: walk root-to-sink, take the timer's arrival
// at each stage, attribute each per-stage delta to the region of the buffer
// that drove it, and report the distribution over all sinks.
//
// Reports the distribution rather than the worst pair.  report_clock_skew
// names a single pair of sinks, which can move between runs while the bulk of
// the tree is unchanged -- on ibex_sky130hd it reported a 32% regression while
// the actual distribution improved 26%.

// Phase 1 of LoadDrivenBufferingPlan.md: check the on-demand delay model
// against a ground-truth oracle over a wire length sweep.
void TritonCTS::validateDelayModel()
{
  if (!logger_->debugCheck(CTS, "delay model", 1)) {
    return;
  }

  // The characterization LUT cannot serve as the oracle here: all of its
  // pure-wire entries carry delay 0 (560 of 560 on both aes_nangate45 and
  // jpeg_sky130hd), because characterizationPostProcess reads arrival at the
  // output port of a circuit that has no driving cell.  Use
  // Resizer::cellWireDelay instead, which builds a real driver-wire-load
  // circuit with parasitics and measures it.
  sta::LibertyCell* buffer
      = network_->findLibertyCell(options_->getRootBuffer().c_str());
  if (buffer == nullptr) {
    logger_->report("Delay model validation: no root buffer cell.");
    return;
  }
  sta::LibertyPort *bufIn = nullptr, *bufOut = nullptr;
  buffer->bufferPorts(bufIn, bufOut);
  if (bufIn == nullptr || bufOut == nullptr) {
    logger_->report("Delay model validation: {} has no buffer ports.",
                    buffer->name());
    return;
  }

  const ClockDelayModel model(
      resizer_, openSta_, estimate_parasitics_, logger_);
  const double max_len_dbu = model.maxWireLength(buffer);
  if (max_len_dbu <= 0.0) {
    logger_->report("Delay model validation: no max wire length for {}.",
                    buffer->name());
    return;
  }

  // cellWireDelay drives the arc with the resizer's target slew, so use the
  // same input slew in the model or the comparison is apples to oranges.
  // findTargetLoads() is protected; targetSlew() is already initialized by the
  // resizer before CTS runs in the standard flow.
  const double load_pin_cap = bufIn->capacitance();
  const double in_slew = std::max(
      static_cast<double>(resizer_->targetSlew(sta::RiseFall::rise())),
      static_cast<double>(resizer_->targetSlew(sta::RiseFall::fall())));

  logger_->report(
      "Delay model vs Resizer::cellWireDelay, {} driving {} over 0 - {:.1f}um:",
      buffer->name(),
      buffer->name(),
      resizer_->dbuToMeters(static_cast<int>(max_len_dbu)) * 1e6);
  logger_->report("{:>10} {:>12} {:>12} {:>8} {:>12} {:>12} {:>8}",
                  "len(um)",
                  "oracle dly",
                  "model dly",
                  "err",
                  "oracle slew",
                  "model slew",
                  "err");

  double worst_delay_err = 0.0, worst_slew_err = 0.0;
  for (int step = 1; step <= 8; ++step) {
    const double len_dbu = max_len_dbu * step / 8.0;
    const double len_m = resizer_->dbuToMeters(static_cast<int>(len_dbu));

    // bufferWireDelay makes and destroys its own scratch block and dbSta.
    sta::Delay oracle_delay = 0.0;
    sta::Slew oracle_slew = 0.0;
    resizer_->bufferWireDelay(buffer, len_m, oracle_delay, oracle_slew);

    // Model: gate driving (wire cap + load pin cap), then the wire itself.
    const double wire_cap = model.capPerDBU() * len_dbu;
    const ClockDelayModel::Result gate
        = model.bufferDelay(buffer, wire_cap + load_pin_cap, in_slew);
    const ClockDelayModel::Result wire
        = model.wireDelay(len_dbu, load_pin_cap, gate.out_slew);
    const double model_delay = gate.delay + wire.delay;
    const double model_slew = wire.out_slew;

    // Same stage through the session's configured ArcDelayCalc.
    const ClockDelayModel::StageResult sr
        = model.stageDelay(buffer, len_dbu, load_pin_cap, in_slew);

    const double d_err = oracle_delay > 0.0
                             ? (model_delay - oracle_delay) / oracle_delay
                             : 0.0;
    const double s_err
        = oracle_slew > 0.0 ? (model_slew - oracle_slew) / oracle_slew : 0.0;
    worst_delay_err = std::max(worst_delay_err, std::abs(d_err));
    worst_slew_err = std::max(worst_slew_err, std::abs(s_err));

    const double sd_err = (sr.valid && oracle_delay > 0.0)
                              ? (sr.delay - oracle_delay) / oracle_delay
                              : 0.0;
    const double ss_err = (sr.valid && oracle_slew > 0.0)
                              ? (sr.out_slew - oracle_slew) / oracle_slew
                              : 0.0;
    logger_->report(
        "{:>10.1f} {:>12.4e} {:>12.4e} {:>+7.1f}% {:>12.4e} {:>12.4e} "
        "{:>+7.1f}%  | dcalc {:>+7.1f}% {:>+7.1f}%",
        len_m * 1e6,
        static_cast<double>(oracle_delay),
        model_delay,
        100 * d_err,
        static_cast<double>(oracle_slew),
        model_slew,
        100 * s_err,
        100 * sd_err,
        100 * ss_err);
  }
  logger_->report("  worst |error|: delay {:.1f}%  slew {:.1f}%",
                  100 * worst_delay_err,
                  100 * worst_slew_err);

  profileDelayModel(model, buffer, load_pin_cap, in_slew);
}

// Phase 3 turns tree depth into a search, re-running the bottom-up pass for
// several candidate depths, so the per-call cost of the model decides whether
// that is free or prohibitive.  Loads are varied per iteration so this measures
// realistic cache behavior rather than one hot entry.
void TritonCTS::profileDelayModel(const ClockDelayModel& model,
                                  sta::LibertyCell* buffer,
                                  const double load,
                                  const double in_slew)
{
  // Accumulated so the compiler cannot discard the calls.
  double sink = 0.0;

  const auto time_ns = [&](const char* name, int iters, auto&& fn) {
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; ++i) {
      fn(i);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const double ns
        = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()
          / static_cast<double>(iters);
    logger_->report(
        "  {:<22} {:>12.0f} ns/call  ({} iterations)", name, ns, iters);
    return ns;
  };

  logger_->report("Delay model cost:");
  const double wire_ns = time_ns("wireDelay", 200000, [&](int i) {
    sink += model.wireDelay(1000.0 + i % 64, load, in_slew).delay;
  });
  const double buf_ns = time_ns("bufferDelay", 200000, [&](int i) {
    sink += model.bufferDelay(buffer, load * (1.0 + (i % 64) * 0.01), in_slew)
                .delay;
  });
  time_ns("stageDelay(dcalc)", 2000, [&](int i) {
    sink += model.stageDelay(buffer, 1000.0 + i % 64, load, in_slew).delay;
  });
  time_ns(
      "maxWireLength", 200, [&](int) { sink += model.maxWireLength(buffer); });
  time_ns("bufferWireDelay(oracle)", 20, [&](int i) {
    sta::Delay d = 0.0;
    sta::Slew s = 0.0;
    resizer_->bufferWireDelay(buffer, 1e-4 * (1 + i % 4), d, s);
    sink += d;
  });

  // A pass B evaluation is roughly one bufferDelay plus one wireDelay per
  // candidate master per level.
  logger_->report(
      "  => ~{:.0f} ns per candidate evaluation; {:.1f} ms for a 10-level tree "
      "x 8 masters x 100 depth trials",
      wire_ns + buf_ns,
      (wire_ns + buf_ns) * 10 * 8 * 100 / 1e6);
  debugPrint(logger_, CTS, "delay model", 2, "checksum {}", sink);
}

// Where is the clock tree, really?  Level buffers are only 9% - 16% of
// instances but 67% - 83% of the stages on a root-to-sink path, so the two
// regions matter for different things.  This attributes instances, area and
// depth to each so the buffering work can be aimed correctly.
//
// "level" is the H-tree trunk (TreeBuilder::tree_level_buffers_, populated by
// SegmentBuilder::build); "leaf" is the sink-clustering region
// (first/second-level sink drivers).  Anything else is a dummy load or a cell
// CTS adopted rather than created.

// Phase 2 of LoadDrivenBufferingPlan.md, in shadow mode: run the bottom-up
// load recurrence over the tree that was just built and report what it would
// have chosen, without changing anything.  This validates the recurrence
// against real trees before it is wired into construction.
//
// The leaf load is measured from the built tree rather than assumed, so the
// recurrence starts from the same reality the timer sees.
void TritonCTS::reportShadowBuffering()
{
  if (!logger_->debugCheck(CTS, "shadow", 1)) {
    return;
  }

  std::vector<sta::LibertyCell*> buffers;
  for (const std::string& name : options_->getBufferList()) {
    if (sta::LibertyCell* cell = network_->findLibertyCell(name.c_str())) {
      buffers.push_back(cell);
    }
  }
  if (buffers.empty()) {
    logger_->report("Shadow buffering: no usable buffers in -buf_list.");
    return;
  }

  const ClockDelayModel model(
      resizer_, openSta_, estimate_parasitics_, logger_);
  const LevelBuffering buffering(&model, buffers);

  sta::LibertyPort *seed_in = nullptr, *seed_out = nullptr;
  buffers[0]->bufferPorts(seed_in, seed_out);
  const double root_slew
      = model.bufferDelay(buffers[0], seed_in->capacitance(), 0.0).out_slew;

  for (auto& builder : builders_) {
    const std::vector<TreeBuilder::LevelInfo> info = builder->getLevelInfo();
    if (info.empty()) {
      logger_->report("Shadow buffering, clock {}: no level topology.",
                      builder->getClock().getName());
      continue;
    }

    // Leaf load: the largest actual load at the deepest level that has any
    // labeled subnet.  That is not necessarily info.size()-1 -- setTreeLevel
    // is only applied to branches that end up with sinks, so the bottom
    // levels of the topology can carry no label at all (jpeg_sky130hd has 7
    // levels of topology but labels only 4).  Solve over the labeled depth so
    // the recurrence and its seed describe the same tree.
    double leaf_load = 0.0;
    int deepest = -1;
    for (int level = static_cast<int>(info.size()) - 1;
         level >= 0 && deepest < 0;
         --level) {
      double load = 0.0;
      builder->getClock().forEachSubNet([&](ClockSubNet& subNet) {
        if (subNet.getTreeLevel() == level) {
          load = std::max(load, driverLoadCap(subNet));
        }
      });
      if (load > 0.0) {
        deepest = level;
        leaf_load = load;
      }
    }
    if (deepest < 0) {
      logger_->report("Shadow buffering, clock {}: no measurable load.",
                      builder->getClock().getName());
      continue;
    }

    std::vector<double> lengths;
    std::vector<int> fanouts;
    for (int level = 0; level <= deepest; ++level) {
      lengths.push_back(info[level].length_dbu);
      fanouts.push_back(info[level].fanout);
    }

    const std::vector<LevelBuffering::Plan> plans
        = buffering.solve(lengths,
                          fanouts,
                          leaf_load,
                          // This report measures one already-built tree, so
                          // there is no branch population to take a dispersion
                          // over; the skew term is simply inactive here.
                          /* leaf_load_sigma */ 0.0,
                          /* leaf_load_max */ leaf_load,
                          root_slew,
                          // Diagnostic path: no clustering information here.
                          LevelBuffering::LeafStage());

    logger_->report(
        "Shadow buffering, clock {} (leaf load {:.4e} F at level {} of {}, {} "
        "candidate master{}):",
        builder->getClock().getName(),
        leaf_load,
        deepest,
        info.size() - 1,
        buffers.size(),
        buffers.size() == 1 ? "" : "s");
    // Compare buffers on a root-to-sink path and the model's path delay.
    // Level *loads* are not comparable between the two schemes -- head
    // placement hands the parent no wire, fractional offsets do -- but what
    // a path costs is.
    logger_->report("{:>5} {:>10} {:>4} {:>7} {:>9} {:>12} {:>10} {:>18}",
                    "level",
                    "len(dbu)",
                    "fan",
                    "lut buf",
                    "model buf",
                    "model delay",
                    "area",
                    "model master");

    unsigned lut_path_buffers = 0, model_path_buffers = 0;
    double model_path_delay = 0.0, model_path_area = 0.0;
    bool all_feasible = true;

    for (size_t k = 0; k < plans.size(); ++k) {
      const LevelBuffering::Plan& plan = plans[k];
      lut_path_buffers += info[k].buffers;
      if (!plan.feasible) {
        all_feasible = false;
        logger_->report(
            "{:>5} {:>10.0f} {:>4} {:>7} {:>9} {:>12} {:>10} {:>18}",
            k,
            info[k].length_dbu,
            info[k].fanout,
            info[k].buffers,
            "-",
            "INFEASIBLE",
            "-",
            "-");
        continue;
      }
      model_path_buffers += plan.count;
      model_path_delay += plan.delay;
      model_path_area += plan.area;
      logger_->report(
          "{:>5} {:>10.0f} {:>4} {:>7} {:>9} {:>12.4e} {:>10.1f} {:>18}",
          k,
          info[k].length_dbu,
          info[k].fanout,
          info[k].buffers,
          plan.count,
          plan.delay,
          plan.area,
          plan.master ? plan.master->name() : "(unbuffered)");
    }

    if (all_feasible) {
      logger_->report(
          "  per root-to-sink path: lut {} buffers, model {} buffers "
          "({:+.0f}%); model path delay {:.4e} s, area {:.1f}",
          lut_path_buffers,
          model_path_buffers,
          lut_path_buffers > 0 ? 100.0
                                     * (static_cast<double>(model_path_buffers)
                                        - lut_path_buffers)
                                     / lut_path_buffers
                               : 0.0,
          model_path_delay,
          model_path_area);
    }
  }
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

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#include "LatencyBalancer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <stack>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Clock.h"
#include "CtsOptions.h"
#include "TreeBuilder.h"
#include "Util.h"
#include "cts/TritonCTS.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PathExpanded.hh"
#include "sta/Sdc.hh"
#include "sta/SearchPred.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "utl/Logger.h"

namespace cts {

using utl::CTS;

int LatencyBalancer::run()
{
  if (useful_skew_) {
    logger_->info(CTS,
                  544,
                  "Applying useful skew for clock {}",
                  root_->getClock().getSdcName());
  } else {
    logger_->info(CTS,
                  33,
                  "Balancing latency for clock {}",
                  root_->getClock().getSdcName());
  }
  initSta();
  findLeafBuilders(root_);
  // buildGraph branches internally on useful_skew_: the
  // classic coarse graph vs. the full per-register graph for useful skew.
  buildGraph(root_->getTopInputNet());
  computeBuffersDelay(0);
  if (buffersDelay_.empty()) {
    return 0;
  }
  balanceLatencies(0);
  if (useful_skew_) {
    logger_->info(CTS,
                  545,
                  "inserted {} delay buffers for applying useful skew",
                  delayBufIndex_);
  } else {
    logger_->info(CTS, 36, " inserted {} delay buffers", delayBufIndex_);
  }
  return delayBufIndex_;
}

void LatencyBalancer::initSta()
{
  openSta_->ensureGraph();
  for (auto mode : openSta_->modes()) {
    openSta_->ensureClkNetwork(mode);
  }
  // Only clock arrivals at the sinks are read; data arrivals are not.
  openSta_->ensureClkArrivals();
  timingGraph_ = openSta_->graph();
}

void LatencyBalancer::computeBuffersDelay(double extra_out_cap)
{
  debugPrint(logger_, CTS, "insertion delay", 3, "Buffer list = [");
  for (const std::string& buffer : options_->getDlyBufferList()) {
    if (db_->findMaster(buffer.c_str()) == nullptr) {
      // Liberty only cell, it cannot be instantiated
      debugPrint(logger_,
                 CTS,
                 "insertion delay",
                 3,
                 "{} : skipped, no master",
                 buffer);
      continue;
    }
    const int64_t bufDelay = std::llround(
        techChar_->computeBufferDelay(buffer, buffer, extra_out_cap) * dpUnit_);
    if (bufDelay <= 0) {
      // A zero step would make the DP chain and its backtracking never advance
      debugPrint(
          logger_, CTS, "insertion delay", 3, "{} : skipped, no delay", buffer);
      continue;
    }
    debugPrint(logger_, CTS, "insertion delay", 3, "{} : {}", buffer, bufDelay);
    dlyBuffers_.push_back(buffer);
    buffersDelay_.push_back(bufDelay);
  }
  debugPrint(logger_, CTS, "insertion delay", 3, "]");

  if (buffersDelay_.empty()) {
    logger_->warn(CTS,
                  180,
                  "No delay buffer has a measurable delay at {} resolution; "
                  "latency balancing is skipped.",
                  1.0 / dpUnit_);
  }
}

int64_t LatencyBalancer::computeWireLumpedDelay(const std::string& load,
                                                double wl,
                                                double& wireCap)
{
  wireCap = wl * capPerDBU_;
  double totalCap = wireCap / 2.0;
  double wireRes = wl * resPerDBU_;

  if (!load.empty()) {
    odb::dbMaster* loadMaster = db_->findMaster(load.c_str());
    if (loadMaster) {
      sta::Cell* loadCell = network_->dbToSta(loadMaster);
      if (loadCell) {
        sta::LibertyCell* libertyLoadCell = network_->libertyCell(loadCell);
        if (libertyLoadCell) {
          sta::LibertyPort *input = nullptr, *output = nullptr;
          libertyLoadCell->bufferPorts(input, output);
          if (input) {
            totalCap += input->capacitance(sta::RiseFall::rise(),
                                           sta::MinMax::max());
          }
        }
      }
    }
  }

  return std::llround(wireRes * totalCap * dpUnit_);
}

int64_t LatencyBalancer::computeWireLumpedDelay(
    const std::vector<odb::dbITerm*>& loads,
    double extraLoadCap,
    double wl,
    double& wireCap)
{
  wireCap = wl * capPerDBU_;
  double totalCap = wireCap / 2.0 + extraLoadCap;
  double wireRes = wl * resPerDBU_;

  for (odb::dbITerm* load : loads) {
    odb::dbMTerm* loadMTerm = load->getMTerm();
    if (!loadMTerm) {
      continue;
    }
    sta::Port* loadPin = network_->dbToSta(loadMTerm);
    sta::LibertyPort* loadPort = network_->libertyPort(loadPin);
    if (loadPort) {
      totalCap
          += loadPort->capacitance(sta::RiseFall::rise(), sta::MinMax::max());
    }
  }

  return std::llround(wireRes * totalCap * dpUnit_);
}

void LatencyBalancer::findLeafBuilders(TreeBuilder* builder)
{
  if (builder->isLeafTree()) {
    std::string topBufferName = builder->getTopBufferName();
    inst2builder_[topBufferName] = builder;
  }
  for (const auto& child : builder->getChildren()) {
    findLeafBuilders(child);
  }
}

void LatencyBalancer::buildGraph(odb::dbNet* clkInputNet)
{
  // Useful-skew mode builds the "full" graph: it descends into every
  // register instead of aggregating each leaf builder into a single sink,
  // and it does not maintain worseDelay_ (which only the classic latency
  // balancing uses).
  std::string rootSrcName;
  odb::dbITerm* rootOutputITerm = clkInputNet->getFirstOutput();
  if (!rootOutputITerm) {
    rootSrcName = clkInputNet->getName();
  } else {
    rootSrcName = rootOutputITerm->getInst()->getName();
  }
  int builderSrcId = graph_.size();
  graph_.emplace_back(
      builderSrcId, std::move(rootSrcName), rootOutputITerm, rootOutputITerm);

  std::unordered_set<odb::dbNet*> activeNets;
  // A kExitMarker entry marks the post-order exit of an active ancestor net.
  constexpr int kExitMarker = -1;
  std::stack<std::pair<int, odb::dbNet*>> visitNode;
  visitNode.emplace(builderSrcId, nullptr);

  while (!visitNode.empty()) {
    auto [driverId, exitNet] = visitNode.top();
    visitNode.pop();
    if (driverId == kExitMarker) {
      activeNets.erase(exitNet);
      continue;
    }

    odb::dbNet* driverNet = clkInputNet;
    if (driverId != builderSrcId) {
      odb::dbITerm* driverTerm = graph_[driverId].driverTerm;
      driverNet = driverTerm ? driverTerm->getNet() : nullptr;
      if (!driverNet) {
        continue;
      }
    }

    activeNets.insert(driverNet);
    visitNode.emplace(kExitMarker, driverNet);

    for (odb::dbITerm* sinkIterm : driverNet->getITerms()) {
      if (sinkIterm->getIoType() == odb::dbIoType::INPUT) {
        odb::dbInst* sinkInst = sinkIterm->getInst();
        const bool sink = isSink(sinkIterm);
        if (!sink && !propagateClock(sinkIterm)) {
          continue;
        }
        std::vector<odb::dbITerm*> outputs;
        if (!sink) {
          outputs = clockOutputs(sinkIterm);
          std::erase_if(outputs, [&](odb::dbITerm* outTerm) {
            return activeNets.contains(outTerm->getNet());
          });
          if (outputs.empty()) {
            continue;
          }
        }
        int sinkId = graph_.size();
        std::string sinkName = sinkInst->getName();
        odb::dbITerm* singleOut = outputs.size() == 1 ? outputs[0] : nullptr;
        graph_.emplace_back(sinkId, sinkName, sinkIterm, singleOut);
        graph_[driverId].childrenIds.push_back(sinkId);

        if (!useful_skew_
            && inst2builder_.find(sinkName) != inst2builder_.end()) {
          auto builder = inst2builder_[sinkName];
          float builerAvgArrival = computeAveSinkArrivals(builder, activeNets);
          worseDelay_ = std::max(worseDelay_, builerAvgArrival);
          graph_[sinkId].arrival = builerAvgArrival;
          continue;
        }

        if (sink) {
          if (useful_skew_) {
            // Useful-skew balancing only needs arrival.has_value() as a leaf
            // gate; the value is unused and worseDelay_ is not maintained in
            // this mode, so skip the STA path query (and its spurious CTS-179).
            if (network_->dbToSta(sinkIterm)) {
              graph_[sinkId].arrival = 0.0f;
            }
            continue;
          }
          sta::Pin* pin = network_->dbToSta(sinkIterm);
          if (pin) {
            sta::Vertex* sinkVertex = timingGraph_->pinDrvrVertex(pin);
            float arrival
                = getVertexClkArrival(sinkVertex, clkInputNet, sinkIterm);
            float insDelay = 0.0;
            sta::LibertyCell* libCell
                = network_->libertyCell(network_->dbToSta(sinkInst));
            odb::dbMTerm* mterm = sinkIterm->getMTerm();
            if (libCell && mterm) {
              sta::LibertyPort* libPort
                  = libCell->findLibertyPort(mterm->getConstName());
              if (libPort) {
                const float rise = libPort->clkTreeDelay(
                    0.0, sta::RiseFall::rise(), sta::MinMax::max());
                const float fall = libPort->clkTreeDelay(
                    0.0, sta::RiseFall::fall(), sta::MinMax::max());

                if (rise != 0 || fall != 0) {
                  insDelay = (rise + fall);
                  if (rise != 0 && fall != 0) {
                    insDelay /= 2.0;
                  }
                }
              }
            }
            worseDelay_ = std::max(worseDelay_, (arrival + insDelay));
            graph_[sinkId].arrival = arrival + insDelay;
            debugPrint(logger_,
                       CTS,
                       "insertion delay",
                       2,
                       "Sink {}: average sink arrival is {:0.3e}",
                       sinkIterm->getName(),
                       arrival);
          }
          continue;
        }
        if (outputs.size() == 1) {
          visitNode.emplace(sinkId, nullptr);
        } else {
          // Split multi-output cells into one node per clock output so delay
          // insertion never mixes loads from different nets.
          for (odb::dbITerm* outTerm : outputs) {
            int outId = graph_.size();
            graph_.emplace_back(outId, outTerm->getName(), nullptr, outTerm);
            graph_[sinkId].childrenIds.push_back(outId);
            visitNode.emplace(outId, nullptr);
          }
        }
      }
    }
  }
}

odb::dbITerm* LatencyBalancer::getFirstInput(odb::dbInst* inst) const
{
  odb::dbSet<odb::dbITerm> iterms = inst->getITerms();
  for (odb::dbITerm* iterm : iterms) {
    if (iterm->isInputSignal()) {
      return iterm;
    }
  }

  return nullptr;
}

std::vector<odb::dbITerm*> LatencyBalancer::clockOutputs(
    odb::dbITerm* inputTerm) const
{
  std::vector<odb::dbITerm*> outputs;
  int totalOutputs = 0;
  for (odb::dbITerm* iterm : inputTerm->getInst()->getITerms()) {
    if (iterm->isOutputSignal(/*io=*/false)) {
      ++totalOutputs;
      if (iterm->getNet() != nullptr) {
        outputs.push_back(iterm);
      }
    }
  }
  if (totalOutputs <= 1 || outputs.empty()) {
    return outputs;
  }
  const sta::Pin* inPin = network_->dbToSta(inputTerm);
  sta::Vertex* inVertex = inPin ? timingGraph_->pinLoadVertex(inPin) : nullptr;
  if (inVertex == nullptr) {
    return outputs;
  }
  const sta::ClkTreeSearchPred pred(openSta_);
  std::erase_if(outputs, [&](odb::dbITerm* iterm) {
    const sta::Pin* outPin = network_->dbToSta(iterm);
    if (outPin == nullptr) {
      return true;
    }
    sta::VertexOutEdgeIterator edgeIter(inVertex, timingGraph_);
    while (edgeIter.hasNext()) {
      sta::Edge* edge = edgeIter.next();
      if (edge->to(timingGraph_)->pin() != outPin) {
        continue;
      }
      if (std::ranges::any_of(openSta_->modes(), [&](const sta::Mode* mode) {
            const sta::Sdc* sdc = mode->sdc();
            return pred.searchFrom(inVertex, mode)
                   && pred.searchThru(edge, mode)
                   && !sdc->isDisabledConstraint(outPin)
                   && !sdc->isLeafPinClock(outPin)
                   && !openSta_->isConstant(outPin, mode);
          })) {
        return false;
      }
    }
    return true;
  });
  return outputs;
}

float LatencyBalancer::getVertexClkArrival(sta::Vertex* sinkVertex,
                                           odb::dbNet* topNet,
                                           odb::dbITerm* iterm)
{
  sta::VertexPathIterator pathIter(sinkVertex, openSta_);
  float clkPathArrival = 0.0;
  while (pathIter.hasNext()) {
    sta::Path* path = pathIter.next();
    const sta::ClockEdge* clockEdge = path->clkEdge(openSta_);
    if (clockEdge == nullptr) {
      continue;
    }

    if (clockEdge->transition() != sta::RiseFall::rise()) {
      // only populate with rising edges
      continue;
    }

    if (path->minMax(openSta_) != sta::MinMax::max()) {
      continue;
      // only populate with max delay
    }

    const sta::Clock* clock = path->clock(openSta_);
    if (clock) {
      sta::PathExpanded expand(path, openSta_);
      const sta::Path* start = expand.startPath();

      odb::dbNet* pathStartNet = nullptr;

      odb::dbITerm* term;
      odb::dbBTerm* port;
      odb::dbModITerm* modIterm;
      network_->staToDb(start->pin(openSta_), term, port, modIterm);
      if (term) {
        pathStartNet = term->getNet();
      }
      if (port) {
        pathStartNet = port->getNet();
      }
      if (pathStartNet == topNet) {
        clkPathArrival = path->arrival();
        return clkPathArrival;
      }
    }
  }
  logger_->warn(CTS, 179, "No paths found for pin {}.", iterm->getName());
  return clkPathArrival;
}

float LatencyBalancer::computeAveSinkArrivals(
    TreeBuilder* builder,
    const std::unordered_set<odb::dbNet*>& ancestorNets)
{
  Clock clock = builder->getClock();
  odb::dbNet* topInputClockNet = builder->getTopInputNet();
  // compute average input arrival at all sinks
  float sumArrivals = 0.0;
  unsigned numSinks = 0;
  std::unordered_set<odb::dbNet*> activeNets = ancestorNets;
  if (topInputClockNet) {
    activeNets.insert(topInputClockNet);
  }
  clock.forEachSink([&](const ClockInst& sink) {
    odb::dbITerm* iterm = sink.getDbInputPin();
    computeSinkArrivalRecur(
        topInputClockNet, iterm, sumArrivals, numSinks, activeNets);
  });
  float aveArrival = 0.0;
  if (numSinks) {
    aveArrival = sumArrivals / (float) numSinks;
  }
  builder->setAveSinkArrival(aveArrival);
  debugPrint(logger_,
             CTS,
             "insertion delay",
             2,
             "{} {}: average sink arrival is {:0.3e}",
             (builder->getTreeType() == TreeType::MacroTree) ? "macro tree"
                                                             : "register tree",
             clock.getName(),
             builder->getAveSinkArrival());

  return aveArrival;
}

void LatencyBalancer::computeSinkArrivalRecur(
    odb::dbNet* topClokcNet,
    odb::dbITerm* iterm,
    float& sumArrivals,
    unsigned& numSinks,
    std::unordered_set<odb::dbNet*>& activeNets)
{
  if (iterm) {
    odb::dbInst* inst = iterm->getInst();
    if (inst) {
      if (isSink(iterm)) {
        // either register or macro input pin
        sta::Pin* pin = network_->dbToSta(iterm);
        if (pin) {
          sta::Vertex* sinkVertex = timingGraph_->pinDrvrVertex(pin);
          float arrival = getVertexClkArrival(sinkVertex, topClokcNet, iterm);
          // add insertion delay
          float insDelay = 0.0;
          sta::LibertyCell* libCell
              = network_->libertyCell(network_->dbToSta(inst));
          odb::dbMTerm* mterm = iterm->getMTerm();
          if (libCell && mterm) {
            sta::LibertyPort* libPort
                = libCell->findLibertyPort(mterm->getConstName());
            if (libPort) {
              const float rise = libPort->clkTreeDelay(
                  0.0, sta::RiseFall::rise(), sta::MinMax::max());
              const float fall = libPort->clkTreeDelay(
                  0.0, sta::RiseFall::fall(), sta::MinMax::max());

              if (rise != 0 || fall != 0) {
                insDelay = (rise + fall);
                if (rise != 0 && fall != 0) {
                  insDelay /= 2.0;
                }
              }
            }
          }
          sumArrivals += (arrival + insDelay);
          numSinks++;
        }
      } else if (propagateClock(iterm)) {
        // Not a sink, e.g. a clock gate or combinational clock cell.
        for (odb::dbITerm* outTerm : clockOutputs(iterm)) {
          odb::dbNet* outNet = outTerm->getNet();
          if (activeNets.insert(outNet).second) {
            for (odb::dbITerm* inTerm : outNet->getITerms()) {
              if (inTerm->getIoType() == odb::dbIoType::INPUT) {
                computeSinkArrivalRecur(
                    topClokcNet, inTerm, sumArrivals, numSinks, activeNets);
              }
            }
            activeNets.erase(outNet);
          }
        }
      }
    }
  }
}

DPResult LatencyBalancer::solveDP(int64_t target,
                                  double wl,
                                  const std::vector<odb::dbITerm*>& sinks,
                                  const std::vector<std::string>& dlyBuffers,
                                  double loadPinsHwpl)
{
  const size_t nBuffers = dlyBuffers.size();

  int64_t maxBufDelay = 0;
  // Buffers delay when driving sinks
  double sinkWireCap = 0.0;
  int64_t sinkWireDly = computeWireLumpedDelay(
      sinks, loadPinsHwpl * capPerDBU_, wl, sinkWireCap);
  debugPrint(logger_,
             CTS,
             "insertion delay",
             5,
             "Buffer driving sinks has {} wire dly",
             sinkWireDly);
  std::vector<int64_t> sinkDelay(nBuffers);
  for (size_t j = 0; j < nBuffers; j++) {
    int64_t delay
        = std::llround(
              techChar_->computeBufferDelay(
                  dlyBuffers[j], sinks, sinkWireCap + loadPinsHwpl * capPerDBU_)
              * dpUnit_)
          + sinkWireDly;
    sinkDelay[j] = delay;
    maxBufDelay = std::max(maxBufDelay, delay);
  }

  // Buffer delay when buffer i drives buffer j
  std::vector<std::vector<int64_t>> pairDelay(nBuffers,
                                              std::vector<int64_t>(nBuffers));
  for (size_t i = 0; i < nBuffers; i++) {
    for (size_t j = 0; j < nBuffers; j++) {
      double wireCap = 0.0;
      int64_t wireDly = computeWireLumpedDelay(dlyBuffers[j], wl, wireCap);
      debugPrint(logger_,
                 CTS,
                 "insertion delay",
                 5,
                 "Buffer {} driving {} has {} wire dly",
                 dlyBuffers[i],
                 dlyBuffers[j],
                 wireDly);
      int64_t delay = std::llround(techChar_->computeBufferDelay(
                                       dlyBuffers[i], dlyBuffers[j], wireCap)
                                   * dpUnit_)
                      + wireDly;
      pairDelay[i][j] = delay;
      maxBufDelay = std::max(maxBufDelay, delay);
    }
  }

  // Allow overshooting the target by up to one buffer delay
  const int64_t maxW = target + maxBufDelay;
  constexpr int32_t kUnset = -1;
  constexpr int32_t kDrivesSinks = -1;
  constexpr int32_t kNoNext = -2;
  // dp[w][j] flattened: chain length for weight w with leftmost buffer j
  std::vector<int32_t> dp(static_cast<size_t>(maxW + 1) * nBuffers, kUnset);
  std::vector<int32_t> nxt(static_cast<size_t>(maxW + 1) * nBuffers, kNoNext);
  auto state = [nBuffers](int64_t w, size_t j) {
    return static_cast<size_t>(w) * nBuffers + j;
  };

  // Base case: single buffer driving the sinks
  for (size_t j = 0; j < nBuffers; j++) {
    const int64_t bufDelay = sinkDelay[j];
    if (bufDelay > 0 && bufDelay <= maxW) {
      dp[state(bufDelay, j)] = 1;
      nxt[state(bufDelay, j)] = kDrivesSinks;
    }
  }

  // Extend leftward; positive steps make increasing w a valid order
  for (int64_t w = 0; w <= maxW; w++) {
    for (size_t j = 0; j < nBuffers; j++) {  // j = current leftmost buffer
      const int32_t chainLen = dp[state(w, j)];
      if (chainLen == kUnset) {
        continue;
      }

      for (size_t i = 0; i < nBuffers; i++) {  // i = candidate new leftmost
        const int64_t bufDelay = pairDelay[i][j];
        const int64_t newWeight = w + bufDelay;
        if (bufDelay <= 0 || newWeight > maxW) {
          continue;
        }

        const size_t next = state(newWeight, i);
        if (dp[next] == kUnset || chainLen + 1 < dp[next]) {
          dp[next] = chainLen + 1;
          nxt[next] = static_cast<int32_t>(j);
        }
      }
    }
  }

  // Pick best solution; the empty chain (no buffers, 0 delay) is the baseline
  int64_t bestW = 0;
  int bestJ = -1;
  int64_t bestDist = target;
  int32_t bestLen = 0;
  for (int64_t w = 1; w <= maxW; w++) {
    for (size_t j = 0; j < nBuffers; j++) {
      const int32_t chainLen = dp[state(w, j)];
      if (chainLen == kUnset) {
        continue;
      }
      const int64_t dist = std::abs(w - target);
      if (dist < bestDist || (dist == bestDist && chainLen < bestLen)) {
        bestW = w;
        bestJ = static_cast<int>(j);
        bestDist = dist;
        bestLen = chainLen;
      }
    }
  }

  if (bestJ == -1) {
    return {};
  }

  // Backtrack left → right: nxt[w][cur] is what cur drives
  DPResult result;
  result.achievedDelay = bestW;

  int64_t w = bestW;
  int cur = bestJ;
  // dp holds the chain length, bounding the walk
  for (int32_t left = dp[state(bestW, bestJ)]; cur >= 0 && left > 0; left--) {
    result.buffers.push_back(dlyBuffers[cur]);
    const int32_t next = nxt[state(w, cur)];
    if (next == kDrivesSinks) {
      break;
    }
    w -= pairDelay[cur][next];
    cur = next;
  }

  return result;
}

int LatencyBalancer::backtrackCount(const std::vector<int>& dp_elements,
                                    const std::vector<int64_t>& bufDelays,
                                    int64_t target)
{
  int n = 0;
  int64_t w = target;
  while (w > 0 && dp_elements[w] != -1) {
    const int64_t bufDelay = bufDelays[dp_elements[w]];
    if (bufDelay <= 0) {
      // Would never reach w == 0
      break;
    }
    n++;
    w -= bufDelay;
  }
  return n;
}

std::vector<std::string> LatencyBalancer::computeNumberOfDelayBuffers(
    int64_t delayNeeded,
    int srcX,
    int srcY,
    const std::vector<odb::dbITerm*>& sinks)
{
  const int64_t target = delayNeeded;
  debugPrint(logger_, CTS, "insertion delay", 2, "  target delay: {}", target);
  if (target <= 0 || buffersDelay_.empty()) {
    return {};
  }
  const std::vector<std::string>& dlyBuffers = dlyBuffers_;

  // Compute initial best combinations of buffers to insert the target delay
  std::vector<int64_t> dp(target + 1, 0);
  std::vector<int> dp_elements(target + 1, -1);
  for (int64_t w = 0; w <= target; w++) {
    for (size_t i = 0; i < buffersDelay_.size(); i++) {
      const int64_t bufDelay = buffersDelay_[i];
      int64_t bestPrevWeight;
      if (bufDelay > w) {
        bestPrevWeight = 0;
      } else {
        bestPrevWeight = dp[w - bufDelay];
      }

      if (std::abs(dp[w] - w) >= std::abs(bestPrevWeight + bufDelay - w)) {
        dp_elements[w] = static_cast<int>(i);
        dp[w] = bestPrevWeight + bufDelay;
      }
    }
  }

  // No buffers to insert
  if (!dp[target]) {
    return {};
  }

  // Backtrack to find number of buffers that will be needed
  int nBufs = backtrackCount(dp_elements, buffersDelay_, target);
  debugPrint(
      logger_, CTS, "insertion delay", 4, "Initial best = {}", dp[target]);
  debugPrint(logger_, CTS, "insertion delay", 4, "Initial n bufs = {}", nBufs);

  // Compute wiredelay and adjust buffers delay for wire cap
  odb::Rect loadPinsBbox = odb::Rect();
  loadPinsBbox.mergeInit();
  for (odb::dbITerm* sinkInput : sinks) {
    int x, y;
    sinkInput->getAvgXY(&x, &y);
    loadPinsBbox.merge({x, y});
  }
  double loadPinsHwpl = (loadPinsBbox.dx() + loadPinsBbox.dy()) / 2.0;

  int prevNBufs = std::numeric_limits<int>::max();
  int pass = 2;
  DPResult dpResult;
  std::vector<int> adjustedBuffersDelay;
  while (nBufs < prevNBufs) {
    double offsetX
        = (double) (loadPinsBbox.xCenter() - srcX) / (double) (nBufs + 1);
    double offsetY
        = (double) (loadPinsBbox.yCenter() - srcY) / (double) (nBufs + 1);

    double wl = std::abs(offsetX) + std::abs(offsetY);

    // Compute best buffer combination with per-case wire delays
    dpResult = solveDP(target, wl, sinks, dlyBuffers, loadPinsHwpl);

    debugPrint(logger_,
               CTS,
               "insertion delay",
               4,
               "Pass {} best = {}",
               pass,
               dpResult.achievedDelay);

    prevNBufs = nBufs;
    nBufs = static_cast<int>(dpResult.buffers.size());
    debugPrint(
        logger_, CTS, "insertion delay", 4, "Pass {} n bufs = {}", pass, nBufs);
    if (!nBufs) {
      break;
    }
    pass++;
  }

  debugPrint(logger_,
             CTS,
             "insertion delay",
             2,
             "  Max achievable delay {}",
             dpResult.achievedDelay);

  std::stringstream tmp;
  tmp << "[";
  for (size_t i = 0; i < dpResult.buffers.size(); i++) {
    if (i == 0) {
      tmp << dpResult.buffers[i];
    } else {
      tmp << ", " << dpResult.buffers[i];
    }
  }
  tmp << "]";

  debugPrint(
      logger_, CTS, "insertion delay", 2, "  using buffers {}", tmp.str());
  return dpResult.buffers;
}

std::optional<double> LatencyBalancer::usefulSkewTarget(odb::dbInst* inst) const
{
  if (!useful_skew_ || inst == nullptr) {
    return std::nullopt;
  }
  odb::dbDoubleProperty* prop
      = odb::dbDoubleProperty::find(inst, "useful_skew_target");
  if (prop) {
    return prop->getValue();
  }
  return std::nullopt;
}

std::vector<odb::dbITerm*> LatencyBalancer::balanceLatencies(int nodeId)
{
  GraphNode* node = &graph_[nodeId];

  // Compute number of buffer needed for leaf node
  if (node->childrenIds.empty()) {
    if (node->arrival.has_value()) {
      if (useful_skew_) {
        // use useful skew of RSZ; absent target -> baseline (0)
        odb::dbInst* inst
            = node->inputTerm ? node->inputTerm->getInst() : nullptr;
        node->dlyNeeded
            = std::llround(usefulSkewTarget(inst).value_or(0.0) * dpUnit_);
      } else {
        node->dlyNeeded
            = std::llround((worseDelay_ - *node->arrival) * dpUnit_);
      }
    }
    return {};
  }

  if (node->inputTerm != nullptr && node->driverTerm == nullptr) {
    std::vector<std::pair<int, std::vector<odb::dbITerm*>>> active;
    int64_t minDly = std::numeric_limits<int64_t>::max();
    for (int child : node->childrenIds) {
      std::vector<odb::dbITerm*> loads = balanceLatencies(child);
      if (const std::optional<int64_t> dly = graph_[child].dlyNeeded) {
        minDly = std::min(minDly, *dly);
        active.emplace_back(child, std::move(loads));
      }
    }
    if (!active.empty()) {
      for (const auto& [child, loads] : active) {
        const std::optional<int64_t> dly = graph_[child].dlyNeeded;
        if (!dly || *dly <= minDly) {
          continue;
        }
        int outX = 0;
        int outY = 0;
        graph_[child].driverTerm->getAvgXY(&outX, &outY);
        if (const std::vector<std::string> bufs
            = computeNumberOfDelayBuffers(*dly - minDly, outX, outY, loads);
            !bufs.empty()) {
          insertDelayBuffers(outX, outY, bufs, loads);
        }
      }
      node->dlyNeeded = minDly;
    }
    return {};
  }

  odb::dbITerm* const srcTerm
      = node->inputTerm ? node->inputTerm : node->driverTerm;
  odb::dbBTerm* const clkInput
      = srcTerm ? nullptr : root_->getTopInputNet()->get1stBTerm();
  if (srcTerm == nullptr && clkInput == nullptr) {
    for (int child : node->childrenIds) {
      balanceLatencies(child);
    }
    return {};
  }

  // If it is not a leaf node compute the amount of buffers needed for its
  // children
  std::vector<odb::dbITerm*> sinksInput;
  std::optional<int64_t> previousDlyNeeded;
  int srcX, srcY;
  if (srcTerm == nullptr) {
    odb::Rect clkInputBBox = clkInput->getBBox();
    srcX = clkInputBBox.xCenter();
    srcY = clkInputBBox.yCenter();
  } else {
    srcTerm->getAvgXY(&srcX, &srcY);
  }

  std::map<int64_t, std::vector<odb::dbITerm*>> delayNeeded2Childern;
  for (int child : node->childrenIds) {
    balanceLatencies(child);
    if (!graph_[child].dlyNeeded.has_value()) {
      continue;
    }

    delayNeeded2Childern[*graph_[child].dlyNeeded].push_back(
        graph_[child].inputTerm);
  }

  // If the children need a different amount of buffers insert this difference
  debugPrint(logger_, CTS, "insertion delay", 1, "at node {}", node->name);
  for (auto& [dlyNeeded, children] :
       std::ranges::reverse_view(delayNeeded2Childern)) {
    if (logger_->debugCheck(CTS, "insertion delay", 2)) {
      debugPrint(logger_, CTS, "insertion delay", 2, " sinks [");
      for (auto c : children) {
        debugPrint(logger_,
                   CTS,
                   "insertion delay",
                   2,
                   "{}, ",
                   c->getInst()->getName());
      }
      debugPrint(logger_, CTS, "insertion delay", 2, "]");
      ;
      debugPrint(
          logger_, CTS, "insertion delay", 2, " need {} delay", dlyNeeded);
    }
    if (!previousDlyNeeded.has_value()) {
      previousDlyNeeded = dlyNeeded;
      sinksInput.clear();
      sinksInput = std::move(children);
      continue;
    }

    int64_t dlyDiff = *previousDlyNeeded - dlyNeeded;
    debugPrint(logger_,
               CTS,
               "insertion delay",
               3,
               " previous delay = {}",
               *previousDlyNeeded);
    debugPrint(logger_,
               CTS,
               "insertion delay",
               3,
               " Has a {} dly diff with previous",
               dlyDiff);
    std::vector<std::string> buffersMaster
        = computeNumberOfDelayBuffers(dlyDiff, srcX, srcY, sinksInput);
    if (!buffersMaster.size()) {
      sinksInput.insert(sinksInput.end(), children.begin(), children.end());
      debugPrint(logger_,
                 CTS,
                 "insertion delay",
                 1,
                 " Not possible to insert buffers");
      continue;
    }
    debugPrint(logger_,
               CTS,
               "insertion delay",
               2,
               " dly buffers needed: {}",
               buffersMaster.size());
    odb::dbITerm* delauBuffInput
        = insertDelayBuffers(srcX, srcY, buffersMaster, sinksInput);

    sinksInput.clear();
    sinksInput = std::move(children);
    sinksInput.push_back(delauBuffInput);

    previousDlyNeeded = dlyNeeded;
  }

  node->dlyNeeded = previousDlyNeeded;
  return sinksInput;
}

odb::dbITerm* LatencyBalancer::insertDelayBuffers(
    int srcX,
    int srcY,
    const std::vector<std::string>& buffersMaster,
    const std::vector<odb::dbITerm*>& sinksInput)
{
  int numBuffers = buffersMaster.size();
  debugPrint(logger_,
             CTS,
             "insertion delay",
             3,
             "Inserting {} buffers for sinks:",
             numBuffers);
  // get bbox of current load pins without driver output pin
  odb::dbNet* drivingNet = nullptr;
  odb::Rect loadPinsBbox = odb::Rect();
  loadPinsBbox.mergeInit();
  for (odb::dbITerm* sinkInput : sinksInput) {
    if (drivingNet == nullptr) {
      drivingNet = sinkInput->getNet();
    }
    debugPrint(
        logger_, CTS, "insertion delay", 3, "  {}", sinkInput->getName());
    sinkInput->disconnect();
    int sinkX, sinkY;
    sinkInput->getAvgXY(&sinkX, &sinkY);
    loadPinsBbox.merge({sinkX, sinkY});
  }

  float offsetX = (float) (loadPinsBbox.xCenter() - srcX) / (numBuffers + 1);
  float offsetY = (float) (loadPinsBbox.yCenter() - srcY) / (numBuffers + 1);

  odb::dbInst* returnBuffer = nullptr;

  for (int i = 0; i < buffersMaster.size(); i++) {
    odb::dbMaster* bufMaster = db_->findMaster(buffersMaster[i].c_str());
    // Set the location
    double locX = (double) (srcX + (offsetX * (i + 1))) / wireSegmentUnit_;
    double locY = (double) (srcY + (offsetY * (i + 1))) / wireSegmentUnit_;
    Point<double> bufferLoc(locX, locY);
    Point<double> legalBufferLoc
        = root_->legalizeOneBuffer(bufferLoc, bufMaster->getName());

    odb::Point loc{static_cast<int>(legalBufferLoc.getX() * wireSegmentUnit_),
                   static_cast<int>(legalBufferLoc.getY() * wireSegmentUnit_)};

    // Insert buffer
    std::string clkName = root_->getClock().getSdcName();
    std::string newNetName
        = fmt::format("delaynet_{}_{}", delayBufIndex_, clkName);
    std::string newBufferName
        = fmt::format("delaybuf_{}_{}", delayBufIndex_++, clkName);

    odb::dbInst* lastBuffer = nullptr;

    // Use load pins buffering at the end
    odb::PtrSet<odb::dbObject> load_pins;
    for (odb::dbITerm* sinkInput : sinksInput) {
      load_pins.insert(sinkInput);
    }

    // load_pins are not connected yet. So this option is required.
    bool loads_on_different_nets = true;
    lastBuffer = drivingNet->insertBufferBeforeLoads(
        load_pins,
        bufMaster,
        &loc,
        newBufferName.c_str(),
        newNetName.c_str(),
        odb::dbNameUniquifyType::IF_NEEDED,
        loads_on_different_nets);

    debugPrint(logger_,
               CTS,
               "insertion delay",
               1,
               "new delay buffer {} inserted at ({} {})",
               lastBuffer->getName(),
               loc.getX(),
               loc.getY());

    // Update the driving iterm & net to insert a next buffer on it
    odb::dbITerm* drvrPin = lastBuffer->getFirstOutput();
    drivingNet = drvrPin->getNet();

    // Update return buffer (the first buffer inserted)
    if (returnBuffer == nullptr) {
      returnBuffer = lastBuffer;
    }
  }

  return getFirstInput(returnBuffer);
}

bool LatencyBalancer::propagateClock(odb::dbITerm* input)
{
  odb::dbInst* inst = input->getInst();
  sta::Cell* masterCell = network_->dbToSta(inst->getMaster());
  sta::LibertyCell* libertyCell = network_->libertyCell(masterCell);

  if (!libertyCell) {
    return false;
  }
  // Clock tree buffers
  if (libertyCell->isInverter() || libertyCell->isBuffer()) {
    return true;
  }
  // Combinational components
  if (!libertyCell->isSequential()) {
    return true;
  }
  sta::LibertyPort* inputPort
      = libertyCell->findLibertyPort(input->getMTerm()->getConstName());

  // Clock Gater / Latch improvised as clock gater
  if (inputPort) {
    return inputPort->isClockGateClock() || inputPort->isLatchData();
  }

  return false;
}

bool LatencyBalancer::isSink(odb::dbITerm* iterm)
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

void LatencyBalancer::showGraph()
{
  logger_->report("Graph built:");
  for (const auto& node : graph_) {
    odb::dbITerm* inputTerm = node.inputTerm;
    logger_->report(" Node {}", node.name);
    logger_->report("   id       = {}", node.id);
    logger_->report("   delay    = {}", node.arrival.value_or(0.0));
    logger_->report("   n buffer = {}", node.nBuffInsert);
    logger_->report("   in Term  = {}",
                    inputTerm == nullptr ? "no dbITerm" : inputTerm->getName());
    logger_->report("   childern [");
    for (int cId : node.childrenIds) {
      logger_->report("              {},", cId);
    }
    logger_->report("            ]");
  }
}

}  // namespace cts

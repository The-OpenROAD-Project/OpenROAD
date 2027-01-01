// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "est/EstimateParasitics.h"

#include <omp.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <ostream>
#include <set>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AbstractSteinerRenderer.h"
#include "MakeWireParasitics.h"
#include "OdbCallBack.h"
#include "db_sta/SpefWriter.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "drt/PinAccessService.h"
#include "est/ParasiticsService.h"
#include "est/SteinerTree.h"
#include "grt/GRoute.h"
#include "grt/GlobalRouter.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/ArcDelayCalc.hh"
#include "sta/Clock.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/Report.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "stt/SteinerTreeBuilder.h"
#include "utl/Logger.h"
#include "utl/ServiceRegistry.h"

namespace est {

using utl::EST;

using sta::NetConnectedPinIterator;
using sta::NetIterator;
using sta::Parasitic;
using sta::Parasitics;
using sta::Pin;
using sta::PinSet;
using sta::Scene;

using odb::dbInst;
using odb::dbMasterType;
using odb::dbModInst;

EstimateParasitics::EstimateParasitics(utl::Logger* logger,
                                       utl::ServiceRegistry* service_registry,
                                       odb::dbDatabase* db,
                                       sta::dbSta* sta,
                                       stt::SteinerTreeBuilder* stt_builder,
                                       grt::GlobalRouter* global_router)
    : logger_(logger),
      service_registry_(service_registry),
      stt_builder_(stt_builder),
      global_router_(global_router),
      db_network_(sta->getDbNetwork()),
      db_(db)
{
  dbStaState::init(sta);
  db_cbk_ = std::make_unique<OdbCallBack>(this, network_, db_network_);
  service_registry_->provide<ParasiticsService>(this);
}

EstimateParasitics::~EstimateParasitics()
{
  service_registry_->withdraw<ParasiticsService>(this);
}

void EstimateParasitics::estimateAllGlobalRouteParasitics(const int threads)
{
  clearParasitics(threads);
  auto routes = global_router_->getPartialRoutes();
  // The est_rc debug report prints per net: keep it in net order.
  if (threads <= 1 || logger_->debugCheck(EST, "est_rc", 1)) {
    for (auto& [db_net, route] : routes) {
      estimateGlobalRouteParasitics(db_net, route);
    }
    return;
  }

  std::vector<std::pair<odb::dbNet*, grt::GRoute*>> work;
  work.reserve(routes.size());
  for (auto& [db_net, route] : routes) {
    if (!route.empty()) {
      work.emplace_back(db_net, &route);
    }
  }
  estimateRoutesInParallel(work, threads, /*partial=*/true, /*full_chip=*/true);
}

void EstimateParasitics::estimateRoutesInParallel(
    const std::vector<std::pair<odb::dbNet*, grt::GRoute*>>& work,
    int threads,
    const bool partial,
    const bool full_chip)
{
  if (work.empty()) {
    return;
  }
  // Cap thread count (and arc delay calculator copies) so each worker gets at
  // least kMinNetsPerThread nets, matching updatePlacementParasitics().
  constexpr size_t kMinNetsPerThread = 4;
  threads = std::min(
      threads, std::max(1, static_cast<int>(work.size() / kMinNetsPerThread)));
  // Each net is estimated and reduced on its own and stored by net and
  // driver pin, so the result does not depend on the thread count or the
  // order the threads run in. The parasitics store is not locked, so its
  // entries are made before the threads; the reduction goes through one arc
  // delay calculator per thread, as sta::GraphDelayCalc does for its threads.
  std::vector<std::unique_ptr<sta::ArcDelayCalc>> calcs;
  calcs.reserve(threads);
  for (int i = 0; i < threads; ++i) {
    calcs.emplace_back(sta_->arcDelayCalc()->copy());
  }
  // resetParasitics() has made the entries of a full chip.
  if (!full_chip) {
    ensureParasiticsForThreads(work);
  }
  odb::dbTech* tech = block_->getTech();
  const int count = static_cast<int>(work.size());
#pragma omp parallel for num_threads(threads) \
    schedule(dynamic, std::clamp(count / (threads * 4), 1, 64))
  for (int i = 0; i < count; ++i) {
    auto [db_net, route] = work[i];
    MakeWireParasitics builder(logger_,
                               this,
                               sta_,
                               tech,
                               block_,
                               global_router_,
                               calcs[omp_get_thread_num()].get());
    // A partial route before layer assignment is 2D; a full route is
    // always estimated as a 3D one, as the serial loops do.
    if (!partial || route->at(0).is3DRoute()) {
      builder.estimateParasitics(db_net, *route, nullptr);
    } else {
      builder.estimateParasitics(db_net, *route);
    }
  }
}

namespace {

// Pre-create per-net and per-driver entries in ConcreteParasitics serially so
// OpenMP workers only look up existing std::map nodes.
void ensureNetParasitics(sta::Parasitics* parasitics,
                         const sta::Network* network,
                         const sta::Net* net)
{
  if (parasitics->findParasiticNetwork(net) == nullptr) {
    parasitics->makeParasiticNetwork(net, false);
  } else {
    // Match ConcreteParasitics::ensureReducedParasitics() and
    // DelayCalcBase::reduceParasitic() so newly connected or multi-driver pins
    // already have drvr_parasitic_map_ entries.
    std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
        network->connectedPinIterator(net));
    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      if (network->isDriver(pin)) {
        parasitics->ensureParasitics(pin);
      }
    }
  }
}

}  // namespace

void EstimateParasitics::ensureParasiticsForThreads(
    const std::vector<std::pair<odb::dbNet*, grt::GRoute*>>& work)
{
  std::set<sta::Parasitics*> done;
  for (Scene* scene : sta_->scenes()) {
    for (const sta::MinMax* min_max : sta::MinMax::range()) {
      sta::Parasitics* parasitics = scene->parasitics(min_max);
      if (parasitics && done.insert(parasitics).second) {
        for (const auto& [db_net, route] : work) {
          ensureNetParasitics(
              parasitics, network_, db_network_->dbToSta(db_net));
        }
      }
    }
  }
}

void EstimateParasitics::updateGlobalRouteParasitics(
    const std::vector<std::pair<odb::dbNet*, grt::GRoute*>>& routes,
    const int threads)
{
  std::vector<std::pair<odb::dbNet*, grt::GRoute*>> work;
  work.reserve(routes.size());
  for (const auto& [db_net, route] : routes) {
    if (db_net != nullptr && !route->empty()) {
      work.emplace_back(db_net, route);
    }
  }
  // The est_rc debug report prints per net: keep it in net order.
  if (threads <= 1 || logger_->debugCheck(EST, "est_rc", 1)) {
    for (const auto& [db_net, route] : work) {
      estimateGlobalRouteParasitics(db_net, *route);
    }
  } else {
    initBlock();
    estimateRoutesInParallel(
        work, threads, /*partial=*/true, /*full_chip=*/false);
  }
  // Annotating parasitics alone leaves stale cached delays in the timer.
  for (const auto& [db_net, route] : work) {
    sta_->delaysInvalidFromFanin(db_network_->dbToSta(db_net));
  }
}

void EstimateParasitics::initSteinerRenderer(
    std::unique_ptr<est::AbstractSteinerRenderer> steiner_renderer)
{
  if (steiner_renderer_) {
    logger_->warn(EST, 4, "Steiner renderer already initialized.");
    return;
  }
  steiner_renderer_ = std::move(steiner_renderer);
}

////////////////////////////////////////////////////////////////

void EstimateParasitics::setLayerRC(odb::dbTechLayer* layer,
                                    const sta::Scene* corner,
                                    double res,
                                    double cap)
{
  assert(layer != nullptr);

  const int layer_num = layer->getNumber();
  assert(layer_num >= 0);

  const size_t corner_count = sta_->scenes().size();
  const size_t req_size
      = std::max(static_cast<size_t>(layer_num + 1),
                 static_cast<size_t>(layer->getTech()->getLayerCount() + 1));
  if (layer_res_.size() < req_size) {
    layer_res_.resize(req_size);
    layer_cap_.resize(req_size);
  }
  layer_res_[layer_num].resize(corner_count, 0.0);
  layer_cap_[layer_num].resize(corner_count, 0.0);
  layer_res_[layer_num][corner->index()] = res;
  layer_cap_[layer_num][corner->index()] = cap;
}

void EstimateParasitics::layerRC(odb::dbTechLayer* layer,
                                 const sta::Scene* corner,
                                 // Return values.
                                 double& res,
                                 double& cap) const
{
  assert(layer != nullptr);

  const int layer_num = layer->getNumber();
  assert(layer_num >= 0);

  const size_t corner_idx = corner->index();
  if (static_cast<size_t>(layer_num) < layer_res_.size()) {
    const auto& res_v = layer_res_[layer_num];
    const auto& cap_v = layer_cap_[layer_num];
    res = corner_idx < res_v.size() ? res_v[corner_idx] : 0.0;
    cap = corner_idx < cap_v.size() ? cap_v[corner_idx] : 0.0;
  } else {
    res = 0.0;
    cap = 0.0;
  }
}

void EstimateParasitics::layerRC(odb::dbTechLayer* layer,
                                 double& res,
                                 double& cap) const
{
  // LEF fallbacks for a scene without set_layer_rc, matching
  // MakeWireParasitics::layerRC and MakeWireParasitics::getCutLayerRes.
  double lef_res = 0.0;
  double lef_cap = 0.0;
  if (layer->getType() == odb::dbTechLayerType::CUT) {
    lef_res = layer->getResistance();
  } else if (layer->getType() == odb::dbTechLayerType::ROUTING) {
    const double width_um
        = layer->getWidth()
          / static_cast<double>(layer->getTech()->getDbUnitsPerMicron());
    if (width_um > 0.0) {
      lef_res = 1e6 * layer->getResistance() / width_um;
    }
    lef_cap = 1e-6
              * (width_um * layer->getCapacitance()
                 + 2 * layer->getEdgeCapacitance());
  }

  // The largest over scenes, so the router sees the slowest corner's RC.
  // Each scene falls back to LEF on its own, as extraction does.
  res = 0.0;
  cap = 0.0;
  bool any_scene = false;
  for (const sta::Scene* scene : sta_->scenes()) {
    any_scene = true;
    double scene_res = 0.0;
    double scene_cap = 0.0;
    layerRC(layer, scene, scene_res, scene_cap);
    res = std::max(res, scene_res == 0.0 ? lef_res : scene_res);
    cap = std::max(cap, scene_cap == 0.0 ? lef_cap : scene_cap);
  }
  if (!any_scene) {
    res = lef_res;
    cap = lef_cap;
  }
}

////////////////////////////////////////////////////////////////

odb::dbTech* EstimateParasitics::currentTech() const
{
  if (block_ != nullptr) {
    return block_->getTech();
  }
  odb::dbChip* chip = db_->getChip();
  return chip != nullptr ? chip->getTech() : nullptr;
}

void EstimateParasitics::addClkLayer(odb::dbTech* tech, odb::dbTechLayer* layer)
{
  WireRC& wire_rc = wireRC(tech);
  wire_rc.clk_layers.push_back(layer);
}

void EstimateParasitics::addSignalLayer(odb::dbTech* tech,
                                        odb::dbTechLayer* layer)
{
  WireRC& wire_rc = wireRC(tech);
  wire_rc.signal_layers.push_back(layer);
}

void EstimateParasitics::clearClkLayers(odb::dbTech* tech)
{
  if (auto it = wire_rc_.find(tech); it != wire_rc_.end()) {
    it->second.clk_layers.clear();
  }
}

void EstimateParasitics::clearSignalLayers(odb::dbTech* tech)
{
  if (auto it = wire_rc_.find(tech); it != wire_rc_.end()) {
    it->second.signal_layers.clear();
  }
}

void EstimateParasitics::sortClkAndSignalLayers()
{
  auto sort_layers = [](const odb::dbTechLayer* a, const odb::dbTechLayer* b) {
    return a->getNumber() < b->getNumber();
  };

  for (auto& [tech, wire_rc] : wire_rc_) {
    std::ranges::sort(wire_rc.clk_layers, sort_layers);
    std::ranges::sort(wire_rc.signal_layers, sort_layers);
  }
}

void EstimateParasitics::setHWireSignalRC(odb::dbTech* tech,
                                          const sta::Scene* scene,
                                          double res,
                                          double cap)
{
  WireRC& wire_rc = wireRC(tech);
  wire_rc.signal_res.resize(sta_->scenes().size());
  wire_rc.signal_cap.resize(sta_->scenes().size());
  wire_rc.signal_res[scene->index()].h_res = res;
  wire_rc.signal_cap[scene->index()].h_cap = cap;
}

void EstimateParasitics::setVWireSignalRC(odb::dbTech* tech,
                                          const sta::Scene* scene,
                                          double res,
                                          double cap)
{
  WireRC& wire_rc = wireRC(tech);
  wire_rc.signal_res.resize(sta_->scenes().size());
  wire_rc.signal_cap.resize(sta_->scenes().size());
  wire_rc.signal_res[scene->index()].v_res = res;
  wire_rc.signal_cap[scene->index()].v_cap = cap;
}

// Defined outside the header; all instantiations live in this file.
template <typename T>
const std::vector<T>& EstimateParasitics::resolveWireRC(
    std::vector<T> WireRC::* category) const
{
  static const std::vector<T> empty;
  odb::dbTech* tech = currentTech();
  auto it = wire_rc_.find(tech);
  if (it != wire_rc_.end() && !(it->second.*category).empty()) {
    return it->second.*category;
  }
  if (tech != nullptr) {
    it = wire_rc_.find(nullptr);
    if (it != wire_rc_.end() && !(it->second.*category).empty()) {
      return it->second.*category;
    }
  }
  return empty;
}

double EstimateParasitics::wireSignalResistance(const sta::Scene* scene) const
{
  const auto& signal_res = resolveWireRC(&WireRC::signal_res);
  if (signal_res.empty()) {
    return 0.0;
  }
  return (signal_res[scene->index()].h_res + signal_res[scene->index()].v_res)
         / 2;
}

double EstimateParasitics::wireSignalHResistance(const sta::Scene* scene) const
{
  const auto& signal_res = resolveWireRC(&WireRC::signal_res);
  if (signal_res.empty()) {
    return 0.0;
  }
  return signal_res[scene->index()].h_res;
}

double EstimateParasitics::wireSignalVResistance(const sta::Scene* scene) const
{
  const auto& signal_res = resolveWireRC(&WireRC::signal_res);
  if (signal_res.empty()) {
    return 0.0;
  }
  return signal_res[scene->index()].v_res;
}

double EstimateParasitics::wireSignalCapacitance(const sta::Scene* scene) const
{
  const auto& signal_cap = resolveWireRC(&WireRC::signal_cap);
  if (signal_cap.empty()) {
    return 0.0;
  }
  return (signal_cap[scene->index()].h_cap + signal_cap[scene->index()].v_cap)
         / 2;
}

double EstimateParasitics::wireSignalHCapacitance(const sta::Scene* scene) const
{
  const auto& signal_cap = resolveWireRC(&WireRC::signal_cap);
  if (signal_cap.empty()) {
    return 0.0;
  }
  return signal_cap[scene->index()].h_cap;
}

double EstimateParasitics::wireSignalVCapacitance(const sta::Scene* scene) const
{
  const auto& signal_cap = resolveWireRC(&WireRC::signal_cap);
  if (signal_cap.empty()) {
    return 0.0;
  }
  return signal_cap[scene->index()].v_cap;
}

void EstimateParasitics::wireSignalRC(const sta::Scene* scene,
                                      // Return values.
                                      double& res,
                                      double& cap) const
{
  const auto& resistance = resolveWireRC(&WireRC::signal_res);
  const auto& capacitance = resolveWireRC(&WireRC::signal_cap);
  res = resistance.empty() ? 0.0
                           : (resistance[scene->index()].h_res
                              + resistance[scene->index()].v_res)
                                 / 2;
  cap = capacitance.empty() ? 0.0
                            : (capacitance[scene->index()].h_cap
                               + capacitance[scene->index()].v_cap)
                                  / 2;
}

void EstimateParasitics::setHWireClkRC(odb::dbTech* tech,
                                       const sta::Scene* scene,
                                       double res,
                                       double cap)
{
  WireRC& wire_rc = wireRC(tech);
  wire_rc.clk_res.resize(sta_->scenes().size());
  wire_rc.clk_cap.resize(sta_->scenes().size());
  wire_rc.clk_res[scene->index()].h_res = res;
  wire_rc.clk_cap[scene->index()].h_cap = cap;
}

void EstimateParasitics::setVWireClkRC(odb::dbTech* tech,
                                       const sta::Scene* scene,
                                       double res,
                                       double cap)
{
  WireRC& wire_rc = wireRC(tech);
  wire_rc.clk_res.resize(sta_->scenes().size());
  wire_rc.clk_cap.resize(sta_->scenes().size());
  wire_rc.clk_res[scene->index()].v_res = res;
  wire_rc.clk_cap[scene->index()].v_cap = cap;
}

double EstimateParasitics::wireClkResistance(const sta::Scene* scene) const
{
  const auto& clk_res = resolveWireRC(&WireRC::clk_res);
  if (clk_res.empty()) {
    return 0.0;
  }
  return (clk_res[scene->index()].h_res + clk_res[scene->index()].v_res) / 2;
}

double EstimateParasitics::wireClkHResistance(const sta::Scene* scene) const
{
  const auto& clk_res = resolveWireRC(&WireRC::clk_res);
  if (clk_res.empty()) {
    return 0.0;
  }
  return clk_res[scene->index()].h_res;
}

double EstimateParasitics::wireClkVResistance(const sta::Scene* scene) const
{
  const auto& clk_res = resolveWireRC(&WireRC::clk_res);
  if (clk_res.empty()) {
    return 0.0;
  }
  return clk_res[scene->index()].v_res;
}

double EstimateParasitics::wireClkCapacitance(const sta::Scene* scene) const
{
  const auto& clk_cap = resolveWireRC(&WireRC::clk_cap);
  if (clk_cap.empty()) {
    return 0.0;
  }
  return (clk_cap[scene->index()].h_cap + clk_cap[scene->index()].v_cap) / 2;
}

double EstimateParasitics::wireClkHCapacitance(const sta::Scene* scene) const
{
  const auto& clk_cap = resolveWireRC(&WireRC::clk_cap);
  if (clk_cap.empty()) {
    return 0.0;
  }
  return clk_cap[scene->index()].h_cap;
}

double EstimateParasitics::wireClkVCapacitance(const sta::Scene* scene) const
{
  const auto& clk_cap = resolveWireRC(&WireRC::clk_cap);
  if (clk_cap.empty()) {
    return 0.0;
  }
  return clk_cap[scene->index()].v_cap;
}

////////////////////////////////////////////////////////////////

void EstimateParasitics::setDbCbkOwner(odb::dbBlock* block)
{
  db_cbk_->addOwner(block);
}
void EstimateParasitics::removeDbCbkOwner()
{
  db_cbk_->removeOwner();
}

// block_ indicates core_, design_area_, db_network_ etc valid.
void EstimateParasitics::initBlock()
{
  if (db_->getChip() == nullptr) {
    logger_->error(EST, 162, "Database does not have a loaded design");
  }

  if (block_ == nullptr) {
    block_ = db_->getChip()->getBlock();
  }

  if (block_ == nullptr) {
    logger_->error(EST, 163, "Database has no block");
  }

  dbu_ = block_->getTech()->getDbUnitsPerMicron();
  if (!db_cbk_->hasOwner()) {
    db_cbk_->addOwner(block_);
  }
}

void EstimateParasitics::initChip(odb::dbChip* chip)
{
  odb::dbBlock* block = chip ? chip->getBlock() : nullptr;
  if (block == nullptr) {
    logger_->error(EST, 167, "Chip has no block to estimate");
  }

  if (block_ != block) {
    if (db_cbk_->hasOwner()) {
      db_cbk_->removeOwner();
    }
    block_ = block;
    // The stores hold the parasitics of the other block.
    estimated_stores_.clear();
  }
  initBlock();
}

ParasiticsSrc EstimateParasitics::designParasiticsSrc()
{
  if (spef_read_) {
    debugPrint(logger_,
               EST,
               "estimate_parasitics",
               1,
               "parasitics were read from SPEF, not estimated");
    return ParasiticsSrc::kNone;
  }
  if (!global_router_->designIsPlaced()) {
    logger_->error(
        EST, 9, "The design is not placed: no parasitics to estimate.");
  }
  if (canEstimateFromGlobalRoutes()) {
    return ParasiticsSrc::kGlobalRouting;
  }
  if (global_router_->haveCongestedRoutes()) {
    logger_->error(EST,
                   20,
                   "The global routes are congested. Use global_route "
                   "-allow_congestion to estimate parasitics from them.");
  }
  for (const sta::Scene* scene : sta_->scenes()) {
    if (wireSignalCapacitance(scene) == 0.0) {
      logger_->error(EST,
                     14,
                     "wire capacitance for corner {} is zero. Use the "
                     "set_wire_rc command to set wire resistance and "
                     "capacitance.",
                     scene->name());
    }
  }
  return ParasiticsSrc::kPlacement;
}

const char* EstimateParasitics::parasiticsSource() const
{
  if (spef_read_) {
    return "spef";
  }
  switch (parasitics_src_) {
    case ParasiticsSrc::kPlacement:
      return "placement";
    case ParasiticsSrc::kGlobalRouting:
      return "global_routing";
    case ParasiticsSrc::kDetailedRouting:
      return "detailed_routing";
    case ParasiticsSrc::kNone:
      break;
  }
  return "none";
}

void EstimateParasitics::estimateParasitics(ParasiticsSrc src)
{
  std::map<sta::Scene*, std::ostream*> spef_streams;
  estimateParasitics(src, spef_streams);
}

bool EstimateParasitics::canEstimateFromGlobalRoutes()
{
  return global_router_->haveRoutes()
         && !global_router_->routesFromDetailedRouteGuides();
}

void EstimateParasitics::checkParasiticsSrc(ParasiticsSrc src)
{
  if (src == ParasiticsSrc::kGlobalRouting
      && global_router_->routesFromDetailedRouteGuides()) {
    logger_->error(EST,
                   21,
                   "The database guides come from detailed routing and cannot "
                   "rebuild global routes. Use estimate_parasitics -placement "
                   "or read_spef.");
  }
}

void EstimateParasitics::estimateParasitics(
    ParasiticsSrc src,
    std::map<sta::Scene*, std::ostream*>& spef_streams)
{
  // Reject the source before the first state change below.
  checkParasiticsSrc(src);
  initBlock();
  spef_read_ = false;
  std::unique_ptr<sta::SpefWriter> spef_writer;
  if (!spef_streams.empty()) {
    spef_writer
        = std::make_unique<sta::SpefWriter>(logger_, sta_, spef_streams);
  }

  switch (src) {
    case ParasiticsSrc::kPlacement:
      estimateWireParasitics(spef_writer.get());
      parasitics_src_ = ParasiticsSrc::kPlacement;
      break;
    case ParasiticsSrc::kGlobalRouting:
      estimateGlobalRouteRC(spef_writer.get());
      parasitics_src_ = ParasiticsSrc::kGlobalRouting;
      break;
    case ParasiticsSrc::kDetailedRouting:
      // TODO: call rcx to extract parasitics and load them to STA
      parasitics_src_ = ParasiticsSrc::kDetailedRouting;
      break;
    case ParasiticsSrc::kNone:
      break;
  }
}

bool EstimateParasitics::haveEstimatedParasitics() const
{
  return parasitics_src_ != ParasiticsSrc::kNone;
}

void EstimateParasitics::updatePlacementParasitics()
{
  std::vector<std::pair<const sta::Pin*, const sta::Net*>> work;
  work.reserve(parasitics_invalid_.size());
  for (const sta::Net* net : parasitics_invalid_) {
    if (defer_ideal_clock_parasitics_) {
      if (isSkipNet(net, /*skip_all_ideal_clocks=*/true)) {
        if (!isSkipNet(net, /*skip_all_ideal_clocks=*/false)) {
          deferred_ideal_clock_nets_.insert(net);
        }
        continue;
      }
    } else if (isSkipNet(net)) {
      continue;
    }
    //
    // TODO: remove this check (we expect all to be flat net)
    //
    if (!db_network_->isFlat(net)) {
      debugPrint(logger_,
                 EST,
                 "estimate_parasitics",
                 1,
                 "non-flat net {} is skipped",
                 sdc_network_->pathName(net));
      continue;
    }
    // Mirrors the filter in estimateWireParasitic() so the serial
    // pre-creation below doesn't allocate entries for power/ground/special
    // nets.
    if (network_->isPower(net) || network_->isGround(net)
        || db_network_->staToDb(net)->isSpecial()) {
      continue;
    }
    const PinSet* drivers = network_->drivers(net);
    if (drivers && !drivers->empty()) {
      work.emplace_back(*drivers->begin(), net);
    }
  }

  constexpr size_t kMinParallelNets = 32;
  constexpr size_t kMinNetsPerThread = 4;
  constexpr int kParallelChunkSize = 16;

  // Fall back to serial when debug logging is active to keep log output
  // ordered and avoid racing on logger formatting.
  const int max_threads = logger_->debugCheck(EST, "estimate_parasitics", 1)
                                  || logger_->debugCheck(EST, "steiner", 1)
                              ? 1
                              : sta_->threadCount();
  if (max_threads <= 1 || work.size() < kMinParallelNets) {
    for (const auto& [drvr_pin, net] : work) {
      debugPrint(logger_,
                 EST,
                 "estimate_parasitics",
                 1,
                 "net {} para is estimated for placement",
                 sdc_network_->pathName(net));
      estimateWireParasitic(drvr_pin, net);
    }
    return;
  }

  const int threads = std::min(
      max_threads, static_cast<int>(work.size() / kMinNetsPerThread));
  stt_builder_->prepareForThreads();
  std::vector<std::unique_ptr<sta::ArcDelayCalc>> calcs;
  calcs.reserve(threads);
  for (int i = 0; i < threads; ++i) {
    calcs.emplace_back(arc_delay_calc_->copy());
  }
  // Pre-create Parasitics map entries serially (without clearing existing
  // networks) so workers only mutate disjoint per-net/per-driver objects and
  // early exits in estimateWireParasiticSteiner() match the serial path.
  std::set<sta::Parasitics*> done;
  for (Scene* scene : sta_->scenes()) {
    for (const sta::MinMax* min_max : sta::MinMax::range()) {
      sta::Parasitics* parasitics = scene->parasitics(min_max);
      if (parasitics && done.insert(parasitics).second) {
        for (const auto& entry : work) {
          ensureNetParasitics(parasitics, network_, entry.second);
        }
      }
    }
  }
  const size_t count = work.size();
#pragma omp parallel for num_threads(threads) \
    schedule(dynamic, kParallelChunkSize)
  for (size_t i = 0; i < count; ++i) {
    const auto& [drvr_pin, net] = work[i];
    estimateWireParasitic(
        drvr_pin, net, nullptr, calcs[omp_get_thread_num()].get());
  }
}

void EstimateParasitics::updateRoutedParasitics()
{
  const bool defer_grt
      = defer_grt_updates_ && parasitics_src_ == ParasiticsSrc::kGlobalRouting;
  if (!defer_grt) {
    // TODO: update detailed route for modified nets
    // Also re-estimate the nets the router moved beyond the edited ones.
    for (odb::dbNet* db_net : incr_groute_->updateRoutes()) {
      parasiticsInvalid(db_net);
    }
  }
  auto& routes = global_router_->getRoutes();
  std::vector<std::pair<odb::dbNet*, grt::GRoute*>> work;
  if (!defer_grt) {
    work.reserve(parasitics_invalid_.size());
  }
  for (const sta::Net* net : parasitics_invalid_) {
    if (defer_ideal_clock_parasitics_) {
      if (isSkipNet(net, /*skip_all_ideal_clocks=*/true)) {
        if (!isSkipNet(net, /*skip_all_ideal_clocks=*/false)) {
          deferred_ideal_clock_nets_.insert(net);
        }
        continue;
      }
    } else if (isSkipNet(net)) {
      continue;
    }
    if (defer_grt) {
      estimateWireParasitic(net);
      deferred_grt_nets_.insert(net);
    } else {
      odb::dbNet* db_net = db_network_->staToDb(net);
      auto iter = routes.find(db_net);
      if (iter != routes.end() && !iter->second.empty()) {
        work.emplace_back(db_net, &iter->second);
      }
    }
  }
  if (work.empty()) {
    return;
  }
  constexpr size_t kMinParallelNets = 32;
  const int threads
      = logger_->debugCheck(EST, "est_rc", 1)
                || logger_->debugCheck(EST, "estimate_parasitics", 1)
            ? 1
            : sta_->threadCount();
  if (threads > 1 && work.size() >= kMinParallelNets) {
    estimateRoutesInParallel(
        work, threads, /*partial=*/false, /*full_chip=*/false);
  } else {
    for (const auto& [db_net, route] : work) {
      debugPrint(logger_,
                 EST,
                 "estimate_parasitics",
                 1,
                 "net {} para is estimated for GR or DR",
                 sdc_network_->pathName(db_network_->dbToSta(db_net)));
      MakeWireParasitics builder(
          logger_, this, sta_, block_->getTech(), block_, global_router_);
      builder.estimateParasitics(db_net, *route, nullptr);
    }
  }
}

void EstimateParasitics::updateParasitics()
{
  if (!incremental_parasitics_enabled_) {
    logger_->error(
        EST,
        109,
        "updateParasitics() called with incremental parasitics disabled");
  }

  // Call clearNetDrvrPinMap only without full blown ConcreteNetwork::clear()
  // This is because netlist changes may invalidate cached net driver pin data
  sta::LibertyLibrary* default_lib = network_->defaultLibertyLibrary();
  network_->sta::Network::clear();
  network_->setDefaultLibertyLibrary(default_lib);

  if (!defer_ideal_clock_parasitics_ && !deferred_ideal_clock_nets_.empty()) {
    parasitics_invalid_.insert(deferred_ideal_clock_nets_.begin(),
                               deferred_ideal_clock_nets_.end());
    deferred_ideal_clock_nets_.clear();
  }

  switch (parasitics_src_) {
    case ParasiticsSrc::kPlacement:
      updatePlacementParasitics();
      break;
    case ParasiticsSrc::kGlobalRouting:
    case ParasiticsSrc::kDetailedRouting:
      updateRoutedParasitics();
      break;
    case ParasiticsSrc::kNone:
      break;
  }

  // Router calls into the timer. This means the timer could be caching
  // delays calculated in the interim period before we had put new parasitic
  // annotations on the nets affected by a network edit. We need to explicitly
  // invalidate those delays. Do it in bulk instead of interleaving with each
  // groute call.
  if (parasitics_src_ != ParasiticsSrc::kNone) {
    for (const sta::Net* net : parasitics_invalid_) {
      // STA/rsz do not time ideal clock nets, so skip delay invalidation for
      // all ideal clocks even when their parasitics were re-estimated above.
      if (isSkipNet(net, /*skip_all_ideal_clocks=*/true)) {
        continue;
      }
      debugPrint(logger_,
                 EST,
                 "estimate_parasitics",
                 1,
                 "net {} delays from fanin invalidated",
                 sdc_network_->pathName(net));
      sta_->delaysInvalidFromFanin(net);
    }
  }
  parasitics_invalid_.clear();
  observer_estimated_nets_.clear();
}

void EstimateParasitics::updateParasiticsForObserver()
{
  std::unordered_set<const sta::Net*, NetHash> estimated
      = std::move(observer_estimated_nets_);
  estimated.insert(parasitics_invalid_.begin(), parasitics_invalid_.end());
  updateParasitics();
  observer_estimated_nets_ = std::move(estimated);
}

bool EstimateParasitics::parasiticsValid() const
{
  return parasitics_invalid_.empty();
}

size_t EstimateParasitics::pendingNetCount() const
{
  size_t count = parasitics_invalid_.size();
  for (const sta::Net* net : observer_estimated_nets_) {
    if (!parasitics_invalid_.contains(net)) {
      ++count;
    }
  }
  return count;
}

bool EstimateParasitics::ensureWireParasitic(const sta::Pin* drvr_pin)
{
  const sta::Net* net = db_network_->dbToSta(db_network_->flatNet(drvr_pin));

  if (net) {
    return ensureWireParasitic(drvr_pin, net);
  }
  return false;
}

bool EstimateParasitics::hasValidWireParasitic(const sta::Pin* drvr_pin,
                                               const sta::Net* net) const
{
  if (observer_estimated_nets_.contains(net) || sta_->scenes().empty()) {
    return false;
  }
  const Scene* corner = sta_->scenes().front();
  const Parasitics* parasitics = corner->parasitics(max_);
  return !parasitics_invalid_.contains(net)
         && !deferred_ideal_clock_nets_.contains(net) && parasitics != nullptr
         && parasitics->findPiElmore(drvr_pin, sta::RiseFall::rise(), max_)
                != nullptr;
}

bool EstimateParasitics::ensureWireParasitic(const sta::Pin* drvr_pin,
                                             const sta::Net* net)
{
  if (hasValidWireParasitic(drvr_pin, net)) {
    return false;
  }

  // An incremental update would have estimated a net that an observer
  // estimated early here, as the switch below does for an invalid net.
  if (parasitics_src_ == ParasiticsSrc::kPlacement
      || parasitics_src_ == ParasiticsSrc::kGlobalRouting) {
    observer_estimated_nets_.erase(net);
  }

  if (sta_->scenes().empty()) {
    return false;
  }

  // Sufficient to check for parasitic for one corner because
  // they are all made at the same time.
  const Scene* corner = sta_->scenes().front();
  Parasitics* parasitics = corner->parasitics(max_);
  if (parasitics_invalid_.contains(net)
      || deferred_ideal_clock_nets_.contains(net) || parasitics == nullptr
      || parasitics->findPiElmore(drvr_pin, sta::RiseFall::rise(), max_)
             == nullptr) {
    switch (parasitics_src_) {
      case ParasiticsSrc::kPlacement:
        estimateWireParasitic(drvr_pin, net);
        parasitics_invalid_.erase(net);
        deferred_ideal_clock_nets_.erase(net);
        return true;
      case ParasiticsSrc::kGlobalRouting: {
        if (defer_grt_updates_) {
          // Skip untouched nets without pi-elmore (e.g. single-pin/dangling).
          if (!parasitics_invalid_.contains(net)
              && !deferred_ideal_clock_nets_.contains(net)
              && parasitics != nullptr) {
            return false;
          }
          estimateWireParasitic(drvr_pin, net);
          deferred_grt_nets_.insert(net);
        } else {
          // Other rerouted nets stay invalid until the next updateParasitics.
          for (odb::dbNet* db_net : incr_groute_->updateRoutes()) {
            parasiticsInvalid(db_net);
          }
          estimateGlobalRouteRC(db_network_->staToDb(net));
        }
        parasitics_invalid_.erase(net);
        deferred_ideal_clock_nets_.erase(net);
        return true;
      }
      case ParasiticsSrc::kDetailedRouting:
        // TODO: call incremental drt for the modified net
        break;
      case ParasiticsSrc::kNone:
        break;
    }
  }
  return false;
}

void EstimateParasitics::estimateGlobalRouteRC(sta::SpefWriter* spef_writer)
{
  deferred_ideal_clock_nets_.clear();
  deferred_grt_nets_.clear();
  const int threads = sta_->threadCount();
  resetParasitics(threads);

  auto& routes = global_router_->getRoutes();
  // A SPEF file and the est_rc debug report are written per net: keep
  // them in net order.
  if (spef_writer || threads <= 1 || logger_->debugCheck(EST, "est_rc", 1)) {
    MakeWireParasitics builder(
        logger_, this, sta_, block_->getTech(), block_, global_router_);
    for (auto& [db_net, route] : routes) {
      if (!route.empty()) {
        builder.estimateParasitics(db_net, route, spef_writer);
      }
    }
    return;
  }

  std::vector<std::pair<odb::dbNet*, grt::GRoute*>> work;
  work.reserve(routes.size());
  for (auto& [db_net, route] : routes) {
    if (!route.empty()) {
      work.emplace_back(db_net, &route);
    }
  }
  estimateRoutesInParallel(
      work, threads, /*partial=*/false, /*full_chip=*/true);
}

void EstimateParasitics::estimateGlobalRouteRC(odb::dbNet* db_net)
{
  MakeWireParasitics builder(
      logger_, this, sta_, block_->getTech(), block_, global_router_);
  auto& routes = global_router_->getRoutes();
  auto iter = routes.find(db_net);
  if (iter == routes.end()) {
    return;
  }
  grt::GRoute& route = iter->second;
  if (!route.empty()) {
    builder.estimateParasitics(db_net, route, nullptr);
  }
}

void EstimateParasitics::estimateGlobalRouteParasitics(odb::dbNet* net,
                                                       grt::GRoute& route)
{
  if (route.empty()) {
    return;
  }
  initBlock();
  MakeWireParasitics builder(
      logger_, this, sta_, block_->getTech(), block_, global_router_);

  // Check if we are estimating parasitics after layer assignment
  if (route.at(0).is3DRoute()) {
    builder.estimateParasitics(net, route, nullptr);
  } else {
    builder.estimateParasitics(net, route);
  }
}

void EstimateParasitics::clearParasitics(const int threads)
{
  deferred_ideal_clock_nets_.clear();
  deferred_grt_nets_.clear();
  initBlock();
  resetParasitics(std::max(threads, 1));
}

bool EstimateParasitics::haveEstimatedStores() const
{
  const auto& scenes = sta_->scenes();
  return std::ranges::equal(
      scenes,
      estimated_stores_,
      [this](const sta::Scene* scene, const sta::Parasitics* store) {
        return store != nullptr && scene->parasitics(min_) == store
               && scene->parasitics(max_) == store
               && sta_->findParasitics(scene->name()) == store;
      });
}

void EstimateParasitics::resetParasitics(const int threads)
{
  // Emptying the stores of an earlier estimate in place is much cheaper than
  // freeing and making an entry per net and driver pin again.
  const bool reuse = haveEstimatedStores();
  if (reuse) {
    sta_->delaysInvalid();
  } else {
    // One store per scene.
    estimated_stores_.clear();
    sta_->deleteParasitics();
    for (sta::Scene* scene : sta_->scenes()) {
      sta::Parasitics* parasitics
          = sta_->makeConcreteParasitics(scene->name(), "");
      scene->setParasitics(parasitics, sta::MinMaxAll::minMax());
      estimated_stores_.push_back(parasitics);
    }
  }

  std::vector<odb::dbInst*> insts;
  insts.reserve(block_->getInsts().size());
  for (odb::dbInst* inst : block_->getInsts()) {
    insts.push_back(inst);
  }
  std::vector<odb::dbNet*> nets;
  nets.reserve(block_->getNets().size());
  for (odb::dbNet* net : block_->getNets()) {
    nets.push_back(net);
  }

  for (sta::Parasitics* parasitics : estimated_stores_) {
    // The stores are maps without a lock: the threads find entries and empty
    // them, and the missing entries are made serially.
    auto is_missing = [&](const sta::Pin* drvr_pin) {
      if (!reuse) {
        return true;
      }
      // Only an entry holds a reduced parasitic.
      const bool has_entry
          = parasitics->findPiElmore(
                drvr_pin, sta::RiseFall::rise(), sta::MinMax::max())
            != nullptr;
      parasitics->deleteParasitics(drvr_pin);
      return !has_entry;
    };
    std::vector<std::vector<const sta::Pin*>> missing_drvrs(threads);
#pragma omp parallel for num_threads(threads) schedule(static)
    for (odb::dbInst* inst : insts) {
      auto& missing = missing_drvrs[omp_get_thread_num()];
      for (odb::dbITerm* iterm : inst->getITerms()) {
        const sta::Pin* pin = db_network_->dbToSta(iterm);
        // Empty the entry of a disconnected driver too: STA does so only for
        // the first driver of its net.
        if (network_->isDriver(pin) && is_missing(pin) && iterm->getNet()) {
          missing.push_back(pin);
        }
      }
    }
    for (odb::dbBTerm* bterm : block_->getBTerms()) {
      const sta::Pin* pin = db_network_->dbToSta(bterm);
      if (network_->isDriver(pin) && is_missing(pin)) {
        missing_drvrs.back().push_back(pin);
      }
    }
    for (const auto& drvrs : missing_drvrs) {
      for (const sta::Pin* pin : drvrs) {
        parasitics->ensureParasitics(pin);
      }
    }

    std::vector<std::vector<const sta::Net*>> missing_nets(threads);
#pragma omp parallel for num_threads(threads) schedule(static)
    for (odb::dbNet* db_net : nets) {
      const sta::Net* net = db_network_->dbToSta(db_net);
      if (parasitics->findParasiticNetwork(net)) {
        parasitics->deleteParasiticNetwork(net);
      } else if (!db_net->isSpecial()) {
        // A special net has no estimated parasitics, and making an entry
        // visits its pins: a supply net has one on every instance.
        missing_nets[omp_get_thread_num()].push_back(net);
      }
    }
    for (const auto& thread_nets : missing_nets) {
      for (const sta::Net* net : thread_nets) {
        parasitics->makeParasiticNetwork(net, false);
      }
    }
  }
}

////////////////////////////////////////////////////////////////

void EstimateParasitics::estimateWireParasitics(sta::SpefWriter* spef_writer)
{
  initBlock();
  if (!resolveWireRC(&WireRC::signal_cap).empty()) {
    for (auto mode : sta_->modes()) {
      sta_->ensureClkNetwork(mode);
    }
    // SPEF and the debug reports are written per net, in net order.
    const int threads
        = spef_writer || logger_->debugCheck(EST, "estimate_parasitics", 1)
                  || logger_->debugCheck(EST, "steiner", 1)
              ? 1
              : sta_->threadCount();
    resetParasitics(threads);

    sta::LibertyLibrary* default_lib = network_->defaultLibertyLibrary();
    // Call clearNetDrvrPinMap only without full blown ConcreteNetwork::clear()
    // This is because netlist changes may invalidate cached net driver pin data
    network_->sta::Network::clear();
    network_->setDefaultLibertyLibrary(default_lib);

    sortClkAndSignalLayers();

    // All flat nets of the block, not only those of the top instance.
    std::vector<odb::dbNet*> nets;
    nets.reserve(block_->getNets().size());
    for (odb::dbNet* db_net : block_->getNets()) {
      nets.push_back(db_net);
    }
    auto drvr_pin = [this](odb::dbNet* db_net) -> const sta::Pin* {
      return db_network_->dbToSta(db_net->getFirstDriverTerm());
    };

    // The first isSkipPin propagates constants and clock networks: do it
    // before the threads.
    const auto driven_net = std::ranges::find_if(nets, drvr_pin);
    if (driven_net != nets.end()) {
      (void) isSkipPin(drvr_pin(*driven_net));
    }
    stt_builder_->prepareForThreads();
    std::vector<std::unique_ptr<sta::ArcDelayCalc>> calcs;
    calcs.reserve(threads);
    for (int i = 0; i < threads; ++i) {
      calcs.emplace_back(arc_delay_calc_->copy());
    }
#pragma omp parallel for num_threads(threads) \
    schedule(dynamic, 64) if (threads > 1)
    for (odb::dbNet* db_net : nets) {
      if (const sta::Pin* pin = drvr_pin(db_net)) {
        estimateWireParasitic(pin,
                              db_network_->dbToSta(db_net),
                              spef_writer,
                              calcs[omp_get_thread_num()].get());
      }
    }
    parasitics_src_ = ParasiticsSrc::kPlacement;
    parasitics_invalid_.clear();
    observer_estimated_nets_.clear();
    deferred_ideal_clock_nets_.clear();
    deferred_grt_nets_.clear();
  }
}

void EstimateParasitics::estimateWireParasitic(const sta::Net* net,
                                               sta::SpefWriter* spef_writer)
{
  PinSet* drivers = network_->drivers(net);
  if (drivers && !drivers->empty()) {
    const Pin* drvr_pin = *drivers->begin();
    estimateWireParasitic(drvr_pin, net, spef_writer);
  }
}

void EstimateParasitics::estimateWireParasitic(
    const sta::Pin* drvr_pin,
    const sta::Net* net,
    sta::SpefWriter* spef_writer,
    sta::ArcDelayCalc* arc_delay_calc)
{
  if (arc_delay_calc == nullptr) {
    arc_delay_calc = arc_delay_calc_;
  }
  if (!network_->isPower(net) && !network_->isGround(net)
      && !db_network_->staToDb(net)->isSpecial()) {
    if (isPadNet(net)) {
      // When an input port drives a pad instance with huge input
      // cap the elmore delay is gigantic. Annotate with zero
      // wire capacitance to prevent wireload model parasitics from being used.
      makePadParasitic(net, spef_writer, arc_delay_calc);
    } else {
      estimateWireParasiticSteiner(drvr_pin, net, spef_writer, arc_delay_calc);
    }
  }
}

void EstimateParasitics::makeWireParasitic(sta::Net* net,
                                           sta::Pin* drvr_pin,
                                           sta::Pin* load_pin,
                                           double wire_length,  // meters
                                           const Scene* corner,
                                           const bool is_clk)
{
  sta::Parasitics* parasitics = corner->parasitics(max_);
  sta::Parasitic* parasitic = parasitics->makeParasiticNetwork(net, false);
  sta::ParasiticNode* n1
      = parasitics->ensureParasiticNode(parasitic, drvr_pin, network_);
  sta::ParasiticNode* n2
      = parasitics->ensureParasiticNode(parasitic, load_pin, network_);
  // Same choice estimateWireParasiticSteiner() makes per net.
  double wire_cap
      = wire_length
        * (is_clk ? wireClkCapacitance(corner) : wireSignalCapacitance(corner));
  double wire_res
      = wire_length
        * (is_clk ? wireClkResistance(corner) : wireSignalResistance(corner));

  // Reduce resistance if the net has NDR with increased width
  odb::dbTechNonDefaultRule* ndr
      = db_network_->staToDb(net)->getNonDefaultRule();
  if (ndr) {
    std::vector<odb::dbTechLayerRule*> layer_rules;
    ndr->getLayerRules(layer_rules);
    float ndr_ratio = (float) layer_rules.at(0)->getWidth()
                      / layer_rules.at(0)->getLayer()->getWidth();
    wire_res /= ndr_ratio;
  }

  parasitics->incrCap(n1, wire_cap / 2.0);
  parasitics->makeResistor(parasitic, 1, wire_res, n1, n2);
  parasitics->incrCap(n2, wire_cap / 2.0);
}

bool EstimateParasitics::isPadNet(const sta::Net* net) const
{
  const sta::Pin *pin1, *pin2;
  net2Pins(net, pin1, pin2);
  return pin1 && pin2
         && ((network_->isTopLevelPort(pin1) && isPadPin(pin2))
             || (network_->isTopLevelPort(pin2) && isPadPin(pin1)));
}

void EstimateParasitics::makePadParasitic(const sta::Net* net,
                                          sta::SpefWriter* spef_writer,
                                          sta::ArcDelayCalc* arc_delay_calc)
{
  const sta::Pin *pin1, *pin2;
  net2Pins(net, pin1, pin2);
  for (sta::Scene* corner : sta_->scenes()) {
    sta::Parasitics* parasitics = corner->parasitics(max_);
    sta::Parasitic* parasitic = parasitics->makeParasiticNetwork(net, false);
    sta::ParasiticNode* n1
        = parasitics->ensureParasiticNode(parasitic, pin1, network_);
    sta::ParasiticNode* n2
        = parasitics->ensureParasiticNode(parasitic, pin2, network_);

    // Use a small resistor to keep the connectivity intact.
    parasitics->makeResistor(parasitic, 1, .001, n1, n2);
    if (spef_writer) {
      spef_writer->writeNet(corner, net, parasitic, parasitics);
    }

    if (arc_delay_calc->reduceSupported()) {
      arc_delay_calc->reduceParasitic(
          parasitic, net, corner, sta::MinMaxAll::all());
      parasitics->deleteParasiticNetwork(net);
    }
  }
}

void EstimateParasitics::estimateWireParasiticSteiner(
    const sta::Pin* drvr_pin,
    const sta::Net* net,
    sta::SpefWriter* spef_writer,
    sta::ArcDelayCalc* arc_delay_calc)
{
  if (isSkipPin(drvr_pin)) {
    return;
  }
  SteinerTree* tree = makeSteinerTree(drvr_pin);
  if (tree) {
    debugPrint(logger_,
               EST,
               "estimate_parasitics",
               1,
               "estimate wire {}",
               sdc_network_->pathName(net));
    for (sta::Scene* corner : sta_->scenes()) {
      std::set<const Pin*> connected_pins;
      Parasitics* parasitics = corner->parasitics(max_);
      Parasitic* parasitic = parasitics->makeParasiticNetwork(net, false);
      bool is_clk = global_router_->isNonLeafClock(db_network_->staToDb(net));
      double wire_cap = 0.0;
      double wire_res = 0.0;
      const int branch_count = tree->branchCount();
      size_t resistor_id = 1;
      for (int i = 0; i < branch_count; i++) {
        odb::Point pt1, pt2;
        SteinerPt steiner_pt1, steiner_pt2;
        int wire_length_dbu;
        tree->branch(i, pt1, steiner_pt1, pt2, steiner_pt2, wire_length_dbu);
        if (wire_length_dbu) {
          double dx = dbuToMeters(abs(pt1.x() - pt2.x()))
                      / dbuToMeters(wire_length_dbu);
          double dy = dbuToMeters(abs(pt1.y() - pt2.y()))
                      / dbuToMeters(wire_length_dbu);

          if (is_clk) {
            wire_cap = dx * wireClkHCapacitance(corner)
                       + dy * wireClkVCapacitance(corner);
            wire_res = dx * wireClkHResistance(corner)
                       + dy * wireClkVResistance(corner);
          } else {
            wire_cap = dx * wireSignalHCapacitance(corner)
                       + dy * wireSignalVCapacitance(corner);
            wire_res = dx * wireSignalHResistance(corner)
                       + dy * wireSignalVResistance(corner);
          }
        } else {
          wire_cap = is_clk ? wireClkCapacitance(corner)
                            : wireSignalCapacitance(corner);
          wire_res = is_clk ? wireClkResistance(corner)
                            : wireSignalResistance(corner);
        }
        sta::ParasiticNode* n1 = parasitics->ensureParasiticNode(
            parasitic, net, steiner_pt1, network_);
        sta::ParasiticNode* n2 = parasitics->ensureParasiticNode(
            parasitic, net, steiner_pt2, network_);
        if (wire_length_dbu == 0) {
          // Use a small resistor to keep the connectivity intact.
          parasitics->makeResistor(parasitic, resistor_id++, 1.0e-3, n1, n2);
        } else {
          double length = dbuToMeters(wire_length_dbu);
          double cap = length * wire_cap;
          double res = length * wire_res;

          // Reduce resistance if the net has NDR with increased width
          odb::dbTechNonDefaultRule* ndr
              = db_network_->staToDb(net)->getNonDefaultRule();
          if (ndr) {
            std::vector<odb::dbTechLayerRule*> layer_rules;
            ndr->getLayerRules(layer_rules);
            float ratio = (float) layer_rules.at(0)->getWidth()
                          / layer_rules.at(0)->getLayer()->getWidth();
            res /= ratio;
          }

          // Make pi model for the wire.
          debugPrint(logger_,
                     EST,
                     "estimate_parasitics",
                     2,
                     " pi {} l={} c2={} rpi={} c1={} {}",
                     parasitics->name(n1),
                     units_->distanceUnit()->asString(length),
                     units_->capacitanceUnit()->asString(cap / 2.0),
                     units_->resistanceUnit()->asString(res),
                     units_->capacitanceUnit()->asString(cap / 2.0),
                     parasitics->name(n2));
          parasitics->incrCap(n1, cap / 2.0);
          parasitics->makeResistor(parasitic, resistor_id++, res, n1, n2);
          parasitics->incrCap(n2, cap / 2.0);
        }
        parasiticNodeConnectPins(parasitics,
                                 parasitic,
                                 n1,
                                 tree,
                                 steiner_pt1,
                                 resistor_id,
                                 corner,
                                 connected_pins,
                                 is_clk);
        parasiticNodeConnectPins(parasitics,
                                 parasitic,
                                 n2,
                                 tree,
                                 steiner_pt2,
                                 resistor_id,
                                 corner,
                                 connected_pins,
                                 is_clk);
      }
      if (spef_writer) {
        spef_writer->writeNet(corner, net, parasitic, parasitics);
      }

      if (arc_delay_calc->reduceSupported()) {
        arc_delay_calc->reduceParasitic(
            parasitic, net, corner, sta::MinMaxAll::all());
        parasitics->deleteParasiticNetwork(net);
      }
    }
    delete tree;
  }
}

odb::dbTechLayer* EstimateParasitics::getPinLayer(const sta::Pin* pin)
{
  odb::dbITerm* iterm;
  odb::dbBTerm* bterm;
  odb::dbModITerm* moditerm;
  db_network_->staToDb(pin, iterm, bterm, moditerm);

  odb::dbTechLayer* pin_layer = nullptr;
  odb::dbShape pin_shape;
  if (iterm) {
    int min_layer_idx = std::numeric_limits<int>::max();
    for (const auto& [layer, rect] : iterm->getGeometries()) {
      if (layer->getType() == odb::dbTechLayerType::ROUTING
          && layer->getRoutingLevel() < min_layer_idx) {
        min_layer_idx = layer->getRoutingLevel();
        pin_layer = layer;
      }
    }
  } else if (bterm && bterm->getFirstPin(pin_shape)) {
    pin_layer = pin_shape.getTechLayer();
  } else {
    logger_->error(EST,
                   164,
                   "sta::Pin {} has no placed iterm or bterm.",
                   network_->pathName(pin));
  }

  return pin_layer;
}

double EstimateParasitics::computeAverageCutResistance(sta::Scene* scene)
{
  if (layer_res_.empty()) {
    return 0.0;
  }

  double total_resistance = 0.0;
  int count = 0;

  odb::dbTech* tech = block_->getTech();
  int min_layer = block_->getMinRoutingLayer();
  int max_layer = block_->getMaxRoutingLayer();

  if (max_layer < 0) {
    // Fall back to roughly the middle of the frontside routing stack.
    // Halving the total routing-layer count picks the wrong stack when
    // backside layers (BPR, BM*, BRDL) push the midpoint below the
    // frontside boundary; counting only frontside levels keeps the
    // heuristic on the side that hosts the signal routes whose cut
    // resistance this function averages.
    const int total_levels = tech->getRoutingLayerCount();
    odb::dbTechLayer* first_front = tech->firstFrontsideRoutingLayer();
    if (first_front != nullptr) {
      const int first_level = first_front->getRoutingLevel();
      const int frontside_count = total_levels - first_level + 1;
      max_layer = first_level - 1 + frontside_count / 2;
    } else {
      max_layer = total_levels / 2;
    }
  }

  const int min_number = tech->findRoutingLayer(min_layer)->getNumber();
  const int max_number = tech->findRoutingLayer(max_layer)->getNumber();

  for (odb::dbTechLayer* layer : tech->getLayers()) {
    const int number = layer->getNumber();
    if (number >= min_number && number <= max_number
        && layer->getType() == odb::dbTechLayerType::CUT) {
      double res, cap;
      layerRC(layer, scene, res, cap);
      total_resistance += res;
      count++;
    }
  }

  return count > 0 ? total_resistance / count : 0.0;
}

void EstimateParasitics::parasiticNodeConnectPins(
    sta::Parasitics* parasitics,
    sta::Parasitic* parasitic,
    sta::ParasiticNode* node,
    SteinerTree* tree,
    SteinerPt pt,
    size_t& resistor_id,
    sta::Scene* corner,
    std::set<const Pin*>& connected_pins,
    const bool is_clk)
{
  const sta::PinSeq* pins = tree->pins(pt);
  if (pins) {
    const auto& layers
        = resolveWireRC(is_clk ? &WireRC::clk_layers : &WireRC::signal_layers);
    odb::dbTechLayer* tree_layer = layers.empty() ? nullptr : layers[0];

    for (const sta::Pin* pin : *pins) {
      sta::ParasiticNode* pin_node
          = parasitics->ensureParasiticNode(parasitic, pin, network_);
      if (!connected_pins.contains(pin)) {
        if (tree_layer != nullptr && !layer_res_.empty()) {
          odb::dbTechLayer* pin_layer = getPinLayer(pin);
          insertViaResistances(pin_layer,
                               tree_layer,
                               parasitics,
                               parasitic,
                               pin_node,
                               node,
                               resistor_id,
                               corner);
        } else {
          double cut_res
              = std::max(computeAverageCutResistance(corner), 1.0e-3);
          parasitics->makeResistor(
              parasitic, resistor_id++, cut_res, node, pin_node);
        }
        connected_pins.insert(pin);
      }
    }
  }
}

void EstimateParasitics::insertViaResistances(odb::dbTechLayer* pin_layer,
                                              odb::dbTechLayer* tree_layer,
                                              sta::Parasitics* parasitics,
                                              sta::Parasitic* parasitic,
                                              sta::ParasiticNode* pin_node,
                                              sta::ParasiticNode* node,
                                              size_t& resistor_id,
                                              sta::Scene* corner)
{
  constexpr double kMinViaResistance = 1.0e-3;
  const int pin_layer_idx = pin_layer->getNumber();
  const int tree_layer_idx = tree_layer->getNumber();
  if (pin_layer_idx == tree_layer_idx) {
    // Add a small resistor between the pin node and tree node to keep
    // connectivity.
    parasitics->makeResistor(
        parasitic, resistor_id++, kMinViaResistance, pin_node, node);
    return;
  }

  const bool pin_is_below = (pin_layer_idx < tree_layer_idx);
  odb::dbTechLayer* lower_layer = pin_is_below ? pin_layer : tree_layer;
  odb::dbTechLayer* upper_layer = pin_is_below ? tree_layer : pin_layer;

  if (std::abs(pin_layer_idx - tree_layer_idx) == 2) {
    // Directly connect pin node and tree node if they are one cut layer apart.
    double res = 0.0;
    double cap = 0.0;
    if (odb::dbTechLayer* cut_layer = lower_layer->getUpperLayer()) {
      layerRC(cut_layer, corner, res, cap);
    }
    const double cut_res = std::max(res, kMinViaResistance);
    parasitics->makeResistor(parasitic, resistor_id++, cut_res, pin_node, node);
    return;
  }

  double total_res = 0.0;
  for (odb::dbTechLayer* layer = lower_layer;
       layer != nullptr && layer != upper_layer;
       layer = layer->getUpperLayer()) {
    if (layer->getType() != odb::dbTechLayerType::CUT) {
      continue;
    }
    double res = 0.0;
    double cap = 0.0;
    layerRC(layer, corner, res, cap);
    total_res += std::max(res, kMinViaResistance);
  }
  if (total_res > 0.0) {
    parasitics->makeResistor(
        parasitic, resistor_id++, total_res, pin_node, node);
  }
}

void EstimateParasitics::net2Pins(const sta::Net* net,
                                  const sta::Pin*& pin1,
                                  const sta::Pin*& pin2) const
{
  pin1 = nullptr;
  pin2 = nullptr;

  NetConnectedPinIterator* pin_iter = network_->connectedPinIterator(net);
  if (pin_iter->hasNext()) {
    pin1 = pin_iter->next();
  }
  if (pin_iter->hasNext()) {
    pin2 = pin_iter->next();
  }
  delete pin_iter;
}

bool EstimateParasitics::isPadPin(const sta::Pin* pin) const
{
  sta::Instance* inst = network_->instance(pin);
  return inst && !network_->isTopInstance(inst) && isPad(inst);
}

bool EstimateParasitics::isPad(const sta::Instance* inst) const
{
  dbInst* db_inst;
  dbModInst* mod_inst;
  db_network_->staToDb(inst, db_inst, mod_inst);
  if (mod_inst) {
    return false;
  }
  const auto type = db_inst->getMaster()->getType().getValue();
  // Use switch so if new types are added we get a compiler warning.
  switch (type) {
    case dbMasterType::CORE:
    case dbMasterType::CORE_ANTENNACELL:
    case dbMasterType::CORE_FEEDTHRU:
    case dbMasterType::CORE_TIEHIGH:
    case dbMasterType::CORE_TIELOW:
    case dbMasterType::CORE_WELLTAP:
    case dbMasterType::ENDCAP:
    case dbMasterType::ENDCAP_PRE:
    case dbMasterType::ENDCAP_POST:
    case dbMasterType::CORE_SPACER:
    case dbMasterType::BLOCK:
    case dbMasterType::BLOCK_BLACKBOX:
    case dbMasterType::BLOCK_SOFT:
    case dbMasterType::ENDCAP_TOPLEFT:
    case dbMasterType::ENDCAP_TOPRIGHT:
    case dbMasterType::ENDCAP_BOTTOMLEFT:
    case dbMasterType::ENDCAP_BOTTOMRIGHT:
    case dbMasterType::ENDCAP_LEF58_BOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_TOPEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTBOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTTOPEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTTOPEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMCORNER:
    case dbMasterType::ENDCAP_LEF58_LEFTBOTTOMCORNER:
    case dbMasterType::ENDCAP_LEF58_RIGHTTOPCORNER:
    case dbMasterType::ENDCAP_LEF58_LEFTTOPCORNER:
    case dbMasterType::COVER:
    case dbMasterType::RING:
      return false;
    case dbMasterType::COVER_BUMP:
    case dbMasterType::PAD:
    case dbMasterType::PAD_AREAIO:
    case dbMasterType::PAD_INPUT:
    case dbMasterType::PAD_OUTPUT:
    case dbMasterType::PAD_INOUT:
    case dbMasterType::PAD_POWER:
    case dbMasterType::PAD_SPACER:
      return true;
  }
  // gcc warniing
  return false;
}

static bool exceedsTermCount(const odb::dbNet* db_net, const uint32_t limit)
{
  uint32_t count = 0;
  for ([[maybe_unused]] odb::dbBTerm* bterm : db_net->getBTerms()) {
    if (++count > limit) {
      return true;
    }
  }
  for ([[maybe_unused]] odb::dbITerm* iterm : db_net->getITerms()) {
    if (++count > limit) {
      return true;
    }
  }
  return false;
}

bool EstimateParasitics::isSkipPin(const sta::Pin* pin,
                                   const bool skip_all_ideal_clocks) const
{
  bool is_clock = false;
  bool ideal_clock = true;
  bool constant_or_disabled = true;
  // With no ideal clock in any mode, no pin is an ideal clock. Asking
  // whether the pin is a clock would then only rebuild the clock network,
  // which repair_clock_nets invalidates with every repeater it inserts.
  const bool has_ideal_clocks = hasIdealClocks();
  for (sta::Mode* mode : sta_->modes()) {
    // In multi-mode designs, a pin may be an ideal clock only in a subset of
    // modes. Ignore modes where the pin is not a clock at all.
    // e.g., scan clock pin may not be defined as clock in function mode.
    if (has_ideal_clocks && sta_->isClock(pin, mode)) {
      is_clock = true;
      ideal_clock &= sta_->isIdealClock(pin, mode);
    }
    // A constant or disabled pin carries no parasitic-dependent timing in this
    // mode.
    constant_or_disabled &= (sta_->isConstant(pin, mode)
                             || mode->sdc()->isDisabledConstraint(pin));
  }
  if (constant_or_disabled) {
    return true;
  }
  if (is_clock && ideal_clock) {
    if (skip_all_ideal_clocks) {
      return true;
    }
    // Skip very large ideal clock nets (e.g., ungated pre-CTS clock trunks) to
    // avoid slow Steiner tree construction and parasitic reduction.
    odb::dbNet* db_net = db_network_->findFlatDbNet(pin);
    if (db_net && exceedsTermCount(db_net, kMaxIdealClockTermCount)) {
      debugPrint(logger_,
                 EST,
                 "estimate_parasitics",
                 1,
                 "skip high-fanout ideal clock {} (> {} terms)",
                 sdc_network_->pathName(db_network_->dbToSta(db_net)),
                 kMaxIdealClockTermCount);
      return true;
    }
  }
  return false;
}

bool EstimateParasitics::hasIdealClocks(const sta::Mode* mode) const
{
  // Mirrors ClkNetwork::findClkPins: ideal clock pins start only from leaf
  // pins of non-propagated clocks that are not propagated themselves. A
  // virtual clock has no leaf pins.
  const sta::Sdc* sdc = mode->sdc();
  for (const sta::Clock* clk : sdc->clocks()) {
    if (clk->isPropagated()) {
      continue;
    }
    for (const sta::Pin* pin : clk->leafPins()) {
      if (!sdc->isPropagatedClock(pin)) {
        return true;
      }
    }
  }
  return false;
}

bool EstimateParasitics::hasIdealClocks() const
{
  for (const sta::Mode* mode : sta_->modes()) {
    if (hasIdealClocks(mode)) {
      return true;
    }
  }
  return false;
}

bool EstimateParasitics::isSkipNet(const sta::Net* net,
                                   const bool skip_all_ideal_clocks) const
{
  odb::dbNet* db_net = db_network_->staToDb(net);
  if (db_net == nullptr) {
    return false;
  }

  PinSet* drivers = network_->drivers(net);
  if (drivers == nullptr || drivers->empty()) {
    return false;
  }

  const Pin* drvr_pin = *drivers->begin();
  return isSkipPin(drvr_pin, skip_all_ideal_clocks);
}

void EstimateParasitics::parasiticsInvalid(const sta::Net* net)
{
  odb::dbNet* db_net = db_network_->findFlatDbNet(net);
  // A supply net carries no estimated parasitics, and every cell's power pin
  // is on it: invalidating its delays from fanin visits them all.
  if (haveEstimatedParasitics() && db_net && !db_net->getSigType().isSupply()) {
    debugPrint(logger_,
               EST,
               "estimate_parasitics",
               2,
               "parasitics invalid {}",
               network_->pathName(net));
    parasitics_invalid_.insert(db_network_->dbToSta(db_net));
  }
}

void EstimateParasitics::parasiticsInvalid(const odb::dbNet* net)
{
  parasiticsInvalid(db_network_->dbToSta(net));
}

bool EstimateParasitics::canDeferGrtUpdates() const
{
  if (parasitics_src_ != ParasiticsSrc::kGlobalRouting
      || sta_->scenes().empty()) {
    return false;
  }
  return std::ranges::all_of(sta_->scenes(), [this](const sta::Scene* scene) {
    return wireSignalCapacitance(scene) > 0.0;
  });
}

bool EstimateParasitics::hasDeferredGrtUpdate(const sta::Net* net) const
{
  return defer_grt_updates_
         && (parasitics_invalid_.contains(net)
             || deferred_grt_nets_.contains(net)
             || deferred_ideal_clock_nets_.contains(net));
}

void EstimateParasitics::setDeferGrtUpdates(bool defer)
{
  if (defer == defer_grt_updates_) {
    return;
  }
  if (defer) {
    if (!canDeferGrtUpdates()) {
      return;
    }
    sortClkAndSignalLayers();
  } else {
    parasitics_invalid_.insert(deferred_grt_nets_.begin(),
                               deferred_grt_nets_.end());
    deferred_grt_nets_.clear();
  }
  defer_grt_updates_ = defer;
}

void EstimateParasitics::setParasiticsSrc(ParasiticsSrc src)
{
  if (incremental_parasitics_enabled_) {
    logger_->error(EST,
                   108,
                   "cannot change parasitics source while incremental "
                   "parasitics enabled");
  }
  checkParasiticsSrc(src);

  parasitics_src_ = src;
}

void EstimateParasitics::eraseParasitics(const sta::Net* net)
{
  // Deleting a dbNet only disconnects its parasitic network's pin nodes, and
  // sta::Net* is the dbNet pointer, so once odb recycles the slot the next net
  // inherits a driver-less network. Delete it, not just the invalid marker.
  //
  // deleteParasiticNetwork() and not deleteParasitics(): the latter resolves
  // drivers(net), which by now has no driver and would cache an empty entry
  // keyed on a dbNet about to be freed.
  for (Scene* scene : scenes_) {
    for (const sta::MinMax* mm : sta::MinMax::range()) {
      Parasitics* parasitics = scene->parasitics(mm);
      if (parasitics) {
        parasitics->deleteParasiticNetwork(net);
      }
    }
  }
  parasitics_invalid_.erase(net);
  observer_estimated_nets_.erase(net);
  deferred_ideal_clock_nets_.erase(net);
  deferred_grt_nets_.erase(net);
}

static void connectedPins(const sta::Net* net,
                          sta::Network* network,
                          sta::dbNetwork* db_network,
                          // Return value.
                          std::vector<PinLoc>& pins);

static void connectedPins(const sta::Net* net,
                          sta::Network* network,
                          sta::dbNetwork* db_network,
                          // Return value.
                          std::vector<PinLoc>& pins)
{
  NetConnectedPinIterator* pin_iter = network->connectedPinIterator(net);
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    odb::dbITerm* iterm;
    odb::dbBTerm* bterm;
    odb::dbModITerm* moditerm;
    db_network->staToDb(pin, iterm, bterm, moditerm);
    //
    // only accumuate the flat pins (in hierarchical mode we may
    // hit moditerms/modbterms).
    //
    if (iterm || bterm) {
      odb::Point loc = db_network->location(pin);
      pins.push_back({pin, loc});
    }
  }
  delete pin_iter;
}

SteinerTree* EstimateParasitics::makeSteinerTree(
    odb::Point drvr_location,
    const std::vector<odb::Point>& sink_locations)
{
  SteinerTree* tree = new SteinerTree(drvr_location, logger_);
  std::vector<PinLoc>& pinlocs = tree->pinlocs();
  for (auto loc : sink_locations) {
    pinlocs.push_back(PinLoc{nullptr, loc});
  }
  // Sort pins by location
  sort(pinlocs.begin(),
       pinlocs.end(),
       [=](const PinLoc& pin1, const PinLoc& pin2) {
         return pin1.loc.getX() < pin2.loc.getX()
                || (pin1.loc.getX() == pin2.loc.getX()
                    && pin1.loc.getY() < pin2.loc.getY());
       });
  int pin_count = pinlocs.size();
  if (pin_count >= 1) {
    // Two separate vectors of coordinates needed by flute.
    std::vector<int> x, y;
    int drvr_idx = pinlocs.size();
    pinlocs.push_back(PinLoc{nullptr, drvr_location});
    for (int i = 0; i < pin_count + 1; i++) {
      const PinLoc& pinloc = pinlocs[i];
      x.push_back(pinloc.loc.x());
      y.push_back(pinloc.loc.y());
    }
    stt::Tree ftree = stt_builder_->makeSteinerTree(x, y, drvr_idx);
    tree->setTree(ftree);
    tree->populateSides();
    return tree;
  }
  delete tree;
  return nullptr;
}

// Returns nullptr if net has less than 2 pins or any pin is not placed.
SteinerTree* EstimateParasitics::makeSteinerTree(const sta::Pin* drvr_pin)
{
  sta::Network* sdc_network = network_->sdcNetwork();

  /*
    Handle hierarchy. Make sure all traversal on dbNets.
   */
  odb::dbNet* db_net = db_network_->findFlatDbNet(drvr_pin);
  sta::Net* net = db_network_->dbToSta(db_net);

  debugPrint(
      logger_, EST, "steiner", 1, "sta::Net {}", sdc_network->pathName(net));
  SteinerTree* tree = new SteinerTree(drvr_pin, db_network_, logger_);
  std::vector<PinLoc>& pinlocs = tree->pinlocs();
  // Find all the connected pins
  connectedPins(net, network_, db_network_, pinlocs);
  // Sort pins by location because connectedPins order is not deterministic.
  sort(pinlocs.begin(),
       pinlocs.end(),
       [=](const PinLoc& pin1, const PinLoc& pin2) {
         return pin1.loc.getX() < pin2.loc.getX()
                || (pin1.loc.getX() == pin2.loc.getX()
                    && pin1.loc.getY() < pin2.loc.getY());
       });
  int pin_count = pinlocs.size();
  bool is_placed = true;
  if (pin_count >= 2) {
    std::vector<int> x;  // Two separate vectors of coordinates needed by flute.
    std::vector<int> y;
    int drvr_idx = 0;  // The "driver_pin" or the root of the Steiner tree.
    for (int i = 0; i < pin_count; i++) {
      const PinLoc& pinloc = pinlocs[i];
      if (pinloc.pin == drvr_pin) {
        drvr_idx = i;  // drvr_index is needed by flute.
      }
      x.push_back(pinloc.loc.x());
      y.push_back(pinloc.loc.y());
      debugPrint(logger_,
                 EST,
                 "steiner",
                 3,
                 " {} ({} {})",
                 sdc_network->pathName(pinloc.pin),
                 pinloc.loc.x(),
                 pinloc.loc.y());
      // Track that all our pins are placed.
      is_placed &= db_network_->isPlaced(pinloc.pin);

      // Flute may reorder the input points, so it takes some unravelling
      // to find the mapping back to the original pins. The complication is
      // that multiple pins can occupy the same location.
      tree->locAddPin(pinloc.loc, pinloc.pin);
    }
    if (is_placed) {
      stt::Tree ftree = stt_builder_->makeSteinerTree(db_net, x, y, drvr_idx);

      tree->setTree(ftree);
      tree->createSteinerPtToPinMap();
      return tree;
    }
  }
  delete tree;
  return nullptr;
}

void EstimateParasitics::prepareForThreads()
{
  stt_builder_->prepareForThreads();
}

double EstimateParasitics::dbuToMeters(int dist) const
{
  return dist / (dbu_ * 1e+6);
}

void EstimateParasitics::highlightSteiner(const sta::Pin* drvr)
{
  if (steiner_renderer_) {
    est::SteinerTree* tree = nullptr;
    if (drvr) {
      tree = makeSteinerTree(drvr);
    }
    steiner_renderer_->highlight(tree);
  }
}

////////////////////////////////////////////////////////////////

IncrementalParasiticsGuard::IncrementalParasiticsGuard(
    est::EstimateParasitics* estimate_parasitics)
    : IncrementalParasiticsGuard(estimate_parasitics, GrtUpdateMode::kImmediate)
{
}

IncrementalParasiticsGuard::IncrementalParasiticsGuard(
    est::EstimateParasitics* estimate_parasitics,
    GrtUpdateMode grt_update_mode)
    : estimate_parasitics_(estimate_parasitics), need_unregister_(false)
{
  // check to allow reentrancy
  if (!estimate_parasitics_->isIncrementalParasiticsEnabled()) {
    if (!estimate_parasitics_->getBlock()) {
      estimate_parasitics_->initBlock();
    }

    if (estimate_parasitics_->hasParasiticsInvalid()) {
      estimate_parasitics_->getLogger()->error(
          EST, 104, "inconsistent parasitics state");
    }

    switch (estimate_parasitics_->getParasiticsSrc()) {
      case ParasiticsSrc::kPlacement:
        break;
      case ParasiticsSrc::kGlobalRouting:
      case ParasiticsSrc::kDetailedRouting:
        // TODO: add IncrementalDRoute
        estimate_parasitics_->setIncrementalGRT(
            new grt::IncrementalGRoute(estimate_parasitics_->getGlobalRouter(),
                                       estimate_parasitics_->getBlock()));
        // Don't print verbose messages for incremental routing
        estimate_parasitics_->getGlobalRouter()->setVerbose(false);
        break;
      case ParasiticsSrc::kNone:
        break;
    }

    estimate_parasitics_->setIncrementalParasiticsEnabled(true);
    estimate_parasitics_->setDeferIdealClockParasitics(true);
    estimate_parasitics_->setDbCbkOwner(estimate_parasitics_->getBlock());
    if (grt_update_mode == GrtUpdateMode::kDeferred) {
      estimate_parasitics_->setDeferGrtUpdates(true);
    }
    need_unregister_ = true;
  }
}

void EstimateParasitics::finishIncrementalRoutes()
{
  if (incr_groute_ == nullptr) {
    if (auto* pa = service_registry_->find<drt::PinAccessService>()) {
      pa->updateDirtyPinAccess();
    }
    return;
  }
  for (odb::dbNet* db_net : incr_groute_->updateRoutes(
           /*save_guides=*/true, /*update_pin_access=*/true)) {
    parasiticsInvalid(db_net);
  }
}

void IncrementalParasiticsGuard::update()
{
  estimate_parasitics_->updateParasitics();
}

IncrementalParasiticsGuard::~IncrementalParasiticsGuard()
{
  if (need_unregister_) {
    estimate_parasitics_->setDeferGrtUpdates(false);
    estimate_parasitics_->setDeferIdealClockParasitics(false);
    try {
      estimate_parasitics_->removeDbCbkOwner();
      estimate_parasitics_->finishIncrementalRoutes();
      estimate_parasitics_->updateParasitics();
    } catch (const std::exception& e) {
      // Exceptions must not escape destructors (implicitly noexcept).
      // Log and continue with cleanup.
      estimate_parasitics_->getLogger()->warn(
          EST, 165, "Exception during parasitic update: {}.", e.what());
    } catch (...) {
      estimate_parasitics_->getLogger()->warn(
          EST, 166, "Unknown exception during parasitic update.");
    }

    delete estimate_parasitics_->getIncrementalGRT();
    estimate_parasitics_->setIncrementalGRT(nullptr);

    estimate_parasitics_->setIncrementalParasiticsEnabled(false);
  }
}

}  // namespace est

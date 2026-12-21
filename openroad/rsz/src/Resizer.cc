// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "rsz/Resizer.hh"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BufferedNet.hh"
#include "ConcreteSwapArithModules.hh"
#include "PreChecks.hh"
#include "Rebuffer.hh"
#include "ResizerObserver.hh"
#include "SkewBudget.hh"
#include "boost/functional/hash.hpp"
#include "boost/multi_array.hpp"
#include "db_sta/dbSta.hh"
#include "engine/Optimizer.hh"
#include "engine/OptimizerTypes.hh"
#include "engine/PathGroupFilter.hh"
#include "engine/TargetCollector.hh"
#include "engine/profile/DelayModelReporter.hh"
#include "engine/profile/RepairSetupProfiler.hh"
#include "est/EstimateParasitics.h"
#include "grt/GRoute.h"
#include "grt/GlobalRouter.h"
#include "model/TimingContract.hh"
#include "model/VtBudget.hh"
#include "move/SwapPinsEquivalence.hh"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "policy/legacy/RecoverPower.hh"
#include "policy/legacy/RepairDesign.hh"
#include "policy/legacy/RepairHold.hh"
#include "rsz/PlacementDensityGrid.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Clock.hh"
#include "sta/ConcreteLibrary.hh"
#include "sta/ContainerHelpers.hh"
#include "sta/Delay.hh"
#include "sta/EquivCells.hh"
#include "sta/ExceptionPath.hh"
#include "sta/FuncExpr.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Hash.hh"
#include "sta/InputDrive.hh"
#include "sta/LeakagePower.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/NetworkCmp.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PortDirection.hh"
#include "sta/PowerClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Search.hh"
#include "sta/SearchClass.hh"
#include "sta/SearchPred.hh"
#include "sta/StringUtil.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "stt/SteinerTreeBuilder.h"
#include "utl/Logger.h"
#include "utl/algorithms.h"
#include "utl/histogram.h"
#include "utl/scope.h"
#include "utl/timer.h"

// http://vlsicad.eecs.umich.edu/BK/Slots/cache/dropzone.tamu.edu/~zhuoli/GSRC/fast_buffer_insertion.html

namespace rsz {

namespace {

using LibertyPortVec = std::vector<sta::LibertyPort*>;

bool bufferRemovalCreatesFeedthrough(odb::dbModNet* input_modnet,
                                     odb::dbModNet* output_modnet)
{
  if (input_modnet == nullptr || output_modnet == nullptr
      || input_modnet->getParent() != output_modnet->getParent()) {
    return false;
  }

  return input_modnet->isConnectedToInputPort()
         && output_modnet->isConnectedToOutputPort();
}

// The eligibility check and removal must choose the same surviving flat net.
// Preserve the input ModNet if removing the buffer creates a feedthrough.
bool bufferRemovalKeepsOutputNet(const sta::dbNetwork* network,
                                 const sta::Pin* input_pin,
                                 const sta::Pin* output_pin)
{
  if (bufferRemovalCreatesFeedthrough(network->hierNet(input_pin),
                                      network->hierNet(output_pin))) {
    return false;
  }
  return !network->hasPort(network->dbToSta(network->flatNet(input_pin)))
         && network->hasPort(network->dbToSta(network->flatNet(output_pin)));
}

float inputPinCapacitance(sta::Network* network,
                          sta::Pin* pin,
                          const sta::LibertyCell* cell,
                          const sta::MinMax* min_max)
{
  sta::LibertyPort* port = network->libertyPort(pin);
  if (port == nullptr) {
    return 0.0f;
  }

  sta::LibertyPort* cell_port = cell->findLibertyPort(port->name());
  if (cell_port == nullptr) {
    return 0.0f;
  }

  float cap = 0.0f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    cap = std::max(cap, cell_port->capacitance(rf, min_max));
  }
  return cap;
}

// The incremental RC update of the invalid nets, then the required times.
// The repair setup profiler times the two steps.
void updateIncrementalTiming(est::EstimateParasitics* parasitics,
                             sta::dbSta* sta)
{
  {
    const ProfileScope scope("incremental_rc");
    parasitics->updateParasitics();
  }

  const ProfileScope scope("incremental_sta");
  sta->findRequireds();
}

}  // namespace

using std::abs;
using std::map;
using std::max;
using std::min;
using std::pair;
using std::string;
using std::vector;

using utl::RSZ;

using odb::dbBoolProperty;
using odb::dbBox;
using odb::dbDoubleProperty;
using odb::dbInst;
using odb::dbIntProperty;
using odb::dbMaster;
using odb::dbPlacementStatus;
using odb::dbSet;
using odb::dbStringProperty;

Resizer::Resizer(utl::Logger* logger,
                 odb::dbDatabase* db,
                 dbSta* sta,
                 stt::SteinerTreeBuilder* stt_builder,
                 grt::GlobalRouter* global_router,
                 dpl::Opendp* opendp,
                 est::EstimateParasitics* estimate_parasitics)
    : swap_arith_modules_(std::make_unique<ConcreteSwapArithModules>(this)),
      tgt_slews_{0.0, 0.0}
{
  opendp_ = opendp;
  logger_ = logger;
  db_ = db;
  block_ = nullptr;
  dbStaState::init(sta);
  stt_builder_ = stt_builder;
  global_router_ = global_router;
  estimate_parasitics_ = estimate_parasitics;
  db_network_ = sta->getDbNetwork();
  resized_multi_output_insts_ = sta::InstanceSet(db_network_);
  db_cbk_ = std::make_unique<OdbCallBack>(this, db_network_);

  db_network_->addObserver(this);

  recover_power_ = std::make_unique<RecoverPower>(this);
  repair_design_ = std::make_unique<RepairDesign>(this);
  repair_hold_ = std::make_unique<RepairHold>(this);
  rebuffer_ = std::make_unique<Rebuffer>(this);
}

Resizer::~Resizer() = default;

////////////////////////////////////////////////////////////////

double Resizer::coreArea() const
{
  return dbuToMeters(core_.dx()) * dbuToMeters(core_.dy());
}

double Resizer::utilization()
{
  initDesignArea();
  double core_area = coreArea();
  if (core_area > 0.0) {
    return design_area_ / core_area;
  }
  return 1.0;
}

double Resizer::maxArea() const
{
  return max_area_;
}

const PlacementDensityGrid* Resizer::placementDensityGrid()
{
  // The block the db holds now, which block_ only follows at initBlock().
  odb::dbChip* chip = db_->getChip();
  odb::dbBlock* block = chip != nullptr ? chip->getBlock() : nullptr;
  // The gcells, the grid's bins, are sized from the routing layers' tracks,
  // so there are none until make_tracks and set_routing_layers have run.
  // Tracks missing from only some of the layers still error in
  // getGCellTileSize().
  if (block == nullptr || block->getMaxRoutingLayer() <= 0
      || block->getTrackGrids().empty()) {
    return nullptr;
  }
  // A grid whose block was destroyed has lost its owner.
  if (density_grid_ == nullptr || !density_grid_->hasOwner()
      || density_grid_->getBlock() != block) {
    density_grid_ = std::make_unique<PlacementDensityGrid>(block, logger_);
  }
  density_grid_->ensureBuilt();
  return density_grid_.get();
}

std::optional<PlacementDensity> Resizer::placementDensity(
    const odb::Rect& region)
{
  const PlacementDensityGrid* grid = placementDensityGrid();
  if (grid == nullptr) {
    return std::nullopt;
  }
  return grid->getDensity(region);
}

std::optional<PlacementDensity> Resizer::placementDensity(
    const odb::Point& point)
{
  const PlacementDensityGrid* grid = placementDensityGrid();
  if (grid == nullptr) {
    return std::nullopt;
  }
  return grid->getDensity(point);
}

void Resizer::releasePlacementDensityGrid()
{
  // Destroying the grid takes it off the block's callbacks.
  density_grid_.reset();
}

void Resizer::reportPlacementDensity(const odb::Rect& region)
{
  initBlock();
  const double x1 = block_->dbuToMicrons(region.xMin());
  const double y1 = block_->dbuToMicrons(region.yMin());
  const double x2 = block_->dbuToMicrons(region.xMax());
  const double y2 = block_->dbuToMicrons(region.yMax());
  if (region.dx() == 0 || region.dy() == 0) {
    logger_->error(RSZ,
                   3216,
                   "Region ({:.3f}, {:.3f}) ({:.3f}, {:.3f}) is empty.",
                   x1,
                   y1,
                   x2,
                   y2);
  }
  // The gcells, the grid's bins, are sized from the routing layers.
  if (block_->getMaxRoutingLayer() <= 0) {
    logger_->error(RSZ,
                   3217,
                   "Placement density is counted per GCell, which needs the "
                   "routing layers. Set them with set_routing_layers.");
  }
  // Built for this report alone, so that it counts the db as it stands, and
  // leaves no grid behind for later steps to keep current.
  PlacementDensityGrid grid(block_, logger_);
  grid.ensureBuilt();
  const PlacementDensity density = grid.getDensity(region);
  if (density.region_area == 0) {
    logger_->report(
        "Region ({:.3f}, {:.3f}) ({:.3f}, {:.3f}) is outside the core.",
        x1,
        y1,
        x2,
        y2);
    return;
  }

  // The areas are fractional where the region covers part of a bin.
  const double dbu_per_micron = block_->getDbUnitsPerMicron();
  const auto to_um2 = [dbu_per_micron](const double dbu_area) {
    return dbu_area / (dbu_per_micron * dbu_per_micron);
  };
  logger_->report("Region ({:.3f}, {:.3f}) ({:.3f}, {:.3f})", x1, y1, x2, y2);
  logger_->report("  GCell size:           {:.3f} x {:.3f} um",
                  block_->dbuToMicrons(grid.getBinWidth()),
                  block_->dbuToMicrons(grid.getBinHeight()));
  logger_->report("  Area inside the core: {:12.3f} um^2",
                  to_um2(static_cast<double>(density.region_area)));
  logger_->report("  Instance area:        {:12.3f} um^2",
                  to_um2(density.instance_area));
  logger_->report("  Blocked area:         {:12.3f} um^2",
                  to_um2(density.blocked_area));
  logger_->report("  Free area:            {:12.3f} um^2",
                  to_um2(density.getFreeArea()));
  logger_->report("  Placement density:    {:12.3f}", density.getDensity());
}

////////////////////////////////////////////////////////////////

sta::VertexSeq Resizer::orderedLoadPinVertices()
{
  sta::VertexSeq loads;
  sta::VertexIterator vertex_iter(graph_);
  while (vertex_iter.hasNext()) {
    sta::Vertex* vertex = vertex_iter.next();
    const sta::PortDirection* dir = network_->direction(vertex->pin());
    const bool top_level = network_->isTopLevelPort(vertex->pin());
    if (!top_level && dir->isAnyInput()) {
      loads.emplace_back(vertex);
    }
  }
  const size_t count = loads.size();
  if (count <= 1) {
    return loads;
  }

  sta::Level min_level = loads[0]->level();
  sta::Level max_level = min_level;
  for (const sta::Vertex* vertex : loads) {
    min_level = std::min(min_level, vertex->level());
    max_level = std::max(max_level, vertex->level());
  }
  const size_t num_buckets = static_cast<size_t>(max_level - min_level) + 1;
  std::vector<size_t> offsets(num_buckets + 1, 0);
  for (const sta::Vertex* vertex : loads) {
    ++offsets[static_cast<size_t>(vertex->level() - min_level) + 1];
  }
  for (size_t b = 1; b <= num_buckets; ++b) {
    offsets[b] += offsets[b - 1];
  }

  sta::VertexSeq ordered(count);
  for (sta::Vertex* vertex : loads) {
    ordered[offsets[static_cast<size_t>(vertex->level() - min_level)]++]
        = vertex;
  }
  return ordered;
}

////////////////////////////////////////////////////////////////
constexpr static double double_equal_tolerance
    = std::numeric_limits<double>::epsilon() * 10;
static bool rszFuzzyEqual(double v1, double v2)
{
  if (v1 == v2) {
    return true;
  }
  if (v1 == 0.0 || v2 == 0.0) {
    return std::abs(v1 - v2) < double_equal_tolerance;
  }
  return std::abs(v1 - v2) < 1E-9 * std::max(std::abs(v1), std::abs(v2));
}

// block_ indicates core_, design_area_, db_network_ etc valid.
void Resizer::initBlock()
{
  if (db_->getChip() == nullptr) {
    logger_->error(RSZ, 162, "Database does not have a loaded design");
  }
  block_ = db_->getChip()->getBlock();
  if (block_ == nullptr) {
    logger_->error(RSZ, 163, "Database has no block");
  }
  core_ = block_->getCoreArea();
  core_exists_ = core_.xMin() != 0 || core_.xMax() != 0 || core_.yMin() != 0
                 || core_.yMax() != 0;
  core_rects_.clear();
  if (core_exists_) {
    const odb::Polygon core_polygon = block_->getCoreAreaPolygon();
    if (!core_polygon.isRect()) {
      core_rects_ = odb::geom::extractRectangles(
          odb::geom::toPolygonSet90(core_polygon));
    }
  }
  dbu_ = db_->getTech()->getDbUnitsPerMicron();

  // Apply sizing restrictions
  dbDoubleProperty* area_prop
      = dbDoubleProperty::find(block_, "limit_sizing_area");
  if (area_prop) {
    if (sizing_area_limit_
        && !rszFuzzyEqual(*sizing_area_limit_, area_prop->getValue())) {
      swappable_cells_cache_.clear();
    }
    sizing_area_limit_ = area_prop->getValue();
    default_sizing_area_limit_set_ = false;
  } else {
    if (default_sizing_area_limit_set_ && sizing_area_limit_) {
      dbDoubleProperty::create(
          block_, "limit_sizing_area", *sizing_area_limit_);
    } else {
      if (sizing_area_limit_) {
        swappable_cells_cache_.clear();
      }
      sizing_area_limit_.reset();
    }
  }
  dbDoubleProperty* leakage_prop
      = dbDoubleProperty::find(block_, "limit_sizing_leakage");
  if (leakage_prop) {
    if (sizing_leakage_limit_
        && !rszFuzzyEqual(*sizing_leakage_limit_, leakage_prop->getValue())) {
      swappable_cells_cache_.clear();
    }
    sizing_leakage_limit_ = leakage_prop->getValue();
    default_sizing_leakage_limit_set_ = false;
  } else {
    if (default_sizing_leakage_limit_set_ && sizing_leakage_limit_) {
      dbDoubleProperty::create(
          block_, "limit_sizing_leakage", *sizing_leakage_limit_);
    } else {
      if (sizing_leakage_limit_) {
        swappable_cells_cache_.clear();
      }
      sizing_leakage_limit_.reset();
    }
  }
  dbBoolProperty* site_prop = dbBoolProperty::find(block_, "keep_sizing_site");
  if (site_prop) {
    if (sizing_keep_site_ != site_prop->getValue()) {
      swappable_cells_cache_.clear();
    }
    sizing_keep_site_ = site_prop->getValue();
  } else {
    if (sizing_keep_site_) {
      swappable_cells_cache_.clear();
    }
    sizing_keep_site_ = false;
  }
  dbBoolProperty* vt_prop = dbBoolProperty::find(block_, "keep_sizing_vt");
  if (vt_prop) {
    if (sizing_keep_vt_ != vt_prop->getValue()) {
      swappable_cells_cache_.clear();
    }
    sizing_keep_vt_ = vt_prop->getValue();
  } else {
    if (sizing_keep_vt_) {
      swappable_cells_cache_.clear();
    }
    sizing_keep_vt_ = false;
  }

  dbDoubleProperty* cap_ratio_prop
      = dbDoubleProperty::find(block_, "early_sizing_cap_ratio");
  if (cap_ratio_prop) {
    sizing_cap_ratio_ = cap_ratio_prop->getValue();
  } else {
    sizing_cap_ratio_ = default_sizing_cap_ratio_;
  }

  dbDoubleProperty* buffer_cap_ratio_prop
      = dbDoubleProperty::find(block_, "early_buffer_sizing_cap_ratio");
  if (buffer_cap_ratio_prop) {
    buffer_sizing_cap_ratio_ = buffer_cap_ratio_prop->getValue();
  } else {
    buffer_sizing_cap_ratio_ = default_buffer_sizing_cap_ratio_;
  }

  dbBoolProperty* disable_pruning_prop
      = dbBoolProperty::find(block_, "disable_buffer_pruning");
  if (disable_pruning_prop) {
    if (disable_buffer_pruning_ != disable_pruning_prop->getValue()) {
      swappable_cells_cache_.clear();
      buffer_cells_.clear();
    }
    disable_buffer_pruning_ = disable_pruning_prop->getValue();
  } else {
    if (disable_buffer_pruning_) {
      swappable_cells_cache_.clear();
      buffer_cells_.clear();
    }
    disable_buffer_pruning_ = false;
  }

  // Global sizing knobs from `set_global_sizing_config`. Reset to struct
  // defaults and apply each dbProperty as an override; an absent property
  // leaves the default in place. GlobalSizingPolicy reads these via
  // globalSizingConfig().
  global_sizing_config_ = GlobalSizingConfig{};
  if (dbStringProperty* p = dbStringProperty::find(block_, "gs_presize_mode")) {
    const std::string v = p->getValue();
    if (v == "disabled") {
      global_sizing_config_.presize_mode
          = GlobalSizingConfig::PresizeMode::kDisabled;
    } else if (v == "min_size_max_vt") {
      global_sizing_config_.presize_mode
          = GlobalSizingConfig::PresizeMode::kMinSizeMaxVt;
    } else if (v == "max_size_min_vt") {
      global_sizing_config_.presize_mode
          = GlobalSizingConfig::PresizeMode::kMaxSizeMinVt;
    } else {
      logger_->warn(RSZ,
                    413,
                    "Ignoring invalid gs_presize_mode value '{}'; expected "
                    "disabled, min_size_max_vt, or max_size_min_vt.",
                    v);
    }
  }
  if (dbBoolProperty* p
      = dbBoolProperty::find(block_, "gs_include_clock_network")) {
    global_sizing_config_.include_clock_network = p->getValue();
  }
  if (dbDoubleProperty* p
      = dbDoubleProperty::find(block_, "gs_setup_slack_margin")) {
    global_sizing_config_.setup_slack_margin
        = static_cast<float>(p->getValue());
  }
  if (dbIntProperty* p = dbIntProperty::find(block_, "gs_max_iterations")) {
    global_sizing_config_.max_iterations = p->getValue();
  }
  if (dbDoubleProperty* p = dbDoubleProperty::find(block_, "gs_beta")) {
    global_sizing_config_.beta = static_cast<float>(p->getValue());
  }
  if (dbDoubleProperty* p = dbDoubleProperty::find(block_, "gs_mu_exponent")) {
    global_sizing_config_.mu_exponent = static_cast<float>(p->getValue());
  }
  if (dbDoubleProperty* p = dbDoubleProperty::find(block_, "gs_lambda_floor")) {
    global_sizing_config_.lambda_floor = static_cast<float>(p->getValue());
  }
  if (dbDoubleProperty* p = dbDoubleProperty::find(block_, "gs_timing_bias")) {
    global_sizing_config_.timing_bias = static_cast<float>(p->getValue());
  }
  if (dbDoubleProperty* p
      = dbDoubleProperty::find(block_, "gs_budget_safety_factor")) {
    global_sizing_config_.budget_safety_factor
        = static_cast<float>(p->getValue());
  }
}

void Resizer::init()
{
  initDesignArea();
  sta_->ensureLevelized();
  graph_ = sta_->graph();
  swappable_cells_cache_.clear();
}

// remove all buffers if no buffers are specified
void Resizer::removeBuffers(const sta::InstanceSeq& insts)
{
  // Unlike Resizer::bufferInputs(), init() call is not needed here.
  // init() call performs STA levelization, but removeBuffers() does not need
  // timing information. So initBlock(), a light version of init(), is
  // sufficient.
  initBlock();
  est::IncrementalParasiticsGuard guard(estimate_parasitics_);
  int removed_buffer_count = 0;

  if (insts.empty()) {
    // remove all the buffers
    for (dbInst* db_inst : block_->getInsts()) {
      sta::Instance* buffer = db_network_->dbToSta(db_inst);
      if (removeBufferIfPossible(buffer,
                                 /* honor dont touch */ true)) {
        removed_buffer_count++;
      }
    }
  } else {
    // Ignore repeated instance names; the same instance would otherwise be
    // checked after it was already removed.
    std::set<const sta::Instance*> seen;
    for (const sta::Instance* buffer : insts) {
      if (!seen.insert(buffer).second) {
        continue;
      }
      if (removeBufferIfPossible(const_cast<sta::Instance*>(buffer),
                                 /* don't honor dont touch */ false)) {
        removed_buffer_count++;
      } else {
        logger_->warn(
            RSZ,
            97,
            "Instance {} cannot be removed because it is not a buffer, "
            "functions as a feedthrough port buffer, or is constrained",
            db_network_->name(buffer));
      }
    }
  }
  estimate_parasitics_->updateParasitics();
  invalidateVertexOrdering();
  logger_->info(RSZ, 26, "Removed {} buffers.", removed_buffer_count);
}

void Resizer::unbufferNet(sta::Net* net)
{
  sta::InstanceSeq insts;
  std::vector<sta::Net*> queue = {net};

  while (!queue.empty()) {
    sta::Net* net_ = queue.back();
    sta::NetConnectedPinIterator* pin_iter
        = network_->connectedPinIterator(net_);
    queue.pop_back();

    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      const sta::LibertyPort* port = network_->libertyPort(pin);
      if (port && port->libertyCell()->isBuffer()) {
        sta::LibertyPort *in, *out;
        port->libertyCell()->bufferPorts(in, out);

        if (port == in) {
          const sta::Instance* inst = network_->instance(pin);
          insts.emplace_back(inst);
          const sta::Pin* out_pin = network_->findPin(inst, out);
          if (out_pin) {
            queue.push_back(network_->net(out_pin));
          }
        }
      }
    }

    delete pin_iter;
  }

  removeBuffers(insts);
}

void Resizer::balanceBin(const vector<odb::dbInst*>& bin,
                         const odb::PtrSet<odb::dbSite>& base_sites)
{
  // Maps sites to the total width of all instances using that site
  odb::PtrMap<odb::dbSite, uint64_t> sites;
  uint64_t total_width = 0;
  for (auto inst : bin) {
    auto master = inst->getMaster();
    sites[master->getSite()] += master->getWidth();
    total_width += master->getWidth();
  }

  // Add empty base_sites
  for (odb::dbSite* site : base_sites) {
    if (!sites.contains(site)) {
      sites[site] = 0;
    }
  }

  const double imbalance_factor = 0.8;
  const double target_lower_width
      = imbalance_factor * total_width / sites.size();
  for (auto [site, width] : sites) {
    for (auto inst : bin) {
      if (width >= target_lower_width) {
        break;
      }
      if (inst->getMaster()->getSite() == site) {
        continue;
      }
      if (inst->getPlacementStatus().isFixed() || inst->isDoNotTouch()) {
        continue;
      }
      sta::Instance* sta_inst = db_network_->dbToSta(inst);
      sta::LibertyCell* cell = network_->libertyCell(sta_inst);
      dbMaster* master = db_network_->staToDb(cell);
      if (master == nullptr) {
        continue;
      }
      sta::LibertyCellSeq swappable_cells = getSwappableCells(cell);
      for (sta::LibertyCell* target_cell : swappable_cells) {
        dbMaster* target_master = db_network_->staToDb(target_cell);
        if (target_master == nullptr) {
          continue;
        }
        // Pick a cell that has the matching site, the same VT type
        // and equal or less drive resistance.  swappable_cells are
        // sorted in decreasing order of drive resistance.
        if (target_master->getSite() == site
            && cellVTType(target_master).vt_index == cellVTType(master).vt_index
            && sta::fuzzyLessEqual(cellDriveResistance(target_cell),
                                   cellDriveResistance(cell))) {
          inst->swapMaster(target_master);
          width += target_master->getWidth();
          break;
        }
      }
    }
  }
}

void Resizer::balanceRowUsage()
{
  initBlock();
  makeEquivCells();

  // Disable incremental timing.
  graph_delay_calc_->delaysInvalid();
  search_->arrivalsInvalid();

  const int num_bins = 10;
  using Insts = vector<odb::dbInst*>;
  using InstGrid = boost::multi_array<Insts, 2>;
  InstGrid grid(boost::extents[num_bins][num_bins]);

  const int core_width = core_.dx();
  const int core_height = core_.dy();
  const int x_step = core_width / num_bins + 1;
  const int y_step = core_height / num_bins + 1;

  odb::PtrSet<odb::dbSite> base_sites;
  for (odb::dbRow* row : block_->getRows()) {
    odb::dbSite* site = row->getSite();
    if (site->hasRowPattern()) {
      continue;
    }
    base_sites.insert(site);
  }

  for (auto inst : block_->getInsts()) {
    auto master = inst->getMaster();
    auto site = master->getSite();
    // Ignore multi-height cells for now
    if (site && site->hasRowPattern()) {
      continue;
    }

    const odb::Point origin = inst->getOrigin();
    const int x_bin  // Clamp macros or edge cells placed outside core_ bounds.
        = std::clamp((origin.x() - core_.xMin()) / x_step, 0, num_bins - 1);
    const int y_bin
        = std::clamp((origin.y() - core_.yMin()) / y_step, 0, num_bins - 1);
    grid[x_bin][y_bin].push_back(inst);
  }

  for (int x = 0; x < num_bins; ++x) {
    for (int y = 0; y < num_bins; ++y) {
      balanceBin(grid[x][y], base_sites);
    }
  }
}

////////////////////////////////////////////////////////////////

// Inspect the timing arcs on a buffer size to find the capacitance
// points on the piecewise linear delay model
static void populateBufferCapTestPoints(sta::LibertyCell* cell,
                                        sta::LibertyPort* in,
                                        sta::LibertyPort* out,
                                        std::vector<float>& points)
{
  for (sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    const sta::TimingRole* role = arc_set->role();
    if (role == sta::TimingRole::combinational() && arc_set->from() == in
        && arc_set->to() == out) {
      for (sta::TimingArc* arc : arc_set->arcs()) {
        auto model = dynamic_cast<sta::GateTableModel*>(arc->model());
        if (model) {
          auto dm = model->delayModel();
          for (const sta::TableAxis* axis :
               {dm->axis1(), dm->axis2(), dm->axis3()}) {
            if (axis
                && axis->variable()
                       == sta::TableAxisVariable::
                           total_output_net_capacitance) {
              auto& values = axis->values();
              points.insert(points.end(), values.begin(), values.end());
            }
          }
        }
      }
    }
  }
}

bool Resizer::bufferSizeOutmatched(sta::LibertyCell* worse,
                                   sta::LibertyCell* better,
                                   const float max_drive_resist)
{
  sta::LibertyPort *win, *wout, *bin, *bout;
  worse->bufferPorts(win, wout);
  better->bufferPorts(bin, bout);

  float extra_input_cap
      = std::max(bin->capacitance() - win->capacitance(), 0.0f);
  float delay_penalty = max_drive_resist * extra_input_cap;
  float wlimit = outputMaxCap(network_->cell(worse));

  std::vector<float> test_points;
  populateBufferCapTestPoints(worse, win, wout, test_points);
  populateBufferCapTestPoints(better, bin, bout, test_points);

  if (test_points.empty()) {
    return false;
  }

  utl::sort_and_unique(test_points);

  // Ignore cell timing above this C_load/C_in ratio as that is far off
  // from the target ratio we use in sizing (this cut-off helps prune the
  // list of candidate buffer sizes better)
  constexpr float cap_ratio_cutoff = 20.0f;

  for (auto p : test_points) {
    if ((wlimit == 0 || p <= wlimit)
        && p < std::min(bin->capacitance(), win->capacitance())
                   * cap_ratio_cutoff) {
      float bd = bufferDelay(better, p, tgt_slew_corner_, max_);
      float wd = bufferDelay(worse, p, tgt_slew_corner_, max_);
      if (bd + delay_penalty > wd) {
        debugPrint(logger_,
                   RSZ,
                   "gain_buffering",
                   3,
                   "{} is better than {} at {}: {} vs {} + {}",
                   worse->name(),
                   better->name(),
                   units_->capacitanceUnit()->asString(p),
                   units_->timeUnit()->asString(wd),
                   units_->timeUnit()->asString(bd),
                   units_->timeUnit()->asString(delay_penalty));
        return false;
      }
    }
  }

  // We haven't found a load amount (within bounds) for which `worse` wouldn't
  // be slower than `better`
  return true;
}

void Resizer::findFastBuffers()
{
  if (!buffer_fast_sizes_.empty()) {
    return;
  }

  float R_max = bufferDriveResistance(buffer_lowest_drive_);
  sta::LibertyCellSeq sizes_by_inp_cap;
  sizes_by_inp_cap = buffer_cells_;
  sort(sizes_by_inp_cap,
       [](const sta::LibertyCell* buffer1, const sta::LibertyCell* buffer2) {
         sta::LibertyPort *port1, *port2, *scratch;
         buffer1->bufferPorts(port1, scratch);
         buffer2->bufferPorts(port2, scratch);
         return port1->capacitance() < port2->capacitance();
       });

  sta::LibertyCellSeq fast_buffers;
  for (auto size : sizes_by_inp_cap) {
    if (fast_buffers.empty()) {
      fast_buffers.push_back(size);
    } else {
      if (!bufferSizeOutmatched(size, fast_buffers.back(), R_max)) {
        while (!fast_buffers.empty()
               && bufferSizeOutmatched(fast_buffers.back(), size, R_max)) {
          debugPrint(logger_,
                     RSZ,
                     "resizer",
                     2,
                     "{} trumps {}",
                     size->name(),
                     fast_buffers.back()->name());
          fast_buffers.pop_back();
        }
        fast_buffers.push_back(size);
      } else {
        debugPrint(logger_,
                   RSZ,
                   "resizer",
                   2,
                   "{} trumps {}",
                   fast_buffers.back()->name(),
                   size->name());
      }
    }
  }

  debugPrint(logger_, RSZ, "resizer", 1, "pre-selected buffers:");
  for (auto size : fast_buffers) {
    debugPrint(logger_, RSZ, "resizer", 1, " - {}", size->name());
  }

  buffer_fast_sizes_ = {fast_buffers.begin(), fast_buffers.end()};
}

void Resizer::reportFastBufferSizes()
{
  resizePreamble();

  // Sort fast buffers by capacitance and then by name.
  std::vector<sta::LibertyCell*> buffers{buffer_fast_sizes_.begin(),
                                         buffer_fast_sizes_.end()};
  std::ranges::sort(
      buffers, [=](const sta::LibertyCell* a, const sta::LibertyCell* b) {
        sta::LibertyPort* scratch;
        sta::LibertyPort* in_a;
        sta::LibertyPort* in_b;

        a->bufferPorts(in_a, scratch);
        b->bufferPorts(in_b, scratch);

        return std::make_pair(in_a->capacitance(), std::string_view(a->name()))
               < std::make_pair(in_b->capacitance(),
                                std::string_view(b->name()));
      });

  logger_->report("\nFast Buffer Report:");
  logger_->report("There are {} fast buffers", buffers.size());
  logger_->report("{:->80}", "");
  logger_->report(
      "Cell                                        Area  Input  Intrinsic "
      "Drive ");
  logger_->report(
      "                                                   Cap    Delay    Res");
  logger_->report("{:->80}", "");

  for (auto size : buffers) {
    sta::LibertyPort *in, *out;
    size->bufferPorts(in, out);
    logger_->report("{:<41} {:>7.1f} {:>7.1e} {:>7.1e} {:>7.1f}",
                    size->name(),
                    size->area(),
                    in->capacitance(),
                    out->intrinsicDelay(sta_),
                    out->driveResistance());
  }
  logger_->report("{:->80}", "");
}

#define debugRDPrint1(format_str, ...) \
  debugPrint(logger_, utl::RSZ, "resizer", 1, format_str, ##__VA_ARGS__)
// debugPrint for replace_design level 2
#define debugRDPrint2(format_str, ...) \
  debugPrint(logger_, utl::RSZ, "resizer", 2, format_str, ##__VA_ARGS__)

void Resizer::findBuffers(const bool error_if_none)
{
  if (disable_buffer_pruning_) {
    findBuffersNoPruning(error_if_none);
    return;
  }

  if (!buffer_cells_.empty()) {
    return;
  }

  sta::LibertyCellSeq buffer_list;
  getBufferList(buffer_list);

  // Pick the right cell footprint to avoid delay cells
  std::string best_footprint;
  if (lib_data_->cells_by_footprint.size() > 1) {
    for (const auto& [footprint_type, count] : lib_data_->cells_by_footprint) {
      float ratio = (float) count / buffer_list.size();
      // Some PDK libs have a distinct footprint for each drive strength
      // Pick a footprint that dominates
      if (ratio > 0.5) {
        best_footprint = footprint_type;
        debugRDPrint2("findBuffers: Best footprint is {}", footprint_type);
        break;
      }
    }
  }

  // Pick the second most leaky VT for multiple VTs
  int best_vt_index = -1;
  int num_vt = lib_data_->sorted_vt_categories.size();
  if (num_vt > 1) {
    const std::pair<VTCategory, VTLeakageStats> second_leakiest_vt
        = lib_data_->sorted_vt_categories[num_vt - 2];
    best_vt_index = second_leakiest_vt.first.vt_index;
    debugRDPrint2("findBuffers: Best VT index is {} [{}] among {} VTs",
                  best_vt_index,
                  second_leakiest_vt.first.vt_name,
                  num_vt);
  } else if (num_vt == 1) {
    // One identified VT leaves nothing to choose between.  Filtering on it
    // would drop the buffers without an implant layer in a mixed library.
    debugRDPrint2("findBuffers: No VT filter with 1 VT");
  } else {
    debugRDPrint2("findBuffers: Best VT index is {} among 0 VT", best_vt_index);
  }

  // There may be multiple cell sites like short, tall, short+tall, etc.
  // Pick two sites that are the most dominant.  Most likely, short and tall.
  std::vector<std::pair<odb::dbSite*, float>> site_list;
  site_list.reserve(lib_data_->cells_by_site.size());
  for (const auto& [site_type, count] : lib_data_->cells_by_site) {
    site_list.emplace_back(site_type, (float) count / buffer_list.size());
  }
  std::ranges::sort(site_list, [](const auto& a, const auto& b) {
    return a.second > b.second;
  });
  int num_best_sites = std::min(2, (int) lib_data_->cells_by_site.size());
  for (int i = 0; i < num_best_sites; i++) {
    debugRDPrint2("findBuffers: {} is a dominant site",
                  site_list[i].first->getName());
  }

  sta::LibertyCellSeq new_buffer_list;
  for (sta::LibertyCell* buffer : buffer_list) {
    const std::string& footprint = buffer->footprint();
    odb::dbMaster* master = db_network_->staToDb(buffer);
    if (master == nullptr) {
      continue;
    }
    auto vt_type = cellVTType(master);
    bool footprint_matches
        = best_footprint.empty() || (best_footprint == footprint);
    bool vt_matches = best_vt_index == -1 || vt_type.vt_index == best_vt_index;

    if (footprint_matches && vt_matches) {
      new_buffer_list.emplace_back(buffer);
      debugRDPrint2("findBuffers: Adding {} to new buffer list",
                    buffer->name());
    } else {
      debugRDPrint2(
          "findBuffers: {} is not added because VT {} and CF {} [VT index = "
          "{}, best VT index = {}]",
          buffer->name(),
          (vt_matches ? "matches" : "doesn't match"),
          (footprint_matches ? "matches" : "doesn't match"),
          vt_type.vt_index,
          best_vt_index);
    }
  }
  debugRDPrint2("findBuffers: new buffer list has {} buffers",
                new_buffer_list.size());

  // The buffer list is already sorted in ascending order of drive resistance.
  // Divide buffers into 5 buckets based on drive resistance.
  // Each bucket is a proxy for drive strength group.
  // We want to pick 2 best buffers from each bucket using drive resistance *
  // c_in.  The lower the RC product, the better.
  const int num_buckets = 5;
  const int bucket_size = new_buffer_list.size() / num_buckets;
  const int remainder = new_buffer_list.size() % num_buckets;

  sta::LibertyCellSeq final_buffer_list;
  for (int bucket = 0; bucket < num_buckets; bucket++) {
    // Calculate bucket boundaries
    int start_idx = bucket * bucket_size + std::min(bucket, remainder);
    int end_idx = start_idx + bucket_size + (bucket < remainder ? 1 : 0);

    // Create a vector for this bucket with drive_res * input_cap values
    std::vector<std::pair<sta::LibertyCell*, float>> bucket_buffers;
    bucket_buffers.reserve(bucket_size);

    for (int i = start_idx; i < end_idx && i < new_buffer_list.size(); i++) {
      sta::LibertyCell* buffer = new_buffer_list[i];
      sta::LibertyPort *input, *output;
      buffer->bufferPorts(input, output);
      float metric = bufferDriveResistance(buffer) * input->capacitance();
      bucket_buffers.emplace_back(buffer, metric);
    }

    // Sort this bucket by drive_res * input_cap (ascending)
    std::ranges::sort(bucket_buffers, [](const auto& a, const auto& b) {
      return a.second < b.second;  // Compare by R * C
    });

    // Select up to 2 best buffers from this bucket
    if (num_best_sites == 1) {
      int buffers_to_select
          = std::min(2, static_cast<int>(bucket_buffers.size()));
      for (int i = 0; i < buffers_to_select; i++) {
        final_buffer_list.emplace_back(bucket_buffers[i].first);
        debugRDPrint2(
            "findBuffers: Buffer {} with RC={:.2e} is selected for bucket "
            "{}",
            bucket_buffers[i].first->name(),
            bucket_buffers[i].second,
            bucket);
      }
    } else {
      // Try to choose one for each dominant site
      // It's possible that there are no buffers matching the sites in this
      // bucket
      for (int site_idx = 0; site_idx < 2 && site_idx < site_list.size();
           site_idx++) {
        for (const auto& pair : bucket_buffers) {
          odb::dbMaster* master = db_network_->staToDb(pair.first);
          if (master->getSite() == site_list[site_idx].first) {
            final_buffer_list.emplace_back(pair.first);
            debugRDPrint2(
                "findBuffers: Buffer {} with RC={:.2e} is selected for "
                "bucket {} and site "
                "{}",
                pair.first->name(),
                pair.second,
                bucket,
                master->getSite()->getName());
            break;
          }
        }
      }
    }
  }

  debugRDPrint2(
      "findBuffers: Selected {} buffers total from {} original buffers in "
      "{} buckets",
      final_buffer_list.size(),
      new_buffer_list.size(),
      num_buckets);

  // final_buffer_list now contains up to 10 buffers (2 from each of 5 buckets)
  buffer_cells_.assign(final_buffer_list.begin(), final_buffer_list.end());

  if (buffer_cells_.empty()) {
    if (error_if_none) {
      logger_->error(RSZ, 22, "no buffers found.");
    }
  } else {
    // Keep the repair candidate unchanged because it is coupled to the
    // pruned buffer list and timing-repair heuristics.
    buffer_lowest_drive_ = buffer_cells_.back();

    // Select a fast cell from the weakest drive-strength bucket.  Using the
    // final pruned cell for port buffering can select a delay cell because
    // pruning scores cells by input RC and does not preserve drive-resistance
    // order.
    const size_t weakest_bucket_size
        = std::max<size_t>(1, static_cast<size_t>(bucket_size));
    const size_t weakest_bucket_start
        = new_buffer_list.size() - weakest_bucket_size;
    port_buffer_ = new_buffer_list[weakest_bucket_start];
    sta::LibertyPort *input, *output;
    port_buffer_->bufferPorts(input, output);
    float lowest_intrinsic_delay = output->intrinsicDelay(sta_);

    for (size_t i = weakest_bucket_start + 1; i < new_buffer_list.size(); i++) {
      sta::LibertyCell* buffer = new_buffer_list[i];
      buffer->bufferPorts(input, output);
      const float intrinsic_delay = output->intrinsicDelay(sta_);
      if (intrinsic_delay < lowest_intrinsic_delay) {
        port_buffer_ = buffer;
        lowest_intrinsic_delay = intrinsic_delay;
      }
    }
  }
}

void Resizer::findBuffersNoPruning(const bool error_if_none)
{
  if (!lib_data_) {
    sta::LibertyCellSeq buffer_list;
    getBufferList(buffer_list);
  }
  if (buffer_cells_.empty()) {
    sta::LibertyLibraryIterator* lib_iter = network_->libertyLibraryIterator();

    while (lib_iter->hasNext()) {
      sta::LibertyLibrary* lib = lib_iter->next();

      for (sta::LibertyCell* buffer : *lib->buffers()) {
        // Clock buffers are reserved for the clock network.
        if (getBufferUse(buffer) == BufferUse::CLOCK) {
          continue;
        }

        if (!dontUse(buffer) && isLinkCell(buffer)) {
          buffer_cells_.emplace_back(buffer);
        }
      }
    }

    delete lib_iter;

    if (buffer_cells_.empty()) {
      if (error_if_none) {
        logger_->error(RSZ, 52, "no buffers found.");
      }
    } else {
      sort(buffer_cells_,
           [this](const sta::LibertyCell* buffer1,
                  const sta::LibertyCell* buffer2) {
             return bufferDriveResistance(buffer1)
                    > bufferDriveResistance(buffer2);
           });

      buffer_lowest_drive_ = buffer_cells_[0];
      port_buffer_ = buffer_lowest_drive_;
    }
  }
}

sta::LibertyCell* Resizer::selectBufferCell(sta::LibertyCell* user_buffer_cell)
{
  // Prefer user-specified buffer cell if provided.
  if (user_buffer_cell) {
    return user_buffer_cell;
  }

  // Otherwise, find a fast buffer from the weakest drive-strength group.
  findBuffers();  // updates port_buffer_

  // No buffer?
  if (port_buffer_ == nullptr) {
    logger_->error(RSZ, 41, "No buffers found.");
  }

  return port_buffer_;
}

bool Resizer::isLinkCell(sta::LibertyCell* cell) const
{
  return network_->findLibertyCell(cell->name()) == cell;
}

////////////////////////////////////////////////////////////////

void Resizer::bufferInputs(sta::LibertyCell* buffer_cell, bool verbose)
{
  init();

  // Use buffer_cell. If it is null, find the buffer w/ lowest drive resistance.
  sta::LibertyCell* selected_buffer_cell = selectBufferCell(buffer_cell);
  if (verbose) {
    logger_->info(RSZ,
                  29,
                  "Start input port buffering with {}.",
                  selected_buffer_cell->name());
  }

  sta_->ensureClkNetwork(sta_->cmdMode());
  inserted_buffer_count_ = 0;

  {
    est::IncrementalParasiticsGuard guard(estimate_parasitics_);
    std::unique_ptr<sta::InstancePinIterator> port_iter(
        network_->pinIterator(network_->topInstance()));
    while (port_iter->hasNext()) {
      sta::Pin* pin = port_iter->next();
      sta::Net* net = network_->net(network_->term(pin));

      if (network_->direction(pin)->isInput() && !dontTouch(net)
          && !sta_->isConstant(pin, sta_->cmdMode())
          && !sta_->isClock(pin, sta_->cmdMode())
          // Hands off special nets.
          && !db_network_->isSpecial(net) && hasPins(net)) {
        // repair_design will resize to target slew.
        bufferInput(pin, selected_buffer_cell, verbose);
      }
    }
  }

  logger_->info(RSZ,
                27,
                "Inserted {} {} input buffers.",
                inserted_buffer_count_,
                selected_buffer_cell->name());
}

bool Resizer::hasPins(sta::Net* net)
{
  sta::NetPinIterator* pin_iter = db_network_->pinIterator(net);
  bool has_pins = pin_iter->hasNext();
  delete pin_iter;
  return has_pins;
}

void Resizer::getPins(sta::Net* net, PinVector& pins) const
{
  auto pin_iter = network_->pinIterator(net);
  while (pin_iter->hasNext()) {
    pins.emplace_back(pin_iter->next());
  }
  delete pin_iter;
}

void Resizer::getPins(sta::Instance* inst, PinVector& pins) const
{
  auto pin_iter = network_->pinIterator(inst);
  while (pin_iter->hasNext()) {
    pins.emplace_back(pin_iter->next());
  }
  delete pin_iter;
}

/*
Make sure all the top pins are buffered
*/
sta::Instance* Resizer::bufferInput(const sta::Pin* top_pin,
                                    sta::LibertyCell* buffer_cell,
                                    bool verbose)
{
  odb::dbNet* top_pin_flat_net = db_network_->flatNet(top_pin);

  // Filter to see if we need to do anything..
  bool has_non_buffer = false;
  bool has_dont_touch = false;
  sta::NetConnectedPinIterator* pin_iter
      = network_->connectedPinIterator(db_network_->dbToSta(top_pin_flat_net));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    // Leave input port pin connected to top net
    if (pin != top_pin) {
      auto inst = network_->instance(pin);
      odb::dbInst* db_inst;
      odb::dbModInst* mod_inst;
      db_network_->staToDb(inst, db_inst, mod_inst);
      if (dontTouch(inst)) {
        has_dont_touch = true;
        // clang-format off
        logger_->warn(RSZ,
                      85,
                      "Input {} can't be buffered due to dont-touch fanout {}",
                      (top_pin_flat_net ? network_->name(
                           db_network_->dbToSta(top_pin_flat_net))
                                        : "no-input-net"),
                      network_->name(pin));
        // clang-format on
        break;
      }
      auto cell = network_->cell(inst);
      if (db_inst) {
        auto lib = network_->libertyCell(cell);
        if (lib && !lib->isBuffer()) {
          has_non_buffer = true;
        }
      } else {
        has_non_buffer = true;
      }
    }
  }
  delete pin_iter;
  // dont buffer, buffers
  if (has_dont_touch || !has_non_buffer) {
    if (verbose) {
      logger_->info(RSZ,
                    213,
                    "Skipping input port {} buffering.",
                    network_->name(top_pin));
    }
    return nullptr;
  }

  if (verbose) {
    logger_->info(
        RSZ, 214, "Buffering input port {}.", network_->name(top_pin));
  }

  sta::Instance* buffer = nullptr;
  sta::Net* target_net = db_network_->dbToSta(top_pin_flat_net);
  buffer = insertBufferAfterDriver(target_net, buffer_cell, nullptr, "input");

  return buffer;
}

void Resizer::bufferOutputs(sta::LibertyCell* buffer_cell, bool verbose)
{
  init();

  // Use buffer_cell. If it is null, find the buffer w/ lowest drive resistance.
  sta::LibertyCell* selected_buffer_cell = selectBufferCell(buffer_cell);
  if (verbose) {
    logger_->info(RSZ,
                  31,
                  "Start output port buffering with {}.",
                  selected_buffer_cell->name());
  }

  inserted_buffer_count_ = 0;

  {
    est::IncrementalParasiticsGuard guard(estimate_parasitics_);
    std::unique_ptr<sta::InstancePinIterator> port_iter(
        network_->pinIterator(network_->topInstance()));
    while (port_iter->hasNext()) {
      sta::Pin* pin = port_iter->next();
      sta::Net* net = network_->net(network_->term(pin));
      if (network_->direction(pin)->isOutput() && net
          && !dontTouch(net)
          // Hands off special nets.
          && !db_network_->isSpecial(net)
          // DEF does not have tristate output types so we have look at the
          // drivers.
          && !hasTristateOrDontTouchDriver(net)
          && !sta_->isConstant(pin, sta_->cmdMode()) && hasPins(net)) {
        bufferOutput(pin, selected_buffer_cell, verbose);
      }
    }
  }

  logger_->info(RSZ,
                28,
                "Inserted {} {} output buffers.",
                inserted_buffer_count_,
                selected_buffer_cell->name());
}

bool Resizer::hasTristateOrDontTouchDriver(const sta::Net* net)
{
  sta::PinSet* drivers = network_->drivers(net);
  if (drivers) {
    for (const sta::Pin* pin : *drivers) {
      if (isTristateDriver(pin)) {
        return true;
      }
      odb::dbITerm* iterm;
      odb::dbBTerm* bterm;
      odb::dbModITerm* moditerm;
      db_network_->staToDb(pin, iterm, bterm, moditerm);
      if (iterm && iterm->getInst()->isDoNotTouch()) {
        logger_->warn(RSZ,
                      84,
                      "Output {} can't be buffered due to dont-touch driver {}",
                      network_->name(net),
                      network_->name(pin));
        return true;
      }
    }
  }
  return false;
}

bool Resizer::isTristateDriver(const sta::Pin* pin) const
{
  // Note LEF macro PINs do not have a clue about tristates.
  sta::LibertyPort* port = network_->libertyPort(pin);
  return port && port->direction()->isAnyTristate();
}

void Resizer::bufferOutput(const sta::Pin* top_pin,
                           sta::LibertyCell* buffer_cell,
                           bool verbose)
{
  if (verbose) {
    logger_->info(
        RSZ, 215, "Buffering output port {}.", network_->name(top_pin));
  }

  insertBufferBeforeLoad(
      const_cast<sta::Pin*>(top_pin), buffer_cell, nullptr, "output");
}

////////////////////////////////////////////////////////////////

float Resizer::driveResistance(const sta::Pin* drvr_pin) const
{
  return driveResistance(drvr_pin, nullptr);
}

float Resizer::driveResistance(const sta::Pin* drvr_pin,
                               const sta::Scene* scene) const
{
  // Map a linked liberty port to the scene's port; the linked port stands in
  // when there is no scene or no scene port.
  auto scene_port
      = [&](const sta::LibertyPort* port) -> const sta::LibertyPort* {
    if (scene) {
      if (const sta::LibertyPort* port1 = port->scenePort(scene, max_)) {
        return port1;
      }
    }
    return port;
  };
  if (network_->isTopLevelPort(drvr_pin)) {
    const sta::Sdc* sdc = scene ? scene->sdc() : sta_->cmdMode()->sdc();
    sta::InputDrive* drive = sdc->findInputDrive(network_->port(drvr_pin));
    if (drive) {
      float max_res = 0;
      for (auto min_max : sta::MinMax::range()) {
        for (auto rf : sta::RiseFall::range()) {
          const sta::LibertyCell* cell;
          const sta::LibertyPort* from_port;
          const sta::DriveCellSlews* from_slews;
          const sta::LibertyPort* to_port;
          drive->driveCell(rf, min_max, cell, from_port, from_slews, to_port);
          if (to_port) {
            max_res = max(max_res, scene_port(to_port)->driveResistance());
          } else {
            float res;
            bool exists;
            drive->driveResistance(rf, min_max, res, exists);
            if (exists) {
              max_res = max(max_res, res);
            }
          }
        }
      }
      return max_res;
    }
  } else {
    if (sta::Graph* graph = sta_->graph()) {
      if (sta::Vertex* drvr_vertex = graph->pinDrvrVertex(drvr_pin)) {
        float max_res = -std::numeric_limits<float>::infinity();
        graph->visitFaninEdges(
            drvr_vertex,
            sta_->search()->evalPred(),
            [&](sta::Edge* edge, sta::Vertex*) {
              if (!edge->role()->isWire()) {
                for (sta::TimingArc* arc : edge->timingArcSet()->arcs()) {
                  const sta::TimingArc* scene_arc
                      = scene ? arc->sceneArc(scene->libertyIndex(max_)) : arc;
                  max_res = std::max(max_res, scene_arc->driveResistance());
                }
              }
            });
        if (std::isfinite(max_res)) {
          return max_res;
        }
      }
    }
    if (sta::LibertyPort* drvr_port = network_->libertyPort(drvr_pin)) {
      return scene_port(drvr_port)->driveResistance();
    }
  }
  return 0.0;
}

float Resizer::bufferDriveResistance(const sta::LibertyCell* buffer) const
{
  return bufferDriveResistance(buffer, nullptr);
}

float Resizer::bufferDriveResistance(const sta::LibertyCell* buffer,
                                     const sta::Scene* scene) const
{
  sta::LibertyPort *input, *output;
  buffer->bufferPorts(input, output);
  if (scene) {
    if (const sta::LibertyPort* scene_output = output->scenePort(scene, max_)) {
      return scene_output->driveResistance();
    }
  }
  return output->driveResistance();
}

void Resizer::ensureLibData()
{
  if (!lib_data_) {
    sta::LibertyCellSeq buffer_list;
    getBufferList(buffer_list);
  }
}

int Resizer::vtCategoryCount()
{
  ensureLibData();
  return static_cast<int>(lib_data_->sorted_vt_categories.size());
}

bool Resizer::canVtSwap(sta::LibertyCell* cell)
{
  if (vtCategoryCount() >= 2) {
    return true;
  }
  // With one usable VT, only a cell mapped to a dont_use VT can move, to its
  // equivalent in the usable VT.
  return dontUse(cell) && getVTEquivCells(cell).size() > 1;
}

int Resizer::vtCategoryCountWithDontUse()
{
  ensureLibData();
  return lib_data_->vt_category_count_with_dont_use;
}

// This should be exported by STA
float Resizer::cellDriveResistance(const sta::LibertyCell* cell) const
{
  sta::LibertyCellPortBitIterator port_iter(cell);
  while (port_iter.hasNext()) {
    auto port = port_iter.next();
    if (port->direction()->isOutput()) {
      return port->driveResistance();
    }
  }
  return 0.0;
}

sta::LibertyCell* Resizer::halfDrivingPowerCell(sta::Instance* inst)
{
  return halfDrivingPowerCell(network_->libertyCell(inst));
}
sta::LibertyCell* Resizer::halfDrivingPowerCell(sta::LibertyCell* cell)
{
  return closestDriver(cell, getSwappableCells(cell), 0.5);
}

bool Resizer::isSingleOutputCombinational(sta::Instance* inst) const
{
  dbInst* db_inst = db_network_->staToDb(inst);
  if (inst == network_->topInstance() || db_inst->isBlock()) {
    return false;
  }
  return isSingleOutputCombinational(network_->libertyCell(inst));
}

bool Resizer::isSingleOutputCombinational(sta::LibertyCell* cell) const
{
  if (!cell) {
    return false;
  }
  auto output_pins = libraryOutputPins(cell);
  return (output_pins.size() == 1 && isCombinational(cell));
}

bool Resizer::isCombinational(sta::LibertyCell* cell) const
{
  if (!cell) {
    return false;
  }
  return (!cell->isClockGate() && !cell->isPad() && !cell->isMacro()
          && !cell->isSequential());
}

std::vector<sta::LibertyPort*> Resizer::libraryOutputPins(
    sta::LibertyCell* cell) const
{
  auto pins = libraryPins(cell);
  std::erase_if(pins, [](const sta::LibertyPort* pin) {
    return !pin->direction()->isAnyOutput();
  });
  return pins;
}

std::vector<sta::LibertyPort*> Resizer::libraryPins(sta::Instance* inst) const
{
  return libraryPins(network_->libertyCell(inst));
}

std::vector<sta::LibertyPort*> Resizer::libraryPins(
    sta::LibertyCell* cell) const
{
  std::vector<sta::LibertyPort*> pins;
  sta::LibertyCellPortIterator itr(cell);
  while (itr.hasNext()) {
    auto port = itr.next();
    if (!port->isPwrGnd()) {
      pins.emplace_back(port);
    }
  }
  return pins;
}

sta::LibertyCell* Resizer::closestDriver(sta::LibertyCell* cell,
                                         const sta::LibertyCellSeq& candidates,
                                         float scale)
{
  sta::LibertyCell* closest = nullptr;
  if (candidates.empty() || !isSingleOutputCombinational(cell)) {
    return nullptr;
  }
  const auto output_pin = libraryOutputPins(cell)[0];
  const auto current_limit = scale * outputMaxCap(output_pin->cell());
  auto diff = sta::INF;
  for (auto& cand : candidates) {
    if (dontUse(cand)) {
      continue;
    }
    auto limit = outputMaxCap(libraryOutputPins(cand)[0]->cell());
    if (limit == current_limit) {
      return cand;
    }
    auto new_diff = std::fabs(limit - current_limit);
    if (new_diff < diff) {
      diff = new_diff;
      closest = cand;
    }
  }
  return closest;
}

float Resizer::outputMaxCap(sta::Cell* cell)
{
  return outputMaxCap(cell, sta_->cmdScene());
}

float Resizer::outputMaxCap(sta::Cell* cell, const sta::Scene* scene)
{
  // The first output with a limit.
  sta::LibertyCell* lib_cell = network_->libertyCell(cell);
  sta::LibertyCellPortIterator itr(lib_cell);
  while (itr.hasNext()) {
    sta::LibertyPort* port = itr.next();
    if (port->direction()->isOutput()) {
      const float limit = outputMaxCap(port, scene);
      if (limit > 0.0) {
        return limit;
      }
    }
  }
  return 0;
}

float Resizer::outputMaxCap(const sta::LibertyPort* port,
                            const sta::Scene* scene)
{
  const sta::MinMax* min_max = sta::MinMax::max();
  float limit, limit1;
  bool exists, exists1;
  sta::Sdc* sdc = scene->sdc();
  // Default to top ("design") limit.
  sta::Cell* top_cell = network_->cell(network_->topInstance());
  sdc->capacitanceLimit(top_cell, min_max, limit, exists);
  sdc->capacitanceLimit(
      network_->cell(port->libertyCell()), min_max, limit1, exists1);

  if (exists1 && (!exists || min_max->compare(limit, limit1))) {
    limit = limit1;
    exists = true;
  }
  const sta::LibertyPort* corner_port = port->scenePort(scene, min_max);
  if (corner_port != nullptr) {
    corner_port->capacitanceLimit(min_max, limit1, exists1);
    if (!exists1 && port->direction()->isAnyOutput()) {
      corner_port->libertyLibrary()->defaultMaxCapacitance(limit1, exists1);
    }
    if (exists1 && (!exists || min_max->compare(limit, limit1))) {
      limit = limit1;
      exists = true;
    }
  }
  return exists ? limit : 0.0;
}

float Resizer::outputMaxSlew(const sta::LibertyPort* port,
                             const sta::Scene* scene)
{
  const sta::MinMax* min_max = sta::MinMax::max();
  float limit = 0.0f;
  bool exists = false;
  sta::Sdc* sdc = scene->sdc();
  sta::Cell* top_cell = network_->cell(network_->topInstance());
  sdc->slewLimit(top_cell, min_max, limit, exists);
  float limit1 = 0.0f;
  bool exists1 = false;
  sdc->slewLimit(network_->cell(port->libertyCell()), min_max, limit1, exists1);
  if (exists1 && (!exists || min_max->compare(limit, limit1))) {
    limit = limit1;
    exists = true;
  }
  if (const sta::LibertyPort* corner_port = port->scenePort(scene, min_max)) {
    corner_port->slewLimit(min_max, limit1, exists1);
    if (!exists1) {
      corner_port->libertyLibrary()->defaultMaxSlew(limit1, exists1);
    }
    if (exists1 && (!exists || min_max->compare(limit, limit1))) {
      limit = limit1;
      exists = true;
    }
  }
  return (exists && limit > 0.0f) ? limit : 0.0f;
}

////////////////////////////////////////////////////////////////

bool Resizer::hasFanout(sta::Vertex* drvr)
{
  sta::VertexOutEdgeIterator edge_iter(drvr, graph_);
  return edge_iter.hasNext();
}

bool Resizer::hasFanout(sta::Pin* drvr)
{
  if (!network_->isDriver(drvr)) {
    return false;
  }

  sta::Vertex* vertex = graph_->pinDrvrVertex(drvr);
  return hasFanout(vertex);
}

static float targetLoadDist(float load_cap, float target_load)
{
  return abs(load_cap - target_load);
}

////////////////////////////////////////////////////////////////

void Resizer::resizeDrvrToTargetSlew(const sta::Pin* drvr_pin)
{
  resizePreamble();
  resizeToTargetSlew(drvr_pin);
}

void Resizer::resizePreamble(const bool require_buffers)
{
  init();
  for (auto mode : sta_->modes()) {
    sta_->ensureClkNetwork(mode);
  }
  makeEquivCells();
  checkLibertyForAllCorners();
  findBuffers(require_buffers);
  if (!buffer_cells_.empty()) {
    findTargetLoads();
    findFastBuffers();
  }
  computeSlewShapeFactor();
  have_detailed_routes_ = global_router_->haveDetailedRoutes();
}

bool Resizer::shouldLegalize() const
{
  const est::ParasiticsSrc src = estimate_parasitics_->getParasiticsSrc();
  return src == est::ParasiticsSrc::kGlobalRouting
         || src == est::ParasiticsSrc::kDetailedRouting
         || have_detailed_routes_;
}

void Resizer::runRepairSetupPreamble(const bool require_buffers)
{
  resizePreamble(require_buffers);
  if (shouldLegalize()) {
    opendp_->initMacrosAndGrid();
  }

  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();
  sta_->checkFanoutPreamble();
}

void Resizer::runRepairHoldPreamble(const bool full)
{
  init();
  for (auto mode : sta_->modes()) {
    sta_->ensureClkNetwork(mode);
  }
  if (!full) {
    return;
  }
  makeEquivCells();
  checkLibertyForAllCorners();
  findBuffers(/*error_if_none=*/false);
  have_detailed_routes_ = global_router_->haveDetailedRoutes();
  if (shouldLegalize()) {
    opendp_->initMacrosAndGrid();
  }
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta_->checkSlewsPreamble();
}

// Convert static cell leakage to std::optional.
// For state-dependent leakage, compute the average
// across all the power states.  Cache the leakage for
// runtime.
std::optional<float> Resizer::cellLeakage(sta::LibertyCell* cell)
{
  auto it = cell_leakage_cache_.find(cell);
  if (it != cell_leakage_cache_.end()) {
    return it->second;
  }

  float leakage = 0.0;
  bool exists;
  cell->leakagePower(leakage, exists);
  if (exists) {
    cell_leakage_cache_[cell] = leakage;
    return leakage;
  }

  // Compute average leakage across power conds for state-dependent leakage
  const sta::LeakagePowerSeq& leakages = cell->leakagePowers();
  if (leakages.empty()) {
    cell_leakage_cache_[cell] = std::nullopt;
    return std::nullopt;
  }

  float total_leakage = 0.0;
  for (const sta::LeakagePower& leak : leakages) {
    total_leakage += leak.power();
  }
  leakage = total_leakage / leakages.size();
  cell_leakage_cache_[cell] = leakage;
  return leakage;
}

// For debugging
void Resizer::reportEquivalentCells(sta::LibertyCell* base_cell,
                                    bool match_cell_footprint,
                                    bool report_all_cells,
                                    bool report_vt_equiv)
{
  utl::SetAndRestore set_match_footprint(match_cell_footprint_,
                                         match_cell_footprint);
  resizePreamble();
  sta::LibertyCellSeq equiv_cells;

  if (report_all_cells) {
    swappable_cells_cache_.clear();
    bool restrict = false;
    std::optional<double> no_limit = std::nullopt;
    utl::SetAndRestore relax_footprint(match_cell_footprint_, restrict);
    utl::SetAndRestore relax_sizing_area_limit(sizing_area_limit_, no_limit);
    utl::SetAndRestore relax_sizing_leakage_limit(sizing_leakage_limit_,
                                                  no_limit);
    utl::SetAndRestore relax_keep_site(sizing_keep_site_, restrict);
    utl::SetAndRestore relax_keep_vt(sizing_keep_vt_, restrict);
    equiv_cells = getSwappableCells(base_cell);
    swappable_cells_cache_.clear();  // SetAndRestore invalidates cache.
  } else if (report_vt_equiv) {
    equiv_cells = getVTEquivCells(base_cell);
  } else {
    equiv_cells = getSwappableCells(base_cell);
  }

  // Identify cells that are excluded due to restrictions or cell_footprints
  std::unordered_set<sta::LibertyCell*> excluded_cells;
  if (report_all_cells) {
    // All SetAndRestore variables are out of scope, so original restrictions
    // are in play
    sta::LibertyCellSeq real_equiv_cells = getSwappableCells(base_cell);
    std::unordered_set<sta::LibertyCell*> real_equiv_cells_set(
        real_equiv_cells.begin(), real_equiv_cells.end());
    for (sta::LibertyCell* cell : equiv_cells) {
      if (!real_equiv_cells_set.contains(cell)) {
        excluded_cells.insert(cell);
      }
    }
  }

  // Sort equiv cells by ascending area and leakage
  // STA sorts them by drive resistance
  std::ranges::stable_sort(
      equiv_cells, [this](sta::LibertyCell* a, sta::LibertyCell* b) {
        dbMaster* master_a = dbNetwork()->staToDb(a);
        dbMaster* master_b = dbNetwork()->staToDb(b);
        if (master_a && master_b) {
          if (master_a->getArea() != master_b->getArea()) {
            return master_a->getArea() < master_b->getArea();
          }
        }
        std::optional<float> leakage_a = this->cellLeakage(a);
        std::optional<float> leakage_b = this->cellLeakage(b);
        // Compare leakages only if they are defined
        if (leakage_a && leakage_b) {
          return *leakage_a < *leakage_b;
        }
        // Cell 'a' has a priority as it has lower
        // drive resistance than 'b' after STA sort
        return leakage_a.has_value() && !leakage_b.has_value();
      });

  logger_->report(
      "The following {} cells are equivalent to {}{}",
      equiv_cells.size(),
      base_cell->name(),
      (match_cell_footprint ? " with matching cell_footprint:" : ":"));
  odb::dbMaster* master = db_network_->staToDb(base_cell);
  double base_area = 0.0;
  if (master) {
    base_area = block_->dbuAreaToMicrons(master->getArea());
  }
  std::optional<float> base_leakage = cellLeakage(base_cell);
  if (base_leakage) {
    logger_->report(
        "======================================================================"
        "=======");
    logger_->report(
        "          Cell                              Area   Area Leakage  "
        "Leakage  VT");
    logger_->report(
        "                                           (um^2)  Ratio  (W)     "
        "Ratio  Type");
    logger_->report(
        "======================================================================"
        "=======");
    for (sta::LibertyCell* equiv_cell : equiv_cells) {
      std::string cell_name = equiv_cell->name();
      if (excluded_cells.contains(equiv_cell)) {
        cell_name.insert(cell_name.begin(), '*');
      }
      odb::dbMaster* equiv_master = db_network_->staToDb(equiv_cell);
      if (equiv_master == nullptr) {
        continue;
      }
      double equiv_area = block_->dbuAreaToMicrons(equiv_master->getArea());
      double area_ratio = (base_area != 0.0) ? equiv_area / base_area : 0.0;
      std::optional<float> equiv_cell_leakage = cellLeakage(equiv_cell);
      if (equiv_cell_leakage) {
        logger_->report("{:<41} {:>7.3f} {:>5.2f} {:>8.2e} {:>5.2f}   {}",
                        cell_name,
                        equiv_area,
                        area_ratio,
                        *equiv_cell_leakage,
                        *equiv_cell_leakage / *base_leakage,
                        cellVTType(equiv_master).vt_name);
      } else {
        logger_->report("{:<41} {:>7.3f} {:>5.2f}   {}",
                        cell_name,
                        equiv_area,
                        area_ratio,
                        cellVTType(equiv_master).vt_name);
      }
    }
    logger_->report(
        "----------------------------------------------------------------------"
        "-------");
  } else {
    logger_->report(
        "==============================================================");
    logger_->report(
        "          Cell                              Area   Area    VT");
    logger_->report(
        "                                           (um^2)  Ratio  Type");
    logger_->report(
        "==============================================================");
    for (sta::LibertyCell* equiv_cell : equiv_cells) {
      std::string cell_name = equiv_cell->name();
      if (excluded_cells.contains(equiv_cell)) {
        cell_name.insert(cell_name.begin(), '*');
      }
      odb::dbMaster* equiv_master = db_network_->staToDb(equiv_cell);
      if (equiv_master == nullptr) {
        continue;
      }
      double equiv_area = block_->dbuAreaToMicrons(equiv_master->getArea());
      double area_ratio = (base_area != 0.0) ? equiv_area / base_area : 0.0;
      logger_->report("{:<41} {:>7.3f} {:>5.2f}   {}",
                      cell_name,
                      equiv_area,
                      area_ratio,
                      cellVTType(equiv_master).vt_name);
    }
    logger_->report(
        "--------------------------------------------------------------");
  }
}

void Resizer::reportBuffers(bool filtered)
{
  resizePreamble();

  sta::LibertyCellSeq buffer_list;

  getBufferList(buffer_list);
  if (buffer_list.empty()) {
    logger_->error(RSZ, 23, "No buffers are found from the loaded libraries.");
    return;
  }

  logger_->report("{:*>80}", "");
  logger_->report("Buffer Report:");
  logger_->report(
      "There are {} buffers that are not marked as dont-use, multi-voltage\n"
      "special cells or clock buffers",
      buffer_list.size());

  logger_->report("\nThere are {} VT types:",
                  lib_data_->vt_leakage_by_category.size());
  logger_->report("VT type[index]: # buffers, ave leakage");
  for (const auto& [vt_category, vt_stats] : lib_data_->sorted_vt_categories) {
    logger_->report("  {:<6} [{}]: {}, {:>7.1e}",
                    vt_category.vt_name,
                    vt_category.vt_index,
                    vt_stats.cell_count,
                    vt_stats.get_average_leakage());
  }

  logger_->report("\nThere are {} cell footprint types:",
                  lib_data_->cells_by_footprint.size());
  for (const auto& [footprint_type, count] : lib_data_->cells_by_footprint) {
    logger_->report("  {:<6}: {} [{:.2f}%]",
                    footprint_type,
                    count,
                    ((float) count) / buffer_list.size() * 100);
  }

  logger_->report("\nThere are {} cell site types:",
                  lib_data_->cells_by_site.size());
  for (const auto& [site_type, count] : lib_data_->cells_by_site) {
    logger_->report("  {:<6} [H={}]: {} [{:.2f}%]",
                    site_type->getName(),
                    site_type->getHeight(),
                    count,
                    ((float) count) / buffer_list.size() * 100);
  }

  logger_->report("{:->80}", "");
  logger_->report(
      "Cell                                        Drive Drive    Leak "
      "  Site Cell   VT");
  logger_->report(
      "                                            Res   Res*Cin       "
      "   Ht Footpt Type");
  logger_->report("{:->80}", "");

  for (sta::LibertyCell* buffer : buffer_list) {
    float drive_res = bufferDriveResistance(buffer);
    sta::LibertyPort *input, *output;
    buffer->bufferPorts(input, output);
    float c_in = input->capacitance();
    std::optional<float> cell_leak = cellLeakage(buffer);
    odb::dbMaster* master = db_network_->staToDb(buffer);
    if (master == nullptr) {
      continue;
    }

    const std::string& fp = buffer->footprint();
    logger_->report("{:<41} {:>7.1f} {:>7.1e} {:>7.1e} {:>3} {:<7} {:<}",
                    buffer->name(),
                    drive_res,
                    drive_res * c_in,
                    cell_leak.value_or(0.0f),
                    master->getSite()->getHeight(),
                    fp.empty() ? "N/A" : fp,
                    cellVTType(master).vt_name);
  }

  if (filtered) {
    findBuffers();
    logger_->report("\nFiltered Buffer Report:");
    if (disable_buffer_pruning_) {
      logger_->report(
          "All {} buffers are available because buffer pruning has been "
          "disabled",
          buffer_cells_.size());
    } else {
      logger_->report(
          "There are {} buffers after filtering based on threshold voltage,"
          "\ncell footprint, drive strength and cell site",
          buffer_cells_.size());
    }
    logger_->report("{:->80}", "");
    logger_->report(
        "Cell                                        Drive Drive    Leak "
        "  Site Cell   VT");
    logger_->report(
        "                                            Res   Res*Cin       "
        "   Ht Footpt Type");
    logger_->report("{:->80}", "");

    for (sta::LibertyCell* buffer : buffer_cells_) {
      float drive_res = bufferDriveResistance(buffer);
      sta::LibertyPort *input, *output;
      buffer->bufferPorts(input, output);
      float c_in = input->capacitance();
      std::optional<float> cell_leak = cellLeakage(buffer);
      odb::dbMaster* master = db_network_->staToDb(buffer);
      if (master == nullptr) {
        continue;
      }

      const std::string& fp2 = buffer->footprint();
      logger_->report("{:<41} {:>7.1f} {:>7.1e} {:>7.1e} {:>3} {:<7} {:<}",
                      buffer->name(),
                      drive_res,
                      drive_res * c_in,
                      cell_leak.value_or(0.0f),
                      master->getSite()->getHeight(),
                      fp2.empty() ? "N/A" : fp2,
                      cellVTType(master).vt_name);
    }
  }

  sta::LibertyCell* hold_buffer = repair_hold_->reportHoldBuffer();
  logger_->report("\nHold Buffer Report:");
  logger_->report("{} is the buffer chosen for hold fixing",
                  (hold_buffer ? hold_buffer->name() : "-"));
  logger_->report("{:*>80}", "");
}

// report_power without activity: per primary power pin, the state-dependent
// values weigh equally instead of by state duty. That skips the design-wide
// activity propagation of the first power query.
double Resizer::libertyLeakage(sta::LibertyCell* cell)
{
  struct PgLeakage
  {
    double cond_sum = 0;
    int cond_count = 0;
    double uncond = 0;
  };
  std::map<const sta::LibertyPort*, PgLeakage> pg_leakages;
  for (const sta::LeakagePower& pwr : cell->leakagePowers()) {
    const sta::LibertyPort* pg_port = pwr.relatedPgPort();
    if (pg_port != nullptr
        && pg_port->pwrGndType() != sta::PwrGndType::primary_power) {
      continue;
    }
    PgLeakage& pg_leakage = pg_leakages[pg_port];
    if (pwr.when() != nullptr) {
      pg_leakage.cond_sum += pwr.power();
      pg_leakage.cond_count++;
    } else {
      pg_leakage.uncond = pwr.power();
    }
  }
  if (pg_leakages.empty()) {
    float leakage = 0;
    bool exists = false;
    cell->leakagePower(leakage, exists);
    return exists ? leakage : 0.0;
  }
  double leakage = 0;
  for (const auto& [pg_port, pg_leakage] : pg_leakages) {
    leakage += pg_leakage.cond_count > 0
                   ? pg_leakage.cond_sum / pg_leakage.cond_count
                   : pg_leakage.uncond;
  }
  return leakage;
}

std::vector<VTUsage> Resizer::vtUsage(odb::dbModule* module,
                                      const std::vector<std::string>& vt_order,
                                      const bool activity_weighted)
{
  const sta::Scene* scene = sta_->cmdScene();
  std::map<std::string, VTUsage> usage_by_name;
  for (odb::dbInst* inst : module->getLeafInsts()) {
    odb::dbMaster* master = inst->getMaster();
    // Fillers, taps, endcaps, tie cells, and macros would skew the ratio.
    if (master->getType() != odb::dbMasterType::CORE) {
      continue;
    }
    VTUsage& vt_usage = usage_by_name[cellVTType(master).vt_name];
    VTMasterUsage& master_usage = vt_usage.masters[master];
    vt_usage.count++;
    vt_usage.area += master->getArea();
    master_usage.count++;
    if (activity_weighted) {
      master_usage.leakage
          += sta_->power(db_network_->dbToSta(inst), scene).leakage();
    }
  }

  std::vector<VTUsage> usage;
  for (auto& [vt_name, vt_usage] : usage_by_name) {
    for (auto& [master, master_usage] : vt_usage.masters) {
      sta::LibertyCell* cell
          = db_network_->libertyCell(db_network_->dbToSta(master));
      if (!activity_weighted && cell != nullptr) {
        master_usage.leakage
            = master_usage.count
              * libertyLeakage(cell->sceneCell(scene, sta::MinMax::max()));
      }
      vt_usage.leakage += master_usage.leakage;
    }
    vt_usage.vt_name = vt_name;
    usage.push_back(std::move(vt_usage));
  }
  // The map is in name order, which the stable sort keeps for the rest.
  std::ranges::stable_sort(usage, {}, [&](const VTUsage& vt_usage) {
    return std::pair(std::ranges::find(vt_order, vt_usage.vt_name),
                     vt_usage.vt_name == "-");
  });
  return usage;
}

void Resizer::reportVTUsage(odb::dbModule* module,
                            const std::vector<std::string>& vt_order,
                            const bool activity_weighted,
                            const bool verbose)
{
  const std::vector<VTUsage> usage
      = vtUsage(module, vt_order, activity_weighted);
  for (const std::string& vt_name : vt_order) {
    if (std::ranges::find(usage, vt_name, &VTUsage::vt_name) == usage.end()) {
      logger_->warn(
          RSZ, 3281, "No cells of VT type {} from -vt_order.", vt_name);
    }
  }
  odb::dbBlock* block = module->getOwner();
  const std::string title = "VT type report:";

  int total_count = 0;
  int64_t total_area = 0;
  double total_leakage = 0;
  size_t name_width = title.size();
  for (const VTUsage& vt_usage : usage) {
    total_count += vt_usage.count;
    total_area += vt_usage.area;
    total_leakage += vt_usage.leakage;
    name_width = std::max(name_width, vt_usage.vt_name.size() + 2);
    if (verbose) {
      for (const auto& [master, master_usage] : vt_usage.masters) {
        name_width = std::max(name_width, master->getName().size() + 4);
      }
    }
  }

  auto percent = [](const double part, const double total) {
    return total > 0 ? 100.0 * part / total : 0.0;
  };
  auto report_row = [&](const std::string& indent,
                        const std::string& name,
                        const int count,
                        const int64_t area,
                        const double leak) {
    logger_->report(
        "{}{:<{}} {:>8} {:>7.2f}% {:>12.2f} {:>7.2f}% {:>12.3e} {:>7.2f}%",
        indent,
        name,
        name_width - indent.size(),
        count,
        percent(count, total_count),
        block->dbuAreaToMicrons(area),
        percent(area, total_area),
        leak,
        percent(leak, total_leakage));
  };

  if (block->getTopModule() != module) {
    logger_->report("VT type report for {} ({})",
                    module->getModInst()->getHierarchicalName(),
                    module->getName());
  }
  logger_->report("{:<{}} {:>8} {:>8} {:>12} {:>8} {:>12} {:>8}",
                  title,
                  name_width,
                  "Count",
                  "Count%",
                  "Area",
                  "Area%",
                  "Leakage(W)",
                  "Leak%");
  for (const VTUsage& vt_usage : usage) {
    report_row("  ",
               vt_usage.vt_name,
               vt_usage.count,
               vt_usage.area,
               vt_usage.leakage);
    if (verbose) {
      for (const auto& [master, master_usage] : vt_usage.masters) {
        report_row("    ",
                   master->getName(),
                   master_usage.count,
                   master_usage.count * master->getArea(),
                   master_usage.leakage);
      }
    }
  }
  report_row("  ", "Total", total_count, total_area, total_leakage);
}

void Resizer::reportDelayEstimatorAccuracy(sta::Instance* inst,
                                           sta::LibertyCell* replacement,
                                           const std::string& estimator,
                                           const int delay_levels)
{
  DelayModelReporter reporter(*this);
  reporter.reportAccuracyForSizing(inst, replacement, estimator, delay_levels);
}

void Resizer::reportDelayEstimatorAccuracyForRebufferTree(
    sta::Instance* inst,
    sta::Pin* driver_pin,
    const int delay_levels)
{
  DelayModelReporter reporter(*this);
  reporter.reportAccuracyForRebufferTree(inst, driver_pin, delay_levels);
}

bool Resizer::isValidDelayEstimatorName(const std::string& name)
{
  return DelayModelReporter::parseEstimatorKind(name).has_value();
}

std::string Resizer::delayEstimatorNames()
{
  std::string joined;
  for (const std::string_view& name :
       DelayModelReporter::knownEstimatorNames()) {
    if (!joined.empty()) {
      joined += ", ";
    }
    joined += std::string(name);
  }
  return joined;
}

void Resizer::getBufferList(sta::LibertyCellSeq& buffer_list)
{
  if (!lib_data_) {
    lib_data_ = std::make_unique<LibraryAnalysisData>();
  } else {
    lib_data_->vt_leakage_by_category.clear();
    lib_data_->cells_by_footprint.clear();
    lib_data_->cells_by_site.clear();
    lib_data_->sorted_vt_categories.clear();
  }

  // Identified VT categories of the buffers, dont_use ones included
  std::set<VTCategory> vt_categories_with_dont_use;
  sta::LibertyLibraryIterator* lib_iter = network_->libertyLibraryIterator();
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    for (sta::LibertyCell* buffer : *lib->buffers()) {
      // Clock buffers are reserved for the clock network.
      if (getBufferUse(buffer) == BufferUse::CLOCK) {
        continue;
      }
      if (!buffer->alwaysOn() && !buffer->isIsolationCell()
          && !buffer->isLevelShifter() && isLinkCell(buffer)) {
        odb::dbMaster* master = db_network_->staToDb(buffer);
        if (!master) {
          continue;
        }
        // A buffer without an identified VT forms no VT category.
        const VTCategory vt_category = cellVTType(master);
        if (vt_category.isClassified()) {
          vt_categories_with_dont_use.insert(vt_category);
        }
        if (dontUse(buffer)) {
          continue;
        }

        // Track site distribution
        lib_data_->cells_by_site[master->getSite()]++;

        // Track cell footprint distribution
        if (!buffer->footprint().empty()) {
          lib_data_->cells_by_footprint[buffer->footprint()]++;
        }

        // Track VT category leakage data
        if (vt_category.isClassified()) {
          // Get or create VT leakage stats for this category
          VTLeakageStats& vt_stats
              = lib_data_->vt_leakage_by_category[vt_category];
          vt_stats.add_cell_leakage(cellLeakage(buffer));
        }

        buffer_list.emplace_back(buffer);
      }
    }
  }
  delete lib_iter;
  lib_data_->vt_category_count_with_dont_use
      = static_cast<int>(vt_categories_with_dont_use.size());

  if (!buffer_list.empty()) {
    // Sort buffer list by VT type, then by drive resistance
    sort(buffer_list,
         [this](const sta::LibertyCell* buffer1,
                const sta::LibertyCell* buffer2) {
           odb::dbMaster* master1 = db_network_->staToDb(buffer1);
           odb::dbMaster* master2 = db_network_->staToDb(buffer2);
           auto vt_type1 = cellVTType(master1);
           auto vt_type2 = cellVTType(master2);
           if (vt_type1 != vt_type2) {
             return vt_type1 < vt_type2;
           }
           return bufferDriveResistance(buffer1)
                  < bufferDriveResistance(buffer2);
         });

    // Sort VT categories by average leakage
    lib_data_->sort_vt_categories();
  } else {
    classifyVtCategoriesFromLogicCells(vt_categories_with_dont_use);
  }
}

void Resizer::classifyVtCategoriesFromLogicCells(
    std::set<VTCategory>& vt_categories_with_dont_use)
{
  // On buffer-restricted libraries (all buffers dont_use), classify usable
  // VT categories from non-dont_use combinational core cells so VT swaps on
  // logic cells remain available.
  std::unique_ptr<sta::LibertyLibraryIterator> cell_lib_iter(
      network_->libertyLibraryIterator());
  while (cell_lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = cell_lib_iter->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* cell = cell_iter.next();
      if (cell->isBuffer() || cell->isSequential() || cell->alwaysOn()
          || cell->isIsolationCell() || cell->isLevelShifter()
          || !isLinkCell(cell)) {
        continue;
      }
      odb::dbMaster* master = db_network_->staToDb(cell);
      if (master == nullptr || master->getType() != odb::dbMasterType::CORE) {
        continue;
      }
      const VTCategory vt_category = cellVTType(master);
      if (!vt_category.isClassified()) {
        continue;
      }
      vt_categories_with_dont_use.insert(vt_category);
      if (dontUse(cell)) {
        continue;
      }
      lib_data_->vt_leakage_by_category[vt_category].add_cell_leakage(
          cellLeakage(cell));
    }
  }
  lib_data_->vt_category_count_with_dont_use
      = static_cast<int>(vt_categories_with_dont_use.size());
  if (!lib_data_->vt_leakage_by_category.empty()) {
    lib_data_->sort_vt_categories();
  }
}

// Filter equivalent cells based on the following liberty attributes:
// - Footprint (Optional - Honored if enforced by user): Cells with the
//   same footprint have the same layout boundary.
// - User Function Class (Optional - Honored if found): Cells with the
//   same user_function_class are electrically compatible.
// - DontUse: Cells that are marked dont-use are not considered for
//   replacement.
// - Link Cell: Only link cells are considered for replacement.
// This function is cached for performance and reset if more cells are read.
sta::LibertyCellSeq Resizer::getFastBufferSizes(
    sta::LibertyCell* source_cell) const
{
  if (source_cell == nullptr || !source_cell->isBuffer()
      || !buffer_fast_sizes_.contains(source_cell)) {
    return {};
  }

  sta::LibertyCellSeq buffer_sizes;
  buffer_sizes.reserve(buffer_fast_sizes_.size());
  for (sta::LibertyCell* buffer : buffer_fast_sizes_) {
    buffer_sizes.push_back(buffer);
  }
  std::ranges::sort(
      buffer_sizes,
      [](const sta::LibertyCell* cell1, const sta::LibertyCell* cell2) {
        if (cell1->area() != cell2->area()) {
          return cell1->area() < cell2->area();
        }
        return cell1->id() < cell2->id();
      });
  return buffer_sizes;
}

sta::LibertyCellSeq Resizer::getSwappableCells(sta::LibertyCell* source_cell)
{
  return findSwappableCells(source_cell).cells;
}

sta::LibertyCellSeq Resizer::getSwappableCellsAnyLeakage(
    sta::LibertyCell* source_cell)
{
  return findSwappableCells(source_cell).any_leakage;
}

const Resizer::SwappableCells& Resizer::findSwappableCells(
    sta::LibertyCell* source_cell)
{
  auto cached = swappable_cells_cache_.find(source_cell);
  if (cached != swappable_cells_cache_.end()) {
    return cached->second;
  }
  SwappableCells& result = swappable_cells_cache_[source_cell];

  dbMaster* master = db_network_->staToDb(source_cell);
  if (master == nullptr || !master->isCore()) {
    return result;
  }

  // An instance of a dont_use cell is left alone rather than sized.  Its
  // target load is not in target_load_map_, which findTargetLoads builds
  // without dont_use cells, so it has no usable baseline to size against.
  if (dontUse(source_cell)) {
    result.cells = {source_cell};
    result.any_leakage = {source_cell};
    return result;
  }

  sta::LibertyCellSeq& swappable_cells = result.cells;
  sta::LibertyCellSeq* equiv_cells = equivCells(source_cell);

  if (equiv_cells) {
    int64_t source_cell_area = master->getArea();
    std::optional<float> source_cell_leakage;
    if (sizing_leakage_limit_) {
      source_cell_leakage = cellLeakage(source_cell);
    }
    // Smallest larger cell that passes every restriction except the leakage
    // limit, and its position in swappable_cells to preserve the equivalent
    // cell order.
    sta::LibertyCell* next_larger = nullptr;
    int64_t next_larger_area = 0;
    size_t next_larger_pos = 0;
    bool has_larger_cell = false;
    for (sta::LibertyCell* equiv_cell : *equiv_cells) {
      if (dontUse(equiv_cell) || !isLinkCell(equiv_cell)) {
        continue;
      }

      dbMaster* equiv_cell_master = db_network_->staToDb(equiv_cell);
      if (!equiv_cell_master) {
        continue;
      }

      if (sizing_area_limit_.has_value() && (source_cell_area != 0)
          && (equiv_cell_master->getArea()
                  / static_cast<double>(source_cell_area)
              > sizing_area_limit_.value())) {
        continue;
      }

      bool exceeds_leakage_limit = false;
      if (sizing_leakage_limit_ && source_cell_leakage) {
        std::optional<float> equiv_cell_leakage = cellLeakage(equiv_cell);
        exceeds_leakage_limit = equiv_cell_leakage
                                && (*equiv_cell_leakage / *source_cell_leakage
                                    > sizing_leakage_limit_.value());
      }

      if (sizing_keep_site_) {
        if (master->getSite() != equiv_cell_master->getSite()) {
          continue;
        }
      }

      if (sizing_keep_vt_) {
        if (cellVTType(master).vt_index
            != cellVTType(equiv_cell_master).vt_index) {
          continue;
        }
      }

      // Keep data and clock buffers disjoint during gate sizing.
      if (source_cell->isBuffer() && equiv_cell->isBuffer()
          && getBufferUse(source_cell) != getBufferUse(equiv_cell)) {
        continue;
      }

      if (match_cell_footprint_) {
        const bool footprints_match
            = source_cell->footprint() == equiv_cell->footprint();
        if (!footprints_match) {
          continue;
        }
      }

      if (!source_cell->userFunctionClass().empty()) {
        const bool user_function_classes_match
            = source_cell->userFunctionClass()
              == equiv_cell->userFunctionClass();
        if (!user_function_classes_match) {
          continue;
        }
      }

      result.any_leakage.push_back(equiv_cell);
      const int64_t equiv_cell_area = equiv_cell_master->getArea();
      if (exceeds_leakage_limit) {
        if (equiv_cell_area > source_cell_area
            && (next_larger == nullptr || equiv_cell_area < next_larger_area)) {
          next_larger = equiv_cell;
          next_larger_area = equiv_cell_area;
          next_larger_pos = swappable_cells.size();
        }
        continue;
      }

      has_larger_cell |= equiv_cell_area > source_cell_area;
      swappable_cells.push_back(equiv_cell);
    }

    // The leakage limit is relative to the source cell, so a cell with
    // unusually low leakage can lose every larger size and become impossible
    // to upsize.  Keep the smallest larger cell in that case so there is
    // always at least one upsizing step.
    if (!has_larger_cell && next_larger != nullptr) {
      swappable_cells.insert(swappable_cells.begin() + next_larger_pos,
                             next_larger);
    }
  } else {
    swappable_cells.push_back(source_cell);
    result.any_leakage.push_back(source_cell);
  }
  return result;
}

static size_t getCommonLength(const std::string& string1,
                              const std::string& string2)
{
  size_t common_len = 0;
  size_t len_limit = std::min(string1.length(), string2.length());

  while (common_len < len_limit && string1[common_len] == string2[common_len]) {
    common_len++;
  }

  return common_len;
}

// Get VT swappable cells including the source cell itself
// If there are multiple cells in a VT category,
// keep only one cell that most closely matches the source cell name
sta::LibertyCellSeq Resizer::getVTEquivCells(sta::LibertyCell* source_cell)
{
  auto cache_it = vt_equiv_cells_cache_.find(source_cell);
  if (cache_it != vt_equiv_cells_cache_.end()) {
    return cache_it->second;
  }

  if (!lib_data_) {
    sta::LibertyCellSeq buffer_list;
    getBufferList(buffer_list);
    // We just need library data
    (void) buffer_list;
  }

  // A dont_use cell keeps its equivalents in the one usable VT so that a VT
  // swap can move it there (e.g. a latch mapped to a slower VT in a flow
  // that uses only the fastest VT).
  if (lib_data_->sorted_vt_categories.size() < 2 && !dontUse(source_cell)) {
    vt_equiv_cells_cache_[source_cell] = sta::LibertyCellSeq();
    return vt_equiv_cells_cache_[source_cell];
  }

  sta::LibertyCellSeq* equiv_cells = equivCells(source_cell);
  dbMaster* source_cell_master = db_network_->staToDb(source_cell);
  if (equiv_cells == nullptr || source_cell_master == nullptr) {
    vt_equiv_cells_cache_[source_cell] = sta::LibertyCellSeq();
    return vt_equiv_cells_cache_[source_cell];
  }

  // A cell without an identified VT has no VT to swap from.
  if (!cellVTType(source_cell_master).isClassified()) {
    vt_equiv_cells_cache_[source_cell] = sta::LibertyCellSeq();
    return vt_equiv_cells_cache_[source_cell];
  }

  sta::LibertyCellSeq vt_equiv_cells;
  int64_t source_cell_area = source_cell_master->getArea();

  // VT equiv cell should have the same area, footprint, site and function class
  // but different VT type
  for (sta::LibertyCell* equiv_cell : *equiv_cells) {
    if (equiv_cell == source_cell) {
      vt_equiv_cells.emplace_back(equiv_cell);
      continue;
    }

    if (dontUse(equiv_cell) || !isLinkCell(equiv_cell)) {
      continue;
    }

    dbMaster* equiv_cell_master = db_network_->staToDb(equiv_cell);
    if (!equiv_cell_master) {
      continue;
    }

    // A cell without an identified VT is no VT alternative.
    if (!cellVTType(equiv_cell_master).isClassified()) {
      continue;
    }

    if (cellVTType(equiv_cell_master) == cellVTType(source_cell_master)) {
      continue;
    }

    if (!sta::fuzzyEqual(equiv_cell_master->getArea(), source_cell_area)) {
      continue;
    }

    if (equiv_cell_master->getSite() != source_cell_master->getSite()) {
      continue;
    }

    if (source_cell->footprint() != equiv_cell->footprint()) {
      continue;
    }

    if (source_cell->userFunctionClass() != equiv_cell->userFunctionClass()) {
      continue;
    }

    vt_equiv_cells.emplace_back(equiv_cell);
  }

  // Group by VT category (and ascending leakage within each category) so that
  // same-VT cells are contiguous during adjacent deduplication.
  std::ranges::stable_sort(
      vt_equiv_cells, [this](sta::LibertyCell* cell1, sta::LibertyCell* cell2) {
        dbMaster* master1 = db_network_->staToDb(cell1);
        dbMaster* master2 = db_network_->staToDb(cell2);
        if ((master1 == nullptr) != (master2 == nullptr)) {
          return master1 == nullptr;
        }
        if (master1 && master2) {
          const VTCategory vt1 = cellVTType(master1);
          const VTCategory vt2 = cellVTType(master2);
          if (vt1 != vt2) {
            return vt1 < vt2;
          }
        }
        std::optional<float> leak1 = this->cellLeakage(cell1);
        std::optional<float> leak2 = this->cellLeakage(cell2);
        // Treat missing leakage as 0
        return leak1.value_or(0.0) < leak2.value_or(0.0);
      });

  // Pick only one cell from each VT category
  const std::string source_name = source_cell->name();
  for (auto it = vt_equiv_cells.begin(); it != vt_equiv_cells.end();) {
    if (std::next(it) != vt_equiv_cells.end()) {
      sta::LibertyCell* curr_cell = *it;
      sta::LibertyCell* next_cell = *std::next(it);
      dbMaster* curr_master = db_network_->staToDb(curr_cell);
      dbMaster* next_master = db_network_->staToDb(next_cell);
      if (curr_master && next_master
          && (cellVTType(curr_master) == cellVTType(next_master))) {
        const std::string curr_name = curr_cell->name();
        const std::string next_name = next_cell->name();
        size_t curr_common_len = getCommonLength(curr_name, source_name);
        size_t next_common_len = getCommonLength(next_name, source_name);
        if (curr_common_len > next_common_len) {
          vt_equiv_cells.erase(std::next(it));
        } else {
          it = vt_equiv_cells.erase(it);
        }
      } else {
        ++it;
      }
    } else {
      ++it;
    }
  }

  // Sort the deduplicated list in ascending order of leakage
  std::ranges::stable_sort(
      vt_equiv_cells, [this](sta::LibertyCell* cell1, sta::LibertyCell* cell2) {
        std::optional<float> leak1 = this->cellLeakage(cell1);
        std::optional<float> leak2 = this->cellLeakage(cell2);
        return leak1.value_or(0.0) < leak2.value_or(0.0);
      });

  // Ties break by source_cell's name prefix, and only source_cell is kept in
  // its own VT. Do not share this cache entry with other cells.
  auto [it, _]
      = vt_equiv_cells_cache_.emplace(source_cell, std::move(vt_equiv_cells));
  return it->second;
}

void Resizer::checkLibertyForAllCorners()
{
  for (sta::Scene* corner : sta_->scenes()) {
    int lib_ap_index = corner->libertyIndex(max_);
    sta::LibertyLibraryIterator* lib_iter = network_->libertyLibraryIterator();
    while (lib_iter->hasNext()) {
      sta::LibertyLibrary* lib = lib_iter->next();
      sta::LibertyCellIterator cell_iter(lib);
      while (cell_iter.hasNext()) {
        sta::LibertyCell* cell = cell_iter.next();
        if (isLinkCell(cell) && !dontUse(cell)) {
          sta::LibertyCell* corner_cell = cell->sceneCell(lib_ap_index);
          if (!corner_cell) {
            logger_->warn(RSZ,
                          96,
                          "Cell {} is missing in {} and will be set dont-use",
                          cell->name(),
                          corner->name());
            setDontUse(cell, true);
            continue;
          }
        }
      }
    }
    delete lib_iter;
  }
}

// Bucket key, same shape as the port term of sta::hashCell.  Equivalent cells
// always share a key because sta::equivCellPorts requires matching port names
// and directions.  Unrelated cells may too; sta::equivCells separates them.
static unsigned equivCellKey(const sta::LibertyCell* cell)
{
  unsigned key = 0;
  sta::LibertyCellPortIterator port_iter(cell);
  while (port_iter.hasNext()) {
    const sta::LibertyPort* port = port_iter.next();
    key += sta::hashString(port->name()) * 3 + port->direction()->index() * 5;
  }
  return key;
}

// Group the link cells into equivalence classes.
//
// Not sta::Sta::makeEquivCells, which skips cells with the liberty dont_use
// attribute.  Liberty dont_use only seeds dont_use_ (copyDontUseFromLiberty);
// unset_dont_use clears dont_use_ but not liberty, and those cells must stay
// sizing candidates.  So nothing is filtered here; callers apply dont_use_.
void Resizer::makeEquivCells()
{
  if (equiv_cells_made_) {
    return;
  }
  clearEquivCells();

  std::unordered_map<unsigned, sta::LibertyCellSeq> buckets;
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      network_->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* cell = cell_iter.next();
      // Only link cells can be swapped in; the other corners' copies would
      // multiply every class by the corner count.
      if (isLinkCell(cell)) {
        buckets[equivCellKey(cell)].emplace_back(cell);
      }
    }
  }

  for (sta::LibertyCellSeq& cells : std::views::values(buckets)) {
    // One member per class is enough to compare against, sta::equivCells
    // being transitive.
    std::vector<sta::LibertyCellSeq> classes;
    for (sta::LibertyCell* cell : cells) {
      auto equivs = std::ranges::find_if(
          classes, [cell](const sta::LibertyCellSeq& members) {
            return sta::equivCells(members.front(), cell);
          });
      if (equivs == classes.end()) {
        classes.emplace_back(1, cell);
      } else {
        equivs->emplace_back(cell);
      }
    }

    for (sta::LibertyCellSeq& members : classes) {
      // Cells with no equivalents stay out of equiv_cells_.
      if (members.size() < 2) {
        continue;
      }
      // Callers rely on decreasing drive resistance.
      std::ranges::stable_sort(
          members,
          [this](const sta::LibertyCell* cell1, const sta::LibertyCell* cell2) {
            return cellDriveResistance(cell1) > cellDriveResistance(cell2);
          });
      sta::LibertyCellSeq& equivs
          = equiv_cell_groups_.emplace_back(std::move(members));
      for (sta::LibertyCell* cell : equivs) {
        equiv_cells_[cell] = &equivs;
      }
    }
  }

  equiv_cells_made_ = true;
}

// Cells equivalent to cell, sorted in decreasing drive resistance, or nullptr
// if the cell has no equivalents.  The build is lazy, so the first call must
// be on the main thread; that is why resizePreamble and balanceRowUsage call
// makeEquivCells up front.
sta::LibertyCellSeq* Resizer::equivCells(sta::LibertyCell* cell)
{
  makeEquivCells();
  return sta::findKey(equiv_cells_, cell);
}

void Resizer::clearEquivCells()
{
  equiv_cells_.clear();
  equiv_cell_groups_.clear();
  equiv_cells_made_ = false;
}

// When there are multiple VT layers, create a composite name
// by removing conflicting characters.
static std::string mergeVTLayerNames(const std::string& new_name,
                                     const std::string& curr_name)
{
  std::string merged;
  size_t len = std::max(new_name.size(), curr_name.size());

  for (size_t i = 0; i < len; ++i) {
    char c1 = (i < new_name.size()) ? new_name[i] : '\0';
    char c2 = (i < curr_name.size()) ? curr_name[i] : '\0';

    if (c1 == c2) {
      merged.push_back(c1);  // Same character, keep it
    } else if (c1 == '\0') {
      merged.push_back(c2);  // Only c2 exists, add it
    } else if (c2 == '\0') {
      merged.push_back(c1);  // Only c1 exists, add it
    }
    // If c1 and c2 are different, we do not add anything
  }

  // If there is no overlap between names, append the names
  if (merged.empty()) {
    merged = new_name + curr_name;
  }
  return merged;
}

// Make new composite VT type name more compact by stripping out VT
// and trailing underscore
// LVT => L (no VT)
// VTL_ => L (no VT, no trailing underscore)
static void compressVTLayerName(std::string& name)
{
  if (name.empty()) {
    return;
  }

  // Strip out VT from name
  size_t pos;
  while ((pos = name.find("VT")) != std::string::npos) {
    name.erase(pos, 2);
  }

  // Strip out trailing underscore
  if (!name.empty() && name.back() == '_') {
    name.pop_back();
  }
}

// VT layers are typically in LEF obstruction section.
// To categorize cell VT type, hash all obstruction VT layers.
// Cells beloning to the same VT category should have identical layer
// composition, resulting in the same hash value.  VT type is 0 if there are
// no OBS VT layers.
VTCategory Resizer::cellVTType(dbMaster* master)
{
  // Check if VT type is already computed
  auto it = vt_map_.find(master);
  if (it != vt_map_.end()) {
    return it->second;
  }

  dbSet<dbBox> obs = master->getObstructions();
  if (obs.empty()) {
    VTCategory vt_cat{
        .vt_index = VTCategory::kUnclassifiedVtIndex,
        .vt_name = "-",
    };
    auto [new_it, _] = vt_map_.emplace(master, vt_cat);
    return new_it->second;
  }

  std::unordered_set<std::string> unique_layers;  // count each layer only once
  std::vector<std::string> layer_names;
  std::string new_layer_name;
  for (dbBox* bbox : obs) {
    odb::dbTechLayer* layer = bbox->getTechLayer();
    if (layer == nullptr || layer->getType() != odb::dbTechLayerType::IMPLANT) {
      continue;
    }

    std::string curr_layer_name = layer->getName();
    if (unique_layers.insert(curr_layer_name).second) {
      layer_names.emplace_back(curr_layer_name);
    }
  }

  // Sort to make hash order-independent
  std::ranges::sort(layer_names);

  // Now hash in sorted order
  size_t hash1 = 0;
  for (const auto& name : layer_names) {
    debugPrint(logger_,
               RSZ,
               "equiv",
               1,
               "{} has OBS implant layer {}",
               master->getName(),
               name);
    size_t hash2 = boost::hash<std::string>()(name);
    boost::hash_combine(hash1, hash2);
    new_layer_name = mergeVTLayerNames(new_layer_name, name);
  }

  if (hash1 == 0) {
    VTCategory vt_cat{
        .vt_index = VTCategory::kUnclassifiedVtIndex,
        .vt_name = "-",
    };
    auto [new_it, _] = vt_map_.emplace(master, vt_cat);
    return new_it->second;
  }

  if (!vt_hash_map_.contains(hash1)) {
    int vt_id = vt_hash_map_.size() + 1;
    vt_hash_map_[hash1] = vt_id;
  }

  compressVTLayerName(new_layer_name);
  VTCategory vt_cat{.vt_index = vt_hash_map_[hash1],
                    .vt_name = std::move(new_layer_name)};
  const auto& [new_it, _] = vt_map_.emplace(master, std::move(vt_cat));
  debugPrint(logger_,
             RSZ,
             "equiv",
             1,
             "{} has VT type {} {}",
             master->getName(),
             vt_map_[master].vt_index,
             vt_map_[master].vt_name);
  return new_it->second;
}

int Resizer::resizeToTargetSlew(const sta::Pin* drvr_pin,
                                std::optional<float> load_cap_hint)
{
  sta::Instance* inst = network_->instance(drvr_pin);
  sta::LibertyCell* cell = network_->libertyCell(inst);
  if (!network_->isTopLevelPort(drvr_pin) && !dontTouch(inst) && !isFixed(inst)
      && cell && isLogicStdCell(inst)) {
    bool revisiting_inst = false;
    if (hasMultipleOutputs(inst)) {
      revisiting_inst = resized_multi_output_insts_.contains(inst);
      debugPrint(logger_,
                 RSZ,
                 "resize",
                 2,
                 "multiple outputs{}",
                 revisiting_inst ? " - revisit" : "");
      resized_multi_output_insts_.insert(inst);
    }
    // Hint skips ensureWireParasitic, which triggers an incremental
    // FastRoute per buffer in the repair_design.
    // Only applies under global-routing parasitics;
    // placement-based estimation is already cheap.
    float load_cap;
    if (load_cap_hint.has_value()
        && estimate_parasitics_->getParasiticsSrc()
               == est::ParasiticsSrc::kGlobalRouting) {
      load_cap = *load_cap_hint;
    } else {
      estimate_parasitics_->ensureWireParasitic(drvr_pin);
      load_cap = graph_delay_calc_->loadCap(drvr_pin, tgt_slew_corner_, max_);
    }
    if (load_cap > 0.0) {
      sta::LibertyCell* target_cell
          = findTargetCell(cell, load_cap, revisiting_inst);
      if (target_cell != cell) {
        debugPrint(logger_,
                   RSZ,
                   "resize",
                   2,
                   "{} {} -> {}",
                   sdc_network_->pathName(drvr_pin),
                   cell->name(),
                   target_cell->name());
        if (replaceCell(inst, target_cell, true) && !revisiting_inst) {
          return 1;
        }
      }
    }
  }
  return 0;
}

bool Resizer::getCin(const sta::LibertyCell* cell, float& cin)
{
  sta::LibertyCellPortIterator port_iter(cell);
  int nports = 0;
  cin = 0;
  while (port_iter.hasNext()) {
    const sta::LibertyPort* port = port_iter.next();
    if (port->direction() == sta::PortDirection::input()) {
      cin += port->capacitance();
      nports++;
    }
  }
  if (nports) {
    cin /= nports;
    return true;
  }
  return false;
}

int Resizer::resizeToCapRatio(const sta::Pin* drvr_pin, bool upsize_only)
{
  sta::Instance* inst = network_->instance(drvr_pin);
  sta::LibertyCell* cell = inst ? network_->libertyCell(inst) : nullptr;
  if (!network_->isTopLevelPort(drvr_pin) && inst && !dontTouch(inst)
      && !isFixed(inst) && cell && isLogicStdCell(inst)) {
    float cin, load_cap;
    estimate_parasitics_->ensureWireParasitic(drvr_pin);

    // Includes net parasitic capacitance.
    load_cap = graph_delay_calc_->loadCap(drvr_pin, tgt_slew_corner_, max_);
    if (load_cap > 0.0 && getCin(cell, cin)) {
      float cap_ratio
          = cell->isBuffer() ? buffer_sizing_cap_ratio_ : sizing_cap_ratio_;

      sta::LibertyCellSeq equiv_cells = getSwappableCells(cell);
      sta::LibertyCell *best = nullptr, *highest_cin_cell = nullptr;
      float highest_cin = 0;
      for (sta::LibertyCell* size : equiv_cells) {
        float size_cin;
        if ((!cell->isBuffer() || buffer_fast_sizes_.contains(size))
            && getCin(size, size_cin)) {
          if (load_cap < size_cin * cap_ratio) {
            if (upsize_only && size == cell) {
              // The current size of the cell fits the criteria, apply no
              // sizing
              return 0;
            }

            if (!best || size->area() < best->area()) {
              best = size;
            }
          }

          if (size_cin > highest_cin) {
            highest_cin = size_cin;
            highest_cin_cell = size;
          }
        }
      }

      if (best) {
        if (best != cell) {
          replaceCell(inst, best, true);
          return 1;
        }
      } else if (highest_cin_cell) {
        replaceCell(inst, highest_cin_cell, true);
        return 1;
      }
    }
  }
  return 0;
}

bool Resizer::isLogicStdCell(const sta::Instance* inst)
{
  return !db_network_->isTopInstance(inst)
         && db_network_->staToDb(inst)->getMaster()->getType()
                == odb::dbMasterType::CORE;
}

bool Resizer::isEditableLogicStdCell(const sta::Instance* inst)
{
  if (inst == nullptr || dontTouch(inst) || !isLogicStdCell(inst)) {
    return false;
  }

  sta::LibertyCell* current_cell = network_->libertyCell(inst);
  return current_cell != nullptr
         && db_network_->staToDb(current_cell) != nullptr;
}

bool Resizer::removeBufferIfPossible(sta::Instance* buffer,
                                     const bool honor_dont_touch_fixed)
{
  if (canRemoveBuffer(buffer, honor_dont_touch_fixed)) {
    return removeBuffer(buffer, honor_dont_touch_fixed);
  }
  return false;
}

bool Resizer::removeBufferKeepsOutputNet(sta::Instance* buffer) const
{
  sta::LibertyPort* input_port = nullptr;
  sta::LibertyPort* output_port = nullptr;
  network_->libertyCell(buffer)->bufferPorts(input_port, output_port);
  return bufferRemovalKeepsOutputNet(db_network_,
                                     db_network_->findPin(buffer, input_port),
                                     db_network_->findPin(buffer, output_port));
}

bool Resizer::hasSdcConstraintBlockingRemoval(sta::Instance* inst)
{
  sta::LibertyPort* input_port = nullptr;
  sta::LibertyPort* output_port = nullptr;
  network_->libertyCell(inst)->bufferPorts(input_port, output_port);
  sta::Pin* input_pin = db_network_->findPin(inst, input_port);
  sta::Pin* output_pin = db_network_->findPin(inst, output_port);
  sta::Net* removed_net
      = bufferRemovalKeepsOutputNet(db_network_, input_pin, output_pin)
            ? db_network_->net(input_pin)
            : db_network_->net(output_pin);

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  return sdc->isConstrained(input_pin) || sdc->isConstrained(output_pin)
         || (removed_net != nullptr && sdc->isConstrained(removed_net))
         || sdc->isConstrained(inst);
}

bool Resizer::canRemoveBuffer(sta::Instance* buffer,
                              const bool honor_dont_touch_fixed)
{
  if (buffer == nullptr) {
    return false;
  }

  sta::LibertyCell* lib_cell = network_->libertyCell(buffer);
  if (lib_cell == nullptr || !isLogicStdCell(buffer) || !lib_cell->isBuffer()) {
    return false;
  }

  sta::Pin* buffer_ip_pin = nullptr;
  sta::Pin* buffer_op_pin = nullptr;
  getBufferPins(buffer, buffer_ip_pin, buffer_op_pin);

  odb::dbInst* db_inst = db_network_->staToDb(buffer);
  if (db_inst == nullptr) {
    return false;
  }

  sta::LibertyPort* input_port = nullptr;
  sta::LibertyPort* output_port = nullptr;
  lib_cell->bufferPorts(input_port, output_port);
  sta::Pin* input_pin = db_network_->findPin(buffer, input_port);
  sta::Pin* output_pin = db_network_->findPin(buffer, output_port);
  // Inspect the same flat nets that removeBuffer() will merge.
  odb::dbNet* input_db_net = db_network_->flatNet(input_pin);
  odb::dbNet* output_db_net = db_network_->flatNet(output_pin);
  if (input_db_net == nullptr) {
    return false;
  }
  if (honor_dont_touch_fixed
      && (db_inst->isDoNotTouch() || db_inst->isFixed()
          || input_db_net->isDoNotTouch()
          || (output_db_net != nullptr && output_db_net->isDoNotTouch()))) {
    return false;
  }
  const bool keep_output_net
      = bufferRemovalKeepsOutputNet(db_network_, input_pin, output_pin);
  odb::dbNet* db_net_survivor = keep_output_net ? output_db_net : input_db_net;
  odb::dbNet* db_net_removed = keep_output_net ? input_db_net : output_db_net;

  if (hasSdcConstraintBlockingRemoval(buffer)) {
    return false;
  }

  // A disconnected output is removable: removeBuffer() destroys the
  // dangling buffer without merging nets. Do not reject that valid case.
  if (db_net_removed == nullptr) {
    return true;
  }
  if (honor_dont_touch_fixed) {
    return db_net_survivor->canMergeNet(db_net_removed);
  }
  // Explicit removal (remove_buffers <insts>) overrides protection on the
  // buffer and its two nets only. mergeNet() still reconnects every other
  // sink of the removed net, which OpenDB refuses for dont_touch instances,
  // so those must keep rejecting the removal.
  for (odb::dbITerm* iterm : db_net_removed->getITerms()) {
    odb::dbInst* inst = iterm->getInst();
    if (inst != db_inst && inst->isDoNotTouch()) {
      return false;
    }
  }
  return true;
}

namespace {

// Temporarily unprotects a buffer and its nets, then restores the survivor.
class BufferRemovalProtection
{
 public:
  BufferRemovalProtection(odb::dbInst* db_inst,
                          odb::dbNet* survivor,
                          odb::dbNet* removed)
      : survivor_(survivor), restore_survivor_(survivor->isDoNotTouch())
  {
    // Release the buffer's dont_touch for pin disconnect and deletion.
    // OpenDB does not enforce a fixed placement status on either operation,
    // so the placement status is left untouched.
    if (db_inst->isDoNotTouch()) {
      db_inst->setDoNotTouch(false);
    }
    // Restore the survivor on scope exit; the removed net, when present,
    // stays unprotected because mergeNet() destroys it.
    if (restore_survivor_) {
      survivor_->setDoNotTouch(false);
    }
    if (removed != nullptr && removed->isDoNotTouch()) {
      removed->setDoNotTouch(false);
    }
  }

  BufferRemovalProtection(const BufferRemovalProtection&) = delete;
  BufferRemovalProtection& operator=(const BufferRemovalProtection&) = delete;

  ~BufferRemovalProtection()
  {
    if (restore_survivor_) {
      survivor_->setDoNotTouch(true);
    }
  }

 private:
  odb::dbNet* survivor_;
  const bool restore_survivor_;
};

struct BufferRemovalNames
{
  std::optional<std::string> net_name;
  std::optional<std::string> modnet_name;
};

BufferRemovalNames chooseBufferRemovalNames(odb::dbNet* survivor,
                                            odb::dbNet* removed,
                                            odb::dbModNet* survivor_modnet,
                                            odb::dbModNet* removed_modnet)
{
  BufferRemovalNames names;
  if (!survivor->isDeeperThan(removed)) {
    return names;
  }

  const bool preserve_port_name
      = survivor_modnet != nullptr && survivor_modnet->isConnectedToInputPort();
  if (!preserve_port_name) {
    // Normally both names follow the shallower removed net.
    names.net_name = removed->getName();
    if (removed_modnet != nullptr) {
      names.modnet_name = removed_modnet->getName();
    }
  } else {
    // Keep input/inout port names so write_verilog retains required
    // feedthrough assigns. Use the shallower flat name only if it remains
    // represented after the ModNet merge.
    const bool shallower_name_survives
        = removed_modnet == nullptr
          || removed_modnet->getHierarchicalName() != removed->getName();
    if (shallower_name_survives) {
      names.net_name = removed->getName();
    }
  }
  return names;
}

odb::dbModNet* mergeBufferModNets(odb::dbModNet* survivor_modnet,
                                  odb::dbModNet* removed_modnet,
                                  odb::dbNet* db_survivor,
                                  odb::dbNet* db_removed,
                                  BufferRemovalNames& names)
{
  if (survivor_modnet != nullptr && removed_modnet != nullptr) {
    survivor_modnet->mergeModNet(removed_modnet);
  } else if (survivor_modnet != nullptr) {
    survivor_modnet->connectTermsOf(db_removed);
  } else if (removed_modnet != nullptr) {
    survivor_modnet = removed_modnet;
    survivor_modnet->connectTermsOf(db_survivor);
    names.modnet_name
        = db_survivor->getBlock()->getBaseName(db_survivor->getName().c_str());
  }
  return survivor_modnet;
}

}  // namespace

bool Resizer::removeBuffer(sta::Instance* buffer,
                           const bool honor_dont_touch_fixed)
{
  if (buffer == nullptr) {
    return false;
  }

  sta::LibertyCell* lib_cell = network_->libertyCell(buffer);
  debugPrint(logger_,
             utl::RSZ,
             "repair_setup",
             3,
             "remove_buffer {} ({})",
             network_->pathName(buffer),
             lib_cell->name());

  sta::LibertyPort* input_port = nullptr;
  sta::LibertyPort* output_port = nullptr;
  lib_cell->bufferPorts(input_port, output_port);

  sta::Pin* input_pin = db_network_->findPin(buffer, input_port);
  sta::Pin* output_pin = db_network_->findPin(buffer, output_port);
  odb::dbNet* input_db_net = db_network_->flatNet(input_pin);
  odb::dbNet* output_db_net = db_network_->flatNet(output_pin);

  if (input_db_net == nullptr) {
    logger_->warn(RSZ,
                  168,
                  "The input pin of buffer '{}' is undriven. Do not remove "
                  "the buffer.",
                  network_->pathName(buffer));
    return false;
  }

  odb::dbInst* db_inst = db_network_->staToDb(buffer);
  // Both paths below delete the buffer, so its area leaves the tracked area
  // that overMaxArea() reads.
  designAreaIncr(-area(db_inst->getMaster()));
  if (output_db_net == nullptr) {
    std::optional<BufferRemovalProtection> protection;
    if (!honor_dont_touch_fixed) {
      protection.emplace(db_inst, input_db_net, nullptr);
    }
    odb::dbInst::destroy(db_inst);
    return true;
  }

  sta::Net* input_net = db_network_->dbToSta(input_db_net);
  sta::Net* output_net = db_network_->dbToSta(output_db_net);
  sta::Net* survivor = input_net;
  sta::Net* removed_net = output_net;
  odb::dbModNet* output_modnet = db_network_->hierNet(output_pin);
  odb::dbModNet* input_modnet = db_network_->hierNet(input_pin);
  odb::dbModNet* survivor_modnet = input_modnet;
  odb::dbModNet* removed_modnet = output_modnet;
  // Preserve the input ModNet on feedthrough removal so write_verilog can
  // emit the assign between distinct port and net names.
  if (bufferRemovalKeepsOutputNet(db_network_, input_pin, output_pin)) {
    survivor = output_net;
    removed_net = input_net;
    survivor_modnet = output_modnet;
    removed_modnet = input_modnet;
  }

  debugPrint(logger_,
             utl::RSZ,
             "remove_buffer",
             1,
             "remove_buffer {} (input net) - {} ({}) - {} (output net)",
             db_network_->name(input_net),
             network_->pathName(buffer),
             lib_cell->name(),
             db_network_->name(output_net));

  odb::dbNet* db_survivor = db_network_->staToDb(survivor);
  odb::dbNet* db_removed = db_network_->staToDb(removed_net);
  BufferRemovalNames names = chooseBufferRemovalNames(
      db_survivor, db_removed, survivor_modnet, removed_modnet);
  std::optional<BufferRemovalProtection> protection;
  if (!honor_dont_touch_fixed) {
    protection.emplace(db_inst, db_survivor, db_removed);
  }

  sta_->disconnectPin(input_pin);
  sta_->disconnectPin(output_pin);
  survivor_modnet = mergeBufferModNets(
      survivor_modnet, removed_modnet, db_survivor, db_removed, names);

  db_survivor->mergeNet(db_removed);
  sta_->deleteInstance(buffer);

  if (names.net_name.has_value()) {
    db_survivor->rename(names.net_name->c_str());
  }
  if (survivor_modnet != nullptr && names.modnet_name.has_value()) {
    survivor_modnet->rename(names.modnet_name->c_str());
  }

  invalidateVertexOrdering();
  return true;
}

sta::LibertyCell* Resizer::findTargetCell(sta::LibertyCell* cell,
                                          float load_cap,
                                          bool revisiting_inst)
{
  sta::LibertyCell* best_cell = cell;
  sta::LibertyCellSeq swappable_cells = getSwappableCells(cell);
  if (!swappable_cells.empty()) {
    bool is_buf_inv = cell->isBuffer() || cell->isInverter();
    float target_load = (*target_load_map_)[cell];
    float best_load = target_load;
    float best_dist = targetLoadDist(load_cap, target_load);
    float best_delay = is_buf_inv
                           ? bufferDelay(cell, load_cap, tgt_slew_corner_, max_)
                           : 0.0;
    debugPrint(logger_,
               RSZ,
               "resize",
               3,
               "{} load cap {} dist={:.2e} delay={}",
               cell->name(),
               units_->capacitanceUnit()->asString(load_cap),
               best_dist,
               delayAsString(best_delay, 3, sta_));
    for (sta::LibertyCell* target_cell : swappable_cells) {
      float target_load = (*target_load_map_)[target_cell];
      float delay = 0.0;
      if (is_buf_inv) {
        delay = bufferDelay(target_cell, load_cap, tgt_slew_corner_, max_);
      }
      float dist = targetLoadDist(load_cap, target_load);
      debugPrint(logger_,
                 RSZ,
                 "resize",
                 3,
                 " {} dist={:.2e} delay={}",
                 target_cell->name(),
                 dist,
                 delayAsString(delay, 3, sta_));
      if (is_buf_inv
              // Library may have "delay" buffers/inverters that are
              // functionally buffers/inverters but have additional
              // intrinsic delay. Accept worse target load matching if
              // delay is reduced to avoid using them.
              ? ((delay < best_delay && dist < best_dist * 1.1)
                 || (dist < best_dist && delay < best_delay * 1.1))
              : dist < best_dist
                    // If the instance has multiple outputs (generally a
                    // register Q/QN) only allow upsizing after the first pin
                    // is visited.
                    && (!revisiting_inst || target_load > best_load)) {
        best_cell = target_cell;
        best_dist = dist;
        best_load = target_load;
        best_delay = delay;
      }
    }
  }
  return best_cell;
}

// Replace LEF with LEF so ports stay aligned in instance.
bool Resizer::replaceCell(sta::Instance* inst,
                          const sta::LibertyCell* replacement,
                          const bool journal)
{
  const char* replacement_name = replacement->name().c_str();
  dbMaster* replacement_master = db_->findMaster(replacement_name);

  if (replacement_master) {
    dbInst* dinst = db_network_->staToDb(inst);
    dbMaster* master = dinst->getMaster();
    designAreaIncr(-area(master));
    sta::Cell* replacement_cell1 = db_network_->dbToSta(replacement_master);
    sta_->replaceCell(inst, replacement_cell1);
    designAreaIncr(area(replacement_master));

    // Legalize the position of the instance in case it leaves the die
    if (shouldLegalize()) {
      opendp_->legalCellPos(db_network_->staToDb(inst));
    }
    return true;
  }
  return false;
}

bool Resizer::hasMultipleOutputs(const sta::Instance* inst)
{
  int output_count = 0;
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network_->pinIterator(inst));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    if (network_->direction(pin)->isAnyOutput() && network_->net(pin)) {
      output_count++;
      if (output_count > 1) {
        return true;
      }
    }
  }
  return false;
}

////////////////////////////////////////////////////////////////

// API for timing driven placement.

void Resizer::resizeSlackPreamble()
{
  resizePreamble();
  // Save max_wire_length for multiple repairDesign calls.
  max_wire_length_ = findMaxWireLength1();
}

// Run repair_design to repair long wires and max slew, capacitance and fanout
// violations. Find the slacks, and then undo all changes to the netlist.
void Resizer::findResizeSlacks(
    bool run_journal_restore,
    bool run_repair_timing,
    float repair_tns_end_percent,
    const std::function<bool(const odb::dbNet*)>& placed_net)
{
  initBlock();

  // Restores the caller's predicate on every exit, including errors.
  struct PlacedNetGuard
  {
    Resizer* resizer;
    std::function<bool(const odb::dbNet*)> previous;
    ~PlacedNetGuard() { resizer->placed_net_ = std::move(previous); }
  } placed_net_guard{this, std::exchange(placed_net_, placed_net)};

  est::ParasiticsSrc parasitics_src
      = estimate_parasitics_->canEstimateFromGlobalRoutes()
            ? est::ParasiticsSrc::kGlobalRouting
            : est::ParasiticsSrc::kPlacement;
  estimate_parasitics_->setParasiticsSrc(parasitics_src);
  est::IncrementalParasiticsGuard guard(estimate_parasitics_);
  if (run_journal_restore) {
    journalBegin();
  }
  estimate_parasitics_->estimateParasitics(parasitics_src);
  int repaired_net_count, slew_violations, cap_violations;
  int fanout_violations, length_violations;

  // Start incremental global routing if global routing parasitics are being
  // used.
  if (parasitics_src == est::ParasiticsSrc::kGlobalRouting) {
    global_router_->startIncremental();
  }

  repair_design_->repairDesign(max_wire_length_,
                               0.0,
                               0.0,
                               0.0,
                               false,
                               repaired_net_count,
                               slew_violations,
                               cap_violations,
                               fanout_violations,
                               length_violations);
  repair_design_->reportViolationCounters(false,
                                          slew_violations,
                                          cap_violations,
                                          fanout_violations,
                                          length_violations,
                                          repaired_net_count);

  // End incremental global routing if global routing parasitics were used.
  if (parasitics_src == est::ParasiticsSrc::kGlobalRouting) {
    global_router_->endIncremental();
  } else {
    // Fully rebuffer doesn't work with global routing parasitics.
    // TODO: fix the function to understand the parasitics from the global
    // routing.
    fullyRebuffer(nullptr);
  }

  if (run_repair_timing) {
    // Conservative repair_timing: only fix worst setup violations.
    (void) repairSetup(
        /*setup_margin=*/0.0,
        repair_tns_end_percent,
        /*max_passes=*/1,
        /*max_iterations=*/0,
        /*max_repairs_per_pass=*/1,
        /*match_cell_footprint=*/false,
        /*verbose=*/false,
        /*sequence=*/parseMoveSequence(""),
        /*phases=*/"",
        /*path_group=*/"",
        /*skip_pin_swap=*/true,  // avoid changing connectivity during placement
        /*skip_gate_cloning=*/true,  // cloning adds instances, complicates
                                     // density
        /*skip_size_down=*/false,
        /*skip_buffering=*/false,
        /*skip_buffer_removal=*/false,
        /*skip_buffer_to_inverters=*/false,
        /*skip_last_gasp=*/true,  // skip aggressive last-resort passes
        /*skip_vt_swap=*/true,    // post-placement optimization
        /*skip_crit_vt_swap=*/true);

    // Re-estimate parasitics after repair_setup
    estimate_parasitics_->estimateParasitics(parasitics_src);
  }

  findResizeSlacks1();
  if (run_journal_restore) {
    db_cbk_->addOwner(block_);
    journalRestore();
    db_cbk_->removeOwner();
  }
}

void Resizer::findResizeSlacks1()
{
  // Use driver pin slacks rather than Sta::netSlack to save visiting
  // the net pins and min'ing the slack.
  net_slack_map_.clear();
  const sta::VertexSeq& drvrs = sta_->levelizedDrvrVertices();
  for (int i = drvrs.size() - 1; i >= 0; i--) {
    sta::Vertex* drvr = drvrs[i];
    // Skip loadless drivers, whose required times may be unset.
    if (!drvr->hasFanout()) {
      continue;
    }
    sta::Pin* drvr_pin = drvr->pin();
    sta::Net* net = db_network_->dbToSta(db_network_->flatNet(drvr_pin));
    if (net
        && !sta_->isConstant(drvr_pin, sta_->cmdMode())
        // Hands off special nets.
        && !db_network_->isSpecial(net)
        && !sta_->isClock(drvr_pin, sta_->cmdMode())) {
      const sta::Slack slack = sta_->slack(drvr, max_);
      // Exclude unconstrained nets from ranking and weighting.
      if (!sta::fuzzyInf(slack)) {
        net_slack_map_[net] = slack;
      }
    }
  }
}

sta::NetSeq Resizer::resizeWorstSlackNets()
{
  // Find the nets with the worst slack.
  sta::NetSeq nets;
  for (auto pair : net_slack_map_) {
    nets.push_back(pair.first);
  }
  // We are manually breaking ties to enforce stability, so use std::sort since
  // there is no need to pay the cost for stable sorting here
  std::ranges::sort(nets, [this](const sta::Net* net1, const sta::Net* net2) {
    auto slack1 = resizeNetSlack(net1);
    auto slack2 = resizeNetSlack(net2);
    if (slack1 != slack2) {
      return slack1 < slack2;
    }

    // In the event of a tie use ID to keep the sort stable.
    auto dbnet1 = db_network_->staToDb(net1);
    auto dbnet2 = db_network_->staToDb(net2);
    return dbnet1->getId() < dbnet2->getId();
  });

  int nworst_nets = std::ceil(nets.size() * worst_slack_nets_percent_ / 100.0);
  if (nets.size() > nworst_nets) {
    nets.resize(nworst_nets);
  }
  return nets;
}

std::optional<sta::Slack> Resizer::resizeNetSlack(const sta::Net* net)
{
  auto it = net_slack_map_.find(net);
  if (it == net_slack_map_.end()) {
    return {};
  }
  return it->second;
}

std::optional<sta::Slack> Resizer::resizeNetSlack(const odb::dbNet* db_net)
{
  const sta::Net* net = db_network_->dbToSta(db_net);
  return resizeNetSlack(net);
}

////////////////////////////////////////////////////////////////

// API for logic resynthesis
sta::PinSet Resizer::findFaninFanouts(sta::PinSet& end_pins)
{
  // Abbreviated copyState
  sta_->ensureLevelized();
  graph_ = sta_->graph();

  sta::VertexSet ends(graph_);
  for (const sta::Pin* pin : end_pins) {
    sta::Vertex* end = graph_->pinLoadVertex(pin);
    ends.insert(end);
  }
  sta::PinSet fanin_fanout_pins(db_network_);
  sta::VertexSet fanin_fanouts = findFaninFanouts(ends);
  for (sta::Vertex* vertex : fanin_fanouts) {
    fanin_fanout_pins.insert(vertex->pin());
  }
  return fanin_fanout_pins;
}

sta::VertexSet Resizer::findFaninFanouts(sta::VertexSet& ends)
{
  // Search backwards from ends to fanin register outputs and input ports.
  sta::VertexSet fanin_roots = findFaninRoots(ends);
  // Search forward from register outputs.
  sta::VertexSet fanouts = findFanouts(fanin_roots);
  return fanouts;
}

// STA's "search predicate" used to find combinational logic in the fanin
// or fanout cone of given vertices. It determines which edges/vertices should
// be traversed.
class SearchPredCombLogic : public sta::SearchPred1
{
 public:
  SearchPredCombLogic(sta::StaState* sta) : sta::SearchPred1(sta) {}

  bool searchThru(sta::Edge* edge, const sta::Mode* mode) const override
  {
    const sta::TimingRole* role = edge->role();
    return sta::SearchPred1::searchThru(edge, mode)
           && role->genericRole() != sta::TimingRole::regClkToQ()
           && role->genericRole() != sta::TimingRole::latchDtoQ();
  }
};

// Iterative DFS over the timing graph, replacing pull-style
// sta::BfsFwdIterator/BfsBkwdIterator usage.
// Adjacency matches Bfs{Fwd,Bkwd}Iterator::enqueueAdjacentVertices:
// fanout: searchFrom(vertex) gates expansion; each out-edge requires
//         searchThru(edge) && searchTo(to_vertex);
// fanin:  searchTo(vertex) gates expansion; each in-edge requires
//         searchFrom(from_vertex) && searchThru(edge).
// The mode-less SearchPred methods are used, which OR across all modes.
// visit_seeds=false starts from the pred-filtered adjacency of each seed
// (BfsIterator::enqueueAdjacentVertices seeding); visit_seeds=true visits
// the seeds themselves first (BfsIterator::enqueue seeding).
// visit(vertex) returns true if the search should expand through vertex.
enum class DfsDirection
{
  kFanin,
  kFanout
};

static void dfsSearch(sta::Graph* graph,
                      const sta::SearchPred& pred,
                      DfsDirection dir,
                      const std::vector<sta::Vertex*>& seeds,
                      bool visit_seeds,
                      const std::function<bool(sta::Vertex*)>& visit)
{
  std::vector<sta::Vertex*> stack;
  sta::VertexSet visited(graph);

  auto expand = [&](sta::Vertex* vertex) {
    if (dir == DfsDirection::kFanout) {
      if (pred.searchFrom(vertex)) {
        sta::VertexOutEdgeIterator edge_iter(vertex, graph);
        while (edge_iter.hasNext()) {
          sta::Edge* edge = edge_iter.next();
          sta::Vertex* to_vertex = edge->to(graph);
          if (pred.searchThru(edge) && pred.searchTo(to_vertex)
              && visited.insert(to_vertex).second) {
            stack.push_back(to_vertex);
          }
        }
      }
    } else {
      if (pred.searchTo(vertex)) {
        sta::VertexInEdgeIterator edge_iter(vertex, graph);
        while (edge_iter.hasNext()) {
          sta::Edge* edge = edge_iter.next();
          sta::Vertex* from_vertex = edge->from(graph);
          if (pred.searchFrom(from_vertex) && pred.searchThru(edge)
              && visited.insert(from_vertex).second) {
            stack.push_back(from_vertex);
          }
        }
      }
    }
  };

  for (sta::Vertex* seed : seeds) {
    if (visit_seeds) {
      if (visited.insert(seed).second) {
        stack.push_back(seed);
      }
    } else {
      expand(seed);
    }
  }

  while (!stack.empty()) {
    sta::Vertex* vertex = stack.back();
    stack.pop_back();
    if (visit(vertex)) {
      expand(vertex);
    }
  }
}

// Find source pins for logic fanin of ends.
sta::PinSet Resizer::findFanins(sta::PinSet& end_pins)
{
  // Abbreviated copyState
  sta_->ensureLevelized();
  graph_ = sta_->graph();

  sta::VertexSet ends(graph_);
  for (const sta::Pin* pin : end_pins) {
    sta::Vertex* end = graph_->pinLoadVertex(pin);
    ends.insert(end);
  }

  SearchPredCombLogic pred(sta_);
  sta::PinSet fanins(db_network_);
  const std::vector<sta::Vertex*> seeds(ends.begin(), ends.end());
  dfsSearch(
      graph_,
      pred,
      DfsDirection::kFanin,
      seeds,
      /*visit_seeds=*/false,
      [&](sta::Vertex* vertex) {
        if (isRegOutput(vertex) || network_->isTopLevelPort(vertex->pin())) {
          return false;
        }
        fanins.insert(vertex->pin());
        return true;
      });
  return fanins;
}

// Find roots for logic fanin of ends.
sta::VertexSet Resizer::findFaninRoots(sta::VertexSet& ends)
{
  SearchPredCombLogic pred(sta_);
  sta::VertexSet roots(graph_);
  const std::vector<sta::Vertex*> seeds(ends.begin(), ends.end());
  dfsSearch(
      graph_,
      pred,
      DfsDirection::kFanin,
      seeds,
      /*visit_seeds=*/false,
      [&](sta::Vertex* vertex) {
        if (isRegOutput(vertex) || network_->isTopLevelPort(vertex->pin())) {
          roots.insert(vertex);
          return false;
        }
        return true;
      });
  return roots;
}

bool Resizer::isRegOutput(sta::Vertex* vertex)
{
  sta::LibertyPort* port = network_->libertyPort(vertex->pin());
  if (port) {
    sta::LibertyCell* cell = port->libertyCell();
    for (sta::TimingArcSet* arc_set : cell->timingArcSets(nullptr, port)) {
      if (arc_set->role()->genericRole() == sta::TimingRole::regClkToQ()) {
        return true;
      }
    }
  }
  return false;
}

sta::VertexSet Resizer::findFanouts(sta::VertexSet& reg_outs)
{
  sta::VertexSet fanouts(graph_);
  SearchPredCombLogic pred(sta_);
  const std::vector<sta::Vertex*> seeds(reg_outs.begin(), reg_outs.end());
  dfsSearch(graph_,
            pred,
            DfsDirection::kFanout,
            seeds,
            /*visit_seeds=*/false,
            [&](sta::Vertex* vertex) {
              if (isRegister(vertex)) {
                return false;
              }
              fanouts.insert(vertex);
              return true;
            });
  return fanouts;
}

bool Resizer::isRegister(sta::Vertex* vertex)
{
  sta::LibertyPort* port = network_->libertyPort(vertex->pin());
  if (port) {
    sta::LibertyCell* cell = port->libertyCell();
    return cell && cell->isSequential();
  }
  return false;
}

////////////////////////////////////////////////////////////////

double Resizer::area(sta::Cell* cell)
{
  return area(db_network_->staToDb(cell));
}

double Resizer::area(dbMaster* master)
{
  if (!master->isCoreAutoPlaceable()) {
    return 0;
  }
  return dbuToMeters(master->getWidth()) * dbuToMeters(master->getHeight());
}

double Resizer::dbuToMeters(int dist) const
{
  return dist / (dbu_ * 1e+6);
}

int Resizer::metersToDbu(double dist) const
{
  if (dist < 0) {
    logger_->error(
        RSZ, 86, "metersToDbu({}) cannot convert negative distances", dist);
  }
  // sta::INF is passed to this function in some cases. Protect against
  // overflow conditions.
  double distance = dist * dbu_ * 1e+6;
  return static_cast<int>(std::lround(distance)
                          & std::numeric_limits<int>::max());
}

void Resizer::setMaxUtilization(double max_utilization)
{
  initBlock();  // Populate core_ when called from Tcl before resizer->init().
  max_area_ = coreArea() * max_utilization;
}

bool Resizer::overMaxArea()
{
  return max_area_ && sta::fuzzyGreaterEqual(design_area_, max_area_);
}

void Resizer::setDontUse(sta::LibertyCell* cell, bool dont_use)
{
  if (dont_use) {
    dont_use_.insert(cell);
  } else {
    dont_use_.erase(cell);
  }

  // Reset buffer set and swappable cells cache to ensure they honor dont_use_
  buffer_cells_.clear();
  // Library data skips dont_use buffers; getBufferList() rebuilds it when
  // findBuffers() or getVTEquivCells() next needs it.
  lib_data_.reset();
  buffer_fast_sizes_.clear();
  buffer_lowest_drive_ = nullptr;
  port_buffer_ = nullptr;
  swappable_cells_cache_.clear();
  // getVTEquivCells skips dont_use cells too.
  vt_equiv_cells_cache_.clear();
  // findTargetLoads skips dont_use cells, so a cell re-enabled with
  // unset_dont_use would otherwise keep a target load of zero and be ranked
  // worst by findTargetCell.
  target_load_map_ = nullptr;
}

void Resizer::resetDontUse()
{
  dont_use_.clear();

  // Reset buffer set and swappable cells cache to ensure they honor dont_use_
  buffer_cells_.clear();
  lib_data_.reset();
  buffer_fast_sizes_.clear();
  buffer_lowest_drive_ = nullptr;
  port_buffer_ = nullptr;
  swappable_cells_cache_.clear();
  vt_equiv_cells_cache_.clear();
  target_load_map_ = nullptr;

  // recopy in liberty cell dont uses
  copyDontUseFromLiberty();
}

bool Resizer::dontUse(const sta::LibertyCell* cell)
{
  return dont_use_.contains(const_cast<sta::LibertyCell*>(cell));
}

void Resizer::reportDontUse() const
{
  logger_->report("Don't Use Cells:");

  if (dont_use_.empty()) {
    logger_->report("  none");
  } else {
    std::vector<sta::LibertyCell*> sorted_cells(dont_use_.begin(),
                                                dont_use_.end());
    std::ranges::sort(sorted_cells, utl::natural_compare, [](auto* cell) {
      return std::string_view(cell->name());
    });
    for (auto* cell : sorted_cells) {
      if (!isLinkCell(cell)) {
        continue;
      }
      logger_->report("  {}", cell->name());
    }
  }
}

void Resizer::setDontTouch(const sta::Instance* inst, bool dont_touch)
{
  dbInst* db_inst = db_network_->staToDb(inst);
  db_inst->setDoNotTouch(dont_touch);
}

bool Resizer::dontTouch(const sta::Instance* inst) const
{
  dbInst* db_inst = db_network_->staToDb(inst);
  if (!db_inst) {
    return false;
  }
  return db_inst->isDoNotTouch();
}

bool Resizer::isFixed(const sta::Instance* inst) const
{
  dbInst* db_inst = db_network_->staToDb(inst);
  return db_inst && db_inst->isFixed();
}

void Resizer::setDontTouch(const sta::Net* net, bool dont_touch)
{
  odb::dbNet* db_net = db_network_->findFlatDbNet(net);
  if (db_net == nullptr) {
    logger_->error(RSZ,
                   224,
                   "Cannot find the flat net associated with {}.",
                   db_network_->pathName(net));
  }
  db_net->setDoNotTouch(dont_touch);
}

bool Resizer::dontTouch(const sta::Net* net) const
{
  odb::dbNet* db_net = db_network_->findFlatDbNet(net);
  if (db_net == nullptr) {
    return false;
  }
  return db_net->isDoNotTouch();
}

bool Resizer::dontTouch(const sta::Pin* pin) const
{
  return dontTouch(network_->instance(pin)) || dontTouch(network_->net(pin));
}

void Resizer::reportDontTouch()
{
  initBlock();

  odb::PtrSet<odb::dbInst> insts;
  odb::PtrSet<odb::dbNet> nets;

  for (auto* inst : block_->getInsts()) {
    if (inst->isDoNotTouch()) {
      insts.insert(inst);
    }
  }

  for (auto* net : block_->getNets()) {
    if (net->isDoNotTouch()) {
      nets.insert(net);
    }
  }

  logger_->report("Don't Touch Instances:");

  if (insts.empty()) {
    logger_->report("  none");
  } else {
    for (auto* inst : insts) {
      logger_->report("  {}", inst->getName());
    }
  }

  logger_->report("Don't Touch Nets:");
  if (nets.empty()) {
    logger_->report("  none");
  } else {
    for (auto* net : nets) {
      logger_->report("  {}", net->getName());
    }
  }
}

////////////////////////////////////////////////////////////////

// Find a target slew for the libraries and then
// a target load for each cell that gives the target slew.
void Resizer::findTargetLoads()
{
  if (target_load_map_ == nullptr) {
    // Find target slew across all buffers in the libraries.
    findBufferTargetSlews();

    if (tgt_slew_corner_ == nullptr) {
      return;
    }

    target_load_map_ = std::make_unique<CellTargetLoadMap>();
    // Find target loads at the tgt_slew_corner.
    int lib_ap_index = tgt_slew_corner_->libertyIndex(max_);
    sta::LibertyLibraryIterator* lib_iter = network_->libertyLibraryIterator();
    while (lib_iter->hasNext()) {
      sta::LibertyLibrary* lib = lib_iter->next();
      sta::LibertyCellIterator cell_iter(lib);
      while (cell_iter.hasNext()) {
        sta::LibertyCell* cell = cell_iter.next();
        if (isLinkCell(cell) && !dontUse(cell)) {
          sta::LibertyCell* corner_cell = cell->sceneCell(lib_ap_index);
          float tgt_load;
          auto it = target_load_map_->find(corner_cell);
          if (it == target_load_map_->end()) {
            tgt_load = findTargetLoad(corner_cell);
            (*target_load_map_)[corner_cell] = tgt_load;
          } else {
            tgt_load = it->second;
          }
          // Map link cell to corner cell target load.
          if (cell != corner_cell) {
            (*target_load_map_)[cell] = tgt_load;
          }
        }
      }
    }
    delete lib_iter;
  }
}

float Resizer::targetLoadCap(sta::LibertyCell* cell)
{
  float load_cap = 0.0;
  auto it = target_load_map_->find(cell);
  if (it != target_load_map_->end()) {
    load_cap = it->second;
  } else {
    logger_->error(RSZ, 68, "missing target load cap.");
  }
  return load_cap;
}

float Resizer::findTargetLoad(sta::LibertyCell* cell)
{
  float target_load_sum = 0.0;
  int arc_count = 0;
  for (sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    const sta::TimingRole* role = arc_set->role();
    if (!role->isTimingCheck() && role != sta::TimingRole::tristateDisable()
        && role != sta::TimingRole::tristateEnable()
        && role != sta::TimingRole::clockTreePathMin()
        && role != sta::TimingRole::clockTreePathMax()) {
      for (sta::TimingArc* arc : arc_set->arcs()) {
        int in_rf_index = arc->fromEdge()->asRiseFall()->index();
        int out_rf_index = arc->toEdge()->asRiseFall()->index();
        float arc_target_load = findTargetLoad(
            cell, arc, tgt_slews_[in_rf_index], tgt_slews_[out_rf_index]);
        debugPrint(logger_,
                   RSZ,
                   "target_load",
                   3,
                   "{} {} -> {} {} target_load = {:.2e}",
                   cell->name(),
                   arc->from()->name(),
                   arc->to()->name(),
                   arc->toEdge()->to_string(),
                   arc_target_load);
        target_load_sum += arc_target_load;
        arc_count++;
      }
    }
  }
  float target_load = arc_count ? target_load_sum / arc_count : 0.0;
  debugPrint(logger_,
             RSZ,
             "target_load",
             2,
             "{} target_load = {:.2e}",
             cell->name(),
             target_load);
  return target_load;
}

// Find the load capacitance that will cause the output slew
// to be equal to out_slew.
float Resizer::findTargetLoad(sta::LibertyCell* cell,
                              sta::TimingArc* arc,
                              sta::Slew in_slew,
                              sta::Slew out_slew)
{
  sta::GateTimingModel* model
      = dynamic_cast<sta::GateTimingModel*>(arc->model());
  if (model) {
    // load_cap1 lower bound
    // load_cap2 upper bound
    double load_cap1 = 0.0;
    double load_cap2 = 1.0e-12;  // 1pF
    double tol = .01;            // 1%
    double diff1 = gateSlewDiff(cell, arc, model, in_slew, load_cap1, out_slew);
    if (diff1 > 0.0) {
      // Zero load cap out_slew is higher than the target.
      return 0.0;
    }
    double diff2 = gateSlewDiff(cell, arc, model, in_slew, load_cap2, out_slew);
    // binary search for diff = 0.
    while (abs(load_cap1 - load_cap2) > max(load_cap1, load_cap2) * tol) {
      if (diff2 < 0.0) {
        load_cap1 = load_cap2;
        load_cap2 *= 2;
        diff2 = gateSlewDiff(cell, arc, model, in_slew, load_cap2, out_slew);
      } else {
        double load_cap3 = (load_cap1 + load_cap2) / 2.0;
        const double diff3
            = gateSlewDiff(cell, arc, model, in_slew, load_cap3, out_slew);
        if (diff3 < 0.0) {
          load_cap1 = load_cap3;
        } else {
          load_cap2 = load_cap3;
          diff2 = diff3;
        }
      }
    }
    return load_cap1;
  }
  return 0.0;
}

// This SHOULD return float. It would need to call LumpedCapDelayCalc::gateDelay
// instead of accessing the models directly to get POCV parameters.
// objective function
sta::Slew Resizer::gateSlewDiff(sta::LibertyCell* cell,
                                sta::TimingArc* arc,
                                sta::GateTimingModel* model,
                                sta::Slew in_slew,
                                float load_cap,
                                sta::Slew out_slew)

{
  const sta::Pvt* pvt = sta_->cmdMode()->sdc()->operatingConditions(max_);
  float arc_delay, arc_slew;
  model->gateDelay(pvt, in_slew, load_cap, arc_delay, arc_slew);
  return arc_slew - out_slew;
}

////////////////////////////////////////////////////////////////

sta::Slew Resizer::targetSlew(const sta::RiseFall* rf)
{
  return tgt_slews_[rf->index()];
}

// Find target slew across all buffers in the libraries.
void Resizer::findBufferTargetSlews()
{
  tgt_slews_ = {0.0};
  tgt_slew_corner_ = nullptr;

  for (sta::Scene* corner : sta_->scenes()) {
    int lib_ap_index = corner->libertyIndex(max_);
    const sta::Pvt* pvt = sta_->cmdMode()->sdc()->operatingConditions(max_);
    // Average slews across buffers at corner.
    float slews[sta::RiseFall::index_count]{0.0};
    int counts[sta::RiseFall::index_count]{0};
    for (sta::LibertyCell* buffer : buffer_cells_) {
      sta::LibertyCell* corner_buffer = buffer->sceneCell(lib_ap_index);
      findBufferTargetSlews(corner_buffer, pvt, slews, counts);
    }
    sta::Slew slew_rise = slews[sta::RiseFall::riseIndex()]
                          / counts[sta::RiseFall::riseIndex()];
    sta::Slew slew_fall = slews[sta::RiseFall::fallIndex()]
                          / counts[sta::RiseFall::fallIndex()];
    // Use the target slews from the slowest corner,
    // and resize using that corner.
    if (slew_rise > tgt_slews_[sta::RiseFall::riseIndex()]) {
      tgt_slews_[sta::RiseFall::riseIndex()] = slew_rise;
      tgt_slews_[sta::RiseFall::fallIndex()] = slew_fall;
      tgt_slew_corner_ = corner;
    }
  }

  debugPrint(logger_,
             RSZ,
             "target_load",
             1,
             "target slew corner {} = {}/{}",
             tgt_slew_corner_->name(),
             delayAsString(tgt_slews_[sta::RiseFall::riseIndex()], 3, sta_),
             delayAsString(tgt_slews_[sta::RiseFall::fallIndex()], 3, sta_));
}

void Resizer::findBufferTargetSlews(sta::LibertyCell* buffer,
                                    const sta::Pvt* pvt,
                                    // Return values.
                                    float slews[],
                                    int counts[])
{
  sta::LibertyPort *input, *output;
  buffer->bufferPorts(input, output);
  for (sta::TimingArcSet* arc_set : buffer->timingArcSets(input, output)) {
    for (sta::TimingArc* arc : arc_set->arcs()) {
      sta::GateTimingModel* model
          = dynamic_cast<sta::GateTimingModel*>(arc->model());
      if (model != nullptr) {
        const sta::RiseFall* in_rf = arc->fromEdge()->asRiseFall();
        const sta::RiseFall* out_rf = arc->toEdge()->asRiseFall();
        float in_cap = input->capacitance(in_rf, max_);
        float load_cap = in_cap * tgt_slew_load_cap_factor;
        float arc_delay, arc_slew;
        model->gateDelay(pvt, 0.0, load_cap, arc_delay, arc_slew);
        model->gateDelay(pvt, arc_slew, load_cap, arc_delay, arc_slew);
        slews[out_rf->index()] += arc_slew;
        counts[out_rf->index()]++;
      }
    }
  }
}

////////////////////////////////////////////////////////////////

// Repair tie hi/low net driver fanout by duplicating the
// tie hi/low instances for every pin connected to tie hi/low instances.
void Resizer::repairTieFanout(sta::LibertyPort* tie_port,
                              double separation,  // meters
                              bool verbose)
{
  int tie_count = 0;
  int separation_dbu = metersToDbu(separation);
  sta::LibertyCell* tie_cell = tie_port->libertyCell();

  initDesignArea();

  sta::InstanceSeq insts;
  findCellInstances(tie_cell, insts);

  for (const sta::Instance* tie_inst : insts) {
    if (dontTouch(tie_inst)) {
      continue;
    }

    sta::Pin* drvr_pin = network_->findPin(tie_inst, tie_port);
    if (drvr_pin == nullptr) {
      continue;
    }

    odb::dbNet* drvr_db_net = db_network_->flatNet(drvr_pin);
    if (!drvr_db_net) {
      continue;
    }

    sta::Net* drvr_net = db_network_->dbToSta(drvr_db_net);
    if (drvr_net == nullptr || dontTouch(drvr_net)) {
      continue;
    }

    // Find load pins
    bool keep_tie = false;
    sta::PinSet load_pins_set(db_network_);
    std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
        network_->connectedPinIterator(drvr_net));
    while (pin_iter->hasNext()) {
      const sta::Pin* load_pin = pin_iter->next();
      if (!(db_network_->isFlat(load_pin))) {
        continue;
      }

      sta::Instance* load_inst = network_->instance(load_pin);
      if (dontTouch(load_inst)) {
        keep_tie = true;  // This tie cell should not be deleted
        continue;
      }

      if (load_pin == drvr_pin) {
        continue;
      }

      // If load_pin is within ALU mode, set the corresponding hierarchical
      // boundary pin of the ALU module as a new load_pin because the new tie
      // cell cannot be inserted within the ALU module.
      load_pin = findArithBoundaryPin(load_pin);

      load_pins_set.insert(load_pin);
    }

    // Convert to vector and sort by pin path name for deterministic order
    std::vector<const sta::Pin*> load_pins(load_pins_set.begin(),
                                           load_pins_set.end());
    std::ranges::sort(load_pins, [this](const sta::Pin* a, const sta::Pin* b) {
      return db_network_->pathName(a) < db_network_->pathName(b);
    });

    // Create new TIE cell instances for each load pin
    for (const sta::Pin* load_pin : load_pins) {
      sta::Instance* load_inst = network_->instance(load_pin);

      // Create a new tie cell instance
      std::string tie_inst_name = network_->name(load_inst);
      createNewTieCellForLoadPin(load_pin,
                                 tie_inst_name.c_str(),
                                 db_network_->parent(load_inst),
                                 tie_port,
                                 separation_dbu);
      designAreaIncr(area(db_network_->cell(tie_cell)));
      tie_count++;
    }

    if (!keep_tie) {
      // Delete the tie instance if no other ports are in use.
      // A tie cell can have both tie hi and low outputs.
      deleteTieCellAndNet(tie_inst, tie_port);
    }
  }  // For each tie_inst

  if (tie_count > 0) {
    logger_->info(
        RSZ, 42, "Inserted {} tie {} instances.", tie_count, tie_cell->name());
  }
}

const sta::Pin* Resizer::findArithBoundaryPin(const sta::Pin* load_pin)
{
  sta::Instance* load_inst = network_->instance(load_pin);
  odb::dbModInst* arith_mod_inst = nullptr;
  swap_arith_modules_->isArithInstance(load_inst, arith_mod_inst);

  // load_inst is not in any arithmetic module
  if (arith_mod_inst == nullptr) {
    return load_pin;
  }

  // Find the hierarchical port of the module.
  // - It will be a new load_pin and a new tie cell will be inserted in
  //   front of the hierarchical port. It is because the new tie cell
  //   should not be inserted inside ALU module.
  odb::dbITerm* leaf_iterm = db_network_->flatPin(load_pin);
  odb::dbModITerm* parent_mod_iterm = db_network_->findInputModITermInParent(
      db_network_->dbToSta(leaf_iterm));
  while (parent_mod_iterm) {
    odb::dbModInst* parent_mod_inst = parent_mod_iterm->getParent();
    if (parent_mod_inst == arith_mod_inst) {
      // Found the pin on the boundary of the arithmetic module.
      // It is a new load_pin.
      return db_network_->dbToSta(parent_mod_iterm);
    }

    // Traverse up to the parent
    parent_mod_iterm = db_network_->findInputModITermInParent(
        db_network_->dbToSta(parent_mod_iterm));
  }

  // If traversal fails, return the original load pin
  return load_pin;
}

sta::Instance* Resizer::createNewTieCellForLoadPin(const sta::Pin* load_pin,
                                                   const char* new_inst_name,
                                                   sta::Instance* parent,
                                                   sta::LibertyPort* tie_port,
                                                   int separation_dbu)
{
  odb::dbITerm* load_iterm = nullptr;
  odb::dbBTerm* load_bterm = nullptr;
  odb::dbModITerm* load_mod_iterm = nullptr;
  db_network_->staToDb(load_pin, load_iterm, load_bterm, load_mod_iterm);

  uint32_t load_pin_id = 0;
  if (load_iterm != nullptr) {
    load_pin_id = load_iterm->getId();
  } else if (load_bterm != nullptr) {
    load_pin_id = load_bterm->getId();
  } else if (load_mod_iterm != nullptr) {
    load_pin_id = load_mod_iterm->getId();
  }

  sta::LibertyCell* tie_cell = tie_port->libertyCell();

  // Create the tie instance in the parent of the existing tie instance
  odb::Point new_tie_loc = tieLocation(load_pin, separation_dbu);
  sta::Instance* new_tie_inst
      = makeInstance(tie_cell,
                     new_inst_name,
                     parent,
                     new_tie_loc,
                     odb::dbNameUniquifyType::IF_NEEDED_WITH_UNDERSCORE);

  // If the load pin's instance is not placed, the computed location is
  // meaningless; mark the new tie cell as unplaced
  if (!db_network_->isPlaced(load_pin)) {
    dbInst* new_tie_db_inst = db_network_->staToDb(new_tie_inst);
    new_tie_db_inst->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);
  }
  debugPrint(logger_,
             RSZ,
             "repair_tie_fanout",
             1,
             "Created tie instance {} for load pin {} at location ({}, {})",
             network_->name(new_tie_inst),
             sdc_network_->pathName(load_pin),
             dbuToMeters(new_tie_loc.getX()),
             dbuToMeters(new_tie_loc.getY()));

  // If the load pin is not in the top module, move the new tie instance
  sta::Instance* load_inst = network_->instance(load_pin);
  if (!network_->isTopInstance(load_inst)) {
    dbInst* db_inst = nullptr;
    odb::dbModInst* db_mod_inst = nullptr;
    odb::dbModule* module = nullptr;
    db_network_->staToDb(load_inst, db_inst, db_mod_inst);
    if (db_inst) {
      module = db_inst->getModule();
    } else if (db_mod_inst) {
      module = db_mod_inst->getParent();
    }

    if (module) {
      dbInst* new_tie_db_inst = db_network_->staToDb(new_tie_inst);
      module->addInst(new_tie_db_inst);
    }
  }

  sta::Pin* new_tie_out_pin = network_->findPin(new_tie_inst, tie_port);
  assert(new_tie_out_pin != nullptr);
  odb::dbITerm* new_tie_iterm = db_network_->flatPin(new_tie_out_pin);

  std::string connection_name = "net";

  debugPrint(logger_,
             RSZ,
             "repair_tie_fanout",
             1,
             "load_pin_id={} load_pin={} tie_inst={} tie_port={}/{}",
             load_pin_id,
             sdc_network_->pathName(load_pin),
             network_->name(new_tie_inst),
             tie_cell->name(),
             tie_port->name());

  // load_pin is a flat pin
  if (load_iterm) {
    // Connect the tie instance output pin to the load pin.
    debugPrint(logger_, RSZ, "repair_tie_fanout", 1, "  connect flat iterm");
    load_iterm->disconnect();  // This is required
    db_network_->hierarchicalConnect(
        new_tie_iterm, load_iterm, connection_name.c_str());
    return new_tie_inst;
  }

  // load_pin is a hier pin
  if (load_mod_iterm) {
    // Should not disconnect load_mod_iterm first. hierarchicalConnect() will
    // handle it. If load_mod_iterm is disconnected first,
    // hierarchicalConnect() cannot find the matching flat net with the
    // load_mod_iterm.
    debugPrint(
        logger_, RSZ, "repair_tie_fanout", 1, "  connect hier mod_iterm");
    db_network_->hierarchicalConnect(
        new_tie_iterm, load_mod_iterm, connection_name.c_str());
    return new_tie_inst;
  }

  // load_pin is an output port
  if (load_bterm) {
    // Create a new net and connect both the tie cell output and the top-level
    // port to it.
    debugPrint(logger_, RSZ, "repair_tie_fanout", 1, "  connect bterm");
    sta::Net* new_net = db_network_->makeNet(
        connection_name, parent, odb::dbNameUniquifyType::IF_NEEDED);
    new_tie_iterm->connect(db_network_->staToDb(new_net));
    load_bterm->connect(db_network_->staToDb(new_net));
    return new_tie_inst;
  }

  logger_->error(
      RSZ, 216, "Should not reach here. createNewTieCellForLoadPin() failed.");
  return nullptr;
}

void Resizer::deleteTieCellAndNet(const sta::Instance* tie_inst,
                                  sta::LibertyPort* tie_port)
{
  // Get flat and hier nets.
  sta::Pin* tie_pin = network_->findPin(tie_inst, tie_port);
  odb::dbModNet* tie_hier_net;
  odb::dbNet* tie_flat_net;
  db_network_->net(tie_pin, tie_flat_net, tie_hier_net);

  // Delete hier net if it is dangling.
  if (tie_hier_net && tie_hier_net->connectionCount() <= 1) {
    odb::dbModNet::destroy(tie_hier_net);
  }

  // Delete inst output net.
  sta::Net* tie_net = db_network_->dbToSta(tie_flat_net);
  sta_->deleteNet(tie_net);
  estimate_parasitics_->removeNetFromParasiticsInvalid(tie_net);

  // Delete the tie instance if no other ports are in use.
  // A tie cell can have both tie hi and low outputs.
  bool has_other_fanout = false;
  sta::Pin* drvr_pin = network_->findPin(tie_inst, tie_port);
  std::unique_ptr<sta::InstancePinIterator> inst_pin_iter{
      network_->pinIterator(tie_inst)};
  while (inst_pin_iter->hasNext()) {
    sta::Pin* pin = inst_pin_iter->next();
    if (pin != drvr_pin) {
      // hier fix
      sta::Net* net = db_network_->dbToSta(db_network_->flatNet(pin));
      if (net && !network_->isPower(net) && !network_->isGround(net)) {
        has_other_fanout = true;
        break;
      }
    }
  }
  if (!has_other_fanout) {
    sta_->deleteInstance(const_cast<sta::Instance*>(tie_inst));
  }
}

void Resizer::findCellInstances(sta::LibertyCell* cell,
                                // Return value.
                                sta::InstanceSeq& insts)
{
  // TODO: iterating dbInsts in odb::dbBlock might be better. try it
  sta::LeafInstanceIterator* inst_iter = network_->leafInstanceIterator();
  while (inst_iter->hasNext()) {
    sta::Instance* inst = inst_iter->next();
    if (network_->libertyCell(inst) == cell) {
      insts.emplace_back(inst);
    }
  }
  delete inst_iter;

  // Deterministic ordering of tie instances by full instance name
  // - This sort is to remove non-determinism.
  // - The sort will be removed when hierarhical flow is enabled by default.
  std::ranges::sort(
      insts, [this](const sta::Instance* a, const sta::Instance* b) {
        return db_network_->pathName(a) < db_network_->pathName(b);
      });
}

// Place the tie instance on the side of the load pin.
odb::Point Resizer::tieLocation(const sta::Pin* load, int separation)
{
  odb::Point load_loc = db_network_->location(load);
  int load_x = load_loc.getX();
  int load_y = load_loc.getY();
  int tie_x = load_x;
  int tie_y = load_y;
  if (!network_->isTopLevelPort(load) && db_network_->isFlat(load)) {
    dbInst* db_inst = db_network_->staToDb(network_->instance(load));
    dbBox* bbox = db_inst->getBBox();
    int left_dist = abs(load_x - bbox->xMin());
    int right_dist = abs(load_x - bbox->xMax());
    int bot_dist = abs(load_y - bbox->yMin());
    int top_dist = abs(load_y - bbox->yMax());
    if (left_dist < right_dist && left_dist < bot_dist
        && left_dist < top_dist) {
      // left
      tie_x -= separation;
    }
    if (right_dist < left_dist && right_dist < bot_dist
        && right_dist < top_dist) {
      // right
      tie_x += separation;
    }
    if (bot_dist < left_dist && bot_dist < right_dist && bot_dist < top_dist) {
      // bot
      tie_y -= separation;
    }
    if (top_dist < left_dist && top_dist < right_dist && top_dist < bot_dist) {
      // top
      tie_y += separation;
    }
  }
  return odb::Point(tie_x, tie_y);
}

////////////////////////////////////////////////////////////////

void Resizer::reportLongWires(int count, int digits)
{
  initBlock();
  graph_ = sta_->ensureGraph();
  for (auto mode : sta_->modes()) {
    sta_->ensureClkNetwork(mode);
  }
  sta::VertexSeq drvrs;
  findLongWires(drvrs);
  logger_->report("Driver    length delay");
  const sta::Scene* corner = sta_->cmdScene();
  double wire_res = estimate_parasitics_->wireSignalResistance(corner);
  double wire_cap = estimate_parasitics_->wireSignalCapacitance(corner);
  int i = 0;
  for (sta::Vertex* drvr : drvrs) {
    sta::Pin* drvr_pin = drvr->pin();
    double wire_length = dbuToMeters(maxLoadManhattenDistance(drvr));
    double steiner_length = dbuToMeters(findMaxSteinerDist(drvr, corner));
    double delay = (wire_length * wire_res) * (wire_length * wire_cap) * 0.5;
    logger_->report("{} manhtn {} steiner {} {}",
                    sdc_network_->pathName(drvr_pin),
                    units_->distanceUnit()->asString(wire_length, 1),
                    units_->distanceUnit()->asString(steiner_length, 1),
                    delayAsString(delay, digits, sta_));
    if (i == count) {
      break;
    }
    i++;
  }
}

using DrvrDist = std::pair<sta::Vertex*, int>;

void Resizer::findLongWires(sta::VertexSeq& drvrs)
{
  std::vector<DrvrDist> drvr_dists;
  sta::VertexIterator vertex_iter(graph_);
  while (vertex_iter.hasNext()) {
    sta::Vertex* vertex = vertex_iter.next();
    if (vertex->isDriver(network_)) {
      sta::Pin* pin = vertex->pin();
      // Hands off the clock nets.
      if (!sta_->isClock(pin, sta_->cmdMode())
          && !sta_->isConstant(pin, sta_->cmdMode())
          && !sta_->cmdMode()->sdc()->isDisabledConstraint(pin)) {
        drvr_dists.emplace_back(vertex, maxLoadManhattenDistance(vertex));
      }
    }
  }
  sort(drvr_dists, [](const DrvrDist& drvr_dist1, const DrvrDist& drvr_dist2) {
    return drvr_dist1.second > drvr_dist2.second;
  });
  drvrs.reserve(drvr_dists.size());
  for (DrvrDist& drvr_dist : drvr_dists) {
    drvrs.emplace_back(drvr_dist.first);
  }
}

// Find the maximum distance along steiner tree branches from
// the driver to loads (in dbu).
int Resizer::findMaxSteinerDist(sta::Vertex* drvr, const sta::Scene* corner)

{
  sta::Pin* drvr_pin = drvr->pin();
  BufferedNetPtr bnet = makeBufferedNetSteiner(drvr_pin, corner);
  if (bnet) {
    return bnet->maxLoadWireLength();
  }
  return 0;
}

double Resizer::maxLoadManhattenDistance(const sta::Net* net)
{
  sta::NetPinIterator* pin_iter = network_->pinIterator(net);
  int max_dist = 0;
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    if (network_->isDriver(pin)) {
      sta::Vertex* drvr = graph_->pinDrvrVertex(pin);
      if (drvr) {
        int dist = maxLoadManhattenDistance(drvr);
        max_dist = max(max_dist, dist);
      }
    }
  }
  delete pin_iter;
  return dbuToMeters(max_dist);
}

int Resizer::maxLoadManhattenDistance(sta::Vertex* drvr)
{
  int max_dist = 0;
  odb::Point drvr_loc = db_network_->location(drvr->pin());
  sta::VertexOutEdgeIterator edge_iter(drvr, graph_);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    sta::Vertex* load = edge->to(graph_);
    odb::Point load_loc = db_network_->location(load->pin());
    int dist = odb::Point::manhattanDistance(drvr_loc, load_loc);
    max_dist = max(max_dist, dist);
  }
  return max_dist;
}

////////////////////////////////////////////////////////////////

sta::NetSeq* Resizer::findFloatingNets()
{
  sta::NetSeq* floating_nets = new sta::NetSeq;
  sta::NetIterator* net_iter = network_->netIterator(network_->topInstance());
  while (net_iter->hasNext()) {
    sta::Net* net = net_iter->next();
    sta::PinSeq loads;
    sta::PinSeq drvrs;
    sta::PinSet visited_drvrs(db_network_);
    sta::FindNetDrvrLoads visitor(
        nullptr, visited_drvrs, loads, drvrs, network_);
    network_->visitConnectedPins(net, visitor);
    if (drvrs.empty() && !loads.empty()) {
      floating_nets->emplace_back(net);
    }
  }
  delete net_iter;
  sort(floating_nets, sta::NetPathNameLess(network_));
  return floating_nets;
}

sta::PinSet* Resizer::findFloatingPins()
{
  sta::PinSet* floating_pins = new sta::PinSet(network_);

  // Find instances with inputs without a net
  sta::LeafInstanceIterator* leaf_iter = network_->leafInstanceIterator();
  while (leaf_iter->hasNext()) {
    const sta::Instance* inst = leaf_iter->next();
    sta::InstancePinIterator* pin_iter = network_->pinIterator(inst);
    while (pin_iter->hasNext()) {
      sta::Pin* pin = pin_iter->next();
      if (network_->direction(pin) != sta::PortDirection::input()) {
        continue;
      }
      if (network_->net(pin) != nullptr) {
        continue;
      }
      floating_pins->insert(pin);
    }
    delete pin_iter;
  }
  delete leaf_iter;

  return floating_pins;
}

sta::NetSeq* Resizer::findOverdrivenNets(bool include_parallel_driven)
{
  sta::NetSeq* overdriven_nets = new sta::NetSeq;
  std::unique_ptr<sta::NetIterator> net_iter(
      network_->netIterator(network_->topInstance()));
  while (net_iter->hasNext()) {
    sta::Net* net = net_iter->next();
    sta::PinSeq loads;
    sta::PinSeq drvrs;
    sta::PinSet visited_drvrs(db_network_);
    sta::FindNetDrvrLoads visitor(
        nullptr, visited_drvrs, loads, drvrs, network_);
    network_->visitConnectedPins(net, visitor);
    if (drvrs.size() > 1) {
      bool all_tristate = true;
      for (const sta::Pin* drvr : drvrs) {
        if (!isTristateDriver(drvr)) {
          all_tristate = false;
        }
      }

      if (all_tristate) {
        continue;
      }

      if (!include_parallel_driven) {
        bool allowed = true;
        bool has_buffers = false;
        bool has_inverters = false;
        std::set<sta::Net*> input_nets;

        for (const sta::Pin* drvr : drvrs) {
          const sta::Instance* inst = network_->instance(drvr);
          const sta::LibertyCell* cell = network_->libertyCell(inst);
          if (cell == nullptr) {
            allowed = false;
            break;
          }
          if (cell->isBuffer()) {
            has_buffers = true;
          }
          if (cell->isInverter()) {
            has_inverters = true;
          }

          std::unique_ptr<sta::InstancePinIterator> inst_pin_iter(
              network_->pinIterator(inst));
          while (inst_pin_iter->hasNext()) {
            sta::Pin* inst_pin = inst_pin_iter->next();
            const sta::PortDirection* dir = network_->direction(inst_pin);
            if (dir->isAnyInput()) {
              input_nets.insert(network_->net(inst_pin));
            }
          }
        }

        if (has_inverters && has_buffers) {
          allowed = false;
        }

        if (input_nets.size() > 1) {
          allowed = false;
        }

        if (allowed) {
          continue;
        }
      }
      overdriven_nets->emplace_back(net);
    }
  }
  sort(overdriven_nets, sta::NetPathNameLess(network_));
  return overdriven_nets;
}

float Resizer::portFanoutLoad(sta::LibertyPort* port) const
{
  float fanout_load;
  bool exists;
  port->fanoutLoad(fanout_load, exists);
  if (!exists) {
    sta::LibertyLibrary* lib = port->libertyLibrary();
    lib->defaultFanoutLoad(fanout_load, exists);
  }
  if (exists) {
    return fanout_load;
  }
  return 0.0;
}

bool Resizer::checkFanout(const sta::Pin* drvr_pin,
                          const sta::Mode* mode,
                          const sta::MinMax* min_max,
                          // Return values.
                          float& fanout,
                          float& max_fanout,
                          float& fanout_slack) const
{
  sta_->checkFanout(drvr_pin, mode, min_max, fanout, max_fanout, fanout_slack);

  // Preserve the library and SDC fanout-load semantics when a constraint
  // exists. The default is an RSZ-only load-pin backstop.
  if (min_max != sta::MinMax::max() || max_fanout < sta::INF) {
    return false;
  }

  // Match the pins OpenSTA excludes from fanout checking.
  if (!network_->isDriver(drvr_pin) || sta_->isConstant(drvr_pin, mode)
      || mode->sdc()->isDisabledConstraint(drvr_pin)
      || mode->clkNetwork()->isIdealClock(drvr_pin)) {
    return false;
  }

  const int load_count = fanoutLoadCount(drvr_pin);
  if (load_count == 0) {
    return false;
  }

  fanout = load_count;
  max_fanout = kDefaultMaxFanout;
  fanout_slack = max_fanout - fanout;
  return true;
}

int Resizer::fanoutLoadCount(const sta::Pin* drvr_pin) const
{
  sta::PinSeq loads;
  sta::PinSeq drvrs;
  sta::PinSet visited_drvrs(db_network_);
  sta::FindNetDrvrLoads visitor(
      drvr_pin, visited_drvrs, loads, drvrs, network_);
  network_->visitConnectedPins(drvr_pin, visitor);
  return static_cast<int>(loads.size());
}

float Resizer::bufferDelay(sta::LibertyCell* buffer_cell,
                           const sta::RiseFall* rf,
                           float load_cap,
                           const sta::Scene* scene,
                           const sta::MinMax* min_max)
{
  sta::LibertyPort *input, *output;
  buffer_cell->bufferPorts(input, output);
  sta::ArcDelay gate_delays[sta::RiseFall::index_count];
  sta::Slew slews[sta::RiseFall::index_count];
  gateDelays(output, load_cap, scene, min_max, gate_delays, slews);
  return gate_delays[rf->index()];
}

float Resizer::bufferDelay(sta::LibertyCell* buffer_cell,
                           float load_cap,
                           const sta::Scene* scene,
                           const sta::MinMax* min_max)
{
  sta::LibertyPort *input, *output;
  buffer_cell->bufferPorts(input, output);
  sta::ArcDelay gate_delays[sta::RiseFall::index_count];
  sta::Slew slews[sta::RiseFall::index_count];
  gateDelays(output, load_cap, scene, min_max, gate_delays, slews);
  return max(gate_delays[sta::RiseFall::riseIndex()],
             gate_delays[sta::RiseFall::fallIndex()]);
}

void Resizer::bufferDelays(sta::LibertyCell* buffer_cell,
                           float load_cap,
                           const sta::Scene* scene,
                           const sta::MinMax* min_max,
                           // Return values.
                           sta::ArcDelay delays[sta::RiseFall::index_count],
                           sta::Slew slews[sta::RiseFall::index_count])
{
  sta::LibertyPort *input, *output;
  buffer_cell->bufferPorts(input, output);
  gateDelays(output, load_cap, scene, min_max, delays, slews);
}

// Rise/fall delays across all timing arcs into drvr_port.
// Uses target slew for input slew.
void Resizer::gateDelays(const sta::LibertyPort* drvr_port,
                         const float load_cap,
                         const sta::Scene* scene,
                         const sta::MinMax* min_max,
                         // Return values.
                         sta::ArcDelay delays[sta::RiseFall::index_count],
                         sta::Slew slews[sta::RiseFall::index_count])
{
  gateDelays(
      drvr_port, load_cap, scene, min_max, arc_delay_calc_, delays, slews);
}

void Resizer::gateDelays(const sta::LibertyPort* drvr_port,
                         const float load_cap,
                         const sta::Scene* scene,
                         const sta::MinMax* min_max,
                         sta::ArcDelayCalc* arc_delay_calc,
                         // Return values.
                         sta::ArcDelay delays[sta::RiseFall::index_count],
                         sta::Slew slews[sta::RiseFall::index_count])
{
  for (int rf_index : sta::RiseFall::rangeIndex()) {
    delays[rf_index] = -sta::INF;
    slews[rf_index] = -sta::INF;
  }
  sta::LibertyCell* cell = drvr_port->libertyCell();
  for (sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    if (arc_set->to() == drvr_port && !arc_set->role()->isTimingCheck()) {
      for (sta::TimingArc* arc : arc_set->arcs()) {
        const sta::RiseFall* in_rf = arc->fromEdge()->asRiseFall();
        int out_rf_index = arc->toEdge()->asRiseFall()->index();
        // use annotated slews if available
        sta::LibertyPort* port = arc->from();
        float in_slew = 0.0;
        auto it = input_slew_map_.find(port);
        if (it != input_slew_map_.end()) {
          const InputSlews& slew = it->second;
          in_slew = slew[in_rf->index()];
        } else {
          in_slew = tgt_slews_[in_rf->index()];
        }
        sta::LoadPinIndexMap load_pin_index_map(network_);
        sta::ArcDcalcResult dcalc_result
            = arc_delay_calc->gateDelay(nullptr,
                                        arc,
                                        in_slew,
                                        load_cap,
                                        nullptr,
                                        load_pin_index_map,
                                        scene,
                                        min_max);

        const sta::ArcDelay& gate_delay = dcalc_result.gateDelay();
        const sta::Slew& drvr_slew = dcalc_result.drvrSlew();
        delays[out_rf_index] = max(delays[out_rf_index], gate_delay);
        slews[out_rf_index] = max(slews[out_rf_index], drvr_slew);
      }
    }
  }
}

// Rise/fall delays across all timing arcs into drvr_port.
// Takes input slews and load cap
void Resizer::gateDelays(const sta::LibertyPort* drvr_port,
                         const float load_cap,
                         const sta::Slew in_slews[sta::RiseFall::index_count],
                         const sta::Scene* scene,
                         const sta::MinMax* min_max,
                         // Return values.
                         sta::ArcDelay delays[sta::RiseFall::index_count],
                         sta::Slew out_slews[sta::RiseFall::index_count])
{
  for (int rf_index : sta::RiseFall::rangeIndex()) {
    delays[rf_index] = -sta::INF;
    out_slews[rf_index] = -sta::INF;
  }
  sta::LibertyCell* cell = drvr_port->libertyCell();
  for (sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    if (arc_set->to() == drvr_port && !arc_set->role()->isTimingCheck()) {
      for (sta::TimingArc* arc : arc_set->arcs()) {
        const sta::RiseFall* in_rf = arc->fromEdge()->asRiseFall();
        int out_rf_index = arc->toEdge()->asRiseFall()->index();
        sta::LoadPinIndexMap load_pin_index_map(network_);
        sta::ArcDcalcResult dcalc_result
            = arc_delay_calc_->gateDelay(nullptr,
                                         arc,
                                         in_slews[in_rf->index()],
                                         load_cap,
                                         nullptr,
                                         load_pin_index_map,
                                         scene,
                                         min_max);

        const sta::ArcDelay& gate_delay = dcalc_result.gateDelay();
        const sta::Slew& drvr_slew = dcalc_result.drvrSlew();
        delays[out_rf_index] = max(delays[out_rf_index], gate_delay);
        out_slews[out_rf_index] = max(out_slews[out_rf_index], drvr_slew);
      }
    }
  }
}

sta::ArcDelay Resizer::gateDelay(const sta::LibertyPort* drvr_port,
                                 const sta::RiseFall* rf,
                                 const float load_cap,
                                 const sta::Scene* scene,
                                 const sta::MinMax* min_max)
{
  sta::ArcDelay delays[sta::RiseFall::index_count];
  sta::Slew slews[sta::RiseFall::index_count];
  gateDelays(drvr_port, load_cap, scene, min_max, delays, slews);
  return delays[rf->index()];
}

sta::ArcDelay Resizer::gateDelay(const sta::LibertyPort* drvr_port,
                                 const float load_cap,
                                 const sta::Scene* scene,
                                 const sta::MinMax* min_max)
{
  return gateDelay(drvr_port, load_cap, scene, min_max, arc_delay_calc_);
}

sta::ArcDelay Resizer::gateDelay(const sta::LibertyPort* drvr_port,
                                 const float load_cap,
                                 const sta::Scene* scene,
                                 const sta::MinMax* min_max,
                                 sta::ArcDelayCalc* arc_delay_calc)
{
  sta::ArcDelay delays[sta::RiseFall::index_count];
  sta::Slew slews[sta::RiseFall::index_count];
  gateDelays(
      drvr_port, load_cap, scene, min_max, arc_delay_calc, delays, slews);
  return max(delays[sta::RiseFall::riseIndex()],
             delays[sta::RiseFall::fallIndex()]);
}

////////////////////////////////////////////////////////////////

double Resizer::findMaxWireLength(bool issue_error)
{
  init();
  checkLibertyForAllCorners();
  findBuffers();
  findTargetLoads();
  return findMaxWireLength1(issue_error);
}

double Resizer::findMaxWireLength1(bool issue_error)
{
  std::optional<double> max_length;
  for (const sta::Scene* corner : sta_->scenes()) {
    if (estimate_parasitics_->wireSignalResistance(corner) <= 0.0) {
      if (issue_error) {
        logger_->warn(RSZ,
                      88,
                      "Corner: {} has no wire signal resistance value.",
                      corner->name());
      }
      continue;
    }

    // buffer_cells_ is required to be non-empty.
    for (sta::LibertyCell* buffer_cell : buffer_cells_) {
      const double buffer_length = findMaxWireLength(buffer_cell, corner);
      max_length = min(max_length.value_or(sta::INF), buffer_length);
      debugPrint(logger_,
                 RSZ,
                 "max_wire_length",
                 1,
                 "Buffer {} has max_wire_length {}",
                 buffer_cell->name(),
                 units_->distanceUnit()->asString(buffer_length, 1));
    }
  }

  if (!max_length.has_value()) {
    if (issue_error) {
      logger_->error(RSZ,
                     89,
                     "Could not find a resistance value for any corner. Cannot "
                     "evaluate max wire length for buffer. Check over your "
                     "`set_wire_rc` configuration");
    } else {
      max_length = -std::numeric_limits<double>::infinity();
    }
  }

  return max_length.value();
}

// Find the max wire length before it is faster to split the wire
// in half with a buffer (in meters).
double Resizer::findMaxWireLength(sta::LibertyCell* buffer_cell,
                                  const sta::Scene* corner)
{
  initBlock();
  sta::LibertyPort *load_port, *drvr_port;
  buffer_cell->bufferPorts(load_port, drvr_port);
  return findMaxWireLength(drvr_port, corner);
}

double Resizer::findMaxWireLength(sta::LibertyPort* drvr_port,
                                  const sta::Scene* corner)
{
  sta::LibertyCell* cell = drvr_port->libertyCell();
  if (db_network_->staToDb(cell) == nullptr) {
    logger_->error(RSZ, 70, "no LEF cell for {}.", cell->name());
  }
  // Make a (hierarchical) block to use as a scratchpad.
  odb::dbBlock* block = odb::dbBlock::create(block_, "wire_delay", '/');
  std::unique_ptr<dbSta> sta = sta_->makeBlockSta(block);

  const double drvr_r = drvr_port->driveResistance();
  // wire_length_low - lower bound
  // wire_length_high - upper bound
  double wire_length_low = 0.0;
  // Initial guess with wire resistance same as driver resistance.
  double wire_length_high
      = drvr_r / estimate_parasitics_->wireSignalResistance(corner);
  const double tol = .01;  // 1%
  double diff_ub = splitWireDelayDiff(wire_length_high, cell, sta);
  // binary search for diff = 0.
  while (abs(wire_length_low - wire_length_high)
         > max(wire_length_low, wire_length_high) * tol) {
    if (diff_ub < 0.0) {  // unbuffered < 2 * buffered
      wire_length_low = wire_length_high;
      wire_length_high *= 2;
      diff_ub = splitWireDelayDiff(wire_length_high, cell, sta);
    } else {  // unbuffered > 2 * buffered
      const double wire_length_mid = (wire_length_low + wire_length_high) / 2.0;
      const double diff_mid = splitWireDelayDiff(wire_length_mid, cell, sta);
      if (diff_mid < 0.0) {
        wire_length_low = wire_length_mid;
      } else {
        wire_length_high = wire_length_mid;
        diff_ub = diff_mid;
      }
    }
  }
  odb::dbBlock::destroy(block);
  return wire_length_low;
}

// objective function
double Resizer::splitWireDelayDiff(double wire_length,
                                   sta::LibertyCell* buffer_cell,
                                   std::unique_ptr<dbSta>& sta)
{
  sta::Delay delay1, delay2;
  sta::Slew slew1, slew2;
  bufferWireDelay(buffer_cell, wire_length, sta, delay1, slew1);
  bufferWireDelay(buffer_cell, wire_length / 2, sta, delay2, slew2);
  return delay1 - delay2 * 2;
}

// For tcl accessor.
void Resizer::bufferWireDelay(sta::LibertyCell* buffer_cell,
                              double wire_length,  // meters
                              // Return values.
                              sta::Delay& delay,
                              sta::Slew& slew)
{
  // Make a (hierarchical) block to use as a scratchpad.
  odb::dbBlock* block = odb::dbBlock::create(block_, "wire_delay", '/');
  std::unique_ptr<dbSta> sta = sta_->makeBlockSta(block);
  bufferWireDelay(buffer_cell, wire_length, sta, delay, slew);
  odb::dbBlock::destroy(block);
}

void Resizer::bufferWireDelay(sta::LibertyCell* buffer_cell,
                              double wire_length,  // meters
                              std::unique_ptr<dbSta>& sta,
                              // Return values.
                              sta::Delay& delay,
                              sta::Slew& slew)
{
  sta::LibertyPort *load_port, *drvr_port;
  buffer_cell->bufferPorts(load_port, drvr_port);
  cellWireDelay(drvr_port, load_port, wire_length, sta, delay, slew);
}

// Cell delay plus wire delay.
// Use target slew for input slew.
// drvr_port and load_port do not have to be the same liberty cell.
void Resizer::cellWireDelay(sta::LibertyPort* drvr_port,
                            sta::LibertyPort* load_port,
                            double wire_length,  // meters
                            std::unique_ptr<dbSta>& sta,
                            // Return values.
                            sta::Delay& delay,
                            sta::Slew& slew)
{
  sta::Network* network = sta->network();
  sta::ArcDelayCalc* arc_delay_calc = sta->arcDelayCalc();

  // Create the same scenes in the same order, this will make liberty indices
  // line up and allow sharing the library between the two dbSta instances.
  // The clone is reused across calls, so only create the scenes once.
  for (const sta::Scene* scene : sta_->scenes()) {
    if (sta->findScene(scene->name()) == nullptr) {
      sta->makeScene(scene->name(), "default", {}, {}, "", "");
    }
  }

  sta::Instance* top_inst = network->topInstance();
  // Tmp net for parasitics to live on.
  sta::Net* net = sta->makeNet("wire", top_inst);
  sta::LibertyCell* drvr_cell = drvr_port->libertyCell();
  sta::LibertyCell* load_cell = load_port->libertyCell();
  sta::Instance* drvr = sta->makeInstance("drvr", drvr_cell, top_inst);
  sta::Instance* load = sta->makeInstance("load", load_cell, top_inst);
  sta->connectPin(drvr, drvr_port, net);
  sta->connectPin(load, load_port, net);
  sta::Pin* drvr_pin = network->findPin(drvr, drvr_port);
  sta::Pin* load_pin = network->findPin(load, load_port);

  // Max rise/fall delays.
  delay = -sta::INF;
  slew = -sta::INF;

  sta::LoadPinIndexMap load_pin_index_map(network_);
  load_pin_index_map[load_pin] = 0;
  for (sta::Scene* corner : sta->scenes()) {
    estimate_parasitics_->makeWireParasitic(
        net, drvr_pin, load_pin, wire_length, corner);

    for (sta::TimingArcSet* arc_set : drvr_cell->timingArcSets()) {
      if (arc_set->to() == drvr_port) {
        for (sta::TimingArc* arc : arc_set->arcs()) {
          const sta::RiseFall* in_rf = arc->fromEdge()->asRiseFall();
          const sta::RiseFall* drvr_rf = arc->toEdge()->asRiseFall();
          double in_slew = tgt_slews_[in_rf->index()];
          sta::Parasitic* drvr_parasitic
              = arc_delay_calc->findParasitic(drvr_pin, drvr_rf, corner, max_);
          float load_cap
              = corner->parasitics(max_)->capacitance(drvr_parasitic);
          sta::ArcDcalcResult dcalc_result
              = arc_delay_calc->gateDelay(drvr_pin,
                                          arc,
                                          in_slew,
                                          load_cap,
                                          drvr_parasitic,
                                          load_pin_index_map,
                                          corner,
                                          max_);
          sta::ArcDelay gate_delay = dcalc_result.gateDelay();
          // Only one load pin, so load_idx is 0.
          sta::ArcDelay wire_delay = dcalc_result.wireDelay(0);
          sta::Slew load_slew = dcalc_result.loadSlew(0);
          sta::Delay gate_wire = delaySum(gate_delay, wire_delay, sta_);
          if (delayGreater(gate_wire, delay, sta_)) {
            delay = gate_wire;
          }
          slew = max(slew, load_slew);
        }
      }
    }
    arc_delay_calc->finishDrvrPin();
    corner->parasitics(max_)->deleteParasitics(net);
  }

  // Cleanup the temporaries.
  sta->deleteInstance(drvr);
  sta->deleteInstance(load);
  sta->deleteNet(net);
}

////////////////////////////////////////////////////////////////

double Resizer::designArea()
{
  initBlock();
  initDesignArea();
  return design_area_;
}

void Resizer::designAreaIncr(float delta)
{
  design_area_ += delta;
}

double Resizer::computeDesignArea()
{
  double design_area = 0.0;
  for (dbInst* inst : block_->getInsts()) {
    dbMaster* master = inst->getMaster();
    // Don't count fillers otherwise you'll always get 100% utilization
    if (!master->isFiller()) {
      design_area += area(master);
    }
  }
  return design_area;
}

void Resizer::initDesignArea()
{
  initBlock();
  design_area_ = computeDesignArea();
}

bool Resizer::isFuncOneZero(const sta::Pin* drvr_pin)
{
  sta::LibertyPort* port = network_->libertyPort(drvr_pin);
  if (port) {
    sta::FuncExpr* func = port->function();
    return func
           && (func->op() == sta::FuncExpr::Op::zero
               || func->op() == sta::FuncExpr::Op::one);
  }
  return false;
}

////////////////////////////////////////////////////////////////

void Resizer::repairDesign(double max_wire_length,
                           double slew_margin,
                           double cap_margin,
                           double buffer_gain,
                           bool match_cell_footprint,
                           bool reroute,
                           bool verbose)
{
  utl::Timer timer;
  utl::SetAndRestore set_match_footprint(match_cell_footprint_,
                                         match_cell_footprint);
  resizePreamble();
  if (shouldLegalize()) {
    opendp_->initMacrosAndGrid();
  }
  utl::SetAndRestore set_reroute(repair_design_->reroute_, reroute);
  // Fanout repair splits loads by location, and an unplaced netlist has
  // every pin at one point, so its nets over their fanout limit are
  // repaired by gain buffering and sizing instead, without locations.
  const bool unplaced = buffer_gain == 0.0 && isUnplacedNetlist();
  if (unplaced) {
    logger_->info(RSZ,
                  171,
                  "No logic standard cell is placed; repairing nets over "
                  "their fanout limit by gain.");
  }
  utl::SetAndRestore set_fanout_only(repair_design_->fanout_violations_only_,
                                     unplaced);
  const bool pre_placement = buffer_gain != 0.0 || unplaced;
  repair_design_->repairDesign(
      max_wire_length, slew_margin, cap_margin, pre_placement, verbose);
  logger_->info(RSZ, 504, "Runtime: {:.2f}s", timer.elapsed());
}

bool Resizer::isUnplacedNetlist() const
{
  bool has_logic_std_cell = false;
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->getMaster()->getType() == odb::dbMasterType::CORE) {
      if (inst->isPlaced()) {
        return false;
      }
      has_logic_std_cell = true;
    }
  }
  return has_logic_std_cell;
}

int Resizer::repairDesignBufferCount() const
{
  return repair_design_->insertedBufferCount();
}

float Resizer::getRerouteResistanceReduction()
{
  return kMinResistanceReduction;
}

bool Resizer::tryRerouteNet(const sta::Pin* drvr_pin)
{
  // Res-aware rerouting only makes sense with global-routing parasitics.
  if (estimate_parasitics_->getParasiticsSrc()
      != est::ParasiticsSrc::kGlobalRouting) {
    return false;
  }

  sta::Net* net = network_->net(drvr_pin);
  if (net == nullptr || dontTouch(drvr_pin)) {
    return false;
  }

  odb::dbNet* db_net = db_network_->flatNet(net);
  if (db_net == nullptr || db_net->isSpecial()) {
    return false;
  }

  // Already scheduled for res-aware routing in a prior iteration.
  if (global_router_->isNetResAware(db_net)) {
    return false;
  }

  // Unconstrained nets have no timing path; res-aware routing will waste
  // valuable resources.
  const sta::Slack slack = sta_->slack(graph_->pinDrvrVertex(drvr_pin), max_);
  if (slack == sta::INF) {
    return false;
  }

  // Short nets (<=3 gcells) have negligible resistance; skip the reroute.
  const int kShortNetGCellThreshold = 3;
  const int tile_size = global_router_->getTileSize();
  if (tile_size > 0) {
    const grt::NetRouteMap& routes = global_router_->getRoutes();
    auto it = routes.find(db_net);
    if (it != routes.end()) {
      int gcell_length = 0;
      for (const grt::GSegment& seg : it->second) {
        if (!seg.isVia()) {
          gcell_length += seg.length() / tile_size;
        }
      }
      if (gcell_length <= kShortNetGCellThreshold) {
        return false;
      }
    }
  }

  // Only reroute if moving to the lowest-resistance layer saves enough
  // resistance to justify the disruption.
  const float resistance = global_router_->getFRNetResistance(db_net);
  const float estimated_resistance
      = global_router_->getFRNetResistanceOnMinResistanceLayer(db_net);
  float reduction_ratio = 0.0f;
  if (resistance > 0.0f) {
    reduction_ratio = (resistance - estimated_resistance) / resistance;
  }

  if (reduction_ratio < kMinResistanceReduction) {
    return false;
  }

  global_router_->setResistanceAware(true);
  global_router_->addDirtyNet(db_net);
  global_router_->setNetIsResAware(db_net, true);
  estimate_parasitics_->parasiticsInvalid(db_net);

  debugPrint(logger_,
             utl::RSZ,
             "reroute",
             1,
             "RepairDesign rerouting net {} (resistance {} -> {} estimated)",
             db_net->getName(),
             resistance,
             estimated_resistance);
  return true;
}

void Resizer::repairNet(sta::Net* net,
                        double max_wire_length,
                        double slew_margin,
                        double cap_margin)
{
  resizePreamble();
  repair_design_->repairNet(net, max_wire_length, slew_margin, cap_margin);
}

void Resizer::repairClkNets(double max_wire_length)
{
  resizePreamble();

  if (clk_buffers_.empty()) {
    std::vector<std::string> inferred_buffers;
    inferClockBufferList(nullptr, inferred_buffers);  // update clk_buffers_
  }

  utl::SetAndRestore set_buffers(buffer_cells_, clk_buffers_);

  repair_design_->repairClkNets(max_wire_length);
}

////////////////////////////////////////////////////////////////

// Find inverters in the clock network and clone them next to the
// each register they drive.
void Resizer::repairClkInverters()
{
  initDesignArea();
  sta_->ensureLevelized();
  graph_ = sta_->graph();
  for (const sta::Instance* inv : findClkInverters()) {
    if (!dontTouch(inv)) {
      cloneClkInverter(const_cast<sta::Instance*>(inv));
    }
  }
}

class ClkArrivalSearchPred : public sta::EvalPred
{
 public:
  ClkArrivalSearchPred(const sta::StaState* sta) : EvalPred(sta) {}
  bool searchThru(sta::Edge* edge, const sta::Mode* mode) const override
  {
    const sta::TimingRole* role = edge->role();
    return (role->isWire() || role == sta::TimingRole::combinational())
           && EvalPred::searchThru(edge, mode);
  }
};

sta::InstanceSeq Resizer::findClkInverters()
{
  std::vector<std::pair<sta::Level, sta::Instance*>> inverters;
  ClkArrivalSearchPred srch_pred(this);
  std::vector<sta::Vertex*> seeds;
  for (sta::Clock* clk : sta_->cmdMode()->sdc()->clocks()) {
    for (const sta::Pin* pin : clk->leafPins()) {
      seeds.push_back(graph_->pinDrvrVertex(pin));
    }
  }
  dfsSearch(
      graph_,
      srch_pred,
      DfsDirection::kFanout,
      seeds,
      /*visit_seeds=*/true,
      [&](sta::Vertex* vertex) {
        const sta::Pin* pin = vertex->pin();
        sta::Instance* inst = network_->instance(pin);
        sta::LibertyCell* lib_cell = network_->libertyCell(inst);
        if (vertex->isDriver(network_) && lib_cell && lib_cell->isInverter()) {
          inverters.emplace_back(vertex->level(), inst);
          debugPrint(logger_,
                     RSZ,
                     "repair_clk_inverters",
                     2,
                     "inverter {}",
                     network_->pathName(inst));
        }
        return !vertex->isRegClk();
      });
  // cloneClkInverter moves an inverter's loads onto its input net, so an
  // upstream inverter must be cloned before the inverters it drives or it
  // gets cloned once per downstream clone instead of once per load.
  std::stable_sort(inverters.begin(),
                   inverters.end(),
                   [](const std::pair<sta::Level, sta::Instance*>& lhs,
                      const std::pair<sta::Level, sta::Instance*>& rhs) {
                     return lhs.first < rhs.first;
                   });
  sta::InstanceSeq clk_inverters;
  for (const auto& [level, inst] : inverters) {
    clk_inverters.emplace_back(inst);
  }
  return clk_inverters;
}

void Resizer::cloneClkInverter(sta::Instance* inv)
{
  sta::LibertyCell* inv_cell = network_->libertyCell(inv);
  sta::LibertyPort *in_port, *out_port;
  inv_cell->bufferPorts(in_port, out_port);
  sta::Pin* in_pin = network_->findPin(inv, in_port);
  sta::Pin* out_pin = network_->findPin(inv, out_port);
  sta::Net* in_net = db_network_->findFlatNet(in_pin);
  odb::dbNet* in_net_db = db_network_->findFlatDbNet(in_net);
  // The flat net includes loads beyond the inverter's module segment.
  sta::Net* out_net = db_network_->findFlatNet(out_pin);
  if (in_net && out_net && !dontTouch(out_net) && !dontTouch(in_net)) {
    // Check constraints before inserting clones so a skip leaves the netlist
    // intact.
    if (hasSdcConstraintBlockingRemoval(inv)) {
      logger_->warn(RSZ,
                    3250,
                    "repair_clock_inverters kept inverter {} because SDC "
                    "constrains the inverter, one of its pins, or the net "
                    "selected for removal.",
                    network_->pathName(inv));
      return;
    }
    std::string inv_name = network_->name(inv);
    odb::dbInst* db_inv = db_network_->staToDb(inv);
    // A flat link can retain module scopes while STA reports the full path.
    if (!db_network_->hasHierarchy()
        && db_inv->getModule() != block_->getTopModule()) {
      inv_name = block_->getBaseName(db_inv->getConstName());
    }
    // Collect every load, including top-level ports, before editing the net.
    std::vector<sta::Pin*> load_pins;
    sta::NetConnectedPinIterator* load_iter = network_->pinIterator(out_net);
    while (load_iter->hasNext()) {
      const sta::Pin* load_pin = load_iter->next();
      if (load_pin != out_pin) {
        load_pins.push_back(const_cast<sta::Pin*>(load_pin));
      }
    }
    delete load_iter;
    sta::NetTermIterator* term_iter = network_->termIterator(out_net);
    while (term_iter->hasNext()) {
      load_pins.push_back(network_->pin(term_iter->next()));
    }
    delete term_iter;

    // A protected load would make insertion fail after earlier loads changed.
    for (sta::Pin* load_pin : load_pins) {
      if (dontTouch(load_pin)) {
        logger_->warn(RSZ,
                      3251,
                      "repair_clock_inverters left inverter {} in the clock "
                      "tree because load {} is dont_touch.",
                      network_->pathName(inv),
                      network_->pathName(load_pin));
        return;
      }
    }

    // Insert each clone at its load, preserving the existing module ports.
    for (sta::Pin* load_pin : load_pins) {
      odb::Point clone_loc = network_->isTopLevelPort(load_pin)
                                 ? db_network_->location(out_pin)
                                 : db_network_->location(load_pin);
      sta::Instance* clone = insertBufferBeforeLoad(
          load_pin,
          inv_cell,
          &clone_loc,
          inv_name.c_str(),
          kDefaultNetBaseName,
          odb::dbNameUniquifyType::ALWAYS_WITH_UNDERSCORE);
      journalMakeBuffer(clone);
      odb::dbNet* clone_out_net_db
          = db_network_->flatNet(network_->findPin(clone, out_port));
      clone_out_net_db->setSigType(in_net_db->getSigType());
    }

    // Merge the original inverter's output hierarchy into its input net.
    if (!removeBuffer(inv)) {
      logger_->error(
          RSZ,
          3249,
          "Could not remove clock inverter {} after cloning its loads.",
          network_->pathName(inv));
    }
  }
}

////////////////////////////////////////////////////////////////

std::string Resizer::resolvePathGroup(const char* path_group)
{
  return rsz::resolvePathGroupName(this, path_group);
}

bool Resizer::repairSetup(double setup_margin,
                          double repair_tns_end_percent,
                          int max_passes,
                          int max_iterations,
                          int max_repairs_per_pass,
                          bool match_cell_footprint,
                          bool verbose,
                          const std::vector<MoveType>& sequence,
                          const char* phases,
                          const char* path_group,
                          bool skip_pin_swap,
                          bool skip_gate_cloning,
                          bool skip_size_down_fanout,
                          bool skip_buffering,
                          bool skip_buffer_removal,
                          bool skip_buffer_to_inverters,
                          bool skip_last_gasp,
                          bool skip_vt_swap,
                          bool skip_crit_vt_swap,
                          RepairEffort effort,
                          int profile_mode,
                          const char* profile_dir)
{
  // Checked here, so every command that reaches repairSetup() is covered.
  if (profile_mode < 0 || profile_mode > 3) {
    logger_->error(RSZ, 3243, "-profile_mode must be 0, 1, 2 or 3.");
  }

  utl::Timer timer;
  OptimizerRunConfig config;
  // Freeze Tcl-facing repair setup knobs before policy dispatch.
  config.setup_slack_margin = setup_margin;
  config.repair_tns_end_percent = repair_tns_end_percent;
  config.max_passes = max_passes;
  config.max_iterations = max_iterations;
  config.max_repairs_per_pass = max_repairs_per_pass;
  config.match_cell_footprint = match_cell_footprint;
  config.verbose = verbose;
  config.sequence = sequence;
  config.phases = phases != nullptr ? phases : "";
  config.skip_pin_swap = skip_pin_swap;
  config.skip_gate_cloning = skip_gate_cloning;
  config.skip_size_down_fanout = skip_size_down_fanout;
  config.skip_buffering = skip_buffering;
  config.skip_buffer_removal = skip_buffer_removal;
  config.skip_buffer_to_inverters = skip_buffer_to_inverters;
  config.skip_last_gasp = skip_last_gasp;
  config.skip_vt_swap = skip_vt_swap;
  config.skip_crit_vt_swap = skip_crit_vt_swap;
  config.effort = effort;
  config.profile_mode = profile_mode;
  config.profile_dir = profile_dir != nullptr ? profile_dir : "";

  // Scoped so a -path_group restriction never leaks past this command.
  utl::SetAndRestore<std::string> path_group_override(
      path_group_, path_group != nullptr ? path_group : "");

  rsz::Optimizer optimizer(this);
  optimizer.configure(config);
  bool result = optimizer.run();
  logger_->info(RSZ, 505, "Runtime: {:.2f}s", timer.elapsed());
  return result;
}

namespace {

// Brings the VT budgets down, cheapest swaps first: a run within the setup
// contract, then one that lets every endpoint fall to the setup WS and lowers
// that floor while it stalls.  True when the second run ran.
bool lowerVtBudgets(Resizer& resizer, OptimizerRunConfig config)
{
  sta::dbSta* sta = resizer.sta();
  const sta::MinMax* max = sta::MinMax::max();
  const sta::Slack ws_before = sta->worstSlack(max);
  const sta::Slack tns_before = sta->totalNegativeSlack(max);
  VtBudgetCounts counts(config.vt_budgets, false);
  const auto run = [&] {
    Optimizer optimizer(&resizer);
    optimizer.configure(config);
    optimizer.run();
    counts.count(resizer);
    return counts.met();
  };

  config.vt_budget_run = true;
  bool relaxed_setup = false;
  if (!run()) {
    // Past the contract, allow every endpoint to fall to the setup worst slack.
    relaxed_setup = true;
    config.vt_budget_ws = sta::delayAsFloat(sta->worstSlack(max));
    run();
  }

  const sta::Unit* time_unit = sta->units()->timeUnit();
  resizer.logger()->info(
      utl::RSZ,
      3270,
      "VT budget runs: setup WS {} -> {}{}, TNS {} -> {}{}.",
      time_unit->asString(sta::delayAsFloat(ws_before)),
      time_unit->asString(sta::delayAsFloat(sta->worstSlack(max))),
      time_unit->scaleAbbrevSuffix(),
      time_unit->asString(sta::delayAsFloat(tns_before)),
      time_unit->asString(sta::delayAsFloat(sta->totalNegativeSlack(max))),
      time_unit->scaleAbbrevSuffix());
  return relaxed_setup;
}

}  // namespace

void Resizer::repairPower(const double setup_margin,
                          const double hold_margin,
                          const bool verbose,
                          const std::vector<VtBudget>& vt_budgets)
{
  utl::Timer timer;
  const auto design_power = [this] {
    sta::PowerResult total, sequential, combinational, clock, macro, pad;
    sta_->power(
        sta_->cmdScene(), total, sequential, combinational, clock, macro, pad);
    return total;
  };
  const sta::PowerResult before = design_power();
  logger_->info(RSZ,
                3260,
                "Power before: internal {:.4g} W, switching {:.4g} W, leakage "
                "{:.4g} W, total {:.4g} W.",
                before.internal(),
                before.switching(),
                before.leakage(),
                before.total());

  // Cell swaps preserve area; temporarily clear any max_area_ limit left by
  // earlier commands for both Tcl and C++/Python callers.
  utl::SetAndRestore<double> max_area_guard(max_area_, 0.0);

  // Run preamble before initial VT budget counting so checkLibertyForAllCorners
  // marks missing-corner cells dont_use before VT equivalence tables are built.
  runRepairSetupPreamble();

  auto entry_contract
      = std::make_shared<TimingContract>(TimingContract::measure(sta_));

  OptimizerRunConfig config;
  config.setup_slack_margin = setup_margin;
  config.hold_slack_margin = hold_margin;
  config.repair_power = true;
  config.power_entry_contract = entry_contract;
  config.verbose = verbose;
  config.phases = "POWER";
  config.vt_budgets = vt_budgets;
  VtBudgetCounts budget_counts(vt_budgets, false);
  budget_counts.count(*this);
  reportVtBudgets(*this, budget_counts, false);
  if (!budget_counts.met()) {
    config.vt_budget_relaxed_setup = lowerVtBudgets(*this, config);
  }
  rsz::Optimizer optimizer(this);
  optimizer.configure(config);
  optimizer.run();
  budget_counts.count(*this);
  reportVtBudgets(*this, budget_counts, true);

  logger_->info(RSZ, 508, "Runtime: {:.2f}s", timer.elapsed());
  // The swaps invalidate the activities, and propagating them again is slow
  // on large designs.
  if (verbose) {
    const sta::PowerResult after = design_power();
    logger_->info(RSZ,
                  3261,
                  "Power after: internal {:.4g} W, switching {:.4g} W, leakage "
                  "{:.4g} W, total {:.4g} W.",
                  after.internal(),
                  after.switching(),
                  after.leakage(),
                  after.total());
  }
}

void Resizer::reportSwappablePins()
{
  resizePreamble();
  std::unique_ptr<sta::LibertyLibraryIterator> library_iter(
      db_network_->libertyLibraryIterator());
  while (library_iter->hasNext()) {
    sta::LibertyLibrary* library = library_iter->next();
    sta::LibertyCellIterator cell_iter(library);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* cell = cell_iter.next();
      sta::LibertyCellPortIterator port_iter(cell);
      while (port_iter.hasNext()) {
        sta::LibertyPort* port = port_iter.next();
        if (!port->direction()->isInput()) {
          continue;
        }

        const LibertyPortVec ports = equivalentSwapInputs(logger_, cell, port);
        std::ostringstream port_names;
        for (sta::LibertyPort* equiv_port : ports) {
          port_names << ' ' << equiv_port->name();
        }
        logger_->report(
            "{}/{} ->{}", cell->name(), port->name(), port_names.str());
      }
    }
  }
}

void Resizer::repairSetup(const sta::Pin* end_pin)
{
  resizePreamble();
  rsz::Optimizer optimizer(this);
  static_cast<void>(optimizer.repairSetup(end_pin));
}

void Resizer::rebufferNet(const sta::Pin* drvr_pin)
{
  resizePreamble();
  rebuffer_->rebufferNet(drvr_pin);
}

////////////////////////////////////////////////////////////////

bool Resizer::repairHold(const RepairHoldOptions& options)
{
  utl::Timer timer;
  utl::SetAndRestore set_match_footprint(match_cell_footprint_,
                                         options.match_cell_footprint);
  // Scoped so a -path_group restriction never leaks past this command.
  utl::SetAndRestore<std::string> path_group_override(
      path_group_, options.path_group != nullptr ? options.path_group : "");
  bool result = false;
  std::vector<std::string> phase_tokens;
  if (options.phases != nullptr && options.phases[0] != '\0') {
    phase_tokens = sta::parseTokens(options.phases);
    if (phase_tokens.empty()) {
      logger_->error(
          RSZ,
          3291,
          "No hold phase names specified. Valid hold phase names are: "
          "LEGACY, PARALLEL_EVAL");
    }
    for (const std::string& token : phase_tokens) {
      if (token != "LEGACY" && token != "PARALLEL_EVAL") {
        logger_->error(
            RSZ,
            3292,
            "Unknown hold phase name '{}'. Valid hold phase names are: "
            "LEGACY, PARALLEL_EVAL",
            token);
      }
    }
  } else {
    phase_tokens.emplace_back("LEGACY");
  }
  for (const std::string& token : phase_tokens) {
    if (token == "PARALLEL_EVAL") {
      if (options.profile_mode < 0 || options.profile_mode > 3) {
        logger_->error(RSZ, 3290, "-profile_mode must be 0, 1, 2 or 3.");
      }
      OptimizerRunConfig config;
      config.setup_slack_margin = options.setup_margin;
      config.hold_slack_margin = options.hold_margin;
      config.allow_setup_violations = options.allow_setup_violations;
      config.max_buffer_percent = options.max_buffer_percent;
      config.repair_hold = true;
      config.max_passes = options.max_passes;
      config.max_iterations = options.max_iterations;
      config.match_cell_footprint = options.match_cell_footprint;
      config.verbose = options.verbose;
      config.skip_vt_swap = options.skip_vt_swap;
      config.skip_buffering = options.skip_buffering;
      config.profile_mode = options.profile_mode;
      config.profile_dir
          = options.profile_dir != nullptr ? options.profile_dir : "";
      config.phases = "PARALLEL_EVAL";
      rsz::Optimizer optimizer(this);
      optimizer.configure(config);
      result |= optimizer.run();
    } else {
      resizePreamble();
      if (shouldLegalize()) {
        opendp_->initMacrosAndGrid();
      }
      result |= repair_hold_->repairHold(options.setup_margin,
                                         options.hold_margin,
                                         options.allow_setup_violations,
                                         options.max_buffer_percent,
                                         options.max_passes,
                                         options.max_iterations,
                                         options.verbose);
    }
  }
  logger_->info(RSZ, 506, "Runtime: {:.2f}s", timer.elapsed());
  return result;
}

bool Resizer::repairHold(
    double setup_margin,
    double hold_margin,
    bool allow_setup_violations,
    // Max buffer count as percent of design instance count.
    float max_buffer_percent,
    int max_passes,
    int max_iterations,
    bool match_cell_footprint,
    bool verbose,
    const char* path_group)
{
  return repairHold(RepairHoldOptions{
      .setup_margin = setup_margin,
      .hold_margin = hold_margin,
      .allow_setup_violations = allow_setup_violations,
      .max_buffer_percent = max_buffer_percent,
      .max_passes = max_passes,
      .max_iterations = max_iterations,
      .match_cell_footprint = match_cell_footprint,
      .verbose = verbose,
      .path_group = path_group,
  });
}

void Resizer::repairHold(const sta::Pin* end_pin,
                         double setup_margin,
                         double hold_margin,
                         bool allow_setup_violations,
                         float max_buffer_percent,
                         int max_passes)
{
  resizePreamble();
  repair_hold_->repairHold(end_pin,
                           setup_margin,
                           hold_margin,
                           allow_setup_violations,
                           max_buffer_percent,
                           max_passes);
}

int Resizer::holdBufferCount() const
{
  return repair_hold_->holdBufferCount();
}

void Resizer::setHoldBufferCount(const int count)
{
  repair_hold_->setHoldBufferCount(count);
}

sta::LibertyCell* Resizer::findHoldBuffers(sta::LibertyCellSeq& hold_buffers,
                                           const bool error_if_none)
{
  return repair_hold_->findHoldBuffers(hold_buffers, error_if_none);
}

bool Resizer::isClockTreeDriver(const sta::Pin* drvr_pin)
{
  return repair_hold_->isClockTreeDriver(drvr_pin);
}

void Resizer::invalidateClockTreePins()
{
  repair_hold_->invalidateClockTreePins();
}

////////////////////////////////////////////////////////////////
bool Resizer::recoverPower(float recover_power_percent,
                           bool match_cell_footprint,
                           bool verbose)
{
  utl::Timer timer;
  utl::SetAndRestore set_match_footprint(match_cell_footprint_,
                                         match_cell_footprint);
  resizePreamble();
  if (shouldLegalize()) {
    opendp_->initMacrosAndGrid();
  }
  bool result = recover_power_->recoverPower(recover_power_percent, verbose);
  logger_->info(RSZ, 507, "Runtime: {:.2f}s", timer.elapsed());
  return result;
}
////////////////////////////////////////////////////////////////
void Resizer::swapArithModules(int path_count,
                               const std::string& target,
                               float slack_margin)
{
  resizePreamble();
  if (shouldLegalize()) {
    opendp_->initMacrosAndGrid();
  }
  est::IncrementalParasiticsGuard guard(estimate_parasitics_);
  if (swap_arith_modules_->replaceArithModules(
          path_count, target, slack_margin)) {
    // Update levels and parasitics
    // - Note that updateParasitics() requires correct levels
    sta_->ensureLevelized();
    estimate_parasitics_->updateParasitics();

    // Module swap requires constant propagation and full update timing because
    // it changes many cell instances and incremental update of STA data
    // structure is incomplete.
    sta_->clearLogicConstants();
    sta_->updateTiming(true);
    sta_->findRequireds();  // Recompute timing
  }
}

////////////////////////////////////////////////////////////////
// Useful-skew budgeting. STA→LP glue: enumerate register CK pins on ideal
// clocks, walk endpoint paths to collect setup/hold edges with initial
// slacks, hand to the min-perturbation LP, and emit set_clock_latency on
// the resulting schedule. See doc/useful_skew.md.
void Resizer::computeSkewBudget(const SkewBudgetOptions& opts)
{
  initBlock();
  sta_->findRequireds();

  // 1. Enumerate registers. Each register contributes one schedule
  // variable indexed by its CK pin. Both clocking regimes work:
  //   - ideal: set_clock_latency on the pin defines the flop's clock
  //     arrival outright (pre-CTS budgeting);
  //   - propagated: a pin-level set_clock_latency *replaces* the
  //     propagated arrival, so seeding initial_latency with the measured
  //     arrival (step 3) makes the annotation a faithful "+t_i on top of
  //     the real tree" (post-CTS budgeting — the regime CTS uses, since
  //     only there do tree insertion delay and natural skew appear in
  //     the slacks the LP optimizes).
  std::vector<const sta::Pin*> ck_pins;
  std::vector<sta::Clock*> ck_clocks;
  std::vector<bool> ck_propagated;
  std::unordered_map<const sta::Pin*, int> ck_to_idx;
  std::unordered_map<const sta::Instance*, int> inst_to_idx;

  std::unique_ptr<sta::LeafInstanceIterator> inst_iter{
      network_->leafInstanceIterator()};
  while (inst_iter->hasNext()) {
    sta::Instance* inst = inst_iter->next();
    sta::LibertyCell* lib_cell = network_->libertyCell(inst);
    if (!lib_cell || !lib_cell->hasSequentials()) {
      continue;
    }
    // Locate a register clock pin on this instance.
    const sta::Pin* ck_pin = nullptr;
    std::unique_ptr<sta::InstancePinIterator> pin_iter{
        network_->pinIterator(inst)};
    while (pin_iter->hasNext()) {
      const sta::Pin* p = pin_iter->next();
      sta::LibertyPort* port = network_->libertyPort(p);
      if (port && port->isRegClk()) {
        ck_pin = p;
        break;
      }
    }
    if (!ck_pin) {
      continue;
    }
    sta::ClockSet clks = sta_->clocks(ck_pin, sta_->cmdMode());
    sta::Clock* pin_clk = nullptr;
    bool propagated = true;
    for (sta::Clock* clk : clks) {
      if (!clk->isPropagated()) {
        pin_clk = clk;
        propagated = false;
        break;
      }
      if (pin_clk == nullptr) {
        pin_clk = clk;
      }
    }
    if (!pin_clk) {
      continue;
    }
    const int idx = static_cast<int>(ck_pins.size());
    ck_pins.push_back(ck_pin);
    ck_clocks.push_back(pin_clk);
    ck_propagated.push_back(propagated);
    ck_to_idx[ck_pin] = idx;
    inst_to_idx[inst] = idx;
  }

  if (ck_pins.empty()) {
    logger_->info(utl::RSZ,
                  600,
                  "compute_skew_budget: no clocked registers; "
                  "nothing to do.");
    return;
  }

  // 2. Configure the LP.
  SkewLPSolver::Options solver_opts;
  // 0 ⇒ default Δ_max := 15% of the minimum clock period.
  if (opts.max_skew > 0.0f) {
    solver_opts.max_skew = opts.max_skew;
  } else {
    float min_period = 0.0f;
    for (sta::Clock* clk : ck_clocks) {
      const float p = clk->period();
      if (p > 0.0f && (min_period == 0.0f || p < min_period)) {
        min_period = p;
      }
    }
    solver_opts.max_skew = (min_period > 0.0f) ? 0.15f * min_period : 200e-12f;
  }
  solver_opts.hold_margin = opts.hold_margin;
  solver_opts.one_sided = opts.one_sided;
  solver_opts.target_wns = 0.0f;
  solver_opts.wns_tolerance = 1e-12f;

  // Sentinel "ground" register pinned at t = 0, used for fixed-time path
  // boundaries: input-port launches (set_input_delay), output-port captures
  // (set_output_delay), and any clock seed pin that isn't a register CK in
  // our index. Without this, port-touching paths would be invisible to the
  // LP and the LP would happily shift register clocks in ways that worsen
  // their slacks.
  const int kGround = static_cast<int>(ck_pins.size());

  // 3. Save initial (pre-LP) clock latencies. Final emission writes
  //    (initial + LP shift) so we preserve the design's nominal clock
  //    arrival on top of the LP's per-register adjustment.
  //
  //    Propagated pins: a pre-existing pin annotation is a stale fiction
  //    from an earlier (pre-CTS) budgeting run — remove it so the
  //    measured arrival below reflects the real tree, and seed
  //    initial_latency with that arrival (the pin annotation *replaces*
  //    the propagated value when applied).
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  const sta::RiseFall* rf_rise = sta::RiseFall::rise();
  const sta::MinMax* mm_max = sta::MinMax::max();
  bool removed_stale = false;
  for (int i = 0; i < static_cast<int>(ck_pins.size()); ++i) {
    if (!ck_propagated[i]) {
      continue;
    }
    float val = 0.0f;
    bool exists = false;
    sdc->clockLatency(ck_clocks[i], ck_pins[i], rf_rise, mm_max, val, exists);
    if (exists) {
      sta_->removeClockLatency(ck_clocks[i], ck_pins[i], sdc);
      removed_stale = true;
    }
  }
  if (removed_stale) {
    sta_->findRequireds();
  }
  std::vector<float> initial_latency(ck_pins.size(), 0.0f);
  // Full original pin-level latency per (rise/fall, min/max) so an asymmetric
  // annotation is restored exactly instead of being collapsed to one value.
  // initial_latency[] keeps only the rise/max baseline the LP shifts.
  using PinLatency = std::array<std::array<float, 2>, 2>;
  using PinLatencySet = std::array<std::array<bool, 2>, 2>;
  std::vector<PinLatency> orig_pin_latency(ck_pins.size(), PinLatency{});
  std::vector<PinLatencySet> orig_pin_latency_set(ck_pins.size(),
                                                  PinLatencySet{});
  // A pin-level set_propagated_clock is mutually exclusive with
  // set_clock_latency on the same pin, so the LP's setClockLatency calls below
  // strip it. Capture it here (before the cutting-plane loop) so
  // restore_pin_latency can re-apply it afterwards.
  std::vector<bool> orig_pin_propagated(ck_pins.size(), false);
  std::vector<bool> pin_at_applied(ck_pins.size(), false);
  std::vector<bool> pin_modified(ck_pins.size(), false);
  for (int i = 0; i < static_cast<int>(ck_pins.size()); ++i) {
    // Read the raw SDC annotation (the source of truth setClockLatency
    // strips), not Sta::isPropagatedClock, which queries the derived clock
    // network and is not current here.
    orig_pin_propagated[i] = sdc->isPropagatedClock(ck_pins[i]);
    if (ck_propagated[i]) {
      // Max rise *clock-path* arrival at the CK pin. Sta::arrival()
      // would take the max over every tag, including non-clock paths
      // (e.g. through a clock gate's enable), which can sit a full data
      // path later than the real clock arrival.
      float clk_arrival = 0.0f;
      sta::Vertex* ck_vertex = sta_->graph()->pinLoadVertex(ck_pins[i]);
      if (ck_vertex != nullptr) {
        sta::VertexPathIterator path_iter(
            ck_vertex, sta::RiseFall::rise(), mm_max, sta_);
        while (path_iter.hasNext()) {
          sta::Path* path = path_iter.next();
          if (path->isClock(sta_)) {
            clk_arrival
                = std::max(clk_arrival, static_cast<float>(path->arrival()));
          }
        }
      }
      initial_latency[i] = clk_arrival;
      debugPrint(logger_,
                 utl::RSZ,
                 "skew_budget",
                 1,
                 "propagated initial latency {} = {}",
                 network_->pathName(ck_pins[i]),
                 delayAsString(initial_latency[i], 3, sta_));
      continue;
    }
    float val = 0.0f;
    bool exists = false;
    sdc->clockLatency(ck_clocks[i], ck_pins[i], rf_rise, mm_max, val, exists);
    if (!exists) {
      sdc->clockLatency(ck_clocks[i], rf_rise, mm_max, val, exists);
    }
    initial_latency[i] = val;
    bool already_at_initial = !orig_pin_propagated[i];
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      for (const sta::MinMax* mm : sta::MinMax::range()) {
        float lat = 0.0f;
        bool lat_exists = false;
        sdc->clockLatency(ck_clocks[i], ck_pins[i], rf, mm, lat, lat_exists);
        orig_pin_latency_set[i][rf->index()][mm->index()] = lat_exists;
        orig_pin_latency[i][rf->index()][mm->index()] = lat;
        if (already_at_initial) {
          float any_lat = 0.0f;
          bool any_exists = false;
          sdc->clockLatency(nullptr, ck_pins[i], rf, mm, any_lat, any_exists);
          if (any_exists) {
            already_at_initial = false;
          } else if (lat_exists) {
            already_at_initial = (lat == initial_latency[i]);
          } else {
            float clk_lat = 0.0f;
            bool clk_exists = false;
            sdc->clockLatency(ck_clocks[i], rf, mm, clk_lat, clk_exists);
            already_at_initial
                = ((clk_exists ? clk_lat : 0.0f) == initial_latency[i]);
          }
        }
      }
    }
    pin_at_applied[i] = already_at_initial;
  }

  // 4. Cutting-plane iteration.
  //
  // Per-iteration:
  //   a. Apply current_t as set_clock_latency on every register CK pin.
  //   b. Re-run findRequireds() so STA's path ends reflect the new
  //      arrival times.
  //   c. Enumerate worst endpoint paths cheaply with VertexPathIterator.
  //      Optionally run bounded endpoint-local findPathEnds on the worst
  //      setup endpoints to expose near-critical alternatives without a
  //      full-design path-enumeration pass. Recover slack_initial =
  //      slack_now − Δ(t) and dedup into the global edge set.
  //   d. Build the LP from the full edge set and solve.
  //   e. Record the iteration as a row in the progress table.
  //   f. Stop when an iteration adds no new edges (the LP has seen every
  //      path the design holds) — or after max_iterations.
  //
  // Launch register identification walks the data path back through
  // Path::prevPath() and matches the first vertex whose pin's instance
  // is a known register other than the capture's. The depth cap guards
  // against pathological topologies (or path representations) that
  // could loop indefinitely; real register-to-register hop counts are
  // in the tens, so 4 k is a safe ceiling.
  constexpr int kMaxPrevWalk = 4096;
  auto find_launch_idx = [&](const sta::Path* p, int cap_idx) -> int {
    const sta::Path* cur = p->prevPath();
    for (int depth = 0; cur != nullptr && depth < kMaxPrevWalk; ++depth) {
      const sta::Pin* pin = cur->pin(this);
      if (pin) {
        const sta::Instance* inst = network_->instance(pin);
        if (inst) {
          auto it = inst_to_idx.find(inst);
          if (it != inst_to_idx.end() && it->second != cap_idx) {
            return it->second;
          }
        }
      }
      cur = cur->prevPath();
    }
    return kGround;
  };

  // (launch, capture, is_setup, frozen) — frozen only ever true for setup
  using EdgeKey = std::tuple<int, int, bool, bool>;
  std::map<EdgeKey, float> edge_slacks;  // → slack_initial (at t=0)

  std::vector<float> current_t(ck_pins.size(), 0.0f);
  std::vector<float> final_t = current_t;
  SkewLPSolver::Result final_result;
  final_result.status = SkewLPSolver::Status::kOptimal;
  int total_ends_seen = 0;
  int total_augment_ends_seen = 0;
  int total_augment_endpoints = 0;

  // Snapshot the pre-LP STA WNS / TNS so we can compare convergence
  // against reality at the end and roll back if the LP made the design
  // worse — useful skew is supposed to *improve* QoR, so degrading
  // shifts should be silently rejected rather than annotated.
  sta_->findRequireds();
  const float initial_sta_wns
      = static_cast<float>(sta_->worstSlack(sta::MinMax::max()));
  const float initial_sta_tns
      = static_cast<float>(sta_->totalNegativeSlack(sta::MinMax::max()));
  const float initial_sta_hold_wns
      = static_cast<float>(sta_->worstSlack(sta::MinMax::min()));
  const float initial_sta_hold_tns
      = static_cast<float>(sta_->totalNegativeSlack(sta::MinMax::min()));

  const int max_iters = std::max(1, opts.max_iterations);
  // One batched findPathEnds augmentation pass at iter 0, restricted to
  // the critical endpoint set discovered by the VertexPathIterator walk
  // (via setup_endpoint_slacks). Caps:
  //   - augment_paths_per_endpoint: per-endpoint depth (from opts).
  //   - kAugmentGroupCap: global PathEnd materialisation cap.
  // Disabled when opts.paths_per_endpoint == 0.
  constexpr int kAugmentGroupCap = 50000;
  constexpr int kAugmentMaxPathsPerEndpoint = 200;
  const int augment_paths_per_endpoint
      = std::clamp(opts.paths_per_endpoint, 0, kAugmentMaxPathsPerEndpoint);
  if (opts.paths_per_endpoint > kAugmentMaxPathsPerEndpoint) {
    logger_->warn(
        utl::RSZ,
        601,
        "compute_skew_budget: -paths_per_endpoint {} clamped to {} (the "
        "augmentation pass cap).",
        opts.paths_per_endpoint,
        kAugmentMaxPathsPerEndpoint);
  }
  logger_->report("compute_skew_budget cutting-plane:");
  logger_->report(
      " iter | new edges | total edges |   LP WNS |   LP TNS |  STA WNS |  STA "
      "TNS");
  logger_->report(
      "------+-----------+-------------+----------+----------+----------+------"
      "----");

  int total_skipped_slack = 0;
  std::vector<float> applied_t(ck_pins.size(), 0.0f);
  auto apply_latencies = [&](const std::vector<float>& ts) {
    for (int i = 0; i < static_cast<int>(ck_pins.size()); ++i) {
      const float ti = ts.empty() ? 0.0f : ts[i];
      if (!pin_at_applied[i] || ti != applied_t[i]) {
        sta_->setClockLatency(ck_clocks[i],
                              const_cast<sta::Pin*>(ck_pins[i]),
                              sta::RiseFallBoth::riseFall(),
                              sta::MinMaxAll::all(),
                              initial_latency[i] + ti,
                              sdc);
        applied_t[i] = ti;
        pin_at_applied[i] = true;
        pin_modified[i] = true;
      }
    }
  };
  for (int iter = 0; iter < max_iters; ++iter) {
    // a/b: apply changed latencies and refresh STA.
    apply_latencies(current_t);
    sta_->findRequireds();

    // Pre-iter STA state. Used both for the slack filter in this
    // iteration's enumeration and for the diagnostic row printed below.
    const sta::Slack sta_wns_iter = sta_->worstSlack(sta::MinMax::max());
    const sta::Slack sta_tns_iter
        = sta_->totalNegativeSlack(sta::MinMax::max());

    // Adaptive slack filter: a path with slack_now > S_now cannot bind
    // the LP (its slack_initial > max(0, WNS) + 2·max_skew, beyond the
    // union of WNS-bounding and TNS-opportunity regions even under the
    // worst-case |t_j − t_i| envelope of 2·max_skew). Drop it.
    //
    // With VertexPathIterator this is a post-walk filter — STA still
    // iterates over comfortable paths, we just skip the dedup and LP
    // append. Cheap enough that empirically it doesn't materially
    // change runtime, but it shrinks the LP edge set on heavily
    // over-met endpoints.
    const float max_skew_iter = solver_opts.max_skew;
    const float S_now = std::max(0.0f, static_cast<float>(sta_wns_iter))
                        + 4.0f * max_skew_iter;
    const float setup_enum_threshold = std::min(
        S_now,
        std::max(0.0f, static_cast<float>(sta_wns_iter) + opts.edge_threshold));
    const float hold_enum_threshold
        = opts.hold_margin + 2.0f * max_skew_iter + opts.edge_threshold;
    std::unordered_map<const sta::Pin*, float> setup_endpoint_slacks;
    std::unordered_map<const sta::Pin*, float> hold_endpoint_slacks;

    // c: enumerate and dedup using VertexPathIterator at each endpoint.
    // VertexPathIterator gives one path per (endpoint, tag) — the worst
    // arrival under the current t shifts. Across iterations, as shifts
    // move which launch is the "worst" at each endpoint, the cutting
    // plane naturally discovers a diverse set of (launch, capture)
    // pairs.
    //
    // A full-design findPathEnds pass at iter 0 with wide slack_max was
    // tried and proved intractable (~7 h on a 37 k-register design); the
    // iter-0 augmentation pass below uses findPathEnds restricted to the
    // critical endpoint set discovered by this walk, capping enumeration
    // cost while still exposing near-critical alternative launches that
    // VertexPathIterator's worst-per-tag rule hides.
    //
    // Hold-preservation invariant: paths with slack_now > S_now are
    // dropped here, but S_now = max(0, WNS) + 4·max_skew bounds how far
    // any LP shift can degrade hold slack (the LP envelope of
    // |t_i − t_j| is 2·max_skew). So a hold edge with slack > S_now
    // cannot be pushed below S_now − 2·max_skew ≥ 2·max_skew > 0 — it
    // cannot become a violation, and dropping it from the LP is safe.
    int new_edges = 0;
    int iter_skipped_slack = 0;
    // Per-endpoint worst setup/hold slack, computed via Sta::slack before
    // any stored-path walk. The call matters beyond the filter below: it
    // runs findRequired(vertex), materializing per-path required times —
    // without it, tags skipped by bulk required propagation hold
    // required = 0 and report slack = −arrival.
    std::unordered_map<const sta::Vertex*, std::pair<sta::Slack, sta::Slack>>
        endpoint_worst_slack;
    auto record_path = [&](const sta::Path* path, bool is_setup) {
      total_ends_seen++;
      const sta::Slack slack_now = path->slack(this);
      if (slack_now >= sta::INF) {
        return;
      }
      if (static_cast<float>(slack_now) > S_now) {
        ++iter_skipped_slack;
        return;
      }
      // Genuineness filter. No genuine path lies below its endpoint's
      // worst slack (the worst is the min over valid paths), so anything
      // below it is a stale-required artifact — drop it rather than let
      // it drive phase-1 ε hundreds of ps below the real WNS (1 ps
      // tolerance for recompute noise).
      sta::Vertex* end_vertex = path->vertex(this);
      const auto worst_it = endpoint_worst_slack.find(end_vertex);
      if (worst_it != endpoint_worst_slack.end()) {
        const sta::Slack end_worst
            = is_setup ? worst_it->second.first : worst_it->second.second;
        if (static_cast<float>(slack_now)
            < static_cast<float>(end_worst) - 1e-12f) {
          return;
        }
      }
      const sta::Pin* end_pin = path->pin(this);
      if (!end_pin) {
        return;
      }
      if (is_setup && static_cast<float>(slack_now) <= setup_enum_threshold) {
        auto [cand_it, inserted] = setup_endpoint_slacks.emplace(
            end_pin, static_cast<float>(slack_now));
        if (!inserted && static_cast<float>(slack_now) < cand_it->second) {
          cand_it->second = static_cast<float>(slack_now);
        }
      }
      if (!is_setup && static_cast<float>(slack_now) <= hold_enum_threshold) {
        auto [cand_it, inserted] = hold_endpoint_slacks.emplace(
            end_pin, static_cast<float>(slack_now));
        if (!inserted && static_cast<float>(slack_now) < cand_it->second) {
          cand_it->second = static_cast<float>(slack_now);
        }
      }
      const sta::Instance* end_inst = network_->instance(end_pin);
      int cap_idx = kGround;
      if (end_inst) {
        auto it = inst_to_idx.find(end_inst);
        if (it != inst_to_idx.end()) {
          cap_idx = it->second;
        }
      }
      const int launch_idx = find_launch_idx(path, cap_idx);
      if (launch_idx == kGround && cap_idx == kGround) {
        return;
      }
      if (launch_idx != kGround && cap_idx != kGround) {
        const sta::ClockEdge* ce = path->clkEdge(this);
        if (!ce || ce->clock() != ck_clocks[cap_idx]) {
          return;
        }
      }
      // Recover slack_initial from the current (shifted) slack:
      //   setup: slack_new = slack_initial + (t[j] − t[i])
      //   hold : slack_new = slack_initial + (t[i] − t[j])
      const float ti = (launch_idx < static_cast<int>(current_t.size()))
                           ? current_t[launch_idx]
                           : 0.0f;
      const float tj = (cap_idx < static_cast<int>(current_t.size()))
                           ? current_t[cap_idx]
                           : 0.0f;
      const float adj = is_setup ? (tj - ti) : (ti - tj);
      const float slack_initial = static_cast<float>(slack_now) - adj;
      // Setup endpoints that are neither ports nor sequential-cell pins
      // are clock-network integrity checks (clock-gating setup at a
      // combinational gate input). Their slack sits in a path group
      // worstSlack doesn't report and no register schedule can fix it —
      // freeze such edges to a don't-worsen constraint instead of
      // letting one drag phase-1 ε hundreds of ps below the real WNS.
      bool frozen = false;
      if (is_setup) {
        const bool is_port = network_->isTopLevelPort(end_pin);
        sta::LibertyCell* end_cell
            = end_inst ? network_->libertyCell(end_inst) : nullptr;
        const bool is_seq = end_cell && end_cell->hasSequentials();
        frozen = !is_port && !is_seq;
      }
      EdgeKey key{launch_idx, cap_idx, is_setup, frozen};
      auto it = edge_slacks.find(key);
      if (it == edge_slacks.end()) {
        edge_slacks.emplace(key, slack_initial);
        ++new_edges;
      } else if (slack_initial < it->second) {
        it->second = slack_initial;
      }
    };

    auto enumerate_paths_batched = [&](sta::PinSet* to_pins,
                                       bool is_setup,
                                       int group_path_count,
                                       int endpoint_path_count,
                                       float slack_max) {
      sta::ExceptionTo* to = nullptr;
      if (to_pins != nullptr) {
        to = sdc->makeExceptionTo(to_pins,
                                  nullptr,
                                  nullptr,
                                  sta::RiseFallBoth::riseFall(),
                                  sta::RiseFallBoth::riseFall());
      }
      sta::StringSeq group_names;
      sta::PathEndSeq path_ends = sta_->search()->findPathEnds(
          nullptr,
          nullptr,
          to,
          false,
          sta_->scenes(),
          is_setup ? sta::MinMaxAll::max() : sta::MinMaxAll::min(),
          group_path_count,
          endpoint_path_count,
          /*unique_pins=*/true,
          false,
          -sta::INF,
          slack_max,
          true,
          group_names,
          is_setup,
          !is_setup,
          false,
          false,
          false,
          false);
      total_augment_ends_seen += static_cast<int>(path_ends.size());
      for (const sta::PathEnd* path_end : path_ends) {
        if (path_end && path_end->path()) {
          record_path(path_end->path(), is_setup);
        }
      }
    };

    const sta::MinMax* setup_mm = sta::MinMax::max();
    const sta::MinMax* hold_mm = sta::MinMax::min();
    sta::VertexSet& endpoints = sta_->search()->endpoints();
    for (sta::Vertex* end : endpoints) {
      // Required times are already current from sta_->findRequireds() above.
      // Scan stored paths directly to cache worst setup/hold slack for the
      // genuineness filter without redundant Sta::slack() / SceneSet overhead.
      sta::Slack worst_setup = sta::MinMax::min()->initValue();
      sta::Slack worst_hold = sta::MinMax::min()->initValue();
      {
        sta::VertexPathIterator pit(end, this);
        while (pit.hasNext()) {
          const sta::Path* path = pit.next();
          const sta::Slack s = path->slack(this);
          if (path->minMax(this) == setup_mm) {
            if (sta::delayLess(s, worst_setup, this)) {
              worst_setup = s;
            }
          } else if (path->minMax(this) == hold_mm
                     && sta::delayLess(s, worst_hold, this)) {
            worst_hold = s;
          }
        }
      }
      endpoint_worst_slack[end] = {worst_setup, worst_hold};
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        sta::VertexPathIterator pit_setup(end, rf, setup_mm, this);
        while (pit_setup.hasNext()) {
          record_path(pit_setup.next(), /*is_setup=*/true);
        }
        sta::VertexPathIterator pit_hold(end, rf, hold_mm, this);
        while (pit_hold.hasNext()) {
          record_path(pit_hold.next(), /*is_setup=*/false);
        }
      }
    }

    // Iter-0 augmentation: one batched findPathEnds per check-type
    // over critical endpoints (those the VertexPathIterator walk
    // flagged in {setup,hold}_endpoint_slacks). Surfaces near-critical
    // launches that VertexPathIterator's one-per-(endpoint,tag) limit
    // hides, so the LP sees the full constraint set before phase 1
    // picks ε.
    auto augment_from_set
        = [&](const std::unordered_map<const sta::Pin*, float>& critical,
              bool is_setup,
              float slack_max) {
            if (critical.empty()) {
              return;
            }
            // PinSet is owned by the ExceptionTo we hand to
            // findPathEnds (via Sdc::makeExceptionTo). Per the
            // sta::Search::findPathEnds contract, the ExceptionTo (and
            // its PinSet) is deleted by Search on the next call. So
            // raw new here is paired with a callee-owned delete; do
            // not free it locally.
            auto critical_pins = std::make_unique<sta::PinSet>(network_);
            for (const auto& [pin, slack] : critical) {
              critical_pins->insert(pin);
            }
            const int critical_count = static_cast<int>(critical_pins->size());
            total_augment_endpoints += critical_count;
            const int group_path_count = std::min(
                kAugmentGroupCap, critical_count * augment_paths_per_endpoint);
            enumerate_paths_batched(critical_pins.release(),
                                    is_setup,
                                    group_path_count,
                                    augment_paths_per_endpoint,
                                    slack_max);
          };
    if (iter == 0 && augment_paths_per_endpoint > 0) {
      augment_from_set(setup_endpoint_slacks, /*is_setup=*/true, S_now);
      augment_from_set(
          hold_endpoint_slacks, /*is_setup=*/false, hold_enum_threshold);
    }

    // d: build LP from the full edge set and solve.
    SkewLPSolver solver(kGround + 1, solver_opts);
    solver.pinRegister(kGround);
    for (const auto& [key, slack] : edge_slacks) {
      const int i = std::get<0>(key);
      const int j = std::get<1>(key);
      const bool is_setup = std::get<2>(key);
      if (is_setup) {
        solver.addSetupEdge(
            {.i = i, .j = j, .slack = slack, .frozen = std::get<3>(key)});
      } else {
        solver.addHoldEdge({.i = i, .j = j, .slack = slack});
      }
    }
    const SkewLPSolver::Result result = solver.solve();

    // e: print row. STA's WNS/TNS reflect the state BEFORE this iter's
    // LP shifts were applied (= the state we just enumerated under).
    total_skipped_slack += iter_skipped_slack;
    logger_->report(
        " {:4d} | {:9d} | {:11d} | {:>8s} | {:>8s} | {:>8s} | {:>8s}",
        iter,
        new_edges,
        static_cast<int>(edge_slacks.size()),
        delayAsString(result.wns, 2, sta_),
        delayAsString(result.tns, 2, sta_),
        delayAsString(sta_wns_iter, 2, sta_),
        delayAsString(sta_tns_iter, 2, sta_));

    if (result.status == SkewLPSolver::Status::kHoldInfeasible
        || result.status == SkewLPSolver::Status::kSolverFailure) {
      final_result = result;
      break;
    }
    final_result = result;
    final_t = result.t;
    current_t = result.t;

    // f: converged when no new constraint was discovered this round.
    if (new_edges == 0 && iter > 0) {
      break;
    }
  }

  // Restore the design's initial clock latencies before aborting so a failed
  // budget never leaves the cutting-plane's tentative set_clock_latency
  // annotations in the SDC. Without this, an abort would corrupt downstream
  // timing with skew that was computed but never realized.
  // Put one CK pin back to its exact pre-LP SDC state: drop the clock/pin
  // latency the LP wrote, then re-apply each original per-(rise/fall, min/max)
  // value only if removing the LP's annotation also dropped it. A
  // clock-agnostic pin latency survives removeClockLatency, so re-applying it
  // would duplicate the original as a clock-specific annotation.
  auto restore_pin_latency = [&](int i) {
    if (!pin_modified[i]) {
      return;
    }
    sta_->removeClockLatency(ck_clocks[i], ck_pins[i], sdc);
    // Restore the per-clock annotated latencies first. A pin can be propagated
    // and still carry a clock-specific set_clock_latency: setPropagatedClock
    // only strips the clock-agnostic (null-clock) latency, not per-clock ones,
    // so the two can coexist and both must be put back.
    for (const sta::RiseFall* rf : sta::RiseFall::range()) {
      for (const sta::MinMax* mm : sta::MinMax::range()) {
        const size_t ri = rf->index();
        const size_t mi = mm->index();
        if (!orig_pin_latency_set[i][ri][mi]) {
          continue;
        }
        float cur = 0.0f;
        bool cur_exists = false;
        sdc->clockLatency(ck_clocks[i], ck_pins[i], rf, mm, cur, cur_exists);
        if (!cur_exists || cur != orig_pin_latency[i][ri][mi]) {
          sta_->setClockLatency(ck_clocks[i],
                                const_cast<sta::Pin*>(ck_pins[i]),
                                rf->asRiseFallBoth(),
                                mm->asMinMaxAll(),
                                orig_pin_latency[i][ri][mi],
                                sdc);
        }
      }
    }
    // Re-apply pin-level set_propagated_clock last. setClockLatency above
    // clears it as a side effect, and setPropagatedClock only removes the
    // clock-agnostic latency, so the per-clock annotations restored above
    // survive.
    if (orig_pin_propagated[i]) {
      sta_->setPropagatedClock(const_cast<sta::Pin*>(ck_pins[i]),
                               sta_->cmdMode());
    }
  };

  auto restore_initial_latencies = [&]() {
    for (int i = 0; i < static_cast<int>(ck_pins.size()); ++i) {
      restore_pin_latency(i);
    }
    sta_->findRequireds();
  };

  if (final_result.status == SkewLPSolver::Status::kHoldInfeasible) {
    logger_->warn(utl::RSZ,
                  602,
                  "compute_skew_budget: hold-infeasible — skew alone "
                  "cannot satisfy hold guardband.");
    restore_initial_latencies();
    return;
  }
  if (final_result.status == SkewLPSolver::Status::kSolverFailure) {
    logger_->warn(utl::RSZ, 1225, "compute_skew_budget: LP solver failure.");
    restore_initial_latencies();
    return;
  }
  if (final_result.status == SkewLPSolver::Status::kSetupInfeasible) {
    logger_->info(utl::RSZ,
                  603,
                  "compute_skew_budget: closure infeasible by skew alone; "
                  "achievable WNS = {}.",
                  delayAsString(final_result.wns, 3, sta_));
  }

  // Snap the schedule to the realization quantum (the CTS delay-buffer
  // delay) so the verification below — and the rollback decision — see
  // exactly the schedule CTS will physically build. Without this, the LP
  // promises arbitrary-valued targets and CTS rounds them to buffer
  // counts, putting up to ±quantum/2 of unverified error on every sink.
  //
  // Two snapping candidates are evaluated with STA: round-to-nearest
  // (least total error, but overshoots — risky when the WNS-critical
  // launch lands late) and floor (never delays a sink past its LP
  // target). Keep whichever measures better, hold first, then WNS, then
  // TNS.
  auto apply_schedule = [&](const std::vector<float>& ts) {
    apply_latencies(ts);
    sta_->findRequireds();
  };
  struct StaMetrics
  {
    float wns;
    float tns;
    float hold_wns;
    float hold_tns;
  };
  auto measure_sta = [&]() -> StaMetrics {
    return {static_cast<float>(sta_->worstSlack(sta::MinMax::max())),
            static_cast<float>(sta_->totalNegativeSlack(sta::MinMax::max())),
            static_cast<float>(sta_->worstSlack(sta::MinMax::min())),
            static_cast<float>(sta_->totalNegativeSlack(sta::MinMax::min()))};
  };
  if (opts.quantum > 0.0f && !final_t.empty()) {
    auto snap = [&](float ti, bool to_floor) {
      const double q = opts.quantum;
      double snapped
          = to_floor ? std::floor(ti / q) * q : std::lround(ti / q) * q;
      if (opts.one_sided && snapped < 0.0) {
        snapped = 0.0;
      }
      return std::clamp(static_cast<float>(snapped),
                        -solver_opts.max_skew,
                        solver_opts.max_skew);
    };
    std::vector<float> nearest_t = final_t;
    std::vector<float> floor_t = final_t;
    for (size_t i = 0; i < final_t.size(); ++i) {
      nearest_t[i] = snap(final_t[i], /*to_floor=*/false);
      floor_t[i] = snap(final_t[i], /*to_floor=*/true);
    }
    apply_schedule(nearest_t);
    const StaMetrics m_nearest = measure_sta();
    apply_schedule(floor_t);
    const StaMetrics m_floor = measure_sta();
    const float tol = opts.emit_threshold;
    auto rank = [&](const StaMetrics& m) {
      const bool hold_ok
          = m.hold_wns >= -tol || m.hold_wns >= initial_sta_hold_wns - tol;
      return std::make_tuple(hold_ok, m.wns, m.tns);
    };
    final_t = (rank(m_nearest) > rank(m_floor)) ? nearest_t : floor_t;
  }

  // Sanity check: cutting-plane can fail to converge on dense-fanin
  // designs (each iteration adds ~K new edges indefinitely because too
  // many launches share each endpoint to discover in finite iterations
  // via VertexPathIterator). When that happens the LP's chosen shifts
  // may leave STA worse than the initial state. Useful skew is an
  // optimization, not a degradation, so apply the final shifts only if
  // STA actually improves; otherwise blank them out.
  //
  // Re-run findRequireds at the post-LP state (the cutting-plane loop
  // left the latencies at current_t from the last iteration's apply
  // step; we want the final_t values now, which equal current_t since
  // we copy final_t = result.t at end of each non-failing iter).
  apply_schedule(final_t);
  const float final_sta_wns
      = static_cast<float>(sta_->worstSlack(sta::MinMax::max()));
  const float final_sta_tns
      = static_cast<float>(sta_->totalNegativeSlack(sta::MinMax::max()));
  const float final_sta_hold_wns
      = static_cast<float>(sta_->worstSlack(sta::MinMax::min()));
  const float final_sta_hold_tns
      = static_cast<float>(sta_->totalNegativeSlack(sta::MinMax::min()));

  // wns_tolerance is "1 ps in user time"; we use a slightly looser
  // tolerance (10 × that) to absorb STA recompute noise.
  const float degrade_tol = 10.0f * opts.emit_threshold;
  const bool wns_degraded = final_sta_wns < initial_sta_wns - degrade_tol;
  const bool tns_degraded = final_sta_tns < initial_sta_tns - degrade_tol;
  // Hold "degraded" means we created (or worsened) an actual violation
  // — reducing margin on a still-comfortable edge is by design, since
  // the LP's hold constraint preserves slack ≥ hold_margin not slack ≥
  // initial_slack.
  const bool hold_wns_degraded
      = final_sta_hold_wns < -degrade_tol
        && final_sta_hold_wns < initial_sta_hold_wns - degrade_tol;
  const bool hold_tns_degraded
      = final_sta_hold_tns < -degrade_tol
        && final_sta_hold_tns < initial_sta_hold_tns - degrade_tol;
  const bool rolled_back
      = wns_degraded || tns_degraded || hold_wns_degraded || hold_tns_degraded;
  if (rolled_back) {
    logger_->warn(
        utl::RSZ,
        604,
        "compute_skew_budget: LP shifts degraded timing (STA WNS {} -> {}, "
        "TNS {} -> {}, hold WNS {} -> {}, hold TNS {} -> {}); rolling back "
        "all annotations.",
        delayAsString(initial_sta_wns, 3, sta_),
        delayAsString(final_sta_wns, 3, sta_),
        delayAsString(initial_sta_tns, 3, sta_),
        delayAsString(final_sta_tns, 3, sta_),
        delayAsString(initial_sta_hold_wns, 3, sta_),
        delayAsString(final_sta_hold_wns, 3, sta_),
        delayAsString(initial_sta_hold_tns, 3, sta_),
        delayAsString(final_sta_hold_tns, 3, sta_));
    std::ranges::fill(final_t, 0.0f);
  }

  // 5. Final emission. Restore registers that didn't move; rewrite the
  // others as initial + final_t. removeClockLatency when there was no
  // pin-level latency originally so the clock-level latency takes back
  // over (rather than leaving a stale 0-shift pin annotation that still
  // overrides).
  //
  // The schedule is also emitted as a "useful_skew_target" double
  // property on each shifted register instance. CTS realization reads
  // the properties (annotations are a report-time fiction that CTS
  // strips); clear stale targets from any previous run first.
  constexpr const char* kUsefulSkewTargetProp = "useful_skew_target";
  for (odb::dbInst* inst : block_->getInsts()) {
    if (odb::dbDoubleProperty* prop
        = odb::dbDoubleProperty::find(inst, kUsefulSkewTargetProp)) {
      odb::dbProperty::destroy(prop);
    }
  }
  int n_emitted = 0;
  for (int i = 0; i < static_cast<int>(ck_pins.size()); ++i) {
    const float ti = final_t.empty() ? 0.0f : final_t[i];

    // Never leave the schedule as a set_clock_latency annotation.
    // Restore every CK pin to its pre-LP state so STA does not model skew
    // that CTS has not physically built yet (which would bias repair_timing
    // and double-count once CTS inserts the delay buffers). The schedule
    // survives only as the useful_skew_target property — a timing-inert
    // signal CTS reads to decide whether to realize the skew.
    restore_pin_latency(i);

    if (std::fabs(ti) >= opts.emit_threshold) {
      odb::dbITerm* ck_iterm = nullptr;
      odb::dbBTerm* ck_bterm = nullptr;
      odb::dbModITerm* ck_moditerm = nullptr;
      db_network_->staToDb(ck_pins[i], ck_iterm, ck_bterm, ck_moditerm);
      if (ck_iterm) {
        odb::dbDoubleProperty::create(
            ck_iterm->getInst(), kUsefulSkewTargetProp, ti);
      }
      n_emitted++;
    }
  }
  // Restoring latencies above already invalidated affected STA vertices, so
  // downstream STA queries update lazily without an eager full required BFS.

  logger_->info(
      utl::RSZ,
      605,
      "compute_skew_budget: {} registers, {} annotated, WNS = {}, TNS = {}.",
      ck_pins.size(),
      n_emitted,
      delayAsString(final_result.wns, 3, sta_),
      delayAsString(final_result.tns, 3, sta_));
  logger_->info(utl::RSZ,
                606,
                "compute_skew_budget: {} edges in final LP, {} path ends seen, "
                "{} pruned by slack gate, across all iterations.",
                edge_slacks.size(),
                total_ends_seen,
                total_skipped_slack);
  logger_->info(utl::RSZ,
                607,
                "compute_skew_budget: augmentation pass enumerated {} path "
                "ends over {} critical endpoints (cap {} paths/endpoint).",
                total_augment_ends_seen,
                total_augment_endpoints,
                augment_paths_per_endpoint);

  // Histogram of annotated skew targets. Reports in the design's time
  // units (via Sta::units()->timeUnit()->staToUser), and only counts
  // registers we actually emitted set_clock_latency for — zero-shift
  // registers would otherwise dominate the +0 bin with nothing to
  // learn from.
  if (n_emitted > 0) {
    utl::Histogram<float> hist(logger_);
    sta::Unit* time_unit = sta_->units()->timeUnit();
    for (int i = 0; i < static_cast<int>(ck_pins.size()); ++i) {
      const float ti = final_t.empty() ? 0.0f : final_t[i];
      if (std::fabs(ti) >= opts.emit_threshold) {
        hist.addData(time_unit->staToUser(ti));
      }
    }
    logger_->report("Skew target distribution (annotated registers only):");
    hist.generateBins(20);
    hist.report(3);
  }
}

////////////////////////////////////////////////////////////////
// Journal to roll back changes
void Resizer::initForJournalRestore()
{
  init();
}

void Resizer::recountDesignAreaAfterUndo()
{
  // init() counts the area before the undo, so overMaxArea() would still see
  // the undone edits.  Only overMaxArea() reads the tracked area, so the
  // walk runs only under a -max_utilization limit.
  if (max_area_) {
    initDesignArea();
  }
}

void Resizer::updateParasiticsAndTiming()
{
  if (estimate_parasitics_->isIncrementalParasiticsEnabled()) {
    updateIncrementalTiming(estimate_parasitics_, sta_);
    return;
  }

  {
    const ProfileScope scope("full_rc");
    RepairSetupProfiler::event("full_rc_requests");
    estimate_parasitics_->estimateParasitics(
        estimate_parasitics_->getParasiticsSrc());
  }

  const ProfileScope scope("incremental_sta");
  sta_->findRequireds();
}

void Resizer::invalidateParasitics(sta::Net* net)
{
  estimate_parasitics_->parasiticsInvalid(net);
}

void Resizer::addAcceptedLegacyMoveCount(const int count)
{
  accepted_move_count_ += count;
}

void Resizer::addRejectedLegacyMoveCount(const int count)
{
  rejected_move_count_ += count;
}

int Resizer::acceptedLegacyMoveCount() const
{
  return accepted_move_count_;
}

int Resizer::rejectedLegacyMoveCount() const
{
  return rejected_move_count_;
}

void Resizer::journalBegin()
{
  const ProfileScope scope("journal");
  debugPrint(logger_, RSZ, "journal", 1, "journal begin");
  odb::dbDatabase::beginEco(block_);
  RepairSetupProfiler::journalBegin();
}

void Resizer::journalEnd()
{
  const ProfileScope scope("journal");
  debugPrint(logger_, RSZ, "journal", 1, "journal end");
  if (!odb::dbDatabase::ecoEmpty(block_)) {
    updateIncrementalTiming(estimate_parasitics_, sta_);
  }
  odb::dbDatabase::commitEco(block_);
  RepairSetupProfiler::journalEnd(false);
}

void Resizer::journalMakeBuffer(sta::Instance* buffer)
{
  debugPrint(logger_,
             RSZ,
             "journal",
             1,
             "journal make_buffer {}",
             network_->pathName(buffer));
}

// This restores previously saved checkpoint by
// using odb undoEco.  Parasitics on relevant nets
// are invalidated and parasitics are updated.
// STA findRequireds() is performed also.
void Resizer::journalRestore()
{
  const ProfileScope scope("journal");
  debugPrint(logger_, RSZ, "journal", 1, "journal restore starts >>>");
  init();

  if (odb::dbDatabase::ecoEmpty(block_)) {
    RepairSetupProfiler::event("journal_undo_begin",
                               {.count = std::nullopt, .trace = true});
    odb::dbDatabase::undoEco(block_);
    RepairSetupProfiler::journalEnd(true);
    debugPrint(logger_,
               RSZ,
               "journal",
               1,
               "journal restore ends due to empty ECO >>>");
    return;
  }

  // Odb callbacks invalidate parasitics on the touched nets during undo.
  RepairSetupProfiler::event("journal_undo_begin",
                             {.count = std::nullopt, .trace = true});
  odb::dbDatabase::undoEco(block_);
  RepairSetupProfiler::journalEnd(true);
  updateIncrementalTiming(estimate_parasitics_, sta_);

  // ECO undo can change the graph topology seen by later passes.
  invalidateVertexOrdering();

  debugPrint(logger_, RSZ, "journal", 1, "journal restore ends <<<");
}

////////////////////////////////////////////////////////////////
void Resizer::journalBeginTest()
{
  journalBegin();
}

void Resizer::journalRestoreTest()
{
  journalRestore();
  logger_->report("journalRestoreTest restored");
}

void Resizer::getBufferPins(sta::Instance* buffer, sta::Pin*& ip, sta::Pin*& op)
{
  ip = nullptr;
  op = nullptr;
  auto pin_iter = std::unique_ptr<sta::InstancePinIterator>(
      network_->pinIterator(buffer));
  while (pin_iter->hasNext()) {
    sta::Pin* pin = pin_iter->next();
    const sta::PortDirection* dir = network_->direction(pin);
    if (dir->isAnyOutput()) {
      op = pin;
    }
    if (dir->isAnyInput()) {
      ip = pin;
    }
  }
}

////////////////////////////////////////////////////////////////
sta::Instance* Resizer::makeBuffer(sta::LibertyCell* cell,
                                   const char* name,
                                   sta::Instance* parent,
                                   const odb::Point& loc)
{
  sta::Instance* inst = makeInstance(cell, name, parent, loc);
  journalMakeBuffer(inst);
  return inst;
}

sta::Instance* Resizer::insertBufferAfterDriver(
    sta::Net* net,
    sta::LibertyCell* buffer_cell,
    const odb::Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const odb::dbNameUniquifyType& uniquify)
{
  odb::dbMaster* buffer_master
      = db_network_->block()->getDataBase()->findMaster(
          buffer_cell->name().c_str());
  if (!buffer_master) {
    logger_->error(
        RSZ,
        3000,
        "insertBufferAfterDriver: Cannot find dbMaster for buffer cell {}",
        buffer_cell->name());
    return nullptr;
  }

  odb::dbNet* db_net = db_network_->staToDb(net);
  if (!db_net) {
    logger_->error(
        RSZ,
        3001,
        "insertBufferAfterDriver: Cannot convert net {} to odb::dbNet",
        network_->pathName(net));
    return nullptr;
  }

  odb::dbInst* buffer_inst = insertBufferAfterDriver(db_net,
                                                     buffer_master,
                                                     loc,
                                                     new_buf_base_name,
                                                     new_net_base_name,
                                                     uniquify);
  return db_network_->dbToSta(buffer_inst);
}

odb::dbInst* Resizer::insertBufferAfterDriver(
    odb::dbNet* net,
    odb::dbMaster* buffer_cell,
    const odb::Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const odb::dbNameUniquifyType& uniquify)
{
  // Find the driver of the current net using ODB API
  odb::dbITerm* drvr_iterm = net->getFirstOutput();
  odb::dbObject* drvr_obj = nullptr;

  if (drvr_iterm) {
    drvr_obj = drvr_iterm;
  } else {
    // Check for BTerm driver
    odb::dbSet<odb::dbBTerm> bterms = net->getBTerms();
    for (odb::dbBTerm* bterm : bterms) {
      if (bterm->getIoType() == odb::dbIoType::INPUT
          || bterm->getIoType() == odb::dbIoType::INOUT) {
        drvr_obj = bterm;
        break;
      }
    }
  }

  if (!drvr_obj) {
    logger_->error(RSZ,
                   3002,
                   "insertBufferAfterDriver: No driver found for net {}",
                   net->getName());
    return nullptr;
  }

  odb::dbInst* buffer_inst = net->insertBufferAfterDriver(drvr_obj,
                                                          buffer_cell,
                                                          loc,
                                                          new_buf_base_name,
                                                          new_net_base_name,
                                                          uniquify);

  if (!buffer_inst) {
    logger_->error(RSZ,
                   3003,
                   "insertBufferAfterDriver: Failed to insert buffer after "
                   "driver for net {}",
                   net->getName());
    return nullptr;
  }

  // Legalize the buffer position and update the design area
  insertBufferPostProcess(buffer_inst);

  return buffer_inst;
}

sta::Instance* Resizer::insertBufferBeforeLoad(
    sta::Pin* load_pin,
    sta::LibertyCell* buffer_cell,
    const odb::Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const odb::dbNameUniquifyType& uniquify)
{
  odb::dbMaster* buffer_master
      = db_network_->block()->getDataBase()->findMaster(
          buffer_cell->name().c_str());
  if (!buffer_master) {
    logger_->error(
        RSZ,
        3007,
        "insertBufferBeforeLoad: Cannot find dbMaster for buffer cell {}",
        buffer_cell->name());
    return nullptr;
  }

  odb::dbObject* db_load_pin = db_network_->staToDb(load_pin);
  if (!db_load_pin
      || (db_load_pin->getObjectType() != odb::dbObjectType::dbITermObj
          && db_load_pin->getObjectType() != odb::dbObjectType::dbBTermObj)) {
    logger_->error(
        RSZ,
        3008,
        "insertBufferBeforeLoad: Load pin '{}' is not an ITerm or BTerm",
        network_->pathName(load_pin));
    return nullptr;
  }

  odb::dbInst* buffer_inst = insertBufferBeforeLoad(db_load_pin,
                                                    buffer_master,
                                                    loc,
                                                    new_buf_base_name,
                                                    new_net_base_name,
                                                    uniquify);
  return db_network_->dbToSta(buffer_inst);
}

odb::dbInst* Resizer::insertBufferBeforeLoad(
    odb::dbObject* load_pin,
    odb::dbMaster* buffer_cell,
    const odb::Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const odb::dbNameUniquifyType& uniquify)
{
  // Find the flat net of the load_pin
  odb::dbNet* db_net = nullptr;
  if (load_pin->getObjectType() == odb::dbObjectType::dbITermObj) {
    odb::dbITerm* iterm = static_cast<odb::dbITerm*>(load_pin);
    db_net = iterm->getNet();
  } else if (load_pin->getObjectType() == odb::dbObjectType::dbBTermObj) {
    odb::dbBTerm* bterm = static_cast<odb::dbBTerm*>(load_pin);
    db_net = bterm->getNet();
  }

  if (!db_net) {
    logger_->error(RSZ,
                   3014,
                   "insertBufferBeforeLoad: No net found for load pin {}",
                   load_pin->getName());
    return nullptr;
  }

  // Insert buffer before the load_pin
  odb::dbInst* buffer_inst = db_net->insertBufferBeforeLoad(load_pin,
                                                            buffer_cell,
                                                            loc,
                                                            new_buf_base_name,
                                                            new_net_base_name,
                                                            uniquify);

  if (!buffer_inst) {
    logger_->error(RSZ,
                   3017,
                   "insertBufferBeforeLoad: Failed to insert buffer before "
                   "load for load pin '{}'",
                   load_pin->getName());
    return nullptr;
  }

  // Legalize the buffer position and update the design area
  insertBufferPostProcess(buffer_inst);

  return buffer_inst;
}

sta::Instance* Resizer::insertBufferBeforeLoads(
    sta::Net* net,
    sta::PinSeq* loads,
    sta::LibertyCell* buffer_cell,
    const odb::Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const odb::dbNameUniquifyType& uniquify,
    bool loads_on_diff_nets)
{
  // PinSeq -> PinSet
  sta::PinSet load_set{db_network_};
  for (const sta::Pin* pin : *loads) {
    load_set.insert(pin);
  }

  return insertBufferBeforeLoads(net,
                                 &load_set,
                                 buffer_cell,
                                 loc,
                                 new_buf_base_name,
                                 new_net_base_name,
                                 uniquify,
                                 loads_on_diff_nets);
}

sta::Instance* Resizer::insertBufferBeforeLoads(
    sta::Net* net,
    sta::PinSet* loads,
    sta::LibertyCell* buffer_cell,
    const odb::Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const odb::dbNameUniquifyType& uniquify,
    bool loads_on_diff_nets)
{
  odb::dbMaster* buffer_master
      = db_network_->block()->getDataBase()->findMaster(
          buffer_cell->name().c_str());
  if (!buffer_master) {
    logger_->error(
        RSZ,
        3004,
        "insertBufferBeforeLoads: Cannot find dbMaster for buffer cell {}",
        buffer_cell->name());
    return nullptr;
  }

  odb::PtrSet<odb::dbObject> db_loads;
  if (loads) {
    for (const sta::Pin* pin : *loads) {
      db_loads.insert(db_network_->staToDb(pin));
    }
  }

  odb::dbNet* db_net = net ? db_network_->staToDb(net) : nullptr;

  odb::dbInst* buffer_inst = insertBufferBeforeLoads(db_net,
                                                     db_loads,
                                                     buffer_master,
                                                     loc,
                                                     new_buf_base_name,
                                                     new_net_base_name,
                                                     uniquify,
                                                     loads_on_diff_nets);
  return db_network_->dbToSta(buffer_inst);
}

odb::dbInst* Resizer::insertBufferBeforeLoads(
    odb::dbNet* net,
    const odb::PtrSet<odb::dbObject>& loads,
    odb::dbMaster* buffer_cell,
    const odb::Point* loc,
    const char* new_buf_base_name,
    const char* new_net_base_name,
    const odb::dbNameUniquifyType& uniquify,
    bool loads_on_diff_nets)
{
  if (loads.empty()) {
    logger_->warn(RSZ, 3015, "insertBufferBeforeLoads: no loads specified");
    return nullptr;
  }

  // If no net provided, try to infer from loads
  if (!net) {
    odb::dbObject* first_load = *loads.begin();
    if (first_load->getObjectType() == odb::dbObjectType::dbITermObj) {
      net = static_cast<odb::dbITerm*>(first_load)->getNet();
    } else if (first_load->getObjectType() == odb::dbObjectType::dbBTermObj) {
      net = static_cast<odb::dbBTerm*>(first_load)->getNet();
    }
  }

  if (!net) {
    logger_->error(RSZ, 3016, "Cannot infer net from loads.");
    return nullptr;
  }

  odb::dbInst* buffer_inst = net->insertBufferBeforeLoads(loads,
                                                          buffer_cell,
                                                          loc,
                                                          new_buf_base_name,
                                                          new_net_base_name,
                                                          uniquify,
                                                          loads_on_diff_nets);

  if (!buffer_inst) {
    logger_->error(RSZ,
                   3006,
                   "Failed to insert buffer before loads for net {}",
                   net->getName());
    return nullptr;
  }

  // Legalize the buffer position and update the design area
  insertBufferPostProcess(buffer_inst);

  return buffer_inst;
}

sta::Instance* Resizer::makeInstance(sta::LibertyCell* cell,
                                     const char* name,
                                     sta::Instance* parent,
                                     const odb::Point& loc,
                                     const odb::dbNameUniquifyType& uniquify)
{
  debugPrint(logger_, RSZ, "make_instance", 1, "make instance {}", name);

  // make new instance name
  odb::dbModInst* parent_mod_inst = db_network_->getModInst(parent);
  std::string full_name
      = block_->makeNewInstName(parent_mod_inst, name, uniquify);

  // make new instance
  sta::Instance* inst = db_network_->makeInstance(cell, full_name, parent);
  dbInst* db_inst = db_network_->staToDb(inst);
  db_inst->setSourceType(odb::dbSourceType::TIMING);
  setLocation(db_inst, loc);
  // Legalize the position of the instance in case it leaves the die
  if (shouldLegalize()) {
    opendp_->legalCellPos(db_inst);
  }
  designAreaIncr(area(db_inst->getMaster()));
  return inst;
}

void Resizer::insertBufferPostProcess(dbInst* buffer_inst)
{
  if (buffer_inst->isPlaced()) {
    // ODB's insertBuffer* already placed the instance; re-run through
    // setLocation so clampLocToCore can pull it back inside the core if
    // the insertion point landed in the die-core gap.
    setLocation(buffer_inst, buffer_inst->getLocation());

    // Legalize the cell position for accurate parasitic estimation
    if (shouldLegalize()) {
      opendp_->legalCellPos(buffer_inst);
    }
  }

  // Increment the design area
  designAreaIncr(area(buffer_inst->getMaster()));

  // Update GUI
  if (graphics_) {
    graphics_->makeBuffer(buffer_inst);
  }

  // Increment the inserted buffer count
  inserted_buffer_count_++;
}

void Resizer::setLocation(dbInst* db_inst, const odb::Point& pt)
{
  const odb::Point loc = clampLocToCore(pt, db_inst->getMaster());
  db_inst->setPlacementStatus(dbPlacementStatus::PLACED);
  db_inst->setLocation(loc.x(), loc.y());
  if (loc != pt) {
    debugPrint(logger_,
               RSZ,
               "buffer_clamp",
               1,
               "{} clamped to core ({}, {}) -> ({}, {})",
               db_inst->getName(),
               pt.x(),
               pt.y(),
               loc.x(),
               loc.y());
  }
}

odb::Point Resizer::clampLocToCore(const odb::Point& loc,
                                   odb::dbMaster* master) const
{
  if (!core_exists_) {
    return loc;
  }
  const int width = master->getWidth();
  const int height = master->getHeight();
  auto clamp_to = [&](const odb::Rect& rect) -> odb::Point {
    const int x_max = std::max(rect.xMin(), rect.xMax() - width);
    const int y_max = std::max(rect.yMin(), rect.yMax() - height);
    return {std::clamp(loc.x(), rect.xMin(), x_max),
            std::clamp(loc.y(), rect.yMin(), y_max)};
  };
  if (core_rects_.empty()) {
    return clamp_to(core_);
  }
  // A rectilinear core leaves parts of its bounding box outside the core.
  // A cell that already lies inside the core stays where it is; any other
  // goes to the nearest location inside one of the core's rectangles.
  const odb::Rect cell(loc.x(), loc.y(), loc.x() + width, loc.y() + height);
  int64_t covered = 0;
  for (const odb::Rect& rect : core_rects_) {
    if (rect.overlaps(cell)) {
      covered += rect.intersect(cell).area();
    }
  }
  if (covered == cell.area()) {
    return loc;
  }
  odb::Point best;
  int64_t best_dist = std::numeric_limits<int64_t>::max();
  for (const odb::Rect& rect : core_rects_) {
    // A rectangle narrower or lower than the cell cannot hold it: clamped
    // into it, the cell would stick out past its far edge, possibly out of
    // the core.
    if (rect.dx() < width || rect.dy() < height) {
      continue;
    }
    const odb::Point pt = clamp_to(rect);
    const int64_t dist = odb::Point::manhattanDistance(pt, loc);
    if (dist < best_dist) {
      best = pt;
      best_dist = dist;
    }
  }
  if (best_dist == std::numeric_limits<int64_t>::max()) {
    // No rectangle holds the cell on its own: keep it in the bounding box.
    return clamp_to(core_);
  }
  return best;
}

float Resizer::portCapacitance(sta::LibertyPort* input,
                               const sta::Scene* scene) const
{
  int lib_ap = scene->libertyIndex(max_);
  const sta::LibertyPort* corner_input
      = static_cast<const sta::LibertyPort*>(input)->scenePort(lib_ap);
  return corner_input->capacitance();
}

float Resizer::bufferSlew(sta::LibertyCell* buffer_cell,
                          float load_cap,
                          const sta::Scene* scene,
                          const sta::MinMax* min_max)
{
  sta::LibertyPort *input, *output;
  buffer_cell->bufferPorts(input, output);
  sta::ArcDelay gate_delays[sta::RiseFall::index_count];
  sta::Slew slews[sta::RiseFall::index_count];
  gateDelays(output, load_cap, scene, min_max, gate_delays, slews);
  return max(slews[sta::RiseFall::riseIndex()],
             slews[sta::RiseFall::fallIndex()]);
}

float Resizer::maxInputSlew(const sta::LibertyPort* input,
                            const sta::Scene* scene) const
{
  float limit;
  bool exists;
  sta_->findSlewLimit(input, scene, sta::MinMax::max(), limit, exists);
  if (!exists || limit == 0.0) {
    // Fixup for nangate45: This library doesn't specify any max transition on
    // input pins which indirectly causes issues for the resizer when
    // repairing driver pin transitions.
    //
    // To address, if there's no max tran on the port directly, use the
    // library default (the default only applies to output pins per the
    // Liberty spec, as a workaround we apply it to input pins too).
    input->libertyLibrary()->defaultMaxSlew(limit, exists);
    if (!exists) {
      limit = sta::INF;
    }
  }
  return limit;
}

float Resizer::maxInputSlew(const sta::Pin* pin, const sta::Scene* scene) const
{
  float limit = sta::INF;
  const sta::LibertyPort* port = network_->libertyPort(pin);
  if (port) {
    limit = maxInputSlew(port, scene);
  } else if (network_->isTopLevelPort(pin)) {
    // The design's set_max_transition, then the port's own, as CheckSlews
    // finds them.
    const sta::Sdc* sdc = scene->sdc();
    float port_limit;
    bool exists;
    sdc->slewLimit(network_->cell(network_->topInstance()),
                   sta::MinMax::max(),
                   port_limit,
                   exists);
    if (exists && port_limit > 0.0) {
      limit = std::min(limit, port_limit);
    }
    sdc->slewLimit(network_->port(pin), sta::MinMax::max(), port_limit, exists);
    if (exists && port_limit > 0.0) {
      limit = std::min(limit, port_limit);
    }
  }
  return std::min(limit, clockSlewLimit(pin, scene));
}

float Resizer::clockSlewLimit(const sta::Pin* pin,
                              const sta::Scene* scene) const
{
  float limit = sta::INF;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    limit = std::min(limit, clockSlewLimit(pin, scene, rf));
  }
  return limit;
}

float Resizer::clockSlewLimit(const sta::Pin* pin,
                              const sta::Scene* scene,
                              const sta::RiseFall* rf) const
{
  float limit = sta::INF;
  const sta::Sdc* sdc = scene->sdc();
  if (pin == nullptr || !sdc->haveClkSlewLimits()) {
    return limit;
  }

  // Same clock set and clk/data split as CheckSlews (check_clks = true).
  const sta::Mode* mode = scene->mode();
  const sta::PathClkOrData clk_data = mode->clkNetwork()->isIdealClock(pin)
                                          ? sta::PathClkOrData::clk
                                          : sta::PathClkOrData::data;
  for (const sta::Clock* clk : search_->clockDomains(pin, mode)) {
    float clk_limit;
    bool exists;
    sdc->slewLimit(clk, rf, clk_data, sta::MinMax::max(), clk_limit, exists);
    if (exists) {
      limit = std::min(limit, clk_limit);
    }
  }
  return limit;
}

bool Resizer::haveClkSlewLimits() const
{
  for (const sta::Scene* scene : sta_->scenes()) {
    if (scene->sdc()->haveClkSlewLimits()) {
      return true;
    }
  }
  return false;
}

void Resizer::checkLoadSlews(const sta::Pin* drvr_pin,
                             double slew_margin,
                             // Return values.
                             sta::Slew& slew,
                             float& limit,
                             float& slack,
                             const sta::Scene*& corner)
{
  slack = sta::INF;
  limit = sta::INF;
  // Only pay for the per-pin clock-domain lookup when a clock slew limit
  // exists; otherwise check_clks = false keeps the pre-existing fast path.
  const bool check_clks = haveClkSlewLimits();
  sta::PinConnectedPinIterator* pin_iter
      = network_->connectedPinIterator(drvr_pin);
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    if (pin != drvr_pin) {
      const sta::Scene* corner1;
      const sta::RiseFall* tr1;
      sta::Slew slew1;
      float limit1, slack1;
      // check_clks: honor clock -clock_path/-data_path slew limits.
      sta_->checkSlew(pin,
                      sta_->scenes(),
                      max_,
                      check_clks,
                      slew1,
                      limit1,
                      slack1,
                      tr1,
                      corner1);
      if (!corner1) {
        // Fixup for nangate45: see comment in maxInputSlew
        sta::LibertyPort* port = network_->libertyPort(pin);
        if (port) {
          bool exists;
          port->libertyLibrary()->defaultMaxSlew(limit1, exists);
          if (exists) {
            slew1 = 0.0;
            corner1 = tgt_slew_corner_;
            limit = limit1;
            for (const sta::RiseFall* rf : sta::RiseFall::range()) {
              auto dcalc_ap = corner1->dcalcAnalysisPtIndex(max_);
              const sta::Vertex* vertex = graph_->pinLoadVertex(pin);
              sta::Slew slew2 = sta_->graph()->slew(vertex, rf, dcalc_ap);
              slew1 = std::max(slew1, slew2);
            }
          }
        }
      } else {
        limit1 *= (1.0 - slew_margin / 100.0);
        limit1 = min(limit, limit1);
        limit = limit1;
        slack1 = limit1 - slew1;
        if (slack1 < slack) {
          slew = slew1;
          slack = slack1;
          corner = corner1;
        }
      }
    }
  }
  delete pin_iter;
}

void Resizer::swapPinDelays(
    sta::LibertyPort* input_port,
    sta::LibertyPort* drvr_port,
    const float load_cap,
    const sta::Scene* scene,
    const sta::MinMax* min_max,
    sta::ArcDelay& base_delay,
    std::map<sta::LibertyPort*, sta::ArcDelay>& port_delays)
{
  sta::LibertyCell* cell = drvr_port->libertyCell();
  base_delay = -sta::INF;
  for (sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    if (arc_set->to() != drvr_port || arc_set->role()->isTimingCheck()) {
      continue;
    }

    for (sta::TimingArc* arc : arc_set->arcs()) {
      const sta::RiseFall* in_rf = arc->fromEdge()->asRiseFall();
      sta::LibertyPort* port = arc->from();
      float in_slew = 0.0f;
      auto slew_it = input_slew_map_.find(port);
      if (slew_it != input_slew_map_.end()) {
        in_slew = slew_it->second[in_rf->index()];
      } else {
        in_slew = tgt_slews_[in_rf->index()];
      }

      sta::LoadPinIndexMap load_pin_index_map(network_);
      sta::ArcDcalcResult dcalc_result
          = arc_delay_calc_->gateDelay(nullptr,
                                       arc,
                                       in_slew,
                                       load_cap,
                                       nullptr,
                                       load_pin_index_map,
                                       scene,
                                       min_max);
      const sta::ArcDelay gate_delay = dcalc_result.gateDelay();
      if (port == input_port) {
        base_delay = std::max(base_delay, gate_delay);
      } else {
        auto [it, inserted] = port_delays.try_emplace(port, gate_delay);
        if (!inserted) {
          it->second = std::max(it->second, gate_delay);
        }
      }
    }
  }
}

void Resizer::findSwapPinCandidate(sta::LibertyPort* input_port,
                                   sta::LibertyPort* drvr_port,
                                   const sta::LibertyPortSeq& equiv_ports,
                                   const float load_cap,
                                   const sta::Scene* scene,
                                   const sta::MinMax* min_max,
                                   sta::LibertyPort** swap_port,
                                   sta::ArcDelay* base_delay_out,
                                   sta::ArcDelay* candidate_delay_out)
{
  if (base_delay_out != nullptr) {
    *base_delay_out = 0.0;
  }
  if (candidate_delay_out != nullptr) {
    *candidate_delay_out = 0.0;
  }

  std::map<sta::LibertyPort*, sta::ArcDelay> port_delays;
  sta::ArcDelay base_delay;
  swapPinDelays(
      input_port, drvr_port, load_cap, scene, min_max, base_delay, port_delays);

  const sta::ArcDelay reference_delay = base_delay;
  for (sta::LibertyPort* port : equiv_ports) {
    if (!port_delays.contains(port) || !port->direction()->isInput()
        || sta::LibertyPort::equiv(input_port, port)
        || sta::LibertyPort::equiv(drvr_port, port)) {
      continue;
    }

    const sta::ArcDelay port_delay = port_delays[port];
    if (port_delay < base_delay) {
      *swap_port = port;
      base_delay = port_delay;
    }
  }

  if (base_delay_out != nullptr && reference_delay != -sta::INF) {
    *base_delay_out = reference_delay;
  }
  if (candidate_delay_out != nullptr && *swap_port != nullptr
      && base_delay != -sta::INF) {
    *candidate_delay_out = base_delay;
  }
}

bool Resizer::swapPins(sta::Instance* inst,
                       sta::LibertyPort* port1,
                       sta::LibertyPort* port2,
                       const bool journal)
{
  sta::Pin* found_pin1 = nullptr;
  sta::Pin* found_pin2 = nullptr;
  sta::Net* net1 = nullptr;
  sta::Net* net2 = nullptr;
  odb::dbModNet* mod_net_pin1 = nullptr;
  odb::dbNet* flat_net_pin1 = nullptr;
  odb::dbModNet* mod_net_pin2 = nullptr;
  odb::dbNet* flat_net_pin2 = nullptr;

  auto pin_iter
      = std::unique_ptr<sta::InstancePinIterator>(network_->pinIterator(inst));
  while (pin_iter->hasNext()) {
    sta::Pin* pin = pin_iter->next();
    sta::Net* net = network_->net(pin);
    sta::LibertyPort* port = network_->libertyPort(pin);
    if (port == nullptr) {
      continue;
    }

    if (port->name() == port1->name()) {
      found_pin1 = pin;
      net1 = net;
      flat_net_pin1 = db_network_->flatNet(found_pin1);
      mod_net_pin1 = db_network_->hierNet(found_pin1);
    }
    if (port->name() == port2->name()) {
      found_pin2 = pin;
      net2 = net;
      flat_net_pin2 = db_network_->flatNet(found_pin2);
      mod_net_pin2 = db_network_->hierNet(found_pin2);
    }
  }

  if (net1 == nullptr || net2 == nullptr) {
    return true;
  }

  // Honor net dont-touch before modifying either pin connection.
  if (flat_net_pin1 != nullptr && flat_net_pin1->isDoNotTouch()) {
    debugPrint(logger_,
               RSZ,
               "swap_pins_move",
               2,
               "REJECT SwapPinsMove {}: Net {} is \"don't touch\"",
               network_->pathName(inst),
               network_->pathName(net1));
    return false;
  }
  if (flat_net_pin2 != nullptr && flat_net_pin2->isDoNotTouch()) {
    debugPrint(logger_,
               RSZ,
               "swap_pins_move",
               2,
               "REJECT SwapPinsMove {}: Net {} is \"don't touch\"",
               network_->pathName(inst),
               network_->pathName(net2));
    return false;
  }

  if (!journal) {
    odb::dbDatabase::beginEco(block_);
  }

  // Keep the dbNet/dbModNet swap local to these iterms. Feed-through
  // structures can legitimately have mixed modnet names on the same flat
  // net, so pin swap must not trigger a global hier/flat reassociation.
  sta_->disconnectPin(found_pin1);
  db_network_->connectPin(
      found_pin1, (sta::Net*) flat_net_pin2, (sta::Net*) mod_net_pin2, false);
  sta_->disconnectPin(found_pin2);
  db_network_->connectPin(
      found_pin2, (sta::Net*) flat_net_pin1, (sta::Net*) mod_net_pin1, false);

  if (!journal) {
    odb::dbDatabase::commitEco(block_);
  }
  return true;
}

void Resizer::setDebugPin(const sta::Pin* pin)
{
  debug_pin_ = pin;
}

void Resizer::setWorstSlackNetsPercent(float percent)
{
  worst_slack_nets_percent_ = percent;
}

void Resizer::annotateInputSlews(sta::Instance* inst,
                                 const sta::Scene* scene,
                                 const sta::MinMax* min_max)
{
  sta::SceneSeq scene1({(sta::Scene*) scene});
  input_slew_map_.clear();
  std::unique_ptr<sta::InstancePinIterator> inst_pin_iter{
      network_->pinIterator(inst)};
  while (inst_pin_iter->hasNext()) {
    sta::Pin* pin = inst_pin_iter->next();
    if (network_->direction(pin)->isInput()) {
      sta::LibertyPort* port = network_->libertyPort(pin);
      if (port) {
        sta::Vertex* vertex = graph_->pinDrvrVertex(pin);
        InputSlews slews;
        slews[sta::RiseFall::rise()->index()]
            = sta_->slew(vertex, sta::RiseFallBoth::rise(), scene1, min_max);
        slews[sta::RiseFall::fall()->index()]
            = sta_->slew(vertex, sta::RiseFallBoth::fall(), scene1, min_max);
        input_slew_map_.emplace(port, slews);
      }
    }
  }
}

void Resizer::resetInputSlews()
{
  input_slew_map_.clear();
}

void Resizer::eliminateDeadLogic(bool clean_nets)
{
  std::vector<const sta::Instance*> queue;
  std::set<const sta::Instance*> kept_instances;

  auto keepInst = [&](const sta::Instance* inst) {
    if (!kept_instances.contains(inst)) {
      kept_instances.insert(inst);
      queue.push_back(inst);
    }
  };

  auto keepPinDriver = [&](sta::Pin* pin) {
    sta::PinSet* drivers = network_->drivers(pin);
    if (drivers) {
      for (const sta::Pin* drvr_pin : *drivers) {
        if (auto inst = network_->instance(drvr_pin)) {
          keepInst(inst);
        }
      }
    }
  };

  auto top_inst = network_->topInstance();
  if (top_inst) {
    auto iter = network_->pinIterator(top_inst);
    while (iter->hasNext()) {
      sta::Pin* pin = iter->next();
      sta::Net* net = network_->net(network_->term(pin));
      sta::PinSet* drivers = network_->drivers(net);
      if (drivers) {
        for (const sta::Pin* drvr_pin : *drivers) {
          if (auto inst = network_->instance(drvr_pin)) {
            keepInst(inst);
          }
        }
      }
    }
    delete iter;
  }

  for (auto inst : network_->leafInstances()) {
    if (!isLogicStdCell(inst) || dontTouch(inst)) {
      keepInst(inst);
    } else {
      auto iter = network_->pinIterator(inst);
      while (iter->hasNext()) {
        sta::Pin* pin = iter->next();
        sta::Net* net = network_->net(pin);
        if (net && dontTouch(net)) {
          keepInst(inst);
        }
      }
      delete iter;
    }
  }

  while (!queue.empty()) {
    const sta::Instance* inst = queue.back();
    queue.pop_back();
    auto iter = network_->pinIterator(inst);
    while (iter->hasNext()) {
      keepPinDriver(iter->next());
    }
    delete iter;
  }

  int remove_inst_count = 0, remove_net_count = 0;
  for (auto inst : network_->leafInstances()) {
    if (!kept_instances.contains(inst)) {
      sta_->deleteInstance((sta::Instance*) inst);
      remove_inst_count++;
    }
  }

  if (clean_nets) {
    auto nets = db_network_->block()->getNets();
    for (auto it = nets.begin(); it != nets.end();) {
      if (!dontTouch(db_network_->dbToSta(*it)) && !it->isSpecial()
          && it->getITerms().empty() && it->getBTerms().empty()) {
        it = odb::dbNet::destroy(it);
        remove_net_count++;
      } else {
        it++;
      }
    }
  }

  logger_->report("Removed {} unused instances and {} unused nets.",
                  remove_inst_count,
                  remove_net_count);
}

void Resizer::postReadLiberty()
{
  copyDontUseFromLiberty();
  swappable_cells_cache_.clear();
  target_load_map_ = nullptr;
  clearEquivCells();
}

void Resizer::copyDontUseFromLiberty()
{
  std::unique_ptr<sta::LibertyLibraryIterator> itr(
      db_network_->libertyLibraryIterator());

  while (itr->hasNext()) {
    sta::LibertyLibrary* lib = itr->next();

    std::unique_ptr<sta::ConcreteLibraryCellIterator> cells(
        lib->cellIterator());

    while (cells->hasNext()) {
      sta::LibertyCell* lib_cell = cells->next()->libertyCell();
      if (lib_cell == nullptr) {
        continue;
      }

      if (lib_cell->dontUse()) {
        setDontUse(lib_cell, true);
      }
    }
  }
}

void Resizer::fullyRebuffer(sta::Pin* user_pin)
{
  rebuffer_->fullyRebuffer(user_pin);
}

////////////////////////////////////////////////////////////////

void Resizer::setDebugGraphics(std::shared_ptr<ResizerObserver> graphics)
{
  repair_design_->setDebugGraphics(graphics);
  graphics_ = std::move(graphics);
}

MoveType Resizer::moveTypeFromString(const std::string& s) const
{
  std::string lower = s;
  std::ranges::transform(lower, lower.begin(), ::tolower);
  if (lower == "buffer") {
    return MoveType::kBuffer;
  }
  if (lower == "unbuffer") {
    return MoveType::kUnbuffer;
  }
  if (lower == "swap") {
    return MoveType::kSwapPins;
  }
  if (lower == "sizeup") {
    return MoveType::kSizeUp;
  }
  if (lower == "size_down_fanout" || lower == "size_down"
      || lower == "sizedown") {
    return MoveType::kSizeDownFanout;
  }
  if (lower == "clone") {
    return MoveType::kClone;
  }
  if (lower == "split") {
    return MoveType::kSplitLoad;
  }
  if (lower == "sizeup_match") {
    return MoveType::kSizeUpMatch;
  }
  if (lower == "vt_swap") {
    return MoveType::kVtSwap;
  }
  if (lower == "reroute") {
    return MoveType::kReroute;
  }
  if (lower == "buffer_to_inverters") {
    return MoveType::kBufferToInverters;
  }
  // The Tcl and Python commands both parse -sequence here.
  logger_->error(RSZ, 3282, "-sequence: Invalid move type: {}.", s);
}

std::vector<MoveType> Resizer::parseMoveSequence(
    const std::string& sequence) const
{
  std::vector<MoveType> result;
  // Replace commas with spaces to support both separators
  std::string normalized(sequence);
  std::ranges::replace(normalized, ',', ' ');
  std::stringstream ss(normalized);
  std::string item;
  while (ss >> item) {
    std::string lower = item;
    std::ranges::transform(lower, lower.begin(), ::tolower);
    if (lower == "size") {
      result.push_back(MoveType::kSizeUp);
      result.push_back(MoveType::kSizeDownFanout);
      continue;
    }
    result.push_back(moveTypeFromString(lower));
  }
  return result;
}

RepairEffort Resizer::repairEffortFromString(const std::string& effort) const
{
  if (effort == "low") {
    return RepairEffort::kLow;
  }

  if (effort == "medium") {
    return RepairEffort::kMedium;
  }

  // The Tcl and Python commands both parse -effort here.
  if (effort != "high") {
    logger_->error(RSZ, 3242, "-effort must be low, medium or high.");
  }
  return RepairEffort::kHigh;
}

bool Resizer::okToBufferNet(const sta::Pin* driver_pin) const
{
  if (isTristateDriver(driver_pin)) {
    return false;
  }

  const sta::Net* net = db_network_->dbToSta(db_network_->flatNet(driver_pin));

  if (!net) {
    return false;
  }

  if (dontTouch(net)) {
    return false;
  }

  odb::dbNet* db_net = db_network_->staToDb(net);

  return !(db_net->isConnectedByAbutment() || db_net->isSpecial())
         && isPlacedNet(db_net);
}

bool Resizer::isPlacedNet(const odb::dbNet* net) const
{
  return !placed_net_ || placed_net_(net);
}

sta::LibertyCell* Resizer::selectBetterRfDriveVtCell(
    sta::LibertyCell* curr_cell)
{
  if (!curr_cell) {
    return nullptr;
  }
  const sta::LibertyCellSeq equiv_cells = getVTEquivCells(curr_cell);
  auto it = std::ranges::find(equiv_cells, curr_cell);
  if (it == equiv_cells.end()) {
    return nullptr;
  }
  sta::LibertyCell* running_best = curr_cell;
  for (++it; it != equiv_cells.end(); ++it) {
    sta::LibertyCell* cand_cell = *it;
    bool weakens_drive = false;
    for (sta::Scene* scene : sta_->scenes()) {
      const int lib_ap = scene->libertyIndex(max_);
      sta::LibertyCell* best_corner = running_best->sceneCell(lib_ap);
      if (best_corner == nullptr) {
        continue;
      }
      sta::LibertyCell* cand_corner = cand_cell->sceneCell(lib_ap);
      if (cand_corner == nullptr) {
        weakens_drive = true;
        break;
      }
      sta::LibertyCellPortIterator port_iter(best_corner);
      while (port_iter.hasNext()) {
        sta::LibertyPort* best_port = port_iter.next();
        if (!best_port->direction()->isAnyOutput()) {
          continue;
        }
        sta::LibertyPort* cand_port
            = cand_corner->findLibertyPort(best_port->name());
        if (cand_port == nullptr
            || cand_port->driveResistance(sta::RiseFall::rise(), max_)
                   > best_port->driveResistance(sta::RiseFall::rise(), max_)
            || cand_port->driveResistance(sta::RiseFall::fall(), max_)
                   > best_port->driveResistance(sta::RiseFall::fall(), max_)) {
          weakens_drive = true;
          break;
        }
      }
      if (weakens_drive) {
        break;
      }
    }
    if (!weakens_drive) {
      running_best = cand_cell;
    }
  }
  return running_best != curr_cell ? running_best : nullptr;
}

// Check if current instance can be swapped to the
// fastest VT variant.  If not, mark it as such.
bool Resizer::checkAndMarkVTSwappable(
    sta::Instance* inst,
    std::unordered_set<sta::Instance*>& notSwappable,
    sta::LibertyCell*& best_lib_cell)
{
  best_lib_cell = nullptr;
  if (notSwappable.contains(inst)) {
    return false;
  }
  if (dontTouch(inst) || !isLogicStdCell(inst)) {
    notSwappable.insert(inst);
    return false;
  }
  sta::Cell* cell = network_->cell(inst);
  if (!cell) {
    notSwappable.insert(inst);
    return false;
  }
  sta::LibertyCell* curr_lib_cell = network_->libertyCell(cell);
  best_lib_cell = selectBetterRfDriveVtCell(curr_lib_cell);
  if (best_lib_cell == nullptr) {
    notSwappable.insert(inst);
    return false;
  }

  return true;
}

bool Resizer::isClockCellCandidate(sta::LibertyCell* cell)
{
  // Exclude Liberty-only cells (e.g. pad models) with no physical LEF master.
  return (!cell->dontUse() && !this->dontUse(cell) && !cell->alwaysOn()
          && !cell->isIsolationCell() && !cell->isLevelShifter()
          && db_network_->staToDb(cell) != nullptr);
}

////////////////////////////////////////////////////////////////
// sta::Clock buffer pattern configuration

static bool containsIgnoreCase(const std::string& str,
                               const std::string& substr)
{
  auto it = std::ranges::search(str, substr, [](char a, char b) {
    return std::tolower(static_cast<unsigned char>(a))
           == std::tolower(static_cast<unsigned char>(b));
  });
  return !it.empty();  // Check if subrange is non-empty
}

void Resizer::setClockBufferString(const std::string& clk_str)
{
  clock_buffer_string_ = clk_str;
  clock_buffer_footprint_.clear();
  swappable_cells_cache_.clear();
  logger_->info(RSZ, 205, "Clock buffer string set to '{}'", clk_str);
}

void Resizer::setClockBufferFootprint(const std::string& footprint)
{
  clock_buffer_footprint_ = footprint;
  clock_buffer_string_.clear();
  swappable_cells_cache_.clear();
  logger_->info(RSZ, 206, "Clock buffer footprint set to '{}'", footprint);
}

void Resizer::resetClockBufferPattern()
{
  clock_buffer_string_.clear();
  clock_buffer_footprint_.clear();
  swappable_cells_cache_.clear();
  logger_->info(RSZ, 207, "Clock buffer string and footprint have been reset");
}

BufferUse Resizer::getBufferUse(sta::LibertyCell* buffer)
{
  // is_clock_cell is a custom lib attribute that may not exist,
  // so we also use the name/footprint pattern to help
  if (buffer->isClockCell()) {
    return BufferUse::CLOCK;
  }

  if (!clock_buffer_string_.empty()) {
    if (containsIgnoreCase(buffer->name(), clock_buffer_string_)) {
      return BufferUse::CLOCK;
    }
  } else if (!clock_buffer_footprint_.empty()) {
    const std::string& footprint = buffer->footprint();
    if (containsIgnoreCase(footprint, clock_buffer_footprint_)) {
      return BufferUse::CLOCK;
    }
  } else {
    // Default: check for "CLKBUF" in cell name
    if (containsIgnoreCase(buffer->name(), "CLKBUF")) {
      return BufferUse::CLOCK;
    }
  }

  return BufferUse::DATA;
}

////////////////////////////////////////////////////////////////

void Resizer::inferClockBufferList(const char* lib_name,
                                   std::vector<std::string>& buffers)
{
  // Lists to store different types of clock buffer candidates based on several
  // criteria.
  std::vector<sta::LibertyCell*> clock_cell_attribute_buffers;
  std::vector<sta::LibertyCell*> lef_use_clock_buffers;
  std::vector<sta::LibertyCell*> user_clock_buffers;
  std::vector<sta::LibertyCell*> clkbuf_pattern_buffers;
  std::vector<sta::LibertyCell*> buf_pattern_buffers;
  std::vector<sta::LibertyCell*> all_candidate_buffers;

  // Determine the pattern to use for clock buffer matching.
  // If user has configured a string or footprint via set_opt_config, use that.
  // Otherwise, fall back to the default "CLKBUF" pattern.
  bool use_user_string = hasClockBufferString();
  bool use_user_footprint = hasClockBufferFootprint();

  // 1. Iterate over all liberty libraries to find candidate cells.
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      network_->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    // Filter by library name if provided.
    if (lib_name != nullptr && strcmp(lib->name().c_str(), lib_name) != 0) {
      continue;
    }

    // Collect candidates by checking cell attributes and LEF pin signal types.
    for (sta::LibertyCell* buffer : *lib->buffers()) {
      if (!isClockCellCandidate(buffer)) {
        continue;
      }
      all_candidate_buffers.emplace_back(buffer);

      // Priority 1: Check for explicit "is_clock_cell" attribute in liberty.
      if (buffer->isClockCell()) {
        clock_cell_attribute_buffers.emplace_back(buffer);
      }

      // Priority 2: Check for any input pin with LEF signal type set to CLOCK.
      odb::dbMaster* master = db_->findMaster(buffer->name().c_str());
      for (odb::dbMTerm* mterm : master->getMTerms()) {
        if (mterm->getIoType() == odb::dbIoType::INPUT
            && mterm->getSigType() == odb::dbSigType::CLOCK) {
          lef_use_clock_buffers.emplace_back(buffer);
          break;  // Avoid duplicates for multiple clock pins
        }
      }

      // Priority 3: User-configured string or footprint matching.
      if (use_user_string) {
        if (containsIgnoreCase(buffer->name(), clock_buffer_string_)) {
          user_clock_buffers.emplace_back(buffer);
        }
      } else if (use_user_footprint) {
        const std::string& footprint = buffer->footprint();
        if (containsIgnoreCase(footprint, clock_buffer_footprint_)) {
          user_clock_buffers.emplace_back(buffer);
        }
      }

      // Priority 4: Default CLKBUF pattern matching (case-insensitive).
      if (containsIgnoreCase(buffer->name(), "CLKBUF")) {
        clkbuf_pattern_buffers.emplace_back(buffer);
      }

      // Priority 5: General BUF pattern matching (case-insensitive).
      if (containsIgnoreCase(buffer->name(), "BUF")) {
        buf_pattern_buffers.emplace_back(buffer);
      }
    }
  }

  // 2. Select the final list of buffers based on the defined priority.
  // We take the first non-empty set found.
  std::vector<sta::LibertyCell*>* selected_ptr = nullptr;
  if (!clock_cell_attribute_buffers.empty()) {
    selected_ptr = &clock_cell_attribute_buffers;
    for (sta::LibertyCell* buffer : *selected_ptr) {
      debugPrint(logger_,
                 RSZ,
                 "inferClockBufferList",
                 1,
                 "{} has clock cell attribute",
                 buffer->name());
    }
  } else if (!lef_use_clock_buffers.empty()) {
    selected_ptr = &lef_use_clock_buffers;
    for (sta::LibertyCell* buffer : *selected_ptr) {
      odb::dbMaster* master = db_->findMaster(buffer->name().c_str());
      for (odb::dbMTerm* mterm : master->getMTerms()) {
        if (mterm->getIoType() == odb::dbIoType::INPUT
            && mterm->getSigType() == odb::dbSigType::CLOCK) {
          debugPrint(logger_,
                     RSZ,
                     "inferClockBufferList",
                     1,
                     "{} has input port {} with LEF USE as CLOCK",
                     buffer->name(),
                     mterm->getName());
          break;
        }
      }
    }
  } else if (!user_clock_buffers.empty()) {
    // Priority 3: User-configured string or footprint matching.
    selected_ptr = &user_clock_buffers;
    for (sta::LibertyCell* buffer : *selected_ptr) {
      if (use_user_string) {
        debugPrint(logger_,
                   RSZ,
                   "inferClockBufferList",
                   1,
                   "{} found by user-configured string '{}'",
                   buffer->name(),
                   clock_buffer_string_);
      } else if (use_user_footprint) {
        debugPrint(logger_,
                   RSZ,
                   "inferClockBufferList",
                   1,
                   "{} found by user-configured footprint '{}'",
                   buffer->name(),
                   clock_buffer_footprint_);
      }
    }
  } else if (!clkbuf_pattern_buffers.empty()) {
    // Priority 4: Default CLKBUF pattern matching.
    selected_ptr = &clkbuf_pattern_buffers;
    for (sta::LibertyCell* buffer : *selected_ptr) {
      debugPrint(logger_,
                 RSZ,
                 "inferClockBufferList",
                 1,
                 "{} found by 'CLKBUF' pattern match",
                 buffer->name());
    }
  } else if (!buf_pattern_buffers.empty()) {
    selected_ptr = &buf_pattern_buffers;
    for (sta::LibertyCell* buffer : *selected_ptr) {
      debugPrint(logger_,
                 RSZ,
                 "inferClockBufferList",
                 1,
                 "{} found by 'BUF' pattern match",
                 buffer->name());
    }
  } else {
    // Priority 5: Fallback to all buffers that are valid clock cell candidates.
    debugPrint(logger_,
               RSZ,
               "inferClockBufferList",
               1,
               "No buffers with clock attributes or name patterns found, using "
               "all buffers");
    selected_ptr = &all_candidate_buffers;
    if (selected_ptr->empty()) {
      logger_->error(
          RSZ,
          110,
          "No clock buffer candidates could be found from any libraries.");
    }
  }

  // 3. Finalize the inferred list: store it in Resizer and populate the output
  // vector of buffer names.
  if (selected_ptr != nullptr) {
    setClockBuffersList(*selected_ptr);

    for (sta::LibertyCell* buffer : *selected_ptr) {
      buffers.emplace_back(buffer->name());
      debugPrint(logger_,
                 RSZ,
                 "inferClockBufferList",
                 1,
                 "{} has been inferred as clock buffer",
                 buffer->name());
    }
  }
}

// Compute a slew shape factor for Elmore approximation
void Resizer::computeSlewShapeFactor()
{
  using sta::RiseFall;
  const sta::LibertyLibrary* library = network_->defaultLibertyLibrary();
  float factor = 0.0;
  for (auto rf : RiseFall::range()) {
    // cast both rise and fall into 1->0 transition
    float th_low, th_high;
    if (rf == RiseFall::rise()) {
      // flip
      th_low = 1.0 - library->slewUpperThreshold(rf);
      th_high = 1.0 - library->slewLowerThreshold(rf);
    } else {
      th_low = library->slewLowerThreshold(rf);
      th_high = library->slewUpperThreshold(rf);
    }
    // compute crossing times assuming RC=1 where R is driving resistance and C
    // is load
    float t_high = -log(th_high);
    float t_low = -log(th_low);
    // scale by slew derate
    float rf_factor = (t_low - t_high) / library->slewDerateFromLibrary();
    // check the factor has the right order of magnitude
    if (!(rf_factor >= 0.1 && rf_factor <= 10.0)) {
      logger_->error(
          RSZ,
          101,
          "Elmore slew modeling shape factor is out of range: {:.3e} for {}",
          rf_factor,
          rf->name());
    }
    debugPrint(logger_,
               RSZ,
               "lib_preprocessing",
               1,
               "transition {} shape factor {:.3e}",
               rf->name(),
               rf_factor);
    factor = std::max(factor, rf_factor);
  }
  // Apply 10% modeling pessmism
  const float pessimism = 0.10;
  slew_shape_factor_ = factor * (1 + pessimism);
}

sta::Slew Resizer::findDriverSlewForLoad(sta::Pin* drvr_pin,
                                         float load,
                                         const sta::Scene* scene)
{
  float max_slew = 0;

  sta::Instance* inst = network_->instance(drvr_pin);
  const sta::Pvt* pvt = scene->sdc()->pvt(inst, max_);
  if (pvt == nullptr) {
    pvt = scene->sdc()->operatingConditions(max_);
  }

  sta::VertexInEdgeIterator edge_iter(graph_->pinDrvrVertex(drvr_pin), graph_);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    sta::TimingArcSet* arc_set = edge->timingArcSet();
    const sta::TimingRole* role = arc_set->role();
    if (!role->isTimingCheck() && role != sta::TimingRole::tristateDisable()
        && role != sta::TimingRole::tristateEnable()
        && role != sta::TimingRole::clockTreePathMin()
        && role != sta::TimingRole::clockTreePathMax()) {
      for (sta::TimingArc* arc : arc_set->arcs()) {
        const sta::RiseFall* in_rf = arc->fromEdge()->asRiseFall();
        sta::Slew in_slew = graph_delay_calc_->edgeFromSlew(
            edge->from(graph_), in_rf, role, scene, max_);
        sta::GateTimingModel* model
            = dynamic_cast<sta::GateTimingModel*>(arc->model());
        if (model) {
          float arc_delay, arc_slew;
          model->gateDelay(pvt, in_slew, load, arc_delay, arc_slew);
          max_slew = std::max(max_slew, arc_slew);
        }
      }
    }
  }

  return max_slew;
}

// Compute new delays and slews for the driver that drives the buffer
// Return delays, slews and load cap before and after the buffer removal
bool Resizer::computeNewDelaysSlews(
    sta::Pin* driver_pin,
    sta::Instance* buffer,
    const sta::Scene* corner,
    // return values
    sta::ArcDelay old_delay[sta::RiseFall::index_count],
    sta::ArcDelay new_delay[sta::RiseFall::index_count],
    sta::Slew old_drvr_slew[sta::RiseFall::index_count],
    sta::Slew new_drvr_slew[sta::RiseFall::index_count],
    // caps seen by driver_pin
    float& old_load_cap,
    float& new_load_cap)
{
  // Prep for delay calc
  sta::GraphDelayCalc* dcalc = sta_->graphDelayCalc();
  sta::LibertyPort* driver_port = network_->libertyPort(driver_pin);
  if (driver_port == nullptr) {
    return false;
  }

  sta::LibertyCell* buffer_cell = network_->libertyCell(buffer);
  if (!buffer_cell || !buffer_cell->isBuffer()) {
    return false;
  }

  sta::LibertyPort *buffer_input_port, *buffer_output_port;
  buffer_cell->bufferPorts(buffer_input_port, buffer_output_port);
  if (!buffer_input_port || !buffer_output_port) {
    return false;
  }
  sta::Pin* buffer_out_pin = network_->findPin(buffer, buffer_output_port);
  if (!buffer_out_pin) {
    return false;
  }

  annotateInputSlews(network_->instance(driver_pin), corner, max_);

  // Compute current delays/slews/loads
  old_load_cap = dcalc->loadCap(driver_pin, corner, max_);
  gateDelays(driver_port, old_load_cap, corner, max_, old_delay, old_drvr_slew);

  // new_load_cap = current_load_on_driver + load_after_buffer -
  // buffer_input_cap
  new_load_cap = old_load_cap + dcalc->loadCap(buffer_out_pin, corner, max_)
                 - portCapacitance(buffer_input_port, corner);

  // Compute new delays/slews with updated lods
  gateDelays(driver_port, new_load_cap, corner, max_, new_delay, new_drvr_slew);

  resetInputSlews();
  return true;
}

bool Resizer::estimateSlewsAfterBufferRemoval(
    sta::Pin* drvr_pin,
    sta::Instance* buffer_instance,
    sta::Slew drvr_slew,
    const sta::Scene* corner,
    std::map<const sta::Pin*, float>& load_pin_slew)
{
  using BnetPtr = BufferedNetPtr;

  sta::LibertyCell* cell = network_->libertyCell(buffer_instance);
  if (!cell->isBuffer()) {
    return false;
  }
  sta::LibertyPort *in_port, *out_port;
  cell->bufferPorts(in_port, out_port);

  sta::Pin* buffer_load_pin = network_->findPin(buffer_instance, in_port);
  sta::Pin* buffer_drvr_pin = network_->findPin(buffer_instance, out_port);
  if (!buffer_load_pin || !buffer_drvr_pin) {
    logger_->report("Failed to find buffer pins\n");
    return false;
  }

  BnetPtr tree1 = makeBufferedNet(drvr_pin, corner);
  BnetPtr tree2 = makeBufferedNet(buffer_drvr_pin, corner);
  if (!tree1 || !tree2) {
    return false;
  }
  BnetPtr stitched_tree = stitchTrees(tree1, buffer_load_pin, tree2);

  if (stitched_tree == tree1) {
    return false;
  }

  sta::SceneSeq scenes({const_cast<sta::Scene*>(corner)});

  // Calibration part 1 for input path: drvr_pin -> buffer_load_pin (tree1)
  // Get current driver slew with buffer in place
  //
  // drvr_pin --> buffer_load_pin --> buffer_drvr_pin --> load_pin
  //          tree1                                 tree2
  //
  sta::Vertex* drvr_vertex = graph_->pinDrvrVertex(drvr_pin);
  assert(drvr_vertex != nullptr);
  float drvr_slew_with_buf
      = sta_->slew(drvr_vertex, sta::RiseFallBoth::riseFall(), scenes, max_);
  std::map<const sta::Pin*, float> drv2buf_slew;
  if (!estimateSlewsInTree(
          drvr_pin, drvr_slew_with_buf, tree1, corner, drv2buf_slew)) {
    return false;
  }
  auto it = drv2buf_slew.find(buffer_load_pin);
  if (it == drv2buf_slew.end()) {
    return false;
  }
  float estimated_drv2buf_slew = it->second;
  sta::Vertex* buf_load_vertex = graph_->pinLoadVertex(buffer_load_pin);
  assert(buf_load_vertex != nullptr);
  float actual_drv2buf_slew = sta_->slew(
      buf_load_vertex, sta::RiseFallBoth::riseFall(), scenes, max_);
  float in_calib_factor = !sta::fuzzyZero(estimated_drv2buf_slew)
                              ? (actual_drv2buf_slew / estimated_drv2buf_slew)
                              : 1.0f;
  debugPrint(logger_,
             RSZ,
             "slew_check",
             1,
             "estimated drv2buf slew at buffer load pin {} ={} actual slew={}:"
             " in_calib={}",
             network_->name(buffer_load_pin),
             estimated_drv2buf_slew,
             actual_drv2buf_slew,
             in_calib_factor);

  //
  // Calibration part 2 for output path: buffer_drvr_pin -> load_pin (tree2)
  //
  sta::Vertex* buf_drvr_vertex = graph_->pinDrvrVertex(buffer_drvr_pin);
  assert(buf_drvr_vertex != nullptr);
  float buf_drvr_slew = sta_->slew(
      buf_drvr_vertex, sta::RiseFallBoth::riseFall(), scenes, max_);
  std::map<const sta::Pin*, float> buf2load_slew;
  if (!estimateSlewsInTree(
          buffer_drvr_pin, buf_drvr_slew, tree2, corner, buf2load_slew)) {
    return false;
  }
  std::map<const sta::Pin*, float> out_calib_factors;
  for (const auto& [load_pin, estimated_buf2load_slew] : buf2load_slew) {
    sta::Vertex* load_vertex = graph_->pinLoadVertex(load_pin);
    assert(load_vertex != nullptr);
    float actual_buf2load_slew
        = sta_->slew(load_vertex, sta::RiseFallBoth::riseFall(), scenes, max_);
    float out_calib_factor
        = !sta::fuzzyZero(estimated_buf2load_slew)
              ? (actual_buf2load_slew / estimated_buf2load_slew)
              : 1.0f;
    out_calib_factors[load_pin] = in_calib_factor * out_calib_factor;

    debugPrint(logger_,
               RSZ,
               "slew_check",
               1,
               "estimated buf2load slew at load pin {} ={} actual slew={}:"
               " in_calib={} out_calib={}",
               network_->name(load_pin),
               estimated_buf2load_slew,
               actual_buf2load_slew,
               in_calib_factor,
               out_calib_factor);
  }

  // Estimate slews in stitched tree with driver slew after buffer removal
  if (!estimateSlewsInTree(
          drvr_pin, drvr_slew, stitched_tree, corner, load_pin_slew)) {
    return false;
  }

  // Apply calibration factors
  for (auto it = load_pin_slew.begin(); it != load_pin_slew.end(); ++it) {
    auto calib_it = out_calib_factors.find(it->first);
    if (calib_it != out_calib_factors.end()) {
      it->second *= calib_it->second;
      debugPrint(logger_,
                 RSZ,
                 "slew_check",
                 1,
                 "load pin {} has slew {}: calib_factor {}",
                 network_->name(it->first),
                 it->second,
                 calib_it->second);
    }
  }

  return true;
}

bool Resizer::estimateSlewsInTree(
    sta::Pin* drvr_pin,
    sta::Slew drvr_slew,
    const BufferedNetPtr& tree,
    const sta::Scene* corner,
    std::map<const sta::Pin*, float>& load_pin_slew)
{
  if (!tree) {
    logger_->report("Tree is null\n");
    return false;
  }

  load_pin_slew.clear();

  float worst_slew_slack = std::numeric_limits<float>::infinity();
  float worst_pin_slew = 0.0f;
  const sta::Pin* worst_pin = nullptr;

  debugPrint(logger_,
             RSZ,
             "slew_check",
             3,
             "drvr pin slew {}",
             delayAsString(drvr_slew, this));

  using BnetType = BufferedNetType;
  using BnetPtr = BufferedNetPtr;

  // Propagate slew through the tree - inline the visitor
  visitTree(
      [&](auto& recurse, int level, const BnetPtr& node, double upstream_slew)
          -> int {
        if (!node) {
          return 0;
        }

        switch (node->type()) {
          case BnetType::via: {
            double r_via
                = node->viaResistance(corner, this, estimate_parasitics_);
            double t_via = r_via * node->ref()->cap() * slew_shape_factor_;
            debugPrint(logger_,
                       RSZ,
                       "slew_check",
                       3,
                       "{:{}s}via degradation {}",
                       "",
                       level,
                       delayAsString(t_via, this));
            recurse(node->ref(), upstream_slew + t_via);
            return 0;
          }
          case BnetType::wire: {
            odb::Point from_loc = node->location();
            odb::Point to_loc = node->ref()->location();
            double length
                = dbuToMeters(odb::Point::manhattanDistance(from_loc, to_loc));
            double unit_res, unit_cap;
            node->wireRC(
                corner, this, estimate_parasitics_, unit_res, unit_cap);
            double t_wire = length * unit_res
                            * (node->ref()->cap() + length * unit_cap / 2)
                            * slew_shape_factor_;
            debugPrint(logger_,
                       RSZ,
                       "slew_check",
                       3,
                       "{:{}s}wire degradation {}",
                       "",
                       level,
                       delayAsString(t_wire, this));
            recurse(node->ref(), upstream_slew + t_wire);
            return 0;
          }
          case BnetType::junction:
            recurse(node->ref(), upstream_slew);
            recurse(node->ref2(), upstream_slew);
            return 0;
          case BnetType::load: {
            debugPrint(logger_,
                       RSZ,
                       "slew_check",
                       3,
                       "{:{}s}load {} slew {}",
                       "",
                       level,
                       network_->name(node->loadPin()),
                       delayAsString(upstream_slew, this));
            load_pin_slew[node->loadPin()] = upstream_slew;
            double load_slew_slack = node->maxLoadSlew() - upstream_slew;
            if (load_slew_slack < worst_slew_slack) {
              worst_slew_slack = load_slew_slack;
              worst_pin_slew = upstream_slew;
              worst_pin = node->loadPin();
            }
            return 0;
          }
          case BnetType::buffer: {
            abort();
          }
        }
        return 0;
      },
      tree,
      drvr_slew);

  if (worst_pin) {
    debugPrint(logger_,
               RSZ,
               "slew_check",
               1,
               "worst pin {} slew {}",
               network_->name(worst_pin),
               delayAsString(worst_pin_slew, sta_));
  }

  return true;
}

sta::LibertyCell* Resizer::lowestDriveBufferCell() const
{
  return buffer_lowest_drive_;
}

void Resizer::findSwapPinCandidate(sta::LibertyPort* input_port,
                                   sta::LibertyPort* drvr_port,
                                   const sta::LibertyPortSet& equiv_ports,
                                   const float load_cap,
                                   const sta::Scene* scene,
                                   const sta::MinMax* min_max,
                                   sta::LibertyPort** swap_port)
{
  sta::LibertyPortSeq equiv_ports_seq;
  for (sta::LibertyPort* port : equiv_ports) {
    equiv_ports_seq.push_back(port);
  }
  findSwapPinCandidate(input_port,
                       drvr_port,
                       equiv_ports_seq,
                       load_cap,
                       scene,
                       min_max,
                       swap_port);
}

float Resizer::maxCapIncrease(const sta::Pin* drvr_pin)
{
  float cap;
  float max_cap;
  float cap_slack;
  const sta::Scene* corner;
  const sta::RiseFall* tr;
  sta_->checkCapacitance(
      drvr_pin, sta_->scenes(), max_, cap, max_cap, cap_slack, tr, corner);

  if (max_cap > 0.0 && corner != nullptr) {
    // A violating driver may not get worse.
    if (cap_slack < 0.0) {
      return 0.0f;
    }
    return max_cap - cap;
  }
  return std::numeric_limits<float>::infinity();
}

bool Resizer::checkMaxCapOK(const sta::Pin* drvr_pin, const float cap_delta)
{
  return cap_delta <= maxCapIncrease(drvr_pin);
}

bool Resizer::replacementPreservesMaxCap(sta::Instance* inst,
                                         const sta::LibertyCell* replacement,
                                         const sta::Mode* mode,
                                         const bool estimate_wires)
{
  if (replacement == nullptr) {
    return false;
  }

  const sta::LibertyCell* current_cell = network_->libertyCell(inst);
  if (current_cell == nullptr) {
    return true;
  }

  return inputPinsKeepMaxCap(
      inst, current_cell, replacement, mode, estimate_wires, false);
}

bool Resizer::swappedInputPinsKeepMaxCap(sta::Instance* inst,
                                         const sta::LibertyCell* before_cell,
                                         const sta::Mode* mode)
{
  const sta::LibertyCell* after_cell = network_->libertyCell(inst);
  if (before_cell == nullptr || after_cell == nullptr) {
    return true;
  }

  return inputPinsKeepMaxCap(inst, before_cell, after_cell, mode, false, true);
}

bool Resizer::inputPinsKeepMaxCap(sta::Instance* inst,
                                  const sta::LibertyCell* before_cell,
                                  const sta::LibertyCell* after_cell,
                                  const sta::Mode* mode,
                                  const bool estimate_wires,
                                  const bool already_applied)
{
  // Reject replacements that overload any fanin net of the swapped instance.
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network_->pinIterator(inst));
  while (pin_iter->hasNext()) {
    sta::Pin* pin = pin_iter->next();
    if (!network_->direction(pin)->isAnyInput()) {
      continue;
    }

    sta::PinSet* drivers = network_->drivers(pin);
    if (drivers == nullptr) {
      continue;
    }

    if (skipsFaninMaxCap(pin, mode)) {
      continue;
    }

    const float old_cap = inputPinCapacitance(network_, pin, before_cell, max_);
    const float new_cap = inputPinCapacitance(network_, pin, after_cell, max_);
    const float cap_delta = new_cap - old_cap;
    if (cap_delta <= 0.0f) {
      continue;
    }

    for (const sta::Pin* driver_pin : *drivers) {
      if (estimate_wires) {
        estimate_parasitics_->ensureWireParasitic(driver_pin);
      }
      if (already_applied) {
        float cap = 0.0f;
        float max_cap = 0.0f;
        float cap_slack = 0.0f;
        const sta::Scene* corner = nullptr;
        const sta::RiseFall* tr = nullptr;
        sta_->checkCapacitance(driver_pin,
                               sta_->scenes(),
                               max_,
                               cap,
                               max_cap,
                               cap_slack,
                               tr,
                               corner);
        if (max_cap > 0.0f && corner != nullptr && cap_slack < 0.0f) {
          return false;
        }
      } else if (!checkMaxCapOK(driver_pin, cap_delta)) {
        return false;
      }
    }
  }
  return true;
}

bool Resizer::skipsFaninMaxCap(const sta::Pin* pin, const sta::Mode* mode)
{
  // Skip the max-cap check on a register clock pin only when its clock is
  // ideal: the clock net's capacitance is irrelevant to timing then.
  if (network_->isRegClkPin(pin) && mode != nullptr
      && mode->clkNetwork()->isIdealClock(pin)) {
    return true;
  }

  // Skip the max-cap check on scan-enable/scan-in pins because they
  // tend to be high fanout pins
  if (db_network_ != nullptr) {
    odb::dbITerm* iterm = nullptr;
    odb::dbBTerm* bterm = nullptr;
    odb::dbModITerm* moditerm = nullptr;
    db_network_->staToDb(pin, iterm, bterm, moditerm);
    if (iterm != nullptr
        && (db_network_->isScanEnable(iterm) || db_network_->isScanIn(iterm))) {
      return true;
    }
  }
  return false;
}

std::vector<Resizer::InputCapBudget> Resizer::inputCapBudgets(
    sta::Instance* inst,
    const sta::Mode* mode)
{
  std::vector<InputCapBudget> budgets;
  sta::LibertyCell* current_cell = network_->libertyCell(inst);
  if (current_cell == nullptr) {
    return budgets;
  }

  // One STA capacitance check per fanin driver, shared by every replacement.
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network_->pinIterator(inst));
  while (pin_iter->hasNext()) {
    sta::Pin* pin = pin_iter->next();
    if (!network_->direction(pin)->isAnyInput()) {
      continue;
    }

    sta::PinSet* drivers = network_->drivers(pin);
    sta::LibertyPort* port = network_->libertyPort(pin);
    if (drivers == nullptr || port == nullptr) {
      continue;
    }
    // Same exemptions as replacementPreservesMaxCap(), so generation screens
    // like apply() checks.
    if (skipsFaninMaxCap(pin, mode)) {
      continue;
    }

    InputCapBudget budget;
    budget.port = port;
    budget.current_cap = inputPinCapacitance(network_, pin, current_cell, max_);
    for (const sta::Pin* driver_pin : *drivers) {
      budget.max_cap_increase
          = std::min(budget.max_cap_increase, maxCapIncrease(driver_pin));
    }

    budgets.push_back(std::move(budget));
  }

  return budgets;
}

bool Resizer::replacementFitsInputCapBudgets(
    const std::vector<InputCapBudget>& budgets,
    const sta::LibertyCell* replacement) const
{
  if (replacement == nullptr) {
    return false;
  }

  for (const InputCapBudget& budget : budgets) {
    const sta::LibertyPort* cell_port
        = replacement->findLibertyPort(budget.port->name());

    float new_cap = 0.0f;
    if (cell_port != nullptr) {
      for (const sta::RiseFall* rf : sta::RiseFall::range()) {
        new_cap = std::max(new_cap, cell_port->capacitance(rf, max_));
      }
    }

    const float cap_delta = new_cap - budget.current_cap;
    // Same acceptance rule as checkMaxCapOK() for every driver.
    if (cap_delta > 0.0f && cap_delta > budget.max_cap_increase) {
      return false;
    }
  }

  return true;
}

bool Resizer::estimateInputSlewImpact(
    sta::Instance* instance,
    const sta::Scene* scene,
    const sta::MinMax* min_max,
    const std::array<sta::Slew, sta::RiseFall::index_count>& old_in_slew,
    const std::array<sta::Slew, sta::RiseFall::index_count>& new_in_slew,
    const float delay_adjust,
    const rsz::UnbufferSlackParams& params,
    const bool accept_if_slack_improves)
{
  auto pin_iter = std::unique_ptr<sta::InstancePinIterator>(
      network_->pinIterator(instance));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    if (!network_->direction(pin)->isOutput()) {
      continue;
    }

    sta::LibertyPort* port = network_->libertyPort(pin);
    if (port == nullptr) {
      debugPrint(logger_,
                 utl::RSZ,
                 "remove_buffer",
                 1,
                 "buffer {} is not removed because pin {} has no liberty port",
                 db_network_->name(params.buffer_instance),
                 db_network_->name(pin));
      return false;
    }

    const float load_cap = sta_->graphDelayCalc()->loadCap(pin, scene, min_max);
    sta::ArcDelay old_delay[sta::RiseFall::index_count];
    sta::ArcDelay new_delay[sta::RiseFall::index_count];
    sta::Slew old_slew[sta::RiseFall::index_count];
    sta::Slew new_slew[sta::RiseFall::index_count];
    gateDelays(port,
               load_cap,
               old_in_slew.data(),
               scene,
               min_max,
               old_delay,
               old_slew);
    gateDelays(port,
               load_cap,
               new_in_slew.data(),
               scene,
               min_max,
               new_delay,
               new_slew);

    const float delay_diff
        = std::max(new_delay[sta::RiseFall::riseIndex()]
                       - old_delay[sta::RiseFall::riseIndex()],
                   new_delay[sta::RiseFall::fallIndex()]
                       - old_delay[sta::RiseFall::fallIndex()]);
    const float old_slack = sta_->slack(graph_->pinDrvrVertex(pin), max_)
                            - params.setup_slack_margin;
    const float new_slack
        = old_slack - delay_diff - delay_adjust - params.setup_slack_margin;
    if ((accept_if_slack_improves && sta::fuzzyGreater(old_slack, new_slack))
        || (!accept_if_slack_improves && new_slack < 0)) {
      debugPrint(
          logger_,
          utl::RSZ,
          "remove_buffer",
          1,
          "buffer {} is not removed because pin {} will have a violating "
          "or worse slack of {}",
          db_network_->name(params.buffer_instance),
          db_network_->name(pin),
          new_slack);
      return false;
    }
  }

  return true;
}

// Check the buffer removal's electrical limits and affected setup slack.
bool Resizer::estimatedUnbufferSlackOK(const rsz::UnbufferSlackParams& params,
                                       float* upstream_delay_delta_out,
                                       float* buffer_delay_saved_out)
{
  if (params.scene == nullptr) {
    return false;
  }

  sta::ArcDelay old_delay[sta::RiseFall::index_count];
  sta::ArcDelay new_delay[sta::RiseFall::index_count];
  sta::Slew old_drvr_slew[sta::RiseFall::index_count];
  sta::Slew new_drvr_slew[sta::RiseFall::index_count];
  float old_cap;
  float new_cap;
  if (!computeNewDelaysSlews(params.upstream_driver_pin,
                             params.buffer_instance,
                             params.scene,
                             old_delay,
                             new_delay,
                             old_drvr_slew,
                             new_drvr_slew,
                             old_cap,
                             new_cap)) {
    return false;
  }

  if (!checkMaxCapOK(params.upstream_driver_pin, new_cap - old_cap)) {
    debugPrint(logger_,
               utl::RSZ,
               "remove_buffer",
               1,
               "buffer {} is not removed because of max cap violation",
               db_network_->name(params.buffer_instance));
    return false;
  }

  // Measure both delay terms while checking the proposed removal.
  const sta::RiseFall* upstream_rf = params.upstream_path->transition(sta_);
  const float upstream_delay_delta
      = new_delay[upstream_rf->index()] - old_delay[upstream_rf->index()];
  const float buffer_delay_saved = bufferDelay(
      params.buffer_cell,
      params.buffer_path->transition(sta_),
      sta_->graphDelayCalc()->loadCap(
          params.buffer_output_pin, params.scene, sta::MinMax::max()),
      params.scene,
      sta::MinMax::max());

  std::map<const sta::Pin*, float> load_pin_slew;
  if (!estimateSlewsAfterBufferRemoval(params.upstream_driver_pin,
                                       params.buffer_instance,
                                       new_drvr_slew[upstream_rf->index()],
                                       params.scene,
                                       load_pin_slew)) {
    return false;
  }

  const sta::Scene* scene = params.scene;
  sta::SceneSeq scene_only({const_cast<sta::Scene*>(scene)});
  for (const auto& [load_pin, estimated_new_load_slew] : load_pin_slew) {
    sta::Vertex* load_vertex = graph_->pinLoadVertex(load_pin);
    std::array<sta::Slew, sta::RiseFall::index_count> old_load_slew;
    std::array<sta::Slew, sta::RiseFall::index_count> new_load_slew;
    for (auto rf : sta::RiseFall::range()) {
      old_load_slew[rf->index()] = sta_->slew(
          load_vertex, rf->asRiseFallBoth(), scene_only, sta::MinMax::max());
      new_load_slew[rf->index()] = estimated_new_load_slew;
    }

    debugPrint(
        logger_,
        utl::RSZ,
        "remove_buffer",
        1,
        "estimated in slew at fanout pin {} is {}, prev drvr out slew={}",
        db_network_->name(load_pin),
        estimated_new_load_slew,
        new_drvr_slew[upstream_rf->index()]);

    if (!estimateInputSlewImpact(network_->instance(load_pin),
                                 scene,
                                 sta::MinMax::max(),
                                 old_load_slew,
                                 new_load_slew,
                                 upstream_delay_delta - buffer_delay_saved,
                                 params,
                                 true)) {
      return false;
    }
  }

  sta::Net* input_net = network_->net(params.upstream_driver_pin);
  auto pin_iter = std::unique_ptr<sta::NetConnectedPinIterator>(
      network_->connectedPinIterator(input_net));
  while (pin_iter->hasNext()) {
    const sta::Pin* side_input_pin = pin_iter->next();
    if (network_->isHierarchical(side_input_pin)
        || side_input_pin == params.upstream_driver_pin
        || side_input_pin == params.buffer_input_pin) {
      continue;
    }

    const float old_slack
        = sta_->slack(graph_->pinLoadVertex(side_input_pin), max_);
    const float new_slack
        = old_slack - upstream_delay_delta - params.setup_slack_margin;
    if (new_slack < 0) {
      const float slack_degrad = old_slack - new_slack;
      const float kSlackDegradRatioLimit = 0.1;
      if (old_slack >= 0
          || (old_slack < 0
              && slack_degrad > kSlackDegradRatioLimit * std::abs(old_slack))) {
        debugPrint(
            logger_,
            utl::RSZ,
            "remove_buffer",
            1,
            "buffer {} is not removed because side input pin {} will "
            "have a violating slack of {}: old slack={}, slack margin={}, "
            "upstream_delay_delta={}",
            db_network_->name(params.buffer_instance),
            db_network_->name(side_input_pin),
            new_slack,
            old_slack,
            params.setup_slack_margin,
            upstream_delay_delta);
        return false;
      }
    }

    std::array<sta::Slew, sta::RiseFall::index_count> old_slew;
    std::array<sta::Slew, sta::RiseFall::index_count> new_slew;
    for (auto rf : sta::RiseFall::range()) {
      old_slew[rf->index()] = old_drvr_slew[rf->index()];
      new_slew[rf->index()] = new_drvr_slew[rf->index()];
    }
    if (!estimateInputSlewImpact(network_->instance(side_input_pin),
                                 scene,
                                 sta::MinMax::max(),
                                 old_slew,
                                 new_slew,
                                 upstream_delay_delta,
                                 params,
                                 false)) {
      return false;
    }
  }

  debugPrint(logger_,
             utl::RSZ,
             "remove_buffer",
             1,
             "buffer {} can be removed because direct fanouts and side fanouts "
             "can absorb delay/slew degradation",
             db_network_->name(params.buffer_instance));
  // Reuse these terms for gain scoring only after the slack guard succeeds.
  if (upstream_delay_delta_out != nullptr) {
    *upstream_delay_delta_out = upstream_delay_delta;
  }
  if (buffer_delay_saved_out != nullptr) {
    *buffer_delay_saved_out = buffer_delay_saved;
  }
  return true;
}

}  // namespace rsz

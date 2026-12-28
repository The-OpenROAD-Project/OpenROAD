// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "BalanceRowUsage.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "boost/container_hash/hash.hpp"
#include "boost/polygon/polygon.hpp"  // NOLINT(misc-include-cleaner) Boost polygon headers require a specific include order.
#include "boost/polygon/polygon_90_set_data.hpp"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "engine/OptimizerTypes.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathExpanded.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"
#include "utl/timer.h"

namespace rsz {

using odb::dbBlockage;
using odb::dbBox;
using odb::dbInst;
using odb::dbMaster;
using odb::dbNet;
using odb::dbRow;
using odb::dbSite;
using odb::Rect;

namespace {

constexpr int kTargetRowCyclesPerBin = 24;
constexpr double kMinUtilGap = 0.02;
constexpr double kOverflowRescueThreshold = 0.98;
constexpr double kMaxEqualizedDestUtil = 0.98;
constexpr float kSlackNoise = 1.0e-13f;
constexpr float kDrvSlewNoise = 1.0e-12f;
constexpr float kDrvCapNoise = 1.0e-18f;
constexpr float kTnsDegradeTolerance = 0.005f;
constexpr float kSlewToDelayFactor = 0.3f;
constexpr float kFaninDelaySafetyFactor = 1.3f;
constexpr float kFaninSlewHeadroomSafety = 0.98f;
// Surgical rollbacks before the rest of a pass is reverted.
constexpr int kMaxRollbackIters = 10;

bool isFiniteTiming(const float value)
{
  return std::isfinite(value) && std::abs(value) < sta::INF * 0.5f;
}

bool countsStandardCellMaster(dbMaster* master)
{
  return master != nullptr && !master->isFiller() && !master->isPad()
         && !master->isCover() && !master->isBlock();
}

// dbInst::swapMaster() fails unless both masters have the same pin names.
bool haveSamePins(dbMaster* master, dbMaster* other)
{
  return master->getMTermCount() == other->getMTermCount()
         && std::ranges::all_of(master->getMTerms(), [&](odb::dbMTerm* mterm) {
              return other->findMTerm(mterm->getConstName()) != nullptr;
            });
}

bool hasHardHalo(dbInst* inst)
{
  const dbBox* halo = inst->getHalo();
  return halo != nullptr && !halo->isSoft();
}

Rect haloRect(dbInst* inst, const Rect& box)
{
  const Rect halo = inst->getTransformedHalo();
  return {box.xMin() - halo.xMin(),
          box.yMin() - halo.yMin(),
          box.xMax() + halo.xMax(),
          box.yMax() + halo.yMax()};
}

bool isClockPinAnyMode(sta::dbSta* sta, const sta::Pin* pin)
{
  return std::ranges::any_of(
      sta->modes(), [&](sta::Mode* mode) { return sta->isClock(pin, mode); });
}

void findOutputCapLimit(const sta::LibertyPort* port,
                        const sta::MinMax* max,
                        float& limit,
                        bool& exists)
{
  port->capacitanceLimit(max, limit, exists);
  if (!exists && port->direction()->isAnyOutput()) {
    port->libertyLibrary()->defaultMaxCapacitance(limit, exists);
  }
}

float maxPortInputCap(const sta::LibertyPort* port, const sta::MinMax* max)
{
  if (port == nullptr) {
    return 0.0f;
  }
  float cap = 0.0f;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    cap = std::max(cap, port->capacitance(rf, max));
  }
  return cap;
}

const sta::Pvt* findPvt(const sta::Scene* scene,
                        const sta::Instance* inst,
                        const sta::MinMax* min_max)
{
  if (scene == nullptr || min_max == nullptr) {
    return nullptr;
  }
  const sta::Pvt* pvt = scene->sdc()->pvt(inst, min_max);
  if (pvt == nullptr) {
    pvt = scene->sdc()->operatingConditions(min_max);
  }
  return pvt;
}

bool lookupArcDelayAndSlew(const sta::Pvt* pvt,
                           const sta::TimingArc* arc,
                           const float in_slew,
                           const float load_cap,
                           float& delay,
                           float& out_slew)
{
  if (const auto* table
      = dynamic_cast<const sta::GateTableModel*>(arc->model())) {
    out_slew = 0.0f;
    table->gateDelay(pvt, in_slew, load_cap, delay, out_slew);
    return std::isfinite(delay) && std::isfinite(out_slew);
  }
  const float res = arc->driveResistance();
  const float intr = sta::delayAsFloat(arc->intrinsicDelay());
  delay = intr + (res * load_cap);
  out_slew = in_slew;
  return std::isfinite(delay);
}

const sta::TimingArc* findCandidateArc(const sta::LibertyCell* cand_cell,
                                       const sta::TimingArc* cur_arc)
{
  const sta::LibertyPort* cand_from
      = cand_cell->findLibertyPort(cur_arc->from()->name());
  const sta::LibertyPort* cand_to
      = cand_cell->findLibertyPort(cur_arc->to()->name());
  if (cand_from == nullptr || cand_to == nullptr) {
    return nullptr;
  }
  const sta::TimingArcSetSeq& sets
      = cand_cell->timingArcSets(const_cast<sta::LibertyPort*>(cand_from),
                                 const_cast<sta::LibertyPort*>(cand_to));
  const sta::TimingArc* relaxed_match = nullptr;
  for (const sta::TimingArcSet* set : sets) {
    ArcMatchType match_type = ArcMatchType::kNone;
    const sta::TimingArc* matched = findMatchingTimingArc(
        cur_arc, set, ArcMatchMode::kRelaxedCandidate, &match_type);
    if (matched == nullptr) {
      continue;
    }
    if (match_type == ArcMatchType::kExact) {
      return matched;
    }
    if (relaxed_match == nullptr) {
      relaxed_match = matched;
    }
  }
  return relaxed_match;
}

bool wsKept(const float now_ws, const float ref_ws)
{
  return std::min(now_ws, 0.0f) >= std::min(ref_ws, 0.0f) - kSlackNoise;
}

bool tnsKept(const float now_tns, const float ref_tns)
{
  const float floor
      = (ref_tns * (1.0f + kTnsDegradeTolerance)) - (100.0f * kSlackNoise);
  return now_tns >= floor;
}

}  // namespace

size_t BalanceRowUsage::CellPairKeyHash::operator()(const CellPairKey& k) const
{
  size_t h = 0;
  boost::hash_combine(h, k.cur);
  boost::hash_combine(h, k.cand);
  return h;
}

Rect BalanceRowUsage::BinGrid::binRect(const int x,
                                       const int y,
                                       const Rect& core) const
{
  const int64_t lx = int64_t{origin_x} + (int64_t{x} * bin_w);
  const int64_t ly = int64_t{origin_y} + (int64_t{y} * bin_h);
  const int64_t ux = (x == nx - 1) ? core.xMax() : (lx + bin_w);
  const int64_t uy = (y == ny - 1) ? core.yMax() : (ly + bin_h);
  return Rect(static_cast<int>(std::max<int64_t>(lx, core.xMin())),
              static_cast<int>(std::max<int64_t>(ly, core.yMin())),
              static_cast<int>(std::min<int64_t>(ux, core.xMax())),
              static_cast<int>(std::min<int64_t>(uy, core.yMax())));
}

double BalanceRowUsage::BinGrid::utilization(const int bin,
                                             const int site) const
{
  const int idx = cellIndex(bin, site);
  const double sup = supply[idx];
  const double dem = demand[idx];
  if (sup <= 0.0) {
    return dem > 0.0 ? 10.0 : 0.0;
  }
  return dem / sup;
}

BalanceRowUsage::BalanceRowUsage(Resizer& resizer,
                                 const BalanceRowUsageOptions& options)
    : resizer_(resizer), options_(options)
{
}

int BalanceRowUsage::run()
{
  utl::Timer timer;
  resizer_.initBlock();
  block_ = resizer_.block_;
  if (block_ == nullptr) {
    return 0;
  }
  core_ = resizer_.core_;
  if (core_.dx() <= 0 || core_.dy() <= 0) {
    return 0;
  }

  if (!discoverBaseSites()) {
    return 0;
  }

  resizer_.makeEquivCells();
  buildVtLeakageRanking();
  buildSiteRowWeights();
  detectTimingMode();
  if (has_timing_) {
    buildClockInstSet();
  }

  if (options_.verbose) {
    const BinGrid initial_grid = buildGrid(0, 0, /*collect_movables=*/false);
    reportSiteSummary("before", initial_grid);
  }

  int bin_w = 0;
  int bin_h = 0;
  computeBinDimensions(bin_w, bin_h);

  const double target_util = std::clamp(options_.target_utilization, 0.05, 1.0);

  // EstimateParasitics deletes the ParasiticNetwork after reducing to PiElmore,
  // and OpenSTA deletes the PiElmore when load pin capacitance changes on
  // swapMaster(). Keeping IncrementalParasiticsGuard active ensures
  // updateParasitics() restores wire RC on touched nets before STA check.
  std::optional<est::IncrementalParasiticsGuard> parasitics_guard;
  if (has_timing_ && has_parasitics_) {
    parasitics_guard.emplace(resizer_.estimate_parasitics_);
  }

  int total_swaps = 0;
  const RelaxedParams tier1_params{
      .stage_setup_share = 0.20f,
      .fanin_setup_share = 0.30f,
      .hold_share = 0.35f,
      .trigger_util = target_util,
  };

  // Pass 1: primary grid with strict timing/DRV budgets.
  total_swaps += runPass(0, 0, tier1_params, /*rescue_overflow_only=*/false);

  // Pass 2: half-bin shifted grid to catch hotspots straddling Pass 1 edges.
  if (bin_w < core_.dx() || bin_h < core_.dy()) {
    const int shift_x = bin_w < core_.dx() ? bin_w / 2 : 0;
    const int shift_y = bin_h < core_.dy() ? bin_h / 2 : 0;
    total_swaps += runPass(
        shift_x, shift_y, tier1_params, /*rescue_overflow_only=*/false);
  }

  // Pass 3: overflow-only rescue for any bin still physically overfilled
  // (> 98% utilization), relaxing positive-slack budgets while still guarding
  // against WNS/hold/DRV regressions.
  if (has_timing_) {
    const RelaxedParams tier2_params{
        .stage_setup_share = 0.45f,
        .fanin_setup_share = 0.50f,
        .hold_share = 0.50f,
        .trigger_util = std::min(0.95, std::max(target_util, 0.90)),
    };
    total_swaps += runPass(0, 0, tier2_params, /*rescue_overflow_only=*/true);
  }

  if (total_swaps > 0 && !has_timing_ && resizer_.graph_delay_calc_ != nullptr
      && resizer_.search_ != nullptr) {
    resizer_.graph_delay_calc_->delaysInvalid();
    resizer_.search_->arrivalsInvalid();
  }

  if (options_.verbose) {
    const BinGrid final_grid = buildGrid(0, 0, /*collect_movables=*/false);
    reportSiteSummary("after", final_grid);
  }

  if (total_swaps > 0 || options_.verbose) {
    resizer_.logger_->info(utl::RSZ,
                           3283,
                           "Balanced row usage: swapped {} instances across {} "
                           "base sites in {:.2f}s.",
                           total_swaps,
                           base_sites_.size(),
                           timer.elapsed());
  }

  return total_swaps;
}

bool BalanceRowUsage::discoverBaseSites()
{
  base_sites_.clear();
  base_site_index_.clear();
  std::unordered_set<dbSite*> seen;
  min_site_width_ = std::numeric_limits<int>::max();

  for (dbRow* row : block_->getRows()) {
    dbSite* site = row->getSite();
    if (site == nullptr || site->getClass() == odb::dbSiteClass::PAD
        || site->hasRowPattern()) {
      continue;
    }
    if (seen.insert(site).second) {
      base_sites_.push_back(site);
      if (site->getWidth() > 0) {
        min_site_width_ = std::min(min_site_width_, site->getWidth());
      }
    }
  }

  if (base_sites_.size() < 2) {
    return false;
  }

  if (min_site_width_ == std::numeric_limits<int>::max()) {
    min_site_width_ = 1;
  }

  // Deterministic ordering by height, width, then name.
  std::ranges::sort(base_sites_, [](dbSite* a, dbSite* b) {
    return std::make_tuple(a->getHeight(), a->getWidth(), a->getName())
           < std::make_tuple(b->getHeight(), b->getWidth(), b->getName());
  });
  for (size_t i = 0; i < base_sites_.size(); ++i) {
    base_site_index_[base_sites_[i]] = static_cast<int>(i);
  }
  return true;
}

void BalanceRowUsage::buildVtLeakageRanking()
{
  vt_avg_leakage_.clear();
  std::unordered_map<int, std::pair<double, int>> accum;
  for (const sta::LibertyCellSeq& group : resizer_.equiv_cell_groups_) {
    for (sta::LibertyCell* cell : group) {
      if (resizer_.dontUse(cell) || !resizer_.isLinkCell(cell)) {
        continue;
      }
      dbMaster* master = resizer_.db_network_->staToDb(cell);
      if (master == nullptr) {
        continue;
      }
      const VTCategory vt = resizer_.cellVTType(master);
      if (!vt.isClassified()) {
        continue;
      }
      const std::optional<float> leak = resizer_.cellLeakage(cell);
      if (!leak.has_value() || *leak <= 0.0f) {
        continue;
      }
      auto& [sum, count] = accum[vt.vt_index];
      sum += static_cast<double>(*leak);
      count += 1;
    }
  }
  for (const auto& [vt_idx, stats] : accum) {
    if (stats.second > 0) {
      vt_avg_leakage_[vt_idx] = stats.first / stats.second;
    }
  }
}

void BalanceRowUsage::buildSiteRowWeights()
{
  site_row_weights_.clear();
  for (size_t i = 0; i < base_sites_.size(); ++i) {
    dbSite* site = base_sites_[i];
    if (site->getHeight() > 0) {
      site_row_weights_[site] = {
          {
              .base_site_idx = static_cast<int>(i),
              .weight = 1.0 / static_cast<double>(site->getHeight()),
          },
      };
    }
  }

  for (odb::dbLib* lib : block_->getDb()->getLibs()) {
    for (dbSite* site : lib->getSites()) {
      if (!site->hasRowPattern() || site->getHeight() <= 0) {
        continue;
      }
      std::vector<int> counts(base_sites_.size(), 0);
      for (const dbSite::OrientedSite& entry : site->getRowPattern()) {
        const auto it = base_site_index_.find(entry.site);
        if (it != base_site_index_.end()) {
          counts[it->second] += 1;
        }
      }
      std::vector<SiteRowWeight> weights;
      const double inv_h = 1.0 / static_cast<double>(site->getHeight());
      for (size_t i = 0; i < counts.size(); ++i) {
        if (counts[i] > 0) {
          weights.push_back({
              .base_site_idx = static_cast<int>(i),
              .weight = static_cast<double>(counts[i]) * inv_h,
          });
        }
      }
      if (!weights.empty()) {
        site_row_weights_[site] = std::move(weights);
      }
    }
  }
}

void BalanceRowUsage::detectTimingMode()
{
  has_timing_ = false;
  has_parasitics_ = false;
  ref_clock_period_ = 1.0e-9f;
  scenes_.clear();

  sta::dbSta* sta = resizer_.sta_;
  if (sta == nullptr || !resizer_.network_->isLinked()) {
    return;
  }

  bool any_clock_or_constraint = false;
  float min_period = std::numeric_limits<float>::infinity();
  for (sta::Mode* mode : sta->modes()) {
    const sta::Sdc* sdc = mode->sdc();
    if (sdc == nullptr) {
      continue;
    }
    if (!sdc->clocks().empty() || !sdc->exceptions().empty()) {
      any_clock_or_constraint = true;
    }
    for (const sta::Clock* clk : sdc->clocks()) {
      if (clk->period() > 0.0f) {
        min_period = std::min(min_period, clk->period());
      }
    }
  }

  if (std::isfinite(min_period) && min_period > 0.0f) {
    ref_clock_period_ = min_period;
  }

  if (!any_clock_or_constraint) {
    return;
  }

  for (sta::Mode* mode : sta->modes()) {
    sta->ensureClkNetwork(mode);
  }
  sta->updateTiming(false);
  if (sta->graph() == nullptr || sta->endpoints().empty()) {
    return;
  }

  entry_contract_ = measureTimingContract();
  if (!isFiniteTiming(entry_contract_.setup_wns)
      && !isFiniteTiming(entry_contract_.hold_wns)) {
    return;
  }

  has_timing_ = true;
  has_parasitics_ = resizer_.estimate_parasitics_ != nullptr
                    && resizer_.estimate_parasitics_->getParasiticsSrc()
                           != est::ParasiticsSrc::kNone;
  for (const sta::Scene* scene : sta->scenes()) {
    scenes_.push_back(scene);
  }
  sta->checkSlewsPreamble();
  sta->checkCapacitancesPreamble(sta->scenes());
}

void BalanceRowUsage::buildClockInstSet()
{
  clock_insts_.clear();
  sta::dbSta* sta = resizer_.sta_;
  sta::Network* network = resizer_.network_;
  for (dbInst* inst : block_->getInsts()) {
    sta::Instance* sta_inst = resizer_.db_network_->dbToSta(inst);
    if (sta_inst == nullptr) {
      continue;
    }
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        network->pinIterator(sta_inst));
    while (pin_iter->hasNext()) {
      if (isClockPinAnyMode(sta, pin_iter->next())) {
        clock_insts_.insert(inst);
        break;
      }
    }
  }
}

BalanceRowUsage::TimingContract BalanceRowUsage::measureTimingContract() const
{
  sta::dbSta* sta = resizer_.sta_;
  const sta::MinMax* max = sta::MinMax::max();
  const sta::MinMax* min = sta::MinMax::min();
  return {
      .setup_wns = sta::delayAsFloat(sta->worstSlack(max)),
      .setup_tns = sta::delayAsFloat(sta->totalNegativeSlack(max)),
      .hold_wns = sta::delayAsFloat(sta->worstSlack(min)),
      .hold_tns = sta::delayAsFloat(sta->totalNegativeSlack(min)),
  };
}

void BalanceRowUsage::computeBinDimensions(int& bin_w, int& bin_h) const
{
  int64_t cycle_height = 0;
  for (dbSite* site : base_sites_) {
    cycle_height += site->getHeight();
  }
  cycle_height = std::max<int64_t>(cycle_height, 1);

  int64_t target_size = options_.bin_size_dbu > 0
                            ? int64_t{options_.bin_size_dbu}
                            : kTargetRowCyclesPerBin * cycle_height;
  target_size = std::max<int64_t>(target_size, cycle_height);

  const int nx = std::max(
      1,
      static_cast<int>(std::llround(static_cast<double>(core_.dx())
                                    / static_cast<double>(target_size))));
  const int ny = std::max(
      1,
      static_cast<int>(std::llround(static_cast<double>(core_.dy())
                                    / static_cast<double>(target_size))));
  bin_w = std::max(1, (core_.dx() + nx - 1) / nx);
  bin_h = std::max(1, (core_.dy() + ny - 1) / ny);
}

BalanceRowUsage::BinGrid BalanceRowUsage::buildGrid(
    const int shift_x,
    const int shift_y,
    const bool collect_movables) const
{
  int bin_w = 0;
  int bin_h = 0;
  computeBinDimensions(bin_w, bin_h);

  BinGrid grid;
  grid.bin_w = bin_w;
  grid.bin_h = bin_h;
  grid.origin_x = core_.xMin() - shift_x;
  grid.origin_y = core_.yMin() - shift_y;
  grid.nx = std::max(
      1,
      static_cast<int>((int64_t{core_.xMax()} - grid.origin_x + bin_w - 1)
                       / bin_w));
  grid.ny = std::max(
      1,
      static_cast<int>((int64_t{core_.yMax()} - grid.origin_y + bin_h - 1)
                       / bin_h));
  grid.num_sites = static_cast<int>(base_sites_.size());

  const size_t total_cells
      = static_cast<size_t>(grid.numBins()) * base_sites_.size();
  grid.supply.assign(total_cells, 0.0);
  grid.demand.assign(total_cells, 0.0);
  if (collect_movables) {
    grid.movable_insts.resize(total_cells);
  }

  buildSupply(grid);
  populateDemand(grid, collect_movables);
  return grid;
}

void BalanceRowUsage::buildSupply(BinGrid& grid) const
{
  using boost::polygon::operators::operator-=;
  namespace geom = odb::geom;

  std::vector<Rect> obstacle_rects;
  for (dbBlockage* blockage : block_->getBlockages()) {
    if (blockage->isSoft()) {
      continue;
    }
    const Rect box = blockage->getBBox()->getBox();
    if (box.overlaps(core_)) {
      obstacle_rects.push_back(box.intersect(core_));
    }
  }
  for (dbInst* inst : block_->getInsts()) {
    if (!inst->getPlacementStatus().isPlaced()) {
      continue;
    }
    dbMaster* master = inst->getMaster();
    const bool is_macro = master->isBlock();
    const bool hard_halo = hasHardHalo(inst);
    if (!is_macro && !hard_halo) {
      continue;
    }
    const Rect box = inst->getBBox()->getBox();
    if (is_macro && box.overlaps(core_)) {
      obstacle_rects.push_back(box.intersect(core_));
    }
    if (hard_halo) {
      const Rect halo = haloRect(inst, box);
      if (halo.overlaps(core_)) {
        obstacle_rects.push_back(halo.intersect(core_));
      }
    }
  }

  const geom::BoostPolygon90Set obstacles
      = obstacle_rects.empty() ? geom::BoostPolygon90Set()
                               : geom::toPolygonSet90(obstacle_rects);

  std::vector<std::vector<Rect>> rows_by_site(base_sites_.size());
  for (dbRow* row : block_->getRows()) {
    const auto it = base_site_index_.find(row->getSite());
    if (it == base_site_index_.end()) {
      continue;
    }
    const Rect rbox = row->getBBox();
    if (rbox.overlaps(core_)) {
      rows_by_site[it->second].push_back(rbox.intersect(core_));
    }
  }

  for (size_t s = 0; s < base_sites_.size(); ++s) {
    if (rows_by_site[s].empty() || base_sites_[s]->getHeight() <= 0) {
      continue;
    }
    geom::BoostPolygon90Set usable = geom::toPolygonSet90(rows_by_site[s]);
    if (!obstacle_rects.empty()) {
      usable -= obstacles;
    }
    const double inv_h = 1.0 / static_cast<double>(base_sites_[s]->getHeight());
    for (const Rect& rect : geom::extractRectangles(usable)) {
      if (rect.area() == 0 || !rect.overlaps(core_)) {
        continue;
      }
      const Rect inside = rect.intersect(core_);
      const int x_lo = std::clamp(
          (inside.xMin() - grid.origin_x) / grid.bin_w, 0, grid.nx - 1);
      const int x_hi = std::clamp(
          (inside.xMax() - 1 - grid.origin_x) / grid.bin_w, 0, grid.nx - 1);
      const int y_lo = std::clamp(
          (inside.yMin() - grid.origin_y) / grid.bin_h, 0, grid.ny - 1);
      const int y_hi = std::clamp(
          (inside.yMax() - 1 - grid.origin_y) / grid.bin_h, 0, grid.ny - 1);
      for (int y = y_lo; y <= y_hi; ++y) {
        for (int x = x_lo; x <= x_hi; ++x) {
          const Rect ov = inside.intersect(grid.binRect(x, y, core_));
          if (ov.dx() > 0 && ov.dy() > 0) {
            const int bin = grid.binIndex(x, y);
            grid.supply[grid.cellIndex(bin, static_cast<int>(s))]
                += static_cast<double>(ov.area()) * inv_h;
          }
        }
      }
    }
  }
}

void BalanceRowUsage::addMasterDemand(BinGrid& grid,
                                      const Rect& bbox,
                                      dbMaster* master,
                                      const double sign) const
{
  dbSite* site = master->getSite();
  if (site == nullptr) {
    return;
  }
  const auto weight_it = site_row_weights_.find(site);
  if (weight_it == site_row_weights_.end()) {
    return;
  }
  const auto& weights = weight_it->second;

  if (!bbox.overlaps(core_)) {
    const int cx = (bbox.xMin() + bbox.xMax()) / 2;
    const int cy = (bbox.yMin() + bbox.yMax()) / 2;
    const int bx
        = std::clamp((cx - grid.origin_x) / grid.bin_w, 0, grid.nx - 1);
    const int by
        = std::clamp((cy - grid.origin_y) / grid.bin_h, 0, grid.ny - 1);
    const int bin = grid.binIndex(bx, by);
    const double area = static_cast<double>(master->getArea());
    for (const SiteRowWeight& w : weights) {
      grid.demand[grid.cellIndex(bin, w.base_site_idx)]
          += sign * area * w.weight;
    }
    return;
  }

  const Rect inside = bbox.intersect(core_);
  const double inside_area = static_cast<double>(inside.area());
  const double full_area = static_cast<double>(master->getArea());
  // Preserve full cell area when a pre-legalization cell overhangs the core.
  const double edge_scale = (inside_area > 0.0 && full_area > inside_area)
                                ? (full_area / inside_area)
                                : 1.0;
  const int x_lo = std::clamp(
      (inside.xMin() - grid.origin_x) / grid.bin_w, 0, grid.nx - 1);
  const int x_hi = std::clamp(
      (inside.xMax() - 1 - grid.origin_x) / grid.bin_w, 0, grid.nx - 1);
  const int y_lo = std::clamp(
      (inside.yMin() - grid.origin_y) / grid.bin_h, 0, grid.ny - 1);
  const int y_hi = std::clamp(
      (inside.yMax() - 1 - grid.origin_y) / grid.bin_h, 0, grid.ny - 1);

  for (int y = y_lo; y <= y_hi; ++y) {
    for (int x = x_lo; x <= x_hi; ++x) {
      const Rect ov = inside.intersect(grid.binRect(x, y, core_));
      if (ov.dx() <= 0 || ov.dy() <= 0) {
        continue;
      }
      const int bin = grid.binIndex(x, y);
      const double ov_area = static_cast<double>(ov.area()) * edge_scale;
      for (const SiteRowWeight& w : weights) {
        grid.demand[grid.cellIndex(bin, w.base_site_idx)]
            += sign * ov_area * w.weight;
      }
    }
  }
}

void BalanceRowUsage::populateDemand(BinGrid& grid,
                                     const bool collect_movables) const
{
  for (dbInst* inst : block_->getInsts()) {
    if (!inst->getPlacementStatus().isPlaced()) {
      continue;
    }
    dbMaster* master = inst->getMaster();
    if (!countsStandardCellMaster(master)) {
      continue;
    }
    const Rect bbox = inst->getBBox()->getBox();
    addMasterDemand(grid, bbox, master, 1.0);

    int base_site_idx = -1;
    if (collect_movables && isMovableCandidate(inst, base_site_idx)) {
      const int cx = (bbox.xMin() + bbox.xMax()) / 2;
      const int cy = (bbox.yMin() + bbox.yMax()) / 2;
      const int bx
          = std::clamp((cx - grid.origin_x) / grid.bin_w, 0, grid.nx - 1);
      const int by
          = std::clamp((cy - grid.origin_y) / grid.bin_h, 0, grid.ny - 1);
      const int bin = grid.binIndex(bx, by);
      grid.movable_insts[grid.cellIndex(bin, base_site_idx)].push_back(inst);
    }
  }
}

bool BalanceRowUsage::isMovableCandidate(dbInst* inst, int& base_site_idx) const
{
  if (inst == nullptr || inst->getPlacementStatus().isFixed()
      || inst->isDoNotTouch() || excluded_insts_.contains(inst)
      || swapped_insts_.contains(inst) || clock_insts_.contains(inst)) {
    return false;
  }
  dbMaster* master = inst->getMaster();
  if (master == nullptr || master->getType() != odb::dbMasterType::CORE) {
    return false;
  }
  dbSite* site = master->getSite();
  if (site == nullptr || site->hasRowPattern()
      || master->getHeight() > site->getHeight()) {
    return false;
  }
  const auto site_it = base_site_index_.find(site);
  if (site_it == base_site_index_.end()) {
    return false;
  }

  sta::Instance* sta_inst = resizer_.db_network_->dbToSta(inst);
  if (sta_inst == nullptr || resizer_.dontTouch(sta_inst)) {
    return false;
  }
  sta::LibertyCell* cell = resizer_.network_->libertyCell(sta_inst);
  if (cell == nullptr || cell->isSequential() || resizer_.dontUse(cell)) {
    return false;
  }

  base_site_idx = site_it->second;
  return true;
}

const BalanceRowUsage::CellPortLayout& BalanceRowUsage::getCellPortLayout(
    sta::LibertyCell* cell)
{
  auto [it, inserted] = port_layouts_.try_emplace(cell);
  if (!inserted) {
    return it->second;
  }

  CellPortLayout& layout = it->second;
  const sta::MinMax* max = sta::MinMax::max();
  sta::LibertyCellPortIterator port_iter(cell);
  while (port_iter.hasNext()) {
    const sta::LibertyPort* port = port_iter.next();
    if (port->direction()->isAnyInput()) {
      const int idx = static_cast<int>(layout.input_names.size());
      layout.input_names.push_back(port->name());
      layout.input_max_caps.push_back(maxPortInputCap(port, max));
      layout.input_index[port->name()] = idx;
    } else if (port->direction()->isAnyOutput()) {
      const int idx = static_cast<int>(layout.output_names.size());
      layout.output_names.push_back(port->name());
      layout.output_index[port->name()] = idx;
    }
  }
  return layout;
}

const std::vector<sta::LibertyCell*>& BalanceRowUsage::targetSiteCandidates(
    sta::LibertyCell* cur_cell,
    const int target_site_idx)
{
  auto& per_site = cand_cache_[cur_cell];
  if (per_site.empty()) {
    per_site.resize(base_sites_.size());
    dbMaster* cur_master = resizer_.db_network_->staToDb(cur_cell);
    sta::LibertyCellSeq* equivs = resizer_.equivCells(cur_cell);
    if (cur_master != nullptr && equivs != nullptr) {
      const VTCategory cur_vt = resizer_.cellVTType(cur_master);
      const int64_t cur_area = cur_master->getArea();
      const std::optional<float> cur_leak
          = resizer_.sizing_leakage_limit_.has_value()
                ? resizer_.cellLeakage(cur_cell)
                : std::nullopt;
      const bool allow_higher_vt = has_timing_ && options_.allow_higher_vt
                                   && !resizer_.sizing_keep_vt_
                                   && cur_vt.isClassified()
                                   && vt_avg_leakage_.contains(cur_vt.vt_index);
      const double cur_vt_leak
          = allow_higher_vt ? vt_avg_leakage_[cur_vt.vt_index] : 0.0;

      for (sta::LibertyCell* cand : *equivs) {
        if (cand == cur_cell || resizer_.dontUse(cand)
            || !resizer_.isLinkCell(cand)) {
          continue;
        }
        dbMaster* cand_master = resizer_.db_network_->staToDb(cand);
        if (cand_master == nullptr || !haveSamePins(cur_master, cand_master)) {
          continue;
        }
        const auto site_it = base_site_index_.find(cand_master->getSite());
        if (site_it == base_site_index_.end()) {
          continue;
        }
        if (cand_master->getHeight() > cand_master->getSite()->getHeight()) {
          continue;
        }
        if (cur_cell->isBuffer() && cand->isBuffer()
            && resizer_.getBufferUse(cur_cell) != resizer_.getBufferUse(cand)) {
          continue;
        }
        if (resizer_.match_cell_footprint_
            && cur_cell->footprint() != cand->footprint()) {
          continue;
        }
        if (!cur_cell->userFunctionClass().empty()
            && cur_cell->userFunctionClass() != cand->userFunctionClass()) {
          continue;
        }
        if (resizer_.sizing_area_limit_.has_value() && cur_area > 0
            && (static_cast<double>(cand_master->getArea())
                    / static_cast<double>(cur_area)
                > *resizer_.sizing_area_limit_)) {
          continue;
        }
        if (resizer_.sizing_leakage_limit_.has_value() && cur_leak.has_value()
            && *cur_leak > 0.0f) {
          const double leak_limit = *resizer_.sizing_leakage_limit_;
          const std::optional<float> cand_leak = resizer_.cellLeakage(cand);
          if (cand_leak.has_value() && (*cand_leak / *cur_leak > leak_limit)) {
            continue;
          }
        }

        // Always allow same VT; when timing is active and VT isn't locked,
        // also allow strictly less-leaky (higher-VT) equivalents.
        const VTCategory cand_vt = resizer_.cellVTType(cand_master);
        if (cand_vt.vt_index != cur_vt.vt_index) {
          if (!allow_higher_vt || !cand_vt.isClassified()) {
            continue;
          }
          const auto leak_it = vt_avg_leakage_.find(cand_vt.vt_index);
          if (leak_it == vt_avg_leakage_.end()
              || leak_it->second >= cur_vt_leak) {
            continue;
          }
        }

        per_site[site_it->second].push_back(cand);
      }
    }
  }
  return per_site[target_site_idx];
}

const BalanceRowUsage::CellPairInfo& BalanceRowUsage::getCellPairInfo(
    sta::LibertyCell* cur_cell,
    sta::LibertyCell* cand_cell)
{
  const CellPairKey key{.cur = cur_cell, .cand = cand_cell};
  auto [it, inserted] = cell_pair_cache_.try_emplace(key);
  if (!inserted) {
    return it->second;
  }

  CellPairInfo& pair = it->second;
  dbMaster* cur_master = resizer_.db_network_->staToDb(cur_cell);
  dbMaster* cand_master = resizer_.db_network_->staToDb(cand_cell);
  if (cur_master == nullptr || cand_master == nullptr
      || cur_master->getArea() <= 0) {
    return pair;
  }
  pair.cand_master = cand_master;

  const CellPortLayout& layout = getCellPortLayout(cur_cell);
  const sta::MinMax* max = sta::MinMax::max();
  const sta::MinMax* min = sta::MinMax::min();

  // Precompute input cap deltas and static cap ratio penalty.
  pair.input_cap_deltas.resize(layout.input_names.size(), 0.0f);
  double cap_ratio_penalty = 0.0;
  for (size_t i = 0; i < layout.input_names.size(); ++i) {
    const sta::LibertyPort* cand_port
        = cand_cell->findLibertyPort(layout.input_names[i]);
    if (cand_port == nullptr) {
      return pair;
    }
    const float cur_cap = layout.input_max_caps[i];
    const float cand_cap = maxPortInputCap(cand_port, max);
    pair.input_cap_deltas[i] = cand_cap - cur_cap;
    if (cand_cap > cur_cap && cur_cap > 0.0f) {
      cap_ratio_penalty
          += 0.02 * static_cast<double>((cand_cap - cur_cap) / cur_cap);
    }
  }

  const double cur_area = static_cast<double>(cur_master->getArea());
  const double cand_area = static_cast<double>(cand_master->getArea());
  const double area_ratio = (cand_area - cur_area) / cur_area;
  const double width_sites = std::max(
      1.0, static_cast<double>(cur_master->getWidth()) / min_site_width_);
  const double width_bonus = -0.02 * std::log2(width_sites);

  double leakage_cost = 0.0;
  const std::optional<float> cur_leak = resizer_.cellLeakage(cur_cell);
  const std::optional<float> cand_leak = resizer_.cellLeakage(cand_cell);
  if (cur_leak.has_value() && cand_leak.has_value() && *cur_leak > 0.0f) {
    const double leak_ratio = std::clamp(
        static_cast<double>((*cand_leak - *cur_leak) / *cur_leak), -1.0, 4.0);
    leakage_cost = 0.08 * leak_ratio;
  }

  pair.static_score
      = area_ratio + width_bonus + cap_ratio_penalty + leakage_cost;

  const float cur_res = resizer_.cellDriveResistance(cur_cell);
  const float cand_res = resizer_.cellDriveResistance(cand_cell);
  if (cur_res > 0.0f && cand_res > cur_res) {
    pair.untimed_drive_penalty
        = 0.25 * static_cast<double>((cand_res / cur_res) - 1.0f);
  }

  if (has_timing_) {
    sta::dbSta* sta = resizer_.sta_;
    for (size_t s_idx = 0; s_idx < scenes_.size(); ++s_idx) {
      const sta::Scene* scene = scenes_[s_idx];
      const sta::LibertyCell* cur_max_cell = cur_cell->sceneCell(scene, max);
      const sta::LibertyCell* cand_max_cell = cand_cell->sceneCell(scene, max);
      if (cur_max_cell == nullptr || cand_max_cell == nullptr) {
        return pair;
      }
      const sta::LibertyCell* cur_min_cell = cur_cell->sceneCell(scene, min);
      const sta::LibertyCell* cand_min_cell = cand_cell->sceneCell(scene, min);

      // Output cap & slew limits per output port.
      for (size_t o_idx = 0; o_idx < layout.output_names.size(); ++o_idx) {
        const sta::LibertyPort* cur_out
            = cur_max_cell->findLibertyPort(layout.output_names[o_idx]);
        const sta::LibertyPort* cand_out
            = cand_max_cell->findLibertyPort(layout.output_names[o_idx]);
        if (cur_out == nullptr || cand_out == nullptr) {
          return pair;
        }
        float cur_cap_lim = 0.0f;
        float cand_cap_lim = 0.0f;
        bool cur_cap_exists = false;
        bool cand_cap_exists = false;
        findOutputCapLimit(cur_out, max, cur_cap_lim, cur_cap_exists);
        findOutputCapLimit(cand_out, max, cand_cap_lim, cand_cap_exists);

        float cand_slew_lim = 0.0f;
        bool cand_slew_exists = false;
        sta->findSlewLimit(
            cand_out, scene, max, cand_slew_lim, cand_slew_exists);

        pair.out_limits.push_back({
            .scene_idx = static_cast<int>(s_idx),
            .out_idx = static_cast<int>(o_idx),
            .tighter_cap_limit
            = cand_cap_exists
              && (!cur_cap_exists || cand_cap_lim < cur_cap_lim),
            .cand_cap_limit = cand_cap_lim,
            .has_slew_limit = cand_slew_exists,
            .cand_slew_limit = cand_slew_lim,
        });
      }

      // Match all combinational timing arcs once for this (cur, cand) pair.
      for (const sta::TimingArcSet* arc_set : cur_max_cell->timingArcSets()) {
        if (arc_set->from() == nullptr || arc_set->to() == nullptr
            || arc_set->role()->isTimingCheck()) {
          continue;
        }
        const auto in_it = layout.input_index.find(arc_set->from()->name());
        const auto out_it = layout.output_index.find(arc_set->to()->name());
        if (in_it == layout.input_index.end()
            || out_it == layout.output_index.end()) {
          continue;
        }
        for (const sta::TimingArc* cur_arc : arc_set->arcs()) {
          const sta::RiseFall* in_rf = cur_arc->fromEdge()->asRiseFall();
          if (in_rf == nullptr) {
            continue;
          }
          const sta::TimingArc* cand_arc
              = findCandidateArc(cand_max_cell, cur_arc);
          if (cand_arc == nullptr) {
            return pair;
          }
          const sta::TimingArc* cur_min_arc = nullptr;
          const sta::TimingArc* cand_min_arc = nullptr;
          if (cur_min_cell != nullptr && cand_min_cell != nullptr) {
            cur_min_arc = (cur_min_cell == cur_max_cell)
                              ? cur_arc
                              : findCandidateArc(cur_min_cell, cur_arc);
            cand_min_arc = (cand_min_cell == cand_max_cell)
                               ? cand_arc
                               : findCandidateArc(cand_min_cell, cur_arc);
          }
          pair.arcs.push_back({
              .scene_idx = static_cast<int>(s_idx),
              .in_idx = in_it->second,
              .out_idx = out_it->second,
              .in_rf_idx = static_cast<int>(in_rf->index()),
              .cur_max_arc = cur_arc,
              .cand_max_arc = cand_arc,
              .cur_min_arc = cur_min_arc,
              .cand_min_arc = cand_min_arc,
          });
        }
      }
    }
  }

  pair.valid = true;
  return pair;
}

void BalanceRowUsage::computeNetSlewLimits(sta::Net* sta_net,
                                           const sta::Pin* driver_pin,
                                           float& slew_margin,
                                           float& slew_headroom,
                                           int& fanout) const
{
  slew_margin = sta::INF;
  slew_headroom = sta::INF;
  fanout = 0;

  sta::dbSta* sta = resizer_.sta_;
  sta::Graph* graph = sta->graph();
  const sta::MinMax* max = sta::MinMax::max();
  const bool check_clks = resizer_.haveClkSlewLimits();

  // The limits differ by pin and scene, so the pin with the largest slew need
  // not have the smallest margin.
  auto check_pin = [&](const sta::Pin* pin) {
    for (sta::Scene* pin_scene : sta->scenes()) {
      sta::Slew slew = 0.0;
      float limit = 0.0f;
      float slack = 0.0f;
      const sta::RiseFall* rf = nullptr;
      const sta::Scene* scene = nullptr;
      sta->checkSlew(
          pin, {pin_scene}, max, check_clks, slew, limit, slack, rf, scene);
      const float slew_val = sta::delayAsFloat(slew);
      if (scene != nullptr && limit > 0.0f && isFiniteTiming(slew_val)) {
        slew_margin = std::min(slew_margin, limit - slew_val);
        if (slew_val > 0.0f) {
          slew_headroom = std::min(slew_headroom, limit / slew_val);
        }
      }
    }
  };

  if (driver_pin != nullptr) {
    check_pin(driver_pin);
  }

  std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
      resizer_.network_->connectedPinIterator(sta_net));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    if (!resizer_.network_->isLoad(pin)) {
      continue;
    }
    ++fanout;
    if (graph->pinLoadVertex(pin) != nullptr) {
      check_pin(pin);
    }
  }
}

BalanceRowUsage::NetState& BalanceRowUsage::getNetState(dbNet* db_net)
{
  auto [it, inserted] = net_states_.try_emplace(db_net);
  if (!inserted) {
    return it->second;
  }

  NetState& state = it->second;
  sta::Net* sta_net = resizer_.db_network_->dbToSta(db_net);
  if (sta_net == nullptr) {
    return state;
  }

  sta::PinSet* drivers = resizer_.network_->drivers(sta_net);
  if (drivers == nullptr || drivers->size() != 1) {
    return state;
  }
  const sta::Pin* driver_pin = *drivers->begin();
  if (isClockPinAnyMode(resizer_.sta_, driver_pin)) {
    return state;
  }

  sta::dbSta* sta = resizer_.sta_;
  sta::Graph* graph = sta->graph();
  const sta::MinMax* max = sta::MinMax::max();
  const sta::MinMax* min = sta::MinMax::min();
  const sta::Scene* cmd_scene = sta->cmdScene();

  state.driver_pin = driver_pin;
  state.orig_load_cap
      = sta->graphDelayCalc()->loadCap(driver_pin, cmd_scene, max);
  state.cur_load_cap = state.orig_load_cap;

  float cap = 0.0f;
  float max_cap = 0.0f;
  float cap_slack = sta::INF;
  const sta::Scene* cap_scene = nullptr;
  const sta::RiseFall* cap_rf = nullptr;
  sta->checkCapacitance(driver_pin,
                        sta->scenes(),
                        max,
                        cap,
                        max_cap,
                        cap_slack,
                        cap_rf,
                        cap_scene);
  if (cap_scene != nullptr && max_cap > 0.0f) {
    state.orig_cap_slack = cap_slack;
    state.max_cap_increase = cap_slack < 0.0f ? 0.0f : (max_cap - cap);
  } else {
    state.orig_cap_slack = sta::INF;
    state.max_cap_increase = std::numeric_limits<float>::infinity();
  }

  state.driver_res = resizer_.driveResistance(driver_pin);

  sta::Vertex* drvr_vertex = graph->pinDrvrVertex(driver_pin);
  if (drvr_vertex != nullptr) {
    state.orig_setup_slack = sta::delayAsFloat(sta->slack(drvr_vertex, max));
    state.orig_hold_slack = sta::delayAsFloat(sta->slack(drvr_vertex, min));
  } else {
    state.orig_setup_slack = sta::INF;
    state.orig_hold_slack = sta::INF;
  }

  computeNetSlewLimits(sta_net,
                       driver_pin,
                       state.slew_margin,
                       state.slew_headroom,
                       state.fanout);

  state.valid = true;
  return state;
}

BalanceRowUsage::InstTimingSnapshot BalanceRowUsage::collectInstSnapshot(
    dbInst* inst,
    sta::LibertyCell* cur_cell)
{
  InstTimingSnapshot snap;
  const CellPortLayout& layout = getCellPortLayout(cur_cell);
  snap.layout = &layout;
  snap.worst_setup_slack = sta::INF;
  snap.worst_hold_slack = sta::INF;

  if (!has_timing_) {
    return snap;
  }

  const size_t num_ins = layout.input_names.size();
  const size_t num_outs = layout.output_names.size();
  const size_t num_scenes = scenes_.size();
  snap.input_nets.assign(num_ins, nullptr);
  snap.output_nets.assign(num_outs, nullptr);
  snap.out_slew_margin.assign(num_outs, sta::INF);
  snap.load_max.assign(num_scenes * num_outs, 0.0f);
  snap.load_min.assign(num_scenes * num_outs, 0.0f);
  snap.in_slew_max.assign(num_scenes * num_ins * 2, 0.0f);
  snap.in_slew_min.assign(num_scenes * num_ins * 2, 0.0f);
  snap.pvt_max.resize(num_scenes, nullptr);
  snap.pvt_min.resize(num_scenes, nullptr);

  sta::Instance* sta_inst = resizer_.db_network_->dbToSta(inst);
  sta::dbSta* sta = resizer_.sta_;
  sta::Graph* graph = sta->graph();
  const sta::MinMax* max = sta::MinMax::max();
  const sta::MinMax* min = sta::MinMax::min();

  for (size_t s_idx = 0; s_idx < num_scenes; ++s_idx) {
    snap.pvt_max[s_idx] = findPvt(scenes_[s_idx], sta_inst, max);
    snap.pvt_min[s_idx] = findPvt(scenes_[s_idx], sta_inst, min);
  }

  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      resizer_.network_->pinIterator(sta_inst));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    const sta::LibertyPort* port = resizer_.network_->libertyPort(pin);
    if (port == nullptr) {
      continue;
    }
    sta::Net* sta_net = resizer_.network_->net(pin);
    if (sta_net == nullptr) {
      continue;
    }
    dbNet* flat_net = resizer_.db_network_->findFlatDbNet(sta_net);
    if (flat_net == nullptr) {
      continue;
    }

    if (resizer_.network_->isDriver(pin)) {
      const auto out_it = layout.output_index.find(port->name());
      if (out_it == layout.output_index.end()) {
        continue;
      }
      const int o_idx = out_it->second;
      snap.output_nets[o_idx] = flat_net;
      const NetState& ns = getNetState(flat_net);
      if (ns.valid) {
        snap.out_slew_margin[o_idx] = ns.slew_margin;
        if (isFiniteTiming(ns.orig_setup_slack)) {
          snap.worst_setup_slack
              = std::min(snap.worst_setup_slack, ns.orig_setup_slack);
        }
        if (isFiniteTiming(ns.orig_hold_slack)) {
          snap.worst_hold_slack
              = std::min(snap.worst_hold_slack, ns.orig_hold_slack);
        }
      }
      for (size_t s_idx = 0; s_idx < num_scenes; ++s_idx) {
        const size_t idx = (s_idx * num_outs) + o_idx;
        snap.load_max[idx]
            = (ns.valid && scenes_[s_idx] == sta->cmdScene())
                  ? ns.orig_load_cap
                  : sta->graphDelayCalc()->loadCap(pin, scenes_[s_idx], max);
        snap.load_min[idx]
            = sta->graphDelayCalc()->loadCap(pin, scenes_[s_idx], min);
      }
    } else if (resizer_.network_->isLoad(pin)) {
      const auto in_it = layout.input_index.find(port->name());
      if (in_it == layout.input_index.end()) {
        continue;
      }
      const int i_idx = in_it->second;
      snap.input_nets[i_idx] = flat_net;
      if (sta::Vertex* v = graph->pinLoadVertex(pin)) {
        for (size_t s_idx = 0; s_idx < num_scenes; ++s_idx) {
          const sta::DcalcAPIndex ap_max
              = scenes_[s_idx]->dcalcAnalysisPtIndex(max);
          const sta::DcalcAPIndex ap_min
              = scenes_[s_idx]->dcalcAnalysisPtIndex(min);
          for (const sta::RiseFall* rf : sta::RiseFall::range()) {
            const size_t idx = (((s_idx * num_ins) + i_idx) * 2) + rf->index();
            float s_max = sta::delayAsFloat(graph->slew(v, rf, ap_max));
            if (!isFiniteTiming(s_max) || s_max < 0.0f) {
              s_max = 0.0f;
            }
            float s_min = sta::delayAsFloat(graph->slew(v, rf, ap_min));
            if (!isFiniteTiming(s_min) || s_min < 0.0f) {
              s_min = 0.0f;
            }
            snap.in_slew_max[idx] = s_max;
            snap.in_slew_min[idx] = s_min;
          }
        }
      }
    }
  }

  return snap;
}

bool BalanceRowUsage::evaluateArcDeltas(const InstTimingSnapshot& snap,
                                        const CellPairInfo& pair,
                                        float& max_delay_delta,
                                        float& max_slew_delta,
                                        float& max_hold_speedup,
                                        bool& breaks_output_drv) const
{
  max_delay_delta = -sta::INF;
  max_slew_delta = -sta::INF;
  max_hold_speedup = -sta::INF;
  breaks_output_drv = false;

  const size_t num_ins = snap.layout->input_names.size();
  const size_t num_outs = snap.layout->output_names.size();

  // Fast output max-cap DRV check across all scenes and connected outputs.
  for (const OutDrvLimit& lim : pair.out_limits) {
    if (!lim.tighter_cap_limit || snap.output_nets[lim.out_idx] == nullptr) {
      continue;
    }
    const float load_max
        = snap.load_max[(static_cast<size_t>(lim.scene_idx) * num_outs)
                        + lim.out_idx];
    if (load_max > lim.cand_cap_limit) {
      breaks_output_drv = true;
      return true;
    }
  }

  bool evaluated_any_arc = false;
  for (const MatchedArcEntry& arc : pair.arcs) {
    if (snap.output_nets[arc.out_idx] == nullptr
        || snap.input_nets[arc.in_idx] == nullptr) {
      continue;
    }
    const size_t load_idx
        = (static_cast<size_t>(arc.scene_idx) * num_outs) + arc.out_idx;
    const size_t slew_idx
        = (((static_cast<size_t>(arc.scene_idx) * num_ins) + arc.in_idx) * 2)
          + arc.in_rf_idx;
    const float load_max = snap.load_max[load_idx];
    const float in_slew_max = snap.in_slew_max[slew_idx];
    const sta::Pvt* pvt_max = snap.pvt_max[arc.scene_idx];

    float cur_d = 0.0f;
    float cur_s = 0.0f;
    float cand_d = 0.0f;
    float cand_s = 0.0f;
    if (!lookupArcDelayAndSlew(
            pvt_max, arc.cur_max_arc, in_slew_max, load_max, cur_d, cur_s)
        || !lookupArcDelayAndSlew(
            pvt_max, arc.cand_max_arc, in_slew_max, load_max, cand_d, cand_s)) {
      return false;
    }

    evaluated_any_arc = true;
    const float d_delta = cand_d - cur_d;
    const float s_delta = cand_s - cur_s;
    max_delay_delta = std::max(max_delay_delta, d_delta);
    max_slew_delta = std::max(max_slew_delta, s_delta);

    if (s_delta > 0.0f) {
      const float out_margin = snap.out_slew_margin[arc.out_idx];
      if (out_margin <= 0.0f || s_delta > 0.9f * out_margin) {
        breaks_output_drv = true;
        return true;
      }
      const OutDrvLimit& lim = pair.out_limits[load_idx];
      if (lim.has_slew_limit && cand_s > lim.cand_slew_limit
          && cand_s > cur_s) {
        breaks_output_drv = true;
        return true;
      }
    }

    if (arc.cur_min_arc != nullptr && arc.cand_min_arc != nullptr) {
      const float load_min = snap.load_min[load_idx];
      const float in_slew_min = snap.in_slew_min[slew_idx];
      const sta::Pvt* pvt_min = snap.pvt_min[arc.scene_idx];
      float cur_d_min = 0.0f;
      float cur_s_min = 0.0f;
      float cand_d_min = 0.0f;
      float cand_s_min = 0.0f;
      if (lookupArcDelayAndSlew(pvt_min,
                                arc.cur_min_arc,
                                in_slew_min,
                                load_min,
                                cur_d_min,
                                cur_s_min)
          && lookupArcDelayAndSlew(pvt_min,
                                   arc.cand_min_arc,
                                   in_slew_min,
                                   load_min,
                                   cand_d_min,
                                   cand_s_min)) {
        max_hold_speedup = std::max(max_hold_speedup, cur_d_min - cand_d_min);
      }
    }
  }

  if (!evaluated_any_arc) {
    max_delay_delta = 0.0f;
    max_slew_delta = 0.0f;
    max_hold_speedup = 0.0f;
  }
  if (max_hold_speedup == -sta::INF) {
    max_hold_speedup = 0.0f;
  }
  return true;
}

bool BalanceRowUsage::checkAndReserveFaninBudgets(
    const InstTimingSnapshot& snap,
    const CellPairInfo& pair,
    const CandidateEval& eval,
    const RelaxedParams& params,
    const bool commit)
{
  if (!has_timing_) {
    return true;
  }

  const float setup_floor = std::min(0.0f, entry_contract_.setup_wns);
  const float hold_floor = std::min(0.0f, entry_contract_.hold_wns);

  // Fast small-vector aggregation by net (cells have 1-6 inputs).
  struct NetCapDelta
  {
    dbNet* net = nullptr;
    float cap_delta = 0.0f;
  };
  std::vector<NetCapDelta> cap_by_net;
  cap_by_net.reserve(snap.input_nets.size());
  for (size_t i = 0; i < snap.input_nets.size(); ++i) {
    dbNet* net = snap.input_nets[i];
    if (net == nullptr) {
      continue;
    }
    const float d_cap = pair.input_cap_deltas[i];
    if (std::abs(d_cap) <= 1.0e-20f) {
      continue;
    }
    bool merged = false;
    for (NetCapDelta& entry : cap_by_net) {
      if (entry.net == net) {
        entry.cap_delta += d_cap;
        merged = true;
        break;
      }
    }
    if (!merged) {
      cap_by_net.push_back({.net = net, .cap_delta = d_cap});
    }
  }

  struct NetDelta
  {
    NetState* state = nullptr;
    float cap_delta = 0.0f;
    float setup_delay = 0.0f;
    float hold_speedup = 0.0f;
  };
  std::vector<NetDelta> net_deltas;
  net_deltas.reserve(cap_by_net.size());

  for (const NetCapDelta& entry : cap_by_net) {
    const float cap_delta = entry.cap_delta;
    if (std::abs(cap_delta) <= 1.0e-20f) {
      continue;
    }
    NetState& ns = getNetState(entry.net);
    if (!ns.valid) {
      continue;
    }

    float up_setup_delay = 0.0f;
    float up_hold_speedup = 0.0f;

    if (cap_delta > 0.0f) {
      if (std::isfinite(ns.max_cap_increase)
          && ns.accum_added_cap + cap_delta > ns.max_cap_increase) {
        return false;
      }
      if (ns.orig_load_cap > 0.0f && isFiniteTiming(ns.slew_headroom)) {
        const float new_load = ns.cur_load_cap + cap_delta;
        if (ns.slew_headroom <= 1.0f
            || new_load / ns.orig_load_cap
                   > kFaninSlewHeadroomSafety * ns.slew_headroom) {
          return false;
        }
      }

      up_setup_delay = kFaninDelaySafetyFactor * ns.driver_res * cap_delta;

      if (isFiniteTiming(ns.orig_setup_slack)) {
        const float net_room = ns.orig_setup_slack - setup_floor;
        if (ns.fanout > 1) {
          if (net_room <= 0.0f) {
            return false;
          }
          if (ns.accum_setup_delay + up_setup_delay
              > params.fanin_setup_share * net_room) {
            return false;
          }
        } else {
          if (net_room <= 0.0f && eval.path_delay_delta > 0.0f) {
            return false;
          }
          if (net_room > 0.0f && eval.path_delay_delta > 0.0f
              && ns.accum_setup_delay + eval.path_delay_delta
                     > params.fanin_setup_share * net_room) {
            return false;
          }
        }
      }
    } else {
      up_hold_speedup = ns.driver_res * (-cap_delta);
      if (isFiniteTiming(ns.orig_hold_slack)) {
        const float hold_room = ns.orig_hold_slack - hold_floor;
        if (hold_room <= 0.0f
            || ns.accum_hold_speedup + up_hold_speedup
                   > params.hold_share * hold_room) {
          return false;
        }
      }
    }

    net_deltas.push_back({
        .state = &ns,
        .cap_delta = cap_delta,
        .setup_delay = up_setup_delay,
        .hold_speedup = up_hold_speedup,
    });
  }

  if (commit) {
    for (const NetDelta& nd : net_deltas) {
      nd.state->cur_load_cap += nd.cap_delta;
      nd.state->accum_added_cap += nd.cap_delta;
      nd.state->accum_setup_delay += nd.setup_delay;
      nd.state->accum_hold_speedup += nd.hold_speedup;
    }
  }
  return true;
}

BalanceRowUsage::CandidateEval BalanceRowUsage::evaluateCandidate(
    const InstTimingSnapshot& snap,
    sta::LibertyCell* cand_cell,
    const CellPairInfo& pair,
    const RelaxedParams& params)
{
  CandidateEval eval;
  if (!pair.valid) {
    return eval;
  }

  double timing_cost = 0.0;
  float path_delay_delta = 0.0f;
  float hold_speedup = 0.0f;

  if (has_timing_) {
    float max_delay_delta = 0.0f;
    float max_slew_delta = 0.0f;
    bool breaks_output_drv = false;
    if (!evaluateArcDeltas(snap,
                           pair,
                           max_delay_delta,
                           max_slew_delta,
                           hold_speedup,
                           breaks_output_drv)) {
      return eval;
    }
    if (breaks_output_drv) {
      return eval;
    }

    float max_up_delay = 0.0f;
    float fanin_slack_penalty = 0.0f;
    const float setup_floor = std::min(0.0f, entry_contract_.setup_wns);
    const float hold_floor = std::min(0.0f, entry_contract_.hold_wns);

    for (size_t i = 0; i < snap.input_nets.size(); ++i) {
      dbNet* net = snap.input_nets[i];
      const float cap_delta = pair.input_cap_deltas[i];
      if (net == nullptr || cap_delta <= 0.0f) {
        continue;
      }
      const NetState& ns = getNetState(net);
      if (ns.valid) {
        const float up_d = kFaninDelaySafetyFactor * ns.driver_res * cap_delta;
        max_up_delay = std::max(max_up_delay, up_d);
        if (isFiniteTiming(ns.orig_setup_slack)
            && ns.orig_setup_slack > setup_floor) {
          const float room
              = std::max(ns.orig_setup_slack - setup_floor, 1.0e-12f);
          fanin_slack_penalty = std::max(fanin_slack_penalty,
                                         (ns.accum_setup_delay + up_d) / room);
        }
      }
    }

    const float out_stage_delta
        = max_delay_delta
          + (kSlewToDelayFactor * std::max(max_slew_delta, 0.0f));
    path_delay_delta = out_stage_delta + max_up_delay;

    if (isFiniteTiming(snap.worst_setup_slack)) {
      const float setup_room = snap.worst_setup_slack - setup_floor;
      if (setup_room <= 0.0f) {
        if (path_delay_delta > 0.0f) {
          return eval;
        }
        const double speedup_frac = std::clamp(
            static_cast<double>(-path_delay_delta
                                / std::max(ref_clock_period_, 1.0e-10f)),
            0.0,
            0.2);
        timing_cost -= 3.0 * speedup_frac;
      } else {
        if (path_delay_delta > params.stage_setup_share * setup_room) {
          return eval;
        }
        if (path_delay_delta > 0.0f) {
          timing_cost
              += 1.5 * static_cast<double>(path_delay_delta / setup_room);
        }
      }
    }

    if (hold_speedup > 0.0f && isFiniteTiming(snap.worst_hold_slack)) {
      const float hold_room = snap.worst_hold_slack - hold_floor;
      if (hold_room <= 0.0f || hold_speedup > params.hold_share * hold_room) {
        return eval;
      }
      timing_cost += 1.0 * static_cast<double>(hold_speedup / hold_room);
    }

    timing_cost += 1.5 * static_cast<double>(fanin_slack_penalty);

    eval.path_delay_delta = path_delay_delta;
    eval.hold_speedup = hold_speedup;

    if (!checkAndReserveFaninBudgets(
            snap, pair, eval, params, /*commit=*/false)) {
      return eval;
    }
  } else {
    timing_cost = pair.untimed_drive_penalty;
  }

  eval.legal = true;
  eval.cand_cell = cand_cell;
  eval.pair_info = &pair;
  eval.score = pair.static_score + timing_cost;
  return eval;
}

int BalanceRowUsage::runPass(const int shift_x,
                             const int shift_y,
                             const RelaxedParams& params,
                             const bool rescue_overflow_only)
{
  utl::Timer pass_timer;
  BinGrid grid = buildGrid(shift_x, shift_y, /*collect_movables=*/true);
  const double grid_time = pass_timer.elapsed();

  net_states_.clear();
  if (has_timing_) {
    pre_pass_setup_endpoints_.clear();
    pre_pass_hold_endpoints_.clear();
    sta::dbSta* sta = resizer_.sta_;
    const sta::MinMax* max = sta::MinMax::max();
    const sta::MinMax* min = sta::MinMax::min();
    const sta::VertexSet& endpoints = sta->endpoints();
    pre_pass_setup_endpoints_.reserve(endpoints.size());
    pre_pass_hold_endpoints_.reserve(endpoints.size());
    for (sta::Vertex* v : endpoints) {
      const float s_max = sta::delayAsFloat(sta->slack(v, max));
      if (isFiniteTiming(s_max)) {
        pre_pass_setup_endpoints_.emplace_back(v->pin(), s_max);
      }
      const float s_min = sta::delayAsFloat(sta->slack(v, min));
      if (isFiniteTiming(s_min)) {
        pre_pass_hold_endpoints_.emplace_back(v->pin(), s_min);
      }
    }
  }

  struct BinTask
  {
    int bin = 0;
    int site = 0;
    double util = 0.0;
  };
  std::vector<BinTask> tasks;
  const double entry_threshold
      = rescue_overflow_only ? kOverflowRescueThreshold : params.trigger_util;
  for (int b = 0; b < grid.numBins(); ++b) {
    for (int s = 0; s < grid.num_sites; ++s) {
      const double u = grid.utilization(b, s);
      if (u > entry_threshold) {
        tasks.push_back({.bin = b, .site = s, .util = u});
      }
    }
  }
  if (tasks.empty()) {
    return 0;
  }

  std::ranges::sort(tasks, [](const BinTask& a, const BinTask& b) {
    return std::make_tuple(a.util, a.bin, a.site)
           > std::make_tuple(b.util, b.bin, b.site);
  });

  std::vector<PlannedSwap> planned;

  for (const BinTask& task : tasks) {
    const int bin = task.bin;
    const int from_site = task.site;
    const double cur_from_util = grid.utilization(bin, from_site);
    if (cur_from_util <= params.trigger_util) {
      continue;
    }

    int best_to = -1;
    double best_to_util = cur_from_util - kMinUtilGap;
    for (int s = 0; s < grid.num_sites; ++s) {
      if (s == from_site || grid.supply[grid.cellIndex(bin, s)] <= 0.0) {
        continue;
      }
      const double u = grid.utilization(bin, s);
      if (u < best_to_util) {
        best_to_util = u;
        best_to = s;
      }
    }
    if (best_to < 0) {
      continue;
    }

    const auto& bin_insts = grid.movable_insts[grid.cellIndex(bin, from_site)];
    if (bin_insts.empty()) {
      continue;
    }

    struct RankedInst
    {
      dbInst* inst = nullptr;
      InstTimingSnapshot snap;
      CandidateEval best_eval;
    };
    std::vector<RankedInst> ranked;
    ranked.reserve(bin_insts.size());

    for (dbInst* inst : bin_insts) {
      if (swapped_insts_.contains(inst) || excluded_insts_.contains(inst)) {
        continue;
      }
      sta::Instance* sta_inst = resizer_.db_network_->dbToSta(inst);
      sta::LibertyCell* cur_cell = resizer_.network_->libertyCell(sta_inst);
      if (cur_cell == nullptr) {
        continue;
      }
      const std::vector<sta::LibertyCell*>& cands
          = targetSiteCandidates(cur_cell, best_to);
      if (cands.empty()) {
        continue;
      }

      InstTimingSnapshot snap = collectInstSnapshot(inst, cur_cell);
      CandidateEval best_eval;
      for (sta::LibertyCell* cand : cands) {
        const CellPairInfo& pair = getCellPairInfo(cur_cell, cand);
        const CandidateEval cand_eval
            = evaluateCandidate(snap, cand, pair, params);
        if (cand_eval.legal
            && (!best_eval.legal || cand_eval.score < best_eval.score)) {
          best_eval = cand_eval;
        }
      }
      if (best_eval.legal) {
        ranked.push_back({
            .inst = inst,
            .snap = std::move(snap),
            .best_eval = best_eval,
        });
      }
    }

    if (ranked.empty()) {
      continue;
    }

    std::ranges::sort(ranked, [](const RankedInst& a, const RankedInst& b) {
      if (a.best_eval.score != b.best_eval.score) {
        return a.best_eval.score < b.best_eval.score;
      }
      return a.inst->getId() < b.inst->getId();
    });

    const double from_supply = grid.supply[grid.cellIndex(bin, from_site)];
    const double to_supply = grid.supply[grid.cellIndex(bin, best_to)];

    for (const RankedInst& item : ranked) {
      const double u_from = grid.utilization(bin, from_site);
      const double u_to = grid.utilization(bin, best_to);
      if (u_from <= params.trigger_util || u_to >= u_from - kMinUtilGap) {
        break;
      }

      dbMaster* orig_master = item.inst->getMaster();
      dbMaster* new_master = item.best_eval.pair_info->cand_master;

      const double u_from_after
          = from_supply > 0.0 ? (grid.demand[grid.cellIndex(bin, from_site)]
                                 - orig_master->getWidth())
                                    / from_supply
                              : u_from;
      const double u_to_after
          = (grid.demand[grid.cellIndex(bin, best_to)] + new_master->getWidth())
            / to_supply;
      const double dest_cap = std::min(
          kMaxEqualizedDestUtil, std::max(params.trigger_util, u_from_after));
      if (u_to_after > dest_cap) {
        continue;
      }

      if (!checkAndReserveFaninBudgets(item.snap,
                                       *item.best_eval.pair_info,
                                       item.best_eval,
                                       params,
                                       /*commit=*/true)) {
        continue;
      }

      const Rect old_bbox = item.inst->getBBox()->getBox();
      // swapMaster() keeps the instance transform.
      Rect new_bbox;
      new_master->getPlacementBoundary(new_bbox);
      item.inst->getTransform().apply(new_bbox);
      addMasterDemand(grid, old_bbox, orig_master, -1.0);
      addMasterDemand(grid, new_bbox, new_master, 1.0);

      swapped_insts_.insert(item.inst);
      planned.push_back({
          .inst = item.inst,
          .orig_master = orig_master,
          .new_master = new_master,
          .from_site = from_site,
          .to_site = best_to,
          .reverted = false,
      });
    }
  }

  if (planned.empty()) {
    return 0;
  }

  const double plan_time = pass_timer.elapsed() - grid_time;
  applyMasterSwaps(planned, /*use_orig=*/false);
  const double apply_time = pass_timer.elapsed() - grid_time - plan_time;

  int reverted = 0;
  if (has_timing_) {
    reverted = verifyAndRollbackTiming(planned, entry_contract_);
  }
  const double verify_time
      = pass_timer.elapsed() - grid_time - plan_time - apply_time;
  debugPrint(resizer_.logger_,
             utl::RSZ,
             "balance_row_usage",
             1,
             "Pass shift=({},{}) rescue={}: planned={} reverted={} "
             "[grid={:.2f}s plan={:.2f}s apply={:.2f}s verify={:.2f}s]",
             shift_x,
             shift_y,
             rescue_overflow_only ? 1 : 0,
             planned.size(),
             reverted,
             grid_time,
             plan_time,
             apply_time,
             verify_time);

  return static_cast<int>(planned.size()) - reverted;
}

void BalanceRowUsage::applyMasterSwaps(const std::vector<PlannedSwap>& swaps,
                                       const bool use_orig) const
{
  const bool bulk = swaps.size() > 2048;
  if (bulk && resizer_.graph_delay_calc_ != nullptr
      && resizer_.search_ != nullptr) {
    resizer_.graph_delay_calc_->delaysInvalid();
    resizer_.search_->arrivalsInvalid();
  }

  for (const PlannedSwap& s : swaps) {
    if (s.reverted && !use_orig) {
      continue;
    }
    dbMaster* target = use_orig ? s.orig_master : s.new_master;
    if (s.inst->getMaster() != target) {
      s.inst->swapMaster(target);
    }
  }
}

void BalanceRowUsage::updateTimingAndParasitics() const
{
  if (has_parasitics_) {
    resizer_.estimate_parasitics_->updateParasitics();
  }
  resizer_.sta_->updateTiming(false);
}

std::vector<sta::Vertex*> BalanceRowUsage::findBrokenEndpoints(
    const TimingContract& now,
    const TimingContract& ref,
    const sta::MinMax* min_max) const
{
  const bool is_hold = (min_max == sta::MinMax::min());
  const float ref_ws = is_hold ? ref.hold_wns : ref.setup_wns;
  const float ref_tns = is_hold ? ref.hold_tns : ref.setup_tns;
  const float now_tns = is_hold ? now.hold_tns : now.setup_tns;
  const float ws_floor = std::min(ref_ws, 0.0f);

  float excess = (ref_tns * (1.0f + kTnsDegradeTolerance)) - now_tns;

  sta::dbSta* sta = resizer_.sta_;
  sta::Graph* graph = sta->graph();
  std::vector<sta::Vertex*> broken;
  std::vector<std::pair<float, sta::Vertex*>> drops;

  const auto& pre_endpoints
      = is_hold ? pre_pass_hold_endpoints_ : pre_pass_setup_endpoints_;
  for (const auto& [pin, before] : pre_endpoints) {
    sta::Vertex* v = graph->pinLoadVertex(pin);
    if (v == nullptr) {
      continue;
    }
    const float after = sta::delayAsFloat(sta->slack(v, min_max));
    const float drop = std::min(before, 0.0f) - std::min(after, 0.0f);
    if (std::min(after, 0.0f) < ws_floor - kSlackNoise) {
      broken.push_back(v);
      excess -= std::max(drop, 0.0f);
    } else if (drop > kSlackNoise) {
      drops.emplace_back(drop, v);
    }
  }

  if (excess > 0.0f && !drops.empty()) {
    std::ranges::stable_sort(
        drops, std::greater{}, [](const auto& d) { return d.first; });
    for (const auto& [drop, v] : drops) {
      if (excess <= 0.0f) {
        break;
      }
      broken.push_back(v);
      excess -= drop;
    }
  }

  return broken;
}

void BalanceRowUsage::collectPathCulprits(
    sta::Vertex* endpoint,
    const sta::MinMax* min_max,
    const std::unordered_map<const sta::Instance*, size_t>& swap_map,
    const std::vector<PlannedSwap>& applied,
    std::unordered_set<size_t>& culprits) const
{
  sta::dbSta* sta = resizer_.sta_;
  sta::Network* network = resizer_.network_;
  const sta::Path* path = sta->vertexWorstSlackPath(endpoint, min_max);
  if (path == nullptr) {
    return;
  }

  const bool is_hold = (min_max == sta::MinMax::min());
  const sta::MinMax* max = sta::MinMax::max();
  const sta::PathExpanded expanded(path, sta);

  auto maybe_add_inst = [&](const sta::Instance* inst) {
    const auto it = swap_map.find(inst);
    if (it != swap_map.end() && !applied[it->second].reverted) {
      culprits.insert(it->second);
    }
  };

  for (size_t i = expanded.startIndex(); i < expanded.size(); ++i) {
    const sta::Pin* pin = expanded.path(i)->pin(sta);
    const sta::Instance* inst = network->instance(pin);
    if (inst != nullptr && inst != network->topInstance()) {
      maybe_add_inst(inst);
    }

    if (network->isDriver(pin)) {
      sta::Net* net = network->net(pin);
      if (net == nullptr) {
        continue;
      }
      std::unique_ptr<sta::NetConnectedPinIterator> pin_iter(
          network->connectedPinIterator(net));
      while (pin_iter->hasNext()) {
        const sta::Pin* load = pin_iter->next();
        if (load == pin || !network->isLoad(load)) {
          continue;
        }
        const sta::Instance* load_inst = network->instance(load);
        const auto it = swap_map.find(load_inst);
        if (it == swap_map.end() || applied[it->second].reverted) {
          continue;
        }
        const sta::LibertyPort* cur_port = network->libertyPort(load);
        if (cur_port == nullptr) {
          continue;
        }
        const sta::LibertyCell* orig_lib = resizer_.db_network_->libertyCell(
            resizer_.db_network_->dbToSta(applied[it->second].orig_master));
        if (orig_lib == nullptr) {
          continue;
        }
        const sta::LibertyPort* orig_port
            = orig_lib->findLibertyPort(cur_port->name());
        if (orig_port == nullptr) {
          continue;
        }
        const float cur_cap = maxPortInputCap(cur_port, max);
        const float orig_cap = maxPortInputCap(orig_port, max);
        if ((!is_hold && cur_cap > orig_cap)
            || (is_hold && cur_cap < orig_cap)) {
          culprits.insert(it->second);
        }
      }
    }
  }
}

void BalanceRowUsage::collectDrvCulprits(
    const std::vector<PlannedSwap>& applied,
    std::unordered_set<size_t>& culprits) const
{
  sta::dbSta* sta = resizer_.sta_;
  sta::Network* network = resizer_.network_;
  const sta::MinMax* max = sta::MinMax::max();

  // Cache per-net regression status so each touched net is checked once.
  std::unordered_map<dbNet*, bool> net_regressed;
  net_regressed.reserve(applied.size() * 2);

  auto is_net_drv_regressed = [&](dbNet* db_net) -> bool {
    const auto cache_it = net_regressed.find(db_net);
    if (cache_it != net_regressed.end()) {
      return cache_it->second;
    }
    const auto ns_it = net_states_.find(db_net);
    if (ns_it == net_states_.end() || !ns_it->second.valid) {
      net_regressed[db_net] = false;
      return false;
    }
    const NetState& ns = ns_it->second;
    sta::Net* sta_net = resizer_.db_network_->dbToSta(db_net);
    if (sta_net == nullptr) {
      net_regressed[db_net] = false;
      return false;
    }

    float now_slew_margin = sta::INF;
    float unused_headroom = sta::INF;
    int unused_fanout = 0;
    computeNetSlewLimits(sta_net,
                         ns.driver_pin,
                         now_slew_margin,
                         unused_headroom,
                         unused_fanout);

    bool regressed = false;
    if (isFiniteTiming(now_slew_margin)) {
      const float slew_floor = std::min(0.0f, ns.slew_margin);
      if (now_slew_margin < slew_floor - kDrvSlewNoise) {
        regressed = true;
      }
    }
    if (!regressed && ns.driver_pin != nullptr) {
      float cap = 0.0f;
      float max_cap = 0.0f;
      float now_cap_slack = sta::INF;
      const sta::Scene* scene = nullptr;
      const sta::RiseFall* rf = nullptr;
      sta->checkCapacitance(ns.driver_pin,
                            sta->scenes(),
                            max,
                            cap,
                            max_cap,
                            now_cap_slack,
                            rf,
                            scene);
      if (scene != nullptr && max_cap > 0.0f) {
        const float cap_floor = std::min(0.0f, ns.orig_cap_slack);
        if (now_cap_slack < cap_floor - kDrvCapNoise) {
          regressed = true;
        }
      }
    }
    net_regressed[db_net] = regressed;
    return regressed;
  };

  for (size_t i = 0; i < applied.size(); ++i) {
    if (applied[i].reverted) {
      continue;
    }
    sta::Instance* sta_inst = resizer_.db_network_->dbToSta(applied[i].inst);
    const sta::LibertyCell* orig_lib = resizer_.db_network_->libertyCell(
        resizer_.db_network_->dbToSta(applied[i].orig_master));
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        network->pinIterator(sta_inst));
    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      sta::Net* sta_net = network->net(pin);
      if (sta_net == nullptr) {
        continue;
      }
      dbNet* db_net = resizer_.db_network_->findFlatDbNet(sta_net);
      if (db_net == nullptr || !is_net_drv_regressed(db_net)) {
        continue;
      }
      if (network->isDriver(pin)) {
        culprits.insert(i);
        break;
      }
      if (network->isLoad(pin) && orig_lib != nullptr) {
        const sta::LibertyPort* cur_port = network->libertyPort(pin);
        const sta::LibertyPort* orig_port
            = cur_port != nullptr ? orig_lib->findLibertyPort(cur_port->name())
                                  : nullptr;
        if (cur_port != nullptr && orig_port != nullptr
            && maxPortInputCap(cur_port, max)
                   > maxPortInputCap(orig_port, max)) {
          culprits.insert(i);
          break;
        }
      }
    }
  }
}

int BalanceRowUsage::verifyAndRollbackTiming(std::vector<PlannedSwap>& applied,
                                             const TimingContract& contract)
{
  updateTimingAndParasitics();

  std::unordered_map<const sta::Instance*, size_t> swap_map;
  swap_map.reserve(applied.size());
  for (size_t i = 0; i < applied.size(); ++i) {
    swap_map[resizer_.db_network_->dbToSta(applied[i].inst)] = i;
  }

  int total_reverted = 0;
  // Every iteration but the last reverts at least one swap, so this ends.
  for (int iter = 0;; ++iter) {
    const TimingContract now = measureTimingContract();
    const bool setup_ok = wsKept(now.setup_wns, contract.setup_wns)
                          && tnsKept(now.setup_tns, contract.setup_tns);
    const bool hold_ok = wsKept(now.hold_wns, contract.hold_wns)
                         && tnsKept(now.hold_tns, contract.hold_tns);

    std::unordered_set<size_t> culprits;
    if (!setup_ok) {
      for (sta::Vertex* ep :
           findBrokenEndpoints(now, contract, sta::MinMax::max())) {
        collectPathCulprits(
            ep, sta::MinMax::max(), swap_map, applied, culprits);
      }
    }
    if (!hold_ok) {
      for (sta::Vertex* ep :
           findBrokenEndpoints(now, contract, sta::MinMax::min())) {
        collectPathCulprits(
            ep, sta::MinMax::min(), swap_map, applied, culprits);
      }
    }
    collectDrvCulprits(applied, culprits);

    // STA exposes only the worst path to each endpoint, so reverting it can
    // uncover another. When that takes too long, or no swap can be blamed,
    // revert the rest of the pass rather than leave the contract broken.
    if ((!setup_ok || !hold_ok)
        && (iter >= kMaxRollbackIters || culprits.empty())) {
      for (size_t i = 0; i < applied.size(); ++i) {
        if (!applied[i].reverted) {
          culprits.insert(i);
        }
      }
    }

    if (culprits.empty()) {
      break;
    }

    for (const size_t idx : culprits) {
      PlannedSwap& s = applied[idx];
      if (!s.reverted) {
        s.inst->swapMaster(s.orig_master);
        s.reverted = true;
        excluded_insts_.insert(s.inst);
        swapped_insts_.erase(s.inst);
        ++total_reverted;
      }
    }

    debugPrint(resizer_.logger_,
               utl::RSZ,
               "balance_row_usage",
               1,
               "STA/DRV verification iter {}: reverted {} culprit swaps "
               "(setup WNS {:.4g} vs {:.4g}, hold WNS {:.4g} vs {:.4g}).",
               iter + 1,
               culprits.size(),
               now.setup_wns,
               contract.setup_wns,
               now.hold_wns,
               contract.hold_wns);

    updateTimingAndParasitics();
  }

  return total_reverted;
}

void BalanceRowUsage::reportSiteSummary(const char* stage,
                                        const BinGrid& grid) const
{
  resizer_.logger_->report(
      "Balance row usage ({}, {}x{} bins):", stage, grid.nx, grid.ny);
  for (size_t s = 0; s < base_sites_.size(); ++s) {
    double total_sup = 0.0;
    double total_dem = 0.0;
    double max_util = 0.0;
    int over_target = 0;
    int over_100 = 0;
    for (int b = 0; b < grid.numBins(); ++b) {
      const int idx = grid.cellIndex(b, static_cast<int>(s));
      total_sup += grid.supply[idx];
      total_dem += grid.demand[idx];
      if (grid.supply[idx] > 0.0) {
        const double u = grid.demand[idx] / grid.supply[idx];
        max_util = std::max(max_util, u);
        if (u > options_.target_utilization) {
          ++over_target;
        }
        if (u > 1.0) {
          ++over_100;
        }
      }
    }
    const double global_util
        = total_sup > 0.0 ? (100.0 * total_dem / total_sup) : 0.0;
    resizer_.logger_->report(
        "  {:<24} global={:5.1f}%  max={:5.1f}%  >{:.0f}%:{:4d}  >100%:{:4d}",
        base_sites_[s]->getName(),
        global_util,
        100.0 * max_util,
        100.0 * options_.target_utilization,
        over_target,
        over_100);
  }
}

}  // namespace rsz

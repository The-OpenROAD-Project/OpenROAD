// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PrimitiveCatalog.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BooleanFunc.hh"
#include "DecomposeContext.hh"
#include "DecomposeGuard.hh"
#include "DecomposeTypes.hh"
#include "ElectricalLimits.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "rsz/Resizer.hh"
#include "sta/FuncExpr.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

// FinFET-floored local wire length bounds (1.60-10.0 um) assumed per receiver
// hop between newly created internal decomposition stages.
constexpr float kMinLocalWireLengthMeters = 1.60e-6f;
constexpr float kMaxLocalWireLengthMeters = 10.0e-6f;
// Nominal arc delay (10 ps) used only for degenerate synthetic Liberty models
// lacking an NLDM table on one transition polarity.
constexpr float kMissingTableNominalArcDelaySec = 1.0e-11f;
// Maximum Pareto-pruned catalog cells retained per (site, VT, PrimOp) bucket
// to bound per-node sizing search while covering 6 log-spaced load-cap bins.
constexpr int kMaxCatalogCellsPerOp = 20;
constexpr int kCatalogCapBins = 6;
// FinFET-floored Manhattan distance bounds (10-35 um) between an FO=1
// driver-sink pair eligible for 2-gate supergate merging without long detours.
constexpr double kMinSupergateDistMeters = 10.0e-6;
constexpr double kMaxSupergateDistMeters = 35.0e-6;
// FinFET-floored leaf-gate placement nudge bounds (0.35-4.5 um) toward the
// upstream fanin driver centroid so local legalization stays minimal.
constexpr double kMinLeafShiftMeters = 0.35e-6;
constexpr double kMaxLeafShiftMeters = 4.5e-6;
// Reference FinFET FO4 inverter delay floor (16 ps) and upper clamp (16x) used
// to scale timing thresholds automatically on slower bulk-CMOS nodes.
constexpr float kRefFo4DelaySec = 16.0e-12f;
constexpr float kMaxFo4TimeScale = 16.0f;

// Replacements and baseline variants are plain CORE masters, the class
// Resizer::isLogicStdCell() requires of the gates they replace.
bool isLogicStdCellMaster(const odb::dbMaster* master)
{
  return master->getType() == odb::dbMasterType::CORE;
}

bool hasMatchingMasterSignalPins(odb::dbMaster* master,
                                 const std::vector<sta::LibertyPort*>& in_ports,
                                 const sta::LibertyPort* out_port)
{
  if (master == nullptr || out_port == nullptr) {
    return false;
  }
  const auto check_port
      = [&](const sta::LibertyPort* lp, const odb::dbIoType::Value want_io) {
          if (lp == nullptr) {
            return false;
          }
          odb::dbMTerm* mt = master->findMTerm(lp->name().c_str());
          return mt != nullptr && !mt->getSigType().isSupply()
                 && mt->getIoType().getValue() == want_io;
        };
  for (const sta::LibertyPort* lp : in_ports) {
    if (!check_port(lp, odb::dbIoType::INPUT)) {
      return false;
    }
  }
  if (!check_port(out_port, odb::dbIoType::OUTPUT)) {
    return false;
  }
  size_t phys_signal_count = 0U;
  for (odb::dbMTerm* mt : master->getMTerms()) {
    if (!mt->getSigType().isSupply()) {
      ++phys_signal_count;
    }
  }
  return phys_signal_count == in_ports.size() + 1U;
}

uint8_t arcPairBit(const sta::RiseFall* in_rf, const sta::RiseFall* out_rf)
{
  if (in_rf == sta::RiseFall::rise()) {
    return out_rf == sta::RiseFall::rise() ? 0x1U : 0x4U;
  }
  return out_rf == sta::RiseFall::fall() ? 0x2U : 0x8U;
}

uint8_t arcSetMappedMask(const sta::TimingArcSet* arc_set,
                         const sta::Scene* scene,
                         const sta::LibertyCell* expected_cell,
                         const sta::MinMax* max_mm)
{
  if (arc_set == nullptr
      || arc_set->role() != sta::TimingRole::combinational()) {
    return 0U;
  }
  const size_t ap_idx = (scene != nullptr && max_mm != nullptr)
                            ? scene->libertyIndex(max_mm)
                            : 0U;
  uint8_t mask = 0U;
  for (const sta::TimingArc* link_arc : arc_set->arcs()) {
    const sta::RiseFall* in_rf = link_arc->fromEdge()->asRiseFall();
    const sta::RiseFall* out_rf = link_arc->toEdge()->asRiseFall();
    if (in_rf == nullptr || out_rf == nullptr) {
      continue;
    }
    const sta::TimingArc* resolved
        = scene != nullptr ? link_arc->sceneArc(ap_idx) : link_arc;
    if (resolved == nullptr || resolved->set() == nullptr
        || resolved->set()->libertyCell() != expected_cell) {
      continue;
    }
    if (completeGateTableModel(resolved) != nullptr) {
      mask |= arcPairBit(in_rf, out_rf);
    }
  }
  return mask;
}

bool hasCompleteMappedSceneTimingArcs(
    sta::LibertyCell* link_cell,
    const std::span<sta::LibertyPort* const> link_in,
    const uint16_t tt16,
    sta::LibertyPort* link_out,
    const sta::Scene* scene,
    const sta::LibertyCell* expected_cell,
    const sta::MinMax* max_mm,
    const bool cond_default_enabled)
{
  const int arity = static_cast<int>(link_in.size());
  if (link_cell == nullptr || link_out == nullptr || expected_cell == nullptr
      || arity <= 0 || arity > 4
      || std::ranges::find(link_in, nullptr) != link_in.end()) {
    return false;
  }
  const std::vector<const sta::LibertyPort*> in_vec(link_in.begin(),
                                                    link_in.end());
  const uint32_t tt = tt16;
  const uint32_t rows = 1U << static_cast<uint32_t>(arity);
  for (int p = 0; p < arity; ++p) {
    const sta::TimingArcSetSeq& arc_sets
        = link_cell->timingArcSets(link_in[p], link_out);
    const uint32_t bit = 1U << static_cast<uint32_t>(p);
    bool sensitized_any = false;
    for (uint32_t r = 0U; r < rows; ++r) {
      if ((r & bit) != 0U) {
        continue;
      }
      const bool y0 = ((tt >> r) & 1U) != 0U;
      const bool y1 = ((tt >> (r | bit)) & 1U) != 0U;
      if (y0 == y1) {
        continue;
      }
      sensitized_any = true;
      const uint8_t row_req = (!y0 && y1) ? 0x3U : 0xCU;
      bool explicit_matched = false;
      uint8_t explicit_cov = 0U;
      uint8_t uncond_cov = 0U;
      uint8_t default_cov = 0U;
      for (const sta::TimingArcSet* arc_set : arc_sets) {
        if (arc_set->role() != sta::TimingRole::combinational()) {
          continue;
        }
        const uint8_t cov
            = arcSetMappedMask(arc_set, scene, expected_cell, max_mm);
        if (arc_set->isCondDefault()) {
          if (cond_default_enabled) {
            default_cov |= cov;
          }
        } else if (const sta::FuncExpr* cond = arc_set->cond()) {
          if (areAllFuncPortsValid(cond, in_vec)
              && evalFuncExprRow(cond, in_vec, static_cast<int>(r))) {
            explicit_matched = true;
            explicit_cov |= cov;
          }
        } else {
          uncond_cov |= cov;
        }
      }
      const uint8_t active_cov
          = uncond_cov | (explicit_matched ? explicit_cov : default_cov);
      if ((active_cov & row_req) != row_req) {
        return false;
      }
    }
    if (!sensitized_any) {
      return false;
    }
  }
  return true;
}

bool hasCompleteTimingArcsAllScenes(
    const sta::dbSta* sta,
    sta::LibertyCell* cell,
    const std::vector<sta::LibertyPort*>& in_ports,
    const uint16_t tt16,
    sta::LibertyPort* out_port,
    const sta::MinMax* max_mm)
{
  const bool cond_default_enabled = sta->condDefaultArcsEnabled();
  if (sta->scenes().empty()) {
    return hasCompleteMappedSceneTimingArcs(cell,
                                            in_ports,
                                            tt16,
                                            out_port,
                                            nullptr,
                                            cell,
                                            max_mm,
                                            cond_default_enabled);
  }
  for (const sta::Scene* scene : sta->scenes()) {
    sta::LibertyCell* sc = resolveSceneMaxCell(cell, scene, max_mm);
    if (sc == nullptr) {
      return false;
    }
    if (!hasCompleteMappedSceneTimingArcs(cell,
                                          in_ports,
                                          tt16,
                                          out_port,
                                          scene,
                                          sc,
                                          max_mm,
                                          cond_default_enabled)) {
      return false;
    }
  }
  return true;
}

void estimatePortRiseFallDelay(sta::LibertyCell* scene_cell,
                               sta::LibertyPort* scene_in_port,
                               sta::LibertyPort* scene_out_port,
                               const float in_slew,
                               const float load_cap,
                               float& rise_delay,
                               float& fall_delay)
{
  rise_delay = kMissingTableNominalArcDelaySec;
  fall_delay = kMissingTableNominalArcDelaySec;
  if (scene_cell == nullptr || scene_in_port == nullptr
      || scene_out_port == nullptr) {
    return;
  }
  const sta::TimingArcSetSeq& arc_sets
      = scene_cell->timingArcSets(scene_in_port, scene_out_port);
  rise_delay = 0.0f;
  fall_delay = 0.0f;
  bool found_r = false;
  bool found_f = false;
  for (const sta::TimingArcSet* arc_set : arc_sets) {
    for (const sta::TimingArc* arc : arc_set->arcs()) {
      const sta::RiseFall* out_rf = arc->toEdge()->asRiseFall();
      const sta::GateTableModel* model = completeGateTableModel(arc);
      if (out_rf == nullptr || model == nullptr) {
        continue;
      }
      float d = 0.0f;
      float s = 0.0f;
      model->gateDelay(nullptr, in_slew, load_cap, d, s);
      if (out_rf == sta::RiseFall::rise()) {
        rise_delay = std::max(rise_delay, d);
        found_r = true;
      } else {
        fall_delay = std::max(fall_delay, d);
        found_f = true;
      }
    }
  }
  if (!found_r) {
    rise_delay = found_f ? fall_delay : kMissingTableNominalArcDelaySec;
  }
  if (!found_f) {
    fall_delay = found_r ? rise_delay : kMissingTableNominalArcDelaySec;
  }
}

// Exact strict-weak-ordering comparator on (metric, area, max_in_cap, cell_id).
bool isBetterCatalogMetric(const PrimCellEntry& cand,
                           const float cand_metric,
                           const PrimCellEntry& cur,
                           const float cur_metric)
{
  if (cand_metric != cur_metric) {
    return cand_metric < cur_metric;
  }
  if (cand.area_m2 != cur.area_m2) {
    return cand.area_m2 < cur.area_m2;
  }
  if (cand.max_in_cap != cur.max_in_cap) {
    return cand.max_in_cap < cur.max_in_cap;
  }
  return cand.cell->id() < cur.cell->id();
}

void updateBestCatalogIdx(const std::vector<PrimCellEntry>& entries,
                          int& best_idx,
                          const int cand_idx,
                          const float PrimCellEntry::* metric)
{
  const PrimCellEntry& cand = entries[cand_idx];
  if (best_idx < 0
      || isBetterCatalogMetric(
          cand, cand.*metric, entries[best_idx], entries[best_idx].*metric)) {
    best_idx = cand_idx;
  }
}

void sortCatalogEntries(std::vector<PrimCellEntry>& vec)
{
  std::ranges::sort(vec, [](const PrimCellEntry& a, const PrimCellEntry& b) {
    if (a.rep_delay != b.rep_delay) {
      return a.rep_delay < b.rep_delay;
    }
    if (a.max_in_cap != b.max_in_cap) {
      return a.max_in_cap < b.max_in_cap;
    }
    if (a.area_m2 != b.area_m2) {
      return a.area_m2 < b.area_m2;
    }
    return a.cell->id() < b.cell->id();
  });
}

void selectPrunedIndices(const std::vector<PrimCellEntry>& entries,
                         const float min_cap,
                         const float log_min,
                         const float log_span,
                         std::vector<int>& chosen)
{
  std::array<int, kCatalogCapBins> best_bal;
  std::array<int, kCatalogCapBins> best_rise;
  std::array<int, kCatalogCapBins> best_fall;
  best_bal.fill(-1);
  best_rise.fill(-1);
  best_fall.fill(-1);
  int tiny_bal = -1;
  int tiny_rise = -1;
  int tiny_fall = -1;
  int best_fast_idx = 0;

  for (int i = 0; std::cmp_less(i, entries.size()); ++i) {
    const PrimCellEntry& e = entries[i];
    if (e.intrinsic_delay < entries[best_fast_idx].intrinsic_delay) {
      best_fast_idx = i;
    }
    if (e.max_in_cap <= 1.15f * min_cap) {
      updateBestCatalogIdx(entries, tiny_bal, i, &PrimCellEntry::rep_delay);
      updateBestCatalogIdx(
          entries, tiny_rise, i, &PrimCellEntry::rep_rise_delay);
      updateBestCatalogIdx(
          entries, tiny_fall, i, &PrimCellEntry::rep_fall_delay);
    }
    const int bin = std::clamp(
        static_cast<int>(
            ((std::log(std::max(1.0e-18f, e.max_in_cap)) - log_min) / log_span)
            * kCatalogCapBins),
        0,
        kCatalogCapBins - 1);
    updateBestCatalogIdx(entries, best_bal[bin], i, &PrimCellEntry::rep_delay);
    updateBestCatalogIdx(
        entries, best_rise[bin], i, &PrimCellEntry::rep_rise_delay);
    updateBestCatalogIdx(
        entries, best_fall[bin], i, &PrimCellEntry::rep_fall_delay);
  }

  chosen = {tiny_bal, tiny_rise, tiny_fall, best_fast_idx};
  for (int b = 0; b < kCatalogCapBins; ++b) {
    chosen.push_back(best_bal[b]);
    chosen.push_back(best_rise[b]);
    chosen.push_back(best_fall[b]);
  }
}

void pruneSingleCatalogList(std::vector<PrimCellEntry>& entries)
{
  if (entries.empty()) {
    return;
  }
  if (static_cast<int>(entries.size()) <= kMaxCatalogCellsPerOp) {
    sortCatalogEntries(entries);
    return;
  }
  float min_cap = std::numeric_limits<float>::max();
  float max_cap = 0.0f;
  for (const PrimCellEntry& e : entries) {
    min_cap = std::min(min_cap, std::max(1.0e-18f, e.max_in_cap));
    max_cap = std::max({max_cap, 1.0e-18f, e.max_in_cap});
  }
  const float log_min = std::log(min_cap);
  const float log_span = std::max(1.0e-6f, std::log(max_cap) - log_min);

  std::vector<int> chosen;
  selectPrunedIndices(entries, min_cap, log_min, log_span, chosen);

  std::vector<PrimCellEntry> kept;
  kept.reserve(kMaxCatalogCellsPerOp);
  for (const int idx : chosen) {
    if (idx < 0 || static_cast<int>(kept.size()) >= kMaxCatalogCellsPerOp) {
      continue;
    }
    const bool dup = std::ranges::any_of(kept, [&](const PrimCellEntry& k) {
      return k.cell == entries[idx].cell;
    });
    if (!dup) {
      kept.push_back(entries[idx]);
    }
  }
  sortCatalogEntries(kept);
  entries = std::move(kept);
}

}  // namespace

PrimitiveCatalog::PrimitiveCatalog(Resizer& resizer,
                                   const DecomposeGuard& guard)
    : resizer_(resizer), guard_(guard)
{
}

float PrimitiveCatalog::cellAreaMeters2(sta::LibertyCell* cell) const
{
  if (cell == nullptr) {
    return 0.0f;
  }
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  odb::dbMaster* master = db_network->staToDb(cell);
  return master != nullptr ? static_cast<float>(resizer_.area(master)) : 0.0f;
}

void PrimitiveCatalog::build(const bool allow_all_one_node)
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  // Replacements use the row sites; the lowest row is the single-row height.
  std::unordered_set<odb::dbSite*> allowed_sites;
  int min_allowed_row_height = 0;
  if (odb::dbBlock* block = db_network->block()) {
    for (odb::dbRow* row : block->getRows()) {
      odb::dbSite* site = row->getSite();
      if (site == nullptr || site->getClass() == odb::dbSiteClass::PAD) {
        continue;
      }
      allowed_sites.insert(site);
      const int h = site->getHeight();
      if (h > 0) {
        min_allowed_row_height = min_allowed_row_height == 0
                                     ? h
                                     : std::min(min_allowed_row_height, h);
      }
    }
  }

  buckets_.clear();
  one_node_cell_cache_.clear();

  if (min_allowed_row_height == 0) {
    std::unique_ptr<sta::LibertyLibraryIterator> h_iter(
        db_network->libertyLibraryIterator());
    while (h_iter->hasNext()) {
      sta::LibertyLibrary* lib = h_iter->next();
      sta::LibertyCellIterator cell_iter(lib);
      while (cell_iter.hasNext()) {
        sta::LibertyCell* cell = cell_iter.next();
        if (cell == nullptr || resizer_.dontUse(cell)
            || !resizer_.isLinkCell(cell)) {
          continue;
        }
        odb::dbMaster* master = db_network->staToDb(cell);
        if (master != nullptr && isLogicStdCellMaster(master)
            && (allowed_sites.empty()
                || allowed_sites.contains(master->getSite()))
            && master->getHeight() > 0) {
          const int h = static_cast<int>(master->getHeight());
          min_allowed_row_height = min_allowed_row_height == 0
                                       ? h
                                       : std::min(min_allowed_row_height, h);
        }
      }
    }
  }

  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      db_network->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* cell = cell_iter.next();
      if (cell == nullptr || resizer_.dontUse(cell)
          || !resizer_.isLinkCell(cell)) {
        continue;
      }
      registerCellInCatalog(cell, allowed_sites, min_allowed_row_height);
    }
  }
  pruneCatalogRepresentatives();
  const double row_height_m = min_allowed_row_height > 0
                                  ? resizer_.dbuToMeters(min_allowed_row_height)
                                  : 0.0;
  local_wire_len_m_ = std::clamp(static_cast<float>(1.15 * row_height_m),
                                 kMinLocalWireLengthMeters,
                                 kMaxLocalWireLengthMeters);
  max_leaf_shift_m_ = std::clamp(
      0.25 * row_height_m, kMinLeafShiftMeters, kMaxLeafShiftMeters);
  max_supergate_dist_m_ = std::clamp(
      15.0 * row_height_m, kMinSupergateDistMeters, kMaxSupergateDistMeters);
  fo4_time_scale_ = computeCatalogFo4TimeScale();
  populateEligibleCells(allowed_sites, allow_all_one_node);
  built_ = true;
}

int PrimitiveCatalog::findOrCreateCatalogBucket(odb::dbSite* site,
                                                const int vt_filter)
{
  const int existing = findCatalogBucket(site, vt_filter);
  if (existing >= 0) {
    return existing;
  }
  CatalogBucket bucket;
  bucket.site = site;
  bucket.vt_filter = vt_filter;
  buckets_.push_back(std::move(bucket));
  return static_cast<int>(buckets_.size()) - 1;
}

int PrimitiveCatalog::findCatalogBucket(odb::dbSite* site,
                                        const int vt_filter) const
{
  for (size_t i = 0; i < buckets_.size(); ++i) {
    if (buckets_[i].site == site && buckets_[i].vt_filter == vt_filter) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int PrimitiveCatalog::resolveVictimBucketIdx(odb::dbSite* site,
                                             const int vt_index) const
{
  const int vt_filter = resizer_.sizingKeepVt() ? vt_index : -1;
  const int exact_idx = findCatalogBucket(site, vt_filter);
  if (exact_idx >= 0) {
    return exact_idx;
  }
  if (!resizer_.sizingKeepSite()) {
    return findCatalogBucket(nullptr, vt_filter);
  }
  return -1;
}

const std::vector<PrimCellEntry>& PrimitiveCatalog::catalogCells(
    const GateEvalCtx& ctx,
    const PrimOp op) const
{
  static const std::vector<PrimCellEntry> kEmptyEntries;
  const size_t op_i = static_cast<size_t>(op);
  if (ctx.bucket_idx >= 0 && std::cmp_less(ctx.bucket_idx, buckets_.size())) {
    return buckets_[ctx.bucket_idx].ops[op_i];
  }
  return kEmptyEntries;
}

bool PrimitiveCatalog::hasOp(const GateEvalCtx& ctx, const PrimOp op) const
{
  return !catalogCells(ctx, op).empty();
}

int PrimitiveCatalog::minAreaEntryIndex(
    const std::vector<PrimCellEntry>& entries)
{
  int best_idx = -1;
  for (int c = 0; std::cmp_less(c, entries.size()); ++c) {
    if (entries[c].cell == nullptr) {
      continue;
    }
    if (best_idx < 0 || entries[c].area_m2 < entries[best_idx].area_m2
        || (entries[c].area_m2 == entries[best_idx].area_m2
            && entries[c].rep_delay < entries[best_idx].rep_delay)) {
      best_idx = c;
    }
  }
  return best_idx;
}

void PrimitiveCatalog::queryOutputMaxCap(const sta::LibertyPort* link_out_port,
                                         const sta::LibertyPort* scene_out_port,
                                         const sta::Scene* scene,
                                         float& limit,
                                         bool& exists) const
{
  limit = 0.0f;
  exists = false;
  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  // The SDC design and cell limits and the scene port's Liberty limit.
  if (scene != nullptr && link_out_port != nullptr
      && link_out_port->scenePort(scene, max_mm) != nullptr) {
    resizer_.findOutputMaxCap(link_out_port, scene, limit, exists);
    return;
  }
  // Without a scene port, the scene cell's own port limit.
  if (scene_out_port != nullptr) {
    scene_out_port->capacitanceLimit(max_mm, limit, exists);
  }
}

std::vector<float> PrimitiveCatalog::queryOutputModeMaxFanouts(
    const sta::LibertyCell* cell,
    const sta::LibertyPort* out_port) const
{
  constexpr float kInf = std::numeric_limits<float>::infinity();
  std::vector<float> mode_limits;
  const sta::dbSta* sta = resizer_.sta();
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  float port_lim = kInf;
  if (out_port != nullptr) {
    float lim = 0.0f;
    bool exists = false;
    out_port->fanoutLimit(max_mm, lim, exists);
    if (!exists && max_mm == sta::MinMax::max()
        && out_port->direction()->isAnyOutput()) {
      out_port->libertyLibrary()->defaultMaxFanout(lim, exists);
    }
    if (exists) {
      port_lim = lim;
    }
  }
  sta::Cell* top_cell = db_network->topInstance() != nullptr
                            ? db_network->cell(db_network->topInstance())
                            : nullptr;
  sta::Cell* lib_cell
      = cell != nullptr ? db_network->cell(const_cast<sta::LibertyCell*>(cell))
                        : nullptr;
  const sta::ModeSeq& modes = sta->modes();
  mode_limits.reserve(std::max<size_t>(1U, modes.size()));
  for (const sta::Mode* mode : modes) {
    float best = port_lim;
    const sta::Sdc* sdc = mode->sdc();
    for (sta::Cell* sdc_cell : {top_cell, lib_cell}) {
      if (sdc_cell != nullptr) {
        float lim = 0.0f;
        bool exists = false;
        sdc->fanoutLimit(sdc_cell, max_mm, lim, exists);
        if (exists) {
          best = std::min(best, lim);
        }
      }
    }
    mode_limits.push_back(best);
  }
  if (mode_limits.empty()) {
    mode_limits.push_back(port_lim);
  }
  return mode_limits;
}

float PrimitiveCatalog::computeNetExternalFanoutLoad(
    const sta::Pin* out_pin,
    const sta::Instance* excl_a,
    const sta::Instance* excl_b) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  if (out_pin == nullptr) {
    return 0.0f;
  }
  odb::dbNet* flat_net = db_network->flatNet(out_pin);
  const sta::Net* net = flat_net != nullptr ? db_network->dbToSta(flat_net)
                                            : db_network->net(out_pin);
  if (net == nullptr) {
    return 0.0f;
  }
  float total = 0.0f;
  std::unique_ptr<sta::NetConnectedPinIterator> pit(
      db_network->connectedPinIterator(net));
  while (pit->hasNext()) {
    const sta::Pin* pin = pit->next();
    if (!db_network->isLoad(pin) || db_network->isTopLevelPort(pin)) {
      continue;
    }
    const sta::Instance* inst = db_network->instance(pin);
    if (inst == excl_a || inst == excl_b) {
      continue;
    }
    sta::LibertyPort* lp = db_network->libertyPort(pin);
    total += lp != nullptr ? resizer_.portFanoutLoad(lp) : 1.0f;
  }
  return total;
}

SwappableCellEntry PrimitiveCatalog::buildCellLimitEntry(
    sta::LibertyCell* cell,
    const sta::LibertyPort* link_out_port,
    const sta::Scene* scene,
    const sta::MinMax* max_mm) const
{
  SwappableCellEntry entry;
  entry.cell = cell;
  if (cell == nullptr || link_out_port == nullptr) {
    return entry;
  }
  entry.area_m2 = cellAreaMeters2(cell);
  sta::LibertyCell* sc = sceneCellOrSelf(cell, scene, max_mm);
  sta::LibertyPort* so = sc->findLibertyPort(link_out_port->name());
  const sta::LibertyPort* cell_link_out
      = cell->findLibertyPort(link_out_port->name());
  const sta::LibertyPort* resolved_out
      = cell_link_out != nullptr ? cell_link_out : link_out_port;
  queryOutputMaxCap(
      resolved_out, so, scene, entry.max_out_cap, entry.has_cap_limit);
  entry.mode_max_out_fanout = queryOutputModeMaxFanouts(cell, resolved_out);
  entry.max_out_fanout = minModeFanout(entry.mode_max_out_fanout);
  if (so != nullptr) {
    findPortSlewLimit(resizer_.sta(),
                      so,
                      scene,
                      max_mm,
                      entry.max_out_slew,
                      entry.has_slew_limit);
  }
  return entry;
}

void PrimitiveCatalog::populateEntrySceneViews(PrimCellEntry& entry) const
{
  sta::dbSta* sta = resizer_.sta();
  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  if (entry.cell == nullptr || entry.out_port == nullptr) {
    return;
  }
  for (int p = 0; p < entry.arity; ++p) {
    entry.in_fanout_loads[p] = entry.in_ports[p] != nullptr
                                   ? resizer_.portFanoutLoad(entry.in_ports[p])
                                   : 0.0f;
  }
  entry.mode_max_out_fanout
      = queryOutputModeMaxFanouts(entry.cell, entry.out_port);
  entry.max_out_fanout = minModeFanout(entry.mode_max_out_fanout);
  const sta::SceneSeq& scenes = sta->scenes();
  entry.scene_views.resize(scenes.size());
  for (size_t s_idx = 0; s_idx < scenes.size(); ++s_idx) {
    const sta::Scene* scene = scenes[s_idx];
    PrimSceneView& view = entry.scene_views[s_idx];
    view = PrimSceneView{};
    sta::LibertyCell* sc = resolveSceneMaxCell(entry.cell, scene, max_mm);
    if (sc == nullptr) {
      continue;
    }
    sta::LibertyPort* so = sc->findLibertyPort(entry.out_port->name());
    if (so == nullptr) {
      continue;
    }
    view.cell = sc;
    view.out_port = so;
    for (int p = 0; p < entry.arity; ++p) {
      view.in_max_slew[p] = 1.0e30f;
      if (entry.in_ports[p] != nullptr) {
        view.in_ports[p] = sc->findLibertyPort(entry.in_ports[p]->name());
        view.in_caps_rf[p] = portCapRf(view.in_ports[p], max_mm);
        view.in_caps[p]
            = std::max(view.in_caps_rf[p][0], view.in_caps_rf[p][1]);
        float in_lim = 0.0f;
        bool has_in_lim = false;
        findPortSlewLimit(
            sta, entry.in_ports[p], scene, max_mm, in_lim, has_in_lim);
        if (has_in_lim && in_lim > 0.0f) {
          view.in_max_slew[p] = in_lim;
        }
      }
    }
    if (!hasCompleteMappedSceneTimingArcs(
            entry.cell,
            std::span(entry.in_ports).first(entry.arity),
            entry.tt16,
            entry.out_port,
            scene,
            sc,
            max_mm,
            sta->condDefaultArcsEnabled())) {
      view = PrimSceneView{};
      continue;
    }
    queryOutputMaxCap(
        entry.out_port, so, scene, view.max_out_cap, view.has_cap_limit);
    findPortSlewLimit(
        sta, so, scene, max_mm, view.max_out_slew, view.has_slew_limit);
  }
}

std::vector<const sta::LibertyCell*> PrimitiveCatalog::collectLegalOneNodeCells(
    sta::LibertyCell* orig_cell,
    const int bucket_idx,
    const sta::FuncExpr* func,
    const std::vector<const sta::LibertyPort*>& in_ports) const
{
  std::vector<const sta::LibertyCell*> legal;
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  if (orig_cell == nullptr || func == nullptr || bucket_idx < 0
      || std::cmp_greater_equal(bucket_idx, buckets_.size())) {
    return legal;
  }
  const std::pair<const sta::LibertyCell*, int> cache_key{orig_cell,
                                                          bucket_idx};
  if (const auto cached = one_node_cell_cache_.find(cache_key);
      cached != one_node_cell_cache_.end()) {
    return cached->second;
  }
  odb::dbMaster* orig_m = db_network->staToDb(orig_cell);
  if (orig_m == nullptr) {
    return legal;
  }
  const int64_t orig_db_area = orig_m->getArea();
  const sta::LibertyCellSeq* equiv = resizer_.equivCells(orig_cell);

  bool has_larger_cell = false;
  for (sta::LibertyCell* sw : resizer_.getSwappableCells(orig_cell)) {
    if (sw != nullptr && sw != orig_cell && !resizer_.dontUse(sw)
        && !guard_.hasLibraryDisabledTiming(sw)) {
      odb::dbMaster* sw_m = db_network->staToDb(sw);
      has_larger_cell |= (sw_m != nullptr && sw_m->getArea() > orig_db_area);
    }
  }

  sta::LibertyCellSeq raw_candidates;
  std::unordered_set<const sta::LibertyCell*> seen;
  for (size_t op_i = 0; op_i < static_cast<size_t>(PrimOp::kCount); ++op_i) {
    const PrimOp op = static_cast<PrimOp>(op_i);
    const std::vector<PrimCellEntry>& entries = buckets_[bucket_idx].ops[op_i];
    if (entries.empty() || !doesAnyPermMatchOp(op, func, in_ports)) {
      continue;
    }
    for (const PrimCellEntry& entry : entries) {
      sta::LibertyCell* cand = entry.cell;
      if (cand == nullptr || cand == orig_cell || !seen.insert(cand).second
          || guard_.hasLibraryDisabledTiming(cand)
          || (equiv != nullptr
              && std::ranges::find(*equiv, cand) != equiv->end())) {
        continue;
      }
      raw_candidates.push_back(cand);
    }
  }
  const sta::LibertyCellSeq filtered = resizer_.filterLegalSizingCandidates(
      orig_cell, raw_candidates, has_larger_cell);
  legal.assign(filtered.begin(), filtered.end());
  one_node_cell_cache_.emplace(cache_key, legal);
  return legal;
}

bool PrimitiveCatalog::isCrossFootprintDriveStarved(
    sta::LibertyCell* cell,
    odb::dbSite* site,
    const int vt_filter,
    const sta::FuncExpr* func,
    const std::vector<const sta::LibertyPort*>& in_ports) const
{
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  const float base_area = cellAreaMeters2(cell);
  if (base_area <= 0.0f) {
    return false;
  }
  // Measure unconstrained family drive headroom across equivCells (rather than
  // getSwappableCells) so sizing_area_limit / sizing_leakage_limit never
  // falsely classify an upsizable cell family as drive-starved.
  float max_equiv_area = base_area;
  if (const sta::LibertyCellSeq* equiv = resizer_.equivCells(cell)) {
    for (sta::LibertyCell* cand : *equiv) {
      if (cand == nullptr || resizer_.dontUse(cand)
          || !resizer_.isLinkCell(cand)) {
        continue;
      }
      odb::dbMaster* cm = db_network->staToDb(cand);
      if (cm == nullptr || (resizer_.sizingKeepSite() && cm->getSite() != site)
          || (vt_filter >= 0
              && resizer_.cellVTType(cm).vt_index != vt_filter)) {
        continue;
      }
      max_equiv_area = std::max(max_equiv_area, cellAreaMeters2(cand));
    }
  }
  // Cells whose own equivalence class already has >=1.8x larger drive variants
  // are handled by GateSize; cross-footprint 1-node remap requires a legal
  // >=1.6x (~X2/X4) non-equivalent cell in the target bucket.
  if (max_equiv_area >= 1.8f * base_area) {
    return false;
  }
  const int b_idx = findCatalogBucket(site, vt_filter);
  if (b_idx < 0) {
    return false;
  }
  const std::vector<const sta::LibertyCell*> legal_1node
      = collectLegalOneNodeCells(cell, b_idx, func, in_ports);
  return std::ranges::any_of(legal_1node, [&](const sta::LibertyCell* legal) {
    return cellAreaMeters2(const_cast<sta::LibertyCell*>(legal))
           >= 1.6f * base_area;
  });
}

void PrimitiveCatalog::populateEligibleCells(
    const std::unordered_set<odb::dbSite*>& allowed_sites,
    const bool allow_all_one_node)
{
  eligible_cells_.clear();
  supergate_driver_cells_.clear();
  deep_complex_cells_.clear();
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  std::vector<const sta::LibertyPort*> in_ports;
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      db_network->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyLibrary* lib = lib_iter->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext()) {
      sta::LibertyCell* cell = cell_iter.next();
      if (cell == nullptr || cell->alwaysOn() || cell->isClockCell()
          || resizer_.getBufferUse(cell) == BufferUse::CLOCK
          || guard_.hasLibraryDisabledTiming(cell)) {
        continue;
      }
      odb::dbMaster* master = db_network->staToDb(cell);
      if (master == nullptr || master->getType() != odb::dbMasterType::CORE
          || (!allowed_sites.empty()
              && !allowed_sites.contains(master->getSite()))) {
        continue;
      }
      const sta::LibertyPort* out_port = nullptr;
      const sta::FuncExpr* func = nullptr;
      if (!extractCellFunction(cell, in_ports, out_port, func)) {
        continue;
      }
      const int k = static_cast<int>(in_ports.size());
      if (k < 2 || k > kDecompMaxInputs) {
        continue;
      }
      supergate_driver_cells_.insert(cell);
      const TruthTable256 tt = computeFuncTruthTable(func, in_ports);
      if (k == 2) {
        const uint8_t mask2 = static_cast<uint8_t>(tt.words[0] & 0xFULL);
        const bool is_xor2 = (mask2 == 0x6U || mask2 == 0x9U);
        const bool is_asym2 = (mask2 == 0x2U || mask2 == 0x4U || mask2 == 0xBU
                               || mask2 == 0xDU);
        const int vt_filter = resizer_.sizingKeepVt()
                                  ? resizer_.cellVTType(master).vt_index
                                  : -1;
        const bool starved
            = !resizer_.matchCellFootprint()
              && isCrossFootprintDriveStarved(
                  cell, master->getSite(), vt_filter, func, in_ports);
        if (is_xor2 || starved || (allow_all_one_node && is_asym2)) {
          eligible_cells_.insert(cell);
        }
        if (starved) {
          deep_complex_cells_.insert(cell);
        }
        continue;
      }
      if (k == 3 && isFastThreeInputTwoStack(tt)) {
        continue;
      }
      eligible_cells_.insert(cell);
      if (isDeepComplexTruthTable(tt, k)) {
        deep_complex_cells_.insert(cell);
      }
    }
  }
}

bool PrimitiveCatalog::isEligibleCell(const sta::LibertyCell* cell) const
{
  return cell != nullptr && eligible_cells_.contains(cell);
}

bool PrimitiveCatalog::isDeepComplexCell(const sta::LibertyCell* cell) const
{
  return cell != nullptr && deep_complex_cells_.contains(cell);
}

bool PrimitiveCatalog::extractCellPortsAndFunction(
    const sta::LibertyCell* cell,
    std::vector<sta::LibertyPort*>& in_ports,
    sta::LibertyPort*& out_port,
    const sta::FuncExpr*& func) const
{
  in_ports.clear();
  out_port = nullptr;
  func = nullptr;
  if (cell == nullptr || cell->isSequential() || cell->isMacro()
      || cell->isPad() || cell->isIsolationCell() || cell->isLevelShifter()
      || cell->isClockGate() || cell->alwaysOn() || cell->isClockCell()) {
    return false;
  }
  sta::LibertyCellPortIterator port_iter(cell);
  while (port_iter.hasNext()) {
    sta::LibertyPort* port = port_iter.next();
    if (port->isPwrGnd()) {
      continue;
    }
    if (port->hasMembers()) {
      return false;
    }
    const sta::PortDirection* dir = port->direction();
    if (dir->isOutput()) {
      if (out_port != nullptr || port->tristateEnable() != nullptr) {
        return false;
      }
      func = port->function();
      if (func == nullptr) {
        return false;
      }
      out_port = port;
    } else if (dir->isInput()) {
      in_ports.push_back(port);
    } else {
      return false;
    }
  }
  if (out_port == nullptr || in_ports.empty()
      || static_cast<int>(in_ports.size()) > kDecompMaxInputs
      || !areAllFuncPortsValid(func, in_ports)) {
    return false;
  }
  std::ranges::sort(
      in_ports, {}, [](const sta::LibertyPort* p) { return p->id(); });
  for (const sta::LibertyPort* p : in_ports) {
    if (!func->hasPort(p)) {
      return false;
    }
  }
  std::vector<const sta::LibertyPort*> const_ports(in_ports.begin(),
                                                   in_ports.end());
  const TruthTable256 tt = computeFuncTruthTable(func, const_ports);
  const int k = static_cast<int>(in_ports.size());
  return !ttIsZero(tt) && !(tt == ttOne(k));
}

bool PrimitiveCatalog::extractCellFunction(
    const sta::LibertyCell* cell,
    std::vector<const sta::LibertyPort*>& in_ports,
    const sta::LibertyPort*& out_port,
    const sta::FuncExpr*& func) const
{
  std::vector<sta::LibertyPort*> mut_ports;
  sta::LibertyPort* mut_out = nullptr;
  if (!extractCellPortsAndFunction(cell, mut_ports, mut_out, func)) {
    in_ports.clear();
    out_port = nullptr;
    func = nullptr;
    return false;
  }
  in_ports.assign(mut_ports.begin(), mut_ports.end());
  out_port = mut_out;
  return true;
}

std::optional<PrimCellEntry> PrimitiveCatalog::matchPrimOp(
    const PrimOp op,
    const CatalogCellCandidate& cand) const
{
  const int m = static_cast<int>(cand.in_ports.size());
  if (primOpArity(op) != m) {
    return std::nullopt;
  }
  const sta::MinMax* max_mm = resizer_.maxAnalysisMode();
  float max_cap = 0.0f;
  for (const sta::LibertyPort* p : cand.in_ports) {
    sta::LibertyPort* sp = cand.scene_cell->findLibertyPort(p->name());
    max_cap = std::max(max_cap, maxPortCap(sp != nullptr ? sp : p, max_mm));
  }

  std::vector<int> perm(m);
  std::iota(perm.begin(), perm.end(), 0);
  bool matched = false;
  std::array<sta::LibertyPort*, 4> best_ports{
      nullptr,
      nullptr,
      nullptr,
      nullptr,
  };
  float best_intrinsic = std::numeric_limits<float>::max();
  float best_sum_delay = std::numeric_limits<float>::max();
  float best_rep_rise = std::numeric_limits<float>::max();
  float best_rep_fall = std::numeric_limits<float>::max();
  const bool pair_stack_op = (op == PrimOp::kAoi21 || op == PrimOp::kOai21);

  do {
    std::vector<const sta::LibertyPort*> p_ports(m);
    for (int i = 0; i < m; ++i) {
      p_ports[i] = cand.in_ports[perm[i]];
    }
    if (doesPortPermMatchOp(op, cand.func, p_ports)) {
      const int crit_slot = pair_stack_op ? 1 : (m - 1);
      sta::LibertyPort* sc_in
          = cand.scene_cell->findLibertyPort(p_ports[crit_slot]->name());
      // Probe intrinsic delay at fast 5 ps input slew / 2 fF light load and
      // loaded delay at nominal 6 ps slew / FO3 load (max(1.5 fF, 3 * C_in)).
      float crit_r = 0.0f;
      float crit_f = 0.0f;
      estimatePortRiseFallDelay(cand.scene_cell,
                                sc_in,
                                cand.scene_out,
                                5.0e-12f,
                                2.0e-15f,
                                crit_r,
                                crit_f);
      float rep_r = 0.0f;
      float rep_f = 0.0f;
      estimatePortRiseFallDelay(cand.scene_cell,
                                sc_in,
                                cand.scene_out,
                                6.0e-12f,
                                std::max(1.5e-15f, 3.0f * max_cap),
                                rep_r,
                                rep_f);
      const float sum_d = rep_r + rep_f;
      if (!matched || sum_d < best_sum_delay) {
        matched = true;
        best_intrinsic = 0.5f * (crit_r + crit_f);
        best_sum_delay = sum_d;
        best_rep_rise = rep_r;
        best_rep_fall = rep_f;
        for (int i = 0; i < m; ++i) {
          best_ports[i] = cand.in_ports[perm[i]];
        }
      }
    }
  } while (std::ranges::next_permutation(perm).found);

  if (!matched) {
    return std::nullopt;
  }
  PrimCellEntry entry;
  entry.cell = cand.cell;
  entry.out_port = cand.out_port;
  entry.in_ports = best_ports;
  entry.tt16 = primOpTt16(op, m);
  entry.arity = m;
  entry.area_m2 = cand.area_m2;
  entry.max_in_cap = max_cap;
  entry.intrinsic_delay = best_intrinsic;
  entry.rep_rise_delay = best_rep_rise;
  entry.rep_fall_delay = best_rep_fall;
  entry.rep_delay = std::max(best_rep_rise, best_rep_fall);
  populateEntrySceneViews(entry);
  return entry;
}

void PrimitiveCatalog::registerCellInCatalog(
    sta::LibertyCell* cell,
    const std::unordered_set<odb::dbSite*>& allowed_sites,
    const int min_allowed_row_height)
{
  if (cell == nullptr || cell->alwaysOn() || cell->isClockCell()
      || resizer_.getBufferUse(cell) == BufferUse::CLOCK
      || guard_.hasLibraryDisabledTiming(cell)
      || std::ranges::find(resizer_.clockBuffersList(), cell)
             != resizer_.clockBuffersList().end()) {
    return;
  }
  sta::dbNetwork* db_network = resizer_.dbNetwork();
  odb::dbDatabase* db = resizer_.sta()->db();
  odb::dbMaster* master
      = db != nullptr ? db->findMaster(cell->name().c_str()) : nullptr;
  // Replacements are created by cell name (dbDatabase::findMaster), so look up
  // in the active database first and verify it matches dbNetwork's link.
  if (master == nullptr || db_network->staToDb(cell) != master
      || !isLogicStdCellMaster(master) || master->getSite() == nullptr
      || (!allowed_sites.empty()
          && !allowed_sites.contains(master->getSite()))) {
    return;
  }

  CatalogCellCandidate cand;
  cand.cell = cell;
  cand.site = master->getSite();
  cand.vt_index = resizer_.cellVTType(master).vt_index;
  if (!extractCellPortsAndFunction(
          cell, cand.in_ports, cand.out_port, cand.func)) {
    return;
  }
  const int m = static_cast<int>(cand.in_ports.size());
  if (m < 1 || m > 4
      || !hasMatchingMasterSignalPins(master, cand.in_ports, cand.out_port)) {
    return;
  }
  std::vector<const sta::LibertyPort*> const_in(cand.in_ports.begin(),
                                                cand.in_ports.end());
  const TruthTable256 tt = computeFuncTruthTable(cand.func, const_in);
  cand.tt16 = static_cast<uint16_t>(tt.words[0] & 0xFFFFULL);
  if (!hasCompleteTimingArcsAllScenes(resizer_.sta(),
                                      cell,
                                      cand.in_ports,
                                      cand.tt16,
                                      cand.out_port,
                                      resizer_.maxAnalysisMode())) {
    return;
  }
  cand.area_m2 = cellAreaMeters2(cell);
  const float drive_res = resizer_.cellDriveResistance(cell);
  if (cand.area_m2 <= 0.0f || drive_res <= 0.0f) {
    return;
  }
  const sta::Scene* ref_scene = resizer_.sta()->cmdScene();
  if (ref_scene == nullptr && !resizer_.sta()->scenes().empty()) {
    ref_scene = resizer_.sta()->scenes().front();
  }
  cand.scene_cell
      = sceneCellOrSelf(cell, ref_scene, resizer_.maxAnalysisMode());
  cand.scene_out = cand.scene_cell->findLibertyPort(cand.out_port->name());
  if (cand.scene_out == nullptr) {
    return;
  }

  const bool is_min_row_height
      = min_allowed_row_height == 0
        || std::cmp_equal(master->getHeight(), min_allowed_row_height);
  for (size_t op_i = 0; op_i < static_cast<size_t>(PrimOp::kCount); ++op_i) {
    const PrimOp op = static_cast<PrimOp>(op_i);
    const std::optional<PrimCellEntry> added = matchPrimOp(op, cand);
    if (!added.has_value()) {
      continue;
    }
    buckets_[findOrCreateCatalogBucket(cand.site, -1)].ops[op_i].push_back(
        *added);
    buckets_[findOrCreateCatalogBucket(cand.site, cand.vt_index)]
        .ops[op_i]
        .push_back(*added);
    if (is_min_row_height) {
      buckets_[findOrCreateCatalogBucket(nullptr, -1)].ops[op_i].push_back(
          *added);
      buckets_[findOrCreateCatalogBucket(nullptr, cand.vt_index)]
          .ops[op_i]
          .push_back(*added);
    }
  }
}

void PrimitiveCatalog::pruneCatalogRepresentatives()
{
  for (CatalogBucket& bucket : buckets_) {
    for (std::vector<PrimCellEntry>& entries : bucket.ops) {
      pruneSingleCatalogList(entries);
    }
  }
}

float PrimitiveCatalog::computeCatalogFo4TimeScale() const
{
  sta::dbSta* sta = resizer_.sta();
  const sta::Scene* ref_scene = sta->cmdScene();
  if (ref_scene == nullptr && !sta->scenes().empty()) {
    ref_scene = sta->scenes().front();
  }
  if (ref_scene == nullptr) {
    return 1.0f;
  }
  const size_t s_idx = ref_scene->index();
  const sta::Pvt* pvt
      = resolvePvt(ref_scene, nullptr, resizer_.maxAnalysisMode());
  std::unordered_set<const sta::LibertyCell*> seen;
  std::vector<float> fo4_samples;
  constexpr size_t kInvIdx = static_cast<size_t>(PrimOp::kInv);
  for (const CatalogBucket& bucket : buckets_) {
    for (const PrimCellEntry& entry : bucket.ops[kInvIdx]) {
      if (entry.cell == nullptr || !seen.insert(entry.cell).second
          || s_idx >= entry.scene_views.size()) {
        continue;
      }
      const PrimSceneView& view = entry.scene_views[s_idx];
      const float c_in
          = view.in_caps[0] > 0.0f ? view.in_caps[0] : entry.max_in_cap;
      if (view.cell == nullptr || view.in_ports[0] == nullptr
          || view.out_port == nullptr || c_in <= 0.0f) {
        continue;
      }
      const float load_cap = 4.0f * c_in;
      std::array<float, 2> slew{6.0e-12f, 6.0e-12f};
      float fo4_delay = 0.0f;
      bool ok = true;
      for (int iter = 0; iter < 2; ++iter) {
        std::array<float, 2> out_arr{
            -kDecompArrivalSentinel,
            -kDecompArrivalSentinel,
        };
        std::array<float, 2> out_slew{0.0f, 0.0f};
        bool has_arc = false;
        propagateResolvedPinArcs(view.cell,
                                 view.in_ports[0],
                                 view.out_port,
                                 pvt,
                                 std::array<float, 2>{0.0f, 0.0f},
                                 slew,
                                 load_cap,
                                 out_arr,
                                 out_slew,
                                 has_arc);
        if (!has_arc || out_arr[0] <= 0.0f || out_arr[1] <= 0.0f) {
          ok = false;
          break;
        }
        slew = {
            std::max(1.0e-13f, out_slew[0]),
            std::max(1.0e-13f, out_slew[1]),
        };
        fo4_delay = 0.5f * (out_arr[0] + out_arr[1]);
      }
      if (ok && fo4_delay > 0.0f) {
        fo4_samples.push_back(fo4_delay);
      }
    }
  }
  if (fo4_samples.empty()) {
    return 1.0f;
  }
  const auto q1_it
      = fo4_samples.begin() + static_cast<ptrdiff_t>(fo4_samples.size() / 4);
  std::ranges::nth_element(fo4_samples, q1_it);
  return std::clamp(*q1_it / kRefFo4DelaySec, 1.0f, kMaxFo4TimeScale);
}

void PrimitiveCatalog::collectPortSwappables(
    const GateEvalCtx& ctx,
    sta::LibertyCell* cell,
    const sta::LibertyPort* out_port,
    const float area_m2,
    const float load_cap,
    const std::vector<const sta::LibertyPort*>& ports,
    std::vector<SwappableCellEntry>& dst) const
{
  dst.clear();
  float orig_max_cap = 1.0e-15f;
  for (const sta::LibertyPort* p : ports) {
    const std::array<float, 2> cap_rf
        = sceneCellPortCapRf(cell, p, ctx.scene, ctx.max_mm);
    orig_max_cap = std::max({orig_max_cap, cap_rf[0], cap_rf[1]});
  }
  // Cap single-cell upsizing baseline to realistic GateSize envelopes (2.3x
  // C_in / 2.5x area pre-CTS; 3.5x C_in / 4.5x area post-CTS) so extreme X16
  // variants do not mask valid splits.
  const bool pre_cts_safe = ctx.skew_safe && !ctx.has_propagated_clk;
  const float max_allowed_cap
      = pre_cts_safe ? std::max(2.3f * orig_max_cap, 0.45f * load_cap)
                     : std::max(3.5f * orig_max_cap, 0.65f * load_cap);
  const float max_allowed_area
      = (pre_cts_safe ? 2.5f : 4.5f) * std::max(1.0e-15f, area_m2);
  const bool keep_vt = resizer_.sizingKeepVt();

  sta::dbNetwork* db_network = resizer_.dbNetwork();
  for (sta::LibertyCell* cand : resizer_.getSwappableCells(cell)) {
    if (cand == nullptr || cand == cell || resizer_.dontUse(cand)
        || cand->alwaysOn() || cand->isClockCell()
        || guard_.hasLibraryDisabledTiming(cand)) {
      continue;
    }
    odb::dbMaster* master = db_network->staToDb(cand);
    if (master == nullptr || !isLogicStdCellMaster(master)) {
      continue;
    }
    if (ctx.target_site != nullptr && master->getSite() != ctx.target_site) {
      continue;
    }
    if (keep_vt
        && resizer_.cellVTType(master).vt_index != ctx.target_vt_index) {
      continue;
    }
    const float cand_area = cellAreaMeters2(cand);
    if (cand_area <= 0.0f || cand_area > max_allowed_area) {
      continue;
    }
    sta::LibertyCell* sc = sceneCellOrSelf(cand, ctx.scene, ctx.max_mm);
    float cand_max_cap = 0.0f;
    for (const sta::LibertyPort* p : ports) {
      const sta::LibertyPort* cp = sc->findLibertyPort(p->name());
      if (cp != nullptr) {
        cand_max_cap = std::max(cand_max_cap, maxPortCap(cp, ctx.max_mm));
      }
    }
    if (cand_max_cap > max_allowed_cap) {
      continue;
    }
    dst.push_back(buildCellLimitEntry(cand, out_port, ctx.scene, ctx.max_mm));
  }
}

}  // namespace rsz

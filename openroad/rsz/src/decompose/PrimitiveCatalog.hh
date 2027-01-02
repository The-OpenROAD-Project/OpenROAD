// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DecomposeContext.hh"
#include "DecomposeTypes.hh"
#include "absl/container/flat_hash_map.h"

namespace odb {
class dbSite;
}  // namespace odb

namespace sta {
class FuncExpr;
class Instance;
class LibertyCell;
class LibertyPort;
class MinMax;
class Pin;
class Scene;
}  // namespace sta

namespace rsz {

class DecomposeGuard;
class Resizer;

// Read-only Liberty primitive cell catalog built once per phase on the main
// thread and queried concurrently by planning workers.
class PrimitiveCatalog
{
 public:
  PrimitiveCatalog(Resizer& resizer, const DecomposeGuard& guard);

  void build(bool allow_all_one_node);
  bool isBuilt() const { return built_; }

  float cellAreaMeters2(sta::LibertyCell* cell) const;
  float fo4TimeScale() const { return fo4_time_scale_; }
  float localWireLenM() const { return local_wire_len_m_; }
  double maxLeafShiftM() const { return max_leaf_shift_m_; }
  double maxSupergateDistM() const { return max_supergate_dist_m_; }

  bool isEligibleCell(const sta::LibertyCell* cell) const;
  bool isDeepComplexCell(const sta::LibertyCell* cell) const;
  const std::unordered_set<const sta::LibertyCell*>& eligibleCells() const
  {
    return eligible_cells_;
  }
  const std::unordered_set<const sta::LibertyCell*>& supergateDriverCells()
      const
  {
    return supergate_driver_cells_;
  }

  int resolveVictimBucketIdx(odb::dbSite* site, int vt_index) const;
  const std::vector<PrimCellEntry>& catalogCells(const GateEvalCtx& ctx,
                                                 PrimOp op) const;
  bool hasOp(const GateEvalCtx& ctx, PrimOp op) const;
  static int minAreaEntryIndex(const std::vector<PrimCellEntry>& entries);

  bool extractCellFunction(const sta::LibertyCell* cell,
                           std::vector<const sta::LibertyPort*>& in_ports,
                           const sta::LibertyPort*& out_port,
                           const sta::FuncExpr*& func) const;

  std::vector<float> queryOutputModeMaxFanouts(
      const sta::LibertyCell* cell,
      const sta::LibertyPort* out_port) const;
  float computeNetExternalFanoutLoad(const sta::Pin* out_pin,
                                     const sta::Instance* excl_a,
                                     const sta::Instance* excl_b) const;
  SwappableCellEntry buildCellLimitEntry(sta::LibertyCell* cell,
                                         const sta::LibertyPort* link_out_port,
                                         const sta::Scene* scene,
                                         const sta::MinMax* max_mm) const;
  std::vector<const sta::LibertyCell*> collectLegalOneNodeCells(
      sta::LibertyCell* orig_cell,
      int bucket_idx,
      const sta::FuncExpr* func,
      const std::vector<const sta::LibertyPort*>& in_ports) const;
  // Resize alternatives in ctx for cell: the gate itself or either gate of a
  // supergate, which has input ports, area_m2, and load_cap.
  void collectPortSwappables(const GateEvalCtx& ctx,
                             sta::LibertyCell* cell,
                             const sta::LibertyPort* out_port,
                             float area_m2,
                             float load_cap,
                             const std::vector<const sta::LibertyPort*>& ports,
                             std::vector<SwappableCellEntry>& dst) const;

 private:
  bool extractCellPortsAndFunction(const sta::LibertyCell* cell,
                                   std::vector<sta::LibertyPort*>& in_ports,
                                   sta::LibertyPort*& out_port,
                                   const sta::FuncExpr*& func) const;
  void queryOutputMaxCap(const sta::LibertyPort* link_out_port,
                         const sta::LibertyPort* scene_out_port,
                         const sta::Scene* scene,
                         float& limit,
                         bool& exists) const;
  int findOrCreateCatalogBucket(odb::dbSite* site, int vt_filter);
  int findCatalogBucket(odb::dbSite* site, int vt_filter) const;
  void populateEntrySceneViews(PrimCellEntry& entry) const;
  std::optional<PrimCellEntry> matchPrimOp(
      PrimOp op,
      const CatalogCellCandidate& cand) const;
  void registerCellInCatalog(
      sta::LibertyCell* cell,
      const std::unordered_set<odb::dbSite*>& allowed_sites,
      int min_allowed_row_height);
  void pruneCatalogRepresentatives();
  float computeCatalogFo4TimeScale() const;
  bool isCrossFootprintDriveStarved(
      sta::LibertyCell* cell,
      odb::dbSite* site,
      int vt_filter,
      const sta::FuncExpr* func,
      const std::vector<const sta::LibertyPort*>& in_ports) const;
  void populateEligibleCells(
      const std::unordered_set<odb::dbSite*>& allowed_sites,
      bool allow_all_one_node);

  Resizer& resizer_;
  const DecomposeGuard& guard_;
  bool built_{false};
  std::vector<CatalogBucket> buckets_;
  std::unordered_set<const sta::LibertyCell*> eligible_cells_;
  std::unordered_set<const sta::LibertyCell*> supergate_driver_cells_;
  std::unordered_set<const sta::LibertyCell*> deep_complex_cells_;
  mutable absl::flat_hash_map<std::pair<const sta::LibertyCell*, int>,
                              std::vector<const sta::LibertyCell*>>
      one_node_cell_cache_;
  float local_wire_len_m_{1.60e-6f};
  double max_leaf_shift_m_{0.35e-6};
  double max_supergate_dist_m_{10.0e-6};
  float fo4_time_scale_{1.0f};
};

}  // namespace rsz

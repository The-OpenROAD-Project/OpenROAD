// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "odb/geom.h"
#include "rsz/Resizer.hh"

namespace odb {
class dbBlock;
class dbInst;
class dbMaster;
class dbNet;
class dbSite;
}  // namespace odb

namespace sta {
class Instance;
class LibertyCell;
class LibertyPort;
class MinMax;
class Net;
class Pin;
class Pvt;
class Scene;
class TimingArc;
class Vertex;
}  // namespace sta

namespace rsz {

// Surgical, timing-aware hybrid row-height balancer.
//
// Models exact per-base-site unblocked row capacity and cell demand (including
// multi-row ROWPATTERN cells, fixed cells, macros, blockages, and hard halos)
// on local physical bins. Swaps movable single-row combinational cells only
// out of locally overloaded base-site bins into underloaded base sites,
// ranking candidates by area efficiency, timing impact (setup, hold, fanin
// cumulative load capacitance, and output/fanin slew & cap DRV), and leakage.
// When timing constraints are loaded, each pass verifies full-chip STA and
// touched-net DRV limits and surgically reverts any culprits.
class BalanceRowUsage
{
 public:
  BalanceRowUsage(Resizer& resizer, const BalanceRowUsageOptions& options);

  // Returns total net number of instances whose master changed.
  int run();

 private:
  struct SiteRowWeight
  {
    int base_site_idx = -1;
    double weight = 0.0;  // width_dbu per unit of overlap area (DBU^2)
  };

  struct BinGrid
  {
    int nx = 0;
    int ny = 0;
    int bin_w = 0;
    int bin_h = 0;
    int origin_x = 0;
    int origin_y = 0;
    int num_sites = 0;
    // Flat [bin * num_sites + site_idx], in DBU of equivalent single-row width.
    std::vector<double> supply;
    std::vector<double> demand;
    // Movable 1-row candidate instances grouped by (bin * num_sites +
    // site_idx).
    std::vector<std::vector<odb::dbInst*>> movable_insts;

    int binIndex(int x, int y) const { return (y * nx) + x; }
    int cellIndex(int bin, int site) const { return (bin * num_sites) + site; }
    int numBins() const { return nx * ny; }
    odb::Rect binRect(int x, int y, const odb::Rect& core) const;
    double utilization(int bin, int site) const;
  };

  // Port layout of one LibertyCell so per-instance snapshots use flat indices.
  struct CellPortLayout
  {
    std::vector<std::string> input_names;
    std::vector<std::string> output_names;
    std::vector<float> input_max_caps;
    std::unordered_map<std::string, int> input_index;
    std::unordered_map<std::string, int> output_index;
  };

  struct MatchedArcEntry
  {
    int scene_idx = 0;
    int in_idx = 0;
    int out_idx = 0;
    int in_rf_idx = 0;
    const sta::TimingArc* cur_max_arc = nullptr;
    const sta::TimingArc* cand_max_arc = nullptr;
    const sta::TimingArc* cur_min_arc = nullptr;
    const sta::TimingArc* cand_min_arc = nullptr;
  };

  struct OutDrvLimit
  {
    int scene_idx = 0;
    int out_idx = 0;
    bool tighter_cap_limit = false;
    float cand_cap_limit = 0.0f;
    bool has_slew_limit = false;
    float cand_slew_limit = 0.0f;
  };

  // Precomputed library-only data for a (cur_cell, cand_cell) pair.
  struct CellPairInfo
  {
    bool valid = false;
    odb::dbMaster* cand_master = nullptr;
    double static_score
        = 0.0;  // area_ratio + width_bonus + cap_ratio + leakage
    double untimed_drive_penalty = 0.0;
    std::vector<float> input_cap_deltas;  // indexed by cur_cell input idx
    std::vector<OutDrvLimit> out_limits;
    std::vector<MatchedArcEntry> arcs;
  };

  struct NetState
  {
    const sta::Pin* driver_pin = nullptr;
    float orig_load_cap = 0.0f;
    float cur_load_cap = 0.0f;
    float max_cap_increase = 0.0f;
    float orig_cap_slack = 0.0f;
    float accum_added_cap = 0.0f;
    float slew_margin = 0.0f;  // min(limit - slew) across net pins; INF if none
    float slew_headroom
        = 0.0f;  // min(limit / slew) across net pins; INF if none
    float driver_res = 0.0f;
    float orig_setup_slack = 0.0f;
    float orig_hold_slack = 0.0f;
    float accum_setup_delay = 0.0f;
    float accum_hold_speedup = 0.0f;
    int fanout = 0;
    bool valid = false;
  };

  // Per-instance timing snapshot collected once before evaluating candidates.
  struct InstTimingSnapshot
  {
    const CellPortLayout* layout = nullptr;
    std::vector<odb::dbNet*> input_nets;   // indexed by in_idx
    std::vector<odb::dbNet*> output_nets;  // indexed by out_idx
    std::vector<float> out_slew_margin;    // indexed by out_idx
    // Flat [scene * num_outs + out_idx]
    std::vector<float> load_max;
    std::vector<float> load_min;
    // Flat [(scene * num_ins + in_idx) * 2 + rf]
    std::vector<float> in_slew_max;
    std::vector<float> in_slew_min;
    std::vector<const sta::Pvt*> pvt_max;
    std::vector<const sta::Pvt*> pvt_min;
    float worst_setup_slack = 0.0f;
    float worst_hold_slack = 0.0f;
  };

  struct TimingContract
  {
    float setup_wns = 0.0f;
    float setup_tns = 0.0f;
    float hold_wns = 0.0f;
    float hold_tns = 0.0f;
  };

  struct CandidateEval
  {
    bool legal = false;
    sta::LibertyCell* cand_cell = nullptr;
    const CellPairInfo* pair_info = nullptr;
    double score = 0.0;
    float path_delay_delta = 0.0f;
    float hold_speedup = 0.0f;
  };

  struct PlannedSwap
  {
    odb::dbInst* inst = nullptr;
    odb::dbMaster* orig_master = nullptr;
    odb::dbMaster* new_master = nullptr;
    int from_site = -1;
    int to_site = -1;
    bool reverted = false;
  };

  struct RelaxedParams
  {
    float stage_setup_share = 0.20f;
    float fanin_setup_share = 0.30f;
    float hold_share = 0.35f;
    double trigger_util = 0.85;
  };

  // Initialization helpers.
  bool discoverBaseSites();
  void buildVtLeakageRanking();
  void buildSiteRowWeights();
  void detectTimingMode();
  void buildClockInstSet();
  TimingContract measureTimingContract() const;
  void computeBinDimensions(int& bin_w, int& bin_h) const;

  // Grid construction and incremental demand updates.
  BinGrid buildGrid(int shift_x, int shift_y, bool collect_movables) const;
  void buildSupply(BinGrid& grid) const;
  void addMasterDemand(BinGrid& grid,
                       const odb::Rect& bbox,
                       odb::dbMaster* master,
                       double sign) const;
  void populateDemand(BinGrid& grid, bool collect_movables) const;

  // Eligibility and cached library pair tables.
  bool isMovableCandidate(odb::dbInst* inst, int& base_site_idx) const;
  const CellPortLayout& getCellPortLayout(sta::LibertyCell* cell);
  const std::vector<sta::LibertyCell*>& targetSiteCandidates(
      sta::LibertyCell* cur_cell,
      int target_site_idx);
  const CellPairInfo& getCellPairInfo(sta::LibertyCell* cur_cell,
                                      sta::LibertyCell* cand_cell);

  // Timing evaluation & cumulative net budgeting.
  void computeNetSlewLimits(sta::Net* sta_net,
                            const sta::Pin* driver_pin,
                            float& slew_margin,
                            float& slew_headroom,
                            int& fanout) const;
  NetState& getNetState(odb::dbNet* db_net);
  InstTimingSnapshot collectInstSnapshot(odb::dbInst* inst,
                                         sta::LibertyCell* cur_cell);
  bool evaluateArcDeltas(const InstTimingSnapshot& snap,
                         const CellPairInfo& pair,
                         float& max_delay_delta,
                         float& max_slew_delta,
                         float& max_hold_speedup,
                         bool& breaks_output_drv) const;
  CandidateEval evaluateCandidate(const InstTimingSnapshot& snap,
                                  sta::LibertyCell* cand_cell,
                                  const CellPairInfo& pair,
                                  const RelaxedParams& params);
  bool checkAndReserveFaninBudgets(const InstTimingSnapshot& snap,
                                   const CellPairInfo& pair,
                                   const CandidateEval& eval,
                                   const RelaxedParams& params,
                                   bool commit);

  // Pass execution and post-pass STA/DRV verification & surgical rollback.
  int runPass(int shift_x,
              int shift_y,
              const RelaxedParams& params,
              bool rescue_overflow_only);
  int verifyAndRollbackTiming(std::vector<PlannedSwap>& applied,
                              const TimingContract& contract);
  std::vector<sta::Vertex*> findBrokenEndpoints(
      const TimingContract& now,
      const TimingContract& ref,
      const sta::MinMax* min_max) const;
  void collectPathCulprits(
      sta::Vertex* endpoint,
      const sta::MinMax* min_max,
      const std::unordered_map<const sta::Instance*, size_t>& swap_map,
      const std::vector<PlannedSwap>& applied,
      std::unordered_set<size_t>& culprits) const;
  void collectDrvCulprits(const std::vector<PlannedSwap>& applied,
                          std::unordered_set<size_t>& culprits) const;
  void applyMasterSwaps(const std::vector<PlannedSwap>& swaps,
                        bool use_orig) const;
  void updateTimingAndParasitics() const;

  // Reporting helper.
  void reportSiteSummary(const char* stage, const BinGrid& grid) const;

  Resizer& resizer_;
  BalanceRowUsageOptions options_;
  odb::dbBlock* block_ = nullptr;
  odb::Rect core_;

  std::vector<odb::dbSite*> base_sites_;
  std::unordered_map<odb::dbSite*, int> base_site_index_;
  std::unordered_map<odb::dbSite*, std::vector<SiteRowWeight>>
      site_row_weights_;
  int min_site_width_ = 1;

  // Average leakage per classified VT index (for same-or-higher-VT filtering).
  std::unordered_map<int, double> vt_avg_leakage_;
  // Cache of eligible candidate cells for (cur_cell, target_site_idx).
  std::unordered_map<const sta::LibertyCell*,
                     std::vector<std::vector<sta::LibertyCell*>>>
      cand_cache_;
  std::unordered_map<const sta::LibertyCell*, CellPortLayout> port_layouts_;
  struct CellPairKey
  {
    const sta::LibertyCell* cur;
    const sta::LibertyCell* cand;
    bool operator==(const CellPairKey&) const = default;
  };
  struct CellPairKeyHash
  {
    size_t operator()(const CellPairKey& k) const;
  };
  std::unordered_map<CellPairKey, CellPairInfo, CellPairKeyHash>
      cell_pair_cache_;

  // Timing state.
  bool has_timing_ = false;
  bool has_parasitics_ = false;
  float ref_clock_period_ = 1e-9f;
  std::vector<const sta::Scene*> scenes_;
  TimingContract entry_contract_;
  std::unordered_map<odb::dbNet*, NetState> net_states_;
  // Pre-pass endpoint slacks for TNS-drop culprit localization.
  std::vector<std::pair<const sta::Pin*, float>> pre_pass_setup_endpoints_;
  std::vector<std::pair<const sta::Pin*, float>> pre_pass_hold_endpoints_;
  // Instances on the clock network (cached once per run).
  std::unordered_set<const odb::dbInst*> clock_insts_;
  // Instances reverted for timing/DRV regressions are excluded from later
  // passes.
  std::unordered_set<odb::dbInst*> excluded_insts_;
  // Instances already swapped in an earlier pass (prevent ping-pong).
  std::unordered_set<odb::dbInst*> swapped_insts_;
};

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "DecomposeTypes.hh"
#include "sta/Transition.hh"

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
class Pvt;
class Scene;
}  // namespace sta

namespace rsz {

// Internal planning, catalog, and evaluation context structures shared only
// among the decompose implementation units under src/decompose/.

inline constexpr float kDecompFanoutEpsilon = 1.0e-5f;
// Conservative discount (0.65x) on modeled upstream arrival speedup when input
// pin capacitance decreases so optimism from unmodeled wire shielding is muted.
inline constexpr float kDecompCapReliefDiscount = 0.65f;
// Elmore-to-20/80%-slew conversion factor (~ln(0.8/0.2) = 1.386) relating
// upstream RC arrival shift d_arr to input transition slew shift.
inline constexpr float kDecompSlewPerRcFactor = 1.35f;
// First-order downstream gate delay sensitivity (~0.20 ps delay per 1 ps
// output slew delta) used to penalize slew degradation at the cone root.
inline constexpr float kDecompOutSlewSensitivity = 0.20f;

// A catalog primitive as seen in one scene (max analysis); a null cell
// marks a scene without complete timing arcs.
struct PrimSceneView
{
  sta::LibertyCell* cell{nullptr};
  sta::LibertyPort* out_port{nullptr};
  std::array<sta::LibertyPort*, 4> in_ports{nullptr, nullptr, nullptr, nullptr};
  std::array<float, 4> in_caps{0.0f, 0.0f, 0.0f, 0.0f};
  std::array<std::array<float, 2>, 4> in_caps_rf{};
  std::array<float, 4> in_max_slew{1.0e30f, 1.0e30f, 1.0e30f, 1.0e30f};
  float max_out_cap{0.0f};
  float max_out_slew{0.0f};
  bool has_cap_limit{false};
  bool has_slew_limit{false};
};

// One library cell that implements a PrimOp, with its pins bound to the
// operands and its delay and limit figures for catalog ranking.
struct PrimCellEntry
{
  sta::LibertyCell* cell{nullptr};
  sta::LibertyPort* out_port{nullptr};
  std::array<sta::LibertyPort*, 4> in_ports{nullptr, nullptr, nullptr, nullptr};
  std::vector<PrimSceneView> scene_views;
  std::array<float, 4> in_fanout_loads{0.0f, 0.0f, 0.0f, 0.0f};
  uint16_t tt16{0U};
  int arity{0};
  float area_m2{0.0f};
  float max_in_cap{0.0f};
  float max_out_fanout{1.0e30f};
  std::vector<float> mode_max_out_fanout;
  float intrinsic_delay{0.0f};
  float rep_delay{0.0f};
  float rep_rise_delay{0.0f};
  float rep_fall_delay{0.0f};
};

// A single cell that can replace the victim (or the sink), with its output
// limits.
struct SwappableCellEntry
{
  sta::LibertyCell* cell{nullptr};
  float area_m2{0.0f};
  float max_out_cap{0.0f};
  float max_out_slew{0.0f};
  float max_out_fanout{1.0e30f};
  std::vector<float> mode_max_out_fanout;
  bool has_cap_limit{false};
  bool has_slew_limit{false};
};

// One plan input in the evaluation scene. Arrivals, slews and drive
// resistance may be adjusted by the skew-safe and post-CTS reserves.
struct PinTimingCtx
{
  const sta::LibertyPort* port{nullptr};
  const sta::Pin* pin{nullptr};
  DecompInputBinding binding{};
  uint32_t net_id{0};
  std::array<float, sta::RiseFall::index_count> arrival{0.0f, 0.0f};
  std::array<float, sta::RiseFall::index_count> slew{0.0f, 0.0f};
  std::array<float, sta::RiseFall::index_count> elec_slew{0.0f, 0.0f};
  float max_arrival{0.0f};
  float pin_out_arrival{0.0f};
  float orig_pin_delay{0.0f};
  float best_single_pin_delay{0.0f};
  float orig_cap{0.0f};
  std::array<float, sta::RiseFall::index_count> orig_cap_rf{0.0f, 0.0f};
  std::array<float, sta::RiseFall::index_count> max_cap_increase_rf{1.0e30f,
                                                                    1.0e30f};
  float orig_fanout_load{0.0f};
  float max_fanout_increase{1.0e30f};
  float stretch_wire_cap{0.0f};
  float stretch_wire_res{0.0f};
  float up_drive_res{0.0f};
  float elec_up_drive_res{0.0f};
  float side_slack_margin{0.0f};
  bool has_side_load{false};
  bool is_false_path{false};
};

// One plan input in a secondary scene, for electrical checks only.
struct ScenePinElecCtx
{
  std::array<float, sta::RiseFall::index_count> slew{0.0f, 0.0f};
  std::array<float, sta::RiseFall::index_count> orig_cap_rf{0.0f, 0.0f};
  std::array<float, sta::RiseFall::index_count> max_cap_increase_rf{1.0e30f,
                                                                    1.0e30f};
  float stretch_wire_cap{0.0f};
  float stretch_wire_res{0.0f};
  float up_drive_res{0.0f};
  bool is_false_path{false};
};

// The gate's output and inputs in one secondary scene.
struct SceneElecCtx
{
  size_t scene_idx{0};
  const sta::Pvt* pvt{nullptr};
  float out_load_cap{0.0f};
  float local_wire_cap{0.0f};
  float local_wire_res{0.0f};
  float clock_slew_limit{1.0e30f};
  float max_out_slew_limit{0.0f};
  bool has_out_slew_limit{false};
  std::array<float, sta::RiseFall::index_count> orig_out_slew{0.0f, 0.0f};
  std::vector<ScenePinElecCtx> inputs;
};

// Everything planning needs about one victim (or a victim and its supergate
// sink), captured on the main thread so workers never touch STA.
struct GateEvalCtx
{
  sta::Instance* inst{nullptr};
  sta::Instance* sink_inst{nullptr};
  std::string orig_inst_name;
  std::string sink_inst_name;
  sta::LibertyCell* orig_cell{nullptr};
  sta::LibertyCell* sink_cell{nullptr};
  const sta::LibertyPort* orig_out_port{nullptr};
  const sta::LibertyPort* sink_mid_in_port{nullptr};
  const sta::LibertyPort* sink_out_port{nullptr};
  const sta::Pin* out_pin{nullptr};
  sta::Scene* scene{nullptr};
  size_t scene_idx{0};
  const sta::MinMax* max_mm{nullptr};
  const sta::Pvt* pvt{nullptr};
  odb::dbSite* target_site{nullptr};
  int target_vt_index{0};
  int bucket_idx{-1};
  SwappableCellEntry orig_cell_entry;
  SwappableCellEntry sink_cell_entry;
  std::vector<const sta::LibertyCell*> legal_one_node_cells;
  std::vector<PinTimingCtx> inputs;
  std::vector<SceneElecCtx> other_scenes;
  std::vector<const sta::LibertyPort*> g1_in_ports;
  std::vector<int> g1_var_map;
  std::vector<const sta::LibertyPort*> g2_in_ports;
  std::vector<int> g2_var_map;
  std::vector<SwappableCellEntry> swappable_cells;
  std::vector<SwappableCellEntry> sink_swappable_cells;
  std::array<float, sta::RiseFall::index_count> out_req{0.0f, 0.0f};
  std::array<bool, sta::RiseFall::index_count> out_req_valid{false, false};
  std::array<float, sta::RiseFall::index_count> orig_out_slew{0.0f, 0.0f};
  float out_load_cap{0.0f};
  float out_ext_fanout_load{0.0f};
  float mid_wire_cap{0.0f};
  float clock_slew_limit{1.0e30f};
  float max_out_slew_limit{0.0f};
  bool has_out_slew_limit{false};
  float local_wire_cap{0.0f};
  float local_wire_res{0.0f};
  float wire_cap_per_m{0.0f};
  float wire_res_per_m{0.0f};
  float super_stretch_m{0.0f};
  float orig_area_m2{0.0f};
  float orig_pad_area_m2{0.0f};
  float area_headroom_m2{1.0e30f};
  float local_padded_headroom_m2{1.0e30f};
  float best_single_max_pin_delay{0.0f};
  float orig_worst_slack{0.0f};
  float best_single_cell_slack{0.0f};
  bool skew_safe{false};
  bool has_propagated_clk{false};
  bool is_routed{false};
  bool has_false_path_in{false};
  TruthTable256 orig_tt;

  bool isLegalOneNodeCell(const sta::LibertyCell* cell) const
  {
    return std::ranges::find(legal_one_node_cells, cell)
           != legal_one_node_cells.end();
  }
};

// Catalog cells for one (site, VT) pair.
struct CatalogBucket
{
  odb::dbSite* site{nullptr};
  int vt_filter{-1};
  std::array<std::vector<PrimCellEntry>, static_cast<size_t>(PrimOp::kCount)>
      ops;
};

// A library cell being matched against the PrimOps for the catalog.
struct CatalogCellCandidate
{
  sta::LibertyCell* cell{nullptr};
  sta::LibertyCell* scene_cell{nullptr};
  std::vector<sta::LibertyPort*> in_ports;
  uint16_t tt16{0U};
  sta::LibertyPort* out_port{nullptr};
  sta::LibertyPort* scene_out{nullptr};
  const sta::FuncExpr* func{nullptr};
  odb::dbSite* site{nullptr};
  int vt_index{0};
  float area_m2{0.0f};
};

// Worker-thread input snapshot for one candidate instance.
struct DecompMtInput
{
  GateEvalCtx single_ctx;
  GateEvalCtx super_ctx;
  bool has_single{false};
  bool has_super{false};
};

// Tighten an output slew limit, which may not exist yet, to at most limit.
inline void clampOutSlew(const float limit,
                         float& max_out_slew,
                         bool& has_out_slew)
{
  max_out_slew = has_out_slew ? std::min(max_out_slew, limit) : limit;
  has_out_slew = true;
}

inline void clampOutSlewWithClock(const float clk_limit,
                                  float& max_out_slew,
                                  bool& has_out_slew)
{
  if (clk_limit < 0.5f * kDecompArrivalSentinel) {
    clampOutSlew(clk_limit, max_out_slew, has_out_slew);
  }
}

inline float minModeFanout(const std::vector<float>& mode_limits)
{
  float best = std::numeric_limits<float>::infinity();
  for (const float lim : mode_limits) {
    best = std::min(best, lim);
  }
  return best;
}

inline bool exceedsRootFanoutLimit(const float out_ext_fanout,
                                   const std::vector<float>& cand_mode_limits,
                                   const std::vector<float>& orig_mode_limits)
{
  constexpr float kInf = std::numeric_limits<float>::infinity();
  const size_t n = std::max(cand_mode_limits.size(), orig_mode_limits.size());
  for (size_t m = 0; m < n; ++m) {
    const float cand_lim
        = m < cand_mode_limits.size() ? cand_mode_limits[m] : kInf;
    const float orig_lim
        = m < orig_mode_limits.size() ? orig_mode_limits[m] : kInf;
    if (cand_lim >= 0.5f * kDecompArrivalSentinel
        || out_ext_fanout <= cand_lim + kDecompFanoutEpsilon) {
      continue;
    }
    const bool orig_violated
        = orig_lim < 0.5f * kDecompArrivalSentinel
          && out_ext_fanout > orig_lim + kDecompFanoutEpsilon;
    if (!orig_violated || cand_lim < orig_lim - kDecompFanoutEpsilon) {
      return true;
    }
  }
  return false;
}

inline bool exceedsCapHeadroomRf(const std::array<float, 2>& d_rf,
                                 const std::array<float, 2>& headroom_rf)
{
  return (d_rf[0] > 0.0f && d_rf[0] > headroom_rf[0])
         || (d_rf[1] > 0.0f && d_rf[1] > headroom_rf[1]);
}

inline float maxTimedOutReq(const std::array<float, 2>& out_req,
                            const std::array<bool, 2>& out_req_valid)
{
  float req_max = -kDecompArrivalSentinel;
  for (int rf = 0; rf < 2; ++rf) {
    if (out_req_valid[rf]) {
      req_max = std::max(req_max, out_req[rf]);
    }
  }
  return req_max;
}

inline bool violatesLimits(const bool has_cap_limit,
                           const float max_cap,
                           const bool has_slew_limit,
                           const float max_slew,
                           const float load_cap,
                           const std::array<float, 2>& out_slew)
{
  if (has_cap_limit && max_cap >= 0.0f && load_cap > max_cap) {
    return true;
  }
  if (has_slew_limit && max_slew > 0.0f
      && std::max(out_slew[0], out_slew[1]) > max_slew) {
    return true;
  }
  return false;
}

inline const PrimSceneView* resolveEntrySceneView(const PrimCellEntry& entry,
                                                  const size_t scene_idx)
{
  if (scene_idx < entry.scene_views.size()
      && entry.scene_views[scene_idx].cell != nullptr) {
    return &entry.scene_views[scene_idx];
  }
  return entry.scene_views.empty() ? nullptr : &entry.scene_views.front();
}

inline void accumulateSideLoadPenalty(const bool has_side_load,
                                      const float side_slack_margin,
                                      const float orig_worst_slack,
                                      const float d_arr,
                                      float& crit_side_loss)
{
  if (d_arr <= 0.0f || !has_side_load) {
    return;
  }
  // Multiplicative 1.25x buffer accounts for upstream slew-induced downstream
  // delay amplification on sibling loads sharing the fanin net. Charge only
  // incremental negative-region slack loss beyond the sub-picosecond allowance
  // rather than clamping to pre-existing sibling slack.
  const float sib_delta = 1.25f * d_arr;
  const float sib_post = side_slack_margin - sib_delta;
  const float neg_loss = std::max(
      0.0f, std::min(side_slack_margin, 0.0f) - std::min(sib_post, 0.0f));
  const float allowed_drop = (side_slack_margin < orig_worst_slack - 0.5e-12f)
                                 ? 0.30e-12f
                                 : 0.75e-12f;
  if (neg_loss > allowed_drop) {
    const float weight
        = (sib_post < orig_worst_slack - allowed_drop) ? 3.0f : 1.0f;
    crit_side_loss
        = std::max(crit_side_loss, weight * (neg_loss - allowed_drop));
  }
}

}  // namespace rsz

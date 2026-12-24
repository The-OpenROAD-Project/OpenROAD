// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <vector>

#include "DecomposeContext.hh"
#include "DecomposeTypes.hh"

namespace sta {
class LibertyCell;
class LibertyPort;
}  // namespace sta

namespace rsz {

class PaddedDensityGrid;
class PrimitiveCatalog;
class Resizer;

// Worker-thread-safe timing, sizing, and multi-scene electrical evaluator for
// candidate decomposition plans.
class PlanTimingEvaluator
{
 public:
  PlanTimingEvaluator(Resizer& resizer,
                      const PrimitiveCatalog& catalog,
                      const PaddedDensityGrid& padded_density_grid,
                      const TimingModelConfig& timing_model);

  static void computeSingleCellPinDelays(GateEvalCtx& ctx,
                                         sta::LibertyCell* cell);
  static void computeSupergatePinDelays(GateEvalCtx& sctx,
                                        sta::LibertyCell* g1_cell,
                                        sta::LibertyCell* g2_cell);

  // Evaluate single-cell or supergate resize baseline into ctx; returns false
  // when the gate has no finite timing path.
  bool evaluateBaseline(GateEvalCtx& ctx) const;
  // Size, verify electrical/pin-delay budgets, and select the highest-scoring
  // candidate plan for ctx.
  DecompPlan selectBestPlan(const GateEvalCtx& ctx,
                            std::vector<DecompPlan>& candidates,
                            float min_gain,
                            bool allow_tail_own_gain = false) const;

 private:
  // Primary-scene figures of one sized plan.
  struct PlanTiming
  {
    // Output cone slack, before and after subtracting side_loss.
    float own_cone_slack{0.0f};
    float worst_slack{0.0f};
    // Modeled fanin side-load slack loss.
    float side_loss{0.0f};
    float area_m2{0.0f};
    // Sum of the internal nodes' output arrivals.
    float internal_arr_sum{0.0f};
    // Largest single-node stage delay.
    float max_stage_delay{0.0f};
  };

  bool propagateSingleCellCandidateArcs(const GateEvalCtx& ctx,
                                        sta::LibertyCell* cell,
                                        sta::LibertyCell* scene_cell,
                                        sta::LibertyPort* out_port,
                                        std::array<float, 2>& out_arr,
                                        std::array<float, 2>& out_slew,
                                        float& crit_side_loss) const;
  float evaluateSingleCellSlack(const GateEvalCtx& ctx,
                                const SwappableCellEntry& cand,
                                std::array<float, 2>* out_slew_ret
                                = nullptr) const;
  bool checkSupergateChainLimits(const GateEvalCtx& sctx,
                                 const SwappableCellEntry& g1_entry,
                                 const SwappableCellEntry& g2_entry,
                                 float mid_load,
                                 const std::array<float, 2>& mid_slew,
                                 const std::array<float, 2>& out_slew) const;
  bool propagateSupergateChain(const GateEvalCtx& sctx,
                               const SwappableCellEntry& g1_entry,
                               const SwappableCellEntry& g2_entry,
                               const std::vector<std::array<float, 2>>& sig_arr,
                               const std::vector<std::array<float, 2>>& sig_slw,
                               std::array<float, 2>& out_arr,
                               std::array<float, 2>& out_slew,
                               bool check_limits) const;
  float evaluateSupergatePairSlack(const GateEvalCtx& sctx,
                                   const SwappableCellEntry& g1_entry,
                                   const SwappableCellEntry& g2_entry,
                                   std::array<float, 2>* out_slew_ret
                                   = nullptr) const;
  void evaluateBaselineSingleCell(GateEvalCtx& ctx) const;
  void evaluateBaselineSupergate(GateEvalCtx& ctx) const;

  bool initPlanNodeChoices(const GateEvalCtx& ctx,
                           bool pre_cts_safe,
                           float ref_in_cap,
                           DecompPlan& plan) const;
  bool passesNodeSceneCapLimits(const GateEvalCtx& ctx,
                                const PrimCellEntry& entry,
                                float primary_load_cap,
                                const std::vector<float>& sec_load_caps) const;
  bool accumulatePlanLoads(const GateEvalCtx& ctx,
                           const DecompPlan& plan,
                           size_t scene_idx,
                           float local_wire_cap,
                           float out_load_cap,
                           std::vector<std::array<float, 2>>& ext_in_cap_rf,
                           std::vector<float>& node_load_cap,
                           float* total_area_m2 = nullptr,
                           std::vector<float>* ext_in_fanout = nullptr,
                           std::vector<float>* node_load_fanout
                           = nullptr) const;
  bool passesPlanFanoutLimits(const GateEvalCtx& ctx,
                              const DecompPlan& plan,
                              const std::vector<float>& ext_in_fanout,
                              const std::vector<float>& node_load_fanout) const;
  bool adjustSecondarySceneInputSlews(
      const GateEvalCtx& ctx,
      const SceneElecCtx& sec,
      const std::vector<std::array<float, 2>>& ext_in_cap_rf,
      std::vector<std::array<float, 2>>& sig_slew,
      std::vector<bool>& sig_has_fp) const;
  bool passesSecondarySceneLimits(const GateEvalCtx& ctx,
                                  const DecompPlan& plan) const;
  float requiredPlanSlackGain(const GateEvalCtx& ctx, int n) const;
  bool sizeAndScorePlan(const GateEvalCtx& ctx,
                        float min_gain,
                        DecompPlan& plan,
                        bool allow_tail_own_gain = false) const;
  bool adjustPlanInputTimings(
      const GateEvalCtx& ctx,
      const std::vector<std::array<float, 2>>& ext_in_cap_rf,
      std::vector<std::array<float, 2>>& sig_arr,
      std::vector<std::array<float, 2>>& sig_slew,
      float& crit_side_loss,
      bool include_super_stretch = true,
      std::vector<std::array<float, 2>>* elec_sig_slew = nullptr,
      bool is_cd_sizing = false) const;
  float internalHopWireDelay(const GateEvalCtx& ctx, float load_cap) const;
  bool propagatePlanNodeStage(int node_idx,
                              const DecompPlan& plan,
                              const GateEvalCtx& ctx,
                              const std::vector<float>& node_load_cap,
                              std::vector<bool>& sig_has_fp,
                              std::vector<std::array<float, 2>>& sig_arr,
                              std::vector<std::array<float, 2>>& sig_slew,
                              std::vector<std::array<float, 2>>& elec_sig_slew,
                              float& int_arr_acc,
                              float& peak_stage_d) const;
  // Times plan in the primary scene; false when it breaks a primary-scene
  // limit. The caller checks passesSecondarySceneLimits().
  bool evaluatePlanTiming(const GateEvalCtx& ctx,
                          const DecompPlan& plan,
                          bool is_cd_sizing,
                          PlanTiming& timing) const;
  void propagateSinglePinThroughPlan(const GateEvalCtx& ctx,
                                     const DecompPlan& plan,
                                     const std::vector<float>& node_load_cap,
                                     int src_i,
                                     const std::array<float, 2>& start_arr,
                                     const std::array<float, 2>& start_slew,
                                     std::array<float, 2>& out_arr,
                                     std::array<float, 2>& out_slew) const;
  float computeRealPinOutArrival(const GateEvalCtx& ctx,
                                 const DecompPlan& plan,
                                 const std::vector<float>& node_load_cap,
                                 int src_i,
                                 float new_cap,
                                 float d_cap,
                                 float pure_pin_delay) const;
  bool checkPlanPinDelays(const GateEvalCtx& ctx, const DecompPlan& plan) const;
  bool isPinDelayWithinBudget(const GateEvalCtx& ctx,
                              int cmos_stages,
                              float pure_pin_delay,
                              float single_pin_delay,
                              float pin_out_arr,
                              float max_out_arr,
                              float best_single_out_arr) const;

  Resizer& resizer_;
  const PrimitiveCatalog& catalog_;
  const PaddedDensityGrid& padded_density_grid_;
  const TimingModelConfig& timing_model_;
};

}  // namespace rsz

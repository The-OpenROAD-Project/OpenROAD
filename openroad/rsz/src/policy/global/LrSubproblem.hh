// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <string_view>
#include <unordered_map>
#include <vector>

#include "db_sta/dbSta.hh"
#include "policy/global/ObjectivePower.hh"
#include "rsz/Resizer.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class ArcDelayCalc;
class LibertyCell;
class LibertyPort;
class Scene;
class dbNetwork;
}  // namespace sta

namespace rsz {

class Resizer;

// (width rank x Vth flavor) decomposition of a swappable equivalent-cell group,
// used to restrict each gate's LR subproblem to a +-1 size-step neighborhood
// across all Vth flavors (Mangiras & Dimitrakopoulos, Technologies 2021,
// Sec. 4.3).
struct GridMember
{
  int vth_key = 0;
  float rank_key = 0.0f;
  std::string_view name;
};

struct GridCoord
{
  int flavor = 0;
  int width_rank = 0;
};

std::vector<GridCoord> buildSizeVthGrid(const std::vector<GridMember>& group);
std::vector<int> buildColumnHeights(const std::vector<GridCoord>& coords);
bool withinSizeStep(const std::vector<int>& column_heights,
                    GridCoord cur,
                    GridCoord cand);

// Evaluates the per-gate Lagrangian subproblem over the gate's +-1 width-rank
// neighborhood on the (width rank x Vth) grid, filtered by hard DRC limits,
// Flach's local-negative-slack veto, and (in the power phase) non-increasing
// power.
//
// Threading model: snapshot() runs on the main thread; evaluateSnapshot() is
// worker-safe (reads only GateSnapshot, read-only Liberty data, and a
// per-thread ArcDelayCalc).
class LrSubproblem : public sta::dbStaState
{
 public:
  struct SnapshotInputs
  {
    const float* lambda = nullptr;
    int lambda_size = 0;
    bool include_clock_network = false;
    bool size_registers = false;
    const ObjectivePower* objective_power = nullptr;
    bool power_phase_filter = false;
    float gamma = 1.0f;
    const float* vertex_slack = nullptr;
    int vertex_slack_size = 0;
  };

  struct UpstreamCtx
  {
    const sta::LibertyPort* orig_in_port = nullptr;
    sta::LibertyPort* drv_port = nullptr;
    float load_U_cur = 0.0f;
    float c_in_cur = 0.0f;
    float lambda_U_drv = 0.0f;
    float slack = 0.0f;
    float d_drv_cur = 0.0f;
    bool veto_counts = true;  // False if an earlier input shares the driver.
  };

  struct OutputCtx
  {
    const sta::LibertyPort* port = nullptr;
    float load_cap = 0.0f;
    float lambda_sum = 0.0f;
    float slew_factor = 0.0f;
    float slack = 0.0f;
    float d_cur = 0.0f;
  };

  struct Candidate
  {
    sta::LibertyCell* cell = nullptr;
    float leakage = 0.0f;
  };

  struct GateSnapshot
  {
    sta::Instance* inst = nullptr;
    sta::LibertyCell* cur_cell = nullptr;
    float cur_leakage = 0.0f;
    const sta::Scene* scene = nullptr;
    float gamma = 1.0f;
    float local_slack_orig = 0.0f;
    std::vector<OutputCtx> outputs;
    std::vector<UpstreamCtx> upstream;
    std::vector<Resizer::InputCapBudget> inputs;
    // Non-owning pointer into neighbor_cache_/vt_neighbor_cache_ (+-1 size-step
    // neighbors, excludes cur); stable across unordered_map::emplace.
    const std::vector<Candidate>* candidates = nullptr;
    const ObjectivePower* objective_power = nullptr;
    GatePowerInputs power_inputs;
    bool power_phase_filter = false;
  };

  struct GateDecision
  {
    sta::Instance* inst = nullptr;
    sta::LibertyCell* best_cell = nullptr;  // nullptr -> keep current
    float best_cost = 0.0f;
    float baseline_cost = 0.0f;
    bool best_is_downsize = false;
  };

  explicit LrSubproblem(Resizer* resizer);
  ~LrSubproblem() override = default;

  bool snapshot(sta::Instance* inst,
                const SnapshotInputs& in,
                GateSnapshot& snap);

  GateDecision evaluateSnapshot(const GateSnapshot& snap,
                                float timing_weight,
                                sta::ArcDelayCalc* arc_delay_calc) const;

  float leakageOrArea(sta::LibertyCell* cell) const;

 private:
  void computeLeakageScale();
  bool captureOutputPin(sta::Instance* inst,
                        sta::Pin* pin,
                        const SnapshotInputs& in,
                        const sta::Scene* scene,
                        GateSnapshot& snap) const;
  void captureInputPin(sta::Instance* inst,
                       sta::Pin* pin,
                       const SnapshotInputs& in,
                       const sta::Scene* scene,
                       std::vector<const sta::Pin*>& seen_drivers,
                       GateSnapshot& snap) const;
  const std::vector<Candidate>& cachedNeighbors(sta::LibertyCell* cur_cell,
                                                float cur_leakage,
                                                bool fixed);

  // Evaluates the Lagrangian cost of `cell`; when `check_veto` is true, also
  // checks Flach's local-negative-slack veto in the same pass and returns +inf
  // on rejection.
  float evaluateCell(const GateSnapshot& snap,
                     sta::LibertyCell* cell,
                     float cell_power,
                     float timing_weight,
                     sta::ArcDelayCalc* arc_delay_calc,
                     bool check_veto) const;

  bool candidateDrcOkSnapshot(const GateSnapshot& snap,
                              sta::LibertyCell* replacement) const;

  Resizer* resizer_ = nullptr;
  sta::dbNetwork* db_network_ = nullptr;
  float area_to_leakage_scale_ = 0.0f;
  std::unordered_map<sta::LibertyCell*, std::vector<Candidate>> neighbor_cache_;
  std::unordered_map<sta::LibertyCell*, std::vector<Candidate>>
      vt_neighbor_cache_;
  const sta::MinMax* max_ = sta::MinMax::max();
};

}  // namespace rsz

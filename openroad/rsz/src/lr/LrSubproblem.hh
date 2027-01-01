// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ObjectivePower.hh"
#include "boost/container/small_vector.hpp"
#include "db_sta/dbSta.hh"
#include "rsz/Resizer.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class ArcDelayCalc;
class LibertyCell;
class LibertyPort;
class Pvt;
class Scene;
class Vertex;
class dbNetwork;
}  // namespace sta

namespace rsz {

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
// Threading model: beginSweep(), snapshot(), and invalidateMovedInstances() run
// on the main thread; evaluateSnapshot() is worker-safe (reads only
// GateSnapshot, read-only Liberty/pre-warmed caches, and a per-thread
// ArcDelayCalc on fallback).
class LrSubproblem : public sta::dbStaState
{
 public:
  struct NeighborPack;

  // Exact 1D load-capacitance delay slice of all non-check timing arcs into a
  // Liberty output port at fixed Resizer target input slews.
  struct PortDelayModel
  {
    struct ArcGroup
    {
      std::vector<float> cap_axis;
      int num_arcs = 0;
      // Transposed [cap_axis.size() * num_arcs] so segment endpoints k and k+1
      // are contiguous in L1 cache.
      std::vector<float> delays;
    };

    bool valid = false;
    float const_max = -std::numeric_limits<float>::infinity();
    boost::container::small_vector<ArcGroup, 1> groups;

    float eval(float load_cap) const;
  };

  struct Candidate
  {
    sta::LibertyCell* cell = nullptr;
    float leakage = 0.0f;
  };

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
    bool use_sweep_cache = false;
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
    int in_port_idx = -1;
    const PortDelayModel* drv_delay_model = nullptr;
  };

  struct OutputCtx
  {
    const sta::LibertyPort* port = nullptr;
    float load_cap = 0.0f;
    float lambda_sum = 0.0f;
    float slew_factor = 0.0f;
    float slack = 0.0f;
    float d_cur = 0.0f;
    int out_port_idx = -1;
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
    boost::container::small_vector<int, 8> input_port_indices;
    // Non-owning pointers into neighbor_cache_/vt_neighbor_cache_ (+-1
    // size-step neighbors, excludes cur); stable across unordered_map::emplace.
    const std::vector<Candidate>* candidates = nullptr;
    const NeighborPack* neighbor_pack = nullptr;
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
  ~LrSubproblem() override;

  // Main-thread sweep cache lifecycle (deduplicates O(fanout^2) driver walks).
  void beginSweep();
  void invalidateMovedInstances(const std::vector<sta::Instance*>& moved);

  bool snapshot(sta::Instance* inst,
                const SnapshotInputs& in,
                GateSnapshot& snap);

  GateDecision evaluateSnapshot(const GateSnapshot& snap,
                                float timing_weight,
                                sta::ArcDelayCalc* arc_delay_calc) const;

  float leakageOrArea(sta::LibertyCell* cell) const;

  // Main-thread fast gate delay using cached 1D NLDM slices with exact
  // fallback to Resizer::gateDelay.
  float fastGateDelay(const sta::LibertyPort* drvr_port,
                      float load_cap,
                      const sta::Scene* scene);

  // Exposed for unit testing of 1D delay slice classification and evaluation.
  const PortDelayModel* getPortDelayModel(const sta::LibertyPort* port,
                                          const sta::Scene* scene);

 private:
  struct DelayCacheKey
  {
    const sta::Scene* scene = nullptr;
    std::string dcalc_name;
    bool pocv_enabled = false;
    const sta::Pvt* pvt = nullptr;
    std::optional<float> slew_rise;
    std::optional<float> slew_fall;

    bool operator==(const DelayCacheKey&) const = default;
  };

  struct DriverEntry
  {
    bool load_valid = false;
    bool max_cap_valid = false;
    uint32_t lambda_epoch = 0;
    const sta::LibertyPort* cached_port = nullptr;
    const PortDelayModel* cached_delay_model = nullptr;
    float load_cap = 0.0f;
    float max_cap_increase = std::numeric_limits<float>::infinity();
    float d_drv_cur = 0.0f;
    float lambda_sum = 0.0f;
  };

  struct SweepCache
  {
    uint32_t sweep_epoch = 1;
    bool slews_ready = false;
    std::vector<DriverEntry> drivers;
  };

  struct FastCandView;
  struct LiveCandView;

  void computeLeakageScale();
  DelayCacheKey currentDelayCacheKey(const sta::Scene* scene) const;
  void ensureDelayCacheValid(const sta::Scene* scene);
  PortDelayModel buildPortDelayModel(const sta::LibertyPort* port,
                                     const sta::Scene* scene) const;
  float evalDelayModel(const PortDelayModel* model,
                       const sta::LibertyPort* port,
                       float load_cap,
                       const sta::Scene* scene,
                       sta::ArcDelayCalc* arc_delay_calc) const;
  DriverEntry& sweepCacheEntry(sta::Vertex* drvr_v);
  DriverEntry driverInfo(sta::Instance* drvr_inst,
                         const sta::Pin* drvr_pin,
                         sta::Vertex* drvr_v,
                         const sta::LibertyPort* drvr_port,
                         const PortDelayModel* known_model,
                         const SnapshotInputs& in,
                         const sta::Scene* scene);
  float cachedMaxCapIncrease(const sta::Pin* driver_pin, bool use_sweep_cache);
  bool captureOutputPin(sta::Instance* inst,
                        sta::Pin* pin,
                        const SnapshotInputs& in,
                        const sta::Scene* scene,
                        const NeighborPack& pack,
                        GateSnapshot& snap);
  void captureInputPin(sta::Instance* inst,
                       sta::Pin* pin,
                       const SnapshotInputs& in,
                       const sta::Scene* scene,
                       const NeighborPack& pack,
                       GateSnapshot& snap);
  const NeighborPack& cachedNeighborPack(sta::LibertyCell* cur_cell,
                                         float cur_leakage,
                                         bool fixed,
                                         const sta::Scene* scene);

  template <typename View>
  bool candidateDrcOk(const GateSnapshot& snap, const View& view) const;

  template <typename View>
  float evaluateCandidate(const GateSnapshot& snap,
                          const View& view,
                          float cell_power,
                          float timing_weight,
                          sta::ArcDelayCalc* arc_delay_calc) const;

  float computeBaselineCost(const GateSnapshot& snap,
                            float cur_power,
                            float timing_weight,
                            sta::ArcDelayCalc* arc_delay_calc,
                            bool fast_pack) const;

  Resizer* resizer_ = nullptr;
  sta::dbNetwork* db_network_ = nullptr;
  float area_to_leakage_scale_ = 0.0f;
  DelayCacheKey cache_key_;
  std::unordered_map<const sta::LibertyPort*, PortDelayModel> port_delay_cache_;
  std::unordered_map<sta::LibertyCell*, std::unique_ptr<NeighborPack>>
      neighbor_cache_;
  std::unordered_map<sta::LibertyCell*, std::unique_ptr<NeighborPack>>
      vt_neighbor_cache_;
  SweepCache sweep_cache_;
  std::vector<const sta::Pin*> seen_drivers_scratch_;
  const sta::MinMax* max_ = sta::MinMax::max();
};

}  // namespace rsz

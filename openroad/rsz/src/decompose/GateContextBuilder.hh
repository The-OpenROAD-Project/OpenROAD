// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "DecomposeContext.hh"
#include "DecomposeTypes.hh"
#include "odb/geom.h"
#include "sta/Transition.hh"

namespace odb {
class dbInst;
}  // namespace odb

namespace sta {
class Instance;
class LibertyCell;
class LibertyPort;
class MinMax;
class Net;
class Pin;
class Scene;
class Vertex;
}  // namespace sta

namespace rsz {

class DecomposeGuard;
class PaddedDensityGrid;
class PrimitiveCatalog;
class Resizer;

// Main-thread STA/OpenDB snapshot builder for logic decomposition.
// Captures immutable GateEvalCtx / DecompMtInput snapshots and maintains the
// per-batch upstream-net cache so planning workers never touch live STA.
class GateContextBuilder
{
 public:
  GateContextBuilder(Resizer& resizer,
                     const DecomposeGuard& guard,
                     const PrimitiveCatalog& catalog,
                     PaddedDensityGrid& padded_density_grid,
                     const TimingModelConfig& timing_model);

  void setBatchUpstreamCacheEnabled(bool enabled) const;
  void clearUpstreamCache() const
  {
    // Called on every netlist edit, and clear() rewrites all the buckets even
    // of an empty map.
    if (!upstream_net_cache_.empty()) {
      upstream_net_cache_.clear();
    }
  }

  std::shared_ptr<const DecompMtInput> prepareInstance(
      sta::Instance* inst,
      bool skew_safe,
      bool allow_supergate,
      bool propagated_clk,
      bool supergate_skew_safe) const;

 private:
  // Another load instance on a fanin net and its slack.
  struct SiblingInstSlack
  {
    const sta::Instance* inst{nullptr};
    float slack{1.0e-9f};
  };

  // Per (net, scene) facts about a fanin net's driver and other loads, shared
  // by the inputs of one batch.
  struct CachedUpstreamNetScene
  {
    bool has_driver{false};
    odb::Point drvr_loc{0, 0};
    float base_drive_res{0.0f};
    std::array<float, sta::RiseFall::index_count> max_cap_increase_rf{1.0e30f,
                                                                      1.0e30f};
    float max_fanout_increase{1.0e30f};
    bool siblings_ready{false};
    int num_siblings{0};
    std::array<SiblingInstSlack, 3> top_siblings{};
  };

  void populateLocalPaddedHeadroom(odb::dbInst* db_anchor,
                                   odb::dbInst* db_secondary,
                                   GateEvalCtx& ctx) const;
  void clampOutSlewWithConnectedLoads(const sta::Pin* out_pin,
                                      const sta::Scene* scene,
                                      const sta::MinMax* max_mm,
                                      float& max_out_slew,
                                      bool& has_out_slew) const;
  bool populateSingleInputPinCtx(int idx,
                                 const sta::LibertyPort* port,
                                 sta::LibertyCell* orig_sc,
                                 GateEvalCtx& ctx) const;
  void populateInputPinArcBaseline(sta::LibertyCell* orig_sc,
                                   float req_max,
                                   PinTimingCtx& pctx,
                                   GateEvalCtx& ctx) const;
  bool populateInputTimings(
      const std::vector<const sta::LibertyPort*>& in_ports,
      GateEvalCtx& ctx) const;
  bool normalizeFalsePathInputs(GateEvalCtx& ctx) const;
  bool initGateEvalOutputCtx(odb::dbInst* db_anchor,
                             odb::dbInst* db_secondary,
                             const sta::Pin* out_pin,
                             sta::Vertex* out_v,
                             sta::Scene* scene,
                             const sta::MinMax* max_mm,
                             bool skew_safe,
                             bool propagated_clk,
                             GateEvalCtx& ctx) const;
  bool buildGateEvalCtx(sta::Instance* inst,
                        bool skew_safe,
                        bool propagated_clk,
                        GateEvalCtx& ctx) const;
  int addSupergateExtPort(sta::Instance* owner,
                          const sta::LibertyPort* port,
                          bool from_sink,
                          const sta::Net* mid_net,
                          const sta::Net* out_net,
                          GateEvalCtx& sctx) const;
  bool collectSupergateUnionInputs(sta::Instance* g1_inst,
                                   sta::Instance* g2_inst,
                                   const sta::Net* mid_net,
                                   const sta::Net* out_net,
                                   GateEvalCtx& sctx) const;
  bool validateSupergatePair(sta::Instance* g1_inst,
                             const sta::Pin*& g1_out_pin,
                             const sta::Pin*& sink_mid_pin,
                             GateEvalCtx& sctx) const;
  bool buildSupergateEvalCtx(sta::Instance* g1_inst,
                             bool skew_safe,
                             bool propagated_clk,
                             GateEvalCtx& sctx) const;
  bool populateSupergateBaseline(GateEvalCtx& sctx) const;
  std::array<float, 2> computeSecondarySceneOrigCapRf(const GateEvalCtx& ctx,
                                                      const sta::Scene* sc,
                                                      int input_idx) const;
  const CachedUpstreamNetScene& queryCachedUpstreamNetScene(
      const sta::Net* net,
      uint32_t net_id,
      sta::Scene* sc,
      bool compute_siblings,
      CachedUpstreamNetScene& scratch) const;
  // Drive resistance seen by load_pin: the driver plus the shielded
  // point-to-point wire, or a default without a driver.
  float upstreamDriveRes(const CachedUpstreamNetScene& cached,
                         const sta::Pin* load_pin,
                         float wire_res_per_m) const;
  void populateUpstreamPinContext(const sta::Net* net,
                                  uint32_t net_id,
                                  const sta::Pin* self_pin,
                                  const sta::Instance* partner_inst,
                                  sta::Scene* sc,
                                  float wire_res_per_m,
                                  PinTimingCtx& pctx) const;
  void populateSecondarySceneInput(const GateEvalCtx& ctx,
                                   sta::Scene* sc,
                                   double wr,
                                   double wc,
                                   int input_idx,
                                   ScenePinElecCtx& sinp) const;
  void populateSecondaryScenes(GateEvalCtx& ctx) const;
  void populateWireSignalRc(GateEvalCtx& ctx) const;

  Resizer& resizer_;
  const DecomposeGuard& guard_;
  const PrimitiveCatalog& catalog_;
  PaddedDensityGrid& padded_density_grid_;
  const TimingModelConfig& timing_model_;
  mutable bool batch_upstream_cache_enabled_{false};
  mutable std::unordered_map<uint64_t, CachedUpstreamNetScene>
      upstream_net_cache_;
};

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "LogicDecomposer.hh"

#include <memory>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DecomposeContext.hh"
#include "DecomposeGuard.hh"
#include "DecomposeTypes.hh"
#include "ElectricalLimits.hh"
#include "GateContextBuilder.hh"
#include "PaddedDensityGrid.hh"
#include "PlanMaterializer.hh"
#include "PlanSynthesizer.hh"
#include "PlanTimingEvaluator.hh"
#include "PrimitiveCatalog.hh"
#include "db_sta/dbNetwork.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "rsz/Resizer.hh"
#include "utl/Logger.h"

namespace rsz {

namespace {

using utl::RSZ;

// Extra margin (1.5 ps) required for a 2-gate supergate replacement to beat a
// single-gate decomposition because supergates remove a shared net and touch 2
// instances.
constexpr float kSupergateExtraGainSec = 1.5e-12f;

}  // namespace

struct LogicDecomposer::Impl
{
  class InstDestroyObserver : public odb::dbBlockCallBackObj
  {
   public:
    explicit InstDestroyObserver(Impl& owner) : owner_(owner) {}

    void inDbInstCreate(odb::dbInst*) override
    {
      owner_.context_builder.clearUpstreamCache();
      owner_.padded_density_grid.invalidateInstances();
    }
    void inDbInstDestroy(odb::dbInst* inst) override
    {
      owner_.context_builder.clearUpstreamCache();
      owner_.padded_density_grid.invalidateInstances();
      if (inst != nullptr) {
        owner_.guard.eraseDecomposedInst(inst->getId());
      }
    }
    void inDbInstSwapMasterAfter(odb::dbInst*) override
    {
      owner_.context_builder.clearUpstreamCache();
      owner_.padded_density_grid.invalidateInstances();
    }
    void inDbPostMoveInst(odb::dbInst*) override
    {
      owner_.context_builder.clearUpstreamCache();
      owner_.padded_density_grid.invalidateInstances();
    }
    void inDbITermPostConnect(odb::dbITerm*) override
    {
      owner_.context_builder.clearUpstreamCache();
    }
    void inDbITermPostDisconnect(odb::dbITerm*, odb::dbNet*) override
    {
      owner_.context_builder.clearUpstreamCache();
    }
    void inDbBlockageCreate(odb::dbBlockage*) override
    {
      owner_.guard.invalidateProtectedOdb();
      owner_.padded_density_grid.invalidateRows();
    }
    void inDbBlockageDestroy(odb::dbBlockage*) override
    {
      owner_.guard.invalidateProtectedOdb();
      owner_.padded_density_grid.invalidateRows();
    }
    void inDbObstructionCreate(odb::dbObstruction*) override
    {
      owner_.guard.invalidateProtectedOdb();
    }
    void inDbObstructionDestroy(odb::dbObstruction*) override
    {
      owner_.guard.invalidateProtectedOdb();
    }

   private:
    Impl& owner_;
  };

  explicit Impl(Resizer& r)
      : resizer(r),
        guard(r),
        catalog(r, guard),
        synthesizer(catalog),
        evaluator(r, catalog, padded_density_grid, timing_model),
        context_builder(r, guard, catalog, padded_density_grid, timing_model),
        materializer(r, catalog, guard, padded_density_grid, timing_model),
        inst_observer(*this)
  {
  }

  ~Impl() { inst_observer.removeOwner(); }

  void bindBlockObserver(odb::dbBlock* block)
  {
    if (observed_block == block) {
      return;
    }
    inst_observer.removeOwner();
    observed_block = block;
    guard.resetForBlock();
    padded_density_grid.invalidateRows();
    if (block != nullptr) {
      inst_observer.addOwner(block);
    }
  }

  bool isTargetWithCellIn(
      sta::Instance* inst,
      const std::unordered_set<const sta::LibertyCell*>& cells) const
  {
    const sta::LibertyCell* cell = resizer.dbNetwork()->libertyCell(inst);
    return !resizer.overMaxArea()
           && LogicDecomposer::unsupportedParasitics(resizer)
                  == LogicDecomposer::UnsupportedParasitics::kNone
           && cell != nullptr && cells.contains(cell)
           && guard.isDecomposableInstance(inst);
  }

  DecompPlan planFromCtx(GateEvalCtx& ctx,
                         const float min_gain,
                         const bool allow_tail_own_gain) const
  {
    if (!evaluator.evaluateBaseline(ctx)) {
      return DecompPlan{};
    }
    std::vector<DecompPlan> candidates;
    candidates.reserve(64);
    synthesizer.collectCandidatePlans(ctx, candidates);
    if (candidates.empty()) {
      return DecompPlan{};
    }
    return evaluator.selectBestPlan(
        ctx, candidates, min_gain, allow_tail_own_gain);
  }

  Resizer& resizer;
  DecomposeGuard guard;
  PrimitiveCatalog catalog;
  mutable PaddedDensityGrid padded_density_grid;
  TimingModelConfig timing_model{};
  PlanSynthesizer synthesizer;
  PlanTimingEvaluator evaluator;
  GateContextBuilder context_builder;
  PlanMaterializer materializer;
  InstDestroyObserver inst_observer;
  odb::dbBlock* observed_block{nullptr};
  bool phase_has_propagated_clock{false};
  bool phase_clock_cached{false};
};

LogicDecomposer::LogicDecomposer(Resizer& resizer)
    : impl_(std::make_unique<Impl>(resizer))
{
}

LogicDecomposer::~LogicDecomposer() = default;

void LogicDecomposer::prepareForPhase()
{
  impl_->bindBlockObserver(impl_->resizer.dbNetwork()->block());
  impl_->catalog.build(impl_->timing_model.allow_all_one_node);
  impl_->guard.refreshCaches();
  impl_->guard.ensureStaCheckPreambles();
  impl_->context_builder.clearUpstreamCache();
  impl_->padded_density_grid.invalidateRows();
  impl_->phase_has_propagated_clock
      = hasPropagatedClockInSta(impl_->resizer.sta());
  impl_->phase_clock_cached = true;
}

void LogicDecomposer::setBatchUpstreamCacheEnabled(const bool enabled) const
{
  impl_->context_builder.setBatchUpstreamCacheEnabled(enabled);
}

LogicDecomposer::UnsupportedParasitics LogicDecomposer::unsupportedParasitics(
    const Resizer& resizer)
{
  est::EstimateParasitics* parasitics = resizer.estimateParasitics();
  if (parasitics == nullptr) {
    return UnsupportedParasitics::kNone;
  }
  if (parasitics->getParasiticsSrc() == est::ParasiticsSrc::kDetailedRouting) {
    return UnsupportedParasitics::kDetailedRouting;
  }
  if (parasitics->spefWasRead()) {
    return UnsupportedParasitics::kSpef;
  }
  return UnsupportedParasitics::kNone;
}

bool LogicDecomposer::warnIfUnsupportedMoveParasitics(const Resizer& resizer)
{
  switch (unsupportedParasitics(resizer)) {
    case UnsupportedParasitics::kDetailedRouting:
      resizer.logger()->warn(
          RSZ,
          113,
          "Skipping decompose move under detailed-routing parasitics.");
      return true;
    case UnsupportedParasitics::kSpef:
      resizer.logger()->warn(RSZ,
                             115,
                             "Skipping decompose move: decomposition does not "
                             "support parasitics read from SPEF.");
      return true;
    case UnsupportedParasitics::kNone:
      return false;
  }
  return false;
}

bool LogicDecomposer::prepareForMovePhase()
{
  if (warnIfUnsupportedMoveParasitics(impl_->resizer)) {
    return false;
  }
  prepareForPhase();
  return true;
}

bool LogicDecomposer::isMoveTarget(sta::Instance* inst) const
{
  return impl_->isTargetWithCellIn(inst, impl_->catalog.eligibleCells());
}

bool LogicDecomposer::isSupergateDriverTarget(sta::Instance* inst) const
{
  return impl_->isTargetWithCellIn(inst, impl_->catalog.supergateDriverCells());
}

bool LogicDecomposer::phaseHasPropagatedClock() const
{
  return impl_->phase_clock_cached
             ? impl_->phase_has_propagated_clock
             : hasPropagatedClockInSta(impl_->resizer.sta());
}

bool LogicDecomposer::isDecomposableInstance(sta::Instance* inst) const
{
  return impl_->guard.isDecomposableInstance(inst);
}

bool LogicDecomposer::isEligibleCell(const sta::LibertyCell* cell) const
{
  return impl_->catalog.isEligibleCell(cell);
}

void LogicDecomposer::setTimingModelConfig(const TimingModelConfig& config)
{
  impl_->timing_model = config;
}

float LogicDecomposer::fo4TimeScale() const
{
  return impl_->catalog.fo4TimeScale();
}

std::shared_ptr<const DecompMtInput> LogicDecomposer::prepareInstance(
    sta::Instance* inst,
    const bool skew_safe,
    const bool allow_supergate,
    const std::optional<bool> propagated_clk,
    const bool supergate_skew_safe) const
{
  const bool prop_clk = propagated_clk.has_value()
                            ? *propagated_clk
                            : hasPropagatedClockInSta(impl_->resizer.sta());
  return impl_->context_builder.prepareInstance(
      inst, skew_safe, allow_supergate, prop_clk, supergate_skew_safe);
}

DecompPlan LogicDecomposer::planPrepared(const DecompMtInput& input,
                                         const float min_gain,
                                         const bool allow_tail_own_gain) const
{
  DecompPlan best_plan;
  if (input.has_single) {
    GateEvalCtx ctx = input.single_ctx;
    best_plan = impl_->planFromCtx(ctx, min_gain, allow_tail_own_gain);
  }
  if (input.has_super) {
    GateEvalCtx sctx = input.super_ctx;
    DecompPlan super_plan
        = impl_->planFromCtx(sctx, min_gain, allow_tail_own_gain);
    if (super_plan.valid()) {
      bool take_super = false;
      if (!best_plan.valid()) {
        take_super = true;
      } else if (best_plan.side_loss_rejected
                 != super_plan.side_loss_rejected) {
        take_super = !super_plan.side_loss_rejected;
      } else {
        take_super = super_plan.rankedSlackGain()
                     > best_plan.rankedSlackGain()
                           + kSupergateExtraGainSec * fo4TimeScale();
      }
      if (take_super) {
        best_plan = std::move(super_plan);
      }
    }
  }
  return best_plan;
}

DecompPlan LogicDecomposer::planInstance(
    sta::Instance* inst,
    const float min_gain,
    const bool skew_safe,
    const bool allow_supergate,
    const std::optional<bool> propagated_clk) const
{
  std::shared_ptr<const DecompMtInput> input
      = prepareInstance(inst, skew_safe, allow_supergate, propagated_clk);
  if (input == nullptr) {
    return DecompPlan{};
  }
  return planPrepared(*input, min_gain);
}

bool LogicDecomposer::applyPlan(const DecompPlan& plan,
                                std::vector<sta::Instance*>& created_insts,
                                const bool check_live_max_cap)
{
  return impl_->materializer.applyPlan(plan, created_insts, check_live_max_cap);
}

}  // namespace rsz

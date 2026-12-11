// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"
#include "move/MoveScorer.hh"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class Instance;
class LibertyCell;
class Pin;
}  // namespace sta

namespace rsz {

// Domain-neutral, MT-safe cell-replacement candidate (replaceCell).
//
// Owns ONLY the physical transform (apply, impact, guardedSidePins) and
// proposal identity.  All candidate filtering and objective scoring live in
// policy/ (via CellSwapStrategy and MoveScorer).
class CellSwapCandidate : public MoveCandidate
{
 public:
  CellSwapCandidate(Resizer& resizer,
                    const Target& target,
                    sta::Instance* inst,
                    sta::LibertyCell* replacement,
                    MoveType move_type,
                    float cost_divisor);

  // === MoveCandidate API ====================================================
  Estimate accept(const MoveScorer& scorer) const override
  {
    return scorer.score(*this);
  }
  MoveResult apply() override;
  MoveImpact impact() const override;
  // Side pins whose slack a cell swap can perturb: the other loads of the
  // cell's input nets and, for a flip-flop, its own data inputs and outputs.
  std::vector<const sta::Pin*> guardedSidePins() const override;
  std::vector<std::pair<const sta::Pin*, float>> guardedSidePinSlacks()
      const override;
  MoveType type() const override { return move_type_; }

  sta::Instance* inst() const { return inst_; }
  sta::LibertyCell* currentCell() const { return current_cell_; }
  sta::LibertyCell* candidateCell() const { return replacement_; }
  // Relative cell cost of the replacement among the target's options, at least
  // 1 (relativeCellCosts()).
  float costDivisor() const { return cost_divisor_; }

 protected:
  sta::Instance* inst_{nullptr};
  sta::LibertyCell* current_cell_{nullptr};
  sta::LibertyCell* replacement_{nullptr};

 private:
  const char* logTag() const;

  MoveType move_type_{MoveType::kVtSwap};
  const float cost_divisor_;
};

class CellSwapGenerator;

// Policy-injected filter and scoring strategy for CellSwapGenerator.
//
// Separates WHAT (domain candidate filter and objective scoring, owned by
// policy/) from HOW (netlist replaceCell, fanin input-cap headroom screening,
// and conflict/side-pin accounting, owned by move/CellSwap).
class CellSwapStrategy
{
 public:
  // Replacement cells enumerated for one target before fanin max-cap
  // screening.  When cost_ratios is non-empty (matching cells.size()),
  // CellSwapGenerator converts the fitting options' ratios into score divisors
  // via relativeCellCosts(); otherwise each option gets cost_divisor = 1.0f.
  struct CandidateOptions
  {
    std::vector<sta::LibertyCell*> cells;
    std::vector<float> cost_ratios;
  };

  virtual ~CellSwapStrategy() = default;

  virtual MoveType moveType() const = 0;
  virtual TargetViewMask requiredViews() const { return kPathDriverView; }
  // Main-thread applicability filter after MoveGenerator::isApplicable().
  virtual bool isApplicable(const CellSwapGenerator& generator,
                            const Target& target) const = 0;
  // Main-thread per-target input prep (called after prepareInputCapBudgets).
  virtual void prepareInputs(const CellSwapGenerator& generator,
                             Target& target) const
  {
  }
  // Worker-safe: enumerate eligible replacement cells before max-cap checks.
  virtual CandidateOptions enumerate(const CellSwapGenerator& generator,
                                     const Target& target) const = 0;
  // Worker-safe: construct the scored MoveCandidate for one fitting cell.
  // May return nullptr to skip a cell after domain-specific screening.
  virtual std::unique_ptr<MoveCandidate> makeCandidate(
      Resizer& resizer,
      const Target& target,
      sta::Instance* inst,
      sta::LibertyCell* replacement,
      float cost_divisor) const;
};

// Domain-neutral MT-safe cell-swap generator.  Runs the shared applicability,
// input-cap budget preparation/screening, relative-cost scaling, and profiler
// accounting, delegating candidate filtering and scoring to a policy-injected
// CellSwapStrategy.
class CellSwapGenerator : public MoveGenerator
{
 public:
  CellSwapGenerator(const GeneratorContext& context,
                    std::unique_ptr<CellSwapStrategy> strategy);

  MoveType type() const override { return strategy_->moveType(); }
  PrepareCacheMask prepareRequirements() const override
  {
    return kEstimatorContextCache | kSequentialEstimatorCache;
  }
  bool isApplicable(const Target& target) const override;
  void prepareInputs(Target& target) const override;
  std::vector<std::unique_ptr<MoveCandidate>> generate(
      const Target& target) override;

  Resizer& resizer() const { return resizer_; }
  const OptimizerRunConfig& runConfig() const { return run_config_; }
  const OptimizationPolicyConfig& policyConfig() const
  {
    return policy_config_;
  }
  const CellSwapStrategy& strategy() const { return *strategy_; }

 protected:
  TargetViewMask requiredViews() const override
  {
    return strategy_->requiredViews();
  }

 private:
  std::unique_ptr<CellSwapStrategy> strategy_;
};

}  // namespace rsz

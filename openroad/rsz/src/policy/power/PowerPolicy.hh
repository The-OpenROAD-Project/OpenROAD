// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "engine/OptimizationContext.hh"
#include "engine/OptimizerTypes.hh"
#include "model/PowerModel.hh"
#include "model/TimingContract.hh"
#include "model/VtBudget.hh"
#include "move/MoveScorer.hh"
#include "policy/power/PowerScorer.hh"
#include "policy/setup/SetupPolicy.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"

namespace sta {
class Instance;
class LibertyCell;
}  // namespace sta

namespace rsz {

class MoveCommitter;

// The cells each instance failed to estimate to or broke a batch with.
// Power swaps only spend slack, so those stay out of reach for the run.
using RejectedSwaps = std::unordered_map<const sta::Instance*,
                                         std::vector<const sta::LibertyCell*>>;

// The move of each instance in a batch.
using InstMoves = std::unordered_map<const sta::Instance*, MoveCandidate*>;

// repair_power: PARALLEL_EVAL batches of VT swaps that spend positive setup
// slack for less power.  A batch is kept while setup and hold WS stay above
// their margins, or no worse than at the start below them, and their TNS
// within kTnsTolerance of the start.  A VT budget run takes the swaps that
// bring the budgets down, cheapest first, and ends once they hold.
class PowerPolicy : public SetupPolicy
{
 public:
  PowerPolicy(Resizer& resizer,
              MoveCommitter& committer,
              OptimizationContext& setup_context,
              const OptimizerRunConfig& config);

  const char* name() const override { return "PowerPolicy"; }
  bool start() override;
  // Adds the saved-power and VT budget stop rules.
  void iterate() override;
  // With debug repair_power 1, the power the slack budget left.
  void finish() override;

 protected:
  // === Batch scope ==========================================================
  // Setup violations do not end a power run.
  bool finishIfNoSetupViolations() override { return false; }
  // Power moves never improve WNS, so bottleneck analysis, setup stall rules,
  // and the WNS tail do not apply.
  void analyzeBottlenecks(const BatchScope&) override {}
  bool batchStalled(const char*&) const override { return false; }
  bool startWnsTail(const char*) override { return false; }
  // The driver pins of the instances that can still swap with slack above
  // their floor, most room first.
  size_t collectBatchEndpoints(size_t& failing_endpoint_count) override;
  int adjustBatchCap(int batch_cap) override;
  // Each driver pin on its own worst path.
  std::vector<Target> collectTargets(
      size_t begin_endpoint,
      size_t end_endpoint,
      std::unordered_set<sta::Pin*>& visited_pins) const override;
  void selectMoveSequence() override;
  void buildMoveGenerators(const std::vector<MoveType>& move_types,
                           const GeneratorContext& context) override;
  // Clamp side_slack_floor to the active setup floor so both DelayModel
  // and SequentialModel see the same floor at prepare time.
  using OptimizationPolicy::targetSideSlackRules;
  SideSlackRules targetSideSlackRules(
      const sta::MinMax* min_max) const override;

  // === Selection ============================================================
  // Worker-safe power-domain scorer (DRV headroom, slack budget, power/slack).
  const MoveScorer& moveScorer() const override { return scorer_; }
  // Swaps in series on a worst path share its slack: each admitted swap keeps
  // the costs on its worst path within swap_limits_.slack_ratio of its room.
  void selectBatch(BatchPool& pool, int batch_cap) override;

  // === Commit and verdict ===================================================
  // Finishes the deferred incremental routes first, so the batch is judged
  // on the routes it leaves.
  void updateTiming() override;
  bool acceptsBatch(sta::Slack wns_after, sta::Slack tns_after) const override;
  // Adds the power the kept moves save.
  void saveBatchCheckpoint(sta::Slack wns, sta::Slack tns) override;
  // Moves on the paths to the endpoints that broke the contract, their slew
  // sources, and moves whose driver fell below its floor.  spared gets the
  // moves beside those paths.  Misestimated culprits and slew sources stay
  // rejected for the run.
  std::vector<MoveCandidate*> findBatchCulprits(
      sta::Slack pre_batch_wns,
      std::vector<MoveCandidate*>& spared) override;

  // === Stop rules ===========================================================
  // A VT budget run lowers its floor instead.
  void startTailOrFinish(const char* reason) override;

 private:
  struct BrokenPathMoves
  {
    std::unordered_set<MoveCandidate*> on_path;
    std::unordered_set<MoveCandidate*> beside;
    std::unordered_set<MoveCandidate*> slew_sources;
    std::unordered_set<MoveCandidate*> hold_culprits;
    size_t broken_endpoints{0};
  };

  // === Targets ==============================================================
  void collectSwappableDrivers();
  // inst has a higher VT it has not been rejected for.
  bool canSwap(const sta::Instance* inst) const;
  Target instanceTarget(sta::Pin* driver_pin) const;
  // The driver vertices on the worst path through driver, from its fanin to
  // an endpoint.
  const std::vector<sta::Vertex*>& worstPathDrivers(sta::Vertex* driver) const;

  // === VT budget floor ======================================================
  // A VT budget run past the setup contract: every endpoint may fall loss
  // percent of the clock period below the lower of the margin and the start
  // WS.
  void setBudgetFloor(double loss);
  // Lowers that floor a step and forgets the rejects; false at the last step.
  bool lowerBudgetFloor();

  // === Contract =============================================================
  TimingContract measureContract() const;
  bool setupKept(const TimingContract& now) const;
  bool holdKept(const TimingContract& now) const;
  // The endpoints below the WS bound of the min_max contract, then those that
  // lost the most slack below zero until they cover the TNS past the
  // tolerance.  Under a uniform budget floor, the endpoints below it.
  std::vector<sta::Vertex*> brokenEndpoints(const TimingContract& now,
                                            const sta::MinMax* min_max) const;

  // === Culprits =============================================================
  BrokenPathMoves collectBrokenPathMoves(const TimingContract& now,
                                         bool setup_failed,
                                         bool hold_failed) const;
  // Adds the moves on the worst path to endpoint to on_path, and to beside
  // the moves on its nets, on the other inputs of its cells, and on the clock
  // nets of its flops.
  void addPathMoves(sta::Vertex* endpoint,
                    const InstMoves& moves,
                    std::unordered_set<MoveCandidate*>& on_path,
                    std::unordered_set<MoveCandidate*>& beside) const;
  // The hold mirror: the worst hold path, its capture flop and the moves on
  // their clock nets.
  void addHoldPathMoves(sta::Vertex* endpoint,
                        const InstMoves& moves,
                        std::unordered_set<MoveCandidate*>& culprits,
                        std::unordered_set<MoveCandidate*>& beside) const;
  // The largest slew of vertex over the scenes, by rise/fall.
  std::array<float, 2> maxSlews(sta::Vertex* vertex) const;
  void savePreBatchSlews();
  // Walks back from the broken paths through pins whose slew grew to the
  // swaps, or swapped loads, that started the growth.
  void addSlewSources(const std::vector<sta::Vertex*>& endpoints,
                      const InstMoves& moves,
                      const std::unordered_map<const sta::Instance*,
                                               const SwapRecord*>& swap_by_inst,
                      std::unordered_set<MoveCandidate*>& sources) const;
  bool setupBelow(const sta::Pin* pin, float floor) const;
  // The target's driver pin fell below its floor and its pre-batch slack.
  bool driverFell(const Target& target) const;
  bool holdBelow(const Target& target, float floor) const;
  // The swap slowed its own and fanin stages by more than its estimated
  // cost, or they cannot be measured.
  bool misestimated(const MoveCandidate& candidate) const;
  // Watts saved by candidate under the current batch's prepared PowerModel
  // (zero during VT-budget lowering).
  float candidatePowerGain(const MoveCandidate& candidate) const;
  void rejectSwap(const MoveCandidate& candidate);
  void noteBudgetReject(const MoveCandidate& candidate);

  // Per-move metrics recorded for the current batch's admitted swaps.
  struct BatchMoveMetrics
  {
    float slack_cost{0.0f};
    float power_gain{0.0f};
  };

  // === State ================================================================
  PowerModel power_model_{resizer_};
  // Counted at the start and after every batch.
  VtBudgetCounts vt_budget_;
  // Percent of the clock period the budget floor is below the start WS.
  double budget_floor_loss_{0.0};
  int last_batch_cap_{0};
  bool last_batch_group_saturated_{false};
  int vt_budget_stalls_{0};
  // Shared with PowerScorer.
  PowerSwapLimits swap_limits_;
  SlewHeadroomMap slew_headroom_;
  PowerScorer scorer_{resizer_,
                      power_model_,
                      vt_budget_,
                      swap_limits_,
                      slew_headroom_};
  std::unordered_map<const MoveCandidate*, BatchMoveMetrics> batch_metrics_;
  // True during a relaxed VT budget run: every endpoint shares
  // swap_limits_.setup_floor instead of the global WS/TNS contract.
  bool uniform_setup_floor_{false};
  // Swaps whose estimate failed for a lasting reason, misestimated culprits
  // and slew sources.
  RejectedSwaps rejected_;
  TimingContract start_contract_;
  // maxSlews() of each vertex before the batch, by vertex id.
  std::vector<std::array<float, 2>> pre_batch_slews_;
  std::vector<std::pair<const sta::Pin*, sta::Slack>> pre_batch_endpoints_;
  std::vector<std::pair<const sta::Pin*, sta::Slack>> pre_batch_hold_endpoints_;
  std::vector<sta::Pin*> swappable_drivers_;
  mutable std::unordered_map<sta::Vertex*, std::vector<sta::Vertex*>>
      worst_paths_;

  // Per instance, the cell it had at its latest slack budget reject and the
  // most power a rejected higher VT would have saved from it.
  struct BudgetReject
  {
    const sta::LibertyCell* from_cell{nullptr};
    float gain{0.0f};
  };
  std::unordered_map<const sta::Instance*, BudgetReject> budget_rejects_;

  // Predicted watts saved by the current batch and the run, and by the last
  // kStallBatches batches.
  float batch_saved_{0.0f};
  float total_saved_{0.0f};
  std::deque<float> saved_window_;

  static constexpr float kTnsTolerance = TimingContract::kDefaultTnsTolerance;
  // The run stops once the last kStallBatches saved batches together saved at
  // most kStallRatio of what the run saved.
  static constexpr size_t kStallBatches = 4;
  static constexpr int kVtBudgetStallBatches = 2;
  static constexpr float kStallRatio = 0.01f;
};

}  // namespace rsz

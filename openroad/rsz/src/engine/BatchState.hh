// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

#include "engine/OptimizationPolicyConfig.hh"
#include "sta/Delay.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class dbNetwork;
}  // namespace sta

namespace rsz {

// Run state of SetupPolicy.  These classes hold counters and
// decisions only; the policy owns the journal, the STA and the generators.

// An instance (or top-level port driver) and its OpenDB name, read while the
// object exists.  A journal rollback deletes the instances the journal created,
// and OpenDB gives the address of a deleted instance to the next instance it
// creates or restores, so the name tells whether the object at the address is
// the same one.
struct InstanceRecord
{
  sta::Instance* inst{nullptr};
  std::string name;
  // Non-null when the target is a top-level port driver (dbBTerm) instead of a
  // dbInst; `name` then holds the dbBTerm name.
  const sta::Pin* port_pin{nullptr};
};

// The instances of `records` that are still there after a rollback.  The
// recorded addresses are compared, never dereferenced.
std::vector<sta::Instance*> keptInstances(
    const sta::dbNetwork* network,
    const std::vector<InstanceRecord>& records);

// The top-level port pins of `records` that are still there after a rollback.
std::vector<const sta::Pin*> keptPortPins(
    const sta::dbNetwork* network,
    const std::vector<InstanceRecord>& records);

// The work the run spent, in reference seconds (see "Work meter" in
// ParallelEvalPolicyConfig).  The stall rules read it instead of the wall
// clock, so every machine makes the same decisions.
class WorkMeter
{
 public:
  // Start reference-work accounting for this timing graph.
  void reset(size_t graph_vertices);
  // One parasitics-and-timing update or journal restore.
  void addTimingUpdate(size_t pending_nets);
  // Charge candidate evaluations to the deterministic work budget.
  void addEstimates(size_t estimates);
  // Charge one buffer-tree planning request to the work budget.
  void addPlanRequest();
  void addEndpoints(size_t endpoints) { endpoints_ += endpoints; }
  // Convert accumulated counts to reference seconds using policy weights.
  double seconds(const ParallelEvalPolicyConfig& config) const;

 private:
  double vertices_{0.0};
  uint64_t timing_updates_{0};
  uint64_t pending_nets_{0};
  uint64_t estimates_{0};
  uint64_t plan_requests_{0};
  uint64_t endpoints_{0};
};

// Stall detection of the batch stage.  A saved checkpoint is progress when
// it moves WNS by a visible part of the reference clock period or TNS by a
// visible part of its initial value.
class StallMonitor
{
 public:
  enum class Stall
  {
    kNone,
    kMoves,
    kBatches
  };

  explicit StallMonitor(const ParallelEvalPolicyConfig& config)
      : config_(config)
  {
  }

  // Set the initial TNS and the reference clock period against which
  // progress thresholds are measured.
  void reset(sta::Slack initial_tns, float reference_period);
  // A new batch: its cap and the failing endpoint count it started with.
  void beginBatch(int batch_cap, size_t failing_endpoints)
  {
    last_cap_ = batch_cap;
    failing_endpoints_ = failing_endpoints;
  }
  void endBatch(int committed_moves) { last_batch_moves_ = committed_moves; }
  // A missed batch spent its moves without progress.  A later salvage of the
  // same batch resets the budget only if it progresses.
  void onMissed();
  // Update progress and the sliding stall window after a saved checkpoint.
  void onSaved(sta::Slack prev_tns,
               sta::Slack best_wns,
               sta::Slack wns,
               sta::Slack tns,
               double work);

  // The last saved batch did not move WNS past the best checkpoint.
  bool wnsStalled() const { return wns_stall_batches_ > 0; }
  // The cone weight ranks targets only after a saved batch left WNS
  // unchanged, and for a limited number of such batches.
  bool weightsPriority() const;
  bool windowStalled() const { return window_stalled_; }
  // The stall budget: too many moves or batches without progress.
  Stall stall() const;
  // Moves the batches may spend without progress: stall_batches full batches
  // at the current cap, so one grown batch cannot use it all.
  int moveBudget() const;

 private:
  // The unit tests (TestResizerMt) reach the internals through this peer.
  friend class ResizerTestPeer;

  // QoR and work at one saved checkpoint of the stall window.
  struct SavedCheckpoint
  {
    float wns{0.0f};
    size_t failing_endpoints{0};
    double work{0.0};
  };

  // Test whether recent saved checkpoints made enough QoR progress.
  void updateWindow(sta::Slack wns, bool tns_progressed, double work);

  const ParallelEvalPolicyConfig& config_;
  sta::Slack initial_tns_{0.0f};
  // Scales the WNS thresholds; see OptimizationPolicyConfig.hh.
  float reference_period_{0.0f};
  // Batches without progress and the moves they spent.
  int stalled_batches_{0};
  int stalled_moves_{0};
  int last_batch_moves_{0};
  int last_cap_{0};
  // Saved batches in a row that did not move WNS.
  int wns_stall_batches_{0};
  // Failing endpoints at the last collection and the last saved checkpoints.
  size_t failing_endpoints_{0};
  std::deque<SavedCheckpoint> window_;
  bool window_stalled_{false};
};

// The WNS tail: after the batches stall, the run works on the worst endpoints
// with small batches.  A stalled stage first retries with speculation, then
// widens; a work budget bounds the whole tail.
class WnsTail
{
 public:
  enum class Step
  {
    kContinue,
    kSpeculate,
    kWiden,
    kStop
  };

  explicit WnsTail(const ParallelEvalPolicyConfig& config) : config_(config) {}

  // Clear all tail and speculative state for a new policy run.
  void reset();
  // Starts the tail once; false when it is off or already ran.  WNS gains
  // count against the reference clock period.
  bool start(double work, float reference_period);
  void stop() { active_ = false; }
  bool active() const { return active_; }
  int endpoints() const { return endpoints_; }
  int batchCap() const { return batch_cap_; }
  int batches() const { return batches_; }
  double workStart() const { return work_start_; }
  double workBudget() const { return budget_work_; }
  // Buffer removal runs only in the single-move batches of a stalled greedy
  // stage.  A salvage cannot undo a removal alone: a cell swap goes back with
  // replaceCell(), but the removed buffer and net come back only through the
  // journal restore, which undoes the whole batch.
  bool unbufferAllowed() const
  {
    return active_ && batch_cap_ == 1 && greedy_stalled_;
  }

  // Bookkeeping after a batch: the stall counter and the next batch cap.
  void afterBatch(sta::Slack best_wns_before,
                  sta::Slack best_wns_after,
                  bool batch_saved);
  // The tail's decision after a batch; `reason` names the rule that fired.
  Step nextStep(int committed_moves, double work, const char*& reason) const;
  // Retry the stalled endpoints with speculation.
  void beginSpeculativeStage()
  {
    batches_without_gain_ = 0;
    greedy_stalled_ = true;
  }
  // Grow the endpoint set and the batch cap.
  // Increase the endpoint and batch-cap limits after a stalled stage.
  void widen();

  // Missed batches kept in the open journal since the last checkpoint.
  bool maySpeculate() const;
  void keepSpeculative(const std::vector<InstanceRecord>& instances);
  bool speculating() const { return speculative_batches_ > 0; }
  int speculativeBatches() const { return speculative_batches_; }
  // Ends the speculative run and returns the instances it committed.
  std::vector<InstanceRecord> endSpeculation();

 private:
  // The unit tests (TestResizerMt) reach the internals through this peer.
  friend class ResizerTestPeer;

  const ParallelEvalPolicyConfig& config_;
  bool active_{false};
  bool started_{false};
  // Batches so far and batches without a better WNS.
  int batches_{0};
  int batches_without_gain_{0};
  // Endpoints and batch caps of the stage; the cap doubles after a saved
  // batch and drops back to one move after a miss.
  int endpoints_{0};
  int max_batch_{0};
  int batch_cap_{0};
  // Work when the tail started and the work it may spend.
  double work_start_{0.0};
  double budget_work_{0.0};
  // Smallest best-WNS gain that counts as tail progress.
  float min_gain_{0.0f};
  // Missed tail batches retained until a later checkpoint or rollback.
  int speculative_batches_{0};
  std::vector<InstanceRecord> speculative_instances_;
  bool greedy_stalled_{false};
};

// Instances and top-level port drivers the batches skip.  An undone batch puts
// its targets on the tabu for a few batches; a target in too many undone
// batches is excluded for the rest of the run.  Each entry keeps the OpenDB
// object name: a deleted instance's address can go to a new instance, which
// must not inherit the entry.  A rollback restores a deleted instance at its
// old address with its old name, so it keeps its entry.
class MissTabu
{
 public:
  explicit MissTabu(const ParallelEvalPolicyConfig& config) : config_(config) {}

  // Clear the tabu and the exclusions for a new policy run on network.
  void reset(const sta::dbNetwork* network);
  // Skip `inst` (or top-level port `port_pin`) for miss_tabu_batches batches
  // after batch `now`.
  void addTabu(sta::Instance* inst, int now);
  void addTabu(const sta::Pin* port_pin, int now);
  // addTabu() plus the undo count.  True once the target was in
  // max_undos_per_instance undone batches and is excluded for good.
  bool recordUndo(sta::Instance* inst, int now);
  bool recordUndo(const sta::Pin* port_pin, int now);
  // End the tabu of the targets whose tabu ends at batch `now`.
  void expire(int now);
  // True while at least one temporary miss-tabu entry is active.
  bool hasTemporary() const
  {
    return !insts_.until.empty() || !ports_.until.empty();
  }
  // Drop the tabu; the exclusions stay.
  void clearTemporary()
  {
    insts_.until.clear();
    ports_.until.clear();
  }
  bool isExcluded(sta::Instance* inst) const;
  bool isExcluded(const sta::Pin* port_pin) const;
  bool isTabu(sta::Instance* inst) const;
  bool isTabu(const sta::Pin* port_pin) const;

 private:
  // A per-target value and the OpenDB name of the object it was recorded for.
  struct Entry
  {
    std::string name;
    int value{0};
  };

  template <typename Key>
  struct Table
  {
    // Batch index until which each target is temporarily skipped.
    std::unordered_map<Key, Entry> until;
    // Number of missed batches containing each target.
    std::unordered_map<Key, Entry> undo_counts;
    // Targets excluded for the remainder of the policy run.
    std::unordered_map<Key, Entry> excluded;

    void clear()
    {
      until.clear();
      undo_counts.clear();
      excluded.clear();
    }
    void expire(int now)
    {
      std::erase_if(until, [now](const std::pair<const Key, Entry>& entry) {
        return entry.second.value <= now;
      });
    }
  };

  // The name of a live instance or top-level port.
  std::string name(sta::Instance* inst) const;
  std::string portName(const sta::Pin* port_pin) const;
  // Shared tabu/exclusion helpers over Table<Key>.
  template <typename Key>
  void addTabuEntry(Table<Key>& table,
                    Key key,
                    const std::string& obj_name,
                    int now);
  template <typename Key>
  bool recordUndoEntry(Table<Key>& table,
                       Key key,
                       const std::string& obj_name,
                       int now);
  template <typename Key>
  static bool hasEntry(const std::unordered_map<Key, Entry>& entries,
                       Key key,
                       const char* live_name);

  const ParallelEvalPolicyConfig& config_;
  const sta::dbNetwork* network_{nullptr};
  Table<sta::Instance*> insts_;
  Table<const sta::Pin*> ports_;
};

}  // namespace rsz

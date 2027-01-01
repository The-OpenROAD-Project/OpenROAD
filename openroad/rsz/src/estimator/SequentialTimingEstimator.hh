// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace sta {
class Instance;
class LibertyCell;
class LibertyPort;
class Pin;
class Sta;
}  // namespace sta

namespace rsz {
class Resizer;
struct FaninSideLoadOptions;
struct SideSlackRules;
struct Target;

// Why output of cell is not an edge-triggered register output; kNone when it
// is: a clk->Q arc, no latch arc, and no arc from a setup/hold-checked data
// input (a transparent latch path).  Statetables are not read: a cell may
// hold several and OpenSTA keeps only the last.
enum class RegisterOutputReject : uint8_t
{
  kNone,
  kNoCellOrOutput,
  kClockGate,
  kLatchGroup,
  kLatchArc,
  kTransparentDataArc,
  kNoClkToQ,
};
RegisterOutputReject registerOutputRejectReason(const sta::LibertyCell* cell,
                                                const sta::LibertyPort* output);
// A stable label for a reject reason, for debug output.
const char* registerOutputRejectName(RegisterOutputReject reason);
bool isRegisterOutput(const sta::LibertyCell* cell,
                      const sta::LibertyPort* output);
// The instances with an output that, in some mode, is a clock or lies on the
// source path of a generated clock, from its master clock through its
// -source pin to its definition pins.  A cell swap applies in every mode and
// would move the arrival of every clock sink such an output reaches, which
// the estimator does not model.  The source paths are found once, for the
// design state at construction; a cell swap or a buffer on a data net does
// not change which registers they pass.
class ClockSourceInstances
{
 public:
  explicit ClockSourceInstances(sta::Sta* sta);
  bool contains(const sta::Instance* inst) const;

 private:
  sta::Sta* sta_;
  // The instances with an output on a generated clock's source path.
  std::unordered_set<const sta::Instance*> source_path_insts_;
};

// The flip-flop a SequentialTimingEstimator was prepared for.  Every kind is
// scored the same way; the kind only decides which cells qualify and which
// candidates replace them.
enum class FlipFlopKind : uint8_t
{
  // The single-bit flip-flop that launches a path-driver target's path.
  kLaunchCell,
  // The single-bit flip-flop that captures a capture-cell target's endpoint.
  kCaptureCell,
  // A register bank, nominated by either kind of target.
  kBank,
};

// Estimates the timing impact of swapping a flip-flop for a candidate cell
// from local load and Liberty-check deltas against current STA timing;
// post-ECO STA determines the actual result.  A swap may not lower the worst
// setup slack over every timing point the cell sets: the setup checks of its
// data inputs and the paths its outputs launch.  It scores the rise of that
// worst slack or, when larger, the gain at its target bounded by the change
// of their summed negative slack.  Hold is left to hold repair.
class SequentialTimingEstimator
{
 public:
  // Scoring verdict for one candidate swap.
  struct Result
  {
    // False when the swap cannot be scored or is illegal.
    bool legal{false};
    // The score, in seconds: the change of the worst setup slack over the
    // cell's timing points or, when that worst slack does not drop and it is
    // larger, the target gain bounded by the change of their summed negative
    // slack.
    float gain{0.0f};
    // The change of the worst setup slack over the cell's timing points.
    float worst_gain{0.0f};
    // The change of the worst setup slack at the target's own points (the
    // captured endpoint, or the paths launched through the target pin); for
    // diagnostics.
    float target_gain{0.0f};
    // Static reason label; it remains valid after the estimator is destroyed.
    std::string_view reason;
  };

  // Capture the flip-flop's setup timing and equivalent-cell models for
  // scoring swaps of target's cell.  fanin_side_loads, when given, selects the
  // other loads of the cell's input nets, which must stay above the side slack
  // floor of rules.  Main thread only; any other cell returns null, and
  // missing timing context makes estimates unscorable.
  static std::shared_ptr<const SequentialTimingEstimator> prepare(
      Resizer& resizer,
      const Target& target,
      const SideSlackRules& rules,
      const FaninSideLoadOptions* fanin_side_loads = nullptr,
      const ClockSourceInstances* clock_sources = nullptr);

  // The kind of flip-flop this estimator was prepared for.
  FlipFlopKind kind() const;

  // Score a candidate swap.  The swap is legal when it keeps every other load
  // of its input nets above the side slack floor; a caller keeps it only for
  // a positive gain, which a swap that lowers the cell's worst setup slack
  // never has.
  Result estimate(const sta::LibertyCell* candidate_cell) const;

  // Score a candidate swap against a setup floor (for power recovery).  Every
  // prepared timing point (input setup check or launched path) must stay at or
  // above min(setup_floor, baseline); unlike estimate(), unconstrained-output
  // and direct self-feedback flip-flops are allowed without a timed launch on
  // the target pin.
  Result estimateWithSetupFloor(const sta::LibertyCell* candidate_cell,
                                float setup_floor) const;

  // A cell with an ff group or a statetable, a register output and no latch,
  // clock-gate or transparent output, decided from its timing arcs so that a
  // statetable register counts; latches, clock gates and clocked macros are
  // not flip-flops.
  static bool isFlipFlop(const sta::LibertyCell* cell);
  // A flip-flop with several bits (a Liberty ff_bank).  A bank swap affects
  // every bit, regardless of which pin nominated it.
  static bool isRegisterBank(const sta::LibertyCell* cell);

  // Whether replacing inst's flip-flop with replacement keeps the
  // max-capacitance and max-slew limits of its connected outputs at their
  // current loads, as prepare() checks every candidate: the loads may have
  // grown since, by earlier swaps of a batch.  It first estimates again the
  // parasitics of an output net such a swap dropped.  Main thread only.
  static bool replacementKeepsOutputLimits(Resizer& resizer,
                                           sta::Instance* inst,
                                           sta::LibertyCell* replacement);
  // Requires current wire parasitics and compares against before_cell because
  // inst already holds the new cell.
  static bool swappedCellKeepsOutputLimits(Resizer& resizer,
                                           sta::Instance* inst,
                                           sta::LibertyCell* before_cell);

  // The pins whose slack a swap's estimate reads, other than the target's:
  // the cell's other constrained inputs and outputs and the other loads of
  // its input nets.
  const std::vector<const sta::Pin*>& sidePins() const;

 private:
  // Prepared STA and Liberty context shared by candidate evaluations.
  struct PreparedFlipFlopTiming;
  // Retains the immutable context while worker threads score candidates.
  explicit SequentialTimingEstimator(
      std::shared_ptr<const PreparedFlipFlopTiming> prepared_timing);
  // Shared implementation of estimate() and estimateWithSetupFloor().
  Result estimateImpl(const sta::LibertyCell* candidate_cell,
                      std::optional<float> setup_floor) const;
  // The index of candidate_cell among the prepared candidates, or null with
  // reject set.
  std::optional<size_t> candidateIndex(const sta::LibertyCell* candidate_cell,
                                       std::string_view& reject) const;
  // Timing and equivalent-cell models captured on the main thread.
  const std::shared_ptr<const PreparedFlipFlopTiming> prepared_timing_;
};

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveScorer.hh"
#include "rsz/Resizer.hh"

namespace sta {
class LibertyPort;
class Pin;
}  // namespace sta

namespace rsz {

// The arc delays the main thread measured on one target gate: through the
// input the critical path enters and through each equivalent input.  With the
// side model, each equivalent input also holds its pin and that pin's slack.
struct SwapPinsInput
{
  // Equivalent gate input with its measured delay and side-path slack.
  struct Equivalent
  {
    sta::LibertyPort* port{nullptr};
    float delay{0.0f};
    const sta::Pin* pin{nullptr};
    float slack{0.0f};
  };

  sta::LibertyPort* input_port{nullptr};
  float input_delay{0.0f};
  std::vector<Equivalent> equivalents;
};

// Domain-neutral MT-safe pin-swap proposal: exchanges the nets on two
// functionally equivalent input ports.  Objective scoring lives in policy/.
class SwapPinsCandidate : public MoveCandidate
{
 public:
  // === Construction =========================================================
  SwapPinsCandidate(Resizer& resizer,
                    const Target& target,
                    std::shared_ptr<const SwapPinsInput> input,
                    const SwapPinsInput::Equivalent& swap);

  // === MoveCandidate API ====================================================
  Estimate accept(const MoveScorer& scorer) const override
  {
    return scorer.score(*this);
  }
  MoveResult apply() override;
  MoveType type() const override { return MoveType::kSwapPins; }
  MoveImpact impact() const override;
  std::vector<const sta::Pin*> guardedSidePins() const override
  {
    if (swap_.pin == nullptr) {
      return {};
    }
    return {swap_.pin};
  }

  const SwapPinsInput& input() const { return *input_; }
  const SwapPinsInput::Equivalent& swap() const { return swap_; }

 private:
  // === Candidate state ======================================================
  std::shared_ptr<const SwapPinsInput> input_;
  // The equivalent input the critical signal moves to.
  SwapPinsInput::Equivalent swap_;
};

}  // namespace rsz

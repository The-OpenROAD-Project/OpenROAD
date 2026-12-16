// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <vector>

#include "engine/OptimizerTypes.hh"
#include "estimator/TimingEstimator.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveScorer.hh"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class Instance;
class LibertyCell;
class Pin;
}  // namespace sta

namespace rsz {

// The split prepareInputs() chose for one target: the loads the new buffer
// takes over, the cell it is inserted as, the cell apply() resizes it to,
// and the loading change that scores the move.  The wire capacitances are
// estimated from pin bounding boxes.
struct SplitLoadInput
{
  sta::Net* drvr_net{nullptr};
  odb::Point drvr_loc;
  sta::PinSeq load_pins;
  sta::LibertyCell* buffer_cell{nullptr};
  sta::LibertyCell* resized_cell{nullptr};
  // Loads moved from the original driver to the new buffer.
  std::vector<SideLoad> moved_loads;
  // Pin capacitance of the moved loads.
  float moved_pin_cap{0.0f};
  // Wire capacitance the target net no longer drives.
  float target_wire_cap_saved{0.0f};
  // Wire capacitance of the new net from the new driver to the moved loads.
  float moved_wire_cap{0.0f};
  // The target driver drives the buffer input in place of the moved loads
  // and the wire to them.
  float target_load_delta{0.0f};
};

// Domain-neutral MT-safe split-load proposal: one buffer at the driver takes
// the chosen loads.  Objective scoring lives in policy/.
class SplitLoadCandidate : public MoveCandidate
{
 public:
  // === Construction =========================================================
  SplitLoadCandidate(Resizer& resizer,
                     const Target& target,
                     std::shared_ptr<const SplitLoadInput> input);

  // === MoveCandidate API ====================================================
  Estimate accept(const MoveScorer& scorer) const override
  {
    return scorer.score(*this);
  }
  MoveResult apply() override;
  MoveType type() const override { return MoveType::kSplitLoad; }
  MoveImpact impact() const override;
  std::vector<const sta::Pin*> guardedSidePins() const override;

  const SplitLoadInput& input() const { return *input_; }

 private:
  sta::Pin* bufferOutputPin(sta::Instance* buffer) const;

  // === Candidate state ======================================================
  std::shared_ptr<const SplitLoadInput> input_;
};

}  // namespace rsz

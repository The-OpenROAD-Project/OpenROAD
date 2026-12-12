// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "rsz/Resizer.hh"

namespace sta {
class Instance;
class LibertyCell;
class Pin;
}  // namespace sta

namespace rsz::legacy {

// This move replaces a buffer with two inverters evenly placed along
// the fanout wire.
class BufferToInvertersCandidate : public MoveCandidate
{
 public:
  BufferToInvertersCandidate(Resizer& resizer,
                             const Target& target,
                             sta::Instance* buffer,
                             sta::LibertyCell* inv_cell);

  MoveResult apply() override;
  MoveType type() const override { return MoveType::kBufferToInverters; }

 private:
  sta::Instance* buffer_{nullptr};
  sta::LibertyCell* inv_cell_{nullptr};
};

}  // namespace rsz::legacy

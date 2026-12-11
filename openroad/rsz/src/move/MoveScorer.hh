// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include "engine/OptimizerTypes.hh"

namespace rsz {

class CellSwapCandidate;
class HoldBufferCandidate;
class RebufferCandidate;
class SizeDownFanoutCandidate;
class SplitLoadCandidate;
class SwapPinsCandidate;
class UnbufferCandidate;

// Double-dispatch visitor interface separating domain-neutral physical moves
// (move/) from domain-specific objective scoring (policy/).
//
// Each concrete policy (Setup, Power, Hold, DRV, MegaOpt) implements a
// MoveScorer subclass that scores the move types it supports using read-only
// model/ estimators.  All methods must be worker-safe (const, no OpenDB/STA
// mutation).  Unsupported move types return an illegal "unsupported_move"
// estimate by default so policies only override the moves they use.
class MoveScorer
{
 public:
  virtual ~MoveScorer() = default;

  virtual Estimate score(const CellSwapCandidate& /*candidate*/) const
  {
    return {.legal = false, .reason = "unsupported_move"};
  }
  virtual Estimate score(const RebufferCandidate& /*candidate*/) const
  {
    return {.legal = false, .reason = "unsupported_move"};
  }
  virtual Estimate score(const SplitLoadCandidate& /*candidate*/) const
  {
    return {.legal = false, .reason = "unsupported_move"};
  }
  virtual Estimate score(const SwapPinsCandidate& /*candidate*/) const
  {
    return {.legal = false, .reason = "unsupported_move"};
  }
  virtual Estimate score(const UnbufferCandidate& /*candidate*/) const
  {
    return {.legal = false, .reason = "unsupported_move"};
  }
  virtual Estimate score(const SizeDownFanoutCandidate& /*candidate*/) const
  {
    return {.legal = false, .reason = "unsupported_move"};
  }
  virtual Estimate score(const HoldBufferCandidate& /*candidate*/) const
  {
    return {.legal = false, .reason = "unsupported_move"};
  }
};

}  // namespace rsz

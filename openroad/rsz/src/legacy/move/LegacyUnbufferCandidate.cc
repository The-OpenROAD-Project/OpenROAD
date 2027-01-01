// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "legacy/move/LegacyUnbufferCandidate.hh"

#include <vector>

#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "rsz/Resizer.hh"

namespace rsz {

LegacyUnbufferCandidate::LegacyUnbufferCandidate(Resizer& resizer,
                                                 const Target& target,
                                                 sta::Instance* drvr)
    : MoveCandidate(resizer, target), drvr_(drvr)
{
}

MoveResult LegacyUnbufferCandidate::apply()
{
  const bool accepted = resizer_.removeBuffer(drvr_);
  return {
      .accepted = accepted,
      .type = MoveType::kUnbuffer,
      .move_count = accepted ? 1 : 0,
      .touched_instances = accepted ? std::vector<sta::Instance*>{drvr_}
                                    : std::vector<sta::Instance*>{},
  };
}

}  // namespace rsz

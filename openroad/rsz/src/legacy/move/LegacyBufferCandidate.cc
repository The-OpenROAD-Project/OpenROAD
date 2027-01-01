// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "legacy/move/LegacyBufferCandidate.hh"

#include <utility>
#include <vector>

#include "Rebuffer.hh"
#include "engine/OptimizerTypes.hh"
#include "move/MoveCandidate.hh"
#include "rsz/Resizer.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

LegacyBufferCandidate::LegacyBufferCandidate(Resizer& resizer,
                                             const Target& target,
                                             sta::Pin* driver_pin)
    : MoveCandidate(resizer, target), driver_pin_(driver_pin)
{
}

MoveResult LegacyBufferCandidate::apply()
{
  // Let Rebuffer choose and materialize the buffered tree at apply time.
  std::vector<sta::Instance*> inserted_buffers;
  const int rebuffer_count
      = resizer_.rebuffer().rebufferPin(driver_pin_, &inserted_buffers);
  if (rebuffer_count <= 0) {
    debugPrint(resizer_.logger(),
               RSZ,
               "buffer_move",
               2,
               "REJECT BufferMove {}: Couldn't insert any buffers",
               resizer_.network()->pathName(driver_pin_));
    return rejectedMove();
  }

  sta::Instance* drvr_inst = resizer_.network()->instance(driver_pin_);
  debugPrint(resizer_.logger(),
             RSZ,
             "buffer_move",
             1,
             "ACCEPT BufferMove {}: Inserted {} buffers",
             resizer_.network()->pathName(driver_pin_),
             rebuffer_count);
  // Report the inserted buffers as touched too, so conflict guards such as
  // MoveCommitter::hasBlockingBufferRemovalMove() recognize them.
  std::vector<sta::Instance*> touched{drvr_inst};
  touched.insert(
      touched.end(), inserted_buffers.begin(), inserted_buffers.end());
  return {
      .accepted = true,
      .type = MoveType::kBuffer,
      .move_count = rebuffer_count,
      .touched_instances = std::move(touched),
  };
}

}  // namespace rsz

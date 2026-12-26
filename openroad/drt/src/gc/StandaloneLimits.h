// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>

namespace drt {

// Capacity limits of the standalone check_drc path.
struct StandaloneLimits
{
  // Shapes of one fixed template (one master in one orientation).
  uint64_t template_shapes = 4000000;
  // Placed instances and shapes expanded in one fixed-template batch. They
  // decide only where expansion is cut and never make the check rerun.
  uint64_t batch_instances = 256;
  uint64_t batch_shapes = 4000000;
  // Shapes of one net inside one check region.
  uint64_t region_net_shapes = 1000000;
  // Net IDs in one check region.
  uint64_t region_net_ids = 1000000;
  // Byte budget of the decoded routing source; shapes past it stay unpacked.
  uint64_t routing_shape_bytes = uint64_t(4) << 30;
};

// The capacity limit that made a standalone check rerun.
enum class StandaloneLimit : uint8_t
{
  kNone,
  kTemplateCoordinate,
  kTemplateShapes,
  kSourceShapes,
  kOwners,
  kRegionNetShapes,
  kRegionNets,
  kIndexSize,
  // A technology or design value outside the range the standalone path
  // handles; the message names the condition.
  kInputRange,
};

// What one check_drc call did; read by tests.
struct CheckDRCStats
{
  // The limit that made the check rerun with the existing FlexGC check.
  StandaloneLimit rerun_limit = StandaloneLimit::kNone;
  // Routing primitives packed into the design source, those left unpacked,
  // and the packed bytes counted against the budget.
  uint64_t packed_primitives = 0;
  uint64_t unpacked_primitives = 0;
  uint64_t packed_bytes = 0;
  // Check tiles of the standalone path, and for each layer name the tiles
  // that checked it through the geometry index (cut and routing layers). A
  // layer left to the existing FlexGC checks in every tile has no entry.
  uint64_t tiles = 0;
  std::map<std::string, uint64_t> indexed_layer_tiles;
};

// Thrown where a valid input exceeds a capacity limit of the standalone
// path. check_drc catches it before anything is reported and reruns the
// whole check with the existing FlexGC check.
class StandaloneLimitExceeded : public std::runtime_error
{
 public:
  StandaloneLimitExceeded(StandaloneLimit limit, const char* message)
      : std::runtime_error(message), limit_(limit)
  {
  }
  StandaloneLimit limit() const { return limit_; }

 private:
  StandaloneLimit limit_;
};

// Thrown where an internal consistency check of the standalone path
// fails, which a correct program never does. check_drc reports it as an
// error, which ends the check.
class StandaloneInternalError : public std::logic_error
{
 public:
  using std::logic_error::logic_error;
};

inline void requireWithinLimit(bool good,
                               StandaloneLimit limit,
                               const char* message)
{
  if (!good) {
    throw StandaloneLimitExceeded(limit, message);
  }
}

// Throws StandaloneInternalError when an internal consistency check fails.
inline void requireInvariant(bool good, const char* message)
{
  if (!good) {
    throw StandaloneInternalError(message);
  }
}

}  // namespace drt

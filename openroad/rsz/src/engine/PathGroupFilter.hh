// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sta/Delay.hh"
#include "sta/NetworkClass.hh"

namespace sta {
class MinMax;
class Network;
class Path;
class Pin;
class RiseFall;
class Sdc;
class Sta;
class Vertex;
}  // namespace sta

namespace utl {
class Logger;
class ThreadPool;
}  // namespace utl

namespace rsz {

class Resizer;

// The path groups `repair_timing -path_group` accepts, each a startpoint kind
// paired with an endpoint kind.
enum class PathGroupType
{
  kNone,  // No restriction; every path is in the group.
  kReg2Reg,
  kIn2Reg,
  kReg2Out,
  kIn2Out,
  kGatedClock,
  // A group the SDC defines (group_path), by its name: a path is in it when
  // OpenSTA puts it there, whatever its ends.
  kUser
};

// What a path ends at.  A clock gate enable is neither a register data pin nor
// a primary output, so it forms its own group.
enum class EndpointKind
{
  kRegister,
  kPrimaryOutput,
  kGatedClockEnable
};

// What a path starts at.  kAny is a group that does not split by startpoint.
enum class StartpointKind
{
  kAny,
  kRegister,
  kPrimaryInput
};

// Names accepted by `repair_timing -path_group`, in report order.
const std::vector<std::string_view>& pathGroupNames();

// kNone for an empty or unrecognized name.
PathGroupType findPathGroupType(std::string_view name);

// Validates a `repair_timing -path_group` name, returning the group to
// restrict repair to or "" for no restriction.  An unrecognized name warns
// instead of failing the command.  A supported name with no group_path in the
// SDC gets one here, so timing reports group paths the way repair_timing
// optimizes them.
//
// Reached from Tcl through Resizer::resolvePathGroup(), which is what keeps
// this header out of the swig wrapper.
std::string resolvePathGroupName(Resizer* resizer, const char* name);

// Decides whether the critical path at a start/endpoint belongs to the group
// selected with `repair_timing -path_group`.  Classification is structural
// (primary port vs register vs clock gate enable), so it holds however the
// matching OpenSTA group_path was written.
//
// Cheap to build - construct one where it is used rather than caching it, so
// it always reflects the group in effect for the current repair run.
class PathGroupFilter
{
 public:
  explicit PathGroupFilter(Resizer* resizer);

  bool enabled() const { return type_ != PathGroupType::kNone; }

  // True when the selected group is one the SDC defines (group_path), whose
  // paths are not described by where they start and end.
  bool isSdcGroup() const { return type_ == PathGroupType::kUser; }

  // True when `endpoint` has any path in the selected group for `min_max`.
  // Always true when no group is selected.
  bool endpointInGroup(sta::Vertex* endpoint, const sta::MinMax* min_max) const;

  // Worst slack among the group's paths to `endpoint`, or nullopt when it
  // hosts none; the endpoint's plain slack when no group is selected.
  //
  // An endpoint hosts paths from several groups at once and its worst one
  // often belongs to another group, so the group's slack must come from
  // OpenSTA rather than from the endpoint's worst path.
  std::optional<sta::Slack> groupSlack(sta::Vertex* endpoint,
                                       const sta::MinMax* min_max) const;

  // The group's worst path to `endpoint`, met or not, falling back to the
  // endpoint's worst path when no group is selected or `endpoint` hosts no
  // path in the group. That fallback leaves the group, so callers restricted
  // to one should only ask about endpoints in it.
  //
  // An endpoint qualifies by hosting *a* path in the group, so repairing its
  // worst path would optimize whatever group that one belongs to instead.
  //
  // The path is owned by the graph, not the query, since asking for one path
  // end skips enumeration; it lives as long as a vertexWorstSlackPath() would.
  sta::Path* findWorstSlackPath(sta::Vertex* endpoint,
                                const sta::MinMax* min_max) const;

  using GroupSlacks = std::vector<std::pair<const sta::Pin*, sta::Slack>>;
  struct GroupEndpointPath
  {
    const sta::Pin* pin{nullptr};
    sta::Slack slack{0.0f};
    sta::Path* path{nullptr};
  };
  using GroupPaths = std::vector<GroupEndpointPath>;

  // One endpoint's vertex, worst slack, and graph-owned path within the
  // selected group. The graph owns the paths, and pointers stay valid until
  // timing or netlist edits.
  struct GroupEndpointEnd
  {
    sta::Vertex* vertex;
    const sta::Pin* pin;
    sta::Slack slack;
    sta::Path* path;
  };

  // Every endpoint at or below `slack_max` in the selected group, worst first,
  // carrying each endpoint's vertex and graph-owned worst path in the group.
  // Runs on `pool` when non-null with worker threads and the endpoint count is
  // at least `min_parallel_endpoints`; otherwise runs on the caller thread.
  // Empty when no group is selected.
  std::vector<GroupEndpointEnd> groupEndpointEnds(const sta::MinMax* min_max,
                                                  sta::Slack slack_max,
                                                  size_t max_endpoints = 0,
                                                  utl::ThreadPool* pool
                                                  = nullptr,
                                                  size_t min_parallel_endpoints
                                                  = 0) const;

  // Every endpoint at or below `slack_max` in the selected group, worst first,
  // from one bulk scan.  Uses `pool` and `min_parallel_endpoints` like
  // groupEndpointEnds().  Empty when no group is selected.
  GroupSlacks groupEndpointSlacks(const sta::MinMax* min_max,
                                  sta::Slack slack_max,
                                  size_t max_endpoints = 0,
                                  utl::ThreadPool* pool = nullptr,
                                  size_t min_parallel_endpoints = 0) const;
  // Same single-query group scan, also returning each endpoint's graph-owned
  // worst path in the selected group.  When `end_rf` or `to_pins` is non-null,
  // restricts the query to matching endpoints/transitions while keeping OpenSTA
  // on the unfiltered-arrivals path.
  GroupPaths groupEndpointPaths(const sta::MinMax* min_max,
                                sta::Slack slack_max,
                                size_t max_endpoints = 0,
                                const sta::RiseFall* end_rf = nullptr,
                                const sta::PinSet* to_pins = nullptr) const;

  // The selected group's worst path across the whole design.
  struct GroupWorst
  {
    sta::Slack slack;
    const sta::Pin* endpoint;
  };

  // Worst slack in the selected group and the endpoint it lands on, or nullopt
  // when no group is selected or the group has no path.
  //
  // This is the group's analogue of sta::worstSlack(), and like it reflects
  // the design as it stands.  Scanning a list of endpoints collected earlier
  // in the run would go stale the moment a repair pushes some other endpoint
  // of the group negative.
  std::optional<GroupWorst> groupWorst(const sta::MinMax* min_max,
                                       utl::ThreadPool* pool = nullptr,
                                       size_t min_parallel_endpoints = 0) const;

  // True when `startpoint` can launch a path in the selected group.  Only the
  // start side is checked; endpointInGroup() enforces the end side.
  bool startpointInGroup(sta::Vertex* startpoint) const;

 private:
  // Worst path end at `endpoint` within the group, nullopt when none.  Shared
  // by groupSlack() and findWorstSlackPath() so both answer from one query.
  std::optional<GroupEndpointEnd> worstGroupEnd(
      sta::Vertex* endpoint,
      const sta::MinMax* min_max) const;
  bool isPrimaryInput(const sta::Pin* pin) const;
  bool isPrimaryOutput(const sta::Pin* pin) const;
  bool isGatedClockEnable(const sta::Vertex* vertex) const;
  EndpointKind endpointKind(const sta::Vertex* endpoint) const;
  // The name OpenSTA knows the selected group by.
  std::string_view groupName() const;

  sta::Sta* sta_;
  sta::Network* network_;
  sta::Sdc* sdc_;
  utl::Logger* logger_;
  PathGroupType type_;
  std::string name_;
};

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cmath>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "OptimizerTypes.hh"
#include "PathGroupFilter.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Search.hh"
#include "sta/Sta.hh"
#include "utl/Logger.h"

namespace sta {
class PathExpanded;
}

namespace utl {
class ThreadPool;
}

namespace rsz {

class ClockSourceInstances;

using std::pair;
using std::set;
using std::vector;
using utl::RSZ;

// === Violator collection modes =============================================

enum class ViolatorSortType
{
  SORT_BY_LOAD_DELAY = 0,
  SORT_AND_FILTER_BY_LOAD_DELAY = 1,
  SORT_BY_WNS = 2,
  SORT_BY_TNS = 3,
  SORT_BY_HEURISTIC = 4,
  SORT_AND_FILTER_BY_HEURISTIC = 5,
  MAX = 6
};

// === Per-pin timing data ====================================================

struct pinData
{
  std::string name;
  sta::Delay slack;
  sta::Delay tns;
  float intrinsic_delay;
  float load_delay;
  int level;
};

// Collects violating setup endpoints and path-driver repair targets.
class RepairTargetCollector
{
 public:
  // === Construction and setup ==============================================
  // Constructor
  explicit RepairTargetCollector(Resizer* resizer);
  ~RepairTargetCollector();

  void init(float slack_margin, bool collect_startpoints = false);
  // Endpoint scans of at least `min_endpoints` endpoints run on `pool`, which
  // the caller keeps alive while set; null, or a pool without worker threads,
  // keeps every scan on the caller thread.
  void setScanThreadPool(utl::ThreadPool* pool,
                         size_t min_endpoints = kMinParallelScanEndpoints);
  // Endpoint count below which a scan stays on the caller thread, so small
  // designs avoid the thread hand-off.
  static constexpr size_t kMinParallelScanEndpoints = 4096;
  void printHistogram(int numBins = 20) const;
  void printViolators(int numPrint) const;

  int repairsPerPass(int max_repairs_per_pass);

  // === Endpoint pass tracking ==============================================
  // Endpoint pass tracking
  void setMaxPassesPerEndpoint(int max_passes);
  bool shouldSkipEndpoint() const;
  int getEndpointPassCount() const;
  void resetEndpointPasses();

  // === Endpoint iteration ===================================================
  // Endpoint iteration - RepairTargetCollector manages iteration internally
  bool hasMoreEndpoints() const;
  void advanceToNextEndpoint();
  void setToEndpoint(int index);
  sta::Vertex* getCurrentEndpoint() const { return current_endpoint_; }
  sta::Slack getCurrentEndpointSlack() const;
  int getCurrentEndpointIndex() const { return current_endpoint_index_; }
  int getMaxEndpointCount() const { return violating_endpoints_.size(); }
  int getCurrentPass() const;
  void useWorstEndpoint(sta::Vertex* end);

  // === Violator pin collection =============================================
  // Collect violators for the current endpoint
  vector<const sta::Pin*> collectViolators(
      int numPathsPerEndpoint = 1,
      int numPins = 1000,
      ViolatorSortType sort_type = ViolatorSortType::SORT_BY_LOAD_DELAY);

  vector<const sta::Pin*> collectViolatorsFromEndpoints(
      const vector<sta::Vertex*>& endpoints,
      int numPathsPerEndpoint,
      int numPins,
      ViolatorSortType sort_type);

  // Collect violators directly by pin slack (not path-based)
  vector<const sta::Pin*> collectViolatorsByPin(
      int numPins,
      ViolatorSortType sort_type = ViolatorSortType::SORT_BY_LOAD_DELAY);

  // Collect violators within slack margin of worst endpoint
  // Returns pins where:
  // 1. slack < worst_slack + slack_margin
  // 2. load_delay > load_delay_threshold * intrinsic_delay
  vector<const sta::Pin*> collectViolatorsBySlackMargin(float slack_margin);

  // Collect violators by traversing fanin cones of critical endpoints
  // More efficient than whole-design scan
  vector<const sta::Pin*> collectViolatorsByFaninTraversal(
      float slack_margin,
      ViolatorSortType sort_type = ViolatorSortType::SORT_BY_LOAD_DELAY);

  // Collect violators by traversing fanin cone of a SINGLE endpoint
  // Uses cached adaptive threshold to target ~200 pins
  vector<const sta::Pin*> collectViolatorsByConeTraversal(
      sta::Vertex* endpoint,
      ViolatorSortType sort_type = ViolatorSortType::SORT_BY_LOAD_DELAY,
      std::optional<sta::Slack> explicit_threshold = std::nullopt);

  // Legacy function - kept for compatibility if needed
  vector<const sta::Pin*> collectViolatorsByFaninTraversalForEndpoint(
      sta::Vertex* endpoint,
      float slack_margin,
      ViolatorSortType sort_type = ViolatorSortType::SORT_BY_LOAD_DELAY);

  // Collect violators by traversing fanout cone from a startpoint
  // Used for STARTPOINT_FANOUT phase
  vector<const sta::Pin*> collectViolatorsByFanoutTraversal(
      sta::Vertex* startpoint,
      ViolatorSortType sort_type = ViolatorSortType::SORT_BY_LOAD_DELAY,
      sta::Slack slack_threshold = 0.0);

  // === Collection cache control ============================================
  // Invalidate cached cone threshold (e.g., after major design changes)
  void invalidateConeThreshold() { needs_threshold_recompute_ = true; }

  // === Endpoint/startpoint metrics =========================================
  // For statistics on critical paths
  int getTotalViolations() const;

  // Get current number of violating endpoints
  int getNumViolatingEndpoints() const { return violating_endpoints_.size(); }

  // Public utility methods
  const char* getEnumString(ViolatorSortType sort_type);

  // Public endpoint collection for TNS Phase
  void collectViolatingEndpoints();
  // Re-run the one group query behind the WNS/TNS numbers. Cheap enough to
  // call per reported row, and keeps them live as repair edits the netlist.
  void refreshGroupSlacks();
  // Drop cached path pointers for the path group before timing or netlist
  // edits invalidate them.
  void clearGroupWorstPaths();
  // Off by default so legacy phases do not keep path pointers across edits.
  // This setting takes effect during refreshGroupSlacks().
  void setCacheGroupWorstPaths(bool cache);
  sta::Slack getPathSlackByIndex(const sta::Pin* endpoint_pin, int path_index);
  const vector<std::pair<const sta::Pin*, sta::Slack>>& getViolatingEndpoints()
      const
  {
    return violating_endpoints_;
  }

  const std::unordered_set<const sta::Pin*>& critPathLoadPins() const
  {
    return crit_path_load_pins_;
  }
  void setRecordCritPathLoadPins(const bool record)
  {
    record_crit_path_load_pins_ = record;
  }
  // The instances that drive a clock or sit on a generated clock's source
  // path, found on the first call after init().  Main thread only.
  const ClockSourceInstances& clockSourceInstances() const;

  // Public startpoint collection for STARTPOINT_FANOUT Phase
  void collectViolatingStartpoints();
  const vector<std::pair<const sta::Pin*, sta::Slack>>&
  getViolatingStartpoints() const
  {
    return violating_startpoints_;
  }

  // === Timing path target collection =======================================
  sta::Path* findWorstSlackPath(sta::Vertex* endpoint) const;

  // STA slack queries scoped to what repair optimizes, for policies to judge
  // their moves by. Under `repair_timing -path_group` they answer for the
  // selected group: an endpoint's or the design's worst path may lie in a
  // group repair leaves alone, and would hide every gain in the group.
  // Otherwise they are the STA's own.
  sta::Slack endpointSlack(sta::Vertex* endpoint) const;
  void worstSlack(sta::Slack& worst_slack, sta::Vertex*& worst_vertex) const;
  sta::Slack totalNegativeSlack() const;
  // Sum of the setup deficits below slack_margin.  With a non-positive margin
  // this is totalNegativeSlack(); otherwise every endpoint with slack below
  // the margin contributes (slack - slack_margin), so slack moving from zero
  // toward the margin is still progress.
  sta::Slack totalSetupDeficit(float slack_margin) const;
  void worstAndTotalNegativeSlack(sta::Slack& worst_slack,
                                  sta::Vertex*& worst_vertex,
                                  sta::Slack& tns) const;

  std::vector<Target> collectPathDriverTargets(sta::Path* path,
                                               sta::Slack path_slack) const;
  // Whether endpoint_pin's cell can be a capture-cell target: a flip-flop
  // or register bank, not a clock gate, whose Liberty setup check constrains
  // the pin.
  bool isCaptureCellPin(const sta::Pin* endpoint_pin) const;
  // The capture-cell target of path's endpoint: the cell whose Liberty
  // setup check constrains it.  Null for a port or an unconstrained input.
  std::optional<Target> makeCaptureCellTarget(sta::Path* path,
                                              sta::Slack path_slack) const;
  // The path-driver targets of the violating endpoints [begin, end) in
  // worst-slack-first order.  visited_pins dedups drivers across successive
  // chunks of one scan; the caller owns it.
  std::vector<Target> collectCritPathDriverPinTargets(
      const std::function<bool(sta::Pin*)>& is_valid_target,
      size_t begin_endpoint,
      size_t end_endpoint,
      std::unordered_set<sta::Pin*>& visited_pins) const;
  // The capture-cell targets of the violating endpoints [0, end) in
  // worst-slack-first order, one per cell that is_valid_cell accepts.
  std::vector<Target> collectCaptureCellTargets(
      const std::function<bool(sta::Instance*)>& is_valid_cell,
      size_t end_endpoint) const;

  // Startpoint iteration methods
  void setToStartpoint(int index);
  sta::Vertex* getCurrentStartpoint() const { return current_startpoint_; }
  int getCurrentStartpointIndex() const { return current_startpoint_index_; }
  int getMaxStartpointCount() const { return violating_startpoints_.size(); }

  // Get slack metrics (worst and total across endpoints/startpoints)
  sta::Slack getOverallStartpointWns() const;
  sta::Slack getOverallStartpointTns(bool use_cone = false) const;
  sta::Slack getOverallEndpointWns() const;
  sta::Slack getOverallEndpointTns(bool use_cone = false) const;

  sta::Slack getEndpointWns(const sta::Pin* endpoint_pin) const;
  sta::Slack getEndpointTns(const sta::Pin* endpoint_pin) const;
  sta::Slack getStartpointWns(const sta::Pin* startpoint_pin) const;
  sta::Slack getStartpointTns(const sta::Pin* startpoint_pin) const;

  // === Directional traversal wrappers ======================================
  // Proxy methods that return either startpoint or endpoint metrics
  sta::Slack getWns() const;  // WNS is the same for both start and endpoints
  sta::Slack getTns(bool use_startpoints, bool use_cone = false) const;
  const sta::Pin* getWorstPin(bool use_startpoints) const;

  // Unified wrapper methods for directional traversal (fanin vs fanout)
  // These dispatch to either endpoint or startpoint methods based on
  // use_startpoints
  void collectViolatingPoints(bool use_startpoints);
  int getMaxPointCount(bool use_startpoints) const;
  void setToPoint(int index, bool use_startpoints);
  sta::Vertex* getCurrentPoint(bool use_startpoints) const;
  const sta::Pin* getCurrentPointPin(bool use_startpoints) const;
  vector<const sta::Pin*> collectViolatorsByDirectionalTraversal(
      bool use_startpoints,
      int point_index,
      sta::Slack slack_threshold,
      ViolatorSortType sort_type);

  // === Tracker-facing query data ===========================================
  // Get all violating pins collected during optimization
  const vector<const sta::Pin*>& getViolatingPins() const
  {
    return violating_pins_;
  }

  // Get pin data for a specific pin (for tracker-style reporting)
  bool getPinData(const sta::Pin* pin,
                  float& load_delay,
                  float& intrinsic_delay) const
  {
    auto it = pin_data_.find(pin);
    if (it != pin_data_.end()) {
      load_delay = it->second.load_delay;
      intrinsic_delay = it->second.intrinsic_delay;
      return true;
    }
    return false;
  }

  // Get effort delays (load and intrinsic) for a pin
  std::pair<sta::Delay, sta::Delay> getEffortDelays(const sta::Pin* pin);

  // === Visited/considered pin tracking =====================================
  // Track endpoints visited during WNS phase
  void markEndpointVisitedInWns(const sta::Pin* endpoint);
  bool wasEndpointVisitedInWns(const sta::Pin* endpoint) const;
  void clearWnsVisitedEndpoints();

  // Track pins considered during optimization (for Slack phase)
  void markPinConsidered(const sta::Pin* pin);
  bool wasPinConsidered(const sta::Pin* pin) const;
  void clearConsideredPins();
  const std::set<const sta::Pin*>& getConsideredPins() const;
  std::vector<const sta::Pin*> getCriticalPinsNeverConsidered();

 private:
  // The unit tests (TestResizerMt) reach the internals through this peer.
  friend class ResizerTestPeer;

  // === Startpoint cache ====================================================
  // A startpoint is a top-level input or a register output, clock pins
  // excluded. The set is fixed for the life of a collector, so it is
  // walked once per init() and later only re-read for slacks: setup
  // repair inserts, resizes, VT-swaps and removes cells, clones gates and
  // swaps pins, and none of that creates or removes a register or a
  // top-level port. Cloning is the case worth naming: CloneGenerator
  // rejects any driver that is not isSingleOutputCombinational(), so a
  // clone never has a register driver and never adds a startpoint.
  //
  // Pins are cached rather than vertices because replacing a register's
  // cell can recreate its vertices; the vertex is looked up again per row.
  struct CachedStartpoint
  {
    const sta::Pin* pin;
    bool drvr_vertex;  // which of a bidirect pin's two vertices this was
  };
  // Walk the whole timing graph for the startpoint set, in graph order.
  void walkStartpoints(std::vector<CachedStartpoint>& startpoints) const;
  // Tripwire for the invariant above: re-walk the graph and compare
  // against the cache. Debug-gated because the walk is the cost the cache
  // exists to avoid; enable with -debug_level RSZ violator_collector 2.
  void checkStartpointCache() const;

  // True while repair is restricted to a `repair_timing -path_group` group,
  // where design wide STA slack covers more than what is being repaired and
  // the group's own endpoints must supply WNS/TNS instead.
  bool restrictedToPathGroup() const { return !resizer_->pathGroup().empty(); }

  // Endpoints violating within the selected path group, with their group
  // slack. Source of the group aware WNS/TNS; empty when unrestricted.
  PathGroupFilter::GroupSlacks group_slacks_;
  // Graph-owned worst path pointer per violating endpoint in the selected
  // group. Filled by refreshGroupSlacks() when enabled and cleared before
  // netlist edits.
  std::unordered_map<const sta::Vertex*, sta::Path*> group_worst_paths_;
  bool cache_group_worst_paths_{false};

  sta::Path* cachedWorstSlackPath(sta::Vertex* endpoint) const;

  // === Pin data maintenance =================================================
  void updatePinData(const sta::Pin* pin, pinData& pd);

  // === Internal collection helpers =========================================
  set<const sta::Pin*> collectPinsByPathEndpoint(const sta::Pin* endpoint_pin,
                                                 size_t paths_per_endpoint = 1);
  // Worst-slack path to an endpoint pin (pure read, nullptr if none).
  sta::Path* worstSlackPathForPin(const sta::Pin* endpoint_pin) const;
  void collectBySlack();
  void collectByPaths(int endPointIndex = 1,
                      int numEndpoints = 1,
                      int numPathsPerEndpoint = 1);

  void sortPins(int numPins = 0,
                ViolatorSortType sort_type
                = ViolatorSortType::SORT_BY_LOAD_DELAY);
  void sortByLoadDelay(float load_delay_threshold = 0.0);
  void sortByWns();
  void sortByLocalTns();
  void sortByHeuristic(float load_delay_threshold = 0.0);
  std::map<const sta::Pin*, sta::Delay> getLocalTns() const;
  sta::Delay getLocalPinTns(const sta::Pin* pin) const;
  void collectExpandedPathDriverTargets(const sta::Path* endpoint_path,
                                        const sta::PathExpanded& expanded,
                                        sta::Slack path_slack,
                                        const sta::Pin* violated_endpoint_pin,
                                        std::vector<Target>& targets) const;
  void collectExpandedPathDriverPins(const sta::PathExpanded& expanded,
                                     set<const sta::Pin*>& pins) const;

  // === Cone traversal helpers ==============================================
  // Helper functions for cone-based collection
  void traverseFaninCone(
      sta::Vertex* endpoint,
      std::vector<std::pair<const sta::Pin*, sta::Slack>>& pins_with_slack,
      sta::Slack slack_threshold = 0.0);
  sta::Slack computeAdaptiveThreshold(
      const std::vector<std::pair<const sta::Pin*, sta::Slack>>&
          pins_with_slack,
      sta::Slack endpoint_slack,
      int& pin_count);
  void collectPinsWithThreshold(
      const std::vector<std::pair<const sta::Pin*, sta::Slack>>&
          pins_with_slack,
      sta::Slack threshold);

  // Read-only setup slack over the paths stored at one endpoint vertex.  Safe
  // to call from worker threads once required times are current.
  sta::Slack endpointPathSlack(sta::Vertex* endpoint) const;
  // Fill slacks with endpointPathSlack() for each endpoint, in parallel when a
  // scan pool was installed.
  void scanEndpointSlacks(const std::vector<sta::Vertex*>& endpoints,
                          std::vector<sta::Slack>& slacks) const;

  // === Shared services ======================================================
  Resizer* resizer_;
  utl::Logger* logger_;
  sta::Sta* sta_;
  sta::Graph* graph_{nullptr};
  // Workers for large read-only endpoint scans, owned by the policy.
  utl::ThreadPool* scan_thread_pool_{nullptr};
  size_t min_parallel_scan_endpoints_{kMinParallelScanEndpoints};

  // Startpoint set for this collector; see walkStartpoints().
  std::vector<CachedStartpoint> startpoints_;
  bool startpoints_collected_ = false;
  sta::Network* network_;
  const sta::MinMax* max_;
  sta::Search* search_{nullptr};
  sta::Sdc* sdc_{nullptr};
  sta::Report* report_{nullptr};
  sta::Scene* scene_{nullptr};
  int dcalc_ap_;
  int lib_ap_;

  // === Collected pin and endpoint data =====================================
  float slack_margin_{0.0f};
  vector<const sta::Pin*> violating_pins_;
  std::map<const sta::Pin*, pinData> pin_data_;
  vector<std::pair<const sta::Pin*, sta::Slack>> violating_endpoints_;
  vector<std::pair<const sta::Pin*, sta::Slack>> violating_startpoints_;
  // Load pins that take the full side-loss weight; cleared at each scan.  With
  // record_crit_path_load_pins_, the scan adds the main worst path of every
  // violating endpoint.  Target collection adds each path it expands, latch
  // D-side segments included, so the set also grows with the endpoints
  // evaluated since the scan.
  mutable std::unordered_set<const sta::Pin*> crit_path_load_pins_;
  // True makes the scan walk the worst path of every violating endpoint so
  // crit_path_load_pins_ covers endpoints beyond the current target chunk.
  bool record_crit_path_load_pins_{false};
  // clockSourceInstances(); init() clears it.
  mutable std::unique_ptr<ClockSourceInstances> clock_sources_;

  // === Endpoint iteration state ============================================
  // Endpoint pass tracking
  int max_passes_per_endpoint_;
  int current_pass_count_{0};
  std::map<const sta::Pin*, int> endpoint_times_considered_;

  // Current endpoint iteration state
  bool iteration_began_{false};
  sta::Vertex* current_endpoint_{nullptr};
  int current_endpoint_index_{0};

  // === Startpoint iteration state ==========================================
  // Current startpoint iteration state
  sta::Vertex* current_startpoint_{nullptr};
  int current_startpoint_index_{0};

  // === Optimization visit tracking =========================================
  // Track endpoints visited during WNS phase (for skipping in TNS phase)
  std::set<const sta::Pin*> wns_visited_endpoints_;

  // Track pins considered during optimization (for Slack phase)
  std::set<const sta::Pin*> considered_pins_;

  // === Adaptive threshold cache ============================================
  // Cached cone threshold for adaptive collection
  sta::Slack cached_cone_threshold_;
  bool needs_threshold_recompute_;
  // Endpoint the cached threshold was computed for
  sta::Vertex* cone_threshold_endpoint_ = nullptr;
};

}  // namespace rsz

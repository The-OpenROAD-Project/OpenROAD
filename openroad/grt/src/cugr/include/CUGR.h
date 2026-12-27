#pragma once

#include <array>
#include <csignal>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AbstractCugrRenderer.h"
#include "grt/GRoute.h"
#include "odb/PtrSetMap.h"
#include "odb/geom.h"

namespace odb {
class dbDatabase;
class dbNet;
class dbITerm;
class dbBTerm;
}  // namespace odb

namespace sta {
class dbSta;
class dbNetwork;
}  // namespace sta

namespace stt {
class SteinerTreeBuilder;
}  // namespace stt

namespace utl {
class Logger;
class ServiceRegistry;
}  // namespace utl

namespace est {
class ParasiticsService;
}  // namespace est

namespace grt {

class Design;
class GridGraph;
class GRNet;
class GRTreeNode;
class BoxT;
class PointT;
struct MazeRouteScratch;

struct Constants
{
  double weight_wire_length = 0.5;
  double weight_via_number = 4.0;
  double weight_short_area = 100.0;

  int min_routing_layer = 1;

  double cost_logistic_slope = 1.0;

  // allowed stem length increase to trunk length ratio
  double max_detour_ratio = 0.25;
  int target_detour_count = 20;

  double via_multiplier = 2.0;
  // Charge vias' flanking wire edges in the congestion model.
  bool via_demand_enabled = true;

  double maze_logistic_slope = 0.5;

  // Scales a critical net's Elmore delay cost; 1 costs the RC delay of one
  // gcell of reference-layer wire driving another.
  double delay_weight = 3.0;

  double pin_patch_threshold = 20.0;
  int pin_patch_padding = 1;
  double wire_patch_threshold = 2.0;
  double wire_patch_inflation_rate = 1.2;

  // Cost multiplier for wires that don't fit an edge, biasing vias to climb to
  // a free layer; 0 disables the gate.
  double congestion_gate_penalty = 4.0;

  bool write_heatmap = false;
};

class CUGR
{
 public:
  CUGR(odb::dbDatabase* db,
       utl::Logger* log,
       utl::ServiceRegistry* service_registry,
       stt::SteinerTreeBuilder* stt_builder,
       sta::dbSta* sta);
  ~CUGR();
  void init(int min_routing_layer,
            int max_routing_layer,
            const odb::PtrSet<odb::dbNet>& clock_nets);
  // Reset per-session netlist state (like FastRouteCore::clear); Tcl-applied
  // configuration survives, and init() rebuilds design_/grid_graph_.
  void clear();
  // Returns the nets an incremental route also moved to relieve overflow.
  std::vector<odb::dbNet*> route(bool incremental);
  // Takes the current overflow as the reference the overflow relief keeps.
  void captureOverflowBaseline();
  // Keeps the overflow relief off a net whose pins here are out of date.
  void markNetStale(odb::dbNet* db_net);
  void write(const std::string& guide_file);
  NetRouteMap getRoutes();
  GRoute getNetRoute(odb::dbNet* db_net);
  void updateDbCongestion();
  // Rewrite the usage of just `tiles` (GCell indices).  Capacity is left
  // alone: rerouting moves demand between edges without changing what they
  // can hold.
  void updateDbCongestionTiles(const std::vector<odb::Point>& tiles);
  // GCells whose reported usage changed since the last odb refresh.
  const std::vector<odb::Point>& getCongestionDirtyTiles() const;
  void clearCongestionDirtyTiles();
  void gcellCongestion(int layer, int x, int y, double& cap, double& use) const;
  // CUGR-native congestion table (GRT-0130): fractional tracks, demand and
  // overflow split into wire vs via-stub shares (proportional attribution);
  // sub-min layers shown as all-zero rows. The caller decides when to print.
  void reportCongestion() const;
  void getITermsAccessPoints(
      odb::dbNet* net,
      odb::PtrMap<odb::dbITerm, odb::Point3D>& access_points);
  void getBTermsAccessPoints(
      odb::dbNet* net,
      odb::PtrMap<odb::dbBTerm, odb::Point3D>& access_points);
  // Developer debug switch. Applied at the next init(); an existing grid
  // keeps its demand model.
  void setViaDemandEnabled(bool enabled)
  {
    constants_.via_demand_enabled = enabled;
  }
  void setCongestionIterations(int iterations)
  {
    congestion_iterations_ = iterations;
  }
  void setSkipLargeFanoutNets(int skip_large_fanout)
  {
    skip_large_fanout_ = skip_large_fanout;
  }
  void setSelectedNets(const std::vector<odb::dbNet*>& nets)
  {
    selected_nets_ = odb::PtrSet<odb::dbNet>(nets.begin(), nets.end());
  }
  void setVerbose(bool verbose) { verbose_ = verbose; }
  void setNumThreads(int num_threads) { num_threads_ = num_threads; }
  void setRoutePostProcess(std::function<void(odb::dbNet*, GRoute&)> fn)
  {
    route_post_process_ = std::move(fn);
  }
  void updateNet(odb::dbNet* net);
  void removeNet(odb::dbNet* net);
  // Transfer removed net tree ownership to preserved net without removing
  // its GridGraph usage. Called at inDbNetPostMerge time. Returns false if
  // the trees cannot be joined; the caller then reroutes the preserved net.
  bool mergeNet(odb::dbNet* preserved_net,
                odb::dbNet* removed_net,
                const std::vector<GSegment>& connection);
  // True if the edge on (layer_index, tile_x, tile_y) has capacity left for
  // db_net's NDR demand on that layer (1.0 for non-NDR nets); the CUGR
  // analog of FastRouteCore::hasAvailableResources.
  bool hasAvailableResources(odb::dbNet* db_net,
                             int layer_index,
                             int tile_x,
                             int tile_y) const;
  // True if a complete jumper -- the wire on layer_index between the tiles
  // plus a two-layer via stack at each endpoint -- fits the headroom of
  // every edge it would charge, accumulating demands that share an edge.
  bool hasJumperResources(odb::dbNet* db_net,
                          int layer_index,
                          int init_tile_x,
                          int init_tile_y,
                          int final_tile_x,
                          int final_tile_y) const;
  // Adopts an externally restored routing (journal restore): rebuilds the
  // net's routing tree from the segments and swaps the grid-graph demand
  // without scheduling a reroute. Returns false if the net must be rerouted.
  bool restoreNetRoute(odb::dbNet* db_net, const GRoute& route);

  const std::vector<int>& getOriginalResources() const;
  void computeCongestionInformation();
  const std::vector<int>& getTotalCapacityPerLayer() const;
  const std::vector<int>& getTotalUsagePerLayer() const;
  const std::vector<int>& getTotalOverflowPerLayer() const;
  const std::vector<int>& getMaxHorizontalOverflows() const;
  const std::vector<int>& getMaxVerticalOverflows() const;

  int totalOverflow();
  void saveCongestion();

  // GUI stage-by-stage topology debug for one net (global_route_debug).
  void initDebugRenderer(std::unique_ptr<AbstractCugrRenderer> renderer);
  AbstractCugrRenderer* getDebugRenderer() const;
  void setDebugNet(odb::dbNet* net, const CugrDebugStages& stages);

 private:
  // True if (layer_0, tile_x, tile_y) indexes an existing grid edge.
  bool isEdgeInGrid(int layer_0, int tile_x, int tile_y) const;
  // Refresh net slacks and criticalities, and demote non-critical nets so
  // the next stage routes critical nets first. Incremental routing skips this
  // because setInitialNetSlacks() refreshes once and later stages do not
  // update parasitics.
  void updateCriticalNets();
  // Set each net's criticality from its slack relative to the worst slack;
  // call before demotion overwrites the slacks.
  void updateCriticality();
  // Per-layer wire and via RC from the parasitics estimator, for the delay
  // cost.
  void initLayerRC();
  // Refresh every net's slack; runs the full parasitics estimate once per
  // route(), then re-estimates only the collected rerouted nets.
  void updateNetSlacks();
  // Collect nets a stage rerouted so the next slack sweep re-estimates
  // their parasitics; call after the stage's reroute loop.
  void collectReroutedNets(const std::vector<int>& net_indices);
  // Re-estimate parasitics for the collected rerouted nets, then clear the
  // set.
  void updateReroutedParasitics(est::ParasiticsService& estimator);
  // Re-estimate every dirty net's parasitics, leaving the dirty list intact.
  void refreshDirtyParasitics(est::ParasiticsService& estimator);
  // Refresh the slack of the given nets from STA, without re-extracting
  // parasitics (incremental scope).
  void refreshNetSlacks(const std::vector<int>& net_indices);
  // Set every net's slack from STA: one timing update for the sweep, then
  // the slacks read from the timing graph in parallel.
  void updateAllNetSlacks();
  // Push nets with zero criticality to the back of the default ordering by
  // maxing their slack, so they order by size alone.
  void demoteNonCriticalNets();
  float getNetSlack(odb::dbNet* net);
  // Criticality for a net incremental routing has not seen before: that of
  // the net feeding its driver, looking through buffers and inverters that
  // are new as well. Zero when the driver is any other cell.
  float upstreamCriticality(odb::dbNet* db_net) const;
  void setInitialNetSlacks(const std::vector<int>& net_indices);
  // Builds a routing tree spanning the segments' gcells; nullptr if the
  // segments are malformed or disconnected.
  std::shared_ptr<GRTreeNode> buildTreeFromRoute(const GRoute& route) const;
  // Debug (set_debug_level GRT verify_demand 1): recompute grid-graph demand
  // from every committed tree and report drift from the tracked demand.
  void verifyDemandConsistency(const char* tag);

  /**
   * @brief Computes per-layer NDR demand / cost multipliers for a net.
   *
   * Per-layer formula matches FastRoute's
   * `GlobalRouter::computeUserLayerNdr` shape:
   *   `ndr_pitch  = ndr_width / 2 + ndr_spacing + default_width / 2`
   *   `factor[l]  = max(1.0, ndr_pitch / default_pitch)`
   *
   * @param db_net The net whose NDR (if any) we are reading.
   *
   * @returns Vector of length `grid_graph_->getNumLayers()`; entry
   *          `l` is the factor on layer `l`, or 1.0 on layers
   *          without an NDR rule (and for nets that carry no NDR
   *          at all).
   */
  std::vector<double> computeNdrCosts(odb::dbNet* db_net) const;

  std::vector<int> computeNdrWidths(odb::dbNet* db_net) const;
  /**
   * @brief Builds the rip-up set: the nets with a positive relief score.
   *
   * @param net_indices Output: cleared and refilled with the selected
   *                    net indices.
   * @param threshold   Per-edge utilization cutoff in [0.0, 1.0]
   *                    (default 1.0 = strict overflow).
   */
  void updateCongestedNets(std::vector<int>& net_indices,
                           double threshold = 1.0);

  void patternRoute(std::vector<int>& net_indices);
  // Re-route every net with negative slack once the first routes are timed,
  // so the delay cost moves it to faster layers.
  void patternRouteCritical(std::vector<int>& net_indices);
  void patternRouteWithDetours(std::vector<int>& net_indices);
  // How a rip-up and reroute pass treats its nets; the relief alters it.
  struct RerouteOptions
  {
    // Per net index, finite for a relief neighbor: the longest planar route,
    // in gcells, its reroute may leave; it also must lower overflow.
    std::vector<double> relief_max_length;
  };
  // iterativeRRR re-enters this stage, so the caller labels the debug dump.
  // Rolls back the reroutes its accept test rejects; returns the accepted
  // reroutes' total overflow change (<= 0 up to the test's float slack).
  double mazeRoute(std::vector<int>& net_indices,
                   CugrStage stage,
                   int iteration,
                   const RerouteOptions& options);

  // Debug print after a maze pass: the total overflow (group rrr).
  void debugPass(const char* stage, int iteration = -1);
  /**
   * @brief Stage 5 — iterative rip-up and re-route.
   *
   * Wraps the maze stage in a loop that sharpens the logistic cost
   * slope each pass (so `PatternRoute` and the maze cost surface
   * penalise full edges more aggressively) and reroutes the nets whose
   * removal relieves overflow (`updateCongestedNets`).
   *
   * Early-exits when the integer overflow metric (`totalOverflow()`)
   * is already zero, so designs that finished stage 4 clean pay no
   * cost. Stops after two passes in a row that each remove less than one
   * track, unless a congested NDR net still awaits its soft-NDR demotion.
   * Emits `GRT-0117` per iteration and, in full route only when overflow
   * remains, `GRT-0124` on that stop and `GRT-0118` when the loop ends
   * (incremental defers to the session-end `GRT-0128`).
   *
   * @param net_indices Reused scratch buffer (cleared on entry by
   *                    `updateCongestedNets`).
   * @param options     How each pass treats its nets (`RerouteOptions`).
   */
  void iterativeRRR(std::vector<int>& net_indices,
                    const RerouteOptions& options);
  // Incremental: reroutes the nets sharing added overflow; returns those moved.
  std::vector<int> relieveIncrementalOverflow();
  // A routing edge as (layer, x, y), as GridGraph::collectTreeEdges lists it.
  using EdgeId = std::array<int, 3>;
  // An edge's overflow above the baseline: what incremental calls added.
  double addedOverflow(const EdgeId& edge) const;
  // The edges of the nets' trees that carry added overflow, sorted.
  std::vector<EdgeId> findCongestedEdges(
      const std::vector<int>& net_indices) const;
  // Added overflow summed over the edges.
  double sumAddedOverflow(const std::vector<EdgeId>& edges) const;
  // Routed nets outside the candidates that use an edge, near its gcell.
  std::vector<int> findNetsOnCongestedEdges(
      const std::vector<EdgeId>& edges,
      const std::vector<char>& is_candidate);
  // Marks a net's routing tree for tile index refresh before the next
  // findNetsOnCongestedEdges() lookup.
  void markReliefIndexDirty(int net_index);
  // Builds or incrementally refreshes the coarse-tile relief index.
  void refreshReliefIndex();
  // Inserts one net's routing tree into the coarse-tile relief index.
  void indexNetIntoReliefTiles(int net_index);
  // Brute-force reference for findNetsOnCongestedEdges (debug self-check).
  std::vector<int> findNetsOnCongestedEdgesBruteForce(
      const std::vector<EdgeId>& edges,
      const std::vector<char>& is_candidate) const;
  // Worst slack first, then smallest bounding box.
  void sortNetIndices(std::vector<int>& net_indices) const;
  // Order for passes that reroute one net at a time against all others:
  // non-critical nets largest first, then critical nets, worst slack last.
  void sortRerouteIndices(std::vector<int>& net_indices) const;
  // sortNetIndices for incremental routing, else sortRerouteIndices.
  void sortForReroute(std::vector<int>& net_indices) const;
  void getGuides(const GRNet* net,
                 std::vector<std::pair<int, grt::BoxT>>& guides);
  // Append net's routing tree to route as GRoute segments.
  void buildNetRoute(const GRNet* net, GRoute& route) const;
  int gridlineCenter(int dimension, int index) const;
  void printStatistics() const;

  // Tile classification for debugCongestion2D.
  struct Congestion2D
  {
    double total_3d_overflow = 0.0;
    double total_2d_overflow = 0.0;
    int tiles_3d_only = 0;
    int tiles_2d = 0;
  };
  Congestion2D computeCongestion2D() const;

  /**
   * @brief Diagnoses whether residual overflow is spreadable.
   *
   * For each `(direction, x, y)` tile, sums capacity and demand across
   * all same-direction routing layers and classifies the tile:
   *
   *   - **2D-aggregate overflow** (`sum_demand > sum_capacity`): true
   *     planar congestion — no layer-assignment policy can avoid it.
   *   - **3D-only overflow** (per-layer overflow but the aggregate has
   *     slack): some same-direction layer at the same tile still has
   *     unused capacity. The router could in principle redistribute
   *     the demand there.
   *
   * Reports `3D overflow / 2D-aggregate / spreadable = 3D − 2D` (the
   * gap is the upper bound on how much overflow a perfect layer
   * assignment could clear). Gated on `debugPrint(GRT, "rrr_2d", 1)`,
   * so default builds pay only the gate check. Enable via Tcl with
   * `set_debug_level GRT rrr_2d 1`.
   */
  void debugCongestion2D() const;

  // Per-stage GUI debug state; renderer stays null unless the GUI is up.
  struct Debug
  {
    std::unique_ptr<AbstractCugrRenderer> renderer;
    odb::dbNet* net = nullptr;
    CugrDebugStages stages;
  };
  Debug debug_;

  bool debugStageEnabled(CugrStage stage) const;
  // Stage-boundary hook: logs the net's slack, and draws/pauses under a GUI.
  void debugNetTopology(CugrStage stage, int iteration);
  // The logging half of the hook; needs no GUI.
  void reportDebugNetSlack(const GRNet* net, CugrStage stage, int iteration);
  // Refresh parasitics as the next stage would, so the slack is current.
  void refreshParasiticsForDebug();
  // True if a liberty library is loaded and the SDC defines a clock, i.e.
  // slacks are meaningful.
  bool hasTiming() const;

  std::unique_ptr<Design> design_;
  std::unique_ptr<GridGraph> grid_graph_;
  std::vector<int> net_indices_;
  std::vector<std::unique_ptr<GRNet>> gr_nets_;
  std::unordered_map<odb::dbNet*, GRNet*> db_net_map_;
  // Nets merged into a survivor; removeNet() must NOT remove their GridGraph
  // usage.
  std::unordered_set<odb::dbNet*> merged_nets_;

  odb::dbDatabase* db_;
  utl::Logger* logger_;
  utl::ServiceRegistry* service_registry_;
  stt::SteinerTreeBuilder* stt_builder_;
  sta::dbSta* sta_;

  Constants constants_;

  int area_of_pin_patches_ = 0;
  int area_of_wire_patches_ = 0;

  int congestion_iterations_ = 5;
  int skip_large_fanout_ = std::numeric_limits<int>::max();
  odb::PtrSet<odb::dbNet> selected_nets_;
  bool verbose_ = true;
  int num_threads_ = 1;

  // Suppresses the global parasitics re-estimate during incremental routing.
  bool incremental_routing_ = false;
  // True once route() has done its one full parasitics estimate.
  bool full_slack_update_done_ = false;
  // Nets rerouted since the last slack sweep re-estimated their parasitics.
  std::vector<int> parasitics_dirty_nets_;
  // Dirty-net set for the current incremental pass; scopes congestion checks.
  std::vector<int> incremental_candidates_;
  // Per-edge overflow at the last captureOverflowBaseline; relief ignores it.
  std::vector<std::pair<EdgeId, double>> overflow_baseline_;

  // Indexes routed net trees in 2x2 gcell tiles for findNetsOnCongestedEdges().
  // Built lazily on the first overflow relief entry.
  struct ReliefIndex;
  std::unique_ptr<ReliefIndex> relief_index_;

  std::vector<int> nets_to_route_;
  std::function<void(odb::dbNet*, GRoute&)> route_post_process_;
  // Reusable sparse-graph and Dijkstra scratch buffers across mazeRoute calls.
  std::unique_ptr<MazeRouteScratch> maze_scratch_;
};

}  // namespace grt

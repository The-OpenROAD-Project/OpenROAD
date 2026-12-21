#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "CUGR.h"
#include "Design.h"
#include "GRTree.h"
#include "Layers.h"
#include "geo.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "odb/pinGeometry.h"
#include "robin_hood.h"

namespace grt {

using CapacityT = double;
class GRNet;

template <typename Type>
class GridGraphView : public std::vector<std::vector<std::vector<Type>>>
{
 public:
  bool check(const PointT& u, const PointT& v) const
  {
    static_assert(std::is_same_v<Type, bool>, "Template argument must be bool");
    assert(u.x() == v.x() || u.y() == v.y());
    if (u.y() == v.y()) {
      const auto [l, h] = std::minmax({u.x(), v.x()});
      for (int x = l; x < h; x++) {
        if ((*this)[MetalLayer::H][x][u.y()]) {
          return true;
        }
      }
    } else {
      const auto [l, h] = std::minmax({u.y(), v.y()});
      for (int y = l; y < h; y++) {
        if ((*this)[MetalLayer::V][u.x()][y]) {
          return true;
        }
      }
    }
    return false;
  }

  Type sum(const PointT& u, const PointT& v) const
  {
    static_assert(std::is_integral_v<Type> || std::is_floating_point_v<Type>,
                  "Template argument must be integral or floating point");
    assert(u.x() == v.x() || u.y() == v.y());
    Type res = 0;
    if (u.y() == v.y()) {
      const auto [l, h] = std::minmax({u.x(), v.x()});
      for (int x = l; x < h; x++) {
        res += (*this)[MetalLayer::H][x][u.y()];
      }
    } else {
      const auto [l, h] = std::minmax({u.y(), v.y()});
      for (int y = l; y < h; y++) {
        res += (*this)[MetalLayer::V][u.x()][y];
      }
    }
    return res;
  }
};

struct AccessPoint
{
  PointT point;
  IntervalT layers;
  bool operator==(const AccessPoint& ap) const
  {
    return point == ap.point && layers == ap.layers;
  }
};

struct PointTHash
{
  std::size_t operator()(const PointT& point) const
  {
    return robin_hood::hash_int((static_cast<uint64_t>(point.x()) << 32)
                                | static_cast<uint32_t>(point.y()));
  }
};

// Selected access cell -> union of the fixed layer intervals of the pins
// that share it, so the routing tree honors every pin's connection layers.
using AccessPointMap = robin_hood::unordered_map<PointT, IntervalT, PointTHash>;

struct GraphEdge
{
  CapacityT getResource() const { return capacity - demand; }

  CapacityT capacity{0};
  CapacityT demand{0};
  // Always holds the multiplier 1.0 logistic (1.0 when capacity < 1) so
  // queries at multiplier 1.0 never call exp().
  double logistic_val{1.0};
};

class GridGraph
{
 public:
  GridGraph(const Design* design,
            const Constants& constants,
            utl::Logger* logger);
  int getLibDBU() const { return lib_dbu_; }
  int getM2Pitch() const { return m2_pitch_; }
  int getNumLayers() const { return num_layers_; }
  int getSize(int dimension) const { return (dimension ? y_size_ : x_size_); }
  int getXSize() const { return x_size_; }
  int getYSize() const { return y_size_; }
  std::string getLayerName(int layer_index) const
  {
    return layer_names_[layer_index];
  }
  int getLayerDirection(int layer_index) const
  {
    return layer_directions_[layer_index];
  }

  uint64_t hashCell(const GRPoint& point) const
  {
    return ((uint64_t) point.getLayerIdx() * x_size_ + point.x()) * y_size_
           + point.y();
  };
  int getGridline(const int dimension, const int index) const
  {
    return gridlines_[dimension][index];
  }
  BoxT getCellBox(PointT point) const;
  BoxT rangeSearchCells(const BoxT& box) const;
  const GraphEdge& getEdge(const int layer_index,
                           const int x,
                           const int y) const
  {
    return graph_edges_[edgeSlot(layer_index, x, y)];
  }

  CapacityT getInitialEdgeCapacity(int layer_index, int x, int y) const
  {
    const int direction = layer_directions_[layer_index];
    const int perp = (direction == MetalLayer::H) ? y : x;
    return grid_tracks_[layer_index][perp];
  }

  const std::vector<int>& getOriginalResources() const
  {
    return original_resources_per_layer_;
  }
  void computeCongestionInformation();
  const std::vector<int>& getTotalCapacityPerLayer() const
  {
    return cap_per_layer_;
  }
  const std::vector<int>& getTotalUsagePerLayer() const
  {
    return usage_per_layer_;
  }
  const std::vector<int>& getTotalOverflowPerLayer() const
  {
    return overflow_per_layer_;
  }
  const std::vector<int>& getMaxHorizontalOverflows() const
  {
    return max_h_overflow_;
  }
  const std::vector<int>& getMaxVerticalOverflows() const
  {
    return max_v_overflow_;
  }

  int getEdgeLength(int direction, int edge_index) const;

  /**
   * @brief Returns the cost of placing a wire segment from u to v.
   *
   * `net_factor` scales the per-net demand seen by the logistic
   * penalty so NDR nets pay proportionally to their wider footprint.
   * The caller is responsible for looking up the layer-specific
   * factor (`GRNet::getNdrCost(layer_index)`).
   *
   * @param layer_index 0-based routing layer.
   * @param u           Segment start in gcell coordinates.
   * @param v           Segment end in gcell coordinates.
   * @param net_factor  Per-net, per-layer demand multiplier.
   *                    Default 1.0 = no NDR.
   *
   * Must be called serially when `getCostMultiplier() != 1.0` because it
   * populates a mutable logistic cache.
   *
   * @returns Wire cost in the same units as the maze's cost view.
   */
  CostT getWireCost(int layer_index,
                    PointT u,
                    PointT v,
                    double net_factor = 1.0) const;

  CostT getUnitViaCost() const { return unit_via_cost_; }
  // Unit cost of the via between `layer_index` and `layer_index + 1`,
  // scaled by the larger NDR factor of the two layers in `net_costs`.
  CostT getUnitViaCost(int layer_index,
                       const std::vector<double>& net_costs) const;

  // Congestion cost of the pad a via stack spanning [low, high] at `loc`
  // puts on `layer`'s flanking edges (see forEachStackFlankEdgeImpl).
  // Must be called serially when `getCostMultiplier() != 1.0` because
  // `getWireCost` populates a mutable logistic cache.
  CostT getStackPadCost(int layer,
                        int low,
                        int high,
                        PointT loc,
                        const std::vector<double>& net_costs) const;

  // Per routing layer: wire resistance (ohm/DBU) and capacitance (F/DBU) at
  // the default width, and the resistance (ohm) of the via above. All zero
  // disables the delay cost.
  void setLayerRC(std::vector<double> res_per_dbu,
                  std::vector<double> cap_per_dbu,
                  std::vector<double> via_res);
  bool hasDelayModel() const { return delay_norm_ > 0.0; }
  // Wire capacitance (F/DBU) for estimating unrouted downstream wire.
  double getRefCapPerDbu() const { return ref_cap_per_dbu_; }
  // Elmore delay cost of a wire u->v on `layer_index`, scaled by
  // `criticality`: its resistance driving its own cap and `load` (F) beyond
  // v, plus `driver_res` (ohm) driving its cap. `wire_width` 0 is the
  // default width. The edges where the wire lacks a track of headroom
  // (demand `net_factor`) are priced with the slowest RC in its direction, so
  // filling a fast layer earns no delay benefit there.
  CostT getWireDelayCost(int layer_index,
                         PointT u,
                         PointT v,
                         int wire_width,
                         double net_factor,
                         double load,
                         double driver_res,
                         float criticality) const;
  // Delay cost of the via from `lower_layer` to `lower_layer + 1` driving
  // `load` (F), scaled by `criticality`.
  CostT getViaDelayCost(int lower_layer, double load, float criticality) const;
  // Planar distance (DBU) between two gcell centers.
  int getDistance(PointT u, PointT v) const;

  int getTreeLength(const std::shared_ptr<GRTreeNode>& tree) const;

  /**
   * @brief Sets the multiplier applied to the congestion cost.
   *
   * Scales the congestion cost height and the slopes
   * `constants_.cost_logistic_slope` and `constants_.maze_logistic_slope`
   * in `congestionCost`, shared by `getWireCost` and the wire-cost views.
   * Used by CUGR's iterative RRR loop to raise the congestion cost between
   * iterations. The default value 1.0 leaves the cost surface unchanged.
   * While the multiplier is not 1.0, `getWireCost` and `getStackPadCost`
   * populate a mutable cache and must be called serially.
   *
   * @param m New multiplier value. Must be > 0.
   */
  void setCostMultiplier(double m);
  double getCostMultiplier() const { return cost_multiplier_; }

  // Misc
  AccessPointMap selectAccessPoints(GRNet* net) const;

  // Methods for updating demands - Public API.

  /**
   * @brief Adds the demand of a routing tree to every edge and via
   *        it covers.
   *
   * Each segment's demand is scaled by the layer's NDR cost from
   * `net_costs` (1.0 on layers without a rule, or when the vector
   * is empty).
   *
   * @param tree      Routing tree to commit.
   * @param net_costs Per-layer NDR cost vector. Empty = no NDR.
   */
  void addTreeUsage(const std::shared_ptr<GRTreeNode>& tree,
                    const std::vector<double>& net_costs = {},
                    bool adopted = false);
  // Net-aware forms: the tree, NDR costs and adopted mark all
  // travel with the net, so adopt/release sites cannot disagree.
  void addTreeUsage(const GRNet& net);
  void removeTreeUsage(const GRNet& net);
  // Adds or removes the net in one pass and returns the net overflow change on
  // its touched edges at or above min_routing_layer.
  double addTreeUsageWithDelta(const GRNet& net);
  double removeTreeUsageWithDelta(const GRNet& net);

  /**
   * @brief Removes the demand previously added for a routing tree.
   *
   * The caller must supply the same `net_costs` that were used when
   * the tree's demand was added so it is now subtracted exactly.
   *
   * @param tree      Routing tree to rip up.
   * @param net_costs Per-layer NDR cost vector. Empty = no NDR.
   */
  void removeTreeUsage(const std::shared_ptr<GRTreeNode>& tree,
                       const std::vector<double>& net_costs = {},
                       bool adopted = false);

  // Returns true if and only if removing the net relieves an edge above
  // threshold outside pin access. Callers reuse stack as scratch to avoid
  // allocations.
  bool hasRelief(const GRNet& net,
                 double threshold,
                 std::vector<const GRTreeNode*>& stack) const;
  // The (layer, x, y) edges the net's tree occupies, each once and sorted.
  void collectTreeEdges(const GRNet& net,
                        std::vector<std::array<int, 3>>& edges) const;
  // Demand above capacity on one (layer, x, y) edge, 0 when it fits.
  CapacityT edgeOverflow(const std::array<int, 3>& edge) const;
  // Overflow on the given edges under the current demand.
  double sumOverflow(const std::vector<std::array<int, 3>>& edges) const;
  // True if any edge charged by net's routing tree at or above
  // min_routing_layer has stamp in edge_stamp, indexed by edgeFlatIndex.
  bool treeUsesStampedEdge(const GRNet& net,
                           const std::vector<int>& edge_stamp,
                           int stamp) const;
  // Overflowed (layer, x, y) edges with their overflow, sorted by edge.
  std::vector<std::pair<std::array<int, 3>, CapacityT>> overflowedEdges() const;

  // Debug: snapshot/restore per-edge demand for consistency checks.
  std::vector<std::vector<std::vector<CapacityT>>> snapshotDemand() const;
  // GCells whose reported usage changed since the last odb refresh, recorded
  // where the demand was written rather than inferred from routes.
  const std::vector<odb::Point>& getCongestionDirtyTiles() const
  {
    return congestion_dirty_tiles_;
  }
  void clearCongestionDirtyTiles();
  void markAllCongestionTiles();

  void restoreDemand(
      const std::vector<std::vector<std::vector<CapacityT>>>& snap);

  // Accumulates a tree's via-stub demand into a flat [layer][x][y] map
  // (see edgeFlatIndex), mirroring commitTree's deposits; used to attribute
  // demand for reporting.
  void accumulateViaDemand(const std::shared_ptr<GRTreeNode>& tree,
                           const std::vector<double>& net_costs,
                           std::vector<CapacityT>& via_demand) const;

  size_t edgeFlatIndex(const int layer, const int x, const int y) const
  {
    return (static_cast<size_t>(layer) * x_size_ + x) * y_size_ + y;
  }

  // Non-template forEachStackFlankEdgeImpl for callers outside GridGraph.cpp.
  void forEachStackFlankEdge(
      int low,
      int high,
      PointT loc,
      const std::vector<double>& net_costs,
      const std::function<void(int, PointT, CapacityT, double)>& fn) const;

  // Enumerate the lower cells of the preferred-direction edges a wire from
  // u to v occupies on `layer_index` — the cells commitTree charges.
  void forEachWireEdge(int layer_index,
                       PointT u,
                       PointT v,
                       const std::function<void(PointT)>& fn) const;

  // Checks
  bool checkOverflow(int layer_index, int x, int y) const
  {
    return getEdge(layer_index, x, y).getResource() < 0.0;
  }
  std::string getPythonString(
      const std::shared_ptr<GRTreeNode>& routing_tree) const;

  // 2D maps
  void extractBlockageView(GridGraphView<bool>& view) const;
  void extractCongestionView(
      GridGraphView<bool>& view) const;  // 2D overflow look-up table
  void extractWireCostView(GridGraphView<CostT>& view) const;

  /**
   * @brief Builds a 2D wire-cost view tailored to one NDR net.
   *
   * For NDR nets, restricts each edge on the best single-layer headroom
   * `max_l (capacity_l - demand_l)` and subtracts `(net_factor - 1)`.
   * This prevents a 2D-vs-3D mismatch in which summed capacity hides
   * per-layer granularity: an NDR wire with `net_factor` tracks
   * worth of footprint can't span 3D layers, so an edge with
   * `net_factor` free tracks spread across `net_factor` layers must
   * not be reported as routable.`net_factor == 1` (empty `net_costs`)
   * reproduces the default summed view exactly.
   *
   * @param view       Output cost map (2 * x_size * y_size).
   * @param net_costs  Per-layer NDR factor; empty / all-1.0 = no NDR.
   */
  void extractWireCostView(GridGraphView<CostT>& view,
                           const std::vector<double>& net_costs) const;
  // Returns the persistent NDR-blind 2D wire-cost view for the current
  // cost_multiplier_, building a slot lazily on first use and refreshing only
  // cells whose demand changed since that slot's last call.
  const GridGraphView<CostT>& defaultWireCostView();

  // For visualization
  void write(const std::string& heatmap_file = "heatmap.txt") const;

 private:
  void markCongestionTile(int layer_index, int x, int y);
  // GCells whose reported usage changed since the last odb refresh, with a
  // per-tile flag alongside so the list dedupes without a hash lookup.
  std::vector<odb::Point> congestion_dirty_tiles_;
  std::vector<bool> congestion_tile_marked_;

  // Per-direction inputs of the 2D wire-cost view (extractWireCostView).
  struct WireCostViewContext
  {
    std::array<std::vector<int>, 2> layers;
    std::array<CostT, 2> unit_length_short_cost;
    std::array<double, 2> net_factor;
  };
  WireCostViewContext makeWireCostViewContext(
      const std::vector<double>& net_costs) const;
  // Record a 2D wire-cost cell to refresh on the next defaultWireCostView().
  void markWireCostCell(int layer_index, int x, int y);
  size_t wireCostCellIndex(int direction, int x, int y) const
  {
    return (static_cast<size_t>(direction) * x_size_ + x) * y_size_ + y;
  }
  // Cost of one 2D edge, shared by the full and incremental extraction.
  CostT wireCostViewCell(const WireCostViewContext& context,
                         int direction,
                         int x,
                         int y) const;
  IntervalT rangeSearchGridlines(int dimension,
                                 const IntervalT& loc_interval) const;
  // Find the gridlines_ within [locInterval.low, locInterval.high]
  IntervalT rangeSearchRows(int dimension, const IntervalT& loc_interval) const;
  // Find the rows/columns overlapping with [locInterval.low, locInterval.high]

  // Utility functions for cost calculation
  CostT getUnitLengthWireCost() const { return unit_length_wire_cost_; }
  // CostT getUnitViaCost() const { return unit_via_cost_; }
  CostT getUnitLengthShortCost(int layer_index) const
  {
    return unit_length_short_costs_[layer_index];
  }
  std::vector<AccessPoint> translateAccessPointsToGrid(
      const std::vector<odb::dbAccessPoint*>& ap,
      const odb::Point& inst_location) const;
  AccessPoint selectAccessPoint(
      const std::vector<AccessPoint>& access_points) const;
  // Select APs from DRT-created ODB access points; returns the pin indices
  // that have none, for the shape-derived fallback.
  std::vector<int> findODBAccessPoints(
      GRNet* net,
      AccessPointMap& selected_access_points) const;
  // Shape-derived AP selection for one pin: pick the most accessible cell
  // closest to the net center among the cells the pin shapes touch.
  void selectShapeAccessPoint(GRNet* net,
                              int pin_idx,
                              AccessPointMap& selected_access_points) const;

  double logistic(const CapacityT& input, double slope) const;
  // Free tracks in reference-pitch tracks for the congestion logistic. The
  // last free track counts as one on every layer, so a nearly full coarse
  // layer is priced like any other.
  CapacityT scaledResource(int layer_index, CapacityT resource) const;
  // Congestion cost term: `base` scaled by the RRR multiplier and the logistic.
  CostT congestionCost(CostT base,
                       CapacityT capacity,
                       CapacityT resource,
                       double slope) const;
  CostT getWireCost(int layer_index,
                    PointT lower,
                    CapacityT demand = 1.0,
                    double net_factor = 1.0) const;

  // Methods for updating demands - Internal Implementation.
  // Single-layer commits take a per-layer `net_factor` (a scalar);
  // multi-layer commits take a per-layer NDR cost vector so they
  // can look up each layer's factor as they walk the tree / via
  // stack. Empty vectors mean "no NDR" (1.0 everywhere).
  void commit(int layer_index,
              PointT lower,
              CapacityT demand,
              double net_factor = 1.0);
  void commitTree(const std::shared_ptr<GRTreeNode>& tree,
                  bool rip_up = false,
                  const std::vector<double>& net_costs = {},
                  bool adopted = false);
  double commitTreeWithDelta(const GRNet& net, bool rip_up);
  // Track length of the pad a via stack spanning [low, high] puts on
  // `layer`: the end pads on `low` and `high`, and on intermediate layers
  // the larger of the overlapping pads of the vias below and above.
  double stackPadLength(int layer, int low, int high) const;
  // Defined in GridGraph.cpp; all instantiations live there.
  template <typename F>
  void forEachFlankEdge(int layer, PointT loc, F&& fn) const;
  // Enumerates the flanking edges the stack pad on `layer` deposits demand
  // on: fn(edge_lower_point, demand, layer_factor). No callbacks when via
  // demand is disabled; via counts/costs stay separate.
  template <typename F>
  void forEachPadFlankEdge(int layer,
                           int low,
                           int high,
                           PointT loc,
                           const std::vector<double>& net_costs,
                           F&& fn) const;
  // Enumerates the flanking edges a via stack spanning layers [low, high] at
  // `loc` deposits demand on, one pad per layer (a single via is a stack of
  // one): fn(l, edge_lower_point, demand, layer_factor).
  template <typename F>
  void forEachStackFlankEdgeImpl(int low,
                                 int high,
                                 PointT loc,
                                 const std::vector<double>& net_costs,
                                 F&& fn) const;
  // Enumerates a tree's via columns: its via edges at each (x, y) merged
  // into maximal stacks wherever their layer spans overlap or touch, so a
  // stack split across tree edges still puts one pad on each layer:
  // fn(loc, low, high).
  template <typename F>
  void forEachViaColumnImpl(const std::shared_ptr<GRTreeNode>& tree,
                            F&& fn) const;
  // Visits each wire edge and wrong-way cell a tree commits, once each.
  template <typename F>
  void forEachTreeWireEdgeImpl(const std::shared_ptr<GRTreeNode>& tree,
                               bool adopted,
                               F&& fn) const;
  // Flank edges a wrong-way wire through `cell` loads: fn(edge, demand).
  template <typename F>
  void forEachWrongWayFlankEdgeImpl(int layer_index, PointT cell, F&& fn) const;
  template <typename F>
  void forEachWireEdgeImpl(int layer_index, PointT u, PointT v, F&& fn) const;
  // What a tree charges an edge for.
  enum class DemandKind
  {
    kWire,      // a wire along the layer's preferred direction
    kWrongWay,  // the pad of an adopted wrong-way wire on its flanking edges
    kViaPad     // the pad of a via stack on its flanking edges
  };
  // One edge charge of a tree.
  struct TreeDemand
  {
    int layer;
    PointT edge;       // the edge's lower gcell
    CapacityT demand;  // before the layer's NDR factor
    double factor;     // the layer's NDR factor
    DemandKind kind;
    PointT source;  // the gcell of the wire or the via stack
  };
  void checkWireMinLayer(const TreeDemand& charge) const;
  // Visits each edge charge commitTree deposits for a tree, in its order:
  // the wires, the wrong-way pads, then the via pads.
  template <typename F>
  void forEachTreeDemandImpl(const std::shared_ptr<GRTreeNode>& tree,
                             bool adopted,
                             const std::vector<double>& net_costs,
                             F&& fn) const;

  utl::Logger* logger_;
  const std::vector<std::vector<int>> gridlines_;
  std::vector<std::vector<int>> grid_centers_;
  std::vector<std::string> layer_names_;
  std::vector<int> layer_directions_;

  const int lib_dbu_;
  const int m2_pitch_;

  const int num_layers_;
  const int x_size_;
  const int y_size_;

  const Design* design_;
  // Pad and macro outlines, cached by the const access point selection.
  mutable odb::InstOutlines inst_outlines_;

  // Unit costs
  CostT unit_length_wire_cost_;
  CostT unit_via_cost_;
  std::vector<CostT> unit_length_short_costs_;
  // The NDR-blind context of the shared 2D view; fixed once the grid exists.
  WireCostViewContext default_view_context_;
  // One cached NDR-blind 2D wire-cost view for a single cost_multiplier_.
  static constexpr int kMaxCachedWireCostViews = 8;
  struct CachedWireCostView
  {
    double cost_multiplier = 0.0;
    GridGraphView<CostT> view;
    std::vector<std::array<int, 3>> dirty_cells;
  };
  // Lazily populated per-multiplier views (up to 8 slots, indexed by the bit
  // positions in wire_cost_dirty_mask_ and active_wire_cost_mask_).
  std::vector<CachedWireCostView> wire_cost_views_;
  std::vector<uint8_t> wire_cost_dirty_mask_;
  uint8_t active_wire_cost_mask_ = 0;
  int next_wire_cost_evict_slot_ = 0;

  size_t edgeSlot(const int layer, const int x, const int y) const
  {
    const size_t base
        = static_cast<size_t>(layer) * static_cast<size_t>(x_size_) * y_size_;
    if (layer_directions_[layer] == MetalLayer::H) {
      return base + static_cast<size_t>(y) * x_size_ + x;
    }
    return base + static_cast<size_t>(x) * y_size_ + y;
  }
  GraphEdge& edgeRef(const int layer, const int x, const int y)
  {
    return graph_edges_[edgeSlot(layer, x, y)];
  }
  double computeEdgeLogistic(int layer_index,
                             const GraphEdge& edge,
                             double multiplier) const;
  void refreshEdgeLogistic(int layer_index, GraphEdge& edge) const;
  void refreshAllEdgeLogistics();
  // Must run serially. Lazily caches logistics when `cost_multiplier_ != 1.0`.
  double rrrEdgeLogistic(int layer_index,
                         size_t slot,
                         const GraphEdge& edge) const;
  // Advances the generation counter to invalidate the cache in constant time.
  void invalidateRrrLogistics();
  // Verifies cached default and RRR logistics match direct evaluation.
  void verifyLogisticCache() const;

  // Flat storage keeps consecutive edges along a layer's preferred routing
  // direction (x for horizontal, y for vertical) contiguous in memory.
  std::vector<GraphEdge> graph_edges_;
  // Per-layer initial track count keyed by perpendicular index
  // (row for H layers, column for V layers). Used to recover the
  // pre-blockage / pre-adjustment capacity of each edge.
  std::vector<std::vector<int>> grid_tracks_;
  // Per-layer capacity sums captured before user-defined adjustments are
  // applied (i.e. only blockage reductions are accounted for). Used by
  // resource reporting so that the report can show the reduction from
  // user adjustments analogous to FastRoute's real_cap vs cap.
  std::vector<int> original_resources_per_layer_;
  // Per-layer caches populated by computeCongestionInformation(). Kept
  // valid by congestion_info_dirty_: any commit() that mutates demand
  // marks the caches stale, so the next computeCongestionInformation()
  // refreshes them; otherwise it returns immediately.
  std::vector<int> cap_per_layer_;
  std::vector<int> usage_per_layer_;
  std::vector<int> overflow_per_layer_;
  std::vector<int> max_h_overflow_;
  std::vector<int> max_v_overflow_;
  bool congestion_info_dirty_ = true;
  // Reusable scratch buffers for single-pass commitTreeWithDelta().
  std::vector<TreeDemand> commit_charges_;
  std::vector<std::array<int, 3>> commit_touched_edges_;
  const Constants constants_;
  // RRR slope multiplier. 1.0 leaves the cost surface unchanged.
  double cost_multiplier_ = 1.0;
  // Allocated lazily and stamped by generation for cost_multiplier_ != 1.0
  // on the serial RRR path only. GraphEdge::logistic_val stays at 1.0.
  mutable std::vector<double> rrr_logistic_val_;
  mutable std::vector<uint32_t> rrr_logistic_gen_;
  mutable uint32_t rrr_logistic_current_gen_ = 0;
  // Per-layer free-track scale for the congestion logistic: pitch over the
  // reference pitch, so a free track counts by its share of the layer; see
  // scaledResource.
  std::vector<double> congestion_scale_;
  // Per-layer delay model; see setLayerRC.
  std::vector<double> res_per_dbu_;
  std::vector<double> cap_per_dbu_;
  std::vector<double> via_res_;
  double ref_cap_per_dbu_ = 0.0;
  // Per direction, the largest wire RC over the routing layers.
  std::array<double, 2> worst_res_per_dbu_{0.0, 0.0};
  std::array<double, 2> worst_cap_per_dbu_{0.0, 0.0};
  // Converts a delay (s) to cost: delay_weight over the RC delay of one gcell
  // of reference-layer wire driving another; 0 when there is no RC data.
  double delay_norm_ = 0.0;
};

}  // namespace grt
// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "boost/geometry.hpp"
#include "boost/polygon/polygon.hpp"
#include "frBaseTypes.h"
#include "gc/DrcNetShapes.h"
#include "gc/FixedShapeSource.h"
#include "gc/MetalSpacingFilter.h"
#include "gc/PackedRectIndex.h"
#include "gc/StandaloneLimits.h"

namespace drt {
namespace gtl = boost::polygon;

// Coordinates the index accepts: sums and differences of two of them stay
// in int32.
constexpr int32_t kMaxIndexCoordinate = 500000000;
// Largest value whose square fits in int32.
constexpr int32_t kMaxSquarable = 46340;
static_assert(int64_t(kMaxSquarable) * kMaxSquarable <= INT32_MAX
              && int64_t(kMaxSquarable + 1) * (kMaxSquarable + 1) > INT32_MAX);
// Largest metal spacing value (same-net or table) the index accepts; layers
// with larger values stay with FlexGC.
constexpr int32_t kMaxIndexSpacing = 32767;
// Largest EOL width, space and within the index accepts.
constexpr int32_t kMaxEolValue = 100000000;
// Largest layer width: squares and center +/- width stay within int64 and
// int32 respectively.
constexpr int64_t kMaxIndexWidth = 1000000000;
// Layer numbers above 2 are above the first metal layer.
inline bool isAboveFirstMetal(int64_t layer)
{
  return layer > 2;
}

// Geometry of the nets of one standalone check_drc tile, indexed for the
// spacing, end-of-line and shape checks it runs in place of FlexGC. Indexed
// layers are layers whose geometry stays in the index and is checked here;
// other layers are returned to the caller as pin geometry.
class DrcGeometryIndex
{
 public:
  using Words = std::vector<uint32_t>;
  using Poly = gtl::polygon_90_with_holes_data<int32_t>;
  using Set = gtl::polygon_90_set_data<int32_t>;
  using Rect = gtl::rectangle_data<int32_t>;
  using Point = boost::geometry::model::
      point<int64_t, 2, boost::geometry::cs::cartesian>;
  using Box = boost::geometry::model::box<Point>;
  using Item = std::pair<Box, uint32_t>;
  using OrderedPoint
      = boost::geometry::model::d2::point_xy<int32_t,
                                             boost::geometry::cs::cartesian>;
  using OrderedBox = boost::geometry::model::box<OrderedPoint>;
  using OrderedItem = std::pair<OrderedBox, uint32_t>;
  static constexpr uint32_t kNone = 0xffffffffu;
  // Most nets, queries or tasks one batch call accepts; callers split larger
  // work into several calls.
  static constexpr size_t kMaxBatchSize = 256;
  using Raw = DrcNetShapes::Shape;
  // Owner::flags bits.
  enum OwnerFlag : uint32_t
  {
    kBlockageOwner = 1,
  };
  // CutRule::flags and CutTask::flags bits.
  enum CutRuleFlag : uint32_t
  {
    kDifferentNetOnly = 1,
    kCenterToCenter = 2,
    kAreaRule = 4,
  };
  // Catalog Layer::kind values that the index reads (OpenDB layer types).
  enum LayerKind : uint32_t
  {
    kRoutingLayer = 0,
    kCutLayer = 1,
  };
  // Which pair of opposite edges polyEdges() looks at.
  enum class EdgeSides
  {
    kBottomAndTop,
    kLeftAndRight,
    kEither,
  };
  struct Owner
  {
    uint32_t flags, ndr;
    int32_t rule_width;
  };
  struct Layer
  {
    uint32_t kind, width, min_width;
  };
  struct Catalog
  {
    uint32_t grid = 0;
    std::vector<Layer> layers;
    // Number of technology constraints; rule ids index them.
    uint32_t rule_count = 0;
  };
  struct Pin
  {
    uint32_t layer;
    Poly polygon;
    std::vector<Rect> rectangles;
  };
  struct RuleGeometry
  {
    std::vector<std::pair<uint64_t, uint64_t>> fixed_edges;
    std::vector<std::array<int32_t, 4>> fixed_rectangles;
    Set route;
    std::vector<Rect> route_rectangles;
  };
  struct Net
  {
    Owner owner{};
    std::vector<Raw> raw;
    std::vector<Pin> pins;
    std::map<uint32_t, Set> fixed_sets;
    // Rebuilt from raw whenever the net is replaced.
    std::map<uint32_t, RuleGeometry> rule_geometry;
    // Raw row IDs of indexed CUT layers, routed before fixed.
    std::map<uint32_t, Words> cut_rows;
  };
  // One net as the caller hands it over. refs[i] != kNone names entry i of
  // the bound fixed shape source instead of raw[i]; refs is empty without a
  // source.
  struct NetInput
  {
    uint32_t id;
    Owner owner;
    std::vector<Raw> raw;
    Words refs;
  };
  struct RectQuery
  {
    uint32_t layer;
    int32_t xl, yl, xh, yh;
  };
  struct FixedLayer
  {
    uint32_t layer;
    std::vector<Poly> polygons;
    std::vector<Rect> rectangles;
  };
  struct GeometryReply
  {
    std::vector<Pin> pins;
    std::vector<FixedLayer> fixed;
    using Membership = DrcFixedMembership;
    std::map<uint32_t, std::vector<Membership>> classified;
    // Index entries of each layer whose geometry stays in the index.
    std::map<uint32_t, uint32_t> omitted;
  };
  // An index entry is one directed edge of a pin's polygon ring or one of
  // the pin's maximal rectangles.
  enum class EntryKind : uint32_t
  {
    kEdge = 0,
    kRectangle = 1,
  };
  struct Entry
  {
    uint32_t net, layer, pin, ring, ordinal;
    EntryKind kind;
    int32_t xl, yl, xh, yh;
  };
  struct MetalAttributes
  {
    int32_t width = 0, ndr_spacing = 0;
    // MetalSpacingFilter::Flag bits (not OwnerFlag bits).
    uint32_t flags = 0;
  };
  using MetalRule = MetalSpacingFilter::Table;
  struct MetalTask
  {
    uint32_t id;
    int32_t xl, yl, xh, yh;
  };
  // Result of checking one metal pair. kNoViolation is never stored in an
  // event; kUseExistingCheck sends the pair to the existing FlexGC check.
  enum class MetalPairKind : int32_t
  {
    kNoViolation = -1,
    kUseExistingCheck = 0,
    kShort = 1,
    kParallelRunLength = 2,
    kInsufficientMetal = 3,
  };
  // Result of checking one cut pair, with the same use of the first two.
  enum class CutPairKind : int32_t
  {
    kNoViolation = -1,
    kUseExistingCheck = 0,
    kShort = 1,
    kSpacing = 2,
  };
  struct MetalEvent
  {
    MetalPairKind kind;
    uint32_t id;
    int32_t xl, yl, xh, yh;
  };
  // One rectangle of an indexed pair: its net and whether it is fixed.
  struct PairSide
  {
    uint32_t net;
    int32_t xl, yl, xh, yh;
    bool fixed;
  };
  struct IndexedMetalEvent
  {
    MetalPairKind kind;
    int32_t xl, yl, xh, yh;
    PairSide a, b;
  };
  // A cut spacing check of one CUT entry; flags and area as in cutPair().
  struct CutTask
  {
    uint32_t id;
    int32_t spacing;
    uint32_t flags;
    int32_t area;
  };
  // A rule of an indexed CUT layer; rule is the frConstraint id.
  struct CutRule
  {
    uint32_t rule;
    int32_t spacing;
    uint32_t flags;
    int32_t area;
  };
  // kind as in CutPairKind.
  struct CutEvent
  {
    CutPairKind kind;
    uint32_t target;
  };
  struct IndexedCutEvent
  {
    uint32_t rule;
    CutPairKind kind;
    PairSide a, b;
  };
  // A classic EOL spacing rule; id is the frConstraint id.
  struct EolRule
  {
    uint32_t id;
    int32_t width, space, within, par_space, par_within;
    bool parallel, two;
  };
  struct EolEvent
  {
    uint32_t rule;
    int32_t xl, yl, xh, yh;
    PairSide a, b;
  };
  // A minimum enclosed area rule: its frConstraint id and minimum area.
  struct HoleRule
  {
    uint32_t rule, min_area;
  };
  // frConstraint ids of one routing layer's shape rules. area_rule is kNone
  // without an area rule.
  struct ShapeRules
  {
    uint32_t layer, width_rule, grid_rule, area_rule, min_area;
    int32_t xl, yl, xh, yh;
    std::vector<HoleRule> holes;
  };
  struct ShapeEvent
  {
    uint32_t net, rule;
    int32_t xl, yl, xh, yh;
  };
  struct ShapeLayerResult
  {
    uint32_t layer;
    bool fallback = false;
    std::vector<ShapeEvent> events;
  };
  DrcGeometryIndex(const StandaloneLimits& limits, Catalog catalog)
      : net_shape_limit_(limits.region_net_shapes),
        net_id_limit_(limits.region_net_ids),
        catalog_(std::move(catalog))
  {
    requireWithinLimit(
        !catalog_.layers.empty() && catalog_.layers.size() <= 256,
        StandaloneLimit::kInputRange,
        "the technology has no layers or more than 256 layers");
  }
  void bindSource(std::shared_ptr<const FixedShapeSource> source);
  // Builds the index over the current nets; returns the number of entries.
  uint32_t index()
  {
    buildIndex();
    return uint32_t(entries_.size());
  }

  GeometryReply replace(const NetInput& input, bool referenced);
  // Replies follow the input order. The whole batch is validated before any
  // stored net or the index changes.
  std::vector<GeometryReply> replaceBatch(const std::vector<NetInput>& inputs,
                                          bool referenced);

  // Entry IDs of the rectangles that intersect the query, in index order.
  Words orderedRectQuery(const RectQuery& q) const;

  // The caller computes every rectangle's metal attributes (width, NDR,
  // flags); the index stores them for the layer's pair checks.
  void setMetalAttributes(
      uint32_t layer,
      MetalRule rule,
      const std::vector<std::pair<uint32_t, MetalAttributes>>& attributes);

  // One ID list per query, in query order. All queries are checked first.
  std::vector<Words> orderedRectBatch(
      const std::vector<RectQuery>& queries) const;

  struct MetalBatchResult
  {
    std::vector<std::vector<MetalEvent>> events;  // One list per task.
  };
  MetalBatchResult metalBatch(uint32_t layer,
                              bool ndr,
                              const std::vector<MetalTask>& tasks);

  struct CutBatchResult
  {
    std::vector<std::vector<CutEvent>> events;  // One list per task.
  };
  CutBatchResult cutBatch(const std::vector<CutTask>& tasks);
  // Indexes the listed CUT layers: their geometry stays in the index and is
  // checked by indexedCutLayer() instead of being returned to the caller.
  void indexCutLayers(
      const std::vector<std::pair<uint32_t, std::vector<CutRule>>>& layers);
  struct IndexedCutResult
  {
    std::vector<IndexedCutEvent> events;
  };
  IndexedCutResult indexedCutLayer(uint32_t layer, uint32_t target_net);
  // Indexes the listed routing layers: their geometry stays in the index and
  // is checked by indexedMetalLayer() instead of being returned to the caller.
  void indexMetalLayers(
      bool use_min_obs,
      const std::vector<std::pair<uint32_t, MetalRule>>& layers);

  struct IndexedMetalResult
  {
    std::vector<IndexedMetalEvent> events;
  };
  // window is how far each rectangle looks for its partners: FlexGC's
  // checkMetalSpacing_getMaxSpcVal() for the layer, so that the index pairs
  // the same rectangles as the existing check.
  IndexedMetalResult indexedMetalLayer(uint32_t layer, int32_t window);

  struct EolResult
  {
    bool fallback = false;
    std::vector<EolEvent> events;
  };
  EolResult eolLayer(uint32_t layer,
                     bool ignore_long,
                     bool vertical,
                     const std::vector<EolRule>& rules);

  // One result per layer, in request order. All layers are checked first.
  std::vector<ShapeLayerResult> shapeBatch(
      uint32_t target,
      bool ignore_area,
      const std::vector<ShapeRules>& layers) const;

 private:
  static void formPolygons(const Set& source, std::vector<Poly>& output)
  {
    source.get(output);
  }
  static void coverRectangles(std::vector<Rect>& output,
                              const std::vector<Rect>& tiles,
                              gtl::orientation_2d direction)
  {
    gtl::MaxCover<int32_t>::getMaxCover(output, tiles, direction);
  }
  template <class Geometry>
  static void genericMaxRectangles(std::vector<Rect>& output,
                                   const Geometry& source)
  {
    gtl::get_max_rectangles(output, source);
  }
  static Box box(int32_t xl, int32_t yl, int32_t xh, int32_t yh)
  {
    return Box(Point(xl, yl), Point(xh, yh));
  }
  static uint64_t pointKey(const gtl::point_data<int32_t>& p)
  {
    return (uint64_t(uint32_t(p.x())) << 32) | uint32_t(p.y());
  }
  template <class Function>
  static void eachRing(const Poly& polygon, Function function)
  {
    function(polygon);
    for (auto h = polygon.begin_holes(); h != polygon.end_holes(); ++h) {
      function(*h);
    }
  }
  static std::array<int32_t, 4> rectangleKey(const Rect& r)
  {
    return {gtl::xl(r), gtl::yl(r), gtl::xh(r), gtl::yh(r)};
  }
  static std::vector<GeometryReply::Membership> classify(
      const std::vector<Pin>& pins,
      const FixedLayer& fixed);
  static GeometryReply classifiedReply(const Net& net,
                                       const std::vector<FixedLayer>& fixed,
                                       const std::set<uint32_t>& excluded = {});
  static void maxRectangles(std::vector<Rect>& output,
                            const Set& source,
                            bool direct);
  // Only for canonical polygons emitted by Set::get, not arbitrary overlapping
  // rings. Their signed corner events already describe a union: sort/coalesce
  // coincident corners instead of running a second Boolean OR sweep.
  static Set::value_type canonicalEvents(const Poly& polygon);
  static void canonicalRectangles(std::vector<Rect>& output,
                                  const Set::value_type& events,
                                  gtl::orientation_2d direction
                                  = gtl::HORIZONTAL)
  {
    gtl::form_rectangles(output,
                         events.begin(),
                         events.end(),
                         direction,
                         gtl::rectangle_concept());
  }
  static void canonicalMaxRectangles(std::vector<Rect>& output,
                                     const Poly& polygon);
  static std::vector<Pin> geometry(const std::vector<Raw>& raw,
                                   std::map<uint32_t, Set>& fixed_sets,
                                   std::vector<FixedLayer>& shared,
                                   const std::set<uint32_t>& excluded,
                                   std::map<uint32_t, RuleGeometry>& reused);
  std::pair<uint32_t, Net> readNet(const NetInput& input,
                                   bool referenced) const;

  GeometryReply prepareGeometry(Net& net);
  void addPinEntries(uint32_t net, uint32_t pin_index, const Pin& pin);
  template <class Ring>
  void addRing(uint32_t net,
               uint32_t layer,
               uint32_t pin,
               uint32_t ring,
               const Ring& points)
  {
    if (points.begin() == points.end()) {
      return;
    }
    const auto first = static_cast<uint32_t>(entries_.size());
    auto previous = points.begin(), next = previous;
    ++next;
    uint32_t ordinal = 0;
    auto add = [&](const auto& a, const auto& b) {
      requireInvariant(a.x() == b.x() || a.y() == b.y(),
                       "non-Manhattan index edge");
      entries_.push_back({
          net,
          layer,
          pin,
          ring,
          ordinal++,
          EntryKind::kEdge,
          std::min(a.x(), b.x()),
          std::min(a.y(), b.y()),
          std::max(a.x(), b.x()),
          std::max(a.y(), b.y()),
      });
      directed_edges_.push_back({a.x(), a.y(), b.x(), b.y()});
    };
    for (; next != points.end(); ++next) {
      add(*previous, *next);
      previous = next;
    }
    add(*previous, *points.begin());
    layer_directory_[layer].rings.push_back(
        {first, static_cast<uint32_t>(entries_.size())});
  }
  void buildIndex();
  void addNetWithCutRows(uint32_t id, const Net& net);
  Words orderedRectangles(uint32_t layer,
                          int32_t xl,
                          int32_t yl,
                          int32_t xh,
                          int32_t yh) const
  {
    return packed_rectangles_[layer].query(xl, yl, xh, yh);
  }

  static Rect rectangle(const Entry& e) { return Rect(e.xl, e.yl, e.xh, e.yh); }

  const Set& fixedSet(uint32_t net, uint32_t layer) const;
  const RuleGeometry& ruleGeometry(uint32_t net, uint32_t layer) const;
  bool fixedEdge(uint32_t net,
                 uint32_t layer,
                 const std::array<int32_t, 4>& edge) const;
  bool hasRoute(const Entry& e, Rect marker) const;
  bool routeIntersects(const Entry& e, const Rect& marker) const;
  bool polyEdges(const Entry& a,
                 const Entry& b,
                 const Rect& m,
                 int32_t prl,
                 EdgeSides sides) const;
  MetalPairKind sameNet(uint32_t first,
                        uint32_t second,
                        const Rect& marker) const;
  MetalPairKind metalPair(uint32_t first,
                          uint32_t second,
                          const MetalRule& rule,
                          bool ndr,
                          Rect& marker) const;

  void prepareCutFixed();
  CutPairKind cutPair(uint32_t source,
                      uint32_t target,
                      int32_t spacing,
                      uint32_t flags,
                      int32_t area) const;

  // Classic EOL spacing checks on the index's own edges.
  int edgeTurn(uint32_t a, uint32_t b) const;
  frDirEnum edgeDir(uint32_t id) const;
  Rect edgeTrigger(uint32_t id) const;
  Words edgeQuery(uint32_t layer, const Rect& rect) const
  {
    return packed_edges_[layer].query(
        gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect));
  }

  bool eolLayerSupported(uint32_t layer,
                         const std::vector<EolRule>& rules) const;
  Words collectEolEdges(uint32_t layer, std::vector<bool>& fixed) const;
  bool eolEligible(uint32_t id,
                   uint32_t layer,
                   bool ignore_long,
                   bool vertical,
                   size_t& ring_index) const;
  Rect eolRuleWindow(uint32_t id, const EolRule& rule, int side) const;
  bool eolMarkerBlocked(uint32_t layer, const Rect& occupied) const;
  void checkEolEdge(uint32_t id,
                    uint32_t layer,
                    const std::vector<EolRule>& rules,
                    const std::vector<bool>& fixed,
                    EolResult& result);
  void checkEolRule(uint32_t id,
                    uint32_t layer,
                    const EolRule& rule,
                    const std::vector<bool>& fixed,
                    EolResult& result);
  // Whether an edge on one side of edge id turns toward it within the rule's
  // parallel window. Sets has_route, and stops, when such an edge's trigger
  // window touches a route shape.
  bool eolParallelSide(uint32_t id,
                       uint32_t layer,
                       const EolRule& rule,
                       int side,
                       const std::vector<bool>& fixed,
                       bool& has_route) const;
  void addEolMarker(uint32_t id,
                    uint32_t other,
                    uint32_t layer,
                    const EolRule& rule,
                    const std::vector<bool>& fixed,
                    EolResult& result);
  // Whether edge is not fixed and the part of its trigger window inside window
  // touches a route shape.
  bool eolRoutes(uint32_t edge,
                 const Rect& window,
                 const std::vector<bool>& fixed) const;
  // One side of a reported pair: entry id's net and box, with fixed as given.
  PairSide pairSide(uint32_t id, bool fixed) const;
  // The pins of net on layer; net.pins is ordered by layer.
  std::span<const Pin> layerPins(const Net& net, uint32_t layer) const;
  ShapeLayerResult shapeLayer(const ShapeRules& rules,
                              uint32_t target,
                              bool ignore_area,
                              const Rect& drc_box) const;
  bool shapeLayerSupported(const ShapeRules& rules, uint32_t target) const;
  void checkShapePin(uint32_t id,
                     const Pin& pin,
                     const ShapeRules& rules,
                     const Set& fixed,
                     uint32_t width,
                     bool ignore_area,
                     const Rect& drc_box,
                     ShapeLayerResult& result) const;

  struct LayerInput
  {
    Set fixed, route;
    std::vector<Rect> fixed_cut, route_cut;
  };
  static std::map<uint32_t, LayerInput> splitRaw(
      const std::vector<Raw>& raw,
      const std::set<uint32_t>& excluded,
      std::map<uint32_t, RuleGeometry>& reused);
  static void fixedProjection(uint32_t layer,
                              bool route_empty,
                              const std::vector<Poly>& polys,
                              const FixedLayer& info,
                              std::map<uint32_t, RuleGeometry>& reused);
  static void buildPins(uint32_t layer,
                        std::vector<Poly>& polys,
                        const Set& source,
                        bool route_empty,
                        bool fixed_empty,
                        std::map<uint32_t, RuleGeometry>& reused,
                        std::vector<Pin>& pins);
  // CUT rectangles are deliberately not merged; retain route-before-fixed.
  static void appendCutRectangles(uint32_t layer,
                                  const std::vector<Rect>& route_cut,
                                  const std::vector<Rect>& fixed_cut,
                                  std::vector<Pin>& pins);

  uint64_t net_shape_limit_;
  uint64_t net_id_limit_;
  std::shared_ptr<const FixedShapeSource> source_;
  std::map<uint32_t, std::vector<CutRule>> indexed_cut_layers_;
  std::map<uint32_t, MetalRule> indexed_metal_layers_;
  bool use_min_obs_ = false;
  std::set<uint32_t> indexed_layers_;
  std::map<uint32_t, Words> cut_ids_;
  bool ndr_safe_ = true;
  std::vector<PackedRectIndex> packed_edges_, packed_rectangles_;
  // Entries [begin, end) of entries_.
  struct EntryRange
  {
    uint32_t begin, end;
  };
  struct LayerDirectory
  {
    Words rectangles;
    std::vector<EntryRange> rings;
    bool raw_safe = true;
  };
  std::vector<LayerDirectory> layer_directory_;
  Catalog catalog_;
  std::map<uint32_t, Net> nets_;
  std::vector<Entry> entries_;
  std::vector<std::array<int32_t, 4>> directed_edges_;
  std::vector<MetalAttributes> metal_attributes_;
  std::map<uint32_t, MetalRule> metal_rules_;
  std::vector<bool> cut_fixed_;
};
}  // namespace drt

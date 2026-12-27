// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gc/DrcGeometryIndex.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "frBaseTypes.h"
#include "gc/DrcNetShapes.h"
#include "gc/EolEdgeQuery.h"
#include "gc/FixedShapeSource.h"
#include "gc/MetalSpacingFilter.h"
#include "gc/StandaloneLimits.h"

namespace drt {

std::vector<DrcGeometryIndex::GeometryReply::Membership>
DrcGeometryIndex::classify(const std::vector<Pin>& pins,
                           const FixedLayer& fixed)
{
  std::vector<uint64_t> points;
  std::vector<std::pair<uint64_t, uint64_t>> edges;
  std::vector<std::array<int32_t, 4>> rectangles;
  for (const auto& polygon : fixed.polygons) {
    eachRing(polygon, [&](const auto& ring) {
      std::vector<uint64_t> keys;
      for (const auto& p : ring) {
        keys.push_back(pointKey(p));
        points.push_back(pointKey(p));
      }
      for (size_t i = 0; i < keys.size(); ++i) {
        edges.emplace_back(keys[i], keys[(i + 1) % keys.size()]);
      }
    });
  }
  rectangles.reserve(fixed.rectangles.size());
  for (const auto& r : fixed.rectangles) {
    rectangles.push_back(rectangleKey(r));
  }
  std::ranges::sort(points);
  std::ranges::sort(edges);
  std::ranges::sort(rectangles);
  const auto membership = [&](const Pin& pin) {
    GeometryReply::Membership info;
    eachRing(pin.polygon, [&](const auto& ring) {
      std::vector<uint64_t> keys;
      for (const auto& p : ring) {
        keys.push_back(pointKey(p));
      }
      Words flags;
      for (size_t i = 0; i < keys.size(); ++i) {
        const bool point = std::ranges::binary_search(points, keys[i]);
        const bool edge = std::ranges::binary_search(
            edges, std::pair{keys[i], keys[(i + 1) % keys.size()]});
        flags.push_back((point ? DrcFixedMembership::kFixedPoint : 0u)
                        | (edge ? DrcFixedMembership::kFixedEdge : 0u));
      }
      info.rings.push_back(std::move(flags));
    });
    for (const auto& r : pin.rectangles) {
      info.rectangles.push_back(
          std::ranges::binary_search(rectangles, rectangleKey(r)));
    }
    return info;
  };
  std::vector<GeometryReply::Membership> result;
  for (const auto& pin : pins) {
    if (pin.layer == fixed.layer) {
      result.push_back(membership(pin));
    }
  }
  return result;
}

DrcGeometryIndex::GeometryReply DrcGeometryIndex::classifiedReply(
    const Net& net,
    const std::vector<FixedLayer>& fixed,
    const std::set<uint32_t>& excluded)
{
  GeometryReply reply;
  for (const auto& layer : fixed) {
    if (!excluded.contains(layer.layer)) {
      // CUT corners follow different rules; FlexGC classifies CUT layers.
      const bool has_cut = std::ranges::any_of(net.raw, [&](const Raw& r) {
        return r.layer == layer.layer && isCut(r.op);
      });
      if (has_cut) {
        reply.fixed.push_back(layer);
      } else {
        reply.classified.emplace(layer.layer, classify(net.pins, layer));
      }
    }
  }
  for (const auto& pin : net.pins) {
    if (!excluded.contains(pin.layer)) {
      reply.pins.push_back(pin);
    }
  }
  return reply;
}

void DrcGeometryIndex::maxRectangles(std::vector<Rect>& output,
                                     const Set& source,
                                     bool direct)
{
  if (!direct) {
    genericMaxRectangles(output, source);
    return;
  }
  // Boost's generic assign(vector, set) copies and canonicalizes the set first.
  // Use the same tiling orientation and MaxCover traversal on our own set.
  std::vector<Rect> tiles;
  source.get_rectangles(tiles);
  coverRectangles(output, tiles, source.orient());
}

DrcGeometryIndex::Set::value_type DrcGeometryIndex::canonicalEvents(
    const Poly& polygon)
{
  using Iterator
      = gtl::iterator_geometry_to_set<gtl::polygon_90_with_holes_concept, Poly>;
  Set::value_type events;
  for (Iterator at(polygon, gtl::LOW), end(polygon, gtl::HIGH); at != end;
       ++at) {
    events.push_back(*at);
  }
  gtl::polygon_sort(events.begin(), events.end());
  size_t count = 0;
  for (size_t at = 0; at < events.size();) {
    auto event = events[at++];
    while (at < events.size() && events[at].first == event.first
           && events[at].second.first == event.second.first) {
      event.second.second += events[at++].second.second;
    }
    const int multiplicity = std::abs(event.second.second);
    event.second.second = event.second.second < 0 ? -1 : 1;
    for (int i = 0; i < multiplicity; ++i) {
      events[count++] = event;
    }
  }
  events.resize(count);
  return events;
}

void DrcGeometryIndex::canonicalMaxRectangles(std::vector<Rect>& output,
                                              const Poly& polygon)
{
  auto events = canonicalEvents(polygon);
  std::vector<Rect> tiles;
  canonicalRectangles(tiles, events);
  coverRectangles(output, tiles, gtl::HORIZONTAL);
}

std::map<uint32_t, DrcGeometryIndex::LayerInput> DrcGeometryIndex::splitRaw(
    const std::vector<Raw>& raw,
    const std::set<uint32_t>& excluded,
    std::map<uint32_t, RuleGeometry>& reused)
{
  std::map<uint32_t, LayerInput> sparse;
  using gtl::operators::operator+=;
  for (const auto& s : raw) {
    if (excluded.contains(s.layer)) {
      continue;
    }
    const Rect rect(s.xl, s.yl, s.xh, s.yh);
    switch (s.op) {
      case NetShapeOp::kRoute:
        sparse[s.layer].route += rect;
        // routeIntersects() tests these one at a time for an overlap of
        // positive area. A shape without area adds nothing to the route set
        // the existing checks intersect, so it is not kept here either.
        if (s.xl < s.xh && s.yl < s.yh) {
          reused[s.layer].route_rectangles.push_back(rect);
        }
        break;
      case NetShapeOp::kFixed:
        sparse[s.layer].fixed += rect;
        break;
      case NetShapeOp::kRouteCut:
        sparse[s.layer].route_cut.push_back(rect);
        break;
      case NetShapeOp::kFixedCut:
        sparse[s.layer].fixed_cut.push_back(rect);
        break;
      case NetShapeOp::kTaperedPatch:
      case NetShapeOp::kNonTaperedPatch:
        break;
    }
  }
  return sparse;
}

void DrcGeometryIndex::fixedProjection(uint32_t layer,
                                       bool route_empty,
                                       const std::vector<Poly>& polys,
                                       const FixedLayer& info,
                                       std::map<uint32_t, RuleGeometry>& reused)
{
  auto& data = reused[layer];
  // Fixed-only polygons are the net polygons that geometry built. Mixed layers
  // reuse the fixed projection already needed for the geometry reply.
  const auto& fixed_polygons = route_empty ? polys : info.polygons;
  for (const auto& p : fixed_polygons) {
    eachRing(p, [&](const auto& ring) {
      std::vector<uint64_t> points;
      for (const auto& point : ring) {
        points.push_back(pointKey(point));
      }
      for (size_t i = 0; i < points.size(); ++i) {
        data.fixed_edges.emplace_back(points[i],
                                      points[(i + 1) % points.size()]);
      }
    });
  }
  std::ranges::sort(data.fixed_edges);
  for (const auto& rect : info.rectangles) {
    data.fixed_rectangles.push_back(rectangleKey(rect));
  }
}

void DrcGeometryIndex::buildPins(uint32_t layer,
                                 std::vector<Poly>& polys,
                                 const Set& source,
                                 bool route_empty,
                                 bool fixed_empty,
                                 std::map<uint32_t, RuleGeometry>& reused,
                                 std::vector<Pin>& pins)
{
  for (auto& p : polys) {
    Pin pin{.layer = layer, .polygon = p, .rectangles = {}};
    if (pin.polygon.size() == 4 && pin.polygon.size_holes() == 0) {
      Rect rect;
      gtl::extents(rect, pin.polygon);
      pin.rectangles.push_back(rect);
    } else if (polys.size() == 1) {
      maxRectangles(pin.rectangles, source, true);
    } else {
      canonicalMaxRectangles(pin.rectangles, pin.polygon);
    }
    if (route_empty && !fixed_empty) {
      for (const auto& rect : pin.rectangles) {
        reused[layer].fixed_rectangles.push_back(rectangleKey(rect));
      }
    }
    pins.push_back(std::move(pin));
  }
}

void DrcGeometryIndex::appendCutRectangles(uint32_t layer,
                                           const std::vector<Rect>& route_cut,
                                           const std::vector<Rect>& fixed_cut,
                                           std::vector<Pin>& pins)
{
  for (const auto* rects : {&route_cut, &fixed_cut}) {
    for (const auto& b : *rects) {
      Poly p;
      const std::array<int32_t, 4> coords{
          gtl::xl(b),
          gtl::yl(b),
          gtl::xh(b),
          gtl::yh(b),
      };
      p.set_compact(coords.begin(), coords.end());
      Pin pin{.layer = layer, .polygon = p, .rectangles = {}};
      genericMaxRectangles(pin.rectangles, pin.polygon);
      pins.push_back(std::move(pin));
    }
  }
}

std::vector<DrcGeometryIndex::Pin> DrcGeometryIndex::geometry(
    const std::vector<Raw>& raw,
    std::map<uint32_t, Set>& fixed_sets,
    std::vector<FixedLayer>& shared,
    const std::set<uint32_t>& excluded,
    std::map<uint32_t, RuleGeometry>& reused)
{
  auto sparse = splitRaw(raw, excluded, reused);
  using gtl::operators::operator+=;
  std::vector<Pin> pins;
  for (auto& [layer, data] : sparse) {
    auto& fixed = data.fixed;
    auto& route = data.route;
    auto& fixed_cut = data.fixed_cut;
    auto& route_cut = data.route_cut;
    Set merged;
    const bool route_empty = route.begin() == route.end();
    const bool fixed_empty = fixed.begin() == fixed.end();
    const bool mixed = !route_empty && !fixed_empty;
    FixedLayer info{.layer = layer, .polygons = {}, .rectangles = {}};
    Set* source = route_empty ? &fixed : &route;
    if (mixed) {
      formPolygons(fixed, info.polygons);
      maxRectangles(info.rectangles, fixed, false);
      merged += route;
      merged += fixed;
      source = &merged;
    }
    std::vector<Poly> polys;
    formPolygons(*source, polys);
    if (!fixed_empty) {
      fixedProjection(layer, route_empty, polys, info, reused);
    }
    buildPins(layer, polys, *source, route_empty, fixed_empty, reused, pins);
    if (!fixed_empty || !route_empty) {
      auto& rule_data = reused[layer];
      std::ranges::sort(rule_data.fixed_rectangles);
      rule_data.route = route;
    }
    if (mixed) {
      shared.push_back(std::move(info));
    }
    appendCutRectangles(layer, route_cut, fixed_cut, pins);
    if (!fixed_empty) {
      fixed_sets.emplace(layer, std::move(fixed));
    }
  }
  return pins;
}

void DrcGeometryIndex::bindSource(
    std::shared_ptr<const FixedShapeSource> source)
{
  requireInvariant(!source_ && source && source->sealed,
                   "fixed shape source attached twice or not sealed");
  requireInvariant(source->layers == catalog_.layers.size(),
                   "fixed shape source with another layer count");
  source_ = std::move(source);
}

std::pair<uint32_t, DrcGeometryIndex::Net> DrcGeometryIndex::readNet(
    const NetInput& input,
    bool referenced) const
{
  const auto id = input.id;
  const Owner owner = input.owner;
  requireWithinLimit(id < net_id_limit_,
                     StandaloneLimit::kRegionNets,
                     "a check region has more nets than the limit");
  requireInvariant(!referenced || source_,
                   "source references without a fixed shape source");
  const auto count = input.raw.size();
  requireWithinLimit(
      count <= net_shape_limit_,
      StandaloneLimit::kRegionNetShapes,
      "a net has more shapes in one check region than the limit");
  requireInvariant(!referenced || input.refs.size() == count,
                   "source references and shapes differ in count");
  Net net;
  net.owner = owner;
  net.raw.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (referenced && input.refs[i] != kNone) {
      const auto& fixed = source_->at(input.refs[i]);
      net.raw.push_back({
          .layer = fixed.layer,
          .op = catalog_.layers.at(fixed.layer).kind == kCutLayer
                    ? NetShapeOp::kFixedCut
                    : NetShapeOp::kFixed,
          .xl = fixed.xl,
          .yl = fixed.yl,
          .xh = fixed.xh,
          .yh = fixed.yh,
      });
    } else {
      const Raw& s = input.raw[i];
      requireWithinLimit(
          s.layer < catalog_.layers.size() && s.xl <= s.xh && s.yl <= s.yh,
          StandaloneLimit::kInputRange,
          "invalid index shape");
      net.raw.push_back(s);
    }
  }
  return {id, std::move(net)};
}

DrcGeometryIndex::GeometryReply DrcGeometryIndex::replace(const NetInput& input,
                                                          bool referenced)
{
  auto [id, net] = readNet(input, referenced);
  auto reply = prepareGeometry(net);
  nets_.insert_or_assign(id, std::move(net));
  return reply;
}

std::vector<DrcGeometryIndex::GeometryReply> DrcGeometryIndex::replaceBatch(
    const std::vector<NetInput>& inputs,
    bool referenced)
{
  requireInvariant(!inputs.empty() && inputs.size() <= kMaxBatchSize,
                   "index batch empty or over 256 nets");
  std::map<uint32_t, Net> pending;
  Words ids;
  for (const auto& input : inputs) {
    auto [id, net] = readNet(input, referenced);
    requireInvariant(pending.emplace(id, std::move(net)).second,
                     "net listed twice in one index batch");
    ids.push_back(id);
  }
  std::vector<GeometryReply> output;
  output.reserve(ids.size());
  for (auto id : ids) {
    output.push_back(prepareGeometry(pending.at(id)));
  }
  for (auto& [id, net] : pending) {
    nets_.insert_or_assign(id, std::move(net));
  }
  return output;
}

DrcGeometryIndex::GeometryReply DrcGeometryIndex::prepareGeometry(Net& net)
{
  if (!indexed_cut_layers_.empty() || !indexed_metal_layers_.empty()) {
    // Indexed CUT inputs are already rectangles. Keep raw references, not
    // polygon rings followed by a second maximal-rectangle decomposition.
    for (const auto op : {NetShapeOp::kRouteCut, NetShapeOp::kFixedCut}) {
      for (uint32_t i = 0; i < net.raw.size(); ++i) {
        const auto& s = net.raw[i];
        if (s.op == op && indexed_cut_layers_.contains(s.layer)) {
          net.cut_rows[s.layer].push_back(i);
        }
      }
    }
    std::vector<FixedLayer> fixed;
    std::set<uint32_t> excluded;
    for (const auto& [layer, rules] : indexed_cut_layers_) {
      if (indexed_layers_.contains(layer)) {
        excluded.insert(layer);
      }
    }
    net.pins
        = geometry(net.raw, net.fixed_sets, fixed, excluded, net.rule_geometry);
    auto reply = classifiedReply(net, fixed, indexed_layers_);
    auto& omitted = reply.omitted;
    for (const auto& [layer, rows] : net.cut_rows) {
      if (indexed_layers_.contains(layer)) {
        omitted.emplace(layer, static_cast<uint32_t>(rows.size()));
      }
    }
    for (const auto& pin : net.pins) {
      if (!indexed_cut_layers_.contains(pin.layer)
          && indexed_layers_.contains(pin.layer)) {
        auto& count = omitted[pin.layer];
        count += pin.rectangles.size();
        eachRing(pin.polygon, [&](const auto& ring) { count += ring.size(); });
      }
    }
    return reply;
  }
  std::vector<FixedLayer> fixed;
  net.pins = geometry(net.raw, net.fixed_sets, fixed, {}, net.rule_geometry);
  return classifiedReply(net, fixed);
}

void DrcGeometryIndex::addPinEntries(uint32_t net,
                                     uint32_t pin_index,
                                     const Pin& pin)
{
  uint32_t ring = 0;
  addRing(net, pin.layer, pin_index, ring++, pin.polygon);
  for (auto h = pin.polygon.begin_holes(); h != pin.polygon.end_holes(); ++h) {
    addRing(net, pin.layer, pin_index, ring++, *h);
  }
  uint32_t ordinal = 0;
  for (const auto& b : pin.rectangles) {
    entries_.push_back({
        .net = net,
        .layer = pin.layer,
        .pin = pin_index,
        .ring = 0,
        .ordinal = ordinal++,
        .kind = EntryKind::kRectangle,
        .xl = gtl::xl(b),
        .yl = gtl::yl(b),
        .xh = gtl::xh(b),
        .yh = gtl::yh(b),
    });
    directed_edges_.push_back({0, 0, 0, 0});
  }
}

void DrcGeometryIndex::buildIndex()
{
  entries_.clear();
  layer_directory_.clear();
  layer_directory_.resize(catalog_.layers.size());
  ndr_safe_ = true;
  directed_edges_.clear();
  metal_rules_.clear();
  metal_attributes_.clear();
  cut_fixed_.clear();
  cut_ids_.clear();
  packed_edges_.clear();
  packed_rectangles_.clear();
  packed_edges_.resize(catalog_.layers.size());
  packed_rectangles_.resize(catalog_.layers.size());
  for (const auto& [id, net] : nets_) {
    ndr_safe_ = ndr_safe_ && net.owner.ndr == kNone;
    for (const auto& raw : net.raw) {
      if (raw.xl < -kMaxIndexCoordinate || raw.yl < -kMaxIndexCoordinate
          || raw.xh > kMaxIndexCoordinate || raw.yh > kMaxIndexCoordinate) {
        layer_directory_[raw.layer].raw_safe = false;
      }
    }
    if (!indexed_cut_layers_.empty()) {
      addNetWithCutRows(id, net);
    } else {
      std::vector<uint32_t> pin_ids(catalog_.layers.size());
      for (const auto& pin : net.pins) {
        addPinEntries(id, pin_ids[pin.layer]++, pin);
      }
    }
  }
  std::vector<std::vector<Item>> items(catalog_.layers.size());
  std::vector<std::vector<OrderedItem>> rectangles(catalog_.layers.size());
  for (uint32_t i = 0; i < entries_.size(); ++i) {
    const auto& e = entries_[i];
    if (e.kind == EntryKind::kEdge) {
      items[e.layer].emplace_back(box(e.xl, e.yl, e.xh, e.yh), i);
    } else {
      layer_directory_[e.layer].rectangles.push_back(i);
      rectangles[e.layer].emplace_back(
          OrderedBox(OrderedPoint(e.xl, e.yl), OrderedPoint(e.xh, e.yh)), i);
      if (indexed_cut_layers_.contains(e.layer)) {
        cut_ids_[e.layer].push_back(i);
      }
    }
  }
  for (size_t i = 0; i < items.size(); ++i) {
    packed_edges_[i].build(items[i]);
    packed_rectangles_[i].build(rectangles[i]);
  }
}

void DrcGeometryIndex::addNetWithCutRows(uint32_t id, const Net& net)
{
  auto pin = net.pins.begin();
  auto cut = net.cut_rows.begin();
  auto nextLayer = [&] {
    const auto a = pin == net.pins.end() ? kNone : pin->layer;
    const auto b = cut == net.cut_rows.end() ? kNone : cut->first;
    return std::min(a, b);
  };
  for (uint32_t layer = nextLayer(); layer < catalog_.layers.size();
       layer = nextLayer()) {
    if (cut != net.cut_rows.end() && cut->first == layer) {
      ++cut;
    }
    if (const auto rows = net.cut_rows.find(layer);
        rows != net.cut_rows.end()) {
      uint32_t p = 0;
      for (auto row : rows->second) {
        const auto& s = net.raw[row];
        entries_.push_back({
            .net = id,
            .layer = layer,
            .pin = p++,
            .ring = 0,
            .ordinal = 0,
            .kind = EntryKind::kRectangle,
            .xl = s.xl,
            .yl = s.yl,
            .xh = s.xh,
            .yh = s.yh,
        });
        directed_edges_.push_back({0, 0, 0, 0});
      }
    }
    uint32_t p = 0;
    for (; pin != net.pins.end() && pin->layer == layer; ++pin, ++p) {
      // Indexed CUT layers are represented by the cut rows above.
      if (!indexed_cut_layers_.contains(layer)) {
        addPinEntries(id, p, *pin);
      }
    }
  }
}

DrcGeometryIndex::Words DrcGeometryIndex::orderedRectQuery(
    const RectQuery& q) const
{
  requireInvariant(
      q.layer < packed_rectangles_.size() && q.xl <= q.xh && q.yl <= q.yh,
      "ordered query with a bad layer or box");
  return orderedRectangles(q.layer, q.xl, q.yl, q.xh, q.yh);
}

void DrcGeometryIndex::setMetalAttributes(
    uint32_t layer,
    MetalRule rule,
    const std::vector<std::pair<uint32_t, MetalAttributes>>& attributes)
{
  requireInvariant(layer < packed_rectangles_.size(),
                   "metal attributes for a layer outside the index");
  std::map<uint32_t, MetalAttributes> pending;
  for (const auto& [id, a] : attributes) {
    requireInvariant(
        id < entries_.size() && entries_[id].kind == EntryKind::kRectangle
            && entries_[id].layer == layer && a.width >= 0
            && (a.flags
                & ~(MetalSpacingFilter::kFixed | MetalSpacingFilter::kBlockage
                    | MetalSpacingFilter::kPowerGround))
                   == 0
            && pending.emplace(id, a).second,
        "metal attributes that match no routing rectangle");
  }
  if (metal_attributes_.empty()) {
    metal_attributes_.resize(entries_.size());
  }
  for (const auto& [id, a] : pending) {
    metal_attributes_[id] = a;
  }
  metal_rules_[layer] = std::move(rule);
}

std::vector<DrcGeometryIndex::Words> DrcGeometryIndex::orderedRectBatch(
    const std::vector<RectQuery>& queries) const
{
  requireInvariant(!queries.empty() && queries.size() <= kMaxBatchSize,
                   "index query batch empty or over 256 queries");
  for (const auto& q : queries) {
    requireInvariant(
        q.layer < packed_rectangles_.size() && q.xl <= q.xh && q.yl <= q.yh,
        "index batch query with a bad layer or box");
  }
  std::vector<Words> out;
  out.reserve(queries.size());
  for (const auto& q : queries) {
    out.push_back(orderedRectangles(q.layer, q.xl, q.yl, q.xh, q.yh));
  }
  return out;
}

const DrcGeometryIndex::Set& DrcGeometryIndex::fixedSet(uint32_t net,
                                                        uint32_t layer) const
{
  static const Set empty;
  const auto& sets = nets_.at(net).fixed_sets;
  const auto it = sets.find(layer);
  return it == sets.end() ? empty : it->second;
}

const DrcGeometryIndex::RuleGeometry& DrcGeometryIndex::ruleGeometry(
    uint32_t net,
    uint32_t layer) const
{
  static const RuleGeometry empty;
  const auto& data = nets_.at(net).rule_geometry;
  const auto it = data.find(layer);
  return it == data.end() ? empty : it->second;
}

bool DrcGeometryIndex::fixedEdge(uint32_t net,
                                 uint32_t layer,
                                 const std::array<int32_t, 4>& edge) const
{
  const auto& keys = ruleGeometry(net, layer).fixed_edges;
  const auto a = pointKey(gtl::point_data<int32_t>(edge[0], edge[1]));
  const auto b = pointKey(gtl::point_data<int32_t>(edge[2], edge[3]));
  return std::ranges::binary_search(keys, std::pair{a, b});
}

bool DrcGeometryIndex::hasRoute(const Entry& e, Rect marker) const
{
  using gtl::operators::operator+=;
  using gtl::operators::operator&=;
  const auto rect = rectangle(e);
  gtl::bloat(marker, std::min(e.xh - e.xl, e.yh - e.yl));
  Set clipped;
  clipped += marker;
  clipped &= rect;
  const auto area = gtl::area(clipped);
  clipped &= fixedSet(e.net, e.layer);
  return gtl::area(clipped) < area;
}

bool DrcGeometryIndex::routeIntersects(const Entry& e, const Rect& marker) const
{
  // Positive-area intersection with a union exists iff it exists with at
  // least one of the original route rectangles. Touching is not enough.
  for (const auto& rect : ruleGeometry(e.net, e.layer).route_rectangles) {
    if (gtl::intersects(rect, marker, false)) {
      return true;
    }
  }
  return false;
}

bool DrcGeometryIndex::polyEdges(const Entry& a,
                                 const Entry& b,
                                 const Rect& m,
                                 int32_t prl,
                                 EdgeSides sides) const
{
  const auto hits = packed_edges_[a.layer].query(
      gtl::xl(m), gtl::yl(m), gtl::xh(m), gtl::yh(m));
  bool bottom = false, top = false, left = false, right = false;
  for (const auto id : hits) {
    const auto& e = entries_[id];
    if (e.net == a.net || e.net == b.net) {
      const auto& p = directed_edges_[id];
      const bool west = p[2] < p[0];
      const bool east = p[2] > p[0];
      const bool north = p[3] > p[1];
      const bool south = p[3] < p[1];
      if (prl <= 0) {
        bottom |= west && p[1] == gtl::yl(m);
        top |= east && p[1] == gtl::yh(m);
        left |= north && p[0] == gtl::xl(m);
        right |= south && p[0] == gtl::xh(m);
      } else {
        bottom |= west && p[1] >= gtl::yl(m) && p[1] < gtl::yh(m)
                  && p[0] > gtl::xl(m) && p[2] < gtl::xh(m);
        top |= east && p[1] > gtl::yl(m) && p[1] <= gtl::yh(m)
               && p[2] > gtl::xl(m) && p[0] < gtl::xh(m);
        left |= north && p[0] >= gtl::xl(m) && p[0] < gtl::xh(m)
                && p[3] > gtl::yl(m) && p[1] < gtl::yh(m);
        right |= south && p[0] > gtl::xl(m) && p[0] <= gtl::xh(m)
                 && p[1] > gtl::yl(m) && p[3] < gtl::yh(m);
      }
    }
  }
  const bool either = sides == EdgeSides::kEither;
  return ((either || sides == EdgeSides::kBottomAndTop) && bottom && top)
         || ((either || sides == EdgeSides::kLeftAndRight) && left && right);
}

DrcGeometryIndex::MetalPairKind DrcGeometryIndex::sameNet(
    uint32_t first,
    uint32_t second,
    const Rect& marker) const
{
  const auto& a = entries_[first];
  const auto& b = entries_[second];
  const int64_t width = catalog_.layers[a.layer].min_width;
  const auto ra = rectangle(a), rb = rectangle(b);
  // Boost's delta and product types for these coordinates are signed 64-bit.
  // Pair coordinates are already bounded by +/-5e8; touching markers grow by
  // 1. Width <=1e9 keeps squares and center +/- width within their types.
  {
    using Delta = decltype(gtl::delta(ra, gtl::HORIZONTAL));
    static_assert(std::numeric_limits<Delta>::digits >= 63);
    static_assert(std::numeric_limits<decltype(Delta{} * Delta{})>::digits
                  >= 63);
    if (width > kMaxIndexWidth) {
      return MetalPairKind::kUseExistingCheck;
    }
  }
  const auto diagonal = [](const Rect& r) {
    const int64_t x = gtl::delta(r, gtl::HORIZONTAL);
    const int64_t y = gtl::delta(r, gtl::VERTICAL);
    return x * x + y * y;
  };
  const auto narrow = [width](const Rect& r) {
    return gtl::delta(r, gtl::HORIZONTAL) < width
           || gtl::delta(r, gtl::VERTICAL) < width;
  };
  if (diagonal(marker) >= width * width || narrow(ra) || narrow(rb)) {
    return MetalPairKind::kNoViolation;
  }
  gtl::point_data<int32_t> center;
  gtl::center(center, marker);
  const auto hits = orderedRectangles(a.layer,
                                      center.x() - width,
                                      center.y() - width,
                                      center.x() + width,
                                      center.y() + width);
  // Whether hit id is a third rectangle of the net that covers the marker
  // and overlaps both rectangles with a diagonal of at least width.
  const auto bridges = [&](uint32_t id) {
    const auto& e = entries_[id];
    if (id == first || id == second || e.net != a.net) {
      return false;
    }
    const auto third = rectangle(e);
    if (!gtl::contains(third, marker) || narrow(third)) {
      return false;
    }
    auto ia = ra, ib = rb;
    return gtl::intersect(ia, third) && gtl::intersect(ib, third)
           && diagonal(ia) >= width * width && diagonal(ib) >= width * width;
  };
  if (std::ranges::any_of(hits, bridges)) {
    return MetalPairKind::kNoViolation;
  }
  return MetalPairKind::kInsufficientMetal;
}

DrcGeometryIndex::MetalPairKind DrcGeometryIndex::metalPair(
    uint32_t first,
    uint32_t second,
    const MetalRule& rule,
    bool ndr,
    Rect& marker) const
{
  if (first == second) {
    return MetalPairKind::kNoViolation;
  }
  const auto& a = entries_[first];
  const auto& b = entries_[second];
  marker = rectangle(a);
  const auto& ma = metal_attributes_[first];
  const auto& mb = metal_attributes_[second];
  if ((ma.flags & MetalSpacingFilter::kFixed)
      && (mb.flags & MetalSpacingFilter::kFixed)) {
    return MetalPairKind::kNoViolation;
  }
  for (const auto value : {a.xl, a.yl, a.xh, a.yh, b.xl, b.yl, b.xh, b.yh}) {
    if (value < -kMaxIndexCoordinate || value > kMaxIndexCoordinate) {
      return MetalPairKind::kUseExistingCheck;
    }
  }
  const int64_t ox
      = std::min(a.xh, b.xh) - static_cast<int64_t>(std::max(a.xl, b.xl));
  const int64_t oy
      = std::min(a.yh, b.yh) - static_cast<int64_t>(std::max(a.yl, b.yl));
  const int64_t dx = std::max<int64_t>(0, -ox), dy = std::max<int64_t>(0, -oy);
  if (dx > kMaxSquarable || dy > kMaxSquarable || dx * dx + dy * dy > INT32_MAX
      || ox < INT32_MIN || ox > INT32_MAX || oy < INT32_MIN || oy > INT32_MAX) {
    return MetalPairKind::kUseExistingCheck;
  }
  gtl::generalized_intersect(marker, rectangle(b));
  if (dx == 0 && dy == 0) {
    if ((ma.flags | mb.flags) & MetalSpacingFilter::kBlockage) {
      // Blockage clipping can split the marker; leave the pair to FlexGC.
      return MetalPairKind::kUseExistingCheck;
    }
    if (ox == 0) {
      gtl::bloat(marker, gtl::HORIZONTAL, 1);
    }
    if (oy == 0) {
      gtl::bloat(marker, gtl::VERTICAL, 1);
    }
    if (!routeIntersects(a, marker) && !routeIntersects(b, marker)) {
      return MetalPairKind::kNoViolation;
    }
    if (a.net == b.net) {
      return sameNet(first, second, marker);
    }
    return MetalPairKind::kShort;
  }
  const auto prl = static_cast<int32_t>(std::max(ox, oy));
  {
    const auto index = [](const auto& thresholds, int32_t value) {
      const auto it
          = std::lower_bound(thresholds.begin(), thresholds.end(), value);
      return it == thresholds.begin() ? static_cast<size_t>(0)
                                      : size_t(it - thresholds.begin() - 1);
    };
    auto spacing = rule.spacing[index(rule.widths, std::max(ma.width, mb.width))
                                    * rule.lengths.size()
                                + index(rule.lengths, prl)];
    if (!((ma.flags | mb.flags) & MetalSpacingFilter::kBlockage)
        && a.net == b.net && rule.same_net >= 0
        && (!rule.pg_only || (ma.flags & MetalSpacingFilter::kPowerGround))) {
      spacing = std::max(rule.same_net, rule.spacing.front());
    }
    if (ndr) {
      spacing = std::max({spacing, ma.ndr_spacing, mb.ndr_spacing});
    }
    if (spacing < 0 || spacing > kMaxSquarable) {
      return MetalPairKind::kUseExistingCheck;
    }
    if (dx * dx + dy * dy >= static_cast<int64_t>(spacing) * spacing) {
      return MetalPairKind::kNoViolation;
    }
  }
  EdgeSides sides = EdgeSides::kEither;
  if (prl > 0) {
    sides = dx == 0 ? EdgeSides::kBottomAndTop : EdgeSides::kLeftAndRight;
  }
  if (!polyEdges(a, b, marker, prl, sides)) {
    return MetalPairKind::kNoViolation;
  }
  if (!hasRoute(a, marker) && !hasRoute(b, marker)) {
    return MetalPairKind::kNoViolation;
  }
  return MetalPairKind::kParallelRunLength;
}

DrcGeometryIndex::MetalBatchResult DrcGeometryIndex::metalBatch(
    uint32_t layer,
    bool ndr,
    const std::vector<MetalTask>& tasks)
{
  requireInvariant(metal_rules_.contains(layer),
                   "metal batch on a layer without a rule");
  requireInvariant(!tasks.empty() && tasks.size() <= kMaxBatchSize,
                   "metal batch empty or over 256 tasks");
  for (const auto& task : tasks) {
    requireInvariant(task.id < entries_.size()
                         && entries_[task.id].layer == layer
                         && entries_[task.id].kind == EntryKind::kRectangle
                         && task.xl <= task.xh && task.yl <= task.yh,
                     "metal task that matches no routing rectangle");
  }
  MetalBatchResult result;
  result.events.resize(tasks.size());
  for (size_t t = 0; t < tasks.size(); ++t) {
    const auto& task = tasks[t];
    const auto hits
        = orderedRectangles(layer, task.xl, task.yl, task.xh, task.yh);
    for (auto id : hits) {
      Rect marker;
      const auto kind
          = metalPair(task.id, id, metal_rules_.at(layer), ndr, marker);
      if (kind == MetalPairKind::kUseExistingCheck) {
        result.events[t].push_back(
            {.kind = kind, .id = id, .xl = 0, .yl = 0, .xh = 0, .yh = 0});
      } else if (kind != MetalPairKind::kNoViolation) {
        result.events[t].push_back({
            .kind = kind,
            .id = id,
            .xl = gtl::xl(marker),
            .yl = gtl::yl(marker),
            .xh = gtl::xh(marker),
            .yh = gtl::yh(marker),
        });
      }
    }
  }
  return result;
}

void DrcGeometryIndex::prepareCutFixed()
{
  if (cut_fixed_.size() == entries_.size()) {
    return;
  }
  // Match FlexGC's fixed maximal-rectangle membership exactly, including CUT
  // duplicates.
  using Key = std::array<int32_t, 4>;
  std::map<std::pair<uint32_t, uint32_t>, std::set<Key>> fixed;
  for (const auto& [id, net] : nets_) {
    for (const auto& raw : net.raw) {
      if (raw.op == NetShapeOp::kFixedCut) {
        fixed[{id, raw.layer}].insert({raw.xl, raw.yl, raw.xh, raw.yh});
      }
    }
    for (const auto& [layer, set] : net.fixed_sets) {
      std::vector<Rect> rectangles;
      if (catalog_.layers.at(layer).kind == kCutLayer) {
        genericMaxRectangles(rectangles, set);
      }
      for (const auto& rect : rectangles) {
        fixed[{id, layer}].insert(
            {gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect)});
      }
    }
  }
  cut_fixed_.assign(entries_.size(), false);
  for (size_t i = 0; i < entries_.size(); ++i) {
    const auto& e = entries_[i];
    if (e.kind == EntryKind::kRectangle
        && catalog_.layers.at(e.layer).kind == kCutLayer) {
      const auto it = fixed.find({e.net, e.layer});
      cut_fixed_[i]
          = it != fixed.end() && it->second.contains({e.xl, e.yl, e.xh, e.yh});
    }
  }
}

DrcGeometryIndex::CutPairKind DrcGeometryIndex::cutPair(uint32_t source,
                                                        uint32_t target,
                                                        int32_t spacing,
                                                        uint32_t flags,
                                                        int32_t area) const
{
  const auto& a = entries_[source];
  const auto& b = entries_[target];
  if (source == target || ((flags & kDifferentNetOnly) && a.net == b.net)
      || (cut_fixed_[source] && cut_fixed_[target])) {
    return CutPairKind::kNoViolation;
  }
  for (auto v : {a.xl, a.yl, a.xh, a.yh, b.xl, b.yl, b.xh, b.yh}) {
    if (v < -kMaxIndexCoordinate || v > kMaxIndexCoordinate) {
      return CutPairKind::kUseExistingCheck;
    }
  }
  const Rect ra(a.xl, a.yl, a.xh, a.yh), rb(b.xl, b.yl, b.xh, b.yh);
  const auto dx = gtl::euclidean_distance(ra, rb, gtl::HORIZONTAL);
  const auto dy = gtl::euclidean_distance(ra, rb, gtl::VERTICAL);
  if (dx == 0 && dy == 0) {
    // FlexGC reports a cut short before the spacing and area checks, even on
    // the same net.
    return CutPairKind::kShort;
  }
  if ((flags & kAreaRule) && gtl::area(ra) < area && gtl::area(rb) < area) {
    return CutPairKind::kNoViolation;
  }
  uint64_t distance;
  if (flags & kCenterToCenter) {
    gtl::point_data<int32_t> ca, cb;
    gtl::center(ca, ra);
    gtl::center(cb, rb);
    distance = gtl::distance_squared(ca, cb);
  } else {
    distance = gtl::square_euclidean_distance(ra, rb);
  }
  return distance < static_cast<uint64_t>(spacing) * spacing
             ? CutPairKind::kSpacing
             : CutPairKind::kNoViolation;
}

DrcGeometryIndex::CutBatchResult DrcGeometryIndex::cutBatch(
    const std::vector<CutTask>& tasks)
{
  requireInvariant(!tasks.empty() && tasks.size() <= kMaxBatchSize,
                   "cut batch empty or over 256 tasks");
  for (const auto& task : tasks) {
    requireInvariant(
        task.id < entries_.size()
            && entries_[task.id].kind == EntryKind::kRectangle
            && catalog_.layers.at(entries_[task.id].layer).kind == kCutLayer
            && task.spacing >= 0 && task.spacing <= kMaxSquarable
            && (task.flags & ~(kDifferentNetOnly | kCenterToCenter | kAreaRule))
                   == 0
            && task.area >= 0,
        "cut task with a bad rectangle or rule");
  }
  prepareCutFixed();
  CutBatchResult result;
  result.events.resize(tasks.size());
  for (size_t ordinal = 0; ordinal < tasks.size(); ++ordinal) {
    const auto& task = tasks[ordinal];
    const auto& e = entries_[task.id];
    const int32_t spacing = task.spacing;
    const auto hits = orderedRectangles(e.layer,
                                        e.xl - spacing,
                                        e.yl - spacing,
                                        e.xh + spacing,
                                        e.yh + spacing);
    for (auto target : hits) {
      const auto kind
          = cutPair(task.id, target, spacing, task.flags, task.area);
      if (kind != CutPairKind::kNoViolation) {
        result.events[ordinal].push_back({.kind = kind, .target = target});
      }
    }
  }
  return result;
}

void DrcGeometryIndex::indexCutLayers(
    const std::vector<std::pair<uint32_t, std::vector<CutRule>>>& layers)
{
  requireInvariant(!layers.empty(), "no cut layers to index");
  std::map<uint32_t, std::vector<CutRule>> pending;
  for (const auto& [layer, rules] : layers) {
    requireInvariant(layer < catalog_.layers.size()
                         && catalog_.layers[layer].kind == kCutLayer
                         && !pending.contains(layer),
                     "indexed cut layer not a cut layer or listed twice");
    auto& list = pending[layer];
    std::set<uint32_t> ids;
    for (const auto& rule : rules) {
      requireInvariant(
          rule.rule < catalog_.rule_count && ids.insert(rule.rule).second
              && (rule.flags
                  & ~(kDifferentNetOnly | kCenterToCenter | kAreaRule))
                     == 0
              && rule.area >= 0,
          "indexed cut rule unknown, repeated or with bad flags");
      list.push_back(rule);
    }
  }
  indexed_cut_layers_ = std::move(pending);
  for (const auto& [layer, rules] : indexed_cut_layers_) {
    indexed_layers_.insert(layer);
  }
}

DrcGeometryIndex::IndexedCutResult DrcGeometryIndex::indexedCutLayer(
    uint32_t layer,
    uint32_t target_net)
{
  requireInvariant(indexed_cut_layers_.contains(layer)
                       && (target_net == kNone || nets_.contains(target_net)),
                   "indexed cut check on a layer or net outside the index");
  prepareCutFixed();
  IndexedCutResult result;
  auto inspectRule = [&](uint32_t id, const CutRule& rule) {
    const auto& a = entries_[id];
    const int32_t spacing = rule.spacing;
    for (auto other : orderedRectangles(layer,
                                        a.xl - spacing,
                                        a.yl - spacing,
                                        a.xh + spacing,
                                        a.yh + spacing)) {
      const auto kind = cutPair(id, other, spacing, rule.flags, rule.area);
      if (kind != CutPairKind::kNoViolation) {
        result.events.push_back({
            .rule = rule.rule,
            .kind = kind,
            .a = pairSide(id, cut_fixed_[id]),
            .b = pairSide(other, cut_fixed_[other]),
        });
      }
    }
  };
  auto inspect = [&](uint32_t id) {
    const auto& a = entries_[id];
    if (a.kind != EntryKind::kRectangle || a.layer != layer
        || (target_net != kNone && a.net != target_net)) {
      return;
    }
    for (const auto& rule : indexed_cut_layers_.at(layer)) {
      inspectRule(id, rule);
    }
  };
  // The layer list keeps FlexGC's net and pin order without rescanning
  // unrelated metal geometry for every CUT layer.
  if (const auto found = cut_ids_.find(layer); found != cut_ids_.end()) {
    for (auto id : found->second) {
      inspect(id);
    }
  }
  return result;
}

void DrcGeometryIndex::indexMetalLayers(
    bool use_min_obs,
    const std::vector<std::pair<uint32_t, MetalRule>>& layers)
{
  requireInvariant(!layers.empty(), "no routing layers to index");
  std::map<uint32_t, MetalRule> pending;
  // The caller offers only layers it has checked; these checks restate that.
  for (const auto& [layer, rule] : layers) {
    requireInvariant(
        layer < catalog_.layers.size()
            && catalog_.layers[layer].kind == kRoutingLayer
            && catalog_.layers[layer].min_width <= kMaxIndexWidth
            && !pending.contains(layer),
        "indexed metal layer not a routing layer, too wide or listed twice");
    requireInvariant(rule.same_net >= -1 && rule.same_net <= kMaxIndexSpacing,
                     "indexed metal same-net spacing out of range");
    requireInvariant(
        rule.valid()
            && *std::ranges::max_element(rule.spacing) <= kMaxIndexSpacing,
        "indexed metal spacing table malformed");
    pending.emplace(layer, rule);
  }
  indexed_metal_layers_ = std::move(pending);
  use_min_obs_ = use_min_obs;
  for (const auto& [layer, rule] : indexed_metal_layers_) {
    indexed_layers_.insert(layer);
  }
}

DrcGeometryIndex::IndexedMetalResult DrcGeometryIndex::indexedMetalLayer(
    uint32_t layer,
    int32_t window)
{
  requireInvariant(indexed_metal_layers_.contains(layer) && window >= 0,
                   "indexed metal check on a layer that is not indexed or "
                   "with a negative query reach");
  const auto& rule = indexed_metal_layers_.at(layer);
  // The query box is clamped to int32. Every indexed coordinate is within
  // kMaxIndexCoordinate, so clamping drops no rectangle.
  const auto reach = [](int32_t value, int64_t delta) {
    return static_cast<int32_t>(
        std::clamp<int64_t>(static_cast<int64_t>(value) + delta,
                            std::numeric_limits<int32_t>::min(),
                            std::numeric_limits<int32_t>::max()));
  };
  using Key = std::array<int32_t, 4>;
  requireInvariant(ndr_safe_, "indexed metal check with a nondefault rule net");
  metal_attributes_.resize(entries_.size());
  for (const auto i : layer_directory_[layer].rectangles) {
    const auto& e = entries_[i];
    const auto& owner = nets_.at(e.net).owner;
    int32_t width = std::min(e.xh - e.xl, e.yh - e.yl);
    const auto& keys = ruleGeometry(e.net, layer).fixed_rectangles;
    uint32_t flags
        = std::ranges::binary_search(keys, Key{e.xl, e.yl, e.xh, e.yh})
              ? MetalSpacingFilter::kFixed
              : 0u;
    const bool blockage = (owner.flags & kBlockageOwner) != 0;
    if (blockage && use_min_obs_) {
      width = catalog_.layers[layer].width;
    }
    if (blockage && owner.rule_width != -1) {
      width = owner.rule_width;
    }
    if (blockage) {
      flags |= MetalSpacingFilter::kBlockage;
    }
    requireInvariant(width >= 0,
                     "indexed metal rectangle with a negative width");
    metal_attributes_[i] = {.width = width, .ndr_spacing = 0, .flags = flags};
  }
  IndexedMetalResult result;
  const auto isFixed = [&](uint32_t id) {
    return (metal_attributes_[id].flags & MetalSpacingFilter::kFixed) != 0;
  };
  for (const auto id : layer_directory_[layer].rectangles) {
    const auto& a = entries_[id];
    const Words candidates
        = orderedRectangles(layer,
                            reach(a.xl, -static_cast<int64_t>(window)),
                            reach(a.yl, -static_cast<int64_t>(window)),
                            reach(a.xh, window),
                            reach(a.yh, window));
    for (auto other : candidates) {
      Rect marker;
      const auto kind = metalPair(id, other, rule, false, marker);
      if (kind != MetalPairKind::kNoViolation) {
        // kUseExistingCheck: blockage clipping, left to the existing FlexGC
        // check.
        result.events.push_back({
            .kind = kind,
            .xl = gtl::xl(marker),
            .yl = gtl::yl(marker),
            .xh = gtl::xh(marker),
            .yh = gtl::yh(marker),
            .a = pairSide(id, isFixed(id)),
            .b = pairSide(other, isFixed(other)),
        });
      }
    }
  }
  return result;
}

int DrcGeometryIndex::edgeTurn(uint32_t a, uint32_t b) const
{
  const auto& p = directed_edges_[a];
  const auto& q = directed_edges_[b];
  const int64_t cross = static_cast<int64_t>(p[2] - p[0]) * (q[3] - q[1])
                        - static_cast<int64_t>(p[3] - p[1]) * (q[2] - q[0]);
  return (cross > 0) - (cross < 0);
}

namespace {

EolEdgeQuery::Edge directedEdge(const std::array<int32_t, 4>& p)
{
  return {
      .x1 = p[0],
      .y1 = p[1],
      .x2 = p[2],
      .y2 = p[3],
      .pin = 0,
      .fixed = false,
  };
}

bool isHorizontal(frDirEnum direction)
{
  return direction == frDirEnum::E || direction == frDirEnum::W;
}

}  // namespace

frDirEnum DrcGeometryIndex::edgeDir(uint32_t id) const
{
  return EolEdgeQuery::direction(directedEdge(directed_edges_[id]));
}

DrcGeometryIndex::Rect DrcGeometryIndex::edgeTrigger(uint32_t id) const
{
  const auto box = EolEdgeQuery::trigger(directedEdge(directed_edges_[id]));
  return Rect(static_cast<int32_t>(box.xl),
              static_cast<int32_t>(box.yl),
              static_cast<int32_t>(box.xh),
              static_cast<int32_t>(box.yh));
}

DrcGeometryIndex::EolResult DrcGeometryIndex::eolLayer(
    uint32_t layer,
    bool ignore_long,
    bool vertical,
    const std::vector<EolRule>& rules)
{
  EolResult result;
  // Validate the complete layer before emitting anything. Unsupported numeric
  // inputs leave the whole family to FlexGC, not a partially checked layer.
  if (!eolLayerSupported(layer, rules)) {
    result.fallback = true;
    return result;
  }
  std::vector<bool> fixed(entries_.size(), false);
  Words edges = collectEolEdges(layer, fixed);
  size_t ring_index = 0;
  for (const auto id : edges) {
    if (eolEligible(id, layer, ignore_long, vertical, ring_index)) {
      checkEolEdge(id, layer, rules, fixed, result);
    }
  }
  return result;
}

bool DrcGeometryIndex::eolLayerSupported(
    uint32_t layer,
    const std::vector<EolRule>& rules) const
{
  requireInvariant(layer < catalog_.layers.size()
                       && catalog_.layers[layer].kind == kRoutingLayer,
                   "EOL check on a layer that is not a routing layer");
  std::set<uint32_t> rule_ids;
  for (const auto& rule : rules) {
    // The caller checks the value ranges before it asks the index.
    requireInvariant(
        rule.id < catalog_.rule_count && rule_ids.insert(rule.id).second,
        "EOL rule unknown or repeated");
  }
  return layer_directory_[layer].raw_safe;
}

DrcGeometryIndex::Words DrcGeometryIndex::collectEolEdges(
    uint32_t layer,
    std::vector<bool>& fixed) const
{
  Words edges;
  for (const auto& ring : layer_directory_[layer].rings) {
    for (auto i = ring.begin; i < ring.end; ++i) {
      fixed[i] = fixedEdge(entries_[i].net, layer, directed_edges_[i]);
      edges.push_back(i);
    }
  }
  return edges;
}

bool DrcGeometryIndex::eolEligible(uint32_t id,
                                   uint32_t layer,
                                   bool ignore_long,
                                   bool vertical,
                                   size_t& ring_index) const
{
  uint32_t previous, next;
  {
    const auto& rings = layer_directory_[layer].rings;
    while (id >= rings[ring_index].end) {
      ++ring_index;
    }
    const auto& ring = rings[ring_index];
    previous = id == ring.begin ? ring.end - 1 : id - 1;
    next = id + 1 == ring.end ? ring.begin : id + 1;
  }
  const auto direction = edgeDir(id);
  return (!ignore_long || !isAboveFirstMetal(layer)
          || (!isHorizontal(direction) != vertical))
         && edgeTurn(previous, id) == 1 && edgeTurn(id, next) == 1;
}

DrcGeometryIndex::Rect DrcGeometryIndex::eolRuleWindow(uint32_t id,
                                                       const EolRule& rule,
                                                       int side) const
{
  const auto& a = entries_[id];
  const auto direction = edgeDir(id);
  if (side >= 0) {
    const auto& p = directed_edges_[id];
    const size_t first = static_cast<size_t>(side) * 2;
    const auto x = p[first], y = p[first + 1];
    const auto s = rule.par_space, w = rule.within, v = rule.par_within;
    switch (direction) {
      case frDirEnum::E:
        return Rect(x - (side ? 0 : s), y - w, x + (side ? s : 0), y + v);
      case frDirEnum::W:
        return Rect(x - (side ? s : 0), y - v, x + (side ? 0 : s), y + w);
      case frDirEnum::N:
        return Rect(x - v, y - (side ? 0 : s), x + w, y + (side ? s : 0));
      default:
        return Rect(x - w, y - (side ? s : 0), x + v, y + (side ? 0 : s));
    }
  }
  const auto w = rule.within, s = rule.space;
  switch (direction) {
    case frDirEnum::E:
      return Rect(a.xl - w, a.yl - s, a.xh + w, a.yh);
    case frDirEnum::W:
      return Rect(a.xl - w, a.yl, a.xh + w, a.yh + s);
    case frDirEnum::N:
      return Rect(a.xl, a.yl - w, a.xh + s, a.yh + w);
    default:
      return Rect(a.xl - s, a.yl - w, a.xh, a.yh + w);
  }
}

bool DrcGeometryIndex::eolMarkerBlocked(uint32_t layer,
                                        const Rect& occupied) const
{
  const auto ids = orderedRectangles(layer,
                                     gtl::xl(occupied),
                                     gtl::yl(occupied),
                                     gtl::xh(occupied),
                                     gtl::yh(occupied));
  return std::ranges::any_of(ids, [&](uint32_t id) {
    return gtl::intersects(occupied, rectangle(entries_[id]), false);
  });
}

DrcGeometryIndex::PairSide DrcGeometryIndex::pairSide(uint32_t id,
                                                      bool fixed) const
{
  const auto& e = entries_[id];
  return PairSide{
      .net = e.net,
      .xl = e.xl,
      .yl = e.yl,
      .xh = e.xh,
      .yh = e.yh,
      .fixed = fixed,
  };
}

bool DrcGeometryIndex::eolRoutes(uint32_t edge,
                                 const Rect& window,
                                 const std::vector<bool>& fixed) const
{
  if (fixed[edge]) {
    return false;
  }
  auto trigger = edgeTrigger(edge);
  gtl::intersect(trigger, window);
  return routeIntersects(entries_[edge], trigger);
}

bool DrcGeometryIndex::eolParallelSide(uint32_t id,
                                       uint32_t layer,
                                       const EolRule& rule,
                                       int side,
                                       const std::vector<bool>& fixed,
                                       bool& has_route) const
{
  bool found = false;
  const auto window = eolRuleWindow(id, rule, side);
  for (auto other : edgeQuery(layer, window)) {
    const int turn = side ? edgeTurn(id, other) : edgeTurn(other, id);
    if (turn == -1 && gtl::intersects(window, edgeTrigger(other), false)) {
      found = true;
      if (!has_route && eolRoutes(other, window, fixed)) {
        has_route = true;
        break;
      }
    }
  }
  return found;
}

void DrcGeometryIndex::addEolMarker(uint32_t id,
                                    uint32_t other,
                                    uint32_t layer,
                                    const EolRule& rule,
                                    const std::vector<bool>& fixed,
                                    EolResult& result)
{
  auto marker = edgeTrigger(id);
  gtl::generalized_intersect(marker, edgeTrigger(other));
  auto occupied = marker;
  if (gtl::area(marker) == 0) {
    gtl::bloat(occupied,
               isHorizontal(edgeDir(id)) ? gtl::HORIZONTAL : gtl::VERTICAL,
               1);
  }
  if (!eolMarkerBlocked(layer, occupied)) {
    result.events.push_back({
        .rule = rule.id,
        .xl = gtl::xl(marker),
        .yl = gtl::yl(marker),
        .xh = gtl::xh(marker),
        .yh = gtl::yh(marker),
        .a = pairSide(id, fixed[id]),
        .b = pairSide(other, fixed[other]),
    });
  }
}

void DrcGeometryIndex::checkEolRule(uint32_t id,
                                    uint32_t layer,
                                    const EolRule& rule,
                                    const std::vector<bool>& fixed,
                                    EolResult& result)
{
  const auto& a = entries_[id];
  const auto direction = edgeDir(id);
  bool has_route = !fixed[id] && routeIntersects(a, edgeTrigger(id));
  bool sides_found = true;
  if (rule.parallel) {
    // Both sides are always searched; either may set has_route.
    const bool first = eolParallelSide(id, layer, rule, 0, fixed, has_route);
    const bool second = eolParallelSide(id, layer, rule, 1, fixed, has_route);
    sides_found = rule.two ? first && second : first || second;
  }
  if (sides_found) {
    const auto window = eolRuleWindow(id, rule, -1);
    for (auto other : edgeQuery(layer, window)) {
      const auto& b = entries_[other];
      if ((a.net != b.net || a.pin != b.pin) && (!fixed[id] || !fixed[other])
          && EolEdgeQuery::opposite(direction, edgeDir(other))
          && gtl::intersects(window, edgeTrigger(other), false)
          && (has_route || eolRoutes(other, window, fixed))) {
        addEolMarker(id, other, layer, rule, fixed, result);
      }
    }
  }
}

void DrcGeometryIndex::checkEolEdge(uint32_t id,
                                    uint32_t layer,
                                    const std::vector<EolRule>& rules,
                                    const std::vector<bool>& fixed,
                                    EolResult& result)
{
  const auto& a = entries_[id];
  const auto length
      = static_cast<int64_t>(a.xh) - a.xl + static_cast<int64_t>(a.yh) - a.yl;
  for (const auto& rule : rules) {
    if (length < rule.width) {
      checkEolRule(id, layer, rule, fixed, result);
    }
  }
}

std::span<const DrcGeometryIndex::Pin> DrcGeometryIndex::layerPins(
    const Net& net,
    uint32_t layer) const
{
  const auto first = std::ranges::lower_bound(net.pins, layer, {}, &Pin::layer);
  const auto last = std::upper_bound(
      first, net.pins.end(), layer, [](uint32_t value, const Pin& pin) {
        return value < pin.layer;
      });
  return {first, last};
}

DrcGeometryIndex::ShapeLayerResult DrcGeometryIndex::shapeLayer(
    const ShapeRules& rules,
    uint32_t target,
    bool ignore_area,
    const Rect& drc_box) const
{
  const auto layer = rules.layer;
  ShapeLayerResult result;
  result.layer = layer;
  // Decide for the whole layer, before emitting any event, whether the index
  // checks it or FlexGC does. This bound also keeps polygon area products
  // within signed 64 bits.
  if (!shapeLayerSupported(rules, target)) {
    result.fallback = true;
    return result;
  }
  const auto width = catalog_.layers[layer].min_width;
  for (const auto& [id, net] : nets_) {
    if (target == kNone || target == id) {
      const Set& fixed = fixedSet(id, layer);
      for (const auto& pin : layerPins(net, layer)) {
        checkShapePin(
            id, pin, rules, fixed, width, ignore_area, drc_box, result);
      }
    }
  }
  return result;
}

bool DrcGeometryIndex::shapeLayerSupported(const ShapeRules& rules,
                                           uint32_t target) const
{
  const auto layer = rules.layer;
  const auto inRange = [](const Pin& pin) {
    Rect bounds;
    gtl::extents(bounds, pin.polygon);
    return std::ranges::none_of(rectangleKey(bounds), [](auto value) {
      return value < -kMaxIndexCoordinate || value > kMaxIndexCoordinate;
    });
  };
  for (const auto& [id, net] : nets_) {
    if ((target == kNone || target == id)
        && !std::ranges::all_of(layerPins(net, layer), inRange)) {
      return false;
    }
  }
  return true;
}

void DrcGeometryIndex::checkShapePin(uint32_t id,
                                     const Pin& pin,
                                     const ShapeRules& rules,
                                     const Set& fixed,
                                     uint32_t width,
                                     bool ignore_area,
                                     const Rect& drc_box,
                                     ShapeLayerResult& result) const
{
  using gtl::operators::operator&;
  const auto layer = rules.layer;
  const auto routeOverlaps = [&](const auto& polygon) {
    Set intersection = ruleGeometry(id, layer).route & polygon;
    return !gtl::empty(intersection);
  };
  const auto hasFixedEdge = [&](const Poly& polygon) {
    bool found = false;
    eachRing(polygon, [&](const auto& ring) {
      std::vector<uint64_t> points;
      for (const auto& point : ring) {
        points.push_back(pointKey(point));
      }
      const auto& keys = ruleGeometry(id, layer).fixed_edges;
      for (size_t i = 0; i < points.size(); ++i) {
        const auto key = std::pair{points[i], points[(i + 1) % points.size()]};
        found |= std::ranges::binary_search(keys, key);
      }
    });
    return found;
  };
  const auto emit = [&](uint32_t rule, const Rect& box) {
    result.events.push_back({
        .net = id,
        .rule = rule,
        .xl = gtl::xl(box),
        .yl = gtl::yl(box),
        .xh = gtl::xh(box),
        .yh = gtl::yh(box),
    });
  };
  // Whether the fixed shapes cover all of rect.
  const auto covered = [&](const Rect& rect) {
    Set intersection = fixed & rect;
    return gtl::area(intersection) == gtl::area(rect);
  };
  Rect bounds;
  gtl::extents(bounds, pin.polygon);
  const bool is_rectangle
      = pin.polygon.size() == 4 && pin.polygon.size_holes() == 0;
  Set::value_type events;
  if (!is_rectangle) {
    events = canonicalEvents(pin.polygon);
  }
  for (auto direction : {gtl::HORIZONTAL, gtl::VERTICAL}) {
    std::vector<Rect> rectangles;
    if (is_rectangle) {
      rectangles.push_back(bounds);
    } else {
      if (direction == gtl::VERTICAL) {
        for (auto& event : events) {
          std::swap(event.first, event.second.first);
        }
        gtl::polygon_sort(events.begin(), events.end());
      }
      canonicalRectangles(rectangles, events, direction);
    }
    for (const auto& rect : rectangles) {
      if (gtl::delta(rect, direction) < width && !covered(rect)) {
        emit(rules.width_rule, rect);
      }
    }
  }
  if (!ignore_area && rules.area_rule != kNone
      && gtl::area(pin.polygon) < rules.min_area
      && gtl::contains(drc_box, bounds) && !hasFixedEdge(pin.polygon)) {
    emit(rules.area_rule, bounds);
  }
  const auto grid = static_cast<int32_t>(catalog_.grid);
  for (const auto& rect : pin.rectangles) {
    if ((gtl::xl(rect) % grid || gtl::yl(rect) % grid || gtl::xh(rect) % grid
         || gtl::yh(rect) % grid)
        && routeOverlaps(rect)) {
      emit(rules.grid_rule, rect);
    }
  }
  for (auto hole = pin.polygon.begin_holes(); hole != pin.polygon.end_holes();
       ++hole) {
    for (const auto& rule : rules.holes) {
      if (gtl::area(*hole) < rule.min_area && routeOverlaps(pin.polygon)) {
        Rect box;
        gtl::extents(box, *hole);
        emit(rule.rule, box);
      }
    }
  }
}

std::vector<DrcGeometryIndex::ShapeLayerResult> DrcGeometryIndex::shapeBatch(
    uint32_t target,
    bool ignore_area,
    const std::vector<ShapeRules>& layers) const
{
  requireInvariant(target == kNone || nets_.contains(target),
                   "shape check for a net outside the index");
  requireWithinLimit(catalog_.grid > 0 && catalog_.grid <= INT32_MAX,
                     StandaloneLimit::kInputRange,
                     "invalid shape grid");
  requireInvariant(!layers.empty() && layers.size() <= catalog_.layers.size(),
                   "shape batch empty or with too many layers");
  std::set<uint32_t> unique;
  for (const auto& rules : layers) {
    requireWithinLimit(rules.xl <= rules.xh && rules.yl <= rules.yh,
                       StandaloneLimit::kInputRange,
                       "invalid shape box");
    requireInvariant(rules.layer < catalog_.layers.size()
                         && unique.insert(rules.layer).second
                         && catalog_.layers[rules.layer].kind == kRoutingLayer
                         && rules.width_rule < catalog_.rule_count
                         && rules.grid_rule < catalog_.rule_count
                         && (rules.area_rule == kNone
                             || rules.area_rule < catalog_.rule_count),
                     "invalid shape rules");
    requireWithinLimit(catalog_.layers[rules.layer].min_width <= INT32_MAX,
                       StandaloneLimit::kInputRange,
                       "shape layer width exceeds the 32-bit range");
    for (const auto& hole : rules.holes) {
      requireInvariant(hole.rule < catalog_.rule_count, "invalid hole rule");
    }
  }
  std::vector<ShapeLayerResult> result;
  result.reserve(layers.size());
  for (const auto& layer : layers) {
    const Rect drc_box(layer.xl, layer.yl, layer.xh, layer.yh);
    result.push_back(shapeLayer(layer, target, ignore_area, drc_box));
  }
  return result;
}

}  // namespace drt

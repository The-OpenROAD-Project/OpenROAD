// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gc/DrcTileSession.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "db/gcObj/gcNet.h"
#include "db/gcObj/gcShape.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frTechObject.h"
#include "frBaseTypes.h"
#include "gc/DrcGeometryIndex.h"
#include "gc/DrcNetShapes.h"
#include "gc/FixedShapeSource.h"
#include "gc/MetalSpacingFilter.h"
#include "gc/StandaloneLimits.h"

namespace drt {

DrcTileSession::Catalog DrcTileSession::catalog(frTechObject* tech)
{
  Catalog c;
  c.grid = tech->getManufacturingGrid();
  for (const auto& l : tech->getLayers()) {
    c.layers.push_back({
        .kind = static_cast<uint32_t>(l->getType().getValue()),
        .width = l->getWidth(),
        .min_width = l->getMinWidth(),
    });
  }
  while (tech->getConstraint(c.rule_count)) {
    ++c.rule_count;
  }
  return c;
}

MetalSpacingFilter::Table DrcTileSession::prlTable(frLayer* layer)
{
  MetalSpacingFilter::Table table;
  auto* spacing = layer->getMinSpacing();
  // A layer without a PRL minimum spacing table, or with spacing range
  // rules, gets an empty table, which leaves it to the existing FlexGC check.
  if (!spacing
      || spacing->typeId() != frConstraintTypeEnum::frcSpacingTablePrlConstraint
      || layer->hasSpacingRangeConstraints()) {
    return table;
  }
  auto lookup
      = static_cast<frSpacingTablePrlConstraint*>(spacing)->getLookupTbl();
  const auto& widths = lookup.getRows();
  const auto& lengths = lookup.getCols();
  table.widths.assign(widths.begin(), widths.end());
  table.lengths.assign(lengths.begin(), lengths.end());
  for (const auto& row : lookup.getValues()) {
    table.spacing.insert(table.spacing.end(), row.begin(), row.end());
  }
  if (layer->hasSpacingSamenet()) {
    auto* same = layer->getSpacingSamenet();
    table.same_net = same->getMinSpacing();
    table.pg_only = same->hasPGonly();
  }
  return table;
}

uint32_t DrcTileSession::cutRuleFlags(const frCutSpacingConstraint* con,
                                      frLayer* layer)
{
  uint32_t flags = 0;
  if (!con->hasSameNet() && layer->hasCutSpacing(true)) {
    flags |= DrcGeometryIndex::kDifferentNetOnly;
  }
  if (con->hasCenterToCenter()) {
    flags |= DrcGeometryIndex::kCenterToCenter;
  }
  if (con->isArea()) {
    flags |= DrcGeometryIndex::kAreaRule;
  }
  return flags;
}

bool DrcTileSession::checksWithoutCutPins(frConstraintTypeEnum type)
{
  using Type = frConstraintTypeEnum;
  switch (type) {
    case Type::frcShortConstraint:
    case Type::frcAreaConstraint:
    case Type::frcMinWidthConstraint:
    case Type::frcSpacingConstraint:
    case Type::frcSpacingEndOfLineConstraint:
    case Type::frcSpacingEndOfLineParallelEdgeConstraint:
    case Type::frcSpacingTableConstraint:
    case Type::frcSpacingTablePrlConstraint:
    case Type::frcSpacingTableTwConstraint:
    case Type::frcCutSpacingConstraint:
    case Type::frcMinStepConstraint:
    case Type::frcOffGridConstraint:
    case Type::frcMinEnclosedAreaConstraint:
    case Type::frcNonSufficientMetalConstraint:
    case Type::frcSpacingSamenetConstraint:
    case Type::frcRecheckConstraint:
    case Type::frcSpacingTableInfluenceConstraint:
      return true;
    default:
      return false;
  }
}

void DrcTileSession::bindSource(
    const std::shared_ptr<const FixedShapeSource>& snapshot)
{
  if (!snapshot || source_) {
    return;
  }
  geometry_index.bindSource(snapshot);
  source_ = snapshot;
}

void DrcTileSession::indexCutLayers(frTechObject* tech,
                                    const std::vector<gcNet*>& nets)
{
  // Index no CUT layer if any rule of the design may need CUT gcPins.
  bool eligible = true;
  for (uint32_t i = 0; auto* con = tech->getConstraint(i); ++i) {
    eligible &= checksWithoutCutPins(con->typeId());
  }
  std::map<uint32_t, std::vector<frCutSpacingConstraint*>> rules;
  const auto addRules = [&](const auto& layer) {
    auto& list = rules[layer->getLayerNum()];
    for (bool same : {false, true}) {
      for (auto* con : layer->getCutSpacing(same)) {
        eligible &= !con->hasSecondLayer() && !con->isAdjacentCuts()
                    && !con->isParallelOverlap() && con->getCutSpacing() >= 0
                    && con->getCutSpacing() <= kMaxSquarable;
        list.push_back(con);
      }
      for (auto* con : layer->getInterLayerCutSpacingConstraint(same)) {
        eligible &= con == nullptr;
      }
    }
  };
  for (const auto& layer : tech->getLayers()) {
    if (layer->getType() == odb::dbTechLayerType::CUT) {
      addRules(layer);
    }
  }
  for (auto* net : nets) {
    for (const auto& s : net->getDrcShapes().shapes) {
      if (rules.contains(s.layer)) {
        eligible
            &= isCut(s.op) && s.xl < s.xh && s.yl < s.yh
               && s.xl >= -kMaxIndexCoordinate && s.yl >= -kMaxIndexCoordinate
               && s.xh <= kMaxIndexCoordinate && s.yh <= kMaxIndexCoordinate;
      }
    }
  }
  if (!eligible || rules.empty()) {
    return;
  }
  std::vector<std::pair<uint32_t, std::vector<CutRule>>> layers;
  for (const auto& [layer, list] : rules) {
    auto& out = layers.emplace_back(layer, std::vector<CutRule>{}).second;
    for (const auto* con : list) {
      const auto flags = cutRuleFlags(con, tech->getLayer(layer));
      out.push_back({
          .rule = static_cast<uint32_t>(con->getId()),
          .spacing = con->getCutSpacing(),
          .flags = flags,
          .area = con->isArea() ? con->getCutArea() : 0,
      });
    }
  }
  geometry_index.indexCutLayers(layers);
  indexed_cut_layers = std::move(rules);
}

namespace {

bool metalIndexable(frTechObject* tech, const std::vector<gcNet*>& nets)
{
  // Every rule of the design must be one checksWithoutCutPins accepts, which
  // rules out every cross-layer check. Per-layer exclusions in metalRuleFor
  // keep the gcPins of a layer with rule families the index does not check.
  for (uint32_t id = 0; auto* con = tech->getConstraint(id); ++id) {
    if (!DrcTileSession::checksWithoutCutPins(con->typeId())) {
      return false;
    }
  }
  for (auto* net : nets) {
    if (net->isNondefault() || !net->getSpecialSpcRects().empty()
        || net->getMinSpacing() != -1) {
      return false;
    }
    for (const auto& raw : net->getDrcShapes().shapes) {
      if (raw.xl < -kMaxIndexCoordinate || raw.yl < -kMaxIndexCoordinate
          || raw.xh > kMaxIndexCoordinate || raw.yh > kMaxIndexCoordinate) {
        return false;
      }
    }
  }
  return true;
}

std::optional<DrcGeometryIndex::MetalRule> metalRuleFor(frTechObject* tech,
                                                        frLayer* layer)
{
  using Type = frConstraintTypeEnum;
  auto* spacing = layer->getMinSpacing();
  // The spacing table influence rule is checked from the layer's gcPins
  // (checkMetalSpacingTableInfluence). It is set on the layer, not added to
  // getConstraints(), so the loop below does not see it.
  if (!spacing || spacing->typeId() != Type::frcSpacingTablePrlConstraint
      || layer->hasSpacingRangeConstraints() || layer->getMinStepConstraint()
      || !layer->getLef58MinStepConstraints().empty()
      || layer->hasLef58AreaConstraint() || layer->getLef58RectOnlyConstraint()
      || layer->hasSpacingTableInfluence() || !layer->getMinWidthConstraint()
      || !layer->getOffGridConstraint() || layer->getMinWidth() > kMaxIndexWidth
      || tech->getManufacturingGrid() <= 0) {
    return std::nullopt;
  }
  bool supported = true;
  for (auto* con : layer->getConstraints()) {
    switch (con->typeId()) {
      case Type::frcShortConstraint:
      case Type::frcAreaConstraint:
      case Type::frcMinWidthConstraint:
      // The LEF reader registers the legacy table in constraints_
      // and the identical PRL table in minSpc_. The PRL type was checked
      // above.
      case Type::frcSpacingTableConstraint:
      case Type::frcSpacingTablePrlConstraint:
      case Type::frcSpacingEndOfLineConstraint:
      case Type::frcSpacingEndOfLineParallelEdgeConstraint:
      case Type::frcOffGridConstraint:
      case Type::frcMinEnclosedAreaConstraint:
      case Type::frcNonSufficientMetalConstraint:
      case Type::frcSpacingSamenetConstraint:
      case Type::frcRecheckConstraint:
        break;
      default:
        supported = false;
    }
  }
  if (!layer->getLef58SpacingEndOfLineConstraints().empty()
      || !layer->getLef58EolKeepOutConstraints().empty()
      || !layer->getLef58EolExtConstraints().empty()) {
    supported = false;
  }
  for (auto* rule : layer->getEolSpacing()) {
    for (auto value :
         {rule->getEolWidth(), rule->getMinSpacing(), rule->getEolWithin()}) {
      supported &= value >= 0 && value <= kMaxEolValue;
    }
    if (rule->hasParallelEdge()) {
      for (auto value : {rule->getParSpace(), rule->getParWithin()}) {
        supported &= value >= 0 && value <= kMaxEolValue;
      }
    }
  }
  auto table = DrcTileSession::prlTable(layer);
  supported &= table.valid();
  for (auto value : table.spacing) {
    supported &= value <= kMaxIndexSpacing;
  }
  if (layer->hasSpacingSamenet()) {
    supported &= !table.pg_only && table.same_net >= 0
                 && table.same_net <= kMaxIndexSpacing;
  }
  if (layer->getAreaConstraint()) {
    supported &= layer->getAreaConstraint()->getMinArea() >= 0;
  }
  for (auto* hole : layer->getMinEnclosedAreaConstraints()) {
    supported &= hole->getArea() >= 0;
  }
  if (!supported) {
    return std::nullopt;
  }
  return table;
}

}  // namespace

void DrcTileSession::indexMetalLayers(frTechObject* tech,
                                      const std::vector<gcNet*>& nets,
                                      bool use_min_obs)
{
  // The indexed metal check requires the cut layers to be indexed too.
  if (indexed_cut_layers.empty()) {
    return;
  }
  if (!metalIndexable(tech, nets)) {
    return;
  }
  std::vector<std::pair<uint32_t, MetalRule>> layers;
  for (const auto& ptr : tech->getLayers()) {
    auto* layer = ptr.get();
    if (layer->getType() == odb::dbTechLayerType::ROUTING) {
      auto rule = metalRuleFor(tech, layer);
      if (rule) {
        indexed_metal_layers.insert(layer->getLayerNum());
        layers.emplace_back(static_cast<uint32_t>(layer->getLayerNum()),
                            std::move(*rule));
      }
    }
  }
  if (!indexed_metal_layers.empty()) {
    geometry_index.indexMetalLayers(use_min_obs, layers);
  }
}

DrcTileSession::NetInput DrcTileSession::netInput(gcNet* net,
                                                  frTechObject* tech)
{
  auto& net_shapes = net->getDrcShapes();
  Owner owner{
      .flags = net->isBlockage() ? DrcGeometryIndex::kBlockageOwner : 0u,
      .ndr = DrcGeometryIndex::kNone,
      .rule_width = net->getDesignRuleWidth(),
  };
  if (net->hasOwner() && net->getFrNet()
      && net->getFrNet()->getNondefaultRule()) {
    const auto* ndr = net->getFrNet()->getNondefaultRule();
    for (uint32_t i = 0; i < tech->getNondefaultRules().size(); ++i) {
      if (tech->getNondefaultRules()[i].get() == ndr) {
        owner.ndr = i;
      }
    }
  }
  NetInput input{
      .id = static_cast<uint32_t>(net->getId()),
      .owner = owner,
      .raw = {},
      .refs = {},
  };
  input.raw = net_shapes.shapes;
  if (source_) {
    input.refs = net_shapes.source_ids;
  }
  return input;
}

size_t DrcTileSession::batchBytes(const NetInput& input) const
{
  size_t bytes = 36;
  for (size_t i = 0; i < input.raw.size(); ++i) {
    bytes += (source_ && input.refs[i] != DrcGeometryIndex::kNone) ? 4 : 24;
  }
  return bytes;
}

void DrcTileSession::prepare(gcNet* net, frTechObject* tech)
{
  auto& net_shapes = net->getDrcShapes();
  bindSource(net_shapes.source);
  auto it = prepared.find(net->getId());
  GeometryReply decoded;
  if (it != prepared.end()) {
    decoded = std::move(it->second);
    prepared.erase(it);
  } else {
    decoded = geometry_index.replace(netInput(net, tech),
                                     static_cast<bool>(source_));
    index_valid = false;
  }
  staged_.clear();
  staged_.resize(tech->getLayers().size());
  for (auto& pin : decoded.pins) {
    staged_[pin.layer].push_back(std::move(pin));
  }
  net->getIndexFixedPolygons().clear();
  net->getIndexFixedRectangles().clear();
  net->getIndexMemberships().clear();
  net->getIndexOmittedLayers() = std::move(decoded.omitted);
  for (const auto& [layer, count] : net->getIndexOmittedLayers()) {
    requireInvariant(
        indexed_cut_layers.contains(layer)
            || indexed_metal_layers.contains(layer),
        "omitted layer neither an indexed cut nor an indexed metal layer");
  }
  for (auto& [layer, classes] : decoded.classified) {
    requireInvariant(
        tech->getLayer(layer)->getType() != odb::dbTechLayerType::CUT,
        "index classification on a cut layer");
    net->getIndexMemberships().emplace(layer, std::move(classes));
  }
  for (auto& fixed : decoded.fixed) {
    net->getIndexFixedPolygons().emplace(fixed.layer,
                                         std::move(fixed.polygons));
    net->getIndexFixedRectangles().emplace(fixed.layer,
                                           std::move(fixed.rectangles));
  }
}

void DrcTileSession::prepareBatch(const std::vector<gcNet*>& nets,
                                  const std::vector<NetInput>& inputs)
{
  requireInvariant(prepared.empty(), "index batch not fully used");
  auto replies
      = geometry_index.replaceBatch(inputs, static_cast<bool>(source_));
  index_valid = false;
  for (size_t i = 0; i < nets.size(); ++i) {
    prepared.emplace(static_cast<uint32_t>(nets[i]->getId()),
                     std::move(replies.at(i)));
  }
}

void DrcTileSession::index()
{
  if (index_valid) {
    return;
  }
  clearPrefetch();
  index_entries_ = geometry_index.index();
  index_valid = true;
}

void DrcTileSession::prepareNet(gcNet* net,
                                frTechObject* tech,
                                const std::shared_ptr<DrcTileSession>& session)
{
  // initialize() creates the session and indexes its layers first.
  requireInvariant(static_cast<bool>(session),
                   "net prepared without a tile session");
  session->prepare(net, tech);
}

void DrcTileSession::polygons(gcNet* net) const
{
  for (size_t layer = 0; layer < staged_.size(); ++layer) {
    for (const auto& pin : staged_[layer]) {
      net->addPin(pin.polygon, layer);
    }
  }
}

bool DrcTileSession::offerCut(gcRect* rect,
                              frCutSpacingConstraint* con,
                              frTechObject* tech,
                              std::vector<CutTask>& tasks,
                              std::vector<CutKey>& keys)
{
  if (con->hasSecondLayer() || con->isAdjacentCuts() || con->isParallelOverlap()
      || con->getCutSpacing() < 0 || con->getCutSpacing() > kMaxSquarable) {
    return false;
  }
  const int64_t margin = con->getCutSpacing();
  if (static_cast<int64_t>(gtl::xl(*rect)) - margin < INT32_MIN
      || static_cast<int64_t>(gtl::yl(*rect)) - margin < INT32_MIN
      || static_cast<int64_t>(gtl::xh(*rect)) + margin > INT32_MAX
      || static_cast<int64_t>(gtl::yh(*rect)) + margin > INT32_MAX) {
    return false;
  }
  const auto id = rectangle_ids.at(rect);
  const auto flags = cutRuleFlags(con, tech->getLayer(rect->getLayerNum()));
  tasks.push_back({
      .id = id,
      .spacing = con->getCutSpacing(),
      .flags = flags,
      .area = con->isArea() ? con->getCutArea() : 0,
  });
  keys.emplace_back(id, con);
  return true;
}

void DrcTileSession::prepareCuts(const std::vector<CutTask>& tasks,
                                 const std::vector<CutKey>& keys)
{
  constexpr size_t kBatch = DrcGeometryIndex::kMaxBatchSize;
  for (size_t first = 0; first < keys.size(); first += kBatch) {
    const auto count = std::min(kBatch, keys.size() - first);
    const std::vector<CutTask> batch(tasks.begin() + first,
                                     tasks.begin() + first + count);
    auto result = geometry_index.cutBatch(batch);
    for (const auto& events : result.events) {
      for (const auto& event : events) {
        requireInvariant(event.target != DrcGeometryIndex::kNone,
                         "cut event without a target");
      }
    }
    for (size_t i = first; i < first + count; ++i) {
      cut_events.emplace(keys[i], std::move(result.events[i - first]));
    }
  }
}

void DrcTileSession::prefetchRectangles(const std::vector<QueryKey>& queries)
{
  clearPrefetch();
  for (const auto& q : queries) {
    prefetched_.try_emplace(q);
  }
  auto begin = prefetched_.begin();
  while (begin != prefetched_.end()) {
    auto end = begin;
    std::vector<RectQuery> request;
    while (end != prefetched_.end()
           && request.size() < DrcGeometryIndex::kMaxBatchSize) {
      const auto& k = end->first;
      request.push_back({
          .layer = static_cast<uint32_t>(k[0]),
          .xl = k[1],
          .yl = k[2],
          .xh = k[3],
          .yh = k[4],
      });
      ++end;
    }
    auto replies = geometry_index.orderedRectBatch(request);
    auto reply = replies.begin();
    for (auto it = begin; it != end; ++it, ++reply) {
      it->second.ids = std::move(*reply);
    }
    begin = end;
  }
}

}  // namespace drt

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/Extractor.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "fsv/BlockShapes.h"
#include "fsv/Geometry.h"
#include "fsv/Stack.h"
#include "odb/db.h"
#include "odb/dbExtControl.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/normalizeWireConnectivity.h"
#include "openroad/pex/Evaluator.h"
#include "openroad/pex/ExtractOptions.h"
#include "openroad/pex/Index.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/Network.h"
#include "openroad/pex/Patterns.h"
#include "openroad/pex/Resistance.h"
#include "openroad/pex/Surroundings.h"
#include "utl/ThreadPool.h"

namespace pex {

namespace {

// The point of a box at `at` along its long axis, on its center line.
odb::Point pointAt(const EvalBox& box, const double at)
{
  const int along = static_cast<int>(std::lround(at));
  if (box.rect.dx() >= box.rect.dy()) {
    return {along, box.rect.yCenter()};
  }
  return {box.rect.xCenter(), along};
}

// The node of a place nearer to it: a resistor's source or target.
int nearer(const NetPlace& place, const Network& network)
{
  if (place.resistor < 0) {
    return place.node;
  }
  const NetResistor& resistor = network.resistors[place.resistor];
  return place.fraction < 0.5 ? resistor.source : resistor.target;
}

// Splits a ground capacitance between a resistor's ends by where it lies.
void addGround(const NetPlace& place,
               const double value,
               const Network& network,
               std::vector<double>& ground)
{
  if (place.resistor < 0) {
    ground[place.node] += value;
    return;
  }
  const NetResistor& resistor = network.resistors[place.resistor];
  ground[resistor.source] += (1 - place.fraction) * value;
  ground[resistor.target] += place.fraction * value;
}

// The id a BoxOrigin keeps for a net shape: see BoxOrigin.
int originId(const fsv::BlockShape& shape)
{
  switch (shape.source) {
    case fsv::BlockShape::Source::kWire:
      return shape.shape_id;
    case fsv::BlockShape::Source::kITermPin:
      return static_cast<int>(shape.iterm->getId());
    case fsv::BlockShape::Source::kBTermPin:
      return static_cast<int>(shape.bterm->getId());
    default:
      return -1;
  }
}

// Merges the pads among the boxes from `first` on as mergePads does, each
// box left keeping the origin of the first box it came from.
void mergeNetPads(BlockBoxes& result, const size_t first)
{
  const std::vector<int> from = mergePads(result.boxes, first);
  if (from.size() == result.origins.size() - first) {
    return;
  }
  std::vector<BoxOrigin> origins;
  origins.reserve(from.size());
  for (const int source_box : from) {
    origins.push_back(result.origins[source_box]);
  }
  result.origins.resize(first);
  result.origins.insert(result.origins.end(), origins.begin(), origins.end());
}

}  // namespace

std::vector<int> BlockBoxes::netBoxes(const NetIndex net) const
{
  std::vector<int> ids;
  for (int box = net_first[net]; box < net_first[net + 1]; box++) {
    if (!pin(box)) {
      ids.push_back(box);
    }
  }
  return ids;
}

bool BlockBoxes::pin(const int box) const
{
  return boxes[box].pin;
}

BlockBoxes readBlockBoxes(odb::dbBlock* block,
                          const fsv::Stack& stack,
                          const Evaluator& evaluator)
{
  BlockBoxes result;
  const double dbu = block->getDbUnitsPerMicron();
  std::map<std::string, int> layers;
  std::vector<fsv::Stack::ZExtent> z_extents;
  for (int layer = 0; layer < evaluator.layerCount(); layer++) {
    layers[evaluator.layerName(layer)] = layer;
    z_extents.push_back(stack.zExtent(stack.layer(evaluator.layerName(layer))));
  }
  // The layer of a shape; -1 for a cut, -2 for neither.
  std::set<std::string> unknown;
  auto layerOf = [&](odb::dbTechLayer* layer) {
    const auto it = layers.find(layer->getName());
    if (it != layers.end()) {
      return it->second;
    }
    if (layer->getType() == odb::dbTechLayerType::ROUTING) {
      unknown.insert(layer->getName());
    }
    return layer->getType() == odb::dbTechLayerType::CUT ? -1 : -2;
  };
  auto toBox = [&](const odb::Rect& rect, const int layer) {
    return fsv::Box{
        .lo = {rect.xMin() / dbu, rect.yMin() / dbu, z_extents[layer].bottom},
        .hi = {rect.xMax() / dbu, rect.yMax() / dbu, z_extents[layer].top},
    };
  };
  // The net boxes on conductor layers, which trim the obstructions.
  std::vector<fsv::Box> net_boxes;
  for (odb::dbNet* net : block->getNets()) {
    const NetIndex index = static_cast<NetIndex>(result.nets.size());
    result.nets.push_back(net);
    result.net_first.push_back(static_cast<int>(result.boxes.size()));
    // The instance pins follow the net's other boxes, unmerged with them.
    std::vector<const fsv::BlockShape*> pins;
    const std::vector<fsv::BlockShape> shapes = fsv::netShapes(net);
    auto add = [&](const fsv::BlockShape& shape, const int layer) {
      result.boxes.push_back({
          .net = index,
          .layer = layer,
          .rect = shape.rect,
          .pin = shape.source == fsv::BlockShape::Source::kITermPin,
      });
      result.origins.push_back({.source = shape.source, .id = originId(shape)});
      if (layer >= 0) {
        net_boxes.push_back(toBox(shape.rect, layer));
      }
    };
    for (const fsv::BlockShape& shape : shapes) {
      const int layer = layerOf(shape.layer);
      if (layer < -1) {
        result.skipped++;
        continue;
      }
      if (shape.rect.area() == 0) {
        continue;
      }
      if (shape.source == fsv::BlockShape::Source::kITermPin) {
        pins.push_back(&shape);
        continue;
      }
      add(shape, layer);
    }
    mergeNetPads(result, result.net_first.back());
    for (const fsv::BlockShape* pin : pins) {
      add(*pin, layerOf(pin->layer));
    }
  }
  result.net_first.push_back(static_cast<int>(result.boxes.size()));
  result.obstructions = static_cast<NetIndex>(result.nets.size());
  std::vector<fsv::Obstruction> obstructions;
  for (const fsv::BlockShape& shape : fsv::unconnectedShapes(block)) {
    const int layer = layerOf(shape.layer);
    if (layer >= 0 && shape.rect.area() > 0) {
      obstructions.push_back(
          fsv::obstruction(shape, toBox(shape.rect, layer), dbu));
    }
  }
  for (const fsv::Box& piece :
       fsv::trimObstructions(net_boxes, obstructions, result.trimmed)) {
    const odb::Rect rect(static_cast<int>(std::lround(piece.lo[0] * dbu)),
                         static_cast<int>(std::lround(piece.lo[1] * dbu)),
                         static_cast<int>(std::lround(piece.hi[0] * dbu)),
                         static_cast<int>(std::lround(piece.hi[1] * dbu)));
    if (rect.area() == 0) {
      continue;
    }
    result.boxes.push_back({
        .net = result.obstructions,
        .layer = evaluator.layerOf(piece),
        .rect = rect,
    });
    result.origins.push_back({.source = fsv::BlockShape::Source::kObstruction});
  }
  result.unknown_layers.assign(unknown.begin(), unknown.end());
  return result;
}

namespace {

std::vector<IndexBox> conductorBoxes(const BlockBoxes& boxes,
                                     std::vector<int>& indexed)
{
  std::vector<IndexBox> result;
  for (int i = 0; std::cmp_less(i, boxes.boxes.size()); i++) {
    const EvalBox& box = boxes.boxes[i];
    if (box.layer >= 0) {
      result.push_back({.layer = box.layer, .rect = box.rect});
      indexed.push_back(i);
    }
  }
  return result;
}

}  // namespace

// Vias add nothing to other nets and stay out of the index.
BlockIndex::BlockIndex(const BlockBoxes& boxes,
                       const Evaluator& evaluator,
                       const int threads,
                       const Index::Layout layout)
    : boxes_(boxes),
      evaluator_(evaluator),
      index_(conductorBoxes(boxes, indexed_),
             evaluator.layerCount(),
             threads,
             layout)
{
}

void BlockIndex::candidates(const int box,
                            Reader& reader,
                            std::vector<int>& out) const
{
  evaluator_.gather(boxes_.boxes, box, reader, out);
}

void BlockIndex::Reader::overlapping(const int layer,
                                     const odb::Rect& rect,
                                     std::vector<int>& out)
{
  ids_.clear();
  index_.index_.query(layer, rect, ids_);
  give(out);
}

void BlockIndex::Reader::beside(const int layer,
                                const BesideQuery& query,
                                std::vector<int>& out)
{
  ids_.clear();
  index_.index_.beside(layer, query, scratch_, ids_);
  give(out);
}

void BlockIndex::Reader::past(const int layer,
                              const PastQuery& query,
                              std::vector<int>& out)
{
  ids_.clear();
  index_.index_.past(layer, query, scratch_, ids_);
  give(out);
}

void BlockIndex::Reader::give(std::vector<int>& out) const
{
  for (const int id : ids_) {
    out.push_back(index_.indexed_[id]);
  }
}

Extractor::Extractor(odb::dbBlock* block,
                     const fsv::Stack& stack,
                     const Model& model,
                     utl::Logger* logger,
                     const ExtractOptions& options)
    : block_(block),
      stack_(stack),
      model_(model),
      logger_(logger),
      options_(options),
      evaluator_(stack, model, block->getDbUnitsPerMicron(), options.evaluator)
{
}

ExtractStats Extractor::extract()
{
  ExtractStats stats;
  const Resistance resistance(stack_, block_->getTech());
  // Terminals on the wire paths; this renumbers the wires' shapes, so it
  // comes before they are read.
  odb::normalizeWireConnectivity(logger_, block_);
  boxes_ = readBlockBoxes(block_, stack_, evaluator_);
  stats.boxes = static_cast<int>(boxes_.boxes.size());
  stats.trimmed = boxes_.trimmed;
  stats.skipped = boxes_.skipped;
  stats.unknown_layers = boxes_.unknown_layers;

  const BlockIndex index(boxes_, evaluator_, options_.threads);

  const size_t net_count = boxes_.nets.size();
  extracted_.assign(net_count + 1, false);
  std::vector<NetIndex> work;
  for (size_t net_index = 0; net_index < net_count; net_index++) {
    odb::dbNet* net = boxes_.nets[net_index];
    if (!net->getSigType().isSupply() && net->getWire() != nullptr) {
      extracted_[net_index] = true;
      work.push_back(static_cast<NetIndex>(net_index));
    }
  }
  stats.nets = static_cast<int>(work.size());
  checkModel(work);

  utl::ThreadPool pool(options_.threads);
  std::vector<Network> networks(net_count);
  pool.parallelFor(work, [&](const NetIndex net_index) {
    networks[net_index]
        = buildNetwork(boxes_.nets[net_index], resistance, options_.max_res);
  });
  // A wire with no path makes no network; the net is a neighbor only.
  std::erase_if(work, [&](const NetIndex net_index) {
    if (networks[net_index].nodes.empty()) {
      extracted_[net_index] = false;
      return true;
    }
    return false;
  });
  stats.nets = static_cast<int>(work.size());
  for (const NetIndex net_index : work) {
    stats.unreached
        += unreachedPins(boxes_.nets[net_index], networks[net_index]);
  }
  parasitics_.assign(net_count, {});
  std::vector<int> unplaced(net_count, 0);
  pool.parallelFor(work, [&](const NetIndex net_index) {
    parasitics_[net_index]
        = evaluateNet(net_index, networks, index, unplaced[net_index]);
  });
  for (const NetIndex net_index : work) {
    stats.loops += networks[net_index].loops;
    stats.unplaced += unplaced[net_index];
    parasitics_[net_index].network = std::move(networks[net_index]);
  }

  const Pairs pairs = combine(stats);
  commit(pairs);
  return stats;
}

void Extractor::checkModel(const std::vector<NetIndex>& work) const
{
  std::set<int> used;
  for (const NetIndex net_index : work) {
    for (int box = boxes_.net_first[net_index];
         box < boxes_.net_first[net_index + 1];
         box++) {
      if (!boxes_.pin(box)) {
        used.insert(boxes_.boxes[box].layer);
      }
    }
  }
  std::string missing;
  for (const int layer : used) {
    if (layer >= 0
        && model_.lateral(LateralKey{
               .layer = evaluator_.layerName(layer),
               .below = "",
               .above = "",
           }) == nullptr) {
      missing += (missing.empty() ? "" : ", ") + evaluator_.layerName(layer);
    }
  }
  if (!missing.empty()) {
    throw std::invalid_argument("the model has no tables for " + missing
                                + ", which signal nets are routed on");
  }
}

int Extractor::unreachedPins(odb::dbNet* net, const Network& network)
{
  int count = 0;
  for (odb::dbITerm* iterm : net->getITerms()) {
    if (!network.iterms.contains(static_cast<int>(iterm->getId()))) {
      count++;
    }
  }
  for (odb::dbBTerm* bterm : net->getBTerms()) {
    if (!network.bterms.contains(static_cast<int>(bterm->getId()))) {
      count++;
    }
  }
  return count;
}

namespace {

// The entries of `items` with equal keys summed into one, in ascending key
// order; each sum adds its entries in their order in `items`, from 0, as a
// map accumulating them would.
template <class T, class Key>
std::vector<T> sumByKey(std::vector<T> items, Key key)
{
  std::ranges::stable_sort(
      items, [&](const T& a, const T& b) { return key(a) < key(b); });
  std::vector<T> out;
  for (const T& item : items) {
    if (out.empty() || key(out.back()) != key(item)) {
      out.push_back(item);
      out.back().value = 0;
    }
    out.back().value += item.value;
  }
  return out;
}

}  // namespace

NetParasitics Extractor::evaluateNet(const NetIndex net,
                                     const std::vector<Network>& networks,
                                     const BlockIndex& index,
                                     int& unplaced) const
{
  const Network& network = networks[net];
  NetParasitics result;
  result.ground.assign(network.nodes.size(), 0);
  if (network.nodes.empty()) {
    return result;
  }
  // Where a point of a box lies in its net's network: on its wire shape's
  // resistor, or on its terminal's node; else on the first node.
  auto placeOf = [&](const int box,
                     const odb::Point point,
                     const Network& on,
                     int* missed) {
    const BoxOrigin& origin = boxes_.origins[box];
    switch (origin.source) {
      case fsv::BlockShape::Source::kWire:
        if (on.shapes.contains(origin.id)) {
          return on.place(origin.id, point);
        }
        break;
      case fsv::BlockShape::Source::kITermPin:
      case fsv::BlockShape::Source::kBTermPin: {
        const auto& terms = origin.source == fsv::BlockShape::Source::kITermPin
                                ? on.iterms
                                : on.bterms;
        const auto it = terms.find(origin.id);
        if (it != terms.end()) {
          return NetPlace{.resistor = -1, .node = it->second, .fraction = 0};
        }
        break;
      }
      default:
        break;
    }
    if (missed != nullptr) {
      (*missed)++;
    }
    return NetPlace{.resistor = -1, .node = 0, .fraction = 0};
  };

  std::vector<Contribution> parts;
  BlockIndex::Reader reader(index);
  evaluator_.evaluate(
      boxes_.boxes,
      boxes_.netBoxes(net),
      [&](const int box, std::vector<int>& out) {
        index.candidates(box, reader, out);
      },
      parts);

  // Pins and special wires are placed once per box, not per part.
  std::map<int, bool> missed_boxes;
  for (const Contribution& part : parts) {
    const odb::Point point = pointAt(boxes_.boxes[part.box], part.at);
    int missed = 0;
    const NetPlace own = placeOf(part.box, point, network, &missed);
    if (missed > 0) {
      missed_boxes[part.box] = true;
    }
    const NetIndex other
        = part.other < 0 ? kNullNetIndex : boxes_.boxes[part.other].net;
    if (other == kNullNetIndex || !extracted_[other]
        || boxes_.pin(part.other)) {
      addGround(own, part.value, network, result.ground);
      continue;
    }
    const Network& theirs = networks[other];
    const NetPlace far
        = placeOf(part.other,
                  boxes_.boxes[part.other].rect.closestPtInside(point),
                  theirs,
                  nullptr);
    result.couplings.push_back({
        .node = nearer(own, network),
        .other = other,
        .other_node = nearer(far, theirs),
        .value = part.value,
    });
  }
  unplaced = static_cast<int>(missed_boxes.size());
  result.couplings
      = sumByKey(std::move(result.couplings), [](const auto& coupling) {
          return std::tuple{coupling.node, coupling.other, coupling.other_node};
        });
  return result;
}

std::vector<Extractor::Pairs> Extractor::couplingsFromHigher() const
{
  std::vector<Pairs> from_high(parasitics_.size());
  for (size_t net_index = 0; net_index < parasitics_.size(); net_index++) {
    const NetIndex own = static_cast<NetIndex>(net_index);
    for (const NetCoupling& coupling : parasitics_[net_index].couplings) {
      if (coupling.other < own) {
        from_high[coupling.other].push_back({
            .low = coupling.other,
            .high = own,
            .low_node = coupling.other_node,
            .high_node = coupling.node,
            .value = coupling.value / 2,
        });
      }
    }
  }
  return from_high;
}

template <class F>
void Extractor::forPairs(const NetIndex own,
                         Pairs& high,
                         Pairs& from_low,
                         F&& f) const
{
  // Each node pair has at most one coupling from each net. Its sum takes
  // the lower net's first, as each net's are taken in ascending order.
  auto key = [](const PairCoupling& coupling) {
    return std::tuple{coupling.high, coupling.low_node, coupling.high_node};
  };
  auto byKey = [&](const PairCoupling& a, const PairCoupling& b) {
    return key(a) < key(b);
  };
  from_low.clear();
  for (const NetCoupling& coupling : parasitics_[own].couplings) {
    if (own < coupling.other) {
      from_low.push_back({
          .low = own,
          .high = coupling.other,
          .low_node = coupling.node,
          .high_node = coupling.other_node,
          .value = coupling.value / 2,
      });
    }
  }
  std::ranges::sort(from_low, byKey);
  std::ranges::sort(high, byKey);
  size_t next_low = 0;
  size_t next_high = 0;
  while (next_low < from_low.size() || next_high < high.size()) {
    const bool take_low = next_high == high.size()
                          || (next_low < from_low.size()
                              && !byKey(high[next_high], from_low[next_low]));
    PairCoupling combined = take_low ? from_low[next_low] : high[next_high];
    combined.value = 0;
    if (take_low) {
      combined.value += from_low[next_low++].value;
    }
    if (next_high < high.size()
        && (!take_low || key(high[next_high]) == key(combined))) {
      combined.value += high[next_high++].value;
    }
    f(combined);
  }
}

void Extractor::keepOrGround(Pairs& group,
                             const std::vector<double>& totals,
                             Pairs& kept,
                             ExtractStats& stats)
{
  if (group.empty()) {
    return;
  }
  const NetIndex low = group.front().low;
  const NetIndex high = group.front().high;
  double sum = 0;
  for (const PairCoupling& coupling : group) {
    sum += coupling.value;
  }
  if (!options_.coupling_to_ground
      && (sum >= options_.coupling_threshold
          || sum >= options_.coupling_ratio * totals[low]
          || sum >= options_.coupling_ratio * totals[high])) {
    stats.coupled_pairs++;
    kept.insert(kept.end(), group.begin(), group.end());
  } else {
    stats.grounded_pairs++;
    for (const PairCoupling& coupling : group) {
      parasitics_[low].ground[coupling.low_node] += coupling.value;
      parasitics_[high].ground[coupling.high_node] += coupling.value;
    }
  }
  group.clear();
}

Extractor::Pairs Extractor::combine(ExtractStats& stats)
{
  const size_t net_count = parasitics_.size();
  std::vector<Pairs> from_high = couplingsFromHigher();
  Pairs from_low;
  std::vector<double> totals(net_count, 0);
  for (size_t net_index = 0; net_index < net_count; net_index++) {
    for (const double node_ground : parasitics_[net_index].ground) {
      totals[net_index] += node_ground;
    }
  }
  for (size_t net_index = 0; net_index < net_count; net_index++) {
    forPairs(static_cast<NetIndex>(net_index),
             from_high[net_index],
             from_low,
             [&](const PairCoupling& coupling) {
               totals[coupling.low] += coupling.value;
               totals[coupling.high] += coupling.value;
             });
  }
  // Each net pair's node pairs are kept, or grounded.
  Pairs kept;
  Pairs group;
  for (size_t net_index = 0; net_index < net_count; net_index++) {
    forPairs(static_cast<NetIndex>(net_index),
             from_high[net_index],
             from_low,
             [&](const PairCoupling& coupling) {
               if (!group.empty() && group.back().high != coupling.high) {
                 keepOrGround(group, totals, kept, stats);
               }
               group.push_back(coupling);
             });
    keepOrGround(group, totals, kept, stats);
    Pairs().swap(from_high[net_index]);
  }
  return kept;
}

void Extractor::commit(const Pairs& pairs) const
{
  // Clears every parasitic of the block, but not the nets' flags.
  block_->setCornerCount(1);
  // The ground capacitance is on the cap nodes ("foreign"), not on the
  // resistors, which ODB's net totals must know.
  odb::dbExtControl* control = block_->getExtControl();
  control->_foreign = true;
  control->_extracted = true;
  for (odb::dbNet* net : boxes_.nets) {
    net->setRCgraph(false);
  }
  std::vector<std::vector<odb::dbCapNode*>> caps(parasitics_.size());
  for (size_t net_index = 0; net_index < parasitics_.size(); net_index++) {
    if (!extracted_[net_index]) {
      continue;
    }
    odb::dbNet* net = boxes_.nets[net_index];
    const NetParasitics& net_parasitics = parasitics_[net_index];
    for (size_t i = 0; i < net_parasitics.network.nodes.size(); i++) {
      const NetNode& node = net_parasitics.network.nodes[i];
      odb::dbCapNode* cap = odb::dbCapNode::create(net, 0, /*foreign=*/true);
      switch (node.kind) {
        case NetNode::Kind::kJunction:
          cap->setInternalFlag();
          break;
        case NetNode::Kind::kITerm:
          cap->setITermFlag();
          break;
        case NetNode::Kind::kBTerm:
          cap->setBTermFlag();
          break;
      }
      cap->setNode(node.id);
      cap->setCapacitance(net_parasitics.ground[i]);
      caps[net_index].push_back(cap);
    }
    // dbRSeg::create puts each segment at the head of the net's list, and
    // iteration skips the head: the segments go in reverse path order and a
    // placeholder last, so they iterate from the path's start.
    const std::vector<NetResistor>& resistors
        = net_parasitics.network.resistors;
    for (const NetResistor& resistor : std::views::reverse(resistors)) {
      const odb::Point at = net_parasitics.network.nodes[resistor.target].point;
      odb::dbRSeg* seg
          = odb::dbRSeg::create(net, at.x(), at.y(), 0, /*allocate_cap=*/false);
      seg->setSourceNode(caps[net_index][resistor.source]->getId());
      seg->setTargetNode(caps[net_index][resistor.target]->getId());
      seg->setResistance(resistor.resistance);
    }
    if (!caps[net_index].empty()) {
      const int first = resistors.empty() ? 0 : resistors.front().source;
      const odb::Point at = net_parasitics.network.nodes[first].point;
      odb::dbRSeg* head
          = odb::dbRSeg::create(net, at.x(), at.y(), 0, /*allocate_cap=*/false);
      head->setTargetNode(caps[net_index][first]->getId());
    }
    net->setRCgraph(true);
  }
  for (const PairCoupling& coupling : pairs) {
    odb::dbCCSeg* coupling_seg
        = odb::dbCCSeg::create(caps[coupling.low][coupling.low_node],
                               caps[coupling.high][coupling.high_node],
                               /*mergeParallel=*/false);
    coupling_seg->setCapacitance(coupling.value);
  }
}

}  // namespace pex

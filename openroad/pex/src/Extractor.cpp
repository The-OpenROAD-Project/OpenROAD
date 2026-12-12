// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "Extractor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "Evaluator.h"
#include "Index.h"
#include "Model.h"
#include "Network.h"
#include "Patterns.h"
#include "Resistance.h"
#include "fsv/BlockShapes.h"
#include "fsv/Geometry.h"
#include "fsv/Stack.h"
#include "odb/db.h"
#include "odb/dbExtControl.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/normalizeWireConnectivity.h"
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
  const NetResistor& r = network.resistors[place.resistor];
  return place.t < 0.5 ? r.source : r.target;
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
  const NetResistor& r = network.resistors[place.resistor];
  ground[r.source] += (1 - place.t) * value;
  ground[r.target] += place.t * value;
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
  for (const int i : from) {
    origins.push_back(result.origins[i]);
  }
  result.origins.resize(first);
  result.origins.insert(result.origins.end(), origins.begin(), origins.end());
}

}  // namespace

std::vector<int> BlockBoxes::netBoxes(const NetIndex net) const
{
  std::vector<int> ids;
  for (int b = net_first[net]; b < net_first[net + 1]; b++) {
    if (!pin(b)) {
      ids.push_back(b);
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
  std::vector<fsv::Stack::ZExtent> z;
  for (int l = 0; l < evaluator.layerCount(); l++) {
    layers[evaluator.layerName(l)] = l;
    z.push_back(stack.zExtent(stack.layer(evaluator.layerName(l))));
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
  auto toBox = [&](const odb::Rect& r, const int layer) {
    return fsv::Box{
        .lo = {r.xMin() / dbu, r.yMin() / dbu, z[layer].bottom},
        .hi = {r.xMax() / dbu, r.yMax() / dbu, z[layer].top},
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
    const EvalBox& b = boxes.boxes[i];
    if (b.layer >= 0) {
      result.push_back({.layer = b.layer, .rect = b.rect});
      indexed.push_back(i);
    }
  }
  return result;
}

// Sorts `ids`, each in [0, limit), ascending by radix, with `buffer` of
// the same size as working space. Returns whether the result is in
// `buffer` rather than in `ids`.
bool sortIds(std::span<int> ids, std::span<int> buffer, const size_t limit)
{
  // Below this a comparison sort is as fast.
  constexpr size_t kSmall = 256;
  constexpr unsigned kBits = 11;
  constexpr uint32_t kDigits = 1U << kBits;
  if (ids.size() < kSmall) {
    std::ranges::sort(ids);
    return false;
  }
  std::array<uint32_t, kDigits> starts;
  bool in_buffer = false;
  for (unsigned shift = 0; shift < 32 && ((limit - 1) >> shift) != 0;
       shift += kBits) {
    const std::span<int> from = in_buffer ? buffer : ids;
    const std::span<int> to = in_buffer ? ids : buffer;
    auto digit = [&](const int id) {
      return (static_cast<uint32_t>(id) >> shift) & (kDigits - 1);
    };
    starts.fill(0);
    for (const int id : from) {
      starts[digit(id)]++;
    }
    uint32_t sum = 0;
    for (uint32_t& start : starts) {
      sum += std::exchange(start, sum);
    }
    for (const int id : from) {
      to[starts[digit(id)]++] = id;
    }
    in_buffer = !in_buffer;
  }
  return in_buffer;
}

}  // namespace

// Vias add nothing to other nets and stay out of the index.
BlockIndex::BlockIndex(const BlockBoxes& boxes,
                       const Evaluator& evaluator,
                       const int threads)
    : boxes_(boxes),
      evaluator_(evaluator),
      index_(conductorBoxes(boxes, indexed_), evaluator.layerCount(), threads)
{
}

void BlockIndex::candidates(const int box,
                            std::vector<ReachRect>& rects,
                            std::vector<int>& ids,
                            std::vector<int>& out) const
{
  evaluator_.reach(boxes_.boxes[box], rects);
  ids.clear();
  for (const ReachRect& r : rects) {
    index_.query(r.layer, r.rect, ids);
  }
  // The tail of `out` is the sort's working space, then the result. A box
  // in two of a layer's rectangles is given once.
  const size_t base = out.size();
  out.resize(base + ids.size());
  const std::span<int> tail = std::span(out).subspan(base);
  const bool in_tail = sortIds(ids, tail, indexed_.size());
  size_t count = 0;
  int last = -1;
  for (size_t k = 0; k < ids.size(); k++) {
    const int id = in_tail ? tail[k] : ids[k];
    if (id != last) {
      tail[count++] = indexed_[id];
      last = id;
    }
  }
  out.resize(base + count);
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
  for (size_t n = 0; n < net_count; n++) {
    odb::dbNet* net = boxes_.nets[n];
    if (!net->getSigType().isSupply() && net->getWire() != nullptr) {
      extracted_[n] = true;
      work.push_back(static_cast<NetIndex>(n));
    }
  }
  stats.nets = static_cast<int>(work.size());
  checkModel(work);

  utl::ThreadPool pool(options_.threads);
  std::vector<Network> networks(net_count);
  pool.parallelFor(work, [&](const NetIndex n) {
    networks[n] = buildNetwork(boxes_.nets[n], resistance, options_.max_res);
  });
  // A wire with no path makes no network; the net is a neighbor only.
  std::erase_if(work, [&](const NetIndex n) {
    if (networks[n].nodes.empty()) {
      extracted_[n] = false;
      return true;
    }
    return false;
  });
  stats.nets = static_cast<int>(work.size());
  for (const NetIndex n : work) {
    stats.unreached += unreachedPins(boxes_.nets[n], networks[n]);
  }
  parasitics_.assign(net_count, {});
  std::vector<int> unplaced(net_count, 0);
  pool.parallelFor(work, [&](const NetIndex n) {
    parasitics_[n] = evaluateNet(n, networks, index, unplaced[n]);
  });
  for (const NetIndex n : work) {
    stats.loops += networks[n].loops;
    stats.unplaced += unplaced[n];
    parasitics_[n].network = std::move(networks[n]);
  }

  const Pairs pairs = combine(stats);
  commit(pairs);
  return stats;
}

void Extractor::checkModel(const std::vector<NetIndex>& work) const
{
  std::set<int> used;
  for (const NetIndex n : work) {
    for (int b = boxes_.net_first[n]; b < boxes_.net_first[n + 1]; b++) {
      if (!boxes_.pin(b)) {
        used.insert(boxes_.boxes[b].layer);
      }
    }
  }
  std::string missing;
  for (const int l : used) {
    if (l >= 0
        && model_.lateral(LateralKey{
               .layer = evaluator_.layerName(l),
               .below = "",
               .above = "",
           }) == nullptr) {
      missing += (missing.empty() ? "" : ", ") + evaluator_.layerName(l);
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

// The entries of `v` with equal keys summed into one, in ascending key
// order; each sum adds its entries in their order in `v`, from 0, as a
// map accumulating them would.
template <class T, class Key>
std::vector<T> sumByKey(std::vector<T> v, Key key)
{
  std::ranges::stable_sort(
      v, [&](const T& a, const T& b) { return key(a) < key(b); });
  std::vector<T> out;
  for (const T& e : v) {
    if (out.empty() || key(out.back()) != key(e)) {
      out.push_back(e);
      out.back().value = 0;
    }
    out.back().value += e.value;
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
    const BoxOrigin& o = boxes_.origins[box];
    switch (o.source) {
      case fsv::BlockShape::Source::kWire:
        if (on.shapes.contains(o.id)) {
          return on.place(o.id, point);
        }
        break;
      case fsv::BlockShape::Source::kITermPin:
      case fsv::BlockShape::Source::kBTermPin: {
        const auto& terms = o.source == fsv::BlockShape::Source::kITermPin
                                ? on.iterms
                                : on.bterms;
        const auto it = terms.find(o.id);
        if (it != terms.end()) {
          return NetPlace{.resistor = -1, .node = it->second, .t = 0};
        }
        break;
      }
      default:
        break;
    }
    if (missed != nullptr) {
      (*missed)++;
    }
    return NetPlace{.resistor = -1, .node = 0, .t = 0};
  };

  std::vector<Contribution> parts;
  std::vector<ReachRect> rects;
  std::vector<int> ids;
  evaluator_.evaluate(
      boxes_.boxes,
      boxes_.netBoxes(net),
      [&](const int box, std::vector<int>& out) {
        index.candidates(box, rects, ids, out);
      },
      parts);

  // Pins and special wires are placed once per box, not per part.
  std::map<int, bool> missed_boxes;
  for (const Contribution& c : parts) {
    const odb::Point point = pointAt(boxes_.boxes[c.box], c.at);
    int missed = 0;
    const NetPlace own = placeOf(c.box, point, network, &missed);
    if (missed > 0) {
      missed_boxes[c.box] = true;
    }
    const NetIndex other
        = c.other < 0 ? kNullNetIndex : boxes_.boxes[c.other].net;
    if (other == kNullNetIndex || !extracted_[other] || boxes_.pin(c.other)) {
      addGround(own, c.value, network, result.ground);
      continue;
    }
    const Network& theirs = networks[other];
    const NetPlace far
        = placeOf(c.other,
                  boxes_.boxes[c.other].rect.closestPtInside(point),
                  theirs,
                  nullptr);
    result.couplings.push_back({
        .node = nearer(own, network),
        .other = other,
        .other_node = nearer(far, theirs),
        .value = c.value,
    });
  }
  unplaced = static_cast<int>(missed_boxes.size());
  result.couplings = sumByKey(std::move(result.couplings), [](const auto& c) {
    return std::tuple{c.node, c.other, c.other_node};
  });
  return result;
}

std::vector<Extractor::Pairs> Extractor::couplingsFromHigher() const
{
  std::vector<Pairs> from_high(parasitics_.size());
  for (size_t n = 0; n < parasitics_.size(); n++) {
    const NetIndex own = static_cast<NetIndex>(n);
    for (const NetCoupling& c : parasitics_[n].couplings) {
      if (c.other < own) {
        from_high[c.other].push_back({
            .low = c.other,
            .high = own,
            .low_node = c.other_node,
            .high_node = c.node,
            .value = c.value / 2,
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
  auto key = [](const PairCoupling& c) {
    return std::tuple{c.high, c.low_node, c.high_node};
  };
  auto byKey = [&](const PairCoupling& a, const PairCoupling& b) {
    return key(a) < key(b);
  };
  from_low.clear();
  for (const NetCoupling& c : parasitics_[own].couplings) {
    if (own < c.other) {
      from_low.push_back({
          .low = own,
          .high = c.other,
          .low_node = c.node,
          .high_node = c.other_node,
          .value = c.value / 2,
      });
    }
  }
  std::ranges::sort(from_low, byKey);
  std::ranges::sort(high, byKey);
  size_t i = 0;
  size_t j = 0;
  while (i < from_low.size() || j < high.size()) {
    const bool take_low
        = j == high.size()
          || (i < from_low.size() && !byKey(high[j], from_low[i]));
    PairCoupling c = take_low ? from_low[i] : high[j];
    c.value = 0;
    if (take_low) {
      c.value += from_low[i++].value;
    }
    if (j < high.size() && (!take_low || key(high[j]) == key(c))) {
      c.value += high[j++].value;
    }
    f(c);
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
  for (const PairCoupling& c : group) {
    sum += c.value;
  }
  if (!options_.coupling_to_ground
      && (sum >= options_.coupling_threshold
          || sum >= options_.coupling_ratio * totals[low]
          || sum >= options_.coupling_ratio * totals[high])) {
    stats.coupled_pairs++;
    kept.insert(kept.end(), group.begin(), group.end());
  } else {
    stats.grounded_pairs++;
    for (const PairCoupling& c : group) {
      parasitics_[low].ground[c.low_node] += c.value;
      parasitics_[high].ground[c.high_node] += c.value;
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
  for (size_t n = 0; n < net_count; n++) {
    for (const double g : parasitics_[n].ground) {
      totals[n] += g;
    }
  }
  for (size_t n = 0; n < net_count; n++) {
    forPairs(static_cast<NetIndex>(n),
             from_high[n],
             from_low,
             [&](const PairCoupling& c) {
               totals[c.low] += c.value;
               totals[c.high] += c.value;
             });
  }
  // Each net pair's node pairs are kept, or grounded.
  Pairs kept;
  Pairs group;
  for (size_t n = 0; n < net_count; n++) {
    forPairs(static_cast<NetIndex>(n),
             from_high[n],
             from_low,
             [&](const PairCoupling& c) {
               if (!group.empty() && group.back().high != c.high) {
                 keepOrGround(group, totals, kept, stats);
               }
               group.push_back(c);
             });
    keepOrGround(group, totals, kept, stats);
    Pairs().swap(from_high[n]);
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
  for (size_t n = 0; n < parasitics_.size(); n++) {
    if (!extracted_[n]) {
      continue;
    }
    odb::dbNet* net = boxes_.nets[n];
    const NetParasitics& p = parasitics_[n];
    for (size_t i = 0; i < p.network.nodes.size(); i++) {
      const NetNode& node = p.network.nodes[i];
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
      cap->setCapacitance(p.ground[i]);
      caps[n].push_back(cap);
    }
    // dbRSeg::create puts each segment at the head of the net's list, and
    // iteration skips the head: the segments go in reverse path order and a
    // placeholder last, so they iterate from the path's start.
    const std::vector<NetResistor>& resistors = p.network.resistors;
    for (const NetResistor& r : std::views::reverse(resistors)) {
      const odb::Point at = p.network.nodes[r.target].point;
      odb::dbRSeg* seg
          = odb::dbRSeg::create(net, at.x(), at.y(), 0, /*allocate_cap=*/false);
      seg->setSourceNode(caps[n][r.source]->getId());
      seg->setTargetNode(caps[n][r.target]->getId());
      seg->setResistance(r.resistance);
    }
    if (!caps[n].empty()) {
      const int first = resistors.empty() ? 0 : resistors.front().source;
      const odb::Point at = p.network.nodes[first].point;
      odb::dbRSeg* head
          = odb::dbRSeg::create(net, at.x(), at.y(), 0, /*allocate_cap=*/false);
      head->setTargetNode(caps[n][first]->getId());
    }
    net->setRCgraph(true);
  }
  for (const PairCoupling& c : pairs) {
    odb::dbCCSeg* cc = odb::dbCCSeg::create(caps[c.low][c.low_node],
                                            caps[c.high][c.high_node],
                                            /*mergeParallel=*/false);
    cc->setCapacitance(c.value);
  }
}

}  // namespace pex

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fsv/Itf.h"
#include "fsv/Stack.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "openroad/pex/Evaluator.h"
#include "openroad/pex/ExtractOptions.h"
#include "openroad/pex/Extractor.h"
#include "openroad/pex/Index.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/Network.h"
#include "openroad/pex/Surroundings.h"
#include "tst/db_fixture.h"

namespace pex {
namespace {

constexpr std::array<std::string_view, 6> kLayers
    = {"li1", "met1", "met2", "met3", "met4", "met5"};

// Tables for every context of the routing layers, with values that differ
// by layer and cover so that each lookup is distinguishable; extraction is
// checked against itself and the brute force here, not against a solver.
Model everyContext()
{
  Model model;
  const int layer_count = static_cast<int>(kLayers.size());
  auto addLateral = [&](const int layer, const int below, const int above) {
    const LateralKey key{
        .layer = std::string(kLayers[layer]),
        .below = below < 0 ? "" : std::string(kLayers[below]),
        .above = above < 0 ? "" : std::string(kLayers[above]),
    };
    const double base
        = 0.01 * (layer + 1) + 0.001 * (below + 2) + 0.0001 * (above + 2);
    LateralTable& lateral_table
        = model.addLateral(key, LateralTable({0.14, 1.6}, {0.14, 1.6}));
    for (int width_index = 0; width_index < 2; width_index++) {
      for (int left_index = 0; left_index < 3; left_index++) {
        for (int right_index = 0; right_index < 3; right_index++) {
          lateral_table.set(
              width_index,
              left_index,
              right_index,
              {
                  .ground = base * (width_index + 1),
                  .left = left_index == 2 ? 0.0 : 0.02 / (left_index + 1),
                  .right = right_index == 2 ? 0.0 : 0.02 / (right_index + 1),
                  .below = below < 0 ? 0.0 : 0.005,
                  .above = above < 0 ? 0.0 : 0.004,
              });
        }
      }
    }
    EndTable& end_table
        = model.addEnd(key, EndTable({0.14, 1.6}, {0.3}, {0.3}));
    for (int width_index = 0; width_index < 2; width_index++) {
      for (int spacing_index = 0; spacing_index < 2; spacing_index++) {
        for (int gap_index = 0; gap_index < 2; gap_index++) {
          const double lateral = spacing_index == 0 ? 0.002 : 0.0;
          const double facing = gap_index == 0 ? 0.003 : 0.0;
          end_table.set(width_index,
                        spacing_index,
                        gap_index,
                        {
                            .total = base + lateral + facing,
                            .below = below < 0 ? 0.0 : base / 50,
                            .above = above < 0 ? 0.0 : base / 40,
                            .lateral = lateral,
                            .facing = facing,
                        });
        }
      }
    }
  };
  for (int layer = 0; layer < layer_count; layer++) {
    for (int below = -1; below < layer; below++) {
      for (int above = layer + 1; above <= layer_count; above++) {
        addLateral(layer, below, above == layer_count ? -1 : above);
      }
    }
    for (int other = 0; other < layer_count; other++) {
      if (other == layer) {
        continue;
      }
      // With no plane on the other side, and with each layer there.
      std::vector<std::string> opposite{""};
      for (int opposite_layer = 0; opposite_layer < layer_count;
           opposite_layer++) {
        if ((other < layer && opposite_layer > layer)
            || (other > layer && opposite_layer < layer)) {
          opposite.emplace_back(kLayers[opposite_layer]);
        }
      }
      for (const std::string& opposite_name : opposite) {
        model.addCrossing(
            {
                .layer = std::string(kLayers[layer]),
                .cover = std::string(kLayers[other]),
                .opposite = opposite_name,
            },
            CrossingTable({0.5, 4},
                          {
                              {.total = 0.7, .cross = 0.6},
                              {.total = 0.3, .cross = 0.2},
                          }));
      }
      if (std::abs(other - layer) <= 2) {
        DiagonalTable& diagonal_table = model.addDiagonal(
            {
                .layer = std::string(kLayers[layer]),
                .other = std::string(kLayers[other]),
                .opposite = "",
            },
            DiagonalTable({0.14, 1.6}, {0, 1}, {0.14, 1.6}, {0.14, 1.6}));
        for (int width_index = 0; width_index < 2; width_index++) {
          for (int gap_index = 0; gap_index < 2; gap_index++) {
            for (int spacing_index = 0; spacing_index < 3; spacing_index++) {
              for (int far_index = 0; far_index < 3; far_index++) {
                diagonal_table.set(width_index,
                                   gap_index,
                                   spacing_index,
                                   far_index,
                                   {
                                       .coupling = 0.003 / (gap_index + 1),
                                       .total_delta = 0.004 / (gap_index + 1),
                                       .lateral_delta = -0.001,
                                   });
              }
            }
          }
        }
      }
    }
  }
  return model;
}

class ExtractorTest : public tst::DbFixture
{
 protected:
  void SetUp() override
  {
    odb::dbTech* tech = loadTechLef(
        "sky130", "_main/openroad/pex/test/sky130hd/sky130hd.tlef");
    loadLibLef(tech,
               "cells",
               "_main/openroad/pex/test/sky130hd/sky130_fd_sc_hd_merged.lef");
    block_ = readDef("_main/openroad/fsv/test/field_solver_gcd.def");
    stack_
        = fsv::readItfFile(getFilePath("_main/openroad/fsv/test/sky130.itf"));
    model_ = everyContext();
  }

  // The block's parasitics as text, objects in creation order.
  std::string dump() const
  {
    std::ostringstream out;
    out.precision(17);
    for (odb::dbNet* net : block_->getNets()) {
      if (!net->isRCgraph()) {
        continue;
      }
      out << net->getName() << '\n';
      for (odb::dbCapNode* node : net->getCapNodes()) {
        out << " n " << node->getId() << ' ' << node->getNode() << ' '
            << node->isITerm() << node->isBTerm() << node->isInternal() << ' '
            << node->getCapacitance(0) << '\n';
        for (odb::dbCCSeg* coupling_seg : node->getCCSegs()) {
          out << "  c " << coupling_seg->getSourceCapNode()->getId() << ' '
              << coupling_seg->getTargetCapNode()->getId() << ' '
              << coupling_seg->getCapacitance(0) << '\n';
        }
      }
      for (odb::dbRSeg* resistor_seg : net->getRSegs()) {
        out << " r " << resistor_seg->getSourceNode() << ' '
            << resistor_seg->getTargetNode() << ' '
            << resistor_seg->getResistance(0) << '\n';
      }
    }
    return out.str();
  }

  odb::dbBlock* block_ = nullptr;
  fsv::Stack stack_;
  Model model_;
};

// The index gives each box every box that can change its lookups, however
// it holds the layers: a net's contributions equal those with every box of
// the block as candidates.
TEST_F(ExtractorTest, IndexEqualsEveryBox)
{
  const Evaluator evaluator(stack_, model_, block_->getDbUnitsPerMicron());
  const BlockBoxes boxes = readBlockBoxes(block_, stack_, evaluator);
  const BlockIndex by_layer(boxes, evaluator, 2);
  const BlockIndex trees(boxes, evaluator, 2, Index::Layout::kTrees);
  const BlockIndex tracks(boxes, evaluator, 2, Index::Layout::kTracks);
  const int count = static_cast<int>(boxes.boxes.size());
  int compared = 0;
  for (size_t net_index = 0; net_index < boxes.nets.size(); net_index++) {
    if (boxes.nets[net_index]->getSigType().isSupply()
        || boxes.net_first[net_index] == boxes.net_first[net_index + 1]) {
      continue;
    }
    std::vector<Contribution> brute;
    evaluator.evaluate(
        boxes.boxes,
        boxes.netBoxes(net_index),
        [&](int, std::vector<int>& out) {
          out.resize(count);
          std::iota(out.begin(), out.end(), 0);
        },
        brute);
    for (const BlockIndex* index : {&by_layer, &trees, &tracks}) {
      BlockIndex::Reader reader(*index);
      std::vector<Contribution> indexed;
      evaluator.evaluate(
          boxes.boxes,
          boxes.netBoxes(net_index),
          [&](const int box, std::vector<int>& out) {
            index->candidates(box, reader, out);
          },
          indexed);
      ASSERT_EQ(indexed.size(), brute.size())
          << boxes.nets[net_index]->getName();
      for (size_t i = 0; i < brute.size(); i++) {
        EXPECT_EQ(indexed[i].box, brute[i].box);
        EXPECT_EQ(indexed[i].other, brute[i].other);
        EXPECT_EQ(indexed[i].value, brute[i].value);
        EXPECT_EQ(indexed[i].at, brute[i].at);
      }
    }
    compared++;
  }
  EXPECT_GT(compared, 100);
}

// The parasitics are the same for any thread count, and a second
// extraction replaces the first. (Some pins of this excerpt of gcd are not
// on their net's wire; their capacitance goes to the net's first node.)
TEST_F(ExtractorTest, Threads)
{
  std::string first;
  int unplaced = -1;
  for (const int threads : {0, 1, 4}) {
    ExtractOptions options;
    options.threads = threads;
    Extractor extractor(block_, stack_, model_, getLogger(), options);
    const ExtractStats stats = extractor.extract();
    EXPECT_GT(stats.nets, 100);
    EXPECT_EQ(stats.loops, 0);
    if (unplaced < 0) {
      unplaced = stats.unplaced;
    }
    EXPECT_EQ(stats.unplaced, unplaced);
    EXPECT_TRUE(stats.unknown_layers.empty());
    const std::string text = dump();
    if (first.empty()) {
      first = text;
    } else {
      EXPECT_EQ(text, first) << threads << " threads";
    }
  }
}

// What the evaluator gives every extracted net is in ODB: ground on the
// nodes, and each coupling once as the average of what its two nets saw.
TEST_F(ExtractorTest, Commit)
{
  // Ground plus both sides of every coupling, as stored (in float).
  auto stored = [&] {
    double total = 0;
    for (odb::dbNet* net : block_->getNets()) {
      for (odb::dbCapNode* node : net->getCapNodes()) {
        total += node->getCapacitance(0);
        for (odb::dbCCSeg* coupling_seg : node->getCCSegs()) {
          total += coupling_seg->getCapacitance(0);
        }
      }
    }
    return total;
  };
  // A net flagged before, as by another extraction, is not flagged after.
  odb::dbNet* power = block_->findNet("VDD");
  ASSERT_NE(power, nullptr);
  power->setRCgraph(true);
  // With no thresholds, no pair is grounded.
  ExtractOptions none;
  none.coupling_threshold = 0;
  none.coupling_ratio = 0;
  Extractor all(block_, stack_, model_, getLogger(), none);
  EXPECT_EQ(all.extract().grounded_pairs, 0);
  EXPECT_FALSE(power->isRCgraph());
  const double total = stored();
  double seen = 0;
  int extracted = 0;
  const std::vector<NetParasitics>& parasitics = all.parasitics();
  for (size_t net_index = 0; net_index < parasitics.size(); net_index++) {
    const NetParasitics& net_parasitics = parasitics[net_index];
    if (net_parasitics.network.nodes.empty()) {
      continue;
    }
    extracted++;
    odb::dbNet* net = all.boxes().nets[net_index];
    EXPECT_TRUE(net->isRCgraph());
    // ODB's own totals read the ground capacitance where it is stored.
    double ground = 0;
    for (odb::dbCapNode* node : net->getCapNodes()) {
      ground += node->getCapacitance(0);
    }
    EXPECT_GT(ground, 0) << net->getName();
    EXPECT_DOUBLE_EQ(net->getTotalCapacitance(0, false), ground);
    // The resistors iterate in path order, the head placeholder skipped.
    size_t resistor_index = 0;
    for (odb::dbRSeg* seg : net->getRSegs()) {
      ASSERT_LT(resistor_index, net_parasitics.network.resistors.size());
      const NetResistor& expected
          = net_parasitics.network.resistors[resistor_index];
      EXPECT_EQ(seg->getSourceCapNode()->getNode(),
                net_parasitics.network.nodes[expected.source].id);
      EXPECT_EQ(seg->getTargetCapNode()->getNode(),
                net_parasitics.network.nodes[expected.target].id);
      EXPECT_NEAR(seg->getResistance(0),
                  expected.resistance,
                  1e-6 * expected.resistance);
      resistor_index++;
    }
    EXPECT_EQ(resistor_index, net_parasitics.network.resistors.size())
        << net->getName();
    for (const double node_ground : net_parasitics.ground) {
      seen += node_ground;
    }
    for (const NetCoupling& coupling : net_parasitics.couplings) {
      seen += coupling.value;
    }
  }
  EXPECT_GT(extracted, 100);
  EXPECT_NEAR(total, seen, 1e-6 * seen);

  // The default thresholds ground some pairs, which keeps every total.
  Extractor some(block_, stack_, model_, getLogger());
  const ExtractStats stats = some.extract();
  EXPECT_GT(stats.grounded_pairs, 0);
  EXPECT_GT(stats.coupled_pairs, 0);
  EXPECT_NEAR(stored(), total, 1e-6 * total);

  // Coupling to ground grounds every pair whatever the thresholds, with
  // the same totals and no coupling capacitors.
  ExtractOptions grounded = none;
  grounded.coupling_to_ground = true;
  Extractor decoupled(block_, stack_, model_, getLogger(), grounded);
  const ExtractStats ground_stats = decoupled.extract();
  EXPECT_EQ(ground_stats.coupled_pairs, 0);
  EXPECT_EQ(ground_stats.grounded_pairs,
            stats.coupled_pairs + stats.grounded_pairs);
  EXPECT_NEAR(stored(), total, 1e-6 * total);
  for (odb::dbNet* net : block_->getNets()) {
    for (odb::dbCapNode* node : net->getCapNodes()) {
      EXPECT_EQ(node->getCCSegs().size(), 0) << net->getName();
    }
  }
}

// A model without tables for a layer that signal nets are routed on is an
// error before the block's parasitics are touched.
TEST_F(ExtractorTest, ModelLacksLayer)
{
  const Model empty;
  Extractor extractor(block_, stack_, empty, getLogger());
  try {
    extractor.extract();
    FAIL() << "no error";
  } catch (const std::invalid_argument& error) {
    EXPECT_NE(std::string(error.what()).find("met1"), std::string::npos)
        << error.what();
  }
}

// The rectangles a box asks about, answered with no boxes.
class Asked : public Surroundings
{
 public:
  void overlapping(const int layer,
                   const odb::Rect& rect,
                   std::vector<int>& /* out */) override
  {
    rects.emplace_back(layer, rect);
  }
  void beside(const int layer,
              const BesideQuery& query,
              std::vector<int>& /* out */) override
  {
    rects.emplace_back(layer, query.within);
  }
  void past(const int layer,
            const PastQuery& query,
            std::vector<int>& /* out */) override
  {
    rects.emplace_back(layer, query.rect);
  }

  std::vector<std::pair<int, odb::Rect>> rects;
};

// A box at the coordinate limits asks up to them, not past them.
TEST_F(ExtractorTest, GatherAtLimits)
{
  const Evaluator evaluator(stack_, model_, 1000);
  constexpr int kMax = std::numeric_limits<int>::max();
  constexpr int kMin = std::numeric_limits<int>::min();
  int met1 = 0;
  while (evaluator.layerName(met1) != "met1") {
    met1++;
  }
  // Every rectangle asked about holds the box and ends at the limits, each
  // layer is asked about, and the box's own layer past the box along it.
  auto check = [&](const odb::Rect& box, const bool at_max) {
    const std::vector<EvalBox> boxes{{.net = 0, .layer = met1, .rect = box}};
    Asked asked;
    std::vector<int> out;
    evaluator.gather(boxes, 0, asked, out);
    EXPECT_TRUE(out.empty());
    std::vector<bool> seen(evaluator.layerCount(), false);
    bool past = false;
    for (const auto& [layer, rect] : asked.rects) {
      seen[layer] = true;
      EXPECT_TRUE(rect.contains(box)) << evaluator.layerName(layer);
      if (at_max) {
        EXPECT_EQ(rect.xMax(), kMax);
        EXPECT_EQ(rect.yMax(), kMax);
        past = past || (layer == met1 && rect.xMin() < box.xMin());
      } else {
        EXPECT_EQ(rect.xMin(), kMin);
        EXPECT_EQ(rect.yMin(), kMin);
        past = past || (layer == met1 && rect.xMax() > box.xMax());
      }
    }
    EXPECT_TRUE(past);
    for (int layer = 0; layer < evaluator.layerCount(); layer++) {
      EXPECT_TRUE(seen[layer]) << evaluator.layerName(layer);
    }
  };
  check({kMax - 1000, kMax - 140, kMax, kMax}, true);
  check({kMin, kMin, kMin + 1000, kMin + 140}, false);
}

}  // namespace
}  // namespace pex

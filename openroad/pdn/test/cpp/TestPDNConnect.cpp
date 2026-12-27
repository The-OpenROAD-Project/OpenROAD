// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025, The OpenROAD Authors

// Unit tests for the per-layer via-rect generation in Connect -- the stage
// that decides which candidate shapes each layer of a via stack is offered
// before the via generators are asked to fit one.
//
// The focus is the option surface of add_pdn_connect that shapes those rects
// (-min_width_layers in particular), plus the intermediate-layer discovery
// and the complex-stacked-via path they interact with.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "PdnTest.h"
#include "connect.h"
#include "domain.h"
#include "gmock/gmock.h"
#include "grid.h"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "pdn/PdnGen.hh"
#include "shape.h"
#include "spdlog/sinks/ostream_sink.h"
// Connect's via map holds unique_ptr<DbGenerateStackedVia>, which in turn
// holds a unique_ptr<TechLayer>; both need to be complete here.
#include "techlayer.h"
#include "tst/logger_checks.h"
#include "tst/physical_builder.h"
#include "utl/Logger.h"
#include "via.h"

namespace pdn {
namespace {

// Connect keeps the rect-generation helpers at protected scope for tests;
// re-publish them here.
class TestableConnect : public Connect
{
 public:
  using Connect::Connect;

  using Connect::ViaLayerRects;

  using Connect::generateComplexStackedViaRects;
  using Connect::generateMinEnclosureViaRects;
  using Connect::generateViaRects;
  using Connect::getMinWidth;
  using Connect::isComplexStackedVia;
};

// Fixture providing the minimum scaffolding a Connect needs: a PdnGen, a
// voltage domain and a grid (Connect reaches the logger and block through
// its grid), plus a routing stack to connect across.
class TestConnect : public PdnTest
{
 protected:
  void SetUp() override
  {
    PdnTest::SetUp();

    power_ = odb::dbNet::create(block(), "VDD");
    power_->setSigType(odb::dbSigType::POWER);
    power_->setSpecial();
    ground_ = odb::dbNet::create(block(), "VSS");
    ground_->setSigType(odb::dbSigType::GROUND);
    ground_->setSpecial();
    block()->setDieArea(odb::Rect(0, 0, 100000, 100000));
    block()->setCoreArea(odb::Rect(1000, 1000, 99000, 99000));

    pdngen_ = std::make_unique<PdnGen>(db_.get(), getLogger());
    domain_ = std::make_unique<VoltageDomain>(pdngen_.get(),
                                              block(),
                                              power_,
                                              ground_,
                                              std::vector<odb::dbNet*>{},
                                              getLogger());
    auto grid = std::make_unique<TestGrid>(domain_.get(),
                                           "grid",
                                           /*starts_with_power=*/true,
                                           std::vector<odb::dbTechLayer*>{});
    grid_ = grid.get();
    domain_->addGrid(std::move(grid));

    // M1(H) V1 M2(V) V2 M3(H) V3 M4(V), every routing layer 100 wide.
    stack_ = makeRoutingStack(/*levels=*/4, kMinWidth);
  }

  odb::dbTechLayer* m(int level) const { return stack_.routing[level - 1]; }

  // The rects a full M1 -> M4 stack offers each layer, after min-enclosure
  // filtering. Index 0 is M1, 1 is M2, 2 is M3, 3 is M4.
  static std::vector<TestableConnect::ViaLayerRects> stackRects(
      const TestableConnect& connect,
      const odb::Rect& lower,
      const odb::Rect& upper)
  {
    auto rects = connect.generateViaRects(lower, upper);
    connect.generateMinEnclosureViaRects(rects);
    return rects;
  }

  // Connect::report() writes through the logger, so tap it with a temporary
  // sink and hand back everything it emitted.
  std::string captureReport(const Connect& connect)
  {
    return captureLog([&] { connect.report(); });
  }

  std::string captureLog(const std::function<void()>& emit)
  {
    std::ostringstream stream;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(stream);
    sink->set_pattern("%v");
    getLogger()->addSink(sink);
    emit();
    getLogger()->removeSink(sink);
    return stream.str();
  }

  // A VIARULE GENERATE from M<level> up to M<level + 1>: a cut_size square
  // cut on a 100 pitch, enclosed by 10 on both metals.
  odb::dbTechViaGenerateRule* addGenerateRule(int level,
                                              const char* name,
                                              int cut_size = kMinWidth / 2)
  {
    auto* rule = odb::dbTechViaGenerateRule::create(tech(), name, false);
    odb::dbTechViaLayerRule::create(tech(), rule, m(level))
        ->setEnclosure(10, 10);
    auto* cut
        = odb::dbTechViaLayerRule::create(tech(), rule, stack_.cuts[level - 1]);
    cut->setRect(
        odb::Rect(-cut_size / 2, -cut_size / 2, cut_size / 2, cut_size / 2));
    cut->setSpacing(100, 100);
    odb::dbTechViaLayerRule::create(tech(), rule, m(level + 1))
        ->setEnclosure(10, 10);
    return rule;
  }

  // A single cut tech via from M<level> up to M<level + 1>, its 50 square cut
  // enclosed by 10 on both metals.
  odb::dbTechVia* addTechVia(int level, const char* name)
  {
    return tst::addVia(tech(),
                       name,
                       m(level),
                       stack_.cuts[level - 1],
                       m(level + 1),
                       kMinWidth / 2,
                       10);
  }

  ShapePtr makeShape(int level,
                     const odb::Rect& rect,
                     odb::dbNet* net = nullptr,
                     odb::dbWireShapeType type = odb::dbWireShapeType::STRIPE)
  {
    return std::make_shared<Shape>(
        m(level), net == nullptr ? power_ : net, rect, type);
  }

  odb::dbSWire* makeWire(odb::dbNet* net = nullptr)
  {
    return odb::dbSWire::create(net == nullptr ? power_ : net,
                                odb::dbWireType::ROUTED);
  }

  // The vias placed on a wire.
  static std::vector<odb::dbSBox*> placedVias(odb::dbSWire* wire)
  {
    std::vector<odb::dbSBox*> vias;
    for (odb::dbSBox* box : wire->getWires()) {
      if (box->isVia()) {
        vias.push_back(box);
      }
    }
    return vias;
  }

  // Place M1 -> M3 stacks whose V1 and V2 cuts are split by `pitch` on M2,
  // where each M3 strap in `crossings` overlaps an M1 strap along y 1000-1200,
  // and return the wire they went on. The default is one 2000 x 200 overlap
  // centered on (2000, 1100). With `ongrid`, M2 is an ongrid layer.
  odb::dbSWire* makeSplitCutStack(const int pitch,
                                  const int max_columns,
                                  const bool ongrid,
                                  const std::vector<odb::Rect>& crossings
                                  = {odb::Rect(1000, 1000, 3000, 1200)})
  {
    addGenerateRule(1, "RULE12");
    addGenerateRule(2, "RULE23");
    Connect connect(grid_, m(1), m(3));
    odb::PtrMap<odb::dbTechLayer, Connect::SplitCut> splits;
    splits[m(2)] = {.pitch = pitch, .stagger = false};
    connect.setSplitCuts(splits);
    if (ongrid) {
      connect.setOnGrid({m(2)});
    }
    connect.setMaxColumns(max_columns);

    odb::dbSWire* wire = makeWire();
    DbVia::ViaLayerShape shapes;
    for (const odb::Rect& crossing : crossings) {
      connect.makeVia(wire,
                      makeShape(1, odb::Rect(0, 1000, 10000, 1200)),
                      makeShape(3, crossing),
                      odb::dbWireShapeType::STRIPE,
                      shapes);
    }
    return wire;
  }

  // The centers of the vias placed on a wire whose bottom layer is `bottom`,
  // in order.
  static std::vector<odb::Point> cutCenters(odb::dbSWire* wire,
                                            odb::dbTechLayer* bottom)
  {
    std::vector<odb::Point> centers;
    for (odb::dbSBox* box : placedVias(wire)) {
      odb::dbVia* via = box->getBlockVia();
      if (via != nullptr && via->getBottomLayer() == bottom) {
        centers.push_back(box->getViaXY());
      }
    }
    std::ranges::sort(centers);
    return centers;
  }

  // The x of each via cutCenters finds; every one of them must sit on the
  // overlap's center line, y = 1100.
  static std::vector<int> cutColumns(odb::dbSWire* wire,
                                     odb::dbTechLayer* bottom)
  {
    std::vector<int> columns;
    for (const odb::Point& center : cutCenters(wire, bottom)) {
      EXPECT_EQ(center.y(), 1100);
      columns.push_back(center.x());
    }
    return columns;
  }

  // Check the emitted rectangles, independently of the generator's checks.
  // These fixtures have no cut-layer enclosure overrides.
  static void expectDefaultEnclosures(odb::dbSWire* wire)
  {
    const auto vias = placedVias(wire);
    ASSERT_FALSE(vias.empty());
    for (auto* box : vias) {
      auto* via = box->getBlockVia();
      ASSERT_NE(via, nullptr);
      auto* rule = via->getViaGenerateRule();
      ASSERT_NE(rule, nullptr);
      odb::Rect cuts;
      cuts.mergeInit();
      for (auto* shape : via->getBoxes()) {
        if (shape->getTechLayer()->getType() == odb::dbTechLayerType::CUT) {
          cuts.merge(shape->getBox());
        }
      }
      for (const int index : {0, 2}) {
        auto* landing = rule->getViaLayerRule(index);
        SCOPED_TRACE(landing->getLayer()->getName());
        odb::Rect metal;
        metal.mergeInit();
        for (auto* shape : via->getBoxes()) {
          if (shape->getTechLayer() == landing->getLayer()) {
            metal.merge(shape->getBox());
          }
        }
        int first, second;
        landing->getEnclosure(first, second);
        const int x
            = std::min(cuts.xMin() - metal.xMin(), metal.xMax() - cuts.xMax());
        const int y
            = std::min(cuts.yMin() - metal.yMin(), metal.yMax() - cuts.yMax());
        EXPECT_TRUE((x >= first && y >= second) || (x >= second && y >= first))
            << "actual enclosure: " << x << ", " << y;
      }
    }
  }

  // The markers recordFailedVias() filed for a failure reason on this
  // fixture's grid, or nullptr when it filed none.
  odb::dbMarkerCategory* failures(const std::string& reason,
                                  const std::string& layers = "M1 -> M2")
  {
    odb::dbMarkerCategory* tool = block()->findMarkerCategory("PDN");
    if (tool == nullptr) {
      return nullptr;
    }
    odb::dbMarkerCategory* via = tool->findMarkerCategory("Via");
    if (via == nullptr) {
      return nullptr;
    }
    return via->findMarkerCategory((reason + " - grid - " + layers).c_str());
  }

  // A horizontal M1 strap and a vertical M2 strap crossing in a 200 x 200
  // overlap centered on (2100, 1100).
  static inline const odb::Rect kM1Strap{0, 1000, 5000, 1200};
  static inline const odb::Rect kM2Strap{2000, 0, 2200, 5000};

  static constexpr int kMinWidth = 100;

  std::unique_ptr<PdnGen> pdngen_;
  std::unique_ptr<VoltageDomain> domain_;
  Grid* grid_ = nullptr;
  odb::dbNet* power_ = nullptr;
  odb::dbNet* ground_ = nullptr;
  RoutingStack stack_;
};

// -------- Layer discovery --------

// An M1 -> M4 connect picks up M2 and M3 as intermediate routing layers, and
// the cut layers between them as (non-routing) intermediate layers.
TEST_F(TestConnect, IntermediateRoutingLayersAreDiscoveredInOrder)
{
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_EQ(connect.getLowerLayer(), m(1));
  EXPECT_EQ(connect.getUpperLayer(), m(4));
  EXPECT_TRUE(connect.isMultiLayerVia());
  EXPECT_THAT(connect.getIntermediteRoutingLayers(),
              ::testing::ElementsAre(m(2), m(3)));
  EXPECT_THAT(connect.getIntermediteLayers(),
              ::testing::ElementsAre(
                  stack_.cuts[0], m(2), stack_.cuts[1], m(3), stack_.cuts[2]));
}

// Adjacent layers give a single-layer via with no intermediate routing layers.
TEST_F(TestConnect, AdjacentLayersFormASingleLayerVia)
{
  const TestableConnect connect(grid_, m(1), m(2));

  EXPECT_TRUE(connect.isSingleLayerVia());
  EXPECT_TRUE(connect.getIntermediteRoutingLayers().empty());
}

// The constructor normalizes the layer order, so the caller may pass the
// endpoints either way round.
TEST_F(TestConnect, LayerOrderIsNormalized)
{
  const TestableConnect connect(grid_, m(4), m(1));

  EXPECT_EQ(connect.getLowerLayer(), m(1));
  EXPECT_EQ(connect.getUpperLayer(), m(4));
}

// A layer with a LEF58 TYPE (a MIM cap, say) is not part of the stack.
TEST_F(TestConnect, LayersWithALef58TypeAreNotIntermediate)
{
  stack_.cuts[1]->setLef58Type(odb::dbTechLayer::MIMCAP);
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_THAT(
      connect.getIntermediteLayers(),
      ::testing::ElementsAre(stack_.cuts[0], m(2), m(3), stack_.cuts[2]));
}

// -------- generateViaRects --------

// The plain path offers the lower shape, the upper shape, and the overlap of
// the two to every intermediate layer.
TEST_F(TestConnect, GenerateViaRectsOffersTheOverlapToEachIntermediateLayer)
{
  const TestableConnect connect(grid_, m(1), m(4));

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const odb::Rect overlap(300, 0, 700, 400);

  const auto rects = connect.generateViaRects(lower, upper);
  ASSERT_EQ(rects.size(), 4u);  // M1, M2, M3, M4
  EXPECT_THAT(rects[0], ::testing::ElementsAre(lower));
  EXPECT_THAT(rects[1], ::testing::ElementsAre(overlap));
  EXPECT_THAT(rects[2], ::testing::ElementsAre(overlap));
  EXPECT_THAT(rects[3], ::testing::ElementsAre(upper));
}

// -------- generateMinEnclosureViaRects: the default (no -min_width_layers) --

// By default each intermediate layer is offered both the full overlap and a
// min-width variant of it, so the generator can pick whichever fits. The
// min-width variant is clamped along the layer's *width* direction only.
TEST_F(TestConnect, MinEnclosureRectsAddAMinWidthVariantPerIntermediateLayer)
{
  const TestableConnect connect(grid_, m(1), m(4));

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const odb::Rect overlap(300, 0, 700, 400);
  const auto rects = stackRects(connect, lower, upper);

  // M2 is VERTICAL: x (its width axis) is clamped to 100 about the center at
  // x = 500; y is untouched.
  EXPECT_THAT(
      rects[1],
      ::testing::UnorderedElementsAre(overlap, odb::Rect(450, 0, 550, 400)));
  // M3 is HORIZONTAL: y is clamped to 100 about the center at y = 200.
  EXPECT_THAT(
      rects[2],
      ::testing::UnorderedElementsAre(overlap, odb::Rect(300, 150, 700, 250)));
  // The endpoint layers are never touched.
  EXPECT_THAT(rects[0], ::testing::ElementsAre(lower));
  EXPECT_THAT(rects[3], ::testing::ElementsAre(upper));
}

// An overlap already at min width in the layer's width direction produces a
// min-width variant identical to the overlap, so nothing is added.
TEST_F(TestConnect, MinEnclosureRectsAddNothingWhenAlreadyAtMinWidth)
{
  const TestableConnect connect(grid_, m(1), m(4));

  const odb::Rect lower(0, 0, 1000, kMinWidth);
  const odb::Rect upper(450, 0, 450 + kMinWidth, 1000);
  const odb::Rect overlap(450, 0, 550, 100);
  const auto rects = stackRects(connect, lower, upper);

  EXPECT_THAT(rects[1], ::testing::ElementsAre(overlap));
  EXPECT_THAT(rects[2], ::testing::ElementsAre(overlap));
}

// The variant is forced to *exactly* min width, so a sub-min-width overlap is
// grown rather than left alone.
TEST_F(TestConnect, MinEnclosureRectsGrowAnUndersizedOverlap)
{
  const TestableConnect connect(grid_, m(1), m(4));

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(480, 0, 520, 1000);  // 40 wide, under the 100 min
  const odb::Rect overlap(480, 0, 520, 400);
  const auto rects = stackRects(connect, lower, upper);

  EXPECT_THAT(
      rects[1],
      ::testing::UnorderedElementsAre(overlap, odb::Rect(450, 0, 550, 400)));
}

// A single-layer via has no intermediate layers, so min-enclosure filtering
// is a no-op on both endpoints.
TEST_F(TestConnect, MinEnclosureRectsLeaveASingleLayerViaAlone)
{
  const TestableConnect connect(grid_, m(1), m(2));

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const auto rects = stackRects(connect, lower, upper);

  ASSERT_EQ(rects.size(), 2u);
  EXPECT_THAT(rects[0], ::testing::ElementsAre(lower));
  EXPECT_THAT(rects[1], ::testing::ElementsAre(upper));
}

// -------- -min_width_layers --------

// A layer named in -min_width_layers is offered *only* the min-width rect:
// the full-overlap candidate is dropped so the via array cannot fill the
// stripe with extra rows across the layer's width. Layers not named keep both.
TEST_F(TestConnect, MinWidthLayerDropsTheFullOverlapCandidate)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({m(2)});

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const odb::Rect overlap(300, 0, 700, 400);
  const auto rects = stackRects(connect, lower, upper);

  EXPECT_THAT(rects[1], ::testing::ElementsAre(odb::Rect(450, 0, 550, 400)));
  EXPECT_THAT(
      rects[2],
      ::testing::UnorderedElementsAre(overlap, odb::Rect(300, 150, 700, 250)));
}

// The clamp follows each layer's own routing direction: the VERTICAL M2 keeps
// its full y extent while the HORIZONTAL M3 keeps its full x extent. Neither
// is squared off.
TEST_F(TestConnect, MinWidthLayersClampOnlyTheirOwnWidthDirection)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({m(2), m(3)});

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const auto rects = stackRects(connect, lower, upper);

  ASSERT_EQ(rects[1].size(), 1u);
  ASSERT_EQ(rects[2].size(), 1u);
  const odb::Rect& m2_rect = *rects[1].begin();
  const odb::Rect& m3_rect = *rects[2].begin();

  EXPECT_EQ(m2_rect, odb::Rect(450, 0, 550, 400));
  EXPECT_EQ(m2_rect.dx(), kMinWidth);
  EXPECT_EQ(m2_rect.dy(), 400);  // preferred direction untouched

  EXPECT_EQ(m3_rect, odb::Rect(300, 150, 700, 250));
  EXPECT_EQ(m3_rect.dy(), kMinWidth);
  EXPECT_EQ(m3_rect.dx(), 400);  // preferred direction untouched
}

// Naming a layer whose overlap is already min width changes nothing -- the
// candidate set was already a single rect.
TEST_F(TestConnect, MinWidthLayerIsANoOpWhenAlreadyAtMinWidth)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({m(2), m(3)});

  const odb::Rect lower(0, 0, 1000, kMinWidth);
  const odb::Rect upper(450, 0, 450 + kMinWidth, 1000);
  const odb::Rect overlap(450, 0, 550, 100);
  const auto rects = stackRects(connect, lower, upper);

  EXPECT_THAT(rects[1], ::testing::ElementsAre(overlap));
  EXPECT_THAT(rects[2], ::testing::ElementsAre(overlap));
}

// A sub-min-width overlap is still grown to min width; -min_width_layers only
// removes the full-overlap alternative, it never shrinks below min width.
TEST_F(TestConnect, MinWidthLayerStillGrowsAnUndersizedOverlap)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({m(2)});

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(480, 0, 520, 1000);
  const auto rects = stackRects(connect, lower, upper);

  EXPECT_THAT(rects[1], ::testing::ElementsAre(odb::Rect(450, 0, 550, 400)));
}

// Naming the stack's own endpoints (or any layer that is not an intermediate
// routing layer) is inert -- those layers land on real straps and are never
// min-width filtered.
TEST_F(TestConnect, MinWidthLayersIgnoreNonIntermediateLayers)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({m(1), m(4), stack_.cuts[0]});

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const odb::Rect overlap(300, 0, 700, 400);
  const auto rects = stackRects(connect, lower, upper);

  EXPECT_THAT(rects[0], ::testing::ElementsAre(lower));
  EXPECT_THAT(rects[3], ::testing::ElementsAre(upper));
  // The intermediate layers still get both candidates.
  EXPECT_EQ(rects[1].size(), 2u);
  EXPECT_THAT(
      rects[2],
      ::testing::UnorderedElementsAre(overlap, odb::Rect(300, 150, 700, 250)));
}

// setMinWidthLayers accumulates rather than replacing, matching setOnGrid.
TEST_F(TestConnect, SetMinWidthLayersAccumulatesAcrossCalls)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({m(2)});
  connect.setMinWidthLayers({m(3)});

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const auto rects = stackRects(connect, lower, upper);

  EXPECT_THAT(rects[1], ::testing::ElementsAre(odb::Rect(450, 0, 550, 400)));
  EXPECT_THAT(rects[2], ::testing::ElementsAre(odb::Rect(300, 150, 700, 250)));
}

// An empty list leaves the default behavior in place.
TEST_F(TestConnect, SetMinWidthLayersWithNoLayersIsANoOp)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({});

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const auto rects = stackRects(connect, lower, upper);

  EXPECT_EQ(rects[1].size(), 2u);
  EXPECT_EQ(rects[2].size(), 2u);
}

// The min-width rect is exactly min width even when that is odd, with the
// integer-division rounding landing on the low side of the center.
TEST_F(TestConnect, MinWidthLayerHandlesAnOddMinWidth)
{
  m(2)->setWidth(101);
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({m(2)});

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(300, 0, 700, 1000);
  const auto rects = stackRects(connect, lower, upper);

  ASSERT_EQ(rects[1].size(), 1u);
  const odb::Rect& m2_rect = *rects[1].begin();
  EXPECT_EQ(m2_rect.dx(), 101);
  EXPECT_EQ(m2_rect, odb::Rect(450, 0, 551, 400));
}

// -------- Interaction with the complex-stacked-via path --------

// An overlap narrower than an intermediate layer's min width makes the stack
// "complex": the intermediate rect is pre-grown to fit a via before the
// min-enclosure pass runs.
TEST_F(TestConnect, ComplexStackedViaIsDetectedFromAnUndersizedOverlap)
{
  const TestableConnect connect(grid_, m(1), m(4));

  // 40-wide overlap, under M2/M3's 100 min width.
  EXPECT_TRUE(connect.isComplexStackedVia(odb::Rect(0, 0, 1000, 400),
                                          odb::Rect(480, 0, 520, 1000)));
  // A comfortably sized overlap is not complex.
  EXPECT_FALSE(connect.isComplexStackedVia(odb::Rect(0, 0, 1000, 400),
                                           odb::Rect(300, 0, 700, 1000)));
}

// A single-layer via is never complex -- it has no intermediate layer that
// could be too narrow.
TEST_F(TestConnect, SingleLayerViaIsNeverComplex)
{
  const TestableConnect connect(grid_, m(1), m(2));

  EXPECT_FALSE(connect.isComplexStackedVia(odb::Rect(0, 0, 1000, 400),
                                           odb::Rect(480, 0, 520, 1000)));
}

// With no enclosure rules in the tech, the width a complex stack targets is
// just the layer min width.
TEST_F(TestConnect, GetMinWidthIsTheLayerMinWidthWithoutEnclosureRules)
{
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_EQ(connect.getMinWidth(m(2)), kMinWidth);
}

// A cut enclosure rule on a neighboring cut layer widens the target so a via
// is guaranteed to fit: min width + 2 * the worst-case overhang.
TEST_F(TestConnect, GetMinWidthAddsTheWorstCaseCutEnclosure)
{
  addCutEnclosureRule(stack_.cuts[1],
                      /*first_overhang=*/30,
                      /*second_overhang=*/45);
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_EQ(connect.getMinWidth(m(2)), kMinWidth + 2 * 45);
}

// At the bottom and top of the layer stack only the one neighboring cut layer
// has enclosures to account for.
TEST_F(TestConnect, GetMinWidthAtTheEndsOfTheStackLooksOneWay)
{
  addCutEnclosureRule(stack_.cuts[0], 30, 30);
  addCutEnclosureRule(stack_.cuts[2], 40, 40);
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_EQ(connect.getMinWidth(m(1)), kMinWidth + 2 * 30);
  EXPECT_EQ(connect.getMinWidth(m(4)), kMinWidth + 2 * 40);
}

// A single-cut tech via on a neighboring cut layer widens the target by the
// overhang its widest metal implies: (300 - 50 cut - 100 min width) / 2. A
// tech via with more than one cut on that layer does not count.
TEST_F(TestConnect, GetMinWidthAddsTheOverhangOfASingleCutTechVia)
{
  odb::dbTechVia* single = odb::dbTechVia::create(tech(), "SINGLE");
  odb::dbBox::create(single, m(1), -35, -35, 35, 35);
  odb::dbBox::create(single, stack_.cuts[0], -25, -25, 25, 25);
  odb::dbBox::create(single, m(2), -150, -150, 150, 150);
  odb::dbTechVia* multi = odb::dbTechVia::create(tech(), "MULTI");
  odb::dbBox::create(multi, m(1), -500, -500, 500, 500);
  odb::dbBox::create(multi, stack_.cuts[0], -75, -25, -25, 25);
  odb::dbBox::create(multi, stack_.cuts[0], 25, -25, 75, 25);
  odb::dbBox::create(multi, m(2), -500, -500, 500, 500);
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_EQ(connect.getMinWidth(m(2)), kMinWidth + 2 * 75);
}

// The tapered path grows an overlap that is too short as well as one that is
// too narrow, about its center.
TEST_F(TestConnect, ComplexStackedViaRectsGrowAnOverlapThatIsTooShort)
{
  const TestableConnect connect(grid_, m(1), m(4));

  const odb::Rect lower(0, 480, 1000, 520);  // 40 tall, under the 100 min
  const odb::Rect upper(300, 0, 700, 1000);
  ASSERT_TRUE(connect.isComplexStackedVia(lower, upper));

  const auto rects = connect.generateComplexStackedViaRects(lower, upper);
  EXPECT_THAT(rects[1], ::testing::ElementsAre(odb::Rect(300, 450, 700, 550)));
  EXPECT_THAT(rects[2], ::testing::ElementsAre(odb::Rect(300, 450, 700, 550)));
}

// The complex path grows the intermediate rect to min width, and the
// min-enclosure pass then clamps that grown rect back in the width direction.
// With -min_width_layers only the clamped rect survives.
TEST_F(TestConnect, MinWidthLayersComposeWithTheComplexStackedPath)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setMinWidthLayers({m(3)});

  const odb::Rect lower(0, 0, 1000, 400);
  const odb::Rect upper(480, 0, 520, 1000);  // 40-wide overlap -> complex
  ASSERT_TRUE(connect.isComplexStackedVia(lower, upper));

  auto rects = connect.generateComplexStackedViaRects(lower, upper);
  // Both intermediate layers were grown to 100 in x by the complex path.
  EXPECT_THAT(rects[1], ::testing::ElementsAre(odb::Rect(450, 0, 550, 400)));
  EXPECT_THAT(rects[2], ::testing::ElementsAre(odb::Rect(450, 0, 550, 400)));

  connect.generateMinEnclosureViaRects(rects);
  // M2 (vertical) is already 100 wide in x, so its candidate set collapses to
  // the one rect; M3 (horizontal) is clamped in y and, being min-width, keeps
  // only the clamped rect.
  EXPECT_THAT(rects[1], ::testing::ElementsAre(odb::Rect(450, 0, 550, 400)));
  EXPECT_THAT(rects[2], ::testing::ElementsAre(odb::Rect(450, 150, 550, 250)));
}

// -------- Other option accessors --------

// The cut pitch and max rows/columns options round-trip.
TEST_F(TestConnect, CutPitchAndMaxRowsColumnsRoundTrip)
{
  TestableConnect connect(grid_, m(1), m(4));

  EXPECT_FALSE(connect.hasCutPitch());
  connect.setCutPitch(120, 240);
  EXPECT_TRUE(connect.hasCutPitch());
  EXPECT_EQ(connect.getCutPitchX(), 120);
  EXPECT_EQ(connect.getCutPitchY(), 240);

  connect.setMaxRows(3);
  connect.setMaxColumns(5);
  EXPECT_EQ(connect.getMaxRows(), 3);
  EXPECT_EQ(connect.getMaxColumns(), 5);
}

// setSplitCuts drops the stack's endpoints -- only intermediate layers can be
// split -- and reports pitch/stagger per remaining layer.
TEST_F(TestConnect, SplitCutsAreKeptOnlyForIntermediateLayers)
{
  TestableConnect connect(grid_, m(1), m(4));

  odb::PtrMap<odb::dbTechLayer, Connect::SplitCut> splits;
  splits[m(1)] = {.pitch = 200, .stagger = false};
  splits[m(2)] = {.pitch = 300, .stagger = true};
  splits[m(4)] = {.pitch = 400, .stagger = false};
  connect.setSplitCuts(splits);

  EXPECT_EQ(connect.getSplitCutPitch(m(1)), 0);
  EXPECT_FALSE(connect.getSplitCutStagger(m(1)));
  EXPECT_EQ(connect.getSplitCutPitch(m(2)), 300);
  EXPECT_TRUE(connect.getSplitCutStagger(m(2)));
  EXPECT_EQ(connect.getSplitCutPitch(m(4)), 0);
  // A layer with no entry reports no split.
  EXPECT_EQ(connect.getSplitCutPitch(m(3)), 0);
  EXPECT_FALSE(connect.getSplitCutStagger(m(3)));
}

// A split cut pitch below the layer pitch would put the cuts closer than one
// routing track apart, so it is rejected; the layer pitch itself is allowed.
// The routing layers here have a pitch of 200.
TEST_F(TestConnect, SplitCutPitchBelowTheLayerPitchIsRejected)
{
  TestableConnect connect(grid_, m(1), m(4));

  odb::PtrMap<odb::dbTechLayer, Connect::SplitCut> splits;
  splits[m(2)] = {.pitch = 150, .stagger = false};
  const std::string log = captureLog(
      [&] { EXPECT_LOGGER_ERROR(connect.setSplitCuts(splits), "PDN-0243"); });
  EXPECT_THAT(log,
              ::testing::HasSubstr("Split cut pitch 0.1500 um on M2 is less "
                                   "than the layer pitch 0.2000 um."));

  splits[m(2)] = {.pitch = 200, .stagger = false};
  EXPECT_NO_THROW(connect.setSplitCuts(splits));
  EXPECT_EQ(connect.getSplitCutPitch(m(2)), 200);
}

// The pitch checked is the one along which the layer's tracks repeat: X for
// the vertical M2 and Y for the horizontal M3. Checking the other axis would
// reject both of these.
TEST_F(TestConnect, SplitCutPitchIsCheckedAcrossTheRoutingDirection)
{
  TestableConnect connect(grid_, m(1), m(4));
  m(2)->setPitchXY(/*pitch_x=*/200, /*pitch_y=*/400);
  m(3)->setPitchXY(/*pitch_x=*/400, /*pitch_y=*/200);

  odb::PtrMap<odb::dbTechLayer, Connect::SplitCut> splits;
  splits[m(2)] = {.pitch = 300, .stagger = false};
  splits[m(3)] = {.pitch = 300, .stagger = false};
  EXPECT_NO_THROW(connect.setSplitCuts(splits));
}

// -------- report --------

// report() names the min-width layers, the same way it names the ongrid
// layers -- the option is invisible in `pdngen -report_only` otherwise.
TEST_F(TestConnect, ReportNamesTheMinWidthLayers)
{
  TestableConnect connect(grid_, m(1), m(4));
  connect.setOnGrid({m(2)});
  connect.setMinWidthLayers({m(2), m(3)});

  const std::string report = captureReport(connect);
  EXPECT_THAT(report, ::testing::HasSubstr("Connect layers M1 -> M4"));
  EXPECT_THAT(report, ::testing::HasSubstr("Ongrid layers: M2"));
  EXPECT_THAT(report, ::testing::HasSubstr("Minimum width layers: M2 M3"));
}

// Without the option the line is omitted entirely, so untouched connect
// rules keep their existing report output.
TEST_F(TestConnect, ReportOmitsMinWidthLayersWhenUnset)
{
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_THAT(captureReport(connect),
              ::testing::Not(::testing::HasSubstr("Minimum width layers")));
}

// containsIntermediateLayer covers cut layers as well as routing layers, and
// excludes the endpoints.
TEST_F(TestConnect, ContainsIntermediateLayerExcludesTheEndpoints)
{
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_FALSE(connect.containsIntermediateLayer(m(1)));
  EXPECT_TRUE(connect.containsIntermediateLayer(m(2)));
  EXPECT_TRUE(connect.containsIntermediateLayer(stack_.cuts[0]));
  EXPECT_FALSE(connect.containsIntermediateLayer(m(4)));
}

// getAllLayers walks the whole stack; getAllRoutingLayers skips the cuts.
TEST_F(TestConnect, GetAllLayersAndGetAllRoutingLayers)
{
  const TestableConnect connect(grid_, m(1), m(4));

  EXPECT_THAT(connect.getAllLayers(),
              ::testing::ElementsAre(m(1),
                                     stack_.cuts[0],
                                     m(2),
                                     stack_.cuts[1],
                                     m(3),
                                     stack_.cuts[2],
                                     m(4)));
  EXPECT_THAT(connect.getAllRoutingLayers(),
              ::testing::ElementsAre(m(1), m(2), m(3), m(4)));
}

// overlaps / startsBelow compare the layer ranges of two connect rules.
TEST_F(TestConnect, OverlapsAndStartsBelowCompareLayerRanges)
{
  const TestableConnect low(grid_, m(1), m(2));
  const TestableConnect high(grid_, m(3), m(4));
  const TestableConnect spanning(grid_, m(2), m(3));

  EXPECT_TRUE(low.startsBelow(&high));
  EXPECT_FALSE(high.startsBelow(&low));

  EXPECT_FALSE(low.overlaps(&high));
  EXPECT_FALSE(high.overlaps(&low));
  EXPECT_TRUE(low.overlaps(&spanning));
  EXPECT_TRUE(spanning.overlaps(&high));
}

// -------- Construction errors --------

// A connect rule needs two different layers (PDN-0003).
TEST_F(TestConnect, ConstructorRejectsTheSameLayerTwice)
{
  EXPECT_LOGGER_ERROR(Connect(grid_, m(1), m(1)), "PDN-0003");
}

// Both ends of a connect rule must be routing layers (PDN-0004 / PDN-0005).
TEST_F(TestConnect, ConstructorRejectsNonRoutingLayers)
{
  EXPECT_LOGGER_ERROR(Connect(grid_, stack_.cuts[0], m(2)), "PDN-0004");
  EXPECT_LOGGER_ERROR(Connect(grid_, m(1), stack_.cuts[0]), "PDN-0005");
}

// No via can cross between the front side and the backside of the die
// (PDN-1200 in either order), while backside -> backside IS allowed.
TEST_F(TestConnect, ConstructorRejectsCrossingToTheBackside)
{
  m(4)->setBackside(true);
  EXPECT_LOGGER_ERROR(Connect(grid_, m(1), m(4)), "PDN-1200");
  EXPECT_LOGGER_ERROR(Connect(grid_, m(4), m(1)), "PDN-1200");
  m(3)->setBackside(true);
  EXPECT_NO_THROW(Connect(grid_, m(3), m(4)));
}

// -------- Accessors --------

// A connect rule applies to a via only when both of its layers match.
TEST_F(TestConnect, AppliesToViaMatchesTheExactLayerPair)
{
  Connect m1_m2(grid_, m(1), m(2));
  Connect m1_m3(grid_, m(1), m(3));
  Connect m2_m3(grid_, m(2), m(3));
  auto via_on = [&](Connect& connect) {
    return std::make_shared<Via>(
        &connect, power_, odb::Rect(0, 0, 100, 100), nullptr, nullptr);
  };

  EXPECT_TRUE(m1_m2.appliesToVia(via_on(m1_m2)));
  EXPECT_FALSE(m1_m2.appliesToVia(via_on(m1_m3)));
  EXPECT_FALSE(m1_m2.appliesToVia(via_on(m2_m3)));
}

TEST_F(TestConnect, GridRoundTrips)
{
  Connect connect(grid_, m(1), m(2));
  EXPECT_EQ(connect.getGrid(), grid_);
  connect.setGrid(nullptr);
  EXPECT_EQ(connect.getGrid(), nullptr);
}

// report() lists every option that has been set.
TEST_F(TestConnect, ReportListsEveryOption)
{
  Connect connect(grid_, m(1), m(3));
  connect.addFixedVia(addGenerateRule(1, "RULE12"));
  connect.addFixedVia(addTechVia(2, "VIA23"));
  connect.setCutPitch(120, 240);
  connect.setMaxRows(3);
  connect.setMaxColumns(5);
  odb::PtrMap<odb::dbTechLayer, Connect::SplitCut> splits;
  splits[m(2)] = {.pitch = 300, .stagger = true};
  connect.setSplitCuts(splits);

  const std::string report = captureReport(connect);
  EXPECT_THAT(report, ::testing::HasSubstr("Fixed vias: RULE12 VIA23"));
  EXPECT_THAT(report, ::testing::HasSubstr("Cut pitch X-direction: 0.1200"));
  EXPECT_THAT(report, ::testing::HasSubstr("Cut pitch Y-direction: 0.2400"));
  EXPECT_THAT(report, ::testing::HasSubstr("Maximum rows: 3"));
  EXPECT_THAT(report, ::testing::HasSubstr("Maximum columns: 5"));
  EXPECT_THAT(report,
              ::testing::HasSubstr("Layer: M2 with pitch 0.3000 staggered"));
}

// -------- makeVia --------

// A generate rule builds a via at the center of the overlap: here a 2 x 2
// array, as two 50 cuts on a 100 pitch with 10 of enclosure fit in 200.
// Another overlap of the same size reuses the same via definition.
TEST_F(TestConnect, MakeViaPlacesAGeneratedViaAtTheOverlap)
{
  odb::dbTechViaGenerateRule* rule = addGenerateRule(1, "RULE12");
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  EXPECT_FALSE(shapes.bottom.empty());
  EXPECT_FALSE(shapes.top.empty());

  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(2, odb::Rect(4000, 0, 4200, 5000)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);

  std::set<odb::Point> centers;
  for (odb::dbSBox* via : placedVias(wire)) {
    centers.insert(via->getViaXY());
  }
  EXPECT_THAT(
      centers,
      ::testing::ElementsAre(odb::Point(2100, 1100), odb::Point(4100, 1100)));
  ASSERT_EQ(block()->getVias().size(), 1u);
  odb::dbVia* via = *block()->getVias().begin();
  EXPECT_EQ(via->getViaGenerateRule(), rule);
  EXPECT_EQ(via->getViaParams().getNumCutRows(), 2);
  EXPECT_EQ(via->getViaParams().getNumCutCols(), 2);
}

// The connect rule's cut pitch overrides the generate rule's.
TEST_F(TestConnect, MakeViaUsesTheConnectCutPitch)
{
  addGenerateRule(1, "RULE12");
  Connect connect(grid_, m(1), m(2));
  connect.setCutPitch(150, 150);

  DbVia::ViaLayerShape shapes;
  connect.makeVia(makeWire(),
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  ASSERT_EQ(block()->getVias().size(), 1u);
  const odb::dbViaParams params = (*block()->getVias().begin())->getViaParams();
  EXPECT_EQ(params.getXCutSpacing(), 150 - 50);
  EXPECT_EQ(params.getYCutSpacing(), 150 - 50);
}

// The via goes at the center of the overlap after its edges are snapped to
// twice the manufacturing grid, which keeps that center on grid. The M1 strap
// runs from 1005 to 1200, whose midpoint of 1102.5 is off the 5 grid; snapped
// to 1010 and 1200 the midpoint is 1105.
TEST_F(TestConnect, MakeViaCentersTheViaOnTheManufacturingGrid)
{
  addGenerateRule(1, "RULE12");
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();
  ShapePtr lower = makeShape(1, odb::Rect(0, 1005, 5000, 1200));

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  lower,
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 1u);
  EXPECT_EQ(vias[0]->getViaXY(), odb::Point(2100, 1105));
  ASSERT_FALSE(shapes.bottom.empty());
  for (const auto& [rect, box] : shapes.bottom) {
    EXPECT_TRUE(lower->getRect().contains(rect));
  }
}

// With no generate rule for the layers, a tech via is used instead.
TEST_F(TestConnect, MakeViaFallsBackToATechVia)
{
  odb::dbTechVia* tech_via = addTechVia(1, "VIA12");
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 1u);
  EXPECT_EQ(vias[0]->getTechVia(), tech_via);
  EXPECT_EQ(vias[0]->getViaXY(), odb::Point(2100, 1100));
}

// A generate rule restricted to wider straps is passed over for these 200
// wide ones, and the tech via used instead.
TEST_F(TestConnect, MakeViaSkipsAGenerateRuleMeantForOtherWidths)
{
  odb::dbTechViaGenerateRule* rule = addGenerateRule(1, "RULE12");
  for (uint32_t i = 0; i < rule->getViaLayerRuleCount(); i++) {
    odb::dbTechViaLayerRule* layer_rule = rule->getViaLayerRule(i);
    if (layer_rule->getLayer()->getType() == odb::dbTechLayerType::ROUTING) {
      layer_rule->setWidth(1000, 2000);
    }
  }
  odb::dbTechVia* tech_via = addTechVia(1, "VIA12");
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 1u);
  EXPECT_EQ(vias[0]->getTechVia(), tech_via);
}

// A tech via whose metal would spill out of a shape that cannot grow is
// passed over too, and with nothing left no via is placed. The failure is
// only a candidate for a recheck, which is not reported.
TEST_F(TestConnect, MakeViaPlacesNothingWhenNoViaFits)
{
  addTechVia(1, "VIA12");
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();
  ShapePtr pad = makeShape(1, odb::Rect(2050, 1050, 2150, 1150));
  pad->setLocked();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  pad,
                  makeShape(2, odb::Rect(2000, 0, 2100, 5000)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  EXPECT_TRUE(shapes.bottom.empty());
  EXPECT_TRUE(shapes.top.empty());
  EXPECT_TRUE(wire->getWires().empty());

  connect.recordFailedVias();
  EXPECT_EQ(failures("Recheck"), nullptr);
}

// A rule that cannot meet the layer's minimum cut count is not built from:
// nine cuts are required, and only four fit.
TEST_F(TestConnect, MakeViaPlacesNothingWhenNoRuleMeetsTheMinimumCuts)
{
  addGenerateRule(1, "RULE12");
  addMinCutRuleV54(m(1), /*num_cuts=*/9, /*width=*/100);
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  EXPECT_TRUE(wire->getWires().empty());
}

// Of two rules that can both build a via, the one with more cut area wins.
TEST_F(TestConnect, MakeViaPrefersTheRuleWithMoreCutArea)
{
  addGenerateRule(1, "SMALL", /*cut_size=*/30);
  odb::dbTechViaGenerateRule* big = addGenerateRule(1, "BIG");
  Connect connect(grid_, m(1), m(2));

  DbVia::ViaLayerShape shapes;
  connect.makeVia(makeWire(),
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  ASSERT_EQ(block()->getVias().size(), 1u);
  EXPECT_EQ((*block()->getVias().begin())->getViaGenerateRule(), big);
}

// Split cuts on an ongrid layer are a minimum distance apart: each one takes
// the next M2 track at least 250 past the last. With tracks every 200 that is
// every second track, 400 apart, rather than the nearest track at 200.
TEST_F(TestConnect, MakeViaPutsSplitCutsOnTheNextOngridTrack)
{
  odb::dbTrackGrid::create(block(), m(2))->addGridPatternX(0, 50, 200);

  odb::dbSWire* wire
      = makeSplitCutStack(/*pitch=*/250, /*max_columns=*/4, /*ongrid=*/true);
  for (const int level : {1, 2}) {
    SCOPED_TRACE(level);
    EXPECT_THAT(cutColumns(wire, m(level)),
                ::testing::ElementsAre(1400, 1800, 2200, 2600));
  }
}

// A second crossing of the same size reuses the via built for the first, with
// the M2 tracks it already read, and its cuts land on the tracks around its
// own center at 6000.
TEST_F(TestConnect, MakeViaReusesASplitCutViaOnTheNextCrossing)
{
  odb::dbTrackGrid::create(block(), m(2))->addGridPatternX(0, 50, 200);

  odb::dbSWire* wire = makeSplitCutStack(
      /*pitch=*/250,
      /*max_columns=*/4,
      /*ongrid=*/true,
      {odb::Rect(1000, 1000, 3000, 1200), odb::Rect(5000, 1000, 7000, 1200)});
  for (const int level : {1, 2}) {
    SCOPED_TRACE(level);
    EXPECT_THAT(
        cutColumns(wire, m(level)),
        ::testing::ElementsAre(1400, 1800, 2200, 2600, 5400, 5800, 6200, 6600));
  }
}

// The same holds across a horizontal split layer: split on M3 between
// vertical M2 and M4 straps, the rows take the next M3 track at least 250
// past the last, every second track, 400 apart.
TEST_F(TestConnect, MakeViaPutsSplitCutRowsOnTheNextOngridTrack)
{
  addGenerateRule(2, "RULE23");
  addGenerateRule(3, "RULE34");
  odb::dbTrackGrid::create(block(), m(3))->addGridPatternY(0, 50, 200);
  Connect connect(grid_, m(2), m(4));
  odb::PtrMap<odb::dbTechLayer, Connect::SplitCut> splits;
  splits[m(3)] = {.pitch = 250, .stagger = false};
  connect.setSplitCuts(splits);
  connect.setOnGrid({m(3)});
  connect.setMaxRows(4);
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(2, odb::Rect(1000, 0, 1200, 5000)),
                  makeShape(4, odb::Rect(1000, 1000, 1200, 3000)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);

  for (const int level : {2, 3}) {
    SCOPED_TRACE(level);
    EXPECT_THAT(cutCenters(wire, m(level)),
                ::testing::ElementsAre(odb::Point(1100, 1400),
                                       odb::Point(1100, 1800),
                                       odb::Point(1100, 2200),
                                       odb::Point(1100, 2600)));
  }
}

// A pitch of three tracks across two columns puts the first cut 300 left of
// the center, between two tracks. It moves to the lower one, and the second
// cut takes the track a pitch past it, so both stay on tracks.
TEST_F(TestConnect, MakeViaMovesAnOffTrackSplitCutOntoATrack)
{
  odb::dbTrackGrid::create(block(), m(2))->addGridPatternX(0, 50, 200);

  odb::dbSWire* wire
      = makeSplitCutStack(/*pitch=*/450, /*max_columns=*/2, /*ongrid=*/true);
  for (const int level : {1, 2}) {
    SCOPED_TRACE(level);
    EXPECT_THAT(cutColumns(wire, m(level)), ::testing::ElementsAre(1600, 2200));
  }
}

// The minimum distance holds on irregular tracks too. An extra track at 1690
// takes the first cut, and the nearest track to a 600 pitch past it is 2200,
// which is only 510 away and under the 550 asked for; the cut goes to the
// next track, 2400, instead.
TEST_F(TestConnect, MakeViaKeepsSplitCutsAPitchApartOnIrregularTracks)
{
  odb::dbTrackGrid* tracks = odb::dbTrackGrid::create(block(), m(2));
  tracks->addGridPatternX(0, 50, 200);
  tracks->addGridPatternX(1690, 1, 0);

  odb::dbSWire* wire
      = makeSplitCutStack(/*pitch=*/550, /*max_columns=*/2, /*ongrid=*/true);
  for (const int level : {1, 2}) {
    SCOPED_TRACE(level);
    EXPECT_THAT(cutColumns(wire, m(level)), ::testing::ElementsAre(1690, 2400));
  }
}

// Without -ongrid the same split cuts ignore the tracks and are spaced by the
// pitch as given.
TEST_F(TestConnect, MakeViaSpacesSplitCutsByThePitchOffGrid)
{
  odb::dbTrackGrid::create(block(), m(2))->addGridPatternX(0, 50, 200);

  odb::dbSWire* wire
      = makeSplitCutStack(/*pitch=*/250, /*max_columns=*/4, /*ongrid=*/false);
  for (const int level : {1, 2}) {
    SCOPED_TRACE(level);
    EXPECT_THAT(cutColumns(wire, m(level)),
                ::testing::ElementsAre(1625, 1875, 2125, 2375));
  }
}

// A shape that cannot grow -- one that is locked, or that an instance pin
// lands on -- must hold the whole via, so the via is narrowed to fit rather
// than allowed to spill past the shape's end.
TEST_F(TestConnect, MakeViaKeepsTheViaInsideAShapeThatCannotGrow)
{
  addGenerateRule(1, "RULE12");
  Connect connect(grid_, m(1), m(2));

  // The 70 overlap fits a 50 cut with 10 of enclosure on each side.
  ShapePtr locked = makeShape(1, odb::Rect(0, 1000, 2070, 1200));
  locked->setLocked();
  DbVia::ViaLayerShape shapes;
  odb::dbSWire* locked_wire = makeWire();
  connect.makeVia(locked_wire,
                  locked,
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  ASSERT_FALSE(shapes.bottom.empty());
  for (const auto& [rect, box] : shapes.bottom) {
    EXPECT_TRUE(locked->getRect().contains(rect));
  }
  expectDefaultEnclosures(locked_wire);

  // The same for an M2 strap that ends 70 into the M1 strap and carries an
  // instance pin.
  ShapePtr pinned = makeShape(2, odb::Rect(2000, 0, 2200, 1070));
  pinned->addITermConnection(odb::Rect(2000, 0, 2200, 100));
  odb::dbSWire* pinned_wire = makeWire();
  connect.makeVia(pinned_wire,
                  makeShape(1, kM1Strap),
                  pinned,
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  ASSERT_FALSE(shapes.top.empty());
  for (const auto& [rect, box] : shapes.top) {
    EXPECT_TRUE(pinned->getRect().contains(rect));
  }
  expectDefaultEnclosures(pinned_wire);
}

TEST_F(TestConnect, MakeViaRejectsInsufficientEnclosureWhenAShapeCannotGrow)
{
  addGenerateRule(1, "RULE12");
  Connect connect(grid_, m(1), m(2));
  for (const bool lock_lower : {true, false}) {
    SCOPED_TRACE(lock_lower);
    auto lower
        = makeShape(1, lock_lower ? odb::Rect(0, 1000, 2050, 1200) : kM1Strap);
    auto upper
        = makeShape(2, lock_lower ? kM2Strap : odb::Rect(2000, 0, 2200, 1050));
    if (lock_lower) {
      lower->setLocked();
    } else {
      upper->addITermConnection(odb::Rect(2000, 0, 2200, 100));
    }
    odb::dbSWire* wire = makeWire();
    DbVia::ViaLayerShape shapes;
    connect.makeVia(wire, lower, upper, odb::dbWireShapeType::STRIPE, shapes);
    EXPECT_TRUE(placedVias(wire).empty());
    EXPECT_TRUE(shapes.bottom.empty());
    EXPECT_TRUE(shapes.top.empty());
  }
}

// Vias are cached by the size of the overlap, but one that took enclosure
// from the strap past the overlap depends on that strap too, so it is not
// reused. The cut layer requires 30 of enclosure below the cut, and an 80
// wide overlap leaves 15: the first strap runs past the overlap and lends the
// rest, the second, the same 80 wide as the overlap, has none to lend, so no
// legal via fits it.
TEST_F(TestConnect, MakeViaDoesNotReuseAViaThatBorrowedEnclosure)
{
  addGenerateRule(1, "RULE12");
  addAboveBelowCutEnclosureRule(
      stack_.cuts[0], 30, 30, /*above=*/false, /*below=*/true);
  Connect connect(grid_, m(1), m(2));

  DbVia::ViaLayerShape shapes;
  odb::dbSWire* wide = makeWire();
  connect.makeVia(wide,
                  makeShape(1, odb::Rect(0, 0, 400, 2000)),
                  makeShape(2, odb::Rect(160, 900, 240, 1100)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  EXPECT_EQ(placedVias(wide).size(), 1u);

  odb::dbSWire* exact = makeWire();
  connect.makeVia(exact,
                  makeShape(1, odb::Rect(1160, 0, 1240, 2000)),
                  makeShape(2, odb::Rect(1160, 900, 1240, 1100)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  EXPECT_TRUE(placedVias(exact).empty());
}

// A connect rule spanning several layers stacks a via on every cut layer
// in between.
TEST_F(TestConnect, MakeViaStacksAViaOnEachCutLayer)
{
  addGenerateRule(1, "RULE12");
  addGenerateRule(2, "RULE23");
  Connect connect(grid_, m(1), m(3));
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(3, odb::Rect(2000, 900, 2200, 1300)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  odb::PtrSet<odb::dbTechLayer> cut_layers;
  for (odb::dbSBox* via : placedVias(wire)) {
    cut_layers.insert(via->getBlockVia()->getViaParams().getCutLayer());
  }
  EXPECT_THAT(cut_layers,
              ::testing::UnorderedElementsAre(stack_.cuts[0], stack_.cuts[1]));
}

// An overlap narrower than the intermediate layer's minimum width takes the
// tapered path, which offers the intermediate layer a rect grown to its
// minimum width, and the stack is still built.
TEST_F(TestConnect, MakeViaStacksThroughAnOverlapUnderTheMinimumWidth)
{
  auto* lower_rule = addGenerateRule(1, "RULE12");
  auto* upper_rule = addGenerateRule(2, "RULE23");
  lower_rule->getViaLayerRule(2)->setEnclosure(25, 25);
  upper_rule->getViaLayerRule(0)->setEnclosure(25, 25);
  Connect connect(grid_, m(1), m(3));
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(3, odb::Rect(4920, 1000, 9000, 1200)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  ASSERT_TRUE(connect.isMultiLayerVia());
  EXPECT_EQ(placedVias(wire).size(), 2u);
  EXPECT_FALSE(shapes.bottom.empty());
  EXPECT_FALSE(shapes.top.empty());
  expectDefaultEnclosures(wire);
  for (auto* via : placedVias(wire)) {
    for (auto* box : via->getBlockVia()->getBoxes()) {
      if (box->getTechLayer() == m(2)) {
        EXPECT_GE(box->getBox().dx(), kMinWidth);
      }
    }
  }
}

TEST_F(TestConnect, MakeViaRejectsAStackWithInsufficientOuterEnclosure)
{
  addGenerateRule(1, "RULE12");
  addGenerateRule(2, "RULE23");
  Connect connect(grid_, m(1), m(3));
  odb::dbSWire* wire = makeWire();
  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(3, odb::Rect(2000, 1000, 2060, 1200)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  EXPECT_TRUE(placedVias(wire).empty());
}

// Split cuts on an intermediate layer place one single-cut via per pitch, and
// a staggered split offsets the ground net's cuts by half a pitch so they
// interleave with the power net's.
TEST_F(TestConnect, MakeViaStaggersSplitCutsOnTheGroundNet)
{
  addGenerateRule(1, "RULE12");
  addGenerateRule(2, "RULE23");
  Connect connect(grid_, m(1), m(3));
  odb::PtrMap<odb::dbTechLayer, Connect::SplitCut> splits;
  splits[m(2)] = {.pitch = 200, .stagger = true};
  connect.setSplitCuts(splits);

  auto cut_positions = [&](odb::dbNet* net) {
    odb::dbSWire* wire = makeWire(net);
    DbVia::ViaLayerShape shapes;
    connect.makeVia(wire,
                    makeShape(1, odb::Rect(0, 1000, 5000, 1600), net),
                    makeShape(3, odb::Rect(2000, 1000, 2600, 1600), net),
                    odb::dbWireShapeType::STRIPE,
                    shapes);
    std::set<int> xs;
    for (odb::dbSBox* via : placedVias(wire)) {
      if (via->getBlockVia()->getViaParams().getCutLayer() == stack_.cuts[0]) {
        xs.insert(via->getViaXY().x());
      }
    }
    return xs;
  };

  const std::set<int> power = cut_positions(power_);
  const std::set<int> ground = cut_positions(ground_);
  ASSERT_GT(power.size(), 1u);
  ASSERT_EQ(ground.size(), power.size());
  EXPECT_EQ(*std::next(power.begin()) - *power.begin(), 200);
  EXPECT_EQ(*ground.begin() - *power.begin(), 100);
}

// -------- Fixed vias and filtering --------

// A fixed generate rule is the only rule used, even when a better one, or a
// tech via, is available.
TEST_F(TestConnect, AFixedGenerateRuleIsTheOnlyRuleUsed)
{
  odb::dbTechViaGenerateRule* small = addGenerateRule(1, "SMALL", 30);
  addGenerateRule(1, "BIG");
  addTechVia(1, "VIA12");
  Connect connect(grid_, m(1), m(2));
  connect.addFixedVia(small);
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 1u);
  ASSERT_NE(vias[0]->getBlockVia(), nullptr);
  EXPECT_EQ(vias[0]->getBlockVia()->getViaGenerateRule(), small);
}

// A fixed tech via is the only via used, even when a generate rule is
// available.
TEST_F(TestConnect, AFixedTechViaIsTheOnlyViaUsed)
{
  addGenerateRule(1, "RULE12");
  addTechVia(1, "VIA12_A");
  odb::dbTechVia* fixed = addTechVia(1, "VIA12_B");
  Connect connect(grid_, m(1), m(2));
  connect.addFixedVia(fixed);
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 1u);
  EXPECT_EQ(vias[0]->getTechVia(), fixed);
}

// Fixing a tech via on one layer pair of a multi-layer stack leaves generate
// rules available for the remaining pairs.
TEST_F(TestConnect, FixedViaScopesSuppressionPerLayerPair)
{
  odb::dbTechVia* via12 = addTechVia(1, "VIA12");
  addGenerateRule(1, "RULE12");
  odb::dbTechViaGenerateRule* rule23 = addGenerateRule(2, "RULE23");

  Connect connect(grid_, m(1), m(3));
  connect.addFixedVia(via12);
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(3, odb::Rect(2000, 1000, 2200, 1200)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 2u);
  EXPECT_TRUE(std::ranges::any_of(
      vias, [&](odb::dbSBox* v) { return v->getTechVia() == via12; }));
  ASSERT_EQ(block()->getVias().size(), 1u);
  EXPECT_EQ((*block()->getVias().begin())->getViaGenerateRule(), rule23);
}

// Mirror case: fixing a generate rule on one layer pair leaves tech vias
// available for the remaining pairs.
TEST_F(TestConnect, FixedGenerateRuleScopesSuppressionPerLayerPair)
{
  odb::dbTechVia* via12 = addTechVia(1, "VIA12");
  addTechVia(2, "VIA23");
  odb::dbTechViaGenerateRule* rule23 = addGenerateRule(2, "RULE23");

  Connect connect(grid_, m(1), m(3));
  connect.addFixedVia(rule23);
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(3, odb::Rect(2000, 1000, 2200, 1200)),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 2u);
  EXPECT_TRUE(std::ranges::any_of(
      vias, [&](odb::dbSBox* v) { return v->getTechVia() == via12; }));
  ASSERT_EQ(block()->getVias().size(), 1u);
  EXPECT_EQ((*block()->getVias().begin())->getViaGenerateRule(), rule23);
}

// A generate rule has to describe exactly a bottom metal, a cut and a top
// metal to be used; one missing its cut layer is ignored.
TEST_F(TestConnect, AGenerateRuleWithoutThreeLayersIsIgnored)
{
  auto* partial = odb::dbTechViaGenerateRule::create(tech(), "PARTIAL", false);
  odb::dbTechViaLayerRule::create(tech(), partial, m(1));
  odb::dbTechViaLayerRule::create(tech(), partial, m(2));
  odb::dbTechVia* tech_via = addTechVia(1, "VIA12");
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();

  DbVia::ViaLayerShape shapes;
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  makeShape(2, kM2Strap),
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 1u);
  EXPECT_EQ(vias[0]->getTechVia(), tech_via);
}

// filterVias drops every generate rule and tech via whose name matches.
TEST_F(TestConnect, FilterViasDropsMatchingRulesAndVias)
{
  odb::dbTechViaGenerateRule* small = addGenerateRule(1, "SMALL", 30);
  addGenerateRule(1, "BIG");
  Connect generate(grid_, m(1), m(2));
  generate.filterVias("BIG");

  DbVia::ViaLayerShape shapes;
  generate.makeVia(makeWire(),
                   makeShape(1, kM1Strap),
                   makeShape(2, kM2Strap),
                   odb::dbWireShapeType::STRIPE,
                   shapes);
  ASSERT_EQ(block()->getVias().size(), 1u);
  EXPECT_EQ((*block()->getVias().begin())->getViaGenerateRule(), small);

  addTechVia(2, "VIA23_A");
  odb::dbTechVia* kept = addTechVia(2, "VIA23_B");
  Connect tech_vias(grid_, m(2), m(3));
  tech_vias.filterVias("_A$");
  odb::dbSWire* wire = makeWire();
  tech_vias.makeVia(wire,
                    makeShape(2, kM2Strap),
                    makeShape(3, kM1Strap),
                    odb::dbWireShapeType::STRIPE,
                    shapes);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 1u);
  EXPECT_EQ(vias[0]->getTechVia(), kept);
}

// -------- Failure reporting --------

// recordFailedVias files a marker per failed via under a category per
// reason, except for vias only waiting on a recheck. Recording again reuses
// the categories.
TEST_F(TestConnect, RecordFailedViasFilesAMarkerPerReason)
{
  Connect connect(grid_, m(1), m(2));
  const odb::Rect area(0, 0, 100, 100);
  for (const FailedViaReason reason : {
           FailedViaReason::kObstructed,
           FailedViaReason::kOverlapping,
           FailedViaReason::kBuild,
           FailedViaReason::kRipup,
           FailedViaReason::kRecheck,
           FailedViaReason::kOther,
       }) {
    connect.addFailedVia(reason, area, power_);
  }
  connect.recordFailedVias();
  connect.recordFailedVias();

  for (const char* reason :
       {"Obstructed", "Overlapping", "Build", "Ripup", "Other"}) {
    odb::dbMarkerCategory* category = failures(reason);
    ASSERT_NE(category, nullptr) << reason;
    EXPECT_EQ(category->getMarkerCount(), 2) << reason;
  }
  EXPECT_EQ(failures("Recheck"), nullptr);
}

// Markers stop at the category's limit.
TEST_F(TestConnect, RecordFailedViasStopsAtTheCategoryLimit)
{
  Connect connect(grid_, m(1), m(2));
  connect.addFailedVia(
      FailedViaReason::kBuild, odb::Rect(0, 0, 10, 10), power_);
  connect.addFailedVia(
      FailedViaReason::kBuild, odb::Rect(20, 0, 30, 10), power_);
  odb::dbMarkerCategory* tool = odb::dbMarkerCategory::create(block(), "PDN");
  odb::dbMarkerCategory* via = odb::dbMarkerCategory::createOrGet(tool, "Via");
  odb::dbMarkerCategory::createOrGet(via, "Build - grid - M1 -> M2")
      ->setMaxMarkers(1);

  connect.recordFailedVias();
  EXPECT_EQ(failures("Build")->getMarkerCount(), 1);
}

// clearShapes forgets the failures recorded so far.
TEST_F(TestConnect, ClearShapesForgetsTheFailures)
{
  Connect connect(grid_, m(1), m(2));
  connect.addFailedVia(
      FailedViaReason::kBuild, odb::Rect(0, 0, 10, 10), power_);
  connect.clearShapes();
  connect.recordFailedVias();
  EXPECT_EQ(block()->findMarkerCategory("PDN"), nullptr);
}

// A dummy via standing in for one that could not be built reports it as a
// build failure when asked to.
TEST_F(TestConnect, ADummyViaRecordsABuildFailure)
{
  Connect connect(grid_, m(1), m(2));
  DbGenerateDummyVia dummy(&connect,
                           odb::Rect(-50, -50, 50, 50),
                           m(1),
                           m(2),
                           /*add_report=*/true,
                           "");
  dummy.generate(block(),
                 makeWire(),
                 odb::dbWireShapeType::STRIPE,
                 1000,
                 1000,
                 {},
                 getLogger());
  connect.recordFailedVias();

  odb::dbMarkerCategory* category = failures("Build");
  ASSERT_NE(category, nullptr);
  EXPECT_EQ(category->getMarkerCount(), 1);
}

// With the Write debug group on, printViaReport counts the vias placed from
// each definition. A via that could not be cached is not in the count.
TEST_F(TestConnect, PrintViaReportCountsThePlacedVias)
{
  addGenerateRule(1, "RULE12");
  Connect connect(grid_, m(1), m(2));
  DbVia::ViaLayerShape shapes;
  odb::dbSWire* wire = makeWire();
  for (const int x : {2000, 3000}) {
    connect.makeVia(wire,
                    makeShape(1, kM1Strap),
                    makeShape(2, odb::Rect(x, 0, x + 200, 5000)),
                    odb::dbWireShapeType::STRIPE,
                    shapes);
  }
  ShapePtr locked = makeShape(2, odb::Rect(4000, 0, 4300, 5000));
  locked->setLocked();
  connect.makeVia(wire,
                  makeShape(1, kM1Strap),
                  locked,
                  odb::dbWireShapeType::STRIPE,
                  shapes);
  ASSERT_EQ(placedVias(wire).size(), 3u);

  EXPECT_TRUE(captureLog([&] { connect.printViaReport(); }).empty());

  getLogger()->setDebugLevel(utl::PDN, "Write", 2);
  const std::string report = captureLog([&] { connect.printViaReport(); });
  EXPECT_THAT(report,
              ::testing::HasSubstr("Vias (grid) from M1 -> M2: 1 types"));
  EXPECT_THAT(report, ::testing::HasSubstr("Via \"RULE12\": 2"));
}

// -------- Via --------

// A via knows its net, area, shapes and connect rule, and takes its layers
// from the connect rule.
TEST_F(TestConnect, ViaAccessorsReflectItsConnectAndShapes)
{
  Connect connect(grid_, m(1), m(3));
  ShapePtr lower = makeShape(1, kM1Strap);
  ShapePtr upper = makeShape(3, kM1Strap);
  const odb::Rect area(2000, 1000, 2200, 1200);
  Via via(&connect, power_, area, lower, upper);

  EXPECT_EQ(via.getNet(), power_);
  EXPECT_EQ(via.getArea(), area);
  EXPECT_EQ(via.getConnect(), &connect);
  EXPECT_EQ(via.getGrid(), grid_);
  EXPECT_EQ(via.getLowerLayer(), m(1));
  EXPECT_EQ(via.getUpperLayer(), m(3));
  EXPECT_EQ(via.getLowerShape(), lower);
  EXPECT_EQ(via.getUpperShape(), upper);
  EXPECT_TRUE(via.containsIntermediateLayer(m(2)));
  EXPECT_FALSE(via.containsIntermediateLayer(m(1)));
  EXPECT_FALSE(via.isFailed());

  ShapePtr other = makeShape(1, kM1Strap);
  via.setLowerShape(other);
  via.setUpperShape(other);
  EXPECT_EQ(via.getLowerShape(), other);
  EXPECT_EQ(via.getUpperShape(), other);
}

// The display text names the net, the layers and the grid.
TEST_F(TestConnect, ViaDisplayTextNamesTheNetLayersAndGrid)
{
  Connect connect(grid_, m(1), m(2));
  Via via(&connect, power_, odb::Rect(0, 0, 100, 100), nullptr, nullptr);
  EXPECT_EQ(via.getDisplayText(), "VDD:M1:M2:grid");

  connect.setGrid(nullptr);
  EXPECT_EQ(via.getDisplayText(), "VDD:M1:M2:");
}

// A via is valid only while it has both of its shapes; removing either one,
// but not an unrelated shape, invalidates it.
TEST_F(TestConnect, ViaRemoveShapeInvalidatesIt)
{
  Connect connect(grid_, m(1), m(2));
  ShapePtr lower = makeShape(1, kM1Strap);
  ShapePtr upper = makeShape(2, kM2Strap);
  ShapePtr unrelated = makeShape(1, kM1Strap);
  const odb::Rect area(0, 0, 100, 100);

  Via lower_removed(&connect, power_, area, lower, upper);
  EXPECT_TRUE(lower_removed.isValid());
  lower_removed.removeShape(unrelated.get());
  EXPECT_TRUE(lower_removed.isValid());
  lower_removed.removeShape(lower.get());
  EXPECT_FALSE(lower_removed.isValid());
  EXPECT_EQ(lower_removed.getLowerShape(), nullptr);

  Via upper_removed(&connect, power_, area, lower, upper);
  upper_removed.removeShape(upper.get());
  EXPECT_FALSE(upper_removed.isValid());
  EXPECT_EQ(upper_removed.getUpperShape(), nullptr);
}

// copy() makes an independent via with the same connect, net, area and
// shapes.
TEST_F(TestConnect, ViaCopyKeepsEverything)
{
  Connect connect(grid_, m(1), m(2));
  ShapePtr lower = makeShape(1, kM1Strap);
  ShapePtr upper = makeShape(2, kM2Strap);
  const odb::Rect area(2000, 1000, 2200, 1200);
  const Via via(&connect, power_, area, lower, upper);

  const std::unique_ptr<Via> copy(via.copy());
  EXPECT_EQ(copy->getConnect(), &connect);
  EXPECT_EQ(copy->getNet(), power_);
  EXPECT_EQ(copy->getArea(), area);
  EXPECT_EQ(copy->getLowerShape(), lower);
  EXPECT_EQ(copy->getUpperShape(), upper);
}

// Vias compare their layer ranges through their connect rules.
TEST_F(TestConnect, ViaOverlapsAndStartsBelowFollowTheirConnects)
{
  Connect low(grid_, m(1), m(2));
  Connect high(grid_, m(3), m(4));
  Connect spanning(grid_, m(2), m(3));
  const odb::Rect area(0, 0, 100, 100);
  auto via_on = [&](Connect& connect) {
    return std::make_shared<Via>(&connect, power_, area, nullptr, nullptr);
  };

  EXPECT_TRUE(via_on(low)->startsBelow(via_on(high)));
  EXPECT_FALSE(via_on(high)->startsBelow(via_on(low)));
  EXPECT_FALSE(via_on(low)->overlaps(via_on(high)));
  EXPECT_TRUE(via_on(low)->overlaps(via_on(spanning)));
}

// convertVectorToTree moves the vias into a tree indexed by their areas.
TEST_F(TestConnect, ViaConvertVectorToTreeIndexesByArea)
{
  Connect connect(grid_, m(1), m(2));
  std::vector<ViaPtr> vias;
  for (const int x : {0, 1000}) {
    vias.push_back(std::make_shared<Via>(
        &connect, power_, odb::Rect(x, 0, x + 100, 100), nullptr, nullptr));
  }
  const ViaPtr second = vias[1];

  const Via::ViaTree tree = Via::convertVectorToTree(vias);
  EXPECT_TRUE(vias.empty());
  EXPECT_EQ(tree.size(), 2u);
  std::vector<ViaPtr> found;
  tree.query(bgi::intersects(odb::Rect(950, 0, 1050, 50)),
             std::back_inserter(found));
  EXPECT_THAT(found, ::testing::ElementsAre(second));
}

// -------- Via::writeToDb --------

// A via whose metal reaches past the end of a strap extends the strap along
// its layer's routing direction to cover it. Shapes of different wire types
// are connected with a STRIPE via.
TEST_F(TestConnect, WriteToDbExtendsAShapeAlongItsLayer)
{
  auto* rule = addGenerateRule(1, "RULE12", 30);
  rule->getViaLayerRule(0)->setEnclosure(20, 10);
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();
  // The top landing fits the 50 overlap. The bottom needs 20 on each
  // side of a 30 cut, extending the M1 strap by 10.
  ShapePtr lower = makeShape(1,
                             odb::Rect(0, 1000, 2050, 1200),
                             power_,
                             odb::dbWireShapeType::FOLLOWPIN);
  ShapePtr upper = makeShape(2, kM2Strap);
  Via via(&connect,
          power_,
          lower->getRect().intersect(upper->getRect()),
          lower,
          upper);

  via.writeToDb(wire, block(), {});
  EXPECT_FALSE(via.isFailed());
  EXPECT_EQ(lower->getRect(), odb::Rect(0, 1000, 2060, 1200));
  EXPECT_EQ(upper->getRect(), kM2Strap);
  const std::vector<odb::dbSBox*> vias = placedVias(wire);
  ASSERT_EQ(vias.size(), 1u);
  EXPECT_EQ(vias[0]->getWireShapeType(), odb::dbWireShapeType::STRIPE);
  expectDefaultEnclosures(wire);
}

// A via whose metal would grow a shape into an obstruction is removed, and
// recorded as ripped up.
TEST_F(TestConnect, WriteToDbRipsUpAViaThatReachesAnObstruction)
{
  auto* rule = addGenerateRule(1, "RULE12", 30);
  rule->getViaLayerRule(0)->setEnclosure(20, 10);
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();
  ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 2050, 1200));
  ShapePtr upper = makeShape(2, kM2Strap);
  Via via(&connect,
          power_,
          lower->getRect().intersect(upper->getRect()),
          lower,
          upper);
  Shape::ObstructionTreeMap obstructions;
  obstructions[m(1)].insert(std::make_shared<Shape>(
      m(1), odb::Rect(2055, 1000, 2100, 1200), Shape::kObs));

  via.writeToDb(wire, block(), obstructions);
  EXPECT_TRUE(via.isFailed());
  EXPECT_TRUE(wire->getWires().empty());
  EXPECT_EQ(lower->getRect(), odb::Rect(0, 1000, 2050, 1200));
  connect.recordFailedVias();
  odb::dbMarkerCategory* category = failures("Ripup");
  ASSERT_NE(category, nullptr);
  EXPECT_EQ(category->getMarkerCount(), 1);
}

// The same for a tech via.
TEST_F(TestConnect, WriteToDbRipsUpATechViaThatReachesAnObstruction)
{
  // Unlike tst::addVia, the top metal is no wider than the cut, so the via
  // fits the M2 strap and only its bottom metal reaches past the M1 strap.
  odb::dbTechVia* tech_via = odb::dbTechVia::create(tech(), "VIA12");
  odb::dbBox::create(tech_via, m(1), -35, -35, 35, 35);
  odb::dbBox::create(tech_via, stack_.cuts[0], -25, -25, 25, 25);
  odb::dbBox::create(tech_via, m(2), -25, -25, 25, 25);
  Connect connect(grid_, m(1), m(2));
  odb::dbSWire* wire = makeWire();
  ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 2050, 1200));
  ShapePtr upper = makeShape(2, kM2Strap);
  Via via(&connect,
          power_,
          lower->getRect().intersect(upper->getRect()),
          lower,
          upper);
  Shape::ObstructionTreeMap obstructions;
  obstructions[m(1)].insert(std::make_shared<Shape>(
      m(1), odb::Rect(2055, 1000, 2100, 1200), Shape::kObs));

  via.writeToDb(wire, block(), obstructions);
  EXPECT_TRUE(via.isFailed());
  EXPECT_TRUE(wire->getWires().empty());
}

// Growing a shape across its layer's routing direction would widen it, so a
// via that needs that is removed instead -- unless the shape allows it. The
// 60 x 80 M1 shape runs against its layer.
TEST_F(TestConnect, WriteToDbRipsUpAViaThatWidensAShapeAcrossItsLayer)
{
  auto* rule = addGenerateRule(1, "RULE12");
  rule->getViaLayerRule(1)->setRect(odb::Rect(-15, -45, 15, 45));
  Connect connect(grid_, m(1), m(2));
  auto write = [&](const ShapePtr& lower, const ShapePtr& upper) {
    Via via(&connect,
            power_,
            lower->getRect().intersect(upper->getRect()),
            lower,
            upper);
    odb::dbSWire* wire = makeWire();
    via.writeToDb(wire, block(), {});
    if (!via.isFailed()) {
      expectDefaultEnclosures(wire);
    }
    return !via.isFailed();
  };

  const odb::Rect m1_stub(2000, 1000, 2060, 1080);
  EXPECT_FALSE(write(makeShape(1, m1_stub), makeShape(2, kM2Strap)));
  ShapePtr m1_widening = makeShape(1, m1_stub);
  m1_widening->setAllowsNonPreferredDirectionChange();
  EXPECT_TRUE(write(m1_widening, makeShape(2, kM2Strap)));
  EXPECT_GT(m1_widening->getRect().dy(), m1_stub.dy());
}

TEST_F(TestConnect, WriteToDbRipsUpAViaThatWidensTheUpperShapeAcrossItsLayer)
{
  auto* rule = addGenerateRule(1, "RULE12");
  rule->getViaLayerRule(1)->setRect(odb::Rect(-45, -15, 45, 15));
  Connect connect(grid_, m(1), m(2));
  const odb::Rect stub(2000, 1000, 2080, 1060);
  for (const bool allow_widening : {false, true}) {
    SCOPED_TRACE(allow_widening);
    auto lower = makeShape(1, kM1Strap);
    auto upper = makeShape(2, stub);
    if (allow_widening) {
      upper->setAllowsNonPreferredDirectionChange();
    }
    Via via(&connect, power_, lower->getRect().intersect(stub), lower, upper);
    odb::dbSWire* wire = makeWire();
    via.writeToDb(wire, block(), {});
    EXPECT_EQ(via.isFailed(), !allow_widening);
    if (allow_widening) {
      EXPECT_GT(upper->getRect().dx(), stub.dx());
      expectDefaultEnclosures(wire);
    } else {
      EXPECT_TRUE(placedVias(wire).empty());
      EXPECT_EQ(upper->getRect(), stub);
    }
  }
}

TEST_F(TestConnect, WriteToDbRejectsInsufficientEnclosureDespiteAllowedWidening)
{
  addGenerateRule(1, "RULE12");
  Connect connect(grid_, m(1), m(2));
  for (const bool narrow_lower : {true, false}) {
    SCOPED_TRACE(narrow_lower);
    auto lower = makeShape(
        1, narrow_lower ? odb::Rect(2000, 1000, 2040, 1060) : kM1Strap);
    auto upper = makeShape(
        2, narrow_lower ? kM2Strap : odb::Rect(2000, 1000, 2060, 1040));
    (narrow_lower ? lower : upper)->setAllowsNonPreferredDirectionChange();
    Via via(&connect,
            power_,
            lower->getRect().intersect(upper->getRect()),
            lower,
            upper);
    odb::dbSWire* wire = makeWire();
    via.writeToDb(wire, block(), {});
    EXPECT_TRUE(via.isFailed());
    EXPECT_TRUE(placedVias(wire).empty());
  }
}

// When no via can be built the via is marked as failed to build.
TEST_F(TestConnect, WriteToDbMarksAViaThatCannotBeBuilt)
{
  Connect connect(grid_, m(1), m(2));
  ShapePtr lower = makeShape(1, kM1Strap);
  ShapePtr upper = makeShape(2, kM2Strap);
  Via via(&connect,
          power_,
          lower->getRect().intersect(upper->getRect()),
          lower,
          upper);

  via.writeToDb(makeWire(), block(), {});
  EXPECT_TRUE(via.isFailed());
  connect.recordFailedVias();
  odb::dbMarkerCategory* category = failures("Build");
  ASSERT_NE(category, nullptr);
  EXPECT_EQ(category->getMarkerCount(), 1);
}

// Removing the bottom via of a stack would leave the rest of it hanging, so
// the whole stack goes.
TEST_F(TestConnect, WriteToDbRipsUpTheWholeStack)
{
  addGenerateRule(1, "RULE12");
  addGenerateRule(2, "RULE23");
  Connect connect(grid_, m(1), m(3));
  odb::dbSWire* wire = makeWire();
  ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 2050, 1200));
  ShapePtr upper = makeShape(3, odb::Rect(2000, 1000, 5000, 1200));
  Via via(&connect,
          power_,
          lower->getRect().intersect(upper->getRect()),
          lower,
          upper);
  Shape::ObstructionTreeMap obstructions;
  obstructions[m(1)].insert(std::make_shared<Shape>(
      m(1), odb::Rect(2055, 1000, 2100, 1200), Shape::kObs));

  via.writeToDb(wire, block(), obstructions);
  EXPECT_TRUE(via.isFailed());
  EXPECT_TRUE(wire->getWires().empty());
}

// The same when the rest of the stack is a tech via.
TEST_F(TestConnect, WriteToDbRipsUpAStackEndingInATechVia)
{
  addGenerateRule(1, "RULE12");
  addTechVia(2, "VIA23");
  Connect connect(grid_, m(1), m(3));
  odb::dbSWire* wire = makeWire();
  ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 2050, 1200));
  ShapePtr upper = makeShape(3, odb::Rect(2000, 1000, 5000, 1200));
  Via via(&connect,
          power_,
          lower->getRect().intersect(upper->getRect()),
          lower,
          upper);
  Shape::ObstructionTreeMap obstructions;
  obstructions[m(1)].insert(std::make_shared<Shape>(
      m(1), odb::Rect(2055, 1000, 2100, 1200), Shape::kObs));

  via.writeToDb(wire, block(), obstructions);
  EXPECT_TRUE(via.isFailed());
  EXPECT_TRUE(wire->getWires().empty());
}

// Parallel offset end straps only move end vias onto their own straps when
// the stack is tapered; non-tapered stacks stay concentric with no patch.
TEST_F(TestConnect, ParallelOffsetEndStrapsOnlyMoveViasWhenTapered)
{
  addGenerateRule(1, "RULE12");
  addGenerateRule(2, "RULE23");
  Connect connect(grid_, m(1), m(3));

  // Non-tapered: overlap height is 100 (>= M2 minWidth 100).
  {
    ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 5000, 1140));
    ShapePtr upper = makeShape(3, odb::Rect(0, 1040, 5000, 1180));
    Via via(&connect,
            power_,
            lower->getRect().intersect(upper->getRect()),
            lower,
            upper);
    odb::dbSWire* wire = makeWire();
    via.writeToDb(wire, block(), {});
    ASSERT_FALSE(via.isFailed());
    std::vector<odb::dbSBox*> vias = placedVias(wire);
    ASSERT_EQ(vias.size(), 2);
    EXPECT_EQ(vias[0]->getViaXY().y(), 1090);
    EXPECT_EQ(vias[1]->getViaXY().y(), 1090);
    for (odb::dbSBox* box : wire->getWires()) {
      EXPECT_NE(box->getWireShapeType(), odb::dbWireShapeType::DRCFILL);
    }
  }

  // Tapered: overlap height is 40 (< M2 minWidth 100).
  {
    ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 5000, 1100));
    ShapePtr upper = makeShape(3, odb::Rect(0, 1060, 5000, 1160));
    Via via(&connect,
            power_,
            lower->getRect().intersect(upper->getRect()),
            lower,
            upper);
    odb::dbSWire* wire = makeWire();
    via.writeToDb(wire, block(), {});
    ASSERT_FALSE(via.isFailed());
    std::vector<odb::dbSBox*> vias = placedVias(wire);
    ASSERT_EQ(vias.size(), 2);
    std::vector<int> ys{vias[0]->getViaXY().y(), vias[1]->getViaXY().y()};
    std::ranges::sort(ys);
    EXPECT_EQ(ys, (std::vector<int>{1060, 1100}));
  }
}

// When shifting parallel end vias onto their own strap centerlines separates
// the shared-layer pads so they no longer overlap, the stack is ripped up and
// marked failed instead of leaving a silent open.
TEST_F(TestConnect, ParallelOffsetEndStrapsRipUpWhenSharedLayerPadsDoNotOverlap)
{
  addGenerateRule(1, "RULE12");
  addGenerateRule(2, "RULE23");
  m(2)->setMinWidth(150);
  Connect connect(grid_, m(1), m(3));

  // M1 is 1000..1200 (center 1100, pad y 1065..1135).  For upper_y_min of
  // 1100, 1080, and 1070 the M3 via lands at 1200, 1180, and 1170, leaving a
  // gap of 30, 10, and 0 (edge-only touch) on M2.
  for (const int upper_y_min : {1100, 1080, 1070}) {
    SCOPED_TRACE(upper_y_min);
    ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 5000, 1200));
    ShapePtr upper
        = makeShape(3, odb::Rect(0, upper_y_min, 5000, upper_y_min + 200));
    Via via(&connect,
            power_,
            lower->getRect().intersect(upper->getRect()),
            lower,
            upper);
    odb::dbSWire* wire = makeWire();
    const std::string log
        = captureLog([&] { via.writeToDb(wire, block(), {}); });
    EXPECT_TRUE(via.isFailed());
    EXPECT_TRUE(wire->getWires().empty());
    EXPECT_THAT(log, ::testing::HasSubstr("PDN-0227"));
  }
}

// Shifting parallel end vias off-center can widen the merged metal on the
// shared layer beyond what updateSharedLayerWidths saw for concentric pads;
// recheckConstraints rejects stacks that violate width-conditioned enclosure
// rules on the upper via.
TEST_F(TestConnect,
       ParallelOffsetEndStrapsRecheckMergedSharedLayerUpperViaEnclosure)
{
  auto* r12 = addGenerateRule(1, "RULE12");
  auto* r23 = addGenerateRule(2, "RULE23");
  // 110 x 50 cut + 10 enc -> 130 x 70 M2 pad (minDXDY = 70 concentric,
  // 110 after the 40 DBU y shift between strap centers 1050 and 1090).
  r12->getViaLayerRule(1)->setRect(odb::Rect(-55, -25, 55, 25));
  r23->getViaLayerRule(1)->setRect(odb::Rect(-55, -25, 55, 25));

  auto* enc_rule = odb::dbTechLayerCutEnclosureRule::create(stack_.cuts[1]);
  enc_rule->setType(odb::dbTechLayerCutEnclosureRule::DEFAULT);
  enc_rule->setBelow(true);
  enc_rule->setWidthValid(true);
  enc_rule->setFirstOverhang(50);
  enc_rule->setSecondOverhang(50);

  for (const int rule_min_width : {120, 100}) {
    SCOPED_TRACE(rule_min_width);
    enc_rule->setMinWidth(rule_min_width);
    Connect connect(grid_, m(1), m(3));
    connect.setMaxColumns(1);
    ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 5000, 1100));
    ShapePtr upper = makeShape(3, odb::Rect(0, 1040, 5000, 1140));
    Via via(&connect,
            power_,
            lower->getRect().intersect(upper->getRect()),
            lower,
            upper);
    odb::dbSWire* wire = makeWire();
    const std::string log
        = captureLog([&] { via.writeToDb(wire, block(), {}); });
    if (rule_min_width == 120) {
      EXPECT_FALSE(via.isFailed());
      EXPECT_EQ(placedVias(wire).size(), 2u);
    } else {
      EXPECT_TRUE(via.isFailed());
      EXPECT_TRUE(wire->getWires().empty());
      EXPECT_THAT(log, ::testing::HasSubstr("PDN-0227"));
    }
  }
}

// Same merged-metal enclosure recheck for the lower via landing on the shared
// layer from below.
TEST_F(TestConnect,
       ParallelOffsetEndStrapsRecheckMergedSharedLayerLowerViaEnclosure)
{
  auto* r12 = addGenerateRule(1, "RULE12");
  auto* r23 = addGenerateRule(2, "RULE23");
  r12->getViaLayerRule(1)->setRect(odb::Rect(-55, -25, 55, 25));
  r23->getViaLayerRule(1)->setRect(odb::Rect(-55, -25, 55, 25));

  auto* enc_rule = odb::dbTechLayerCutEnclosureRule::create(stack_.cuts[0]);
  enc_rule->setType(odb::dbTechLayerCutEnclosureRule::DEFAULT);
  enc_rule->setAbove(true);
  enc_rule->setWidthValid(true);
  enc_rule->setFirstOverhang(50);
  enc_rule->setSecondOverhang(50);

  for (const int rule_min_width : {120, 100}) {
    SCOPED_TRACE(rule_min_width);
    enc_rule->setMinWidth(rule_min_width);
    Connect connect(grid_, m(1), m(3));
    connect.setMaxColumns(1);
    ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 5000, 1100));
    ShapePtr upper = makeShape(3, odb::Rect(0, 1040, 5000, 1140));
    Via via(&connect,
            power_,
            lower->getRect().intersect(upper->getRect()),
            lower,
            upper);
    odb::dbSWire* wire = makeWire();
    const std::string log
        = captureLog([&] { via.writeToDb(wire, block(), {}); });
    if (rule_min_width == 120) {
      EXPECT_FALSE(via.isFailed());
      EXPECT_EQ(placedVias(wire).size(), 2u);
    } else {
      EXPECT_TRUE(via.isFailed());
      EXPECT_TRUE(wire->getWires().empty());
      EXPECT_THAT(log, ::testing::HasSubstr("PDN-0227"));
    }
  }
}

// Shifting parallel end vias off-center also rechecks width-conditioned
// minimum-cut rules against the actual merged shared-layer metal.
TEST_F(TestConnect, ParallelOffsetEndStrapsRecheckMergedSharedLayerMinCut)
{
  auto* r12 = addGenerateRule(1, "RULE12");
  auto* r23 = addGenerateRule(2, "RULE23");
  r12->getViaLayerRule(1)->setRect(odb::Rect(-55, -25, 55, 25));
  r23->getViaLayerRule(1)->setRect(odb::Rect(-55, -25, 55, 25));

  auto* min_cut = odb::dbTechLayerMinCutRule::create(m(2));
  min_cut->setNumCuts(2);

  for (const int rule_width : {120, 100}) {
    SCOPED_TRACE(rule_width);
    min_cut->setWidth(rule_width);
    Connect connect(grid_, m(1), m(3));
    connect.setMaxColumns(1);
    ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 5000, 1100));
    ShapePtr upper = makeShape(3, odb::Rect(0, 1040, 5000, 1140));
    Via via(&connect,
            power_,
            lower->getRect().intersect(upper->getRect()),
            lower,
            upper);
    odb::dbSWire* wire = makeWire();
    const std::string log
        = captureLog([&] { via.writeToDb(wire, block(), {}); });
    if (rule_width == 120) {
      EXPECT_FALSE(via.isFailed());
      EXPECT_EQ(placedVias(wire).size(), 2u);
    } else {
      EXPECT_TRUE(via.isFailed());
      EXPECT_TRUE(wire->getWires().empty());
      EXPECT_THAT(log, ::testing::HasSubstr("PDN-0227"));
    }
  }
}

// Concentric orthogonal pads on shared layer M2 (70x170 on V1, 170x70 on V2)
// have individual minDXDY = 70 < 120, but their merged union is 170x170
// (minDXDY = 170 >= 120), which triggers updateSharedLayerWidths' rebuild loop
// across a width-120 2-cut minimum-cut rule!
TEST_F(TestConnect, UpdateSharedLayerWidthsRebuildsStackAcrossMinCutTier)
{
  auto* r12 = addGenerateRule(1, "RULE12");
  auto* r23 = addGenerateRule(2, "RULE23");
  // V1 cut 50x150 (+10 enc -> 70x170 M2 pad); V2 cut 150x50 (+10 enc -> 170x70)
  r12->getViaLayerRule(1)->setRect(odb::Rect(-25, -75, 25, 75));
  r12->getViaLayerRule(1)->setSpacing(100, 200);
  r23->getViaLayerRule(1)->setRect(odb::Rect(-75, -25, 75, 25));
  r23->getViaLayerRule(1)->setSpacing(200, 100);

  auto* min_cut = odb::dbTechLayerMinCutRule::create(m(2));
  min_cut->setWidth(120);
  min_cut->setNumCuts(2);

  ShapePtr lower = makeShape(1, odb::Rect(0, 1000, 5000, 1600));
  ShapePtr upper = makeShape(3, odb::Rect(0, 1000, 5000, 1600));
  const odb::Rect area(1000, 1000, 1600, 1600);

  // 1) When 1x1 is capped, the rebuild fails because 2 cuts are required once
  //    updateSharedLayerWidths widens shared_widths[1] to 170!
  {
    Connect capped(grid_, m(1), m(3));
    capped.setMaxRows(1);
    capped.setMaxColumns(1);
    Via via(&capped, power_, area, lower, upper);
    odb::dbSWire* wire = makeWire();
    via.writeToDb(wire, block(), {});
    EXPECT_TRUE(via.isFailed());
    EXPECT_TRUE(wire->getWires().empty());
  }

  // 2) Uncapped: rebuild succeeds and places >= 2 cuts on BOTH V1 and V2!
  {
    Connect uncapped(grid_, m(1), m(3));
    Via via(&uncapped, power_, area, lower, upper);
    odb::dbSWire* wire = makeWire();
    via.writeToDb(wire, block(), {});
    EXPECT_FALSE(via.isFailed());
    const auto vias = placedVias(wire);
    ASSERT_EQ(vias.size(), 2u);
    for (odb::dbSBox* box : vias) {
      int cuts = 0;
      if (auto* bv = box->getBlockVia()) {
        for (auto* vb : bv->getBoxes()) {
          if (vb->getTechLayer()->getType() == odb::dbTechLayerType::CUT) {
            ++cuts;
          }
        }
      }
      EXPECT_GE(cuts, 2);
    }
  }
}

// Partial ripup where stack continuity is NOT broken (broken == false),
// middle DRCFILL patch ripup when a stacked via is obstructed, and same
// dbWireShapeType (FOLLOWPIN) preservation in Via::writeToDb.
TEST_F(TestConnect,
       WriteToDbPartialRipupPreservesContinuityMiddlePatchRipupAndSameWireType)
{
  auto* r12 = addGenerateRule(1, "RULE12");
  // Wide X enclosure (200) on M1 so edge split-cut vias protrude past lower's
  // X ends while interior split-cut vias remain completely inside lower.
  r12->getViaLayerRule(0)->setEnclosure(200, 10);
  addGenerateRule(2, "RULE23");

  // 1) Partial ripup (broken == false): split-cut M1->M3 on intermediate layer
  //    M2 places multiple separate via columns; obstructing the protruding edge
  //    via on M1 rips up only the protruding via(s) while keeping the interior
  //    columns so stack continuity holds (broken == false) and emitting
  //    PDN-0195!
  {
    Connect connect(grid_, m(1), m(3));
    connect.setSplitCuts({{m(2), {.pitch = 300, .stagger = false}}});
    const odb::Rect rect(1000, 1000, 2600, 1400);
    ShapePtr probe_lower
        = makeShape(1, rect, power_, odb::dbWireShapeType::FOLLOWPIN);
    ShapePtr probe_upper
        = makeShape(3, rect, power_, odb::dbWireShapeType::FOLLOWPIN);

    // Unobstructed: lower is modifiable so check_shapes extends lower in X and
    // keeps every generated via.
    odb::dbSWire* probe_wire = makeWire();
    Via probe(&connect, power_, rect, probe_lower, probe_upper);
    probe.writeToDb(probe_wire, block(), {});
    const auto probe_vias = placedVias(probe_wire);
    ASSERT_GE(probe_vias.size(), 6u);
    EXPECT_FALSE(probe.isFailed());
    // Same wire shape type (FOLLOWPIN) preserved on written via!
    EXPECT_EQ(probe_vias[0]->getWireShapeType(),
              odb::dbWireShapeType::FOLLOWPIN);
    // Confirm the edge via actually protruded and extended probe_lower in X.
    EXPECT_LT(probe_lower->getRect().xMin(), rect.xMin());

    // Now block M1 extension just outside rect's left edge: only the protruding
    // edge via(s) are ripped up, while interior columns survive (broken=false).
    ShapePtr lower
        = makeShape(1, rect, power_, odb::dbWireShapeType::FOLLOWPIN);
    ShapePtr upper
        = makeShape(3, rect, power_, odb::dbWireShapeType::FOLLOWPIN);
    Shape::ObstructionTreeMap obs;
    const odb::Rect left_block(rect.xMin() - 300, 900, rect.xMin(), 1500);
    auto block_left = std::make_shared<Shape>(m(1), left_block, Shape::kFixed);
    block_left->setObstruction(left_block);
    obs[m(1)].insert(block_left);

    odb::dbSWire* wire = makeWire();
    Via via(&connect, power_, rect, lower, upper);
    const std::string log
        = captureLog([&] { via.writeToDb(wire, block(), obs); });
    EXPECT_THAT(log, ::testing::HasSubstr("PDN-0195"));
    EXPECT_TRUE(via.isFailed());
    EXPECT_EQ(lower->getRect(), rect);
    const auto surviving = placedVias(wire);
    EXPECT_GT(surviving.size(), 0u);
    EXPECT_LT(surviving.size(), probe_vias.size());
  }

  // 2) Middle DRCFILL patch ripup (broken == true): stacked M1->M3 where M2
  //    has a min-area rule creating a DRCFILL patch on M2; obstructing the
  //    protruding M1 pad rips up the entire stack INCLUDING the DRCFILL patch!
  {
    m(2)->setArea(200000);  // requires DRCFILL patch on intermediate M2
    Connect connect(grid_, m(1), m(3));
    connect.setMaxRows(1);
    connect.setMaxColumns(1);
    // dx=300 > dy=200 -> horizontal; single M1 pad width=460 protrudes in X.
    const odb::Rect rect(2000, 3000, 2300, 3200);
    ShapePtr ok_lower = makeShape(1, rect);
    ShapePtr ok_upper = makeShape(3, rect);

    // Confirm DRCFILL box is created when unobstructed.
    odb::dbSWire* ok_wire = makeWire();
    Via ok_via(&connect, power_, rect, ok_lower, ok_upper);
    ok_via.writeToDb(ok_wire, block(), {});
    EXPECT_FALSE(ok_via.isFailed());
    int drcfill_cnt = 0;
    for (auto* box : ok_wire->getWires()) {
      if (!box->isVia()
          && box->getWireShapeType() == odb::dbWireShapeType::DRCFILL) {
        ++drcfill_cnt;
      }
    }
    EXPECT_GT(drcfill_cnt, 0);

    // Obstruct M1 around rect -> bottom via ripped up -> broken == true ->
    // entire stack INCLUDING the M2 DRCFILL patch is ripped up!
    ShapePtr fail_lower = makeShape(1, rect);
    ShapePtr fail_upper = makeShape(3, rect);
    Shape::ObstructionTreeMap obs;
    const odb::Rect block_rect(
        rect.xMin() - 300, 2900, rect.xMax() + 300, 3300);
    auto m1_obs = std::make_shared<Shape>(m(1), block_rect, Shape::kFixed);
    m1_obs->setObstruction(block_rect);
    obs[m(1)].insert(m1_obs);

    odb::dbSWire* fail_wire = makeWire();
    Via fail_via(&connect, power_, rect, fail_lower, fail_upper);
    const std::string log
        = captureLog([&] { fail_via.writeToDb(fail_wire, block(), obs); });
    EXPECT_THAT(log, ::testing::HasSubstr("PDN-0195"));
    EXPECT_TRUE(fail_via.isFailed());
    EXPECT_TRUE(fail_wire->getWires().empty());
    m(2)->setArea(0);
  }
}

// Tiny overlap snapped to inverted rect, square shapes (must_fit_x && y),
// cache sharing/isolation/clearShapes, filterVias(".*"), horizontal split-cut
// Y-stagger, and getMaxEnclosureFromCutLayer via generate_via_rules_.
TEST_F(TestConnect,
       TinyOverlapSquareShapesCacheFilterHorizontalSplitAndGenRuleMaxEnc)
{
  auto* r12 = addGenerateRule(1, "RULE12");
  r12->getViaLayerRule(0)->setEnclosure(60, 60);
  addGenerateRule(2, "RULE23");
  addGenerateRule(3, "RULE34");

  // 1) Tiny overlap [1001..1009] on mfg_grid=5 snaps to inverted [1010..1000]
  //    -> makeVia handles cleanly without placing any via.
  {
    Connect connect(grid_, m(1), m(2));
    ShapePtr lo = makeShape(1, odb::Rect(0, 1001, 2000, 1009));
    ShapePtr hi = makeShape(2, odb::Rect(1001, 0, 1009, 2000));
    DbVia::ViaLayerShape shapes;
    odb::dbSWire* wire = makeWire();
    connect.makeVia(wire, lo, hi, odb::dbWireShapeType::STRIPE, shapes);
    EXPECT_TRUE(placedVias(wire).empty());
  }

  // 2) Square shapes (both !isHorizontal && !isVertical -> must_fit_x && y) +
  //    filterVias(".*") clears cache and prevents any via creation.
  {
    Connect connect(grid_, m(1), m(2));
    ShapePtr sq1 = makeShape(1, odb::Rect(2000, 2000, 2300, 2300));
    ShapePtr sq2 = makeShape(2, odb::Rect(2000, 2000, 2300, 2300));
    DbVia::ViaLayerShape shapes;
    odb::dbSWire* wire = makeWire();
    connect.makeVia(wire, sq1, sq2, odb::dbWireShapeType::STRIPE, shapes);
    EXPECT_EQ(placedVias(wire).size(), 1u);

    // clearShapes clears via cache; filterVias(".*") rejects all rules.
    connect.clearShapes();
    connect.filterVias(".*");
    odb::dbSWire* wire2 = makeWire();
    DbVia::ViaLayerShape shapes2;
    connect.makeVia(wire2, sq1, sq2, odb::dbWireShapeType::STRIPE, shapes2);
    EXPECT_TRUE(placedVias(wire2).empty());
  }

  // 3) Horizontal split-cut Y-stagger on M3 (M2->M4) isolates VDD vs VSS cache
  //    entries so ground is staggered along Y relative to power!
  {
    Connect connect(grid_, m(2), m(4));
    connect.setSplitCuts({{m(3), {.pitch = 400, .stagger = true}}});
    ShapePtr lo_p = makeShape(2, odb::Rect(1000, 0, 1400, 5000), power_);
    ShapePtr hi_p = makeShape(4, odb::Rect(1000, 0, 1400, 5000), power_);
    ShapePtr lo_g = makeShape(2, odb::Rect(1000, 0, 1400, 5000), ground_);
    ShapePtr hi_g = makeShape(4, odb::Rect(1000, 0, 1400, 5000), ground_);
    odb::dbSWire* wp = makeWire(power_);
    odb::dbSWire* wg = makeWire(ground_);
    DbVia::ViaLayerShape sp;
    DbVia::ViaLayerShape sg;
    connect.makeVia(wp, lo_p, hi_p, odb::dbWireShapeType::STRIPE, sp);
    connect.makeVia(wg, lo_g, hi_g, odb::dbWireShapeType::STRIPE, sg);
    std::set<int> yp;
    std::set<int> yg;
    for (auto* v : placedVias(wp)) {
      yp.insert(v->getViaXY().y());
    }
    for (auto* v : placedVias(wg)) {
      yg.insert(v->getViaXY().y());
    }
    ASSERT_FALSE(yp.empty());
    ASSERT_FALSE(yg.empty());
    EXPECT_NE(yp, yg);
    // Ground split-cut vias are staggered by exactly pitch_y / 2 = 200 DBU.
    EXPECT_EQ(std::abs(*yg.begin() - *yp.begin()), 200);
  }

  // 4) getMaxEnclosureFromCutLayer generate_via_rules_ loop: r12 has 60
  //    enclosure on M1/V1 -> stackRects expands candidate rects using r12!
  {
    TestableConnect tc(grid_, m(1), m(3));
    const auto rects = stackRects(
        tc, odb::Rect(0, 1000, 5000, 1200), odb::Rect(0, 1000, 5000, 1200));
    ASSERT_EQ(rects.size(), 3u);
    EXPECT_FALSE(rects[1].empty());
  }
}

// End-to-end odb::lefin round-trip parsing VIARULE GENERATE + LEF58_CUTCLASS +
// LEF58_MINIMUMCUT + LEF58_ENCLOSURE and placing a multi-cut via via Connect.
TEST_F(TestConnect, ConnectFromLefRoundTrip)
{
  const std::string lef = R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

PROPERTYDEFINITIONS
  LAYER LEF58_CUTCLASS STRING ;
  LAYER LEF58_ENCLOSURE STRING ;
  LAYER LEF58_MINIMUMCUT STRING ;
END PROPERTYDEFINITIONS

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.05 ;
  PROPERTY LEF58_CUTCLASS "CUTCLASS VA WIDTH 0.05 LENGTH 0.05 ;" ;
  PROPERTY LEF58_ENCLOSURE "ENCLOSURE CUTCLASS VA 0.02 0.02 ;" ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
  PROPERTY LEF58_MINIMUMCUT "MINIMUMCUT CUTCLASS VA 2 WIDTH 0.2 FROMBELOW ;" ;
END M2

VIARULE VR1 GENERATE
  LAYER M1 ; ENCLOSURE 0.02 0.02 ;
  LAYER M2 ; ENCLOSURE 0.02 0.02 ;
  LAYER V1 ; RECT -0.025 -0.025 0.025 0.025 ; SPACING 0.1 BY 0.1 ;
END VR1

END LIBRARY
)";

  const auto lef_path
      = std::filesystem::path(::testing::TempDir()) / "pdn_connect_test.lef";
  {
    std::ofstream ofs(lef_path);
    ofs << lef;
  }
  auto ldb = makeUniqueDb(getLogger());
  odb::lefin reader(
      ldb.get(), getLogger(), /*ignore_non_routing_layers=*/false);
  odb::dbTech* ltech = reader.createTech("t", lef_path.c_str());
  ASSERT_NE(ltech, nullptr);
  auto* lchip = odb::dbChip::create(ldb.get(), ltech);
  auto* lblock = odb::dbBlock::create(lchip, "top");
  lblock->setDefUnits(1000);
  lblock->setDieArea(odb::Rect(0, 0, 10000, 10000));
  lblock->setCoreArea(odb::Rect(1000, 1000, 9000, 9000));

  auto* lvdd = odb::dbNet::create(lblock, "VDD");
  lvdd->setSigType(odb::dbSigType::POWER);
  lvdd->setSpecial();
  auto* lvss = odb::dbNet::create(lblock, "VSS");
  lvss->setSigType(odb::dbSigType::GROUND);
  lvss->setSpecial();

  PdnGen lpdn(ldb.get(), getLogger());
  VoltageDomain ldom(&lpdn, lblock, lvdd, lvss, {}, getLogger());
  TestGrid lgrid(&ldom, "lg", true, {});
  auto* lm1 = ltech->findLayer("M1");
  auto* lm2 = ltech->findLayer("M2");
  Connect lconn(&lgrid, lm1, lm2);

  auto lo = std::make_shared<Shape>(
      lm1, lvdd, odb::Rect(0, 1000, 5000, 1400), odb::dbWireShapeType::STRIPE);
  auto hi = std::make_shared<Shape>(
      lm2, lvdd, odb::Rect(1000, 0, 1400, 5000), odb::dbWireShapeType::STRIPE);
  odb::dbSWire* lwire = odb::dbSWire::create(lvdd, odb::dbWireType::ROUTED);
  DbVia::ViaLayerShape lshapes;
  lconn.makeVia(lwire, lo, hi, odb::dbWireShapeType::STRIPE, lshapes);

  const auto vias = placedVias(lwire);
  ASSERT_EQ(vias.size(), 1u);
  int cut_count = 0;
  ASSERT_NE(vias[0]->getBlockVia(), nullptr);
  for (auto* vb : vias[0]->getBlockVia()->getBoxes()) {
    if (vb->getTechLayer()->getType() == odb::dbTechLayerType::CUT) {
      ++cut_count;
    }
  }
  EXPECT_GE(cut_count, 2);
}

// Non-square fixed bar vias (horizontal 120x40 vs vertical 40x120 vs square
// 40x40): Connect picks the orientation that fits the intersection's strap
// aspect ratio and maximizes cut area, falls back to the square via when
// neither bar fits, and honors LEF58 ENDSIDE enclosure on generated bar vias.
TEST_F(TestConnect,
       SelectsMatchingOrientationNonSquareBarViaAndHonorsEndsideEnclosure)
{
  // Create three fixed tech vias between M1(H) and M2(V):
  // - TV_SQ:    40x40 cut (area 1600), metal 60x60
  // - TV_BAR_H: 120x40 cut (area 4800), metal 160x60
  // - TV_BAR_V: 40x120 cut (area 4800), metal 60x160
  auto make_fixed = [&](const char* name,
                        int cut_half_x,
                        int cut_half_y,
                        int enc_x,
                        int enc_y) -> odb::dbTechVia* {
    odb::dbTechVia* tv = odb::dbTechVia::create(tech(), name);
    odb::dbBox::create(tv,
                       m(1),
                       -(cut_half_x + enc_x),
                       -(cut_half_y + enc_y),
                       cut_half_x + enc_x,
                       cut_half_y + enc_y);
    odb::dbBox::create(
        tv, stack_.cuts[0], -cut_half_x, -cut_half_y, cut_half_x, cut_half_y);
    odb::dbBox::create(tv,
                       m(2),
                       -(cut_half_x + enc_x),
                       -(cut_half_y + enc_y),
                       cut_half_x + enc_x,
                       cut_half_y + enc_y);
    return tv;
  };
  odb::dbTechVia* tv_sq = make_fixed("TV_SQ", 20, 20, 10, 10);
  odb::dbTechVia* tv_bar_h = make_fixed("TV_BAR_H", 60, 20, 20, 10);
  odb::dbTechVia* tv_bar_v = make_fixed("TV_BAR_V", 20, 60, 10, 20);

  Connect connect(grid_, m(1), m(2));
  connect.setMaxRows(1);
  connect.setMaxColumns(1);

  // Case A: Narrow horizontal M1 (dy=80) x wide vertical M2 (dx=200) ->
  // TV_BAR_V (160 tall) spills across M1's width and is rejected; TV_BAR_H
  // (160x60) fits and beats TV_SQ (area 4800 > 1600)!
  {
    ShapePtr lo = makeShape(1, odb::Rect(0, 1000, 5000, 1080));
    ShapePtr hi = makeShape(2, odb::Rect(1000, 0, 1200, 5000));
    odb::dbSWire* wire = makeWire();
    DbVia::ViaLayerShape shapes;
    connect.makeVia(wire, lo, hi, odb::dbWireShapeType::STRIPE, shapes);
    const auto vias = placedVias(wire);
    ASSERT_EQ(vias.size(), 1u);
    EXPECT_EQ(vias[0]->getTechVia(), tv_bar_h);
  }

  // Case B: Wide horizontal M1 (dy=200) x narrow vertical M2 (dx=80) ->
  // TV_BAR_H (160 wide) spills across M2's width and is rejected; TV_BAR_V
  // (60x160) fits and beats TV_SQ (area 4800 > 1600)!
  {
    ShapePtr lo = makeShape(1, odb::Rect(0, 2000, 5000, 2200));
    ShapePtr hi = makeShape(2, odb::Rect(2000, 0, 2080, 5000));
    odb::dbSWire* wire = makeWire();
    DbVia::ViaLayerShape shapes;
    connect.makeVia(wire, lo, hi, odb::dbWireShapeType::STRIPE, shapes);
    const auto vias = placedVias(wire);
    ASSERT_EQ(vias.size(), 1u);
    EXPECT_EQ(vias[0]->getTechVia(), tv_bar_v);
  }

  // Case C: Tight 80x80 intersection -> neither 160-long bar via fits across
  // the perpendicular strap width, so Connect falls back to TV_SQ!
  {
    ShapePtr lo = makeShape(1, odb::Rect(0, 3000, 5000, 3080));
    ShapePtr hi = makeShape(2, odb::Rect(3000, 0, 3080, 5000));
    odb::dbSWire* wire = makeWire();
    DbVia::ViaLayerShape shapes;
    connect.makeVia(wire, lo, hi, odb::dbWireShapeType::STRIPE, shapes);
    const auto vias = placedVias(wire);
    ASSERT_EQ(vias.size(), 1u);
    EXPECT_EQ(vias[0]->getTechVia(), tv_sq);
  }

  // Case D: Generated horizontal rectangular bar via (120x40) with LEF58
  // ENDSIDE enclosure (END=30, SIDE=10) -> Connect places a generated dbVia
  // satisfying XCutSize=120, YCutSize=40, XEnc>=30, YEnc>=10!
  {
    auto* cc
        = odb::dbTechLayerCutClassRule::create(stack_.cuts[0], "VBAR_CONN");
    cc->setWidth(40);
    cc->setLength(120);
    cc->setLengthValid(true);
    auto* enc = odb::dbTechLayerCutEnclosureRule::create(stack_.cuts[0]);
    enc->setType(odb::dbTechLayerCutEnclosureRule::ENDSIDE);
    enc->setCutClass(cc);
    enc->setFirstOverhang(30);   // END (along X for dx > dy)
    enc->setSecondOverhang(10);  // SIDE (along Y for dx > dy)

    auto* rule = addGenerateRule(1, "VR_BAR_H");
    rule->getViaLayerRule(0)->setEnclosure(10, 10);
    rule->getViaLayerRule(1)->setRect(odb::Rect(-60, -20, 60, 20));
    rule->getViaLayerRule(1)->setSpacing(180, 100);
    rule->getViaLayerRule(2)->setEnclosure(10, 10);

    Connect gen_conn(grid_, m(1), m(2));
    gen_conn.filterVias("^TV_.*");
    gen_conn.setMaxRows(1);
    gen_conn.setMaxColumns(1);

    ShapePtr lo = makeShape(1, odb::Rect(0, 4000, 5000, 4100));
    ShapePtr hi = makeShape(2, odb::Rect(4000, 0, 4220, 5000));
    odb::dbSWire* wire = makeWire();
    DbVia::ViaLayerShape shapes;
    gen_conn.makeVia(wire, lo, hi, odb::dbWireShapeType::STRIPE, shapes);
    const auto vias = placedVias(wire);
    ASSERT_EQ(vias.size(), 1u);
    ASSERT_NE(vias[0]->getBlockVia(), nullptr);
    const odb::dbViaParams params = vias[0]->getBlockVia()->getViaParams();
    EXPECT_EQ(params.getXCutSize(), 120);
    EXPECT_EQ(params.getYCutSize(), 40);
    EXPECT_GE(params.getXBottomEnclosure(), 30);
    EXPECT_GE(params.getYBottomEnclosure(), 10);
    EXPECT_GE(params.getXTopEnclosure(), 30);
    EXPECT_GE(params.getYTopEnclosure(), 10);
  }
}

}  // namespace
}  // namespace pdn

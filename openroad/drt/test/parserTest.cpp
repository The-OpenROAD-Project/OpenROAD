// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <memory>
#include <utility>

#include "db/obj/frShape.h"
#include "db/obj/frVia.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "db/tech/frViaDef.h"
#include "drt-global.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "gtest/gtest.h"
#include "io/io.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace drt {
namespace {

class DefaultViaTest : public Fixture
{
 protected:
  void SetUp() override
  {
    auto tech = design->getTech();
    addLayer(tech, "v1", odb::dbTechLayerType::CUT);
    addLayer(tech,
             "m2",
             odb::dbTechLayerType::ROUTING,
             odb::dbTechLayerDir::VERTICAL);
    router_cfg->BOTTOM_ROUTING_LAYER = 4;
    router_cfg->TOP_ROUTING_LAYER = 4;
    router_cfg->ENABLE_VIA_GEN = true;
  }

  frViaDef* makeDefaultCandidate(bool aligned = false)
  {
    auto via = std::make_unique<frViaDef>("native");
    auto lower = std::make_unique<frRect>();
    lower->setLayerNum(2);
    lower->setBBox(aligned ? odb::Rect(-20, -10, 20, 10)
                           : odb::Rect(-10, -20, 10, 20));
    via->addLayer1Fig(std::move(lower));
    auto upper = std::make_unique<frRect>();
    upper->setLayerNum(4);
    upper->setBBox(odb::Rect(-10, -20, 10, 20));
    via->addLayer2Fig(std::move(upper));
    auto cut = std::make_unique<frRect>();
    cut->setLayerNum(3);
    cut->setBBox(odb::Rect(-10, -10, 10, 10));
    via->addCutFig(std::move(cut));
    return design->getTech()->addVia(std::move(via));
  }

  void initDefaultVias()
  {
    io::Parser parser(
        db_tech->getDb(), design.get(), logger.get(), router_cfg.get());
    parser.initDefaultVias();
    EXPECT_EQ(router_cfg->BOTTOM_ROUTING_LAYER, 4);
    EXPECT_EQ(router_cfg->TOP_ROUTING_LAYER, 4);
  }
};

TEST_F(DefaultViaTest, AlignBelowRoutingFloor)
{
  const auto native = makeDefaultCandidate();
  initDefaultVias();
  const auto aligned = design->getTech()->getLayer(3)->getDefaultViaDef();
  ASSERT_NE(aligned, nullptr);
  EXPECT_NE(aligned, native);
  EXPECT_TRUE(aligned->isAddedByRouter());
  const frVia via(aligned);
  EXPECT_EQ(via.getLayer1BBox(), odb::Rect(-20, -10, 20, 10));
  EXPECT_EQ(via.getLayer2BBox(), odb::Rect(-10, -20, 10, 20));
  EXPECT_EQ(via.getCutBBox(), odb::Rect(-10, -10, 10, 10));
}

TEST_F(DefaultViaTest, RetainAlignedBelowRoutingFloor)
{
  const auto native = makeDefaultCandidate(true);
  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), native);
}

TEST_F(DefaultViaTest, RetainBelowRoutingFloorWhenGenerationDisabled)
{
  router_cfg->ENABLE_VIA_GEN = false;
  const auto native = makeDefaultCandidate();
  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), native);
}

TEST_F(DefaultViaTest, RetainAboveRoutingCeiling)
{
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 2;
  makeDefaultCandidate();
  io::Parser parser(
      db_tech->getDb(), design.get(), logger.get(), router_cfg.get());
  parser.initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(),
            design->getTech()->getVia("native"));
  EXPECT_EQ(router_cfg->BOTTOM_ROUTING_LAYER, 2);
  EXPECT_EQ(router_cfg->TOP_ROUTING_LAYER, 2);
}

TEST_F(DefaultViaTest, MissingSingleCutBelowRoutingFloor)
{
  auto via = makeDefaultCandidate();
  auto cut = std::make_unique<frRect>();
  cut->setLayerNum(3);
  cut->setBBox(odb::Rect(20, -10, 40, 10));
  via->addCutFig(std::move(cut));
  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), nullptr);
}

TEST_F(DefaultViaTest, MissingViasBelowRoutingFloor)
{
  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), nullptr);
}

class NdrSafeDistTest : public Fixture
{
 protected:
  void SetUp() override
  {
    auto tech = design->getTech();
    addLayer(tech, "v1", odb::dbTechLayerType::CUT);
    addLayer(tech,
             "m2",
             odb::dbTechLayerType::ROUTING,
             odb::dbTechLayerDir::VERTICAL);
    addLayer(tech, "v2", odb::dbTechLayerType::CUT);
    addLayer(tech,
             "m3",
             odb::dbTechLayerType::ROUTING,
             odb::dbTechLayerDir::HORIZONTAL);
    router_cfg->BOTTOM_ROUTING_LAYER = kM2;
    router_cfg->TOP_ROUTING_LAYER = kM2;
    odb::dbBlock::create(odb::dbChip::create(db_tech->getDb(), db_tech),
                         "block");
    ndr_ = odb::dbTechNonDefaultRule::create(db_tech, "ndr");
  }

  void setSpacing(const frLayerNum layer_num, const int spacing)
  {
    odb::dbTechLayer* layer
        = design->getTech()->getLayer(layer_num)->getDbLayer();
    odb::dbTechLayerRule* rule = ndr_->getLayerRule(layer);
    if (rule == nullptr) {
      rule = odb::dbTechLayerRule::create(ndr_, layer);
    }
    rule->setSpacing(spacing);
  }

  // Derives the margins of each layer from the rules.
  void initSafeDists()
  {
    io::Parser parser(
        db_tech->getDb(), design.get(), logger.get(), router_cfg.get());
    parser.setNDRs(db_tech->getDb());
    parser.initSafeDists();
  }

  // The part of a layer's ext margin that comes from the reach of its rules.
  int reach(const frLayerNum layer_num) const
  {
    return router_cfg->getExtDist(layer_num)
           - router_cfg->getDrcDist(layer_num);
  }

  static constexpr frLayerNum kM1 = 2;
  static constexpr frLayerNum kM2 = 4;
  static constexpr frLayerNum kM3 = 6;
  static constexpr int kSpacing = 1000;
  odb::dbTechNonDefaultRule* ndr_ = nullptr;
};

TEST_F(NdrSafeDistTest, IgnoreSpacingAboveTopRoutingLayer)
{
  setSpacing(kM3, 5 * kSpacing);
  initSafeDists();
  EXPECT_EQ(reach(kM3), 0);
}

TEST_F(NdrSafeDistTest, UseSpacingOnTopRoutingLayer)
{
  setSpacing(kM2, 2 * kSpacing);
  setSpacing(kM3, 5 * kSpacing);
  initSafeDists();
  EXPECT_EQ(reach(kM2), 2 * kSpacing);
  EXPECT_EQ(reach(kM3), 0);
}

TEST_F(NdrSafeDistTest, UseSpacingBelowBottomRoutingLayer)
{
  setSpacing(kM1, 3 * kSpacing);
  initSafeDists();
  EXPECT_EQ(reach(kM1), 3 * kSpacing);
}

TEST_F(NdrSafeDistTest, UseSpacingWhenTopRoutingLayerIsRaised)
{
  router_cfg->TOP_ROUTING_LAYER = kM3;
  setSpacing(kM3, 5 * kSpacing);
  initSafeDists();
  EXPECT_EQ(reach(kM3), 5 * kSpacing);
}

TEST_F(NdrSafeDistTest, SpacingOfOneLayerLeavesTheOthersAlone)
{
  setSpacing(kM2, 2 * kSpacing);
  initSafeDists();
  EXPECT_EQ(reach(kM1), 0);
  EXPECT_EQ(reach(kM2), 2 * kSpacing);
}

TEST_F(NdrSafeDistTest, LargestLayerMarginIsTheWorkerMargin)
{
  setSpacing(kM1, 3 * kSpacing);
  setSpacing(kM2, 2 * kSpacing);
  initSafeDists();
  EXPECT_EQ(router_cfg->MTSAFEDIST, router_cfg->getExtDist(kM1));
  EXPECT_GE(router_cfg->MTSAFEDIST, router_cfg->getExtDist(kM2));
}

TEST_F(NdrSafeDistTest, RectWidthAreaRuleSetsTheDrcFloor)
{
  // The layers are 100 wide, so the shortest flagged shape is 4000 long.
  makeLef58AreaConstraint(kM2, 400000, 200);
  initSafeDists();
  EXPECT_GE(router_cfg->getDrcDist(kM2), 4000);
}

TEST_F(NdrSafeDistTest, ViaOnANetSetsTheOverhang)
{
  constexpr frLayerNum kV2 = kM2 + 1;
  frViaDef* bar = makeViaDef("bar", kV2, {-300, -50}, {300, 50});
  makeVia(bar, makeNet("n1"), {0, 0});
  initSafeDists();
  EXPECT_GE(router_cfg->getDrcDist(kM2), 300);
  EXPECT_GE(router_cfg->getDrcDist(kV2), 300);
  EXPECT_GE(router_cfg->getDrcDist(kM3), 300);
}

// Loads a tech with LEF58 rules from odb into an empty design.
class RuleLoadTest : public Fixture
{
 protected:
  void SetUp() override
  {
    odb::dbBlock* block = odb::dbBlock::create(
        odb::dbChip::create(db_tech->getDb(), db_tech), "block");
    block->setDieArea(odb::Rect(0, 0, 10000, 10000));
    lower_ = db_tech->findLayer("m1");
    setUpRoutingLayer(lower_, odb::dbTechLayerDir::HORIZONTAL);
    cut_ = odb::dbTechLayer::create(db_tech, "v1", odb::dbTechLayerType::CUT);
    upper_ = odb::dbTechLayer::create(
        db_tech, "m2", odb::dbTechLayerType::ROUTING);
    setUpRoutingLayer(upper_, odb::dbTechLayerDir::VERTICAL);
    makeCutClassRule("VA", 100, 100);
    makeCutClassRule("VB", 100, 200);
    odb::dbTechVia* via = odb::dbTechVia::create(db_tech, "v1_bar");
    via->setDefault();
    odb::dbBox::create(via, lower_, -150, -150, 150, 150);
    odb::dbBox::create(via, cut_, -50, -100, 50, 100);
    odb::dbBox::create(via, upper_, -150, -150, 150, 150);
  }

  void setUpRoutingLayer(odb::dbTechLayer* layer, const odb::dbTechLayerDir dir)
  {
    layer->setDirection(dir);
    layer->setWidth(100);
    layer->setMinWidth(100);
    layer->setPitch(400);
  }

  void makeCutClassRule(const char* name, const int width, const int length)
  {
    auto* rule = odb::dbTechLayerCutClassRule::create(cut_, name);
    rule->setWidth(width);
    rule->setLengthValid(true);
    rule->setLength(length);
  }

  // Returns the loaded tech. The rules must be created before.
  frTechObject* load()
  {
    router_cfg->VERBOSE = 0;
    loaded_ = std::make_unique<frDesign>(logger.get(), router_cfg.get());
    odb::dbDatabase* db = db_tech->getDb();
    io::Parser parser(db, loaded_.get(), logger.get(), router_cfg.get());
    parser.readTechAndLibs(db);
    parser.readDesign(db);
    parser.postProcess();
    return loaded_->getTech();
  }

  odb::dbTechLayer* lower_ = nullptr;
  odb::dbTechLayer* cut_ = nullptr;
  odb::dbTechLayer* upper_ = nullptr;

 private:
  std::unique_ptr<frDesign> loaded_;
};

TEST_F(RuleLoadTest, MinimumCut)
{
  auto* rule = odb::dbTechLayerMinCutRule::create(lower_);
  rule->setNumCuts(2);
  rule->setWidth(300);
  rule->setWithinCutDistValid(true);
  rule->setWithinCutDist(70);
  rule->setFromAbove(true);
  rule->setLengthValid(true);
  rule->setLength(400);
  rule->setLengthWithinDist(500);
  auto* class_rule = odb::dbTechLayerMinCutRule::create(upper_);
  class_rule->setPerCutClass(true);
  class_rule->setCutsPerCutClass("VA", 3);
  class_rule->setCutsPerCutClass("VB", 4);
  class_rule->setWidth(600);

  frTechObject* tech = load();
  const auto& cons = tech->getLayer("m1")->getMinimumcutConstraints();
  ASSERT_EQ(cons.size(), 1);
  EXPECT_EQ(cons[0]->getNumCuts(), 2);
  EXPECT_EQ(cons[0]->getWidth(), 300);
  EXPECT_EQ(cons[0]->getCutDistance(), 70);
  EXPECT_EQ(cons[0]->getConnection(), frMinimumcutConnectionEnum::FROMABOVE);
  EXPECT_EQ(cons[0]->getLength(), 400);
  EXPECT_EQ(cons[0]->getDistance(), 500);
  // The default via of the cut layer below is of class VB.
  const auto& class_cons = tech->getLayer("m2")->getMinimumcutConstraints();
  ASSERT_EQ(class_cons.size(), 1);
  EXPECT_EQ(class_cons[0]->getNumCuts(), 4);
  EXPECT_EQ(class_cons[0]->getWidth(), 600);
  EXPECT_FALSE(class_cons[0]->hasLength());
}

TEST_F(RuleLoadTest, MetalSpacing)
{
  auto* wrong_dir = odb::dbTechLayerWrongDirSpacingRule::create(lower_);
  wrong_dir->setWrongdirSpace(120);
  wrong_dir->setPrlLength(30);
  auto* noneol = odb::dbTechLayerWrongDirSpacingRule::create(lower_);
  noneol->setWrongdirSpace(130);
  noneol->setNoneolValid(true);
  noneol->setNoneolWidth(0);
  auto* two_wires = odb::dbTechLayerTwoWiresForbiddenSpcRule::create(lower_);
  two_wires->setMinSpacing(110);
  two_wires->setMaxSpacing(140);
  two_wires->setMinSpanLength(200);
  two_wires->setMaxSpanLength(300);
  two_wires->setMaxExactSpanLength(true);
  two_wires->setPrl(10);
  auto* forbidden = odb::dbTechLayerForbiddenSpacingRule::create(lower_);
  forbidden->setForbiddenSpacing({150, 180});
  forbidden->setWidth(210);
  forbidden->setPrl(20);
  forbidden->setTwoEdges(310);

  const frLayer* layer = load()->getLayer("m1");
  const auto& wrong_dir_cons = layer->getLef58SpacingWrongDirConstraints();
  ASSERT_EQ(wrong_dir_cons.size(), 2);
  EXPECT_EQ(wrong_dir_cons[0]->getSpacing(), 120);
  EXPECT_EQ(wrong_dir_cons[0]->getPrlLength(), 30);
  EXPECT_FALSE(wrong_dir_cons[0]->getNoneolWidth().has_value());
  EXPECT_EQ(wrong_dir_cons[1]->getSpacing(), 130);
  EXPECT_EQ(wrong_dir_cons[1]->getNoneolWidth(), 0);

  ASSERT_EQ(layer->getTwoWiresForbiddenSpacingConstraints().size(), 1);
  const auto* two_wires_con
      = layer->getTwoWiresForbiddenSpacingConstraints()[0];
  EXPECT_EQ(two_wires_con->getMaxSpacing(), 140);
  EXPECT_FALSE(two_wires_con->isForbiddenSpacing(109));
  EXPECT_TRUE(two_wires_con->isForbiddenSpacing(110));
  EXPECT_TRUE(two_wires_con->isForbiddenSpacing(140));
  EXPECT_FALSE(two_wires_con->isForbiddenSpacing(141));
  EXPECT_FALSE(two_wires_con->isValidForMinSpanLength(199));
  EXPECT_TRUE(two_wires_con->isValidForMinSpanLength(201));
  EXPECT_FALSE(two_wires_con->isValidForMaxSpanLength(299));
  EXPECT_TRUE(two_wires_con->isValidForMaxSpanLength(300));
  EXPECT_FALSE(two_wires_con->isValidPrl(10));
  EXPECT_TRUE(two_wires_con->isValidPrl(11));

  ASSERT_EQ(layer->getForbiddenSpacingConstraints().size(), 1);
  const auto* forbidden_con = layer->getForbiddenSpacingConstraints()[0];
  EXPECT_EQ(forbidden_con->getMinSpc(), 150);
  EXPECT_EQ(forbidden_con->getMaxSpc(), 180);
  EXPECT_EQ(forbidden_con->getTwoEdgesWithin(), 310);
  EXPECT_TRUE(forbidden_con->isWidthValid(209));
  EXPECT_FALSE(forbidden_con->isWidthValid(210));
  EXPECT_FALSE(forbidden_con->isPrlValid(20));
  EXPECT_TRUE(forbidden_con->isPrlValid(21));
}

TEST_F(RuleLoadTest, AreaRulesAreSorted)
{
  const auto make_rule = [this](const int64_t area,
                                const int rect_width,
                                const bool except_rectangle) {
    auto* rule = odb::dbTechLayerAreaRule::create(lower_);
    rule->setArea(area);
    rule->setRectWidth(rect_width);
    rule->setExceptRectangle(except_rectangle);
  };
  constexpr int64_t kLargeArea = 5'000'000'000;
  make_rule(20000, 0, true);
  make_rule(kLargeArea, 0, false);
  make_rule(40000, 200, false);
  make_rule(30000, 200, false);

  const frLayer* layer = load()->getLayer("m1");
  const auto& cons = layer->getLef58AreaConstraints();
  ASSERT_EQ(cons.size(), 2);
  EXPECT_EQ(cons[0]->getArea(), kLargeArea);
  EXPECT_FALSE(cons[0]->isExceptRectangle());
  EXPECT_EQ(cons[1]->getArea(), 20000);
  EXPECT_TRUE(cons[1]->isExceptRectangle());
  const auto& rect_cons = layer->getLef58AreaConstraintsRectWidth();
  ASSERT_EQ(rect_cons.size(), 2);
  EXPECT_EQ(rect_cons[0]->getArea(), 30000);
  EXPECT_EQ(rect_cons[0]->getRectWidth(), 200);
  EXPECT_EQ(rect_cons[1]->getArea(), 40000);
}

TEST_F(RuleLoadTest, KeepOutZone)
{
  const auto make_rule = [this](const char* first, const char* second) {
    auto* rule = odb::dbTechLayerKeepOutZoneRule::create(cut_);
    rule->setFirstCutClass(first);
    rule->setSecondCutClass(second);
    rule->setEndSideExtension(51);
    rule->setEndForwardExtension(52);
    rule->setSideSideExtension(53);
    rule->setSideForwardExtension(54);
  };
  make_rule("VB", "");
  make_rule("VA", "VB");
  make_rule("unknown", "unknown");

  const frLayer* layer = load()->getLayer("v1");
  const int va = layer->getCutClassIdx(100, 100);
  const int vb = layer->getCutClassIdx(100, 200);
  ASSERT_NE(va, vb);
  const auto& cons = layer->getKeepOutZoneConstraints();
  ASSERT_EQ(cons.size(), 3);
  EXPECT_EQ(cons[0]->getEndSideExtension(), 51);
  EXPECT_EQ(cons[0]->getEndForwardExtension(), 52);
  EXPECT_EQ(cons[0]->getSideSideExtension(), 53);
  EXPECT_EQ(cons[0]->getSideForwardExtension(), 54);
  EXPECT_TRUE(cons[0]->isFirstCutClass(vb));
  EXPECT_FALSE(cons[0]->isFirstCutClass(va));
  EXPECT_FALSE(cons[0]->isFirstCutClass(-1));
  // With no second class, any cut counts, also one that has no class.
  EXPECT_TRUE(cons[0]->isSecondCutClass(va));
  EXPECT_TRUE(cons[0]->isSecondCutClass(-1));
  EXPECT_TRUE(cons[1]->isSecondCutClass(vb));
  EXPECT_FALSE(cons[1]->isSecondCutClass(va));
  EXPECT_FALSE(cons[1]->isSecondCutClass(-1));
  // A class the layer does not have matches no cut.
  for (const int idx : {-1, va, vb}) {
    EXPECT_FALSE(cons[2]->isFirstCutClass(idx));
    EXPECT_FALSE(cons[2]->isSecondCutClass(idx));
  }
}

TEST_F(RuleLoadTest, EnclosureAndMaxSpacing)
{
  odb::dbTechLayerCutClassRule* cut_class
      = cut_->findTechLayerCutClassRule("VB");
  const auto make_rule
      = [this, cut_class](const odb::dbTechLayerCutEnclosureRule::ENC_TYPE type,
                          const bool above) {
          auto* rule = odb::dbTechLayerCutEnclosureRule::create(cut_);
          rule->setCutClassValid(true);
          rule->setCutClass(cut_class);
          rule->setType(type);
          rule->setAbove(above);
          rule->setBelow(!above);
          rule->setMinWidth(200);
          rule->setFirstOverhang(40);
          rule->setSecondOverhang(5);
          rule->setEolWidth(90);
          rule->setEolOnly(true);
        };
  make_rule(odb::dbTechLayerCutEnclosureRule::ENDSIDE, true);
  make_rule(odb::dbTechLayerCutEnclosureRule::DEFAULT, false);
  make_rule(odb::dbTechLayerCutEnclosureRule::EOL, true);
  auto* max_spacing = odb::dbTechLayerMaxSpacingRule::create(cut_);
  max_spacing->setCutClass("VB");
  max_spacing->setMaxSpacing(700);
  auto* unknown_class = odb::dbTechLayerMaxSpacingRule::create(cut_);
  unknown_class->setCutClass("unknown");

  const frLayer* layer = load()->getLayer("v1");
  const int vb = layer->getCutClassIdx(100, 200);
  const auto above = layer->getLef58EnclosureConstraints(vb, 200, true);
  ASSERT_EQ(above.size(), 1);
  EXPECT_TRUE(above[0]->isAboveOnly());
  EXPECT_FALSE(above[0]->isBelowOnly());
  EXPECT_TRUE(above[0]->isValidOverhang(40, 5));
  EXPECT_FALSE(above[0]->isValidOverhang(5, 40));
  const auto below = layer->getLef58EnclosureConstraints(vb, 200, false);
  ASSERT_EQ(below.size(), 1);
  EXPECT_TRUE(below[0]->isValidOverhang(40, 5));
  EXPECT_TRUE(below[0]->isValidOverhang(5, 40));
  EXPECT_FALSE(below[0]->isValidOverhang(39, 5));
  const auto eol = layer->getLef58EnclosureConstraints(vb, 200, true, true);
  ASSERT_EQ(eol.size(), 1);
  EXPECT_TRUE(eol[0]->isEol());
  EXPECT_TRUE(eol[0]->isEolOnly());
  EXPECT_EQ(eol[0]->getEolLength(), 90);
  EXPECT_EQ(eol[0]->getFirstOverhang(), 40);
  EXPECT_EQ(eol[0]->getSecondOverhang(), 5);

  ASSERT_EQ(layer->getLef58MaxSpacingConstraints().size(), 1);
  EXPECT_EQ(layer->getLef58MaxSpacingConstraints()[0]->getMaxSpacing(), 700);
  EXPECT_EQ(layer->getLef58MaxSpacingConstraints()[0]->getCutClassIdx(), vb);
}

TEST_F(RuleLoadTest, MetalWidthVia)
{
  auto* rule = odb::dbMetalWidthViaMap::create(db_tech);
  rule->setCutLayer(cut_);
  rule->setViaName("v1_bar");
  rule->setBelowLayerWidthLow(100);
  rule->setBelowLayerWidthHigh(200);
  rule->setAboveLayerWidthLow(300);
  rule->setAboveLayerWidthHigh(400);

  const auto& cons = load()->getLayer("v1")->getMetalWidthViaConstraints();
  ASSERT_EQ(cons.size(), 1);
  EXPECT_EQ(cons[0]->getViaName(), "v1_bar");
  EXPECT_EQ(cons[0]->getRequiredCutBox(), odb::Rect(-50, -100, 50, 100));
  EXPECT_FALSE(cons[0]->isBelowWidth(99));
  EXPECT_TRUE(cons[0]->isBelowWidth(100));
  EXPECT_TRUE(cons[0]->isBelowWidth(200));
  EXPECT_FALSE(cons[0]->isBelowWidth(201));
  EXPECT_FALSE(cons[0]->isAboveWidth(299));
  EXPECT_TRUE(cons[0]->isAboveWidth(300));
  EXPECT_TRUE(cons[0]->isAboveWidth(400));
  EXPECT_FALSE(cons[0]->isAboveWidth(401));
}

// These rules stay loaded, but have no via to take the cut box from.
TEST_F(RuleLoadTest, MetalWidthViaWithoutVia)
{
  auto* cut_class = odb::dbMetalWidthViaMap::create(db_tech);
  cut_class->setCutLayer(cut_);
  cut_class->setViaName("v1_bar");
  cut_class->setViaCutClass(true);
  auto* unknown_via = odb::dbMetalWidthViaMap::create(db_tech);
  unknown_via->setCutLayer(cut_);
  unknown_via->setViaName("unknown");

  const auto& cons = load()->getLayer("v1")->getMetalWidthViaConstraints();
  ASSERT_EQ(cons.size(), 2);
  for (const auto* con : cons) {
    EXPECT_FALSE(con->getRequiredCutBox().has_value());
  }
}

}  // namespace
}  // namespace drt

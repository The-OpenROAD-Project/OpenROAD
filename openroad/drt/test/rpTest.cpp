// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <string>
#include <utility>

#include "db/obj/frShape.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "db/tech/frViaDef.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "gtest/gtest.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rp/FlexRP.h"

namespace drt {
namespace {

class FlexRPTest : public Fixture
{
 protected:
  void SetUp() override
  {
    frTechObject* tech = design->getTech();
    // Fixture::SetUp already creates layers:
    //   0: masterslice, 1: v0 (CUT), 2: m1 (ROUTING, H)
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
  }

  frViaDef* addViaDef(const std::string& name,
                      const frLayerNum botLayer,
                      const odb::Rect& botBox,
                      const frLayerNum cutLayer,
                      const odb::Rect& cutBox,
                      const frLayerNum topLayer,
                      const odb::Rect& topBox)
  {
    auto via = std::make_unique<frViaDef>(name);
    via->setDefault(true);
    auto bot = std::make_unique<frRect>();
    bot->setLayerNum(botLayer);
    bot->setBBox(botBox);
    via->addLayer1Fig(std::move(bot));
    auto cut = std::make_unique<frRect>();
    cut->setLayerNum(cutLayer);
    cut->setBBox(cutBox);
    via->addCutFig(std::move(cut));
    auto top = std::make_unique<frRect>();
    top->setLayerNum(topLayer);
    top->setBBox(topBox);
    via->addLayer2Fig(std::move(top));
    frViaDef* ptr = design->getTech()->addVia(std::move(via));
    design->getTech()->getLayer(cutLayer)->setDefaultViaDef(ptr);
    return ptr;
  }

  void runPrep()
  {
    frTechObject* tech = design->getTech();
    const int numLayers = tech->getTopLayerNum() + 1;
    for (frLayerNum l = tech->getBottomLayerNum(); l <= tech->getTopLayerNum();
         ++l) {
      frLayer* layer = tech->getLayer(l);
      if (layer->getType() == odb::dbTechLayerType::CUT) {
        layer->getInterLayerCutSpacingConstraintRef(false).resize(numLayers,
                                                                  nullptr);
        layer->getInterLayerCutSpacingConstraintRef(true).resize(numLayers,
                                                                 nullptr);
      }
    }
    FlexRP rp(design.get(), logger.get(), router_cfg.get());
    rp.main();
  }
};

TEST_F(FlexRPTest, Lef58MinStepVerticalAndLegacyCoexistence)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(38);
  m2->setMinWidth(38);

  // Narrow via (38x168) and wide via (76x162): step edge = 19.
  addViaDef("v1_narrow",
            2,
            odb::Rect(-84, -19, 84, 19),
            3,
            odb::Rect(-19, -19, 19, 19),
            4,
            odb::Rect(-19, -84, 19, 84));
  addViaDef("v2_wide",
            4,
            odb::Rect(-38, -81, 38, 81),
            5,
            odb::Rect(-31, -31, 31, 31),
            6,
            odb::Rect(-58, -31, 58, 31));

  // Coexisting legacy MINSTEP (minStepLength=19 == otherEdge) must not trip
  // the legacy branch assertion while LEF58_MINSTEP forbids stub < 114.
  auto legacyCon = std::make_unique<frMinStepConstraint>();
  legacyCon->setMinStepLength(19);
  m2->setMinStepConstraint(legacyCon.get());
  tech->addUConstraint(std::move(legacyCon));

  auto lef58Con = std::make_unique<frLef58MinStepConstraint>();
  lef58Con->setMinStepLength(38);
  lef58Con->setMinAdjacentLength(114);
  m2->addLef58MinStepConstraint(lef58Con.get());
  tech->addUConstraint(std::move(lef58Con));

  runPrep();

  // Top stub = d + 84 - 81 = d + 3; clean once d + 3 >= 114 -> d >= 111.
  for (const bool prevDown : {true, false}) {
    const bool currDown = !prevDown;
    EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, prevDown, currDown, false, 0));
    EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, prevDown, currDown, false, 96));
    EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, prevDown, currDown, false, 110));
    EXPECT_FALSE(
        tech->isVia2ViaForbiddenLen(1, prevDown, currDown, false, 111));
  }
}

TEST_F(FlexRPTest, Lef58MinStepHorizontalVia2Via)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(38);
  m2->setMinWidth(38);

  addViaDef("v1_narrow_h",
            2,
            odb::Rect(-19, -84, 19, 84),
            3,
            odb::Rect(-19, -19, 19, 19),
            4,
            odb::Rect(-84, -19, 84, 19));
  addViaDef("v2_wide_h",
            4,
            odb::Rect(-81, -38, 81, 38),
            5,
            odb::Rect(-31, -31, 31, 31),
            6,
            odb::Rect(-31, -58, 31, 58));

  auto lef58Con = std::make_unique<frLef58MinStepConstraint>();
  lef58Con->setMinStepLength(38);
  lef58Con->setMinAdjacentLength(114);
  m2->addLef58MinStepConstraint(lef58Con.get());
  tech->addUConstraint(std::move(lef58Con));

  runPrep();

  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, true, 0));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, true, 110));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, true, 111));
}

TEST_F(FlexRPTest, Lef58MinStepIntrinsicWideViaNotUnbounded)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(38);
  m2->setMinWidth(38);

  // Wide via side (76) is shorter than minAdjacentLength (114), so every
  // separation violates; FlexRP must not emit a bogus forbidden range.
  addViaDef("v1_narrow",
            2,
            odb::Rect(-84, -19, 84, 19),
            3,
            odb::Rect(-19, -19, 19, 19),
            4,
            odb::Rect(-19, -84, 19, 84));
  addViaDef("v2_short_wide",
            4,
            odb::Rect(-57, -38, 57, 38),
            5,
            odb::Rect(-31, -31, 31, 31),
            6,
            odb::Rect(-58, -31, 58, 31));

  auto lef58Con = std::make_unique<frLef58MinStepConstraint>();
  lef58Con->setMinStepLength(40);
  lef58Con->setMinAdjacentLength(114);
  m2->addLef58MinStepConstraint(lef58Con.get());
  tech->addUConstraint(std::move(lef58Con));

  runPrep();

  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 0));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 100));
}

TEST_F(FlexRPTest, Lef58MinStepNoAdjEolAndContainedRange)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(40);
  m2->setMinWidth(40);

  // Narrow via (40x100) sits inside wide via (152x162) for d in [0, 31];
  // for d in [32, 110] the top stub has length [1, 79] < minStepLength (80),
  // adjacent to step (56 > 30) and convex EOL (40 < 50).
  addViaDef("v1_short",
            2,
            odb::Rect(-50, -20, 50, 20),
            3,
            odb::Rect(-20, -20, 20, 20),
            4,
            odb::Rect(-20, -50, 20, 50));
  addViaDef("v2_wide",
            4,
            odb::Rect(-76, -81, 76, 81),
            5,
            odb::Rect(-31, -31, 31, 31),
            6,
            odb::Rect(-58, -31, 58, 31));

  auto lef58Con = std::make_unique<frLef58MinStepConstraint>();
  lef58Con->setMinStepLength(80);
  lef58Con->setMinAdjacentLength(30);
  lef58Con->setNoAdjEol(50);
  m2->addLef58MinStepConstraint(lef58Con.get());
  tech->addUConstraint(std::move(lef58Con));

  runPrep();

  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 0));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 31));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 32));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 110));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 111));
}

TEST_F(FlexRPTest, Lef58MinStepEqualWidthViasNotForbidden)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(38);
  m2->setMinWidth(38);

  addViaDef("v1_eq",
            2,
            odb::Rect(-84, -19, 84, 19),
            3,
            odb::Rect(-19, -19, 19, 19),
            4,
            odb::Rect(-19, -84, 19, 84));
  addViaDef("v2_eq",
            4,
            odb::Rect(-19, -84, 19, 84),
            5,
            odb::Rect(-19, -19, 19, 19),
            6,
            odb::Rect(-84, -19, 84, 19));

  auto lef58Con = std::make_unique<frLef58MinStepConstraint>();
  lef58Con->setMinStepLength(38);
  lef58Con->setMinAdjacentLength(114);
  m2->addLef58MinStepConstraint(lef58Con.get());
  tech->addUConstraint(std::move(lef58Con));

  runPrep();

  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 0));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 80));
}

TEST_F(FlexRPTest, Lef58MinStepIntrinsicRuleDoesNotSuppressOtherRules)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(38);
  m2->setMinWidth(38);

  // Narrow via (38x168) and wide via (76x162): step edge = 19, wide side = 162.
  addViaDef("v1_narrow",
            2,
            odb::Rect(-84, -19, 84, 19),
            3,
            odb::Rect(-19, -19, 19, 19),
            4,
            odb::Rect(-19, -84, 19, 84));
  addViaDef("v2_wide",
            4,
            odb::Rect(-38, -81, 38, 81),
            5,
            odb::Rect(-31, -31, 31, 31),
            6,
            odb::Rect(-58, -31, 58, 31));

  // Rule 1 has finite forbidden range [0, 110].
  auto finiteCon = std::make_unique<frLef58MinStepConstraint>();
  finiteCon->setMinStepLength(38);
  finiteCon->setMinAdjacentLength(114);
  m2->addLef58MinStepConstraint(finiteCon.get());
  tech->addUConstraint(std::move(finiteCon));

  // Rule 2 violates intrinsically at every separation (wide side 162 < 200).
  auto intrinsicCon = std::make_unique<frLef58MinStepConstraint>();
  intrinsicCon->setMinStepLength(40);
  intrinsicCon->setMinAdjacentLength(200);
  m2->addLef58MinStepConstraint(intrinsicCon.get());
  tech->addUConstraint(std::move(intrinsicCon));

  runPrep();

  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 0));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 110));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 111));
}

TEST_F(FlexRPTest, Lef58MinStepBridgeUsesDefaultWireWidth)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(60);
  m2->setMinWidth(60);

  // Both via enclosures are wider than the 60-DBU routing wire.
  addViaDef("v1_med",
            2,
            odb::Rect(-100, -50, 100, 50),
            3,
            odb::Rect(-25, -25, 25, 25),
            4,
            odb::Rect(-50, -100, 50, 100));
  addViaDef("v2_wide",
            4,
            odb::Rect(-80, -100, 80, 100),
            5,
            odb::Rect(-35, -35, 35, 35),
            6,
            odb::Rect(-100, -80, 100, 80));

  auto lef58Con = std::make_unique<frLef58MinStepConstraint>();
  lef58Con->setMinStepLength(30);
  lef58Con->setMinAdjacentLength(100);
  m2->addLef58MinStepConstraint(lef58Con.get());
  tech->addUConstraint(std::move(lef58Con));

  runPrep();

  // At d=220 the 60-DBU wire leaves a 20-DBU notch (y in [100, 120]) that
  // violates LEF58_MINSTEP. At d=300 the wire side is 100 DBU and clean.
  for (const bool prevDown : {true, false}) {
    EXPECT_TRUE(
        tech->isVia2ViaForbiddenLen(1, prevDown, !prevDown, false, 220));
    EXPECT_FALSE(
        tech->isVia2ViaForbiddenLen(1, prevDown, !prevDown, false, 300));
  }
}

TEST_F(FlexRPTest, Lef58MinStepBridgeAvoidsWideViaFalsePositive)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(38);
  m2->setMinWidth(38);

  addViaDef("v1_h",
            2,
            odb::Rect(-84, -150, 84, 150),
            3,
            odb::Rect(-19, -19, 19, 19),
            4,
            odb::Rect(-150, -84, 150, 84));
  addViaDef("v2_h",
            4,
            odb::Rect(-50, -81, 50, 81),
            5,
            odb::Rect(-19, -19, 19, 19),
            6,
            odb::Rect(-81, -50, 81, 50));

  auto lef58Con = std::make_unique<frLef58MinStepConstraint>();
  lef58Con->setMinStepLength(38);
  lef58Con->setMinAdjacentLength(300);
  m2->addLef58MinStepConstraint(lef58Con.get());
  tech->addUConstraint(std::move(lef58Con));

  runPrep();

  // With the real 38-DBU wire, d=237 leaves a 37-DBU gap (< 38) that violates
  // LEF58_MINSTEP, while d=238 and d=250 are clean (no phantom 3-DBU step).
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, true, 237));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, true, 238));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, true, 250));
}

TEST_F(FlexRPTest, Lef58MinStepBridgeUsesNdrWidth)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(20);
  m2->setMinWidth(20);

  addViaDef("down",
            2,
            odb::Rect(-30, -20, 30, 20),
            3,
            odb::Rect(-5, -5, 5, 5),
            4,
            odb::Rect(-20, -30, 20, 30));
  addViaDef("up",
            4,
            odb::Rect(-50, -50, 50, 50),
            5,
            odb::Rect(-5, -5, 5, 5),
            6,
            odb::Rect(-30, -20, 30, 20));

  auto rule = std::make_unique<frLef58MinStepConstraint>();
  rule->setMinStepLength(30);
  rule->setMinAdjacentLength(25);
  rule->setExceptRectangle(true);
  m2->addLef58MinStepConstraint(rule.get());
  tech->addUConstraint(std::move(rule));

  auto ndr = std::make_unique<frNonDefaultRule>();
  ndr->setName("wide_m2");
  ndr->setWidth(40, 1);
  frNonDefaultRule* ndrPtr = ndr.get();
  tech->addNDR(std::move(ndr));

  runPrep();

  // Default 20-DBU wire leaves a 20-DBU gap and 10-DBU shoulder at d=100.
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 100));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 140));
  // NDR 40-DBU wire matches the narrower via width, removing the notch.
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 100, ndrPtr));
}

TEST_F(FlexRPTest, LegacyMinStepIntrinsicWideViaAllowsStackedVias)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(20);
  m2->setMinWidth(20);

  addViaDef("v1_small",
            2,
            odb::Rect(-50, -10, 50, 10),
            3,
            odb::Rect(-10, -10, 10, 10),
            4,
            odb::Rect(-10, -50, 10, 50));
  addViaDef("v2_wide",
            4,
            odb::Rect(-20, -100, 20, 100),
            5,
            odb::Rect(-15, -15, 15, 15),
            6,
            odb::Rect(-50, -20, 50, 20));

  auto legacyCon = std::make_unique<frMinStepConstraint>();
  legacyCon->setMinStepLength(50);
  m2->setMinStepConstraint(legacyCon.get());
  tech->addUConstraint(std::move(legacyCon));

  runPrep();

  // Contained offsets [0, 50] introduce no new polygon edges. Legacy 1-DBU
  // padding starts the forbidden range at 50 for the first protrusion at 51.
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 0));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 25));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 49));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 50));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 151));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 152));
}

TEST_F(FlexRPTest, LegacyMinStepLongEnclosureUsesCriticalPoints)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(40);
  m2->setMinWidth(40);

  addViaDef("down",
            2,
            odb::Rect(-30, -20, 30, 20),
            3,
            odb::Rect(-5, -5, 5, 5),
            4,
            odb::Rect(-20, -50000, 20, 50000));
  addViaDef("up",
            4,
            odb::Rect(-100, -150000, 100, 150000),
            5,
            odb::Rect(-5, -5, 5, 5),
            6,
            odb::Rect(-30, -20, 30, 20));

  auto legacyCon = std::make_unique<frMinStepConstraint>();
  legacyCon->setMinStepLength(30);
  m2->setMinStepConstraint(legacyCon.get());
  tech->addUConstraint(std::move(legacyCon));

  runPrep();

  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 99999));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 100000));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 100030));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 100031));
}

TEST_F(FlexRPTest, LegacyMinStepMaxLengthFindsCleanValley)
{
  frTechObject* tech = design->getTech();
  frLayer* m2 = tech->getLayer(4);
  m2->setWidth(20);
  m2->setMinWidth(20);

  // For d in [1, 69], top run = 40 + 2*d and bottom run = 160 - 2*d, both
  // separated by 90-DBU steps >= minStepLength (80). With maxLength=120,
  // bottom violates for d <= 19 and top violates for d >= 41. With 1-DBU
  // legacy padding, [21, 39] stays clean between two forbidden intervals.
  addViaDef("down",
            2,
            odb::Rect(-20, -10, 20, 10),
            3,
            odb::Rect(-5, -5, 5, 5),
            4,
            odb::Rect(-10, -170, 10, 110));
  addViaDef("up",
            4,
            odb::Rect(-100, -100, 100, 100),
            5,
            odb::Rect(-5, -5, 5, 5),
            6,
            odb::Rect(-20, -20, 20, 20));

  auto legacyCon = std::make_unique<frMinStepConstraint>();
  legacyCon->setMinStepLength(80);
  legacyCon->setMinstepType(frMinstepTypeEnum::STEP);
  legacyCon->setMaxLength(120);
  m2->setMinStepConstraint(legacyCon.get());
  tech->addUConstraint(std::move(legacyCon));

  runPrep();

  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 20));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 21));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 30));
  EXPECT_FALSE(tech->isVia2ViaForbiddenLen(1, true, false, false, 39));
  EXPECT_TRUE(tech->isVia2ViaForbiddenLen(1, true, false, false, 40));
}

}  // namespace
}  // namespace drt

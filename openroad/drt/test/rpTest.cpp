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

}  // namespace
}  // namespace drt

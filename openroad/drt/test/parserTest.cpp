// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <string>
#include <utility>

#include "db/obj/frBlock.h"
#include "db/obj/frShape.h"
#include "db/obj/frVia.h"
#include "db/tech/frConstraint.h"
#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "drt-global.h"
#include "fixture.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "gtest/gtest.h"
#include "io/io.h"
#include "odb/db.h"
#include "odb/dbTypes.h"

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

  frViaDef* makeVia(const std::string& name,
                    const odb::Rect& lowerBox,
                    const odb::Rect& cutBox,
                    const odb::Rect& upperBox,
                    const bool isDefault,
                    const int cutClassIdx = -1)
  {
    auto via = std::make_unique<frViaDef>(name);
    via->setDefault(isDefault);
    via->setCutClassIdx(cutClassIdx);
    auto lower = std::make_unique<frRect>();
    lower->setLayerNum(2);
    lower->setBBox(lowerBox);
    via->addLayer1Fig(std::move(lower));
    auto upper = std::make_unique<frRect>();
    upper->setLayerNum(4);
    upper->setBBox(upperBox);
    via->addLayer2Fig(std::move(upper));
    auto cut = std::make_unique<frRect>();
    cut->setLayerNum(3);
    cut->setBBox(cutBox);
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

TEST_F(DefaultViaTest, PreferAlignedTechViaOverMisalignedDefault)
{
  // m1 is HORIZONTAL; set default width to 38.
  design->getTech()->getLayer(2)->setWidth(38);
  design->getTech()->getLayer(4)->setWidth(62);
  router_cfg->ENABLE_VIA_GEN = false;

  // Misaligned DEFAULT via: cross-track dy=114 > along-track dx=76 and > 38.
  makeVia("misaligned_default",
          odb::Rect(-38, -57, 38, 57),
          odb::Rect(-31, -31, 31, 31),
          odb::Rect(-31, -58, 31, 58),
          true,
          0);
  // Wider aligned DEFAULT candidate (dy=114) must not win over narrower dy=76.
  makeVia("wide_aligned_default",
          odb::Rect(-80, -57, 80, 57),
          odb::Rect(-31, -31, 31, 31),
          odb::Rect(-31, -58, 31, 58),
          true,
          0);
  // Narrower aligned non-default tech via (dy=76 < 114, dx=162 >= dy).
  const frViaDef* aligned = makeVia("narrow_aligned",
                                    odb::Rect(-81, -38, 81, 38),
                                    odb::Rect(-31, -31, 31, 31),
                                    odb::Rect(-31, -58, 31, 58),
                                    false,
                                    0);

  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), aligned);
}

TEST_F(DefaultViaTest, PreferAlignedTechViaBeforeSynthesizingRotatedVia)
{
  design->getTech()->getLayer(2)->setWidth(38);
  design->getTech()->getLayer(4)->setWidth(62);
  router_cfg->ENABLE_VIA_GEN = true;

  makeVia("misaligned_default",
          odb::Rect(-38, -57, 38, 57),
          odb::Rect(-31, -31, 31, 31),
          odb::Rect(-31, -58, 31, 58),
          true,
          0);
  const frViaDef* aligned = makeVia("narrow_aligned",
                                    odb::Rect(-81, -38, 81, 38),
                                    odb::Rect(-31, -31, 31, 31),
                                    odb::Rect(-31, -58, 31, 58),
                                    false,
                                    0);

  initDefaultVias();
  const frViaDef* chosen = design->getTech()->getLayer(3)->getDefaultViaDef();
  EXPECT_EQ(chosen, aligned);
  EXPECT_FALSE(chosen->isAddedByRouter());
}

TEST_F(DefaultViaTest, RetainDefaultViaWhenCrossTrackAtDefaultWidth)
{
  // Cross-track dy=28 equals default width=28 even though dy > dx=26.
  design->getTech()->getLayer(2)->setWidth(28);
  design->getTech()->getLayer(4)->setWidth(12);
  router_cfg->ENABLE_VIA_GEN = false;

  const frViaDef* def = makeVia("min_width_default",
                                odb::Rect(-13, -14, 13, 14),
                                odb::Rect(-6, -6, 6, 6),
                                odb::Rect(-6, -27, 6, 27),
                                true,
                                0);
  makeVia("narrower_non_default",
          odb::Rect(-14, -12, 14, 12),
          odb::Rect(-6, -6, 6, 6),
          odb::Rect(-6, -27, 6, 27),
          false,
          0);

  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), def);
}

TEST_F(DefaultViaTest, RetainAlreadyAlignedDefaultOverNarrowerNonDefault)
{
  design->getTech()->getLayer(2)->setWidth(12);
  design->getTech()->getLayer(4)->setWidth(24);
  router_cfg->ENABLE_VIA_GEN = false;

  const frViaDef* def = makeVia("aligned_default",
                                odb::Rect(-24, -7, 24, 7),
                                odb::Rect(-6, -6, 6, 6),
                                odb::Rect(-12, -13, 12, 13),
                                true,
                                0);
  makeVia("narrower_non_default",
          odb::Rect(-24, -6, 24, 6),
          odb::Rect(-6, -6, 6, 6),
          odb::Rect(-12, -13, 12, 13),
          false,
          0);

  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), def);
}

TEST_F(DefaultViaTest, RejectDifferentCutClassOrWiderAlignedCandidate)
{
  design->getTech()->getLayer(2)->setWidth(38);
  design->getTech()->getLayer(4)->setWidth(62);
  router_cfg->ENABLE_VIA_GEN = false;

  const frViaDef* def = makeVia("misaligned_default",
                                odb::Rect(-38, -57, 38, 57),
                                odb::Rect(-31, -31, 31, 31),
                                odb::Rect(-31, -58, 31, 58),
                                true,
                                0);
  // Different cut class must not replace the default via.
  makeVia("diff_cut_class",
          odb::Rect(-81, -38, 81, 38),
          odb::Rect(-20, -20, 20, 20),
          odb::Rect(-31, -58, 31, 58),
          false,
          1);
  // Same cross-track span on m1 (114 == 114) is not strictly narrower.
  makeVia("same_cross_track",
          odb::Rect(-80, -57, 80, 57),
          odb::Rect(-31, -31, 31, 31),
          odb::Rect(-31, -58, 31, 58),
          false,
          0);

  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), def);
}

TEST_F(DefaultViaTest, PreferAlignedTechViaRespectsRoutingCeiling)
{
  design->getTech()->getLayer(2)->setWidth(38);
  design->getTech()->getLayer(4)->setWidth(62);
  router_cfg->BOTTOM_ROUTING_LAYER = 2;
  router_cfg->TOP_ROUTING_LAYER = 2;
  router_cfg->ENABLE_VIA_GEN = false;

  const frViaDef* def = makeVia("misaligned_default",
                                odb::Rect(-38, -57, 38, 57),
                                odb::Rect(-31, -31, 31, 31),
                                odb::Rect(-31, -58, 31, 58),
                                true,
                                0);
  makeVia("narrow_aligned",
          odb::Rect(-81, -38, 81, 38),
          odb::Rect(-31, -31, 31, 31),
          odb::Rect(-31, -58, 31, 58),
          false,
          0);

  io::Parser parser(
      db_tech->getDb(), design.get(), logger.get(), router_cfg.get());
  parser.initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), def);
}

TEST_F(DefaultViaTest, RanksMisalignedUpperLayerBeforeAlignedLowerLayer)
{
  // m1 is HORIZONTAL (aligned), m2 is VERTICAL (misaligned default dx=114).
  design->getTech()->getLayer(2)->setWidth(38);
  design->getTech()->getLayer(4)->setWidth(62);
  router_cfg->ENABLE_VIA_GEN = false;

  makeVia("misaligned_upper_default",
          odb::Rect(-60, -25, 60, 25),
          odb::Rect(-31, -31, 31, 31),
          odb::Rect(-57, -38, 57, 38),
          true,
          0);
  // Trims aligned m1 (dy=48 < 50) but barely trims misaligned m2 (dx=112).
  makeVia("trims_aligned_lower",
          odb::Rect(-60, -24, 60, 24),
          odb::Rect(-31, -31, 31, 31),
          odb::Rect(-56, -60, 56, 60),
          false,
          0);
  // Keeps m1 at dy=50 and trims misaligned m2 down to width=62.
  const frViaDef* best = makeVia("trims_misaligned_upper",
                                 odb::Rect(-60, -25, 60, 25),
                                 odb::Rect(-31, -31, 31, 31),
                                 odb::Rect(-31, -60, 31, 60),
                                 false,
                                 0);

  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), best);
}

TEST_F(DefaultViaTest, RejectOffCenterOrRotatedUnclassedCandidate)
{
  design->getTech()->getLayer(2)->setWidth(38);
  design->getTech()->getLayer(4)->setWidth(62);
  router_cfg->ENABLE_VIA_GEN = false;

  const frViaDef* def = makeVia("misaligned_default",
                                odb::Rect(-38, -57, 38, 57),
                                odb::Rect(-20, -30, 20, 30),
                                odb::Rect(-31, -58, 31, 58),
                                true,
                                -1);
  // Off-center cut must be skipped.
  makeVia("off_center_aligned",
          odb::Rect(-71, -38, 91, 38),
          odb::Rect(-10, -30, 30, 30),
          odb::Rect(-21, -58, 41, 58),
          false,
          -1);
  // Rotated rectangular cut (dx=60, dy=40 vs 40x60) must be skipped.
  makeVia("rotated_cut_aligned",
          odb::Rect(-81, -38, 81, 38),
          odb::Rect(-30, -20, 30, 20),
          odb::Rect(-31, -58, 31, 58),
          false,
          -1);

  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), def);
}

TEST_F(DefaultViaTest, RejectAsymmetricEnclosureOrRotatedClassedCut)
{
  design->getTech()->getLayer(2)->setWidth(38);
  design->getTech()->getLayer(4)->setWidth(62);
  router_cfg->ENABLE_VIA_GEN = false;

  const frViaDef* def = makeVia("misaligned_default",
                                odb::Rect(-38, -57, 38, 57),
                                odb::Rect(-20, -30, 20, 30),
                                odb::Rect(-31, -58, 31, 58),
                                true,
                                0);
  // Cut is centered at (0, 0), but m1 enclosure is asymmetric/off-center.
  makeVia("asymmetric_enclosure_aligned",
          odb::Rect(-60, -28, 100, 48),
          odb::Rect(-20, -30, 20, 30),
          odb::Rect(-31, -58, 31, 58),
          false,
          0);
  // Same cutClassIdx (0), but rectangular cut rotated 90 degrees.
  makeVia("rotated_classed_cut_aligned",
          odb::Rect(-81, -38, 81, 38),
          odb::Rect(-30, -20, 30, 20),
          odb::Rect(-31, -58, 31, 58),
          false,
          0);

  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), def);
}

TEST_F(DefaultViaTest, OffOriginDefaultViaUsesExactBBox)
{
  // Horizontal m1 width=20. Default m1 rect (10,-17,40,18) has dx=30, dy=35
  // (misaligned), whereas frViaDef::getLayer1ShapeBox() merges (0,0) -> dx=40.
  design->getTech()->getLayer(2)->setWidth(20);
  design->getTech()->getLayer(4)->setWidth(20);
  router_cfg->ENABLE_VIA_GEN = false;

  makeVia("off_origin_misaligned_default",
          odb::Rect(10, -17, 40, 18),
          odb::Rect(15, -10, 35, 10),
          odb::Rect(15, -20, 35, 20),
          true,
          0);
  const frViaDef* aligned = makeVia("centered_aligned",
                                    odb::Rect(-20, -10, 20, 10),
                                    odb::Rect(-10, -10, 10, 10),
                                    odb::Rect(-10, -20, 10, 20),
                                    false,
                                    0);

  initDefaultVias();
  EXPECT_EQ(design->getTech()->getLayer(3)->getDefaultViaDef(), aligned);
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

TEST_F(Fixture, MinStep58CopiesSecondAdjacentLength)
{
  odb::dbDatabase* db = db_tech->getDb();
  odb::dbBlock* block
      = odb::dbBlock::create(odb::dbChip::create(db, db_tech), "top");
  block->setMinRoutingLayer(1);
  block->setMaxRoutingLayer(1);
  db_tech->setManufacturingGrid(10);
  odb::dbTechLayer* m1 = db_tech->findLayer("m1");
  ASSERT_NE(m1, nullptr);
  m1->setWidth(100);
  m1->setMinWidth(100);
  auto* rule = odb::dbTechLayerMinStepRule::create(m1);
  rule->setMinStepLength(180);
  rule->setMinAdjLength1(220);
  rule->setMinAdjLength1Valid(true);
  rule->setMinAdjLength2(40);
  rule->setMinAdjLength2Valid(true);
  auto* rule_no_adj2 = odb::dbTechLayerMinStepRule::create(m1);
  rule_no_adj2->setMinStepLength(180);
  rule_no_adj2->setMinAdjLength1(220);
  rule_no_adj2->setMinAdjLength1Valid(true);
  rule_no_adj2->setMinAdjLength2(40);
  rule_no_adj2->setMinAdjLength2Valid(false);

  frDesign parsed_design(logger.get(), router_cfg.get());
  parsed_design.setTopBlock(std::make_unique<frBlock>("top"));
  io::Parser parser(db, &parsed_design, logger.get(), router_cfg.get());
  parser.readTechAndLibs(db);

  frLayer* fr_m1 = parsed_design.getTech()->getLayer("m1");
  ASSERT_NE(fr_m1, nullptr);
  ASSERT_EQ(fr_m1->getLef58MinStepConstraints().size(), 2);
  bool saw_adj2 = false;
  bool saw_no_adj2 = false;
  for (const auto* con : fr_m1->getLef58MinStepConstraints()) {
    if (con->hasMinAdjacentLength2()) {
      EXPECT_EQ(con->getMinAdjacentLength2(), 40);
      saw_adj2 = true;
    } else {
      EXPECT_EQ(con->getMinAdjacentLength2(), -1);
      saw_no_adj2 = true;
    }
  }
  EXPECT_TRUE(saw_adj2);
  EXPECT_TRUE(saw_no_adj2);
}

class MaskedAreaFallbackTest : public Fixture
{
 protected:
  void SetUp() override
  {
    odb::dbDatabase* db = db_tech->getDb();
    odb::dbBlock* block
        = odb::dbBlock::create(odb::dbChip::create(db, db_tech), "top");
    block->setMinRoutingLayer(1);
    block->setMaxRoutingLayer(1);
    db_tech->setManufacturingGrid(10);
    m1_ = db_tech->findLayer("m1");
    ASSERT_NE(m1_, nullptr);
    m1_->setWidth(100);
    m1_->setMinWidth(100);
  }

  frLayer* parseM1()
  {
    parsed_design_ = std::make_unique<frDesign>(logger.get(), router_cfg.get());
    parsed_design_->setTopBlock(std::make_unique<frBlock>("top"));
    io::Parser parser(
        db_tech->getDb(), parsed_design_.get(), logger.get(), router_cfg.get());
    parser.readTechAndLibs(db_tech->getDb());
    return parsed_design_->getTech()->getLayer("m1");
  }

  odb::dbTechLayer* m1_{nullptr};
  std::unique_ptr<frDesign> parsed_design_;
};

TEST_F(MaskedAreaFallbackTest, PicksLargestUnconditionalMaskedRule)
{
  auto* rule1 = odb::dbTechLayerAreaRule::create(m1_);
  rule1->setArea(4896);
  rule1->setMask(1);
  auto* rule2 = odb::dbTechLayerAreaRule::create(m1_);
  rule2->setArea(5712);
  rule2->setMask(2);
  auto* rule3 = odb::dbTechLayerAreaRule::create(m1_);
  rule3->setArea(5000);
  rule3->setMask(3);

  frLayer* fr_m1 = parseM1();
  ASSERT_NE(fr_m1, nullptr);
  ASSERT_EQ(fr_m1->getLef58AreaConstraints().size(), 1);
  EXPECT_EQ(fr_m1->getLef58AreaConstraints()[0]->getODBRule()->getArea(), 5712);
  EXPECT_EQ(fr_m1->getMinArea(), 5712);
}

TEST_F(MaskedAreaFallbackTest, UnmaskedRulePreferredOverMasked)
{
  auto* masked = odb::dbTechLayerAreaRule::create(m1_);
  masked->setArea(9000);
  masked->setMask(1);
  auto* unmasked = odb::dbTechLayerAreaRule::create(m1_);
  unmasked->setArea(5000);

  frLayer* fr_m1 = parseM1();
  ASSERT_NE(fr_m1, nullptr);
  ASSERT_EQ(fr_m1->getLef58AreaConstraints().size(), 1);
  EXPECT_EQ(fr_m1->getLef58AreaConstraints()[0]->getODBRule()->getArea(), 5000);
}

TEST_F(MaskedAreaFallbackTest, SkipsConditionalMaskedRules)
{
  auto* uncond = odb::dbTechLayerAreaRule::create(m1_);
  uncond->setArea(5712);
  uncond->setMask(1);
  auto* exc_rect = odb::dbTechLayerAreaRule::create(m1_);
  exc_rect->setArea(9000);
  exc_rect->setMask(2);
  exc_rect->setExceptRectangle(true);
  auto* rect_w = odb::dbTechLayerAreaRule::create(m1_);
  rect_w->setArea(9100);
  rect_w->setMask(2);
  rect_w->setRectWidth(200);
  auto* overlap = odb::dbTechLayerAreaRule::create(m1_);
  overlap->setArea(9200);
  overlap->setMask(2);
  overlap->setOverlap(1);
  odb::dbTechLayer* trim
      = odb::dbTechLayer::create(db_tech, "m1_trim", odb::dbTechLayerType::CUT);
  auto* trimmed = odb::dbTechLayerAreaRule::create(m1_);
  trimmed->setArea(9300);
  trimmed->setMask(2);
  trimmed->setTrimLayer(trim);

  frLayer* fr_m1 = parseM1();
  ASSERT_NE(fr_m1, nullptr);
  ASSERT_EQ(fr_m1->getLef58AreaConstraints().size(), 1);
  EXPECT_EQ(fr_m1->getLef58AreaConstraints()[0]->getODBRule()->getArea(), 5712);
  EXPECT_FALSE(
      fr_m1->getLef58AreaConstraints()[0]->getODBRule()->isExceptRectangle());
}

TEST_F(MaskedAreaFallbackTest, LegacyAreaSuppressesMaskedFallback)
{
  m1_->setArea(4000);
  auto* masked = odb::dbTechLayerAreaRule::create(m1_);
  masked->setArea(9000);
  masked->setMask(1);

  frLayer* fr_m1 = parseM1();
  ASSERT_NE(fr_m1, nullptr);
  EXPECT_TRUE(fr_m1->getLef58AreaConstraints().empty());
  ASSERT_NE(fr_m1->getAreaConstraint(), nullptr);
}

TEST_F(MaskedAreaFallbackTest, RectWidthDoesNotSuppressMaskedFallback)
{
  auto* rect_w = odb::dbTechLayerAreaRule::create(m1_);
  rect_w->setArea(3000);
  rect_w->setRectWidth(200);
  auto* masked = odb::dbTechLayerAreaRule::create(m1_);
  masked->setArea(5712);
  masked->setMask(1);

  frLayer* fr_m1 = parseM1();
  ASSERT_NE(fr_m1, nullptr);
  ASSERT_EQ(fr_m1->getLef58AreaConstraintsRectWidth().size(), 1);
  ASSERT_EQ(fr_m1->getLef58AreaConstraints().size(), 1);
  EXPECT_EQ(fr_m1->getLef58AreaConstraints()[0]->getODBRule()->getArea(), 5712);
}

TEST_F(MaskedAreaFallbackTest, ExceptRectangleDoesNotSuppressMaskedFallback)
{
  auto* exc_rect = odb::dbTechLayerAreaRule::create(m1_);
  exc_rect->setArea(5000);
  exc_rect->setExceptRectangle(true);
  auto* mask1 = odb::dbTechLayerAreaRule::create(m1_);
  mask1->setArea(4896);
  mask1->setMask(1);
  auto* mask2 = odb::dbTechLayerAreaRule::create(m1_);
  mask2->setArea(5712);
  mask2->setMask(2);

  frLayer* fr_m1 = parseM1();
  ASSERT_NE(fr_m1, nullptr);
  ASSERT_EQ(fr_m1->getLef58AreaConstraints().size(), 2);
  EXPECT_EQ(fr_m1->getMinArea(), 5712);
}

}  // namespace
}  // namespace drt

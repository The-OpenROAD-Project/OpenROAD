// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <exception>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "ppl/IOPlacer.h"
#include "ppl/Parameters.h"
#include "tst/db_fixture.h"

namespace ppl {
namespace {

// A 20000 x 20000 die with one vertical layer. Its pins are 100 x 500 and go
// on the bottom edge. Each test adds the tracks it needs.
class PlacePinTest : public tst::DbFixture
{
 protected:
  PlacePinTest()
  {
    db_->setDbuPerMicron(1000);
    odb::dbTech* tech = odb::dbTech::create(db_.get(), "tech");
    tech->setManufacturingGrid(1);

    layer_
        = odb::dbTechLayer::create(tech, "M1", odb::dbTechLayerType::ROUTING);
    layer_->setDirection(odb::dbTechLayerDir::VERTICAL);
    layer_->setWidth(100);
    layer_->setMinWidth(100);
    layer_->setSpacing(100);
    layer_->setPitch(200);
    layer_->setArea(50000);

    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech);
    block_ = odb::dbBlock::create(chip, "top");
    block_->setDefUnits(1000);
    block_->setDieArea(odb::Rect(0, 0, 20000, 20000));
    track_grid_ = odb::dbTrackGrid::create(block_, layer_);
  }

  // Places a pin on the bottom edge, as close to x as it is legal.
  odb::dbBTerm* placePin(const char* name, const int x)
  {
    odb::dbBTerm* bterm = makeBTerm(block_, name);
    IOPlacer io_placer(db_.get(), &logger_);
    io_placer.placePin(bterm,
                       layer_,
                       x,
                       /*y=*/0,
                       /*width=*/0,
                       /*height=*/0,
                       /*force_to_die_bound=*/true,
                       /*placed_status=*/true);
    return bterm;
  }

  odb::dbTechLayer* layer_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  odb::dbTrackGrid* track_grid_ = nullptr;
};

TEST_F(PlacePinTest, SearchesAllTrackPatterns)
{
  // Two patterns: {3300, 8300, 13300} and {3000, 8300, 13600}. Together:
  // 3000, 3300, 8300, 13300, 13600.
  track_grid_->addGridPatternX(3300, 3, 5000);
  track_grid_->addGridPatternX(3000, 3, 5300);

  // Power stripes on the bottom edge block the tracks at 3300 and 13300.
  odb::dbNet* vdd = odb::dbNet::create(block_, "VDD");
  vdd->setSpecial();
  vdd->setSigType(odb::dbSigType::POWER);
  odb::dbSWire* swire = odb::dbSWire::create(vdd, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      swire, layer_, 3310, 0, 3420, 1000, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(
      swire, layer_, 13180, 0, 13290, 1000, odb::dbWireShapeType::STRIPE);

  // The nearest free track is below the pin: 3000, and not 8300.
  EXPECT_EQ(placePin("low", 3300)->getBBox().xCenter(), 3000);
  // The nearest free track is above the pin: 13600, and not 8300.
  EXPECT_EQ(placePin("high", 13300)->getBBox().xCenter(), 13600);
}

TEST_F(PlacePinTest, SnapsToAllTrackPatterns)
{
  // Two patterns: {3000, 8000, 13000} and {3300, 8300, 13300}.
  track_grid_->addGridPatternX(3000, 3, 5000);
  track_grid_->addGridPatternX(3300, 3, 5000);

  // The nearest track is above the request: 3300, of the second pattern,
  // and not 3000, the nearest of the first pattern.
  EXPECT_EQ(placePin("above", 3290)->getBBox().xCenter(), 3300);
  // The nearest track is below the request: 8300, of the second pattern,
  // and not 8000, the nearest of the first pattern.
  EXPECT_EQ(placePin("below", 8400)->getBBox().xCenter(), 8300);
}

TEST_F(PlacePinTest, KeepsPinsOutOfCornerAvoidance)
{
  // Tracks every 200, from 200 to 19800. The pins are 100 wide, so a pin on
  // the track at 1000 or at 19000 is exactly 950 from the end of the edge.
  track_grid_->addGridPatternX(200, 99, 200);
  odb::dbIntProperty::create(
      block_, "placer_config_io_pin_corner_avoidance", 950);

  // Pins requested at the two ends of the bottom edge.
  odb::dbBTerm* left = placePin("left", 0);
  odb::dbBTerm* right = placePin("right", 20000);

  EXPECT_EQ(left->getBBox().xMin(), 950);
  EXPECT_EQ(right->getBBox().xMax(), 20000 - 950);
}

TEST_F(PlacePinTest, AvoidsPinPlacedBefore)
{
  // Tracks every 200, from 200 to 19800.
  track_grid_->addGridPatternX(200, 99, 200);

  // A pin on the track at 1200, like the ones place_pins leaves, and a fixed
  // pin on the track at 5000.
  makeBTerm(block_,
            "placed",
            {
                .bpins = {
                    {
                        .layer_name = "M1",
                        .rect = odb::Rect(1150, 0, 1250, 500),
                        .status = odb::dbPlacementStatus::PLACED,
                    },
                },
            });
  makeBTerm(block_,
            "fixed",
            {
                .bpins = {
                    {
                        .layer_name = "M1",
                        .rect = odb::Rect(4950, 0, 5050, 500),
                        .status = odb::dbPlacementStatus::FIRM,
                    },
                },
            });

  // The placed pin is avoided. The free tracks on its two sides are as near,
  // so the higher one is used.
  EXPECT_EQ(placePin("on_placed", 1200)->getBBox().xCenter(), 1400);
  // The fixed pin is an explicit user request, like this one, and is not
  // avoided.
  EXPECT_EQ(placePin("on_fixed", 5000)->getBBox().xCenter(), 5000);
}

TEST_F(PlacePinTest, EnforcesMinWidthExceedingWidth)
{
  layer_->setMinWidth(160);
  track_grid_->addGridPatternX(200, 99, 200);

  // placePin auto-sizing uses max(WIDTH, MINWIDTH) = 160.
  odb::dbBTerm* auto_pin = placePin("auto_pin", 2000);
  EXPECT_EQ(auto_pin->getBBox().dx(), 160);
  EXPECT_EQ(auto_pin->getBBox().dy(), 314);

  // Explicit width 120 (> WIDTH 100, < MINWIDTH 160) is rejected (PPL-0034).
  odb::dbBTerm* narrow = makeBTerm(block_, "narrow");
  IOPlacer io_placer(db_.get(), &logger_);
  EXPECT_THROW(io_placer.placePin(narrow,
                                  layer_,
                                  4000,
                                  0,
                                  120,
                                  500,
                                  /*force_to_die_bound=*/true,
                                  /*placed_status=*/true),
               std::exception);

  // place_pins (initCore / computePinSize) also sizes to max(WIDTH, MINWIDTH).
  odb::dbTech* tech = layer_->getTech();
  odb::dbTechLayer* m2
      = odb::dbTechLayer::create(tech, "M2", odb::dbTechLayerType::ROUTING);
  m2->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  m2->setWidth(100);
  m2->setMinWidth(160);
  m2->setSpacing(100);
  m2->setPitch(200);
  m2->setArea(50000);
  odb::dbTrackGrid* m2_grid = odb::dbTrackGrid::create(block_, m2);
  m2_grid->addGridPatternY(200, 99, 200);

  odb::dbBTerm* p1 = makeBTerm(block_, "p1");
  odb::dbBTerm* p2 = makeBTerm(block_, "p2");
  io_placer.addVerLayer(layer_);
  io_placer.addHorLayer(m2);
  io_placer.runHungarianMatching(/*minimize_displacement=*/false);
  EXPECT_EQ(p1->getBBox().minDXDY(), 160);
  EXPECT_EQ(p2->getBBox().minDXDY(), 160);

  // User length 100 meets classic AREA 15000 (160 x 100 = 16000) but violates
  // MINWIDTH 160 -> PPL-0034.
  layer_->setArea(15000);
  m2->setArea(15000);
  IOPlacer short_len_placer(db_.get(), &logger_);
  short_len_placer.addVerLayer(layer_);
  short_len_placer.addHorLayer(m2);
  short_len_placer.getParameters()->setVerticalLength(100);
  short_len_placer.getParameters()->setHorizontalLength(100);
  EXPECT_THROW(
      short_len_placer.runHungarianMatching(/*minimize_displacement=*/false),
      std::exception);

  // Odd MINWIDTH (125) on mfg_grid 5 snaps half_width to 65 (on-grid edges).
  tech->setManufacturingGrid(5);
  layer_->setMinWidth(125);
  m2->setMinWidth(125);
  IOPlacer grid_placer(db_.get(), &logger_);
  grid_placer.addVerLayer(layer_);
  grid_placer.addHorLayer(m2);
  grid_placer.runHungarianMatching(/*minimize_displacement=*/false);
  EXPECT_EQ(p1->getBBox().minDXDY(), 130);
  EXPECT_EQ(p1->getBBox().xMin() % 5, 0);
  EXPECT_EQ(p1->getBBox().yMin() % 5, 0);
}

TEST_F(PlacePinTest, SizesPinForLef58AreaWithoutStandardArea)
{
  layer_->setArea(0);
  odb::dbTechLayerAreaRule* area_rule
      = odb::dbTechLayerAreaRule::create(layer_);
  area_rule->setArea(60000);
  track_grid_->addGridPatternX(200, 99, 200);

  odb::dbBTerm* pin = placePin("p_lef58", 2000);
  const odb::Rect box = pin->getBBox();
  EXPECT_EQ(box.dx(), 100);
  EXPECT_EQ(box.dy(), 600);
  EXPECT_GE(box.area(), 60000);
}

TEST_F(PlacePinTest, HonorsLef58AreaExemptionsAndRejectsShortUserLength)
{
  // Base AREA = 10000 is below the short-pin test area (100 * 200 = 20000),
  // so rejection below comes strictly from LEF58_AREA, while auto-sizing
  // exercises EXCEPTEDGELENGTH (300) on M1 and EXCEPTMINSIZE (100 x 350) on M2.
  layer_->setArea(10000);
  odb::dbTechLayerAreaRule* v_rule = odb::dbTechLayerAreaRule::create(layer_);
  v_rule->setArea(150000);
  v_rule->setExceptEdgeLength(300);
  track_grid_->addGridPatternX(200, 99, 200);

  odb::dbTech* tech = layer_->getTech();
  odb::dbTechLayer* m2
      = odb::dbTechLayer::create(tech, "M2", odb::dbTechLayerType::ROUTING);
  m2->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  m2->setWidth(100);
  m2->setMinWidth(100);
  m2->setSpacing(100);
  m2->setPitch(200);
  m2->setArea(10000);
  odb::dbTechLayerAreaRule* h_rule = odb::dbTechLayerAreaRule::create(m2);
  h_rule->setArea(150000);
  h_rule->setExceptMinSize({100, 350});
  odb::dbTrackGrid* m2_grid = odb::dbTrackGrid::create(block_, m2);
  m2_grid->addGridPatternY(200, 99, 200);

  odb::dbBTerm* p_edge = placePin("p_edge", 2000);
  EXPECT_EQ(p_edge->getBBox().dx(), 100);
  EXPECT_EQ(p_edge->getBBox().dy(), 300);

  odb::dbBTerm* p_minsize = makeBTerm(block_, "p_minsize");
  IOPlacer m2_placer(db_.get(), &logger_);
  m2_placer.placePin(p_minsize,
                     m2,
                     0,
                     2000,
                     /*width=*/0,
                     /*height=*/0,
                     /*force_to_die_bound=*/true,
                     /*placed_status=*/true);
  EXPECT_EQ(p_minsize->getBBox().dy(), 100);
  EXPECT_EQ(p_minsize->getBBox().dx(), 350);

  // User length 200 satisfies base AREA (20000 >= 10000) but violates
  // LEF58_AREA (150000) on both layers -> PPL-0079.
  IOPlacer short_placer(db_.get(), &logger_);
  makeBTerm(block_, "p_short");
  short_placer.addVerLayer(layer_);
  short_placer.addHorLayer(m2);
  short_placer.getParameters()->setHorizontalLength(200);
  short_placer.getParameters()->setVerticalLength(200);
  EXPECT_THROW(
      short_placer.runHungarianMatching(/*minimize_displacement=*/false),
      std::exception);
}

TEST_F(PlacePinTest, ReevaluatesLef58AreaAfterExitingBoundedEdgeWindow)
{
  // Base AREA = 50000 gives length 500 at width 100, which exits the bounded
  // EXCEPTEDGELENGTH [300, 400] window and re-activates AREA 150000 -> 1500.
  odb::dbTechLayerAreaRule* bounded_rule
      = odb::dbTechLayerAreaRule::create(layer_);
  bounded_rule->setArea(150000);
  bounded_rule->setExceptEdgeLengths({300, 400});
  track_grid_->addGridPatternX(200, 99, 200);

  odb::dbBTerm* pin = placePin("p_bounded", 2000);
  EXPECT_EQ(pin->getBBox().dx(), 100);
  EXPECT_EQ(pin->getBBox().dy(), 1500);

  // Even manufacturing-grid rounding (step 10 for mfg_grid 5) pushes 302 to
  // 310, exiting [302, 305] and re-activating AREA 150000 -> 1500.
  odb::dbTech* tech = layer_->getTech();
  tech->setManufacturingGrid(5);
  odb::dbTechLayer* m2
      = odb::dbTechLayer::create(tech, "M2", odb::dbTechLayerType::ROUTING);
  m2->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  m2->setWidth(100);
  m2->setMinWidth(100);
  m2->setSpacing(100);
  m2->setPitch(200);
  m2->setArea(0);
  odb::dbTechLayerAreaRule* grid_rule = odb::dbTechLayerAreaRule::create(m2);
  grid_rule->setArea(150000);
  grid_rule->setExceptEdgeLengths({302, 305});
  odb::dbTrackGrid* m2_grid = odb::dbTrackGrid::create(block_, m2);
  m2_grid->addGridPatternY(200, 99, 200);

  odb::dbBTerm* grid_pin = makeBTerm(block_, "p_grid_bounded");
  IOPlacer io_placer(db_.get(), &logger_);
  io_placer.placePin(grid_pin,
                     m2,
                     0,
                     2000,
                     /*width=*/0,
                     /*height=*/0,
                     /*force_to_die_bound=*/true,
                     /*placed_status=*/true);
  EXPECT_EQ(grid_pin->getBBox().dy(), 100);
  EXPECT_EQ(grid_pin->getBBox().dx(), 1500);
}

TEST_F(PlacePinTest, ReevaluatesLef58AreaWithPinLengthExtension)
{
  // Outward extension (+200) pushes auto-sized length 300 to 500, exiting
  // EXCEPTEDGELENGTH [300, 400]; inward height must grow to 1300 so total
  // length 1500 meets AREA 150000 instead of failing PPL-0079.
  layer_->setArea(0);
  odb::dbTechLayerAreaRule* v_rule = odb::dbTechLayerAreaRule::create(layer_);
  v_rule->setArea(150000);
  v_rule->setExceptEdgeLengths({300, 400});
  track_grid_->addGridPatternX(200, 99, 200);

  odb::dbTech* tech = layer_->getTech();
  odb::dbTechLayer* m2
      = odb::dbTechLayer::create(tech, "M2", odb::dbTechLayerType::ROUTING);
  m2->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  m2->setWidth(100);
  m2->setMinWidth(100);
  m2->setSpacing(100);
  m2->setPitch(200);
  m2->setArea(0);
  odb::dbTechLayerAreaRule* h_rule = odb::dbTechLayerAreaRule::create(m2);
  h_rule->setArea(150000);
  h_rule->setExceptEdgeLengths({300, 400});
  odb::dbTrackGrid* m2_grid = odb::dbTrackGrid::create(block_, m2);
  m2_grid->addGridPatternY(200, 99, 200);

  IOPlacer io_placer(db_.get(), &logger_);
  odb::dbBTerm* p1 = makeBTerm(block_, "p_ext1");
  io_placer.addVerLayer(layer_);
  io_placer.addHorLayer(m2);
  io_placer.getParameters()->setVerticalLengthExtend(200);
  io_placer.getParameters()->setHorizontalLengthExtend(200);
  io_placer.runHungarianMatching(/*minimize_displacement=*/false);
  EXPECT_EQ(p1->getBBox().minDXDY(), 100);
  EXPECT_EQ(p1->getBBox().maxDXDY(), 1500);
}

TEST_F(PlacePinTest, HandlesPinAreaExceedingInt32)
{
  // 50000 x 50000 = 2.5e9 dbu^2 exceeds INT_MAX; updatePinArea() must not
  // overflow IOPin::getArea() into a spurious PPL-0079 error.
  block_->setDieArea(odb::Rect(0, 0, 2000000, 2000000));
  layer_->setWidth(50000);
  layer_->setMinWidth(50000);
  layer_->setSpacing(10000);
  layer_->setPitch(100000);
  layer_->setArea(0);
  odb::dbTechLayerAreaRule* v_rule = odb::dbTechLayerAreaRule::create(layer_);
  v_rule->setArea(2500000000LL);
  track_grid_->addGridPatternX(100000, 19, 100000);

  odb::dbTech* tech = layer_->getTech();
  odb::dbTechLayer* m2
      = odb::dbTechLayer::create(tech, "M2", odb::dbTechLayerType::ROUTING);
  m2->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  m2->setWidth(50000);
  m2->setMinWidth(50000);
  m2->setSpacing(10000);
  m2->setPitch(100000);
  m2->setArea(0);
  odb::dbTechLayerAreaRule* h_rule = odb::dbTechLayerAreaRule::create(m2);
  h_rule->setArea(2500000000LL);
  odb::dbTrackGrid* m2_grid = odb::dbTrackGrid::create(block_, m2);
  m2_grid->addGridPatternY(100000, 19, 100000);

  IOPlacer io_placer(db_.get(), &logger_);
  odb::dbBTerm* p1 = makeBTerm(block_, "p_large");
  io_placer.addVerLayer(layer_);
  io_placer.addHorLayer(m2);
  io_placer.runHungarianMatching(/*minimize_displacement=*/false);
  EXPECT_EQ(p1->getBBox().minDXDY(), 50000);
  EXPECT_EQ(p1->getBBox().maxDXDY(), 50000);
}

TEST_F(PlacePinTest, PrefersNarrowestMatchingRectWidthRule)
{
  // Narrowest matching RECTWIDTH rule (100 -> 50000) overrides wider RECTWIDTH
  // (200 -> 150000) and general LEF58_AREA (200000) for both sizing and check.
  layer_->setArea(0);
  odb::dbTechLayerAreaRule* general = odb::dbTechLayerAreaRule::create(layer_);
  general->setArea(200000);
  odb::dbTechLayerAreaRule* wide = odb::dbTechLayerAreaRule::create(layer_);
  wide->setArea(150000);
  wide->setRectWidth(200);
  odb::dbTechLayerAreaRule* narrow = odb::dbTechLayerAreaRule::create(layer_);
  narrow->setArea(50000);
  narrow->setRectWidth(100);
  track_grid_->addGridPatternX(200, 99, 200);

  odb::dbBTerm* auto_pin = placePin("p_rw_auto", 2000);
  EXPECT_EQ(auto_pin->getBBox().dx(), 100);
  EXPECT_EQ(auto_pin->getBBox().dy(), 500);

  odb::dbTech* tech = layer_->getTech();
  odb::dbTechLayer* m2
      = odb::dbTechLayer::create(tech, "M2", odb::dbTechLayerType::ROUTING);
  m2->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  m2->setWidth(100);
  m2->setMinWidth(100);
  m2->setSpacing(100);
  m2->setPitch(200);
  m2->setArea(0);
  odb::dbTechLayerAreaRule* m2_gen = odb::dbTechLayerAreaRule::create(m2);
  m2_gen->setArea(200000);
  odb::dbTechLayerAreaRule* m2_narrow = odb::dbTechLayerAreaRule::create(m2);
  m2_narrow->setArea(50000);
  m2_narrow->setRectWidth(100);
  odb::dbTrackGrid* m2_grid = odb::dbTrackGrid::create(block_, m2);
  m2_grid->addGridPatternY(200, 99, 200);

  IOPlacer io_placer(db_.get(), &logger_);
  odb::dbBTerm* user_pin = makeBTerm(block_, "p_rw_user");
  io_placer.addVerLayer(layer_);
  io_placer.addHorLayer(m2);
  io_placer.getParameters()->setVerticalLength(500);
  io_placer.getParameters()->setHorizontalLength(500);
  io_placer.runHungarianMatching(/*minimize_displacement=*/false);
  EXPECT_EQ(user_pin->getBBox().minDXDY(), 100);
  EXPECT_EQ(user_pin->getBBox().maxDXDY(), 500);
}

}  // namespace
}  // namespace ppl

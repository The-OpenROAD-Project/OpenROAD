// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <exception>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "ppl/IOPlacer.h"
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
}

}  // namespace
}  // namespace ppl

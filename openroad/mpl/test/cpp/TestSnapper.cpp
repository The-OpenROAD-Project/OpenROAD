// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <exception>
#include <memory>
#include <string>

#include "MplTest.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "snapper.h"

namespace mpl {
namespace {

class TestSnapper : public MplTest
{
 protected:
  void SetUp() override
  {
    MplTest::SetUp();
    db_->getChip()->getBlock()->setCoreArea(
        odb::Rect(0, 0, die_width_, die_height_));
    snapper_ = std::make_unique<Snapper>(&logger_);
  }

  // One core row along the bottom of the die, starting at (x, y)
  void createCoreRow(const int site_width,
                     const int site_height,
                     const int x,
                     const int y)
  {
    odb::dbSite* site = odb::dbSite::create(db_->findLib("lib"), "core_site");
    site->setWidth(site_width);
    site->setHeight(site_height);
    site->setClass(odb::dbSiteClass::CORE);
    db_->getChip()->getBlock()->setCoreArea(
        odb::Rect(x, y, die_width_, die_height_));
    odb::dbRow::create(db_->getChip()->getBlock(),
                       "row",
                       site,
                       x,
                       y,
                       odb::dbOrientType::R0,
                       odb::dbRowDir::HORIZONTAL,
                       die_width_ / site_width,
                       site_width);
  }

  std::unique_ptr<Snapper> snapper_;
};

// Snaps both directions to the manucfaturing grid, choosing the closest
// position
TEST_F(TestSnapper, ManufacturingGrid)
{
  db_->getTech()->setManufacturingGrid(10);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1014, 1019);
  snapper_->setMacro(macro);
  snapper_->snapMacro();
  // Closest grid position to 1014
  EXPECT_EQ(macro->getOrigin().x(), 1010);
  // Closest grid position to 1019
  EXPECT_EQ(macro->getOrigin().y(), 1020);
}

// Snaps a macro using one horizontal layer, aligning one pin
TEST_F(TestSnapper, SingleLayer)
{
  db_->getTech()->setManufacturingGrid(1);

  const int track_pitch = 36;
  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(0, die_height_ / track_pitch, track_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  const int pin_height = 20;
  const int pin_width = 50;

  const int pin_x = 0;
  const int pin_y = 0;
  odb::dbMTerm* mterm = odb::dbMTerm::create(
      macro_master, "pin", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin = odb::dbMPin::create(mterm);
  odb::dbBox::create(mpin,
                     horizontal_layer,
                     pin_x,
                     pin_y,
                     pin_x + pin_height,
                     pin_y + pin_width);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);
  snapper_->snapMacro();

  // Snapped to manufacturing grid
  EXPECT_EQ(macro->getOrigin().x(), 1500);
  // 1523 (origin) + 25 (pin center) equals 1548 which is
  // a multiple of 36 (pin is aligned to track)
  EXPECT_EQ(macro->getOrigin().y(), 1523);
}

// A pin without geometry is skipped; the macro is aligned by its other pin
TEST_F(TestSnapper, PinWithoutGeometry)
{
  db_->getTech()->setManufacturingGrid(1);

  const int track_pitch = 36;
  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(0, die_height_ / track_pitch, track_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  // E.g. a LEF port whose only via is undefined
  odb::dbMTerm* empty_mterm = odb::dbMTerm::create(
      macro_master, "empty", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin::create(empty_mterm);

  odb::dbMTerm* mterm = odb::dbMTerm::create(
      macro_master, "pin", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin = odb::dbMPin::create(mterm);
  odb::dbBox::create(mpin, horizontal_layer, 0, 0, 20, 50);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);
  snapper_->snapMacro();

  EXPECT_EQ(macro->getOrigin().x(), 1500);
  // Same alignment as SingleLayer: 1523 + 25 (pin center) is on a track
  EXPECT_EQ(macro->getOrigin().y(), 1523);
}

// A clock pin is aligned like a signal pin; a supply pin is not aligned
TEST_F(TestSnapper, ClockPin)
{
  db_->getTech()->setManufacturingGrid(1);

  const int track_pitch = 36;
  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(0, die_height_ / track_pitch, track_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  const int pin_height = 20;
  const int pin_width = 50;

  odb::dbMTerm* clock = odb::dbMTerm::create(
      macro_master, "clock", odb::dbIoType::INPUT, odb::dbSigType::CLOCK);
  odb::dbBox::create(odb::dbMPin::create(clock),
                     horizontal_layer,
                     0,
                     0,
                     pin_height,
                     pin_width);

  // Lower than the clock pin, so it would be snapped first if it were
  // taken, and off the clock pin's tracks: both cannot be aligned
  odb::dbMTerm* power = odb::dbMTerm::create(
      macro_master, "vdd", odb::dbIoType::INOUT, odb::dbSigType::POWER);
  odb::dbBox::create(
      odb::dbMPin::create(power), horizontal_layer, 0, -30, pin_height, -12);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);
  snapper_->snapMacro();

  // 1523 (origin) + 25 (clock pin center) equals 1548, a multiple of 36
  EXPECT_EQ(macro->getOrigin().y(), 1523);
}

// Snaps a macro with two pins, with pins in different layers but same direction
TEST_F(TestSnapper, DoubleLayer)
{
  db_->getTech()->setManufacturingGrid(1);

  const int track1_pitch = 36;
  odb::dbTechLayer* horizontal_layer1 = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer1->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track1
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer1);
  track1->addGridPatternY(0, die_height_ / track1_pitch, track1_pitch);

  const int track2_pitch = 48;
  odb::dbTechLayer* horizontal_layer2 = odb::dbTechLayer::create(
      db_->getTech(), "H2", odb::dbTechLayerType::DEFAULT);
  horizontal_layer2->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track2
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer2);
  track2->addGridPatternY(0, die_height_ / track2_pitch, track2_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  const int pin_height = 20;
  const int pin_width = 50;

  const int pin1_x = 0;
  const int pin1_y = 0;
  odb::dbMTerm* mterm1 = odb::dbMTerm::create(
      macro_master, "pin1", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin1 = odb::dbMPin::create(mterm1);
  odb::dbBox::create(mpin1,
                     horizontal_layer1,
                     pin1_x,
                     pin1_y,
                     pin1_x + pin_height,
                     pin1_y + pin_width);

  const int pin2_x = 0;
  const int pin2_y = 48;
  odb::dbMTerm* mterm2 = odb::dbMTerm::create(
      macro_master, "pin2", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin2 = odb::dbMPin::create(mterm2);
  odb::dbBox::create(mpin2,
                     horizontal_layer2,
                     pin2_x,
                     pin2_y,
                     pin2_x + pin_height,
                     pin2_y + pin_width);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);
  snapper_->snapMacro();

  // Snapped to manufacturing grid
  EXPECT_EQ(macro->getOrigin().x(), 1500);
  // 1559 (origin) + 25 (pin1 center) equals 1584 which is
  // a multiple of 36 (pin is aligned to track1)
  // 1559 (origin) + 73 (pin2 center) equals 1632 which is
  // a multiple of 48 (pin is aligned to track2)
  EXPECT_EQ(macro->getOrigin().y(), 1559);
}

TEST_F(TestSnapper, MultiPitchPattern)
{
  db_->getTech()->setManufacturingGrid(1);

  const int track_pitch1 = 36;
  const int track_pitch2 = 48;

  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(0, die_height_ / track_pitch1, track_pitch1);
  track->addGridPatternY(0, die_height_ / track_pitch2, track_pitch2);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  const int pin_height = 20;
  const int pin_width = 50;

  const int pin1_x = 0;
  const int pin1_y = 0;
  // Pins 1 and 2 follow the first pattern
  odb::dbMTerm* mterm1 = odb::dbMTerm::create(
      macro_master, "pin1", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin1 = odb::dbMPin::create(mterm1);
  odb::dbBox::create(mpin1,
                     horizontal_layer,
                     pin1_x,
                     pin1_y,
                     pin1_x + pin_height,
                     pin1_y + pin_width);

  const int pin2_x = 0;
  const int pin2_y = 72;
  odb::dbMTerm* mterm2 = odb::dbMTerm::create(
      macro_master, "pin2", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin2 = odb::dbMPin::create(mterm2);
  odb::dbBox::create(mpin2,
                     horizontal_layer,
                     pin2_x,
                     pin2_y,
                     pin2_x + pin_height,
                     pin2_y + pin_width);

  // Pins 3 and 4 follow the second pattern
  const int pin3_x = 0;
  const int pin3_y = 216;
  odb::dbMTerm* mterm3 = odb::dbMTerm::create(
      macro_master, "pin3", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin3 = odb::dbMPin::create(mterm3);
  odb::dbBox::create(mpin3,
                     horizontal_layer,
                     pin3_x,
                     pin3_y,
                     pin3_x + pin_height,
                     pin3_y + pin_width);

  const int pin4_x = 0;
  const int pin4_y = 312;
  odb::dbMTerm* mterm4 = odb::dbMTerm::create(
      macro_master, "pin4", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin4 = odb::dbMPin::create(mterm4);
  odb::dbBox::create(mpin4,
                     horizontal_layer,
                     pin4_x,
                     pin4_y,
                     pin4_x + pin_height,
                     pin4_y + pin_width);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);
  snapper_->snapMacro();

  EXPECT_EQ(macro->getOrigin().x(), 1500);
  // 1487 (origin) + 25 (pin1 center) equals 1512 which is
  // a multiple of 36 (pin is aligned to pattern1)
  // 1487 (origin) + 241 (pin3 center) equals 1728 which is
  // a multiple of 48 (pin is aligned to pattern2)
  EXPECT_EQ(macro->getOrigin().y(), 1487);
}

TEST_F(TestSnapper, MultiOriginPattern)
{
  db_->getTech()->setManufacturingGrid(1);

  const int track_pitch = 36;
  const int track_origin1 = 5;
  const int track_origin2 = 7;

  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(track_origin1, die_height_ / track_pitch, track_pitch);
  track->addGridPatternY(track_origin2, die_height_ / track_pitch, track_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  const int pin_height = 20;
  const int pin_width = 50;

  const int pin1_x = 0;
  const int pin1_y = 0;
  // Pins 1 and 2 follow the first pattern
  odb::dbMTerm* mterm1 = odb::dbMTerm::create(
      macro_master, "pin1", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin1 = odb::dbMPin::create(mterm1);
  odb::dbBox::create(mpin1,
                     horizontal_layer,
                     pin1_x,
                     pin1_y,
                     pin1_x + pin_height,
                     pin1_y + pin_width);

  const int pin2_x = 0;
  const int pin2_y = 72;
  odb::dbMTerm* mterm2 = odb::dbMTerm::create(
      macro_master, "pin2", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin2 = odb::dbMPin::create(mterm2);
  odb::dbBox::create(mpin2,
                     horizontal_layer,
                     pin2_x,
                     pin2_y,
                     pin2_x + pin_height,
                     pin2_y + pin_width);

  // Pins 3 and 4 follow the second pattern
  const int pin3_x = 0;
  const int pin3_y = 146;
  odb::dbMTerm* mterm3 = odb::dbMTerm::create(
      macro_master, "pin3", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin3 = odb::dbMPin::create(mterm3);
  odb::dbBox::create(mpin3,
                     horizontal_layer,
                     pin3_x,
                     pin3_y,
                     pin3_x + pin_height,
                     pin3_y + pin_width);

  const int pin4_x = 0;
  const int pin4_y = 218;
  odb::dbMTerm* mterm4 = odb::dbMTerm::create(
      macro_master, "pin4", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin4 = odb::dbMPin::create(mterm4);
  odb::dbBox::create(mpin4,
                     horizontal_layer,
                     pin4_x,
                     pin4_y,
                     pin4_x + pin_height,
                     pin4_y + pin_width);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);
  snapper_->snapMacro();

  EXPECT_EQ(macro->getOrigin().x(), 1500);
  // 1528 (origin) + 25 (pin1 center) - 5 (pattern1 origin) equals 1548 which is
  // a multiple of 36 (pin is aligned to pattern1)
  // 1528 (origin) + 171 (pin3 center) - 7 (pattern2 origin) equals 1692 which
  // is a multiple of 36 (pin is aligned to pattern2)
  EXPECT_EQ(macro->getOrigin().y(), 1528);
}

// Snaps a macro using one horizontal layer, aligning one pin while the other is
// unalignable
TEST_F(TestSnapper, SingleLayerWithUnalignablePin)
{
  db_->getTech()->setManufacturingGrid(1);

  const int track_pitch = 36;
  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(0, die_height_ / track_pitch, track_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  const int pin_height = 20;
  const int pin_width = 50;

  const int pin1_x = 0;
  const int pin1_y = 0;
  odb::dbMTerm* mterm1 = odb::dbMTerm::create(
      macro_master, "pin1", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin1 = odb::dbMPin::create(mterm1);
  odb::dbBox::create(mpin1,
                     horizontal_layer,
                     pin1_x,
                     pin1_y,
                     pin1_x + pin_height,
                     pin1_y + pin_width);

  const int pin2_x = 0;
  const int pin2_y = 50;
  odb::dbMTerm* mterm2 = odb::dbMTerm::create(
      macro_master, "pin2", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin2 = odb::dbMPin::create(mterm2);
  odb::dbBox::create(mpin2,
                     horizontal_layer,
                     pin2_x,
                     pin2_y,
                     pin2_x + pin_height,
                     pin2_y + pin_width);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);

  testing::internal::CaptureStdout();
  snapper_->snapMacro();
  std::string snap_warning = testing::internal::GetCapturedStdout();

  std::string expected_warning
      = "[WARNING MPL-0002] Could not align all pins of the macro macro to the "
        "track-grid. 1 out of 2 pins were aligned.\n";
  // Snapped to manufacturing grid
  EXPECT_EQ(macro->getOrigin().x(), 1500);
  // 1523 (origin) + 25 (pin center) equals 1548 which is
  // a multiple of 36 (pin is aligned to track)
  EXPECT_EQ(macro->getOrigin().y(), 1523);
  EXPECT_EQ(snap_warning, expected_warning);
}

// Snaps a macro using one horizontal layer, aligning one pin while the other is
// unalignable and the layer is RightWayOnlyGrid, which should throw an
// exception if a pin is unaligned
TEST_F(TestSnapper, SingleLayerWithUnalignablePinThrowsException)
{
  db_->getTech()->setManufacturingGrid(1);

  const int track_pitch = 36;
  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  horizontal_layer->setRightWayOnGridOnly(true);

  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(0, die_height_ / track_pitch, track_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  const int pin_height = 20;
  const int pin_width = 50;

  const int pin1_x = 0;
  const int pin1_y = 0;
  odb::dbMTerm* mterm1 = odb::dbMTerm::create(
      macro_master, "pin1", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin1 = odb::dbMPin::create(mterm1);
  odb::dbBox::create(mpin1,
                     horizontal_layer,
                     pin1_x,
                     pin1_y,
                     pin1_x + pin_height,
                     pin1_y + pin_width);

  const int pin2_x = 0;
  const int pin2_y = 50;
  odb::dbMTerm* mterm2 = odb::dbMTerm::create(
      macro_master, "pin2", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbMPin* mpin2 = odb::dbMPin::create(mterm2);
  odb::dbBox::create(mpin2,
                     horizontal_layer,
                     pin2_x,
                     pin2_y,
                     pin2_x + pin_height,
                     pin2_y + pin_width);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);

  try {
    snapper_->snapMacro();
    FAIL() << "Expected exception MPL-0005";
  } catch (const std::exception& e) {
    EXPECT_STREQ(e.what(), "MPL-0005");
  } catch (...) {
    FAIL() << "Unexpected exception (other than MPL-0005)";
  }
}

// Snaps both directions to the rows' site grid, choosing the closest site
TEST_F(TestSnapper, SiteGrid)
{
  db_->getTech()->setManufacturingGrid(1);
  createCoreRow(100, 200, 10, 20);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1014, 1019);
  snapper_->setMacro(macro);
  snapper_->setSnapToSiteGrid(true);
  snapper_->snapMacro();
  // 10 (row origin) + 10 sites of 100
  EXPECT_EQ(macro->getOrigin().x(), 1010);
  // 20 (row origin) + 5 sites of 200
  EXPECT_EQ(macro->getOrigin().y(), 1020);
}

// Walks the sites until one aligns the pin with the track-grid
TEST_F(TestSnapper, SiteGridAlignsPin)
{
  db_->getTech()->setManufacturingGrid(1);
  createCoreRow(54, 270, 0, 0);

  const int track_pitch = 36;
  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(0, die_height_ / track_pitch, track_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  // Pin center at 18 from the origin: on a track for odd sites only
  odb::dbMTerm* mterm = odb::dbMTerm::create(
      macro_master, "pin", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbBox::create(
      odb::dbMPin::create(mterm), horizontal_layer, 0, 0, 20, 36);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);
  snapper_->setSnapToSiteGrid(true);
  snapper_->snapMacro();

  // Closest site to 1500
  EXPECT_EQ(macro->getOrigin().x(), 1512);
  // The closest site, 1620, leaves the pin off-track; 1890 (origin) + 18 (pin
  // center) equals 1908, a multiple of 36
  EXPECT_EQ(macro->getOrigin().y(), 1890);
}

// Falls back to the track-grid when no site position aligns the pin
TEST_F(TestSnapper, SiteGridFallsBackToTracks)
{
  db_->getTech()->setManufacturingGrid(1);
  createCoreRow(54, 200, 0, 0);

  const int track_pitch = 36;
  odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
      db_->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
  horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
  odb::dbTrackGrid* track
      = odb::dbTrackGrid::create(db_->getChip()->getBlock(), horizontal_layer);
  track->addGridPatternY(0, die_height_ / track_pitch, track_pitch);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);

  // Pin center at 25 from the origin: never on a track from a site of 200
  odb::dbMTerm* mterm = odb::dbMTerm::create(
      macro_master, "pin", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
  odb::dbBox::create(
      odb::dbMPin::create(mterm), horizontal_layer, 0, 0, 20, 50);

  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1500, 1500);

  snapper_->setMacro(macro);
  snapper_->setSnapToSiteGrid(true);
  snapper_->snapMacro();

  // Closest site to 1500
  EXPECT_EQ(macro->getOrigin().x(), 1512);
  // Same result as the track-grid snap from 1500 (see SingleLayer)
  EXPECT_EQ(macro->getOrigin().y(), 1523);
}

// Skips the nearest site when it would push the macro out of the core
TEST_F(TestSnapper, SiteGridKeepsMacroInCore)
{
  db_->getTech()->setManufacturingGrid(1);
  createCoreRow(100, 200, 0, 0);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);
  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(1000, die_height_ - 10000 + 110);
  snapper_->setMacro(macro);
  snapper_->setSnapToSiteGrid(true);
  snapper_->snapMacro();

  // The nearest site, 490200, would leave the top 200 above the core
  EXPECT_EQ(macro->getOrigin().y(), 490000);
}

// Skips the nearest site when the macro would overlap a placed macro there
TEST_F(TestSnapper, SiteGridAvoidsOverlap)
{
  db_->getTech()->setManufacturingGrid(1);
  createCoreRow(100, 200, 0, 0);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);
  macro_master->setFrozen();

  odb::dbInst* placed
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "placed");
  placed->setOrigin(0, 0);
  placed->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(9940, 0);
  snapper_->setMacro(macro);
  snapper_->setSnapToSiteGrid(true);
  snapper_->snapMacro();

  // The nearest site, 9900, overlaps the placed macro that ends at 10000
  EXPECT_EQ(macro->getOrigin().x(), 10000);
}

// Skips the nearest site when the macro would overlap a hard blockage there
TEST_F(TestSnapper, SiteGridAvoidsBlockage)
{
  db_->getTech()->setManufacturingGrid(1);
  createCoreRow(100, 200, 0, 0);
  odb::dbBlockage::create(db_->getChip()->getBlock(), 0, 0, 10000, 10000);

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);
  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  macro->setOrigin(9940, 0);
  snapper_->setMacro(macro);
  snapper_->setSnapToSiteGrid(true);
  snapper_->snapMacro();

  // The nearest site, 9900, overlaps the blockage that ends at 10000
  EXPECT_EQ(macro->getOrigin().x(), 10000);
}

// A macro whose pin is aligned to one horizontal layer of 36-pitch tracks.
odb::dbInst* createTrackSnappedMacro(odb::dbDatabase* db,
                                     const char* name,
                                     const int die_height)
{
  odb::dbBlock* block = db->getChip()->getBlock();
  odb::dbMaster* macro_master = db->findMaster("macro_master");
  if (macro_master == nullptr) {
    odb::dbTechLayer* horizontal_layer = odb::dbTechLayer::create(
        db->getTech(), "H1", odb::dbTechLayerType::DEFAULT);
    horizontal_layer->setDirection(odb::dbTechLayerDir::HORIZONTAL);
    odb::dbTrackGrid* track = odb::dbTrackGrid::create(block, horizontal_layer);
    track->addGridPatternY(0, die_height / 36, 36);

    macro_master = odb::dbMaster::create(db->findLib("lib"), "macro_master");
    macro_master->setHeight(10000);
    macro_master->setWidth(10000);
    macro_master->setType(odb::dbMasterType::BLOCK);
    odb::dbMTerm* mterm = odb::dbMTerm::create(
        macro_master, "pin", odb::dbIoType::INPUT, odb::dbSigType::SIGNAL);
    odb::dbMPin* mpin = odb::dbMPin::create(mterm);
    // Pin center 25 above the origin
    odb::dbBox::create(mpin, horizontal_layer, 0, 0, 20, 50);
    macro_master->setFrozen();
  }
  return odb::dbInst::create(block, macro_master, name);
}

// A macro that abuts the top edge of the core, as the Pusher leaves it,
// stays inside the core when its pin is snapped to the tracks
TEST_F(TestSnapper, TrackGridKeepsMacroInCore)
{
  db_->getTech()->setManufacturingGrid(1);
  odb::dbBlock* block = db_->getChip()->getBlock();

  odb::dbInst* macro = createTrackSnappedMacro(db_.get(), "macro", die_height_);
  macro->setOrigin(1000, die_height_ - 10000);
  snapper_->setMacro(macro);
  snapper_->snapMacro();

  // The pin center, 490025, lies between the tracks at 489996 and 490032.
  // Only the lower one keeps the macro inside the core.
  EXPECT_TRUE(block->getCoreArea().contains(macro->getBBox()->getBox()))
      << "macro at " << macro->getBBox()->getBox() << ", core "
      << block->getCoreArea();
  EXPECT_EQ(macro->getOrigin().y(), 489971);
}

// Same as TrackGridKeepsMacroInCore for a vertically flipped (MX) macro,
// whose origin lies on its top edge rather than its bottom edge
TEST_F(TestSnapper, TrackGridKeepsFlippedMacroInCore)
{
  db_->getTech()->setManufacturingGrid(1);
  odb::dbBlock* block = db_->getChip()->getBlock();
  // Leave tracks above core top so lower_bound picks one that would push
  // the flipped macro outside the core.
  block->setCoreArea(odb::Rect(0, 0, die_width_, 490000));

  odb::dbInst* macro = createTrackSnappedMacro(db_.get(), "macro", die_height_);
  macro->setOrient(odb::dbOrientType::MX);
  macro->setLocation(1000, 480000);
  snapper_->setMacro(macro);
  snapper_->snapMacro();

  // Origin is at y = 490000 and pin center is at 490000 - 25 = 489975,
  // between tracks 489960 and 489996. Track 489996 would put origin at 490021
  // (past core top 490000); only 489960 keeps the macro in core.
  EXPECT_TRUE(block->getCoreArea().contains(macro->getBBox()->getBox()))
      << "macro at " << macro->getBBox()->getBox() << ", core "
      << block->getCoreArea();
  EXPECT_EQ(macro->getOrigin().y(), 489985);
}

// A macro that abuts a placed macro above it stays off it when its pin is
// snapped to the tracks
TEST_F(TestSnapper, TrackGridAvoidsOverlap)
{
  db_->getTech()->setManufacturingGrid(1);

  odb::dbInst* placed
      = createTrackSnappedMacro(db_.get(), "placed", die_height_);
  placed->setOrigin(1000, 11000);
  placed->setPlacementStatus(odb::dbPlacementStatus::LOCKED);

  odb::dbInst* macro = createTrackSnappedMacro(db_.get(), "macro", die_height_);
  macro->setOrigin(1000, 1000);
  snapper_->setMacro(macro);
  snapper_->snapMacro();

  // The pin center, 1025, lies between the tracks at 1008 and 1044. Only
  // the lower one keeps the macro off the placed macro that starts at 11000.
  const odb::Rect box = macro->getBBox()->getBox();
  const odb::Rect placed_box = placed->getBBox()->getBox();
  EXPECT_FALSE(box.overlaps(placed_box))
      << "macro at " << box << " overlaps the placed macro at " << placed_box;
  EXPECT_EQ(macro->getOrigin().y(), 983);
}

// A macro that abuts a hard placement blockage above it stays off it when its
// pin is snapped to the tracks
TEST_F(TestSnapper, TrackGridAvoidsBlockage)
{
  db_->getTech()->setManufacturingGrid(1);
  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::dbBlockage::create(block, 1000, 11000, 11000, 21000);

  odb::dbInst* macro = createTrackSnappedMacro(db_.get(), "macro", die_height_);
  macro->setOrigin(1000, 1000);
  snapper_->setMacro(macro);
  snapper_->snapMacro();

  EXPECT_EQ(macro->getOrigin().y(), 983);
}

// When no track position keeps the macro legal, the snapper keeps it at its
// legal origin instead of moving it into an obstacle
TEST_F(TestSnapper, TrackGridNoLegalTrackKeepsOrigin)
{
  db_->getTech()->setManufacturingGrid(1);
  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::dbBlockage::create(block, 1000, 0, 11000, 1000);
  odb::dbBlockage::create(block, 1000, 11000, 11000, 21000);

  odb::dbInst* macro = createTrackSnappedMacro(db_.get(), "macro", die_height_);
  macro->setOrigin(1000, 1000);
  snapper_->setMacro(macro);

  testing::internal::CaptureStdout();
  snapper_->snapMacro();
  const std::string output = testing::internal::GetCapturedStdout();

  EXPECT_EQ(macro->getOrigin().y(), 1000);
  EXPECT_NE(output.find("MPL-0002"), std::string::npos);
}

// A pinless macro at the top core edge rounds inward when the nearest
// manufacturing grid point would push it outside the core
TEST_F(TestSnapper, ManufacturingGridKeepsMacroInCore)
{
  db_->getTech()->setManufacturingGrid(10);
  odb::dbBlock* block = db_->getChip()->getBlock();
  block->setCoreArea(odb::Rect(0, 0, die_width_, 20006));

  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setHeight(10000);
  macro_master->setWidth(10000);
  macro_master->setType(odb::dbMasterType::BLOCK);
  macro_master->setFrozen();

  odb::dbInst* macro = odb::dbInst::create(block, macro_master, "macro");
  macro->setOrigin(1000, 10006);
  snapper_->setMacro(macro);
  snapper_->snapMacro();

  EXPECT_TRUE(block->getCoreArea().contains(macro->getBBox()->getBox()));
  EXPECT_EQ(macro->getOrigin().y(), 10000);

  // Starting outside the legal range clamps into it before snapping to grid.
  macro->setOrigin(1000, 10050);
  snapper_->snapMacro();

  EXPECT_TRUE(block->getCoreArea().contains(macro->getBBox()->getBox()));
  EXPECT_EQ(macro->getOrigin().y(), 10000);
}

// When allow_overlap is set, snapping ignores other placed macros instead of
// pushing the macro off them
TEST_F(TestSnapper, AllowOverlapIgnoresPlacedMacros)
{
  db_->getTech()->setManufacturingGrid(1);

  odb::dbInst* placed
      = createTrackSnappedMacro(db_.get(), "placed", die_height_);
  placed->setOrigin(10000, 10000);
  placed->setPlacementStatus(odb::dbPlacementStatus::LOCKED);

  odb::dbInst* macro = createTrackSnappedMacro(db_.get(), "macro", die_height_);
  macro->setOrigin(12000, 12000);
  snapper_->setMacro(macro);
  snapper_->setAllowOverlap(true);
  snapper_->snapMacro();

  // Stays near (12000, 12000) instead of being pushed past 20000;
  // 12035 + 25 = 12060, a multiple of 36.
  EXPECT_EQ(macro->getOrigin().x(), 12000);
  EXPECT_EQ(macro->getOrigin().y(), 12035);
}

TEST_F(TestSnapper, SiteGridWithoutCoreRows)
{
  odb::dbMaster* macro_master
      = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
  macro_master->setFrozen();

  odb::dbInst* macro
      = odb::dbInst::create(db_->getChip()->getBlock(), macro_master, "macro");
  snapper_->setMacro(macro);
  snapper_->setSnapToSiteGrid(true);

  try {
    snapper_->snapMacro();
    FAIL() << "Expected exception MPL-0083";
  } catch (const std::exception& e) {
    EXPECT_STREQ(e.what(), "MPL-0083");
  }
}

}  // namespace
}  // namespace mpl

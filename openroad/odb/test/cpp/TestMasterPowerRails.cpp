// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <optional>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/util.h"
#include "tst/db_fixture.h"

namespace odb {
namespace {

constexpr int kRowHeight = 1000;
constexpr int kCellWidth = 800;

// Each test builds one master and checks its bottom and top rails.
class MasterPowerRailsTest : public tst::DbFixture
{
 protected:
  MasterPowerRailsTest()
  {
    db_->setDbuPerMicron(1000);
    dbTech* tech = dbTech::create(db_.get(), "tech");
    m1_ = dbTechLayer::create(tech, "M1", dbTechLayerType::ROUTING);
    m2_ = dbTechLayer::create(tech, "M2", dbTechLayerType::ROUTING);
    poly_ = dbTechLayer::create(tech, "POLY", dbTechLayerType::MASTERSLICE);
    lib_ = dbLib::create(db_.get(), "lib", tech);
  }

  dbMaster* makeMaster(const int height)
  {
    dbMaster* master = dbMaster::create(lib_, "CELL");
    master->setType(dbMasterType::CORE);
    master->setWidth(kCellWidth);
    master->setHeight(height);
    return master;
  }

  // Adds a shape on the given supply's pin, creating the pin if needed.
  void addShape(dbMaster* master,
                const dbSigType sig,
                dbTechLayer* layer,
                const Rect& rect)
  {
    const char* name = sig.getString();
    dbMTerm* mterm = master->findMTerm(name);
    if (mterm == nullptr) {
      mterm = dbMTerm::create(master, name, dbIoType::INOUT, sig);
    }
    dbBox::create(dbMPin::create(mterm),
                  layer,
                  rect.xMin(),
                  rect.yMin(),
                  rect.xMax(),
                  rect.yMax());
  }

  // Adds a full-width M1 rail of the given supply centered at y.
  void addRail(dbMaster* master, const dbSigType sig, const int y)
  {
    addShape(master, sig, m1_, Rect(0, y - 50, kCellWidth, y + 50));
  }

  // Adds full-height M2 VDD and VSS straps.
  void addStraps(dbMaster* master)
  {
    const int height = master->getHeight();
    addShape(master, dbSigType::POWER, m2_, Rect(0, 0, 100, height));
    addShape(master, dbSigType::GROUND, m2_, Rect(400, 0, 500, height));
  }

  static MasterPowerRails rails(dbMaster* master)
  {
    master->setFrozen();
    return getMasterPowerRails(master);
  }

  dbTechLayer* m1_ = nullptr;
  dbTechLayer* m2_ = nullptr;
  dbTechLayer* poly_ = nullptr;
  dbLib* lib_ = nullptr;
};

TEST_F(MasterPowerRailsTest, NormalSingleHeight)
{
  dbMaster* master = makeMaster(kRowHeight);
  addRail(master, dbSigType::GROUND, 0);
  addRail(master, dbSigType::POWER, kRowHeight);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::GROUND);
  EXPECT_EQ(r.top, dbSigType::POWER);
}

TEST_F(MasterPowerRailsTest, DoubleHeightGroundOnBothEdges)
{
  // 2H: VSS rails on both edges, VDD rail in the middle.
  dbMaster* master = makeMaster(2 * kRowHeight);
  addRail(master, dbSigType::GROUND, 0);
  addRail(master, dbSigType::POWER, kRowHeight);
  addRail(master, dbSigType::GROUND, 2 * kRowHeight);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::GROUND);
  EXPECT_EQ(r.top, dbSigType::GROUND);
}

TEST_F(MasterPowerRailsTest, RailsEndingOnEdgeReachIt)
{
  // Rails drawn inside the cell that end exactly on its edges.
  dbMaster* master = makeMaster(kRowHeight);
  addShape(master, dbSigType::GROUND, m1_, Rect(0, 0, kCellWidth, 100));
  addShape(master, dbSigType::POWER, m1_, Rect(0, 900, kCellWidth, 1000));
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::GROUND);
  EXPECT_EQ(r.top, dbSigType::POWER);
}

TEST_F(MasterPowerRailsTest, NonRoutingShapesAreIgnored)
{
  // A VSS shape on a non-routing layer above the VDD rail would take the top
  // edge if it were counted.
  dbMaster* master = makeMaster(kRowHeight);
  addRail(master, dbSigType::GROUND, 0);
  addRail(master, dbSigType::POWER, kRowHeight);
  addShape(master, dbSigType::GROUND, poly_, Rect(0, 950, kCellWidth, 1150));
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::GROUND);
  EXPECT_EQ(r.top, dbSigType::POWER);
}

TEST_F(MasterPowerRailsTest, MiddleRailIsNotBottomRail)
{
  // 2H: top VDD rail, middle VSS rail, no bottom pin.
  dbMaster* master = makeMaster(2 * kRowHeight);
  addRail(master, dbSigType::GROUND, kRowHeight);
  addRail(master, dbSigType::POWER, 2 * kRowHeight);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, std::nullopt);
  EXPECT_EQ(r.top, dbSigType::POWER);
}

TEST_F(MasterPowerRailsTest, SingleSupplyTopOnly)
{
  dbMaster* master = makeMaster(kRowHeight);
  addRail(master, dbSigType::POWER, kRowHeight);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, std::nullopt);
  EXPECT_EQ(r.top, dbSigType::POWER);
}

TEST_F(MasterPowerRailsTest, FullHeightStrapsDoNotHideRails)
{
  // 2H: VDD rails on both edges plus full-height VDD and VSS straps, so
  // both supplies touch both edges.
  dbMaster* master = makeMaster(2 * kRowHeight);
  addRail(master, dbSigType::POWER, 0);
  addRail(master, dbSigType::POWER, 2 * kRowHeight);
  addStraps(master);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::POWER);
  EXPECT_EQ(r.top, dbSigType::POWER);
}

TEST_F(MasterPowerRailsTest, StrapsWithTopRailOnly)
{
  // 2H: top VDD rail, no bottom rail, full-height VDD and VSS straps.
  dbMaster* master = makeMaster(2 * kRowHeight);
  addRail(master, dbSigType::POWER, 2 * kRowHeight);
  addStraps(master);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, std::nullopt);
  EXPECT_EQ(r.top, dbSigType::POWER);
}

TEST_F(MasterPowerRailsTest, StrapsWithBottomRailOnly)
{
  // 2H: bottom VDD rail, no top rail, full-height VDD and VSS straps.
  dbMaster* master = makeMaster(2 * kRowHeight);
  addRail(master, dbSigType::POWER, 0);
  addStraps(master);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::POWER);
  EXPECT_EQ(r.top, std::nullopt);
}

TEST_F(MasterPowerRailsTest, StrapsOnlyHaveNoRails)
{
  dbMaster* master = makeMaster(2 * kRowHeight);
  addStraps(master);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, std::nullopt);
  EXPECT_EQ(r.top, std::nullopt);
}

TEST_F(MasterPowerRailsTest, InnerPinWithStrapsIsNotTopRail)
{
  // 2H: bottom VSS rail, an inner VDD pin in the upper half, no top rail,
  // and full-height VDD and VSS straps.
  dbMaster* master = makeMaster(2 * kRowHeight);
  addRail(master, dbSigType::GROUND, 0);
  addShape(master, dbSigType::POWER, m1_, Rect(0, 1200, kCellWidth, 1400));
  addStraps(master);
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::GROUND);
  EXPECT_EQ(r.top, std::nullopt);
}

TEST_F(MasterPowerRailsTest, TiedSuppliesOnEdgeHaveNoRail)
{
  // VDD and VSS pins side by side on the top edge, VSS rail at the bottom.
  dbMaster* master = makeMaster(kRowHeight);
  addRail(master, dbSigType::GROUND, 0);
  addShape(master, dbSigType::POWER, m1_, Rect(0, 950, 300, 1050));
  addShape(master, dbSigType::GROUND, m1_, Rect(500, 950, 800, 1050));
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::GROUND);
  EXPECT_EQ(r.top, std::nullopt);
}

TEST_F(MasterPowerRailsTest, InsetTopRailWithStrapHasNoTopRail)
{
  // VSS bottom rail, VDD top rail that stops short of the edge, and a
  // full-height VSS strap that does reach the top edge.
  dbMaster* master = makeMaster(kRowHeight);
  addRail(master, dbSigType::GROUND, 0);
  addShape(master, dbSigType::POWER, m1_, Rect(0, 850, kCellWidth, 950));
  addShape(master, dbSigType::GROUND, m2_, Rect(400, 0, 500, kRowHeight));
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, dbSigType::GROUND);
  EXPECT_EQ(r.top, std::nullopt);
}

TEST_F(MasterPowerRailsTest, InsetPinsHaveNoRails)
{
  dbMaster* master = makeMaster(kRowHeight);
  addShape(master, dbSigType::GROUND, m1_, Rect(0, 50, kCellWidth, 150));
  addShape(master, dbSigType::POWER, m1_, Rect(0, 850, kCellWidth, 950));
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, std::nullopt);
  EXPECT_EQ(r.top, std::nullopt);
}

TEST_F(MasterPowerRailsTest, NoPowerPins)
{
  dbMaster* master = makeMaster(kRowHeight);
  addShape(master, dbSigType::SIGNAL, m1_, Rect(0, 0, 100, kRowHeight));
  const MasterPowerRails r = rails(master);
  EXPECT_EQ(r.bottom, std::nullopt);
  EXPECT_EQ(r.top, std::nullopt);
}

}  // namespace
}  // namespace odb

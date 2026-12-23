// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <set>
#include <string>

#include "gtest/gtest.h"
#include "ifp/InitFloorplan.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/db_fixture.h"

namespace ifp {
namespace {

constexpr int kSiteWidth = 200;
constexpr int kRowHeight = 1000;
constexpr int kCellWidth = 4 * kSiteWidth;
constexpr int kRailHalf = 50;

// A 1H base site whose cells have a VSS bottom rail and a VDD top rail, so
// a 2H site whose cells have VDD on both edges must start one row up.
class MultiHeightRowsTest : public tst::DbFixture
{
 protected:
  MultiHeightRowsTest()
  {
    db_->setDbuPerMicron(1000);
    odb::dbTech* tech = odb::dbTech::create(db_.get(), "tech");
    tech->setManufacturingGrid(1);
    m1_ = odb::dbTechLayer::create(tech, "M1", odb::dbTechLayerType::ROUTING);
    m1_->setDirection(odb::dbTechLayerDir::HORIZONTAL);
    lib_ = odb::dbLib::create(db_.get(), "lib", tech);

    base_site_ = makeSite("BASE_1H", kRowHeight);
    odb::dbMaster* base = makeMaster(
        "BASE_CELL", base_site_, odb::dbMasterType::CORE, kRowHeight);
    addRail(base, odb::dbSigType::GROUND, 0);
    addRail(base, odb::dbSigType::POWER, kRowHeight);
    base->setFrozen();

    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech);
    block_ = odb::dbBlock::create(chip, "top");
  }

  odb::dbSite* makeSite(const char* name, const int height)
  {
    odb::dbSite* site = odb::dbSite::create(lib_, name);
    site->setWidth(kSiteWidth);
    site->setHeight(height);
    site->setClass(odb::dbSiteClass::CORE);
    return site;
  }

  odb::dbMaster* makeMaster(const char* name,
                            odb::dbSite* site,
                            const odb::dbMasterType type,
                            const int height)
  {
    odb::dbMaster* master = odb::dbMaster::create(lib_, name);
    master->setType(type);
    master->setSite(site);
    master->setWidth(kCellWidth);
    master->setHeight(height);
    return master;
  }

  // Adds a full-width rail of the given supply centered at y.
  void addRail(odb::dbMaster* master, const odb::dbSigType sig, const int y)
  {
    const char* name = sig == odb::dbSigType::POWER ? "VDD" : "VSS";
    odb::dbMTerm* mterm = master->findMTerm(name);
    if (mterm == nullptr) {
      mterm = odb::dbMTerm::create(master, name, odb::dbIoType::INOUT, sig);
    }
    odb::dbMPin* mpin = odb::dbMPin::create(mterm);
    odb::dbBox::create(mpin, m1_, 0, y - kRailHalf, kCellWidth, y + kRailHalf);
  }

  // Makes a 2H site whose only master has edge_sig rails on both edges and
  // the other supply in the middle.
  odb::dbSite* make2HSite(const char* name,
                          const odb::dbMasterType type,
                          const odb::dbSigType edge_sig)
  {
    const odb::dbSigType mid_sig = edge_sig == odb::dbSigType::POWER
                                       ? odb::dbSigType::GROUND
                                       : odb::dbSigType::POWER;
    odb::dbSite* site = makeSite(name, 2 * kRowHeight);
    odb::dbMaster* master = makeMaster(
        (std::string(name) + "_CELL").c_str(), site, type, 2 * kRowHeight);
    addRail(master, edge_sig, 0);
    addRail(master, mid_sig, kRowHeight);
    addRail(master, edge_sig, 2 * kRowHeight);
    master->setFrozen();
    return site;
  }

  // Returns the y origins of the rows of a site.
  std::set<int> rowYs(odb::dbSite* site) const
  {
    std::set<int> ys;
    for (odb::dbRow* row : block_->getRows()) {
      if (row->getSite() == site) {
        ys.insert(row->getBBox().yMin());
      }
    }
    return ys;
  }

  odb::dbTechLayer* m1_ = nullptr;
  odb::dbLib* lib_ = nullptr;
  odb::dbSite* base_site_ = nullptr;
  odb::dbBlock* block_ = nullptr;
};

TEST_F(MultiHeightRowsTest, WelltapOnlySiteIsOffset)
{
  // The only master on the 2H site is a welltap (CORE WELLTAP).
  odb::dbSite* tap_site = make2HSite(
      "TAP_2H", odb::dbMasterType::CORE_WELLTAP, odb::dbSigType::POWER);
  const odb::Rect core(0, 0, 10 * kCellWidth, 10 * kRowHeight);
  block_->setDieArea(core);

  InitFloorplan ifp(block_, &logger_, nullptr);
  ifp.makeRows(core, base_site_, {tap_site});

  // 10 base rows; the 2H rows start one row up and 4 of them fit.
  EXPECT_EQ(rowYs(tap_site), (std::set<int>{1000, 3000, 5000, 7000}));
}

// Row parity applies to the base rows only. With 8 base rows the offset 2H
// site has room for 3 rows, and EVEN must not round that down to 2.
TEST_F(MultiHeightRowsTest, EvenParityKeepsOddCount2HRows)
{
  odb::dbSite* site
      = make2HSite("DBL_2H", odb::dbMasterType::CORE, odb::dbSigType::POWER);
  const odb::Rect core(0, 0, 10 * kCellWidth, 8 * kRowHeight);
  block_->setDieArea(core);

  InitFloorplan ifp(block_, &logger_, nullptr);
  ifp.makeRows(core, base_site_, {site}, RowParity::kEven);

  EXPECT_EQ(rowYs(base_site_).size(), 8u);
  EXPECT_EQ(rowYs(site), (std::set<int>{1000, 3000, 5000}));
}

TEST_F(MultiHeightRowsTest, EvenParityKeepsOddCount2HPolygonRows)
{
  odb::dbSite* site
      = make2HSite("DBL_2H", odb::dbMasterType::CORE, odb::dbSigType::POWER);
  const odb::Rect core(0, 0, 10 * kCellWidth, 8 * kRowHeight);
  block_->setDieArea(core);

  InitFloorplan ifp(block_, &logger_, nullptr);
  ifp.makePolygonRows(odb::Polygon(core), base_site_, {site}, RowParity::kEven);

  EXPECT_EQ(rowYs(base_site_).size(), 8u);
  EXPECT_EQ(rowYs(site), (std::set<int>{1000, 3000, 5000}));
}

// Without the offset as well: with 6 base rows a 2H site that starts at
// y = 0 has room for 3 rows, and EVEN must not round that down to 2.
TEST_F(MultiHeightRowsTest, EvenParityKeepsOddCountUnshifted2HRows)
{
  odb::dbSite* site
      = make2HSite("DBL_2H", odb::dbMasterType::CORE, odb::dbSigType::GROUND);
  const odb::Rect core(0, 0, 10 * kCellWidth, 6 * kRowHeight);
  block_->setDieArea(core);

  InitFloorplan ifp(block_, &logger_, nullptr);
  ifp.makeRows(core, base_site_, {site}, RowParity::kEven);

  EXPECT_EQ(rowYs(base_site_).size(), 6u);
  EXPECT_EQ(rowYs(site), (std::set<int>{0, 2000, 4000}));
}

// 2H rows must stay within the parity-rounded base rows, or the core top
// moves onto the rail parity was asked to avoid. ODD keeps 9 of 10 base
// rows (top at 9000), so 4 rows of 2H fit from y = 0, not 5.
TEST_F(MultiHeightRowsTest, OddParity2HRowsStayWithinBaseRows)
{
  odb::dbSite* site
      = make2HSite("DBL_2H", odb::dbMasterType::CORE, odb::dbSigType::GROUND);
  const odb::Rect core(0, 0, 10 * kCellWidth, 10 * kRowHeight);
  block_->setDieArea(core);

  InitFloorplan ifp(block_, &logger_, nullptr);
  ifp.makeRows(core, base_site_, {site}, RowParity::kOdd);

  EXPECT_EQ(rowYs(base_site_).size(), 9u);
  EXPECT_EQ(rowYs(site), (std::set<int>{0, 2000, 4000, 6000}));
  EXPECT_EQ(block_->getCoreArea().yMax(), 9000);
}

// EVEN keeps 8 of 9 base rows (top at 8000), so the offset 2H site fits 3
// rows, not 4.
TEST_F(MultiHeightRowsTest, EvenParityOffset2HRowsStayWithinBaseRows)
{
  odb::dbSite* site
      = make2HSite("DBL_2H", odb::dbMasterType::CORE, odb::dbSigType::POWER);
  const odb::Rect core(0, 0, 10 * kCellWidth, 9 * kRowHeight);
  block_->setDieArea(core);

  InitFloorplan ifp(block_, &logger_, nullptr);
  ifp.makeRows(core, base_site_, {site}, RowParity::kEven);

  EXPECT_EQ(rowYs(base_site_).size(), 8u);
  EXPECT_EQ(rowYs(site), (std::set<int>{1000, 3000, 5000}));
  EXPECT_EQ(block_->getCoreArea().yMax(), 8000);
}

}  // namespace
}  // namespace ifp

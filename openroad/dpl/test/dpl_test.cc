// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025-2025, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "LegalSiteFinder.h"
#include "NegotiationLegalizer.h"
#include "PlacementDRC.h"
#include "dpl/Opendp.h"
#include "graphics/DplObserver.h"
#include "gtest/gtest.h"
#include "infrastructure/Grid.h"
#include "infrastructure/Objects.h"
#include "infrastructure/Padding.h"
#include "infrastructure/architecture.h"
#include "infrastructure/network.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "optimization/detailed_manager.h"
#include "tst/fixture.h"
#include "tst/nangate45_fixture.h"
#include "utl/Logger.h"

namespace dpl {
namespace {

class OpendpTest : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    lib_ = loadTechAndLib(
        "tech", "isPlacedTestLibName", "sky130hd/sky130_fd_sc_hd_merged.lef");

    chip_ = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip_, "top");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    block_->setDieArea(odb::Rect(0, 0, 1000, 1000));
  }

  odb::dbLib* lib_;
  odb::dbChip* chip_;
  odb::dbBlock* block_;
};

class FixedMacroFootprintTest
    : public tst::Nangate45Fixture,
      public ::testing::WithParamInterface<odb::dbOrientType>
{
 protected:
  void SetUp() override
  {
    site_ = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
    ASSERT_NE(site_, nullptr);
    site_width_ = site_->getWidth();
    row_height_ = site_->getHeight();
    core_x_ = 10 * site_width_;
    core_y_ = row_height_;
    block_->setDieArea(odb::Rect(0, 0, 120 * site_width_, 12 * row_height_));
    for (int row = 0; row < 10; ++row) {
      const std::string name = "ROW_" + std::to_string(row);
      odb::dbRow::create(
          block_,
          name.c_str(),
          site_,
          core_x_,
          core_y_ + row * row_height_,
          row % 2 == 0 ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
          odb::dbRowDir::HORIZONTAL,
          100,
          site_width_);
    }
    block_->setCoreArea(block_->computeCoreArea());

    auto* master = odb::dbMaster::create(lib_, "macro");
    master->setType(odb::dbMasterType::BLOCK);
    master->setWidth(20 * site_width_);
    master->setHeight(2 * row_height_);
    master->setFrozen();
    macro_ = odb::dbInst::create(block_, master, "macro");
    macro_->setOrient(GetParam());
    macro_->setLocation(core_x_ + 10 * site_width_, core_y_ + 2 * row_height_);
    macro_->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  }

  odb::dbInst* makeCell(const odb::Point& location)
  {
    auto* cell = makeInst(
        block_,
        lib_->findMaster("INV_X1"),
        "cell",
        {.location = location, .status = odb::dbPlacementStatus::PLACED});
    cell->setOrient(odb::dbOrientType::R0);
    return cell;
  }

  void legalize()
  {
    const odb::Point macro_location = macro_->getLocation();
    ASSERT_NO_THROW(dp_.detailedPlacement(0, 0));
    ASSERT_NO_THROW(dp_.checkPlacement(false));
    EXPECT_EQ(macro_->getLocation(), macro_location);
    EXPECT_EQ(macro_->getOrient(), GetParam());
  }

  odb::dbSite* site_ = nullptr;
  odb::dbInst* macro_ = nullptr;
  int site_width_ = 0;
  int row_height_ = 0;
  int core_x_ = 0;
  int core_y_ = 0;
  Opendp dp_{db_.get(), &logger_};
};

TEST_P(FixedMacroFootprintTest, LegalCellBesideMacroStaysInPlace)
{
  const odb::Rect bbox = macro_->getBBox()->getBox();
  const int first_site
      = (bbox.xMax() - core_x_ + site_width_ - 1) / site_width_;
  auto* cell = makeCell(
      {core_x_ + first_site * site_width_, core_y_ + 2 * row_height_});
  const odb::Point initial_location = cell->getLocation();
  ASSERT_FALSE(bbox.overlaps(cell->getBBox()->getBox()));

  legalize();

  EXPECT_EQ(cell->getLocation(), initial_location);
  EXPECT_FALSE(bbox.overlaps(cell->getBBox()->getBox()));
}

TEST_P(FixedMacroFootprintTest, CellAboveUnrotatedFootprintIsLegalized)
{
  const odb::Rect bbox = macro_->getBBox()->getBox();
  auto* cell = makeCell({bbox.xMin() + site_width_, core_y_ + 4 * row_height_});

  legalize();

  EXPECT_FALSE(bbox.overlaps(cell->getBBox()->getBox()));
}

TEST_P(FixedMacroFootprintTest, CellAtRightEdgeDoesNotOverlapMacro)
{
  const odb::Rect bbox = macro_->getBBox()->getBox();
  const int last_site = (bbox.xMax() - core_x_ - 1) / site_width_;
  auto* cell = makeCell(
      {core_x_ + last_site * site_width_, core_y_ + 2 * row_height_});
  ASSERT_TRUE(bbox.overlaps(cell->getBBox()->getBox()));

  legalize();

  EXPECT_FALSE(bbox.overlaps(cell->getBBox()->getBox()));
}

TEST_P(FixedMacroFootprintTest, MacroCrossingCoreEdgeKeepsItsBlockageInPlace)
{
  block_->setDieArea(odb::Rect(0, 0, 140 * site_width_, 12 * row_height_));
  macro_->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  macro_->setLocation(core_x_ + 95 * site_width_, core_y_ + 2 * row_height_);
  macro_->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  auto* cell
      = makeCell({core_x_ + 90 * site_width_, core_y_ + 2 * row_height_});
  const odb::Point initial_location = cell->getLocation();
  ASSERT_FALSE(macro_->getBBox()->getBox().overlaps(cell->getBBox()->getBox()));

  legalize();

  EXPECT_EQ(cell->getLocation(), initial_location);
}

INSTANTIATE_TEST_SUITE_P(
    Orientations,
    FixedMacroFootprintTest,
    ::testing::Values(odb::dbOrientType::R0,
                      odb::dbOrientType::R90,
                      odb::dbOrientType::R180,
                      odb::dbOrientType::R270,
                      odb::dbOrientType::MX,
                      odb::dbOrientType::MY,
                      odb::dbOrientType::MXR90,
                      odb::dbOrientType::MYR90),
    [](const ::testing::TestParamInfo<odb::dbOrientType>& info) {
      return info.param.getString();
    });

class GcdPlacementTest : public tst::Fixture
{
};

TEST_F(GcdPlacementTest, RotatedMacroKeepsPlacementLegal)
{
  auto* lib
      = loadTechAndLib("ng45", "ng45", "_main/test/Nangate45/Nangate45.lef");
  auto* block = readDef("_main/openroad/dpl/test/gcd_replace.def", {lib});
  block->setCoreArea(block->computeCoreArea());
  const odb::Rect core = block->getCoreArea();
  auto* site = lib->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
  ASSERT_NE(site, nullptr);

  auto* master = odb::dbMaster::create(lib, "macro");
  master->setType(odb::dbMasterType::BLOCK);
  master->setWidth(20 * site->getWidth());
  master->setHeight(2 * site->getHeight());
  master->setFrozen();
  auto* macro = odb::dbInst::create(block, master, "macro");
  macro->setOrient(odb::dbOrientType::R90);
  const odb::Point location(core.xMin() + 200 * site->getWidth(),
                            core.yMin() + 20 * site->getHeight());
  macro->setLocation(location.x(), location.y());
  macro->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  Opendp dp(db_.get(), &logger_);
  ASSERT_NO_THROW(dp.detailedPlacement(0, 0));
  EXPECT_NO_THROW(dp.checkPlacement(false));
  EXPECT_EQ(macro->getLocation(), location);
  EXPECT_EQ(macro->getOrient(), odb::dbOrientType::R90);
}

// Four Nangate45 rows of 32 sites starting at (kCoreX, kCoreY), plus the
// BLOCK1 macro from extra.lef.  Row 2 is fragmented around a hole spanning
// sites [kHoleStart, kHoleEnd), as rows are cut around macros.  Coordinates
// are in DBU (2000 per micron).
class CheckPlacementTest : public tst::Nangate45Fixture
{
 protected:
  static constexpr int kSiteWidth = 380;
  static constexpr int kRowHeight = 2800;
  static constexpr int kCoreX = 3800;
  static constexpr int kCoreY = 2800;
  static constexpr int kNumSites = 32;
  static constexpr int kNumRows = 4;
  static constexpr int kHoleRow = 2;
  static constexpr int kHoleStart = 12;
  static constexpr int kHoleEnd = 20;

  void SetUp() override
  {
    ASSERT_TRUE(updateLib(lib_, "_main/openroad/dpl/test/extra.lef"));
    block_->setDieArea(odb::Rect(0, 0, 20000, 20000));
    site_ = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
    ASSERT_NE(site_, nullptr);
    for (int row = 0; row < kNumRows; ++row) {
      const odb::dbOrientType orient
          = (row % 2 == 0) ? odb::dbOrientType::MX : odb::dbOrientType::R0;
      const int y = kCoreY + row * kRowHeight;
      const std::string name = "ROW_" + std::to_string(row);
      if (row != kHoleRow) {
        makeRow(name, 0, kNumSites, y, orient);
        continue;
      }
      makeRow(name + "_left", 0, kHoleStart, y, orient);
      makeRow(name + "_right", kHoleEnd, kNumSites, y, orient);
    }
    block_->setCoreArea(block_->computeCoreArea());
  }

  void makeRow(const std::string& name,
               const int first_site,
               const int end_site,
               const int y,
               const odb::dbOrientType orient)
  {
    odb::dbRow::create(block_,
                       name.c_str(),
                       site_,
                       kCoreX + first_site * kSiteWidth,
                       y,
                       orient,
                       odb::dbRowDir::HORIZONTAL,
                       end_site - first_site,
                       kSiteWidth);
  }

  odb::dbInst* makeCell(const char* master_name,
                        const char* inst_name,
                        const odb::Point& location,
                        const odb::dbPlacementStatus status)
  {
    odb::dbMaster* master = lib_->findMaster(master_name);
    if (master == nullptr) {
      // ASSERT_NE needs a void function, so report and return instead.
      ADD_FAILURE() << "Master " << master_name << " not found";
      return nullptr;
    }
    return makeInst(block_,
                    master,
                    inst_name,
                    {.location = location, .status = status, .iterms = {}});
  }

  // Run the check and return the logger error id it raised, or "" if none.
  std::string runCheck(const bool check_fixed = true,
                       const bool check_placeable = true)
  {
    try {
      dp_.checkPlacement(/*verbose=*/false, "", check_fixed, check_placeable);
    } catch (const std::runtime_error& error) {
      return error.what();
    }
    return "";
  }

  odb::dbMarkerCategory* findFailures(const char* category_name)
  {
    odb::dbMarkerCategory* dpl_category = block_->findMarkerCategory("DPL");
    if (dpl_category == nullptr) {
      return nullptr;
    }
    return dpl_category->findMarkerCategory(category_name);
  }

  // Number of markers saved under the given DPL failure category.
  int failureCount(const char* category_name)
  {
    odb::dbMarkerCategory* failures = findFailures(category_name);
    return failures == nullptr ? 0 : failures->getMarkerCount();
  }

  odb::dbSite* site_ = nullptr;
  Opendp dp_{db_.get(), &logger_};
};

TEST_F(CheckPlacementTest, FixedOnlyIgnoresMovableCells)
{
  // Legal fixed tapcell in the first site of the first row.
  makeCell("TAPCELL_X1", "tap", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  // Legal fixed macro further up in the core.
  makeCell("BLOCK1",
           "macro",
           {kCoreX + 10 * kSiteWidth, kCoreY + kRowHeight},
           odb::dbPlacementStatus::FIRM);
  // Movable cell at a stale, misaligned location overlapping the tapcell,
  // as left behind by a floorplan-stage database.
  makeCell("BUF_X1",
           "buf",
           {kCoreX + 100, kCoreY + 100},
           odb::dbPlacementStatus::PLACED);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false), "");
  EXPECT_EQ(block_->findMarkerCategory("DPL"), nullptr);

  // The full check still reports the movable cell.
  EXPECT_EQ(runCheck(), "DPL-0033");
  EXPECT_EQ(failureCount("Site_alignment_failures"), 1);
}

TEST_F(CheckPlacementTest, CompactPixelAndLazySideTables)
{
  EXPECT_LE(sizeof(Pixel), 2 * sizeof(void*));

  odb::dbMaster* buf_master = lib_->findMaster("BUF_X1");
  ASSERT_NE(buf_master, nullptr);
  const int row1_y = kCoreY + kRowHeight;  // R0 row
  odb::dbInst* buf1 = makeCell(
      "BUF_X1", "buf1", {kCoreX, row1_y}, odb::dbPlacementStatus::PLACED);
  odb::dbInst* buf2
      = makeCell("BUF_X1",
                 "buf2",
                 {kCoreX + static_cast<int>(buf_master->getWidth()), row1_y},
                 odb::dbPlacementStatus::PLACED);
  ASSERT_NE(buf1, nullptr);
  ASSERT_NE(buf2, nullptr);

  // Without padding or regions, abutting cells are legal across repeated
  // checkPlacement calls (verifying Grid::clear() resets row tables).
  EXPECT_EQ(runCheck(), "");
  EXPECT_EQ(runCheck(), "");

  // Global 1-site padding turns the abutting pair into a padding conflict
  // caught through the lazy padding side table.
  dp_.setPaddingGlobal(/*left=*/1, /*right=*/1);
  EXPECT_EQ(runCheck(), "DPL-0033");
  EXPECT_GE(failureCount("Padding_failures"), 1);
}

TEST_F(CheckPlacementTest, FixedOnlyReportsMisalignedTapcell)
{
  odb::dbInst* tap = makeCell("TAPCELL_X1",
                              "tap",
                              {kCoreX + 100, kCoreY},
                              odb::dbPlacementStatus::FIRM);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false),
            "DPL-0041");

  odb::dbMarkerCategory* failures = findFailures("Site_alignment_failures");
  ASSERT_NE(failures, nullptr);
  ASSERT_EQ(failures->getMarkerCount(), 1);
  odb::dbMarker* marker = *failures->getMarkers().begin();
  EXPECT_TRUE(marker->getSources().contains(tap));
}

TEST_F(CheckPlacementTest, FixedOnlyReportsTapcellInRowHole)
{
  // Site aligned and on a row coordinate, but inside the hole of row 2.
  makeCell(
      "TAPCELL_X1",
      "tap",
      {kCoreX + (kHoleStart + 2) * kSiteWidth, kCoreY + kHoleRow * kRowHeight},
      odb::dbPlacementStatus::FIRM);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false),
            "DPL-0041");
  EXPECT_EQ(failureCount("In_rows_failures"), 1);
}

TEST_F(CheckPlacementTest, FixedOnlyReportsMacroOverlappingTapcell)
{
  makeCell("TAPCELL_X1", "tap", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  makeCell("BLOCK1", "macro", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false),
            "DPL-0041");
  EXPECT_EQ(failureCount("Overlap_failures"), 1);
}

TEST_F(CheckPlacementTest, FixedOnlyChecksPlacedButUnfixedMacro)
{
  makeCell("TAPCELL_X1", "tap", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  // A placed macro that was never marked fixed is still part of the
  // floorplan and must be checked.
  makeCell("BLOCK1", "macro", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false),
            "DPL-0041");
  EXPECT_EQ(failureCount("Overlap_failures"), 1);
}

TEST_F(CheckPlacementTest, FixedOnlyErrorsOnUnplacedMacro)
{
  makeCell("BLOCK1", "macro", {kCoreX, kCoreY}, odb::dbPlacementStatus::NONE);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false),
            "DPL-0405");
}

TEST_F(CheckPlacementTest, FixedOnlyReportsBlockedPinAccess)
{
  odb::dbInst* buf = makeCell(
      "BUF_X1", "buf", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  ASSERT_NE(buf, nullptr);
  odb::dbNet* power = odb::dbNet::create(block_, "VDD");
  power->setSigType(odb::dbSigType::POWER);
  power->setSpecial();
  buf->findITerm("VDD")->connect(power);
  odb::dbSWire* wire = odb::dbSWire::create(power, odb::dbWireType::ROUTED);
  odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
  ASSERT_NE(metal2, nullptr);
  ASSERT_NE(odb::dbSBox::create(wire,
                                metal2,
                                kCoreX + kSiteWidth,
                                kCoreY,
                                kCoreX + 2 * kSiteWidth,
                                kCoreY + kRowHeight,
                                odb::dbWireShapeType::STRIPE),
            nullptr);

  // Unconnected signal pins and supply connections do not need via access.
  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false), "");
  EXPECT_EQ(runCheck(), "");

  // The signal pin is on metal1, so the metal2 stripe blocks its via access.
  odb::dbNet* signal = odb::dbNet::create(block_, "input");
  buf->findITerm("A")->connect(signal);
  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false),
            "DPL-0041");
  odb::dbMarkerCategory* failures = findFailures("Blocked_layers_failures");
  ASSERT_NE(failures, nullptr);
  ASSERT_EQ(failures->getMarkerCount(), 1);
  odb::dbMarker* marker = *failures->getMarkers().begin();
  EXPECT_TRUE(marker->getSources().contains(buf));

  EXPECT_EQ(runCheck(), "DPL-0033");
  EXPECT_EQ(failureCount("Blocked_layers_failures"), 1);
}

TEST_F(CheckPlacementTest, PlaceableIgnoresMisalignedTapcell)
{
  makeCell("TAPCELL_X1",
           "tap",
           {kCoreX + 100, kCoreY},
           odb::dbPlacementStatus::FIRM);
  makeCell("BUF_X1",
           "buf",
           {kCoreX + 10 * kSiteWidth, kCoreY},
           odb::dbPlacementStatus::PLACED);

  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true), "");
  EXPECT_EQ(block_->findMarkerCategory("DPL"), nullptr);
}

TEST_F(CheckPlacementTest, PlaceableReportsOverlapWithFixedCell)
{
  makeCell("TAPCELL_X1", "tap", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  // Sorts before the tapcell, so it is visited first by the check loop.
  odb::dbInst* buf = makeCell(
      "BUF_X1", "buf", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);

  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true),
            "DPL-0033");

  odb::dbMarkerCategory* failures = findFailures("Overlap_failures");
  ASSERT_NE(failures, nullptr);
  ASSERT_EQ(failures->getMarkerCount(), 1);
  odb::dbMarker* marker = *failures->getMarkers().begin();
  EXPECT_TRUE(marker->getSources().contains(buf));
}

TEST_F(CheckPlacementTest, PlaceableReportsOverlapWithMisalignedFixedCell)
{
  // The misaligned tapcell itself is not checked, but still blocks the buffer.
  makeCell("TAPCELL_X1",
           "tap",
           {kCoreX + 100, kCoreY},
           odb::dbPlacementStatus::FIRM);
  makeCell("BUF_X1", "buf", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);

  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true),
            "DPL-0033");
  EXPECT_EQ(failureCount("Overlap_failures"), 1);
  EXPECT_EQ(failureCount("Site_alignment_failures"), 0);
}

TEST_F(CheckPlacementTest, DetailedPlacementAvoidsMisalignedFixedMacroOverlap)
{
  // BLOCK1 is 4000x4000 DBU (10.53 sites x 1.43 rows). Placed off-grid at
  // (+350, +2000) from core origin, it physically spans columns [0, 12) and
  // rows [0, 3) even though gridRoundX/Y snaps to (1, 1) and gridHeight is 2.
  makeCell("BLOCK1",
           "macro",
           {kCoreX + 350, kCoreY + 2000},
           odb::dbPlacementStatus::FIRM);
  makeCell(
      "BUF_X1", "buf_bl", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);
  makeCell("BUF_X1",
           "buf_top",
           {kCoreX, kCoreY + 2 * kRowHeight},
           odb::dbPlacementStatus::PLACED);
  makeCell("BUF_X1",
           "buf_right",
           {kCoreX + 11 * kSiteWidth, kCoreY + kRowHeight},
           odb::dbPlacementStatus::PLACED);

  dp_.detailedPlacement(/*max_displacement_x=*/0, /*max_displacement_y=*/0);

  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true), "");
  EXPECT_EQ(failureCount("Overlap_failures"), 0);
}

// Window-supply check: a window of +/- 4 sites and +/- 1 row reaches
// 3 x 2 boxes of 4 sites by 1 row from the core's corner, 24 sites.
class WindowSupplyTest : public CheckPlacementTest
{
 protected:
  static constexpr int kWindowSites = 4;
  static constexpr int kWindowRows = 1;

  // count BUF_X1 (3 sites each) left by global placement at one spot.
  void stackBuffers(const int count, const odb::Point& location)
  {
    for (int i = 0; i < count; ++i) {
      const std::string name = "buf" + std::to_string(i);
      makeCell(
          "BUF_X1", name.c_str(), location, odb::dbPlacementStatus::PLACED);
    }
  }

  // Run detailed placement and return the logger error id it raised, or
  // "" if none.
  std::string runPlacement(const bool use_diamond)
  {
    try {
      dp_.detailedPlacement(kWindowSites,
                            kWindowRows,
                            /*report_file_name=*/"",
                            /*incremental=*/false,
                            use_diamond);
    } catch (const std::runtime_error& error) {
      return error.what();
    }
    return "";
  }
};

TEST_F(WindowSupplyTest, DiamondStopsWhenWindowsCannotHoldTheCells)
{
  // 30 buffers need 90 sites; 24 are within reach.
  stackBuffers(30, {kCoreX, kCoreY});
  EXPECT_EQ(runPlacement(/*use_diamond=*/true), "DPL-1107");
}

TEST_F(WindowSupplyTest, NegotiationIsNotStoppedByTheCheck)
{
  // The negotiation can move cells further than the window, so the same
  // placement only warns.
  stackBuffers(30, {kCoreX, kCoreY});
  EXPECT_NE(runPlacement(/*use_diamond=*/false), "DPL-1107");
}

TEST_F(WindowSupplyTest, DiamondLegalizesWhenWindowsHoldTheCells)
{
  // 3 buffers need 9 sites; the window reaches 24.
  stackBuffers(3, {kCoreX, kCoreY});
  EXPECT_EQ(runPlacement(/*use_diamond=*/true), "");
  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true), "");
}

// With -incremental the legal cells are painted before the check, but
// rip-up-and-replace moves them again, so they are not fixed: one row of 14
// sites, INV_X1 cells 2 sites wide, a and t both at site 0, legal cells at
// sites 2 to 11, sites 12 and 13 free. t at 0, a at 2 and every legal cell
// shifted right by two sites, none further than its window, is legal; counting
// the legal cells as fixed leaves only sites 0 and 1 for a and t, and would
// stop it.
class IncrementalWindowSupplyTest : public WindowSupplyTest
{
 protected:
  static constexpr int kRowSites = 14;

  void SetUp() override
  {
    ASSERT_TRUE(updateLib(lib_, "_main/openroad/dpl/test/extra.lef"));
    block_->setDieArea(odb::Rect(0, 0, 20000, 20000));
    site_ = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
    ASSERT_NE(site_, nullptr);
    makeRow("ROW_0", 0, kRowSites, kCoreY, odb::dbOrientType::R0);
    block_->setCoreArea(block_->computeCoreArea());
  }

  odb::Point siteLocation(const int site) const
  {
    return {kCoreX + site * kSiteWidth, kCoreY};
  }
};

TEST_F(IncrementalWindowSupplyTest, LegalCellsCountAsMovable)
{
  makeCell("INV_X1", "a", siteLocation(0), odb::dbPlacementStatus::PLACED);
  makeCell("INV_X1", "t", siteLocation(0), odb::dbPlacementStatus::PLACED);
  for (int site = 2; site < 12; site += 2) {
    const std::string name = "legal" + std::to_string(site);
    makeCell("INV_X1",
             name.c_str(),
             siteLocation(site),
             odb::dbPlacementStatus::PLACED);
  }
  std::string error;
  try {
    dp_.detailedPlacement(kWindowSites,
                          kWindowRows,
                          /*report_file_name=*/"",
                          /*incremental=*/true,
                          /*use_diamond_legalizer=*/true);
  } catch (const std::runtime_error& e) {
    error = e.what();
  }
  // A legal placement exists, so the check must not stop the search. The
  // search itself does not find it here: rip-up unplaces the cells within
  // +/- 8 sites of t, and the cell at site 10 is not among them.
  EXPECT_NE(error, "DPL-1107");
}

TEST_F(CheckPlacementTest, RoughLegalizeCellAfterDetailedPlacementLeavesMacro)
{
  // detailed_placement frees its pixel grid on return. The resizer then
  // calls roughLegalizeCell for a cell it moved, without placing again, and the
  // cell must still be moved off a macro, which roughLegalizeCell finds in the
  // pixels.
  // The macro is away from the core's edges, so the cell has room beside it.
  odb::dbInst* macro = makeCell("BLOCK1",
                                "macro",
                                {kCoreX + 10 * kSiteWidth, kCoreY},
                                odb::dbPlacementStatus::FIRM);
  odb::dbInst* buf = makeCell("BUF_X1",
                              "buf",
                              {kCoreX + 24 * kSiteWidth, kCoreY},
                              odb::dbPlacementStatus::PLACED);
  ASSERT_NE(macro, nullptr);
  ASSERT_NE(buf, nullptr);

  dp_.detailedPlacement(/*max_displacement_x=*/0, /*max_displacement_y=*/0);

  const odb::Rect macro_box = macro->getBBox()->getBox();
  // One site in from the macro's left edge, one row up: the left edge is
  // the nearest way off it.
  buf->setLocation(kCoreX + 11 * kSiteWidth, kCoreY + kRowHeight);
  ASSERT_TRUE(buf->getBBox()->getBox().overlaps(macro_box));

  dp_.roughLegalizeCell(buf);

  EXPECT_FALSE(buf->getBBox()->getBox().overlaps(macro_box));
}

TEST_F(CheckPlacementTest, RoughLegalizeCellAfterFixedOnlyCheckLeavesMacro)
{
  // A fixed-only check_placement clears the whole grid on return, rows and
  // pixels, along with the network it made without the movable cells. The
  // resizer can still call roughLegalizeCell for a cell it moved, and the cell
  // must be moved off a macro, which roughLegalizeCell finds in the pixels.
  odb::dbInst* macro = makeCell("BLOCK1",
                                "macro",
                                {kCoreX + 10 * kSiteWidth, kCoreY},
                                odb::dbPlacementStatus::FIRM);
  odb::dbInst* buf = makeCell("BUF_X1",
                              "buf",
                              {kCoreX + 24 * kSiteWidth, kCoreY},
                              odb::dbPlacementStatus::PLACED);
  ASSERT_NE(macro, nullptr);
  ASSERT_NE(buf, nullptr);

  ASSERT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false), "");

  const odb::Rect macro_box = macro->getBBox()->getBox();
  buf->setLocation(kCoreX + 11 * kSiteWidth, kCoreY + kRowHeight);
  ASSERT_TRUE(buf->getBBox()->getBox().overlaps(macro_box));

  dp_.roughLegalizeCell(buf);

  EXPECT_FALSE(buf->getBBox()->getBox().overlaps(macro_box));
}

TEST_F(CheckPlacementTest, DoubleHeightCellPowerRailsRequireBoundaryTouch)
{
  // Model a 2H boundary/well-tap cell with a top VDD pin (y=height), a middle
  // VSS pin (y=height/2), and no bottom PG pin at y=0, plus a single-supply 2H
  // cell with only a top VDD pin. getMasterPwrs() must leave bot_pwr as
  // Power_UNK and still derive top_pwr = Power_VDD in both cases.
  constexpr int k2h = 2 * kRowHeight;
  odb::dbTechLayer* m1 = db_->getTech()->findLayer("metal1");
  ASSERT_NE(m1, nullptr);

  auto make_2h_master = [&](const char* name, const bool with_middle_vss) {
    odb::dbMaster* master = odb::dbMaster::create(lib_, name);
    master->setType(odb::dbMasterType::CORE);
    master->setSite(site_);
    master->setWidth(2 * kSiteWidth);
    master->setHeight(k2h);
    odb::dbMPin* vdd_pin = odb::dbMPin::create(odb::dbMTerm::create(
        master, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER));
    odb::dbBox::create(
        vdd_pin, m1, 0, k2h - 100, master->getWidth(), k2h + 100);
    if (with_middle_vss) {
      odb::dbMPin* vss_pin = odb::dbMPin::create(odb::dbMTerm::create(
          master, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND));
      odb::dbBox::create(vss_pin,
                         m1,
                         0,
                         kRowHeight - 100,
                         master->getWidth(),
                         kRowHeight + 100);
    }
    master->setFrozen();
    return master;
  };

  make_2h_master("Boundary2HNoBotPin", /*with_middle_vss=*/true);
  make_2h_master("Boundary2HTopVddOnly", /*with_middle_vss=*/false);

  // Single-row CORE cell anchors inferR0RowPower (Nangate45 R0: bot=VSS,
  // top=VDD).
  makeCell("BUF_X1", "buf", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);

  // Spanning row 0 (MX: bot=VDD) .. row 1 (R0: top=VDD) -> (VDD, VDD) matches
  // (bot=UNK, top=VDD).
  odb::dbInst* mid_vss = makeCell("Boundary2HNoBotPin",
                                  "tap2h_mid",
                                  {kCoreX + 4 * kSiteWidth, kCoreY},
                                  odb::dbPlacementStatus::PLACED);
  mid_vss->setOrient(odb::dbOrientType::MX);
  mid_vss->setLocation(kCoreX + 4 * kSiteWidth, kCoreY);

  odb::dbInst* vdd_only = makeCell("Boundary2HTopVddOnly",
                                   "tap2h_vdd",
                                   {kCoreX + 8 * kSiteWidth, kCoreY},
                                   odb::dbPlacementStatus::PLACED);
  vdd_only->setOrient(odb::dbOrientType::MX);
  vdd_only->setLocation(kCoreX + 8 * kSiteWidth, kCoreY);
  EXPECT_EQ(runCheck(), "");

  // Spanning row 1 (R0: bot=VSS) .. row 2 (MX: top=VSS) -> (VSS, VSS) fails
  // top=VDD in either orientation.
  mid_vss->setOrient(odb::dbOrientType::R0);
  mid_vss->setLocation(kCoreX + 4 * kSiteWidth, kCoreY + kRowHeight);
  EXPECT_EQ(runCheck(), "DPL-0033");
  EXPECT_EQ(failureCount("In_rows_failures"), 1);

  mid_vss->setOrient(odb::dbOrientType::MX);
  mid_vss->setLocation(kCoreX + 4 * kSiteWidth, kCoreY);
  vdd_only->setOrient(odb::dbOrientType::R0);
  vdd_only->setLocation(kCoreX + 8 * kSiteWidth, kCoreY + kRowHeight);
  EXPECT_EQ(runCheck(), "DPL-0033");
  EXPECT_EQ(failureCount("In_rows_failures"), 1);
}

TEST_F(CheckPlacementTest, DoubleHeightCellPowerRailsIgnoreFullHeightStraps)
{
  // Model a 2H tap cell with VSS rails on both edges and full-height VDD and
  // VSS straps.  Both supplies touch both edges, but the rails are VSS.
  constexpr int k2h = 2 * kRowHeight;
  odb::dbTechLayer* m1 = db_->getTech()->findLayer("metal1");
  odb::dbTechLayer* m2 = db_->getTech()->findLayer("metal2");
  ASSERT_NE(m1, nullptr);
  ASSERT_NE(m2, nullptr);

  odb::dbMaster* master = odb::dbMaster::create(lib_, "Tap2HStraps");
  master->setType(odb::dbMasterType::CORE);
  master->setSite(site_);
  master->setWidth(4 * kSiteWidth);
  master->setHeight(k2h);
  odb::dbMPin* vdd_pin = odb::dbMPin::create(odb::dbMTerm::create(
      master, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER));
  odb::dbBox::create(vdd_pin, m2, 0, 0, kSiteWidth, k2h);
  odb::dbMPin* vss_pin = odb::dbMPin::create(odb::dbMTerm::create(
      master, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND));
  odb::dbBox::create(vss_pin, m2, 2 * kSiteWidth, 0, 3 * kSiteWidth, k2h);
  odb::dbBox::create(vss_pin, m1, 0, -100, master->getWidth(), 100);
  odb::dbBox::create(vss_pin, m1, 0, k2h - 100, master->getWidth(), k2h + 100);
  master->setFrozen();

  // Single-row CORE cell anchors inferR0RowPower (Nangate45 R0: bot=VSS,
  // top=VDD).
  makeCell("BUF_X1", "buf", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);

  // Spanning row 1 (R0: bot=VSS) .. row 2 (MX: top=VSS) matches.
  const int x = kCoreX + 4 * kSiteWidth;
  odb::dbInst* tap = makeCell("Tap2HStraps",
                              "tap2h",
                              {x, kCoreY + kRowHeight},
                              odb::dbPlacementStatus::PLACED);
  EXPECT_EQ(runCheck(), "");

  // Spanning row 0 (MX: bot=VDD) .. row 1 (R0: top=VDD) fails.
  tap->setOrient(odb::dbOrientType::MX);
  tap->setLocation(x, kCoreY);
  EXPECT_EQ(runCheck(), "DPL-0033");
  EXPECT_EQ(failureCount("In_rows_failures"), 1);
}

}  // namespace

TEST_F(CheckPlacementTest, FindBestLocationIgnoreSelfAndReadBounds)
{
  const int row1 = kCoreY + kRowHeight;
  const odb::dbPlacementStatus placed = odb::dbPlacementStatus::PLACED;
  odb::dbMaster* inv = lib_->findMaster("INV_X1");
  ASSERT_NE(inv, nullptr);
  ASSERT_EQ(inv->getWidth(), 2 * kSiteWidth);

  odb::dbInst* probe
      = makeCell("INV_X1", "u_probe", {kCoreX + 6 * kSiteWidth, row1}, placed);
  odb::dbInst* other
      = makeCell("INV_X1", "u_other", {kCoreX + 7 * kSiteWidth, row1}, placed);
  ASSERT_NE(probe, nullptr);
  ASSERT_NE(other, nullptr);

  auto find_idx = [](const NegotiationLegalizer& nl, const odb::dbInst* inst) {
    for (int i = 0; std::cmp_less(i, nl.cells_.size()); ++i) {
      if (nl.cells_[i].db_inst == inst) {
        return i;
      }
    }
    return -1;
  };

  std::shared_ptr<Padding> padding = std::make_shared<Padding>();
  Architecture arch;
  for (int r = 0; r < kNumRows; ++r) {
    Architecture::Row* row = arch.createAndAddRow();
    row->setId(r);
    row->setBottom(DbuY{r * kRowHeight});
    row->setHeight(DbuY{kRowHeight});
    row->setBottomPower(Architecture::Row::Power_UNK);
    row->setTopPower(Architecture::Row::Power_UNK);
  }
  Opendp::RtreeBox rtree;

  struct Harness
  {
    std::unique_ptr<Grid> grid;
    std::unique_ptr<PlacementDRC> drc;
    std::unique_ptr<Network> net;
    std::unique_ptr<LegalSiteFinder> finder;
    std::unique_ptr<NegotiationLegalizer> nl;
  };
  auto build = [&](const NegotiationOptions& opts,
                   const std::vector<odb::dbMaster*>& masters,
                   const std::vector<odb::dbInst*>& insts,
                   DplObserver* observer = nullptr) {
    Harness h;
    h.grid = std::make_unique<Grid>(&logger_);
    h.grid->setCore(block_->getCoreArea());
    h.grid->examineRows(block_);
    h.grid->initGrid(db_.get(), block_, padding, 0, 0);
    h.drc = std::make_unique<PlacementDRC>(
        &logger_, h.grid.get(), db_->getTech(), padding.get(), true);
    h.net = std::make_unique<Network>(&logger_);
    h.net->setCore(block_->getCoreArea());
    for (odb::dbMaster* m : masters) {
      h.net->addMaster(m, h.grid.get(), h.drc.get());
    }
    for (odb::dbInst* inst : insts) {
      h.net->addNode(inst);
    }
    h.finder = std::make_unique<LegalSiteFinder>(&logger_,
                                                 h.grid.get(),
                                                 &arch,
                                                 h.drc.get(),
                                                 &rtree,
                                                 nullptr,
                                                 LegalSiteFinder::Limits{});
    h.nl = std::make_unique<NegotiationLegalizer>(db_.get(),
                                                  &logger_,
                                                  opts,
                                                  h.grid.get(),
                                                  h.drc.get(),
                                                  *h.finder,
                                                  h.net.get(),
                                                  observer);
    EXPECT_TRUE(h.nl->initFromDb());
    h.nl->buildGrid();
    h.nl->initFenceRegions();
    h.nl->initialSnap();
    std::vector<int> illegal;
    h.nl->initDirtyLegality(illegal);
    return h;
  };

  NegotiationOptions options{
      .max_displacement_x = 10,
      .max_displacement_y = 2,
      .disallow_one_site_gaps = true,
      .site_search_window = 2,
      .row_search_window = 1,
      .disable_window_extension = true,
      .quiet = true,
  };
  Harness h = build(options, {inv}, {probe, other});
  NegotiationLegalizer& nl = *h.nl;

  const int probe_idx = find_idx(nl, probe);
  ASSERT_GE(probe_idx, 0);
  ASSERT_EQ(nl.cells_[probe_idx].x, 6);
  ASSERT_EQ(nl.cells_[probe_idx].y, 1);

  const std::array<std::pair<int, int>, 7> probes = {
      {
          {6, 1},
          {7, 1},
          {5, 1},
          {8, 1},
          {4, 1},
          {6, 0},
          {6, 2},
      },
  };
  std::array<double, 7> ignore_costs{};
  for (size_t i = 0; i < probes.size(); ++i) {
    ignore_costs[i] = nl.negotiationCost(
        probe_idx, probes[i].first, probes[i].second, kInfCost, true);
  }
  EXPECT_DOUBLE_EQ(nl.negotiationCost(probe_idx, 6, 1, kInfCost, false),
                   ignore_costs[0] + 2.0);
  EXPECT_DOUBLE_EQ(nl.negotiationCost(probe_idx, 5, 1, kInfCost, false),
                   ignore_costs[2] + 1.0);
  EXPECT_DOUBLE_EQ(nl.negotiationCost(probe_idx, 7, 1, kInfCost, false),
                   ignore_costs[1] + 1.0);

  NegotiationLegalizer::ReadBounds rb;
  EXPECT_LT(rb.x_max, rb.x_min);
  EXPECT_LT(rb.y_max, rb.y_min);
  const auto best_painted = nl.findBestLocation(probe_idx, 0, &rb, true);

  // Rip up probe and verify both costs and best location match ignore_self.
  nl.ripUp(probe_idx);
  for (size_t i = 0; i < probes.size(); ++i) {
    EXPECT_DOUBLE_EQ(
        nl.negotiationCost(
            probe_idx, probes[i].first, probes[i].second, kInfCost, false),
        ignore_costs[i])
        << "at (" << probes[i].first << ", " << probes[i].second << ")";
  }
  EXPECT_EQ(nl.findBestLocation(probe_idx, 0), best_painted);
  EXPECT_EQ(rb.x_min, 5);
  EXPECT_EQ(rb.x_max, 8);
  EXPECT_EQ(rb.y_min, 1);
  EXPECT_EQ(rb.y_max, 1);

  // Move probe to an uncontended spot so wavefront 0 prunes all others.
  nl.cells_[probe_idx].init_x = 0;
  nl.cells_[probe_idx].init_y = 0;
  nl.place(probe_idx, 0, 0);
  NegotiationLegalizer::ReadBounds tight_rb;
  EXPECT_EQ(nl.findBestLocation(probe_idx, 0, &tight_rb, true),
            std::pair(0, 0));
  EXPECT_EQ(tight_rb.x_min, 0);
  EXPECT_EQ(tight_rb.x_max, 1);
  EXPECT_EQ(tight_rb.y_min, 0);
  EXPECT_EQ(tight_rb.y_max, 0);

  // Block row 1 around site 6 with a high DRC penalty so findBestLocation
  // evaluates both row 0 and row 2 on the same displacement wavefront.
  odb::dbInst* blocker_l
      = makeCell("INV_X1", "u_bl", {kCoreX + 4 * kSiteWidth, row1}, placed);
  odb::dbInst* blocker_m
      = makeCell("INV_X1", "u_bm", {kCoreX + 6 * kSiteWidth, row1}, placed);
  ASSERT_NE(blocker_l, nullptr);
  ASSERT_NE(blocker_m, nullptr);
  probe->setLocation(kCoreX + 6 * kSiteWidth, row1);

  NegotiationOptions vertical_opts = options;
  vertical_opts.site_search_window = 1;
  vertical_opts.row_search_window = 1;
  vertical_opts.drc_penalty = 20.0;
  Harness hv
      = build(vertical_opts, {inv}, {probe, other, blocker_l, blocker_m});
  NegotiationLegalizer& nl_vert = *hv.nl;
  const int vert_probe_idx = find_idx(nl_vert, probe);
  ASSERT_GE(vert_probe_idx, 0);
  NegotiationLegalizer::ReadBounds vert_rb;
  const auto best_vert
      = nl_vert.findBestLocation(vert_probe_idx, 0, &vert_rb, true);
  EXPECT_EQ(vert_rb.x_min, 5);
  EXPECT_EQ(vert_rb.x_max, 8);
  EXPECT_EQ(vert_rb.y_min, 0);
  EXPECT_EQ(vert_rb.y_max, 2);
  nl_vert.ripUp(vert_probe_idx);
  EXPECT_EQ(nl_vert.findBestLocation(vert_probe_idx, 0), best_vert);

  // Verify cell.height - 1 in y_max and vertical self-overlap with a 2-row
  // cell spanning rows 0..1.
  odb::dbMaster* dbl_m = odb::dbMaster::create(lib_, "DBL_RO_CELL");
  dbl_m->setType(odb::dbMasterType::CORE);
  dbl_m->setWidth(2 * kSiteWidth);
  dbl_m->setHeight(2 * kRowHeight);
  dbl_m->setSite(site_);
  dbl_m->setSymmetryX();
  dbl_m->setSymmetryY();
  dbl_m->setFrozen();

  odb::dbInst* dbl_probe = odb::dbInst::create(block_, dbl_m, "u_dbl_probe");
  dbl_probe->setOrigin(kCoreX + 22 * kSiteWidth, kCoreY);
  dbl_probe->setOrient(odb::dbOrientType::R0);
  dbl_probe->setPlacementStatus(placed);

  Harness hd = build(
      options, {inv, dbl_m}, {probe, other, blocker_l, blocker_m, dbl_probe});
  NegotiationLegalizer& nl_dbl = *hd.nl;
  const int dbl_idx = find_idx(nl_dbl, dbl_probe);
  ASSERT_GE(dbl_idx, 0);
  ASSERT_EQ(nl_dbl.cells_[dbl_idx].height, 2);
  EXPECT_DOUBLE_EQ(
      nl_dbl.negotiationCost(dbl_idx, 22, 1, kInfCost, false),
      nl_dbl.negotiationCost(dbl_idx, 22, 1, kInfCost, true) + 2.0);
  NegotiationLegalizer::ReadBounds dbl_rb;
  EXPECT_EQ(nl_dbl.findBestLocation(dbl_idx, 0, &dbl_rb, true),
            std::pair(22, 0));
  EXPECT_EQ(dbl_rb.x_min, 22);
  EXPECT_EQ(dbl_rb.x_max, 23);
  EXPECT_EQ(dbl_rb.y_min, 0);
  EXPECT_EQ(dbl_rb.y_max, 1);

  // Verify read-only calls (either read_bounds or ignore_self) do not invoke
  // debug_observer_ or mutate stuck_* debug counters and maps.
  struct CountingObserver final : DplObserver
  {
    int window_calls{0};
    void startPlacement(odb::dbBlock*) override {}
    void drawSelected(odb::dbInst*, bool) override {}
    void binSearch(const Node*, GridX, GridY, GridX, GridY) override {}
    void redrawAndPause() override {}
    void setNegotiationSearchWindow(odb::dbInst*,
                                    const odb::Rect&,
                                    const odb::Rect&) override
    {
      ++window_calls;
    }
  };
  CountingObserver observer;
  Harness ho = build(options,
                     {inv, dbl_m},
                     {probe, other, blocker_l, blocker_m, dbl_probe},
                     &observer);
  NegotiationLegalizer& nl_obs = *ho.nl;
  const int obs_idx = find_idx(nl_obs, probe);
  ASSERT_GE(obs_idx, 0);
  nl_obs.ripUp(obs_idx);
  nl_obs.cells_[obs_idx].init_x = 0;
  nl_obs.cells_[obs_idx].init_y = 0;
  nl_obs.place(obs_idx, 0, 0);
  logger_.setDebugLevel(utl::DPL, "negotiation", 2);

  EXPECT_EQ(nl_obs.findBestLocation(obs_idx, 0, nullptr, true),
            std::pair(0, 0));
  nl_obs.ripUp(obs_idx);
  NegotiationLegalizer::ReadBounds obs_rb;
  EXPECT_EQ(nl_obs.findBestLocation(obs_idx, 0, &obs_rb, false),
            std::pair(0, 0));
  EXPECT_EQ(observer.window_calls, 0);
  EXPECT_EQ(nl_obs.stuck_same_pos_count_, 0);
  EXPECT_EQ(nl_obs.stuck_same_pos_count_iter_, 0);
  EXPECT_TRUE(nl_obs.stuck_same_pos_by_height_.empty());
  EXPECT_TRUE(nl_obs.stuck_same_pos_by_height_iter_.empty());
  EXPECT_EQ(nl_obs.stuck_no_candidate_count_, 0);
  EXPECT_EQ(nl_obs.stuck_no_candidate_count_iter_, 0);
  EXPECT_TRUE(nl_obs.stuck_no_candidate_by_height_.empty());
  EXPECT_TRUE(nl_obs.stuck_no_candidate_by_height_iter_.empty());

  EXPECT_EQ(nl_obs.findBestLocation(obs_idx, 0), std::pair(0, 0));
  EXPECT_EQ(observer.window_calls, 1);
  EXPECT_EQ(nl_obs.stuck_same_pos_count_, 1);
  EXPECT_EQ(nl_obs.stuck_same_pos_count_iter_, 1);
  EXPECT_EQ(nl_obs.stuck_same_pos_by_height_.at(1), 1);
  EXPECT_EQ(nl_obs.stuck_same_pos_by_height_iter_.at(1), 1);
  logger_.setDebugLevel(utl::DPL, "negotiation", 0);
}

TEST_F(CheckPlacementTest, DiamondSearchOutOfFenceRespectsMaxDisp)
{
  odb::dbInst* cell = makeCell(
      "INV_X1", "gcell", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);
  ASSERT_EQ(cell->getMaster()->getWidth(), 2 * kSiteWidth);
  ASSERT_EQ(cell->getMaster()->getHeight(), kRowHeight);
  odb::dbRegion* region = odb::dbRegion::create(block_, "fence");
  region->setRegionType(odb::dbRegionType::EXCLUSIVE);
  odb::dbBox::create(region,
                     kCoreX + 20 * kSiteWidth,
                     kCoreY,
                     kCoreX + 28 * kSiteWidth,
                     kCoreY + kRowHeight);
  odb::dbGroup* group = odb::dbGroup::create(region, "fence_group");
  group->addInst(cell);

  dp_.importDb();
  dp_.initGrid();
  dp_.groupInitPixels2();
  dp_.groupInitPixels();
  dp_.groupAssignCellRegions();
  dp_.max_displacement_x_ = 2;
  dp_.max_displacement_y_ = 1;
  Node* node = dp_.network_->getNode(cell);
  ASSERT_NE(node, nullptr);
  ASSERT_NE(node->getGroup(), nullptr);

  const auto finder = dp_.siteFinder();
  // Fence is [20, 28) x [0, 1) with max_displacement = (2, 1).
  EXPECT_EQ(finder.diamondSearch(node, GridX{0}, GridY{0}).pixel, nullptr);
  EXPECT_EQ(finder.diamondSearch(node, GridX{17}, GridY{0}).pixel, nullptr);
  EXPECT_EQ(finder.diamondSearch(node, GridX{29}, GridY{0}).pixel, nullptr);
  EXPECT_EQ(finder.diamondSearch(node, GridX{30}, GridY{0}).pixel, nullptr);
  EXPECT_EQ(finder.diamondSearch(node, GridX{20}, GridY{2}).pixel, nullptr);

  for (const GridPt center : {
           GridPt{GridX{18}, GridY{0}},
           GridPt{GridX{19}, GridY{0}},
           GridPt{GridX{20}, GridY{1}},
       }) {
    const PixelPt pt = finder.diamondSearch(node, center.x, center.y);
    ASSERT_NE(pt.pixel, nullptr);
    EXPECT_EQ(pt.x, GridX{20});
    EXPECT_EQ(pt.y, GridY{0});
  }

  const PixelPt right_pt = finder.diamondSearch(node, GridX{28}, GridY{0});
  ASSERT_NE(right_pt.pixel, nullptr);
  EXPECT_EQ(right_pt.x, GridX{26});
  EXPECT_EQ(right_pt.y, GridY{0});
}

TEST_F(CheckPlacementTest, DiamondSearchOrderingAndTieBreaking)
{
  odb::dbInst* cell = makeCell(
      "INV_X1", "cell", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);
  ASSERT_EQ(cell->getMaster()->getWidth(), 2 * kSiteWidth);

  dp_.importDb();
  dp_.initGrid();
  dp_.max_displacement_x_ = 12;
  dp_.max_displacement_y_ = 2;
  Node* node = dp_.network_->getNode(cell);
  ASSERT_NE(node, nullptr);

  auto block_all = [&] {
    for (GridY y{0}; y < dp_.grid_->getRowCount(); ++y) {
      for (GridX x{0}; x < dp_.grid_->getRowSiteCount(); ++x) {
        if (Pixel* p = dp_.grid_->gridPixel(x, y)) {
          p->cell = dp_.dummy_cell_.get();
        }
      }
    }
  };
  auto open_cell = [&](int x, int y) {
    dp_.grid_->gridPixel(GridX{x}, GridY{y})->cell = nullptr;
    dp_.grid_->gridPixel(GridX{x + 1}, GridY{y})->cell = nullptr;
  };

  constexpr int cx = 9;
  constexpr int cy = 1;
  const auto finder = dp_.siteFinder();

  // Horizontal DBU distance (7 * 380 = 2660) < kRowHeight (2800): same row
  // wins.
  block_all();
  open_cell(cx + 7, cy);
  open_cell(cx, cy - 1);
  PixelPt pt = finder.diamondSearch(node, GridX{cx}, GridY{cy});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{cx + 7});
  EXPECT_EQ(pt.y, GridY{cy});

  // kRowHeight (2800) < horizontal DBU distance (8 * 380 = 3040): adj row wins.
  block_all();
  open_cell(cx + 8, cy);
  open_cell(cx, cy - 1);
  pt = finder.diamondSearch(node, GridX{cx}, GridY{cy});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{cx});
  EXPECT_EQ(pt.y, GridY{cy - 1});

  // Within-row tie-breaking: -dx before +dx.
  block_all();
  open_cell(cx - 3, cy);
  open_cell(cx + 3, cy);
  pt = finder.diamondSearch(node, GridX{cx}, GridY{cy});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{cx - 3});
  EXPECT_EQ(pt.y, GridY{cy});

  // Cross-row tie-breaking: -dy before +dy (both 380 + 2800 = 3180 DBU).
  // Note: kRowHeight (2800) is not an integer multiple of kSiteWidth (380),
  // so no same-row site is equidistant to an adjacent-row site in this fixture.
  block_all();
  open_cell(cx + 1, cy - 1);
  open_cell(cx - 1, cy + 1);
  ASSERT_TRUE(finder.canBePlaced(node, GridX{cx - 1}, GridY{cy + 1}));
  pt = finder.diamondSearch(node, GridX{cx}, GridY{cy});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{cx + 1});
  EXPECT_EQ(pt.y, GridY{cy - 1});

  // One-sided expansion from a grid edge (x == rx_min == 0).
  block_all();
  open_cell(4, cy);
  pt = finder.diamondSearch(node, GridX{0}, GridY{cy});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{4});
  EXPECT_EQ(pt.y, GridY{cy});

  // Exact max_displacement_x boundary (12): 13 away fails, 12 away succeeds.
  block_all();
  open_cell(cx + 13, cy);
  EXPECT_EQ(finder.diamondSearch(node, GridX{cx}, GridY{cy}).pixel, nullptr);
  open_cell(cx + 12, cy);
  pt = finder.diamondSearch(node, GridX{cx}, GridY{cy});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{cx + 12});
  EXPECT_EQ(pt.y, GridY{cy});

  // Off-grid center (-2, -1) clamps into [0, ...] without throwing and finds
  // the nearest open site.
  block_all();
  open_cell(3, 0);
  pt = finder.diamondSearch(node, GridX{-2}, GridY{-1});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{3});
  EXPECT_EQ(pt.y, GridY{0});

  // Lazy row expansion two rows out; also lands on the top row with a
  // non-zero core origin, so the core-height trim must not drop it.
  block_all();
  open_cell(cx, cy + 2);
  pt = finder.diamondSearch(node, GridX{cx}, GridY{cy});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{cx});
  EXPECT_EQ(pt.y, GridY{cy + 2});

  // Core-height trim removes the top row for a double-height cell.
  odb::dbMaster* tall = odb::dbMaster::create(lib_, "TALL_X1");
  tall->setType(odb::dbMasterType::CORE);
  tall->setSite(site_);
  tall->setWidth(2 * kSiteWidth);
  tall->setHeight(2 * kRowHeight);
  tall->setSymmetryX();
  tall->setSymmetryY();
  tall->setFrozen();
  odb::dbInst* tall_inst = makeCell(
      "TALL_X1", "tall", {kCoreX, kCoreY}, odb::dbPlacementStatus::PLACED);
  dp_.importDb();
  dp_.initGrid();
  Node* tall_node = dp_.network_->getNode(tall_inst);
  ASSERT_NE(tall_node, nullptr);
  dp_.max_displacement_x_ = 0;
  dp_.max_displacement_y_ = 0;
  EXPECT_EQ(
      dp_.siteFinder().diamondSearch(tall_node, GridX{cx}, GridY{3}).pixel,
      nullptr);
  dp_.max_displacement_y_ = 1;
  pt = dp_.siteFinder().diamondSearch(tall_node, GridX{cx}, GridY{3});
  ASSERT_NE(pt.pixel, nullptr);
  EXPECT_EQ(pt.x, GridX{cx});
  EXPECT_EQ(pt.y, GridY{2});
}

TEST_F(CheckPlacementTest, RoughLegalizeCellWithoutGridLeavesMacro)
{
  // No dpl command has run, so the grid was never made. The resizer calls
  // roughLegalizeCell for a buffer it inserted under global route parasitics,
  // and the cell must be moved off a macro, which roughLegalizeCell finds in
  // the pixels.
  odb::dbInst* macro = makeCell("BLOCK1",
                                "macro",
                                {kCoreX + 10 * kSiteWidth, kCoreY},
                                odb::dbPlacementStatus::FIRM);
  odb::dbInst* buf = makeCell("BUF_X1",
                              "buf",
                              {kCoreX + 11 * kSiteWidth, kCoreY + kRowHeight},
                              odb::dbPlacementStatus::PLACED);
  ASSERT_NE(macro, nullptr);
  ASSERT_NE(buf, nullptr);

  const odb::Rect macro_box = macro->getBBox()->getBox();
  ASSERT_TRUE(buf->getBBox()->getBox().overlaps(macro_box));

  dp_.roughLegalizeCell(buf);

  EXPECT_FALSE(buf->getBBox()->getBox().overlaps(macro_box));
}

TEST_F(CheckPlacementTest, RoughLegalizeCellRebuildsReleasedGridOnce)
{
  // detailed_placement frees the pixels on return. The first roughLegalizeCell
  // after it makes them again; the ones after that use them as they are.
  odb::dbInst* macro = makeCell("BLOCK1",
                                "macro",
                                {kCoreX + 10 * kSiteWidth, kCoreY},
                                odb::dbPlacementStatus::FIRM);
  odb::dbInst* buf = makeCell("BUF_X1",
                              "buf",
                              {kCoreX + 24 * kSiteWidth, kCoreY},
                              odb::dbPlacementStatus::PLACED);
  ASSERT_NE(macro, nullptr);
  ASSERT_NE(buf, nullptr);

  dp_.detailedPlacement(/*max_displacement_x=*/0, /*max_displacement_y=*/0);
  ASSERT_FALSE(dp_.grid_->hasPixels());
  ASSERT_GT(dp_.grid_->getRowCount().v, 0);

  const odb::Rect macro_box = macro->getBBox()->getBox();
  buf->setLocation(kCoreX + 11 * kSiteWidth, kCoreY + kRowHeight);
  dp_.roughLegalizeCell(buf);
  EXPECT_FALSE(buf->getBBox()->getBox().overlaps(macro_box));
  ASSERT_TRUE(dp_.grid_->hasPixels());

  // Making the grid again resets every pixel, so a mark left in one
  // survives the second call only if that call kept the grid.
  Pixel* pixel = dp_.grid_->gridPixel(GridX{0}, GridY{0});
  ASSERT_NE(pixel, nullptr);
  pixel->util = 42.0;

  buf->setLocation(kCoreX + 12 * kSiteWidth, kCoreY + kRowHeight);
  dp_.roughLegalizeCell(buf);
  EXPECT_FALSE(buf->getBBox()->getBox().overlaps(macro_box));
  EXPECT_EQ(dp_.grid_->gridPixel(GridX{0}, GridY{0})->util, 42.0);
}

TEST_F(CheckPlacementTest, ContainedAndAbuttingStripeViasDoNotBlockSignalPin)
{
  odb::dbInst* buf = makeCell(
      "BUF_X1", "buf", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  ASSERT_NE(buf, nullptr);
  odb::dbNet* signal = odb::dbNet::create(block_, "sig");
  buf->findITerm("A")->connect(signal);

  odb::dbNet* power = odb::dbNet::create(block_, "VDD");
  power->setSigType(odb::dbSigType::POWER);
  power->setSpecial();
  odb::dbSWire* wire = odb::dbSWire::create(power, odb::dbWireType::ROUTED);
  odb::dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);

  // Two abutting horizontal metal1 followpin rails at the top of row 0.
  const int rail_ylo = kCoreY + kRowHeight - 100;
  const int rail_yhi = kCoreY + kRowHeight + 100;
  const int split_x = kCoreX + kSiteWidth;
  ASSERT_NE(odb::dbSBox::create(wire,
                                metal1,
                                kCoreX,
                                rail_ylo,
                                split_x,
                                rail_yhi,
                                odb::dbWireShapeType::FOLLOWPIN),
            nullptr);
  ASSERT_NE(odb::dbSBox::create(wire,
                                metal1,
                                split_x,
                                rail_ylo,
                                kCoreX + 8 * kSiteWidth,
                                rail_yhi,
                                odb::dbWireShapeType::FOLLOWPIN),
            nullptr);

  // A via whose metal1 enclosure straddles split_x while staying inside
  // [rail_ylo, rail_yhi] adds no pin blockage outside the rail.
  odb::dbVia* via = odb::dbVia::create(block_, "rail_via");
  odb::dbBox::create(via, metal1, -80, -80, 80, 80);
  ASSERT_NE(odb::dbSBox::create(wire,
                                via,
                                split_x,
                                kCoreY + kRowHeight,
                                odb::dbWireShapeType::FOLLOWPIN),
            nullptr);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false), "");
}

TEST_F(CheckPlacementTest, DegenerateVerticalStripeBlocksPinAccess)
{
  odb::dbInst* buf = makeCell(
      "BUF_X1", "buf", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  ASSERT_NE(buf, nullptr);
  odb::dbNet* signal = odb::dbNet::create(block_, "input");
  buf->findITerm("A")->connect(signal);

  odb::dbNet* power = odb::dbNet::create(block_, "VDD");
  power->setSigType(odb::dbSigType::POWER);
  power->setSpecial();
  odb::dbSWire* wire = odb::dbSWire::create(power, odb::dbWireType::ROUTED);
  odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
  ASSERT_NE(metal2, nullptr);

  // A zero-width vertical metal2 stripe inside site 1 has no area to
  // subtract from via metal, but it still blocks the pin's via access.
  const int x = kCoreX + kSiteWidth + kSiteWidth / 2;
  ASSERT_NE(odb::dbSBox::create(wire,
                                metal2,
                                x,
                                kCoreY,
                                x,
                                kCoreY + kRowHeight,
                                odb::dbWireShapeType::STRIPE),
            nullptr);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false),
            "DPL-0041");
  EXPECT_EQ(failureCount("Blocked_layers_failures"), 1);
}

TEST_F(CheckPlacementTest, ProtrudingViaMetalOutsideStripeBlocksSignalPin)
{
  odb::dbInst* buf = makeCell(
      "BUF_X1", "buf", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  ASSERT_NE(buf, nullptr);
  odb::dbITerm* pin_a = buf->findITerm("A");
  ASSERT_NE(pin_a, nullptr);
  odb::dbNet* signal = odb::dbNet::create(block_, "sig");
  pin_a->connect(signal);
  const odb::Rect pin_bbox = pin_a->getBBox();

  odb::dbNet* power = odb::dbNet::create(block_, "VDD");
  power->setSigType(odb::dbSigType::POWER);
  power->setSpecial();
  odb::dbSWire* wire = odb::dbSWire::create(power, odb::dbWireType::ROUTED);
  odb::dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);

  // Horizontal stripe clear of pin_a, plus a via pad protruding down onto
  // pin_a's metal1 geometry.
  const int rail_ylo = kCoreY + kRowHeight - 80;
  const int rail_yhi = kCoreY + kRowHeight + 80;
  ASSERT_NE(odb::dbSBox::create(wire,
                                metal1,
                                kCoreX,
                                rail_ylo,
                                kCoreX + 8 * kSiteWidth,
                                rail_yhi,
                                odb::dbWireShapeType::FOLLOWPIN),
            nullptr);
  odb::dbVia* tall_via = odb::dbVia::create(block_, "protruding_via");
  odb::dbBox::create(tall_via,
                     metal1,
                     -40,
                     pin_bbox.yCenter() - (kCoreY + kRowHeight) - 20,
                     40,
                     40);
  ASSERT_NE(odb::dbSBox::create(wire,
                                tall_via,
                                pin_bbox.xCenter(),
                                kCoreY + kRowHeight,
                                odb::dbWireShapeType::STRIPE),
            nullptr);

  EXPECT_EQ(runCheck(/*check_fixed=*/true, /*check_placeable=*/false),
            "DPL-0041");
  EXPECT_EQ(failureCount("Blocked_layers_failures"), 1);
}

TEST(DetailedMgrTest, RequiresConnectivity)
{
  utl::Logger logger;
  Architecture arch;
  arch.setMinX(DbuX{0});
  arch.setMaxX(DbuX{1000});
  arch.setMinY(DbuY{0});
  arch.setMaxY(DbuY{1000});
  Architecture::Row* row = arch.createAndAddRow();
  row->setHeight(DbuY{1000});
  Network network(&logger);
  Grid grid(&logger);

  EXPECT_FALSE(network.hasConnectivity());
  try {
    DetailedMgr mgr(&arch, &network, &grid, nullptr, &logger);
    FAIL() << "Expected DetailedMgr to reject Network without connectivity";
  } catch (const std::runtime_error& err) {
    EXPECT_EQ(std::string(err.what()), "DPL-0403");
  }

  network.setHasConnectivity(true);
  EXPECT_TRUE(network.hasConnectivity());
  EXPECT_NO_THROW(
      { DetailedMgr mgr(&arch, &network, &grid, nullptr, &logger); });

  network.clear();
  EXPECT_FALSE(network.hasConnectivity());
  try {
    DetailedMgr mgr(&arch, &network, &grid, nullptr, &logger);
    FAIL() << "Expected DetailedMgr to reject Network after clear()";
  } catch (const std::runtime_error& err) {
    EXPECT_EQ(std::string(err.what()), "DPL-0403");
  }
}

TEST_F(CheckPlacementTest, RoughLegalizeCellMovesOffAbuttingMacros)
{
  odb::dbInst* macro1 = makeCell("BLOCK1",
                                 "macro1",
                                 {kCoreX + 10 * kSiteWidth, kCoreY},
                                 odb::dbPlacementStatus::FIRM);
  ASSERT_NE(macro1, nullptr);
  const odb::Rect macro1_box = macro1->getBBox()->getBox();

  odb::dbInst* macro2 = makeCell("BLOCK1",
                                 "macro2",
                                 {macro1_box.xMax(), kCoreY},
                                 odb::dbPlacementStatus::FIRM);
  ASSERT_NE(macro2, nullptr);
  const odb::Rect macro2_box = macro2->getBBox()->getBox();

  // Place buf inside macro1 near the shared edge with macro2; moving to
  // macro1's nearest edge (right) would land on macro2.
  odb::dbInst* buf
      = makeCell("BUF_X1",
                 "buf",
                 {macro1_box.xMax() - 2 * kSiteWidth, kCoreY + kRowHeight},
                 odb::dbPlacementStatus::PLACED);
  ASSERT_NE(buf, nullptr);
  ASSERT_TRUE(buf->getBBox()->getBox().overlaps(macro1_box));

  dp_.roughLegalizeCell(buf);

  const odb::Rect moved_box = buf->getBBox()->getBox();
  EXPECT_FALSE(moved_box.overlaps(macro1_box));
  EXPECT_FALSE(moved_box.overlaps(macro2_box));
}

TEST_F(CheckPlacementTest, RoughLegalizeCellMovesOffMisalignedMacro)
{
  // Macro shifted by < half a site/row so naive rounding via legalPt would
  // snap back onto the macro's own covered pixels.
  odb::dbInst* macro = makeCell(
      "BLOCK1",
      "macro",
      {kCoreX + 10 * kSiteWidth + kSiteWidth / 4, kCoreY + kRowHeight / 4},
      odb::dbPlacementStatus::FIRM);
  ASSERT_NE(macro, nullptr);
  const odb::Rect macro_box = macro->getBBox()->getBox();

  odb::dbInst* buf = makeCell(
      "BUF_X1",
      "buf",
      {macro_box.xMax() - 2 * kSiteWidth, macro_box.yMin() + kRowHeight},
      odb::dbPlacementStatus::PLACED);
  ASSERT_NE(buf, nullptr);
  ASSERT_TRUE(buf->getBBox()->getBox().overlaps(macro_box));

  dp_.roughLegalizeCell(buf);

  EXPECT_FALSE(buf->getBBox()->getBox().overlaps(macro_box));
}

TEST_F(CheckPlacementTest, RoughLegalizeCellMovesAroundLShapedAbuttingMacros)
{
  // macro1 along left core edge, macro2 abutting macro1 on the right and
  // spanning the bottom rows so escaping requires stepping around the corner.
  odb::dbInst* macro1 = makeCell(
      "BLOCK1", "macro1", {kCoreX, kCoreY}, odb::dbPlacementStatus::FIRM);
  ASSERT_NE(macro1, nullptr);
  const odb::Rect macro1_box = macro1->getBBox()->getBox();

  odb::dbInst* macro2 = makeCell("BLOCK1",
                                 "macro2",
                                 {macro1_box.xMax(), kCoreY},
                                 odb::dbPlacementStatus::FIRM);
  ASSERT_NE(macro2, nullptr);
  const odb::Rect macro2_box = macro2->getBBox()->getBox();

  odb::dbInst* macro3 = makeCell("BLOCK1",
                                 "macro3",
                                 {kCoreX, macro1_box.yMax()},
                                 odb::dbPlacementStatus::FIRM);
  ASSERT_NE(macro3, nullptr);
  const odb::Rect macro3_box = macro3->getBBox()->getBox();

  // Cell inside macro1 near macro2; open space is above macro2.
  odb::dbInst* buf = makeCell(
      "BUF_X1",
      "buf",
      {macro1_box.xMax() - 2 * kSiteWidth, macro1_box.yMax() - 2 * kRowHeight},
      odb::dbPlacementStatus::PLACED);
  ASSERT_NE(buf, nullptr);
  ASSERT_TRUE(buf->getBBox()->getBox().overlaps(macro1_box));

  dp_.roughLegalizeCell(buf);

  const odb::Rect moved_box = buf->getBBox()->getBox();
  EXPECT_FALSE(moved_box.overlaps(macro1_box));
  EXPECT_FALSE(moved_box.overlaps(macro2_box));
  EXPECT_FALSE(moved_box.overlaps(macro3_box));
}

TEST_F(CheckPlacementTest, RoughLegalizeCellFromDieMarginMovesOffEdgeMacro)
{
  // Macro on the core's bottom edge; the cell starts in the die margin
  // directly below it, so clamping it into the core lands it on the macro.
  odb::dbInst* macro = makeCell("BLOCK1",
                                "macro",
                                {kCoreX + 10 * kSiteWidth, kCoreY},
                                odb::dbPlacementStatus::FIRM);
  ASSERT_NE(macro, nullptr);
  const odb::Rect macro_box = macro->getBBox()->getBox();

  odb::dbInst* buf = makeCell("BUF_X1",
                              "buf",
                              {macro_box.xMin() + 2 * kSiteWidth, 0},
                              odb::dbPlacementStatus::PLACED);
  ASSERT_NE(buf, nullptr);
  ASSERT_LE(buf->getBBox()->getBox().yMax(), kCoreY);

  dp_.roughLegalizeCell(buf);

  EXPECT_FALSE(buf->getBBox()->getBox().overlaps(macro_box));
}

namespace {

// Higher routing layers isolate supply-via checks from legacy pin blockages.
class FixedSupplyViaTest : public tst::Nangate45Fixture
{
 protected:
  static constexpr int kSiteWidth = 380;
  static constexpr int kRowHeight = 2800;
  static constexpr int kCellX = 10 * kSiteWidth;

  void SetUp() override
  {
    odb::dbTech* tech = db_->getTech();
    routing_ = odb::dbTechLayer::create(
        tech, "zero_metal", odb::dbTechLayerType::ROUTING);
    cut_
        = odb::dbTechLayer::create(tech, "zero_cut", odb::dbTechLayerType::CUT);
    odb::dbTechLayer* top = odb::dbTechLayer::create(
        tech, "zero_top", odb::dbTechLayerType::ROUTING);
    routing_->setSpacing(0);
    cut_->setSpacing(0);
    top->setSpacing(0);
    via_ = odb::dbTechVia::create(tech, "zero_via");
    odb::dbBox::create(via_, routing_, -50, -50, 50, 50);
    odb::dbBox::create(via_, cut_, -50, -50, 50, 50);
    odb::dbBox::create(via_, top, -50, -50, 50, 50);

    site_ = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
    ASSERT_NE(site_, nullptr);
    makeRowAndSupply();
  }

  void makeRowAndSupply()
  {
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    block_->setDieArea(odb::Rect(0, 0, 32 * kSiteWidth, kRowHeight));
    makeRow();
    supply_ = odb::dbNet::create(block_, "VDD");
    supply_->setSigType(odb::dbSigType::POWER);
    supply_->setSpecial();
  }

  void makeRow(const odb::dbOrientType orient = odb::dbOrientType::R0)
  {
    odb::dbRow::create(block_,
                       "ROW_0",
                       site_,
                       0,
                       0,
                       orient,
                       odb::dbRowDir::HORIZONTAL,
                       32,
                       kSiteWidth);
    block_->setCoreArea(block_->computeCoreArea());
  }

  void makeCell(odb::dbTechLayer* layer,
                const bool terminal = false,
                const odb::dbSigType sig_type = odb::dbSigType::POWER,
                const odb::dbOrientType orient = odb::dbOrientType::R0)
  {
    odb::dbMaster* master = odb::dbMaster::create(lib_, "VIA_CELL");
    master->setType(odb::dbMasterType::CORE);
    master->setWidth(kSiteWidth);
    master->setHeight(kRowHeight);
    master->setSite(site_);
    if (orient == odb::dbOrientType::MX) {
      master->setSymmetryX();
      site_->setSymmetryX();
      odb::dbRow::destroy(*block_->getRows().begin());
      makeRow(orient);
    }
    if (terminal) {
      odb::dbMTerm* term
          = odb::dbMTerm::create(master, "P", odb::dbIoType::INOUT, sig_type);
      odb::dbMPin* pin = odb::dbMPin::create(term);
      odb::dbBox::create(pin, layer, 50, 100, 150, 200);
    } else {
      odb::dbBox::create(master, layer, 50, 100, 150, 200);
    }
    master->setFrozen();
    inst_ = makeInst(block_,
                     master,
                     "cell",
                     {
                         .location = {kCellX, 0},
                         .status = odb::dbPlacementStatus::PLACED,
                         .iterms = {},
                     });
    inst_->setLocationOrient(orient);
  }

  void addVia(const int offset_x = 100, const int offset_y = 150)
  {
    odb::dbSWire* wire = odb::dbSWire::create(supply_, odb::dbWireType::ROUTED);
    ASSERT_NE(odb::dbSBox::create(wire,
                                  via_,
                                  kCellX + offset_x,
                                  offset_y,
                                  odb::dbWireShapeType::STRIPE),
              nullptr);
  }

  void legalizePdn()
  {
    dp_.detailedPlacement(0,
                          0,
                          "",
                          /*incremental=*/false,
                          /*use_diamond_legalizer=*/true,
                          -1,
                          -1,
                          -1.0,
                          /*disable_window_extension=*/false,
                          /*quiet=*/false,
                          /*pdn_aware=*/true);
    EXPECT_NO_THROW(dp_.checkPlacement(false));
  }

  void expectOneSiteMove(const odb::dbInst* inst, const int initial_x)
  {
    const odb::Point location = inst->getLocation();
    EXPECT_EQ(std::abs(location.x() - initial_x), kSiteWidth);
    EXPECT_EQ(location.y(), 0);
  }

  odb::dbSite* site_ = nullptr;
  odb::dbTechLayer* routing_ = nullptr;
  odb::dbTechLayer* cut_ = nullptr;
  odb::dbTechVia* via_ = nullptr;
  odb::dbNet* supply_ = nullptr;
  odb::dbInst* inst_ = nullptr;
  Opendp dp_{db_.get(), &logger_};
};

TEST_F(FixedSupplyViaTest, ZeroSpacingCutOverlap)
{
  makeCell(cut_);
  addVia();
  legalizePdn();
  expectOneSiteMove(inst_, kCellX);
}

TEST_F(FixedSupplyViaTest, DrcFillPadBlocksConflictingCellShape)
{
  makeCell(routing_);
  odb::dbSWire* wire = odb::dbSWire::create(supply_, odb::dbWireType::ROUTED);
  ASSERT_NE(odb::dbSBox::create(wire,
                                routing_,
                                kCellX + 50,
                                100,
                                kCellX + 150,
                                200,
                                odb::dbWireShapeType::DRCFILL),
            nullptr);
  legalizePdn();
  expectOneSiteMove(inst_, kCellX);
}

TEST_F(FixedSupplyViaTest, ZeroSpacingRoutingOverlap)
{
  makeCell(routing_);
  addVia();
  legalizePdn();
  expectOneSiteMove(inst_, kCellX);
}

TEST_F(FixedSupplyViaTest, ZeroSpacingDifferentNetPinOverlap)
{
  makeCell(routing_, /*terminal=*/true);
  odb::dbNet* other = odb::dbNet::create(block_, "OTHER");
  other->setSigType(odb::dbSigType::POWER);
  inst_->findITerm("P")->connect(other);
  addVia();
  logger_.redirectStringBegin();
  legalizePdn();
  const std::string log = logger_.redirectStringEnd();
  EXPECT_EQ(log.find("DPL-0502"), std::string::npos);
  expectOneSiteMove(inst_, kCellX);
}

TEST_F(FixedSupplyViaTest, ZeroSpacingSameNetPinOverlap)
{
  makeCell(routing_, /*terminal=*/true);
  inst_->findITerm("P")->connect(supply_);
  addVia();
  logger_.redirectStringBegin();
  legalizePdn();
  const std::string log = logger_.redirectStringEnd();
  EXPECT_EQ(log.find("DPL-0502"), std::string::npos);
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
}

TEST_F(FixedSupplyViaTest, UnconnectedSupplyPinWarnsOnce)
{
  makeCell(routing_, /*terminal=*/true);
  const int second_x = kCellX + 3 * kSiteWidth;
  odb::dbInst* second = makeInst(block_,
                                 inst_->getMaster(),
                                 "second_cell",
                                 {
                                     .location = {second_x, 0},
                                     .status = odb::dbPlacementStatus::PLACED,
                                     .iterms = {},
                                 });
  addVia();
  addVia(/*offset_x=*/3 * kSiteWidth + 100);
  logger_.redirectStringBegin();
  legalizePdn();
  const std::string log = logger_.redirectStringEnd();
  const size_t warning = log.find("DPL-0502");
  ASSERT_NE(warning, std::string::npos);
  EXPECT_EQ(log.find("DPL-0502", warning + 1), std::string::npos);
  EXPECT_NE(log.find("Unconnected supply pin"), std::string::npos);
  EXPECT_NE(log.find("/P prevents same-net PDN exemptions"), std::string::npos);
  expectOneSiteMove(inst_, kCellX);
  expectOneSiteMove(second, second_x);
  EXPECT_EQ(inst_->findITerm("P")->getNet(), nullptr);
  EXPECT_EQ(second->findITerm("P")->getNet(), nullptr);
}

TEST_F(FixedSupplyViaTest, NegotiationParallelPdnAwareDeterministicWarning)
{
  constexpr int kRows = 16;
  constexpr int kSites = 256;
  constexpr int kCells = 1280;

  auto run_with_threads = [&](const int threads) {
    odb::dbBlock::destroy(block_);
    block_ = odb::dbBlock::create(chip_, "pdn_par_test");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    block_->setDieArea(
        odb::Rect(0, 0, kSites * kSiteWidth, kRows * kRowHeight));
    for (int r = 0; r < kRows; ++r) {
      odb::dbRow::create(block_,
                         ("PROW_" + std::to_string(r)).c_str(),
                         site_,
                         0,
                         r * kRowHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kSites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());

    supply_ = odb::dbNet::create(block_, "VDD");
    supply_->setSigType(odb::dbSigType::POWER);
    supply_->setSpecial();

    odb::dbMaster* master = lib_->findMaster("VIA_PAR_CELL");
    if (master == nullptr) {
      master = odb::dbMaster::create(lib_, "VIA_PAR_CELL");
      master->setType(odb::dbMasterType::CORE);
      master->setWidth(kSiteWidth);
      master->setHeight(kRowHeight);
      master->setSite(site_);
      odb::dbMTerm* term = odb::dbMTerm::create(
          master, "P", odb::dbIoType::INOUT, odb::dbSigType::POWER);
      odb::dbMPin* pin = odb::dbMPin::create(term);
      odb::dbBox::create(pin, routing_, 50, 100, 150, 200);
      master->setFrozen();
    }

    odb::dbSWire* wire = odb::dbSWire::create(supply_, odb::dbWireType::ROUTED);
    std::vector<odb::dbInst*> insts;
    insts.reserve(kCells);
    for (int i = 0; i < kCells; ++i) {
      const int r = i % kRows;
      const int sx = 2 + (i / kRows) * 3;
      odb::dbInst* inst
          = makeInst(block_,
                     master,
                     ("via_c_" + std::to_string(i)).c_str(),
                     {
                         .location = {sx * kSiteWidth, r * kRowHeight},
                         .status = odb::dbPlacementStatus::PLACED,
                         .iterms = {},
                     });
      insts.push_back(inst);
      // Leave multiple cells' supply pins unconnected over fixed vias.
      if (i >= 5 && i % 40 == 5) {
        EXPECT_NE(odb::dbSBox::create(wire,
                                      via_,
                                      sx * kSiteWidth + 100,
                                      r * kRowHeight + 150,
                                      odb::dbWireShapeType::STRIPE),
                  nullptr);
      } else {
        inst->findITerm("P")->connect(supply_);
      }
    }

    Opendp dp(db_.get(), &logger_);
    dp.setThreadCount(threads);
    logger_.redirectStringBegin();
    dp.detailedPlacement(0,
                         0,
                         "",
                         /*incremental=*/false,
                         /*use_diamond_legalizer=*/false,
                         -1,
                         -1,
                         -1.0,
                         /*disable_window_extension=*/false,
                         /*quiet=*/false,
                         /*pdn_aware=*/true);
    const std::string log = logger_.redirectStringEnd();
    EXPECT_NO_THROW(dp.checkPlacement(/*verbose=*/false));

    std::vector<std::tuple<int, int, int>> placements;
    placements.reserve(insts.size());
    for (odb::dbInst* inst : insts) {
      const odb::Point pt = inst->getLocation();
      placements.emplace_back(pt.x(), pt.y(), inst->getOrient().getValue());
    }
    return std::pair{placements, log};
  };

  auto extract_dpl_0502 = [](const std::string& log) {
    const size_t pos = log.find("DPL-0502");
    EXPECT_NE(pos, std::string::npos);
    EXPECT_EQ(log.find("DPL-0502", pos + 1), std::string::npos);
    const size_t eol = log.find('\n', pos);
    return log.substr(pos, eol == std::string::npos ? eol : eol - pos);
  };

  const auto [ref_placements, ref_log] = run_with_threads(1);
  const std::string ref_warn = extract_dpl_0502(ref_log);
  EXPECT_NE(ref_warn.find("via_c_5/P"), std::string::npos);

  for (const int threads : {4, 8}) {
    const auto [placements, log] = run_with_threads(threads);
    EXPECT_EQ(placements, ref_placements);
    EXPECT_EQ(extract_dpl_0502(log), ref_warn);
  }
}

TEST_F(FixedSupplyViaTest, NegotiationParallelSearchDeferredSupplyWarning)
{
  // Place all unconnected-supply cells away from fixed supply vias initially
  // so initDirtyLegality() does not trigger DPL-0502 before
  // negotiationIterParallel() runs. Inside the parallel chunk, earlier cells
  // have connected supply pins while later stacked cells probe adjacent fixed
  // vias during findBestLocation(); deferring warnings around the chunk loop
  // keeps the selected DPL-0502 instance deterministic across thread counts.
  constexpr int kRows = 16;
  constexpr int kSites = 256;
  constexpr int kPairs = 128;
  constexpr int kConnectedPairs = 55;

  auto run_with_threads = [&](const int threads) {
    odb::dbBlock::destroy(block_);
    block_ = odb::dbBlock::create(chip_, "pdn_par_search_warn");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    block_->setDieArea(
        odb::Rect(0, 0, kSites * kSiteWidth, kRows * kRowHeight));
    for (int r = 0; r < kRows; ++r) {
      odb::dbRow::create(block_,
                         ("PSROW_" + std::to_string(r)).c_str(),
                         site_,
                         0,
                         r * kRowHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kSites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());

    supply_ = odb::dbNet::create(block_, "VDD");
    supply_->setSigType(odb::dbSigType::POWER);
    supply_->setSpecial();

    odb::dbMaster* master = lib_->findMaster("VIA_PAR_SEARCH_CELL");
    if (master == nullptr) {
      master = odb::dbMaster::create(lib_, "VIA_PAR_SEARCH_CELL");
      master->setType(odb::dbMasterType::CORE);
      master->setWidth(kSiteWidth);
      master->setHeight(kRowHeight);
      master->setSite(site_);
      odb::dbMTerm* term = odb::dbMTerm::create(
          master, "P", odb::dbIoType::INOUT, odb::dbSigType::POWER);
      odb::dbMPin* pin = odb::dbMPin::create(term);
      odb::dbBox::create(pin, routing_, 50, 100, 150, 200);
      master->setFrozen();
    }

    odb::dbSWire* wire = odb::dbSWire::create(supply_, odb::dbWireType::ROUTED);
    std::vector<odb::dbInst*> insts;
    insts.reserve(static_cast<size_t>(2) * kPairs);
    for (int p = 0; p < kPairs; ++p) {
      const int r = p % kRows;
      const int sx = 4 + (p / kRows) * 6;
      for (int s = 0; s < 2; ++s) {
        const int idx = 2 * p + s;
        odb::dbInst* inst
            = makeInst(block_,
                       master,
                       ("via_s_" + std::to_string(idx)).c_str(),
                       {
                           .location = {sx * kSiteWidth, r * kRowHeight},
                           .status = odb::dbPlacementStatus::PLACED,
                           .iterms = {},
                       });
        insts.push_back(inst);
        if (p < kConnectedPairs) {
          inst->findITerm("P")->connect(supply_);
        }
      }
      // Put fixed vias on both immediate neighbors (not at sx) so the first
      // unconnected-supply check happens inside negotiationIterParallel().
      for (const int dx : {-1, 1}) {
        EXPECT_NE(odb::dbSBox::create(wire,
                                      via_,
                                      (sx + dx) * kSiteWidth + 100,
                                      r * kRowHeight + 150,
                                      odb::dbWireShapeType::STRIPE),
                  nullptr);
      }
    }

    Opendp dp(db_.get(), &logger_);
    dp.setThreadCount(threads);
    logger_.redirectStringBegin();
    dp.detailedPlacement(0,
                         0,
                         "",
                         /*incremental=*/false,
                         /*use_diamond_legalizer=*/false,
                         -1,
                         -1,
                         -1.0,
                         /*disable_window_extension=*/false,
                         /*quiet=*/false,
                         /*pdn_aware=*/true);
    const std::string log = logger_.redirectStringEnd();
    EXPECT_NO_THROW(dp.checkPlacement(/*verbose=*/false));

    std::vector<std::tuple<int, int, int>> placements;
    placements.reserve(insts.size());
    for (odb::dbInst* inst : insts) {
      const odb::Point pt = inst->getLocation();
      placements.emplace_back(pt.x(), pt.y(), inst->getOrient().getValue());
    }
    return std::pair{placements, log};
  };

  auto extract_dpl_0502 = [](const std::string& log) {
    const size_t pos = log.find("DPL-0502");
    EXPECT_NE(pos, std::string::npos);
    EXPECT_EQ(log.find("DPL-0502", pos + 1), std::string::npos);
    const size_t eol = log.find('\n', pos);
    return log.substr(pos, eol == std::string::npos ? eol : eol - pos);
  };

  const auto [ref_placements, ref_log] = run_with_threads(1);
  const std::string ref_warn = extract_dpl_0502(ref_log);
  EXPECT_NE(ref_warn.find("via_s_110/P"), std::string::npos);

  for (const int threads : {4, 8}) {
    for (int trial = 0; trial < 5; ++trial) {
      const auto [placements, log] = run_with_threads(threads);
      EXPECT_EQ(placements, ref_placements);
      EXPECT_EQ(extract_dpl_0502(log), ref_warn);
    }
  }
}

TEST_F(FixedSupplyViaTest, UnconnectedSignalPinDoesNotWarn)
{
  makeCell(routing_, /*terminal=*/true, odb::dbSigType::SIGNAL);
  addVia();
  logger_.redirectStringBegin();
  legalizePdn();
  const std::string log = logger_.redirectStringEnd();
  EXPECT_EQ(log.find("DPL-0502"), std::string::npos);
  expectOneSiteMove(inst_, kCellX);
}

TEST_F(FixedSupplyViaTest, ZeroSpacingCutHorizontalBoundaryTouch)
{
  makeCell(cut_);
  addVia(/*offset_x=*/200);
  legalizePdn();
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
}

TEST_F(FixedSupplyViaTest, ZeroSpacingCutVerticalBoundaryTouch)
{
  makeCell(cut_);
  addVia(/*offset_x=*/100, /*offset_y=*/250);
  legalizePdn();
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
}

TEST_F(FixedSupplyViaTest, ZeroSpacingCutOneDbuOverlap)
{
  makeCell(cut_);
  addVia(/*offset_x=*/199);
  legalizePdn();
  expectOneSiteMove(inst_, kCellX);
}

TEST_F(FixedSupplyViaTest, ZeroSpacingRoutingHorizontalBoundaryTouch)
{
  makeCell(routing_);
  addVia(/*offset_x=*/200);
  legalizePdn();
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
}

TEST_F(FixedSupplyViaTest, ZeroSpacingRoutingVerticalBoundaryTouch)
{
  makeCell(routing_);
  addVia(/*offset_x=*/100, /*offset_y=*/250);
  legalizePdn();
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
}

TEST_F(FixedSupplyViaTest, RoutingVerticalGapBelowSpacing)
{
  routing_->setSpacing(130);
  makeCell(routing_);
  // Via yMin 329 leaves a 129 DBU gap above the OBS yMax 200.
  addVia(/*offset_x=*/100, /*offset_y=*/379);
  legalizePdn();
  expectOneSiteMove(inst_, kCellX);
}

TEST_F(FixedSupplyViaTest, RoutingVerticalGapAtSpacing)
{
  routing_->setSpacing(130);
  makeCell(routing_);
  // A 130 DBU gap is legal and permits the vertically safe shortcut.
  addVia(/*offset_x=*/100, /*offset_y=*/380);
  legalizePdn();
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
}

TEST_F(FixedSupplyViaTest, MxAsymmetricRoutingOverlap)
{
  makeCell(routing_,
           /*terminal=*/false,
           odb::dbSigType::POWER,
           odb::dbOrientType::MX);
  // MX maps the OBS y=100..200 to y=2600..2700.
  addVia(/*offset_x=*/100, /*offset_y=*/2650);
  legalizePdn();
  expectOneSiteMove(inst_, kCellX);
  EXPECT_EQ(inst_->getOrient(), odb::dbOrientType::MX);
}

TEST_F(FixedSupplyViaTest, MxAsymmetricRoutingUntransformedViaClear)
{
  makeCell(routing_,
           /*terminal=*/false,
           odb::dbSigType::POWER,
           odb::dbOrientType::MX);
  addVia(/*offset_x=*/100, /*offset_y=*/150);
  legalizePdn();
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
  EXPECT_EQ(inst_->getOrient(), odb::dbOrientType::MX);
}

TEST_F(FixedSupplyViaTest, RecreatedBlockStartsWithPdnDisabled)
{
  cut_->setSpacing(20);
  makeCell(cut_);
  addVia();
  legalizePdn();
  ASSERT_NE(inst_->getLocation(), odb::Point(kCellX, 0));

  odb::dbMaster* master = inst_->getMaster();
  odb::dbBlock* old_block = block_;
  odb::dbBlock::destroy(block_);
  block_ = odb::dbBlock::create(chip_, "replacement");
  // Exercise ODB slot reuse without an intervening placement command.
  ASSERT_EQ(block_, old_block);
  makeRowAndSupply();
  inst_ = makeInst(block_,
                   master,
                   "cell",
                   {
                       .location = {kCellX, 0},
                       .status = odb::dbPlacementStatus::PLACED,
                       .iterms = {},
                   });
  addVia();
  EXPECT_NO_THROW(dp_.checkPlacement(false));
}

TEST_F(FixedSupplyViaTest, PlacementWithoutPdnResetsMode)
{
  cut_->setSpacing(20);
  makeCell(cut_);
  addVia();
  legalizePdn();
  ASSERT_NE(inst_->getLocation(), odb::Point(kCellX, 0));

  inst_->setLocation(kCellX, 0);
  dp_.detailedPlacementQuiet();
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
  EXPECT_NO_THROW(dp_.checkPlacement(false));
}

TEST_F(FixedSupplyViaTest, QuietWrapperKeepsPdnDisabled)
{
  cut_->setSpacing(20);
  makeCell(cut_);
  addVia();
  logger_.redirectStringBegin();
  dp_.detailedPlacementQuiet();
  const std::string log = logger_.redirectStringEnd();
  EXPECT_NE(log.find("DPL-0501"), std::string::npos);
  EXPECT_EQ(log.find("Core area:"), std::string::npos);
  EXPECT_EQ(inst_->getLocation(), odb::Point(kCellX, 0));
  EXPECT_NO_THROW(dp_.checkPlacement(false));
}

TEST_F(CheckPlacementTest, CountDRCViolationsEarlyExit)
{
  odb::dbCellEdgeSpacing* rule = odb::dbCellEdgeSpacing::create(db_->getTech());
  rule->setFirstEdgeType("E");
  rule->setSecondEdgeType("E");
  rule->setSpacing(3 * kSiteWidth);
  odb::dbMaster* master = lib_->findMaster("INV_X1");
  ASSERT_NE(master, nullptr);
  master->setFrozen();
  for (const odb::dbMasterEdgeType::EdgeDir dir :
       {odb::dbMasterEdgeType::LEFT, odb::dbMasterEdgeType::RIGHT}) {
    odb::dbMasterEdgeType* edge = odb::dbMasterEdgeType::create(master);
    edge->setEdgeDir(dir);
    edge->setEdgeType("E");
  }
  const int row1 = kCoreY + kRowHeight;
  const odb::dbPlacementStatus placed = odb::dbPlacementStatus::PLACED;
  odb::dbInst* anchor = makeCell(
      "INV_X1", "u_anchor", {kCoreX + 10 * kSiteWidth, row1}, placed);
  odb::dbInst* probe = makeCell("INV_X1", "u_probe", {kCoreX, row1}, placed);
  std::shared_ptr<Padding> padding = std::make_shared<Padding>();
  padding->setPaddingGlobal(GridX{1}, GridX{1});
  Grid grid(&logger_);
  grid.setCore(block_->getCoreArea());
  grid.examineRows(block_);
  grid.initGrid(db_.get(), block_, padding, 0, 0);
  PlacementDRC drc(&logger_, &grid, db_->getTech(), padding.get(), true);
  Network net(&logger_);
  net.setCore(block_->getCoreArea());
  net.addMaster(master, &grid, &drc);
  net.addNode(anchor);
  net.addNode(probe);
  grid.paintPixel(net.getNode(anchor));

  // Anchor [10, 12) + 1-site pad; 2-site probe at x=4/6/8/7 -> 0/1/2/3 DRCs.
  const Node* node = net.getNode(probe);
  const odb::dbOrientType r0 = odb::dbOrientType::R0;
  const std::array<std::pair<int, int>, 4> cases{
      {{4, 0}, {6, 1}, {8, 2}, {7, 3}},
  };
  for (const auto& [x, expected] : cases) {
    EXPECT_EQ(drc.countDRCViolations(node, GridX{x}, GridY{1}, r0, false),
              expected);
    for (int cap = 1; cap <= PlacementDRC::kNumCoreDrcChecks; ++cap) {
      EXPECT_EQ(
          drc.countDRCViolations(node, GridX{x}, GridY{1}, r0, false, cap),
          std::min(expected, cap));
    }
  }
}

TEST_F(CheckPlacementTest, MirroredOrientEdgeSpacing)
{
  odb::dbTech* tech = db_->getTech();
  odb::dbCellEdgeSpacing* rule = odb::dbCellEdgeSpacing::create(tech);
  rule->setFirstEdgeType("ETYPE_LEFT_ONLY");
  rule->setSecondEdgeType("ETYPE_LEFT_ONLY");
  rule->setSpacing(2 * kSiteWidth);

  odb::dbMaster* master = lib_->findMaster("INV_X1");
  ASSERT_NE(master, nullptr);
  master->setFrozen();
  odb::dbMasterEdgeType* left_edge = odb::dbMasterEdgeType::create(master);
  left_edge->setEdgeDir(odb::dbMasterEdgeType::LEFT);
  left_edge->setEdgeType("ETYPE_LEFT_ONLY");

  // Under MY on the left cell, its LEFT edge mirrors to its right side,
  // facing the right cell's unmirrored LEFT edge across a 1-site gap.
  odb::dbInst* left_inst
      = makeCell("INV_X1",
                 "u_left",
                 {kCoreX + 2 * kSiteWidth, kCoreY + kRowHeight},
                 odb::dbPlacementStatus::PLACED);
  left_inst->setOrient(odb::dbOrientType::MY);
  left_inst->setLocation(kCoreX + 2 * kSiteWidth, kCoreY + kRowHeight);
  makeCell("INV_X1",
           "u_right",
           {kCoreX + 4 * kSiteWidth, kCoreY + kRowHeight},
           odb::dbPlacementStatus::PLACED);

  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true),
            "DPL-0033");
  left_inst->setOrient(odb::dbOrientType::R0);
  left_inst->setLocation(kCoreX + 2 * kSiteWidth, kCoreY + kRowHeight);
  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true), "");
}

TEST_F(CheckPlacementTest, BackToBackEdgeSpacing)
{
  odb::dbTech* tech = db_->getTech();
  odb::dbCellEdgeSpacing* rule = odb::dbCellEdgeSpacing::create(tech);
  rule->setFirstEdgeType("ETYPE_LEFT_ONLY");
  rule->setSecondEdgeType("ETYPE_LEFT_ONLY");
  rule->setSpacing(3 * kSiteWidth);

  odb::dbMaster* master = lib_->findMaster("INV_X1");
  ASSERT_NE(master, nullptr);
  master->setFrozen();
  odb::dbMasterEdgeType* left_edge = odb::dbMasterEdgeType::create(master);
  left_edge->setEdgeDir(odb::dbMasterEdgeType::LEFT);
  left_edge->setEdgeType("ETYPE_LEFT_ONLY");

  // The two LEFT edges are 2 sites apart but both point left, so they are
  // back to back and the rule does not apply.
  makeCell("INV_X1",
           "u_left",
           {kCoreX + 2 * kSiteWidth, kCoreY + kRowHeight},
           odb::dbPlacementStatus::PLACED);
  makeCell("INV_X1",
           "u_right",
           {kCoreX + 4 * kSiteWidth, kCoreY + kRowHeight},
           odb::dbPlacementStatus::PLACED);
  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true), "");
}

TEST_F(CheckPlacementTest, EdgeTypeRange)
{
  odb::dbCellEdgeSpacing* rule = odb::dbCellEdgeSpacing::create(db_->getTech());
  rule->setFirstEdgeType("E");
  rule->setSecondEdgeType("E");
  rule->setSpacing(kSiteWidth);
  // INV_X1 is 2 sites wide; its TOP edge type covers only the second site.
  odb::dbMaster* master = lib_->findMaster("INV_X1");
  ASSERT_NE(master, nullptr);
  master->setFrozen();
  odb::dbMasterEdgeType* edge = odb::dbMasterEdgeType::create(master);
  edge->setEdgeDir(odb::dbMasterEdgeType::TOP);
  edge->setEdgeType("E");
  edge->setRangeBegin(kSiteWidth);
  edge->setRangeEnd(2 * kSiteWidth);

  std::shared_ptr<Padding> padding = std::make_shared<Padding>();
  Grid grid(&logger_);
  grid.setCore(block_->getCoreArea());
  grid.examineRows(block_);
  grid.initGrid(db_.get(), block_, padding, 0, 0);
  PlacementDRC drc(&logger_, &grid, db_->getTech(), padding.get(), true);
  Network net(&logger_);
  net.setCore(block_->getCoreArea());
  const Master* dpl_master = net.addMaster(master, &grid, &drc);

  const std::vector<MasterEdge>& edges
      = dpl_master->getEdges(odb::dbOrientType::R0);
  ASSERT_EQ(edges.size(), 1);
  EXPECT_EQ(edges[0].getBBox().xMin(), kSiteWidth);
  EXPECT_EQ(edges[0].getBBox().xMax(), 2 * kSiteWidth);
}

TEST_F(CheckPlacementTest, EdgeSpacingExceptAbutted)
{
  odb::dbCellEdgeSpacing* rule = odb::dbCellEdgeSpacing::create(db_->getTech());
  rule->setFirstEdgeType("E");
  rule->setSecondEdgeType("E");
  rule->setSpacing(2 * kSiteWidth);
  rule->setExceptAbutted(true);
  odb::dbMaster* master = lib_->findMaster("INV_X1");
  ASSERT_NE(master, nullptr);
  master->setFrozen();
  for (const odb::dbMasterEdgeType::EdgeDir dir :
       {odb::dbMasterEdgeType::LEFT, odb::dbMasterEdgeType::RIGHT}) {
    odb::dbMasterEdgeType* edge = odb::dbMasterEdgeType::create(master);
    edge->setEdgeDir(dir);
    edge->setEdgeType("E");
  }

  // Abutted cells are allowed; a 1-site gap is not.
  makeCell("INV_X1",
           "u_left",
           {kCoreX + 2 * kSiteWidth, kCoreY + kRowHeight},
           odb::dbPlacementStatus::PLACED);
  odb::dbInst* right = makeCell("INV_X1",
                                "u_right",
                                {kCoreX + 4 * kSiteWidth, kCoreY + kRowHeight},
                                odb::dbPlacementStatus::PLACED);
  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true), "");
  right->setLocation(kCoreX + 5 * kSiteWidth, kCoreY + kRowHeight);
  EXPECT_EQ(runCheck(/*check_fixed=*/false, /*check_placeable=*/true),
            "DPL-0033");
}

class SmallDisplacementHopelessTest : public tst::Nangate45Fixture
{
 protected:
  static constexpr int kSiteWidth = 380;
  static constexpr int kRowHeight = 2800;
  static constexpr int kNumSites = 100;
  static constexpr int kNumRows = 40;
  static constexpr int kFullRows = 5;
  static constexpr int kLeftStubSites = 10;

  void SetUp() override
  {
    site_ = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
    ASSERT_NE(site_, nullptr);
    block_->setDieArea(
        odb::Rect(0, 0, kNumSites * kSiteWidth, kNumRows * kRowHeight));
    for (int row = 0; row < kNumRows; ++row) {
      const odb::dbOrientType orient
          = (row % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX;
      const std::string name = "ROW_" + std::to_string(row);
      const int sites = (row < kFullRows) ? kNumSites : kLeftStubSites;
      odb::dbRow::create(block_,
                         name.c_str(),
                         site_,
                         0,
                         row * kRowHeight,
                         orient,
                         odb::dbRowDir::HORIZONTAL,
                         sites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());
  }

  void checkValidSitesReachable(const int max_disp_x, const int max_disp_y)
  {
    Grid grid(&logger_);
    grid.setCore(block_->getCoreArea());
    grid.examineRows(block_);
    grid.initGrid(db_.get(), block_, /*padding=*/{}, max_disp_x, max_disp_y);

    for (int y = 0; y < kNumRows; ++y) {
      const int valid_sites = (y < kFullRows) ? kNumSites : kLeftStubSites;
      for (int x = 0; x < valid_sites; ++x) {
        const Pixel& p = grid.pixel(GridY{y}, GridX{x});
        EXPECT_TRUE(p.is_valid) << "x=" << x << " y=" << y;
        EXPECT_FALSE(p.is_hopeless) << "max_disp=(" << max_disp_x << ","
                                    << max_disp_y << ") x=" << x << " y=" << y;
      }
    }

    // Far inside the upper-right site-less region remains hopeless.
    const Pixel& far_gap
        = grid.pixel(GridY{kNumRows - 1}, GridX{kNumSites - 1});
    EXPECT_FALSE(far_gap.is_valid);
    EXPECT_TRUE(far_gap.is_hopeless)
        << "max_disp=(" << max_disp_x << "," << max_disp_y << ")";
  }

  odb::dbSite* site_ = nullptr;
};

TEST_F(SmallDisplacementHopelessTest, ValidSitesStayReachableUnderSmallCaps)
{
  for (const int cap : {0, 1, 2, 3, 10, 19, 20, 21, 40}) {
    checkValidSitesReachable(/*max_disp_x=*/cap, /*max_disp_y=*/cap);
  }
  // Typical small micron cap (e.g. {5 5} um on Nangate45 -> 26 sites, 3 rows).
  checkValidSitesReachable(/*max_disp_x=*/26, /*max_disp_y=*/3);
}

TEST_F(SmallDisplacementHopelessTest, DiamondLegalizerHandlesSmallDisplacement)
{
  odb::dbMaster* inv = lib_->findMaster("INV_X1");
  ASSERT_NE(inv, nullptr);
  // Overlapping cells on valid rows plus one cell in the hopeless channel.
  auto* c0 = makeInst(block_,
                      inv,
                      "c0",
                      {
                          .location = {4 * kSiteWidth, 2 * kRowHeight},
                          .status = odb::dbPlacementStatus::PLACED,
                      });
  auto* c1 = makeInst(block_,
                      inv,
                      "c1",
                      {
                          .location = {4 * kSiteWidth, 2 * kRowHeight},
                          .status = odb::dbPlacementStatus::PLACED,
                      });
  auto* c_gap = makeInst(block_,
                         inv,
                         "c_gap",
                         {
                             .location = {60 * kSiteWidth, 30 * kRowHeight},
                             .status = odb::dbPlacementStatus::PLACED,
                         });
  ASSERT_NE(c0, nullptr);
  ASSERT_NE(c1, nullptr);
  ASSERT_NE(c_gap, nullptr);

  Opendp dp(db_.get(), &logger_);
  ASSERT_NO_THROW(dp.detailedPlacement(/*max_displacement_x=*/26,
                                       /*max_displacement_y=*/3,
                                       /*report_file_name=*/"",
                                       /*incremental=*/false,
                                       /*use_diamond_legalizer=*/true));
  EXPECT_NO_THROW(dp.checkPlacement(false));
}

TEST_F(CheckPlacementTest, CellRowUnitUniformPartialHalfRowAndFallback)
{
  auto* spc = odb::dbCellEdgeSpacing::create(db_->getTech());
  spc->setFirstEdgeType("E2");
  spc->setSecondEdgeType("E2");
  spc->setSpacing(1000);
  auto makeSite = [&](const char* name, int h) {
    auto* s = odb::dbSite::create(lib_, name);
    s->setClass(odb::dbSiteClass::CORE);
    s->setWidth(kSiteWidth);
    s->setHeight(h);
    return s;
  };
  auto* dbl = makeSite("DblSite", 2 * kRowHeight);
  auto* half = makeSite("HalfSite", kRowHeight / 2);
  auto makeM = [&](odb::dbLib* lib,
                   const char* name,
                   int h,
                   odb::dbSite* s,
                   odb::dbMasterEdgeType::EdgeDir dir,
                   int cr,
                   int hr) {
    auto* m = odb::dbMaster::create(lib, name);
    m->setType(odb::dbMasterType::CORE);
    m->setWidth(kSiteWidth * 2);
    m->setHeight(h);
    m->setSite(s);
    auto* e = odb::dbMasterEdgeType::create(m);
    e->setEdgeDir(dir);
    e->setEdgeType("E2");
    if (cr > 0) {
      e->setCellRow(cr);
    } else if (hr > 0) {
      e->setHalfRow(hr);
    }
    m->setFrozen();
    return m;
  };
  auto violates = [&](odb::dbMaster* lhs, odb::dbMaster* rhs, int y_rhs) {
    auto* a = makeInst(block_,
                       lhs,
                       "a",
                       {
                           .location = {kCoreX, kCoreY},
                           .status = odb::dbPlacementStatus::PLACED,
                       });
    auto* b
        = makeInst(block_,
                   rhs,
                   "b",
                   {
                       .location = {kCoreX + 3 * kSiteWidth, kCoreY + y_rhs},
                       .status = odb::dbPlacementStatus::PLACED,
                   });
    Opendp dp(db_.get(), &logger_);
    bool failed = false;
    try {
      dp.checkPlacement(false);
    } catch (const std::runtime_error&) {
      failed = true;
    }
    odb::dbInst::destroy(a);
    odb::dbInst::destroy(b);
    return failed;
  };
  constexpr auto kR = odb::dbMasterEdgeType::RIGHT;
  constexpr auto kL = odb::dbMasterEdgeType::LEFT;
  // 1) Uniform rows + library whose only multi-row cell declares CELLROW 1.
  auto* ulib = odb::dbLib::create(db_.get(), "uniform_partial", db_->getTech());
  auto* u_dbl = makeM(ulib, "U_DBL", 2 * kRowHeight, dbl, kR, 1, -1);
  auto* u_sgl = makeM(ulib, "U_SGL", kRowHeight, site_, kL, -1, -1);
  odb::dbRow::create(block_,
                     "ROW_DBL",
                     dbl,
                     kCoreX,
                     kCoreY,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     16,
                     kSiteWidth);
  EXPECT_TRUE(violates(u_dbl, u_sgl, 0));
  EXPECT_FALSE(violates(u_dbl, u_sgl, kRowHeight));
  // 2) Half+full rows: HALFROW 3, partial CELLROW 1, half-height CELLROW 1,
  //    and non-divisible height fallback (1.5x full row -> 3 grid rows).
  for (int i = 0; i < 4; ++i) {
    odb::dbRow::create(block_,
                       ("ROW_H" + std::to_string(i)).c_str(),
                       half,
                       kCoreX,
                       kCoreY + i * (kRowHeight / 2),
                       odb::dbOrientType::R0,
                       odb::dbRowDir::HORIZONTAL,
                       16,
                       kSiteWidth);
  }
  auto* mlib = odb::dbLib::create(db_.get(), "mixed_lib", db_->getTech());
  auto* m_half = makeM(mlib, "M_HALF", kRowHeight / 2, half, kR, 1, -1);
  auto* m_hl = makeM(mlib, "M_HL", kRowHeight / 2, half, kL, -1, -1);
  auto* m_p = makeM(mlib, "M_P", 2 * kRowHeight, dbl, kR, 1, -1);
  auto* m_hr = makeM(mlib, "M_HR", 2 * kRowHeight, dbl, kR, -1, 3);
  auto* m_odd = makeM(mlib, "M_ODD", 3 * kRowHeight / 2, half, kR, 1, -1);
  EXPECT_FALSE(violates(m_hr, u_sgl, 0));
  EXPECT_TRUE(violates(m_hr, u_sgl, kRowHeight));
  EXPECT_FALSE(violates(m_p, u_sgl, kRowHeight));
  EXPECT_TRUE(violates(m_half, m_hl, 0));
  EXPECT_TRUE(violates(m_odd, m_hl, 0));
  EXPECT_FALSE(violates(m_odd, m_hl, kRowHeight / 2));
}

TEST_F(SmallDisplacementHopelessTest,
       HeterogeneousPaddingAcrossDirtyTileBoundary)
{
  // Masters with asymmetric padding matching maliberty's example:
  //   X: left=3, right=0
  //   Y: left=0, right=3
  // Single row of 15 sites: tiles are [0..7] and [8..14].
  auto make_master = [&](const char* name) {
    auto* m = odb::dbMaster::create(lib_, name);
    m->setType(odb::dbMasterType::CORE);
    m->setSite(site_);
    m->setWidth(2 * kSiteWidth);
    m->setHeight(kRowHeight);
    m->setSymmetryX();
    m->setSymmetryY();
    m->setFrozen();
    return m;
  };
  odb::dbMaster* master_x = make_master("CELL_X");
  odb::dbMaster* master_y = make_master("CELL_Y");
  odb::dbMaster* master_z = make_master("CELL_Z");

  // Restrict to a single 15-site row so cells cannot escape vertically or past
  // site 14.
  for (auto* row : block_->getRows()) {
    odb::dbRow::destroy(row);
  }
  block_->setDieArea(odb::Rect(0, 0, 15 * kSiteWidth, kRowHeight));
  odb::dbRow::create(block_,
                     "ROW_0",
                     site_,
                     0,
                     0,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     15,
                     kSiteWidth);
  block_->setCoreArea(block_->computeCoreArea());

  // Y at [5, 7) is inside tile 0 ([0..7]) with right pad [7, 10).
  // X and Z overlap at [13, 15), X's left pad [10, 13) clears Y initially.
  auto* inst_y = makeInst(block_,
                          master_y,
                          "y_inst",
                          {
                              .location = {5 * kSiteWidth, 0},
                              .status = odb::dbPlacementStatus::PLACED,
                          });
  auto* inst_x = makeInst(block_,
                          master_x,
                          "x_inst",
                          {
                              .location = {13 * kSiteWidth, 0},
                              .status = odb::dbPlacementStatus::PLACED,
                          });
  auto* inst_z = makeInst(block_,
                          master_z,
                          "z_inst",
                          {
                              .location = {13 * kSiteWidth, 0},
                              .status = odb::dbPlacementStatus::PLACED,
                          });
  ASSERT_NE(inst_y, nullptr);
  ASSERT_NE(inst_x, nullptr);
  ASSERT_NE(inst_z, nullptr);

  logger_.setDebugLevel(utl::DPL, "negotiation_check", 1);
  Opendp dp(db_.get(), &logger_);
  dp.setPadding(master_x, /*left=*/3, /*right=*/0);
  dp.setPadding(master_y, /*left=*/0, /*right=*/3);

  // Only solution within max_disp_x=2: Y->[3,5) (pad [5,8)), X->[11,13)
  // (pad [8,11)), Z->[13,15).
  ASSERT_NO_THROW(dp.detailedPlacement(/*max_displacement_x=*/2,
                                       /*max_displacement_y=*/1,
                                       /*report_file_name=*/"",
                                       /*incremental=*/false,
                                       /*use_diamond_legalizer=*/false));
  EXPECT_NO_THROW(dp.checkPlacement(false));
}

TEST_F(CheckPlacementTest, NegotiationParallelBitExact)
{
  constexpr int kRows = 24;
  constexpr int kSites = 1200;
  constexpr int kCells = 4500;

  auto run_with_threads = [&](const int threads) {
    std::vector<std::tuple<int, int, int>> placements;
    odb::dbBlock::destroy(block_);
    block_ = odb::dbBlock::create(chip_, "par_test");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    block_->setDieArea(
        odb::Rect(0, 0, (kSites + 20) * kSiteWidth, (kRows + 4) * kRowHeight));
    for (int r = 0; r < kRows; ++r) {
      const odb::dbOrientType orient
          = (r % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX;
      odb::dbRow::create(block_,
                         ("PROW_" + std::to_string(r)).c_str(),
                         site_,
                         kCoreX,
                         kCoreY + r * kRowHeight,
                         orient,
                         odb::dbRowDir::HORIZONTAL,
                         kSites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());

    makeCell("BLOCK1",
             "fixed_macro",
             {kCoreX + 500 * kSiteWidth, kCoreY + 10 * kRowHeight},
             odb::dbPlacementStatus::FIRM);

    odb::dbMaster* inv = lib_->findMaster("INV_X1");
    odb::dbMaster* buf = lib_->findMaster("BUF_X1");
    EXPECT_NE(inv, nullptr);
    EXPECT_NE(buf, nullptr);

    std::vector<odb::dbInst*> insts;
    insts.reserve(kCells);
    for (int i = 0; i < kCells; ++i) {
      const int r = (i * 7) % kRows;
      const int sx = (i * 13) % (kSites - 20);
      odb::dbMaster* m = (i % 3 == 0) ? buf : inv;
      odb::dbInst* inst = makeInst(
          block_,
          m,
          ("c_" + std::to_string(i)).c_str(),
          {
              .location = {kCoreX + sx * kSiteWidth, kCoreY + r * kRowHeight},
              .status = odb::dbPlacementStatus::PLACED,
          });
      insts.push_back(inst);
    }

    Opendp dp(db_.get(), &logger_);
    dp.setThreadCount(threads);
    dp.setPaddingGlobal(1, 0);
    dp.detailedPlacement(0, 0);
    dp.checkPlacement(/*verbose=*/false);

    placements.reserve(insts.size());
    for (odb::dbInst* inst : insts) {
      const odb::Point pt = inst->getLocation();
      placements.emplace_back(pt.x(), pt.y(), inst->getOrient().getValue());
    }
    return placements;
  };

  const auto ref_1t = run_with_threads(1);
  const auto res_4t = run_with_threads(4);
  const auto res_8t = run_with_threads(8);
  EXPECT_EQ(res_4t, ref_1t);
  EXPECT_EQ(res_8t, ref_1t);
}

TEST_F(CheckPlacementTest, NegotiationParallelHybridMultiRowSync)
{
  // Build a hybrid-height row grid (short rows of 1400 DBU + tall rows of
  // 4200 DBU without a ROWPATTERN) so a tall-site cell starting on a short row
  // has neg_cell.height == 1 while its DBU footprint spans 3 short grid rows.
  // Placing a 1x neighbor (with lower instance ID so it sorts ahead of the
  // tall cell) on the tall cell's top row straddles a parallel
  // syncAllCellsToDplGrid band boundary.
  constexpr int kShortHeight = 1400;
  constexpr int kTallHeight = 3 * kShortHeight + 200;
  constexpr int kShortRows = 24;
  constexpr int kTallRows = 4;
  constexpr int kSites = 1500;
  constexpr int kFillerCells = 4200;

  odb::dbSite* short_site = odb::dbSite::create(lib_, "HYB_SHORT");
  short_site->setClass(odb::dbSiteClass::CORE);
  short_site->setWidth(kSiteWidth);
  short_site->setHeight(kShortHeight);
  short_site->setSymmetryY();

  odb::dbSite* tall_site = odb::dbSite::create(lib_, "HYB_TALL");
  tall_site->setClass(odb::dbSiteClass::CORE);
  tall_site->setWidth(kSiteWidth);
  tall_site->setHeight(kTallHeight);
  tall_site->setSymmetryY();

  odb::dbMaster* short_m = odb::dbMaster::create(lib_, "HYB_SHORT_CELL");
  short_m->setType(odb::dbMasterType::CORE);
  short_m->setWidth(2 * kSiteWidth);
  short_m->setHeight(kShortHeight);
  short_m->setSite(short_site);
  short_m->setSymmetryX();
  short_m->setSymmetryY();
  short_m->setFrozen();

  odb::dbMaster* tall_m = odb::dbMaster::create(lib_, "HYB_TALL_CELL");
  tall_m->setType(odb::dbMasterType::CORE);
  tall_m->setWidth(2 * kSiteWidth);
  tall_m->setHeight(kTallHeight);
  tall_m->setSite(tall_site);
  tall_m->setSymmetryX();
  tall_m->setSymmetryY();
  tall_m->setFrozen();

  auto run_with_threads = [&](const int threads) {
    odb::dbBlock::destroy(block_);
    block_ = odb::dbBlock::create(chip_, "hybrid_par_test");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    const int tall_y0 = kCoreY + kShortRows * kShortHeight;
    block_->setDieArea(odb::Rect(0,
                                 0,
                                 (kSites + 40) * kSiteWidth,
                                 tall_y0 + (kTallRows + 2) * kTallHeight));
    for (int r = 0; r < kShortRows; ++r) {
      odb::dbRow::create(block_,
                         ("SROW_" + std::to_string(r)).c_str(),
                         short_site,
                         kCoreX,
                         kCoreY + r * kShortHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kSites,
                         kSiteWidth);
    }
    for (int r = 0; r < kTallRows; ++r) {
      odb::dbRow::create(block_,
                         ("TROW_" + std::to_string(r)).c_str(),
                         tall_site,
                         kCoreX,
                         tall_y0 + r * kTallHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kSites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());

    std::vector<odb::dbInst*> insts;
    insts.reserve(kFillerCells + 64);

    // Create each top-row neighbor before its tall cell so the neighbor has a
    // smaller cell index and sorts ahead of the tall cell at iteration 0.
    // For grid_h_ = 28 and 4 threads, band 1 starts at y_lo = 7: r = 5 has
    // neg_cell.y + 1 + 1 = 7 <= y_lo < padded.yhi = 8.
    for (int r = 0; r <= kShortRows - 3; ++r) {
      const int tx = kCoreX + (20 + r * 20) * kSiteWidth;
      insts.push_back(
          makeInst(block_,
                   short_m,
                   ("top_nbr_" + std::to_string(r)).c_str(),
                   {
                       .location
                       = {tx + 2 * kSiteWidth, kCoreY + (r + 2) * kShortHeight},
                       .status = odb::dbPlacementStatus::PLACED,
                   }));
      insts.push_back(makeInst(block_,
                               tall_m,
                               ("tall_" + std::to_string(r)).c_str(),
                               {
                                   .location = {tx, kCoreY + r * kShortHeight},
                                   .status = odb::dbPlacementStatus::PLACED,
                               }));
    }

    for (int i = 0; i < kFillerCells; ++i) {
      const int r = i % kShortRows;
      const int sx = 600 + (i / kShortRows) * 4;
      insts.push_back(makeInst(
          block_,
          short_m,
          ("f_" + std::to_string(i)).c_str(),
          {
              .location = {kCoreX + sx * kSiteWidth, kCoreY + r * kShortHeight},
              .status = odb::dbPlacementStatus::PLACED,
          }));
    }

    Opendp dp(db_.get(), &logger_);
    dp.setThreadCount(threads);
    dp.setPaddingGlobal(1, 0);
    dp.detailedPlacement(0, 0);
    EXPECT_NO_THROW(dp.checkPlacement(/*verbose=*/false));

    std::vector<std::tuple<int, int, int>> placements;
    placements.reserve(insts.size());
    for (odb::dbInst* inst : insts) {
      const odb::Point pt = inst->getLocation();
      placements.emplace_back(pt.x(), pt.y(), inst->getOrient().getValue());
    }
    return placements;
  };

  const auto ref_1t = run_with_threads(1);
  const auto res_4t = run_with_threads(4);
  const auto res_8t = run_with_threads(8);
  EXPECT_EQ(res_4t, ref_1t);
  EXPECT_EQ(res_8t, ref_1t);
}

TEST_F(CheckPlacementTest, NegotiationParallelHybridCellEndYConflict)
{
  // Non-pattern hybrid floorplan where tall_site spans 12 short DPL rows while
  // NegCell::height is 1 (an extra non-multiple top row clears
  // uniform_row_height_). Exercise all three cellEndY() conflict-detection
  // bounds in negotiationIterParallel():
  //  A) stamp_footprint: tall mover commits on rows 2..13 before short cell on
  //     row 13 (tile row 1).
  //  B) compute_read_box: short mover commits on row 11 (tile row 1) before
  //     tall cell on rows 0..11.
  //  C) findBestLocation read_bounds->y_max: short mover commits on row 16
  //     (tile row 2) before tall cell moves from row 0 (tile row 1) to row 5
  //     (rows 5..16, tile row 2).
  constexpr int kShortHeight = 1400;
  constexpr int kTallHeight = 12 * kShortHeight;
  constexpr int kOddHeight = 1600;
  constexpr int kShortRows = 24;
  constexpr int kSites = 600;
  constexpr int kExtraPairs = 36;

  odb::dbSite* short_site = odb::dbSite::create(lib_, "HYB_CY_SHORT");
  short_site->setClass(odb::dbSiteClass::CORE);
  short_site->setWidth(kSiteWidth);
  short_site->setHeight(kShortHeight);
  short_site->setSymmetryY();

  odb::dbSite* tall_site = odb::dbSite::create(lib_, "HYB_CY_TALL");
  tall_site->setClass(odb::dbSiteClass::CORE);
  tall_site->setWidth(kSiteWidth);
  tall_site->setHeight(kTallHeight);
  tall_site->setSymmetryY();

  odb::dbSite* odd_site = odb::dbSite::create(lib_, "HYB_CY_ODD");
  odd_site->setClass(odb::dbSiteClass::CORE);
  odd_site->setWidth(kSiteWidth);
  odd_site->setHeight(kOddHeight);
  odd_site->setSymmetryY();

  auto make_master = [&](const char* name,
                         odb::dbSite* site,
                         const int width_sites,
                         const int height) {
    odb::dbMaster* m = odb::dbMaster::create(lib_, name);
    m->setType(odb::dbMasterType::CORE);
    m->setWidth(width_sites * kSiteWidth);
    m->setHeight(height);
    m->setSite(site);
    m->setSymmetryX();
    m->setSymmetryY();
    m->setFrozen();
    return m;
  };
  odb::dbMaster* short_m
      = make_master("HYB_CY_SHORT_2", short_site, 2, kShortHeight);
  odb::dbMaster* short_wide_m
      = make_master("HYB_CY_SHORT_4", short_site, 4, kShortHeight);
  odb::dbMaster* tall_m
      = make_master("HYB_CY_TALL_2", tall_site, 2, kTallHeight);
  odb::dbMaster* tall_wide_m
      = make_master("HYB_CY_TALL_4", tall_site, 4, kTallHeight);

  auto run_with_threads = [&](const int threads) {
    odb::dbBlock::destroy(block_);
    block_ = odb::dbBlock::create(chip_, "hybrid_celly_par");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    const int top_y = kCoreY + kShortRows * kShortHeight;
    block_->setDieArea(
        odb::Rect(0, 0, (kSites + 40) * kSiteWidth, top_y + 2 * kOddHeight));
    for (int r = 0; r < kShortRows; ++r) {
      odb::dbRow::create(block_,
                         ("CSROW_" + std::to_string(r)).c_str(),
                         short_site,
                         kCoreX,
                         kCoreY + r * kShortHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kSites,
                         kSiteWidth);
    }
    for (const int r : {0, 2, 5}) {
      // Limit rows 0 and 2 to the first 100 sites so tall_c at x=126, row 0
      // has row 5 as its only valid tall_site row in that column.
      const int row_sites = (r == 5) ? kSites : 100;
      odb::dbRow::create(block_,
                         ("CTROW_" + std::to_string(r)).c_str(),
                         tall_site,
                         kCoreX,
                         kCoreY + r * kShortHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         row_sites,
                         kSiteWidth);
    }
    odb::dbRow::create(block_,
                       "COROW_TOP",
                       odd_site,
                       kCoreX,
                       top_y,
                       odb::dbOrientType::R0,
                       odb::dbRowDir::HORIZONTAL,
                       kSites,
                       kSiteWidth);
    block_->setCoreArea(block_->computeCoreArea());

    std::vector<odb::dbInst*> insts;
    auto add_cell = [&](odb::dbMaster* m,
                        const std::string& name,
                        const int sx,
                        const int row,
                        const bool fixed = false) {
      odb::dbInst* inst
          = makeInst(block_,
                     m,
                     name.c_str(),
                     {
                         .location
                         = {
                             kCoreX + sx * kSiteWidth,
                             kCoreY + row * kShortHeight,
                         },
                         .status = fixed ? odb::dbPlacementStatus::FIRM
                                         : odb::dbPlacementStatus::PLACED,
                     });
      if (!fixed) {
        insts.push_back(inst);
      }
      return inst;
    };

    // Scenario A (stamp_footprint): tall_a1 (overuse 4) starts at (20, 2) with
    // equidistant slots (14, 2) and (26, 2); it moves left to (14, 2) covering
    // x=14..17, rows 2..13 before short_a1 (overuse 2) at (8, 13) tries moving
    // right to (12, 13) (padding-adjacent to tall_a1 on row 13; rows 12 & 14
    // and left side blocked). If stamp_footprint misses tile row 1, short_a1
    // commits (12, 13) and iter 1 pushes tall_a1 to (26, 2).
    add_cell(tall_wide_m, "tall_a1", 20, 2);
    add_cell(tall_wide_m, "tall_a2", 20, 2);
    add_cell(short_wide_m, "fix_a_l", 2, 13, /*fixed=*/true);
    add_cell(short_wide_m, "fix_a_up", 7, 14, /*fixed=*/true);
    add_cell(short_wide_m, "fix_a_dn", 7, 12, /*fixed=*/true);
    add_cell(short_m, "short_a1", 8, 13);
    add_cell(short_m, "short_a2", 8, 13);

    // Scenario B (compute_read_box): short_b1 (overuse 4) moves down 1 row from
    // (72, 12) to (72, 11) (x=72..75, tile row 1) before tall_b1 (overuse 2) at
    // (80, 0) (rows 0..11) chooses between equidistant (76, 0)
    // (padding-adjacent to short_b1 on row 11) and (84, 0).
    add_cell(short_wide_m, "fix_b_up", 72, 13, /*fixed=*/true);
    add_cell(short_wide_m, "short_b1", 72, 12);
    add_cell(short_wide_m, "short_b2", 72, 12);
    add_cell(tall_m, "tall_b1", 80, 0);
    add_cell(tall_m, "tall_b2", 80, 0);

    // Scenario C (findBestLocation read_bounds->y_max): short_c1 (overuse 4)
    // moves down 1 row from (122, 17) to (122, 16) (x=122..125, tile row 2)
    // before tall_c1 (overuse 2) starts at (126, 0) (tile row 1, no tall_site
    // on rows 0 or 2 at x=126) and jumps to row 5 (rows 5..16, tile row 2),
    // where (126, 5) is padding-adjacent to short_c1.
    add_cell(short_wide_m, "fix_c_up", 122, 18, /*fixed=*/true);
    add_cell(short_wide_m, "short_c1", 122, 17);
    add_cell(short_wide_m, "short_c2", 122, 17);
    add_cell(tall_m, "tall_c1", 126, 0);
    add_cell(tall_m, "tall_c2", 126, 0);

    // Add enough stacked short pairs away from A/B/C to exceed the 64-cell
    // parallel threshold while keeping everything in the first 256-cell chunk.
    for (int p = 0; p < kExtraPairs; ++p) {
      const int r = p % kShortRows;
      const int sx = 220 + (p / kShortRows) * 16;
      add_cell(short_m, "pad_1_" + std::to_string(p), sx, r);
      add_cell(short_m, "pad_2_" + std::to_string(p), sx, r);
    }

    Opendp dp(db_.get(), &logger_);
    dp.setThreadCount(threads);
    dp.setPaddingGlobal(1, 1);
    dp.detailedPlacement(0, 0);
    EXPECT_NO_THROW(dp.checkPlacement(/*verbose=*/false));

    std::vector<std::tuple<int, int, int>> placements;
    placements.reserve(insts.size());
    for (odb::dbInst* inst : insts) {
      const odb::Point pt = inst->getLocation();
      placements.emplace_back(pt.x(), pt.y(), inst->getOrient().getValue());
    }
    return placements;
  };

  const auto ref_1t = run_with_threads(1);
  EXPECT_EQ(run_with_threads(4), ref_1t);
  EXPECT_EQ(run_with_threads(8), ref_1t);
}

class HybridMultiRowTest : public tst::Nangate45Fixture
{
 protected:
  static constexpr int kSiteWidth = 380;
  static constexpr int kShortHeight = 2000;
  static constexpr int kTallHeight = 3000;
  static constexpr int kPairHeight = kShortHeight + kTallHeight;
  static constexpr int kRowPairs = 12;
  static constexpr int kSites = 40;

  void SetUp() override
  {
    metal1_ = db_->getTech()->findLayer("metal1");
    ASSERT_NE(metal1_, nullptr);

    short_site_ = odb::dbSite::create(lib_, "HYB_SHORT_SITE");
    short_site_->setClass(odb::dbSiteClass::CORE);
    short_site_->setWidth(kSiteWidth);
    short_site_->setHeight(kShortHeight);
    short_site_->setSymmetryY();

    tall_site_ = odb::dbSite::create(lib_, "HYB_TALL_SITE");
    tall_site_->setClass(odb::dbSiteClass::CORE);
    tall_site_->setWidth(kSiteWidth);
    tall_site_->setHeight(kTallHeight);
    tall_site_->setSymmetryY();

    hybrid_pair_site_ = odb::dbSite::create(lib_, "HYB_PAIR_SITE");
    hybrid_pair_site_->setClass(odb::dbSiteClass::CORE);
    hybrid_pair_site_->setWidth(kSiteWidth);
    hybrid_pair_site_->setHeight(kPairHeight);
    hybrid_pair_site_->setSymmetryX();
    hybrid_pair_site_->setSymmetryY();
    hybrid_pair_site_->setRowPattern({
        {.site = tall_site_, .orientation = odb::dbOrientType::MX},
        {.site = short_site_, .orientation = odb::dbOrientType::R0},
    });

    short_m_ = makePowerMaster("HYB_SHORT",
                               short_site_,
                               4 * kSiteWidth,
                               kShortHeight,
                               /*bot_vdd=*/false,
                               /*top_vdd=*/true);
    tall_m_ = makePowerMaster("HYB_TALL",
                              tall_site_,
                              4 * kSiteWidth,
                              kTallHeight,
                              /*bot_vdd=*/false,
                              /*top_vdd=*/true);
    row2_m_ = makePowerMaster("HYB_2ROW",
                              hybrid_pair_site_,
                              8 * kSiteWidth,
                              kPairHeight,
                              /*bot_vdd=*/true,
                              /*top_vdd=*/true);
    row4_m_ = makePowerMaster("HYB_4ROW",
                              hybrid_pair_site_,
                              8 * kSiteWidth,
                              2 * kPairHeight,
                              /*bot_vdd=*/true,
                              /*top_vdd=*/true);
    row6_m_ = makePowerMaster("HYB_6ROW",
                              hybrid_pair_site_,
                              8 * kSiteWidth,
                              3 * kPairHeight,
                              /*bot_vdd=*/true,
                              /*top_vdd=*/true);
    row8_m_ = makePowerMaster("HYB_8ROW",
                              hybrid_pair_site_,
                              8 * kSiteWidth,
                              4 * kPairHeight,
                              /*bot_vdd=*/true,
                              /*top_vdd=*/true);
    row3_m_ = makePowerMaster("HYB_3ROW",
                              hybrid_pair_site_,
                              8 * kSiteWidth,
                              kPairHeight + kTallHeight,
                              /*bot_vdd=*/true,
                              /*top_vdd=*/false);

    rebuildBlock();
  }

  odb::dbMaster* makePowerMaster(const char* name,
                                 odb::dbSite* site,
                                 const int width,
                                 const int height,
                                 const bool bot_vdd,
                                 const bool top_vdd)
  {
    odb::dbMaster* master = odb::dbMaster::create(lib_, name);
    master->setType(odb::dbMasterType::CORE);
    master->setWidth(width);
    master->setHeight(height);
    master->setSite(site);
    master->setSymmetryX();
    master->setSymmetryY();

    auto* vdd_term = odb::dbMTerm::create(
        master, "VDD", odb::dbIoType::INOUT, odb::dbSigType::POWER);
    auto* vdd_pin = odb::dbMPin::create(vdd_term);
    auto* vss_term = odb::dbMTerm::create(
        master, "VSS", odb::dbIoType::INOUT, odb::dbSigType::GROUND);
    auto* vss_pin = odb::dbMPin::create(vss_term);

    odb::dbBox::create(bot_vdd ? vdd_pin : vss_pin, metal1_, 0, -50, width, 50);
    odb::dbBox::create(top_vdd ? vdd_pin : vss_pin,
                       metal1_,
                       0,
                       height - 50,
                       width,
                       height + 50);
    if (bot_vdd == top_vdd) {
      odb::dbBox::create(bot_vdd ? vss_pin : vdd_pin,
                         metal1_,
                         0,
                         height / 2 - 50,
                         width,
                         height / 2 + 50);
    }

    master->setFrozen();
    return master;
  }

  void rebuildBlock()
  {
    odb::dbBlock::destroy(block_);
    block_ = odb::dbBlock::create(chip_, "hybrid_multi_row");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    block_->setDieArea(
        odb::Rect(0, 0, kSites * kSiteWidth, kRowPairs * kPairHeight));
    for (int p = 0; p < kRowPairs; ++p) {
      const int y_short = p * kPairHeight;
      const int y_tall = y_short + kShortHeight;
      odb::dbRow::create(block_,
                         ("R_S_" + std::to_string(p)).c_str(),
                         short_site_,
                         0,
                         y_short,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kSites,
                         kSiteWidth);
      odb::dbRow::create(block_,
                         ("R_T_" + std::to_string(p)).c_str(),
                         tall_site_,
                         0,
                         y_tall,
                         odb::dbOrientType::MX,
                         odb::dbRowDir::HORIZONTAL,
                         kSites,
                         kSiteWidth);
      if (p + 1 < kRowPairs) {
        odb::dbRow::create(block_,
                           ("R_PAIR_" + std::to_string(p)).c_str(),
                           hybrid_pair_site_,
                           0,
                           y_tall,
                           odb::dbOrientType::MX,
                           odb::dbRowDir::HORIZONTAL,
                           kSites,
                           kSiteWidth);
      }
    }
    block_->setCoreArea(block_->computeCoreArea());
  }

  odb::dbTechLayer* metal1_ = nullptr;
  odb::dbSite* short_site_ = nullptr;
  odb::dbSite* tall_site_ = nullptr;
  odb::dbSite* hybrid_pair_site_ = nullptr;
  odb::dbMaster* short_m_ = nullptr;
  odb::dbMaster* tall_m_ = nullptr;
  odb::dbMaster* row2_m_ = nullptr;
  odb::dbMaster* row4_m_ = nullptr;
  odb::dbMaster* row6_m_ = nullptr;
  odb::dbMaster* row8_m_ = nullptr;
  odb::dbMaster* row3_m_ = nullptr;
};

TEST_F(HybridMultiRowTest, GridHeightCountsMultiCycleRowPattern)
{
  auto padding = std::make_shared<Padding>();
  Grid grid(&logger_);
  grid.setCore(block_->getCoreArea());
  grid.examineRows(block_);
  grid.initGrid(db_.get(), block_, padding, 0, 0);

  EXPECT_EQ(grid.gridHeight(short_m_), GridY{1});
  EXPECT_EQ(grid.gridHeight(tall_m_), GridY{1});
  EXPECT_EQ(grid.gridHeight(row2_m_), GridY{2});
  EXPECT_EQ(grid.gridHeight(row4_m_), GridY{4});
  EXPECT_EQ(grid.gridHeight(row6_m_), GridY{6});
  EXPECT_EQ(grid.gridHeight(row8_m_), GridY{8});
  EXPECT_EQ(grid.gridHeight(row3_m_), GridY{3});

  // Verify the Node* overload matches the dbMaster* overload.
  Network network(&logger_);
  network.setCore(block_->getCoreArea());
  PlacementDRC drc(&logger_, &grid, db_->getTech(), padding.get(), false);
  auto check_node_height
      = [&](odb::dbMaster* master, const char* name, const int expected_rows) {
          odb::dbInst* inst
              = makeInst(block_,
                         master,
                         name,
                         {
                             .location = {0, kShortHeight},
                             .status = odb::dbPlacementStatus::PLACED,
                         });
          network.addMaster(master, &grid, &drc);
          network.addNode(inst);
          const Node* node = network.getNode(inst);
          ASSERT_NE(node, nullptr);
          EXPECT_EQ(grid.gridHeight(node), GridY{expected_rows});
        };
  check_node_height(short_m_, "n_short", 1);
  check_node_height(tall_m_, "n_tall", 1);
  check_node_height(row2_m_, "n_row2", 2);
  check_node_height(row4_m_, "n_row4", 4);
  check_node_height(row6_m_, "n_row6", 6);
  check_node_height(row8_m_, "n_row8", 8);
  check_node_height(row3_m_, "n_row3", 3);
}

TEST_F(HybridMultiRowTest, PowerCompatibleHandlesHybridRowSpans)
{
  Architecture arch;
  for (int p = 0; p < kRowPairs; ++p) {
    auto* r_short = arch.createAndAddRow();
    r_short->setId(2 * p);
    r_short->setBottom(DbuY{p * kPairHeight});
    r_short->setHeight(DbuY{kShortHeight});
    r_short->setBottomPower(Architecture::Row::Power_VSS);
    r_short->setTopPower(Architecture::Row::Power_VDD);

    auto* r_tall = arch.createAndAddRow();
    r_tall->setId(2 * p + 1);
    r_tall->setBottom(DbuY{p * kPairHeight + kShortHeight});
    r_tall->setHeight(DbuY{kTallHeight});
    r_tall->setBottomPower(Architecture::Row::Power_VDD);
    r_tall->setTopPower(Architecture::Row::Power_VSS);
  }

  auto make_node = [](const int height, const int bot_pwr, const int top_pwr) {
    Node nd;
    nd.setHeight(DbuY{height});
    nd.setBottomPower(bot_pwr);
    nd.setTopPower(top_pwr);
    return nd;
  };

  constexpr int kVdd = Architecture::Row::Power_VDD;
  constexpr int kVss = Architecture::Row::Power_VSS;
  const Node cell_2row = make_node(kPairHeight, kVdd, kVdd);
  const Node cell_4row = make_node(2 * kPairHeight, kVdd, kVdd);
  const Node cell_6row = make_node(3 * kPairHeight, kVdd, kVdd);
  const Node cell_8row = make_node(4 * kPairHeight, kVdd, kVdd);
  const Node odd3_tall_first = make_node(kPairHeight + kTallHeight, kVdd, kVss);
  const Node odd3_short_first
      = make_node(kPairHeight + kShortHeight, kVdd, kVss);

  bool flip = false;
  // Starting on an MX (tall) row gives VDD at bottom and VDD at top for 2/4/6/8
  // spanned hybrid rows.
  for (const Node* nd : {&cell_2row, &cell_4row, &cell_6row, &cell_8row}) {
    EXPECT_TRUE(arch.powerCompatible(nd, arch.getRow(1), flip));
    EXPECT_FALSE(flip);
    // Starting on an R0 (short) row gives VSS at bottom and VSS at top -> fail.
    EXPECT_FALSE(arch.powerCompatible(nd, arch.getRow(0), flip));
  }

  // Symmetric VSS-bounded 4/6-row cells match R0 (short) rows and fail MX.
  const Node vss_4row = make_node(2 * kPairHeight, kVss, kVss);
  const Node vss_6row = make_node(3 * kPairHeight, kVss, kVss);
  for (const Node* nd : {&vss_4row, &vss_6row}) {
    EXPECT_TRUE(arch.powerCompatible(nd, arch.getRow(0), flip));
    EXPECT_FALSE(flip);
    EXPECT_FALSE(arch.powerCompatible(nd, arch.getRow(1), flip));
  }

  // Odd 3-row hybrid cell (tall+short+tall) starting on row 1 ends at
  // row 3 top (VSS), matching (VDD, VSS) without flipping; starting on row 0
  // leaves its top edge mid-row inside row 3 and must be rejected.
  EXPECT_TRUE(arch.powerCompatible(&odd3_tall_first, arch.getRow(1), flip));
  EXPECT_FALSE(flip);
  EXPECT_FALSE(arch.powerCompatible(&odd3_tall_first, arch.getRow(0), flip));
  // Odd 3-row hybrid cell (short+tall+short) starting on row 0 ends at
  // row 2 top (VDD), matching (VDD, VSS) when flipped; starting on row 1
  // leaves its top edge mid-row inside row 3 and must be rejected.
  EXPECT_TRUE(arch.powerCompatible(&odd3_short_first, arch.getRow(0), flip));
  EXPECT_TRUE(flip);
  EXPECT_FALSE(arch.powerCompatible(&odd3_short_first, arch.getRow(1), flip));

  // Off the top of the chip: row 17 only leaves 7 rows (< 8 for an 8-row cell).
  EXPECT_FALSE(arch.powerCompatible(&cell_8row, arch.getRow(17), flip));
  // Row 15 leaves 9 rows (rows 15..22 = 4 pairs) -> legal for an 8-row cell.
  EXPECT_TRUE(arch.powerCompatible(&cell_8row, arch.getRow(15), flip));

  // Spanning into a vertical rowless gap: powered top rail fails alignment,
  // while unpowered (Power_UNK) cells remain unconstrained.
  Architecture gapped;
  auto* gap_bot = gapped.createAndAddRow();
  gap_bot->setId(0);
  gap_bot->setBottom(DbuY{0});
  gap_bot->setHeight(DbuY{kShortHeight});
  gap_bot->setBottomPower(kVss);
  gap_bot->setTopPower(kVdd);
  auto* gap_top = gapped.createAndAddRow();
  gap_top->setId(1);
  gap_top->setBottom(DbuY{kPairHeight});
  gap_top->setHeight(DbuY{kTallHeight});
  gap_top->setBottomPower(kVdd);
  gap_top->setTopPower(kVss);
  const Node powered_gap_cell = make_node(kPairHeight, kVss, kVss);
  EXPECT_FALSE(
      gapped.powerCompatible(&powered_gap_cell, gapped.getRow(0), flip));
  constexpr int kUnk = Architecture::Row::Power_UNK;
  const Node unpowered_gap_cell = make_node(kPairHeight, kUnk, kUnk);
  EXPECT_TRUE(
      gapped.powerCompatible(&unpowered_gap_cell, gapped.getRow(0), flip));
}

TEST_F(HybridMultiRowTest, DetailedPlacementLegalizesFourAndEightRowHybridCells)
{
  auto run_legalizer = [&](const bool use_diamond) {
    rebuildBlock();

    // Anchor single-height cells on R0 rows so inferR0RowPower populates row
    // power rails, and overlap rows 2..7 of row8_a to verify the legalizer
    // tracks the full 4/8-row footprints rather than only 2 rows.
    std::vector<odb::dbInst*> multi_row_insts;
    multi_row_insts.push_back(
        makeInst(block_,
                 row8_m_,
                 "row8_a",
                 {
                     .location = {4 * kSiteWidth, kShortHeight},
                     .status = odb::dbPlacementStatus::PLACED,
                 }));
    multi_row_insts.push_back(
        makeInst(block_,
                 row8_m_,
                 "row8_b",
                 {
                     .location = {4 * kSiteWidth, kShortHeight + kPairHeight},
                     .status = odb::dbPlacementStatus::PLACED,
                 }));
    multi_row_insts.push_back(makeInst(
        block_,
        row4_m_,
        "row4_a",
        {
            .location = {4 * kSiteWidth, kShortHeight + 2 * kPairHeight},
            .status = odb::dbPlacementStatus::PLACED,
        }));
    multi_row_insts.push_back(
        makeInst(block_,
                 row2_m_,
                 "row2_a",
                 {
                     .location = {4 * kSiteWidth, kShortHeight},
                     .status = odb::dbPlacementStatus::PLACED,
                 }));

    for (int p = 0; p < 6; ++p) {
      makeInst(block_,
               short_m_,
               ("s_" + std::to_string(p)).c_str(),
               {
                   .location = {4 * kSiteWidth, p * kPairHeight},
                   .status = odb::dbPlacementStatus::PLACED,
               });
      makeInst(block_,
               tall_m_,
               ("t_" + std::to_string(p)).c_str(),
               {
                   .location = {4 * kSiteWidth, p * kPairHeight + kShortHeight},
                   .status = odb::dbPlacementStatus::PLACED,
               });
    }

    Opendp dp(db_.get(), &logger_);
    dp.detailedPlacement(0,
                         0,
                         /*report_file_name=*/"",
                         /*incremental=*/false,
                         /*use_diamond_legalizer=*/use_diamond);
    EXPECT_NO_THROW(dp.checkPlacement(/*verbose=*/false));

    const odb::Rect core = block_->getCoreArea();
    for (odb::dbInst* inst : multi_row_insts) {
      const odb::Point pt = inst->getLocation();
      EXPECT_EQ((pt.y() - core.yMin() - kShortHeight) % kPairHeight, 0)
          << inst->getName() << " landed on wrong-parity row y=" << pt.y();
      EXPECT_LE(pt.y() + static_cast<int>(inst->getMaster()->getHeight()),
                core.yMax());
    }
  };

  run_legalizer(/*use_diamond=*/false);
  run_legalizer(/*use_diamond=*/true);
}

TEST_F(HybridMultiRowTest, NonPatternMultiRowCellOnBandedHybridFloorplan)
{
  // Banded floorplan with non-divisible non-pattern site heights (2000 and
  // 3000) so uniform_row_height_ is unset, plus a 2-row short_site cell whose
  // VSS-bottom/VSS-top rails require landing on an even (R0) short row.
  odb::dbMaster* dbl_short_m = makePowerMaster("HYB_SHORT_2ROW",
                                               short_site_,
                                               4 * kSiteWidth,
                                               2 * kShortHeight,
                                               /*bot_vdd=*/false,
                                               /*top_vdd=*/false);
  constexpr int kShortBandRows = 6;
  constexpr int kTallBandRows = 2;

  auto build_banded = [&] {
    odb::dbBlock::destroy(block_);
    block_ = odb::dbBlock::create(chip_, "banded_non_pattern");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    const int tall_band_ylo = kShortBandRows * kShortHeight;
    block_->setDieArea(odb::Rect(0,
                                 0,
                                 kSites * kSiteWidth,
                                 tall_band_ylo + kTallBandRows * kTallHeight));
    for (int r = 0; r < kShortBandRows; ++r) {
      odb::dbRow::create(
          block_,
          ("BS_" + std::to_string(r)).c_str(),
          short_site_,
          0,
          r * kShortHeight,
          r % 2 == 0 ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
          odb::dbRowDir::HORIZONTAL,
          kSites,
          kSiteWidth);
    }
    for (int r = 0; r < kTallBandRows; ++r) {
      odb::dbRow::create(
          block_,
          ("BT_" + std::to_string(r)).c_str(),
          tall_site_,
          0,
          tall_band_ylo + r * kTallHeight,
          r % 2 == 0 ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
          odb::dbRowDir::HORIZONTAL,
          kSites,
          kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());
  };

  build_banded();
  {
    auto padding = std::make_shared<Padding>();
    Grid grid(&logger_);
    grid.setCore(block_->getCoreArea());
    grid.examineRows(block_);
    grid.initGrid(db_.get(), block_, padding, 0, 0);
    EXPECT_FALSE(grid.getUniformRowHeight().has_value());
    EXPECT_FALSE(grid.isMultiHeight(short_m_));
    EXPECT_FALSE(grid.isMultiHeight(tall_m_));
    EXPECT_TRUE(grid.isMultiHeight(dbl_short_m));
    EXPECT_EQ(grid.gridHeight(dbl_short_m), GridY{2});
  }

  // Wrong-parity MX placement must be caught by checkPlacement and moved onto
  // an R0 (even) short row by both negotiation and diamond legalizers.
  for (const bool use_diamond : {false, true}) {
    build_banded();
    makeInst(block_,
             short_m_,
             "anchor",
             {
                 .location = {0, 0},
                 .status = odb::dbPlacementStatus::PLACED,
             });
    odb::dbInst* dbl = makeInst(block_,
                                dbl_short_m,
                                "dbl",
                                {
                                    .location = {8 * kSiteWidth, kShortHeight},
                                    .status = odb::dbPlacementStatus::PLACED,
                                });
    dbl->setOrient(odb::dbOrientType::MX);

    Opendp check_dp(db_.get(), &logger_);
    EXPECT_THROW(check_dp.checkPlacement(/*verbose=*/false),
                 std::runtime_error);

    Opendp dp(db_.get(), &logger_);
    dp.detailedPlacement(0,
                         0,
                         /*report_file_name=*/"",
                         /*incremental=*/false,
                         /*use_diamond_legalizer=*/use_diamond);
    EXPECT_NO_THROW(dp.checkPlacement(/*verbose=*/false));
    const odb::Point pt = dbl->getLocation();
    EXPECT_EQ((pt.y() / kShortHeight) % 2, 0)
        << "dbl landed on wrong-parity row y=" << pt.y();
  }
}

TEST_F(HybridMultiRowTest, PerSiteWindowSupplyCatchesHybridImbalance)
{
  // With max_displacement=(4, 2) and short_m_ width=4, box (4, 4) reaches
  // 4 x-boxes (16 sites) x 3 y-boxes (6 rows = 3 short + 3 tall).
  // Reachable short supply = 48 sites (48*2000 = 96000), while reachable
  // aggregate supply = 48*5000 = 240000. Placing 16 short cells (64 sites =
  // 128000) in box (4, 4) passes the aggregate check (53% util) yet exceeds
  // reachable HYB_SHORT_SITE supply -> must throw DPL-1107.
  for (int i = 0; i < 16; ++i) {
    makeInst(block_,
             short_m_,
             ("over_s_" + std::to_string(i)).c_str(),
             {
                 .location = {16 * kSiteWidth, 4 * kPairHeight},
                 .status = odb::dbPlacementStatus::PLACED,
             });
  }

  Opendp dp(db_.get(), &logger_);
  EXPECT_THROW(dp.detailedPlacement(/*max_displacement_x=*/4,
                                    /*max_displacement_y=*/2,
                                    /*report_file_name=*/"",
                                    /*incremental=*/false,
                                    /*use_diamond_legalizer=*/true),
               std::runtime_error);
}

TEST_F(HybridMultiRowTest, PerSiteWindowSupplyAccountsForMultiRowPatternCells)
{
  // With max_displacement=(4, 2) and row4_m_ (width=8, height=2*kPairHeight),
  // box (4, 4) reaches 5 x-boxes (20 sites) x 5 y-boxes (10 rows = 5 short +
  // 5 tall): reachable short supply = 100 sites (200000), reachable aggregate
  // supply = 500000.
  // Placing 5 row4_m_ trays (80 short + 80 tall sites = 400000) plus 7 short
  // cells (28 short sites = 56000) gives aggregate demand 456000 <= 500000
  // and 1-row short demand 28 <= 100, yet combined short demand is 108 > 100
  // -> must throw DPL-1107.
  for (int i = 0; i < 5; ++i) {
    makeInst(
        block_,
        row4_m_,
        ("tray_" + std::to_string(i)).c_str(),
        {
            .location = {16 * kSiteWidth, (4 * kPairHeight) + kShortHeight},
            .status = odb::dbPlacementStatus::PLACED,
        });
  }
  for (int i = 0; i < 7; ++i) {
    makeInst(block_,
             short_m_,
             ("s_" + std::to_string(i)).c_str(),
             {
                 .location = {16 * kSiteWidth, 4 * kPairHeight},
                 .status = odb::dbPlacementStatus::PLACED,
             });
  }

  Opendp dp(db_.get(), &logger_);
  EXPECT_THROW(dp.detailedPlacement(/*max_displacement_x=*/4,
                                    /*max_displacement_y=*/2,
                                    /*report_file_name=*/"",
                                    /*incremental=*/false,
                                    /*use_diamond_legalizer=*/true),
               std::runtime_error);
}

TEST_F(HybridMultiRowTest, PerSiteWindowSupplyCountsOnlyBottomRowWithoutPattern)
{
  // A four-row cell on the short site without a ROWPATTERN only needs the
  // short site under its bottom row. 30 of them, legally placed in one window
  // covering the core, use 120 of the 480 short sites; charging their whole
  // height to the short site (1200000 > 960000) would throw DPL-1107.
  odb::dbMaster* master = makePowerMaster("HYB_NO_PATTERN_4ROW",
                                          short_site_,
                                          4 * kSiteWidth,
                                          2 * kPairHeight,
                                          /*bot_vdd=*/false,
                                          /*top_vdd=*/false);
  for (int i = 0; i < 30; ++i) {
    makeInst(
        block_,
        master,
        ("no_pattern_" + std::to_string(i)).c_str(),
        {
            .location = {(i % 10) * 4 * kSiteWidth, (i / 10) * 2 * kPairHeight},
            .status = odb::dbPlacementStatus::PLACED,
        });
  }

  Opendp dp(db_.get(), &logger_);
  EXPECT_NO_THROW(dp.detailedPlacement(/*max_displacement_x=*/kSites,
                                       /*max_displacement_y=*/2 * kRowPairs,
                                       /*report_file_name=*/"",
                                       /*incremental=*/false,
                                       /*use_diamond_legalizer=*/true));
}

TEST_F(CheckPlacementTest, CheckOneSiteGapIgnoresSelfOnGrid)
{
  const int row1 = kCoreY + kRowHeight;
  const odb::dbPlacementStatus placed = odb::dbPlacementStatus::PLACED;
  odb::dbMaster* master = lib_->findMaster("INV_X1");
  ASSERT_NE(master, nullptr);
  odb::dbInst* probe
      = makeCell("INV_X1", "u_probe", {kCoreX + 6 * kSiteWidth, row1}, placed);
  odb::dbInst* left_anchor
      = makeCell("INV_X1", "u_left", {kCoreX + 4 * kSiteWidth, row1}, placed);
  odb::dbInst* right_anchor
      = makeCell("INV_X1", "u_right", {kCoreX + 12 * kSiteWidth, row1}, placed);
  std::shared_ptr<Padding> padding = std::make_shared<Padding>();
  Grid grid(&logger_);
  grid.setCore(block_->getCoreArea());
  grid.examineRows(block_);
  grid.initGrid(db_.get(), block_, padding, 0, 0);
  PlacementDRC drc(&logger_, &grid, db_->getTech(), padding.get(), true);
  Network net(&logger_);
  net.setCore(block_->getCoreArea());
  net.addMaster(master, &grid, &drc);
  net.addNode(probe);
  net.addNode(left_anchor);
  net.addNode(right_anchor);

  // Paint probe at [6, 8). Probing [9, 11) and [3, 5) must ignore probe itself.
  Node* probe_node = net.getNode(probe);
  ASSERT_EQ(grid.gridWidth(probe_node), GridX{2});
  grid.paintPixel(probe_node);
  EXPECT_TRUE(drc.checkOneSiteGap(probe_node, GridX{9}, GridY{1}));
  EXPECT_TRUE(drc.checkOneSiteGap(probe_node, GridX{3}, GridY{1}));

  // Paint left_anchor at [4, 6). Probing [7, 9) leaves a real gap at site 6,
  // even though site 6 still holds probe on the grid (isAbutted ignores self).
  grid.paintPixel(net.getNode(left_anchor));
  EXPECT_FALSE(drc.checkOneSiteGap(probe_node, GridX{7}, GridY{1}));
  EXPECT_TRUE(drc.checkOneSiteGap(probe_node, GridX{9}, GridY{1}));

  // Adding right_anchor at [12, 14) creates a real one-site gap at site 11.
  grid.paintPixel(net.getNode(right_anchor));
  EXPECT_FALSE(drc.checkOneSiteGap(probe_node, GridX{9}, GridY{1}));
}

TEST_F(CheckPlacementTest, CheckOneSiteGapIgnoresSelfOnHybridGrid)
{
  constexpr int kShortHeight = 2000;
  constexpr int kTallHeight = 3000;
  constexpr int kPairHeight = kShortHeight + kTallHeight;
  constexpr int kSites = 20;

  odb::dbSite* short_site = odb::dbSite::create(lib_, "GAP_HYB_SHORT");
  short_site->setClass(odb::dbSiteClass::CORE);
  short_site->setWidth(kSiteWidth);
  short_site->setHeight(kShortHeight);
  short_site->setSymmetryY();

  odb::dbSite* tall_site = odb::dbSite::create(lib_, "GAP_HYB_TALL");
  tall_site->setClass(odb::dbSiteClass::CORE);
  tall_site->setWidth(kSiteWidth);
  tall_site->setHeight(kTallHeight);
  tall_site->setSymmetryY();

  odb::dbSite* pair_site = odb::dbSite::create(lib_, "GAP_HYB_PAIR");
  pair_site->setClass(odb::dbSiteClass::CORE);
  pair_site->setWidth(kSiteWidth);
  pair_site->setHeight(kPairHeight);
  pair_site->setSymmetryY();
  pair_site->setRowPattern({
      {.site = short_site, .orientation = odb::dbOrientType::R0},
      {.site = tall_site, .orientation = odb::dbOrientType::MX},
  });

  odb::dbMaster* tall_m = odb::dbMaster::create(lib_, "GAP_HYB_TALL_CELL");
  tall_m->setType(odb::dbMasterType::CORE);
  tall_m->setWidth(2 * kSiteWidth);
  tall_m->setHeight(kTallHeight);
  tall_m->setSite(tall_site);
  tall_m->setSymmetryY();
  tall_m->setFrozen();

  odb::dbMaster* pair_m = odb::dbMaster::create(lib_, "GAP_HYB_PAIR_CELL");
  pair_m->setType(odb::dbMasterType::CORE);
  pair_m->setWidth(2 * kSiteWidth);
  pair_m->setHeight(kPairHeight);
  pair_m->setSite(pair_site);
  pair_m->setSymmetryY();
  pair_m->setFrozen();

  odb::dbBlock::destroy(block_);
  block_ = odb::dbBlock::create(chip_, "gap_hybrid_test");
  block_->setDefUnits(lib_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, kSites * kSiteWidth, kPairHeight));
  odb::dbRow::create(block_,
                     "R0",
                     short_site,
                     0,
                     0,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     kSites,
                     kSiteWidth);
  odb::dbRow::create(block_,
                     "R1",
                     tall_site,
                     0,
                     kShortHeight,
                     odb::dbOrientType::MX,
                     odb::dbRowDir::HORIZONTAL,
                     kSites,
                     kSiteWidth);
  block_->setCoreArea(block_->computeCoreArea());

  const odb::dbPlacementStatus placed = odb::dbPlacementStatus::PLACED;
  odb::dbInst* pair_probe = odb::dbInst::create(block_, pair_m, "u_pair_probe");
  pair_probe->setOrigin(6 * kSiteWidth, 0);
  pair_probe->setPlacementStatus(placed);

  odb::dbInst* upper_anchor
      = odb::dbInst::create(block_, tall_m, "u_upper_anchor");
  upper_anchor->setOrigin(4 * kSiteWidth, kShortHeight);
  upper_anchor->setPlacementStatus(placed);

  std::shared_ptr<Padding> padding = std::make_shared<Padding>();
  Grid grid(&logger_);
  grid.setCore(block_->getCoreArea());
  grid.examineRows(block_);
  grid.initGrid(db_.get(), block_, padding, 0, 0);
  EXPECT_FALSE(grid.getUniformRowHeight().has_value());
  PlacementDRC drc(&logger_, &grid, db_->getTech(), padding.get(), true);
  Network net(&logger_);
  net.setCore(block_->getCoreArea());
  net.addMaster(tall_m, &grid, &drc);
  net.addMaster(pair_m, &grid, &drc);
  net.addNode(pair_probe);
  net.addNode(upper_anchor);

  Node* probe_node = net.getNode(pair_probe);
  ASSERT_EQ(grid.gridHeight(probe_node), GridY{2});
  grid.paintPixel(probe_node);
  EXPECT_TRUE(drc.checkOneSiteGap(probe_node, GridX{9}, GridY{0}));

  // Upper tall-row anchor creates a real gap at site 6 when probing [7, 9).
  grid.paintPixel(net.getNode(upper_anchor));
  EXPECT_FALSE(drc.checkOneSiteGap(probe_node, GridX{7}, GridY{0}));
  EXPECT_TRUE(drc.checkOneSiteGap(probe_node, GridX{9}, GridY{0}));
}

class NegotiationRowSnapTest : public CheckPlacementTest
{
 protected:
  static constexpr int kHalfHeight = kRowHeight / 2;
  static constexpr int kSites = 24;
  static constexpr int kFullRows = 4;

  void buildHalfRowBlock(const char* name)
  {
    odb::dbSite* half_site = odb::dbSite::create(lib_, "NEG_HALF_SITE");
    half_site->setClass(odb::dbSiteClass::CORE);
    half_site->setWidth(kSiteWidth);
    half_site->setHeight(kHalfHeight);
    half_site->setSymmetryX();
    half_site->setSymmetryY();
    odb::dbBlock::destroy(block_);
    block_ = odb::dbBlock::create(chip_, name);
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    block_->setDieArea(
        odb::Rect(0, 0, kSites * kSiteWidth, kFullRows * kRowHeight));
    for (int r = 0; r < 2 * kFullRows; ++r) {
      odb::dbRow::create(
          block_,
          ("HALF_" + std::to_string(r)).c_str(),
          half_site,
          0,
          r * kHalfHeight,
          (r % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
          odb::dbRowDir::HORIZONTAL,
          kSites,
          kSiteWidth);
    }
    for (int r = 0; r < kFullRows; ++r) {
      odb::dbRow::create(
          block_,
          ("FULL_" + std::to_string(r)).c_str(),
          site_,
          0,
          r * kRowHeight,
          (r % 2 == 0) ? odb::dbOrientType::R0 : odb::dbOrientType::MX,
          odb::dbRowDir::HORIZONTAL,
          kSites,
          kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());
  }

  odb::dbInst* addInv(const char* name,
                      int site_x,
                      int y_dbu,
                      odb::dbPlacementStatus status
                      = odb::dbPlacementStatus::PLACED)
  {
    odb::dbInst* inst
        = odb::dbInst::create(block_, lib_->findMaster("INV_X1"), name);
    inst->setLocation(site_x * kSiteWidth, y_dbu);
    inst->setOrient(odb::dbOrientType::R0);
    inst->setPlacementStatus(status);
    return inst;
  }
  int placeAndCountMoves(const char* tag)
  {
    const std::string log_path
        = testing::TempDir() + "/neg_row_snap_" + tag + ".log";
    {
      utl::Logger log(log_path.c_str());
      Opendp dp(db_.get(), &log);
      dp.detailedPlacement(0, 0);
      dp.reportLegalizationStats();
    }
    std::ifstream in(log_path);
    std::string line;
    const std::string prefix = "total moves";
    while (std::getline(in, line)) {
      if (line.starts_with(prefix)) {
        return std::stoi(line.substr(prefix.size()));
      }
    }
    return -1;
  }
};

TEST_F(NegotiationRowSnapTest, SnapsToNearestHostingRowAndAlternatesTies)
{
  buildHalfRowBlock("neg_snap_nearest");
  // Place pairs on both sides of y = kHalfHeight so consecutive indices span
  // both tie-break parities and prove unrounded db locations break toward row
  // 0 and row 1 respectively.
  odb::dbInst* u_low_0 = addInv("u_low_0", 2, kHalfHeight - 100);
  odb::dbInst* u_low_1 = addInv("u_low_1", 6, kHalfHeight - 100);
  odb::dbInst* u_high_0 = addInv("u_high_0", 10, kHalfHeight + 100);
  odb::dbInst* u_high_1 = addInv("u_high_1", 14, kHalfHeight + 100);
  // Near the very top full row to cover r + cell.height == grid_h_.
  const int top_y = (kFullRows - 1) * kRowHeight;
  odb::dbInst* u_top = addInv("u_top", 18, top_y - kHalfHeight + 100);
  // Exact midpoint ties between full row 2 and full row 3 alternate by index.
  const int mid_y = 2 * kRowHeight + kHalfHeight;
  odb::dbInst* t0 = addInv("t0", 2, mid_y);
  odb::dbInst* t1 = addInv("t1", 10, mid_y);

  EXPECT_EQ(placeAndCountMoves("nearest"), 0);
  EXPECT_NO_THROW(dp_.checkPlacement(false));
  EXPECT_EQ(u_low_0->getLocation().y(), 0);
  EXPECT_EQ(u_low_1->getLocation().y(), 0);
  EXPECT_EQ(u_high_0->getLocation().y(), kRowHeight);
  EXPECT_EQ(u_high_1->getLocation().y(), kRowHeight);
  EXPECT_EQ(u_top->getLocation().y(), top_y);
  EXPECT_NE(t0->getLocation().y(), t1->getLocation().y());
  EXPECT_EQ(t0->getLocation().y() + t1->getLocation().y(), 5 * kRowHeight);
}

TEST_F(NegotiationRowSnapTest, PreservesInitYAnchorWhenNearestRowIsCrowded)
{
  buildHalfRowBlock("neg_snap_anchor");
  // Anchor a movable INV_X1 at (6, 0) flanked by fixed cells at 2..5 and 8..11
  // so row 0 is placeable (movable overlap only) yet the nearest free spot on
  // row 0 is 6 sites away. With init_y kept on the half-row (4 sites from both
  // row 0 and row 1), u moves vertically to (6, kRowHeight) instead of
  // shifting 6 sites horizontally on row 0 (which would beat the 7-site jump
  // if init_y had been overwritten to row 0).
  for (int sx : {2, 4, 8, 10}) {
    addInv(("fix_" + std::to_string(sx)).c_str(),
           sx,
           0,
           odb::dbPlacementStatus::FIRM);
  }
  addInv("occ", 6, 0);
  odb::dbInst* u = addInv("u", 6, kHalfHeight - 100);

  ASSERT_NO_THROW(dp_.detailedPlacement(0, 0));
  EXPECT_NO_THROW(dp_.checkPlacement(false));
  EXPECT_EQ(u->getLocation().x(), 6 * kSiteWidth);
  EXPECT_EQ(u->getLocation().y(), kRowHeight);
}

TEST_F(NegotiationRowSnapTest, SkipsBlockedAndOutOfFenceRows)
{
  buildHalfRowBlock("neg_snap_fence");
  // Place a half-height blocker on half-row 0 only so u_blk starts on an
  // unobstructed half-row 1 (entering the invalid-row snap branch) while full
  // row 0 (half-rows 0..1) is blocked.
  odb::dbMaster* half_blk = odb::dbMaster::create(lib_, "NEG_HALF_BLK");
  half_blk->setType(odb::dbMasterType::CORE);
  half_blk->setWidth(kSiteWidth);
  half_blk->setHeight(kHalfHeight);
  half_blk->setSite(lib_->findSite("NEG_HALF_SITE"));
  half_blk->setOrigin(0, 0);
  half_blk->setFrozen();
  odb::dbInst* blk = odb::dbInst::create(block_, half_blk, "blk");
  blk->setLocation(2 * kSiteWidth, 0);
  blk->setOrient(odb::dbOrientType::R0);
  blk->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  odb::dbInst* u_blk = addInv("u_blk", 2, kHalfHeight - 100);

  odb::dbInst* u_fence = addInv("u_fence", 10, kHalfHeight - 100);
  odb::dbRegion* region = odb::dbRegion::create(block_, "upper");
  region->setRegionType(odb::dbRegionType::EXCLUSIVE);
  odb::dbBox::create(
      region, 8 * kSiteWidth, kHalfHeight, 14 * kSiteWidth, 2 * kRowHeight);
  odb::dbGroup* group = odb::dbGroup::create(region, "upper_group");
  group->addInst(u_fence);

  EXPECT_EQ(placeAndCountMoves("fence"), 0);
  EXPECT_NO_THROW(dp_.checkPlacement(false));
  EXPECT_EQ(u_blk->getLocation().y(), kRowHeight);
  EXPECT_EQ(u_fence->getLocation().y(), kRowHeight);
}

TEST_F(NegotiationRowSnapTest, DoesNotCrossBlockagesOrExceedRowCap)
{
  buildHalfRowBlock("neg_snap_blocked_both");
  odb::dbMaster* half_blk = odb::dbMaster::create(lib_, "NEG_HALF_BLK");
  half_blk->setType(odb::dbMasterType::CORE);
  half_blk->setWidth(kSiteWidth);
  half_blk->setHeight(kHalfHeight);
  half_blk->setSite(lib_->findSite("NEG_HALF_SITE"));
  half_blk->setOrigin(0, 0);
  half_blk->setFrozen();
  auto add_blk = [&](const char* name, int half_row) {
    odb::dbInst* blk = odb::dbInst::create(block_, half_blk, name);
    blk->setLocation(6 * kSiteWidth, half_row * kHalfHeight);
    blk->setOrient(odb::dbOrientType::R0);
    blk->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  };
  // Block both adjacent hosting rows around u at half-row 1 (rows 1..2 free)
  // while leaving (6, 3 * kRowHeight) open above and (5, 0)/(7, 0) adjacent.
  add_blk("blk_lo", 0);
  add_blk("blk_hi3", 3);
  add_blk("blk_hi4", 4);
  add_blk("blk_hi5", 5);
  odb::dbInst* u = addInv("u", 6, kHalfHeight);

  dp_.detailedPlacement(0, 0);
  EXPECT_NO_THROW(dp_.checkPlacement(false));
  EXPECT_LE(u->getLocation().y(), kRowHeight);
  EXPECT_NE(u->getLocation().x(), 6 * kSiteWidth);

  // Without FULL_1, half-row 2 is 2 grid rows from the nearest hosting row,
  // so max_displacement_y = 1 must stop the snap instead of exceeding the cap.
  odb::dbInst::destroy(u);
  for (odb::dbRow* row : block_->getRows()) {
    if (row->getName() == "FULL_1") {
      odb::dbRow::destroy(row);
      break;
    }
  }
  addInv("u_cap", 12, kRowHeight);
  EXPECT_THROW(dp_.detailedPlacement(10, 1), std::runtime_error);
}

}  // namespace
}  // namespace dpl

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "gpl/Replace.h"
#include "gpl_design_builder.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "openroad/gpl/src/placerBase.h"
#include "tst/db_fixture.h"

namespace gpl {
namespace {

struct MasterTypeCase
{
  odb::dbMasterType::Value type;
  // Whether an instance of this master stands in a row, and therefore has to
  // be part of the placer's world.  Mirrors dbMaster::isCoreAutoPlaceable().
  bool occupies_a_site;
};

// Every dbMasterType, classified.  Core cells, macros and the row based
// endcaps take up a site; the pad ring (pads, bumps, rings and the pre-LEF58
// ENDCAP corner classes, which sit outside the core) does not.
constexpr MasterTypeCase kMasterTypes[] = {
    {.type = odb::dbMasterType::COVER, .occupies_a_site = false},
    {.type = odb::dbMasterType::COVER_BUMP, .occupies_a_site = false},
    {.type = odb::dbMasterType::RING, .occupies_a_site = false},
    {.type = odb::dbMasterType::BLOCK, .occupies_a_site = true},
    {.type = odb::dbMasterType::BLOCK_BLACKBOX, .occupies_a_site = true},
    {.type = odb::dbMasterType::BLOCK_SOFT, .occupies_a_site = true},
    {.type = odb::dbMasterType::PAD, .occupies_a_site = false},
    {.type = odb::dbMasterType::PAD_INPUT, .occupies_a_site = false},
    {.type = odb::dbMasterType::PAD_OUTPUT, .occupies_a_site = false},
    {.type = odb::dbMasterType::PAD_INOUT, .occupies_a_site = false},
    {.type = odb::dbMasterType::PAD_POWER, .occupies_a_site = false},
    {.type = odb::dbMasterType::PAD_SPACER, .occupies_a_site = false},
    {.type = odb::dbMasterType::PAD_AREAIO, .occupies_a_site = false},
    {.type = odb::dbMasterType::CORE, .occupies_a_site = true},
    {.type = odb::dbMasterType::CORE_FEEDTHRU, .occupies_a_site = true},
    {.type = odb::dbMasterType::CORE_TIEHIGH, .occupies_a_site = true},
    {.type = odb::dbMasterType::CORE_TIELOW, .occupies_a_site = true},
    {.type = odb::dbMasterType::CORE_SPACER, .occupies_a_site = true},
    {.type = odb::dbMasterType::CORE_ANTENNACELL, .occupies_a_site = true},
    // gf180's TAP_TAPCELL_ROW_* cells (__filltie).
    {.type = odb::dbMasterType::CORE_WELLTAP, .occupies_a_site = true},
    {.type = odb::dbMasterType::ENDCAP, .occupies_a_site = true},
    // gf180's PHY_EDGE_ROW_* cells (__endcap).
    {.type = odb::dbMasterType::ENDCAP_PRE, .occupies_a_site = true},
    {.type = odb::dbMasterType::ENDCAP_POST, .occupies_a_site = true},
    {.type = odb::dbMasterType::ENDCAP_TOPLEFT, .occupies_a_site = false},
    {.type = odb::dbMasterType::ENDCAP_TOPRIGHT, .occupies_a_site = false},
    {.type = odb::dbMasterType::ENDCAP_BOTTOMLEFT, .occupies_a_site = false},
    {.type = odb::dbMasterType::ENDCAP_BOTTOMRIGHT, .occupies_a_site = false},
    // The LEF58 endcaps, as emitted by tap's place_endcaps.
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_BOTTOMEDGE,
        .occupies_a_site = true,
    },
    {.type = odb::dbMasterType::ENDCAP_LEF58_TOPEDGE, .occupies_a_site = true},
    {.type = odb::dbMasterType::ENDCAP_LEF58_LEFTEDGE, .occupies_a_site = true},
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_RIGHTEDGE,
        .occupies_a_site = true,
    },
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMEDGE,
        .occupies_a_site = true,
    },
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_LEFTBOTTOMEDGE,
        .occupies_a_site = true,
    },
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_RIGHTTOPEDGE,
        .occupies_a_site = true,
    },
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_LEFTTOPEDGE,
        .occupies_a_site = true,
    },
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMCORNER,
        .occupies_a_site = true,
    },
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_LEFTBOTTOMCORNER,
        .occupies_a_site = true,
    },
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_RIGHTTOPCORNER,
        .occupies_a_site = true,
    },
    {
        .type = odb::dbMasterType::ENDCAP_LEF58_LEFTTOPCORNER,
        .occupies_a_site = true,
    },
};

// dbMasterType::getString() with the spaces gtest does not allow in a test
// name turned into underscores: "CORE SPACER" -> "CORE_SPACER".
std::string testName(odb::dbMasterType::Value type)
{
  std::string name = odb::dbMasterType(type).getString();
  for (char& c : name) {
    if (c == ' ') {
      c = '_';
    }
  }
  return name;
}

// A bare core: kRows rows of kRowSites sites, plus one movable core cell so
// the block is never instance-less.
class PlacerBaseTest : public tst::DbFixture
{
 protected:
  static constexpr int kDbuPerMicron = 1000;
  static constexpr int kSiteWidth = 200;
  static constexpr int kRowHeight = 2000;
  static constexpr int kRowSites = 100;
  static constexpr int kRows = 10;
  // Two sites wide, one row tall: the shape of gf180's __endcap.
  static constexpr int kEndcapWidth = 2 * kSiteWidth;

  void SetUp() override
  {
    db_->setDbuPerMicron(kDbuPerMicron);
    odb::dbTech* tech = odb::dbTech::create(db_.get(), "tech");
    odb::dbTechLayer::create(tech, "metal1", odb::dbTechLayerType::ROUTING);

    lib_ = odb::dbLib::create(db_.get(), "lib", tech);
    site_ = odb::dbSite::create(lib_, "site");
    site_->setWidth(kSiteWidth);
    site_->setHeight(kRowHeight);
    site_->setClass(odb::dbSiteClass::CORE);

    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech);
    block_ = odb::dbBlock::create(chip, "top");
    // One row of margin around the core so the die contains it.
    block_->setDieArea(odb::Rect(
        0, 0, (kRowSites + 2) * kSiteWidth, (kRows + 2) * kRowHeight));
    for (int row = 0; row < kRows; ++row) {
      odb::dbRow::create(block_,
                         ("row" + std::to_string(row)).c_str(),
                         site_,
                         kSiteWidth,
                         (row + 1) * kRowHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kRowSites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());

    // A movable core cell, so the block is never instance-less.
    odb::dbInst* core = odb::dbInst::create(
        block_, makeMaster("core_cell", odb::dbMasterType::CORE), "u_core");
    core->setLocation(kSiteWidth * 10, kRowHeight * 5);
    core->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  // Debug aid for a fixture-built design, which no .def/.odb on disk holds:
  //   OR_TEST_DUMP_DB=/tmp/x.odb ./placer_base_test --gtest_filter=<one case>
  //   openroad -gui -no_init  ->  read_db /tmp/x.odb
  void TearDown() override
  {
    const char* path = std::getenv("OR_TEST_DUMP_DB");
    if (path != nullptr) {
      std::ofstream out(path, std::ios::binary);
      db_->write(out);
    }
  }

  odb::dbMaster* makeMaster(const char* name, odb::dbMasterType::Value type)
  {
    odb::dbMaster* master = odb::dbMaster::create(lib_, name);
    master->setType(odb::dbMasterType(type));
    master->setWidth(2 * kSiteWidth);
    master->setHeight(kRowHeight);
    master->setSite(site_);
    master->setFrozen();
    return master;
  }

  odb::dbLib* lib_ = nullptr;
  odb::dbSite* site_ = nullptr;
  odb::dbBlock* block_ = nullptr;
};

// PlacerBaseCommon must pick up every master that takes up a placement site,
// the same set dpl works on.  Endcaps are the interesting case: they are
// neither CORE nor BLOCK, so a placer filtering on those two classes drops
// them.  In gf180 that silently hid all the PHY_EDGE_ROW_* cells (CLASS
// ENDCAP PRE) sitting at both ends of every row, while the tap cells
// (CLASS CORE WELLTAP) were picked up as usual.
class MasterTypeVisibility : public PlacerBaseTest,
                             public testing::WithParamInterface<MasterTypeCase>
{
};

TEST_P(MasterTypeVisibility, InstanceIsSeenByGpl)
{
  const MasterTypeCase& param = GetParam();

  odb::dbInst* inst = odb::dbInst::create(
      block_, makeMaster("test_cell", param.type), "u_test");
  // Placed at the left edge of the bottom row, where tapcell puts endcaps.
  inst->setLocation(kSiteWidth, kRowHeight);
  inst->setPlacementStatus(odb::dbPlacementStatus::LOCKED);

  PlaceOptions options;
  PlacerBaseVars vars(options);
  PlacerBaseCommon pbc(db_.get(), vars, &logger_);

  const char* master_class = odb::dbMasterType(param.type).getString();
  Instance* pb_inst = pbc.dbToPb(inst);
  if (param.occupies_a_site) {
    ASSERT_NE(pb_inst, nullptr)
        << "master class " << master_class
        << " takes up a placement site but gpl did not see the instance, so "
           "its area is free for gpl to place cells on";
    EXPECT_TRUE(pb_inst->isFixed())
        << "master class " << master_class
        << " is LOCKED and must be a fixed obstacle for gpl";
  } else {
    EXPECT_EQ(pb_inst, nullptr)
        << "master class " << master_class
        << " never stands in a row and must stay out of gpl";
  }
}

INSTANTIATE_TEST_SUITE_P(
    MasterTypes,
    MasterTypeVisibility,
    testing::ValuesIn(kMasterTypes),
    [](const testing::TestParamInfo<MasterTypeCase>& info) {
      return testName(info.param.type);
    });

// A master class that odb gains but nobody classifies above would silently go
// untested, so pin the table to the enum.
TEST(MasterTypeTable, ClassifiesEveryMasterType)
{
  constexpr int kLastType = odb::dbMasterType::ENDCAP_LEF58_LEFTTOPCORNER;
  ASSERT_EQ(std::size(kMasterTypes), kLastType + 1)
      << "dbMasterType gained or lost a value; classify it in kMasterTypes";

  std::set<int> classified;
  for (const MasterTypeCase& c : kMasterTypes) {
    EXPECT_TRUE(classified.insert(c.type).second)
        << odb::dbMasterType(c.type).getString() << " is listed twice";
  }
  for (int type = 0; type <= kLastType; ++type) {
    EXPECT_EQ(classified.count(type), 1u)
        << "master class "
        << odb::dbMasterType(static_cast<odb::dbMasterType::Value>(type))
               .getString()
        << " is not classified in kMasterTypes";
  }
}

using EndcapObstacles = PlacerBaseTest;

// The consequence of the filter above: an endcap at each row end is area the
// placer cannot fill.  Dropping them let gpl spread cells at the target
// density over sites that were already taken, which dpl then had to undo.
TEST_F(EndcapObstacles, EndcapsAreFixedObstaclesWithArea)
{
  odb::dbMaster* endcap = makeMaster("endcap", odb::dbMasterType::ENDCAP_PRE);
  const int right_x = kSiteWidth + kRowSites * kSiteWidth - kEndcapWidth;
  for (int row = 0; row < kRows; ++row) {
    const int y = (row + 1) * kRowHeight;
    for (const auto& [side, x] :
         {std::pair{"left", kSiteWidth}, std::pair{"right", right_x}}) {
      odb::dbInst* inst = odb::dbInst::create(
          block_,
          endcap,
          ("PHY_EDGE_ROW_" + std::to_string(row) + "_" + side).c_str());
      inst->setLocation(x, y);
      inst->setPlacementStatus(odb::dbPlacementStatus::LOCKED);
    }
  }

  PlaceOptions options;
  PlacerBaseVars vars(options);
  auto pbc = std::make_shared<PlacerBaseCommon>(db_.get(), vars, &logger_);
  PlacerBase pb(db_.get(), pbc, &logger_, /* check_density = */ false);

  EXPECT_EQ(pb.fixedInsts().size(), 2 * kRows);
  EXPECT_EQ(pb.placeInsts().size(), 1);

  int64_t fixed_area = 0;
  for (Instance* inst : pb.fixedInsts()) {
    fixed_area += inst->getArea();
  }
  const int64_t endcap_area
      = static_cast<int64_t>(2 * kRows) * kEndcapWidth * kRowHeight;
  EXPECT_EQ(fixed_area, endcap_area)
      << "endcap area must be taken out of the area gpl is free to fill";
  EXPECT_LT(fixed_area, pb.getRegionArea());
}

// The pin density adjust resizes each movable standard cell with more than
// two signal pins toward the average pin density of those cells.
class PinDensityAdjust : public PlacerBaseTest
{
 protected:
  // A master `sites` wide and `rows` tall with `pins` signal pins.
  odb::dbMaster* makePinnedMaster(const char* name,
                                  const odb::dbMasterType::Value type,
                                  const int sites,
                                  const int rows,
                                  const int pins)
  {
    odb::dbMaster* master = odb::dbMaster::create(lib_, name);
    master->setType(odb::dbMasterType(type));
    master->setWidth(sites * kSiteWidth);
    master->setHeight(rows * kRowHeight);
    master->setSite(site_);
    for (int i = 0; i < pins; ++i) {
      odb::dbMTerm::create(master,
                           ("p" + std::to_string(i)).c_str(),
                           odb::dbIoType::INPUT,
                           odb::dbSigType::SIGNAL);
    }
    master->setFrozen();
    return master;
  }

  odb::dbInst* place(odb::dbMaster* master,
                     const std::string& name,
                     const int site,
                     const int row)
  {
    odb::dbInst* inst = odb::dbInst::create(block_, master, name.c_str());
    inst->setLocation((site + 1) * kSiteWidth, (row + 1) * kRowHeight);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return inst;
  }

  // Five movable three-pin cells along the bottom row.
  std::vector<odb::dbInst*> placeCells()
  {
    odb::dbMaster* cell
        = makePinnedMaster("cell", odb::dbMasterType::CORE, 2, 1, 3);
    constexpr int kCells = 5;
    std::vector<odb::dbInst*> cells;
    cells.reserve(kCells);
    for (int i = 0; i < kCells; ++i) {
      cells.push_back(place(cell, "u_cell" + std::to_string(i), 4 * i, 0));
    }
    return cells;
  }

  // A movable 20-site by 4-row macro with three signal pins.
  odb::dbInst* placeMacro()
  {
    odb::dbMaster* macro
        = makePinnedMaster("macro", odb::dbMasterType::BLOCK, 20, 4, 3);
    return place(macro, "u_macro", 50, 5);
  }

  // The width and height gpl gives each of `insts`.
  std::vector<std::pair<int, int>> placerSizes(
      const std::vector<odb::dbInst*>& insts)
  {
    const PlaceOptions options;
    const PlacerBaseVars vars(options);
    const PlacerBaseCommon pbc(db_.get(), vars, &logger_);
    std::vector<std::pair<int, int>> sizes;
    for (odb::dbInst* inst : insts) {
      const Instance* placed = pbc.dbToPb(inst);
      sizes.emplace_back(placed->dx(), placed->dy());
    }
    return sizes;
  }
};

// A resized macro box could overhang the core, since the core clamp holds
// the resized box.
TEST_F(PinDensityAdjust, MovableMacroKeepsItsSize)
{
  placeCells();
  odb::dbInst* macro = placeMacro();

  const std::vector<std::pair<int, int>> sizes = placerSizes({macro});

  EXPECT_EQ(sizes[0], std::pair(20 * kSiteWidth, 4 * kRowHeight));
}

// A macro has few pins for its area; counted in the average it would push
// every multi-pin cell to the growth cap.
TEST_F(PinDensityAdjust, MovableMacroLeavesCellSizesUnchanged)
{
  const std::vector<odb::dbInst*> cells = placeCells();
  const std::vector<std::pair<int, int>> alone = placerSizes(cells);

  placeMacro();

  EXPECT_EQ(placerSizes(cells), alone);
}

// PlaceOptions::macroAreaInDenominator takes a macro that is not yet placed out
// of the area the cells can use, as if it were fixed inside the core, instead
// of counting it as movable area. The core is 100 x 10 sites, the cells cover
// 200 of those sites, and the macro covers 350.
class MacroAreaInDenominator : public PlacerBaseTest
{
 protected:
  static constexpr int kMacroSites = 50;
  static constexpr int kMacroRows = 7;
  static constexpr float kTargetDensity = 0.5f;

  void SetUp() override
  {
    PlacerBaseTest::SetUp();

    // With the fixture's own cell, 100 cells of two sites each.
    odb::dbMaster* cell = lib_->findMaster("core_cell");
    for (int i = 1; i < 100; ++i) {
      odb::dbInst::create(block_, cell, ("u_cell" + std::to_string(i)).c_str());
    }

    odb::dbMaster* master = odb::dbMaster::create(lib_, "macro");
    master->setType(odb::dbMasterType::BLOCK);
    master->setWidth(kMacroSites * kSiteWidth);
    master->setHeight(kMacroRows * kRowHeight);
    master->setFrozen();
    macro_ = odb::dbInst::create(block_, master, "u_macro");
  }

  // Puts the macro's lower left corner on a site of the bottom row.
  void placeMacro(const int site, const odb::dbPlacementStatus::Value status)
  {
    macro_->setLocation((site + 1) * kSiteWidth, kRowHeight);
    macro_->setPlacementStatus(status);
  }

  float uniformDensity(const bool macro_area_in_denominator)
  {
    PlaceOptions options;
    options.macroAreaInDenominator = macro_area_in_denominator;
    const PlacerBaseVars vars(options);
    auto pbc = std::make_shared<PlacerBaseCommon>(db_.get(), vars, &logger_);
    const PlacerBase pb(
        db_.get(), std::move(pbc), &logger_, /* check_density = */ false);
    return pb
        .computeUniformTargetDensity(/* use_uniform_target_density = */ false,
                                     kTargetDensity)
        .uniform_target_density;
  }

  odb::dbInst* macro_ = nullptr;
};

// Densities are rounded up to the next hundredth.
TEST_F(MacroAreaInDenominator, UnplacedMacroLeavesTheAvailableArea)
{
  // 200 / (1000 - 350) = 0.308
  EXPECT_FLOAT_EQ(uniformDensity(true), 0.31f);
  // The macro counts at the target density: (200 + 0.5 * 350) / 1000 = 0.375
  EXPECT_FLOAT_EQ(uniformDensity(false), 0.38f);
}

TEST_F(MacroAreaInDenominator, FixedMacroIsUnaffected)
{
  placeMacro(0, odb::dbPlacementStatus::FIRM);

  // 200 / (1000 - 350) = 0.308
  EXPECT_FLOAT_EQ(uniformDensity(true), 0.31f);
  EXPECT_FLOAT_EQ(uniformDensity(false), 0.31f);
}

// The location of a macro that is still to be placed does not matter, so all
// of its area counts. A fixed one takes up only what it overlaps.
TEST_F(MacroAreaInDenominator, OnlyFixedMacroIsClippedToTheCore)
{
  // The right half of the macro is outside the core.
  constexpr int kSite = kRowSites - kMacroSites / 2;

  placeMacro(kSite, odb::dbPlacementStatus::PLACED);
  // 200 / (1000 - 350) = 0.308
  EXPECT_FLOAT_EQ(uniformDensity(true), 0.31f);

  placeMacro(kSite, odb::dbPlacementStatus::FIRM);
  // 200 / (1000 - 175) = 0.242
  EXPECT_FLOAT_EQ(uniformDensity(true), 0.25f);
}

class PinGeometryTest : public tst::DbFixture
{
};

// gpl's pin positions are the centers of the pins' shapes as odb places them,
// in every orientation.
TEST_F(PinGeometryTest, PinsMatchOdbInEveryOrientation)
{
  DesignBuilder builder(getDb());
  const odb::Rect core = builder.core();
  const odb::dbOrientType::Value orients[] = {
      odb::dbOrientType::R0,
      odb::dbOrientType::R90,
      odb::dbOrientType::R180,
      odb::dbOrientType::R270,
      odb::dbOrientType::MY,
      odb::dbOrientType::MX,
      odb::dbOrientType::MXR90,
      odb::dbOrientType::MYR90,
  };
  std::vector<odb::dbInst*> cells;
  for (const odb::dbOrientType::Value orient : orients) {
    const int i = static_cast<int>(cells.size());
    odb::dbInst* inst = builder.addCell("c" + std::to_string(i));
    inst->setOrient(orient);
    inst->setLocation(core.xMin() + 1000 + 2200 * i,
                      core.yMin() + 2000 * (i % 5));
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    cells.push_back(inst);
  }
  // A ring of two-pin nets, one net on every cell, and an IO.
  for (std::size_t i = 0; i < cells.size(); ++i) {
    const std::string net = "ring" + std::to_string(i);
    builder.connect(cells[i], "E", net);
    builder.connect(cells[(i + 1) % cells.size()], "W", net);
    builder.connect(cells[i], "S", "bus");
  }
  builder.connect(
      cells[0], "N", builder.addIo("in", DesignBuilder::Edge::kLeft, 0.3));

  const PlaceOptions options;
  const PlacerBaseVars vars(options);
  const PlacerBaseCommon pbc(getDb(), vars, getLogger());

  for (odb::dbInst* inst : cells) {
    for (odb::dbITerm* iterm : inst->getITerms()) {
      if (iterm->getNet() == nullptr) {
        continue;
      }
      const Pin* pin = pbc.dbToPb(iterm);
      ASSERT_NE(pin, nullptr) << iterm->getName();
      const odb::Point expected = iterm->getBBox().center();
      EXPECT_EQ(pin->cx(), expected.x())
          << iterm->getName() << " in " << inst->getOrient().getString();
      EXPECT_EQ(pin->cy(), expected.y())
          << iterm->getName() << " in " << inst->getOrient().getString();
    }
  }
}

class MacroHeightLimitTest : public tst::DbFixture
{
 protected:
  static constexpr int kDbuPerMicron = 1000;
  static constexpr int kSiteWidth = 100;
  static constexpr int kCoreHeight = 1000;
  static constexpr int kDoubleHeight = 2000;
  static constexpr int kRowSites = 100;
  static constexpr int kCoreRows = 20;

  void SetUp() override
  {
    db_->setDbuPerMicron(kDbuPerMicron);
    odb::dbTech* tech = odb::dbTech::create(db_.get(), "tech");
    odb::dbTechLayer::create(tech, "metal1", odb::dbTechLayerType::ROUTING);

    lib_ = odb::dbLib::create(db_.get(), "lib", tech);
    core_site_ = makeSite("core", kCoreHeight, odb::dbSiteClass::CORE);
    double_site_ = makeSite("bcore", kDoubleHeight, odb::dbSiteClass::CORE);

    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech);
    block_ = odb::dbBlock::create(chip, "top");
    block_->setDieArea(odb::Rect(
        0, 0, (kRowSites + 2) * kSiteWidth, (kCoreRows + 2) * kCoreHeight));

    // Create single-height core rows first so block->getRows().begin() yields
    // core_site_ (siteSizeY_ == kCoreHeight).
    for (int row = 0; row < kCoreRows; ++row) {
      odb::dbRow::create(block_,
                         ("core_row" + std::to_string(row)).c_str(),
                         core_site_,
                         kSiteWidth,
                         (row + 1) * kCoreHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kRowSites,
                         kSiteWidth);
    }
    for (int row = 0; row < kCoreRows / 2; ++row) {
      odb::dbRow::create(block_,
                         ("bcore_row" + std::to_string(row)).c_str(),
                         double_site_,
                         kSiteWidth,
                         kCoreHeight + row * kDoubleHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kRowSites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());

    odb::dbMaster* base_cell = makeMaster(
        "base_cell", odb::dbMasterType::CORE, kCoreHeight, core_site_);
    base_inst_ = odb::dbInst::create(block_, base_cell, "u_base");
    base_inst_->setLocation(kSiteWidth, kCoreHeight);
    base_inst_->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  odb::dbSite* makeSite(const char* name,
                        int height,
                        odb::dbSiteClass::Value site_class)
  {
    odb::dbSite* site = odb::dbSite::create(lib_, name);
    site->setWidth(kSiteWidth);
    site->setHeight(height);
    site->setClass(site_class);
    return site;
  }

  odb::dbMaster* makeMaster(const char* name,
                            odb::dbMasterType::Value type,
                            int height,
                            odb::dbSite* site)
  {
    odb::dbMaster* master = odb::dbMaster::create(lib_, name);
    master->setType(odb::dbMasterType(type));
    master->setWidth(4 * kSiteWidth);
    master->setHeight(height);
    if (site != nullptr) {
      master->setSite(site);
    }
    master->setFrozen();
    return master;
  }

  odb::dbInst* addInst(const char* name,
                       odb::dbMasterType::Value type,
                       int height,
                       odb::dbSite* site)
  {
    odb::dbMaster* master = makeMaster(name, type, height, site);
    odb::dbInst* inst = odb::dbInst::create(
        block_, master, (std::string("u_") + name).c_str());
    inst->setLocation(kSiteWidth * 10, kCoreHeight);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return inst;
  }

  struct PlacerSummary
  {
    std::shared_ptr<PlacerBaseCommon> pbc;
    std::unique_ptr<PlacerBase> pb;
  };

  PlacerSummary buildPlacer(bool disable_pin_density_adjust = true)
  {
    PlaceOptions options;
    options.disablePinDensityAdjust = disable_pin_density_adjust;
    const PlacerBaseVars vars(options);
    auto pbc = std::make_shared<PlacerBaseCommon>(db_.get(), vars, &logger_);
    EXPECT_EQ(pbc->siteSizeY(), kCoreHeight);
    auto pb = std::make_unique<PlacerBase>(
        db_.get(), pbc, &logger_, /*check_density=*/false);
    return {.pbc = std::move(pbc), .pb = std::move(pb)};
  }

  odb::dbLib* lib_ = nullptr;
  odb::dbSite* core_site_ = nullptr;
  odb::dbSite* double_site_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  odb::dbInst* base_inst_ = nullptr;
};

TEST_F(MacroHeightLimitTest, DoubleHeightSiteMultiRowCellIsNotMacro)
{
  // 8 single-height rows == 4 double-height rows (<= 6 double-height rows).
  odb::dbInst* mb8
      = addInst("mb8", odb::dbMasterType::CORE, 8 * kCoreHeight, double_site_);
  const PlacerSummary s = buildPlacer();

  const Instance* pb_mb8 = s.pbc->dbToPb(mb8);
  const Instance* pb_base = s.pbc->dbToPb(base_inst_);
  ASSERT_NE(pb_mb8, nullptr);
  EXPECT_FALSE(pb_mb8->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), 0);
  EXPECT_EQ(s.pb->stdInstsArea(), pb_base->getArea() + pb_mb8->getArea());
}

TEST_F(MacroHeightLimitTest, TallMasterOnDoubleHeightSiteStillTriggersLimit)
{
  // 7 double-height rows (> 6 double-height rows).
  odb::dbInst* tall = addInst(
      "tall_bcore", odb::dbMasterType::CORE, 7 * kDoubleHeight, double_site_);
  const PlacerSummary s = buildPlacer();

  const Instance* pb_tall = s.pbc->dbToPb(tall);
  ASSERT_NE(pb_tall, nullptr);
  EXPECT_TRUE(pb_tall->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), pb_tall->getArea());
}

TEST_F(MacroHeightLimitTest, UntaggedTallMasterWithoutSiteStillTriggersLimit)
{
  // Omitted CLASS defaults to CORE; no SITE falls back to siteSizeY_.
  odb::dbInst* untagged = addInst(
      "untagged_macro", odb::dbMasterType::CORE, 7 * kCoreHeight, nullptr);
  const PlacerSummary s = buildPlacer();

  const Instance* pb_untagged = s.pbc->dbToPb(untagged);
  ASSERT_NE(pb_untagged, nullptr);
  EXPECT_TRUE(pb_untagged->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), pb_untagged->getArea());
}

TEST_F(MacroHeightLimitTest, ShorterSiteDoesNotTightenLimitBelowBlockSite)
{
  odb::dbSite* half_site
      = makeSite("half", kCoreHeight / 2, odb::dbSiteClass::CORE);
  odb::dbRow::create(block_,
                     "half_row0",
                     half_site,
                     kSiteWidth,
                     kCoreHeight,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     kRowSites,
                     kSiteWidth);
  // 5 core rows == 10 half rows (> 6 half rows, <= 6 core rows).
  odb::dbInst* cell = addInst(
      "half_site_cell", odb::dbMasterType::CORE, 5 * kCoreHeight, half_site);
  const PlacerSummary s = buildPlacer();

  const Instance* pb_cell = s.pbc->dbToPb(cell);
  ASSERT_NE(pb_cell, nullptr);
  EXPECT_FALSE(pb_cell->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), 0);
}

TEST_F(MacroHeightLimitTest, NonCoreSitesAreIgnoredForMacroLimit)
{
  odb::dbSite* pad_site
      = makeSite("pad", 5 * kCoreHeight, odb::dbSiteClass::PAD);
  odb::dbSite* none_site
      = makeSite("none", 5 * kCoreHeight, odb::dbSiteClass::NONE);
  // Add rows so this exercises the CORE class filter, not missing-row fallback.
  odb::dbRow::create(block_,
                     "pad_row0",
                     pad_site,
                     kSiteWidth,
                     kCoreHeight,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     kRowSites,
                     kSiteWidth);
  odb::dbRow::create(block_,
                     "none_row0",
                     none_site,
                     kSiteWidth,
                     kCoreHeight,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     kRowSites,
                     kSiteWidth);
  // 7 core rows (> 6 core rows, < 6 pad/none rows).
  odb::dbInst* pad_cell = addInst(
      "pad_site_cell", odb::dbMasterType::CORE, 7 * kCoreHeight, pad_site);
  odb::dbInst* none_cell = addInst(
      "none_site_cell", odb::dbMasterType::CORE, 7 * kCoreHeight, none_site);
  const PlacerSummary s = buildPlacer();

  const Instance* pb_pad = s.pbc->dbToPb(pad_cell);
  const Instance* pb_none = s.pbc->dbToPb(none_cell);
  ASSERT_NE(pb_pad, nullptr);
  ASSERT_NE(pb_none, nullptr);
  EXPECT_TRUE(pb_pad->isMacro());
  EXPECT_TRUE(pb_none->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), pb_pad->getArea() + pb_none->getArea());
}

TEST_F(MacroHeightLimitTest, CoreSiteWithoutRowsIsIgnoredForMacroLimit)
{
  odb::dbSite* unused_site
      = makeSite("unused_tall", 5 * kCoreHeight, odb::dbSiteClass::CORE);
  // No dbRow for unused_site, so an untagged master falls back to siteSizeY_.
  odb::dbInst* cell = addInst("unused_site_cell",
                              odb::dbMasterType::CORE,
                              7 * kCoreHeight,
                              unused_site);
  const PlacerSummary s = buildPlacer();

  const Instance* pb_cell = s.pbc->dbToPb(cell);
  ASSERT_NE(pb_cell, nullptr);
  EXPECT_TRUE(pb_cell->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), pb_cell->getArea());
}

TEST_F(MacroHeightLimitTest, RowPatternCoreSiteWithRowsIsAccepted)
{
  odb::dbSite* hybrid_site
      = makeSite("hybrid", kDoubleHeight, odb::dbSiteClass::CORE);
  hybrid_site->setRowPattern({
      {.site = core_site_, .orientation = odb::dbOrientType::R0},
      {.site = core_site_, .orientation = odb::dbOrientType::MX},
  });
  odb::dbRow::create(block_,
                     "hybrid_row0",
                     hybrid_site,
                     kSiteWidth,
                     kCoreHeight,
                     odb::dbOrientType::R0,
                     odb::dbRowDir::HORIZONTAL,
                     kRowSites,
                     kSiteWidth);
  odb::dbInst* cell = addInst(
      "hybrid_mb8", odb::dbMasterType::CORE, 8 * kCoreHeight, hybrid_site);
  const PlacerSummary s = buildPlacer();

  const Instance* pb_cell = s.pbc->dbToPb(cell);
  ASSERT_NE(pb_cell, nullptr);
  EXPECT_FALSE(pb_cell->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), 0);
}

TEST_F(MacroHeightLimitTest, ShortBlockMasterRemainsMacroInAreaAccounting)
{
  odb::dbInst* blk = addInst(
      "short_block", odb::dbMasterType::BLOCK, 2 * kCoreHeight, double_site_);
  const PlacerSummary s = buildPlacer();

  const Instance* pb_blk = s.pbc->dbToPb(blk);
  const Instance* pb_base = s.pbc->dbToPb(base_inst_);
  ASSERT_NE(pb_blk, nullptr);
  EXPECT_TRUE(pb_blk->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), pb_blk->getArea());
  EXPECT_EQ(s.pb->stdInstsArea(), pb_base->getArea());
}

TEST_F(MacroHeightLimitTest, PinDensityScaledSixRowCellStaysInStdArea)
{
  // A 6-row standard cell with high pin density is inflated up to 1.2x by
  // pin-density scaling (making inst->dy() > 6 * kCoreHeight), yet must keep
  // consistent stdcell accounting matching isMacro() == false.
  odb::dbMaster* tall_std = odb::dbMaster::create(lib_, "six_row_high_pin");
  tall_std->setType(odb::dbMasterType::CORE);
  tall_std->setWidth(4 * kSiteWidth);
  tall_std->setHeight(6 * kCoreHeight);
  tall_std->setSite(core_site_);
  for (int i = 0; i < 40; ++i) {
    odb::dbMTerm::create(tall_std,
                         ("p" + std::to_string(i)).c_str(),
                         odb::dbIoType::INPUT,
                         odb::dbSigType::SIGNAL);
  }
  tall_std->setFrozen();

  odb::dbInst* cell = odb::dbInst::create(block_, tall_std, "u_six_row");
  cell->setLocation(kSiteWidth * 10, kCoreHeight);
  cell->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  // Add low-pin filler cells so avg_density stays well below tall_std's pin
  // density and triggers upward pin-density scaling.
  odb::dbMaster* low_pin = makeMaster(
      "low_pin_cell", odb::dbMasterType::CORE, kCoreHeight, core_site_);
  for (int i = 0; i < 20; ++i) {
    odb::dbInst* lp = odb::dbInst::create(
        block_, low_pin, ("u_lp_" + std::to_string(i)).c_str());
    lp->setLocation(kSiteWidth * (20 + i * 2), kCoreHeight);
    lp->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  const PlacerSummary s = buildPlacer(/*disable_pin_density_adjust=*/false);
  const Instance* pb_cell = s.pbc->dbToPb(cell);
  ASSERT_NE(pb_cell, nullptr);
  EXPECT_GT(pb_cell->dy(), 6 * kCoreHeight);
  EXPECT_FALSE(pb_cell->isMacro());
  EXPECT_EQ(s.pb->largeInstsArea(), 0);
}

}  // namespace
}  // namespace gpl

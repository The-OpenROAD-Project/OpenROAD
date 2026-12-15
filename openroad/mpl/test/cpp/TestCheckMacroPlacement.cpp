// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <filesystem>
#include <memory>
#include <string>

#include "MplTest.h"
#include "gtest/gtest.h"
#include "mpl/rtl_mp.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/logger_checks.h"

namespace mpl {
namespace {

class TestCheckMacroPlacement : public MplTest
{
 protected:
  void SetUp() override
  {
    MplTest::SetUp();

    db_->getChip()->getBlock()->setCoreArea(
        odb::Rect(0, 0, die_width_, die_height_));

    macro_placer_ = std::make_unique<MacroPlacer>(db_.get(),
                                                  /*sta=*/nullptr,
                                                  &logger_,
                                                  /*tritonpart=*/nullptr);

    odb::dbLib* library = db_->findLib("lib");

    macro_master_ = odb::dbMaster::create(library, "block_master");
    macro_master_->setType(odb::dbMasterType::BLOCK);
    macro_master_->setWidth(100000);
    macro_master_->setHeight(100000);
    macro_master_->setFrozen();

    std_master_ = odb::dbMaster::create(library, "std_master");
    std_master_->setType(odb::dbMasterType::CORE);
    std_master_->setWidth(2000);
    std_master_->setHeight(2000);
    std_master_->setFrozen();
  }

  odb::dbInst* createMacro(const std::string& name)
  {
    return odb::dbInst::create(
        db_->getChip()->getBlock(), macro_master_, name.c_str());
  }

  odb::dbInst* createStdCell(const std::string& name)
  {
    return odb::dbInst::create(
        db_->getChip()->getBlock(), std_master_, name.c_str());
  }

  std::unique_ptr<MacroPlacer> macro_placer_;
  odb::dbMaster* macro_master_ = nullptr;
  odb::dbMaster* std_master_ = nullptr;
};

TEST_F(TestCheckMacroPlacement, ErrorsWhenNoBlockExists)
{
  odb::dbChip::destroy(db_->getChip());
  EXPECT_LOGGER_ERROR(macro_placer_->checkMacroPlacement(), "MPL-0085");
}

TEST_F(TestCheckMacroPlacement, FeasibleDesignLeavesDbAndDiskUnchanged)
{
  odb::dbInst* macro = createMacro("macro_1");
  odb::dbInst* cell = createStdCell("cell_1");
  const odb::Point orig_macro_loc = macro->getLocation();
  const odb::dbPlacementStatus orig_macro_status = macro->getPlacementStatus();
  const odb::Point orig_cell_loc = cell->getLocation();
  const odb::dbPlacementStatus orig_cell_status = cell->getPlacementStatus();

  const std::filesystem::path report_dir
      = std::filesystem::temp_directory_path()
        / "mpl_check_macro_placement_no_report";
  std::filesystem::remove_all(report_dir);

  MacroPlacerOptions options;
  options.report_directory = report_dir.string();

  EXPECT_NO_THROW(macro_placer_->checkMacroPlacement(options));

  EXPECT_EQ(macro->getLocation(), orig_macro_loc);
  EXPECT_EQ(macro->getPlacementStatus(), orig_macro_status);
  EXPECT_EQ(cell->getLocation(), orig_cell_loc);
  EXPECT_EQ(cell->getPlacementStatus(), orig_cell_status);
  EXPECT_TRUE(db_->getChip()->getBlock()->getBlockages().empty());
  EXPECT_TRUE(db_->getChip()->getBlock()->getGroups().empty());
  EXPECT_FALSE(std::filesystem::exists(report_dir));
}

TEST_F(TestCheckMacroPlacement, GlobalFenceOutsideCoreThrows)
{
  createMacro("macro_1");
  MacroPlacerOptions options;
  options.global_fence = odb::Rect(600000, 600000, 700000, 700000);

  EXPECT_LOGGER_ERROR(macro_placer_->checkMacroPlacement(options), "MPL-0068");
}

TEST_F(TestCheckMacroPlacement, FixedStdCellInFloorplanThrows)
{
  createMacro("macro_1");
  odb::dbInst* fixed_cell = createStdCell("fixed_cell");
  fixed_cell->setLocation(10000, 10000);
  fixed_cell->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  EXPECT_LOGGER_ERROR(macro_placer_->checkMacroPlacement(), "MPL-0050");
}

TEST_F(TestCheckMacroPlacement, FixedStdCellAllowedWhenNoUnfixedMacros)
{
  odb::dbInst* macro = createMacro("macro_1");
  macro->setLocation(10000, 10000);
  macro->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  odb::dbInst* fixed_cell = createStdCell("fixed_cell");
  fixed_cell->setLocation(20000, 20000);
  fixed_cell->setPlacementStatus(odb::dbPlacementStatus::FIRM);

  EXPECT_NO_THROW(macro_placer_->checkMacroPlacement());
}

TEST_F(TestCheckMacroPlacement, MovableCellsExceedFloorplanThrows)
{
  for (int i = 0; i < 30; ++i) {
    createMacro("macro_" + std::to_string(i));
  }

  EXPECT_LOGGER_ERROR(macro_placer_->checkMacroPlacement(), "MPL-0048");
}

TEST_F(TestCheckMacroPlacement, MinChannelDoesNotMutateSubsequentChecks)
{
  createMacro("macro_1");
  MacroPlacerOptions options;

  MacroPlacerOptions options_with_channel = options;
  options_with_channel.min_channel = {500000, 500000};

  EXPECT_LOGGER_ERROR(macro_placer_->checkMacroPlacement(options_with_channel),
                      "MPL-0048");
  EXPECT_NO_THROW(macro_placer_->checkMacroPlacement(options));
}

}  // namespace
}  // namespace mpl

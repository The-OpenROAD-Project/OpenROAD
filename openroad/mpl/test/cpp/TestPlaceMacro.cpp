// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>

#include "MplTest.h"
#include "gtest/gtest.h"
#include "mpl/rtl_mp.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/logger_checks.h"

namespace mpl {
namespace {

class TestPlaceMacro : public MplTest
{
 protected:
  void SetUp() override
  {
    MplTest::SetUp();
    db_->setDbuPerMicron(1000);
    db_->getTech()->setManufacturingGrid(1);
    odb::dbBlock* block = db_->getChip()->getBlock();
    block->setCoreArea(odb::Rect(0, 0, die_width_, die_height_));

    placer_
        = std::make_unique<MacroPlacer>(db_.get(), nullptr, &logger_, nullptr);

    macro_master_ = odb::dbMaster::create(db_->findLib("lib"), "macro_master");
    macro_master_->setType(odb::dbMasterType::BLOCK);
    macro_master_->setWidth(100000);
    macro_master_->setHeight(100000);
    macro_master_->setFrozen();

    m1_ = odb::dbInst::create(block, macro_master_, "M1");
    m1_->setLocation(10000, 10000);
    m1_->setPlacementStatus(odb::dbPlacementStatus::LOCKED);

    m2_ = odb::dbInst::create(block, macro_master_, "M2");
  }

  std::unique_ptr<MacroPlacer> placer_;
  odb::dbMaster* macro_master_ = nullptr;
  odb::dbInst* m1_ = nullptr;
  odb::dbInst* m2_ = nullptr;
};

// Placing a macro over an existing macro without -allow_overlap raises MPL-0041
// instead of silently snapping it away from the requested location.
TEST_F(TestPlaceMacro, OverlapWithoutAllowOverlapErrors)
{
  EXPECT_LOGGER_ERROR(placer_->placeMacro(m2_,
                                          30.0F,
                                          30.0F,
                                          odb::dbOrientType::R0,
                                          /*exact=*/false,
                                          /*allow_overlap=*/false,
                                          /*snap_to_site_grid=*/false),
                      "MPL-0041");
}

// Placing a macro over an existing macro with -allow_overlap snaps near the
// requested location instead of pushing it off the overlapped macro.
TEST_F(TestPlaceMacro, AllowOverlapStaysAtRequestedLocation)
{
  placer_->placeMacro(m2_,
                      30.0F,
                      30.0F,
                      odb::dbOrientType::R0,
                      /*exact=*/false,
                      /*allow_overlap=*/true,
                      /*snap_to_site_grid=*/false);

  EXPECT_EQ(m2_->getLocation(), odb::Point(30000, 30000));
}

}  // namespace
}  // namespace mpl

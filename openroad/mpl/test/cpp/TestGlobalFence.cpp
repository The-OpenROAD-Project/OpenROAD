// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>

#include "MplTest.h"
#include "gtest/gtest.h"
#include "mpl/rtl_mp.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "tst/logger_checks.h"

namespace mpl {
namespace {

class TestGlobalFence : public MplTest
{
 protected:
  void SetUp() override
  {
    MplTest::SetUp();
    db_->getChip()->getBlock()->setCoreArea(core_);
    placer_ = std::make_unique<MacroPlacer>(db_.get(),
                                            nullptr,
                                            &logger_,
                                            nullptr);
  }

  bool runWithFence(const odb::Rect& fence)
  {
    MacroPlacerOptions options;
    options.global_fence = fence;
    return placer_->run(1, options);
  }

  const odb::Rect core_{0, 0, 100000, 100000};
  std::unique_ptr<MacroPlacer> placer_;
};

TEST_F(TestGlobalFence, FenceOutsideTheCoreIsRejected)
{
  EXPECT_LOGGER_ERROR(runWithFence({200000, 0, 300000, 100000}), "MPL-0068");
}

TEST_F(TestGlobalFence, FenceOnlyTouchingTheCoreIsRejected)
{
  EXPECT_LOGGER_ERROR(runWithFence({100000, 0, 200000, 100000}), "MPL-0068");
}

TEST_F(TestGlobalFence, FenceOverlappingTheCoreIsAccepted)
{
  EXPECT_TRUE(runWithFence({50000, 0, 150000, 100000}));
}

}  // namespace
}  // namespace mpl

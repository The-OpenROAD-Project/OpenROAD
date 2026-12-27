// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "dr/FlexDR.h"
#include "frBaseTypes.h"
#include "gtest/gtest.h"

namespace drt {
namespace {

TEST(FlexDRFlowTest, OptimizationTransitionsToGuidesWithStaleIneffectiveFlag)
{
  FlexDRFlow flow;
  FlexDR::SearchRepairArgs args{};
  args.ripupMode = RipUpMode::DRC;

  flow.setLastIterationEffective(false);
  EXPECT_EQ(flow.determineNextFlow({.num_violations = 107, .args = args}),
            FlexDRFlow::State::OPTIMIZATION);

  args.offset = -2;
  EXPECT_EQ(flow.determineNextFlow({.num_violations = 87, .args = args}),
            FlexDRFlow::State::GUIDES);
}

}  // namespace
}  // namespace drt

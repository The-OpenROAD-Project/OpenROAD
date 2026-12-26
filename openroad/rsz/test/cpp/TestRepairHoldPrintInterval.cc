// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The -verbose hold repair table's row spacing: a row's worst hold slack
// can read every endpoint, so a design with many endpoints gets fewer
// rows, about 100 endpoints read an iteration, within 10 and 1,000.

#include "gtest/gtest.h"
#include "legacy/policy/RepairHold.hh"

namespace rsz {
namespace {

TEST(RepairHoldPrintInterval, EveryTenBelowTwoThousandEndpoints)
{
  EXPECT_EQ(RepairHold::printInterval(0), 10);
  EXPECT_EQ(RepairHold::printInterval(1999), 10);
  EXPECT_EQ(RepairHold::printInterval(2000), 20);
}

TEST(RepairHoldPrintInterval, HundredthOfTheEndpointsInTens)
{
  EXPECT_EQ(RepairHold::printInterval(25000), 250);
  EXPECT_EQ(RepairHold::printInterval(25999), 250);
}

TEST(RepairHoldPrintInterval, AtMostEveryThousand)
{
  EXPECT_EQ(RepairHold::printInterval(100000), 1000);
  EXPECT_EQ(RepairHold::printInterval(2000000), 1000);
}

}  // namespace
}  // namespace rsz

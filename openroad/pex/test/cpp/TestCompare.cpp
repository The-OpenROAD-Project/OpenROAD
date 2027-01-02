// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "openroad/pex/Compare.h"

namespace pex {
namespace {

NetComparison net(const double fsv_total,
                  const double pex_total,
                  std::vector<NetComparison::Coupling> couplings = {})
{
  NetComparison comparison;
  comparison.fsv_total = fsv_total;
  comparison.pex_total = pex_total;
  comparison.couplings = std::move(couplings);
  return comparison;
}

// A small net off by more than 5% but less than the floor is accurate; a
// large one off by the same share is not, and one within 5% is accurate
// though off by more than the floor.
TEST(Compare, FloorCountsSmallErrors)
{
  const std::vector<NetComparison> nets = {
      net(0.5, 0.56),  // +12%, 0.06 fF
      net(10, 11.2),   // +12%, 1.2 fF
      net(40, 41),     // +2.5%, 1 fF
      net(0.8, 0.69),  // -13.8%, 0.11 fF
  };
  const CompareScore with = score(nets, 0.1);
  EXPECT_EQ(with.totals, 4);
  EXPECT_EQ(with.totals_relative, 1);
  EXPECT_EQ(with.totals_accurate, 2);
  EXPECT_NEAR(with.p90, 0.1375, 1e-9);

  const CompareScore without = score(nets, 0);
  EXPECT_EQ(without.totals_relative, 1);
  EXPECT_EQ(without.totals_accurate, 1);
  EXPECT_EQ(without.p90, with.p90);
}

// Couplings take the same floor, against 20%.
TEST(Compare, FloorCountsSmallCouplingErrors)
{
  const std::vector<NetComparison> nets = {
      net(1,
          1,
          {
              {.net = "a", .fsv = 0.1, .pex = 0.15},  // +50%, 0.05 fF
              {.net = "b", .fsv = 4, .pex = 4.2},     // +5%, 0.2 fF
              {.net = "c", .fsv = 0.3, .pex = 0},     // absent, 0.3 fF
          }),
      net(20, 20, {{.net = "d", .fsv = 2, .pex = 2.5}}),  // +25%, 0.5 fF
  };
  const CompareScore result = score(nets, 0.1);
  EXPECT_EQ(result.couplings, 4);
  EXPECT_EQ(result.couplings_relative, 1);
  EXPECT_EQ(result.couplings_accurate, 2);
  EXPECT_EQ(score(nets, 0).couplings_accurate, 1);
}

}  // namespace
}  // namespace pex

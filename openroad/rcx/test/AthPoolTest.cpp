// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "gtest/gtest.h"
#include "rcx/extRCap.h"
#include "rcx/util.h"

namespace rcx {

// The rules reader and the distance-table interpolation set only some fields
// of a pooled extDistRC; getTotalCap() also reads diag_, which they leave
// alone, so a fresh object must start out zero in every field.
TEST(AthPool, AllocValueInitializesFreshObject)
{
  AthPool<extDistRC> pool(1);
  extDistRC* rc = pool.alloc();

  EXPECT_EQ(rc->getSep(), 0);
  EXPECT_EQ(rc->getCoupling(), 0.0);
  EXPECT_EQ(rc->getFringe(), 0.0);
  EXPECT_EQ(rc->getFringeW(), 0.0);
  EXPECT_EQ(rc->getDiag(), 0.0);
  EXPECT_EQ(rc->getRes(), 0.0);
  EXPECT_EQ(rc->getTotalCap(), 0.0);
}

}  // namespace rcx

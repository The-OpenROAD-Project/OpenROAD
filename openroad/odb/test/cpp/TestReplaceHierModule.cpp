// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <stdexcept>

#include "ReplaceHierFixture.h"
#include "gtest/gtest.h"
#include "odb/db.h"

namespace odb {
namespace {

using ReplaceHierModule = ReplaceHierFixture;

// The new module's child module instances are copied, the old module's are
// deleted, and a port reaching a cell only through a child's feedthrough is
// connected.  Timing is up to date across the swap.
TEST_F(ReplaceHierModule, CopiesChildModuleInstances)
{
  load("replace_hier_children.v");
  ASSERT_GT(slack("r2/D"), 0);

  dbModInst* outer = block_->findModInst("outer");
  ASSERT_NE(outer->swapMaster(block_->findModule("OuterB")), nullptr);

  EXPECT_EQ(block_->findModInst("outer/mid"), nullptr);
  EXPECT_FALSE(ownsModule("Mid"));
  EXPECT_FALSE(ownsModule("Inner"));
  EXPECT_EQ(block_->findInst("outer/b1"), nullptr);
  EXPECT_NE(block_->findModInst("outer/ft"), nullptr);
  EXPECT_NE(block_->findModInst("outer/sub"), nullptr);

  EXPECT_EQ(netOf("outer/b2/A"), "r1q");
  EXPECT_EQ(netOf("outer/b2/Z"), "outer/x");
  EXPECT_EQ(netOf("outer/sub/s1/A"), "outer/x");
  EXPECT_EQ(netOf("outer/sub/s1/ZN"), "outer/sub/w");
  EXPECT_EQ(netOf("outer/sub/s2/ZN"), "oz");

  // outer is now a copy of outer2.
  EXPECT_FLOAT_EQ(slack("r2/D"), slack("r3/D"));
}

// The backup of a module with children holds only its own cells, so
// swapping it back in is refused instead of dropping the children.
TEST_F(ReplaceHierModule, RefusesBackupWithoutChildren)
{
  load("replace_hier_children.v");
  dbModInst* outer
      = block_->findModInst("outer")->swapMaster(block_->findModule("OuterB"));
  ASSERT_NE(outer, nullptr);

  dbModule* backup = block_->findModule("Outer");
  ASSERT_NE(backup, nullptr);
  ASSERT_NE(backup->getOwner(), block_);
  EXPECT_THROW(outer->swapMaster(backup), std::runtime_error);
  EXPECT_EQ(block_->findModInst("outer"), outer);
}

// PairB and PairC connect their ports A and Y to each other through a
// feedthrough, while they are on different nets outside pair.  The swap is
// refused before the design is changed, also when no cell is on A (PairC).
TEST_F(ReplaceHierModule, RefusesPortsJoinedInsideOnDifferentNets)
{
  load("replace_hier_feedthrough.v");
  dbModInst* pair = block_->findModInst("pair");
  EXPECT_THROW(pair->swapMaster(block_->findModule("PairB")),
               std::runtime_error);
  dbModule* pair_c = block_->findModule("PairC");
  ASSERT_NE(pair_c, nullptr);
  EXPECT_THROW(pair->swapMaster(pair_c), std::runtime_error);
  EXPECT_EQ(block_->findModInst("pair"), pair);
  EXPECT_EQ(netOf("pair/p1/Z"), "py");
}

// pair2 (PairB) connects A to Y, so they are on one net outside; Pair would
// drive Y from p1 on that same net.  The swap is refused before the design
// is changed.
TEST_F(ReplaceHierModule, RefusesSplittingPortsJoinedInside)
{
  load("replace_hier_feedthrough.v");
  dbModInst* pair2 = block_->findModInst("pair2");
  EXPECT_THROW(pair2->swapMaster(block_->findModule("Pair")),
               std::runtime_error);
  EXPECT_EQ(block_->findModInst("pair2"), pair2);
  EXPECT_EQ(netOf("pair2/q1/A"), netOf("r1/Q"));
}

// An alternative linked into a child block, with a child of its own, is
// copied with net names relative to it: its w and its child's w stay apart.
TEST_F(ReplaceHierModule, CopiesAlternativeWithChildren)
{
  load("replace_hier_children.v");
  dbModule* outer_c = block_->findModule("OuterC");
  ASSERT_NE(outer_c, nullptr);
  ASSERT_NE(outer_c->getOwner(), block_);

  dbModInst* outer2 = block_->findModInst("outer2");
  ASSERT_NE(outer2->swapMaster(outer_c), nullptr);

  EXPECT_FALSE(ownsModule("Feed"));
  EXPECT_FALSE(ownsModule("Sub"));
  EXPECT_NE(block_->findModInst("outer2/c"), nullptr);

  EXPECT_EQ(netOf("outer2/c0/A"), "r1q");
  EXPECT_EQ(netOf("outer2/c0/ZN"), "outer2/w");
  EXPECT_EQ(netOf("outer2/c/c1/A"), "outer2/w");
  EXPECT_EQ(netOf("outer2/c/c1/Z"), "outer2/c/w");
  EXPECT_EQ(netOf("outer2/c/c2/A"), "outer2/c/w");
  EXPECT_EQ(netOf("outer2/c/c2/ZN"), "o2z");
  EXPECT_GT(slack("r3/D"), 0);
}

}  // namespace
}  // namespace odb

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gtest/gtest.h"
#include "odb/db.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

class MarkerCategoryFixture : public SimpleDbFixture
{
 protected:
  MarkerCategoryFixture()
  {
    createSimpleDB();
    block = db_->getChip()->getBlock();
  }
  dbBlock* block;
};

TEST_F(MarkerCategoryFixture, RenameTopCategoryFreesOldName)
{
  dbMarkerCategory* category = dbMarkerCategory::create(block, "A");
  ASSERT_NE(category, nullptr);

  EXPECT_TRUE(category->rename("B"));

  EXPECT_EQ(block->findMarkerCategory("A"), nullptr);
  EXPECT_EQ(block->findMarkerCategory("B"), category);
  EXPECT_NE(dbMarkerCategory::create(block, "A"), nullptr);
}

}  // namespace
}  // namespace odb

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

// Clearing rebuilds the block in place; it must keep its id.
TEST_F(SimpleDbFixture, BlockClearKeepsId)
{
  createSimpleDB();
  dbChip* chip = db_->getChip();
  dbBlock* block = chip->getBlock();
  const uint32_t id = block->getId();
  ASSERT_NE(id, 0);
  dbInst::create(block, db_->findMaster("and2"), "i1");

  block->clear();

  EXPECT_EQ(block->getId(), id);
  EXPECT_EQ(dbBlock::getBlock(chip, id), block);
  EXPECT_EQ(block->getName(), "simple_block");
  EXPECT_TRUE(block->getInsts().empty());
}

// Re-creating an existing antenna model rebuilds it in place; it must keep
// its id.
TEST_F(SimpleDbFixture, RecreateAntennaModelKeepsId)
{
  createSimpleDB();
  dbMTerm* mterm = db_->findMaster("and2")->findMTerm("a");
  dbTechAntennaPinModel* model = mterm->createDefaultAntennaModel();
  const uint32_t id = model->getId();
  ASSERT_NE(id, 0);

  EXPECT_EQ(mterm->createDefaultAntennaModel(), model);
  EXPECT_EQ(model->getId(), id);
}

// Re-creating an existing antenna rule rebuilds it in place; it must keep
// its id.
TEST_F(SimpleDbFixture, RecreateAntennaRuleKeepsId)
{
  createSimpleDB();
  dbTechLayer* layer = db_->getTech()->findLayer("L1");
  dbTechLayerAntennaRule* rule = layer->createDefaultAntennaRule();
  const uint32_t id = rule->getId();
  ASSERT_NE(id, 0);

  EXPECT_EQ(layer->createDefaultAntennaRule(), rule);
  EXPECT_EQ(rule->getId(), id);
}

}  // namespace
}  // namespace odb

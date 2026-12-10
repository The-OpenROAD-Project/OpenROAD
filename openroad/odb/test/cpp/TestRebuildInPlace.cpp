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

// Clearing rebuilds the database in place; it must come back empty with
// every table usable and keep its id and logger.
TEST_F(SimpleDbFixture, DatabaseClearLeavesUsableDb)
{
  createSimpleDB();
  dbDatabase* db = db_.get();
  const uint32_t id = db->getId();

  db->clear();

  EXPECT_EQ(db->getId(), id);
  EXPECT_EQ(db->getChip(), nullptr);
  EXPECT_TRUE(db->getLibs().empty());
  EXPECT_TRUE(db->getTechs().empty());
  EXPECT_TRUE(db->getChipInsts().empty());
  EXPECT_TRUE(db->getAlignmentMarkerRules().empty());

  dbTech* tech = dbTech::create(db, "tech");
  dbChip* chip = dbChip::create(db, tech, "top");
  EXPECT_EQ(db->findChip("top"), chip);

  // clear() keeps the installed logger rather than the default one.
  dbTechLayer::create(tech, "poly", dbTechLayerType::MASTERSLICE);
  const int warnings_before = logger_.getWarningCount();
  tech->checkLayer(/*typeChk=*/true, false, false, false);
  EXPECT_EQ(logger_.getWarningCount(), warnings_before + 1);

  dbBlock::create(chip, "top");
  EXPECT_NE(chip->getBlock(), nullptr);
}

}  // namespace
}  // namespace odb

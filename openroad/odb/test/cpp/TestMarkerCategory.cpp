// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <fstream>
#include <stdexcept>
#include <string>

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

  // A HIER chip, the top of a 3DBlox design, holding a "DRC" category with
  // one marker.
  dbChip* createHierChipWithCategory()
  {
    dbChip* hier
        = dbChip::create(db_.get(), nullptr, "stack", dbChip::ChipType::HIER);
    dbMarkerCategory* category = dbMarkerCategory::create(hier, "DRC");
    dbMarker::create(category);
    return hier;
  }

  static std::string writeReport(const std::string& name,
                                 const std::string& text)
  {
    const std::string path = testing::TempDir() + "/" + name;
    std::ofstream out(path);
    out << text;
    return path;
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

// A chip with no block has no units, layers, or nets to read a report
// against. The load is refused before it replaces the chip's category.
TEST_F(MarkerCategoryFixture, FromTRIntoChipWithoutBlockThrows)
{
  dbChip* hier = createHierChipWithCategory();
  dbMarkerCategory* category = hier->findMarkerCategory("DRC");
  const std::string path
      = writeReport("hier_chip.rpt",
                    "violation type: Short\n"
                    "    srcs: net:a net:b\n"
                    "    bbox = ( 0.1, 0.1 ) - ( 0.2, 0.2 ) on Layer L1\n");

  EXPECT_THROW(dbMarkerCategory::fromTR(hier, "DRC", path), std::runtime_error);

  EXPECT_EQ(hier->findMarkerCategory("DRC"), category);
  EXPECT_EQ(category->getMarkerCount(), 1);
}

TEST_F(MarkerCategoryFixture, FromJSONIntoChipWithoutBlockThrows)
{
  dbChip* hier = createHierChipWithCategory();
  dbMarkerCategory* category = hier->findMarkerCategory("DRC");
  const std::string path = writeReport(
      "hier_chip.json", R"({"DRC": {"violations": [{"comment": "short"}]}})");

  EXPECT_THROW(dbMarkerCategory::fromJSON(hier, path), std::runtime_error);

  EXPECT_EQ(hier->findMarkerCategory("DRC"), category);
  EXPECT_EQ(category->getMarkerCount(), 1);
}

}  // namespace
}  // namespace odb

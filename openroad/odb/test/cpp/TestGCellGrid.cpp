#include <sstream>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

TEST_F(SimpleDbFixture, test_default)
{
  createSimpleDB();
  auto block = db_->getChip()->getBlock();
  auto l1 = db_->getTech()->findLayer("L1");
  dbGCellGrid* grid = dbGCellGrid::create(block);
  grid->addGridPatternX(0, 20, 10);  // 0 10 20 30 40 50 ... 190
  grid->addGridPatternY(0, 20, 10);  // 0 10 20 30 40 50 ... 190

  EXPECT_EQ(grid->getXIdx(-1), 0);
  EXPECT_EQ(grid->getXIdx(0), 0);
  EXPECT_EQ(grid->getXIdx(5), 0);
  EXPECT_EQ(grid->getXIdx(15), 1);
  EXPECT_EQ(grid->getXIdx(210), 19);
  EXPECT_EQ(grid->getCapacity(l1, 0, 0), 0);
  EXPECT_EQ(grid->getUsage(l1, 0, 0), 0);
  // Reads leave the congestion map unchanged.
  EXPECT_EQ(grid->getLayerCongestionMap(l1).numRows(), 0);
  grid->setCapacity(l1, 0, 0, 20);
  EXPECT_EQ(grid->getCapacity(l1, 0, 0), 20);
  grid->addGridPatternX(30, 20, 10);
  EXPECT_EQ(grid->getCapacity(l1, 0, 0), 0);
}

// Patterns that interleave or repeat merge into one sorted, unique grid,
// both as they are added and after a write/read round trip.
TEST_F(SimpleDbFixture, test_merged_patterns)
{
  createSimpleDB();
  dbBlock* block = db_->getChip()->getBlock();
  dbTechLayer* l1 = db_->getTech()->findLayer("L1");

  dbTrackGrid* tracks = dbTrackGrid::create(block, l1);
  tracks->addGridPatternY(45, 3, 270);
  tracks->addGridPatternY(81, 3, 270);
  tracks->addGridPatternY(45, 3, 270);
  tracks->addGridPatternX(9, 4, 36);
  tracks->addGridPatternX(9, 4, 36);
  const std::vector<int> expected_y{45, 81, 315, 351, 585, 621};
  const std::vector<int> expected_x{9, 45, 81, 117};
  EXPECT_EQ(tracks->getGridY(), expected_y);
  EXPECT_EQ(tracks->getGridX(), expected_x);

  dbGCellGrid* gcells = dbGCellGrid::create(block);
  gcells->addGridPatternY(45, 3, 270);
  gcells->addGridPatternY(81, 3, 270);
  gcells->addGridPatternY(45, 3, 270);
  std::vector<int> gcell_y;
  gcells->getGridY(gcell_y);
  EXPECT_EQ(gcell_y, expected_y);

  std::stringstream stream;
  db_->write(stream);
  dbDatabase* db2 = dbDatabase::create();
  db2->read(stream);
  dbBlock* block2 = db2->getChip()->getBlock();
  dbTrackGrid* tracks2 = block2->findTrackGrid(db2->getTech()->findLayer("L1"));
  ASSERT_NE(tracks2, nullptr);
  EXPECT_EQ(tracks2->getGridY(), expected_y);
  EXPECT_EQ(tracks2->getGridX(), expected_x);
  gcell_y.clear();
  block2->getGCellGrid()->getGridY(gcell_y);
  EXPECT_EQ(gcell_y, expected_y);
  dbDatabase::destroy(db2);
}

// VERTICAL gives the "X" grid patterns and HORIZONTAL the "Y" ones.
TEST_F(SimpleDbFixture, test_track_grid_patterns_by_direction)
{
  createSimpleDB();
  dbTrackGrid* tracks = dbTrackGrid::create(db_->getChip()->getBlock(),
                                            db_->getTech()->findLayer("L1"));
  tracks->addGridPatternX(9, 4, 36);
  tracks->addGridPatternY(45, 3, 270);

  const std::vector<dbTrackGrid::Pattern> vertical
      = tracks->getGridPatterns(dbTechLayerDir::VERTICAL);
  ASSERT_EQ(vertical.size(), 1u);
  EXPECT_EQ(vertical[0].origin, 9);
  EXPECT_EQ(vertical[0].line_count, 4);
  EXPECT_EQ(vertical[0].step, 36);

  const std::vector<dbTrackGrid::Pattern> horizontal
      = tracks->getGridPatterns(dbTechLayerDir::HORIZONTAL);
  ASSERT_EQ(horizontal.size(), 1u);
  EXPECT_EQ(horizontal[0].origin, 45);
  EXPECT_EQ(horizontal[0].line_count, 3);
  EXPECT_EQ(horizontal[0].step, 270);
}

// hasGridPatternX/Y() match origin, count and step of that direction only.
TEST_F(SimpleDbFixture, test_track_grid_has_pattern)
{
  createSimpleDB();
  dbTrackGrid* tracks = dbTrackGrid::create(db_->getChip()->getBlock(),
                                            db_->getTech()->findLayer("L1"));
  tracks->addGridPatternX(9, 4, 36);

  EXPECT_TRUE(tracks->hasGridPatternX(9, 4, 36));
  EXPECT_FALSE(tracks->hasGridPatternY(9, 4, 36));
  EXPECT_FALSE(tracks->hasGridPatternX(10, 4, 36));
  EXPECT_FALSE(tracks->hasGridPatternX(9, 5, 36));
  EXPECT_FALSE(tracks->hasGridPatternX(9, 4, 37));
}

}  // namespace
}  // namespace odb

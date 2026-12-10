// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025-2025, The OpenROAD Authors

#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "tst/nangate45_fixture.h"
#include "utl/Logger.h"

namespace odb {

using tst::Nangate45Fixture;

TEST_F(Nangate45Fixture, PolygonalFloorplanCreatesBlockagesInNegativeSpace)
{
  // Act
  Polygon area({{0, 0},
                {0, 300000},
                {400000, 300000},
                {400000, 150000},
                {300000, 150000},
                {300000, 0}});

  block_->setDieArea(area);

  // Assert that there is one virtual blockage for this floorplan.
  // There's essentially 1 rectangle cut out of it.
  dbSet<dbBlockage> blockages = block_->getBlockages();
  std::vector<dbBlockage*> virtual_blockages;
  for (dbBlockage* blockage : blockages) {
    if (!blockage->isSystemReserved()) {
      continue;
    }
    virtual_blockages.push_back(blockage);
  }
  EXPECT_EQ(virtual_blockages.size(), 1);
  EXPECT_EQ(virtual_blockages[0]->getBBox()->getDX(), 100000);
  EXPECT_EQ(virtual_blockages[0]->getBBox()->getDY(), 150000);

  // 1 obstruction for each via and metal layer in Nangate 45
  // should be 21 including poly layers.
  dbSet<dbObstruction> obstructions = block_->getObstructions();
  std::vector<dbObstruction*> virtual_obstructions;
  for (dbObstruction* obstruction : obstructions) {
    if (!obstruction->isSystemReserved()) {
      continue;
    }
    virtual_obstructions.push_back(obstruction);
    EXPECT_EQ(obstruction->getBBox()->getDX(), 100000);
    EXPECT_EQ(obstruction->getBBox()->getDY(), 150000);
  }
  EXPECT_EQ(virtual_obstructions.size(), 21);
}

TEST_F(Nangate45Fixture, SettingTheFloorplanTwiceClearsSystemBlockages)
{
  // Act
  Polygon area({{0, 0},
                {0, 300000},
                {400000, 300000},
                {400000, 150000},
                {300000, 150000},
                {300000, 0}});
  block_->setDieArea(area);

  odb::Polygon new_die_area({{0, 0},
                             {0, 300000},
                             {400000, 300000},
                             {400000, 160000},
                             {300000, 160000},
                             {300000, 0}});

  block_->setDieArea(new_die_area);

  // Assert that there is one virtual blockage for this floorplan.
  // There's essentially 1 rectangle cut out of it.
  dbSet<dbBlockage> blockages = block_->getBlockages();
  std::vector<dbBlockage*> virtual_blockages;
  for (dbBlockage* blockage : blockages) {
    if (!blockage->isSystemReserved()) {
      continue;
    }
    virtual_blockages.push_back(blockage);
  }
  EXPECT_EQ(virtual_blockages.size(), 1);
  EXPECT_EQ(virtual_blockages[0]->getBBox()->getDX(), 100000);
  EXPECT_EQ(virtual_blockages[0]->getBBox()->getDY(), 160000);

  // 1 obstruction for each via and metal layer in Nangate 45
  // should be 21 including poly layers.
  dbSet<dbObstruction> obstructions = block_->getObstructions();
  std::vector<dbObstruction*> virtual_obstructions;
  for (dbObstruction* obstruction : obstructions) {
    if (!obstruction->isSystemReserved()) {
      continue;
    }
    virtual_obstructions.push_back(obstruction);
    EXPECT_EQ(obstruction->getBBox()->getDX(), 100000);
    EXPECT_EQ(obstruction->getBBox()->getDY(), 160000);
  }
  EXPECT_EQ(virtual_obstructions.size(), 21);
}

TEST_F(Nangate45Fixture, DeletingSystemBlockagesThrows)
{
  // Arrange
  Polygon area({{0, 0},
                {0, 300000},
                {400000, 300000},
                {400000, 150000},
                {300000, 150000},
                {300000, 0}});

  block_->setDieArea(area);

  // Assert that there is one virtual blockage for this floorplan.
  // There's essentially 1 rectangle cut out of it.
  dbSet<dbBlockage> blockages = block_->getBlockages();
  std::vector<dbBlockage*> virtual_blockages;
  for (dbBlockage* blockage : blockages) {
    if (!blockage->isSystemReserved()) {
      continue;
    }
    virtual_blockages.push_back(blockage);
  }
  EXPECT_EQ(virtual_blockages.size(), 1);

  // Act & Assert
  EXPECT_THROW(
      { dbBlockage::destroy(virtual_blockages[0]); }, std::runtime_error);
}

TEST_F(Nangate45Fixture, DeletingSystemObstructionsThrows)
{
  // Arrange
  Polygon area({{0, 0},
                {0, 300000},
                {400000, 300000},
                {400000, 150000},
                {300000, 150000},
                {300000, 0}});

  block_->setDieArea(area);

  // Assert that there is one virtual blockage for this floorplan.
  // There's essentially 1 rectangle cut out of it.
  dbSet<dbObstruction> obstructions = block_->getObstructions();
  std::vector<dbObstruction*> virtual_obstructions;
  for (dbObstruction* obstruction : obstructions) {
    if (!obstruction->isSystemReserved()) {
      continue;
    }
    virtual_obstructions.push_back(obstruction);
  }
  EXPECT_EQ(virtual_obstructions.size(), 21);

  // Act & Assert
  EXPECT_THROW(
      { dbObstruction::destroy(virtual_obstructions[0]); }, std::runtime_error);
}

TEST_F(Nangate45Fixture, DefinThreeVertexRoutingBlockagePolygon)
{
  const std::string path = testing::TempDir() + "/three_vertex_def.def";
  std::ofstream def(path);
  def << "VERSION 5.8 ;\n"
      << "DIVIDERCHAR \"/\" ;\n"
      << "BUSBITCHARS \"[]\" ;\n"
      << "DESIGN three_vertex_def ;\n"
      << "UNITS DISTANCE MICRONS 2000 ;\n"
      << "DIEAREA ( 0 0 ) ( 20000 20000 ) ;\n"
      << "BLOCKAGES 2 ;\n"
      << " - LAYER metal1\n"
      << "     POLYGON ( 12000 8000 ) ( 18000 2000 ) ( 12000 2000 ) ;\n"
      << " - LAYER metal1\n"
      << "     POLYGON ( 0 0 ) ( 1000 0 ) ( 0 0 ) ;\n"
      << "END BLOCKAGES\n"
      << "END DESIGN\n";
  def.close();

  defin def_reader(db_.get(), &logger_);
  dbChip* def_chip = dbChip::create(db_.get(), lib_->getTech(), "def_chip");
  std::vector<dbLib*> libs{lib_};
  ASSERT_TRUE(def_reader.readChip(libs, path.c_str(), def_chip));

  dbBlock* def_block = def_chip->getBlock();
  ASSERT_NE(def_block, nullptr);

  ASSERT_FALSE(def_block->getObstructions().empty());
  const auto obs_covers = [&def_block](const Point& pt) {
    return std::ranges::any_of(def_block->getObstructions(),
                               [&pt](dbObstruction* obs) {
                                 return obs->getBBox()->getBox().intersects(pt);
                               });
  };
  EXPECT_TRUE(obs_covers(Point(12000, 2000)));
  EXPECT_TRUE(obs_covers(Point(18000, 2000)));
  EXPECT_TRUE(obs_covers(Point(12000, 8000)));
  EXPECT_TRUE(obs_covers(Point(13000, 3000)));
  for (dbObstruction* obs : def_block->getObstructions()) {
    const Rect r = obs->getBBox()->getBox();
    EXPECT_GE(r.xMin(), 12000);
    EXPECT_LE(r.xMax(), 18000);
    EXPECT_GE(r.yMin(), 2000);
    EXPECT_LE(r.yMax(), 8000);
    EXPECT_LE(r.xMax() + r.yMax() - 20000, 70);
  }
}

TEST_F(Nangate45Fixture, ChamferedDieAreaBoundingOverhang)
{
  const Polygon area(
      {{0, 0}, {0, 300000}, {400000, 300000}, {400000, 100000}, {300000, 0}});
  block_->setDieArea(area);

  std::vector<Rect> virtual_rects;
  for (dbBlockage* blockage : block_->getBlockages()) {
    if (blockage->isSystemReserved()) {
      virtual_rects.push_back(blockage->getBBox()->getBox());
    }
  }
  ASSERT_FALSE(virtual_rects.empty());

  const auto covers = [&virtual_rects](const Point& pt) {
    return std::ranges::any_of(
        virtual_rects, [&pt](const Rect& r) { return r.intersects(pt); });
  };
  EXPECT_TRUE(covers(Point(399000, 1000)));
  EXPECT_FALSE(covers(Point(340000, 60000)));

  int max_overhang = 0;
  for (const Rect& r : virtual_rects) {
    max_overhang = std::max(max_overhang, r.yMax() - (r.xMin() - 300000));
  }
  EXPECT_LE(max_overhang, 500);
}

}  // namespace odb

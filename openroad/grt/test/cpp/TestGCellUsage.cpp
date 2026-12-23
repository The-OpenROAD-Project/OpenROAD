// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <vector>

#include "FastRoute.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "stt/SteinerTreeBuilder.h"
#include "tst/db_fixture.h"
#include "utl/ServiceRegistry.h"

namespace grt {
namespace {

// The gcell grid FastRouteCore writes to odb carries an edge's usage plus
// blockage and its capacity; a gcell with more than 255 tracks or wires
// must read back exactly.
class GCellUsageTest : public tst::DbFixture
{
 protected:
  static constexpr int kGrid = 3;
  static constexpr int kNumLayers = 2;
  static constexpr int kCapacity = 400;
  static constexpr int kUsage = 300;

  void SetUp() override
  {
    odb::dbTech* tech = odb::dbTech::create(db_.get(), "tech");
    h_layer_
        = odb::dbTechLayer::create(tech, "M1", odb::dbTechLayerType::ROUTING);
    h_layer_->setDirection(odb::dbTechLayerDir::HORIZONTAL);
    v_layer_
        = odb::dbTechLayer::create(tech, "M2", odb::dbTechLayerType::ROUTING);
    v_layer_->setDirection(odb::dbTechLayerDir::VERTICAL);
    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech);
    block_ = odb::dbBlock::create(chip, "top");

    fastroute_ = std::make_unique<FastRouteCore>(
        db_.get(), &logger_, &registry_, &stt_builder_, /*sta=*/nullptr);
    fastroute_->setLowerLeft(0, 0);
    fastroute_->setTileSize(100);
    fastroute_->setGridsAndLayers(kGrid, kGrid, kNumLayers);
    fastroute_->addLayerDirection(0, odb::dbTechLayerDir::HORIZONTAL);
    fastroute_->addLayerDirection(1, odb::dbTechLayerDir::VERTICAL);
    fastroute_->initEdges();
    for (int y = 0; y < kGrid; y++) {
      for (int x = 0; x < kGrid - 1; x++) {
        fastroute_->setEdgeCapacity(x, y, x + 1, y, 1, kCapacity);
      }
    }
    for (int y = 0; y < kGrid - 1; y++) {
      for (int x = 0; x < kGrid; x++) {
        fastroute_->setEdgeCapacity(x, y, x, y + 1, 2, kCapacity);
      }
    }
  }

  odb::dbGCellGrid* grid() const { return block_->getGCellGrid(); }

  odb::dbTechLayer* h_layer_ = nullptr;
  odb::dbTechLayer* v_layer_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  utl::ServiceRegistry registry_{&logger_};
  stt::SteinerTreeBuilder stt_builder_{&logger_};
  std::unique_ptr<FastRouteCore> fastroute_;
};

TEST_F(GCellUsageTest, UsageAndCapacityAbove255AreExact)
{
  for (int i = 0; i < kUsage; i++) {
    fastroute_->incrementEdge3DUsage(0, 1, 1, 1, 1);
    fastroute_->incrementEdge3DUsage(1, 0, 1, 1, 2);
  }
  fastroute_->updateDbCongestion(1, kNumLayers);

  ASSERT_NE(grid(), nullptr);
  EXPECT_EQ(grid()->getUsage(h_layer_, 0, 1), kUsage);
  EXPECT_EQ(grid()->getCapacity(h_layer_, 0, 1), kCapacity);
  EXPECT_EQ(grid()->getUsage(v_layer_, 1, 0), kUsage);
  EXPECT_EQ(grid()->getCapacity(v_layer_, 1, 0), kCapacity);
  EXPECT_EQ(grid()->getUsage(h_layer_, 1, 1), 0);
}

TEST_F(GCellUsageTest, IncrementalRefreshAbove255IsExact)
{
  fastroute_->updateDbCongestion(1, kNumLayers);
  for (int i = 0; i < kUsage; i++) {
    fastroute_->incrementEdge3DUsage(1, 2, 2, 2, 1);
  }
  fastroute_->updateDbCongestionTiles(1, kNumLayers, {odb::Point(1, 2)});

  EXPECT_EQ(grid()->getUsage(h_layer_, 1, 2), kUsage);
}

}  // namespace
}  // namespace grt

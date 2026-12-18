// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The first headless sync of the heat maps, in a process of its own: the
// Gui singleton has not synced before.

#include <string>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "tst/nangate45_fixture.h"
#include "utl/Logger.h"
#include "web/core.h"
#include "web/heatMap.h"

namespace web {
namespace {

// One value everywhere, counting the maps it builds.
class CountingHeatMap : public HeatMapDataSource
{
 public:
  CountingHeatMap(utl::Logger* logger, const std::string& name)
      : HeatMapDataSource(logger, name, name)
  {
  }

  int populates = 0;

 protected:
  bool populateMap() override
  {
    ++populates;
    addToMap(getBounds(), 50.0);
    return true;
  }

  void combineMapData(bool /* base_has_value */,
                      double& base,
                      const double new_data,
                      double /* data_area */,
                      double /* intersection_area */,
                      double /* rect_area */) override
  {
    base = new_data;
  }
};

class HeatMapFirstSyncTest : public tst::Nangate45Fixture
{
};

// A map built before the first headless sync, as under a Qt window that has
// since closed, may belong to a design read at the same addresses; the first
// sync builds it anew.
TEST_F(HeatMapFirstSyncTest, AMapBuiltBeforeTheFirstSyncIsBuiltAgain)
{
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  Gui* gui = Gui::get();
  gui->initCommon(getDb(), /*sta=*/nullptr, getLogger());
  CountingHeatMap heat_map(getLogger(), "Earlier");
  // What MainWindow::setBlock does, without the sync.
  heat_map.setChip(chip_);
  heat_map.ensureMap();
  gui->registerHeatMap(&heat_map);
  gui->getHeatMaps();
  heat_map.ensureMap();
  gui->unregisterHeatMap(&heat_map);
  EXPECT_EQ(heat_map.populates, 2) << "the map built before the sync is reused";
}

}  // namespace
}  // namespace web

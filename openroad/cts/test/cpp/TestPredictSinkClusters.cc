// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "CtsOptions.h"
#include "cts/TritonCTS.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "tst/IntegratedFixture.h"
#include "tst/loaded_design.h"
#include "tst/logger_checks.h"

namespace cts {

namespace {

// Sink instance names of each leaf cluster.
using SinkGroups = std::set<std::vector<std::string>>;

// check_buffers.def: 288 placed flops on clk, enough for sink clustering.
class PredictSinkClustersTest : public tst::IntegratedFixture
{
 protected:
  PredictSinkClustersTest()
      : tst::IntegratedFixture(tst::Technology::kNangate45,
                               "_main/openroad/cts/test/")
  {
  }

  void SetUp() override
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), lib_->getTech());
    std::vector<odb::dbLib*> libs{lib_};
    odb::defin reader(db_.get(), &logger_);
    const std::string def = getFilePath(test_root_path_ + "check_buffers.def");
    ASSERT_TRUE(reader.readChip(libs, def.c_str(), chip));
    block_ = chip->getBlock();
    sta_->postReadDef(block_);

    constexpr float kPeriod = 5e-9;
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(db_network_->dbToSta(block_->findBTerm("clk")));
    sta_->makeClock("clk",
                    clk_pins,
                    false,
                    kPeriod,
                    {0, kPeriod / 2},
                    "",
                    sta_->cmdScene()->mode());
    setClockWireCap(2e-10);

    cts_ = std::make_unique<TritonCTS>(
        &logger_, db_.get(), db_network_, sta_.get(), &stt_, &resizer_, &ep_);
    // clock_tree_synthesis -sink_clustering_enable
    cts_->getParms()->setSinkClustering(true);
  }

  SinkGroups predicted()
  {
    SinkGroups groups;
    for (const std::vector<odb::dbITerm*>& cluster :
         cts_->predictSinkClusters({block_->findNet("clk")})) {
      std::vector<std::string> names;
      names.reserve(cluster.size());
      for (odb::dbITerm* sink : cluster) {
        names.push_back(sink->getInst()->getName());
      }
      std::ranges::sort(names);
      groups.insert(names);
    }
    return groups;
  }

  // set_wire_rc -clock
  void setClockWireCap(const double cap)  // farads/meter
  {
    constexpr double kRes = 2.5e5;  // ohms/meter
    ep_.setHWireClkRC(db_->getTech(), sta_->cmdScene(), kRes, cap);
    ep_.setVWireClkRC(db_->getTech(), sta_->cmdScene(), kRes, cap);
  }

  // Flops grouped by the net that clocks them after CTS.
  SinkGroups built()
  {
    cts_->runTritonCts();
    std::map<std::string, std::vector<std::string>> by_net;
    for (odb::dbInst* inst : block_->getInsts()) {
      odb::dbITerm* ck = inst->findITerm("CK");
      if (ck != nullptr && ck->getNet() != nullptr) {
        by_net[ck->getNet()->getName()].push_back(inst->getName());
      }
    }
    SinkGroups groups;
    for (auto& [net, names] : by_net) {
      std::ranges::sort(names);
      groups.insert(names);
    }
    return groups;
  }

  std::unique_ptr<TritonCTS> cts_;
};

// Sizes and diameter given: clusters are bounded by them, not by cap.
TEST_F(PredictSinkClustersTest, MatchesCtsWithSizeAndDiameter)
{
  cts_->setBufferList("CLKBUF_X3");
  cts_->setRootBuffer("CLKBUF_X3");
  cts_->getParms()->setSinkClusteringSize(10);
  cts_->getParms()->setMaxDiameter(60);

  const SinkGroups prediction = predicted();
  ASSERT_GT(prediction.size(), 1);
  EXPECT_EQ(prediction, built());
}

// No size or diameter: clusters are bounded by the sink buffer cap budget.
// Buffers inferred and selected, as clock_tree_synthesis without -buf_list.
TEST_F(PredictSinkClustersTest, MatchesCtsWithCapBudget)
{
  cts_->setBufferList("");

  const SinkGroups prediction = predicted();
  ASSERT_GT(prediction.size(), 1);
  EXPECT_EQ(prediction, built());
}

TEST_F(PredictSinkClustersTest, CoverMatchesCtsWithSizeAndDiameter)
{
  cts_->setBufferList("CLKBUF_X3");
  cts_->setRootBuffer("CLKBUF_X3");
  cts_->getParms()->setSinkClusteringSize(10);
  cts_->getParms()->setMaxDiameter(60);
  const SinkGroups curve = predicted();

  cts_->getParms()->setSinkClusteringMethod(
      CtsOptions::SinkClusteringMethod::COVER);
  const SinkGroups prediction = predicted();
  EXPECT_NE(prediction, curve);
  EXPECT_EQ(prediction, built());
}

TEST_F(PredictSinkClustersTest, CoverMatchesCtsWithCapBudget)
{
  cts_->setBufferList("");
  const SinkGroups curve = predicted();

  cts_->getParms()->setSinkClusteringMethod(
      CtsOptions::SinkClusteringMethod::COVER);
  const SinkGroups prediction = predicted();
  EXPECT_LT(prediction.size(), curve.size());
  EXPECT_EQ(prediction, built());
}

// The cap budget covers the wire to the sinks, not only their pins.
TEST_F(PredictSinkClustersTest, CoverCountsWireCap)
{
  cts_->setBufferList("");
  cts_->getParms()->setSinkClusteringMethod(
      CtsOptions::SinkClusteringMethod::COVER);
  const size_t num_clusters = predicted().size();

  setClockWireCap(4e-10);
  EXPECT_GT(predicted().size(), num_clusters);
}

// The cover takes distances as they are, also where the sinks spread more in
// one direction than in the other.
TEST_F(PredictSinkClustersTest, CoverKeepsDiameterInNarrowRegion)
{
  for (odb::dbInst* inst : block_->getInsts()) {
    const odb::Point location = inst->getLocation();
    inst->setLocation(location.getX(), location.getY() / 8);
  }
  cts_->setBufferList("CLKBUF_X3");
  cts_->setRootBuffer("CLKBUF_X3");
  cts_->getParms()->setSinkClusteringSize(30);
  constexpr int kMaxDiameter = 20;  // um
  cts_->getParms()->setMaxDiameter(kMaxDiameter);

  cts_->getParms()->setSinkClusteringMethod(
      CtsOptions::SinkClusteringMethod::COVER);

  for (const std::vector<odb::dbITerm*>& cluster :
       cts_->predictSinkClusters({block_->findNet("clk")})) {
    std::vector<odb::Point> pins;
    pins.reserve(cluster.size());
    for (const odb::dbITerm* sink : cluster) {
      int x = 0;
      int y = 0;
      ASSERT_TRUE(sink->getAvgXY(&x, &y));
      pins.emplace_back(x, y);
    }
    for (const odb::Point& from : pins) {
      for (const odb::Point& to : pins) {
        EXPECT_LE(odb::Point::manhattanDistance(from, to),
                  block_->micronsToDbu(kMaxDiameter));
      }
    }
  }
}

TEST_F(PredictSinkClustersTest, SetsSinkClusteringMethodByName)
{
  CtsOptions* options = cts_->getParms();
  EXPECT_EQ(options->getSinkClusteringMethodName(), "curve");
  for (const std::string name : {"cover", "curve"}) {
    options->setSinkClusteringMethod(name);
    EXPECT_EQ(options->getSinkClusteringMethodName(), name);
  }
  EXPECT_LOGGER_ERROR(options->setSinkClusteringMethod("unknown"), "CTS-0234");
}

}  // namespace

}  // namespace cts

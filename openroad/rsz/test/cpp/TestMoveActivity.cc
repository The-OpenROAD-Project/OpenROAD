// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// Resizer moves keep the user/SAIF/VCD activity of the pins they replace.

#include <optional>

#include "BufferToInvertersCandidate.hh"
#include "CloneCandidate.hh"
#include "OptimizerTypes.hh"
#include "TestResizerMtFixture.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PowerClass.hh"

namespace rsz {
namespace {

class TestMoveActivity : public TestResizerMt
{
 protected:
  void SetUp() override
  {
    TestResizerMt::SetUp();
    int x = 1000;
    for (odb::dbInst* inst : block_->getInsts()) {
      inst->setLocation(x, 1000);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      x += 2000;
    }
    ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
    ep_.estimateWireParasitics();
    resizer_.runRepairSetupPreamble();
    resizer_.updateParasiticsAndTiming();
  }

  // Activity of the single driver of the net that load_name is on.
  std::optional<sta::PwrActivity> driverActivity(const char* load_name)
  {
    sta::Network* network = sta_->network();
    sta::PinSet* drivers
        = network->drivers(network->net(db_network_->findPin(load_name)));
    if (drivers == nullptr || drivers->size() != 1) {
      ADD_FAILURE() << "expected one driver for " << load_name;
      return std::nullopt;
    }
    return sta_->userActivity(*drivers->begin());
  }
};

}  // namespace

TEST_F(TestMoveActivity, BufferToInvertersCarriesBufferOutputActivity)
{
  const Target target = makeTarget("path_out", "path_pre1", "Z");
  sta_->setUserActivity(
      db_network_->findPin("path_pre1/Z"),
      sta::PwrActivity(1.5e8f, 0.25f, sta::PwrActivityOrigin::saif));

  BufferToInvertersCandidate candidate(
      resizer_,
      target,
      db_network_->dbToSta(block_->findInst("path_pre1")),
      sta_->network()->findLibertyCell("INV_X1"));
  ASSERT_TRUE(candidate.apply().accepted);

  // The second inverter drives the buffer's old output net with the same
  // signal, so it takes over the buffer output's activity.
  const std::optional<sta::PwrActivity> activity
      = driverActivity("path_target/A1");
  ASSERT_TRUE(activity.has_value());
  EXPECT_EQ(activity->origin(), sta::PwrActivityOrigin::saif);
  EXPECT_FLOAT_EQ(activity->density(), 1.5e8f);
  EXPECT_FLOAT_EQ(activity->duty(), 0.25f);
}

TEST_F(TestMoveActivity, CloneCopiesDriverActivity)
{
  const Target target = makeTarget("out0", "target", "Z");
  sta::Pin* drvr_pin = db_network_->findPin("target/Z");
  sta_->setUserActivity(
      drvr_pin, sta::PwrActivity(2.0e8f, 0.40f, sta::PwrActivityOrigin::saif));

  sta::LibertyCell* buf_cell = sta_->network()->findLibertyCell("BUF_X1");
  CloneCandidate candidate(
      resizer_,
      target,
      drvr_pin,
      db_network_->dbToSta(block_->findInst("target")),
      db_network_->topInstance(),
      buf_cell,
      buf_cell,
      odb::Point(7000, 1000),
      {db_network_->findPin("load1/A"), db_network_->findPin("load2/A")});
  ASSERT_TRUE(candidate.apply().accepted);

  // The clone computes the same signal as the original driver.
  const std::optional<sta::PwrActivity> activity = driverActivity("load1/A");
  ASSERT_TRUE(activity.has_value());
  EXPECT_EQ(activity->origin(), sta::PwrActivityOrigin::saif);
  EXPECT_FLOAT_EQ(activity->density(), 2.0e8f);
  EXPECT_FLOAT_EQ(activity->duty(), 0.40f);
}

}  // namespace rsz

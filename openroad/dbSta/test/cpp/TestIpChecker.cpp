// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "db_sta/IpChecker.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/db_fixture.h"
#include "tst/logger_checks.h"
#include "tst/physical_builder.h"

namespace sta {
namespace {

using tst::DbFixture;

TEST_F(DbFixture, TopLayerPowerPinAccess)
{
  auto* tech = tst::makeTech(getDb());
  const auto layers = tst::makeLayerStack(tech, 2);
  auto* lib = tst::makeLib(getDb(), tech);
  const tst::PinSpec vdd{
      .name = "VDD",
      .io_type = odb::dbIoType::INOUT,
      .layer = layers.metal(2),
      .rect = {1000, 1000, 1200, 1200},
      .sig_type = odb::dbSigType::POWER,
  };
  auto* master = tst::makeMaster(
      lib, "macro", 4000, 4000, {vdd}, odb::dbMasterType::BLOCK);
  IpChecker checker(getDb(), nullptr, getLogger());
  const odb::Rect obstruction(900, 900, 1300, 1300);

  // All M2 edges are blocked, but VDD is still accessible from M1.
  odb::dbBox::create(master, layers.metal(2), obstruction);
  EXPECT_TRUE(checker.checkMaster("macro"));

  odb::dbBox::create(master, layers.metal(1), obstruction);
  EXPECT_LOGGER_ERROR(checker.checkMaster("macro"), "CHK-0003");
  EXPECT_EQ(checker.getWarningCount(), 1);

  // The same pin becomes accessible from above once M3 exists.
  auto* cut = tst::addCutLayer(tech, "V2");
  auto* m3 = tst::addRoutingLayer(tech, "M3");
  tst::addVia(tech, "VIA23", layers.metal(2), cut, m3);
  EXPECT_TRUE(checker.checkMaster("macro"));
}

}  // namespace
}  // namespace sta

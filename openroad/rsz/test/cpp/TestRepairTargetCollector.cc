// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

// RepairTargetCollector endpoint scans and chunked target collection.

#include <cstddef>
#include <functional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "OptimizerTypes.hh"
#include "RepairTargetCollector.hh"
#include "TestResizerMtFixture.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "utl/ThreadPool.h"
#include "utl/scope.h"

namespace rsz {

TEST_F(TestResizerMt, CollectorEndpointScanMatchesStaSlack)
{
  resizer_.runRepairSetupPreamble();
  RepairTargetCollector collector(&resizer_);

  // A one-second margin makes every constrained endpoint a violator.
  collector.init(1.0f);
  const sta::MinMax* max = resizer_.maxAnalysisMode();
  size_t violating = 0;
  for (sta::Vertex* endpoint : sta_->endpoints()) {
    const sta::Slack expected = sta_->slack(endpoint, max);
    EXPECT_FLOAT_EQ(ResizerTestPeer::endpointPathSlack(collector, endpoint),
                    expected);
    if (sta::fuzzyLess(expected, 1.0f)) {
      ++violating;
    }
  }

  const std::vector<std::pair<const sta::Pin*, sta::Slack>>& violators
      = collector.getViolatingEndpoints();
  EXPECT_GT(violators.size(), 0u);
  EXPECT_EQ(violators.size(), violating);
  for (size_t index = 1; index < violators.size(); ++index) {
    EXPECT_LE(violators[index - 1].second, violators[index].second);
  }
}

TEST_F(TestResizerMt, CollectorParallelScanMatchesSerialScan)
{
  resizer_.runRepairSetupPreamble();
  RepairTargetCollector serial(&resizer_);
  serial.init(1.0f);
  ASSERT_EQ(ResizerTestPeer::scanThreadPool(serial), nullptr);

  // Force the worker path on the small test design.
  utl::ThreadPool scan_pool(3);
  RepairTargetCollector parallel(&resizer_);
  parallel.setScanThreadPool(&scan_pool, 0);
  parallel.init(1.0f);

  ASSERT_NE(ResizerTestPeer::scanThreadPool(parallel), nullptr);
  ASSERT_EQ(parallel.getViolatingEndpoints().size(),
            serial.getViolatingEndpoints().size());
  for (size_t index = 0; index < serial.getViolatingEndpoints().size();
       ++index) {
    EXPECT_EQ(parallel.getViolatingEndpoints()[index].first,
              serial.getViolatingEndpoints()[index].first);
    EXPECT_FLOAT_EQ(parallel.getViolatingEndpoints()[index].second,
                    serial.getViolatingEndpoints()[index].second);
  }
}

TEST_F(TestResizerMt, CollectorParallelCritPathLoadPinsMatchSerialScan)
{
  resizer_.runRepairSetupPreamble();
  RepairTargetCollector serial(&resizer_);
  serial.setRecordCritPathLoadPins(true);
  serial.init(1.0f);
  ASSERT_FALSE(serial.critPathLoadPins().empty());

  utl::ThreadPool scan_pool(3);
  RepairTargetCollector parallel(&resizer_);
  parallel.setRecordCritPathLoadPins(true);
  parallel.setScanThreadPool(&scan_pool, 0);
  parallel.init(1.0f);

  EXPECT_EQ(parallel.critPathLoadPins(), serial.critPathLoadPins());
}

TEST_F(TestResizerMt, CollectorParallelCritPathLoadPinsEmptyViolators)
{
  resizer_.runRepairSetupPreamble();
  utl::ThreadPool scan_pool(3);
  RepairTargetCollector collector(&resizer_);
  collector.setRecordCritPathLoadPins(true);
  collector.setScanThreadPool(&scan_pool, 0);
  collector.init(-1e9f);

  EXPECT_TRUE(collector.getViolatingEndpoints().empty());
  EXPECT_TRUE(collector.critPathLoadPins().empty());
}

TEST_F(TestResizerMt, CollectorChunkedCritPathTargetsMatchFullCollection)
{
  resizer_.runRepairSetupPreamble();
  RepairTargetCollector collector(&resizer_);
  collector.init(1.0f);
  const std::function<bool(sta::Pin*)> valid = [this](sta::Pin* pin) {
    return resizer_.isEditableLogicStdCell(resizer_.network()->instance(pin));
  };
  const size_t endpoint_count = collector.getViolatingEndpoints().size();
  std::unordered_set<sta::Pin*> full_visited;
  const std::vector<Target> full = collector.collectCritPathDriverPinTargets(
      valid, 0, endpoint_count, full_visited);
  ASSERT_FALSE(full.empty());

  // Single-endpoint chunks with one shared visited set reproduce the full
  // collection, including the cross-endpoint driver dedup.
  std::vector<Target> chunked;
  std::unordered_set<sta::Pin*> visited;
  for (size_t begin = 0; begin < endpoint_count; ++begin) {
    for (Target& target : collector.collectCritPathDriverPinTargets(
             valid, begin, begin + 1, visited)) {
      chunked.push_back(std::move(target));
    }
  }

  ASSERT_EQ(chunked.size(), full.size());
  for (size_t index = 0; index < full.size(); ++index) {
    EXPECT_EQ(chunked[index].driver_pin, full[index].driver_pin);
    EXPECT_EQ(chunked[index].violated_endpoint_pin,
              full[index].violated_endpoint_pin);
    EXPECT_FLOAT_EQ(chunked[index].slack, full[index].slack);
  }

  EXPECT_TRUE(collector
                  .collectCritPathDriverPinTargets(
                      valid, endpoint_count, endpoint_count + 1, visited)
                  .empty());
}

TEST_F(TestResizerMtSequential, CollectorPathGroupParallelScanMatchesSerialScan)
{
  prepareFlipFlop("DFF_X1");
  ASSERT_FALSE(HasFatalFailure());

  odb::dbMaster* dff_master = db_->findMaster("DFF_X1");
  odb::dbMaster* buf_master = db_->findMaster("BUF_X1");
  ASSERT_NE(dff_master, nullptr);
  ASSERT_NE(buf_master, nullptr);

  odb::dbInst* mid = odb::dbInst::create(block_, buf_master, "rg_mid");
  odb::dbInst* cap = odb::dbInst::create(block_, dff_master, "dq_cap");
  odb::dbNet* mid_out = odb::dbNet::create(block_, "rg_mid_out");
  odb::dbNet* cap_q = odb::dbNet::create(block_, "dq_cap_q");
  mid->findITerm("A")->connect(block_->findNet("dq_q"));
  mid->findITerm("Z")->connect(mid_out);
  cap->findITerm("D")->connect(mid_out);
  cap->findITerm("CK")->connect(block_->findNet("dq_clock"));
  cap->findITerm("Q")->connect(cap_q);
  mid->setLocation(12000, 1000);
  mid->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  cap->setLocation(14000, 1000);
  cap->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  ep_.estimateWireParasitics();
  resizer_.runRepairSetupPreamble();
  ASSERT_EQ(resizer_.resolvePathGroup("reg2reg"), "reg2reg");

  utl::SetAndRestore<std::string> group_guard(
      ResizerTestPeer::pathGroup(resizer_), "reg2reg");

  RepairTargetCollector serial(&resizer_);
  serial.setRecordCritPathLoadPins(true);
  serial.init(1.0f);
  ASSERT_FALSE(serial.getViolatingEndpoints().empty());
  ASSERT_FALSE(serial.critPathLoadPins().empty());

  utl::ThreadPool scan_pool(3);
  RepairTargetCollector parallel(&resizer_);
  parallel.setRecordCritPathLoadPins(true);
  parallel.setScanThreadPool(&scan_pool, 0);
  parallel.init(1.0f);

  ASSERT_EQ(parallel.getViolatingEndpoints().size(),
            serial.getViolatingEndpoints().size());
  for (size_t i = 0; i < serial.getViolatingEndpoints().size(); ++i) {
    EXPECT_EQ(parallel.getViolatingEndpoints()[i].first,
              serial.getViolatingEndpoints()[i].first);
    EXPECT_FLOAT_EQ(parallel.getViolatingEndpoints()[i].second,
                    serial.getViolatingEndpoints()[i].second);
  }
  EXPECT_EQ(parallel.critPathLoadPins(), serial.critPathLoadPins());
  EXPECT_TRUE(
      parallel.critPathLoadPins().contains(db_network_->findPin("dq_cap/D")));
  EXPECT_FALSE(
      parallel.critPathLoadPins().contains(db_network_->findPin("path_out")));

  // Target collection uses the collected group paths without failing or
  // diverging from serial collection.
  const std::function<bool(sta::Pin*)> valid_pin = [this](sta::Pin* pin) {
    return resizer_.isEditableLogicStdCell(resizer_.network()->instance(pin));
  };
  const std::function<bool(sta::Instance*)> valid_cell
      = [this](sta::Instance* inst) {
          return resizer_.isEditableLogicStdCell(inst);
        };
  std::unordered_set<sta::Pin*> serial_visited;
  std::unordered_set<sta::Pin*> parallel_visited;
  const std::vector<Target> serial_targets
      = serial.collectCritPathDriverPinTargets(
          valid_pin, 0, serial.getViolatingEndpoints().size(), serial_visited);
  const std::vector<Target> parallel_targets
      = parallel.collectCritPathDriverPinTargets(
          valid_pin,
          0,
          parallel.getViolatingEndpoints().size(),
          parallel_visited);
  ASSERT_FALSE(parallel_targets.empty());
  EXPECT_EQ(parallel_targets.size(), serial_targets.size());
  EXPECT_EQ(parallel
                .collectCaptureCellTargets(
                    valid_cell, parallel.getViolatingEndpoints().size())
                .size(),
            serial
                .collectCaptureCellTargets(
                    valid_cell, serial.getViolatingEndpoints().size())
                .size());

  // worstAndTotalNegativeSlack must agree with worstSlack + totalNegativeSlack
  // on both the violation-free fallback path and the violating path.
  auto check_qor = [&](const bool expect_violating) {
    sta::Slack wns_sep = 0.0f;
    sta::Vertex* worst_sep = nullptr;
    parallel.worstSlack(wns_sep, worst_sep);
    const sta::Slack tns_sep = parallel.totalNegativeSlack();
    sta::Slack wns_comb = 0.0f;
    sta::Vertex* worst_comb = nullptr;
    sta::Slack tns_comb = 0.0f;
    parallel.worstAndTotalNegativeSlack(wns_comb, worst_comb, tns_comb);
    EXPECT_NE(worst_comb, nullptr);
    if (worst_comb != nullptr) {
      EXPECT_EQ(worst_comb->pin(), db_network_->findPin("dq_cap/D"));
    }
    EXPECT_FLOAT_EQ(wns_comb, wns_sep);
    EXPECT_EQ(worst_comb, worst_sep);
    EXPECT_FLOAT_EQ(tns_comb, tns_sep);
    if (expect_violating) {
      EXPECT_LT(wns_comb, 0.0f);
      EXPECT_LT(tns_comb, 0.0f);
    } else {
      EXPECT_GT(wns_comb, 0.0f);
      EXPECT_FLOAT_EQ(tns_comb, 0.0f);
    }
    return wns_comb;
  };
  const sta::Slack clean_wns = check_qor(/*expect_violating=*/false);

  sta::Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta_->setClockUncertainty(
      clk, sta::MinMaxAll::max(), sta::delayAsFloat(clean_wns) + 0.1e-9f);
  sta_->updateTiming(true);
  check_qor(/*expect_violating=*/true);
}

}  // namespace rsz

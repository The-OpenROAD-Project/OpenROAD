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
#include "RepairSetupContext.hh"
#include "RepairTargetCollector.hh"
#include "SetupLegacyPolicy.hh"
#include "SetupParallelEvalPolicy.hh"
#include "TestResizerMtFixture.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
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

TEST_F(TestResizerMt, CollectorTotalSetupDeficitCountsMarginBand)
{
  resizer_.runRepairSetupPreamble();
  sta_->updateTiming(true);

  const sta::MinMax* max = resizer_.maxAnalysisMode();
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  auto ns = [&](const float value) {
    return sta_->units()->timeUnit()->userToSta(value);
  };
  struct OutputEndpoint
  {
    sta::Pin* pin;
    sta::Vertex* vertex;
    float base_slack;
  };
  std::vector<OutputEndpoint> outputs;
  for (const char* name : {"out0", "out1", "out2", "path_out"}) {
    sta::Pin* pin = db_network_->findPin(name);
    ASSERT_NE(pin, nullptr) << name;
    sta::Vertex* vertex = sta_->graph()->pinLoadVertex(pin);
    ASSERT_NE(vertex, nullptr) << name;
    outputs.push_back(
        {.pin = pin,
         .vertex = vertex,
         .base_slack = sta::delayAsFloat(sta_->slack(vertex, max))});
  }
  auto set_slack = [&](OutputEndpoint& out, const float slack) {
    sta_->setOutputDelay(out.pin,
                         sta::RiseFallBoth::riseFall(),
                         clk,
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::all(),
                         /*add=*/false,
                         out.base_slack - slack,
                         sdc);
  };

  const float margin = ns(0.05f);
  set_slack(outputs[0], ns(0.10f));
  set_slack(outputs[1], ns(0.20f));
  set_slack(outputs[2], ns(0.30f));
  set_slack(outputs[3], ns(0.15f));
  sta_->updateTiming(true);
  RepairTargetCollector collector(&resizer_);
  collector.init(margin);
  EXPECT_FLOAT_EQ(sta::delayAsFloat(collector.totalSetupDeficit(margin)), 0.0f);

  // out0 is above the margin, out1 and path_out have raw violations, and out2
  // still has positive raw slack but sits below the margin.
  set_slack(outputs[0], ns(0.10f));
  set_slack(outputs[1], ns(-0.05f));
  set_slack(outputs[2], ns(0.02f));
  set_slack(outputs[3], ns(-0.20f));
  sta_->updateTiming(true);
  collector.init(margin);

  float expected_deficit = 0.0f;
  bool counted_positive_slack = false;
  for (sta::Vertex* endpoint : sta_->endpoints()) {
    const float slack = sta::delayAsFloat(
        ResizerTestPeer::endpointPathSlack(collector, endpoint));
    if (sta::fuzzyLess(slack, margin)) {
      expected_deficit += slack - margin;
      counted_positive_slack = counted_positive_slack || slack > 0.0f;
    }
  }
  ASSERT_TRUE(counted_positive_slack);

  const float deficit = sta::delayAsFloat(collector.totalSetupDeficit(margin));
  EXPECT_NEAR(deficit, expected_deficit, 1e-14f);
  const float raw_tns = sta::delayAsFloat(collector.totalNegativeSlack());
  EXPECT_LT(deficit, raw_tns);
  EXPECT_FLOAT_EQ(sta::delayAsFloat(collector.totalSetupDeficit(0.0f)),
                  raw_tns);
  EXPECT_FLOAT_EQ(sta::delayAsFloat(collector.totalSetupDeficit(-margin)),
                  raw_tns);

  utl::ThreadPool scan_pool(3);
  RepairTargetCollector parallel(&resizer_);
  parallel.setScanThreadPool(&scan_pool, 0);
  parallel.init(margin);
  EXPECT_NEAR(
      sta::delayAsFloat(parallel.totalSetupDeficit(margin)), deficit, 1e-14f);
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

namespace {

// Make in2reg strictly worse than reg2reg at all four capture flops so
// vertexWorstSlackPath() picks in2reg while reg2reg must pick the flop path.
void buildReg2RegShadowedByIn2Reg(odb::dbBlock* block,
                                  odb::dbLib* lib,
                                  sta::dbSta* sta,
                                  sta::dbNetwork* db_network,
                                  int* out_ff_count)
{
  odb::dbMaster* dff = lib->findMaster("DFF_X1");
  odb::dbMaster* buf = lib->findMaster("BUF_X1");
  odb::dbMaster* nand = lib->findMaster("NAND2_X1");
  ASSERT_NE(dff, nullptr);
  ASSERT_NE(buf, nullptr);
  ASSERT_NE(nand, nullptr);

  odb::dbNet* clk_net = block->findNet("clk");
  odb::dbNet* in_net = block->findNet("in");
  ASSERT_NE(clk_net, nullptr);
  ASSERT_NE(in_net, nullptr);

  odb::dbInst* launch = odb::dbInst::create(block, dff, "pg_launch_ff");
  odb::dbNet* launch_q = odb::dbNet::create(block, "pg_launch_q");
  launch->findITerm("CK")->connect(clk_net);
  launch->findITerm("D")->connect(in_net);
  launch->findITerm("Q")->connect(launch_q);

  constexpr int kCapCount = 4;
  *out_ff_count = kCapCount;
  for (int i = 0; i < kCapCount; ++i) {
    const std::string suffix = std::to_string(i);
    odb::dbInst* reg_buf
        = odb::dbInst::create(block, buf, ("pg_reg_buf_" + suffix).c_str());
    odb::dbInst* pi_buf
        = odb::dbInst::create(block, buf, ("pg_pi_buf_" + suffix).c_str());
    odb::dbInst* merge
        = odb::dbInst::create(block, nand, ("pg_merge_" + suffix).c_str());
    odb::dbInst* cap
        = odb::dbInst::create(block, dff, ("pg_cap_ff_" + suffix).c_str());
    odb::dbNet* reg_n
        = odb::dbNet::create(block, ("pg_reg_n_" + suffix).c_str());
    odb::dbNet* pi_n = odb::dbNet::create(block, ("pg_pi_n_" + suffix).c_str());
    odb::dbNet* d_n = odb::dbNet::create(block, ("pg_d_n_" + suffix).c_str());
    odb::dbNet* q_n = odb::dbNet::create(block, ("pg_q_n_" + suffix).c_str());

    reg_buf->findITerm("A")->connect(launch_q);
    reg_buf->findITerm("Z")->connect(reg_n);
    pi_buf->findITerm("A")->connect(in_net);
    pi_buf->findITerm("Z")->connect(pi_n);
    merge->findITerm("A1")->connect(reg_n);
    merge->findITerm("A2")->connect(pi_n);
    merge->findITerm("ZN")->connect(d_n);
    cap->findITerm("CK")->connect(clk_net);
    cap->findITerm("D")->connect(d_n);
    cap->findITerm("Q")->connect(q_n);
  }

  sta::Sdc* sdc = sta->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta->setInputDelay(db_network->findPin("in"),
                     sta::RiseFallBoth::riseFall(),
                     clk,
                     sta::RiseFall::rise(),
                     nullptr,
                     false,
                     false,
                     sta::MinMaxAll::all(),
                     false,
                     0.50e-9f,
                     sdc);
  sta->updateTiming(true);
}

}  // namespace

TEST_F(TestResizerMt, CollectorPathGroupParallelCritPathMatchesSerial)
{
  int cap_count = 0;
  buildReg2RegShadowedByIn2Reg(
      block_, lib_, sta_.get(), db_network_, &cap_count);
  ASSERT_FALSE(HasFatalFailure());
  resizer_.runRepairSetupPreamble();
  ASSERT_EQ(resizer_.resolvePathGroup("reg2reg"), "reg2reg");
  sta_->updateTiming(true);
  const utl::SetAndRestore<std::string> group_guard(
      ResizerTestPeer::pathGroup(resizer_), "reg2reg");

  // A wide margin makes all four reg2reg endpoints violate while the 500 ps
  // input delay on `in` keeps in2reg strictly worse.
  constexpr float kMargin = 1.0f;
  RepairTargetCollector serial(&resizer_);
  serial.setRecordCritPathLoadPins(true);
  serial.setCacheGroupWorstPaths(true);
  serial.init(kMargin);

  ASSERT_EQ(serial.getViolatingEndpoints().size(),
            static_cast<size_t>(cap_count));
  ASSERT_EQ(ResizerTestPeer::groupWorstPathCount(serial),
            static_cast<size_t>(cap_count));

  float expected_deficit = 0.0f;
  for (const auto& [endpoint_pin, slack] : serial.getViolatingEndpoints()) {
    if (sta::fuzzyLess(slack, kMargin)) {
      expected_deficit += sta::delayAsFloat(slack) - kMargin;
    }
  }
  const float serial_deficit
      = sta::delayAsFloat(serial.totalSetupDeficit(kMargin));
  EXPECT_NEAR(serial_deficit, expected_deficit, 1e-5f);

  const sta::MinMax* max = resizer_.maxAnalysisMode();
  for (int i = 0; i < cap_count; ++i) {
    const std::string suffix = std::to_string(i);
    sta::Vertex* cap_d
        = findEndpointVertex(("pg_cap_ff_" + suffix + "/D").c_str());
    ASSERT_NE(cap_d, nullptr);
    sta::Path* group_path = serial.findWorstSlackPath(cap_d);
    sta::Path* overall_path = sta_->vertexWorstSlackPath(cap_d, max);
    ASSERT_NE(group_path, nullptr);
    ASSERT_NE(overall_path, nullptr);
    EXPECT_NE(group_path, overall_path);
    EXPECT_TRUE(serial.critPathLoadPins().contains(
        db_network_->findPin("pg_reg_buf_" + suffix + "/A")));
    EXPECT_FALSE(serial.critPathLoadPins().contains(
        db_network_->findPin("pg_pi_buf_" + suffix + "/A")));
  }

  for (const int threads : {1, 3, 5, 7, 8, 16}) {
    utl::ThreadPool scan_pool(threads);
    for (int repeat = 0; repeat < 2; ++repeat) {
      RepairTargetCollector parallel(&resizer_);
      parallel.setRecordCritPathLoadPins(true);
      parallel.setCacheGroupWorstPaths(true);
      parallel.setScanThreadPool(&scan_pool, 0);
      parallel.init(kMargin);
      EXPECT_EQ(parallel.critPathLoadPins(), serial.critPathLoadPins())
          << "threads=" << threads << " repeat=" << repeat;
      EXPECT_EQ(parallel.getViolatingEndpoints().size(),
                serial.getViolatingEndpoints().size());
      EXPECT_NEAR(sta::delayAsFloat(parallel.totalSetupDeficit(kMargin)),
                  serial_deficit,
                  1e-5f);
    }
  }

  utl::ThreadPool scan_pool(3);
  RepairTargetCollector empty(&resizer_);
  empty.setRecordCritPathLoadPins(true);
  empty.setCacheGroupWorstPaths(true);
  empty.setScanThreadPool(&scan_pool, 0);
  empty.init(-1e9f);
  EXPECT_TRUE(empty.getViolatingEndpoints().empty());
  EXPECT_TRUE(empty.critPathLoadPins().empty());
  EXPECT_EQ(ResizerTestPeer::groupWorstPathCount(empty), 0u);
}

TEST_F(TestResizerMt, CollectorPathGroupTargetCacheClearAndFallback)
{
  int cap_count = 0;
  buildReg2RegShadowedByIn2Reg(
      block_, lib_, sta_.get(), db_network_, &cap_count);
  ASSERT_FALSE(HasFatalFailure());
  resizer_.runRepairSetupPreamble();
  ASSERT_EQ(resizer_.resolvePathGroup("reg2reg"), "reg2reg");
  sta_->updateTiming(true);

  constexpr float kMargin = 1.0f;
  RepairTargetCollector collector(&resizer_);
  collector.setCacheGroupWorstPaths(true);
  {
    const utl::SetAndRestore<std::string> group_guard(
        ResizerTestPeer::pathGroup(resizer_), "reg2reg");
    collector.init(kMargin);
    ASSERT_EQ(ResizerTestPeer::groupWorstPathCount(collector),
              static_cast<size_t>(cap_count));

    // Another grouped scan creates and destroys temporary PathEnd objects, but
    // cached Path pointers refer to paths owned by the timing graph and must
    // stay valid and match a fresh query.
    EXPECT_LE(collector.totalNegativeSlack(), 0.0f);

    const std::function<bool(sta::Pin*)> valid = [this](sta::Pin* pin) {
      return resizer_.isEditableLogicStdCell(resizer_.network()->instance(pin));
    };
    std::unordered_set<sta::Pin*> cached_visited;
    const std::vector<Target> cached
        = collector.collectCritPathDriverPinTargets(
            valid, 0, collector.getViolatingEndpoints().size(), cached_visited);
    EXPECT_TRUE(
        cached_visited.contains(db_network_->findPin("pg_reg_buf_0/Z")));
    EXPECT_FALSE(
        cached_visited.contains(db_network_->findPin("pg_pi_buf_0/Z")));

    const std::function<bool(sta::Instance*)> all_cells
        = [](sta::Instance*) { return true; };
    const std::vector<Target> cached_cap = collector.collectCaptureCellTargets(
        all_cells, collector.getViolatingEndpoints().size());
    EXPECT_EQ(cached_cap.size(), static_cast<size_t>(cap_count));

    collector.clearGroupWorstPaths();
    EXPECT_EQ(ResizerTestPeer::groupWorstPathCount(collector), 0u);

    std::unordered_set<sta::Pin*> fallback_visited;
    const std::vector<Target> fallback
        = collector.collectCritPathDriverPinTargets(
            valid,
            0,
            collector.getViolatingEndpoints().size(),
            fallback_visited);
    ASSERT_EQ(fallback.size(), cached.size());
    for (size_t i = 0; i < cached.size(); ++i) {
      EXPECT_EQ(fallback[i].driver_pin, cached[i].driver_pin);
      EXPECT_EQ(fallback[i].endpoint_path, cached[i].endpoint_path);
      EXPECT_FLOAT_EQ(fallback[i].slack, cached[i].slack);
    }

    const std::vector<Target> fallback_cap
        = collector.collectCaptureCellTargets(
            all_cells, collector.getViolatingEndpoints().size());
    ASSERT_EQ(fallback_cap.size(), cached_cap.size());
    for (size_t i = 0; i < cached_cap.size(); ++i) {
      EXPECT_EQ(fallback_cap[i].endpoint_pin, cached_cap[i].endpoint_pin);
      EXPECT_EQ(fallback_cap[i].endpoint_path, cached_cap[i].endpoint_path);
    }

    collector.init(kMargin);
    ASSERT_EQ(ResizerTestPeer::groupWorstPathCount(collector),
              static_cast<size_t>(cap_count));
  }

  // Switching back to unrestricted mode must clear the cached path group
  // entries.
  collector.init(kMargin);
  EXPECT_EQ(ResizerTestPeer::groupWorstPathCount(collector), 0u);
}

TEST_F(TestResizerMt, SetupParallelEvalPolicyClearsGroupWorstPaths)
{
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  int cap_count = 0;
  buildReg2RegShadowedByIn2Reg(
      block_, lib_, sta_.get(), db_network_, &cap_count);
  ASSERT_FALSE(HasFatalFailure());
  resizer_.runRepairSetupPreamble();
  ASSERT_EQ(resizer_.resolvePathGroup("reg2reg"), "reg2reg");
  sta_->updateTiming(true);
  const utl::SetAndRestore<std::string> group_guard(
      ResizerTestPeer::pathGroup(resizer_), "reg2reg");

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.setup_slack_margin = 1.0f;
  SetupParallelEvalPolicy policy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(policy.start());
  EXPECT_EQ(ResizerTestPeer::groupWorstPathCount(
                ResizerTestPeer::targetCollector(policy)),
            static_cast<size_t>(cap_count));
  policy.iterate();
  EXPECT_EQ(ResizerTestPeer::groupWorstPathCount(
                ResizerTestPeer::targetCollector(policy)),
            0u);
  ResizerTestPeer::targetCollector(policy).init(1.0f);
  EXPECT_EQ(ResizerTestPeer::groupWorstPathCount(
                ResizerTestPeer::targetCollector(policy)),
            static_cast<size_t>(cap_count));
  policy.finish();
  EXPECT_EQ(ResizerTestPeer::groupWorstPathCount(
                ResizerTestPeer::targetCollector(policy)),
            0u);
  ResizerTestPeer::targetCollector(policy).init(1.0f);
  EXPECT_EQ(ResizerTestPeer::groupWorstPathCount(
                ResizerTestPeer::targetCollector(policy)),
            0u);
}

TEST_F(TestResizerMt, SetupLegacyPolicyLeavesGroupWorstPathsEmpty)
{
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 1.0e3, 1.0e-10);
  int cap_count = 0;
  buildReg2RegShadowedByIn2Reg(
      block_, lib_, sta_.get(), db_network_, &cap_count);
  ASSERT_FALSE(HasFatalFailure());
  resizer_.runRepairSetupPreamble();
  ASSERT_EQ(resizer_.resolvePathGroup("reg2reg"), "reg2reg");
  sta_->updateTiming(true);
  const utl::SetAndRestore<std::string> group_guard(
      ResizerTestPeer::pathGroup(resizer_), "reg2reg");

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig config;
  config.setup_slack_margin = 1.0f;

  // Default collectors and standalone legacy phases must leave the cache empty,
  // even after SetupParallelEvalPolicy finishes on the same RepairSetupContext.
  setup_context.target_collector.init(config.setup_slack_margin);
  ASSERT_EQ(setup_context.target_collector.getViolatingEndpoints().size(),
            static_cast<size_t>(cap_count));
  EXPECT_EQ(
      ResizerTestPeer::groupWorstPathCount(setup_context.target_collector), 0u);

  SetupParallelEvalPolicy parallel(resizer_, committer, setup_context, config);
  ASSERT_TRUE(parallel.start());
  EXPECT_EQ(
      ResizerTestPeer::groupWorstPathCount(setup_context.target_collector),
      static_cast<size_t>(cap_count));
  parallel.finish();
  EXPECT_EQ(
      ResizerTestPeer::groupWorstPathCount(setup_context.target_collector), 0u);

  SetupLegacyPolicy legacy(resizer_, committer, setup_context, config);
  ASSERT_TRUE(legacy.start());
  EXPECT_EQ(
      ResizerTestPeer::groupWorstPathCount(setup_context.target_collector), 0u);
  legacy.iterate();
  EXPECT_EQ(
      ResizerTestPeer::groupWorstPathCount(setup_context.target_collector), 0u);
  setup_context.target_collector.refreshGroupSlacks();
  EXPECT_EQ(
      ResizerTestPeer::groupWorstPathCount(setup_context.target_collector), 0u);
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

  // Target collection matches serial collection without diverging.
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

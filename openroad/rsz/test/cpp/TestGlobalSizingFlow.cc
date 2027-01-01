// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// repair_timing -setup -phases GLOBAL_SIZING on placed designs, with the
// set_global_sizing_config options.

#include <algorithm>
#include <cstddef>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "RszDesignFixture.hh"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "lr/DualMultipliers.hh"
#include "lr/LrState.hh"
#include "odb/db.h"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/Scene.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace rsz {
namespace {

using testing::HasSubstr;
using testing::Not;

class GlobalSizingFlowTest : public RszDesignFixture
{
 protected:
  // Key: Instance name. Value: Master name.
  using CellUsage = std::map<std::string, std::string>;

  void loadGcd(const double period)
  {
    loadNangate45();
    readDefDesign("gcd_nangate45_placed.def");
    makeClock("clk", period);
    estimatePlacement();
  }

  // Two registers around gates that drive 1 pF loads.
  void loadRegisters()
  {
    loadNangate45();
    readDefDesign("repair_setup_dont_touch_sizeup.def");
    makeClock("clk", 0.35);
    setOutputLoads(1.0);
    estimatePlacement();
  }

  // The number that follows `label` in a log.
  static double numberAfter(const std::string& log, const std::string& label)
  {
    const size_t start = log.find(label);
    EXPECT_NE(start, std::string::npos) << label;
    return start == std::string::npos
               ? 0.0
               : std::stod(log.substr(start + label.size()));
  }

  CellUsage cellUsage(const std::string& text = "") const
  {
    CellUsage usage;
    for (odb::dbInst* inst : block_->getInsts()) {
      const std::string master = inst->getMaster()->getName();
      if (master.find(text) != std::string::npos) {
        usage[inst->getName()] = master;
      }
    }
    return usage;
  }
};

TEST_F(GlobalSizingFlowTest, ImprovesTimingBySizingOnly)
{
  loadGcd(0.3);
  logger_.setDebugLevel(utl::RSZ, "global_sizing", 2);
  const float tns_before = tns();
  ASSERT_LT(tns_before, 0.0);
  const int insts_before = instCount();
  const LogicSignature before = logicSignature();
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_GT(tns(), tns_before);
  EXPECT_EQ(instCount(), insts_before);
  EXPECT_EQ(logicSignature(), before);
}

TEST_F(GlobalSizingFlowTest, RecoversPowerOnceTimingIsMet)
{
  loadGcd(1.0);
  ASSERT_GT(wns(), 0.0);
  odb::dbIntProperty::create(block_, "gs_max_iterations", 40);
  const double area_before = resizer_.computeDesignArea();
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_LT(resizer_.computeDesignArea(), area_before);
  EXPECT_GE(wns(), 0.0);
}

TEST_F(GlobalSizingFlowTest, PowerObjectiveChangesTheResult)
{
  loadGcd(0.3);
  odb::dbStringProperty* objective
      = odb::dbStringProperty::create(block_, "gs_power_objective", "leakage");
  const auto sizing_log = [this] {
    logger_.redirectStringBegin();
    repairSetup({.phases = "GLOBAL_SIZING"});
    return logger_.redirectStringEnd();
  };
  odb::dbDatabase::beginEco(block_);
  const std::string leakage_log = sizing_log();
  const CellUsage leakage_cells = cellUsage();
  odb::dbDatabase::undoEco(block_);
  EXPECT_THAT(leakage_log, HasSubstr("power_objective=leakage"));
  EXPECT_THAT(leakage_log, Not(HasSubstr("total_power")));

  objective->setValue("total");
  estimatePlacement();
  const std::string total_log = sizing_log();
  EXPECT_NE(cellUsage(), leakage_cells);
  EXPECT_THAT(total_log, HasSubstr("power_objective=total"));
  // The total power before sizing includes the leakage.
  EXPECT_GT(numberAfter(total_log, "total_power "),
            numberAfter(total_log, "; leakage "));
}

TEST_F(GlobalSizingFlowTest, RegistersAreSizedOnRequest)
{
  loadRegisters();
  const CellUsage registers = cellUsage("DFF");
  ASSERT_FALSE(registers.empty());
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_EQ(cellUsage("DFF"), registers);

  odb::dbBoolProperty::create(block_, "gs_size_registers", true);
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_NE(cellUsage("DFF"), registers);
}

TEST_F(GlobalSizingFlowTest, DontTouchInstancesKeepTheirCells)
{
  loadRegisters();
  repairSetup({.phases = "GLOBAL_SIZING", .setup_margin = 0.0});
  const CellUsage sized = cellUsage();
  for (odb::dbInst* inst : block_->getInsts()) {
    resizer_.setDontTouch(network_->dbToSta(inst), true);
  }
  odb::dbBoolProperty::create(block_, "gs_size_registers", true);
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_EQ(cellUsage(), sized);
}

TEST_F(GlobalSizingFlowTest, InvalidIterationCountIsAnError)
{
  loadGcd(0.3);
  odb::dbIntProperty::create(block_, "gs_max_iterations", 0);
  EXPECT_THROW(repairSetup({.phases = "GLOBAL_SIZING"}), std::runtime_error);
}

TEST_F(GlobalSizingFlowTest, MultiThreadedMatchesSingleThreaded)
{
  loadGcd(0.3);
  ASSERT_GE(sta_->graph()->vertexCount(),
            static_cast<int>(LrState::kMinParallelVertices));

  odb::dbDatabase::beginEco(block_);
  sta_->setThreadCount(1);
  repairSetup({.phases = "GLOBAL_SIZING"});
  const CellUsage single_cells = cellUsage();
  const float single_tns = tns();
  odb::dbDatabase::undoEco(block_);

  sta_->setThreadCount(4);
  estimatePlacement();
  repairSetup({.phases = "GLOBAL_SIZING"});
  EXPECT_EQ(cellUsage(), single_cells);
  EXPECT_FLOAT_EQ(tns(), single_tns);
}

TEST_F(GlobalSizingFlowTest, MultiSceneTimingCacheMatchesOpenSta)
{
  loadNangate45FastSlow();
  readDefDesign("gcd_nangate45_placed.def");
  makeClock("clk", 0.3);
  estimatePlacement();
  sta_->findRequireds();

  LrState state;
  state.sta = sta_.get();
  state.network = network_;
  state.graph = sta_->graph();
  state.setup_slack_margin = 20e-12f;
  state.allocate();
  ASSERT_EQ(state.scene_queries.size(), 2);
  ASSERT_GE(sta_->graph()->vertexCount(),
            static_cast<int>(LrState::kMinParallelVertices));
  state.refreshTimingCache();
  ASSERT_TRUE(state.hasTimingCache());

  // Parallel refreshTimingCache and updateLambdaSharmaArcSlack match serial.
  utl::ThreadPool pool(4);
  const std::vector<float> serial_arrivals = state.cached_arrivals;
  const std::vector<float> serial_requireds = state.cached_requireds;
  const std::vector<float> serial_slacks = state.cached_vertex_slacks;
  state.refreshTimingCache(&pool);
  EXPECT_EQ(state.cached_arrivals, serial_arrivals);
  EXPECT_EQ(state.cached_requireds, serial_requireds);
  EXPECT_EQ(state.cached_vertex_slacks, serial_slacks);

  std::ranges::fill(state.lambda, 1.0f);
  updateLambdaSharmaArcSlack(state, /*power_phase=*/false, nullptr);
  const std::vector<float> serial_lambda = state.lambda;
  std::ranges::fill(state.lambda, 1.0f);
  updateLambdaSharmaArcSlack(state, /*power_phase=*/false, &pool);
  EXPECT_EQ(state.lambda, serial_lambda);

  sta::VertexIterator vit(state.graph);
  while (vit.hasNext()) {
    sta::Vertex* v = vit.next();
    const sta::VertexId vid = state.graph->id(v);
    for (size_t scene_idx = 0; scene_idx < state.scene_queries.size();
         ++scene_idx) {
      const sta::SceneSeq& scenes = state.scene_queries[scene_idx].scenes;
      for (const sta::RiseFall* rf : {
               sta::RiseFall::rise(),
               sta::RiseFall::fall(),
               static_cast<const sta::RiseFall*>(nullptr),
           }) {
        const sta::RiseFallBoth* rfb = rf != nullptr
                                           ? rf->asRiseFallBoth()
                                           : sta::RiseFallBoth::riseFall();
        EXPECT_EQ(state.cachedArrival(vid, scene_idx, rf),
                  sta::delayAsFloat(sta_->arrival(v, rfb, scenes, state.max)));
        EXPECT_EQ(state.cachedRequired(vid, scene_idx, rf),
                  sta::delayAsFloat(sta_->required(v, rfb, scenes, state.max)));
      }
    }
    const float raw_slack = sta::delayAsFloat(sta_->slack(v, state.max));
    const float expected_slack = sta::fuzzyInf(raw_slack)
                                     ? raw_slack
                                     : raw_slack - state.setup_slack_margin;
    EXPECT_EQ(state.cached_vertex_slacks[vid], expected_slack);
  }
}

}  // namespace
}  // namespace rsz

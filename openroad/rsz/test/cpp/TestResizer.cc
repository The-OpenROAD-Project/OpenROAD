// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "BufferedNet.hh"
#include "MoveCommitter.hh"
#include "OptimizationPolicyConfig.hh"
#include "OptimizerTypes.hh"
#include "Rebuffer.hh"
#include "RepairDesign.hh"
#include "RepairSetupContext.hh"
#include "RepairTargetCollector.hh"
#include "est/EstimateParasitics.h"
#include "gtest/gtest.h"
#include "move/BufferCandidate.hh"
#include "move/MoveCandidate.hh"
#include "move/MoveGenerator.hh"
#include "move/SizeUpGenerator.hh"
#include "move/VtSwapGenerator.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "policy/SetupLegacyBase.hh"
#include "policy/SetupLegacyPolicy.hh"
#include "rsz/PlacementDensityGrid.hh"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Sta.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"

namespace rsz {
namespace {

class TestMoveGenerator : public MoveGenerator
{
 public:
  explicit TestMoveGenerator(const GeneratorContext& context)
      : MoveGenerator(context)
  {
  }

  MoveType type() const override { return MoveType::kSizeUp; }

  std::vector<std::unique_ptr<MoveCandidate>> generate(const Target&) override
  {
    return {};
  }

  using MoveGenerator::weakerCellFirst;
};

}  // namespace

class RebufferTestPeer
{
 public:
  // Mirror the setup SetupLegacyBase does before running BufferMove.
  static void init(Rebuffer& rebuffer, sta::Scene* scene)
  {
    rebuffer.init();
    rebuffer.initOnCorner(scene);
  }

  static double branchTnsLoss(const BufferedNetPtr& node,
                              const double base_offset,
                              const double delta)
  {
    return Rebuffer::branchTnsLoss(node, base_offset, delta);
  }

  static BufferedNetPtr bufferForTimingInFullyRebuffer(Rebuffer& rebuffer,
                                                       BufferedNetPtr tree,
                                                       sta::Pin* drvr_pin,
                                                       sta::Scene* scene)
  {
    rebuffer.init();
    rebuffer.initOnCorner(scene);
    rebuffer.setPin(drvr_pin);
    rebuffer.drvr_loc_ = rebuffer.db_network_->location(drvr_pin);
    sta::Vertex* drvr = rebuffer.graph_->pinDrvrVertex(drvr_pin);
    rebuffer.annotateLoadSlacks(tree, drvr);
    rebuffer.annotateTiming(tree);
    rebuffer.plan_drvr_r_ = rebuffer.computePlanDriverResistance();
    rebuffer.plan_drvr_corr_ = FixedDelay(
        std::clamp<double>(std::get<1>(rebuffer.drvrPinTiming(tree)),
                           -FixedDelay::INF.toSeconds(),
                           FixedDelay::INF.toSeconds()),
        rebuffer.resizer_);
    rebuffer.plan_net_sinks_ = tree->loadCount();
    rebuffer.plan_net_failing_sinks_
        = rebuffer.annotateFailingSinks(tree, rebuffer.plan_drvr_corr_);
    rebuffer.plan_net_fanout_ = tree->fanout();
    const bool prev_in_fully_rebuffer = rebuffer.in_fully_rebuffer_;
    rebuffer.in_fully_rebuffer_ = true;
    auto ranked = rebuffer.bufferForTimingTopK(
        tree, /*allow_topology_rewrite=*/false, /*max_plans=*/1);
    rebuffer.in_fully_rebuffer_ = prev_in_fully_rebuffer;
    return ranked.empty() ? nullptr : ranked.front().option;
  }
};

class RepairDesignTestPeer
{
 public:
  static int skippedDelayCalcCount(const Resizer& resizer)
  {
    return resizer.repair_design_->skippedDelayCalcCount();
  }
};

namespace {

class TestSetupLegacyPolicy : public SetupLegacyPolicy
{
 public:
  using SetupLegacyBase::EndpointRepairState;
  using SetupLegacyBase::refreshEndpointSlacks;
  using SetupLegacyBase::repairBudget;
  using SetupLegacyBase::terminateProgress;
  using SetupLegacyPolicy::MainRepairState;
  using SetupLegacyPolicy::repairEndpoint;
  using SetupLegacyPolicy::SetupLegacyPolicy;

  void setRepairPathStep(std::function<bool()> step)
  {
    repair_path_step_ = std::move(step);
  }

  const std::vector<bool>& recordedForceSingleRepair() const
  {
    return recorded_force_single_repair_;
  }

 protected:
  bool repairPath(sta::Path* /*path*/,
                  sta::Slack /*path_slack*/,
                  bool force_single_repair) override
  {
    recorded_force_single_repair_.push_back(force_single_repair);
    return repair_path_step_ ? repair_path_step_() : false;
  }

 private:
  std::function<bool()> repair_path_step_;
  std::vector<bool> recorded_force_single_repair_;
};

class TestSizeUpGenerator : public SizeUpGenerator
{
 public:
  using MoveGenerator::weakerCellFirst;
  using SizeUpGenerator::SizeUpGenerator;
  using SizeUpGenerator::upsizeCell;
};
class TestResizer : public tst::IntegratedFixture
{
 public:
  TestResizer()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

 protected:
  static odb::dbITerm* findITerm(odb::dbInst* inst, const char* pin_name)
  {
    odb::dbITerm* iterm = inst->findITerm(pin_name);
    EXPECT_NE(iterm, nullptr);
    return iterm;
  }

  static std::string modNetName(odb::dbITerm* iterm)
  {
    odb::dbModNet* modnet = iterm->getModNet();
    return modnet ? modnet->getName() : "None";
  }

  float staTime(const float value) const
  {
    return sta_->units()->timeUnit()->userToSta(value);
  }

  struct MultiDriverFixture
  {
    odb::dbNet* shared_net = nullptr;
    odb::dbInst* d1 = nullptr;
    odb::dbInst* d2 = nullptr;
    odb::dbInst* sink = nullptr;
  };

  odb::dbInst* makePlacedBuf(const char* name,
                             const char* master_name,
                             int x,
                             int y,
                             odb::dbNet* in_net,
                             odb::dbNet* out_net)
  {
    odb::dbMaster* master = db_->findMaster(master_name);
    EXPECT_NE(master, nullptr);
    odb::dbInst* inst = odb::dbInst::create(block_, master, name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    inst->findITerm("A")->connect(in_net);
    inst->findITerm("Z")->connect(out_net);
    return inst;
  }

  MultiDriverFixture buildTwoDriverNet(odb::dbNet* d1_in,
                                       odb::dbNet* d2_in,
                                       odb::dbNet* sink_out,
                                       int d1_x,
                                       int d2_x,
                                       int sink_x,
                                       int sink_y)
  {
    MultiDriverFixture f;
    f.shared_net = odb::dbNet::create(block_, "shared_net");
    // Connect d1 first, then d2 so OpenDB prepends d2/Z as
    // getFirstDriverTerm() and dbNetwork::drivers() returns only d2.
    f.d1 = makePlacedBuf("d1", "BUF_X1", d1_x, 0, d1_in, f.shared_net);
    f.d2 = makePlacedBuf("d2", "BUF_X1", d2_x, 0, d2_in, f.shared_net);
    f.sink = makePlacedBuf(
        "sink", "BUF_X1", sink_x, sink_y, f.shared_net, sink_out);
    EXPECT_EQ(f.shared_net->getFirstDriverTerm(), f.d2->findITerm("Z"));
    return f;
  }

  void initRepairDesignBlock(const std::vector<const char*>& inputs,
                             float max_slew_ns)
  {
    sta_->postReadDb(db_.get());
    sta_->postReadDef(block_);
    makeClock("clk", db_network_->dbToSta(block_->findBTerm("clk")));
    for (const char* port : inputs) {
      setInputDelay(port, "clk", 0.0f);
    }
    sta_->setSlewLimit(db_network_->cell(db_network_->topInstance()),
                       sta::MinMax::max(),
                       staTime(max_slew_ns),
                       sta_->cmdMode()->sdc());
    resizer_.initBlock();
    ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 5.0e6, 1.6e-10);
    ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 5.0e6, 1.6e-10);
    ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
    sta_->updateTiming(true);
  }

  sta::Edge* findCellInEdge(sta::Vertex* drvr) const
  {
    sta::VertexInEdgeIterator edge_iter(drvr, sta_->graph());
    while (edge_iter.hasNext()) {
      sta::Edge* e = edge_iter.next();
      if (!e->isWire()) {
        return e;
      }
    }
    return nullptr;
  }

  void readDefForTiming(const char* def_file)
  {
    odb::dbChip* chip = db_->getChip();
    if (chip == nullptr) {
      chip = odb::dbChip::create(db_.get(), db_->getTech());
    }

    std::vector<odb::dbLib*> search_libs;
    for (odb::dbLib* db_lib : db_->getLibs()) {
      search_libs.push_back(db_lib);
    }

    const std::string def_path = getFilePath(test_root_path_ + def_file);
    odb::defin def_reader(db_.get(), &logger_);
    def_reader.readChip(search_libs, def_path.c_str(), chip);

    sta_->postReadDb(db_.get());
    block_ = chip->getBlock();
    sta_->postReadDef(block_);
  }

  sta::Pin* findTopPin(const char* port_name) const
  {
    sta::Instance* top_inst = db_network_->topInstance();
    sta::Cell* top_cell = db_network_->cell(top_inst);
    if (top_cell == nullptr) {
      ADD_FAILURE() << "missing top cell";
      return nullptr;
    }

    sta::Port* port = db_network_->findPort(top_cell, port_name);
    if (port == nullptr) {
      ADD_FAILURE() << "missing top port " << port_name;
      return nullptr;
    }

    sta::Pin* pin = db_network_->findPin(top_inst, port);
    if (pin == nullptr) {
      ADD_FAILURE() << "missing top pin " << port_name;
      return nullptr;
    }
    return pin;
  }

  void makeClock(const char* clock_name, sta::Pin* pin) const
  {
    sta::PinSet pins(db_network_);
    if (pin != nullptr) {
      pins.insert(pin);
    }

    const float period = staTime(1.0);
    sta::FloatSeq waveform;
    waveform.push_back(0.0);
    waveform.push_back(period / 2.0);

    sta_->makeClock(
        clock_name, pins, false, period, waveform, "", sta_->cmdMode());
  }

  void setInputDelay(const char* port_name,
                     const char* clock_name,
                     const float delay) const
  {
    sta::Sdc* sdc = sta_->cmdMode()->sdc();
    sta::Clock* clock = sdc->findClock(clock_name);
    ASSERT_NE(clock, nullptr);

    sta::Pin* pin = findTopPin(port_name);
    ASSERT_NE(pin, nullptr);

    sta_->setInputDelay(pin,
                        sta::RiseFallBoth::riseFall(),
                        clock,
                        sta::RiseFall::rise(),
                        nullptr,
                        false,
                        false,
                        sta::MinMaxAll::all(),
                        true,
                        staTime(delay),
                        sdc);
  }

  void setupTimeBorrowTiming(const char* def_file, const float input_delay)
  {
    readDefForTiming(def_file);

    sta::Pin* clk_pin = findTopPin("clk");
    ASSERT_NE(clk_pin, nullptr);

    makeClock("clk", clk_pin);
    makeClock("vclk", nullptr);

    sta::Clock* clk = sta_->cmdMode()->sdc()->findClock("clk");
    ASSERT_NE(clk, nullptr);
    sta_->setPropagatedClock(clk, sta_->cmdMode());
    setInputDelay("en_in", "vclk", input_delay);

    sta_->ensureGraph();
    sta_->ensureLevelized();
    resizer_.initBlock();
    ep_.estimateWireParasitics();
    sta_->updateTiming(true);
  }

  sta::Vertex* loadVertex(const char* pin_name) const
  {
    sta::Pin* pin = db_network_->findPin(pin_name);
    if (pin == nullptr) {
      ADD_FAILURE() << "missing pin " << pin_name;
      return nullptr;
    }

    sta::Vertex* endpoint = sta_->graph()->pinLoadVertex(pin);
    if (endpoint == nullptr) {
      ADD_FAILURE() << "missing load vertex " << pin_name;
      return nullptr;
    }
    return endpoint;
  }

  const Target* findTarget(const std::vector<Target>& targets,
                           const char* pin_name) const
  {
    for (const Target& target : targets) {
      if (target.driver_pin != nullptr
          && std::string(db_network_->pathName(target.driver_pin))
                 == pin_name) {
        return &target;
      }
    }
    return nullptr;
  }

  bool hasTargetPin(const std::vector<Target>& targets,
                    const char* pin_name) const
  {
    return findTarget(targets, pin_name) != nullptr;
  }

  sta::LibertyPort* findLibertyPort(sta::Instance* inst, const char* port_name)
  {
    std::unique_ptr<sta::InstancePinIterator> pin_iter{
        sta_->network()->pinIterator(inst)};
    while (pin_iter->hasNext()) {
      sta::Pin* pin = pin_iter->next();
      sta::LibertyPort* port = sta_->network()->libertyPort(pin);
      if (port != nullptr && port->name() == port_name) {
        return port;
      }
    }
    return nullptr;
  }

  void createSkewBufMaster(odb::dbLib* db_lib,
                           const char* name,
                           const int width_scale,
                           odb::dbTechLayer* implant_layer)
  {
    odb::dbMaster* template_master = db_->findMaster("BUF_X1");
    ASSERT_NE(template_master, nullptr);

    odb::dbMaster* master = odb::dbMaster::create(db_lib, name);
    ASSERT_NE(master, nullptr);
    master->setType(odb::dbMasterType::CORE);
    master->setSite(template_master->getSite());
    master->setWidth(width_scale * template_master->getWidth());
    master->setHeight(template_master->getHeight());

    for (odb::dbMTerm* template_mterm : template_master->getMTerms()) {
      odb::dbMTerm::create(master,
                           template_mterm->getConstName(),
                           template_mterm->getIoType(),
                           template_mterm->getSigType());
    }
    odb::dbBox::create(master,
                       implant_layer,
                       0,
                       0,
                       width_scale * template_master->getWidth(),
                       template_master->getHeight());
    master->setFrozen();
  }

  sta::LibertyLibrary* loadSkewVtLibraryAndSetup()
  {
    odb::dbTech* tech = db_->getTech();
    EXPECT_NE(tech, nullptr);
    odb::dbTechLayer* vtr_layer
        = odb::dbTechLayer::create(tech, "VTR", odb::dbTechLayerType::IMPLANT);
    odb::dbTechLayer* vtl_layer
        = odb::dbTechLayer::create(tech, "VTL", odb::dbTechLayerType::IMPLANT);
    odb::dbTechLayer* vtsl_layer
        = odb::dbTechLayer::create(tech, "VTSL", odb::dbTechLayerType::IMPLANT);

    odb::dbLib* skew_db_lib
        = odb::dbLib::create(db_.get(), "TestResizerSkewVt", tech);
    EXPECT_NE(skew_db_lib, nullptr);
    createSkewBufMaster(skew_db_lib, "SKEW_BUF_D1_RVT", 2, vtr_layer);
    createSkewBufMaster(skew_db_lib, "SKEW_BUF_SKRD2_RVT", 3, vtr_layer);
    createSkewBufMaster(skew_db_lib, "SKEW_BUF_D2_RVT", 4, vtr_layer);
    createSkewBufMaster(skew_db_lib, "SKEW_BUF_D2_LVT", 4, vtl_layer);
    createSkewBufMaster(skew_db_lib, "SKEW_BUF_SKFD2_SLVT", 4, vtsl_layer);
    createSkewBufMaster(skew_db_lib, "SKEW_BUF_D3_RVT", 6, vtr_layer);
    db_network_->readLefAfter(skew_db_lib);

    sta::LibertyLibrary* skew_lib
        = readLiberty(test_root_path_ + "cpp/TestResizerSkewVt.lib");
    EXPECT_NE(skew_lib, nullptr);

    setupTimeBorrowTiming("inferred_clock_gator_time_borrow.def", 0.98);
    return skew_lib;
  }
};

}  // namespace

// Exclude non-timing drivers from GPL's slack ranking.
TEST_F(TestResizer, ResizeSlacksExcludeNonTimingDrivers)
{
  readVerilogAndSetup("TestResizerResizeSlacks.v",
                      /*init_default_sdc=*/false);
  makeClock("vclk", nullptr);
  setInputDelay("a", "vclk", 0.028);
  setInputDelay("unused", "vclk", 0.270);
  setInputDelay("loose_in", "vclk", 0.270);

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clock = sdc->findClock("vclk");
  sta::Pin* output = findTopPin("y");
  ASSERT_NE(output, nullptr);
  sta_->setOutputDelay(output,
                       sta::RiseFallBoth::riseFall(),
                       clock,
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       true,
                       staTime(1.0),
                       sdc);
  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();
  sta_->updateTiming(true);

  const auto* max = sta::MinMax::max();
  const float tolerance = staTime(1e-6);
  sta::Vertex* constrained = loadVertex("a");
  sta::Vertex* isolated = loadVertex("unused");
  sta::Vertex* unconstrained = loadVertex("loose_in");
  ASSERT_NE(constrained, nullptr);
  ASSERT_NE(isolated, nullptr);
  ASSERT_NE(unconstrained, nullptr);
  ASSERT_TRUE(constrained->hasFanout());
  ASSERT_FALSE(isolated->hasFanout());
  ASSERT_TRUE(unconstrained->hasFanout());
  const sta::Slack wns = sta_->worstSlack(max);
  EXPECT_NEAR(wns, staTime(-0.028), tolerance);
  // An input with no fanout is on no timing path (OpenSTA #523).
  EXPECT_TRUE(sta::fuzzyInf(sta_->slack(isolated, max)));
  EXPECT_TRUE(sta::fuzzyInf(sta_->slack(unconstrained, max)));

  const odb::dbNet* timed_net = db_network_->flatNet(constrained->pin());
  const odb::dbNet* isolated_net = db_network_->flatNet(isolated->pin());
  const odb::dbNet* unconstrained_net
      = db_network_->flatNet(unconstrained->pin());
  resizer_.findResizeSlacks1();
  const auto timed_slack = resizer_.resizeNetSlack(timed_net);
  ASSERT_TRUE(timed_slack.has_value());
  EXPECT_NEAR(*timed_slack, wns, tolerance);
  EXPECT_FALSE(resizer_.resizeNetSlack(isolated_net).has_value());
  EXPECT_FALSE(resizer_.resizeNetSlack(unconstrained_net).has_value());

  // Preserve constrained slack on nets with mixed fanout.
  resizer_.setWorstSlackNetsPercent(100);
  EXPECT_EQ(resizer_.resizeWorstSlackNets().size(), 1);

  // Clear cached slack when the last output constraint is removed.
  sta_->removeOutputDelay(output,
                          sta::RiseFallBoth::riseFall(),
                          clock,
                          sta::RiseFall::rise(),
                          sta::MinMaxAll::all(),
                          sdc);
  sta_->updateTiming(true);
  resizer_.findResizeSlacks1();
  EXPECT_FALSE(resizer_.resizeNetSlack(timed_net).has_value());
  EXPECT_TRUE(resizer_.resizeWorstSlackNets().empty());
}

// Verify dont_touch preserves a hierarchical name and protects its flat net.
TEST_F(TestResizer, HierarchicalNetDontTouch)
{
  readVerilogAndSetup("TestBufferRemoval3_feedthrough.v",
                      /*init_default_sdc=*/false);

  odb::dbModule* child_module = block_->findModule("child_mod");
  ASSERT_NE(child_module, nullptr);
  odb::dbModBTerm* input_port = child_module->findModBTerm("data_i");
  ASSERT_NE(input_port, nullptr);
  odb::dbModNet* mod_net = input_port->getModNet();
  ASSERT_NE(mod_net, nullptr);
  odb::dbNet* flat_net = mod_net->findRelatedNet();
  ASSERT_NE(flat_net, nullptr);

  // Compare addresses without dereferencing a potentially corrupted name.
  const std::uintptr_t name_address
      = reinterpret_cast<std::uintptr_t>(mod_net->getConstName());
  const sta::Net* sta_net = db_network_->dbToSta(mod_net);
  ASSERT_NE(sta_net, nullptr);

  resizer_.setDontTouch(sta_net, true);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(mod_net->getConstName()),
            name_address);
  EXPECT_TRUE(flat_net->isDoNotTouch());
  EXPECT_TRUE(resizer_.dontTouch(sta_net));

  resizer_.setDontTouch(sta_net, false);
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(mod_net->getConstName()),
            name_address);
  EXPECT_FALSE(flat_net->isDoNotTouch());
}

TEST_F(TestResizer, BufferRemovalPreservesCandidateAndSurvivorFlags)
{
  readDefForTiming("remove_buffers3.def");
  resizer_.initBlock();

  odb::dbInst* db_buffer = block_->findInst("b2");
  odb::dbNet* db_survivor = block_->findNet("n1");
  odb::dbNet* db_removed = block_->findNet("n2");
  ASSERT_NE(db_buffer, nullptr);
  ASSERT_NE(db_survivor, nullptr);
  ASSERT_NE(db_removed, nullptr);
  sta::Instance* buffer = db_network_->dbToSta(db_buffer);
  ASSERT_NE(buffer, nullptr);

  // Given a protected candidate, when queried, then all flags stay unchanged.
  db_buffer->setDoNotTouch(true);
  db_buffer->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  db_survivor->setDoNotTouch(true);
  db_removed->setDoNotTouch(true);
  EXPECT_FALSE(resizer_.canRemoveBuffer(buffer, true));
  ASSERT_TRUE(resizer_.canRemoveBuffer(buffer, false));
  EXPECT_TRUE(db_buffer->isDoNotTouch());
  EXPECT_TRUE(db_buffer->isFixed());
  EXPECT_TRUE(db_survivor->isDoNotTouch());
  EXPECT_TRUE(db_removed->isDoNotTouch());

  // Given an eligible candidate, when removed, then the survivor stays
  // protected.
  ASSERT_TRUE(resizer_.removeBuffer(buffer, /*honor_dont_touch_fixed=*/false));
  EXPECT_EQ(block_->findInst("b2"), nullptr);
  EXPECT_EQ(block_->findNet("n2"), nullptr);
  EXPECT_TRUE(db_survivor->isDoNotTouch());
  EXPECT_EQ(block_->findInst("b3")->findITerm("A")->getNet(), db_survivor);
}

TEST_F(TestResizer, BufferRemovalWithDisconnectedOutputPreservesInputNet)
{
  readDefForTiming("remove_buffers3.def");
  resizer_.initBlock();

  odb::dbInst* db_buffer = block_->findInst("b2");
  odb::dbNet* db_input = block_->findNet("n1");
  ASSERT_NE(db_buffer, nullptr);
  ASSERT_NE(db_input, nullptr);
  sta::Instance* buffer = db_network_->dbToSta(db_buffer);
  ASSERT_NE(buffer, nullptr);
  sta::Pin* output_pin = db_network_->dbToSta(db_buffer->findITerm("Z"));
  ASSERT_NE(output_pin, nullptr);
  sta_->disconnectPin(output_pin);

  // Given an unconnected output, when removed, then the input net stays
  // protected.
  db_buffer->setDoNotTouch(true);
  db_buffer->setPlacementStatus(odb::dbPlacementStatus::FIRM);
  db_input->setDoNotTouch(true);
  ASSERT_TRUE(resizer_.removeBuffer(buffer, /*honor_dont_touch_fixed=*/false));
  EXPECT_EQ(block_->findInst("b2"), nullptr);
  EXPECT_TRUE(db_input->isDoNotTouch());
}

TEST_F(TestResizer, WeakerCellFirstOrdersHigherDriveResistanceFirst)
{
  const sta::LibertyCell* weaker_cell
      = sta_->network()->findLibertyCell("BUF_X1");
  const sta::LibertyCell* stronger_cell
      = sta_->network()->findLibertyCell("BUF_X16");
  ASSERT_NE(weaker_cell, nullptr);
  ASSERT_NE(stronger_cell, nullptr);

  const int lib_ap_index = sta_->cmdScene()->libertyIndex(sta::MinMax::max());
  const sta::LibertyPort* weaker_base_port = weaker_cell->findLibertyPort("Z");
  const sta::LibertyPort* stronger_base_port
      = stronger_cell->findLibertyPort("Z");
  ASSERT_NE(weaker_base_port, nullptr);
  ASSERT_NE(stronger_base_port, nullptr);
  const sta::LibertyPort* weaker_port
      = weaker_base_port->scenePort(lib_ap_index);
  const sta::LibertyPort* stronger_port
      = stronger_base_port->scenePort(lib_ap_index);
  ASSERT_NE(weaker_port, nullptr);
  ASSERT_NE(stronger_port, nullptr);
  ASSERT_LT(stronger_port->driveResistance(), weaker_port->driveResistance());

  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  const GeneratorContext context{
      .resizer = resizer_,
      .committer = committer,
      .run_config = run_config,
      .policy_config = policy_config,
  };
  const TestMoveGenerator generator(context);

  EXPECT_TRUE(
      generator.weakerCellFirst(weaker_cell, stronger_cell, "Z", lib_ap_index));
  EXPECT_FALSE(
      generator.weakerCellFirst(stronger_cell, weaker_cell, "Z", lib_ap_index));
}

TEST_F(TestResizer, WeakerCellFirstOrdersHigherIntrinsicDelayFirst)
{
  sta::LibertyLibrary* library
      = readLiberty(test_root_path_ + "cpp/TestResizerIntrinsic.lib");
  ASSERT_NE(library, nullptr);

  const sta::LibertyCell* faster_cell
      = library->findLibertyCell("INTRINSIC_FAST");
  const sta::LibertyCell* slower_cell
      = library->findLibertyCell("INTRINSIC_SLOW");
  ASSERT_NE(faster_cell, nullptr);
  ASSERT_NE(slower_cell, nullptr);

  const int lib_ap_index = sta_->cmdScene()->libertyIndex(sta::MinMax::max());
  const sta::LibertyPort* faster_base_port = faster_cell->findLibertyPort("Z");
  const sta::LibertyPort* slower_base_port = slower_cell->findLibertyPort("Z");
  ASSERT_NE(faster_base_port, nullptr);
  ASSERT_NE(slower_base_port, nullptr);
  const sta::LibertyPort* faster_port
      = faster_base_port->scenePort(lib_ap_index);
  const sta::LibertyPort* slower_port
      = slower_base_port->scenePort(lib_ap_index);
  ASSERT_NE(faster_port, nullptr);
  ASSERT_NE(slower_port, nullptr);
  ASSERT_FLOAT_EQ(faster_port->driveResistance(),
                  slower_port->driveResistance());
  const sta::ArcDelay faster_intrinsic
      = faster_port->intrinsicDelay(resizer_.staState());
  const sta::ArcDelay slower_intrinsic
      = slower_port->intrinsicDelay(resizer_.staState());
  ASSERT_LT(faster_intrinsic, slower_intrinsic);

  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  const GeneratorContext context{
      .resizer = resizer_,
      .committer = committer,
      .run_config = run_config,
      .policy_config = policy_config,
  };
  const TestMoveGenerator generator(context);

  EXPECT_TRUE(
      generator.weakerCellFirst(slower_cell, faster_cell, "Z", lib_ap_index));
  EXPECT_FALSE(
      generator.weakerCellFirst(faster_cell, slower_cell, "Z", lib_ap_index));
}

TEST_F(TestResizer, SwapPinsFeedthroughModNet)
{
  const testing::TestInfo* test_info
      = testing::UnitTest::GetInstance()->current_test_info();
  const std::string test_name
      = std::string(test_info->test_suite_name()) + "_" + test_info->name();

  readVerilogAndSetup(test_name + "_pre.v");

  odb::dbNet* net = block_->findNet("src_net");
  ASSERT_NE(net, nullptr);

  odb::dbInst* gate = block_->findInst("target");
  odb::dbInst* drv = block_->findInst("drv_ff");
  odb::dbInst* probe = block_->findInst("probe");
  ASSERT_NE(gate, nullptr);
  ASSERT_NE(drv, nullptr);
  ASSERT_NE(probe, nullptr);

  // Seed state matching the cva6 hierarchy:
  // one gate input already carries the feed-through output-side modnet,
  // while the rest of the flat src_net still uses the input-side name.
  EXPECT_EQ(modNetName(findITerm(gate, "A1")), "tap_out");
  EXPECT_EQ(modNetName(findITerm(drv, "Q")), "src_net");
  EXPECT_EQ(modNetName(findITerm(probe, "A")), "src_net");

  sta::Instance* sta_gate = db_network_->dbToSta(gate);
  ASSERT_NE(sta_gate, nullptr);
  sta::LibertyPort* port_a1 = findLibertyPort(sta_gate, "A1");
  sta::LibertyPort* port_a2 = findLibertyPort(sta_gate, "A2");
  ASSERT_NE(port_a1, nullptr);
  ASSERT_NE(port_a2, nullptr);

  // This is the exact reconnect path used by repair_timing's swap-pins move.
  ASSERT_TRUE(resizer_.swapPins(sta_gate, port_a1, port_a2));

  // The correct post-swap state should keep the output-side modnet local to
  // the swapped gate input. The rest of the flat src_net should preserve
  // its input-side modnet name.
  EXPECT_EQ(modNetName(findITerm(gate, "A2")), "tap_out");
  EXPECT_EQ(modNetName(findITerm(drv, "Q")), "src_net");
  EXPECT_EQ(modNetName(findITerm(probe, "A")), "src_net");

  writeAndCompareVerilogOutputFile(test_name, test_name + "_post.v");
}

TEST_F(TestResizer, LatchThroughPathCollectsLatchDataFaninTargets)
{
  setupTimeBorrowTiming("inferred_clock_gator_time_borrow.def", 0.98);

  RepairTargetCollector collector(&resizer_);
  collector.init(0.0f);

  sta::Vertex* endpoint = loadVertex("gated_ff0/D");
  ASSERT_NE(endpoint, nullptr);

  sta::Path* path = sta_->vertexWorstSlackPath(endpoint, sta::MinMax::max());
  ASSERT_NE(path, nullptr);

  const std::vector<Target> targets
      = collector.collectPathDriverTargets(path, path->slack(sta_.get()));

  EXPECT_TRUE(hasTargetPin(targets, "enable_buf0/Z"));
  EXPECT_TRUE(hasTargetPin(targets, "enable_buf1/Z"));
  const Target* data_target = findTarget(targets, "enable_buf0/Z");
  ASSERT_NE(data_target, nullptr);
  EXPECT_EQ(db_network_->pathName(data_target->endpointPin(resizer_)),
            "enable_latch/D");
  EXPECT_EQ(data_target->violatedEndpointPin(resizer_), path->pin(sta_.get()));
  EXPECT_NE(data_target->endpointPin(resizer_),
            data_target->violatedEndpointPin(resizer_));

  const Target* latch_target = findTarget(targets, "enable_latch/Q");
  ASSERT_NE(latch_target, nullptr);
  EXPECT_EQ(latch_target->endpointPin(resizer_), path->pin(sta_.get()));
  EXPECT_EQ(latch_target->violatedEndpointPin(resizer_), path->pin(sta_.get()));
}

TEST_F(TestResizer, ChainedLatchFaninTargets)
{
  setupTimeBorrowTiming("latch_borrow_chain.def", 0.84);

  RepairTargetCollector collector(&resizer_);
  collector.init(0.0f);

  sta::Vertex* endpoint = loadVertex("gated_ff0/D");
  ASSERT_NE(endpoint, nullptr);

  sta::Path* path = sta_->vertexWorstSlackPath(endpoint, sta::MinMax::max());
  ASSERT_NE(path, nullptr);

  const std::vector<Target> targets
      = collector.collectPathDriverTargets(path, path->slack(sta_.get()));

  EXPECT_TRUE(hasTargetPin(targets, "mid_buf0/Z"));
  EXPECT_TRUE(hasTargetPin(targets, "deep_buf0/Z"));
  const Target* deep_target = findTarget(targets, "deep_buf0/Z");
  ASSERT_NE(deep_target, nullptr);
  EXPECT_EQ(db_network_->pathName(deep_target->endpointPin(resizer_)),
            "deep_latch/D");
  EXPECT_EQ(deep_target->violatedEndpointPin(resizer_), path->pin(sta_.get()));
}

// BufferMove must report the buffers it inserts as touched, so buffer
// removal recognizes them as rebuffering output and does not undo them.
TEST_F(TestResizer, BufferMoveMarksInsertedBuffers)
{
  setupTimeBorrowTiming("latch_borrow_chain.def", 0.84);

  // Buffering needs wire RC; use metal3 as the Tcl tests do.
  odb::dbTech* tech = db_->getTech();
  odb::dbTechLayer* layer = tech->findLayer("metal3");
  ASSERT_NE(layer, nullptr);
  const double width_um
      = static_cast<double>(layer->getWidth()) / tech->getDbUnitsPerMicron();
  const double res_per_m = layer->getResistance() / width_um * 1e6;
  const double cap_per_m
      = (width_um * layer->getCapacitance() + 2 * layer->getEdgeCapacitance())
        * 1e-12 * 1e6;
  ep_.setHWireSignalRC(tech, sta_->cmdScene(), res_per_m, cap_per_m);
  ep_.setVWireSignalRC(tech, sta_->cmdScene(), res_per_m, cap_per_m);
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  RebufferTestPeer::init(resizer_.rebuffer(), sta_->cmdScene());

  std::vector<sta::Pin*> driver_pins;
  for (odb::dbInst* inst : block_->getInsts()) {
    for (odb::dbITerm* iterm : inst->getITerms()) {
      if (iterm->getNet() != nullptr
          && iterm->getIoType() == odb::dbIoType::OUTPUT
          && iterm->getSigType() == odb::dbSigType::SIGNAL) {
        driver_pins.push_back(db_network_->dbToSta(iterm));
      }
    }
  }

  MoveCommitter committer(resizer_);
  const Target target;
  MoveResult result;
  sta::Pin* buffered_pin = nullptr;
  for (sta::Pin* driver_pin : driver_pins) {
    BufferCandidate candidate(resizer_, target, driver_pin);
    result = committer.commit(candidate);
    if (result.accepted) {
      buffered_pin = driver_pin;
      break;
    }
  }
  ASSERT_TRUE(result.accepted) << "no BufferMove inserted a buffer";
  // The driver comes first, followed by the inserted buffers.
  ASSERT_EQ(result.touched_instances.size(),
            static_cast<size_t>(result.move_count) + 1);
  EXPECT_EQ(result.touched_instances.front(),
            db_network_->instance(buffered_pin));

  for (size_t i = 1; i < result.touched_instances.size(); i++) {
    sta::Instance* buffer = result.touched_instances[i];
    const sta::LibertyCell* cell = db_network_->libertyCell(buffer);
    ASSERT_NE(cell, nullptr);
    EXPECT_TRUE(cell->isBuffer());
    std::string reason;
    EXPECT_TRUE(committer.hasBlockingBufferRemovalMove(buffer, reason));
    EXPECT_EQ(reason, "it was from rebuffering");
  }
}

TEST_F(TestResizer, RepairBudgetClampsToAtLeastOneWhenSlackImprovesPastMinViol)
{
  readVerilogAndSetup("TestResizer_SwapPinsFeedthroughModNet_pre.v",
                      /*init_default_sdc=*/true,
                      /*hierarchy=*/false);

  sta::Pin* out1_pin = findTopPin("out1");
  sta::Pin* out2_pin = findTopPin("out2");
  ASSERT_NE(out1_pin, nullptr);
  ASSERT_NE(out2_pin, nullptr);

  resizer_.initBlock();
  sta_->updateTiming(true);

  const sta::MinMax* max = sta::MinMax::max();
  const sta::Slack out1_base_slack
      = sta_->slack(sta_->graph()->pinLoadVertex(out1_pin), max);
  const sta::Slack out2_base_slack
      = sta_->slack(sta_->graph()->pinLoadVertex(out2_pin), max);

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);

  // Give out1 an initial violation of 0.20 ns (max_viol) and out2 an initial
  // violation of 0.10 ns (min_viol).
  sta_->setOutputDelay(out1_pin,
                       sta::RiseFallBoth::riseFall(),
                       clk,
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       /*add=*/false,
                       out1_base_slack + staTime(0.20f),
                       sdc);
  sta_->setOutputDelay(out2_pin,
                       sta::RiseFallBoth::riseFall(),
                       clk,
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       /*add=*/false,
                       out2_base_slack + staTime(0.10f),
                       sdc);
  sta_->updateTiming(true);

  RepairTargetCollector collector(&resizer_);
  collector.init(0.0f);
  ASSERT_EQ(collector.getMaxEndpointCount(), 2);
  collector.setToEndpoint(0);

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  setup_context.min_viol = 0.067f;
  setup_context.max_viol = 0.256f;
  setup_context.max_repairs_per_pass = 10;
  const OptimizerRunConfig run_config;
  const TestSetupLegacyPolicy policy(
      resizer_, committer, setup_context, run_config);

  // Once a path's violation (-path_slack) shrinks below the initial min_viol,
  // repairBudget must still allow at least 1 repair per pass rather than
  // returning 0 or a negative budget.
  EXPECT_EQ(policy.repairBudget(-0.044f, /*force_single_repair=*/false), 1);
  EXPECT_EQ(policy.repairBudget(-0.005f, /*force_single_repair=*/false), 1);

  // Improve out1's violation to 0.05 ns (below the initial min_viol of 0.10 ns
  // recorded in collector, while remaining negative-slack).
  sta_->setOutputDelay(out1_pin,
                       sta::RiseFallBoth::riseFall(),
                       clk,
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       /*add=*/false,
                       out1_base_slack + staTime(0.05f),
                       sdc);
  sta_->updateTiming(true);
  ASSERT_LT(collector.getCurrentEndpointSlack(), 0.0f);
  ASSERT_GT(collector.getCurrentEndpointSlack(),
            collector.getViolatingEndpoints().back().second);
  EXPECT_EQ(collector.repairsPerPass(10), 1);
}

TEST_F(TestResizer, SetupLegacyPolicyResetsForceSingleRepairAfterImprovingPass)
{
  readVerilogAndSetup("TestResizer_SwapPinsFeedthroughModNet_pre.v",
                      /*init_default_sdc=*/true,
                      /*hierarchy=*/false);

  odb::dbInst* target_db = block_->findInst("target");
  ASSERT_NE(target_db, nullptr);
  sta::Instance* target_inst = db_network_->dbToSta(target_db);
  ASSERT_NE(target_inst, nullptr);
  sta::LibertyCell* or2_x1 = sta_->network()->findLibertyCell("OR2_X1");
  sta::LibertyCell* or2_x4 = sta_->network()->findLibertyCell("OR2_X4");
  ASSERT_NE(or2_x1, nullptr);
  ASSERT_NE(or2_x4, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(target_inst, or2_x1));
  resizer_.initBlock();
  sta_->updateTiming(true);

  sta::Pin* out1_pin = findTopPin("out1");
  ASSERT_NE(out1_pin, nullptr);
  sta::Port* out1_port = db_network_->port(out1_pin);
  ASSERT_NE(out1_port, nullptr);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  const float ext_cap = sta_->units()->capacitanceUnit()->userToSta(50.0f);
  sta_->setPortExtPinCap(out1_port,
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         ext_cap,
                         sdc);
  sta_->updateTiming(true);

  sta::Vertex* endpoint = sta_->graph()->pinLoadVertex(out1_pin);
  ASSERT_NE(endpoint, nullptr);
  const sta::Slack out1_base_slack = sta_->slack(endpoint, sta::MinMax::max());

  sta_->setOutputDelay(out1_pin,
                       sta::RiseFallBoth::riseFall(),
                       clk,
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       /*add=*/false,
                       out1_base_slack + staTime(0.10f),
                       sdc);
  sta_->updateTiming(true);

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig run_config;
  run_config.setup_slack_margin = 0.0f;
  TestSetupLegacyPolicy policy(resizer_, committer, setup_context, run_config);
  ASSERT_TRUE(policy.start());

  TestSetupLegacyPolicy::EndpointRepairState endpoint_state;
  endpoint_state.end = endpoint;
  policy.refreshEndpointSlacks(endpoint_state);
  ASSERT_LT(endpoint_state.end_slack, 0.0f);
  endpoint_state.prev_end_slack = endpoint_state.end_slack;
  endpoint_state.prev_worst_slack = endpoint_state.worst_slack;
  // Simulate a prior non-improving pass that latched force_single_repair=true.
  endpoint_state.force_single_repair = true;
  endpoint_state.decreasing_slack_passes = 1;

  TestSetupLegacyPolicy::MainRepairState main_state;
  main_state.end_index = 2;
  main_state.max_end_count = 2;
  main_state.num_viols = 2;

  int call_count = 0;
  policy.setRepairPathStep([&] {
    ++call_count;
    if (call_count == 1) {
      // Pass 1 improves slack by upsizing target from OR2_X1 to OR2_X4.
      return resizer_.replaceCell(target_inst, or2_x4);
    }
    return false;
  });

  {
    est::IncrementalParasiticsGuard guard(&ep_);
    policy.repairEndpoint(endpoint_state, main_state);
  }

  ASSERT_EQ(policy.recordedForceSingleRepair().size(), 2u);
  EXPECT_TRUE(policy.recordedForceSingleRepair()[0]);
  EXPECT_FALSE(policy.recordedForceSingleRepair()[1]);
  EXPECT_FALSE(endpoint_state.force_single_repair);
}

// With a positive slack margin, repair can continue after TNS reaches 0. The
// fix rate is TNS based, so it must not end that margin-only repair.
TEST_F(TestResizer, TerminateProgressIgnoresFixRateWhenTnsIsZero)
{
  readVerilogAndSetup("TestResizer_SwapPinsFeedthroughModNet_pre.v",
                      /*init_default_sdc=*/true,
                      /*hierarchy=*/false);
  resizer_.initBlock();
  sta_->updateTiming(true);

  const sta::MinMax* max = sta::MinMax::max();
  sta::Pin* out1_pin = findTopPin("out1");
  ASSERT_NE(out1_pin, nullptr);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  const sta::Slack out1_base_slack
      = sta_->slack(sta_->graph()->pinLoadVertex(out1_pin), max);
  auto set_out1_slack = [&](const float slack) {
    sta_->setOutputDelay(out1_pin,
                         sta::RiseFallBoth::riseFall(),
                         clk,
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::all(),
                         /*add=*/false,
                         out1_base_slack - staTime(slack),
                         sdc);
    sta_->updateTiming(true);
  };

  MoveCommitter committer(resizer_);
  RepairSetupContext setup_context(resizer_);
  OptimizerRunConfig run_config;
  run_config.setup_slack_margin = staTime(0.10f);
  TestSetupLegacyPolicy policy(resizer_, committer, setup_context, run_config);
  ASSERT_TRUE(policy.start());

  // Past iteration 1000, on a fix-rate check interval.
  constexpr int kIteration = 1100;
  float threshold = 0.0001f;

  // TNS went from -0.20 to 0: no TNS progress left, but margin work remains.
  set_out1_slack(0.05f);
  ASSERT_EQ(sta_->totalNegativeSlack(max), 0.0f);
  float prev_tns = 0.0f;
  EXPECT_FALSE(policy.terminateProgress(
      kIteration, staTime(-0.20f), prev_tns, threshold, 0, 1, "TEST", 'a'));

  // Without a margin, TNS 0 leaves no work, so the fix rate still ends it.
  run_config.setup_slack_margin = 0.0;
  TestSetupLegacyPolicy no_margin_policy(
      resizer_, committer, setup_context, run_config);
  ASSERT_TRUE(no_margin_policy.start());
  prev_tns = 0.0f;
  EXPECT_TRUE(no_margin_policy.terminateProgress(
      kIteration, staTime(-0.20f), prev_tns, threshold, 0, 1, "TEST", 'a'));

  // A true violation that stopped improving still ends the repair.
  set_out1_slack(-0.20f);
  prev_tns = sta_->totalNegativeSlack(max);
  EXPECT_TRUE(policy.terminateProgress(
      kIteration, staTime(-0.20f), prev_tns, threshold, 0, 1, "TEST", 'a'));
}

TEST_F(TestResizer, GainBufferingBuffersOnlyNegativeSlackOutputPorts)
{
  readVerilogAndSetup("TestResizer_SwapPinsFeedthroughModNet_pre.v",
                      /*init_default_sdc=*/true,
                      /*hierarchy=*/false);

  odb::dbInst* target_db = block_->findInst("target");
  odb::dbInst* probe_db = block_->findInst("probe");
  ASSERT_NE(target_db, nullptr);
  ASSERT_NE(probe_db, nullptr);

  sta::Instance* probe_inst = db_network_->dbToSta(probe_db);
  ASSERT_NE(probe_inst, nullptr);
  sta::LibertyCell* clkbuf_x1 = sta_->network()->findLibertyCell("CLKBUF_X1");
  ASSERT_NE(clkbuf_x1, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(probe_inst, clkbuf_x1));

  // Constrain target (OR2_X1) and probe (CLKBUF_X1) to their X1 sizes so both
  // output drivers have a small maximum swappable input capacitance (~1 fF)
  // while leaving BUF_X* available for gain buffering.
  for (const char* cell_name : {"OR2_X2", "OR2_X4", "CLKBUF_X2", "CLKBUF_X3"}) {
    sta::LibertyCell* cell = sta_->network()->findLibertyCell(cell_name);
    ASSERT_NE(cell, nullptr);
    resizer_.setDontUse(cell, true);
  }

  sta::Pin* out1_pin = findTopPin("out1");
  sta::Pin* out2_pin = findTopPin("out2");
  ASSERT_NE(out1_pin, nullptr);
  ASSERT_NE(out2_pin, nullptr);
  sta::Port* out1_port = db_network_->port(out1_pin);
  sta::Port* out2_port = db_network_->port(out2_pin);
  ASSERT_NE(out1_port, nullptr);
  ASSERT_NE(out2_port, nullptr);

  // Apply the same heavy external pin load (150 fF) to both top-level output
  // ports. Make out1 timing-violating (negative slack) via output delay while
  // keeping out2 positive-slack.
  const float ext_cap = sta_->units()->capacitanceUnit()->userToSta(150.0f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->setPortExtPinCap(out1_port,
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         ext_cap,
                         sdc);
  sta_->setPortExtPinCap(out2_port,
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         ext_cap,
                         sdc);

  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta_->setOutputDelay(out1_pin,
                       sta::RiseFallBoth::riseFall(),
                       clk,
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       true,
                       staTime(0.45f),
                       sdc);
  sta_->updateTiming(true);

  const sta::MinMax* max = sta::MinMax::max();
  ASSERT_LT(sta_->slack(sta_->graph()->pinLoadVertex(out1_pin), max), 0.0f);
  ASSERT_GT(sta_->slack(sta_->graph()->pinLoadVertex(out2_pin), max), 0.0f);

  resizer_.repairDesign(/*max_wire_length=*/0.0,
                        /*slew_margin=*/0.0,
                        /*cap_margin=*/0.0,
                        /*buffer_gain=*/true,
                        /*match_cell_footprint=*/false,
                        /*reroute=*/false,
                        /*verbose=*/false);

  // The negative-slack output port (out1) should be gain-buffered with a
  // multi-stage buffer cascade, whereas the positive-slack output port (out2)
  // should remain directly driven by probe.
  EXPECT_GE(resizer_.repairDesignBufferCount(), 2);
  EXPECT_NE(block_->findInst("gain1"), nullptr);
  EXPECT_NE(block_->findInst("gain2"), nullptr);

  odb::dbBTerm* out1_bterm = block_->findBTerm("out1");
  odb::dbBTerm* out2_bterm = block_->findBTerm("out2");
  ASSERT_NE(out1_bterm, nullptr);
  ASSERT_NE(out2_bterm, nullptr);
  EXPECT_NE(findITerm(target_db, "ZN")->getNet(), out1_bterm->getNet());
  EXPECT_EQ(findITerm(probe_db, "Z")->getNet(), out2_bterm->getNet());
}

TEST_F(TestResizer,
       GainBufferingBuffersPositiveSlackOutputPortWhenDriverHasNegativeSlack)
{
  readVerilogAndSetup("TestResizer_SwapPinsFeedthroughModNet_pre.v",
                      /*init_default_sdc=*/true,
                      /*hierarchy=*/false);

  odb::dbInst* target_db = block_->findInst("target");
  odb::dbInst* probe_db = block_->findInst("probe");
  ASSERT_NE(target_db, nullptr);
  ASSERT_NE(probe_db, nullptr);

  sta::Instance* probe_inst = db_network_->dbToSta(probe_db);
  ASSERT_NE(probe_inst, nullptr);
  sta::LibertyCell* clkbuf_x1 = sta_->network()->findLibertyCell("CLKBUF_X1");
  ASSERT_NE(clkbuf_x1, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(probe_inst, clkbuf_x1));

  for (const char* cell_name : {"OR2_X2", "OR2_X4", "CLKBUF_X2", "CLKBUF_X3"}) {
    sta::LibertyCell* cell = sta_->network()->findLibertyCell(cell_name);
    ASSERT_NE(cell, nullptr);
    resizer_.setDontUse(cell, true);
  }

  // Rewire target/A1 onto probe/Z's net (out2) so probe/Z drives both the
  // positive-slack top-level output port out2 and the negative-slack internal
  // sink target/A1 (which feeds out1).
  odb::dbBTerm* out2_bterm = block_->findBTerm("out2");
  ASSERT_NE(out2_bterm, nullptr);
  odb::dbNet* out2_net = out2_bterm->getNet();
  ASSERT_NE(out2_net, nullptr);
  sta::Instance* target_inst = db_network_->dbToSta(target_db);
  ASSERT_NE(target_inst, nullptr);
  sta::LibertyPort* a1_port = findLibertyPort(target_inst, "A1");
  ASSERT_NE(a1_port, nullptr);
  sta::Pin* target_a1_pin = db_network_->findPin(target_inst, a1_port);
  ASSERT_NE(target_a1_pin, nullptr);
  sta_->disconnectPin(target_a1_pin);
  sta_->connectPin(target_inst, a1_port, db_network_->dbToSta(out2_net));

  sta::Pin* out1_pin = findTopPin("out1");
  sta::Pin* out2_pin = findTopPin("out2");
  ASSERT_NE(out1_pin, nullptr);
  ASSERT_NE(out2_pin, nullptr);
  sta::Port* out2_port = db_network_->port(out2_pin);
  ASSERT_NE(out2_port, nullptr);

  // Put a heavy 150 fF external load on out2, but keep out2 itself
  // positive-slack (output_delay = 0.0) while making out1 (downstream of
  // target/A1) negative-slack (output_delay = 0.45 ns).
  const float ext_cap = sta_->units()->capacitanceUnit()->userToSta(150.0f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta_->setPortExtPinCap(out2_port,
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         ext_cap,
                         sdc);

  sta::Clock* clk = sdc->findClock("clk");
  ASSERT_NE(clk, nullptr);
  sta_->setOutputDelay(out1_pin,
                       sta::RiseFallBoth::riseFall(),
                       clk,
                       sta::RiseFall::rise(),
                       nullptr,
                       false,
                       false,
                       sta::MinMaxAll::all(),
                       true,
                       staTime(0.45f),
                       sdc);
  sta_->updateTiming(true);

  const sta::MinMax* max = sta::MinMax::max();
  ASSERT_GT(sta_->slack(sta_->graph()->pinLoadVertex(out2_pin), max), 0.0f);
  const sta::Slack target_a1_slack_before
      = sta_->slack(sta_->graph()->pinLoadVertex(target_a1_pin), max);
  ASSERT_LT(target_a1_slack_before, 0.0f);

  resizer_.repairDesign(/*max_wire_length=*/0.0,
                        /*slew_margin=*/0.0,
                        /*cap_margin=*/0.0,
                        /*buffer_gain=*/true,
                        /*match_cell_footprint=*/false,
                        /*reroute=*/false,
                        /*verbose=*/false);
  sta_->updateTiming(true);

  // Because probe/Z has negative worst slack (via target/A1), gain buffering
  // includes out2's 150 fF load and buffers probe/Z's net, improving slack at
  // the critical internal sink target/A1.
  EXPECT_NE(findITerm(probe_db, "Z")->getNet(), out2_bterm->getNet());
  EXPECT_GT(sta_->slack(sta_->graph()->pinLoadVertex(target_a1_pin), max),
            target_a1_slack_before);
}

TEST_F(TestResizer, SizeUpSelectsActiveTransitionSkewedCell)
{
  sta::LibertyLibrary* skew_lib = loadSkewVtLibraryAndSetup();
  ASSERT_NE(skew_lib, nullptr);

  sta::LibertyCell* d1_rvt = skew_lib->findLibertyCell("SKEW_BUF_D1_RVT");
  sta::LibertyCell* skrd2_rvt = skew_lib->findLibertyCell("SKEW_BUF_SKRD2_RVT");
  sta::LibertyCell* d2_rvt = skew_lib->findLibertyCell("SKEW_BUF_D2_RVT");
  sta::LibertyCell* d3_rvt = skew_lib->findLibertyCell("SKEW_BUF_D3_RVT");
  ASSERT_NE(d1_rvt, nullptr);
  ASSERT_NE(skrd2_rvt, nullptr);
  ASSERT_NE(d2_rvt, nullptr);
  ASSERT_NE(d3_rvt, nullptr);

  sta::LibertyPort* in_port = d1_rvt->findLibertyPort("A");
  sta::LibertyPort* drvr_port = d1_rvt->findLibertyPort("Z");
  ASSERT_NE(in_port, nullptr);
  ASSERT_NE(drvr_port, nullptr);

  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  const GeneratorContext context{
      .resizer = resizer_,
      .committer = committer,
      .run_config = run_config,
      .policy_config = policy_config,
  };
  const TestSizeUpGenerator generator(context);

  const sta::Scene* scene = sta_->cmdScene();
  const sta::MinMax* max = sta::MinMax::max();
  const float load_cap = sta_->units()->capacitanceUnit()->userToSta(0.01f);

  // SKEW_BUF_SKRD2_RVT has a faster rise delay than SKEW_BUF_D1_RVT, but its
  // fall delay exceeds SKEW_BUF_D1_RVT's worst-case delay. On a rising edge,
  // transition-aware sizing picks SKEW_BUF_SKRD2_RVT. On a falling edge it must
  // skip SKEW_BUF_SKRD2_RVT (which weakens the fall edge); among the remaining
  // eligible cells the power-aware score picks SKEW_BUF_D3_RVT, whose larger
  // delay gain per unit cost beats the smaller SKEW_BUF_D2_RVT.
  sta::LibertyCell* rise_replacement
      = generator.upsizeCell(in_port,
                             sta::RiseFall::rise(),
                             drvr_port,
                             sta::RiseFall::rise(),
                             load_cap,
                             /*prev_drive=*/0.0f,
                             scene,
                             max);
  ASSERT_NE(rise_replacement, nullptr);
  EXPECT_EQ(rise_replacement, skrd2_rvt);

  sta::LibertyCell* fall_replacement
      = generator.upsizeCell(in_port,
                             sta::RiseFall::fall(),
                             drvr_port,
                             sta::RiseFall::fall(),
                             load_cap,
                             /*prev_drive=*/0.0f,
                             scene,
                             max);
  ASSERT_NE(fall_replacement, nullptr);
  EXPECT_EQ(fall_replacement, d3_rvt);

  odb::dbInst* db_inst = block_->findInst("enable_buf0");
  ASSERT_NE(db_inst, nullptr);
  sta::Instance* inst = db_network_->dbToSta(db_inst);
  ASSERT_NE(inst, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(inst, d1_rvt));
  sta_->updateTiming(true);

  RepairTargetCollector collector(&resizer_);
  collector.init(0.0f);
  sta::Vertex* endpoint = loadVertex("enable_latch/D");
  ASSERT_NE(endpoint, nullptr);
  sta::Path* path = sta_->vertexWorstSlackPath(endpoint, max);
  ASSERT_NE(path, nullptr);
  const std::vector<Target> targets
      = collector.collectPathDriverTargets(path, path->slack(sta_.get()));

  const Target* buf0_target = nullptr;
  for (const Target& target : targets) {
    if (target.driver_pin != nullptr
        && std::string(db_network_->pathName(target.driver_pin))
               == "enable_buf0/Z") {
      buf0_target = &target;
      break;
    }
  }
  ASSERT_NE(buf0_target, nullptr);

  SizeUpGenerator live_generator(context);
  std::vector<std::unique_ptr<MoveCandidate>> candidates
      = live_generator.generate(*buf0_target);
  ASSERT_EQ(candidates.size(), 1u);
  EXPECT_TRUE(candidates[0]->apply().accepted);
  EXPECT_EQ(db_network_->libertyCell(inst), skrd2_rvt);
}

TEST_F(TestResizer, SizeUpRejectsCandidateThatWeakensNonCriticalEdge)
{
  sta::LibertyLibrary* skew_lib = loadSkewVtLibraryAndSetup();
  ASSERT_NE(skew_lib, nullptr);

  sta::LibertyCell* d2_rvt = skew_lib->findLibertyCell("SKEW_BUF_D2_RVT");
  sta::LibertyCell* skrd2_rvt = skew_lib->findLibertyCell("SKEW_BUF_SKRD2_RVT");
  sta::LibertyCell* d2_lvt = skew_lib->findLibertyCell("SKEW_BUF_D2_LVT");
  sta::LibertyCell* skfd2_slvt
      = skew_lib->findLibertyCell("SKEW_BUF_SKFD2_SLVT");
  sta::LibertyCell* d3_rvt = skew_lib->findLibertyCell("SKEW_BUF_D3_RVT");
  ASSERT_NE(d2_rvt, nullptr);
  ASSERT_NE(skrd2_rvt, nullptr);
  ASSERT_NE(d2_lvt, nullptr);
  ASSERT_NE(skfd2_slvt, nullptr);
  ASSERT_NE(d3_rvt, nullptr);

  sta::LibertyPort* in_port = d2_rvt->findLibertyPort("A");
  sta::LibertyPort* drvr_port = d2_rvt->findLibertyPort("Z");
  ASSERT_NE(in_port, nullptr);
  ASSERT_NE(drvr_port, nullptr);

  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  const GeneratorContext context{
      .resizer = resizer_,
      .committer = committer,
      .run_config = run_config,
      .policy_config = policy_config,
  };
  const TestSizeUpGenerator generator(context);

  const sta::Scene* scene = sta_->cmdScene();
  const sta::MinMax* max = sta::MinMax::max();
  const int lib_ap = scene->libertyIndex(max);
  const float load_cap = sta_->units()->capacitanceUnit()->userToSta(0.01f);

  // Transition-blind weakerCellFirst orders SKEW_BUF_SKFD2_SLVT before
  // SKEW_BUF_D2_LVT (worst R 2.40 > 1.25), whereas transition-aware
  // weakerCellFirst on a falling edge orders SKEW_BUF_D2_LVT before
  // SKEW_BUF_SKFD2_SLVT (fall R 0.95 > 0.90).
  EXPECT_TRUE(generator.weakerCellFirst(skfd2_slvt, d2_lvt, "Z", lib_ap));
  EXPECT_TRUE(generator.weakerCellFirst(
      skfd2_slvt, d2_lvt, "Z", lib_ap, sta::RiseFall::rise(), max));
  EXPECT_TRUE(generator.weakerCellFirst(
      d2_lvt, skfd2_slvt, "Z", lib_ap, sta::RiseFall::fall(), max));

  // Within the same RVT class, SKEW_BUF_SKRD2_RVT improves rise drive
  // resistance (2.00 < 2.50) and rise delay relative to SKEW_BUF_D2_RVT, but
  // weakens fall drive resistance (2.05 > 2.00). SizeUp must reject it and
  // choose SKEW_BUF_D3_RVT instead.
  resizer_.setDontUse(skfd2_slvt, true);
  resizer_.setDontUse(d2_lvt, true);
  sta::LibertyCell* replacement = generator.upsizeCell(in_port,
                                                       sta::RiseFall::rise(),
                                                       drvr_port,
                                                       sta::RiseFall::rise(),
                                                       load_cap,
                                                       /*prev_drive=*/0.0f,
                                                       scene,
                                                       max);
  ASSERT_NE(replacement, nullptr);
  EXPECT_EQ(replacement, d3_rvt);

  // When SKEW_BUF_D3_RVT is marked dont_use, no legal non-weakening upsize
  // candidate in RVT remains.
  resizer_.setDontUse(d3_rvt, true);
  EXPECT_EQ(generator.upsizeCell(in_port,
                                 sta::RiseFall::rise(),
                                 drvr_port,
                                 sta::RiseFall::rise(),
                                 load_cap,
                                 /*prev_drive=*/0.0f,
                                 scene,
                                 max),
            nullptr);
}

TEST_F(TestResizer, VtSwapAdvancesOnlyToNonWeakeningEquivCells)
{
  sta::LibertyLibrary* skew_lib = loadSkewVtLibraryAndSetup();
  ASSERT_NE(skew_lib, nullptr);

  sta::LibertyCell* d2_rvt = skew_lib->findLibertyCell("SKEW_BUF_D2_RVT");
  sta::LibertyCell* d2_lvt = skew_lib->findLibertyCell("SKEW_BUF_D2_LVT");
  sta::LibertyCell* skfd2_slvt
      = skew_lib->findLibertyCell("SKEW_BUF_SKFD2_SLVT");
  ASSERT_NE(d2_rvt, nullptr);
  ASSERT_NE(d2_lvt, nullptr);
  ASSERT_NE(skfd2_slvt, nullptr);

  const sta::LibertyCellSeq equiv_cells = resizer_.getVTEquivCells(d2_rvt);
  ASSERT_EQ(equiv_cells.size(), 3u);
  EXPECT_EQ(equiv_cells[0], d2_rvt);
  EXPECT_EQ(equiv_cells[1], d2_lvt);
  EXPECT_EQ(equiv_cells[2], skfd2_slvt);

  odb::dbInst* db_inst = block_->findInst("enable_buf0");
  ASSERT_NE(db_inst, nullptr);
  sta::Instance* inst = db_network_->dbToSta(db_inst);
  ASSERT_NE(inst, nullptr);
  ASSERT_TRUE(resizer_.replaceCell(inst, d2_rvt));

  // Stepping from SKEW_BUF_D2_RVT (R_rise=2.50, R_fall=2.00) to
  // SKEW_BUF_D2_LVT (R_rise=1.25, R_fall=0.95) strengthens both edges, whereas
  // stepping further to SKEW_BUF_SKFD2_SLVT (R_rise=2.40, R_fall=0.90) would
  // weaken R_rise relative to SKEW_BUF_D2_LVT. Both checkAndMarkVTSwappable
  // and VtSwapGenerator must stop at SKEW_BUF_D2_LVT.
  std::unordered_set<sta::Instance*> not_swappable;
  sta::LibertyCell* best_cell = nullptr;
  EXPECT_TRUE(resizer_.checkAndMarkVTSwappable(inst, not_swappable, best_cell));
  EXPECT_EQ(best_cell, d2_lvt);

  MoveCommitter committer(resizer_);
  const OptimizerRunConfig run_config;
  const OptimizationPolicyConfig policy_config;
  const GeneratorContext context{
      .resizer = resizer_,
      .committer = committer,
      .run_config = run_config,
      .policy_config = policy_config,
  };
  VtSwapGenerator vt_generator(context, &not_swappable);

  sta::Pin* drvr_pin = db_network_->findPin("enable_buf0/Z");
  ASSERT_NE(drvr_pin, nullptr);
  Target target;
  target.driver_pin = drvr_pin;

  std::vector<std::unique_ptr<MoveCandidate>> candidates
      = vt_generator.generate(target);
  ASSERT_EQ(candidates.size(), 1u);
  EXPECT_TRUE(candidates[0]->apply().accepted);
  EXPECT_EQ(db_network_->libertyCell(inst), d2_lvt);

  // Once at SKEW_BUF_D2_LVT, no further VT swap should be proposed because
  // SKEW_BUF_SKFD2_SLVT weakens R_rise.
  EXPECT_FALSE(
      resizer_.checkAndMarkVTSwappable(inst, not_swappable, best_cell));
  EXPECT_TRUE(vt_generator.generate(target).empty());
}

TEST_F(TestResizer, GetVtEquivCellsDeduplicatesNonAdjacentSameVtCells)
{
  // Place BUF_X1 and BUF_X4 in the LVT category while leaving BUF_X2 in RVT,
  // and give all three the same dbMaster area so they qualify as VT-equivalent.
  // Because cellLeakage(BUF_X1) < cellLeakage(BUF_X2) < cellLeakage(BUF_X4),
  // sorting by leakage alone separates the two LVT cells with the RVT cell and
  // prevents adjacent deduplication from collapsing the duplicate LVT entry.
  odb::dbTechLayer* lvt_implant = odb::dbTechLayer::create(
      db_->getTech(), "LVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  ASSERT_NE(lvt_implant, nullptr);
  // RVT must be explicit too: a cell without an implant layer has no VT.
  odb::dbTechLayer* rvt_implant = odb::dbTechLayer::create(
      db_->getTech(), "RVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  ASSERT_NE(rvt_implant, nullptr);
  odb::dbMaster* buf_x1_master = db_->findMaster("BUF_X1");
  odb::dbMaster* buf_x2_master = db_->findMaster("BUF_X2");
  odb::dbMaster* buf_x4_master = db_->findMaster("BUF_X4");
  ASSERT_NE(buf_x1_master, nullptr);
  ASSERT_NE(buf_x2_master, nullptr);
  ASSERT_NE(buf_x4_master, nullptr);

  buf_x2_master->setWidth(buf_x1_master->getWidth());
  buf_x2_master->setHeight(buf_x1_master->getHeight());
  buf_x4_master->setWidth(buf_x1_master->getWidth());
  buf_x4_master->setHeight(buf_x1_master->getHeight());

  odb::dbBox::create(buf_x1_master, lvt_implant, 0, 0, 10, 10);
  odb::dbBox::create(buf_x2_master, rvt_implant, 0, 0, 10, 10);
  odb::dbBox::create(buf_x4_master, lvt_implant, 0, 0, 10, 10);

  readVerilogAndSetup("TestResizerMt_DelayEstimator.v");
  resizer_.initBlock();
  resizer_.runRepairSetupPreamble();

  sta::LibertyCell* buf_x1_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x1_master));
  sta::LibertyCell* buf_x2_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x2_master));
  sta::LibertyCell* buf_x4_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x4_master));
  ASSERT_NE(buf_x1_cell, nullptr);
  ASSERT_NE(buf_x2_cell, nullptr);
  ASSERT_NE(buf_x4_cell, nullptr);

  const VTCategory lvt_cat = resizer_.cellVTType(buf_x1_master);
  const VTCategory rvt_cat = resizer_.cellVTType(buf_x2_master);
  EXPECT_NE(lvt_cat, rvt_cat);
  EXPECT_EQ(lvt_cat, resizer_.cellVTType(buf_x4_master));

  const sta::LibertyCellSeq vt_equiv = resizer_.getVTEquivCells(buf_x2_cell);
  ASSERT_EQ(vt_equiv.size(), 2u);
  odb::dbMaster* first_master = db_network_->staToDb(vt_equiv[0]);
  odb::dbMaster* second_master = db_network_->staToDb(vt_equiv[1]);
  ASSERT_NE(first_master, nullptr);
  ASSERT_NE(second_master, nullptr);
  EXPECT_NE(resizer_.cellVTType(first_master),
            resizer_.cellVTType(second_master));
  EXPECT_LE(resizer_.cellLeakage(vt_equiv[0]).value_or(0.0f),
            resizer_.cellLeakage(vt_equiv[1]).value_or(0.0f));
}

TEST_F(TestResizer, GetVtEquivCellsCacheIsIndependentOfQueryOrder)
{
  // BUF_X1 and BUF_X4 share LVT while BUF_X2 is the sole RVT cell of equal
  // area. Both lists include BUF_X2, so queries must not overwrite its cache
  // entry.
  odb::dbTechLayer* lvt_implant = odb::dbTechLayer::create(
      db_->getTech(), "LVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  ASSERT_NE(lvt_implant, nullptr);
  odb::dbTechLayer* rvt_implant = odb::dbTechLayer::create(
      db_->getTech(), "RVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  ASSERT_NE(rvt_implant, nullptr);
  odb::dbMaster* buf_x1_master = db_->findMaster("BUF_X1");
  odb::dbMaster* buf_x2_master = db_->findMaster("BUF_X2");
  odb::dbMaster* buf_x4_master = db_->findMaster("BUF_X4");
  ASSERT_NE(buf_x1_master, nullptr);
  ASSERT_NE(buf_x2_master, nullptr);
  ASSERT_NE(buf_x4_master, nullptr);

  buf_x2_master->setWidth(buf_x1_master->getWidth());
  buf_x2_master->setHeight(buf_x1_master->getHeight());
  buf_x4_master->setWidth(buf_x1_master->getWidth());
  buf_x4_master->setHeight(buf_x1_master->getHeight());

  odb::dbBox::create(buf_x1_master, lvt_implant, 0, 0, 10, 10);
  odb::dbBox::create(buf_x2_master, rvt_implant, 0, 0, 10, 10);
  odb::dbBox::create(buf_x4_master, lvt_implant, 0, 0, 10, 10);

  readVerilogAndSetup("TestResizerMt_DelayEstimator.v");
  resizer_.initBlock();
  resizer_.runRepairSetupPreamble();

  sta::LibertyCell* buf_x1_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x1_master));
  sta::LibertyCell* buf_x2_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x2_master));
  sta::LibertyCell* buf_x4_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x4_master));
  ASSERT_NE(buf_x1_cell, nullptr);
  ASSERT_NE(buf_x2_cell, nullptr);
  ASSERT_NE(buf_x4_cell, nullptr);

  const sta::LibertyCellSeq cold_x2 = resizer_.getVTEquivCells(buf_x2_cell);
  const sta::LibertyCellSeq equiv_x1 = resizer_.getVTEquivCells(buf_x1_cell);
  const sta::LibertyCellSeq after_x1 = resizer_.getVTEquivCells(buf_x2_cell);
  const sta::LibertyCellSeq equiv_x4 = resizer_.getVTEquivCells(buf_x4_cell);
  const sta::LibertyCellSeq after_x4 = resizer_.getVTEquivCells(buf_x2_cell);

  EXPECT_EQ(after_x1, cold_x2);
  EXPECT_EQ(after_x4, cold_x2);
  ASSERT_EQ(equiv_x1.size(), 2u);
  EXPECT_EQ(equiv_x1[0], buf_x1_cell);
  EXPECT_EQ(equiv_x1[1], buf_x2_cell);
  ASSERT_EQ(equiv_x4.size(), 2u);
  EXPECT_EQ(equiv_x4[0], buf_x2_cell);
  EXPECT_EQ(equiv_x4[1], buf_x4_cell);
}

TEST_F(TestResizer, LibraryWithoutImplantsHasNoVtCategory)
{
  // Nangate45 has no IMPLANT layers: no cell has a VT, VT moves are off.
  readVerilogAndSetup("TestResizerMt_DelayEstimator.v");
  resizer_.initBlock();
  resizer_.runRepairSetupPreamble();

  odb::dbMaster* buf_x1_master = db_->findMaster("BUF_X1");
  ASSERT_NE(buf_x1_master, nullptr);
  EXPECT_FALSE(resizer_.cellVTType(buf_x1_master).isClassified());
  EXPECT_EQ(resizer_.vtCategoryCount(), 0);
  EXPECT_EQ(resizer_.vtCategoryCountWithDontUse(), 0);
}

TEST_F(TestResizer, UnclassifiedCellsAreExcludedFromVtSwap)
{
  // Only BUF_X1 and BUF_X2 carry implant layers.  The other buffers have no
  // VT, so they must neither form a VT category nor be VT alternatives.
  odb::dbTechLayer* lvt_implant = odb::dbTechLayer::create(
      db_->getTech(), "LVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  odb::dbTechLayer* rvt_implant = odb::dbTechLayer::create(
      db_->getTech(), "RVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  odb::dbMaster* buf_x1_master = db_->findMaster("BUF_X1");
  odb::dbMaster* buf_x2_master = db_->findMaster("BUF_X2");
  odb::dbMaster* buf_x4_master = db_->findMaster("BUF_X4");
  ASSERT_NE(buf_x1_master, nullptr);
  ASSERT_NE(buf_x2_master, nullptr);
  ASSERT_NE(buf_x4_master, nullptr);
  // Equal areas make BUF_X4 a VT alternative of BUF_X1 apart from its VT.
  buf_x2_master->setWidth(buf_x1_master->getWidth());
  buf_x4_master->setWidth(buf_x1_master->getWidth());
  odb::dbBox::create(buf_x1_master, lvt_implant, 0, 0, 10, 10);
  odb::dbBox::create(buf_x2_master, rvt_implant, 0, 0, 10, 10);

  readVerilogAndSetup("TestResizerMt_DelayEstimator.v");
  resizer_.initBlock();
  resizer_.runRepairSetupPreamble();

  EXPECT_EQ(resizer_.vtCategoryCount(), 2);
  EXPECT_EQ(resizer_.vtCategoryCountWithDontUse(), 2);
  EXPECT_FALSE(resizer_.cellVTType(buf_x4_master).isClassified());

  sta::LibertyCell* buf_x1_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x1_master));
  sta::LibertyCell* buf_x4_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x4_master));
  ASSERT_NE(buf_x1_cell, nullptr);
  ASSERT_NE(buf_x4_cell, nullptr);

  // BUF_X1 swaps to BUF_X2 only; BUF_X4 has no VT to swap from.
  const sta::LibertyCellSeq vt_equiv = resizer_.getVTEquivCells(buf_x1_cell);
  EXPECT_EQ(vt_equiv.size(), 2u);
  for (sta::LibertyCell* cell : vt_equiv) {
    EXPECT_TRUE(resizer_.cellVTType(db_network_->staToDb(cell)).isClassified())
        << cell->name();
  }
  EXPECT_TRUE(resizer_.getVTEquivCells(buf_x4_cell).empty());
}

TEST_F(TestResizer, VtAccessorsRebuildLibraryDataAfterDontUseChange)
{
  // BUF_X1 is LVT and BUF_X2 is RVT; the other buffers have no VT.
  odb::dbTechLayer* lvt_implant = odb::dbTechLayer::create(
      db_->getTech(), "LVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  odb::dbTechLayer* rvt_implant = odb::dbTechLayer::create(
      db_->getTech(), "RVT_IMPLANT", odb::dbTechLayerType::IMPLANT);
  odb::dbMaster* buf_x1_master = db_->findMaster("BUF_X1");
  odb::dbMaster* buf_x2_master = db_->findMaster("BUF_X2");
  ASSERT_NE(buf_x1_master, nullptr);
  ASSERT_NE(buf_x2_master, nullptr);
  odb::dbBox::create(buf_x1_master, lvt_implant, 0, 0, 10, 10);
  odb::dbBox::create(buf_x2_master, rvt_implant, 0, 0, 10, 10);

  readVerilogAndSetup("TestResizerMt_DelayEstimator.v");
  resizer_.initBlock();
  resizer_.runRepairSetupPreamble();
  ASSERT_EQ(resizer_.vtCategoryCount(), 2);

  sta::LibertyCell* buf_x2_cell
      = db_network_->libertyCell(db_network_->dbToSta(buf_x2_master));
  ASSERT_NE(buf_x2_cell, nullptr);

  // setDontUse() resets the library data; each accessor rebuilds it.
  resizer_.setDontUse(buf_x2_cell, true);
  EXPECT_EQ(resizer_.vtCategoryCountWithDontUse(), 2);
  resizer_.setDontUse(buf_x2_cell, true);
  EXPECT_EQ(resizer_.vtCategoryCount(), 1);

  // resetDontUse() makes RVT usable again: two usable VTs allow VT swap.
  resizer_.resetDontUse();
  EXPECT_TRUE(resizer_.canVtSwap(buf_x2_cell));
}

// Keyed by VT name for checks that do not depend on the row order.
static std::map<std::string, VTUsage> vtUsageByName(
    const std::vector<VTUsage>& usage)
{
  std::map<std::string, VTUsage> by_name;
  for (const VTUsage& vt_usage : usage) {
    by_name.emplace(vt_usage.vt_name, vt_usage);
  }
  return by_name;
}

// Puts an obstruction on the IMPLANT layer layer_name, made if missing, into
// master_name, which gives the master that VT type.
static odb::dbMaster* addImplant(odb::dbDatabase* db,
                                 const char* master_name,
                                 const char* layer_name)
{
  odb::dbTech* tech = db->getTech();
  odb::dbTechLayer* layer = tech->findLayer(layer_name);
  if (layer == nullptr) {
    layer = odb::dbTechLayer::create(
        tech, layer_name, odb::dbTechLayerType::IMPLANT);
  }
  odb::dbMaster* master = db->findMaster(master_name);
  if (layer == nullptr || master == nullptr) {
    ADD_FAILURE() << "cannot add " << layer_name << " to " << master_name;
    return nullptr;
  }
  odb::dbBox::create(master, layer, 0, 0, 10, 10);
  return master;
}

TEST_F(TestResizer, VTUsageCountsCoreCellsByVT)
{
  odb::dbMaster* buf_x1_master = addImplant(db_.get(), "BUF_X1", "LVT_IMPLANT");
  odb::dbMaster* buf_x16_master
      = addImplant(db_.get(), "BUF_X16", "HVT_IMPLANT");
  odb::dbMaster* fill_master
      = addImplant(db_.get(), "FILLCELL_X1", "LVT_IMPLANT");
  odb::dbMaster* nand_master = db_->findMaster("NAND2_X1");
  ASSERT_NE(buf_x1_master, nullptr);
  ASSERT_NE(buf_x16_master, nullptr);
  ASSERT_NE(fill_master, nullptr);
  ASSERT_NE(nand_master, nullptr);

  // 2 BUF_X1, 6 BUF_X16, and 1 NAND2_X1.
  readVerilogAndSetup("TestResizerMt_DelayEstimator.v");
  ASSERT_NE(odb::dbInst::create(block_, fill_master, "fill"), nullptr);

  const std::map<std::string, VTUsage> usage
      = vtUsageByName(resizer_.vtUsage(block_->getTopModule()));
  const std::string lvt = resizer_.cellVTType(buf_x1_master).vt_name;
  const std::string hvt = resizer_.cellVTType(buf_x16_master).vt_name;
  ASSERT_NE(lvt, hvt);
  ASSERT_EQ(usage.size(), 3u);

  // The LVT filler is not a CORE cell, so LVT holds the two BUF_X1 only.
  const VTUsage& lvt_usage = usage.at(lvt);
  EXPECT_EQ(lvt_usage.count, 2);
  EXPECT_EQ(lvt_usage.area, 2 * buf_x1_master->getArea());
  EXPECT_EQ(lvt_usage.masters.size(), 1u);
  EXPECT_EQ(lvt_usage.masters.at(buf_x1_master).count, 2);

  const VTUsage& hvt_usage = usage.at(hvt);
  EXPECT_EQ(hvt_usage.count, 6);
  EXPECT_EQ(hvt_usage.area, 6 * buf_x16_master->getArea());

  const VTUsage& no_vt_usage = usage.at("-");
  EXPECT_EQ(no_vt_usage.count, 1);
  EXPECT_EQ(no_vt_usage.area, nand_master->getArea());
  EXPECT_EQ(no_vt_usage.masters.at(nand_master).count, 1);
}

TEST_F(TestResizer, VTUsageOrdersByVtOrderThenName)
{
  odb::dbMaster* buf_x1_master = addImplant(db_.get(), "BUF_X1", "LVT_IMPLANT");
  odb::dbMaster* buf_x16_master
      = addImplant(db_.get(), "BUF_X16", "HVT_IMPLANT");
  ASSERT_NE(buf_x1_master, nullptr);
  ASSERT_NE(buf_x16_master, nullptr);

  // BUF_X1 is LVT, BUF_X16 is HVT, and NAND2_X1 has no VT.
  readVerilogAndSetup("TestResizerMt_DelayEstimator.v");
  odb::dbModule* top = block_->getTopModule();
  const std::string lvt = resizer_.cellVTType(buf_x1_master).vt_name;
  const std::string hvt = resizer_.cellVTType(buf_x16_master).vt_name;
  ASSERT_LT(hvt, lvt);

  auto names = [](const std::vector<VTUsage>& usage) {
    std::vector<std::string> vt_names;
    vt_names.reserve(usage.size());
    for (const VTUsage& vt_usage : usage) {
      vt_names.push_back(vt_usage.vt_name);
    }
    return vt_names;
  };
  using Names = std::vector<std::string>;
  EXPECT_EQ(names(resizer_.vtUsage(top)), (Names{hvt, lvt, "-"}));
  EXPECT_EQ(names(resizer_.vtUsage(top, {lvt})), (Names{lvt, hvt, "-"}));
  // Unused and repeated names are skipped; "-" moves when named.
  EXPECT_EQ(names(resizer_.vtUsage(top, {"-", "UNUSED", lvt, "-"})),
            (Names{"-", lvt, hvt}));
}

TEST_F(TestResizer, VTUsageCountsOnlyCellsUnderModule)
{
  odb::dbMaster* buf_x1_master = addImplant(db_.get(), "BUF_X1", "LVT_IMPLANT");
  odb::dbMaster* nand_master = addImplant(db_.get(), "NAND2_X1", "LVT_IMPLANT");
  odb::dbMaster* buf_x16_master
      = addImplant(db_.get(), "BUF_X16", "HVT_IMPLANT");
  odb::dbMaster* inv_master = db_->findMaster("INV_X1");
  ASSERT_NE(buf_x1_master, nullptr);
  ASSERT_NE(nand_master, nullptr);
  ASSERT_NE(buf_x16_master, nullptr);
  ASSERT_NE(inv_master, nullptr);

  // top: BUF_X1, INV_X1, u_sub
  // u_sub: BUF_X1, NAND2_X1, u_inner
  // u_sub/u_inner: BUF_X16, INV_X1
  readVerilogAndSetup("TestResizer_VTUsageHier.v");
  odb::dbModInst* sub = block_->findModInst("u_sub");
  odb::dbModInst* inner = block_->findModInst("u_sub/u_inner");
  ASSERT_NE(sub, nullptr);
  ASSERT_NE(inner, nullptr);

  const std::string lvt = resizer_.cellVTType(buf_x1_master).vt_name;
  const std::string hvt = resizer_.cellVTType(buf_x16_master).vt_name;
  ASSERT_EQ(lvt, resizer_.cellVTType(nand_master).vt_name);

  const std::map<std::string, VTUsage> top_usage
      = vtUsageByName(resizer_.vtUsage(block_->getTopModule()));
  ASSERT_EQ(top_usage.size(), 3u);
  EXPECT_EQ(top_usage.at(lvt).count, 3);
  EXPECT_EQ(top_usage.at(lvt).area,
            2 * buf_x1_master->getArea() + nand_master->getArea());
  EXPECT_EQ(top_usage.at(lvt).masters.size(), 2u);
  EXPECT_EQ(top_usage.at(lvt).masters.at(buf_x1_master).count, 2);
  EXPECT_EQ(top_usage.at(lvt).masters.at(nand_master).count, 1);
  EXPECT_EQ(top_usage.at(hvt).count, 1);
  EXPECT_EQ(top_usage.at("-").count, 2);
  EXPECT_EQ(top_usage.at("-").masters.at(inv_master).count, 2);

  // A module counts its own cells and those of its children.
  const std::map<std::string, VTUsage> sub_usage
      = vtUsageByName(resizer_.vtUsage(sub->getMaster()));
  ASSERT_EQ(sub_usage.size(), 3u);
  EXPECT_EQ(sub_usage.at(lvt).count, 2);
  EXPECT_EQ(sub_usage.at(lvt).masters.at(buf_x1_master).count, 1);
  EXPECT_EQ(sub_usage.at(lvt).masters.at(nand_master).count, 1);
  EXPECT_EQ(sub_usage.at(hvt).count, 1);
  EXPECT_EQ(sub_usage.at("-").count, 1);

  const std::map<std::string, VTUsage> inner_usage
      = vtUsageByName(resizer_.vtUsage(inner->getMaster()));
  ASSERT_EQ(inner_usage.size(), 2u);
  EXPECT_FALSE(inner_usage.contains(lvt));
  EXPECT_EQ(inner_usage.at(hvt).count, 1);
  EXPECT_EQ(inner_usage.at(hvt).area, buf_x16_master->getArea());
  EXPECT_EQ(inner_usage.at("-").count, 1);
}

TEST_F(TestResizer, VTUsageOfModuleWithoutCoreCellsIsEmpty)
{
  readVerilogAndSetup("TestResizerMt_DelayEstimator.v");
  odb::dbModule* empty = odb::dbModule::create(block_, "empty");
  ASSERT_NE(empty, nullptr);
  ASSERT_NE(odb::dbModInst::create(block_->getTopModule(), empty, "u_empty"),
            nullptr);

  EXPECT_TRUE(resizer_.vtUsage(empty).empty());
  EXPECT_NO_THROW(resizer_.reportVTUsage(empty, {}, true, true));
}

TEST_F(TestResizer, DisabledConditionalArcIgnoredInDriveResistance)
{
  readDefForTiming("remove_buffers3.def");
  resizer_.initBlock();

  odb::dbInst* gate
      = odb::dbInst::create(block_, db_->findMaster("XNOR2_X1"), "g1");
  sta::Instance* sta_gate = db_network_->dbToSta(gate);
  sta_->connectPin(sta_gate,
                   findLibertyPort(sta_gate, "A"),
                   db_network_->dbToSta(block_->findNet("in1")));
  sta_->connectPin(sta_gate,
                   findLibertyPort(sta_gate, "B"),
                   db_network_->dbToSta(block_->findNet("n1")));

  sta::Pin* b_pin = db_network_->dbToSta(gate->findITerm("B"));
  sta::Pin* zn_pin = db_network_->dbToSta(gate->findITerm("ZN"));
  const float port_res = db_network_->libertyPort(zn_pin)->driveResistance();

  sta_->updateTiming(false);
  EXPECT_FLOAT_EQ(resizer_.driveResistance(zn_pin), port_res);

  // B=1 disables B->ZN and the slower `when : "!B"` arc, leaving `when : "B"`.
  sta_->setCaseAnalysis(b_pin, sta::LogicValue::one, sta_->cmdMode());
  sta_->updateTiming(false);
  EXPECT_GT(resizer_.driveResistance(zn_pin), 0.0f);
  EXPECT_LT(resizer_.driveResistance(zn_pin), 0.6f * port_res);

  // B=0 re-enables the slower `when : "!B"` A->ZN arc.
  sta_->setCaseAnalysis(b_pin, sta::LogicValue::zero, sta_->cmdMode());
  sta_->updateTiming(false);
  EXPECT_GT(resizer_.driveResistance(zn_pin), 0.99f * port_res);
}

TEST_F(TestResizer, LibraryOutputPinsFiltersLeadingInputsAndInputOnlyCells)
{
  auto port_names = [](const std::vector<sta::LibertyPort*>& ports) {
    std::vector<std::string> names;
    names.reserve(ports.size());
    for (const sta::LibertyPort* port : ports) {
      names.emplace_back(port->name());
    }
    return names;
  };

  // BUF_X1 has leading input pin A followed by output pin Z.
  sta::LibertyCell* buf_cell = sta_->network()->findLibertyCell("BUF_X1");
  ASSERT_NE(buf_cell, nullptr);
  EXPECT_EQ(port_names(resizer_.libraryOutputPins(buf_cell)),
            (std::vector<std::string>{"Z"}));
  EXPECT_TRUE(resizer_.isSingleOutputCombinational(buf_cell));

  // FA_X1 has leading inputs (A, B, CI) followed by multiple outputs (CO, S).
  sta::LibertyCell* fa_cell = sta_->network()->findLibertyCell("FA_X1");
  ASSERT_NE(fa_cell, nullptr);
  EXPECT_EQ(port_names(resizer_.libraryOutputPins(fa_cell)),
            (std::vector<std::string>{"CO", "S"}));
  EXPECT_FALSE(resizer_.isSingleOutputCombinational(fa_cell));

  // ANTENNA_X1 has only an input pin (A); all pins are erased.
  sta::LibertyCell* antenna_cell
      = sta_->network()->findLibertyCell("ANTENNA_X1");
  ASSERT_NE(antenna_cell, nullptr);
  EXPECT_TRUE(resizer_.libraryOutputPins(antenna_cell).empty());
  EXPECT_FALSE(resizer_.isSingleOutputCombinational(antenna_cell));

  // FILLCELL_X1 has no signal pins.
  sta::LibertyCell* fill_cell = sta_->network()->findLibertyCell("FILLCELL_X1");
  ASSERT_NE(fill_cell, nullptr);
  EXPECT_TRUE(resizer_.libraryOutputPins(fill_cell).empty());
  EXPECT_FALSE(resizer_.isSingleOutputCombinational(fill_cell));
}

TEST_F(TestResizer, BalanceRowUsageClampsOutOfCoreInstances)
{
  readDefForTiming("remove_buffers3.def");
  block_->setCoreArea(odb::Rect(200, 200, 300, 300));
  resizer_.balanceRowUsage();
  EXPECT_EQ(block_->getInsts().size(), 4u);
}

TEST_F(TestResizer, SetMaxUtilizationInitializesBlock)
{
  readDefForTiming("remove_buffers3.def");
  block_->setCoreArea(odb::Rect(0, 0, 1000, 1000));
  resizer_.setMaxUtilization(0.5);
  EXPECT_GT(resizer_.maxArea(), 0.0);
  EXPECT_DOUBLE_EQ(resizer_.maxArea(), resizer_.coreArea() * 0.5);
}

TEST_F(TestResizer, IsClockCellCandidateRequiresLefMaster)
{
  sta::LibertyLibrary* lib
      = readLiberty(test_root_path_ + "cpp/TestResizerIntrinsic.lib");
  ASSERT_NE(lib, nullptr);
  EXPECT_FALSE(
      resizer_.isClockCellCandidate(lib->findLibertyCell("INTRINSIC_FAST")));
  EXPECT_TRUE(
      resizer_.isClockCellCandidate(db_network_->findLibertyCell("CLKBUF_X1")));
}

TEST_F(TestResizer, PlacementDensityTracksPlacedInstances)
{
  odb::dbSite* site = nullptr;
  for (odb::dbSite* lib_site : lib_->getSites()) {
    if (lib_site->getClass() == odb::dbSiteClass::CORE) {
      site = lib_site;
      break;
    }
  }
  ASSERT_NE(site, nullptr);
  const int site_width = site->getWidth();
  const int row_height = site->getHeight();

  // Ten rows of 100 sites, 19 x 14 microns.
  const auto make_block = [&](odb::dbChip* chip, const char* name) {
    odb::dbBlock* block = odb::dbBlock::create(chip, name);
    block->setDieArea(odb::Rect(0, 0, 100 * site_width, 10 * row_height));
    for (int row = 0; row < 10; row++) {
      odb::dbRow::create(block,
                         ("row" + std::to_string(row)).c_str(),
                         site,
                         0,
                         row * row_height,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         100,
                         site_width);
    }
    block->setCoreArea(block->computeCoreArea());
    return block;
  };
  // Tracks on metal2 to metal4, which the router sizes its gcells from.
  const auto make_tracks = [&](odb::dbBlock* block) {
    for (const char* layer_name : {"metal2", "metal3", "metal4"}) {
      odb::dbTechLayer* layer = db_->getTech()->findLayer(layer_name);
      odb::dbTrackGrid* tracks = odb::dbTrackGrid::create(block, layer);
      tracks->addGridPatternX(0, 100, layer->getPitch());
      tracks->addGridPatternY(0, 100, layer->getPitch());
    }
  };
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = make_block(chip, "top");
  make_tracks(block_);
  const odb::Rect core = block_->getCoreArea();

  // The gcells need the routing layers too.  Until they are set, there is
  // no density, for callers to do without.
  EXPECT_FALSE(resizer_.placementDensity(core).has_value());
  EXPECT_EQ(resizer_.placementDensityGrid(), nullptr);
  block_->setMaxRoutingLayer(4);

  // A buffer counts and the filler beside it does not.
  odb::dbMaster* buffer = db_->findMaster("BUF_X1");
  odb::dbMaster* filler = db_->findMaster("FILLCELL_X1");
  ASSERT_NE(buffer, nullptr);
  ASSERT_NE(filler, nullptr);
  odb::dbInst* placed = odb::dbInst::create(block_, buffer, "placed");
  placed->setLocation(core.xMin(), core.yMin());
  placed->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbInst* fill = odb::dbInst::create(block_, filler, "fill");
  fill->setLocation(core.xMin() + buffer->getWidth(), core.yMin());
  fill->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  const auto buffer_area
      = static_cast<double>(placed->getBBox()->getBox().area());

  const std::optional<PlacementDensity> density
      = resizer_.placementDensity(core);
  ASSERT_TRUE(density.has_value());
  EXPECT_EQ(density->region_area, core.area());
  EXPECT_DOUBLE_EQ(density->instance_area, buffer_area);
  // The instance area placementDensity() gives at where, which must have a
  // density.
  const auto instance_area_at = [&](const auto& where) {
    const std::optional<PlacementDensity> at = resizer_.placementDensity(where);
    EXPECT_TRUE(at.has_value());
    return at.value_or(PlacementDensity{}).instance_area;
  };

  // The grid follows the buffer to the far corner of the core, into the
  // gcell holding it there.
  placed->setLocation(core.xMax() - buffer->getWidth(),
                      core.yMax() - buffer->getHeight());
  EXPECT_DOUBLE_EQ(instance_area_at(placed->getLocation()), buffer_area);
  EXPECT_DOUBLE_EQ(instance_area_at(core), buffer_area);
  // Its queries are const, for threads to make at once.
  const PlacementDensityGrid* grid = resizer_.placementDensityGrid();
  ASSERT_NE(grid, nullptr);
  EXPECT_EQ(grid->getBinWidth(), block_->getGCellTileSize());
  EXPECT_DOUBLE_EQ(grid->getDensity(core).instance_area, buffer_area);

  // The gcells follow the routing layers, though odb has no callback for a
  // change to them: with three, the metal3 tracks alone size them.
  const int gcell = block_->getGCellTileSize();
  block_->setMaxRoutingLayer(3);
  ASSERT_NE(block_->getGCellTileSize(), gcell);
  grid = resizer_.placementDensityGrid();
  ASSERT_NE(grid, nullptr);
  EXPECT_EQ(grid->getBinWidth(), block_->getGCellTileSize());
  block_->setMaxRoutingLayer(4);

  // The grid follows the db to another block, though the first one stays.
  odb::dbChip* other_chip
      = odb::dbChip::create(db_.get(), db_->getTech(), "other");
  odb::dbBlock* other = make_block(other_chip, "other");
  other->setMaxRoutingLayer(4);
  db_->setTopChip(other_chip);
  // The gcells need tracks as well, so until they are made there is no
  // density, rather than an error from sizing the gcells.
  EXPECT_FALSE(resizer_.placementDensity(core).has_value());
  EXPECT_EQ(resizer_.placementDensityGrid(), nullptr);
  make_tracks(other);
  grid = resizer_.placementDensityGrid();
  ASSERT_NE(grid, nullptr);
  EXPECT_EQ(grid->getBlock(), other);
  EXPECT_DOUBLE_EQ(instance_area_at(core), 0);
  db_->setTopChip(chip);
  grid = resizer_.placementDensityGrid();
  ASSERT_NE(grid, nullptr);
  EXPECT_EQ(grid->getBlock(), block_);

  // odb has no callback for a new halo, so the grid sees one only once it is
  // released and built afresh.  The buffer's hard halo, a site wide, then
  // blocks the ring around it inside the core.
  placed->setHalo(site_width, site_width, site_width, site_width, false);
  resizer_.releasePlacementDensityGrid();
  const odb::Rect box = placed->getBBox()->getBox();
  const odb::Rect halo_in_core(box.xMin() - site_width,
                               box.yMin() - site_width,
                               core.xMax(),
                               core.yMax());
  const std::optional<PlacementDensity> rebuilt
      = resizer_.placementDensity(core);
  ASSERT_TRUE(rebuilt.has_value());
  EXPECT_DOUBLE_EQ(rebuilt->instance_area, buffer_area);
  EXPECT_DOUBLE_EQ(rebuilt->blocked_area,
                   static_cast<double>(halo_in_core.area() - box.area()));
}

TEST_F(TestResizer, GetSwappableCellsKeepsClockAndDataBuffersDisjoint)
{
  resizer_.makeEquivCells();
  const sta::LibertyCellSeq data_swaps
      = resizer_.getSwappableCells(db_network_->findLibertyCell("BUF_X1"));
  const sta::LibertyCellSeq clk_swaps
      = resizer_.getSwappableCells(db_network_->findLibertyCell("CLKBUF_X1"));
  EXPECT_GT(data_swaps.size(), 1u);
  EXPECT_GT(clk_swaps.size(), 1u);
  for (sta::LibertyCell* cell : data_swaps) {
    EXPECT_EQ(resizer_.getBufferUse(cell), BufferUse::DATA) << cell->name();
  }
  for (sta::LibertyCell* cell : clk_swaps) {
    EXPECT_EQ(resizer_.getBufferUse(cell), BufferUse::CLOCK) << cell->name();
  }
}

TEST_F(TestResizer, RecoverPowerRollsBackMoveAtFailedMoveThresholdLimit)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  odb::dbMaster* buf_x2 = db_->findMaster("BUF_X2");

  // 501 independent paths exceed failed_move_threshold_limit_ (500).
  constexpr int kNumPaths = 501;
  for (int i = 0; i < kNumPaths; ++i) {
    const std::string s = std::to_string(i);
    odb::dbNet* in_net = odb::dbNet::create(block_, ("in_" + s).c_str());
    odb::dbBTerm::create(in_net, ("in_" + s).c_str())
        ->setIoType(odb::dbIoType::INPUT);
    odb::dbNet* out_net = odb::dbNet::create(block_, ("out_" + s).c_str());
    odb::dbBTerm::create(out_net, ("out_" + s).c_str())
        ->setIoType(odb::dbIoType::OUTPUT);
    odb::dbInst* buf
        = odb::dbInst::create(block_, buf_x2, ("buf_" + s).c_str());
    buf->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    buf->findITerm("A")->connect(in_net);
    buf->findITerm("Z")->connect(out_net);
  }

  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  makeClock("vclk", nullptr);

  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* vclk = sdc->findClock("vclk");
  sta::Cell* top_cell = db_network_->cell(db_network_->topInstance());
  // 50 fF load: BUF_X2 -> BUF_X1 adds ~61 ps; 0.83 ns output delay on a 1 ns
  // clock leaves ~96 ps slack so downsizeCell accepts BUF_X1 while WNS drops
  // below 50% of worst_slack_before.
  for (int i = 0; i < kNumPaths; ++i) {
    const std::string s = std::to_string(i);
    setInputDelay(("in_" + s).c_str(), "vclk", 0.0f);
    const std::string out = "out_" + s;
    sta_->setPortExtPinCap(db_network_->findPort(top_cell, out),
                           sta::RiseFallBoth::riseFall(),
                           sta::MinMaxAll::all(),
                           50e-15f,
                           sdc);
    sta_->setOutputDelay(findTopPin(out.c_str()),
                         sta::RiseFallBoth::riseFall(),
                         vclk,
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::all(),
                         true,
                         staTime(0.83f),
                         sdc);
  }

  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();
  ep_.estimateWireParasitics();
  sta_->updateTiming(true);

  const sta::MinMax* max = sta::MinMax::max();
  auto wns = [&] {
    sta::Slack slack = 0.0f;
    sta::Vertex* worst = nullptr;
    sta_->worstSlack(max, slack, worst);
    return sta::delayAsFloat(slack, max, sta_.get());
  };
  const float wns_before = wns();

  EXPECT_FALSE(resizer_.recoverPower(1.0f, false, false));
  for (odb::dbInst* inst : block_->getInsts()) {
    EXPECT_EQ(inst->getMaster(), buf_x2);
  }
  sta_->updateTiming(true);
  EXPECT_NEAR(wns(), wns_before, 1e-15f);
}

TEST_F(TestResizer, RepairDesignBatchesDelaysAndTracksDirtyDrivers)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  odb::dbMaster* buf_x1 = db_->findMaster("BUF_X1");
  auto make_buf = [&](const char* name, odb::dbNet* in, odb::dbNet* out) {
    odb::dbInst* inst = odb::dbInst::create(block_, buf_x1, name);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    inst->findITerm("A")->connect(in);
    inst->findITerm("Z")->connect(out);
    return inst;
  };
  odb::dbNet* in_net = odb::dbNet::create(block_, "in");
  odb::dbBTerm::create(in_net, "in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* fan_net = odb::dbNet::create(block_, "fan");
  odb::dbInst* src = make_buf("src", in_net, fan_net);
  for (int i = 0; i < 64; ++i) {
    const std::string s = std::to_string(i);
    odb::dbNet* net = odb::dbNet::create(block_, ("n_" + s).c_str());
    make_buf(("l_" + s).c_str(), fan_net, net);
    if (i > 0) {
      odb::dbBTerm::create(net, ("o_" + s).c_str())
          ->setIoType(odb::dbIoType::OUTPUT);
    }
  }
  odb::dbNet* out_net = odb::dbNet::create(block_, "o_0");
  odb::dbBTerm::create(out_net, "o_0")->setIoType(odb::dbIoType::OUTPUT);
  odb::dbInst* stage2 = make_buf("stage2", block_->findNet("n_0"), out_net);
  // Independent clean chain whose drivers stay untouched by the forward pass
  // and downstream repairs so dirty tracking skips their reverse-pass dcalc.
  odb::dbNet* clean_in = odb::dbNet::create(block_, "clean_in");
  odb::dbBTerm::create(clean_in, "clean_in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* clean_mid = odb::dbNet::create(block_, "clean_mid");
  odb::dbNet* clean_mid2 = odb::dbNet::create(block_, "clean_mid2");
  odb::dbNet* clean_out = odb::dbNet::create(block_, "clean_out");
  odb::dbBTerm::create(clean_out, "clean_out")
      ->setIoType(odb::dbIoType::OUTPUT);
  odb::dbInst* clean_b0 = make_buf("clean_b0", clean_in, clean_mid);
  odb::dbInst* clean_b1 = make_buf("clean_b1", clean_mid, clean_mid2);
  odb::dbInst* clean_b2 = make_buf("clean_b2", clean_mid2, clean_out);
  clean_b0->setLocation(10000, 10000);
  clean_b1->setLocation(20000, 10000);
  clean_b2->setLocation(30000, 10000);
  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  makeClock("vclk", nullptr);
  setInputDelay("in", "vclk", 0.0f);
  setInputDelay("clean_in", "vclk", 0.0f);
  const float limit = staTime(0.05f);
  sta_->setSlewLimit(db_network_->cell(db_network_->topInstance()),
                     sta::MinMax::max(),
                     limit,
                     sta_->cmdMode()->sdc());
  resizer_.initBlock();
  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 5.0e6, 1.6e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 5.0e6, 1.6e-10);
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  sta_->updateTiming(true);
  sta::Vertex* load0 = sta_->graph()->pinLoadVertex(
      db_network_->dbToSta(block_->findInst("l_0")->findITerm("A")));
  ASSERT_GT(sta_->slew(load0,
                       sta::RiseFallBoth::riseFall(),
                       sta_->scenes(),
                       sta::MinMax::max()),
            limit);
  // Inject a stale slew on a clean driver (simulating incremental-STA drift
  // left by an earlier in-session command) to verify repairDesign() flushes
  // delays before snapshotting and still skips clean drivers in reverse pass.
  sta::Vertex* clean_drvr = sta_->graph()->pinDrvrVertex(
      db_network_->dbToSta(clean_b1->findITerm("Z")));
  ASSERT_NE(clean_drvr, nullptr);
  const sta::DcalcAPIndex ap
      = sta_->cmdScene()->dcalcAnalysisPtIndex(sta::MinMax::max());
  const sta::Slew orig_slew
      = sta_->graph()->slew(clean_drvr, sta::RiseFall::rise(), ap);
  sta_->graph()->setSlew(
      clean_drvr, sta::RiseFall::rise(), ap, orig_slew + staTime(0.001f));
  resizer_.repairDesign(/*max_wire_length=*/0.0,
                        /*slew_margin=*/0.0,
                        /*cap_margin=*/0.0,
                        /*buffer_gain=*/0.0,
                        /*match_cell_footprint=*/false,
                        /*reroute=*/false,
                        /*verbose=*/false);
  EXPECT_GE(RepairDesignTestPeer::skippedDelayCalcCount(resizer_), 2);
  EXPECT_TRUE(resizer_.repairDesignBufferCount() > 0
              || src->getMaster() != buf_x1);
  EXPECT_EQ(stage2->getMaster(), buf_x1);
  EXPECT_EQ(clean_b0->getMaster(), buf_x1);
  EXPECT_EQ(clean_b1->getMaster(), buf_x1);
  // Stale slew injected on clean_drvr must be flushed back to exact orig_slew.
  EXPECT_EQ(sta_->graph()->slew(clean_drvr, sta::RiseFall::rise(), ap).mean(),
            orig_slew.mean());
  sta_->findDelays();
  const size_t slew_count = sta_->graph()->slewCount();
  std::vector<sta::Vertex*> vertices;
  std::vector<sta::Slew> slews_after_rd;
  sta::VertexIterator viter(sta_->graph());
  while (viter.hasNext()) {
    sta::Vertex* v = viter.next();
    EXPECT_FALSE(v->slewAnnotated());
    vertices.push_back(v);
    for (size_t s = 0; s < slew_count; ++s) {
      slews_after_rd.push_back(sta_->graph()->slew(v, s));
    }
  }
  sta_->delaysInvalid();
  sta_->findDelays();
  for (size_t i = 0; i < vertices.size(); ++i) {
    for (size_t s = 0; s < slew_count; ++s) {
      const sta::Slew& got = slews_after_rd[i * slew_count + s];
      const sta::Slew fresh = sta_->graph()->slew(vertices[i], s);
      EXPECT_EQ(got.mean(), fresh.mean());
      EXPECT_EQ(got.meanShift(), fresh.meanShift());
      EXPECT_EQ(got.stdDev2(), fresh.stdDev2());
      EXPECT_EQ(got.skewness(), fresh.skewness());
    }
  }
}

TEST_F(TestResizer, RepairDesignRecomputesCoDriverOnMultiOutputResize)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 1000000, 100000));
  odb::dbMaster* dff_x1 = db_->findMaster("DFF_X1");
  odb::dbMaster* dff_x2 = db_->findMaster("DFF_X2");
  odb::dbMaster* buf_x1 = db_->findMaster("BUF_X1");
  odb::dbMaster* buf_x4 = db_->findMaster("BUF_X4");
  ASSERT_NE(dff_x1, nullptr);
  ASSERT_NE(dff_x2, nullptr);
  ASSERT_NE(buf_x1, nullptr);
  ASSERT_NE(buf_x4, nullptr);

  odb::dbNet* clk_net = odb::dbNet::create(block_, "clk");
  odb::dbBTerm::create(clk_net, "clk")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* d_net = odb::dbNet::create(block_, "d");
  odb::dbBTerm::create(d_net, "d")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* q_net = odb::dbNet::create(block_, "q_net");
  odb::dbNet* shared_net = odb::dbNet::create(block_, "shared_net");
  odb::dbBTerm* co_bterm = odb::dbBTerm::create(shared_net, "co_in");
  co_bterm->setIoType(odb::dbIoType::INPUT);
  odb::dbBPin* co_bpin = odb::dbBPin::create(co_bterm);
  odb::dbBox::create(
      co_bpin, block_->getTech()->findRoutingLayer(1), 0, 0, 100, 100);
  co_bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbNet* out_qn = odb::dbNet::create(block_, "out_qn");
  odb::dbBTerm::create(out_qn, "out_qn")->setIoType(odb::dbIoType::OUTPUT);

  // `ff` is placed at (200000, 0); resizing DFF_X1 -> DFF_X2 shifts its QN pin
  // geometry and triggers OdbCallBack::inDbInstSwapMasterAfter(ff) on
  // `shared_net`, marking `shared_net` invalid without deleting `co_in`'s old
  // PiElmore.
  odb::dbInst* ff = odb::dbInst::create(block_, dff_x1, "ff");
  ff->setLocation(20000, 0);
  ff->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  ff->findITerm("CK")->connect(clk_net);
  ff->findITerm("D")->connect(d_net);
  ff->findITerm("Q")->connect(q_net);
  ff->findITerm("QN")->connect(shared_net);

  // Moderate capacitive load on `ff/Q` stays under max_capacitance while
  // violating the slew limit so `repairDriverSlew` resizes `ff` DFF_X1->DFF_X2.
  for (int i = 0; i < 12; ++i) {
    odb::dbNet* out_i
        = odb::dbNet::create(block_, ("out_q" + std::to_string(i)).c_str());
    odb::dbBTerm::create(out_i, ("out_q" + std::to_string(i)).c_str())
        ->setIoType(odb::dbIoType::OUTPUT);
    odb::dbInst* ld = odb::dbInst::create(
        block_, buf_x4, ("ld" + std::to_string(i)).c_str());
    ld->setLocation(20000, 0);
    ld->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    ld->findITerm("A")->connect(q_net);
    ld->findITerm("Z")->connect(out_i);
  }

  odb::dbInst* sink_qn = odb::dbInst::create(block_, buf_x1, "sink_qn");
  sink_qn->setLocation(20000, 10000);
  sink_qn->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  sink_qn->findITerm("A")->connect(shared_net);
  sink_qn->findITerm("Z")->connect(out_qn);

  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  makeClock("clk", db_network_->dbToSta(block_->findBTerm("clk")));
  setInputDelay("d", "clk", 0.0f);
  setInputDelay("co_in", "clk", 0.0f);
  sta_->setSlewLimit(db_network_->cell(db_network_->topInstance()),
                     sta::MinMax::max(),
                     staTime(0.04f),
                     sta_->cmdMode()->sdc());
  resizer_.initBlock();

  ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 5.0e6, 1.6e-10);
  ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 5.0e6, 1.6e-10);
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  sta_->updateTiming(true);

  sta::Vertex* co_drvr = sta_->graph()->pinDrvrVertex(
      db_network_->dbToSta(block_->findBTerm("co_in")));
  sta::Vertex* ff_q
      = sta_->graph()->pinDrvrVertex(db_network_->dbToSta(ff->findITerm("Q")));
  sta::Vertex* sink_load = sta_->graph()->pinLoadVertex(
      db_network_->dbToSta(sink_qn->findITerm("A")));
  ASSERT_NE(co_drvr, nullptr);
  ASSERT_NE(ff_q, nullptr);
  ASSERT_NE(sink_load, nullptr);
  // Ensure reverse-pass visits `ff/Q` before `co_drvr`.
  ASSERT_GT(ff_q->level(), co_drvr->level());

  resizer_.repairDesign(/*max_wire_length=*/0.0,
                        /*slew_margin=*/0.0,
                        /*cap_margin=*/0.0,
                        /*buffer_gain=*/0.0,
                        /*match_cell_footprint=*/false,
                        /*reroute=*/false,
                        /*verbose=*/false);
  ASSERT_EQ(ff->getMaster(), dff_x2);

  sta::Edge* wire_edge = nullptr;
  sta::VertexOutEdgeIterator edge_iter(co_drvr, sta_->graph());
  while (edge_iter.hasNext()) {
    sta::Edge* e = edge_iter.next();
    if (e->to(sta_->graph()) == sink_load) {
      wire_edge = e;
      break;
    }
  }
  ASSERT_NE(wire_edge, nullptr);

  const sta::DcalcAPIndex ap
      = sta_->cmdScene()->dcalcAnalysisPtIndex(sta::MinMax::max());
  const float delay_after_rd = sta::delayAsFloat(sta_->graph()->arcDelay(
      wire_edge, wire_edge->timingArcSet()->arcs()[0], ap));
  sta_->graphDelayCalc()->findDelays(co_drvr);
  const float delay_fresh = sta::delayAsFloat(sta_->graph()->arcDelay(
      wire_edge, wire_edge->timingArcSet()->arcs()[0], ap));
  EXPECT_EQ(delay_after_rd, delay_fresh);
}

TEST_F(TestResizer, RepairDesignRecomputesAllDriversOnMultiDriverNet)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 1000000, 100000));
  odb::dbMaster* buf_x1 = db_->findMaster("BUF_X1");
  ASSERT_NE(buf_x1, nullptr);

  auto make_in = [&](const char* name) {
    odb::dbNet* n = odb::dbNet::create(block_, name);
    odb::dbBTerm::create(n, name)->setIoType(odb::dbIoType::INPUT);
    return n;
  };
  make_in("clk");
  odb::dbNet* in1 = make_in("in1");
  odb::dbNet* in2 = make_in("in2");
  odb::dbNet* sink_out = odb::dbNet::create(block_, "sink_out");
  MultiDriverFixture f
      = buildTwoDriverNet(in1, in2, sink_out, 0, 10000, 20000, 10000);

  for (int i = 0; i < 12; ++i) {
    odb::dbNet* out_i
        = odb::dbNet::create(block_, ("out" + std::to_string(i)).c_str());
    odb::dbBTerm::create(out_i, ("out" + std::to_string(i)).c_str())
        ->setIoType(odb::dbIoType::OUTPUT);
    makePlacedBuf(("ld" + std::to_string(i)).c_str(),
                  "BUF_X4",
                  20000,
                  10000,
                  sink_out,
                  out_i);
  }

  initRepairDesignBlock({"in1", "in2"}, 0.04f);

  sta::Vertex* d1_drvr = sta_->graph()->pinDrvrVertex(
      db_network_->dbToSta(f.d1->findITerm("Z")));
  sta::Vertex* d2_drvr = sta_->graph()->pinDrvrVertex(
      db_network_->dbToSta(f.d2->findITerm("Z")));
  ASSERT_NE(d1_drvr, nullptr);
  ASSERT_NE(d2_drvr, nullptr);
  const sta::VertexSeq drvrs = sta_->levelizedDrvrVertices();
  const auto it1 = std::ranges::find(drvrs, d1_drvr);
  const auto it2 = std::ranges::find(drvrs, d2_drvr);
  ASSERT_NE(it1, drvrs.end());
  ASSERT_NE(it2, drvrs.end());
  // Reverse pass must visit `d2` (non-dcalcDrvr, consumes parasitics_invalid_)
  // before `d1` (dcalcDrvr).
  ASSERT_LT(it1, it2);

  resizer_.repairDesign(/*max_wire_length=*/0.0,
                        /*slew_margin=*/0.0,
                        /*cap_margin=*/0.0,
                        /*buffer_gain=*/0.0,
                        /*match_cell_footprint=*/false,
                        /*reroute=*/false,
                        /*verbose=*/false);
  ASSERT_NE(f.sink->getMaster(), buf_x1);

  sta::Edge* cell_edge = findCellInEdge(d1_drvr);
  ASSERT_NE(cell_edge, nullptr);
  const sta::DcalcAPIndex ap
      = sta_->cmdScene()->dcalcAnalysisPtIndex(sta::MinMax::max());
  const float delay_after_rd = sta::delayAsFloat(sta_->graph()->arcDelay(
      cell_edge, cell_edge->timingArcSet()->arcs()[0], ap));
  sta_->graphDelayCalc()->findDelays(d1_drvr);
  const float delay_fresh = sta::delayAsFloat(sta_->graph()->arcDelay(
      cell_edge, cell_edge->timingArcSet()->arcs()[0], ap));
  EXPECT_EQ(delay_after_rd, delay_fresh);
}

namespace {

// repair_design on a synthesized netlist before placement: the broadcast net
// from d/inv fans out to every leaf instance of m.
class TestResizerUnplaced : public TestResizer
{
 protected:
  static constexpr int kMaxFanout = 10;

  // No max_fanout leaves the netlist without a fanout constraint.
  void readUnplacedFanout(const bool hierarchy,
                          const std::optional<int> max_fanout = kMaxFanout,
                          const std::string& verilog_file
                          = "TestResizer_UnplacedFanout.v")
  {
    readVerilogAndSetup(verilog_file, /*init_default_sdc=*/true, hierarchy);
    if (max_fanout) {
      sta::Cell* top_cell = db_network_->cell(db_network_->topInstance());
      sta_->setFanoutLimit(
          top_cell, sta::MinMax::max(), *max_fanout, sta_->cmdMode()->sdc());
    }
    for (odb::dbInst* inst : block_->getInsts()) {
      original_insts_.insert(inst->getName());
    }
  }

  // Spreads every instance over a grid and marks it placed.
  void placeAll()
  {
    int i = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      inst->setLocation((i % 16) * 10000, (i / 16) * 10000);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      i++;
    }
  }

  void repairDesign()
  {
    resizer_.repairDesign(/*max_wire_length=*/0.0,
                          /*slew_margin=*/0.0,
                          /*cap_margin=*/0.0,
                          /*buffer_gain=*/0.0,
                          /*match_cell_footprint=*/false,
                          /*reroute=*/false,
                          /*verbose=*/false);
  }

  float worstSlack()
  {
    sta_->updateTiming(true);
    return sta_->worstSlack(sta::MinMax::max());
  }

  std::vector<odb::dbInst*> newInsts() const
  {
    std::vector<odb::dbInst*> insts;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (!original_insts_.contains(inst->getName())) {
        insts.push_back(inst);
      }
    }
    return insts;
  }

  // Loads on the flat net driven by d/inv.
  int broadcastFanout() const
  {
    odb::dbInst* inv = block_->findInst("d/inv");
    EXPECT_NE(inv, nullptr);
    if (inv == nullptr) {
      return -1;
    }
    return findITerm(inv, "ZN")->getNet()->getITermCount() - 1;
  }

  // Loads on the flat net of the top-level input port a.
  int portFanout() const
  {
    odb::dbBTerm* port = block_->findBTerm("a");
    EXPECT_NE(port, nullptr);
    if (port == nullptr) {
      return -1;
    }
    return port->getNet()->getITermCount();
  }

  // Most loads on the output net of any instance repair_design inserted.
  int maxBufferFanout() const
  {
    int max_fanout = 0;
    for (odb::dbInst* inst : newInsts()) {
      for (odb::dbITerm* iterm : inst->getITerms()) {
        if (iterm->isOutputSignal() && iterm->getNet() != nullptr) {
          max_fanout = std::max(
              max_fanout,
              static_cast<int>(iterm->getNet()->getITermCount()) - 1);
        }
      }
    }
    return max_fanout;
  }

  void checkUnplacedRepair(const bool hierarchy)
  {
    readUnplacedFanout(hierarchy);
    ASSERT_TRUE(resizer_.isUnplacedNetlist());
    ASSERT_GT(broadcastFanout(), kMaxFanout);
    const float slack_before = worstSlack();

    repairDesign();

    const std::vector<odb::dbInst*> buffers = newInsts();
    EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
    EXPECT_EQ(buffers.size(), resizer_.repairDesignBufferCount());
    EXPECT_LE(broadcastFanout(), kMaxFanout);
    for (odb::dbInst* buffer : buffers) {
      EXPECT_FALSE(buffer->isPlaced()) << buffer->getName();
      EXPECT_FALSE(buffer->isDoNotTouch()) << buffer->getName();
    }
    EXPECT_GT(worstSlack(), slack_before);

    resizer_.removeBuffers({});
    EXPECT_TRUE(newInsts().empty());
  }

  std::unordered_set<std::string> original_insts_;
};

}  // namespace

TEST_F(TestResizerUnplaced, RepairDesignBuffersUnplacedHierarchicalNetlist)
{
  checkUnplacedRepair(/*hierarchy=*/true);
}

TEST_F(TestResizerUnplaced, RepairDesignBuffersUnplacedFlatNetlist)
{
  checkUnplacedRepair(/*hierarchy=*/false);
}

// Synthesis has already buffered and sized a netlist's nets within their
// fanout limit; gain buffering and sizing on top would lengthen their paths.
TEST_F(TestResizerUnplaced, RepairDesignLeavesUnplacedNetsWithinFanoutLimit)
{
  readUnplacedFanout(/*hierarchy=*/true, /*max_fanout=*/100);
  ASSERT_TRUE(resizer_.isUnplacedNetlist());
  std::map<std::string, std::string> masters;
  for (odb::dbInst* inst : block_->getInsts()) {
    masters[inst->getName()] = inst->getMaster()->getName();
  }

  repairDesign();

  EXPECT_EQ(resizer_.repairDesignBufferCount(), 0);
  EXPECT_TRUE(newInsts().empty());
  for (odb::dbInst* inst : block_->getInsts()) {
    EXPECT_EQ(inst->getMaster()->getName(), masters[inst->getName()])
        << inst->getName();
  }
}

// With no liberty or SDC fanout limit, the default backstop bounds the
// branching of the gain buffer tree on an unplaced netlist.
TEST_F(TestResizerUnplaced, RepairDesignBuffersUnconstrainedStdCellDriver)
{
  readUnplacedFanout(/*hierarchy=*/true, /*max_fanout=*/std::nullopt);
  ASSERT_TRUE(resizer_.isUnplacedNetlist());
  ASSERT_GT(broadcastFanout(), Resizer::kDefaultMaxFanout);

  repairDesign();

  EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
  EXPECT_LE(broadcastFanout(), Resizer::kDefaultMaxFanout);
  EXPECT_LE(maxBufferFanout(), Resizer::kDefaultMaxFanout);
}

TEST_F(TestResizerUnplaced, RepairDesignBuffersUnconstrainedInputPort)
{
  readUnplacedFanout(/*hierarchy=*/true,
                     /*max_fanout=*/std::nullopt,
                     "TestResizer_UnplacedPortFanout.v");
  ASSERT_TRUE(resizer_.isUnplacedNetlist());
  ASSERT_GT(portFanout(), Resizer::kDefaultMaxFanout);

  repairDesign();

  EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
  EXPECT_LE(portFanout(), Resizer::kDefaultMaxFanout);
  EXPECT_LE(maxBufferFanout(), Resizer::kDefaultMaxFanout);
}

// Floorplanning places the IO pins before any logic cell is placed; the
// buffers on a placed port's net stay unplaced all the same, so the netlist
// is still unplaced for the next repair_design.
TEST_F(TestResizerUnplaced, RepairDesignLeavesBuffersOfPlacedPortUnplaced)
{
  readUnplacedFanout(/*hierarchy=*/true,
                     /*max_fanout=*/std::nullopt,
                     "TestResizer_UnplacedPortFanout.v");
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  block_->setCoreArea(odb::Rect(10000, 10000, 90000, 90000));
  odb::dbBPin* bpin = odb::dbBPin::create(block_->findBTerm("a"));
  odb::dbBox::create(
      bpin, block_->getTech()->findRoutingLayer(1), 0, 50000, 100, 50100);
  bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  ASSERT_TRUE(resizer_.isUnplacedNetlist());

  repairDesign();

  EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
  for (odb::dbInst* buffer : newInsts()) {
    EXPECT_FALSE(buffer->isPlaced()) << buffer->getName();
  }
  EXPECT_TRUE(resizer_.isUnplacedNetlist());
}

TEST_F(TestResizerUnplaced, RepairDesignPlacesBuffersOnPlacedNetlist)
{
  readUnplacedFanout(/*hierarchy=*/false);
  placeAll();
  ASSERT_FALSE(resizer_.isUnplacedNetlist());

  repairDesign();

  EXPECT_GT(resizer_.repairDesignBufferCount(), 0);
  for (odb::dbInst* buffer : newInsts()) {
    EXPECT_TRUE(buffer->isPlaced()) << buffer->getName();
  }
}

TEST_F(TestResizerUnplaced, OnePlacedStdCellCountsAsPlaced)
{
  readUnplacedFanout(/*hierarchy=*/true);
  ASSERT_TRUE(resizer_.isUnplacedNetlist());
  odb::dbInst* inv = block_->findInst("d/inv");
  ASSERT_NE(inv, nullptr);
  inv->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  EXPECT_FALSE(resizer_.isUnplacedNetlist());
}

// Floorplanning places well taps before any logic cell is placed.
TEST_F(TestResizerUnplaced, PlacedWellTapLeavesNetlistUnplaced)
{
  readUnplacedFanout(/*hierarchy=*/true);
  odb::dbMaster* tap_master = db_->findMaster("TAPCELL_X1");
  ASSERT_NE(tap_master, nullptr);
  odb::dbInst* tap = odb::dbInst::create(block_, tap_master, "tap");
  tap->setPlacementStatus(odb::dbPlacementStatus::LOCKED);
  ASSERT_TRUE(tap->isPlaced());
  EXPECT_TRUE(resizer_.isUnplacedNetlist());
}

// A block with no logic standard cell has nothing to buffer by gain.
TEST_F(TestResizerUnplaced, NetlistWithoutStdCellsIsNotUnplaced)
{
  readVerilogAndSetup("TestResizer_NoStdCells.v");
  EXPECT_FALSE(resizer_.isUnplacedNetlist());
}

TEST_F(TestResizer, OrderedLoadPinVerticesSortsByLevelInVertexOrder)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  odb::dbMaster* buf_x1 = db_->findMaster("BUF_X1");
  ASSERT_NE(buf_x1, nullptr);

  odb::dbNet* in_net = odb::dbNet::create(block_, "in");
  odb::dbBTerm::create(in_net, "in")->setIoType(odb::dbIoType::INPUT);

  // Interleave two levels and non-monotonic names to confirm counting sort
  // orders by level and preserves VertexIterator order within each level.
  odb::dbNet* stage1_out = odb::dbNet::create(block_, "n_s1");
  odb::dbInst* s1_b = odb::dbInst::create(block_, buf_x1, "u_s1_b");
  s1_b->findITerm("A")->connect(in_net);
  s1_b->findITerm("Z")->connect(stage1_out);

  odb::dbInst* s2_a = odb::dbInst::create(block_, buf_x1, "u_s2_a");
  s2_a->findITerm("A")->connect(stage1_out);
  s2_a->findITerm("Z")->connect(odb::dbNet::create(block_, "n_s2"));

  odb::dbInst* s1_a = odb::dbInst::create(block_, buf_x1, "u_s1_a");
  s1_a->findITerm("A")->connect(in_net);
  s1_a->findITerm("Z")->connect(odb::dbNet::create(block_, "n_s1_a"));

  odb::dbInst* s1_c = odb::dbInst::create(block_, buf_x1, "u_s1_c");
  s1_c->findITerm("A")->connect(in_net);
  s1_c->findITerm("Z")->connect(odb::dbNet::create(block_, "n_s1_c"));

  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  sta_->ensureGraph();
  sta_->ensureLevelized();
  resizer_.initBlock();

  const std::unordered_set<const sta::Vertex*> target_loads{
      sta_->graph()->pinLoadVertex(db_network_->dbToSta(s1_b->findITerm("A"))),
      sta_->graph()->pinLoadVertex(db_network_->dbToSta(s2_a->findITerm("A"))),
      sta_->graph()->pinLoadVertex(db_network_->dbToSta(s1_a->findITerm("A"))),
      sta_->graph()->pinLoadVertex(db_network_->dbToSta(s1_c->findITerm("A"))),
  };
  sta::VertexSeq expected;
  sta::VertexIterator vertex_iter(sta_->graph());
  while (vertex_iter.hasNext()) {
    sta::Vertex* vertex = vertex_iter.next();
    if (target_loads.contains(vertex)) {
      expected.emplace_back(vertex);
    }
  }
  std::ranges::stable_sort(
      expected, {}, [](const sta::Vertex* v) { return v->level(); });

  const sta::VertexSeq loads = resizer_.orderedLoadPinVertices();
  ASSERT_EQ(loads.size(), 4u);
  EXPECT_EQ(loads, expected);
  EXPECT_EQ(loads[0]->level(), loads[2]->level());
  EXPECT_LT(loads[2]->level(), loads[3]->level());
}

// Bulk fullyRebuffer() must skip a non-DRC branch shield whose downstream
// failing sinks lose more total negative slack than the failing sibling sinks
// gain, while leaving single-net BufferMove unaffected.
TEST_F(TestResizer, FullyRebufferSkipsTnsDegradingBranchShield)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));

  odb::dbNet* clk_net = odb::dbNet::create(block_, "clk");
  odb::dbBTerm::create(clk_net, "clk")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* in_net = odb::dbNet::create(block_, "in");
  odb::dbBTerm::create(in_net, "in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* drvr_net = odb::dbNet::create(block_, "drvr_net");

  // Launch flop Q drives the high-fanout net (strong DFF_X2 so a trunk buffer
  // at Q hurts crit_load, isolating branch-shielding on the off-branch).
  odb::dbMaster* dff_x2 = db_->findMaster("DFF_X2");
  ASSERT_NE(dff_x2, nullptr);
  odb::dbInst* drvr = odb::dbInst::create(block_, dff_x2, "launch_ff");
  drvr->setLocation(0, 0);
  drvr->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  drvr->findITerm("CK")->connect(clk_net);
  drvr->findITerm("D")->connect(in_net);
  drvr->findITerm("Q")->connect(drvr_net);

  auto make_buf = [&](const char* name,
                      const char* master_name,
                      const int x,
                      const int y,
                      odb::dbNet* in_net,
                      odb::dbNet* out_net) {
    odb::dbMaster* master = db_->findMaster(master_name);
    ASSERT_NE(master, nullptr);
    odb::dbInst* inst = odb::dbInst::create(block_, master, name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    inst->findITerm("A")->connect(in_net);
    inst->findITerm("Z")->connect(out_net);
  };

  // One tight critical sink near the driver.
  odb::dbNet* crit_out = odb::dbNet::create(block_, "crit_out");
  odb::dbBTerm::create(crit_out, "crit_out")->setIoType(odb::dbIoType::OUTPUT);
  make_buf("crit_load", "BUF_X1", 2000, 0, drvr_net, crit_out);

  // Four clustered failing sinks on a nearby off-branch (within max_cap).
  constexpr int kOffLoads = 4;
  std::vector<odb::dbNet*> off_outs;
  for (int i = 0; i < kOffLoads; ++i) {
    const std::string out_name = "off_out_" + std::to_string(i);
    odb::dbNet* off_out = odb::dbNet::create(block_, out_name.c_str());
    odb::dbBTerm::create(off_out, out_name.c_str())
        ->setIoType(odb::dbIoType::OUTPUT);
    make_buf(("off_load_" + std::to_string(i)).c_str(),
             "BUF_X4",
             6000,
             6000,
             drvr_net,
             off_out);
    off_outs.push_back(off_out);
  }

  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  makeClock("clk", db_network_->dbToSta(block_->findBTerm("clk")));
  setInputDelay("in", "clk", 0.0f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clock = sdc->findClock("clk");
  auto set_out_delay = [&](const char* port, const float delay_ns) {
    sta_->setOutputDelay(findTopPin(port),
                         sta::RiseFallBoth::riseFall(),
                         clock,
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::all(),
                         true,
                         staTime(delay_ns),
                         sdc);
  };
  // Both branches fail setup; crit_out is 80 ps tighter than off_out_* (> 1
  // buffer delay) so single-net WNS buffering wants to shield off_out_*, while
  // the 4 failing off-branch sinks lose more total negative slack than the
  // single critical sibling gains.
  set_out_delay("crit_out", 1.20f);
  for (int i = 0; i < kOffLoads; ++i) {
    const std::string out_name = "off_out_" + std::to_string(i);
    set_out_delay(out_name.c_str(), 1.12f);
  }
  resizer_.initBlock();
  odb::dbTech* tech = db_->getTech();
  odb::dbTechLayer* m3 = tech->findLayer("metal3");
  ASSERT_NE(m3, nullptr);
  const double width_um
      = static_cast<double>(m3->getWidth()) / tech->getDbUnitsPerMicron();
  const double res_per_m = m3->getResistance() / width_um * 1e6;
  const double cap_per_m
      = (width_um * m3->getCapacitance() + 2 * m3->getEdgeCapacitance()) * 1e-12
        * 1e6;
  ep_.setHWireSignalRC(tech, sta_->cmdScene(), res_per_m, cap_per_m);
  ep_.setVWireSignalRC(tech, sta_->cmdScene(), res_per_m, cap_per_m);
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  sta_->updateTiming(true);

  sta::Pin* drvr_pin = db_network_->dbToSta(drvr->findITerm("Q"));
  ASSERT_LT(sta_->slack(crit_out, sta::MinMax::max()), 0.0f);
  for (odb::dbNet* off_out : off_outs) {
    ASSERT_LT(sta_->slack(off_out, sta::MinMax::max()), 0.0f);
  }
  const size_t init_insts = block_->getInsts().size();

  // Bulk fullyRebuffer() must skip the TNS-degrading branch shield.
  resizer_.fullyRebuffer(drvr_pin);
  EXPECT_EQ(block_->getInsts().size(), init_insts);

  // Single-net rebufferNet() (outside fullyRebuffer) is not blocked by the
  // bulk guard and still shields the off-branch to improve critical-pin WNS.
  resizer_.rebuffer().rebufferNet(drvr_pin);
  EXPECT_GT(block_->getInsts().size(), init_insts);
}

// Bulk fullyRebuffer() must still insert buffers when skipping a branch shield
// would leave a max-capacitance DRC violation on the driver.
TEST_F(TestResizer, FullyRebufferPreservesDrcRequiredBranchShield)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));

  odb::dbNet* clk_net = odb::dbNet::create(block_, "clk");
  odb::dbBTerm::create(clk_net, "clk")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* in_net = odb::dbNet::create(block_, "in");
  odb::dbBTerm::create(in_net, "in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* drvr_net = odb::dbNet::create(block_, "drvr_net");

  odb::dbMaster* dff_x1 = db_->findMaster("DFF_X1");
  ASSERT_NE(dff_x1, nullptr);
  odb::dbInst* drvr = odb::dbInst::create(block_, dff_x1, "launch_ff");
  drvr->setLocation(0, 0);
  drvr->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  drvr->findITerm("CK")->connect(clk_net);
  drvr->findITerm("D")->connect(in_net);
  drvr->findITerm("Q")->connect(drvr_net);

  auto make_buf = [&](const char* name,
                      const char* master_name,
                      const int x,
                      const int y,
                      odb::dbNet* in_net,
                      odb::dbNet* out_net) {
    odb::dbMaster* master = db_->findMaster(master_name);
    ASSERT_NE(master, nullptr);
    odb::dbInst* inst = odb::dbInst::create(block_, master, name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    inst->findITerm("A")->connect(in_net);
    inst->findITerm("Z")->connect(out_net);
  };

  odb::dbNet* crit_out = odb::dbNet::create(block_, "crit_out");
  odb::dbBTerm::create(crit_out, "crit_out")->setIoType(odb::dbIoType::OUTPUT);
  make_buf("crit_load", "BUF_X1", 2000, 0, drvr_net, crit_out);

  // Large off-branch capacitance exceeding DFF_X1 max_cap (~60 fF on NG45).
  constexpr int kHeavyLoads = 16;
  for (int i = 0; i < kHeavyLoads; ++i) {
    const std::string out_name = "heavy_out_" + std::to_string(i);
    odb::dbNet* heavy_out = odb::dbNet::create(block_, out_name.c_str());
    odb::dbBTerm::create(heavy_out, out_name.c_str())
        ->setIoType(odb::dbIoType::OUTPUT);
    make_buf(("heavy_load_" + std::to_string(i)).c_str(),
             "BUF_X8",
             6000,
             6000,
             drvr_net,
             heavy_out);
  }

  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  makeClock("clk", db_network_->dbToSta(block_->findBTerm("clk")));
  setInputDelay("in", "clk", 0.0f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clock = sdc->findClock("clk");
  auto set_out_delay = [&](const char* port, const float delay_ns) {
    sta_->setOutputDelay(findTopPin(port),
                         sta::RiseFallBoth::riseFall(),
                         clock,
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::all(),
                         true,
                         staTime(delay_ns),
                         sdc);
  };
  set_out_delay("crit_out", 0.90f);
  for (int i = 0; i < kHeavyLoads; ++i) {
    const std::string out_name = "heavy_out_" + std::to_string(i);
    set_out_delay(out_name.c_str(), 0.885f);
  }
  resizer_.initBlock();
  odb::dbTech* tech = db_->getTech();
  odb::dbTechLayer* m3 = tech->findLayer("metal3");
  ASSERT_NE(m3, nullptr);
  const double width_um
      = static_cast<double>(m3->getWidth()) / tech->getDbUnitsPerMicron();
  const double res_per_m = m3->getResistance() / width_um * 1e6;
  const double cap_per_m
      = (width_um * m3->getCapacitance() + 2 * m3->getEdgeCapacitance()) * 1e-12
        * 1e6;
  ep_.setHWireSignalRC(tech, sta_->cmdScene(), res_per_m, cap_per_m);
  ep_.setVWireSignalRC(tech, sta_->cmdScene(), res_per_m, cap_per_m);
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  sta_->updateTiming(true);

  sta::Pin* drvr_pin = db_network_->dbToSta(drvr->findITerm("Q"));
  const size_t init_insts = block_->getInsts().size();
  resizer_.fullyRebuffer(drvr_pin);
  EXPECT_GT(block_->getInsts().size(), init_insts);
}

// Verify branchTnsLoss() sums per-sink candidate slacks (including internal
// node delays) rather than multiplying worst-sink loss by stale failing counts,
// matching the [1, 50, 50, 50] ps mixed-slack case.
TEST_F(TestResizer, FullyRebufferBranchTnsLossUsesCandidateSinkSlacks)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));

  odb::dbNet* clk_net = odb::dbNet::create(block_, "clk");
  odb::dbBTerm::create(clk_net, "clk")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* in_net = odb::dbNet::create(block_, "in");
  odb::dbBTerm::create(in_net, "in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* drvr_net = odb::dbNet::create(block_, "drvr_net");

  odb::dbMaster* dff_x1 = db_->findMaster("DFF_X1");
  ASSERT_NE(dff_x1, nullptr);
  odb::dbInst* drvr = odb::dbInst::create(block_, dff_x1, "launch_ff");
  drvr->setLocation(0, 0);
  drvr->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  drvr->findITerm("CK")->connect(clk_net);
  drvr->findITerm("D")->connect(in_net);
  drvr->findITerm("Q")->connect(drvr_net);

  odb::dbMaster* buf_x4 = db_->findMaster("BUF_X4");
  ASSERT_NE(buf_x4, nullptr);
  std::vector<sta::Pin*> load_pins;
  for (int i = 0; i < 4; ++i) {
    const std::string out_name = "out_" + std::to_string(i);
    odb::dbNet* out_net = odb::dbNet::create(block_, out_name.c_str());
    odb::dbBTerm::create(out_net, out_name.c_str())
        ->setIoType(odb::dbIoType::OUTPUT);
    odb::dbInst* inst = odb::dbInst::create(
        block_, buf_x4, ("load_" + std::to_string(i)).c_str());
    inst->setLocation(6000, 6000);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    inst->findITerm("A")->connect(drvr_net);
    inst->findITerm("Z")->connect(out_net);
    load_pins.push_back(db_network_->dbToSta(inst->findITerm("A")));
  }

  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  makeClock("clk", db_network_->dbToSta(block_->findBTerm("clk")));
  resizer_.initBlock();

  auto make_load = [&](sta::Pin* pin, const double slack_s) {
    auto load = std::make_shared<BufferedNet>(BufferedNetType::load,
                                              odb::Point(6000, 6000),
                                              pin,
                                              sta_->cmdScene(),
                                              &resizer_);
    load->setSlack(FixedDelay(slack_s, &resizer_));
    load->setSlackTransition(sta::RiseFallBoth::riseFall());
    load->setFailingSinkCount(1);  // Simulate stale original_tree count.
    return load;
  };
  auto l0 = make_load(load_pins[0], 1e-12);
  auto l1 = make_load(load_pins[1], 50e-12);
  auto l2 = make_load(load_pins[2], 50e-12);
  auto l3 = make_load(load_pins[3], 50e-12);
  auto j01 = std::make_shared<BufferedNet>(
      BufferedNetType::junction, odb::Point(6000, 6000), l0, l1, &resizer_);
  auto j23 = std::make_shared<BufferedNet>(
      BufferedNetType::junction, odb::Point(6000, 6000), l2, l3, &resizer_);
  auto root = std::make_shared<BufferedNet>(
      BufferedNetType::junction, odb::Point(6000, 6000), j01, j23, &resizer_);
  // delta = max_gain (2 ps) - buf_d (6 ps) = -4 ps. Only l0 (+1 ps -> -3 ps)
  // crosses zero; l1..l3 remain at +46 ps, so exact loss is 3 ps (not 4 * 3).
  EXPECT_NEAR(RebufferTestPeer::branchTnsLoss(root, 0.0, -4e-12), 3e-12, 1e-13);

  // An internal buffer node delaying the subtree by 2 ps shifts l0 to -1 ps
  // (already failing, losing full 4 ps) while l1..l3 stay at +48 ps -> +44 ps.
  auto delayed = std::make_shared<BufferedNet>(
      BufferedNetType::buffer,
      odb::Point(6000, 6000),
      db_network_->libertyCell(db_network_->dbToSta(buf_x4)),
      root,
      sta_->cmdScene(),
      &resizer_,
      &ep_);
  delayed->setDelay(FixedDelay(2e-12, &resizer_));
  EXPECT_NEAR(
      RebufferTestPeer::branchTnsLoss(delayed, 0.0, -4e-12), 4e-12, 1e-13);
}

// Verify the bulk TNS guard accumulates upstream resistance along the actual
// tree path rather than driver-to-option Manhattan distance, preserving a
// net-speedup repeater on a non-monotone detoured Steiner branch.
TEST_F(TestResizer, FullyRebufferTracksUpstreamTreeResistanceOnDetouredPath)
{
  odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
  block_ = odb::dbBlock::create(chip, "top");
  block_->setDefUnits(db_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 500000, 500000));

  odb::dbNet* clk_net = odb::dbNet::create(block_, "clk");
  odb::dbBTerm::create(clk_net, "clk")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* in_net = odb::dbNet::create(block_, "in");
  odb::dbBTerm::create(in_net, "in")->setIoType(odb::dbIoType::INPUT);
  odb::dbNet* drvr_net = odb::dbNet::create(block_, "drvr_net");

  odb::dbMaster* dff_x1 = db_->findMaster("DFF_X1");
  ASSERT_NE(dff_x1, nullptr);
  odb::dbInst* drvr = odb::dbInst::create(block_, dff_x1, "launch_ff");
  drvr->setLocation(0, 0);
  drvr->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  drvr->findITerm("CK")->connect(clk_net);
  drvr->findITerm("D")->connect(in_net);
  drvr->findITerm("Q")->connect(drvr_net);

  auto make_load_inst = [&](const char* name,
                            const char* master_name,
                            const int x,
                            const int y) -> sta::Pin* {
    odb::dbMaster* master = db_->findMaster(master_name);
    EXPECT_NE(master, nullptr);
    const std::string out_name = std::string(name) + "_out";
    odb::dbNet* out_net = odb::dbNet::create(block_, out_name.c_str());
    odb::dbBTerm::create(out_net, out_name.c_str())
        ->setIoType(odb::dbIoType::OUTPUT);
    odb::dbInst* inst = odb::dbInst::create(block_, master, name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    inst->findITerm("A")->connect(drvr_net);
    inst->findITerm("Z")->connect(out_net);
    return db_network_->dbToSta(inst->findITerm("A"));
  };

  // Passing sibling loads so n_sib_fail == 0: any candidate buffer whose
  // max_gain < buf_d is skipped by the TNS guard, while a net-speedup repeater
  // (max_gain >= buf_d) must be preserved.
  sta::Pin* far_sib_pin = make_load_inst("far_sib", "BUF_X1", 200000, 0);
  sta::Pin* near_sib_pin = make_load_inst("near_sib", "BUF_X1", 2000, 0);
  std::vector<sta::Pin*> detour_pins;
  for (int i = 0; i < 4; ++i) {
    detour_pins.push_back(make_load_inst(
        ("detour_load_" + std::to_string(i)).c_str(), "BUF_X4", 2000, 0));
  }

  sta_->postReadDb(db_.get());
  sta_->postReadDef(block_);
  makeClock("clk", db_network_->dbToSta(block_->findBTerm("clk")));
  setInputDelay("in", "clk", 0.0f);
  sta::Sdc* sdc = sta_->cmdMode()->sdc();
  sta::Clock* clock = sdc->findClock("clk");
  auto set_out_delay = [&](const char* port, const float delay_ns) {
    sta_->setOutputDelay(findTopPin(port),
                         sta::RiseFallBoth::riseFall(),
                         clock,
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::all(),
                         true,
                         staTime(delay_ns),
                         sdc);
  };
  // Passing siblings (loose output delay -> n_sib_fail == 0) and failing
  // detoured cluster (tight output delay -> net_neg_loss > 0 unless
  // max_gain >= buf_d).
  set_out_delay("far_sib_out", 0.10f);
  set_out_delay("near_sib_out", 0.10f);
  for (int i = 0; i < 4; ++i) {
    set_out_delay(("detour_load_" + std::to_string(i) + "_out").c_str(), 0.90f);
  }
  resizer_.initBlock();
  odb::dbTech* tech = db_->getTech();
  // Wire RC where 199 um tree path gives ~3 kOhm upstream resistance (making
  // buffering the 4-load cluster a net speedup), while the 1 um driver-to-node
  // Manhattan distance only gives ~15 Ohm (which would falsely underestimate
  // r_up and cause the guard to reject the repeater).
  ep_.setHWireSignalRC(tech, sta_->cmdScene(), 1.5e7, 1.0e-10);
  ep_.setVWireSignalRC(tech, sta_->cmdScene(), 1.5e7, 1.0e-10);
  ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  sta_->updateTiming(true);

  // Build a non-monotone Steiner tree:
  //   root (0,0) -> far_junc (200000,0) -> near_junc (2000,0) -> dcluster
  // Manhattan distance from root to near_junc is 1 um, while tree length is
  // 199 um (100 um east + 99 um back west).
  auto make_bnet_load = [&](sta::Pin* pin, const odb::Point loc, double s) {
    auto n = std::make_shared<BufferedNet>(
        BufferedNetType::load, loc, pin, sta_->cmdScene(), &resizer_);
    n->setSlack(FixedDelay(s, &resizer_));
    n->setSlackTransition(sta::RiseFallBoth::riseFall());
    return n;
  };
  auto far_sib = make_bnet_load(far_sib_pin, odb::Point(200000, 0), 500e-12);
  auto near_sib = make_bnet_load(near_sib_pin, odb::Point(2000, 0), 500e-12);
  auto d0 = make_bnet_load(detour_pins[0], odb::Point(2000, 0), -50e-12);
  auto d1 = make_bnet_load(detour_pins[1], odb::Point(2000, 0), -50e-12);
  auto d2 = make_bnet_load(detour_pins[2], odb::Point(2000, 0), -50e-12);
  auto d3 = make_bnet_load(detour_pins[3], odb::Point(2000, 0), -50e-12);
  auto dj01 = std::make_shared<BufferedNet>(
      BufferedNetType::junction, odb::Point(2000, 0), d0, d1, &resizer_);
  auto dj23 = std::make_shared<BufferedNet>(
      BufferedNetType::junction, odb::Point(2000, 0), d2, d3, &resizer_);
  auto dcluster = std::make_shared<BufferedNet>(
      BufferedNetType::junction, odb::Point(2000, 0), dj01, dj23, &resizer_);
  // Wire stub under near_junc so insertBufferOptions() runs at (2000, 0).
  auto d_stub = std::make_shared<BufferedNet>(BufferedNetType::wire,
                                              odb::Point(2000, 0),
                                              BufferedNet::null_layer,
                                              dcluster,
                                              sta_->cmdScene(),
                                              &resizer_,
                                              &ep_);
  auto near_junc = std::make_shared<BufferedNet>(BufferedNetType::junction,
                                                 odb::Point(2000, 0),
                                                 near_sib,
                                                 d_stub,
                                                 &resizer_);
  // Detour leg from (200000, 0) back west to near_junc (2000, 0).
  auto detour_leg = std::make_shared<BufferedNet>(BufferedNetType::wire,
                                                  odb::Point(200000, 0),
                                                  BufferedNet::null_layer,
                                                  near_junc,
                                                  sta_->cmdScene(),
                                                  &resizer_,
                                                  &ep_);
  auto far_junc = std::make_shared<BufferedNet>(BufferedNetType::junction,
                                                odb::Point(200000, 0),
                                                far_sib,
                                                detour_leg,
                                                &resizer_);
  // Trunk leg from driver (0, 0) east to far_junc (200000, 0).
  auto root = std::make_shared<BufferedNet>(BufferedNetType::wire,
                                            odb::Point(0, 0),
                                            BufferedNet::null_layer,
                                            far_junc,
                                            sta_->cmdScene(),
                                            &resizer_,
                                            &ep_);

  sta::Pin* drvr_pin = db_network_->dbToSta(drvr->findITerm("Q"));
  BufferedNetPtr chosen = RebufferTestPeer::bufferForTimingInFullyRebuffer(
      resizer_.rebuffer(), root, drvr_pin, sta_->cmdScene());
  ASSERT_NE(chosen, nullptr);
  std::function<bool(const BufferedNetPtr&)> has_buf_at_detour
      = [&](const BufferedNetPtr& n) -> bool {
    if (!n) {
      return false;
    }
    if (n->type() == BufferedNetType::buffer
        && n->location() == odb::Point(2000, 0)) {
      return true;
    }
    if (n->type() == BufferedNetType::junction) {
      return has_buf_at_detour(n->ref()) || has_buf_at_detour(n->ref2());
    }
    if (n->type() == BufferedNetType::load) {
      return false;
    }
    return has_buf_at_detour(n->ref());
  };
  EXPECT_TRUE(has_buf_at_detour(chosen));
}

}  // namespace rsz

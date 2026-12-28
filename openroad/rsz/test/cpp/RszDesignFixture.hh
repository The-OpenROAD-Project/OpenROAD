// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ant/AntennaChecker.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/FuncExpr.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "stt/SteinerTreeBuilder.h"
#include "tst/fixture.h"
#include "tst/loaded_design.h"
#include "utl/Logger.h"
#include "utl/ServiceRegistry.h"

namespace rsz {

// Loads one of the placed DEF or Verilog designs of rsz/test, constrains it
// from C++ and offers what the repair tests assert on: slack, cell usage and
// the logic function of the netlist.
class RszDesignFixture : public tst::Fixture
{
 public:
  // Key: Output port or register input pin name. Value: Its value under 64
  // random input vectors, one per bit.
  using LogicSignature = std::map<std::string, uint64_t>;

  // The arguments of Resizer::repairSetup(), with the Tcl command defaults.
  struct SetupArgs
  {
    std::string phases = {};
    std::vector<MoveType> sequence = {};
    double setup_margin = 0.0;
    double repair_tns = 1.0;
    int max_passes = 10000;
    int max_iterations = -1;
    int max_repairs_per_pass = 1;
    bool verbose = false;
    bool skip_pin_swap = false;
    bool skip_gate_cloning = false;
    bool skip_size_down_fanout = false;
    bool skip_buffering = false;
    bool skip_buffer_removal = false;
    bool skip_buffer_to_inverters = false;
    bool skip_shannon_mux = false;
    bool skip_last_gasp = false;
    bool skip_vt_swap = false;
    bool skip_crit_vt_swap = false;
    std::string path_group = {};
    RepairEffort effort = RepairEffort::kHigh;
    int profile_mode = 0;
    std::string profile_dir = {};
  };

 protected:
  static constexpr const char* kTestDir = "_main/openroad/rsz/test/";

  RszDesignFixture()
      : stt_(&logger_),
        service_registry_(&logger_),
        dp_(db_.get(), &logger_),
        ant_(db_.get(), &logger_),
        grt_(&logger_,
             &service_registry_,
             &stt_,
             db_.get(),
             sta_.get(),
             &ant_,
             &dp_),
        ep_(&logger_, &service_registry_, db_.get(), sta_.get(), &stt_, &grt_),
        resizer_(&logger_, db_.get(), sta_.get(), &stt_, &grt_, &dp_, &ep_)
  {
    db_->setLogger(&logger_);
    network_ = sta_->getDbNetwork();
  }

  static std::string testFile(const std::string& name)
  {
    return kTestDir + name;
  }

  // === Libraries ============================================================

  void loadNangate45()
  {
    readLiberty(testFile("Nangate45/Nangate45_typ.lib"));
    lib_ = loadTechAndLib(
        "Nangate45", "Nangate45", testFile("Nangate45/Nangate45.lef"));
    // The metal3 values of Nangate45.rc, in ohm/m and F/m.
    wire_res_ = 3.574e6;
    wire_cap_ = 7.516e-11;
  }

  // Nangate45 with a fast scene, the command scene, and a slow scene.
  void loadNangate45FastSlow()
  {
    sta_->makeScene("fast", "default", {}, {}, "", "");
    sta_->makeScene("slow", "default", {}, {}, "", "");
    sta::Scene* fast = sta_->findScene("fast");
    sta_->setCmdScene(fast);
    readLiberty(testFile("Nangate45/Nangate45_fast.lib"), fast);
    readLiberty(testFile("Nangate45/Nangate45_slow.lib"),
                sta_->findScene("slow"));
    lib_ = loadTechAndLib(
        "Nangate45", "Nangate45", testFile("Nangate45/Nangate45.lef"));
    wire_res_ = 3.574e6;
    wire_cap_ = 7.516e-11;
  }

  void loadSky130hd()
  {
    readLiberty(testFile("sky130hd/sky130hd_tt.lib"));
    // The tech LEF also defines the sites, which need a library.
    loadTechAndLib(
        "sky130hd", "sky130hd_sites", testFile("sky130hd/sky130hd.tlef"));
    lib_ = loadLibaryLef(
        db_->getTech(), "sky130hd", testFile("sky130hd/sky130hd_std_cell.lef"));
    // The met2 values of sky130hd.rc.
    wire_res_ = 8.929e5;
    wire_cap_ = 1.36233e-10;
  }

  // ASAP7 with its regular (R), low (L) and super low (SL) VT flavors.
  void loadAsap7(const std::vector<std::string>& cell_groups
                 = {"AO", "INVBUF", "OA", "SIMPLE", "SEQ"})
  {
    for (const std::string vt : {"RVT", "LVT", "SLVT"}) {
      for (const std::string& group : cell_groups) {
        const std::string date = group == "INVBUF" ? "220122.lib.gz"
                                 : group == "SEQ"  ? "220123.lib"
                                                   : "211120.lib.gz";
        readLiberty(testFile("asap7/asap7sc7p5t_" + group + "_" + vt
                             + "_FF_nldm_" + date));
      }
    }
    odb::dbTech* tech
        = loadTechLef("asap7", testFile("asap7/asap7_tech_1x_201209.lef"));
    for (const std::string vt : {"R", "L", "SL"}) {
      odb::dbLib* lib = loadLibaryLef(
          tech,
          ("asap7_" + vt).c_str(),
          testFile("asap7/asap7sc7p5t_28_" + vt + "_1x_220121a.lef"));
      lib_ = lib_ == nullptr ? lib : lib_;
    }
    // The set_wire_rc -signal values of asap7/setRC.tcl.
    wire_res_ = 3.23151e7;
    wire_cap_ = 1.73323e-10;
  }

  // === Designs ==============================================================

  void readDefDesign(const std::string& def_file)
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    odb::defin def_reader(db_.get(), &logger_, odb::defin::DEFAULT);
    std::vector<odb::dbLib*> search_libs;
    for (odb::dbLib* lib : db_->getLibs()) {
      search_libs.push_back(lib);
    }
    def_reader.readChip(
        search_libs, getFilePath(testFile(def_file)).c_str(), chip);
    block_ = chip->getBlock();
    ASSERT_NE(block_, nullptr);
    sta_->postReadDef(block_);
  }

  void readVerilogDesign(const std::string& verilog_file,
                         const char* top,
                         const bool hierarchy)
  {
    block_ = tst::readVerilogAndLink(getFilePath(testFile(verilog_file)),
                                     top,
                                     hierarchy,
                                     db_.get(),
                                     sta_.get(),
                                     &logger_,
                                     lib_);
  }

  // read_verilog, link_design -hier and read_def -floorplan_initialize
  void readPlacedHierDesign(const std::string& verilog_file,
                            const char* top,
                            const std::string& def_file)
  {
    readVerilogDesign(verilog_file, top, /*hierarchy=*/true);
    odb::defin def_reader(db_.get(), &logger_, odb::defin::FLOORPLAN);
    std::vector<odb::dbLib*> search_libs;
    for (odb::dbLib* lib : db_->getLibs()) {
      search_libs.push_back(lib);
    }
    def_reader.readChip(
        search_libs, getFilePath(testFile(def_file)).c_str(), db_->getChip());
    sta_->postReadDef(block_);
  }

  // An empty block of the given size to build a netlist in by hand.
  void makeEmptyDesign(const int width_um, const int height_um)
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip, "top");
    block_->setDefUnits(db_->getTech()->getLefUnits());
    const int dbu = db_->getTech()->getDbUnitsPerMicron();
    block_->setDieArea(odb::Rect(0, 0, width_um * dbu, height_um * dbu));
    block_->setCoreArea(odb::Rect(0, 0, width_um * dbu, height_um * dbu));
    sta_->postReadDef(block_);
  }

  odb::dbNet* net(const std::string& name)
  {
    odb::dbNet* net = block_->findNet(name.c_str());
    return net != nullptr ? net : odb::dbNet::create(block_, name.c_str());
  }

  odb::dbBTerm* makePort(const std::string& name,
                         const odb::dbIoType io_type,
                         const int x_um = 0,
                         const int y_um = 0)
  {
    odb::dbBTerm* bterm = odb::dbBTerm::create(net(name), name.c_str());
    bterm->setIoType(io_type);
    const int dbu = db_->getTech()->getDbUnitsPerMicron();
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbBox::create(bpin,
                       db_->getTech()->findRoutingLayer(3),
                       x_um * dbu,
                       y_um * dbu,
                       (x_um * dbu) + 100,
                       (y_um * dbu) + 100);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return bterm;
  }

  // Key of `pins`: Master pin name. Value: Name of the net to connect.
  odb::dbInst* makeCell(const std::string& name,
                        const char* master_name,
                        const int x_um,
                        const int y_um,
                        const std::map<std::string, std::string>& pins)
  {
    odb::dbMaster* master = db_->findMaster(master_name);
    EXPECT_NE(master, nullptr) << master_name;
    odb::dbInst* inst = odb::dbInst::create(block_, master, name.c_str());
    const int dbu = db_->getTech()->getDbUnitsPerMicron();
    inst->setLocation(x_um * dbu, y_um * dbu);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    for (const std::pair<const std::string, std::string>& pin : pins) {
      inst->findITerm(pin.first.c_str())->connect(net(pin.second));
    }
    return inst;
  }

  // === Constraints ==========================================================

  float userTime(const double value) const
  {
    return sta_->units()->timeUnit()->userToSta(value);
  }

  float userCap(const double value) const
  {
    return sta_->units()->capacitanceUnit()->userToSta(value);
  }

  // create_clock -name <clock_name> -period <period> <port_name>
  sta::Clock* makeClock(const char* port_name,
                        const double period,
                        const char* clock_name = "clk",
                        const bool propagated = false)
  {
    sta::PinSet pins(network_);
    pins.insert(network_->findPin(port_name));
    const float sta_period = userTime(period);
    sta_->makeClock(clock_name,
                    pins,
                    /*add_to_pins=*/false,
                    sta_period,
                    {0, sta_period / 2},
                    /*comment=*/"",
                    sta_->cmdMode());
    sta::Clock* clock = sta_->cmdMode()->sdc()->findClock(clock_name);
    if (propagated) {
      sta_->setPropagatedClock(clock, sta_->cmdMode());
    }
    return clock;
  }

  // set_input_delay and set_output_delay on every data port.
  void setIoDelays(sta::Clock* clock,
                   const double input_delay,
                   const double output_delay)
  {
    sta::Sdc* sdc = sta_->cmdMode()->sdc();
    for (odb::dbBTerm* bterm : block_->getBTerms()) {
      sta::Pin* pin = network_->dbToSta(bterm);
      if (bterm->getSigType().isSupply() || sdc->isClock(pin)) {
        continue;
      }
      if (bterm->getIoType() == odb::dbIoType::INPUT) {
        sta_->setInputDelay(pin,
                            sta::RiseFallBoth::riseFall(),
                            clock,
                            sta::RiseFall::rise(),
                            /*ref_pin=*/nullptr,
                            /*source_latency_included=*/false,
                            /*network_latency_included=*/false,
                            sta::MinMaxAll::all(),
                            /*add=*/true,
                            userTime(input_delay),
                            sdc);
      } else {
        sta_->setOutputDelay(pin,
                             sta::RiseFallBoth::riseFall(),
                             clock,
                             sta::RiseFall::rise(),
                             /*ref_pin=*/nullptr,
                             /*source_latency_included=*/false,
                             /*network_latency_included=*/false,
                             sta::MinMaxAll::all(),
                             /*add=*/true,
                             userTime(output_delay),
                             sdc);
      }
    }
  }

  // set_load <cap> [all_outputs]
  void setOutputLoads(const double cap)
  {
    for (odb::dbBTerm* bterm : block_->getBTerms()) {
      if (bterm->getIoType() == odb::dbIoType::OUTPUT) {
        sta_->setPortExtPinCap(network_->port(network_->dbToSta(bterm)),
                               sta::RiseFallBoth::riseFall(),
                               sta::MinMaxAll::all(),
                               userCap(cap),
                               sta_->cmdMode()->sdc());
      }
    }
  }

  // set_max_fanout <fanout> [current_design]
  void setMaxFanout(const float fanout)
  {
    sta_->setFanoutLimit(network_->cell(network_->topInstance()),
                         sta::MinMax::max(),
                         fanout,
                         sta_->cmdMode()->sdc());
  }

  // set_dont_use on every cell whose name starts with `prefix`.
  void setDontUse(const std::string& prefix)
  {
    std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
        network_->libertyLibraryIterator());
    while (lib_iter->hasNext()) {
      sta::LibertyCellIterator cell_iter(lib_iter->next());
      while (cell_iter.hasNext()) {
        sta::LibertyCell* cell = cell_iter.next();
        if (cell->name().starts_with(prefix)) {
          resizer_.setDontUse(cell, true);
        }
      }
    }
  }

  // === Parasitics ===========================================================

  // set_wire_rc and estimate_parasitics -placement
  void estimatePlacement()
  {
    for (sta::Scene* scene : sta_->scenes()) {
      ep_.setHWireSignalRC(nullptr, scene, wire_res_, wire_cap_);
      ep_.setVWireSignalRC(nullptr, scene, wire_res_, wire_cap_);
      ep_.setHWireClkRC(nullptr, scene, wire_res_, wire_cap_);
      ep_.setVWireClkRC(nullptr, scene, wire_res_, wire_cap_);
    }
    sta_->ensureGraph();
    sta_->ensureLevelized();
    resizer_.initBlock();
    ep_.estimateParasitics(est::ParasiticsSrc::kPlacement);
  }

  // set_layer_rc, global_route and estimate_parasitics -global_routing. Each
  // pair of layers has half the resistance of the pair below it.
  void estimateGlobalRouting(const int min_layer, const int max_layer)
  {
    odb::dbTech* tech = db_->getTech();
    for (int level = 1; level <= tech->getRoutingLayerCount(); ++level) {
      odb::dbTechLayer* layer = tech->findRoutingLayer(level);
      const double res = wire_res_ / (1 << ((level - 1) / 2));
      // The global router reads ohm/square from the layer.
      const double width_um = static_cast<double>(layer->getWidth())
                              / tech->getDbUnitsPerMicron();
      layer->setResistance(res * width_um * 1e-6);
      for (sta::Scene* scene : sta_->scenes()) {
        ep_.setLayerRC(layer, scene, res, wire_cap_);
      }
    }
    estimatePlacement();
    grt_.setMinRoutingLayer(min_layer);
    grt_.setMaxRoutingLayer(max_layer);
    grt_.globalRoute();
    ep_.estimateParasitics(est::ParasiticsSrc::kGlobalRouting);
  }

  // === Repairs ==============================================================

  bool repairSetup(const SetupArgs& args)
  {
    return resizer_.repairSetup(args.setup_margin,
                                args.repair_tns,
                                args.max_passes,
                                args.max_iterations,
                                args.max_repairs_per_pass,
                                /*match_cell_footprint=*/false,
                                args.verbose,
                                args.sequence,
                                args.phases.c_str(),
                                args.path_group.c_str(),
                                args.skip_pin_swap,
                                args.skip_gate_cloning,
                                args.skip_size_down_fanout,
                                args.skip_buffering,
                                args.skip_buffer_removal,
                                args.skip_buffer_to_inverters,
                                args.skip_shannon_mux,
                                args.skip_last_gasp,
                                args.skip_vt_swap,
                                args.skip_crit_vt_swap,
                                args.effort,
                                args.profile_mode,
                                args.profile_dir.c_str());
  }

  void repairDesign(const double max_wire_length_um = 0.0,
                    const bool pre_placement = false,
                    const bool verbose = false,
                    const bool reroute = false)
  {
    resizer_.repairDesign(max_wire_length_um * 1e-6,
                          /*slew_margin=*/0.0,
                          /*cap_margin=*/0.0,
                          /*buffer_gain=*/pre_placement ? 4.0 : 0.0,
                          /*match_cell_footprint=*/false,
                          reroute,
                          verbose);
  }

  // === Observations =========================================================

  float wns(const sta::MinMax* min_max = sta::MinMax::max())
  {
    sta::Slack worst_slack;
    sta::Vertex* worst_vertex = nullptr;
    sta_->worstSlack(min_max, worst_slack, worst_vertex);
    return sta::delayAsFloat(worst_slack);
  }

  float tns() { return sta_->totalNegativeSlack(sta::MinMax::max()); }

  sta::Pin* pin(const char* name) const
  {
    sta::Pin* pin = network_->findPin(name);
    EXPECT_NE(pin, nullptr) << name;
    return pin;
  }

  float slack(const char* load_pin_name,
              const sta::MinMax* min_max = sta::MinMax::max())
  {
    return sta::delayAsFloat(
        sta_->slack(sta_->graph()->pinLoadVertex(pin(load_pin_name)), min_max));
  }

  sta::Instance* staInst(const char* name) const
  {
    odb::dbInst* inst = block_->findInst(name);
    EXPECT_NE(inst, nullptr) << name;
    return network_->dbToSta(inst);
  }

  std::string masterOf(const char* inst_name) const
  {
    odb::dbInst* inst = block_->findInst(inst_name);
    return inst != nullptr ? inst->getMaster()->getName() : "";
  }

  int instCount() const { return block_->getInsts().size(); }

  // Number of instances whose master name contains `text`.
  int countMasters(const std::string_view text) const
  {
    int count = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      count += inst->getMaster()->getName().find(text) != std::string::npos;
    }
    return count;
  }

  // Key: Instance name. Value: Master name. Two equal maps mean that a repair
  // made the same edits.
  std::map<std::string, std::string> cellUsage() const
  {
    std::map<std::string, std::string> usage;
    for (odb::dbInst* inst : block_->getInsts()) {
      usage[inst->getName()] = inst->getMaster()->getName();
    }
    return usage;
  }

  // Key: Master name. Value: Number of its instances.
  std::map<std::string, int> masterCounts() const
  {
    std::map<std::string, int> counts;
    for (odb::dbInst* inst : block_->getInsts()) {
      ++counts[inst->getMaster()->getName()];
    }
    return counts;
  }

  // Runs `repair` twice from the same netlist, the second time with the RSZ
  // debug `groups` on, and expects the same result from both. The debug code
  // queries timing between the edits, which must not steer them. Undoing the
  // first run does not reset the counters behind new instance names, so the
  // comparison leaves the names out.
  template <typename Repair>
  void expectDebugKeepsResult(const std::vector<const char*>& groups,
                              const Repair& repair)
  {
    odb::dbDatabase::beginEco(block_);
    repair();
    const std::map<std::string, int> quiet = masterCounts();
    const float quiet_tns = tns();
    odb::dbDatabase::undoEco(block_);
    estimatePlacement();
    ASSERT_NE(masterCounts(), quiet) << "the repair changes nothing";

    for (const char* group : groups) {
      logger_.setDebugLevel(utl::RSZ, group, 5);
    }
    logger_.redirectStringBegin();
    repair();
    const std::string debug_output = logger_.redirectStringEnd();
    EXPECT_NE(debug_output.find("[DEBUG RSZ-"), std::string::npos);
    EXPECT_EQ(masterCounts(), quiet);
    EXPECT_FLOAT_EQ(tns(), quiet_tns);
  }

  // Largest number of loads on one signal net.
  int maxNetFanout() const
  {
    int max_fanout = 0;
    for (odb::dbNet* db_net : block_->getNets()) {
      if (db_net->getSigType() == odb::dbSigType::SIGNAL) {
        const int terms = db_net->getITermCount() + db_net->getBTermCount();
        max_fanout = std::max(max_fanout, terms - 1);
      }
    }
    return max_fanout;
  }

  // Evaluates the netlist on 64 random input vectors. Two netlists with the
  // same ports and registers compute the same function when their signatures
  // match, whatever a repair did to the gates in between.
  LogicSignature logicSignature()
  {
    net_values_.clear();
    LogicSignature signature;
    for (odb::dbBTerm* bterm : block_->getBTerms()) {
      if (bterm->getIoType() == odb::dbIoType::OUTPUT
          && !bterm->getSigType().isSupply()) {
        signature[bterm->getName()] = netValue(bterm->getNet());
      }
    }
    for (odb::dbInst* inst : block_->getInsts()) {
      const sta::LibertyCell* cell = libertyCell(inst);
      if (cell == nullptr || !cell->hasSequentials()) {
        continue;
      }
      for (odb::dbITerm* iterm : inst->getITerms()) {
        if (iterm->getIoType() == odb::dbIoType::INPUT
            && !iterm->getSigType().isSupply()) {
          signature[iterm->getName()] = netValue(iterm->getNet());
        }
      }
    }
    return signature;
  }

  utl::ServiceRegistry& serviceRegistry() { return service_registry_; }

  odb::dbLib* lib_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  sta::dbNetwork* network_ = nullptr;

  stt::SteinerTreeBuilder stt_;
  utl::ServiceRegistry service_registry_;
  dpl::Opendp dp_;
  ant::AntennaChecker ant_;
  grt::GlobalRouter grt_;
  est::EstimateParasitics ep_;
  Resizer resizer_;

  // Wire resistance in ohm/m and capacitance in F/m.
  double wire_res_ = 0.0;
  double wire_cap_ = 0.0;

 private:
  const sta::LibertyCell* libertyCell(odb::dbInst* inst) const
  {
    return network_->libertyCell(network_->dbToSta(inst));
  }

  // A pseudo-random word that depends on the name only (splitmix64).
  static uint64_t randomWord(const std::string& name)
  {
    uint64_t word = std::hash<std::string>{}(name) + 0x9e3779b97f4a7c15ULL;
    word = (word ^ (word >> 30)) * 0xbf58476d1ce4e5b9ULL;
    word = (word ^ (word >> 27)) * 0x94d049bb133111ebULL;
    return word ^ (word >> 31);
  }

  uint64_t netValue(odb::dbNet* db_net)
  {
    if (db_net == nullptr) {
      return 0;
    }
    if (net_values_.contains(db_net)) {
      return net_values_[db_net];
    }
    // Breaks combinational loops.
    net_values_[db_net] = 0;
    uint64_t value = 0;
    for (odb::dbBTerm* bterm : db_net->getBTerms()) {
      if (bterm->getIoType() == odb::dbIoType::INPUT) {
        value = randomWord(bterm->getName());
      }
    }
    for (odb::dbITerm* iterm : db_net->getITerms()) {
      if (iterm->isOutputSignal()) {
        value = outputValue(iterm);
      }
    }
    net_values_[db_net] = value;
    return value;
  }

  uint64_t outputValue(odb::dbITerm* iterm)
  {
    odb::dbInst* inst = iterm->getInst();
    const sta::LibertyCell* cell = libertyCell(inst);
    const sta::LibertyPort* port
        = network_->libertyPort(network_->dbToSta(iterm));
    if (cell == nullptr || cell->hasSequentials() || port == nullptr
        || port->function() == nullptr) {
      return randomWord(iterm->getName());
    }
    return exprValue(port->function(), inst);
  }

  uint64_t exprValue(const sta::FuncExpr* expr, odb::dbInst* inst)
  {
    switch (expr->op()) {
      case sta::FuncExpr::Op::port:
        return netValue(
            inst->findITerm(std::string(expr->port()->name()).c_str())
                ->getNet());
      case sta::FuncExpr::Op::not_:
        return ~exprValue(expr->left(), inst);
      case sta::FuncExpr::Op::or_:
        return exprValue(expr->left(), inst) | exprValue(expr->right(), inst);
      case sta::FuncExpr::Op::and_:
        return exprValue(expr->left(), inst) & exprValue(expr->right(), inst);
      case sta::FuncExpr::Op::xor_:
        return exprValue(expr->left(), inst) ^ exprValue(expr->right(), inst);
      case sta::FuncExpr::Op::one:
        return ~0ULL;
      case sta::FuncExpr::Op::zero:
        return 0;
    }
    return 0;
  }

  // Key: Net. Value: Its value under the 64 input vectors.
  std::unordered_map<odb::dbNet*, uint64_t> net_values_;
};

}  // namespace rsz

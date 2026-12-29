// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "ant/AntennaChecker.hh"
#include "cts/TritonCTS.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "drt/TritonRoute.h"
#include "est/EstimateParasitics.h"
#include "fin/Finale.h"
#include "gpl/Replace.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "ifp/InitFloorplan.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "ord/Design.h"
#include "ord/OpenRoad.hh"
#include "ord/Tech.h"
#include "ord/Timing.h"
#include "pdn/PdnGen.hh"
#include "ppl/IOPlacer.h"
#include "rcx/ext.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "tap/tapcell.h"

namespace {

std::string resolveTestAsset(const std::string& repo_relative_path)
{
  namespace fs = std::filesystem;
  if (const char* srcdir = std::getenv("TEST_SRCDIR")) {
    const fs::path base(srcdir);
    for (const fs::path& candidate : {
             base / "_main" / repo_relative_path,
             base / repo_relative_path,
         }) {
      if (fs::exists(candidate)) {
        return candidate.string();
      }
    }
  }
  if (fs::exists(repo_relative_path)) {
    return repo_relative_path;
  }
  throw std::runtime_error("Unable to locate test asset: "
                           + repo_relative_path);
}

std::filesystem::path makeRunWorkDir(const std::string& tag)
{
  namespace fs = std::filesystem;
  const char* tmpdir = std::getenv("TEST_TMPDIR");
  fs::path root = tmpdir ? fs::path(tmpdir) : fs::temp_directory_path();
  fs::path dir = root / ("parallel_pd_flow_" + tag);
  fs::create_directories(dir);
  return dir;
}

class StageBarrier
{
 public:
  explicit StageBarrier(int count) : threshold_(count), count_(count) {}

  void arriveAndWait()
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (aborted_) {
      return;
    }
    const int gen = generation_;
    if (--count_ == 0) {
      ++generation_;
      count_ = threshold_;
      cv_.notify_all();
    } else {
      cv_.wait(lock, [&]() { return aborted_ || gen != generation_; });
    }
  }

  void abort()
  {
    std::unique_lock<std::mutex> lock(mutex_);
    aborted_ = true;
    cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  int threshold_;
  int count_;
  int generation_ = 0;
  bool aborted_ = false;
};

struct FlowResult
{
  int post_remove_buffers_insts = 0;
  int num_drvs = -1;
  int routed_nets = 0;
  int filler_count = 0;
  int fill_shapes = 0;
  float worst_slack_max = 0.0f;
  float worst_slack_min = 0.0f;
  float tns_max = 0.0f;
};

void setLayerRc(est::EstimateParasitics* est,
                odb::dbTech* tech,
                sta::dbSta* sta,
                const char* layer_name,
                double res_ui,
                double cap_ui)
{
  odb::dbTechLayer* layer = tech->findLayer(layer_name);
  if (!layer) {
    throw std::runtime_error(std::string("Layer not found: ") + layer_name);
  }
  const double dist_scale = sta->units()->distanceUnit()->userToSta(1.0);
  const double res
      = sta->units()->resistanceUnit()->userToSta(res_ui) / dist_scale;
  const double cap
      = sta->units()->capacitanceUnit()->userToSta(cap_ui) / dist_scale;

  layer->setEdgeCapacitance(0.0);
  const double dbu_per_micron = tech->getDbUnitsPerMicron();
  const double wire_width
      = static_cast<double>(layer->getWidth()) / dbu_per_micron;
  layer->setCapacitance(cap * 1e6 / wire_width);
  layer->setResistance(wire_width * 1e-6 * res);
  est->setLayerRC(layer, sta->cmdScene(), res, cap);
}

void setViaR(est::EstimateParasitics* est,
             odb::dbTech* tech,
             sta::dbSta* sta,
             const char* via_name,
             double res_ui)
{
  odb::dbTechLayer* layer = tech->findLayer(via_name);
  if (!layer) {
    throw std::runtime_error(std::string("Via layer not found: ") + via_name);
  }
  const double res = sta->units()->resistanceUnit()->userToSta(res_ui);
  layer->setResistance(res);
  est->setLayerRC(layer, sta->cmdScene(), res, 0.0);
}

void setWireRcFromLayer(est::EstimateParasitics* est,
                        odb::dbTech* tech,
                        sta::dbSta* sta,
                        const char* layer_name,
                        bool is_clock)
{
  odb::dbTechLayer* layer = tech->findLayer(layer_name);
  if (!layer) {
    throw std::runtime_error(std::string("Layer not found: ") + layer_name);
  }
  double res = 0.0;
  double cap = 0.0;
  est->layerRC(layer, sta->cmdScene(), res, cap);
  if (is_clock) {
    est->setHWireClkRC(nullptr, sta->cmdScene(), res, cap);
    est->setVWireClkRC(nullptr, sta->cmdScene(), res, cap);
  } else {
    est->setHWireSignalRC(nullptr, sta->cmdScene(), res, cap);
    est->setVWireSignalRC(nullptr, sta->cmdScene(), res, cap);
  }
}

FlowResult runFullPdFlow(const std::string& run_tag,
                         StageBarrier* barrier = nullptr)
{
  auto sync = [&]() {
    if (barrier) {
      barrier->arriveAndWait();
    }
  };

  const std::filesystem::path work_dir = makeRunWorkDir(run_tag);

  // 1. Create Tech & Design and load sky130hd libraries + gcd netlist
  sync();
  ord::Tech tech;
  ord::Design design(&tech);
  design.getOpenRoad()->setThreadCount(1, /*print_info=*/false);

  sync();
  tech.readLef(resolveTestAsset("test/sky130hd/sky130hd.tlef"));
  tech.readLef(resolveTestAsset("test/sky130hd/sky130hd_std_cell.lef"));

  sync();
  tech.readLiberty(resolveTestAsset("test/sky130hd/sky130hd_tt.lib"));

  sync();
  design.readVerilog(resolveTestAsset("test/gcd_sky130hd.v"));

  sync();
  design.link("gcd");

  odb::dbDatabase* db = design.getDb();
  odb::dbTech* db_tech = tech.getTech();
  odb::dbBlock* block = design.getBlock();
  sta::dbSta* sta = tech.getSta();
  sta::dbNetwork* network = sta->getDbNetwork();

  // 2. Timing constraints (equivalent to test/gcd_sky130hd.sdc)
  {
    const float period = sta->units()->timeUnit()->userToSta(4.36f);
    odb::dbBTerm* clk_bterm = block->findBTerm("clk");
    if (!clk_bterm) {
      throw std::runtime_error("Clock port 'clk' not found");
    }
    sta::Pin* clk_pin = network->dbToSta(clk_bterm);
    sta::PinSet clk_pins(network);
    clk_pins.insert(clk_pin);
    sta::FloatSeq waveform{0.0f, period * 0.5f};
    sta->makeClock("core_clock",
                   clk_pins,
                   /*add_to_pins=*/false,
                   period,
                   waveform,
                   "",
                   sta->cmdMode());

    sta::Clock* clk = sta->cmdSdc()->findClock("core_clock");
    const float io_delay = period * 0.2f;
    for (odb::dbBTerm* bterm : block->getBTerms()) {
      if (bterm == clk_bterm) {
        continue;
      }
      sta::Pin* pin = network->dbToSta(bterm);
      if (bterm->getIoType() == odb::dbIoType::INPUT) {
        sta->setInputDelay(pin,
                           sta::RiseFallBoth::riseFall(),
                           clk,
                           sta::RiseFall::rise(),
                           /*ref_pin=*/nullptr,
                           /*source_latency_included=*/false,
                           /*network_latency_included=*/false,
                           sta::MinMaxAll::all(),
                           /*add=*/false,
                           io_delay,
                           sta->cmdSdc());
      } else if (bterm->getIoType() == odb::dbIoType::OUTPUT) {
        sta->setOutputDelay(pin,
                            sta::RiseFallBoth::riseFall(),
                            clk,
                            sta::RiseFall::rise(),
                            /*ref_pin=*/nullptr,
                            /*source_latency_included=*/false,
                            /*network_latency_included=*/false,
                            sta::MinMaxAll::all(),
                            /*add=*/false,
                            io_delay,
                            sta->cmdSdc());
      }
    }
  }

  // 3. Floorplan initialization & routing tracks
  sync();
  {
    ifp::InitFloorplan floorplan = design.getFloorplan();
    odb::dbSite* site = floorplan.findSite("unithd");
    const odb::Rect die_area(design.micronToDBU(0.0),
                             design.micronToDBU(0.0),
                             design.micronToDBU(299.96),
                             design.micronToDBU(300.128));
    const odb::Rect core_area(design.micronToDBU(9.996),
                              design.micronToDBU(10.08),
                              design.micronToDBU(289.964),
                              design.micronToDBU(290.048));
    floorplan.initFloorplan(die_area, core_area, site);

    auto make_tracks = [&](const char* layer_name,
                           double x_off,
                           double x_pitch,
                           double y_off,
                           double y_pitch) {
      floorplan.makeTracks(db_tech->findLayer(layer_name),
                           design.micronToDBU(x_off),
                           design.micronToDBU(x_pitch),
                           design.micronToDBU(y_off),
                           design.micronToDBU(y_pitch));
    };
    make_tracks("li1", 0.23, 0.46, 0.17, 0.34);
    make_tracks("met1", 0.17, 0.34, 0.17, 0.34);
    make_tracks("met2", 0.23, 0.46, 0.23, 0.46);
    make_tracks("met3", 0.34, 0.68, 0.34, 0.68);
    make_tracks("met4", 0.46, 0.92, 0.46, 0.92);
    make_tracks("met5", 1.70, 3.40, 1.70, 3.40);
  }

  // 4. Remove synthesis buffers & insert tapcells
  sync();
  rsz::Resizer* resizer = design.getResizer();
  resizer->removeBuffers({});
  const int post_remove_buffers_insts
      = static_cast<int>(block->getInsts().size());

  {
    tap::Options tap_opts;
    tap_opts.tapcell_master = db->findMaster("sky130_fd_sc_hd__tapvpwrvgnd_1");
    tap_opts.dist = design.micronToDBU(14.0);
    design.getTapcell()->run(tap_opts);
  }

  // 5. Power Distribution Network (PDN)
  sync();
  {
    odb::dbNet* vdd = odb::dbNet::create(block, "VDD");
    vdd->setSpecial();
    vdd->setSigType(odb::dbSigType::POWER);

    odb::dbNet* vss = odb::dbNet::create(block, "VSS");
    vss->setSpecial();
    vss->setSigType(odb::dbSigType::GROUND);

    for (const char* pat : {"^VDD$", "^VDDPE$", "^VDDCE$", "VPWR", "VPB"}) {
      block->addGlobalConnect(nullptr, ".*", pat, vdd, /*do_connect=*/false);
    }
    for (const char* pat : {"^VSS$", "^VSSE$", "VGND", "VNB"}) {
      block->addGlobalConnect(nullptr, ".*", pat, vss, /*do_connect=*/false);
    }
    block->globalConnect(/*force=*/false, /*verbose=*/false);

    pdn::PdnGen* pdngen = design.getPdnGen();
    pdngen->setCoreDomain(vdd, nullptr, vss, {});
    pdn::VoltageDomain* core_domain = pdngen->findDomain("Core");
    if (!core_domain) {
      throw std::runtime_error("Core voltage domain not found");
    }
    pdngen->makeCoreGrid(core_domain,
                         "grid",
                         pdn::kPower,
                         /*pin_layers=*/{},
                         /*generate_obstructions=*/{},
                         /*powercell=*/nullptr,
                         /*powercontrol=*/nullptr,
                         /*powercontrolnetwork=*/"",
                         /*pad_pin_layers=*/{});
    pdn::Grid* grid = pdngen->findGrid("grid", /*error=*/true).front();

    odb::dbTechLayer* met1 = db_tech->findLayer("met1");
    odb::dbTechLayer* met4 = db_tech->findLayer("met4");
    odb::dbTechLayer* met5 = db_tech->findLayer("met5");

    pdngen->makeFollowpin(grid, met1, design.micronToDBU(0.48), pdn::kCore);
    pdngen->makeStrap(grid,
                      met4,
                      design.micronToDBU(1.600),
                      /*spacing=*/0,
                      design.micronToDBU(27.140),
                      design.micronToDBU(13.570),
                      /*number_of_straps=*/0,
                      /*snap=*/false,
                      pdn::kGrid,
                      pdn::kCore,
                      /*nets=*/{},
                      /*allow_out_of_core=*/false);
    pdngen->makeStrap(grid,
                      met5,
                      design.micronToDBU(1.600),
                      /*spacing=*/0,
                      design.micronToDBU(27.200),
                      design.micronToDBU(13.600),
                      /*number_of_straps=*/0,
                      /*snap=*/false,
                      pdn::kGrid,
                      pdn::kCore,
                      /*nets=*/{},
                      /*allow_out_of_core=*/false);
    pdngen->makeConnect(grid, met1, met4, 0, 0, {}, {}, 0, 0, {}, {}, {}, "");
    pdngen->makeConnect(grid, met4, met5, 0, 0, {}, {}, 0, 0, {}, {}, {}, "");

    pdngen->checkSetup();
    pdngen->buildGrids(/*trim=*/true);
    pdngen->writeToDb(/*add_pins=*/false);
    pdngen->resetShapes();
  }

  // 6. Global routing setup, Global Placement & IO Placement
  sync();
  grt::GlobalRouter* grt = design.getGlobalRouter();
  {
    const int met1_lvl = db_tech->findLayer("met1")->getRoutingLevel();
    const int met3_lvl = db_tech->findLayer("met3")->getRoutingLevel();
    const int met5_lvl = db_tech->findLayer("met5")->getRoutingLevel();
    for (int lvl = met1_lvl; lvl <= met5_lvl; ++lvl) {
      grt->addLayerAdjustment(lvl, 0.4f);
    }
    grt->setMinRoutingLayer(met1_lvl);
    grt->setMaxRoutingLayer(met5_lvl);
    grt->setMinLayerForClock(met3_lvl);
    grt->setMaxLayerForClock(met5_lvl);
    grt->setMacroExtension(2);
  }

  gpl::Replace* placer = design.getReplace();
  {
    gpl::PlaceOptions skip_io_opts;
    skip_io_opts.density = 0.3f;
    skip_io_opts.padLeft = 4;
    skip_io_opts.padRight = 4;
    skip_io_opts.skipIo();
    placer->doPlace(/*threads=*/1, skip_io_opts);
  }

  {
    ppl::IOPlacer* io_placer = design.getIOPlacer();
    io_placer->addHorLayer(db_tech->findLayer("met3"));
    io_placer->addVerLayer(db_tech->findLayer("met2"));
    io_placer->runHungarianMatching();
  }

  {
    gpl::PlaceOptions routability_opts;
    routability_opts.density = 0.3f;
    routability_opts.padLeft = 4;
    routability_opts.padRight = 4;
    routability_opts.routabilityDrivenMode = true;
    placer->doPlace(/*threads=*/1, routability_opts);
  }

  // 7. Layer RC setup, Repair Design & Detailed Placement
  sync();
  est::EstimateParasitics* est = resizer->estimateParasitics();
  {
    setLayerRc(est, db_tech, sta, "li1", 7.176e-02, 1.499e-04);
    setLayerRc(est, db_tech, sta, "met1", 8.929e-04, 1.72375e-04);
    setLayerRc(est, db_tech, sta, "met2", 8.929e-04, 1.36233e-04);
    setLayerRc(est, db_tech, sta, "met3", 1.567e-04, 2.14962e-04);
    setLayerRc(est, db_tech, sta, "met4", 1.567e-04, 1.48128e-04);
    setLayerRc(est, db_tech, sta, "met5", 1.781e-05, 1.54087e-04);
    setViaR(est, db_tech, sta, "mcon", 9.249146e-3);
    setViaR(est, db_tech, sta, "via", 4.5e-3);
    setViaR(est, db_tech, sta, "via2", 3.368786e-3);
    setViaR(est, db_tech, sta, "via3", 0.376635e-3);
    setViaR(est, db_tech, sta, "via4", 0.00580e-3);

    setWireRcFromLayer(est, db_tech, sta, "met2", /*is_clock=*/false);
    setWireRcFromLayer(est, db_tech, sta, "met5", /*is_clock=*/true);

    for (odb::dbLib* lib : db->getLibs()) {
      for (odb::dbMaster* master : lib->getMasters()) {
        const std::string name = master->getName();
        if (name.rfind("sky130_fd_sc_hd__probe_p_", 0) == 0
            || name.rfind("sky130_fd_sc_hd__probec_p_", 0) == 0) {
          if (sta::Cell* cell = network->dbToSta(master)) {
            if (sta::LibertyCell* lib_cell = network->libertyCell(cell)) {
              resizer->setDontUse(lib_cell, true);
            }
          }
        }
      }
    }
  }

  est->estimateParasitics(est::ParasiticsSrc::kPlacement);
  resizer->repairDesign(/*max_wire_length=*/0.0,
                        /*slew_margin=*/0.0,
                        /*cap_margin=*/0.0,
                        /*buffer_gain=*/0.0,
                        /*match_cell_footprint=*/false,
                        /*reroute=*/false,
                        /*verbose=*/false);

  {
    odb::dbMaster* tie_master = db->findMaster("sky130_fd_sc_hd__conb_1");
    sta::LibertyCell* tie_cell
        = network->libertyCell(network->dbToSta(tie_master));
    const double tie_sep = sta->units()->distanceUnit()->userToSta(5.0);
    resizer->repairTieFanout(
        tie_cell->findLibertyPort("LO"), tie_sep, /*verbose=*/false);
    resizer->repairTieFanout(
        tie_cell->findLibertyPort("HI"), tie_sep, /*verbose=*/false);
  }

  dpl::Opendp* opendp = design.getOpendp();
  opendp->setPaddingGlobal(2, 2);
  opendp->detailedPlacement(0, 0);

  // 8. Clock Tree Synthesis (CTS)
  sync();
  resizer->repairClkInverters();
  cts::TritonCTS* cts = design.getTritonCts();
  cts->setRootBuffer("sky130_fd_sc_hd__clkbuf_4");
  cts->setBufferList("sky130_fd_sc_hd__clkbuf_4");
  cts->runTritonCts();
  resizer->repairClkNets(/*max_wire_length=*/0.0);
  opendp->detailedPlacement(0, 0);

  // 9. Post-CTS Timing Repair & Final Detailed Placement
  sync();
  if (sta::Clock* clk = sta->cmdSdc()->findClock("core_clock")) {
    sta->setPropagatedClock(clk, sta->cmdMode());
  }
  est->estimateParasitics(est::ParasiticsSrc::kPlacement);
  resizer->repairSetup(/*setup_margin=*/0.0,
                       /*repair_tns_end_percent=*/1.0,
                       /*max_passes=*/10000,
                       /*max_iterations=*/-1,
                       /*max_repairs_per_pass=*/1,
                       /*match_cell_footprint=*/false,
                       /*verbose=*/false,
                       /*sequence=*/{},
                       /*phases=*/"",
                       /*path_group=*/"",
                       /*skip_pin_swap=*/false,
                       /*skip_gate_cloning=*/true,
                       /*skip_size_down_fanout=*/false,
                       /*skip_buffering=*/false,
                       /*skip_buffer_removal=*/false,
                       /*skip_buffer_to_inverters=*/false,
                       /*skip_last_gasp=*/false,
                       /*skip_vt_swap=*/false,
                       /*skip_crit_vt_swap=*/false);
  resizer->repairHold(/*setup_margin=*/0.0,
                      /*hold_margin=*/0.0,
                      /*allow_setup_violations=*/false,
                      /*max_buffer_percent=*/0.20f,
                      /*max_passes=*/10000,
                      /*max_iterations=*/-1,
                      /*match_cell_footprint=*/false,
                      /*verbose=*/false,
                      /*path_group=*/"");
  opendp->detailedPlacement(0, 0);

  // 10. Pin Access, Global Routing & Antenna Repair
  sync();
  drt::TritonRoute* drt = design.getTritonRoute();
  {
    drt::ParamStruct pa_params;
    pa_params.verbose = 0;
    pa_params.num_threads = 1;
    drt->setParams(pa_params);
    drt->pinAccess();
  }

  grt->setCongestionIterations(100);
  grt->setVerbose(false);
  grt->globalRoute(/*save_guides=*/true);

  grt->repairAntennas(/*diode_mterm=*/nullptr,
                      /*iterations=*/5,
                      /*ratio_margin=*/0.0f,
                      /*jumper_only=*/false,
                      /*diode_only=*/false,
                      /*num_threads=*/1);
  design.getAntennaChecker()->checkAntennas(nullptr, 1, false);

  // 11. Detailed Routing
  sync();
  {
    drt::ParamStruct dr_params;
    dr_params.outputDrcFile = (work_dir / "route_drc.rpt").string();
    dr_params.outputMazeFile = (work_dir / "maze.log").string();
    dr_params.enableViaGen = true;
    dr_params.verbose = 0;
    dr_params.doPa = false;
    dr_params.num_threads = 1;
    drt->setParams(dr_params);
    drt->main();
  }

  // 12. Chip Finish: Filler Placement, Metal Density Fill, RCX & Final STA
  sync();
  int filler_count = 0;
  {
    dpl::dbMasterSeq fillers;
    for (odb::dbLib* lib : db->getLibs()) {
      for (odb::dbMaster* master : lib->getMasters()) {
        if (master->getName().rfind("sky130_fd_sc_hd__fill_", 0) == 0) {
          fillers.push_back(master);
        }
      }
    }
    opendp->fillerPlacement(fillers, "FILLER_", /*verbose=*/false);
    opendp->checkPlacement(/*verbose=*/false);
    for (odb::dbInst* inst : block->getInsts()) {
      if (inst->getMaster()->isFiller()) {
        ++filler_count;
      }
    }
  }

  // Metal density fill (Finale)
  sync();
  {
    const std::string fill_rules
        = resolveTestAsset("openroad/fin/test/fill.json");
    design.getFinale()->densityFill(fill_rules.c_str(), block->getCoreArea());
  }

  // Parasitic Extraction (OpenRCX) + SPEF annotation
  sync();
  {
    rcx::Ext* rcx = design.getOpenRCX();
    rcx->define_process_corner(0, "X");
    const std::string rcx_rules
        = resolveTestAsset("test/sky130hd/sky130hd.rcx_rules");
    ExtractOptions ext_opts;
    ext_opts.ext_model_file = rcx_rules.c_str();
    ext_opts.over_cell = true;
    rcx->extract(ext_opts);

    const std::string spef_path = (work_dir / "gcd.spef").string();
    SpefOptions spef_opts;
    spef_opts.file = spef_path.c_str();
    rcx->write_spef(spef_opts);

    sta->readSpef("rcx",
                  spef_path,
                  network->topInstance(),
                  sta->cmdScene(),
                  sta::MinMaxAll::all(),
                  /*pin_cap_included=*/false,
                  /*keep_coupling_caps=*/false,
                  /*coupling_cap_factor=*/1.0f,
                  /*reduce=*/true,
                  /*replace=*/false);
  }

  // Write final finished design artifacts & collect signoff metrics
  sync();
  design.writeDb((work_dir / "gcd_finished.odb").string());
  design.writeDef((work_dir / "gcd_finished.def").string());

  FlowResult result;
  result.post_remove_buffers_insts = post_remove_buffers_insts;
  result.num_drvs = drt->getNumDRVs();
  for (odb::dbNet* net : block->getNets()) {
    if (!net->isSpecial() && net->getWire() != nullptr) {
      ++result.routed_nets;
    }
  }
  result.filler_count = filler_count;
  result.fill_shapes = static_cast<int>(block->getFills().size());

  ord::Timing timing(&design);
  result.worst_slack_max = timing.getWorstSlack(ord::Timing::Max);
  result.worst_slack_min = timing.getWorstSlack(ord::Timing::Min);
  result.tns_max = timing.getTotalNegativeSlack(ord::Timing::Max);

  // Synchronize teardown of Tech/Design across threads as well.
  sync();
  return result;
}

TEST(ParallelPdFlowTest, SingleDesignFullFlow)
{
  const FlowResult res = runFullPdFlow("single");
  EXPECT_EQ(res.num_drvs, 0);
  EXPECT_GT(res.routed_nets, 0);
  EXPECT_GT(res.filler_count, 0);
  EXPECT_GT(res.fill_shapes, 0);
  EXPECT_TRUE(std::isfinite(res.worst_slack_max));
  EXPECT_TRUE(std::isfinite(res.worst_slack_min));
  EXPECT_TRUE(std::isfinite(res.tns_max));
}

TEST(ParallelPdFlowTest, ParallelDesignsFullFlow)
{
  constexpr int kNumThreads = 4;
  std::vector<FlowResult> results(kNumThreads);
  std::vector<std::exception_ptr> exceptions(kNumThreads);
  StageBarrier barrier(kNumThreads);

  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&, i]() {
      try {
        results[i] = runFullPdFlow("thread_" + std::to_string(i), &barrier);
      } catch (...) {
        exceptions[i] = std::current_exception();
        barrier.abort();
      }
    });
  }

  for (std::thread& t : threads) {
    t.join();
  }

  for (int i = 0; i < kNumThreads; ++i) {
    if (exceptions[i]) {
      try {
        std::rethrow_exception(exceptions[i]);
      } catch (const std::exception& e) {
        ADD_FAILURE() << "Thread " << i << " threw exception: " << e.what();
      } catch (...) {
        ADD_FAILURE() << "Thread " << i << " threw unknown exception";
      }
    }
    EXPECT_EQ(results[i].num_drvs, 0) << "Thread " << i;
    EXPECT_GT(results[i].routed_nets, 0) << "Thread " << i;
    EXPECT_GT(results[i].filler_count, 0) << "Thread " << i;
    EXPECT_GT(results[i].fill_shapes, 0) << "Thread " << i;
    EXPECT_TRUE(std::isfinite(results[i].worst_slack_max)) << "Thread " << i;
    EXPECT_TRUE(std::isfinite(results[i].worst_slack_min)) << "Thread " << i;
    EXPECT_TRUE(std::isfinite(results[i].tns_max)) << "Thread " << i;

    // All threads run the identical design and flow; any divergence indicates
    // cross-thread interference via shared global state.
    EXPECT_EQ(results[i].post_remove_buffers_insts,
              results[0].post_remove_buffers_insts)
        << "Thread " << i;
    EXPECT_EQ(results[i].routed_nets, results[0].routed_nets) << "Thread " << i;
    EXPECT_EQ(results[i].filler_count, results[0].filler_count)
        << "Thread " << i;
    EXPECT_EQ(results[i].fill_shapes, results[0].fill_shapes) << "Thread " << i;
    EXPECT_FLOAT_EQ(results[i].worst_slack_max, results[0].worst_slack_max)
        << "Thread " << i;
    EXPECT_FLOAT_EQ(results[i].worst_slack_min, results[0].worst_slack_min)
        << "Thread " << i;
    EXPECT_FLOAT_EQ(results[i].tns_max, results[0].tns_max) << "Thread " << i;
  }
}

}  // namespace
int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

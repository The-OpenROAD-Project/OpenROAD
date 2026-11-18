// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#include "ClockDelayModel.h"

#include <algorithm>
#include <cmath>

#include "db_sta/dbSta.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/Delay.hh"
#include "sta/Parasitics.hh"
#include "sta/Scene.hh"
#include "sta/TimingArc.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

namespace cts {

using utl::CTS;

// Fallback only.  ln(9) is the RC-to-transition factor for a library that
// measures slew 10%-90% with no derate; libraries that measure 20%-80% and
// derate, as ASAP7 does, need a different one.  Resizer computes the correct
// factor from the library's own thresholds (computeSlewShapeFactor), so prefer
// that and keep this for the case where it is unavailable.
static constexpr double kSlewFactorFallback = 2.1972246;  // ln(9)

ClockDelayModel::ClockDelayModel(rsz::Resizer* resizer,
                                 sta::dbSta* sta,
                                 est::EstimateParasitics* estimate_parasitics,
                                 utl::Logger* logger)
    : resizer_(resizer),
      sta_(sta),
      logger_(logger),
      estimate_parasitics_(estimate_parasitics)
{
  scene_ = sta_->cmdScene();
  min_max_ = sta::MinMax::max();

  // Same source and conversion TechChar::initClockLayerResCap uses, so the two
  // are directly comparable.
  const double dbu_per_micron = sta_->db()->getTech()->getDbUnitsPerMicron();
  cap_per_dbu_
      = estimate_parasitics->wireClkCapacitance(scene_) * 1e-6 / dbu_per_micron;
  res_per_dbu_
      = estimate_parasitics->wireClkResistance(scene_) * 1e-6 / dbu_per_micron;

  // Slew shape factor from the library's own slew thresholds and derate.
  //
  // Deliberately recomputed here rather than read from
  // Resizer::getSlewRCFactor().  That value is only populated by
  // resizePreamble(), which repair_design runs but a CTS-only invocation does
  // not -- so reading it silently yields 0 in some flows and a real number in
  // others.  Same hazard as findTargetLoad() and tgt_slews_.
  // Measured: both the library-derived factor and linear accumulation made the
  // fit worse, so keep ln(9) with quadrature combination.  See the plan doc --
  // the principled derivation and the empirical fit disagree here and the
  // reason is not understood.
  slew_factor_ = kSlewFactorFallback;

  // TechChar already warns (CTS-104) when these are zero; don't duplicate it.
  debugPrint(
      logger_,
      CTS,
      "shadow",
      1,
      // Signal RC is reported alongside only so the gap between the two
      // layers is visible; everything here uses the clock figures.
      "clock wire RC: {:.4e} ohm/dbu, {:.4e} F/dbu, slew factor {:.4f}"
      " (signal layer, for comparison: {:.4e} ohm/dbu, {:.4e} F/dbu)",
      res_per_dbu_,
      cap_per_dbu_,
      slew_factor_,
      estimate_parasitics->wireSignalResistance(scene_) * 1e-6 / dbu_per_micron,
      estimate_parasitics->wireSignalCapacitance(scene_) * 1e-6
          / dbu_per_micron);
}

// How many RC time constants one library-reported slew spans, assuming a
// first-order response v(t) = exp(-t/RC).  Mirrors
// Resizer::computeSlewShapeFactor() but without its 10% pessimism: this is a
// model used to rank candidates, so accuracy is wanted rather than margin.
double ClockDelayModel::computeSlewFactor() const
{
  const sta::LibertyLibrary* lib = sta_->network()->defaultLibertyLibrary();
  if (lib == nullptr) {
    return kSlewFactorFallback;
  }

  double factor = 0.0;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    // Cast both edges as a 1->0 transition.
    double th_low, th_high;
    if (rf == sta::RiseFall::rise()) {
      th_low = 1.0 - lib->slewUpperThreshold(rf);
      th_high = 1.0 - lib->slewLowerThreshold(rf);
    } else {
      th_low = lib->slewLowerThreshold(rf);
      th_high = lib->slewUpperThreshold(rf);
    }
    if (!(th_low > 0.0) || !(th_high > 0.0)) {
      continue;
    }
    const double derate = lib->slewDerateFromLibrary();
    const double rf_factor = (-std::log(th_low) + std::log(th_high))
                             / (derate > 0.0 ? derate : 1.0);
    factor = std::max(factor, rf_factor);
  }

  return factor > 0.0 ? factor : kSlewFactorFallback;
}

ClockDelayModel::Result ClockDelayModel::bufferDelay(sta::LibertyCell* buffer,
                                                     const double load_cap,
                                                     const double in_slew) const
{
  Result result;
  if (buffer == nullptr) {
    return result;
  }

  sta::LibertyPort *input = nullptr, *output = nullptr;
  buffer->bufferPorts(input, output);
  if (output == nullptr) {
    return result;
  }

  sta::Slew in_slews[sta::RiseFall::index_count];
  for (sta::Slew& slew : in_slews) {
    slew = in_slew;
  }

  sta::ArcDelay delays[sta::RiseFall::index_count];
  sta::Slew out_slews[sta::RiseFall::index_count];
  resizer_->gateDelays(
      output, load_cap, in_slews, scene_, min_max_, delays, out_slews);

  for (const sta::ArcDelay delay : delays) {
    result.delay = std::max(result.delay, static_cast<double>(delay));
  }
  for (const sta::Slew slew : out_slews) {
    result.out_slew = std::max(result.out_slew, static_cast<double>(slew));
  }
  return result;
}

// Scratch block plus block-STA, built once.  Mirrors what
// Resizer::bufferWireDelay does per call; the point of holding it is that the
// setup cost is paid once instead of 266us - 1.8ms every evaluation.
bool ClockDelayModel::ensureScratch() const
{
  if (scratch_sta_) {
    return true;
  }
  if (scratch_failed_) {
    return false;
  }

  odb::dbBlock* parent
      = sta_->db()->getChip() ? sta_->db()->getChip()->getBlock() : nullptr;
  if (parent == nullptr) {
    scratch_failed_ = true;
    debugPrint(logger_, CTS, "shadow", 1, "delay-calc scratch: no block");
    return false;
  }

  const char* name = "cts_delay_model_scratch";
  if (odb::dbBlock* stale = parent->findChild(name)) {
    odb::dbBlock::destroy(stale);
  }
  scratch_block_ = odb::dbBlock::create(parent, name, '/');
  if (scratch_block_ == nullptr) {
    scratch_failed_ = true;
    return false;
  }
  scratch_sta_ = sta_->makeBlockSta(scratch_block_);
  if (!scratch_sta_) {
    scratch_failed_ = true;
    return false;
  }
  debugPrint(logger_, CTS, "shadow", 1, "delay-calc scratch network ready");

  // Same scenes in the same order so liberty indices line up with sta_.
  for (const sta::Scene* s : sta_->scenes()) {
    scratch_sta_->makeScene(s->name(), "default", {}, {}, "", "");
  }
  scratch_sta_->setCmdScene(scratch_sta_->scenes()[0]);
  return true;
}

ClockDelayModel::StageResult ClockDelayModel::stageDelay(
    sta::LibertyCell* driver,
    const double length_dbu,
    const double extra_load,
    const double in_slew) const
{
  StageResult result;
  if (driver == nullptr || !ensureScratch()) {
    ++stage_fallbacks_;
    return result;
  }

  sta::LibertyPort *drvr_in = nullptr, *drvr_out = nullptr;
  driver->bufferPorts(drvr_in, drvr_out);
  if (drvr_in == nullptr || drvr_out == nullptr) {
    return result;
  }

  sta::Network* net_api = scratch_sta_->network();
  sta::Instance* top = net_api->topInstance();
  sta::Net* net = scratch_sta_->makeNet("w", top);
  sta::Instance* drvr = scratch_sta_->makeInstance("d", driver, top);
  sta::Instance* load = scratch_sta_->makeInstance("l", driver, top);
  scratch_sta_->connectPin(drvr, drvr_out, net);
  scratch_sta_->connectPin(load, drvr_in, net);
  sta::Pin* drvr_pin = net_api->findPin(drvr, drvr_out);
  sta::Pin* load_pin = net_api->findPin(load, drvr_in);

  sta::LoadPinIndexMap load_pin_index_map(net_api);
  load_pin_index_map[load_pin] = 0;

  // The session's configured calculator -- dmp_ceff_elmore, arnoldi, whatever
  // the flow selected.  Agreeing with the timer that will judge the tree is
  // worth more than being accurate against some other model.
  sta::ArcDelayCalc* dcalc = scratch_sta_->arcDelayCalc();
  sta::Scene* scene = scratch_sta_->cmdScene();

  const double length_m = resizer_->dbuToMeters(static_cast<int>(length_dbu));

  double best_delay = 0.0, best_slew = 0.0;
  // is_clk: these are clock nets, and the layers are far apart -- on sky130 the
  // signal layer is 50x more resistive than the clock layer (8.9290e-04 against
  // 1.7810e-05 ohm/dbu), 2.4x on nangate45 and 3.1x on ASAP7.  Taking the
  // signal figure made every buffered stage look far slower than it is, while
  // the unbuffered branch went through wireDelay and correctly used the clock
  // figure -- a systematic bias against buffering, in the comparison the DP
  // exists to make.
  estimate_parasitics_->makeWireParasitic(
      net, drvr_pin, load_pin, length_m, scene, /* is_clk */ true);

  // Put the extra load into the parasitic network rather than relying on the
  // load_cap argument to gateDelay.  Once a parasitic is supplied, DMP and
  // Arnoldi derive effective capacitance from the RC network and ignore that
  // scalar entirely, so passing it there made a buffered stage's delay
  // completely independent of what it drives -- a 5% load bump moved the
  // result by exactly zero.  Grounding the capacitance at the load node is
  // what the calculator actually reads.
  //
  // This has to happen on the unreduced network, before findParasitic below:
  // that returns the reduced pi-model, whose nodes are not the network's.
  if (extra_load > 0.0) {
    sta::Parasitics* parasitics = scene->parasitics(min_max_);
    if (sta::Parasitic* network = parasitics->findParasiticNetwork(net)) {
      if (sta::ParasiticNode* node
          = parasitics->findParasiticNode(network, load_pin)) {
        parasitics->incrCap(node, static_cast<float>(extra_load));
      }
    }
  }

  for (sta::TimingArcSet* arc_set : driver->timingArcSets()) {
    if (arc_set->to() != drvr_out) {
      continue;
    }
    for (sta::TimingArc* arc : arc_set->arcs()) {
      const sta::RiseFall* drvr_rf = arc->toEdge()->asRiseFall();
      sta::Parasitic* par
          = dcalc->findParasitic(drvr_pin, drvr_rf, scene, min_max_);
      // Already includes extra_load, grounded at the load node above.
      const double wire_cap = scene->parasitics(min_max_)->capacitance(par);
      sta::ArcDcalcResult r = dcalc->gateDelay(drvr_pin,
                                               arc,
                                               in_slew,
                                               wire_cap,
                                               par,
                                               load_pin_index_map,
                                               scene,
                                               min_max_);
      const double d = static_cast<double>(r.gateDelay())
                       + static_cast<double>(r.wireDelay(0));
      best_delay = std::max(best_delay, d);
      best_slew = std::max(best_slew, static_cast<double>(r.loadSlew(0)));
      result.valid = true;
    }
  }
  dcalc->finishDrvrPin();
  scene->parasitics(min_max_)->deleteParasitics(net);

  scratch_sta_->deleteInstance(drvr);
  scratch_sta_->deleteInstance(load);
  scratch_sta_->deleteNet(net);

  if (result.valid) {
    ++stage_calls_;
  } else {
    ++stage_fallbacks_;
  }
  result.delay = best_delay;
  result.out_slew = best_slew;
  return result;
}

void ClockDelayModel::reportStageUsage() const
{
  logger_->report(
      "  delay calc: {} stage evaluations via ArcDelayCalc, {} "
      "fell back to the closed form",
      stage_calls_,
      stage_fallbacks_);
}

ClockDelayModel::Result ClockDelayModel::wireDelay(const double length_dbu,
                                                   const double load_cap,
                                                   const double in_slew) const
{
  Result result;
  if (length_dbu <= 0.0) {
    result.out_slew = in_slew;
    return result;
  }

  const double res = res_per_dbu_ * length_dbu;
  const double cap = cap_per_dbu_ * length_dbu;
  const double tau = res * (cap / 2.0 + load_cap);

  result.delay = tau;
  // Quadrature, not linear accumulation.  rsz adds slew contributions linearly
  // (RepairDesign subtracts each from a budget), and copying that looked
  // principled -- but a budget is a conservative bound for constraint checking,
  // not an accuracy-optimal estimator, and measurement says so: linear left
  // sky130hd unchanged (13.0% -> 13.2%) and took nangate45 from 7.1% to 48.3%.
  const double wire_slew = slew_factor_ * tau;
  result.out_slew = std::sqrt(in_slew * in_slew + wire_slew * wire_slew);
  return result;
}

double ClockDelayModel::maxWireLength(sta::LibertyCell* buffer) const
{
  if (buffer == nullptr) {
    return 0.0;
  }

  // Memoized because this is ~3000x the cost of bufferDelay: findMaxWireLength
  // binary searches, standing up a scratch STA circuit at every step (measured
  // at 0.5ms on nangate45 and 2.0ms on sky130hd, against 170ns for
  // bufferDelay).  It depends only on the cell and the scene, so calling it
  // once per master is enough -- but calling it inside a buffering loop would
  // dominate the runtime completely.
  const auto it = max_wire_length_.find(buffer);
  if (it != max_wire_length_.end()) {
    return it->second;
  }

  // findMaxWireLength returns meters.
  const double meters = resizer_->findMaxWireLength(buffer, scene_);
  const double dbu = resizer_->metersToDbu(meters);
  max_wire_length_[buffer] = dbu;
  return dbu;
}

double ClockDelayModel::inputCap(sta::LibertyCell* buffer) const
{
  if (buffer == nullptr) {
    return 0.0;
  }
  sta::LibertyPort *input = nullptr, *output = nullptr;
  buffer->bufferPorts(input, output);
  return input ? input->capacitance() : 0.0;
}

sta::LibertyCell* ClockDelayModel::findCell(const std::string& name) const
{
  return sta_->network()->findLibertyCell(name.c_str());
}

double ClockDelayModel::maxSlew(sta::LibertyCell* buffer) const
{
  if (buffer == nullptr) {
    return 0.0;
  }
  sta::LibertyPort *input = nullptr, *output = nullptr;
  buffer->bufferPorts(input, output);
  if (output == nullptr) {
    return 0.0;
  }
  // Not output->slewLimit(): that reads only the port's own max_transition and
  // reports "no limit" when the library states one globally.  nangate45
  // declares no per-pin max_transition at all, just a library-level
  // default_max_transition, so the port query made every candidate look
  // slew-unconstrained.  findSlewLimit walks the chain the timer uses: SDC
  // design limit, then the port, then the library default.
  float limit = 0.0;
  bool exists = false;
  sta_->findSlewLimit(output, scene_, min_max_, limit, exists);
  return exists ? limit : 0.0;
}

double ClockDelayModel::maxLoad(sta::LibertyCell* buffer) const
{
  if (buffer == nullptr) {
    return 0.0;
  }
  sta::LibertyPort *input = nullptr, *output = nullptr;
  buffer->bufferPorts(input, output);
  if (output == nullptr) {
    return 0.0;
  }
  // Same chain as maxSlew, hand-rolled because Sta exposes no public
  // findCapacitanceLimit.  nangate45 does declare per-pin max_capacitance so
  // the port query alone happened to work here, but a library that states only
  // default_max_capacitance would silently go unconstrained.
  float limit = 0.0;
  bool exists = false;
  output->capacitanceLimit(min_max_, limit, exists);
  if (!exists && min_max_ == sta::MinMax::max()) {
    output->libertyLibrary()->defaultMaxCapacitance(limit, exists);
  }
  return exists ? limit : 0.0;
}

double ClockDelayModel::area(sta::LibertyCell* buffer) const
{
  return buffer ? buffer->area() : 0.0;
}

}  // namespace cts

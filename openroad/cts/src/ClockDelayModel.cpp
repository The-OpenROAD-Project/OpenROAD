// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#include "ClockDelayModel.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/ArcDelayCalc.hh"
#include "sta/Delay.hh"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "sta/Parasitics.hh"
#include "sta/ParasiticsClass.hh"
#include "sta/Scene.hh"
#include "sta/TimingArc.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

namespace cts {

// RC-to-transition factor for 10%-90% slew thresholds.
static constexpr double kSlewFactor = 2.1972246;  // ln(9)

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

  // Clock layer RC per dbu, as in TechChar::initClockLayerResCap.
  const double dbu_per_micron = sta_->db()->getTech()->getDbUnitsPerMicron();
  cap_per_dbu_
      = estimate_parasitics->wireClkCapacitance(scene_) * 1e-6 / dbu_per_micron;
  res_per_dbu_
      = estimate_parasitics->wireClkResistance(scene_) * 1e-6 / dbu_per_micron;
}

ClockDelayModel::~ClockDelayModel()
{
  // The scratch STA refers to the block, so it goes first.
  scratch_sta_.reset();
  if (scratch_block_ != nullptr) {
    odb::dbBlock::destroy(scratch_block_);
  }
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

// Builds the scratch block and its STA once.
void ClockDelayModel::ensureScratch() const
{
  if (scratch_sta_) {
    return;
  }

  odb::dbBlock* parent = sta_->db()->getChip()->getBlock();
  const char* name = "cts_delay_model_scratch";
  if (odb::dbBlock* stale = parent->findChild(name)) {
    odb::dbBlock::destroy(stale);
  }
  scratch_block_ = odb::dbBlock::create(parent, name, '/');
  scratch_sta_ = sta_->makeBlockSta(scratch_block_);

  // Same scenes in the same order so liberty and wire RC indices line up with
  // sta_; stages are evaluated in the scene matching scene_.
  for (const sta::Scene* s : sta_->scenes()) {
    scratch_sta_->makeScene(s->name(), "default", {}, {}, "", "");
  }
  scratch_sta_->setCmdScene(scratch_sta_->scenes()[scene_->index()]);
}

ClockDelayModel::StageResult ClockDelayModel::stageDelay(
    sta::LibertyCell* driver,
    const double length_dbu,
    const double extra_load,
    const double in_slew) const
{
  StageResult result;
  // Reports the fallback to the closed form once per driver.
  const auto invalid = [&] {
    if (invalid_stage_.insert(driver).second) {
      logger_->warn(utl::CTS,
                    553,
                    "Cannot compute the stage delay of {} with the delay "
                    "calculator; using a closed-form estimate.",
                    driver->name());
    }
    return result;
  };

  sta::LibertyPort *drvr_in = nullptr, *drvr_out = nullptr;
  driver->bufferPorts(drvr_in, drvr_out);
  if (drvr_in == nullptr || drvr_out == nullptr) {
    return invalid();
  }
  ensureScratch();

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

  sta::ArcDelayCalc* dcalc = scratch_sta_->arcDelayCalc();
  sta::Scene* scene = scratch_sta_->cmdScene();

  const double length_m = resizer_->dbuToMeters(static_cast<int>(length_dbu));

  double best_delay = 0.0, best_slew = 0.0;
  estimate_parasitics_->makeWireParasitic(
      net, drvr_pin, load_pin, length_m, scene, /* is_clk */ true);

  // extra_load goes on the load node because gateDelay ignores its load_cap
  // argument when given a parasitic; this must precede findParasitic, which
  // returns the reduced network.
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

  if (!result.valid) {
    return invalid();
  }
  result.delay = best_delay;
  result.out_slew = best_slew;
  return result;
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
  // Wire and input slew combine in quadrature.
  const double wire_slew = kSlewFactor * tau;
  result.out_slew = std::sqrt(in_slew * in_slew + wire_slew * wire_slew);
  return result;
}

double ClockDelayModel::maxWireLength(sta::LibertyCell* buffer) const
{
  // Resizer's search divides by the signal wire resistance.
  if (buffer == nullptr
      || estimate_parasitics_->wireSignalResistance(scene_) <= 0.0) {
    return 0.0;
  }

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
  return sta_->network()->findLibertyCell(name);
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
  // SDC limit, then the pin's, then the library default.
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
  // Pin limit, then the library default.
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

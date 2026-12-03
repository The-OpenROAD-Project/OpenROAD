// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "SequentialTimingEstimator.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "DelayEstimator.hh"
#include "OptimizerTypes.hh"
#include "RepairSetupProfiler.hh"
#include "db_sta/dbSta.hh"
#include "rsz/Resizer.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/InputDrive.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PathExpanded.hh"
#include "sta/PocvMode.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Sequential.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingModel.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "sta/VisitPathEnds.hh"
#include "utl/Logger.h"

namespace rsz {

RegisterOutputReject registerOutputRejectReason(const sta::LibertyCell* cell,
                                                const sta::LibertyPort* output)
{
  if (cell == nullptr || output == nullptr) {
    return RegisterOutputReject::kNoCellOrOutput;
  }
  if (cell->isClockGate()) {
    return RegisterOutputReject::kClockGate;
  }
  if (std::ranges::any_of(cell->sequentials(),
                          [](const sta::Sequential& sequential) {
                            return !sequential.isRegister();
                          })) {
    return RegisterOutputReject::kLatchGroup;
  }

  // Constrained data inputs: the inputs a setup/hold check lands on.  Not
  // the generic role: recovery/removal (async set/clear) map to setup/hold.
  std::set<const sta::LibertyPort*> data_ports;
  for (const sta::TimingArcSet* arc_set : cell->timingArcSets()) {
    const sta::TimingRole* role = arc_set->role();
    if (role == sta::TimingRole::setup() || role == sta::TimingRole::hold()) {
      data_ports.insert(arc_set->to());
    }
  }

  // Decide from the arcs into this output, not from the statetable: a cell
  // may hold several statetables (OpenSTA keeps the last), and a statetable
  // latch's enable arc is regClkToQ without -infer_latches.  A register
  // output has a clk->Q arc and no arc from a checked data input; a latch is
  // transparent, so its data input also has an arc to the output.
  bool has_clock_to_q = false;
  for (const sta::TimingArcSet* arc_set : cell->timingArcSetsTo(output)) {
    const sta::TimingRole* role = arc_set->role()->genericRole();
    if (role == sta::TimingRole::latchEnToQ()
        || role == sta::TimingRole::latchDtoQ()) {
      return RegisterOutputReject::kLatchArc;
    }
    if (role == sta::TimingRole::regClkToQ()) {
      has_clock_to_q = true;
    } else if (!role->isTimingCheck() && role != sta::TimingRole::regSetClr()
               && data_ports.contains(arc_set->from())) {
      return RegisterOutputReject::kTransparentDataArc;
    }
  }
  return has_clock_to_q ? RegisterOutputReject::kNone
                        : RegisterOutputReject::kNoClkToQ;
}

const char* registerOutputRejectName(const RegisterOutputReject reason)
{
  switch (reason) {
    case RegisterOutputReject::kNone:
      return "none";
    case RegisterOutputReject::kNoCellOrOutput:
      return "no_cell_or_output";
    case RegisterOutputReject::kClockGate:
      return "clock_gate";
    case RegisterOutputReject::kLatchGroup:
      return "latch_group";
    case RegisterOutputReject::kLatchArc:
      return "latch_arc";
    case RegisterOutputReject::kTransparentDataArc:
      return "transparent_data_arc";
    case RegisterOutputReject::kNoClkToQ:
      return "no_clk_to_q";
  }
  return "unknown";
}

bool isRegisterOutput(const sta::LibertyCell* cell,
                      const sta::LibertyPort* output)
{
  return registerOutputRejectReason(cell, output)
         == RegisterOutputReject::kNone;
}

namespace {

// A side check's slack loss counts fully at or below zero slack and fades out
// by this much slack.
constexpr double kSideSlackWeightCutoff = 10.0e-12;
// Rounding allowance before a side check counts as a new violation.
constexpr double kSideSlackViolationTolerance = 0.001e-12;
// A check the estimator cannot model is skipped when its slack is at least
// this; a cell swap moves a check margin by a few ps at most.
constexpr float kUnscoredCheckSlackGuard = 25.0e-12f;

enum class InputDriverKind : uint8_t
{
  // No driver model prepared; only usable when load capacitance is unchanged.
  kUnmodeled,
  // Fixed driver arrival and slew (ideal primary input or transition-only).
  kFixed,
  // Gate timing table model (leaf cell driver or port set_driving_cell).
  kGateTable,
  // Linear port drive resistance (port set_drive).
  kDriveResistance,
};

struct PreparedInputTiming
{
  const sta::MinMax* min_max{nullptr};
  std::optional<sta::Pvt> driver_pvt;
  std::optional<DelayStageState> driver;
  std::vector<const sta::GateTimingModel*> driver_gate_models;
  std::vector<float> candidate_connected_input_caps;
  float current_connected_input_cap{0.0f};
  float slew{0.0f};
  float delay_derate{1.0f};
  float drive_resistance{0.0f};
  float drive_load_cap{0.0f};
  InputDriverKind driver_kind{InputDriverKind::kUnmodeled};
  bool drive_slew_scales_with_cap{false};
  bool ideal_clock{false};
};

struct PreparedSetupHoldCheck
{
  const sta::MinMax* min_max{nullptr};
  std::optional<sta::Pvt> pvt;
  PreparedInputTiming data;
  PreparedInputTiming clock;
  std::optional<PreparedInputTiming> clock_check_slew_input;
  std::vector<const sta::CheckTimingModel*> candidate_check_models;
  float related_out_cap{0.0f};
  float baseline_check_margin{0.0f};
  float check_derate{1.0f};
  double baseline_slack{0.0};
  bool setup{false};
};

std::optional<sta::Pvt> copyPvt(const sta::Pvt* pvt)
{
  if (pvt == nullptr) {
    return std::nullopt;
  }
  return *pvt;
}

const sta::Pvt* pvtValue(const std::optional<sta::Pvt>& pvt)
{
  return pvt ? &*pvt : nullptr;
}

const sta::TimingArc* matchingArc(const sta::TimingArc* reference,
                                  const sta::LibertyCell* cell)
{
  const sta::LibertyPort* from
      = cell->findLibertyPort(reference->from()->name());
  const sta::LibertyPort* to = cell->findLibertyPort(reference->to()->name());
  if (from == nullptr || to == nullptr) {
    return nullptr;
  }

  for (const sta::TimingArcSet* set : cell->timingArcSets(from, to)) {
    const sta::TimingArc* arc = findMatchingTimingArc(reference, set);
    if (arc != nullptr) {
      const sta::LibertyPort* related = reference->set()->relatedOut();
      const sta::LibertyPort* candidate_related = set->relatedOut();
      if ((related == nullptr) != (candidate_related == nullptr)
          || (related != nullptr
              && related->name() != candidate_related->name())) {
        continue;
      }
      return arc;
    }
  }

  return nullptr;
}

float pinCapacitance(sta::LibertyCell* cell,
                     std::string_view port_name,
                     const sta::Scene* scene,
                     const sta::RiseFall* rf,
                     const sta::MinMax* min_max,
                     const sta::Pvt* pvt)
{
  const float missing = std::numeric_limits<float>::quiet_NaN();
  const sta::LibertyCell* scene_cell = cell->sceneCell(scene, min_max);
  const sta::LibertyPort* port = scene_cell == nullptr
                                     ? nullptr
                                     : scene_cell->findLibertyPort(port_name);
  if (port == nullptr) {
    return missing;
  }

  // The unscaled lookup tells whether the port has a capacitance at all.
  bool exists = false;
  float unscaled_cap = 0.0f;
  port->capacitance(rf, min_max, unscaled_cap, exists);

  // The scaled-port overload can insert into a Liberty map: prepare only.
  const float cap = port->capacitance(
      rf, min_max, scene->sdc()->operatingConditions(min_max), pvt);
  return (exists || cap > 0.0f) && std::isfinite(cap) && cap >= 0.0f ? cap
                                                                     : missing;
}

bool tableDelay(const sta::GateTimingModel* model,
                const sta::Pvt* pvt,
                float slew,
                float cap,
                float& delay,
                float& output_slew)
{
  if (model == nullptr) {
    return false;
  }

  model->gateDelay(pvt, slew, cap, delay, output_slew);
  return std::isfinite(delay) && std::isfinite(output_slew)
         && output_slew >= 0.0f;
}

bool prepareInputCaps(Resizer& resizer,
                      sta::Instance* target_inst,
                      const sta::Path* path,
                      const sta::LibertyCellSeq& candidates,
                      PreparedInputTiming& context)
{
  const sta::StaState* sta = resizer.staState();
  const sta::Scene* scene = path->scene(sta);
  const sta::RiseFall* rf = path->transition(sta);
  const sta::Pvt* pvt
      = resizer.sta()->pvt(target_inst, context.min_max, scene->sdc());

  // Include every replaced input sharing this net, not just the selected D/CK.
  sta::Network* network = resizer.network();
  std::unique_ptr<sta::PinConnectedPinIterator> pins(
      network->connectedPinIterator(path->pin(sta)));

  int drivers = 0;
  bool found_load_port = false;
  while (pins->hasNext()) {
    const sta::Pin* pin = pins->next();
    drivers += network->isDriver(pin);
    if (network->instance(pin) != target_inst || !network->isLoad(pin)) {
      continue;
    }

    const sta::LibertyPort* port = network->libertyPort(pin);
    found_load_port = true;

    context.current_connected_input_cap += pinCapacitance(
        port->libertyCell(), port->name(), scene, rf, context.min_max, pvt);
    for (size_t index = 0; index < candidates.size(); ++index) {
      context.candidate_connected_input_caps[index] += pinCapacitance(
          candidates[index], port->name(), scene, rf, context.min_max, pvt);
    }
  }

  return drivers == 1 && found_load_port
         && std::isfinite(context.current_connected_input_cap);
}

// The gate driving the input on path: its table models at the current load
// and its delay derate, so estimate() can replay a load change.
bool prepareInputDriver(Resizer& resizer,
                        const sta::Path* path,
                        const sta::Path* driver_path,
                        const sta::MinMax* min_max,
                        PreparedInputTiming& context)
{
  const sta::StaState* sta = resizer.staState();
  const sta::Scene* scene = path->scene(sta);
  sta::Pin* driver_pin = driver_path->pin(sta);
  sta::Instance* driver_inst = resizer.network()->instance(driver_pin);
  sta::PathExpanded expanded(driver_path, sta);
  const std::optional<EstimatorContext> prepared
      = DelayEstimator::buildContext(resizer,
                                     driver_inst,
                                     driver_pin,
                                     expanded,
                                     expanded.size() - 1,
                                     scene,
                                     context.min_max,
                                     0);
  if (!prepared) {
    return false;
  }

  context.driver = prepared->target();
  DelayStageState& stage = *context.driver;
  context.driver_pvt = copyPvt(stage.arc.pvt);
  stage.load_cap = sta->graphDelayCalc()->loadCap(
      driver_pin, path->transition(sta), scene, min_max);
  context.driver_gate_models.push_back(
      stage.arc.ref_arc->gateModel(scene, min_max));
  if (!tableDelay(context.driver_gate_models.front(),
                  pvtValue(context.driver_pvt),
                  stage.input_slew,
                  stage.load_cap,
                  stage.current_model_delay,
                  stage.current_model_slew)) {
    return false;
  }

  for (OutputSlewMergeArc& arc : stage.output_slew_merge_arcs) {
    const sta::GateTimingModel* model = arc.ref_arc->gateModel(scene, min_max);
    float delay = 0.0f;
    if (!tableDelay(model,
                    pvtValue(context.driver_pvt),
                    arc.input_slew,
                    stage.load_cap,
                    delay,
                    arc.current_model_slew)) {
      return false;
    }

    context.driver_gate_models.push_back(model);
    if (min_max->compare(arc.current_model_slew, stage.current_model_slew)) {
      stage.current_model_slew = arc.current_model_slew;
    }
  }

  context.delay_derate = scene->sdc()->timingDerateInstance(
      driver_path->prevPath()->pin(sta),
      sta::TimingDerateCellType::cell_delay,
      driver_path->isClock(sta) ? sta::PathClkOrData::clk
                                : sta::PathClkOrData::data,
      stage.arc.inputRiseFall(),
      context.min_max);

  // Leave only immutable Liberty handles and numerical state in the prepared
  // timing.
  stage.arc.scene = nullptr;
  stage.arc.pvt = nullptr;
  stage.driver_pin = nullptr;
  context.driver_kind = InputDriverKind::kGateTable;

  return std::isfinite(stage.load_cap) && std::isfinite(context.delay_derate);
}

// Matches GraphDelayCalc::driveCellDefaultFromPort: first port in cell
// definition order that has a timing arc set to to_port.
const sta::LibertyPort* driveCellDefaultFromPort(
    const sta::LibertyCell* cell,
    const sta::LibertyPort* to_port)
{
  if (cell == nullptr || to_port == nullptr) {
    return nullptr;
  }
  sta::LibertyCellPortIterator port_iter(cell);
  while (port_iter.hasNext()) {
    const sta::LibertyPort* port = port_iter.next();
    if (!cell->timingArcSets(port, to_port).empty()) {
      return port;
    }
  }
  return nullptr;
}

bool prepareInputPortDriveCell(Resizer& resizer,
                               const sta::Pin* driver_pin,
                               const sta::Scene* scene,
                               const sta::RiseFall* rf,
                               const sta::MinMax* min_max,
                               const sta::LibertyCell* drvr_cell,
                               const sta::LibertyPort* from_port,
                               const sta::DriveCellSlews* from_slews,
                               const sta::LibertyPort* to_port,
                               PreparedInputTiming& context)
{
  if (to_port == nullptr || from_slews == nullptr) {
    return false;
  }
  if (from_port == nullptr) {
    from_port = driveCellDefaultFromPort(drvr_cell, to_port);
    if (from_port == nullptr) {
      return false;
    }
  }

  // GraphDelayCalc::findInputDriverDelay overwrites with each matching arc
  // (merge=false), so the last matching arc determines delay and slew.
  const sta::TimingArc* selected_arc = nullptr;
  float from_slew = 0.0f;
  for (const sta::TimingArcSet* arc_set :
       drvr_cell->timingArcSets(from_port, to_port)) {
    if (arc_set->role()->isTimingCheck()) {
      continue;
    }
    for (const sta::TimingArc* arc : arc_set->arcs()) {
      const sta::RiseFall* from_rf = arc->fromEdge()->asRiseFall();
      if (from_rf != nullptr && arc->toEdge()->asRiseFall() == rf) {
        selected_arc = arc;
        from_slew = (*from_slews)[from_rf->index()];
      }
    }
  }
  if (selected_arc == nullptr || !std::isfinite(from_slew)
      || from_slew < 0.0f) {
    return false;
  }

  const sta::Sdc* sdc = scene->sdc();
  const sta::Instance* driver_inst = resizer.network()->instance(driver_pin);
  const sta::Pvt* pvt = sdc->pvt(driver_inst, min_max);
  if (pvt == nullptr) {
    pvt = sdc->operatingConditions(min_max);
  }
  context.driver_pvt = copyPvt(pvt);

  const float load_cap = resizer.staState()->graphDelayCalc()->loadCap(
      driver_pin, rf, scene, min_max);
  if (!std::isfinite(load_cap) || load_cap < 0.0f) {
    return false;
  }

  // OpenSTA subtracts the zero-load intrinsic delay from gateDelay, which
  // cancels in load-change deltas, leaving the gate model delay/slew deltas.
  const sta::GateTimingModel* model = selected_arc->gateModel(scene, min_max);
  DelayStageState stage;
  stage.input_slew = from_slew;
  stage.load_cap = load_cap;
  if (!tableDelay(model,
                  pvtValue(context.driver_pvt),
                  stage.input_slew,
                  stage.load_cap,
                  stage.current_model_delay,
                  stage.current_model_slew)) {
    return false;
  }

  context.driver = stage;
  context.driver_gate_models.push_back(model);
  context.driver_kind = InputDriverKind::kGateTable;
  return true;
}

// Primary input port driver model matching GraphDelayCalc::seedDrvrSlew:
// set_driving_cell, set_drive resistance, or fixed/ideal port.
bool prepareInputPortDriver(Resizer& resizer,
                            const sta::Path* path,
                            const sta::Pin* driver_pin,
                            const sta::MinMax* min_max,
                            PreparedInputTiming& context)
{
  const sta::StaState* sta = resizer.staState();
  const sta::Scene* scene = path->scene(sta);
  const sta::RiseFall* rf = path->transition(sta);
  sta::Port* port = resizer.network()->port(driver_pin);
  if (rf == nullptr || port == nullptr) {
    return false;
  }

  const sta::Sdc* sdc = scene->sdc();
  const sta::InputDrive* drive = sdc->findInputDrive(port);
  if (drive == nullptr) {
    context.driver_kind = InputDriverKind::kFixed;
    return true;
  }

  // OpenSTA annotates port driving-cell and drive-resistance delays onto the
  // wire edge from the port pin, so net derating applies.
  const sta::Sdc* derate_sdc = scene->sdcOverlayForDerate();
  if (derate_sdc == nullptr) {
    derate_sdc = sdc;
  }
  context.delay_derate = derate_sdc->timingDerateNet(
      driver_pin,
      path->isClock(sta) ? sta::PathClkOrData::clk : sta::PathClkOrData::data,
      rf,
      min_max);
  if (!std::isfinite(context.delay_derate)) {
    return false;
  }

  const sta::LibertyCell* drvr_cell = nullptr;
  const sta::LibertyPort* from_port = nullptr;
  const sta::DriveCellSlews* from_slews = nullptr;
  const sta::LibertyPort* to_port = nullptr;
  drive->driveCell(rf, min_max, drvr_cell, from_port, from_slews, to_port);
  if (drvr_cell != nullptr) {
    return prepareInputPortDriveCell(resizer,
                                     driver_pin,
                                     scene,
                                     rf,
                                     min_max,
                                     drvr_cell,
                                     from_port,
                                     from_slews,
                                     to_port,
                                     context);
  }

  float drive_res = 0.0f;
  bool has_drive_res = false;
  drive->driveResistance(rf, min_max, drive_res, has_drive_res);
  if (has_drive_res) {
    const float load_cap
        = sta->graphDelayCalc()->loadCap(driver_pin, rf, scene, min_max);
    if (!std::isfinite(drive_res) || drive_res < 0.0f
        || !std::isfinite(load_cap) || load_cap < 0.0f) {
      return false;
    }
    const sta::Vertex* drvr_vertex = resizer.graph()->pinDrvrVertex(driver_pin);
    context.driver_kind = InputDriverKind::kDriveResistance;
    context.drive_resistance = drive_res;
    context.drive_load_cap = load_cap;
    context.drive_slew_scales_with_cap
        = drvr_vertex == nullptr || !drvr_vertex->slewAnnotated(rf, min_max);
    return true;
  }

  context.driver_kind = InputDriverKind::kFixed;
  return true;
}

bool prepareInput(Resizer& resizer,
                  sta::Instance* target_inst,
                  const sta::Path* path,
                  float check_slew,
                  const sta::MinMax* min_max,
                  const sta::LibertyCellSeq& candidates,
                  PreparedInputTiming& context)
{
  const sta::StaState* sta = resizer.staState();
  const sta::Scene* scene = path->scene(sta);
  context.min_max = min_max;
  context.slew = check_slew;
  context.candidate_connected_input_caps.resize(candidates.size(), 0.0f);
  if (!std::isfinite(check_slew) || check_slew < 0.0f) {
    return false;
  }

  context.ideal_clock
      = path->isClock(sta)
        && scene->mode()->clkNetwork()->isIdealClock(path->pin(sta));
  if (context.ideal_clock) {
    return true;
  }

  if (!prepareInputCaps(resizer, target_inst, path, candidates, context)) {
    return false;
  }

  // Non-wire or non-port root drivers without a timing arc stay unmodeled and
  // are usable only when load capacitance is unchanged.
  const sta::Path* driver_path = path->prevPath();
  if (driver_path == nullptr || path->prevArc(sta) == nullptr
      || !path->prevArc(sta)->role()->isWire()) {
    return true;
  }

  sta::Pin* driver_pin = driver_path->pin(sta);
  sta::Network* network = resizer.network();
  sta::Instance* driver_inst = network->instance(driver_pin);
  if (driver_inst == target_inst) {
    return false;
  }

  if (driver_path->prevArc(sta) == nullptr) {
    if (network->isTopLevelPort(driver_pin)) {
      return prepareInputPortDriver(
          resizer, path, driver_pin, min_max, context);
    }
    return true;
  }

  return prepareInputDriver(resizer, path, driver_path, min_max, context);
}

bool checkMargin(const sta::CheckTimingModel* model,
                 const PreparedSetupHoldCheck& context,
                 float data_slew,
                 float clock_slew,
                 float& margin)
{
  if (model == nullptr) {
    return false;
  }

  // Liberty check arcs run from related clock to constrained data, in that
  // order.
  margin = sta::delayAsFloat(model->checkDelay(pvtValue(context.pvt),
                                               clock_slew,
                                               data_slew,
                                               context.related_out_cap,
                                               context.min_max,
                                               sta::PocvMode::scalar));
  return std::isfinite(margin);
}

bool hasUnmodeledCapChange(const PreparedInputTiming& input)
{
  if (input.ideal_clock || input.driver_kind != InputDriverKind::kUnmodeled) {
    return false;
  }
  return std::ranges::any_of(
      input.candidate_connected_input_caps, [&](const float cap) {
        return !std::isfinite(cap) || cap != input.current_connected_input_cap;
      });
}

bool prepareSetupHoldCheck(Resizer& resizer,
                           sta::Instance* inst,
                           const sta::PathEnd* end,
                           const sta::LibertyCellSeq& candidates,
                           PreparedSetupHoldCheck& context)
{
  const sta::StaState* sta = resizer.staState();
  const sta::Path* data_path = end->path();
  const sta::Path* clock_path = end->targetClkPath();
  const sta::Scene* scene = data_path->scene(sta);
  context.min_max = data_path->minMax(sta);
  const sta::LibertyCell* cell
      = resizer.network()->libertyCell(inst)->sceneCell(scene, context.min_max);
  if (cell == nullptr || clock_path == nullptr) {
    return false;
  }

  const sta::TimingArc* check_arc = matchingArc(end->checkArc(), cell);
  if (check_arc == nullptr) {
    return false;
  }

  context.pvt
      = copyPvt(resizer.sta()->pvt(inst, context.min_max, scene->sdc()));
  context.setup = check_arc->role() == sta::TimingRole::setup();
  context.baseline_slack = sta::delayAsFloat(end->slack(sta));
  context.check_derate = scene->sdc()->timingDerateInstance(
      clock_path->pin(sta),
      sta::TimingDerateCellType::cell_check,
      sta::PathClkOrData::data,
      data_path->transition(sta),
      context.min_max);
  for (sta::LibertyCell* candidate : candidates) {
    const sta::LibertyCell* candidate_cell
        = candidate->sceneCell(scene, context.min_max);
    const sta::TimingArc* arc = candidate_cell == nullptr
                                    ? nullptr
                                    : matchingArc(check_arc, candidate_cell);
    context.candidate_check_models.push_back(
        arc == nullptr ? nullptr : arc->checkModel(scene, context.min_max));
  }

  const sta::ClkNetwork* clock_network = scene->mode()->clkNetwork();
  const sta::RiseFall* clock_rf = check_arc->fromEdge()->asRiseFall();
  const float clock_slew
      = clock_network->isIdealClock(clock_path->pin(sta))
            ? clock_network->idealClkSlew(
                  clock_path->pin(sta),
                  clock_rf,
                  scene->checkClkSlewMinMax(context.min_max))
            : sta::delayAsFloat(resizer.graph()->slew(
                  clock_path->vertex(sta),
                  clock_rf,
                  scene->checkClkSlewIndex(context.min_max)));
  const float data_slew = sta::delayAsFloat(data_path->slew(sta));
  const sta::MinMax* clock_min_max = clock_path->minMax(sta);
  const sta::MinMax* waveform_min_max
      = scene->checkClkSlewMinMax(context.min_max);
  if (!prepareInput(resizer,
                    inst,
                    data_path,
                    data_slew,
                    context.min_max,
                    candidates,
                    context.data)
      || !prepareInput(resizer,
                       inst,
                       clock_path,
                       clock_slew,
                       clock_min_max,
                       candidates,
                       context.clock)) {
    return false;
  }

  // The check-slew analysis reuses the fixed clock topology, not its arrival
  // sense.  Its delay delta never replaces the capture-arrival delta.
  if (waveform_min_max != clock_min_max && !context.clock.ideal_clock) {
    context.clock_check_slew_input.emplace();
    if (!prepareInput(resizer,
                      inst,
                      clock_path,
                      clock_slew,
                      waveform_min_max,
                      candidates,
                      *context.clock_check_slew_input)) {
      return false;
    }
  }

  // When an unmodeled root driver sees a candidate cap change and the check
  // already has enough slack to skip safely, fail preparation so the collector
  // skips it instead of rejecting every cap-changing candidate at estimate().
  if (context.baseline_slack >= kUnscoredCheckSlackGuard
      && (hasUnmodeledCapChange(context.data)
          || hasUnmodeledCapChange(context.clock)
          || (context.clock_check_slew_input
              && hasUnmodeledCapChange(*context.clock_check_slew_input)))) {
    return false;
  }

  const sta::LibertyPort* related_out = check_arc->set()->relatedOut();
  if (related_out != nullptr) {
    const sta::Pin* pin = resizer.network()->findPin(inst, related_out->name());
    if (pin == nullptr) {
      return false;
    }

    context.related_out_cap = sta->graphDelayCalc()->loadCap(
        pin, data_path->transition(sta), scene, context.min_max);
  }

  return std::isfinite(context.baseline_slack)
         && std::isfinite(context.check_derate)
         && std::isfinite(context.related_out_cap)
         && checkMargin(end->checkArc()->checkModel(scene, context.min_max),
                        context,
                        data_slew,
                        clock_slew,
                        context.baseline_check_margin);
}

class SetupHoldCheckCollector : public sta::PathEndVisitor
{
 public:
  SetupHoldCheckCollector(Resizer& resizer,
                          sta::Instance* inst,
                          const sta::LibertyCellSeq& candidates,
                          std::vector<PreparedSetupHoldCheck>& checks,
                          std::string_view& failure_reason)
      : resizer_(resizer),
        inst_(inst),
        candidates_(candidates),
        checks_(checks),
        failure_reason_(failure_reason)
  {
  }

  sta::PathEndVisitor* copy() const override
  {
    return new SetupHoldCheckCollector(*this);
  }

  void visit(sta::PathEnd* end) override
  {
    if (!failure_reason_.empty() || !end->isCheck()) {
      return;
    }

    const sta::TimingRole* role = end->checkArc()->role();
    if (role != sta::TimingRole::setup() && role != sta::TimingRole::hold()) {
      return;
    }

    PreparedSetupHoldCheck check;
    if (!prepareSetupHoldCheck(resizer_, inst_, end, candidates_, check)) {
      // A check whose data path this estimator cannot model (an unusual
      // timing model, or a driver whose arc it cannot prepare) would make
      // every candidate of the register unscorable.  Skip it when its slack
      // covers any margin a VT or size change could move.
      const float slack = sta::delayAsFloat(end->slack(resizer_.staState()));
      if (std::isfinite(slack) && slack >= kUnscoredCheckSlackGuard) {
        RepairSetupProfiler::event("sequential_unscored_check_skipped");
        return;
      }
      failure_reason_ = "sequential_missing_check_context";
      return;
    }

    checks_.push_back(std::move(check));
  }

 private:
  Resizer& resizer_;
  sta::Instance* inst_;
  const sta::LibertyCellSeq& candidates_;
  std::vector<PreparedSetupHoldCheck>& checks_;
  std::string_view& failure_reason_;
};

bool estimateInputTimingForCap(const PreparedInputTiming& context,
                               float candidate_connected_input_cap,
                               double& arrival_delta,
                               float& slew)
{
  arrival_delta = 0.0;
  slew = context.slew;
  if (context.ideal_clock) {
    return true;
  }

  if (!std::isfinite(candidate_connected_input_cap)) {
    return false;
  }

  const float delta_cap
      = candidate_connected_input_cap - context.current_connected_input_cap;
  if (delta_cap == 0.0f) {
    return true;
  }

  switch (context.driver_kind) {
    case InputDriverKind::kUnmodeled:
      return false;
    case InputDriverKind::kFixed:
      return true;
    case InputDriverKind::kDriveResistance: {
      const float load_cap = context.drive_load_cap + delta_cap;
      if (!std::isfinite(load_cap) || load_cap < 0.0f) {
        return false;
      }
      arrival_delta = static_cast<double>(delta_cap) * context.drive_resistance
                      * context.delay_derate;
      if (context.drive_slew_scales_with_cap) {
        slew = std::max(0.0f,
                        context.slew + delta_cap * context.drive_resistance);
      }
      return std::isfinite(arrival_delta) && std::isfinite(slew);
    }
    case InputDriverKind::kGateTable:
      break;
  }

  if (!context.driver) {
    return false;
  }

  const DelayStageState& driver = *context.driver;
  const float load_cap = driver.load_cap + delta_cap;
  float delay = 0.0f;
  float model_slew = 0.0f;
  if (!std::isfinite(load_cap) || load_cap < 0.0f
      || !tableDelay(context.driver_gate_models.front(),
                     pvtValue(context.driver_pvt),
                     driver.input_slew,
                     load_cap,
                     delay,
                     model_slew)) {
    return false;
  }

  for (size_t index = 0; index < driver.output_slew_merge_arcs.size();
       ++index) {
    const OutputSlewMergeArc& arc = driver.output_slew_merge_arcs[index];
    float merge_delay = 0.0f;
    float merge_slew = 0.0f;
    if (!tableDelay(context.driver_gate_models[index + 1],
                    pvtValue(context.driver_pvt),
                    arc.input_slew,
                    load_cap,
                    merge_delay,
                    merge_slew)) {
      return false;
    }

    if (context.min_max->compare(merge_slew, model_slew)) {
      model_slew = merge_slew;
    }
  }

  // Preserve the measured wire contribution; only the driver table delta moves.
  arrival_delta = (static_cast<double>(delay) - driver.current_model_delay)
                  * context.delay_derate;
  slew = std::max(0.0f, context.slew + model_slew - driver.current_model_slew);
  return std::isfinite(arrival_delta) && std::isfinite(slew);
}

}  // namespace

struct SequentialTimingEstimator::PreparedFlipFlopTiming
{
  sta::LibertyCellSeq candidates;
  std::vector<PreparedSetupHoldCheck> checks;
  std::string_view prepare_failure_reason;
};

SequentialTimingEstimator::SequentialTimingEstimator(
    std::shared_ptr<const PreparedFlipFlopTiming> prepared_timing)
    : prepared_timing_(std::move(prepared_timing))
{
}

std::shared_ptr<const SequentialTimingEstimator>
SequentialTimingEstimator::prepare(Resizer& resizer, const Target& target)
{
  sta::Instance* inst = target.inst(resizer);
  sta::LibertyCell* cell
      = inst != nullptr ? resizer.network()->libertyCell(inst) : nullptr;
  const sta::Pin* target_pin = target.resolvedPin(resizer);
  const sta::LibertyPort* output
      = target_pin != nullptr ? resizer.network()->libertyPort(target_pin)
                              : nullptr;
  const RegisterOutputReject reject_reason
      = registerOutputRejectReason(cell, output);
  if (reject_reason != RegisterOutputReject::kNone) {
    // A cell with a timing-checked input that is not classified as a
    // register is the case to look at: set_debug_level RSZ sequential 1.
    debugPrint(resizer.logger(),
               utl::RSZ,
               "sequential",
               1,
               "no sequential estimator for {} ({}): {}",
               target_pin ? resizer.network()->pathName(target_pin) : "?",
               cell ? cell->name() : "?",
               registerOutputRejectName(reject_reason));
    return nullptr;
  }

  const ProfileScope profile("prepare_sequential");
  std::shared_ptr<PreparedFlipFlopTiming> prepared_timing
      = std::make_shared<PreparedFlipFlopTiming>();

  {
    // POCV/LVF runs are scored on mean delays and nominal check margins,
    // like the rest of the estimator; post-ECO STA has the final word.
    std::set<sta::LibertyCell*> candidates{cell};
    const auto add_candidate = [&](sta::LibertyCell* candidate) {
      if (isRegisterOutput(candidate,
                           candidate->findLibertyPort(output->name()))) {
        candidates.insert(candidate);
      }
    };
    for (sta::LibertyCell* candidate : resizer.getSwappableCells(cell)) {
      add_candidate(candidate);
    }

    for (sta::LibertyCell* candidate : resizer.getVTEquivCells(cell)) {
      add_candidate(candidate);
    }

    prepared_timing->candidates.assign(candidates.begin(), candidates.end());

    // Liberty roles identify constrained inputs, including scan-data inputs.
    std::set<const sta::LibertyPort*> data_ports;
    for (const sta::TimingArcSet* set : cell->timingArcSets()) {
      if (set->role() == sta::TimingRole::setup()
          || set->role() == sta::TimingRole::hold()) {
        data_ports.insert(set->to());
      }
    }

    SetupHoldCheckCollector visitor(resizer,
                                    inst,
                                    prepared_timing->candidates,
                                    prepared_timing->checks,
                                    prepared_timing->prepare_failure_reason);

    sta::VisitPathEnds visit_ends(resizer.staState());
    for (const sta::LibertyPort* port : data_ports) {
      const sta::Pin* pin = resizer.network()->findPin(inst, port->name());
      sta::Vertex* vertex
          = pin == nullptr ? nullptr : resizer.graph()->pinLoadVertex(pin);
      if (vertex == nullptr) {
        prepared_timing->prepare_failure_reason = "sequential_missing_data_pin";
        break;
      }

      visit_ends.visitPathEnds(vertex, &visitor);
      if (!prepared_timing->prepare_failure_reason.empty()) {
        break;
      }
    }

    if (data_ports.empty() && prepared_timing->prepare_failure_reason.empty()) {
      prepared_timing->prepare_failure_reason
          = "sequential_missing_check_context";
    }
  }

  debugPrint(resizer.logger(),
             utl::RSZ,
             "sequential",
             1,
             "sequential estimator for {}: {} checks, {} candidates{}{}",
             resizer.network()->pathName(target_pin),
             prepared_timing->checks.size(),
             prepared_timing->candidates.size(),
             prepared_timing->prepare_failure_reason.empty() ? "" : ", ",
             prepared_timing->prepare_failure_reason);
  RepairSetupProfiler::event("sequential_active_checks",
                             prepared_timing->checks.size());
  RepairSetupProfiler::event("sequential_candidate_cells_prepared",
                             prepared_timing->candidates.size());
  return std::shared_ptr<const SequentialTimingEstimator>(
      new SequentialTimingEstimator(std::move(prepared_timing)));
}

SequentialTimingEstimator::Result SequentialTimingEstimator::estimate(
    const sta::LibertyCell* candidate_cell) const
{
  if (!prepared_timing_->prepare_failure_reason.empty()) {
    return {.reason = prepared_timing_->prepare_failure_reason};
  }

  const sta::LibertyCellSeq::const_iterator candidate
      = std::ranges::find(prepared_timing_->candidates, candidate_cell);
  if (candidate == prepared_timing_->candidates.end()) {
    return {.reason = "sequential_missing_candidate_cell"};
  }

  const size_t index = candidate - prepared_timing_->candidates.begin();
  Result result{.legal = true, .reason = "sequential_estimate_legal"};
  for (const PreparedSetupHoldCheck& check : prepared_timing_->checks) {
    double data_delta = 0.0;
    double clock_delta = 0.0;
    float data_slew = 0.0f;
    float clock_slew = 0.0f;
    float candidate_check_margin = 0.0f;
    if (!estimateInputTimingForCap(
            check.data,
            check.data.candidate_connected_input_caps[index],
            data_delta,
            data_slew)
        || !estimateInputTimingForCap(
            check.clock,
            check.clock.candidate_connected_input_caps[index],
            clock_delta,
            clock_slew)) {
      return {.reason = "sequential_missing_candidate_model"};
    }

    if (check.clock_check_slew_input) {
      double unused_arrival_delta = 0.0;
      const PreparedInputTiming& clock_check_slew_input
          = *check.clock_check_slew_input;
      if (!estimateInputTimingForCap(
              clock_check_slew_input,
              clock_check_slew_input.candidate_connected_input_caps[index],
              unused_arrival_delta,
              clock_slew)) {
        return {.reason = "sequential_missing_candidate_model"};
      }
    }

    if (!checkMargin(check.candidate_check_models[index],
                     check,
                     data_slew,
                     clock_slew,
                     candidate_check_margin)) {
      return {.reason = "sequential_missing_candidate_model"};
    }

    const double margin_delta = (static_cast<double>(candidate_check_margin)
                                 - check.baseline_check_margin)
                                * check.check_derate;
    // Setup = clock - data - setup; hold = data - clock - hold.
    // Signed Liberty constraints (including negative hold) keep the same signs.
    const double slack_delta
        = (check.setup ? clock_delta - data_delta : data_delta - clock_delta)
          - margin_delta;
    const double after = check.baseline_slack + slack_delta;
    const double loss = std::max(0.0, -slack_delta);
    const double weight = std::clamp(
        1.0 - std::min(check.baseline_slack, after) / kSideSlackWeightCutoff,
        0.0,
        1.0);
    result.weighted_side_slack_loss = std::max(
        result.weighted_side_slack_loss, static_cast<float>(weight * loss));
    result.max_side_slack_loss
        = std::max(result.max_side_slack_loss, static_cast<float>(loss));
    // A newly created violation -- the check had slack and the swap removes it
    // -- is a hard reject.  Worsening an already-violating setup input is only
    // charged as weighted loss above, which the caller trades against the
    // output gain; hold stays strict because a hold failure is functional.
    const bool was_violating = check.baseline_slack < 0.0;
    if (after
            < std::min(0.0, check.baseline_slack) - kSideSlackViolationTolerance
        && (!check.setup || !was_violating)) {
      result.legal = false;
      result.reason = check.setup ? "sequential_setup_violation"
                                  : "sequential_hold_violation";
    }
  }

  return result;
}

}  // namespace rsz

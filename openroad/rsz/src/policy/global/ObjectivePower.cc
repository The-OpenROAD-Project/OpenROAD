// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "policy/global/ObjectivePower.hh"

#include <array>
#include <boost/container/small_vector.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "db_sta/dbSta.hh"
#include "policy/global/LrState.hh"
#include "rsz/Resizer.hh"
#include "sta/FuncExpr.hh"
#include "sta/Fuzzy.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/InternalPower.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/PowerClass.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Sta.hh"
#include "sta/TimingArc.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

using Op = sta::FuncExpr::Op;

constexpr float kUnknownDuty = 0.5f;
constexpr int kMaxExprPorts = 16;

struct ExprPorts
{
  std::array<const sta::LibertyPort*, kMaxExprPorts> ports{};
  int count = 0;
  bool overflow = false;

  int indexOf(const sta::LibertyPort* port) const
  {
    for (int i = 0; i < count; ++i) {
      if (ports[i] == port) {
        return i;
      }
    }
    return -1;
  }
};

void collectPorts(const sta::FuncExpr* expr, ExprPorts& ports)
{
  switch (expr->op()) {
    case Op::port:
      if (ports.indexOf(expr->port()) < 0) {
        if (ports.count == kMaxExprPorts) {
          ports.overflow = true;
        } else {
          ports.ports[ports.count++] = expr->port();
        }
      }
      return;
    case Op::not_:
      collectPorts(expr->left(), ports);
      return;
    case Op::and_:
    case Op::or_:
    case Op::xor_:
      collectPorts(expr->left(), ports);
      collectPorts(expr->right(), ports);
      return;
    case Op::one:
    case Op::zero:
      return;
  }
}

bool evalExpr(const sta::FuncExpr* expr,
              const ExprPorts& ports,
              const uint32_t values)
{
  switch (expr->op()) {
    case Op::port: {
      const int idx = ports.indexOf(expr->port());
      return idx >= 0 && ((values >> static_cast<unsigned>(idx)) & 1u) != 0;
    }
    case Op::not_:
      return !evalExpr(expr->left(), ports, values);
    case Op::and_:
      return evalExpr(expr->left(), ports, values)
             && evalExpr(expr->right(), ports, values);
    case Op::or_:
      return evalExpr(expr->left(), ports, values)
             || evalExpr(expr->right(), ports, values);
    case Op::xor_:
      return evalExpr(expr->left(), ports, values)
             != evalExpr(expr->right(), ports, values);
    case Op::one:
      return true;
    case Op::zero:
      return false;
  }
  return false;
}

const PowerPin* findPin(const GatePowerInputs& gate, const std::string& name)
{
  for (const PowerPin& pin : gate.pins) {
    if (pin.port->name() == name) {
      return &pin;
    }
  }
  return nullptr;
}

float stateDuty(const sta::LibertyPort* state, const GatePowerInputs& gate)
{
  for (const PowerPin& pin : gate.pins) {
    const sta::FuncExpr* func = pin.port->function();
    if (func != nullptr && func->op() == Op::port
        && func->port()->name() == state->name()) {
      return pin.activity.duty;
    }
  }
  return kUnknownDuty;
}

float portDuty(const sta::LibertyPort* port, const GatePowerInputs& gate)
{
  if (port->direction()->isInternal()) {
    return stateDuty(port, gate);
  }
  const PowerPin* pin = findPin(gate, port->name());
  return pin != nullptr ? pin->activity.duty : 0.0f;
}

template <typename Pred>
float sumDuty(const ExprPorts& ports,
              const GatePowerInputs& gate,
              const int skip,
              Pred&& pred)
{
  std::array<float, kMaxExprPorts> duties{};
  for (int i = 0; i < ports.count; ++i) {
    duties[i] = portDuty(ports.ports[i], gate);
  }
  double duty = 0.0;
  const uint32_t assignments = 1u << static_cast<unsigned>(ports.count);
  for (uint32_t values = 0; values < assignments; ++values) {
    if (!pred(values)) {
      continue;
    }
    double prob = 1.0;
    for (int i = 0; i < ports.count; ++i) {
      if (i != skip) {
        prob *= ((values >> static_cast<unsigned>(i)) & 1u) != 0
                    ? duties[i]
                    : 1.0 - duties[i];
      }
    }
    duty += prob;
  }
  return static_cast<float>(duty);
}

bool isSignalPort(const sta::LibertyPort* port)
{
  return port != nullptr
         && (port->direction()->isAnyInput()
             || port->direction()->isAnyOutput());
}

// P(BooleanDiff(expr, port) AND when), matching OpenSTA's Power::evalDiffDuty.
// When `when` is null, skips `port` in the product (matching exprDiffDuty).
float exprDiffWhenDuty(const sta::FuncExpr* expr,
                       const sta::LibertyPort* port,
                       const sta::FuncExpr* when,
                       const GatePowerInputs& gate)
{
  ExprPorts ports;
  collectPorts(expr, ports);
  if (when != nullptr) {
    collectPorts(when, ports);
  }
  if (ports.overflow) {
    return kUnknownDuty;
  }
  const int index = ports.indexOf(port);
  if (index < 0) {
    return 0.0f;
  }
  const uint32_t bit = 1u << static_cast<unsigned>(index);
  if (when == nullptr) {
    return sumDuty(ports, gate, index, [&](const uint32_t values) {
      return (values & bit) == 0
             && evalExpr(expr, ports, values)
                    != evalExpr(expr, ports, values | bit);
    });
  }
  return sumDuty(ports, gate, /*skip=*/-1, [&](const uint32_t values) {
    return evalExpr(when, ports, values)
           && evalExpr(expr, ports, values & ~bit)
                  != evalExpr(expr, ports, values | bit);
  });
}

float relatedInputDuty(const sta::FuncExpr* func,
                       const sta::InternalPower* pwr,
                       const GatePowerInputs& gate)
{
  const sta::LibertyPort* related = pwr->relatedPort();
  if (func != nullptr && func->hasPort(related)) {
    return exprDiffWhenDuty(func, related, pwr->when(), gate);
  }
  if (pwr->when() != nullptr) {
    return exprDuty(pwr->when(), gate);
  }
  return kUnknownDuty;
}

bool keepsTransition(const sta::LibertyCell* cell,
                     const sta::LibertyPort* from,
                     const sta::LibertyPort* to)
{
  const sta::TimingArcSetSeq& arc_sets = cell->timingArcSets(from, to);
  if (arc_sets.empty()) {
    return true;
  }
  const sta::TimingSense sense = arc_sets[0]->sense();
  return sense == sta::TimingSense::positive_unate
         || sense == sta::TimingSense::non_unate;
}

}  // namespace

float exprDuty(const sta::FuncExpr* expr, const GatePowerInputs& gate)
{
  ExprPorts ports;
  collectPorts(expr, ports);
  if (ports.overflow) {
    return kUnknownDuty;
  }
  return sumDuty(ports, gate, /*skip=*/-1, [&](const uint32_t values) {
    return evalExpr(expr, ports, values);
  });
}

float exprDiffDuty(const sta::FuncExpr* expr,
                   const sta::LibertyPort* port,
                   const GatePowerInputs& gate)
{
  return exprDiffWhenDuty(expr, port, nullptr, gate);
}

void ObjectivePower::cacheActivities(sta::dbSta* sta, const sta::Scene* scene)
{
  network_ = sta->network();
  scene_ = scene;
  pvt_ = scene->sdc()->operatingConditions(sta::MinMax::max());
  activities_.clear();
  std::unique_ptr<sta::LeafInstanceIterator> inst_iter(
      network_->leafInstanceIterator());
  while (inst_iter->hasNext()) {
    const sta::Instance* inst = inst_iter->next();
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        network_->pinIterator(inst));
    while (pin_iter->hasNext()) {
      const sta::Pin* pin = pin_iter->next();
      if (isSignalPort(network_->libertyPort(pin))) {
        const sta::PwrActivity activity = sta->activity(pin, scene);
        activities_[pin]
            = {.density = activity.density(), .duty = activity.duty()};
      }
    }
  }
}

const PinActivity* ObjectivePower::activity(const sta::Pin* pin) const
{
  auto it = activities_.find(pin);
  return it != activities_.end() ? &it->second : nullptr;
}

GatePowerInputs ObjectivePower::gateInputs(const sta::Instance* inst) const
{
  GatePowerInputs gate;
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network_->pinIterator(inst));
  while (pin_iter->hasNext()) {
    const sta::Pin* pin = pin_iter->next();
    const sta::LibertyPort* port = network_->libertyPort(pin);
    if (!isSignalPort(port)) {
      continue;
    }
    PowerPin power_pin;
    power_pin.port = port;
    if (const PinActivity* pin_activity = activity(pin)) {
      power_pin.activity = *pin_activity;
    }
    if (port->direction()->isAnyInput()) {
      readFanin(pin, power_pin);
    }
    gate.pins.push_back(power_pin);
  }
  return gate;
}

void ObjectivePower::readFanin(const sta::Pin* pin, PowerPin& power_pin) const
{
  const sta::PinSet* drivers = network_->drivers(pin);
  if (drivers == nullptr) {
    return;
  }
  for (const sta::Pin* driver : *drivers) {
    const sta::LibertyPort* driver_port = network_->libertyPort(driver);
    if (network_->isTopLevelPort(driver) || driver_port == nullptr) {
      continue;
    }
    if (const PinActivity* driver_activity = activity(driver)) {
      power_pin.fanin_density = driver_activity->density;
    }
    power_pin.fanin_voltage = portVoltage(driver_port);
    return;
  }
}

float ObjectivePower::power(sta::LibertyCell* cell,
                            const float leakage,
                            const GatePowerInputs& gate) const
{
  if (!total_power_) {
    return leakage;
  }
  return leakage + internalPower(cell, gate) + inputSwitchingPower(cell, gate);
}

float ObjectivePower::internalPower(sta::LibertyCell* cell,
                                    const GatePowerInputs& gate) const
{
  const sta::LibertyCell* scene_cell = sceneCell(cell);
  if (scene_cell == nullptr) {
    return 0.0f;
  }
  float internal = 0.0f;
  for (const PowerPin& pin : gate.pins) {
    const sta::LibertyPort* scene_port
        = scene_cell->findLibertyPort(pin.port->name());
    if (scene_port == nullptr) {
      continue;
    }
    if (scene_port->direction()->isAnyOutput()) {
      internal += outputInternalPower(scene_cell, scene_port, pin, gate);
    }
    if (scene_port->direction()->isAnyInput()) {
      internal += inputInternalPower(scene_cell, scene_port, pin, gate);
    }
  }
  return internal;
}

float ObjectivePower::inputSwitchingPower(const sta::LibertyCell* cell,
                                          const GatePowerInputs& gate) const
{
  float switching = 0.0f;
  for (const PowerPin& pin : gate.pins) {
    if (!pin.port->direction()->isAnyInput()) {
      continue;
    }
    const float c_in
        = portInputCap(cell, pin.port->name().c_str(), sta::MinMax::max());
    switching += 0.5f * c_in * pin.fanin_voltage * pin.fanin_voltage
                 * pin.fanin_density;
  }
  return switching;
}

float ObjectivePower::inputInternalPower(const sta::LibertyCell* scene_cell,
                                         const sta::LibertyPort* scene_port,
                                         const PowerPin& pin,
                                         const GatePowerInputs& gate) const
{
  float internal = 0.0f;
  for (const sta::InternalPower& pwr : scene_cell->internalPowers()) {
    if (pwr.port() != scene_port) {
      continue;
    }
    const float load_cap
        = scene_port->direction()->isAnyOutput() ? pin.load_cap : 0.0f;
    const float energy
        = tableEnergy(&pwr, pin.slew, /*invert=*/false, load_cap);
    const float duty
        = pwr.when() != nullptr ? exprDuty(pwr.when(), gate) : 1.0f;
    internal += energy * duty * pin.activity.density;
  }
  return internal;
}

float ObjectivePower::outputInternalPower(const sta::LibertyCell* scene_cell,
                                          const sta::LibertyPort* scene_port,
                                          const PowerPin& pin,
                                          const GatePowerInputs& gate) const
{
  const sta::FuncExpr* func = scene_port->function();
  struct Entry
  {
    const sta::InternalPower* pwr = nullptr;
    const PowerPin* from_pin = nullptr;
    float density = 0.0f;
    float duty = 0.0f;
  };
  boost::container::small_vector<Entry, 32> entries;
  boost::container::small_vector<std::pair<const sta::LibertyPort*, float>, 4>
      pg_sums;
  auto pgSum = [&pg_sums](const sta::LibertyPort* pg_pin) -> float& {
    for (auto& [pg, sum] : pg_sums) {
      if (pg == pg_pin) {
        return sum;
      }
    }
    return pg_sums.emplace_back(pg_pin, 0.0f).second;
  };

  for (const sta::InternalPower& pwr : scene_cell->internalPowers()) {
    if (pwr.port() != scene_port || pwr.relatedPort() == nullptr) {
      continue;
    }
    const PowerPin* from_pin = findPin(gate, pwr.relatedPort()->name());
    if (from_pin == nullptr) {
      continue;
    }
    const float density = from_pin->activity.density;
    const float duty = relatedInputDuty(func, &pwr, gate);
    pgSum(pwr.relatedPgPin()) += density * duty;
    entries.push_back({
        .pwr = &pwr,
        .from_pin = from_pin,
        .density = density,
        .duty = duty,
    });
  }

  float internal = 0.0f;
  for (const Entry& entry : entries) {
    const float sum = pgSum(entry.pwr->relatedPgPin());
    if (sum == 0.0f) {
      continue;
    }
    const bool keep
        = keepsTransition(scene_cell, entry.pwr->relatedPort(), scene_port);
    const float energy
        = tableEnergy(entry.pwr, entry.from_pin->slew, !keep, pin.load_cap);
    internal
        += (entry.density * entry.duty / sum) * energy * pin.activity.density;
  }
  return internal;
}

float ObjectivePower::tableEnergy(const sta::InternalPower* pwr,
                                  const RiseFallSlews& slews,
                                  const bool invert,
                                  const float load_cap) const
{
  float energy = 0.0f;
  int count = 0;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const sta::RiseFall* in_rf = invert ? rf->opposite() : rf;
    const float slew = slews[in_rf->index()];
    if (!sta::fuzzyInf(slew)) {
      energy += pwr->power(rf, pvt_, slew, load_cap);
      ++count;
    }
  }
  return count > 0 ? energy / count : energy;
}

sta::LibertyCell* ObjectivePower::sceneCell(sta::LibertyCell* cell) const
{
  return scene_ != nullptr ? cell->sceneCell(scene_, sta::MinMax::max()) : cell;
}

float ObjectivePower::portVoltage(const sta::LibertyPort* port) const
{
  const sta::LibertyCell* cell = sceneCell(port->libertyCell());
  const sta::LibertyLibrary* library
      = (cell != nullptr ? cell : port->libertyCell())->libertyLibrary();
  const sta::LibertyPort* pg_port = port->relatedPowerPort();
  if (pg_port != nullptr) {
    float voltage = 0.0f;
    bool exists = false;
    library->supplyVoltage(pg_port->voltageName(), voltage, exists);
    if (exists) {
      return voltage;
    }
  }
  const sta::Pvt* pvt
      = pvt_ != nullptr ? pvt_ : library->defaultOperatingConditions();
  return pvt != nullptr ? pvt->voltage() : 0.0f;
}

GatePowerInputs sizingPowerInputs(const ObjectivePower& power,
                                  Resizer& resizer,
                                  const sta::Instance* inst,
                                  const sta::MinMax* min_max)
{
  if (!power.totalPower()) {
    return {};
  }
  GatePowerInputs gate = power.gateInputs(inst);
  sta::dbSta* sta = resizer.sta();
  const sta::Scene* scene = sta->cmdScene();
  const RiseFallSlews target_slews{
      resizer.targetSlew(sta::RiseFall::rise()),
      resizer.targetSlew(sta::RiseFall::fall()),
  };
  for (PowerPin& pin : gate.pins) {
    if (pin.port->direction()->isAnyInput()) {
      pin.slew = target_slews;
    }
    if (pin.port->direction()->isAnyOutput()) {
      const sta::Pin* sta_pin = sta->network()->findPin(inst, pin.port);
      pin.load_cap = sta->graphDelayCalc()->loadCap(sta_pin, scene, min_max);
    }
  }
  return gate;
}

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <unordered_map>
#include <vector>

#include "sta/Transition.hh"

namespace sta {
class dbSta;
class FuncExpr;
class InternalPower;
class Instance;
class LibertyCell;
class LibertyPort;
class MinMax;
class Network;
class Pin;
class Pvt;
class Scene;
}  // namespace sta

namespace rsz {

class Resizer;

using RiseFallSlews = std::array<float, sta::RiseFall::index_count>;

struct PinActivity
{
  float density = 0.0f;
  float duty = 0.0f;
};

struct PowerPin
{
  const sta::LibertyPort* port = nullptr;
  PinActivity activity;
  RiseFallSlews slew{};  // Input pins: rise/fall slews (s).
  float fanin_density
      = 0.0f;  // Input pins: driver net density (0 for top ports).
  float fanin_voltage = 0.0f;  // Input pins: driver supply voltage.
  float load_cap = 0.0f;       // Output pins: load capacitance (F).
};

struct GatePowerInputs
{
  std::vector<PowerPin> pins;
};

// Objective power model for global sizing. Under kLeakage returns static
// leakage; under kTotal returns leakage + Liberty internal power (OpenSTA
// formulas) + fanin switching power (0.5 * C_in * V^2 * density).
//
// cacheActivities() and gateInputs() run on the main thread; power(),
// internalPower(), and inputSwitchingPower() are worker-thread safe.
class ObjectivePower
{
 public:
  void setTotalPower(bool total) { total_power_ = total; }
  bool totalPower() const { return total_power_; }

  // MAIN THREAD. Caches OpenSTA switching activities for all leaf signal pins.
  void cacheActivities(sta::dbSta* sta, const sta::Scene* scene);
  const PinActivity* activity(const sta::Pin* pin) const;

  // MAIN THREAD. Signal pins of `inst` with cached activities and fanin
  // density/voltage (slews and loads left at 0 for the caller).
  GatePowerInputs gateInputs(const sta::Instance* inst) const;

  float power(sta::LibertyCell* cell,
              float leakage,
              const GatePowerInputs& gate) const;
  float internalPower(sta::LibertyCell* cell,
                      const GatePowerInputs& gate) const;
  float inputSwitchingPower(const sta::LibertyCell* cell,
                            const GatePowerInputs& gate) const;

 private:
  void readFanin(const sta::Pin* pin, PowerPin& power_pin) const;
  float inputInternalPower(const sta::LibertyCell* scene_cell,
                           const sta::LibertyPort* scene_port,
                           const PowerPin& pin,
                           const GatePowerInputs& gate) const;
  float outputInternalPower(const sta::LibertyCell* scene_cell,
                            const sta::LibertyPort* scene_port,
                            const PowerPin& pin,
                            const GatePowerInputs& gate) const;
  float tableEnergy(const sta::InternalPower* pwr,
                    const RiseFallSlews& slews,
                    bool invert,
                    float load_cap) const;
  sta::LibertyCell* sceneCell(sta::LibertyCell* cell) const;
  float portVoltage(const sta::LibertyPort* port) const;

  bool total_power_ = false;
  sta::Network* network_ = nullptr;
  const sta::Scene* scene_ = nullptr;
  const sta::Pvt* pvt_ = nullptr;
  std::unordered_map<const sta::Pin*, PinActivity> activities_;
};

// MAIN THREAD. GatePowerInputs for `inst` using Resizer target slews and
// current `min_max` output loads. Empty under the leakage objective.
GatePowerInputs sizingPowerInputs(const ObjectivePower& power,
                                  Resizer& resizer,
                                  const sta::Instance* inst,
                                  const sta::MinMax* min_max);

// Probability that `expr` is true under independent input duties in `gate`.
float exprDuty(const sta::FuncExpr* expr, const GatePowerInputs& gate);

// Probability that toggling `port` toggles `expr` (Boolean difference duty).
float exprDiffDuty(const sta::FuncExpr* expr,
                   const sta::LibertyPort* port,
                   const GatePowerInputs& gate);

}  // namespace rsz

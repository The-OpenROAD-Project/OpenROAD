// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#include "boost/container/small_vector.hpp"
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
class SizingPowerCache;

namespace detail {
struct CompiledCellPower;
struct InstancePowerCache;

constexpr float kUnknownDuty = 0.5f;
constexpr int kMaxExprPorts = 16;

struct ExprPorts
{
  std::array<const sta::LibertyPort*, kMaxExprPorts> ports{};
  int count = 0;
  bool overflow = false;

  int indexOf(const sta::LibertyPort* port) const;
};

void collectPorts(const sta::FuncExpr* expr, ExprPorts& ports);
bool evalExpr(const sta::FuncExpr* expr,
              const ExprPorts& ports,
              uint32_t values);
bool isSignalPort(const sta::LibertyPort* port);
bool keepsTransition(const sta::LibertyCell* cell,
                     const sta::LibertyPort* from,
                     const sta::LibertyPort* to);
}  // namespace detail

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

struct CellDriver
{
  const sta::Pin* pin = nullptr;
  const sta::LibertyPort* port = nullptr;
};

// First non-top-level cell driver pin and its Liberty port for `pin`, or nulls.
CellDriver findCellDriver(sta::Network* network, const sta::Pin* pin);

// Objective power model for global sizing. Under kLeakage returns static
// leakage; under kTotal returns leakage + Liberty internal power (OpenSTA
// formulas) + fanin switching power (0.5 * C_in * V^2 * density).
//
// cacheActivities(), prepareForSizing(), refreshFaninVoltages(),
// evaluateInstanceForSizing(), prepareSnapshot(), and gateInputs() run on the
// main thread; EvalSnapshot evaluation, power(), internalPower(), and
// inputSwitchingPower() are worker-thread safe while no main-thread mutator
// runs concurrently.
class ObjectivePower
{
 public:
  struct PortLoad
  {
    const sta::LibertyPort* port = nullptr;
    float load_cap = 0.0f;
  };

  // Worker-safe frozen power evaluation handle for one gate and its candidate
  // cells. Uses the compiled SizingPowerCache when eligible, or falls back to
  // general ObjectivePower::power() with captured GatePowerInputs.
  class EvalSnapshot
  {
   public:
    float evaluateCurrent(sta::LibertyCell* cell, float leakage) const;
    float evaluateCandidate(size_t index,
                            sta::LibertyCell* cell,
                            float leakage) const;

   private:
    friend class ObjectivePower;
    friend class SizingPowerCache;

    const SizingPowerCache* sizing_cache_ = nullptr;
    const detail::InstancePowerCache* inst_power_ = nullptr;
    const detail::CompiledCellPower* cur_power_ = nullptr;
    boost::container::small_vector<const detail::CompiledCellPower*, 16>
        cand_powers_;
    boost::container::small_vector<float, 2> output_loads_;

    const ObjectivePower* objective_power_ = nullptr;
    GatePowerInputs power_inputs_;
  };

  ObjectivePower();
  ~ObjectivePower();
  ObjectivePower(const ObjectivePower&) = delete;
  ObjectivePower& operator=(const ObjectivePower&) = delete;

  void setTotalPower(bool total) { total_power_ = total; }
  bool totalPower() const { return total_power_; }

  // MAIN THREAD. Caches OpenSTA switching activities for all leaf signal pins
  // and invalidates any previously compiled sizing cache.
  void cacheActivities(sta::dbSta* sta, const sta::Scene* scene);
  const PinActivity* activity(const sta::Pin* pin) const;

  // MAIN THREAD. Precomputes static per-instance power caches and target slews
  // for fast worker-safe evaluation across GlobalSizing iterations.
  void prepareForSizing(Resizer& resizer);
  bool sizingCacheReady() const { return sizing_cache_ != nullptr; }

  // MAIN THREAD. Refreshes cached fanin switching coefficients after cell
  // swaps when the active scene has differing supply voltages.
  void refreshFaninVoltages();

  // MAIN THREAD. Evaluates `cell` on `inst` using the compiled sizing cache
  // when available, falling back to power() otherwise.
  float evaluateInstanceForSizing(Resizer& resizer,
                                  const sta::Instance* inst,
                                  sta::LibertyCell* cell,
                                  float leakage,
                                  const sta::MinMax* min_max);

  // MAIN THREAD. Freezes a worker-safe EvalSnapshot for `inst` and `candidates`
  // using `known_output_loads` (falling back to live loadCap for any omitted
  // output pins).
  EvalSnapshot prepareSnapshot(Resizer& resizer,
                               const sta::Instance* inst,
                               sta::LibertyCell* cur_cell,
                               std::span<sta::LibertyCell* const> candidates,
                               std::span<const PortLoad> known_output_loads,
                               const sta::MinMax* min_max);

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

  // Exposed for unit testing of compiled fast-vs-fallback classification.
  SizingPowerCache* sizingCache() { return sizing_cache_.get(); }

 private:
  friend class SizingPowerCache;

  EvalSnapshot fallbackSnapshot(Resizer& resizer,
                                const sta::Instance* inst,
                                std::span<const PortLoad> known_output_loads,
                                const sta::MinMax* min_max) const;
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
  std::unique_ptr<SizingPowerCache> sizing_cache_;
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

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "ObjectivePower.hh"
#include "absl/container/flat_hash_map.h"
#include "boost/container/small_vector.hpp"

namespace sta {
class Instance;
class InternalPower;
class LibertyCell;
class LibertyPort;
class MinMax;
class Pin;
}  // namespace sta

namespace rsz {

class Resizer;

// Pre-sliced 1D piecewise-linear energy curve over load_cap at fixed
// target_slews and PVT.
class CapCurve1D
{
 public:
  static CapCurve1D constant(float value);
  static CapCurve1D fallback();
  static CapCurve1D fromSamples(std::span<const float> caps,
                                std::span<const double> vals);

  bool useFallback() const { return use_fallback_; }
  float eval(float load_cap) const;

 private:
  struct Knot
  {
    float cap = 0.0f;
    double val = 0.0;
    double slope = 0.0;
  };

  bool use_fallback_ = false;
  float const_val_ = 0.0f;
  std::vector<Knot> knots_;
};

namespace detail {

struct PortLayout
{
  struct PortSpec
  {
    std::string name;
    bool is_input = false;
    bool is_output = false;
    auto operator<=>(const PortSpec&) const = default;
  };
  std::vector<PortSpec> ports;
  int num_inputs = 0;
  int num_outputs = 0;
  int num_duty_vars = 0;  // <= 6 for bitmask evaluation, else fallback.
  auto operator<=>(const PortLayout& other) const
  {
    return ports <=> other.ports;
  }
};

struct CondInputPower
{
  int port_idx = 0;
  uint64_t when_mask = 0;
  float const_energy = 0.0f;
};

struct OutputEntry
{
  int related_port_idx = 0;
  int pg_idx = 0;
  bool has_duty_mask = false;
  uint64_t duty_mask = 0;  // Uses kUnknownDuty when !has_duty_mask.
  bool invert = false;
  const sta::InternalPower* pwr = nullptr;
  CapCurve1D energy_curve;
};

struct OutputGroup
{
  int output_ordinal = 0;
  int out_port_idx = 0;
  int pg_count = 0;
  uint32_t begin = 0;
  uint32_t end = 0;
};

struct CompiledCellPower
{
  const sta::LibertyCell* cell = nullptr;
  const PortLayout* layout = nullptr;
  bool fast_ok = false;
  boost::container::small_vector<float, 8> input_caps;
  boost::container::small_vector<float, 8> uncond_input_energy;
  std::vector<CondInputPower> cond_input_pwrs;
  std::vector<OutputEntry> output_entries;
  boost::container::small_vector<OutputGroup, 2> output_groups;
};

struct InstancePowerCache
{
  const PortLayout* layout = nullptr;
  bool fast_ok = false;
  uint32_t pin_offset = 0;
  uint32_t input_offset = 0;
  uint32_t minterm_offset = 0;
  uint32_t output_offset = 0;
};

}  // namespace detail

// Precompiled per-cell and per-instance power tables for fast worker-safe
// evaluation across GlobalSizing iterations under the total-power objective.
class SizingPowerCache
{
 public:
  SizingPowerCache(const ObjectivePower& owner, Resizer& resizer);

  SizingPowerCache(const SizingPowerCache&) = delete;
  SizingPowerCache& operator=(const SizingPowerCache&) = delete;

  void refreshFaninVoltages();

  float evaluateInstance(Resizer& resizer,
                         const sta::Instance* inst,
                         sta::LibertyCell* cell,
                         float leakage,
                         const sta::MinMax* min_max);

  ObjectivePower::EvalSnapshot prepareSnapshot(
      Resizer& resizer,
      const sta::Instance* inst,
      sta::LibertyCell* cur_cell,
      std::span<sta::LibertyCell* const> candidates,
      std::span<const ObjectivePower::PortLoad> known_output_loads,
      const sta::MinMax* min_max);

  // Worker-safe once main-thread snapshot preparation finishes.
  float evaluateFast(const detail::CompiledCellPower& cell_pwr,
                     float leakage,
                     const detail::InstancePowerCache& inst_pwr,
                     std::span<const float> output_loads) const;

  // Exposed for unit testing fast-vs-fallback classification.
  bool canFastEvaluate(const sta::Instance* inst, sta::LibertyCell* cell);
  size_t outputCount(const sta::Instance* inst) const;

 private:
  struct FaninVoltageEntry
  {
    uint32_t coeff_idx = 0;
    float half_density = 0.0f;
    const sta::Pin* driver_pin = nullptr;
  };

  void detectUniformVoltage();
  void populateInstanceCache(const sta::Instance* inst);
  const detail::PortLayout* internLayout(detail::PortLayout layout);
  float cachedPortVoltage(const sta::LibertyPort* port);

  const detail::CompiledCellPower* prepareCell(sta::LibertyCell* cell);
  const detail::InstancePowerCache* instanceCache(
      const sta::Instance* inst) const;

  bool compileInternalPowers(
      const sta::LibertyCell* scene_cell,
      std::span<const sta::LibertyPort* const> scene_ports,
      detail::CompiledCellPower& compiled) const;
  CapCurve1D buildCapCurve1D(const sta::InternalPower* pwr, bool invert) const;
  float evalOutputInternalPower(const detail::CompiledCellPower& cell_pwr,
                                const detail::InstancePowerCache& inst_pwr,
                                std::span<const float> output_loads) const;

  const ObjectivePower& owner_;
  RiseFallSlews target_slews_{};
  bool uniform_voltage_ = true;

  std::set<detail::PortLayout> layouts_;
  absl::flat_hash_map<const sta::LibertyPort*, float> port_voltage_cache_;
  std::unordered_map<const sta::LibertyCell*, detail::CompiledCellPower>
      cell_power_cache_;

  // Populated solely in the constructor; never mutated afterward, so pointers
  // into `inst_cache_` and the arenas stay stable for the cache's lifetime.
  absl::flat_hash_map<const sta::Instance*, detail::InstancePowerCache>
      inst_cache_;
  std::vector<float> pin_density_arena_;
  std::vector<float> in_sw_coeff_arena_;
  std::vector<double> minterm_arena_;
  std::vector<const sta::Pin*> output_pin_arena_;
  std::vector<FaninVoltageEntry> fanin_voltage_entries_;
};

}  // namespace rsz

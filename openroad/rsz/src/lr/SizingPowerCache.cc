// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "SizingPowerCache.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "ObjectivePower.hh"
#include "absl/container/flat_hash_map.h"
#include "boost/container/small_vector.hpp"
#include "db_sta/dbSta.hh"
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
#include "sta/Scene.hh"
#include "sta/TableModel.hh"
#include "sta/Transition.hh"

namespace rsz {

namespace {

using Op = sta::FuncExpr::Op;

constexpr int kMaxMaskVars = 6;

struct DutyMaskResult
{
  bool ok = false;
  bool overflow = false;
  uint64_t mask = 0;
};

bool isFastCompatible(const detail::InstancePowerCache* inst_cache,
                      const detail::CompiledCellPower* cell_pwr)
{
  return inst_cache != nullptr && inst_cache->fast_ok && cell_pwr != nullptr
         && cell_pwr->fast_ok && inst_cache->layout == cell_pwr->layout;
}

int findLayoutPort(const detail::PortLayout& layout, const std::string& name)
{
  for (size_t i = 0; i < layout.ports.size(); ++i) {
    if (layout.ports[i].name == name) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

int resolveExprPortVar(const sta::LibertyPort* port,
                       const detail::PortLayout& layout,
                       const std::span<const sta::LibertyPort* const> ports)
{
  if (port->direction()->isInternal()) {
    for (size_t i = 0; i < ports.size(); ++i) {
      const sta::FuncExpr* fn = ports[i]->function();
      if (fn != nullptr && fn->op() == Op::port
          && fn->port()->name() == port->name()) {
        return std::cmp_less(i, layout.num_duty_vars) ? static_cast<int>(i)
                                                      : -1;
      }
    }
    return -1;
  }
  const int idx = findLayoutPort(layout, port->name());
  return (idx >= 0 && idx < layout.num_duty_vars) ? idx : -1;
}

DutyMaskResult compileDutyMask(
    const sta::FuncExpr* expr,
    const sta::LibertyPort* related,
    const sta::FuncExpr* when,
    const detail::PortLayout& layout,
    const std::span<const sta::LibertyPort* const> scene_ports)
{
  if (layout.num_duty_vars > kMaxMaskVars) {
    return {};
  }
  detail::ExprPorts expr_ports;
  if (expr != nullptr) {
    detail::collectPorts(expr, expr_ports);
  }
  if (when != nullptr) {
    detail::collectPorts(when, expr_ports);
  }
  if (expr_ports.overflow) {
    return {.ok = true, .overflow = true, .mask = 0};
  }
  int rel_idx = -1;
  if (related != nullptr) {
    rel_idx = expr_ports.indexOf(related);
    if (rel_idx < 0) {
      return {.ok = true, .overflow = false, .mask = 0};
    }
  }
  std::array<int, detail::kMaxExprPorts> var_map{};
  for (int i = 0; i < expr_ports.count; ++i) {
    var_map[i] = resolveExprPortVar(expr_ports.ports[i], layout, scene_ports);
    if (var_map[i] < 0) {
      return {};
    }
  }
  const uint32_t total = 1u << static_cast<unsigned>(layout.num_duty_vars);
  const uint32_t rel_bit
      = rel_idx >= 0 ? (1u << static_cast<unsigned>(rel_idx)) : 0u;
  uint64_t mask = 0;
  for (uint32_t assignment = 0; assignment < total; ++assignment) {
    uint32_t expr_vals = 0;
    for (int i = 0; i < expr_ports.count; ++i) {
      if (((assignment >> static_cast<unsigned>(var_map[i])) & 1u) != 0) {
        expr_vals |= (1u << static_cast<unsigned>(i));
      }
    }
    bool match = false;
    if (related != nullptr) {
      const bool diff
          = detail::evalExpr(expr, expr_ports, expr_vals & ~rel_bit)
            != detail::evalExpr(expr, expr_ports, expr_vals | rel_bit);
      match = (when == nullptr)
                  ? diff
                  : (detail::evalExpr(when, expr_ports, expr_vals) && diff);
    } else {
      match = detail::evalExpr(when, expr_ports, expr_vals);
    }
    if (match) {
      mask |= (uint64_t{1} << assignment);
    }
  }
  return {.ok = true, .overflow = false, .mask = mask};
}

void appendMintermProbs(const boost::container::small_vector<float, 16>& duties,
                        const int num_vars,
                        std::vector<double>& arena)
{
  const size_t base = arena.size();
  const size_t num_minterms = size_t{1} << static_cast<unsigned>(num_vars);
  arena.resize(base + num_minterms, 0.0);
  double* probs = arena.data() + base;
  probs[0] = 1.0;
  for (int i = 0; i < num_vars; ++i) {
    const double duty = static_cast<double>(duties[i]);
    const double not_duty = 1.0 - duty;
    const size_t stride = size_t{1} << static_cast<unsigned>(i);
    for (size_t j = 0; j < stride; ++j) {
      probs[j + stride] = probs[j] * duty;
      probs[j] *= not_duty;
    }
  }
}

float sumMaskProb(const std::span<const double> probs, uint64_t mask)
{
  double duty = 0.0;
  while (mask != 0) {
    const unsigned bit = static_cast<unsigned>(std::countr_zero(mask));
    duty += probs[bit];
    mask &= mask - 1;
  }
  return static_cast<float>(duty);
}

// Returns std::nullopt when `model` is not piecewise-linear in load_cap
// (caller falls back to general evaluation), nullptr when constant in
// load_cap, or the capacitance TableAxis when it has >= 2 knots.
std::optional<const sta::TableAxis*> capAxisIfLinear(
    const sta::TableModel* model)
{
  if (model == nullptr || model->order() == 0) {
    return nullptr;
  }
  const auto isSlew = [](const sta::TableAxis* axis) {
    return axis->variable() == sta::TableAxisVariable::input_transition_time;
  };
  const auto isCap = [](const sta::TableAxis* axis) {
    return axis->variable()
           == sta::TableAxisVariable::total_output_net_capacitance;
  };

  const sta::TableAxis* cap_axis = nullptr;
  if (model->order() == 1) {
    if (isSlew(model->axis1())) {
      return nullptr;
    }
    if (!isCap(model->axis1())) {
      return std::nullopt;
    }
    cap_axis = model->axis1();
  } else if (model->order() == 2) {
    if (isSlew(model->axis1()) && isCap(model->axis2())) {
      cap_axis = model->axis2();
    } else if (isCap(model->axis1()) && isSlew(model->axis2())) {
      cap_axis = model->axis1();
    } else {
      return std::nullopt;
    }
  } else {
    return std::nullopt;
  }
  return cap_axis->values().size() <= 1 ? nullptr : cap_axis;
}

int findOrAddPgPin(
    boost::container::small_vector<const sta::LibertyPort*, 4>& pg_pins,
    const sta::LibertyPort* pg_pin)
{
  const auto it = std::ranges::find(pg_pins, pg_pin);
  if (it != pg_pins.end()) {
    return static_cast<int>(it - pg_pins.begin());
  }
  pg_pins.push_back(pg_pin);
  return static_cast<int>(pg_pins.size() - 1);
}

// Canonical order places all inputs (including bidirects) first sorted by name,
// followed by output-only ports sorted by name, so duty variables [0..num_in)
// stay contiguous when total ports exceed kMaxMaskVars.
template <typename Item>
detail::PortLayout buildCanonicalLayout(
    boost::container::small_vector<Item, 16>& items)
{
  std::ranges::sort(items, [](const Item& a, const Item& b) {
    if (a.is_input != b.is_input) {
      return a.is_input > b.is_input;
    }
    return a.port->name() < b.port->name();
  });

  detail::PortLayout layout;
  layout.ports.reserve(items.size());
  for (const Item& item : items) {
    layout.ports.push_back({
        .name = item.port->name(),
        .is_input = item.is_input,
        .is_output = item.is_output,
    });
    layout.num_inputs += item.is_input ? 1 : 0;
    layout.num_outputs += item.is_output ? 1 : 0;
  }
  const int num_ports = static_cast<int>(items.size());
  layout.num_duty_vars
      = (num_ports > kMaxMaskVars && layout.num_inputs <= kMaxMaskVars)
            ? layout.num_inputs
            : num_ports;
  return layout;
}

boost::container::small_vector<float, 2> readOutputLoads(
    Resizer& resizer,
    const sta::Network* network,
    const std::span<const sta::Pin* const> out_pins,
    const std::span<const ObjectivePower::PortLoad> known_output_loads,
    const sta::MinMax* min_max)
{
  boost::container::small_vector<float, 2> loads(out_pins.size(), 0.0f);
  sta::dbSta* sta = resizer.sta();
  const sta::Scene* scene = sta->cmdScene();
  sta::GraphDelayCalc* gdc = sta->graphDelayCalc();
  for (size_t k = 0; k < out_pins.size(); ++k) {
    const sta::LibertyPort* out_port = network->libertyPort(out_pins[k]);
    const auto it = std::ranges::find_if(
        known_output_loads, [out_port](const ObjectivePower::PortLoad& known) {
          return known.port == out_port;
        });
    loads[k] = (it != known_output_loads.end())
                   ? it->load_cap
                   : gdc->loadCap(out_pins[k], scene, min_max);
  }
  return loads;
}

}  // namespace

CapCurve1D CapCurve1D::constant(const float value)
{
  CapCurve1D curve;
  curve.const_val_ = value;
  return curve;
}

CapCurve1D CapCurve1D::fallback()
{
  CapCurve1D curve;
  curve.use_fallback_ = true;
  return curve;
}

CapCurve1D CapCurve1D::fromSamples(const std::span<const float> caps,
                                   const std::span<const double> vals)
{
  if (caps.size() < 2) {
    return constant(vals.empty() ? 0.0f : static_cast<float>(vals[0]));
  }
  CapCurve1D curve;
  curve.knots_.resize(caps.size());
  for (size_t i = 0; i < caps.size(); ++i) {
    double slope = 0.0;
    if (i + 1 < caps.size()) {
      const double dx
          = static_cast<double>(caps[i + 1]) - static_cast<double>(caps[i]);
      slope = dx != 0.0 ? (vals[i + 1] - vals[i]) / dx : 0.0;
    }
    curve.knots_[i] = {.cap = caps[i], .val = vals[i], .slope = slope};
  }
  return curve;
}

float CapCurve1D::eval(const float load_cap) const
{
  if (knots_.size() < 2) {
    return const_val_;
  }
  const auto it = std::upper_bound(
      knots_.begin() + 1,
      knots_.end() - 1,
      load_cap,
      [](const float cap, const Knot& knot) { return cap < knot.cap; });
  const Knot& knot = *(it - 1);
  return static_cast<float>(
      knot.val
      + knot.slope
            * (static_cast<double>(load_cap) - static_cast<double>(knot.cap)));
}

SizingPowerCache::SizingPowerCache(const ObjectivePower& owner,
                                   Resizer& resizer)
    : owner_(owner),
      target_slews_{
          resizer.targetSlew(sta::RiseFall::rise()),
          resizer.targetSlew(sta::RiseFall::fall()),
      }
{
  detectUniformVoltage();

  std::unique_ptr<sta::LeafInstanceIterator> iit(
      owner_.network_->leafInstanceIterator());
  while (iit->hasNext()) {
    populateInstanceCache(iit->next());
  }
}

const detail::PortLayout* SizingPowerCache::internLayout(
    detail::PortLayout layout)
{
  return &*layouts_.insert(std::move(layout)).first;
}

void SizingPowerCache::detectUniformVoltage()
{
  std::optional<float> first_voltage;
  const auto recordVoltage = [&](const float voltage) {
    if (!first_voltage.has_value()) {
      first_voltage = voltage;
    } else if (voltage != *first_voltage) {
      uniform_voltage_ = false;
    }
  };

  std::set<std::pair<const sta::LibertyLibrary*, std::string>> seen_supplies;
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      owner_.network_->libertyLibraryIterator());
  while (lib_iter->hasNext() && uniform_voltage_) {
    sta::LibertyLibrary* lib = lib_iter->next();
    sta::LibertyCellIterator cell_iter(lib);
    while (cell_iter.hasNext() && uniform_voltage_) {
      sta::LibertyCell* cell = cell_iter.next();
      const sta::LibertyCell* scell = owner_.sceneCell(cell);
      const sta::LibertyLibrary* active_lib
          = (scell != nullptr ? scell : cell)->libertyLibrary();
      const sta::Pvt* pvt = owner_.pvt_ != nullptr
                                ? owner_.pvt_
                                : active_lib->defaultOperatingConditions();
      const float default_v = pvt != nullptr ? pvt->voltage() : 0.0f;

      sta::LibertyCellPortBitIterator port_iter(cell);
      while (port_iter.hasNext() && uniform_voltage_) {
        const sta::LibertyPort* port = port_iter.next();
        if (!port->direction()->isAnyOutput()) {
          continue;
        }
        const sta::LibertyPort* pg_port = port->relatedPowerPort();
        const std::string& vname
            = pg_port != nullptr ? pg_port->voltageName() : std::string{};
        if (!seen_supplies.emplace(active_lib, vname).second) {
          continue;
        }
        float voltage = default_v;
        if (pg_port != nullptr) {
          bool exists = false;
          float supply_v = 0.0f;
          active_lib->supplyVoltage(vname, supply_v, exists);
          if (exists) {
            voltage = supply_v;
          }
        }
        recordVoltage(voltage);
      }
    }
  }
}

void SizingPowerCache::populateInstanceCache(const sta::Instance* inst)
{
  if (owner_.network_->libertyCell(inst) == nullptr) {
    return;
  }

  struct PinItem
  {
    const sta::Pin* pin = nullptr;
    const sta::LibertyPort* port = nullptr;
    bool is_input = false;
    bool is_output = false;
  };
  boost::container::small_vector<PinItem, 16> pin_items;
  std::unique_ptr<sta::InstancePinIterator> pit(
      owner_.network_->pinIterator(inst));
  while (pit->hasNext()) {
    const sta::Pin* pin = pit->next();
    const sta::LibertyPort* port = owner_.network_->libertyPort(pin);
    if (!detail::isSignalPort(port)) {
      continue;
    }
    pin_items.push_back({
        .pin = pin,
        .port = port,
        .is_input = port->direction()->isAnyInput(),
        .is_output = port->direction()->isAnyOutput(),
    });
  }

  const detail::PortLayout* layout
      = internLayout(buildCanonicalLayout(pin_items));
  const int num_ports = static_cast<int>(pin_items.size());

  detail::InstancePowerCache cache;
  cache.layout = layout;
  cache.pin_offset = static_cast<uint32_t>(pin_density_arena_.size());
  cache.input_offset = static_cast<uint32_t>(in_sw_coeff_arena_.size());
  cache.output_offset = static_cast<uint32_t>(output_pin_arena_.size());

  pin_density_arena_.resize(cache.pin_offset + num_ports, 0.0f);
  in_sw_coeff_arena_.resize(cache.input_offset + layout->num_inputs, 0.0f);
  boost::container::small_vector<float, 16> pin_duty(num_ports, 0.0f);

  for (int i = 0; i < num_ports; ++i) {
    const PinItem& item = pin_items[i];
    if (const PinActivity* act = owner_.activity(item.pin)) {
      pin_density_arena_[cache.pin_offset + i] = act->density;
      pin_duty[i] = act->duty;
    }
    if (item.is_input) {
      const CellDriver driver = findCellDriver(owner_.network_, item.pin);
      if (driver.pin != nullptr) {
        const PinActivity* drv_act = owner_.activity(driver.pin);
        const float half_density
            = drv_act != nullptr ? 0.5f * drv_act->density : 0.0f;
        const float voltage = cachedPortVoltage(driver.port);
        const uint32_t coeff_idx
            = cache.input_offset + static_cast<uint32_t>(i);
        in_sw_coeff_arena_[coeff_idx] = half_density * voltage * voltage;
        if (!uniform_voltage_) {
          fanin_voltage_entries_.push_back({
              .coeff_idx = coeff_idx,
              .half_density = half_density,
              .driver_pin = driver.pin,
          });
        }
      }
    }
    if (item.is_output) {
      output_pin_arena_.push_back(item.pin);
    }
  }

  if (layout->num_duty_vars <= kMaxMaskVars) {
    cache.minterm_offset = static_cast<uint32_t>(minterm_arena_.size());
    appendMintermProbs(pin_duty, layout->num_duty_vars, minterm_arena_);
    cache.fast_ok = true;
  }

  inst_cache_.emplace(inst, cache);
}

CapCurve1D SizingPowerCache::buildCapCurve1D(const sta::InternalPower* pwr,
                                             const bool invert) const
{
  const sta::TableAxis* shared_axis = nullptr;
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    const sta::RiseFall* in_rf = invert ? rf->opposite() : rf;
    if (sta::fuzzyInf(target_slews_[in_rf->index()])) {
      continue;
    }
    const std::optional<const sta::TableAxis*> axis
        = capAxisIfLinear(pwr->model(rf).model());
    if (!axis.has_value()) {
      return CapCurve1D::fallback();
    }
    if (*axis != nullptr) {
      if (shared_axis != nullptr
          && shared_axis->values() != (*axis)->values()) {
        return CapCurve1D::fallback();
      }
      shared_axis = *axis;
    }
  }
  if (shared_axis == nullptr) {
    return CapCurve1D::constant(
        owner_.tableEnergy(pwr, target_slews_, invert, 0.0f));
  }
  const auto& grid = shared_axis->values();
  boost::container::small_vector<double, 8> vals;
  vals.reserve(grid.size());
  for (const float cap : grid) {
    vals.push_back(owner_.tableEnergy(pwr, target_slews_, invert, cap));
  }
  return CapCurve1D::fromSamples(grid, vals);
}

bool SizingPowerCache::compileInternalPowers(
    const sta::LibertyCell* scene_cell,
    const std::span<const sta::LibertyPort* const> scene_ports,
    detail::CompiledCellPower& compiled) const
{
  const detail::PortLayout& layout = *compiled.layout;
  const int num_ports = static_cast<int>(scene_ports.size());
  boost::container::small_vector<int, 16> port_to_out_ord(num_ports, -1);
  boost::container::small_vector<int, 4> out_ord_to_port;
  for (int i = 0; i < num_ports; ++i) {
    if (layout.ports[i].is_output) {
      port_to_out_ord[i] = static_cast<int>(out_ord_to_port.size());
      out_ord_to_port.push_back(i);
    }
  }
  const int num_outputs = static_cast<int>(out_ord_to_port.size());

  compiled.uncond_input_energy.assign(layout.num_inputs, 0.0f);
  std::vector<boost::container::small_vector<const sta::LibertyPort*, 4>>
      out_pg_pins(num_outputs);
  std::vector<std::vector<detail::OutputEntry>> grouped_entries(num_outputs);

  for (const sta::InternalPower& pwr : scene_cell->internalPowers()) {
    const auto it = std::ranges::find(scene_ports, pwr.port());
    if (it == scene_ports.end()) {
      continue;
    }
    const int port_idx = static_cast<int>(it - scene_ports.begin());
    const sta::LibertyPort* scene_port = *it;

    if (scene_port->direction()->isAnyInput()) {
      if (scene_port->direction()->isAnyOutput()) {
        // Bidirect input-internal power depends on load_cap; fall back.
        return false;
      }
      const float energy
          = owner_.tableEnergy(&pwr, target_slews_, /*invert=*/false, 0.0f);
      if (pwr.when() == nullptr) {
        compiled.uncond_input_energy[port_idx] += energy;
      } else {
        const DutyMaskResult res = compileDutyMask(
            nullptr, nullptr, pwr.when(), layout, scene_ports);
        if (!res.ok) {
          return false;
        }
        if (res.overflow) {
          compiled.uncond_input_energy[port_idx]
              += energy * detail::kUnknownDuty;
        } else {
          compiled.cond_input_pwrs.push_back({
              .port_idx = port_idx,
              .when_mask = res.mask,
              .const_energy = energy,
          });
        }
      }
    }

    if (scene_port->direction()->isAnyOutput()
        && pwr.relatedPort() != nullptr) {
      const int out_ord = port_to_out_ord[port_idx];
      if (out_ord < 0) {
        return false;
      }
      const int rel_idx = findLayoutPort(layout, pwr.relatedPort()->name());
      if (rel_idx < 0) {
        continue;
      }
      if (!layout.ports[rel_idx].is_input) {
        // sizingPowerInputs() leaves output-only slews at 0; fall back.
        return false;
      }

      detail::OutputEntry entry;
      entry.related_port_idx = rel_idx;
      entry.pg_idx = findOrAddPgPin(out_pg_pins[out_ord], pwr.relatedPgPin());
      entry.invert
          = !detail::keepsTransition(scene_cell, pwr.relatedPort(), scene_port);
      entry.pwr = &pwr;

      const sta::FuncExpr* func = scene_port->function();
      const bool has_related_func
          = func != nullptr && func->hasPort(pwr.relatedPort());
      if (has_related_func || pwr.when() != nullptr) {
        const DutyMaskResult res
            = compileDutyMask(has_related_func ? func : nullptr,
                              has_related_func ? pwr.relatedPort() : nullptr,
                              pwr.when(),
                              layout,
                              scene_ports);
        if (!res.ok) {
          return false;
        }
        entry.has_duty_mask = !res.overflow;
        entry.duty_mask = res.mask;
      }

      entry.energy_curve = buildCapCurve1D(&pwr, entry.invert);
      grouped_entries[out_ord].push_back(std::move(entry));
    }
  }

  for (int out_ord = 0; out_ord < num_outputs; ++out_ord) {
    if (grouped_entries[out_ord].empty()) {
      continue;
    }
    const uint32_t begin
        = static_cast<uint32_t>(compiled.output_entries.size());
    for (detail::OutputEntry& entry : grouped_entries[out_ord]) {
      compiled.output_entries.push_back(std::move(entry));
    }
    compiled.output_groups.push_back({
        .output_ordinal = out_ord,
        .out_port_idx = out_ord_to_port[out_ord],
        .pg_count = static_cast<int>(out_pg_pins[out_ord].size()),
        .begin = begin,
        .end = static_cast<uint32_t>(compiled.output_entries.size()),
    });
  }
  return true;
}

const detail::CompiledCellPower* SizingPowerCache::prepareCell(
    sta::LibertyCell* cell)
{
  if (cell == nullptr) {
    return nullptr;
  }
  if (const auto it = cell_power_cache_.find(cell);
      it != cell_power_cache_.end()) {
    return &it->second;
  }

  detail::CompiledCellPower compiled;
  compiled.cell = cell;
  const sta::LibertyCell* scene_cell = owner_.sceneCell(cell);

  struct CellPortItem
  {
    const sta::LibertyPort* port = nullptr;
    const sta::LibertyPort* scene_port = nullptr;
    bool is_input = false;
    bool is_output = false;
  };
  boost::container::small_vector<CellPortItem, 16> items;
  sta::LibertyCellPortBitIterator port_iter(cell);
  while (port_iter.hasNext()) {
    const sta::LibertyPort* port = port_iter.next();
    if (!detail::isSignalPort(port)) {
      continue;
    }
    const sta::LibertyPort* scene_port
        = scene_cell != nullptr ? scene_cell->findLibertyPort(port->name())
                                : nullptr;
    items.push_back({
        .port = port,
        .scene_port = scene_port,
        .is_input = port->direction()->isAnyInput(),
        .is_output = port->direction()->isAnyOutput(),
    });
  }

  compiled.layout = internLayout(buildCanonicalLayout(items));
  const int num_ports = static_cast<int>(items.size());
  boost::container::small_vector<const sta::LibertyPort*, 16> scene_ports(
      num_ports);
  compiled.input_caps.resize(compiled.layout->num_inputs, 0.0f);
  for (int i = 0; i < num_ports; ++i) {
    scene_ports[i] = items[i].scene_port;
    if (items[i].is_input) {
      compiled.input_caps[i] = items[i].port->capacitance(sta::MinMax::max());
    }
  }

  if (scene_cell == nullptr) {
    compiled.fast_ok = true;
    return &cell_power_cache_.emplace(cell, std::move(compiled)).first->second;
  }

  bool ok = (compiled.layout->num_duty_vars <= kMaxMaskVars);
  for (int i = 0; i < num_ports && ok; ++i) {
    const sta::LibertyPort* scene_port = items[i].scene_port;
    if (scene_port == nullptr
        || scene_port->direction()->isAnyInput() != items[i].is_input
        || scene_port->direction()->isAnyOutput() != items[i].is_output) {
      ok = false;
    }
  }
  if (ok) {
    ok = compileInternalPowers(scene_cell, scene_ports, compiled);
  }
  compiled.fast_ok = ok;
  return &cell_power_cache_.emplace(cell, std::move(compiled)).first->second;
}

float SizingPowerCache::cachedPortVoltage(const sta::LibertyPort* port)
{
  if (port == nullptr) {
    return 0.0f;
  }
  const auto [it, inserted] = port_voltage_cache_.try_emplace(port, 0.0f);
  if (inserted) {
    it->second = owner_.portVoltage(port);
  }
  return it->second;
}

void SizingPowerCache::refreshFaninVoltages()
{
  if (uniform_voltage_ || owner_.network_ == nullptr) {
    return;
  }
  for (const FaninVoltageEntry& entry : fanin_voltage_entries_) {
    const sta::LibertyPort* driver_port
        = owner_.network_->libertyPort(entry.driver_pin);
    const float voltage = cachedPortVoltage(driver_port);
    in_sw_coeff_arena_[entry.coeff_idx]
        = entry.half_density * voltage * voltage;
  }
}

const detail::InstancePowerCache* SizingPowerCache::instanceCache(
    const sta::Instance* inst) const
{
  const auto it = inst_cache_.find(inst);
  return it != inst_cache_.end() ? &it->second : nullptr;
}

bool SizingPowerCache::canFastEvaluate(const sta::Instance* inst,
                                       sta::LibertyCell* cell)
{
  return isFastCompatible(instanceCache(inst), prepareCell(cell));
}

size_t SizingPowerCache::outputCount(const sta::Instance* inst) const
{
  const detail::InstancePowerCache* inst_cache = instanceCache(inst);
  return inst_cache != nullptr
             ? static_cast<size_t>(inst_cache->layout->num_outputs)
             : 0;
}

float SizingPowerCache::evaluateInstance(Resizer& resizer,
                                         const sta::Instance* inst,
                                         sta::LibertyCell* cell,
                                         const float leakage,
                                         const sta::MinMax* min_max)
{
  const detail::InstancePowerCache* inst_cache = instanceCache(inst);
  const detail::CompiledCellPower* cell_pwr = prepareCell(cell);
  if (isFastCompatible(inst_cache, cell_pwr)) {
    const std::span<const sta::Pin* const> out_pins(
        output_pin_arena_.data() + inst_cache->output_offset,
        static_cast<size_t>(inst_cache->layout->num_outputs));
    const auto out_loads
        = readOutputLoads(resizer, owner_.network_, out_pins, {}, min_max);
    return evaluateFast(*cell_pwr, leakage, *inst_cache, out_loads);
  }
  return owner_.power(
      cell, leakage, sizingPowerInputs(owner_, resizer, inst, min_max));
}

ObjectivePower::EvalSnapshot SizingPowerCache::prepareSnapshot(
    Resizer& resizer,
    const sta::Instance* inst,
    sta::LibertyCell* cur_cell,
    const std::span<sta::LibertyCell* const> candidates,
    const std::span<const ObjectivePower::PortLoad> known_output_loads,
    const sta::MinMax* min_max)
{
  const detail::InstancePowerCache* inst_cache = instanceCache(inst);
  const detail::CompiledCellPower* cur_pwr = prepareCell(cur_cell);
  if (isFastCompatible(inst_cache, cur_pwr)) {
    ObjectivePower::EvalSnapshot snap;
    snap.cand_powers_.reserve(candidates.size());
    bool all_fast = true;
    for (sta::LibertyCell* cand : candidates) {
      const detail::CompiledCellPower* cand_pwr = prepareCell(cand);
      if (!isFastCompatible(inst_cache, cand_pwr)) {
        all_fast = false;
        break;
      }
      snap.cand_powers_.push_back(cand_pwr);
    }
    if (all_fast) {
      const std::span<const sta::Pin* const> out_pins(
          output_pin_arena_.data() + inst_cache->output_offset,
          static_cast<size_t>(inst_cache->layout->num_outputs));
      snap.sizing_cache_ = this;
      snap.inst_power_ = inst_cache;
      snap.cur_power_ = cur_pwr;
      snap.output_loads_ = readOutputLoads(
          resizer, owner_.network_, out_pins, known_output_loads, min_max);
      return snap;
    }
  }

  return owner_.fallbackSnapshot(resizer, inst, known_output_loads, min_max);
}

float SizingPowerCache::evalOutputInternalPower(
    const detail::CompiledCellPower& cell_pwr,
    const detail::InstancePowerCache& inst_pwr,
    const std::span<const float> output_loads) const
{
  const std::span<const float> densities(
      pin_density_arena_.data() + inst_pwr.pin_offset,
      inst_pwr.layout->ports.size());
  const std::span<const double> probs(
      minterm_arena_.data() + inst_pwr.minterm_offset,
      size_t{1} << static_cast<unsigned>(inst_pwr.layout->num_duty_vars));
  boost::container::small_vector<float, 32> weights;
  boost::container::small_vector<float, 4> pg_sums;
  float internal = 0.0f;

  for (const detail::OutputGroup& group : cell_pwr.output_groups) {
    const float out_density = densities[group.out_port_idx];
    if (out_density == 0.0f) {
      continue;
    }
    const float load_cap = output_loads[group.output_ordinal];
    const std::span<const detail::OutputEntry> entries(
        cell_pwr.output_entries.data() + group.begin, group.end - group.begin);
    pg_sums.assign(group.pg_count, 0.0f);
    weights.resize(entries.size());

    for (size_t i = 0; i < entries.size(); ++i) {
      const detail::OutputEntry& entry = entries[i];
      const float rel_density = densities[entry.related_port_idx];
      float weight = 0.0f;
      if (rel_density != 0.0f) {
        const float duty = entry.has_duty_mask
                               ? sumMaskProb(probs, entry.duty_mask)
                               : detail::kUnknownDuty;
        weight = rel_density * duty;
      }
      weights[i] = weight;
      pg_sums[entry.pg_idx] += weight;
    }
    for (size_t i = 0; i < entries.size(); ++i) {
      const detail::OutputEntry& entry = entries[i];
      const float sum = pg_sums[entry.pg_idx];
      const float weight = weights[i];
      if (sum == 0.0f || weight == 0.0f) {
        continue;
      }
      const float energy
          = entry.energy_curve.useFallback()
                ? owner_.tableEnergy(
                      entry.pwr, target_slews_, entry.invert, load_cap)
                : entry.energy_curve.eval(load_cap);
      internal += (weight / sum) * energy * out_density;
    }
  }
  return internal;
}

float SizingPowerCache::evaluateFast(
    const detail::CompiledCellPower& cell_pwr,
    const float leakage,
    const detail::InstancePowerCache& inst_pwr,
    const std::span<const float> output_loads) const
{
  const float* coeffs = in_sw_coeff_arena_.data() + inst_pwr.input_offset;
  float switching = 0.0f;
  for (size_t i = 0; i < cell_pwr.input_caps.size(); ++i) {
    switching += cell_pwr.input_caps[i] * coeffs[i];
  }

  const float* densities = pin_density_arena_.data() + inst_pwr.pin_offset;
  float internal = 0.0f;
  for (size_t i = 0; i < cell_pwr.uncond_input_energy.size(); ++i) {
    if (cell_pwr.uncond_input_energy[i] != 0.0f) {
      internal += cell_pwr.uncond_input_energy[i] * densities[i];
    }
  }
  if (!cell_pwr.cond_input_pwrs.empty()) {
    const std::span<const double> probs(
        minterm_arena_.data() + inst_pwr.minterm_offset,
        size_t{1} << static_cast<unsigned>(inst_pwr.layout->num_duty_vars));
    for (const detail::CondInputPower& cond_pwr : cell_pwr.cond_input_pwrs) {
      const float density = densities[cond_pwr.port_idx];
      if (density != 0.0f && cond_pwr.when_mask != 0) {
        internal += cond_pwr.const_energy
                    * sumMaskProb(probs, cond_pwr.when_mask) * density;
      }
    }
  }
  if (!cell_pwr.output_groups.empty()) {
    internal += evalOutputInternalPower(cell_pwr, inst_pwr, output_loads);
  }
  return leakage + internal + switching;
}

}  // namespace rsz

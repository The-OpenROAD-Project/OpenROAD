// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/Resistance.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "fsv/Stack.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace pex {

namespace {

// Linear in x between the points, constant past the ends.
double interpolate(const std::vector<double>& x,
                   const std::vector<double>& y,
                   const double at)
{
  if (at <= x.front()) {
    return y.front();
  }
  if (at >= x.back()) {
    return y.back();
  }
  const size_t upper = std::ranges::upper_bound(x, at) - x.begin();
  const double mix = (at - x[upper - 1]) / (x[upper] - x[upper - 1]);
  return ((1 - mix) * y[upper - 1]) + (mix * y[upper]);
}

// The value at the point nearest in x.
double nearest(const std::vector<double>& x,
               const std::vector<double>& y,
               const double at)
{
  size_t best = 0;
  for (size_t i = 1; i < x.size(); i++) {
    if (std::abs(x[i] - at) < std::abs(x[best] - at)) {
      best = i;
    }
  }
  return y[best];
}

// R(T) / R(T0) for coefficients against x (a width or area), or constant.
double temperatureFactor(const fsv::Stack::Crt& crt,
                         const fsv::Stack::CrtCurve& curve,
                         const double x,
                         const double reference_temperature,
                         const double temperature)
{
  double crt1 = crt.crt1;
  double crt2 = crt.crt2;
  if (!curve.empty()) {
    std::vector<double> crt1_values;
    std::vector<double> crt2_values;
    for (const fsv::Stack::Crt& point_crt : curve.crt) {
      crt1_values.push_back(point_crt.crt1);
      crt2_values.push_back(point_crt.crt2);
    }
    crt1 = interpolate(curve.x, crt1_values, x);
    crt2 = interpolate(curve.x, crt2_values, x);
  }
  const double temperature_delta = temperature - reference_temperature;
  return 1 + (crt1 * temperature_delta)
         + (crt2 * temperature_delta * temperature_delta);
}

// Why a conductor's resistance cannot be computed yet, or "".
std::string_view unsupported(const fsv::Stack::Conductor& conductor)
{
  if (!conductor.rpsq_vs_width_spacing.empty()
      || !conductor.rho_vs_width_spacing.empty()) {
    return "resistance against width and spacing";
  }
  for (const fsv::Stack::EtchTable& etch_table : conductor.etch_tables) {
    if (etch_table.affects != fsv::Stack::EtchTable::Affects::kCapacitance) {
      return "an etch table for resistance";
    }
  }
  if (conductor.rpsq <= 0 && conductor.rpsq_vs_width.empty()
      && conductor.rho <= 0) {
    return "no resistance";
  }
  return "";
}

}  // namespace

Resistance::Resistance(const fsv::Stack& stack, odb::dbTech* tech)
    : stack_(stack),
      dbu_(tech->getDbUnitsPerMicron()),
      scale_(stack.halfNodeScaleFactor())
{
  for (odb::dbTechLayer* layer : tech->getLayers()) {
    if (layer->getType() == odb::dbTechLayerType::ROUTING) {
      const fsv::Stack::Layer stack_layer = stack.layer(layer->getName());
      if (!stack.isConductor(stack_layer)) {
        unusable_[layer] = "the stack has no conductor for it";
        continue;
      }
      const std::string_view why = unsupported(stack.conductor(stack_layer));
      if (!why.empty()) {
        unusable_[layer] = "unsupported resistance data: " + std::string(why);
        continue;
      }
      conductors_[layer] = stack_layer;
    } else if (layer->getType() == odb::dbTechLayerType::CUT) {
      odb::dbTechLayer* lower = layer->getLowerLayer();
      odb::dbTechLayer* upper = layer->getUpperLayer();
      if (lower == nullptr || upper == nullptr) {
        continue;
      }
      const fsv::Stack::Layer below = stack.layer(lower->getName());
      const fsv::Stack::Layer above = stack.layer(upper->getName());
      for (const fsv::Stack::Layer via_layer : stack.viaLayers()) {
        const fsv::Stack::Via& via = stack.via(via_layer);
        if (via.lower == below && via.upper == above) {
          vias_[layer] = via_layer;
          break;
        }
      }
    }
  }
}

const fsv::Stack::Conductor& Resistance::conductor(
    odb::dbTechLayer* layer) const
{
  const auto it = conductors_.find(layer);
  if (it == conductors_.end()) {
    const auto why = unusable_.find(layer);
    throw std::invalid_argument("a wire on " + layer->getName() + ": "
                                + (why != unusable_.end()
                                       ? why->second
                                       : std::string("not a routing layer")));
  }
  return stack_.conductor(it->second);
}

double Resistance::wire(odb::dbTechLayer* layer,
                        const int width,
                        const int length) const
{
  const fsv::Stack::Conductor& stack_conductor = conductor(layer);
  const double silicon
      = (width / dbu_ * scale_) - (2 * stack_conductor.resistive_etch);
  if (silicon <= 0) {
    throw std::invalid_argument("a wire on " + layer->getName()
                                + " has no width left after its etch");
  }
  double sheet = stack_conductor.rpsq;
  if (!stack_conductor.rpsq_vs_width.empty()) {
    sheet = interpolate(stack_conductor.rpsq_vs_width.x,
                        stack_conductor.rpsq_vs_width.y,
                        silicon);
  } else if (sheet <= 0) {
    sheet
        = stack_conductor.rho / (stack_conductor.top - stack_conductor.bottom);
  }
  return sheet * (length / dbu_ * scale_) / silicon
         * temperatureFactor(stack_conductor.crt,
                             stack_conductor.crt_vs_width,
                             silicon,
                             stack_conductor.t0,
                             stack_.globalTemperature());
}

double Resistance::cut(odb::dbTechLayer* layer, const odb::Rect& cut) const
{
  const auto it = vias_.find(layer);
  if (it == vias_.end()) {
    throw std::invalid_argument("the stack has no via for cut layer "
                                + layer->getName());
  }
  const fsv::Stack::Via& stack_via = stack_.via(it->second);
  const double area = (cut.dx() / dbu_ * scale_) * (cut.dy() / dbu_ * scale_);
  if (area <= 0) {
    throw std::invalid_argument("a cut on " + layer->getName()
                                + " has no area");
  }
  double resistance = 0;
  if (!stack_via.rpv_vs_area.empty()) {
    resistance
        = stack_via.interpolate_rpv_vs_area
              ? interpolate(
                    stack_via.rpv_vs_area.x, stack_via.rpv_vs_area.y, area)
              : nearest(stack_via.rpv_vs_area.x, stack_via.rpv_vs_area.y, area);
  } else if (stack_via.rpv > 0) {
    resistance = stack_via.area > 0 ? stack_via.rpv * stack_via.area / area
                                    : stack_via.rpv;
  } else if (stack_via.rho > 0) {
    const fsv::Stack::ZExtent z_extent = stack_.zExtent(it->second);
    resistance = stack_via.rho * (z_extent.top - z_extent.bottom) / area;
  } else {
    throw std::invalid_argument("the stack gives no resistance for via "
                                + stack_via.name);
  }
  return resistance
         * temperatureFactor(stack_via.crt,
                             stack_via.crt_vs_area,
                             area,
                             stack_via.t0,
                             stack_.globalTemperature());
}

double Resistance::via(const odb::dbShape& via) const
{
  std::vector<odb::dbShape> boxes;
  odb::dbShape::getViaBoxes(via, boxes);
  double conductance = 0;
  for (const odb::dbShape& box : boxes) {
    odb::dbTechLayer* layer = box.getTechLayer();
    if (layer != nullptr && layer->getType() == odb::dbTechLayerType::CUT) {
      conductance += 1 / cut(layer, box.getBox());
    }
  }
  if (conductance <= 0) {
    throw std::invalid_argument("a via with no cut");
  }
  return 1 / conductance;
}

}  // namespace pex

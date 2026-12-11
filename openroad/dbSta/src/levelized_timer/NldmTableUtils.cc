// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "db_sta/NldmTableUtils.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Scene.hh"
#include "sta/TableModel.hh"
#include "sta/TimingArc.hh"

namespace sta::levelized_timer {

bool isSlewAxisVar(const TableAxisVariable var)
{
  return var == TableAxisVariable::input_net_transition
         || var == TableAxisVariable::input_transition_time
         || var == TableAxisVariable::related_pin_transition;
}

bool isCapAxisVar(const TableAxisVariable var)
{
  return var == TableAxisVariable::total_output_net_capacitance
         || var == TableAxisVariable::equal_or_opposite_output_net_capacitance;
}

float extractTableScale(const TableModel* model,
                        const LibertyCell* cell,
                        const Pvt* pvt)
{
  if (model == nullptr || cell == nullptr) {
    return 1.0f;
  }
  const TablePtr& table = model->table();
  if (!table) {
    return 1.0f;
  }
  const int order = table->order();
  if (order == 0) {
    const float raw = table->value(0, 0, 0);
    if (std::abs(raw) <= 1.0e-30f) {
      return 1.0f;
    }
    return model->findValue(cell, pvt, 0.0f, 0.0f, 0.0f) / raw;
  }
  if (order == 1) {
    const TableAxis* ax1 = table->axis1();
    if (ax1 == nullptr) {
      return 1.0f;
    }
    for (size_t i = ax1->size(); i-- > 0;) {
      const float raw = table->value(i);
      if (std::abs(raw) > 1.0e-30f) {
        return model->findValue(cell, pvt, ax1->axisValue(i), 0.0f, 0.0f) / raw;
      }
    }
    return 1.0f;
  }
  if (order == 2) {
    const TableAxis* ax1 = table->axis1();
    const TableAxis* ax2 = table->axis2();
    if (ax1 == nullptr || ax2 == nullptr) {
      return 1.0f;
    }
    for (size_t i = ax1->size(); i-- > 0;) {
      for (size_t j = ax2->size(); j-- > 0;) {
        const float raw = table->value(i, j);
        if (std::abs(raw) > 1.0e-30f) {
          return model->findValue(
                     cell, pvt, ax1->axisValue(i), ax2->axisValue(j), 0.0f)
                 / raw;
        }
      }
    }
  }
  return 1.0f;
}

bool extractNormalizedTable(const TableModel* model,
                            const LibertyCell* cell,
                            const Pvt* pvt,
                            NormalizedTable& out)
{
  if (model == nullptr || !model->table()) {
    return false;
  }
  const Table& table = *model->table();
  const int order = table.order();
  const float scale = extractTableScale(model, cell, pvt);

  if (order == 0) {
    out.slew_axis = {0.0f};
    out.cap_axis = {0.0f};
    out.values = {table.value(0, 0, 0) * scale};
    return true;
  }

  if (order == 1) {
    const TableAxis* ax1 = table.axis1();
    if (ax1 == nullptr || ax1->size() == 0) {
      return false;
    }
    const size_t n1 = ax1->size();
    if (isSlewAxisVar(ax1->variable())) {
      out.slew_axis = ax1->values();
      out.cap_axis = {0.0f};
      out.values.resize(n1);
      for (size_t i = 0; i < n1; ++i) {
        out.values[i] = table.value(i) * scale;
      }
      return true;
    }
    if (isCapAxisVar(ax1->variable())) {
      out.slew_axis = {0.0f};
      out.cap_axis = ax1->values();
      out.values.resize(n1);
      for (size_t j = 0; j < n1; ++j) {
        out.values[j] = table.value(j) * scale;
      }
      return true;
    }
    return false;
  }

  if (order == 2) {
    const TableAxis* ax1 = table.axis1();
    const TableAxis* ax2 = table.axis2();
    if (ax1 == nullptr || ax2 == nullptr || ax1->size() == 0
        || ax2->size() == 0) {
      return false;
    }
    const bool slew_first
        = isSlewAxisVar(ax1->variable()) && isCapAxisVar(ax2->variable());
    const bool cap_first
        = isCapAxisVar(ax1->variable()) && isSlewAxisVar(ax2->variable());
    if (!slew_first && !cap_first) {
      return false;
    }

    const size_t n1 = ax1->size();
    const size_t n2 = ax2->size();
    if (slew_first) {
      out.slew_axis = ax1->values();
      out.cap_axis = ax2->values();
      out.values.resize(n1 * n2);
      for (size_t i = 0; i < n1; ++i) {
        for (size_t j = 0; j < n2; ++j) {
          out.values[i * n2 + j] = table.value(i, j) * scale;
        }
      }
    } else {
      out.slew_axis = ax2->values();
      out.cap_axis = ax1->values();
      out.values.resize(n2 * n1);
      for (size_t i = 0; i < n2; ++i) {
        for (size_t j = 0; j < n1; ++j) {
          out.values[i * n1 + j] = table.value(j, i) * scale;
        }
      }
    }
    return true;
  }

  return false;
}

std::vector<float> mergeAxis(const std::vector<float>& a,
                             const std::vector<float>& b)
{
  if (a.size() <= 1) {
    return b;
  }
  if (b.size() <= 1 || a == b) {
    return a;
  }
  std::vector<float> combined;
  combined.reserve(a.size() + b.size());
  combined.insert(combined.end(), a.begin(), a.end());
  combined.insert(combined.end(), b.begin(), b.end());
  std::ranges::sort(combined);
  std::vector<float> merged;
  merged.reserve(combined.size());
  for (const float v : combined) {
    if (merged.empty() || std::abs(v - merged.back()) > 1.0e-30f) {
      merged.push_back(v);
    }
  }
  return merged;
}

std::vector<float> resampleTable(const NormalizedTable& src,
                                 const std::vector<float>& dst_slew,
                                 const std::vector<float>& dst_cap)
{
  auto interp = [&](const float s, const float c) -> float {
    const size_t ns = src.slew_axis.size();
    const size_t nc = src.cap_axis.size();
    size_t i = 0;
    float u = 0.0f;
    if (ns > 1) {
      while (i + 2 < ns && s >= src.slew_axis[i + 1]) {
        ++i;
      }
      const float ds = src.slew_axis[i + 1] - src.slew_axis[i];
      u = (std::abs(ds) > 1.0e-30f) ? (s - src.slew_axis[i]) / ds : 0.0f;
    }
    size_t j = 0;
    float v = 0.0f;
    if (nc > 1) {
      while (j + 2 < nc && c >= src.cap_axis[j + 1]) {
        ++j;
      }
      const float dc = src.cap_axis[j + 1] - src.cap_axis[j];
      v = (std::abs(dc) > 1.0e-30f) ? (c - src.cap_axis[j]) / dc : 0.0f;
    }
    const size_t i1 = (ns > 1) ? (i + 1) : 0;
    const size_t j1 = (nc > 1) ? (j + 1) : 0;
    const float t00 = src.values[i * nc + j];
    const float t10 = src.values[i1 * nc + j];
    const float t01 = src.values[i * nc + j1];
    const float t11 = src.values[i1 * nc + j1];
    return (1.0f - u) * (1.0f - v) * t00 + u * (1.0f - v) * t10
           + (1.0f - u) * v * t01 + u * v * t11;
  };

  std::vector<float> out(dst_slew.size() * dst_cap.size());
  for (size_t i = 0; i < dst_slew.size(); ++i) {
    for (size_t j = 0; j < dst_cap.size(); ++j) {
      out[i * dst_cap.size() + j] = interp(dst_slew[i], dst_cap[j]);
    }
  }
  return out;
}

bool extractMergedArcTables(const TimingArc* arc,
                            const Scene* scene,
                            const MinMax* min_max,
                            const Pvt* pvt,
                            MergedArcTables& out)
{
  if (arc == nullptr) {
    return false;
  }
  LibertyPort* from_port = arc->from();
  LibertyCell* base_cell
      = (from_port != nullptr) ? from_port->libertyCell() : nullptr;
  LibertyCell* scene_cell
      = (base_cell != nullptr) ? base_cell->sceneCell(scene, min_max) : nullptr;
  const LibertyCell* cell = (scene_cell != nullptr) ? scene_cell : base_cell;
  const GateTableModel* gate_model
      = (cell != nullptr) ? arc->gateTableModel(scene, min_max) : nullptr;
  if (gate_model == nullptr) {
    return false;
  }

  NormalizedTable delay_tbl;
  NormalizedTable slew_tbl;
  const bool has_delay
      = extractNormalizedTable(gate_model->delayModel(), cell, pvt, delay_tbl);
  const bool has_slew
      = extractNormalizedTable(gate_model->slewModel(), cell, pvt, slew_tbl);
  if (!has_delay && !has_slew) {
    return false;
  }

  if (!has_delay) {
    out.slew_axis = std::move(slew_tbl.slew_axis);
    out.cap_axis = std::move(slew_tbl.cap_axis);
    out.slew_values = std::move(slew_tbl.values);
    out.delay_values.assign(out.slew_values.size(), 0.0f);
    return true;
  }
  if (!has_slew) {
    out.slew_axis = std::move(delay_tbl.slew_axis);
    out.cap_axis = std::move(delay_tbl.cap_axis);
    out.delay_values = std::move(delay_tbl.values);
    out.slew_values.assign(out.delay_values.size(), 0.0f);
    return true;
  }

  out.slew_axis = mergeAxis(delay_tbl.slew_axis, slew_tbl.slew_axis);
  out.cap_axis = mergeAxis(delay_tbl.cap_axis, slew_tbl.cap_axis);
  out.delay_values
      = (delay_tbl.slew_axis == out.slew_axis
         && delay_tbl.cap_axis == out.cap_axis)
            ? std::move(delay_tbl.values)
            : resampleTable(delay_tbl, out.slew_axis, out.cap_axis);
  out.slew_values = (slew_tbl.slew_axis == out.slew_axis
                     && slew_tbl.cap_axis == out.cap_axis)
                        ? std::move(slew_tbl.values)
                        : resampleTable(slew_tbl, out.slew_axis, out.cap_axis);
  return true;
}

}  // namespace sta::levelized_timer

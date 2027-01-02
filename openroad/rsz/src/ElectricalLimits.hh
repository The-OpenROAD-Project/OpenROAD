// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>

namespace sta {
class GateTableModel;
class Instance;
class LibertyCell;
class LibertyPort;
class MinMax;
class Pin;
class Pvt;
class Scene;
class TimingArc;
class dbSta;
}  // namespace sta

namespace rsz {

// Reusable STA/Liberty multi-scene electrical limit and combinational arc
// propagation helpers shared across resizer engines.

// Effective maximum capacitance limit on pin in scene, including a safe
// fallback when a multi-scene library omits the cell or port.
bool findPinMaxCapacitance(sta::dbSta* sta,
                           const sta::Pin* pin,
                           sta::Scene* scene,
                           const sta::MinMax* max_mm,
                           float& limit_out);

// Rise/fall load capacitance that drvr_pin drives in scene.
std::array<float, 2> pinLoadCapRf(const sta::dbSta* sta,
                                  const sta::Pin* drvr_pin,
                                  const sta::Scene* scene,
                                  const sta::MinMax* max_mm);

// Per-transition (rise, fall) capacitance headroom on drvr_pin in scene.
std::array<float, 2> driverCapHeadroomRf(sta::dbSta* sta,
                                         const sta::Pin* drvr_pin,
                                         sta::Scene* scene,
                                         const sta::MinMax* max_mm);

// Worst fanout headroom across all modes on drvr_pin after reserving margin.
float driverFanoutHeadroom(sta::dbSta* sta,
                           const sta::Pin* drvr_pin,
                           const sta::MinMax* max_mm,
                           float fanout_margin);

// Safe wrapper around sta->findSlewLimit() that falls back to the design and
// port Liberty limit when a multi-scene library omits lport.
void findPortSlewLimit(sta::dbSta* sta,
                       const sta::LibertyPort* lport,
                       const sta::Scene* scene,
                       const sta::MinMax* max_mm,
                       float& limit,
                       bool& exists);

// Rise/fall capacitance of a LibertyPort.
std::array<float, 2> portCapRf(const sta::LibertyPort* port,
                               const sta::MinMax* max_mm);

// The cell that scene's max library maps to cell, or cell itself without one.
sta::LibertyCell* sceneCellOrSelf(sta::LibertyCell* cell,
                                  const sta::Scene* scene,
                                  const sta::MinMax* max_mm);

// Rise/fall capacitance of port resolved into scene's max library cell.
std::array<float, 2> sceneCellPortCapRf(sta::LibertyCell* cell,
                                        const sta::LibertyPort* port,
                                        const sta::Scene* scene,
                                        const sta::MinMax* max_mm);

// Maximum of rise/fall capacitance of port.
float maxPortCap(const sta::LibertyPort* port, const sta::MinMax* max_mm);

// Instance PVT in scene, falling back to scene operating conditions.
const sta::Pvt* resolvePvt(const sta::Scene* scene,
                           sta::Instance* inst,
                           const sta::MinMax* min_max);

// Resolve link_cell to its mapped LibertyCell in scene's max libraries, or
// nullptr when scene has max libraries and none matches.
sta::LibertyCell* resolveSceneMaxCell(sta::LibertyCell* link_cell,
                                      const sta::Scene* scene,
                                      const sta::MinMax* max_mm);

// True when any mode, corner SDC, or clock network marks a clock propagated.
bool hasPropagatedClockInSta(const sta::dbSta* sta);

// The NLDM table model of arc; null without both a delay and a slew table.
const sta::GateTableModel* completeGateTableModel(const sta::TimingArc* arc);

// Propagate combinational timing arcs between resolved ports of scene_cell,
// merging worst rise/fall arrival and output slew independently.
void propagateResolvedPinArcs(sta::LibertyCell* scene_cell,
                              sta::LibertyPort* in_port,
                              sta::LibertyPort* out_port,
                              const sta::Pvt* pvt,
                              const std::array<float, 2>& in_arr,
                              const std::array<float, 2>& in_slew,
                              float load_cap,
                              std::array<float, 2>& out_arr,
                              std::array<float, 2>& out_slew,
                              bool& has_arc);

// Resolve in_port_ref/out_port_ref by name on scene_cell and propagate arcs.
void propagatePinArcs(sta::LibertyCell* scene_cell,
                      const sta::LibertyPort* in_port_ref,
                      const sta::LibertyPort* out_port_ref,
                      const sta::Pvt* pvt,
                      const std::array<float, 2>& in_arr,
                      const std::array<float, 2>& in_slew,
                      float load_cap,
                      std::array<float, 2>& out_arr,
                      std::array<float, 2>& out_slew,
                      bool& has_arc);

}  // namespace rsz

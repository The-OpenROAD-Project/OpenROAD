// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sta/NetworkClass.hh"

namespace sta {
class dbSta;
class LibertyCell;
class Path;
class Pvt;
class Scene;
class Vertex;
}  // namespace sta

namespace rsz {

class Resizer;

// The VT-equivalent cells of cell that leak less, slowest first.
// getVTEquivCells() puts the lowest-leakage VT first.
std::vector<sta::LibertyCell*> higherVtCells(Resizer& resizer,
                                             sta::LibertyCell* cell);
// Needs Sta::ensureClkNetwork() of every mode.
bool isClockInAnyMode(sta::dbSta* sta, const sta::Pin* pin);
// The path a swap of the driver at vertex is timed on: its worst slack path,
// or worst arrival path when unconstrained.  Null at a startpoint.
const sta::Path* driverPath(sta::dbSta* sta, sta::Vertex* vertex);
// Non-clock driver pins of an editable logic stdcell that have a timing path.
// Empty when inst is not editable, drives any clock pin, or has no timed
// driver.  Needs Sta::ensureClkNetwork() of every mode.
std::vector<sta::Pin*> swappableDriverPins(Resizer& resizer,
                                           sta::Instance* inst);

// The power a cell swap saves at the STA activities.  Swaps keep the logic,
// so the activities hold, and each instance's STA power is read once instead
// of after every commit, which would propagate them again.  A swap scales it
// by the leakage and table-energy ratios of the cells; the fanin nets switch
// with the input pin capacitances.
class PowerEstimator
{
 public:
  explicit PowerEstimator(Resizer& resizer);

  // Read the STA power and pin activities of every instance.
  void init();
  // Forget the slews and loads read for the last batch.
  void clear() { insts_.clear(); }
  // Main thread: read what gain() needs for inst.
  void prepare(const sta::Instance* inst);
  // Thread safe once inst is prepared: the watts saved by swapping inst to
  // cell, which may be negative; zero for an instance without STA power.
  float gain(const sta::Instance* inst, sta::LibertyCell* cell) const;

 private:
  struct PinInput
  {
    std::string port;
    bool output;
    // Transitions per second.
    float density;
    // Slew at an input pin, by rise/fall index.
    float slews[2];
    // Capacitance an output pin drives.
    float load_cap;
  };
  // The STA power at init() and the cell it was read with.
  struct Anchor
  {
    sta::LibertyCell* cell;
    float leakage;
    float internal;
    std::vector<std::pair<std::string, float>> densities;
  };
  struct InstInput
  {
    const Anchor* anchor;
    sta::LibertyCell* cell;
    float voltage;
    std::vector<PinInput> pins;
  };

  // The instance's table energy per second with cell, from its pin
  // activities, slews and loads.
  float energy(const InstInput& inst, sta::LibertyCell* cell) const;
  const PinInput* findPin(const InstInput& inst, const std::string& port) const;

  Resizer& resizer_;
  const sta::Scene* scene_{nullptr};
  const sta::Pvt* pvt_{nullptr};
  std::unordered_map<const sta::Instance*, Anchor> anchors_;
  std::unordered_map<const sta::Instance*, InstInput> insts_;
};

}  // namespace rsz

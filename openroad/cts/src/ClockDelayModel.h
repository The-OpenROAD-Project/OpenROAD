// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Scene.hh"

namespace sta {
class dbSta;
}

namespace utl {
class Logger;
}

namespace cts {

// Delay and slew of clock tree stages for buffer selection, computed from
// liberty through rsz and from the estimated clock wire RC.
class ClockDelayModel
{
 public:
  ClockDelayModel(rsz::Resizer* resizer,
                  sta::dbSta* sta,
                  est::EstimateParasitics* estimate_parasitics,
                  utl::Logger* logger);
  ~ClockDelayModel();

  struct Result
  {
    double delay = 0.0;     // seconds
    double out_slew = 0.0;  // seconds
  };

  // Buffer driving load_cap farads with in_slew at its input; max of rise and
  // fall.
  Result bufferDelay(sta::LibertyCell* buffer,
                     double load_cap,
                     double in_slew) const;

  // Driver, wire of length_dbu, and extra_load at the far end, evaluated by the
  // session's ArcDelayCalc on a scratch network.  valid is false if the
  // network cannot be built, which is reported once per driver.
  struct StageResult
  {
    double delay = 0.0;
    double out_slew = 0.0;
    bool valid = false;
  };
  StageResult stageDelay(sta::LibertyCell* driver,
                         double length_dbu,
                         double extra_load,
                         double in_slew) const;

  // Elmore delay of a wire of length_dbu driving load_cap farads.
  Result wireDelay(double length_dbu, double load_cap, double in_slew) const;

  // Longest wire buffer can drive within its slew limit, in dbu; memoized.
  // 0 means no limit, as when no signal wire resistance is set.
  double maxWireLength(sta::LibertyCell* buffer) const;

  // Input pin capacitance, in farads.
  double inputCap(sta::LibertyCell* buffer) const;

  // Output pin slew and capacitance limits; 0 means no limit.
  double maxSlew(sta::LibertyCell* buffer) const;
  double maxLoad(sta::LibertyCell* buffer) const;

  // Cell area, used as the cost of a buffer.
  double area(sta::LibertyCell* buffer) const;

  // Liberty cell by name.
  sta::LibertyCell* findCell(const std::string& name) const;

  double capPerDBU() const { return cap_per_dbu_; }

 private:
  void ensureScratch() const;

  rsz::Resizer* resizer_;
  sta::dbSta* sta_;
  utl::Logger* logger_;
  const sta::Scene* scene_ = nullptr;
  const sta::MinMax* min_max_ = nullptr;
  double res_per_dbu_ = 0.0;  // ohms/dbu
  double cap_per_dbu_ = 0.0;  // farads/dbu
  mutable std::unordered_map<sta::LibertyCell*, double> max_wire_length_;

  // Scratch network for stageDelay(), built once and reused.
  est::EstimateParasitics* estimate_parasitics_ = nullptr;
  mutable odb::dbBlock* scratch_block_ = nullptr;
  mutable std::unique_ptr<sta::dbSta> scratch_sta_;
  // Drivers whose stage delay could not be computed, already reported.
  mutable std::unordered_set<const sta::LibertyCell*> invalid_stage_;
};

}  // namespace cts

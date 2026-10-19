// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <string>
#include <unordered_map>

#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Scene.hh"
#include "utl/Logger.h"

namespace sta {
class dbSta;
}

namespace cts {

// Delay and slew for clock tree buffering decisions, evaluated on demand from
// liberty and the estimated wire RC instead of read out of a precharacterized
// LUT.  See LoadDrivenBufferingPlan.md.
//
// Everything here is a thin wrapper over rsz, which already solves the same
// problem for repair_design: the buffer numbers come from Resizer's NLDM
// lookups and the wire RC comes from the same parasitics estimator TechChar
// uses.  Nothing is characterized ahead of time, so length and load are
// continuous -- there are no grid points to land between and no normalization
// to quantize.
class ClockDelayModel
{
 public:
  ClockDelayModel(rsz::Resizer* resizer,
                  sta::dbSta* sta,
                  est::EstimateParasitics* estimate_parasitics,
                  utl::Logger* logger);

  struct Result
  {
    double delay = 0.0;     // seconds
    double out_slew = 0.0;  // seconds
  };

  // Buffer driving load_cap farads with in_slew seconds at its input.
  // Rise and fall are combined with max(), which is what a constraint-driven
  // buffering decision wants.  Note TechChar averages them instead, so a
  // systematic offset against the LUT is expected.
  Result bufferDelay(sta::LibertyCell* buffer,
                     double load_cap,
                     double in_slew) const;

  // One buffered stage -- the driver, its wire, and the load at the far end --
  // evaluated by the session's configured sta::ArcDelayCalc on a real parasitic
  // network, rather than by the closed form below.
  //
  // This is what the timer that will ultimately judge the tree uses, so
  // agreeing with it matters more than being accurate in the abstract.  The
  // closed form is retained for the unbuffered case and as a fallback, and
  // because it is ~1000x cheaper; see stageDelayCost() in the plan doc.
  //
  // Returns feasible=false if the scratch network could not be built.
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

  // Pure wire of length_dbu driving load_cap farads.
  //
  // Lumped Elmore: with R = res_per_dbu * len and C = cap_per_dbu * len, the
  // delay is R * (C/2 + load).  Slew is combined in quadrature with the
  // incoming slew, converting the RC time constant to a 10-90% transition with
  // ln(9).  This is the same first-order model rsz uses when it has no
  // extracted parasitics.
  Result wireDelay(double length_dbu, double load_cap, double in_slew) const;

  // Longest wire this buffer can drive before its load slew limit is hit, in
  // dbu.  Delegates to Resizer::findMaxWireLength, memoized -- that call is
  // ~3000x the cost of bufferDelay and depends only on the cell.
  double maxWireLength(sta::LibertyCell* buffer) const;

  // Input pin capacitance, in farads.  A cell property, so it does not depend
  // on the driver or on slew -- which is what lets the load recurrence be
  // solved bottom-up in one pass, independently of the slew recurrence.
  double inputCap(sta::LibertyCell* buffer) const;

  // Liberty limits for the buffer's output pin.  Both return 0 when the
  // library declares no limit, which callers must read as "unconstrained"
  // rather than "zero".
  double maxSlew(sta::LibertyCell* buffer) const;
  double maxLoad(sta::LibertyCell* buffer) const;

  // Cell area.  A stand-in for power: within one clock buffer family the
  // switching power of a stage tracks its drive strength closely enough to
  // rank candidates, and area needs no scene or activity data.
  double area(sta::LibertyCell* buffer) const;

  // Liberty cell by name, for callers that have odb but not sta.
  sta::LibertyCell* findCell(const std::string& name) const;

  utl::Logger* logger() const { return logger_; }
  double slewFactor() const { return slew_factor_; }
  void reportStageUsage() const;

  double resPerDBU() const { return res_per_dbu_; }
  double capPerDBU() const { return cap_per_dbu_; }

 private:
  double computeSlewFactor() const;
  bool ensureScratch() const;

  rsz::Resizer* resizer_;
  sta::dbSta* sta_;
  utl::Logger* logger_;
  const sta::Scene* scene_ = nullptr;
  const sta::MinMax* min_max_ = nullptr;
  // RC-to-transition factor, from the library's slew thresholds.
  double slew_factor_ = 0.0;
  double res_per_dbu_ = 0.0;  // ohms/dbu
  double cap_per_dbu_ = 0.0;  // farads/dbu
  mutable std::unordered_map<sta::LibertyCell*, double> max_wire_length_;

  // Scratch network for stageDelay(), built once and reused.  cellWireDelay
  // stands one up per call, which measured 266us - 1.8ms; the cost has to be
  // amortised for this to be usable in the selection loop at all.
  est::EstimateParasitics* estimate_parasitics_ = nullptr;
  mutable odb::dbBlock* scratch_block_ = nullptr;
  mutable std::unique_ptr<sta::dbSta> scratch_sta_;
  mutable bool scratch_failed_ = false;
  mutable unsigned stage_calls_ = 0;
  mutable unsigned stage_fallbacks_ = 0;
};

}  // namespace cts

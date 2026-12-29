// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include "ScanValidateTypes.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "utl/Logger.h"

namespace sta {
class FuncExpr;
}  // namespace sta

namespace dft::validate {

// Read-only view of shift-mode constant propagation and combinational input
// sensitization over an OpenDB block, delegating boolean evaluation and
// propagation to OpenSTA's Liberty-backed `sta::Sim` engine (consuming active
// SDC `set_case_analysis` / `set_logic_*` constraints, supply nets, and tie
// cells without ever mutating SDC state).
class StaticPropagator
{
 public:
  explicit StaticPropagator(sta::dbSta* sta, utl::Logger* logger = nullptr);

  // Ensures OpenSTA's timing graph and Liberty-backed constant simulator
  // (`sta::Sim`) have propagated all active SDC, supply, and tie-cell
  // constants. Warns once when the design is not linked with timing libraries
  // so callers know constant propagation is degraded.
  void propagate();

  // Returns true if toggling `in_iterm` can affect `out_iterm` along an
  // enabled combinational timing arc under current OpenSTA propagated
  // constants (false when outputs/inputs are constant, non-combinational arcs
  // such as tristate enables are queried, or OpenSTA disables the arc).
  bool isInputSensitized(odb::dbInst* inst,
                         odb::dbITerm* out_iterm,
                         odb::dbITerm* in_iterm) const;

  // Returns the OpenSTA propagated state on `iterm`, or Unknown if unset.
  LogicValue getPinValue(odb::dbITerm* iterm) const;

  // Returns the evaluated output state for `output_iterm`, honoring direct SDC
  // binary constraints on `output_iterm` first, reporting HighZ when its
  // Liberty `three_state` enable evaluates to Zero, and otherwise returning
  // the propagated OpenSTA Sim value.
  LogicValue getDriverValue(odb::dbITerm* output_iterm) const;

  // Evaluates the Liberty `three_state` enable expression on `output_iterm`
  // against current OpenSTA `Sim` constants: One when actively driven, Zero
  // when disabled (HighZ), or Unknown when unconstrained or non-tristate.
  LogicValue getTristateEnableValue(odb::dbITerm* output_iterm) const;

  // Evaluates an arbitrary Liberty boolean `FuncExpr` (e.g., `three_state`,
  // latch `enable`, `clear`, or `preset`) on `inst` against current OpenSTA
  // `Sim` pin values.
  LogicValue evaluateFuncExpr(odb::dbInst* inst,
                              const sta::FuncExpr* expr) const;

 private:
  sta::dbSta* sta_;
  utl::Logger* logger_;
  bool warned_unlinked_ = false;
};

}  // namespace dft::validate

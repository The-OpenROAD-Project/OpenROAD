// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "StaticPropagator.hh"

#include "ScanValidateTypes.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "sta/FuncExpr.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SearchPred.hh"
#include "sta/TimingRole.hh"
#include "utl/Logger.h"

namespace dft::validate {

namespace {

bool isKnownBinary(LogicValue value);
LogicValue toValidateLogicValue(sta::LogicValue sta_val);
LogicValue getDirectSdcValue(const sta::Pin* pin, sta::dbSta* sta);
LogicValue evalExprImpl(const sta::FuncExpr* expr,
                        odb::dbInst* inst,
                        sta::dbSta* sta);
bool isStaLinked(sta::dbSta* sta);

}  // namespace

// ---------------------------------------------------------------------------
// StaticPropagator public API
// ---------------------------------------------------------------------------

StaticPropagator::StaticPropagator(sta::dbSta* sta, utl::Logger* logger)
    : sta_(sta), logger_(logger)
{
}

void StaticPropagator::propagate()
{
  if (!isStaLinked(sta_)) {
    if (logger_ != nullptr && !warned_unlinked_) {
      warned_unlinked_ = true;
      logger_->warn(utl::DFT,
                    55,
                    "Design is not linked with timing libraries; shift-mode "
                    "constant propagation is degraded.");
    }
    return;
  }
  sta_->ensureGraph();

  // Trigger OpenSTA Sim constant propagation once upfront via any graph vertex.
  if (sta::Graph* graph = sta_->graph()) {
    sta::VertexIterator vertex_iter(graph);
    if (vertex_iter.hasNext()) {
      (void) sta_->simLogicValue(vertex_iter.next()->pin(), sta_->cmdMode());
    }
  }

  if (logger_ != nullptr) {
    debugPrint(logger_,
               utl::DFT,
               "validate",
               1,
               "StaticPropagator synchronized OpenSTA Sim constants.");
  }
}

bool StaticPropagator::isInputSensitized(odb::dbInst* inst,
                                         odb::dbITerm* out_iterm,
                                         odb::dbITerm* in_iterm) const
{
  if (inst == nullptr || out_iterm == nullptr || in_iterm == nullptr
      || out_iterm->getInst() != inst || in_iterm->getInst() != inst) {
    return false;
  }
  if (!isStaLinked(sta_)) {
    return true;
  }
  sta::dbNetwork* db_network = sta_->getDbNetwork();
  const sta::Pin* from_pin = db_network->dbToSta(in_iterm);
  const sta::Pin* to_pin = db_network->dbToSta(out_iterm);
  if (from_pin == nullptr || to_pin == nullptr) {
    return false;
  }

  const sta::Mode* mode = sta_->cmdMode();
  // Calling simLogicValue ensures both graph_ and mode->sim() are up to date.
  // Reject constant endpoints and pin-level set_disable_timing up front so
  // both Liberty and Liberty-less (black-box) instances honor them uniformly.
  if (isKnownBinary(toValidateLogicValue(sta_->simLogicValue(to_pin, mode)))
      || isKnownBinary(
          toValidateLogicValue(sta_->simLogicValue(from_pin, mode)))) {
    return false;
  }
  const sta::Sdc* sdc = mode->sdc();
  if (sdc != nullptr
      && (sdc->isDisabledConstraint(from_pin)
          || sdc->isDisabledConstraint(to_pin))) {
    return false;
  }
  if (getTristateEnableValue(out_iterm) == LogicValue::Zero) {
    return false;
  }
  sta::Graph* graph = sta_->graph();
  if (graph == nullptr) {
    return true;
  }
  const sta::Cell* sta_cell = inst->getMaster() != nullptr
                                  ? db_network->dbToSta(inst->getMaster())
                                  : nullptr;
  const bool has_liberty
      = sta_cell != nullptr && db_network->libertyCell(sta_cell) != nullptr;
  sta::Vertex* to_vertex = graph->pinDrvrVertex(to_pin);
  if (to_vertex == nullptr) {
    return !has_liberty;
  }

  sta::SearchPred0 pred(sta_);
  if (!pred.searchTo(to_vertex, mode)) {
    return false;
  }

  bool found_comb_edge = false;
  sta::VertexInEdgeIterator edge_iter(to_vertex, graph);
  while (edge_iter.hasNext()) {
    sta::Edge* edge = edge_iter.next();
    if (edge->role() != sta::TimingRole::combinational()) {
      continue;
    }
    sta::Vertex* from_vertex = edge->from(graph);
    if (from_vertex->pin() != from_pin) {
      continue;
    }
    found_comb_edge = true;
    if (pred.searchFrom(from_vertex, mode) && pred.searchThru(edge, mode)) {
      return true;
    }
  }
  return !found_comb_edge && !has_liberty;
}

LogicValue StaticPropagator::getPinValue(odb::dbITerm* iterm) const
{
  if (iterm == nullptr || !isStaLinked(sta_)) {
    return LogicValue::Unknown;
  }
  const sta::Pin* pin = sta_->getDbNetwork()->dbToSta(iterm);
  if (pin == nullptr) {
    return LogicValue::Unknown;
  }
  return toValidateLogicValue(sta_->simLogicValue(pin, sta_->cmdMode()));
}

LogicValue StaticPropagator::getDriverValue(odb::dbITerm* output_iterm) const
{
  if (output_iterm == nullptr || !isStaLinked(sta_)) {
    return LogicValue::Unknown;
  }
  const sta::Pin* pin = sta_->getDbNetwork()->dbToSta(output_iterm);
  if (pin != nullptr) {
    // Explicit user SDC constraint placed directly on this driver pin wins over
    // Liberty three_state evaluation, while net-propagated values from another
    // driver on a shared bus do not mask a disabled bidirect/tristate driver.
    const LogicValue direct_sdc = getDirectSdcValue(pin, sta_);
    if (isKnownBinary(direct_sdc)) {
      return direct_sdc;
    }
  }
  if (getTristateEnableValue(output_iterm) == LogicValue::Zero) {
    return LogicValue::HighZ;
  }
  return getPinValue(output_iterm);
}

LogicValue StaticPropagator::getTristateEnableValue(
    odb::dbITerm* output_iterm) const
{
  if (output_iterm == nullptr || !isStaLinked(sta_)) {
    return LogicValue::Unknown;
  }
  sta::dbNetwork* db_network = sta_->getDbNetwork();
  const sta::Pin* pin = db_network->dbToSta(output_iterm);
  if (pin == nullptr) {
    return LogicValue::Unknown;
  }
  if (sta::LibertyPort* lib_port = db_network->libertyPort(pin)) {
    if (const sta::FuncExpr* tri_en = lib_port->tristateEnable()) {
      return evaluateFuncExpr(output_iterm->getInst(), tri_en);
    }
  }
  return LogicValue::Unknown;
}

LogicValue StaticPropagator::evaluateFuncExpr(odb::dbInst* inst,
                                              const sta::FuncExpr* expr) const
{
  return evalExprImpl(expr, inst, sta_);
}

namespace {

// ---------------------------------------------------------------------------
// Stateless OpenSTA / OpenDB adapter helpers
// ---------------------------------------------------------------------------

// Returns true when `value` is a definite binary state (`Zero` or `One`).
bool isKnownBinary(const LogicValue value)
{
  return value == LogicValue::Zero || value == LogicValue::One;
}

// Maps OpenSTA's `LogicValue` into the four-valued scan validation domain.
LogicValue toValidateLogicValue(const sta::LogicValue sta_val)
{
  if (sta_val == sta::LogicValue::zero) {
    return LogicValue::Zero;
  }
  if (sta_val == sta::LogicValue::one) {
    return LogicValue::One;
  }
  return LogicValue::Unknown;
}

// Returns an explicit user SDC `set_case_analysis` / `set_logic_*` binary
// constraint placed directly on `pin`, or Unknown if none is set on `pin`.
LogicValue getDirectSdcValue(const sta::Pin* pin, sta::dbSta* sta)
{
  if (pin == nullptr || sta == nullptr || sta->cmdMode() == nullptr) {
    return LogicValue::Unknown;
  }
  const sta::Sdc* sdc = sta->cmdMode()->sdc();
  if (sdc == nullptr) {
    return LogicValue::Unknown;
  }
  sta::LogicValue val = sta::LogicValue::unknown;
  bool exists = false;
  sdc->caseLogicValue(pin, val, exists);
  if (exists) {
    return toValidateLogicValue(val);
  }
  sdc->logicValue(pin, val, exists);
  if (exists) {
    return toValidateLogicValue(val);
  }
  return LogicValue::Unknown;
}

// Recursively evaluates a Liberty `FuncExpr` against current OpenSTA `Sim` pin
// values on `inst`.
LogicValue evalExprImpl(const sta::FuncExpr* expr,
                        odb::dbInst* inst,
                        sta::dbSta* sta)
{
  if (expr == nullptr || inst == nullptr || !isStaLinked(sta)) {
    return LogicValue::Unknown;
  }
  switch (expr->op()) {
    case sta::FuncExpr::Op::zero:
      return LogicValue::Zero;
    case sta::FuncExpr::Op::one:
      return LogicValue::One;
    case sta::FuncExpr::Op::port: {
      const sta::LibertyPort* port = expr->port();
      if (port == nullptr) {
        return LogicValue::Unknown;
      }
      odb::dbITerm* iterm = inst->findITerm(port->name().c_str());
      if (iterm == nullptr) {
        return LogicValue::Unknown;
      }
      const sta::Pin* pin = sta->getDbNetwork()->dbToSta(iterm);
      if (pin == nullptr) {
        return LogicValue::Unknown;
      }
      return toValidateLogicValue(sta->simLogicValue(pin, sta->cmdMode()));
    }
    case sta::FuncExpr::Op::not_: {
      const LogicValue v = evalExprImpl(expr->left(), inst, sta);
      if (v == LogicValue::Zero) {
        return LogicValue::One;
      }
      if (v == LogicValue::One) {
        return LogicValue::Zero;
      }
      return LogicValue::Unknown;
    }
    case sta::FuncExpr::Op::and_: {
      const LogicValue a = evalExprImpl(expr->left(), inst, sta);
      const LogicValue b = evalExprImpl(expr->right(), inst, sta);
      if (a == LogicValue::Zero || b == LogicValue::Zero) {
        return LogicValue::Zero;
      }
      if (a == LogicValue::One && b == LogicValue::One) {
        return LogicValue::One;
      }
      return LogicValue::Unknown;
    }
    case sta::FuncExpr::Op::or_: {
      const LogicValue a = evalExprImpl(expr->left(), inst, sta);
      const LogicValue b = evalExprImpl(expr->right(), inst, sta);
      if (a == LogicValue::One || b == LogicValue::One) {
        return LogicValue::One;
      }
      if (a == LogicValue::Zero && b == LogicValue::Zero) {
        return LogicValue::Zero;
      }
      return LogicValue::Unknown;
    }
    case sta::FuncExpr::Op::xor_: {
      const LogicValue a = evalExprImpl(expr->left(), inst, sta);
      const LogicValue b = evalExprImpl(expr->right(), inst, sta);
      if (!isKnownBinary(a) || !isKnownBinary(b)) {
        return LogicValue::Unknown;
      }
      return a == b ? LogicValue::Zero : LogicValue::One;
    }
  }
  return LogicValue::Unknown;
}

// Guards OpenSTA queries when `sta` is absent, not linked to a block, or has
// no loaded Liberty library (preventing STA-2141 in Sta::ensureLibLinked()).
bool isStaLinked(sta::dbSta* sta)
{
  if (sta == nullptr || sta->cmdMode() == nullptr) {
    return false;
  }
  sta::dbNetwork* db_network = sta->getDbNetwork();
  return db_network != nullptr && db_network->topInstance() != nullptr
         && db_network->defaultLibertyLibrary() != nullptr;
}

}  // namespace

}  // namespace dft::validate

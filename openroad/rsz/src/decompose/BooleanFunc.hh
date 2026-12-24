// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "DecomposeTypes.hh"
#include "sta/FuncExpr.hh"

namespace sta {
class LibertyPort;
}  // namespace sta

namespace rsz {

// Pure Boolean, truth-table, PrimOp, and Liberty FuncExpr helpers used by the
// decomposer catalog, synthesizer, and evaluator.

bool evalPrimOp(PrimOp op, bool x0, bool x1, bool x2, bool x3 = false);
int primOpArity(PrimOp op);
int primPinCmosStages(PrimOp op, int pin_idx);
int planPinCmosStages(const DecompPlan& plan, int num_inputs, int src_i);
int maxPlanDepth(const DecompPlan& plan, int num_inputs);
TruthTable256 simulatePlan(const DecompPlan& plan, int num_inputs);
TruthTable256 simulatePlanWithStuckPin(const DecompPlan& plan,
                                       int num_inputs,
                                       int forced_node,
                                       int forced_pin,
                                       bool forced_val);
bool hasRedundantPlanPin(const DecompPlan& plan,
                         int num_inputs,
                         const TruthTable256& target_tt);

uint64_t validWordMask(int num_vars, int word_idx);
bool ttGetBit(const TruthTable256& tt, int row);
void ttSetBit(TruthTable256& tt, int row, bool val);
TruthTable256 ttOne(int num_vars);
TruthTable256 ttVar(int var_idx, int num_vars);
TruthTable256 ttNot(const TruthTable256& a, int num_vars);
TruthTable256 ttAnd(const TruthTable256& a, const TruthTable256& b);
TruthTable256 ttOr(const TruthTable256& a, const TruthTable256& b);
bool ttIsZero(const TruthTable256& a);
bool ttIsSubset(const TruthTable256& sub, const TruthTable256& sup);
TruthTable256 ttApplyOp(PrimOp op,
                        const TruthTable256& a,
                        const TruthTable256& b,
                        const TruthTable256& c,
                        const TruthTable256& d,
                        int num_vars);
TruthTable256 ttCofactor(const TruthTable256& tt,
                         int var_idx,
                         bool val,
                         int num_vars);
bool ttDependsOnVar(const TruthTable256& tt, int var_idx, int num_vars);
uint16_t primOpTt16(PrimOp op, int arity);
int projectRowMask(int row, const std::vector<int>& vars);

// True when every port the expression reads is one of in_ports; a null
// expression is invalid. Checks output functions and timing-arc conditions.
template <typename PortT>
bool areAllFuncPortsValid(const sta::FuncExpr* expr,
                          const std::vector<PortT*>& in_ports)
{
  if (expr == nullptr) {
    return false;
  }
  using Op = sta::FuncExpr::Op;
  switch (expr->op()) {
    case Op::port:
      return std::ranges::find(in_ports, expr->port()) != in_ports.end();
    case Op::not_:
      return areAllFuncPortsValid(expr->left(), in_ports);
    case Op::and_:
    case Op::or_:
    case Op::xor_:
      return areAllFuncPortsValid(expr->left(), in_ports)
             && areAllFuncPortsValid(expr->right(), in_ports);
    case Op::one:
    case Op::zero:
      return true;
  }
  return false;
}

bool evalFuncExprRow(const sta::FuncExpr* expr,
                     const std::vector<const sta::LibertyPort*>& in_ports,
                     int row);
TruthTable256 computeFuncTruthTable(
    const sta::FuncExpr* expr,
    const std::vector<const sta::LibertyPort*>& in_ports);
bool doesPortPermMatchOp(PrimOp op,
                         const sta::FuncExpr* func,
                         const std::vector<const sta::LibertyPort*>& p_ports);
bool doesAnyPermMatchOp(PrimOp op,
                        const sta::FuncExpr* func,
                        const std::vector<const sta::LibertyPort*>& in_ports);

bool isFastThreeInputTwoStack(const TruthTable256& tt);
bool isFastFourInputPrimitive(const TruthTable256& tt);
bool isDeepComplexTruthTable(const TruthTable256& tt, int num_inputs);
bool isDuplicatePlanStructure(const DecompPlan& plan,
                              const std::vector<DecompPlan>& plans);

}  // namespace rsz

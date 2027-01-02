// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "BooleanFunc.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <utility>
#include <vector>

#include "DecomposeTypes.hh"
#include "sta/FuncExpr.hh"

namespace rsz {

namespace {

// Rows of a truth-table word in which variable v < 6 is 1; variables 6 and 7
// select the word instead.
constexpr std::array<uint64_t, 6> kVarRowMask{
    0xAAAAAAAAAAAAAAAAULL,
    0xCCCCCCCCCCCCCCCCULL,
    0xF0F0F0F0F0F0F0F0ULL,
    0xFF00FF00FF00FF00ULL,
    0xFFFF0000FFFF0000ULL,
    0xFFFFFFFF00000000ULL,
};

// Evaluate op on 64 truth-table rows at once.
uint64_t evalPrimOpWord(const PrimOp op,
                        const uint64_t x0,
                        const uint64_t x1,
                        const uint64_t x2,
                        const uint64_t x3)
{
  switch (op) {
    case PrimOp::kInv:
      return ~x0;
    case PrimOp::kBuf:
      return x0;
    case PrimOp::kNand2:
      return ~(x0 & x1);
    case PrimOp::kNor2:
      return ~(x0 | x1);
    case PrimOp::kAnd2:
      return x0 & x1;
    case PrimOp::kOr2:
      return x0 | x1;
    case PrimOp::kNand3:
      return ~(x0 & x1 & x2);
    case PrimOp::kNor3:
      return ~(x0 | x1 | x2);
    case PrimOp::kAnd3:
      return x0 & x1 & x2;
    case PrimOp::kOr3:
      return x0 | x1 | x2;
    case PrimOp::kNand3B:
      return ~(~x0 & x1 & x2);
    case PrimOp::kNor3B:
      return ~(~x0 | x1 | x2);
    case PrimOp::kNand2B:
      return ~(~x0 & x1);
    case PrimOp::kNor2B:
      return ~(~x0 | x1);
    case PrimOp::kAnd2B:
      return ~x0 & x1;
    case PrimOp::kOr2B:
      return ~x0 | x1;
    case PrimOp::kXor2:
      return x0 ^ x1;
    case PrimOp::kXnor2:
      return ~(x0 ^ x1);
    case PrimOp::kAoi21:
      return ~((x0 & x1) | x2);
    case PrimOp::kOai21:
      return ~((x0 | x1) & x2);
    case PrimOp::kMux2:
      return (~x2 & x0) | (x2 & x1);
    case PrimOp::kMuxi2:
      return ~((~x2 & x0) | (x2 & x1));
    case PrimOp::kNand4:
      return ~(x0 & x1 & x2 & x3);
    case PrimOp::kAnd4:
      return x0 & x1 & x2 & x3;
    case PrimOp::kAoi22:
      return ~((x0 & x1) | (x2 & x3));
    case PrimOp::kOai22:
      return ~((x0 | x1) & (x2 | x3));
    case PrimOp::kCount:
      break;
  }
  return 0ULL;
}

}  // namespace

bool evalPrimOp(const PrimOp op,
                const bool x0,
                const bool x1,
                const bool x2,
                const bool x3)
{
  return (evalPrimOpWord(op, x0, x1, x2, x3) & 1ULL) != 0ULL;
}

int primOpArity(const PrimOp op)
{
  switch (op) {
    case PrimOp::kInv:
    case PrimOp::kBuf:
      return 1;
    case PrimOp::kNand2:
    case PrimOp::kNor2:
    case PrimOp::kAnd2:
    case PrimOp::kOr2:
    case PrimOp::kNand2B:
    case PrimOp::kNor2B:
    case PrimOp::kAnd2B:
    case PrimOp::kOr2B:
    case PrimOp::kXor2:
    case PrimOp::kXnor2:
      return 2;
    case PrimOp::kNand3:
    case PrimOp::kNor3:
    case PrimOp::kAnd3:
    case PrimOp::kOr3:
    case PrimOp::kNand3B:
    case PrimOp::kNor3B:
    case PrimOp::kAoi21:
    case PrimOp::kOai21:
    case PrimOp::kMux2:
    case PrimOp::kMuxi2:
      return 3;
    case PrimOp::kNand4:
    case PrimOp::kAnd4:
    case PrimOp::kAoi22:
    case PrimOp::kOai22:
      return 4;
    case PrimOp::kCount:
      break;
  }
  return 0;
}

int primPinCmosStages(const PrimOp op, const int pin_idx)
{
  switch (op) {
    case PrimOp::kInv:
    case PrimOp::kNand2:
    case PrimOp::kNor2:
    case PrimOp::kNand3:
    case PrimOp::kNor3:
    case PrimOp::kAoi21:
    case PrimOp::kOai21:
    case PrimOp::kNand4:
    case PrimOp::kAoi22:
    case PrimOp::kOai22:
      return 1;
    case PrimOp::kNand3B:
    case PrimOp::kNor3B:
    case PrimOp::kNand2B:
    case PrimOp::kNor2B:
      return pin_idx == 0 ? 2 : 1;
    case PrimOp::kMuxi2:
      return pin_idx == 2 ? 2 : 1;
    case PrimOp::kAnd2B:
    case PrimOp::kOr2B:
      return pin_idx == 0 ? 3 : 2;
    case PrimOp::kMux2:
      return pin_idx == 2 ? 3 : 2;
    case PrimOp::kBuf:
    case PrimOp::kAnd2:
    case PrimOp::kOr2:
    case PrimOp::kAnd3:
    case PrimOp::kOr3:
    case PrimOp::kXor2:
    case PrimOp::kXnor2:
    case PrimOp::kAnd4:
      return 2;
    case PrimOp::kCount:
      break;
  }
  return 2;
}

int planPinCmosStages(const DecompPlan& plan,
                      const int num_inputs,
                      const int src_i)
{
  const int n = static_cast<int>(plan.nodes.size());
  if (n == 0 || src_i < 0 || src_i >= num_inputs) {
    return 0;
  }
  std::vector<int> stages(num_inputs + n, -1);
  stages[src_i] = 0;
  for (int i = 0; i < n; ++i) {
    const DecompNode& node = plan.nodes[i];
    int best = -1;
    for (int p = 0; p < node.arity; ++p) {
      const int fin = node.fanins[p];
      if (fin >= 0 && fin < num_inputs + i && stages[fin] >= 0) {
        best = std::max(best, stages[fin] + primPinCmosStages(node.op, p));
      }
    }
    stages[num_inputs + i] = best;
  }
  return std::max(0, stages[num_inputs + n - 1]);
}

int maxPlanDepth(const DecompPlan& plan, const int num_inputs)
{
  const int n = static_cast<int>(plan.nodes.size());
  if (n == 0) {
    return 0;
  }
  std::vector<int> depth(num_inputs + n, 0);
  for (int i = 0; i < n; ++i) {
    const DecompNode& node = plan.nodes[i];
    int d = 0;
    for (int p = 0; p < node.arity; ++p) {
      const int src = node.fanins[p];
      if (src >= 0 && src < num_inputs + i) {
        d = std::max(d, depth[src]);
      }
    }
    depth[num_inputs + i] = d + 1;
  }
  return depth[num_inputs + n - 1];
}

TruthTable256 simulatePlan(const DecompPlan& plan, const int num_inputs)
{
  return simulatePlanWithStuckPin(plan,
                                  num_inputs,
                                  /*forced_node=*/-1,
                                  /*forced_pin=*/-1,
                                  /*forced_val=*/false);
}

TruthTable256 simulatePlanWithStuckPin(const DecompPlan& plan,
                                       const int num_inputs,
                                       const int forced_node,
                                       const int forced_pin,
                                       const bool forced_val)
{
  const TruthTable256 zero_tt;
  const TruthTable256 one_tt = ttOne(num_inputs);
  const TruthTable256& stuck_tt = forced_val ? one_tt : zero_tt;
  std::vector<TruthTable256> sigs;
  sigs.reserve(num_inputs + static_cast<int>(plan.nodes.size()));
  for (int i = 0; i < num_inputs; ++i) {
    sigs.push_back(ttVar(i, num_inputs));
  }
  for (int nidx = 0; std::cmp_less(nidx, plan.nodes.size()); ++nidx) {
    const DecompNode& node = plan.nodes[nidx];
    std::array<const TruthTable256*, 4> in_tts{
        &zero_tt,
        &zero_tt,
        &zero_tt,
        &zero_tt,
    };
    for (int p = 0; p < node.arity; ++p) {
      in_tts[p] = (nidx == forced_node && p == forced_pin)
                      ? &stuck_tt
                      : &sigs[node.fanins[p]];
    }
    sigs.push_back(ttApplyOp(
        node.op, *in_tts[0], *in_tts[1], *in_tts[2], *in_tts[3], num_inputs));
  }
  return sigs.empty() ? zero_tt : sigs.back();
}

bool hasRedundantPlanPin(const DecompPlan& plan,
                         const int num_inputs,
                         const TruthTable256& target_tt)
{
  for (int nidx = 0; std::cmp_less(nidx, plan.nodes.size()); ++nidx) {
    const DecompNode& node = plan.nodes[nidx];
    for (int p = 0; p < node.arity; ++p) {
      if (simulatePlanWithStuckPin(plan, num_inputs, nidx, p, false)
              == target_tt
          || simulatePlanWithStuckPin(plan, num_inputs, nidx, p, true)
                 == target_tt) {
        return true;
      }
    }
  }
  return false;
}

uint64_t validWordMask(const int num_vars, const int word_idx)
{
  const int rows = static_cast<int>(1U << static_cast<uint32_t>(num_vars));
  const int bit_lo = word_idx * 64;
  if (bit_lo >= rows) {
    return 0ULL;
  }
  const int rem = rows - bit_lo;
  if (rem >= 64) {
    return ~0ULL;
  }
  return (uint64_t{1} << static_cast<uint32_t>(rem)) - 1ULL;
}

bool ttGetBit(const TruthTable256& tt, const int row)
{
  const uint32_t urow = static_cast<uint32_t>(row);
  return ((tt.words[urow >> 6U] >> (urow & 63U)) & 1ULL) != 0ULL;
}

void ttSetBit(TruthTable256& tt, const int row, const bool val)
{
  const uint32_t urow = static_cast<uint32_t>(row);
  const uint64_t mask = uint64_t{1} << (urow & 63U);
  if (val) {
    tt.words[urow >> 6U] |= mask;
  } else {
    tt.words[urow >> 6U] &= ~mask;
  }
}

TruthTable256 ttOne(const int num_vars)
{
  TruthTable256 out;
  for (int w = 0; w < 4; ++w) {
    out.words[w] = validWordMask(num_vars, w);
  }
  return out;
}

TruthTable256 ttVar(const int var_idx, const int num_vars)
{
  TruthTable256 out;
  for (uint32_t w = 0U; w < 4U; ++w) {
    uint64_t rows = 0ULL;
    if (var_idx < 6) {
      rows = kVarRowMask[var_idx];
    } else if (((w >> static_cast<uint32_t>(var_idx - 6)) & 1U) != 0U) {
      rows = ~0ULL;
    }
    out.words[w] = rows & validWordMask(num_vars, static_cast<int>(w));
  }
  return out;
}

TruthTable256 ttNot(const TruthTable256& a, const int num_vars)
{
  TruthTable256 out;
  for (int w = 0; w < 4; ++w) {
    out.words[w] = (~a.words[w]) & validWordMask(num_vars, w);
  }
  return out;
}

TruthTable256 ttAnd(const TruthTable256& a, const TruthTable256& b)
{
  TruthTable256 out;
  for (int w = 0; w < 4; ++w) {
    out.words[w] = a.words[w] & b.words[w];
  }
  return out;
}

TruthTable256 ttOr(const TruthTable256& a, const TruthTable256& b)
{
  TruthTable256 out;
  for (int w = 0; w < 4; ++w) {
    out.words[w] = a.words[w] | b.words[w];
  }
  return out;
}

bool ttIsZero(const TruthTable256& a)
{
  return (a.words[0] | a.words[1] | a.words[2] | a.words[3]) == 0ULL;
}

bool ttIsSubset(const TruthTable256& sub, const TruthTable256& sup)
{
  for (int w = 0; w < 4; ++w) {
    if ((sub.words[w] & (~sup.words[w])) != 0ULL) {
      return false;
    }
  }
  return true;
}

TruthTable256 ttApplyOp(const PrimOp op,
                        const TruthTable256& a,
                        const TruthTable256& b,
                        const TruthTable256& c,
                        const TruthTable256& d,
                        const int num_vars)
{
  TruthTable256 out;
  for (int w = 0; w < 4; ++w) {
    out.words[w]
        = evalPrimOpWord(op, a.words[w], b.words[w], c.words[w], d.words[w])
          & validWordMask(num_vars, w);
  }
  return out;
}

TruthTable256 ttCofactor(const TruthTable256& tt,
                         const int var_idx,
                         const bool val,
                         const int num_vars)
{
  // Copy the half of the rows with var_idx == val onto the other half.
  TruthTable256 out;
  for (uint32_t w = 0U; w < 4U; ++w) {
    uint64_t rows = 0ULL;
    if (var_idx < 6) {
      const uint64_t mask = kVarRowMask[var_idx];
      const uint32_t shift = 1U << static_cast<uint32_t>(var_idx);
      const uint64_t half = tt.words[w] & (val ? mask : ~mask);
      rows = half | (val ? (half >> shift) : (half << shift));
    } else {
      const uint32_t word_bit = 1U << static_cast<uint32_t>(var_idx - 6);
      rows = tt.words[val ? (w | word_bit) : (w & ~word_bit)];
    }
    out.words[w] = rows & validWordMask(num_vars, static_cast<int>(w));
  }
  return out;
}

bool ttDependsOnVar(const TruthTable256& tt,
                    const int var_idx,
                    const int num_vars)
{
  return ttCofactor(tt, var_idx, false, num_vars)
         != ttCofactor(tt, var_idx, true, num_vars);
}

uint16_t primOpTt16(const PrimOp op, const int arity)
{
  uint16_t tt16 = 0U;
  const uint32_t rows = 1U << static_cast<uint32_t>(arity);
  for (uint32_t r = 0U; r < rows; ++r) {
    if (evalPrimOp(op,
                   (r & 1U) != 0U,
                   (r & 2U) != 0U,
                   (r & 4U) != 0U,
                   (r & 8U) != 0U)) {
      tt16 |= static_cast<uint16_t>(1U << r);
    }
  }
  return tt16;
}

int projectRowMask(const int row, const std::vector<int>& vars)
{
  const uint32_t urow = static_cast<uint32_t>(row);
  uint32_t idx = 0U;
  for (size_t j = 0; j < vars.size(); ++j) {
    idx |= (((urow >> static_cast<uint32_t>(vars[j])) & 1U) << j);
  }
  return static_cast<int>(idx);
}

bool evalFuncExprRow(const sta::FuncExpr* expr,
                     const std::vector<const sta::LibertyPort*>& in_ports,
                     const int row)
{
  using Op = sta::FuncExpr::Op;
  switch (expr->op()) {
    case Op::not_:
      return !evalFuncExprRow(expr->left(), in_ports, row);
    case Op::and_:
      return evalFuncExprRow(expr->left(), in_ports, row)
             && evalFuncExprRow(expr->right(), in_ports, row);
    case Op::or_:
      return evalFuncExprRow(expr->left(), in_ports, row)
             || evalFuncExprRow(expr->right(), in_ports, row);
    case Op::xor_:
      return evalFuncExprRow(expr->left(), in_ports, row)
             != evalFuncExprRow(expr->right(), in_ports, row);
    case Op::one:
      return true;
    case Op::zero:
      return false;
    case Op::port: {
      const sta::LibertyPort* target = expr->port();
      for (size_t i = 0; i < in_ports.size(); ++i) {
        if (in_ports[i] == target) {
          return ((static_cast<uint32_t>(row) >> i) & 1U) != 0U;
        }
      }
      return false;
    }
  }
  return false;
}

TruthTable256 computeFuncTruthTable(
    const sta::FuncExpr* expr,
    const std::vector<const sta::LibertyPort*>& in_ports)
{
  TruthTable256 tt;
  const int num_vars = static_cast<int>(in_ports.size());
  const int rows = static_cast<int>(1U << static_cast<uint32_t>(num_vars));
  for (int r = 0; r < rows; ++r) {
    if (evalFuncExprRow(expr, in_ports, r)) {
      ttSetBit(tt, r, true);
    }
  }
  return tt;
}

bool doesPortPermMatchOp(const PrimOp op,
                         const sta::FuncExpr* func,
                         const std::vector<const sta::LibertyPort*>& p_ports)
{
  const int m = static_cast<int>(p_ports.size());
  const uint32_t rows = 1U << static_cast<uint32_t>(m);
  for (uint32_t r = 0U; r < rows; ++r) {
    const bool b0 = (r & 1U) != 0U;
    const bool b1 = m >= 2 ? ((r & 2U) != 0U) : false;
    const bool b2 = m >= 3 ? ((r & 4U) != 0U) : false;
    const bool b3 = m >= 4 ? ((r & 8U) != 0U) : false;
    if (evalFuncExprRow(func, p_ports, static_cast<int>(r))
        != evalPrimOp(op, b0, b1, b2, b3)) {
      return false;
    }
  }
  return true;
}

bool doesAnyPermMatchOp(const PrimOp op,
                        const sta::FuncExpr* func,
                        const std::vector<const sta::LibertyPort*>& in_ports)
{
  const int m = static_cast<int>(in_ports.size());
  if (func == nullptr || primOpArity(op) != m) {
    return false;
  }
  std::vector<int> perm(m);
  std::iota(perm.begin(), perm.end(), 0);
  do {
    std::vector<const sta::LibertyPort*> p_ports(m);
    for (int i = 0; i < m; ++i) {
      p_ports[i] = in_ports[perm[i]];
    }
    if (doesPortPermMatchOp(op, func, p_ports)) {
      return true;
    }
  } while (std::ranges::next_permutation(perm).found);
  return false;
}

bool isFastThreeInputTwoStack(const TruthTable256& tt)
{
  const uint32_t mask = static_cast<uint32_t>(tt.words[0] & 0xFFULL);
  constexpr std::array<uint32_t, 3> kVars{0xAAU, 0xCCU, 0xF0U};

  // Single-stage CMOS inverting 2-stack primitives: AOI21 and OAI21.
  for (int c = 0; c < 3; ++c) {
    const uint32_t va = kVars[(c + 1) % 3];
    const uint32_t vb = kVars[(c + 2) % 3];
    const uint32_t vc = kVars[c];
    const uint32_t aoi21 = (~((va & vb) | vc)) & 0xFFU;
    const uint32_t oai21 = (~((va | vb) & vc)) & 0xFFU;
    if (mask == aoi21 || mask == oai21) {
      return true;
    }
  }

  // Standard 2:1 mux / inverting mux primitives (MUX2 and MUXI2) under either
  // select-branch assignment ((!S & A) | (S & B) and (!S & B) | (S & A)).
  for (int s = 0; s < 3; ++s) {
    const uint32_t vs = kVars[s];
    const uint32_t va = kVars[(s + 1) % 3];
    const uint32_t vb = kVars[(s + 2) % 3];
    const uint32_t nvs = (~vs) & 0xFFU;
    for (const uint32_t pol : {0U, 3U}) {
      const uint32_t la = ((pol & 1U) != 0U) ? ((~va) & 0xFFU) : va;
      const uint32_t lb = ((pol & 2U) != 0U) ? ((~vb) & 0xFFU) : vb;
      const uint32_t fn0 = ((nvs & la) | (vs & lb)) & 0xFFU;
      const uint32_t fn1 = ((nvs & lb) | (vs & la)) & 0xFFU;
      if (fn0 == mask || fn1 == mask) {
        return true;
      }
    }
  }
  return false;
}

bool isFastFourInputPrimitive(const TruthTable256& tt)
{
  const uint32_t mask = static_cast<uint32_t>(tt.words[0] & 0xFFFFULL);
  if (mask == 0x7FFFU) {
    return true;
  }
  constexpr std::array<uint32_t, 4> kVars{0xAAAAU, 0xCCCCU, 0xF0F0U, 0xFF00U};
  constexpr std::array<std::array<int, 3>, 3> kParts{
      std::array<int, 3>{0, 1, 2},
      std::array<int, 3>{0, 2, 1},
      std::array<int, 3>{1, 2, 0},
  };
  for (const std::array<int, 3>& part : kParts) {
    const uint32_t va = kVars[part[0]];
    const uint32_t vb = kVars[part[1]];
    const uint32_t vc = kVars[part[2]];
    const uint32_t vd = kVars[3];
    const uint32_t aoi = (~((va & vb) | (vc & vd))) & 0xFFFFU;
    const uint32_t oai = (~((va | vb) & (vc | vd))) & 0xFFFFU;
    if (mask == aoi || mask == oai) {
      return true;
    }
  }
  return false;
}

bool isDeepComplexTruthTable(const TruthTable256& tt, const int num_inputs)
{
  if (num_inputs >= 5) {
    return true;
  }
  if (num_inputs == 4) {
    return !isFastFourInputPrimitive(tt);
  }
  if (num_inputs == 3) {
    // Exclude 3-input OR3/NOR3/AND3/NAND3 minterm popcounts (1 or 7) only when
    // classifying >=3-stack complex gates vs 2-stack AOI21/OAI21/MUX2.
    const uint8_t mask = static_cast<uint8_t>(tt.words[0] & 0xFFULL);
    const int pop = std::popcount(mask);
    return pop != 1 && pop != 7 && !isFastThreeInputTwoStack(tt);
  }
  return false;
}

bool isDuplicatePlanStructure(const DecompPlan& plan,
                              const std::vector<DecompPlan>& plans)
{
  for (const DecompPlan& prev : plans) {
    if (prev.nodes.size() != plan.nodes.size()) {
      continue;
    }
    bool same = true;
    for (size_t i = 0; i < plan.nodes.size(); ++i) {
      if (prev.nodes[i].op != plan.nodes[i].op
          || prev.nodes[i].fanins != plan.nodes[i].fanins) {
        same = false;
        break;
      }
    }
    if (same) {
      return true;
    }
  }
  return false;
}

}  // namespace rsz

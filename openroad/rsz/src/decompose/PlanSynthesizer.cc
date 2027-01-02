// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PlanSynthesizer.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

#include "BooleanFunc.hh"
#include "DecomposeContext.hh"
#include "DecomposeTypes.hh"
#include "PrimitiveCatalog.hh"
#include "sta/FuncExpr.hh"
#include "sta/Liberty.hh"

namespace rsz {

namespace {

constexpr int kMaxInputs = kDecompMaxInputs;
constexpr int kMaxRawNodes = kDecompMaxRawNodes;
constexpr float kArrivalSentinel = kDecompArrivalSentinel;

// Sentinel return codes for FuncExpr -> ExprNode arena lowering so constant
// leaves are folded algebraically without indexing arena[-1].
constexpr int kExprInvalid = -1;
constexpr int kExprConstZero = -2;
constexpr int kExprConstOne = -3;

// Asymmetric *B cells include an internal input inverter (~0.8 ps delay) on
// slot 0; account for that asymmetry during tree arrival ranking.
constexpr float kInvertedInputPinPenaltySec = 0.8e-12f;

// Primitives that combine two or three signals under one associative operator.
// "inv" cells invert the operator's result, "buf" cells do not, and "dual"
// cells take inverted operands (De Morgan). A "b" suffix marks the variants
// with one inverted input pin.
struct AssocOps
{
  PrimOp inv2;
  PrimOp buf2;
  PrimOp dual_inv2;
  PrimOp dual_buf2;
  PrimOp inv2b;
  PrimOp buf2b;
  PrimOp dual_inv2b;
  PrimOp inv3;
  PrimOp buf3;
  PrimOp dual_inv3;
  PrimOp dual_buf3;
  PrimOp inv3b;
  PrimOp dual_inv3b;
};

constexpr AssocOps kAndOps{
    .inv2 = PrimOp::kNand2,
    .buf2 = PrimOp::kAnd2,
    .dual_inv2 = PrimOp::kNor2,
    .dual_buf2 = PrimOp::kOr2,
    .inv2b = PrimOp::kNand2B,
    .buf2b = PrimOp::kAnd2B,
    .dual_inv2b = PrimOp::kNor2B,
    .inv3 = PrimOp::kNand3,
    .buf3 = PrimOp::kAnd3,
    .dual_inv3 = PrimOp::kNor3,
    .dual_buf3 = PrimOp::kOr3,
    .inv3b = PrimOp::kNand3B,
    .dual_inv3b = PrimOp::kNor3B,
};

constexpr AssocOps kOrOps{
    .inv2 = PrimOp::kNor2,
    .buf2 = PrimOp::kOr2,
    .dual_inv2 = PrimOp::kNand2,
    .dual_buf2 = PrimOp::kAnd2,
    .inv2b = PrimOp::kNor2B,
    .buf2b = PrimOp::kOr2B,
    .dual_inv2b = PrimOp::kNand2B,
    .inv3 = PrimOp::kNor3,
    .buf3 = PrimOp::kOr3,
    .dual_inv3 = PrimOp::kNand3,
    .dual_buf3 = PrimOp::kAnd3,
    .inv3b = PrimOp::kNor3B,
    .dual_inv3b = PrimOp::kNand3B,
};

// Sort plan input indices by ascending arrival, then by index.
void sortVarsByArrival(const GateEvalCtx& ctx, std::vector<int>& vars)
{
  std::ranges::sort(vars, [&](const int a, const int b) {
    if (ctx.inputs[a].max_arrival != ctx.inputs[b].max_arrival) {
      return ctx.inputs[a].max_arrival < ctx.inputs[b].max_arrival;
    }
    return a < b;
  });
}

void collectConeNodes(const int nidx,
                      const int node_base,
                      const int k,
                      const std::vector<DecompNode>& raw_nodes,
                      std::vector<int>& remap,
                      std::vector<DecompNode>& compacted)
{
  if (nidx < 0 || std::cmp_greater_equal(nidx, raw_nodes.size())
      || remap[nidx] >= 0) {
    return;
  }
  const DecompNode& src = raw_nodes[nidx];
  for (int p = 0; p < src.arity; ++p) {
    if (src.fanins[p] >= node_base) {
      collectConeNodes(
          src.fanins[p] - node_base, node_base, k, raw_nodes, remap, compacted);
    }
  }
  DecompNode mapped = src;
  for (int p = 0; p < src.arity; ++p) {
    if (src.fanins[p] >= node_base) {
      mapped.fanins[p] = k + remap[src.fanins[p] - node_base];
    }
  }
  remap[nidx] = static_cast<int>(compacted.size());
  compacted.push_back(mapped);
}

}  // namespace

PlanSynthesizer::PlanSynthesizer(const PrimitiveCatalog& catalog)
    : catalog_(catalog)
{
}

int PlanSynthesizer::emitNode4(const GateEvalCtx& ctx,
                               const PrimOp op,
                               const int f0,
                               const int f1,
                               const int f2,
                               const int f3,
                               std::vector<DecompNode>& nodes) const
{
  if (!catalog_.hasOp(ctx, op)
      || static_cast<int>(nodes.size()) >= kMaxRawNodes) {
    return -1;
  }
  const int arity = primOpArity(op);
  const std::array<int, 4> fans{f0, f1, f2, f3};
  for (int a = 0; a < arity; ++a) {
    if (fans[a] < 0) {
      return -1;
    }
    for (int b = a + 1; b < arity; ++b) {
      if (fans[a] == fans[b]) {
        return -1;
      }
    }
  }
  for (size_t i = 0; i < nodes.size(); ++i) {
    const DecompNode& existing = nodes[i];
    if (existing.op == op && existing.fanins[0] == f0
        && (arity < 2 || existing.fanins[1] == f1)
        && (arity < 3 || existing.fanins[2] == f2)
        && (arity < 4 || existing.fanins[3] == f3)) {
      return static_cast<int>(i);
    }
  }
  // The cell is chosen when PlanTimingEvaluator sizes the plan.
  DecompNode node;
  node.op = op;
  node.arity = arity;
  node.fanins = fans;
  nodes.push_back(node);
  return static_cast<int>(nodes.size()) - 1;
}

int PlanSynthesizer::emitNode(const GateEvalCtx& ctx,
                              const PrimOp op,
                              const int f0,
                              const int f1,
                              const int f2,
                              std::vector<DecompNode>& nodes) const
{
  return emitNode4(ctx, op, f0, f1, f2, -1, nodes);
}

int PlanSynthesizer::materializePolarity(SynthSignal& sig,
                                         const bool want_pos,
                                         float& out_arr,
                                         TreeSynthState& state) const
{
  const float inv_delay
      = catalog_.hasOp(state.ctx, PrimOp::kInv)
            ? catalog_.catalogCells(state.ctx, PrimOp::kInv)[0].intrinsic_delay
            : kArrivalSentinel;
  int& cur_ref = want_pos ? sig.pos_ref : sig.neg_ref;
  float& cur_arr = want_pos ? sig.pos_arr : sig.neg_arr;
  const int src_ref = want_pos ? sig.neg_ref : sig.pos_ref;
  const float src_arr = want_pos ? sig.neg_arr : sig.pos_arr;
  if (cur_ref < 0 || (src_ref >= 0 && cur_arr > src_arr + inv_delay)) {
    // Invert the opposite polarity; without a usable inverter keep cur_ref.
    const int inv_idx
        = emitNode(state.ctx, PrimOp::kInv, src_ref, -1, -1, state.nodes);
    if (inv_idx >= 0) {
      cur_ref = kMaxInputs + inv_idx;
      cur_arr = src_arr + inv_delay;
    }
  }
  if (cur_ref >= 0) {
    out_arr = cur_arr;
  }
  return cur_ref;
}

int PlanSynthesizer::pushAssocExpr(const ExprNode::Kind kind,
                                   const int lhs,
                                   const int rhs,
                                   std::vector<ExprNode>& arena)
{
  if (kind != ExprNode::Kind::kXor) {
    // Fold constant operands of AND/OR.
    if (lhs == kExprInvalid || rhs == kExprInvalid) {
      return kExprInvalid;
    }
    const bool is_and = kind == ExprNode::Kind::kAnd;
    const int dominant = is_and ? kExprConstZero : kExprConstOne;
    const int identity = is_and ? kExprConstOne : kExprConstZero;
    if (lhs == dominant || rhs == dominant) {
      return dominant;
    }
    if (lhs == identity || rhs == identity) {
      return lhs == identity ? rhs : lhs;
    }
  }
  ExprNode n;
  n.kind = kind;
  for (const int c : {lhs, rhs}) {
    if (arena[c].kind == kind) {
      n.children.insert(
          n.children.end(), arena[c].children.begin(), arena[c].children.end());
    } else {
      n.children.push_back(c);
    }
  }
  arena.push_back(std::move(n));
  return static_cast<int>(arena.size()) - 1;
}

int PlanSynthesizer::pushNegatedExpr(const int sub,
                                     std::vector<ExprNode>& arena)
{
  if (arena[sub].kind == ExprNode::Kind::kNot) {
    return arena[sub].children[0];
  }
  arena.push_back(ExprNode{
      .kind = ExprNode::Kind::kNot,
      .var_index = -1,
      .children = {sub},
  });
  return static_cast<int>(arena.size()) - 1;
}

int PlanSynthesizer::buildNormalizedExpr(const sta::FuncExpr* expr,
                                         const ExprVarBinding& vars,
                                         std::vector<ExprNode>& arena) const
{
  if (expr == nullptr) {
    return kExprInvalid;
  }
  using Op = sta::FuncExpr::Op;
  switch (expr->op()) {
    case Op::one:
      return kExprConstOne;
    case Op::zero:
      return kExprConstZero;
    case Op::port:
      return buildMappedPortNnf(
          expr->port(), /*negate=*/false, vars, nullptr, arena);
    case Op::not_: {
      const int child = buildNormalizedExpr(expr->left(), vars, arena);
      if (child < 0) {
        if (child == kExprInvalid) {
          return kExprInvalid;
        }
        return child == kExprConstZero ? kExprConstOne : kExprConstZero;
      }
      return pushNegatedExpr(child, arena);
    }
    case Op::and_:
    case Op::or_: {
      const ExprNode::Kind kind
          = expr->op() == Op::and_ ? ExprNode::Kind::kAnd : ExprNode::Kind::kOr;
      const int lhs = buildNormalizedExpr(expr->left(), vars, arena);
      const int rhs = buildNormalizedExpr(expr->right(), vars, arena);
      return pushAssocExpr(kind, lhs, rhs, arena);
    }
    case Op::xor_: {
      const int lhs = buildNormalizedExpr(expr->left(), vars, arena);
      const int rhs = buildNormalizedExpr(expr->right(), vars, arena);
      if (lhs == kExprInvalid || rhs == kExprInvalid) {
        return kExprInvalid;
      }
      if (lhs < 0 || rhs < 0) {
        if (lhs < 0 && rhs < 0) {
          return lhs != rhs ? kExprConstOne : kExprConstZero;
        }
        const int cst = lhs < 0 ? lhs : rhs;
        const int sub = lhs < 0 ? rhs : lhs;
        return cst == kExprConstZero ? sub : pushNegatedExpr(sub, arena);
      }
      return pushAssocExpr(ExprNode::Kind::kXor, lhs, rhs, arena);
    }
  }
  return kExprInvalid;
}

int PlanSynthesizer::buildMappedPortNnf(const sta::LibertyPort* port,
                                        const bool negate,
                                        const ExprVarBinding& vars,
                                        const ExprSubstSpec* subst,
                                        std::vector<ExprNode>& arena) const
{
  if (subst != nullptr && subst->port != nullptr && port == subst->port) {
    return buildMappedNnfExpr(
        subst->expr, negate, subst->binding, nullptr, arena);
  }
  int var_idx = -1;
  for (size_t i = 0; i < vars.ports->size(); ++i) {
    if ((*vars.ports)[i] == port) {
      var_idx = (*vars.var_map)[i];
      break;
    }
  }
  if (var_idx < 0) {
    return kExprInvalid;
  }
  arena.push_back(ExprNode{
      .kind = ExprNode::Kind::kVar,
      .var_index = var_idx,
      .children = {},
  });
  const int vid = static_cast<int>(arena.size()) - 1;
  return negate ? pushNegatedExpr(vid, arena) : vid;
}

int PlanSynthesizer::buildMappedNnfExpr(const sta::FuncExpr* expr,
                                        const bool negate,
                                        const ExprVarBinding& vars,
                                        const ExprSubstSpec* subst,
                                        std::vector<ExprNode>& arena) const
{
  if (expr == nullptr || vars.ports == nullptr || vars.var_map == nullptr) {
    return kExprInvalid;
  }
  using Op = sta::FuncExpr::Op;
  switch (expr->op()) {
    case Op::one:
      return negate ? kExprConstZero : kExprConstOne;
    case Op::zero:
      return negate ? kExprConstOne : kExprConstZero;
    case Op::port:
      return buildMappedPortNnf(expr->port(), negate, vars, subst, arena);
    case Op::not_:
      return buildMappedNnfExpr(expr->left(), !negate, vars, subst, arena);
    case Op::and_:
    case Op::or_: {
      const ExprNode::Kind kind = ((expr->op() == Op::and_) != negate)
                                      ? ExprNode::Kind::kAnd
                                      : ExprNode::Kind::kOr;
      const int lhs
          = buildMappedNnfExpr(expr->left(), negate, vars, subst, arena);
      const int rhs
          = buildMappedNnfExpr(expr->right(), negate, vars, subst, arena);
      return pushAssocExpr(kind, lhs, rhs, arena);
    }
    case Op::xor_: {
      const int lhs
          = buildMappedNnfExpr(expr->left(), false, vars, subst, arena);
      if (lhs < 0) {
        return lhs == kExprInvalid
                   ? kExprInvalid
                   : buildMappedNnfExpr(expr->right(),
                                        negate != (lhs == kExprConstOne),
                                        vars,
                                        subst,
                                        arena);
      }
      const int rhs
          = buildMappedNnfExpr(expr->right(), false, vars, subst, arena);
      if (rhs < 0) {
        if (rhs == kExprInvalid) {
          return kExprInvalid;
        }
        return (negate != (rhs == kExprConstOne))
                   ? buildMappedNnfExpr(expr->left(), true, vars, subst, arena)
                   : lhs;
      }
      const int xid = pushAssocExpr(ExprNode::Kind::kXor, lhs, rhs, arena);
      return negate ? pushNegatedExpr(xid, arena) : xid;
    }
  }
  return kExprInvalid;
}

void PlanSynthesizer::tryCombinePair(const PairCombineSpec& spec,
                                     const SynthSignal& s0,
                                     const SynthSignal& s1,
                                     SynthSignal& combined,
                                     TreeSynthState& state) const
{
  if (!catalog_.hasOp(state.ctx, spec.op)) {
    return;
  }
  SynthSignal c0 = s0;
  SynthSignal c1 = s1;
  float a0 = 0.0f;
  float a1 = 0.0f;
  const int r0 = materializePolarity(c0, spec.p0, a0, state);
  const int r1 = materializePolarity(c1, spec.p1, a1, state);
  if (r0 < 0 || r1 < 0 || r0 == r1) {
    return;
  }
  const bool asym = (spec.op == PrimOp::kNand2B || spec.op == PrimOp::kNor2B
                     || spec.op == PrimOp::kAnd2B || spec.op == PrimOp::kOr2B);
  int first_ref = r0;
  int second_ref = r1;
  if (!asym && a0 > a1) {
    first_ref = r1;
    second_ref = r0;
  }
  const int nidx
      = emitNode(state.ctx, spec.op, first_ref, second_ref, -1, state.nodes);
  if (nidx < 0) {
    return;
  }
  const float inv_pin_pen = asym ? kInvertedInputPinPenaltySec : 0.0f;
  const float eff_arr = std::max(a0 + inv_pin_pen, a1);
  const float est
      = eff_arr + catalog_.catalogCells(state.ctx, spec.op)[0].intrinsic_delay;
  keepEarlierSignal(spec.produces_pos, nidx, est, combined);
}

void PlanSynthesizer::keepEarlierSignal(const bool is_pos,
                                        const int node_idx,
                                        const float arrival,
                                        SynthSignal& combined)
{
  int& ref = is_pos ? combined.pos_ref : combined.neg_ref;
  float& arr = is_pos ? combined.pos_arr : combined.neg_arr;
  if (arrival < arr) {
    ref = kMaxInputs + node_idx;
    arr = arrival;
  }
}

PlanSynthesizer::SynthSignal PlanSynthesizer::combineSignalPair(
    const ExprNode::Kind kind,
    const SynthSignal& s0,
    const SynthSignal& s1,
    const bool is_root_pair,
    TreeSynthState& state) const
{
  SynthSignal combined;
  if (kind == ExprNode::Kind::kXor) {
    tryCombinePair({PrimOp::kXor2, true, true, true}, s0, s1, combined, state);
    tryCombinePair(
        {PrimOp::kXnor2, true, true, false}, s0, s1, combined, state);
    return combined;
  }
  const AssocOps& ops = kind == ExprNode::Kind::kAnd ? kAndOps : kOrOps;
  if (s0.pos_ref >= 0 || s1.pos_ref >= 0) {
    tryCombinePair({ops.inv2, true, true, false}, s0, s1, combined, state);
    tryCombinePair({ops.buf2, true, true, true}, s0, s1, combined, state);
  }
  if (s0.neg_ref >= 0 || s1.neg_ref >= 0) {
    tryCombinePair(
        {ops.dual_inv2, false, false, true}, s0, s1, combined, state);
    tryCombinePair(
        {ops.dual_buf2, false, false, false}, s0, s1, combined, state);
  }
  const auto try_mixed = [&](const SynthSignal& neg, const SynthSignal& pos) {
    if (neg.neg_ref >= 0 && pos.pos_ref >= 0) {
      tryCombinePair({ops.buf2b, false, true, true}, neg, pos, combined, state);
      tryCombinePair(
          {ops.dual_inv2b, true, false, true}, pos, neg, combined, state);
      tryCombinePair(
          {ops.inv2b, false, true, false}, neg, pos, combined, state);
    }
  };
  try_mixed(s0, s1);
  try_mixed(s1, s0);
  if (!combined.valid()) {
    tryCombinePair({ops.inv2, true, true, false}, s0, s1, combined, state);
  }
  if (is_root_pair && combined.pos_ref < 0) {
    tryCombinePair({ops.buf2, true, true, true}, s0, s1, combined, state);
  }
  return combined;
}

void PlanSynthesizer::tryCombineTriple(const TripleCombineSpec& spec,
                                       const SynthSignal& s0,
                                       const SynthSignal& s1,
                                       const SynthSignal& s2,
                                       SynthSignal& combined,
                                       TreeSynthState& state) const
{
  if (!catalog_.hasOp(state.ctx, spec.op)) {
    return;
  }
  SynthSignal c0 = s0;
  SynthSignal c1 = s1;
  SynthSignal c2 = s2;
  float a0 = 0.0f;
  float a1 = 0.0f;
  float a2 = 0.0f;
  const int r0 = materializePolarity(c0, spec.p0, a0, state);
  const int r1 = materializePolarity(c1, spec.p1, a1, state);
  const int r2 = materializePolarity(c2, spec.p2, a2, state);
  if (r0 < 0 || r1 < 0 || r2 < 0) {
    return;
  }
  const bool asym = (spec.op == PrimOp::kNand3B || spec.op == PrimOp::kNor3B);
  int f0 = r0;
  int f1 = (a1 <= a2) ? r1 : r2;
  int f2 = (a1 <= a2) ? r2 : r1;
  if (!asym) {
    std::array<std::pair<float, int>, 3> refs{
        std::pair<float, int>{a0, r0},
        std::pair<float, int>{a1, r1},
        std::pair<float, int>{a2, r2},
    };
    std::ranges::sort(
        refs,
        [](const std::pair<float, int>& lhs, const std::pair<float, int>& rhs) {
          return lhs.first != rhs.first ? (lhs.first < rhs.first)
                                        : (lhs.second < rhs.second);
        });
    f0 = refs[0].second;
    f1 = refs[1].second;
    f2 = refs[2].second;
  }
  const int nidx = emitNode(state.ctx, spec.op, f0, f1, f2, state.nodes);
  if (nidx < 0) {
    return;
  }
  const float inv_pen = asym ? kInvertedInputPinPenaltySec : 0.0f;
  const float eff_arr = std::max({a0 + inv_pen, a1, a2});
  const float est
      = eff_arr + catalog_.catalogCells(state.ctx, spec.op)[0].intrinsic_delay;
  keepEarlierSignal(spec.produces_pos, nidx, est, combined);
}

void PlanSynthesizer::tryCombineMixedTriple(const ExprNode::Kind kind,
                                            const SynthSignal& s0,
                                            const SynthSignal& s1,
                                            const SynthSignal& s2,
                                            SynthSignal& combined,
                                            TreeSynthState& state) const
{
  const AssocOps& ops = kind == ExprNode::Kind::kAnd ? kAndOps : kOrOps;
  const std::array<const SynthSignal*, 3> sigs{&s0, &s1, &s2};
  for (int i = 0; i < 3; ++i) {
    const SynthSignal& sa = *sigs[i];
    const SynthSignal& sb = *sigs[(i + 1) % 3];
    const SynthSignal& sc = *sigs[(i + 2) % 3];
    if (sa.neg_ref >= 0 && sb.pos_ref >= 0 && sc.pos_ref >= 0) {
      tryCombineTriple(
          {ops.inv3b, false, true, true, false}, sa, sb, sc, combined, state);
    }
    if (sa.pos_ref >= 0 && sb.neg_ref >= 0 && sc.neg_ref >= 0) {
      tryCombineTriple({ops.dual_inv3b, true, false, false, true},
                       sa,
                       sb,
                       sc,
                       combined,
                       state);
    }
  }
}

PlanSynthesizer::SynthSignal PlanSynthesizer::combineSignalTriple(
    const ExprNode::Kind kind,
    const SynthSignal& s0,
    const SynthSignal& s1,
    const SynthSignal& s2,
    const bool is_root_triple,
    TreeSynthState& state) const
{
  if (kind == ExprNode::Kind::kXor) {
    const SynthSignal p01 = combineSignalPair(kind, s0, s1, false, state);
    if (!p01.valid()) {
      return {};
    }
    return combineSignalPair(kind, p01, s2, is_root_triple, state);
  }

  SynthSignal combined;
  tryCombineMixedTriple(kind, s0, s1, s2, combined, state);
  const AssocOps& ops = kind == ExprNode::Kind::kAnd ? kAndOps : kOrOps;
  if (s0.pos_ref >= 0 && s1.pos_ref >= 0 && s2.pos_ref >= 0) {
    tryCombineTriple(
        {ops.inv3, true, true, true, false}, s0, s1, s2, combined, state);
    tryCombineTriple(
        {ops.buf3, true, true, true, true}, s0, s1, s2, combined, state);
  }
  if (s0.neg_ref >= 0 && s1.neg_ref >= 0 && s2.neg_ref >= 0) {
    tryCombineTriple({ops.dual_inv3, false, false, false, true},
                     s0,
                     s1,
                     s2,
                     combined,
                     state);
    tryCombineTriple({ops.dual_buf3, false, false, false, false},
                     s0,
                     s1,
                     s2,
                     combined,
                     state);
  }
  if (!combined.valid()) {
    tryCombineTriple(
        {ops.inv3, true, true, true, false}, s0, s1, s2, combined, state);
  }
  if (is_root_triple && combined.pos_ref < 0) {
    tryCombineTriple(
        {ops.buf3, true, true, true, true}, s0, s1, s2, combined, state);
  }
  return combined;
}

bool PlanSynthesizer::prepareFourItemTripleStep(const ExprNode::Kind kind,
                                                const bool want_pos,
                                                std::vector<SynthSignal>& items,
                                                TreeSynthState& state) const
{
  if (items.size() != 4) {
    return true;
  }
  std::vector<int> pos_idx;
  std::vector<int> neg_idx;
  for (int i = 0; i < 4; ++i) {
    if (items[i].pos_ref >= 0 && items[i].neg_ref < 0) {
      pos_idx.push_back(i);
    } else if (items[i].neg_ref >= 0 && items[i].pos_ref < 0) {
      neg_idx.push_back(i);
    }
  }
  if (pos_idx.size() == 3) {
    const int odd_i = 6 - pos_idx[0] - pos_idx[1] - pos_idx[2];
    if (odd_i < 3 && items[odd_i].neg_ref >= 0) {
      const SynthSignal odd = items[odd_i];
      items.erase(items.begin() + odd_i);
      items.push_back(odd);
    }
    return true;
  }
  if (neg_idx.size() == 3) {
    const int odd_i = 6 - neg_idx[0] - neg_idx[1] - neg_idx[2];
    if (odd_i < 3 && items[odd_i].pos_ref >= 0) {
      const SynthSignal odd = items[odd_i];
      items.erase(items.begin() + odd_i);
      items.push_back(odd);
    }
    return true;
  }
  if (pos_idx.size() == 2 && neg_idx.size() == 2) {
    const std::vector<int>& pair_idx = want_pos ? pos_idx : neg_idx;
    const std::vector<int>& keep_idx = want_pos ? neg_idx : pos_idx;
    const SynthSignal paired = combineSignalPair(
        kind, items[pair_idx[0]], items[pair_idx[1]], false, state);
    if (!paired.valid()) {
      return false;
    }
    items = {items[keep_idx[0]], items[keep_idx[1]], paired};
  }
  return true;
}

void PlanSynthesizer::foldOppositePolarityLiterals(
    const ExprNode::Kind kind,
    std::vector<SynthSignal>& items,
    TreeSynthState& state) const
{
  if (kind == ExprNode::Kind::kXor || items.size() < 4U) {
    return;
  }
  std::vector<SynthSignal> opp;
  std::vector<SynthSignal> keep;
  for (const SynthSignal& s : items) {
    if (s.neg_ref >= 0 && s.pos_ref < 0) {
      opp.push_back(s);
    } else {
      keep.push_back(s);
    }
  }
  if (opp.size() < 2U || keep.empty()) {
    return;
  }
  std::ranges::sort(opp, [](const SynthSignal& a, const SynthSignal& b) {
    return a.neg_arr != b.neg_arr ? (a.neg_arr < b.neg_arr)
                                  : (a.neg_ref < b.neg_ref);
  });
  size_t idx = 0U;
  while (idx < opp.size()) {
    const size_t rem = opp.size() - idx;
    if (rem == 3U) {
      const SynthSignal t = combineSignalTriple(
          kind, opp[idx], opp[idx + 1U], opp[idx + 2U], false, state);
      if (!t.valid()) {
        return;
      }
      keep.push_back(t);
      idx += 3U;
    } else if (rem >= 2U) {
      const SynthSignal p
          = combineSignalPair(kind, opp[idx], opp[idx + 1U], false, state);
      if (!p.valid()) {
        return;
      }
      keep.push_back(p);
      idx += 2U;
    } else {
      keep.push_back(opp[idx]);
      ++idx;
    }
  }
  items = std::move(keep);
}

void PlanSynthesizer::sortSignalsByArrival(std::vector<SynthSignal>& items)
{
  std::ranges::sort(items, [](const SynthSignal& a, const SynthSignal& b) {
    const float ma = std::min(a.pos_arr, a.neg_arr);
    const float mb = std::min(b.pos_arr, b.neg_arr);
    return ma != mb ? (ma < mb)
                    : (std::max(a.pos_ref, a.neg_ref)
                       < std::max(b.pos_ref, b.neg_ref));
  });
}

bool PlanSynthesizer::combineAssociativeTriples(const ExprNode::Kind kind,
                                                const bool want_pos,
                                                std::vector<SynthSignal>& items,
                                                SynthSignal& direct_out,
                                                TreeSynthState& state) const
{
  foldOppositePolarityLiterals(kind, items, state);
  while (items.size() >= 3) {
    sortSignalsByArrival(items);
    if (items.size() == 4U && kind == ExprNode::Kind::kAnd && !want_pos
        && catalog_.hasOp(state.ctx, PrimOp::kNand4) && items[0].pos_ref >= 0
        && items[1].pos_ref >= 0 && items[2].pos_ref >= 0
        && items[3].pos_ref >= 0) {
      const int q = emitNode4(state.ctx,
                              PrimOp::kNand4,
                              items[0].pos_ref,
                              items[1].pos_ref,
                              items[2].pos_ref,
                              items[3].pos_ref,
                              state.nodes);
      if (q >= 0) {
        direct_out = SynthSignal{
            .neg_ref = kMaxInputs + q,
            .neg_arr = std::max({
                           items[0].pos_arr,
                           items[1].pos_arr,
                           items[2].pos_arr,
                           items[3].pos_arr,
                       })
                       + catalog_.catalogCells(state.ctx, PrimOp::kNand4)[0]
                             .intrinsic_delay,
        };
        return true;
      }
    }
    if (!prepareFourItemTripleStep(kind, want_pos, items, state)) {
      return false;
    }
    if (items.size() == 6) {
      const SynthSignal t0 = combineSignalTriple(
          kind, items[0], items[1], items[2], false, state);
      const SynthSignal t1 = combineSignalTriple(
          kind, items[3], items[4], items[5], false, state);
      if (!t0.valid() || !t1.valid()) {
        return false;
      }
      items = {t0, t1};
      return true;
    }
    const SynthSignal s0 = items[0];
    const SynthSignal s1 = items[1];
    const SynthSignal s2 = items[2];
    items.erase(items.begin(), items.begin() + 3);
    const SynthSignal t
        = combineSignalTriple(kind, s0, s1, s2, items.empty(), state);
    if (!t.valid()) {
      return false;
    }
    items.push_back(t);
  }
  return true;
}

PlanSynthesizer::SynthSignal PlanSynthesizer::combineAssociative(
    const ExprNode::Kind kind,
    std::vector<SynthSignal>& items,
    const TreeMode mode,
    const bool want_pos,
    TreeSynthState& state) const
{
  if (mode == TreeMode::kUseTriples && kind != ExprNode::Kind::kXor
      && items.size() >= 3) {
    SynthSignal direct_out;
    if (!combineAssociativeTriples(kind, want_pos, items, direct_out, state)) {
      return {};
    }
    if (direct_out.valid()) {
      return direct_out;
    }
  } else if (mode == TreeMode::kBalancedPairs && items.size() >= 4) {
    while (items.size() > 1) {
      sortSignalsByArrival(items);
      std::vector<SynthSignal> next_level;
      next_level.reserve((items.size() + 1) / 2);
      const bool root_lvl = (items.size() == 2);
      for (size_t i = 0; i + 1 < items.size(); i += 2) {
        const SynthSignal c
            = combineSignalPair(kind, items[i], items[i + 1], root_lvl, state);
        if (!c.valid()) {
          return {};
        }
        next_level.push_back(c);
      }
      if ((items.size() & 1U) != 0U) {
        next_level.push_back(items.back());
      }
      items = std::move(next_level);
    }
    return items.empty() ? SynthSignal{} : items[0];
  }

  while (items.size() > 1) {
    sortSignalsByArrival(items);
    const SynthSignal s0 = items[0];
    const SynthSignal s1 = items[1];
    items.erase(items.begin(), items.begin() + 2);
    const SynthSignal combined
        = combineSignalPair(kind, s0, s1, items.empty(), state);
    if (!combined.valid()) {
      return {};
    }
    items.push_back(combined);
  }
  return items.empty() ? SynthSignal{} : items[0];
}

PlanSynthesizer::SynthSignal PlanSynthesizer::synthesizeExprTree(
    const int expr_idx,
    const std::vector<ExprNode>& arena,
    const TreeMode mode,
    const bool want_pos,
    TreeSynthState& state) const
{
  if (expr_idx < 0 || std::cmp_greater_equal(expr_idx, arena.size())) {
    return {};
  }
  const ExprNode& expr = arena[expr_idx];
  if (expr.kind == ExprNode::Kind::kVar) {
    SynthSignal sig;
    sig.pos_ref = expr.var_index;
    sig.pos_arr = state.ctx.inputs[expr.var_index].max_arrival;
    return sig;
  }
  if (expr.kind == ExprNode::Kind::kNot) {
    SynthSignal child
        = synthesizeExprTree(expr.children[0], arena, mode, !want_pos, state);
    std::swap(child.pos_ref, child.neg_ref);
    std::swap(child.pos_arr, child.neg_arr);
    return child;
  }
  std::vector<SynthSignal> child_sigs;
  child_sigs.reserve(expr.children.size());
  for (const int c : expr.children) {
    const SynthSignal cs
        = synthesizeExprTree(c, arena, mode, /*want_pos=*/true, state);
    if (!cs.valid()) {
      return {};
    }
    child_sigs.push_back(cs);
  }
  return combineAssociative(expr.kind, child_sigs, mode, want_pos, state);
}

void PlanSynthesizer::finalizeCandidatePlan(
    const GateEvalCtx& ctx,
    const std::vector<DecompNode>& raw_nodes,
    const int out_idx,
    const int node_base,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  if (out_idx < 0 || std::cmp_greater_equal(out_idx, raw_nodes.size())) {
    return;
  }

  DecompPlan plan;
  std::vector<int> remap(raw_nodes.size(), -1);
  collectConeNodes(out_idx, node_base, k, raw_nodes, remap, plan.nodes);
  const size_t min_nodes
      = (ctx.sink_inst != nullptr || !ctx.legal_one_node_cells.empty()) ? 1U
                                                                        : 2U;
  // Cap compacted replacement DAGs at 5 primitive cells so area, local wiring,
  // and placement displacement remain bounded per move.
  constexpr int kMaxCompactPlanNodes = 5;
  if (plan.nodes.size() < min_nodes
      || static_cast<int>(plan.nodes.size()) > kMaxCompactPlanNodes) {
    return;
  }
  if (plan.nodes.size() == 1U && ctx.sink_inst == nullptr) {
    const std::vector<PrimCellEntry>& entries
        = catalog_.catalogCells(ctx, plan.nodes[0].op);
    const bool has_legal_cell
        = std::ranges::any_of(entries, [&](const PrimCellEntry& e) {
            return e.cell != nullptr && ctx.isLegalOneNodeCell(e.cell);
          });
    if (!has_legal_cell) {
      return;
    }
  }
  const int max_depth_allowed
      = (ctx.skew_safe && !ctx.has_propagated_clk) ? 2 : 3;
  if (maxPlanDepth(plan, k) > max_depth_allowed) {
    return;
  }
  if (isDuplicatePlanStructure(plan, plans)
      || simulatePlan(plan, k) != ctx.orig_tt
      || hasRedundantPlanPin(plan, k, ctx.orig_tt)) {
    return;
  }

  plan.orig_inst = ctx.inst;
  plan.sink_inst = ctx.sink_inst;
  plan.orig_inst_name = ctx.orig_inst_name;
  plan.sink_inst_name = ctx.sink_inst_name;
  plan.input_bindings.reserve(k);
  for (const PinTimingCtx& input : ctx.inputs) {
    plan.input_bindings.push_back(input.binding);
  }
  plan.orig_out_port = ctx.orig_out_port;
  plan.sink_out_port = ctx.sink_out_port;
  plans.push_back(std::move(plan));
}

void PlanSynthesizer::generateTreeCandidates(
    const sta::FuncExpr* func,
    const GateEvalCtx& ctx,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<const sta::LibertyPort*> in_ports(k);
  std::vector<int> id_map(k);
  for (int i = 0; i < k; ++i) {
    in_ports[i] = ctx.inputs[i].port;
    id_map[i] = i;
  }
  const ExprVarBinding single_vars{.ports = &in_ports, .var_map = &id_map};
  const ExprVarBinding g2_vars{
      .ports = &ctx.g2_in_ports,
      .var_map = &ctx.g2_var_map,
  };
  const ExprSubstSpec subst{
      .port = ctx.sink_mid_in_port,
      .expr = func,
      .binding
      = ExprVarBinding{.ports = &ctx.g1_in_ports, .var_map = &ctx.g1_var_map},
  };
  for (const int form : {0, 1, 2}) {
    if (ctx.sink_inst != nullptr && form == 0) {
      continue;
    }
    std::vector<ExprNode> arena;
    int root = kExprInvalid;
    if (form == 0) {
      root = buildNormalizedExpr(func, single_vars, arena);
    } else if (ctx.sink_inst == nullptr) {
      root = buildMappedNnfExpr(func, form == 2, single_vars, nullptr, arena);
    } else {
      root = buildMappedNnfExpr(
          ctx.sink_out_port->function(), form == 2, g2_vars, &subst, arena);
    }
    if (root < 0) {
      continue;
    }
    if (form == 2) {
      arena.push_back(ExprNode{
          .kind = ExprNode::Kind::kNot,
          .var_index = -1,
          .children = {root},
      });
      root = static_cast<int>(arena.size()) - 1;
    }
    for (const TreeMode mode : {
             TreeMode::kSkewPairs,
             TreeMode::kBalancedPairs,
             TreeMode::kUseTriples,
         }) {
      if (mode != TreeMode::kSkewPairs && k < 4) {
        continue;
      }
      TreeSynthState state{.ctx = ctx, .nodes = {}};
      const SynthSignal root_sig
          = synthesizeExprTree(root, arena, mode, /*want_pos=*/true, state);
      finalizeCandidatePlan(
          ctx, state.nodes, root_sig.pos_ref - kMaxInputs, kMaxInputs, plans);
      const int inv_idx
          = emitNode(ctx, PrimOp::kInv, root_sig.neg_ref, -1, -1, state.nodes);
      finalizeCandidatePlan(ctx, state.nodes, inv_idx, kMaxInputs, plans);
    }
  }
}

int PlanSynthesizer::lookupDirectQuadPrimitive(
    const TruthTable256& target_tt,
    const std::vector<int>& deps,
    const GateEvalCtx& ctx,
    std::vector<DecompNode>& nodes) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const std::array<TruthTable256, 4> t{
      ttVar(deps[0], k),
      ttVar(deps[1], k),
      ttVar(deps[2], k),
      ttVar(deps[3], k),
  };
  const TruthTable256 all_and = ttAnd(ttAnd(t[0], t[1]), ttAnd(t[2], t[3]));
  if (catalog_.hasOp(ctx, PrimOp::kNand4) && ttNot(all_and, k) == target_tt) {
    const int idx = emitNode4(
        ctx, PrimOp::kNand4, deps[0], deps[1], deps[2], deps[3], nodes);
    return idx >= 0 ? (k + idx) : -1;
  }
  if (catalog_.hasOp(ctx, PrimOp::kAnd4) && all_and == target_tt) {
    const int idx = emitNode4(
        ctx, PrimOp::kAnd4, deps[0], deps[1], deps[2], deps[3], nodes);
    return idx >= 0 ? (k + idx) : -1;
  }
  constexpr std::array<std::array<int, 3>, 3> kParts{
      std::array<int, 3>{0, 1, 2},
      std::array<int, 3>{0, 2, 1},
      std::array<int, 3>{1, 2, 0},
  };
  for (const std::array<int, 3>& part : kParts) {
    const int a = part[0];
    const int b = part[1];
    const int c = part[2];
    if (catalog_.hasOp(ctx, PrimOp::kAoi22)) {
      const TruthTable256 aoi
          = ttNot(ttOr(ttAnd(t[a], t[b]), ttAnd(t[c], t[3])), k);
      if (aoi == target_tt) {
        const int idx = emitNode4(
            ctx, PrimOp::kAoi22, deps[a], deps[b], deps[c], deps[3], nodes);
        return idx >= 0 ? (k + idx) : -1;
      }
    }
    if (catalog_.hasOp(ctx, PrimOp::kOai22)) {
      const TruthTable256 oai
          = ttNot(ttAnd(ttOr(t[a], t[b]), ttOr(t[c], t[3])), k);
      if (oai == target_tt) {
        const int idx = emitNode4(
            ctx, PrimOp::kOai22, deps[a], deps[b], deps[c], deps[3], nodes);
        return idx >= 0 ? (k + idx) : -1;
      }
    }
  }
  return -1;
}

int PlanSynthesizer::emitMatchingPermutation(
    const PrimOp op,
    const TruthTable256& target_tt,
    const std::vector<int>& vars,
    const GateEvalCtx& ctx,
    std::vector<DecompNode>& nodes) const
{
  const int m = static_cast<int>(vars.size());
  if (primOpArity(op) != m || !catalog_.hasOp(ctx, op)) {
    return -1;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 zero_tt;
  std::vector<int> order(m);
  std::iota(order.begin(), order.end(), 0);
  do {
    const int v0 = vars[order[0]];
    const int v1 = m >= 2 ? vars[order[1]] : -1;
    const int v2 = m >= 3 ? vars[order[2]] : -1;
    const TruthTable256 s0 = ttVar(v0, k);
    const TruthTable256 s1 = m >= 2 ? ttVar(v1, k) : zero_tt;
    const TruthTable256 s2 = m >= 3 ? ttVar(v2, k) : zero_tt;
    if (ttApplyOp(op, s0, s1, s2, zero_tt, k) == target_tt) {
      return emitNode(ctx, op, v0, v1, v2, nodes);
    }
  } while (std::ranges::next_permutation(order).found);
  return -1;
}

int PlanSynthesizer::lookupDirectPrimitive(const TruthTable256& target_tt,
                                           const std::vector<int>& deps,
                                           const GateEvalCtx& ctx,
                                           std::vector<DecompNode>& nodes) const
{
  if (deps.size() == 4) {
    return lookupDirectQuadPrimitive(target_tt, deps, ctx, nodes);
  }
  const int k = static_cast<int>(ctx.inputs.size());
  for (size_t op_i = 0; op_i < static_cast<size_t>(PrimOp::kCount); ++op_i) {
    const int idx = emitMatchingPermutation(
        static_cast<PrimOp>(op_i), target_tt, deps, ctx, nodes);
    if (idx >= 0) {
      return k + idx;
    }
  }
  return -1;
}

void PlanSynthesizer::emitAllDirectPrimitives(
    const GateEvalCtx& ctx,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  if (k < 2 || k > 4) {
    return;
  }
  std::vector<int> all_vars(k);
  std::iota(all_vars.begin(), all_vars.end(), 0);
  if (k == 4) {
    std::vector<DecompNode> direct_nodes;
    const int d_ref
        = lookupDirectQuadPrimitive(ctx.orig_tt, all_vars, ctx, direct_nodes);
    finalizeCandidatePlan(ctx, direct_nodes, d_ref - k, k, plans);
    return;
  }
  for (size_t op_i = 0; op_i < static_cast<size_t>(PrimOp::kCount); ++op_i) {
    std::vector<DecompNode> direct_nodes;
    const int idx = emitMatchingPermutation(
        static_cast<PrimOp>(op_i), ctx.orig_tt, all_vars, ctx, direct_nodes);
    finalizeCandidatePlan(ctx, direct_nodes, idx, k, plans);
  }
}

void PlanSynthesizer::collectCandidatePlans(
    const GateEvalCtx& ctx,
    std::vector<DecompPlan>& candidates) const
{
  const sta::FuncExpr* func
      = ctx.orig_out_port != nullptr ? ctx.orig_out_port->function() : nullptr;
  if (func == nullptr) {
    return;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  if (k == 2 && ctx.sink_inst == nullptr) {
    const uint8_t mask2 = static_cast<uint8_t>(ctx.orig_tt.words[0] & 0xFULL);
    const bool is_xor2 = (mask2 == 0x6U || mask2 == 0x9U);
    if (!is_xor2) {
      // Non-XOR 2-input drive-starved cells remap directly to full-drive 1-gate
      // primitives rather than expanding into multi-stage 2-gate chains.
      emitAllDirectPrimitives(ctx, candidates);
      if (!candidates.empty()) {
        return;
      }
    }
  }
  generateTreeCandidates(func, ctx, candidates);
  generateDisjointBiDecompCandidates(ctx, candidates);
  generateCofactorCandidates(ctx, candidates);
}

int PlanSynthesizer::chooseBestSplitVar(const TruthTable256& target_tt,
                                        const std::vector<int>& deps,
                                        const GateEvalCtx& ctx) const
{
  if (deps.size() <= 3) {
    return deps.back();
  }
  const int k = static_cast<int>(ctx.inputs.size());
  int best_v = deps.back();
  int best_sum = std::numeric_limits<int>::max();
  int best_max = std::numeric_limits<int>::max();
  float best_arr = -kArrivalSentinel;

  for (const int v : deps) {
    const TruthTable256 f0 = ttCofactor(target_tt, v, false, k);
    const TruthTable256 f1 = ttCofactor(target_tt, v, true, k);
    int c0 = 0;
    int c1 = 0;
    for (const int u : deps) {
      if (u == v) {
        continue;
      }
      if (ttDependsOnVar(f0, u, k)) {
        ++c0;
      }
      if (ttDependsOnVar(f1, u, k)) {
        ++c1;
      }
    }
    const int sum = c0 + c1;
    const int mx = std::max(c0, c1);
    const float arr = ctx.inputs[v].max_arrival;
    if (sum < best_sum || (sum == best_sum && mx < best_max)
        || (sum == best_sum && mx == best_max && arr > best_arr)) {
      best_v = v;
      best_sum = sum;
      best_max = mx;
      best_arr = arr;
    }
  }
  return best_v;
}

int PlanSynthesizer::findFastDontCareWitness(
    const TruthTable256& must_one,
    const TruthTable256& allowed,
    const std::vector<int>& early_vars,
    const GateEvalCtx& ctx,
    std::vector<DecompNode>& nodes) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  for (const int v : early_vars) {
    const TruthTable256 tv = ttVar(v, k);
    if (ttIsSubset(must_one, tv) && ttIsSubset(tv, allowed)) {
      return v;
    }
  }
  if (catalog_.hasOp(ctx, PrimOp::kInv)) {
    for (const int v : early_vars) {
      const TruthTable256 ntv = ttNot(ttVar(v, k), k);
      if (ttIsSubset(must_one, ntv) && ttIsSubset(ntv, allowed)) {
        const int inv = emitNode(ctx, PrimOp::kInv, v, -1, -1, nodes);
        if (inv >= 0) {
          return k + inv;
        }
      }
    }
  }
  const int m = static_cast<int>(early_vars.size());
  for (int i = 0; i < m; ++i) {
    const int u = early_vars[i];
    const TruthTable256 tu = ttVar(u, k);
    for (int j = i + 1; j < m; ++j) {
      const int v = early_vars[j];
      const TruthTable256 tv = ttVar(v, k);
      const std::array<std::pair<PrimOp, TruthTable256>, 4> cands{
          std::pair<PrimOp, TruthTable256>{PrimOp::kNand2,
                                           ttNot(ttAnd(tu, tv), k)},
          std::pair<PrimOp, TruthTable256>{PrimOp::kNor2,
                                           ttNot(ttOr(tu, tv), k)},
          std::pair<PrimOp, TruthTable256>{PrimOp::kAnd2, ttAnd(tu, tv)},
          std::pair<PrimOp, TruthTable256>{PrimOp::kOr2, ttOr(tu, tv)},
      };
      for (const auto& [op, cand_tt] : cands) {
        if (catalog_.hasOp(ctx, op) && ttIsSubset(must_one, cand_tt)
            && ttIsSubset(cand_tt, allowed)) {
          const int idx = emitNode(ctx, op, u, v, -1, nodes);
          if (idx >= 0) {
            return k + idx;
          }
        }
      }
    }
  }
  return -1;
}

int PlanSynthesizer::findDontCareSignal(const TruthTable256& must_one,
                                        const TruthTable256& allowed,
                                        const std::vector<int>& early_vars,
                                        const GateEvalCtx& ctx,
                                        std::vector<DecompNode>& nodes) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<int> asc_vars = early_vars;
  sortVarsByArrival(ctx, asc_vars);

  // Check zero-gate and single-stage 1/2-input witnesses before narrowing.
  const int direct_w
      = findFastDontCareWitness(must_one, allowed, asc_vars, ctx, nodes);
  if (direct_w >= 0) {
    return direct_w;
  }

  TruthTable256 low = must_one;
  TruthTable256 high = allowed;
  for (int idx = static_cast<int>(asc_vars.size()) - 1; idx >= 0; --idx) {
    const int v = asc_vars[idx];
    const TruthTable256 next_low
        = ttOr(ttCofactor(low, v, false, k), ttCofactor(low, v, true, k));
    const TruthTable256 next_high
        = ttAnd(ttCofactor(high, v, false, k), ttCofactor(high, v, true, k));
    if (ttIsSubset(next_low, next_high)) {
      low = next_low;
      high = next_high;
    }
  }
  const int narrowed_w
      = findFastDontCareWitness(low, high, asc_vars, ctx, nodes);
  if (narrowed_w >= 0) {
    return narrowed_w;
  }
  return synthesizeTruthTable(low, asc_vars, ctx, nodes);
}

int PlanSynthesizer::trySynthesizeDisjointPair(
    const TruthTable256& target_tt,
    const std::vector<int>& deps,
    const GateEvalCtx& ctx,
    std::vector<DecompNode>& nodes) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 one = ttOne(k);

  for (int i = static_cast<int>(deps.size()) - 1; i >= 1; --i) {
    const int v = deps[i];
    const TruthTable256 fv0 = ttCofactor(target_tt, v, false, k);
    const TruthTable256 fv1 = ttCofactor(target_tt, v, true, k);
    for (int j = i - 1; j >= 0; --j) {
      const int u = deps[j];
      const TruthTable256 t00 = ttCofactor(fv0, u, false, k);
      const TruthTable256 t01 = ttCofactor(fv1, u, false, k);
      const TruthTable256 t10 = ttCofactor(fv0, u, true, k);
      const TruthTable256 t11 = ttCofactor(fv1, u, true, k);

      PrimOp pair_op = PrimOp::kCount;
      if (t01 == t10 && t10 == t11 && !(t00 == t11)
          && catalog_.hasOp(ctx, PrimOp::kNor2)) {
        pair_op = PrimOp::kNor2;
      } else if (t00 == t01 && t01 == t10 && !(t11 == t00)
                 && catalog_.hasOp(ctx, PrimOp::kNand2)) {
        pair_op = PrimOp::kNand2;
      }
      if (pair_op == PrimOp::kCount) {
        continue;
      }

      std::vector<int> rem_vars;
      rem_vars.reserve(deps.size() - 2);
      for (const int w : deps) {
        if (w != u && w != v) {
          rem_vars.push_back(w);
        }
      }

      PrimOp top_op = PrimOp::kCount;
      TruthTable256 sub_tt;
      if (t11 == one && catalog_.hasOp(ctx, PrimOp::kNand2)) {
        top_op = PrimOp::kNand2;
        sub_tt = ttNot(t00, k);
      } else if (ttIsZero(t00) && catalog_.hasOp(ctx, PrimOp::kNor2)) {
        top_op = PrimOp::kNor2;
        sub_tt = ttNot(t11, k);
      } else if (ttIsZero(t11) && catalog_.hasOp(ctx, PrimOp::kAnd2)) {
        top_op = PrimOp::kAnd2;
        sub_tt = t00;
      } else if (t00 == one && catalog_.hasOp(ctx, PrimOp::kOr2)) {
        top_op = PrimOp::kOr2;
        sub_tt = t11;
      }
      if (top_op == PrimOp::kCount) {
        continue;
      }

      const size_t saved_sz = nodes.size();
      const int p = emitNode(ctx, pair_op, u, v, -1, nodes);
      const int r_sub
          = p >= 0 ? synthesizeTruthTable(sub_tt, rem_vars, ctx, nodes) : -1;
      const int top
          = r_sub >= 0 ? emitNode(ctx, top_op, r_sub, k + p, -1, nodes) : -1;
      if (top >= 0) {
        return k + top;
      }
      nodes.resize(saved_sz);
    }
  }
  return -1;
}

int PlanSynthesizer::synthesizeTruthTable(const TruthTable256& target_tt,
                                          const std::vector<int>& active_vars,
                                          const GateEvalCtx& ctx,
                                          std::vector<DecompNode>& nodes) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<int> deps;
  for (const int v : active_vars) {
    if (ttDependsOnVar(target_tt, v, k)) {
      deps.push_back(v);
    }
  }
  if (deps.empty()) {
    return -1;
  }
  sortVarsByArrival(ctx, deps);

  if (deps.size() == 1) {
    const int v = deps[0];
    if (target_tt == ttVar(v, k)) {
      return v;
    }
    if (target_tt == ttNot(ttVar(v, k), k)
        && catalog_.hasOp(ctx, PrimOp::kInv)) {
      const int idx = emitNode(ctx, PrimOp::kInv, v, -1, -1, nodes);
      return idx >= 0 ? (k + idx) : -1;
    }
    return -1;
  }
  if (deps.size() <= 4) {
    const int direct = lookupDirectPrimitive(target_tt, deps, ctx, nodes);
    if (direct >= 0) {
      return direct;
    }
  }
  if (static_cast<int>(nodes.size()) >= kMaxRawNodes - 2) {
    return -1;
  }
  if (deps.size() >= 4) {
    const int disj = trySynthesizeDisjointPair(target_tt, deps, ctx, nodes);
    if (disj >= 0) {
      return disj;
    }
  }

  const int split_v = chooseBestSplitVar(target_tt, deps, ctx);
  std::vector<int> sub_vars;
  sub_vars.reserve(deps.size() - 1);
  for (const int v : deps) {
    if (v != split_v) {
      sub_vars.push_back(v);
    }
  }
  const TruthTable256 f0 = ttCofactor(target_tt, split_v, false, k);
  const TruthTable256 f1 = ttCofactor(target_tt, split_v, true, k);
  return synthesizeSplitCofactors(split_v, sub_vars, f0, f1, ctx, nodes);
}

int PlanSynthesizer::synthesizeDegenerateSplitCofactors(
    const int split_v,
    const std::vector<int>& sub_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const GateEvalCtx& ctx,
    std::vector<DecompNode>& nodes) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 one = ttOne(k);
  const bool zero_f0 = ttIsZero(f0);
  const bool zero_f1 = ttIsZero(f1);
  const bool one_f0 = f0 == one;
  const bool one_f1 = f1 == one;
  if (!zero_f0 && !zero_f1 && !one_f0 && !one_f1) {
    return -1;
  }
  const TruthTable256 nf0 = ttNot(f0, k);
  const TruthTable256 nf1 = ttNot(f1, k);
  const size_t saved_sz = nodes.size();
  int out_ref = -1;
  // Merge split_v with one synthesized sub-function in a two-input gate,
  // rolling nodes back on failure. split_first puts split_v on input 0, the
  // inverted pin of the *2B cells.
  const auto try_split = [&](const PrimOp op,
                             const TruthTable256& sub_tt,
                             const bool split_first,
                             const bool append_inv) {
    if (!catalog_.hasOp(ctx, op)
        || (append_inv && !catalog_.hasOp(ctx, PrimOp::kInv))) {
      return false;
    }
    const int r_sub = synthesizeTruthTable(sub_tt, sub_vars, ctx, nodes);
    const int in0 = split_first ? split_v : r_sub;
    const int in1 = split_first ? r_sub : split_v;
    int idx = emitNode(ctx, op, in0, in1, -1, nodes);
    if (append_inv && idx >= 0) {
      idx = emitNode(ctx, PrimOp::kInv, k + idx, -1, -1, nodes);
    }
    if (idx < 0) {
      nodes.resize(saved_sz);
      return false;
    }
    out_ref = k + idx;
    return true;
  };

  // The first form that synthesizes wins. NAND2 or NOR2 plus an inverter
  // stands in for an AND2 or OR2 the catalog lacks.
  const bool found = (zero_f1 && try_split(PrimOp::kNor2, nf0, false, false))
                     || (one_f0 && try_split(PrimOp::kNand2, nf1, false, false))
                     || (zero_f0 && try_split(PrimOp::kAnd2, f1, false, false))
                     || (zero_f0 && try_split(PrimOp::kNor2B, nf1, true, false))
                     || (one_f1 && try_split(PrimOp::kOr2, f0, false, false))
                     || (one_f1 && try_split(PrimOp::kNand2B, nf0, true, false))
                     || (zero_f0 && !catalog_.hasOp(ctx, PrimOp::kAnd2)
                         && try_split(PrimOp::kNand2, f1, false, true))
                     || (one_f1 && !catalog_.hasOp(ctx, PrimOp::kOr2)
                         && try_split(PrimOp::kNor2, f0, false, true));
  return found ? out_ref : -1;
}

int PlanSynthesizer::synthesizeSplitCofactors(
    const int split_v,
    const std::vector<int>& sub_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const GateEvalCtx& ctx,
    std::vector<DecompNode>& nodes) const
{
  const int deg_res = synthesizeDegenerateSplitCofactors(
      split_v, sub_vars, f0, f1, ctx, nodes);
  if (deg_res >= 0) {
    return deg_res;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  const size_t saved_sz = nodes.size();
  if (ttIsSubset(f1, f0) && catalog_.hasOp(ctx, PrimOp::kAoi21)) {
    const int r_q = findDontCareSignal(
        ttAnd(f0, ttNot(f1, k)), ttNot(f1, k), sub_vars, ctx, nodes);
    const int r_nf0 = synthesizeTruthTable(ttNot(f0, k), sub_vars, ctx, nodes);
    const int idx = emitNode(ctx, PrimOp::kAoi21, r_q, split_v, r_nf0, nodes);
    if (idx >= 0) {
      return k + idx;
    }
    nodes.resize(saved_sz);
  }
  if (ttIsSubset(f0, f1) && catalog_.hasOp(ctx, PrimOp::kNand2)) {
    const int r_q
        = findDontCareSignal(ttAnd(f1, ttNot(f0, k)), f1, sub_vars, ctx, nodes);
    const int r_nf0 = synthesizeTruthTable(ttNot(f0, k), sub_vars, ctx, nodes);
    const int u = emitNode(ctx, PrimOp::kNand2, r_q, split_v, -1, nodes);
    const int idx
        = u >= 0 ? emitNode(ctx, PrimOp::kNand2, r_nf0, k + u, -1, nodes) : -1;
    if (idx >= 0) {
      return k + idx;
    }
    nodes.resize(saved_sz);
  }
  if (catalog_.hasOp(ctx, PrimOp::kMuxi2)) {
    const int r_nf0 = synthesizeTruthTable(ttNot(f0, k), sub_vars, ctx, nodes);
    const int r_nf1 = synthesizeTruthTable(ttNot(f1, k), sub_vars, ctx, nodes);
    const int idx = emitNode(ctx, PrimOp::kMuxi2, r_nf0, r_nf1, split_v, nodes);
    if (idx >= 0) {
      return k + idx;
    }
    nodes.resize(saved_sz);
  }
  if (catalog_.hasOp(ctx, PrimOp::kMux2)) {
    const int r_f0 = synthesizeTruthTable(f0, sub_vars, ctx, nodes);
    const int r_f1 = synthesizeTruthTable(f1, sub_vars, ctx, nodes);
    const int idx = emitNode(ctx, PrimOp::kMux2, r_f0, r_f1, split_v, nodes);
    if (idx >= 0) {
      return k + idx;
    }
    nodes.resize(saved_sz);
  }
  return -1;
}

void PlanSynthesizer::tryEmitCofactorBinary(
    const GateEvalCtx& ctx,
    const PrimOp top_op,
    const bool crit_first,
    const int crit_ref,
    const TruthTable256& sub_tt,
    const std::vector<int>& early_vars,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans,
    const bool append_inv) const
{
  if (!catalog_.hasOp(ctx, top_op)
      || (append_inv && !catalog_.hasOp(ctx, PrimOp::kInv))) {
    return;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<DecompNode> nodes = base_nodes;
  const int r_sub = synthesizeTruthTable(sub_tt, early_vars, ctx, nodes);
  const int f0 = crit_first ? crit_ref : r_sub;
  const int f1 = crit_first ? r_sub : crit_ref;
  int top = emitNode(ctx, top_op, f0, f1, -1, nodes);
  if (append_inv && top >= 0) {
    top = emitNode(ctx, PrimOp::kInv, k + top, -1, -1, nodes);
  }
  finalizeCandidatePlan(ctx, nodes, top, k, plans);
}

void PlanSynthesizer::tryEmitDontCarePair(
    const GateEvalCtx& ctx,
    const PrimOp inner_op,
    const PrimOp outer_op,
    const bool append_inv,
    const int crit_ref,
    const TruthTable256& must_one,
    const TruthTable256& allowed,
    const TruthTable256& rest_tt,
    const std::vector<int>& early_vars,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  if (!catalog_.hasOp(ctx, inner_op) || !catalog_.hasOp(ctx, outer_op)
      || (append_inv && !catalog_.hasOp(ctx, PrimOp::kInv))) {
    return;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<DecompNode> nodes = base_nodes;
  const int r_gate
      = findDontCareSignal(must_one, allowed, early_vars, ctx, nodes);
  const int r_rest = synthesizeTruthTable(rest_tt, early_vars, ctx, nodes);
  const int inner = emitNode(ctx, inner_op, r_gate, crit_ref, -1, nodes);
  int top
      = inner >= 0 ? emitNode(ctx, outer_op, r_rest, k + inner, -1, nodes) : -1;
  if (append_inv && top >= 0) {
    top = emitNode(ctx, PrimOp::kInv, k + top, -1, -1, nodes);
  }
  finalizeCandidatePlan(ctx, nodes, top, k, plans);
}

void PlanSynthesizer::tryEmitDegenerateTriple(
    const GateEvalCtx& ctx,
    const int crit_ref,
    const std::vector<int>& early_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  if (early_vars.size() != 2) {
    return;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  const int u = ctx.inputs[early_vars[0]].max_arrival
                        <= ctx.inputs[early_vars[1]].max_arrival
                    ? early_vars[0]
                    : early_vars[1];
  const int v = (u == early_vars[0]) ? early_vars[1] : early_vars[0];
  const TruthTable256 tu = ttVar(u, k);
  const TruthTable256 tv = ttVar(v, k);
  const TruthTable256 one = ttOne(k);
  PrimOp top_op = PrimOp::kCount;
  int a0 = u;
  int a1 = v;
  int a2 = crit_ref;

  if (ttIsZero(f1)) {
    if (f0 == ttNot(ttOr(tu, tv), k)) {
      top_op = PrimOp::kNor3;
    } else if (f0 == ttNot(ttAnd(tu, tv), k)) {
      top_op = PrimOp::kAoi21;
    } else if (f0 == ttAnd(tu, ttNot(tv, k))) {
      top_op = PrimOp::kNor3B;
    } else if (f0 == ttAnd(ttNot(tu, k), tv)) {
      top_op = PrimOp::kNor3B;
      a0 = v;
      a1 = u;
    }
  } else if (f0 == one) {
    if (f1 == ttNot(ttAnd(tu, tv), k)) {
      top_op = PrimOp::kNand3;
    } else if (f1 == ttNot(ttOr(tu, tv), k)) {
      top_op = PrimOp::kOai21;
    } else if (f1 == ttOr(tu, ttNot(tv, k))) {
      top_op = PrimOp::kNand3B;
    } else if (f1 == ttOr(ttNot(tu, k), tv)) {
      top_op = PrimOp::kNand3B;
      a0 = v;
      a1 = u;
    }
  } else if (ttIsZero(f0)) {
    if (f1 == ttAnd(tu, tv)) {
      top_op = PrimOp::kAnd3;
    } else if (f1 == ttNot(ttOr(tu, tv), k)) {
      top_op = PrimOp::kNor3B;
      a0 = crit_ref;
      a1 = u;
      a2 = v;
    }
  } else if (f1 == one) {
    if (f0 == ttOr(tu, tv)) {
      top_op = PrimOp::kOr3;
    } else if (f0 == ttNot(ttAnd(tu, tv), k)) {
      top_op = PrimOp::kNand3B;
      a0 = crit_ref;
      a1 = u;
      a2 = v;
    }
  }
  if (top_op != PrimOp::kCount && catalog_.hasOp(ctx, top_op)) {
    std::vector<DecompNode> nodes = base_nodes;
    const int top = emitNode(ctx, top_op, a0, a1, a2, nodes);
    finalizeCandidatePlan(ctx, nodes, top, k, plans);
  }
}

void PlanSynthesizer::emitSplitEarlyTripleVar(
    const GateEvalCtx& ctx,
    const int crit_ref,
    const int u,
    const std::vector<int>& rem_vars,
    const TruthTable256& h,
    const bool zero_f1,
    const bool one_f0,
    const bool zero_f0,
    const bool one_f1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 tu = ttVar(u, k);
  const auto emit_triple = [&](const PrimOp op, const TruthTable256& sub_tt) {
    if (op == PrimOp::kCount || !catalog_.hasOp(ctx, op)) {
      return;
    }
    std::vector<DecompNode> nodes = base_nodes;
    const int r_sub = synthesizeTruthTable(sub_tt, rem_vars, ctx, nodes);
    const int top = emitNode(ctx, op, r_sub, u, crit_ref, nodes);
    finalizeCandidatePlan(ctx, nodes, top, k, plans);
  };

  const TruthTable256 h_u1 = ttCofactor(h, u, true, k);
  if (ttIsSubset(h, tu) && h == ttAnd(tu, h_u1)) {
    PrimOp op = PrimOp::kCount;
    if (one_f0) {
      op = PrimOp::kNand3;
    } else if (zero_f1) {
      op = PrimOp::kAoi21;
    } else if (zero_f0) {
      op = PrimOp::kAnd3;
    }
    emit_triple(op, h_u1);
    if (one_f0) {
      emit_triple(PrimOp::kNand3B, ttNot(h_u1, k));
    }
  }

  const TruthTable256 h_u0 = ttCofactor(h, u, false, k);
  if (ttIsSubset(tu, h) && h == ttOr(tu, h_u0)) {
    PrimOp op = PrimOp::kCount;
    if (one_f1) {
      op = PrimOp::kOr3;
    } else if (zero_f1) {
      op = PrimOp::kNor3;
    } else if (one_f0) {
      op = PrimOp::kOai21;
    }
    emit_triple(op, h_u0);
    if (zero_f1) {
      emit_triple(PrimOp::kNor3B, ttNot(h_u0, k));
    }
  }
}

void PlanSynthesizer::tryEmitSplitEarlyTriple(
    const GateEvalCtx& ctx,
    const int crit_ref,
    const std::vector<int>& early_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  const size_t m = early_vars.size();
  if (m < 3U || m > 4U) {
    return;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 one = ttOne(k);
  const bool zero_f1 = ttIsZero(f1);
  const bool one_f0 = (f0 == one);
  const bool zero_f0 = ttIsZero(f0);
  const bool one_f1 = (f1 == one);
  if (!zero_f1 && !one_f0 && !zero_f0 && !one_f1) {
    return;
  }
  TruthTable256 h = f0;
  if (zero_f1) {
    h = ttNot(f0, k);
  } else if (one_f0) {
    h = ttNot(f1, k);
  } else if (zero_f0) {
    h = f1;
  }

  for (size_t idx = 0; idx < m; ++idx) {
    std::vector<int> rem_vars;
    rem_vars.reserve(m - 1U);
    for (size_t j = 0; j < m; ++j) {
      if (j != idx) {
        rem_vars.push_back(early_vars[j]);
      }
    }
    emitSplitEarlyTripleVar(ctx,
                            crit_ref,
                            early_vars[idx],
                            rem_vars,
                            h,
                            zero_f1,
                            one_f0,
                            zero_f0,
                            one_f1,
                            base_nodes,
                            plans);
  }
}

void PlanSynthesizer::addDegenerateCofactorPlans(
    const GateEvalCtx& ctx,
    const int crit_ref,
    const std::vector<int>& early_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 one = ttOne(k);
  tryEmitDegenerateTriple(ctx, crit_ref, early_vars, f0, f1, base_nodes, plans);
  tryEmitSplitEarlyTriple(ctx, crit_ref, early_vars, f0, f1, base_nodes, plans);

  const auto emit_bin = [&](const PrimOp op,
                            const bool crit_first,
                            const TruthTable256& sub_tt,
                            const bool append_inv = false) {
    tryEmitCofactorBinary(ctx,
                          op,
                          crit_first,
                          crit_ref,
                          sub_tt,
                          early_vars,
                          base_nodes,
                          plans,
                          append_inv);
  };
  if (ttIsZero(f1)) {
    emit_bin(PrimOp::kNor2, false, ttNot(f0, k));
    emit_bin(PrimOp::kNor2B, false, f0);
    emit_bin(PrimOp::kAnd2B, true, f0);
  }
  if (f0 == one) {
    emit_bin(PrimOp::kNand2, false, ttNot(f1, k));
    emit_bin(PrimOp::kNand2B, false, f1);
    emit_bin(PrimOp::kOr2B, true, f1);
  }
  if (ttIsZero(f0)) {
    if (!catalog_.hasOp(ctx, PrimOp::kAnd2)) {
      emit_bin(PrimOp::kNand2, false, f1, /*append_inv=*/true);
    }
    emit_bin(PrimOp::kNor2B, true, ttNot(f1, k));
    emit_bin(PrimOp::kAnd2B, false, ttNot(f1, k));
    emit_bin(PrimOp::kAnd2, false, f1);
  }
  if (f1 == one) {
    if (!catalog_.hasOp(ctx, PrimOp::kOr2)) {
      emit_bin(PrimOp::kNor2, false, f0, /*append_inv=*/true);
    }
    emit_bin(PrimOp::kNand2B, true, ttNot(f0, k));
    emit_bin(PrimOp::kOr2B, false, ttNot(f0, k));
    emit_bin(PrimOp::kOr2, false, f0);
  }
}

void PlanSynthesizer::addNegativeUnateCofactorPlans(
    const GateEvalCtx& ctx,
    const int crit_ref,
    const std::vector<int>& early_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 nf0 = ttNot(f0, k);
  const TruthTable256 nf1 = ttNot(f1, k);
  const bool has_aoi21 = catalog_.hasOp(ctx, PrimOp::kAoi21);
  const bool has_oai21 = catalog_.hasOp(ctx, PrimOp::kOai21);
  if (has_aoi21) {
    std::vector<DecompNode> nodes = base_nodes;
    const int r_q
        = findDontCareSignal(ttAnd(f0, nf1), nf1, early_vars, ctx, nodes);
    const int r_nf0 = synthesizeTruthTable(nf0, early_vars, ctx, nodes);
    const int top = emitNode(ctx, PrimOp::kAoi21, r_q, crit_ref, r_nf0, nodes);
    finalizeCandidatePlan(ctx, nodes, top, k, plans);
  }
  if (has_oai21) {
    std::vector<DecompNode> nodes = base_nodes;
    const int r_r
        = findDontCareSignal(nf0, ttOr(nf0, f1), early_vars, ctx, nodes);
    const int r_nf1 = synthesizeTruthTable(nf1, early_vars, ctx, nodes);
    const int top = emitNode(ctx, PrimOp::kOai21, r_r, crit_ref, r_nf1, nodes);
    finalizeCandidatePlan(ctx, nodes, top, k, plans);
  }
  if (!has_aoi21) {
    tryEmitDontCarePair(ctx,
                        PrimOp::kNand2,
                        PrimOp::kNand2,
                        /*append_inv=*/true,
                        crit_ref,
                        ttAnd(f0, nf1),
                        nf1,
                        f0,
                        early_vars,
                        base_nodes,
                        plans);
  }
  if (!has_oai21) {
    tryEmitDontCarePair(ctx,
                        PrimOp::kNor2,
                        PrimOp::kNor2,
                        /*append_inv=*/true,
                        crit_ref,
                        nf0,
                        ttOr(nf0, f1),
                        f1,
                        early_vars,
                        base_nodes,
                        plans);
  }
}

void PlanSynthesizer::addPositiveUnateCofactorPlans(
    const GateEvalCtx& ctx,
    const int crit_ref,
    const std::vector<int>& early_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 nf0 = ttNot(f0, k);
  const TruthTable256 nf1 = ttNot(f1, k);
  // The *2B outer gate inverts its first input, so it takes the complement.
  const auto emit_pair = [&](const PrimOp inner_op,
                             const PrimOp outer_op,
                             const TruthTable256& must_one,
                             const TruthTable256& allowed,
                             const TruthTable256& rest_tt) {
    tryEmitDontCarePair(ctx,
                        inner_op,
                        outer_op,
                        /*append_inv=*/false,
                        crit_ref,
                        must_one,
                        allowed,
                        rest_tt,
                        early_vars,
                        base_nodes,
                        plans);
  };
  const TruthTable256 nand_must_one = ttAnd(f1, nf0);
  emit_pair(PrimOp::kNand2, PrimOp::kNand2, nand_must_one, f1, nf0);
  emit_pair(PrimOp::kNand2, PrimOp::kNand2B, nand_must_one, f1, f0);
  const TruthTable256 nor_allowed = ttOr(f0, nf1);
  emit_pair(PrimOp::kNor2, PrimOp::kNor2, f0, nor_allowed, nf1);
  emit_pair(PrimOp::kNor2, PrimOp::kNor2B, f0, nor_allowed, f1);
}

void PlanSynthesizer::addUnateCofactorPlans(
    const GateEvalCtx& ctx,
    const int crit_ref,
    const std::vector<int>& early_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const TruthTable256 one = ttOne(k);
  if (ttIsSubset(f1, f0) && !ttIsZero(f1) && f0 != one) {
    addNegativeUnateCofactorPlans(
        ctx, crit_ref, early_vars, f0, f1, base_nodes, plans);
  }
  if (ttIsSubset(f0, f1) && !ttIsZero(f0) && f1 != one) {
    addPositiveUnateCofactorPlans(
        ctx, crit_ref, early_vars, f0, f1, base_nodes, plans);
  }
}

void PlanSynthesizer::addBinateCofactorPlans(
    const GateEvalCtx& ctx,
    const int crit_ref,
    const std::vector<int>& early_vars,
    const TruthTable256& f0,
    const TruthTable256& f1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  if (ttIsSubset(f1, f0) || ttIsSubset(f0, f1)) {
    return;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  if (f1 == ttNot(f0, k)) {
    // Here f1 is the complement of f0.
    tryEmitCofactorBinary(ctx,
                          PrimOp::kXor2,
                          /*crit_first=*/false,
                          crit_ref,
                          f0,
                          early_vars,
                          base_nodes,
                          plans);
    tryEmitCofactorBinary(ctx,
                          PrimOp::kXnor2,
                          /*crit_first=*/false,
                          crit_ref,
                          f1,
                          early_vars,
                          base_nodes,
                          plans);
  }
  if (catalog_.hasOp(ctx, PrimOp::kMuxi2)) {
    std::vector<DecompNode> nodes = base_nodes;
    const int r_nf0
        = synthesizeTruthTable(ttNot(f0, k), early_vars, ctx, nodes);
    const int r_nf1
        = synthesizeTruthTable(ttNot(f1, k), early_vars, ctx, nodes);
    const int top
        = emitNode(ctx, PrimOp::kMuxi2, r_nf0, r_nf1, crit_ref, nodes);
    finalizeCandidatePlan(ctx, nodes, top, k, plans);
  }
  if (catalog_.hasOp(ctx, PrimOp::kMux2)) {
    std::vector<DecompNode> nodes = base_nodes;
    const int r_f0 = synthesizeTruthTable(f0, early_vars, ctx, nodes);
    const int r_f1 = synthesizeTruthTable(f1, early_vars, ctx, nodes);
    const int top = emitNode(ctx, PrimOp::kMux2, r_f0, r_f1, crit_ref, nodes);
    finalizeCandidatePlan(ctx, nodes, top, k, plans);
  }
}

void PlanSynthesizer::generateCofactorForInput(
    const GateEvalCtx& ctx,
    const int crit_var,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<int> early_vars;
  early_vars.reserve(k - 1);
  for (int i = 0; i < k; ++i) {
    if (i != crit_var) {
      early_vars.push_back(i);
    }
  }
  const TruthTable256 f0 = ttCofactor(ctx.orig_tt, crit_var, false, k);
  const TruthTable256 f1 = ttCofactor(ctx.orig_tt, crit_var, true, k);
  const std::vector<DecompNode> empty_base;
  addDegenerateCofactorPlans(
      ctx, crit_var, early_vars, f0, f1, empty_base, plans);
  addUnateCofactorPlans(ctx, crit_var, early_vars, f0, f1, empty_base, plans);
  addBinateCofactorPlans(ctx, crit_var, early_vars, f0, f1, empty_base, plans);
}

void PlanSynthesizer::tryEmitPairQuadPlans(
    const GateEvalCtx& ctx,
    const int p_ref,
    const std::vector<int>& early_vars,
    const TruthTable256& gp0,
    const TruthTable256& gp1,
    const std::vector<DecompNode>& base_nodes,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  if (early_vars.size() == 3) {
    for (const PrimOp op : {PrimOp::kNand4, PrimOp::kAnd4}) {
      if (catalog_.hasOp(ctx, op)) {
        std::vector<DecompNode> nodes = base_nodes;
        const int top = emitNode4(
            ctx, op, early_vars[0], early_vars[1], early_vars[2], p_ref, nodes);
        finalizeCandidatePlan(ctx, nodes, top, k, plans);
      }
    }
    for (int ci = 0; ci < 3; ++ci) {
      const int wc = early_vars[ci];
      const int wa = early_vars[(ci + 1) % 3];
      const int wb = early_vars[(ci + 2) % 3];
      for (const PrimOp op : {PrimOp::kAoi22, PrimOp::kOai22}) {
        if (catalog_.hasOp(ctx, op)) {
          std::vector<DecompNode> nodes = base_nodes;
          const int top = emitNode4(ctx, op, wa, wb, wc, p_ref, nodes);
          finalizeCandidatePlan(ctx, nodes, top, k, plans);
        }
      }
    }
    return;
  }
  if (early_vars.size() != 4) {
    return;
  }
  for (int ci = 0; ci < 4; ++ci) {
    const int wc = early_vars[ci];
    const TruthTable256 twc = ttVar(wc, k);
    const bool aoi_cand = catalog_.hasOp(ctx, PrimOp::kAoi22)
                          && catalog_.hasOp(ctx, PrimOp::kAnd2)
                          && gp1 == ttAnd(ttNot(twc, k), gp0);
    const bool oai_cand = catalog_.hasOp(ctx, PrimOp::kOai22)
                          && catalog_.hasOp(ctx, PrimOp::kOr2)
                          && gp0 == ttOr(ttNot(twc, k), gp1);
    if (!aoi_cand && !oai_cand) {
      continue;
    }
    std::array<int, 3> rem{0, 0, 0};
    int r_cnt = 0;
    for (int idx = 0; idx < 4; ++idx) {
      if (idx != ci) {
        rem[r_cnt++] = early_vars[idx];
      }
    }
    for (int di = 0; di < 3; ++di) {
      const int wd = rem[di];
      const int wa = rem[(di + 1) % 3];
      const int wb = rem[(di + 2) % 3];
      if (aoi_cand) {
        std::vector<DecompNode> nodes = base_nodes;
        const int q = emitNode(ctx, PrimOp::kAnd2, wa, wb, -1, nodes);
        const int top
            = q >= 0
                  ? emitNode4(ctx, PrimOp::kAoi22, k + q, wd, wc, p_ref, nodes)
                  : -1;
        finalizeCandidatePlan(ctx, nodes, top, k, plans);
      }
      if (oai_cand) {
        std::vector<DecompNode> nodes = base_nodes;
        const int q = emitNode(ctx, PrimOp::kOr2, wa, wb, -1, nodes);
        const int top
            = q >= 0
                  ? emitNode4(ctx, PrimOp::kOai22, k + q, wd, wc, p_ref, nodes)
                  : -1;
        finalizeCandidatePlan(ctx, nodes, top, k, plans);
      }
    }
  }
}

void PlanSynthesizer::generatePairCofactorForInputs(
    const GateEvalCtx& ctx,
    const int u_var,
    const int v_var,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<int> early_vars;
  early_vars.reserve(k - 2);
  for (int i = 0; i < k; ++i) {
    if (i != u_var && i != v_var) {
      early_vars.push_back(i);
    }
  }
  const TruthTable256 fu0 = ttCofactor(ctx.orig_tt, u_var, false, k);
  const TruthTable256 fu1 = ttCofactor(ctx.orig_tt, u_var, true, k);
  const TruthTable256 f00 = ttCofactor(fu0, v_var, false, k);
  const TruthTable256 f01 = ttCofactor(fu0, v_var, true, k);
  const TruthTable256 f10 = ttCofactor(fu1, v_var, false, k);
  const TruthTable256 f11 = ttCofactor(fu1, v_var, true, k);

  // Combine u and v in one op gate, then cofactor on its output: gp0 and gp1
  // are the remaining function for a 0 and a 1 there.
  const auto emit_pair = [&](const PrimOp op,
                             const int p0,
                             const int p1,
                             const TruthTable256& gp0,
                             const TruthTable256& gp1) {
    std::vector<DecompNode> base_nodes;
    const int p_idx = emitNode(ctx, op, p0, p1, -1, base_nodes);
    if (p_idx < 0) {
      return;
    }
    const int p_ref = k + p_idx;
    tryEmitPairQuadPlans(ctx, p_ref, early_vars, gp0, gp1, base_nodes, plans);
    addDegenerateCofactorPlans(
        ctx, p_ref, early_vars, gp0, gp1, base_nodes, plans);
    addUnateCofactorPlans(ctx, p_ref, early_vars, gp0, gp1, base_nodes, plans);
    addBinateCofactorPlans(ctx, p_ref, early_vars, gp0, gp1, base_nodes, plans);
  };
  if (f01 == f10 && f10 == f11 && !(f00 == f11)) {
    emit_pair(PrimOp::kNor2, v_var, u_var, f11, f00);
    emit_pair(PrimOp::kOr2, v_var, u_var, f00, f11);
  } else if (f00 == f01 && f01 == f10 && !(f11 == f00)) {
    emit_pair(PrimOp::kNand2, v_var, u_var, f11, f00);
    emit_pair(PrimOp::kAnd2, v_var, u_var, f00, f11);
  } else if (f00 == f10 && f10 == f11 && !(f01 == f00)) {
    emit_pair(PrimOp::kNor2B, v_var, u_var, f00, f01);
    emit_pair(PrimOp::kNand2B, u_var, v_var, f01, f00);
  } else if (f00 == f01 && f01 == f11 && !(f10 == f00)) {
    emit_pair(PrimOp::kNor2B, u_var, v_var, f00, f10);
    emit_pair(PrimOp::kNand2B, v_var, u_var, f10, f00);
  }
}

void PlanSynthesizer::generateCofactorCandidates(
    const GateEvalCtx& ctx,
    std::vector<DecompPlan>& plans) const
{
  // Near-critical arrival window (~25 ps, ~1 FO4 stage) within which inputs
  // behind the single latest pin are also Shannon-cofactored directly.
  constexpr float kNearCritCofactorWindowSec = 25.0e-12f;
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<int> all_vars(k);
  std::iota(all_vars.begin(), all_vars.end(), 0);
  if ((ctx.sink_inst != nullptr || !ctx.legal_one_node_cells.empty())
      && k <= 4) {
    emitAllDirectPrimitives(ctx, plans);
  }

  std::vector<int> order = all_vars;
  std::ranges::sort(order, [&](const int a, const int b) {
    if (ctx.inputs[a].pin_out_arrival != ctx.inputs[b].pin_out_arrival) {
      return ctx.inputs[a].pin_out_arrival > ctx.inputs[b].pin_out_arrival;
    }
    return a < b;
  });
  const float worst_out = ctx.inputs[order[0]].pin_out_arrival;
  const int max_try = ctx.skew_safe ? k : std::min(k, 4);
  uint32_t tried_mask = 0U;
  for (int idx = 0; idx < max_try; ++idx) {
    if (idx == 0 || ctx.skew_safe
        || worst_out - ctx.inputs[order[idx]].pin_out_arrival
               <= kNearCritCofactorWindowSec) {
      generateCofactorForInput(ctx, order[idx], plans);
      tried_mask |= (1U << static_cast<uint32_t>(order[idx]));
    }
  }
  for (int v = 0; v < k; ++v) {
    if (((tried_mask >> static_cast<uint32_t>(v)) & 1U) != 0U) {
      continue;
    }
    const TruthTable256 f0 = ttCofactor(ctx.orig_tt, v, false, k);
    const TruthTable256 f1 = ttCofactor(ctx.orig_tt, v, true, k);
    if (!ttIsSubset(f1, f0) && !ttIsSubset(f0, f1)) {
      generateCofactorForInput(ctx, v, plans);
      tried_mask |= (1U << static_cast<uint32_t>(v));
    }
  }
  if (k >= 4) {
    const int best_split = chooseBestSplitVar(ctx.orig_tt, all_vars, ctx);
    if (best_split >= 0
        && ((tried_mask >> static_cast<uint32_t>(best_split)) & 1U) == 0U) {
      generateCofactorForInput(ctx, best_split, plans);
    }
    for (int i = 0; i < k; ++i) {
      for (int j = i + 1; j < k; ++j) {
        generatePairCofactorForInputs(ctx, order[i], order[j], plans);
      }
    }
  }
}

void PlanSynthesizer::emitBiDecompRootPair(const GateEvalCtx& ctx,
                                           const PrimOp top_op,
                                           const TruthTable256& lhs_sub_tt,
                                           const std::vector<int>& lhs_vars,
                                           const TruthTable256& rhs_sub_tt,
                                           const std::vector<int>& rhs_vars,
                                           std::vector<DecompPlan>& plans) const
{
  if (!catalog_.hasOp(ctx, top_op)) {
    return;
  }
  const int k = static_cast<int>(ctx.inputs.size());
  std::vector<DecompNode> nodes;
  const int rg = synthesizeTruthTable(lhs_sub_tt, lhs_vars, ctx, nodes);
  const int rh
      = rg >= 0 ? synthesizeTruthTable(rhs_sub_tt, rhs_vars, ctx, nodes) : -1;
  const int top = emitNode(ctx, top_op, rg, rh, -1, nodes);
  finalizeCandidatePlan(ctx, nodes, top, k, plans);
}

void PlanSynthesizer::tryEmitBiDecompPartition(
    const GateEvalCtx& ctx,
    const std::vector<int>& vars_a,
    const std::vector<int>& vars_b,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  const int m_a = static_cast<int>(vars_a.size());
  const int m_b = static_cast<int>(vars_b.size());
  if (m_a < 2 || m_a > 6 || m_b < 2 || m_b > 4) {
    return;
  }
  const int rows = static_cast<int>(1U << static_cast<uint32_t>(k));
  const int rows_b = static_cast<int>(1U << static_cast<uint32_t>(m_b));
  const uint64_t ones_a = validWordMask(m_a, 0);
  std::array<uint8_t, 256> row_a{};
  std::array<uint8_t, 256> row_b{};
  std::array<uint64_t, 16> cols{};
  for (int r = 0; r < rows; ++r) {
    row_a[r] = static_cast<uint8_t>(projectRowMask(r, vars_a));
    row_b[r] = static_cast<uint8_t>(projectRowMask(r, vars_b));
    if (ttGetBit(ctx.orig_tt, r)) {
      cols[row_b[r]] |= (uint64_t{1} << static_cast<uint32_t>(row_a[r]));
    }
  }
  uint64_t g_col = 0ULL;
  uint64_t other_col = 0ULL;
  bool found_g = false;
  bool has_other = false;
  for (int b = 0; b < rows_b; ++b) {
    if (!found_g && cols[b] != 0ULL && cols[b] != ones_a) {
      g_col = cols[b];
      found_g = true;
    }
  }
  for (int b = 0; found_g && b < rows_b; ++b) {
    if (cols[b] != g_col) {
      if (has_other && cols[b] != other_col) {
        return;
      }
      other_col = cols[b];
      has_other = true;
    }
  }
  if (!found_g || !has_other) {
    return;
  }
  TruthTable256 g_tt;
  TruthTable256 p_tt;
  for (int r = 0; r < rows; ++r) {
    ttSetBit(g_tt, r, ((g_col >> row_a[r]) & 1ULL) != 0ULL);
    ttSetBit(p_tt, r, cols[row_b[r]] == g_col);
  }
  const TruthTable256 ng_tt = ttNot(g_tt, k);
  const TruthTable256 q_tt = ttNot(p_tt, k);
  auto emit_pair = [&](const PrimOp op,
                       const TruthTable256& lhs,
                       const std::vector<int>& lv,
                       const TruthTable256& rhs,
                       const std::vector<int>& rv) {
    emitBiDecompRootPair(ctx, op, lhs, lv, rhs, rv, plans);
  };
  if (other_col == 0ULL) {
    emit_pair(PrimOp::kAnd2, g_tt, vars_a, p_tt, vars_b);
    emit_pair(PrimOp::kNor2, ng_tt, vars_a, q_tt, vars_b);
    emit_pair(PrimOp::kAnd2B, ng_tt, vars_a, p_tt, vars_b);
    emit_pair(PrimOp::kAnd2B, q_tt, vars_b, g_tt, vars_a);
    emit_pair(PrimOp::kNor2B, g_tt, vars_a, q_tt, vars_b);
    emit_pair(PrimOp::kNor2B, p_tt, vars_b, ng_tt, vars_a);
  } else if (other_col == ones_a) {
    emit_pair(PrimOp::kOr2, g_tt, vars_a, q_tt, vars_b);
    emit_pair(PrimOp::kNand2, ng_tt, vars_a, p_tt, vars_b);
    emit_pair(PrimOp::kOr2B, ng_tt, vars_a, q_tt, vars_b);
    emit_pair(PrimOp::kOr2B, p_tt, vars_b, g_tt, vars_a);
    emit_pair(PrimOp::kNand2B, g_tt, vars_a, p_tt, vars_b);
    emit_pair(PrimOp::kNand2B, q_tt, vars_b, ng_tt, vars_a);
  } else if (other_col == ((~g_col) & ones_a)) {
    emit_pair(PrimOp::kXor2, g_tt, vars_a, q_tt, vars_b);
    emit_pair(PrimOp::kXor2, ng_tt, vars_a, p_tt, vars_b);
    emit_pair(PrimOp::kXnor2, g_tt, vars_a, p_tt, vars_b);
    emit_pair(PrimOp::kXnor2, ng_tt, vars_a, q_tt, vars_b);
  }
}

void PlanSynthesizer::generateDisjointBiDecompCandidates(
    const GateEvalCtx& ctx,
    std::vector<DecompPlan>& plans) const
{
  const int k = static_cast<int>(ctx.inputs.size());
  if (k < 4 || k > kMaxInputs) {
    return;
  }
  const int max_mb = std::min(4, k / 2);
  const uint32_t limit = uint32_t{1} << static_cast<uint32_t>(k);
  for (uint32_t mask_b = 3U; mask_b < limit; ++mask_b) {
    const int m_b = std::popcount(mask_b);
    if (m_b < 2 || m_b > max_mb || (2 * m_b == k && (mask_b & 1U) == 0U)) {
      continue;
    }
    std::vector<int> vars_a;
    std::vector<int> vars_b;
    vars_a.reserve(k - m_b);
    vars_b.reserve(m_b);
    for (int i = 0; i < k; ++i) {
      if (((mask_b >> static_cast<uint32_t>(i)) & 1U) != 0U) {
        vars_b.push_back(i);
      } else {
        vars_a.push_back(i);
      }
    }
    tryEmitBiDecompPartition(ctx, vars_a, vars_b, plans);
  }
}

}  // namespace rsz

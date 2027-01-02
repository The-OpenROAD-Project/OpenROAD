// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <vector>

#include "DecomposeContext.hh"
#include "DecomposeTypes.hh"

namespace sta {
class FuncExpr;
class LibertyPort;
}  // namespace sta

namespace rsz {

class PrimitiveCatalog;

// Stateless, worker-thread-safe candidate DAG synthesizer.
// Generates candidate primitive DAGs from a gate's Boolean function using
// normalized expression trees, disjoint bi-decomposition, single-input and
// pair cofactors, and direct primitive matching.
class PlanSynthesizer
{
 public:
  explicit PlanSynthesizer(const PrimitiveCatalog& catalog);

  void collectCandidatePlans(const GateEvalCtx& ctx,
                             std::vector<DecompPlan>& candidates) const;

 private:
  // Maps the ports of a gate to plan input variables.
  struct ExprVarBinding
  {
    const std::vector<const sta::LibertyPort*>* ports{nullptr};
    const std::vector<int>* var_map{nullptr};
  };

  // Substitutes a function for one input port (the sink's victim input).
  struct ExprSubstSpec
  {
    const sta::LibertyPort* port{nullptr};
    const sta::FuncExpr* expr{nullptr};
    ExprVarBinding binding;
  };

  struct ExprNode
  {
    enum class Kind : uint8_t
    {
      kVar,
      kNot,
      kAnd,
      kOr,
      kXor,
    };
    Kind kind{Kind::kVar};
    int var_index{-1};
    std::vector<int> children;
  };

  enum class TreeMode : uint8_t
  {
    kSkewPairs = 0,
    kBalancedPairs,
    kUseTriples,
  };

  // A signal in tree synthesis in both polarities. A reference below
  // kDecompMaxInputs is a plan input; kDecompMaxInputs + i is node i; -1 none.
  struct SynthSignal
  {
    int pos_ref{-1};
    float pos_arr{1.0e30f};
    int neg_ref{-1};
    float neg_arr{1.0e30f};

    // The signal exists in at least one polarity.
    bool valid() const { return pos_ref >= 0 || neg_ref >= 0; }
  };

  struct TreeSynthState
  {
    const GateEvalCtx& ctx;
    std::vector<DecompNode> nodes;
  };

  struct PairCombineSpec
  {
    constexpr PairCombineSpec(PrimOp op_in,
                              bool p0_in,
                              bool p1_in,
                              bool produces_pos_in)
        : op(op_in), p0(p0_in), p1(p1_in), produces_pos(produces_pos_in)
    {
    }

    PrimOp op{PrimOp::kCount};
    bool p0{true};
    bool p1{true};
    bool produces_pos{true};
  };

  struct TripleCombineSpec
  {
    constexpr TripleCombineSpec(PrimOp op_in,
                                bool p0_in,
                                bool p1_in,
                                bool p2_in,
                                bool produces_pos_in)
        : op(op_in),
          p0(p0_in),
          p1(p1_in),
          p2(p2_in),
          produces_pos(produces_pos_in)
    {
    }

    PrimOp op{PrimOp::kCount};
    bool p0{true};
    bool p1{true};
    bool p2{true};
    bool produces_pos{true};
  };

  int buildNormalizedExpr(const sta::FuncExpr* expr,
                          const ExprVarBinding& vars,
                          std::vector<ExprNode>& arena) const;
  int buildMappedNnfExpr(const sta::FuncExpr* expr,
                         bool negate,
                         const ExprVarBinding& vars,
                         const ExprSubstSpec* subst,
                         std::vector<ExprNode>& arena) const;
  int buildMappedPortNnf(const sta::LibertyPort* port,
                         bool negate,
                         const ExprVarBinding& vars,
                         const ExprSubstSpec* subst,
                         std::vector<ExprNode>& arena) const;
  // Appends lhs kind rhs, merging children of the same kind; AND/OR also folds
  // constant and invalid operands. XOR operands must be arena indices.
  static int pushAssocExpr(ExprNode::Kind kind,
                           int lhs,
                           int rhs,
                           std::vector<ExprNode>& arena);
  static int pushNegatedExpr(int sub, std::vector<ExprNode>& arena);
  void foldOppositePolarityLiterals(ExprNode::Kind kind,
                                    std::vector<SynthSignal>& items,
                                    TreeSynthState& state) const;
  SynthSignal synthesizeExprTree(int expr_idx,
                                 const std::vector<ExprNode>& arena,
                                 TreeMode mode,
                                 bool want_pos,
                                 TreeSynthState& state) const;
  bool prepareFourItemTripleStep(ExprNode::Kind kind,
                                 bool want_pos,
                                 std::vector<SynthSignal>& items,
                                 TreeSynthState& state) const;
  SynthSignal combineAssociative(ExprNode::Kind kind,
                                 std::vector<SynthSignal>& items,
                                 TreeMode mode,
                                 bool want_pos,
                                 TreeSynthState& state) const;
  bool combineAssociativeTriples(ExprNode::Kind kind,
                                 bool want_pos,
                                 std::vector<SynthSignal>& items,
                                 SynthSignal& direct_out,
                                 TreeSynthState& state) const;
  static void sortSignalsByArrival(std::vector<SynthSignal>& items);
  // Makes node_idx the combined signal of that polarity if it arrives earlier.
  static void keepEarlierSignal(bool is_pos,
                                int node_idx,
                                float arrival,
                                SynthSignal& combined);
  SynthSignal combineSignalPair(ExprNode::Kind kind,
                                const SynthSignal& s0,
                                const SynthSignal& s1,
                                bool is_root_pair,
                                TreeSynthState& state) const;
  SynthSignal combineSignalTriple(ExprNode::Kind kind,
                                  const SynthSignal& s0,
                                  const SynthSignal& s1,
                                  const SynthSignal& s2,
                                  bool is_root_triple,
                                  TreeSynthState& state) const;
  void tryCombineMixedTriple(ExprNode::Kind kind,
                             const SynthSignal& s0,
                             const SynthSignal& s1,
                             const SynthSignal& s2,
                             SynthSignal& combined,
                             TreeSynthState& state) const;
  void tryCombinePair(const PairCombineSpec& spec,
                      const SynthSignal& s0,
                      const SynthSignal& s1,
                      SynthSignal& combined,
                      TreeSynthState& state) const;
  void tryCombineTriple(const TripleCombineSpec& spec,
                        const SynthSignal& s0,
                        const SynthSignal& s1,
                        const SynthSignal& s2,
                        SynthSignal& combined,
                        TreeSynthState& state) const;
  int materializePolarity(SynthSignal& sig,
                          bool want_pos,
                          float& out_arr,
                          TreeSynthState& state) const;
  // Append an op gate (or reuse an identical one) and return its node index;
  // -1, leaving nodes as is, when the catalog lacks op, a used fanin is
  // negative or repeated, or nodes is full.
  int emitNode(const GateEvalCtx& ctx,
               PrimOp op,
               int f0,
               int f1,
               int f2,
               std::vector<DecompNode>& nodes) const;
  int emitNode4(const GateEvalCtx& ctx,
                PrimOp op,
                int f0,
                int f1,
                int f2,
                int f3,
                std::vector<DecompNode>& nodes) const;

  // Append the cone of raw_nodes[out_idx] to plans when it is a new, correct,
  // and irredundant plan; a negative out_idx is no plan.
  void finalizeCandidatePlan(const GateEvalCtx& ctx,
                             const std::vector<DecompNode>& raw_nodes,
                             int out_idx,
                             int node_base,
                             std::vector<DecompPlan>& plans) const;
  void generateTreeCandidates(const sta::FuncExpr* func,
                              const GateEvalCtx& ctx,
                              std::vector<DecompPlan>& plans) const;
  void emitBiDecompRootPair(const GateEvalCtx& ctx,
                            PrimOp top_op,
                            const TruthTable256& lhs_sub_tt,
                            const std::vector<int>& lhs_vars,
                            const TruthTable256& rhs_sub_tt,
                            const std::vector<int>& rhs_vars,
                            std::vector<DecompPlan>& plans) const;
  void tryEmitBiDecompPartition(const GateEvalCtx& ctx,
                                const std::vector<int>& vars_a,
                                const std::vector<int>& vars_b,
                                std::vector<DecompPlan>& plans) const;
  void generateDisjointBiDecompCandidates(const GateEvalCtx& ctx,
                                          std::vector<DecompPlan>& plans) const;
  void generateCofactorCandidates(const GateEvalCtx& ctx,
                                  std::vector<DecompPlan>& plans) const;
  void generateCofactorForInput(const GateEvalCtx& ctx,
                                int crit_var,
                                std::vector<DecompPlan>& plans) const;
  void generatePairCofactorForInputs(const GateEvalCtx& ctx,
                                     int u_var,
                                     int v_var,
                                     std::vector<DecompPlan>& plans) const;
  void tryEmitPairQuadPlans(const GateEvalCtx& ctx,
                            int p_ref,
                            const std::vector<int>& early_vars,
                            const TruthTable256& gp0,
                            const TruthTable256& gp1,
                            const std::vector<DecompNode>& base_nodes,
                            std::vector<DecompPlan>& plans) const;
  void tryEmitCofactorBinary(const GateEvalCtx& ctx,
                             PrimOp top_op,
                             bool crit_first,
                             int crit_ref,
                             const TruthTable256& sub_tt,
                             const std::vector<int>& early_vars,
                             const std::vector<DecompNode>& base_nodes,
                             std::vector<DecompPlan>& plans,
                             bool append_inv = false) const;
  // Emit outer_op(rest_tt, inner_op(q, crit_ref)), inverted for append_inv,
  // where q is any signal between must_one and allowed.
  void tryEmitDontCarePair(const GateEvalCtx& ctx,
                           PrimOp inner_op,
                           PrimOp outer_op,
                           bool append_inv,
                           int crit_ref,
                           const TruthTable256& must_one,
                           const TruthTable256& allowed,
                           const TruthTable256& rest_tt,
                           const std::vector<int>& early_vars,
                           const std::vector<DecompNode>& base_nodes,
                           std::vector<DecompPlan>& plans) const;
  void tryEmitDegenerateTriple(const GateEvalCtx& ctx,
                               int crit_ref,
                               const std::vector<int>& early_vars,
                               const TruthTable256& f0,
                               const TruthTable256& f1,
                               const std::vector<DecompNode>& base_nodes,
                               std::vector<DecompPlan>& plans) const;
  void emitSplitEarlyTripleVar(const GateEvalCtx& ctx,
                               int crit_ref,
                               int u,
                               const std::vector<int>& rem_vars,
                               const TruthTable256& h,
                               bool zero_f1,
                               bool one_f0,
                               bool zero_f0,
                               bool one_f1,
                               const std::vector<DecompNode>& base_nodes,
                               std::vector<DecompPlan>& plans) const;
  void tryEmitSplitEarlyTriple(const GateEvalCtx& ctx,
                               int crit_ref,
                               const std::vector<int>& early_vars,
                               const TruthTable256& f0,
                               const TruthTable256& f1,
                               const std::vector<DecompNode>& base_nodes,
                               std::vector<DecompPlan>& plans) const;
  void addDegenerateCofactorPlans(const GateEvalCtx& ctx,
                                  int crit_ref,
                                  const std::vector<int>& early_vars,
                                  const TruthTable256& f0,
                                  const TruthTable256& f1,
                                  const std::vector<DecompNode>& base_nodes,
                                  std::vector<DecompPlan>& plans) const;
  void addNegativeUnateCofactorPlans(const GateEvalCtx& ctx,
                                     int crit_ref,
                                     const std::vector<int>& early_vars,
                                     const TruthTable256& f0,
                                     const TruthTable256& f1,
                                     const std::vector<DecompNode>& base_nodes,
                                     std::vector<DecompPlan>& plans) const;
  void addPositiveUnateCofactorPlans(const GateEvalCtx& ctx,
                                     int crit_ref,
                                     const std::vector<int>& early_vars,
                                     const TruthTable256& f0,
                                     const TruthTable256& f1,
                                     const std::vector<DecompNode>& base_nodes,
                                     std::vector<DecompPlan>& plans) const;
  void addUnateCofactorPlans(const GateEvalCtx& ctx,
                             int crit_ref,
                             const std::vector<int>& early_vars,
                             const TruthTable256& f0,
                             const TruthTable256& f1,
                             const std::vector<DecompNode>& base_nodes,
                             std::vector<DecompPlan>& plans) const;
  void addBinateCofactorPlans(const GateEvalCtx& ctx,
                              int crit_ref,
                              const std::vector<int>& early_vars,
                              const TruthTable256& f0,
                              const TruthTable256& f1,
                              const std::vector<DecompNode>& base_nodes,
                              std::vector<DecompPlan>& plans) const;
  int chooseBestSplitVar(const TruthTable256& target_tt,
                         const std::vector<int>& deps,
                         const GateEvalCtx& ctx) const;
  int findFastDontCareWitness(const TruthTable256& must_one,
                              const TruthTable256& allowed,
                              const std::vector<int>& early_vars,
                              const GateEvalCtx& ctx,
                              std::vector<DecompNode>& nodes) const;
  int findDontCareSignal(const TruthTable256& must_one,
                         const TruthTable256& allowed,
                         const std::vector<int>& early_vars,
                         const GateEvalCtx& ctx,
                         std::vector<DecompNode>& nodes) const;
  int lookupDirectQuadPrimitive(const TruthTable256& target_tt,
                                const std::vector<int>& deps,
                                const GateEvalCtx& ctx,
                                std::vector<DecompNode>& nodes) const;
  // Emit op on the first permutation of vars that computes target_tt; -1 when
  // none does.
  int emitMatchingPermutation(PrimOp op,
                              const TruthTable256& target_tt,
                              const std::vector<int>& vars,
                              const GateEvalCtx& ctx,
                              std::vector<DecompNode>& nodes) const;
  int lookupDirectPrimitive(const TruthTable256& target_tt,
                            const std::vector<int>& deps,
                            const GateEvalCtx& ctx,
                            std::vector<DecompNode>& nodes) const;
  void emitAllDirectPrimitives(const GateEvalCtx& ctx,
                               std::vector<DecompPlan>& plans) const;
  int trySynthesizeDisjointPair(const TruthTable256& target_tt,
                                const std::vector<int>& deps,
                                const GateEvalCtx& ctx,
                                std::vector<DecompNode>& nodes) const;
  int synthesizeTruthTable(const TruthTable256& target_tt,
                           const std::vector<int>& active_vars,
                           const GateEvalCtx& ctx,
                           std::vector<DecompNode>& nodes) const;
  int synthesizeDegenerateSplitCofactors(int split_v,
                                         const std::vector<int>& sub_vars,
                                         const TruthTable256& f0,
                                         const TruthTable256& f1,
                                         const GateEvalCtx& ctx,
                                         std::vector<DecompNode>& nodes) const;
  int synthesizeSplitCofactors(int split_v,
                               const std::vector<int>& sub_vars,
                               const TruthTable256& f0,
                               const TruthTable256& f1,
                               const GateEvalCtx& ctx,
                               std::vector<DecompNode>& nodes) const;

  const PrimitiveCatalog& catalog_;
};

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Records describing operator implementation modules. An implementation
// module replaces one word-level operator. Its record holds the spec (the
// function at the ports, kept by any function-preserving edit) and the
// architecture (which generator built the gates, as the family's enum).
// The generators live in opt/operators.
//
// Ports: input port k is the k-th non-constant operand; output port 0 is the
// result. There are no other ports.

#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Op.h"

namespace syn::lir {

enum class OpSpecKind : uint8_t
{
  kSingleOp,  // one L-IR op
  // Gated, shifted signed sum of products (extractDatapath; not created yet).
  kDatapath,
};

struct OpOperand
{
  int width = 0;
  // Sign extension in a datapath spec (unused for kSingleOp, where signedness
  // is encoded in OpSpec::op).
  bool is_signed = false;
  // Valid: the operand is this constant (same width) and is not a port.
  ConstId constant = ConstId::invalid();
  bool operator==(const OpOperand&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const OpOperand& o)
  {
    return H::combine(std::move(h), o.width, o.is_signed, o.constant);
  }
};

// True if `operand` is a port of the implementation (not a constant).
inline bool isPort(const OpOperand& operand)
{
  return !operand.constant.isValid();
}

// One term of the exact datapath sum:
//   S = sum_i (-1)^negate_i * e_i * 2^shift_i * A_i * B_i
// A_i = operands[a], B_i = operands[b] (1 if b == kNone), extended per
// OpOperand::is_signed. e_i = 1 if en == kNone, else operands[en] (or
// !operands[en] when invert_en is set, sharing one select across 2-way
// mutually exclusive terms). Operands (<= 32767) may be reused as a, b, or en;
// every operand must appear at least once.
struct DatapathTerm
{
  static constexpr int16_t kNone = -1;

  int16_t a = kNone;
  int16_t b = kNone;       // kNone: operands[a] alone
  int16_t en = kNone;      // kNone: unconditional; else 1-bit unsigned port
  bool negate = false;     // subtract from S
  bool invert_en = false;  // gate on !operands[en] (requires en != kNone)
  // Non-negative; must be < result_lsb + result_width for kAdd and < mod_width
  // for modular kEq (unbounded for kSlt and exact kEq).
  int32_t shift = 0;

  bool operator==(const DatapathTerm&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const DatapathTerm& t)
  {
    return H::combine(
        std::move(h), t.a, t.b, t.en, t.negate, t.invert_en, t.shift);
  }
};
static_assert(sizeof(DatapathTerm) == 12,
              "DatapathTerm must stay 12 bytes with no padding");

struct OpSpec
{
  OpSpecKind kind = OpSpecKind::kSingleOp;
  // kSingleOp: L-IR op (Op.h); terms empty, result_lsb and mod_width 0.
  // kDatapath (non-empty terms, all operands referenced):
  //   kAdd: bits [result_lsb + result_width - 1 : result_lsb] of S
  //         (floor(S / 2^result_lsb) mod 2^result_width).
  //   kSlt: 1-bit (S < 0) on exact S.
  //   kEq:  1-bit (S == 0), or (S mod 2^mod_width) == 0 if mod_width > 0.
  Op op = Op::kAdd;
  int result_width = 0;             // must be 1 for kDatapath kSlt and kEq
  std::vector<OpOperand> operands;  // kSingleOp: in fanin order
  std::vector<DatapathTerm> terms;  // kDatapath only
  // kDatapath + kAdd only (0 otherwise); result_lsb + result_width <=
  // INT32_MAX. Preserves OperatorImpl across dead-lower-bit pruning.
  int32_t result_lsb = 0;
  // kDatapath + kEq only (0 = exact S == 0; > 0 = modular zero-sum check).
  int32_t mod_width = 0;

  bool operator==(const OpSpec&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const OpSpec& s)
  {
    return H::combine(std::move(h),
                      s.kind,
                      s.op,
                      s.result_width,
                      s.operands,
                      s.terms,
                      s.result_lsb,
                      s.mod_width);
  }
};

// Deterministic checksum of `spec`; constant operands are read from
// `consts`.
uint64_t checksum(const OpSpec& spec, const ConstPool& consts);

// Number of input ports of a module implementing `spec`.
int numInputPorts(const OpSpec& spec);

// Checks the spec's own consistency (widths, operands, terms, datapath op).
// Constant values are checked by checkWellFormed.
absl::Status checkOpSpec(const OpSpec& spec);

// An implementation: a spec and an architecture. Key of OperatorPool's cache.
struct OperatorKey
{
  OpSpecId spec;
  uint16_t arch = 0;              // the family enum's value
  int16_t generator_version = 0;  // bumped when a generator's output changes
  uint32_t arch_params = 0;       // e.g. Booth radix, tree type

  bool operator==(const OperatorKey&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const OperatorKey& k)
  {
    return H::combine(
        std::move(h), k.spec, k.arch, k.generator_version, k.arch_params);
  }
};

// The record an implementation module carries (Module::operatorImpl());
// an ordinary module has none.
struct OperatorImpl
{
  OperatorKey key;
  // Module::revision() when the record was set; any later edit changes it.
  int64_t generated_revision = 0;
  // Set on a copy of an edited module (the copy's revision restarts at 0).
  bool modified = false;
};

}  // namespace syn::lir

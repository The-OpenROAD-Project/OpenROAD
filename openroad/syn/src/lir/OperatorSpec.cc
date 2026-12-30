// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/OperatorSpec.h"

#include <cassert>
#include <cstddef>  // IWYU pragma: keep (used in asserts)
#include <cstdint>
#include <iterator>
#include <limits>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/Op.h"
#include "syn/utils/Checksum.h"

namespace syn::lir {

namespace {

absl::Status checkDatapathTerm(const OpSpec& spec,
                               int num_operands,
                               int64_t index)
{
  const DatapathTerm& term = spec.terms[index];
  const bool a_ok = term.a >= 0 && term.a < num_operands;
  const bool b_ok
      = term.b == DatapathTerm::kNone || (term.b >= 0 && term.b < num_operands);
  if (!a_ok || !b_ok) {
    return absl::InvalidArgumentError(absl::StrCat(
        "operator spec: term ", index, " refers to a missing operand"));
  }
  if (term.shift < 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("operator spec: term ", index, " has negative shift"));
  }
  if (spec.op == Op::kAdd
      && term.shift >= spec.result_lsb + spec.result_width) {
    return absl::InvalidArgumentError(absl::StrCat("operator spec: term ",
                                                   index,
                                                   " shift ",
                                                   term.shift,
                                                   " is above result MSB"));
  }
  if (spec.op == Op::kEq && spec.mod_width > 0
      && term.shift >= spec.mod_width) {
    return absl::InvalidArgumentError(
        absl::StrCat("operator spec: term ",
                     index,
                     " shift ",
                     term.shift,
                     " is at or above mod_width"));
  }
  if (term.en == DatapathTerm::kNone && term.invert_en) {
    return absl::InvalidArgumentError(absl::StrCat(
        "operator spec: term ", index, " sets invert_en without en"));
  }
  if (term.en == DatapathTerm::kNone) {
    return absl::OkStatus();
  }
  if (term.en < 0 || term.en >= num_operands) {
    return absl::InvalidArgumentError(absl::StrCat(
        "operator spec: term ", index, " enable refers to a missing operand"));
  }
  const OpOperand& enable = spec.operands[term.en];
  if (enable.width != 1 || enable.is_signed || !isPort(enable)) {
    return absl::InvalidArgumentError(
        absl::StrCat("operator spec: term ",
                     index,
                     " enable must be a 1-bit unsigned port operand"));
  }
  return absl::OkStatus();
}

absl::Status checkDatapathSpec(const OpSpec& spec, int num_operands)
{
  if (spec.op != Op::kAdd && spec.op != Op::kSlt && spec.op != Op::kEq) {
    return absl::InvalidArgumentError(
        absl::StrCat("operator spec: datapath op ",
                     opName(spec.op),
                     " is not add, slt or eq"));
  }
  if (spec.terms.empty()) {
    return absl::InvalidArgumentError(
        "operator spec: a datapath spec needs terms");
  }
  if (spec.op == Op::kAdd) {
    if (spec.mod_width != 0) {
      return absl::InvalidArgumentError(
          "operator spec: datapath add cannot set mod_width");
    }
    if (spec.result_lsb
        > std::numeric_limits<int32_t>::max() - spec.result_width) {
      return absl::InvalidArgumentError(
          "operator spec: datapath result_lsb + result_width overflows "
          "int32_t");
    }
  } else {
    if (spec.result_width != 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("operator spec: datapath ",
                       opName(spec.op),
                       " must have result width 1"));
    }
    if (spec.result_lsb != 0) {
      return absl::InvalidArgumentError(absl::StrCat("operator spec: datapath ",
                                                     opName(spec.op),
                                                     " cannot set result_lsb"));
    }
    if (spec.op == Op::kSlt && spec.mod_width != 0) {
      return absl::InvalidArgumentError(
          "operator spec: datapath slt cannot set mod_width");
    }
  }
  std::vector<uint8_t> used(spec.operands.size(), 0);
  const int64_t num_terms = std::ssize(spec.terms);
  for (int64_t t = 0; t < num_terms; ++t) {
    if (absl::Status status = checkDatapathTerm(spec, num_operands, t);
        !status.ok()) {
      return status;
    }
    const DatapathTerm& term = spec.terms[t];
    used[term.a] = 1;
    if (term.b != DatapathTerm::kNone) {
      used[term.b] = 1;
    }
    if (term.en != DatapathTerm::kNone) {
      used[term.en] = 1;
    }
  }
  for (int k = 0; k < num_operands; ++k) {
    if (used[k] == 0) {
      return absl::InvalidArgumentError(
          absl::StrCat("operator spec: operand ", k, " is not referenced"));
    }
  }
  return absl::OkStatus();
}

}  // namespace

int numInputPorts(const OpSpec& spec)
{
  assert(spec.operands.size()
         <= static_cast<size_t>(std::numeric_limits<int>::max()));
  int ports = 0;
  for (const OpOperand& operand : spec.operands) {
    ports += isPort(operand) ? 1 : 0;
  }
  return ports;
}

absl::Status checkOpSpec(const OpSpec& spec)
{
  if (spec.result_width <= 0) {
    return absl::InvalidArgumentError("operator spec: result width 0");
  }
  if (spec.result_lsb < 0) {
    return absl::InvalidArgumentError("operator spec: negative result_lsb");
  }
  if (spec.mod_width < 0) {
    return absl::InvalidArgumentError("operator spec: negative mod_width");
  }
  if (spec.operands.empty()) {
    return absl::InvalidArgumentError("operator spec: no operands");
  }
  const int64_t total_operands = std::ssize(spec.operands);
  for (int64_t k = 0; k < total_operands; ++k) {
    if (spec.operands[k].width <= 0) {
      return absl::InvalidArgumentError(
          absl::StrCat("operator spec: operand ", k, " has width 0"));
    }
  }
  if (numInputPorts(spec) == 0) {
    return absl::InvalidArgumentError(
        "operator spec: every operand is a constant");
  }
  if (total_operands > std::numeric_limits<int16_t>::max()) {
    return absl::InvalidArgumentError("operator spec: too many operands");
  }
  const int num_operands = static_cast<int>(total_operands);
  switch (spec.kind) {
    case OpSpecKind::kSingleOp:
      if (!spec.terms.empty()) {
        return absl::InvalidArgumentError(
            "operator spec: a single-op spec has no terms");
      }
      if (spec.result_lsb != 0) {
        return absl::InvalidArgumentError(
            "operator spec: a single-op spec cannot set result_lsb");
      }
      if (spec.mod_width != 0) {
        return absl::InvalidArgumentError(
            "operator spec: a single-op spec cannot set mod_width");
      }
      return absl::OkStatus();
    case OpSpecKind::kDatapath:
      return checkDatapathSpec(spec, num_operands);
  }
  return absl::InvalidArgumentError("operator spec: unknown kind");
}

uint64_t checksum(const OpSpec& spec, const ConstPool& consts)
{
  uint64_t hash
      = checksumCombine(kChecksumSeed, static_cast<uint64_t>(spec.kind));
  hash = checksumCombine(hash, static_cast<uint64_t>(spec.op));
  hash = checksumCombine(hash, static_cast<uint32_t>(spec.result_width));
  hash = checksumCombine(hash, static_cast<uint32_t>(spec.result_lsb));
  hash = checksumCombine(hash, static_cast<uint32_t>(spec.mod_width));
  hash = checksumCombine(hash, spec.operands.size());
  for (const OpOperand& operand : spec.operands) {
    hash = checksumCombine(hash, static_cast<uint32_t>(operand.width));
    hash = checksumCombine(hash, operand.is_signed ? 1 : 0);
    hash = checksumCombine(hash, consts.checksum(operand.constant));
  }
  hash = checksumCombine(hash, spec.terms.size());
  for (const DatapathTerm& term : spec.terms) {
    hash = checksumCombine(hash, static_cast<uint16_t>(term.a));
    hash = checksumCombine(hash, static_cast<uint16_t>(term.b));
    hash = checksumCombine(hash, static_cast<uint16_t>(term.en));
    hash = checksumCombine(hash, static_cast<uint32_t>(term.shift));
    const uint32_t flags = (term.negate ? 1u : 0u) | (term.invert_en ? 2u : 0u);
    hash = checksumCombine(hash, flags);
  }
  return hash;
}

}  // namespace syn::lir

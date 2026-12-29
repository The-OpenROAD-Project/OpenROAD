// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// OperatorSpec.h, OperatorPool.h and the operator implementation records
// kept by Design and Module: interning, spec checks, the implementation
// cache, pristine tracking through edits, rebuilds and copies, and the
// port check of checkWellFormed.

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/Op.h"
#include "syn/lir/OperatorPool.h"
#include "syn/lir/OperatorSpec.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::checkOperatorInterface;
using ::syn::lir::checkOpSpec;
using ::syn::lir::checkWellFormed;
using ::syn::lir::ConstId;
using ::syn::lir::ConstPool;
using ::syn::lir::DatapathTerm;
using ::syn::lir::Design;
using ::syn::lir::Editor;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::numInputPorts;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::OperatorKey;
using ::syn::lir::OperatorPool;
using ::syn::lir::opName;
using ::syn::lir::OpOperand;
using ::syn::lir::OpSpec;
using ::syn::lir::OpSpecId;
using ::syn::lir::OpSpecKind;
using ::syn::lir::TableMode;

OpSpec adderSpec(int width)
{
  OpSpec spec;
  spec.op = Op::kAdd;
  spec.result_width = width;
  spec.operands = {OpOperand{.width = width}, OpOperand{.width = width}};
  return spec;
}

OpSpec sampleDatapathSpec()
{
  OpSpec spec;
  spec.kind = OpSpecKind::kDatapath;
  spec.op = Op::kAdd;
  spec.result_width = 16;
  spec.operands
      = {OpOperand{.width = 8}, OpOperand{.width = 8}, OpOperand{.width = 16}};
  spec.terms = {
      DatapathTerm{.a = 0, .b = 1},
      DatapathTerm{.a = 2, .b = DatapathTerm::kNone, .negate = true},
      DatapathTerm{.a = 2, .b = 2},
  };
  return spec;
}

template <typename Mutate>
void expectInvalidSpec(OpSpec spec, Mutate&& mutate)
{
  mutate(spec);
  EXPECT_EQ(checkOpSpec(spec).code(), absl::StatusCode::kInvalidArgument);
}

class OperatorPoolTest : public ::testing::Test
{
 protected:
  ModId addModule(std::string_view name,
                  const std::vector<int>& input_widths,
                  int width)
  {
    ModuleBuilder builder(design_.names().intern(name));
    std::vector<ObjId> pis;
    pis.reserve(input_widths.size());
    const int num_inputs = static_cast<int>(input_widths.size());
    for (int k = 0; k < num_inputs; ++k) {
      pis.push_back(builder.addPi(
          design_.names().intern(std::string(1, static_cast<char>('a' + k))),
          input_widths[k]));
    }
    ObjId y;
    if (pis.size() >= 2 && input_widths[0] == width
        && input_widths[1] == width) {
      y = builder.add(Op::kAdd, width, {pis[0], pis[1]});
    } else if (input_widths[0] == width) {
      y = builder.add(Op::kBuf, width, {pis[0]});
    } else if (input_widths[0] > width) {
      y = builder.add(Op::kSlice, width, {pis[0]}, 0);
    } else {
      y = builder.add(Op::kZext, width, {pis[0]});
    }
    builder.addPo(design_.names().intern("y"), y);
    return addModuleOrFail(design_, std::move(builder));
  }

  OperatorKey key(const OpSpec& spec, uint16_t arch = 0)
  {
    return OperatorKey{.spec = design_.operators().intern(spec), .arch = arch};
  }

  ModuleBuilder copyAll(const Module& src)
  {
    ModuleBuilder builder(src);
    for (const ObjId obj : src.objects()) {
      std::vector<ObjId> fanins;
      for (const ObjId fanin : src.fanins(obj)) {
        fanins.push_back(builder.copyOf(fanin));
      }
      builder.copy(obj, fanins);
    }
    return builder;
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
};

TEST_F(OperatorPoolTest, InternDeduplicatesSpecs)
{
  OperatorPool& pool = design_.operators();
  const OpSpecId a = pool.intern(adderSpec(8));
  const OpSpecId b = pool.intern(adderSpec(8));
  OpSpec sub_spec = adderSpec(8);
  sub_spec.op = Op::kSub;
  const OpSpecId c = pool.intern(sub_spec);
  EXPECT_EQ(a, b);
  EXPECT_NE(a, c);
  EXPECT_EQ(pool.size(), 2u);
  EXPECT_EQ(pool.get(a), adderSpec(8));
  EXPECT_EQ(pool.get(c).op, Op::kSub);

  // References stay valid while the pool grows.
  const OpSpec* first = &pool.get(a);
  for (int w = 9; w < 200; ++w) {
    pool.intern(adderSpec(w));
  }
  EXPECT_EQ(first, &pool.get(a));
  EXPECT_GT(pool.memoryBytes(), 0u);

  Design::ReadOnlyScope read_only(design_);
  EXPECT_EQ(pool.intern(adderSpec(8)), a);
}

TEST_F(OperatorPoolTest, InternDistinguishesDatapathSpecFields)
{
  OperatorPool& pool = design_.operators();

  // Keep all operands referenced across mutations so intern() receives valid
  // specs (asserted in debug builds).
  OpSpec add_base;
  add_base.kind = OpSpecKind::kDatapath;
  add_base.op = Op::kAdd;
  add_base.result_width = 16;
  add_base.operands = {
      OpOperand{.width = 8},
      OpOperand{.width = 8},
      OpOperand{.width = 1},
  };
  add_base.terms = {
      DatapathTerm{.a = 0, .b = 1, .en = 2},
      DatapathTerm{.a = 2},
  };
  ASSERT_TRUE(checkOpSpec(add_base).ok());

  OpSpec add_lsb = add_base;
  add_lsb.result_lsb = 2;
  ASSERT_TRUE(checkOpSpec(add_lsb).ok());

  OpSpec add_no_en = add_base;
  add_no_en.terms[0].en = DatapathTerm::kNone;
  ASSERT_TRUE(checkOpSpec(add_no_en).ok());

  OpSpec add_inv_en = add_base;
  add_inv_en.terms[0].invert_en = true;
  ASSERT_TRUE(checkOpSpec(add_inv_en).ok());

  OpSpec add_shift = add_base;
  add_shift.terms[0].shift = 3;
  ASSERT_TRUE(checkOpSpec(add_shift).ok());

  const OpSpecId id_base = pool.intern(add_base);
  EXPECT_EQ(pool.intern(add_base), id_base);
  const std::vector<OpSpecId> add_variants = {
      pool.intern(add_lsb),
      pool.intern(add_no_en),
      pool.intern(add_inv_en),
      pool.intern(add_shift),
  };
  for (const OpSpecId id : add_variants) {
    EXPECT_NE(id, id_base);
  }
  EXPECT_EQ(pool.size(), 5u);

  // Distinct enable operand indices with all operands referenced.
  OpSpec en_sel0;
  en_sel0.kind = OpSpecKind::kDatapath;
  en_sel0.op = Op::kAdd;
  en_sel0.result_width = 8;
  en_sel0.operands = {
      OpOperand{.width = 8},
      OpOperand{.width = 1},
      OpOperand{.width = 1},
  };
  en_sel0.terms = {
      DatapathTerm{.a = 0, .en = 1},
      DatapathTerm{.a = 1, .en = 2},
  };
  OpSpec en_sel1 = en_sel0;
  en_sel1.terms[0].en = 2;
  ASSERT_TRUE(checkOpSpec(en_sel0).ok());
  ASSERT_TRUE(checkOpSpec(en_sel1).ok());
  EXPECT_NE(pool.intern(en_sel0), pool.intern(en_sel1));
  EXPECT_EQ(pool.intern(en_sel1), pool.intern(en_sel1));

  // Distinct mod_width values on kDatapath + kEq.
  OpSpec eq_exact;
  eq_exact.kind = OpSpecKind::kDatapath;
  eq_exact.op = Op::kEq;
  eq_exact.result_width = 1;
  eq_exact.operands = {OpOperand{.width = 8}, OpOperand{.width = 8}};
  eq_exact.terms = {DatapathTerm{.a = 0, .b = 1}};
  OpSpec eq_mod8 = eq_exact;
  eq_mod8.mod_width = 8;
  OpSpec eq_mod16 = eq_exact;
  eq_mod16.mod_width = 16;
  ASSERT_TRUE(checkOpSpec(eq_exact).ok());
  ASSERT_TRUE(checkOpSpec(eq_mod8).ok());
  ASSERT_TRUE(checkOpSpec(eq_mod16).ok());

  const OpSpecId id_eq_exact = pool.intern(eq_exact);
  const OpSpecId id_eq_mod8 = pool.intern(eq_mod8);
  const OpSpecId id_eq_mod16 = pool.intern(eq_mod16);
  EXPECT_NE(id_eq_exact, id_eq_mod8);
  EXPECT_NE(id_eq_exact, id_eq_mod16);
  EXPECT_NE(id_eq_mod8, id_eq_mod16);
  EXPECT_EQ(pool.intern(eq_mod8), id_eq_mod8);
}

TEST_F(OperatorPoolTest, CheckOpSpecValidatesWidthsOpsAndDatapathTerms)
{
  EXPECT_TRUE(checkOpSpec(adderSpec(8)).ok());
  EXPECT_TRUE(checkOpSpec(adderSpec(1)).ok());

  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.result_width = 0; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.result_width = -1; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.operands.clear(); });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.operands[0].width = 0; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.operands[0].width = -3; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.operands[1].width = 0; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.operands[1].width = -1; });
  expectInvalidSpec(adderSpec(8), [&](OpSpec& s) {
    for (OpOperand& operand : s.operands) {
      operand.constant = design_.consts().internUint(8, 3);
    }
  });
  expectInvalidSpec(adderSpec(8),
                    [](OpSpec& s) { s.terms = {DatapathTerm{.a = 0}}; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.result_lsb = -1; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.result_lsb = 1; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.mod_width = -1; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) { s.mod_width = 8; });
  expectInvalidSpec(adderSpec(8), [](OpSpec& s) {
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    s.kind = static_cast<OpSpecKind>(99);
  });

  // Maximum operand count boundary: INT16_MAX accepted, INT16_MAX + 1 rejected.
  constexpr int kMaxOperands = std::numeric_limits<int16_t>::max();
  OpSpec max_ops;
  max_ops.op = Op::kConcat;
  max_ops.result_width = kMaxOperands;
  max_ops.operands.assign(kMaxOperands, OpOperand{.width = 1});
  EXPECT_TRUE(checkOpSpec(max_ops).ok());
  max_ops.operands.push_back(OpOperand{.width = 1});
  EXPECT_EQ(checkOpSpec(max_ops).code(), absl::StatusCode::kInvalidArgument);

  // Datapath ops: kAdd, kSlt, and kEq accepted; other ops and empty terms
  // rejected.
  OpSpec datapath = sampleDatapathSpec();
  EXPECT_TRUE(checkOpSpec(datapath).ok());
  for (const Op cmp : {Op::kSlt, Op::kEq}) {
    OpSpec cmp_spec = datapath;
    cmp_spec.op = cmp;
    cmp_spec.result_width = 1;
    EXPECT_TRUE(checkOpSpec(cmp_spec).ok()) << opName(cmp);
    for (const int bad_width : {2, 16}) {
      cmp_spec.result_width = bad_width;
      EXPECT_EQ(checkOpSpec(cmp_spec).code(),
                absl::StatusCode::kInvalidArgument)
          << opName(cmp) << " width=" << bad_width;
    }
  }
  for (const Op disallowed : {
           Op::kSub,
           Op::kUlt,
           Op::kUmul,
           Op::kSmul,
           Op::kXor,
           Op::kAnd,
           Op::kUdiv,
           Op::kSdiv,
       }) {
    datapath.op = disallowed;
    EXPECT_EQ(checkOpSpec(datapath).code(), absl::StatusCode::kInvalidArgument)
        << opName(disallowed);
  }
  datapath.op = Op::kAdd;
  expectInvalidSpec(datapath, [](OpSpec& s) { s.terms.clear(); });

  // Invalid DatapathTerm indices on both first and last term.
  for (const int term_idx : {0, 2}) {
    for (const int16_t bad_a : {DatapathTerm::kNone, int16_t{-2}, int16_t{3}}) {
      OpSpec bad = datapath;
      bad.terms[term_idx].a = bad_a;
      EXPECT_EQ(checkOpSpec(bad).code(), absl::StatusCode::kInvalidArgument)
          << "term=" << term_idx << " a=" << bad_a;
    }
    for (const int16_t bad_b : {int16_t{-2}, int16_t{3}}) {
      OpSpec bad = datapath;
      bad.terms[term_idx].b = bad_b;
      EXPECT_EQ(checkOpSpec(bad).code(), absl::StatusCode::kInvalidArgument)
          << "term=" << term_idx << " b=" << bad_b;
    }
  }
}

TEST_F(OperatorPoolTest, CheckOpSpecValidatesDatapathSliceAndModWidth)
{
  const OpSpec datapath = sampleDatapathSpec();
  constexpr int32_t kMaxInt32 = std::numeric_limits<int32_t>::max();
  for (const int32_t good_lsb : {0, 1, 4, kMaxInt32 - datapath.result_width}) {
    OpSpec ok = datapath;
    ok.result_lsb = good_lsb;
    EXPECT_TRUE(checkOpSpec(ok).ok()) << "lsb=" << good_lsb;
  }
  for (const int32_t bad_lsb : {
           std::numeric_limits<int32_t>::min(),
           -1,
           kMaxInt32 - datapath.result_width + 1,
           kMaxInt32,
       }) {
    expectInvalidSpec(datapath,
                      [bad_lsb](OpSpec& s) { s.result_lsb = bad_lsb; });
  }
  for (const Op cmp : {Op::kSlt, Op::kEq}) {
    OpSpec cmp_spec = datapath;
    cmp_spec.op = cmp;
    cmp_spec.result_width = 1;
    expectInvalidSpec(cmp_spec, [](OpSpec& s) { s.result_lsb = 1; });
    expectInvalidSpec(cmp_spec, [](OpSpec& s) { s.result_lsb = -1; });
  }

  OpSpec eq_spec = datapath;
  eq_spec.op = Op::kEq;
  eq_spec.result_width = 1;
  for (const int32_t good_mod : {0, 1, 16, kMaxInt32}) {
    OpSpec ok = eq_spec;
    ok.mod_width = good_mod;
    EXPECT_TRUE(checkOpSpec(ok).ok()) << "mod_width=" << good_mod;
  }
  expectInvalidSpec(eq_spec, [](OpSpec& s) { s.mod_width = -1; });
  expectInvalidSpec(datapath, [](OpSpec& s) { s.mod_width = -1; });
  expectInvalidSpec(datapath, [](OpSpec& s) { s.mod_width = 1; });
  OpSpec slt_spec = eq_spec;
  slt_spec.op = Op::kSlt;
  expectInvalidSpec(slt_spec, [](OpSpec& s) { s.mod_width = -1; });
  expectInvalidSpec(slt_spec, [](OpSpec& s) { s.mod_width = 1; });
}

TEST_F(OperatorPoolTest, CheckOpSpecValidatesDatapathShiftsEnablesAndOperands)
{
  const OpSpec datapath = sampleDatapathSpec();
  constexpr int32_t kMaxInt32 = std::numeric_limits<int32_t>::max();
  for (const int32_t lsb : {0, 4}) {
    OpSpec add_shifted = datapath;
    add_shifted.result_lsb = lsb;
    add_shifted.result_width = 8;
    const int32_t top_bit = add_shifted.result_lsb + add_shifted.result_width;
    for (const int32_t good_shift : {0, top_bit - 1}) {
      OpSpec ok = add_shifted;
      ok.terms[0].shift = good_shift;
      EXPECT_TRUE(checkOpSpec(ok).ok())
          << "lsb=" << lsb << " shift=" << good_shift;
    }
    for (const int32_t bad_shift : {-1, top_bit, top_bit + 5}) {
      expectInvalidSpec(add_shifted, [bad_shift](OpSpec& s) {
        s.terms[0].shift = bad_shift;
      });
    }
  }
  {
    OpSpec add_max_lsb = datapath;
    add_max_lsb.result_width = 8;
    add_max_lsb.result_lsb = kMaxInt32 - 8;
    add_max_lsb.terms[0].shift = kMaxInt32 - 1;
    EXPECT_TRUE(checkOpSpec(add_max_lsb).ok());
    add_max_lsb.terms[0].shift = kMaxInt32;
    EXPECT_EQ(checkOpSpec(add_max_lsb).code(),
              absl::StatusCode::kInvalidArgument);
  }
  OpSpec eq_spec = datapath;
  eq_spec.op = Op::kEq;
  eq_spec.result_width = 1;
  {
    OpSpec mod_eq = eq_spec;
    mod_eq.mod_width = 12;
    for (const int32_t good_shift : {0, 11}) {
      OpSpec ok = mod_eq;
      ok.terms[0].shift = good_shift;
      EXPECT_TRUE(checkOpSpec(ok).ok()) << "shift=" << good_shift;
    }
    for (const int32_t bad_shift : {-1, 12, 13}) {
      expectInvalidSpec(
          mod_eq, [bad_shift](OpSpec& s) { s.terms[0].shift = bad_shift; });
    }
  }
  for (const Op exact_cmp : {Op::kEq, Op::kSlt}) {
    OpSpec cmp_spec = eq_spec;
    cmp_spec.op = exact_cmp;
    for (const int32_t good_shift : {0, 2, 100, kMaxInt32}) {
      OpSpec ok = cmp_spec;
      ok.terms[0].shift = good_shift;
      EXPECT_TRUE(checkOpSpec(ok).ok())
          << opName(exact_cmp) << " shift=" << good_shift;
    }
    expectInvalidSpec(cmp_spec, [](OpSpec& s) { s.terms[0].shift = -1; });
  }

  OpSpec mux_dp;
  mux_dp.kind = OpSpecKind::kDatapath;
  mux_dp.op = Op::kAdd;
  mux_dp.result_width = 8;
  mux_dp.operands = {
      OpOperand{.width = 8},
      OpOperand{.width = 8},
      OpOperand{.width = 1},
  };
  mux_dp.terms = {
      DatapathTerm{.a = 0, .en = 2, .invert_en = false},
      DatapathTerm{.a = 1, .en = 2, .invert_en = true},
  };
  EXPECT_TRUE(checkOpSpec(mux_dp).ok());

  // Single operand used as both data (a) and enable (en).
  OpSpec self_en;
  self_en.kind = OpSpecKind::kDatapath;
  self_en.op = Op::kAdd;
  self_en.result_width = 2;
  self_en.operands = {OpOperand{.width = 1}};
  self_en.terms = {DatapathTerm{.a = 0, .en = 0}};
  EXPECT_TRUE(checkOpSpec(self_en).ok());

  expectInvalidSpec(datapath, [](OpSpec& s) { s.terms[0].invert_en = true; });
  for (const int16_t bad_en : {int16_t{-2}, int16_t{3}}) {
    expectInvalidSpec(mux_dp, [bad_en](OpSpec& s) { s.terms[0].en = bad_en; });
  }
  expectInvalidSpec(mux_dp, [](OpSpec& s) { s.operands[2].width = 2; });
  expectInvalidSpec(mux_dp, [](OpSpec& s) { s.operands[2].is_signed = true; });
  expectInvalidSpec(mux_dp, [&](OpSpec& s) {
    s.operands[2].constant = design_.consts().internUint(1, 1);
  });

  // Unreferenced operand rejection (both port and constant).
  expectInvalidSpec(
      datapath, [](OpSpec& s) { s.operands.push_back(OpOperand{.width = 8}); });
  expectInvalidSpec(datapath, [&](OpSpec& s) {
    s.operands.push_back(OpOperand{
        .width = 8,
        .constant = design_.consts().internUint(8, 7),
    });
  });
}

TEST_F(OperatorPoolTest, SetReassignClearAndRemoveCacheLifecycle)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  EXPECT_FALSE(design_.module(add).isOperatorImpl());
  const OperatorKey k0 = key(adderSpec(8), /*arch=*/0);
  const OperatorKey k1 = key(adderSpec(8), /*arch=*/1);
  ASSERT_TRUE(design_.setOperatorImpl(add, k1).ok());

  const Module& m = design_.module(add);
  EXPECT_TRUE(m.isOperatorImpl());
  EXPECT_TRUE(m.isPristineOperator());
  ASSERT_TRUE(m.operatorImpl().has_value());
  EXPECT_EQ(m.operatorImpl()->key, k1);
  EXPECT_EQ(design_.findOperatorModule(k1), add);
  EXPECT_EQ(design_.operators().numCachedModules(), 1);
  EXPECT_FALSE(design_.findOperatorModule(k0).isValid());
  EXPECT_TRUE(checkWellFormed(design_).ok());

  // Reassigning replaces the old cache entry.
  ASSERT_TRUE(design_.setOperatorImpl(add, k0).ok());
  EXPECT_FALSE(design_.findOperatorModule(k1).isValid());
  EXPECT_EQ(design_.findOperatorModule(k0), add);
  EXPECT_EQ(design_.operators().numCachedModules(), 1);

  // Clearing drops both record and cache entry.
  ASSERT_TRUE(design_.clearOperatorImpl(add).ok());
  EXPECT_FALSE(design_.module(add).isOperatorImpl());
  EXPECT_FALSE(design_.findOperatorModule(k0).isValid());
  EXPECT_EQ(design_.operators().numCachedModules(), 0);

  // Removing requires a writable pool when cached; succeeds once writable.
  ASSERT_TRUE(design_.setOperatorImpl(add, k0).ok());
  {
    Design::ReadOnlyScope read_only(design_);
    Design::ModulesExclusiveWriteScope modules_write(design_);
    ASSERT_TRUE(design_.isPoolsReadOnly());
    EXPECT_EQ(design_.removeModule(add).code(),
              absl::StatusCode::kFailedPrecondition);
    EXPECT_FALSE(design_.module(add).isRemoved());
    EXPECT_TRUE(design_.module(add).isOperatorImpl());
    EXPECT_EQ(design_.findModule("add8"), add);
    EXPECT_EQ(design_.findOperatorModule(k0), add);
    EXPECT_EQ(design_.operators().numCachedModules(), 1);
  }
  ASSERT_TRUE(design_.removeModule(add).ok());
  EXPECT_TRUE(design_.module(add).isRemoved());
  EXPECT_FALSE(design_.module(add).isOperatorImpl());
  EXPECT_FALSE(design_.findOperatorModule(k0).isValid());
  EXPECT_EQ(design_.operators().numCachedModules(), 0);
}

TEST_F(OperatorPoolTest, InterfaceChecksConstantOperandsAndPortMismatches)
{
  const ModId narrow_b = addModule("narrow_b", {8, 4}, 8);
  EXPECT_EQ(design_.setOperatorImpl(narrow_b, key(adderSpec(8))).code(),
            absl::StatusCode::kInvalidArgument);

  const ModId add = addModule("add8", {8, 8}, 8);
  const Module& m = design_.module(add);
  EXPECT_TRUE(checkOperatorInterface(design_, m, adderSpec(8)).ok());
  EXPECT_FALSE(checkOperatorInterface(design_, m, adderSpec(4)).ok());

  OpSpec wider_result = adderSpec(8);
  wider_result.result_width = 9;
  EXPECT_FALSE(design_.setOperatorImpl(add, key(wider_result)).ok());

  OpSpec three_operands = adderSpec(8);
  three_operands.operands.push_back(OpOperand{.width = 8});
  EXPECT_FALSE(design_.setOperatorImpl(add, key(three_operands)).ok());

  OpSpec eq;
  eq.op = Op::kEq;
  eq.result_width = 1;
  eq.operands = {OpOperand{.width = 8}, OpOperand{.width = 8}};
  EXPECT_FALSE(checkOperatorInterface(design_, m, eq).ok());

  EXPECT_EQ(
      design_.setOperatorImpl(add, OperatorKey{.spec = OpSpecId(999)}).code(),
      absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(design_.setOperatorImpl(ModId(999), key(adderSpec(8))).code(),
            absl::StatusCode::kNotFound);
  EXPECT_FALSE(design_.module(add).isOperatorImpl());
  EXPECT_EQ(design_.operators().numCachedModules(), 0);

  // Constant operands do not become ports, but their widths must match.
  OpSpec const_spec = adderSpec(8);
  const_spec.operands[1].constant = design_.consts().internUint(8, 5);
  EXPECT_EQ(numInputPorts(const_spec), 1);
  const ModId add_const = addModule("add_const", {8}, 8);
  EXPECT_TRUE(design_.setOperatorImpl(add_const, key(const_spec)).ok());

  OpSpec wrong_width = adderSpec(8);
  wrong_width.operands[1].constant = design_.consts().internUint(16, 5);
  EXPECT_EQ(
      checkOperatorInterface(design_, design_.module(add_const), wrong_width)
          .code(),
      absl::StatusCode::kInvalidArgument);

  const OperatorKey k = key(adderSpec(8));
  Design::ReadOnlyScope read_only(design_);
  EXPECT_EQ(design_.setOperatorImpl(add, k).code(),
            absl::StatusCode::kFailedPrecondition);
}

TEST_F(OperatorPoolTest, EditsRebuildsReplacementsAndCopiesTrackPristine)
{
  // In-place Editor edit ends pristine; re-setting restores it.
  {
    const ModId add = addModule("add_edit", {8, 8}, 8);
    const OperatorKey k = key(adderSpec(8));
    ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());
    {
      Editor editor(design_.module(add));
      editor.add(Op::kNot, 8, {design_.module(add).inputs()[0]});
      editor.sweep();
    }
    const Module& m = design_.module(add);
    EXPECT_TRUE(m.isOperatorImpl());
    ASSERT_TRUE(m.operatorImpl().has_value());
    EXPECT_EQ(m.operatorImpl()->key, k);
    EXPECT_FALSE(m.isPristineOperator());
    EXPECT_FALSE(design_.findOperatorModule(k).isValid());
    EXPECT_TRUE(checkWellFormed(design_).ok());

    ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());
    EXPECT_TRUE(design_.module(add).isPristineOperator());
    EXPECT_EQ(design_.findOperatorModule(k), add);
  }

  // Both install() and finish()+replaceModule() keep the record and end
  // pristine.
  for (const bool use_install : {true, false}) {
    SCOPED_TRACE(use_install ? "install" : "replaceModule");
    const ModId add
        = addModule(use_install ? "add_inst" : "add_repl", {8, 8}, 8);
    const OperatorKey k = key(adderSpec(8), use_install ? 1 : 2);
    ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());

    const Module& src = design_.module(add);
    ModuleBuilder builder = copyAll(src);
    if (use_install) {
      ASSERT_TRUE(std::move(builder).install(design_, add).ok());
    } else {
      absl::StatusOr<Module> rebuilt = std::move(builder).finish();
      ASSERT_TRUE(rebuilt.ok()) << rebuilt.status();
      ASSERT_EQ(rebuilt->revision(), src.revision());
      ASSERT_TRUE(design_.replaceModule(add, *std::move(rebuilt)).ok());
    }
    const Module& m = design_.module(add);
    ASSERT_TRUE(m.operatorImpl().has_value());
    EXPECT_EQ(m.operatorImpl()->key, k);
    EXPECT_FALSE(m.isPristineOperator());
    EXPECT_FALSE(design_.findOperatorModule(k).isValid());
  }

  // copyModule preserves pristine and modified states without replacing cache.
  {
    const ModId add = addModule("add_copy_src", {8, 8}, 8);
    const OperatorKey k = key(adderSpec(8), 3);
    ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());

    const absl::StatusOr<ModId> copy
        = design_.copyModule(add, design_.names().intern("add8_u1"));
    ASSERT_TRUE(copy.ok());
    const Module& copy_m = design_.module(*copy);
    ASSERT_TRUE(copy_m.operatorImpl().has_value());
    EXPECT_EQ(copy_m.operatorImpl()->key, k);
    EXPECT_TRUE(copy_m.isPristineOperator());
    EXPECT_EQ(design_.findOperatorModule(k), add);

    {
      Editor editor(design_.module(add));
      editor.add(Op::kNot, 8, {design_.module(add).inputs()[0]});
    }
    const absl::StatusOr<ModId> copy_edited
        = design_.copyModule(add, design_.names().intern("add8_u2"));
    ASSERT_TRUE(copy_edited.ok());
    const Module& m = design_.module(*copy_edited);
    EXPECT_EQ(m.revision(), 0);
    ASSERT_TRUE(m.operatorImpl().has_value());
    EXPECT_TRUE(m.operatorImpl()->modified);
    EXPECT_FALSE(m.isPristineOperator());
  }
}

TEST_F(OperatorPoolTest, ChecksumsCoverAllFieldsCanonicallyAcrossConstPools)
{
  ConstPool consts_a;
  consts_a.setMode(TableMode::kExclusiveWrite);
  ConstPool consts_b;
  consts_b.setMode(TableMode::kExclusiveWrite);
  consts_b.internUint(8, 99);
  const ConstId k5_a = consts_a.internUint(8, 5);
  const ConstId k5_b = consts_b.internUint(8, 5);
  ASSERT_NE(k5_a, k5_b);

  auto makeDatapath = [](ConstId k) {
    OpSpec spec;
    spec.kind = OpSpecKind::kDatapath;
    spec.op = Op::kAdd;
    spec.result_width = 16;
    spec.operands = {
        OpOperand{.width = 8, .is_signed = true},
        OpOperand{.width = 8, .is_signed = false, .constant = k},
        OpOperand{.width = 1, .is_signed = false},
    };
    spec.terms = {DatapathTerm{.a = 0, .b = 1, .en = 2, .negate = false}};
    return spec;
  };

  const OpSpec base_a = makeDatapath(k5_a);
  const uint64_t h_base = lir::checksum(base_a, consts_a);
  EXPECT_EQ(h_base, lir::checksum(makeDatapath(k5_b), consts_b));

  // Mutating any single field of OpSpec changes its checksum.
  auto expectSpecDiff = [&](auto&& mutate) {
    OpSpec s = base_a;
    mutate(s);
    EXPECT_NE(lir::checksum(s, consts_a), h_base);
  };
  expectSpecDiff([](OpSpec& s) { s.kind = OpSpecKind::kSingleOp; });
  expectSpecDiff([](OpSpec& s) { s.op = Op::kSlt; });
  expectSpecDiff([](OpSpec& s) { s.result_width = 17; });
  expectSpecDiff([](OpSpec& s) { s.result_lsb = 2; });
  expectSpecDiff([](OpSpec& s) { s.mod_width = 8; });
  expectSpecDiff([](OpSpec& s) { s.operands[0].width = 9; });
  expectSpecDiff([](OpSpec& s) { s.operands[0].is_signed = false; });
  expectSpecDiff(
      [&](OpSpec& s) { s.operands[1].constant = consts_a.internUint(8, 6); });
  expectSpecDiff([](OpSpec& s) { s.terms[0].a = 1; });
  expectSpecDiff([](OpSpec& s) { s.terms[0].b = DatapathTerm::kNone; });
  expectSpecDiff([](OpSpec& s) { s.terms[0].en = DatapathTerm::kNone; });
  expectSpecDiff([](OpSpec& s) { s.terms[0].en = 0; });
  expectSpecDiff([](OpSpec& s) { s.terms[0].negate = true; });
  expectSpecDiff([](OpSpec& s) { s.terms[0].invert_en = true; });
  expectSpecDiff([](OpSpec& s) { s.terms[0].shift = 3; });
  expectSpecDiff([](OpSpec& s) { s.terms.push_back(DatapathTerm{.a = 0}); });

  // All four (negate, invert_en) combinations hash distinctly.
  auto flagsChecksum = [&](bool negate, bool invert_en) {
    OpSpec s = base_a;
    s.terms[0].negate = negate;
    s.terms[0].invert_en = invert_en;
    return lir::checksum(s, consts_a);
  };
  const std::array<uint64_t, 4> flag_hashes = {
      flagsChecksum(false, false),
      flagsChecksum(true, false),
      flagsChecksum(false, true),
      flagsChecksum(true, true),
  };
  for (size_t i = 0; i < flag_hashes.size(); ++i) {
    for (size_t j = i + 1; j < flag_hashes.size(); ++j) {
      EXPECT_NE(flag_hashes[i], flag_hashes[j]) << "i=" << i << " j=" << j;
    }
  }

  // OperatorPool::checksum for invalid/valid OpSpecId and OperatorKey fields.
  OperatorPool& pool = design_.operators();
  EXPECT_EQ(pool.checksum(OpSpecId::invalid(), consts_a), uint64_t{0});
  const OpSpecId id_a = pool.intern(base_a);
  EXPECT_EQ(pool.checksum(id_a, consts_a), h_base);

  const OperatorKey k0{
      .spec = id_a,
      .arch = 1,
      .generator_version = 2,
      .arch_params = 3,
  };
  const uint64_t hk0 = pool.checksum(k0, consts_a);
  auto expectKeyDiff = [&](auto&& mutate) {
    OperatorKey k = k0;
    mutate(k);
    EXPECT_NE(pool.checksum(k, consts_a), hk0);
  };
  expectKeyDiff([](OperatorKey& k) { k.arch = 2; });
  expectKeyDiff([](OperatorKey& k) { k.generator_version = 3; });
  expectKeyDiff([](OperatorKey& k) { k.arch_params = 4; });
  expectKeyDiff([&](OperatorKey& k) { k.spec = pool.intern(adderSpec(8)); });
}

TEST_F(OperatorPoolTest, ExactBoundaryAndCacheInvalidationPaths)
{
  const ModId add0 = addModule("add_a", {8, 8}, 8);
  const ModId add1 = addModule("add_b", {8, 8}, 8);
  const OperatorKey k0 = key(adderSpec(8), /*arch=*/0);
  const OperatorKey k1 = key(adderSpec(8), /*arch=*/1);
  const ModId exact_oob_mod(static_cast<uint32_t>(design_.numModules()));
  const OpSpecId exact_oob_spec(
      static_cast<uint32_t>(design_.operators().size()));

  for (const ModId bad : {exact_oob_mod, ModId::invalid()}) {
    EXPECT_EQ(design_.setOperatorImpl(bad, k0).code(),
              absl::StatusCode::kNotFound);
    EXPECT_EQ(design_.clearOperatorImpl(bad).code(),
              absl::StatusCode::kNotFound);
  }
  for (const OpSpecId bad_spec : {exact_oob_spec, OpSpecId::invalid()}) {
    EXPECT_EQ(
        design_.setOperatorImpl(add0, OperatorKey{.spec = bad_spec}).code(),
        absl::StatusCode::kInvalidArgument);
  }

  const uint64_t hash_plain = design_.module(add0).checksum(design_);
  ASSERT_TRUE(design_.setOperatorImpl(add0, k0).ok());
  const uint64_t hash_k0 = design_.module(add0).checksum(design_);
  EXPECT_NE(hash_plain, hash_k0);
  ASSERT_TRUE(design_.setOperatorImpl(add0, k1).ok());
  EXPECT_NE(hash_k0, design_.module(add0).checksum(design_));

  {
    Design::ReadOnlyScope ro(design_);
    EXPECT_EQ(design_.clearOperatorImpl(add0).code(),
              absl::StatusCode::kFailedPrecondition);
    Design::ModulesExclusiveWriteScope mod_only(design_);
    EXPECT_EQ(design_.clearOperatorImpl(add0).code(),
              absl::StatusCode::kFailedPrecondition);
  }
  EXPECT_TRUE(design_.module(add0).isOperatorImpl());

  ASSERT_TRUE(design_.removeModule(add1).ok());
  EXPECT_EQ(design_.setOperatorImpl(add1, k0).code(),
            absl::StatusCode::kFailedPrecondition);

  // Stale cache entries (out-of-range ModId or mismatched impl->key).
  design_.operators().cacheModule(k0, exact_oob_mod);
  EXPECT_FALSE(design_.findOperatorModule(k0).isValid());
  design_.operators().cacheModule(k0, add0);  // add0 carries k1, not k0
  EXPECT_FALSE(design_.findOperatorModule(k0).isValid());

  // uncacheModule removes all keys for add0 while keeping other modules.
  const ModId add2 = addModule("add_c", {8, 8}, 8);
  const OperatorKey k2 = key(adderSpec(8), /*arch=*/2);
  ASSERT_TRUE(design_.setOperatorImpl(add2, k2).ok());
  design_.operators().uncacheModule(add0);
  EXPECT_FALSE(design_.operators().findModule(k0).isValid());
  EXPECT_FALSE(design_.operators().findModule(k1).isValid());
  EXPECT_EQ(design_.operators().findModule(k2), add2);
  EXPECT_EQ(design_.operators().numCachedModules(), 1);
}

}  // namespace
}  // namespace syn::test

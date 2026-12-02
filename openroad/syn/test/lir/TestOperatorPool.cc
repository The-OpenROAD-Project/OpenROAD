// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// OperatorSpec.h, OperatorPool.h and the operator implementation records
// kept by Design and Module: interning, spec checks, the implementation
// cache, pristine tracking through edits, rebuilds and copies, and the
// port check of checkWellFormed.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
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
using ::syn::lir::OpOperand;
using ::syn::lir::OpSpec;
using ::syn::lir::OpSpecId;
using ::syn::lir::OpSpecKind;
using ::syn::lir::TableMode;

// An unsigned `width`-bit adder spec: a + b.
OpSpec adderSpec(int width)
{
  OpSpec spec;
  spec.op = Op::kAdd;
  spec.result_width = width;
  spec.operands = {OpOperand{.width = width}, OpOperand{.width = width}};
  return spec;
}

class OperatorPoolTest : public ::testing::Test
{
 protected:
  // A module "name" with inputs of `input_widths` and one `width`-bit output:
  // the kAdd of the first two inputs if both are `width` bits wide, else the
  // first input (sliced or extended to `width`).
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
      y = builder.add(Op::kCast, width, {pis[0]});
    }
    builder.addPo(design_.names().intern("y"), y);
    return addModuleOrFail(design_, std::move(builder));
  }

  OperatorKey key(const OpSpec& spec, uint16_t arch = 0)
  {
    return OperatorKey{.spec = design_.operators().intern(spec), .arch = arch};
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
};

TEST_F(OperatorPoolTest, InternDeduplicatesSpecs)
{
  OperatorPool& pool = design_.operators();
  const OpSpecId a = pool.intern(adderSpec(8));
  const OpSpecId b = pool.intern(adderSpec(8));
  OpSpec signed_spec = adderSpec(8);
  signed_spec.is_signed = true;
  const OpSpecId c = pool.intern(signed_spec);
  EXPECT_EQ(a, b);
  EXPECT_NE(a, c);
  EXPECT_EQ(pool.size(), 2u);
  EXPECT_EQ(pool.get(a), adderSpec(8));
  EXPECT_TRUE(pool.get(c).is_signed);

  // References stay valid while the pool grows.
  const OpSpec* first = &pool.get(a);
  for (int w = 9; w < 200; ++w) {
    pool.intern(adderSpec(w));
  }
  EXPECT_EQ(first, &pool.get(a));
  EXPECT_GT(pool.memoryBytes(), 0u);

  // Interning an existing spec works in read-only mode.
  Design::ReadOnlyScope read_only(design_);
  EXPECT_EQ(pool.intern(adderSpec(8)), a);
}

TEST_F(OperatorPoolTest, CheckOpSpecRejectsInconsistentSpecs)
{
  EXPECT_TRUE(checkOpSpec(adderSpec(8)).ok());

  OpSpec no_result = adderSpec(8);
  no_result.result_width = 0;
  EXPECT_FALSE(checkOpSpec(no_result).ok());

  OpSpec no_operands = adderSpec(8);
  no_operands.operands.clear();
  EXPECT_FALSE(checkOpSpec(no_operands).ok());

  OpSpec zero_width = adderSpec(8);
  zero_width.operands[1].width = 0;
  EXPECT_FALSE(checkOpSpec(zero_width).ok());

  OpSpec all_constant = adderSpec(8);
  for (OpOperand& operand : all_constant.operands) {
    operand.constant = design_.consts().internUint(8, 3);
  }
  EXPECT_FALSE(checkOpSpec(all_constant).ok());

  OpSpec single_with_terms = adderSpec(8);
  single_with_terms.terms = {DatapathTerm{.a = 0}};
  EXPECT_FALSE(checkOpSpec(single_with_terms).ok());

  // a * b - c as a datapath spec.
  OpSpec datapath;
  datapath.kind = OpSpecKind::kDatapath;
  datapath.op = Op::kAdd;
  datapath.result_width = 16;
  datapath.operands
      = {OpOperand{.width = 8}, OpOperand{.width = 8}, OpOperand{.width = 16}};
  datapath.terms
      = {DatapathTerm{.a = 0, .b = 1}, DatapathTerm{.a = 2, .negate = true}};
  EXPECT_TRUE(checkOpSpec(datapath).ok());

  OpSpec bad_term = datapath;
  bad_term.terms[0].b = 3;
  EXPECT_FALSE(checkOpSpec(bad_term).ok());

  OpSpec bad_op = datapath;
  bad_op.op = Op::kMul;
  EXPECT_FALSE(checkOpSpec(bad_op).ok());

  OpSpec no_terms = datapath;
  no_terms.terms.clear();
  EXPECT_FALSE(checkOpSpec(no_terms).ok());
}

TEST_F(OperatorPoolTest, SetOperatorImplCachesAPristineModule)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  EXPECT_FALSE(design_.module(add).isOperatorImpl());
  const OperatorKey k = key(adderSpec(8), /*arch=*/1);
  ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());

  const Module& m = design_.module(add);
  EXPECT_TRUE(m.isOperatorImpl());
  EXPECT_TRUE(m.isPristineOperator());
  ASSERT_TRUE(m.operatorImpl().has_value());
  EXPECT_EQ(m.operatorImpl()->key, k);
  EXPECT_EQ(design_.findOperatorModule(k), add);
  EXPECT_EQ(design_.operators().numCachedModules(), 1);

  OperatorKey other_arch = k;
  other_arch.arch = 2;
  EXPECT_FALSE(design_.findOperatorModule(other_arch).isValid());
  EXPECT_TRUE(checkWellFormed(design_).ok());
}

TEST_F(OperatorPoolTest, SetOperatorImplRejectsPortsThatDoNotFollowTheSpec)
{
  const ModId narrow_b = addModule("narrow_b", {8, 4}, 8);
  EXPECT_EQ(design_.setOperatorImpl(narrow_b, key(adderSpec(8))).code(),
            absl::StatusCode::kInvalidArgument);

  const ModId add = addModule("add8", {8, 8}, 8);
  OpSpec wider_result = adderSpec(8);
  wider_result.result_width = 9;
  EXPECT_FALSE(design_.setOperatorImpl(add, key(wider_result)).ok());

  OpSpec three_operands = adderSpec(8);
  three_operands.operands.push_back(OpOperand{.width = 8});
  EXPECT_FALSE(design_.setOperatorImpl(add, key(three_operands)).ok());

  EXPECT_EQ(
      design_.setOperatorImpl(add, OperatorKey{.spec = OpSpecId(999)}).code(),
      absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(design_.setOperatorImpl(ModId(999), key(adderSpec(8))).code(),
            absl::StatusCode::kNotFound);
  EXPECT_FALSE(design_.module(add).isOperatorImpl());
  EXPECT_EQ(design_.operators().numCachedModules(), 0);

  const OperatorKey k = key(adderSpec(8));
  Design::ReadOnlyScope read_only(design_);
  EXPECT_EQ(design_.setOperatorImpl(add, k).code(),
            absl::StatusCode::kFailedPrecondition);
}

TEST_F(OperatorPoolTest, AnEditKeepsTheSpecButEndsPristine)
{
  const ModId add = addModule("add8", {8, 8}, 8);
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

  // Setting the record again makes the module the pristine implementation.
  ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());
  EXPECT_TRUE(design_.module(add).isPristineOperator());
  EXPECT_EQ(design_.findOperatorModule(k), add);
}

TEST_F(OperatorPoolTest, ARebuildKeepsTheRecordButEndsPristine)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  const OperatorKey k = key(adderSpec(8));
  ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());

  const Module& src = design_.module(add);
  ModuleBuilder builder(src);
  for (const ObjId obj : src.objects()) {
    std::vector<ObjId> fanins;
    for (const ObjId fanin : src.fanins(obj)) {
      fanins.push_back(builder.copyOf(fanin));
    }
    builder.copy(obj, fanins);
  }
  ASSERT_TRUE(std::move(builder).install(design_, add).ok());

  const Module& m = design_.module(add);
  ASSERT_TRUE(m.operatorImpl().has_value());
  EXPECT_EQ(m.operatorImpl()->key, k);
  EXPECT_FALSE(m.isPristineOperator());
  EXPECT_FALSE(design_.findOperatorModule(k).isValid());
}

// The same through finish() and replaceModule(): the rebuilt module starts
// at revision 1, the revision the record was set at, so only the revision
// bump in replaceModule() ends its pristine state.
TEST_F(OperatorPoolTest, AReplacementKeepsTheRecordButEndsPristine)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  const OperatorKey k = key(adderSpec(8));
  ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());

  const Module& src = design_.module(add);
  ModuleBuilder builder(src);
  for (const ObjId obj : src.objects()) {
    std::vector<ObjId> fanins;
    for (const ObjId fanin : src.fanins(obj)) {
      fanins.push_back(builder.copyOf(fanin));
    }
    builder.copy(obj, fanins);
  }
  absl::StatusOr<Module> rebuilt = std::move(builder).finish();
  ASSERT_TRUE(rebuilt.ok()) << rebuilt.status();
  ASSERT_EQ(rebuilt->revision(), src.revision());
  ASSERT_TRUE(design_.replaceModule(add, *std::move(rebuilt)).ok());

  const Module& m = design_.module(add);
  ASSERT_TRUE(m.operatorImpl().has_value());
  EXPECT_EQ(m.operatorImpl()->key, k);
  EXPECT_FALSE(m.isPristineOperator());
  EXPECT_FALSE(design_.findOperatorModule(k).isValid());
}

TEST_F(OperatorPoolTest, CopiesKeepTheSourcePristineState)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  const OperatorKey k = key(adderSpec(8));
  ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());

  const absl::StatusOr<ModId> copy
      = design_.copyModule(add, design_.names().intern("add8_u1"));
  ASSERT_TRUE(copy.ok());
  const Module& copy_module = design_.module(*copy);
  ASSERT_TRUE(copy_module.operatorImpl().has_value());
  EXPECT_EQ(copy_module.operatorImpl()->key, k);
  EXPECT_TRUE(design_.module(*copy).isPristineOperator());
  // The cache keeps the canonical module.
  EXPECT_EQ(design_.findOperatorModule(k), add);

  {
    Editor editor(design_.module(add));
    editor.add(Op::kNot, 8, {design_.module(add).inputs()[0]});
  }
  const absl::StatusOr<ModId> copy_of_edited
      = design_.copyModule(add, design_.names().intern("add8_u2"));
  ASSERT_TRUE(copy_of_edited.ok());
  const Module& m = design_.module(*copy_of_edited);
  EXPECT_EQ(m.revision(), 0);
  ASSERT_TRUE(m.operatorImpl().has_value());
  EXPECT_TRUE(m.operatorImpl()->modified);
  EXPECT_FALSE(m.isPristineOperator());
}

TEST_F(OperatorPoolTest, ClearOperatorImplDropsTheRecordAndTheCacheEntry)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  const OperatorKey k = key(adderSpec(8));
  ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());
  ASSERT_TRUE(design_.clearOperatorImpl(add).ok());
  EXPECT_FALSE(design_.module(add).isOperatorImpl());
  EXPECT_FALSE(design_.findOperatorModule(k).isValid());
  EXPECT_EQ(design_.operators().numCachedModules(), 0);
}

TEST_F(OperatorPoolTest, ReassigningARecordReplacesTheOldCacheEntry)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  const OperatorKey ripple = key(adderSpec(8), 0);
  const OperatorKey other = key(adderSpec(8), 1);
  ASSERT_TRUE(design_.setOperatorImpl(add, ripple).ok());
  ASSERT_TRUE(design_.setOperatorImpl(add, other).ok());
  EXPECT_FALSE(design_.findOperatorModule(ripple).isValid());
  EXPECT_EQ(design_.findOperatorModule(other), add);
  EXPECT_EQ(design_.operators().numCachedModules(), 1);
}

TEST_F(OperatorPoolTest, ConstantOperandsAreNotPorts)
{
  // a + 5: one 8-bit input.
  OpSpec spec = adderSpec(8);
  spec.operands[1].constant = design_.consts().internUint(8, 5);
  EXPECT_EQ(numInputPorts(spec), 1);
  const ModId add_const = addModule("add_const", {8}, 8);
  EXPECT_TRUE(design_.setOperatorImpl(add_const, key(spec)).ok());

  OpSpec wrong_width = adderSpec(8);
  wrong_width.operands[1].constant = design_.consts().internUint(16, 5);
  const absl::Status status
      = checkOperatorInterface(design_, design_.module(add_const), wrong_width);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
}

TEST_F(OperatorPoolTest, RemovingAModuleDropsItsCacheEntries)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  const OperatorKey k = key(adderSpec(8));
  ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());
  ASSERT_TRUE(design_.removeModule(add).ok());
  EXPECT_FALSE(design_.findOperatorModule(k).isValid());
  EXPECT_EQ(design_.operators().numCachedModules(), 0);
  EXPECT_FALSE(design_.module(add).isOperatorImpl());
}

// Removing an implementation drops its cache entry, so it needs a writable
// pool; with only the modules writable the call fails and changes nothing.
TEST_F(OperatorPoolTest, RemovingAnImplementationNeedsAWritablePool)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  const OperatorKey k = key(adderSpec(8));
  ASSERT_TRUE(design_.setOperatorImpl(add, k).ok());
  {
    Design::ReadOnlyScope read_only(design_);
    Design::ModulesExclusiveWriteScope modules_write(design_);
    ASSERT_TRUE(design_.isPoolsReadOnly());
    EXPECT_EQ(design_.removeModule(add).code(),
              absl::StatusCode::kFailedPrecondition);
    EXPECT_FALSE(design_.module(add).isRemoved());
    EXPECT_TRUE(design_.module(add).isOperatorImpl());
    EXPECT_EQ(design_.findModule("add8"), add);
    EXPECT_EQ(design_.findOperatorModule(k), add);
    EXPECT_EQ(design_.operators().numCachedModules(), 1);
  }
  ASSERT_TRUE(design_.removeModule(add).ok());
  EXPECT_TRUE(design_.module(add).isRemoved());
  EXPECT_FALSE(design_.findOperatorModule(k).isValid());
  EXPECT_EQ(design_.operators().numCachedModules(), 0);
}

TEST_F(OperatorPoolTest, CheckOperatorInterfaceReportsMismatches)
{
  const ModId add = addModule("add8", {8, 8}, 8);
  const Module& m = design_.module(add);
  EXPECT_TRUE(checkOperatorInterface(design_, m, adderSpec(8)).ok());
  EXPECT_FALSE(checkOperatorInterface(design_, m, adderSpec(4)).ok());

  OpSpec eq;
  eq.op = Op::kEq;
  eq.result_width = 1;
  eq.operands = {OpOperand{.width = 8}, OpOperand{.width = 8}};
  EXPECT_FALSE(checkOperatorInterface(design_, m, eq).ok());
}

// Run under TSan. Every thread interns the same specs in its own order; all
// agree on the ids and each spec is stored once.
TEST(OperatorPoolConcurrencyTest, ConcurrentInterningAgrees)
{
  constexpr int kThreads = 8;
  constexpr int kSpecs = 2000;
  OperatorPool pool;
  pool.setMode(TableMode::kConcurrentWrite);
  std::vector<std::vector<OpSpecId>> ids(kThreads);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int k = 0; k < kSpecs; ++k) {
        const int width = 1 + (k * 7919 + t * 104729) % kSpecs;
        ids[t].push_back(pool.intern(adderSpec(width)));
        // Reads interleave with the other threads' writes.
        ASSERT_EQ(pool.get(ids[t].back()).result_width, width);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  pool.setMode(TableMode::kReadOnly);
  EXPECT_EQ(pool.size(), static_cast<size_t>(kSpecs));
  for (int t = 0; t < kThreads; ++t) {
    for (int k = 0; k < kSpecs; ++k) {
      const int width = 1 + (k * 7919 + t * 104729) % kSpecs;
      ASSERT_EQ(pool.intern(adderSpec(width)), ids[t][k]);
    }
  }
}

}  // namespace
}  // namespace syn::test

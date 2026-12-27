// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/ModuleEditObserver.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/Traversal.h"
#include "syn/lir/TriTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::acyclicTopologicalOrder;
using ::syn::lir::BitRange;
using ::syn::lir::checkWellFormed;
using ::syn::lir::ConstId;
using ::syn::lir::ConstPool;
using ::syn::lir::ConstView;
using ::syn::lir::Design;
using ::syn::lir::IdRemap;
using ::syn::lir::kFaninCountEscape;
using ::syn::lir::kObjIdBits;
using ::syn::lir::LogicValue;
using ::syn::lir::loopPairDriver;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleAttributes;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::ModuleEditObserver;
using ::syn::lir::NameId;
using ::syn::lir::NameInterner;
using ::syn::lir::ObjAttributes;
using ::syn::lir::ObjId;
using ::syn::lir::ObjIndex;
using ::syn::lir::ObjRecord;
using ::syn::lir::Op;
using ::syn::lir::opName;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::RegInit;
using ::syn::lir::RegOutput;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::SourceLoc;
using ::syn::lir::TableMode;

// A fresh port name id: every call returns a new one. The builder only
// checks that port names are valid and distinct.
NameId pn()
{
  static uint32_t next = 1000;
  return NameId(next++);
}

using ::testing::ElementsAre;
using ::testing::HasSubstr;

Module finishOrDie(ModuleBuilder&& builder)
{
  absl::StatusOr<Module> module = std::move(builder).finish();
  EXPECT_TRUE(module.ok()) << module.status();
  return module.ok() ? *std::move(module) : Module();
}

std::string finishError(ModuleBuilder&& builder)
{
  absl::StatusOr<Module> module = std::move(builder).finish();
  EXPECT_FALSE(module.ok());
  return module.ok() ? "" : std::string(module.status().message());
}

// A rebuild of `src` with every object copied. `src` must be ordered and have
// no dead objects.
ModuleBuilder copyAll(const Module& src)
{
  ModuleBuilder rb(src);
  std::vector<ObjId> fanins;
  for (const ObjId id : src.objects()) {
    fanins.clear();
    for (const ObjId fanin : src.fanins(id)) {
      fanins.push_back(rb.copyOf(fanin));
    }
    rb.copy(id, fanins);
  }
  return rb;
}

// The object capacities of a module and of its builder follow the id width.
TEST(ModuleBuilderTest, CapacityFollowsObjectIdWidth)
{
  EXPECT_EQ(sizeof(ObjRecord), kObjIdBits == 64 ? 24u : 16u);
  EXPECT_EQ(Module::kMaxObjects, ObjId::kInvalidValue);
  EXPECT_EQ(ModuleBuilder::kMaxObjects, (ObjIndex{1} << (kObjIdBits - 1u)) - 1);
}

TEST(ModuleBuilderTest, EmptyModule)
{
  ModuleBuilder builder(NameId(7));
  const Module module = finishOrDie(std::move(builder));
  EXPECT_EQ(module.size(), 0u);
  EXPECT_EQ(module.name(), NameId(7));
  EXPECT_TRUE(module.isOrdered());
  EXPECT_EQ(module.revision(), 1);
}

TEST(ModuleBuilderTest, CombinationalModule)
{
  ModuleBuilder builder;
  const ObjId a = builder.addPi(pn(), 8);
  const ObjId b = builder.addPi(pn(), 8);
  const ObjId sum = builder.add(Op::kAdd, 8, {a, b});
  const ObjId lt = builder.add(Op::kSlt, 1, {a, b});
  const ObjId y = builder.addPo(pn(), sum);
  const ObjId z = builder.addPo(pn(), lt);
  builder.setModuleAttributes({.dont_touch = true});
  const Module module = finishOrDie(std::move(builder));

  EXPECT_EQ(module.size(), 6u);
  EXPECT_THAT(module.inputs(), ElementsAre(a, b));
  EXPECT_THAT(module.outputs(), ElementsAre(y, z));
  EXPECT_EQ(module.portIndex(a), 0);
  EXPECT_EQ(module.portIndex(b), 1);
  EXPECT_EQ(module.portIndex(z), 1);
  EXPECT_EQ(module.op(sum), Op::kAdd);
  EXPECT_EQ(module.op(lt), Op::kSlt);
  EXPECT_EQ(module.width(sum), 8);
  EXPECT_EQ(module.width(lt), 1);
  EXPECT_EQ(module.width(z), 1);
  EXPECT_THAT(module.fanins(sum), ElementsAre(a, b));
  EXPECT_EQ(module.fanin(y, 0), sum);
  EXPECT_EQ(module.faninCount(a), 0);
  EXPECT_FALSE(module.isDead(sum));
  EXPECT_TRUE(module.attributes() == ModuleAttributes{.dont_touch = true});
  EXPECT_TRUE(module.isOrdered());  // computed by finish()

  std::vector<ObjId> ids;
  for (const ObjId id : module.objects()) {
    ids.push_back(id);
  }
  EXPECT_THAT(ids, ElementsAre(a, b, sum, lt, y, z));
  EXPECT_GE(module.memoryBytes(), 6 * sizeof(ObjRecord));
}

TEST(ModuleBuilderTest, SignedAndUnsignedOpsStayDistinct)
{
  ModuleBuilder builder;
  const ObjId a = builder.addPi(pn(), 8);
  const ObjId b = builder.addPi(pn(), 8);
  const ObjId sum = builder.add(Op::kAdd, 8, {a, b});
  const ObjId conj = builder.add(Op::kAnd, 8, {a, b});
  const ObjId wide = builder.add(Op::kSext, 16, {a});
  const ObjId shr = builder.add(Op::kAshr, 8, {a, b});
  builder.addPo(pn(), sum);
  builder.addPo(pn(), conj);
  builder.addPo(pn(), wide);
  builder.addPo(pn(), shr);
  const Module module = finishOrDie(std::move(builder));

  EXPECT_EQ(module.op(sum), Op::kAdd);
  EXPECT_EQ(module.op(conj), Op::kAnd);
  EXPECT_EQ(module.op(wide), Op::kSext);
  EXPECT_EQ(module.op(shr), Op::kAshr);
}

TEST(ModuleBuilderTest, PlaceholderForwardReference)
{
  ModuleBuilder builder;
  const ObjId p = builder.addPlaceholder(4);
  EXPECT_TRUE(ModuleBuilder::isPlaceholder(p));
  EXPECT_EQ(builder.width(p), 4);
  const ObjId n = builder.add(Op::kNot, 4, {p});
  const ObjId po = builder.addPo(pn(), n);
  const ObjId x = builder.addPi(pn(), 4);
  builder.drivePlaceholder(p, x);
  const Module module = finishOrDie(std::move(builder));

  EXPECT_EQ(module.fanin(n, 0), x);
  EXPECT_EQ(module.fanin(po, 0), n);
  EXPECT_FALSE(module.isOrdered());  // x comes after its reader
}

TEST(ModuleBuilderTest, PlaceholderChain)
{
  ModuleBuilder builder;
  const ObjId p1 = builder.addPlaceholder(2);
  const ObjId p2 = builder.addPlaceholder(2);
  const ObjId po = builder.addPo(pn(), p1);
  builder.drivePlaceholder(p1, p2);
  const ObjId x = builder.addPi(pn(), 2);
  builder.drivePlaceholder(p2, x);
  const Module module = finishOrDie(std::move(builder));
  EXPECT_EQ(module.fanin(po, 0), x);
}

TEST(ModuleBuilderTest, RegisterPairIsLinkedAndOrdered)
{
  ModuleBuilder builder;
  const ObjId clk = builder.addPi(pn(), 1);
  const ObjId q = builder.addRegisterOut(4, RegClassId(3));
  const ObjId one = builder.addConst(4, 1);
  const ObjId next = builder.add(Op::kAdd, 4, {q, one});
  const ObjId d = builder.addRegisterIn(q, {next, clk});
  builder.addPo(pn(), q);
  const Module module = finishOrDie(std::move(builder));

  EXPECT_EQ(module.op(q), Op::kRegOut);
  EXPECT_EQ(module.op(d), Op::kRegIn);
  EXPECT_EQ(module.stateIn(q), d);
  EXPECT_EQ(module.stateOut(d), q);
  EXPECT_EQ(module.regClassId(q), RegClassId(3));
  EXPECT_EQ(module.width(d), 4);
  EXPECT_THAT(module.fanins(d), ElementsAre(next, clk));
  // The RegOut -> RegIn link points forward, but it is not a fanin, so it
  // does not break the order.
  EXPECT_EQ(module.faninCount(q), 0);
  EXPECT_TRUE(module.fanins(q).empty());
  EXPECT_TRUE(module.isOrdered());
}

TEST(ModuleBuilderTest, EscapedFaninCount)
{
  constexpr int kBits = 70000;
  ModuleBuilder builder;
  const ObjId bit = builder.addPi(pn(), 1);
  const std::vector<ObjId> bits(kBits, bit);
  const ObjId wide = builder.add(Op::kConcat, kBits, bits);
  const ObjId after = builder.add(Op::kNot, 1, {bit});
  const Module module = finishOrDie(std::move(builder));

  EXPECT_EQ(module.record(wide).fanin_count, kFaninCountEscape);
  EXPECT_EQ(module.faninCount(wide), kBits);
  EXPECT_EQ(std::ssize(module.fanins(wide)), kBits);
  EXPECT_EQ(module.fanin(wide, kBits - 1), bit);
  EXPECT_THAT(module.fanins(after), ElementsAre(bit));
  EXPECT_EQ(module.faninArenaSize(),
            static_cast<size_t>(kBits) + 2);  // header + fanins + 1
}

TEST(ModuleBuilderTest, SmallConstantsAreInline)
{
  ModuleBuilder b;
  const ObjId byte = b.addConst(8, 0x1A5);         // bit 8 is dropped
  const ObjId x1 = b.addConst(4, 0b1001, 0b0010);  // 4'b10x1
  const ObjId all_x
      = b.addConst(32, 0, 0xFFFFFFFF);  // x_mask fills fanin_begin
  // A placeholder makes finish() rewrite fanins across every record.
  const ObjId p = b.addPlaceholder(32);
  const ObjId inv = b.add(Op::kNot, 32, {p});
  b.drivePlaceholder(p, all_x);
  const Module m = finishOrDie(std::move(b));

  const ConstPool pool;  // never used by inline constants
  for (const ObjId k : {byte, x1, all_x}) {
    EXPECT_EQ(m.op(k), Op::kConst);
    EXPECT_TRUE(m.isInlineConst(k));
    EXPECT_EQ(m.faninCount(k), 0);
    EXPECT_TRUE(m.fanins(k).empty());
  }
  EXPECT_EQ(m.constValue(byte, pool).toUint64(), uint64_t{0xA5});
  EXPECT_EQ(m.constValue(x1, pool).toString(), "4'b10x1");
  EXPECT_TRUE(m.constValue(all_x, pool).isFill(LogicValue::kX));
  EXPECT_THAT(m.fanins(inv), ElementsAre(all_x));
  EXPECT_TRUE(m.isOrdered());
  EXPECT_EQ(pool.size(), 0u);
}

TEST(ModuleBuilderTest, AddConstFromThePoolPicksInlineOrPooled)
{
  ConstPool pool;
  pool.setMode(TableMode::kExclusiveWrite);
  const ConstId narrow_id = pool.internUint(16, 7);
  const ConstId wide_id = pool.internFill(100, LogicValue::kX);
  pool.setMode(TableMode::kReadOnly);  // adding existing values is a lookup

  ModuleBuilder b;
  const ObjId narrow = b.addConst(pool.get(narrow_id), pool);
  const ObjId wide = b.addConst(pool.get(wide_id), pool);
  const Module m = finishOrDie(std::move(b));

  EXPECT_TRUE(m.isInlineConst(narrow));
  EXPECT_EQ(m.constValue(narrow, pool).toUint64(), uint64_t{7});
  EXPECT_FALSE(m.isInlineConst(wide));
  EXPECT_EQ(m.data(wide), wide_id.rawIndex());
  EXPECT_EQ(m.constValue(wide, pool).width(), 100);
  EXPECT_TRUE(m.constValue(wide, pool).isFill(LogicValue::kX));
  EXPECT_EQ(pool.size(), 2u);
}

// With the pools read-only, a rebuild that needs a new pooled constant
// (directly or as a register's initial state) fails with FailedPrecondition
// and leaves the module unchanged, in every build mode.
TEST(ModuleBuilderTest, NewPooledValueInAReadOnlyPoolFails)
{
  Design design;
  const Design::ExclusiveWriteScope write(design);
  ModId id;
  ObjId q;
  {
    ModuleBuilder b(design.names().intern("m"));
    const ObjId clk = b.addPi(design.names().intern("clk"), 1);
    const ObjId a = b.addPi(design.names().intern("a"), 64);
    q = b.addRegisterOut(
        64,
        b.regClasses().intern(RegClass::generic(
            RegFlags(),
            regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock))));
    b.addRegisterIn(q, {a, clk});
    b.addPo(design.names().intern("y"), q);
    id = *design.addModule(finishOrDie(std::move(b)));
  }
  const Module& m = design.module(id);
  const int64_t revision = m.revision();
  const ObjIndex size = m.size();

  const Design::PoolsReadOnlyScope read_only(design);
  const std::array<uint64_t, 2> words = {0x123456789, 0};  // bits, x_mask
  const ConstView fresh(64, words.data());
  const auto withFreshInit = [&](ModuleBuilder& b) {
    return b.regClasses().intern(
        b.regClasses()
            .get(m.regClassId(q))
            .withInit(RegInit::fromConst(fresh, design.consts())));
  };
  const std::vector<std::function<void(ModuleBuilder&)>> edits = {
      [&](ModuleBuilder& b) {
        EXPECT_FALSE(b.addConst(fresh, design.consts()).isValid());
      },
      [&](ModuleBuilder& b) {
        EXPECT_FALSE(b.addRegisterOut(64, withFreshInit(b)).isValid());
      },
      [&](ModuleBuilder& b) {
        const ObjId copy = b.copy(q, std::span<const ObjId>());
        b.setRegisterClass(copy, withFreshInit(b));
      },
  };
  for (const auto& edit : edits) {
    ModuleBuilder b(m);
    edit(b);
    EXPECT_FALSE(b.ok());
    EXPECT_FALSE(b.add(Op::kNot, 1, {b.input(0)}).isValid());  // a no-op
    const absl::StatusOr<IdRemap> remap = std::move(b).install(design, id);
    EXPECT_EQ(remap.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(remap.status().message(),
                HasSubstr("constant pool is read-only"));
  }
  EXPECT_EQ(m.revision(), revision);
  EXPECT_EQ(m.size(), size);
  EXPECT_EQ(design.consts().size(), 0u);
}

TEST(ModuleBuilderTest, InlineConstantsStopAt32Bits)
{
  ModuleBuilder b;
  EXPECT_TRUE(b.addConst(32, 0xFFFFFFFF).isValid());
  b.addConst(33, 1);
  EXPECT_THAT(finishError(std::move(b)), HasSubstr("pass a ConstPool"));
}

TEST(ModuleBuilderTest, RejectsForwardReferenceWithoutPlaceholder)
{
  ModuleBuilder builder;
  builder.add(Op::kNot, 1, {ObjId(5)});
  EXPECT_FALSE(builder.ok());
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("placeholder"));
}

TEST(ModuleBuilderTest, RejectsOpsWithDedicatedMethods)
{
  for (const Op op : {
           Op::kPi,
           Op::kPo,
           Op::kConst,
           Op::kRegOut,
           Op::kRegIn,
           Op::kLoopOut,
           Op::kLoopIn,
           Op::kMemRead,
       }) {
    ModuleBuilder builder;
    builder.add(op, 1, {});
    EXPECT_THAT(finishError(std::move(builder)), HasSubstr(opName(op)));
  }
}

TEST(ModuleBuilderTest, RejectsUnresolvedPlaceholder)
{
  ModuleBuilder builder;
  builder.addPo(pn(), builder.addPlaceholder(1));
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("never resolved"));
}

TEST(ModuleBuilderTest, RejectsWidthMismatch)
{
  ModuleBuilder builder;
  const ObjId p = builder.addPlaceholder(4);
  builder.drivePlaceholder(p, builder.addPi(pn(), 3));
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("width"));
}

TEST(ModuleBuilderTest, RejectsDoubleResolve)
{
  ModuleBuilder builder;
  const ObjId p = builder.addPlaceholder(1);
  builder.drivePlaceholder(p, builder.addPi(pn(), 1));
  builder.drivePlaceholder(p, builder.addPi(pn(), 1));
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("already resolved"));
}

TEST(ModuleBuilderTest, RejectsPlaceholderCycle)
{
  ModuleBuilder builder;
  const ObjId p1 = builder.addPlaceholder(1);
  const ObjId p2 = builder.addPlaceholder(1);
  builder.drivePlaceholder(p1, p2);
  builder.drivePlaceholder(p2, p1);
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("cycle"));
}

TEST(ModuleBuilderTest, RejectsRegisterWithoutInput)
{
  ModuleBuilder builder;
  builder.addRegisterOut(1, RegClassId(0));
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("have no input"));
}

TEST(ModuleBuilderTest, RejectsSecondRegisterInput)
{
  ModuleBuilder builder;
  const ObjId clk = builder.addPi(pn(), 1);
  const ObjId q = builder.addRegisterOut(1, RegClassId(0));
  builder.addRegisterIn(q, {q, clk});
  builder.addRegisterIn(q, {q, clk});
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("already has"));
}

TEST(ModuleBuilderTest, LoopPairIsLinkedAndOrdered)
{
  ModuleBuilder builder;
  const ObjId a = builder.addPi(pn(), 4);
  const ObjId out = builder.addLoopOut(4);
  const ObjId x = builder.add(Op::kXor, 4, {a, out});
  const ObjId in = builder.addLoopIn(out, x);
  builder.addPo(pn(), x);
  const Module module = finishOrDie(std::move(builder));

  EXPECT_EQ(module.op(out), Op::kLoopOut);
  EXPECT_EQ(module.op(in), Op::kLoopIn);
  EXPECT_EQ(module.stateIn(out), in);
  EXPECT_EQ(module.stateOut(in), out);
  EXPECT_EQ(module.faninCount(out), 0);
  EXPECT_TRUE(module.fanins(out).empty());
  EXPECT_EQ(module.data(out), 0u);
  EXPECT_THAT(module.fanins(in), ElementsAre(x));
  EXPECT_EQ(module.width(in), 4);
  EXPECT_TRUE(module.isOrdered());
}

TEST(ModuleBuilderTest, RejectsBadLoopPairs)
{
  {
    ModuleBuilder b;
    b.addLoopOut(1);
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("have no input"));
  }
  {
    ModuleBuilder b;
    const ObjId out = b.addLoopOut(2);
    b.addLoopIn(out, b.addPi(pn(), 3));
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("width"));
  }
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(pn(), 1);
    const ObjId out = b.addLoopOut(1);
    b.addLoopIn(out, a);
    b.addLoopIn(out, a);
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("already has"));
  }
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(pn(), 1);
    b.addLoopIn(a, a);
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("not a loop output"));
  }
}

TEST(ModuleBuilderTest, CopiesLoopPairs)
{
  ModuleBuilder src_builder;
  const ObjId a = src_builder.addPi(pn(), 4);
  const ObjId out = src_builder.addLoopOut(4);
  const ObjId x = src_builder.add(Op::kXor, 4, {a, out});
  const ObjId in = src_builder.addLoopIn(out, x);
  src_builder.addPo(pn(), x);
  const Module src = finishOrDie(std::move(src_builder));

  ModuleBuilder b(src);
  std::vector<ObjId> map(src.size());
  for (const ObjId obj : src.objects()) {
    std::vector<ObjId> fanins;
    for (const ObjId f : src.fanins(obj)) {
      fanins.push_back(map[f.value()]);
    }
    map[obj.value()] = b.copy(obj, fanins);
  }
  const Module m = finishOrDie(std::move(b));
  const ObjId new_out = map[out.value()];
  const ObjId new_in = map[in.value()];
  EXPECT_EQ(m.op(new_out), Op::kLoopOut);
  EXPECT_EQ(m.stateIn(new_out), new_in);
  EXPECT_EQ(m.stateOut(new_in), new_out);
  EXPECT_TRUE(m.fanins(new_out).empty());
  EXPECT_THAT(m.fanins(new_in), ElementsAre(map[x.value()]));
  EXPECT_TRUE(m.isOrdered());
}

// Net attributes on placeholders: a register driver keeps them; the net of
// an adder gets one kBuf (for both of its entries), which its readers and
// its alias read, but not the adder's other readers. An alias with its own
// attributes (added first) gets its own kBuf, reading the net's.
TEST(ModuleBuilderTest, NetAttributesGoOnTheDriverOrOnABuf)
{
  constexpr ObjAttributes kKeep = ObjAttributes().setKeepValue();
  constexpr ObjAttributes kFrozen = ObjAttributes().setFrozen();
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(), 4);
  const ObjId clk = b.addPi(pn(), 1);
  const ObjId sum = b.add(Op::kAdd, 4, {a, a});
  const ObjId s = b.addPlaceholder(4);
  const ObjId alias = b.addPlaceholder(4);
  const ObjId named = b.addPlaceholder(4);
  b.drivePlaceholder(named, s);
  b.addObjAttributes(named, kFrozen);
  b.drivePlaceholder(s, sum);
  b.addObjAttributes(s, kKeep);
  b.addObjAttributes(s, kFrozen);
  b.drivePlaceholder(alias, s);
  const RegClassId flop = b.regClasses().intern(RegClass::generic(
      RegFlags(),
      regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  const ObjId q = b.addRegisterOut(4, flop);
  b.addRegisterIn(q, {a, clk});
  const ObjId r = b.addPlaceholder(4);
  b.drivePlaceholder(r, q);
  b.addObjAttributes(r, kKeep);
  const ObjId y_net = b.addPo(pn(), s);
  const ObjId y_alias = b.addPo(pn(), alias);
  const ObjId y_named = b.addPo(pn(), named);
  const ObjId y_sum = b.addPo(pn(), sum);
  const ObjId y_reg = b.addPo(pn(), r);
  const Module m = finishOrDie(std::move(b));

  const ObjId net = m.fanin(y_net, 0);
  ASSERT_EQ(m.op(net), Op::kBuf);
  EXPECT_THAT(m.fanins(net), ElementsAre(sum));
  EXPECT_EQ(m.objAttributes(net), ObjAttributes(kKeep).setFrozen());
  EXPECT_FALSE(m.objAttributes(sum).any());
  EXPECT_EQ(m.fanin(y_alias, 0), net);
  const ObjId named_net = m.fanin(y_named, 0);
  ASSERT_EQ(m.op(named_net), Op::kBuf);
  EXPECT_THAT(m.fanins(named_net), ElementsAre(net));
  EXPECT_EQ(m.objAttributes(named_net), kFrozen);
  EXPECT_EQ(m.fanin(y_sum, 0), sum);
  EXPECT_EQ(m.fanin(y_reg, 0), q);
  EXPECT_EQ(m.objAttributes(q), kKeep);
  int bufs = 0;
  for (const ObjId obj : m.objects()) {
    bufs += m.op(obj) == Op::kBuf ? 1 : 0;
  }
  EXPECT_EQ(bufs, 2);
}

// A net driven in pieces: each piece's driver takes the net's attributes
// as a whole driver would (registers directly, logic and another net through
// a kBuf), and the kConcat carries none.
TEST(ModuleBuilderTest, NetAttributesGoOnEachPieceOfANet)
{
  constexpr ObjAttributes kFrozen = ObjAttributes().setFrozen();
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(), 2);
  const ObjId clk = b.addPi(pn(), 1);
  const RegClassId flop = b.regClasses().intern(RegClass::generic(
      RegFlags(),
      regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  const ObjId q = b.addRegisterOut(2, flop);
  b.addRegisterIn(q, {a, clk});
  const ObjId inv = b.add(Op::kNot, 2, {a});
  const ObjId other = b.addPlaceholder(2);
  b.drivePlaceholder(other, a);
  const ObjId w = b.addPlaceholder(6);
  b.addObjAttributes(w, kFrozen);
  b.drivePlaceholder(w, 0, q);
  b.drivePlaceholder(w, 2, inv);
  b.drivePlaceholder(w, 4, other);
  const ObjId y = b.addPo(pn(), w);
  const Module m = finishOrDie(std::move(b));

  const ObjId cat = m.fanin(y, 0);
  ASSERT_EQ(m.op(cat), Op::kConcat);
  EXPECT_FALSE(m.objAttributes(cat).any());
  EXPECT_EQ(m.fanin(cat, 0), q);
  EXPECT_EQ(m.objAttributes(q), kFrozen);
  for (const auto& [k, driver] : {std::pair{1, inv}, std::pair{2, a}}) {
    const ObjId buf = m.fanin(cat, k);
    ASSERT_EQ(m.op(buf), Op::kBuf);
    EXPECT_THAT(m.fanins(buf), ElementsAre(driver));
    EXPECT_EQ(m.objAttributes(buf), kFrozen);
  }
  EXPECT_FALSE(m.objAttributes(inv).any());
  EXPECT_FALSE(m.objAttributes(a).any());
}

// Undriven placeholders (and undriven gaps in piecewise placeholders) keep
// their attributes through a kBuf when allow_undriven is set, even if
// nothing reads them.
TEST(ModuleBuilderTest, NetAttributesSurviveOnUndrivenPlaceholders)
{
  constexpr ObjAttributes kFrozen = ObjAttributes().setFrozen();
  constexpr ObjAttributes kKeep = ObjAttributes().setKeepValue();
  ModuleBuilder b;
  b.setAllowUndriven(true);
  const ObjId a = b.addPi(pn(), 2);
  const ObjId whole = b.addPlaceholder(3);
  const NameId whole_name = pn();
  b.setNetName(whole, whole_name);
  b.addObjAttributes(whole, kFrozen);
  const ObjId unref = b.addPlaceholder(5);
  const NameId unref_name = pn();
  b.setNetName(unref, unref_name);
  b.addObjAttributes(unref, kKeep);
  const ObjId partial = b.addPlaceholder(8);
  b.addObjAttributes(partial, kFrozen);
  b.drivePlaceholder(partial, 2, a);
  const ObjId po_whole = b.addPo(pn(), whole);
  const ObjId po_partial = b.addPo(pn(), partial);
  const Module m = finishOrDie(std::move(b));

  const ObjId whole_buf = m.fanin(po_whole, 0);
  ASSERT_EQ(m.op(whole_buf), Op::kBuf);
  EXPECT_EQ(m.objAttributes(whole_buf), kFrozen);
  EXPECT_EQ(m.netName(whole_buf), whole_name);
  const ObjId whole_u = m.fanin(whole_buf, 0);
  EXPECT_EQ(m.op(whole_u), Op::kUndriven);
  EXPECT_EQ(m.width(whole_u), 3);
  EXPECT_FALSE(m.objAttributes(whole_u).any());

  ObjId unref_buf;
  for (const ObjId obj : m.objects()) {
    if (m.netName(obj) == unref_name) {
      unref_buf = obj;
    }
  }
  ASSERT_TRUE(unref_buf.isValid());
  ASSERT_EQ(m.op(unref_buf), Op::kBuf);
  EXPECT_EQ(m.objAttributes(unref_buf), kKeep);
  EXPECT_EQ(m.op(m.fanin(unref_buf, 0)), Op::kUndriven);
  EXPECT_EQ(m.width(m.fanin(unref_buf, 0)), 5);

  const ObjId cat = m.fanin(po_partial, 0);
  ASSERT_EQ(m.op(cat), Op::kConcat);
  EXPECT_FALSE(m.objAttributes(cat).any());
  ASSERT_EQ(m.faninCount(cat), 3);
  EXPECT_EQ(m.fanin(cat, 1), a);
  EXPECT_EQ(m.objAttributes(a), kFrozen);
  for (const auto& [k, gap_width] : {std::pair{0, 2}, std::pair{2, 4}}) {
    const ObjId buf = m.fanin(cat, k);
    ASSERT_EQ(m.op(buf), Op::kBuf);
    EXPECT_EQ(m.objAttributes(buf), kFrozen);
    EXPECT_EQ(m.op(m.fanin(buf, 0)), Op::kUndriven);
    EXPECT_EQ(m.width(m.fanin(buf, 0)), gap_width);
    EXPECT_FALSE(m.objAttributes(m.fanin(buf, 0)).any());
  }
}

// A module with one object of each op that has a typed accessor
// (Module.h). Instance and truth-table ids are not checked by finish().
struct AccessorFixture
{
  Module m;
  ObjId clk, a, slice, rep, inst, out1, lut, q, qn, d, loop, loop_in, y;
  RegClassId flop;
};

AccessorFixture accessorFixture()
{
  AccessorFixture f;
  ModuleBuilder b;
  f.clk = b.addPi(pn(), 1);
  f.a = b.addPi(pn(), 8);
  f.slice = b.add(Op::kSlice, 3, {f.a}, 2);
  f.rep = b.add(Op::kReplicate, 6, {f.slice}, 2);
  f.inst = b.add(Op::kInst, 0, {f.a}, 5);
  f.out1 = b.add(Op::kFan, 8, {f.inst}, 1);
  f.lut = b.add(Op::kLut, 1, {f.clk}, 9);
  f.flop = b.regClasses().intern(RegClass::generic(
      RegFlags(),
      regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  f.q = b.addRegisterOut(8, f.flop);
  f.qn = b.add(Op::kFan, 8, {f.q}, static_cast<uint32_t>(RegOutput::kQN));
  f.d = b.addRegisterIn(f.q, {f.a, f.clk});
  f.loop = b.addLoopOut(8);
  f.loop_in = b.addLoopIn(f.loop, f.out1);
  f.y = b.addPo(pn(), f.qn);
  f.m = finishOrDie(std::move(b));
  return f;
}

TEST(ModuleBuilderTest, TypedAccessorsReadEachPayload)
{
  const AccessorFixture f = accessorFixture();
  const Module& m = f.m;
  EXPECT_EQ(m.portIndex(f.a), 1);
  EXPECT_EQ(m.portIndex(f.y), 0);
  EXPECT_EQ(m.sliceLsb(f.slice), 2);
  EXPECT_EQ(m.replicateCount(f.rep), 2);
  EXPECT_EQ(m.instModule(f.inst), ModId(5));
  EXPECT_EQ(m.fanOwner(f.out1), f.inst);
  EXPECT_EQ(m.fanOutput(f.out1), 1);
  EXPECT_EQ(m.lutTable(f.lut), ConstId(9));
  EXPECT_EQ(m.regClassId(f.q), f.flop);
  EXPECT_EQ(m.regClass(f.d), m.regClass(f.q));
  EXPECT_EQ(m.fanOwner(f.qn), f.q);
  EXPECT_EQ(m.fanOutput(f.qn), static_cast<int>(RegOutput::kQN));
  EXPECT_EQ(m.fanRegOutput(f.qn), RegOutput::kQN);
}

// The pair links are not fanins: a state output has none, a kFan keeps its
// owner as fanin 0.
TEST(ModuleBuilderTest, StateOutputsHaveNoFanins)
{
  const AccessorFixture f = accessorFixture();
  const Module& m = f.m;
  EXPECT_EQ(m.stateIn(f.q), f.d);
  EXPECT_EQ(m.stateOut(f.d), f.q);
  EXPECT_EQ(m.stateIn(f.loop), f.loop_in);
  EXPECT_EQ(m.stateOut(f.loop_in), f.loop);
  for (const ObjId out : {f.q, f.loop}) {
    EXPECT_EQ(m.faninCount(out), 0);
    EXPECT_TRUE(m.fanins(out).empty());
  }
  EXPECT_THAT(m.fanins(f.d), ElementsAre(f.a, f.clk));
  EXPECT_THAT(m.fanins(f.loop_in), ElementsAre(f.out1));
  EXPECT_THAT(m.fanins(f.qn), ElementsAre(f.q));
  EXPECT_TRUE(m.isOrdered());

  // A clone and a rebuild keep both links.
  const Module c = m.clone();
  EXPECT_EQ(c.stateIn(f.q), f.d);
  EXPECT_EQ(c.stateOut(f.loop_in), f.loop);
  ModuleBuilder b(m);
  std::vector<ObjId> map(m.size());
  for (const ObjId obj : m.objects()) {
    std::vector<ObjId> fanins;
    for (const ObjId fanin : m.fanins(obj)) {
      fanins.push_back(map[fanin.value()]);
    }
    map[obj.value()] = b.copy(obj, fanins);
  }
  const Module r = finishOrDie(std::move(b));
  for (const ObjId out : {f.q, f.loop}) {
    const ObjId new_out = map[out.value()];
    EXPECT_EQ(r.stateIn(new_out), map[m.stateIn(out).value()]);
    EXPECT_EQ(r.stateOut(r.stateIn(new_out)), new_out);
    EXPECT_EQ(r.faninCount(new_out), 0);
  }
}

// The call sequence the slang frontend makes for
//   module counter(input clk, input rst, input [7:0] inc, output [7:0] out);
//     reg [7:0] count; wire [7:0] next;
//     assign out = count;
//     assign next = rst ? 8'd0 : count + inc;
//     always @(posedge clk) count <= next;
//   endmodule
// Every symbol starts as a placeholder; drivers are connected later.
TEST(ModuleBuilderTest, FrontendStyleCounter)
{
  ModuleBuilder b;
  const ObjId p_clk = b.addPlaceholder(1);
  const ObjId p_rst = b.addPlaceholder(1);
  const ObjId p_inc = b.addPlaceholder(8);
  const ObjId p_out = b.addPlaceholder(8);
  const ObjId p_count = b.addPlaceholder(8);
  const ObjId p_next = b.addPlaceholder(8);

  const ObjId clk = b.addPi(pn(), 1);
  b.drivePlaceholder(p_clk, clk);
  const ObjId rst = b.addPi(pn(), 1);
  b.drivePlaceholder(p_rst, rst);
  const ObjId inc = b.addPi(pn(), 8);
  b.drivePlaceholder(p_inc, inc);
  b.drivePlaceholder(p_out, p_count);  // assign out = count
  const ObjId sum = b.add(Op::kAdd, 8, {p_count, p_inc});
  const ObjId zero = b.addConst(8, 0);
  const ObjId mux = b.add(Op::kMux, 8, {p_rst, zero, sum});
  b.drivePlaceholder(p_next, mux);
  const ObjId q = b.addRegisterOut(8, RegClassId(0));  // always @(posedge clk)
  const ObjId d = b.addRegisterIn(q, {p_next, p_clk});
  b.drivePlaceholder(p_count, q);
  const ObjId out = b.addPo(pn(), p_out);
  const Module m = finishOrDie(std::move(b));

  EXPECT_EQ(m.size(), 9u);  // no buffers or placeholders left
  EXPECT_THAT(m.fanins(sum), ElementsAre(q, inc));
  EXPECT_THAT(m.fanins(mux), ElementsAre(rst, zero, sum));
  EXPECT_THAT(m.fanins(d), ElementsAre(mux, clk));
  EXPECT_EQ(m.fanin(out, 0), q);
  // sum reads the RegOut created after it: compact() restores the order.
  EXPECT_FALSE(m.isOrdered());
}

TEST(ModuleBuilderTest, PiecewiseResolveBuildsConcat)
{
  ModuleBuilder builder;
  const ObjId w = builder.addPlaceholder(8);
  const ObjId po = builder.addPo(pn(), w);
  const ObjId a = builder.addPi(pn(), 4);
  const ObjId b = builder.addPi(pn(), 4);
  builder.drivePlaceholder(w, 4, b);  // assign w[7:4] = b;
  builder.drivePlaceholder(w, 0, a);  // assign w[3:0] = a;
  const Module module = finishOrDie(std::move(builder));

  const ObjId concat = module.fanin(po, 0);
  EXPECT_EQ(module.op(concat), Op::kConcat);
  EXPECT_EQ(module.width(concat), 8);
  EXPECT_THAT(module.fanins(concat), ElementsAre(a, b));  // LSB first
}

TEST(ModuleBuilderTest, PiecewiseResolveThroughPlaceholder)
{
  ModuleBuilder builder;
  const ObjId w = builder.addPlaceholder(8);
  const ObjId low = builder.addPlaceholder(4);
  const ObjId po = builder.addPo(pn(), w);
  builder.drivePlaceholder(w, 0, low);
  const ObjId high = builder.addPi(pn(), 4);
  builder.drivePlaceholder(w, 4, high);
  const ObjId a = builder.addPi(pn(), 4);
  builder.drivePlaceholder(low, a);
  const Module module = finishOrDie(std::move(builder));

  EXPECT_THAT(module.fanins(module.fanin(po, 0)), ElementsAre(a, high));
}

TEST(ModuleBuilderTest, UndrivenBitsAreAnErrorByDefault)
{
  ModuleBuilder builder;
  const ObjId w = builder.addPlaceholder(8);
  builder.addPo(pn(), w);
  builder.drivePlaceholder(w, 0, builder.addPi(pn(), 4));
  EXPECT_THAT(finishError(std::move(builder)),
              HasSubstr("bits [4, 8) of placeholder 0 are never driven"));
}

TEST(ModuleBuilderTest, UndrivenBitsBecomeUndrivenObjects)
{
  ModuleBuilder builder;
  builder.setAllowUndriven(true);
  const ObjId w = builder.addPlaceholder(8);
  const ObjId unused = builder.addPlaceholder(3);
  const ObjId po_w = builder.addPo(pn(), w);
  const ObjId po_unused = builder.addPo(pn(), unused);
  const ObjId a = builder.addPi(pn(), 2);
  builder.drivePlaceholder(w, 2, a);
  const Module module = finishOrDie(std::move(builder));

  const ObjId concat = module.fanin(po_w, 0);
  ASSERT_EQ(module.faninCount(concat), 3);
  EXPECT_EQ(module.op(module.fanin(concat, 0)), Op::kUndriven);
  EXPECT_EQ(module.width(module.fanin(concat, 0)), 2);
  EXPECT_EQ(module.fanin(concat, 1), a);
  EXPECT_EQ(module.op(module.fanin(concat, 2)), Op::kUndriven);
  EXPECT_EQ(module.width(module.fanin(concat, 2)), 4);
  const ObjId whole = module.fanin(po_unused, 0);
  EXPECT_EQ(module.op(whole), Op::kUndriven);
  EXPECT_EQ(module.width(whole), 3);
}

TEST(ModuleBuilderTest, RejectsOverlappingPieces)
{
  ModuleBuilder builder;
  const ObjId w = builder.addPlaceholder(8);
  builder.drivePlaceholder(w, 0, builder.addPi(pn(), 5));
  builder.drivePlaceholder(w, 4, builder.addPi(pn(), 4));
  EXPECT_THAT(finishError(std::move(builder)),
              HasSubstr("bit 4 of placeholder 0 is driven more than once"));
}

TEST(ModuleBuilderTest, RejectsPieceOutsidePlaceholder)
{
  ModuleBuilder builder;
  const ObjId w = builder.addPlaceholder(8);
  builder.drivePlaceholder(w, 6, builder.addPi(pn(), 4));
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("outside"));
}

TEST(ModuleBuilderTest, RejectsPieceAfterWholeResolve)
{
  ModuleBuilder builder;
  const ObjId w = builder.addPlaceholder(8);
  builder.drivePlaceholder(w, builder.addPi(pn(), 8));
  builder.drivePlaceholder(w, 0, builder.addPi(pn(), 4));
  EXPECT_THAT(finishError(std::move(builder)), HasSubstr("already resolved"));
}

TEST(ModuleBuilderTest, RejectsPortsWithoutNames)
{
  {
    ModuleBuilder b;
    b.addPi(NameId(1), 1);
    b.addPi(NameId(), 1);
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("input 1 has no name"));
  }
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(NameId(1), 1);
    b.addPo(NameId(), a);
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("output 0 has no name"));
  }
}

TEST(ModuleBuilderTest, RejectsDuplicateInputNames)
{
  ModuleBuilder b;
  b.addPi(NameId(7), 1);
  b.addPi(NameId(7), 1);
  EXPECT_THAT(finishError(std::move(b)),
              HasSubstr("input 0 and input 1 have the same name"));
}

TEST(ModuleBuilderTest, RejectsDuplicateOutputNames)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(NameId(1), 1);
  b.addPo(NameId(7), a);
  b.addPo(NameId(7), a);
  EXPECT_THAT(finishError(std::move(b)),
              HasSubstr("output 0 and output 1 have the same name"));
}

TEST(ModuleBuilderTest, RejectsAnInputAndAnOutputWithTheSameName)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(NameId(7), 1);
  b.addPo(NameId(7), a);
  EXPECT_THAT(finishError(std::move(b)),
              HasSubstr("input 0 and output 0 have the same name"));
}

// Two clashes: the first in port order is reported, whatever the NameId
// values (the later clash has the smaller id).
TEST(ModuleBuilderTest, ReportsTheFirstPortNameClash)
{
  ModuleBuilder b;
  b.addPi(NameId(9), 1);
  b.addPi(NameId(2), 1);
  b.addPi(NameId(9), 1);
  b.addPi(NameId(2), 1);
  EXPECT_THAT(finishError(std::move(b)),
              HasSubstr("input 0 and input 2 have the same name"));
}

// setNetName on a port renames it, fixing or creating a collision.
TEST(ModuleBuilderTest, TriPortsAndTriPinsBuildSortQueryAndRebuild)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  NameInterner& names = design.names();

  // Child with two tri_ports: pin 0 (width 4, kInout) and pin 1 (width 2,
  // kTristateOutput).
  ModuleBuilder child_b(names.intern("pad_sub"));
  child_b.addTriPort(names.intern("dq"), child_b.addTriNet(4));
  child_b.addTriPort(names.intern("oe_out"),
                     child_b.addTriNet(2),
                     lir::TriPortDir::kTristateOutput);
  EXPECT_EQ(child_b.numTriPorts(), 2);
  const ModId child = addModuleOrFail(design, std::move(child_b));
  ASSERT_TRUE(child.isValid());

  {
    ModuleBuilder b(names.intern("top"));
    const ObjId bus = b.addTriNet(4, lir::TriNetKind::kTri1);
    const ObjId aux = b.addTriNet(2);
    const ObjId u0 = b.add(Op::kInst, 0, {}, child.value());
    const ObjId u1 = b.add(Op::kInst, 0, {}, child.value());
    b.addTriPort(names.intern("bus_a"), bus);
    b.addTriPort(names.intern("bus_b"), bus);
    b.addTriPort(names.intern("aux"), aux, lir::TriPortDir::kTristateOutput);
    EXPECT_EQ(b.numTriPorts(), 3);
    // Add TriPins out of (owner, pin, pin_lsb) order.
    b.addTriPin(u1, 0, bus);
    b.addTriPin(u0, 1, aux);
    b.addTriPin(u0, 0, bus, 2, 2, 2);
    b.addTriPin(u0, 0, bus, 0, 0, 2);
    const Module m = finishOrDie(std::move(b));

    ASSERT_EQ(m.numTriPorts(), 3);
    EXPECT_TRUE(m.hasTriPorts());
    EXPECT_EQ(m.triPort(0).net, bus);
    EXPECT_EQ(m.triPort(0).name, names.intern("bus_a"));
    EXPECT_EQ(m.triPort(0).dir, lir::TriPortDir::kInout);
    EXPECT_EQ(m.triPort(1).net, bus);
    EXPECT_EQ(m.triPort(2).dir, lir::TriPortDir::kTristateOutput);
    ASSERT_EQ(m.numTriPins(), 4);
    EXPECT_TRUE(m.hasTriPins());
    const std::span<const lir::TriPin> pins = m.triPins();
    EXPECT_EQ(pins[0], (lir::TriPin{u0, bus, 0, 0, 0, 2}));
    EXPECT_EQ(pins[1], (lir::TriPin{u0, bus, 0, 2, 2, 2}));
    EXPECT_EQ(pins[2], (lir::TriPin{u0, aux, 1, 0, 0, 2}));
    EXPECT_EQ(pins[3], (lir::TriPin{u1, bus, 0, 0, 0, 4}));
    EXPECT_EQ(m.triPinsOf(u0).size(), 3u);
    EXPECT_EQ(m.triPinsOf(u1).size(), 1u);
    EXPECT_TRUE(m.triPinsOf(bus).empty());
    EXPECT_GE(m.memoryBytes(),
              3 * sizeof(lir::TriPort) + 4 * sizeof(lir::TriPin));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  }

  // Rebuild carrying aliased tri_ports, ranges, metadata, and TriPins.
  ModuleBuilder tc_b(names.intern("tri_child"));
  tc_b.addTriPort(names.intern("io"), tc_b.addTriNet(4));
  const ModId tc = addModuleOrFail(design, std::move(tc_b));
  ASSERT_TRUE(tc.isValid());

  ModuleBuilder src_b(names.intern("parent"));
  const ObjId port_net = src_b.addTriNet(4, lir::TriNetKind::kTri0);
  src_b.setNetName(
      port_net, names.intern("port_net"), BitRange::descending(0, 4));
  src_b.addObjAttributes(port_net, ObjAttributes().setKeepValue());
  src_b.addTriPort(names.intern("p0"),
                   port_net,
                   lir::TriPortDir::kInout,
                   BitRange::descending(0, 4));
  src_b.addTriPort(names.intern("p1"),
                   port_net,
                   lir::TriPortDir::kInout,
                   BitRange::ascending(7, 4));
  const ObjId u_before = src_b.add(Op::kInst, 0, {}, tc.value());
  const ObjId int_net = src_b.addTriNet(4, lir::TriNetKind::kWor);
  const ObjId u_port = src_b.add(Op::kInst, 0, {}, tc.value());
  src_b.addTriPin(u_before, 0, int_net);
  src_b.addTriPin(u_port, 0, port_net);
  const ModId parent = addModuleOrFail(design, std::move(src_b));
  ASSERT_TRUE(parent.isValid());

  // 1. Standard copy + install carries TriPorts, metadata, and TriPins.
  {
    ModuleBuilder rb = copyAll(design.module(parent));
    const absl::StatusOr<IdRemap> remap = std::move(rb).install(design, parent);
    ASSERT_TRUE(remap.ok()) << remap.status();
    const Module& dst = design.module(parent);
    ASSERT_EQ(dst.numTriPorts(), 2);
    EXPECT_EQ(dst.triPort(0).net, dst.triPort(1).net);
    EXPECT_EQ(dst.triPort(0).range, BitRange::descending(0, 4));
    EXPECT_EQ(dst.triPort(1).range, BitRange::ascending(7, 4));
    EXPECT_EQ(dst.bitRange(dst.triPort(0).net), BitRange::descending(0, 4));
    EXPECT_TRUE(dst.objAttributes(dst.triPort(0).net).keepValue());
    ASSERT_EQ(dst.numTriPins(), 2);
    EXPECT_EQ(dst.triPinsOf((*remap)(u_before)).size(), 1u);
    EXPECT_EQ(dst.triPinsOf((*remap)(u_before))[0].net, (*remap)(int_net));
    EXPECT_EQ(dst.triPinsOf((*remap)(u_port)).size(), 1u);
    EXPECT_EQ(dst.triPinsOf((*remap)(u_port))[0].net, (*remap)(port_net));
    EXPECT_TRUE(checkWellFormed(design).ok()) << checkWellFormed(design);
  }
  // 2. Explicit addTriPin() overrides auto-carry.
  {
    ModuleBuilder rb(design.module(parent));
    rb.copy(port_net, {});
    const ObjId new_u = rb.copy(u_before, {});
    const ObjId replacement = rb.addTriNet(4);
    rb.addTriPin(new_u, 0, replacement);
    const Module dst = finishOrDie(std::move(rb));
    ASSERT_EQ(dst.triPinsOf(new_u).size(), 1u);
    EXPECT_EQ(dst.triPinsOf(new_u)[0].net, replacement);
  }
  // 3-5. Uncopied TriPin net, uncopied TriPort net, changed tri_ports count.
  {
    ModuleBuilder rb(design.module(parent));
    rb.copy(port_net, {});
    rb.copy(u_before, {});
    EXPECT_THAT(finishError(std::move(rb)), HasSubstr("was not copied"));
  }
  EXPECT_THAT(finishError(ModuleBuilder(design.module(parent))),
              HasSubstr("tri_port 0"));
  {
    ModuleBuilder rb(design.module(parent));
    rb.addTriPort(names.intern("extra"), rb.addTriNet(4));
    const absl::StatusOr<IdRemap> remap = std::move(rb).install(design, parent);
    ASSERT_FALSE(remap.ok());
    EXPECT_THAT(remap.status().message(), HasSubstr("tri_ports of module"));
  }
}

TEST(ModuleBuilderTest, RebuiltPortThatKeepsItsNameKeepsItsRange)
{
  constexpr BitRange kRange = BitRange::descending(1, 8);  // [8:1]
  const NameId y = pn();
  const NameId pad = pn();
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(), 8);
  b.setNetName(b.addPo(y, a), y, kRange);
  b.addTriPort(pad, b.addTriNet(8), lir::TriPortDir::kInout, kRange);
  const Module src = finishOrDie(std::move(b));

  {
    ModuleBuilder rb(src);
    rb.addPo(NameId(), rb.add(Op::kNot, 8, {rb.input(0)}));
    rb.addTriPort(NameId(), rb.addTriNet(8));
    const Module m = finishOrDie(std::move(rb));
    EXPECT_EQ(m.outputName(0), y);
    EXPECT_EQ(m.bitRange(m.outputs()[0]), kRange);
    EXPECT_EQ(m.triPort(0).name, pad);
    EXPECT_EQ(m.triPort(0).range, kRange);
  }
  {
    // A name given by the caller comes with its own range, here none. So does
    // a range given for a tri_port.
    constexpr BitRange kOther = BitRange::ascending(0, 8);
    ModuleBuilder rb(src);
    rb.addPo(y, rb.input(0));
    rb.addTriPort(NameId(), rb.addTriNet(8), lir::TriPortDir::kInout, kOther);
    const Module m = finishOrDie(std::move(rb));
    EXPECT_FALSE(m.bitRange(m.outputs()[0]).has_value());
    EXPECT_EQ(m.triPort(0).range, kOther);
  }
  {
    // A port of another width cannot keep the range.
    ModuleBuilder rb(src);
    rb.addPo(NameId(), rb.add(Op::kSlice, 4, {rb.input(0)}, 0));
    rb.addTriPort(NameId(), rb.addTriNet(4));
    const Module m = finishOrDie(std::move(rb));
    EXPECT_EQ(m.outputName(0), y);
    EXPECT_FALSE(m.bitRange(m.outputs()[0]).has_value());
    EXPECT_FALSE(m.triPort(0).range.has_value());
  }
}

TEST(ModuleBuilderTest, SetNetNameRenamesAPort)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(NameId(7), 1);
  const ObjId po = b.addPo(NameId(7), a);
  b.setNetName(po, NameId(8));
  const Module m = finishOrDie(std::move(b));
  EXPECT_EQ(m.inputName(0), NameId(7));
  EXPECT_EQ(m.outputName(0), NameId(8));
}

TEST(ModuleBuilderTest, FullModuleIsResourceExhausted)
{
  const ModuleCapacity capacity(3, Module::kMaxFaninSlots);
  ModuleBuilder builder;
  const ObjId a = builder.addPi(pn(), 8);
  builder.addPo(pn(), builder.add(Op::kNot, 8, {a}));
  EXPECT_EQ(builder.size(), 3u);
  EXPECT_FALSE(builder.add(Op::kNot, 8, {a}).isValid());
  const absl::StatusOr<Module> module = std::move(builder).finish();
  ASSERT_FALSE(module.ok());
  EXPECT_EQ(module.status().code(), absl::StatusCode::kResourceExhausted);
  EXPECT_THAT(module.status().message(), HasSubstr("module is too large"));

  // Inline constants take the same path.
  ModuleBuilder consts;
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(consts.addConst(8, i).isValid());
  }
  EXPECT_FALSE(consts.addConst(8, 3).isValid());
  EXPECT_EQ(std::move(consts).finish().status().code(),
            absl::StatusCode::kResourceExhausted);
}

TEST(ModuleBuilderTest, FullFaninArenaIsResourceExhausted)
{
  // An append needs room for its fanins plus a possible escape header.
  const ModuleCapacity capacity(Module::kMaxObjects, 4);
  ModuleBuilder builder;
  const ObjId a = builder.addPi(pn(), 8);
  const ObjId n = builder.add(Op::kNot, 8, {a});     // slot 0
  const ObjId x = builder.add(Op::kAnd, 8, {a, n});  // slots 1-2
  EXPECT_TRUE(x.isValid());
  EXPECT_FALSE(builder.add(Op::kNot, 8, {x}).isValid());  // 3 + 2 > 4
  EXPECT_EQ(std::move(builder).finish().status().code(),
            absl::StatusCode::kResourceExhausted);
}

TEST(ModuleBuilderTest, CapacityRestored)
{
  {
    const ModuleCapacity capacity(1, 1);
  }
  ModuleBuilder builder;
  const ObjId a = builder.addPi(pn(), 8);
  builder.addPo(pn(), builder.add(Op::kAnd, 8, {a, a}));
  EXPECT_TRUE(std::move(builder).finish().ok());
}

int countLoopOuts(const Module& m)
{
  int n = 0;
  for (const ObjId obj : m.objects()) {
    n += !m.isDead(obj) && m.op(obj) == Op::kLoopOut ? 1 : 0;
  }
  return n;
}

TEST(ModuleBuilderTest, CutsSingleInstanceFeedbackCycle)
{
  Design design;
  const Design::ExclusiveWriteScope write(design);
  // Child module with two independent paths: out0 = in0, out1 = in1.
  ModId child_id;
  {
    ModuleBuilder cb(design.names().intern("child"));
    const ObjId in0 = cb.addPi(design.names().intern("in0"), 4);
    const ObjId in1 = cb.addPi(design.names().intern("in1"), 4);
    cb.addPo(design.names().intern("out0"), in0);
    cb.addPo(design.names().intern("out1"), in1);
    absl::StatusOr<ModId> added = design.addModule(finishOrDie(std::move(cb)));
    ASSERT_TRUE(added.ok()) << added.status();
    child_id = *added;
  }

  // Parent connects child.out0 -> ~ -> child.in1 via a placeholder, creating
  // an apparent cycle through the single kInst.
  ModuleBuilder b(design.names().intern("top"));
  const ObjId x = b.addPi(design.names().intern("x"), 4);
  const ObjId fb = b.addPlaceholder(4);
  const ObjId inst = b.add(Op::kInst, 0, {x, fb}, child_id.value());
  const ObjId out0 = b.add(Op::kFan, 4, {inst}, 0);
  const ObjId out1 = b.add(Op::kFan, 4, {inst}, 1);
  const ObjId inv = b.add(Op::kNot, 4, {out0});
  b.drivePlaceholder(fb, inv);
  b.addPo(design.names().intern("y"), out1);

  absl::StatusOr<ModId> top_id = design.addModule(finishOrDie(std::move(b)));
  ASSERT_TRUE(top_id.ok()) << top_id.status();
  const Module& top = design.module(*top_id);
  EXPECT_TRUE(checkWellFormed(design, top).ok());

  int loop_outs = 0;
  for (const ObjId obj : top.objects()) {
    if (top.op(obj) == Op::kLoopOut) {
      ++loop_outs;
      EXPECT_EQ(top.width(obj), 4);
    }
  }
  EXPECT_EQ(loop_outs, 1);
}

TEST(ModuleBuilderTest, CutsMultiInstanceCycleAndPureGateCycle)
{
  Design design;
  const Design::ExclusiveWriteScope write(design);
  ModId child_id;
  {
    ModuleBuilder cb(design.names().intern("child"));
    const ObjId in0 = cb.addPi(design.names().intern("in0"), 1);
    cb.addPo(design.names().intern("out0"), in0);
    absl::StatusOr<ModId> added = design.addModule(finishOrDie(std::move(cb)));
    ASSERT_TRUE(added.ok()) << added.status();
    child_id = *added;
  }

  // Two instances in a mutual cycle: u0.out0 -> u1.in0 and u1.out0 -> u0.in0.
  {
    ModuleBuilder b(design.names().intern("two_insts"));
    const ObjId p = b.addPlaceholder(1);
    const ObjId u0 = b.add(Op::kInst, 0, {p}, child_id.value());
    const ObjId u0_out = b.add(Op::kFan, 1, {u0}, 0);
    const ObjId u1 = b.add(Op::kInst, 0, {u0_out}, child_id.value());
    const ObjId u1_out = b.add(Op::kFan, 1, {u1}, 0);
    b.drivePlaceholder(p, u1_out);
    b.addPo(design.names().intern("y"), u1_out);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok());
  }

  // A pure gate cycle in a module that also has an instance is cut too.
  {
    ModuleBuilder b(design.names().intern("pure_cycle"));
    const ObjId a = b.addPi(design.names().intern("a"), 1);
    const ObjId u0 = b.add(Op::kInst, 0, {a}, child_id.value());
    const ObjId u0_out = b.add(Op::kFan, 1, {u0}, 0);
    const ObjId p = b.addPlaceholder(1);
    const ObjId g = b.add(Op::kAnd, 1, {u0_out, p});
    b.drivePlaceholder(p, g);
    b.addPo(design.names().intern("y"), g);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_EQ(countLoopOuts(m), 1);
  }
}

// Every combinational cycle is cut, also in a module without instances. The
// DFS from the lowest id closes the cycle at g2's fanin: g2 reads the LoopOut,
// the LoopIn reads g1.
TEST(ModuleBuilderTest, CutsCycleWithoutInstance)
{
  Design design;
  const Design::ExclusiveWriteScope write(design);
  ModuleBuilder b(design.names().intern("ring"));
  const ObjId a = b.addPi(design.names().intern("a"), 1);
  const ObjId p = b.addPlaceholder(1);
  const ObjId g1 = b.add(Op::kAnd, 1, {a, p});
  const ObjId g2 = b.add(Op::kNot, 1, {g1});
  b.drivePlaceholder(p, g2);
  b.addPo(design.names().intern("y"), g2);
  const Module m = finishOrDie(std::move(b));
  EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  EXPECT_TRUE(acyclicTopologicalOrder(m).ok());
  ASSERT_EQ(countLoopOuts(m), 1);
  const ObjId loop_out = m.fanin(g2, 0);
  ASSERT_EQ(m.op(loop_out), Op::kLoopOut);
  const ObjId loop_in = m.stateIn(loop_out);
  EXPECT_EQ(m.fanin(loop_in, 0), g1);
  EXPECT_EQ(m.fanin(g1, 1), g2);
  EXPECT_EQ(loopPairDriver(m, loop_out), g1);
}

// A self-loop and a word-level false cycle (v[1] = ~v[0]) are cut as well.
TEST(ModuleBuilderTest, CutsSelfLoopAndWordLevelCycle)
{
  Design design;
  const Design::ExclusiveWriteScope write(design);
  {
    ModuleBuilder b(design.names().intern("self"));
    const ObjId p = b.addPlaceholder(1);
    const ObjId n = b.add(Op::kNot, 1, {p});
    b.drivePlaceholder(p, n);
    b.addPo(design.names().intern("y"), n);
    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok());
    EXPECT_EQ(countLoopOuts(m), 1);
  }
  {
    ModuleBuilder b(design.names().intern("word"));
    const ObjId x = b.addPi(design.names().intern("x"), 1);
    const ObjId v = b.addPlaceholder(2);
    const ObjId hi = b.add(Op::kNot, 1, {b.add(Op::kSlice, 1, {v}, 0)});
    b.drivePlaceholder(v, b.add(Op::kConcat, 2, {x, hi}));
    b.addPo(design.names().intern("y"), v);
    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok());
    EXPECT_EQ(countLoopOuts(m), 1);
  }
}

TEST(ModuleBuilderTest, RejectsFrozenLockedOnKBufAndStickyAddNetAttributes)
{
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes locked = ObjAttributes().setFrozenLocked();
  for (const Op op : {Op::kNot, Op::kBuf}) {
    ModuleBuilder b;
    const ObjId a = b.addPi(pn(), 1);
    const ObjId obj = b.add(op, 1, {a});
    EXPECT_FALSE(b.addNetAttributes(obj, locked).isValid());
    EXPECT_FALSE(b.ok());
    EXPECT_FALSE(b.addNetAttributes(a, keep).isValid());
    EXPECT_FALSE(b.addNetAttributes(a, ObjAttributes()).isValid());
    EXPECT_THAT(finishError(std::move(b)),
                HasSubstr("cannot place frozen_locked on an Op::kBuf anchor"));
  }
  {
    ModuleBuilder b;
    const ObjId buf = b.add(Op::kBuf, 1, {b.addPi(pn(), 1)});
    b.addObjAttributes(buf, locked);
    EXPECT_FALSE(b.ok());
    EXPECT_THAT(finishError(std::move(b)),
                HasSubstr("cannot place frozen_locked on an Op::kBuf anchor"));
  }
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(pn(), 1);
    const ObjId n = b.add(Op::kNot, 1, {a});
    EXPECT_TRUE(b.driverCarriesNetProtection(a));
    EXPECT_FALSE(b.driverCarriesNetProtection(n));
    EXPECT_FALSE(b.driverCarriesNetProtection(ObjId()));
    EXPECT_FALSE(b.driverCarriesNetProtection(ObjId(999)));
  }
}

TEST(ModuleBuilderTest, ProtectedPlaceholderCyclesFailFinish)
{
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes frozen = ObjAttributes().setFrozen();
  for (const ObjAttributes attr : {keep, frozen}) {
    {
      ModuleBuilder b;
      const ObjId p1 = b.addPlaceholder(1);
      const ObjId p2 = b.addPlaceholder(1);
      b.addObjAttributes(p1, attr);
      b.drivePlaceholder(p1, p2);
      b.drivePlaceholder(p2, p1);
      b.addPo(pn(), p1);
      EXPECT_THAT(finishError(std::move(b)),
                  HasSubstr("resolves to itself through a cycle"));
    }
    {
      ModuleBuilder b;
      const ObjId p1 = b.addPlaceholder(1);
      b.addObjAttributes(p1, attr);
      b.drivePlaceholder(p1, p1);
      b.addPo(pn(), p1);
      EXPECT_THAT(finishError(std::move(b)),
                  HasSubstr("resolves to itself through a cycle"));
    }
  }
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(pn(), 1);
    const ObjId shared = b.addPlaceholder(1);
    const ObjId p1 = b.addPlaceholder(1);
    const ObjId p2 = b.addPlaceholder(1);
    b.addObjAttributes(p1, keep);
    b.addObjAttributes(p2, keep);
    b.drivePlaceholder(p1, shared);
    b.drivePlaceholder(p2, shared);
    b.drivePlaceholder(shared, a);
    b.addPo(pn(), p1);
    b.addPo(pn(), p2);
    EXPECT_EQ(finishOrDie(std::move(b)).outputs().size(), 2u);
  }
}

TEST(ModuleBuilderTest,
     PiecewiseProtectedPlaceholderWrapsConflictingAndNarrowDrivers)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  NameInterner& names = design.names();
  const auto n = [&](std::string_view s) { return names.intern(s); };
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes frozen = ObjAttributes().setFrozen();
  const auto expect_wrapped
      = [](const Module& m, ObjId anchor, ObjId inner, ObjAttributes expected) {
          EXPECT_EQ(m.op(anchor), Op::kBuf);
          EXPECT_EQ(m.fanin(anchor, 0), inner);
          EXPECT_EQ(m.objAttributes(anchor), expected);
          EXPECT_FALSE(m.objAttributes(inner).hasNetProtection());
        };
  const auto flop_class = [](ModuleBuilder& b) {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  };
  const auto add_sliced_reg
      = [](ModuleBuilder& b, ObjId d, ObjId clk, RegClassId flop, int lsb) {
          const ObjId q = b.addRegisterOut(1, flop);
          b.addRegisterIn(q, {b.add(Op::kSlice, 1, {d}, lsb), clk});
          return q;
        };

  // 1. Named kRegOut (both different name and same-name narrow) wraps in kBuf,
  //    while an unnamed kRegOut piece still promotes in place.
  {
    ModuleBuilder b(n("pw_reg_conflicts"));
    b.setNameInterner(&names);
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 3);
    const RegClassId flop = flop_class(b);

    const ObjId ph = b.addPlaceholder(3);
    b.setNetName(ph, n("bus"));
    b.addObjAttributes(ph, frozen);

    const ObjId q_diff = add_sliced_reg(b, d, clk, flop, 0);
    b.setNetName(q_diff, n("other_q"));
    const ObjId q_same = add_sliced_reg(b, d, clk, flop, 1);
    b.setNetName(q_same, n("bus"));
    const ObjId q_anon = add_sliced_reg(b, d, clk, flop, 2);
    b.drivePlaceholder(ph, 0, q_diff);
    b.drivePlaceholder(ph, 1, q_same);
    b.drivePlaceholder(ph, 2, q_anon);
    const ObjId po = b.addPo(n("y"), ph);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    const ObjId concat = m.fanin(po, 0);
    ASSERT_EQ(m.op(concat), Op::kConcat);
    const ObjId buf_diff = m.fanin(concat, 0);
    expect_wrapped(m, buf_diff, q_diff, frozen);
    EXPECT_EQ(names.name(m.netName(buf_diff)), "bus[0]");
    EXPECT_EQ(names.name(m.netName(q_diff)), "other_q");

    const ObjId buf_same = m.fanin(concat, 1);
    expect_wrapped(m, buf_same, q_same, frozen);
    EXPECT_EQ(names.name(m.netName(buf_same)), "bus[1]");
    EXPECT_EQ(names.name(m.netName(q_same)), "bus");

    EXPECT_EQ(m.fanin(concat, 2), q_anon);
    EXPECT_EQ(m.objAttributes(q_anon), frozen);
    EXPECT_EQ(names.name(m.netName(q_anon)), "bus[2]");
  }

  // 2. Named kPi pieces (both differently-named and same-name narrow) wrap in
  //    kBuf anchors without mutating the ports.
  {
    ModuleBuilder b(n("pw_pi_conflicts"));
    b.setNameInterner(&names);
    const ObjId pi_diff = b.addPi(n("in_a"), 1);
    const ObjId pi_same = b.addPi(n("bus"), 1);
    const ObjId ph = b.addPlaceholder(2);
    b.setNetName(ph, n("bus"));
    b.addObjAttributes(ph, keep);
    b.drivePlaceholder(ph, 0, pi_diff);
    b.drivePlaceholder(ph, 1, pi_same);
    const ObjId po = b.addPo(n("y"), ph);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    const ObjId concat = m.fanin(po, 0);
    ASSERT_EQ(m.op(concat), Op::kConcat);
    expect_wrapped(m, m.fanin(concat, 0), pi_diff, keep);
    expect_wrapped(m, m.fanin(concat, 1), pi_same, keep);
  }

  // 3. Soft-named kFan pieces sharing the same soft name ("tmp") wrap in
  //    kBuf anchors instead of causing duplicate constrained net names.
  {
    ModuleBuilder cb(n("pw_soft_child"));
    cb.addPo(n("y0"), cb.addPi(n("a0"), 1));
    const ModId child = addModuleOrFail(design, std::move(cb));
    ASSERT_TRUE(child.isValid());
    ModuleBuilder b(n("pw_soft_fan_conflicts"));
    b.setNameInterner(&names);
    const ObjId a = b.addPi(n("a"), 1);
    const ObjId u0 = b.add(Op::kInst, 0, {a}, child.value());
    const ObjId u1 = b.add(Op::kInst, 0, {a}, child.value());
    const ObjId f0 = b.add(Op::kFan, 1, {u0}, 0);
    const ObjId f1 = b.add(Op::kFan, 1, {u1}, 0);
    b.setNetName(f0, n("tmp"));
    b.setNetName(f1, n("tmp"));
    const ObjId ph = b.addPlaceholder(2);
    b.setNetName(ph, n("bus"));
    b.addObjAttributes(ph, keep);
    b.drivePlaceholder(ph, 0, f0);
    b.drivePlaceholder(ph, 1, f1);
    const ObjId po = b.addPo(n("y"), ph);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    const ObjId concat = m.fanin(po, 0);
    ASSERT_EQ(m.op(concat), Op::kConcat);
    expect_wrapped(m, m.fanin(concat, 0), f0, keep);
    expect_wrapped(m, m.fanin(concat, 1), f1, keep);
  }
}

TEST(ModuleBuilderTest,
     SetNetNameClearBitRangeFallbackPlainBufMetadataAndObserverContract)
{
  struct AliasEvent
  {
    ObjId survivor;
    NameId dropped;
    NameId kept;
    bool operator==(const AliasEvent&) const = default;
  };
  class AliasRecorder : public ModuleEditObserver
  {
   public:
    void onAliasDropped(ObjId survivor, NameId dropped, NameId kept) override
    {
      aliases_.push_back(
          AliasEvent{.survivor = survivor, .dropped = dropped, .kept = kept});
    }
    void onRemap(const IdRemap& /*remap*/) override
    {
      if (aliases_.empty()) {
        remap_before_alias_ = true;
      }
      ++remaps_;
    }
    const std::vector<AliasEvent>& aliases() const { return aliases_; }
    int remaps() const { return remaps_; }
    bool remapBeforeAlias() const { return remap_before_alias_; }

   private:
    std::vector<AliasEvent> aliases_;
    int remaps_ = 0;
    bool remap_before_alias_ = false;
  };

  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  NameInterner& names = design.names();
  const auto n = [&](std::string_view s) { return names.intern(s); };
  const BitRange hi4 = BitRange::descending(4, 4);
  const BitRange one_to_four = BitRange::descending(1, 4);

  // 1. Clearing netName clears BitRange on both real non-ports and
  //    placeholders so checkWellFormed passes and no stale range leaks.
  {
    ModuleBuilder b(n("clear_net_clears_bitrange"));
    const ObjId a = b.addPi(n("a"), 4);
    const ObjId g = b.add(Op::kNot, 4, {a});
    b.setNetName(g, n("old_g"), hi4);
    b.setNetName(g, NameId());

    const ObjId g2 = b.add(Op::kNot, 4, {a});
    const ObjId ph = b.addPlaceholder(4);
    b.setNetName(ph, n("old_ph"), hi4);
    b.setNetName(ph, NameId());
    b.setNetName(ph, n("new_ph"));
    b.drivePlaceholder(ph, g2);
    b.addPo(n("y0"), g);
    b.addPo(n("y1"), ph);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_FALSE(m.bitRange(g).has_value());
    EXPECT_EQ(m.netName(g2), n("new_ph"));
    EXPECT_FALSE(m.bitRange(g2).has_value());
  }

  // 2. BitRange is not adopted from a same-named alias onto an already-named
  //    kPi or direct driver.
  {
    ModuleBuilder b(n("bitrange_preservation"));
    b.setNameInterner(&names);
    const ObjId pi_same = b.addPi(n("pi_same"), 4);
    const ObjId ph_pi_same = b.addPlaceholder(4);
    b.setNetName(ph_pi_same, n("pi_same"), one_to_four);
    b.drivePlaceholder(ph_pi_same, pi_same);

    const ObjId direct = b.add(Op::kNot, 4, {pi_same});
    b.setNetName(direct, n("w_direct"));
    const ObjId ph_direct = b.addPlaceholder(4);
    b.setNetName(ph_direct, n("w_direct"), hi4);
    b.drivePlaceholder(ph_direct, direct);

    b.addPo(n("y0"), ph_pi_same);
    b.addPo(n("y1"), ph_direct);
    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_FALSE(m.bitRange(pi_same).has_value());
    EXPECT_FALSE(m.bitRange(direct).has_value());
  }

  // 3. A plain kBuf does not leak its SourceLoc onto kConst/kUndriven or
  //    metadata onto Op::kLoopOut.
  {
    const SourceLoc loc(n("src.sv"), 7);
    ModuleBuilder b(n("plain_buf_no_leak"));
    const ObjId a = b.addPi(n("a"), 1);
    const ObjId c = b.addConst(1, 0);
    const ObjId u = b.add(Op::kUndriven, 1, {});
    const ObjId lo = b.addLoopOut(1);
    b.addLoopIn(lo, a);
    const ObjId bc = b.add(Op::kBuf, 1, {c});
    b.setObjSourceLoc(bc, loc);
    const ObjId bu = b.add(Op::kBuf, 1, {u});
    b.setObjSourceLoc(bu, loc);
    const ObjId blo = b.add(Op::kBuf, 1, {lo});
    b.setNetName(blo, n("loop_alias"));
    b.setObjSourceLoc(blo, loc);
    b.addPo(n("y0"), bc);
    b.addPo(n("y1"), bu);
    b.addPo(n("y2"), blo);
    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_FALSE(m.objSourceLoc(c).isValid());
    EXPECT_FALSE(m.objSourceLoc(u).isValid());
    EXPECT_FALSE(m.netName(lo).isValid());
    EXPECT_FALSE(m.objSourceLoc(lo).isValid());
  }

  // 4. Observer contract: bypassed plain-kBuf survivors are remapped to live
  //    objects, failed finish()/install() emit zero events, and install()
  //    fires onRemap() before onAliasDropped().
  {
    AliasRecorder ok_obs;
    ModuleBuilder b(n("obs_plain_buf_remap"));
    b.setObserver(&ok_obs);
    b.setNameInterner(&names);
    const ObjId a = b.addPi(n("a"), 1);
    const ObjId g = b.add(Op::kNot, 1, {a});
    b.setNetName(g, n("kept_g"));
    const ObjId buf = b.add(Op::kBuf, 1, {g});
    const ObjId p1 = b.addPlaceholder(1);
    const ObjId p2 = b.addPlaceholder(1);
    b.setNetName(p1, n("ph1"));
    b.setNetName(p2, n("ph2"));
    b.drivePlaceholder(p1, buf);
    b.drivePlaceholder(p2, buf);
    b.addPo(n("y"), p1);
    const Module m = finishOrDie(std::move(b));
    EXPECT_THAT(
        ok_obs.aliases(),
        ::testing::UnorderedElementsAre(AliasEvent{g, n("ph1"), n("kept_g")},
                                        AliasEvent{g, n("ph2"), n("kept_g")}));
    for (const AliasEvent& ev : ok_obs.aliases()) {
      EXPECT_FALSE(m.isDead(ev.survivor));
    }

    // Failed finish() (duplicate port names) must emit zero observer events.
    AliasRecorder fail_obs;
    ModuleBuilder bad(n("obs_failed_finish"));
    bad.setObserver(&fail_obs);
    const ObjId pa = bad.addPi(n("dup"), 1);
    const ObjId pb = bad.addPi(n("dup"), 1);
    const ObjId ph = bad.addPlaceholder(1);
    bad.setNetName(ph, n("dropped_on_fail"));
    bad.drivePlaceholder(ph, pa);
    bad.addPo(n("y"), pb);
    EXPECT_FALSE(std::move(bad).finish().ok());
    EXPECT_TRUE(fail_obs.aliases().empty());

    const ModId mod_id = addModuleOrFail(design, [&] {
      ModuleBuilder src(n("obs_install_target"));
      const ObjId x = src.addPi(n("x"), 1);
      const ObjId inv = src.add(Op::kNot, 1, {x});
      src.setNetName(inv, n("keep_net"));
      src.addPo(n("y"), inv);
      return src;
    }());
    ASSERT_TRUE(mod_id.isValid());
    {
      AliasRecorder bad_inst_obs;
      ModuleBuilder rb(design.module(mod_id));
      rb.setObserver(&bad_inst_obs);
      const ObjId ph_bad = rb.addPlaceholder(1);
      rb.setNetName(ph_bad, n("drop_me"));
      rb.drivePlaceholder(ph_bad, rb.input(0));
      rb.addPo(n("y"), rb.addPi(n("extra_in"), 1));
      EXPECT_FALSE(std::move(rb).install(design, mod_id).ok());
      EXPECT_EQ(bad_inst_obs.remaps(), 0);
      EXPECT_TRUE(bad_inst_obs.aliases().empty());
    }
    {
      AliasRecorder inst_obs;
      ModuleBuilder rb(design.module(mod_id));
      rb.setObserver(&inst_obs);
      const ObjId inv = rb.add(Op::kNot, 1, {rb.input(0)});
      rb.setNetName(inv, n("keep_net"));
      const ObjId ph_alias = rb.addPlaceholder(1);
      rb.setNetName(ph_alias, n("drop_me"));
      rb.drivePlaceholder(ph_alias, inv);
      rb.addPo(n("y"), ph_alias);
      const absl::StatusOr<IdRemap> remap
          = std::move(rb).install(design, mod_id);
      ASSERT_TRUE(remap.ok()) << remap.status();
      EXPECT_EQ(inst_obs.remaps(), 1);
      EXPECT_TRUE(inst_obs.remapBeforeAlias());
      EXPECT_THAT(inst_obs.aliases(),
                  ElementsAre(AliasEvent{
                      .survivor = inv,
                      .dropped = n("drop_me"),
                      .kept = n("keep_net"),
                  }));
    }
  }
}

TEST(ModuleBuilderTest, WrappedRegOutWidthMismatchDoesNotCorruptBitRange)
{
  Design design;
  const Design::ExclusiveWriteScope write(design);
  NameInterner& names = design.names();
  const auto n = [&](std::string_view s) { return names.intern(s); };
  const ObjAttributes keep = ObjAttributes().setKeepValue();

  ModuleBuilder b(n("wrapped_reg_width_mismatch"));
  b.setNameInterner(&names);
  const ObjId clk = b.addPi(n("clk"), 1);
  const ObjId d = b.addPi(n("d"), 4);
  const RegClassId flop = b.regClasses().intern(RegClass::generic(
      RegFlags(),
      regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  const ObjId q = b.addRegisterOut(4, flop);
  b.addRegisterIn(q, {d, clk});
  const ObjId bad_buf = b.add(Op::kBuf, 2, {q});
  b.addObjAttributes(bad_buf, keep);
  const ObjId ph = b.addPlaceholder(4);
  b.setNetName(ph, n("wide_bus"));
  b.drivePlaceholder(ph, 0, bad_buf);
  b.drivePlaceholder(ph, 2, b.add(Op::kSlice, 2, {d}, 2));
  b.addPo(n("y"), ph);

  const Module m = finishOrDie(std::move(b));
  EXPECT_FALSE(m.netName(q).isValid());
  EXPECT_FALSE(m.bitRange(q).has_value());
}

TEST(ModuleBuilderTest, FinishStampsPinsFrozenOnReadersItCreates)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes locked = ObjAttributes().setFrozenLocked();
  const auto flop_class = [](ModuleBuilder& b) {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  };

  for (const bool lock_bus : {true, false}) {
    SCOPED_TRACE(lock_bus ? "locked bus" : "locked piece");
    ModuleBuilder b(n("locked_pieces"));
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 1);
    const RegClassId flop = flop_class(b);
    const ObjId q0 = b.addRegisterOut(1, flop);
    b.addRegisterIn(q0, {d, clk});
    const ObjId q1 = b.addRegisterOut(1, flop);
    b.addRegisterIn(q1, {d, clk});
    const ObjId bus = b.addPlaceholder(2);
    b.addObjAttributes(lock_bus ? bus : q0, locked);
    b.drivePlaceholder(bus, 0, q0);
    b.drivePlaceholder(bus, 1, q1);
    const ObjId po = b.addPo(n("y"), bus);

    const Module m = finishOrDie(std::move(b));
    const ObjId concat = m.fanin(po, 0);
    ASSERT_EQ(m.op(concat), Op::kConcat);
    EXPECT_TRUE(m.objAttributes(q0).frozenLocked());
    EXPECT_EQ(m.objAttributes(q1).frozenLocked(), lock_bus);
    EXPECT_TRUE(m.objAttributes(concat).pinsFrozen());
    EXPECT_FALSE(m.objAttributes(po).any());
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  }

  ModuleBuilder b(n("locked_alias"));
  const ObjId a = b.addPi(n("a"), 1);
  b.addObjAttributes(a, locked);
  const ObjId alias = b.addPlaceholder(1);
  b.setNetName(alias, n("k"));
  b.addObjAttributes(alias, keep);
  b.drivePlaceholder(alias, a);
  const ObjId po = b.addPo(n("y"), alias);
  const Module m = finishOrDie(std::move(b));
  const ObjId buf = m.fanin(po, 0);
  ASSERT_EQ(m.op(buf), Op::kBuf);
  EXPECT_TRUE(m.objAttributes(buf).keepValue());
  EXPECT_TRUE(m.objAttributes(buf).pinsFrozen());
  EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
}

TEST(ModuleBuilderTest, RegisterOnTwoBusesKeepsItsOwnBusMetadata)
{
  class AliasObserver : public ModuleEditObserver
  {
   public:
    void onAliasDropped(ObjId survivor, NameId dropped, NameId kept) override
    {
      survivors_.push_back(survivor);
      (void) dropped;
      (void) kept;
    }
    const std::vector<ObjId>& survivors() const { return survivors_; }

   private:
    std::vector<ObjId> survivors_;
  };

  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const SourceLoc kept_loc(n("kept.sv"), 10);
  const SourceLoc plain_loc(n("plain.sv"), 20);

  for (const bool kept_first : {true, false}) {
    SCOPED_TRACE(kept_first ? "kept first" : "plain first");
    AliasObserver observer;
    ModuleBuilder b(n("two_buses"));
    b.setNameInterner(&design.names());
    b.setObserver(&observer);
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 1);
    const RegClassId flop = b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
    const ObjId r = b.addRegisterOut(1, flop);
    b.addRegisterIn(r, {d, clk});
    const ObjId first = b.addPlaceholder(2);
    const ObjId second = b.addPlaceholder(2);
    const ObjId kept = kept_first ? first : second;
    const ObjId plain = kept_first ? second : first;
    b.setNetName(kept, n("x"));
    b.setObjSourceLoc(kept, kept_loc);
    b.addObjAttributes(kept, keep);
    b.setNetName(plain, n("y"));
    b.setObjSourceLoc(plain, plain_loc);
    for (const ObjId bus : {first, second}) {
      b.drivePlaceholder(bus, 0, r);
      b.drivePlaceholder(bus, 1, d);
    }
    b.addPo(n("out_x"), kept);
    b.addPo(n("out_y"), plain);

    const Module m = finishOrDie(std::move(b));
    EXPECT_EQ(m.netName(r), n("y[0]"));
    EXPECT_EQ(m.objSourceLoc(r), plain_loc);
    for (const ObjId survivor : observer.survivors()) {
      EXPECT_NE(survivor, r);
    }
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  }
}

TEST(ModuleBuilderTest, ProtectedPlaceholderWrapsConflictingSameNameBitRange)
{
  class AliasCounter : public ModuleEditObserver
  {
   public:
    void onAliasDropped(ObjId /*survivor*/,
                        NameId /*dropped*/,
                        NameId /*kept*/) override
    {
      ++count_;
    }
    int count() const { return count_; }

   private:
    int count_ = 0;
  };

  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes frozen = ObjAttributes().setFrozen();
  ModuleBuilder b(n("range_conflict"));
  b.setNameInterner(&design.names());
  const ObjId clk = b.addPi(n("clk"), 1);
  const ObjId d1 = b.addPi(n("d1"), 1);
  const ObjId d4 = b.addPi(n("d4"), 4);
  const RegClassId flop = b.regClasses().intern(RegClass::generic(
      RegFlags(),
      regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));

  const ObjId q = b.addRegisterOut(1, flop);
  b.addRegisterIn(q, {d1, clk});
  b.setNetName(q, n("bus"), BitRange(0, 0));
  b.addObjAttributes(q, keep);
  const ObjId ph_q = b.addPlaceholder(1);
  b.setNetName(ph_q, n("bus"), BitRange(1, 1));
  b.addObjAttributes(ph_q, frozen);
  b.drivePlaceholder(ph_q, q);

  const ObjId pi = b.addPi(n("bus_pi"), 4);
  b.setNetName(pi, n("bus_pi"), BitRange(3, 0));
  const ObjId ph_pi = b.addPlaceholder(4);
  b.setNetName(ph_pi, n("bus_pi"), BitRange(7, 4));
  b.addObjAttributes(ph_pi, keep);
  b.drivePlaceholder(ph_pi, pi);

  const ObjId inner = b.add(Op::kBuf, 4, {d4});
  b.setNetName(inner, n("bus_k"), BitRange(3, 0));
  b.addObjAttributes(inner, keep);
  const ObjId ph_k = b.addPlaceholder(4);
  b.setNetName(ph_k, n("bus_k"), BitRange(7, 4));
  b.addObjAttributes(ph_k, keep);
  b.drivePlaceholder(ph_k, inner);

  const ObjId y_q = b.addPo(n("y_q"), ph_q);
  const ObjId y_pi = b.addPo(n("y_pi"), ph_pi);
  const ObjId y_k = b.addPo(n("y_k"), ph_k);

  AliasCounter obs;
  b.setObserver(&obs);
  const Module m = finishOrDie(std::move(b));
  EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  EXPECT_EQ(m.op(m.fanin(y_q, 0)), Op::kBuf);
  EXPECT_EQ(m.bitRange(q), BitRange(0, 0));
  EXPECT_EQ(m.bitRange(m.fanin(y_q, 0)), BitRange(1, 1));
  EXPECT_EQ(m.op(m.fanin(y_pi, 0)), Op::kBuf);
  EXPECT_EQ(m.bitRange(pi), BitRange(3, 0));
  EXPECT_EQ(m.bitRange(m.fanin(y_pi, 0)), BitRange(7, 4));
  EXPECT_EQ(m.op(m.fanin(y_k, 0)), Op::kBuf);
  EXPECT_NE(m.fanin(y_k, 0), inner);
  EXPECT_EQ(m.bitRange(inner), BitRange(3, 0));
  EXPECT_EQ(m.bitRange(m.fanin(y_k, 0)), BitRange(7, 4));
  EXPECT_EQ(obs.count(), 0);
}

TEST(ModuleBuilderTest, WrappedPiecewiseRegisterUsesNetNamePriority)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const SourceLoc gen_loc(n("gen.sv"), 1);
  const SourceLoc user_loc(n("user.sv"), 2);

  for (const bool gen_first : {true, false}) {
    SCOPED_TRACE(gen_first ? "generated first" : "user first");
    ModuleBuilder b(n("wrapped_prio"));
    b.setNameInterner(&design.names());
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 1);
    const RegClassId flop = b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
    const ObjId r = b.addRegisterOut(1, flop);
    b.addRegisterIn(r, {d, clk});

    const ObjId first = b.addPlaceholder(2);
    const ObjId second = b.addPlaceholder(2);
    const ObjId gen = gen_first ? first : second;
    const ObjId user = gen_first ? second : first;
    b.setNetName(gen, n("_0_"));
    b.setObjSourceLoc(gen, gen_loc);
    b.addObjAttributes(gen, keep);
    b.setNetName(user, n("user"));
    b.setObjSourceLoc(user, user_loc);
    b.addObjAttributes(user, keep);
    for (const ObjId bus : {first, second}) {
      b.drivePlaceholder(bus, 0, r);
      b.drivePlaceholder(bus, 1, d);
    }
    b.addPo(n("out_gen"), gen);
    b.addPo(n("out_user"), user);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_EQ(m.netName(r), n("user[0]"));
    EXPECT_EQ(m.objSourceLoc(r), user_loc);
  }
}

TEST(ModuleBuilderTest, PiecewiseRegistersIgnoreFallbackBitRangeFromAlias)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  const auto flop_class = [](ModuleBuilder& b) {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  };
  const auto add_sliced_reg
      = [](ModuleBuilder& b, ObjId d, ObjId clk, RegClassId flop, int lsb) {
          const ObjId q = b.addRegisterOut(1, flop);
          b.addRegisterIn(q, {b.add(Op::kSlice, 1, {d}, lsb), clk});
          return q;
        };

  {
    ModuleBuilder b(n("fallback_piece_range"));
    b.setNameInterner(&design.names());
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 2);
    const RegClassId flop = flop_class(b);
    const ObjId r0 = add_sliced_reg(b, d, clk, flop, 0);
    const ObjId r1 = add_sliced_reg(b, d, clk, flop, 1);
    const ObjId ph_pieces = b.addPlaceholder(2);
    b.setNetName(ph_pieces, n("bus"));
    b.drivePlaceholder(ph_pieces, 0, r0);
    b.drivePlaceholder(ph_pieces, 1, r1);
    const ObjId ph_alias = b.addPlaceholder(2);
    b.setNetName(ph_alias, n("bus"), BitRange::descending(4, 2));
    b.drivePlaceholder(ph_alias, ph_pieces);
    const ObjId po = b.addPo(n("y"), ph_alias);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_FALSE(m.bitRange(m.fanin(po, 0)).has_value());
    EXPECT_EQ(m.netName(r0), n("bus[0]"));
    EXPECT_EQ(m.netName(r1), n("bus[1]"));
  }

  {
    ModuleBuilder b(n("fallback_piece_diff_name"));
    b.setNameInterner(&design.names());
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 2);
    const RegClassId flop = flop_class(b);
    const ObjId r0 = add_sliced_reg(b, d, clk, flop, 0);
    const ObjId r1 = add_sliced_reg(b, d, clk, flop, 1);
    const ObjId ph_gen = b.addPlaceholder(2);
    b.setNetName(ph_gen, n("_0_"));
    b.drivePlaceholder(ph_gen, 0, r0);
    b.drivePlaceholder(ph_gen, 1, r1);
    const ObjId ph_other = b.addPlaceholder(2);
    b.setNetName(ph_other, n("other"), BitRange::descending(6, 2));
    b.drivePlaceholder(ph_other, ph_gen);
    b.addPo(n("y"), ph_other);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_EQ(m.netName(r0), n("_0_[0]"));
    EXPECT_EQ(m.netName(r1), n("_0_[1]"));
  }
}

TEST(ModuleBuilderTest, PlaceholderClearBitRangeUsesLastWriteSemantics)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  ModuleBuilder b(n("clear_range"));
  b.setNameInterner(&design.names());
  const ObjId a = b.addPi(n("a"), 4);

  const ObjId p_empty = b.addPlaceholder(4);
  b.setNetName(p_empty, NameId());
  b.setNetName(p_empty, n("empty"));
  b.drivePlaceholder(p_empty, b.add(Op::kNot, 4, {a}));

  const ObjId p_cleared = b.addPlaceholder(4);
  b.setNetName(p_cleared, n("cleared"), BitRange(3, 0));
  b.setNetName(p_cleared, n("cleared"));
  b.setNetName(p_cleared, n("cleared"), BitRange(7, 4));
  b.setNetName(p_cleared, n("cleared"));
  b.drivePlaceholder(p_cleared, b.add(Op::kNot, 4, {a}));

  const ObjId p_reset = b.addPlaceholder(4);
  b.setNetName(p_reset, n("reset"), BitRange(3, 0));
  b.setNetName(p_reset, n("reset"));
  b.setNetName(p_reset, n("reset"), BitRange(7, 4));
  b.drivePlaceholder(p_reset, b.add(Op::kNot, 4, {a}));

  const ObjId y0 = b.addPo(n("y0"), p_empty);
  const ObjId y1 = b.addPo(n("y1"), p_cleared);
  const ObjId y2 = b.addPo(n("y2"), p_reset);

  const Module m = finishOrDie(std::move(b));
  EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  EXPECT_FALSE(m.bitRange(m.fanin(y0, 0)).has_value());
  EXPECT_FALSE(m.bitRange(m.fanin(y1, 0)).has_value());
  EXPECT_EQ(m.bitRange(m.fanin(y2, 0)), BitRange(7, 4));
}

TEST(ModuleBuilderTest, FinishStampsPreExistingLockedReadersAndLoopRelays)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  const ObjAttributes locked = ObjAttributes().setFrozenLocked();
  const auto flop_class = [](ModuleBuilder& b) {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  };

  ModuleBuilder b(n("locked_preexisting"));
  const ObjId clk = b.addPi(n("clk"), 1);
  const ObjId a = b.addPi(n("a"), 1);
  const ObjId ph = b.addPlaceholder(1);
  b.addObjAttributes(ph, locked);
  b.drivePlaceholder(ph, a);
  const ObjId y = b.addPo(n("y"), ph);

  const ObjId a2 = b.addPi(n("a2"), 1);
  b.addObjAttributes(a2, locked);
  const ObjId plain_buf = b.add(Op::kBuf, 1, {a2});
  const ObjId y2 = b.addPo(n("y2"), plain_buf);

  const ObjId a3 = b.addPi(n("a3"), 1);
  const ObjId ph3 = b.addPlaceholder(1);
  b.addObjAttributes(ph3, locked);
  b.drivePlaceholder(ph3, a3);
  const ObjId lo1 = b.addLoopOut(1);
  const ObjId li1 = b.addLoopIn(lo1, ph3);
  const ObjId lo2 = b.addLoopOut(1);
  const ObjId li2 = b.addLoopIn(lo2, lo1);
  const ObjId y3 = b.addPo(n("y3"), lo2);

  const ObjId q = b.addRegisterOut(1, flop_class(b));
  b.addRegisterIn(q, {a2, clk});
  b.addObjAttributes(q, locked);
  const ObjId qn
      = b.add(Op::kFan, 1, {q}, static_cast<int>(syn::lir::RegOutput::kQN));
  const ObjId yq = b.addPo(n("yq"), q);
  const ObjId yqn = b.addPo(n("yqn"), qn);

  const Module m = finishOrDie(std::move(b));
  EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  EXPECT_TRUE(m.objAttributes(a).frozenLocked());
  EXPECT_TRUE(m.objAttributes(y).pinsFrozen());
  EXPECT_TRUE(m.isDead(plain_buf));
  EXPECT_FALSE(m.objAttributes(plain_buf).pinsFrozen());
  EXPECT_TRUE(m.objAttributes(y2).pinsFrozen());
  EXPECT_TRUE(m.objAttributes(lo1).frozenLocked());
  EXPECT_TRUE(m.objAttributes(lo2).frozenLocked());
  EXPECT_TRUE(m.objAttributes(li1).pinsFrozen());
  EXPECT_TRUE(m.objAttributes(li2).pinsFrozen());
  EXPECT_TRUE(m.objAttributes(y3).pinsFrozen());
  EXPECT_TRUE(m.objAttributes(yq).pinsFrozen());
  EXPECT_FALSE(m.objAttributes(qn).pinsFrozen());
  EXPECT_FALSE(m.objAttributes(yqn).pinsFrozen());
}

TEST(ModuleBuilderTest, PiecewiseProtectedBufSkipsNameDuplicatingAnchoredReg)
{
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const auto flop_class = [](ModuleBuilder& b) {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  };
  const auto add_sliced_reg = [](ModuleBuilder& b,
                                 ObjId d,
                                 ObjId clk,
                                 RegClassId flop,
                                 int lsb,
                                 int w) {
    const ObjId q = b.addRegisterOut(w, flop);
    b.addRegisterIn(q, {b.add(Op::kSlice, w, {d}, lsb), clk});
    return q;
  };

  Design design(kCheckWellFormed);
  NameId n_mod;
  NameId n_ro_mod;
  NameId n_clk;
  NameId n_d;
  NameId n_r;
  NameId n_r1;
  NameId n_s;
  NameId n_s0;
  NameId n_alias;
  NameId n_yr;
  NameId n_ys;
  NameId n_ya;
  {
    const Design::ExclusiveWriteScope write(design);
    auto intern = [&](std::string_view s) { return design.names().intern(s); };
    n_mod = intern("pw_dup_anchored");
    n_ro_mod = intern("pw_dup_anchored_ro");
    n_clk = intern("clk");
    n_d = intern("d");
    n_r = intern("r");
    n_r1 = intern("r[1]");
    n_s = intern("s");
    n_s0 = intern("s[0]");
    n_alias = intern("alias");
    n_yr = intern("yr");
    n_ys = intern("ys");
    n_ya = intern("ya");

    ModuleBuilder b(n_mod);
    b.setNameInterner(&design.names());
    const ObjId clk = b.addPi(n_clk, 1);
    const ObjId d = b.addPi(n_d, 4);
    const RegClassId flop = flop_class(b);

    const ObjId r0 = add_sliced_reg(b, d, clk, flop, 0, 1);
    b.setNetName(r0, n_r, BitRange(2, 2));
    b.addObjAttributes(r0, keep);
    const ObjId r_other = add_sliced_reg(b, d, clk, flop, 1, 1);
    const ObjId ph_r = b.addPlaceholder(2);
    b.setNetName(ph_r, n_r);
    b.addObjAttributes(ph_r, keep);
    b.drivePlaceholder(ph_r, 0, r_other);
    b.drivePlaceholder(ph_r, 1, r0);
    const ObjId yr = b.addPo(n_yr, ph_r);

    const ObjId s0 = add_sliced_reg(b, d, clk, flop, 0, 1);
    b.setNetName(s0, n_s0);
    b.addObjAttributes(s0, keep);
    const ObjId s0_buf = b.add(Op::kBuf, 1, {s0});
    b.addObjAttributes(s0_buf, keep);
    const ObjId s1 = add_sliced_reg(b, d, clk, flop, 1, 1);
    const ObjId ph_s = b.addPlaceholder(2);
    b.setNetName(ph_s, n_s);
    b.drivePlaceholder(ph_s, 0, s0_buf);
    b.drivePlaceholder(ph_s, 1, s1);
    const ObjId ph_a = b.addPlaceholder(2);
    b.setNetName(ph_a, n_alias);
    b.drivePlaceholder(ph_a, 0, s0_buf);
    b.drivePlaceholder(ph_a, 1, s1);
    b.addPo(n_ys, ph_s);
    b.addPo(n_ya, ph_a);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    const ObjId cr = m.fanin(yr, 0);
    ASSERT_EQ(m.op(m.fanin(cr, 1)), Op::kBuf);
    EXPECT_EQ(m.netName(m.fanin(cr, 1)), n_r1);
    EXPECT_FALSE(m.netName(s0_buf).isValid());
  }

  ASSERT_TRUE(design.names().isReadOnly());
  ModuleBuilder b(n_ro_mod);
  b.setNameInterner(&design.names());
  const ObjId clk = b.addPi(n_clk, 1);
  const ObjId d = b.addPi(n_d, 2);
  const RegClassId flop = flop_class(b);
  const ObjId s0 = add_sliced_reg(b, d, clk, flop, 0, 1);
  b.setNetName(s0, n_s0);
  b.addObjAttributes(s0, keep);
  const ObjId s0_buf = b.add(Op::kBuf, 1, {s0});
  b.addObjAttributes(s0_buf, keep);
  const ObjId ph_s = b.addPlaceholder(2);
  b.setNetName(ph_s, n_s);
  b.drivePlaceholder(ph_s, 0, s0_buf);
  b.drivePlaceholder(ph_s, 1, add_sliced_reg(b, d, clk, flop, 1, 1));
  b.addPo(n_ys, ph_s);
  const Module m = finishOrDie(std::move(b));
  EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  EXPECT_FALSE(m.netName(s0_buf).isValid());
}

TEST(ModuleBuilderTest,
     EscapedPiIgnoresFallbackBitRangeAndWidthZeroPlaceholderRejectsName)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  {
    ModuleBuilder b(n("escaped_pi_range"));
    b.setNameInterner(&design.names());
    const ObjId pi_a = b.addPi(n("a\\/b"), 2);
    const ObjId ph = b.addPlaceholder(2);
    b.setNetName(ph, n("a\\/b"), BitRange(3, 2));
    b.drivePlaceholder(ph, pi_a);

    const ObjId pi_c = b.addPi(n("c\\/d"), 2);
    const ObjId buf = b.add(Op::kBuf, 2, {pi_c});
    b.setNetName(buf, n("c\\/d"), BitRange(5, 4));
    b.addPo(n("ya"), ph);
    b.addPo(n("yc"), buf);

    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_FALSE(m.bitRange(pi_a).has_value());
    EXPECT_FALSE(m.bitRange(pi_c).has_value());
  }
  {
    ModuleBuilder b(n("w0_ph"));
    const ObjId p0 = b.addPlaceholder(0);
    b.setNetName(p0, NameId());
    EXPECT_TRUE(b.ok());
    b.setNetName(p0, n("bad"));
    EXPECT_FALSE(b.ok());
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("width-0 placeholder"));
  }
  {
    ModuleBuilder b(n("w0_inst_range"));
    const ObjId inst = b.add(Op::kInst, 0, {}, 0);
    b.setNetName(inst, n("bad"), BitRange(0, 0));
    EXPECT_FALSE(b.ok());
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("width-0 'inst'"));
  }
  for (const int kind : {0, 1, 2}) {
    ModuleBuilder b(n("range_without_name"));
    const ObjId a = b.addPi(n("a"), 4);
    ObjId target;
    if (kind == 0) {
      target = b.addPlaceholder(4);
    } else if (kind == 1) {
      target = b.add(Op::kNot, 4, {a});
    } else {
      target = b.addTriNet(4);
    }
    b.setNetName(target, NameId(), BitRange(3, 0));
    EXPECT_FALSE(b.ok()) << kind;
    EXPECT_THAT(finishError(std::move(b)),
                HasSubstr("requires a valid net name"));
  }
}

TEST(ModuleBuilderTest,
     PlainBufBypassSkipsAnchoredDriversAndTriNetsAndRanksFallbacks)
{
  struct AliasEvent
  {
    ObjId survivor;
    NameId dropped;
    NameId kept;
    bool operator==(const AliasEvent&) const = default;
  };
  class AliasRecorder : public ModuleEditObserver
  {
   public:
    void onAliasDropped(ObjId survivor, NameId dropped, NameId kept) override
    {
      aliases_.push_back(
          AliasEvent{.survivor = survivor, .dropped = dropped, .kept = kept});
    }
    const std::vector<AliasEvent>& aliases() const { return aliases_; }

   private:
    std::vector<AliasEvent> aliases_;
  };

  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const NameId f = n("a.sv");
  const auto add_sliced_reg = [](ModuleBuilder& b,
                                 ObjId d,
                                 ObjId clk,
                                 RegClassId flop,
                                 int lsb,
                                 int w) {
    const ObjId q = b.addRegisterOut(w, flop);
    b.addRegisterIn(q, {b.add(Op::kSlice, w, {d}, lsb), clk});
    return q;
  };

  AliasRecorder obs;
  ModuleBuilder b(n("plain_buf_anchored_and_rank"));
  b.setObserver(&obs);
  b.setNameInterner(&design.names());
  const ObjId clk = b.addPi(n("clk"), 1);
  const ObjId d = b.addPi(n("d"), 2);
  const RegClassId flop = b.regClasses().intern(RegClass::generic(
      RegFlags(),
      regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));

  const ObjId q0 = add_sliced_reg(b, d, clk, flop, 0, 1);
  b.addObjAttributes(q0, keep);
  const ObjId q1 = add_sliced_reg(b, d, clk, flop, 1, 1);
  const ObjId ph_q = b.addPlaceholder(2);
  b.setNetName(ph_q, n("q"));
  b.addObjAttributes(ph_q, keep);
  b.drivePlaceholder(ph_q, 0, q0);
  b.drivePlaceholder(ph_q, 1, q1);
  const ObjId plain_q0 = b.add(Op::kBuf, 1, {q0});
  b.setNetName(plain_q0, n("q[0]"));
  b.addPo(n("yq"), ph_q);
  b.addPo(n("ypq"), plain_q0);

  const ObjId qr = add_sliced_reg(b, d, clk, flop, 0, 1);
  b.setNetName(qr, n("qr"));
  b.addObjAttributes(qr, keep);
  const ObjId plain_qr = b.add(Op::kBuf, 1, {qr});
  b.setNetName(plain_qr, n("qr"), BitRange(0, 0));
  b.addPo(n("yqr"), plain_qr);

  const ObjId tn = b.addTriNet(1);
  b.addTriPort(n("io"), tn, syn::lir::TriPortDir::kInout);
  const ObjId plain_tn = b.add(Op::kBuf, 1, {tn});
  b.setNetName(plain_tn, n("tri_alias"));
  b.addPo(n("ytn"), plain_tn);

  // Fallback SourceLoc ranks by depth then (file, line), not ID; BitRange is
  // not adopted onto the already-named driver.
  const ObjId g = b.add(Op::kNot, 2, {d});
  b.setNetName(g, n("g"));
  const ObjId g_step = b.add(Op::kBuf, 2, {g});
  const ObjId g_deep = b.add(Op::kBuf, 2, {g_step});
  b.setNetName(g_deep, n("g"), BitRange(9, 8));
  b.setObjSourceLoc(g_deep, SourceLoc(f, 1));
  const ObjId g_late = b.add(Op::kBuf, 2, {g});
  b.setNetName(g_late, n("g"), BitRange(7, 6));
  b.setObjSourceLoc(g_late, SourceLoc(f, 20));
  const ObjId g_early = b.add(Op::kBuf, 2, {g});
  b.setNetName(g_early, n("g"), BitRange(5, 4));
  b.setObjSourceLoc(g_early, SourceLoc(f, 10));
  b.addPo(n("yg1"), g_deep);
  b.addPo(n("yg2"), g_late);
  b.addPo(n("yg3"), g_early);

  const Module m = finishOrDie(std::move(b));
  EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  EXPECT_FALSE(m.netName(q0).isValid());
  EXPECT_FALSE(m.bitRange(qr).has_value());
  EXPECT_FALSE(m.netName(tn).isValid());
  EXPECT_FALSE(m.bitRange(g).has_value());
  EXPECT_EQ(m.objSourceLoc(g), SourceLoc(f, 10));
  EXPECT_THAT(obs.aliases(),
              ::testing::IsSupersetOf({
                  AliasEvent{q0, n("q[0]"), NameId()},
                  AliasEvent{tn, n("tri_alias"), NameId()},
              }));

  // addNetAttributes() and addObjAttributes() validate isKnown() even with
  // empty attributes.
  ModuleBuilder bad(n("unknown_empty_attrs"));
  EXPECT_FALSE(bad.addNetAttributes(ObjId(999), ObjAttributes()).isValid());
  EXPECT_THAT(finishError(std::move(bad)), HasSubstr("unknown object"));
  ModuleBuilder bad_obj(n("unknown_empty_obj_attrs"));
  bad_obj.addObjAttributes(ObjId(999), ObjAttributes());
  EXPECT_FALSE(bad_obj.ok());
  EXPECT_THAT(finishError(std::move(bad_obj)), HasSubstr("unknown object"));
}

TEST(ModuleBuilderTest, RejectsPlaceholderAsOwnerOfAFan)
{
  ModuleBuilder b;
  EXPECT_FALSE(b.add(Op::kFan, 1, {b.addPlaceholder(1)}, 1).isValid());
  EXPECT_THAT(finishError(std::move(b)),
              HasSubstr("the owner of a kFan cannot be a placeholder"));
}

// A named, protected placeholder declares a net, so each of its pieces is a
// protected net with its part of the name, whatever drives it.
TEST(ModuleBuilderTest, EveryPieceOfAProtectedPlaceholderIsNamed)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  const auto flop_class = [](ModuleBuilder& b) {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  };
  const auto add_sliced_reg = [](ModuleBuilder& b,
                                 ObjId d,
                                 ObjId clk,
                                 RegClassId flop,
                                 int lsb,
                                 int w) {
    const ObjId q = b.addRegisterOut(w, flop);
    b.addRegisterIn(q, {b.add(Op::kSlice, w, {d}, lsb), clk});
    return q;
  };
  struct Ports
  {
    ObjId clk;
    ObjId d;  // 4 bits
  };
  // Builds a module with a kept placeholder "bus" of `width` bits, driven by
  // `drive`.
  const auto build =
      [&](int width,
          std::optional<BitRange> range,
          const std::function<void(ModuleBuilder&, ObjId, Ports)>& drive) {
        ModuleBuilder b(n("top"));
        b.setNameInterner(&design.names());
        b.setAllowUndriven(true);
        const Ports ports{.clk = b.addPi(n("clk"), 1), .d = b.addPi(n("d"), 4)};
        const ObjId bus = b.addPlaceholder(width);
        b.setNetName(bus, n("bus"), range);
        b.addObjAttributes(bus, ObjAttributes().setKeepValue());
        drive(b, bus, ports);
        b.addPo(n("y"), bus);
        Module m = finishOrDie(std::move(b));
        EXPECT_TRUE(checkWellFormed(design, m).ok())
            << checkWellFormed(design, m);
        return m;
      };
  // The names and ranges of the pieces, bit 0 first. All must be protected.
  const auto kept_names = [&](const Module& m) {
    const ObjId bus = m.fanin(m.outputs().back(), 0);
    EXPECT_EQ(m.op(bus), Op::kConcat);
    std::vector<std::string> names;
    for (const ObjId piece : m.fanins(bus)) {
      EXPECT_TRUE(m.objAttributes(piece).keepValue());
      const NameId name = m.netName(piece);
      const std::optional<BitRange> r = m.bitRange(piece);
      names.push_back(absl::StrCat(
          name.isValid() ? design.names().name(name) : "(none)",
          r.has_value() ? absl::StrCat(" [", r->left(), ":", r->right(), "]")
                        : ""));
    }
    return names;
  };

  // Registers, one of them behind a plain kBuf with another reader.
  EXPECT_THAT(
      kept_names(
          build(2,
                std::nullopt,
                [&](ModuleBuilder& b, ObjId bus, Ports p) {
                  const RegClassId flop = flop_class(b);
                  const ObjId buf = b.add(
                      Op::kBuf, 1, {add_sliced_reg(b, p.d, p.clk, flop, 0, 1)});
                  b.addPo(n("y_other"), buf);
                  b.drivePlaceholder(bus, 0, buf);
                  b.drivePlaceholder(
                      bus, 1, add_sliced_reg(b, p.d, p.clk, flop, 1, 1));
                })),
      ElementsAre("bus[0]", "bus[1]"));

  // The same, and the plain kBuf has a name. The register takes that name.
  {
    ObjId q0;
    const Module m = build(
        2, std::nullopt, [&](ModuleBuilder& b, ObjId bus, Ports p) {
          const RegClassId flop = flop_class(b);
          q0 = add_sliced_reg(b, p.d, p.clk, flop, 0, 1);
          const ObjId buf = b.add(Op::kBuf, 1, {q0});
          b.setNetName(buf, n("w"));
          b.drivePlaceholder(bus, 0, buf);
          b.drivePlaceholder(bus, 1, add_sliced_reg(b, p.d, p.clk, flop, 1, 1));
        });
    EXPECT_THAT(kept_names(m), ElementsAre("bus[0]", "bus[1]"));
    EXPECT_EQ(design.names().name(m.netName(q0)), "w");
  }

  // Logic.
  EXPECT_THAT(kept_names(build(
                  2,
                  std::nullopt,
                  [&](ModuleBuilder& b, ObjId bus, Ports p) {
                    const ObjId d0 = b.add(Op::kSlice, 1, {p.d}, 0);
                    b.drivePlaceholder(bus, 0, b.add(Op::kAnd, 1, {p.clk, d0}));
                    b.drivePlaceholder(bus, 1, b.add(Op::kBuf, 1, {p.clk}));
                  })),
              ElementsAre("bus[0]", "bus[1]"));

  // A piece of several bits takes its part of the range.
  EXPECT_THAT(kept_names(build(5,
                               BitRange(8, 4),
                               [&](ModuleBuilder& b, ObjId bus, Ports p) {
                                 b.drivePlaceholder(
                                     bus, 0, b.add(Op::kNot, 4, {p.d}));
                                 b.drivePlaceholder(bus, 4, p.clk);
                               })),
              ElementsAre("bus [7:4]", "bus[8]"));

  // Gaps that finish() fills with kUndriven are pieces too.
  EXPECT_THAT(kept_names(build(3,
                               std::nullopt,
                               [&](ModuleBuilder& b, ObjId bus, Ports p) {
                                 b.drivePlaceholder(
                                     bus, 1, b.add(Op::kNot, 1, {p.clk}));
                               })),
              ElementsAre("bus[0]", "bus[1]", "bus[2]"));
}

// A plain kBuf is an alias and goes away, so the piece name goes to the
// register behind it, and only if that register has no name yet.
TEST(ModuleBuilderTest, PlainBufPieceOfAnUnprotectedBusTakesNoName)
{
  class DropCounter : public ModuleEditObserver
  {
   public:
    void onAliasDropped(ObjId, NameId, NameId) override { ++count_; }
    int count() const { return count_; }

   private:
    int count_ = 0;
  };
  for (const bool named : {true, false}) {
    SCOPED_TRACE(named);
    Design design(kCheckWellFormed);
    const Design::ExclusiveWriteScope write(design);
    NameInterner& names = design.names();
    const auto n = [&](std::string_view s) { return names.intern(s); };
    DropCounter obs;
    ModuleBuilder b(n("top"));
    b.setNameInterner(&names);
    b.setObserver(&obs);
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 2);
    const RegClassId flop = b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
    const ObjId q0 = b.addRegisterOut(1, flop);
    b.addRegisterIn(q0, {b.add(Op::kSlice, 1, {d}, 0), clk});
    const ObjId q1 = b.addRegisterOut(1, flop);
    b.addRegisterIn(q1, {b.add(Op::kSlice, 1, {d}, 1), clk});
    if (named) {
      b.setNetName(q0, n("q0"));
    }
    const ObjId bus = b.addPlaceholder(2);
    b.setNetName(bus, n("bus"));
    b.setObjSourceLoc(bus, SourceLoc(n("f.sv"), 3));
    b.drivePlaceholder(bus, 0, b.add(Op::kBuf, 1, {q0}));
    b.drivePlaceholder(bus, 1, q1);
    b.addPo(n("y"), bus);
    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    EXPECT_EQ(names.name(m.netName(q0)), named ? "q0" : "bus[0]");
    EXPECT_EQ(names.name(m.netName(q1)), "bus[1]");
    EXPECT_EQ(m.objSourceLoc(q0).isValid(), !named);
    EXPECT_EQ(names.find("bus[0]").isValid(), !named);
    EXPECT_EQ(obs.count(), 0);
  }
}

// The closest alias names a net first, plain kBufs included. Then a register
// that is still unnamed takes the name of a bus bit that it drives.
TEST(ModuleBuilderTest, AliasesNameNetsBeforeBusBitsNameRegisters)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const auto n = [&](std::string_view s) { return design.names().intern(s); };
  struct Case
  {
    std::string_view label;
    std::string_view expected;
    // Builds a net from register `q` and input `d`, and returns its driver.
    std::function<ObjId(ModuleBuilder&, ObjId q, ObjId d)> build;
  };
  // A 2-bit bus with `bit0` and `d`.
  const auto add_bus = [&](ModuleBuilder& b, ObjId bit0, ObjId d) {
    const ObjId bus = b.addPlaceholder(2);
    b.drivePlaceholder(bus, 0, bit0);
    b.drivePlaceholder(bus, 1, d);
    b.addPo(n(absl::StrCat("y", bus.value())), bus);
    return bus;
  };
  const auto add_buf = [&](ModuleBuilder& b, ObjId driver) {
    return b.add(Op::kBuf, b.width(driver), {driver});
  };
  const auto name_through_buf = [&](ModuleBuilder& b, ObjId driver) {
    const ObjId alias = b.addPlaceholder(1);
    b.setNetName(alias, n("p"));
    b.drivePlaceholder(alias, add_buf(b, driver));
    b.addPo(n("y"), alias);
    return driver;
  };
  const Case kCases[] = {
      {
          .label = "a plain kBuf wins over a bus bit",
          .expected = "w",
          .build =
              [&](ModuleBuilder& b, ObjId q, ObjId d) {
                b.setNetName(add_bus(b, q, d), n("bus"));
                b.setNetName(add_buf(b, q), n("w"));
                return q;
              },
      },
      {
          .label = "a plain kBuf names the bus",
          .expected = "w[0]",
          .build =
              [&](ModuleBuilder& b, ObjId q, ObjId d) {
                b.setNetName(add_buf(b, add_bus(b, q, d)), n("w"));
                return q;
              },
      },
      {
          .label = "two plain kBufs before the bus",
          .expected = "a[0]",
          .build =
              [&](ModuleBuilder& b, ObjId q, ObjId d) {
                const ObjId bit0 = add_buf(b, add_buf(b, q));
                b.setNetName(add_bus(b, bit0, d), n("a"));
                return q;
              },
      },
      {
          .label = "a bus with its own name behind a plain kBuf",
          .expected = "a[0]",
          .build =
              [&](ModuleBuilder& b, ObjId q, ObjId d) {
                const ObjId alias = b.addPlaceholder(2);
                b.setNetName(alias, n("z"));
                b.drivePlaceholder(alias, add_bus(b, q, d));
                b.setNetName(add_bus(b, add_buf(b, q), d), n("a"));
                return q;
              },
      },
      {
          .label = "the alias steps before a kept kBuf count",
          .expected = "z[0]",
          .build =
              [&](ModuleBuilder& b, ObjId q, ObjId d) {
                const ObjId mid = b.addPlaceholder(1);
                b.drivePlaceholder(mid, q);
                const ObjId a = add_bus(b, mid, d);
                const ObjId z = add_bus(b, q, d);
                b.setNetName(a, n("a"));
                b.setNetName(z, n("z"));
                b.addObjAttributes(a, ObjAttributes().setKeepValue());
                b.addObjAttributes(z, ObjAttributes().setKeepValue());
                return q;
              },
      },
      {
          .label = "constant",
          .expected = "p",
          .build = [&](ModuleBuilder& b,
                       ObjId,
                       ObjId) { return name_through_buf(b, b.addConst(1, 1)); },
      },
      {
          .label = "kUndriven",
          .expected = "p",
          .build =
              [&](ModuleBuilder& b, ObjId, ObjId) {
                return name_through_buf(b, b.add(Op::kUndriven, 1, {}));
              },
      },
      {
          .label = "kLoopOut",
          .expected = "p",
          .build =
              [&](ModuleBuilder& b, ObjId, ObjId d) {
                const ObjId loop_out = b.addLoopOut(1);
                b.addLoopIn(loop_out, d);
                return name_through_buf(b, loop_out);
              },
      },
  };
  for (const Case& c : kCases) {
    SCOPED_TRACE(c.label);
    ModuleBuilder b(n("top"));
    b.setNameInterner(&design.names());
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 1);
    const ObjId q = b.addRegisterOut(
        1,
        b.regClasses().intern(RegClass::generic(
            RegFlags(),
            regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock))));
    b.addRegisterIn(q, {d, clk});
    b.addPo(n("q_out"), q);
    const ObjId driver = c.build(b, q, d);
    const Module m = finishOrDie(std::move(b));
    EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
    const NameId name = m.netName(driver);
    EXPECT_EQ(name.isValid() ? design.names().name(name) : "", c.expected);
  }
}

TEST(ModuleBuilderTest, InstallIntoARemovedModuleFails)
{
  Design design;
  const Design::ExclusiveWriteScope write(design);
  const auto add = [&](std::string_view name) {
    ModuleBuilder b(design.names().intern(name));
    b.addPo(pn(), b.addPi(pn(), 1));
    return addModuleOrFail(design, std::move(b));
  };
  const ModId src = add("src");
  const ModId removed = add("removed");
  ASSERT_TRUE(src.isValid() && removed.isValid());
  ASSERT_TRUE(design.removeModule(removed).ok());
  const absl::Status status
      = ModuleBuilder(design.module(src)).install(design, removed).status();
  EXPECT_EQ(status.code(), absl::StatusCode::kFailedPrecondition);
  EXPECT_THAT(status.message(), HasSubstr("is removed"));
}

// add() leaves the number of fanins to checkWellFormed(), so finish() must cope
// with a kBuf that has none or two.
TEST(ModuleBuilderTest, BusPieceFromAMalformedBufIsReported)
{
  for (const int num_fanins : {0, 2}) {
    SCOPED_TRACE(num_fanins);
    Design design;
    const Design::ExclusiveWriteScope write(design);
    ModuleBuilder b(design.names().intern("top"));
    const ObjId a = b.addPi(design.names().intern("a"), 1);
    const std::vector<ObjId> fanins(num_fanins, a);
    const ObjId bus = b.addPlaceholder(2);
    b.setNetName(bus, design.names().intern("bus"));
    b.drivePlaceholder(bus, 0, b.add(Op::kBuf, 1, fanins));
    b.drivePlaceholder(bus, 1, a);
    b.addPo(design.names().intern("y"), bus);
    const Module m = finishOrDie(std::move(b));
    EXPECT_THAT(checkWellFormed(design, m).message(), HasSubstr("(buf)"));
  }
}

// A sink has no value, so it cannot drive a placeholder.
TEST(ModuleBuilderTest, RejectsPlaceholderDrivenByASink)
{
  ModuleBuilder b;
  const ObjId po = b.addPo(NameId(), b.addPi(pn(), 1));
  const ObjId alias = b.addPlaceholder(1);
  b.setNetName(alias, NameId(7));
  b.drivePlaceholder(alias, po);
  EXPECT_THAT(finishError(std::move(b)),
              HasSubstr("(po) does not carry a value"));
}

// Also through a kBuf, which add() does not check, the port gets no name.
TEST(ModuleBuilderTest, UnnamedOutputBehindABufIsReported)
{
  ModuleBuilder b;
  const ObjId po = b.addPo(NameId(), b.addPi(pn(), 1));
  const ObjId alias = b.addPlaceholder(1);
  b.setNetName(alias, NameId(7));
  b.drivePlaceholder(alias, b.add(Op::kBuf, 1, {po}));
  EXPECT_THAT(finishError(std::move(b)), HasSubstr("output 0 has no name"));
}

TEST(ModuleBuilderTest, RejectsPieceBelowBitZero)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(), 1);
  b.drivePlaceholder(b.addPlaceholder(2), -1, a);
  EXPECT_THAT(finishError(std::move(b)), HasSubstr("are outside placeholder"));
}

// A port that lacks a name does not take the one of a protected placeholder.
TEST(ModuleBuilderTest, UnnamedPortBehindAProtectedPlaceholderIsReported)
{
  for (const bool writable_names : {true, false}) {
    SCOPED_TRACE(writable_names);
    Design design;
    const Design::ExclusiveWriteScope write(design);
    const auto n = [&](std::string_view s) { return design.names().intern(s); };
    ModuleBuilder b(n("top"));
    if (writable_names) {
      b.setNameInterner(&design.names());
    }
    const ObjId unnamed = b.addPi(NameId(), 1);
    const ObjId named = b.addPi(n("b"), 1);
    const ObjId bus = b.addPlaceholder(2);
    b.setNetName(bus, n("bus"));
    b.addObjAttributes(bus, ObjAttributes().setKeepValue());
    b.drivePlaceholder(bus, 0, unnamed);
    b.drivePlaceholder(bus, 1, named);
    b.addPo(n("y"), bus);
    EXPECT_THAT(finishError(std::move(b)), HasSubstr("input 0 has no name"));
  }
}

// A protected net is declared once. A second declaration makes a second net
// with the same name.
TEST(ModuleBuilderTest, ProtectedNetDeclaredTwiceIsRejected)
{
  enum class Shape
  {
    kObjectAndPlaceholder,
    kTwoInAChain,
    kTwoSideBySide,
  };
  for (const Shape shape : {
           Shape::kObjectAndPlaceholder,
           Shape::kTwoInAChain,
           Shape::kTwoSideBySide,
       }) {
    SCOPED_TRACE(static_cast<int>(shape));
    Design design(kCheckWellFormed);
    const Design::ExclusiveWriteScope write(design);
    const auto n = [&](std::string_view s) { return design.names().intern(s); };
    ModuleBuilder b(n("top"));
    b.setNameInterner(&design.names());
    const ObjId clk = b.addPi(n("clk"), 1);
    const ObjId d = b.addPi(n("d"), 1);
    const RegClassId flop = b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
    const ObjId q = b.addRegisterOut(1, flop);
    b.addRegisterIn(q, {d, clk});
    const auto declare = [&](ObjId id) {
      b.setNetName(id, n("net"));
      b.addObjAttributes(id, ObjAttributes().setKeepValue());
      return id;
    };
    ObjId first = q;
    if (shape == Shape::kObjectAndPlaceholder) {
      declare(q);
    } else {
      first = declare(b.addPlaceholder(1));
      b.drivePlaceholder(first, q);
    }
    const ObjId second = declare(b.addPlaceholder(1));
    b.drivePlaceholder(second, shape == Shape::kTwoSideBySide ? q : first);
    b.addPo(n("y0"), first);
    b.addPo(n("y1"), second);
    const Module m = finishOrDie(std::move(b));
    EXPECT_THAT(checkWellFormed(design, m).message(),
                HasSubstr("constrained net name"));
  }
}

TEST(ModuleBuilderTest, AliasDropComparesOnlyNetNames)
{
  struct AliasEvent
  {
    ObjId survivor;
    NameId dropped;
    NameId kept;
    bool operator==(const AliasEvent&) const = default;
  };
  class AliasRecorder : public ModuleEditObserver
  {
   public:
    void onAliasDropped(ObjId survivor, NameId dropped, NameId kept) override
    {
      aliases_.push_back(
          AliasEvent{.survivor = survivor, .dropped = dropped, .kept = kept});
    }
    const std::vector<AliasEvent>& aliases() const { return aliases_; }

   private:
    std::vector<AliasEvent> aliases_;
  };

  const ObjAttributes keep = ObjAttributes().setKeepValue();
  Design design{kCheckWellFormed};
  const Design::ExclusiveWriteScope write(design);
  NameInterner& names = design.names();
  auto n = [&](std::string_view s) { return names.intern(s); };

  AliasRecorder obs;
  ModuleBuilder b(n("port_alias_drop"));
  b.setNameInterner(&names);
  b.setObserver(&obs);

  const ObjId pi = b.addPi(n("a\\/b"), 1);
  b.addObjAttributes(pi, keep);
  const ObjId ph_pi = b.addPlaceholder(1);
  b.setNetName(ph_pi, n("a\\/b"));
  b.drivePlaceholder(ph_pi, pi);
  const ObjId ph_pi_other = b.addPlaceholder(1);
  b.setNetName(ph_pi_other, n("pi_alias"));
  b.drivePlaceholder(ph_pi_other, pi);

  const ObjId tn = b.addTriNet(1);
  b.addTriPort(n("io"), tn, syn::lir::TriPortDir::kInout);
  b.addObjAttributes(tn, keep);
  const ObjId ph_tn = b.addPlaceholder(1);
  b.setNetName(ph_tn, n("io"));
  b.drivePlaceholder(ph_tn, tn);
  const ObjId buf_tn = b.add(Op::kBuf, 1, {tn});
  b.setNetName(buf_tn, n("io"));
  const ObjId ph_tn_other = b.addPlaceholder(1);
  b.setNetName(ph_tn_other, n("tn_alias"));
  b.drivePlaceholder(ph_tn_other, tn);

  b.addPo(n("y0"), ph_pi);
  b.addPo(n("y1"), ph_pi_other);
  b.addPo(n("y2"), ph_tn);
  b.addPo(n("y3"), buf_tn);
  b.addPo(n("y4"), ph_tn_other);

  const Module m = finishOrDie(std::move(b));
  EXPECT_TRUE(checkWellFormed(design, m).ok()) << checkWellFormed(design, m);
  EXPECT_THAT(
      obs.aliases(),
      ::testing::UnorderedElementsAre(AliasEvent{pi, n("pi_alias"), n("a\\/b")},
                                      AliasEvent{tn, n("io"), NameId()},
                                      AliasEvent{tn, n("io"), NameId()},
                                      AliasEvent{tn, n("tn_alias"), NameId()}));
}

}  // namespace
}  // namespace syn::test

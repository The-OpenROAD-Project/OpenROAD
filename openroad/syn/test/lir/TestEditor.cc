// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/TriTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::BitRange;
using ::syn::lir::checkWellFormed;
using ::syn::lir::ConstView;
using ::syn::lir::Design;
using ::syn::lir::EditMode;
using ::syn::lir::Editor;
using ::syn::lir::IdRemap;
using ::syn::lir::kFaninCountEscape;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::NameInterner;
using ::syn::lir::ObjAttributes;
using ::syn::lir::ObjId;
using ::syn::lir::ObjIndex;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::RegInit;
using ::syn::lir::RegOutput;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::SourceLoc;
using ::syn::lir::TriPortDir;

// A fresh port name, interned in `design`: every call returns a new one.
NameId pn(Design& design)
{
  static int next = 0;
  return design.names().intern(absl::StrCat("port", next++));
}

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Pair;

class EditorTest : public ::testing::Test
{
 protected:
  // A plain flip-flop class, interned in the module being built.
  static RegClassId flop(ModuleBuilder& b)
  {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  }

  // (fanout object, fanin index) pairs, sorted.
  static std::vector<std::pair<ObjIndex, int>> fanoutList(Editor& editor,
                                                          ObjId id)
  {
    std::vector<std::pair<ObjIndex, int>> result;
    for (const Editor::Fanout& fanout : editor.fanouts(id)) {
      result.emplace_back(fanout.object.value(), fanout.index);
    }
    std::ranges::sort(result);
    return result;
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
};

TEST_F(EditorTest, AddKeepsOrderUntilAFaninPointsForward)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId x = b.add(Op::kAnd, 8, {a, c});
  const ObjId po = b.addPo(pn(design_), x);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  const int64_t revision = m.revision();

  Editor e(m);
  const ObjId y = e.add(Op::kXor, 8, {a, x});
  EXPECT_EQ(y, ObjId(4));
  EXPECT_EQ(m.revision(), revision + 1);
  const ObjId k = e.addConst(8, 3);
  EXPECT_TRUE(m.isInlineConst(k));
  EXPECT_TRUE(m.isOrdered());

  e.setFanin(po, 0, y);  // the Po (3) now reads a later object (4)
  EXPECT_FALSE(m.isOrdered());
  EXPECT_EQ(m.revision(), revision + 3);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, FanoutsFollowEdits)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId x = b.add(Op::kAnd, 8, {a, c});
  const ObjId y = b.add(Op::kOr, 8, {x, a});
  const ObjId po = b.addPo(pn(design_), y);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  EXPECT_THAT(fanoutList(e, a),
              ElementsAre(Pair(x.value(), 0), Pair(y.value(), 1)));
  EXPECT_FALSE(e.hasFanouts(po));
  EXPECT_TRUE(e.hasFanouts(y));

  e.setFanin(y, 1, c);
  EXPECT_EQ(e.numFanouts(a), 1);
  EXPECT_THAT(fanoutList(e, c),
              ElementsAre(Pair(x.value(), 1), Pair(y.value(), 1)));

  // Growing moves the fanins to the end of the arena.
  const size_t arena = m.faninArenaSize();
  e.setFanins(x, {a, c, a});
  EXPECT_THAT(m.fanins(x), ElementsAre(a, c, a));
  EXPECT_EQ(m.faninArenaSize(), arena + 3);
  EXPECT_THAT(fanoutList(e, a),
              ElementsAre(Pair(x.value(), 0), Pair(x.value(), 2)));

  // Shrinking reuses the slots.
  e.setFanins(x, {c, a});
  EXPECT_THAT(m.fanins(x), ElementsAre(c, a));
  EXPECT_EQ(m.faninArenaSize(), arena + 3);
  EXPECT_THAT(fanoutList(e, a), ElementsAre(Pair(x.value(), 1)));
  EXPECT_THAT(fanoutList(e, c),
              ElementsAre(Pair(x.value(), 0), Pair(y.value(), 1)));
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, EscapedFaninCountsGrowAndShrink)
{
  constexpr int kBits = 70000;
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId cat = b.add(Op::kConcat, 2, {a, a});
  b.addPo(pn(design_), cat);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  e.setFanins(cat, std::vector<ObjId>(kBits, a));
  EXPECT_EQ(m.record(cat).fanin_count, kFaninCountEscape);
  EXPECT_EQ(m.faninCount(cat), kBits);
  EXPECT_EQ(e.numFanouts(a), kBits);

  e.setFanins(cat, {a, a});
  EXPECT_EQ(m.faninCount(cat), 2);
  EXPECT_EQ(e.numFanouts(a), 2);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, TransferFanoutsMovesEveryFanout)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId c = b.addPi(pn(design_), 1);
  const ObjId n = b.add(Op::kNot, 1, {a});
  const ObjId x = b.add(Op::kAnd, 1, {n, c});
  const ObjId y = b.add(Op::kOr, 1, {n, a});
  b.addPo(pn(design_), x);
  b.addPo(pn(design_), y);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  EXPECT_EQ(e.numFanouts(n), 2);
  EXPECT_EQ(e.transferFanouts(n, c), 2);
  EXPECT_THAT(m.fanins(x), ElementsAre(c, c));
  EXPECT_THAT(m.fanins(y), ElementsAre(c, a));
  EXPECT_FALSE(e.hasFanouts(n));
  EXPECT_THAT(
      fanoutList(e, c),
      ElementsAre(Pair(x.value(), 0), Pair(x.value(), 1), Pair(y.value(), 0)));
  e.remove(n);
  EXPECT_TRUE(m.isDead(n));
  EXPECT_THAT(fanoutList(e, a), ElementsAre(Pair(y.value(), 1)));
  EXPECT_TRUE(m.isOrdered());
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, ReplaceWithANewObject)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId n = b.add(Op::kNot, 1, {a});
  const ObjId po = b.addPo(pn(design_), n);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  const ObjId inv = e.add(Op::kXor, 1, {a, e.addConst(1, 1)});
  e.replace(n, inv);
  EXPECT_TRUE(m.isDead(n));
  EXPECT_EQ(m.fanin(po, 0), inv);
  EXPECT_FALSE(m.isOrdered());
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, RemovingARegisterRemovesItsInput)
{
  ModuleBuilder b;
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId d = b.addPi(pn(design_), 4);
  const ObjId q = b.addRegisterOut(4, flop(b));
  const ObjId q_in = b.addRegisterIn(q, {d, clk});
  b.addPo(pn(design_), d);
  const ObjId hold = b.addRegisterOut(1, flop(b));  // hold <= hold
  const ObjId hold_in = b.addRegisterIn(hold, {hold, clk});
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  EXPECT_EQ(e.numFanouts(d), 2);
  e.remove(q);
  EXPECT_TRUE(m.isDead(q));
  EXPECT_TRUE(m.isDead(q_in));
  EXPECT_EQ(e.numFanouts(d), 1);

  e.remove(hold);  // its only fanout is its own input
  EXPECT_TRUE(m.isDead(hold));
  EXPECT_TRUE(m.isDead(hold_in));
  EXPECT_FALSE(e.hasFanouts(clk));
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, SweepRemovesDeadLogicAndRegisterLoops)
{
  ModuleBuilder b;
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId a = b.addPi(pn(design_), 4);
  b.add(Op::kNot, 4, {a});                       // unused
  const ObjId q = b.addRegisterOut(4, flop(b));  // q <= q + 1, unread
  const ObjId inc = b.add(Op::kAdd, 4, {q, b.addConst(4, 1)});
  b.addRegisterIn(q, {inc, clk});
  b.addPo(pn(design_), b.add(Op::kXor, 4, {a, a}));
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  const int64_t revision = m.revision();

  Editor e(m);
  EXPECT_EQ(e.numFanouts(a), 3);
  EXPECT_EQ(e.sweep(), 5);  // not, q, const, add, q's input
  EXPECT_EQ(e.numFanouts(a), 2);
  EXPECT_FALSE(e.hasFanouts(clk));
  EXPECT_FALSE(m.isDead(clk));  // Pis stay
  EXPECT_EQ(m.revision(), revision + 1);
  EXPECT_EQ(e.sweep(), 0);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// Malformed modules the builder cannot produce, caught by checkWellFormed.
TEST_F(EditorTest, WellFormedCatchesBrokenEdits)
{
  struct Case
  {
    std::function<void(Editor&)> edit;
    std::string message;
  };
  // Objects: a 0, n 1, x 2, po 3, spare 4, clk 5, q 6, q_in 7, r 8, r_in 9.
  // (A broken pair link is refused by the Editor itself.)
  const ObjId a(0), n(1), x(2), po(3), spare(4), q(6);
  const std::vector<Case> cases = {
      {
          .edit =
              [&](Editor& e) {
                e.remove(spare);
                e.setFanin(x, 0, spare);
              },
          .message = "object 2 (not): fanin 0 (4) is dead",
      },
      {
          .edit = [&](Editor& e) { e.setFanin(x, 0, po); },
          .message = "object 2 (not): fanin 0 (3, po) does not carry a value",
      },
      {
          .edit = [&](Editor& e) { e.setFanins(n, {a, a}); },
          .message = "object 1 (not): has 2 fanins, expected 1",
      },
      {
          .edit = [&](Editor& e) { e.setData(q, 42); },
          .message = "RegClassId 42 is not in the pool",
      },
  };
  for (const Case& c : cases) {
    ModuleBuilder b;
    const RegClassId reg_class = flop(b);
    const ObjId pa = b.addPi(pn(design_), 1);
    const ObjId pnot = b.add(Op::kNot, 1, {pa});
    b.addPo(pn(design_), b.add(Op::kNot, 1, {pnot}));
    b.add(Op::kNot, 1, {pa});
    const ObjId clk = b.addPi(pn(design_), 1);
    const ObjId pq = b.addRegisterOut(1, reg_class);
    b.addRegisterIn(pq, {pq, clk});
    const ObjId pr = b.addRegisterOut(1, reg_class);
    b.addRegisterIn(pr, {pr, clk});
    const ModId mod_id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(mod_id.isValid());
    Module& m = design_.module(mod_id);
    ASSERT_TRUE(checkWellFormed(design_, m).ok());

    Editor e(m);
    c.edit(e);
    const absl::Status status = checkWellFormed(design_, m);
    EXPECT_THAT(status.message(), HasSubstr(c.message));
#ifndef NDEBUG
    EXPECT_EQ(e.commit(design_), status);
#endif
  }
}

TEST(EditorDesignTest, EditsWorkWhileTheDesignIsReadOnly)
{
  Design design(kCheckWellFormed);
  ModId id;
  {
    Design::ExclusiveWriteScope write(design);
    ModuleBuilder b(design.names().intern("m"));
    const ObjId a = b.addPi(pn(design), 8);
    b.addPo(pn(design), b.add(Op::kNot, 8, {a}));
    id = addModuleOrFail(design, std::move(b));
  }
  ASSERT_TRUE(design.isReadOnly());

  Module& m = design.module(id);
  Editor e(m);
  const ObjId sum = e.add(Op::kAdd, 8, {ObjId(0), e.addConst(8, 5)});
  e.setFanin(m.outputs()[0], 0, sum);
  EXPECT_EQ(e.sweep(), 1);  // the old Not
  EXPECT_TRUE(e.commit(design).ok()) << e.commit(design);
  EXPECT_EQ(design.consts().size(), 0u);
}

TEST_F(EditorTest, RenamesPortsAndRejectsDuplicatePortNames)
{
  const NameId in_name = design_.names().intern("in0");
  const NameId out_name = design_.names().intern("out0");
  const NameId renamed = design_.names().intern("in0_new");
  ModuleBuilder b;
  const ObjId a = b.addPi(in_name, 1);
  const ObjId y = b.addPo(out_name, a);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  {
    Editor e(m);
    e.setNetName(a, renamed);
    EXPECT_EQ(m.inputName(0), renamed);
    EXPECT_EQ(m.netName(a), renamed);
    EXPECT_TRUE(e.commit(design_).ok());
  }
  {
    Editor e(m);
    e.setNetName(y, renamed);  // collides with input 0
    EXPECT_THAT(checkWellFormed(design_, m).message(),
                HasSubstr("input 0 and output 0 have the same name"));
  }
}

// EditMode::kBulk -------------------------------------------------------------

TEST_F(EditorTest, BulkReplaceIsDeferredUntilCompact)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId x1 = b.add(Op::kAnd, 8, {a, c});
  const ObjId x2 = b.add(Op::kAnd, 8, {a, c});
  const ObjId y = b.add(Op::kNot, 8, {x2});
  const ObjId po = b.addPo(pn(design_), y);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m, EditMode::kBulk);
  EXPECT_EQ(e.mode(), EditMode::kBulk);
  e.replace(x2, x1);
  EXPECT_TRUE(m.isDead(x2));
  EXPECT_EQ(m.fanin(y, 0), x2);  // not applied yet
  EXPECT_EQ(e.resolve(x2), x1);
  EXPECT_EQ(e.resolve(y), y);
  EXPECT_TRUE(m.isOrdered());  // x1 comes before x2

  const IdRemap remap = e.compact();
  EXPECT_FALSE(remap(x2).isValid());
  EXPECT_EQ(m.fanin(remap(y), 0), remap(x1));
  EXPECT_EQ(m.fanin(remap(po), 0), remap(y));
  EXPECT_EQ(e.resolve(remap(y)), remap(y));  // the redirects are gone
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, BulkRedirectsChainAndApplyToEveryReader)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId n1 = b.add(Op::kNot, 8, {a});
  const ObjId n2 = b.add(Op::kNot, 8, {a});
  const ObjId n3 = b.add(Op::kNot, 8, {a});
  const ObjId x = b.add(Op::kXor, 8, {n2, n3, n3});
  const ObjId po2 = b.addPo(pn(design_), n2);
  b.addPo(pn(design_), x);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m, EditMode::kBulk);
  e.replace(n3, n2);
  e.replace(n2, n1);  // n3 -> n2 -> n1
  EXPECT_EQ(e.resolve(n3), n1);
  e.applyRedirects();
  EXPECT_THAT(m.fanins(x), ElementsAre(n1, n1, n1));
  EXPECT_EQ(m.fanin(po2, 0), n1);
  EXPECT_EQ(e.resolve(n3), n3);  // forgotten once applied
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, BulkRedirectToALaterObjectClearsOrdered)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId n = b.add(Op::kNot, 8, {a});
  const ObjId y = b.add(Op::kNot, 8, {n});
  b.addPo(pn(design_), y);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m, EditMode::kBulk);
  const ObjId later = e.add(Op::kNot, 8, {a});
  EXPECT_TRUE(m.isOrdered());
  e.replace(n, later);  // y now reads a larger id
  EXPECT_FALSE(m.isOrdered());
  const IdRemap remap = e.compact();
  EXPECT_TRUE(m.isOrdered());
  EXPECT_EQ(m.fanin(remap(y), 0), remap(later));
  EXPECT_LT(remap(later).value(), remap(y).value());
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, BulkReplaceOfAPiKeepsThePi)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId po = b.addPo(pn(design_), b.add(Op::kNot, 8, {c}));
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m, EditMode::kBulk);
  e.replace(c, a);
  EXPECT_FALSE(m.isDead(c));
  EXPECT_TRUE(e.compact().isIdentity());  // nothing died
  EXPECT_EQ(m.fanin(m.fanin(po, 0), 0), a);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, BulkRedirectsAreAppliedBySweepAndDestruction)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId n = b.add(Op::kNot, 8, {a});
  const ObjId x1 = b.add(Op::kAnd, 8, {a, c});
  const ObjId x2 = b.add(Op::kXor, 8, {n, c});  // the only reader of n
  const ObjId po = b.addPo(pn(design_), x2);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  {
    Editor e(m, EditMode::kBulk);
    e.replace(x2, x1);
    EXPECT_EQ(e.sweep(), 1);  // n: its reader x2 was redirected away
    EXPECT_TRUE(m.isDead(n));
    EXPECT_EQ(m.fanin(po, 0), x1);
  }
  {
    Editor e(m, EditMode::kBulk);
    const ObjId y = e.add(Op::kNot, 8, {x1});
    e.setFanin(po, 0, y);
    e.replace(y, e.add(Op::kNot, 8, {x1}));
  }  // the destructor applies the pending redirect
  EXPECT_EQ(m.op(m.fanin(po, 0)), Op::kNot);
  EXPECT_FALSE(m.isDead(m.fanin(po, 0)));
  EXPECT_TRUE(checkWellFormed(design_, m).ok()) << checkWellFormed(design_, m);
}

TEST_F(EditorTest, ResolveIsTheIdentityInIncrementalMode)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId n1 = b.add(Op::kNot, 8, {a});
  const ObjId n2 = b.add(Op::kNot, 8, {a});
  const ObjId po = b.addPo(pn(design_), n2);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  EXPECT_EQ(e.mode(), EditMode::kIncremental);
  e.replace(n2, n1);
  EXPECT_EQ(e.resolve(n2), n2);
  EXPECT_EQ(m.fanin(po, 0), n1);  // applied at once
}

// Child modules for the instance tests: `name` maps a `width`-bit input to a
// `width`-bit output through a kNot.
ModId addChild(Design& design, std::string_view name, int width)
{
  ModuleBuilder builder(design.names().intern(name));
  const ObjId a = builder.addPi(design.names().intern("a"), width);
  builder.addPo(design.names().intern("y"), builder.add(Op::kNot, width, {a}));
  return addModuleOrFail(design, std::move(builder));
}

TEST(EditorInstanceTest, SetInstModuleRetargetsToTheSameInterface)
{
  Design design(kCheckWellFormed);
  Design::ExclusiveWriteScope write(design);
  const ModId inv = addChild(design, "inv", 4);
  const ModId other = addChild(design, "other", 4);
  const ModId wide = addChild(design, "wide", 8);

  ModuleBuilder builder(design.names().intern("top"));
  const ObjId a = builder.addPi(design.names().intern("a"), 4);
  const ObjId inst = builder.add(Op::kInst, 0, {a}, inv.value());
  builder.addPo(design.names().intern("y"),
                builder.add(Op::kFan, 4, {inst}, 0));
  const ModId top = addModuleOrFail(design, std::move(builder));
  ASSERT_TRUE(top.isValid());
  ASSERT_TRUE(checkWellFormed(design).ok());

  Module& m = design.module(top);
  Editor editor(m);
  const int64_t revision = m.revision();
  ASSERT_TRUE(editor.setInstModule(design, inst, other).ok());
  EXPECT_EQ(m.instModule(inst), other);
  EXPECT_GT(m.revision(), revision);
  EXPECT_TRUE(checkWellFormed(design).ok());

  EXPECT_EQ(editor.setInstModule(design, inst, wide).code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(editor.setInstModule(design, a, inv).code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(editor.setInstModule(design, inst, ModId(99)).code(),
            absl::StatusCode::kNotFound);
  ASSERT_TRUE(design.removeModule(inv).ok());
  EXPECT_EQ(editor.setInstModule(design, inst, inv).code(),
            absl::StatusCode::kFailedPrecondition);
  EXPECT_EQ(m.instModule(inst), other);
}

// Metadata (Editor::migrateNetMetadata) ---------------------------------------

TEST_F(EditorTest, ReplaceMovesTheNameAndLocationToAnUnnamedNet)
{
  const NameId name = design_.names().intern("n");
  const SourceLoc loc(design_.names().intern("top.sv"), 3);
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId n = b.add(Op::kNot, 1, {a});
  b.setNetName(n, name);
  b.setObjSourceLoc(n, loc);
  const ObjId po = b.addPo(pn(design_), n);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  const ObjId inv = e.add(Op::kXor, 1, {a, e.addConst(1, 1)});
  e.replace(n, inv);
  EXPECT_EQ(m.fanin(po, 0), inv);
  EXPECT_EQ(m.netName(inv), name);
  EXPECT_EQ(m.objSourceLoc(inv), loc);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, ReplaceKeepsTheNameAndLocationOfANamedReplacement)
{
  NameInterner& names = design_.names();
  const SourceLoc loc_n(names.intern("top.sv"), 3);
  const SourceLoc loc_y(names.intern("top.sv"), 4);
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId n = b.add(Op::kNot, 1, {a});
  b.setNetName(n, names.intern("n"));
  b.setObjSourceLoc(n, loc_n);
  const ObjId y = b.add(Op::kXor, 1, {a, b.addConst(1, 1)});
  b.setNetName(y, names.intern("y"));
  b.setObjSourceLoc(y, loc_y);
  b.addPo(pn(design_), n);
  b.addPo(pn(design_), y);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  e.replace(n, y);  // the first name wins; n's is dropped
  EXPECT_EQ(names.name(m.netName(y)), "y");
  EXPECT_EQ(m.objSourceLoc(y), loc_y);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// Ports and register and loop outputs keep their identity: a replaced
// object's name and location do not move onto them. An instance's kFan is a
// net and takes them.
TEST_F(EditorTest, ReplaceOntoPortsAndStateOutputsMovesNothing)
{
  NameInterner& names = design_.names();
  const ModId inv = addChild(design_, "inv", 1);
  const SourceLoc loc(names.intern("top.sv"), 5);
  ModuleBuilder b;
  const ObjId clk = b.addPi(pn(design_), 1);
  const NameId a_name = pn(design_);
  const ObjId a = b.addPi(a_name, 1);
  const ObjId q = b.addRegisterOut(1, flop(b));
  b.addRegisterIn(q, {a, clk});
  const ObjId lp = b.addLoopOut(1);
  b.addLoopIn(lp, a);
  const ObjId inst = b.add(Op::kInst, 0, {a}, inv.value());
  const ObjId fan = b.add(Op::kFan, 1, {inst}, 0);
  std::vector<ObjId> nots;
  for (int k = 0; k < 4; ++k) {
    const ObjId n = b.add(Op::kNot, 1, {clk});
    b.setNetName(n, names.intern(absl::StrCat("n", k)));
    b.setObjSourceLoc(n, loc);
    b.addPo(pn(design_), n);
    nots.push_back(n);
  }
  b.addPo(pn(design_), q);
  b.addPo(pn(design_), lp);
  b.addPo(pn(design_), fan);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  e.replace(nots[0], a);
  e.replace(nots[1], q);
  e.replace(nots[2], lp);
  EXPECT_EQ(m.netName(a), a_name);
  EXPECT_FALSE(m.objSourceLoc(a).isValid());
  EXPECT_FALSE(m.netName(q).isValid());
  EXPECT_FALSE(m.objSourceLoc(q).isValid());
  EXPECT_FALSE(m.netName(lp).isValid());
  EXPECT_FALSE(m.objSourceLoc(lp).isValid());
  e.replace(nots[3], fan);
  EXPECT_EQ(names.name(m.netName(fan)), "n3");
  EXPECT_EQ(m.objSourceLoc(fan), loc);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// A port name stays on its port: replacing a Pi does not move it.
TEST_F(EditorTest, ReplacingAPiKeepsThePortName)
{
  ModuleBuilder b;
  const NameId c_name = pn(design_);
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId c = b.addPi(c_name, 1);
  const ObjId po = b.addPo(pn(design_), b.add(Op::kNot, 1, {c}));
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  const ObjId inv = e.add(Op::kNot, 1, {a});
  e.replace(c, inv);
  EXPECT_EQ(m.fanin(m.fanin(po, 0), 0), inv);
  EXPECT_FALSE(m.netName(inv).isValid());
  EXPECT_EQ(m.netName(c), c_name);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(EditorTest, BulkRedirectChainsPassTheNameToTheFinalTarget)
{
  NameInterner& names = design_.names();
  const SourceLoc loc(names.intern("top.sv"), 6);
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId n1 = b.add(Op::kNot, 8, {a});
  const ObjId n2 = b.add(Op::kNot, 8, {a});
  const ObjId n3 = b.add(Op::kNot, 8, {a});
  b.setNetName(n3, names.intern("n3"));
  b.setObjSourceLoc(n3, loc);
  b.addPo(pn(design_), b.add(Op::kXor, 8, {n1, n2, n3}));
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m, EditMode::kBulk);
  e.replace(n3, n2);
  e.replace(n2, n1);  // n3 -> n2 -> n1: n2 passes n3's name on
  EXPECT_EQ(names.name(m.netName(n1)), "n3");
  EXPECT_EQ(m.objSourceLoc(n1), loc);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// transferFanouts() moves readers only: no name, location or attribute.
TEST_F(EditorTest, TransferFanoutsMovesNoMetadata)
{
  NameInterner& names = design_.names();
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId n = b.add(Op::kNot, 1, {a});
  const ObjId and1 = b.add(Op::kAnd, 1, {n, b.addConst(1, 1)});
  b.setNetName(and1, names.intern("x"));
  b.setObjSourceLoc(and1, SourceLoc(names.intern("top.sv"), 7));
  const ObjId po = b.addPo(pn(design_), and1);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  Editor e(m);
  EXPECT_EQ(e.transferFanouts(and1, n), 1);
  e.remove(and1);
  EXPECT_EQ(m.fanin(po, 0), n);
  EXPECT_FALSE(m.netName(n).isValid());
  EXPECT_FALSE(m.objSourceLoc(n).isValid());
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// Instance names (kCell, mapped kRegOut) are not net names: they neither
// take a net name nor give theirs away. The cell ids are placeholders.
TEST(EditorMetadataTest, InstanceNamesAreNotNetNames)
{
  Design design;
  Design::ExclusiveWriteScope write(design);
  NameInterner& names = design.names();
  const SourceLoc loc(names.intern("top.sv"), 8);
  ModuleBuilder b(names.intern("top"));
  const ObjId a = b.addPi(names.intern("a"), 1);
  const ObjId cell = b.add(Op::kCell, 1, {a}, 0);
  const ObjId n = b.add(Op::kNot, 1, {a});
  b.setNetName(n, names.intern("n"));
  b.setObjSourceLoc(n, loc);
  const ObjId u12 = b.add(Op::kCell, 1, {a}, 0);
  b.setInstName(u12, names.intern("U12"));
  b.addPo(names.intern("y0"), cell);
  b.addPo(names.intern("y2"), n);
  b.addPo(names.intern("y3"), u12);
  const ModId top = addModuleOrFail(design, std::move(b));
  ASSERT_TRUE(top.isValid());
  Module& m = design.module(top);
  EXPECT_EQ(m.instName(u12), names.intern("U12"));
  EXPECT_FALSE(m.netName(u12).isValid());

  Editor e(m);
  e.replace(n, cell);
  EXPECT_EQ(m.netName(cell), names.intern("n"));
  EXPECT_FALSE(m.instName(cell).isValid());
  EXPECT_EQ(m.objSourceLoc(cell), loc);
  // A net that replaces a cell does not take its instance name.
  const ObjId gate = e.add(Op::kNot, 1, {a});
  e.replace(u12, gate);
  EXPECT_FALSE(m.netName(gate).isValid());
  EXPECT_FALSE(m.instName(gate).isValid());
}

// Identity (Editor.h): owners and kFans -------------------------------------

constexpr int kQN = static_cast<int>(RegOutput::kQN);

// A child with two outputs: y = ~a, z = a.
ModId addPairChild(Design& design, int width)
{
  NameInterner& names = design.names();
  ModuleBuilder builder(names.intern("pair"));
  const ObjId a = builder.addPi(names.intern("a"), width);
  builder.addPo(names.intern("y"), builder.add(Op::kNot, width, {a}));
  builder.addPo(names.intern("z"), builder.add(Op::kBuf, width, {a}));
  return addModuleOrFail(design, std::move(builder));
}

// The live kFans reading `owner`.
std::vector<ObjId> liveFans(Editor& e, ObjId owner)
{
  std::vector<ObjId> fans;
  for (const Editor::Fanout& f : e.fanouts(owner)) {
    if (e.module().op(f.object) == Op::kFan) {
      fans.push_back(f.object);
    }
  }
  return fans;
}

// Generic registers with read QN kFans: replace() moves the readers of each
// output, so the survivor keeps one QN kFan; a survivor without one gets it.
TEST_F(EditorTest, ReplaceMergesRegistersAndTheirQnReaders)
{
  ModuleBuilder b;
  const RegClassId cls = flop(b);
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId d = b.addPi(pn(design_), 4);
  auto reg = [&] {
    const ObjId q = b.addRegisterOut(4, cls);
    b.addRegisterIn(q, {d, clk});
    return q;
  };
  auto read = [&](ObjId v) {
    const ObjId n = b.add(Op::kNot, 4, {v});
    b.addPo(pn(design_), n);
    return n;
  };
  const ObjId r1 = reg();
  const ObjId qn1 = b.add(Op::kFan, 4, {r1}, kQN);
  const ObjId r2 = reg();
  const ObjId qn2 = b.add(Op::kFan, 4, {r2}, kQN);
  const ObjId r3 = reg();  // no QN kFan
  const ObjId n_r1 = read(r1);
  const ObjId n_qn1 = read(qn1);
  const ObjId n_r2 = read(r2);
  const ObjId n_qn2 = read(qn2);
  read(r3);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  e.replace(r2, r1);
  EXPECT_TRUE(m.isDead(r2));
  EXPECT_TRUE(m.isDead(qn2));
  EXPECT_EQ(m.fanin(n_r2, 0), r1);
  EXPECT_EQ(m.fanin(n_qn2, 0), qn1);
  EXPECT_THAT(liveFans(e, r1), ElementsAre(qn1));
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);

  e.replace(r1, r3);
  EXPECT_TRUE(m.isDead(r1));
  EXPECT_TRUE(m.isDead(qn1));
  const std::vector<ObjId> fans = liveFans(e, r3);
  ASSERT_EQ(fans.size(), 1u);
  EXPECT_EQ(m.fanOutput(fans[0]), kQN);
  EXPECT_EQ(m.fanRegOutput(fans[0]), RegOutput::kQN);
  EXPECT_EQ(m.fanin(n_qn1, 0), fans[0]);
  EXPECT_EQ(m.fanin(n_qn2, 0), fans[0]);
  EXPECT_EQ(m.fanin(n_r1, 0), r3);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// Two instances of one module: replace() moves the readers of each output
// to the survivor's kFan of that output; the duplicate dies with its kFans.
TEST_F(EditorTest, ReplaceDedupsInstancesOutputByOutput)
{
  const ModId pair = addPairChild(design_, 4);
  ModuleBuilder b;
  const ObjId x = b.addPi(pn(design_), 4);
  const ObjId u1 = b.add(Op::kInst, 0, {x}, pair.value());
  const ObjId f10 = b.add(Op::kFan, 4, {u1}, 0);
  const ObjId f11 = b.add(Op::kFan, 4, {u1}, 1);
  const ObjId u2 = b.add(Op::kInst, 0, {x}, pair.value());
  const ObjId f20 = b.add(Op::kFan, 4, {u2}, 0);
  const ObjId f21 = b.add(Op::kFan, 4, {u2}, 1);
  std::vector<ObjId> readers;
  for (const ObjId f : {f10, f11, f20, f21}) {
    readers.push_back(b.add(Op::kNot, 4, {f}));
    b.addPo(pn(design_), readers.back());
  }
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  e.replace(u2, u1);
  EXPECT_TRUE(m.isDead(u2));
  EXPECT_TRUE(m.isDead(f20));
  EXPECT_TRUE(m.isDead(f21));
  EXPECT_EQ(m.fanin(readers[2], 0), f10);
  EXPECT_EQ(m.fanin(readers[3], 0), f11);
  EXPECT_EQ(liveFans(e, u1).size(), 2u);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// A register with a QN kFan replaced by a constant: fine while the QN kFan
// is unread (it dies with the register), refused while it is read.
TEST_F(EditorTest, ReplaceOfARegisterByAValueNeedsItsKFansUnread)
{
  // The module, its register and the register's QN kFan.
  using Built = std::pair<Module*, std::pair<ObjId, ObjId>>;
  auto build = [&](bool read_qn) -> Built {
    ModuleBuilder b;
    const ObjId clk = b.addPi(pn(design_), 1);
    const ObjId d = b.addPi(pn(design_), 4);
    const ObjId r = b.addRegisterOut(4, flop(b));
    b.addRegisterIn(r, {d, clk});
    const ObjId qn = b.add(Op::kFan, 4, {r}, kQN);
    b.addPo(pn(design_), b.add(Op::kNot, 4, {r}));
    if (read_qn) {
      b.addPo(pn(design_), b.add(Op::kNot, 4, {qn}));
    }
    const ModId mod_id = addModuleOrFail(design_, std::move(b));
    return {mod_id.isValid() ? &design_.module(mod_id) : nullptr, {r, qn}};
  };
  {
    auto [m, objs] = build(false);
    ASSERT_NE(m, nullptr);
    Editor e(*m);
    e.replace(objs.first, e.addConst(4, 5));
    EXPECT_TRUE(m->isDead(objs.first));
    EXPECT_TRUE(m->isDead(objs.second));
    EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
  }
  {
    auto [m, objs] = build(true);
    ASSERT_NE(m, nullptr);
    Editor e(*m);
    const ObjId k = e.addConst(4, 5);
    // The QN kFan is read and a constant cannot own kFans (asserted):
    // moving the QN readers first makes the kFan unread.
    e.transferFanouts(objs.second, e.addConst(4, 10));
    e.replace(objs.first, k);
    EXPECT_TRUE(m->isDead(objs.second));
    EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
  }
}

// A register whose own input reads its QN kFan (a toggle flop): remove()
// drops the pair with the kFan, and replace() treats the QN kFan as having
// no surviving reader, so it works with a constant or another register
// without creating a stray kFan on the survivor.
TEST_F(EditorTest, SelfFeedbackThroughQnAllowsRemoveAndReplace)
{
  struct Fixture
  {
    Module* m = nullptr;
    ObjId q, qn, q_in, po, r2;
  };
  auto build = [&](bool read_q) -> Fixture {
    ModuleBuilder b;
    const RegClassId cls = flop(b);
    const ObjId clk = b.addPi(pn(design_), 1);
    const ObjId d = b.addPi(pn(design_), 4);
    const ObjId q = b.addRegisterOut(4, cls);
    const ObjId qn = b.add(Op::kFan, 4, {q}, kQN);
    const ObjId q_in = b.addRegisterIn(q, {qn, clk});
    const ObjId po = read_q ? b.addPo(pn(design_), q) : b.addPo(pn(design_), d);
    const ObjId r2 = b.addRegisterOut(4, cls);
    b.addRegisterIn(r2, {d, clk});
    b.addPo(pn(design_), r2);
    const ModId mod_id = addModuleOrFail(design_, std::move(b));
    return {
        .m = mod_id.isValid() ? &design_.module(mod_id) : nullptr,
        .q = q,
        .qn = qn,
        .q_in = q_in,
        .po = po,
        .r2 = r2,
    };
  };
  {
    const Fixture f = build(false);
    ASSERT_NE(f.m, nullptr);
    Editor e(*f.m);
    e.remove(f.q);
    EXPECT_TRUE(f.m->isDead(f.q));
    EXPECT_TRUE(f.m->isDead(f.qn));
    EXPECT_TRUE(f.m->isDead(f.q_in));
    EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
  }
  {
    const Fixture f = build(true);
    ASSERT_NE(f.m, nullptr);
    Editor e(*f.m);
    const ObjId k = e.addConst(4, 5);
    e.replace(f.q, k);
    EXPECT_TRUE(f.m->isDead(f.q));
    EXPECT_TRUE(f.m->isDead(f.qn));
    EXPECT_TRUE(f.m->isDead(f.q_in));
    EXPECT_EQ(f.m->fanin(f.po, 0), k);
    EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
  }
  {
    const Fixture f = build(true);
    ASSERT_NE(f.m, nullptr);
    Editor e(*f.m);
    e.replace(f.q, f.r2);
    EXPECT_TRUE(f.m->isDead(f.q));
    EXPECT_TRUE(f.m->isDead(f.qn));
    EXPECT_TRUE(f.m->isDead(f.q_in));
    EXPECT_EQ(f.m->fanin(f.po, 0), f.r2);
    EXPECT_TRUE(liveFans(e, f.r2).empty());
    EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
  }
}

// transferFanouts() moves the readers of one value: a register's output 0,
// never its kFans.
TEST_F(EditorTest, TransferFanoutsLeavesKFansOnTheirOwner)
{
  const ModId pair = addPairChild(design_, 4);
  ModuleBuilder b;
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId d = b.addPi(pn(design_), 4);
  const ObjId r = b.addRegisterOut(4, flop(b));
  b.addRegisterIn(r, {d, clk});
  const ObjId qn = b.add(Op::kFan, 4, {r}, kQN);
  const ObjId n_q = b.add(Op::kNot, 4, {r});
  const ObjId n_qn = b.add(Op::kNot, 4, {qn});
  const ObjId u = b.add(Op::kInst, 0, {d}, pair.value());
  const ObjId fu = b.add(Op::kFan, 4, {u}, 0);
  b.addPo(pn(design_), n_q);
  b.addPo(pn(design_), n_qn);
  b.addPo(pn(design_), fu);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  EXPECT_EQ(e.transferFanouts(r, d), 1);
  EXPECT_EQ(m.fanin(n_q, 0), d);
  EXPECT_EQ(m.fanin(qn, 0), r);
  EXPECT_EQ(m.fanin(n_qn, 0), qn);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// remove(): an owner takes its unread kFans along; a read kFan refuses; an
// unread optional kFan may go alone.
TEST_F(EditorTest, RemoveTakesUnreadKFansAlong)
{
  const ModId pair = addPairChild(design_, 4);
  ModuleBuilder b;
  const ObjId x = b.addPi(pn(design_), 4);
  const ObjId u1 = b.add(Op::kInst, 0, {x}, pair.value());
  const ObjId f1 = b.add(Op::kFan, 4, {u1}, 0);  // unread
  const ObjId u2 = b.add(Op::kInst, 0, {x}, pair.value());
  const ObjId f20 = b.add(Op::kFan, 4, {u2}, 0);
  const ObjId f21 = b.add(Op::kFan, 4, {u2}, 1);  // unread
  b.addPo(pn(design_), b.add(Op::kNot, 4, {f20}));
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  e.remove(f21);
  EXPECT_TRUE(m.isDead(f21));
  e.remove(u1);
  EXPECT_TRUE(m.isDead(u1));
  EXPECT_TRUE(m.isDead(f1));
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// Liberty pins (kFans of a kCell) exist as long as their cell: no remove(),
// replace() or kBulk redirect of a pin (asserted). The cell id is a
// placeholder.
TEST(EditorPinTest, LibertyPinsDieOnlyWithTheirCell)
{
  Design design;
  Design::ExclusiveWriteScope write(design);
  NameInterner& names = design.names();
  ModuleBuilder b(names.intern("top"));
  const ObjId a = b.addPi(names.intern("a"), 1);
  const ObjId cell = b.add(Op::kCell, 1, {a}, 0);
  const ObjId pin = b.add(Op::kFan, 1, {cell}, 1);
  b.addPo(names.intern("y"), cell);
  const ModId id = addModuleOrFail(design, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design.module(id);

  Editor e(m);
  // The pin dies with its cell.
  e.transferFanouts(cell, a);
  e.remove(cell);
  EXPECT_TRUE(m.isDead(pin));
}

// Refused edits (Editor.h): the edit is not applied, the Editor records the
// first refusal, and every later edit is ignored.

// Expects `e` to have refused an edit with `code` and a message containing
// `message`, and commit() to return that refusal.
void expectRefused(Editor& e,
                   const Design& design,
                   absl::StatusCode code,
                   std::string_view message)
{
  EXPECT_FALSE(e.ok());
  EXPECT_EQ(e.status().code(), code);
  EXPECT_THAT(e.status().message(), HasSubstr(message));
  EXPECT_EQ(e.commit(design), e.status());
}

TEST_F(EditorTest, AddingToAFullModuleIsRefused)
{
  const ModId pair = addPairChild(design_, 8);
  ModuleBuilder b;
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId q = b.addRegisterOut(8, flop(b));
  b.addRegisterIn(q, {a, clk});
  const ObjId loop = b.addLoopOut(8);
  b.addLoopIn(loop, a);
  const ObjId u = b.add(Op::kInst, 0, {a}, pair.value());
  b.addPo(pn(design_), b.add(Op::kFan, 8, {u}, 0));
  b.addPo(pn(design_), b.add(Op::kNot, 8, {a}));
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  const uint64_t checksum = m.checksum(design_);
  const int64_t revision = m.revision();
  const size_t pooled = design_.consts().size();
  const ModuleCapacity capacity(m.size(), Module::kMaxFaninSlots);

  const std::vector<std::function<ObjId(Editor&)>> creations = {
      [&](Editor& e) { return e.add(Op::kNot, 8, {a}); },
      [&](Editor& e) { return e.addConst(8, 1); },
      [&](Editor& e) {
        const std::array<uint64_t, 2> words = {0x123456789, 0};  // bits, x_mask
        return e.addConst(ConstView(64, words.data()), design_.consts());
      },
      [&](Editor& e) { return e.addRegisterOut(8, m.regClassId(q)); },
      [&](Editor& e) { return e.addLoopOut(8); },
      [&](Editor& e) {
        return e.getOrAddFan(u, 1, 8);
      },  // output 1 has no kFan
  };
  for (const auto& create : creations) {
    Editor e(m);
    EXPECT_FALSE(create(e).isValid());
    expectRefused(
        e, design_, absl::StatusCode::kResourceExhausted, "module is full");
  }
  EXPECT_EQ(m.checksum(design_), checksum);
  EXPECT_EQ(m.revision(), revision);
  EXPECT_EQ(design_.consts().size(), pooled);
}

// With the pools read-only but the module writable, an edit that needs a new
// pooled constant (directly or as a register's initial state) is refused
// before any change, in every build mode.
TEST_F(EditorTest, NewPooledValueInAReadOnlyPoolIsRefused)
{
  ModuleBuilder b;
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId a = b.addPi(pn(design_), 64);
  const ObjId q = b.addRegisterOut(64, flop(b));
  b.addRegisterIn(q, {a, clk});
  b.addPo(pn(design_), q);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  const int64_t revision = m.revision();
  const ObjIndex size = m.size();
  const RegClassId reg_class = m.regClassId(q);
  const size_t pooled = design_.consts().size();
  const size_t classes = m.regClasses().size();

  const Design::PoolsReadOnlyScope read_only(design_);
  const std::array<uint64_t, 2> words = {0x123456789, 0};  // bits, x_mask
  const ConstView fresh(64, words.data());
  const RegClassId with_init = m.regClasses().intern(
      m.regClass(q).withInit(RegInit::fromConst(fresh, design_.consts())));
  EXPECT_FALSE(with_init.isValid());

  const std::vector<std::function<void(Editor&)>> edits = {
      [&](Editor& e) {
        EXPECT_FALSE(e.addConst(fresh, design_.consts()).isValid());
      },
      [&](Editor& e) {
        EXPECT_FALSE(e.addRegisterOut(64, with_init).isValid());
      },
      [&](Editor& e) { e.setData(q, with_init.rawIndex()); },
  };
  for (const auto& edit : edits) {
    Editor e(m);
    edit(e);
    EXPECT_FALSE(e.add(Op::kNot, 64, {a}).isValid());  // sticky: a no-op
    expectRefused(e,
                  design_,
                  absl::StatusCode::kFailedPrecondition,
                  "constant pool is read-only");
  }
  EXPECT_EQ(m.revision(), revision);
  EXPECT_EQ(m.size(), size);
  EXPECT_EQ(m.regClassId(q), reg_class);
  EXPECT_EQ(design_.consts().size(), pooled);
  EXPECT_EQ(m.regClasses().size(), classes);
}

TEST_F(EditorTest, GrowingFaninsPastTheArenaIsRefused)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId x = b.add(Op::kAnd, 8, {a, c});
  b.addPo(pn(design_), x);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  const uint64_t checksum = m.checksum(design_);
  const ModuleCapacity capacity(Module::kMaxObjects, m.faninArenaSize() + 2);
  {
    Editor e(m);
    e.fanouts(a);  // with the FanoutLists, which must not change either
    e.setFanins(x, {a, a, a});
    expectRefused(e,
                  design_,
                  absl::StatusCode::kResourceExhausted,
                  "fanin arena is full");
    EXPECT_THAT(fanoutList(e, a), ElementsAre(Pair(x.value(), 0)));
  }
  EXPECT_THAT(m.fanins(x), ElementsAre(a, c));
  EXPECT_EQ(m.checksum(design_), checksum);
  // Shrinking reuses the slots: not refused.
  Editor e(m);
  e.setFanins(x, {c});
  EXPECT_TRUE(e.ok());
  EXPECT_THAT(m.fanins(x), ElementsAre(c));
}

// replace() of an owner adds the kFans its replacement lacks: refused, before
// any reader moves, if they do not fit.
TEST_F(EditorTest, ReplaceOfAnOwnerIsRefusedWhenItsKFansDoNotFit)
{
  const ModId pair = addPairChild(design_, 4);
  ModuleBuilder b;
  const ObjId x = b.addPi(pn(design_), 4);
  const ObjId u1 = b.add(Op::kInst, 0, {x}, pair.value());
  const ObjId u2 = b.add(Op::kInst, 0, {x}, pair.value());
  b.addPo(pn(design_), b.add(Op::kNot, 4, {b.add(Op::kFan, 4, {u1}, 0)}));
  b.addPo(pn(design_), b.add(Op::kBuf, 4, {b.add(Op::kFan, 4, {u2}, 1)}));
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  const uint64_t checksum = m.checksum(design_);
  const ModuleCapacity capacity(m.size(), Module::kMaxFaninSlots);
  Editor e(m);
  e.replace(u1, u2);  // u2 has no kFan of output 0
  expectRefused(
      e, design_, absl::StatusCode::kResourceExhausted, "module is full");
  EXPECT_FALSE(m.isDead(u1));
  EXPECT_EQ(m.checksum(design_), checksum);
}

// replace() and remove() of an owner check the attributes of all its kFans
// before the first change.
TEST_F(EditorTest, EditsOfAnOwnerAreRefusedBeforeAnyChange)
{
  const ModId pair = addPairChild(design_, 4);
  constexpr ObjAttributes kDontTouch = ObjAttributes().setDontTouch();
  ModuleBuilder b;
  const ObjId x = b.addPi(pn(design_), 4);
  const ObjId u1 = b.add(Op::kInst, 0, {x}, pair.value());
  const ObjId f10 = b.add(Op::kFan, 4, {u1}, 0);
  const ObjId f11 = b.add(Op::kFan, 4, {u1}, 1);
  const ObjId u2 = b.add(Op::kInst, 0, {x}, pair.value());
  const ObjId u3 = b.add(Op::kInst, 0, {x}, pair.value());
  const ObjId f31 = b.add(Op::kFan, 4, {u3}, 1);  // unread
  const ObjId n0 = b.add(Op::kNot, 4, {f10});
  b.addPo(pn(design_), n0);
  b.addPo(pn(design_), b.add(Op::kBuf, 4, {f11}));
  b.addObjAttributes(f11, kDontTouch);
  b.addObjAttributes(f31, kDontTouch);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  const uint64_t checksum = m.checksum(design_);
  {
    // Without the up-front checks, the readers of output 0 would move
    // before output 1 is refused.
    Editor e(m);
    e.replace(u1, u2);
    expectRefused(
        e, design_, absl::StatusCode::kFailedPrecondition, "forbid it");
    EXPECT_EQ(m.fanin(n0, 0), f10);
  }
  {
    Editor e(m);
    e.remove(u3);  // its kFan is unread, but dont_touch
    expectRefused(
        e, design_, absl::StatusCode::kFailedPrecondition, "forbid it");
    EXPECT_FALSE(m.isDead(u3));
    EXPECT_FALSE(m.isDead(f31));
  }
  EXPECT_EQ(m.checksum(design_), checksum);
}

TEST_F(EditorTest, RefusalIsSticky)
{
  const ModId pair = addPairChild(design_, 8);
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId n1 = b.add(Op::kNot, 8, {a});
  const ObjId n2 = b.add(Op::kNot, 8, {a});
  const ObjId kept = b.add(Op::kBuf, 8, {b.add(Op::kXor, 8, {a, c})});
  const ObjId u = b.add(Op::kInst, 0, {a}, pair.value());
  const ObjId f = b.add(Op::kFan, 8, {u}, 0);
  b.addPo(pn(design_), n1);
  b.addPo(pn(design_), n2);
  b.addPo(pn(design_), f);
  b.addObjAttributes(kept, ObjAttributes().setKeepValue());
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  ASSERT_TRUE(checkWellFormed(design_, m).ok()) << checkWellFormed(design_, m);
  const uint64_t checksum = m.checksum(design_);
  const int64_t revision = m.revision();

  Editor e(m);
  e.remove(kept);  // refused: keep_value
  ASSERT_FALSE(e.ok());
  const absl::Status first = e.status();
  EXPECT_EQ(first.code(), absl::StatusCode::kFailedPrecondition);

  // Every later edit is ignored, and creating calls return invalid ids.
  EXPECT_FALSE(e.add(Op::kNot, 8, {a}).isValid());
  EXPECT_FALSE(e.addConst(8, 3).isValid());
  EXPECT_FALSE(e.addRegisterOut(8, RegClassId()).isValid());
  EXPECT_FALSE(e.addLoopOut(8).isValid());
  EXPECT_FALSE(e.getOrAddFan(u, 1, 8).isValid());
  EXPECT_FALSE(e.getOrAddFan(u, 0, 8).isValid());  // even an existing one
  e.setFanin(n2, 0, c);
  e.setFanins(n2, {c});
  e.setData(n2, 1);
  e.setNetName(n2, design_.names().intern("renamed"));
  e.setObjAttributes(n2, ObjAttributes().setDontTouch());
  e.setObjAttributes(kept, ObjAttributes());
  e.setModuleSourceLoc(SourceLoc{});
  e.setObjSourceLoc(n2, SourceLoc{});
  e.migrateNetMetadata(n1, n2);
  EXPECT_EQ(e.transferFanouts(n2, n1), 0);
  e.replace(n2, n1);
  e.remove(n2);
  e.remove(kept);  // a second refusal is not recorded
  EXPECT_EQ(e.setInstModule(design_, u, pair), first);
  EXPECT_EQ(e.reserve(1, 1), first);
  e.applyRedirects();
  EXPECT_EQ(e.sweep(), 0);
  EXPECT_TRUE(e.compact().isIdentity());
  // Also with invalid ids: no assertion, nothing done.
  EXPECT_FALSE(e.add(Op::kNot, 8, {ObjId()}).isValid());
  EXPECT_FALSE(e.addRegisterIn(ObjId(), {ObjId()}).isValid());
  EXPECT_FALSE(e.addLoopIn(ObjId(), ObjId()).isValid());
  EXPECT_FALSE(e.getOrAddFan(ObjId(), 0, 8).isValid());
  e.setFanin(ObjId(), 0, ObjId());
  e.setFanins(ObjId(), {ObjId()});
  e.setData(ObjId(), 0);
  e.setNetName(ObjId(), NameId());
  e.setObjAttributes(ObjId(), ObjAttributes());
  e.setObjSourceLoc(ObjId(), SourceLoc{});
  e.migrateNetMetadata(ObjId(), ObjId());
  EXPECT_EQ(e.transferFanouts(ObjId(), ObjId()), 0);
  e.replace(ObjId(), ObjId());
  e.dissolveLoopPair(ObjId());
  e.remove(ObjId());

  // Read-only queries keep working.
  EXPECT_EQ(&e.module(), &m);
  EXPECT_EQ(e.resolve(n2), n2);
  EXPECT_TRUE(e.hasFanouts(a));
  EXPECT_EQ(e.numFanouts(a), 4);  // n1, n2, kept and u
  EXPECT_THAT(fanoutList(e, n1), ElementsAre(Pair(m.outputs()[0].value(), 0)));

  EXPECT_EQ(e.status(), first);
  EXPECT_EQ(e.commit(design_), first);
  EXPECT_EQ(m.checksum(design_), checksum);
  EXPECT_EQ(m.revision(), revision);
}

// kBulk: the redirects of replace() calls accepted before a refusal are
// applied (each is a whole edit), the refused one is not.
TEST_F(EditorTest, BulkRefusalKeepsTheAcceptedRedirects)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId n1 = b.add(Op::kNot, 8, {a});
  const ObjId n2 = b.add(Op::kNot, 8, {a});
  const ObjId kept = b.add(Op::kBuf, 8, {a});
  const ObjId po2 = b.addPo(pn(design_), n2);
  const ObjId po3 = b.addPo(pn(design_), kept);
  b.addPo(pn(design_), n1);
  b.addObjAttributes(kept, ObjAttributes().setKeepValue());
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  {
    Editor e(m, EditMode::kBulk);
    e.replace(n2, n1);
    e.replace(kept, a);  // refused
    expectRefused(
        e, design_, absl::StatusCode::kFailedPrecondition, "forbid it");
  }
  EXPECT_EQ(m.fanin(po2, 0), n1);
  EXPECT_TRUE(m.isDead(n2));
  EXPECT_EQ(m.fanin(po3, 0), kept);
  EXPECT_FALSE(m.isDead(kept));
  const absl::Status s = checkWellFormed(design_, m);
  EXPECT_TRUE(s.ok()) << s;
}

TEST_F(EditorTest, ReserveChecksTheCapacityUpFront)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  b.addPo(pn(design_), b.add(Op::kNot, 8, {a}));
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);
  const uint64_t checksum = m.checksum(design_);
  // Room for 2 objects of one fanin each (+1: appendObject's escape slot).
  const ModuleCapacity capacity(m.size() + 2, m.faninArenaSize() + 3);

  Editor e(m);
  EXPECT_EQ(e.reserve(3, 0).code(), absl::StatusCode::kResourceExhausted);
  EXPECT_EQ(e.reserve(0, 3).code(), absl::StatusCode::kResourceExhausted);
  EXPECT_EQ(e.reserve(std::numeric_limits<int64_t>::max(),
                      std::numeric_limits<int64_t>::max())
                .code(),
            absl::StatusCode::kResourceExhausted);
  EXPECT_TRUE(e.ok());  // a refused reserve() is not a refused edit
  EXPECT_EQ(m.checksum(design_), checksum);

  ASSERT_TRUE(e.reserve(2, 2).ok());
  const ObjId x = e.add(Op::kNot, 8, {a});
  const ObjId y = e.add(Op::kNot, 8, {x});
  EXPECT_TRUE(x.isValid());
  EXPECT_TRUE(y.isValid());
  EXPECT_TRUE(e.ok());
  // Beyond the budget, and the capacity.
  EXPECT_FALSE(e.add(Op::kNot, 8, {y}).isValid());
  expectRefused(
      e, design_, absl::StatusCode::kResourceExhausted, "module is full");
}

TEST_F(EditorTest, MigrateNetMetadataBumpsRevisionAndGuardsPiTargets)
{
  const auto intern
      = [&](std::string_view s) { return design_.names().intern(s); };
  ModuleBuilder cb(intern("mig_child"));
  cb.addPo(pn(design_), cb.add(Op::kNot, 1, {cb.addPi(pn(design_), 1)}));
  const ModId child = addModuleOrFail(design_, std::move(cb));
  ASSERT_TRUE(child.isValid());
  const NameId file = intern("mig.sv");
  const SourceLoc pi_loc(file, 10);
  const SourceLoc gate_loc(file, 20);

  ModuleBuilder b(intern("migrate_meta"));
  const ObjId clk = b.addPi(intern("clk"), 1);
  const ObjId pi = b.addPi(intern("pi_src"), 1);
  b.setObjSourceLoc(pi, pi_loc);
  const ObjId unread_pi = b.addPi(intern("unread_pi"), 1);
  b.setObjSourceLoc(unread_pi, pi_loc);
  const ObjId a = b.addPi(intern("a"), 1);

  const ObjId g_from = b.add(Op::kNot, 1, {a});
  b.setNetName(g_from, intern("net_from"));
  b.setObjSourceLoc(g_from, gate_loc);
  const ObjId g_to = b.add(Op::kNot, 1, {a});
  const ObjId g_already = b.add(Op::kNot, 1, {a});
  b.setNetName(g_already, intern("net_already"));
  b.setObjSourceLoc(g_already, SourceLoc(file, 99));
  const ObjId g_pi_target = b.add(Op::kNot, 1, {a});
  const ObjId g_unread_pi_target = b.add(Op::kNot, 1, {a});

  const ObjId c_target = b.addConst(1, 0);
  const ObjId u_target = b.add(Op::kUndriven, 1, {});
  const RegClassId rc = flop(b);
  const ObjId reg_from = b.addRegisterOut(1, rc);
  b.addRegisterIn(reg_from, {a, clk});
  b.setNetName(reg_from, intern("same_reg"));
  b.setInstName(reg_from, intern("u_reg_from"));
  const ObjId reg_to = b.addRegisterOut(1, rc);
  b.addRegisterIn(reg_to, {a, clk});
  b.setNetName(reg_to, intern("same_reg"));
  const ObjId lo_target = b.addLoopOut(1);
  b.addLoopIn(lo_target, a);
  const ObjId inst_target = b.add(Op::kInst, 0, {a}, child.value());
  const ObjId tri_net = b.addTriNet(1);
  const ObjId tri_drv_target = b.addTriDrive(tri_net, a, a);

  // Keep `pi` read (leaving `unread_pi` with zero readers for Case 3).
  b.addPo(pn(design_), pi);
  b.addTriPort(intern("io"), tri_net, TriPortDir::kInout);

  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(design_, m, EditMode::kIncremental);

  // 1. Direct migrateNetMetadata() bumps revision when writing metadata, and
  //    leaves revision unchanged when nothing is written.
  {
    const int64_t rev0 = m.revision();
    e.migrateNetMetadata(g_from, g_to);
    EXPECT_GT(m.revision(), rev0);
    EXPECT_EQ(m.netName(g_to), intern("net_from"));
    EXPECT_EQ(m.objSourceLoc(g_to), gate_loc);

    const int64_t rev1 = m.revision();
    e.migrateNetMetadata(g_from, g_already);
    EXPECT_EQ(m.revision(), rev1);

    const int64_t rev2 = m.revision();
    e.migrateNetMetadata(reg_from, reg_to);
    EXPECT_EQ(m.revision(), rev2);  // reg_to has a (derived) instance name
    EXPECT_FALSE(m.instName(reg_to).isValid());
    // Clear the source instName since migrateNetMetadata() does not remove
    // reg_from, keeping explicit instNames unique for commit().
    e.setInstName(reg_from, NameId());
  }

  // 2. kPi SourceLoc migration respects aliasMayNameNet() and
  //    refuses to leak onto kConst/kUndriven/kRegOut/kLoopOut/kInst/kTriDrive.
  for (const ObjId ineligible :
       {c_target, u_target, reg_to, lo_target, inst_target, tri_drv_target}) {
    const int64_t rev_before = m.revision();
    e.migrateNetMetadata(pi, ineligible);
    EXPECT_FALSE(m.objSourceLoc(ineligible).isValid());
    EXPECT_EQ(m.revision(), rev_before);
  }
  {
    const int64_t rev_before = m.revision();
    e.migrateNetMetadata(pi, g_pi_target);
    EXPECT_EQ(m.objSourceLoc(g_pi_target), pi_loc);
    EXPECT_GT(m.revision(), rev_before);
  }

  // 3. replace(unread_pi, to) bumps revision when migrating kPi SourceLoc.
  {
    const int64_t rev_before = m.revision();
    e.replace(unread_pi, g_unread_pi_target);
    EXPECT_EQ(m.objSourceLoc(g_unread_pi_target), pi_loc);
    EXPECT_GT(m.revision(), rev_before);
  }

  // 4. Same-name migrateNetMetadata() leaves BitRange unset on both unanchored
  //    and netAnchored() targets lacking one (ranges travel with name only).
  {
    const ObjId src_br = e.add(Op::kNot, 4, {e.addConst(4, 0)});
    const ObjId dst_br = e.add(Op::kNot, 4, {e.addConst(4, 0)});
    const ObjId dst_keep = e.add(Op::kBuf, 4, {e.addConst(4, 0)});
    const NameId bus = intern("same_bus");
    const BitRange hi = BitRange::descending(4, 4);
    e.setNetName(src_br, bus, hi);
    e.setNetName(dst_br, bus);
    e.setNetName(dst_keep, bus);
    e.setObjAttributes(dst_keep, ObjAttributes().setKeepValue());

    const int64_t rev_before = m.revision();
    e.migrateNetMetadata(src_br, dst_br);
    EXPECT_FALSE(m.bitRange(dst_br).has_value());  // travels with name only
    EXPECT_EQ(m.revision(), rev_before);

    const int64_t rev_keep = m.revision();
    e.migrateNetMetadata(src_br, dst_keep);
    EXPECT_FALSE(m.bitRange(dst_keep).has_value());
    EXPECT_EQ(m.revision(), rev_keep);
  }

  const absl::Status status = e.commit(design_);
  EXPECT_TRUE(status.ok()) << status;
}

TEST_F(EditorTest, BulkReplacedPortMeansItsReplacementUntilApplied)
{
  const auto intern
      = [&](std::string_view s) { return design_.names().intern(s); };
  struct GatedPort
  {
    Module* m = nullptr;
    ObjId a;
    ObjId x;
    ObjId y;
    ObjId po;
  };
  const auto make = [&] {
    ModuleBuilder b;
    const ObjId a = b.addPi(intern("a"), 1);
    const ObjId en = b.addPi(intern("en"), 1);
    const ObjId c = b.addPi(intern("c"), 1);
    const ObjId x = b.add(Op::kAnd, 1, {en, c});
    const ObjId y = b.add(Op::kOr, 1, {en, c});
    const ObjId po = b.addPo(intern("po"), a);
    const ModId id = addModuleOrFail(design_, std::move(b));
    return GatedPort{
        .m = id.isValid() ? &design_.module(id) : nullptr,
        .a = a,
        .x = x,
        .y = y,
        .po = po,
    };
  };

  for (const bool undo : {true, false}) {
    SCOPED_TRACE(undo ? "undo" : "twice");
    const GatedPort g = make();
    ASSERT_NE(g.m, nullptr);
    Editor e(*g.m, EditMode::kBulk);
    e.replace(g.a, g.x);
    ASSERT_TRUE(e.ok()) << e.status();
    const ObjId from = undo ? g.x : g.a;
    const ObjId to = undo ? g.a : g.y;
    EXPECT_FALSE(e.canReplace(from, to));
    EXPECT_TRUE(e.ok());
    e.replace(from, to);
    expectRefused(e,
                  design_,
                  absl::StatusCode::kFailedPrecondition,
                  "is already replaced");
    EXPECT_FALSE(g.m->isDead(g.x));
    EXPECT_EQ(g.m->fanin(g.po, 0), g.x);
  }

  const GatedPort g = make();
  ASSERT_NE(g.m, nullptr);
  Editor e(*g.m, EditMode::kBulk);
  e.replace(g.a, g.x);
  e.applyRedirects();
  e.setFanin(g.x, 1, g.a);
  const absl::Status status = e.commit(design_);
  ASSERT_TRUE(status.ok()) << status;
  EXPECT_EQ(g.m->fanin(g.po, 0), g.x);
  EXPECT_EQ(g.m->fanin(g.x, 1), g.a);
}

TEST_F(EditorTest, SweepRemovesFanWithoutOwner)
{
  // sweep() must not read OOB on a 0-fanin kFan.
  Design unchecked;
  const Design::ExclusiveWriteScope write(unchecked);
  ModuleBuilder b(unchecked.names().intern("malformed_kfan_sweep"));
  const ObjId a = b.addPi(unchecked.names().intern("a"), 1);
  const ObjId bad_fan = b.add(Op::kFan, 1, {}, 0);
  b.addPo(unchecked.names().intern("y"), a);
  const ModId id = addModuleOrFail(unchecked, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = unchecked.module(id);
  Editor e(m);
  EXPECT_EQ(e.sweep(), 1);
  EXPECT_TRUE(m.isDead(bad_fan));
}

}  // namespace
}  // namespace syn::test

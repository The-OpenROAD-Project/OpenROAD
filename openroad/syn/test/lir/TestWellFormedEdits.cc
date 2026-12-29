// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// checkWellFormed on modules that Editor edits break: states ModuleBuilder
// cannot produce (combinational cycles, broken identities, extra Fans).

#include <functional>
#include <string>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "helpers/WellFormedFixtures.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::checkWellFormed;
using ::syn::lir::Design;
using ::syn::lir::Editor;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameInterner;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegFlags;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;

using ::testing::HasSubstr;

// ModuleBuilder cuts every combinational cycle with a loop pair, so only an
// Editor edit can close one that no pair cuts.
TEST_F(WellFormedTest, RejectsCombinationalCycles)
{
  {
    ModuleBuilder b;  // n = ~n after the edit
    const ObjId a = b.addPi(pn(design_), 1);
    const ObjId n = b.add(Op::kNot, 1, {a});
    b.addPo(pn(design_), n);
    absl::StatusOr<Module> m = std::move(b).finish();
    ASSERT_TRUE(m.ok()) << m.status();
    Editor(*m).setFanin(n, 0, n);
    EXPECT_THAT(checkWellFormed(design_, *m).message(),
                HasSubstr("object 1 (not): is on a combinational cycle"));
  }
  {
    ModuleBuilder b;  // x = a & y; y = ~x; plus an acyclic tail
    const ObjId a = b.addPi(pn(design_), 1);
    const ObjId c = b.addPi(pn(design_), 1);
    const ObjId x = b.add(Op::kAnd, 1, {a, c});
    const ObjId y = b.add(Op::kNot, 1, {x});
    b.addPo(pn(design_), b.add(Op::kBuf, 1, {y}));
    absl::StatusOr<Module> m = std::move(b).finish();
    ASSERT_TRUE(m.ok()) << m.status();
    Editor(*m).setFanin(x, 1, y);
    EXPECT_THAT(checkWellFormed(design_, *m).message(),
                HasSubstr("combinational cycle"));
  }
}

// Without asserts, an edit breaking the identity rules is applied and
// checkWellFormed at commit() reports it.
TEST(WellFormedEditTest, ReportsBrokenIdentityWhenAssertsAreOff)
{
#ifndef NDEBUG
  GTEST_SKIP() << "the Editor asserts these edits in this build mode";
#else
  Design design(kCheckWellFormed);
  Design::ExclusiveWriteScope write(design);
  NameInterner& names = design.names();
  ModuleBuilder cb(names.intern("pair"));
  const ObjId ca = cb.addPi(names.intern("a"), 4);
  cb.addPo(names.intern("y"), cb.add(Op::kNot, 4, {ca}));
  cb.addPo(names.intern("z"), cb.add(Op::kBuf, 4, {ca}));
  const ModId child = addModuleOrFail(design, std::move(cb));
  ASSERT_TRUE(child.isValid());

  struct Top
  {
    Module* m;
    ObjId d, r, u, f0, f1;
  };
  int next = 0;
  auto build = [&]() -> Top {
    ModuleBuilder b(names.intern(absl::StrCat("top", next++)));
    Top t;
    const ObjId clk = b.addPi(pn(design), 1);
    t.d = b.addPi(pn(design), 4);
    t.r = b.addRegisterOut(
        4,
        b.regClasses().intern(RegClass::generic(
            RegFlags(),
            regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock))));
    b.addRegisterIn(t.r, {t.d, clk});
    t.u = b.add(Op::kInst, 0, {t.d}, child.value());
    t.f0 = b.add(Op::kFan, 4, {t.u}, 0);
    t.f1 = b.add(Op::kFan, 4, {t.u}, 1);
    b.addPo(pn(design), t.r);
    b.addPo(pn(design), b.add(Op::kNot, 4, {t.f0}));
    b.addPo(pn(design), t.f1);
    t.m = &design.module(addModuleOrFail(design, std::move(b)));
    return t;
  };
  auto commit_error
      = [&](const Top& t, const std::function<void(Editor&)>& edit) {
          Editor e(*t.m);
          edit(e);
          EXPECT_TRUE(e.ok());  // not a refusal: the rules are asserted
          const absl::Status s = e.commit(design);
          EXPECT_FALSE(s.ok());
          return std::string(s.message());
        };
  {
    const Top t = build();  // a pair link
    EXPECT_FALSE(
        commit_error(t, [&](Editor& e) { e.setFanins(t.r, {t.d}); }).empty());
  }
  {
    const Top t = build();  // a kFan's owner
    EXPECT_THAT(commit_error(t, [&](Editor& e) { e.setFanin(t.f0, 0, t.d); }),
                HasSubstr("owner is not an Inst, Cell or RegOut"));
  }
  {
    const Top t = build();  // a kFan's output number
    EXPECT_THAT(commit_error(t, [&](Editor& e) { e.setData(t.f0, 1); }),
                HasSubstr("already has a Fan for output 1"));
  }
  {
    const Top t = build();  // an owner removed with read kFans
    EXPECT_THAT(commit_error(t, [&](Editor& e) { e.remove(t.u); }),
                HasSubstr("is dead"));
  }
#endif
}

TEST_F(WellFormedTest, InstanceOutputsHaveAtMostOneFan)
{
  // Child: (a) -> (~a, a).
  ModuleBuilder child(design_.names().intern("two_out"));
  const ObjId a = child.addPi(pn(design_), 4);
  child.addPo(pn(design_), child.add(Op::kNot, 4, {a}));
  child.addPo(pn(design_), a);
  const ModId child_id = addModuleOrFail(design_, std::move(child));
  ASSERT_TRUE(child_id.isValid());

  auto parent = [&](int fans_of_output0) {
    ModuleBuilder b(design_.names().intern("parent"));
    const ObjId x = b.addPi(pn(design_), 4);
    const ObjId inst = b.add(Op::kInst, 0, {x}, child_id.value());
    for (int i = 0; i < fans_of_output0; ++i) {
      b.addPo(pn(design_), b.add(Op::kFan, 4, {inst}, 0));
    }
    return b;
  };
  EXPECT_TRUE(check(parent(1)).ok());
  EXPECT_THAT(error(parent(2)), HasSubstr("already has a Fan for output 0"));

  // getOrAddFan() returns the existing kFan or adds one; instance outputs stay
  // optional (no kFan for output 1 until asked).
  absl::StatusOr<Module> built = parent(1).finish();
  ASSERT_TRUE(built.ok()) << built.status();
  Module m = *std::move(built);
  const ObjId inst(1);
  ASSERT_EQ(m.op(inst), Op::kInst);
  Editor e(m);
  const ObjId out0 = e.getOrAddFan(inst, 0, 4);
  EXPECT_EQ(m.op(out0), Op::kFan);
  const ObjId out1 = e.getOrAddFan(inst, 1, 4);
  EXPECT_NE(out1, out0);
  EXPECT_EQ(e.getOrAddFan(inst, 1, 4), out1);
  EXPECT_EQ(m.fanOutput(out1), 1);
}

// sweep() keeps the kFans of a live cell; getOrAddFan() finds them.
TEST_F(WellFormedCellTest, SweepKeepsTheFansOfLiveCells)
{
  ModuleBuilder b(design_.names().intern("sweep"));
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId c = b.addPi(pn(design_), 1);
  const ObjId used = b.add(Op::kCell, 1, {a, c}, ha_id_.rawIndex());
  const ObjId co = b.add(Op::kFan, 1, {used}, 1);  // unread pin
  const ObjId dead = b.add(Op::kCell, 1, {c, a}, ha_id_.rawIndex());
  const ObjId dead_co = b.add(Op::kFan, 1, {dead}, 1);
  b.addPo(pn(design_), used);
  absl::StatusOr<Module> built = std::move(b).finish();
  ASSERT_TRUE(built.ok()) << built.status();
  Module m = *std::move(built);
  Editor e(m);
  EXPECT_EQ(e.sweep(), 2);  // the unread cell and its kFan
  EXPECT_FALSE(m.isDead(co));
  EXPECT_TRUE(m.isDead(dead));
  EXPECT_TRUE(m.isDead(dead_co));
  EXPECT_EQ(e.getOrAddFan(used, 1, 1), co);
  EXPECT_TRUE(checkWellFormed(design_, m).ok());
}

// Editor edits keep one kFan per pin: replace() pairs the kFans by output,
// transferFanouts() leaves them on the cell, remove() takes them along, and
// a pin cannot be removed alone (asserted).
TEST_F(WellFormedCellTest, EditorEditsKeepOneFanPerPin)
{
  ModuleBuilder b(design_.names().intern("edits"));
  const ObjId a = b.addPi(pn(design_), 1);
  const ObjId c = b.addPi(pn(design_), 1);
  const ObjId h1 = b.add(Op::kCell, 1, {a, c}, ha_id_.rawIndex());
  const ObjId h1_co = b.add(Op::kFan, 1, {h1}, 1);  // unread
  const ObjId h2 = b.add(Op::kCell, 1, {a, c}, ha_id_.rawIndex());
  const ObjId h2_co = b.add(Op::kFan, 1, {h2}, 1);
  const ObjId h3 = b.add(Op::kCell, 1, {c, a}, ha_id_.rawIndex());
  const ObjId h3_co = b.add(Op::kFan, 1, {h3}, 1);  // unread
  b.addPo(pn(design_), h1);
  b.addPo(pn(design_), h2_co);
  b.addPo(pn(design_), h3);
  absl::StatusOr<Module> built = std::move(b).finish();
  ASSERT_TRUE(built.ok()) << built.status();
  Module m = *std::move(built);
  Editor e(m);
  e.replace(h2, h1);
  EXPECT_TRUE(m.isDead(h2));
  EXPECT_TRUE(m.isDead(h2_co));
  EXPECT_EQ(m.fanin(m.outputs()[1], 0), h1_co);
  EXPECT_EQ(e.numFanouts(h1_co), 1);

  // h3's output 0 readers move to `a`; its CO pin stays on h3.
  EXPECT_EQ(e.transferFanouts(h3, a), 1);
  EXPECT_EQ(m.fanin(m.outputs()[2], 0), a);
  EXPECT_EQ(m.fanin(h3_co, 0), h3);
  e.remove(h3);  // takes its unread kFan along
  EXPECT_TRUE(m.isDead(h3));
  EXPECT_TRUE(m.isDead(h3_co));
  EXPECT_TRUE(checkWellFormed(design_, m).ok()) << checkWellFormed(design_, m);
}

TEST_F(WellFormedTest, RejectsOverlappingTriPinsAndMismatchedTriDriveWidths)
{
  ModuleBuilder child_b(design_.names().intern("tri_edit_child"));
  child_b.addTriPort(design_.names().intern("io"), child_b.addTriNet(4));
  const ModId child = addModuleOrFail(design_, std::move(child_b));
  ASSERT_TRUE(child.isValid());

  {
    ModuleBuilder b(design_.names().intern("dup_pin_edit"));
    const ObjId bus = b.addTriNet(4);
    const ObjId u = b.add(Op::kInst, 0, {}, child.value());
    b.addTriPin(u, 0, bus, 0, 0, 3);
    absl::StatusOr<Module> m = std::move(b).finish();
    ASSERT_TRUE(m.ok()) << m.status();
    Editor e(design_, *m);
    e.addTriPin(u, 0, bus, 2, 2, 2);
    EXPECT_THAT(e.commit(design_).message(),
                HasSubstr("bit 2 is attached more than once"));
  }
  {
    ModuleBuilder b(design_.names().intern("bad_drive_width_edit"));
    const ObjId en = b.addPi(pn(design_), 4);
    const ObjId d = b.addPi(pn(design_), 4);
    const ObjId narrow = b.addPi(pn(design_), 1);
    const ObjId net = b.addTriNet(4);
    const ObjId drv = b.addTriDrive(net, en, d);
    absl::StatusOr<Module> m = std::move(b).finish();
    ASSERT_TRUE(m.ok()) << m.status();
    Editor e(design_, *m);
    e.setFanin(drv, 0, narrow);
    EXPECT_THAT(e.commit(design_).message(),
                HasSubstr("fanin 0 has width 1, expected 4"));
  }
}

}  // namespace
}  // namespace syn::test

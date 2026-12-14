// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Loop pairs (kLoopOut/kLoopIn) across the core L-IR APIs.

#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/FanoutIndex.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/Traversal.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::acyclicTopologicalOrder;
using ::syn::lir::checkWellFormed;
using ::syn::lir::Design;
using ::syn::lir::EditMode;
using ::syn::lir::Editor;
using ::syn::lir::FanoutIndex;
using ::syn::lir::IdRemap;
using ::syn::lir::loopPairDriver;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::ObjAttributes;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::topologicalOrder;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

class LoopPairTest : public ::testing::Test
{
 protected:
  NameId port() { return design_.names().intern(absl::StrCat("p", next_++)); }

  // child(a, b) -> (y = ~a, z = ~b)
  ModId child()
  {
    if (!child_.isValid()) {
      ModuleBuilder b(design_.names().intern("child"));
      const ObjId a = b.addPi(port(), 1);
      const ObjId c = b.addPi(port(), 1);
      b.addPo(port(), b.add(Op::kNot, 1, {a}));
      b.addPo(port(), b.add(Op::kNot, 1, {c}));
      child_ = addModuleOrFail(design_, std::move(b));
    }
    return child_;
  }

  // A handshake cut by a loop pair at the instance input:
  //   top(x) -> out: s = child(x, l); l <- s.y; out = s.z
  struct Handshake
  {
    ModId top;
    ObjId x, loop_out, inst, y, z, loop_in, out;
  };

  Handshake handshake()
  {
    Handshake h;
    const ModId c = child();
    ModuleBuilder b(design_.names().intern(absl::StrCat("top", next_++)));
    h.x = b.addPi(port(), 1);
    h.loop_out = b.addLoopOut(1);
    h.inst = b.add(Op::kInst, 0, {h.x, h.loop_out}, c.value());
    h.y = b.add(Op::kFan, 1, {h.inst}, 0);
    h.z = b.add(Op::kFan, 1, {h.inst}, 1);
    h.loop_in = b.addLoopIn(h.loop_out, h.y);
    h.out = b.addPo(port(), h.z);
    h.top = addModuleOrFail(design_, std::move(b));
    return h;
  }

  // top(x) -> y = l, l <- ~x: a pair that cuts no cycle; l is named "n".
  struct OpenPair
  {
    ModId top;
    ObjId loop_out, y, driver, loop_in;
  };

  OpenPair openPair(ObjAttributes loop_out_attrs,
                    ObjAttributes loop_in_attrs = {})
  {
    OpenPair p;
    ModuleBuilder b(design_.names().intern(absl::StrCat("top", next_++)));
    const ObjId x = b.addPi(port(), 1);
    p.loop_out = b.addLoopOut(1);
    b.setName(p.loop_out, design_.names().intern("n"));
    if (loop_out_attrs.any()) {
      b.addObjAttributes(p.loop_out, loop_out_attrs);
    }
    p.y = b.addPo(port(), p.loop_out);
    p.driver = b.add(Op::kNot, 1, {x});
    p.loop_in = b.addLoopIn(p.loop_out, p.driver);
    if (loop_in_attrs.any()) {
      b.addObjAttributes(p.loop_in, loop_in_attrs);
    }
    p.top = addModuleOrFail(design_, std::move(b));
    return p;
  }

  absl::Status check(ModId id)
  {
    return checkWellFormed(design_, design_.module(id));
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
  ModId child_;
  int next_ = 0;
};

TEST_F(LoopPairTest, EditorCutsACycleInPlaceAndCompactRestoresOrder)
{
  // The same handshake, but the instance reads x twice; the Editor then
  // closes the cycle with a pair.
  const ModId c = child();
  ModuleBuilder b(design_.names().intern("top"));
  const ObjId x = b.addPi(port(), 1);
  const ObjId inst = b.add(Op::kInst, 0, {x, x}, c.value());
  const ObjId y = b.add(Op::kFan, 1, {inst}, 0);
  const ObjId z = b.add(Op::kFan, 1, {inst}, 1);
  b.addPo(port(), z);
  const ModId top = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(top.isValid());
  Module& m = design_.module(top);

  Editor e(m);
  const ObjId l = e.addLoopOut(1);
  e.setFanin(inst, 1, l);  // reads a later object
  EXPECT_FALSE(m.isOrdered());
  const ObjId li = e.addLoopIn(l, y);
  EXPECT_EQ(m.op(l), Op::kLoopOut);
  EXPECT_EQ(m.stateIn(l), li);  // the pair link
  EXPECT_EQ(m.stateOut(li), l);
  EXPECT_TRUE(m.fanins(l).empty());
  EXPECT_EQ(m.data(l), 0u);
  EXPECT_EQ(e.numFanouts(l), 1);  // the instance; the link is not a use
  EXPECT_EQ(e.numFanouts(y), 1);  // the LoopIn
  EXPECT_FALSE(e.hasFanouts(li));
  ASSERT_TRUE(e.commit(design_).ok()) << e.commit(design_);

  const IdRemap remap = e.compact();
  EXPECT_TRUE(m.isOrdered());
  const ObjId new_l = remap(l);
  const ObjId new_li = remap(li);
  ASSERT_TRUE(new_l.isValid() && new_li.isValid());
  EXPECT_LT(new_l.value(), remap(inst).value());
  EXPECT_EQ(m.stateIn(new_l), new_li);
  EXPECT_EQ(m.stateOut(new_li), new_l);
  EXPECT_EQ(m.fanin(new_li, 0), remap(y));
  EXPECT_TRUE(check(top).ok()) << check(top);
}

TEST_F(LoopPairTest, EditorRemovesAPairTogether)
{
  const Handshake h = handshake();
  Module& m = design_.module(h.top);
  Editor e(m);
  e.setFanin(h.inst, 1, h.x);  // the LoopOut is now read only by nothing
  e.remove(h.loop_out);
  EXPECT_TRUE(m.isDead(h.loop_out));
  EXPECT_TRUE(m.isDead(h.loop_in));
  EXPECT_FALSE(e.hasFanouts(h.y));
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

// The readers of the LoopOut move to its LoopIn's driver, which takes its
// name; both halves die.
TEST_F(LoopPairTest, EditorDissolvesAPair)
{
  for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
    SCOPED_TRACE(mode == EditMode::kBulk ? "kBulk" : "kIncremental");
    const OpenPair p = openPair({});
    ASSERT_TRUE(p.top.isValid());
    Module& m = design_.module(p.top);
    Editor e(m, mode);
    e.dissolveLoopPair(p.loop_out);
    EXPECT_TRUE(m.isDead(p.loop_out));
    EXPECT_TRUE(m.isDead(p.loop_in));
    const absl::Status s = e.commit(design_);
    ASSERT_TRUE(s.ok()) << s;
    EXPECT_EQ(m.fanin(p.y, 0), p.driver);
    EXPECT_EQ(m.objName(p.driver), design_.names().intern("n"));
  }
}

TEST_F(LoopPairTest, EditorRefusesToDissolveADontTouchPair)
{
  const ObjAttributes dont_touch = ObjAttributes().setDontTouch();
  for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
    for (const bool on_input : {false, true}) {
      SCOPED_TRACE(
          absl::StrCat(mode == EditMode::kBulk ? "kBulk" : "kIncremental",
                       on_input ? "/loop_in" : "/loop_out"));
      const OpenPair p
          = on_input ? openPair({}, dont_touch) : openPair(dont_touch);
      ASSERT_TRUE(p.top.isValid());
      Module& m = design_.module(p.top);
      Editor e(m, mode);
      e.dissolveLoopPair(p.loop_out);
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      EXPECT_FALSE(m.isDead(p.loop_out));
      EXPECT_FALSE(m.isDead(p.loop_in));
      EXPECT_EQ(m.fanin(p.y, 0), p.loop_out);
    }
  }
}

TEST_F(LoopPairTest, FanoutIndexSkipsThePairLink)
{
  const Handshake h = handshake();
  const Module& m = design_.module(h.top);
  const FanoutIndex index(m);
  EXPECT_THAT(index.fanouts(h.loop_out), ElementsAre(h.inst));
  EXPECT_THAT(index.fanouts(h.y), ElementsAre(h.loop_in));
  EXPECT_THAT(index.fanouts(h.loop_in), IsEmpty());
}

TEST_F(LoopPairTest, TopologicalOrderPutsTheOutputBeforeItsReaders)
{
  const Handshake h = handshake();
  const Module& m = design_.module(h.top);
  const std::vector<ObjId> order = topologicalOrder(m);
  std::vector<int> position(m.size());
  const int num_ordered = static_cast<int>(order.size());
  for (int i = 0; i < num_ordered; ++i) {
    position[order[i].value()] = i;
  }
  EXPECT_LT(position[h.loop_out.value()], position[h.inst.value()]);
  EXPECT_LT(position[h.y.value()], position[h.loop_in.value()]);
  EXPECT_LT(position[h.loop_out.value()], position[h.loop_in.value()]);
}

TEST_F(LoopPairTest, AcyclicTopologicalOrder)
{
  // A cycle through a loop pair is accepted.
  const Handshake h = handshake();
  EXPECT_TRUE(acyclicTopologicalOrder(design_.module(h.top)).ok());

  // Ordered module: id order, no traversal.
  {
    ModuleBuilder b(design_.names().intern("ordered"));
    const ObjId x = b.addPi(port(), 1);
    const ObjId n = b.add(Op::kNot, 1, {x});
    const ObjId po = b.addPo(port(), n);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    const Module& m = design_.module(id);
    ASSERT_TRUE(m.isOrdered());
    absl::StatusOr<std::vector<ObjId>> order = acyclicTopologicalOrder(m);
    ASSERT_TRUE(order.ok()) << order.status();
    EXPECT_THAT(*order, ElementsAre(x, n, po));
  }
  // Unordered acyclic module: the same order as topologicalOrder.
  ModuleBuilder b(design_.names().intern("unordered"));
  const ObjId p = b.addPlaceholder(1);
  const ObjId n = b.add(Op::kNot, 1, {p});
  b.addPo(port(), n);
  const ObjId x = b.addPi(port(), 1);
  const ObjId c = b.addPi(port(), 1);
  b.drivePlaceholder(p, b.add(Op::kAnd, 1, {x, c}));
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);
  ASSERT_FALSE(m.isOrdered());
  absl::StatusOr<std::vector<ObjId>> order = acyclicTopologicalOrder(m);
  ASSERT_TRUE(order.ok()) << order.status();
  EXPECT_EQ(*order, topologicalOrder(m));

  // An Editor edit closes a cycle no pair cuts: n reads itself through the
  // And. The error names an object on the cycle.
  const ObjId and_obj = m.fanin(n, 0);
  Editor(m).setFanin(and_obj, 1, n);
  order = acyclicTopologicalOrder(m);
  EXPECT_EQ(order.status().code(), absl::StatusCode::kFailedPrecondition);
  EXPECT_THAT(
      order.status().message(),
      ::testing::AnyOf(
          HasSubstr(absl::StrCat("object ", n.value(), " (not)")),
          HasSubstr(absl::StrCat("object ", and_obj.value(), " (and)"))));
  EXPECT_THAT(order.status().message(), HasSubstr("combinational cycle"));
}

TEST_F(LoopPairTest, LoopPairDriverReadsThroughPairs)
{
  const Handshake h = handshake();
  const Module& hm = design_.module(h.top);
  EXPECT_EQ(loopPairDriver(hm, h.loop_out), h.y);
  EXPECT_EQ(loopPairDriver(hm, h.x), h.x);
  EXPECT_EQ(loopPairDriver(hm, h.loop_in), h.loop_in);  // not a LoopOut

  // A chain l1 <- l2 <- ~x, and a closed chain l3 <- l4 <- l3.
  ModuleBuilder b(design_.names().intern("chains"));
  const ObjId x = b.addPi(port(), 1);
  const ObjId l1 = b.addLoopOut(1);
  const ObjId l2 = b.addLoopOut(1);
  const ObjId l3 = b.addLoopOut(1);
  const ObjId l4 = b.addLoopOut(1);
  const ObjId n = b.add(Op::kNot, 1, {x});
  b.addLoopIn(l1, l2);
  b.addLoopIn(l2, n);
  b.addLoopIn(l3, l4);
  b.addLoopIn(l4, l3);
  b.addPo(port(), l1);
  b.addPo(port(), l3);
  absl::StatusOr<Module> m = std::move(b).finish();
  ASSERT_TRUE(m.ok()) << m.status();
  EXPECT_EQ(loopPairDriver(*m, l1), n);
  EXPECT_EQ(loopPairDriver(*m, l2), n);
  const ObjId closed = loopPairDriver(*m, l3);
  EXPECT_TRUE(closed == l3 || closed == l4);
}

TEST_F(LoopPairTest, WellFormedRejectsAFanOnALoopOutput)
{
  ModuleBuilder b(design_.names().intern("top"));
  const ObjId x = b.addPi(port(), 1);
  const ObjId l = b.addLoopOut(1);
  b.addLoopIn(l, x);
  b.addPo(port(), b.add(Op::kFan, 1, {l}, 0));
  absl::StatusOr<Module> module = std::move(b).finish();
  ASSERT_TRUE(module.ok()) << module.status();
  const absl::Status status = checkWellFormed(design_, *module);
  EXPECT_THAT(status.message(),
              HasSubstr("owner is not an Inst, Cell or RegOut"));
}

}  // namespace
}  // namespace syn::test

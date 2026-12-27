// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Loop pairs (kLoopOut/kLoopIn) across the core L-IR APIs.

#include <cstdint>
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
#include "syn/lir/ConstPool.h"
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
    b.setNetName(p.loop_out, design_.names().intern("n"));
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
    EXPECT_EQ(m.netName(p.driver), design_.names().intern("n"));
  }
}

TEST_F(LoopPairTest, DontTouchProtectionHoldsThroughLoopPairRelays)
{
  const lir::ConstId inv_tbl = design_.consts().internUint(2, 0b01u);
  const ObjAttributes kDontTouch = ObjAttributes().setDontTouch();
  struct Relay
  {
    ModId id;
    ObjId a;
    ObjId other;
    ObjId li1;
    ObjId lo1;
    ObjId li2;
    ObjId lo2;
  };
  const auto build_relay = [&]() -> Relay {
    ModuleBuilder b(design_.names().intern(absl::StrCat("relay_dt", next_++)));
    const ObjId x = b.addPi(port(), 1);
    const ObjId other = b.addPi(port(), 1);
    const ObjId a = b.add(Op::kNot, 1, {x});
    const ObjId lo1 = b.addLoopOut(1);
    const ObjId li1 = b.addLoopIn(lo1, a);
    const ObjId lo2 = b.addLoopOut(1);
    const ObjId li2 = b.addLoopIn(lo2, lo1);
    const ObjId dt = b.add(Op::kLut, 1, {lo2}, inv_tbl.rawIndex());
    b.addObjAttributes(dt, kDontTouch);
    b.addPo(port(), dt);
    return Relay{
        .id = addModuleOrFail(design_, std::move(b)),
        .a = a,
        .other = other,
        .li1 = li1,
        .lo1 = lo1,
        .li2 = li2,
        .lo2 = lo2,
    };
  };

  for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
    SCOPED_TRACE(mode == EditMode::kBulk ? "kBulk" : "kIncremental");
    const Relay r = build_relay();
    ASSERT_TRUE(r.id.isValid());
    Module& m = design_.module(r.id);

    const auto expect_refused = [&](auto&& edit) {
      Editor e(m, mode);
      edit(e);
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    };
    {
      Editor e(m, mode);
      EXPECT_FALSE(e.readersMovable(r.a));
      EXPECT_FALSE(e.readersMovable(r.lo1));
      EXPECT_FALSE(e.readersMovable(r.lo2));
      EXPECT_FALSE(e.canSetFanin(r.li1, 0, r.other));
      EXPECT_FALSE(e.canSetFanin(r.li2, 0, r.other));
      EXPECT_TRUE(e.canSetFanin(r.li1, 0, r.a));
      EXPECT_FALSE(e.canReplace(r.a, r.other));
      EXPECT_TRUE(e.ok());
      e.setFanin(r.li1, 0, r.a);
      e.setFanins(r.li1, {r.a});
      const absl::Status commit_status = e.commit(design_);
      ASSERT_TRUE(commit_status.ok()) << commit_status;
    }
    expect_refused([&](Editor& e) { e.setFanin(r.li1, 0, r.other); });
    expect_refused([&](Editor& e) { e.setFanin(r.li2, 0, r.other); });
    expect_refused([&](Editor& e) { e.setFanins(r.li1, {r.other}); });
    expect_refused([&](Editor& e) { e.setFanins(r.li1, {}); });
    expect_refused([&](Editor& e) { e.replace(r.a, r.other); });
    if (mode == EditMode::kIncremental) {
      expect_refused([&](Editor& e) { e.transferFanouts(r.a, r.other); });
      expect_refused([&](Editor& e) {
        const ObjId fresh = e.add(Op::kNot, 1, {r.other});
        EXPECT_FALSE(e.canReplace(r.lo2, fresh));
        e.replace(r.lo2, fresh);
      });
    }
    // A new object can take over the net of the non-loop driver `a`, and is
    // protected then. Only kIncremental allows this.
    if (mode == EditMode::kBulk) {
      expect_refused([&](Editor& e) {
        const ObjId fresh = e.add(Op::kNot, 1, {r.other});
        EXPECT_FALSE(e.canReplace(r.a, fresh));
        e.replace(r.a, fresh);
      });
    } else {
      Editor e(m, mode);
      const ObjId fresh = e.add(Op::kNot, 1, {r.other});
      EXPECT_TRUE(e.canReplace(r.a, fresh));
      e.replace(r.a, fresh);
      ASSERT_TRUE(e.ok()) << e.status();
      EXPECT_FALSE(e.readersMovable(fresh));
      EXPECT_FALSE(e.canReplace(fresh, r.other));
      const absl::Status commit_status = e.commit(design_);
      ASSERT_TRUE(commit_status.ok()) << commit_status;
    }
  }

  // kBulk invalidates its protected-reader cache when a kLoopIn is created or
  // rewired, and terminates on self-looping kLoopOut/kLoopIn pairs.
  {
    ModuleBuilder b(
        design_.names().intern(absl::StrCat("bulk_inval", next_++)));
    const ObjId x = b.addPi(port(), 1);
    const ObjId other = b.addPi(port(), 1);
    const ObjId a = b.add(Op::kNot, 1, {x});
    const ObjId free_lo = b.addLoopOut(1);
    const ObjId free_li = b.addLoopIn(free_lo, other);
    const ObjId self_lo = b.addLoopOut(1);
    b.addLoopIn(self_lo, self_lo);
    const ObjId dt_self_lo = b.addLoopOut(1);
    b.addLoopIn(dt_self_lo, dt_self_lo);
    const ObjId dt_self = b.add(Op::kLut, 1, {dt_self_lo}, inv_tbl.rawIndex());
    b.addObjAttributes(dt_self, kDontTouch);
    b.addPo(port(), a);
    b.addPo(port(), free_lo);
    b.addPo(port(), dt_self);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
      Editor check_self(m, mode);
      EXPECT_TRUE(check_self.readersMovable(self_lo));
      EXPECT_FALSE(check_self.readersMovable(dt_self_lo));
    }
    Editor e(m, EditMode::kBulk);
    const ObjId late_lo = e.addLoopOut(1);
    const ObjId dt = e.add(Op::kLut, 1, {late_lo}, inv_tbl.rawIndex());
    e.setObjAttributes(dt, kDontTouch);
    EXPECT_TRUE(e.readersMovable(a));
    e.setFanin(free_li, 0, a);
    EXPECT_TRUE(e.readersMovable(a));
    ASSERT_TRUE(e.addLoopIn(late_lo, a).isValid());
    EXPECT_FALSE(e.readersMovable(a));
    e.replace(a, other);
    EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
  }
}

TEST_F(LoopPairTest, UnlockedNetProtectionHoldsAcrossUnattributedLoopRelays)
{
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes frozen = ObjAttributes().setFrozen();
  for (const ObjAttributes prot : {keep, frozen}) {
    for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
      SCOPED_TRACE(
          absl::StrCat(prot.frozen() ? "frozen/" : "keep/",
                       mode == EditMode::kBulk ? "kBulk" : "kIncremental"));
      struct RelayChain
      {
        ModId id;
        ObjId kept;
        ObjId other;
        ObjId li1;
        ObjId lo2;
        ObjId reader;
      };
      auto next_name = [&](std::string_view prefix) {
        return design_.names().intern(absl::StrCat(prefix, next_++));
      };
      auto make_chain = [&] {
        ModuleBuilder b(next_name("relay_"));
        const ObjId kept = b.addPi(next_name("kept_"), 1);
        b.addObjAttributes(kept, prot);
        const ObjId other = b.addPi(next_name("other_"), 1);
        const ObjId lo1 = b.addLoopOut(1);
        const ObjId li1 = b.addLoopIn(lo1, kept);
        const ObjId lo2 = b.addLoopOut(1);
        b.addLoopIn(lo2, lo1);
        const ObjId reader = b.add(Op::kNot, 1, {lo2});
        b.addPo(next_name("y_"), reader);
        const ModId id = addModuleOrFail(design_, std::move(b));
        return RelayChain{
            .id = id,
            .kept = kept,
            .other = other,
            .li1 = li1,
            .lo2 = lo2,
            .reader = reader,
        };
      };
      auto expect_refused = [&](auto fn) {
        const RelayChain c = make_chain();
        Editor e(design_.module(c.id), mode);
        fn(e, c);
        EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      };
      {
        const RelayChain c = make_chain();
        Editor e(design_.module(c.id), mode);
        EXPECT_FALSE(e.readersMovable(c.lo2));
        EXPECT_FALSE(e.canSetFanin(c.reader, 0, c.other));
        EXPECT_TRUE(e.canSetFanin(c.reader, 0, c.kept));
        if (mode == EditMode::kIncremental) {
          EXPECT_FALSE(e.canTransferFanouts(c.lo2, c.other));
          EXPECT_TRUE(e.canTransferFanouts(c.lo2, c.kept));
          EXPECT_FALSE(e.canReplace(c.lo2, c.other));
        }
        const absl::Status commit_status = e.commit(design_);
        ASSERT_TRUE(commit_status.ok()) << commit_status;
      }
      expect_refused([](Editor& e, const RelayChain& c) {
        e.setFanin(c.reader, 0, c.other);
      });
      expect_refused([](Editor& e, const RelayChain& c) {
        e.setFanins(c.reader, {c.other});
      });
      expect_refused(
          [](Editor& e, const RelayChain& c) { e.setFanin(c.li1, 0, c.lo2); });
      expect_refused(
          [](Editor& e, const RelayChain& c) { e.setFanins(c.li1, {c.lo2}); });
      if (mode == EditMode::kIncremental) {
        expect_refused([](Editor& e, const RelayChain& c) {
          e.transferFanouts(c.lo2, c.other);
        });
        expect_refused(
            [](Editor& e, const RelayChain& c) { e.replace(c.lo2, c.other); });
      }
      for (const bool use_set_fanins : {false, true}) {
        const RelayChain c = make_chain();
        Editor e(design_.module(c.id), mode);
        if (use_set_fanins) {
          e.setFanins(c.reader, {c.kept});
        } else {
          e.setFanin(c.reader, 0, c.kept);
        }
        e.dissolveLoopPair(c.lo2);
        const absl::Status commit_status = e.commit(design_);
        ASSERT_TRUE(commit_status.ok()) << commit_status;
      }
      if (mode == EditMode::kIncremental) {
        const RelayChain c = make_chain();
        Editor e(design_.module(c.id), mode);
        EXPECT_EQ(e.transferFanouts(c.lo2, c.kept), 1);
        const absl::Status commit_status = e.commit(design_);
        ASSERT_TRUE(commit_status.ok()) << commit_status;
      }
    }
  }
}

TEST_F(LoopPairTest, EditorRefusesToDissolveMalformedLoopRelayPair)
{
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes pins_frozen = ObjAttributes().setPinsFrozen();
  for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
    for (const bool on_input : {false, true}) {
      SCOPED_TRACE(
          absl::StrCat(mode == EditMode::kBulk ? "kBulk" : "kIncremental",
                       on_input ? "/loop_in" : "/loop_out"));
      Design unchecked;
      const Design::ExclusiveWriteScope write(unchecked);
      ModuleBuilder b(unchecked.names().intern("bad_relay"));
      const ObjId x = b.addPi(unchecked.names().intern("x"), 1);
      const ObjId loop_out = b.addLoopOut(1);
      if (!on_input) {
        b.addObjAttributes(loop_out, keep);
      }
      const ObjId y = b.addPo(unchecked.names().intern("y"), loop_out);
      const ObjId driver = b.add(Op::kNot, 1, {x});
      const ObjId loop_in = b.addLoopIn(loop_out, driver);
      if (on_input) {
        b.addObjAttributes(loop_in, pins_frozen);
      }
      const ModId top = addModuleOrFail(unchecked, std::move(b));
      ASSERT_TRUE(top.isValid());
      Module& m = unchecked.module(top);
      Editor e(m, mode);
      e.dissolveLoopPair(loop_out);
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      EXPECT_FALSE(m.isDead(loop_out));
      EXPECT_FALSE(m.isDead(loop_in));
      EXPECT_EQ(m.fanin(y, 0), loop_out);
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

TEST_F(LoopPairTest,
       LockFrozenNetsIgnoresPreLockedRingAndUnlockedRelayInAnyOrder)
{
  constexpr ObjAttributes kLocked = ObjAttributes().setFrozenLocked();
  for (const bool pre_locked_first : {true, false}) {
    for (const bool ring : {true, false}) {
      ModuleBuilder b(design_.names().intern(absl::StrCat(
          "prelocked_", pre_locked_first ? "lo_" : "hi_", ring ? "r" : "u")));
      const ObjId unlocked = b.addPi(port(), 1);
      const ObjId locked_drv = b.addPi(port(), 1);
      b.addObjAttributes(locked_drv, kLocked);
      ObjId lo1;
      ObjId lo2;
      if (pre_locked_first) {
        lo1 = b.addLoopOut(1);
        lo2 = b.addLoopOut(1);
      } else {
        lo2 = b.addLoopOut(1);
        lo1 = b.addLoopOut(1);
      }
      b.addLoopIn(lo1, ring ? lo1 : unlocked);
      b.addLoopIn(lo2, lo1);
      const ObjId po = b.addPo(port(), lo2);
      b.addPo(port(), locked_drv);
      absl::StatusOr<Module> m = std::move(b).finish();
      ASSERT_TRUE(m.ok()) << m.status();
      // Stamp frozen_locked directly on lo1 (malformed) before locking.
      Editor e(*m);
      e.setObjAttributes(lo1, kLocked);
      e.lockFrozenNets();
      EXPECT_FALSE(m->objAttributes(lo2).frozenLocked());
      EXPECT_FALSE(m->objAttributes(po).pinsFrozen());
    }
  }
}

// An unread kLoopOut moves no pin, so it can be replaced although its net is
// kept or frozen. Its kLoopIn also dies, which a frozen_locked net forbids.
TEST_F(LoopPairTest, ReplaceOfAnUnreadLoopOutOnAProtectedNet)
{
  for (const ObjAttributes protection : {
           ObjAttributes().setKeepValue(),
           ObjAttributes().setFrozen(),
           ObjAttributes().setFrozenLocked(),
       }) {
    for (const bool read : {false, true}) {
      SCOPED_TRACE(absl::StrCat(protection.checksum(), read ? " read" : ""));
      ModuleBuilder b(design_.names().intern(absl::StrCat("unread", next_++)));
      const ObjId driver = b.addPi(port(), 1);
      b.addObjAttributes(driver, protection);
      const ObjId other = b.addPi(port(), 1);
      const ObjId loop_out = b.addLoopOut(1);
      b.addLoopIn(loop_out, driver);
      b.addPo(port(), read ? loop_out : driver);
      const ModId id = addModuleOrFail(design_, std::move(b));
      ASSERT_TRUE(id.isValid());
      Module& m = design_.module(id);

      Editor e(m);
      const bool allowed = !read && !protection.frozenLocked();
      EXPECT_EQ(e.canReplace(loop_out, other), allowed);
      e.replace(loop_out, other);
      EXPECT_EQ(e.ok(), allowed) << e.status();
      EXPECT_EQ(m.isDead(loop_out), allowed);
      EXPECT_TRUE(checkWellFormed(design_, m).ok());
    }
  }
}

TEST_F(LoopPairTest, RefusesAddLoopInAndDissolveLoopPairClosingRing)
{
  for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
    const char* mode_name = mode == EditMode::kBulk ? "kBulk" : "kIncremental";
    SCOPED_TRACE(mode_name);
    ModuleBuilder b(
        design_.names().intern(absl::StrCat("ring_add_dissolve_", mode_name)));
    const ObjId a = b.addPi(port(), 1);
    const ObjId self_lo = b.addLoopOut(1);
    b.addLoopIn(self_lo, self_lo);
    const ObjId r1 = b.addLoopOut(1);
    const ObjId r2 = b.addLoopOut(1);
    b.addLoopIn(r1, r2);
    b.addLoopIn(r2, r1);
    b.addPo(port(), self_lo);
    b.addPo(port(), r1);
    b.addPo(port(), a);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    const Module& base = design_.module(id);

    // addLoopIn refuses self-loop and 2-node ring.
    {
      Module m = base.clone();
      Editor e(m, mode);
      const ObjId lo = e.addLoopOut(1);
      EXPECT_FALSE(e.addLoopIn(lo, lo).isValid());
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    }
    {
      Module m = base.clone();
      Editor e(m, mode);
      const ObjId lo1 = e.addLoopOut(1);
      const ObjId lo2 = e.addLoopOut(1);
      ASSERT_TRUE(e.addLoopIn(lo1, lo2).isValid());
      EXPECT_FALSE(e.addLoopIn(lo2, lo1).isValid());
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    }
    // dissolveLoopPair refuses self-loop and 2-node ring without asserting.
    for (const ObjId bad_lo : {self_lo, r1}) {
      Module m = base.clone();
      const uint64_t sum = m.checksum(design_);
      {
        Editor e(m, mode);
        e.dissolveLoopPair(bad_lo);
        EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      }
      EXPECT_EQ(m.checksum(design_), sum);
    }
    // setFanin and setFanins refuse closing an open pair onto itself.
    {
      Module m = base.clone();
      Editor e(m, mode);
      const ObjId lo = e.addLoopOut(1);
      const ObjId li = e.addLoopIn(lo, a);
      EXPECT_FALSE(e.canSetFanin(li, 0, lo));
      e.setFanin(li, 0, lo);
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      EXPECT_EQ(m.fanin(li, 0), a);
    }
    {
      Module m = base.clone();
      Editor e(m, mode);
      const ObjId lo = e.addLoopOut(1);
      const ObjId li = e.addLoopIn(lo, a);
      e.setFanins(li, {lo});
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      EXPECT_EQ(m.fanin(li, 0), a);
    }
    // A kLoopIn takes exactly one fanin.
    for (const std::vector<ObjId>& fanins :
         {std::vector<ObjId>{}, std::vector<ObjId>{a, a}}) {
      Module m = base.clone();
      Editor e(m, mode);
      const ObjId lo = e.addLoopOut(1);
      const ObjId li = e.addLoopIn(lo, a);
      e.setFanins(li, fanins);
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      EXPECT_THAT(e.status().message(), HasSubstr("takes one fanin"));
      EXPECT_EQ(m.faninCount(li), 1);
    }
    // 2-node ring on setFanin and setFanins.
    for (const bool multi : {false, true}) {
      Module m = base.clone();
      Editor e(m, mode);
      const ObjId lo1 = e.addLoopOut(1);
      const ObjId lo2 = e.addLoopOut(1);
      const ObjId li1 = e.addLoopIn(lo1, lo2);
      const ObjId li2 = e.addLoopIn(lo2, a);
      if (multi) {
        e.setFanins(li2, {lo1});
      } else {
        EXPECT_FALSE(e.canSetFanin(li2, 0, lo1));
        e.setFanin(li2, 0, lo1);
      }
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      EXPECT_EQ(m.fanin(li1, 0), lo2);
      EXPECT_EQ(m.fanin(li2, 0), a);
    }
  }
  // kBulk pending redirect closing a ring on addLoopIn and setFanin.
  {
    ModuleBuilder b(design_.names().intern("ring_bulk_redirect"));
    const ObjId a = b.addPi(port(), 1);
    const ObjId c = b.addPi(port(), 1);
    const ObjId lo1 = b.addLoopOut(1);
    const ObjId lo2 = b.addLoopOut(1);
    b.addLoopIn(lo1, lo2);
    const ObjId li2 = b.addLoopIn(lo2, c);
    b.addPo(port(), lo1);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    {
      Module m = design_.module(id).clone();
      Editor e(m, EditMode::kBulk);
      e.replace(a, lo1);
      ASSERT_TRUE(e.ok());
      EXPECT_FALSE(e.canSetFanin(li2, 0, a));
      e.setFanin(li2, 0, a);
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    }
    {
      Module m = design_.module(id).clone();
      Editor e(m, EditMode::kBulk);
      const ObjId n1 = e.addLoopOut(1);
      const ObjId n2 = e.addLoopOut(1);
      ASSERT_TRUE(e.addLoopIn(n1, n2).isValid());
      e.replace(a, n1);
      ASSERT_TRUE(e.ok());
      EXPECT_FALSE(e.addLoopIn(n2, a).isValid());
      EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    }
  }
}

TEST_F(LoopPairTest, SetFaninsOnLoopInAllowsUnchangedFanin)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(design_.names().intern("a"), 1);
  const ObjId lo = b.addLoopOut(1);
  const ObjId li = b.addLoopIn(lo, lo);
  const ObjId dt
      = b.add(Op::kLut, 1, {lo}, design_.consts().internUint(2, 1).rawIndex());
  b.addObjAttributes(dt, ObjAttributes().setDontTouch());
  b.addPo(design_.names().intern("y"), dt);
  absl::StatusOr<Module> built = std::move(b).finish();
  ASSERT_TRUE(built.ok()) << built.status();

  {
    Module m = built->clone();
    Editor e(m);
    e.setFanins(li, {lo});
    EXPECT_TRUE(e.ok()) << e.status();
    EXPECT_EQ(m.fanin(li, 0), lo);
  }
  {
    Module m = built->clone();
    Editor e(m, EditMode::kBulk);
    e.replace(a, lo);
    e.setFanins(li, {lo});
    EXPECT_TRUE(e.ok()) << e.status();
    e.setFanins(li, {a});
    EXPECT_TRUE(e.ok()) << e.status();
  }
}

// The name of a kLoopOut is an alias. The protected net has its driver's name.
TEST_F(LoopPairTest, LoopOutCanBeRenamedOnAProtectedNet)
{
  for (const bool protect_loop_out : {false, true}) {
    ModuleBuilder b(design_.names().intern(absl::StrCat("alias", next_++)));
    const ObjId driver = b.add(Op::kBuf, 1, {b.addPi(port(), 1)});
    const ObjId loop_out = b.addLoopOut(1);
    b.addLoopIn(loop_out, driver);
    b.addPo(port(), loop_out);
    const NameId net = design_.names().intern("net");
    const NameId alias = design_.names().intern("alias");
    b.setNetName(driver, net);
    b.setNetName(loop_out, alias);
    b.addObjAttributes(driver, ObjAttributes().setKeepValue());
    if (protect_loop_out) {
      b.addObjAttributes(loop_out, ObjAttributes().setKeepValue());
    }
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    const NameId other = design_.names().intern("other");
    Editor e(design_, m);
    e.setNetName(loop_out, other);
    EXPECT_EQ(e.ok(), !protect_loop_out);
    EXPECT_EQ(m.netName(loop_out), protect_loop_out ? alias : other);
    EXPECT_EQ(m.netName(driver), net);
    EXPECT_TRUE(checkWellFormed(design_, m).ok())
        << checkWellFormed(design_, m);
  }
}

}  // namespace
}  // namespace syn::test

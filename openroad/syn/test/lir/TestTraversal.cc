// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Module and object traversal orders and loopPairDriver.

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/Traversal.h"

namespace syn::test {
namespace {

using ::syn::lir::acyclicBottomUpModuleOrder;
using ::syn::lir::acyclicTopologicalOrder;
using ::syn::lir::bottomUpModuleOrder;
using ::syn::lir::Design;
using ::syn::lir::Editor;
using ::syn::lir::loopPairDriver;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleAttributes;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::topologicalOrder;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::UnorderedElementsAre;

// `name` passes its 1-bit input to its output through an instance of each
// module in `children` (chained), or a kBuf if there are none.
ModuleBuilder chainBuilder(Design& design,
                           std::string_view name,
                           const std::vector<ModId>& children,
                           const ModuleAttributes& attributes
                           = ModuleAttributes())
{
  ModuleBuilder builder(design.names().intern(name));
  builder.setModuleAttributes(attributes);
  ObjId value = builder.addPi(design.names().intern("a"), 1);
  for (const ModId child : children) {
    const ObjId inst = builder.add(Op::kInst, 0, {value}, child.value());
    value = builder.add(Op::kFan, 1, {inst}, 0);
  }
  if (children.empty()) {
    value = builder.add(Op::kBuf, 1, {value});
  }
  builder.addPo(design.names().intern("y"), value);
  return builder;
}

ModId addChain(Design& design,
               std::string_view name,
               const std::vector<ModId>& children,
               const ModuleAttributes& attributes = ModuleAttributes())
{
  return addModuleOrFail(design,
                         chainBuilder(design, name, children, attributes));
}

Module* addMod(Design& design, ModuleBuilder&& builder)
{
  const ModId id = addModuleOrFail(design, std::move(builder));
  return id.isValid() ? &design.module(id) : nullptr;
}

void expectAcyclicModError(const Design& design,
                           ModId root,
                           std::string_view substr)
{
  const absl::StatusOr<std::vector<ModId>> res
      = acyclicBottomUpModuleOrder(design, root);
  ASSERT_FALSE(res.ok());
  EXPECT_EQ(res.status().code(), absl::StatusCode::kInvalidArgument);
  if (!substr.empty()) {
    EXPECT_THAT(res.status().message(), HasSubstr(substr));
  }
}

TEST(TraversalTest, BottomUpOrderVisitsChildrenBeforeParentsAndBlackBoxes)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const ModId leaf = addChain(design, "leaf", {});
  const ModId left = addChain(design, "left", {leaf});
  const ModId right = addChain(design, "right", {leaf, leaf});
  const ModId orphan = addChain(design, "orphan", {right});
  const ModId top = addChain(design, "top", {left, right});
  ASSERT_TRUE(orphan.isValid());
  EXPECT_THAT(bottomUpModuleOrder(design, top),
              ElementsAre(leaf, left, right, top));
  const absl::StatusOr<std::vector<ModId>> order
      = acyclicBottomUpModuleOrder(design, top);
  ASSERT_TRUE(order.ok()) << order.status();
  EXPECT_THAT(*order, ElementsAre(leaf, left, right, top));

  // Black boxes are treated as leaves even when they contain child instances.
  const ModId blackbox
      = addChain(design, "bb", {leaf}, ModuleAttributes{.blackbox = true});
  const ModId bb_top = addChain(design, "bb_top", {blackbox});
  EXPECT_THAT(bottomUpModuleOrder(design, bb_top),
              ElementsAre(blackbox, bb_top));
}

TEST(TraversalTest, BottomUpOrderExactBoundsDeadInstsRemovedAndCycles)
{
  Design design;  // cycles and dangling refs are not well formed
  const Design::ExclusiveWriteScope write(design);
  const ModId leaf = addChain(design, "leaf", {});
  const ModId dead_target = addChain(design, "dead_target", {});
  const ModId a = addChain(design, "a", {});
  const ModId b = addChain(design, "b", {a});

  // Exact off-by-one ModId(numModules()), invalid ModId(), and far OOB roots.
  const ModId exact_oob(static_cast<uint32_t>(design.numModules()));
  for (const ModId bad : {ModId(), exact_oob, ModId(1000)}) {
    EXPECT_TRUE(bottomUpModuleOrder(design, bad).empty());
    expectAcyclicModError(design, bad, "out of range");
  }

  // Build `top` with a live `leaf` inst and a `dead_target` inst, then remove
  // `dead_target` and test both live-ref and dead-inst cases.
  ObjId dead_inst;
  ObjId dead_fan;
  ObjId leaf_fan;
  ModId top;
  {
    ModuleBuilder mb(design.names().intern("top"));
    const ObjId in = mb.addPi(design.names().intern("a"), 1);
    const ObjId u_leaf = mb.add(Op::kInst, 0, {in}, leaf.value());
    leaf_fan = mb.add(Op::kFan, 1, {u_leaf}, 0);
    dead_inst = mb.add(Op::kInst, 0, {leaf_fan}, dead_target.value());
    dead_fan = mb.add(Op::kFan, 1, {dead_inst}, 0);
    mb.addPo(design.names().intern("y"), dead_fan);
    top = addModuleOrFail(design, std::move(mb));
  }
  ASSERT_TRUE(top.isValid());
  ASSERT_TRUE(design.removeModule(dead_target).ok());

  // Removed root and live reference to a removed child.
  EXPECT_TRUE(bottomUpModuleOrder(design, dead_target).empty());
  expectAcyclicModError(design, dead_target, "is removed");
  EXPECT_THAT(bottomUpModuleOrder(design, top), ElementsAre(leaf, top));
  expectAcyclicModError(design, top, "");

  // Killing the kInst referencing the removed module restores clean traversal.
  {
    Editor e(design.module(top));
    e.transferFanouts(dead_fan, leaf_fan);
    e.remove(dead_inst);
  }
  EXPECT_THAT(bottomUpModuleOrder(design, top), ElementsAre(leaf, top));
  const absl::StatusOr<std::vector<ModId>> live_order
      = acyclicBottomUpModuleOrder(design, top);
  ASSERT_TRUE(live_order.ok()) << live_order.status();
  EXPECT_THAT(*live_order, ElementsAre(leaf, top));

  // Instance pointing to exact out-of-range ModId(numModules).
  const ModId child_oob(static_cast<uint32_t>(design.numModules()) + 1u);
  const ModId bad_parent = addChain(design, "bad_parent", {child_oob});
  ASSERT_EQ(child_oob.value(), static_cast<uint32_t>(design.numModules()));
  EXPECT_THAT(bottomUpModuleOrder(design, bad_parent), ElementsAre(bad_parent));
  expectAcyclicModError(design, bad_parent, "out of range");

  // Blackbox with a removed child is treated as a leaf by acyclic traversal.
  const ModId bb = addChain(
      design, "bb_removed", {dead_target}, ModuleAttributes{.blackbox = true});
  const absl::StatusOr<std::vector<ModId>> bb_order
      = acyclicBottomUpModuleOrder(design, bb);
  ASSERT_TRUE(bb_order.ok()) << bb_order.status();
  EXPECT_THAT(*bb_order, ElementsAre(bb));

  // Two-module cycle (a <-> b) and self-cycle (self -> self).
  absl::StatusOr<Module> ab_cyclic = chainBuilder(design, "a", {b}).finish();
  ASSERT_TRUE(ab_cyclic.ok()) << ab_cyclic.status();
  ASSERT_TRUE(design.replaceModule(a, *std::move(ab_cyclic)).ok());
  EXPECT_THAT(bottomUpModuleOrder(design, b), ElementsAre(a, b));
  expectAcyclicModError(design, b, "module instantiation cycle in design");

  const ModId self_mod = addChain(design, "self", {});
  absl::StatusOr<Module> self_body
      = chainBuilder(design, "self", {self_mod}).finish();
  ASSERT_TRUE(self_body.ok()) << self_body.status();
  ASSERT_TRUE(design.replaceModule(self_mod, *std::move(self_body)).ok());
  EXPECT_THAT(bottomUpModuleOrder(design, self_mod), ElementsAre(self_mod));
  expectAcyclicModError(
      design, self_mod, "module instantiation cycle in design");
}

TEST(TraversalTest, TopologicalOrderSkipsDeadObjectsInOrderedModule)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  ModuleBuilder b(design.names().intern("ordered_dead"));
  const ObjId a = b.addPi(design.names().intern("a"), 4);
  const ObjId dead_gate = b.add(Op::kNot, 4, {a});
  const ObjId live_gate = b.add(Op::kNeg, 4, {a});
  const ObjId po = b.addPo(design.names().intern("y"), live_gate);
  Module* m = addMod(design, std::move(b));
  ASSERT_NE(m, nullptr);

  Editor e(*m);
  e.remove(dead_gate);
  ASSERT_TRUE(e.commit(design).ok());
  ASSERT_TRUE(m->isOrdered());

  EXPECT_THAT(topologicalOrder(*m), ElementsAre(a, live_gate, po));
  const absl::StatusOr<std::vector<ObjId>> order = acyclicTopologicalOrder(*m);
  ASSERT_TRUE(order.ok()) << order.status();
  EXPECT_THAT(*order, ElementsAre(a, live_gate, po));
}

TEST(TraversalTest, UnorderedOrderPlacesLivePisAndStateOutputsFirst)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  ModuleBuilder b(design.names().intern("unordered_roots"));
  const ObjId clk = b.addPi(design.names().intern("clk"), 1);
  const ObjId p = b.addPlaceholder(4);
  const ObjId gate = b.add(Op::kNot, 4, {p});
  const ObjId undriven = b.add(Op::kUndriven, 4, {});  // unreferenced, low ID
  const ObjId po = b.addPo(design.names().intern("y"), gate);
  const ObjId pi_late = b.addPi(design.names().intern("late_in"), 4);
  const ObjId pi_unused = b.addPi(design.names().intern("unused_in"), 4);
  b.drivePlaceholder(p, pi_late);
  const RegClassId flop = b.regClasses().intern(
      RegClass::generic(RegFlags(),
                        uint32_t{regPinBit(RegPinType::kData)}
                            | uint32_t{regPinBit(RegPinType::kClock)}));
  const ObjId reg_unused = b.addRegisterOut(4, flop);
  const ObjId reg_unused_in = b.addRegisterIn(reg_unused, {pi_late, clk});
  const ObjId reg_dead = b.addRegisterOut(4, flop);
  b.addRegisterIn(reg_dead, {pi_late, clk});
  const ObjId loop_unused = b.addLoopOut(4);
  const ObjId loop_unused_in = b.addLoopIn(loop_unused, gate);
  Module* m = addMod(design, std::move(b));
  ASSERT_NE(m, nullptr);

  Editor e(*m);
  e.remove(reg_dead);
  ASSERT_TRUE(e.commit(design).ok());
  ASSERT_FALSE(m->isOrdered());

  const std::vector<ObjId> order = topologicalOrder(*m);
  const absl::StatusOr<std::vector<ObjId>> acyclic
      = acyclicTopologicalOrder(*m);
  ASSERT_TRUE(acyclic.ok()) << acyclic.status();
  EXPECT_EQ(order, *acyclic);

  // Every live Pi and state output (including unreferenced ones) precedes
  // combinational gates and other 0-fanin objects, in ascending ObjId order;
  // dead state outputs are excluded.
  ASSERT_GE(order.size(), 5u);
  EXPECT_EQ(order[0], clk);
  EXPECT_EQ(order[1], pi_late);
  EXPECT_EQ(order[2], pi_unused);
  EXPECT_EQ(order[3], reg_unused);
  EXPECT_EQ(order[4], loop_unused);
  EXPECT_THAT(order,
              UnorderedElementsAre(clk,
                                   pi_late,
                                   pi_unused,
                                   reg_unused,
                                   loop_unused,
                                   gate,
                                   undriven,
                                   po,
                                   reg_unused_in,
                                   loop_unused_in));
  const auto pos
      = [&](ObjId id) { return std::ranges::find(order, id) - order.begin(); };
  EXPECT_LT(pos(pi_late), pos(gate));
  EXPECT_LT(pos(gate), pos(po));
  EXPECT_LT(pos(gate), pos(loop_unused_in));
  EXPECT_LT(pos(loop_unused), pos(undriven));
}

TEST(TraversalTest, UnorderedDiamondDagsAndCyclicTopologicalOrderBehavior)
{
  // Unordered shared diamond DAG: join precedes n1/n2 in ObjId order so
  // dfsOrder() descends join -> n2 -> n1, resumes frames, and revisits n1
  // in kDone while join is kOpen.
  {
    Design design(kCheckWellFormed);
    const Design::ExclusiveWriteScope write(design);
    ModuleBuilder b(design.names().intern("diamond"));
    const ObjId a = b.addPi(design.names().intern("a"), 4);
    const ObjId p1 = b.addPlaceholder(4);
    const ObjId p2 = b.addPlaceholder(4);
    const ObjId join = b.add(Op::kXor, 4, {p2, p1});
    const ObjId po = b.addPo(design.names().intern("y"), join);
    const ObjId n1 = b.add(Op::kNot, 4, {a});
    const ObjId n2 = b.add(Op::kNeg, 4, {n1});
    b.drivePlaceholder(p1, n1);
    b.drivePlaceholder(p2, n2);
    Module* m = addMod(design, std::move(b));
    ASSERT_NE(m, nullptr);
    ASSERT_FALSE(m->isOrdered());

    const absl::StatusOr<std::vector<ObjId>> order
        = acyclicTopologicalOrder(*m);
    ASSERT_TRUE(order.ok()) << order.status();
    EXPECT_THAT(*order, ElementsAre(a, n1, n2, join, po));
    EXPECT_EQ(*order, topologicalOrder(*m));
  }

  // Unordered cyclic module: topologicalOrder() returns all live objects (no
  // early stop when cycle == nullptr), while acyclicTopologicalOrder() rejects.
  {
    Design design;
    const Design::ExclusiveWriteScope write(design);
    ModuleBuilder b(design.names().intern("cyclic"));
    const ObjId a = b.addPi(design.names().intern("a"), 4);
    const ObjId dead_obj = b.add(Op::kNot, 4, {a});
    const ObjId g1 = b.add(Op::kAnd, 4, {a, a});
    const ObjId g2 = b.add(Op::kNot, 4, {g1});
    const ObjId tail = b.add(Op::kNeg, 4, {g2});
    const ObjId po = b.addPo(design.names().intern("y"), tail);
    Module* m = addMod(design, std::move(b));
    ASSERT_NE(m, nullptr);

    Editor e(*m);
    e.remove(dead_obj);
    e.setFanin(g1, 1, g2);
    ASSERT_FALSE(m->isOrdered());

    EXPECT_THAT(topologicalOrder(*m),
                UnorderedElementsAre(a, g1, g2, tail, po));

    const absl::StatusOr<std::vector<ObjId>> acyclic
        = acyclicTopologicalOrder(*m);
    ASSERT_FALSE(acyclic.ok());
    EXPECT_EQ(acyclic.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(
        acyclic.status().message(),
        HasSubstr("is on a combinational cycle that no loop pair cuts"));
  }
}

TEST(TraversalTest, LoopPairDriverHandlesChainsSelfLoopAndUnpairedLoopOut)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  ModuleBuilder b(design.names().intern("loop_drv"));
  const ObjId x = b.addPi(design.names().intern("x"), 2);
  const ObjId drv = b.add(Op::kNot, 2, {x});
  const ObjId l1 = b.addLoopOut(2);
  const ObjId l2 = b.addLoopOut(2);
  const ObjId l3 = b.addLoopOut(2);
  const ObjId self_l = b.addLoopOut(2);
  const ObjId l1_in = b.addLoopIn(l1, l2);
  b.addLoopIn(l2, l3);
  b.addLoopIn(l3, drv);
  b.addLoopIn(self_l, self_l);
  b.addPo(design.names().intern("y0"), l1);
  b.addPo(design.names().intern("y1"), self_l);
  Module* m = addMod(design, std::move(b));
  ASSERT_NE(m, nullptr);

  EXPECT_EQ(loopPairDriver(*m, l1), drv);
  EXPECT_EQ(loopPairDriver(*m, l2), drv);
  EXPECT_EQ(loopPairDriver(*m, l3), drv);
  EXPECT_EQ(loopPairDriver(*m, l1_in), l1_in);
  EXPECT_EQ(loopPairDriver(*m, drv), drv);
  EXPECT_EQ(loopPairDriver(*m, self_l), self_l);

  // Single-step loopInputDriver() returns the direct kLoopIn fanin or invalid.
  EXPECT_EQ(m->loopInputDriver(l1), l2);
  EXPECT_EQ(m->loopInputDriver(l3), drv);
  EXPECT_EQ(m->loopInputDriver(self_l), self_l);

  // An unpaired LoopOut returns itself (loopPairDriver) or invalid
  // (loopInputDriver) safely.
  Editor e(*m);
  const ObjId unpaired = e.addLoopOut(2);
  EXPECT_EQ(loopPairDriver(*m, unpaired), unpaired);
  EXPECT_FALSE(m->loopInputDriver(unpaired).isValid());
}

}  // namespace
}  // namespace syn::test

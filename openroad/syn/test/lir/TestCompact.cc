// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Editor::compact() and the ModuleBuilder rebuild path (copy + install).

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/Traversal.h"
#include "syn/lir/TriTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::checkWellFormed;
using ::syn::lir::ConstPool;
using ::syn::lir::ConstView;
using ::syn::lir::Design;
using ::syn::lir::DesignOptions;
using ::syn::lir::Editor;
using ::syn::lir::IdRemap;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::ObjId;
using ::syn::lir::ObjIndex;
using ::syn::lir::ObjRecord;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::topologicalOrder;

// A fresh port name, interned in `design`: every call returns a new one.
NameId pn(Design& design)
{
  static int next = 0;
  return design.names().intern(absl::StrCat("port", next++));
}

using ::testing::ElementsAre;
using ::testing::HasSubstr;

class CompactTest : public ::testing::Test
{
 protected:
  // A plain flip-flop class, interned in the module being built.
  static RegClassId flop(ModuleBuilder& b)
  {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  }

  NameId name(const char* text) { return design_.names().intern(text); }

  // Copies every live object of design module `id` into a rebuild. The
  // module must be ordered, so every fanin is copied before its user.
  static ModuleBuilder copyAll(const Module& src)
  {
    ModuleBuilder b(src);
    std::vector<ObjId> fanins;
    for (const ObjId id : src.objects()) {
      if (src.isDead(id)) {
        continue;
      }
      fanins.clear();
      for (const ObjId fanin : src.fanins(id)) {
        fanins.push_back(b.copyOf(fanin));
      }
      b.copy(id, fanins);
    }
    return b;
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
};

// compact() -------------------------------------------------------------------

TEST_F(CompactTest, NothingToDoOnACleanModule)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  b.addPo(pn(design_), b.add(Op::kNot, 8, {a}));
  Module& m = design_.module(addModuleOrFail(design_, std::move(b)));
  const int64_t revision = m.revision();

  Editor e(m);
  const IdRemap remap = e.compact();
  EXPECT_TRUE(remap.isIdentity());
  EXPECT_EQ(remap(ObjId(2)), ObjId(2));
  EXPECT_EQ(m.revision(), revision);
}

TEST_F(CompactTest, HolesAloneKeepTheIds)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId x = b.add(Op::kAnd, 8, {a, c});
  b.addPo(pn(design_), x);
  Module& m = design_.module(addModuleOrFail(design_, std::move(b)));

  Editor e(m);
  e.setFanins(x, {a, c, a});  // moves to the arena end: a 2-slot hole
  EXPECT_EQ(m.faninArenaSize(), 6u);
  const int64_t revision = m.revision();
  const IdRemap remap = e.compact();
  EXPECT_TRUE(remap.isIdentity());
  EXPECT_EQ(m.faninArenaSize(), 4u);
  EXPECT_THAT(m.fanins(x), ElementsAre(a, c, a));
  EXPECT_EQ(m.revision(), revision + 1);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(CompactTest, DropsDeadObjectsAndCarriesNamesAndPorts)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);     // 0
  const ObjId c = b.addPi(pn(design_), 8);     // 1
  const ObjId n = b.add(Op::kNot, 8, {a});     // 2, dies
  const ObjId x = b.add(Op::kAnd, 8, {a, c});  // 3
  const ObjId y = b.add(Op::kOr, 8, {x, a});   // 4
  const ObjId po = b.addPo(pn(design_), y);    // 5
  b.setNetName(c, name("c"));
  b.setNetName(x, name("x"));
  b.setNetName(po, name("out"));
  Module& m = design_.module(addModuleOrFail(design_, std::move(b)));

  Editor e(m);
  e.remove(n);
  e.setFanins(x, {a, c, c});  // plus a hole
  const IdRemap remap = e.compact();
  ASSERT_FALSE(remap.isIdentity());
  EXPECT_EQ(remap(a), ObjId(0));
  EXPECT_EQ(remap(c), ObjId(1));
  EXPECT_FALSE(remap(n).isValid());
  EXPECT_EQ(remap(x), ObjId(2));
  EXPECT_EQ(remap(y), ObjId(3));
  EXPECT_EQ(remap(po), ObjId(4));

  EXPECT_EQ(m.size(), 5u);
  EXPECT_EQ(m.faninArenaSize(), 3u + 2u + 1u);
  EXPECT_THAT(m.fanins(ObjId(2)), ElementsAre(ObjId(0), ObjId(1), ObjId(1)));
  EXPECT_THAT(m.fanins(ObjId(3)), ElementsAre(ObjId(2), ObjId(0)));
  EXPECT_THAT(m.inputs(), ElementsAre(ObjId(0), ObjId(1)));
  EXPECT_THAT(m.outputs(), ElementsAre(ObjId(4)));
  EXPECT_EQ(m.netName(ObjId(1)), name("c"));
  EXPECT_EQ(m.netName(ObjId(2)), name("x"));
  EXPECT_EQ(m.netName(ObjId(4)), name("out"));
  EXPECT_FALSE(m.netName(ObjId(3)).isValid());
  EXPECT_TRUE(m.isOrdered());
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(CompactTest, RestoresTopologicalOrder)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);   // 0
  const ObjId c = b.addPi(pn(design_), 8);   // 1
  const ObjId n = b.add(Op::kNot, 8, {a});   // 2
  const ObjId po = b.addPo(pn(design_), n);  // 3
  Module& m = design_.module(addModuleOrFail(design_, std::move(b)));

  Editor e(m);
  const ObjId y = e.add(Op::kXor, 8, {a, c});  // 4
  e.setFanin(po, 0, y);
  ASSERT_FALSE(m.isOrdered());

  const IdRemap remap = e.compact();
  EXPECT_TRUE(m.isOrdered());
  EXPECT_EQ(remap(n), ObjId(2));  // unused but alive: compact() does not sweep
  EXPECT_EQ(remap(y), ObjId(3));
  EXPECT_EQ(remap(po), ObjId(4));
  EXPECT_THAT(m.outputs(), ElementsAre(ObjId(4)));
  EXPECT_EQ(m.fanin(ObjId(4), 0), ObjId(3));
  EXPECT_EQ(m.op(ObjId(3)), Op::kXor);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(CompactTest, TopologicalOrderPutsFaninsFirst)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);   // 0
  const ObjId c = b.addPi(pn(design_), 8);   // 1
  const ObjId n = b.add(Op::kNot, 8, {a});   // 2
  const ObjId po = b.addPo(pn(design_), n);  // 3
  Module& m = design_.module(addModuleOrFail(design_, std::move(b)));
  EXPECT_THAT(topologicalOrder(m), ElementsAre(a, c, n, po));  // id order

  Editor e(m);
  const ObjId y = e.add(Op::kXor, 8, {a, c});  // 4
  e.setFanin(po, 0, y);
  e.remove(n);
  ASSERT_FALSE(m.isOrdered());
  EXPECT_THAT(topologicalOrder(m), ElementsAre(a, c, y, po));
}

TEST_F(CompactTest, KeepsRegistersAndConstants)
{
  ConstPool& pool = design_.consts();
  const ConstView big = pool.get(pool.internUint(64, 0x0123456789abcdefULL));
  ModuleBuilder b;
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId d = b.addPi(pn(design_), 8);
  const ObjId n = b.add(Op::kNot, 8, {d});  // dies
  const ObjId q = b.addRegisterOut(8, flop(b));
  const ObjId k = b.addConst(8, 0x5a);
  const ObjId sum = b.add(Op::kAdd, 8, {q, k});
  const ObjId q_in = b.addRegisterIn(q, {sum, clk});
  const ObjId wide = b.addConst(big, pool);
  b.addPo(pn(design_), sum);
  b.addPo(pn(design_), wide);
  Module& m = design_.module(addModuleOrFail(design_, std::move(b)));

  Editor e(m);
  e.remove(n);
  const ObjId inv = e.add(Op::kNot, 8, {sum});
  e.setFanin(q_in, 0, inv);  // the register input reads a later object
  ASSERT_FALSE(m.isOrdered());

  const IdRemap remap = e.compact();
  EXPECT_TRUE(m.isOrdered());
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
  const ObjId new_q = remap(q);
  const ObjId new_q_in = remap(q_in);
  EXPECT_EQ(m.stateIn(new_q), new_q_in);  // pair link, both ways
  EXPECT_EQ(m.stateOut(new_q_in), new_q);
  EXPECT_TRUE(m.fanins(new_q).empty());
  EXPECT_THAT(m.fanins(new_q_in), ElementsAre(remap(inv), remap(clk)));
  EXPECT_LT(remap(inv).value(), new_q_in.value());

  EXPECT_TRUE(m.isInlineConst(remap(k)));
  EXPECT_EQ(m.constValue(remap(k), pool).bits()[0], 0x5au);
  EXPECT_FALSE(m.isInlineConst(remap(wide)));
  EXPECT_EQ(m.constValue(remap(wide), pool).bits()[0], 0x0123456789abcdefULL);
}

TEST_F(CompactTest, UsesAreRebuiltAfterCompaction)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId n = b.add(Op::kNot, 8, {a});
  const ObjId x = b.add(Op::kAnd, 8, {a, a});
  b.addPo(pn(design_), x);
  Module& m = design_.module(addModuleOrFail(design_, std::move(b)));

  Editor e(m);
  EXPECT_EQ(e.numFanouts(a), 3);
  e.remove(n);
  const IdRemap remap = e.compact();
  const ObjId new_x = remap(x);
  EXPECT_EQ(e.numFanouts(a), 2);
  EXPECT_EQ(e.numFanouts(new_x), 1);
  e.transferFanouts(new_x, e.add(Op::kOr, 8, {a, a}));
  EXPECT_EQ(e.sweep(), 1);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

TEST_F(CompactTest, CompactsAndRemapsTriTablesAndDrives)
{
  ModuleBuilder child_b(name("tri_leaf"));
  child_b.addTriPort(name("io"), child_b.addTriNet(4));
  const ModId child = addModuleOrFail(design_, std::move(child_b));
  ASSERT_TRUE(child.isValid());

  ModuleBuilder b(name("tri_compact"));
  const ObjId en = b.addPi(pn(design_), 4);
  const ObjId d = b.addPi(pn(design_), 4);
  const ObjId dead_obj = b.add(Op::kNot, 4, {d});
  const ObjId port_net = b.addTriNet(4, lir::TriNetKind::kTri1);
  b.addTriPort(name("pad"), port_net);
  const ObjId int_net = b.addTriNet(4);
  const ObjId u0 = b.add(Op::kInst, 0, {}, child.value());
  const ObjId u1 = b.add(Op::kInst, 0, {}, child.value());
  b.addTriPin(u0, 0, port_net, /*net_lsb=*/0, /*pin_lsb=*/0, /*width=*/2);
  b.addTriPin(u0, 0, int_net, /*net_lsb=*/2, /*pin_lsb=*/2, /*width=*/2);
  b.addTriPin(u1, 0, port_net);
  const ObjId drv = b.addTriDrive(int_net, en, d);
  b.addPo(pn(design_), int_net);
  Module& m = design_.module(addModuleOrFail(design_, std::move(b)));

  Editor e(design_, m);
  e.remove(dead_obj);
  const ObjId late_data = e.add(Op::kNot, 4, {d});
  e.setFanin(drv, 1, late_data);
  ASSERT_FALSE(m.isOrdered());

  const IdRemap remap = e.compact();
  EXPECT_TRUE(m.isOrdered());
  EXPECT_TRUE(e.commit(design_).ok());
  ASSERT_EQ(m.numTriPorts(), 1);
  EXPECT_EQ(m.triPort(0).net, remap(port_net));
  EXPECT_EQ(m.triNetKind(remap(port_net)), lir::TriNetKind::kTri1);
  EXPECT_EQ(m.triDriveNet(remap(drv)), remap(int_net));
  EXPECT_THAT(m.fanins(remap(drv)), ElementsAre(remap(en), remap(late_data)));
  ASSERT_EQ(m.numTriPins(), 3);
  EXPECT_TRUE(std::ranges::is_sorted(m.triPins(), lir::triPinLess));
  EXPECT_EQ(m.triPinsOf(remap(u0)).size(), 2u);
  EXPECT_EQ(m.triPinsOf(remap(u1)).size(), 1u);
  EXPECT_EQ(m.triPinsOf(remap(u1))[0].net, remap(port_net));
}

// Rebuild ---------------------------------------------------------------------

TEST_F(CompactTest, RebuildReplacesTheModuleInPlace)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId x = b.add(Op::kAnd, 8, {a, c});
  const ObjId po = b.addPo(pn(design_), x);
  b.setNetName(a, name("a"));
  b.setNetName(po, name("out"));
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  const Module* address = &design_.module(id);
  const int64_t revision = design_.module(id).revision();

  ModuleBuilder rb(design_.module(id));
  const ObjId y = rb.add(Op::kOr, 8, {rb.input(0), rb.input(1)});
  rb.addPo(NameId(), y);  // no name: keeps "out"
  const absl::StatusOr<IdRemap> remap = std::move(rb).install(design_, id);
  ASSERT_TRUE(remap.ok()) << remap.status();

  const Module& m = design_.module(id);
  EXPECT_EQ(&m, address);
  EXPECT_EQ(m.revision(), revision + 1);
  EXPECT_EQ(m.name(), name("m"));
  EXPECT_EQ((*remap)(a), m.inputs()[0]);
  EXPECT_EQ((*remap)(c), m.inputs()[1]);
  EXPECT_FALSE((*remap)(x).isValid());  // not copied
  EXPECT_EQ(m.netName(m.inputs()[0]), name("a"));
  EXPECT_EQ(m.netName(m.outputs()[0]), name("out"));
  EXPECT_EQ(m.op(m.fanin(m.outputs()[0], 0)), Op::kOr);
  EXPECT_TRUE(m.isOrdered());
}

TEST_F(CompactTest, WellFormedCheckFollowsTheDesignOptions)
{
  ModuleBuilder b(name("malformed"));
  const ObjId a = b.addPi(pn(design_), 8);
  b.addPo(pn(design_), a);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  // A kNot narrower than its operand fails checkWellFormed.
  const auto rebuild = [&] {
    ModuleBuilder rb(design_.module(id));
    rb.addPo(NameId(),
             rb.add(Op::kZext, 8, {rb.add(Op::kNot, 4, {rb.input(0)})}));
    return rb;
  };
  ASSERT_TRUE(design_.options().check_well_formed);  // kCheckWellFormed
  const int64_t revision = design_.module(id).revision();
  const absl::StatusOr<IdRemap> rejected = rebuild().install(design_, id);
  EXPECT_FALSE(rejected.ok());
  EXPECT_EQ(design_.module(id).revision(), revision);  // unchanged

  // Between passes, the check can be turned off: neither install() nor
  // Editor::commit checks.
  design_.setOptions(DesignOptions{});
  const absl::StatusOr<IdRemap> skipped = rebuild().install(design_, id);
  ASSERT_TRUE(skipped.ok()) << skipped.status();
  EXPECT_EQ(design_.module(id).revision(), revision + 1);
  EXPECT_FALSE(checkWellFormed(design_, design_.module(id)).ok());
  EXPECT_TRUE(Editor(design_.module(id)).commit(design_).ok());
  // The interface checks still run without it.
  ModuleBuilder wide(design_.module(id));
  wide.addPo(NameId(), wide.add(Op::kZext, 16, {wide.input(0)}));
  EXPECT_FALSE(std::move(wide).install(design_, id).ok());

  // And back on.
  design_.setOptions(kCheckWellFormed);
  EXPECT_FALSE(Editor(design_.module(id)).commit(design_).ok());
}

TEST_F(CompactTest, CopyingEveryObjectReproducesTheModule)
{
  ConstPool& pool = design_.consts();
  const ConstView big = pool.get(pool.internUint(40, 0xabcdef0123ULL));
  ModuleBuilder b(name("regs"));
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId d = b.addPi(pn(design_), 8);
  const ObjId q = b.addRegisterOut(8, flop(b));
  const ObjId sum = b.add(Op::kAdd, 8, {q, b.addConst(8, 3, 4)});
  const ObjId lt = b.add(Op::kSlt, 1, {q, d});
  b.addRegisterIn(q, {b.add(Op::kXor, 8, {sum, d}), clk});
  b.addPo(pn(design_), sum);
  b.addPo(pn(design_), lt);
  b.addPo(pn(design_), b.addConst(big, pool));
  b.setNetName(q, name("q"));
  b.setNetName(sum, name("sum"));
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  const Module before = design_.module(id).clone();

  absl::StatusOr<IdRemap> remap
      = copyAll(design_.module(id)).install(design_, id);
  ASSERT_TRUE(remap.ok()) << remap.status();
  const Module& after = design_.module(id);
  ASSERT_EQ(after.size(), before.size());
  EXPECT_EQ(after.faninArenaSize(), before.faninArenaSize());
  for (const ObjId obj : before.objects()) {
    EXPECT_EQ((*remap)(obj), obj);
    const ObjRecord& r0 = before.record(obj);
    const ObjRecord& r1 = after.record(obj);
    EXPECT_EQ(r1.op, r0.op) << obj.value();
    EXPECT_EQ(r1.flags, r0.flags) << obj.value();
    EXPECT_EQ(r1.width, r0.width) << obj.value();
    EXPECT_EQ(r1.data, r0.data) << obj.value();
    EXPECT_EQ(r1.fanin_begin, r0.fanin_begin) << obj.value();
    EXPECT_THAT(after.fanins(obj),
                ::testing::ElementsAreArray(before.fanins(obj)))
        << obj.value();
    EXPECT_EQ(after.netName(obj), before.netName(obj)) << obj.value();
    EXPECT_EQ(after.instName(obj), before.instName(obj)) << obj.value();
  }
  EXPECT_EQ(after.revision(), before.revision() + 1);
}

TEST_F(CompactTest, InstallRejectsBadRebuildsAndKeepsTheModule)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(pn(design_), 8);
  b.addPo(pn(design_), b.add(Op::kNot, 8, {a}));
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  const int64_t revision = design_.module(id).revision();
  const ObjIndex size = design_.module(id).size();

  {
    ModuleBuilder rb(design_.module(id));
    rb.addPo(NameId(), rb.add(Op::kSlice, 4, {rb.input(0)}, 0));
    EXPECT_THAT(std::move(rb).install(design_, id).status().message(),
                HasSubstr("outputs of module"));
  }
  {
    ModuleBuilder rb(design_.module(id));
    rb.addPi(pn(design_), 1);
    rb.addPo(NameId(), rb.input(0));
    EXPECT_THAT(std::move(rb).install(design_, id).status().message(),
                HasSubstr("inputs of module"));
  }
  {
    ModuleBuilder rb(design_.module(id));
    rb.addPo(NameId(), rb.add(Op::kAnd, 8, {rb.input(0)}));  // needs 2 fanins
    EXPECT_THAT(std::move(rb).install(design_, id).status().message(),
                HasSubstr("module 'm'"));
  }
  {
    ModuleBuilder rb(design_.module(id));
    rb.copy(design_.module(id).outputs()[0], {rb.input(0), rb.input(0)});
    EXPECT_THAT(std::move(rb).install(design_, id).status().message(),
                HasSubstr("takes one fanin"));
  }
  {
    ModuleBuilder rb;  // not a rebuild
    EXPECT_EQ(std::move(rb).install(design_, id).status().code(),
              absl::StatusCode::kFailedPrecondition);
  }
  EXPECT_EQ(design_.module(id).revision(), revision);
  EXPECT_EQ(design_.module(id).size(), size);
}

TEST_F(CompactTest, CopyNeedsTheRegisterOutputFirst)
{
  ModuleBuilder b(name("m"));
  const ObjId clk = b.addPi(pn(design_), 1);
  const ObjId q = b.addRegisterOut(1, flop(b));
  const ObjId q_in = b.addRegisterIn(q, {q, clk});
  b.addPo(pn(design_), q);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());

  ModuleBuilder rb(design_.module(id));
  EXPECT_FALSE(rb.copy(q_in, {rb.input(0), rb.input(0)}).isValid());
  EXPECT_THAT(std::move(rb).install(design_, id).status().message(),
              HasSubstr("has not been copied"));
}

TEST(CompactDesignTest, RebuildWorksWhileTheDesignIsReadOnly)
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

  ModuleBuilder rb(design.module(id));
  rb.addPo(NameId(), rb.add(Op::kXor, 8, {rb.input(0), rb.addConst(8, 0xff)}));
  const absl::StatusOr<IdRemap> remap = std::move(rb).install(design, id);
  ASSERT_TRUE(remap.ok()) << remap.status();
  EXPECT_EQ(design.module(id).op(
                design.module(id).fanin(design.module(id).outputs()[0], 0)),
            Op::kXor);
  EXPECT_EQ(design.consts().size(), 0u);
}

}  // namespace
}  // namespace syn::test

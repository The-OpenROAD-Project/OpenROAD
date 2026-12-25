// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Object attributes (ObjAttributes, ObjAttributes.h): storage, Editor
// enforcement, and rebuilds that must carry them.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <random>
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
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/Traversal.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::BoundaryOpt;
using ::syn::lir::checkWellFormed;
using ::syn::lir::Design;
using ::syn::lir::EditMode;
using ::syn::lir::Editor;
using ::syn::lir::IdRemap;
using ::syn::lir::isValidLoopPairRelay;
using ::syn::lir::LibCellId;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::ObjAttributes;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::RegInit;
using ::syn::lir::RegOutput;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::SourceLoc;
using ::syn::lir::topologicalOrder;
using ::testing::HasSubstr;

constexpr ObjAttributes kEmpty;
constexpr ObjAttributes kDontTouch = ObjAttributes().setDontTouch();
constexpr ObjAttributes kSizeOnly = ObjAttributes().setSizeOnly();
constexpr ObjAttributes kConstraint = ObjAttributes().setConstrained();
constexpr ObjAttributes kKeepHier = ObjAttributes().setKeepHierarchy();
constexpr ObjAttributes kBoundConst
    = ObjAttributes().setBoundaryOpt(BoundaryOpt::kConstOnly);
constexpr ObjAttributes kBoundNone
    = ObjAttributes().setBoundaryOpt(BoundaryOpt::kNone);
constexpr ObjAttributes kKeepValue = ObjAttributes().setKeepValue();
constexpr ObjAttributes kFrozen = ObjAttributes().setFrozen();
constexpr ObjAttributes kFrozenLocked = ObjAttributes().setFrozenLocked();
constexpr ObjAttributes kPinsFrozen = ObjAttributes().setPinsFrozen();

class ObjAttributesTest : public ::testing::Test
{
 protected:
  NameId name(const std::string& s) { return design_.names().intern(s); }

  void expectWellFormed(ModId id)
  {
    const absl::Status s = checkWellFormed(design_, design_.module(id));
    EXPECT_TRUE(s.ok()) << s;
  }

  template <typename EditFn>
  void expectRefused(Module& m, EditMode mode, EditFn&& fn)
  {
    const uint64_t before = m.checksum(design_);
    Editor e(m, mode);
    fn(e);
    EXPECT_FALSE(e.ok());
    EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_EQ(m.checksum(design_), before);
  }

  template <typename EditFn>
  void expectRefused(Module& m, EditFn&& fn)
  {
    expectRefused(m, EditMode::kIncremental, std::forward<EditFn>(fn));
  }

  // The live object named `n` in module `id`, or an invalid id.
  ObjId find(ModId id, const std::string& n)
  {
    const Module& m = design_.module(id);
    const NameId wanted = design_.names().find(n);
    for (const ObjId obj : m.objects()) {
      if (!m.isDead(obj) && wanted.isValid() && m.objName(obj) == wanted) {
        return obj;
      }
    }
    return ObjId();
  }

  // A plain flip-flop class, interned in the module being built.
  static RegClassId flop(ModuleBuilder& b)
  {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
};

TEST_F(ObjAttributesTest, BuilderSortsAndMergesEntries)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId x = b.add(Op::kNot, 4, {a});
  const ObjId y = b.add(Op::kNot, 4, {x});
  b.addPo(name("o"), y);
  b.addObjAttributes(y, kConstraint);
  b.addObjAttributes(a, kKeepValue);
  b.addObjAttributes(y, kSizeOnly);  // merges with the first entry of y
  b.addObjAttributes(x, {});         // nothing set: no entry
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  const Module& m = design_.module(id);

  EXPECT_EQ(m.numObjAttributes(), 2);
  EXPECT_EQ(m.objAttributes(a), kKeepValue);
  EXPECT_EQ(m.objAttributes(y),
            (ObjAttributes().setSizeOnly().setConstrained()));
  EXPECT_FALSE(m.objAttributes(x).any());
  EXPECT_TRUE(m.record(a).flags.has_attr);
  EXPECT_FALSE(m.record(x).flags.has_attr);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, ValueTypeTruthTableSettersProjectionsMergeAndHashes)
{
  struct AttrRow
  {
    const char* label = "";
    ObjAttributes attrs;
    bool has_inst = false;
    bool has_net_prot = false;
    bool has_net = false;
    bool any = true;
    bool can_remove = true;
    bool can_move_readers_off = true;
    bool can_add_reader = true;
    bool can_restructure = true;
    bool can_resize = true;
    bool net_anchored = false;
    bool can_rename_inst = true;
    bool can_rename_net = true;
  };
  const auto kRows = std::to_array<AttrRow>({
      {.label = "empty", .attrs = kEmpty, .any = false},
      {
          .label = "dont_touch",
          .attrs = kDontTouch,
          .has_inst = true,
          .can_remove = false,
          .can_restructure = false,
          .can_resize = false,
          .can_rename_inst = false,
      },
      {
          .label = "size_only",
          .attrs = kSizeOnly,
          .has_inst = true,
          .can_remove = false,
          .can_restructure = false,
          .can_rename_inst = false,
      },
      {
          .label = "constrained",
          .attrs = kConstraint,
          .has_inst = true,
          .can_remove = false,
          .can_restructure = false,
          .can_rename_inst = false,
      },
      {.label = "keep_hierarchy", .attrs = kKeepHier, .has_inst = true},
      {.label = "boundary_const_only", .attrs = kBoundConst, .has_inst = true},
      {.label = "boundary_none", .attrs = kBoundNone, .has_inst = true},
      {
          .label = "keep_value",
          .attrs = kKeepValue,
          .has_net_prot = true,
          .has_net = true,
          .can_remove = false,
          .can_move_readers_off = false,
          .net_anchored = true,
          .can_rename_net = false,
      },
      {
          .label = "frozen",
          .attrs = kFrozen,
          .has_net_prot = true,
          .has_net = true,
          .can_remove = false,
          .can_move_readers_off = false,
          .net_anchored = true,
          .can_rename_net = false,
      },
      {
          .label = "frozen_locked",
          .attrs = kFrozenLocked,
          .has_net_prot = true,
          .has_net = true,
          .can_remove = false,
          .can_move_readers_off = false,
          .can_add_reader = false,
          .net_anchored = true,
          .can_rename_net = false,
      },
      {
          .label = "pins_frozen",
          .attrs = kPinsFrozen,
          .has_net = true,
          .can_remove = false,
      },
  });

  EXPECT_EQ(kEmpty.checksum(), uint64_t{0});
  for (int i = 0; i < std::ssize(kRows); ++i) {
    const AttrRow& r = kRows[i];
    SCOPED_TRACE(r.label);
    EXPECT_EQ(r.attrs.hasInstanceAttrs(), r.has_inst);
    EXPECT_EQ(r.attrs.hasNetProtection(), r.has_net_prot);
    EXPECT_EQ(r.attrs.hasNetAttrs(), r.has_net);
    EXPECT_EQ(r.attrs.any(), r.any);
    EXPECT_EQ(r.attrs.canRemove(), r.can_remove);
    EXPECT_EQ(r.attrs.canMoveReadersOff(), r.can_move_readers_off);
    EXPECT_EQ(r.attrs.canAddReader(), r.can_add_reader);
    EXPECT_EQ(r.attrs.canRestructure(), r.can_restructure);
    EXPECT_EQ(r.attrs.canResize(), r.can_resize);
    EXPECT_EQ(r.attrs.netAnchored(), r.net_anchored);
    EXPECT_EQ(r.attrs.canRenameInst(), r.can_rename_inst);
    EXPECT_EQ(r.attrs.canRenameNet(), r.can_rename_net);
    if (r.any) {
      EXPECT_NE(r.attrs.checksum(), uint64_t{0});
    }
    for (int j = i + 1; j < std::ssize(kRows); ++j) {
      EXPECT_NE(r.attrs.checksum(), kRows[j].attrs.checksum())
          << r.label << " vs " << kRows[j].label;
    }
  }

  // Frozen/locked coupling invariants.
  EXPECT_FALSE(kFrozen.frozenLocked());
  EXPECT_TRUE(kFrozenLocked.frozen());
  EXPECT_TRUE(kFrozenLocked.frozenLocked());
  ObjAttributes locked = kFrozenLocked;
  locked.setFrozenLocked(false);
  EXPECT_TRUE(locked.frozen());
  EXPECT_FALSE(locked.frozenLocked());
  locked.setFrozenLocked(true);
  locked.setFrozen(false);
  EXPECT_FALSE(locked.frozen());
  EXPECT_FALSE(locked.frozenLocked());

  // Projections separate instance and net bits cleanly.
  const ObjAttributes mixed = ObjAttributes()
                                  .setDontTouch()
                                  .setSizeOnly()
                                  .setFrozenLocked()
                                  .setPinsFrozen();
  EXPECT_EQ(mixed.instanceAttrs(),
            ObjAttributes().setDontTouch().setSizeOnly());
  EXPECT_EQ(mixed.netProtectionAttrs(), kFrozenLocked);
  EXPECT_EQ(mixed.netAttrs(),
            ObjAttributes().setFrozenLocked().setPinsFrozen());

  const ObjAttributes all = ObjAttributes()
                                .setDontTouch()
                                .setSizeOnly()
                                .setConstrained()
                                .setBoundaryOpt(BoundaryOpt::kConstOnly)
                                .setKeepValue()
                                .setFrozenLocked()
                                .setPinsFrozen();
  EXPECT_EQ(all.instanceAttrs(),
            ObjAttributes()
                .setDontTouch()
                .setSizeOnly()
                .setConstrained()
                .setBoundaryOpt(BoundaryOpt::kConstOnly));
  EXPECT_EQ(all.netProtectionAttrs(),
            ObjAttributes().setKeepValue().setFrozenLocked());
  EXPECT_EQ(all.netAttrs(),
            ObjAttributes().setKeepValue().setFrozenLocked().setPinsFrozen());

  // Toggling any single bit off from `all` changes checksum().
  const uint64_t all_hash = all.checksum();
  const auto kVariants = std::to_array<ObjAttributes>({
      ObjAttributes(all).setDontTouch(false),
      ObjAttributes(all).setSizeOnly(false),
      ObjAttributes(all).setConstrained(false),
      ObjAttributes(all).setKeepHierarchy(false),
      ObjAttributes(all).setBoundaryOpt(BoundaryOpt::kNone),
      ObjAttributes(all).setKeepValue(false),
      ObjAttributes(all).setFrozen(false),
      ObjAttributes(all).setFrozenLocked(false),
      ObjAttributes(all).setPinsFrozen(false),
  });
  for (const ObjAttributes variant : kVariants) {
    EXPECT_NE(variant.checksum(), all_hash);
  }

  // Clearing every bit yields an empty ObjAttributes.
  ObjAttributes cleared = all;
  cleared.setDontTouch(false)
      .setSizeOnly(false)
      .setConstrained(false)
      .setKeepHierarchy(false)
      .setKeepValue(false)
      .setFrozen(false)
      .setPinsFrozen(false);
  EXPECT_EQ(cleared, kEmpty);

  // operator|= merges every field symmetrically.
  ObjAttributes from_rhs;
  from_rhs |= all;
  EXPECT_EQ(from_rhs, all);
  ObjAttributes from_lhs = all;
  from_lhs |= kEmpty;
  EXPECT_EQ(from_lhs, all);
  ObjAttributes merged = kConstraint;
  merged |= kKeepHier;
  EXPECT_TRUE(merged.keepHierarchy() && merged.isConstrained());
}

TEST_F(ObjAttributesTest, EditorSetsReplacesAndClears)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId x = b.add(Op::kNot, 4, {a});
  const ObjId y = b.add(Op::kNot, 4, {x});
  b.addPo(name("o"), y);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);
  EXPECT_FALSE(m.hasObjAttributes());

  Editor e(m);
  e.setObjAttributes(y, kKeepValue);
  e.setObjAttributes(x, kDontTouch);
  EXPECT_EQ(m.numObjAttributes(), 2);
  EXPECT_EQ(m.objAttributes(x), kDontTouch);
  EXPECT_EQ(m.objAttributes(y), kKeepValue);
  e.setObjAttributes(x, kSizeOnly);
  EXPECT_EQ(m.objAttributes(x), kSizeOnly);
  e.setObjAttributes(x, {});
  EXPECT_FALSE(m.record(x).flags.has_attr);
  EXPECT_EQ(m.numObjAttributes(), 1);
  EXPECT_TRUE(e.commit(design_).ok());
}

TEST_F(ObjAttributesTest, SweepKeepsAndCompactRemaps)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId dead = b.add(Op::kNot, 4, {a});  // unused, no attributes
  const ObjId kept = b.add(Op::kXor, 4, {a, a});
  const ObjId keeper = b.add(Op::kNot, 4, {kept});  // unused, keep_value
  b.setName(keeper, name("keeper"));
  b.addPo(name("o"), b.add(Op::kBuf, 4, {a}));
  b.addObjAttributes(keeper, kKeepValue);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  Editor e(m);
  EXPECT_EQ(e.sweep(), 1);
  EXPECT_TRUE(m.isDead(dead));
  EXPECT_FALSE(m.isDead(kept));  // in the cone of an attributed object
  EXPECT_FALSE(m.isDead(keeper));
  const IdRemap remap = e.compact();
  EXPECT_TRUE(e.commit(design_).ok());
  const ObjId moved = remap(keeper);
  ASSERT_TRUE(moved.isValid());
  EXPECT_EQ(m.objAttributes(moved), kKeepValue);
  EXPECT_EQ(find(id, "keeper"), moved);
  expectWellFormed(id);
}

// A removed object keeps its attributes and source location until
// compact(), so a removal stays reversible. commit() accepts the removal of
// a kept instance.
TEST_F(ObjAttributesTest, DeadObjectsKeepTheirMetadataUntilCompact)
{
  ModuleBuilder cb(name("child"));
  cb.addPo(name("o"), cb.add(Op::kNot, 4, {cb.addPi(name("a"), 4)}));
  const ModId child = addModuleOrFail(design_, std::move(cb));
  ASSERT_TRUE(child.isValid());

  ModuleBuilder tb(name("top"));
  const ObjId x = tb.addPi(name("x"), 4);
  const ObjId inst = tb.add(Op::kInst, 0, {x}, child.value());
  const ObjId fan = tb.add(Op::kFan, 4, {inst}, 0);  // unread
  tb.addObjAttributes(inst, ObjAttributes().setKeepHierarchy());
  const SourceLoc loc(name("top.sv"), 7);
  tb.setObjSourceLoc(fan, loc);
  tb.addPo(name("y"), x);
  const ModId top = addModuleOrFail(design_, std::move(tb));
  ASSERT_TRUE(top.isValid());
  Module& m = design_.module(top);

  Editor e(m);
  e.remove(fan);
  e.remove(inst);
  ASSERT_TRUE(m.isDead(fan) && m.isDead(inst));
  EXPECT_EQ(m.objAttributes(inst), ObjAttributes().setKeepHierarchy());
  EXPECT_EQ(m.objSourceLoc(fan), loc);
  EXPECT_EQ(m.numObjAttributes(), 1);
  EXPECT_EQ(m.numObjSourceLocs(), 1);
  const absl::Status committed = e.commit(design_);
  EXPECT_TRUE(committed.ok()) << committed;

  e.compact();
  EXPECT_EQ(m.numObjAttributes(), 0);
  EXPECT_EQ(m.numObjSourceLocs(), 0);
  expectWellFormed(top);
}

TEST_F(ObjAttributesTest, AllowedEdits)
{
  ModuleBuilder b(name("m"));
  const RegClassId cls = flop(b);
  // Another class of the same module: the register with an initial state.
  const RegClassId other = b.regClasses().intern(
      b.regClasses().get(cls).withInit(RegInit::inlineValue(0, 0xF)));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId q = b.addRegisterOut(4, cls);
  const ObjId d = b.add(Op::kXor, 4, {a, q});
  b.addRegisterIn(q, {d, clk});
  const ObjId keep = b.add(Op::kNot, 4, {d});
  b.addPo(name("o"), keep);
  b.addObjAttributes(q, kConstraint);
  b.addObjAttributes(keep, kKeepValue);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  Editor e(m);
  e.setData(q, other.rawIndex());  // a constrained register may be remapped
  e.setName(q, name("q_reg"));     // it had no name yet
  e.setFanin(keep, 0, a);          // a keep_value object's cone may change
  EXPECT_TRUE(e.commit(design_).ok());
  EXPECT_EQ(m.regClassId(q), other);
}

TEST_F(ObjAttributesTest, ForbiddenEditsAreRefused)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId c = b.addPi(name("c"), 4);
  const ObjId keep = b.add(Op::kXor, 4, {a, c});
  const ObjId reader = b.add(Op::kNot, 4, {keep});
  const ObjId slice = b.add(Op::kSlice, 2, {reader}, 1);
  const ObjId touched = b.add(Op::kAnd, 4, {a, c});
  const ObjId unused = b.add(Op::kOr, 4, {a, c});
  b.setName(slice, name("s"));
  b.addPo(name("o"), b.add(Op::kConcat, 8, {slice, slice, touched}));
  b.addObjAttributes(keep, kKeepValue);
  b.addObjAttributes(slice, kConstraint);
  b.addObjAttributes(touched, kDontTouch);
  b.addObjAttributes(unused, kSizeOnly);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  // Each forbidden edit is refused: the module does not change, and the
  // Editor reports the refusal (Editor.h).
  auto expect_refused
      = [&](EditMode mode, const std::function<void(Editor&)>& edit) {
          const uint64_t checksum = m.checksum(design_);
          const int64_t revision = m.revision();
          Editor e(m, mode);
          edit(e);
          EXPECT_FALSE(e.ok());
          EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
          EXPECT_THAT(e.status().message(), HasSubstr("forbid it"));
          EXPECT_EQ(e.commit(design_), e.status());
          EXPECT_EQ(m.checksum(design_), checksum);
          EXPECT_EQ(m.revision(), revision);
        };
  expect_refused(EditMode::kIncremental, [&](Editor& e) { e.remove(unused); });
  expect_refused(EditMode::kIncremental,
                 [&](Editor& e) { e.replace(keep, a); });
  expect_refused(EditMode::kBulk, [&](Editor& e) { e.replace(touched, a); });
  expect_refused(EditMode::kIncremental, [&](Editor& e) {
    e.setFanin(reader, 0, a);  // moves a reader away from `keep`
  });
  expect_refused(EditMode::kIncremental,
                 [&](Editor& e) { e.setFanins(touched, {c, a}); });
  expect_refused(EditMode::kIncremental,
                 [&](Editor& e) { e.transferFanouts(keep, a); });
  expect_refused(EditMode::kIncremental, [&](Editor& e) {
    e.setData(slice, 0);  // not a master: restructuring
  });
  expect_refused(EditMode::kIncremental,
                 [&](Editor& e) { e.setName(slice, name("renamed")); });
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, RebuildCopiesAttributes)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId x = b.add(Op::kNot, 4, {a});
  b.addPo(name("o"), x);
  b.addObjAttributes(a, kKeepValue);
  b.addObjAttributes(x, kConstraint);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());

  const Module& src = design_.module(id);
  ModuleBuilder rebuild(src);
  const ObjId nx = rebuild.copy(x, {rebuild.input(0)});
  rebuild.copy(src.outputs()[0], {nx});
  absl::StatusOr<IdRemap> remap = std::move(rebuild).install(design_, id);
  ASSERT_TRUE(remap.ok()) << remap.status();
  const Module& m = design_.module(id);
  EXPECT_EQ(m.objAttributes(m.inputs()[0]), kKeepValue);
  EXPECT_EQ(m.objAttributes((*remap)(x)), kConstraint);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, KeepHierarchyOnlyOnInstances)
{
  ModuleBuilder b(name("top"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId n = b.add(Op::kNot, 4, {a});
  b.addObjAttributes(n, ObjAttributes().setKeepHierarchy());
  b.addPo(name("y"), n);
  absl::StatusOr<Module> m = std::move(b).finish();
  ASSERT_TRUE(m.ok()) << m.status();
  const absl::Status s = checkWellFormed(design_, *m);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message().find("keep_hierarchy"), std::string::npos) << s;
}

TEST_F(ObjAttributesTest, BoundaryLevelImpliesKeepHierarchy)
{
  EXPECT_EQ(ObjAttributes().boundaryOpt(), BoundaryOpt::kFull);
  const ObjAttributes none = ObjAttributes().setBoundaryOpt(BoundaryOpt::kNone);
  const ObjAttributes consts
      = ObjAttributes().setBoundaryOpt(BoundaryOpt::kConstOnly);
  EXPECT_TRUE(none.any());
  EXPECT_TRUE(none.keepHierarchy());
  EXPECT_TRUE(consts.keepHierarchy());
  // One encoding per state: keep_hierarchy is implied, not a second bit.
  EXPECT_EQ(
      ObjAttributes().setKeepHierarchy().setBoundaryOpt(BoundaryOpt::kNone),
      none);
  EXPECT_EQ(ObjAttributes(none).setKeepHierarchy(), none);
  // kFull lowers a restricted instance to kept; clearing keep_hierarchy
  // makes it inlinable, dropping the restriction too.
  const ObjAttributes keep = ObjAttributes().setKeepHierarchy();
  EXPECT_EQ(ObjAttributes(none).setBoundaryOpt(BoundaryOpt::kFull), keep);
  EXPECT_EQ(ObjAttributes(none).setKeepHierarchy(false), ObjAttributes());
  EXPECT_EQ(ObjAttributes().setBoundaryOpt(BoundaryOpt::kFull),
            ObjAttributes());
  EXPECT_EQ(keep.boundaryOpt(), BoundaryOpt::kFull);
  EXPECT_EQ(consts.boundaryOpt(), BoundaryOpt::kConstOnly);
  EXPECT_EQ(none.boundaryOpt(), BoundaryOpt::kNone);
  // Like keep_hierarchy, a boundary level allows every edit of the object.
  EXPECT_TRUE(none.canRemove());
  EXPECT_TRUE(none.canRestructure());
  EXPECT_TRUE(none.canResize());
  // Merging keeps the stricter level.
  ObjAttributes merged = consts;
  merged |= none;
  EXPECT_EQ(merged.boundaryOpt(), BoundaryOpt::kNone);
  merged |= consts;
  EXPECT_EQ(merged.boundaryOpt(), BoundaryOpt::kNone);
  merged |= kKeepValue;
  EXPECT_EQ(merged, ObjAttributes(none).setKeepValue());
  EXPECT_NE(consts, none);
}

TEST_F(ObjAttributesTest, BoundaryLevelOnlyOnInstances)
{
  ModuleBuilder b(name("top"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId n = b.add(Op::kNot, 4, {a});
  b.addObjAttributes(n, ObjAttributes().setBoundaryOpt(BoundaryOpt::kNone));
  b.addPo(name("y"), n);
  absl::StatusOr<Module> m = std::move(b).finish();
  ASSERT_TRUE(m.ok()) << m.status();
  const absl::Status s = checkWellFormed(design_, *m);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message().find("boundary restriction"), std::string::npos) << s;
}

// An instance with a boundary level keeps its port names: setInstModule()
// accepts only modules with the same names, and setData() cannot retarget
// it at all.
TEST_F(ObjAttributesTest, RestrictedInstanceKeepsItsPortNames)
{
  const auto inverter = [&](const char* module, const char* in) {
    ModuleBuilder b(name(module));
    const ObjId a = b.addPi(name(in), 4);
    b.addPo(name("o"), b.add(Op::kNot, 4, {a}));
    return addModuleOrFail(design_, std::move(b));
  };
  const ModId child = inverter("child", "a");
  const ModId renamed = inverter("renamed", "b");  // same widths
  const absl::StatusOr<ModId> same
      = design_.copyModule(child, name("child_copy"));
  ASSERT_TRUE(same.ok()) << same.status();

  ModuleBuilder tb(name("top"));
  const ObjId x = tb.addPi(name("x"), 4);
  const ObjId kept = tb.add(Op::kInst, 0, {x}, child.value());
  const ObjId other = tb.add(Op::kInst, 0, {x}, child.value());
  tb.addObjAttributes(kept, ObjAttributes().setBoundaryOpt(BoundaryOpt::kNone));
  tb.addPo(name("y"),
           tb.add(Op::kXor,
                  4,
                  {
                      tb.add(Op::kFan, 4, {kept}, 0),
                      tb.add(Op::kFan, 4, {other}, 0),
                  }));
  const ModId top = addModuleOrFail(design_, std::move(tb));
  ASSERT_TRUE(top.isValid());
  Module& m = design_.module(top);

  {
    Editor e(m);
    EXPECT_EQ(e.setInstModule(design_, kept, renamed).code(),
              absl::StatusCode::kFailedPrecondition);
    EXPECT_EQ(m.instModule(kept), child);
    EXPECT_TRUE(e.setInstModule(design_, kept, *same).ok());
    EXPECT_EQ(m.instModule(kept), *same);
    // An unrestricted instance only needs the same widths.
    EXPECT_TRUE(e.setInstModule(design_, other, renamed).ok());
    ASSERT_TRUE(e.commit(design_).ok());
  }
  expectWellFormed(top);
}

// Random combinational modules with duplicates and dead logic; random
// named objects get random attributes. sweep + compact and a full rebuild
// must keep every attributed object with its attributes.
TEST_F(ObjAttributesTest, RandomModulesKeepAttributedObjects)
{
  const std::array<ObjAttributes, 4> kinds
      = {kDontTouch, kSizeOnly, kConstraint, kKeepValue};
  const std::array ops = {Op::kAnd, Op::kOr, Op::kXor, Op::kNot};
  for (int seed = 0; seed < 50; ++seed) {
    std::mt19937_64 rng(seed);
    ModuleBuilder b(name(absl::StrCat("rand", seed)));
    constexpr int kInputs = 3;
    std::vector<ObjId> values;
    values.reserve(kInputs);
    for (int i = 0; i < kInputs; ++i) {
      values.push_back(b.addPi(name(absl::StrCat("i", i)), 8));
    }
    std::vector<std::pair<std::string, ObjAttributes>> expected;
    std::vector<ObjId> gates;
    for (int g = 0; g < 60; ++g) {
      const Op op = ops[rng() % 4];
      const ObjId f0 = values[rng() % values.size()];
      // Often reuse f0 as the second fanin to create duplicates.
      const ObjId f1 = values[rng() % values.size()];
      const ObjId id
          = op == Op::kNot ? b.add(op, 8, {f0}) : b.add(op, 8, {f0, f1});
      const std::string n = absl::StrCat("g", seed, "_", g);
      b.setName(id, name(n));
      if (rng() % 5 == 0) {
        const ObjAttributes attrs = kinds[rng() % 4];
        b.addObjAttributes(id, attrs);
        expected.emplace_back(n, attrs);
      }
      values.push_back(id);
      gates.push_back(id);
    }
    // A few outputs; the rest is dead unless attributed.
    for (int o = 0; o < 3; ++o) {
      b.addPo(name(absl::StrCat("o", o)), gates[rng() % gates.size()]);
    }
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());

    {
      Editor e(design_.module(id));
      e.sweep();
      e.compact();
      ASSERT_TRUE(e.commit(design_).ok()) << "seed " << seed;
    }
    {
      const Module& src = design_.module(id);
      ModuleBuilder rebuild(src);
      std::vector<ObjId> map(src.size());
      for (const ObjId obj : topologicalOrder(src)) {
        std::vector<ObjId> fanins;
        for (const ObjId f : src.fanins(obj)) {
          fanins.push_back(map[f.value()]);
        }
        map[obj.value()] = rebuild.copy(obj, fanins);
      }
      ASSERT_TRUE(std::move(rebuild).install(design_, id).ok());
    }
    expectWellFormed(id);
    const Module& m = design_.module(id);
    for (const auto& [n, attrs] : expected) {
      const ObjId obj = find(id, n);
      ASSERT_TRUE(obj.isValid()) << "seed " << seed << ": " << n << " lost";
      EXPECT_EQ(m.objAttributes(obj), attrs) << "seed " << seed << ": " << n;
    }
    EXPECT_EQ(m.numObjAttributes(), std::ssize(expected));
  }
}

TEST_F(ObjAttributesTest, ModuleLogicalPermissionsAndDriverProtection)
{
  ModuleBuilder b(name("logical_perms"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId data = b.addPi(name("data"), 1);
  const RegClassId generic_cls = flop(b);
  const RegClassId mapped_cls
      = b.regClasses().intern(RegClass::mapped(LibCellId(0)));
  const ObjId generic_reg = b.addRegisterOut(1, generic_cls);
  const ObjId generic_reg_in = b.addRegisterIn(generic_reg, {data, clk});
  const ObjId generic_qn
      = b.add(Op::kFan, 1, {generic_reg}, static_cast<int>(RegOutput::kQN));
  const ObjId mapped_reg = b.addRegisterOut(1, mapped_cls);
  b.addRegisterIn(mapped_reg, {data, clk});
  const ObjId mapped_qn = b.add(Op::kFan, 1, {mapped_reg}, 1);
  const ObjId cell = b.add(Op::kCell, 1, {data}, 0);
  const ObjId cell_fan = b.add(Op::kFan, 1, {cell}, 1);
  const ObjId inst = b.add(Op::kInst, 0, {data}, 0);
  const ObjId inst_fan = b.add(Op::kFan, 1, {inst}, 0);
  const ObjId buf = b.add(Op::kBuf, 1, {data});
  const ObjId inv = b.add(Op::kNot, 1, {clk});
  const ObjId loop_out = b.addLoopOut(1);
  const ObjId loop_in = b.addLoopIn(loop_out, clk);
  b.addPo(name("y0"), generic_qn);
  b.addPo(name("y1"), mapped_qn);
  b.addPo(name("y2"), cell_fan);
  b.addPo(name("y3"), inst_fan);
  b.addPo(name("y4"), buf);
  b.addPo(name("y5"), inv);
  b.addPo(name("y6"), loop_out);
  absl::StatusOr<Module> built = std::move(b).finish();
  ASSERT_TRUE(built.ok()) << built.status();
  Module m = std::move(*built);

  // driverCarriesNetProtection(): structural drivers + kBuf, excluding generic
  // register kFans, logic ops, kInst, and kLoopOut.
  EXPECT_TRUE(m.driverCarriesNetProtection(clk));
  EXPECT_TRUE(m.driverCarriesNetProtection(generic_reg));
  EXPECT_TRUE(m.driverCarriesNetProtection(mapped_reg));
  EXPECT_FALSE(m.driverCarriesNetProtection(generic_qn));
  EXPECT_TRUE(m.driverCarriesNetProtection(mapped_qn));
  EXPECT_TRUE(m.driverCarriesNetProtection(cell));
  EXPECT_TRUE(m.driverCarriesNetProtection(cell_fan));
  EXPECT_FALSE(m.driverCarriesNetProtection(inst));
  EXPECT_TRUE(m.driverCarriesNetProtection(inst_fan));
  EXPECT_TRUE(m.driverCarriesNetProtection(buf));
  EXPECT_FALSE(m.driverCarriesNetProtection(inv));
  EXPECT_FALSE(m.driverCarriesNetProtection(loop_out));

  // canRestructure() and pinsFrozen() bridge state pairs.
  const auto all_objs = std::to_array<ObjId>(
      {generic_reg, generic_reg_in, loop_out, loop_in, inv});
  EXPECT_FALSE(m.hasObjAttributes());
  for (const ObjId obj : all_objs) {
    EXPECT_TRUE(m.canRestructure(obj));
    EXPECT_FALSE(m.pinsFrozen(obj));
  }

  for (const ObjAttributes lock : {kDontTouch, kSizeOnly, kConstraint}) {
    Editor e(m);
    e.setObjAttributes(generic_reg, lock);
    EXPECT_FALSE(m.canRestructure(generic_reg));
    EXPECT_FALSE(m.canRestructure(generic_reg_in));
    EXPECT_FALSE(m.pinsFrozen(generic_reg));
    EXPECT_FALSE(m.pinsFrozen(generic_reg_in));
  }

  {
    Editor e(m);
    e.setObjAttributes(generic_reg, kKeepValue);
    EXPECT_TRUE(m.canRestructure(generic_reg));
    EXPECT_TRUE(m.canRestructure(generic_reg_in));
    e.setObjAttributes(generic_reg, kEmpty);
    e.setObjAttributes(generic_reg_in, kPinsFrozen);
    e.setObjAttributes(loop_in, kPinsFrozen);
    e.setObjAttributes(inv, kPinsFrozen);
  }
  for (const ObjId obj : all_objs) {
    EXPECT_TRUE(m.pinsFrozen(obj));
    EXPECT_TRUE(m.canRestructure(obj));
  }
}

TEST_F(ObjAttributesTest, IsValidLoopPairRelayChecksEveryClause)
{
  constexpr ObjAttributes kFrozenKeep
      = ObjAttributes().setFrozen().setKeepValue();
  constexpr ObjAttributes kLockedKeep
      = ObjAttributes().setFrozenLocked().setKeepValue();

  // Valid relays.
  EXPECT_TRUE(isValidLoopPairRelay(kEmpty, kEmpty, kEmpty));
  EXPECT_TRUE(isValidLoopPairRelay(kEmpty, kEmpty, kKeepValue));
  EXPECT_TRUE(isValidLoopPairRelay(kKeepValue, kEmpty, kKeepValue));
  EXPECT_TRUE(isValidLoopPairRelay(kEmpty, kEmpty, kFrozen));
  EXPECT_TRUE(isValidLoopPairRelay(kKeepValue, kEmpty, kFrozen));
  EXPECT_TRUE(isValidLoopPairRelay(kFrozen, kEmpty, kFrozen));
  EXPECT_TRUE(isValidLoopPairRelay(kFrozenKeep, kEmpty, kFrozen));
  EXPECT_TRUE(isValidLoopPairRelay(kFrozenLocked, kPinsFrozen, kFrozenLocked));
  EXPECT_TRUE(isValidLoopPairRelay(kLockedKeep, kPinsFrozen, kFrozenLocked));
  EXPECT_TRUE(isValidLoopPairRelay(
      kKeepValue, kEmpty, ObjAttributes().setDontTouch().setKeepValue()));

  // Invalid: non-net-protection bits on loop_out.
  EXPECT_FALSE(isValidLoopPairRelay(kDontTouch, kEmpty, kDontTouch));
  EXPECT_FALSE(isValidLoopPairRelay(kPinsFrozen, kEmpty, kFrozen));
  EXPECT_FALSE(isValidLoopPairRelay(
      ObjAttributes().setKeepValue().setPinsFrozen(), kEmpty, kKeepValue));

  // Invalid: frozenLocked mismatch between loop_out and driver.
  EXPECT_FALSE(isValidLoopPairRelay(kFrozen, kPinsFrozen, kFrozenLocked));
  EXPECT_FALSE(isValidLoopPairRelay(kEmpty, kPinsFrozen, kFrozenLocked));
  EXPECT_FALSE(isValidLoopPairRelay(kFrozenLocked, kEmpty, kFrozen));

  // Invalid: loop_out frozen when driver is not frozen.
  EXPECT_FALSE(isValidLoopPairRelay(kFrozen, kEmpty, kKeepValue));
  EXPECT_FALSE(isValidLoopPairRelay(kFrozen, kEmpty, kEmpty));

  // Invalid: loop_out keepValue when driver has no net protection.
  EXPECT_FALSE(isValidLoopPairRelay(kKeepValue, kEmpty, kEmpty));
  EXPECT_FALSE(isValidLoopPairRelay(kKeepValue, kEmpty, kDontTouch));
  EXPECT_FALSE(isValidLoopPairRelay(kKeepValue, kEmpty, kPinsFrozen));

  // Invalid: loop_in does not match expected pinsFrozen witness.
  EXPECT_FALSE(isValidLoopPairRelay(kFrozenLocked, kEmpty, kFrozenLocked));
  EXPECT_FALSE(
      isValidLoopPairRelay(kFrozenLocked,
                           ObjAttributes().setPinsFrozen().setKeepValue(),
                           kFrozenLocked));
  EXPECT_FALSE(isValidLoopPairRelay(kFrozen, kPinsFrozen, kFrozen));
  EXPECT_FALSE(isValidLoopPairRelay(kEmpty, kPinsFrozen, kEmpty));
}

TEST_F(ObjAttributesTest, EditorEnforcesRegInCanRestructureAndNetRename)
{
  ModuleBuilder b(name("regin_and_net_rename"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId c = b.addPi(name("c"), 1);
  const ObjId q = b.addRegisterOut(1, flop(b));
  const ObjId q_in = b.addRegisterIn(q, {a, clk});
  const ObjId keep_net = b.add(Op::kNot, 1, {a});
  const ObjId frozen_net = b.add(Op::kNot, 1, {c});
  b.setName(keep_net, name("keep_w"));
  b.setName(frozen_net, name("frozen_w"));
  b.addObjAttributes(keep_net, kKeepValue);
  b.addObjAttributes(frozen_net, kFrozen);
  b.addPo(name("y0"), q);
  b.addPo(name("y1"), keep_net);
  b.addPo(name("y2"), frozen_net);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  // Instance locks on kRegOut refuse setFanin()/setFanins() on paired kRegIn.
  for (const ObjAttributes lock : {kDontTouch, kSizeOnly, kConstraint}) {
    {
      Editor e(m);
      e.setObjAttributes(q, lock);
      ASSERT_TRUE(e.commit(design_).ok());
    }
    expectRefused(m, [&](Editor& e) { e.setFanin(q_in, 0, c); });
    expectRefused(m, [&](Editor& e) { e.setFanins(q_in, {c, clk}); });
  }

  // setName() refuses renaming or clearing keepValue/frozen nets.
  for (const ObjId net : {keep_net, frozen_net}) {
    expectRefused(m, [&](Editor& e) { e.setName(net, name("other")); });
    expectRefused(m, [&](Editor& e) { e.setName(net, NameId()); });
  }

  // Net-only protection does not block renaming objects whose name is an
  // instance name (nameIsNetName() == false); instance protection still does.
  ModuleBuilder ib(name("inst_rename_net_only"));
  const ObjId ia = ib.addPi(name("a"), 1);
  const ObjId cell = ib.add(Op::kCell, 1, {ia}, LibCellId().rawIndex());
  const ObjId inst = ib.add(Op::kInst, 0, {ia}, 0);
  const ObjId inst_out = ib.add(Op::kFan, 1, {inst}, 0);
  ib.setName(cell, name("u_cell"));
  ib.setName(inst, name("u_inst"));
  ib.addPo(name("y_cell"), cell);
  ib.addPo(name("y_inst"), inst_out);
  absl::StatusOr<Module> built = std::move(ib).finish();
  ASSERT_TRUE(built.ok()) << built.status();
  Module im = std::move(*built);
  ASSERT_FALSE(im.nameIsNetName(cell));
  ASSERT_FALSE(im.nameIsNetName(inst));

  int seq = 0;
  for (const ObjId obj : {cell, inst}) {
    for (const ObjAttributes net_prot : {kKeepValue, kFrozen}) {
      const NameId renamed = name(absl::StrCat("renamed_", ++seq));
      Editor e(im);
      e.setObjAttributes(obj, net_prot);
      e.setName(obj, renamed);
      EXPECT_TRUE(e.ok()) << e.status();
      EXPECT_EQ(im.objName(obj), renamed);
    }
    {
      Editor e(im);
      e.setObjAttributes(obj, kDontTouch);
    }
    expectRefused(im, [&](Editor& e) { e.setName(obj, name("blocked")); });
  }
}

TEST_F(ObjAttributesTest, EditorCanMoveReadersOffAndCanAddReader)
{
  ModuleBuilder b(name("move_and_add_reader"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId c = b.addPi(name("c"), 1);
  const ObjId unread_pi = b.addPi(name("unread_pi"), 1);
  const ObjId locked = b.addPi(name("locked"), 1);
  const ObjId dt = b.add(Op::kNot, 1, {a});
  const ObjId r1 = b.add(Op::kNot, 1, {dt});
  const ObjId r2 = b.add(Op::kAnd, 1, {a, c});
  const ObjId unread = b.add(Op::kNot, 1, {c});
  const ObjId loop_out = b.addLoopOut(1);
  b.addLoopIn(loop_out, locked);
  const ObjId loop_reader = b.add(Op::kNot, 1, {loop_out});
  b.addObjAttributes(dt, kDontTouch);
  b.addObjAttributes(locked, kFrozenLocked);
  b.addPo(name("y0"), r1);
  b.addPo(name("y1"), r2);
  b.addPo(name("y2"), loop_reader);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  // Driver instance dont_touch does not block moving readers off (unprotected
  // net: canMoveReadersOff() is true).
  {
    Editor e(m);
    e.setFanin(r1, 0, c);
    EXPECT_TRUE(e.commit(design_).ok());
    EXPECT_EQ(m.fanin(r1, 0), c);
  }
  {
    Editor e(m);
    e.setFanin(r1, 0, dt);
    ASSERT_TRUE(e.commit(design_).ok());
  }
  {
    Editor e(m);
    EXPECT_EQ(e.transferFanouts(dt, c), 1);
    EXPECT_TRUE(e.commit(design_).ok());
  }

  // frozenLocked() refuses adding readers across all mutators.
  expectRefused(m, [&](Editor& e) { e.add(Op::kNot, 1, {locked}); });
  expectRefused(m, [&](Editor& e) { e.setFanin(r2, 0, locked); });
  expectRefused(m, [&](Editor& e) { e.setFanins(r2, {locked, c}); });
  expectRefused(m, [&](Editor& e) { e.transferFanouts(r1, locked); });
  expectRefused(m, [&](Editor& e) { e.replace(r1, locked); });
  expectRefused(m, EditMode::kBulk, [&](Editor& e) { e.replace(r1, locked); });
  expectRefused(m, [&](Editor& e) { e.dissolveLoopPair(loop_out); });

  // kBulk conservatively refuses redirecting onto a frozenLocked() target even
  // when `from` is unread (both non-Pi and Pi); kIncremental knows `unread`
  // has no readers and permits both transferFanouts() and replace().
  for (const ObjId from : {unread, unread_pi}) {
    expectRefused(
        m, EditMode::kBulk, [&](Editor& e) { e.replace(from, locked); });
    EXPECT_FALSE(m.isDead(from));
  }
  {
    Editor e(m);
    EXPECT_EQ(e.transferFanouts(unread, locked), 0);
    e.replace(unread, locked);
    EXPECT_TRUE(e.commit(design_).ok());
    EXPECT_TRUE(m.isDead(unread));
  }
  expectWellFormed(id);

  // addRegisterIn() and addLoopIn() also refuse frozenLocked() fanins without
  // mutating the module.
  {
    Editor e(m);
    const RegClassId reg_cls = m.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
    const ObjId reg = e.addRegisterOut(1, reg_cls);
    const uint64_t after_out = m.checksum(design_);
    EXPECT_FALSE(e.addRegisterIn(reg, {locked, clk}).isValid());
    EXPECT_FALSE(e.ok());
    EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_EQ(m.checksum(design_), after_out);
  }
  {
    Editor e(m);
    const ObjId lo = e.addLoopOut(1);
    const uint64_t after_out = m.checksum(design_);
    EXPECT_FALSE(e.addLoopIn(lo, locked).isValid());
    EXPECT_FALSE(e.ok());
    EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_EQ(m.checksum(design_), after_out);
  }
}

TEST_F(ObjAttributesTest, ModuleMemoryBytesExcludesEmptySooTables)
{
  const Module empty;
  EXPECT_EQ(empty.memoryBytes(), size_t{0});

  ModuleBuilder b(name("mem_bytes"));
  const ObjId a = b.addPi(name("a"), 1);
  std::vector<ObjId> nodes;
  nodes.reserve(8);
  for (int i = 0; i < 8; ++i) {
    nodes.push_back(b.add(Op::kNot, 1, {a}));
  }
  b.addPo(name("y"), nodes.back());
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);
  const size_t baseline = m.memoryBytes();
  EXPECT_GT(baseline, size_t{0});

  // Attaching attributes to existing objects grows only `obj_attrs_`.
  {
    Editor e(m);
    for (const ObjId n : nodes) {
      e.setObjAttributes(n, kKeepValue);
    }
    ASSERT_TRUE(e.commit(design_).ok());
  }
  const size_t after_attrs = m.memoryBytes();
  EXPECT_GT(after_attrs, baseline);

  // Attaching source locations to existing objects grows only `obj_locs_`.
  const NameId file = name("mem.sv");
  {
    Editor e(m);
    for (int i = 0; i < std::ssize(nodes); ++i) {
      e.setObjSourceLoc(nodes[i], SourceLoc(file, i + 1));
    }
    ASSERT_TRUE(e.commit(design_).ok());
  }
  EXPECT_GT(m.memoryBytes(), after_attrs);
}

TEST_F(ObjAttributesTest, EditorReplaceRegWithFansAndFrozenLockedTargets)
{
  ModuleBuilder b(name("replace_reg_fans_locked"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId d = b.addPi(name("d"), 1);
  const RegClassId cls = flop(b);
  // `reg_from` only feeds its own dying `kRegIn` on output 0, plus a live PO
  // on its `kQN` fan.
  const ObjId reg_from = b.addRegisterOut(1, cls);
  const ObjId reg_in_from = b.addRegisterIn(reg_from, {reg_from, clk});
  const ObjId qn_from
      = b.add(Op::kFan, 1, {reg_from}, static_cast<int>(RegOutput::kQN));
  // Target 1: existing `kQN` fan is frozenLocked() (must refuse before edit).
  const ObjId reg_locked_qn = b.addRegisterOut(1, cls);
  b.addRegisterIn(reg_locked_qn, {d, clk});
  const ObjId qn_locked
      = b.add(Op::kFan, 1, {reg_locked_qn}, static_cast<int>(RegOutput::kQN));
  b.addObjAttributes(qn_locked, kFrozenLocked);
  // Target 2: output 0 is frozenLocked(), with no `kQN` fan yet (self-reading
  // `reg_from` has no surviving output-0 readers so replace() must succeed).
  const ObjId reg_locked_q = b.addRegisterOut(1, cls);
  b.addRegisterIn(reg_locked_q, {d, clk});
  b.addObjAttributes(reg_locked_q, kFrozenLocked);
  const ObjId po_qn_from = b.addPo(name("y_qn_from"), qn_from);
  b.addPo(name("y_q_locked"), reg_locked_q);
  b.addPo(name("y_qn_locked"), qn_locked);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  // Refuses without mutating when target's matching kFan is frozenLocked().
  expectRefused(m, [&](Editor& e) { e.replace(reg_from, reg_locked_qn); });
  EXPECT_FALSE(m.isDead(reg_from));
  EXPECT_FALSE(m.isDead(qn_from));

  // Succeeds when only output 0 is frozenLocked() and `reg_from`'s sole
  // output-0 reader is its own dying kRegIn.
  {
    Editor e(m);
    e.replace(reg_from, reg_locked_q);
    ASSERT_TRUE(e.commit(design_).ok()) << e.status();
  }
  EXPECT_TRUE(m.isDead(reg_from));
  EXPECT_TRUE(m.isDead(reg_in_from));
  EXPECT_TRUE(m.isDead(qn_from));
  const ObjId moved_qn = m.fanin(po_qn_from, 0);
  ASSERT_TRUE(m.isValid(moved_qn) && !m.isDead(moved_qn));
  EXPECT_EQ(m.op(moved_qn), Op::kFan);
  EXPECT_EQ(m.fanOwner(moved_qn), reg_locked_q);
  EXPECT_EQ(m.fanOutput(moved_qn), static_cast<int>(RegOutput::kQN));
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, EditorCheckRemovableGuardsFrozenLockedReaders)
{
  ModuleBuilder b(name("check_removable_frozen_reader"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId locked = b.addPi(name("locked"), 1);
  b.addObjAttributes(locked, kFrozenLocked);
  const ObjId unread_reader = b.add(Op::kNot, 1, {locked});
  const ObjId live_reader = b.add(Op::kNot, 1, {locked});
  const RegClassId cls = flop(b);
  const ObjId unread_reg = b.addRegisterOut(1, cls);
  const ObjId unread_reg_in = b.addRegisterIn(unread_reg, {locked, clk});
  const ObjId pf_unread = b.add(Op::kNot, 1, {a});
  const ObjId pf_live = b.add(Op::kNot, 1, {a});
  b.addObjAttributes(pf_unread, kPinsFrozen);
  b.addObjAttributes(pf_live, kPinsFrozen);
  const ObjId locked_reg = b.addRegisterOut(1, cls);
  b.addRegisterIn(locked_reg, {a, clk});
  b.addObjAttributes(locked_reg, kFrozenLocked);
  const ObjId opt_qn
      = b.add(Op::kFan, 1, {locked_reg}, static_cast<int>(RegOutput::kQN));
  const ObjId opt_scan_out
      = b.add(Op::kFan, 1, {locked_reg}, static_cast<int>(RegOutput::kScanOut));
  b.addPo(name("y_locked"), locked);
  b.addPo(name("y_reader"), live_reader);
  b.addPo(name("y_pf"), pf_live);
  b.addPo(name("y_reg"), locked_reg);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  // Removing or replacing a non-kFan reader (or unread register whose kRegIn
  // reads a frozenLocked() driver) or a pinsFrozen() object is refused.
  expectRefused(m, [&](Editor& e) { e.remove(unread_reader); });
  expectRefused(m, [&](Editor& e) { e.remove(unread_reg); });
  expectRefused(m, [&](Editor& e) { e.replace(live_reader, a); });
  expectRefused(
      m, EditMode::kBulk, [&](Editor& e) { e.replace(live_reader, a); });
  expectRefused(m, [&](Editor& e) { e.remove(pf_unread); });
  expectRefused(m, [&](Editor& e) { e.replace(pf_live, a); });
  EXPECT_FALSE(m.isDead(unread_reader));
  EXPECT_FALSE(m.isDead(unread_reg));
  EXPECT_FALSE(m.isDead(live_reader));
  EXPECT_FALSE(m.isDead(pf_unread));
  EXPECT_FALSE(m.isDead(pf_live));

  // Removing an unread optional kFan of a frozenLocked() owner is allowed
  // (a kFan is an output handle, not a net reader of its owner).
  {
    Editor e(m);
    e.remove(opt_qn);
    ASSERT_TRUE(e.commit(design_).ok()) << e.status();
    EXPECT_TRUE(m.isDead(opt_qn));
    EXPECT_FALSE(m.isDead(locked_reg));
  }

  // sweep() keeps unread non-kFan readers (and state pairs) of frozenLocked()
  // drivers even without pinsFrozen(), while still sweeping unread optional
  // kFans of a frozenLocked() owner.
  {
    Editor e(m);
    EXPECT_EQ(e.sweep(), 1);
    ASSERT_TRUE(e.commit(design_).ok()) << e.status();
    EXPECT_TRUE(m.isDead(opt_scan_out));
    EXPECT_FALSE(m.isDead(unread_reader));
    EXPECT_FALSE(m.isDead(unread_reg));
    EXPECT_FALSE(m.isDead(unread_reg_in));
    EXPECT_FALSE(m.isDead(pf_unread));
  }
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, EditorSetFaninsChecksProtectedMultiplicityDeltas)
{
  ModuleBuilder b(name("set_fanins_multiplicity"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId c = b.addPi(name("c"), 1);
  const ObjId locked = b.addPi(name("locked"), 1);
  const ObjId kept = b.addPi(name("kept"), 1);
  b.addObjAttributes(locked, kFrozenLocked);
  b.addObjAttributes(kept, kKeepValue);
  const ObjId locked_reader = b.add(Op::kAnd, 1, {locked, a});
  b.addObjAttributes(locked_reader, kPinsFrozen);
  const ObjId kept_reader = b.add(Op::kAnd, 1, {kept, kept});
  b.addPo(name("y_locked"), locked_reader);
  b.addPo(name("y_kept"), kept_reader);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  // A pinsFrozen() reader may rewire its non-frozen fanins via setFanin() and
  // setFanins() as long as its frozenLocked() fanin count is preserved.
  {
    Editor e(m);
    e.setFanin(locked_reader, 1, c);
    ASSERT_TRUE(e.commit(design_).ok()) << e.status();
    EXPECT_EQ(m.fanin(locked_reader, 0), locked);
    EXPECT_EQ(m.fanin(locked_reader, 1), c);
  }
  {
    Editor e(m);
    e.setFanins(locked_reader, {a, locked});
    ASSERT_TRUE(e.commit(design_).ok()) << e.status();
    EXPECT_EQ(m.fanin(locked_reader, 0), a);
    EXPECT_EQ(m.fanin(locked_reader, 1), locked);
  }

  // Count-increasing/decreasing on frozenLocked() and count-decreasing on
  // keepValue() are refused without mutating the module.
  expectRefused(
      m, [&](Editor& e) { e.setFanins(locked_reader, {locked, locked}); });
  expectRefused(m, [&](Editor& e) { e.setFanins(locked_reader, {a, a}); });
  expectRefused(m, [&](Editor& e) { e.setFanins(kept_reader, {kept, a}); });
  expectWellFormed(id);
}

}  // namespace
}  // namespace syn::test

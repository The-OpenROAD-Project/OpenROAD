// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Object attributes (ObjAttributes, ObjAttributes.h): storage, Editor
// enforcement, and rebuilds that must carry them.

#include <array>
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
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::SourceLoc;
using ::syn::lir::topologicalOrder;
using ::testing::HasSubstr;

constexpr ObjAttributes kDontTouch = ObjAttributes().setDontTouch();
constexpr ObjAttributes kSizeOnly = ObjAttributes().setSizeOnly();
constexpr ObjAttributes kConstraint = ObjAttributes().setConstrained();
constexpr ObjAttributes kKeepValue = ObjAttributes().setKeepValue();

class ObjAttributesTest : public ::testing::Test
{
 protected:
  NameId name(const std::string& s) { return design_.names().intern(s); }

  void expectWellFormed(ModId id)
  {
    const absl::Status s = checkWellFormed(design_, design_.module(id));
    EXPECT_TRUE(s.ok()) << s;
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

TEST_F(ObjAttributesTest, PredicatesFollowTheAttributes)
{
  EXPECT_TRUE(ObjAttributes().removable());
  EXPECT_FALSE(kKeepValue.removable());
  EXPECT_TRUE(kKeepValue.restructurable());
  EXPECT_FALSE(kConstraint.restructurable());
  EXPECT_TRUE(kConstraint.resizable());
  EXPECT_TRUE(kSizeOnly.resizable());
  EXPECT_FALSE(kDontTouch.resizable());
  EXPECT_FALSE(kSizeOnly.renamable());
  // keep_hierarchy only stops flatten: it needs an entry but allows every
  // edit.
  const ObjAttributes keep = ObjAttributes().setKeepHierarchy();
  EXPECT_TRUE(keep.any());
  EXPECT_TRUE(keep.removable());
  EXPECT_TRUE(keep.restructurable());
  EXPECT_TRUE(keep.renamable());
  EXPECT_TRUE(keep.resizable());
  ObjAttributes merged = kConstraint;
  merged |= keep;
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
  EXPECT_TRUE(none.removable());
  EXPECT_TRUE(none.restructurable());
  EXPECT_TRUE(none.resizable());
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

}  // namespace
}  // namespace syn::test

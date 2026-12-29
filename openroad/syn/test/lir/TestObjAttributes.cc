// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Object attributes (ObjAttributes, ObjAttributes.h): storage, Editor
// enforcement, and rebuilds that must carry them.

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <random>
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
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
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

using ::syn::lir::BitRange;
using ::syn::lir::BoundaryOpt;
using ::syn::lir::checkWellFormed;
using ::syn::lir::ConstId;
using ::syn::lir::Design;
using ::syn::lir::EditMode;
using ::syn::lir::Editor;
using ::syn::lir::IdRemap;
using ::syn::lir::isValidLoopPairAttrs;
using ::syn::lir::LibCellId;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::ModuleEditObserver;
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
using ::syn::lir::TableMode;
using ::syn::lir::topologicalOrder;
using ::syn::lir::TriNetKind;
using ::syn::lir::TriPortDir;
using ::testing::ElementsAre;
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

class AliasObserver final : public ModuleEditObserver
{
 public:
  struct Alias
  {
    ObjId survivor;
    NameId dropped;
    NameId kept;
    bool operator==(const Alias&) const = default;
  };

  void onAliasDropped(ObjId survivor,
                      NameId dropped_name,
                      NameId kept_name) override;
  const std::vector<Alias>& aliases() const { return aliases_; }

 private:
  std::vector<Alias> aliases_;
};

void AliasObserver::onAliasDropped(ObjId survivor,
                                   NameId dropped_name,
                                   NameId kept_name)
{
  aliases_.push_back(Alias{
      .survivor = survivor,
      .dropped = dropped_name,
      .kept = kept_name,
  });
}

class ObjAttributesTest : public ::testing::Test
{
 protected:
  NameId name(std::string_view s) { return design_.names().intern(s); }

  ConstId invLut() { return design_.consts().internUint(2, 0b01); }

  void expectWellFormed(ModId id)
  {
    const absl::Status s = checkWellFormed(design_, design_.module(id));
    EXPECT_TRUE(s.ok()) << s;
  }

  ObjId find(ModId id, std::string_view n)
  {
    const Module& m = design_.module(id);
    const NameId wanted = design_.names().find(n);
    for (const ObjId obj : m.objects()) {
      if (!m.isDead(obj) && wanted.isValid()
          && (m.netName(obj) == wanted || m.instName(obj) == wanted)) {
        return obj;
      }
    }
    return ObjId();
  }

  static RegClassId flop(ModuleBuilder& b)
  {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  }

  ModId addInverterModule(std::string_view mod_name,
                          std::string_view in_name = "a",
                          int width = 1,
                          bool invert = true)
  {
    ModuleBuilder b(name(mod_name));
    const ObjId a = b.addPi(name(in_name), width);
    b.addPo(name("y"), invert ? b.add(Op::kNot, width, {a}) : a);
    return addModuleOrFail(design_, std::move(b));
  }

  ModId addTwoOutModule(std::string_view mod_name)
  {
    ModuleBuilder b(name(mod_name));
    const ObjId a = b.addPi(name("a"), 1);
    b.addPo(name("y0"), b.add(Op::kNot, 1, {a}));
    b.addPo(name("y1"), a);
    return addModuleOrFail(design_, std::move(b));
  }

  ObjId addDtLut(ModuleBuilder& b, ObjId in)
  {
    const ObjId lut = b.add(Op::kLut, 1, {in}, invLut().rawIndex());
    b.addObjAttributes(lut, kDontTouch);
    return lut;
  }

  struct MoveFanFixture
  {
    ModId id;
    ObjId clk;
    ObjId d;
    RegClassId cls;
    ObjId q_from;
    ObjId qn_from;
    ObjId dt_reader;
    ObjId po_other;
  };

  MoveFanFixture makeMoveFanModule(std::string_view mod_name)
  {
    ModuleBuilder b(name(mod_name));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 1);
    const RegClassId cls = flop(b);
    const ObjId q_from = b.addRegisterOut(1, cls);
    b.addRegisterIn(q_from, {d, clk});
    const ObjId qn_from
        = b.add(Op::kFan, 1, {q_from}, static_cast<int>(RegOutput::kQN));
    const ObjId dt_reader = addDtLut(b, qn_from);
    b.addPo(name("y_q"), q_from);
    b.addPo(name("y_qn"), dt_reader);
    const ObjId po_other = b.addPo(name("y_other"), d);
    const ModId id = addModuleOrFail(design_, std::move(b));
    EXPECT_TRUE(id.isValid());
    return MoveFanFixture{
        .id = id,
        .clk = clk,
        .d = d,
        .cls = cls,
        .q_from = q_from,
        .qn_from = qn_from,
        .dt_reader = dt_reader,
        .po_other = po_other,
    };
  }

  template <typename Fn>
  void expectRefused(Module& m,
                     Fn&& edit,
                     EditMode mode = EditMode::kIncremental,
                     std::string_view expected_substr = "",
                     bool check_unchanged = true)
  {
    const uint64_t checksum = check_unchanged ? m.checksum(design_) : 0;
    const int64_t revision = check_unchanged ? m.revision() : 0;
    Editor e(m, mode);
    edit(e);
    EXPECT_FALSE(e.ok());
    EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
    if (!expected_substr.empty()) {
      EXPECT_THAT(e.status().message(), HasSubstr(expected_substr));
    }
    if (check_unchanged) {
      EXPECT_EQ(e.commit(design_), e.status());
      EXPECT_EQ(m.checksum(design_), checksum);
      EXPECT_EQ(m.revision(), revision);
    }
  }

  template <typename Fn>
  void expectCommitOk(Module& m,
                      Fn&& edit,
                      EditMode mode = EditMode::kIncremental)
  {
    Editor e(m, mode);
    edit(e);
    const absl::Status s = e.commit(design_);
    EXPECT_TRUE(s.ok()) << s;
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
};

TEST_F(ObjAttributesTest, BuilderSortsAndMergesEntries)
{
  ModuleBuilder b(name("m"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId x = b.add(Op::kNot, 4, {a});
  const ObjId y = b.addRegisterOut(4, flop(b));
  b.addRegisterIn(y, {x, clk});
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
  EXPECT_EQ(m.objAttributes(y), ObjAttributes().setSizeOnly().setConstrained());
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
  const std::array<ObjAttributes, 9> kVariants = {
      ObjAttributes(all).setDontTouch(false),
      ObjAttributes(all).setSizeOnly(false),
      ObjAttributes(all).setConstrained(false),
      ObjAttributes(all).setKeepHierarchy(false),
      ObjAttributes(all).setBoundaryOpt(BoundaryOpt::kNone),
      ObjAttributes(all).setKeepValue(false),
      ObjAttributes(all).setFrozen(false),
      ObjAttributes(all).setFrozenLocked(false),
      ObjAttributes(all).setPinsFrozen(false),
  };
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

TEST_F(ObjAttributesTest, BoundaryLevelImpliesKeepHierarchy)
{
  EXPECT_EQ(kEmpty.boundaryOpt(), BoundaryOpt::kFull);
  EXPECT_TRUE(kBoundNone.keepHierarchy());
  EXPECT_TRUE(kBoundConst.keepHierarchy());
  EXPECT_EQ(ObjAttributes(kKeepHier).setBoundaryOpt(BoundaryOpt::kNone),
            kBoundNone);
  EXPECT_EQ(ObjAttributes(kBoundNone).setKeepHierarchy(), kBoundNone);
  // kFull lowers a restricted instance to kept; clearing keep_hierarchy drops
  // the boundary restriction too.
  EXPECT_EQ(ObjAttributes(kBoundNone).setBoundaryOpt(BoundaryOpt::kFull),
            kKeepHier);
  EXPECT_EQ(ObjAttributes(kBoundNone).setKeepHierarchy(false), kEmpty);
  EXPECT_EQ(ObjAttributes().setBoundaryOpt(BoundaryOpt::kFull), kEmpty);
  EXPECT_EQ(kKeepHier.boundaryOpt(), BoundaryOpt::kFull);
  EXPECT_EQ(kBoundConst.boundaryOpt(), BoundaryOpt::kConstOnly);
  EXPECT_EQ(kBoundNone.boundaryOpt(), BoundaryOpt::kNone);
  EXPECT_NE(kBoundConst, kBoundNone);

  // Merging keeps the stricter level regardless of operand order.
  ObjAttributes m1 = kBoundConst;
  m1 |= kBoundNone;
  EXPECT_EQ(m1.boundaryOpt(), BoundaryOpt::kNone);
  m1 |= kBoundConst;
  EXPECT_EQ(m1.boundaryOpt(), BoundaryOpt::kNone);
  m1 |= kKeepValue;
  EXPECT_EQ(m1, ObjAttributes(kBoundNone).setKeepValue());

  ObjAttributes m2 = kBoundNone;
  m2 |= kBoundConst;
  EXPECT_EQ(m2.boundaryOpt(), BoundaryOpt::kNone);
  ObjAttributes m3;
  m3 |= kBoundConst;
  EXPECT_EQ(m3.boundaryOpt(), BoundaryOpt::kConstOnly);
}

TEST_F(ObjAttributesTest, EditorSetsReplacesAndClears)
{
  ModuleBuilder b(name("m"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId x = b.addRegisterOut(4, flop(b));
  b.addRegisterIn(x, {a, clk});
  b.addPo(name("o"), b.add(Op::kNot, 4, {x}));
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);
  EXPECT_FALSE(m.hasObjAttributes());

  expectCommitOk(m, [&](Editor& e) {
    e.setObjAttributes(a, kKeepValue);
    e.setObjAttributes(x, kDontTouch);
    EXPECT_EQ(m.numObjAttributes(), 2);
    EXPECT_EQ(m.objAttributes(x), kDontTouch);
    EXPECT_EQ(m.objAttributes(a), kKeepValue);
    e.setObjAttributes(x, kSizeOnly);
    EXPECT_EQ(m.objAttributes(x), kSizeOnly);
    e.setObjAttributes(x, {});
    EXPECT_FALSE(m.record(x).flags.has_attr);
    EXPECT_EQ(m.numObjAttributes(), 1);
  });
}

TEST_F(ObjAttributesTest, SweepKeepsAndCompactRemaps)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId dead = b.add(Op::kNot, 4, {a});
  const ObjId kept = b.add(Op::kXor, 4, {a, a});
  const ObjId keeper = b.add(Op::kBuf, 4, {kept});
  b.setNetName(keeper, name("keeper"));
  b.addPo(name("o"), a);
  b.addObjAttributes(keeper, kKeepValue);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  Editor e(m);
  EXPECT_EQ(e.sweep(), 1);
  EXPECT_TRUE(m.isDead(dead));
  EXPECT_FALSE(m.isDead(kept));
  EXPECT_FALSE(m.isDead(keeper));
  const IdRemap remap = e.compact();
  EXPECT_TRUE(e.commit(design_).ok());
  const ObjId moved = remap(keeper);
  ASSERT_TRUE(moved.isValid());
  EXPECT_EQ(m.objAttributes(moved), kKeepValue);
  EXPECT_EQ(find(id, "keeper"), moved);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, DeadObjectsKeepTheirMetadataUntilCompact)
{
  const ModId child = addInverterModule("child", "a", 4);
  ASSERT_TRUE(child.isValid());

  ModuleBuilder tb(name("top"));
  const ObjId x = tb.addPi(name("x"), 4);
  const ObjId inst = tb.add(Op::kInst, 0, {x}, child.value());
  const ObjId fan = tb.add(Op::kFan, 4, {inst}, 0);
  tb.addObjAttributes(inst, kKeepHier);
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
  EXPECT_EQ(m.objAttributes(inst), kKeepHier);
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
  const RegClassId other = b.regClasses().intern(
      b.regClasses().get(cls).withInit(RegInit::inlineValue(0, 0xF)));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId q = b.addRegisterOut(4, cls);
  const ObjId d = b.add(Op::kXor, 4, {a, q});
  b.addRegisterIn(q, {d, clk});
  const ObjId keep = b.add(Op::kBuf, 4, {d});
  b.addPo(name("o"), keep);
  b.addObjAttributes(q, kConstraint);
  b.addObjAttributes(keep, kKeepValue);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  expectCommitOk(m, [&](Editor& e) {
    e.setData(q, other.rawIndex());   // constrained register may be remapped
    e.setInstName(q, name("q_reg"));  // had no instance name yet
    e.setFanin(keep, 0, a);           // keep_value cone may change
  });
  EXPECT_EQ(m.regClassId(q), other);
}

TEST_F(ObjAttributesTest, ForbiddenEditsAreRefused)
{
  const ConstId lut_table = design_.consts().internUint(4, 0b1000);
  const ConstId other_lut_table = design_.consts().internUint(4, 0b1110);
  ModuleBuilder b(name("m"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId c = b.addPi(name("c"), 4);
  const ObjId keep = b.add(Op::kBuf, 4, {b.add(Op::kXor, 4, {a, c})});
  const ObjId reader = b.add(Op::kNot, 4, {keep});
  const ObjId a0 = b.add(Op::kSlice, 1, {a}, 0);
  const ObjId c0 = b.add(Op::kSlice, 1, {c}, 0);
  const ObjId lut = b.add(Op::kLut, 1, {a0, c0}, lut_table.rawIndex());
  const ObjId touched_lut = b.add(Op::kLut, 1, {a0, c0}, lut_table.rawIndex());
  const ObjId touched = b.addRegisterOut(4, flop(b));
  b.addRegisterIn(touched, {a, clk});
  const ObjId unused = b.addRegisterOut(4, flop(b));
  b.addRegisterIn(unused, {c, clk});
  b.setInstName(lut, name("u_lut"));
  b.setNetName(keep, name("keep_n"));
  b.addPo(name("o"),
          b.add(Op::kConcat, 10, {lut, touched_lut, reader, touched}));
  b.addObjAttributes(keep, kKeepValue);
  b.addObjAttributes(lut, kConstraint);
  b.addObjAttributes(touched_lut, kDontTouch);
  b.addObjAttributes(touched, kDontTouch);
  b.addObjAttributes(unused, kSizeOnly);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  auto check = [&](EditMode mode, auto&& fn) {
    expectRefused(m, fn, mode, "forbid it");
  };
  check(EditMode::kIncremental, [&](Editor& e) { e.remove(unused); });
  check(EditMode::kIncremental, [&](Editor& e) { e.replace(keep, a); });
  check(EditMode::kBulk, [&](Editor& e) { e.replace(touched_lut, a0); });
  check(EditMode::kIncremental, [&](Editor& e) { e.replace(touched, a); });
  check(EditMode::kIncremental, [&](Editor& e) { e.setFanin(reader, 0, a); });
  check(EditMode::kIncremental, [&](Editor& e) { e.setFanins(lut, {c0, a0}); });
  check(EditMode::kIncremental, [&](Editor& e) { e.transferFanouts(keep, a); });
  check(EditMode::kIncremental,
        [&](Editor& e) { e.setData(lut, other_lut_table.rawIndex()); });
  check(EditMode::kIncremental,
        [&](Editor& e) { e.setInstName(lut, name("renamed")); });
  check(EditMode::kIncremental,
        [&](Editor& e) { e.setNetName(keep, name("renamed_net")); });
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, RebuildCopiesAttributes)
{
  ModuleBuilder b(name("m"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId q = b.addRegisterOut(4, flop(b));
  const ObjId q_in = b.addRegisterIn(q, {a, clk});
  b.addPo(name("o"), q);
  b.addObjAttributes(a, kKeepValue);
  b.addObjAttributes(q, kConstraint);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());

  const Module& src = design_.module(id);
  ModuleBuilder rebuild(src);
  const ObjId nq = rebuild.copy(q, {});
  rebuild.copy(q_in, {rebuild.input(1), rebuild.input(0)});
  rebuild.copy(src.outputs()[0], {nq});
  const absl::StatusOr<IdRemap> remap = std::move(rebuild).install(design_, id);
  ASSERT_TRUE(remap.ok()) << remap.status();
  const Module& m = design_.module(id);
  EXPECT_EQ(m.objAttributes(m.inputs()[1]), kKeepValue);
  EXPECT_EQ(m.objAttributes((*remap)(q)), kConstraint);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, InstanceOnlyAttributesRejectedOnLogic)
{
  struct Case
  {
    const char* label = "";
    ObjAttributes attrs;
    const char* expected_msg = "";
  };
  const auto kCases = std::to_array<Case>({
      {
          .label = "keep_hierarchy",
          .attrs = kKeepHier,
          .expected_msg = "keep_hierarchy",
      },
      {
          .label = "boundary_none",
          .attrs = kBoundNone,
          .expected_msg = "boundary restriction",
      },
  });
  for (const Case& c : kCases) {
    SCOPED_TRACE(c.label);
    ModuleBuilder b(name("top"));
    const ObjId a = b.addPi(name("a"), 4);
    const ObjId n = b.add(Op::kNot, 4, {a});
    b.addObjAttributes(n, c.attrs);
    b.addPo(name("y"), n);
    const absl::StatusOr<Module> m = std::move(b).finish();
    ASSERT_TRUE(m.ok()) << m.status();
    const absl::Status s = checkWellFormed(design_, *m);
    EXPECT_FALSE(s.ok());
    EXPECT_THAT(s.message(), HasSubstr(c.expected_msg)) << s;
  }
}

TEST_F(ObjAttributesTest, RestrictedInstanceKeepsItsPortNames)
{
  const ModId child = addInverterModule("child", "a", 4);
  const ModId renamed = addInverterModule("renamed", "b", 4);
  const absl::StatusOr<ModId> same
      = design_.copyModule(child, name("child_copy"));
  ASSERT_TRUE(same.ok()) << same.status();

  ModuleBuilder tb(name("top"));
  const ObjId x = tb.addPi(name("x"), 4);
  const ObjId kept = tb.add(Op::kInst, 0, {x}, child.value());
  const ObjId other = tb.add(Op::kInst, 0, {x}, child.value());
  tb.addObjAttributes(kept, kBoundNone);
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

  expectCommitOk(m, [&](Editor& e) {
    EXPECT_EQ(e.setInstModule(design_, kept, renamed).code(),
              absl::StatusCode::kFailedPrecondition);
    EXPECT_EQ(m.instModule(kept), child);
    EXPECT_TRUE(e.setInstModule(design_, kept, *same).ok());
    EXPECT_EQ(m.instModule(kept), *same);
    // An unrestricted instance only needs the same widths.
    EXPECT_TRUE(e.setInstModule(design_, other, renamed).ok());
  });
  expectWellFormed(top);
}

// Random combinational modules with duplicates and dead logic; random named
// objects get random attributes. sweep + compact and a full rebuild must keep
// every attributed object with its attributes.
TEST_F(ObjAttributesTest, RandomModulesKeepAttributedObjects)
{
  const std::array<ObjAttributes, 2> net_kinds = {kKeepValue, kFrozen};
  const std::array<ObjAttributes, 3> inst_kinds
      = {kDontTouch, kSizeOnly, kConstraint};
  const std::array<Op, 4> ops = {Op::kAnd, Op::kOr, Op::kXor, Op::kNot};
  for (int seed = 0; seed < 50; ++seed) {
    std::mt19937_64 rng(seed);
    ModuleBuilder b(name(absl::StrCat("rand", seed)));
    const ObjId clk = b.addPi(name("clk"), 1);
    const RegClassId reg_cls = flop(b);
    std::vector<ObjId> values;
    values.reserve(3);
    for (int i = 0; i < 3; ++i) {
      values.push_back(b.addPi(name(absl::StrCat("i", i)), 8));
    }
    std::vector<std::pair<std::string, ObjAttributes>> expected;
    std::vector<ObjId> gates;
    for (int g = 0; g < 60; ++g) {
      const Op op = ops[rng() % 4];
      const ObjId f0 = values[rng() % values.size()];
      const ObjId f1 = values[rng() % values.size()];
      ObjId id;
      const std::string n = absl::StrCat("g", seed, "_", g);
      if (rng() % 5 == 0) {
        if (rng() % 2 == 0) {
          id = b.addRegisterOut(8, reg_cls);
          b.addRegisterIn(id, {f0, clk});
          b.setInstName(id, name(n));
          const ObjAttributes attrs = inst_kinds[rng() % inst_kinds.size()];
          b.addObjAttributes(id, attrs);
          expected.emplace_back(n, attrs);
        } else {
          const ObjId logic
              = op == Op::kNot ? b.add(op, 8, {f0}) : b.add(op, 8, {f0, f1});
          id = b.add(Op::kBuf, 8, {logic});
          b.setNetName(id, name(n));
          const ObjAttributes attrs = net_kinds[rng() % net_kinds.size()];
          b.addObjAttributes(id, attrs);
          expected.emplace_back(n, attrs);
        }
      } else {
        id = op == Op::kNot ? b.add(op, 8, {f0}) : b.add(op, 8, {f0, f1});
        b.setNetName(id, name(n));
      }
      values.push_back(id);
      gates.push_back(id);
    }
    for (int o = 0; o < 3; ++o) {
      b.addPo(name(absl::StrCat("o", o)), gates[rng() % gates.size()]);
    }
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());

    expectCommitOk(design_.module(id), [](Editor& e) {
      e.sweep();
      e.compact();
    });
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

TEST_F(ObjAttributesTest, LockFrozenNetsStampsPinsFrozenAndEnforcesMembership)
{
  ModuleBuilder b(name("frozen_lock"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId fr = b.addPi(name("fr"), 1);
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId c = b.addPi(name("c"), 1);
  b.addObjAttributes(fr, kFrozen);
  const ObjId reader = b.add(Op::kAnd, 1, {fr, a});
  const ObjId dead_reader = b.add(Op::kNot, 1, {fr});
  const ObjId q = b.addRegisterOut(1, flop(b));
  const ObjId q_in = b.addRegisterIn(q, {a, clk});
  const ObjId other = b.add(Op::kXor, 1, {a, c});
  b.addPo(name("y"), b.add(Op::kOr, 1, {reader, q}));
  b.addPo(name("y_other"), other);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);
  ASSERT_FALSE(m.objAttributes(fr).frozenLocked());

  // While unlocked: adding and removing a reader of `fr` is allowed.
  expectCommitOk(m, [&](Editor& e) {
    const ObjId pre_reader = e.add(Op::kNot, 1, {fr});
    ASSERT_TRUE(pre_reader.isValid());
    e.remove(pre_reader);
  });

  // Locking sets frozen_locked, stamps pins_frozen on readers, is idempotent.
  expectCommitOk(m, [&](Editor& e) {
    EXPECT_EQ(e.lockFrozenNets(), 2);
    EXPECT_TRUE(m.objAttributes(fr).frozenLocked());
    EXPECT_TRUE(m.objAttributes(reader).pinsFrozen());
    EXPECT_TRUE(m.objAttributes(dead_reader).pinsFrozen());
    EXPECT_FALSE(m.objAttributes(q_in).pinsFrozen());
    const int64_t rev_after_lock = m.revision();
    EXPECT_EQ(e.lockFrozenNets(), 0);
    EXPECT_EQ(m.revision(), rev_after_lock);
  });

  // Locked: non-frozen fanins of a pins_frozen reader may still rewire.
  expectCommitOk(m, [&](Editor& e) { e.setFanin(reader, 1, c); });

  // Locked: adding, disconnecting, or removing a reader of `fr` is refused.
  auto check = [&](EditMode mode, auto&& fn) {
    expectRefused(m, fn, mode, "frozen net");
  };
  check(EditMode::kIncremental, [&](Editor& e) { e.add(Op::kNot, 1, {fr}); });
  check(EditMode::kIncremental, [&](Editor& e) { e.setFanin(other, 0, fr); });
  check(EditMode::kIncremental,
        [&](Editor& e) { e.setFanins(other, {fr, c}); });
  check(EditMode::kIncremental, [&](Editor& e) { e.setFanin(reader, 0, c); });
  check(EditMode::kIncremental, [&](Editor& e) { e.remove(dead_reader); });
  check(EditMode::kIncremental, [&](Editor& e) { e.transferFanouts(q, fr); });
  check(EditMode::kBulk, [&](Editor& e) { e.replace(other, fr); });
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, LockFrozenNetsSkipsLiveFrozenKBufAndLocksEligible)
{
  // Case 1: independent frozen PI and frozen kBuf in the same module.
  {
    ModuleBuilder b(name("frozen_kbuf_independent"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId pi_fr = b.addPi(name("pi_fr"), 1);
    b.addObjAttributes(pi_fr, kFrozen);
    const ObjId buf = b.add(Op::kBuf, 1, {a});
    b.addObjAttributes(buf, kFrozen);
    const ObjId pi_reader = b.add(Op::kNot, 1, {pi_fr});
    const ObjId buf_reader = b.add(Op::kNot, 1, {buf});
    b.addPo(name("y0"), pi_reader);
    b.addPo(name("y1"), buf_reader);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectCommitOk(m, [&](Editor& e) {
      EXPECT_EQ(e.lockFrozenNets(), 1);
      EXPECT_TRUE(m.objAttributes(pi_fr).frozenLocked());
      EXPECT_TRUE(m.objAttributes(pi_reader).pinsFrozen());
      EXPECT_TRUE(m.objAttributes(buf).frozen());
      EXPECT_FALSE(m.objAttributes(buf).frozenLocked());
      EXPECT_FALSE(m.objAttributes(buf_reader).pinsFrozen());
      const int64_t rev = m.revision();
      EXPECT_EQ(e.lockFrozenNets(), 0);
      EXPECT_EQ(m.revision(), rev);
    });
    expectWellFormed(id);
  }

  // Case 2: frozen kBuf reading a frozen PI gets pins_frozen while unlocked.
  {
    ModuleBuilder b(name("frozen_kbuf_reads_frozen_pi"));
    const ObjId pi_fr = b.addPi(name("pi_fr"), 1);
    b.addObjAttributes(pi_fr, kFrozen);
    const ObjId buf = b.add(Op::kBuf, 1, {pi_fr});
    b.addObjAttributes(buf, kFrozen);
    const ObjId y = b.addPo(name("y"), buf);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectCommitOk(m, [&](Editor& e) {
      EXPECT_EQ(e.lockFrozenNets(), 1);
      EXPECT_TRUE(m.objAttributes(pi_fr).frozenLocked());
      EXPECT_TRUE(m.objAttributes(buf).frozen());
      EXPECT_FALSE(m.objAttributes(buf).frozenLocked());
      EXPECT_TRUE(m.objAttributes(buf).pinsFrozen());
      EXPECT_FALSE(m.objAttributes(y).pinsFrozen());
    });
    expectWellFormed(id);
  }
}

TEST_F(ObjAttributesTest, LockFrozenNetsWithAndWithoutFanoutsBulkAndFans)
{
  const ModId child = addInverterModule("lock_child");
  ASSERT_TRUE(child.isValid());

  for (const bool build_fanouts : {false, true}) {
    SCOPED_TRACE(build_fanouts ? "fanouts built" : "fanouts not built");
    ModuleBuilder b(name(build_fanouts ? "lock_built" : "lock_not_built"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId inst = b.add(Op::kInst, 0, {a}, child.value());
    const ObjId fan = b.add(Op::kFan, 1, {inst}, 0);
    b.addObjAttributes(fan, kFrozen);
    const ObjId q = b.addRegisterOut(1, flop(b));
    const ObjId q_in = b.addRegisterIn(q, {fan, clk});
    b.addPo(name("y"), q);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectCommitOk(m, [&](Editor& e) {
      if (build_fanouts) {
        EXPECT_TRUE(e.hasFanouts(fan));
      }
      EXPECT_EQ(e.lockFrozenNets(), 1);
      EXPECT_TRUE(m.objAttributes(fan).frozenLocked());
      EXPECT_FALSE(m.objAttributes(fan).pinsFrozen());
      EXPECT_TRUE(m.objAttributes(q_in).pinsFrozen());
      EXPECT_FALSE(m.objAttributes(q).pinsFrozen());
    });
    expectWellFormed(id);
  }

  // EditMode::kBulk with pending redirects flushes redirects before locking.
  {
    ModuleBuilder b(name("lock_bulk_redirects"));
    const ObjId fr = b.addPi(name("fr"), 1);
    const ObjId a = b.addPi(name("a"), 1);
    b.addObjAttributes(fr, kFrozen);
    const ObjId n = b.add(Op::kNot, 1, {a});
    const ObjId reader = b.add(Op::kNot, 1, {n});
    b.addPo(name("y"), reader);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectCommitOk(
        m,
        [&](Editor& e) {
          e.replace(n, fr);
          EXPECT_EQ(e.lockFrozenNets(), 1);
          EXPECT_TRUE(m.objAttributes(fr).frozenLocked());
          EXPECT_TRUE(m.objAttributes(reader).pinsFrozen());
          EXPECT_EQ(m.fanin(reader, 0), fr);
        },
        EditMode::kBulk);
    expectWellFormed(id);
  }
}

TEST_F(ObjAttributesTest, LockFrozenNetsPropagatesThroughLoopPairs)
{
  std::array<ObjAttributes, 2> relay_attrs;
  for (int pass = 0; pass < 2; ++pass) {
    const bool build_fanouts = pass == 1;
    SCOPED_TRACE(build_fanouts ? "fanouts_built" : "no_fanouts");
    ModuleBuilder b(
        name(build_fanouts ? "lock_loops_fanouts" : "lock_loops_scan"));
    const ObjId fr = b.addPi(name("fr"), 1);
    b.addObjAttributes(fr, kFrozen);
    const ObjId raw = b.addPi(name("raw"), 1);
    const ObjId buf_fr = b.add(Op::kBuf, 1, {raw});
    b.addObjAttributes(buf_fr, kFrozen);

    // Chained loop pairs fr -> li1 -> lo1 -> li2 -> lo2 -> y, with li2 added
    // before li1, so the order of the objects is not the one of the chain.
    const ObjId lo1 = b.addLoopOut(1);
    const ObjId lo2 = b.addLoopOut(1);
    const ObjId li2 = b.addLoopIn(lo2, lo1);
    const ObjId li1 = b.addLoopIn(lo1, fr);
    const ObjId y = b.addPo(name("y"), lo2);

    // Loop pair with keepValue+frozen on lo_kv relays only frozenLocked to
    // downstream lo_kv2 (matching both with and without fanouts).
    const ObjId lo_kv = b.addLoopOut(1);
    b.addObjAttributes(lo_kv, ObjAttributes().setKeepValue().setFrozen());
    const ObjId li_kv = b.addLoopIn(lo_kv, fr);
    const ObjId lo_kv2 = b.addLoopOut(1);
    const ObjId li_kv2 = b.addLoopIn(lo_kv2, lo_kv);
    const ObjId y_kv = b.addPo(name("y_kv"), lo_kv2);

    // Loop pair over an unlegalized kBuf(frozen) must stay unlocked.
    const ObjId lo_buf = b.addLoopOut(1);
    b.addObjAttributes(lo_buf, kFrozen);
    const ObjId li_buf = b.addLoopIn(lo_buf, buf_fr);
    const ObjId y_buf = b.addPo(name("y_buf"), lo_buf);

    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectCommitOk(m, [&](Editor& e) {
      if (build_fanouts) {
        EXPECT_TRUE(e.hasFanouts(fr));
      }
      EXPECT_EQ(e.lockFrozenNets(), 6);  // li1, li2, y, li_kv, li_kv2, y_kv
      EXPECT_TRUE(m.objAttributes(fr).frozenLocked());
      EXPECT_TRUE(m.objAttributes(lo1).frozenLocked());
      EXPECT_TRUE(m.objAttributes(lo2).frozenLocked());
      EXPECT_TRUE(m.objAttributes(li1).pinsFrozen());
      EXPECT_TRUE(m.objAttributes(li2).pinsFrozen());
      EXPECT_TRUE(m.objAttributes(y).pinsFrozen());
      EXPECT_TRUE(m.objAttributes(li_kv).pinsFrozen());
      EXPECT_TRUE(m.objAttributes(li_kv2).pinsFrozen());
      EXPECT_TRUE(m.objAttributes(y_kv).pinsFrozen());
      EXPECT_TRUE(m.objAttributes(buf_fr).frozen());
      EXPECT_FALSE(m.objAttributes(buf_fr).frozenLocked());
      EXPECT_TRUE(m.objAttributes(lo_buf).frozen());
      EXPECT_FALSE(m.objAttributes(lo_buf).frozenLocked());
      EXPECT_FALSE(m.objAttributes(li_buf).pinsFrozen());
      EXPECT_FALSE(m.objAttributes(y_buf).pinsFrozen());
      EXPECT_EQ(e.lockFrozenNets(), 0);
    });
    expectWellFormed(id);
    relay_attrs[pass] = m.objAttributes(lo_kv2);
  }
  EXPECT_EQ(relay_attrs[0], relay_attrs[1]);
  EXPECT_TRUE(relay_attrs[1].frozenLocked());
  EXPECT_FALSE(relay_attrs[1].keepValue());
}

TEST_F(ObjAttributesTest, BulkPendingRedirectsRespectFrozenLockedAndKeptDrivers)
{
  // Case 1: kBulk conservatively refuses redirecting onto a frozen_locked
  // target even when `from` is unread (both kPi and non-kPi).
  {
    ModuleBuilder b(name("bulk_unread_locked"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId pi_free = b.addPi(name("pi_free"), 1);
    const ObjId pi_fr = b.addPi(name("pi_fr"), 1);
    b.addObjAttributes(pi_fr, kFrozenLocked);
    const ObjId unread = b.add(Op::kNot, 1, {a});
    b.addObjAttributes(b.addPo(name("y"), pi_fr), kPinsFrozen);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    for (const ObjId from : {pi_free, unread}) {
      expectRefused(
          m,
          [&](Editor& e) {
            EXPECT_FALSE(e.canReplace(from, pi_fr));
            e.replace(from, pi_fr);
          },
          EditMode::kBulk,
          "frozen net");
      EXPECT_FALSE(m.isDead(from));
    }
    expectWellFormed(id);
  }

  // Case 2: chained pending redirect `pi_free -> unread_tmp -> target` whose
  // target subsequently becomes frozen_locked still refuses add({pi_free}).
  {
    ModuleBuilder b(name("bulk_chained_pi_locked"));
    const ObjId pi_free = b.addPi(name("pi_free"), 1);
    const ObjId target = b.addPi(name("target"), 1);
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId unread_tmp = b.add(Op::kNot, 1, {a});
    b.addPo(name("y"), target);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());

    expectRefused(
        design_.module(id),
        [&](Editor& e) {
          e.replace(pi_free, unread_tmp);
          e.replace(unread_tmp, target);
          e.setObjAttributes(target, kFrozenLocked);
          ASSERT_TRUE(e.ok());
          e.add(Op::kNot, 1, {pi_free});
        },
        EditMode::kBulk,
        "frozen net",
        /*check_unchanged=*/false);
  }

  // Case 3: redirecting `a` onto keep_value `kept` forbids disconnecting
  // `reader` from `a` via setFanin() before applyRedirects().
  {
    ModuleBuilder b(name("bulk_redirect_to_kept"));
    const ObjId x = b.addPi(name("x"), 1);
    const ObjId kept = b.addPi(name("kept"), 1);
    b.addObjAttributes(kept, kKeepValue);
    const ObjId a = b.add(Op::kNot, 1, {x});
    const ObjId reader = b.add(Op::kNot, 1, {a});
    b.addPo(name("y"), reader);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());

    expectRefused(
        design_.module(id),
        [&](Editor& e) {
          e.replace(a, kept);
          e.setFanin(reader, 0, x);
        },
        EditMode::kBulk,
        "",
        /*check_unchanged=*/false);
  }
}

TEST_F(ObjAttributesTest, MixedLockedAndUnlockedFrozenNetsEnforceIndependently)
{
  ModuleBuilder b(name("mixed_frozen"));
  const ObjId locked_pi = b.addPi(name("locked"), 1);
  const ObjId unlocked_pi = b.addPi(name("unlocked"), 1);
  b.addObjAttributes(locked_pi, kFrozenLocked);
  b.addObjAttributes(unlocked_pi, kFrozen);
  const ObjId locked_reader = b.add(Op::kNot, 1, {locked_pi});
  b.addObjAttributes(locked_reader, kPinsFrozen);
  const ObjId unlocked_reader = b.add(Op::kNot, 1, {unlocked_pi});
  b.addPo(name("y0"), locked_reader);
  b.addPo(name("y1"), unlocked_reader);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  expectCommitOk(m, [&](Editor& e) {
    const ObjId extra = e.add(Op::kNot, 1, {unlocked_pi});
    ASSERT_TRUE(extra.isValid());
    e.remove(extra);
  });
  expectRefused(m, [&](Editor& e) { e.add(Op::kNot, 1, {locked_pi}); });
  expectCommitOk(m, [&](Editor& e) {
    EXPECT_EQ(e.lockFrozenNets(), 1);
    EXPECT_TRUE(m.objAttributes(unlocked_pi).frozenLocked());
    EXPECT_TRUE(m.objAttributes(unlocked_reader).pinsFrozen());
  });
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, DriverDontTouchReaderMovesAndFreshIdentityExemption)
{
  ModuleBuilder b(name("driver_dt_reader_moves"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId c = b.addPi(name("c"), 1);
  const ObjId dt_driver = addDtLut(b, a);
  const ObjId free_reader = b.add(Op::kNot, 1, {dt_driver});
  const ObjId src = b.add(Op::kNot, 1, {a});
  const ObjId existing_alt = b.add(Op::kNot, 1, {c});
  const ObjId dt_reader = addDtLut(b, src);
  b.addPo(name("y0"), free_reader);
  b.addPo(name("y1"), dt_reader);
  b.addPo(name("y2"), existing_alt);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  expectCommitOk(m, [&](Editor& e) {
    EXPECT_TRUE(e.readersMovable(dt_driver));
    e.setFanin(free_reader, 0, c);
  });
  expectRefused(m, [&](Editor& e) {
    EXPECT_FALSE(e.readersMovable(src));
    e.replace(src, existing_alt);
  });
  expectCommitOk(m,
                 [&](Editor& e) { e.replace(src, e.add(Op::kNot, 1, {c})); });
  expectRefused(
      m,
      [&](Editor& e) {
        e.replace(m.fanin(dt_reader, 0), e.add(Op::kSlice, 1, {a}, 0));
      },
      EditMode::kIncremental,
      "",
      /*check_unchanged=*/false);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, EditorUnprotectedKBufFailsWellFormed)
{
  ModuleBuilder b(name("unprotected_buf"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId po = b.addPo(name("y"), a);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  Editor e(m);
  e.setFanin(po, 0, e.add(Op::kBuf, 1, {a}));
  const absl::Status status = checkWellFormed(design_, m);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_THAT(status.message(), HasSubstr("kBuf must carry net protection"));
}

TEST_F(ObjAttributesTest, MoveFanReadersFreshTargetChecks)
{
  constexpr int kQN = static_cast<int>(RegOutput::kQN);

  // Rejections: the QN output of the new register is itself read, named, or
  // protected.
  for (const int mode : {0, 1, 2}) {
    SCOPED_TRACE(mode);
    const MoveFanFixture f
        = makeMoveFanModule(absl::StrCat("move_fan_reject_", mode));
    expectRefused(
        design_.module(f.id),
        [&](Editor& e) {
          const ObjId q_to = e.addRegisterOut(1, f.cls);
          e.addRegisterIn(q_to, {f.d, f.clk});
          const ObjId qn_to = e.getOrAddFan(q_to, kQN, 1);
          if (mode == 0) {
            e.setFanin(f.po_other, 0, qn_to);
          } else if (mode == 1) {
            e.setNetName(qn_to, name("qn_mapped"));
          } else {
            e.setObjAttributes(qn_to, kKeepValue);
          }
          e.replace(f.q_from, q_to);
        },
        EditMode::kIncremental,
        "moves a reader whose pins are protected",
        /*check_unchanged=*/false);
    const Module& refused_m = design_.module(f.id);
    EXPECT_FALSE(refused_m.isDead(f.q_from));
    EXPECT_FALSE(refused_m.isDead(f.qn_from));
    EXPECT_EQ(refused_m.fanin(f.dt_reader, 0), f.qn_from);
  }

  // Rejection: an older register, which gets its QN kFan only now.
  {
    const MoveFanFixture f = makeMoveFanModule("move_fan_old_owner");
    Module& m = design_.module(f.id);
    ObjId q_old;
    expectCommitOk(m, [&](Editor& e) {
      q_old = e.addRegisterOut(1, f.cls);
      e.addRegisterIn(q_old, {f.d, f.clk});
    });
    expectRefused(
        m,
        [&](Editor& e) { e.replace(f.q_from, q_old); },
        EditMode::kIncremental,
        "moves a reader whose pins are protected");
  }

  // Allowed: only output 0 of the new register is named, read, and protected.
  for (const bool has_qn : {false, true}) {
    SCOPED_TRACE(has_qn);
    const MoveFanFixture f
        = makeMoveFanModule(absl::StrCat("move_fan_fresh_", has_qn));
    Module& m = design_.module(f.id);
    ObjId q_to;
    expectCommitOk(m, [&](Editor& e) {
      q_to = e.addRegisterOut(1, f.cls);
      e.addRegisterIn(q_to, {f.d, f.clk});
      e.setNetName(q_to, name("q_mapped"));
      e.setFanin(f.po_other, 0, q_to);
      e.setObjAttributes(q_to, kKeepValue);
      if (has_qn) {
        e.getOrAddFan(q_to, kQN, 1);
      }
      e.replace(f.q_from, q_to);
    });
    EXPECT_TRUE(m.isDead(f.q_from));
    EXPECT_TRUE(m.isDead(f.qn_from));
    const ObjId new_qn = m.fanin(f.dt_reader, 0);
    EXPECT_EQ(m.op(new_qn), Op::kFan);
    EXPECT_EQ(m.fanOwner(new_qn), q_to);
    expectWellFormed(f.id);
  }
}

// Each output of a cell is a net of its own, so the order does not matter.
TEST_F(ObjAttributesTest, TakeoverOntoMultiOutputCellInAnyOrder)
{
  constexpr int kQN = static_cast<int>(RegOutput::kQN);
  for (const bool qn_first : {false, true}) {
    SCOPED_TRACE(qn_first);
    ModuleBuilder b(name(absl::StrCat("takeover_order_", qn_first)));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId c = b.addPi(name("c"), 1);
    const RegClassId cls = flop(b);
    const ObjId g0 = b.add(Op::kNot, 1, {a});
    const ObjId g1 = b.add(Op::kNot, 1, {c});
    const ObjId dt0 = addDtLut(b, g0);
    const ObjId dt1 = addDtLut(b, g1);
    b.addPo(name("y0"), dt0);
    b.addPo(name("y1"), dt1);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);
    Editor e(m);
    const ObjId q = e.addRegisterOut(1, cls);
    e.addRegisterIn(q, {a, clk});
    const ObjId qn = e.getOrAddFan(q, kQN, 1);
    if (qn_first) {
      e.replace(g1, qn);
      e.replace(g0, q);
    } else {
      e.replace(g0, q);
      e.replace(g1, qn);
    }
    EXPECT_TRUE(e.commit(design_).ok()) << e.status();
    EXPECT_EQ(m.fanin(dt0, 0), q);
    EXPECT_EQ(m.fanin(dt1, 0), qn);
  }
}

TEST_F(ObjAttributesTest, ReplaceRejectsNewFanOfPreExistingOwner)
{
  constexpr int kQN = static_cast<int>(RegOutput::kQN);
  const ModId child_id = addTwoOutModule("two_out");
  ASSERT_TRUE(child_id.isValid());

  ModuleBuilder b(name("preexisting_fan_owner"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId inst = b.add(Op::kInst, 0, {a}, child_id.value());
  const ObjId inst_y0 = b.add(Op::kFan, 1, {inst}, 0);
  const ObjId reg = b.addRegisterOut(1, flop(b));
  b.addRegisterIn(reg, {a, clk});
  const ObjId src = b.add(Op::kNot, 1, {a});
  const ObjId dt_reader = addDtLut(b, src);
  b.addPo(name("o0"), inst_y0);
  b.addPo(name("o1"), reg);
  b.addPo(name("o2"), dt_reader);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  expectRefused(
      m,
      [&](Editor& e) { e.replace(src, e.getOrAddFan(inst, 1, 1)); },
      EditMode::kIncremental,
      "",
      /*check_unchanged=*/false);
  expectRefused(
      m,
      [&](Editor& e) { e.replace(src, e.getOrAddFan(reg, kQN, 1)); },
      EditMode::kIncremental,
      "",
      /*check_unchanged=*/false);

  // A kFan of the very first fresh owner (owner.value() == initial_size_) is
  // eligible to take over `src`'s net.
  ObjId fresh_fan;
  expectCommitOk(m, [&](Editor& e) {
    const ObjId fresh_inst = e.add(Op::kInst, 0, {a}, child_id.value());
    fresh_fan = e.getOrAddFan(fresh_inst, 0, 1);
    EXPECT_TRUE(e.canReplace(src, fresh_fan));
    e.replace(src, fresh_fan);
  });
  EXPECT_EQ(m.fanin(dt_reader, 0), fresh_fan);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, BulkKeepsDontTouchPinsAndLockedNets)
{
  // Case 1: kBulk moves no dont_touch pin, neither to an existing nor to a new
  // object, also after another object was redirected to its driver.
  {
    ModuleBuilder b(name("bulk_dt_redirect"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId c = b.addPi(name("c"), 1);
    const ObjId src = b.add(Op::kNot, 1, {a});
    const ObjId same = b.add(Op::kNot, 1, {a});
    const ObjId existing = b.add(Op::kNot, 1, {c});
    const ObjId dt = addDtLut(b, src);
    const ObjId y_same = b.addPo(name("y_same"), same);
    b.addPo(name("y_dt"), dt);
    b.addPo(name("y_existing"), existing);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    Module copy = m.clone();
    expectRefused(
        copy, [&](Editor& e) { e.replace(src, existing); }, EditMode::kBulk);
    expectRefused(
        copy,
        [&](Editor& e) { e.replace(src, e.add(Op::kNot, 1, {c})); },
        EditMode::kBulk,
        "",
        /*check_unchanged=*/false);

    expectCommitOk(
        m,
        [&](Editor& e) {
          const ObjId fresh = e.add(Op::kNot, 1, {c});
          e.replace(same, src);
          EXPECT_FALSE(e.canReplace(src, existing));
          EXPECT_FALSE(e.canReplace(src, fresh));
        },
        EditMode::kBulk);
    EXPECT_EQ(m.fanin(dt, 0), src);
    EXPECT_EQ(m.fanin(y_same, 0), src);
    expectWellFormed(id);
  }

  // Case 2: bulk_cache_ invalidation on setObjAttributes() and sweep().
  // An unrelated attribute ensures module_.hasObjAttributes() is true from the
  // start, so that the cache is populated before setObjAttributes() / sweep().
  {
    ModuleBuilder b(name("bulk_cache_inval"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId c = b.addPi(name("c"), 1);
    const ObjId keep_pi = b.addPi(name("keep_pi"), 1);
    b.addObjAttributes(keep_pi, kKeepValue);
    const ObjId src1 = b.add(Op::kNot, 1, {a});
    const ObjId src2 = b.add(Op::kNot, 1, {c});
    const ObjId lut = b.add(Op::kLut, 1, {src1}, invLut().rawIndex());
    const ObjId dead_gate = b.add(Op::kNot, 1, {a});
    b.addPo(name("y1"), lut);
    b.addPo(name("y2"), src2);
    b.addPo(name("y_keep"), keep_pi);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    Module copy = m.clone();
    expectRefused(
        copy,
        [&](Editor& e) {
          e.replace(dead_gate, c);
          ASSERT_TRUE(e.ok()) << e.status();
          e.setObjAttributes(lut, kDontTouch);
          e.replace(src1, src2);
        },
        EditMode::kBulk,
        "",
        /*check_unchanged=*/false);

    expectCommitOk(
        m,
        [&](Editor& e) {
          e.setObjAttributes(lut, kDontTouch);
          EXPECT_FALSE(e.canReplace(src1, src2));
          e.sweep();
          ASSERT_TRUE(e.ok()) << e.status();
          EXPECT_TRUE(m.isDead(dead_gate));
          EXPECT_FALSE(e.canReplace(src1, src2));
          e.setObjAttributes(lut, {});
          e.replace(src1, src2);
        },
        EditMode::kBulk);
    EXPECT_EQ(m.fanin(lut, 0), src2);
    expectWellFormed(id);
  }

  // Case 3: add(), setFanin(), and setFanins() refuse frozen_locked in kBulk.
  {
    ModuleBuilder b(name("bulk_locked_edits"));
    const ObjId locked = b.addPi(name("locked"), 1);
    const ObjId a = b.addPi(name("a"), 1);
    b.addObjAttributes(locked, kFrozenLocked);
    const ObjId g = b.add(Op::kNot, 1, {a});
    b.addObjAttributes(b.addPo(name("y_locked"), locked), kPinsFrozen);
    b.addPo(name("y_g"), g);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectRefused(
        m,
        [&](Editor& e) {
          EXPECT_FALSE(e.add(Op::kNot, 1, {locked}).isValid());
        },
        EditMode::kBulk);
    expectRefused(
        m, [&](Editor& e) { e.setFanin(g, 0, locked); }, EditMode::kBulk);
    expectRefused(
        m, [&](Editor& e) { e.setFanins(g, {locked}); }, EditMode::kBulk);
    expectWellFormed(id);
  }
}

TEST_F(ObjAttributesTest, RegInRegOutAndTransferFanoutsConstraints)
{
  // Case 1: setFanin/setFanins on kRegIn refuse when paired kRegOut is locked.
  for (const ObjAttributes attr : {kDontTouch, kSizeOnly, kConstraint}) {
    ModuleBuilder b(name(absl::StrCat("regin_attr_", attr.checksum())));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d1 = b.addPi(name("d1"), 1);
    const ObjId d2 = b.addPi(name("d2"), 1);
    const ObjId q = b.addRegisterOut(1, flop(b));
    b.addObjAttributes(q, attr);
    const ObjId reg_in = b.addRegisterIn(q, {d1, clk});
    b.addPo(name("y"), q);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectRefused(m, [&](Editor& e) { e.setFanin(reg_in, 0, d2); });
    expectRefused(m, [&](Editor& e) { e.setFanins(reg_in, {d2, clk}); });
  }

  // Case 2: driver read by kRegIn of a dont_touch kRegOut.
  {
    ModuleBuilder b(name("dt_regin_reader"));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId c = b.addPi(name("c"), 1);
    const ObjId src = b.add(Op::kNot, 1, {a});
    const ObjId alt = b.add(Op::kNot, 1, {c});
    const ObjId q = b.addRegisterOut(1, flop(b));
    b.addObjAttributes(q, kDontTouch);
    const ObjId reg_in = b.addRegisterIn(q, {src, clk});
    b.addPo(name("y"), q);
    b.addPo(name("y_alt"), alt);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectRefused(
        m,
        [&](Editor& e) { e.transferFanouts(src, e.add(Op::kNot, 1, {c})); },
        EditMode::kIncremental,
        "",
        /*check_unchanged=*/false);
    expectRefused(m, [&](Editor& e) { e.replace(src, alt); });
    ObjId fresh;
    expectCommitOk(m, [&](Editor& e) {
      fresh = e.add(Op::kNot, 1, {c});
      e.replace(src, fresh);
    });
    EXPECT_EQ(m.fanin(reg_in, 0), fresh);
    expectWellFormed(id);
  }

  // Case 3: transferFanouts parity on size_only/constrained vs dt reader.
  {
    ModuleBuilder b(name("transfer_parity"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId c = b.addPi(name("c"), 1);
    const ObjId sized_drv = b.add(Op::kLut, 1, {a}, invLut().rawIndex());
    b.addObjAttributes(sized_drv, kSizeOnly);
    const ObjId constrained_drv = b.add(Op::kLut, 1, {a}, invLut().rawIndex());
    b.addObjAttributes(constrained_drv, kConstraint);
    const ObjId r1 = b.add(Op::kNot, 1, {sized_drv});
    const ObjId r2 = b.add(Op::kNot, 1, {constrained_drv});
    const ObjId plain_drv = b.add(Op::kNot, 1, {a});
    const ObjId dt_reader = addDtLut(b, plain_drv);
    b.addPo(name("y1"), r1);
    b.addPo(name("y2"), r2);
    b.addPo(name("y3"), dt_reader);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectCommitOk(m, [&](Editor& e) {
      EXPECT_EQ(e.transferFanouts(sized_drv, c), 1);
      EXPECT_EQ(e.transferFanouts(constrained_drv, c), 1);
    });
    EXPECT_EQ(m.fanin(r1, 0), c);
    EXPECT_EQ(m.fanin(r2, 0), c);
    expectRefused(
        m,
        [&](Editor& e) {
          e.transferFanouts(plain_drv, e.add(Op::kNot, 1, {c}));
        },
        EditMode::kIncremental,
        "",
        /*check_unchanged=*/false);
    expectWellFormed(id);
  }
}

TEST_F(ObjAttributesTest, SetFaninsMultiplicityAndStateInputLockedRefusals)
{
  // Case 1: setFanins() multiplicity preservation, fixed-pin slot stability on
  // Op::kLut vs commutative Op::kAnd, and locked fanin refusal.
  {
    const ConstId and_tbl = design_.consts().internUint(4, 0b1000);
    ModuleBuilder b(name("setfanins_mult"));
    const ObjId fr = b.addPi(name("fr"), 1);
    const ObjId locked = b.addPi(name("locked"), 1);
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId c = b.addPi(name("c"), 1);
    b.addObjAttributes(fr, kFrozen);
    b.addObjAttributes(locked, kFrozenLocked);
    const ObjId g_dup = b.add(Op::kAnd, 1, {fr, fr, a});
    const ObjId g_lock = b.add(Op::kAnd, 1, {locked, a});
    b.addObjAttributes(g_lock, kPinsFrozen);
    const ObjId lut = b.add(Op::kLut, 1, {locked, a}, and_tbl.rawIndex());
    b.addObjAttributes(lut, kPinsFrozen);
    b.addPo(name("y1"), g_dup);
    b.addPo(name("y2"), g_lock);
    b.addPo(name("y3"), lut);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectRefused(m, [&](Editor& e) { e.setFanins(g_dup, {fr, a, c}); });
    expectCommitOk(m, [&](Editor& e) { e.setFanins(g_dup, {fr, c, fr}); });
    expectRefused(m, [&](Editor& e) { e.setFanins(g_lock, {locked, locked}); });
    expectCommitOk(m, [&](Editor& e) { e.setFanins(g_lock, {c, locked}); });
    expectCommitOk(m, [&](Editor& e) { e.setFanins(lut, {locked, c}); });
    expectRefused(
        m,
        [&](Editor& e) { e.setFanins(lut, {c, locked}); },
        EditMode::kIncremental,
        "frozen net");
    expectWellFormed(id);
  }

  // Case 2: addRegisterIn() and addLoopIn() refuse frozen_locked fanins.
  {
    ModuleBuilder b(name("state_in_locked"));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId locked = b.addPi(name("locked"), 1);
    b.addObjAttributes(locked, kFrozenLocked);
    b.addObjAttributes(b.addPo(name("y"), locked), kPinsFrozen);
    const RegClassId rc = flop(b);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    Module copy1 = m.clone();
    ObjId q;
    uint64_t after_q = 0;
    expectRefused(
        copy1,
        [&](Editor& e) {
          q = e.addRegisterOut(1, rc);
          after_q = copy1.checksum(design_);
          EXPECT_FALSE(e.addRegisterIn(q, {locked, clk}).isValid());
        },
        EditMode::kIncremental,
        "frozen net",
        /*check_unchanged=*/false);
    EXPECT_FALSE(copy1.stateIn(q).isValid());
    EXPECT_EQ(copy1.checksum(design_), after_q);

    Module copy2 = m.clone();
    ObjId lo;
    uint64_t after_lo = 0;
    expectRefused(
        copy2,
        [&](Editor& e) {
          lo = e.addLoopOut(1);
          after_lo = copy2.checksum(design_);
          EXPECT_FALSE(e.addLoopIn(lo, locked).isValid());
        },
        EditMode::kIncremental,
        "frozen net",
        /*check_unchanged=*/false);
    EXPECT_FALSE(copy2.stateIn(lo).isValid());
    EXPECT_EQ(copy2.checksum(design_), after_lo);
    expectWellFormed(id);
  }
}

TEST_F(ObjAttributesTest, SetNameSetDataAndSetInstModuleConstraints)
{
  const ConstId buf_tbl = design_.consts().internUint(2, 0b10);
  const ModId child1 = addInverterModule("child_a", "a", 1, /*invert=*/true);
  const ModId child2 = addInverterModule("child_b", "a", 1, /*invert=*/false);
  ASSERT_TRUE(child1.isValid() && child2.isValid());

  ModuleBuilder b(name("meta_constraints"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 1);
  b.addObjAttributes(a, kKeepValue);
  const RegClassId rc_pos = flop(b);
  const RegClassId rc_alt = b.regClasses().intern(RegClass::generic(
      RegFlags{.latch = true},
      regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));

  const ObjId reg_sized = b.addRegisterOut(1, rc_pos);
  b.setNetName(reg_sized, name("q_sized"));
  b.addObjAttributes(reg_sized, kSizeOnly);
  b.addRegisterIn(reg_sized, {a, clk});

  const ObjId reg_dt = b.addRegisterOut(1, rc_pos);
  b.addObjAttributes(reg_dt, kDontTouch);
  b.addRegisterIn(reg_dt, {a, clk});

  const ObjId lut_sized = b.add(Op::kLut, 1, {a}, invLut().rawIndex());
  b.addObjAttributes(lut_sized, kSizeOnly);

  const ObjId inst_sized = b.add(Op::kInst, 0, {a}, child1.value());
  b.setInstName(inst_sized, name("u_sized"));
  b.addObjAttributes(inst_sized, kSizeOnly);

  const ObjId inst_keep_hier = b.add(Op::kInst, 0, {a}, child1.value());
  b.setInstName(inst_keep_hier, name("u_hier"));
  b.addObjAttributes(inst_keep_hier, kKeepHier);

  b.addPo(name("y0"), reg_sized);
  b.addPo(name("y1"), reg_dt);
  b.addPo(name("y2"), lut_sized);
  b.addPo(name("y3"), b.add(Op::kFan, 1, {inst_sized}, 0));
  b.addPo(name("y4"), b.add(Op::kFan, 1, {inst_keep_hier}, 0));
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  {
    Editor e(design_, m);
    e.setNetName(a, name("a_renamed"));
    EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
  }
  {
    Editor e(design_, m);
    e.setInstName(inst_sized, name("u_renamed"));
    EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
  }
  // The instance name is derived from the old net name, which needs a Design.
  {
    Editor e(design_, m);
    e.setNetName(reg_sized, name("q_sized_renamed"));
    const absl::Status commit_status = e.commit(design_);
    ASSERT_TRUE(commit_status.ok()) << commit_status;
    EXPECT_EQ(m.netName(reg_sized), name("q_sized_renamed"));
    EXPECT_EQ(m.instName(reg_sized), design_.names().find("q_sized_reg"));
  }
  // Net-only protection (keep_value / frozen) blocks setNetName() but still
  // allows setInstName() on the same instance op.
  for (const ObjAttributes net_prot : {kKeepValue, kFrozen}) {
    ModuleBuilder rb(
        name(absl::StrCat("net_prot_inst_rename_", net_prot.checksum())));
    const ObjId rclk = rb.addPi(name("clk"), 1);
    const ObjId rd = rb.addPi(name("d"), 1);
    const ObjId rq = rb.addRegisterOut(1, flop(rb));
    rb.addRegisterIn(rq, {rd, rclk});
    rb.setNetName(rq, name("q_net"));
    rb.setInstName(rq, name("u_q"));
    rb.addObjAttributes(rq, net_prot);
    rb.addPo(name("y"), rq);
    const ModId rid = addModuleOrFail(design_, std::move(rb));
    ASSERT_TRUE(rid.isValid());
    Module& rm = design_.module(rid);

    expectRefused(rm,
                  [&](Editor& e) { e.setNetName(rq, name("blocked_net")); });
    expectCommitOk(rm,
                   [&](Editor& e) { e.setInstName(rq, name("u_q_renamed")); });
    EXPECT_EQ(rm.instName(rq), name("u_q_renamed"));
    EXPECT_EQ(rm.netName(rq), name("q_net"));
    expectWellFormed(rid);
  }

  // setData(): size_only kRegOut allows resize; dont_touch and kLut refuse.
  expectRefused(m, [&](Editor& e) { e.setData(reg_dt, rc_alt.rawIndex()); });
  expectRefused(m,
                [&](Editor& e) { e.setData(lut_sized, buf_tbl.rawIndex()); });
  expectCommitOk(m,
                 [&](Editor& e) { e.setData(reg_sized, rc_alt.rawIndex()); });
  EXPECT_EQ(m.regClass(reg_sized), m.regClasses().get(rc_alt));

  // setInstModule(): size_only refuses without poisoning Editor::status();
  // keep_hierarchy allows matching port signatures.
  expectCommitOk(m, [&](Editor& e) {
    EXPECT_EQ(e.setInstModule(design_, inst_sized, child2).code(),
              absl::StatusCode::kFailedPrecondition);
    EXPECT_TRUE(e.ok());
    EXPECT_TRUE(e.setInstModule(design_, inst_keep_hier, child2).ok());
  });
  EXPECT_EQ(m.instModule(inst_keep_hier), child2);
  expectWellFormed(id);
}

// An object that was read before can still take over a net.
TEST_F(ObjAttributesTest, TakeoverOntoObjectThatLostItsReader)
{
  ModuleBuilder b(name("takeover_lost_reader"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId fr = b.addPi(name("fr"), 1);
  b.addObjAttributes(fr, kFrozenLocked);
  const ObjId src = b.add(Op::kNot, 1, {a});
  const ObjId dt_reader = addDtLut(b, src);
  b.addObjAttributes(b.addPo(name("y_fr"), fr), kPinsFrozen);
  b.addPo(name("y"), dt_reader);
  const ModId id = addModuleOrFail(design_, std::move(b));
  Module& m = design_.module(id);

  ObjId fresh;
  expectCommitOk(m, [&](Editor& e) {
    fresh = e.add(Op::kNot, 1, {a});
    const ObjId unread = e.add(Op::kNot, 1, {a});
    const ObjId temp_reader = e.add(Op::kNot, 1, {fresh});
    EXPECT_FALSE(e.canReplace(src, fresh));
    e.setFanin(temp_reader, 0, a);
    EXPECT_TRUE(e.canReplace(src, fresh));
    e.replace(src, fresh);
    // Moves no reader to the locked net.
    e.replace(unread, fr);
  });
  EXPECT_EQ(m.fanin(dt_reader, 0), fresh);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, ReplaceSelfFeedbackRegisterOntoFrozenLockedDriver)
{
  ModuleBuilder b(name("self_feedback_hold"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId fr = b.addPi(name("fr"), 1);
  b.addObjAttributes(fr, kFrozenLocked);
  const ObjId q = b.addRegisterOut(1, flop(b));
  b.addRegisterIn(q, {q, clk});
  b.addObjAttributes(b.addPo(name("y"), fr), kPinsFrozen);
  const ModId id = addModuleOrFail(design_, std::move(b));
  Module& m = design_.module(id);

  expectCommitOk(m, [&](Editor& e) { e.replace(q, fr); });
  EXPECT_TRUE(m.isDead(q));
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, ReplaceNamedFreshCellAllowsOutput0DontTouchReader)
{
  ModuleBuilder b(name("named_fresh_cell_out0"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId from = b.add(Op::kNot, 1, {a});
  const ObjId dt_reader = addDtLut(b, from);
  b.addPo(name("y"), dt_reader);
  const ModId id = addModuleOrFail(design_, std::move(b));
  Module& m = design_.module(id);

  Editor e(m);
  const ObjId cell = e.add(Op::kCell, 1, {a}, /*data=*/0);
  e.setInstName(cell, name("u_inv"));
  e.replace(from, cell);
  Design unchecked;
  const absl::Status commit_status = e.commit(unchecked);
  ASSERT_TRUE(commit_status.ok()) << commit_status;
  EXPECT_EQ(m.fanin(dt_reader, 0), cell);
  EXPECT_EQ(m.instName(cell), name("u_inv"));
}

TEST_F(ObjAttributesTest, WideSetFaninsMaySwapButNotDropKeptPins)
{
  ModuleBuilder b(name("wide_rewire"));
  const ObjId keep_pi = b.addPi(name("k"), 1);
  b.addObjAttributes(keep_pi, kKeepValue);
  const ObjId free_pi = b.addPi(name("f"), 1);
  std::vector<ObjId> fanins(20, free_pi);
  fanins[0] = keep_pi;
  fanins[10] = keep_pi;
  const ObjId cat = b.add(Op::kConcat, 20, fanins);
  b.addPo(name("y"), cat);
  const ModId id = addModuleOrFail(design_, std::move(b));
  Module& m = design_.module(id);

  // Permuting keeps multiplicity of keep_pi (2 == 2): allowed.
  expectCommitOk(m, [&](Editor& e) {
    std::vector<ObjId> perm(20, free_pi);
    perm[3] = keep_pi;
    perm[19] = keep_pi;
    e.setFanins(cat, perm);
  });
  // Dropping one occurrence of keep_pi (1 < 2): refused.
  expectRefused(m, [&](Editor& e) {
    std::vector<ObjId> drop(20, free_pi);
    drop[3] = keep_pi;
    e.setFanins(cat, drop);
  });
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, ModuleLogicalPermissionsBridgeRegOutAndRegIn)
{
  ModuleBuilder b(name("logical_reg_perms"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId data = b.addPi(name("data"), 1);
  const ObjId reg_out = b.addRegisterOut(1, flop(b));
  const ObjId reg_in = b.addRegisterIn(reg_out, {data, clk});
  const ObjId loop_out = b.addLoopOut(1);
  const ObjId loop_in = b.addLoopIn(loop_out, clk);
  const ObjId inv = b.add(Op::kNot, 1, {clk});
  b.addPo(name("q"), reg_out);
  b.addPo(name("l"), loop_out);
  b.addPo(name("y"), inv);
  const ModId id = addModuleOrFail(design_, std::move(b));
  Module& m = design_.module(id);
  const std::array<ObjId, 5> all_objs
      = {reg_out, reg_in, loop_out, loop_in, inv};

  EXPECT_FALSE(m.hasObjAttributes());
  for (const ObjId obj : all_objs) {
    EXPECT_TRUE(m.canRestructure(obj));
    EXPECT_FALSE(m.pinsFrozen(obj));
  }

  // Instance locks on kRegOut propagate through canRestructure(reg_in).
  for (const ObjAttributes lock : {kDontTouch, kSizeOnly, kConstraint}) {
    expectCommitOk(m, [&](Editor& e) { e.setObjAttributes(reg_out, lock); });
    EXPECT_FALSE(m.canRestructure(reg_out));
    EXPECT_FALSE(m.canRestructure(reg_in));
    EXPECT_FALSE(m.pinsFrozen(reg_out));
    EXPECT_FALSE(m.pinsFrozen(reg_in));
  }

  // Net protection on kRegOut does not block restructuring or freeze pins.
  expectCommitOk(m,
                 [&](Editor& e) { e.setObjAttributes(reg_out, kKeepValue); });
  EXPECT_TRUE(m.canRestructure(reg_out));
  EXPECT_TRUE(m.canRestructure(reg_in));
  EXPECT_FALSE(m.pinsFrozen(reg_out));
  EXPECT_FALSE(m.pinsFrozen(reg_in));

  // Locking frozen fanin stamps pinsFrozen across state pairs while keeping
  // canRestructure() true.
  expectCommitOk(m, [&](Editor& e) {
    e.setObjAttributes(reg_out, kEmpty);
    e.setObjAttributes(clk, kFrozen);
    e.lockFrozenNets();
  });
  for (const ObjId obj : all_objs) {
    EXPECT_TRUE(m.pinsFrozen(obj));
    EXPECT_TRUE(m.canRestructure(obj));
  }
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, ModuleDriverCarriesNetProtection)
{
  ModuleBuilder b(name("driver_net_prot"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId data = b.addPi(name("data"), 1);
  const ObjId tri_net = b.addTriNet(1);
  const RegClassId generic_cls = flop(b);
  const RegClassId mapped_cls
      = b.regClasses().intern(RegClass::mapped(LibCellId(0)));
  const ObjId generic_reg = b.addRegisterOut(1, generic_cls);
  b.addRegisterIn(generic_reg, {data, clk});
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
  b.addLoopIn(loop_out, clk);
  b.addPo(name("y0"), generic_qn);
  b.addPo(name("y1"), mapped_qn);
  b.addPo(name("y2"), cell_fan);
  b.addPo(name("y3"), inst_fan);
  b.addPo(name("y4"), buf);
  b.addPo(name("y5"), inv);
  b.addPo(name("y6"), loop_out);
  b.addPo(name("y7"), tri_net);
  absl::StatusOr<Module> built = std::move(b).finish();
  ASSERT_TRUE(built.ok()) << built.status();
  const Module& m = *built;

  EXPECT_TRUE(m.driverCarriesNetProtection(clk));
  EXPECT_TRUE(m.driverCarriesNetProtection(tri_net));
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
}

TEST_F(ObjAttributesTest, EditorDryRunCanTransferFanoutsAndCanSetFanin)
{
  ModuleBuilder b(name("dry_run_transfer_set_fanin"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId pi_b = b.addPi(name("b"), 1);
  const ObjId kept_pi = b.addPi(name("kept_pi"), 1);
  const ObjId frozen_pi = b.addPi(name("frozen_pi"), 1);
  b.addObjAttributes(kept_pi, kKeepValue);
  b.addObjAttributes(frozen_pi, kFrozen);

  const ObjId from_plain = b.add(Op::kNot, 1, {a});
  const ObjId from_unread = b.add(Op::kNot, 1, {pi_b});
  const ObjId from_dt = b.add(Op::kNot, 1, {a});
  const ObjId dt_reader = addDtLut(b, from_dt);
  const ObjId free_reader = b.add(Op::kNot, 1, {from_plain});
  const ObjId kept_reader = b.add(Op::kNot, 1, {kept_pi});
  const ObjId reg_out = b.addRegisterOut(1, flop(b));
  const ObjId reg_in = b.addRegisterIn(reg_out, {a, pi_b});
  b.addObjAttributes(reg_out, kSizeOnly);
  b.addPo(name("y0"), dt_reader);
  b.addPo(name("y1"), free_reader);
  b.addPo(name("y2"), kept_reader);
  b.addPo(name("q"), reg_out);
  const ModId id = addModuleOrFail(design_, std::move(b));
  Module& m = design_.module(id);

  Editor e(m);
  e.lockFrozenNets();
  const ObjId fresh = e.add(Op::kNot, 1, {pi_b});
  ASSERT_TRUE(e.ok());

  EXPECT_FALSE(e.canTransferFanouts(kept_pi, pi_b));
  EXPECT_FALSE(e.canTransferFanouts(from_dt, fresh));
  EXPECT_FALSE(e.canTransferFanouts(from_plain, frozen_pi));
  EXPECT_TRUE(e.ok());

  EXPECT_TRUE(e.canTransferFanouts(from_unread, frozen_pi));
  EXPECT_EQ(e.transferFanouts(from_unread, frozen_pi), 0);
  EXPECT_TRUE(e.canTransferFanouts(from_plain, pi_b));
  EXPECT_EQ(e.transferFanouts(from_plain, pi_b), 1);
  EXPECT_TRUE(e.ok());

  EXPECT_FALSE(e.canSetFanin(dt_reader, 0, pi_b));
  EXPECT_FALSE(e.canSetFanin(reg_in, 0, pi_b));
  EXPECT_FALSE(e.canSetFanin(kept_reader, 0, pi_b));
  EXPECT_FALSE(e.canSetFanin(free_reader, 0, frozen_pi));
  EXPECT_TRUE(e.ok());

  EXPECT_TRUE(e.canSetFanin(free_reader, 0, pi_b));
  EXPECT_TRUE(e.canSetFanin(free_reader, 0, a));
  e.setFanin(free_reader, 0, a);
  EXPECT_TRUE(e.ok());
  EXPECT_EQ(m.fanin(free_reader, 0), a);

  // After a real refusal, all dry-run queries return false.
  e.setFanin(kept_reader, 0, pi_b);
  ASSERT_FALSE(e.ok());
  EXPECT_FALSE(e.canSetFanin(free_reader, 0, pi_b));
  EXPECT_FALSE(e.canTransferFanouts(from_unread, pi_b));
  EXPECT_FALSE(e.canReplace(from_unread, pi_b));
}

TEST_F(ObjAttributesTest, EditorDryRunCanReplaceIncrementalAndBulk)
{
  // 1. kIncremental: fresh takeover vs wiring, and multi-output kFan target.
  {
    const ModId child_id = addTwoOutModule("dry_run_two_out");
    ASSERT_TRUE(child_id.isValid());

    ModuleBuilder b(name("dry_run_replace_inc"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId pi_b = b.addPi(name("b"), 1);
    const ObjId existing = b.add(Op::kNot, 1, {a});
    const ObjId from_dt = b.add(Op::kNot, 1, {a});
    const ObjId dt_reader = addDtLut(b, from_dt);

    const ObjId rep = b.add(Op::kInst, 0, {a}, child_id.value());
    const ObjId rep_y0 = b.add(Op::kFan, 1, {rep}, 0);
    const ObjId rep_fan = b.add(Op::kFan, 1, {rep}, 1);
    b.addObjAttributes(rep_fan, kFrozen);

    const ObjId dup_read = b.add(Op::kInst, 0, {a}, child_id.value());
    const ObjId dup_fan_reader
        = b.add(Op::kNot, 1, {b.add(Op::kFan, 1, {dup_read}, 1)});

    const ObjId dup_unread = b.add(Op::kInst, 0, {a}, child_id.value());
    const ObjId dup_unread_y0 = b.add(Op::kFan, 1, {dup_unread}, 0);
    b.add(Op::kFan, 1, {dup_unread}, 1);

    b.addPo(name("y0"), dt_reader);
    b.addPo(name("y1"), existing);
    b.addPo(name("y2"), rep_y0);
    b.addPo(name("y3"), rep_fan);
    b.addPo(name("y4"), dup_fan_reader);
    b.addPo(name("y5"), dup_unread_y0);
    const ModId id = addModuleOrFail(design_, std::move(b));

    expectCommitOk(design_.module(id), [&](Editor& e) {
      e.lockFrozenNets();
      const ObjId fresh_logic = e.add(Op::kNot, 1, {pi_b});
      const ObjId fresh_wiring = e.add(Op::kSlice, 1, {pi_b}, /*data=*/0);
      ASSERT_TRUE(e.ok());

      EXPECT_FALSE(e.canReplace(from_dt, existing));
      EXPECT_FALSE(e.canReplace(from_dt, fresh_wiring));
      EXPECT_TRUE(e.ok());
      EXPECT_TRUE(e.canReplace(from_dt, fresh_logic));
      e.replace(from_dt, fresh_logic);
      ASSERT_TRUE(e.ok()) << e.status();

      EXPECT_FALSE(e.canReplace(dup_read, rep));
      EXPECT_TRUE(e.ok());
      EXPECT_TRUE(e.canReplace(dup_unread, rep));
      e.replace(dup_unread, rep);
    });
    expectWellFormed(id);
  }

  // 2. kBulk: no takeover, and no frozen_locked target.
  {
    ModuleBuilder b(name("dry_run_replace_bulk"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId pi_b = b.addPi(name("b"), 1);
    const ObjId unread_pi = b.addPi(name("unread_pi"), 1);
    const ObjId frozen_pi = b.addPi(name("frozen_pi"), 1);
    b.addObjAttributes(frozen_pi, kFrozen);
    const ObjId existing = b.add(Op::kNot, 1, {pi_b});
    const ObjId from_dt = b.add(Op::kNot, 1, {a});
    const ObjId dt_reader = addDtLut(b, from_dt);
    const ObjId from_free = b.add(Op::kNot, 1, {a});
    const ObjId from_unread = b.add(Op::kNot, 1, {pi_b});
    b.addPo(name("y0"), dt_reader);
    const ObjId y_free = b.addPo(name("y1"), from_free);
    b.addPo(name("y2"), existing);
    const ModId id = addModuleOrFail(design_, std::move(b));
    Module& m = design_.module(id);

    ObjId fresh_logic;
    expectCommitOk(
        m,
        [&](Editor& e) {
          e.lockFrozenNets();
          fresh_logic = e.add(Op::kNot, 1, {pi_b});
          ASSERT_TRUE(e.ok());
          EXPECT_FALSE(e.canReplace(from_dt, existing));
          EXPECT_FALSE(e.canReplace(from_free, frozen_pi));
          EXPECT_FALSE(e.canReplace(from_unread, frozen_pi));
          EXPECT_FALSE(e.canReplace(unread_pi, frozen_pi));
          EXPECT_FALSE(e.canReplace(from_dt, fresh_logic));
          EXPECT_TRUE(e.ok());
          EXPECT_TRUE(e.canReplace(from_free, fresh_logic));
          e.replace(from_free, fresh_logic);
        },
        EditMode::kBulk);
    EXPECT_EQ(m.fanin(dt_reader, 0), from_dt);
    EXPECT_EQ(m.fanin(y_free, 0), fresh_logic);
    expectWellFormed(id);
  }
}

TEST_F(ObjAttributesTest, IsValidLoopPairAttrsChecksEveryClause)
{
  constexpr ObjAttributes kFrozenKeep
      = ObjAttributes().setFrozen().setKeepValue();
  constexpr ObjAttributes kLockedKeep
      = ObjAttributes().setFrozenLocked().setKeepValue();

  // Valid relays.
  EXPECT_TRUE(isValidLoopPairAttrs(kEmpty, kEmpty, kEmpty));
  EXPECT_TRUE(isValidLoopPairAttrs(kEmpty, kEmpty, kKeepValue));
  EXPECT_TRUE(isValidLoopPairAttrs(kKeepValue, kEmpty, kKeepValue));
  EXPECT_TRUE(isValidLoopPairAttrs(kEmpty, kEmpty, kFrozen));
  EXPECT_TRUE(isValidLoopPairAttrs(kKeepValue, kEmpty, kFrozen));
  EXPECT_TRUE(isValidLoopPairAttrs(kFrozen, kEmpty, kFrozen));
  EXPECT_TRUE(isValidLoopPairAttrs(kFrozenKeep, kEmpty, kFrozen));
  EXPECT_TRUE(isValidLoopPairAttrs(kFrozenLocked, kPinsFrozen, kFrozenLocked));
  EXPECT_TRUE(isValidLoopPairAttrs(kLockedKeep, kPinsFrozen, kFrozenLocked));
  EXPECT_TRUE(isValidLoopPairAttrs(
      kKeepValue, kEmpty, ObjAttributes().setDontTouch().setKeepValue()));

  // Invalid: non-net-protection bits on loop_out.
  EXPECT_FALSE(isValidLoopPairAttrs(kDontTouch, kEmpty, kDontTouch));
  EXPECT_FALSE(isValidLoopPairAttrs(kPinsFrozen, kEmpty, kFrozen));
  EXPECT_FALSE(isValidLoopPairAttrs(
      ObjAttributes().setKeepValue().setPinsFrozen(), kEmpty, kKeepValue));

  // Invalid: frozenLocked mismatch between loop_out and driver.
  EXPECT_FALSE(isValidLoopPairAttrs(kFrozen, kPinsFrozen, kFrozenLocked));
  EXPECT_FALSE(isValidLoopPairAttrs(kEmpty, kPinsFrozen, kFrozenLocked));
  EXPECT_FALSE(isValidLoopPairAttrs(kFrozenLocked, kEmpty, kFrozen));

  // Invalid: loop_out frozen when driver is not frozen.
  EXPECT_FALSE(isValidLoopPairAttrs(kFrozen, kEmpty, kKeepValue));
  EXPECT_FALSE(isValidLoopPairAttrs(kFrozen, kEmpty, kEmpty));

  // Invalid: loop_out keepValue when driver has no net protection.
  EXPECT_FALSE(isValidLoopPairAttrs(kKeepValue, kEmpty, kEmpty));
  EXPECT_FALSE(isValidLoopPairAttrs(kKeepValue, kEmpty, kDontTouch));
  EXPECT_FALSE(isValidLoopPairAttrs(kKeepValue, kEmpty, kPinsFrozen));

  // Invalid: loop_in does not match expected pinsFrozen witness.
  EXPECT_FALSE(isValidLoopPairAttrs(kFrozenLocked, kEmpty, kFrozenLocked));
  EXPECT_FALSE(
      isValidLoopPairAttrs(kFrozenLocked,
                           ObjAttributes().setPinsFrozen().setKeepValue(),
                           kFrozenLocked));
  EXPECT_FALSE(isValidLoopPairAttrs(kFrozen, kPinsFrozen, kFrozen));
  EXPECT_FALSE(isValidLoopPairAttrs(kEmpty, kPinsFrozen, kEmpty));
}

TEST_F(ObjAttributesTest, ModuleMemoryBytesExcludesEmptySooTables)
{
  const Module empty;
  EXPECT_EQ(empty.memoryBytes(), size_t{0});
  EXPECT_EQ(empty.bitRangesMemoryBytes(), size_t{0});

  ModuleBuilder b(name("mem_bytes"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId clk = b.addPi(name("clk"), 1);
  const RegClassId rc = flop(b);
  std::vector<ObjId> nodes;
  nodes.reserve(8);
  for (int i = 0; i < 8; ++i) {
    const ObjId q = b.addRegisterOut(1, rc);
    b.addRegisterIn(q, {a, clk});
    b.setNetName(q, name(absl::StrCat("n", i)));
    b.setInstName(q, name(absl::StrCat("u", i)));
    nodes.push_back(q);
  }
  b.addPo(name("y"), nodes.back());
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);
  const size_t baseline = m.memoryBytes();
  EXPECT_GT(baseline, size_t{0});
  EXPECT_EQ(m.bitRangesMemoryBytes(), size_t{0});

  // Attaching bit ranges before attributes keeps named nodes modifiable and
  // grows only `bit_ranges_`.
  {
    Editor e(m);
    for (int i = 0; i < std::ssize(nodes); ++i) {
      e.setNetName(nodes[i], name(absl::StrCat("n", i)), BitRange(i, i));
    }
    const absl::Status status = e.commit(design_);
    ASSERT_TRUE(status.ok()) << status;
  }
  const size_t after_ranges = m.memoryBytes();
  EXPECT_GT(m.bitRangesMemoryBytes(), size_t{0});
  EXPECT_GT(after_ranges, baseline);

  // Attaching attributes to existing objects grows only `obj_attrs_`.
  {
    Editor e(m);
    for (const ObjId n : nodes) {
      e.setObjAttributes(n, kKeepValue);
    }
    const absl::Status status = e.commit(design_);
    ASSERT_TRUE(status.ok()) << status;
  }
  const size_t after_attrs = m.memoryBytes();
  EXPECT_GT(after_attrs, after_ranges);

  // Attaching source locations to existing objects grows only `obj_locs_`.
  const NameId file = name("mem.sv");
  {
    Editor e(m);
    for (int i = 0; i < std::ssize(nodes); ++i) {
      e.setObjSourceLoc(nodes[i], SourceLoc(file, i + 1));
    }
    const absl::Status status = e.commit(design_);
    ASSERT_TRUE(status.ok()) << status;
  }
  EXPECT_GT(m.memoryBytes(), after_attrs);
}

TEST_F(ObjAttributesTest, EditorReplaceOwnerWithFansAndFrozenLockedTargets)
{
  // Case 1: replacing an owner whose secondary kFan targets an existing
  // frozenLocked() kFan must refuse before mutating earlier fans.
  {
    const ModId child_id = addTwoOutModule("two_out_locked_fan");
    ASSERT_TRUE(child_id.isValid());
    ModuleBuilder b(name("replace_inst_locked_fan"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId inst_from = b.add(Op::kInst, 0, {a}, child_id.value());
    const ObjId y0_from = b.add(Op::kFan, 1, {inst_from}, 0);
    const ObjId y1_from = b.add(Op::kFan, 1, {inst_from}, 1);
    const ObjId inst_locked = b.add(Op::kInst, 0, {a}, child_id.value());
    const ObjId y0_locked = b.add(Op::kFan, 1, {inst_locked}, 0);
    const ObjId y1_locked = b.add(Op::kFan, 1, {inst_locked}, 1);
    b.addObjAttributes(y1_locked, kFrozenLocked);
    const ObjId po_y0 = b.addPo(name("y0_from"), y0_from);
    b.addPo(name("y1_from"), y1_from);
    b.addPo(name("y0_locked"), y0_locked);
    b.addObjAttributes(b.addPo(name("y1_locked"), y1_locked), kPinsFrozen);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectRefused(
        m,
        [&](Editor& e) { e.replace(inst_from, inst_locked); },
        EditMode::kIncremental,
        "frozen net");
    EXPECT_FALSE(m.isDead(inst_from));
    EXPECT_FALSE(m.isDead(y0_from));
    EXPECT_FALSE(m.isDead(y1_from));
    EXPECT_EQ(m.fanin(po_y0, 0), y0_from);
    expectWellFormed(id);
  }

  // Case 2: self-reading `reg_from` (output 0 only read by its own dying
  // `kRegIn`) with a live `kQN` fan succeeds when replacing onto a register
  // whose output 0 is frozenLocked() and has no `kQN` fan yet.
  {
    ModuleBuilder b(name("replace_reg_fans_locked_q"));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 1);
    const RegClassId cls = flop(b);
    const ObjId reg_from = b.addRegisterOut(1, cls);
    const ObjId reg_in_from = b.addRegisterIn(reg_from, {reg_from, clk});
    const ObjId qn_from
        = b.add(Op::kFan, 1, {reg_from}, static_cast<int>(RegOutput::kQN));
    const ObjId reg_locked_q = b.addRegisterOut(1, cls);
    b.addRegisterIn(reg_locked_q, {d, clk});
    b.addObjAttributes(reg_locked_q, kFrozenLocked);
    const ObjId po_qn_from = b.addPo(name("y_qn_from"), qn_from);
    b.addObjAttributes(b.addPo(name("y_q_locked"), reg_locked_q), kPinsFrozen);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectCommitOk(m, [&](Editor& e) { e.replace(reg_from, reg_locked_q); });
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
}

TEST_F(ObjAttributesTest, ReadersOfLockedNetsCannotBeRemovedOrReplaced)
{
  ModuleBuilder b(name("locked_net_readers"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId locked = b.addPi(name("locked"), 1);
  b.addObjAttributes(locked, kFrozenLocked);
  const ObjId unread_reader = b.add(Op::kNot, 1, {locked});
  b.addObjAttributes(unread_reader, kPinsFrozen);
  const ObjId live_reader = b.add(Op::kNot, 1, {locked});
  b.addObjAttributes(live_reader, kPinsFrozen);
  const RegClassId cls = flop(b);
  const ObjId unread_reg = b.addRegisterOut(1, cls);
  const ObjId unread_reg_in = b.addRegisterIn(unread_reg, {locked, clk});
  b.addObjAttributes(unread_reg_in, kPinsFrozen);
  const ObjId locked_reg = b.addRegisterOut(1, cls);
  b.addRegisterIn(locked_reg, {a, clk});
  b.addObjAttributes(locked_reg, kFrozenLocked);
  const ObjId opt_qn
      = b.add(Op::kFan, 1, {locked_reg}, static_cast<int>(RegOutput::kQN));
  b.addObjAttributes(b.addPo(name("y_locked"), locked), kPinsFrozen);
  b.addPo(name("y_reader"), live_reader);
  b.addObjAttributes(b.addPo(name("y_reg"), locked_reg), kPinsFrozen);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  // Removing or replacing a non-kFan reader (including via paired state_in) of
  // a frozenLocked() driver is refused in both incremental and bulk modes.
  for (const ObjId obj : {unread_reader, unread_reg}) {
    expectRefused(
        m,
        [&](Editor& e) { e.remove(obj); },
        EditMode::kIncremental,
        "from frozen net");
  }
  expectRefused(
      m,
      [&](Editor& e) { e.replace(unread_reg, a); },
      EditMode::kIncremental,
      "from frozen net");
  for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
    expectRefused(
        m,
        [&](Editor& e) { e.replace(live_reader, a); },
        mode,
        "from frozen net");
  }
  EXPECT_FALSE(m.isDead(unread_reader));
  EXPECT_FALSE(m.isDead(unread_reg));
  EXPECT_FALSE(m.isDead(unread_reg_in));
  EXPECT_FALSE(m.isDead(live_reader));

  // Removing an unread optional kFan of a frozenLocked() owner is allowed
  // (a kFan is an output handle, not a net reader of its owner).
  expectCommitOk(m, [&](Editor& e) { e.remove(opt_qn); });
  EXPECT_TRUE(m.isDead(opt_qn));
  EXPECT_FALSE(m.isDead(locked_reg));
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest,
       EditorSweepPreservesFrozenLockedReadersWithoutPinsFrozen)
{
  ModuleBuilder b(name("sweep_frozen_locked_defense"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId locked = b.addPi(name("locked"), 1);
  const RegClassId cls = flop(b);
  // Unread non-kFan readers without pinsFrozen() witnesses: sweep() must keep
  // them (and paired state outputs), as remove() would refuse them.
  const ObjId unread_reader = b.add(Op::kNot, 1, {locked});
  const ObjId unread_reg = b.addRegisterOut(1, cls);
  const ObjId unread_reg_in = b.addRegisterIn(unread_reg, {locked, clk});
  const ObjId unread_loop_out = b.addLoopOut(1);
  const ObjId unread_loop_in = b.addLoopIn(unread_loop_out, locked);
  // Unread optional kFans of a frozenLocked() generic register must still be
  // swept alongside ordinary unread logic.
  const ObjId locked_reg = b.addRegisterOut(1, cls);
  b.addRegisterIn(locked_reg, {a, clk});
  const ObjId opt_qn
      = b.add(Op::kFan, 1, {locked_reg}, static_cast<int>(RegOutput::kQN));
  const ObjId opt_scan_out
      = b.add(Op::kFan, 1, {locked_reg}, static_cast<int>(RegOutput::kScanOut));
  const ObjId plain_dead = b.add(Op::kNot, 1, {a});
  b.addPo(name("y_locked"), locked);
  b.addPo(name("y_reg"), locked_reg);

  absl::StatusOr<Module> built = std::move(b).finish();
  ASSERT_TRUE(built.ok()) << built.status();
  Module m = std::move(*built);
  Design unchecked;
  {
    Editor e(m);
    // Stamp frozen_locked directly after finish() so readers remain without
    // pins_frozen (ModuleBuilder::finish() otherwise stamps them).
    e.setObjAttributes(locked, kFrozenLocked);
    e.setObjAttributes(locked_reg, kFrozenLocked);
    ASSERT_FALSE(m.objAttributes(unread_reader).pinsFrozen());
    EXPECT_EQ(e.sweep(), 3);
    const absl::Status commit_status = e.commit(unchecked);
    ASSERT_TRUE(commit_status.ok()) << commit_status;
  }
  EXPECT_TRUE(m.isDead(opt_qn));
  EXPECT_TRUE(m.isDead(opt_scan_out));
  EXPECT_TRUE(m.isDead(plain_dead));
  EXPECT_FALSE(m.isDead(unread_reader));
  EXPECT_FALSE(m.isDead(unread_reg));
  EXPECT_FALSE(m.isDead(unread_reg_in));
  EXPECT_FALSE(m.isDead(unread_loop_out));
  EXPECT_FALSE(m.isDead(unread_loop_in));
  EXPECT_FALSE(m.isDead(locked_reg));
}

TEST_F(ObjAttributesTest, EditorRemoveTriDriveRespectsFrozenLockedTarget)
{
  const std::array<std::pair<ObjAttributes, std::string_view>, 3> specs = {
      std::pair<ObjAttributes, std::string_view>{kFrozenLocked, "io_locked"},
      std::pair<ObjAttributes, std::string_view>{kFrozen, "io_frozen"},
      std::pair<ObjAttributes, std::string_view>{kKeepValue, "io_keep"},
  };
  ModuleBuilder b(name("tri_drive_remove_locked"));
  const ObjId en = b.addPi(name("en"), 1);
  const ObjId d = b.addPi(name("d"), 1);
  std::array<ObjId, 3> drives;
  for (size_t i = 0; i < specs.size(); ++i) {
    const ObjId tri = b.addTriNet(1);
    b.addObjAttributes(tri, specs[i].first);
    drives[i] = b.addTriDrive(tri, en, d);
    b.addTriPort(name(specs[i].second), tri, TriPortDir::kInout);
  }
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  // Removing a kTriDrive from a frozen_locked kTriNet is refused (symmetric
  // with addTriDrive()); unlocked frozen and keep_value kTriNets allow it.
  expectRefused(
      m,
      [&](Editor& e) { e.remove(drives[0]); },
      EditMode::kIncremental,
      "from frozen net");
  expectCommitOk(m, [&](Editor& e) {
    e.remove(drives[1]);
    e.remove(drives[2]);
  });
  EXPECT_FALSE(m.isDead(drives[0]));
  EXPECT_TRUE(m.isDead(drives[1]));
  EXPECT_TRUE(m.isDead(drives[2]));
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, TakeoverRejectsConstUndrivenLoopOutAndTriNet)
{
  ModuleBuilder child_b(name("tri_takeover_child"));
  child_b.addTriPort(name("io"), child_b.addTriNet(1), TriPortDir::kInout);
  const ModId child_id = addModuleOrFail(design_, std::move(child_b));
  ASSERT_TRUE(child_id.isValid());

  ModuleBuilder b(name("takeover_rejections"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId from = b.add(Op::kNot, 1, {a});
  const ObjId dt_reader = addDtLut(b, from);
  const ObjId u = b.add(Op::kInst, 0, {}, child_id.value());
  b.addPo(name("y"), dt_reader);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());

  for (const EditMode mode : {EditMode::kIncremental, EditMode::kBulk}) {
    SCOPED_TRACE(mode == EditMode::kBulk ? "bulk" : "incremental");
    for (int kind = 0; kind < 4; ++kind) {
      SCOPED_TRACE(kind);
      Module copy = design_.module(id).clone();
      expectRefused(
          copy,
          [&](Editor& e) {
            ObjId target;
            if (kind == 0) {
              target = e.addConst(1, 0);
            } else if (kind == 1) {
              target = e.add(Op::kUndriven, 1, {});
            } else if (kind == 2) {
              target = e.addLoopOut(1);
              e.addLoopIn(target, a);
            } else {
              target = e.addTriNet(1);
              e.addTriPin(u, 0, target);
            }
            EXPECT_FALSE(e.canReplace(from, target));
            e.replace(from, target);
          },
          mode,
          "moves a reader whose pins are protected",
          /*check_unchanged=*/false);
      EXPECT_FALSE(copy.isDead(from));
      EXPECT_EQ(copy.fanin(dt_reader, 0), from);
    }
  }

  // Fresh single-driver combinational logic still takes over cleanly.
  Module& m = design_.module(id);
  ObjId fresh_not;
  expectCommitOk(m, [&](Editor& e) {
    fresh_not = e.add(Op::kNot, 1, {a});
    EXPECT_TRUE(e.canReplace(from, fresh_not));
    e.replace(from, fresh_not);
  });
  EXPECT_EQ(m.fanin(dt_reader, 0), fresh_not);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest,
       MigrateRegInstNameProtectsInferredInstAndConcurrentWrite)
{
  struct RegReplaceResult
  {
    ModId id;
    ObjId to;
    std::vector<AliasObserver::Alias> aliases;
  };
  const auto run_reg_replace = [&](std::string_view mod_name,
                                   NameId from_net,
                                   NameId from_inst,
                                   NameId to_net,
                                   ObjAttributes to_attrs,
                                   TableMode mode) -> RegReplaceResult {
    ModuleBuilder b(name(mod_name));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 1);
    const RegClassId cls = flop(b);
    const ObjId q_from = b.addRegisterOut(1, cls);
    b.addRegisterIn(q_from, {d, clk});
    if (from_net.isValid()) {
      b.setNetName(q_from, from_net);
    }
    if (from_inst.isValid()) {
      b.setInstName(q_from, from_inst);
    }
    const ObjId q_to = b.addRegisterOut(1, cls);
    b.addRegisterIn(q_to, {d, clk});
    if (to_net.isValid()) {
      b.setNetName(q_to, to_net);
    }
    if (to_attrs.any()) {
      b.addObjAttributes(q_to, to_attrs);
    }
    b.addPo(name("y0"), q_from);
    b.addPo(name("y1"), q_to);
    const ModId id = addModuleOrFail(design_, std::move(b));
    EXPECT_TRUE(id.isValid());
    if (!id.isValid()) {
      return {};
    }
    Module& m = design_.module(id);
    AliasObserver obs;
    if (mode == TableMode::kConcurrentWrite) {
      const Design::ConcurrentWriteScope cw(design_);
      EXPECT_TRUE(design_.names().isConcurrentWrite());
      Editor e(design_, m, EditMode::kIncremental, &obs);
      e.replace(q_from, q_to);
      EXPECT_TRUE(e.ok()) << e.status();
    } else {
      Editor e(design_, m, EditMode::kIncremental, &obs);
      e.replace(q_from, q_to);
      const absl::Status commit_status = e.commit(design_);
      EXPECT_TRUE(commit_status.ok()) << commit_status;
    }
    expectWellFormed(id);
    return RegReplaceResult{.id = id, .to = q_to, .aliases = obs.aliases()};
  };

  // 1. Replacing a register carrying an explicit instName onto a protected
  //    kRegOut with an inferred instance name (valid netName, no instName)
  //    must not overwrite the inferred instance name.
  for (const ObjAttributes lock : {kDontTouch, kSizeOnly, kConstraint}) {
    SCOPED_TRACE(lock.checksum());
    const RegReplaceResult res
        = run_reg_replace(absl::StrCat("reg_inst_prot_", lock.checksum()),
                          name("q_prot"),
                          name("u_from"),
                          name("q_prot"),
                          lock,
                          TableMode::kExclusiveWrite);
    ASSERT_TRUE(res.id.isValid());
    const Module& m = design_.module(res.id);
    EXPECT_FALSE(m.instName(res.to).isValid());
    EXPECT_EQ(m.netName(res.to), name("q_prot"));
    EXPECT_THAT(
        res.aliases,
        ElementsAre(AliasObserver::Alias{
            .survivor = res.to, .dropped = name("u_from"), .kept = NameId()}));
  }

  // 2. An unnamed protected kRegOut has no inferred instance name, so it still
  //    adopts `from`'s explicit instName.
  {
    const RegReplaceResult res = run_reg_replace("reg_inst_unnamed_prot",
                                                 NameId(),
                                                 name("u_anon"),
                                                 NameId(),
                                                 kSizeOnly,
                                                 TableMode::kExclusiveWrite);
    ASSERT_TRUE(res.id.isValid());
    EXPECT_EQ(design_.module(res.id).instName(res.to), name("u_anon"));
    EXPECT_TRUE(res.aliases.empty());
  }

  // 3. When `from`'s explicit instName already matches `to`'s inferred
  //    instance name, no self-drop alias notification is emitted.
  {
    const RegReplaceResult res = run_reg_replace("reg_inst_same_inferred",
                                                 name("q_same_inst"),
                                                 name("q_same_inst_reg"),
                                                 name("q_same_inst"),
                                                 kSizeOnly,
                                                 TableMode::kExclusiveWrite);
    ASSERT_TRUE(res.id.isValid());
    EXPECT_FALSE(design_.module(res.id).instName(res.to).isValid());
    EXPECT_TRUE(res.aliases.empty());
  }

  // 4. The register keeps a derived instance name, so the kept name is invalid,
  //    in every TableMode. NameInterner::find() is not allowed in
  //    kConcurrentWrite.
  {
    ASSERT_TRUE(name("q_cw_dst_reg").isValid());
    const RegReplaceResult res = run_reg_replace("reg_inst_concurrent_write",
                                                 name("q_cw_src"),
                                                 name("u_cw_src"),
                                                 name("q_cw_dst"),
                                                 kEmpty,
                                                 TableMode::kConcurrentWrite);
    ASSERT_TRUE(res.id.isValid());
    const Module& m = design_.module(res.id);
    EXPECT_FALSE(m.instName(res.to).isValid());
    EXPECT_EQ(m.netName(res.to), name("q_cw_dst"));
    EXPECT_THAT(res.aliases,
                ElementsAre(AliasObserver::Alias{.survivor = res.to,
                                                 .dropped = name("u_cw_src"),
                                                 .kept = NameId()},
                            AliasObserver::Alias{.survivor = res.to,
                                                 .dropped = name("q_cw_src"),
                                                 .kept = name("q_cw_dst")}));
  }

  // 5. Under TableMode::kConcurrentWrite, matching an existing NameId against
  //    the derived inferred instance name avoids a spurious self-drop and lets
  //    setInstName() materialize a protected inferred register's exact name.
  {
    const RegReplaceResult res = run_reg_replace("reg_inst_cw_same_inferred",
                                                 name("q_cw_same"),
                                                 name("q_cw_same_reg"),
                                                 name("q_cw_same"),
                                                 kSizeOnly,
                                                 TableMode::kConcurrentWrite);
    ASSERT_TRUE(res.id.isValid());
    EXPECT_TRUE(res.aliases.empty());

    ModuleBuilder b(name("set_inst_cw_materialize"));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 1);
    const RegClassId rc = flop(b);
    const ObjId q_plain = b.addRegisterOut(1, rc);
    b.addRegisterIn(q_plain, {d, clk});
    b.setNetName(q_plain, name("q_cw_mat"));
    b.addObjAttributes(q_plain, kSizeOnly);
    const ObjId q_bit = b.addRegisterOut(1, rc);
    b.addRegisterIn(q_bit, {d, clk});
    b.setNetName(q_bit, name("q_cw_bit"), BitRange(2, 2));
    b.addObjAttributes(q_bit, kDontTouch);
    b.addPo(name("y0"), q_plain);
    b.addPo(name("y1"), q_bit);
    const NameId exact_plain = name("q_cw_mat_reg");
    const NameId exact_bit = name("q_cw_bit_reg[2]");
    const NameId wrong = name("u_cw_wrong");
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);
    {
      const Design::ConcurrentWriteScope cw(design_);
      {
        Editor e(design_, m);
        e.setInstName(q_plain, wrong);
        EXPECT_EQ(e.status().code(), absl::StatusCode::kFailedPrecondition);
      }
      Editor e(design_, m);
      e.setInstName(q_plain, exact_plain);
      e.setInstName(q_bit, exact_bit);
      EXPECT_TRUE(e.ok()) << e.status();
    }
    EXPECT_EQ(m.instName(q_plain), exact_plain);
    EXPECT_EQ(m.instName(q_bit), exact_bit);
    expectWellFormed(id);
  }
}

TEST_F(ObjAttributesTest,
       SetInstNameBitRangeAndOneBitRegInstMaterializationConstraints)
{
  // 1. Editor::setInstName() protects inferred kRegOut instance names while
  //    allowing exact idempotent materialization, and Editor::setNetName()
  //    protects existing BitRanges on netAnchored() nets.
  {
    ModuleBuilder b(name("inst_and_bitrange_locks"));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 4);
    const ObjId q = b.addRegisterOut(1, flop(b));
    b.addRegisterIn(q, {b.add(Op::kSlice, 1, {d}, 0), clk});
    b.setNetName(q, name("q_bus"), BitRange::descending(3, 1));
    b.addObjAttributes(q, kSizeOnly);
    const ObjId anchored = b.add(Op::kBuf, 4, {d});
    b.setNetName(anchored, name("keep_bus"), BitRange::descending(4, 4));
    b.addObjAttributes(anchored, kKeepValue);
    b.addPo(name("y0"), q);
    b.addPo(name("y1"), anchored);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    // The derived instance name of `q` is `q_bus_reg[3]`. Any other name is
    // refused, with or without a Design. Setting exactly this name needs a
    // Design.
    expectRefused(m, [&](Editor& e) { e.setInstName(q, name("u_other")); });
    {
      Editor e(design_, m);
      e.setInstName(q, name("q_bus_reg"));
      EXPECT_FALSE(e.ok());
    }
    {
      Editor e(design_, m);
      e.setInstName(q, name("q_bus_reg[3]"));
      const absl::Status commit_status = e.commit(design_);
      ASSERT_TRUE(commit_status.ok()) << commit_status;
    }
    EXPECT_EQ(m.instName(q), name("q_bus_reg[3]"));

    // Changing or clearing an existing BitRange on a netAnchored() net fails,
    // while setting the same BitRange is a no-op.
    expectRefused(m, [&](Editor& e) {
      e.setNetName(anchored, name("keep_bus"), BitRange::descending(8, 4));
    });
    expectRefused(m,
                  [&](Editor& e) { e.setNetName(anchored, name("keep_bus")); });
    expectCommitOk(m, [&](Editor& e) {
      e.setNetName(anchored, name("keep_bus"), BitRange::descending(4, 4));
    });
    expectWellFormed(id);
  }

  // 2. materializeRegInstName() via setNetName() appends a 1-bit BitRange
  //    index so two piecewise bits ("bus" [0:0] and [1:1]) get distinct
  //    instance names ("bus_reg[0]" and "bus_reg[1]") and stay well-formed.
  {
    ModuleBuilder b(name("one_bit_reg_materialize"));
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 1);
    const RegClassId cls = flop(b);
    const ObjId q0 = b.addRegisterOut(1, cls);
    b.addRegisterIn(q0, {d, clk});
    b.setNetName(q0, name("bus"), BitRange::descending(0, 1));
    const ObjId q1 = b.addRegisterOut(1, cls);
    b.addRegisterIn(q1, {d, clk});
    b.setNetName(q1, name("bus"), BitRange::descending(1, 1));
    b.addPo(name("y0"), q0);
    b.addPo(name("y1"), q1);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    {
      Editor e(design_, m);
      e.setNetName(q0, name("renamed0"));
      e.setNetName(q1, name("renamed1"));
      const absl::Status commit_status = e.commit(design_);
      ASSERT_TRUE(commit_status.ok()) << commit_status;
    }
    EXPECT_EQ(m.instName(q0), name("bus_reg[0]"));
    EXPECT_EQ(m.instName(q1), name("bus_reg[1]"));
    expectWellFormed(id);
  }

  // 3. lockFrozenNets() on a named kLoopOut relaying an unlocked frozen driver
  //    with the same netName stays well-formed.
  {
    ModuleBuilder b(name("lock_named_loop_relay"));
    const ObjId fr = b.addPi(name("fr"), 1);
    b.addObjAttributes(fr, kFrozen);
    const ObjId lo = b.addLoopOut(1);
    b.setNetName(lo, name("fr"));
    b.addLoopIn(lo, fr);
    b.addPo(name("y"), lo);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectCommitOk(m, [&](Editor& e) { EXPECT_GT(e.lockFrozenNets(), 0); });
    EXPECT_TRUE(m.objAttributes(fr).frozenLocked());
    EXPECT_TRUE(m.objAttributes(lo).frozenLocked());
    expectWellFormed(id);
  }
}

// The bit range of an inferred 1-bit register is part of its instance name.
TEST_F(ObjAttributesTest, BitRangeEditsKeepProtectedInferredRegInstNames)
{
  for (const ObjAttributes attrs : {kSizeOnly, kDontTouch, kEmpty}) {
    SCOPED_TRACE(absl::StrCat(
        "size_only ", attrs.sizeOnly(), ", dont_touch ", attrs.dontTouch()));
    ModuleBuilder b;
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 1);
    const ObjId q = b.addRegisterOut(1, flop(b));
    b.addRegisterIn(q, {d, clk});
    b.setNetName(q, name("bus"), BitRange(3, 3));
    b.addObjAttributes(q, attrs);
    b.addPo(name("y"), q);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    // Without a Design, changing or clearing the range on an inferred register
    // cannot materialize its derived instance name and is refused; same
    // identity is a no-op.
    expectRefused(
        m, [&](Editor& e) { e.setNetName(q, name("bus"), BitRange(5, 5)); });
    expectRefused(m, [&](Editor& e) { e.setNetName(q, name("bus")); });
    expectCommitOk(
        m, [&](Editor& e) { e.setNetName(q, name("bus"), BitRange(3, 3)); });
    EXPECT_EQ(m.bitRange(q), BitRange(3, 3));

    // With a Design, changing the range materializes the prior derived instance
    // name first so the flop instance name stays stable even when locked.
    {
      Editor e(design_, m);
      e.setNetName(q, name("bus"), BitRange(5, 5));
      const absl::Status commit_status = e.commit(design_);
      ASSERT_TRUE(commit_status.ok()) << commit_status;
    }
    EXPECT_EQ(m.bitRange(q), BitRange(5, 5));
    EXPECT_EQ(m.instName(q), name("bus_reg[3]"));
  }

  // Adding a first BitRange to an already-named inferred register requires a
  // Design to materialize its prior derived instance name (succeeding even on
  // instance-locked registers once materialized), while named net-anchored nets
  // refuse range changes and unnamed registers take `(name, range)` atomically.
  for (const ObjAttributes attrs :
       {kSizeOnly, kDontTouch, kConstraint, kEmpty}) {
    ModuleBuilder b;
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 4);
    const ObjId d0 = b.add(Op::kSlice, 1, {d}, 0);
    const RegClassId rc = flop(b);
    const ObjId q_inf = b.addRegisterOut(1, rc);
    b.addRegisterIn(q_inf, {d0, clk});
    b.setNetName(q_inf, name("bus"));
    b.addObjAttributes(q_inf, attrs);
    const ObjId q_exp = b.addRegisterOut(1, rc);
    b.addRegisterIn(q_exp, {d0, clk});
    b.setNetName(q_exp, name("bus_exp"));
    b.setInstName(q_exp, name("u_exp"));
    b.addObjAttributes(q_exp, attrs);
    const ObjId q_anon = b.addRegisterOut(1, rc);
    b.addRegisterIn(q_anon, {d0, clk});
    b.addObjAttributes(q_anon, attrs);
    const ObjId q_keep_anon = b.addRegisterOut(1, rc);
    b.addRegisterIn(q_keep_anon, {d0, clk});
    b.addObjAttributes(q_keep_anon, kKeepValue);
    const ObjId anchored = b.add(Op::kBuf, 4, {d});
    b.setNetName(anchored, name("keep_bus"));
    b.addObjAttributes(anchored, kKeepValue);
    b.addPo(name("y0"), q_inf);
    b.addPo(name("y1"), q_exp);
    b.addPo(name("y2"), q_anon);
    b.addPo(name("y3"), anchored);
    b.addPo(name("y4"), q_keep_anon);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);

    expectRefused(m, [&](Editor& e) {
      e.setNetName(q_inf, name("bus"), BitRange(3, 3));
    });
    expectCommitOk(m, [&](Editor& e) { e.setNetName(q_inf, name("bus")); });
    {
      Editor e(design_, m);
      e.setNetName(q_inf, name("bus"), BitRange(3, 3));
      const absl::Status commit_status = e.commit(design_);
      ASSERT_TRUE(commit_status.ok()) << commit_status;
    }
    EXPECT_EQ(m.instName(q_inf), name("bus_reg"));
    expectCommitOk(m, [&](Editor& e) {
      e.setNetName(q_exp, name("bus_exp"), BitRange(3, 3));
    });
    expectRefused(m, [&](Editor& e) {
      e.setNetName(anchored, name("keep_bus"), BitRange(7, 4));
    });
    // Naming an unnamed instance-locked register with a range succeeds
    // atomically in a single call.
    {
      Editor e(m);
      e.setNetName(q_anon, name("anon_bus"), BitRange(3, 3));
      EXPECT_TRUE(e.ok()) << e.status();
      const absl::Status commit_status = e.commit(design_);
      ASSERT_TRUE(commit_status.ok()) << commit_status;
    }
    EXPECT_EQ(m.netName(q_anon), name("anon_bus"));
    EXPECT_EQ(m.bitRange(q_anon), BitRange(3, 3));
    // Renaming without a range drops the old range and materializes instName.
    {
      Editor e(design_, m);
      e.setNetName(q_anon, name("anon_bus2"));
      const absl::Status commit_status = e.commit(design_);
      ASSERT_TRUE(commit_status.ok()) << commit_status;
    }
    EXPECT_FALSE(m.bitRange(q_anon).has_value());
    EXPECT_EQ(m.instName(q_anon), name("anon_bus_reg[3]"));
    // Combined rename + new range replaces both in one call.
    expectCommitOk(m, [&](Editor& e) {
      e.setNetName(q_anon, name("anon_bus3"), BitRange(1, 1));
    });
    EXPECT_EQ(m.netName(q_anon), name("anon_bus3"));
    EXPECT_EQ(m.bitRange(q_anon), BitRange(1, 1));
    // Unnamed net-protected register takes `(name, range)` atomically, then
    // refuses subsequent edits.
    expectCommitOk(m, [&](Editor& e) {
      e.setNetName(q_keep_anon, name("anon_keep"), BitRange(1, 1));
    });
    expectRefused(m, [&](Editor& e) {
      e.setNetName(q_keep_anon, name("anon_keep"), BitRange(2, 2));
    });
  }
}

TEST_F(ObjAttributesTest, ReplaceKeepsProtectedInferredRegInstNames)
{
  // Same-name replace never copies `from`'s range onto an already-named `to`.
  for (const ObjAttributes attrs : {kSizeOnly, kEmpty}) {
    SCOPED_TRACE(absl::StrCat("size_only ", attrs.sizeOnly()));
    ModuleBuilder b;
    const ObjId clk = b.addPi(name("clk"), 1);
    const ObjId d = b.addPi(name("d"), 1);
    const RegClassId cls = flop(b);
    const ObjId from = b.addRegisterOut(1, cls);
    b.addRegisterIn(from, {d, clk});
    b.setNetName(from, name("bus"), BitRange(3, 3));
    const ObjId to = b.addRegisterOut(1, cls);
    b.addRegisterIn(to, {d, clk});
    b.setNetName(to, name("bus"));
    b.addObjAttributes(to, attrs);
    b.addPo(name("y0"), from);
    b.addPo(name("y1"), to);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);
    expectCommitOk(m, [&](Editor& e) { e.replace(from, to); });
    EXPECT_FALSE(m.bitRange(to).has_value());
  }
}

TEST_F(ObjAttributesTest, BulkReadersMovableResolvesPendingRedirects)
{
  ModuleBuilder b(name("bulk_readers_movable_resolve"));
  const ObjId x = b.addPi(name("x"), 1);
  const ObjId kept = b.addPi(name("kept"), 1);
  b.addObjAttributes(kept, kKeepValue);
  const ObjId dt_src = b.add(Op::kNot, 1, {x});
  const ObjId dt = addDtLut(b, dt_src);
  const ObjId a = b.add(Op::kNot, 1, {x});
  const ObjId c = b.add(Op::kNot, 1, {x});
  const ObjId reader_a = b.add(Op::kNot, 1, {a});
  b.addPo(name("y0"), reader_a);
  b.addPo(name("y1"), c);
  b.addPo(name("y2"), dt);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  Editor e(m, EditMode::kBulk);
  EXPECT_TRUE(e.readersMovable(a));
  EXPECT_TRUE(e.readersMovable(c));
  e.replace(a, kept);
  e.replace(c, dt_src);
  ASSERT_TRUE(e.ok()) << e.status();
  EXPECT_FALSE(e.readersMovable(a));
  EXPECT_FALSE(e.canSetFanin(reader_a, 0, x));
  EXPECT_FALSE(e.readersMovable(c));
  const absl::Status commit_status = e.commit(design_);
  ASSERT_TRUE(commit_status.ok()) << commit_status;
}

TEST_F(ObjAttributesTest, ReplacedRegKeepsDerivedInstNameOfTarget)
{
  const NameId bus = name("bus");
  const NameId u_bus0 = name("u_bus0");
  const NameId u_bus1 = name("u_bus1");
  const NameId u_bus2 = name("u_bus2");
  const NameId wide = name("wide");
  const NameId u_w2 = name("u_w2");

  ModuleBuilder b(name("migrate_reg_inst_range_width"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId d1 = b.addPi(name("d1"), 1);
  const ObjId d2 = b.addPi(name("d2"), 2);
  const ObjId d4 = b.addPi(name("d4"), 4);
  const RegClassId cls = flop(b);
  auto add_reg = [&](ObjId d, int w, NameId net, std::optional<BitRange> r) {
    const ObjId q = b.addRegisterOut(w, cls);
    b.addRegisterIn(q, {d, clk});
    b.setNetName(q, net, r);
    return q;
  };

  // Distinct 1-bit ranges: must not overwrite q1's inferred bus_reg[1].
  const ObjId q0 = add_reg(d1, 1, bus, BitRange(0, 0));
  b.setInstName(q0, u_bus0);
  const ObjId q1 = add_reg(d1, 1, bus, BitRange(1, 1));
  // Anchored scalar target where [0:0] cannot be copied: must not overwrite.
  const ObjId q2 = add_reg(d1, 1, bus, BitRange(0, 0));
  b.setInstName(q2, u_bus1);
  const ObjId q_keep = add_reg(d1, 1, bus, std::nullopt);
  b.addObjAttributes(q_keep, kKeepValue);
  // Matching 1-bit range: keeps q4's derived name and drops u_bus2.
  const ObjId q3 = add_reg(d1, 1, bus, BitRange(2, 2));
  b.setInstName(q3, u_bus2);
  const ObjId q4 = add_reg(d1, 1, bus, BitRange(2, 2));
  // Mismatched widths: must not overwrite.
  const ObjId qw2 = add_reg(d2, 2, wide, std::nullopt);
  b.setInstName(qw2, u_w2);
  const ObjId qw4 = add_reg(d4, 4, wide, std::nullopt);
  b.addPo(name("y1"), q1);
  b.addPo(name("yk"), q_keep);
  b.addPo(name("y4"), q4);
  b.addPo(name("yw"), qw4);

  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);
  AliasObserver obs;
  {
    Editor e(design_, m, EditMode::kIncremental, &obs);
    e.replace(q0, q1);
    e.replace(q2, q_keep);
    e.replace(q3, q4);
    e.migrateNetMetadata(qw2, qw4);
    const absl::Status commit_status = e.commit(design_);
    ASSERT_TRUE(commit_status.ok()) << commit_status;
  }
  EXPECT_FALSE(m.instName(q1).isValid());
  EXPECT_EQ(m.bitRange(q1), BitRange(1, 1));
  EXPECT_FALSE(m.instName(q_keep).isValid());
  EXPECT_FALSE(m.bitRange(q_keep).has_value());
  EXPECT_FALSE(m.instName(q4).isValid());  // keeps its derived name
  EXPECT_FALSE(m.instName(qw4).isValid());
  EXPECT_THAT(obs.aliases(),
              ElementsAre(AliasObserver::Alias{q1, u_bus0, NameId()},
                          AliasObserver::Alias{q_keep, u_bus1, NameId()},
                          AliasObserver::Alias{q4, u_bus2, NameId()},
                          AliasObserver::Alias{qw4, u_w2, NameId()}));
}

TEST_F(ObjAttributesTest, BulkDontTouchPinsFollowLoopPairsAndAttributes)
{
  ModuleBuilder b(name("bulk_dt_follow"));
  const ObjId a = b.addPi(name("a"), 1);
  const ObjId existing = b.add(Op::kNot, 1, {a});
  const ObjId src1 = b.add(Op::kNot, 1, {a});
  const ObjId src2 = b.add(Op::kNot, 1, {a});
  const ObjId lo = b.addLoopOut(1);
  b.addLoopIn(lo, src2);
  const ObjId dt1 = addDtLut(b, src1);
  const ObjId dt2 = addDtLut(b, lo);
  const ObjId other_lut = b.add(Op::kLut, 1, {a}, invLut().rawIndex());
  b.addPo(name("y"), existing);
  b.addPo(name("y1"), dt1);
  b.addPo(name("y2"), dt2);
  b.addPo(name("yo"), other_lut);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  expectCommitOk(
      m,
      [&](Editor& e) {
        // The pin of dt2 is on the net of src2, before and after its loop pair
        // is dissolved.
        EXPECT_FALSE(e.canReplace(src2, existing));
        e.dissolveLoopPair(lo);
        EXPECT_FALSE(e.canReplace(src2, existing));

        // Only a change of dont_touch matters.
        EXPECT_FALSE(e.canReplace(src1, existing));
        e.setObjAttributes(other_lut, kSizeOnly);
        e.setObjAttributes(dt1, ObjAttributes(kDontTouch).setSizeOnly());
        EXPECT_FALSE(e.canReplace(src1, existing));
        e.setObjAttributes(dt1, kSizeOnly);
        EXPECT_TRUE(e.canReplace(src1, existing));
        e.setObjAttributes(dt1, kDontTouch);
        EXPECT_FALSE(e.canReplace(src1, existing));
      },
      EditMode::kBulk);
  EXPECT_EQ(m.fanin(dt2, 0), src2);
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest, LockFrozenNetsHandlesLoopChainAndCycleWithoutFanouts)
{
  constexpr int kHops = 128;
  ModuleBuilder b(name("lock_loop_chain_no_fanouts"));
  const ObjId fr = b.addPi(name("fr"), 1);
  b.addObjAttributes(fr, kFrozen);
  std::vector<ObjId> loop_outs;
  std::vector<ObjId> loop_ins;
  loop_outs.reserve(kHops);
  loop_ins.reserve(kHops);
  ObjId cur = fr;
  for (int i = 0; i < kHops; ++i) {
    const ObjId lo = b.addLoopOut(1);
    const ObjId li = b.addLoopIn(lo, cur);
    loop_outs.push_back(lo);
    loop_ins.push_back(li);
    cur = lo;
  }
  const ObjId y = b.addPo(name("y"), cur);
  const ObjId c1 = b.addLoopOut(1);
  const ObjId c2 = b.addLoopOut(1);
  b.addLoopIn(c1, c2);
  b.addLoopIn(c2, c1);
  b.addPo(name("yc"), c1);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  expectCommitOk(
      m,
      [&](Editor& e) { EXPECT_EQ(e.lockFrozenNets(), kHops + 1); },
      EditMode::kBulk);
  for (int i = 0; i < kHops; ++i) {
    EXPECT_TRUE(m.objAttributes(loop_outs[i]).frozenLocked());
    EXPECT_TRUE(m.objAttributes(loop_ins[i]).pinsFrozen());
  }
  EXPECT_TRUE(m.objAttributes(y).pinsFrozen());
  EXPECT_FALSE(m.objAttributes(c1).frozenLocked());
  EXPECT_FALSE(m.objAttributes(c2).frozenLocked());
  expectWellFormed(id);
}

TEST_F(ObjAttributesTest,
       CompactReturnsIdentityWhenUnorderedStaleAndFreesEmptyBitRanges)
{
  class RemapObserver final : public ModuleEditObserver
  {
   public:
    void onRemap(const IdRemap&) override { ++count_; }
    int count() const { return count_; }

   private:
    int count_ = 0;
  };
  {
    ModuleBuilder b(name("stale_unordered_identity"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId g1 = b.add(Op::kNot, 1, {a});
    const ObjId g2 = b.add(Op::kNot, 1, {g1});
    b.addPo(name("y"), g2);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);
    RemapObserver obs;
    Editor e(design_, m, EditMode::kIncremental, &obs);
    e.setFanin(g1, 0, g2);
    EXPECT_FALSE(m.isOrdered());
    e.setFanin(g1, 0, a);
    EXPECT_FALSE(m.isOrdered());
    EXPECT_TRUE(e.compact().isIdentity());
    EXPECT_EQ(obs.count(), 0);
    EXPECT_TRUE(m.isOrdered());
    const absl::Status commit_status = e.commit(design_);
    ASSERT_TRUE(commit_status.ok()) << commit_status;
  }
  {
    ModuleBuilder b(name("compact_empty_bit_ranges"));
    const ObjId a = b.addPi(name("a"), 1);
    std::vector<ObjId> dead;
    for (int i = 0; i < 8; ++i) {
      const ObjId g = b.add(Op::kNot, 1, {a});
      b.setNetName(g, name(absl::StrCat("n", i)), BitRange(0, 0));
      dead.push_back(g);
    }
    b.addPo(name("y"), a);
    const ModId id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);
    ASSERT_GT(m.bitRangesMemoryBytes(), 0U);
    expectCommitOk(m, [&](Editor& e) {
      for (const ObjId g : dead) {
        e.remove(g);
      }
      e.compact();
    });
    EXPECT_EQ(m.bitRangesMemoryBytes(), 0U);
  }
}

TEST_F(ObjAttributesTest, SetDataOnTriNetRespectsNetProtection)
{
  int idx = 0;
  auto build = [&](ObjAttributes attrs) {
    ModuleBuilder b(name(absl::StrCat("tri_set_data_", idx++)));
    const ObjId tn = b.addTriNet(1, TriNetKind::kTri);
    b.addTriPort(name("io"), tn, TriPortDir::kInout);
    if (attrs.any()) {
      b.addObjAttributes(tn, attrs);
    }
    b.addPo(name("y"), tn);
    const ModId id = addModuleOrFail(design_, std::move(b));
    return std::pair{id, tn};
  };

  {
    const auto [id, tn] = build(kEmpty);
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);
    expectCommitOk(m, [&](Editor& e) {
      e.setData(tn, static_cast<uint32_t>(TriNetKind::kWor));
    });
    EXPECT_EQ(m.triNetKind(tn), TriNetKind::kWor);
  }
  for (const ObjAttributes attrs : {kKeepValue, kFrozen, kFrozenLocked}) {
    const auto [id, tn] = build(attrs);
    ASSERT_TRUE(id.isValid());
    Module& m = design_.module(id);
    const int64_t rev = m.revision();
    expectRefused(m, [&](Editor& e) {
      e.setData(tn, static_cast<uint32_t>(TriNetKind::kWor));
    });
    expectRefused(m, [&](Editor& e) {
      e.setData(tn, static_cast<uint32_t>(TriNetKind::kTri));
    });
    EXPECT_EQ(m.triNetKind(tn), TriNetKind::kTri);
    EXPECT_EQ(m.revision(), rev);
  }
}

}  // namespace
}  // namespace syn::test

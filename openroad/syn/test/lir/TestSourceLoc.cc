// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Source locations (SourceLoc, Module.h): the value type, module-level and
// sparse per-object storage, and Editor and ModuleBuilder handling
// (placeholders, replace, remove, sweep, compact, rebuilds).

#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::checkWellFormed;
using ::syn::lir::Design;
using ::syn::lir::Editor;
using ::syn::lir::IdRemap;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::NameInterner;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::SourceLoc;

class SourceLocTest : public ::testing::Test
{
 protected:
  NameId name(std::string_view s) { return design_.names().intern(s); }

  SourceLoc loc(std::string_view file, int line)
  {
    return SourceLoc(name(file), line);
  }

  void expectWellFormed(ModId id)
  {
    const absl::Status s = checkWellFormed(design_, design_.module(id));
    EXPECT_TRUE(s.ok()) << s;
  }

  static RegClassId flop(ModuleBuilder& b)
  {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
};

TEST_F(SourceLocTest, ValueTypeCanonicalizesInvalidFileAndChecksums)
{
  const SourceLoc empty;
  EXPECT_FALSE(empty.isValid());
  EXPECT_EQ(empty.file(), NameId());
  EXPECT_EQ(empty.line(), 0);

  // Invalid file id forces line = 0 so every invalid SourceLoc is equal.
  const SourceLoc bad_file(NameId(), 99);
  EXPECT_FALSE(bad_file.isValid());
  EXPECT_EQ(bad_file.line(), 0);
  EXPECT_EQ(bad_file, empty);

  const SourceLoc valid = loc("rtl/fox_alu.sv", 42);
  EXPECT_TRUE(valid.isValid());
  EXPECT_EQ(design_.names().name(valid.file()), "rtl/fox_alu.sv");
  EXPECT_EQ(valid.line(), 42);
  EXPECT_NE(valid, empty);

  // Checksum is canonical across NameInterners and distinguishes line 0 from
  // invalid.
  NameInterner names_a;
  NameInterner names_b;
  names_a.setMode(lir::TableMode::kExclusiveWrite);
  names_b.setMode(lir::TableMode::kExclusiveWrite);
  names_b.intern("extra_file.sv");

  const NameId f1_a = names_a.intern("rtl/alu.sv");
  const NameId f1_b = names_b.intern("rtl/alu.sv");
  const NameId f2_a = names_a.intern("rtl/other.sv");
  ASSERT_NE(f1_a, f1_b);

  EXPECT_EQ(SourceLoc().checksum(names_a), uint64_t{0});
  const SourceLoc line0_a(f1_a, 0);
  const SourceLoc line0_b(f1_b, 0);
  EXPECT_NE(line0_a.checksum(names_a), uint64_t{0});
  EXPECT_EQ(line0_a.checksum(names_a), line0_b.checksum(names_b));
  EXPECT_EQ(SourceLoc(f1_a, 42).checksum(names_a),
            SourceLoc(f1_b, 42).checksum(names_b));
  EXPECT_NE(line0_a.checksum(names_a), SourceLoc(f1_a, 1).checksum(names_a));
  EXPECT_NE(line0_a.checksum(names_a), SourceLoc(f2_a, 0).checksum(names_a));
}

TEST_F(SourceLocTest, BuilderSetsModuleObjectAndPlaceholderLocations)
{
  const SourceLoc mod_loc = loc("rtl/alu.sv", 10);
  const SourceLoc reg_loc = loc("rtl/alu.sv", 25);
  const SourceLoc ph_loc = loc("rtl/alu.sv", 30);

  ModuleBuilder b(name("alu"));
  b.setModuleSourceLoc(mod_loc);
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 8);
  const ObjId q = b.addRegisterOut(8, flop(b));
  b.setObjSourceLoc(q, reg_loc);

  const ObjId ph = b.addPlaceholder(8);
  b.setObjSourceLoc(ph, ph_loc);
  const ObjId inv = b.add(Op::kNot, 8, {a});
  b.drivePlaceholder(ph, inv);
  b.addRegisterIn(q, {ph, clk});
  b.addPo(name("o"), q);

  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  const Module& m = design_.module(id);

  EXPECT_EQ(m.sourceLoc(), mod_loc);
  EXPECT_TRUE(m.hasObjSourceLocs());
  EXPECT_EQ(m.numObjSourceLocs(), 2);
  EXPECT_EQ(m.objSourceLoc(q), reg_loc);
  EXPECT_EQ(m.objSourceLoc(inv), ph_loc);
  EXPECT_FALSE(m.objSourceLoc(a).isValid());
  EXPECT_TRUE(m.record(q).flags.has_loc);
  EXPECT_TRUE(m.record(inv).flags.has_loc);
  EXPECT_FALSE(m.record(a).flags.has_loc);
  expectWellFormed(id);
}

TEST_F(SourceLocTest, EditorSetsReplacesRemovesSweepsAndCompacts)
{
  const SourceLoc loc1 = loc("rtl/m.sv", 11);
  const SourceLoc loc2 = loc("rtl/m.sv", 22);
  const SourceLoc loc3 = loc("rtl/m.sv", 33);

  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId x = b.add(Op::kNot, 4, {a});
  const ObjId dead = b.add(Op::kNot, 4, {a});
  b.setObjSourceLoc(x, loc1);
  b.setObjSourceLoc(dead, loc2);
  b.addPo(name("o"), b.add(Op::kNot, 4, {x}));
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);

  Editor e(m);
  const ObjId repl = e.add(Op::kAnd, 4, {a, a});
  e.replace(x, repl);
  EXPECT_EQ(m.objSourceLoc(repl), loc1);

  EXPECT_EQ(e.sweep(), 1);
  EXPECT_TRUE(m.isDead(dead));
  EXPECT_EQ(m.objSourceLoc(dead), loc2);
  EXPECT_EQ(m.objSourceLoc(x), loc1);
  EXPECT_EQ(m.numObjSourceLocs(), 3);

  e.setModuleSourceLoc(loc3);
  const IdRemap remap = e.compact();
  ASSERT_TRUE(e.commit(design_).ok());

  const ObjId moved_repl = remap(repl);
  ASSERT_TRUE(moved_repl.isValid());
  EXPECT_EQ(m.sourceLoc(), loc3);
  EXPECT_EQ(m.objSourceLoc(moved_repl), loc1);
  EXPECT_EQ(m.numObjSourceLocs(), 1);
  expectWellFormed(id);
}

TEST_F(SourceLocTest, RebuildAndCopyModulePreserveLocations)
{
  const SourceLoc mod_loc = loc("rtl/m.sv", 5);
  const SourceLoc pi_loc = loc("rtl/m.sv", 6);
  const SourceLoc reg_loc = loc("rtl/m.sv", 18);

  ModuleBuilder b(name("m"));
  b.setModuleSourceLoc(mod_loc);
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 4);
  b.setObjSourceLoc(a, pi_loc);
  const ObjId q = b.addRegisterOut(4, flop(b));
  b.setObjSourceLoc(q, reg_loc);
  b.addRegisterIn(q, {a, clk});
  b.addPo(name("o"), q);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());

  const Module& src = design_.module(id);
  ModuleBuilder rebuild(src);
  const ObjId nq = rebuild.copy(q, {});
  rebuild.copy(src.stateIn(q), {rebuild.input(1), rebuild.input(0)});
  rebuild.copy(src.outputs()[0], {nq});
  const absl::StatusOr<IdRemap> remap = std::move(rebuild).install(design_, id);
  ASSERT_TRUE(remap.ok()) << remap.status();

  const Module& m = design_.module(id);
  EXPECT_EQ(m.sourceLoc(), mod_loc);
  EXPECT_EQ(m.objSourceLoc(m.inputs()[1]), pi_loc);
  EXPECT_EQ(m.objSourceLoc((*remap)(q)), reg_loc);

  const absl::StatusOr<ModId> copy_id = design_.copyModule(id, name("m_copy"));
  ASSERT_TRUE(copy_id.ok()) << copy_id.status();
  const Module& copy_m = design_.module(*copy_id);
  EXPECT_EQ(copy_m.sourceLoc(), mod_loc);
  EXPECT_EQ(copy_m.objSourceLoc((*remap)(q)), reg_loc);
  expectWellFormed(*copy_id);
}

TEST_F(SourceLocTest, ManyLocationsRebuildAndCompact)
{
  ModuleBuilder b(name("dense_locs"));
  const ObjId a = b.addPi(name("a"), 1);
  std::vector<ObjId> gates;
  ObjId prev = a;
  for (int i = 0; i < 64; ++i) {
    prev = b.add(Op::kNot, 1, {prev});
    b.setObjSourceLoc(prev, loc("rtl/dense.sv", i + 1));
    gates.push_back(prev);
  }
  b.addPo(name("y"), prev);
  const ModId id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(id.isValid());
  Module& m = design_.module(id);
  ASSERT_EQ(m.numObjSourceLocs(), 64);

  {
    ModuleBuilder rebuild(m);
    ObjId cur = rebuild.input(0);
    std::vector<ObjId> rebuilt_gates;
    for (const ObjId g : gates) {
      cur = rebuild.copy(g, {cur});
      rebuilt_gates.push_back(cur);
    }
    rebuild.copy(m.outputs()[0], {cur});
    const absl::StatusOr<IdRemap> remap
        = std::move(rebuild).install(design_, id);
    ASSERT_TRUE(remap.ok()) << remap.status();
    gates = std::move(rebuilt_gates);
  }
  for (int i = 0; i < 64; ++i) {
    EXPECT_EQ(m.objSourceLoc(gates[i]), loc("rtl/dense.sv", i + 1));
  }

  // Clearing 63 locations and identity compact() leaves only the last entry.
  {
    Editor ed(m);
    for (int i = 0; i < 63; ++i) {
      ed.setObjSourceLoc(gates[i], SourceLoc());
    }
    EXPECT_TRUE(ed.compact().isIdentity());
    ASSERT_TRUE(ed.commit(design_).ok());
  }
  EXPECT_EQ(m.numObjSourceLocs(), 1);
  EXPECT_EQ(m.objSourceLoc(gates.back()), loc("rtl/dense.sv", 64));

  // Non-identity compact() drops dead locations and remaps live ones cleanly.
  ObjId remapped_last;
  {
    Editor ed(m);
    ed.setObjSourceLoc(gates[0], loc("rtl/dead.sv", 99));
    ed.setFanin(gates[1], 0, m.inputs()[0]);
    EXPECT_EQ(ed.sweep(), 1);
    const IdRemap remap = ed.compact();
    EXPECT_FALSE(remap.isIdentity());
    remapped_last = remap(gates.back());
    ASSERT_TRUE(ed.commit(design_).ok());
  }
  ASSERT_TRUE(remapped_last.isValid());
  EXPECT_NE(remapped_last, gates.back());
  EXPECT_EQ(m.numObjSourceLocs(), 1);
  EXPECT_EQ(m.objSourceLoc(remapped_last), loc("rtl/dense.sv", 64));
  EXPECT_FALSE(m.objSourceLoc(gates.back()).isValid());
  expectWellFormed(id);
}

}  // namespace
}  // namespace syn::test

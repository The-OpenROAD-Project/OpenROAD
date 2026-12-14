// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <span>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "helpers/TestLiberty.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/FanoutIndex.h"
#include "syn/lir/Ids.h"
#include "syn/lir/LibCellTable.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"

namespace syn::test {
namespace {

using ::syn::lir::Design;
using ::syn::lir::Editor;
using ::syn::lir::FanoutIndex;
using ::syn::lir::IdRemap;
using ::syn::lir::isStateIn;
using ::syn::lir::isStateOut;
using ::syn::lir::LibCellId;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::RegOutput;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

class FanoutIndexTest : public ::testing::Test
{
 protected:
  NameId port()
  {
    return design_.names().intern(absl::StrCat("port", next_port_++));
  }

  // A plain flip-flop class, interned in the module being built.
  static RegClassId flop(ModuleBuilder& b)
  {
    return b.regClasses().intern(RegClass::generic(
        RegFlags(),
        regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));
  }

  TestLiberty lib_;  // outlives design_, which points to its cells
  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
  int next_port_ = 0;
};

TEST_F(FanoutIndexTest, HandlesEmptyAndZeroFaninModules)
{
  // Empty module (n == 0).
  {
    ModuleBuilder b;
    const ModId mod_id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(mod_id.isValid());
    const Module& m = design_.module(mod_id);
    ASSERT_EQ(m.size(), 0);
    const FanoutIndex index(m);
    EXPECT_TRUE(index.isCurrent());
    EXPECT_EQ(index.numEntries(), 0);
  }

  // Non-empty module whose objects have zero fanins (numEntries() == 0).
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(port(), 8);
    const ObjId k = b.addConst(8, 5);
    const ModId mod_id = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(mod_id.isValid());
    const Module& m = design_.module(mod_id);
    const FanoutIndex index(m);
    EXPECT_TRUE(index.isCurrent());
    EXPECT_EQ(index.numEntries(), 0);
    EXPECT_THAT(index.fanouts(a), IsEmpty());
    EXPECT_THAT(index.fanouts(k), IsEmpty());
    EXPECT_EQ(index.numFanouts(a), 0);
    EXPECT_EQ(index.numFanouts(k), 0);
  }
}

TEST_F(FanoutIndexTest, ListsReadersInIdOrderOncePerFanin)
{
  ModuleBuilder b;
  const ObjId clk = b.addPi(port(), 1);
  const ObjId a = b.addPi(port(), 8);
  const ObjId q = b.addRegisterOut(8, flop(b));
  const ObjId x = b.add(Op::kXor, 8, {a, a, q});
  const ObjId q_in = b.addRegisterIn(q, {x, clk});
  const ObjId po = b.addPo(port(), x);
  const ObjId k = b.addConst(8, 3);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  const FanoutIndex index(m);
  EXPECT_TRUE(index.isCurrent());
  EXPECT_THAT(index.fanouts(a), ElementsAre(x, x));
  EXPECT_THAT(index.fanouts(x), ElementsAre(q_in, po));
  // The pair links (q <-> q_in) are not fanins, so they are not fanouts.
  EXPECT_THAT(index.fanouts(q), ElementsAre(x));
  EXPECT_THAT(index.fanouts(q_in), IsEmpty());
  EXPECT_THAT(index.fanouts(clk), ElementsAre(q_in));
  EXPECT_THAT(index.fanouts(k), IsEmpty());
  EXPECT_EQ(index.numFanouts(a), 2);
  EXPECT_EQ(index.numEntries(), 6);  // read by x: 3, q_in: 2, po: 1
}

TEST_F(FanoutIndexTest, SkipsDeadObjectsAndGoesStaleAfterAnEdit)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(port(), 8);
  const ObjId n = b.add(Op::kNot, 8, {a});
  const ObjId y = b.add(Op::kBuf, 8, {a});
  b.addPo(port(), y);
  const ModId mod_id = addModuleOrFail(design_, std::move(b));
  ASSERT_TRUE(mod_id.isValid());
  Module& m = design_.module(mod_id);

  Editor e(m);
  e.remove(n);
  const FanoutIndex index(m);
  EXPECT_THAT(index.fanouts(a), ElementsAre(y));
  EXPECT_THAT(index.fanouts(n), IsEmpty());
  e.add(Op::kNot, 8, {a});
  EXPECT_FALSE(index.isCurrent());
}

// Fanins and fanouts are exact inverses: for every live object x and every
// object f, x reads f (as fanins) as many times as x appears among f's
// fanouts, both in a FanoutIndex and in the Editor's FanoutLists.
void expectFanoutsInvertFanins(Editor& e)
{
  const Module& m = e.module();
  const FanoutIndex index(m);
  int64_t fanin_entries = 0;
  for (const ObjId x : m.objects()) {
    if (m.isDead(x)) {
      continue;
    }
    const std::span<const ObjId> fanins = m.fanins(x);
    fanin_entries += std::ssize(fanins);
    for (const ObjId f : fanins) {
      const auto reads = std::count(fanins.begin(), fanins.end(), f);
      const std::span<const ObjId> readers = index.fanouts(f);
      EXPECT_EQ(std::count(readers.begin(), readers.end(), x), reads)
          << "object " << x.value() << " reads " << f.value();
    }
    const std::span<const ObjId> readers = index.fanouts(x);
    for (const ObjId y : readers) {
      const std::span<const ObjId> y_fanins = m.fanins(y);
      EXPECT_EQ(std::count(y_fanins.begin(), y_fanins.end(), x),
                std::count(readers.begin(), readers.end(), y))
          << "object " << y.value() << " is a fanout of " << x.value();
    }
    std::vector<ObjId> listed;
    for (const Editor::Fanout& fanout : e.fanouts(x)) {
      EXPECT_EQ(m.fanin(fanout.object, fanout.index), x);
      listed.push_back(fanout.object);
    }
    std::ranges::sort(listed);
    EXPECT_TRUE(std::ranges::equal(listed, readers))
        << "the Editor's fanouts of object " << x.value()
        << " differ from the index";
  }
  EXPECT_EQ(index.numEntries(), fanin_entries);
}

// Every live state output and its input link to each other, and the output
// has no fanins.
void expectPairsLinked(const Module& m)
{
  for (const ObjId id : m.objects()) {
    if (m.isDead(id)) {
      continue;
    }
    if (isStateOut(m.op(id))) {
      EXPECT_EQ(m.faninCount(id), 0) << id.value();
      ASSERT_TRUE(m.isValid(m.stateIn(id))) << id.value();
      EXPECT_EQ(m.stateOut(m.stateIn(id)), id);
    } else if (isStateIn(m.op(id))) {
      EXPECT_EQ(m.stateIn(m.stateOut(id)), id);
    }
  }
}

// Registers (generic, with a QN kFan, and mapped, with its QN pin), a loop
// pair, an instance with kFans and a Liberty cell with a kFan.
class FanoutInverseTest : public FanoutIndexTest
{
 protected:
  void SetUp() override
  {
    ha_ = design_.cells().intern(lib_.halfAdder());
    dff_ = design_.cells().intern(lib_.dff());

    ModuleBuilder c(design_.names().intern("pair"));
    const ObjId ca = c.addPi(port(), 8);
    const ObjId cb = c.addPi(port(), 8);
    c.addPo(port(), c.add(Op::kNot, 8, {ca}));
    c.addPo(port(), c.add(Op::kXor, 8, {ca, cb}));
    child_ = addModuleOrFail(design_, std::move(c));
    ASSERT_TRUE(child_.isValid());

    ModuleBuilder b;
    clk_ = b.addPi(port(), 1);
    a_ = b.addPi(port(), 8);
    const ObjId x = b.addPi(port(), 1);
    const ObjId y = b.addPi(port(), 1);
    q_ = b.addRegisterOut(8, flop(b));
    const ObjId qn
        = b.add(Op::kFan, 8, {q_}, static_cast<uint32_t>(RegOutput::kQN));
    loop_ = b.addLoopOut(8);
    const ObjId inst = b.add(Op::kInst, 0, {q_, loop_}, child_.value());
    const ObjId out0 = b.add(Op::kFan, 8, {inst}, 0);
    const ObjId out1 = b.add(Op::kFan, 8, {inst}, 1);
    loop_in_ = b.addLoopIn(loop_, out1);
    q_in_ = b.addRegisterIn(q_, {b.add(Op::kXor, 8, {out0, qn}), clk_});
    cell_ = b.add(Op::kCell, 1, {x, y}, ha_.rawIndex());
    const ObjId co = b.add(Op::kFan, 1, {cell_}, 1);
    r_ = b.addRegisterOut(1, b.regClasses().intern(RegClass::mapped(dff_)));
    r_qn_ = b.add(Op::kFan, 1, {r_}, 1);
    b.addRegisterIn(r_, {co, clk_});
    b.addPo(port(), out1);
    b.addPo(port(), cell_);
    b.addPo(port(), r_qn_);
    b.addPo(port(), b.add(Op::kXor, 8, {qn, qn}));
    const ModId top = addModuleOrFail(design_, std::move(b));
    ASSERT_TRUE(top.isValid());
    top_ = &design_.module(top);
  }

  LibCellId ha_;
  LibCellId dff_;
  ModId child_;
  ObjId clk_, a_, q_, q_in_, loop_, loop_in_, cell_, r_, r_qn_;
  Module* top_ = nullptr;
};

TEST_F(FanoutInverseTest, FaninsAndFanoutsAreInverses)
{
  Module& m = *top_;
  EXPECT_EQ(m.cellId(cell_), ha_);
  EXPECT_EQ(m.fanOutput(r_qn_), 1);
  expectPairsLinked(m);
  Editor e(m);
  expectFanoutsInvertFanins(e);
  EXPECT_TRUE(e.fanouts(q_in_).empty());  // the pair link is no fanout
  EXPECT_TRUE(e.fanouts(loop_in_).empty());
}

TEST_F(FanoutInverseTest, PairLinksAndInversesSurviveEdits)
{
  Module& m = *top_;
  Editor e(m);
  // A new register pair replaces q (its QN reader moves to a new kFan),
  // and a new loop pair that nothing reads is swept with its input.
  const ObjId q2 = e.addRegisterOut(8, m.regClassId(q_));
  EXPECT_FALSE(m.stateIn(q2).isValid());
  EXPECT_EQ(m.faninCount(q2), 0);
  const ObjId q2_in = e.addRegisterIn(q2, {a_, clk_});
  EXPECT_EQ(m.stateIn(q2), q2_in);
  EXPECT_EQ(m.stateOut(q2_in), q2);
  const ObjId spare = e.addLoopOut(8);
  const ObjId spare_in = e.addLoopIn(spare, a_);
  EXPECT_EQ(m.stateIn(spare), spare_in);
  expectFanoutsInvertFanins(e);

  e.replace(q_, q2);
  EXPECT_TRUE(m.isDead(q_));
  EXPECT_TRUE(m.isDead(q_in_));
  expectPairsLinked(m);
  expectFanoutsInvertFanins(e);

  // The spare pair, and the old register's data cone.
  EXPECT_GT(e.sweep(), 2);
  EXPECT_TRUE(m.isDead(spare));
  EXPECT_TRUE(m.isDead(spare_in));
  EXPECT_FALSE(m.isDead(loop_in_));
  expectPairsLinked(m);
  expectFanoutsInvertFanins(e);

  const IdRemap remap = e.compact();
  expectPairsLinked(m);
  EXPECT_EQ(m.stateIn(remap(q2)), remap(q2_in));
  EXPECT_EQ(m.stateIn(remap(loop_)), remap(loop_in_));
  EXPECT_TRUE(m.isOrdered());
  expectFanoutsInvertFanins(e);
  EXPECT_TRUE(e.commit(design_).ok()) << e.commit(design_);
}

}  // namespace
}  // namespace syn::test

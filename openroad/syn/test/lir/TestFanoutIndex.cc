// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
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

  Module* addMod(ModuleBuilder&& b)
  {
    const ModId id = addModuleOrFail(design_, std::move(b));
    return id.isValid() ? &design_.module(id) : nullptr;
  }

  static RegClassId flop(ModuleBuilder& b)
  {
    return b.regClasses().intern(
        RegClass::generic(RegFlags(),
                          uint32_t{regPinBit(RegPinType::kData)}
                              | uint32_t{regPinBit(RegPinType::kClock)}));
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
    Module* m = addMod(ModuleBuilder());
    ASSERT_NE(m, nullptr);
    ASSERT_EQ(m->size(), 0u);
    const FanoutIndex index(*m);
    EXPECT_TRUE(index.isCurrent());
    EXPECT_EQ(index.numEntries(), 0);
  }

  // Non-empty module whose objects have zero fanins (numEntries() == 0).
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(port(), 8);
    const ObjId k = b.addConst(8, 5);
    Module* m = addMod(std::move(b));
    ASSERT_NE(m, nullptr);
    const FanoutIndex index(*m);
    EXPECT_TRUE(index.isCurrent());
    EXPECT_EQ(index.numEntries(), 0);
    for (const ObjId id : {a, k}) {
      EXPECT_THAT(index.fanouts(id), IsEmpty());
      EXPECT_EQ(index.numFanouts(id), 0);
    }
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
  Module* m = addMod(std::move(b));
  ASSERT_NE(m, nullptr);

  const FanoutIndex index(*m);
  EXPECT_TRUE(index.isCurrent());
  EXPECT_THAT(index.fanouts(a), ElementsAre(x, x));
  EXPECT_THAT(index.fanouts(x), ElementsAre(q_in, po));
  // Pair links (q <-> q_in) are not fanins, so they are not fanouts.
  EXPECT_THAT(index.fanouts(q), ElementsAre(x));
  EXPECT_THAT(index.fanouts(q_in), IsEmpty());
  EXPECT_THAT(index.fanouts(clk), ElementsAre(q_in));
  EXPECT_THAT(index.fanouts(k), IsEmpty());
  EXPECT_EQ(index.numFanouts(a), 2);
  EXPECT_EQ(index.numEntries(), 6);  // x: 3, q_in: 2, po: 1
}

TEST_F(FanoutIndexTest, SkipsDeadObjectsAndGoesStaleAfterAnEdit)
{
  ModuleBuilder b;
  const ObjId a = b.addPi(port(), 8);
  const ObjId n = b.add(Op::kNot, 8, {a});
  const ObjId y = b.add(Op::kNeg, 8, {a});
  b.addPo(port(), y);
  Module* m = addMod(std::move(b));
  ASSERT_NE(m, nullptr);

  Editor e(*m);
  e.remove(n);
  const FanoutIndex index(*m);
  EXPECT_THAT(index.fanouts(a), ElementsAre(y));
  EXPECT_THAT(index.fanouts(n), IsEmpty());
  e.add(Op::kNot, 8, {a});
  EXPECT_FALSE(index.isCurrent());
}

// Fanins and fanouts are exact inverses in both FanoutIndex and Editor.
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
      const std::ptrdiff_t reads = std::ranges::count(fanins, f);
      EXPECT_EQ(std::ranges::count(index.fanouts(f), x), reads)
          << "object " << x.value() << " reads " << f.value();
    }
    const std::span<const ObjId> readers = index.fanouts(x);
    for (const ObjId y : readers) {
      EXPECT_EQ(std::ranges::count(m.fanins(y), x),
                std::ranges::count(readers, y))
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
    top_ = addMod(std::move(b));
    ASSERT_NE(top_, nullptr);
  }

  LibCellId ha_;
  LibCellId dff_;
  ModId child_;
  ObjId clk_;
  ObjId a_;
  ObjId q_;
  ObjId q_in_;
  ObjId loop_;
  ObjId loop_in_;
  ObjId cell_;
  ObjId r_;
  ObjId r_qn_;
  Module* top_ = nullptr;
};

TEST_F(FanoutInverseTest, FaninsAndFanoutsAreInversesAndSurviveEdits)
{
  Module& m = *top_;
  EXPECT_EQ(m.cellId(cell_), ha_);
  EXPECT_EQ(m.fanOutput(r_qn_), 1);
  expectPairsLinked(m);
  Editor e(m);
  expectFanoutsInvertFanins(e);
  EXPECT_TRUE(e.fanouts(q_in_).empty());
  EXPECT_TRUE(e.fanouts(loop_in_).empty());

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

TEST_F(FanoutIndexTest, HandlesUnorderedLastObjectDeadDupAndInvalid)
{
  ModuleBuilder b(design_.names().intern("fanout_edges"));
  const ObjId p_last = b.addPlaceholder(4);
  const ObjId dup_reader = b.add(Op::kAnd, 4, {p_last, p_last});
  const ObjId en = b.addPi(port(), 4);
  const ObjId comb = b.add(Op::kOr, 4, {en, dup_reader});
  const ObjId dead_dup = b.add(Op::kXor, 4, {en, en});
  const ObjId po0 = b.addPo(port(), dup_reader);
  const ObjId po1 = b.addPo(port(), comb);
  const ObjId last_pi = b.addPi(port(), 4);  // highest ObjId in module
  b.drivePlaceholder(p_last, last_pi);
  Module* m = addMod(std::move(b));
  ASSERT_NE(m, nullptr);
  ASSERT_EQ(last_pi.value(), m->size() - 1);

  {
    Editor e(*m);
    e.remove(dead_dup);
    ASSERT_TRUE(e.commit(design_).ok());
  }

  const FanoutIndex index(*m);
  EXPECT_TRUE(index.isCurrent());
  EXPECT_THAT(index.fanouts(last_pi), ElementsAre(dup_reader, dup_reader));
  EXPECT_EQ(index.numFanouts(last_pi), 2);
  EXPECT_THAT(index.fanouts(en), ElementsAre(comb));
  EXPECT_THAT(index.fanouts(dup_reader), ElementsAre(comb, po0));
  EXPECT_THAT(index.fanouts(comb), ElementsAre(po1));
  EXPECT_THAT(index.fanouts(dead_dup), IsEmpty());
  EXPECT_EQ(index.numEntries(), 6);  // dup_reader(2) + comb(2) + po0 + po1

  // Metadata-only edit bumps revision and marks the index stale.
  {
    Editor e(*m);
    e.setNetName(dup_reader, design_.names().intern("renamed_dup"));
    ASSERT_TRUE(e.commit(design_).ok());
  }
  EXPECT_FALSE(index.isCurrent());
  const FanoutIndex refreshed(*m);
  EXPECT_TRUE(refreshed.isCurrent());
  EXPECT_EQ(refreshed.numEntries(), 6);

  // Invalid fanin slot in a malformed module is skipped safely.
  Module malformed = m->clone();
  const_cast<ObjId&>(malformed.fanins(dup_reader)[0]) = ObjId();
  const FanoutIndex safe_idx(malformed);
  EXPECT_THAT(safe_idx.fanouts(last_pi), ElementsAre(dup_reader));
  EXPECT_EQ(safe_idx.numEntries(), 5);
}

}  // namespace
}  // namespace syn::test

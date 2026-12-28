// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <array>
#include <cstddef>
#include <cstdint>

#include "gtest/gtest.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Ids.h"
#include "syn/lir/LibCellTable.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"

namespace syn::test {
namespace {

using ::syn::lir::ConstId;
using ::syn::lir::ConstPool;
using ::syn::lir::ConstView;
using ::syn::lir::kNumRegPinTypes;
using ::syn::lir::LibCellId;
using ::syn::lir::LibCellTable;
using ::syn::lir::LogicValue;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegClassPool;
using ::syn::lir::RegFlags;
using ::syn::lir::RegInit;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinMask;
using ::syn::lir::RegPinType;
using ::syn::lir::TableMode;

RegClass asyncResetFlop(RegInit init = {})
{
  return RegClass::generic(
      RegFlags(),
      static_cast<RegPinMask>(uint32_t{regPinBit(RegPinType::kData)}
                              | regPinBit(RegPinType::kClock)
                              | regPinBit(RegPinType::kAsyncReset)),
      init);
}

TEST(RegClassTest, PinIndexMappedAndSameKindIgnoringInit)
{
  const RegClass flop = asyncResetFlop();
  EXPECT_TRUE(flop.isGeneric());
  EXPECT_EQ(flop.numPins(), 3);
  EXPECT_EQ(flop.pinIndex(RegPinType::kData), 0);
  EXPECT_EQ(flop.pinIndex(RegPinType::kClock), 1);
  EXPECT_EQ(flop.pinIndex(RegPinType::kAsyncReset), 2);
  EXPECT_EQ(flop.pinIndex(RegPinType::kEnable), -1);
  EXPECT_FALSE(flop.has(RegPinType::kSyncReset));
  EXPECT_TRUE(flop.init().isNone());

  const RegClass mapped = RegClass::mapped(LibCellId(7));
  EXPECT_TRUE(mapped.isMapped());
  EXPECT_EQ(mapped.cell(), LibCellId(7));
  EXPECT_NE(mapped, RegClass::mapped(LibCellId(8)));

  const RegClass with_init = asyncResetFlop(RegInit::inlineValue(0b01, 0b11));
  EXPECT_NE(flop, with_init);
  EXPECT_TRUE(flop.sameKindIgnoringInit(with_init));
  EXPECT_EQ(flop.withInit(with_init.init()), with_init);
  EXPECT_FALSE(flop.sameKindIgnoringInit(
      flop.withPins(flop.pins() | regPinBit(RegPinType::kEnable))));
}

TEST(RegInitTest, InlinePooledReadOnlyAndExactBoundaries)
{
  ConstPool consts;
  consts.setMode(TableMode::kExclusiveWrite);

  // Narrow inline value, 3-state fromConst, width-0/all-X none.
  const RegInit narrow = RegInit::inlineValue(0b010, 0b011);  // x10
  EXPECT_FALSE(narrow.isNone());
  EXPECT_EQ(narrow.bit(0, consts), LogicValue::kZero);
  EXPECT_EQ(narrow.bit(1, consts), LogicValue::kOne);
  EXPECT_EQ(narrow.bit(2, consts), LogicValue::kX);

  const RegInit from4
      = RegInit::fromConst(ConstView::fromInline(4, 0b0010, 0b1100), consts);
  EXPECT_FALSE(from4.isPooled());
  EXPECT_EQ(from4, RegInit::inlineValue(0b10, 0b11));
  EXPECT_TRUE(
      RegInit::fromConst(ConstView::fromInline(0, 0, 0), consts).isNone());
  EXPECT_TRUE(
      RegInit::fromConst(ConstView::fromInline(8, 0, 0xff), consts).isNone());

  // Exact inline boundary width == 32 (including bit 31 and OOB u >= 32).
  const RegInit init32 = RegInit::fromConst(
      ConstView::fromInline(32, 0x80000001u, 0x20000000u), consts);
  EXPECT_FALSE(init32.isPooled());
  EXPECT_TRUE(init32.isValid());
  EXPECT_EQ(init32.bit(0, consts), LogicValue::kOne);
  EXPECT_EQ(init32.bit(1, consts), LogicValue::kZero);
  EXPECT_EQ(init32.bit(29, consts), LogicValue::kX);
  EXPECT_EQ(init32.bit(30, consts), LogicValue::kZero);
  EXPECT_EQ(init32.bit(31, consts), LogicValue::kOne);
  EXPECT_EQ(init32.bit(32, consts), LogicValue::kX);
  EXPECT_EQ(init32.bit(64, consts), LogicValue::kX);

  // Exact pooled boundary width == 33 (index == width returns kX) & width 40.
  const ConstId k33 = consts.internUint(33, uint64_t{1} << 32u);
  const RegInit init33 = RegInit::fromConst(consts.get(k33), consts);
  EXPECT_TRUE(init33.isPooled());
  EXPECT_EQ(init33.constId(), k33);
  EXPECT_EQ(init33.bit(0, consts), LogicValue::kZero);
  EXPECT_EQ(init33.bit(32, consts), LogicValue::kOne);
  EXPECT_EQ(init33.bit(33, consts), LogicValue::kX);
  EXPECT_EQ(init33.bit(64, consts), LogicValue::kX);

  const ConstId wide = consts.internUint(40, uint64_t{1} << 39u);
  const RegInit pooled = RegInit::fromConst(consts.get(wide), consts);
  EXPECT_TRUE(pooled.isPooled());
  EXPECT_EQ(pooled.constId(), wide);
  EXPECT_EQ(pooled.bit(39, consts), LogicValue::kOne);
  EXPECT_EQ(pooled.bit(0, consts), LogicValue::kZero);

  const ConstId all_x = consts.internFill(40, LogicValue::kX);
  EXPECT_TRUE(RegInit::fromConst(consts.get(all_x), consts).isNone());

  // New wide value in read-only pool yields invalid RegInit and fails intern().
  const size_t before_ro = consts.size();
  consts.setMode(TableMode::kReadOnly);
  EXPECT_TRUE(RegInit::fromConst(consts.get(wide), consts).isValid());
  const std::array<uint64_t, 2> words = {2, 0};
  const RegInit bad = RegInit::fromConst(ConstView(40, words.data()), consts);
  EXPECT_FALSE(bad.isValid());
  EXPECT_EQ(consts.size(), before_ro);
  RegClassPool pool;
  EXPECT_FALSE(pool.intern(asyncResetFlop(bad)).isValid());
  EXPECT_TRUE(pool.empty());
}

TEST(RegClassPoolTest, EqualClassesShareAnIdAndCopyKeepsIds)
{
  RegClassPool pool;
  EXPECT_TRUE(pool.empty());
  const RegClassId flop = pool.intern(asyncResetFlop());
  EXPECT_EQ(pool.intern(asyncResetFlop()), flop);
  EXPECT_EQ(pool.find(asyncResetFlop()), flop);

  const RegClassId with_init
      = pool.intern(asyncResetFlop(RegInit::inlineValue(1, 1)));
  EXPECT_NE(with_init, flop);
  const RegClassId bound = pool.intern(RegClass::mapped(LibCellId(7)));
  EXPECT_NE(bound, flop);
  EXPECT_EQ(pool.get(bound).cell(), LibCellId(7));
  EXPECT_EQ(pool.size(), 3u);
  EXPECT_FALSE(pool.find(RegClass::mapped(LibCellId(8))).isValid());

  const RegClassPool copy = pool;
  EXPECT_EQ(copy.get(flop), asyncResetFlop());
  EXPECT_EQ(copy.find(RegClass::mapped(LibCellId(7))), bound);
  EXPECT_GT(pool.memoryBytes(), 0u);
  EXPECT_EQ(RegClassPool().memoryBytes(), 0u);
}

TEST(RegClassTest, ChecksumsFlagsAndAllPinIndices)
{
  ConstPool consts_a;
  consts_a.setMode(TableMode::kExclusiveWrite);
  ConstPool consts_b;
  consts_b.setMode(TableMode::kExclusiveWrite);
  consts_b.internUint(40, 99);

  const ConstId k40_a = consts_a.internUint(40, 0x123456789aULL);
  const ConstId k40_b = consts_b.internUint(40, 0x123456789aULL);
  ASSERT_NE(k40_a, k40_b);

  EXPECT_EQ(RegInit().checksum(consts_a), uint64_t{0});
  const uint64_t h_in0 = RegInit::inlineValue(0, 1).checksum(consts_a);
  const uint64_t h_in1 = RegInit::inlineValue(1, 1).checksum(consts_a);
  const uint64_t h_in2 = RegInit::inlineValue(0, 2).checksum(consts_a);
  EXPECT_NE(h_in0, uint64_t{0});
  EXPECT_NE(h_in0, h_in1);
  EXPECT_NE(h_in0, h_in2);
  EXPECT_NE(h_in1, h_in2);

  const uint64_t h_pool_a = RegInit::pooled(k40_a).checksum(consts_a);
  EXPECT_NE(h_pool_a, uint64_t{0});
  EXPECT_EQ(h_pool_a, RegInit::pooled(k40_b).checksum(consts_b));
  EXPECT_NE(RegInit::pooled(consts_a.internUint(1, 1)).checksum(consts_a),
            h_in1);

  const LibCellTable empty_cells;
  const RegPinMask base_pins
      = regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock);
  const RegClass plain = RegClass::generic(RegFlags(), base_pins);
  const RegClass latch = RegClass::generic(RegFlags{.latch = true}, base_pins);
  const RegClass sync_over_en
      = RegClass::generic(RegFlags{.sync_over_enable = true}, base_pins);
  const RegClass set_over_rst
      = RegClass::generic(RegFlags{.set_over_reset = true}, base_pins);
  const RegClass with_en = plain.withPins(
      static_cast<RegPinMask>(base_pins | regPinBit(RegPinType::kEnable)));
  const RegClass with_init = plain.withInit(RegInit::inlineValue(1, 1));

  EXPECT_TRUE(latch.isLatch());
  EXPECT_FALSE(plain.isLatch());
  const uint64_t h_plain = plain.checksum(consts_a, empty_cells);
  for (const RegClass& other : {latch, sync_over_en, set_over_rst}) {
    EXPECT_FALSE(plain.sameKindIgnoringInit(other));
    EXPECT_NE(other.checksum(consts_a, empty_cells), h_plain);
  }
  EXPECT_NE(with_en.checksum(consts_a, empty_cells), h_plain);
  EXPECT_NE(with_init.checksum(consts_a, empty_cells), h_plain);
  EXPECT_FALSE(plain.sameKindIgnoringInit(RegClass::mapped(LibCellId(0))));
  EXPECT_FALSE(RegClass::mapped(LibCellId(0))
                   .sameKindIgnoringInit(RegClass::mapped(LibCellId(1))));

  RegClassPool pool;
  EXPECT_EQ(pool.checksum(RegClassId::invalid(), consts_a, empty_cells),
            uint64_t{0});
  EXPECT_EQ(pool.checksum(pool.intern(plain), consts_a, empty_cells), h_plain);

  RegPinMask all_pins = 0;
  for (int i = 0; i < kNumRegPinTypes; ++i) {
    all_pins = static_cast<RegPinMask>(all_pins
                                       | regPinBit(static_cast<RegPinType>(i)));
  }
  const RegClass full = RegClass::generic(RegFlags(), all_pins);
  EXPECT_EQ(full.numPins(), kNumRegPinTypes);
  for (int i = 0; i < kNumRegPinTypes; ++i) {
    EXPECT_EQ(full.pinIndex(static_cast<RegPinType>(i)), i);
  }
}

}  // namespace
}  // namespace syn::test

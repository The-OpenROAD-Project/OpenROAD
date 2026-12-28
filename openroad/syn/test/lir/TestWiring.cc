// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// lir/Wiring.h: the normal form of wiring objects and one-step bit resolution.

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <span>
#include <string>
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
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/WellFormed.h"
#include "syn/lir/Wiring.h"

namespace syn::test {
namespace {

using ::syn::lir::appendSegment;
using ::syn::lir::appendSegmentRange;
using ::syn::lir::BitRef;
using ::syn::lir::checkWellFormed;
using ::syn::lir::Design;
using ::syn::lir::Editor;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::ObjAttributes;
using ::syn::lir::ObjId;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegFlags;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;
using ::syn::lir::resolveWiringBit;
using ::syn::lir::segmentBit;
using ::syn::lir::WireSegment;
using ::syn::lir::WiringIndex;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

WireSegment seg(ObjId src, int lsb, int width, int repeat = 1)
{
  return WireSegment(src, lsb, width, repeat);
}

WireSegment zero(int width)
{
  return WireSegment::zero(width);
}

std::vector<WireSegment> collectSegments(const WiringIndex& w, ObjId id)
{
  std::vector<WireSegment> out;
  w.forEachSegment(id, [&](const WireSegment& s) { out.push_back(s); });
  return out;
}

std::vector<WireSegment> appendAll(std::initializer_list<WireSegment> segs)
{
  std::vector<WireSegment> out;
  for (const WireSegment& s : segs) {
    appendSegment(out, s);
  }
  return out;
}

std::vector<WireSegment> sliceRange(std::span<const WireSegment> segs,
                                    int lsb,
                                    int width)
{
  std::vector<WireSegment> out;
  appendSegmentRange(segs, lsb, width, out);
  return out;
}

class WiringTest : public ::testing::Test
{
 protected:
  NameId name(std::string_view s) { return design_.names().intern(s); }

  NameId port()
  {
    std::string label = "p";
    label.append(std::to_string(next_port_++));
    return name(label);
  }

  Module finishUnchecked(ModuleBuilder&& b,
                         std::initializer_list<ObjId> outputs = {})
  {
    for (const ObjId out : outputs) {
      b.addPo(port(), out);
    }
    absl::StatusOr<Module> m = std::move(b).finish();
    EXPECT_TRUE(m.ok()) << m.status();
    return m.ok() ? *std::move(m) : Module();
  }

  Module finish(ModuleBuilder&& b, std::initializer_list<ObjId> outputs = {})
  {
    Module m = finishUnchecked(std::move(b), outputs);
    if (m.size() != 0) {
      const absl::Status status = checkWellFormed(design_, m);
      EXPECT_TRUE(status.ok()) << status;
    }
    return m;
  }

  Design design_{kCheckWellFormed};
  Design::ExclusiveWriteScope write_{design_};
  int next_port_ = 0;
};

// module m(clk, a[7:0]) -> y = {a[7:4] ^ 4'hF, r}, r <= a[3:0]
TEST_F(WiringTest, PortBitsResolveToTheirDrivers)
{
  ModuleBuilder b(name("m"));
  const ObjId clk = b.addPi(name("clk"), 1);
  const ObjId a = b.addPi(name("a"), 8);
  const RegClass flop
      = RegClass::generic(RegFlags(),
                          uint32_t{regPinBit(RegPinType::kData)}
                              | uint32_t{regPinBit(RegPinType::kClock)});
  const ObjId r = b.addRegisterOut(4, b.regClasses().intern(flop));
  const ObjId lo = b.add(Op::kSlice, 4, {a}, 0);
  const ObjId hi = b.add(Op::kSlice, 4, {a}, 4);
  const ObjId x = b.add(Op::kXor, 4, {hi, b.addConst(4, 0xF)});
  const ObjId y = b.add(Op::kConcat, 8, {r, x});
  b.addRegisterIn(r, {lo, clk});
  const Module m = finish(std::move(b), {y});
  ASSERT_NE(m.size(), 0u);

  const WiringIndex w(m);
  EXPECT_THAT(w.segments(y), ElementsAre(seg(r, 0, 4), seg(x, 0, 4)));
  EXPECT_THAT(w.segments(lo), ElementsAre(seg(a, 0, 4)));
  EXPECT_THAT(w.segments(x), IsEmpty());  // not a wiring object
  EXPECT_EQ(w.resolveBit(y, 2), BitRef(r, 2));
  EXPECT_EQ(w.resolveBit(y, 5), BitRef(x, 1));
  EXPECT_EQ(w.resolveBit(hi, 3), BitRef(a, 7));
  EXPECT_EQ(w.resolveBit(x, 3), BitRef(x, 3));
  EXPECT_THAT(collectSegments(w, x), ElementsAre(seg(x, 0, 4)));
}

TEST_F(WiringTest, ChainsCollapseAndContiguousBitsMerge)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 8);
  const ObjId c = b.addPi(name("c"), 4);
  // s = Slice(Concat(a[5:2], c), 1, 6) = {c[2:0], a[5:3]}
  const ObjId cat = b.add(Op::kConcat, 8, {b.add(Op::kSlice, 4, {a}, 2), c});
  const ObjId s = b.add(Op::kSlice, 6, {cat}, 1);
  // Two adjacent slices of a merge into one segment.
  const ObjId pq
      = b.add(Op::kConcat,
              4,
              {b.add(Op::kSlice, 2, {a}, 0), b.add(Op::kSlice, 2, {a}, 2)});
  // Opaque protected kBuf stops wiring provenance (direct and via kSlice).
  const ObjId buf = b.add(Op::kBuf, 6, {s});
  b.addObjAttributes(buf, ObjAttributes().setKeepValue());
  const ObjId buf_slice = b.add(Op::kSlice, 3, {buf}, 2);
  const Module m = finish(std::move(b), {s, pq, buf, buf_slice});
  ASSERT_NE(m.size(), 0u);

  const WiringIndex w(m);
  EXPECT_THAT(w.segments(s), ElementsAre(seg(a, 3, 3), seg(c, 0, 3)));
  EXPECT_THAT(w.segments(pq), ElementsAre(seg(a, 0, 4)));
  EXPECT_THAT(w.segments(buf), IsEmpty());
  EXPECT_EQ(w.resolveBit(buf, 0), BitRef(buf, 0));
  EXPECT_THAT(w.segments(buf_slice), ElementsAre(seg(buf, 2, 3)));
  EXPECT_EQ(w.resolveBit(buf_slice, 1), BitRef(buf, 3));
  for (int bit = 0; bit < 6; ++bit) {
    const BitRef expected = bit < 3 ? BitRef(a, 3 + bit) : BitRef(c, bit - 3);
    EXPECT_EQ(w.resolveBit(s, bit), expected) << bit;
  }
}

TEST_F(WiringTest, ReplicateAndCastResolveSegmentsAndBits)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 8);
  const ObjId c = b.addPi(name("c"), 1);
  const ObjId msb = b.add(Op::kSlice, 1, {a}, 7);
  const ObjId rep = b.add(Op::kReplicate, 3, {msb}, 3);
  const ObjId rep2
      = b.add(Op::kReplicate, 4, {b.add(Op::kConcat, 2, {msb, c})}, 2);
  const ObjId rep4
      = b.add(Op::kReplicate, 8, {b.add(Op::kSlice, 2, {a}, 0)}, 4);
  const ObjId cut = b.add(Op::kSlice, 5, {rep4}, 1);

  const ObjId d = b.addPi(name("d"), 4);
  const ObjId zext = b.add(Op::kZext, 8, {d});
  const ObjId sext = b.add(Op::kSext, 8, {d});
  const ObjId trunc = b.add(Op::kSlice, 2, {d}, 0);
  const ObjId sext2 = b.add(Op::kSext, 5, {b.add(Op::kSlice, 2, {d}, 2)});
  const Module m
      = finish(std::move(b), {rep, rep2, cut, zext, sext, trunc, sext2});
  ASSERT_NE(m.size(), 0u);

  const WiringIndex w(m);
  EXPECT_THAT(w.segments(rep), ElementsAre(seg(a, 7, 1, 3)));
  EXPECT_THAT(
      w.segments(rep2),
      ElementsAre(seg(a, 7, 1), seg(c, 0, 1), seg(a, 7, 1), seg(c, 0, 1)));
  EXPECT_THAT(w.segments(rep4), ElementsAre(seg(a, 0, 2, 4)));
  EXPECT_THAT(w.segments(cut), ElementsAre(seg(a, 1, 1), seg(a, 0, 2, 2)));
  const std::array<int, 5> cut_bits = {1, 0, 1, 0, 1};
  for (int bit = 0; bit < 5; ++bit) {
    EXPECT_EQ(w.resolveBit(cut, bit), BitRef(a, cut_bits[bit])) << bit;
  }

  EXPECT_THAT(w.segments(zext), ElementsAre(seg(d, 0, 4), zero(4)));
  EXPECT_THAT(w.segments(sext), ElementsAre(seg(d, 0, 4), seg(d, 3, 1, 4)));
  EXPECT_THAT(w.segments(trunc), ElementsAre(seg(d, 0, 2)));
  EXPECT_THAT(w.segments(sext2), ElementsAre(seg(d, 2, 2), seg(d, 3, 1, 3)));
  EXPECT_TRUE(w.resolveBit(zext, 6).isZero());
  EXPECT_EQ(w.resolveBit(sext, 6), BitRef(d, 3));
}

TEST_F(WiringTest, IndependentOfIdOrder)
{
  ModuleBuilder b(name("m"));
  const ObjId a = b.addPi(name("a"), 8);
  const ObjId inner = b.add(Op::kSlice, 4, {a}, 4);
  const ObjId outer = b.add(Op::kSlice, 2, {inner}, 1);
  Module m = finish(std::move(b), {outer});
  ASSERT_NE(m.size(), 0u);
  Editor e(m);
  e.setFanin(outer, 0, e.add(Op::kSlice, 4, {a}, 2));
  ASSERT_FALSE(m.isOrdered());
  const WiringIndex w(m);
  EXPECT_THAT(w.segments(outer), ElementsAre(seg(a, 3, 2)));
  EXPECT_GT(w.numSegments(), 0);
  EXPECT_GT(w.memoryBytes(), 0u);
}

TEST_F(WiringTest, WideMultiSegmentConcatAndSlicesResolveAccurately)
{
  ModuleBuilder b(name("wide"));
  const ObjId bus = b.addPi(name("bus"), 16);
  std::vector<ObjId> parts;
  std::vector<BitRef> expected;
  constexpr int kGroups = 256;  // 4096 bits across >1000 segments.
  for (int g = 0; g < kGroups; ++g) {
    const ObjId b0 = b.add(Op::kSlice, 1, {bus}, static_cast<uint32_t>(g % 16));
    const ObjId inv = b.add(Op::kNot, 1, {b0});
    parts.push_back(inv);
    expected.emplace_back(inv, 0);

    const int sl_lsb = (g * 3) % 13;
    parts.push_back(b.add(Op::kSlice, 3, {bus}, static_cast<uint32_t>(sl_lsb)));
    for (int k = 0; k < 3; ++k) {
      expected.emplace_back(bus, sl_lsb + k);
    }

    const int rep_lsb = (g * 5) % 14;
    const ObjId rep_in
        = b.add(Op::kSlice, 2, {bus}, static_cast<uint32_t>(rep_lsb));
    parts.push_back(b.add(Op::kReplicate, 6, {rep_in}, 3));
    for (int r = 0; r < 3; ++r) {
      expected.emplace_back(bus, rep_lsb);
      expected.emplace_back(bus, rep_lsb + 1);
    }

    parts.push_back(b.add(Op::kZext, 6, {inv}));
    expected.emplace_back(inv, 0);
    expected.insert(expected.end(), 5, BitRef::zero());
  }
  const int total_width = static_cast<int>(expected.size());
  ASSERT_EQ(total_width, kGroups * 16);
  const ObjId cat = b.add(Op::kConcat, total_width, parts);

  std::vector<std::pair<int, ObjId>> slices;
  for (int lsb = 0; lsb + 11 <= total_width; lsb += 17) {
    const ObjId sl = b.add(Op::kSlice, 11, {cat}, static_cast<uint32_t>(lsb));
    slices.emplace_back(lsb, sl);
    b.addPo(port(), sl);
  }
  const Module m = finish(std::move(b), {cat});
  ASSERT_NE(m.size(), 0u);

  const WiringIndex w(m);
  EXPECT_GT(w.segments(cat).size(), 500u);
  for (int bit = 0; bit < total_width; ++bit) {
    EXPECT_EQ(w.resolveBit(cat, bit), expected[bit]) << "bit=" << bit;
  }
  for (const auto& [lsb, sl] : slices) {
    for (int k = 0; k < 11; ++k) {
      EXPECT_EQ(w.resolveBit(sl, k), expected[lsb + k])
          << "lsb=" << lsb << " k=" << k;
    }
  }
}

TEST_F(WiringTest, ZeroSparseAndDenseUnorderedModules)
{
  // 1. Zero wiring objects allocates 0 bytes.
  {
    ModuleBuilder b(name("no_wiring"));
    ObjId cur = b.addPi(name("a"), 1);
    for (int i = 0; i < 512; ++i) {
      cur = b.add(Op::kNot, 1, {cur});
    }
    const Module m = finish(std::move(b), {cur});
    const WiringIndex w(m);
    EXPECT_EQ(w.numSegments(), 0);
    EXPECT_EQ(w.memoryBytes(), 0u);
    EXPECT_EQ(w.resolveBit(cur, 0), BitRef(cur, 0));
  }

  // 2. Sparse wiring avoids dense O(m.size()) table allocation.
  {
    ModuleBuilder b(name("sparse_wiring"));
    const ObjId bus = b.addPi(name("bus"), 4);
    ObjId cur = b.addPi(name("a"), 1);
    for (int i = 0; i < 2000; ++i) {
      cur = b.add(Op::kNot, 1, {cur});
    }
    const ObjId cat
        = b.add(Op::kConcat, 3, {b.add(Op::kSlice, 2, {bus}, 0), cur});
    const Module m = finish(std::move(b), {cat});
    const WiringIndex w(m);
    EXPECT_EQ(w.resolveBit(cat, 0), BitRef(bus, 0));
    EXPECT_EQ(w.resolveBit(cat, 2), BitRef(cur, 0));
    EXPECT_LT(w.memoryBytes(), 2000u * 4u);
  }

  // 3. Dense unordered module with a wiring diamond where leaf has larger id.
  {
    ModuleBuilder b(name("dense_unordered"));
    const ObjId a = b.addPi(name("a"), 8);
    const ObjId placeholder = b.add(Op::kSlice, 4, {a}, 0);
    const ObjId left = b.add(Op::kSlice, 2, {placeholder}, 0);
    const ObjId right = b.add(Op::kSlice, 2, {placeholder}, 2);
    const ObjId top = b.add(Op::kConcat, 4, {left, right});
    Module m = finish(std::move(b), {top});
    Editor e(m);
    const ObjId later_leaf = e.add(Op::kSlice, 4, {a}, 4);
    e.setFanin(left, 0, later_leaf);
    e.setFanin(right, 0, later_leaf);
    e.remove(placeholder);
    ASSERT_FALSE(m.isOrdered());

    const WiringIndex w(m);
    EXPECT_THAT(w.segments(placeholder), IsEmpty());
    EXPECT_THAT(w.segments(top), ElementsAre(seg(a, 4, 4)));
    for (int bit = 0; bit < 4; ++bit) {
      EXPECT_EQ(w.resolveBit(top, bit), BitRef(a, 4 + bit)) << bit;
    }
  }
}

TEST_F(WiringTest, LargeAndNestedReplicatesStayCompactAndResolveExact)
{
  // Ordered module with nested multi-segment replicates, slice, and signed ext.
  {
    ModuleBuilder b(name("nested_reps"));
    const ObjId a = b.addPi(name("a"), 2);
    const ObjId c = b.addPi(name("c"), 3);
    const ObjId pair = b.add(Op::kConcat, 5, {a, c});
    const ObjId r1 = b.add(Op::kReplicate, 1500, {pair}, 300);
    const ObjId r2 = b.add(Op::kReplicate, 300000, {r1}, 200);
    const ObjId sl = b.add(Op::kSlice, 17, {r2}, 123456);
    const ObjId ext = b.add(Op::kSext, 1505, {r1});
    const Module m = finish(std::move(b), {sl, ext});
    ASSERT_NE(m.size(), 0u);

    const WiringIndex w(m);
    EXPECT_LT(w.numSegments(), 20);
    EXPECT_THAT(w.segments(r1), IsEmpty());
    const auto expected = [&](int bit) {
      const int lane = bit % 5;
      return lane < 2 ? BitRef(a, lane) : BitRef(c, lane - 2);
    };
    for (const int bit : {0, 1, 2, 4, 5, 1499, 1500, 123456, 299999}) {
      EXPECT_EQ(w.resolveBit(r2, bit), expected(bit)) << bit;
    }
    for (int j = 0; j < 17; ++j) {
      EXPECT_EQ(w.resolveBit(sl, j), expected(123456 + j)) << j;
    }
    EXPECT_EQ(w.resolveBit(ext, 1504), BitRef(c, 2));
  }

  // Unordered module with an unexpanded kReplicate must not revisit it.
  {
    ModuleBuilder b(name("unordered_rep"));
    const ObjId a = b.addPi(name("a"), 2);
    const ObjId c = b.addPi(name("c"), 2);
    const ObjId pair = b.add(Op::kConcat, 4, {a, c});
    const ObjId rep = b.add(Op::kReplicate, 1200, {pair}, 300);
    const ObjId sl = b.add(Op::kSlice, 4, {rep}, 0);
    Module m = finish(std::move(b), {sl});
    Editor e(m);
    e.setFanin(rep, 0, e.add(Op::kConcat, 4, {c, a}));
    e.remove(pair);
    ASSERT_FALSE(m.isOrdered());

    const WiringIndex w(m);
    EXPECT_LT(w.numSegments(), 20);
    const std::array<BitRef, 4> expected
        = {BitRef(c, 0), BitRef(c, 1), BitRef(a, 0), BitRef(a, 1)};
    for (int bit = 0; bit < 4; ++bit) {
      EXPECT_EQ(w.resolveBit(sl, bit), expected[bit]) << bit;
    }
  }
}

TEST_F(WiringTest, ResolveWiringBitMatchesWiringIndexWithoutAllocating)
{
  ModuleBuilder b(name("direct_resolve"));
  const ObjId a = b.addPi(name("a"), 4);
  const ObjId c = b.addPi(name("c"), 3);
  const ObjId zext = b.add(Op::kZext, 6, {a});
  const ObjId sext = b.add(Op::kSext, 5, {c});
  const ObjId cat = b.add(Op::kConcat, 11, {zext, sext});
  const ObjId rep = b.add(Op::kReplicate, 22, {cat}, 2);
  const ObjId sl = b.add(Op::kSlice, 14, {rep}, 5);
  const ObjId buf = b.add(Op::kBuf, 4, {a});
  const Module m = finish(std::move(b), {sl, buf});
  ASSERT_NE(m.size(), 0u);

  const WiringIndex w(m);
  for (int bit = 0; bit < 14; ++bit) {
    EXPECT_EQ(resolveWiringBit(m, sl, bit), w.resolveBit(sl, bit)) << bit;
  }
  EXPECT_EQ(resolveWiringBit(m, buf, 2), BitRef(buf, 2));
  EXPECT_EQ(resolveWiringBit(m, a, 3), BitRef(a, 3));
}

TEST_F(WiringTest, AppendSegmentAndSegmentBitCoverAllMergeAndDecodeCases)
{
  const ObjId a(1);
  const ObjId b(2);

  // Invalid src normalizes WireSegment and BitRef to zero; repeated() scales
  // width for zero segments and repeat for non-zero segments.
  const WireSegment z(ObjId(), 5, 3, 4);
  EXPECT_TRUE(z.isZero());
  EXPECT_EQ(z.lsb(), 0);
  EXPECT_EQ(z.width(), 12);
  EXPECT_EQ(z.repeat(), 1);
  EXPECT_EQ(z.bits(), 12);
  const WireSegment z2 = z.repeated(2);
  EXPECT_EQ(z2.width(), 24);
  EXPECT_EQ(z2.repeat(), 1);
  EXPECT_EQ(z.width(), 12);
  WireSegment nz(a, 1, 3, 2);
  EXPECT_EQ(nz.repeated(4), seg(a, 1, 3, 8));
  nz.setRepeat(5);
  EXPECT_EQ(nz.repeat(), 5);
  const BitRef zb(ObjId(), 7);
  EXPECT_TRUE(zb.isZero());
  EXPECT_EQ(zb.bit(), 0);

  // Empty segments dropped; zero, contiguous, repeat, and non-merge guards.
  EXPECT_THAT(appendAll({seg(a, 0, 0, 3), seg(a, 0, 4, 0)}), IsEmpty());
  EXPECT_THAT(appendAll({zero(3), zero(5)}), ElementsAre(zero(8)));
  EXPECT_THAT(appendAll({seg(a, 0, 2, 2), seg(a, 2, 2, 1)}),
              ElementsAre(seg(a, 0, 2, 2), seg(a, 2, 2, 1)));
  EXPECT_THAT(appendAll({seg(a, 0, 2, 1), seg(a, 2, 2, 2)}),
              ElementsAre(seg(a, 0, 2, 1), seg(a, 2, 2, 2)));
  EXPECT_THAT(appendAll({seg(a, 0, 2), seg(a, 3, 2), seg(b, 5, 2)}),
              ElementsAre(seg(a, 0, 2), seg(a, 3, 2), seg(b, 5, 2)));
  EXPECT_THAT(
      appendAll({seg(a, 1, 3, 2), seg(a, 1, 3, 3), seg(a, 1, 2), seg(a, 0, 2)}),
      ElementsAre(seg(a, 1, 3, 5), seg(a, 1, 2), seg(a, 0, 2)));

  // int32 overflow guards in appendSegment() skip merging rather than wrapping.
  constexpr int kMax = std::numeric_limits<int32_t>::max();
  EXPECT_THAT(appendAll({zero(kMax - 1), zero(5)}),
              ElementsAre(zero(kMax - 1), zero(5)));
  EXPECT_THAT(appendAll({seg(a, 0, kMax - 1), seg(a, kMax - 1, 5)}),
              ElementsAre(seg(a, 0, kMax - 1), seg(a, kMax - 1, 5)));
  EXPECT_THAT(appendAll({seg(a, kMax - 1, 5), seg(a, 0, 2)}),
              ElementsAre(seg(a, kMax - 1, 5), seg(a, 0, 2)));
  EXPECT_THAT(appendAll({seg(a, 0, 2, kMax - 1), seg(a, 0, 2, 5)}),
              ElementsAre(seg(a, 0, 2, kMax - 1), seg(a, 0, 2, 5)));
  EXPECT_THAT(appendAll({seg(a, 0, 4, kMax), seg(a, 0, 2), seg(a, 2, 2)}),
              ElementsAre(seg(a, 0, 4, kMax), seg(a, 0, 4)));

  // Cascaded grow-then-repeat merge and its 3 negative guards (src/lsb/width).
  EXPECT_THAT(appendAll({seg(a, 0, 4, 2), seg(a, 0, 2), seg(a, 2, 2)}),
              ElementsAre(seg(a, 0, 4, 3)));
  for (const WireSegment& prev :
       {seg(b, 0, 4, 2), seg(a, 1, 4, 2), seg(a, 0, 3, 2)}) {
    EXPECT_THAT(appendAll({prev, seg(a, 0, 2), seg(a, 2, 2)}),
                ElementsAre(prev, seg(a, 0, 4)));
  }

  // appendSegmentRange: zero width, single/adjacent/multi copy, zero boundary.
  const std::array<WireSegment, 2> segs = {seg(a, 0, 4, 5), zero(8)};
  for (const int lsb : {0, 2, 4, 8, 12, 16, 20}) {
    EXPECT_THAT(sliceRange(segs, lsb, 0), IsEmpty()) << "lsb=" << lsb;
  }
  EXPECT_THAT(sliceRange(segs, 5, 2), ElementsAre(seg(a, 1, 2)));
  EXPECT_THAT(sliceRange(segs, 2, 4), ElementsAre(seg(a, 2, 2), seg(a, 0, 2)));
  EXPECT_THAT(sliceRange(segs, 2, 12),
              ElementsAre(seg(a, 2, 2), seg(a, 0, 4, 2), seg(a, 0, 2)));
  EXPECT_THAT(sliceRange(segs, 20, 4), ElementsAre(zero(4)));
  // Zero-bit segments strictly inside [lsb, lsb + width) are skipped cleanly.
  const std::array<WireSegment, 5> with_empty = {
      seg(a, 0, 2),
      WireSegment(),
      seg(b, 0, 0),
      seg(b, 0, 1, 0),
      seg(b, 2, 2),
  };
  EXPECT_THAT(sliceRange(with_empty, 1, 2),
              ElementsAre(seg(a, 1, 1), seg(b, 2, 1)));

  // Direct segmentBit() decoding across repeated, zero, and trailing segments.
  const std::array<WireSegment, 3> decode_segs
      = {seg(a, 2, 3, 2), zero(2), seg(b, 1, 2)};
  const std::array<BitRef, 10> expected = {
      BitRef(a, 2),
      BitRef(a, 3),
      BitRef(a, 4),
      BitRef(a, 2),
      BitRef(a, 3),
      BitRef(a, 4),
      BitRef::zero(),
      BitRef::zero(),
      BitRef(b, 1),
      BitRef(b, 2),
  };
  for (int bit = 0; bit < 10; ++bit) {
    EXPECT_EQ(segmentBit(decode_segs, bit), expected[bit]) << "bit=" << bit;
  }
}

TEST_F(WiringTest, ReplicateCapOverflowSignedCastAndCycleEdgeCases)
{
  // 1. Exact kMaxReplicateSegments (256) boundary + forEachSegment.
  {
    ModuleBuilder b(name("rep_cap"));
    const ObjId a = b.addPi(name("a"), 1);
    const ObjId c = b.addPi(name("c"), 1);
    const ObjId d = b.addPi(name("d"), 1);
    const ObjId s2 = b.add(Op::kConcat, 2, {a, c});
    const ObjId s3 = b.add(Op::kConcat, 3, {a, c, d});
    const ObjId r2_128 = b.add(Op::kReplicate, 256, {s2}, 128);
    const ObjId r2_129 = b.add(Op::kReplicate, 258, {s2}, 129);
    const ObjId r3_85 = b.add(Op::kReplicate, 255, {s3}, 85);
    const ObjId r3_86 = b.add(Op::kReplicate, 258, {s3}, 86);
    const Module m = finish(std::move(b), {r2_128, r2_129, r3_85, r3_86});
    const WiringIndex w(m);

    EXPECT_EQ(w.segments(r2_128).size(), 256u);
    EXPECT_THAT(w.segments(r2_129), IsEmpty());
    EXPECT_EQ(w.segments(r3_85).size(), 255u);
    EXPECT_THAT(w.segments(r3_86), IsEmpty());
    EXPECT_THAT(collectSegments(w, s2),
                ElementsAre(seg(a, 0, 1), seg(c, 0, 1)));
    EXPECT_THAT(collectSegments(w, r2_129), ElementsAre(seg(r2_129, 0, 258)));
    for (const int bit : {0, 1, 2, 255, 256, 257}) {
      EXPECT_EQ(w.resolveBit(r2_129, bit), resolveWiringBit(m, r2_129, bit));
      EXPECT_EQ(w.resolveBit(r3_86, bit), resolveWiringBit(m, r3_86, bit));
    }
  }

  // 2. kSext with zero MSB and unexpanded rep.
  {
    ModuleBuilder b(name("cast_edges"));
    const ObjId a = b.addPi(name("a"), 4);
    const ObjId zext = b.add(Op::kZext, 6, {a});
    const ObjId sext_of_zext = b.add(Op::kSext, 10, {zext});
    const ObjId rep_z = b.add(Op::kReplicate, 6 * 150, {zext}, 150);
    const ObjId sext_rep_z = b.add(Op::kSext, 6 * 150 + 4, {rep_z});
    const Module m = finish(std::move(b), {sext_of_zext, sext_rep_z});
    const WiringIndex w(m);

    EXPECT_THAT(w.segments(sext_of_zext), ElementsAre(seg(a, 0, 4), zero(6)));
    EXPECT_TRUE(w.resolveBit(sext_of_zext, 9).isZero());
    EXPECT_TRUE(resolveWiringBit(m, sext_of_zext, 9).isZero());
    EXPECT_THAT(w.segments(sext_rep_z),
                ElementsAre(seg(rep_z, 0, 900), zero(4)));
    EXPECT_TRUE(w.resolveBit(sext_rep_z, 903).isZero());
    EXPECT_TRUE(resolveWiringBit(m, sext_rep_z, 903).isZero());
  }

  // 3. int32 repeat overflow (1-bit, zero, width > 1) stays unexpanded;
  // dead ops, invalid ids, and wiring cycles (including kSext on a cycle)
  // terminate cleanly.
  {
    ModuleBuilder b(name("overflow_and_cycle"));
    const ObjId bit = b.addPi(name("bit"), 1);
    const ObjId wide = b.addPi(name("wide"), 50000);
    const ObjId r1 = b.add(Op::kReplicate, 50000, {bit}, 50000);
    const ObjId r2 = b.add(Op::kReplicate, 10, {r1}, 50000);  // 2.5e9 > int32
    const ObjId z50k
        = b.add(Op::kSlice, 50000, {b.add(Op::kZext, 50001, {bit})}, 1);
    const ObjId rz = b.add(Op::kReplicate, 10, {z50k}, 50000);  // zero 2.5e9
    const ObjId rw = b.add(Op::kReplicate, 10, {wide}, 50000);  // width 2.5e9
    const ObjId r0 = b.add(Op::kReplicate, 1, {bit}, 0);
    const ObjId dead_sl = b.add(Op::kSlice, 1, {bit}, 0);
    const ObjId c1 = b.add(Op::kSlice, 1, {bit}, 0);
    const ObjId c2 = b.add(Op::kSlice, 1, {c1}, 0);
    const ObjId sext_c = b.add(Op::kSext, 4, {c1});
    Module m = finishUnchecked(std::move(b), {c2, sext_c});
    Editor e(m);
    e.remove(dead_sl);
    e.setFanin(c1, 0, c2);
    ASSERT_FALSE(m.isOrdered());

    const WiringIndex w(m);
    EXPECT_TRUE(w.isCurrent());
    EXPECT_THAT(w.segments(r2), IsEmpty());
    EXPECT_EQ(w.resolveBit(r2, 7), BitRef(bit, 0));
    EXPECT_THAT(w.segments(rz), IsEmpty());
    EXPECT_TRUE(w.resolveBit(rz, 7).isZero());
    EXPECT_THAT(w.segments(rw), IsEmpty());
    EXPECT_EQ(w.resolveBit(rw, 7), BitRef(wide, 7));
    EXPECT_THAT(w.segments(r0), IsEmpty());

    // Dead and invalid ids have no segments and emit nothing in forEachSegment.
    EXPECT_THAT(w.segments(dead_sl), IsEmpty());
    EXPECT_THAT(w.segments(ObjId()), IsEmpty());
    EXPECT_THAT(collectSegments(w, dead_sl), IsEmpty());
    EXPECT_THAT(collectSegments(w, ObjId()), IsEmpty());
    EXPECT_EQ(resolveWiringBit(m, dead_sl, 0), BitRef(dead_sl, 0));
    EXPECT_EQ(w.resolveBit(dead_sl, 0), BitRef(dead_sl, 0));
    EXPECT_TRUE(w.resolveBit(ObjId(), 0).isZero());

    // Cycle resolution and kSext over a cycle terminate without hanging.
    const BitRef w_c1 = w.resolveBit(c1, 0);
    EXPECT_TRUE(w_c1 == BitRef(c1, 0) || w_c1 == BitRef(c2, 0));
    const BitRef w_c2 = w.resolveBit(c2, 0);
    EXPECT_TRUE(w_c2 == BitRef(c1, 0) || w_c2 == BitRef(c2, 0));
    const BitRef w_sext = w.resolveBit(sext_c, 3);
    EXPECT_TRUE(w_sext == BitRef(c1, 0) || w_sext == BitRef(c2, 0));
    const BitRef direct_c1 = resolveWiringBit(m, c1, 0);
    EXPECT_TRUE(direct_c1 == BitRef(c1, 0) || direct_c1 == BitRef(c2, 0));
    const BitRef direct_sext = resolveWiringBit(m, sext_c, 3);
    EXPECT_TRUE(direct_sext == BitRef(c1, 0) || direct_sext == BitRef(c2, 0));
  }

  // 4. forEachSegment skips 0-width Op::kInst; isCurrent() detects edits.
  {
    ModuleBuilder sub(name("sub_mod"));
    const ObjId sub_in = sub.addPi(name("in"), 1);
    sub.addPo(name("out"), sub_in);
    const ModId sub_id = addModuleOrFail(design_, std::move(sub));
    ASSERT_TRUE(sub_id.isValid());

    ModuleBuilder top(name("inst_and_stale"));
    const ObjId a = top.addPi(name("a"), 1);
    const ObjId inst = top.add(Op::kInst, 0, {a}, sub_id.value());
    const ObjId inst_out = top.add(Op::kFan, 1, {inst}, 0);
    Module m = finish(std::move(top), {inst_out});

    const WiringIndex w(m);
    EXPECT_TRUE(w.isCurrent());
    EXPECT_THAT(w.segments(inst), IsEmpty());
    EXPECT_THAT(collectSegments(w, inst), IsEmpty());
    EXPECT_THAT(collectSegments(w, inst_out), ElementsAre(seg(inst_out, 0, 1)));

    Editor e(m);
    e.add(Op::kNot, 1, {a});
    EXPECT_FALSE(w.isCurrent());
  }
}

}  // namespace
}  // namespace syn::test

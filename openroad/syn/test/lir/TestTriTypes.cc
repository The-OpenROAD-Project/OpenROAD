// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for TriTypes.h: TriNetKind names/merging, TriPort/TriPin layout,
// and canonical TriPin ordering.

#include <algorithm>
#include <array>
#include <optional>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/Ids.h"
#include "syn/lir/TriTypes.h"

namespace syn::test {
namespace {

using ::syn::lir::BitRange;
using ::syn::lir::mergeTriNetKind;
using ::syn::lir::NameId;
using ::syn::lir::ObjId;
using ::syn::lir::ObjIndex;
using ::syn::lir::TriNetKind;
using ::syn::lir::triNetKindName;
using ::syn::lir::TriPin;
using ::syn::lir::triPinLess;
using ::syn::lir::TriPort;
using ::syn::lir::TriPortDir;
using ::testing::ElementsAre;

TEST(TriTypesTest, TriNetKindNamesAndMergeRules)
{
  EXPECT_EQ(triNetKindName(TriNetKind::kTri), "tri");
  EXPECT_EQ(triNetKindName(TriNetKind::kTri0), "tri0");
  EXPECT_EQ(triNetKindName(TriNetKind::kTri1), "tri1");
  EXPECT_EQ(triNetKindName(TriNetKind::kWand), "wand");
  EXPECT_EQ(triNetKindName(TriNetKind::kWor), "wor");
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  EXPECT_EQ(triNetKindName(static_cast<TriNetKind>(99)), "?");

  constexpr std::array<TriNetKind, 5> kKinds = {
      TriNetKind::kTri,
      TriNetKind::kTri0,
      TriNetKind::kTri1,
      TriNetKind::kWand,
      TriNetKind::kWor,
  };
  for (const TriNetKind a : kKinds) {
    // kTri is neutral and every kind merges with itself.
    EXPECT_EQ(mergeTriNetKind(TriNetKind::kTri, a), a);
    EXPECT_EQ(mergeTriNetKind(a, TriNetKind::kTri), a);
    EXPECT_EQ(mergeTriNetKind(a, a), a);
    for (const TriNetKind b : kKinds) {
      if (a != TriNetKind::kTri && b != TriNetKind::kTri && a != b) {
        EXPECT_EQ(mergeTriNetKind(a, b), std::nullopt);
      }
    }
  }
}

TEST(TriTypesTest, TriPortAndTriPinEqualityAndCanonicalSortOrder)
{
  static_assert(sizeof(TriPort) == 2 * sizeof(ObjIndex) + 16);
  static_assert(sizeof(TriPin) == 2 * sizeof(ObjIndex) + 16);

  const TriPort p1{
      .net = ObjId(1),
      .name = NameId(2),
      .dir = TriPortDir::kInout,
      .range = BitRange(7, 0),
  };
  const TriPort p2{
      .net = ObjId(1),
      .name = NameId(2),
      .dir = TriPortDir::kTristateOutput,
      .range = BitRange(7, 0),
  };
  EXPECT_EQ(p1, p1);
  EXPECT_NE(p1, p2);

  const TriPin a{
      .owner = ObjId(1),
      .net = ObjId(10),
      .pin = 0,
      .net_lsb = 4,
      .pin_lsb = 0,
      .width = 4,
  };
  const TriPin b{
      .owner = ObjId(1),
      .net = ObjId(11),
      .pin = 0,
      .net_lsb = 0,
      .pin_lsb = 4,
      .width = 4,
  };
  const TriPin c{
      .owner = ObjId(1),
      .net = ObjId(12),
      .pin = 1,
      .net_lsb = 0,
      .pin_lsb = 0,
      .width = 1,
  };
  const TriPin d{
      .owner = ObjId(2),
      .net = ObjId(10),
      .pin = 0,
      .net_lsb = 0,
      .pin_lsb = 0,
      .width = 1,
  };

  std::vector<TriPin> pins = {d, b, c, a};
  std::ranges::sort(pins, triPinLess);
  EXPECT_THAT(pins, ElementsAre(a, b, c, d));
  EXPECT_FALSE(triPinLess(a, a));
}

}  // namespace
}  // namespace syn::test

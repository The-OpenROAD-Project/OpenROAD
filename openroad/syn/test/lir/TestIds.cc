// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <unordered_set>

#include "absl/container/flat_hash_set.h"
#include "gtest/gtest.h"
#include "syn/lir/Ids.h"

namespace syn::test {
namespace {

using ::syn::lir::ConstId;
using ::syn::lir::kObjIdBits;
using ::syn::lir::LibCellId;
using ::syn::lir::ModId;
using ::syn::lir::NameId;
using ::syn::lir::ObjId;
using ::syn::lir::ObjIndex;
using ::syn::lir::OpSpecId;
using ::syn::lir::RegClassId;

template <typename T>
concept HasValue = requires(T id) { id.value(); };
template <typename T>
concept HasRawIndex = requires(T id) { id.rawIndex(); };

template <typename T, bool Ordered, size_t ExpectedSize>
void checkHandleTraits()
{
  EXPECT_TRUE(std::equality_comparable<T>);
  EXPECT_EQ(std::three_way_comparable<T>, Ordered);
  EXPECT_EQ(HasValue<T>, Ordered);
  EXPECT_EQ(HasRawIndex<T>, !Ordered);
  EXPECT_EQ(sizeof(T), ExpectedSize);
}

TEST(IdTest, DefaultTraitsSizesHashingAndBoundaries)
{
  const ObjId id;
  EXPECT_FALSE(id.isValid());
  EXPECT_EQ(id, ObjId::invalid());
  EXPECT_TRUE(ObjId(0).isValid());

  EXPECT_LT(ObjId(1), ObjId(2));
  EXPECT_EQ(ObjId(7), ObjId(7));
  EXPECT_NE(ObjId(7), ObjId(8));
  EXPECT_LT(ObjId(0), ObjId::invalid());
  EXPECT_LT(ModId(1), ModId(2));

  // Ordered handles expose value() and <=>; pool handles expose only rawIndex()
  // and remain 4 bytes regardless of kObjIdBits.
  EXPECT_EQ(sizeof(ObjIndex) * 8, static_cast<size_t>(kObjIdBits));
  EXPECT_EQ(ObjId::kInvalidValue, std::numeric_limits<ObjIndex>::max());
  checkHandleTraits<ObjId, true, sizeof(ObjIndex)>();
  checkHandleTraits<ModId, true, 4u>();
  checkHandleTraits<NameId, false, 4u>();
  checkHandleTraits<ConstId, false, 4u>();
  checkHandleTraits<RegClassId, false, 4u>();
  checkHandleTraits<LibCellId, false, 4u>();
  checkHandleTraits<OpSpecId, false, 4u>();

  const absl::flat_hash_set<ModId> absl_set = {ModId(1), ModId(2), ModId(1)};
  EXPECT_EQ(absl_set.size(), 2u);
  const std::unordered_set<NameId> std_set = {NameId(3), NameId(3)};
  EXPECT_EQ(std_set.size(), 1u);

  const ObjId max_valid_obj(ObjId::kInvalidValue - 1);
  EXPECT_TRUE(max_valid_obj.isValid());
  EXPECT_FALSE(ObjId(ObjId::kInvalidValue).isValid());
  EXPECT_LT(max_valid_obj, ObjId::invalid());
  EXPECT_LE(max_valid_obj, max_valid_obj);
  EXPECT_GT(ObjId::invalid(), max_valid_obj);
  EXPECT_GE(ObjId::invalid(), ObjId::invalid());

  const ModId max_valid_mod(ModId::kInvalidValue - 1);
  EXPECT_TRUE(max_valid_mod.isValid());
  EXPECT_FALSE(ModId(ModId::kInvalidValue).isValid());
  EXPECT_LE(ModId(0), max_valid_mod);
  EXPECT_GE(max_valid_mod, ModId(0));

  EXPECT_EQ(NameId(0).rawIndex(), 0u);
  EXPECT_EQ(NameId::invalid().rawIndex(), NameId::kInvalidValue);
  EXPECT_NE(std::hash<ObjId>()(ObjId(0)), std::hash<ObjId>()(ObjId(1)));
}

TEST(IdTest, ObjIdsAboveFourBillion)
{
  if constexpr (kObjIdBits == 64) {
    const uint64_t big = uint64_t{1} << 33u;
    const ObjId id(big + 1);
    EXPECT_TRUE(id.isValid());
    EXPECT_EQ(id.value(), big + 1);
    EXPECT_LT(ObjId(big), id);
    EXPECT_NE(ObjId(1), id);
    const absl::flat_hash_set<ObjId> set = {id, ObjId(1), ObjId(big + 1)};
    EXPECT_EQ(set.size(), 2u);
  } else {
    GTEST_SKIP() << "32-bit object ids";
  }
}

}  // namespace
}  // namespace syn::test

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for SparseDenseMap adaptive sparse/dense storage, repack, and
// remap across 32-bit and 64-bit key widths.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "syn/utils/SparseDenseMap.h"

namespace syn::test {
namespace {

using ::syn::SparseDenseMap;

struct Handle
{
  uint32_t raw = ~uint32_t{0};

  constexpr Handle() = default;
  constexpr explicit Handle(uint32_t v) : raw(v) {}

  constexpr bool isValid() const { return raw != ~uint32_t{0}; }
  constexpr bool operator==(const Handle&) const = default;
};

struct LargeValue
{
  uint64_t a = 0;
  uint64_t b = 0;
  uint64_t c = 0;

  constexpr bool operator==(const LargeValue&) const = default;
};
static_assert(sizeof(LargeValue) == 24);

template <typename Key, typename Val>
void expectEmptySparse(const SparseDenseMap<Key, Val>& map)
{
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.size(), 0u);
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.memoryBytes(), 0u);
}

template <typename Key, typename Val>
void remapByTables(SparseDenseMap<Key, Val>& map,
                   const std::vector<Key>& old_of_new,
                   const std::vector<std::optional<Key>>& new_of_old)
{
  map.remap(
      old_of_new.size(),
      [&](Key new_k) { return old_of_new[new_k]; },
      [&](Key old_k) { return new_of_old[old_k]; });
}

template <typename Key, typename Val>
void remapDenseOnly(SparseDenseMap<Key, Val>& map,
                    const std::vector<Key>& old_of_new)
{
  map.remap(
      old_of_new.size(),
      [&](Key new_k) { return old_of_new[new_k]; },
      [](Key) -> std::optional<Key> { return std::nullopt; });
}

TEST(SparseDenseMapTest, EmptyReserveEraseClearOverwriteAndDenseBuild)
{
  using Map = SparseDenseMap<uint32_t, Handle>;
  static_assert(std::is_same_v<Map::key_type, uint32_t>);
  static_assert(std::is_same_v<Map::mapped_type, Handle>);
  static_assert(std::is_same_v<Map::size_type, size_t>);

  Map map;
  expectEmptySparse(map);
  EXPECT_FALSE(map.contains(0));
  EXPECT_FALSE(map.get(0).isValid());
  EXPECT_EQ(map.erase(0), 0u);
  map.repack(10);
  EXPECT_EQ(map.memoryBytes(), 0u);

  // Sparse: reserve, set, overwrite, contains, erase, clear.
  map.reserve(8);
  EXPECT_FALSE(map.isDense());
  map.set(2, Handle(20));
  map.set(2, Handle(21));
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.get(2), Handle(21));
  map.set(5, Handle(50));
  EXPECT_TRUE(map.contains(2));
  EXPECT_FALSE(map.contains(3));
  EXPECT_EQ(map.erase(3), 0u);
  EXPECT_EQ(map.erase(2), 1u);
  EXPECT_FALSE(map.contains(2));
  EXPECT_EQ(map.size(), 1u);
  map.clear();
  expectEmptySparse(map);
  EXPECT_FALSE(map.contains(5));

  // beginDenseBuild releases prior sparse allocation.
  map.reserve(64);
  EXPECT_GT(map.memoryBytes(), 0u);
  map.beginDenseBuild();
  EXPECT_TRUE(map.isDense());
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.memoryBytes(), 0u);

  // Dense: reserve, set, overwrite, contains, erase, clear.
  map.reserve(16);
  EXPECT_TRUE(map.isDense());
  map.set(1, Handle(10));
  map.set(1, Handle(11));
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.get(1), Handle(11));
  map.set(4, Handle(44));
  EXPECT_TRUE(map.contains(1));
  EXPECT_FALSE(map.contains(2));
  EXPECT_EQ(map.erase(1), 1u);
  EXPECT_EQ(map.erase(1), 0u);
  EXPECT_FALSE(map.contains(1));
  EXPECT_EQ(map.size(), 1u);
  map.clear();
  expectEmptySparse(map);

  // Sparse repack that stays sparse vs prunes all keys.
  map.set(3, Handle(31));
  map.repack(4);
  ASSERT_FALSE(map.isDense());
  map.repack(2);
  expectEmptySparse(map);
}

TEST(SparseDenseMapTest, BreakEvenScalesWithKeyAndValueSizes)
{
  using Map32 = SparseDenseMap<uint32_t, Handle>;
  using Map64 = SparseDenseMap<uint64_t, Handle>;

  // 32-bit key + 4B value: threshold 14/45 (~31.11%).
  EXPECT_FALSE(Map32::shouldBeDense(0, 45));
  EXPECT_FALSE(Map32::shouldBeDense(14, 45));
  EXPECT_TRUE(Map32::shouldBeDense(15, 45));

  // 64-bit key + 4B value: threshold 14/85 (~16.47%).
  EXPECT_FALSE(Map64::shouldBeDense(0, 85));
  EXPECT_FALSE(Map64::shouldBeDense(14, 85));
  EXPECT_TRUE(Map64::shouldBeDense(15, 85));

  // At 20% occupancy, 64-bit keys prefer dense while 32-bit stay sparse.
  EXPECT_FALSE(Map32::shouldBeDense(20, 100));
  EXPECT_TRUE(Map64::shouldBeDense(20, 100));
}

TEST(SparseDenseMapTest, SparseAndDenseThresholdAndRepack)
{
  SparseDenseMap<uint32_t, Handle> map;
  for (uint32_t i = 0; i < 15; ++i) {
    map.set(i, Handle(i + 1));
  }
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.size(), 15u);
  map.repack(45);
  EXPECT_TRUE(map.isDense());
  EXPECT_EQ(map.size(), 15u);
  for (uint32_t i = 0; i < 15; ++i) {
    EXPECT_EQ(map.get(i), Handle(i + 1));
  }
  EXPECT_FALSE(map.contains(44));

  // Dropping below 14/45 flips dense -> sparse on repack.
  EXPECT_EQ(map.erase(14), 1u);
  EXPECT_EQ(map.size(), 14u);
  EXPECT_TRUE(map.isDense());
  map.repack(45);
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.size(), 14u);
  for (uint32_t i = 0; i < 14; ++i) {
    EXPECT_EQ(map.get(i), Handle(i + 1));
  }
  EXPECT_FALSE(map.contains(14));

  // Clearing all entries via set(..., empty) releases storage on repack.
  for (uint32_t i = 0; i < 14; ++i) {
    map.set(i, Handle());
  }
  map.repack(45);
  expectEmptySparse(map);
}

TEST(SparseDenseMapTest, RepackShrinksExcessCapacityAndInPlaceResize)
{
  // Dense excess capacity shrinks to exact total_keys.
  SparseDenseMap<uint32_t, Handle> dense;
  dense.beginDenseBuild();
  dense.reserve(64);
  for (uint32_t i = 0; i < 5; ++i) {
    dense.set(i, Handle(i + 1));
  }
  EXPECT_GE(dense.memoryBytes(), 64u * sizeof(Handle));
  dense.repack(13);
  EXPECT_TRUE(dense.isDense());
  EXPECT_EQ(dense.memoryBytes(), 13u * sizeof(Handle));
  for (uint32_t i = 0; i < 5; ++i) {
    EXPECT_EQ(dense.get(i), Handle(i + 1));
  }
  EXPECT_FALSE(dense.contains(12));

  // Exact capacity match resizes in place and deep copy isolates mutations.
  SparseDenseMap<uint32_t, Handle> exact;
  exact.beginDenseBuild();
  exact.reserve(10);
  for (uint32_t i = 0; i < 5; ++i) {
    exact.set(i, Handle(100 + i));
  }
  exact.repack(10);
  EXPECT_TRUE(exact.isDense());
  EXPECT_EQ(exact.size(), 5u);
  EXPECT_EQ(exact.memoryBytes(), 10u * sizeof(Handle));
  for (uint32_t i = 0; i < 5; ++i) {
    EXPECT_EQ(exact.get(i), Handle(100 + i));
  }
  EXPECT_FALSE(exact.contains(9));
  exact.repack(10);
  EXPECT_TRUE(exact.isDense());
  EXPECT_EQ(exact.size(), 5u);

  SparseDenseMap<uint32_t, Handle> dense_copy(exact);
  dense_copy.set(0, Handle(999));
  EXPECT_EQ(exact.get(0), Handle(100));
  EXPECT_EQ(dense_copy.get(0), Handle(999));

  SparseDenseMap<uint32_t, Handle> sparse;
  sparse.set(3, Handle(33));
  SparseDenseMap<uint32_t, Handle> sparse_copy;
  sparse_copy = sparse;
  sparse_copy.set(3, Handle(44));
  EXPECT_EQ(sparse.get(3), Handle(33));
  EXPECT_EQ(sparse_copy.get(3), Handle(44));

  // Oversized sparse reserve trims back to inline SOO.
  SparseDenseMap<uint32_t, Handle> reserved;
  reserved.reserve(1000);
  reserved.set(7, Handle(70));
  const size_t before_reserve_trim = reserved.memoryBytes();
  EXPECT_GT(before_reserve_trim, 0u);
  reserved.repack(100);
  EXPECT_FALSE(reserved.isDense());
  EXPECT_EQ(reserved.size(), 1u);
  EXPECT_EQ(reserved.get(7), Handle(70));
  EXPECT_LT(reserved.memoryBytes(), before_reserve_trim);

  // Bulk insert + erase shrinks excess sparse buckets and stabilizes.
  SparseDenseMap<uint32_t, Handle> bulk;
  for (uint32_t i = 0; i < 500; ++i) {
    bulk.set(i, Handle(i + 1));
  }
  for (uint32_t i = 5; i < 500; ++i) {
    EXPECT_EQ(bulk.erase(i), 1u);
  }
  EXPECT_EQ(bulk.size(), 5u);
  const size_t before_shrink = bulk.memoryBytes();
  bulk.repack(500);
  EXPECT_FALSE(bulk.isDense());
  EXPECT_EQ(bulk.size(), 5u);
  const size_t after_shrink = bulk.memoryBytes();
  EXPECT_LT(after_shrink, before_shrink);
  for (uint32_t i = 0; i < 5; ++i) {
    EXPECT_EQ(bulk.get(i), Handle(i + 1));
  }
  bulk.repack(500);
  EXPECT_EQ(bulk.memoryBytes(), after_shrink);
}

TEST(SparseDenseMapTest, DenseBuildAndRemapTransitions)
{
  SparseDenseMap<uint32_t, Handle> map;
  map.beginDenseBuild();
  map.reserve(8);
  map.set(1, Handle(10));
  map.set(3, Handle(30));
  EXPECT_TRUE(map.isDense());
  EXPECT_EQ(map.size(), 2u);

  // Dense -> dense (2/2 live keys).
  remapByTables(map, {3, 1}, {std::nullopt, 1, std::nullopt, 0});
  EXPECT_TRUE(map.isDense());
  EXPECT_EQ(map.size(), 2u);
  EXPECT_EQ(map.get(0), Handle(30));
  EXPECT_EQ(map.get(1), Handle(10));

  // Dense -> sparse (1/5 live keys).
  remapByTables(map, {2, 3, 4, 1, 5}, {std::nullopt, 3, 0, 1, 2, 4});
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.get(3), Handle(10));
  EXPECT_FALSE(map.contains(0));

  // Sparse -> dense (1/2 live keys).
  remapByTables(map, {3, 0}, {1, std::nullopt, std::nullopt, 0});
  EXPECT_TRUE(map.isDense());
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.get(0), Handle(10));

  // Single inline SOO sparse entry (uint64_t key) clears when key dies.
  SparseDenseMap<uint64_t, Handle> soo;
  soo.set(6, Handle(0));
  ASSERT_FALSE(soo.isDense());
  ASSERT_EQ(soo.size(), 1u);
  ASSERT_EQ(soo.get(6), Handle(0));
  remapByTables(
      soo, {0, 1, 2, 3, 4, 5, 7}, {0, 1, 2, 3, 4, 5, std::nullopt, 6});
  expectEmptySparse(soo);
  EXPECT_FALSE(soo.contains(6));
}

TEST(SparseDenseMapTest, RepackPrunesOutOfRangeBoundsAndDenseSetEmpty)
{
  // Sparse: all out-of-range, zero total_keys, and partial prune.
  SparseDenseMap<uint32_t, Handle> sparse_oob;
  sparse_oob.set(5, Handle(50));
  sparse_oob.set(6, Handle(60));
  sparse_oob.repack(2);
  expectEmptySparse(sparse_oob);

  SparseDenseMap<uint32_t, Handle> sparse_zero;
  sparse_zero.set(0, Handle(1));
  sparse_zero.repack(0);
  expectEmptySparse(sparse_zero);

  SparseDenseMap<uint32_t, Handle> sparse_partial;
  sparse_partial.set(1, Handle(10));
  sparse_partial.set(20, Handle(200));
  sparse_partial.repack(10);
  EXPECT_FALSE(sparse_partial.isDense());
  EXPECT_EQ(sparse_partial.size(), 1u);
  EXPECT_EQ(sparse_partial.get(1), Handle(10));
  EXPECT_FALSE(sparse_partial.contains(20));

  // Dense: partial prune + flip sparse, then repack(0).
  SparseDenseMap<uint32_t, Handle> dense_map;
  dense_map.beginDenseBuild();
  dense_map.set(1, Handle(11));
  dense_map.set(9, Handle(99));
  dense_map.repack(5);
  EXPECT_FALSE(dense_map.isDense());
  EXPECT_EQ(dense_map.size(), 1u);
  EXPECT_EQ(dense_map.get(1), Handle(11));
  EXPECT_FALSE(dense_map.contains(9));
  dense_map.repack(0);
  expectEmptySparse(dense_map);

  // Dense: set(k, empty) erases once; repack prunes & shrinks while staying
  // dense.
  SparseDenseMap<uint32_t, Handle> dense_shrink;
  dense_shrink.beginDenseBuild();
  for (uint32_t k : {0u, 1u, 2u, 3u, 7u}) {
    dense_shrink.set(k, Handle(10 + k));
  }
  EXPECT_EQ(dense_shrink.size(), 5u);
  dense_shrink.set(2, Handle());
  EXPECT_FALSE(dense_shrink.contains(2));
  EXPECT_EQ(dense_shrink.size(), 4u);
  dense_shrink.set(2, Handle());
  EXPECT_EQ(dense_shrink.size(), 4u);
  dense_shrink.repack(4);
  EXPECT_TRUE(dense_shrink.isDense());
  EXPECT_EQ(dense_shrink.size(), 3u);
  EXPECT_EQ(dense_shrink.memoryBytes(), 4u * sizeof(Handle));
  EXPECT_EQ(dense_shrink.get(0), Handle(10));
  EXPECT_EQ(dense_shrink.get(1), Handle(11));
  EXPECT_FALSE(dense_shrink.contains(2));
  EXPECT_EQ(dense_shrink.get(3), Handle(13));
  EXPECT_FALSE(dense_shrink.contains(7));

  // reserve(0) on sparse, smaller reserve on dense, exact OOB boundary
  // (key == dense_.size()), and pruning all dense keys.
  SparseDenseMap<uint32_t, Handle> zero_res;
  zero_res.reserve(0);
  expectEmptySparse(zero_res);

  SparseDenseMap<uint32_t, Handle> oob_dense;
  oob_dense.beginDenseBuild();
  oob_dense.reserve(16);
  oob_dense.reserve(4);
  oob_dense.set(5, Handle(55));
  oob_dense.set(7, Handle(77));
  EXPECT_EQ(oob_dense.size(), 2u);
  EXPECT_FALSE(oob_dense.contains(8));
  EXPECT_FALSE(oob_dense.get(8).isValid());
  EXPECT_EQ(oob_dense.erase(8), 0u);
  EXPECT_EQ(oob_dense.size(), 2u);
  oob_dense.repack(5);
  expectEmptySparse(oob_dense);
}

TEST(SparseDenseMapTest, NonSooValueTracksMemoryBytesAndClearsHeapStorage)
{
  auto checkNonSoo = [](auto map, uint32_t key, auto value, bool test_reserve) {
    EXPECT_EQ(map.memoryBytes(), 0u);
    if (test_reserve) {
      map.reserve(1);
      EXPECT_GT(map.memoryBytes(), 0u);
      map.clear();
      EXPECT_EQ(map.memoryBytes(), 0u);
    }
    map.set(key, std::move(value));
    EXPECT_GT(map.memoryBytes(), 0u);
    EXPECT_EQ(map.erase(key), 1u);
    EXPECT_TRUE(map.empty());
    EXPECT_GT(map.memoryBytes(), 0u);
    map.clear();
    EXPECT_EQ(map.memoryBytes(), 0u);
  };
  checkNonSoo(SparseDenseMap<uint32_t, LargeValue>{},
              3,
              LargeValue{.a = 1, .b = 2, .c = 3},
              true);
  checkNonSoo(
      SparseDenseMap<uint32_t, std::string>{}, 1, std::string("alpha"), false);
}

TEST(SparseDenseMapTest, MoveOperationsPreserveMovedFromInvariants)
{
  SparseDenseMap<uint32_t, Handle> src_dense;
  src_dense.beginDenseBuild();
  src_dense.set(0, Handle(10));
  src_dense.set(2, Handle(20));

  SparseDenseMap<uint32_t, Handle> dst_dense(std::move(src_dense));
  EXPECT_TRUE(dst_dense.isDense());
  EXPECT_EQ(dst_dense.size(), 2u);
  EXPECT_EQ(dst_dense.get(0), Handle(10));
  EXPECT_EQ(dst_dense.get(2), Handle(20));

  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  expectEmptySparse(src_dense);
  EXPECT_FALSE(src_dense.contains(0));
  src_dense.repack(10);
  expectEmptySparse(src_dense);
  src_dense.set(1, Handle(99));
  EXPECT_EQ(src_dense.size(), 1u);
  EXPECT_EQ(src_dense.get(1), Handle(99));
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  SparseDenseMap<uint32_t, Handle> src_sparse;
  src_sparse.set(4, Handle(40));
  src_sparse.set(9, Handle(90));

  dst_dense = std::move(src_sparse);
  EXPECT_FALSE(dst_dense.isDense());
  EXPECT_EQ(dst_dense.size(), 2u);
  EXPECT_EQ(dst_dense.get(4), Handle(40));
  EXPECT_EQ(dst_dense.get(9), Handle(90));
  EXPECT_FALSE(dst_dense.contains(0));

  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  expectEmptySparse(src_sparse);
  EXPECT_FALSE(src_sparse.contains(4));
  src_sparse.repack(10);
  expectEmptySparse(src_sparse);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
}

TEST(SparseDenseMapTest, RemapEmptyAllDeadSparseToSparseAndExactOobBoundaries)
{
  // Empty map remap(0) and all-dead dense map remap.
  SparseDenseMap<uint32_t, Handle> empty_map;
  remapDenseOnly(empty_map, {});
  expectEmptySparse(empty_map);

  SparseDenseMap<uint32_t, Handle> dead_dense;
  dead_dense.beginDenseBuild();
  dead_dense.set(0, Handle(1));
  dead_dense.set(2, Handle(3));
  remapDenseOnly(dead_dense, {1, 3});
  expectEmptySparse(dead_dense);

  // Sparse -> sparse remap, then remap(0) without invoking new_of_old.
  SparseDenseMap<uint32_t, Handle> map;
  map.set(2, Handle(20));
  map.set(15, Handle(150));
  map.set(19, Handle(190));
  map.remap(
      20,
      [](uint32_t k) { return k; },
      [](uint32_t old_k) -> std::optional<uint32_t> {
        if (old_k == 2) {
          return 5;
        }
        if (old_k == 15) {
          return 12;
        }
        return std::nullopt;
      });
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.size(), 2u);
  EXPECT_EQ(map.get(5), Handle(20));
  EXPECT_EQ(map.get(12), Handle(150));
  EXPECT_FALSE(map.contains(2));
  EXPECT_FALSE(map.contains(15));
  EXPECT_FALSE(map.contains(19));

  bool called = false;
  map.remap(
      0,
      [](uint32_t k) { return k; },
      [&](uint32_t) -> std::optional<uint32_t> {
        called = true;
        return std::nullopt;
      });
  EXPECT_FALSE(called);
  expectEmptySparse(map);

  // Sparse -> sparse and sparse -> dense drop exact new_key == new_total_keys.
  SparseDenseMap<uint32_t, Handle> sparse_stay;
  sparse_stay.set(1, Handle(10));
  sparse_stay.set(2, Handle(20));
  sparse_stay.remap(
      10,
      [](uint32_t k) { return k; },
      [](uint32_t old_k) -> std::optional<uint32_t> {
        return old_k == 1 ? 9u : 10u;
      });
  EXPECT_FALSE(sparse_stay.isDense());
  EXPECT_EQ(sparse_stay.size(), 1u);
  EXPECT_EQ(sparse_stay.get(9), Handle(10));
  EXPECT_FALSE(sparse_stay.contains(10));

  SparseDenseMap<uint32_t, Handle> sparse_to_dense;
  sparse_to_dense.set(1, Handle(10));
  sparse_to_dense.set(2, Handle(20));
  sparse_to_dense.remap(
      2,
      [](uint32_t k) { return k; },
      [](uint32_t old_k) -> std::optional<uint32_t> {
        return old_k == 1 ? 1u : 2u;
      });
  EXPECT_TRUE(sparse_to_dense.isDense());
  EXPECT_EQ(sparse_to_dense.size(), 1u);
  EXPECT_EQ(sparse_to_dense.get(1), Handle(10));
  EXPECT_FALSE(sparse_to_dense.contains(0));

  // Dense -> dense and dense -> sparse with exact old_idx == dense_.size().
  SparseDenseMap<uint32_t, Handle> dense_stay;
  dense_stay.beginDenseBuild();
  dense_stay.set(0, Handle(10));
  dense_stay.set(1, Handle(20));
  remapDenseOnly(dense_stay, {2, 1, 0});
  EXPECT_TRUE(dense_stay.isDense());
  EXPECT_EQ(dense_stay.size(), 2u);
  EXPECT_FALSE(dense_stay.contains(0));
  EXPECT_EQ(dense_stay.get(1), Handle(20));
  EXPECT_EQ(dense_stay.get(2), Handle(10));

  remapDenseOnly(dense_stay, {3, 4, 0, 2, 5, 6});
  EXPECT_FALSE(dense_stay.isDense());
  EXPECT_EQ(dense_stay.size(), 1u);
  EXPECT_EQ(dense_stay.get(3), Handle(10));
  EXPECT_FALSE(dense_stay.contains(0));
}

}  // namespace
}  // namespace syn::test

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

TEST(SparseDenseMapTest, EmptyMapAndStandardAliases)
{
  using Map = SparseDenseMap<uint32_t, Handle>;
  static_assert(std::is_same_v<Map::key_type, uint32_t>);
  static_assert(std::is_same_v<Map::mapped_type, Handle>);
  static_assert(std::is_same_v<Map::size_type, size_t>);

  Map map;
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.size(), 0u);
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.memoryBytes(), 0u);
  EXPECT_FALSE(map.contains(0));
  EXPECT_FALSE(map.get(0).isValid());
  EXPECT_EQ(map.erase(0), 0u);
  map.repack(10);
  EXPECT_EQ(map.memoryBytes(), 0u);
}

TEST(SparseDenseMapTest, ContainsEraseClearAndReserve)
{
  SparseDenseMap<uint32_t, Handle> map;
  map.reserve(8);
  EXPECT_FALSE(map.isDense());
  map.set(2, Handle(20));
  map.set(5, Handle(50));
  EXPECT_TRUE(map.contains(2));
  EXPECT_FALSE(map.contains(3));
  EXPECT_EQ(map.erase(3), 0u);
  EXPECT_EQ(map.erase(2), 1u);
  EXPECT_FALSE(map.contains(2));
  EXPECT_EQ(map.size(), 1u);

  map.clear();
  EXPECT_TRUE(map.empty());
  EXPECT_FALSE(map.isDense());
  EXPECT_FALSE(map.contains(5));
  EXPECT_EQ(map.memoryBytes(), 0u);

  // Same operations in dense mode.
  map.beginDenseBuild();
  map.reserve(16);
  EXPECT_TRUE(map.isDense());
  map.set(1, Handle(11));
  map.set(4, Handle(44));
  EXPECT_TRUE(map.contains(1));
  EXPECT_FALSE(map.contains(2));
  EXPECT_EQ(map.erase(1), 1u);
  EXPECT_EQ(map.erase(1), 0u);
  EXPECT_FALSE(map.contains(1));
  EXPECT_EQ(map.size(), 1u);

  map.clear();
  EXPECT_TRUE(map.empty());
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.memoryBytes(), 0u);
}

TEST(SparseDenseMapTest, BreakEvenScalesWithKeyAndValueSizes)
{
  // 32-bit key + 4-byte value: dense 4 B/key vs sparse 9 B/bucket (~12.86
  // B/entry) => threshold 28 / 90 = 14 / 45 (~31.11%).
  using Map32 = SparseDenseMap<uint32_t, Handle>;
  EXPECT_FALSE(Map32::shouldBeDense(0, 45));
  EXPECT_FALSE(Map32::shouldBeDense(14, 45));
  EXPECT_TRUE(Map32::shouldBeDense(15, 45));

  // 64-bit key + 4-byte value: dense 4 B/key vs sparse 17 B/bucket (~24.29
  // B/entry) => threshold 28 / 170 = 14 / 85 (~16.47%).
  using Map64 = SparseDenseMap<uint64_t, Handle>;
  EXPECT_FALSE(Map64::shouldBeDense(0, 85));
  EXPECT_FALSE(Map64::shouldBeDense(14, 85));
  EXPECT_TRUE(Map64::shouldBeDense(15, 85));
  // At 20% occupancy, 64-bit keys prefer dense while 32-bit keys stay sparse.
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

  // Dropping below the 14/45 threshold flips dense -> sparse on repack.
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
  EXPECT_TRUE(map.empty());
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.memoryBytes(), 0u);
}

TEST(SparseDenseMapTest, RepackShrinksExcessDenseCapacity)
{
  SparseDenseMap<uint32_t, Handle> map;
  map.beginDenseBuild();
  map.reserve(64);
  for (uint32_t i = 0; i < 5; ++i) {
    map.set(i, Handle(i + 1));
  }
  EXPECT_GE(map.memoryBytes(), 64u * sizeof(Handle));

  map.repack(13);
  EXPECT_TRUE(map.isDense());
  EXPECT_EQ(map.memoryBytes(), 13u * sizeof(Handle));
  for (uint32_t i = 0; i < 5; ++i) {
    EXPECT_EQ(map.get(i), Handle(i + 1));
  }
  EXPECT_FALSE(map.contains(12));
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

  // Remap keeping 2/2 live keys stays dense and reindexes to 0 and 1.
  const std::vector<uint32_t> dense_order = {3, 1};
  const std::vector<std::optional<uint32_t>> dense_map
      = {std::nullopt, 1, std::nullopt, 0};
  map.remap(
      dense_order.size(),
      [&](uint32_t new_k) { return dense_order[new_k]; },
      [&](uint32_t old_k) { return dense_map[old_k]; });
  EXPECT_TRUE(map.isDense());
  EXPECT_EQ(map.size(), 2u);
  EXPECT_EQ(map.get(0), Handle(30));
  EXPECT_EQ(map.get(1), Handle(10));

  // Remap keeping only 1/5 live keys flips dense -> sparse.
  const std::vector<uint32_t> sparse_order = {2, 3, 4, 1, 5};
  const std::vector<std::optional<uint32_t>> sparse_map
      = {std::nullopt, 3, 0, 1, 2, 4};
  map.remap(
      sparse_order.size(),
      [&](uint32_t new_k) { return sparse_order[new_k]; },
      [&](uint32_t old_k) { return sparse_map[old_k]; });
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.get(3), Handle(10));
  EXPECT_FALSE(map.contains(0));

  // Remap from sparse back to dense when surviving occupancy crosses threshold.
  const std::vector<uint32_t> back_order = {3, 0};
  const std::vector<std::optional<uint32_t>> back_map
      = {1, std::nullopt, std::nullopt, 0};
  map.remap(
      back_order.size(),
      [&](uint32_t new_k) { return back_order[new_k]; },
      [&](uint32_t old_k) { return back_map[old_k]; });
  EXPECT_TRUE(map.isDense());
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.get(0), Handle(10));
}

TEST(SparseDenseMapTest, RemapClearsSingleEntrySparseSooStorage)
{
  SparseDenseMap<uint64_t, Handle> map;
  map.set(6, Handle(0));
  ASSERT_FALSE(map.isDense());
  ASSERT_EQ(map.size(), 1u);
  ASSERT_EQ(map.get(6), Handle(0));

  // Key 6 dies while surviving keys compact onto indices 0..6 (so another key
  // lands at index 6). The single inline SOO sparse entry must be cleared
  // rather than leaked onto the new key at index 6.
  const std::vector<uint64_t> order = {0, 1, 2, 3, 4, 5, 7};
  const std::vector<std::optional<uint64_t>> old_to_new
      = {0, 1, 2, 3, 4, 5, std::nullopt, 6};
  map.remap(
      order.size(),
      [&](uint64_t new_k) { return order[new_k]; },
      [&](uint64_t old_k) { return old_to_new[old_k]; });
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.size(), 0u);
  EXPECT_FALSE(map.contains(6));
  EXPECT_EQ(map.memoryBytes(), 0u);
}

TEST(SparseDenseMapTest, RepackPrunesOutOfRangeKeysAndZeroTotalKeys)
{
  // Sparse map whose entries are all >= total_keys clears to 0 heap bytes.
  SparseDenseMap<uint32_t, Handle> sparse_all_oob;
  sparse_all_oob.set(5, Handle(50));
  sparse_all_oob.set(6, Handle(60));
  sparse_all_oob.repack(2);
  EXPECT_TRUE(sparse_all_oob.empty());
  EXPECT_FALSE(sparse_all_oob.isDense());
  EXPECT_EQ(sparse_all_oob.memoryBytes(), 0u);

  // repack(0) on a non-empty sparse map clears cleanly.
  SparseDenseMap<uint32_t, Handle> sparse_zero;
  sparse_zero.set(0, Handle(1));
  sparse_zero.repack(0);
  EXPECT_TRUE(sparse_zero.empty());
  EXPECT_FALSE(sparse_zero.isDense());
  EXPECT_EQ(sparse_zero.memoryBytes(), 0u);

  // Staying sparse prunes keys >= total_keys consistently with dense mode.
  SparseDenseMap<uint32_t, Handle> sparse_partial;
  sparse_partial.set(1, Handle(10));
  sparse_partial.set(20, Handle(200));
  sparse_partial.repack(10);
  EXPECT_FALSE(sparse_partial.isDense());
  EXPECT_EQ(sparse_partial.size(), 1u);
  EXPECT_EQ(sparse_partial.get(1), Handle(10));
  EXPECT_FALSE(sparse_partial.contains(20));

  // Dense map repack(0) and repack(smaller) prune keys >= total_keys cleanly.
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
  EXPECT_TRUE(dense_map.empty());
  EXPECT_FALSE(dense_map.isDense());
  EXPECT_EQ(dense_map.memoryBytes(), 0u);
}

TEST(SparseDenseMapTest, OverwriteExistingKeyDoesNotChangeSize)
{
  SparseDenseMap<uint32_t, Handle> map;
  map.set(3, Handle(30));
  map.set(3, Handle(31));
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.get(3), Handle(31));

  map.repack(4);
  ASSERT_FALSE(map.isDense());
  map.repack(2);
  EXPECT_TRUE(map.empty());

  map.beginDenseBuild();
  map.set(2, Handle(20));
  map.set(2, Handle(21));
  EXPECT_EQ(map.size(), 1u);
  EXPECT_EQ(map.get(2), Handle(21));
}

TEST(SparseDenseMapTest, BeginDenseBuildReleasesPriorSparseAllocation)
{
  SparseDenseMap<uint32_t, Handle> map;
  map.reserve(64);
  EXPECT_GT(map.memoryBytes(), 0u);
  map.beginDenseBuild();
  EXPECT_TRUE(map.isDense());
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.memoryBytes(), 0u);
}

TEST(SparseDenseMapTest, RemapEmptyAndAllDeadDenseMaps)
{
  SparseDenseMap<uint32_t, Handle> empty_map;
  empty_map.remap(
      0,
      [](uint32_t k) { return k; },
      [](uint32_t) -> std::optional<uint32_t> { return std::nullopt; });
  EXPECT_TRUE(empty_map.empty());
  EXPECT_EQ(empty_map.memoryBytes(), 0u);

  SparseDenseMap<uint32_t, Handle> dense_map;
  dense_map.beginDenseBuild();
  dense_map.set(0, Handle(1));
  dense_map.set(2, Handle(3));
  const std::vector<uint32_t> only_unnamed = {1, 3};
  dense_map.remap(
      only_unnamed.size(),
      [&](uint32_t new_k) { return only_unnamed[new_k]; },
      [](uint32_t) -> std::optional<uint32_t> { return std::nullopt; });
  EXPECT_TRUE(dense_map.empty());
  EXPECT_FALSE(dense_map.isDense());
  EXPECT_EQ(dense_map.memoryBytes(), 0u);
}

struct LargeValue
{
  uint64_t a = 0;
  uint64_t b = 0;
  uint64_t c = 0;

  constexpr bool operator==(const LargeValue&) const = default;
};
static_assert(sizeof(LargeValue) == 24);

TEST(SparseDenseMapTest, NonSooValueTracksMemoryBytesAndClearsHeapStorage)
{
  // LargeValue (24 B) and std::string exceed Abseil's inline SOO slot limit.
  SparseDenseMap<uint32_t, LargeValue> large_map;
  EXPECT_EQ(large_map.memoryBytes(), 0u);
  large_map.reserve(1);
  EXPECT_GT(large_map.memoryBytes(), 0u);
  large_map.clear();
  EXPECT_EQ(large_map.memoryBytes(), 0u);

  large_map.set(3, LargeValue{.a = 1, .b = 2, .c = 3});
  EXPECT_GT(large_map.memoryBytes(), 0u);
  EXPECT_EQ(large_map.erase(3), 1u);
  EXPECT_TRUE(large_map.empty());
  EXPECT_GT(large_map.memoryBytes(), 0u);
  large_map.clear();
  EXPECT_EQ(large_map.memoryBytes(), 0u);

  SparseDenseMap<uint32_t, std::string> str_map;
  EXPECT_EQ(str_map.memoryBytes(), 0u);
  str_map.set(1, "alpha");
  EXPECT_GT(str_map.memoryBytes(), 0u);
  EXPECT_EQ(str_map.erase(1), 1u);
  EXPECT_GT(str_map.memoryBytes(), 0u);
  str_map.clear();
  EXPECT_EQ(str_map.memoryBytes(), 0u);
}

TEST(SparseDenseMapTest, RepackTrimsExcessSparseCapacity)
{
  // Oversized reserve followed by 1 live entry shrinks back to inline SOO.
  SparseDenseMap<uint32_t, Handle> reserved_map;
  reserved_map.reserve(1000);
  reserved_map.set(7, Handle(70));
  const size_t before_reserve_trim = reserved_map.memoryBytes();
  EXPECT_GT(before_reserve_trim, 0u);
  reserved_map.repack(100);
  EXPECT_FALSE(reserved_map.isDense());
  EXPECT_EQ(reserved_map.size(), 1u);
  EXPECT_EQ(reserved_map.get(7), Handle(70));
  EXPECT_LT(reserved_map.memoryBytes(), before_reserve_trim);

  // Bulk insert + erase shrinks excess sparse buckets and stays stable on
  // repeated repack().
  SparseDenseMap<uint32_t, Handle> map;
  for (uint32_t i = 0; i < 500; ++i) {
    map.set(i, Handle(i + 1));
  }
  for (uint32_t i = 5; i < 500; ++i) {
    EXPECT_EQ(map.erase(i), 1u);
  }
  EXPECT_EQ(map.size(), 5u);
  const size_t before_shrink = map.memoryBytes();
  map.repack(500);
  EXPECT_FALSE(map.isDense());
  EXPECT_EQ(map.size(), 5u);
  const size_t after_shrink = map.memoryBytes();
  EXPECT_LT(after_shrink, before_shrink);
  for (uint32_t i = 0; i < 5; ++i) {
    EXPECT_EQ(map.get(i), Handle(i + 1));
  }
  map.repack(500);
  EXPECT_EQ(map.memoryBytes(), after_shrink);
}

TEST(SparseDenseMapTest, MoveOperationsPreserveMovedFromInvariants)
{
  // Move-construct from dense map.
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
  EXPECT_TRUE(src_dense.empty());
  EXPECT_EQ(src_dense.size(), 0u);
  EXPECT_FALSE(src_dense.isDense());
  EXPECT_FALSE(src_dense.contains(0));
  EXPECT_EQ(src_dense.memoryBytes(), 0u);
  src_dense.repack(10);
  EXPECT_TRUE(src_dense.empty());
  EXPECT_EQ(src_dense.memoryBytes(), 0u);
  src_dense.set(1, Handle(99));
  EXPECT_EQ(src_dense.size(), 1u);
  EXPECT_EQ(src_dense.get(1), Handle(99));
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  // Move-assign sparse map into a non-empty dense map.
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
  EXPECT_TRUE(src_sparse.empty());
  EXPECT_EQ(src_sparse.size(), 0u);
  EXPECT_FALSE(src_sparse.isDense());
  EXPECT_FALSE(src_sparse.contains(4));
  EXPECT_EQ(src_sparse.memoryBytes(), 0u);
  src_sparse.repack(10);
  EXPECT_TRUE(src_sparse.empty());
  EXPECT_EQ(src_sparse.memoryBytes(), 0u);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
}

TEST(SparseDenseMapTest, RemapSparseToSparseAndZeroTotalKeys)
{
  SparseDenseMap<uint32_t, Handle> map;
  map.set(2, Handle(20));
  map.set(15, Handle(150));
  map.set(19, Handle(190));  // removed by remap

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

  // remap(0, ...) clears immediately without calling new_of_old.
  bool called = false;
  map.remap(
      0,
      [](uint32_t k) { return k; },
      [&](uint32_t) -> std::optional<uint32_t> {
        called = true;
        return std::nullopt;
      });
  EXPECT_FALSE(called);
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.memoryBytes(), 0u);
}

TEST(SparseDenseMapTest, DenseToDenseShrinkAndSetEmptyErases)
{
  SparseDenseMap<uint32_t, Handle> map;
  map.beginDenseBuild();
  map.set(0, Handle(10));
  map.set(1, Handle(11));
  map.set(2, Handle(12));
  map.set(3, Handle(13));
  map.set(7, Handle(17));
  EXPECT_EQ(map.size(), 5u);

  // set(k, Value{}) erases in dense mode and decrements size once.
  map.set(2, Handle());
  EXPECT_FALSE(map.contains(2));
  EXPECT_EQ(map.size(), 4u);
  map.set(2, Handle());
  EXPECT_EQ(map.size(), 4u);

  // Repack to 4 keys prunes key 7, stays dense (3/4 > 31.1%), updates size,
  // and shrinks capacity to 4 slots.
  map.repack(4);
  EXPECT_TRUE(map.isDense());
  EXPECT_EQ(map.size(), 3u);
  EXPECT_EQ(map.memoryBytes(), 4u * sizeof(Handle));
  EXPECT_EQ(map.get(0), Handle(10));
  EXPECT_EQ(map.get(1), Handle(11));
  EXPECT_FALSE(map.contains(2));
  EXPECT_EQ(map.get(3), Handle(13));
  EXPECT_FALSE(map.contains(7));
}

}  // namespace
}  // namespace syn::test

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Adaptive unsigned-keyed map switching between a sparse flat_hash_map and a
// dense vector at explicit repack() / remap() boundaries.

#pragma once

#include <algorithm>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>  // IWYU pragma: keep (used in asserts)
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"

namespace syn {

// Integer-keyed map that switches between sparse hash storage and dense vector
// storage only inside repack() and remap(). A default-constructed `Value{}`
// represents an absent entry (so dense slots stay sizeof(Value) bytes). Reads
// via get() and contains() are lock-free when no writer is active;
// default-constructed, cleared, and repacked-empty maps hold zero heap bytes.
// Iteration is intentionally omitted to prevent hash-order non-determinism
// between sparse and dense modes.
template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
class SparseDenseMap
{
 public:
  using key_type = Key;
  using mapped_type = Value;
  using size_type = size_t;

  SparseDenseMap() = default;
  SparseDenseMap(const SparseDenseMap&) = default;
  SparseDenseMap& operator=(const SparseDenseMap&) = default;
  SparseDenseMap(SparseDenseMap&& other) noexcept(
      std::is_nothrow_move_constructible_v<std::vector<Value>>
      && std::is_nothrow_move_constructible_v<absl::flat_hash_map<Key, Value>>
      && std::is_nothrow_move_assignable_v<absl::flat_hash_map<Key, Value>>)
      : dense_(std::move(other.dense_)),
        sparse_(std::move(other.sparse_)),
        size_(std::exchange(other.size_, 0)),
        dense_mode_(std::exchange(other.dense_mode_, false))
  {
    other.sparse_ = {};
  }
  SparseDenseMap& operator=(SparseDenseMap&& other) noexcept(
      std::is_nothrow_move_assignable_v<std::vector<Value>>
      && std::is_nothrow_move_assignable_v<absl::flat_hash_map<Key, Value>>)
  {
    if (this != &other) {
      dense_ = std::move(other.dense_);
      sparse_ = std::move(other.sparse_);
      size_ = std::exchange(other.size_, 0);
      dense_mode_ = std::exchange(other.dense_mode_, false);
      std::vector<Value>().swap(other.dense_);
      other.sparse_ = {};
    }
    return *this;
  }

  // True when dense vector storage uses less memory than sparse map storage
  // for `count` present entries over a key universe of `total_keys`.
  static constexpr bool shouldBeDense(size_type count, size_type total_keys);

  // Returns the stored value for `key`, or `Value{}` if absent.
  Value get(Key key) const;
  // True if a non-empty entry is stored for `key`.
  bool contains(Key key) const;

  bool empty() const { return size_ == 0; }
  size_type size() const { return size_; }
  bool isDense() const { return dense_mode_; }

  // Stages writes directly in the dense vector (must be called while empty).
  void beginDenseBuild();
  // Pre-allocates capacity in the active representation (dense or sparse).
  void reserve(size_type capacity);
  // Stores `value` at `key`, or erases the entry when `value == Value{}`.
  void set(Key key, Value value);
  // Removes the entry for `key`, returning 1 if removed or 0 if absent.
  size_type erase(Key key);
  // Removes all entries and releases all heap storage (resets to sparse mode).
  void clear();

  // Converts between sparse and dense storage and trims excess capacity.
  void repack(size_type total_keys);
  // Rebuilds storage for `new_total_keys` surviving keys after compaction.
  // `old_of_new(new_key)` and `new_of_old(old_key)` must be mutual inverses
  // (a bijection between surviving old keys and [0, new_total_keys), with
  // removed old keys mapping to std::nullopt).
  template <typename OldOfNew, typename NewOfOld>
  void remap(size_type new_total_keys,
             OldOfNew&& old_of_new,
             NewOfOld&& new_of_old);
  // Heap bytes currently allocated by this map (0 when default-constructed,
  // cleared, or repacked empty).
  size_type memoryBytes() const;

 private:
  static constexpr size_type kSparseBucketBytes
      = sizeof(std::pair<const Key, Value>) + 1;

  // Bucket count of a default-constructed sparse map (1 when Abseil enables
  // inline SOO storage for (Key, Value), 0 otherwise).
  static size_type emptySparseBuckets()
  {
    return absl::flat_hash_map<Key, Value>().bucket_count();
  }

  void repackToDense(size_type total_keys);
  void repackToSparse(size_type total_keys);
  template <typename NewOfOld>
  void remapFromSparse(size_type new_total_keys, NewOfOld&& new_of_old);
  template <typename OldOfNew>
  void remapFromDense(size_type new_total_keys, OldOfNew&& old_of_new);

  std::vector<Value> dense_;
  absl::flat_hash_map<Key, Value> sparse_;
  size_type size_ = 0;
  bool dense_mode_ = false;
};

// Inline definitions.

// Memory break-even between dense vector<Value> and sparse
// absl::flat_hash_map<Key, Value>:
//   - Dense: sizeof(Value) bytes per key in [0, total_keys).
//   - Sparse: kSparseBucketBytes (sizeof(pair<const Key, Value>) + 1 control
//     byte) per bucket. At ~70% average load factor (max 7/8 = 87.5%, halving
//     on rehash), each stored entry costs kSparseBucketBytes * 10 / 7 bytes.
// Dense therefore uses less memory when:
//   total_keys * sizeof(Value) * 7 < count * kSparseBucketBytes * 10
// (e.g. > 31.1% for 32-bit Key + 4-byte Value, and > 16.5% for 64-bit Key +
// 4-byte Value).
template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
constexpr bool SparseDenseMap<Key, Value>::shouldBeDense(size_type count,
                                                         size_type total_keys)
{
  return count > 0
         && static_cast<uint64_t>(count) * (kSparseBucketBytes * 10u)
                > static_cast<uint64_t>(total_keys) * (sizeof(Value) * 7u);
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline Value SparseDenseMap<Key, Value>::get(Key key) const
{
  if (dense_mode_) {
    const size_type idx = static_cast<size_type>(key);
    return idx < dense_.size() ? dense_[idx] : Value{};
  }
  if (sparse_.empty()) {
    return Value{};
  }
  const auto it = sparse_.find(key);
  return it != sparse_.end() ? it->second : Value{};
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline bool SparseDenseMap<Key, Value>::contains(Key key) const
{
  if (dense_mode_) {
    const size_type idx = static_cast<size_type>(key);
    return idx < dense_.size() && !(dense_[idx] == Value{});
  }
  return !sparse_.empty() && sparse_.contains(key);
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline void SparseDenseMap<Key, Value>::beginDenseBuild()
{
  assert(size_ == 0 && sparse_.empty());
  clear();
  dense_mode_ = true;
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline void SparseDenseMap<Key, Value>::reserve(size_type capacity)
{
  if (dense_mode_) {
    if (dense_.capacity() < capacity) {
      dense_.reserve(capacity);
    }
  } else if (capacity > 0) {
    sparse_.reserve(capacity);
  }
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline SparseDenseMap<Key, Value>::size_type SparseDenseMap<Key, Value>::erase(
    Key key)
{
  if (dense_mode_) {
    const size_type idx = static_cast<size_type>(key);
    if (idx < dense_.size() && !(dense_[idx] == Value{})) {
      dense_[idx] = Value{};
      --size_;
      return 1;
    }
    return 0;
  }
  if (sparse_.erase(key) > 0) {
    --size_;
    return 1;
  }
  return 0;
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline void SparseDenseMap<Key, Value>::set(Key key, Value value)
{
  const Value empty_val{};
  if (value == empty_val) {
    erase(key);
    return;
  }
  if (dense_mode_) {
    const size_type idx = static_cast<size_type>(key);
    assert(idx < std::numeric_limits<size_type>::max());
    const size_type needed = idx + 1;
    if (needed > dense_.size()) {
      if (needed > dense_.capacity()) {
        dense_.reserve(std::max<size_type>(
            needed, std::max<size_type>(64, dense_.capacity() * 2)));
      }
      dense_.resize(needed);
    }
    if (dense_[idx] == empty_val) {
      ++size_;
    }
    dense_[idx] = std::move(value);
    return;
  }
  const auto [it, inserted] = sparse_.try_emplace(key, std::move(value));
  if (inserted) {
    ++size_;
  } else {
    it->second = std::move(value);
  }
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline void SparseDenseMap<Key, Value>::clear()
{
  if (dense_.capacity() > 0) {
    std::vector<Value>().swap(dense_);
  }
  if (!sparse_.empty() || sparse_.bucket_count() > emptySparseBuckets()) {
    absl::flat_hash_map<Key, Value>().swap(sparse_);
  }
  size_ = 0;
  dense_mode_ = false;
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline void SparseDenseMap<Key, Value>::repackToDense(size_type total_keys)
{
  const Value empty_val{};
  if (dense_mode_) {
    if (dense_.capacity() == total_keys && dense_.size() <= total_keys) {
      dense_.resize(total_keys);
      return;
    }
    std::vector<Value> next(total_keys);
    const size_type copy_count = std::min(dense_.size(), total_keys);
    std::move(dense_.begin(),
              dense_.begin() + static_cast<std::ptrdiff_t>(copy_count),
              next.begin());
    dense_ = std::move(next);
    return;
  }
  std::vector<Value> next(total_keys);
  size_type kept = 0;
  for (auto& [key, val] : sparse_) {
    const size_type idx = static_cast<size_type>(key);
    if (idx < total_keys && !(val == empty_val)) {
      next[idx] = std::move(val);
      ++kept;
    }
  }
  if (kept == 0) {
    clear();
    return;
  }
  dense_ = std::move(next);
  absl::flat_hash_map<Key, Value>().swap(sparse_);
  size_ = kept;
  dense_mode_ = true;
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline void SparseDenseMap<Key, Value>::repackToSparse(size_type total_keys)
{
  const Value empty_val{};
  absl::flat_hash_map<Key, Value> next;
  next.reserve(size_);
  const size_type limit = std::min(dense_.size(), total_keys);
  for (size_type i = 0; i < limit; ++i) {
    if (!(dense_[i] == empty_val)) {
      next.emplace(static_cast<Key>(i), std::move(dense_[i]));
    }
  }
  sparse_ = std::move(next);
  std::vector<Value>().swap(dense_);
  size_ = sparse_.size();
  dense_mode_ = false;
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline void SparseDenseMap<Key, Value>::repack(size_type total_keys)
{
  if (size_ == 0 || total_keys == 0) {
    clear();
    return;
  }
  const Value empty_val{};
  if (dense_mode_) {
    if (dense_.size() > total_keys) {
      size_type kept = 0;
      for (size_type i = 0; i < total_keys; ++i) {
        if (!(dense_[i] == empty_val)) {
          ++kept;
        }
      }
      size_ = kept;
    }
    if (size_ == 0) {
      clear();
      return;
    }
    if (shouldBeDense(size_, total_keys)) {
      repackToDense(total_keys);
    } else {
      repackToSparse(total_keys);
    }
    return;
  }
  size_type kept = 0;
  for (const auto& [key, val] : sparse_) {
    if (static_cast<size_type>(key) < total_keys && !(val == empty_val)) {
      ++kept;
    }
  }
  if (kept == 0) {
    clear();
    return;
  }
  if (shouldBeDense(kept, total_keys)) {
    repackToDense(total_keys);
    return;
  }
  if (kept < sparse_.size()) {
    absl::flat_hash_map<Key, Value> next;
    next.reserve(kept);
    for (auto& [key, val] : sparse_) {
      if (static_cast<size_type>(key) < total_keys && !(val == empty_val)) {
        next.emplace(key, std::move(val));
      }
    }
    sparse_ = std::move(next);
    size_ = sparse_.size();
  } else {
    const size_type buckets = sparse_.bucket_count();
    if (buckets > 1 && (kept <= 1 || kept < (buckets / 2) * 7 / 8)) {
      sparse_.rehash(0);
    }
  }
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
template <typename NewOfOld>
inline void SparseDenseMap<Key, Value>::remapFromSparse(
    size_type new_total_keys,
    NewOfOld&& new_of_old)
{
  const Value empty_val{};
  size_type live = 0;
  for (const auto& [old_key, val] : sparse_) {
    if (!(val == empty_val)) {
      if (const std::optional<Key> new_key = new_of_old(old_key);
          new_key.has_value()
          && static_cast<size_type>(*new_key) < new_total_keys) {
        ++live;
      }
    }
  }
  if (live == 0) {
    clear();
    return;
  }
  if (shouldBeDense(live, new_total_keys)) {
    std::vector<Value> next(new_total_keys);
    size_type kept = 0;
    for (auto& [old_key, val] : sparse_) {
      if (!(val == empty_val)) {
        if (const std::optional<Key> new_key = new_of_old(old_key);
            new_key.has_value()
            && static_cast<size_type>(*new_key) < new_total_keys) {
          const size_type idx = static_cast<size_type>(*new_key);
          assert(next[idx] == empty_val
                 && "remap(): new_of_old must be injective on surviving keys");
          next[idx] = std::move(val);
          ++kept;
        }
      }
    }
    dense_ = std::move(next);
    absl::flat_hash_map<Key, Value>().swap(sparse_);
    size_ = kept;
    dense_mode_ = true;
    return;
  }
  absl::flat_hash_map<Key, Value> next;
  next.reserve(live);
  for (auto& [old_key, val] : sparse_) {
    if (!(val == empty_val)) {
      if (const std::optional<Key> new_key = new_of_old(old_key);
          new_key.has_value()
          && static_cast<size_type>(*new_key) < new_total_keys) {
        [[maybe_unused]] const bool inserted
            = next.emplace(*new_key, std::move(val)).second;
        assert(inserted
               && "remap(): new_of_old must be injective on surviving keys");
      }
    }
  }
  sparse_ = std::move(next);
  size_ = sparse_.size();
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
template <typename OldOfNew>
inline void SparseDenseMap<Key, Value>::remapFromDense(size_type new_total_keys,
                                                       OldOfNew&& old_of_new)
{
  assert(new_total_keys == 0
         || new_total_keys - 1 <= std::numeric_limits<Key>::max());
  const Value empty_val{};
  const size_type dense_size = dense_.size();
  size_type live = 0;
  for (size_type i = 0; i < new_total_keys; ++i) {
    const size_type old_idx
        = static_cast<size_type>(old_of_new(static_cast<Key>(i)));
    if (old_idx < dense_size && !(dense_[old_idx] == empty_val)) {
      ++live;
    }
  }
  if (live == 0) {
    clear();
    return;
  }
  if (shouldBeDense(live, new_total_keys)) {
    std::vector<Value> next(new_total_keys);
    for (size_type i = 0; i < new_total_keys; ++i) {
      const size_type old_idx
          = static_cast<size_type>(old_of_new(static_cast<Key>(i)));
      if (old_idx < dense_size) {
        next[i] = std::move(dense_[old_idx]);
      }
    }
    dense_ = std::move(next);
    size_ = live;
    return;
  }
  absl::flat_hash_map<Key, Value> next;
  next.reserve(live);
  for (size_type i = 0; i < new_total_keys; ++i) {
    const size_type old_idx
        = static_cast<size_type>(old_of_new(static_cast<Key>(i)));
    if (old_idx < dense_size && !(dense_[old_idx] == empty_val)) {
      next.emplace(static_cast<Key>(i), std::move(dense_[old_idx]));
    }
  }
  sparse_ = std::move(next);
  std::vector<Value>().swap(dense_);
  size_ = sparse_.size();
  dense_mode_ = false;
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
template <typename OldOfNew, typename NewOfOld>
inline void SparseDenseMap<Key, Value>::remap(size_type new_total_keys,
                                              OldOfNew&& old_of_new,
                                              NewOfOld&& new_of_old)
{
  if (size_ == 0 || new_total_keys == 0) {
    clear();
    return;
  }
  if (!dense_mode_) {
    remapFromSparse(new_total_keys, std::forward<NewOfOld>(new_of_old));
  } else {
    remapFromDense(new_total_keys, std::forward<OldOfNew>(old_of_new));
  }
}

template <std::unsigned_integral Key, typename Value>
  requires std::regular<Value>
inline SparseDenseMap<Key, Value>::size_type
SparseDenseMap<Key, Value>::memoryBytes() const
{
  const size_type buckets = sparse_.bucket_count();
  const size_type sparse_bytes
      = buckets > emptySparseBuckets() ? buckets * kSparseBucketBytes : 0;
  return dense_.capacity() * sizeof(Value) + sparse_bytes;
}

}  // namespace syn

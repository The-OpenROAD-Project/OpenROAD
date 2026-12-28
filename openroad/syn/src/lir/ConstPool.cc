// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/ConstPool.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>  // IWYU pragma: keep (used in asserts)
#include <limits>    // IWYU pragma: keep (used in asserts)
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include "absl/container/inlined_vector.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Ids.h"
#include "utl/Logger.h"

namespace syn::lir {
namespace {

using WordBuffer = absl::InlinedVector<uint64_t, 4>;

// Clears the bits above the width in both planes of `words` and clears `bits`
// wherever `x_mask` is set (an unknown bit is always (0, 1)).
void normalize(int width, uint64_t* words)
{
  const int n = constNumWords(width);
  if (n == 0) {
    return;
  }
  const uint64_t mask = constLastWordMask(width);
  words[n - 1] &= mask;
  words[2 * n - 1] &= mask;
  for (int i = 0; i < n; ++i) {
    words[i] &= ~words[n + i];
  }
}

}  // namespace

// ConstPool ------------------------------------------------------------------

bool ConstPool::Key::operator==(const Key& other) const
{
  const size_t count = 2 * static_cast<size_t>(constNumWords(width));
  return width == other.width
         && (count == 0
             || std::memcmp(words, other.words, count * sizeof(uint64_t)) == 0);
}

ConstId ConstPool::intern(int width,
                          std::span<const uint64_t> bits,
                          std::span<const uint64_t> x_mask)
{
  assert(width >= 0);
  const int n = constNumWords(width);
  assert(std::ssize(bits) == n && std::ssize(x_mask) == n);
  WordBuffer words(2 * static_cast<size_t>(n));
  std::copy(bits.begin(), bits.begin() + n, words.begin());
  std::copy(x_mask.begin(), x_mask.begin() + n, words.begin() + n);
  normalize(width, words.data());
  return internNormalized(width, words.data());
}

ConstId ConstPool::internUint(int width, uint64_t value)
{
  assert(width >= 0);
  const int n = constNumWords(width);
  WordBuffer words(2 * static_cast<size_t>(n), 0);
  if (n > 0) {
    // Clear bits of `value` above `width`; `x_mask` and upper words are 0.
    words[0] = width < 64 ? (value & constLastWordMask(width)) : value;
  }
  return internNormalized(width, words.data());
}

ConstId ConstPool::internFill(int width, LogicValue value)
{
  assert(width >= 0);
  const int n = constNumWords(width);
  const uint8_t v = static_cast<uint8_t>(value);
  WordBuffer words(2 * static_cast<size_t>(n));
  std::fill(words.begin(), words.begin() + n, (v & 1u) ? ~uint64_t{0} : 0);
  std::fill(words.begin() + n, words.end(), (v & 2u) ? ~uint64_t{0} : 0);
  normalize(width, words.data());
  return internNormalized(width, words.data());
}

absl::StatusOr<ConstId> ConstPool::internBitString(std::string_view msb_first)
{
  assert(msb_first.size()
         <= static_cast<size_t>(std::numeric_limits<int>::max()));
  const int width = static_cast<int>(msb_first.size());
  const int n = constNumWords(width);
  WordBuffer words(2 * static_cast<size_t>(n), 0);
  for (int i = 0; i < width; ++i) {
    uint64_t a = 0;
    uint64_t b = 0;
    switch (msb_first[width - 1 - i]) {
      case '0':
        break;
      case '1':
        a = 1;
        break;
      case 'x':
      case 'X':
        b = 1;
        break;
      case 'z':
      case 'Z':
        return absl::InvalidArgumentError(
            absl::StrCat("z is not a constant value in '",
                         msb_first,
                         "' (high-Z is modeled with kTriNet/kTriDrive)"));
      default:
        return absl::InvalidArgumentError(
            absl::StrCat("invalid binary digit in '", msb_first, "'"));
    }
    const uint32_t shift = static_cast<uint32_t>(i % 64);
    words[i / 64] |= a << shift;
    words[n + i / 64] |= b << shift;
  }
  const ConstId id = internNormalized(width, words.data());
  if (!id.isValid()) {
    return absl::FailedPreconditionError(
        "constant pool is read-only: cannot add a new constant");
  }
  return id;
}

ConstId ConstPool::lookup(const Key& key) const
{
  const auto it = index_.find(key);
  return it != index_.end() ? it->second : ConstId();
}

ConstView ConstPool::viewAt(ConstId id) const
{
  assert(id.rawIndex() < entries_.size());
  const Key& key = entries_[id.rawIndex()];
  return ConstView(key.width, key.words);
}

const uint64_t* ConstPool::store(const uint64_t* words, size_t count)
{
  if (count == 0) {
    return nullptr;
  }
  if (count > kChunkWords / 4) {
    // Large constants get a chunk of their own and leave the current one open.
    auto chunk = std::make_unique<uint64_t[]>(count);
    std::memcpy(chunk.get(), words, count * sizeof(uint64_t));
    const uint64_t* stored = chunk.get();
    chunks_.insert(chunks_.end() - (chunks_.empty() ? 0 : 1), std::move(chunk));
    chunk_words_ += count;
    return stored;
  }
  if (chunks_.empty() || chunk_used_ + count > kChunkWords) {
    chunks_.push_back(std::make_unique<uint64_t[]>(kChunkWords));
    chunk_used_ = 0;
    chunk_words_ += kChunkWords;
  }
  uint64_t* destination = chunks_.back().get() + chunk_used_;
  std::memcpy(destination, words, count * sizeof(uint64_t));
  chunk_used_ += count;
  return destination;
}

ConstId ConstPool::internUnlocked(const Key& key)
{
  if (const ConstId id = lookup(key); id.isValid()) {
    return id;
  }
  const uint32_t raw_id = static_cast<uint32_t>(entries_.size());
  if (raw_id == ConstId::kInvalidValue) [[unlikely]] {
    logger_->error(
        utl::SYN, 1102, "The constant pool is full ({} constants).", raw_id);
  }
  // `key` may point into the caller's buffer; the index keeps a copy that
  // points into the pool.
  const Key stored{
      .width = key.width,
      .words
      = store(key.words, 2 * static_cast<size_t>(constNumWords(key.width))),
  };
  const ConstId id(raw_id);
  entries_.push_back(stored);
  index_.emplace(stored, id);
  return id;
}

ConstId ConstPool::internNormalized(int width, const uint64_t* words)
{
  const Key key{.width = width, .words = words};
  if (isReadOnly()) {
    return lookup(key);  // invalid if new: callers check
  }
  absl::MutexLockMaybe lock(lockIfConcurrent());
  return internUnlocked(key);
}

ConstView ConstPool::get(ConstId id) const
{
  assert(id.isValid());
  absl::MutexLockMaybe lock(lockIfConcurrent());
  return viewAt(id);
}

size_t ConstPool::size() const
{
  absl::MutexLockMaybe lock(lockIfConcurrent());
  return count();
}

size_t ConstPool::memoryBytes() const
{
  absl::MutexLock lock(mutex_);
  return chunk_words_ * sizeof(uint64_t) + entries_.capacity() * sizeof(Key)
         + chunks_.capacity() * sizeof(std::unique_ptr<uint64_t[]>)
         + index_.capacity() * (sizeof(std::pair<Key, ConstId>) + 1);
}

}  // namespace syn::lir

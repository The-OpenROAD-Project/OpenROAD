// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Bit provenance through L-IR wiring ops.
//
// Wiring ops (kSlice, kConcat, kReplicate, kZext, kSext) only permute, slice,
// repeat, or extend bits without computing new logic. This header looks
// through chains of wiring ops to recover the underlying bit drivers (BitRef)
// or contiguous bit runs (WireSegment); opaque kBuf is not a wiring op and
// stops traversal.
//
// Representation: a value is an LSB-first list of WireSegments. For example,
// {a[5:3], 2'b00, b[0], b[0]} is represented as:
//   [WireSegment(b, 0, 1, 2), WireSegment::zero(2), WireSegment(a, 3, 3)]
//
// Usage:
//   - Look up one bit without allocating: resolveWiringBit().
//   - Query many bits or objects in a module: build a WiringIndex once, then
//     call resolveBit() for a single bit's driver, forEachSegment() to iterate
//     any live object's segments, or segments() for the precomputed span of an
//     expanded wiring object.
//   - Build, slice, or index coalesced segment lists directly:
//     appendSegment(), appendSegmentRange(), segmentBit().

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <span>
#include <vector>

#include "absl/base/attributes.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/Op.h"
#include "syn/utils/SparseDenseMap.h"

namespace syn::lir {

// Value types.

// A contiguous slice repeated `repeat` times: `repeat` consecutive copies of
// `src[lsb + width - 1 : lsb]`, so local bit `k` (0 <= k < bits()) maps to
// `src[lsb + k % width]`. An invalid `src` represents constant 0 bits and is
// normalized to lsb = 0, repeat = 1, and width = total zero bits.
class WireSegment
{
 public:
  constexpr WireSegment() = default;
  explicit constexpr WireSegment(ObjId src, int lsb, int width, int repeat = 1)
      : src_(src),
        lsb_(src.isValid() ? lsb : 0),
        width_(src.isValid() ? width : zeroWidth(width, repeat)),
        repeat_(src.isValid() ? repeat : 1)
  {
    assert(lsb >= 0 && width >= 0 && repeat >= 0);
  }
  static constexpr WireSegment zero(int width)
  {
    return WireSegment(ObjId(), 0, width, 1);
  }

  constexpr ObjId src() const { return src_; }
  constexpr int lsb() const { return lsb_; }
  constexpr int width() const { return width_; }
  constexpr int repeat() const { return repeat_; }
  constexpr bool isZero() const { return !src_.isValid(); }
  // Total bit count covered by this segment (`width() * repeat()`).
  constexpr int64_t bits() const { return int64_t{width_} * repeat_; }

  constexpr void setWidth(int width);
  // Sets the repeat count of a non-zero segment (`!isZero()`).
  constexpr void setRepeat(int repeat);
  // Returns `times` concatenated copies of this segment, multiplying `bits()`
  // by `times` (scales `repeat_` for non-zero segments, `width_` for zeros).
  constexpr WireSegment repeated(int times) const;

  constexpr bool operator==(const WireSegment&) const = default;

 private:
  static constexpr int32_t zeroWidth(int width, int repeat);

  ObjId src_;
  int32_t lsb_ = 0;
  int32_t width_ = 0;
  int32_t repeat_ = 1;
};
static_assert(sizeof(WireSegment) == (kObjIdBits == 64 ? 24 : 16),
              "WireSegment must stay 16 bytes (24 with 64-bit object ids)");

// A single resolved bit: `obj[bit]`, or constant 0 when `!obj.isValid()`
// (normalized to bit = 0).
class BitRef
{
 public:
  constexpr BitRef() = default;
  explicit constexpr BitRef(ObjId obj, int bit = 0)
      : obj_(obj), bit_(obj.isValid() ? bit : 0)
  {
    assert(bit >= 0);
  }
  static constexpr BitRef zero() { return BitRef(); }

  constexpr ObjId obj() const { return obj_; }
  constexpr int bit() const { return bit_; }
  constexpr bool isZero() const { return !obj_.isValid(); }

  constexpr bool operator==(const BitRef&) const = default;

 private:
  ObjId obj_;
  int32_t bit_ = 0;
};
static_assert(sizeof(BitRef) == 2 * sizeof(ObjIndex),
              "BitRef must stay 8 bytes (16 with 64-bit object ids)");

// Segment-list helpers.
// These operate on LSB-first WireSegment lists where segs[0] covers the lowest
// bits [0, segs[0].bits()).

// Appends `seg` to `out` in canonical coalesced form: drops empty segments and
// merges adjacent zero runs, contiguous slices of the same source, and
// identical repeated slices (skipping merges that would overflow int32).
void appendSegment(std::vector<WireSegment>& out, WireSegment seg);

// Extracts bits [lsb, lsb + width) from LSB-first `segs` and appends the
// coalesced pieces to `out`.
void appendSegmentRange(std::span<const WireSegment> segs,
                        int64_t lsb,
                        int64_t width,
                        std::vector<WireSegment>& out);

// Returns the driver of bit `bit` (0 <= bit < total bits) in LSB-first `segs`
// in O(segs.size()) time.
BitRef segmentBit(std::span<const WireSegment> segs, int64_t bit);

// Single-bit resolution (no allocation).

// Walks live wiring ops from `(id, bit)` to the driving non-wiring BitRef or
// constant 0 (terminates on unchecked wiring cycles). Use for occasional
// lookups; build a WiringIndex when querying many bits or objects.
BitRef resolveWiringBit(const Module& m, ObjId id, int bit);

// Whole-module snapshot.

// Precomputed segment table for every live wiring object in a module.
//
// Holds a reference to the module (which must outlive it) and becomes stale as
// soon as the module is edited (see isCurrent()). Dead objects have no
// segments.
//
// Expansion cap and cycles: multi-segment kReplicate ops that exceed the
// internal segment cap or int32 bit limit are left unexpanded (their segments()
// span is empty) to keep memory bounded. Consequently, a WireSegment::src()
// returned by segments() or forEachSegment() can still be an unexpanded
// kReplicate (or a wiring node on a cycle in an unchecked module). resolveBit()
// always folds through unexpanded kReplicates via modulo and terminates
// on cycles.
class WiringIndex
{
 public:
  explicit WiringIndex(const Module& m);
  WiringIndex(WiringIndex&&) noexcept = default;
  WiringIndex(const WiringIndex&) = delete;
  WiringIndex& operator=(const WiringIndex&) = delete;

  const Module& module() const { return module_; }

  // True while the module's revision matches the revision this index was built
  // from; becomes false after any edit.
  bool isCurrent() const { return module_.revision() == revision_; }

  // Precomputed LSB-first segments of wiring object `id`. Returns empty for
  // invalid, dead, or non-wiring objects, and for unexpanded kReplicates (see
  // class comment). Prefer forEachSegment() when walking arbitrary objects.
  // Asserts isCurrent().
  std::span<const WireSegment> segments(ObjId id) const
      ABSL_ATTRIBUTE_LIFETIME_BOUND;

  // Resolves bit `bit` of `id` per hop through all wiring (including unexpanded
  // kReplicates) to a non-wiring bit or constant 0. Asserts isCurrent().
  BitRef resolveBit(ObjId id, int bit) const;

  // Invokes `fn(segment)` LSB-first for each segment of `id`. Live non-wiring
  // objects and unexpanded kReplicates with width > 0 emit a single segment
  // covering the whole object; invalid, dead, or 0-width objects emit nothing.
  // Asserts isCurrent().
  template <typename F>
  void forEachSegment(ObjId id, F&& fn) const;

  // Total segments stored across all expanded wiring objects.
  int64_t numSegments() const { return std::ssize(segments_); }
  size_t memoryBytes() const;

 private:
  void reserveStorage(size_t num_wiring);
  void buildUnordered(std::vector<WireSegment>& out);
  void buildObject(ObjId id, std::vector<WireSegment>& out);
  // Appends bits [lsb, lsb + width) of the value of `fanin` to `out`.
  void appendRange(ObjId fanin,
                   int64_t lsb,
                   int64_t width,
                   std::vector<WireSegment>& out) const;
  BitRef lookupSegmentBit(int64_t begin, int64_t end, int bit) const;

  const Module& module_;
  const int64_t revision_;
  // Live wiring object id -> 1-based dense index into `offsets_` (0 = absent).
  SparseDenseMap<ObjIndex, ObjIndex> wiring_id_;
  // Wiring object k (1-based) owns segments_[offsets_[k - 1]..offsets_[k]).
  std::vector<int64_t> offsets_;
  std::vector<WireSegment> segments_;
  // Parallel to segments_: object-local cumulative end bit of each segment.
  std::vector<int32_t> segment_ends_;
};

// Inline definitions.

constexpr void WireSegment::setWidth(int width)
{
  assert(width >= 0);
  width_ = width;
}

constexpr int32_t WireSegment::zeroWidth(int width, int repeat)
{
  assert(width >= 0 && repeat >= 0);
  const int64_t total = int64_t{width} * repeat;
  assert(total <= std::numeric_limits<int32_t>::max());
  return static_cast<int32_t>(total);
}

constexpr void WireSegment::setRepeat(int repeat)
{
  assert(src_.isValid() && repeat >= 0);
  repeat_ = repeat;
}

constexpr WireSegment WireSegment::repeated(int times) const
{
  assert(times >= 0);
  if (src_.isValid()) {
    const int64_t total_repeat = int64_t{repeat_} * times;
    assert(total_repeat <= std::numeric_limits<int32_t>::max());
    return WireSegment(src_, lsb_, width_, static_cast<int>(total_repeat));
  }
  return zero(zeroWidth(width_, times));
}

inline std::span<const WireSegment> WiringIndex::segments(ObjId id) const
    ABSL_ATTRIBUTE_LIFETIME_BOUND
{
  assert(isCurrent() && "WiringIndex used after the module was edited");
  if (!module_.isValid(id) || module_.isDead(id) || !isWiring(module_.op(id))) {
    return {};
  }
  const ObjIndex widx = wiring_id_.get(id.value());
  if (widx == 0) {
    return {};
  }
  const int64_t begin = offsets_[widx - 1];
  const int64_t end = offsets_[widx];
  return {segments_.data() + begin, static_cast<size_t>(end - begin)};
}

template <typename F>
inline void WiringIndex::forEachSegment(ObjId id, F&& fn) const
{
  assert(isCurrent() && "WiringIndex used after the module was edited");
  if (!module_.isValid(id) || module_.isDead(id) || module_.width(id) == 0) {
    return;
  }
  const std::span<const WireSegment> s = segments(id);
  if (s.empty()) {
    fn(WireSegment{id, 0, module_.width(id), 1});
    return;
  }
  for (const WireSegment& seg : s) {
    fn(seg);
  }
}

}  // namespace syn::lir

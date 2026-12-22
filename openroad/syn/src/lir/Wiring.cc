// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/Wiring.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <span>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/Op.h"
#include "syn/utils/SparseDenseMap.h"

namespace syn::lir {
namespace {

constexpr int64_t kMaxReplicateSegments = 256;

void appendSegmentSlice(const WireSegment& seg,
                        int64_t r0,
                        int64_t r1,
                        std::vector<WireSegment>& out)
{
  assert(r0 >= 0 && r0 < r1 && r1 <= seg.bits());
  if (seg.isZero()) {
    appendSegment(out, WireSegment::zero(static_cast<int>(r1 - r0)));
    return;
  }
  const int64_t w = seg.width();
  const int64_t c0 = r0 / w;
  const int64_t off0 = r0 % w;
  const int64_t c1 = (r1 - 1) / w;
  const int64_t off1 = (r1 - 1) % w + 1;
  auto piece = [&](int64_t from, int64_t to, int64_t times) {
    appendSegment(out,
                  WireSegment(seg.src(),
                              static_cast<int>(seg.lsb() + from),
                              static_cast<int>(to - from),
                              static_cast<int>(times)));
  };
  if (c0 == c1) {
    piece(off0, off1, 1);
  } else {
    piece(off0, w, 1);
    if (c1 - c0 > 1) {
      piece(0, w, c1 - c0 - 1);
    }
    piece(0, off1, 1);
  }
}

BitRef decodeSegmentBit(const WireSegment& seg, int64_t offset)
{
  if (seg.isZero()) {
    return BitRef::zero();
  }
  return BitRef(seg.src(), static_cast<int>(seg.lsb() + offset % seg.width()));
}

bool isLiveWiring(const Module& m, ObjId id)
{
  return m.isValid(id) && !m.isDead(id) && isWiring(m.op(id));
}

size_t countLiveWiring(const Module& m)
{
  size_t count = 0;
  for (const ObjId id : m.objects()) {
    if (isLiveWiring(m, id)) {
      ++count;
    }
  }
  return count;
}

}  // namespace

void appendSegment(std::vector<WireSegment>& out, WireSegment seg)
{
  if (seg.width() == 0 || seg.repeat() == 0) {
    return;
  }
  constexpr int64_t kMaxInt32 = std::numeric_limits<int32_t>::max();
  if (!out.empty()) {
    WireSegment& last = out.back();
    if (last.isZero() && seg.isZero()) {
      const int64_t combined_width = int64_t{last.width()} + seg.width();
      if (combined_width <= kMaxInt32) {
        last.setWidth(static_cast<int>(combined_width));
        return;
      }
    } else if (!last.isZero() && last.src() == seg.src()) {
      if (last.repeat() == 1 && seg.repeat() == 1
          && int64_t{last.lsb()} + last.width() == seg.lsb()) {
        const int64_t combined_width = int64_t{last.width()} + seg.width();
        if (combined_width <= kMaxInt32) {
          last.setWidth(static_cast<int>(combined_width));
          // The grown segment may now repeat the one before it.
          if (out.size() >= 2) {
            WireSegment& prev = out[out.size() - 2];
            if (prev.src() == last.src() && prev.lsb() == last.lsb()
                && prev.width() == last.width()) {
              const int64_t combined_repeat
                  = int64_t{prev.repeat()} + last.repeat();
              if (combined_repeat <= kMaxInt32) {
                prev.setRepeat(static_cast<int>(combined_repeat));
                out.pop_back();
              }
            }
          }
          return;
        }
      } else if (last.lsb() == seg.lsb() && last.width() == seg.width()) {
        const int64_t combined_repeat = int64_t{last.repeat()} + seg.repeat();
        if (combined_repeat <= kMaxInt32) {
          last.setRepeat(static_cast<int>(combined_repeat));
          return;
        }
      }
    }
  }
  out.push_back(seg);
}

void appendSegmentRange(std::span<const WireSegment> segs,
                        int64_t lsb,
                        int64_t width,
                        std::vector<WireSegment>& out)
{
  assert(lsb >= 0 && width >= 0);
  if (width == 0) {
    return;
  }
  const int64_t lo = lsb;
  const int64_t hi = lsb + width;
  int64_t pos = 0;
  for (const WireSegment& seg : segs) {
    const int64_t end = pos + seg.bits();
    if (end == pos || end <= lo) {
      pos = end;
      continue;
    }
    if (pos >= hi) {
      break;
    }
    appendSegmentSlice(
        seg, (lo > pos ? lo : pos) - pos, (hi < end ? hi : end) - pos, out);
    pos = end;
  }
}

BitRef segmentBit(std::span<const WireSegment> segs, int64_t bit)
{
  assert(bit >= 0);
  int64_t pos = 0;
  for (const WireSegment& seg : segs) {
    const int64_t end = pos + seg.bits();
    if (bit < end) {
      return decodeSegmentBit(seg, bit - pos);
    }
    pos = end;
  }
  assert(false && "bit beyond the value's width");
  return BitRef::zero();
}

BitRef resolveWiringBit(const Module& m, ObjId id, int bit)
{
  assert(bit >= 0);
  // An acyclic wiring chain visits each object at most once.
  for (size_t steps = 0; steps < m.size() && isLiveWiring(m, id); ++steps) {
    switch (m.op(id)) {
      case Op::kSlice: {
        const int64_t next_bit = int64_t{bit} + m.sliceLsb(id);
        if (next_bit < 0 || next_bit > std::numeric_limits<int32_t>::max()) {
          return BitRef::zero();
        }
        bit = static_cast<int>(next_bit);
        id = m.fanin(id, 0);
        break;
      }
      case Op::kReplicate: {
        const ObjId inner = m.fanin(id, 0);
        if (!m.isValid(inner)) {
          return BitRef::zero();
        }
        const int iw = m.width(inner);
        assert(iw > 0);
        if (iw <= 0) {
          return BitRef::zero();
        }
        bit %= iw;
        id = inner;
        break;
      }
      case Op::kZext:
      case Op::kSext: {
        const ObjId inner = m.fanin(id, 0);
        if (!m.isValid(inner)) {
          return BitRef::zero();
        }
        const int iw = m.width(inner);
        if (bit >= iw) {
          if (m.op(id) == Op::kZext || iw == 0) {
            return BitRef::zero();
          }
          bit = iw - 1;
        }
        id = inner;
        break;
      }
      case Op::kConcat: {
        int offset = 0;
        bool found = false;
        for (const ObjId f : m.fanins(id)) {
          if (!m.isValid(f)) {
            return BitRef::zero();
          }
          const int fw = m.width(f);
          if (bit - offset < fw) {
            bit -= offset;
            id = f;
            found = true;
            break;
          }
          offset += fw;
        }
        if (!found) {
          return BitRef::zero();
        }
        break;
      }
      default:
        assert(false && "isWiring() and the cases above disagree");
        return BitRef(id, bit);
    }
  }
  return BitRef(id, bit);
}

WiringIndex::WiringIndex(const Module& m) : module_(m), revision_(m.revision())
{
  const size_t num_wiring = countLiveWiring(m);
  if (num_wiring == 0) {
    return;
  }
  reserveStorage(num_wiring);
  std::vector<WireSegment> out;
  if (!m.isOrdered()) {
    buildUnordered(out);
    return;
  }
  for (const ObjId id : m.objects()) {
    if (isLiveWiring(m, id)) {
      buildObject(id, out);
    }
  }
}

void WiringIndex::reserveStorage(size_t num_wiring)
{
  offsets_.reserve(num_wiring + 1);
  offsets_.push_back(0);
  segments_.reserve(num_wiring);
  segment_ends_.reserve(num_wiring);
  if (SparseDenseMap<ObjIndex, ObjIndex>::shouldBeDense(num_wiring,
                                                        module_.size())) {
    wiring_id_.beginDenseBuild();
    wiring_id_.reserve(module_.size());
  } else {
    wiring_id_.reserve(num_wiring);
  }
}

void WiringIndex::buildUnordered(std::vector<WireSegment>& out)
{
  struct Frame
  {
    ObjId id;
    int next_fanin = 0;
  };
  std::vector<Frame> stack;
  absl::flat_hash_set<ObjIndex> open;
  auto isPending = [&](ObjId id) {
    return isLiveWiring(module_, id) && wiring_id_.get(id.value()) == 0
           && !open.contains(id.value());
  };
  auto push = [&](ObjId id) {
    open.insert(id.value());
    stack.push_back(Frame{.id = id, .next_fanin = 0});
  };
  for (const ObjId root : module_.objects()) {
    if (!isPending(root)) {
      continue;
    }
    push(root);
    while (!stack.empty()) {
      Frame& top = stack.back();
      const std::span<const ObjId> fanins = module_.fanins(top.id);
      while (top.next_fanin < std::ssize(fanins)
             && !isPending(fanins[top.next_fanin])) {
        ++top.next_fanin;
      }
      if (top.next_fanin < std::ssize(fanins)) {
        push(fanins[top.next_fanin++]);
        continue;
      }
      const ObjId done = top.id;
      stack.pop_back();
      open.erase(done.value());
      buildObject(done, out);
    }
  }
}

void WiringIndex::buildObject(ObjId id, std::vector<WireSegment>& out)
{
  out.clear();
  const Op op = module_.op(id);
  const int width = module_.width(id);
  switch (op) {
    case Op::kSlice:
      appendRange(module_.fanin(id, 0), module_.sliceLsb(id), width, out);
      break;
    case Op::kConcat:
      for (const ObjId f : module_.fanins(id)) {
        appendRange(f, 0, module_.width(f), out);
      }
      break;
    case Op::kReplicate: {
      const ObjId f = module_.fanin(id, 0);
      const int64_t times = module_.replicateCount(id);
      const std::span<const WireSegment> s = segments(f);
      constexpr int64_t kMaxInt32 = std::numeric_limits<int32_t>::max();
      if (s.size() <= 1) {
        // One segment (or unexpanded fanin): repeat unless total bits exceed
        // int32 (guards both repeat_ and zero-segment width_).
        const WireSegment seg
            = s.empty() ? WireSegment(f, 0, module_.width(f), 1) : s[0];
        if (times > 0 && seg.bits() > 0 && times <= kMaxInt32 / seg.bits()) {
          appendSegment(out, seg.repeated(static_cast<int>(times)));
        }
      } else if (times > 0 && times <= kMaxReplicateSegments / std::ssize(s)
                 && module_.width(f) > 0
                 && times <= kMaxInt32 / module_.width(f)) {
        for (int64_t i = 0; i < times; ++i) {
          appendRange(f, 0, module_.width(f), out);
        }
      }
      // Over-budget or overflowing repeats stay unexpanded (empty range);
      // resolveBit() folds through them via modulo in O(1).
      break;
    }
    case Op::kZext:
    case Op::kSext: {
      const ObjId f = module_.fanin(id, 0);
      const int from = module_.width(f);
      assert(width > from);
      appendRange(f, 0, from, out);
      const int fill = width - from;
      if (module_.op(id) == Op::kSext && from > 0) {
        const BitRef msb = resolveBit(f, from - 1);
        appendSegment(out,
                      msb.isZero()
                          ? WireSegment::zero(fill)
                          : WireSegment(msb.obj(), msb.bit(), 1, fill));
      } else {
        appendSegment(out, WireSegment::zero(fill));
      }
      break;
    }
    default:
      assert(false && "isWiring() and the cases above disagree");
      break;
  }
  const auto widx = static_cast<ObjIndex>(offsets_.size());
  wiring_id_.set(id.value(), widx);
  int32_t pos = 0;
  for (const WireSegment& seg : out) {
    assert(seg.bits() <= std::numeric_limits<int32_t>::max() - pos);
    pos += static_cast<int32_t>(seg.bits());
    segments_.push_back(seg);
    segment_ends_.push_back(pos);
  }
  offsets_.push_back(std::ssize(segments_));
}

void WiringIndex::appendRange(ObjId fanin,
                              int64_t lsb,
                              int64_t width,
                              std::vector<WireSegment>& out) const
{
  assert(lsb >= 0 && width >= 0);
  if (width == 0) {
    return;
  }
  const ObjIndex widx
      = isLiveWiring(module_, fanin) ? wiring_id_.get(fanin.value()) : 0;
  if (widx == 0) {
    appendSegment(
        out,
        WireSegment(fanin, static_cast<int>(lsb), static_cast<int>(width), 1));
    return;
  }
  const int64_t begin = offsets_[widx - 1];
  const int64_t end = offsets_[widx];
  if (begin == end) {
    // Unexpanded large kReplicate: keep as an opaque segment; resolveBit()
    // folds through it via modulo.
    appendSegment(
        out,
        WireSegment(fanin, static_cast<int>(lsb), static_cast<int>(width), 1));
    return;
  }
  if (lsb == 0 && width == module_.width(fanin)) {
    for (int64_t i = begin; i < end; ++i) {
      appendSegment(out, segments_[static_cast<size_t>(i)]);
    }
    return;
  }
  const int64_t lo = lsb;
  const int64_t hi = lsb + width;
  const auto ends_begin = segment_ends_.begin() + begin;
  const auto ends_end = segment_ends_.begin() + end;
  const auto it = std::upper_bound(ends_begin, ends_end, lo);
  for (int64_t idx = it - ends_begin; begin + idx < end; ++idx) {
    const int64_t seg_pos
        = idx == 0 ? 0 : segment_ends_[static_cast<size_t>(begin + idx - 1)];
    if (seg_pos >= hi) {
      break;
    }
    const int64_t seg_end = segment_ends_[static_cast<size_t>(begin + idx)];
    appendSegmentSlice(segments_[static_cast<size_t>(begin + idx)],
                       (lo > seg_pos ? lo : seg_pos) - seg_pos,
                       (hi < seg_end ? hi : seg_end) - seg_pos,
                       out);
  }
}

BitRef WiringIndex::lookupSegmentBit(int64_t begin, int64_t end, int bit) const
{
  if (end - begin == 1) {
    assert(bit < segment_ends_[static_cast<size_t>(begin)]);
    return decodeSegmentBit(segments_[static_cast<size_t>(begin)], bit);
  }
  const auto ends_begin = segment_ends_.begin() + begin;
  const auto ends_end = segment_ends_.begin() + end;
  const auto it = std::upper_bound(ends_begin, ends_end, bit);
  assert(it != ends_end && "bit beyond the value's width");
  if (it == ends_end) {
    return BitRef::zero();
  }
  const int64_t idx = it - ends_begin;
  const int64_t pos
      = idx == 0 ? 0 : segment_ends_[static_cast<size_t>(begin + idx - 1)];
  return decodeSegmentBit(segments_[static_cast<size_t>(begin + idx)],
                          bit - pos);
}

BitRef WiringIndex::resolveBit(ObjId id, int bit) const
{
  assert(isCurrent() && "WiringIndex used after the module was edited");
  assert(bit >= 0);
  // An acyclic wiring chain visits each indexed wiring object at most once.
  for (size_t steps = 0; steps < offsets_.size() && isLiveWiring(module_, id);
       ++steps) {
    const ObjIndex widx = wiring_id_.get(id.value());
    if (widx == 0) {
      return BitRef(id, bit);
    }
    const int64_t begin = offsets_[widx - 1];
    const int64_t end = offsets_[widx];
    if (begin == end) {
      if (module_.op(id) != Op::kReplicate) {
        return BitRef(id, bit);
      }
      const ObjId f = module_.fanin(id, 0);
      if (!module_.isValid(f)) {
        return BitRef::zero();
      }
      const int fw = module_.width(f);
      assert(fw > 0);
      if (fw <= 0) {
        return BitRef::zero();
      }
      bit %= fw;
      id = f;
      continue;
    }
    const BitRef next = lookupSegmentBit(begin, end, bit);
    if (next.isZero() || !isLiveWiring(module_, next.obj())) {
      return next;
    }
    if (next.obj() == id) {
      return BitRef(id, bit);
    }
    id = next.obj();
    bit = next.bit();
  }
  return BitRef(id, bit);
}

size_t WiringIndex::memoryBytes() const
{
  return wiring_id_.memoryBytes() + offsets_.capacity() * sizeof(int64_t)
         + segments_.capacity() * sizeof(WireSegment)
         + segment_ends_.capacity() * sizeof(int32_t);
}

}  // namespace syn::lir

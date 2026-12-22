// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "db/infra/frBox.h"
#include "dr/FlexMazeTypes.h"
#include "drt-global.h"
#include "frBaseTypes.h"

namespace drt {
class FlexWavefrontGrid
{
  static_assert(WAVEFRONTBITSIZE <= 8,
                "FlexWavefrontGrid backTraceBuffer_ assumes <= 8 bits");
  static constexpr uint8_t kBufferMask
      = static_cast<uint8_t>((1u << WAVEFRONTBITSIZE) - 1u);

 public:
  FlexWavefrontGrid(int xIn,
                    int yIn,
                    int zIn,
                    frCoord vLengthXIn,
                    frCoord vLengthYIn,
                    bool prevViaUpIn,
                    frCoord tLengthIn,
                    frCoord distIn,
                    frCost pathCostIn,
                    frCost costIn,
                    uint8_t backTraceBufferIn = 0)
      : xIdx_(xIn),
        yIdx_(yIn),
        zIdx_(zIn),
        pathCost_(pathCostIn),
        cost_(costIn),
        vLengthX_(vLengthXIn),
        vLengthY_(vLengthYIn),
        dist_(distIn),
        tLength_(tLengthIn),
        flags_(static_cast<uint32_t>(backTraceBufferIn & kBufferMask)
               | (prevViaUpIn ? kPrevViaUpBit : 0u))
  {
  }
  uint64_t primaryKey() const
  {
    return (static_cast<uint64_t>(cost_) << 32)
           | (static_cast<uint32_t>(dist_) ^ 0x80000000u);
  }
  uint32_t secondaryKey() const
  {
    // Ranks larger zIdx_ in the top 6 bits (buckets 1 to 62 for [0, 61]), then
    // larger pathCost_ >> 6 in the low 26 bits. Out-of-range zIdx_ clamps to
    // 0 (>= 62) or 63 (< 0) with low bits cleared so tieBreakBetter orders
    // them.
    if (static_cast<uint32_t>(zIdx_) < 62u) [[likely]] {
      const uint32_t zBucket = 62u - static_cast<uint32_t>(zIdx_);
      const uint32_t invPath = (~(pathCost_ >> 6)) & 0x03FFFFFFu;
      return (zBucket << 26) | invPath;
    }
    return zIdx_ < 0 ? (63u << 26) : 0u;
  }
  // Returns true iff *this has strictly higher priority than b, assuming
  // cost_ and dist_ are equal.
  bool tieBreakBetter(const FlexWavefrontGrid& b) const
  {
    if (zIdx_ != b.zIdx_) {
      return zIdx_ > b.zIdx_;  // prefer upper layer
    }
    if (pathCost_ != b.pathCost_) {
      return pathCost_ > b.pathCost_;  // prefer larger pathcost, DFS-style
    }
    if (xIdx_ != b.xIdx_) {
      return xIdx_ < b.xIdx_;  // prefer smaller x for stable tie-breaking
    }
    if (yIdx_ != b.yIdx_) {
      return yIdx_ < b.yIdx_;  // prefer smaller y for stable tie-breaking
    }
    if (getLastDir() != b.getLastDir()) {
      return getLastDir() < b.getLastDir();
    }
    if (isPrevViaUp() != b.isPrevViaUp()) {
      return isPrevViaUp() < b.isPrevViaUp();
    }
    if (tLength_ != b.tLength_) {
      return tLength_ < b.tLength_;
    }
    if (vLengthX_ != b.vLengthX_) {
      return vLengthX_ < b.vLengthX_;
    }
    if (vLengthY_ != b.vLengthY_) {
      return vLengthY_ < b.vLengthY_;
    }
    return getBackTraceBuffer() < b.getBackTraceBuffer();
  }
  bool operator<(const FlexWavefrontGrid& b) const
  {
    const uint64_t key = primaryKey();
    const uint64_t otherKey = b.primaryKey();
    if (key != otherKey) {
      return key > otherKey;
    }
    const uint32_t secondary = secondaryKey();
    const uint32_t otherSecondary = b.secondaryKey();
    if (secondary != otherSecondary) {
      return secondary > otherSecondary;
    }
    return b.tieBreakBetter(*this);
  }
  // getters
  frMIdx x() const { return xIdx_; }
  frMIdx y() const { return yIdx_; }
  frMIdx z() const { return zIdx_; }
  frCost getPathCost() const { return pathCost_; }
  frCost getCost() const { return cost_; }
  uint8_t getBackTraceBuffer() const
  {
    return static_cast<uint8_t>(flags_ & kBufferMask);
  }
  frCoord getLength() const { return vLengthX_; }
  void getVLength(frCoord& vLengthXIn, frCoord& vLengthYIn) const
  {
    vLengthXIn = vLengthX_;
    vLengthYIn = vLengthY_;
  }
  bool isPrevViaUp() const { return (flags_ & kPrevViaUpBit) != 0; }
  frCoord getTLength() const { return tLength_; }
  frUInt4 getId() const { return id_; }
  frUInt4 getParentId() const { return parent_id_; }
  // setters

  void resetLength()
  {
    vLengthX_ = 0;
    vLengthY_ = 0;
  }
  void setPrevViaUp(bool in)
  {
    if (in) {
      flags_ |= kPrevViaUpBit;
    } else {
      flags_ &= ~kPrevViaUpBit;
    }
  }
  frDirEnum getLastDir() const
  {
    return static_cast<frDirEnum>(flags_ & 0b111u);
  }
  frDirEnum shiftAddBuffer(const frDirEnum& dir)
  {
    const uint32_t buf = flags_ & kBufferMask;
    const auto retBS
        = static_cast<frDirEnum>(buf >> (WAVEFRONTBITSIZE - DIRBITSIZE));
    const uint32_t nextBuf
        = ((buf << DIRBITSIZE) & kBufferMask) | static_cast<uint32_t>(dir);
    flags_ = (flags_ & ~static_cast<uint32_t>(kBufferMask)) | nextBuf;
    return retBS;
  }
  void setSrcTaperBox(const frBox3D* b) { srcTaperBox_ = b; }
  const frBox3D* getSrcTaperBox() const { return srcTaperBox_; }
  void setId(const frUInt4 in) { id_ = in; }
  void setParentId(const frUInt4 in) { parent_id_ = in; }

 private:
  static constexpr uint32_t kPrevViaUpBit = 1u << 8;
  const frBox3D* srcTaperBox_ = nullptr;
  frMIdx xIdx_, yIdx_, zIdx_;
  frCost pathCost_;  // path cost
  frCost cost_;      // path + est cost
  frCoord vLengthX_;
  frCoord vLengthY_;
  frCoord dist_;     // to maze center
  frCoord tLength_;  // length since last turn
  frUInt4 id_{0};
  frUInt4 parent_id_{0};
  uint32_t flags_{0};
};
static_assert(sizeof(FlexWavefrontGrid) == 56);

// 4-ary min-heap with 16-byte inline keys and FlexWavefrontGrid payloads in an
// indexed free-list pool. The root sits at kRoot = 3 so every 4-child group
// starts at a 4-element (64-byte) offset within heap_ ((idx - 2) << 2). Since
// std::vector only guarantees 16-byte alignment, a group can span up to two
// cache lines unless heap_.data() happens to be 64-byte aligned.
class FlexWavefront
{
 public:
  bool empty() const { return heap_.size() <= kRoot; }
  const FlexWavefrontGrid& top() const { return pool_[heap_[kRoot].poolIdx]; }
  void pop()
  {
    freeList_.push_back(heap_[kRoot].poolIdx);
    const HeapEntry last = heap_.back();
    heap_.pop_back();
    if (heap_.size() > kRoot) {
      siftDown(kRoot, last);
    }
  }
  FlexWavefrontGrid popTop()
  {
    const uint32_t rootSlot = heap_[kRoot].poolIdx;
    FlexWavefrontGrid out = pool_[rootSlot];
    freeList_.push_back(rootSlot);
    const HeapEntry last = heap_.back();
    heap_.pop_back();
    if (heap_.size() > kRoot) {
      siftDown(kRoot, last);
    }
    return out;
  }
  // Returns the previous top entry and replaces it with in via one sift-down
  // that reuses the top pool slot.
  FlexWavefrontGrid replaceTop(const FlexWavefrontGrid& in)
  {
    const uint32_t slot = heap_[kRoot].poolIdx;
    FlexWavefrontGrid out = pool_[slot];
    pool_[slot] = in;
    const HeapEntry entry{in.primaryKey(), in.secondaryKey(), slot};
    siftDown(kRoot, entry);
    return out;
  }
  // Returns true iff `cand` has strictly higher priority than top().
  bool outranksTop(const FlexWavefrontGrid& cand) const
  {
    const HeapEntry& root = heap_[kRoot];
    const uint64_t candKey = cand.primaryKey();
    if (candKey != root.key) {
      return candKey < root.key;
    }
    const uint32_t candKey2 = cand.secondaryKey();
    if (candKey2 != root.key2) {
      return candKey2 < root.key2;
    }
    return cand.tieBreakBetter(pool_[root.poolIdx]);
  }
  void push(const FlexWavefrontGrid& in)
  {
    uint32_t slot;
    if (!freeList_.empty()) {
      slot = freeList_.back();
      freeList_.pop_back();
      pool_[slot] = in;
    } else {
      slot = static_cast<uint32_t>(pool_.size());
      pool_.push_back(in);
    }
    if (heap_.size() < kRoot) {
      heap_.resize(kRoot);
    }
    const HeapEntry entry{in.primaryKey(), in.secondaryKey(), slot};
    const size_t idx = heap_.size();
    heap_.push_back(entry);
    siftUp(idx, entry);
  }
  unsigned int size() const
  {
    return heap_.size() > kRoot
               ? static_cast<unsigned int>(heap_.size() - kRoot)
               : 0;
  }
  void cleanup()
  {
    if (heap_.size() > kRoot) {
      heap_.resize(kRoot);
    }
    pool_.clear();
    freeList_.clear();
  }
  void fit()
  {
    heap_.clear();
    heap_.shrink_to_fit();
    pool_.clear();
    pool_.shrink_to_fit();
    freeList_.clear();
    freeList_.shrink_to_fit();
  }

 private:
  struct HeapEntry
  {
    uint64_t key;
    uint32_t key2;
    uint32_t poolIdx;
  };
  static_assert(sizeof(HeapEntry) == 16);
  static constexpr size_t kRoot = 3;

  [[gnu::noinline]] bool betterTieBreak(uint32_t aIdx, uint32_t bIdx) const
  {
    const FlexWavefrontGrid* const pool = pool_.data();
    return pool[aIdx].tieBreakBetter(pool[bIdx]);
  }

  bool better(const HeapEntry& a, const HeapEntry& b) const
  {
    if (a.key != b.key) [[likely]] {
      return a.key < b.key;
    }
    if (a.key2 != b.key2) [[likely]] {
      return a.key2 < b.key2;
    }
    return betterTieBreak(a.poolIdx, b.poolIdx);
  }

  void siftUp(size_t idx, HeapEntry entry)
  {
    HeapEntry* const heap = heap_.data();
    while (idx > kRoot) {
      const size_t parent = (idx >> 2) + 2;
      if (!better(entry, heap[parent])) {
        break;
      }
      heap[idx] = heap[parent];
      idx = parent;
    }
    heap[idx] = entry;
  }

  void siftDown(size_t idx, HeapEntry entry)
  {
    HeapEntry* const heap = heap_.data();
    const size_t n = heap_.size();
    while (true) {
      const size_t firstChild = (idx - 2) << 2;
      if (firstChild >= n) {
        break;
      }
      size_t bestChild = firstChild;
      if (firstChild + 3 < n) [[likely]] {
        const size_t best01 = better(heap[firstChild + 1], heap[firstChild])
                                  ? firstChild + 1
                                  : firstChild;
        const size_t best23 = better(heap[firstChild + 3], heap[firstChild + 2])
                                  ? firstChild + 3
                                  : firstChild + 2;
        bestChild = better(heap[best23], heap[best01]) ? best23 : best01;
      } else {
        for (size_t child = firstChild + 1; child < n; ++child) {
          if (better(heap[child], heap[bestChild])) {
            bestChild = child;
          }
        }
      }
      if (!better(heap[bestChild], entry)) {
        break;
      }
      heap[idx] = heap[bestChild];
      idx = bestChild;
    }
    heap[idx] = entry;
  }

  std::vector<HeapEntry> heap_;
  std::vector<FlexWavefrontGrid> pool_;
  std::vector<uint32_t> freeList_;
};
}  // namespace drt

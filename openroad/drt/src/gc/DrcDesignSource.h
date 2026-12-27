// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "db/obj/frNet.h"
#include "db/obj/frShape.h"
#include "db/obj/frVia.h"
#include "gc/PackedRectIndex.h"
#include "gc/StandaloneLimits.h"

namespace odb {
class dbNet;
}

namespace drt {
// The routing of a standalone check_drc, read from OpenDB into packed rows
// instead of frNet shapes. A standalone check_drc creates one source for its
// duration; routing never has one.
class DrcDesignSource
{
 public:
  // What a primitive is.
  enum class RowKind : uint32_t
  {
    kPathSeg = 0,
    kVia = 1,
    kPatch = 2,
  };
  // Row flags: the row is a cut figure of a via, or a tapered segment or
  // via figure.
  enum RowFlag : uint32_t
  {
    kCutRow = 1,
    kTaperedRow = 2,
  };
  struct Box
  {
    int32_t xl, yl, xh, yh;
  };
  struct Row
  {
    Box box;
    uint32_t layer, flags;
  };
  struct Primitive
  {
    uint32_t first, count, owner;
    RowKind kind;
    int32_t dx, dy;
  };
  struct Bound
  {
    Box box;
    uint32_t primitive;
  };
  static_assert(sizeof(Row) == 24 && sizeof(Primitive) == 24
                && sizeof(Bound) == 20);
  static bool valid(Box b) { return b.xl <= b.xh && b.yl <= b.yh; }
  // Whether valid rows stay inside the 32-bit range when moved by (dx, dy).
  static bool movable(const Row* rows, size_t count, int32_t dx, int32_t dy);
  // Bytes counted against the budget for each stored row, primitive and bound.
  // They are a conservative upper limit per entry that covers vector growth and
  // the construction of the packed index; the owner tables are not counted.
  static constexpr uint64_t kRowBytes = 192;
  static constexpr uint64_t kPrimitiveBytes = 192;
  static constexpr uint64_t kBoundBytes = 256;
  static uint64_t reservedBytes(uint64_t rows,
                                uint64_t primitives,
                                uint64_t bounds)
  {
    return rows * kRowBytes + primitives * kPrimitiveBytes
           + bounds * kBoundBytes;
  }
  // The rows, primitives and bounds of the source and their packed index.
  class Store
  {
   public:
    std::vector<Row> rows;
    std::vector<Primitive> primitives;
    std::vector<Bound> bounds;
    PackedRectIndex index;
    bool append(uint32_t owner,
                RowKind kind,
                const std::vector<Row>& input,
                const std::vector<Box>& boxes,
                uint64_t budget,
                int32_t dx = 0,
                int32_t dy = 0);
    bool appendShared(uint32_t owner,
                      uint32_t first,
                      uint32_t count,
                      Box bound,
                      uint64_t budget,
                      int32_t dx,
                      int32_t dy);
    // Takes over the rows, primitives and bounds of a filled store after
    // checking their counts and translated coordinates.
    void adopt(Store&& next);
    void build();
    std::vector<uint32_t> query(Box box) const;
  };
  // Upper bound on decode threads; the count follows the check_drc threads.
  static constexpr int kMaxDecodeThreads = 8;
  static Box box(const odb::Rect& b)
  {
    return {.xl = b.xMin(), .yl = b.yMin(), .xh = b.xMax(), .yh = b.yMax()};
  }
  static odb::Rect rect(Box b) { return {b.xl, b.yl, b.xh, b.yh}; }
  DrcDesignSource() = default;
  DrcDesignSource(int thread_count, const StandaloneLimits& check_limits);
  void registerOwner(frNet* net);
  // Queues a net whose routing decodePending() reads.
  void queue(frNet* net, odb::dbNet* db_net)
  {
    pending_.emplace_back(net, db_net);
  }
  // Decodes the pending nets, in parallel when threads > 1, and merges the
  // per-thread rows into this source.
  using DecodeFunction
      = std::function<void(frNet*, odb::dbNet*, DrcDesignSource&)>;
  void decodePending(const DecodeFunction& decode);
  bool take(frNet* net, const frPathSeg& shape);
  bool take(frNet* net, const frPatchWire& shape)
  {
    scratch_ = {
        {
            .box = box(shape.getBBox()),
            .layer = uint32_t(shape.getLayerNum()),
            .flags = 0,
        },
    };
    boxes_ = {scratch_.front().box};
    return finish(net, RowKind::kPatch);
  }
  bool take(frNet* net, const frVia& via);
  void addRoutedViaDefs(std::set<const frViaDef*>& defs) const;
  void publish();
  template <class Emit>
  void forEachShapeIn(const odb::Rect& window, Emit emit) const
  {
    const auto list = published_.query(box(window));
    for (auto id : list) {
      const auto& p = published_.primitives.at(id);
      auto owner = owners_.at(p.owner);
      const auto* via_def
          = p.kind == RowKind::kVia ? via_defs_.at(p.first) : nullptr;
      for (uint32_t j = 0; j < p.count; ++j) {
        const auto& row = published_.rows.at(p.first + j);
        auto b = row.box;
        b.xl = int64_t(b.xl) + p.dx;
        b.xh = int64_t(b.xh) + p.dx;
        b.yl = int64_t(b.yl) + p.dy;
        b.yh = int64_t(b.yh) + p.dy;
        emit(owner, p.kind, rect(b), row.layer, row.flags, via_def);
      }
    }
  }
  const StandaloneLimits& limits() const { return limits_; }
  // Routing primitives packed here and left unpacked as routing objects of
  // their nets, and the bytes counted against the budget once published.
  uint64_t packedPrimitives() const { return packed_; }
  uint64_t unpackedPrimitives() const { return unpacked_; }
  uint64_t packedBytes() const { return bytes_; }

 private:
  template <class T>
  friend class DrcRoutingShape;
  struct ViaTemplate
  {
    uint32_t first = 0, count = 0;
    Box bound{};
  };
  bool finish(frNet* net, RowKind kind);
  DrcDesignSource* root_ = nullptr;
  std::vector<std::pair<frNet*, odb::dbNet*>> pending_;
  Store incoming_;
  Store published_;
  std::vector<frNet*> owners_;
  std::unordered_map<frNet*, uint32_t> ids_;
  // Each decode thread keeps its own via templates, so the number of rows
  // stored and the byte count reported vary slightly with the thread
  // schedule. The check results do not.
  std::unordered_map<const frViaDef*, std::array<ViaTemplate, 2>> templates_;
  // Shared via figures are identified by their first row, even after merging.
  std::unordered_map<uint32_t, const frViaDef*> via_defs_;
  std::vector<Row> scratch_;
  std::vector<Box> boxes_;
  // Byte budget of this source; shapes past it stay unpacked.
  uint64_t budget_ = StandaloneLimits{}.routing_shape_bytes;
  StandaloneLimits limits_;
  int threads_ = 1;
  bool sealed_ = false;
  // Counts what each shape offered to take() became.
  uint64_t packed_ = 0, unpacked_ = 0;
  uint64_t bytes_ = 0;
};

// A path segment, via or patch wire read for a standalone check_drc: with a
// DrcDesignSource it is offered to the source when stored.
template <class T>
class DrcRoutingShape
{
 public:
  // With a source, the shape is offered to it when stored and kept as a
  // routing object of the net only if the source does not take it.
  template <class... A>
  explicit DrcRoutingShape(DrcDesignSource* in, A&&... a) : source_(in)
  {
    if (source_) {
      local_.emplace(std::forward<A>(a)...);
    } else {
      owned_ = std::make_unique<T>(std::forward<A>(a)...);
    }
  }
  T* operator->() { return local_ ? &*local_ : owned_.get(); }
  void store(frNet* net)
  {
    if (local_) {
      if (source_->take(net, *local_)) {
        ++source_->packed_;
        return;
      }
      ++source_->unpacked_;
      owned_ = std::make_unique<T>(*local_);
    }
    if constexpr (std::is_same_v<T, frPathSeg>) {
      net->addShape(std::move(owned_));
    } else if constexpr (std::is_same_v<T, frVia>) {
      net->addVia(std::move(owned_));
    } else {
      net->addPatchWire(std::move(owned_));
    }
  }

 private:
  DrcDesignSource* source_;
  std::optional<T> local_;
  std::unique_ptr<T> owned_;
};
}  // namespace drt

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gc/DrcDesignSource.h"

#include <omp.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

#include "db/obj/frNet.h"
#include "db/obj/frShape.h"
#include "db/obj/frVia.h"
#include "gc/StandaloneLimits.h"
#include "utl/algorithms.h"

namespace drt {

bool DrcDesignSource::movable(const Row* rows,
                              size_t count,
                              int32_t dx,
                              int32_t dy)
{
  for (size_t i = 0; i < count; ++i) {
    const Box& b = rows[i].box;
    if (static_cast<int64_t>(b.xl) + dx < INT32_MIN
        || static_cast<int64_t>(b.xh) + dx > INT32_MAX
        || static_cast<int64_t>(b.yl) + dy < INT32_MIN
        || static_cast<int64_t>(b.yh) + dy > INT32_MAX) {
      return false;
    }
  }
  return true;
}

bool DrcDesignSource::Store::append(uint32_t owner,
                                    RowKind kind,
                                    const std::vector<Row>& input,
                                    const std::vector<Box>& boxes,
                                    uint64_t budget,
                                    int32_t dx,
                                    int32_t dy)
{
  requireInvariant(!input.empty() && !boxes.empty(),
                   "routing primitive without rows or boxes");
  for (const auto& r : input) {
    requireInvariant(valid(r.box), "routing row with an invalid box");
  }
  for (auto b : boxes) {
    requireInvariant(valid(b), "routing primitive with an invalid bound");
  }
  if (!movable(input.data(), input.size(), dx, dy)) {
    return false;
  }
  const uint64_t nr = rows.size() + input.size();
  const uint64_t np = primitives.size() + 1;
  const uint64_t nb = bounds.size() + boxes.size();
  if (nr >= UINT32_MAX || np >= UINT32_MAX / 2 || nb >= UINT32_MAX / 2
      || reservedBytes(nr, np, nb) > budget) {
    return false;
  }
  const uint32_t id = primitives.size();
  primitives.push_back({
      .first = static_cast<uint32_t>(rows.size()),
      .count = static_cast<uint32_t>(input.size()),
      .owner = owner,
      .kind = kind,
      .dx = dx,
      .dy = dy,
  });
  rows.insert(rows.end(), input.begin(), input.end());
  for (auto b : boxes) {
    bounds.push_back({.box = b, .primitive = id});
  }
  return true;
}

bool DrcDesignSource::Store::appendShared(uint32_t owner,
                                          uint32_t first,
                                          uint32_t count,
                                          Box bound,
                                          uint64_t budget,
                                          int32_t dx,
                                          int32_t dy)
{
  requireInvariant(count && static_cast<uint64_t>(first) + count <= rows.size()
                       && valid(bound),
                   "shared row span empty or out of range");
  if (!movable(rows.data() + first, count, dx, dy)) {
    return false;
  }
  const uint64_t np = primitives.size() + 1, nb = bounds.size() + 1;
  if (np >= UINT32_MAX / 2 || nb >= UINT32_MAX / 2
      || reservedBytes(rows.size(), np, nb) > budget) {
    return false;
  }
  bounds.push_back(
      {.box = bound, .primitive = static_cast<uint32_t>(primitives.size())});
  primitives.push_back({
      .first = first,
      .count = count,
      .owner = owner,
      .kind = RowKind::kVia,
      .dx = dx,
      .dy = dy,
  });
  return true;
}

void DrcDesignSource::Store::adopt(Store&& next)
{
  requireInvariant(next.rows.size() < UINT32_MAX
                       && next.primitives.size() < UINT32_MAX
                       && next.bounds.size() < UINT32_MAX,
                   "packed routing count exceeds the 32-bit range");
  for (const auto& p : next.primitives) {
    requireInvariant(movable(next.rows.data() + p.first, p.count, p.dx, p.dy),
                     "translated coordinate exceeds the 32-bit range");
  }
  rows = std::move(next.rows);
  primitives = std::move(next.primitives);
  bounds = std::move(next.bounds);
}

void DrcDesignSource::Store::build()
{
  using P = boost::geometry::model::
      point<int32_t, 2, boost::geometry::cs::cartesian>;
  using B = boost::geometry::model::box<P>;
  std::vector<std::pair<B, uint32_t>> items;
  items.reserve(bounds.size());
  for (auto b : bounds) {
    items.emplace_back(B(P(b.box.xl, b.box.yl), P(b.box.xh, b.box.yh)),
                       b.primitive);
  }
  index.build(items);
}

std::vector<uint32_t> DrcDesignSource::Store::query(Box box) const
{
  auto ids = index.query(box.xl, box.yl, box.xh, box.yh);
  utl::sort_and_unique(ids);
  return ids;
}

void DrcDesignSource::registerOwner(frNet* net)
{
  if (ids_.contains(net)) {
    return;
  }
  // Past the 32-bit owner range a net is not registered, so all of its
  // routing stays unpacked.
  if (owners_.size() >= UINT32_MAX) {
    return;
  }
  ids_.emplace(net, owners_.size());
  owners_.push_back(net);
}

bool DrcDesignSource::take(frNet* net, const frPathSeg& shape)
{
  scratch_ = {
      {
          .box = box(shape.getBBox()),
          .layer = static_cast<uint32_t>(shape.getLayerNum()),
          .flags = shape.isTapered() ? kTaperedRow : 0u,
      },
  };
  boxes_ = {scratch_.front().box};
  return finish(net, RowKind::kPathSeg);
}

bool DrcDesignSource::take(frNet* net, const frVia& via)
{
  const auto& owner_ids = root_ ? root_->ids_ : ids_;
  auto owner = owner_ids.find(net);
  if (owner == owner_ids.end()) {
    return false;
  }
  const auto def = via.getViaDef();
  const uint32_t taper = via.isTapered() ? kTaperedRow : 0u;
  auto& shared = templates_[def][via.isTapered() ? 1 : 0];
  const auto origin = via.getOrigin();
  if (shared.count) {
    auto b = rect(shared.bound);
    via.getTransform().apply(b);
    return incoming_.appendShared(owner->second,
                                  shared.first,
                                  shared.count,
                                  box(b),
                                  budget_,
                                  origin.x(),
                                  origin.y());
  }
  scratch_.clear();
  boxes_.clear();
  auto layer = [&](const auto& figs, uint32_t z, uint32_t flags) {
    for (const auto& fig : figs) {
      scratch_.push_back({box(fig->getBBox()), z, flags});
    }
  };
  layer(def->getLayer1Figs(), def->getLayer1Num(), taper);
  layer(def->getCutFigs(), def->getCutLayerNum(), kCutRow);
  layer(def->getLayer2Figs(), def->getLayer2Num(), taper);
  // frRegionQuery::Impl::addDRObj indexes one whole-via bounding box.
  // Per-layer boxes could miss a window lying in a gap inside that box.
  boxes_ = {box(via.getBBox())};
  const uint32_t first = incoming_.rows.size();
  if (!incoming_.append(owner->second,
                        RowKind::kVia,
                        scratch_,
                        boxes_,
                        budget_,
                        origin.x(),
                        origin.y())) {
    return false;
  }
  via_defs_.emplace(first, def);
  frVia local(def, odb::Point(0, 0));
  shared = {
      .first = first,
      .count = static_cast<uint32_t>(scratch_.size()),
      .bound = box(local.getBBox()),
  };
  return true;
}

bool DrcDesignSource::finish(frNet* net, RowKind kind)
{
  const auto& owner_ids = root_ ? root_->ids_ : ids_;
  auto owner = owner_ids.find(net);
  return owner != owner_ids.end() && !scratch_.empty() && !boxes_.empty()
         && incoming_.append(owner->second, kind, scratch_, boxes_, budget_);
}

void DrcDesignSource::addRoutedViaDefs(std::set<const frViaDef*>& defs) const
{
  for (const auto& [first, def] : via_defs_) {
    defs.insert(def);
  }
}

void DrcDesignSource::publish()
{
  if (sealed_) {
    return;
  }
  bytes_ = reservedBytes(incoming_.rows.size(),
                         incoming_.primitives.size(),
                         incoming_.bounds.size());
  published_.adopt(std::move(incoming_));
  incoming_ = Store{};
  published_.build();
  sealed_ = true;
}

DrcDesignSource::DrcDesignSource(int thread_count,
                                 const StandaloneLimits& check_limits)
    : budget_(check_limits.routing_shape_bytes),
      limits_(check_limits),
      threads_(std::clamp(thread_count, 1, kMaxDecodeThreads))
{
}

void DrcDesignSource::decodePending(const DecodeFunction& decode)
{
  requireInvariant(threads_ >= 1 && threads_ <= kMaxDecodeThreads,
                   "decode thread count out of range");
  if (threads_ == 1) {
    for (auto [net, db] : pending_) {
      decode(net, db, *this);
    }
    pending_.clear();
    return;
  }
  std::vector<std::unique_ptr<DrcDesignSource>> thread_sources;
  for (int i = 0; i < threads_; ++i) {
    auto child = std::make_unique<DrcDesignSource>();
    child->root_ = this;
    child->budget_ = budget_ / threads_;
    thread_sources.push_back(std::move(child));
  }
  std::exception_ptr error;
  std::mutex mutex;
  std::atomic<bool> failed{false};
  // Keeps the first exception; the nets after a failure are skipped.
  const auto decodeOne = [&](size_t i, DrcDesignSource& decoding_source) {
    try {
      decode(pending_[i].first, pending_[i].second, decoding_source);
    } catch (...) {
      std::scoped_lock lock(mutex);
      if (!error) {
        error = std::current_exception();
      }
      failed.store(true, std::memory_order_relaxed);
    }
  };
  // Shared state in the parallel region: decode() only reads the name maps
  // of frTech and frBlock and the owner table of this source (every pending
  // net was registered before it was queued). Each call writes only its own
  // frNet, the terms connected to that net, and the per-thread source.
#pragma omp parallel num_threads(threads_)
  {
    DrcDesignSource& decoding_source = *thread_sources[omp_get_thread_num()];
#pragma omp for schedule(dynamic, 64)
    for (size_t i = 0; i < pending_.size(); ++i) {
      if (!failed.load(std::memory_order_relaxed)) {
        decodeOne(i, decoding_source);
      }
    }
  }
  if (error) {
    std::rethrow_exception(error);
  }
  uint64_t rows = 0, primitives = 0, bounds = 0;
  for (const auto& thread_source : thread_sources) {
    rows += thread_source->incoming_.rows.size();
    primitives += thread_source->incoming_.primitives.size();
    bounds += thread_source->incoming_.bounds.size();
  }
  requireWithinLimit(rows < UINT32_MAX && primitives < UINT32_MAX / 2
                         && bounds < UINT32_MAX / 2,
                     StandaloneLimit::kInputRange,
                     "merged routing source exceeds the 32-bit range");
  incoming_.rows.reserve(rows);
  incoming_.primitives.reserve(primitives);
  incoming_.bounds.reserve(bounds);
  for (auto& thread_source : thread_sources) {
    packed_ += thread_source->packed_;
    unpacked_ += thread_source->unpacked_;
    const uint32_t row_offset = incoming_.rows.size(),
                   id_offset = incoming_.primitives.size();
    incoming_.rows.insert(incoming_.rows.end(),
                          thread_source->incoming_.rows.begin(),
                          thread_source->incoming_.rows.end());
    for (auto p : thread_source->incoming_.primitives) {
      p.first += row_offset;
      incoming_.primitives.push_back(p);
    }
    for (auto b : thread_source->incoming_.bounds) {
      b.primitive += id_offset;
      incoming_.bounds.push_back(b);
    }
    for (const auto& [first, def] : thread_source->via_defs_) {
      via_defs_.emplace(first + row_offset, def);
    }
    thread_source.reset();
  }
  pending_.clear();
}

}  // namespace drt

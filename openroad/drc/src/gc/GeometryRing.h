// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "gc/StandaloneLimits.h"

namespace drt {

template <class T>
class GeometrySlab;

// Objects never move. A ring owns its original objects/array, or borrows a
// slab. A borrowed ring must not outlive its slab.
template <class T>
class GeometryRing
{
 public:
  struct View
  {
    T* pointer;
    T* get() const { return pointer; }
    T* operator->() const { return pointer; }
    T& operator*() const { return *pointer; }
  };
  using Individual = std::vector<std::unique_ptr<T>>;
  using Array = std::unique_ptr<T[]>;

  explicit GeometryRing(Individual&& objects)
      : storage_(std::move(objects)),
        owned_views_(makeViews(std::get<Individual>(storage_).size())),
        views_(owned_views_.get(), std::get<Individual>(storage_).size())
  {
    const auto& owned = std::get<Individual>(storage_);
    for (size_t i = 0; i < owned.size(); ++i) {
      owned_views_[i].pointer = owned[i].get();
    }
  }

  explicit GeometryRing(size_t count)
      : storage_(std::in_place_type<Array>,
                 count ? std::make_unique<T[]>(count) : nullptr),
        owned_views_(makeViews(count)),
        views_(owned_views_.get(), count)
  {
    for (size_t i = 0; i < count; ++i) {
      owned_views_[i].pointer = &std::get<Array>(storage_)[i];
    }
  }

  GeometryRing(GeometryRing&& other) noexcept
      : storage_(std::move(other.storage_)),
        owned_views_(std::move(other.owned_views_)),
        views_(std::exchange(other.views_, {}))
  {
  }
  GeometryRing& operator=(GeometryRing&& other) noexcept
  {
    if (this != &other) {
      storage_ = std::move(other.storage_);
      owned_views_ = std::move(other.owned_views_);
      views_ = std::exchange(other.views_, {});
    }
    return *this;
  }
  GeometryRing(const GeometryRing&) = delete;
  GeometryRing& operator=(const GeometryRing&) = delete;

  size_t size() const { return views_.size(); }
  bool empty() const { return views_.empty(); }
  const View& operator[](size_t i) const { return views_[i]; }
  const View& front() const { return views_.front(); }
  const View& back() const { return views_.back(); }
  auto begin() const { return views_.begin(); }
  auto end() const { return views_.end(); }

 private:
  friend class GeometrySlab<T>;
  explicit GeometryRing(std::span<const View> views) noexcept
      : storage_(std::in_place_type<Array>), views_(views)
  {
  }
  static std::unique_ptr<View[]> makeViews(size_t count)
  {
    return count ? std::make_unique<View[]>(count) : nullptr;
  }
  std::variant<Individual, Array> storage_;
  std::unique_ptr<View[]> owned_views_;
  std::span<const View> views_;
};

// Fixed-size storage for the edges or corners of one net. Moving the slab keeps
// object addresses valid; assignment is disabled. Pins that borrow rings from
// it must be destroyed first.
template <class T>
class GeometrySlab
{
 public:
  using Ring = GeometryRing<T>;
  using View = typename Ring::View;

  GeometrySlab(size_t count, size_t vertex_limit)
      : count_(checkedCount(count, vertex_limit)),
        objects_(count_ ? std::make_unique<T[]>(count_) : nullptr),
        views_(count_ ? std::make_unique<View[]>(count_) : nullptr)
  {
    for (size_t i = 0; i < count_; ++i) {
      views_[i].pointer = &objects_[i];
    }
  }
  GeometrySlab(GeometrySlab&& other) noexcept
      : count_(std::exchange(other.count_, 0)),
        used_(std::exchange(other.used_, 0)),
        objects_(std::move(other.objects_)),
        views_(std::move(other.views_))
  {
  }
  GeometrySlab& operator=(GeometrySlab&&) = delete;
  GeometrySlab(const GeometrySlab&) = delete;
  GeometrySlab& operator=(const GeometrySlab&) = delete;

  size_t remaining() const { return count_ - used_; }
  Ring take(size_t count)
  {
    requireInvariant(count <= remaining(), "geometry slab exhausted");
    if (!count) {
      return Ring(std::span<const View>{});
    }
    Ring ring(std::span<const View>(views_.get() + used_, count));
    used_ += count;
    return ring;
  }

 private:
  static size_t checkedCount(size_t count, size_t vertex_limit)
  {
    requireInvariant(count <= vertex_limit,
                     "geometry slab beyond the vertex limit");
    return count;
  }
  size_t count_;
  size_t used_ = 0;
  std::unique_ptr<T[]> objects_;
  std::unique_ptr<View[]> views_;
};

}  // namespace drt

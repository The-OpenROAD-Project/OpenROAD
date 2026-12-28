// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fsv {

// Points in D dimensions. In 3D the axes are x, y, z; in 2D (cross
// sections, whose wires run along y) they are x, z. Either way the last axis
// is the height above the ground plane.
template <int D>
using Vec = std::array<double, D>;
using Vec3 = Vec<3>;
using Vec2 = Vec<2>;

// int underlying type: indexing arrays needs no zero-extension.
enum class Axis : int
{
  kX = 0,
  kY = 1,
  kZ = 2
};

inline constexpr std::array<Axis, 3> kAxes{Axis::kX, Axis::kY, Axis::kZ};

// Component index for Vec3 and Box arrays (std::to_underlying is C++23).
constexpr int index(const Axis a)
{
  return static_cast<int>(a);
}

// Axis-aligned box in µm. It stays an aggregate (designated initializers)
// and does not require lo <= hi: empty() is inverted on purpose.
template <int D>
struct AlignedBox
{
  // A box covering nothing, which include() grows to the first box it adds.
  static AlignedBox empty();

  // Whether `other` lies within this box; shared faces count.
  bool contains(const AlignedBox& other) const;
  // Whether the interiors overlap: boxes that only touch do not.
  bool overlapsOpen(const AlignedBox& other) const;
  // Whether the closed boxes meet: boxes that only touch do.
  bool overlapsClosed(const AlignedBox& other) const;
  // The common part; inverted along an axis where they do not overlap.
  AlignedBox intersection(const AlignedBox& other) const;
  // Grows this box to cover `other`.
  void include(const AlignedBox& other);
  // This box grown by `d` along every axis.
  AlignedBox grown(double d) const;
  // This box grown by `d` along every axis but the last (the height).
  AlignedBox grownLaterally(double d) const;
  // The smallest edge length.
  double minExtent() const;
  // Volume (area, in 2D).
  double volume() const;
  // L-infinity distance from a point (0 when inside). Inline: it is the
  // innermost operation of the nearest-conductor query.
  double linfDistance(const Vec<D>& p) const;
  // L-infinity gap to another box (0 when they touch or overlap).
  double linfGap(const AlignedBox& other) const;

  Vec<D> lo;
  Vec<D> hi;
};
using Box = AlignedBox<3>;
// A rectangle in the x-z plane of a cross section, in µm.
using Rect = AlignedBox<2>;

// Conductors above a grounded plane at z = 0. The domain is open laterally
// and above; the ground plane is the only fixed boundary.
class Geometry
{
 public:
  int addNet(std::string_view name);
  // Adds a conductor box to a net. The box must lie above the ground plane.
  void addBox(int net, const Box& box);
  // Ties a net to the ground plane: walks ending on it count as ground, and
  // it cannot be a master.
  void setGrounded(int net);
  // The x-y window the geometry was taken from, when it is a part of a
  // larger layout: conductors outside it are missing. Solves then estimate
  // how much the window matters (CapRow::window_leakage).
  void setWindow(const AlignedBox<2>& xy);

  int netCount() const { return static_cast<int>(net_names_.size()); }
  const std::string& netName(int net) const { return net_names_.at(net); }
  bool grounded(int net) const { return grounded_.at(net); }
  const std::vector<Box>& boxes() const { return boxes_; }
  int boxNet(int box) const { return box_nets_[box]; }
  const std::optional<AlignedBox<2>>& window() const { return window_; }

 private:
  std::vector<std::string> net_names_;
  std::vector<bool> grounded_;
  std::vector<Box> boxes_;
  std::vector<int> box_nets_;
  std::optional<AlignedBox<2>> window_;
};

// A cross section: conductors in the x-z plane, infinitely long along y,
// above a grounded plane at z = 0. Solving it gives capacitance per unit
// length.
class Geometry2D
{
 public:
  int addNet(std::string_view name);
  // Adds a conductor rectangle to a net. It must lie above the ground plane.
  void addRect(int net, const Rect& rect);

  int netCount() const { return static_cast<int>(net_names_.size()); }
  const std::string& netName(int net) const { return net_names_.at(net); }
  bool grounded(int) const { return false; }
  const std::vector<Rect>& rects() const { return rects_; }
  int rectNet(int rect) const { return rect_nets_[rect]; }

 private:
  std::vector<std::string> net_names_;
  std::vector<Rect> rects_;
  std::vector<int> rect_nets_;
};

template <int D>
AlignedBox<D> AlignedBox<D>::empty()
{
  AlignedBox box;
  box.lo.fill(std::numeric_limits<double>::max());
  box.hi.fill(std::numeric_limits<double>::lowest());
  return box;
}

template <int D>
bool AlignedBox<D>::contains(const AlignedBox& other) const
{
  for (int k = 0; k < D; k++) {
    if (other.lo[k] < lo[k] || other.hi[k] > hi[k]) {
      return false;
    }
  }
  return true;
}

template <int D>
bool AlignedBox<D>::overlapsOpen(const AlignedBox& other) const
{
  for (int k = 0; k < D; k++) {
    if (!(lo[k] < other.hi[k] && other.lo[k] < hi[k])) {
      return false;
    }
  }
  return true;
}

template <int D>
bool AlignedBox<D>::overlapsClosed(const AlignedBox& other) const
{
  for (int k = 0; k < D; k++) {
    if (hi[k] < other.lo[k] || other.hi[k] < lo[k]) {
      return false;
    }
  }
  return true;
}

template <int D>
AlignedBox<D> AlignedBox<D>::intersection(const AlignedBox& other) const
{
  AlignedBox box;
  for (int k = 0; k < D; k++) {
    box.lo[k] = std::max(lo[k], other.lo[k]);
    box.hi[k] = std::min(hi[k], other.hi[k]);
  }
  return box;
}

template <int D>
void AlignedBox<D>::include(const AlignedBox& other)
{
  for (int k = 0; k < D; k++) {
    lo[k] = std::min(lo[k], other.lo[k]);
    hi[k] = std::max(hi[k], other.hi[k]);
  }
}

template <int D>
AlignedBox<D> AlignedBox<D>::grown(const double d) const
{
  AlignedBox box = *this;
  for (int k = 0; k < D; k++) {
    box.lo[k] -= d;
    box.hi[k] += d;
  }
  return box;
}

template <int D>
AlignedBox<D> AlignedBox<D>::grownLaterally(const double d) const
{
  AlignedBox box = *this;
  for (int k = 0; k < D - 1; k++) {
    box.lo[k] -= d;
    box.hi[k] += d;
  }
  return box;
}

template <int D>
double AlignedBox<D>::minExtent() const
{
  double extent = std::numeric_limits<double>::max();
  for (int k = 0; k < D; k++) {
    extent = std::min(extent, hi[k] - lo[k]);
  }
  return extent;
}

template <int D>
double AlignedBox<D>::volume() const
{
  double v = 1;
  for (int k = 0; k < D; k++) {
    v *= hi[k] - lo[k];
  }
  return v;
}

template <int D>
double AlignedBox<D>::linfDistance(const Vec<D>& p) const
{
  double d = 0;
  for (int k = 0; k < D; k++) {
    d = std::max({d, lo[k] - p[k], p[k] - hi[k]});
  }
  return d;
}

template <int D>
double AlignedBox<D>::linfGap(const AlignedBox& other) const
{
  double d = 0;
  for (int k = 0; k < D; k++) {
    d = std::max({d, other.lo[k] - hi[k], lo[k] - other.hi[k]});
  }
  return d;
}

}  // namespace fsv

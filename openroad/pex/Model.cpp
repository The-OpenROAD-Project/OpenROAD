// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/Model.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pex {

namespace {

// A grid of a table: non-empty, strictly ascending, finite, and positive
// when it must be.
void requireGrid(const char* name,
                 const std::vector<double>& grid,
                 const bool positive)
{
  if (grid.empty()) {
    throw std::invalid_argument(std::string(name) + " grid is empty");
  }
  for (size_t i = 0; i < grid.size(); i++) {
    if (!std::isfinite(grid[i]) || (positive && grid[i] <= 0)) {
      throw std::invalid_argument(std::string(name) + " grid has a value "
                                  + std::to_string(grid[i]));
    }
    if (i > 0 && grid[i] <= grid[i - 1]) {
      throw std::invalid_argument(std::string(name) + " grid is not ascending");
    }
  }
}

void requireFinite(const char* name, const double value)
{
  if (!std::isfinite(value)) {
    throw std::invalid_argument(std::string(name) + " value is not finite");
  }
}

void requireIndex(const char* name, const int index, const int count)
{
  if (index < 0 || index >= count) {
    throw std::invalid_argument(std::string(name) + " index "
                                + std::to_string(index) + " is off the grid");
  }
}

}  // namespace

LateralTable::LateralTable(std::vector<double> widths,
                           std::vector<double> spacings)
    : widths_(std::move(widths)), spacings_(std::move(spacings))
{
  requireGrid("lateral width", widths_, true);
  requireGrid("lateral spacing", spacings_, true);
  const int spacing_count = spacingCount();
  values_.assign(widths_.size() * spacing_count * spacing_count, LateralCap{});
}

int LateralTable::index(const int width, const int left, const int right) const
{
  const int spacing_count = spacingCount();
  return (width * spacing_count + left) * spacing_count + right;
}

void LateralTable::set(const int width,
                       const int left,
                       const int right,
                       const LateralCap& cap)
{
  requireIndex("lateral width", width, widthCount());
  requireIndex("lateral left spacing", left, spacingCount());
  requireIndex("lateral right spacing", right, spacingCount());
  for (const double value :
       {cap.ground, cap.left, cap.right, cap.below, cap.above}) {
    requireFinite("lateral", value);
  }
  values_[index(width, left, right)] = cap;
  if (left != right) {
    LateralCap mirror = cap;
    std::swap(mirror.left, mirror.right);
    // The mirror swaps the sides.
    // NOLINTNEXTLINE(readability-suspicious-call-argument)
    values_[index(width, right, left)] = mirror;
  }
}

CrossingTable::CrossingTable(std::vector<double> gaps,
                             std::vector<CrossingShare> values,
                             std::vector<double> spacings)
    : gaps_(std::move(gaps)),
      spacings_(std::move(spacings)),
      values_(std::move(values))
{
  requireGrid("crossing gap", gaps_, true);
  if (!spacings_.empty()) {
    requireGrid("crossing spacing", spacings_, true);
  }
  if (values_.size() != gaps_.size() * spacingCount()) {
    throw std::invalid_argument(
        "crossing table has " + std::to_string(values_.size()) + " values for "
        + std::to_string(gaps_.size()) + " gaps and "
        + std::to_string(spacingCount()) + " spacing columns");
  }
  for (const CrossingShare& share : values_) {
    requireFinite("crossing", share.total);
    requireFinite("crossing", share.cross);
  }
  for (int column = 0; column < spacingCount(); column++) {
    double gap_lo = 0;
    CrossingShare kept_lo{.total = 0, .cross = 0};
    CrossingShare sum{.total = 0, .cross = 0};
    for (size_t i = 0; i < gaps_.size(); i++) {
      const double gap_hi = gaps_[i];
      const CrossingShare& share = at(column, static_cast<int>(i));
      const CrossingShare kept_hi{
          .total = gap_hi * share.total,
          .cross = gap_hi * share.cross,
      };
      const CrossingShare rate{
          .total = std::clamp(
              (kept_hi.total - kept_lo.total) / (gap_hi - gap_lo), 0.0, 1.0),
          .cross = std::clamp(
              (kept_hi.cross - kept_lo.cross) / (gap_hi - gap_lo), 0.0, 1.0),
      };
      sum.total += rate.total * (gap_hi - gap_lo);
      sum.cross += rate.cross * (gap_hi - gap_lo);
      rates_.push_back(rate);
      sums_.push_back(sum);
      gap_lo = gap_hi;
      kept_lo = kept_hi;
    }
  }
}

CrossingShare CrossingTable::kept(const int spacing,
                                  const double distance) const
{
  // The gaps at or below `distance` count whole; the next one in part.
  const size_t gap_count = gaps_.size();
  const size_t next_gap
      = std::ranges::upper_bound(gaps_, distance) - gaps_.begin();
  const size_t base = spacing * gap_count;
  CrossingShare sum{.total = 0, .cross = 0};
  if (next_gap > 0) {
    sum = sums_[base + next_gap - 1];
  }
  const double gap_lo = next_gap > 0 ? gaps_[next_gap - 1] : 0;
  if (next_gap < gap_count && gap_lo < distance) {
    const CrossingShare& rate = rates_[base + next_gap];
    sum.total += rate.total * (distance - gap_lo);
    sum.cross += rate.cross * (distance - gap_lo);
  }
  return sum;
}

void CrossingTable::setReach(CrossingReach reach)
{
  if (!(reach.width > 0) || !std::isfinite(reach.width)) {
    throw std::invalid_argument(
        "crossing reach needs a finite, positive width");
  }
  requireGrid("crossing reach past", reach.past, false);
  requireGrid("crossing reach extent", reach.extents, false);
  if (reach.past.front() != 0 || reach.extents.front() != 0) {
    throw std::invalid_argument("crossing reach grids start at 0");
  }
  if (reach.values.size() != reach.past.size() * reach.extents.size()) {
    throw std::invalid_argument(
        "crossing reach has " + std::to_string(reach.values.size())
        + " values for " + std::to_string(reach.past.size()) + " x "
        + std::to_string(reach.extents.size()));
  }
  for (const CrossingShare& share : reach.values) {
    requireFinite("crossing reach", share.total);
    requireFinite("crossing reach", share.cross);
  }
  reach_ = std::move(reach);
}

DiagonalTable::DiagonalTable(std::vector<double> widths,
                             std::vector<double> gaps,
                             std::vector<double> spacings,
                             std::vector<double> far_spacings)
    : widths_(std::move(widths)),
      gaps_(std::move(gaps)),
      spacings_(std::move(spacings)),
      far_spacings_(std::move(far_spacings))
{
  requireGrid("diagonal width", widths_, true);
  requireGrid("diagonal gap", gaps_, false);
  requireGrid("diagonal spacing", spacings_, true);
  requireGrid("diagonal far spacing", far_spacings_, true);
  values_.assign(widths_.size() * gaps_.size() * spacingCount() * farCount(),
                 DiagonalCap{});
}

int DiagonalTable::index(const int width,
                         const int gap,
                         const int spacing,
                         const int far) const
{
  return ((width * gapCount() + gap) * spacingCount() + spacing) * farCount()
         + far;
}

void DiagonalTable::set(const int width,
                        const int gap,
                        const int spacing,
                        const int far,
                        const DiagonalCap& cap)
{
  requireIndex("diagonal width", width, widthCount());
  requireIndex("diagonal gap", gap, gapCount());
  requireIndex("diagonal spacing", spacing, spacingCount());
  requireIndex("diagonal far spacing", far, farCount());
  for (const double value :
       {cap.coupling, cap.total_delta, cap.lateral_delta, cap.plane_delta}) {
    requireFinite("diagonal", value);
  }
  values_[index(width, gap, spacing, far)] = cap;
}

EndTable::EndTable(std::vector<double> widths,
                   std::vector<double> spacings,
                   std::vector<double> gaps)
    : widths_(std::move(widths)),
      spacings_(std::move(spacings)),
      gaps_(std::move(gaps))
{
  requireGrid("end width", widths_, true);
  if (!spacings_.empty()) {
    requireGrid("end spacing", spacings_, true);
  }
  if (!gaps_.empty()) {
    requireGrid("end gap", gaps_, true);
  }
  values_.resize(widths_.size() * spacingCount() * gapCount());
}

int EndTable::index(const int width, const int spacing, const int gap) const
{
  return (((width * spacingCount()) + spacing) * gapCount()) + gap;
}

void EndTable::set(const int width,
                   const int spacing,
                   const int gap,
                   const EndValue& value)
{
  requireIndex("end width", width, static_cast<int>(widths_.size()));
  requireIndex("end spacing", spacing, spacingCount());
  requireIndex("end gap", gap, gapCount());
  for (const double part :
       {value.total, value.below, value.above, value.lateral, value.facing}) {
    requireFinite("end", part);
  }
  values_[index(width, spacing, gap)] = value;
}

EndSides EndTable::sides(const int width, const int left, const int right) const
{
  if (left == right) {
    const EndValue& value = at(width, left, gapCount() - 1);
    return {
        .total = value.total,
        .below = value.below,
        .above = value.above,
        .left = value.lateral / 2,
        .right = value.lateral / 2,
    };
  }
  return sides_.at(sideIndex(width, left, right));
}

int EndTable::sideIndex(const int width, const int left, const int right) const
{
  const int spacing_count = spacingCount();
  return (((width * spacing_count) + left) * spacing_count) + right;
}

void EndTable::setSides(const int width,
                        const int left,
                        const int right,
                        const EndSides& value)
{
  requireIndex("end width", width, static_cast<int>(widths_.size()));
  requireIndex("end spacing", left, spacingCount());
  requireIndex("end spacing", right, spacingCount());
  if (left >= right) {
    throw std::invalid_argument("end sides need the left spacing first");
  }
  for (const double part :
       {value.total, value.below, value.above, value.left, value.right}) {
    requireFinite("end", part);
  }
  if (sides_.empty()) {
    sides_.resize(widths_.size() * spacingCount() * spacingCount());
  }
  sides_[sideIndex(width, left, right)] = value;
  // The mirror swaps the sides.
  // NOLINTNEXTLINE(readability-suspicious-call-argument)
  sides_[sideIndex(width, right, left)] = {
      .total = value.total,
      .below = value.below,
      .above = value.above,
      .left = value.right,
      .right = value.left,
  };
}

void EndTable::setCorners(const int width, const Corners& value)
{
  requireIndex("end width", width, static_cast<int>(widths_.size()));
  for (const CornerValue& corner : {value.inner, value.outer}) {
    for (const double part : {corner.total, corner.below, corner.above}) {
      requireFinite("corner", part);
    }
  }
  if (corners_.empty()) {
    corners_.resize(widths_.size());
  }
  corners_[width] = value;
}

LateralTable& Model::addLateral(const LateralKey& key, LateralTable table)
{
  return laterals_.insert_or_assign(key, std::move(table)).first->second;
}

const LateralTable* Model::lateral(const LateralKey& key) const
{
  const auto it = laterals_.find(key);
  return it == laterals_.end() ? nullptr : &it->second;
}

namespace {

// The grid interval around `value`, interpolating in the logarithm; `value`
// is clamped to the grid.
Bracket bracketLog(const std::vector<double>& grid, const double value)
{
  if (grid.empty()) {
    throw std::out_of_range("empty table grid");
  }
  if (value <= grid.front() || grid.size() == 1) {
    return {.lo = 0, .hi = 0, .mix = 0};
  }
  if (value >= grid.back()) {
    const int last = static_cast<int>(grid.size()) - 1;
    return {.lo = last, .hi = last, .mix = 0};
  }
  const int hi
      = static_cast<int>(std::ranges::upper_bound(grid, value) - grid.begin());
  const int lo = hi - 1;
  const double mix = std::log(value / grid[lo]) / std::log(grid[hi] / grid[lo]);
  return {.lo = lo, .hi = hi, .mix = mix};
}

// The grid interval around `value`, interpolating linearly; `value` is
// clamped.
Bracket bracketLinear(const std::vector<double>& grid, const double value)
{
  if (grid.empty()) {
    throw std::out_of_range("empty table grid");
  }
  if (value <= grid.front() || grid.size() == 1) {
    return {.lo = 0, .hi = 0, .mix = 0};
  }
  if (value >= grid.back()) {
    const int last = static_cast<int>(grid.size()) - 1;
    return {.lo = last, .hi = last, .mix = 0};
  }
  const int hi
      = static_cast<int>(std::ranges::upper_bound(grid, value) - grid.begin());
  const int lo = hi - 1;
  return {
      .lo = lo,
      .hi = hi,
      .mix = (value - grid[lo]) / (grid[hi] - grid[lo]),
  };
}

// The value at `mix` of the way from `lo` to `hi`.
double linear(const double lo, const double hi, const double mix)
{
  return (1 - mix) * lo + mix * hi;
}

// A coupling interpolates geometrically when both of its ends are positive.
double couple(const double lo, const double hi, const double mix)
{
  if (mix == 0 || lo <= 0 || hi <= 0) {
    return linear(lo, hi, mix);
  }
  return std::exp(linear(std::log(lo), std::log(hi), mix));
}

// The end at `mix` of the way from `lo` to `hi`, its couplings geometrically.
EndValue mixValues(const EndValue& lo, const EndValue& hi, const double mix)
{
  return {
      .total = linear(lo.total, hi.total, mix),
      .below = linear(lo.below, hi.below, mix),
      .above = linear(lo.above, hi.above, mix),
      .lateral = couple(lo.lateral, hi.lateral, mix),
      .facing = couple(lo.facing, hi.facing, mix),
  };
}

// The different-sided end at `mix` of the way from `lo` to `hi`, its
// couplings geometrically.
EndSides mixSides(const EndSides& lo, const EndSides& hi, const double mix)
{
  return {
      .total = linear(lo.total, hi.total, mix),
      .below = linear(lo.below, hi.below, mix),
      .above = linear(lo.above, hi.above, mix),
      .left = couple(lo.left, hi.left, mix),
      .right = couple(lo.right, hi.right, mix),
  };
}

// A spacing beyond the grid, or negative, is no neighbor: the open column.
Bracket bracketSpacing(const std::vector<double>& grid, const double spacing)
{
  if (spacing < 0 || grid.empty() || spacing > grid.back()) {
    const int open = static_cast<int>(grid.size());
    return {.lo = open, .hi = open, .mix = 0};
  }
  return bracketLog(grid, spacing);
}

}  // namespace

LateralCap Model::lateral(const LateralKey& key,
                          const double width,
                          const double left,
                          const double right) const
{
  const LateralTable* table = lateral(key);
  if (table == nullptr) {
    throw std::out_of_range("no lateral table for layer " + key.layer
                            + " below " + key.below + " above " + key.above);
  }
  return lateral(*table, width, left, right);
}

LateralCap Model::lateral(const LateralTable& table,
                          const double width,
                          const double left,
                          const double right)
{
  return lateral(table, lateralPoint(table, width, left, right));
}

LateralPoint Model::lateralPoint(const LateralTable& table,
                                 const double width,
                                 const double left,
                                 const double right)
{
  LateralPoint point;
  point.width = bracketLinear(table.widths(), width);
  // Past the widest wire, the ground and the plane couplings grow with the
  // width along the last segment; the lateral couplings stay.
  point.extended = point.width;
  const int width_count = static_cast<int>(table.widths().size());
  if (width_count >= 2 && width > table.widths().back()) {
    const std::vector<double>& widths = table.widths();
    point.extended = {
        .lo = width_count - 2,
        .hi = width_count - 1,
        .mix = (width - widths[width_count - 2])
               / (widths[width_count - 1] - widths[width_count - 2]),
    };
  }
  point.left = bracketSpacing(table.spacings(), left);
  point.right = bracketSpacing(table.spacings(), right);
  return point;
}

LateralCap Model::lateral(const LateralTable& table, const LateralPoint& point)
{
  const Bracket& width_bracket = point.width;
  const Bracket& extended_bracket = point.extended;
  const Bracket& left_bracket = point.left;
  const Bracket& right_bracket = point.right;
  // Over the right spacing, then the left, then the width. A coupling
  // interpolates geometrically along its own side's spacing.
  auto overRight = [&](const int width_index, const int left_index) {
    const LateralCap& cap_lo
        = table.at(width_index, left_index, right_bracket.lo);
    const LateralCap& cap_hi
        = table.at(width_index, left_index, right_bracket.hi);
    LateralCap out;
    out.ground = linear(cap_lo.ground, cap_hi.ground, right_bracket.mix);
    out.left = linear(cap_lo.left, cap_hi.left, right_bracket.mix);
    out.right = couple(cap_lo.right, cap_hi.right, right_bracket.mix);
    out.below = linear(cap_lo.below, cap_hi.below, right_bracket.mix);
    out.above = linear(cap_lo.above, cap_hi.above, right_bracket.mix);
    return out;
  };
  auto overLeft = [&](const int width_index) {
    const LateralCap cap_lo = overRight(width_index, left_bracket.lo);
    const LateralCap cap_hi = overRight(width_index, left_bracket.hi);
    LateralCap out;
    out.ground = linear(cap_lo.ground, cap_hi.ground, left_bracket.mix);
    out.left = couple(cap_lo.left, cap_hi.left, left_bracket.mix);
    out.right = linear(cap_lo.right, cap_hi.right, left_bracket.mix);
    out.below = linear(cap_lo.below, cap_hi.below, left_bracket.mix);
    out.above = linear(cap_lo.above, cap_hi.above, left_bracket.mix);
    return out;
  };
  const LateralCap extended_cap_lo = overLeft(extended_bracket.lo);
  const LateralCap extended_cap_hi = overLeft(extended_bracket.hi);
  LateralCap out;
  out.ground = linear(
      extended_cap_lo.ground, extended_cap_hi.ground, extended_bracket.mix);
  out.below = linear(
      extended_cap_lo.below, extended_cap_hi.below, extended_bracket.mix);
  out.above = linear(
      extended_cap_lo.above, extended_cap_hi.above, extended_bracket.mix);
  // Within the widths the two brackets are one.
  const bool same = extended_bracket.lo == width_bracket.lo
                    && extended_bracket.hi == width_bracket.hi
                    && extended_bracket.mix == width_bracket.mix;
  const LateralCap width_cap_lo
      = same ? extended_cap_lo : overLeft(width_bracket.lo);
  const LateralCap width_cap_hi
      = same ? extended_cap_hi : overLeft(width_bracket.hi);
  out.left = linear(width_cap_lo.left, width_cap_hi.left, width_bracket.mix);
  out.right = linear(width_cap_lo.right, width_cap_hi.right, width_bracket.mix);
  return out;
}

CrossingTable& Model::addCrossing(const CrossingKey& key, CrossingTable table)
{
  return crossings_.insert_or_assign(key, std::move(table)).first->second;
}

const CrossingTable* Model::crossing(const CrossingKey& key) const
{
  const auto it = crossings_.find(key);
  return it == crossings_.end() ? nullptr : &it->second;
}

namespace {

const CrossingTable& requireCrossing(const Model& model, const CrossingKey& key)
{
  const CrossingTable* table = model.crossing(key);
  if (table == nullptr) {
    throw std::out_of_range("no crossing table for layer " + key.layer
                            + " under or over " + key.cover);
  }
  return *table;
}

// The amount of the plane's effect kept over a gap, gap × share, is
// linear between the tabulated gaps (from 0 at a gap of 0) and constant
// past the last. Its slope on each segment is the one-sided share there,
// held within [0, 1]: a table whose kept amount dips from one gap to the
// next (solver noise at a saturated gap) keeps the last amount instead of
// taking any away.
struct Segment
{
  double gap_lo;  // the segment's gaps
  double gap_hi;
  double rate;  // the one-sided share along it
};

// The segment holding `distance` in a spacing's column, with `distance` past
// the last gap on a final segment of rate 0.
Segment segmentAt(const CrossingTable& table,
                  const int column,
                  const double distance,
                  const bool cross)
{
  auto value = [&](const int gap_index) {
    const CrossingShare& share = table.at(column, gap_index);
    return cross ? share.cross : share.total;
  };
  double gap_lo = 0;
  double kept_lo = 0;
  for (size_t i = 0; i < table.gaps().size(); i++) {
    const double gap_hi = table.gaps()[i];
    const double kept_hi = gap_hi * value(static_cast<int>(i));
    if (distance <= gap_hi) {
      return {
          .gap_lo = gap_lo,
          .gap_hi = gap_hi,
          .rate = std::clamp((kept_hi - kept_lo) / (gap_hi - gap_lo), 0.0, 1.0),
      };
    }
    gap_lo = gap_hi;
    kept_lo = kept_hi;
  }
  return {
      .gap_lo = gap_lo,
      .gap_hi = std::numeric_limits<double>::infinity(),
      .rate = 0,
  };
}

// A per-column value over the two sides' spacings: each side half, from
// its spacing's column, interpolated in the spacing's logarithm.
template <class F>
CrossingShare overSides(const CrossingSides& sides, F&& column)
{
  auto side = [&](const Bracket& bracket) {
    const CrossingShare lo = column(bracket.lo);
    const CrossingShare hi = bracket.hi == bracket.lo ? lo : column(bracket.hi);
    return CrossingShare{
        .total = linear(lo.total, hi.total, bracket.mix),
        .cross = linear(lo.cross, hi.cross, bracket.mix),
    };
  };
  const CrossingShare left = side(sides.left);
  const CrossingShare right = sides.same ? left : side(sides.right);
  return {
      .total = (left.total + right.total) / 2,
      .cross = (left.cross + right.cross) / 2,
  };
}

}  // namespace

CrossingShare Model::crossingKept(const CrossingKey& key,
                                  const double distance,
                                  const double left,
                                  const double right) const
{
  return crossingKept(requireCrossing(*this, key), distance, left, right);
}

CrossingShare Model::crossingKept(const CrossingTable& table,
                                  const double distance,
                                  const double left,
                                  const double right)
{
  if (distance <= 0) {
    return {.total = 0, .cross = 0};
  }
  return crossingKept(table, distance, crossingSides(table, left, right));
}

CrossingSides Model::crossingSides(const CrossingTable& table,
                                   const double left,
                                   const double right)
{
  const Bracket left_bracket = bracketSpacing(table.spacings(), left);
  if (left == right) {
    return {.left = left_bracket, .right = left_bracket, .same = true};
  }
  return {
      .left = left_bracket,
      .right = bracketSpacing(table.spacings(), right),
      .same = false,
  };
}

CrossingShare Model::crossingKept(const CrossingTable& table,
                                  const double distance,
                                  const CrossingSides& sides)
{
  if (distance <= 0) {
    return {.total = 0, .cross = 0};
  }
  return overSides(
      sides, [&](const int column) { return table.kept(column, distance); });
}

CrossingShare Model::crossing(const CrossingKey& key,
                              const double gap,
                              const double left,
                              const double right) const
{
  if (gap <= 0) {
    requireCrossing(*this, key);
    return {.total = 1, .cross = 1};
  }
  const CrossingShare kept = crossingKept(key, gap, left, right);
  return {.total = kept.total / gap, .cross = kept.cross / gap};
}

CrossingShare Model::crossingOneSided(const CrossingKey& key,
                                      const double distance,
                                      const double left,
                                      const double right) const
{
  const CrossingTable& table = requireCrossing(*this, key);
  if (distance <= 0) {
    return {.total = 1, .cross = 1};
  }
  return overSides(crossingSides(table, left, right), [&](const int column) {
    return CrossingShare{
        .total = segmentAt(table, column, distance, false).rate,
        .cross = segmentAt(table, column, distance, true).rate,
    };
  });
}

CrossingShare Model::crossingReach(const CrossingKey& key,
                                   const double from,
                                   const double to,
                                   const double extent_a,
                                   const double extent_b,
                                   const double left,
                                   const double right) const
{
  const CrossingTable& table = requireCrossing(*this, key);
  const CrossingTable* reach_table = &table;
  if (!reach_table->hasReach() && !key.opposite.empty()) {
    if (const CrossingTable* plain
        = crossing({.layer = key.layer, .cover = key.cover, .opposite = ""})) {
      reach_table = plain;
    }
  }
  return crossingReach(
      table, *reach_table, from, to, extent_a, extent_b, left, right);
}

CrossingShare Model::crossingReach(const CrossingTable& table,
                                   const CrossingTable& reach,
                                   const double from,
                                   const double to,
                                   const double extent_a,
                                   const double extent_b,
                                   const double left,
                                   const double right)
{
  if (!reach.hasReach() || to <= 0) {
    const CrossingShare none;
    return crossingReachKept(reach, from, to, extent_a, extent_b, none, none);
  }
  return crossingReachKept(
      reach,
      from,
      to,
      extent_a,
      extent_b,
      crossingKept(table, std::max(0.0, from), left, right),
      crossingKept(table, to, left, right));
}

CrossingShare Model::crossingReachKept(const CrossingTable& reach,
                                       const double from,
                                       const double to,
                                       const double extent_a,
                                       const double extent_b,
                                       const CrossingShare& kept_from,
                                       const CrossingShare& kept_to)
{
  if (!reach.hasReach()) {
    return {.total = 1, .cross = 1};
  }
  const CrossingReach& crossing_reach = reach.reach();
  auto ratio = [&](const double distance, const double extent) {
    if (extent >= crossing_reach.extents.back()) {
      return CrossingShare{.total = 1, .cross = 1};
    }
    const Bracket past_bracket = bracketLinear(crossing_reach.past, distance);
    const Bracket extent_bracket
        = bracketLinear(crossing_reach.extents, std::max(0.0, extent));
    CrossingShare out;
    for (const auto& [past_index, past_weight] : {
             std::pair{past_bracket.lo, 1 - past_bracket.mix},
             std::pair{past_bracket.hi, past_bracket.mix},
         }) {
      for (const auto& [extent_index, extent_weight] : {
               std::pair{extent_bracket.lo, 1 - extent_bracket.mix},
               std::pair{extent_bracket.hi, extent_bracket.mix},
           }) {
        out.total += past_weight * extent_weight
                     * crossing_reach.at(past_index, extent_index).total;
        out.cross += past_weight * extent_weight
                     * crossing_reach.at(past_index, extent_index).cross;
      }
    }
    return out;
  };
  auto both = [&](const double distance) {
    const CrossingShare ratio_a = ratio(distance, extent_a);
    const CrossingShare ratio_b = ratio(distance, extent_b);
    return CrossingShare{
        .total = (ratio_a.total + ratio_b.total) / 2,
        .cross = (ratio_a.cross + ratio_b.cross) / 2,
    };
  };
  const CrossingShare at_to = both(std::max(0.0, to));
  if (to <= 0) {
    return at_to;
  }
  const double clamped_from = std::max(0.0, from);
  const CrossingShare at_from = both(clamped_from);
  const CrossingShare& kept_at_from = kept_from;
  const CrossingShare& kept_at_to = kept_to;
  auto part = [&](const double kept_lo,
                  const double kept_hi,
                  const double ratio_lo,
                  const double ratio_hi) {
    const double effect_lo = (crossing_reach.width + kept_lo) / 2;
    const double effect_hi = (crossing_reach.width + kept_hi) / 2;
    if (effect_hi - effect_lo <= 1e-12) {
      return ratio_hi;
    }
    return std::clamp(((ratio_hi * effect_hi) - (ratio_lo * effect_lo))
                          / (effect_hi - effect_lo),
                      0.0,
                      2.0);
  };
  return {
      .total
      = part(kept_at_from.total, kept_at_to.total, at_from.total, at_to.total),
      .cross
      = part(kept_at_from.cross, kept_at_to.cross, at_from.cross, at_to.cross),
  };
}

DiagonalTable& Model::addDiagonal(const DiagonalKey& key, DiagonalTable table)
{
  return diagonals_.insert_or_assign(key, std::move(table)).first->second;
}

const DiagonalTable* Model::diagonal(const DiagonalKey& key) const
{
  const auto it = diagonals_.find(key);
  return it == diagonals_.end() ? nullptr : &it->second;
}

DiagonalCap Model::diagonal(const DiagonalKey& key,
                            const double width,
                            const double gap,
                            const double spacing,
                            const double far_spacing) const
{
  const DiagonalTable* table = diagonal(key);
  if (table == nullptr) {
    throw std::out_of_range("no diagonal table for layer " + key.layer
                            + " beside " + key.other);
  }
  return diagonal(*table, width, gap, spacing, far_spacing);
}

DiagonalCap Model::diagonal(const DiagonalTable& table,
                            const double width,
                            const double gap,
                            const double spacing,
                            const double far_spacing)
{
  // Past the last gap the parallel wire adds nothing, so that what a
  // piece sees ends at a known distance (Evaluator::radius).
  if (gap > table.gaps().back()) {
    return {};
  }
  const Bracket width_bracket = bracketLog(table.widths(), width);
  const Bracket gap_bracket = bracketLinear(table.gaps(), gap);
  const Bracket spacing_bracket = bracketSpacing(table.spacings(), spacing);
  const Bracket far_bracket = bracketSpacing(table.farSpacings(), far_spacing);
  DiagonalCap out;
  for (const auto& [width_index, width_weight] : {
           std::pair{width_bracket.lo, 1 - width_bracket.mix},
           std::pair{width_bracket.hi, width_bracket.mix},
       }) {
    for (const auto& [gap_index, gap_weight] : {
             std::pair{gap_bracket.lo, 1 - gap_bracket.mix},
             std::pair{gap_bracket.hi, gap_bracket.mix},
         }) {
      for (const auto& [spacing_index, spacing_weight] : {
               std::pair{spacing_bracket.lo, 1 - spacing_bracket.mix},
               std::pair{spacing_bracket.hi, spacing_bracket.mix},
           }) {
        for (const auto& [far_index, far_weight] : {
                 std::pair{far_bracket.lo, 1 - far_bracket.mix},
                 std::pair{far_bracket.hi, far_bracket.mix},
             }) {
          const double weight
              = width_weight * gap_weight * spacing_weight * far_weight;
          if (weight == 0) {
            continue;
          }
          const DiagonalCap& cap
              = table.at(width_index, gap_index, spacing_index, far_index);
          out.coupling += weight * cap.coupling;
          out.total_delta += weight * cap.total_delta;
          out.lateral_delta += weight * cap.lateral_delta;
          out.plane_delta += weight * cap.plane_delta;
        }
      }
    }
  }
  return out;
}

EndTable& Model::addEnd(const LateralKey& key, EndTable table)
{
  return ends_.insert_or_assign(key, std::move(table)).first->second;
}

const EndTable* Model::end(const LateralKey& key) const
{
  const auto it = ends_.find(key);
  return it == ends_.end() ? nullptr : &it->second;
}

Corners Model::corners(const LateralKey& key, const double width) const
{
  const EndTable* table = end(key);
  if (table == nullptr) {
    throw std::out_of_range("no end table for layer " + key.layer + " below "
                            + key.below + " above " + key.above);
  }
  return corners(*table, width);
}

Corners Model::corners(const EndTable& table, const double width)
{
  if (!table.hasCorners()) {
    return {};
  }
  const Bracket width_bracket = bracketLinear(table.widths(), width);
  auto mix = [&](const CornerValue& corner_lo, const CornerValue& corner_hi) {
    return CornerValue{
        .total = linear(corner_lo.total, corner_hi.total, width_bracket.mix),
        .below = linear(corner_lo.below, corner_hi.below, width_bracket.mix),
        .above = linear(corner_lo.above, corner_hi.above, width_bracket.mix),
    };
  };
  const Corners& lo = table.corners(width_bracket.lo);
  const Corners& hi = table.corners(width_bracket.hi);
  return {.inner = mix(lo.inner, hi.inner), .outer = mix(lo.outer, hi.outer)};
}

EndCap Model::end(const LateralKey& key,
                  const double width,
                  const double left,
                  const double right,
                  const double gap) const
{
  const EndTable* table = end(key);
  if (table == nullptr) {
    throw std::out_of_range("no end table for layer " + key.layer + " below "
                            + key.below + " above " + key.above);
  }
  return end(*table, width, left, right, gap);
}

EndCap Model::end(const EndTable& table,
                  const double width,
                  const double left,
                  const double right,
                  const double gap)
{
  const Bracket width_bracket = bracketLinear(table.widths(), width);
  const Bracket gap_bracket = bracketSpacing(table.gaps(), gap);
  // The end with a spacing on both sides: over the gap, the spacing, then
  // linearly over the width.
  auto both = [&](const double spacing, const Bracket& over) {
    const Bracket spacing_bracket = bracketSpacing(table.spacings(), spacing);
    auto overGap = [&](const int width_index, const int spacing_index) {
      return mixValues(table.at(width_index, spacing_index, over.lo),
                       table.at(width_index, spacing_index, over.hi),
                       over.mix);
    };
    auto overSpacing = [&](const int width_index) {
      return mixValues(overGap(width_index, spacing_bracket.lo),
                       overGap(width_index, spacing_bracket.hi),
                       spacing_bracket.mix);
    };
    const EndValue value_lo = overSpacing(width_bracket.lo);
    const EndValue value_hi = overSpacing(width_bracket.hi);
    return EndValue{
        .total = linear(value_lo.total, value_hi.total, width_bracket.mix),
        .below = linear(value_lo.below, value_hi.below, width_bracket.mix),
        .above = linear(value_lo.above, value_hi.above, width_bracket.mix),
        .lateral
        = linear(value_lo.lateral, value_hi.lateral, width_bracket.mix),
        .facing = linear(value_lo.facing, value_hi.facing, width_bracket.mix),
    };
  };
  // Each side takes half of the end with its spacing on both.
  auto halves = [&](const Bracket& over) {
    const EndValue left_value = both(left, over);
    const EndValue right_value = left == right ? left_value : both(right, over);
    return EndCap{
        .total = (left_value.total + right_value.total) / 2,
        .below = (left_value.below + right_value.below) / 2,
        .above = (left_value.above + right_value.above) / 2,
        .left = left_value.lateral / 2,
        .right = right_value.lateral / 2,
        .facing = (left_value.facing + right_value.facing) / 2,
    };
  };
  const EndCap at_gap = halves(gap_bracket);
  if (!table.hasSides()) {
    return at_gap;
  }
  // The different-sided ends over both spacings, then the width.
  const Bracket left_bracket = bracketSpacing(table.spacings(), left);
  const Bracket right_bracket = bracketSpacing(table.spacings(), right);
  auto overSpacings = [&](const int width_index) {
    auto overRight = [&](const int left_index) {
      return mixSides(table.sides(width_index, left_index, right_bracket.lo),
                      table.sides(width_index, left_index, right_bracket.hi),
                      right_bracket.mix);
    };
    return mixSides(overRight(left_bracket.lo),
                    overRight(left_bracket.hi),
                    left_bracket.mix);
  };
  const EndSides sides_lo = overSpacings(width_bracket.lo);
  const EndSides sides_hi = overSpacings(width_bracket.hi);
  const EndSides sides{
      .total = linear(sides_lo.total, sides_hi.total, width_bracket.mix),
      .below = linear(sides_lo.below, sides_hi.below, width_bracket.mix),
      .above = linear(sides_lo.above, sides_hi.above, width_bracket.mix),
      .left = linear(sides_lo.left, sides_hi.left, width_bracket.mix),
      .right = linear(sides_lo.right, sides_hi.right, width_bracket.mix),
  };
  // A facing wire adds what it adds to the like-sided ends.
  const int open_gap = table.gapCount() - 1;
  const EndCap none
      = gap_bracket.lo == open_gap && gap_bracket.hi == open_gap
            ? at_gap
            : halves(Bracket{.lo = open_gap, .hi = open_gap, .mix = 0});
  return {
      .total = sides.total + at_gap.total - none.total,
      .below = sides.below + at_gap.below - none.below,
      .above = sides.above + at_gap.above - none.above,
      .left = std::max(0.0, sides.left + at_gap.left - none.left),
      .right = std::max(0.0, sides.right + at_gap.right - none.right),
      .facing = at_gap.facing,
  };
}

}  // namespace pex

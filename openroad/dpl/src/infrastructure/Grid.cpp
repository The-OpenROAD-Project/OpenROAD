// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include "infrastructure/Grid.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "boost/geometry/index/predicates.hpp"
#include "boost/icl/interval_map.hpp"
#include "boost/polygon/polygon.hpp"  // NOLINT(misc-include-cleaner) Boost polygon headers require a specific include order.
#include "boost/polygon/polygon_90_set_data.hpp"
#include "boost/polygon/rectangle_concept.hpp"
#include "boost/polygon/rectangle_data.hpp"
#include "dpl/Opendp.h"
#include "infrastructure/Coordinates.h"
#include "infrastructure/Objects.h"
#include "infrastructure/Padding.h"
#include "infrastructure/network.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "utl/Logger.h"

namespace dpl {

using std::max;
using std::min;

using utl::DPL;

using odb::dbBox;
using odb::dbRow;

using utl::format_as;  // NOLINT(misc-unused-using-decls)

namespace {

using SiteToOrientation = odb::PtrMap<odb::dbSite, odb::dbOrientType>;

template <typename MapType>
struct SitesCombiner
{
  using first_argument_type = MapType&;
  using second_argument_type = const MapType&;

  static MapType identity_element() { return MapType(); }

  void operator()(MapType& target, const MapType& source) const
  {
    target.insert(source.begin(), source.end());
  }
};

using RowSitesMap = boost::icl::interval_map<int,
                                             SiteToOrientation,
                                             boost::icl::total_absorber,
                                             std::less,
                                             SitesCombiner>;

// Count the base grid rows spanned by a cell of height `cell_height` using a
// hybrid site whose ROWPATTERN repeats vertically across the cell height.
GridY rowPatternGridHeight(const odb::dbSite* site, const int cell_height)
{
  const auto row_pattern = site->getRowPattern();
  const int pattern_size = static_cast<int>(row_pattern.size());
  if (pattern_size == 0 || cell_height <= 0) {
    return GridY{max(1, pattern_size)};
  }
  int pattern_height = 0;
  for (const auto& entry : row_pattern) {
    pattern_height += entry.site->getHeight();
  }
  if (pattern_height <= 0) {
    return GridY{pattern_size};
  }
  const int full_cycles = cell_height / pattern_height;
  int rem = cell_height % pattern_height;
  int rows = full_cycles * pattern_size;
  for (const auto& entry : row_pattern) {
    if (rem <= 0) {
      break;
    }
    rem -= entry.site->getHeight();
    ++rows;
  }
  return GridY{max(1, rows)};
}

}  // namespace

PixelPt::PixelPt(Pixel* pixel1, GridX grid_x, GridY grid_y)
    : pixel(pixel1), x(grid_x), y(grid_y)
{
}

////////////////////////////////////////////////////////////////

void Grid::clear()
{
  releasePixels();
  row_y_dbu_to_index_.clear();
  row_index_to_y_dbu_.clear();
  row_index_to_pixel_height_.clear();
  flat_row_sites_.clear();
  for (NetRectTree& tree : pin_blockages_) {
    tree.clear();
  }
  uniform_row_height_.reset();
  row_site_heights_.clear();
  contiguous_row_height_.reset();
}

void Grid::releasePixels()
{
  Pixels().swap(pixels_);
  std::vector<Group*>().swap(pixel_groups_);
  clearPaddingReservations();
}

void Grid::visitDbRows(odb::dbBlock* block,
                       const std::function<void(dbRow*)>& func) const
{
  for (auto row : block->getRows()) {
    // dpl doesn't deal with pads
    if (row->getSite()->getClass() != odb::dbSiteClass::PAD) {
      func(row);
    }
  }
}

void Grid::allocateGrid()
{
  const size_t total_pixels
      = static_cast<size_t>(row_count_.v) * row_site_count_.v;
  pixels_.assign(total_pixels, Pixel{});
  std::vector<Group*>().swap(pixel_groups_);
  clearPaddingReservations();

  flat_row_sites_.assign(row_count_.v, {});
}

void Grid::markHopeless(odb::dbBlock* block,
                        const int max_displacement_x,
                        const int max_displacement_y)
{
  namespace gtl = boost::polygon;
  using gtl::operators::operator+=;
  using gtl::operators::operator-=;

  gtl::polygon_90_set_data<int> hopeless;
  hopeless += gtl::rectangle_data<int>{0, 0, row_site_count_.v, row_count_.v};
  std::vector<gtl::rectangle_data<int>> reachable_rects;
  reachable_rects.reserve(block->getRows().size());

  const odb::Rect core = getCore();
  std::vector<RowSitesMap> row_sites(row_count_.v);

  // Fragmented row support; mark valid sites.
  visitDbRows(block, [&](odb::dbRow* db_row) {
    const odb::Point orig = db_row->getOrigin();

    const GridX x_start{(orig.x() - core.xMin()) / site_width_.v};
    const GridX x_end{x_start + db_row->getSiteCount()};
    const GridY y_row{gridSnapDownY(DbuY{orig.y() - core_.yMin()})};
    const int x_lo = max(0, x_start.v);
    const int x_hi = min(row_site_count_.v, x_end.v);
    if (x_lo < x_hi && y_row >= 0 && y_row < row_count_) {
      Pixel* row_pixels = &pixel(y_row, GridX{0});
      for (int x = x_lo; x < x_hi; x++) {
        row_pixels[x].is_valid = true;
      }
    }
    row_sites[y_row.v].add(
        {{x_start.v, x_end.v}, {{db_row->getSite(), db_row->getOrient()}}});

    // The safety margin is to avoid having only a very few sites
    // within the diamond search that may still lead to failures.
    // Clamp it for small displacement limits so valid sites and nearby
    // gaps within the budget remain reachable.
    const int safety = 20;
    const int x_margin
        = max(0, max_displacement_x - min(safety, max_displacement_x / 2));
    const int y_margin
        = max(0, max_displacement_y - min(safety, max_displacement_y / 2));
    const GridX xl = max(GridX{0}, x_start - x_margin);
    const GridX xh = min(row_site_count_, x_end + x_margin);

    const GridY yl = max(GridY{0}, y_row - y_margin);
    const GridY yh = min(row_count_, y_row + 1 + y_margin);
    if (xl < xh && yl < yh) {
      reachable_rects.emplace_back(xl.v, yl.v, xh.v, yh.v);
    }
  });

  gtl::polygon_90_set_data<int> reachable;
  reachable.insert(reachable_rects.begin(), reachable_rects.end());
  hopeless -= reachable;

  std::vector<gtl::rectangle_data<int>> rects;
  hopeless.get_rectangles(rects);
  for (const auto& rect : rects) {
    if (gtl::xl(rect) >= gtl::xh(rect)) {
      continue;
    }
    for (int y = gtl::yl(rect); y < gtl::yh(rect); y++) {
      Pixel* row_pixels = &pixel(GridY{y}, GridX{0});
      for (int x = gtl::xl(rect); x < gtl::xh(rect); x++) {
        row_pixels[x].is_hopeless = true;
      }
    }
  }

  flat_row_sites_.assign(row_count_.v, {});
  for (int y = 0; y < row_count_.v; ++y) {
    for (const auto& [interval, sites_orient] : row_sites[y]) {
      for (const auto& [site, orient] : sites_orient) {
        flat_row_sites_[y].push_back({
            .x_lo = interval.lower(),
            .x_hi = interval.upper(),
            .site = site,
            .orient = orient,
        });
      }
    }
  }
}

namespace {

int getPinRoutingLevel(odb::dbTechLayer* tech_layer)
{
  if (tech_layer == nullptr
      || tech_layer->getType() != odb::dbTechLayerType::Value::ROUTING) {
    return 0;
  }
  const int level = tech_layer->getRoutingLevel();
  return level <= kMaxPinLevel ? level : 0;
}

struct Interval1D
{
  int lo;
  int hi;
};

struct StripeBand
{
  int lo = 0;
  int hi = 0;
  int prefix_max_hi = 0;
  std::vector<Interval1D> spans;
};

// Indexes axis-aligned wire stripes on a single routing level so via boxes
// wholly covered by a stripe (or abutting collinear stripes) are filtered out
// before polygon boolean operations.
class StripeCover
{
 public:
  void build(const std::vector<odb::Rect>& wires)
  {
    std::vector<std::pair<std::pair<int, int>, Interval1D>> horiz_raw;
    std::vector<std::pair<std::pair<int, int>, Interval1D>> vert_raw;
    for (const odb::Rect& w : wires) {
      if (w.xMin() >= w.xMax() || w.yMin() >= w.yMax()) {
        continue;
      }
      if (w.dx() >= w.dy()) {
        horiz_raw.push_back(
            {{w.yMin(), w.yMax()}, {.lo = w.xMin(), .hi = w.xMax()}});
      } else {
        vert_raw.push_back(
            {{w.xMin(), w.xMax()}, {.lo = w.yMin(), .hi = w.yMax()}});
      }
    }
    buildBands(horiz_raw, horiz_bands_);
    buildBands(vert_raw, vert_bands_);
  }

  [[nodiscard]] bool contains(const odb::Rect& r) const
  {
    return bandsContain(horiz_bands_, r.yMin(), r.yMax(), r.xMin(), r.xMax())
           || bandsContain(vert_bands_, r.xMin(), r.xMax(), r.yMin(), r.yMax());
  }

 private:
  static void buildBands(
      std::vector<std::pair<std::pair<int, int>, Interval1D>>& raw,
      std::vector<StripeBand>& bands)
  {
    bands.clear();
    if (raw.empty()) {
      return;
    }
    std::ranges::sort(raw, [](const auto& a, const auto& b) {
      if (a.first != b.first) {
        return a.first < b.first;
      }
      return a.second.lo < b.second.lo;
    });
    for (const auto& [key, span] : raw) {
      if (bands.empty() || bands.back().lo != key.first
          || bands.back().hi != key.second) {
        StripeBand& band = bands.emplace_back();
        band.lo = key.first;
        band.hi = key.second;
        band.spans.push_back(span);
      } else {
        auto& spans = bands.back().spans;
        if (span.lo <= spans.back().hi) {
          spans.back().hi = std::max(spans.back().hi, span.hi);
        } else {
          spans.push_back(span);
        }
      }
    }
    int running_max = bands[0].hi;
    for (StripeBand& band : bands) {
      running_max = std::max(running_max, band.hi);
      band.prefix_max_hi = running_max;
    }
  }

  static bool spansContain(const std::vector<Interval1D>& spans,
                           const int lo,
                           const int hi)
  {
    auto it = std::ranges::upper_bound(spans, lo, {}, &Interval1D::lo);
    if (it == spans.begin()) {
      return false;
    }
    --it;
    return it->hi >= hi;
  }

  static bool bandsContain(const std::vector<StripeBand>& bands,
                           const int ortho_lo,
                           const int ortho_hi,
                           const int span_lo,
                           const int span_hi)
  {
    auto it = std::ranges::upper_bound(bands, ortho_lo, {}, &StripeBand::lo);
    while (it != bands.begin()) {
      --it;
      if (it->prefix_max_hi < ortho_hi) {
        break;
      }
      if (it->hi >= ortho_hi && spansContain(it->spans, span_lo, span_hi)) {
        return true;
      }
    }
    return false;
  }

  std::vector<StripeBand> horiz_bands_;
  std::vector<StripeBand> vert_bands_;
};

struct ViaLayerBox
{
  int level;
  odb::Rect rect;
};

struct CachedVia
{
  int origin_offset_x = 0;
  int origin_offset_y = 0;
  std::vector<ViaLayerBox> boxes;
};

// Caches routing-layer boxes in [1, kMaxPinLevel] per via master so millions
// of PDN via instances do not repeatedly unpack cut arrays and upper-metal
// boxes via dbSBox::getViaBoxes().
class ViaBoxCache
{
 public:
  const CachedVia& lookup(odb::dbSBox* sbox)
  {
    assert(sbox != nullptr && sbox->isVia());
    if (odb::dbVia* block_via = sbox->getBlockVia()) {
      return getOrBuild(block_via, block_vias_);
    }
    odb::dbTechVia* tech_via = sbox->getTechVia();
    assert(tech_via != nullptr);
    return getOrBuild(tech_via, tech_vias_);
  }

 private:
  template <typename ViaMaster>
  static const CachedVia& getOrBuild(
      ViaMaster* via_master,
      std::unordered_map<ViaMaster*, CachedVia>& cache)
  {
    auto [it, inserted] = cache.try_emplace(via_master);
    if (inserted) {
      CachedVia& entry = it->second;
      odb::dbBox* bbox = via_master->getBBox();
      assert(bbox != nullptr);
      entry.origin_offset_x = bbox->xMin();
      entry.origin_offset_y = bbox->yMin();
      for (odb::dbBox* box : via_master->getBoxes()) {
        const int level = getPinRoutingLevel(box->getTechLayer());
        if (level > 0) {
          const odb::Rect rect = box->getBox();
          if (rect.xMin() < rect.xMax() && rect.yMin() < rect.yMax()) {
            entry.boxes.push_back({.level = level, .rect = rect});
          }
        }
      }
    }
    return it->second;
  }

  std::unordered_map<odb::dbVia*, CachedVia> block_vias_;
  std::unordered_map<odb::dbTechVia*, CachedVia> tech_vias_;
};

// Coalesces co-located stacked-via or DRCFILL pads when one encloses the last.
void appendViaRect(std::vector<odb::Rect>& vec, const odb::Rect& r)
{
  if (r.xMin() >= r.xMax() || r.yMin() >= r.yMax()) {
    return;
  }
  if (!vec.empty()) {
    odb::Rect& prev = vec.back();
    if (prev.xMin() <= r.xMin() && r.xMax() <= prev.xMax()
        && prev.yMin() <= r.yMin() && r.yMax() <= prev.yMax()) {
      return;
    }
    if (r.xMin() <= prev.xMin() && prev.xMax() <= r.xMax()
        && r.yMin() <= prev.yMin() && prev.yMax() <= r.yMax()) {
      prev = r;
      return;
    }
  }
  vec.push_back(r);
}

class LevelWireSubtraction
{
 public:
  void init(std::vector<odb::Rect> wires)
  {
    wires_ = std::move(wires);
    stripe_cover_.build(wires_);
    std::ranges::sort(wires_, [](const odb::Rect& a, const odb::Rect& b) {
      return a.yMin() < b.yMin();
    });
    prefix_max_ymax_.resize(wires_.size());
    int running_ymax = std::numeric_limits<int>::min();
    for (size_t i = 0; i < wires_.size(); ++i) {
      running_ymax = std::max(running_ymax, wires_[i].yMax());
      prefix_max_ymax_[i] = running_ymax;
    }
  }

  template <typename EmitFn>
  void forEachExposedRect(std::vector<odb::Rect>& raw_via_rects, EmitFn&& emit)
  {
    namespace gtl = boost::polygon;
    using gtl::operators::operator+=;
    using gtl::operators::operator-=;

    filtered_.clear();
    for (const odb::Rect& r : raw_via_rects) {
      if (!stripe_cover_.contains(r)) {
        filtered_.push_back(r);
      }
    }
    std::vector<odb::Rect>().swap(raw_via_rects);
    if (filtered_.empty()) {
      return;
    }

    std::ranges::sort(filtered_, [](const odb::Rect& a, const odb::Rect& b) {
      if (a.yMin() != b.yMin()) {
        return a.yMin() < b.yMin();
      }
      return a.xMin() < b.xMin();
    });

    // Partition into strictly disjoint Y-bands (gap >= 1 DBU), then strictly
    // disjoint X-clusters within each Y-band so each connected/abutting group
    // can be resolved locally without a full-chip sweep-line pass.
    size_t b_begin = 0;
    while (b_begin < filtered_.size()) {
      const int band_ymin = filtered_[b_begin].yMin();
      int band_ymax = filtered_[b_begin].yMax();
      size_t b_end = b_begin + 1;
      while (b_end < filtered_.size() && filtered_[b_end].yMin() <= band_ymax) {
        band_ymax = std::max(band_ymax, filtered_[b_end].yMax());
        ++b_end;
      }

      collectBandWires(band_ymin, band_ymax);

      std::sort(filtered_.begin() + b_begin,
                filtered_.begin() + b_end,
                [](const odb::Rect& a, const odb::Rect& b) {
                  if (a.xMin() != b.xMin()) {
                    return a.xMin() < b.xMin();
                  }
                  return a.yMin() < b.yMin();
                });

      size_t c_begin = b_begin;
      size_t bw_cursor = 0;
      while (c_begin < b_end) {
        const int cluster_xmin = filtered_[c_begin].xMin();
        int cluster_xmax = filtered_[c_begin].xMax();
        int cluster_ymin = filtered_[c_begin].yMin();
        int cluster_ymax = filtered_[c_begin].yMax();
        size_t c_end = c_begin + 1;
        while (c_end < b_end && filtered_[c_end].xMin() <= cluster_xmax) {
          cluster_xmax = std::max(cluster_xmax, filtered_[c_end].xMax());
          cluster_ymin = std::min(cluster_ymin, filtered_[c_end].yMin());
          cluster_ymax = std::max(cluster_ymax, filtered_[c_end].yMax());
          ++c_end;
        }

        collectClusterWires(
            cluster_xmin, cluster_xmax, cluster_ymin, cluster_ymax, bw_cursor);

        if (c_end - c_begin == 1 && cluster_wires_.empty()) {
          emit(filtered_[c_begin]);
        } else {
          via_set_.clear();
          for (size_t k = c_begin; k < c_end; ++k) {
            const odb::Rect& r = filtered_[k];
            via_set_ += gtl::rectangle_data<int>{
                r.xMin(), r.yMin(), r.xMax(), r.yMax()};
          }
          if (!cluster_wires_.empty()) {
            wire_set_.clear();
            for (const odb::Rect& w : cluster_wires_) {
              wire_set_ += gtl::rectangle_data<int>{
                  w.xMin(), w.yMin(), w.xMax(), w.yMax()};
            }
            via_set_ -= wire_set_;
          }
          out_rects_.clear();
          via_set_.get_rectangles(out_rects_);
          for (const auto& rect : out_rects_) {
            emit(odb::Rect(
                gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect)));
          }
        }
        c_begin = c_end;
      }
      b_begin = b_end;
    }
  }

 private:
  void collectBandWires(const int band_ymin, const int band_ymax)
  {
    band_wires_.clear();
    if (wires_.empty()) {
      return;
    }
    auto wit
        = std::ranges::lower_bound(wires_, band_ymax, {}, &odb::Rect::yMin);
    size_t idx = static_cast<size_t>(wit - wires_.begin());
    while (idx > 0) {
      --idx;
      if (prefix_max_ymax_[idx] <= band_ymin) {
        break;
      }
      if (wires_[idx].yMax() > band_ymin) {
        band_wires_.push_back(wires_[idx]);
      }
    }
    std::ranges::sort(band_wires_, [](const odb::Rect& a, const odb::Rect& b) {
      return a.xMin() < b.xMin();
    });
  }

  void collectClusterWires(const int cluster_xmin,
                           const int cluster_xmax,
                           const int cluster_ymin,
                           const int cluster_ymax,
                           size_t& bw_cursor)
  {
    cluster_wires_.clear();
    while (bw_cursor < band_wires_.size()
           && band_wires_[bw_cursor].xMax() <= cluster_xmin) {
      ++bw_cursor;
    }
    for (size_t wi = bw_cursor;
         wi < band_wires_.size() && band_wires_[wi].xMin() < cluster_xmax;
         ++wi) {
      const odb::Rect& w = band_wires_[wi];
      if (w.xMax() > cluster_xmin && w.yMin() < cluster_ymax
          && w.yMax() > cluster_ymin) {
        cluster_wires_.push_back(w);
      }
    }
  }

  StripeCover stripe_cover_;
  std::vector<odb::Rect> wires_;
  std::vector<int> prefix_max_ymax_;
  std::vector<odb::Rect> filtered_;
  std::vector<odb::Rect> band_wires_;
  std::vector<odb::Rect> cluster_wires_;
  boost::polygon::polygon_90_set_data<int> via_set_;
  boost::polygon::polygon_90_set_data<int> wire_set_;
  std::vector<boost::polygon::rectangle_data<int>> out_rects_;
};

}  // namespace

void Grid::markBlocked(odb::dbBlock* block)
{
  const odb::Rect core = getCore();
  const GridRect core_grid{.xlo = GridX{0},
                           .ylo = GridY{0},
                           .xhi = GridX{row_site_count_},
                           .yhi = GridY{row_count_}};
  auto markPixels = [&](odb::Rect rect, auto mark) {
    rect.moveDelta(-core.xMin(), -core.yMin());
    const GridRect grid_rect = gridCovering(rect).intersect(core_grid);
    for (GridY y = grid_rect.ylo; y < grid_rect.yhi; y++) {
      for (GridX x = grid_rect.xlo; x < grid_rect.xhi; x++) {
        Pixel* pixel = gridPixel(x, y);
        if (pixel) {
          mark(*pixel);
        }
      }
    }
  };

  // Stripe metal per level, and via/patch metal per level.  The via/patch
  // metal lying outside the stripes can short to pins on the same layer.
  std::array<std::vector<odb::Rect>, kMaxPinLevel + 1> wire_rects;
  // via_rects is kept per net so pins on the same net are not blocked.
  using LevelRects = std::array<std::vector<odb::Rect>, kMaxPinLevel + 1>;
  std::vector<std::pair<odb::dbNet*, LevelRects>> via_rects;
  ViaBoxCache via_cache;

  for (odb::dbNet* net : block->getNets()) {
    if (!net->isSpecial()) {
      continue;
    }
    LevelRects& net_via_rects
        = via_rects.emplace_back(net, LevelRects{}).second;
    for (odb::dbSWire* swire : net->getSWires()) {
      for (odb::dbSBox* sbox : swire->getWires()) {
        if (sbox->isVia()) {
          const CachedVia& cached = via_cache.lookup(sbox);
          if (cached.boxes.empty()) {
            continue;
          }
          const int via_x = sbox->xMin() - cached.origin_offset_x;
          const int via_y = sbox->yMin() - cached.origin_offset_y;
          for (const ViaLayerBox& vb : cached.boxes) {
            appendViaRect(net_via_rects[vb.level],
                          odb::Rect(vb.rect.xMin() + via_x,
                                    vb.rect.yMin() + via_y,
                                    vb.rect.xMax() + via_x,
                                    vb.rect.yMax() + via_y));
          }
          continue;
        }
        const int level = getPinRoutingLevel(sbox->getTechLayer());
        if (level == 0) {
          continue;
        }
        const odb::Rect wire_rect = sbox->getBox();
        if (sbox->getWireShapeType() == odb::dbWireShapeType::DRCFILL) {
          appendViaRect(net_via_rects[level], wire_rect);
          continue;
        }
        // A degenerate wire has no area to subtract, but it still marks
        // pixels below.
        if (wire_rect.xMin() < wire_rect.xMax()
            && wire_rect.yMin() < wire_rect.yMax()) {
          wire_rects[level].push_back(wire_rect);
        }
        // Vertical M2/M3 stripes block pins and their via access
        if (level >= 2 && wire_rect.getDir() != odb::horizontal) {
          const uint8_t mask
              = static_cast<uint8_t>(1U << static_cast<unsigned>(level));
          markPixels(wire_rect,
                     [mask](Pixel& pixel) { pixel.blocked_layers |= mask; });
        }
      }
    }
  }

  odb::dbTech* tech = block->getTech();
  LevelWireSubtraction subtractor;
  for (int level = 1; level <= kMaxPinLevel; level++) {
    subtractor.init(std::move(wire_rects[level]));
    // A pin closer than min spacing to the metal is a violation the router
    // can't fix, so grow the blockage to just short of min spacing.
    odb::dbTechLayer* layer = tech->findRoutingLayer(level);
    const int bloat = layer ? std::max(layer->getSpacing() - 1, 0) : 0;
    const uint8_t pin_mask
        = static_cast<uint8_t>(1U << static_cast<unsigned>(level));
    std::vector<NetRect> blockages;
    for (auto& [net, net_via_rects] : via_rects) {
      subtractor.forEachExposedRect(
          net_via_rects[level], [&](const odb::Rect& raw_rect) {
            odb::Rect blockage;
            raw_rect.bloat(bloat, blockage);
            // The pixels are a coarse filter; overlapsPinBlockage is exact
            markPixels(blockage, [pin_mask](Pixel& pixel) {
              pixel.blocked_pin_layers |= pin_mask;
            });
            blockage.moveDelta(-core.xMin(), -core.yMin());
            blockages.emplace_back(blockage, net);
          });
    }
    // Bulk loading packs the tree
    pin_blockages_[level] = NetRectTree(blockages);
  }

  for (odb::dbBlockage* blockage : block->getBlockages()) {
    if (blockage->isSoft()) {
      continue;
    }
    odb::Rect bbox = blockage->getBBox()->getBox();
    bbox.moveDelta(-core.xMin(), -core.yMin());
    GridRect grid_rect = gridCovering(bbox);

    // Clip to the core area
    GridRect core{.xlo = GridX{0},
                  .ylo = GridY{0},
                  .xhi = GridX{row_site_count_},
                  .yhi = GridY{row_count_}};
    grid_rect = grid_rect.intersect(core);

    for (GridY y = grid_rect.ylo; y < grid_rect.yhi; y++) {
      for (GridX x = grid_rect.xlo; x < grid_rect.xhi; x++) {
        Pixel& pixel1 = pixel(y, x);
        pixel1.is_valid = false;
      }
    }
  }
}

bool Grid::overlapsPinBlockage(const int level,
                               const odb::Rect& rect,
                               const odb::dbNet* pin_net) const
{
  const NetRectTree& tree = pin_blockages_[level];
  return tree.qbegin(boost::geometry::index::intersects(rect)
                     && boost::geometry::index::satisfies(
                         [pin_net](const NetRect& blockage) {
                           return blockage.second != pin_net;
                         }))
         != tree.qend();
}

void Grid::initGrid(odb::dbDatabase* db,
                    odb::dbBlock* block,
                    std::shared_ptr<Padding> padding,
                    int max_displacement_x,
                    int max_displacement_y)
{
  padding_ = std::move(padding);

  allocateGrid();

  markHopeless(block, max_displacement_x, max_displacement_y);

  markBlocked(block);
}

std::pair<odb::dbSite*, odb::dbOrientType> Grid::getShortestSite(GridX grid_x,
                                                                 GridY grid_y)
{
  odb::dbSite* selected_site = nullptr;
  odb::dbOrientType selected_orient;
  DbuY min_height{std::numeric_limits<int>::max()};

  const std::vector<RowSiteSpan>& spans = flat_row_sites_[grid_y.v];
  for (std::vector<RowSiteSpan>::const_iterator it
       = std::ranges::partition_point(
           spans,
           [grid_x](const RowSiteSpan& span) { return span.x_hi <= grid_x.v; });
       it != spans.end() && it->x_lo <= grid_x.v;
       ++it) {
    const DbuY site_height{it->site->getHeight()};
    if (site_height < min_height) {
      min_height = site_height;
      selected_site = it->site;
      selected_orient = it->orient;
    }
  }

  return {selected_site, selected_orient};
}

std::optional<odb::dbOrientType>
Grid::getSiteOrientation(GridX x, GridY y, odb::dbSite* site) const
{
  const std::vector<RowSiteSpan>& spans = flat_row_sites_[y.v];
  for (std::vector<RowSiteSpan>::const_iterator it
       = std::ranges::partition_point(
           spans, [x](const RowSiteSpan& span) { return span.x_hi <= x.v; });
       it != spans.end() && it->x_lo <= x.v;
       ++it) {
    if (it->site == site) {
      return it->orient;
    }
  }
  return {};
}

Pixel* Grid::gridPixel(GridX grid_x, GridY grid_y) const
{
  if (grid_x >= 0 && grid_x < row_site_count_ && grid_y >= 0
      && grid_y < row_count_) {
    return const_cast<Pixel*>(&pixel(grid_y, grid_x));
  }
  return nullptr;
}

void Grid::visitCellPixels(
    const Node& cell,
    bool padded,
    const std::function<void(Pixel* pixel, bool padded)>& visitor) const
{
  odb::dbInst* inst = cell.getDbInst();
  auto obstructions = inst->getMaster()->getObstructions();
  bool have_obstructions = false;
  const odb::Rect core = getCore();

  for (dbBox* obs : obstructions) {
    if (obs->getTechLayer()->getType()
        == odb::dbTechLayerType::Value::OVERLAP) {
      have_obstructions = true;

      odb::Rect rect = obs->getBox();
      inst->getTransform().apply(rect);
      rect.moveDelta(-core.xMin(), -core.yMin());
      GridRect grid_rect = gridCovering(rect);

      const int xlo = std::max(0, grid_rect.xlo.v);
      const int xhi = std::min(row_site_count_.v, grid_rect.xhi.v);
      const GridY ylo = std::max(GridY{0}, grid_rect.ylo);
      const GridY yhi = std::min(row_count_, grid_rect.yhi);
      if (xlo < xhi) {
        for (GridY y = ylo; y < yhi; y++) {
          Pixel* row = const_cast<Pixel*>(&pixel(y, GridX{0}));
          for (int x = xlo; x < xhi; x++) {
            visitor(&row[x], false);
          }
        }
      }
    }
  }
  if (!have_obstructions) {
    const auto grid_box = gridCovering(&cell);
    auto pad_left = padded ? padding_->padLeft(&cell) : GridX{0};
    auto pad_right = padded ? padding_->padRight(&cell) : GridX{0};

    const int xlo = std::max(0, (grid_box.xlo - pad_left).v);
    const int xhi = std::min(row_site_count_.v, (grid_box.xhi + pad_right).v);
    const GridY ylo = std::max(GridY{0}, grid_box.ylo);
    const GridY yhi = std::min(row_count_, grid_box.yhi);
    if (xlo < xhi) {
      for (GridY y = ylo; y < yhi; y++) {
        Pixel* row = const_cast<Pixel*>(&pixel(y, GridX{0}));
        for (int x = xlo; x < xhi; x++) {
          const bool within_cell = x >= grid_box.xlo.v && x < grid_box.xhi.v;
          visitor(&row[x], !within_cell);
        }
      }
    }
  }
}

void Grid::visitCellBoundaryPixels(
    Node& cell,
    const std::function<
        void(Pixel* pixel, odb::Direction2D edge, GridX x, GridY y)>& visitor)
    const
{
  odb::dbInst* inst = cell.getDbInst();

  auto visit = [&visitor, this](const GridX x_start,
                                const GridX x_end,
                                const GridY y_start,
                                const GridY y_end) {
    for (GridX x = x_start; x < x_end; x++) {
      Pixel* pixel = gridPixel(x, y_start);
      if (pixel) {
        visitor(pixel, odb::Direction2D::North, x, y_start);
      }
      pixel = gridPixel(x, y_end - 1);
      if (pixel) {
        visitor(pixel, odb::Direction2D::South, x, y_end - 1);
      }
    }
    for (GridY y = y_start; y < y_end; y++) {
      Pixel* pixel = gridPixel(x_start, y);
      if (pixel) {
        visitor(pixel, odb::Direction2D::West, x_start, y);
      }
      pixel = gridPixel(x_end - 1, y);
      if (pixel) {
        visitor(pixel, odb::Direction2D::East, x_end - 1, y);
      }
    }
  };

  odb::dbMaster* master = inst->getMaster();
  auto obstructions = master->getObstructions();
  bool have_obstructions = false;
  const odb::Rect core = getCore();
  for (dbBox* obs : obstructions) {
    if (obs->getTechLayer()->getType()
        == odb::dbTechLayerType::Value::OVERLAP) {
      have_obstructions = true;

      odb::Rect rect = obs->getBox();
      inst->getTransform().apply(rect);
      rect.moveDelta(-core.xMin(), -core.yMin());

      GridRect grid_rect = gridCovering(rect);
      visit(grid_rect.xlo, grid_rect.xhi, grid_rect.ylo, grid_rect.yhi);
    }
  }
  if (!have_obstructions) {
    const auto grid_rect = gridCovering(&cell);
    debugPrint(logger_,
               DPL,
               "hybrid",
               1,
               "Checking cell {} isHybrid {} in rows. Y start {} y end {}",
               cell.getDbInst()->getName(),
               cell.isHybrid(),
               grid_rect.ylo,
               grid_rect.yhi);

    visit(grid_rect.xlo, grid_rect.xhi, grid_rect.ylo, grid_rect.yhi);
  }
}

void Grid::paintPixel(Node* cell)
{
  paintPixel(cell, gridX(cell), gridSnapDownY(cell));
}

void Grid::setGridCell(Node& cell, Pixel* pixel)
{
  pixel->cell = &cell;
  pixel->util = 1.0;
  if (cell.isBlock()) {
    // Try the is_hopeless strategy to get off of a block
    pixel->is_hopeless = true;
  }
}

void Grid::setFixedGridCells(Network& network)
{
  for (const auto& cell : network.getNodes()) {
    if (cell->getType() == Node::CELL && cell->isFixed()) {
      const bool is_block = cell->isBlock();
      Node* raw_cell = cell.get();
      visitCellPixels(
          *cell, true, [this, raw_cell, is_block](Pixel* pixel, bool padded) {
            if (padded) {
              setPaddingReservedBy(pixel, raw_cell);
            } else {
              pixel->cell = raw_cell;
              pixel->util = 1.0;
              if (is_block) {
                pixel->is_hopeless = true;
              }
            }
          });
    }
  }
}

void Grid::erasePixel(Node* cell)
{
  const auto grid_rect = gridCoveringPadded(cell);
  debugPrint(logger_,
             DPL,
             "hybrid",
             1,
             "Checking cell {} isHybrid {}",
             cell->getDbInst()->getName(),
             cell->isHybrid());
  debugPrint(logger_,
             DPL,
             "hybrid",
             1,
             "Checking cell {} in rows. Y start {} y end {}",
             cell->getDbInst()->getName(),
             grid_rect.ylo,
             grid_rect.yhi);

  // Clear cell occupancy and padding reservations for this cell
  for (GridX x = grid_rect.xlo; x < grid_rect.xhi; x++) {
    for (GridY y = grid_rect.ylo; y < grid_rect.yhi; y++) {
      Pixel* pixel = gridPixel(x, y);
      if (pixel == nullptr) {
        continue;
      }

      // Clear cell occupancy
      if (pixel->cell == cell) {
        pixel->cell = nullptr;
        pixel->util = 0;
      }

      // Clear padding reservations made by this cell
      if (paddingReservedBy(pixel) == cell) {
        setPaddingReservedBy(pixel, nullptr);
      }
    }
  }
}

void Grid::paintPixel(Node* cell, GridX grid_x, GridY grid_y)
{
  // Paint the actual cell footprint (not including padding)
  GridX cell_x_end = grid_x + gridWidth(cell);
  GridY cell_y_end = gridEndY(gridYToDbu(grid_y) + cell->getHeight());

  // Mark actual cell pixels
  for (GridX x{grid_x}; x < cell_x_end; x++) {
    for (GridY y{grid_y}; y < cell_y_end; y++) {
      Pixel* pixel = gridPixel(x, y);
      if (pixel == nullptr) {
        continue;
      }
      pixel->cell = cell;
      pixel->util = 1.0;
    }
  }

  // Mark spacing reservations around the cell
  paintCellPadding(cell, grid_x, grid_y, cell_x_end, cell_y_end);
}
void Grid::paintCellPadding(Node* cell)
{
  auto grid_x_begin = gridX(cell);
  auto grid_y_begin = gridSnapDownY(cell);
  auto grid_x_end = grid_x_begin + gridWidth(cell);
  auto grid_y_end = gridEndY(gridYToDbu(grid_y_begin) + cell->getHeight());

  paintCellPadding(cell, grid_x_begin, grid_y_begin, grid_x_end, grid_y_end);
}
void Grid::paintCellPadding(Node* cell,
                            const GridX grid_x_begin,
                            const GridY grid_y_begin,
                            const GridX grid_x_end,
                            const GridY grid_y_end)
{
  GridX left_pad = padding_->padLeft(cell);
  GridX right_pad = padding_->padRight(cell);

  // Reserve left spacing pixels
  for (GridX x{grid_x_begin - left_pad}; x < grid_x_begin; x++) {
    for (GridY y{grid_y_begin}; y < grid_y_end; y++) {
      Pixel* pixel = gridPixel(x, y);
      if (pixel == nullptr) {
        continue;
      }
      setPaddingReservedBy(pixel, cell);
    }
  }

  // Reserve right spacing pixels
  for (GridX x{grid_x_end}; x < grid_x_end + right_pad; x++) {
    for (GridY y{grid_y_begin}; y < grid_y_end; y++) {
      Pixel* pixel = gridPixel(x, y);
      if (pixel == nullptr) {
        continue;
      }
      setPaddingReservedBy(pixel, cell);
    }
  }
}

GridX Grid::gridPaddedWidth(const Node* cell) const
{
  return GridX{divCeil(padding_->paddedWidth(cell).v, getSiteWidth().v)};
}

GridX Grid::gridWidth(const Node* cell) const
{
  return GridX{divCeil(cell->getWidth().v, getSiteWidth().v)};
}

GridY Grid::gridHeight(odb::dbMaster* master) const
{
  odb::Rect bbox;
  master->getPlacementBoundary(bbox);
  if (uniform_row_height_) {
    const DbuY row_height = uniform_row_height_.value();
    return GridY{max(1, divCeil(bbox.dy(), row_height.v))};
  }
  const odb::dbSite* site = master->getSite();
  if (!site) {
    return GridY{1};
  }
  if (!site->hasRowPattern()) {
    const int site_height = site->getHeight();
    return site_height > 0 ? GridY{max(1, divCeil(bbox.dy(), site_height))}
                           : GridY{1};
  }

  return rowPatternGridHeight(site, bbox.dy());
}

GridY Grid::gridHeight(const Node* cell) const
{
  if (uniform_row_height_) {
    const DbuY row_height = uniform_row_height_.value();
    return GridY{max(1, divCeil(cell->getHeight().v, row_height.v))};
  }
  if (!cell->getDbInst()) {
    return GridY{1};
  }
  const odb::dbSite* site = cell->getSite();
  if (!site) {
    const int spanned_rows = (gridEndY(cell) - gridSnapDownY(cell)).v;
    return GridY{max(1, spanned_rows)};
  }
  if (!site->hasRowPattern()) {
    const int site_height = site->getHeight();
    return site_height > 0
               ? GridY{max(1, divCeil(cell->getHeight().v, site_height))}
               : GridY{1};
  }

  return rowPatternGridHeight(site, cell->getHeight().v);
}

GridX Grid::gridEndX(DbuX x) const
{
  return GridX{divCeil(x.v, getSiteWidth().v)};
}

GridX Grid::gridX(DbuX x) const
{
  return GridX{x.v / getSiteWidth().v};
}

// Snap to the nearest site column, unlike gridX() which snaps down.
// The X counterpart of gridRoundY().
GridX Grid::gridRoundX(DbuX x) const
{
  return GridX{divRound(x.v, getSiteWidth().v)};
}

GridX Grid::gridX(const Node* cell) const
{
  return gridX(cell->getLeft());
}

GridX Grid::gridPaddedX(const Node* cell) const
{
  return gridX(cell->getLeft()
               - gridToDbu(padding_->padLeft(cell), getSiteWidth()));
}

GridY Grid::getRowCount(DbuY row_height) const
{
  return GridY{divFloor(core_.dy(), row_height.v)};
}

GridRect Grid::gridCovering(const odb::Rect& rect) const
{
  return {.xlo = gridX(DbuX{rect.xMin()}),
          .ylo = gridSnapDownY(DbuY{rect.yMin()}),
          .xhi = gridEndX(DbuX{rect.xMax()}),
          .yhi = gridEndY(DbuY{rect.yMax()})};
}

GridRect Grid::gridCovering(const Node* cell) const
{
  return {.xlo = gridX(cell),
          .ylo = gridSnapDownY(cell),
          .xhi = gridEndX(cell),
          .yhi = gridEndY(cell)};
}

GridRect Grid::gridCoveringPadded(const Node* cell) const
{
  return {.xlo = gridPaddedX(cell),
          .ylo = gridSnapDownY(cell),
          .xhi = gridPaddedEndX(cell),
          .yhi = gridEndY(cell)};
}

GridRect Grid::gridWithin(const DbuRect& rect) const
{
  return {.xlo = dbuToGridCeil(rect.xl, getSiteWidth()),
          .ylo = gridEndY(rect.yl),
          .xhi = dbuToGridFloor(rect.xh, getSiteWidth()),
          .yhi = gridSnapDownY(rect.yh)};
}

GridY Grid::gridSnapDownY(DbuY y) const
{
  if (contiguous_row_height_) {
    if (y.v <= 0) {
      return GridY{0};
    }
    const int max_y = row_index_to_y_dbu_.back().v;
    if (y.v >= max_y) {
      return row_count_;
    }
    return GridY{y.v / *contiguous_row_height_};
  }
  auto it = std::upper_bound(  // NOLINT(modernize-use-ranges)
      row_index_to_y_dbu_.begin(),
      row_index_to_y_dbu_.end(),
      y);
  if (it == row_index_to_y_dbu_.begin()) {
    return GridY{0};
  }
  --it;
  return GridY{static_cast<int>(it - row_index_to_y_dbu_.begin())};
}

GridY Grid::gridRoundY(DbuY y) const
{
  const auto grid_y = gridSnapDownY(y);
  if (grid_y < row_index_to_y_dbu_.size() - 1) {
    const auto grid_next = grid_y + 1;
    if (std::abs(row_index_to_y_dbu_[grid_y.v].v - y.v)
        >= std::abs(row_index_to_y_dbu_[grid_next.v].v - y.v)) {
      return grid_next;
    }
  }
  return grid_y;
}

GridY Grid::gridEndY(DbuY y) const
{
  if (contiguous_row_height_) {
    if (y.v <= 0) {
      return GridY{0};
    }
    const int max_y = row_index_to_y_dbu_.back().v;
    if (y.v > max_y) {
      return GridY{row_count_.v + 1};
    }
    return GridY{(y.v - 1) / *contiguous_row_height_ + 1};
  }
  auto it = std::lower_bound(  // NOLINT(modernize-use-ranges)
      row_index_to_y_dbu_.begin(),
      row_index_to_y_dbu_.end(),
      y);
  if (it == row_index_to_y_dbu_.end()) {
    return GridY{static_cast<int>(row_index_to_y_dbu_.size())};
  }
  return GridY{static_cast<int>(it - row_index_to_y_dbu_.begin())};
}

GridY Grid::gridSnapDownY(const Node* cell) const
{
  return gridSnapDownY(cell->getBottom());
}

GridY Grid::gridRoundY(const Node* cell) const
{
  return gridRoundY(cell->getBottom());
}

DbuY Grid::gridYToDbu(GridY y) const
{
  if (y == row_index_to_y_dbu_.size()) {
    return DbuY{core_.yMax()};
  }
  return row_index_to_y_dbu_.at(y.v);
}

GridX Grid::gridPaddedEndX(const Node* cell) const
{
  const DbuX site_width = getSiteWidth();
  const DbuX end_x
      = cell->getRight() + gridToDbu(padding_->padRight(cell), site_width);
  return GridX{divCeil(end_x.v, site_width.v)};
}

GridX Grid::gridEndX(const Node* cell) const
{
  return GridX{divCeil(cell->getRight().v, getSiteWidth().v)};
}

GridY Grid::gridEndY(const Node* cell) const
{
  return gridEndY(cell->getTop());
}

bool Grid::cellFitsInCore(Node* cell) const
{
  return gridPaddedWidth(cell) <= getRowSiteCount()
         && cell->getHeight().v <= core_.dy();
}

void Grid::examineRows(odb::dbBlock* block)
{
  block_ = block;
  has_hybrid_rows_ = false;
  row_site_heights_.clear();
  bool has_non_hybrid_rows = false;
  odb::dbSite* first_site = nullptr;

  visitDbRows(block, [&](odb::dbRow* row) {
    odb::dbSite* site = row->getSite();
    if (site->isHybrid()) {
      has_hybrid_rows_ = true;
    } else {
      has_non_hybrid_rows = true;
    }
    if (!site->hasRowPattern()) {
      row_site_heights_.insert(site->getHeight());
    }

    const int y_lo = row->getOrigin().getY() - core_.yMin();
    const DbuY dbu_y{y_lo};
    row_y_dbu_to_index_[dbu_y] = GridY{0};
    row_y_dbu_to_index_[dbu_y + site->getHeight()] = GridY{0};

    // Check all sites have equal width
    if (!first_site) {
      first_site = site;
      site_width_ = DbuX{site->getWidth()};
    } else if (site->getWidth() != site_width_) {
      logger_->error(DPL,
                     51,
                     "Site widths are not equal: {}={} != {}={}",
                     first_site->getName(),
                     site_width_,
                     site->getName(),
                     site->getWidth());
    }
  });

  if (!hasHybridRows() && !has_non_hybrid_rows) {
    logger_->error(DPL, 12, "no rows found.");
  }

  GridY index{0};
  DbuY prev_y{0};
  for (auto& [dbu_y, grid_y] : row_y_dbu_to_index_) {
    grid_y = index++;
    row_index_to_y_dbu_.push_back(dbu_y);
    row_index_to_pixel_height_.push_back(dbu_y - prev_y);
    prev_y = dbu_y;
  }
  uniform_row_height_.reset();
  bool is_uniform = true;
  visitDbRows(block, [&](odb::dbRow* db_row) {
    if (!is_uniform) {
      return;
    }
    const int site_height = db_row->getSite()->getHeight();
    if (uniform_row_height_.has_value()) {
      // check if the bigger of both; the new and old heights, is a multiple of
      // the smaller
      const auto smaller = std::min(site_height, uniform_row_height_.value().v);
      const auto larger = std::max(site_height, uniform_row_height_.value().v);
      if (larger % smaller != 0) {
        // not uniform
        uniform_row_height_.reset();
        is_uniform = false;
      } else {
        // uniform
        uniform_row_height_ = DbuY{smaller};
      }
    } else {
      uniform_row_height_ = DbuY{site_height};
    }
  });
  row_site_count_ = GridX{divFloor(getCore().dx(), getSiteWidth().v)};
  row_count_ = GridY{static_cast<int>(row_y_dbu_to_index_.size() - 1)};
  contiguous_row_height_.reset();
  if (uniform_row_height_ && uniform_row_height_->v > 0 && row_count_.v > 0
      && row_index_to_y_dbu_.size() == static_cast<size_t>(row_count_.v) + 1) {
    const int h = uniform_row_height_->v;
    bool contiguous = true;
    for (int i = 0; i <= row_count_.v; ++i) {
      if (row_index_to_y_dbu_[i].v != i * h) {
        contiguous = false;
        break;
      }
    }
    if (contiguous) {
      contiguous_row_height_ = h;
    }
  }
}

std::unordered_set<int> Grid::getRowCoordinates() const
{
  std::unordered_set<int> coords;
  visitDbRows(block_, [&](odb::dbRow* row) {
    coords.insert(row->getOrigin().y() - core_.yMin());
  });
  return coords;
}

bool Grid::isMultiHeight(odb::dbMaster* master) const
{
  if (uniform_row_height_) {
    return master->getHeight() > uniform_row_height_.value();
  }

  const odb::dbSite* site = master->getSite();
  if (!site) {
    return false;
  }
  if (site->hasRowPattern()) {
    return true;
  }
  odb::Rect bbox;
  master->getPlacementBoundary(bbox);
  return site->getHeight() > 0 && bbox.dy() > site->getHeight();
}

DbuY Grid::rowHeight(GridY index)
{
  return row_index_to_pixel_height_.at(index.v);
}

int Grid::countValidPixels(GridX x_begin,
                           GridY y_begin,
                           GridX x_end,
                           GridY y_end) const
{
  int count = 0;
  for (GridY y = y_begin; y < y_end; y++) {
    for (GridX x = x_begin; x < x_end; x++) {
      Pixel* pixel = gridPixel(x, y);
      if (pixel != nullptr && pixel->is_valid) {
        ++count;
      }
    }
  }
  return count;
}

void Grid::applyCellContribution(Node* node,
                                 GridX x_begin,
                                 GridY y_begin,
                                 GridX x_end,
                                 GridY y_end,
                                 float scale)
{
  const int cell_pixel_count = countValidPixels(x_begin, y_begin, x_end, y_end);
  if (cell_pixel_count == 0) {
    return;
  }
  if (total_area_.empty()) {
    return;
  }

  const float cell_area
      = static_cast<float>(node->getWidth().v * node->getHeight().v);
  const float area_per_pixel
      = (cell_area / static_cast<float>(cell_pixel_count)) * scale;
  const float pins_per_pixel
      = (static_cast<float>(node->getNumPins()) / cell_pixel_count) * scale;

  const int grid_size = static_cast<int>(total_area_.size());
  for (GridY y = y_begin; y < y_end; y++) {
    for (GridX x = x_begin; x < x_end; x++) {
      Pixel* pixel = gridPixel(x, y);
      if (pixel == nullptr || !pixel->is_valid) {
        continue;
      }
      const int pixel_idx = (y.v * row_site_count_.v) + x.v;
      if (pixel_idx < 0 || pixel_idx >= grid_size) {
        continue;
      }
      total_area_[pixel_idx] += area_per_pixel;
      total_pins_[pixel_idx] += pins_per_pixel;
      total_area_[pixel_idx] = max(total_area_[pixel_idx], 0.0f);
      total_pins_[pixel_idx] = max(total_pins_[pixel_idx], 0.0f);
    }
  }
}

void Grid::computeUtilizationMap(Network* network,
                                 float area_weight,
                                 float pin_weight)
{
  // Get grid dimensions
  const int grid_size = row_count_.v * row_site_count_.v;

  if (grid_size == 0) {
    return;  // No grid to work with
  }

  // Store weights for incremental updates
  area_weight_ = area_weight;
  pin_weight_ = pin_weight;

  // Initialize member vectors for area and pin density accumulation
  total_area_.assign(grid_size, 0.0f);
  total_pins_.assign(grid_size, 0.0f);
  utilization_density_.assign(grid_size, 0.0f);

  // Iterate through all movable nodes in the network
  for (const auto& node_ptr : network->getNodes()) {
    Node* node = node_ptr.get();
    if (!node || node->isFixed() || node->getType() != Node::Type::CELL) {
      continue;  // Skip fixed cells and non-standard cells
    }

    const GridRect cell_grid = gridCovering(node);
    applyCellContribution(
        node, cell_grid.xlo, cell_grid.ylo, cell_grid.xhi, cell_grid.yhi, 1.0f);
  }

  normalizeUtilization();
}

void Grid::normalizeUtilization()
{
  const int grid_size = total_area_.size();
  if (grid_size == 0) {
    return;
  }

  // Find maximum values for normalization
  float max_area = 0.0f;
  float max_pins = 0.0f;

  // We iterate manually to find max to avoid multiple passes or copies
  for (float value : total_area_) {
    max_area = std::max(value, max_area);
  }
  for (float value : total_pins_) {
    max_pins = std::max(value, max_pins);
  }

  if (max_area <= 0.0f || max_pins <= 0.0f) {
    if (logger_ != nullptr) {
      logger_->error(
          DPL,
          1300,
          "Utilization normalization failed: max area {} max pins {}.",
          max_area,
          max_pins);
    } else {
      throw std::runtime_error(
          "Utilization normalization failed: zero area or pins detected.");
    }
  }
  last_max_area_ = max_area;
  last_max_pins_ = max_pins;

  // Calculate weighted power density for each pixel
  float max_util_density = 0.0f;
  for (int i = 0; i < grid_size; i++) {
    const float normalized_area = total_area_[i] / max_area;
    const float normalized_pins = total_pins_[i] / max_pins;
    const float val
        = (area_weight_ * normalized_area) + (pin_weight_ * normalized_pins);
    utilization_density_[i] = val;
    max_util_density = std::max(val, max_util_density);
  }

  // Final normalization of power density to [0, 1] range
  if (max_util_density > 0.0f) {
    for (float& density : utilization_density_) {
      density /= max_util_density;
    }
  }
  last_max_utilization_ = max_util_density > 0.0f ? max_util_density : 1.0f;
  utilization_dirty_ = false;
}

void Grid::updateUtilizationMap(Node* node, DbuX x, DbuY y, bool add)
{
  if (!node || node->isFixed() || node->getType() != Node::Type::CELL) {
    return;  // Skip invalid, fixed, or non-standard cells
  }

  // Calculate grid rectangle for the cell at the given position
  const GridX grid_x = gridX(x);
  const GridY grid_y = gridSnapDownY(y);
  const GridX grid_x_end = grid_x + gridWidth(node);
  const GridY grid_y_end = gridEndY(y + node->getHeight());

  const float sign = add ? 1.0f : -1.0f;
  applyCellContribution(node, grid_x, grid_y, grid_x_end, grid_y_end, sign);
  utilization_dirty_ = true;
}

float Grid::getUtilizationDensity(int pixel_idx) const
{
  // When the map is marked dirty we reuse the maxima from the last full
  // normalization to produce an approximate normalized value. This avoids
  // recomputing the entire map on every query while still reflecting the most
  // recent raw contributions.

  if (pixel_idx < 0
      || pixel_idx >= static_cast<int>(utilization_density_.size())) {
    return 0.0f;
  }

  if (!utilization_dirty_) {
    return utilization_density_[pixel_idx];
  }

  if (last_max_area_ <= 0.0f || last_max_pins_ <= 0.0f
      || last_max_utilization_ <= 0.0f) {
    return utilization_density_[pixel_idx];
  }

  const float normalized_area = total_area_[pixel_idx] / last_max_area_;
  const float normalized_pins = total_pins_[pixel_idx] / last_max_pins_;
  const float val
      = (area_weight_ * normalized_area) + (pin_weight_ * normalized_pins);
  return std::min(val / last_max_utilization_, 1.0f);
}

}  // namespace dpl

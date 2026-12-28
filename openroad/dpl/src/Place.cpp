// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <queue>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "LegalSiteFinder.h"
#include "PlacementDRC.h"
#include "boost/geometry/geometry.hpp"
#include "boost/random/uniform_int_distribution.hpp"
#include "dpl/Opendp.h"
#include "graphics/DplObserver.h"
#include "infrastructure/Coordinates.h"
#include "infrastructure/Grid.h"
#include "infrastructure/Objects.h"
#include "infrastructure/Padding.h"
#include "infrastructure/architecture.h"
#include "infrastructure/network.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "util/journal.h"
#include "utl/Logger.h"
// #define ODP_DEBUG

namespace dpl {
using std::max;
using std::min;
using std::numeric_limits;
using std::string;
using std::vector;

using utl::DPL;

using utl::format_as;  // NOLINT(misc-unused-using-decls)

std::string Opendp::printBgBox(
    const boost::geometry::model::box<bgPoint>& queryBox)
{
  return fmt::format("({0}, {1}) - ({2}, {3})",
                     queryBox.min_corner().x(),
                     queryBox.min_corner().y(),
                     queryBox.max_corner().x(),
                     queryBox.max_corner().y());
}

void Opendp::diamondDPL()
{
  if (debug_observer_) {
    debug_observer_->startPlacement(block_);
  }

  placement_failures_.clear();
  initGrid(pdn_aware_);
  // Paint fixed cells.
  grid_->setFixedGridCells(*network_);
  // Paint initially place2d cells (respecting already legalized ones).
  if (incremental_) {
    logger_->report("setInitialGridCells()");
    setInitialGridCells();
  }
  // group mapping & x_axis dummycell insertion
  groupInitPixels2();
  // y axis dummycell insertion
  groupInitPixels();

  if (!arch_->getRegions().empty()) {
    placeGroups();
  }

  checkWindowSupply(/*fatal=*/true);

  if (debug_observer_) {
    logger_->report("Pause before detail placement.");
    debug_observer_->redrawAndPause();
  }

  place();

  if (debug_observer_) {
    logger_->report("Pause after detail placement.");
    debug_observer_->redrawAndPause();
  }
}

////////////////////////////////////////////////////////////////

// Before any search: can the cells be legalized at all within the
// displacement window?
//
// The diamond search puts a cell's origin only within +/- max_displacement
// of where it starts (legalGridPt), and rip-up-and-replace unplaces the
// movable cells around its target and places each again from its own
// start, so no cell's origin ends up outside its window. Legalization is
// then a matching of the movable cells to the sites no fixed cell holds,
// and Hall's condition says it exists only if every set of cells has, in
// the union of the sites they can cover, at least as many such sites as
// they need. Checking every set is exponential, but any one set that fails
// is proof: tile the core into boxes the size of the window, take the
// cells that start in each box, and compare the sites they cover with the
// sites in the box grown by one window on every side, and on the high
// sides by the widest and tallest cell beyond that, which contains every
// site they can cover. A cell covers its own sites only; padding may hang
// over a site no cell can use, so it is not counted. Both sides are areas,
// a site as the height of its row and a cell as its own height, both times
// a site's width: rows of different heights share one grid, and a cell
// covers as many of its rows as its height takes, not a fixed number.
// Passing proves
// nothing; some other set may still fail. The override is the option the
// search already has: a wider -max_displacement, which this check re-runs
// against.
//
// A movable cell counts whether or not it is placed already: with
// -incremental the legal cells are painted before the check, but rip-up can
// move them again, so their sites are supply and the cells are demand at
// their starts. The exception is a cell already placed outside its window:
// with fence regions prePlace() moves a cell off a fence by searching from
// the fence's edge, not from the cell's start, and the cell may stay where
// that put it, so it is not demand. Cells in a group, and the sites of
// groups, are left out on both sides; rip-up only moves cells of the
// target's own kind.
//
// What keeps the check a proof is that it errs one way only: the area
// within reach may be overestimated (a site counts for every cell,
// whatever its site type or orientation; the reach is taken from the
// widest and tallest cell and the lowest row), the area needed never. A
// cell the model cannot place in a window, or cannot size, is left out of
// the demand rather than guessed at; fewer cells against the same sites
// is still a set Hall's condition holds for. A step added to the search
// that moves a cell from anywhere but its start has to be left out here
// the same way.
//
// The negotiation legalizer also searches around a cell's current
// position, so it can move a cell further than max_displacement from its
// start, and the proof does not hold for it: with fatal false the windows
// are reported as a warning and legalization goes on.
void Opendp::checkWindowSupply(const bool fatal)
{
  const GridX site_count = grid_->getRowSiteCount();
  const GridY row_count = grid_->getRowCount();
  const int box_w = max_displacement_x_;
  const int box_h = max_displacement_y_;
  if (box_w <= 0 || box_h <= 0 || site_count.v <= 0 || row_count.v <= 0) {
    return;
  }
  const int boxes_x = (site_count.v + box_w - 1) / box_w;
  const int boxes_y = (row_count.v + box_h - 1) / box_h;
  // At most one box per site, so the two tables below take at most a third
  // of the pixel grid's memory; int64_t because a large die with a small
  // window has more boxes than an int holds.
  const int64_t total_boxes = static_cast<int64_t>(boxes_x) * boxes_y;
  std::vector<int64_t> demand(total_boxes, 0);
  auto box_index = [&](const int bx, const int by) {
    return (static_cast<int64_t>(by) * boxes_x) + bx;
  };
  // Free area as a summed-area table: entry (bx + 1, by + 1) holds the
  // free area of every box at or below and left of (bx, by), so the area
  // of any rectangle of boxes takes four lookups. Areas are in site widths
  // times DBU of height.
  const int stride = boxes_x + 1;
  std::vector<int64_t> supply_sum(static_cast<int64_t>(stride) * (boxes_y + 1),
                                  0);
  auto sum_index = [&](const int bx, const int by) {
    return (static_cast<int64_t>(by) * stride) + bx;
  };

  // Discover distinct single-row base sites on valid rows so hybrid-row
  // designs also catch per-site shortfalls masked by aggregate area.
  std::vector<odb::dbSite*> base_sites;
  std::unordered_map<const odb::dbSite*, int> base_site_idx;
  for (GridY y{0}; y < row_count; y++) {
    for (const Grid::RowSiteSpan& span : grid_->getRowSiteSpans(y)) {
      odb::dbSite* s = span.site;
      if (s == nullptr || s->hasRowPattern()
          || s->getClass() == odb::dbSiteClass::PAD) {
        continue;
      }
      if (!base_site_idx.contains(s)) {
        base_site_idx[s] = static_cast<int>(base_sites.size());
        base_sites.push_back(s);
      }
    }
  }
  const bool track_per_site = base_sites.size() >= 2;
  if (track_per_site) {
    std::ranges::sort(base_sites, [](odb::dbSite* a, odb::dbSite* b) {
      return std::make_tuple(a->getHeight(), a->getWidth(), a->getName())
             < std::make_tuple(b->getHeight(), b->getWidth(), b->getName());
    });
    base_site_idx.clear();
    for (size_t i = 0; i < base_sites.size(); ++i) {
      base_site_idx[base_sites[i]] = static_cast<int>(i);
    }
  }

  const size_t num_sites = track_per_site ? base_sites.size() : 0;
  std::vector<std::vector<int64_t>> site_demand(num_sites);
  std::vector<std::vector<int64_t>> site_supply_sum(num_sites);
  for (size_t s = 0; s < num_sites; ++s) {
    site_demand[s].assign(total_boxes, 0);
    site_supply_sum[s].assign(static_cast<int64_t>(stride) * (boxes_y + 1), 0);
  }

  auto is_free_pixel = [&](const Pixel* pixel) {
    return pixel && pixel->is_valid && !grid_->pixelGroup(pixel)
           && (!pixel->cell
               || (!pixel->cell->isFixed() && !pixel->cell->inGroup()));
  };

  // Sites a movable cell outside any group can end up on.
  int min_row_height = std::numeric_limits<int>::max();
  for (GridY y{0}; y < row_count; y++) {
    const int row_height = (grid_->gridYToDbu(y + 1) - grid_->gridYToDbu(y)).v;
    min_row_height = std::min(min_row_height, row_height);
    const int by_sum = (y.v / box_h) + 1;
    for (GridX x{0}; x < site_count; x++) {
      if (is_free_pixel(grid_->gridPixel(x, y))) {
        supply_sum[sum_index((x.v / box_w) + 1, by_sum)] += row_height;
      }
    }
    if (track_per_site) {
      for (const Grid::RowSiteSpan& span : grid_->getRowSiteSpans(y)) {
        const auto it = base_site_idx.find(span.site);
        if (it == base_site_idx.end()) {
          continue;
        }
        const int s_idx = it->second;
        const int s_height = span.site->getHeight();
        const int x_lo = std::max(0, span.x_lo);
        const int x_hi = std::min(site_count.v, span.x_hi);
        for (int x = x_lo; x < x_hi; ++x) {
          if (is_free_pixel(grid_->gridPixel(GridX{x}, y))) {
            site_supply_sum[s_idx][sum_index((x / box_w) + 1, by_sum)]
                += s_height;
          }
        }
      }
    }
  }
  auto build_prefix_sum = [&](std::vector<int64_t>& table) {
    for (int by = 1; by <= boxes_y; by++) {
      for (int bx = 1; bx <= boxes_x; bx++) {
        table[sum_index(bx, by)] += table[sum_index(bx - 1, by)]
                                    + table[sum_index(bx, by - 1)]
                                    - table[sum_index(bx - 1, by - 1)];
      }
    }
  };
  build_prefix_sum(supply_sum);
  for (size_t s = 0; s < num_sites; ++s) {
    build_prefix_sum(site_supply_sum[s]);
  }
  // Free area in boxes x0..x1 by y0..y1, inclusive.
  auto supply_in = [&](const std::vector<int64_t>& table,
                       const int x0,
                       const int y0,
                       const int x1,
                       const int y1) {
    return table[sum_index(x1 + 1, y1 + 1)] - table[sum_index(x0, y1 + 1)]
           - table[sum_index(x1 + 1, y0)] + table[sum_index(x0, y0)];
  };

  // Precompute per-base-site row counts for ROWPATTERN sites.
  std::unordered_map<const odb::dbSite*, std::vector<std::pair<int, int>>>
      pattern_counts;
  if (track_per_site) {
    for (odb::dbLib* lib : db_->getLibs()) {
      for (odb::dbSite* s : lib->getSites()) {
        if (!s->hasRowPattern() || s->getHeight() <= 0) {
          continue;
        }
        std::vector<int> counts(num_sites, 0);
        for (const odb::dbSite::OrientedSite& entry : s->getRowPattern()) {
          const auto it = base_site_idx.find(entry.site);
          if (it != base_site_idx.end()) {
            counts[it->second] += 1;
          }
        }
        std::vector<std::pair<int, int>> non_zero;
        for (size_t i = 0; i < num_sites; ++i) {
          if (counts[i] > 0) {
            non_zero.emplace_back(static_cast<int>(i), counts[i]);
          }
        }
        if (!non_zero.empty()) {
          pattern_counts[s] = std::move(non_zero);
        }
      }
    }
  }

  // Area the cells cover, counted at the box the search starts each cell
  // from.
  int64_t cells = 0;
  int max_width = 1;
  int max_height = 1;
  for (const auto& node : network_->getNodes()) {
    const Node* cell = node.get();
    if (cell->getType() != Node::CELL || cell->isFixed() || cell->inGroup()
        || cell->getRegion() || !cell->getDbInst()->getMaster()->isCore()) {
      continue;
    }
    // Where the search will start: a cell left on a macro or a blockage
    // is first moved to the nearest pixel off it (legalPt), however far,
    // and the window is centred there.
    const GridPt start = legalGridPt(cell, false);
    // A cell some earlier step has already placed outside its window
    // (prePlace() searches from the fence's edge, not from the cell's
    // start) can stay where it is, and the window says nothing about it.
    if (cell->isPlaced()
        && (std::abs(grid_->gridX(cell).v - start.x.v) > max_displacement_x_
            || std::abs(grid_->gridSnapDownY(cell).v - start.y.v)
                   > max_displacement_y_)) {
      continue;
    }
    const int bx = std::clamp(start.x.v, 0, site_count.v - 1) / box_w;
    const int by = std::clamp(start.y.v, 0, row_count.v - 1) / box_h;
    const int width = grid_->gridWidth(cell).v;
    const int height = cell->getHeight().v;
    const int64_t b_idx = box_index(bx, by);
    demand[b_idx] += static_cast<int64_t>(width) * height;
    if (track_per_site) {
      const odb::dbSite* cell_site = cell->getSite();
      if (cell_site != nullptr) {
        const auto s_it = base_site_idx.find(cell_site);
        if (s_it != base_site_idx.end()) {
          // Only the bottom row of a taller cell has to match its site.
          site_demand[s_it->second][b_idx]
              += static_cast<int64_t>(width)
                 * std::min(height, cell_site->getHeight());
        } else if (cell_site->hasRowPattern() && cell_site->getHeight() > 0) {
          const auto p_it = pattern_counts.find(cell_site);
          if (p_it != pattern_counts.end()) {
            // Floor division gives a guaranteed lower bound on full cycles.
            const int cycles = height / cell_site->getHeight();
            if (cycles > 0) {
              for (const auto& [s_idx, count] : p_it->second) {
                site_demand[s_idx][b_idx] += static_cast<int64_t>(width) * count
                                             * cycles
                                             * base_sites[s_idx]->getHeight();
              }
            }
          }
        }
      }
    }
    max_width = std::max(max_width, width);
    max_height = std::max(max_height, height);
    cells++;
  }
  if (cells == 0) {
    return;
  }

  // Each box against the free sites of the box grown by one window on
  // every side, and on the high sides by as many boxes again as a cell
  // whose origin is at the window's far edge can reach past it: the
  // region every cell in the box can cover.
  const int reach_x = 1 + (max_width - 1 + box_w - 1) / box_w;
  // The tallest cell covers at most this many rows, were they all as low
  // as the lowest.
  const int max_rows = (max_height + min_row_height - 1) / min_row_height;
  const int reach_y = 1 + (max_rows - 1 + box_h - 1) / box_h;
  auto collect_shortfalls
      = [&](const std::vector<int64_t>& dem,
            const std::vector<int64_t>& sup) -> std::vector<WindowShortfall> {
    std::vector<WindowShortfall> out;
    for (int by = 0; by < boxes_y; by++) {
      for (int bx = 0; bx < boxes_x; bx++) {
        const int64_t need = dem[box_index(bx, by)];
        if (need == 0) {
          continue;
        }
        const int64_t have = supply_in(sup,
                                       std::max(0, bx - 1),
                                       std::max(0, by - 1),
                                       std::min(boxes_x - 1, bx + reach_x),
                                       std::min(boxes_y - 1, by + reach_y));
        if (need > have) {
          out.push_back({.bx = bx, .by = by, .demand = need, .supply = have});
        }
      }
    }
    return out;
  };

  std::vector<WindowShortfall> shortfalls
      = collect_shortfalls(demand, supply_sum);
  if (!shortfalls.empty()) {
    reportWindowShortfalls(shortfalls, total_boxes, fatal);
    return;
  }

  for (size_t s = 0; s < num_sites; ++s) {
    std::vector<WindowShortfall> site_shortfalls
        = collect_shortfalls(site_demand[s], site_supply_sum[s]);
    if (!site_shortfalls.empty()) {
      reportWindowShortfalls(
          site_shortfalls, total_boxes, fatal, base_sites[s]);
    }
  }
}

// DPL-1106 and DPL-1109 list the worst windows, DPL-1107 stops the diamond
// search, DPL-1108 warns before the negotiation.
void Opendp::reportWindowShortfalls(std::vector<WindowShortfall>& shortfalls,
                                    const int64_t total_boxes,
                                    const bool fatal,
                                    const odb::dbSite* site)
{
  const int box_w = max_displacement_x_;
  const int box_h = max_displacement_y_;
  std::ranges::sort(shortfalls,
                    [](const WindowShortfall& a, const WindowShortfall& b) {
                      return a.demand - a.supply > b.demand - b.supply;
                    });
  const DbuX site_width = grid_->getSiteWidth();
  auto box_x_um = [&](const int bx) {
    return block_->dbuToMicrons(core_.xMin()
                                + gridToDbu(GridX{bx * box_w}, site_width).v);
  };
  auto box_y_um = [&](const int by) {
    return block_->dbuToMicrons(core_.yMin()
                                + grid_->gridYToDbu(GridY{by * box_h}).v);
  };
  // Demand and supply are in site widths times DBU of height.
  auto area_um2 = [&](const int64_t area) {
    return block_->dbuAreaToMicrons(area * site_width.v);
  };
  const std::string site_label
      = site != nullptr ? (" for site " + site->getName()) : "";
  if (!quiet_) {
    // A window is no larger than the core it tiles.
    const double box_w_um = block_->dbuToMicrons(
        std::min(box_w, grid_->getRowSiteCount().v) * site_width.v);
    const double box_h_um = block_->dbuToMicrons(
        grid_->gridYToDbu(GridY{std::min(box_h, grid_->getRowCount().v)}).v);
    logger_->info(DPL,
                  1106,
                  "{} of {} windows of {:.1f} x {:.1f} um hold more cells{} "
                  "than the free sites within +/- {} sites and +/- {} rows "
                  "of them can take (area of cells / free area reachable, "
                  "um^2):",
                  shortfalls.size(),
                  total_boxes,
                  box_w_um,
                  box_h_um,
                  site_label,
                  max_displacement_x_,
                  max_displacement_y_);
    const size_t shown = std::min<size_t>(shortfalls.size(), 10);
    for (size_t i = 0; i < shown; i++) {
      const WindowShortfall& s = shortfalls[i];
      logger_->info(DPL,
                    1109,
                    "  window at ({:.1f}, {:.1f}) um: {:.2f} / {:.2f}",
                    box_x_um(s.bx),
                    box_y_um(s.by),
                    area_um2(s.demand),
                    area_um2(s.supply));
    }
  }
  // No site at all within reach is a different message from too few.
  const bool nowhere = std::ranges::all_of(
      shortfalls, [](const WindowShortfall& s) { return s.supply == 0; });
  const double worst_x_um = box_x_um(shortfalls[0].bx);
  const double worst_y_um = box_y_um(shortfalls[0].by);
  const char* why = nullptr;
  if (nowhere) {
    why
        = "No free site is within reach of them at all: the rows around them "
          "are full or absent.";
  } else if (site != nullptr) {
    why
        = "Hybrid row usage is imbalanced (consider running "
          "balance_row_usage).";
  } else {
    why
        = "The cells there outnumber the sites they can reach: density, or a "
          "channel too narrow for what was put in it.";
  }
  if (!fatal) {
    logger_->warn(DPL,
                  1108,
                  "{} window(s){} need more sites than are within the "
                  "displacement window (worst at ({:.1f}, {:.1f}) um). {} "
                  "The negotiation legalizer may still legalize them by "
                  "moving cells further.",
                  shortfalls.size(),
                  site_label,
                  worst_x_um,
                  worst_y_um,
                  why);
    return;
  }
  logger_->error(DPL,
                 1107,
                 "The placement cannot be legalized within the displacement "
                 "window: {} window(s){} need more sites than any search order "
                 "can reach (worst at ({:.1f}, {:.1f}) um). {} "
                 "-max_displacement widens the window; the fix belongs to "
                 "the placement before this stage.",
                 shortfalls.size(),
                 site_label,
                 worst_x_um,
                 worst_y_um,
                 why);
}

////////////////////////////////////////////////////////////////

void Opendp::placeGroups()
{
  groupAssignCellRegions();

  prePlaceGroups();
  prePlace();

  // naive placement method ( multi -> single )
  placeGroups2();
  for (auto& group : arch_->getRegions()) {
    // magic number alert
    for (int pass = 0; pass < 3; pass++) {
      int refine_count = groupRefine(group);
      int anneal_count = anneal(group);
      // magic number alert
      if (refine_count < 10 || anneal_count < 100) {
        break;
      }
    }
  }
}

void Opendp::prePlace()
{
  for (auto& cell : network_->getNodes()) {
    if (cell->getType() != Node::CELL) {
      continue;
    }
    const odb::Rect* group_rect = nullptr;
    if (!cell->inGroup() && !cell->isPlaced()) {
      for (auto& group : arch_->getRegions()) {
        for (const odb::Rect& rect : group->getRects()) {
          if (checkOverlap(cell.get(), rect)) {
            group_rect = &rect;
          }
        }
      }
      if (group_rect) {
        const DbuPt nearest = nearestPt(cell.get(), *group_rect);
        const GridPt legal = legalGridPt(cell.get(), nearest);
        if (diamondMove(cell.get(), legal)) {
          cell->setHold(true);
        }
      }
    }
  }
}

bool Opendp::checkOverlap(const Node* cell, const DbuRect& rect) const
{
  const DbuPt init = initialLocation(cell, false);
  const DbuX x = init.x;
  const DbuY y = init.y;
  return x + cell->getWidth() > rect.xl && x < rect.xl
         && y + cell->getHeight() > rect.yl && y < rect.yh;
}

DbuPt Opendp::nearestPt(const Node* cell, const DbuRect& rect) const
{
  const DbuPt init = initialLocation(cell, false);
  const DbuX x = init.x;
  const DbuY y = init.y;

  DbuX temp_x = x;
  DbuY temp_y = y;

  const DbuX cell_width = cell->getWidth();
  if (checkOverlap(cell, rect)) {
    DbuX dist_x;
    DbuY dist_y;
    if (abs(x + cell_width - rect.xl) > abs(rect.xh - x)) {
      dist_x = abs(rect.xh - x);
      temp_x = rect.xh;
    } else {
      dist_x = abs(x - rect.xl);
      temp_x = rect.xl - cell_width;
    }
    if (abs(y + cell->getHeight() - rect.yl) > abs(rect.yh - y)) {
      dist_y = abs(rect.yh - y);
      temp_y = rect.yh;
    } else {
      dist_y = abs(y - rect.yl);
      temp_y = rect.yl - cell->getHeight();
    }
    if (dist_x.v < dist_y.v) {
      return {temp_x, y};
    }
    return {x, temp_y};
  }

  if (x < rect.xl) {
    temp_x = rect.xl;
  } else if (x + cell_width > rect.xh) {
    temp_x = rect.xh - cell_width;
  }

  if (y < rect.yl) {
    temp_y = rect.yl;
  } else if (y + cell->getHeight() > rect.yh) {
    temp_y = rect.yh - cell->getHeight();
  }

  return {temp_x, temp_y};
}

void Opendp::prePlaceGroups()
{
  for (auto& group : arch_->getRegions()) {
    for (Node* cell : group->getCells()) {
      if (!cell->isFixed() && !cell->isPlaced()) {
        int dist = numeric_limits<int>::max();
        bool in_group = false;
        const odb::Rect* nearest_rect = nullptr;
        for (const odb::Rect& rect : group->getRects()) {
          if (isInside(cell, rect)) {
            in_group = true;
          }
          int rect_dist = distToRect(cell, rect);
          if (rect_dist < dist) {
            dist = rect_dist;
            nearest_rect = &rect;
          }
        }
        if (!nearest_rect) {
          continue;  // degenerate case of empty group.regions
        }
        if (!in_group) {
          const DbuPt nearest = nearestPt(cell, *nearest_rect);
          const GridPt legal = legalGridPt(cell, nearest);
          if (diamondMove(cell, legal)) {
            cell->setHold(true);
          }
        }
      }
    }
  }
}

bool Opendp::isInside(const Node* cell, const odb::Rect& rect) const
{
  const DbuPt init = initialLocation(cell, false);
  const DbuX x = init.x;
  const DbuY y = init.y;
  return x >= rect.xMin() && x + cell->getWidth() <= rect.xMax()
         && y >= rect.yMin() && y + cell->getHeight() <= rect.yMax();
}

int Opendp::distToRect(const Node* cell, const odb::Rect& rect) const
{
  const DbuPt init = initialLocation(cell, true);
  const DbuX x = init.x;
  const DbuY y = init.y;

  DbuX dist_x{0};
  DbuY dist_y{0};
  if (x < rect.xMin()) {
    dist_x = DbuX{rect.xMin()} - x;
  } else if (x + cell->getWidth() > rect.xMax()) {
    dist_x = x + cell->getWidth() - rect.xMax();
  }

  if (y < rect.yMin()) {
    dist_y = DbuY{rect.yMin()} - y;
  } else if (y + cell->getHeight() > rect.yMax()) {
    dist_y = y + cell->getHeight() - rect.yMax();
  }

  return sumXY(dist_x, dist_y);
}

class CellPlaceOrderLess
{
 public:
  explicit CellPlaceOrderLess(const odb::Rect& core, const Opendp* opendp);
  bool operator()(const Node* cell1, const Node* cell2) const;

 private:
  int centerDist(const Node* cell) const;

  const int center_x_;
  const int center_y_;
  const Opendp* opendp_;
};

CellPlaceOrderLess::CellPlaceOrderLess(const odb::Rect& core,
                                       const Opendp* opendp)
    : center_x_((core.xMin() + core.xMax()) / 2),
      center_y_((core.yMin() + core.yMax()) / 2),
      opendp_(opendp)
{
}

int CellPlaceOrderLess::centerDist(const Node* cell) const
{
  return sumXY(abs(cell->getLeft() - center_x_),
               abs(cell->getBottom() - center_y_));
}

bool CellPlaceOrderLess::operator()(const Node* cell1, const Node* cell2) const
{
  const bool is_multi_row1 = opendp_->isMultiRow(cell1);
  const bool is_multi_row2 = opendp_->isMultiRow(cell2);

  if (is_multi_row1 != is_multi_row2) {
    return is_multi_row1;
  }

  const int64_t area1 = cell1->area();
  const int64_t area2 = cell2->area();
  const int dist1 = centerDist(cell1);
  const int dist2 = centerDist(cell2);
  return area1 > area2
         || (area1 == area2
             && (dist1 < dist2
                 || (dist1 == dist2
                     && strcmp(cell1->getDbInst()->getConstName(),
                               cell2->getDbInst()->getConstName())
                            < 0)));
}

void Opendp::place()
{
  auto report_placement = [this](
                              Node* cell, bool diamond_move, bool rip_up_move) {
    if (debug_observer_) {
      const char* type = isMultiRow(cell) ? "multi-row" : "single-row";
      if (diamond_move) {
        logger_->report("Successful diamondMove(), {} cell {}, #moves: {}",
                        type,
                        cell->name(),
                        move_count_);
      } else {
        logger_->report(
            "Failed diamondMove(), {} cell {}, trying ripUpAndReplace(), "
            "#moves: {}",
            type,
            cell->name(),
            move_count_);
        if (rip_up_move) {
          logger_->report(
              "Successful ripUpAndReplace(), {} cell {}, #moves: {}",
              type,
              cell->name(),
              move_count_);
        } else {
          logger_->report("Unsuccessful placement, {} cell {}, #moves: {}",
                          type,
                          cell->name(),
                          move_count_);
        }
      }
      move_count_++;
      if (jump_moves_ > 0 && (move_count_ % jump_moves_ != 0)) {
        deep_iterative_debug_ = false;
        return;
      }
      deep_iterative_debug_ = true;
      debug_observer_->redrawAndPause();
    }
  };

  vector<Node*> sorted_cells;
  sorted_cells.reserve(network_->getNumCells());
  int failed_diamond_move = 0, failed_rip_up = 0, success_diamond_move = 0;

  for (auto& cell : network_->getNodes()) {
    if (cell->getType() != Node::CELL || !cell->getDbMaster()->isCore()) {
      continue;
    }
    if (!(cell->isFixed() || cell->inGroup() || cell->isPlaced())) {
      sorted_cells.push_back(cell.get());
      if (!grid_->cellFitsInCore(cell.get())) {
        logger_->error(DPL,
                       15,
                       "instance {} does not fit inside the ROW core area.",
                       cell->name());
      }
    }
  }
  std::ranges::sort(sorted_cells, CellPlaceOrderLess(core_, this));

  int count = 0;
  total_moves_ = 0;
  for (Node* cell : sorted_cells) {
    if (iterative_debug_) {
      count++;
      logger_->report("Placing cell {}, multi-row: {}, count {}, %: {:.2f}",
                      cell->name(),
                      isMultiRow(cell),
                      count,
                      100.0 * count / sorted_cells.size());
    }

    const odb::Point pos_before = getDplLocation(cell);
    bool diamond_move = diamondMove(cell);
    bool rip_up_move = false;

    if (!diamond_move) {
      // Experiments show no legalization for failed diamond searches.
      // ripUpAndReplace() counts its own moves: it relocates the target cell
      // plus every surrounding cell it rips up, and those neighbors were
      // already placed (and counted) by an earlier iteration of this loop.
      rip_up_move = ripUpAndReplace(cell);
      if (!rip_up_move) {
        failed_rip_up++;
      }
    } else if (getDplLocation(cell) != pos_before) {
      total_moves_++;
    }
    diamond_move == 1 ? success_diamond_move++ : failed_diamond_move++;

    if (iterative_debug_) {
      odb::Point final_location = getDplLocation(cell);
      float len = odb::Point::squaredDistance(pos_before, final_location);
      if (len > 0) {
        report_placement(cell, diamond_move, rip_up_move);
      }
    }
  }

  const size_t total_cells = sorted_cells.size();
  const int success_rip_up = failed_diamond_move - failed_rip_up;

  logger_->report("Movements Summary");
  logger_->report("---------------------------------------");
  logger_->report("Total cells:                {:8d}", total_cells);
  logger_->report(
      "Diamond Move Success:       {:8d} ({:6.2f}%)",
      success_diamond_move,
      total_cells > 0 ? 100.0 * success_diamond_move / total_cells : 0.0);
  logger_->report("Diamond Move Failure:       {:8d}", failed_diamond_move);
  logger_->report(
      "Rip-up and replace Success: {:8d} ({:6.2f}% of diamond failures)",
      success_rip_up,
      failed_diamond_move > 0 ? 100.0 * success_rip_up / failed_diamond_move
                              : 0.0);
  logger_->report("Rip-up and replace Failure: {:8d}", failed_rip_up);
  logger_->report("Total Placement Failures:   {:8d}",
                  (int) placement_failures_.size());
  logger_->report("---------------------------------------");
}

void Opendp::placeGroups2()
{
  for (auto& group : arch_->getRegions()) {
    vector<Node*> group_cells;
    group_cells.reserve(network_->getNumCells());
    for (Node* cell : group->getCells()) {
      if (!cell->isFixed() && !cell->isPlaced()) {
        group_cells.push_back(cell);
      }
    }
    std::ranges::sort(group_cells, CellPlaceOrderLess(core_, this));

    bool pass = true;
    for (Node* cell : group_cells) {
      if (!cell->isFixed() && !cell->isPlaced()) {
        assert(cell->inGroup());
        pass = diamondMove(cell);
        if (!pass) {
          break;
        }
      }
    }

    if (!pass) {
      // Erase group cells
      for (Node* cell : group->getCells()) {
        unplaceCell(cell);
      }

      // Determine brick placement by utilization.
      // magic number alert
      if (group->getUtil() > 0.95) {
        brickPlace1(group);
      } else {
        brickPlace2(group);
      }
    }
  }
}

// Place cells in group toward edges.
void Opendp::brickPlace1(const Group* group)
{
  const odb::Rect& boundary = group->getBBox();
  vector<Node*> sorted_cells(group->getCells());

  std::ranges::sort(sorted_cells, [&](Node* cell1, Node* cell2) {
    return rectDist(cell1, boundary) < rectDist(cell2, boundary);
  });

  for (Node* cell : sorted_cells) {
    DbuX x;
    DbuY y;
    rectDist(cell, boundary, &x.v, &y.v);
    const GridPt legal = legalGridPt(cell, {x, y});
    // This looks for a site starting at the nearest corner in rect,
    // which seems broken. It should start looking at the nearest point
    // on the rect boundary. -cherry
    if (!diamondMove(cell, legal)) {
      logger_->error(DPL, 16, "cannot place instance {}.", cell->name());
    }
  }
}

void Opendp::rectDist(const Node* cell,
                      const odb::Rect& rect,
                      // Return values.
                      int* x,
                      int* y) const
{
  const DbuPt init = initialLocation(cell, false);
  const DbuX init_x = init.x;
  const DbuY init_y = init.y;

  if (init_x > (rect.xMin() + rect.xMax()) / 2) {
    *x = rect.xMax();
  } else {
    *x = rect.xMin();
  }

  if (init_y > (rect.yMin() + rect.yMax()) / 2) {
    *y = rect.yMax();
  } else {
    *y = rect.yMin();
  }
}

int Opendp::rectDist(const Node* cell, const odb::Rect& rect) const
{
  int x, y;
  rectDist(cell, rect, &x, &y);
  const DbuPt init = initialLocation(cell, false);
  return sumXY(abs(init.x - x), abs(init.y - y));
}

// Place group cells toward region edges.
void Opendp::brickPlace2(const Group* group)
{
  vector<Node*> sorted_cells(group->getCells());

  std::ranges::sort(sorted_cells, [&](Node* cell1, Node* cell2) {
    return rectDist(cell1, *cell1->getRegion())
           < rectDist(cell2, *cell2->getRegion());
  });

  for (Node* cell : sorted_cells) {
    if (!cell->isHold()) {
      DbuX x;
      DbuY y;
      rectDist(cell, *cell->getRegion(), &x.v, &y.v);
      const GridPt legal = legalGridPt(cell, {x, y});
      // This looks for a site starting at the nearest corner in rect,
      // which seems broken. It should start looking at the nearest point
      // on the rect boundary. -cherry
      if (!diamondMove(cell, legal)) {
        logger_->error(DPL, 17, "cannot place instance {}.", cell->name());
      }
    }
  }
}

int Opendp::groupRefine(const Group* group)
{
  vector<Node*> sort_by_disp(group->getCells());

  std::ranges::sort(sort_by_disp, [&](Node* cell1, Node* cell2) {
    return (disp(cell1) > disp(cell2));
  });

  int count = 0;
  for (int i = 0; i < sort_by_disp.size() * group_refine_percent_; i++) {
    Node* cell = sort_by_disp[i];
    if (!cell->isHold() && !cell->isFixed()) {
      if (refineMove(cell)) {
        count++;
      }
    }
  }
  return count;
}

// This is NOT annealing. It is random swapping. -cherry
int Opendp::anneal(Group* group)
{
  std::mt19937 rand_gen(rand_seed_);
  int count = 0;

  // magic number alert
  using idx_range = boost::random::uniform_int_distribution<int>;
  const size_t num_cells = group->getCells().size();
  for (int i = 0; i < 100 * num_cells; i++) {
    const auto cell1_idx = idx_range(0, num_cells - 1)(rand_gen);
    const auto cell2_idx = idx_range(0, num_cells - 1)(rand_gen);
    Node* cell1 = group->getCells()[cell1_idx];
    Node* cell2 = group->getCells()[cell2_idx];
    if (swapCells(cell1, cell2)) {
      count++;
    }
  }
  return count;
}

// Not called -cherry.
int Opendp::refine()
{
  vector<Node*> sorted;
  sorted.reserve(network_->getNumCells());

  for (auto& cell : network_->getNodes()) {
    if (cell->getType() != Node::CELL) {
      continue;
    }
    if (!(cell->isFixed() || cell->isHold() || cell->inGroup())) {
      sorted.push_back(cell.get());
    }
  }
  std::ranges::sort(sorted, [&](Node* cell1, Node* cell2) {
    return disp(cell1) > disp(cell2);
  });

  int count = 0;
  for (int i = 0; i < sorted.size() * refine_percent_; i++) {
    Node* cell = sorted[i];
    if (!cell->isHold()) {
      if (refineMove(cell)) {
        count++;
      }
    }
  }
  return count;
}

////////////////////////////////////////////////////////////////

bool Opendp::diamondMove(Node* cell)
{
  const GridPt init = legalGridPt(cell, false);
  return diamondMove(cell, init);
}

bool Opendp::diamondMove(Node* cell, const GridPt& grid_pt)
{
  debugPrint(logger_,
             DPL,
             "place",
             1,
             "diamond move {} ({}, {}) to ({}, {})",
             cell->name(),
             cell->getLeft(),
             cell->getBottom(),
             grid_pt.x,
             grid_pt.y);
  const PixelPt pixel_pt
      = siteFinder().diamondSearch(cell, grid_pt.x, grid_pt.y);
  debugPrint(logger_,
             DPL,
             "place",
             1,
             "Diamond search {} ({}, {}) to ({}, {})",
             cell->name(),
             cell->getLeft(),
             cell->getBottom(),
             pixel_pt.x,
             pixel_pt.y);
  if (pixel_pt.pixel) {
    placeCell(cell, pixel_pt.x, pixel_pt.y);
    if (debug_observer_) {
      debug_observer_->drawSelected(cell->getDbInst(), false);
    }
    return true;
  }
  return false;
}

void Opendp::deepIterativePause(const std::string& message, bool only_print)
{
  if (deep_iterative_debug_ && debug_observer_) {
    logger_->report(message);
    if (!only_print) {
      debug_observer_->redrawAndPause();
    }
  }
}

bool Opendp::ripUpAndReplace(Node* target_cell)
{
  // A cell can be relocated several times here: once as the target cell, and
  // again as a surrounding cell of any later target.  Count every relocation,
  // the way the negotiation legalizer counts each place() call, instead of
  // once per cell.  unplaceCell() leaves the cell's coordinates alone, so
  // sampling the position right before diamondMove() still reflects where the
  // cell sat before the rip-up.
  auto move_and_count = [this](Node* cell) {
    const odb::Point pos_before = getDplLocation(cell);
    const bool placed = diamondMove(cell);
    if (getDplLocation(cell) != pos_before) {
      total_moves_++;
    }
    return placed;
  };

  const GridPt taget_cell_pixel = legalGridPt(target_cell, true);
  // magic number alert
  const GridY boundary_margin{3};
  const GridX margin_width{grid_->gridPaddedWidth(target_cell).v
                           * (1 + boundary_margin.v)};
  // The cells are unplaced and re-placed in this order, and the earlier ones
  // take the free sites first, so order them by id rather than by address.
  auto by_id
      = [](const Node* a, const Node* b) { return a->getId() < b->getId(); };
  std::set<Node*, decltype(by_id)> region_cells(by_id);
  for (GridX x = taget_cell_pixel.x - margin_width;
       x <= (taget_cell_pixel.x + margin_width);
       x++) {
    for (GridY y = taget_cell_pixel.y - boundary_margin;
         y <= (taget_cell_pixel.y + boundary_margin);
         y++) {
      Pixel* pixel = grid_->gridPixel(x, y);
      if (pixel) {
        Node* cell_in_pixel = pixel->cell;
        if (cell_in_pixel && !cell_in_pixel->isFixed()) {
          region_cells.insert(cell_in_pixel);
        }
      }
    }
  }

  deepIterativePause("pause after legalGridPt() inside ripUpAndReplace(), cell "
                     + target_cell->name());

  // erase region cells
  for (Node* around_cell : region_cells) {
    if (target_cell->inGroup() == around_cell->inGroup()) {
      unplaceCell(around_cell);
    }
  }

  deepIterativePause("pause after unplacing cells inside ripUpAndReplace()");

  // place target cell
  bool success = true;
  if (!move_and_count(target_cell)) {
    deepIterativePause(
        "failed diamondMove() inside ripUpAndReplace() for target cell "
            + target_cell->name(),
        /*only_print=*/true);
    placement_failures_.push_back(target_cell);
    success = false;
  }

  deepIterativePause(
      "pause after placing target cell inside ripUpAndReplace()");

  // re-place erased cells
  for (Node* around_cell : region_cells) {
    deepIterativePause(
        "pause before diamondMove() inside ripUpAndReplace() for surrounding "
        "cell "
        + around_cell->name());

    if (target_cell->inGroup() == around_cell->inGroup()
        && !move_and_count(around_cell)) {
      deepIterativePause(
          "failed diamondMove() inside ripUpAndReplace() for surrounding cell "
              + around_cell->name(),
          /*only_print=*/true);
      placement_failures_.push_back(around_cell);
      success = false;
    }
  }

  deepIterativePause(
      "pause after placing surrounding cells inside ripUpAndReplace()");

  return success;
}

bool Opendp::swapCells(Node* cell1, Node* cell2)
{
  if (cell1 != cell2 && !cell1->isHold() && !cell2->isHold()
      && cell1->getWidth() == cell2->getWidth()
      && cell1->getHeight() == cell2->getHeight() && !cell1->isFixed()
      && !cell2->isFixed()) {
    const int dist_change
        = distChange(cell1, cell2->getLeft(), cell2->getBottom())
          + distChange(cell2, cell1->getLeft(), cell1->getBottom());

    if (dist_change < 0) {
      Journal journal(grid_.get(), nullptr);
      MoveCellAction action1(cell1,
                             cell1->getLeft(),
                             cell1->getBottom(),
                             cell2->getLeft(),
                             cell2->getBottom(),
                             cell1->isPlaced());
      journal.addAction(action1);

      MoveCellAction action2(cell2,
                             cell2->getLeft(),
                             cell2->getBottom(),
                             cell1->getLeft(),
                             cell1->getBottom(),
                             cell2->isPlaced());
      journal.addAction(action2);

      const GridX grid_x1 = grid_->gridX(cell2);
      const GridY grid_y1 = grid_->gridSnapDownY(cell2);
      const GridX grid_x2 = grid_->gridX(cell1);
      const GridY grid_y2 = grid_->gridSnapDownY(cell1);

      unplaceCell(cell1);
      unplaceCell(cell2);
      placeCell(cell1, grid_x1, grid_y1);
      placeCell(cell2, grid_x2, grid_y2);
      // Check if placement is valid
      if (drc_engine_->checkDRC(cell1) && drc_engine_->checkDRC(cell2)) {
        return true;
      }
      journal.undo();
    }
  }
  return false;
}

bool Opendp::refineMove(Node* cell)
{
  const GridPt grid_pt = legalGridPt(cell, false);
  const PixelPt pixel_pt
      = siteFinder().diamondSearch(cell, grid_pt.x, grid_pt.y);

  if (pixel_pt.pixel) {
    if (abs(grid_pt.x - pixel_pt.x) > max_displacement_x_
        || abs(grid_pt.y - pixel_pt.y) > max_displacement_y_) {
      return false;
    }

    const int dist_change
        = distChange(cell,
                     gridToDbu(pixel_pt.x, grid_->getSiteWidth()),
                     grid_->gridYToDbu(pixel_pt.y));

    if (dist_change < 0) {
      unplaceCell(cell);
      placeCell(cell, pixel_pt.x, pixel_pt.y);
      return true;
    }
  }
  return false;
}

int Opendp::distChange(const Node* cell, const DbuX x, const DbuY y) const
{
  const DbuPt init = initialLocation(cell, false);
  const int cell_dist
      = sumXY(abs(cell->getLeft() - init.x), abs(cell->getBottom() - init.y));
  const int pt_dist = sumXY(abs(init.x - x), abs(init.y - y));
  return pt_dist - cell_dist;
}

////////////////////////////////////////////////////////////////

// Legalize cell origin
//  inside the core
//  row site
DbuPt Opendp::legalPt(const Node* cell, const DbuPt& pt) const
{
  // Move inside core.
  const DbuX site_width = grid_->getSiteWidth();
  const DbuX core_x = std::clamp(
      pt.x,
      DbuX{0},
      gridToDbu(grid_->getRowSiteCount(), site_width) - cell->getWidth());
  // Align with row site.
  const GridX grid_x{divRound(core_x.v, site_width.v)};
  const DbuX legal_x{gridToDbu(grid_x, site_width)};
  const DbuY core_y
      = std::clamp(pt.y, DbuY{0}, DbuY{core_.dy()} - cell->getHeight());
  const GridY grid_y = grid_->gridRoundY(core_y);
  DbuY legal_y = grid_->gridYToDbu(grid_y);

  return {legal_x, legal_y};
}

GridPt Opendp::legalGridPt(const Node* cell, const DbuPt& pt) const
{
  const DbuPt legal = legalPt(cell, pt);
  return GridPt(grid_->gridX(legal.x), grid_->gridSnapDownY(legal.y));
}

const Node* Opendp::overlappingBlock(const Node* cell, const DbuPt& pt) const
{
  const odb::Rect bbox(pt.x.v,
                       pt.y.v,
                       pt.x.v + cell->getWidth().v,
                       pt.y.v + cell->getHeight().v);
  const GridRect grid_box = grid_->gridCovering(bbox);
  for (GridY y = grid_box.ylo; y < grid_box.yhi; ++y) {
    for (GridX x = grid_box.xlo; x < grid_box.xhi; ++x) {
      const Pixel* pixel = grid_->gridPixel(x, y);
      if (pixel && pixel->cell && pixel->cell->isBlock()) {
        return pixel->cell;
      }
    }
  }
  return nullptr;
}

DbuPt Opendp::nearestBlockEdge(const Node* cell,
                               const DbuPt& legal_pt,
                               const Node* block) const
{
  struct Candidate
  {
    int64_t dist;
    DbuPt pt;
    bool operator>(const Candidate& other) const { return dist > other.dist; }
  };

  std::priority_queue<Candidate, std::vector<Candidate>, std::greater<>>
      candidates;
  std::unordered_set<const Node*> visited_blocks;
  visited_blocks.insert(block);

  const DbuX site_width = grid_->getSiteWidth();
  const GridY row_count = grid_->getRowCount();

  auto push_block_edges = [&](const odb::Rect& rect, const DbuPt& ref_pt) {
    const GridRect grid_box = grid_->gridCovering(rect);

    const DbuX left_x = gridToDbu(grid_box.xlo, site_width) - cell->getWidth();
    const DbuX right_x = gridToDbu(grid_box.xhi, site_width);

    const DbuY below_y = grid_->gridYToDbu(grid_box.ylo) - cell->getHeight();
    const DbuY above_y = grid_->gridYToDbu(std::min(grid_box.yhi, row_count));

    const DbuPt cell_edges[4] = {
        legalPt(cell, {left_x, ref_pt.y}),
        legalPt(cell, {right_x, ref_pt.y}),
        legalPt(cell, {ref_pt.x, below_y}),
        legalPt(cell, {ref_pt.x, above_y}),
    };
    for (const DbuPt& edge_pt : cell_edges) {
      const int64_t dist
          = std::abs(static_cast<int64_t>(edge_pt.x.v) - legal_pt.x.v)
            + std::abs(static_cast<int64_t>(edge_pt.y.v) - legal_pt.y.v);
      candidates.push({.dist = dist, .pt = edge_pt});
    }
  };

  push_block_edges(block->getBBox(), legal_pt);
  const DbuPt fallback = candidates.top().pt;

  while (!candidates.empty()) {
    const DbuPt cand = candidates.top().pt;
    candidates.pop();

    const Node* hit = overlappingBlock(cell, cand);
    if (hit == nullptr) {
      return cand;
    }
    if (visited_blocks.insert(hit).second) {
      push_block_edges(hit->getBBox(), cand);
    }
  }

  return fallback;
}

// Find the nearest valid site left/right/above/below, if any.
// The site doesn't need to be empty but mearly valid.  That should
// be a reasonable place to start the search.  Returns true if any
// site can be found.
bool Opendp::moveHopeless(const Node* cell, GridX& grid_x, GridY& grid_y) const
{
  GridX best_x = grid_x;
  GridY best_y = grid_y;
  int best_dist = std::numeric_limits<int>::max();
  const GridX site_count = grid_->getRowSiteCount();
  const GridY row_count = grid_->getRowCount();
  const DbuX site_width = grid_->getSiteWidth();

  for (GridX x = grid_x - 1; x >= 0; --x) {  // left
    const Pixel& p = grid_->pixel(grid_y, x);
    if (p.is_valid && !p.is_hopeless) {
      best_dist = gridToDbu(grid_x - x - 1, site_width).v;
      best_x = x;
      best_y = grid_y;
      break;
    }
  }
  for (GridX x = grid_x + 1; x < site_count; ++x) {  // right
    const Pixel& p = grid_->pixel(grid_y, x);
    if (p.is_valid && !p.is_hopeless) {
      const int dist = gridToDbu(x - grid_x, site_width).v - cell->getWidth().v;
      if (dist < best_dist) {
        best_dist = dist;
        best_x = x;
        best_y = grid_y;
      }
      break;
    }
  }
  for (GridY y = grid_y - 1; y >= 0; --y) {  // below
    const Pixel& p = grid_->pixel(y, grid_x);
    if (p.is_valid && !p.is_hopeless) {
      const int dist = (grid_->gridYToDbu(grid_y) - grid_->gridYToDbu(y)).v;
      if (dist < best_dist) {
        best_dist = dist;
        best_x = grid_x;
        best_y = y;
      }
      break;
    }
  }
  for (GridY y = grid_y + 1; y < row_count; ++y) {  // above
    const Pixel& p = grid_->pixel(y, grid_x);
    if (p.is_valid && !p.is_hopeless) {
      const int dist = (grid_->gridYToDbu(y) - grid_->gridYToDbu(grid_y)).v;
      if (dist < best_dist) {
        best_dist = dist;
        best_x = grid_x;
        best_y = y;
      }
      break;
    }
  }
  if (best_dist != std::numeric_limits<int>::max()) {
    grid_x = best_x;
    grid_y = best_y;
    return true;
  }
  return false;
}

void Opendp::initMacrosAndGrid()
{
  importDb();
  adjustNodesOrient();
  initGrid();
  grid_->setFixedGridCells(*network_);
}

DbuPt Opendp::pointOffMacro(const Node& cell)
{
  // Clamp into the core first: a cell in the die margin covers no pixels,
  // so the macro it would be clamped onto would go unseen.
  const DbuPt init = legalPt(&cell, initialLocation(&cell, false));
  if (const Node* block = overlappingBlock(&cell, init)) {
    return nearestBlockEdge(&cell, init, block);
  }
  return init;
}

void Opendp::roughLegalizeCell(odb::dbInst* db_inst)
{
  if (db_inst->getPlacementStatus().isFixed()) {
    return;
  }
  if (!grid_->hasPixels()) {
    // pointOffMacro below reads the pixels. detailed_placement and
    // check_placement free them on return, and no dpl command may have
    // made them yet in this process (e.g. the design was read from an ODB
    // and the resizer is the first to call here).
    initMacrosAndGrid();
  }
  Node cell = Node::makeCell(db_inst, network_->instBBox(db_inst));
  // returns the initial position of the cell
  const DbuPt init_pos = initialLocation(&cell, false);
  // returns the modified position if the cell is in a macro
  const DbuPt legal_pt = pointOffMacro(cell);
  // return the modified position if the cell is outside the die
  const DbuPt new_pos = legalPt(&cell, legal_pt);

  if (init_pos == new_pos) {
    return;
  }

  // transform to grid Pos for align
  const GridPt legal_grid_pt{grid_->gridX(DbuX{new_pos.x}),
                             grid_->gridSnapDownY(DbuY{new_pos.y})};
  // Transform position on real position
  setGridLoc(&cell, legal_grid_pt.x, legal_grid_pt.y);
  // Set position of cell on db
  db_inst->setLocation(core_.xMin() + cell.getLeft().v,
                       core_.yMin() + cell.getBottom().v);
}

DbuPt Opendp::initialLocation(const Node* cell, const bool padded) const
{
  DbuPt loc;
  cell->getDbInst()->getLocation(loc.x.v, loc.y.v);
  loc.x -= core_.xMin();
  if (padded) {
    loc.x -= gridToDbu(padding_->padLeft(cell), grid_->getSiteWidth());
  }
  loc.y -= core_.yMin();
  return loc;
}

// Legalize pt origin for cell
//  inside the core
//  row site
//  not on top of a macro
//  not in a hopeless site
DbuPt Opendp::legalPt(const Node* cell, const bool padded) const
{
  if (cell->isFixed()) {
    logger_->critical(
        DPL, 26, "legalPt called on fixed cell {}.", cell->name());
  }

  const DbuPt init = initialLocation(cell, padded);
  DbuPt legal_pt = legalPt(cell, init);
  GridX grid_x = grid_->gridX(legal_pt.x);
  GridY grid_y = grid_->gridSnapDownY(legal_pt.y);

  Pixel* pixel = grid_->gridPixel(grid_x, grid_y);
  if (pixel) {
    // Move std cells off of macros.  First try the is_hopeless strategy
    if (pixel->is_hopeless && moveHopeless(cell, grid_x, grid_y)) {
      legal_pt = DbuPt(gridToDbu(grid_x, grid_->getSiteWidth()),
                       grid_->gridYToDbu(grid_y));
      pixel = grid_->gridPixel(grid_x, grid_y);
    }

    const Node* block = pixel->cell;

    // If that didn't do the job fall back on the old move to nearest
    // edge strategy.  This doesn't consider site availability at the
    // end used so it is secondary.
    if (block && block->isBlock()) {
      const odb::Rect block_bbox = block->getBBox();
      if ((legal_pt.x + cell->getWidth()) >= block_bbox.xMin()
          && legal_pt.x <= block_bbox.xMax()
          && (legal_pt.y + cell->getHeight()) >= block_bbox.yMin()
          && legal_pt.y <= block_bbox.yMax()) {
        legal_pt = nearestBlockEdge(cell, legal_pt, block);
      }
    }
  }

  return legal_pt;
}

GridPt Opendp::legalGridPt(const Node* cell, const bool padded) const
{
  const DbuPt pt = legalPt(cell, padded);
  return GridPt(grid_->gridX(pt.x), grid_->gridSnapDownY(pt.y));
}

void Opendp::setGridLoc(Node* cell, const GridX x, const GridY y)
{
  cell->setLeft(gridToDbu(x, grid_->getSiteWidth()));
  cell->setBottom(grid_->gridYToDbu(y));
}
void Opendp::placeCell(Node* cell, const GridX x, const GridY y)
{
  const DbuX original_x = cell->getLeft();
  const DbuY original_y = cell->getBottom();
  const bool was_placed = cell->isPlaced();
  setGridLoc(cell, x, y);
  grid_->paintPixel(cell);
  cell->setPlaced(true);
  odb::dbSite* site = cell->getSite();
  cell->setOrient(grid_->getSiteOrientation(x, y, site).value());
  if (journal_) {
    MoveCellAction action(cell,
                          original_x,
                          original_y,
                          cell->getLeft(),
                          cell->getBottom(),
                          was_placed);
    journal_->addAction(action);
  }
}

void Opendp::unplaceCell(Node* cell)
{
  if (cell->isFixed() || !cell->isPlaced()) {
    return;
  }
  if (journal_) {
    UnplaceCellAction action(cell, cell->isHold());
    journal_->addAction(action);
  }
  grid_->erasePixel(cell);
  cell->setPlaced(false);
  cell->setHold(false);
}

}  // namespace dpl

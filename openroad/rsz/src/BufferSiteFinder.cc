// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "BufferSiteFinder.hh"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "fmt/format.h"
#include "grt/GlobalRouter.h"
#include "grt/RoutingCongestion.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/PlacementDensityGrid.hh"
#include "rsz/Resizer.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

namespace {

// Most rings freeSiteInRegion() searches, in footprints.
constexpr int kFreeSpotRings = 8;

// How many GCells out from its own siteInBox() may move a cell: the 7x7 GCells
// around it.
constexpr int kBoxRadius = 3;

// The density test is a fit test: a GCell takes a buffer only while its
// density, counting the buffer's own footprint, stays at or under this.
constexpr float kMaxDensity = 1.0f;

// Bounds on the congestion ceiling, as routing usage over capacity. The ceiling
// is the mean congestion between a cell's driver and its loads, clamped to
// these, or kMinCeiling without loads; a new cell goes, and an instance grows,
// only in a GCell at or under it. The floor admits the GCells a route crosses
// where the mean is a few percent; the cap keeps cells out of nearly full
// GCells where the mean is high.
constexpr float kMinCeiling = 0.50f;
constexpr float kMaxCeiling = 0.95f;

// Whether `at` is in `area`, whose upper edges belong to the next GCell as in
// the congestion map's lookup.
bool holds(const odb::Rect& area, const odb::Point& at)
{
  return at.x() >= area.xMin() && at.x() < area.xMax() && at.y() >= area.yMin()
         && at.y() < area.yMax();
}

}  // namespace

BufferSiteFinder::BufferSiteFinder(Resizer* resizer)
    : resizer_(resizer), logger_(resizer->logger())
{
}

const PlacementDensityGrid* BufferSiteFinder::densityGrid()
{
  odb::dbBlock* block = resizer_->block();
  // Checked first, so the worker planners only read once prepareForPlanning()
  // has found no grid.
  if (block == nullptr || block == no_density_block_) {
    return nullptr;
  }
  try {
    if (const PlacementDensityGrid* grid = resizer_->placementDensityGrid()) {
      return grid;
    }
  } catch (const std::runtime_error& error) {
    // A routing layer short of tracks, which the GCells are measured from:
    // the siting is advisory, so do without it rather than abort.
    debugPrint(
        logger_, RSZ, "pnr_aware", 1, "no density grid: {}", error.what());
  }
  no_density_block_ = block;
  return nullptr;
}

grt::RoutingCongestion* BufferSiteFinder::routingCongestion() const
{
  // The congestion map is used only once the design is legalized and globally
  // routed (see Resizer::congestionAware()). Before that it is a RUDY map that
  // grt rebuilds over the whole design after each netlist edit, so even asking
  // for it is expensive.
  if (!resizer_->congestionAware()) {
    return nullptr;
  }
  grt::GlobalRouter* router = resizer_->globalRouter();
  return router != nullptr ? router->getRoutingCongestion() : nullptr;
}

std::optional<BufferSiteFinder::DriverLoadBoxes>
BufferSiteFinder::driverLoadBoxes(const odb::Point& driver,
                                  const std::vector<odb::Point>& loads)
{
  if (loads.empty()) {
    return std::nullopt;
  }
  odb::Rect span(driver, driver);
  odb::Point nearest = loads.front();
  int64_t nearest_dist = std::numeric_limits<int64_t>::max();
  for (const odb::Point& load : loads) {
    span.merge(odb::Rect(load, load));
    // The first of equally near loads.
    const int64_t dist = odb::Point::manhattanDistance(driver, load);
    if (dist < nearest_dist) {
      nearest = load;
      nearest_dist = dist;
    }
  }
  return DriverLoadBoxes{.nearest = odb::Rect(driver, nearest), .span = span};
}

const BufferSiteFinder::RowGrid* BufferSiteFinder::rowGrid()
{
  odb::dbBlock* block = resizer_->block();
  if (block == nullptr) {
    return nullptr;
  }
  if (row_grid_block_ == block && row_grid_.isValid()) {
    return &row_grid_;
  }

  row_grid_ = RowGrid();
  row_grid_block_ = block;
  bool first = true;
  for (odb::dbRow* row : block->getRows()) {
    odb::dbSite* site = row->getSite();
    // Pad rows are not placement rows; dpl ignores them too.
    if (site->getClass() == odb::dbSiteClass::PAD
        || row->getDirection() != odb::dbRowDir::HORIZONTAL) {
      continue;
    }
    const odb::Rect bbox = row->getBBox();
    row_grid_.row_y.push_back(bbox.yMin());
    const int height = bbox.dy();
    row_grid_.row_pitch
        = first ? height : std::min(row_grid_.row_pitch, height);
    const int width = site->getWidth();
    // Mixed site widths are rare; the narrowest one is the safe grid to snap
    // to, since every wider row is a multiple of it in practice.
    row_grid_.site_width
        = first ? width : std::min(row_grid_.site_width, width);
    row_grid_.x_min
        = first ? bbox.xMin() : std::min(row_grid_.x_min, bbox.xMin());
    row_grid_.x_max
        = first ? bbox.xMax() : std::max(row_grid_.x_max, bbox.xMax());
    first = false;
  }
  std::ranges::sort(row_grid_.row_y);
  const auto duplicates = std::ranges::unique(row_grid_.row_y);
  row_grid_.row_y.erase(duplicates.begin(), duplicates.end());

  return row_grid_.isValid() ? &row_grid_ : nullptr;
}

float BufferSiteFinder::congestion(const odb::Point& at)
{
  grt::RoutingCongestion* congestion = routingCongestion();
  return congestion != nullptr ? congestion->congestion(at) : 0.0f;
}

bool BufferSiteFinder::instancesOnGrid()
{
  const RowGrid* grid = rowGrid();
  odb::dbBlock* block = resizer_->block();
  if (grid == nullptr || block == nullptr) {
    return false;
  }
  for (odb::dbInst* inst : block->getInsts()) {
    // The same cells the density queries measure: pads and macros sit outside
    // the rows, and a cell nothing has placed yet says nothing either way.
    if (!inst->getMaster()->isCore()
        || !inst->getPlacementStatus().isPlaced()) {
      continue;
    }
    int x, y;
    inst->getLocation(x, y);
    if ((x - grid->x_min) % grid->site_width != 0) {
      return false;
    }
    // row_y is sorted and deduplicated.
    if (!std::ranges::binary_search(grid->row_y, y)) {
      return false;
    }
  }
  return true;
}

bool BufferSiteFinder::isFreeSpot(const odb::Point& at, odb::dbMaster* master)
{
  const PlacementDensityGrid* grid = densityGrid();
  if (grid == nullptr || master == nullptr) {
    return false;
  }
  const odb::Rect footprint(at.x(),
                            at.y(),
                            at.x() + static_cast<int>(master->getWidth()),
                            at.y() + static_cast<int>(master->getHeight()));
  // Exact at the footprint's size, where its density would only be the
  // GCell's average. Off the rows and under a hard blockage count as taken.
  return grid->isFree(footprint);
}

float BufferSiteFinder::gcellDensity(const odb::Point& at)
{
  const std::optional<HomeCell> home = gcellAt(at);
  return home ? home->density : 0.0f;
}

int BufferSiteFinder::tileSize()
{
  grt::RoutingCongestion* congestion = routingCongestion();
  return congestion != nullptr ? congestion->tileSize() : 0;
}

void BufferSiteFinder::resetGrids()
{
  no_density_block_ = nullptr;
  row_grid_block_ = nullptr;
}

std::vector<BufferSiteFinder::GCell> BufferSiteFinder::gcellsIn(
    const odb::Rect& region,
    const odb::Point& prefer_near)
{
  std::vector<GCell> gcells;
  grt::RoutingCongestion* congestion = routingCongestion();
  if (congestion == nullptr) {
    return gcells;
  }
  for (const grt::RoutingCongestion::GCell& cell :
       congestion->gcellsByCongestion(region, prefer_near)) {
    gcells.push_back({.rect = cell.rect, .congestion = cell.congestion});
  }
  return gcells;
}

void BufferSiteFinder::prepareForPlanning()
{
  // Also latches the placed, legalized and routed checks, and the row grid.
  if (!resizer_->pnrAware()) {
    return;
  }
  // The congestion map, which tileSize() builds.
  tileSize();
  // The density grid, which every density query reads; building it lazily
  // from two worker threads would race.
  densityGrid();
}

BufferSiteFinder::Stats BufferSiteFinder::stats() const
{
  const std::scoped_lock lock(stats_mutex_);
  return stats_;
}

void BufferSiteFinder::resetStats()
{
  const std::scoped_lock lock(stats_mutex_);
  stats_ = Stats();
}

void BufferSiteFinder::record(const std::function<void(Stats&)>& update)
{
  const std::scoped_lock lock(stats_mutex_);
  update(stats_);
}

bool BufferSiteFinder::onSites(const odb::Point& at, odb::dbMaster* master)
{
  const RowGrid* grid = rowGrid();
  if (grid == nullptr || master == nullptr) {
    return false;
  }
  const int width = static_cast<int>(master->getWidth());
  return at.x() >= grid->x_min && at.x() + width <= grid->x_max
         && (at.x() - grid->x_min) % grid->site_width == 0
         && std::ranges::binary_search(grid->row_y, at.y());
}

odb::Point BufferSiteFinder::alignIn(const odb::Rect& bounds,
                                     const odb::Point& desired,
                                     odb::dbMaster* master)
{
  const RowGrid* grid = rowGrid();
  if (grid == nullptr) {
    return desired;
  }
  const int width
      = master != nullptr ? static_cast<int>(master->getWidth()) : 0;

  // The point of the bounds nearest where the cell was asked for, moved in
  // far enough for the cell to sit inside them when they are that big.
  const int x_lo = bounds.xMin();
  const int x_hi = std::max(x_lo, bounds.xMax() - width);
  int x = std::clamp(desired.x(), x_lo, x_hi);
  const int y = std::clamp(desired.y(), bounds.yMin(), bounds.yMax());

  // Snap to the placement grid, stepping back when rounding to the nearest site
  // leaves the bounds. A cell wider than the bounds belongs to the area holding
  // its lower-left corner (see searchSpot()), so only its origin must stay in.
  x = grid->x_min
      + ((std::max(0, x - grid->x_min) + (grid->site_width / 2))
         / grid->site_width)
            * grid->site_width;
  if (x > x_hi && x - grid->site_width >= x_lo) {
    x -= grid->site_width;
  } else if (x < x_lo && x + grid->site_width < bounds.xMax()) {
    x += grid->site_width;
  }
  x = std::clamp(x, grid->x_min, std::max(grid->x_min, grid->x_max - width));

  // The row nearest `y` among those whose origin is inside the bounds, so the
  // cell stays in the GCell that was judged; the nearest row overall only when
  // no origin is inside.
  const auto rows_begin = grid->row_y.begin();
  const auto first
      = std::lower_bound(rows_begin, grid->row_y.end(), bounds.yMin());
  const auto last = std::lower_bound(first, grid->row_y.end(), bounds.yMax());
  auto lo = first;
  auto hi = last;
  if (first == last) {
    lo = rows_begin;
    hi = grid->row_y.end();
  }
  const auto above = std::lower_bound(lo, hi, y);
  auto row = above;
  if (row == hi || (row != lo && y - *(row - 1) < *row - y)) {
    row--;
  }
  return {x, *row};
}

std::optional<odb::Point> BufferSiteFinder::searchSpot(
    const odb::Rect& bounds,
    const odb::Point& desired,
    odb::dbMaster* master,
    const int max_rings,
    const std::function<bool(const odb::Rect& footprint)>& accept)
{
  const RowGrid* grid = rowGrid();
  if (grid == nullptr || master == nullptr) {
    return std::nullopt;
  }
  const int width = static_cast<int>(master->getWidth());
  const int height = static_cast<int>(master->getHeight());
  if (width <= 0 || height <= 0 || grid->x_max - grid->x_min < width) {
    return std::nullopt;
  }

  const odb::Point anchor = alignIn(bounds, desired, master);
  const auto anchor_row
      = std::ranges::lower_bound(grid->row_y, anchor.y()) - grid->row_y.begin();

  // Every row origin and site within `max_rings` footprints of the anchor
  // whose origin is inside the bounds: a cell wider than the bounds belongs to
  // the area holding its lower-left corner. Stepping a site at a time finds a
  // gap that is not a whole number of footprints from the anchor.
  const int row_lo = std::max(0, static_cast<int>(anchor_row) - max_rings);
  const int row_hi = std::min(static_cast<int>(grid->row_y.size()) - 1,
                              static_cast<int>(anchor_row) + max_rings);
  const int reach = max_rings * width;
  const int x_lo = std::max({bounds.xMin(), anchor.x() - reach, grid->x_min});
  const int x_hi
      = std::min({bounds.xMax() - 1, anchor.x() + reach, grid->x_max - width});
  if (x_lo > x_hi) {
    return std::nullopt;
  }
  const int site = grid->site_width;
  const int first_x
      = grid->x_min + ((x_lo - grid->x_min + site - 1) / site) * site;

  // Nearest first, by Manhattan distance, then by position.
  std::vector<std::pair<int64_t, odb::Point>> spots;
  for (int row = row_lo; row <= row_hi; row++) {
    const int y = grid->row_y[row];
    if (y < bounds.yMin() || y >= bounds.yMax()) {
      continue;
    }
    for (int x = first_x; x <= x_hi; x += site) {
      const odb::Point at(x, y);
      spots.emplace_back(odb::Point::manhattanDistance(at, anchor), at);
    }
  }
  std::ranges::sort(spots, [](const auto& a, const auto& b) {
    if (a.first != b.first) {
      return a.first < b.first;
    }
    return std::pair(a.second.y(), a.second.x())
           < std::pair(b.second.y(), b.second.x());
  });
  for (const auto& [distance, at] : spots) {
    if (accept(odb::Rect(at.x(), at.y(), at.x() + width, at.y() + height))) {
      return at;
    }
  }
  return std::nullopt;
}

odb::Point BufferSiteFinder::plannedSite(const Site& site,
                                         odb::dbMaster* master)
{
  // A point costed off the rows (a rebuffer kept in its home GCell) is snapped
  // to a site first, so what is checked for room is where the cell will sit. A
  // site already inside the region stays: its origin may lie within a
  // footprint of the edge, which alignIn() would pull back onto its neighbor.
  return holds(site.region, site.location) && onSites(site.location, master)
             ? site.location
             : alignIn(site.region, site.location, master);
}

std::optional<odb::Point> BufferSiteFinder::findFreeSite(const Site& site,
                                                         odb::dbMaster* master)
{
  if (master == nullptr || densityGrid() == nullptr || site.region.dx() <= 0
      || site.region.dy() <= 0) {
    return std::nullopt;
  }
  const odb::Point planned = plannedSite(site, master);
  if (isFreeSpot(planned, master)) {
    return planned;
  }
  const RowGrid* grid = rowGrid();
  if (grid == nullptr) {
    return std::nullopt;
  }

  // Just enough rings to cover the GCell: a ring is a footprint in x and a row
  // in y, and searchSpot() clips to `bounds`.
  const int width = static_cast<int>(master->getWidth());
  const int rings_x = width > 0 ? site.region.dx() / width + 1 : 1;
  const int rings_y
      = grid->row_pitch > 0 ? site.region.dy() / grid->row_pitch + 1 : 1;
  const int rings = std::clamp(std::max(rings_x, rings_y), 1, kFreeSpotRings);

  return searchSpot(
      site.region, planned, master, rings, [&](const odb::Rect& footprint) {
        return isFreeSpot(odb::Point(footprint.xMin(), footprint.yMin()),
                          master);
      });
}

odb::Point BufferSiteFinder::freeSiteInRegion(const Site& site,
                                              odb::dbMaster* master)
{
  if (master == nullptr || densityGrid() == nullptr) {
    return site.location;
  }
  // No judged GCell to stay inside: -pnr_aware off, or no grid.
  if (site.region.dx() <= 0 || site.region.dy() <= 0) {
    return site.location;
  }
  const odb::Point planned = plannedSite(site, master);
  const std::optional<odb::Point> spot = findFreeSite(site, master);
  if (spot == planned || rowGrid() == nullptr) {
    return planned;
  }
  if (!spot) {
    // Every site of the GCell is taken. Keep the planned point in the accepted
    // GCell; insertBufferPostProcess() legalizes the overlap.
    record([](Stats& s) { s.stacked_full++; });
    debugPrint(logger_,
               RSZ,
               "pnr_aware",
               2,
               "stacked {} at ({}, {}): every site of {} is taken, keeping "
               "the planned point",
               master->getName(),
               planned.x(),
               planned.y(),
               asMicrons(site.region));
    return planned;
  }

  record([](Stats& s) { s.unstacked++; });
  debugPrint(logger_,
             RSZ,
             "pnr_aware",
             3,
             "unstack {} at ({}, {}) -> ({}, {}) within {}: planned site "
             "taken, moved {} DBU inside the same GCell",
             master->getName(),
             planned.x(),
             planned.y(),
             spot->x(),
             spot->y(),
             asMicrons(site.region),
             odb::Point::manhattanDistance(planned, *spot));
  return *spot;
}

std::string BufferSiteFinder::asMicrons(const odb::Rect& rect) const
{
  odb::dbBlock* block = resizer_->block();
  if (block == nullptr) {
    return fmt::format("({}, {}) ({}, {})",
                       rect.xMin(),
                       rect.yMin(),
                       rect.xMax(),
                       rect.yMax());
  }
  return fmt::format("({:.2f}, {:.2f}) ({:.2f}, {:.2f})",
                     block->dbuToMicrons(rect.xMin()),
                     block->dbuToMicrons(rect.yMin()),
                     block->dbuToMicrons(rect.xMax()),
                     block->dbuToMicrons(rect.yMax()));
}

bool BufferSiteFinder::siting(odb::dbMaster* master)
{
  return resizer_->pnrAware() && master != nullptr && rowGrid() != nullptr
         && tileSize() > 0 && densityGrid() != nullptr;
}

BufferSiteFinder::RectFill BufferSiteFinder::rectFill(const odb::Rect& rect)
{
  const PlacementDensityGrid* grid = densityGrid();
  if (grid == nullptr) {
    return {.density = 0.0f, .usable = static_cast<double>(rect.area())};
  }
  const PlacementDensity density = grid->getDensity(rect);
  const double usable
      = static_cast<double>(density.region_area) - density.blocked_area;
  // Nothing fits where no cell can go, off the core or under a blockage, so
  // that reads full rather than empty.
  if (usable <= 0.0) {
    return {.density = 1.0f, .usable = 0.0};
  }
  const float fill
      = static_cast<float>(std::min(1.0, density.instance_area / usable));
  return {.density = fill, .usable = usable};
}

double BufferSiteFinder::footprintArea(odb::dbMaster* master)
{
  if (master == nullptr) {
    return 0.0;
  }
  return static_cast<double>(master->getWidth())
         * static_cast<double>(master->getHeight());
}

float BufferSiteFinder::footprintShare(odb::dbMaster* master,
                                       const double usable)
{
  if (master == nullptr) {
    return 0.0f;
  }
  if (usable <= 0.0) {
    return 1.0f;
  }
  return static_cast<float>(footprintArea(master) / usable);
}

std::optional<BufferSiteFinder::HomeCell> BufferSiteFinder::gcellAt(
    const odb::Point& at)
{
  // The GCells holding the point, two or four on a GCell boundary; pick the one
  // that contains it.
  const std::vector<GCell> cells = gcellsIn(odb::Rect(at, at), at);
  if (cells.empty()) {
    return std::nullopt;
  }
  const GCell* holding = &cells.front();
  for (const GCell& cell : cells) {
    if (cell.rect.intersects(at)) {
      holding = &cell;
      break;
    }
  }
  HomeCell home;
  home.rect = holding->rect;
  home.congestion = holding->congestion;
  const RectFill fill = rectFill(home.rect);
  home.density = fill.density;
  home.usable = fill.usable;
  return home;
}

std::optional<BufferSiteFinder::Site> BufferSiteFinder::siteNewCell(
    const odb::Point& desired,
    odb::dbMaster* master,
    const std::optional<DriverLoadBoxes>& boxes)
{
  Site stay;
  stay.location = desired;
  if (!siting(master)) {
    return stay;
  }
  std::optional<Site> site = siteInBox(desired, master, boxes);
  if (!site || site->region.dx() <= 0 || site->region.dy() <= 0) {
    return site;
  }
  // Snapped into the judged GCell and off any cell already there, unless
  // siteEmptiest() did so for another GCell.
  if (!site->snapped) {
    site->location = freeSiteInRegion(*site, master);
  }
  return site;
}

std::optional<float> BufferSiteFinder::meanCongestion(
    const odb::Rect& span) const
{
  grt::RoutingCongestion* map = routingCongestion();
  if (map == nullptr) {
    return std::nullopt;
  }
  return map->congestion(span, grt::RoutingCongestion::Aggregate::kMean);
}

float BufferSiteFinder::siteCeiling(const std::optional<DriverLoadBoxes>& boxes,
                                    const bool tally)
{
  std::optional<float> mean;
  if (boxes) {
    mean = meanCongestion(boxes->span);
  }
  if (!mean) {
    if (tally) {
      record([](Stats& s) { s.no_loads++; });
    }
    return kMinCeiling;
  }
  const float ceiling = std::clamp(*mean, kMinCeiling, kMaxCeiling);
  if (tally) {
    record([&mean, ceiling](Stats& s) {
      s.mean_ceilings++;
      s.mean_ceiling_sum += ceiling;
      if (*mean < kMinCeiling) {
        s.floored++;
      } else if (*mean > kMaxCeiling) {
        s.capped++;
      }
    });
  }
  return ceiling;
}

bool BufferSiteFinder::newCellAllowed(
    const odb::Point& desired,
    odb::dbMaster* master,
    const std::optional<DriverLoadBoxes>& boxes)
{
  // A cell that stays where it is asked for is never declined.
  if (!siting(master)) {
    return true;
  }
  const std::optional<HomeCell> home = gcellAt(desired);
  if (!home) {
    return true;
  }
  std::optional<odb::Rect> bounds;
  if (boxes) {
    bounds = boxes->nearest;
  }
  return emptiestGCell(
             *home, desired, master, bounds, siteCeiling(boxes, false))
      .has_value();
}

std::optional<BufferSiteFinder::Site> BufferSiteFinder::siteInBox(
    const odb::Point& desired,
    odb::dbMaster* master,
    const std::optional<DriverLoadBoxes>& boxes)
{
  std::optional<odb::Rect> bounds;
  if (boxes) {
    bounds = boxes->nearest;
  }
  const float ceiling = siteCeiling(boxes, true);
  std::optional<Site> site = siteEmptiest(desired, master, bounds, ceiling);
  if (!site) {
    debugPrint(logger_,
               RSZ,
               "pnr_aware",
               2,
               "decline {} at ({}, {}): no GCell within {} of its own and "
               "inside the driver-load box {} is at or under {:.0f}% "
               "congestion with room",
               master->getName(),
               desired.x(),
               desired.y(),
               kBoxRadius,
               bounds ? asMicrons(*bounds) : std::string("(none)"),
               ceiling * 100);
  }
  return site;
}

BufferSiteFinder::Site BufferSiteFinder::siteAt(const odb::Point& at)
{
  Site site;
  site.location = at;
  if (const std::optional<HomeCell> home = gcellAt(at)) {
    site.region = home->rect;
    site.congestion = home->congestion;
    site.density = home->density;
  }
  return site;
}

std::optional<BufferSiteFinder::Candidate> BufferSiteFinder::emptiestGCell(
    const HomeCell& home,
    const odb::Point& desired,
    odb::dbMaster* master,
    const std::optional<odb::Rect>& bounds,
    const float max_congestion)
{
  // One row and one site of slack, so a cell on a straight wire can still
  // snap to the rows and sites beside it.
  std::optional<odb::Rect> box;
  if (bounds) {
    const RowGrid* grid = rowGrid();
    const int slack_x = grid != nullptr ? grid->site_width : 0;
    const int slack_y = grid != nullptr ? grid->row_pitch : 0;
    box = odb::Rect(bounds->xMin() - slack_x,
                    bounds->yMin() - slack_y,
                    bounds->xMax() + slack_x,
                    bounds->yMax() + slack_y);
  }
  // A margin of radius - 1/2 GCells reaches into the GCells `radius` away.
  const int margin = tileSize() * (2 * kBoxRadius - 1) / 2;
  const std::vector<GCell> around = gcellsIn(home.rect.bloat(margin), desired);
  const auto better = [](const Candidate& a, const Candidate& b) {
    if (a.density != b.density) {
      return a.density < b.density;
    }
    if (a.home != b.home) {
      return a.home;
    }
    if (a.distance != b.distance) {
      return a.distance < b.distance;
    }
    return std::pair(a.gcell.rect.yMin(), a.gcell.rect.xMin())
           < std::pair(b.gcell.rect.yMin(), b.gcell.rect.xMin());
  };
  std::optional<Candidate> best;
  for (const GCell& cell : around) {
    if (cell.congestion > max_congestion) {
      continue;
    }
    const bool is_home = cell.rect == home.rect;
    const RectFill fill
        = is_home ? RectFill{.density = home.density, .usable = home.usable}
                  : rectFill(cell.rect);
    const float density = fill.density;
    if (density + footprintShare(master, fill.usable) > kMaxDensity) {
      continue;
    }
    Candidate candidate{
        .gcell = cell,
        .region = cell.rect,
        .density = density,
        .home = is_home,
        .distance = odb::manhattanDistance(cell.rect, desired),
    };
    // The home GCell stays a candidate; any other must reach into the box.
    if (box && !is_home) {
      cell.rect.intersection(*box, candidate.region);
      if (candidate.region.dx() <= 0 || candidate.region.dy() <= 0) {
        continue;
      }
    }
    // A cell snaps to a row origin and a site, so a sliver of the GCell
    // between two rows or two sites holds none and would put it in the
    // neighbor.
    if (!is_home
        && !holds(candidate.region,
                  alignIn(candidate.region, desired, master))) {
      continue;
    }
    if (!best || better(candidate, *best)) {
      best = candidate;
    }
  }
  return best;
}

std::optional<BufferSiteFinder::Site> BufferSiteFinder::siteEmptiest(
    const odb::Point& desired,
    odb::dbMaster* master,
    const std::optional<odb::Rect>& bounds,
    const float max_congestion)
{
  Site stay;
  stay.location = desired;
  if (!siting(master)) {
    return stay;
  }
  const std::optional<HomeCell> home = gcellAt(desired);
  if (!home) {
    return stay;
  }
  const std::optional<Candidate> best
      = emptiestGCell(*home, desired, master, bounds, max_congestion);
  if (!best) {
    record([](Stats& s) { s.no_site++; });
    return std::nullopt;
  }
  if (best->home) {
    record([](Stats& s) {
      s.sited++;
      s.kept++;
    });
    stay.region = home->rect;
    stay.congestion = home->congestion;
    stay.density = home->density;
    return stay;
  }
  Site site;
  site.region = best->region;
  site.congestion = best->gcell.congestion;
  site.density = best->density;
  site.location = desired;
  site.location = freeSiteInRegion(site, master);
  site.snapped = true;
  site.displacement = odb::Point::manhattanDistance(desired, site.location);
  record([&site](Stats& s) {
    s.sited++;
    s.displacement_sum += site.displacement;
    s.displacement_max = std::max(s.displacement_max, site.displacement);
  });
  return site;
}

bool BufferSiteFinder::upsizeFits(odb::dbInst* inst, odb::dbMaster* master)
{
  return judgeUpsize(inst, master, /*tally=*/true);
}

bool BufferSiteFinder::upsizeAllowed(odb::dbInst* inst, odb::dbMaster* master)
{
  return judgeUpsize(inst, master, /*tally=*/false);
}

bool BufferSiteFinder::judgeUpsize(odb::dbInst* inst,
                                   odb::dbMaster* master,
                                   const bool tally)
{
  if (inst == nullptr || !siting(master)) {
    return true;
  }
  const odb::Point at = inst->getLocation();
  const std::optional<HomeCell> home = gcellAt(at);
  if (!home) {
    return true;
  }
  // Congestion of the instance's own GCell; room in the GCells within one ring
  // of it.
  const int tile = tileSize();
  odb::Rect window = home->rect;
  for (const GCell& cell : gcellsIn(home->rect.bloat(tile / 2), at)) {
    window.merge(cell.rect);
  }
  const RectFill fill = rectFill(window);
  const float density = fill.density;
  // With no usable area both shares read 1 and cancel, so a cell that grows
  // takes a whole window's worth and one that does not takes nothing.
  const bool grows = footprintArea(master) > footprintArea(inst->getMaster());
  const float growth
      = fill.usable > 0.0 ? footprintShare(master, fill.usable)
                                - footprintShare(inst->getMaster(), fill.usable)
                          : (grows ? 1.0f : 0.0f);
  // Refused in a GCell more congested than the mean between the instance and
  // its loads, clamped to kMinCeiling and kMaxCeiling, or than kMinCeiling
  // without loads.
  float ceiling = kMinCeiling;
  std::optional<odb::Rect> span;
  for (odb::dbITerm* iterm : inst->getITerms()) {
    odb::dbNet* net = iterm->getNet();
    if (net == nullptr || !iterm->isOutputSignal()) {
      continue;
    }
    const odb::Rect bbox = net->getTermBBox();
    if (span) {
      span->merge(bbox);
    } else {
      span = bbox;
    }
  }
  if (span) {
    if (const std::optional<float> mean = meanCongestion(*span)) {
      ceiling = std::clamp(*mean, kMinCeiling, kMaxCeiling);
      if (tally) {
        record([&mean, ceiling](Stats& s) {
          s.upsize_mean_ceilings++;
          s.upsize_mean_ceiling_sum += ceiling;
          if (*mean < kMinCeiling) {
            s.upsize_floored++;
          } else if (*mean > kMaxCeiling) {
            s.upsize_capped++;
          }
        });
      }
    }
  }
  const bool congested = home->congestion > ceiling;
  const bool fits = density + growth <= kMaxDensity;
  if (!tally) {
    return !congested && fits;
  }
  record([congested, fits](Stats& s) {
    if (congested) {
      s.upsize_declined_congestion++;
    } else if (!fits) {
      s.upsize_declined_room++;
    } else {
      s.upsized++;
    }
  });
  odb::dbBlock* block = resizer_->block();
  debugPrint(logger_,
             RSZ,
             "pnr_aware",
             2,
             "upsize {} {} -> {} at ({:.2f}, {:.2f}), congestion {:.2f}, "
             "density {:.2f} + {:.2f}: {}",
             inst->getName(),
             inst->getMaster()->getName(),
             master->getName(),
             block->dbuToMicrons(at.x()),
             block->dbuToMicrons(at.y()),
             home->congestion,
             density,
             growth,
             congested ? "declined, congested"
                       : (fits ? "accepted" : "declined, no room"));
  return !congested && fits;
}

}  // namespace rsz

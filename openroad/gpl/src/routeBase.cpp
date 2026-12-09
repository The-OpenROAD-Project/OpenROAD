// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include "routeBase.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <ranges>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gpl/Replace.h"
#include "grt/GlobalRouter.h"
#include "grt/Rudy.h"
#include "nesterovBase.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "utl/Logger.h"

using odb::dbBlock;
using utl::GPL;

namespace gpl {

namespace {

// Largest ratio a cell of the given current and physical area may grow by in
// one step: cap on its current area, and cap times its physical area in all.
double cellMaxRatio(const double area, const double physical, const float cap)
{
  double max_ratio = std::max(1.0, static_cast<double>(cap));
  if (physical > 0.0) {
    max_ratio = std::min(max_ratio, static_cast<double>(cap) * physical / area);
  }
  return std::max(1.0, max_ratio);
}

// A cell of one hot tile while the tile's area is split across its cells.
struct TileCell
{
  size_t c;
  double area;
  double carried;
  double max_ratio;
  double max_add;
  double add;
  bool capped;
};

// Water-fill budget over the uncapped cells that carry demand, growing each
// to level * carried, up to its cap. Returns the budget left once every such
// cell is capped.
double fillByDemand(std::vector<TileCell>& tc, double budget)
{
  std::vector<size_t> active;
  for (size_t i = 0; i < tc.size(); ++i) {
    if (tc[i].carried > 0.0 && !tc[i].capped) {
      active.push_back(i);
    }
  }
  std::ranges::sort(active, [&](const size_t a, const size_t b) {
    const double la = tc[a].area / tc[a].carried;
    const double lb = tc[b].area / tc[b].carried;
    if (la != lb) {
      return la < lb;
    }
    return tc[a].c < tc[b].c;
  });
  std::vector<size_t> next_active;
  while (!active.empty() && budget > 0.0) {
    double area_sum = 0.0;
    double demand_sum = 0.0;
    double level = 0.0;
    for (size_t i = 0; i < active.size(); ++i) {
      const TileCell& cell = tc[active[i]];
      area_sum += cell.area;
      demand_sum += cell.carried;
      level = (budget + area_sum) / demand_sum;
      if (i + 1 == active.size()) {
        break;
      }
      const TileCell& next = tc[active[i + 1]];
      if (next.area / next.carried >= level) {
        break;
      }
    }
    next_active.clear();
    bool any_capped = false;
    for (const size_t idx : active) {
      TileCell& cell = tc[idx];
      const double grown = (level * cell.carried) - cell.area;
      if (grown >= cell.max_add) {
        cell.add = cell.max_add;
        cell.capped = true;
        budget -= cell.max_add;
        any_capped = true;
      } else {
        next_active.push_back(idx);
      }
    }
    if (!any_capped) {
      for (const size_t idx : active) {
        TileCell& cell = tc[idx];
        cell.add
            = std::clamp((level * cell.carried) - cell.area, 0.0, cell.max_add);
      }
      return 0.0;
    }
    active.swap(next_active);
  }
  return budget;
}

// Split budget over the uncapped cells in proportion to their area, up to
// each one's cap.
void splitByArea(std::vector<TileCell>& tc, double budget)
{
  std::vector<size_t> active;
  for (size_t i = 0; i < tc.size(); ++i) {
    if (!tc[i].capped && tc[i].max_add - tc[i].add > 0.0) {
      active.push_back(i);
    }
  }
  std::vector<size_t> next_active;
  while (!active.empty() && budget > 0.0) {
    double area_sum = 0.0;
    for (const size_t idx : active) {
      area_sum += tc[idx].area;
    }
    if (area_sum <= 0.0) {
      break;
    }
    const double delta_ratio = budget / area_sum;
    next_active.clear();
    bool any_capped = false;
    for (const size_t idx : active) {
      TileCell& cell = tc[idx];
      const double rem_cap = cell.max_add - cell.add;
      if (delta_ratio * cell.area >= rem_cap) {
        cell.add = cell.max_add;
        cell.capped = true;
        budget -= rem_cap;
        any_capped = true;
      } else {
        next_active.push_back(idx);
      }
    }
    if (!any_capped) {
      for (const size_t idx : active) {
        TileCell& cell = tc[idx];
        cell.add = std::clamp(
            cell.add + (delta_ratio * cell.area), 0.0, cell.max_add);
      }
      return;
    }
    active.swap(next_active);
  }
}

// Split a hot tile's area wanted across its cells tc: by the demand their
// pins carry when any of them carries some, the rest (what capped cells
// cannot take) by area. max_add is the cells' total headroom.
void splitTileArea(const double wanted,
                   const double max_add,
                   const double carried,
                   std::vector<TileCell>& tc)
{
  if (wanted <= 0.0) {
    return;
  }
  if (wanted >= max_add) {
    for (TileCell& cell : tc) {
      cell.add = cell.max_add;
      cell.capped = true;
    }
    return;
  }
  const double demand_budget = carried > 0.0 ? wanted : 0.0;
  double area_budget = wanted - demand_budget;
  if (demand_budget > 0.0) {
    area_budget += std::max(0.0, fillByDemand(tc, demand_budget));
  }
  if (area_budget > 0.0) {
    splitByArea(tc, area_budget);
  }
}

}  // namespace

Tile::Tile() = default;

Tile::Tile(int x, int y, int lx, int ly, int ux, int uy, int layers)
{
  x_ = x;
  y_ = y;
  lx_ = lx;
  ly_ = ly;
  ux_ = ux;
  uy_ = uy;
}

int64_t Tile::area() const
{
  return static_cast<int64_t>(ux_ - lx_) * static_cast<int64_t>(uy_ - ly_);
}

float Tile::inflationRatio() const
{
  return inflationRatio_;
}

float Tile::inflatedRatio() const
{
  return inflatedRatio_;
}

void Tile::setInflationRatio(float ratio)
{
  inflationRatio_ = ratio;
}

void Tile::setInflatedRatio(float ratio)
{
  inflatedRatio_ = ratio;
}

void TileGrid::setLogger(utl::Logger* log)
{
  log_ = log;
}

void TileGrid::setTileCnt(int tileCntX, int tileCntY)
{
  tileCntX_ = tileCntX;
  tileCntY_ = tileCntY;
}

void TileGrid::setTileCntX(int tileCntX)
{
  tileCntX_ = tileCntX;
}

void TileGrid::setTileCntY(int tileCntY)
{
  tileCntY_ = tileCntY;
}

void TileGrid::setTileSize(int tileSizeX, int tileSizeY)
{
  tileSizeX_ = tileSizeX;
  tileSizeY_ = tileSizeY;
}

void TileGrid::setTileSizeX(int tileSizeX)
{
  tileSizeX_ = tileSizeX;
}

void TileGrid::setTileSizeY(int tileSizeY)
{
  tileSizeY_ = tileSizeY;
}

void TileGrid::setNumRoutingLayers(int num)
{
  numRoutingLayers_ = num;
}

void TileGrid::setLx(int lx)
{
  lx_ = lx;
}

void TileGrid::setLy(int ly)
{
  ly_ = ly;
}

void TileGrid::initTiles(bool use_rudy)
{
  debugPrint(log_,
             GPL,
             "rudy",
             1,
             "{:9} ( {:4} {:4} ) ( {:4} {:4} ) DBU",
             "TileBBox:",
             lx_,
             ly_,
             tileSizeX_,
             tileSizeY_);
  debugPrint(
      log_, GPL, "rudy", 1, "{:9} {:6} {:4}", "TileCnt:", tileCntX_, tileCntY_);
  if (!use_rudy) {
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Number of routing layers: {}",
               numRoutingLayers_);
  }

  // 2D tile grid structure init
  int x = lx_, y = ly_;
  int idxX = 0, idxY = 0;
  tileStor_.resize(static_cast<uint64_t>(tileCntX_)
                   * static_cast<uint64_t>(tileCntY_));
  tiles_.clear();
  tiles_.reserve(tileStor_.size());
  for (auto& tile : tileStor_) {
    tile = Tile(
        idxX, idxY, x, y, x + tileSizeX_, y + tileSizeY_, numRoutingLayers_);

    x += tileSizeX_;
    idxX += 1;
    if (x >= ux()) {
      y += tileSizeY_;
      x = lx_;

      idxY++;
      idxX = 0;
    }

    tiles_.push_back(&tile);
  }
  debugPrint(log_, GPL, "rudy", 1, "NumTiles: {}", tiles_.size());
}

int TileGrid::lx() const
{
  return lx_;
}

int TileGrid::ly() const
{
  return ly_;
}

// this is points
int TileGrid::ux() const
{
  return lx_ + tileCntX_ * tileSizeX_;
}
int TileGrid::uy() const
{
  return ly_ + tileCntY_ * tileSizeY_;
}

int TileGrid::tileCntX() const
{
  return tileCntX_;
}

int TileGrid::tileCntY() const
{
  return tileCntY_;
}

int TileGrid::tileSizeX() const
{
  return tileSizeX_;
}

int TileGrid::tileSizeY() const
{
  return tileSizeY_;
}

int TileGrid::numRoutingLayers() const
{
  return numRoutingLayers_;
}

const std::vector<Tile*>& TileGrid::tiles() const
{
  return tiles_;
}

/////////////////////////////////////////////
// RouteBaseVars

RouteBaseVars::RouteBaseVars(const PlaceOptions& options)
    : useRudy(options.routabilityUseRudy),
      targetRC(options.routabilityTargetRcMetric),
      inflationRatioCoef(options.routabilityInflationRatioCoef),
      maxInflationRatio(options.routabilityMaxInflationRatio),
      maxDensity(options.routabilityMaxDensity),
      ignoreEdgeRatio(0.8),
      minCongestionForInflation(options.routabilityMinCongestionForInflation),
      maxInflationTotal(options.routabilityMaxInflationTotal),
      rcK1(options.routabilityRcK1),
      rcK2(options.routabilityRcK2),
      rcK3(options.routabilityRcK3),
      rcK4(options.routabilityRcK4)
{
}

/////////////////////////////////////////////
// RouteBase

RouteBase::RouteBase(RouteBaseVars rbVars,
                     odb::dbDatabase* db,
                     grt::GlobalRouter* grouter,
                     std::shared_ptr<NesterovBaseCommon> nbc,
                     std::vector<std::shared_ptr<NesterovBase>> nbVec,
                     utl::Logger* log)
    : rbVars_(rbVars)
{
  db_ = db;
  grouter_ = grouter;
  nbc_ = std::move(nbc);
  log_ = log;
  nbVec_ = std::move(nbVec);
  inflatedAreaDelta_.resize(nbVec_.size(), 0);
  accumulatedInflatedAreaDelta_.resize(nbVec_.size(), 0);
  init();
}

RouteBase::~RouteBase() = default;

void RouteBase::resetRoutabilityResources()
{
  for (auto& area : inflatedAreaDelta_) {
    area = 0;
  }
}

void RouteBase::init()
{
  // tg_ init
  std::unique_ptr<TileGrid> tg(new TileGrid());
  tg_ = std::move(tg);

  tg_->setLogger(log_);

  original_region_movable_area_.resize(nbVec_.size(), 0);
  original_movable_area_ = 0;
  for (size_t i = 0; i < nbVec_.size(); ++i) {
    original_region_movable_area_[i] = nbVec_[i]->getNesterovInstsArea();
    original_movable_area_ += original_region_movable_area_[i];
  }
}

void RouteBase::getGrtResult()
{
  // update gCells' location to DB for GR
  nbc_->updateDbGCells();

  // these two options must be on
  grouter_->setAllowCongestion(true);
  grouter_->setCongestionIterations(0);

  // this option must be off
  grouter_->setCriticalNetsPercentage(0);

  grouter_->globalRoute();

  updateGrtRoute();
}

void RouteBase::loadGrt()
{
  grouter_->setAllowCongestion(true);
  grouter_->setCongestionIterations(0);
  grouter_->setCriticalNetsPercentage(0);
  grouter_->globalRoute();
}

std::vector<int64_t> RouteBase::inflatedAreaDelta() const
{
  return inflatedAreaDelta_;
}

int64_t RouteBase::getTotalInflation() const
{
  int64_t totalInflation = 0;
  for (auto inflation : accumulatedInflatedAreaDelta_) {
    totalInflation += inflation;
  }
  return totalInflation;
}

static float getUsageCapacityRatio(Tile* tile,
                                   odb::dbTechLayer* layer,
                                   odb::dbGCellGrid* gGrid,
                                   grt::GlobalRouter* grouter,
                                   float ignoreEdgeRatio)
{
  uint8_t blockH = 0, blockV = 0;
  grouter->getBlockage(layer, tile->x(), tile->y(), blockH, blockV);

  bool isHorizontal
      = (layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL);

  // from the dbGCellGrid discussion in PR,
  // 'usage' contains (blockage + wire consumption).
  // where blockage is unavailable wires due to obstruction.
  //
  // 'capacity' contains (total capacity)
  // (i.e., total number of wires in the current tile)
  //
  // RePlAce/RC metric need 'blockage' because
  // if blockage ratio is larger than certain ratio,
  // need to skip.
  uint8_t curCap = gGrid->getCapacity(layer, tile->x(), tile->y());
  uint8_t curUse = gGrid->getUsage(layer, tile->x(), tile->y());
  uint8_t blockage = (isHorizontal) ? blockH : blockV;

  // escape tile ratio cals when capacity = 0
  if (curCap == 0) {
    return std::numeric_limits<float>::lowest();
  }

  // ignore if blockage is too huge in current tile
  float blockageRatio = static_cast<float>(blockage) / curCap;
  if (blockageRatio >= ignoreEdgeRatio) {
    return std::numeric_limits<float>::lowest();
  }

  // return usage (used routing track + blockage) / total capacity
  return static_cast<float>(curUse) / curCap;
}

// Tile congestion, as demand over the capacity that is actually available
// there.
//
// Capacity lost to obstructions, blockages and layer adjustments de-rates the
// tile multiplicatively rather than being added to the demand. Added in, it
// behaves as a floor the placer cannot get below: a tile over a macro stays
// congested no matter where the cells go, so the metric never reaches its
// target and the loop always ends by exhausting its retry budget. De-rated, a
// tile with no demand is not congested however blocked it is, and the same
// demand in a tile that has lost half its tracks reads as twice the pressure.
static float getTileCongestion(const grt::Rudy::Tile& tile)
{
  const float available = 1.0f - tile.getBlockage();
  if (available <= 0.0f) {
    // Nothing left to route on. Not a finite congestion value; callers filter
    // these tiles out because no placement change can help them.
    return std::numeric_limits<float>::infinity();
  }
  return (tile.getDemand() / 100.0f) / available;
}

Tile* RouteBase::getTile(int x, int y) const
{
  const int idxX
      = std::min((x - tg_->lx()) / tg_->tileSizeX(), tg_->tileCntX() - 1);
  const int idxY
      = std::min((y - tg_->ly()) / tg_->tileSizeY(), tg_->tileCntY() - 1);
  if (idxX < 0 || idxY < 0) {
    return nullptr;
  }
  const size_t index = (static_cast<size_t>(idxY) * tg_->tileCntX()) + idxX;
  if (index >= tg_->tiles().size()) {
    return nullptr;
  }
  return tg_->tiles()[index];
}

// Inflation reaches a cell only when the cell's center lands in an inflated
// tile, so a congested tile with no cell in it drives the congestion metric
// while being immune to the only actuator the loop has. On a floorplan where
// much of the core sits under macros, most of the worst tiles are like that
// and the loop spends its whole retry budget chasing them.
void RouteBase::markTilesWithMovableArea()
{
  for (auto& tile : tg_->tiles()) {
    tile->setActionable(false);
  }

  for (const auto& nb : nbVec_) {
    for (const auto& gCellHandle : nb->getGCells()) {
      if (!gCellHandle->isStdInstance()) {
        continue;
      }
      Tile* tile = getTile(gCellHandle->dCx(), gCellHandle->dCy());
      if (tile != nullptr) {
        tile->setActionable(true);
      }
    }
  }
}

// Set the tile's inflation ratio from its congestion 'ratio', if the tile is
// congested enough.
void RouteBase::updateTileInflationRatio(Tile* tile, float ratio) const
{
  if (rbVars_.minCongestionForInflation > 0.0f
      && ratio >= rbVars_.minCongestionForInflation) {
    float inflationRatio = std::pow(ratio / rbVars_.minCongestionForInflation,
                                    rbVars_.inflationRatioCoef);
    inflationRatio = std::fmin(inflationRatio, rbVars_.maxInflationRatio);
    tile->setInflationRatio(inflationRatio);
  }
}

void RouteBase::calculateRudyTiles()
{
  nbc_->updateDbGCells();
  grt::Rudy* rudy = grouter_->getRudy();
  rudy->calculateRudy();
  tg_->setNumRoutingLayers(0);

  // update grid tile info
  tg_->setLx(0);
  tg_->setLy(0);
  tg_->setTileSize(rudy->getTileSize(), rudy->getTileSize());
  int x_grids, y_grids;
  grouter_->getGridSize(x_grids, y_grids);
  tg_->setTileCnt(x_grids, y_grids);
  tg_->initTiles(rbVars_.useRudy);

  markTilesWithMovableArea();

  for (auto& tile : tg_->tiles()) {
    const grt::Rudy::Tile& rudy_tile = rudy->getTile(tile->x(), tile->y());
    // Most of the tile's capacity is already gone, so how the cells are placed
    // barely changes what can be routed here.
    if (rudy_tile.getBlockage() >= rbVars_.ignoreEdgeRatio) {
      tile->setActionable(false);
    }
    if (!tile->isActionable()) {
      continue;
    }
    updateTileInflationRatio(tile, getTileCongestion(rudy_tile));
  }

  debugInflationRatioStats();
  debugInflatedTiles();
}

int64_t RouteBase::inflateCell(GCell* cell,
                               float ratio,
                               std::optional<int64_t> area_limit)
{
  const int old_width = cell->dx();
  const int old_height = cell->dy();
  const int64_t old_area = static_cast<int64_t>(old_width) * old_height;
  int width;
  int height;
  if (area_limit) {
    if (old_area <= 0 || *area_limit <= 0 || !std::isfinite(ratio)
        || ratio <= 1.0f) {
      return 0;
    }
    const double bounded_ratio = std::min<double>(
        ratio, 1.0 + static_cast<double>(*area_limit) / old_area);
    const double scale = std::sqrt(bounded_ratio);
    // Late inflation must fit the hard allowance paid for by whole fillers.
    width = 2 * static_cast<int>(old_width * scale / 2);
    height = 2 * static_cast<int>(old_height * scale / 2);
    const int64_t delta = static_cast<int64_t>(width) * height - old_area;
    if (width < old_width || height < old_height || delta <= 0
        || delta > *area_limit) {
      return 0;
    }
  } else {
    // Preserve ordinary routability's float arithmetic and rounding exactly.
    width = static_cast<int>(std::round(old_width * std::sqrt(ratio)));
    height = static_cast<int>(std::round(old_height * std::sqrt(ratio)));
  }
  cell->setSize(width, height, GCell::GCellChange::kRoutability);
  return static_cast<int64_t>(cell->dx()) * cell->dy() - old_area;
}

int64_t RouteBase::inflateNewCells()
{
  std::unordered_set<odb::dbInst*> new_instances;
  for (const auto& nb : nbVec_) {
    new_instances.insert(nb->getNewInstances().begin(),
                         nb->getNewInstances().end());
  }
  if (new_instances.empty() || db_->getChip()->getBlock()->getNets().empty()) {
    return 0;
  }

  calculateRudyTiles();
  int64_t total_added = 0;
  // Ordinary routability is already finished. Its historical charges stay
  // untouched; only this extension uses the current surviving geometry.
  int64_t live_inflation = 0;
  for (const auto& nb : nbVec_) {
    live_inflation += nb->getInflationArea();
  }
  int64_t remaining_budget = std::max<int64_t>(
      0,
      static_cast<int64_t>(static_cast<double>(original_movable_area_)
                           * rbVars_.maxInflationTotal)
          - live_inflation);
  for (size_t i = 0; i < nbVec_.size(); ++i) {
    const auto& nb = nbVec_[i];
    // The cached areas still describe the design before timing repair.
    int64_t standard_cell_area = 0;
    for (const auto& cell : nb->getGCells()) {
      if (cell->isStdInstance()) {
        standard_cell_area += static_cast<int64_t>(cell->dx()) * cell->dy();
      }
    }
    const int64_t available_area
        = nb->getWhiteSpaceArea() - nb->getPb()->macroInstsArea();
    int64_t available = std::max<int64_t>(
        0,
        static_cast<int64_t>(static_cast<double>(rbVars_.maxDensity)
                             * available_area)
            - standard_cell_area - nb->getTotalFillerArea());
    available = std::min(available, remaining_budget);
    const int64_t filler_area = nb->getFillerCellArea();
    const int64_t removable_area = filler_area * nb->getFillerCnt();
    // Never buy virtual area by increasing the repaired design's density.
    available = std::min(available, removable_area);
    int64_t added = 0;
    for (const auto& handle : nb->getGCells()) {
      const GCell* cell = handle;
      if (!cell->isStdInstance() || cell->insts().size() != 1
          || !new_instances.contains(cell->insts().front()->dbInst())
          || cell->changeType() == GCell::GCellChange::kRoutability) {
        continue;
      }
      const Tile* tile = getTile(cell->dCx(), cell->dCy());
      if (tile == nullptr || !tile->isActionable()
          || !std::isfinite(tile->inflationRatio())
          || tile->inflationRatio() <= 1.0f || available == 0) {
        continue;
      }
      const int64_t delta
          = inflateCell(nbc_->getGCellByIndex(handle.getStorageIndex()),
                        tile->inflationRatio(),
                        available);
      available -= delta;
      added += delta;
    }
    if (added > 0) {
      // Rounding up pays for all added area; at most one filler cell of
      // extra whitespace is created. No change to the resizer's cell sizes.
      const int64_t fillers = (added + filler_area - 1) / filler_area;
      nb->cutFillerCells(fillers * filler_area);
    }
    remaining_budget -= added;
    total_added += added;
    debugPrint(log_,
               GPL,
               "timing",
               1,
               "Timing-driven: new-cell congestion inflation: {:.3f} um^2{}.",
               db_->getChip()->getBlock()->dbuAreaToMicrons(added),
               nb->getGroup()
                   ? " in group " + std::string(nb->getGroup()->getName())
                   : "");
  }
  return total_added;
}

// Report mean/median/stddev and a 10-bucket histogram of the tiles'
// inflation ratios.
void RouteBase::debugInflationRatioStats() const
{
  if (!log_->debugCheck(GPL, "rudy", 1)) {
    return;
  }

  std::vector<float> inflation_ratios;
  inflation_ratios.reserve(tg_->tiles().size());
  for (auto& tile : tg_->tiles()) {
    inflation_ratios.push_back(tile->inflationRatio());
  }

  if (inflation_ratios.empty()) {
    return;
  }

  std::ranges::sort(inflation_ratios);
  float sum = 0.0f;
  for (float val : inflation_ratios) {
    sum += val;
  }
  float mean = sum / inflation_ratios.size();
  float median = inflation_ratios[inflation_ratios.size() / 2];
  float variance = 0.0f;
  for (float val : inflation_ratios) {
    variance += (val - mean) * (val - mean);
  }
  float stddev = std::sqrt(variance / inflation_ratios.size());
  log_->report(
      "RUDY Inflation ratio statistics - Mean: {:.4f}, Median: {:.4f}, Std "
      "Dev: "
      "{:.4f}",
      mean,
      median,
      stddev);

  // Histogram (10 buckets)
  float min_val = inflation_ratios.front();
  float max_val = inflation_ratios.back();

  if (max_val - min_val < 1e-6) {
    log_->report(
        "RUDY Inflation ratio statistics - All tiles have inflation ratio: "
        "{:.4f}",
        min_val);
    return;
  }

  const int num_buckets = 10;
  float step = (max_val - min_val) / num_buckets;
  std::vector<int> bucket_counts(num_buckets, 0);

  for (float val : inflation_ratios) {
    int bucket = static_cast<int>((val - min_val) / step);
    if (bucket >= num_buckets) {
      bucket = num_buckets - 1;
    }
    bucket_counts[bucket]++;
  }

  log_->report("RUDY Inflation ratio distribution:");
  for (int i = 0; i < num_buckets; i++) {
    float range_start = min_val + i * step;
    float range_end = min_val + (i + 1) * step;
    float percentage = static_cast<float>(bucket_counts[i])
                       / inflation_ratios.size() * 100.0f;
    log_->report("[{:.2f}, {:.2f}): {} ({:.2f}%)",
                 range_start,
                 range_end,
                 bucket_counts[i],
                 percentage);
  }
}

// Dump the coordinates and inflation ratio of every inflated tile.
void RouteBase::debugInflatedTiles() const
{
  if (!log_->debugCheck(GPL, "updateInflationRatio", 1)) {
    return;
  }

  auto log = [this](auto... param) {
    log_->debug(GPL, "updateInflationRatio", param...);
  };
  for (auto& tile : tg_->tiles()) {
    if (tile->inflationRatio() > 1.0) {
      log("xy: {} {}", tile->x(), tile->y());
      log("minxy: {} {}", tile->lx(), tile->ly());
      log("maxxy: {} {}", tile->ux(), tile->uy());
      log("calcInflationRatio: {}", tile->inflationRatio());
    }
  }
}

// fill
//
// TileGrids'
// lx_ ly_
// tileCntX_ tileCntY_
// tileSizeX_ tileSizeY_
//
void RouteBase::updateGrtRoute()
{
  odb::dbGCellGrid* gGrid = db_->getChip()->getBlock()->getGCellGrid();
  std::vector<int> gridX, gridY;
  gGrid->getGridX(gridX);
  gGrid->getGridY(gridY);

  // retrieve routing Layer Count from odb
  odb::dbTech* tech = db_->getTech();
  int numLayers = tech->getRoutingLayerCount();
  tg_->setNumRoutingLayers(numLayers);

  // update grid tile info
  tg_->setLx(gridX[0]);
  tg_->setLy(gridY[0]);
  tg_->setTileSize(gridX[1] - gridX[0], gridY[1] - gridY[0]);
  tg_->setTileCnt(gridX.size(), gridY.size());
  tg_->initTiles(rbVars_.useRudy);

  markTilesWithMovableArea();

  int min_routing_layer, max_routing_layer;
  grouter_->getMinMaxLayer(min_routing_layer, max_routing_layer);
  for (int i = 1; i <= numLayers; i++) {
    odb::dbTechLayer* layer = tech->findRoutingLayer(i);
    bool isHorizontalLayer
        = (layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL);

    for (auto& tile : tg_->tiles()) {
      if (!tile->isActionable()) {
        continue;
      }
      float ratio;
      if (i >= min_routing_layer && i <= max_routing_layer) {
        // Check left and down tile
        // and set the minimum usage/cap vals for
        // TileGrid setup.

        // first extract current tiles' usage
        ratio = getUsageCapacityRatio(
            tile, layer, gGrid, grouter_, rbVars_.ignoreEdgeRatio);

        // if horizontal layer (i.e., vertical edges)
        // should consider LEFT tile's RIGHT edge == current 'tile's LEFT edge
        // (current 'ratio' points to RIGHT edges usage)
        if (isHorizontalLayer && tile->x() >= 1) {
          Tile* leftTile
              = tg_->tiles()[tile->y() * tg_->tileCntX() + tile->x() - 1];
          float leftRatio = getUsageCapacityRatio(
              leftTile, layer, gGrid, grouter_, rbVars_.ignoreEdgeRatio);
          ratio = std::fmax(leftRatio, ratio);
        }

        // if vertical layer (i.e., horizontal edges)
        // should consider DOWN tile's UP edge == current 'tile's DOWN edge
        // (current 'ratio' points to UP edges usage)
        if (!isHorizontalLayer && tile->y() >= 1) {
          Tile* downTile
              = tg_->tiles()[(tile->y() - 1) * tg_->tileCntX() + tile->x()];
          float downRatio = getUsageCapacityRatio(
              downTile, layer, gGrid, grouter_, rbVars_.ignoreEdgeRatio);
          ratio = std::fmax(downRatio, ratio);
        }

        ratio = std::fmax(ratio, 0.0f);
      } else {
        ratio = 0.0;
      }
      updateTileInflationRatio(tile, ratio);
    }
  }

  debugInflatedTiles();
}

void RouteBase::setInflatedRatios()
{
  for (auto& tile : tg_->tiles()) {
    if (tile->inflationRatio() > 1) {
      tile->setInflatedRatio(tile->inflationRatio());
    } else {
      tile->setInflatedRatio(1.0);
    }
  }
}

int64_t RouteBase::inflateInDescent(const float step_fraction,
                                    const float overflow)
{
  resetRoutabilityResources();
  ++step_count_;
  float rc = 0.0f;
  if (rbVars_.useRudy) {
    calculateRudyTiles();
    updateRudyAverage(true);
    rc = getRudyAverage();
  } else {
    getGrtResult();
    rc = getGrtRC();
  }
  log_->info(GPL,
             41,
             "Routability step {} at overflow {:.3f}: weighted congestion "
             "{:.4f} (target {:.4f}), {} of {} actionable tiles overflowed.",
             step_count_,
             overflow,
             rc,
             rbVars_.targetRC,
             overflowed_tiles_count_,
             actionable_tiles_count_);
  if (rc < rbVars_.targetRC || original_movable_area_ <= 0) {
    return 0;
  }

  setInflatedRatios();
  const double step_ration
      = static_cast<double>(step_fraction) * original_movable_area_;
  std::vector<double> region_wanted;
  inflation_exhausted_
      = attributeAndBudgetInflation(step_ration, region_wanted);

  dbBlock* block = db_->getChip()->getBlock();
  int64_t total_added = 0;
  for (size_t i = 0; i < nbVec_.size(); ++i) {
    const auto& nb = nbVec_[i];
    int64_t added = 0;
    bool any_resized = false;
    for (const auto& handle : nb->getGCells()) {
      if (!handle->isStdInstance()) {
        continue;
      }
      const size_t index = handle.getStorageIndex();
      if (cellInflatedRatio_[index] <= 1.0f) {
        continue;
      }
      const int64_t delta = inflateCell(nbc_->getGCellByIndex(index),
                                        cellInflatedRatio_[index]);
      added += delta;
      if (delta != 0) {
        any_resized = true;
      }
    }
    // Over every cell, including those at their cap that this step skipped.
    double largest_growth = 1.0;
    for (const auto& handle : nb->getGCells()) {
      if (!handle->isStdInstance()) {
        continue;
      }
      const double area = static_cast<double>(handle->dx())
                          * static_cast<double>(handle->dy());
      const double physical = area - handle->getInflationArea();
      if (physical > 0.0) {
        largest_growth = std::max(largest_growth, area / physical);
      }
    }
    inflatedAreaDelta_[i] = added;
    accumulatedInflatedAreaDelta_[i] += added;
    if (added > 0) {
      nb->cutFillerCells(added);
    }
    if (any_resized) {
      nb->updateAreas();
      nb->updateDensitySize();
      nb->checkConsistency();
    }
    total_added += added;
    log_->info(GPL,
               42,
               "Inflation {:+.3f} um^2 ({:+.2f}% of original movable, {:.2f}% "
               "asked for), {:.2f}% of the {:.2f}% budget spent; largest cell "
               "{:.2f}x its size; target density {:.4f}{}.",
               block->dbuAreaToMicrons(added),
               100.0 * added / original_movable_area_,
               100.0 * region_wanted[i] / original_movable_area_,
               100.0 * getTotalInflation() / original_movable_area_,
               100.0 * rbVars_.maxInflationTotal,
               largest_growth,
               nb->getTargetDensity(),
               nb->getGroup()
                   ? " in group " + std::string(nb->getGroup()->getName())
                   : "");
  }
  return total_added;
}

// Budget the hot tiles' wanted inflation against the step ration, the
// remaining budget, and each region's headroom first, then split each hot
// tile's share across the cells centered in it by the RUDY demand their pins
// put there, under per-cell caps.
//
// Budgeting before the split matters: on saturated tiles whose ratio equals
// maxInflationRatio, capping first would fill every cell to the cap, and a
// uniform trim afterwards would erase the per-pin differences. Trimming each
// tile's budget first keeps the split while the final cell sizes still obey
// the caps.
bool RouteBase::attributeAndBudgetInflation(const double step_ration,
                                            std::vector<double>& region_wanted)
{
  const int cnt_x = tg_->tileCntX();
  const size_t cell_cnt = nbc_->getGCellStor().size();
  const size_t num_regions = nbVec_.size();
  cellInflatedRatio_.assign(cell_cnt, 1.0f);
  region_wanted.assign(num_regions, 0.0);
  if (original_movable_area_ <= 0) {
    return false;
  }

  std::vector<int> cell_tile(cell_cnt, -1);
  std::vector<std::vector<HotCell>> region_hot_cells
      = collectHotCells(cell_tile);
  const bool any_hot = std::ranges::any_of(
      region_hot_cells, [](const auto& hot) { return !hot.empty(); });

  // Rudy's grid mirrors the tile grid one to one on the RUDY path only.
  const grt::Rudy* rudy = rbVars_.useRudy ? grouter_->getRudy() : nullptr;
  const bool rudy_grid_matches
      = rudy != nullptr
        && rudy->getGridSize() == std::make_pair(cnt_x, tg_->tileCntY());
  std::vector<double> carried(cell_cnt, 0.0);
  if (rudy_grid_matches && any_hot) {
    carried = pinDemand(cell_tile, *rudy);
  }
  const std::vector<std::vector<TileGroup>> region_groups
      = groupByTile(region_hot_cells);
  double total_wanted = 0.0;
  for (size_t r = 0; r < num_regions; ++r) {
    for (const TileGroup& grp : region_groups[r]) {
      region_wanted[r] += grp.wanted;
    }
    total_wanted += region_wanted[r];
  }

  const double budget
      = static_cast<double>(original_movable_area_) * rbVars_.maxInflationTotal;
  const double spent = static_cast<double>(getTotalInflation());
  const double allowed
      = std::min(std::max(0.0, std::min(step_ration, total_wanted)),
                 std::max(0.0, budget - spent));
  double total_alloc = 0.0;
  double remaining_headroom = 0.0;
  const std::vector<double> region_scale
      = regionScales(allowed, region_wanted, total_alloc, remaining_headroom);
  if (total_wanted > 0.0 && total_alloc < total_wanted) {
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Routability inflation trimmed to {:.2f}% of what this "
               "iteration asked for; {:.2f}% of the {:.2f}% budget still "
               "unspent.",
               100.0 * total_alloc / total_wanted,
               100.0 * std::max(0.0, budget - spent - total_alloc)
                   / original_movable_area_,
               100.0 * rbVars_.maxInflationTotal);
  }
  const double budget_eps = std::max(1.0, 1e-6 * budget);
  const bool exhausted = (spent + total_alloc >= budget - budget_eps)
                         || remaining_headroom <= 1.0;

  int hot_cells = 0;
  int grown_cells = 0;
  int capped_cells = 0;
  std::vector<TileCell> tc;
  for (size_t r = 0; r < num_regions; ++r) {
    for (const TileGroup& grp : region_groups[r]) {
      tc.clear();
      double group_carried = 0.0;
      for (size_t i = grp.first; i < grp.last; ++i) {
        const HotCell& hc = region_hot_cells[r][i];
        group_carried += carried[hc.c];
        tc.push_back(TileCell{.c = hc.c,
                              .area = hc.area,
                              .carried = carried[hc.c],
                              .max_ratio = hc.max_ratio,
                              .max_add = hc.max_add,
                              .add = 0.0,
                              .capped = (hc.max_add <= 0.0)});
      }
      splitTileArea(
          region_scale[r] * grp.wanted, grp.max_add, group_carried, tc);
      for (const TileCell& cell : tc) {
        const double ratio
            = std::clamp(1.0 + (cell.add / cell.area), 1.0, cell.max_ratio);
        float stored = static_cast<float>(ratio);
        if (static_cast<double>(stored) > cell.max_ratio) {
          stored = std::nextafter(stored, 1.0f);
        }
        cellInflatedRatio_[cell.c] = stored;
        hot_cells++;
        if (cell.add > 0.0) {
          grown_cells++;
        }
        if (cell.capped) {
          capped_cells++;
        }
      }
    }
  }

  if (rudy_grid_matches) {
    reportAttribution(
        *rudy, cell_tile, carried, hot_cells, grown_cells, capped_cells);
  }
  return exhausted;
}

void RouteBase::reportAttribution(const grt::Rudy& rudy,
                                  const std::vector<int>& cell_tile,
                                  const std::vector<double>& carried,
                                  const int hot_cells,
                                  const int grown_cells,
                                  const int capped_cells) const
{
  const auto& tiles = tg_->tiles();
  const int cnt_x = tg_->tileCntX();
  std::vector<double> tile_carried(tiles.size(), 0.0);
  std::vector<char> tile_hot(tiles.size(), 0);
  for (size_t c = 0; c < cell_tile.size(); ++c) {
    if (cell_tile[c] >= 0) {
      tile_carried[cell_tile[c]] += carried[c];
      tile_hot[cell_tile[c]] = 1;
    }
  }
  double hot_demand = 0.0;
  double pinned_demand = 0.0;
  for (const Tile* tile : tiles) {
    const int t = (tile->y() * cnt_x) + tile->x();
    if (tile_hot[t]) {
      hot_demand += rudy.getTile(tile->x(), tile->y()).getDemand();
      pinned_demand += tile_carried[t];
    }
  }
  log_->report(
      "Routability attribution: {:.1f}% of the hot tiles' demand is on pins "
      "in the tile; {} of {} cells in hot tiles grow ({} hit cap).",
      hot_demand > 0.0 ? 100.0 * pinned_demand / hot_demand : 0.0,
      grown_cells,
      hot_cells,
      capped_cells);
}

// The standard cells of the unconverged regions centered in a tile with an
// inflated ratio above 1, per region; cell_tile maps each such cell to its
// tile.
std::vector<std::vector<RouteBase::HotCell>> RouteBase::collectHotCells(
    std::vector<int>& cell_tile) const
{
  const int cnt_x = tg_->tileCntX();
  const auto& cells = nbc_->getGCellStor();
  std::vector<std::vector<HotCell>> region_hot_cells(nbVec_.size());
  for (size_t r = 0; r < nbVec_.size(); ++r) {
    if (nbVec_[r]->isConverged()) {
      continue;
    }
    for (const auto& handle : nbVec_[r]->getGCells()) {
      if (!handle->isStdInstance()) {
        continue;
      }
      const double area = static_cast<double>(handle->dx())
                          * static_cast<double>(handle->dy());
      if (area <= 0.0) {
        continue;
      }
      const Tile* tile = getTile(handle->dCx(), handle->dCy());
      if (tile == nullptr || tile->inflatedRatio() <= 1.0f) {
        continue;
      }
      const int t = (tile->y() * cnt_x) + tile->x();
      const size_t c = handle.getStorageIndex();
      const double physical
          = area - static_cast<double>(cells[c].getInflationArea());
      const double max_ratio
          = cellMaxRatio(area, physical, rbVars_.maxInflationRatio);
      cell_tile[c] = t;
      region_hot_cells[r].push_back(
          HotCell{.tile = t,
                  .c = c,
                  .area = area,
                  .physical = physical,
                  .max_ratio = max_ratio,
                  .max_add = area * (max_ratio - 1.0)});
    }
  }
  return region_hot_cells;
}

// Group each region's hot cells by tile (sorting them) and compute each
// (region, tile)'s wanted area, bounded by its cells' headroom.
std::vector<std::vector<RouteBase::TileGroup>> RouteBase::groupByTile(
    std::vector<std::vector<HotCell>>& region_hot_cells) const
{
  const auto& tiles = tg_->tiles();
  std::vector<std::vector<TileGroup>> region_groups(region_hot_cells.size());
  for (size_t r = 0; r < region_hot_cells.size(); ++r) {
    auto& rhc = region_hot_cells[r];
    std::ranges::sort(rhc, [](const HotCell& a, const HotCell& b) {
      return a.tile != b.tile ? a.tile < b.tile : a.c < b.c;
    });
    for (size_t first = 0; first < rhc.size();) {
      const int t = rhc[first].tile;
      size_t last = first + 1;
      while (last < rhc.size() && rhc[last].tile == t) {
        ++last;
      }
      double rt_area = 0.0;
      double rt_max_add = 0.0;
      for (size_t i = first; i < last; ++i) {
        rt_area += rhc[i].area;
        rt_max_add += rhc[i].max_add;
      }
      const double ratio_excess
          = static_cast<double>(tiles[t]->inflatedRatio()) - 1.0;
      region_groups[r].push_back(
          TileGroup{.tile = t,
                    .first = first,
                    .last = last,
                    .wanted = std::min(rt_area * ratio_excess, rt_max_add),
                    .max_add = rt_max_add});
      first = last;
    }
  }
  return region_groups;
}

// The RUDY demand each hot cell's pins carry in its tile: each net's demand
// in a hot tile is split evenly over its pins there. Walks only the hot tiles
// a net has pins in rather than every tile in its bounding box, which is
// O(grid) on die-spanning clock and reset nets.
std::vector<double> RouteBase::pinDemand(const std::vector<int>& cell_tile,
                                         const grt::Rudy& rudy) const
{
  const auto& tiles = tg_->tiles();
  std::vector<double> carried(cell_tile.size(), 0.0);
  const float wire_width = static_cast<float>(rudy.getWireWidth());
  // (hot tile, cell) of each of a net's pins in a hot tile, by tile.
  std::vector<std::pair<int, size_t>> pins;
  for (const GNet* gNet : nbc_->getGNets()) {
    pins.clear();
    for (const GPin* pin : gNet->getGPins()) {
      const GCell* cell = pin->getGCell();
      if (cell == nullptr || !cell->isStdInstance()) {
        continue;
      }
      const size_t c = nbc_->getGCellIndex(cell);
      if (cell_tile[c] >= 0) {
        pins.emplace_back(cell_tile[c], c);
      }
    }
    if (pins.empty()) {
      continue;
    }
    std::ranges::sort(pins);
    for (const Net* net : gNet->getPbNets()) {
      odb::dbNet* db_net = net->getDbNet();
      if (db_net->getSigType().isSupply()) {
        continue;
      }
      const odb::Rect net_rect = db_net->getTermBBox();
      if (net_rect.isInverted()) {
        continue;
      }
      const int64_t net_area = net_rect.area();
      if (net_area == 0) {
        continue;
      }
      const float hpwl = static_cast<float>(static_cast<int64_t>(net_rect.dx())
                                            + net_rect.dy());
      const float net_congestion
          = (hpwl * wire_width) / static_cast<float>(net_area);
      for (size_t first = 0; first < pins.size();) {
        const int t = pins[first].first;
        size_t last = first + 1;
        while (last < pins.size() && pins[last].first == t) {
          ++last;
        }
        const odb::Rect tile_box
            = rudy.getTile(tiles[t]->x(), tiles[t]->y()).getRect();
        const int64_t tile_box_area = tile_box.area();
        if (tile_box_area > 0 && net_rect.overlaps(tile_box)) {
          const int64_t intersect_area = net_rect.intersect(tile_box).area();
          if (intersect_area > 0) {
            const float tile_net_box_ratio
                = static_cast<float>(intersect_area)
                  / static_cast<float>(tile_box_area);
            const float demand = net_congestion * tile_net_box_ratio * 100.0f;
            const double per_pin = static_cast<double>(demand)
                                   / static_cast<double>(last - first);
            for (size_t i = first; i < last; ++i) {
              carried[pins[i].second] += per_pin;
            }
          }
        }
        first = last;
      }
    }
  }
  return carried;
}

// Share allowed across the regions in proportion to the area each wants, no
// region beyond its headroom (its fillers plus its room under maxDensity);
// what a capped region cannot take goes to the others. Returns each region's
// scale on its wanted area, with the area allocated in all and the headroom
// the uncapped regions have left.
std::vector<double> RouteBase::regionScales(
    const double allowed,
    const std::vector<double>& region_wanted,
    double& total_alloc,
    double& remaining_headroom) const
{
  const size_t num_regions = nbVec_.size();
  std::vector<double> region_scale(num_regions, 0.0);
  std::vector<double> region_alloc(num_regions, 0.0);
  std::vector<double> region_headroom(num_regions, 0.0);
  std::vector<bool> region_active(num_regions, false);
  std::vector<bool> region_capped(num_regions, false);
  for (size_t r = 0; r < num_regions; ++r) {
    const auto& nb = nbVec_[r];
    if (!nb->isConverged()) {
      region_headroom[r] = static_cast<double>(nb->getTotalFillerArea())
                           + std::max(0.0,
                                      static_cast<double>(rbVars_.maxDensity)
                                              * nb->getWhiteSpaceArea()
                                          - nb->getMovableArea());
    }
    if (region_headroom[r] <= 0.0) {
      region_capped[r] = true;
    } else if (region_wanted[r] > 0.0) {
      region_active[r] = true;
    }
  }
  double rem_allowed = allowed;
  while (rem_allowed > 0.0) {
    double active_wanted = 0.0;
    for (size_t r = 0; r < num_regions; ++r) {
      if (region_active[r]) {
        active_wanted += region_wanted[r];
      }
    }
    if (active_wanted <= 0.0) {
      break;
    }
    const double s = std::min(1.0, rem_allowed / active_wanted);
    bool any_capped = false;
    for (size_t r = 0; r < num_regions; ++r) {
      if (!region_active[r]) {
        continue;
      }
      if (s * region_wanted[r] >= region_headroom[r]) {
        region_scale[r] = region_headroom[r] / region_wanted[r];
        region_alloc[r] = region_headroom[r];
        region_active[r] = false;
        region_capped[r] = true;
        rem_allowed -= region_headroom[r];
        any_capped = true;
      }
    }
    if (!any_capped) {
      for (size_t r = 0; r < num_regions; ++r) {
        if (region_active[r]) {
          region_scale[r] = s;
          region_alloc[r] = s * region_wanted[r];
        }
      }
      break;
    }
  }
  remaining_headroom = 0.0;
  for (size_t r = 0; r < num_regions; ++r) {
    if (!region_capped[r]) {
      remaining_headroom += std::max(0.0, region_headroom[r] - region_alloc[r]);
    }
  }
  total_alloc = 0.0;
  for (const double a : region_alloc) {
    total_alloc += a;
  }
  return region_scale;
}

void RouteBase::updateRudyAverage(bool verbose)
{
  grt::Rudy* rudy = grouter_->getRudy();
  total_route_overflow_ = 0.0;
  overflowed_tiles_count_ = 0;
  std::vector<double> edge_cong_array;

  for (auto& tile : tg_->tiles()) {
    // Tiles the placer cannot act on are congested for reasons no placement
    // change can undo. Scoring them puts a floor under the metric that the
    // loop then chases until it runs out of retries.
    if (!tile->isActionable()) {
      continue;
    }
    const float ratio = getTileCongestion(rudy->getTile(tile->x(), tile->y()));
    // Escape the case when blockage ratio is too huge or non-finite
    if (std::isfinite(ratio) && ratio >= 0.0f) {
      total_route_overflow_ += std::fmax(0.0, -1 + ratio);
      edge_cong_array.push_back(ratio);

      if (ratio > 1.0) {
        overflowed_tiles_count_++;
      }
    }
  }
  actionable_tiles_count_ = edge_cong_array.size();

  if (verbose) {
    debugPrint(
        log_,
        GPL,
        "routability",
        1,
        "Tiles the placer can act on: {} of {} ({:.2f}%)",
        actionable_tiles_count_,
        tg_->tiles().size(),
        (static_cast<double>(actionable_tiles_count_) / tg_->tiles().size())
            * 100);
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Total routing overflow: {:.4f}",
               total_route_overflow_);
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Number of overflowed tiles: {} ({:.2f}%)",
               overflowed_tiles_count_,
               actionable_tiles_count_ > 0
                   ? (static_cast<double>(overflowed_tiles_count_)
                      / actionable_tiles_count_)
                         * 100
                   : 0.0);
  }

  int arraySize = edge_cong_array.size();
  if (arraySize == 0) {
    // Nothing the placer can act on, so there is no congestion to report.
    final_average_rc_ = 0.0;
    return;
  }
  std::ranges::sort(edge_cong_array, std::greater<double>());

  double avg005RC = 0;
  double avg010RC = 0;
  double avg020RC = 0;
  double avg050RC = 0;

  for (int i = 0; i < arraySize; ++i) {
    if (i < 0.005 * arraySize) {
      avg005RC += edge_cong_array[i];
    }
    if (i < 0.01 * arraySize) {
      avg010RC += edge_cong_array[i];
    }
    if (i < 0.02 * arraySize) {
      avg020RC += edge_cong_array[i];
    }
    if (i < 0.05 * arraySize) {
      avg050RC += edge_cong_array[i];
    }
  }

  avg005RC /= ceil(0.005 * arraySize);
  avg010RC /= ceil(0.010 * arraySize);
  avg020RC /= ceil(0.020 * arraySize);
  avg050RC /= ceil(0.050 * arraySize);
  final_average_rc_
      = (rbVars_.rcK1 * avg005RC + rbVars_.rcK2 * avg010RC
         + rbVars_.rcK3 * avg020RC + rbVars_.rcK4 * avg050RC)
        / (rbVars_.rcK1 + rbVars_.rcK2 + rbVars_.rcK3 + rbVars_.rcK4);

  if (verbose) {
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Average top 0.5% routing congestion: {:.4f}",
               avg005RC);
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Average top 1.0% routing congestion: {:.4f}",
               avg010RC);
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Average top 2.0% routing congestion: {:.4f}",
               avg020RC);
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Average top 5.0% routing congestion: {:.4f}",
               avg050RC);
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Routability iteration weighted routing congestion: {:.4f}",
               final_average_rc_);
  }
}

// extract RC values
float RouteBase::getGrtRC()
{
  double totalRouteOverflowH2 = 0;
  double totalRouteOverflowV2 = 0;
  int overflowTileCnt2 = 0;

  std::vector<double> horEdgeCongArray;
  std::vector<double> verEdgeCongArray;

  // Tile counts, as opposed to the per-layer edge counts above: a tile is
  // overflowed if any of its layers is. These feed the pass header, which
  // reads the same on either congestion backend.
  overflowed_tiles_count_ = 0;
  actionable_tiles_count_ = 0;

  odb::dbGCellGrid* gGrid = db_->getChip()->getBlock()->getGCellGrid();
  for (auto& tile : tg_->tiles()) {
    if (!tile->isActionable()) {
      continue;
    }
    ++actionable_tiles_count_;
    bool tile_overflowed = false;
    int min_routing_layer, max_routing_layer;
    grouter_->getMinMaxLayer(min_routing_layer, max_routing_layer);
    for (int i = 1; i <= tg_->numRoutingLayers(); i++) {
      odb::dbTechLayer* layer = db_->getTech()->findRoutingLayer(i);
      bool isHorizontalLayer
          = (layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL);

      // extract the ratio in the same way as inflation ratio cals
      float ratio = getUsageCapacityRatio(
          tile, layer, gGrid, grouter_, rbVars_.ignoreEdgeRatio);
      if (i < min_routing_layer || i > max_routing_layer) {
        ratio = 0.0;
      }
      // escape the case when blockageRatio is too huge
      if (ratio >= 0.0f) {
        if (isHorizontalLayer) {
          totalRouteOverflowH2 += std::fmax(0.0, -1 + ratio);
          horEdgeCongArray.push_back(ratio);
        } else {
          totalRouteOverflowV2 += std::fmax(0.0, -1 + ratio);
          verEdgeCongArray.push_back(ratio);
        }

        if (ratio > 1.0) {
          overflowTileCnt2++;
          tile_overflowed = true;
        }
      }
    }
    if (tile_overflowed) {
      ++overflowed_tiles_count_;
    }
  }

  total_route_overflow_ = totalRouteOverflowH2 + totalRouteOverflowV2;

  debugPrint(log_,
             GPL,
             "routability",
             1,
             "TotalRouteOverflowH2: {:.4f}",
             totalRouteOverflowH2);
  debugPrint(log_,
             GPL,
             "routability",
             1,
             "TotalRouteOverflowV2: {:.4f}",
             totalRouteOverflowV2);
  debugPrint(
      log_, GPL, "routability", 1, "OverflowTileCnt2: {}", overflowTileCnt2);

  int horArraySize = horEdgeCongArray.size();
  int verArraySize = verEdgeCongArray.size();

  std::ranges::sort(std::ranges::reverse_view(horEdgeCongArray));
  std::ranges::sort(std::ranges::reverse_view(verEdgeCongArray));

  double horAvg005RC = 0;
  double horAvg010RC = 0;
  double horAvg020RC = 0;
  double horAvg050RC = 0;
  for (int i = 0; i < horArraySize; ++i) {
    if (i < 0.005 * horArraySize) {
      horAvg005RC += horEdgeCongArray[i];
    }
    if (i < 0.01 * horArraySize) {
      horAvg010RC += horEdgeCongArray[i];
    }
    if (i < 0.02 * horArraySize) {
      horAvg020RC += horEdgeCongArray[i];
    }
    if (i < 0.05 * horArraySize) {
      horAvg050RC += horEdgeCongArray[i];
    }
  }

  horAvg005RC /= ceil(0.005 * horArraySize);
  horAvg010RC /= ceil(0.010 * horArraySize);
  horAvg020RC /= ceil(0.020 * horArraySize);
  horAvg050RC /= ceil(0.050 * horArraySize);

  double verAvg005RC = 0;
  double verAvg010RC = 0;
  double verAvg020RC = 0;
  double verAvg050RC = 0;
  for (int i = 0; i < verArraySize; ++i) {
    if (i < 0.005 * verArraySize) {
      verAvg005RC += verEdgeCongArray[i];
    }
    if (i < 0.01 * verArraySize) {
      verAvg010RC += verEdgeCongArray[i];
    }
    if (i < 0.02 * verArraySize) {
      verAvg020RC += verEdgeCongArray[i];
    }
    if (i < 0.05 * verArraySize) {
      verAvg050RC += verEdgeCongArray[i];
    }
  }
  verAvg005RC /= ceil(0.005 * verArraySize);
  verAvg010RC /= ceil(0.010 * verArraySize);
  verAvg020RC /= ceil(0.020 * verArraySize);
  verAvg050RC /= ceil(0.050 * verArraySize);

  auto debug = [this](const char* msg, auto value) {
    debugPrint(log_, GPL, "routability", 1, msg, value);
  };

  debug("0.5%RC: {:.4f}", std::fmax(horAvg005RC, verAvg005RC));
  debug("1.0%RC: {:.4f}", std::fmax(horAvg010RC, verAvg010RC));
  debug("2.0%RC: {:.4f}", std::fmax(horAvg020RC, verAvg020RC));
  debug("5.0%RC: {:.4f}", std::fmax(horAvg050RC, verAvg050RC));

  debug("0.5rcK: {:.2f}", rbVars_.rcK1);
  debug("1.0rcK: {:.2f}", rbVars_.rcK2);
  debug("2.0rcK: {:.2f}", rbVars_.rcK3);
  debug("5.0rcK: {:.2f}", rbVars_.rcK4);

  float finalRC = (rbVars_.rcK1 * std::fmax(horAvg005RC, verAvg005RC)
                   + rbVars_.rcK2 * std::fmax(horAvg010RC, verAvg010RC)
                   + rbVars_.rcK3 * std::fmax(horAvg020RC, verAvg020RC)
                   + rbVars_.rcK4 * std::fmax(horAvg050RC, verAvg050RC))
                  / (rbVars_.rcK1 + rbVars_.rcK2 + rbVars_.rcK3 + rbVars_.rcK4);

  final_average_rc_ = finalRC;
  debug("Final routing congestion: {}", finalRC);
  return finalRC;
}

void RouteBase::printGCellInflation() const
{
  std::vector<float> cell_inflation_ratios;
  for (auto& gCell : nbc_->getGCells()) {
    if (!gCell->isStdInstance() || gCell->insts().empty() || !gCell->insts()[0]
        || !gCell->insts()[0]->dbInst()) {
      continue;
    }
    auto master = gCell->insts()[0]->dbInst()->getMaster();
    if (!master) {
      continue;
    }
    int64_t orig_cell_area = static_cast<int64_t>(master->getWidth())
                             * static_cast<int64_t>(master->getHeight());

    int64_t cur_cell_area
        = static_cast<int64_t>(gCell->dx()) * static_cast<int64_t>(gCell->dy());
    if (orig_cell_area > 0) {
      float inflation_ratio
          = static_cast<float>(cur_cell_area) / orig_cell_area;
      cell_inflation_ratios.push_back(inflation_ratio);
    }
  }

  if (!cell_inflation_ratios.empty()) {
    std::ranges::sort(cell_inflation_ratios);
    float sum = 0.0f;
    for (float val : cell_inflation_ratios) {
      sum += val;
    }
    float mean = sum / cell_inflation_ratios.size();
    float median = cell_inflation_ratios[cell_inflation_ratios.size() / 2];
    float variance = 0.0f;
    for (float val : cell_inflation_ratios) {
      variance += (val - mean) * (val - mean);
    }
    float stddev = std::sqrt(variance / cell_inflation_ratios.size());
    log_->report(
        "Cell inflation ratio statistics - Mean: {:.4f}, Median: {:.4f}, Std "
        "Dev: {:.4f}",
        mean,
        median,
        stddev);

    // Histogram (10 buckets)
    float min_val = cell_inflation_ratios.front();
    float max_val = cell_inflation_ratios.back();

    if (max_val - min_val < 1e-6) {
      log_->report("All cells have inflation ratio: {:.4f}", min_val);
    } else {
      const int num_buckets = 10;
      float step = (max_val - min_val) / num_buckets;
      std::vector<int> bucket_counts(num_buckets, 0);

      for (float val : cell_inflation_ratios) {
        int bucket = static_cast<int>((val - min_val) / step);
        if (bucket >= num_buckets) {
          bucket = num_buckets - 1;
        }
        bucket_counts[bucket]++;
      }

      log_->report("Cell inflation ratio distribution:");
      for (int j = 0; j < num_buckets; j++) {
        float range_start = min_val + j * step;
        float range_end = min_val + (j + 1) * step;
        float percentage = static_cast<float>(bucket_counts[j])
                           / cell_inflation_ratios.size() * 100.0f;
        log_->report("[{:.2f}, {:.2f}): {} ({:.2f}%)",
                     range_start,
                     range_end,
                     bucket_counts[j],
                     percentage);
      }
    }
  }
}
}  // namespace gpl

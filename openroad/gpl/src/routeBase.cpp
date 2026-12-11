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
#include "utl/Logger.h"

using odb::dbBlock;
using std::pair;
using std::string;
using std::vector;

using utl::GPL;

namespace gpl {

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
      netWeightMax(options.routabilityNetWeightMax),
      congestedNetsPercentage(options.routabilityCongestedNetsPercentage),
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
  minRcTargetDensity_.resize(nbVec_.size(), 0);
  inflatedAreaDelta_.resize(nbVec_.size(), 0);
  accumulatedInflatedAreaDelta_.resize(nbVec_.size(), 0);
  minRcInflatedAreaDelta_.resize(nbVec_.size(), 0);
  init();
}

RouteBase::~RouteBase() = default;

void RouteBase::resetRoutabilityResources()
{
  for (auto& area : inflatedAreaDelta_) {
    area = 0;
  }
}

void RouteBase::revertToMinCongestion()
{
  // Before the first pass there is no minimum on record and the stored
  // target density is still zero, so reverting to it would zero the density.
  if (revert_count_ < 1) {
    return;
  }

  log_->info(GPL,
             55,
             "Reverting inflation and target density to the pass with the "
             "minimum observed routing congestion ({:.4f}), target density "
             "{:.4f}.",
             minRc_,
             minRcTargetDensity_.empty() ? 0.0f : minRcTargetDensity_[0]);

  // revert
  nbc_->revertGCellSizeToMinRc();
  for (int j = 0; j < nbVec_.size(); j++) {
    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Target density at minimum routing congestion: {:.4f}{}",
               minRcTargetDensity_[j],
               nbVec_[j]->getGroup()
                   ? " (" + std::string(nbVec_[j]->getGroup()->getName()) + ")"
                   : "");

    nbVec_[j]->setTargetDensity(minRcTargetDensity_[j]);
    nbVec_[j]->restoreRemovedFillers();
    // The cells are back at the minimum's sizes, and the overflow is a
    // fraction of their area: without this it would be measured against the
    // sizes the cells just left. The same bookkeeping routability() does
    // after inflating.
    nbVec_[j]->updateAreas();
    nbVec_[j]->setMovableArea(static_cast<int64_t>(
        nbVec_[j]->getWhiteSpaceArea() * nbVec_[j]->getTargetDensity()));
    nbVec_[j]->checkConsistency();
    nbVec_[j]->updateDensitySize();
    accumulatedInflatedAreaDelta_[j] = minRcInflatedAreaDelta_[j];
  }
  netWeights_ = minRcNetWeights_;
  applyNetWeights();
  resetRoutabilityResources();
}

void RouteBase::init()
{
  // tg_ init
  std::unique_ptr<TileGrid> tg(new TileGrid());
  tg_ = std::move(tg);

  tg_->setLogger(log_);
  nbc_->resizeMinRcCellSize();

  for (const auto& nb : nbVec_) {
    original_movable_area_ += nb->getNesterovInstsArea();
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

int RouteBase::getRevertCount() const
{
  return revert_count_;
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

// Raise the wirelength weight of the nets that put the most wire into the
// congested tiles.
//
// A tile's demand comes from every net whose terminal bounding box covers it,
// so it is mostly deposited by nets whose terminals are somewhere else
// entirely - on a large design the worst tiles are fed almost entirely by nets
// spanning tens of microns. Inflating the cells that happen to sit in such a
// tile does nothing about that demand, and inflation adds wirelength, which by
// the RUDY model adds demand everywhere.
//
// The demand a net deposits is proportional to its own length, and it only
// reaches tiles its bounding box covers. So the lever that works on this
// component is to pull the worst offenders shorter: their terminals come
// together, their boxes stop covering the region, and their share of the
// demand leaves it.
void RouteBase::weightCongestedNets()
{
  netWeights_.clear();

  // Only the RUDY path: the tile grid mirrors Rudy's one to one there, so a
  // tile index means the same thing on both sides. The GRT path measures the
  // usage of real routes, where a tile's demand is already attributed to the
  // nets that put it there.
  if (!rbVars_.useRudy || rbVars_.netWeightMax <= 1.0f
      || rbVars_.congestedNetsPercentage <= 0.0f) {
    applyNetWeights();
    return;
  }

  grt::Rudy* rudy = grouter_->getRudy();
  const auto [rudy_cnt_x, rudy_cnt_y] = rudy->getGridSize();
  if (rudy_cnt_x != tg_->tileCntX() || rudy_cnt_y != tg_->tileCntY()) {
    applyNetWeights();
    return;
  }

  // Rudy indexes its grid x-major, TileGrid y-major.
  std::vector<bool> congested(tg_->tiles().size(), false);
  for (const auto& tile : tg_->tiles()) {
    if (tile->inflationRatio() > 1.0f) {
      congested[(static_cast<size_t>(tile->x()) * rudy_cnt_y) + tile->y()]
          = true;
    }
  }

  auto net_demand = rudy->getNetDemandInTiles(congested);
  if (net_demand.empty()) {
    applyNetWeights();
    return;
  }

  std::ranges::sort(net_demand,
                    std::greater<>{},
                    [](const auto& entry) -> float { return entry.second; });

  const auto count = std::min(
      net_demand.size(),
      std::max(
          static_cast<size_t>(1),
          static_cast<size_t>(std::ceil(
              net_demand.size() * rbVars_.congestedNetsPercentage / 100.0))));
  const float worst = net_demand.front().second;
  const float cutoff = net_demand[count - 1].second;

  netWeights_.reserve(count);
  for (size_t i = 0; i < count; i++) {
    // weight(worst depositor) = netWeightMax, weight(cutoff) = 1
    const float weight = worst > cutoff
                             ? 1.0f
                                   + (rbVars_.netWeightMax - 1.0f)
                                         * (net_demand[i].second - cutoff)
                                         / (worst - cutoff)
                             : rbVars_.netWeightMax;
    netWeights_[net_demand[i].first] = weight;
  }

  const int weighted = applyNetWeights();
  log_->info(GPL,
             93,
             "Weighted {} of {} nets feeding congested tiles, up to {:.2f}x "
             "wirelength weight.",
             weighted,
             net_demand.size(),
             rbVars_.netWeightMax);
}

// Push netWeights_ onto the GNets, resetting everything absent from it. Walks
// the GNets and looks each one up, so no dbNet-to-GNet index is needed.
int RouteBase::applyNetWeights()
{
  int weighted = 0;
  for (GNet* gNet : nbc_->getGNets()) {
    float weight = 1.0f;
    for (const Net* net : gNet->getPbNets()) {
      auto it = netWeights_.find(net->getDbNet());
      if (it != netWeights_.end()) {
        weight = std::fmax(weight, it->second);
      }
    }
    gNet->setCustomWeight(weight);
    if (weight > 1.0f) {
      weighted++;
    }
  }
  nbc_->refreshWireLengthPreconditioners();
  nbc_->refreshDeviceNetWeights();
  return weighted;
}

// Trim the tiles' inflated ratios so the area this iteration would add fits
// its ration of the inflation budget.
//
// A budget has to be enforced before the fact: a single pass can want several
// times the whole allowance, so testing the accumulated total afterwards lets
// it straight through. The area a cell gains is proportional to (ratio - 1),
// so scaling that term scales the pass's delta by the same factor.
//
// And it is rationed across passes rather than spent at once. The loop's worth
// is its feedback - measure congestion, inflate, re-place, measure again, each
// pass re-targeting the area at where the congestion moved to. Spending the
// whole allowance on the first pass sizes the inflation from the single
// earliest and least informed reading.
bool RouteBase::scaleInflationToBudget()
{
  if (original_movable_area_ <= 0) {
    return false;
  }
  const double budget = original_movable_area_ * rbVars_.maxInflationTotal;
  const double spent = getTotalInflation();
  const double allowed = std::min(budget / kBudgetPasses, budget - spent);

  double wanted = 0;
  for (const auto& nb : nbVec_) {
    for (const auto& gCellHandle : nb->getGCells()) {
      if (!gCellHandle->isStdInstance()) {
        continue;
      }
      const Tile* tile = getTile(gCellHandle->dCx(), gCellHandle->dCy());
      if (tile == nullptr || tile->inflatedRatio() <= 1.0) {
        continue;
      }
      const double area = static_cast<double>(gCellHandle->dx())
                          * static_cast<double>(gCellHandle->dy());
      wanted += area * (tile->inflatedRatio() - 1.0);
    }
  }

  if (wanted <= 0 || wanted <= allowed) {
    // Fits in this pass's ration; the budget is spent only once the total is.
    return spent + wanted >= budget;
  }

  const double scale = std::max(0.0, allowed / wanted);
  for (auto& tile : tg_->tiles()) {
    if (tile->inflatedRatio() > 1.0) {
      tile->setInflatedRatio(1.0 + scale * (tile->inflatedRatio() - 1.0));
    }
  }
  debugPrint(log_,
             GPL,
             "routability",
             1,
             "Routability inflation trimmed to {:.2f}% of what this iteration "
             "asked for; {:.2f}% of the {:.2f}% budget still unspent.",
             100.0 * scale,
             100.0 * (budget - spent - allowed) / original_movable_area_,
             100.0 * rbVars_.maxInflationTotal);
  return spent + allowed >= budget;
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
        = nb->getWhiteSpaceArea() - nb->getPb()->largeInstsArea();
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

// first: is Routability Need
// second: reverting procedure init need
//          (e.g. calling NesterovPlace's init())
std::pair<bool, bool> RouteBase::routability(
    int routability_driven_revert_count)
{
  increaseCounter();

  // create Tile Grid
  std::unique_ptr<TileGrid> tg(new TileGrid());
  tg_ = std::move(tg);
  tg_->setLogger(log_);

  float curRc;
  if (rbVars_.useRudy) {
    calculateRudyTiles();
    updateRudyAverage(true);
    curRc = getRudyAverage();
  } else {
    getGrtResult();
    curRc = getGrtRC();
  }

  log_->info(GPL,
             40,
             "Routability pass {}: weighted congestion {:.4f} (target {:.4f}), "
             "{} of {} actionable tiles overflowed ({:.1f}%).",
             revert_count_,
             curRc,
             rbVars_.targetRC,
             overflowed_tiles_count_,
             actionable_tiles_count_,
             actionable_tiles_count_ > 0
                 ? (static_cast<double>(overflowed_tiles_count_)
                    / actionable_tiles_count_)
                       * 100
                 : 0.0);

  if (curRc < rbVars_.targetRC) {
    log_->info(GPL,
               50,
               "Weighted routing congestion is lower than target routing "
               "congestion({:.4f}), "
               "end routability optimization.",
               rbVars_.targetRC);
    resetRoutabilityResources();
    return std::make_pair(false, false);
  }

  // saving solutions when minRc happen.
  // Require a real improvement, not a rounding-level one. An absolute epsilon
  // on a metric of order 1 lets the loop keep buying a fourth decimal place
  // for the price of a full Nesterov re-run from the snapshot.
  if ((minRc_ - curRc) > minRc_ * kMinRcImprovement) {
    is_min_rc_ = true;
    log_->info(GPL,
               48,
               "Congestion improved on previous minimum ({:.4g}); updating "
               "minimum.",
               minRc_);
    minRc_ = curRc;
    min_RC_violated_cnt_ = 0;
    for (int i = 0; i < nbVec_.size(); i++) {
      minRcTargetDensity_[i] = nbVec_[i]->getTargetDensity();
      nbVec_[i]->clearRemovedFillers();
    }

    // save cell size info
    nbc_->updateMinRcCellSize();
    minRcInflatedAreaDelta_ = accumulatedInflatedAreaDelta_;
    minRcNetWeights_ = netWeights_;
  } else {
    is_min_rc_ = false;
    min_RC_violated_cnt_++;
    log_->info(GPL,
               49,
               "No improvement on minimum ({:.4f}); consecutive "
               "non-improvement count: {}.",
               minRc_,
               min_RC_violated_cnt_);
  }

  // set inflated ratio
  for (auto& tile : tg_->tiles()) {
    if (tile->inflationRatio() > 1) {
      tile->setInflatedRatio(tile->inflationRatio());
    } else {
      tile->setInflatedRatio(1.0);
    }
  }

  // Having to trim is the signal that the budget is spent: the accumulated
  // total lands a hair under the ceiling, so testing the total against it
  // would never fire and the loop would keep re-running Nesterov for passes
  // that add nothing.
  const bool budget_spent = scaleInflationToBudget();

  // inflate cells and remove fillers
  std::vector<double> prev_white_space_area(nbVec_.size());
  std::vector<double> prev_movable_area(nbVec_.size());
  std::vector<double> prev_total_filler_area(nbVec_.size());
  std::vector<double> prev_total_gcells_area(nbVec_.size());
  std::vector<double> prev_expected_gcells_area(nbVec_.size());
  dbBlock* block = db_->getChip()->getBlock();
  for (int nb_index = 0; nb_index < nbVec_.size(); nb_index++) {
    inflatedAreaDelta_[nb_index] = 0;
    // run bloating and get inflatedAreaDelta_
    for (auto& gCellHandle : nbVec_[nb_index]->getGCells()) {
      // only care about "standard cell"
      if (!gCellHandle->isStdInstance()) {
        continue;
      }
      if (!gCellHandle.isNesterovBaseCommon()) {
        log_->error(GPL,
                    159,
                    "Gcell {} from group {} is a Std instance, but is not "
                    "from NesterovBaseCommon. This shouldn't happen.",
                    gCellHandle->getName(),
                    nbVec_[nb_index]->getGroup()->getName());
      }
      auto gCell = nbc_->getGCellByIndex(gCellHandle.getStorageIndex());

      Tile* tile = getTile(gCell->dCx(), gCell->dCy());
      if (tile == nullptr) {
        continue;
      }

      // Don't care when inflRatio <= 1
      if (tile->inflatedRatio() <= 1.0) {
        continue;
      }

      // deltaArea is equal to area * deltaRatio
      // both of original and density size will be changed
      inflatedAreaDelta_[nb_index] += inflateCell(gCell, tile->inflatedRatio());
    }

    if (log_->debugCheck(GPL, "rudy", 1)) {
      printGCellInflation();
    }
    accumulatedInflatedAreaDelta_[nb_index] += inflatedAreaDelta_[nb_index];

    float inflated_area_delta_microns
        = block->dbuAreaToMicrons(inflatedAreaDelta_[nb_index]);
    float inflated_area_delta_percentage
        = (static_cast<float>(inflatedAreaDelta_[nb_index])
           / nbVec_[nb_index]->getNesterovInstsArea())
          * 100.0f;

    prev_white_space_area[nb_index] = nbVec_[nb_index]->getWhiteSpaceArea();
    prev_movable_area[nb_index] = nbVec_[nb_index]->getMovableArea();
    prev_total_filler_area[nb_index] = nbVec_[nb_index]->getTotalFillerArea();
    prev_total_gcells_area[nb_index] = nbVec_[nb_index]->getNesterovInstsArea()
                                       + nbVec_[nb_index]->getTotalFillerArea();
    prev_expected_gcells_area[nb_index]
        = inflatedAreaDelta_[nb_index] + prev_total_gcells_area[nb_index];

    nbVec_[nb_index]->cutFillerCells(inflatedAreaDelta_[nb_index]);

    log_->info(
        GPL,
        86,
        "Inflation {:+.3f} um^2 ({:+.2f}% of movable), {:.2f}% of the "
        "{:.2f}% budget spent; target density {:.4f}{}.",
        inflated_area_delta_microns,
        inflated_area_delta_percentage,
        original_movable_area_ > 0
            ? 100.0 * getTotalInflation() / original_movable_area_
            : 0.0,
        100.0 * rbVars_.maxInflationTotal,
        nbVec_[nb_index]->getTargetDensity(),
        nbVec_[nb_index]->getGroup()
            ? " in group " + string(nbVec_[nb_index]->getGroup()->getName())
            : "");

    // max density detection
    if (nbVec_[nb_index]->getTargetDensity() > rbVars_.maxDensity) {
      log_->info(
          GPL,
          53,
          "Target density {:.4f} exceeds the maximum allowed {:.4f}{}.",
          nbVec_[nb_index]->getTargetDensity(),
          rbVars_.maxDensity,
          nbVec_[nb_index]->getGroup()
              ? " in group " + string(nbVec_[nb_index]->getGroup()->getName())
              : "");

      revertToMinCongestion();
      return std::make_pair(false, true);
    }
  }

  if (routability_driven_revert_count >= max_routability_revert_) {
    log_->info(GPL,
               91,
               "Routability mode reached the maximum allowed reverts {}",
               routability_driven_revert_count);

    revertToMinCongestion();
    return std::make_pair(false, true);
  }
  // rc not improvement detection -- (not improved the RC values 3 times in a
  // row)
  if (min_RC_violated_cnt_ >= max_routability_no_improvement_) {
    log_->info(GPL,
               54,
               "No improvement in routing congestion for {} consecutive "
               "iterations (limit is {}).",
               min_RC_violated_cnt_,
               max_routability_no_improvement_);

    revertToMinCongestion();
    return std::make_pair(false, true);
  }

  // updateArea
  for (int i = 0; i < nbVec_.size(); i++) {
    nbVec_[i]->updateAreas();
    nbVec_[i]->checkConsistency();

    double new_total_gcells_area
        = nbVec_[i]->getNesterovInstsArea() + nbVec_[i]->getTotalFillerArea();
    double new_expected_gcells_area
        = inflatedAreaDelta_[i] + new_total_gcells_area;

    auto percentDiff = [](double old_value, double new_value) -> double {
      if (old_value == 0.0) {
        return 0.0;
      }
      return ((new_value - old_value) / old_value) * 100.0;
    };

    debugPrint(
        log_,
        GPL,
        "routability",
        1,
        "White space area:           {:10.3f} um^2 ({:+.2f}%)",
        block->dbuAreaToMicrons(nbVec_[i]->getWhiteSpaceArea()),
        percentDiff(prev_white_space_area[i], nbVec_[i]->getWhiteSpaceArea()));

    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Movable instances area:     {:10.3f} um^2 ({:+.2f}%)",
               block->dbuAreaToMicrons(nbVec_[i]->getMovableArea()),
               percentDiff(prev_movable_area[i], nbVec_[i]->getMovableArea()));

    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Total filler area:          {:10.3f} um^2 ({:+.2f}%)",
               block->dbuAreaToMicrons(nbVec_[i]->getTotalFillerArea()),
               percentDiff(prev_total_filler_area[i],
                           nbVec_[i]->getTotalFillerArea()));

    debugPrint(log_,
               GPL,
               "routability",
               1,
               "Total non-inflated area:    {:10.3f} um^2 ({:+.2f}%)",
               block->dbuAreaToMicrons(new_total_gcells_area),
               percentDiff(prev_total_gcells_area[i], new_total_gcells_area));

    debugPrint(
        log_,
        GPL,
        "routability",
        1,
        "Total inflated area:        {:10.3f} um^2 ({:+.2f}%)",
        block->dbuAreaToMicrons(new_expected_gcells_area),
        percentDiff(prev_expected_gcells_area[i], new_expected_gcells_area));

    debugPrint(log_,
               GPL,
               "routability",
               1,
               "New Target Density:         {:10.4f}",
               nbVec_[i]->getTargetDensity());

    // update densitySizes for all gCell
    nbVec_[i]->updateDensitySize();
  }

  weightCongestedNets();

  // reset
  resetRoutabilityResources();

  if (budget_spent) {
    log_->info(GPL,
               97,
               "Total routability inflation {:.2f}% of the movable area "
               "spent the {:.2f}% budget, ending routability.",
               100.0 * getTotalInflation() / original_movable_area_,
               100.0 * rbVars_.maxInflationTotal);
    // Like every other way out of the loop: keep the best congestion seen,
    // not whatever the last pass happened to leave behind. The passes are a
    // search, and the last one is only the last, so ending on it can hand
    // back both worse congestion and the extra inflation that bought it -
    // area that then has to be absorbed by the density target.
    revertToMinCongestion();
  }

  return std::make_pair(!budget_spent, true);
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

  debug("Final routing congestion: {}", finalRC);
  return finalRC;
}

void RouteBase::increaseCounter()
{
  revert_count_++;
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

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace odb {
class dbDatabase;
}  // namespace odb

namespace grt {
class GlobalRouter;
class Rudy;
}  // namespace grt

namespace utl {
class Logger;
}

namespace gpl {

class NesterovBaseCommon;
class NesterovBase;
class GCell;
class GNet;
class Die;
struct PlaceOptions;

// for GGrid
class Tile
{
 public:
  Tile();
  Tile(int x, int y, int lx, int ly, int ux, int uy, int layers);

  // getter funcs
  int x() const { return x_; }
  int y() const { return y_; }

  int lx() const { return lx_; }
  int ly() const { return ly_; }
  int ux() const { return ux_; }
  int uy() const { return uy_; }

  // only area is needed
  int64_t area() const;

  float inflationRatio() const;
  float inflatedRatio() const;

  // A tile the placer can act on. Inflation only ever reaches a cell whose
  // center lands in an inflated tile, so a tile holding no movable cell area
  // cannot be relieved by inflating anything, and neither can a tile whose
  // routing capacity the floorplan has already taken away. Tiles that are not
  // actionable are left out of the congestion metric and never receive an
  // inflation ratio.
  bool isActionable() const { return is_actionable_; }

  // setter funcs
  void setInflationRatio(float ratio);

  // accumulated Ratio as iteration goes on
  void setInflatedRatio(float ratio);

  void setActionable(bool actionable) { is_actionable_ = actionable; }

 private:
  // the followings will store
  // blockage / capacity / route-ability
  // idx : metalLayer

  int x_ = 0;
  int y_ = 0;

  int lx_ = 0;
  int ly_ = 0;
  int ux_ = 0;
  int uy_ = 0;

  // to bloat cells in tile
  float inflationRatio_ = 1.0;
  float inflatedRatio_ = 0;

  bool is_actionable_ = true;
};

class TileGrid
{
 public:
  void setLogger(utl::Logger* log);
  void setTileCnt(int tileCntX, int tileCntY);
  void setTileCntX(int tileCntX);
  void setTileCntY(int tileCntY);
  void setTileSize(int tileSizeX, int tileSizeY);
  void setTileSizeX(int tileSizeX);
  void setTileSizeY(int tileSizeY);
  void setNumRoutingLayers(int num);

  void setLx(int lx);
  void setLy(int ly);

  int lx() const;
  int ly() const;
  int ux() const;
  int uy() const;

  int tileCntX() const;
  int tileCntY() const;
  int tileSizeX() const;
  int tileSizeY() const;

  int numRoutingLayers() const;

  const std::vector<Tile*>& tiles() const;

  void initTiles(bool use_rudy);

 private:
  // for traversing layer info!
  utl::Logger* log_ = nullptr;

  std::vector<Tile> tileStor_;
  std::vector<Tile*> tiles_;

  int lx_ = 0;
  int ly_ = 0;
  int tileCntX_ = 0;
  int tileCntY_ = 0;
  int tileSizeX_ = 0;
  int tileSizeY_ = 0;
  int numRoutingLayers_ = 0;
};

struct RouteBaseVars
{
  RouteBaseVars(const PlaceOptions& options);

  const bool useRudy;
  const float targetRC;
  const float inflationRatioCoef;
  const float maxInflationRatio;
  const float maxDensity;
  const float ignoreEdgeRatio;
  const float minCongestionForInflation;
  const float maxInflationTotal;

  // targetRC metric coefficients.
  const float rcK1, rcK2, rcK3, rcK4;
};

// Mean congestion of the most congested 0.5%, 1%, 2% and 5% of a set of
// ratios. Each share is rounded up to a whole number of ratios; all are zero
// for an empty set.
struct TopCongestion
{
  double top_half_percent = 0;
  double top_one_percent = 0;
  double top_two_percent = 0;
  double top_five_percent = 0;
};
TopCongestion averageTopCongestion(std::vector<double> ratios);

class RouteBase
{
 public:
  RouteBase(RouteBaseVars rbVars,
            odb::dbDatabase* db,
            grt::GlobalRouter* grouter,
            std::shared_ptr<NesterovBaseCommon> nbc,
            std::vector<std::shared_ptr<NesterovBase>> nbVec,
            utl::Logger* log);
  ~RouteBase();

  // Functions using fastroute on grt are saved as backup.
  void updateGrtRoute();
  void getGrtResult();
  // TODO: understand why this function is breaking RUDY.
  // Allow for grt heatmap during gpl execution.
  void loadGrt();
  // Not const: fills the same overflow/tile counters updateRudyAverage() sets,
  // so the routability pass header reads the same on either congestion
  // backend.
  float getGrtRC();

  void calculateRudyTiles();
  void updateRudyAverage(bool verbose = true);

  // Refresh RUDY after retained timing repair and inflate only its surviving
  // new standard cells. Consumes whole filler cells to fund inflation without
  // raising density. Only call after routability refinement has completed: live
  // accounting here must not alter its historical budget.
  // The caller must subsequently update region areas and density sizes.
  int64_t inflateNewCells();

  float getRudyAverage() const { return final_average_rc_; }
  int getOverflowedTilesCount() const { return overflowed_tiles_count_; }
  int getTotalTilesCount() const { return tg_->tiles().size(); }
  double getTotalRudyOverflow() const { return total_route_overflow_; }

  // One step of the monotone schedule, run inside the Nesterov descent:
  // measure congestion (RUDY, or FastRoute when -routability_use_grt is set)
  // on the current placement and, unless it already meets the target, inflate
  // the standard cells in congested tiles by at most step_fraction of the
  // original movable area, paid for by fillers. On the RUDY path each tile's
  // area goes to its cells by the RUDY demand their pins put there; on the GRT
  // path it is split in proportion to cell area. Nothing is reverted and no
  // cell shrinks. Returns the area added; the caller refreshes the optimizer
  // state when it is not 0.
  int64_t inflateInDescent(float step_fraction, float overflow);
  // True once the budget or the density cap leaves no room to inflate.
  bool isInflationExhausted() const { return inflation_exhausted_; }
  const std::vector<int64_t>& originalRegionMovableArea() const
  {
    return original_region_movable_area_;
  }

  std::vector<int64_t> inflatedAreaDelta() const;
  int64_t getTotalInflation() const;
  int getStepCount() const { return step_count_; }
  bool usesGrt() const { return !rbVars_.useRudy; }

  void printGCellInflation() const;

 private:
  friend class TimingRepairIntegrationTest;

  RouteBaseVars rbVars_;
  odb::dbDatabase* db_ = nullptr;
  grt::GlobalRouter* grouter_ = nullptr;

  std::shared_ptr<NesterovBaseCommon> nbc_;
  std::vector<std::shared_ptr<NesterovBase>> nbVec_;
  utl::Logger* log_ = nullptr;

  std::unique_ptr<TileGrid> tg_;

  std::vector<int64_t> inflatedAreaDelta_;
  std::vector<int64_t> accumulatedInflatedAreaDelta_;

  int step_count_ = 0;
  float final_average_rc_ = 0.0;
  int overflowed_tiles_count_ = 0;
  int actionable_tiles_count_ = 0;
  double total_route_overflow_ = 0.0;

  // Movable area before any routability inflation, the base for the budget.
  int64_t original_movable_area_ = 0;
  std::vector<int64_t> original_region_movable_area_;
  bool inflation_exhausted_ = false;
  // This step's inflation ratio per GCell, indexed like the
  // NesterovBaseCommon GCell storage; 1 for cells that do not grow.
  std::vector<float> cellInflatedRatio_;

  // A standard cell centered in a tile that gets area this step.
  struct HotCell
  {
    int tile;
    size_t c;
    double area;
    double physical;
    double max_ratio;
    double max_add;
  };
  // A region's cells in one tile, [first, last) of its HotCells.
  struct TileGroup
  {
    int tile;
    size_t first;
    size_t last;
    // Area the tile's ratio asks for, capped by the cells' headroom.
    double wanted;
    // The cells' headroom under the caps.
    double max_add;
  };

  void init();
  void resetRoutabilityResources();

  // The tile holding the given point, or nullptr if it falls outside the grid.
  Tile* getTile(int x, int y) const;

  static int64_t inflateCell(GCell* cell,
                             float ratio,
                             std::optional<int64_t> area_limit = std::nullopt);

  // Flag the tiles that hold movable standard-cell area, and clear the flag on
  // every other tile. Call after the grid is built and before the congestion
  // metric is computed.
  void markTilesWithMovableArea();

  void updateTileInflationRatio(Tile* tile, float ratio) const;

  // Each tile's inflated ratio from its inflation ratio, 1 where it is not
  // above 1.
  void setInflatedRatios();

  // Budget the hot tiles' wanted inflation for a step against step_ration, the
  // remaining budget, and each region's headroom, then split each hot tile's
  // share across its cells into cellInflatedRatio_. region_wanted gets the area
  // each region asked for. True once the budget or the headroom is exhausted.
  bool attributeAndBudgetInflation(double step_ration,
                                   std::vector<double>& region_wanted);
  std::vector<std::vector<HotCell>> collectHotCells(
      std::vector<int>& cell_tile) const;
  std::vector<std::vector<TileGroup>> groupByTile(
      std::vector<std::vector<HotCell>>& region_hot_cells) const;
  std::vector<double> pinDemand(const std::vector<int>& cell_tile,
                                const grt::Rudy& rudy) const;
  std::vector<double> regionScales(double allowed,
                                   const std::vector<double>& region_wanted,
                                   double& total_alloc,
                                   double& remaining_headroom) const;
  // Log how much of the hot tiles' RUDY demand sits on pins in them, and how
  // many of their cells grew.
  void reportAttribution(const grt::Rudy& rudy,
                         const std::vector<int>& cell_tile,
                         const std::vector<double>& carried,
                         int hot_cells,
                         int grown_cells,
                         int capped_cells) const;

  // debug reports on the tiles' inflation ratios
  void debugInflationRatioStats() const;
  void debugInflatedTiles() const;
};

}  // namespace gpl

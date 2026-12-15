// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

#include <algorithm>
#include <cassert>
#include <optional>
#include <set>
#include <utility>

#include "odb/PtrSetMap.h"
// #define _CRTDBG_MAP_ALLOC

#pragma once

#include <vector>

#include "odb/db.h"
#include "odb/geom.h"

namespace grt {

class GlobalRouter;

class Rudy
{
 public:
  class Tile
  {
   public:
    odb::Rect getRect() const { return rect_; }
    void setRect(int lx, int ly, int ux, int uy);

    void addDemand(float demand);
    void setBlockage(float blockage);
    void clear();

    // Wire demand the nets deposit in this tile, as a percentage of the
    // tile's nominal routing capacity.
    float getDemand() const { return demand_; }
    // Fraction of the tile's nominal capacity taken away by obstructions,
    // blockages and layer adjustments. 1.0 means nothing is left to route on.
    // This depends only on the floorplan, not on where the cells are.
    float getBlockage() const { return blockage_; }
    // Demand and blockage added together, as a percentage. Reads as "how full
    // is this tile" for display purposes. Consumers that act on congestion
    // want the two terms separately: only the demand term responds to
    // placement.
    float getRudy() const { return demand_ + blockage_ * 100.0f; }

   private:
    odb::Rect rect_;
    float demand_ = 0;
    float blockage_ = 0;
  };

  explicit Rudy(odb::dbBlock* block, grt::GlobalRouter* grouter);

  /**
   * \pre we need to call this function after `setGridConfig` and
   * `setWireWidth`.
   * */
  void calculateRudy(std::optional<odb::PtrSet<odb::dbNet>*> selection
                     = std::nullopt);

  /**
   * Set the grid area and grid numbers.
   * Default value will be the die area of block and (40, 40), respectively.
   * */
  void setGridConfig(odb::Rect block, int tile_cnt_x, int tile_cnt_y);

  /**
   * Set the wire length for calculate Rudy.
   * If the layer which name is metal1 and it has getWidth value, then this
   * function will not applied, but it will apply that information.
   * */
  void setWireWidth(int wire_width) { wire_width_ = wire_width; }

  const Tile& getTile(int x, int y) const { return grid_.at(x).at(y); }
  std::pair<int, int> getGridSize() const;
  int getTileSize() const { return tile_size_; }

  /**
   * How much demand each signal net deposits into the selected tiles, using
   * the same deposit model as calculateRudy(). `selected` is indexed
   * x * tile_cnt_y + y; nets that deposit nothing are left out.
   *
   * A tile's demand comes from every net whose terminal bounding box covers
   * it, which is mostly nets with terminals somewhere else entirely. This is
   * the inverse relation: given the tiles that are congested, which nets put
   * the wire there.
   * */
  std::vector<std::pair<odb::dbNet*, float>> getNetDemandInTiles(
      const std::vector<bool>& selected) const;

  /**
   * The demand a net with terminal bounding box `net_rect` deposits in tile
   * (x, y), as calculateRudy() adds it; 0 if the net does not reach the
   * tile. O(1), unlike walking every tile the box covers.
   * */
  float getNetDemandInTile(odb::Rect net_rect, int x, int y) const;

 private:
  // A net's terminal bounding box as it deposits wire, and the demand it
  // puts in each unit of that box's area.
  struct Deposit
  {
    odb::Rect rect;
    float congestion;
  };

  // The single definition of the deposit model, split per net and per tile.
  // nullopt when the net has no wire to route.
  std::optional<Deposit> makeDeposit(odb::Rect net_rect) const;
  static float depositDemand(const Deposit& deposit, const odb::Rect& tile_box);

  /**
   * \pre This function should be called after `setGridConfig`
   * */
  void makeGrid();
  void getResourceReductions();
  Tile& getEditableTile(int x, int y) { return grid_.at(x).at(y); }
  void processNet(odb::dbNet* net);
  void processIntersectionSignalNet(odb::Rect net_rect);

  // Call `visit(x, y, demand)` for each tile the net's terminal bounding box
  // covers, with the demand the net deposits there. Both the accumulated grid
  // and the per-net query go through it.
  template <typename Visitor>
  void visitNetTiles(const odb::Rect net_bbox, Visitor&& visit) const
  {
    const std::optional<Deposit> deposit = makeDeposit(net_bbox);
    if (!deposit) {
      return;
    }
    const odb::Rect& net_rect = deposit->rect;

    // The last column/row also covers the die remainder, so an index past it
    // belongs to it, as in Grid::getPositionOnGrid.
    const int min_x_index
        = std::clamp((net_rect.xMin() - grid_block_.xMin()) / tile_size_,
                     0,
                     tile_cnt_x_ - 1);
    const int max_x_index = std::min(
        tile_cnt_x_ - 1, (net_rect.xMax() - grid_block_.xMin()) / tile_size_);
    const int min_y_index
        = std::clamp((net_rect.yMin() - grid_block_.yMin()) / tile_size_,
                     0,
                     tile_cnt_y_ - 1);
    const int max_y_index = std::min(
        tile_cnt_y_ - 1, (net_rect.yMax() - grid_block_.yMin()) / tile_size_);

    for (int x = min_x_index; x <= max_x_index; ++x) {
      for (int y = min_y_index; y <= max_y_index; ++y) {
        visit(x, y, depositDemand(*deposit, grid_[x][y].getRect()));
      }
    }
  }

  odb::dbBlock* block_;
  odb::Rect grid_block_;
  GlobalRouter* grouter_;
  int tile_cnt_x_ = 40;
  int tile_cnt_y_ = 40;
  int wire_width_ = 100;
  int tile_size_ = 0;
  std::vector<std::vector<Tile>> grid_;
};

}  // namespace grt

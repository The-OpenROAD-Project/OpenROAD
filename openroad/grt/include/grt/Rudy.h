// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

#include <algorithm>
#include <cassert>
#include <cstdint>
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

 private:
  struct NetDeposit
  {
    odb::Rect rect;
    int min_x = 0;
    int max_x = -1;
    int min_y = 0;
    int max_y = -1;
    float net_congestion = 0.0f;
  };

  /**
   * \pre This function should be called after `setGridConfig`
   * */
  void makeGrid();
  void getResourceReductions();
  Tile& getEditableTile(int x, int y) { return grid_.at(x).at(y); }

  NetDeposit makeNetDeposit(odb::Rect net_rect) const
  {
    NetDeposit dep;
    if (net_rect.isInverted() || tile_size_ <= 0 || grid_.empty()
        || grid_[0].empty()) {
      return dep;
    }
    const auto hpwl = static_cast<float>(net_rect.dx() + net_rect.dy());
    if (hpwl == 0) {
      // All terminals on one point: no wire to route.
      return dep;
    }
    // A line net is one wire_width_ wide wire. Grow it up/right so a line on
    // a tile boundary goes to the tile above or to the right. hpwl must be
    // taken before this, or the line's demand is inflated.
    net_rect.set_xhi(std::max(net_rect.xMax(), net_rect.xMin() + wire_width_));
    net_rect.set_yhi(std::max(net_rect.yMax(), net_rect.yMin() + wire_width_));
    // A line on the top/right die edge grows outside the grid; keep it inside.
    net_rect.moveDelta(std::min(0, grid_block_.xMax() - net_rect.xMax()),
                       std::min(0, grid_block_.yMax() - net_rect.yMax()));
    const auto net_area = net_rect.area();
    if (net_area == 0) {
      return dep;
    }
    const int nx = static_cast<int>(grid_.size());
    const int ny = static_cast<int>(grid_[0].size());
    dep.rect = net_rect;
    dep.net_congestion = (hpwl * wire_width_) / net_area;
    // The last column/row also covers the die remainder, so an index past it
    // belongs to it, as in Grid::getPositionOnGrid.
    dep.min_x = std::clamp(
        (net_rect.xMin() - grid_block_.xMin()) / tile_size_, 0, nx - 1);
    dep.max_x
        = std::min(nx - 1, (net_rect.xMax() - grid_block_.xMin()) / tile_size_);
    dep.min_y = std::clamp(
        (net_rect.yMin() - grid_block_.yMin()) / tile_size_, 0, ny - 1);
    dep.max_y
        = std::min(ny - 1, (net_rect.yMax() - grid_block_.yMin()) / tile_size_);
    if (dep.min_x > dep.max_x || dep.min_y > dep.max_y) {
      dep.max_x = -1;
    }
    return dep;
  }

  // Call `visit(x, y, demand)` for each tile in x-range [x_lo, x_hi] covered
  // by `dep`, with the demand the net deposits there. The single definition of
  // the deposit model; both calculateRudy() and getNetDemandInTiles() go
  // through it.
  template <typename Visitor>
  void visitNetTiles(const NetDeposit& dep,
                     int x_lo,
                     int x_hi,
                     Visitor&& visit) const
  {
    if (dep.max_x < x_lo || dep.min_x > x_hi) {
      return;
    }
    const int x0 = std::max(dep.min_x, x_lo);
    const int x1 = std::min(dep.max_x, x_hi);
    const float full_demand = dep.net_congestion * 100.0f;
    auto visitPartial = [&](int x, int y, const odb::Rect& tb, int ix, int tw) {
      const int iy = std::min(dep.rect.yMax(), tb.yMax())
                     - std::max(dep.rect.yMin(), tb.yMin());
      if (iy > 0) {
        const int th = tb.yMax() - tb.yMin();
        const float ratio = static_cast<float>(static_cast<int64_t>(ix) * iy)
                            / static_cast<float>(static_cast<int64_t>(tw) * th);
        visit(x, y, dep.net_congestion * ratio * 100);
      }
    };
    for (int x = x0; x <= x1; ++x) {
      const auto& col = grid_[x];
      const odb::Rect xr = col[0].getRect();
      const int ix = std::min(dep.rect.xMax(), xr.xMax())
                     - std::max(dep.rect.xMin(), xr.xMin());
      if (ix <= 0) {
        continue;
      }
      const int tw = xr.xMax() - xr.xMin();
      int y0 = dep.min_y;
      int y1 = dep.max_y;
      if (ix == tw) {
        const odb::Rect r0 = col[y0].getRect();
        if (dep.rect.yMin() > r0.yMin() || dep.rect.yMax() < r0.yMax()) {
          visitPartial(x, y0, r0, ix, tw);
          ++y0;
        }
        const int y_tail = y1;
        const odb::Rect r1 = y1 >= y0 ? col[y1].getRect() : odb::Rect();
        const bool tail_partial
            = y1 >= y0
              && (dep.rect.yMin() > r1.yMin() || dep.rect.yMax() < r1.yMax());
        if (tail_partial) {
          --y1;
        }
        for (int y = y0; y <= y1; ++y) {
          visit(x, y, full_demand);
        }
        if (tail_partial) {
          visitPartial(x, y_tail, r1, ix, tw);
        }
      } else {
        for (int y = y0; y <= y1; ++y) {
          visitPartial(x, y, col[y].getRect(), ix, tw);
        }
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

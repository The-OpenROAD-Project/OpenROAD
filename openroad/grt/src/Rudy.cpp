// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

#include "grt/Rudy.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <optional>
#include <set>
#include <utility>

#include "grt/GRoute.h"
#include "grt/GlobalRouter.h"
#include "odb/PtrSetMap.h"
#include "odb/dbShape.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace grt {

Rudy::Rudy(odb::dbBlock* block, grt::GlobalRouter* grouter)
    : block_(block), grouter_(grouter)
{
  grid_block_ = block_->getDieArea();
  if (grid_block_.area() == 0) {
    return;
  }

  grouter_->initForEstimate(block);

  // The wire width is the harmonic average pitch divided by the number of
  // routing layers.
  double pitch_terms = 0;
  const int min_routing_layer = grouter->getMinRoutingLayer();
  const int max_routing_layer = grouter->getMaxRoutingLayer();
  const auto tech = block_->getTech();
  for (int layer_idx = min_routing_layer; layer_idx <= max_routing_layer;
       ++layer_idx) {
    const auto layer = tech->findRoutingLayer(layer_idx);
    int pitch = layer->getPitch();
    if (pitch == 0) {
      pitch = layer->getWidth() + layer->getSpacing();
    }
    pitch_terms += 1.0 / pitch;
  }

  if (pitch_terms != 0) {
    wire_width_
        = (1 / pitch_terms) * 1.25;  // = harm. mean / num_routing_layers
  }

  int x_grids, y_grids;
  grouter_->getGridSize(x_grids, y_grids);
  tile_size_ = grouter_->getGridTileSize();
  setGridConfig(grid_block_, x_grids, y_grids);
  makeGrid();
}

void Rudy::setGridConfig(odb::Rect block, int tile_cnt_x, int tile_cnt_y)
{
  grid_block_ = block;
  tile_cnt_x_ = tile_cnt_x;
  tile_cnt_y_ = tile_cnt_y;
}

void Rudy::makeGrid()
{
  const int grid_lx = grid_block_.xMin();
  const int grid_ly = grid_block_.yMin();

  // The last column/row absorbs what is left of the die after whole tiles.
  const int x_extra = grid_block_.dx() - tile_cnt_x_ * tile_size_;
  const int y_extra = grid_block_.dy() - tile_cnt_y_ * tile_size_;

  grid_.resize(tile_cnt_x_);
  int cur_x = grid_lx;
  for (int x = 0; x < grid_.size(); x++) {
    grid_[x].resize(tile_cnt_y_);
    int cur_y = grid_ly;
    for (int y = 0; y < grid_[x].size(); y++) {
      Tile& grid = grid_[x][y];
      int x_ext = x == grid_.size() - 1 ? x_extra : 0;
      int y_ext = y == grid_[x].size() - 1 ? y_extra : 0;
      grid.setRect(
          cur_x, cur_y, cur_x + tile_size_ + x_ext, cur_y + tile_size_ + y_ext);
      cur_y += tile_size_;
    }
    cur_x += tile_size_;
  }
}

void Rudy::getResourceReductions()
{
  CapacityReductionData cap_usage_data;
  grouter_->getCapacityReductionData(cap_usage_data);
  for (int x = 0; x < grid_.size(); x++) {
    for (int y = 0; y < grid_[x].size(); y++) {
      Tile& tile = getEditableTile(x, y);
      const uint8_t tile_cap = cap_usage_data[x][y].capacity;
      const float tile_reduction = cap_usage_data[x][y].reduction;
      if (tile_cap == 0) {
        // No nominal capacity at all, so there is nothing here to route on.
        tile.setBlockage(1.0f);
        continue;
      }
      tile.setBlockage(std::min(tile_reduction / tile_cap, 1.0f));
    }
  }
}

void Rudy::calculateRudy(std::optional<odb::PtrSet<odb::dbNet>*> selection)
{
  // Clear previous computation
  for (auto& grid_column : grid_) {
    for (auto& tile : grid_column) {
      tile.clear();
    }
  }

  getResourceReductions();

  if (selection.has_value()) {
    for (auto net : *selection.value()) {
      processNet(net);
    }
  } else {
    for (auto net : block_->getNets()) {
      processNet(net);
    }
  }
}

void Rudy::processNet(odb::dbNet* net)
{
  // refer: https://ieeexplore.ieee.org/document/4211973
  if (!net->getSigType().isSupply()) {
    const auto net_rect = net->getTermBBox();
    processIntersectionSignalNet(net_rect);
  }
}

void Rudy::processIntersectionSignalNet(const odb::Rect net_rect)
{
  visitNetTiles(net_rect, [this](int x, int y, float demand) {
    getEditableTile(x, y).addDemand(demand);
  });
}

std::vector<std::pair<odb::dbNet*, float>> Rudy::getNetDemandInTiles(
    const std::vector<bool>& selected) const
{
  std::vector<std::pair<odb::dbNet*, float>> net_demand;
  if (tile_cnt_y_ == 0) {
    return net_demand;
  }

  for (odb::dbNet* net : block_->getNets()) {
    if (net->getSigType().isSupply()) {
      continue;
    }
    float demand = 0;
    visitNetTiles(net->getTermBBox(),
                  [&selected, &demand, this](int x, int y, float tile_demand) {
                    const size_t index
                        = static_cast<size_t>(x) * tile_cnt_y_ + y;
                    if (index < selected.size() && selected[index]) {
                      demand += tile_demand;
                    }
                  });
    if (demand > 0) {
      net_demand.emplace_back(net, demand);
    }
  }
  return net_demand;
}

float Rudy::getNetDemandInTile(const odb::Rect net_rect,
                               const int x,
                               const int y) const
{
  const std::optional<Deposit> deposit = makeDeposit(net_rect);
  if (!deposit) {
    return 0;
  }
  return depositDemand(*deposit, grid_[x][y].getRect());
}

std::optional<Rudy::Deposit> Rudy::makeDeposit(odb::Rect net_rect) const
{
  if (net_rect.isInverted()) {
    return std::nullopt;
  }
  const auto hpwl = static_cast<float>(net_rect.dx() + net_rect.dy());
  if (hpwl == 0) {
    // All terminals on one point: no wire to route.
    return std::nullopt;
  }
  // A line net is one wire_width_ wide wire. Grow it up/right so a line on
  // a tile boundary goes to the tile above or to the right. hpwl must be
  // taken before this, or the line's demand is inflated.
  net_rect.set_xhi(std::max(net_rect.xMax(), net_rect.xMin() + wire_width_));
  net_rect.set_yhi(std::max(net_rect.yMax(), net_rect.yMin() + wire_width_));
  // A line on the top/right die edge grows outside the grid; keep it inside.
  net_rect.moveDelta(std::min(0, grid_block_.xMax() - net_rect.xMax()),
                     std::min(0, grid_block_.yMax() - net_rect.yMax()));
  return Deposit{
      .rect = net_rect,
      .congestion = (hpwl * wire_width_) / net_rect.area(),
  };
}

float Rudy::depositDemand(const Deposit& deposit, const odb::Rect& tile_box)
{
  if (!deposit.rect.intersects(tile_box)) {
    return 0;
  }
  const odb::Rect intersect = deposit.rect.intersect(tile_box);
  const auto tile_area = static_cast<float>(tile_box.area());
  const auto tile_net_box_ratio
      = static_cast<float>(intersect.area()) / tile_area;
  return deposit.congestion * tile_net_box_ratio * 100;
}

std::pair<int, int> Rudy::getGridSize() const
{
  if (grid_.empty()) {
    return {0, 0};
  }
  return {grid_.size(), grid_.at(0).size()};
}

void Rudy::Tile::setRect(int lx, int ly, int ux, int uy)
{
  rect_ = odb::Rect(lx, ly, ux, uy);
}

void Rudy::Tile::addDemand(float demand)
{
  demand_ += demand;
}

void Rudy::Tile::setBlockage(float blockage)
{
  blockage_ = blockage;
}

void Rudy::Tile::clear()
{
  demand_ = 0.0;
  blockage_ = 0.0;
}

}  // namespace grt

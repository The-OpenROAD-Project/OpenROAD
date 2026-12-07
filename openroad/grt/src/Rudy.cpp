// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

#include "grt/Rudy.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <optional>
#include <set>
#include <utility>
#include <vector>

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

  odb::Point upper_die_bounds(grid_block_.xMax(), grid_block_.yMax());
  odb::Point upper_grid_bounds(tile_cnt_x_ * tile_size_,
                               tile_cnt_y_ * tile_size_);
  int x_extra = upper_die_bounds.x() - upper_grid_bounds.x();
  int y_extra = upper_die_bounds.y() - upper_grid_bounds.y();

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
  if (grid_.empty() || grid_[0].empty() || tile_size_ <= 0) {
    return;
  }

  std::vector<odb::dbNet*> nets;
  auto pushNet = [&](odb::dbNet* net) {
    if (!net->getSigType().isSupply()) {
      nets.push_back(net);
    }
  };
  if (selection.has_value()) {
    nets.reserve(selection.value()->size());
    for (odb::dbNet* net : *selection.value()) {
      pushNet(net);
    }
  } else {
    auto block_nets = block_->getNets();
    nets.reserve(block_nets.size());
    for (odb::dbNet* net : block_nets) {
      pushNet(net);
    }
  }

  const int num_nets = static_cast<int>(nets.size());
  const int nx = static_cast<int>(grid_.size());
  const int threads = grouter_ ? std::max(1, grouter_->getNumThreads()) : 1;

  // refer: https://ieeexplore.ieee.org/document/4211973
  std::vector<NetDeposit> deposits(num_nets);
#pragma omp parallel for num_threads( \
        threads) if (threads > 1 && num_nets >= 256) schedule(static, 64)
  for (int i = 0; i < num_nets; ++i) {
    deposits[i] = makeNetDeposit(nets[i]->getTermBBox());
  }

  // Partition x-columns into disjoint chunks; each chunk iterates nets in
  // original order so tile floating-point sums are bit-identical across
  // thread counts.
  const int nt = std::min(threads, nx);
  const int num_chunks = nt > 1 ? std::min(nx, nt * 4) : 1;
#pragma omp parallel for num_threads(nt) if (nt > 1 && num_nets >= 256) \
    schedule(static, 1)
  for (int c = 0; c < num_chunks; ++c) {
    const int x_lo = (nx * c) / num_chunks;
    const int x_hi = (nx * (c + 1)) / num_chunks - 1;
    for (const NetDeposit& dep : deposits) {
      visitNetTiles(dep, x_lo, x_hi, [this](int x, int y, float demand) {
        grid_[x][y].addDemand(demand);
      });
    }
  }
}

std::vector<std::pair<odb::dbNet*, float>> Rudy::getNetDemandInTiles(
    const std::vector<bool>& selected) const
{
  std::vector<std::pair<odb::dbNet*, float>> net_demand;
  if (tile_cnt_y_ == 0 || grid_.empty()) {
    return net_demand;
  }

  const int max_x = static_cast<int>(grid_.size()) - 1;
  for (odb::dbNet* net : block_->getNets()) {
    if (net->getSigType().isSupply()) {
      continue;
    }
    float demand = 0;
    const NetDeposit dep = makeNetDeposit(net->getTermBBox());
    visitNetTiles(dep,
                  0,
                  max_x,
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

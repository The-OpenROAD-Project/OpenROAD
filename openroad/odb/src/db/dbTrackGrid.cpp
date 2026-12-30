// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbTrackGrid.h"

#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>  // IWYU pragma: keep (std::cmp_less in asserts)
#include <vector>

#include "dbBlock.h"
#include "dbChip.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbGridLines.h"
#include "dbTable.h"
#include "dbTech.h"
#include "dbTechLayer.h"
#include "dbVector.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "utl/Logger.h"

namespace odb {

template class dbTable<_dbTrackGrid>;

bool _dbTrackGrid::operator==(const _dbTrackGrid& rhs) const
{
  if (layer_ != rhs.layer_) {
    return false;
  }

  if (x_origin_ != rhs.x_origin_) {
    return false;
  }

  if (x_count_ != rhs.x_count_) {
    return false;
  }

  if (x_step_ != rhs.x_step_) {
    return false;
  }

  if (y_origin_ != rhs.y_origin_) {
    return false;
  }

  if (y_count_ != rhs.y_count_) {
    return false;
  }

  if (y_step_ != rhs.y_step_) {
    return false;
  }

  if (first_mask_ != rhs.first_mask_) {
    return false;
  }

  if (samemask_ != rhs.samemask_) {
    return false;
  }

  if (next_grid_ != rhs.next_grid_) {
    return false;
  }

  return true;
}

////////////////////////////////////////////////////////////////////
//
// dbTrackGrid - Methods
//
////////////////////////////////////////////////////////////////////
dbTechLayer* dbTrackGrid::getTechLayer() const
{
  const _dbTrackGrid* grid = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(grid->getOwner());
  _dbTech* tech = block->getTech();
  return pub(tech->layer_tbl_->getPtr(grid->layer_));
}

const std::vector<int>& dbTrackGrid::getGridX() const
{
  const _dbTrackGrid* grid = impl(this);
  return grid->grid_x_;
}

void dbTrackGrid::getGridX(std::vector<int>& x_grid) const
{
  const std::vector<int>& grid = getGridX();
  x_grid.clear();
  x_grid.reserve(grid.size());
  x_grid.insert(x_grid.end(), grid.begin(), grid.end());
}

const std::vector<int>& dbTrackGrid::getGridY() const
{
  const _dbTrackGrid* grid = impl(this);
  return grid->grid_y_;
}

void dbTrackGrid::getGridY(std::vector<int>& y_grid) const
{
  const std::vector<int>& grid = getGridY();
  y_grid.clear();
  y_grid.reserve(grid.size());
  y_grid.insert(y_grid.end(), grid.begin(), grid.end());
}

dbBlock* dbTrackGrid::getBlock() const
{
  return static_cast<dbBlock*>(getImpl()->getOwner());
}

void dbTrackGrid::addGridPatternX(int origin_x,
                                  int line_count,
                                  int step,
                                  int first_mask,
                                  bool samemask)
{
  _dbTrackGrid* grid = impl(this);
  grid->x_origin_.push_back(origin_x);
  grid->x_count_.push_back(line_count);
  grid->x_step_.push_back(step);
  grid->first_mask_.push_back(first_mask);
  grid->samemask_.push_back(samemask);

  addGridLines(origin_x, line_count, step, grid->grid_x_);
}

void dbTrackGrid::addGridPatternY(int origin_y,
                                  int line_count,
                                  int step,
                                  int first_mask,
                                  bool samemask)
{
  _dbTrackGrid* grid = impl(this);
  grid->y_origin_.push_back(origin_y);
  grid->y_count_.push_back(line_count);
  grid->y_step_.push_back(step);
  grid->first_mask_.push_back(first_mask);
  grid->samemask_.push_back(samemask);

  addGridLines(origin_y, line_count, step, grid->grid_y_);
}

// True if (origins[i], counts[i], steps[i]) is (origin, line_count, step)
// for some i.
static bool hasPattern(const dbVector<int>& origins,
                       const dbVector<int>& counts,
                       const dbVector<int>& steps,
                       const int origin,
                       const int line_count,
                       const int step)
{
  for (size_t i = 0; i < origins.size(); i++) {
    if (origins[i] == origin && counts[i] == line_count && steps[i] == step) {
      return true;
    }
  }
  return false;
}

bool dbTrackGrid::hasGridPatternX(const int origin_x,
                                  const int line_count,
                                  const int step) const
{
  const _dbTrackGrid* grid = impl(this);
  return hasPattern(grid->x_origin_,
                    grid->x_count_,
                    grid->x_step_,
                    origin_x,
                    line_count,
                    step);
}

bool dbTrackGrid::hasGridPatternY(const int origin_y,
                                  const int line_count,
                                  const int step) const
{
  const _dbTrackGrid* grid = impl(this);
  return hasPattern(grid->y_origin_,
                    grid->y_count_,
                    grid->y_step_,
                    origin_y,
                    line_count,
                    step);
}

int dbTrackGrid::getNumGridPatternsX() const
{
  const _dbTrackGrid* grid = impl(this);
  return grid->x_origin_.size();
}

int dbTrackGrid::getNumGridPatternsY() const
{
  const _dbTrackGrid* grid = impl(this);
  return grid->y_origin_.size();
}

void dbTrackGrid::getGridPatternX(int i,
                                  int& origin_x,
                                  int& line_count,
                                  int& step) const
{
  const _dbTrackGrid* grid = impl(this);
  assert(std::cmp_less(i, grid->x_origin_.size()));
  origin_x = grid->x_origin_[i];
  line_count = grid->x_count_[i];
  step = grid->x_step_[i];
}

void dbTrackGrid::getGridPatternX(int i,
                                  int& origin_x,
                                  int& line_count,
                                  int& step,
                                  int& first_mask,
                                  bool& samemask) const
{
  const _dbTrackGrid* grid = impl(this);
  assert(std::cmp_less(i, grid->x_origin_.size()));
  origin_x = grid->x_origin_[i];
  line_count = grid->x_count_[i];
  step = grid->x_step_[i];
  first_mask = grid->first_mask_[i];
  samemask = grid->samemask_[i];
}

void dbTrackGrid::getGridPatternY(int i,
                                  int& origin_y,
                                  int& line_count,
                                  int& step) const
{
  const _dbTrackGrid* grid = impl(this);
  assert(std::cmp_less(i, grid->y_origin_.size()));
  origin_y = grid->y_origin_[i];
  line_count = grid->y_count_[i];
  step = grid->y_step_[i];
}

void dbTrackGrid::getGridPatternY(int i,
                                  int& origin_y,
                                  int& line_count,
                                  int& step,
                                  int& first_mask,
                                  bool& samemask) const
{
  const _dbTrackGrid* grid = impl(this);
  assert(std::cmp_less(i, grid->y_origin_.size()));
  origin_y = grid->y_origin_[i];
  line_count = grid->y_count_[i];
  step = grid->y_step_[i];
  first_mask = grid->first_mask_[i];
  samemask = grid->samemask_[i];
}

std::vector<dbTrackGrid::Pattern> dbTrackGrid::getGridPatterns(
    const dbTechLayerDir& direction) const
{
  if (direction == dbTechLayerDir::NONE) {
    getImpl()->getLogger()->error(
        utl::ODB,
        1225,
        "Could not get the grid patterns of the tracks of layer {}. The "
        "direction must be HORIZONTAL or VERTICAL.",
        getTechLayer()->getName());
  }

  const _dbTrackGrid* grid = impl(this);
  const bool is_vertical = direction == dbTechLayerDir::VERTICAL;

  const dbVector<int>& origins
      = is_vertical ? grid->x_origin_ : grid->y_origin_;
  const dbVector<int>& counts = is_vertical ? grid->x_count_ : grid->y_count_;
  const dbVector<int>& steps = is_vertical ? grid->x_step_ : grid->y_step_;

  std::vector<Pattern> patterns;
  patterns.reserve(origins.size());

  for (size_t i = 0; i < origins.size(); i++) {
    patterns.push_back(
        {.origin = origins[i], .line_count = counts[i], .step = steps[i]});
  }

  return patterns;
}

void dbTrackGrid::getAverageTrackSpacing(int& track_step,
                                         int& track_init,
                                         int& num_tracks) const
{
  auto layer = getTechLayer();
  if (layer == nullptr) {
    getImpl()->getLogger()->error(utl::ODB, 418, "Layer is empty.");
    return;
  }
  if (layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL) {
    if (getNumGridPatternsY() == 1) {
      getGridPatternY(0, track_init, num_tracks, track_step);
    } else if (getNumGridPatternsY() > 1) {
      const _dbTrackGrid* track_grid = impl(this);
      track_grid->getAverageTrackPattern(
          false, track_init, num_tracks, track_step);
    } else {
      getImpl()->getLogger()->error(utl::ODB,
                                    414,
                                    "Horizontal tracks for layer {} not found.",
                                    layer->getName());
    }
  } else if (layer->getDirection() == odb::dbTechLayerDir::VERTICAL) {
    if (getNumGridPatternsX() == 1) {
      getGridPatternX(0, track_init, num_tracks, track_step);
    } else if (getNumGridPatternsX() > 1) {
      const _dbTrackGrid* track_grid = impl(this);
      track_grid->getAverageTrackPattern(
          true, track_init, num_tracks, track_step);
    } else {
      getImpl()->getLogger()->error(utl::ODB,
                                    415,
                                    "Vertical tracks for layer {} not found.",
                                    layer->getName());
    }
  } else {
    getImpl()->getLogger()->error(
        utl::ODB, 416, "Layer {} has invalid direction.", layer->getName());
  }
}

dbTrackGrid* dbTrackGrid::create(dbBlock* block, dbTechLayer* layer)
{
  _dbBlock* block_impl = impl(block);

  if (block->findTrackGrid(layer)) {
    return nullptr;
  }

  _dbTrackGrid* grid = block_impl->track_grid_tbl_->create();
  grid->layer_ = layer->getImpl()->getOID();
  return pub(grid);
}

dbTrackGrid* dbTrackGrid::getTrackGrid(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->track_grid_tbl_->getPtr(oid));
}
void dbTrackGrid::destroy(dbTrackGrid* grid_)
{
  _dbTrackGrid* grid = impl(grid_);
  _dbBlock* block = static_cast<_dbBlock*>(grid->getOwner());
  dbProperty::destroyProperties(grid);
  block->track_grid_tbl_->destroy(grid);
}

void _dbTrackGrid::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["x_origin"].add(x_origin_);
  info.children["x_count"].add(x_count_);
  info.children["x_step"].add(x_step_);
  info.children["y_origin"].add(y_origin_);
  info.children["y_count"].add(y_count_);
  info.children["y_step"].add(y_step_);
  info.children["first_mask"].add(first_mask_);
  info.children["samemask"].add(samemask_);
}

void _dbTrackGrid::getAverageTrackPattern(bool is_x,
                                          int& track_init,
                                          int& num_tracks,
                                          int& track_step) const
{
  std::vector<int> coordinates;
  const dbTrackGrid* track_grid = pub(this);
  if (is_x) {
    track_grid->getGridX(coordinates);
  } else {
    track_grid->getGridY(coordinates);
  }
  const int span = coordinates.back() - coordinates.front();
  track_init = coordinates.front();
  track_step = std::ceil(static_cast<float>(span) / coordinates.size());
  num_tracks = coordinates.size();
}

}  // namespace odb

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "PaddedDensityGrid.hh"

#include <algorithm>
#include <cstddef>
#include <vector>

#include "dpl/Opendp.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace rsz {

namespace {

void accumulateSlidingWindow2d(const std::vector<double>& bin_area,
                               const int nx,
                               const int ny,
                               const int radius,
                               std::vector<double>& win_area)
{
  const size_t total = static_cast<size_t>(nx) * ny;
  std::vector<double> horiz(total, 0.0);
  for (int by = 0; by < ny; ++by) {
    const size_t row_off = static_cast<size_t>(by) * nx;
    for (int bx = 0; bx < nx; ++bx) {
      const int x0 = std::max(0, bx - radius);
      const int x1 = std::min(nx - 1, bx + radius);
      double sum = 0.0;
      for (int wx = x0; wx <= x1; ++wx) {
        sum += bin_area[row_off + wx];
      }
      horiz[row_off + bx] = sum;
    }
  }
  win_area.assign(total, 0.0);
  for (int by = 0; by < ny; ++by) {
    const int y0 = std::max(0, by - radius);
    const int y1 = std::min(ny - 1, by + radius);
    for (int bx = 0; bx < nx; ++bx) {
      double sum = 0.0;
      for (int wy = y0; wy <= y1; ++wy) {
        sum += horiz[static_cast<size_t>(wy) * nx + bx];
      }
      win_area[static_cast<size_t>(by) * nx + bx] = sum;
    }
  }
}

}  // namespace

bool PaddedDensityGrid::placedInstCenter(odb::dbInst* inst, odb::Point& center)
{
  if (inst == nullptr || !inst->isPlaced()) {
    return false;
  }
  odb::dbBox* box = inst->getBBox();
  if (box == nullptr) {
    return false;
  }
  center = box->getBox().center();
  return true;
}

void PaddedDensityGrid::invalidateRows()
{
  rows_ready_ = false;
  insts_ready_ = false;
}

void PaddedDensityGrid::invalidateInstances()
{
  if (suppress_invalidation_depth_ == 0) {
    insts_ready_ = false;
  }
}

void PaddedDensityGrid::rebuildRows(odb::dbBlock* block)
{
  nx_ = 0;
  ny_ = 0;
  site_w_ = 1;
  win_row_area_.clear();
  rows_ready_ = true;
  insts_ready_ = false;
  if (block == nullptr) {
    return;
  }

  int site_w = 0;
  int row_h = 0;
  double total_row_area = 0.0;
  std::vector<odb::Rect> row_boxes;
  for (odb::dbRow* row : block->getRows()) {
    odb::dbSite* site = row != nullptr ? row->getSite() : nullptr;
    if (site == nullptr || site->getClass() == odb::dbSiteClass::PAD) {
      continue;
    }
    const odb::Rect rbb = row->getBBox();
    if (rbb.dx() <= 0 || rbb.dy() <= 0) {
      continue;
    }
    if (site_w <= 0) {
      site_w = std::max(1, site->getWidth());
      row_h = std::max(1, site->getHeight());
    }
    total_row_area += static_cast<double>(rbb.dx()) * rbb.dy();
    row_boxes.push_back(rbb);
  }
  odb::Rect core = block->getCoreArea();
  if ((core.dx() <= 0 || core.dy() <= 0) && block->getBBox() != nullptr) {
    core = block->getBBox()->getBox();
  }
  if (site_w <= 0 || row_h <= 0 || core.dx() <= 0 || core.dy() <= 0
      || total_row_area < kMinBlockSites * site_w * row_h) {
    return;
  }

  site_w_ = site_w;
  bin_w_ = kBinSites * site_w;
  bin_h_ = kBinRows * row_h;
  origin_x_ = core.xMin();
  origin_y_ = core.yMin();
  nx_ = std::max(1, (core.dx() + bin_w_ - 1) / bin_w_);
  ny_ = std::max(1, (core.dy() + bin_h_ - 1) / bin_h_);
  std::vector<double> bin_row_area(static_cast<size_t>(nx_) * ny_, 0.0);
  for (const odb::Rect& rbb : row_boxes) {
    const int bx0 = std::clamp((rbb.xMin() - origin_x_) / bin_w_, 0, nx_ - 1);
    const int bx1
        = std::clamp((rbb.xMax() - 1 - origin_x_) / bin_w_, 0, nx_ - 1);
    const int by0 = std::clamp((rbb.yMin() - origin_y_) / bin_h_, 0, ny_ - 1);
    const int by1
        = std::clamp((rbb.yMax() - 1 - origin_y_) / bin_h_, 0, ny_ - 1);
    for (int by = by0; by <= by1; ++by) {
      const int ty0 = origin_y_ + by * bin_h_;
      const int ry0 = std::max(rbb.yMin(), ty0);
      const int ry1 = std::min(rbb.yMax(), ty0 + bin_h_);
      if (ry1 <= ry0) {
        continue;
      }
      for (int bx = bx0; bx <= bx1; ++bx) {
        const int tx0 = origin_x_ + bx * bin_w_;
        const int rx0 = std::max(rbb.xMin(), tx0);
        const int rx1 = std::min(rbb.xMax(), tx0 + bin_w_);
        if (rx1 > rx0) {
          bin_row_area[static_cast<size_t>(by) * nx_ + bx]
              += static_cast<double>(rx1 - rx0) * (ry1 - ry0);
        }
      }
    }
  }
  accumulateSlidingWindow2d(
      bin_row_area, nx_, ny_, kWinRadiusBins, win_row_area_);
}

void PaddedDensityGrid::ensureRowsReady(odb::dbBlock* block)
{
  if (!rows_ready_) {
    rebuildRows(block);
  }
}

void PaddedDensityGrid::rebuildInstances(odb::dbBlock* block,
                                         dpl::Opendp* opendp)
{
  // Keep the grid active whenever any global, per-master, or per-instance
  // padding is configured in DPL—even if no currently placed instance carries
  // padding—so replacement catalog masters with per-master padding are checked.
  has_padding_ = true;
  insts_ready_ = true;
  if (block == nullptr || !valid()) {
    win_padded_area_.clear();
    return;
  }
  const int grid_w = nx_ * bin_w_;
  const int grid_h = ny_ * bin_h_;
  std::vector<double> bin_padded_area(static_cast<size_t>(nx_) * ny_, 0.0);
  for (odb::dbInst* db_inst : block->getInsts()) {
    odb::Point center;
    if (!placedInstCenter(db_inst, center)) {
      continue;
    }
    odb::dbMaster* master = db_inst->getMaster();
    if (master == nullptr || !master->isCore() || master->isFiller()) {
      continue;
    }
    const int rel_x = center.x() - origin_x_;
    const int rel_y = center.y() - origin_y_;
    if (rel_x < 0 || rel_y < 0 || rel_x >= grid_w || rel_y >= grid_h) {
      continue;
    }
    const int bx = rel_x / bin_w_;
    const int by = rel_y / bin_h_;
    bin_padded_area[static_cast<size_t>(by) * nx_ + bx]
        += paddedAreaDbu2(opendp, db_inst);
  }
  accumulateSlidingWindow2d(
      bin_padded_area, nx_, ny_, kWinRadiusBins, win_padded_area_);
}

void PaddedDensityGrid::ensureReady(odb::dbBlock* block, dpl::Opendp* opendp)
{
  if (opendp == nullptr || !opendp->havePadding()) {
    has_padding_ = false;
    win_padded_area_.clear();
    insts_ready_ = true;
    return;
  }
  if (!has_padding_) {
    insts_ready_ = false;
  }
  ensureRowsReady(block);
  if (!insts_ready_) {
    rebuildInstances(block, opendp);
  }
}

double PaddedDensityGrid::queryHeadroomDbu2(odb::dbBlock* block,
                                            dpl::Opendp* opendp,
                                            const odb::Point& pt)
{
  ensureReady(block, opendp);
  if (!has_padding_ || !valid()) {
    return 1.0e30;
  }
  const int bx = std::clamp((pt.x() - origin_x_) / bin_w_, 0, nx_ - 1);
  const int by = std::clamp((pt.y() - origin_y_) / bin_h_, 0, ny_ - 1);
  const int x0 = std::max(0, bx - kNeighborRadius);
  const int x1 = std::min(nx_ - 1, bx + kNeighborRadius);
  const int y0 = std::max(0, by - kNeighborRadius);
  const int y1 = std::min(ny_ - 1, by + kNeighborRadius);
  double min_headroom = 1.0e30;
  bool found_row_win = false;
  for (int wy = y0; wy <= y1; ++wy) {
    for (int wx = x0; wx <= x1; ++wx) {
      const size_t idx = static_cast<size_t>(wy) * nx_ + wx;
      const double row_area = win_row_area_[idx];
      if (row_area <= 0.0) {
        continue;
      }
      found_row_win = true;
      const double headroom = std::max(
          0.0, kMaxLocalPaddedUtil * row_area - win_padded_area_[idx]);
      min_headroom = std::min(min_headroom, headroom);
    }
  }
  return found_row_win ? min_headroom : 1.0e30;
}

void PaddedDensityGrid::recordExpansionDbu2(const odb::Point& pt,
                                            const double padded_delta_dbu2)
{
  if (!insts_ready_ || !has_padding_ || !valid() || padded_delta_dbu2 == 0.0) {
    return;
  }
  const int bx = std::clamp((pt.x() - origin_x_) / bin_w_, 0, nx_ - 1);
  const int by = std::clamp((pt.y() - origin_y_) / bin_h_, 0, ny_ - 1);
  const int wy0 = std::max(0, by - kWinRadiusBins);
  const int wy1 = std::min(ny_ - 1, by + kWinRadiusBins);
  const int wx0 = std::max(0, bx - kWinRadiusBins);
  const int wx1 = std::min(nx_ - 1, bx + kWinRadiusBins);
  for (int wy = wy0; wy <= wy1; ++wy) {
    for (int wx = wx0; wx <= wx1; ++wx) {
      win_padded_area_[static_cast<size_t>(wy) * nx_ + wx] += padded_delta_dbu2;
    }
  }
}

namespace {

int masterSiteWidth(const odb::dbMaster* master, const int fallback_site_width)
{
  const odb::dbSite* site = master->getSite();
  return (site != nullptr && site->getWidth() > 0) ? site->getWidth()
                                                   : fallback_site_width;
}

}  // namespace

double PaddedDensityGrid::paddedAreaDbu2(const dpl::Opendp* opendp,
                                         odb::dbInst* inst) const
{
  if (inst == nullptr) {
    return 0.0;
  }
  odb::dbMaster* master = inst->getMaster();
  if (master == nullptr) {
    return 0.0;
  }
  return static_cast<double>(master->getWidth())
             * static_cast<double>(master->getHeight())
         + paddingOnlyAreaDbu2(opendp, inst);
}

double PaddedDensityGrid::paddedAreaDbu2(const dpl::Opendp* opendp,
                                         odb::dbMaster* master) const
{
  if (master == nullptr) {
    return 0.0;
  }
  return static_cast<double>(master->getWidth())
             * static_cast<double>(master->getHeight())
         + paddingOnlyAreaDbu2(opendp, master);
}

double PaddedDensityGrid::paddingOnlyAreaDbu2(const dpl::Opendp* opendp,
                                              odb::dbInst* inst) const
{
  if (opendp == nullptr || inst == nullptr || inst->isFixed()) {
    return 0.0;
  }
  odb::dbMaster* master = inst->getMaster();
  if (master == nullptr) {
    return 0.0;
  }
  const int pad_sites
      = std::max(0, opendp->padLeft(inst) + opendp->padRight(inst));
  return static_cast<double>(pad_sites) * masterSiteWidth(master, site_w_)
         * static_cast<double>(master->getHeight());
}

double PaddedDensityGrid::paddingOnlyAreaDbu2(const dpl::Opendp* opendp,
                                              odb::dbMaster* master) const
{
  if (opendp == nullptr || master == nullptr) {
    return 0.0;
  }
  const int pad_sites
      = std::max(0, opendp->padLeft(master) + opendp->padRight(master));
  return static_cast<double>(pad_sites) * masterSiteWidth(master, site_w_)
         * static_cast<double>(master->getHeight());
}

}  // namespace rsz

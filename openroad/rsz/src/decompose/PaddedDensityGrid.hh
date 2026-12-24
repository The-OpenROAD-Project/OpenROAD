// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <vector>

#include "odb/geom.h"

namespace dpl {
class Opendp;
}  // namespace dpl

namespace odb {
class dbBlock;
class dbInst;
class dbMaster;
}  // namespace odb

namespace rsz {

// Sliding-window local padded placement density grid backed by dpl::Opendp
// padding settings.  Refreshed lazily on the main thread when rows or
// instances change, and safe to read from planning workers after ensureReady().
class PaddedDensityGrid
{
 public:
  // Suppresses invalidateInstances() callbacks during an atomic ECO edit whose
  // net density change is applied incrementally via recordExpansionDbu2().
  class ScopedSuppressInvalidation
  {
   public:
    explicit ScopedSuppressInvalidation(PaddedDensityGrid& grid) : grid_(grid)
    {
      ++grid_.suppress_invalidation_depth_;
    }
    ~ScopedSuppressInvalidation() { --grid_.suppress_invalidation_depth_; }
    ScopedSuppressInvalidation(const ScopedSuppressInvalidation&) = delete;
    ScopedSuppressInvalidation& operator=(const ScopedSuppressInvalidation&)
        = delete;

   private:
    PaddedDensityGrid& grid_;
  };

  void invalidateRows();
  void invalidateInstances();
  void ensureRowsReady(odb::dbBlock* block);
  void ensureReady(odb::dbBlock* block, dpl::Opendp* opendp);

  double queryHeadroomDbu2(odb::dbBlock* block,
                           dpl::Opendp* opendp,
                           const odb::Point& pt);
  void recordExpansionDbu2(const odb::Point& pt, double padded_delta_dbu2);

  // Padded total area and padding-only area in DBU^2 using DPL's cell padding.
  double paddedAreaDbu2(const dpl::Opendp* opendp, odb::dbInst* inst) const;
  double paddedAreaDbu2(const dpl::Opendp* opendp, odb::dbMaster* master) const;
  double paddingOnlyAreaDbu2(const dpl::Opendp* opendp,
                             odb::dbInst* inst) const;
  double paddingOnlyAreaDbu2(const dpl::Opendp* opendp,
                             odb::dbMaster* master) const;

  static bool placedInstCenter(odb::dbInst* inst, odb::Point& center);

  bool valid() const { return nx_ > 0 && ny_ > 0; }
  bool instancesReady() const
  {
    return insts_ready_ && has_padding_ && valid();
  }

 private:
  static constexpr int kBinSites = 100;
  static constexpr int kBinRows = 20;
  static constexpr int kWinRadiusBins = 4;
  static constexpr int kNeighborRadius = 1;
  static constexpr double kMinBlockSites = 500.0;
  static constexpr double kMaxLocalPaddedUtil = 0.915;

  void rebuildRows(odb::dbBlock* block);
  void rebuildInstances(odb::dbBlock* block, dpl::Opendp* opendp);

  bool rows_ready_{false};
  bool insts_ready_{false};
  int suppress_invalidation_depth_{0};
  bool has_padding_{false};
  int origin_x_{0};
  int origin_y_{0};
  int bin_w_{1};
  int bin_h_{1};
  int nx_{0};
  int ny_{0};
  int site_w_{1};
  // Row area and padded cell area (DBU^2) in the window around each bin.
  std::vector<double> win_row_area_;
  std::vector<double> win_padded_area_;
};

}  // namespace rsz

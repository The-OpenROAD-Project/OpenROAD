// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include "nesterovBase.h"

#include <Kokkos_Core.hpp>
#include <algorithm>
#include <cassert>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "backendContext.h"
#include "boost/polygon/polygon.hpp"
#include "boost/random/normal_distribution.hpp"
#include "boost/random/uniform_int_distribution.hpp"
#include "densityGradientBackend.h"
#include "erff.h"
#include "fft.h"
#include "fmt/format.h"
#include "gpl/Replace.h"
#include "hpwlBackend.h"
#include "ioPinBase.h"
#include "kokkosRuntime.h"
#include "nesterovPlace.h"
#include "odb/db.h"
#include "placerBase.h"
#include "point.h"
#include "utl/Logger.h"
#include "wirelengthGradientBackend.h"

// Plain-C++ PIMPL headers (no Kokkos) — included unconditionally so the
// unique_ptr<DeviceState> / unique_ptr<NesterovDeviceContext> member
// destructors see a complete type on CPU-only builds (without --config=gpu).
#include "gpu/deviceState.h"
#include "gpu/nesterovDeviceContext.h"
#include "gpu/regionDensityField.h"
#ifdef ENABLE_GPU
#include "gpu/gpuRuntime.h"
#endif

#define REPLACE_SQRT2 1.414213562373095048801L

namespace gpl {

// Defined out-of-line so the std::unique_ptr<DeviceState> member can be
// destroyed where DeviceState is a complete type (the gpu/deviceState.h
// include above) without leaking that include into nesterovBase.h.
NesterovBaseCommon::~NesterovBaseCommon() = default;

using odb::dbBlock;
using utl::GPL;

static float calculateBiVariateNormalCDF(biNormalParameters i);

static int64_t getOverlapAreaBinormal(const Bin* bin,
                                      const Instance* inst,
                                      int dbu_per_micron);

static float getDistance(const std::vector<FloatPoint>& a,
                         const std::vector<FloatPoint>& b);

static float getSecondNorm(const std::vector<FloatPoint>& a);

static float fastExp(float exp);

////////////////////////////////////////////////
// GCell

GCell::GCell(Instance* inst) : GCell(std::vector<Instance*>{inst})
{
}

GCell::GCell(const std::vector<Instance*>& insts)
{
  insts_ = insts;
  updateLocations();
}

GCell::GCell(const int cx, const int cy, const int dx, const int dy)
{
  dLx_ = lx_ = cx - dx / 2;
  dLy_ = ly_ = cy - dy / 2;
  dUx_ = ux_ = cx + dx / 2;
  dUy_ = uy_ = cy + dy / 2;
}

bool GCell::isLocked() const
{
  return std::any_of(insts_.begin(), insts_.end(), [](Instance* inst) {
    return inst->isLocked();
  });
}

void GCell::lock()
{
  for (Instance* inst : insts_) {
    inst->lock();
  }
}

std::string GCell::getName() const
{
  if (insts_.empty()) {
    return "fill";
  }
  std::string name = insts_[0]->dbInst()->getConstName();
  if (insts_.size() > 1) {
    name += "-(Cluster)";
  }
  return name;
}

void GCell::setAllLocations(int lx, int ly, int ux, int uy)
{
  dLx_ = lx_ = lx;
  dLy_ = ly_ = ly;
  dUx_ = ux_ = ux;
  dUy_ = uy_ = uy;
}

void GCell::addGPin(GPin* gPin)
{
  gPins_.push_back(gPin);
}

void GCell::updateLocations()
{
  odb::Rect bbox;
  if (insts_.size() == 1) {
    Instance* inst = insts_[0];
    bbox.init(inst->lx(), inst->ly(), inst->ux(), inst->uy());
  } else {
    bbox.mergeInit();
    int64_t inst_area = 0;
    for (Instance* inst : insts_) {
      inst_area += inst->getArea();
      bbox.merge({inst->lx(), inst->ly(), inst->ux(), inst->uy()});
    }
    odb::Rect core_area = insts_[0]->dbInst()->getBlock()->getCoreArea();
    const int center_x = bbox.xCenter();
    const int center_y = bbox.yCenter();
    const double aspect_ratio = core_area.dx() / (double) core_area.dy();
    const double height = std::sqrt(inst_area / aspect_ratio);
    const double width = height * aspect_ratio;
    bbox.init(center_x - (width / 2),
              center_y - (height / 2),
              center_x + (width / 2),
              center_y + (height / 2));
  }
  // density coordi has the same center points.
  dLx_ = lx_ = bbox.xMin();
  dLy_ = ly_ = bbox.yMin();
  dUx_ = ux_ = bbox.xMax();
  dUy_ = uy_ = bbox.yMax();
}

void GCell::setCenterLocation(int cx, int cy)
{
  const int halfDx = dx() / 2;
  const int halfDy = dy() / 2;

  lx_ = cx - halfDx;
  ly_ = cy - halfDy;
  ux_ = cx + halfDx;
  uy_ = cy + halfDy;

  for (auto& gPin : gPins_) {
    gPin->updateLocation(this);
  }
}

int64_t GCell::getInflationArea() const
{
  if (isFiller()) {
    return 0;
  }
  // Instance geometry carries current master dimensions, placement padding
  // and pin-density extension. A move callback can make the GCell unpadded;
  // it must not change this reference or turn padding into congestion area.
  int64_t physical_area = insts_.front()->getArea();
  if (insts_.size() > 1) {
    const GCell physical(insts_);
    physical_area = static_cast<int64_t>(physical.dx()) * physical.dy();
  }
  return std::max<int64_t>(0,
                           static_cast<int64_t>(dx()) * dy() - physical_area);
}

// changing size and preserve center coordinates
void GCell::setSize(int dx, int dy, GCellChange change)
{
  const int centerX = cx();
  const int centerY = cy();

  lx_ = centerX - dx / 2;
  ly_ = centerY - dy / 2;
  ux_ = centerX + dx / 2;
  uy_ = centerY + dy / 2;

  change_ = change;
}

// Used for initialization
void GCell::setDensityLocation(int dLx, int dLy)
{
  dUx_ = dLx + (dUx_ - dLx_);
  dUy_ = dLy + (dUy_ - dLy_);
  dLx_ = dLx;
  dLy_ = dLy;

  // assume that density Center change the gPin coordi
  for (auto& gPin : gPins_) {
    gPin->updateDensityLocation(this);
  }
}

// Used for updating density locations
void GCell::setDensityCenterLocation(int dCx, int dCy)
{
  const int halfDDx = dDx() / 2;
  const int halfDDy = dDy() / 2;

  dLx_ = dCx - halfDDx;
  dLy_ = dCy - halfDDy;
  dUx_ = dCx + halfDDx;
  dUy_ = dCy + halfDDy;

  // assume that density Center change the gPin coordi
  for (auto& gPin : gPins_) {
    gPin->updateDensityLocation(this);
  }
}

// changing size and preserve center coordinates
void GCell::setDensitySize(int dDx, int dDy)
{
  const int dCenterX = dCx();
  const int dCenterY = dCy();

  dLx_ = dCenterX - dDx / 2;
  dLy_ = dCenterY - dDy / 2;
  dUx_ = dCenterX + dDx / 2;
  dUy_ = dCenterY + dDy / 2;
}

void GCell::setSmoothingScale(const float smoothing_scale)
{
  smoothing_scale_ = smoothing_scale;
}

void GCell::setGradientX(float gradientX)
{
  gradientX_ = gradientX;
}

void GCell::setGradientY(float gradientY)
{
  gradientY_ = gradientY;
}

bool GCell::contains(odb::dbInst* db_inst) const
{
  return std::any_of(insts_.begin(), insts_.end(), [=](Instance* inst) {
    return inst->dbInst() == db_inst;
  });
}

bool GCell::isInstance() const
{
  return !insts_.empty();
}

bool GCell::isFiller() const
{
  return insts_.empty();
}

bool GCell::isMacroInstance() const
{
  if (!isInstance()) {
    return false;
  }
  return insts_[0]->isMacro();
}

bool GCell::isStdInstance() const
{
  if (!isInstance()) {
    return false;
  }
  return !insts_[0]->isMacro();
}

void GCell::print(utl::Logger* logger, bool print_only_name = true) const
{
  if (!insts_.empty()) {
    logger->report("print gcell:{}", insts_[0]->dbInst()->getName());
  } else {
    logger->report("print gcell insts_ empty! (filler cell)");
  }

  if (!print_only_name) {
    logger->report(
        "insts_ size: {}, gPins_ size: {}", insts_.size(), gPins_.size());
    logger->report("lx_: {} ly_: {} ux_: {} uy_: {}", lx_, ly_, ux_, uy_);
    logger->report(
        "dLx_: {} dLy_: {} dUx_: {} dUy_: {}", dLx_, dLy_, dUx_, dUy_);
    logger->report("smoothing_scale_: {} gradientX_: {} gradientY_: {}",
                   smoothing_scale_,
                   gradientX_,
                   gradientY_);
  }
}

void GCell::writeAttributesToCSV(std::ostream& out) const
{
  out << "," << insts_.size() << "," << gPins_.size();
  out << "," << lx_ << "," << ly_ << "," << ux_ << "," << uy_;
  out << "," << dLx_ << "," << dLy_ << "," << dUx_ << "," << dUy_;
  out << "," << smoothing_scale_ << "," << gradientX_ << "," << gradientY_;
}

////////////////////////////////////////////////
// GNet

GNet::GNet(Net* net)
{
  nets_.push_back(net);
}

GNet::GNet(const std::vector<Net*>& nets)
{
  nets_ = nets;
}

Net* GNet::getPbNet() const
{
  return *nets_.begin();
}

void GNet::setTimingWeight(float timingWeight)
{
  timingWeight_ = timingWeight;
}

void GNet::setCustomWeight(float customWeight)
{
  customWeight_ = customWeight;
}

void GNet::setPowerWeight(float powerWeight)
{
  powerWeight_ = powerWeight;
}

void GNet::addGPin(GPin* gPin)
{
  gPins_.push_back(gPin);
}

void GNet::updateBox()
{
  lx_ = ly_ = INT_MAX;
  ux_ = uy_ = INT_MIN;

  for (auto& gPin : gPins_) {
    lx_ = std::min(gPin->cx(), lx_);
    ly_ = std::min(gPin->cy(), ly_);
    ux_ = std::max(gPin->cx(), ux_);
    uy_ = std::max(gPin->cy(), uy_);
  }
}

void GNet::setBox(int lx, int ly, int ux, int uy)
{
  lx_ = lx;
  ly_ = ly;
  ux_ = ux;
  uy_ = uy;
}

int64_t GNet::getHpwl() const
{
  if (ux_ < lx_) {  // dangling net
    return 0;
  }
  int64_t lx = lx_;
  int64_t ly = ly_;
  int64_t ux = ux_;
  int64_t uy = uy_;
  return (ux - lx) + (uy - ly);
}

void GNet::clearWaVars()
{
  waExpMinSumX_ = 0;
  waXExpMinSumX_ = 0;

  waExpMaxSumX_ = 0;
  waXExpMaxSumX_ = 0;

  waExpMinSumY_ = 0;
  waYExpMinSumY_ = 0;

  waExpMaxSumY_ = 0;
  waYExpMaxSumY_ = 0;
}

void GNet::setDontCare()
{
  isDontCare_ = true;
}

bool GNet::isDontCare() const
{
  return gPins_.empty() || isDontCare_;
}

void GNet::print(utl::Logger* log) const
{
  log->report("print net: {}", nets_[0]->getDbNet()->getName());
  log->report("gPins_ size: {}", gPins_.size());
  log->report("nets_ size: {}", nets_.size());
  // log->report("gpl_net_: {}", pb_net->);
  log->report("lx_: {}, ly_: {}, ux_: {}, uy_: {}", lx_, ly_, ux_, uy_);
  log->report("timingWeight_: {}", timingWeight_);
  log->report("customWeight_: {}", customWeight_);
  log->report(
      "waExpMinSumX_: {}, waXExpMinSumX_: {}", waExpMinSumX_, waXExpMinSumX_);
  log->report(
      "waExpMaxSumX_: {}, waXExpMaxSumX_: {}", waExpMaxSumX_, waXExpMaxSumX_);
  log->report(
      "waExpMinSumY_: {}, waYExpMinSumY_: {}", waExpMinSumY_, waYExpMinSumY_);
  log->report(
      "waExpMaxSumY_: {}, waYExpMaxSumY_: {}", waExpMaxSumY_, waYExpMaxSumY_);
  log->report("isDontCare_: {}", isDontCare_ ? "true" : "false");
}

////////////////////////////////////////////////
// GPin

GPin::GPin(Pin* pin)
{
  pins_.push_back(pin);
  cx_ = pin->cx();
  cy_ = pin->cy();
  offsetCx_ = pin->getOffsetCx();
  offsetCy_ = pin->getOffsetCy();
}

GPin::GPin(const std::vector<Pin*>& pins)
{
  pins_ = pins;
}

Pin* GPin::getPbPin() const
{
  return *pins_.begin();
}

void GPin::setGCell(GCell* gCell)
{
  gCell_ = gCell;
}

void GPin::setGNet(GNet* gNet)
{
  gNet_ = gNet;
}

void GPin::setCenterLocation(int cx, int cy)
{
  cx_ = cx;
  cy_ = cy;
}

void GPin::clearWaVars()
{
  hasMaxExpSumX_ = false;
  hasMaxExpSumY_ = false;
  hasMinExpSumX_ = false;
  hasMinExpSumY_ = false;

  maxExpSumX_ = maxExpSumY_ = 0;
  minExpSumX_ = minExpSumY_ = 0;
}

void GPin::setMaxExpSumX(float maxExpSumX)
{
  hasMaxExpSumX_ = true;
  maxExpSumX_ = maxExpSumX;
}

void GPin::setMaxExpSumY(float maxExpSumY)
{
  hasMaxExpSumY_ = true;
  maxExpSumY_ = maxExpSumY;
}

void GPin::setMinExpSumX(float minExpSumX)
{
  hasMinExpSumX_ = true;
  minExpSumX_ = minExpSumX;
}

void GPin::setMinExpSumY(float minExpSumY)
{
  hasMinExpSumY_ = true;
  minExpSumY_ = minExpSumY;
}

void GPin::updateLocation(const GCell* gCell)
{
  cx_ = gCell->cx() + offsetCx_;
  cy_ = gCell->cy() + offsetCy_;
}

void GPin::updateDensityLocation(const GCell* gCell)
{
  cx_ = gCell->dCx() + offsetCx_;
  cy_ = gCell->dCy() + offsetCy_;
}

bool GPin::isMovableIo() const
{
  const Pin* pb_pin = getPbPin();
  return pb_pin != nullptr && pb_pin->isBTerm()
         && !pb_pin->getDbBTerm()->getFirstPinPlacementStatus().isFixed();
}

void GPin::updateCoordi()
{
  Pin* pb_pin = pins_[0];
  cx_ = pb_pin->cx();
  cy_ = pb_pin->cy();
  offsetCx_ = pb_pin->getOffsetCx();
  offsetCy_ = pb_pin->getOffsetCy();
}

void GPin::print(utl::Logger* log) const
{
  if (getPbPin()->getDbITerm() != nullptr) {
    log->report("--> print pin: {}", getPbPin()->getDbITerm()->getName());
  } else {
    log->report("pin()->dbIterm() is nullptr!");
  }
  if (gCell_) {
    if (gCell_->isInstance()) {
      log->report("GCell*: {}", gCell_->getName());
    } else {
      log->report("GCell of gpin is filler!");
    }
  } else {
    log->report("gcell of gpin is null");
  }
  log->report("GNet: {}", gNet_->getPbNet()->getDbNet()->getName());
  log->report("pins_.size(): {}", pins_.size());
  log->report("offsetCx_: {}", offsetCx_);
  log->report("offsetCy_: {}", offsetCy_);
  log->report("cx_: {}", cx_);
  log->report("cy_: {}", cy_);
  log->report("maxExpSumX_: {}", maxExpSumX_);
  log->report("maxExpSumY_: {}", maxExpSumY_);
  log->report("minExpSumX_: {}", minExpSumX_);
  log->report("minExpSumY_: {}", minExpSumY_);
  log->report("hasMaxExpSumX_: {}", hasMaxExpSumX_);
  log->report("hasMaxExpSumY_: {}", hasMaxExpSumY_);
  log->report("hasMinExpSumX_: {}", hasMinExpSumX_);
  log->report("hasMinExpSumY_: {}", hasMinExpSumY_);
}

////////////////////////////////////////////////////////
// Bin

Bin::Bin(int x, int y, int lx, int ly, int ux, int uy, float targetDensity)
{
  (void) x;
  (void) y;
  lx_ = lx;
  ly_ = ly;
  ux_ = ux;
  uy_ = uy;
  targetDensity_ = targetDensity;
}

////////////////////////////////////////////////
// BinGrid

BinGrid::BinGrid(int lx, int ly, int ux, int uy)
{
  setRegionPoints(lx, ly, ux, uy);
}

void BinGrid::setRegionPoints(int lx, int ly, int ux, int uy)
{
  lx_ = lx;
  ly_ = ly;
  ux_ = ux;
  uy_ = uy;
}

// NOLINTNEXTLINE(performance-unnecessary-value-param)
void BinGrid::setPlacerBase(std::shared_ptr<PlacerBase> pb)
{
  pb_ = std::move(pb);
}

void BinGrid::setLogger(utl::Logger* log)
{
  log_ = log;
}

void BinGrid::setBinTargetDensity(float density)
{
  targetDensity_ = density;
}

void BinGrid::setBinCnt(int binCntX, int binCntY)
{
  isSetBinCnt_ = true;
  binCntX_ = binCntX;
  binCntY_ = binCntY;
}

int64_t BinGrid::getOverflowAreaBinormal() const
{
  return sum_overflow_area_binormal_;
}

int64_t BinGrid::getOverflowArea() const
{
  return sum_overflow_area_;
}

static unsigned int roundDownToPowerOfTwo(unsigned int x)
{
  x |= (x >> 1);
  x |= (x >> 2);
  x |= (x >> 4);
  x |= (x >> 8);
  x |= (x >> 16);
  return x ^ (x >> 1);
}

void BinGrid::initBins(const KokkosContext& kokkos_ctx)
{
  int64_t totalBinArea
      = static_cast<int64_t>(ux_ - lx_) * static_cast<int64_t>(uy_ - ly_);

  int64_t averagePlaceInstArea = 0;
  if (!pb_->placeInsts().empty()) {
    averagePlaceInstArea = pb_->placeInstsArea() / pb_->placeInsts().size();
  } else {
    log_->warn(GPL, 306, "GPL component has no placed instances.");
  }

  int64_t idealBinArea = 0;
  if (targetDensity_ != 0) {
    idealBinArea
        = std::round(static_cast<float>(averagePlaceInstArea) / targetDensity_);
  }

  int idealBinCnt = 0;
  if (idealBinArea != 0) {
    idealBinCnt = totalBinArea / idealBinArea;
  }
  idealBinCnt = std::max(idealBinCnt, 4);

  dbBlock* block = pb_->db()->getChip()->getBlock();
  log_->info(GPL, 23, "Placement target density:   {:10.4f}", targetDensity_);
  log_->info(GPL,
             24,
             "Movable insts average area: {:10.3f} um^2",
             block->dbuAreaToMicrons(averagePlaceInstArea));
  log_->info(GPL,
             25,
             "Ideal bin area:             {:10.3f} um^2",
             block->dbuAreaToMicrons(idealBinArea));
  log_->info(GPL, 26, "Ideal bin count:            {:10}", idealBinCnt);
  log_->info(GPL,
             27,
             "Total bin area:             {:10.3f} um^2",
             block->dbuAreaToMicrons(totalBinArea));

  if (!isSetBinCnt_) {
    // Consider the apect ratio of the block when computing the number
    // of bins so that the bins remain relatively square.
    const int width = ux_ - lx_;
    const int height = uy_ - ly_;
    const int ratio = roundDownToPowerOfTwo(std::max(width, height)
                                            / std::min(width, height));

    int foundBinCnt = 2;
    // find binCnt: 2, 4, 8, 16, 32, 64, ...
    // s.t. #bins(binCnt) <= idealBinCnt <= #bins(binCnt*2).
    for (foundBinCnt = 2; foundBinCnt <= 1024; foundBinCnt *= 2) {
      if ((foundBinCnt == 2
           || foundBinCnt * (foundBinCnt * ratio) <= idealBinCnt)
          && 4 * foundBinCnt * (foundBinCnt * ratio) > idealBinCnt) {
        break;
      }
    }

    if (width > height) {
      binCntX_ = foundBinCnt * ratio;
      binCntY_ = foundBinCnt;
    } else {
      binCntX_ = foundBinCnt;
      binCntY_ = foundBinCnt * ratio;
    }
  }

  log_->info(
      GPL, 28, "{:21} {:7d} , {:6d}", "Bin count (X, Y):", binCntX_, binCntY_);

  binSizeX_ = static_cast<double>((ux_ - lx_)) / binCntX_;
  binSizeY_ = static_cast<double>((uy_ - ly_)) / binCntY_;

  log_->info(GPL,
             29,
             "{:21} {:7.3f} * {:6.3f} um",
             "Bin size (W * H):",
             block->dbuToMicrons(binSizeX_),
             block->dbuToMicrons(binSizeY_));

  // initialize 1D coordinate bounds for fast L1-cached coordinate lookups
  binLx_.resize(binCntX_);
  binUx_.resize(binCntX_);
  for (int idxX = 0; idxX < binCntX_; ++idxX) {
    binLx_[idxX] = lx_ + std::lround(idxX * binSizeX_);
    binUx_[idxX] = lx_ + std::lround((idxX + 1) * binSizeX_);
  }
  binLy_.resize(binCntY_);
  binUy_.resize(binCntY_);
  for (int idxY = 0; idxY < binCntY_; ++idxY) {
    binLy_[idxY] = ly_ + std::lround(idxY * binSizeY_);
    binUy_[idxY] = ly_ + std::lround((idxY + 1) * binSizeY_);
  }

  // initialize bins_ vector
  bins_.resize(binCntX_ * (size_t) binCntY_);
  Kokkos::parallel_for(
      "gpl::initBins", HostRange(kokkos_ctx.space, 0, binCntY_), [&](int idxY) {
        const int bin_ly = binLy_[idxY];
        const int bin_uy = binUy_[idxY];
        for (int idxX = 0; idxX < binCntX_; ++idxX) {
          const int bin_lx = binLx_[idxX];
          const int bin_ux = binUx_[idxX];
          const int bin_index = (idxY * binCntX_) + idxX;
          bins_[bin_index]
              = Bin(idxX, idxY, bin_lx, bin_ly, bin_ux, bin_uy, targetDensity_);
          auto& bin = bins_[bin_index];
          if (bin.dx() < 0 || bin.dy() < 0) {
            log_->warn(
                GPL,
                34,
                "Bin (center: {},{}, index: {}) has negative size: {}, {}",
                bin.cx(),
                bin.cy(),
                bin_index,
                bin.dx(),
                bin.dy());
          }
        }
      });

  log_->info(GPL, 30, "Number of bins:             {:10}", bins_.size());

  // only initialized once
  updateBinsNonPlaceArea();
}

void BinGrid::updateBinsNonPlaceArea()
{
  for (auto& bin : bins_) {
    bin.setNonPlaceAreaBinormal(0);
    bin.setNonPlaceArea(0);
  }

  using Polygon90Set = boost::polygon::polygon_90_set_data<int>;
  using BoostRect = boost::polygon::rectangle_data<int>;
  using boost::polygon::operators::operator+=;
  using boost::polygon::operators::operator&=;

  // For each bin, collect indices of non-place instances whose bbox
  // overlaps it. The per-bin geometric union (which dedupes overlapping
  // fixed macros / blockages) only depends on those instances, so we
  // avoid copying a full design-wide polygon set per bin.
  const auto& non_place_insts = pb_->nonPlaceInsts();
  std::vector<std::vector<int>> bin_insts(bins_.size());
  for (size_t i = 0; i < non_place_insts.size(); ++i) {
    const Instance* inst = non_place_insts[i];
    if (inst->lx() >= inst->ux() || inst->ly() >= inst->uy()) {
      continue;
    }
    std::pair<int, int> pairX = getMinMaxIdxX(inst);
    std::pair<int, int> pairY = getMinMaxIdxY(inst);
    for (int y = pairY.first; y < pairY.second; y++) {
      for (int x = pairX.first; x < pairX.second; x++) {
        bin_insts[y * binCntX_ + x].push_back(static_cast<int>(i));
      }
    }
  }

  // Per-bin geometric union area (deduplicated across overlapping
  // fixed instances). Drives non_place_area_ and the cap below.
  std::vector<int64_t> unionArea(bins_.size(), 0);
  for (size_t i = 0; i < bins_.size(); ++i) {
    const auto& touching = bin_insts[i];
    if (touching.empty()) {
      continue;
    }
    Bin& bin = bins_[i];
    if (touching.size() == 1) {
      // Single instance: union == clipped overlap, skip Boost.Polygon.
      const Instance* inst = non_place_insts[touching.front()];
      const int rectLx = std::max(bin.lx(), inst->lx());
      const int rectLy = std::max(bin.ly(), inst->ly());
      const int rectUx = std::min(bin.ux(), inst->ux());
      const int rectUy = std::min(bin.uy(), inst->uy());
      if (rectLx < rectUx && rectLy < rectUy) {
        unionArea[i] = static_cast<int64_t>(rectUx - rectLx)
                       * static_cast<int64_t>(rectUy - rectLy);
      }
    } else {
      Polygon90Set local_set;
      for (int idx : touching) {
        const Instance* inst = non_place_insts[idx];
        local_set += BoostRect(inst->lx(), inst->ly(), inst->ux(), inst->uy());
      }
      local_set &= BoostRect(bin.lx(), bin.ly(), bin.ux(), bin.uy());
      unionArea[i] = boost::polygon::area(local_set);
    }
    // Note that nonPlaceArea should have scale-down with target
    // density. See MS-replace paper.
    bin.setNonPlaceArea(
        static_cast<int64_t>(unionArea[i] * bin.getTargetDensity()));
  }

  // Per-macro Gaussian smoothing in getOverlapAreaBinormal spreads density
  // around the macro center; preserve that for non-overlapping cases
  // by accumulating per-instance, then clamp at union-area * 1.10
  // (the same headroom getOverlapAreaBinormal allows for a single macro) so
  // overlapping macros cannot exceed a single-macro contribution.
  const int dbu_per_micron
      = pb_->db()->getChip()->getBlock()->getDbUnitsPerMicron();
  std::vector<int64_t> nonPlaceAreaRaw(bins_.size(), 0);
  for (auto& inst : pb_->nonPlaceInsts()) {
    std::pair<int, int> pairX = getMinMaxIdxX(inst);
    std::pair<int, int> pairY = getMinMaxIdxY(inst);
    for (int y = pairY.first; y < pairY.second; y++) {
      for (int x = pairX.first; x < pairX.second; x++) {
        Bin& bin = bins_[y * binCntX_ + x];
        nonPlaceAreaRaw[y * binCntX_ + x]
            += getOverlapAreaBinormal(&bin, inst, dbu_per_micron);
      }
    }
  }
  for (size_t i = 0; i < bins_.size(); ++i) {
    if (nonPlaceAreaRaw[i] == 0) {
      continue;
    }
    bins_[i].addNonPlaceAreaBinormal(
        static_cast<int64_t>(nonPlaceAreaRaw[i] * bins_[i].getTargetDensity()));
  }
  for (size_t i = 0; i < bins_.size(); ++i) {
    if (bin_insts[i].empty()) {
      continue;
    }
    Bin& bin = bins_[i];
    const int64_t cap
        = static_cast<int64_t>(unionArea[i] * bin.getTargetDensity() * 1.10f);
    if (bin.getNonPlaceAreaBinormal() > cap) {
      bin.setNonPlaceAreaBinormal(cap);
    }
  }
}

static inline float getOverlap1D(int bin_l, int bin_u, int cell_l, int cell_u)
{
  const int l = std::max(bin_l, cell_l);
  const int u = std::min(bin_u, cell_u);
  return static_cast<float>(std::max(0, u - l));
}

namespace {

// Stack-allocated 16x16 2D direct-mapped write-combining cache (4 KB in L1d).
//
// Maps 2D bin coordinates (x, y >= 0) to a wrap-around tile slot:
//   slot = (y % 16) * 16 + (x % 16)
// This 2D tile layout ensures:
//   1. Any cell overlapping up to 16x16 bins never collides with itself.
//   2. Spatially nearby cells and dense hotspots coalesce in L1 cache before
//      evicting to shared `bins_` via relaxed atomic fetch_add.
struct TileWriteCombiner
{
  static constexpr uint32_t kTileDim = 16;
  static_assert((kTileDim & (kTileDim - 1)) == 0,
                "kTileDim must be a power of 2");
  static constexpr uint32_t kCoordMask = kTileDim - 1;
  static constexpr size_t kNumSlots
      = static_cast<size_t>(kTileDim) * kTileDim;  // 256 slots = 4 KB

  struct Slot
  {
    int32_t bin_idx = -1;
    int64_t area = 0;
  };

  Slot slots[kNumSlots];

  template <typename FlushFn>
  void add(int x, int y, int bin_idx, int64_t area, FlushFn&& flush_fn)
  {
    if (area == 0) {
      return;
    }
    // Wrap 2D bin coordinates (x, y >= 0) into the 16x16 tile:
    // `(coord & kCoordMask)` computes `coord % kTileDim` in a single bit-AND
    // without signed-integer modulo fixup instructions.
    const uint32_t ux = static_cast<uint32_t>(x);
    const uint32_t uy = static_cast<uint32_t>(y);
    const uint32_t slot_idx = (uy & kCoordMask) * kTileDim + (ux & kCoordMask);
    Slot& slot = slots[slot_idx];
    if (slot.bin_idx == bin_idx) {
      slot.area += area;
      return;
    }
    if (slot.bin_idx >= 0) {
      flush_fn(slot.bin_idx, slot.area);
    }
    slot.bin_idx = bin_idx;
    slot.area = area;
  }

  template <typename FlushFn>
  void flush(FlushFn&& flush_fn) const
  {
    for (const Slot& slot : slots) {
      if (slot.bin_idx >= 0) {
        flush_fn(slot.bin_idx, slot.area);
      }
    }
  }
};

}  // namespace

// In-place density scatter using 1D L1-cached bin bounds (binLx_/binLy_) and a
// stack TileWriteCombiner per chunk of kScatterChunk cells.
//
// Avoids allocating O(threads * bins) scratch buffers (which spill L3 cache and
// incur a costly O(threads * bins) reduction pass on large grids). Because each
// overlap area is truncated to int64_t before accumulation, partial sums are
// associative and commutative — giving bit-identical results at any thread
// count.
void BinGrid::scatterDensityAreaInPlace(const std::vector<GCellHandle>& cells,
                                        const KokkosContext& kokkos_ctx)
{
  auto scatter_cell
      = [this](const GCell* cell, auto&& add_inst, auto&& add_filler) {
          const bool is_inst = cell->isInstance();
          const bool is_filler = !is_inst && cell->isFiller();
          if (!is_inst && !is_filler) {
            return;
          }
          const bool macro = is_inst && cell->isMacroInstance();
          if (is_inst && !macro && !cell->isStdInstance()) {
            return;
          }

          const std::pair<int, int> pairX = getDensityMinMaxIdxX(cell);
          const std::pair<int, int> pairY = getDensityMinMaxIdxY(cell);
          const int c_dLx = cell->dLx();
          const int c_dUx = cell->dUx();
          const int c_dLy = cell->dLy();
          const int c_dUy = cell->dUy();
          const float smoothing_scale = cell->getSmoothingScale();

          for (int y = pairY.first; y < pairY.second; ++y) {
            const float dy = getOverlap1D(binLy_[y], binUy_[y], c_dLy, c_dUy);
            if (dy == 0.0f) {
              continue;
            }
            const int row_offset = y * binCntX_;
            for (int x = pairX.first; x < pairX.second; ++x) {
              const float dx = getOverlap1D(binLx_[x], binUx_[x], c_dLx, c_dUx);
              float area = (dx * dy) * smoothing_scale;
              const int bin_idx = row_offset + x;
              if (is_inst) {
                if (macro) {
                  area *= bins_[bin_idx].getTargetDensity();
                }
                add_inst(x, y, bin_idx, static_cast<int64_t>(area));
              } else {
                add_filler(x, y, bin_idx, static_cast<int64_t>(area));
              }
            }
          }
        };

  auto flush_inst = [this](int bin_idx, int64_t area) {
    bins_[bin_idx].atomicAddInstPlacedArea(area);
  };
  auto flush_filler = [this](int bin_idx, int64_t area) {
    bins_[bin_idx].atomicAddFillerArea(area);
  };

  // One combiner pair per chunk stands in for OpenMP's per-thread state; the
  // dynamic schedule balances chunks holding macros against std-cell chunks.
  constexpr std::size_t kScatterChunk = 1024;
  const std::size_t num_chunks
      = (cells.size() + kScatterChunk - 1) / kScatterChunk;
  Kokkos::parallel_for(
      "gpl::scatterDensityArea",
      Kokkos::RangePolicy<Kokkos::DefaultHostExecutionSpace,
                          Kokkos::IndexType<std::size_t>,
                          Kokkos::Schedule<Kokkos::Dynamic>>(
          kokkos_ctx.space, 0, num_chunks),
      [&](const std::size_t chunk) {
        TileWriteCombiner inst_cache;
        TileWriteCombiner filler_cache;
        const std::size_t begin = chunk * kScatterChunk;
        const std::size_t end = std::min(begin + kScatterChunk, cells.size());
        for (std::size_t index = begin; index < end; ++index) {
          scatter_cell(
              cells[index],
              [&](int x, int y, int bin_idx, int64_t area) {
                inst_cache.add(x, y, bin_idx, area, flush_inst);
              },
              [&](int x, int y, int bin_idx, int64_t area) {
                filler_cache.add(x, y, bin_idx, area, flush_filler);
              });
        }
        inst_cache.flush(flush_inst);
        filler_cache.flush(flush_filler);
      });
}

// Core Part
void BinGrid::updateBinsGCellDensityArea(const std::vector<GCellHandle>& cells,
                                         const KokkosContext& kokkos_ctx)
{
  // clear the Bin-area info
  Kokkos::parallel_for("gpl::clearBinDensityArea",
                       HostRange(kokkos_ctx.space, 0, bins_.size()),
                       [&](std::size_t index) {
                         bins_[index].setInstPlacedArea(0);
                         bins_[index].setFillerArea(0);
                       });

  // A single scatter implementation for every case, threaded or not and with
  // or without the GPU build, so that every existing test exercises the code
  // that threaded runs use.
  scatterDensityAreaInPlace(cells, kokkos_ctx);

  odb::dbBlock* block = pb_->db()->getChip()->getBlock();
  sum_overflow_area_binormal_ = 0;
  sum_overflow_area_ = 0;
  // update density and overflowArea
  // for nesterov use and FFT library
  overflowAreas_.resize(bins_.size());
  overflowAreasUnscaled_.resize(bins_.size());
  Kokkos::parallel_for(
      "gpl::updateBinDensity",
      HostRange(kokkos_ctx.space, 0, bins_.size()),
      [&](std::size_t index) {
        auto it = bins_.begin() + index;
        Bin& bin = *it;  // Host iteration over the placement data

        int64_t bin_area = bin.getBinArea();
        const float scaled_bin_area = bin_area * bin.getTargetDensity();
        bin.setDensity((static_cast<float>(bin.getInstPlacedArea())
                        + static_cast<float>(bin.getFillerArea())
                        + static_cast<float>(bin.getNonPlaceAreaBinormal()))
                       / scaled_bin_area);

        const float overflow_area_binormal
            = std::max(0.0f,
                       static_cast<float>(bin.getInstPlacedArea())
                           + static_cast<float>(bin.getNonPlaceAreaBinormal())
                           - scaled_bin_area);
        overflowAreas_[index] = overflow_area_binormal;

        const float overflow_area = std::max(
            0.0f,
            static_cast<float>(bin.getInstPlacedArea())
                + static_cast<float>(bin.getNonPlaceArea()) - scaled_bin_area);
        overflowAreasUnscaled_[index] = overflow_area;
        if (overflow_area > 0) {
          debugPrint(log_,
                     GPL,
                     "overflow",
                     1,
                     "overflow:{}, bin:{},{}",
                     block->dbuAreaToMicrons(overflow_area),
                     block->dbuToMicrons(bin.lx()),
                     block->dbuToMicrons(bin.ly()));
          debugPrint(log_,
                     GPL,
                     "overflow",
                     1,
                     "binArea:{}, scaledBinArea:{}",
                     block->dbuAreaToMicrons(bin_area),
                     block->dbuAreaToMicrons(scaled_bin_area));
          debugPrint(log_,
                     GPL,
                     "overflow",
                     1,
                     "bin.getInstPlacedArea():{}, bin.getNonPlaceArea():{}",
                     block->dbuAreaToMicrons(bin.getInstPlacedArea()),
                     block->dbuAreaToMicrons(bin.getNonPlaceArea()));
        }
      });
  for (float overflow_area_binormal : overflowAreas_) {
    sum_overflow_area_binormal_ += overflow_area_binormal;
  }
  for (float overflow_area : overflowAreasUnscaled_) {
    sum_overflow_area_ += overflow_area;
  }
}

std::pair<int, int> BinGrid::getMinMaxIdxX(const Instance* inst) const
{
  int lowerIdx = (inst->lx() - lx()) / binSizeX_;
  int upperIdx = std::ceil((inst->ux() - lx()) / binSizeX_);

  return std::make_pair(std::max(lowerIdx, 0), std::min(upperIdx, binCntX_));
}

std::pair<int, int> BinGrid::getMinMaxIdxY(const Instance* inst) const
{
  int lowerIdx = (inst->ly() - ly()) / binSizeY_;
  int upperIdx = std::ceil((inst->uy() - ly()) / binSizeY_);

  return std::make_pair(std::max(lowerIdx, 0), std::min(upperIdx, binCntY_));
}

////////////////////////////////////////////////
// NesterovBaseVars
NesterovBaseVars::NesterovBaseVars(const PlaceOptions& options)
    : isSetBinCnt(options.binGridCntX != 0 && options.binGridCntY != 0),
      useUniformTargetDensity(options.uniformTargetDensityMode),
      placeIosMode(options.placeIosMode),
      targetDensity(options.density),
      binCntX(isSetBinCnt ? options.binGridCntX : 0),
      binCntY(isSetBinCnt ? options.binGridCntY : 0),
      minPhiCoef(options.minPhiCoef),
      maxPhiCoef(options.maxPhiCoef),
      initialPlacePerturbationSeed(options.initialPlacePerturbationSeed),
      initialPlacePerturbationDist(options.initialPlacePerturbationDist)
{
}

////////////////////////////////////////////////
// NesterovPlaceVars
NesterovPlaceVars::NesterovPlaceVars(const PlaceOptions& options,
                                     int64_t design_hpwl)
    : maxNesterovIter(options.nesterovPlaceMaxIter),
      initDensityPenalty(options.initDensityPenaltyFactor),
      initWireLengthCoef(options.initWireLengthCoef),
      targetOverflow(options.overflow),
      referenceHpwl(options.referenceHpwl > 0
                        ? options.referenceHpwl
                        : std::max(kReferenceHpwlFloor,
                                   kReferenceHpwlFraction
                                       * static_cast<float>(design_hpwl))),
      keepResizeBelowOverflow(options.keepResizeBelowOverflow),
      timingDrivenMode(options.timingDrivenMode),
      timingDrivenRepairTiming(options.timingDrivenRepairTiming),
      timingDrivenRepairTnsEndPercent(options.timingDrivenRepairTnsEndPercent),
      powerDrivenClockLeafOverflows(options.powerDrivenClockLeafOverflows),
      routability_driven_mode(options.routabilityDrivenMode),
      disableRevertIfDiverge(options.disableRevertIfDiverge),
      routabilityInflationOverflows(options.routabilityInflationOverflows),
      routabilityMaxInflationStep(options.routabilityMaxInflationStep)
{
}

////////////////////////////////////////////////
// NesterovBaseCommon
///////////////////////////////////////////////

NesterovBaseCommon::NesterovBaseCommon(
    NesterovBaseVars nbVars,
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    std::shared_ptr<PlacerBaseCommon> pbc,
    utl::Logger* log,
    int num_threads,
    const Clusters& clusters)
    : nbVars_(nbVars),
      kokkos_context_(
          std::make_unique<KokkosContext>(hostExecutionSpace(log, num_threads)))
{
  // hpwl_backend_ and device_state_ are constructed at the end of this ctor
  // body, after gCellStor_ / gPinStor_ / gNetStor_ are populated — the GPU
  // backend needs the device state, and the device state initializer reads
  // those storage vectors.
  pbc_ = std::move(pbc);
  log_ = log;
  delta_area_ = 0;
  new_gcells_count_ = 0;
  deleted_gcells_count_ = 0;

  // gCellStor init
  gCellStor_.reserve(pbc_->placeInsts().size());

  std::unordered_set<Instance*> in_cluster;
  for (const Cluster& cluster : clusters) {
    std::vector<Instance*> insts;
    for (odb::dbInst* db_inst : cluster) {
      Instance* inst = pbc_->dbToPb(db_inst);
      in_cluster.insert(inst);
      insts.emplace_back(inst);
    }
    gCellStor_.emplace_back(insts);
  }

  for (Instance* inst : pbc_->placeInsts()) {
    if (in_cluster.find(inst) == in_cluster.end()) {
      gCellStor_.emplace_back(inst);
    }
  }

  // Instance extension from pin density done in placerBase construction
  if (log_->debugCheck(GPL, "extendPinDensity", 1)) {
    reportInstanceExtensionByPinDensity();
  }

  // TODO:
  // at this moment, GNet and GPin is equal to
  // Net and Pin

  // gPinStor init
  gPinStor_.reserve(pbc_->getPins().size());
  for (auto& pin : pbc_->getPins()) {
    GPin myGPin(pin);
    gPinStor_.push_back(myGPin);
  }

  // gNetStor init
  gNetStor_.reserve(pbc_->getNets().size());
  for (auto& net : pbc_->getNets()) {
    GNet myGNet(net);
    gNetStor_.push_back(myGNet);
  }

  // gCell ptr init
  nbc_gcells_.reserve(gCellStor_.size());
  for (auto& gCell : gCellStor_) {
    if (!gCell.isInstance()) {
      continue;
    }
    nbc_gcells_.push_back(&gCell);
    for (Instance* inst : gCell.insts()) {
      gCellMap_[inst] = &gCell;
      db_inst_to_nbc_index_map_[inst->dbInst()] = &gCell - gCellStor_.data();
    }
  }

  // gPin ptr init
  gPinMap_.reserve(gPinStor_.size());
  db_iterm_to_index_map_.reserve(gPinStor_.size());
  gPins_.reserve(gPinStor_.size());
  for (size_t i = 0; i < gPinStor_.size(); ++i) {
    GPin& gPin = gPinStor_[i];
    gPins_.push_back(&gPin);
    gPinMap_[gPin.getPbPin()] = &gPin;
    if (gPin.getPbPin()->isITerm()) {
      db_iterm_to_index_map_[gPin.getPbPin()->getDbITerm()] = i;
    } else if (gPin.getPbPin()->isBTerm()) {
      db_bterm_to_index_map_[gPin.getPbPin()->getDbBTerm()] = i;
    } else {
      debugPrint(log_, GPL, "callbacks", 1, "gPin neither bterm or iterm!");
    }
  }

  // gNet ptr init
  gNets_.reserve(gNetStor_.size());
  gNetMap_.reserve(gNetStor_.size());
  db_net_to_index_map_.reserve(gNetStor_.size());
  for (size_t i = 0; i < gNetStor_.size(); ++i) {
    GNet& gNet = gNetStor_[i];
    gNets_.push_back(&gNet);
    gNetMap_[gNet.getPbNet()] = &gNet;
    db_net_to_index_map_[gNet.getPbNet()->getDbNet()] = i;
  }

  // gCellStor_'s pins_ fill
  const auto& kokkos_ctx = getKokkosContext();
  Kokkos::parallel_for("gpl::connectCellPins",
                       HostRange(kokkos_ctx.space, 0, gCellStor_.size()),
                       [&](std::size_t index) {
                         auto it = gCellStor_.begin() + index;
                         auto& gCell
                             = *it;  // Host iteration over the placement data

                         if (gCell.isFiller()) {
                           return;
                         }

                         for (Instance* inst : gCell.insts()) {
                           for (auto& pin : inst->getPins()) {
                             gCell.addGPin(pbToNb(pin));
                           }
                         }
                       });

  // gPinStor_' GNet and GCell fill
  Kokkos::parallel_for("gpl::connectPins",
                       HostRange(kokkos_ctx.space, 0, gPinStor_.size()),
                       [&](std::size_t index) {
                         auto it = gPinStor_.begin() + index;
                         auto& gPin
                             = *it;  // Host iteration over the placement data

                         gPin.setGCell(pbToNb(gPin.getPbPin()->getInstance()));
                         gPin.setGNet(pbToNb(gPin.getPbPin()->getNet()));
                       });

  // gNetStor_'s GPin fill
  Kokkos::parallel_for("gpl::connectNetPins",
                       HostRange(kokkos_ctx.space, 0, gNetStor_.size()),
                       [&](std::size_t index) {
                         auto it = gNetStor_.begin() + index;
                         auto& gNet
                             = *it;  // Host iteration over the placement data

                         for (auto& pin : gNet.getPbNet()->getPins()) {
                           gNet.addGPin(pbToNb(pin));
                         }
                       });

  refreshWireLengthPreconditioners();

  // Construct the device-side coordinate pool (instance coords, per-pin
  // offsets, net→pin CSR) only when the GPU path is selected at run time.
  // The HPWL backend factory then takes a pointer to it; the GPU backend
  // borrows the pool, the CPU backend ignores it.
#ifdef ENABLE_GPU
  if (gpuEnabled()) {
    device_state_
        = std::make_unique<DeviceState>(gCellStor_, gPinStor_, gNetStor_);
  }
#endif
  BackendContext nbc_ctx;
  nbc_ctx.nbc = this;
  nbc_ctx.device_state = device_state_.get();
  nbc_ctx.place_ios_mode = nbVars_.placeIosMode;
  hpwl_backend_ = makeHpwlBackend(nbc_ctx);
  debugPrint(log_, GPL, "init", 1, "HPWL backend: {}", hpwl_backend_->name());

  // WA wirelength gradient dispatcher. Same factory pattern as
  // hpwl_backend_; routes through device_state_ on the GPU path.
  wl_grad_backend_ = makeWirelengthGradientBackend(nbc_ctx);
  debugPrint(log_,
             GPL,
             "init",
             1,
             "WA wirelength gradient backend: {}",
             wl_grad_backend_->name());
}

GCell* NesterovBaseCommon::pbToNb(Instance* inst) const
{
  auto gcPtr = gCellMap_.find(inst);
  return (gcPtr == gCellMap_.end()) ? nullptr : gcPtr->second;
}

GPin* NesterovBaseCommon::pbToNb(Pin* pin) const
{
  auto gpPtr = gPinMap_.find(pin);
  return (gpPtr == gPinMap_.end()) ? nullptr : gpPtr->second;
}

GNet* NesterovBaseCommon::pbToNb(Net* net) const
{
  auto gnPtr = gNetMap_.find(net);
  return (gnPtr == gNetMap_.end()) ? nullptr : gnPtr->second;
}

GCell* NesterovBaseCommon::dbToNb(odb::dbInst* inst) const
{
  Instance* pbInst = pbc_->dbToPb(inst);
  return pbToNb(pbInst);
}

GPin* NesterovBaseCommon::dbToNb(odb::dbITerm* pin) const
{
  Pin* pbPin = pbc_->dbToPb(pin);
  return pbToNb(pbPin);
}

GPin* NesterovBaseCommon::dbToNb(odb::dbBTerm* pin) const
{
  Pin* pbPin = pbc_->dbToPb(pin);
  return pbToNb(pbPin);
}

GNet* NesterovBaseCommon::dbToNb(odb::dbNet* net) const
{
  Net* pbNet = pbc_->dbToPb(net);
  return pbToNb(pbNet);
}

//
// WA force cals - wlCoeffX / wlCoeffY
//
// * Note that wlCoeffX and wlCoeffY is 1/gamma
// in ePlace paper.
//
// _native runs these loops in Kokkos's host execution space. The public
// updateWireLengthForceWA dispatcher lives in wirelengthGradient.cpp and uses
// wl_grad_backend_ (CPU or GPU). CpuWirelengthGradientBackend calls into
// this method.
void NesterovBaseCommon::updateWireLengthForceWA_native(float wlCoeffX,
                                                        float wlCoeffY)
{
  invalidatePinGradients();
  // clear all WA variables.
  const auto& kokkos_ctx = getKokkosContext();
  Kokkos::parallel_for("gpl::clearPinWirelength",
                       HostRange(kokkos_ctx.space, 0, gPinStor_.size()),
                       [&](std::size_t index) {
                         auto gPin = gPinStor_.begin() + index;
                         // Host iteration over the placement data
                         gPin->clearWaVars();
                       });

  // If checks are very expensive, so short circuit them if debug is not enabled
  bool debug_enabled = log_->debugCheck(GPL, "wlUpdateWA", 1);
  Kokkos::parallel_for(
      "gpl::updateWirelengthForce",
      HostRange(kokkos_ctx.space, 0, gNetStor_.size()),
      [&](std::size_t index) {
        auto gNet = gNetStor_.begin() + index;
        // Host iteration over the placement data

        gNet->clearWaVars();
        gNet->updateBox();

        for (auto& gPin : gNet->getGPins()) {
          // The WA terms are shift invariant:
          //
          //   Sum(x_i * exp(x_i))    Sum(x_i * exp(x_i - C))
          //   -----------------    = -----------------
          //   Sum(exp(x_i))          Sum(exp(x_i - C))
          //
          // So we shift to keep the exponential from overflowing
          float expMinX = (gNet->lx() - gPin->cx()) * wlCoeffX;
          float expMaxX = (gPin->cx() - gNet->ux()) * wlCoeffX;
          float expMinY = (gNet->ly() - gPin->cy()) * wlCoeffY;
          float expMaxY = (gPin->cy() - gNet->uy()) * wlCoeffY;

          // min x
          if (expMinX > NesterovBaseVars::minWireLengthForceBar) {
            gPin->setMinExpSumX(fastExp(expMinX));
            gNet->addWaExpMinSumX(gPin->minExpSumX());
            gNet->addWaXExpMinSumX(gPin->cx() * gPin->minExpSumX());
            if (debug_enabled && gPin->getGCell()
                && gPin->getGCell()->isInstance()) {
              debugPrint(log_,
                         GPL,
                         "wlUpdateWA",
                         1,
                         "MinX updated: {} {:g}",
                         gPin->getGCell()->getName(),
                         gPin->minExpSumX());
            }
          }

          // max x
          if (expMaxX > NesterovBaseVars::minWireLengthForceBar) {
            gPin->setMaxExpSumX(fastExp(expMaxX));
            gNet->addWaExpMaxSumX(gPin->maxExpSumX());
            gNet->addWaXExpMaxSumX(gPin->cx() * gPin->maxExpSumX());
            if (debug_enabled && gPin->getGCell()
                && gPin->getGCell()->isInstance()) {
              debugPrint(log_,
                         GPL,
                         "wlUpdateWA",
                         1,
                         "MaxX updated: {} {:g}",
                         gPin->getGCell()->getName(),
                         gPin->maxExpSumX());
            }
          }

          // min y
          if (expMinY > NesterovBaseVars::minWireLengthForceBar) {
            gPin->setMinExpSumY(fastExp(expMinY));
            gNet->addWaExpMinSumY(gPin->minExpSumY());
            gNet->addWaYExpMinSumY(gPin->cy() * gPin->minExpSumY());
            if (debug_enabled && gPin->getGCell()
                && gPin->getGCell()->isInstance()) {
              debugPrint(log_,
                         GPL,
                         "wlUpdateWA",
                         1,
                         "MinY updated: {} {:g}",
                         gPin->getGCell()->getName(),
                         gPin->minExpSumY());
            }
          }

          // max y
          if (expMaxY > NesterovBaseVars::minWireLengthForceBar) {
            gPin->setMaxExpSumY(fastExp(expMaxY));
            gNet->addWaExpMaxSumY(gPin->maxExpSumY());
            gNet->addWaYExpMaxSumY(gPin->cy() * gPin->maxExpSumY());
            if (debug_enabled && gPin->getGCell()
                && gPin->getGCell()->isInstance()) {
              debugPrint(log_,
                         GPL,
                         "wlUpdateWA",
                         1,
                         "MaxY updated: {} {:g}",
                         gPin->getGCell()->getName(),
                         gPin->maxExpSumY());
            }
          }
        }
      });

  // For power-driven virtual clock leaf nets
  updateVirtualClockLeafNetForceWA(wlCoeffX, wlCoeffY);
}

void NesterovBaseCommon::setVirtualClockLeafNets(
    std::vector<VirtualClockLeafNet> nets)
{
  virtual_clock_leaf_nets_ = std::move(nets);
  virtual_clock_leaf_net_grads_.assign(gCellStor_.size(), FloatPoint());
}

void NesterovBaseCommon::clearVirtualClockLeafNets()
{
  virtual_clock_leaf_nets_.clear();
  virtual_clock_leaf_net_grads_.clear();
}

static void waAxisGradients(const std::vector<float>& pos,
                            const float coef,
                            const float bar,
                            std::vector<float>& min_exp,
                            std::vector<float>& max_exp,
                            std::vector<float>& grads)
{
  const auto [lo, hi] = std::ranges::minmax_element(pos);
  const float min_pos = *lo;
  const float max_pos = *hi;
  const size_t n = pos.size();
  min_exp.assign(n, 0);
  max_exp.assign(n, 0);
  float min_sum = 0, pos_min_sum = 0, max_sum = 0, pos_max_sum = 0;
  for (size_t i = 0; i < n; i++) {
    const float exp_min = (min_pos - pos[i]) * coef;
    const float exp_max = (pos[i] - max_pos) * coef;
    if (exp_min > bar) {
      min_exp[i] = fastExp(exp_min);
      min_sum += min_exp[i];
      pos_min_sum += pos[i] * min_exp[i];
    }
    if (exp_max > bar) {
      max_exp[i] = fastExp(exp_max);
      max_sum += max_exp[i];
      pos_max_sum += pos[i] * max_exp[i];
    }
  }
  grads.resize(n);
  for (size_t i = 0; i < n; i++) {
    float grad_min = 0, grad_max = 0;
    if (min_exp[i] > 0) {
      grad_min = (min_sum * (min_exp[i] * (1.0 - coef * pos[i]))
                  + coef * min_exp[i] * pos_min_sum)
                 / (min_sum * min_sum);
    }
    if (max_exp[i] > 0) {
      grad_max = (max_sum * (max_exp[i] * (1.0 + coef * pos[i]))
                  - coef * max_exp[i] * pos_max_sum)
                 / (max_sum * max_sum);
    }
    grads[i] = grad_min - grad_max;
  }
}

void NesterovBaseCommon::updateVirtualClockLeafNetForceWA(float wlCoeffX,
                                                          float wlCoeffY)
{
  if (virtual_clock_leaf_nets_.empty()) {
    return;
  }
  std::ranges::fill(virtual_clock_leaf_net_grads_, FloatPoint());
  const float bar = NesterovBaseVars::minWireLengthForceBar;
  std::vector<float> xs, ys, grad_x, grad_y, min_exp, max_exp;
  for (const VirtualClockLeafNet& net : virtual_clock_leaf_nets_) {
    xs.clear();
    ys.clear();
    for (const GPin* gPin : net.pins) {
      xs.push_back(gPin->cx());
      ys.push_back(gPin->cy());
    }
    waAxisGradients(xs, wlCoeffX, bar, min_exp, max_exp, grad_x);
    waAxisGradients(ys, wlCoeffY, bar, min_exp, max_exp, grad_y);
    for (size_t i = 0; i < net.pins.size(); i++) {
      FloatPoint& grad = virtual_clock_leaf_net_grads_[getGCellIndex(
          net.pins[i]->getGCell())];
      grad.x += net.weight * grad_x[i];
      grad.y += net.weight * grad_y[i];
    }
  }
}

void NesterovBaseCommon::reportGCellIndexOutOfBounds(size_t index) const
{
  log_->error(utl::GPL,
              316,
              "getGCell: index {} out of bounds (gCellStor_.size() = {}).",
              index,
              gCellStor_.size());
}

size_t NesterovBaseCommon::getGCellIndex(const GCell* gCell) const
{
  return std::distance(gCellStor_.data(), gCell);
}

// get x,y WA Gradient values with given GCell
FloatPoint NesterovBaseCommon::getWireLengthGradientWA(const GCell* gCell,
                                                       float wlCoeffX,
                                                       float wlCoeffY) const
{
  FloatPoint gradientPair;

  for (auto& gPin : gCell->gPins()) {
    auto tmpPair = getWireLengthGradientPinWA(gPin, wlCoeffX, wlCoeffY);

    debugPrint(log_,
               GPL,
               "getGradientWA",
               1,
               "wlPair: {:g} {:g}",
               tmpPair.x,
               tmpPair.y);

    // apply timing/custom net weight
    tmpPair.x *= gPin->getGNet()->getTotalWeight();
    tmpPair.y *= gPin->getGNet()->getTotalWeight();

    gradientPair.x += tmpPair.x;
    gradientPair.y += tmpPair.y;
  }

  if (!virtual_clock_leaf_net_grads_.empty() && gCell->isInstance()) {
    const FloatPoint& grad
        = virtual_clock_leaf_net_grads_[getGCellIndex(gCell)];
    gradientPair.x += grad.x;
    gradientPair.y += grad.y;
  }

  if (gCell->isInstance()) {
    debugPrint(log_,
               GPL,
               "getGradientWA",
               1,
               "{}, gradient: {:g} {:g}",
               gCell->getName(),
               gradientPair.x,
               gradientPair.y);
  }

  // return sum
  return gradientPair;
}

// get x,y WA Gradient values from GPin
// Please check the JingWei's Ph.D. thesis full paper,
// Equation (4.13)
//
// You can't understand the following function
// unless you read the (4.13) formula
FloatPoint NesterovBaseCommon::getWireLengthGradientPinWA(const GPin* gPin,
                                                          float wlCoeffX,
                                                          float wlCoeffY) const
{
  float gradientMinX = 0, gradientMinY = 0;
  float gradientMaxX = 0, gradientMaxY = 0;

  // min x
  if (gPin->hasMinExpSumX()) {
    // from Net.
    float waExpMinSumX = gPin->getGNet()->waExpMinSumX();
    float waXExpMinSumX = gPin->getGNet()->waXExpMinSumX();

    gradientMinX
        = (waExpMinSumX * (gPin->minExpSumX() * (1.0 - wlCoeffX * gPin->cx()))
           + wlCoeffX * gPin->minExpSumX() * waXExpMinSumX)
          / (waExpMinSumX * waExpMinSumX);
  }

  // max x
  if (gPin->hasMaxExpSumX()) {
    float waExpMaxSumX = gPin->getGNet()->waExpMaxSumX();
    float waXExpMaxSumX = gPin->getGNet()->waXExpMaxSumX();

    gradientMaxX
        = (waExpMaxSumX * (gPin->maxExpSumX() * (1.0 + wlCoeffX * gPin->cx()))
           - wlCoeffX * gPin->maxExpSumX() * waXExpMaxSumX)
          / (waExpMaxSumX * waExpMaxSumX);
  }

  // min y
  if (gPin->hasMinExpSumY()) {
    float waExpMinSumY = gPin->getGNet()->waExpMinSumY();
    float waYExpMinSumY = gPin->getGNet()->waYExpMinSumY();

    gradientMinY
        = (waExpMinSumY * (gPin->minExpSumY() * (1.0 - wlCoeffY * gPin->cy()))
           + wlCoeffY * gPin->minExpSumY() * waYExpMinSumY)
          / (waExpMinSumY * waExpMinSumY);
  }

  // max y
  if (gPin->hasMaxExpSumY()) {
    float waExpMaxSumY = gPin->getGNet()->waExpMaxSumY();
    float waYExpMaxSumY = gPin->getGNet()->waYExpMaxSumY();

    gradientMaxY
        = (waExpMaxSumY * (gPin->maxExpSumY() * (1.0 + wlCoeffY * gPin->cy()))
           - wlCoeffY * gPin->maxExpSumY() * waYExpMaxSumY)
          / (waExpMaxSumY * waExpMaxSumY);
  }

  debugPrint(log_,
             GPL,
             "getGradientWAPin",
             1,
             "{}, X[{:g} {:g}]  Y[{:g} {:g}]",
             gPin->getGCell()->getName(),
             gradientMinX,
             gradientMaxX,
             gradientMinY,
             gradientMaxY);

  return FloatPoint(gradientMinX - gradientMaxX, gradientMinY - gradientMaxY);
}

void NesterovBaseCommon::getWireLengthGradientsWA(
    const std::vector<GCellHandle>& gCells,
    std::vector<FloatPoint>& out,
    float wlCoeffX,
    float wlCoeffY)
{
  assert(out.size() == gCells.size());

  const auto& kokkos_ctx = getKokkosContext();

  if (needPinGradientsUpdate(wlCoeffX, wlCoeffY)) {
    const size_t num_pins = gPinStor_.size();
    if (pin_grads_.size() != num_pins) {
      pin_grads_.resize(num_pins);
    }

    Kokkos::parallel_for("gpl::wirelengthPinGradients",
                         HostRange(kokkos_ctx.space, 0, num_pins),
                         [&](const std::size_t p) {
                           const GPin& gPin = gPinStor_[p];
                           const GNet* gNet = gPin.getGNet();
                           if (!gNet) {
                             pin_grads_[p] = FloatPoint(0.0f, 0.0f);
                             return;
                           }

                           const FloatPoint grad = getWireLengthGradientPinWA(
                               &gPin, wlCoeffX, wlCoeffY);
                           const float weight = gNet->getTotalWeight();
                           pin_grads_[p]
                               = FloatPoint(grad.x * weight, grad.y * weight);
                         });

    if (any_io_homotopy_active_ && !io_homotopy_nets_.empty()) {
      applyIoHomotopyGradients(wlCoeffX, wlCoeffY);
    }

    pin_grads_valid_ = true;
    pin_grads_wl_coeff_x_ = wlCoeffX;
    pin_grads_wl_coeff_y_ = wlCoeffY;
  }

  const size_t num_gcells = gCells.size();
  Kokkos::parallel_for("gpl::wirelengthGradients",
                       HostRange(kokkos_ctx.space, 0, num_gcells),
                       [&](const std::size_t i) {
                         if (!gCells[i].isNesterovBaseCommon()) {
                           out[i] = FloatPoint();
                           return;
                         }
                         out[i] = getCachedWireLengthGradientWA(gCells[i]);
                       });

  if (log_->debugCheck(GPL, "getGradientWA", 1)) {
    for (size_t i = 0; i < num_gcells; ++i) {
      const GCell* gCell = gCells[i];
      if (gCell->isInstance()) {
        debugPrint(log_,
                   GPL,
                   "getGradientWA",
                   1,
                   "{}, gradient: {:g} {:g}",
                   gCell->getName(),
                   out[i].x,
                   out[i].y);
      }
    }
  }
}

FloatPoint NesterovBaseCommon::getWireLengthPreconditioner(
    const GCell* gCell) const
{
  const float precond = gCell->wireLengthPreconditioner();
  return FloatPoint(precond, precond);
}

void NesterovBaseCommon::registerIoHomotopyRegions(
    const std::vector<odb::dbGroup*>& groups)
{
  region_io_homotopy_alphas_.assign(groups.size(), 1.0f);
  group_to_region_idx_.clear();
  top_level_region_idx_.reset();
  any_io_homotopy_active_ = false;
  for (size_t r = 0; r < groups.size(); ++r) {
    if (groups[r] != nullptr) {
      group_to_region_idx_[groups[r]] = r;
    } else {
      top_level_region_idx_ = r;
    }
  }
}

bool NesterovBaseCommon::setRegionIoHomotopyAlpha(const size_t region_idx,
                                                  const float alpha,
                                                  const bool invalidate)
{
  if (region_idx >= region_io_homotopy_alphas_.size()) {
    return false;
  }
  if (region_io_homotopy_alphas_[region_idx] == alpha) {
    return false;
  }
  region_io_homotopy_alphas_[region_idx] = alpha;
  any_io_homotopy_active_ = std::ranges::any_of(
      region_io_homotopy_alphas_, [](float a) { return a < 1.0f; });
  if (invalidate) {
    invalidatePinGradients();
  }
  return true;
}

void NesterovBaseCommon::resetIoHomotopyAlphas()
{
  if (any_io_homotopy_active_) {
    std::ranges::fill(region_io_homotopy_alphas_, 1.0f);
    any_io_homotopy_active_ = false;
    invalidatePinGradients();
  }
}

float NesterovBaseCommon::netIoHomotopyAlpha(const GNet* gNet) const
{
  if (!any_io_homotopy_active_ || region_io_homotopy_alphas_.empty()) {
    return 1.0f;
  }
  if (region_io_homotopy_alphas_.size() == 1) {
    return region_io_homotopy_alphas_[0];
  }
  float alpha = 1.0f;
  for (const GPin* gPin : gNet->getGPins()) {
    if (gPin->isMovableIo()) {
      continue;
    }
    const GCell* gCell = gPin->getGCell();
    if (!gCell || !gCell->isInstance() || gCell->insts().empty()) {
      continue;
    }
    odb::dbGroup* group = gCell->insts()[0]->dbInst()->getGroup();
    const auto it = group_to_region_idx_.find(group);
    std::optional<size_t> region_idx;
    if (it != group_to_region_idx_.end()) {
      region_idx = it->second;
    } else if (group == nullptr) {
      region_idx = top_level_region_idx_;
    }
    if (region_idx && *region_idx < region_io_homotopy_alphas_.size()) {
      alpha = std::min(alpha, region_io_homotopy_alphas_[*region_idx]);
    }
  }
  return alpha;
}

FloatPoint NesterovBaseCommon::getCachedWireLengthGradientWA(
    const GCell* gCell) const
{
  const GPin* gPinStorBase = gPinStor_.data();
  float gx = 0.0f;
  float gy = 0.0f;
  for (const GPin* gPin : gCell->gPins()) {
    const size_t p = gPin - gPinStorBase;
    gx += pin_grads_[p].x;
    gy += pin_grads_[p].y;
  }
  if (!virtual_clock_leaf_net_grads_.empty() && gCell->isInstance()) {
    const FloatPoint& grad
        = virtual_clock_leaf_net_grads_[getGCellIndex(gCell)];
    gx += grad.x;
    gy += grad.y;
  }
  return FloatPoint(gx, gy);
}

bool NesterovBaseCommon::updateIoNetPinGradientsWA(
    const float wlCoeffX,
    const float wlCoeffY,
    const std::vector<const GNet*>& dirty_nets)
{
  if (needPinGradientsUpdate(wlCoeffX, wlCoeffY)) {
    return false;
  }
  const GPin* gPinStorBase = gPinStor_.data();
  const float min_bar = NesterovBaseVars::minWireLengthForceBar;
  const size_t num_nets = dirty_nets.size();
  const auto& kokkos_ctx = getKokkosContext();
  const std::size_t num_chunks = std::max<std::size_t>(
      1, std::min<std::size_t>(kokkos_ctx.space.concurrency(), num_nets));

  Kokkos::parallel_for(
      "gpl::updateIoNetPinGradientsWA",
      HostRange(kokkos_ctx.space, 0, num_chunks),
      [&](const std::size_t chunk) {
        const std::size_t begin = chunk * num_nets / num_chunks;
        const std::size_t end = (chunk + 1) * num_nets / num_chunks;
        std::vector<const GPin*> int_pins;
        std::vector<float> xs, ys, grad_x, grad_y, min_exp, max_exp;
        for (size_t idx = begin; idx < end; ++idx) {
          const GNet* gNet = dirty_nets[idx];
          if (gNet == nullptr || gNet->isDontCare()) {
            continue;
          }
          const auto& pins = gNet->getGPins();
          const float alpha = netIoHomotopyAlpha(gNet);
          const float total_weight = gNet->getTotalWeight();

          // Full-net WA gradient scaled by alpha.
          xs.clear();
          ys.clear();
          xs.reserve(pins.size());
          ys.reserve(pins.size());
          for (const GPin* gPin : pins) {
            xs.push_back(static_cast<float>(gPin->cx()));
            ys.push_back(static_cast<float>(gPin->cy()));
          }
          waAxisGradients(xs, wlCoeffX, min_bar, min_exp, max_exp, grad_x);
          waAxisGradients(ys, wlCoeffY, min_bar, min_exp, max_exp, grad_y);
          const float w_full = alpha * total_weight;
          int_pins.clear();
          for (size_t i = 0; i < pins.size(); ++i) {
            const size_t p = pins[i] - gPinStorBase;
            pin_grads_[p] = FloatPoint(w_full * grad_x[i], w_full * grad_y[i]);
            if (alpha < 1.0f && !pins[i]->isMovableIo()) {
              int_pins.push_back(pins[i]);
            }
          }

          // Internal-only WA gradient scaled by (1 - alpha).
          if (alpha < 1.0f && int_pins.size() >= 2) {
            xs.clear();
            ys.clear();
            for (const GPin* gPin : int_pins) {
              xs.push_back(static_cast<float>(gPin->cx()));
              ys.push_back(static_cast<float>(gPin->cy()));
            }
            waAxisGradients(xs, wlCoeffX, min_bar, min_exp, max_exp, grad_x);
            waAxisGradients(ys, wlCoeffY, min_bar, min_exp, max_exp, grad_y);
            const float w_int = (1.0f - alpha) * total_weight;
            for (size_t i = 0; i < int_pins.size(); ++i) {
              const size_t p = int_pins[i] - gPinStorBase;
              pin_grads_[p].x += w_int * grad_x[i];
              pin_grads_[p].y += w_int * grad_y[i];
            }
          }
        }
      });
  return true;
}

void NesterovBaseCommon::applyIoHomotopyGradients(const float wlCoeffX,
                                                  const float wlCoeffY)
{
  const GPin* gPinStorBase = gPinStor_.data();
  const float min_bar = NesterovBaseVars::minWireLengthForceBar;
  const size_t num_nets = io_homotopy_nets_.size();
  if (num_nets == 0) {
    return;
  }
  const auto& kokkos_ctx = getKokkosContext();
  const std::size_t num_chunks = std::max<std::size_t>(
      1, std::min<std::size_t>(kokkos_ctx.space.concurrency(), num_nets));

  Kokkos::parallel_for(
      "gpl::applyIoHomotopyGradients",
      HostRange(kokkos_ctx.space, 0, num_chunks),
      [&](const std::size_t chunk) {
        const std::size_t begin = chunk * num_nets / num_chunks;
        const std::size_t end = (chunk + 1) * num_nets / num_chunks;
        std::vector<const GPin*> int_pins;
        std::vector<float> xs, ys, grad_x, grad_y, min_exp, max_exp;
        for (size_t idx = begin; idx < end; ++idx) {
          const GNet* gNet = io_homotopy_nets_[idx];
          if (gNet == nullptr || gNet->isDontCare()) {
            continue;
          }
          const float alpha = netIoHomotopyAlpha(gNet);
          if (alpha >= 1.0f) {
            continue;
          }
          const float one_minus_alpha = 1.0f - alpha;
          int_pins.clear();
          for (const GPin* gPin : gNet->getGPins()) {
            const size_t p = gPin - gPinStorBase;
            pin_grads_[p].x *= alpha;
            pin_grads_[p].y *= alpha;
            if (!gPin->isMovableIo()) {
              int_pins.push_back(gPin);
            }
          }
          if (int_pins.size() < 2) {
            continue;
          }
          xs.clear();
          ys.clear();
          for (const GPin* gPin : int_pins) {
            xs.push_back(static_cast<float>(gPin->cx()));
            ys.push_back(static_cast<float>(gPin->cy()));
          }
          waAxisGradients(xs, wlCoeffX, min_bar, min_exp, max_exp, grad_x);
          waAxisGradients(ys, wlCoeffY, min_bar, min_exp, max_exp, grad_y);
          const float w = one_minus_alpha * gNet->getTotalWeight();
          for (size_t i = 0; i < int_pins.size(); ++i) {
            const size_t p = int_pins[i] - gPinStorBase;
            pin_grads_[p].x += w * grad_x[i];
            pin_grads_[p].y += w * grad_y[i];
          }
        }
      });
}

void NesterovBaseCommon::refreshWireLengthPreconditioners()
{
  Kokkos::parallel_for("gpl::refreshWireLengthPreconditioners",
                       HostRange(kokkos_context_->space, 0, gCellStor_.size()),
                       [&](std::size_t i) {
                         GCell& gCell = gCellStor_[i];
                         float precond = 0.0f;
                         for (const GPin* gPin : gCell.gPins()) {
                           precond += gPin->getGNet()->getTotalWeight();
                         }
                         gCell.setWireLengthPreconditioner(precond);
                       });
}

void NesterovBaseCommon::updateDbGCells()
{
  if (db_cbk_) {
    db_cbk_->removeOwner();
  }

  for (auto& gCell : getGCells()) {
    if (gCell->isInstance()) {
      for (Instance* inst : gCell->insts()) {
        odb::dbInst* db_inst = inst->dbInst();
        db_inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
        const odb::Point loc = inst->dbLocationAt(gCell->dCx(), gCell->dCy());
        db_inst->setLocation(loc.x(), loc.y());
      }
    }
  }

  if (db_cbk_) {
    db_cbk_->addOwner(pbc_->db()->getChip()->getBlock());
  }
}

// NesterovBaseCommon::getHpwl() is defined out-of-line in src/hpwl.cpp, where
// it delegates to the HpwlBackend (CPU or GPU) chosen at construction.

GCell* NesterovBaseCommon::getGCellByIndex(size_t idx)
{
  if (idx >= gCellStor_.size()) {
    log_->error(GPL,
                315,
                "getGCellByIndex out of bounds: idx = {}, size = {}",
                idx,
                gCellStor_.size());
  }
  return &gCellStor_[idx];
}

// fixPointers() member functions assumes there was push_backs to storage
// vectors, invalidating them. This function resets the pointers and maintain
// consistency among parallel vectors. Most of the code here is based on
// nesterovBaseCommon constructor.
//
void NesterovBaseCommon::fixPointers()
{
  invalidatePinGradients();
  io_homotopy_nets_.clear();
  ++io_homotopy_nets_version_;
  nbc_gcells_.clear();
  gCellMap_.clear();
  db_inst_to_nbc_index_map_.clear();
  nbc_gcells_.reserve(gCellStor_.size());
  for (auto& gCell : gCellStor_) {
    if (!gCell.isInstance()) {
      continue;
    }
    nbc_gcells_.push_back(&gCell);
    for (Instance* inst : gCell.insts()) {
      gCellMap_[inst] = &gCell;
      db_inst_to_nbc_index_map_[inst->dbInst()] = &gCell - gCellStor_.data();
    }
  }

  gPins_.clear();
  gPinMap_.clear();
  db_iterm_to_index_map_.clear();
  db_bterm_to_index_map_.clear();
  gPins_.reserve(gPinStor_.size());
  for (size_t i = 0; i < gPinStor_.size(); ++i) {
    GPin& gPin = gPinStor_[i];
    gPins_.push_back(&gPin);
    gPinMap_[gPin.getPbPin()] = &gPin;
    if (gPin.getPbPin()->isITerm()) {
      db_iterm_to_index_map_[gPin.getPbPin()->getDbITerm()] = i;
    } else if (gPin.getPbPin()->isBTerm()) {
      db_bterm_to_index_map_[gPin.getPbPin()->getDbBTerm()] = i;
    } else {
      debugPrint(log_, GPL, "callbacks", 1, "gPin neither bterm or iterm!");
    }
  }

  gNets_.clear();
  gNetMap_.clear();
  db_net_to_index_map_.clear();
  gNets_.reserve(gNetStor_.size());
  for (size_t i = 0; i < gNetStor_.size(); ++i) {
    GNet& gNet = gNetStor_[i];
    gNets_.push_back(&gNet);
    gNetMap_[gNet.getPbNet()] = &gNet;
    db_net_to_index_map_[gNet.getPbNet()->getDbNet()] = i;
  }

  for (auto& gCell : gCellStor_) {
    if (gCell.isFiller()) {
      continue;
    }

    gCell.clearGPins();
    for (Instance* inst : gCell.insts()) {
      for (odb::dbITerm* iterm : inst->dbInst()->getITerms()) {
        if (isValidSigType(iterm->getSigType())) {
          auto it = db_iterm_to_index_map_.find(iterm);
          if (it != db_iterm_to_index_map_.end()) {
            // Like the initial netlist, a gcell only has pins on nets with
            // a GNet. The resizer only buffers nets that gpl places, so a
            // new pin on any other net breaks that agreement.
            odb::dbNet* db_net = iterm->getNet();
            if (db_net == nullptr) {
              continue;
            }
            if (!db_net_to_index_map_.contains(db_net)) {
              log_->error(GPL,
                          335,
                          "Pin {} is on net {} ({}), which global placement "
                          "does not place.",
                          iterm->getName(),
                          db_net->getName(),
                          db_net->getSigType().getString());
            }
            size_t gpin_index = it->second;
            gCell.addGPin(&gPinStor_[gpin_index]);
          } else {
            debugPrint(log_,
                       GPL,
                       "callbacks",
                       1,
                       "warning: gpin nullptr (from iterm:{}) in gcell:{}",
                       iterm->getName(),
                       inst->dbInst()->getName());
          }
        }
      }
    }
  }

  for (auto& gPin : gPinStor_) {
    auto iterm = gPin.getPbPin()->getDbITerm();
    if (iterm != nullptr) {
      if (isValidSigType(iterm->getSigType())) {
        auto inst_it = db_inst_to_nbc_index_map_.find(iterm->getInst());
        auto net_it = db_net_to_index_map_.find(iterm->getNet());

        if (inst_it != db_inst_to_nbc_index_map_.end()) {
          gPin.setGCell(&gCellStor_[inst_it->second]);
        }

        if (net_it != db_net_to_index_map_.end()) {
          gPin.setGNet(&gNetStor_[net_it->second]);
        } else {
          debugPrint(
              log_,
              GPL,
              "callbacks",
              1,
              "warning: Net not found in db_net_map_ for ITerm: {} -> {}",
              iterm->getNet()->getName(),
              iterm->getName());
        }
      } else {
        debugPrint(log_,
                   GPL,
                   "callbacks",
                   1,
                   "warning: invalid type itermType: {}",
                   iterm->getSigType().getString());
      }
    }
  }

  for (auto& gNet : gNetStor_) {
    gNet.clearGPins();
    for (odb::dbITerm* iterm : gNet.getPbNet()->getDbNet()->getITerms()) {
      if (isValidSigType(iterm->getSigType())) {
        auto it = db_iterm_to_index_map_.find(iterm);
        if (it != db_iterm_to_index_map_.end()) {
          size_t gpin_index = it->second;
          gNet.addGPin(&gPinStor_[gpin_index]);
        }
      }
    }

    for (odb::dbBTerm* bterm : gNet.getPbNet()->getDbNet()->getBTerms()) {
      if (isValidSigType(bterm->getSigType())) {
        auto it = db_bterm_to_index_map_.find(bterm);
        if (it != db_bterm_to_index_map_.end()) {
          size_t gpin_index = it->second;
          gNet.addGPin(&gPinStor_[gpin_index]);
          // Re-point the BTerm pin's net like the ITerm loop above does —
          // destroyCbkGNet's swap-remove moves GNet objects between storage
          // slots, so the pin's old pointer may now reference a different
          // net (or a popped slot).
          gPinStor_[gpin_index].setGNet(&gNet);
        } else {
          debugPrint(log_,
                     GPL,
                     "callbacks",
                     1,
                     "warning: gpin not found for BTerm: {}",
                     bterm->getName());
        }
      }
    }
  }

  refreshWireLengthPreconditioners();

#ifdef ENABLE_GPU
  // gCellStor_ contents were rebuilt — any device coord copy is stale.
  if (device_state_) {
    device_state_->invalidateCoords();
  }
#endif
}

void NesterovBaseCommon::rebuildDeviceState()
{
#ifdef ENABLE_GPU
  // The TD repair callbacks created, destroyed (swap-remove permutes
  // storage indices), and resized instances; every construction-time view
  // and CSR in the DeviceState is invalid. Rebuild in place — backends
  // borrow the DeviceState by pointer and re-fetch views per call, so the
  // object identity must survive. fixPointers() must have run first so the
  // host-side gPin→gCell/gNet wiring this reads is consistent.
  if (device_state_) {
    device_state_->rebuild(gCellStor_, gPinStor_, gNetStor_);
  }
#endif
}

void NesterovBaseCommon::refreshDeviceNetWeights()
{
#ifdef ENABLE_GPU
  if (device_state_) {
    device_state_->refreshNetWeights(gNetStor_);
  }
#endif
}

void NesterovBaseCommon::reportInstanceExtensionByPinDensity() const
{
  int64_t total_original_area = 0;
  int64_t total_extended_area = 0;
  int64_t total_area_diff = 0;
  int increased_instance_count = 0;
  int64_t increased_area = 0;
  int decreased_instance_count = 0;
  int64_t decreased_area = 0;
  int unchanged_instance_count = 0;
  int total_instance_count = 0;
  struct MasterStats
  {
    int instance_count = 0;
    int pin_count = 0;
    double total_original_area = 0;
    double total_extended_area = 0;
    float original_area_per_pin = 0.0;
    float extended_area_per_pin = 0.0;
    float area_diff = 0.0;
  };
  static std::unordered_map<std::string, struct MasterStats> master_stats_map;

  odb::dbBlock* block = pbc_->db()->getChip()->getBlock();

  for (const GCell& gcell : gCellStor_) {
    if (!gcell.isInstance()) {
      continue;
    }
    odb::dbInst* db_inst = gcell.insts()[0]->dbInst();
    odb::dbBox* bbox = db_inst->getBBox();
    if (!bbox) {
      continue;
    }
    ++total_instance_count;
    int orig_dx = bbox->getDX();
    int orig_dy = bbox->getDY();
    int64_t orig_area
        = static_cast<int64_t>(orig_dx) * static_cast<int64_t>(orig_dy);

    int ext_dx = gcell.ux() - gcell.lx();
    int ext_dy = gcell.uy() - gcell.ly();
    int64_t ext_area
        = static_cast<int64_t>(ext_dx) * static_cast<int64_t>(ext_dy);

    total_original_area += orig_area;
    total_extended_area += ext_area;
    int64_t area_diff = ext_area - orig_area;
    total_area_diff += area_diff;

    if (area_diff > 0) {
      ++increased_instance_count;
      increased_area += area_diff;
    } else if (area_diff < 0) {
      ++decreased_instance_count;
      decreased_area += -area_diff;
    } else {
      ++unchanged_instance_count;
    }

    // Collect per-master statistics
    odb::dbMaster* master = db_inst->getMaster();
    std::string master_name = master->getName();
    auto& stats = master_stats_map[master_name];
    stats.instance_count += 1;
    if (stats.pin_count == 0) {
      stats.pin_count = db_inst->getITerms().size();
    }
    stats.total_original_area = block->dbuAreaToMicrons(orig_area);
    stats.total_extended_area = block->dbuAreaToMicrons(ext_area);

    // Save area per pin
    int pin_count = db_inst->getITerms().size();
    if (pin_count > 0) {
      stats.original_area_per_pin
          = block->dbuAreaToMicrons(orig_area) / pin_count;
      stats.extended_area_per_pin
          = block->dbuAreaToMicrons(ext_area) / pin_count;
    }
    // Populate area_diff as the percentage difference between extended and
    // original area
    if (orig_area != 0) {
      stats.area_diff = 100.0f
                        * (static_cast<float>(ext_area - orig_area)
                           / static_cast<float>(orig_area));
    } else {
      stats.area_diff = 0.0f;
    }
  }

  // Log per-master statistics
  log_->report("NB Per-master statistics:");
  for (const auto& entry : master_stats_map) {
    const std::string& master_name = entry.first;
    const MasterStats& stats = entry.second;
    log_->report(
        "  Master: {} | Instances: {} | Pins: {} | Total original area: {} "
        "um^2 | Total extended area: {} um^2 | Area diff: {:.2f}% | Original "
        "area/pin: {:.4f} um^2 | Extended area/pin: {:.4f} um^2",
        master_name,
        stats.instance_count,
        stats.pin_count,
        stats.total_original_area,
        stats.total_extended_area,
        stats.area_diff,
        stats.original_area_per_pin,
        stats.extended_area_per_pin);
  }

  // Write per-master statistics to CSV
  const std::string csv_filename = "inflation_stats.csv";
  std::ofstream csv_file(csv_filename, std::ios::out);
  if (csv_file.is_open()) {
    csv_file << "master_name,instance_count,pin_count,total_original_area_um2,"
                "total_extended_area_um2,area_diff_percent,original_area_per_"
                "pin_um2,extended_area_per_pin_um2\n";
    for (const auto& entry : master_stats_map) {
      const std::string& master_name = entry.first;
      const MasterStats& stats = entry.second;
      csv_file << master_name << "," << stats.instance_count << ","
               << stats.pin_count << "," << stats.total_original_area << ","
               << stats.total_extended_area << "," << stats.area_diff << ","
               << stats.original_area_per_pin << ","
               << stats.extended_area_per_pin << "\n";
    }
    csv_file.close();
  }

  log_->report("NB Total original area: {} um^2",
               block->dbuAreaToMicrons(total_original_area));
  log_->report("NB Total extended area: {} um^2",
               block->dbuAreaToMicrons(total_extended_area));
  log_->report("NB Total area difference (extended - original): {} um^2",
               block->dbuAreaToMicrons(total_area_diff));
  log_->report("NB Total area increased: {} um^2 ({} instances)",
               block->dbuAreaToMicrons(increased_area),
               increased_instance_count);
  log_->report("NB Total area decreased: {} um^2 ({} instances)",
               block->dbuAreaToMicrons(decreased_area),
               decreased_instance_count);
  log_->report(
      "NB Total area modified (sum of increases and decreases): {} um^2",
      block->dbuAreaToMicrons(increased_area + decreased_area));
  if (total_original_area != 0) {
    double rel_diff = static_cast<double>(total_area_diff)
                      / static_cast<double>(total_original_area);
    log_->report("NB Relative area difference: {:.2f}%%", rel_diff * 100.0);
  }
  log_->report("NB Number of instances with increased area: {}",
               increased_instance_count);
  log_->report("NB Number of instances with decreased area: {}",
               decreased_instance_count);
  log_->report("NB Number of instances with unchanged area: {}",
               unchanged_instance_count);
  if (total_instance_count != 0) {
    double percent_increased = static_cast<double>(increased_instance_count)
                               / static_cast<double>(total_instance_count)
                               * 100.0;
    double percent_decreased = static_cast<double>(decreased_instance_count)
                               / static_cast<double>(total_instance_count)
                               * 100.0;
    double percent_unchanged = static_cast<double>(unchanged_instance_count)
                               / static_cast<double>(total_instance_count)
                               * 100.0;
    log_->report("NB Percentage of instances with increased area: {:.2f}%%",
                 percent_increased);
    log_->report("NB Percentage of instances with decreased area: {:.2f}%%",
                 percent_decreased);
    log_->report("NB Percentage of instances with unchanged area: {:.2f}%%",
                 percent_unchanged);
  }
}

// Calculate a random initial placement perturbation offset.
// Standard cells are shifted by random offsets drawn from a 2D circular
// Gaussian distribution.
//
// The displacement is generated by sampling independent normal distributions
// in X and Y with standard deviation sigma:
//   sigma = r_dbu * sqrt(-1 / (2 * ln(1 - P)))
//
// where r_dbu is the target perturbation radius in DBUs, and P is the target
// probability (99.5%) of a cell falling within the circle of radius r_dbu.
// This Rayleigh-distributed radius has:
//   sigma \approx 0.3071963263271184 * r_dbu.
//
// The target perturbation radius defaults to min(site_y, 0.5 micron) if not
// explicitly set by -perturb_dist.
std::pair<int, int> NesterovBase::calculatePlacementPerturbationOffset(
    int dbu_per_micron) const
{
  int site_y = pb_->getSiteSizeY();
  if (site_y <= 0) {
    return {0, 0};
  }

  // If perturbation distance is explicitly set to 0, skip perturbation.
  if (nbVars_.initialPlacePerturbationDist == 0.0f) {
    return {0, 0};
  }

  double r_dbu = 0.0;
  if (nbVars_.initialPlacePerturbationDist > 0.0f) {
    r_dbu = nbVars_.initialPlacePerturbationDist * (dbu_per_micron / 1000.0);
  } else {
    r_dbu = std::min(0.5 * dbu_per_micron, static_cast<double>(site_y));
  }

  // To ensure that 99.5% of the perturbations fall within a circle of radius
  // r_dbu, we use a Rayleigh distribution for the radial distance R = sqrt(X^2
  // + Y^2). CDF(r) = 1 - exp(-r^2 / (2 * sigma^2)) = 0.995 => sigma = r_dbu *
  // sqrt(-1 / (2 * ln(0.005))) sigma \approx 0.3071963263271184 * r_dbu.
  const double sigma = r_dbu * 0.3071963263271184;

  boost::random::normal_distribution<double> dist(0.0, sigma);

  double dx = dist(generator_);
  double dy = dist(generator_);

  int x_offset = std::round(dx);
  int y_offset = std::round(dy);

  return {x_offset, y_offset};
}

////////////////////////////////////////////////
// NesterovBase

NesterovBase::NesterovBase(
    NesterovBaseVars nbVars,
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    std::shared_ptr<PlacerBase> pb,
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    std::shared_ptr<NesterovBaseCommon> nbc,
    utl::Logger* log)
    : nbVars_(nbVars), generator_(nbVars.initialPlacePerturbationSeed)
{
  pb_ = std::move(pb);
  nbc_ = std::move(nbc);
  log_ = log;
  // Touch the GPU-path bookkeeping fields: only ENABLE_GPU code reads them,
  // and this no-op use keeps CPU-only clang builds (-Wunused-private-field)
  // quiet without [[maybe_unused]], which gcc ignores on non-static data
  // members and escalates under -Werror=attributes.
  (void) host_coords_fresh_;
  (void) use_device_density_;
  log_->info(GPL,
             33,
             "---- Initialize Nesterov Region: {}",
             pb_->getGroup() ? pb_->getGroup()->getName() : "Top-level");

  // area update from pb
  std_insts_area_ = pb_->stdInstsArea();
  macro_insts_area_ = pb_->largeInstsArea();

  int dbu_per_micron = pb_->db()->getChip()->getBlock()->getDbUnitsPerMicron();

  // update gFillerCells
  initFillerGCells();

  nb_gcells_.reserve(pb_->getInsts().size() + fillerStor_.size());
  db_inst_to_nb_index_.reserve(pb_->placeInsts().size());

  // add place instances
  for (auto& pb_inst : pb_->placeInsts()) {
    auto [x_offset, y_offset]
        = calculatePlacementPerturbationOffset(dbu_per_micron);

    GCell* gCell = nbc_->pbToNb(pb_inst);
    if (pb_inst != gCell->insts()[0]) {
      // Only process the first cluster once
      continue;
    }

    for (Instance* inst : gCell->insts()) {
      if (!inst->isLocked()) {
        inst->setLocation(pb_inst->lx() + x_offset, pb_inst->ly() + y_offset);
      }
    }
    gCell->updateLocations();
    nb_gcells_.emplace_back(nbc_.get(), nbc_->getGCellIndex(gCell));
    size_t gcells_index = nb_gcells_.size() - 1;
    db_inst_to_nb_index_[pb_inst->dbInst()] = gcells_index;
  }

  // add filler cells to nb_gcells_ (filler_stor_index_to_nb_index_ is
  // populated lazily only if routability cuts fillers).
  for (size_t i = 0; i < fillerStor_.size(); ++i) {
    nb_gcells_.emplace_back(this, i);
  }

  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             format_label_int,
             "FillerInit:NumGCells:",
             nb_gcells_.size());
  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             format_label_int,
             "FillerInit:NumGNets:",
             nbc_->getGNets().size());
  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             format_label_int,
             "FillerInit:NumGPins:",
             nbc_->getGPins().size());

  // initialize bin grid structure
  // send param into binGrid structure
  if (nbVars_.isSetBinCnt) {
    bg_.setBinCnt(nbVars_.binCntX, nbVars_.binCntY);
  }

  bg_.setPlacerBase(pb_);
  bg_.setLogger(log_);
  const odb::Rect& region_bbox = pb_->getRegionBBox();
  bg_.setRegionPoints(region_bbox.xMin(),
                      region_bbox.yMin(),
                      region_bbox.xMax(),
                      region_bbox.yMax());
  bg_.setBinTargetDensity(targetDensity_);

  // update binGrid info
  bg_.initBins(nbc_->getKokkosContext());

  // Publish the bin size so the GUI placement density heat map can default its
  // grid to the one the placer optimized on. Region groups cover only part of
  // the core, so only the top-level region is representative.
  if (pb_->getGroup() == nullptr) {
    odb::dbBlock* block = pb_->db()->getChip()->getBlock();
    auto set_bin_size = [block](const char* name, int value) {
      auto* prop = odb::dbIntProperty::find(block, name);
      if (prop == nullptr) {
        odb::dbIntProperty::create(block, name, value);
      } else {
        prop->setValue(value);
      }
    };
    set_bin_size("gpl_bin_size_x", std::lround(bg_.getBinSizeX()));
    set_bin_size("gpl_bin_size_y", std::lround(bg_.getBinSizeY()));
  }

#ifdef ENABLE_GPU
  // Per-region FFT field Views. One per placement region so concurrent
  // regions in the Nesterov loop never clobber each other's bin buffers.
  // Created only on the GPU path (device_state non-null iff gpuEnabled()).
  if (nbc_->getDeviceState()) {
    region_density_field_ = std::make_unique<RegionDensityField>(bg_);
    // The GPU density-gradient / FFT factories select the GPU backend only
    // when a region field with numBins() > 0 is present; otherwise they fall
    // back to CPU. On the GPU path that fallback would be a silent
    // half-on-CPU misconfiguration, so fail loudly if the region's bin grid
    // came out empty.
    if (region_density_field_->numBins() == 0) {
      const std::string region_name
          = pb_->getGroup() ? pb_->getGroup()->getName() : "top-level";
      log_->error(GPL,
                  331,
                  "GPU placement is enabled but region '{}' has an empty bin "
                  "grid; the density solve cannot run on the device.",
                  region_name);
    }
  }
#endif

  // initialize fft structrue based on bins
  std::unique_ptr<FFT> fft(new FFT(bg_.getBinCntX(),
                                   bg_.getBinCntY(),
                                   bg_.getBinSizeX(),
                                   bg_.getBinSizeY(),
                                   region_density_field_.get()));

  fft_ = std::move(fft);
  debugPrint(log_, GPL, "init", 1, "FFT backend: {}", fft_->getBackendName());

  // update densitySize and smoothingScale in each gCell. With the GPU path on,
  // this also pushes the per-inst density params to the (now construction-time
  // allocated) DeviceState views.
  updateDensitySize();

  BackendContext nb_ctx;
  nb_ctx.nb = this;
  nb_ctx.device_state = nbc_->getDeviceState();
  nb_ctx.region_field = region_density_field_.get();
  density_grad_backend_ = makeDensityGradientBackend(nb_ctx);
  debugPrint(log_,
             GPL,
             "init",
             1,
             "Density gradient backend: {}",
             density_grad_backend_->name());

  checkConsistency();
}

// virtual filler GCells
void NesterovBase::initFillerGCells()
{
  dbBlock* block = pb_->db()->getChip()->getBlock();
  // extract average dx/dy in range (10%, 90%)
  std::vector<int> dxStor;
  std::vector<int> dyStor;

  dxStor.reserve(pb_->placeInsts().size());
  dyStor.reserve(pb_->placeInsts().size());
  for (auto& placeInst : pb_->placeInsts()) {
    dxStor.push_back(placeInst->dx());
    dyStor.push_back(placeInst->dy());
  }

  // sort
  std::sort(dxStor.begin(), dxStor.end());
  std::sort(dyStor.begin(), dyStor.end());

  // average from (10 - 90%) .
  int64_t dxSum = 0, dySum = 0;

  int minIdx = dxStor.size() * 0.05;
  int maxIdx = dxStor.size() * 0.95;

  // when #instances are too small,
  // extracts average values in whole ranges.
  if (minIdx == maxIdx) {
    minIdx = 0;
    maxIdx = dxStor.size();
  }

  // This should never happen (implies no placeable insts) but it
  // quiets clang-tidy.
  if (maxIdx == minIdx) {
    return;
  }

  for (int i = minIdx; i < maxIdx; i++) {
    dxSum += dxStor[i];
    dySum += dyStor[i];
  }

  // the avgDx and avgDy will be used as filler cells'
  // width and height
  fillerDx_ = static_cast<int>(dxSum / (maxIdx - minIdx));
  fillerDy_ = static_cast<int>(dySum / (maxIdx - minIdx));

  int64_t region_area = pb_->getRegionArea();
  whiteSpaceArea_ = region_area - pb_->nonPlaceInstsArea();

  // if(pb_->group() == nullptr) {
  //   // nonPlaceInstsArea should not have density downscaling!!!
  //   whiteSpaceArea_ = coreArea - pb_->nonPlaceInstsArea();
  // } else {
  //   int64_t domainArea = 0;
  //   for(auto boundary: pb_->group()->getRegion()->getBoundaries()) {
  //     domainArea += boundary->getBox().area();
  //   }
  //   whiteSpaceArea_ = domainArea - pb_->nonPlaceInstsArea();
  // }

  float tmp_targetDensity
      = static_cast<float>(std_insts_area_)
            / static_cast<float>(whiteSpaceArea_ - macro_insts_area_)
        + 0.01;
  // targetDensity initialize
  if (nbVars_.useUniformTargetDensity) {
    targetDensity_ = tmp_targetDensity;
  } else {
    targetDensity_ = nbVars_.targetDensity;
  }

  const int64_t nesterovInstanceArea = getNesterovInstsArea();

  // TODO density screening
  movableArea_ = whiteSpaceArea_ * targetDensity_;

  totalFillerArea_ = movableArea_ - nesterovInstanceArea;
  uniformTargetDensity_ = static_cast<float>(nesterovInstanceArea)
                          / static_cast<float>(whiteSpaceArea_);
  uniformTargetDensity_ = ceilf(uniformTargetDensity_ * 100) / 100;

  if (totalFillerArea_ < 0) {
    log_->warn(GPL,
               302,
               "Target density {:.4f} is too low for the available free area.\n"
               "Automatically adjusting to uniform density {:.4f}.",
               targetDensity_,
               uniformTargetDensity_);
    targetDensity_ = uniformTargetDensity_;
    movableArea_ = whiteSpaceArea_ * targetDensity_;
    totalFillerArea_ = movableArea_ - nesterovInstanceArea;
  }

  // limit filler cells
  const double limit_filler_ratio = 10;
  const double filler_scale_factor = std::sqrt(
      totalFillerArea_ / (limit_filler_ratio * nesterovInstanceArea));
  if (filler_scale_factor > 1.0) {
    debugPrint(log_,
               GPL,
               "FillerInit",
               1,
               "InitialFillerCellSize {} {}",
               fillerDx_,
               fillerDy_);

    // TODO reference region area, not die here
    const double max_edge_fillers = 1024;
    const int max_filler_x = std::max(
        static_cast<int>(pb_->getDie().coreDx() / max_edge_fillers), fillerDx_);
    const int max_filler_y = std::max(
        static_cast<int>(pb_->getDie().coreDy() / max_edge_fillers), fillerDy_);
    debugPrint(log_,
               GPL,
               "FillerInit",
               1,
               "FillerCellMaxSize {} {}",
               max_filler_x,
               max_filler_y);

    debugPrint(log_,
               GPL,
               "FillerInit",
               1,
               "FillerCellScaleFactor {:.4f}",
               filler_scale_factor);

    fillerDx_ *= filler_scale_factor;
    fillerDy_ *= filler_scale_factor;

    fillerDx_ = std::min(fillerDx_, max_filler_x);
    fillerDy_ = std::min(fillerDy_, max_filler_y);
  }

  const int fillerCnt = static_cast<int>(
      totalFillerArea_ / static_cast<int64_t>(fillerDx_ * fillerDy_));

  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             "Region Area {}",
             block->dbuAreaToMicrons(region_area));
  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             "nesterovInstsArea {}",
             block->dbuAreaToMicrons(nesterovInstanceArea));
  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             "WhiteSpaceArea {}",
             block->dbuAreaToMicrons(whiteSpaceArea_));
  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             "MovableArea {}",
             block->dbuAreaToMicrons(movableArea_));
  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             "TotalFillerArea {}",
             block->dbuAreaToMicrons(totalFillerArea_));
  debugPrint(log_, GPL, "FillerInit", 1, "NumFillerCells {}", fillerCnt);
  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             "FillerCellArea {}",
             block->dbuAreaToMicrons(getFillerCellArea()));
  debugPrint(log_,
             GPL,
             "FillerInit",
             1,
             "FillerCellSize {} {}",
             block->dbuToMicrons(fillerDx_),
             block->dbuToMicrons(fillerDy_));

  //
  // mt19937 supports huge range of random values.
  // rand()'s RAND_MAX is only 32767.
  //
  boost::random::mt19937 randVal(0);
  for (int i = 0; i < fillerCnt; i++) {
    // instability problem between g++ and clang++!
    auto randX = randVal();
    auto randY = randVal();

    // Use group region bounding box
    const odb::Rect& region_bbox = pb_->getRegionBBox();
    int region_dx = region_bbox.dx();
    int region_dy = region_bbox.dy();
    int region_lx = region_bbox.xMin();
    int region_ly = region_bbox.yMin();

    // place filler cells on random coordi and
    // set size as avgDx and avgDy
    GCell filler_gcell(((randX % region_dx) + region_lx),
                       ((randY % region_dy) + region_ly),
                       fillerDx_,
                       fillerDy_);

    fillerStor_.push_back(filler_gcell);
  }
  // totalFillerArea_ = fillerStor_.size() * getFillerCellArea();
  initial_filler_area_ = totalFillerArea_;
}

void NesterovBase::setIoPins(std::unique_ptr<IoPinBase> io_pins)
{
  io_ = std::move(io_pins);
}

void NesterovBase::updateDbIoPins()
{
  if (io_) {
    io_->updateDb();
  }
}

void NesterovBase::refreshIoPins()
{
  if (io_) {
    io_->refreshGPins();
  }
}

NesterovBase::~NesterovBase() = default;

// gcell update
void NesterovBase::updateGCellCenterLocation(
    const std::vector<FloatPoint>& coordis)
{
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for("gpl::updateGCellCenterLocation",
                       HostRange(kokkos_ctx.space, 0, coordis.size()),
                       [&](std::size_t idx) {
                         nb_gcells_[idx]->setCenterLocation(coordis[idx].x,
                                                            coordis[idx].y);
                       });
#ifdef ENABLE_GPU
  if (nbc_->getDeviceState()) {
    nbc_->getDeviceState()->invalidateCoords();
  }
#endif
}

void NesterovBase::updateGCellDensityCenterLocation(
    const std::vector<FloatPoint>& coordis)
{
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for("gpl::updateGCellDensityCenterLocation",
                       HostRange(kokkos_ctx.space, 0, coordis.size()),
                       [&](std::size_t idx) {
                         nb_gcells_[idx]->setDensityCenterLocation(
                             coordis[idx].x, coordis[idx].y);
                       });
  if (io_) {
    io_->placeGPins(&coordis == &prevSLPCoordi_ ? IoPinBase::Iterate::kPrev
                                                : IoPinBase::Iterate::kCur);
  }
#ifdef ENABLE_GPU
  // Host coords changed — the device copy is no longer authoritative until
  // the next commitCoordsToDeviceState (sticky-freshness contract).
  if (nbc_->getDeviceState()) {
    nbc_->getDeviceState()->invalidateCoords();
  }
#endif
  // Order-independent in place (integer accumulators, truncated addends), so
  // threading it does not change the result.
  bg_.updateBinsGCellDensityArea(nb_gcells_, kokkos_ctx);
}

void NesterovBase::setTargetDensity(float density)
{
  targetDensity_ = density;
  bg_.setBinTargetDensity(density);
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for("gpl::setTargetDensity",
                       HostRange(kokkos_ctx.space, 0, getBins().size()),
                       [&](std::size_t index) {
                         auto bin = getBins().begin() + index;
                         // Host iteration over the placement data
                         bin->setBinTargetDensity(density);
                       });
  // update nonPlaceArea's target denstiy
  bg_.updateBinsNonPlaceArea();
}

void NesterovBase::checkConsistency()
{
  if (!log_->debugCheck(GPL, "checkConsistency", 1)) {
    return;
  }
  const auto block = pb_->db()->getChip()->getBlock();
  const int64_t tolerance = 10000;

  const int64_t expected_white_space
      = pb_->getDie().coreArea() - pb_->nonPlaceInstsArea();
  if (std::abs(whiteSpaceArea_ - expected_white_space) > tolerance) {
    log_->warn(utl::GPL, 319, "Inconsistent white space area");
    log_->report(
        "whiteSpaceArea_: {} (expected:{}) | coreArea: {}, "
        "nonPlaceInstsArea: {}",
        block->dbuAreaToMicrons(whiteSpaceArea_),
        block->dbuAreaToMicrons(expected_white_space),
        block->dbuAreaToMicrons(pb_->getDie().coreArea()),
        block->dbuAreaToMicrons(pb_->nonPlaceInstsArea()));
  }

  const int64_t expected_movable_area = whiteSpaceArea_ * targetDensity_;
  if (std::abs(movableArea_ - expected_movable_area) > tolerance) {
    log_->warn(utl::GPL, 320, "Inconsistent movable area 1");
    log_->report(
        "movableArea_: {} (expected:{}) | whiteSpaceArea_: {}, "
        "targetDensity_: {}",
        block->dbuAreaToMicrons(movableArea_),
        block->dbuAreaToMicrons(expected_movable_area),
        block->dbuAreaToMicrons(whiteSpaceArea_),
        targetDensity_);
  }

  const int64_t expected_filler_area = movableArea_ - getNesterovInstsArea();
  if (std::abs(totalFillerArea_ - expected_filler_area) > tolerance) {
    log_->warn(utl::GPL, 321, "Inconsistent filler area");
    log_->report(
        "totalFillerArea_: {} (expected:{}) | movableArea_: {}, "
        "getNesterovInstsArea_: {}",
        block->dbuAreaToMicrons(totalFillerArea_),
        block->dbuAreaToMicrons(expected_filler_area),
        block->dbuAreaToMicrons(movableArea_),
        block->dbuAreaToMicrons(getNesterovInstsArea()));
  }

  float expected_density = movableArea_ * 1.0 / whiteSpaceArea_;
  float density_diff = std::abs(targetDensity_ - expected_density);
  if (density_diff > 1e-6) {
    log_->warn(utl::GPL, 322, "Inconsistent target density");
    log_->report(
        "targetDensity_: {} (expected:{}) | movableArea_: {}, "
        "whiteSpaceArea_: {}",
        targetDensity_,
        expected_density,
        block->dbuAreaToMicrons(movableArea_),
        block->dbuAreaToMicrons(whiteSpaceArea_));
  }
}

int NesterovBase::getBinCntX() const
{
  return bg_.getBinCntX();
}

int NesterovBase::getBinCntY() const
{
  return bg_.getBinCntY();
}

double NesterovBase::getBinSizeX() const
{
  return bg_.getBinSizeX();
}

double NesterovBase::getBinSizeY() const
{
  return bg_.getBinSizeY();
}

int64_t NesterovBase::getOverflowAreaBinormal() const
{
  return bg_.getOverflowAreaBinormal();
}

int64_t NesterovBase::getOverflowArea() const
{
  return bg_.getOverflowArea();
}

int NesterovBase::getFillerDx() const
{
  return fillerDx_;
}

int NesterovBase::getFillerDy() const
{
  return fillerDy_;
}

int NesterovBase::getFillerCnt() const
{
  return static_cast<int>(fillerStor_.size());
}

int64_t NesterovBase::getFillerCellArea() const
{
  return static_cast<int64_t>(fillerDx_) * static_cast<int64_t>(fillerDy_);
}

void NesterovBase::reportFillerGCellIndexOutOfBounds(size_t index) const
{
  log_->error(
      utl::GPL,
      314,
      "getFillerGCell: index {} out of bounds (fillerStor_.size() = {}).",
      index,
      fillerStor_.size());
}

int64_t NesterovBase::getWhiteSpaceArea() const
{
  return whiteSpaceArea_;
}

int64_t NesterovBase::getMovableArea() const
{
  return movableArea_;
}

int64_t NesterovBase::getTotalFillerArea() const
{
  return totalFillerArea_;
}

int64_t NesterovBase::getNesterovInstsArea() const
{
  return std_insts_area_
         + static_cast<int64_t>(
             std::round(pb_->largeInstsArea() * targetDensity_));
}

int64_t NesterovBase::getInflationArea() const
{
  int64_t area = 0;
  for (const auto& cell : nb_gcells_) {
    if (cell->isStdInstance()) {
      area += cell->getInflationArea();
    } else if (cell->isMacroInstance()) {
      area += static_cast<int64_t>(
          std::round(cell->getInflationArea() * targetDensity_));
    }
  }
  return area;
}

float NesterovBase::getSumPhi() const
{
  return sumPhi_;
}

float NesterovBase::getUniformTargetDensity() const
{
  return uniformTargetDensity_;
}

float NesterovBase::estimateTargetDensity(float overflow)
{
  if (getNesterovInstsArea() == 0) {
    return uniformTargetDensity_;
  }

  // Populates each bin's placed-instance area
  bg_.updateBinsGCellDensityArea(nb_gcells_, nbc_->getKokkosContext());

  // Do a binary search to find the density value that results in the
  // target overflow.
  auto bins = bg_.getBinsConst();

  float min_density = uniformTargetDensity_;
  float max_density = 1.0;
  float current_density;
  float current_overflow;

  // 20 iterations should reach an error less than 1/2^20
  int max_iter = 20;
  for (int iter = 0; iter < max_iter; iter++) {
    debugPrint(log_,
               GPL,
               "estimateTargetDensity",
               1,
               "iter ({:}|{:})",
               iter,
               max_iter);
    current_density = (min_density + max_density) / 2;
    debugPrint(log_,
               GPL,
               "estimateTargetDensity",
               1,
               "current_density {:g} ({:g}, {:g})",
               current_density,
               min_density,
               max_density);
    float sum_overflow_area = 0;
    for (auto& bin : bins) {
      const float non_place_area
          = bin.getNonPlaceArea() / bin.getTargetDensity() * current_density;
      const float scaled_bin_area = bin.getBinArea() * current_density;

      sum_overflow_area += std::max(0.0f,
                                    static_cast<float>(bin.getInstPlacedArea())
                                        + non_place_area - scaled_bin_area);
    }

    current_overflow = sum_overflow_area / getNesterovInstsArea();
    debugPrint(log_,
               GPL,
               "estimateTargetDensity",
               1,
               "current_overflow {:10.9f}, sum_overflow_area "
               "{:13.9e}, getNesterovInstsArea(): {:13.9e}",
               current_overflow,
               sum_overflow_area,
               static_cast<float>(getNesterovInstsArea()));
    if (std::abs(current_overflow - overflow) < 1e-6) {
      return current_density;
    }

    if (current_overflow < overflow) {
      max_density = current_density;
    } else {
      min_density = current_density;
    }
  }
  log_->warn(
      GPL,
      186,
      "Binary search didn't converge after {} iterations. The best density "
      "found was {:g}, with an overflow of {:6.5f}.",
      max_iter,
      current_density,
      current_overflow);
  return current_density;
}

float NesterovBase::initTargetDensity() const
{
  return nbVars_.targetDensity;
}

float NesterovBase::getTargetDensity() const
{
  return targetDensity_;
}

// update densitySize and smoothingScale in each gCell
// Density smoothing from ePlace paper: "4.5. Local Smoothness Over Discrete
// Grids"
void NesterovBase::updateDensitySize()
{
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for(
      "gpl::updateDensitySize",
      HostRange(kokkos_ctx.space, 0, nb_gcells_.size()),
      [&](std::size_t index) {
        auto it = nb_gcells_.begin() + index;
        auto& gCell = *it;  // Host iteration over the placement data
        constexpr double kSqrt2 = std::numbers::sqrt2;
        float scaleX = 0, scaleY = 0;
        float densitySizeX = 0, densitySizeY = 0;
        if (gCell->dx() < kSqrt2 * bg_.getBinSizeX()) {
          scaleX = static_cast<float>(gCell->dx())
                   / static_cast<float>(kSqrt2 * bg_.getBinSizeX());
          densitySizeX = kSqrt2 * static_cast<float>(bg_.getBinSizeX());
        } else {
          scaleX = 1.0;
          densitySizeX = gCell->dx();
        }

        if (gCell->dy() < kSqrt2 * bg_.getBinSizeY()) {
          scaleY = static_cast<float>(gCell->dy())
                   / static_cast<float>(kSqrt2 * bg_.getBinSizeY());
          densitySizeY = kSqrt2 * static_cast<float>(bg_.getBinSizeY());
        } else {
          scaleY = 1.0;
          densitySizeY = gCell->dy();
        }

        gCell->setDensitySize(densitySizeX, densitySizeY);
        gCell->setSmoothingScale(scaleX * scaleY);
      });

#ifdef ENABLE_GPU
  // Keep the device-side per-cell density params (NB level and the
  // DeviceState inst mirror used by the legacy gather) in sync — routability
  // inflation and TD area changes funnel through this method. The DeviceState
  // inst-density views are allocated at construction, so this also handles
  // the first call during NesterovBase::init (which pushes the just-computed
  // params for this region's cells).
  if (nb_device_ctx_) {
    nb_device_ctx_->refreshCellDensityParams(nb_gcells_);
  }
  if (nbc_->getDeviceState()) {
    nbc_->getDeviceState()->refreshDensityParams(nbc_->getGCellStor());
  }
#endif
}

void NesterovBase::updateTimingDrivenDensity()
{
  updateAreas();
  // Macros contribute targetDensity * macro area to the density field.
  // Solve D * whitespace = std + fillers + D * macros for D.
  const int64_t available_area = getWhiteSpaceArea() - pb_->largeInstsArea();
  if (available_area <= 0) {
    // With only macros filling the region, the density equation holds for
    // the current density. Any other nonpositive-space case is unsatisfiable.
    if (available_area < 0 || std_insts_area_ != 0
        || getTotalFillerArea() != 0) {
      auto* block = pb_->db()->getChip()->getBlock();
      log_->error(GPL,
                  334,
                  "Cannot update timing-driven density in region '{}': "
                  "non-macro available area is {:.3f} um^2, standard-cell area "
                  "is {:.3f} um^2, and filler area is {:.3f} um^2.",
                  pb_->getGroup() ? pb_->getGroup()->getName() : "top-level",
                  block->dbuAreaToMicrons(available_area),
                  block->dbuAreaToMicrons(std_insts_area_),
                  block->dbuAreaToMicrons(getTotalFillerArea()));
    }
  } else {
    // Preserve the placer's existing float rounding when no macros are present.
    // A one-ULP target change perturbs the subsequent optimization trajectory.
    setTargetDensity(static_cast<float>(std_insts_area_ + getTotalFillerArea())
                     / static_cast<float>(available_area));
  }
  setMovableArea(getNesterovInstsArea() + getTotalFillerArea());
  updateDensitySize();
}

void NesterovBase::updateAreas()
{
  // bloating can change the following :
  // std_insts_area_ and macro_insts_area_
  std_insts_area_ = macro_insts_area_ = 0;
  for (auto it = nb_gcells_.begin(); it < nb_gcells_.end(); ++it) {
    auto& gCell = *it;
    if (!gCell) {
      continue;
    }
    if (gCell->isMacroInstance()) {
      macro_insts_area_ += static_cast<int64_t>(gCell->dx())
                           * static_cast<int64_t>(gCell->dy());
    } else if (gCell->isStdInstance()) {
      std_insts_area_ += static_cast<int64_t>(gCell->dx())
                         * static_cast<int64_t>(gCell->dy());
    }
  }
}

void NesterovBase::updateDensityCoordiLayoutInside(GCell* gCell)
{
  float targetLx = gCell->dLx();
  float targetLy = gCell->dLy();

  targetLx = std::max<float>(targetLx, bg_.lx());
  targetLy = std::max<float>(targetLy, bg_.ly());

  if (targetLx + gCell->dDx() > bg_.ux()) {
    targetLx = bg_.ux() - gCell->dDx();
  }

  if (targetLy + gCell->dDy() > bg_.uy()) {
    targetLy = bg_.uy() - gCell->dDy();
  }
  gCell->setDensityLocation(targetLx, targetLy);
}

float NesterovBase::getDensityCoordiLayoutInsideX(const GCell* gCell,
                                                  float cx) const
{
  float adjVal = cx;
  // TODO will change base on each assigned binGrids.
  //
  if (cx - gCell->dDx() / 2.0f < bg_.lx()) {
    adjVal = bg_.lx() + gCell->dDx() / 2.0f;
  }
  if (cx + gCell->dDx() / 2.0f > bg_.ux()) {
    adjVal = bg_.ux() - gCell->dDx() / 2.0f;
  }
  return adjVal;
}

float NesterovBase::getDensityCoordiLayoutInsideY(const GCell* gCell,
                                                  float cy) const
{
  float adjVal = cy;
  // TODO will change base on each assigned binGrids.
  //
  if (cy - gCell->dDy() / 2.0f < bg_.ly()) {
    adjVal = bg_.ly() + gCell->dDy() / 2.0f;
  }
  if (cy + gCell->dDy() / 2.0f > bg_.uy()) {
    adjVal = bg_.uy() - gCell->dDy() / 2.0f;
  }

  return adjVal;
}

FloatPoint NesterovBase::getDensityPreconditioner(const GCell* gCell) const
{
  float areaVal
      = static_cast<float>(gCell->dx()) * static_cast<float>(gCell->dy());

  return FloatPoint(areaVal, areaVal);
}

void NesterovBase::fillFillerDensityGradients(
    const std::vector<GCellHandle>& gCells,
    std::vector<FloatPoint>& out) const
{
  // Bins' electrostatic fields are read-only here (updateDensityFieldBin ran
  // earlier this iteration) and each cell writes a distinct out[] slot, so the
  // loop is trivially parallel. Only fillers are computed; instance entries are
  // supplied by the caller from the device gather.
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for("gpl::fillFillerDensityGradients",
                       HostRange(kokkos_ctx.space, 0, gCells.size()),
                       [&](size_t i) {
                         if (gCells[i].isNesterovBaseCommon()) {
                           return;  // Instance already filled by the caller
                         }
                         const GCell* gc = gCells[i];
                         out[i] = getDensityGradient(gc);
                       });
}

// Density field calls
void NesterovBase::updateDensityFieldBin()
{
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  std::vector<Bin>& bins = getBins();
  const int bin_cnt_x = getBinCntX();
  // copy density to utilize FFT
  Kokkos::parallel_for("gpl::copyFftDensity",
                       HostRange(kokkos_ctx.space, 0, bins.size()),
                       [&](std::size_t i) {
                         const int x = static_cast<int>(i % bin_cnt_x);
                         const int y = static_cast<int>(i / bin_cnt_x);
                         fft_->updateDensity(x, y, bins[i].getDensity());
                       });

  // do FFT
  fft_->doFFT();

  // update electroPhi and electroField
  // update sumPhi_ for nesterov loop
  sumPhi_ = 0;
  Kokkos::parallel_reduce(
      "gpl::updateElectrostaticField",
      HostRange(kokkos_ctx.space, 0, bins.size()),
      [&](std::size_t i, float& phi_sum) {
        Bin& bin = bins[i];
        const int x = static_cast<int>(i % bin_cnt_x);
        const int y = static_cast<int>(i / bin_cnt_x);
        auto eFieldPair = fft_->getElectroField(x, y);
        bin.setElectroField(eFieldPair.first, eFieldPair.second);

        const float electroPhi = fft_->getElectroPhi(x, y);

        phi_sum += electroPhi
                   * static_cast<float>(bin.getNonPlaceAreaBinormal()
                                        + bin.getInstPlacedArea()
                                        + bin.getFillerArea());
      },
      Kokkos::Sum<float>(sumPhi_));
}

void NesterovBase::spreadStackedGCells()
{
  // Cells get identical forces only when they share a location, a density
  // size, and the same nets at the same pin offsets. A net with a single pin
  // (an IO net under skip_io, for one) exerts no force, so it is ignored.
  using PinKey = std::tuple<const GNet*, int, int>;
  using StackKey = std::tuple<int, int, int, int, std::vector<PinKey>>;
  std::map<StackKey, std::vector<GCell*>> stacks;
  for (auto& handle : nb_gcells_) {
    GCell* gCell = handle;
    if (gCell->isInstance() && !gCell->isLocked()) {
      updateDensityCoordiLayoutInside(gCell);
      std::vector<PinKey> pins;
      pins.reserve(gCell->gPins().size());
      for (const GPin* gPin : gCell->gPins()) {
        const GNet* gNet = gPin->getGNet();
        if (gNet->getGPins().size() > 1) {
          pins.emplace_back(gNet, gPin->offsetCx(), gPin->offsetCy());
        }
      }
      std::ranges::sort(pins);
      stacks[{gCell->dCx(),
              gCell->dCy(),
              gCell->dDx(),
              gCell->dDy(),
              std::move(pins)}]
          .push_back(gCell);
    }
  }

  int spread_count = 0;
  for (const auto& [key, cells] : stacks) {
    if (cells.size() < 2) {
      continue;
    }
    const int center_x = std::get<0>(key);
    const int center_y = std::get<1>(key);
    spread_count += cells.size();

    // A near-square grid of slots, one cell pitch apart, centered on the
    // stack and shifted to fit the region; the pitch shrinks if the grid is
    // wider or taller than the region.
    const int count = cells.size();
    const int cols = std::ceil(std::sqrt(count));
    const int rows = (count + cols - 1) / cols;
    const int region_dx = bg_.ux() - bg_.lx();
    const int region_dy = bg_.uy() - bg_.ly();
    const int pitch_x
        = std::max(1, std::min(cells.front()->dDx(), region_dx / cols));
    const int pitch_y
        = std::max(1, std::min(cells.front()->dDy(), region_dy / rows));
    const int grid_dx = cols * pitch_x;
    const int grid_dy = rows * pitch_y;
    // A region narrower than one DBU per slot cannot hold the grid; it then
    // starts at the region's lower edge.
    const int grid_lx = std::clamp(center_x - grid_dx / 2,
                                   bg_.lx(),
                                   std::max(bg_.lx(), bg_.ux() - grid_dx));
    const int grid_ly = std::clamp(center_y - grid_dy / 2,
                                   bg_.ly(),
                                   std::max(bg_.ly(), bg_.uy() - grid_dy));

    for (int i = 0; i < count; ++i) {
      GCell* gCell = cells[i];
      gCell->setDensityCenterLocation(
          grid_lx + (i % cols) * pitch_x + pitch_x / 2,
          grid_ly + (i / cols) * pitch_y + pitch_y / 2);
      updateDensityCoordiLayoutInside(gCell);
    }
  }

  if (spread_count > 0) {
    log_->info(GPL,
               132,
               "Spread {} movable instances that started at the same location "
               "as another.",
               spread_count);
  }
}

void NesterovBase::initDensity1()
{
  const int gCellSize = nb_gcells_.size();
  curSLPCoordi_.resize(gCellSize, FloatPoint());
  curSLPSumGrads_.resize(gCellSize, FloatPoint());

  nextSLPCoordi_.resize(gCellSize, FloatPoint());
  nextSLPSumGrads_.resize(gCellSize, FloatPoint());

  prevSLPCoordi_.resize(gCellSize, FloatPoint());
  prevSLPSumGrads_.resize(gCellSize, FloatPoint());

  wireLengthGrads_.resize(gCellSize, FloatPoint());
  densityGrads_.resize(gCellSize, FloatPoint());

  curCoordi_.resize(gCellSize, FloatPoint());
  nextCoordi_.resize(gCellSize, FloatPoint());

  initCoordi_.resize(gCellSize, FloatPoint());

  snapshot_saved_ = false;
  snapshotCoordi_.clear();
  snapshotSLPCoordi_.clear();
  snapshotSLPSumGrads_.clear();
  snapshotPrevSLPSumGrads_.clear();

  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for(
      "gpl::initDensityCoordinates",
      HostRange(kokkos_ctx.space, 0, nb_gcells_.size()),
      [&](std::size_t index) {
        auto it = nb_gcells_.begin() + index;
        GCell* gCell = *it;  // Host iteration over the placement data
        updateDensityCoordiLayoutInside(gCell);
        int idx = it - nb_gcells_.begin();
        curSLPCoordi_[idx] = prevSLPCoordi_[idx] = curCoordi_[idx]
            = initCoordi_[idx] = FloatPoint(gCell->dCx(), gCell->dCy());
      });

  // bin
  updateGCellDensityCenterLocation(curSLPCoordi_);

  prev_hpwl_ = nbc_->getHpwl();

  // FFT update
  updateDensityFieldBin();

  baseWireLengthCoef_
      = npVars_->initWireLengthCoef
        / (static_cast<float>(getBinSizeX() + getBinSizeY()) * 0.5);

  sum_overflow_binormal_ = static_cast<float>(getOverflowAreaBinormal())
                           / static_cast<float>(getNesterovInstsArea());

  sum_overflow_ = static_cast<float>(getOverflowArea())
                  / static_cast<float>(getNesterovInstsArea());

  rebuildNbDeviceCtx();
}

void NesterovBase::rebuildNbDeviceCtx()
{
#ifdef ENABLE_GPU
  if (!nbc_->getDeviceState()) {
    return;
  }
  // The IO pin step reads the host pin positions every iteration. Keep every
  // region host-resident under -place_ios so multi-region builds never scatter
  // unpopulated device WL gradients on nbVec_[1..].
  if (io_ || nbVars_.placeIosMode) {
    if (io_) {
      log_->warn(
          GPL,
          176,
          "Concurrent IO placement is not supported on the GPU "
          "coordinate path; keeping placement coordinates host-resident.");
    }
    nb_device_ctx_.reset();
    use_device_density_ = false;
    host_coords_fresh_ = true;
    return;
  }
  // TD / routability keep coords and grads host-resident (no device context):
  // their boundary events (repair callbacks, filler cut/restore, single-cell
  // updates) mutate the host arrays mid-run, and rebuilding a context from them
  // would have to round-trip every device array at each boundary to avoid
  // clobbering live momentum state. Heavy kernels (HPWL, WA gradient, density
  // gather) still run on the GPU via the DeviceState-backed backends.
  if (npVars_->timingDrivenMode || npVars_->routability_driven_mode) {
    nb_device_ctx_.reset();
    use_device_density_ = false;
    host_coords_fresh_ = true;
    return;
  }
  // Always reconstruct: sized to nb_gcells_.size(). Cheap relative to the
  // host-side resize work the callers already do, and cutFillerCells depends on
  // the rebuild to keep the GPU path live (otherwise the next nb_device_ctx_
  // guard falls through to CPU silently).
  nb_device_ctx_ = std::make_unique<NesterovDeviceContext>(nb_gcells_, bg_);
  nb_device_ctx_->syncCoordsToDevice(curSLPCoordi_,
                                     prevSLPCoordi_,
                                     curCoordi_,
                                     curSLPSumGrads_,
                                     prevSLPSumGrads_);
  commitCoordsToDeviceState(SlpSlot::Cur);
  host_coords_fresh_ = true;

  // Device-resident density pipeline (scatter + Poisson + gather on
  // device, no per-iteration host round-trip). The TD / routability modes
  // still rely on host-side grads and bins (single-cell callback updates,
  // filler cut/restore), so they keep the host-staged pipeline.
  const char* host_density_env = std::getenv("GPL_GPU_HOST_DENSITY");
  use_device_density_ = !npVars_->timingDrivenMode
                        && !npVars_->routability_driven_mode
                        && !(host_density_env && host_density_env[0] == '1');
#endif
}

void NesterovBase::pullCoordsFromDevice()
{
#ifdef ENABLE_GPU
  if (!nb_device_ctx_ || host_coords_fresh_) {
    return;
  }
  // The hot loop's rotateForNextIter has already run, so the device "cur"
  // slots hold the latest accepted iteration. prevSLP is pulled too —
  // revertToSnapshot pushes it back to device and CPU semantics expect the
  // live (pre-revert) values there, not stale ones.
  nb_device_ctx_->syncCurCoordsToHost(curSLPCoordi_, curCoordi_);
  nb_device_ctx_->syncPrevSLPToHost(prevSLPCoordi_);
  // Host GCell density centers follow the last scattered coords, which on
  // the CPU path are the curSLP coords after rotation.
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for("gpl::pullDeviceCoordinates",
                       HostRange(kokkos_ctx.space, 0, nb_gcells_.size()),
                       [&](size_t idx) {
                         nb_gcells_[idx]->setDensityCenterLocation(
                             curSLPCoordi_[idx].x, curSLPCoordi_[idx].y);
                       });
  host_coords_fresh_ = true;
#endif
}

void NesterovBase::pullSlpFromDevice()
{
#ifdef ENABLE_GPU
  // On the GPU path updateGradients writes sum-grads only to device; the
  // host vectors stay at zero. With the device-resident density pipeline the
  // coord vectors are stale too — refresh them first.
  if (nb_device_ctx_) {
    pullCoordsFromDevice();
    nb_device_ctx_->syncCurSumGradsToHost(curSLPSumGrads_);
    nb_device_ctx_->syncPrevSumGradsToHost(prevSLPSumGrads_);
  }
#endif
}

void NesterovBase::commitCoordsToDeviceState(SlpSlot source)
{
#ifdef ENABLE_GPU
  if (!nb_device_ctx_) {
    return;
  }
  nb_device_ctx_->scatterToDeviceState(nbc_->getDeviceState(), source);
  nbc_->getDeviceState()->updatePinLocations();
  nbc_->getDeviceState()->markCoordsFresh();
#else
  (void) source;
#endif
}

void NesterovBase::updateDensityPenaltyFromRatio(float factor)
{
  densityPenalty_ = (densityGradSum_ != 0)
                        ? (wireLengthGradSum_ / densityGradSum_) * factor
                        : factor;
}

float NesterovBase::initDensity2(float wlCoeffX, float wlCoeffY)
{
  if (wireLengthGradSum_ == 0) {
    densityPenalty_ = npVars_->initDensityPenalty;
    nbUpdatePrevGradient(wlCoeffX, wlCoeffY);
  }

  if (wireLengthGradSum_ != 0) {
    updateDensityPenaltyFromRatio(npVars_->initDensityPenalty);
  }

  sum_overflow_binormal_ = static_cast<float>(getOverflowAreaBinormal())
                           / static_cast<float>(getNesterovInstsArea());

  sum_overflow_ = static_cast<float>(getOverflowArea())
                  / static_cast<float>(getNesterovInstsArea());

  stepLength_ = getStepLength(
      prevSLPCoordi_, prevSLPSumGrads_, curSLPCoordi_, curSLPSumGrads_);

  return stepLength_;
}

float NesterovBase::getStepLength(
    const std::vector<FloatPoint>& prevSLPCoordi_,
    const std::vector<FloatPoint>& prevSLPSumGrads_,
    const std::vector<FloatPoint>& curSLPCoordi_,
    const std::vector<FloatPoint>& curSLPSumGrads_)
{
#ifdef ENABLE_GPU
  if (nb_device_ctx_) {
    const bool a_is_prev = (&prevSLPCoordi_ == &this->prevSLPCoordi_);
    const SlpSlot coord_a = a_is_prev ? SlpSlot::Prev : SlpSlot::Cur;
    const SumGradSlot grad_a = a_is_prev ? SumGradSlot::Prev : SumGradSlot::Cur;
    const bool b_is_cur = (&curSLPCoordi_ == &this->curSLPCoordi_);
    const SlpSlot coord_b = b_is_cur ? SlpSlot::Cur : SlpSlot::Next;
    const SumGradSlot grad_b = b_is_cur ? SumGradSlot::Cur : SumGradSlot::Next;

    coordiDistance_ = nb_device_ctx_->getDistance(coord_a, coord_b);
    gradDistance_ = nb_device_ctx_->getDistance(grad_a, grad_b);
    debugPrint(log_,
               GPL,
               "getStepLength",
               1,
               "CoordinateDis {:g}, GradientDist {:g}, StepLength: {:g}",
               coordiDistance_,
               gradDistance_,
               stepLength_);
    return coordiDistance_ / gradDistance_;
  }
#endif

  coordiDistance_ = getDistance(prevSLPCoordi_, curSLPCoordi_);
  gradDistance_ = getDistance(prevSLPSumGrads_, curSLPSumGrads_);
  debugPrint(log_,
             GPL,
             "getStepLength",
             1,
             "CoordinateDis {:g}, GradientDist {:g}, StepLength: {:g}",
             coordiDistance_,
             gradDistance_,
             stepLength_);

  return coordiDistance_ / gradDistance_;
}

// to execute following function,
//
// nb_->updateGCellDensityCenterLocation(coordi); // bin update
// nb_->updateDensityFieldBin(); // bin Field update
//
// nb_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_); // WL
// update
//
void NesterovBase::updateGradients(std::vector<FloatPoint>& sumGrads,
                                   std::vector<FloatPoint>& wireLengthGrads,
                                   std::vector<FloatPoint>& densityGrads,
                                   float wlCoeffX,
                                   float wlCoeffY)
{
  if (isConverged_) {
    return;
  }

  wireLengthGradSum_ = 0;
  densityGradSum_ = 0;

  float gradSum = 0;

  debugPrint(
      log_, GPL, "updateGrad", 1, "DensityPenalty: {:g}", densityPenalty_);

  (void) wlCoeffX;
  (void) wlCoeffY;

#ifdef ENABLE_GPU
  if (nb_device_ctx_) {
    SumGradSlot target = SumGradSlot::Cur;
    SlpSlot coord_slot = SlpSlot::Cur;
    if (&sumGrads == &prevSLPSumGrads_) {
      target = SumGradSlot::Prev;
      coord_slot = SlpSlot::Prev;
    } else if (&sumGrads == &nextSLPSumGrads_) {
      target = SumGradSlot::Next;
      coord_slot = SlpSlot::Next;
    }

    if (use_device_density_) {
      // Fully device-resident: K5 WL gather (no host copy), NB-level
      // density gather over all cells (fillers included) straight into
      // d_density_grad_*. The host wireLengthGrads/densityGrads vectors
      // stay untouched — their only GPU-path consumers are the
      // TD/routability callbacks, and those modes disable this pipeline.
      nbc_->prepareDeviceWlGradients();
      nb_device_ctx_->scatterWLGradsToNB(nbc_->getDeviceState());
      nb_device_ctx_->densityGatherToNB(region_density_field_.get(),
                                        coord_slot);
    } else {
      // Host-staged: bulk-fetch into the host vectors (also keeps the
      // TD/routability single-cell callbacks fed), then push back.
      nbc_->getAllWireLengthGradientsWA(nb_gcells_, wireLengthGrads);
      density_grad_backend_->getCellGradients(nb_gcells_, densityGrads);
      nb_device_ctx_->scatterWLGradsToNB(nbc_->getDeviceState());
      nb_device_ctx_->pushDensityGradsFromHost(densityGrads);
    }
    nb_device_ctx_->gradCombine(densityPenalty_,
                                NesterovPlaceVars::minPreconditioner,
                                target,
                                wireLengthGradSum_,
                                densityGradSum_);

    debugPrint(log_,
               GPL,
               "updateGrad",
               1,
               "WireLengthGradSum: {:g}",
               wireLengthGradSum_);
    debugPrint(
        log_, GPL, "updateGrad", 1, "DensityGradSum: {:g}", densityGradSum_);
    return;
  }
#endif

  // Bulk-fetch all per-cell wirelength gradients in one backend call.
  // CPU backend: sequential per-cell pass. updateWireLengthForceWA is
  // expected to have already run.
  nbc_->getAllWireLengthGradientsWA(nb_gcells_, wireLengthGrads);
  density_grad_backend_->getCellGradients(nb_gcells_, densityGrads);

  // Two-phase: parallel per-cell compute, then deterministic serial reduce.

  const size_t numGCells = nb_gcells_.size();
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for(
      "gpl::updateGradients",
      HostRange(kokkos_ctx.space, 0, numGCells),
      [&](size_t i) {
        GCell* gCell = nb_gcells_[i];

        sumGrads[i].x
            = wireLengthGrads[i].x + densityPenalty_ * densityGrads[i].x;
        sumGrads[i].y
            = wireLengthGrads[i].y + densityPenalty_ * densityGrads[i].y;

        FloatPoint wireLengthPreCondi
            = nbc_->getWireLengthPreconditioner(gCell);
        FloatPoint densityPrecondi = getDensityPreconditioner(gCell);

        FloatPoint sumPrecondi(
            wireLengthPreCondi.x + (densityPenalty_ * densityPrecondi.x),
            wireLengthPreCondi.y + (densityPenalty_ * densityPrecondi.y));

        sumPrecondi.x
            = std::max(sumPrecondi.x, NesterovPlaceVars::minPreconditioner);
        sumPrecondi.y
            = std::max(sumPrecondi.y, NesterovPlaceVars::minPreconditioner);

        sumGrads[i].x /= sumPrecondi.x;
        sumGrads[i].y /= sumPrecondi.y;
      });

  // Serial reduce for determinism (float addition order).
  for (size_t i = 0; i < numGCells; i++) {
    wireLengthGradSum_ += std::fabs(wireLengthGrads[i].x);
    wireLengthGradSum_ += std::fabs(wireLengthGrads[i].y);

    densityGradSum_ += std::fabs(densityGrads[i].x);
    densityGradSum_ += std::fabs(densityGrads[i].y);

    gradSum += std::fabs(sumGrads[i].x) + std::fabs(sumGrads[i].y);
  }

  debugPrint(log_,
             GPL,
             "updateGrad",
             1,
             "WireLengthGradSum: {:g}",
             wireLengthGradSum_);
  debugPrint(
      log_, GPL, "updateGrad", 1, "DensityGradSum: {:g}", densityGradSum_);
  debugPrint(log_, GPL, "updateGrad", 1, "GradSum: {:g}", gradSum);
}

void NesterovBase::nbUpdatePrevGradient(float wlCoeffX, float wlCoeffY)
{
  updateGradients(
      prevSLPSumGrads_, wireLengthGrads_, densityGrads_, wlCoeffX, wlCoeffY);
}

void NesterovBase::nbUpdateCurGradient(float wlCoeffX, float wlCoeffY)
{
  updateGradients(
      curSLPSumGrads_, wireLengthGrads_, densityGrads_, wlCoeffX, wlCoeffY);
}

void NesterovBase::nbUpdateNextGradient(float wlCoeffX, float wlCoeffY)
{
  updateGradients(
      nextSLPSumGrads_, wireLengthGrads_, densityGrads_, wlCoeffX, wlCoeffY);
}

void NesterovBase::initIoHomotopyAlpha(const float target_overflow)
{
  io_homotopy_alpha_
      = IoPinBase::boundaryAlphaForOverflow(sum_overflow_, target_overflow);
  snapshot_io_homotopy_alpha_ = io_homotopy_alpha_;
}

void NesterovBase::updateIoHomotopyAlpha(const float target_overflow)
{
  io_homotopy_alpha_ = std::max(
      io_homotopy_alpha_,
      IoPinBase::boundaryAlphaForOverflow(sum_overflow_, target_overflow));
}

void NesterovBase::refreshIoCellCurGradients(
    const std::vector<const GNet*>& dirty_nets)
{
  if (isConverged_ || dirty_nets.empty()) {
    return;
  }

  std::vector<size_t> subset_indices;
  const std::vector<size_t>* indices = nullptr;
  if (&dirty_nets == &nbc_->getIoHomotopyNets()) {
    const uint64_t ver = nbc_->ioHomotopyNetsVersion();
    if (io_cell_indices_dirty_ || io_cell_indices_version_ != ver) {
      io_cell_indices_.clear();
      std::unordered_set<const GCell*> io_cells;
      for (const GNet* gNet : dirty_nets) {
        if (gNet == nullptr || gNet->isDontCare()) {
          continue;
        }
        for (const GPin* gPin : gNet->getGPins()) {
          if (!gPin->isMovableIo()) {
            if (const GCell* gCell = gPin->getGCell()) {
              io_cells.insert(gCell);
            }
          }
        }
      }
      if (!io_cells.empty()) {
        for (size_t i = 0; i < nb_gcells_.size(); ++i) {
          if (nb_gcells_[i].isNesterovBaseCommon()
              && io_cells.contains(nb_gcells_[i])) {
            io_cell_indices_.push_back(i);
          }
        }
      }
      io_cell_indices_version_ = ver;
      io_cell_indices_dirty_ = false;
    }
    indices = &io_cell_indices_;
  } else {
    // Only a subset of IO nets moved: resolve live nb_gcells_ indices via
    // db_inst_to_nb_index_ so untouched high-fanout nets (e.g. clk) are
    // skipped completely.
    for (const GNet* gNet : dirty_nets) {
      if (gNet == nullptr || gNet->isDontCare()) {
        continue;
      }
      for (const GPin* gPin : gNet->getGPins()) {
        if (gPin->isMovableIo()) {
          continue;
        }
        const GCell* gCell = gPin->getGCell();
        if (!gCell || !gCell->isInstance() || gCell->insts().empty()) {
          continue;
        }
        const auto it = db_inst_to_nb_index_.find(gCell->insts()[0]->dbInst());
        if (it != db_inst_to_nb_index_.end()) {
          subset_indices.push_back(it->second);
        }
      }
    }
    if (subset_indices.size() > 1) {
      std::ranges::sort(subset_indices);
      subset_indices.erase(std::ranges::unique(subset_indices).begin(),
                           subset_indices.end());
    }
    indices = &subset_indices;
  }

  // Only IO-incident cells need their WL and combined gradients updated;
  // curSLPDensityGrads_ is unchanged since cell/filler coordinates did not
  // move.
  const size_t n = indices->size();
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for(
      "gpl::refreshIoCellCurGradients",
      HostRange(kokkos_ctx.space, 0, n),
      [&](const std::size_t k) {
        const size_t i = (*indices)[k];
        GCell* gCell = nb_gcells_[i];
        wireLengthGrads_[i] = nbc_->getCachedWireLengthGradientWA(gCell);
        curSLPSumGrads_[i].x
            = wireLengthGrads_[i].x + densityPenalty_ * densityGrads_[i].x;
        curSLPSumGrads_[i].y
            = wireLengthGrads_[i].y + densityPenalty_ * densityGrads_[i].y;

        const FloatPoint wireLengthPreCondi
            = nbc_->getWireLengthPreconditioner(gCell);
        const FloatPoint densityPrecondi = getDensityPreconditioner(gCell);
        FloatPoint sumPrecondi(
            wireLengthPreCondi.x + (densityPenalty_ * densityPrecondi.x),
            wireLengthPreCondi.y + (densityPenalty_ * densityPrecondi.y));
        sumPrecondi.x
            = std::max(sumPrecondi.x, NesterovPlaceVars::minPreconditioner);
        sumPrecondi.y
            = std::max(sumPrecondi.y, NesterovPlaceVars::minPreconditioner);

        curSLPSumGrads_[i].x /= sumPrecondi.x;
        curSLPSumGrads_[i].y /= sumPrecondi.y;
      });
}

void NesterovBase::updateInitialPrevSLPCoordi()
{
#ifdef ENABLE_GPU
  if (nb_device_ctx_) {
    nb_device_ctx_->updateInitialPrevSLPCoordi(
        npVars_->initialPrevCoordiUpdateCoef);
    nb_device_ctx_->syncPrevSLPToHost(prevSLPCoordi_);
    commitCoordsToDeviceState(SlpSlot::Prev);
    return;
  }
#endif

  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for(
      "gpl::updateInitialCoordinates",
      HostRange(kokkos_ctx.space, 0, nb_gcells_.size()),
      [&](size_t i) {
        GCell* curGCell = nb_gcells_[i];

        if (curGCell->isLocked()) {
          prevSLPCoordi_[i] = curSLPCoordi_[i];
          return;
        }

        float prevCoordiX
            = curSLPCoordi_[i].x
              - (npVars_->initialPrevCoordiUpdateCoef * curSLPSumGrads_[i].x);

        float prevCoordiY
            = curSLPCoordi_[i].y
              - (npVars_->initialPrevCoordiUpdateCoef * curSLPSumGrads_[i].y);

        FloatPoint newCoordi(
            getDensityCoordiLayoutInsideX(curGCell, prevCoordiX),
            getDensityCoordiLayoutInsideY(curGCell, prevCoordiY));

        prevSLPCoordi_[i] = newCoordi;
      });
}

void NesterovBase::updateDensityCenterCur()
{
  updateGCellDensityCenterLocation(curCoordi_);
}
void NesterovBase::updateDensityCenterCurSLP()
{
  updateGCellDensityCenterLocation(curSLPCoordi_);
}
void NesterovBase::updateDensityCenterPrevSLP()
{
  updateGCellDensityCenterLocation(prevSLPCoordi_);
}
void NesterovBase::updateDensityCenterNextSLP()
{
  updateGCellDensityCenterLocation(nextSLPCoordi_);
}

void NesterovBase::resetMinSumOverflow()
{
  // reset the divergence detect conditions
  minSumOverflow_ = 1e30;
  hpwlWithMinSumOverflow_ = 1e30;
  prev_reported_overflow_ = 0;
  prev_reported_hpwl_ = 0;
}

float NesterovBase::getPhiCoef(float scaledDiffHpwl) const
{
  debugPrint(
      log_, GPL, "getPhiCoef", 1, "InputScaleDiffHPWL: {:g}", scaledDiffHpwl);

  float retCoef = (scaledDiffHpwl < 0)
                      ? nbVars_.maxPhiCoef
                      : nbVars_.maxPhiCoef
                            * pow(nbVars_.maxPhiCoef, scaledDiffHpwl * -1.0);
  retCoef = std::max(nbVars_.minPhiCoef, retCoef);
  return retCoef;
}

float NesterovBase::getOverflowDenominator(const int iter) const
{
  // In a macro dominated design like mock-array you may be placing
  // very few std cells in a sea of fixed macros.  The overflow denominator
  // may be quite small and prevent convergence.  This is mostly due
  // to our limited ability to move instances off macros cleanly.  As that
  // improves this should no longer be needed.
  const float fractionOfMaxIters
      = static_cast<float>(iter) / npVars_->maxNesterovIter;
  return std::max(static_cast<float>(getNesterovInstsArea()),
                  fractionOfMaxIters * pb_->nonPlaceInstsArea() * 0.05f);
}

float NesterovBase::getCurrentSumOverflow(const int iter) const
{
  return getOverflowArea() / getOverflowDenominator(iter);
}

void NesterovBase::rotateIter(const int iter)
{
  if (isConverged_) {
    return;
  }

  // swap vector pointers
  std::swap(prevSLPCoordi_, curSLPCoordi_);
  std::swap(prevSLPSumGrads_, curSLPSumGrads_);

  // Prevent locked instances from moving
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for(
      "gpl::preserveLockedCoordinates",
      HostRange(kokkos_ctx.space, 0, nb_gcells_.size()),
      [&](size_t k) {
        if (nb_gcells_[k]->isInstance() && nb_gcells_[k]->isLocked()) {
          nextSLPCoordi_[k] = curSLPCoordi_[k];
          nextSLPSumGrads_[k] = curSLPSumGrads_[k];
          nextCoordi_[k] = curCoordi_[k];
        }
      });

  std::swap(curSLPCoordi_, nextSLPCoordi_);
  std::swap(curSLPSumGrads_, nextSLPSumGrads_);

  std::swap(curCoordi_, nextCoordi_);

  const float overflowDenominator = getOverflowDenominator(iter);

  sum_overflow_binormal_ = getOverflowAreaBinormal() / overflowDenominator;
  sum_overflow_ = getOverflowArea() / overflowDenominator;

#ifdef ENABLE_GPU
  if (nb_device_ctx_) {
    nb_device_ctx_->rotateForNextIter();
  }
#endif
}

void NesterovBase::finishNextIter(const int iter)
{
  if (isConverged_) {
    return;
  }

  int64_t hpwl = nbc_->getHpwl();

  float hpwl_percent_change = 0.0;
  if (iter == 0 || iter % 10 == 0) {
    if (prev_reported_hpwl_ != 0) {
      hpwl_percent_change = (static_cast<double>(hpwl - prev_reported_hpwl_)
                             / static_cast<double>(prev_reported_hpwl_))
                            * 100.0;
    }
    prev_reported_hpwl_ = hpwl;
    prev_reported_overflow_ = sum_overflow_;

    std::string group_name;
    if (pb_->getGroup()) {
      group_name = fmt::format(" ({})", pb_->getGroup()->getName());
    }

    if ((iter == 0 || reprint_iter_header_) && !pb_->getGroup()) {
      if (iter == 0) {
        log_->info(GPL, 31, "HPWL: Half-Perimeter Wirelength");
      }

      const std::string nesterov_header
          = fmt::format("{:>9} | {:>8} | {:>13} | {:>8} | {:>9} | {:>5}",
                        "Iteration",
                        "Overflow",
                        "HPWL (um)",
                        "HPWL(%)",
                        "Penalty",
                        "Group");

      log_->report(nesterov_header);
      log_->report(
          "---------------------------------------------------------------");

      reprint_iter_header_ = false;
    }

    dbBlock* block = pb_->db()->getChip()->getBlock();
    log_->report("{:9d} | {:8.4f} | {:13.6e} | {:+7.2f}% | {:9.2e} | {:>5}",
                 iter,
                 sum_overflow_,
                 block->dbuToMicrons(hpwl),
                 hpwl_percent_change,
                 densityPenalty_,
                 group_name);
  }

  float phiCoef = getPhiCoef(static_cast<float>(hpwl - prev_hpwl_)
                             / npVars_->referenceHpwl);
  phiCoef_ = phiCoef;
  debugPrint(log_, GPL, "updateNextIter", 1, "PreviousHPWL: {}", prev_hpwl_);
  debugPrint(log_, GPL, "updateNextIter", 1, "NewHPWL: {}", hpwl);
  debugPrint(log_, GPL, "updateNextIter", 1, "PhiCoef: {:g}", phiCoef);
  // curSLPSumGrads_ is host-stale on the device-resident path (grads live on
  // the GPU and are pulled back only at snapshot boundaries), so the norm
  // would read as 0 there — print it only when the host vector is live.
  if (!nb_device_ctx_) {
    debugPrint(log_,
               GPL,
               "updateNextIter",
               1,
               "Gradient: {:g}",
               getSecondNorm(curSLPSumGrads_));
  }
  debugPrint(log_, GPL, "updateNextIter", 1, "Phi: {:g}", getSumPhi());
  debugPrint(log_, GPL, "updateNextIter", 1, "Overflow: {:g}", sum_overflow_);

  densityPenalty_ *= phiCoef;
  prev_hpwl_ = hpwl;

  if (iter > 50 && minSumOverflow_ > sum_overflow_) {
    minSumOverflow_ = sum_overflow_;
    hpwlWithMinSumOverflow_ = prev_hpwl_;
  }
}

bool NesterovBase::nesterovUpdateStepLength()
{
  if (isConverged_) {
    return true;
  }

  float newStepLength = getStepLength(
      curSLPCoordi_, curSLPSumGrads_, nextSLPCoordi_, nextSLPSumGrads_);

  debugPrint(log_, GPL, "np", 1, "NewStepLength: {:g}", newStepLength);

  if (gradDistance_ == 0.0f && coordiDistance_ > 0.0f) {
    // A sub-DBU step can leave integer-truncated gradients unchanged; keep
    // stepLength_ and accept the step instead of flagging 1/0 as divergence.
    return false;
  }

  if (std::isnan(newStepLength) || std::isinf(newStepLength)) {
    isDiverged_ = true;
    return false;
  }

  if (newStepLength > stepLength_ * 0.95) {
    stepLength_ = newStepLength;
    return false;
  }
  if (newStepLength < 0.01) {
    stepLength_ = 0.01;
    return false;
  }

  stepLength_ = newStepLength;

  return true;
}

void NesterovBase::nesterovUpdateCoordinates(float coeff)
{
  if (isConverged_) {
    return;
  }

#ifdef ENABLE_GPU
  if (nb_device_ctx_) {
    nb_device_ctx_->nesterovCoordUpdate(stepLength_, coeff);
    if (use_device_density_) {
      // Device-resident density pipeline: scatter + Poisson stay on device;
      // only the overflow scalars (and optionally sumPhi) come back. Host
      // coords/bins go stale — cold paths refresh via pullCoordsFromDevice.
      const bool want_sum_phi = log_->debugCheck(GPL, "updateNextIter", 1);
      const NesterovDeviceContext::DensityIterResult r
          = nb_device_ctx_->densitySolveIteration(
              region_density_field_.get(), SlpSlot::Next, want_sum_phi);
      bg_.setOverflowAreas(static_cast<int64_t>(r.overflow_area_binormal),
                           static_cast<int64_t>(r.overflow_area));
      sumPhi_ = r.sum_phi;
      commitCoordsToDeviceState(SlpSlot::Next);
      host_coords_fresh_ = false;
      return;
    }
    nb_device_ctx_->syncCoordsToHost(nextSLPCoordi_, nextCoordi_);
    updateGCellDensityCenterLocation(nextSLPCoordi_);
    updateDensityFieldBin();
    commitCoordsToDeviceState(SlpSlot::Next);
    return;
  }
#endif

  // fill in nextCoordinates with given stepLength_
  // Independent writes to nextCoordi_[k] / nextSLPCoordi_[k] — trivially
  // parallel, bit-identical to the serial version.
  const size_t numGCells = nb_gcells_.size();
  const auto& kokkos_ctx = nbc_->getKokkosContext();
  Kokkos::parallel_for(
      "gpl::updateCoordinates",
      HostRange(kokkos_ctx.space, 0, numGCells),
      [&](size_t k) {
        GCell* curGCell = nb_gcells_[k];
        if (curGCell->isLocked()) {
          nextCoordi_[k] = curCoordi_[k];
          nextSLPCoordi_[k] = curSLPCoordi_[k];
          return;
        }

        FloatPoint nextCoordi(
            curSLPCoordi_[k].x + stepLength_ * curSLPSumGrads_[k].x,
            curSLPCoordi_[k].y + stepLength_ * curSLPSumGrads_[k].y);

        FloatPoint nextSLPCoordi(
            nextCoordi.x + coeff * (nextCoordi.x - curCoordi_[k].x),
            nextCoordi.y + coeff * (nextCoordi.y - curCoordi_[k].y));

        nextCoordi_[k]
            = FloatPoint(getDensityCoordiLayoutInsideX(curGCell, nextCoordi.x),
                         getDensityCoordiLayoutInsideY(curGCell, nextCoordi.y));

        nextSLPCoordi_[k] = FloatPoint(
            getDensityCoordiLayoutInsideX(curGCell, nextSLPCoordi.x),
            getDensityCoordiLayoutInsideY(curGCell, nextSLPCoordi.y));
      });

  // Update Density
  updateGCellDensityCenterLocation(nextSLPCoordi_);
  updateDensityFieldBin();
}

void NesterovBase::nesterovAdjustPhi()
{
  if (isConverged_) {
    return;
  }

  // dynamic adjustment for
  // better convergence with
  // large designs
  if (!nbVars_.isMaxPhiCoefChanged && sum_overflow_ < 0.35f) {
    nbVars_.isMaxPhiCoefChanged = true;
    nbVars_.maxPhiCoef *= 0.99;
  }
  // keep maxPhiCoef > 1.0, avoid decreasing densityPenalty
  if (nbVars_.maxPhiCoef <= 1.0f) {
    nbVars_.maxPhiCoef = 1.01f;
  }
}

void NesterovBase::saveSnapshot()
{
  // IO pins continue advancing while any region is unconverged, so always
  // snapshot IoPinBase even if nbVec_[0] itself has already converged.
  if (io_) {
    io_->saveSnapshot();
    io_snapshot_saved_ = true;
  }
  if (isConverged_) {
    return;
  }

  // Pull from device so the subsequent revertToSnapshot pushes back real
  // values, not zeros.
  pullSlpFromDevice();

  // Save snapshot for divergence recovery.
  snapshotCoordi_ = curCoordi_;
  snapshotSLPCoordi_ = curSLPCoordi_;
  snapshotSLPSumGrads_ = curSLPSumGrads_;
  snapshotPrevSLPSumGrads_ = prevSLPSumGrads_;
  snapshotDensityPenalty_ = densityPenalty_;
  snapshotStepLength_ = stepLength_;
  snapshot_io_homotopy_alpha_ = io_homotopy_alpha_;
  snapshot_saved_ = true;
}

bool NesterovBase::checkConvergence(int gpl_iter_count,
                                    RouteBase* rb,
                                    IoPinBase* io)
{
  if (isConverged_) {
    return true;
  }
  if (sum_overflow_ <= npVars_->targetOverflow) {
    const bool has_group = pb_->getGroup();
    const std::string group_name = has_group ? pb_->getGroup()->getName() : "";
    const int final_iter = gpl_iter_count;
    dbBlock* block = pb_->db()->getChip()->getBlock();

    log_->report("{:9d} | {:8.4f} | {:13.6e} | {:>8} | {:9.2e} | {:>5}",
                 final_iter,
                 sum_overflow_,
                 block->dbuToMicrons(nbc_->getHpwl()),
                 "",  // No % delta
                 densityPenalty_,
                 group_name);
    log_->report(
        "---------------------------------------------------------------");

    if (has_group) {
      log_->info(GPL,
                 1016,
                 "Region '{}' placement finished at iteration {}",
                 group_name,
                 final_iter);
    } else {
      log_->info(
          GPL, 1001, "Global placement finished at iteration {}", final_iter);
      log_->metric("gpl__convergence__iteration", final_iter);
    }

    if (npVars_->routability_driven_mode) {
      if (io) {
        io->updateDb();
      } else {
        updateDbIoPins();
      }
      rb->calculateRudyTiles();
      rb->updateRudyAverage(false);
      log_->info(GPL,
                 1005,
                 "Routability final weighted congestion: {:.4f}",
                 rb->getRudyAverage());
      log_->metric("gpl__routability__congestion", rb->getRudyAverage());
    }

    log_->info(GPL,
               1002,
               "Placed Cell Area            {:10.4f}",
               block->dbuAreaToMicrons(getNesterovInstsArea()));

    log_->info(GPL,
               1003,
               "Available Free Area         {:10.4f}",
               block->dbuAreaToMicrons(whiteSpaceArea_));

    log_->info(GPL,
               1004,
               "Minimum Feasible Density        {:.4f} (cell_area / free_area)",
               uniformTargetDensity_);

    // The target density should not fall below the uniform density,
    // which is the lower bound: instance_area / whitespace_area.
    // Values below this lead to negative filler area (physically invalid).
    //
    // While the theoretical upper bound is 1.0 (fully using all whitespace),
    // a practical way to define the target density may be based on desired
    // whitespace usage: instance_area / (whitespace_area * usage).
    log_->info(GPL, 1006, "  Suggested Target Densities:");
    log_->info(
        GPL,
        1007,
        "    - For 90% usage of free space: {:.4f}",
        static_cast<double>(getNesterovInstsArea()) / (whiteSpaceArea_ * 0.90));

    log_->info(
        GPL,
        1008,
        "    - For 80% usage of free space: {:.4f}",
        static_cast<double>(getNesterovInstsArea()) / (whiteSpaceArea_ * 0.80));

    if (static_cast<double>(getNesterovInstsArea()) / (whiteSpaceArea_ * 0.50)
        <= 1.0) {
      log_->info(GPL,
                 1009,
                 "    - For 50% usage of free space: {:.4f}",
                 static_cast<double>(getNesterovInstsArea())
                     / (whiteSpaceArea_ * 0.50));
    }

    if (uniformTargetDensity_ > 0.95f) {
      log_->warn(GPL,
                 1015,
                 "High uniform density (>{:.2f}) may cause congestion or "
                 "legalization issues.",
                 uniformTargetDensity_);
    }

    const auto& kokkos_ctx = nbc_->getKokkosContext();
    Kokkos::parallel_for("gpl::lockConvergedCells",
                         HostRange(kokkos_ctx.space, 0, nb_gcells_.size()),
                         [&](std::size_t index) {
                           auto it = nb_gcells_.begin() + index;
                           auto& gCell
                               = *it;  // Host iteration over the placement data
                           if (!gCell->isInstance()) {
                             return;
                           }
                           gCell->lock();
                         });

    isConverged_ = true;
    return true;
  }

  return false;
}

bool NesterovBase::checkDivergence()
{
  if (sum_overflow_ < 0.2f && sum_overflow_ - minSumOverflow_ >= 0.02f
      && hpwlWithMinSumOverflow_ * 1.2f < prev_hpwl_) {
    isDiverged_ = true;
    log_->warn(GPL, 323, "Divergence detected between consecutive iterations");
  }

  // Check if both overflow and HPWL increase.
  //
  // This holds at any overflow. It used to be gated on the descent having
  // reached 0.2, which was standing in for "not across a routability revert" -
  // a revert resets minSumOverflow_, so the gate stayed shut until overflow
  // came back down. revertToSnapshot() now clears the reported baseline
  // itself, so the gate is no longer load bearing, and a design whose overflow
  // stalls above 0.2 is no longer left with divergence detection switched off
  // for the rest of the run.
  if (prev_reported_overflow_ > 0 && prev_reported_hpwl_ > 0) {
    const float overflow_change = sum_overflow_ - prev_reported_overflow_;
    float hpwl_increase = (static_cast<float>(prev_hpwl_ - prev_reported_hpwl_))
                          / static_cast<float>(prev_reported_hpwl_);

    const float overflow_acceptance = 0.05f;
    const float hpwl_acceptance = 0.25f;
    if (overflow_change >= overflow_acceptance
        && hpwl_increase >= hpwl_acceptance) {
      isDiverged_ = true;
      log_->warn(GPL,
                 324,
                 "Divergence detected between reported values. Overflow "
                 "change: {:g}, HPWL increase: {:g}%.",
                 overflow_change,
                 hpwl_increase * 100.0f);
    }
  }

  return isDiverged_;
}

bool NesterovBase::revertToSnapshot()
{
  if (io_ && io_snapshot_saved_) {
    io_->revertToSnapshot();
    io_->placeGPins(IoPinBase::Iterate::kCur);
  }
  if (isConverged_ || !snapshot_saved_) {
    return true;
  }
  // CPU semantics keep the pre-revert prevSLP coords (they are NOT part of
  // the snapshot) and push them back to device below. With the
  // device-resident pipeline the host copies are stale — refresh first.
  pullCoordsFromDevice();
  // revert back the current density penality
  curCoordi_ = snapshotCoordi_;
  curSLPCoordi_ = snapshotSLPCoordi_;
  curSLPSumGrads_ = snapshotSLPSumGrads_;
  prevSLPSumGrads_ = snapshotPrevSLPSumGrads_;
  densityPenalty_ = snapshotDensityPenalty_;
  stepLength_ = snapshotStepLength_;
  io_homotopy_alpha_ = snapshot_io_homotopy_alpha_;
  nbc_->setRegionIoHomotopyAlpha(region_idx_, io_homotopy_alpha_);

  updateGCellDensityCenterLocation(curCoordi_);
  updateDensityFieldBin();

#ifdef ENABLE_GPU
  if (nb_device_ctx_) {
    nb_device_ctx_->syncCoordsToDevice(curSLPCoordi_,
                                       prevSLPCoordi_,
                                       curCoordi_,
                                       curSLPSumGrads_,
                                       prevSLPSumGrads_);
    commitCoordsToDeviceState(SlpSlot::Cur);
    host_coords_fresh_ = true;
  }
#endif

  isDiverged_ = false;

  // A revert moves overflow and HPWL discontinuously, so the reported values
  // carried over from before it describe a placement that no longer exists.
  // Divergence is a claim about a trend, and there is no trend across a jump:
  // clear the baseline so the next comparison starts from where the revert
  // landed.
  prev_reported_hpwl_ = 0;
  prev_reported_overflow_ = 0;

  return true;
}

void NesterovBaseCommon::moveGCell(odb::dbInst* db_inst)
{
  auto it = db_inst_to_nbc_index_map_.find(db_inst);
  if (it == db_inst_to_nbc_index_map_.end()) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "warning: db_inst {} not found in db_inst_to_nbc_index_map_",
               db_inst->getName());
    return;
  }

  GCell* gcell = getGCellByIndex(it->second);
  odb::dbBox* bbox = db_inst->getBBox();
  gcell->setAllLocations(
      bbox->xMin(), bbox->yMin(), bbox->xMax(), bbox->yMax());
#ifdef ENABLE_GPU
  if (device_state_) {
    device_state_->invalidateCoords();
  }
#endif
}

void NesterovBaseCommon::resizeGCell(odb::dbInst* db_inst)
{
  auto it = db_inst_to_nbc_index_map_.find(db_inst);
  if (it == db_inst_to_nbc_index_map_.end()) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "warning: db_inst {} not found in db_inst_to_nbc_index_map_",
               db_inst->getName());
    return;
  }

  GCell* gcell = getGCellByIndex(it->second);
  if (!gcell->contains(db_inst)) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "warning: gcell {} found in db_inst_map_ as {}",
               gcell->getName(),
               db_inst->getName());
  }

  int64_t prevCellArea
      = static_cast<int64_t>(gcell->dx()) * static_cast<int64_t>(gcell->dy());

  // pull new instance dimensions from DB
  for (Instance* inst : gcell->insts()) {
    inst->copyDbLocation(pbc_.get());
  }
  // update gcell
  gcell->updateLocations();
  gcell->setAreaChangeType(GCell::GCellChange::kTimingDriven);
#ifdef ENABLE_GPU
  if (device_state_) {
    device_state_->invalidateCoords();
  }
#endif

  int64_t newCellArea
      = static_cast<int64_t>(gcell->dx()) * static_cast<int64_t>(gcell->dy());
  int64_t area_change = newCellArea - prevCellArea;
  delta_area_ += area_change;
  if (area_change > 0) {
    gcell->setAreaChangeType(GCell::GCellChange::kUpsize);
  } else if (area_change < 0) {
    gcell->setAreaChangeType(GCell::GCellChange::kDownsize);
  } else {
    gcell->setAreaChangeType(GCell::GCellChange::kResizeNoChange);
  }
}

std::optional<NesterovBase::SlpState> NesterovBase::getSlpState(
    odb::dbInst* db_inst)
{
  const auto it = db_inst_to_nb_index_.find(db_inst);
  if (it == db_inst_to_nb_index_.end()) {
    return std::nullopt;
  }
  pullSlpFromDevice();
  const size_t k = it->second;
  return SlpState{prevSLPCoordi_[k],
                  prevSLPSumGrads_[k],
                  curSLPCoordi_[k],
                  curSLPSumGrads_[k]};
}

void NesterovBase::updateGCellState()
{
  for (auto& db_inst : new_instances_) {
    auto db_it = db_inst_to_nb_index_.find(db_inst);
    if (db_it != db_inst_to_nb_index_.end()) {
      size_t gcells_index = db_it->second;
      GCellHandle& handle = nb_gcells_[gcells_index];
      GCell* gcell = handle;

      for (auto& gpin : gcell->gPins()) {
        gpin->getPbPin()->updateCoordi(gpin->getPbPin()->getDbITerm());
        gpin->updateCoordi();
      }

      // analogous to NesterovBase::updateDensitySize()
      float scaleX = 0, scaleY = 0;
      float densitySizeX = 0, densitySizeY = 0;
      if (gcell->dx() < REPLACE_SQRT2 * bg_.getBinSizeX()) {
        scaleX = static_cast<float>(gcell->dx())
                 / static_cast<float>(REPLACE_SQRT2 * bg_.getBinSizeX());
        densitySizeX = REPLACE_SQRT2 * static_cast<float>(bg_.getBinSizeX());
      } else {
        scaleX = 1.0;
        densitySizeX = gcell->dx();
      }

      if (gcell->dy() < REPLACE_SQRT2 * bg_.getBinSizeY()) {
        scaleY = static_cast<float>(gcell->dy())
                 / static_cast<float>(REPLACE_SQRT2 * bg_.getBinSizeY());
        densitySizeY = REPLACE_SQRT2 * static_cast<float>(bg_.getBinSizeY());
      } else {
        scaleY = 1.0;
        densitySizeY = gcell->dy();
      }

      gcell->setDensitySize(densitySizeX, densitySizeY);
      gcell->setSmoothingScale(scaleX * scaleY);

      // analogous to NesterovBase::initDensity1()
      updateDensityCoordiLayoutInside(gcell);
      const FloatPoint pt(gcell->dCx(), gcell->dCy());
      curSLPCoordi_[gcells_index] = prevSLPCoordi_[gcells_index]
          = curCoordi_[gcells_index] = initCoordi_[gcells_index] = pt;
      if (snapshot_saved_) {
        snapshotCoordi_[gcells_index] = snapshotSLPCoordi_[gcells_index] = pt;
      }

      // Gradients are left to NesterovPlace::refreshCurGradients(), which
      // evaluates every GCell once the whole repair has landed. The prev slot
      // needs no seeding: only init() reads it, and updateNextIter() rotates
      // it out before the next read.
    } else {
      // Not finding a db_inst in the map should not be a problem. Just ignore
      // Occurs when instance created and destroyed in same iteration.
      // destroyCbkGCell() now drops such entries, so this is not expected.
      debugPrint(log_,
                 GPL,
                 "callbacks",
                 1,
                 "warning: updateGCellState, db_inst not found in "
                 "db_inst_to_nb_index_");
    }
  }
  new_instances_.clear();
}

void NesterovBase::createCbkGCell(odb::dbInst* db_inst, size_t stor_index)
{
  debugPrint(log_,
             GPL,
             "callbacks",
             2,
             "NesterovBase {}: createGCell {}",
             pb_->getGroup() ? pb_->getGroup()->getName() : "Top-level",
             db_inst->getName());
  auto gcell = nbc_->getGCellByIndex(stor_index);
  if (gcell != nullptr) {
    new_instances_.insert(db_inst);
    nb_gcells_.emplace_back(nbc_.get(), stor_index);
    size_t gcells_index = nb_gcells_.size() - 1;
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "NesterovBase {}: createGCell {}, index: {}",
               pb_->getGroup() ? pb_->getGroup()->getName() : "Top-level",
               db_inst->getName(),
               gcells_index);
    db_inst_to_nb_index_[db_inst] = gcells_index;
    appendParallelVectors();
    io_cell_indices_dirty_ = true;
  } else {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "Error. Trying to create gCell but it is nullptr!");
  }
}

size_t NesterovBaseCommon::createCbkGCell(odb::dbInst* db_inst)
{
  debugPrint(
      log_, GPL, "callbacks", 2, "NBC createCbkGCell {}", db_inst->getName());
  Instance pb_inst(db_inst, pbc_.get(), log_);

  pb_insts_stor_.push_back(pb_inst);
  GCell gcell(&pb_insts_stor_.back());
  gCellStor_.push_back(gcell);
  GCell* gcell_ptr = &gCellStor_.back();
  gCellMap_[gcell_ptr->insts()[0]] = gcell_ptr;
  db_inst_to_nbc_index_map_[db_inst] = gCellStor_.size() - 1;

  int64_t area_change = static_cast<int64_t>(gcell_ptr->dx())
                        * static_cast<int64_t>(gcell_ptr->dy());
  delta_area_ += area_change;
  new_gcells_count_++;
  gcell_ptr->setAreaChangeType(GCell::GCellChange::kNewInstance);
  return gCellStor_.size() - 1;
}

void NesterovBaseCommon::createCbkGNet(odb::dbNet* db_net, bool skip_io_mode)
{
  debugPrint(log_, GPL, "callbacks", 3, "NBC createGNet");
  Net gpl_net(db_net, skip_io_mode);
  pb_nets_stor_.push_back(gpl_net);
  GNet gnet(&pb_nets_stor_.back());
  gNetStor_.push_back(gnet);
  GNet* gnet_ptr = &gNetStor_.back();
  gNetMap_[gnet_ptr->getPbNet()] = gnet_ptr;
  db_net_to_index_map_[db_net] = gNetStor_.size() - 1;
}

void NesterovBaseCommon::createCbkITerm(odb::dbITerm* iTerm)
{
  debugPrint(log_, GPL, "callbacks", 3, "NBC createITerm");
  Pin gpl_pin(iTerm);
  pb_pins_stor_.push_back(gpl_pin);
  GPin gpin(&pb_pins_stor_.back());
  gPinStor_.push_back(gpin);
  GPin* gpin_ptr = &gPinStor_.back();
  gPinMap_[gpin_ptr->getPbPin()] = gpin_ptr;
  db_iterm_to_index_map_[iTerm] = gPinStor_.size() - 1;
}

// assuming fixpointers will be called later
//  maintaining consistency in NBC::gcellStor_ and NB::gCells_
std::optional<std::pair<odb::dbInst*, size_t>> NesterovBase::destroyCbkGCell(
    odb::dbInst* db_inst)
{
  debugPrint(log_,
             GPL,
             "callbacks",
             2,
             "NesterovBase {}: destroyCbkGCell {}",
             pb_->getGroup() ? pb_->getGroup()->getName() : "Top-level",
             db_inst->getName());
  // An instance created and destroyed before updateGCellState() runs must not
  // be seeded later through a stale pointer.
  new_instances_.erase(db_inst);

  auto db_it = db_inst_to_nb_index_.find(db_inst);
  if (db_it == db_inst_to_nb_index_.end()) {
    // not found
    return std::nullopt;
  }

  const size_t last_index = nb_gcells_.size() - 1;
  const size_t gcell_index = db_it->second;
  debugPrint(
      log_,
      GPL,
      "callbacks",
      2,
      "NesterovBase {}: destroyCbkGCell {}, last_index {}, gcell_index {}",
      pb_->getGroup() ? pb_->getGroup()->getName() : "Top-level",
      db_inst->getName(),
      last_index,
      gcell_index);

  GCellHandle& handle = nb_gcells_[gcell_index];

  if (handle->isFiller()) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "error: trying to destroy filler gcell during callback!");
    return std::nullopt;
  }

  if (gcell_index != last_index) {
    std::swap(nb_gcells_[gcell_index], nb_gcells_[last_index]);
  }
  swapAndPopParallelVectors(gcell_index, last_index);
  nb_gcells_.pop_back();
  db_inst_to_nb_index_.erase(db_it);

  // From now on gcell_index is the index for the replacement (previous last
  // element)
  size_t replacer_index = gcell_index;
  if (replacer_index != last_index) {
    rebindHandleIndex(replacer_index);
  }
  io_cell_indices_dirty_ = true;

  return nbc_->destroyCbkGCell(db_inst);
}

bool NesterovBase::updateHandle(odb::dbInst* db_inst, size_t handle)
{
  auto it = db_inst_to_nb_index_.find(db_inst);
  if (it == db_inst_to_nb_index_.end()) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "NesterovBase {} updateHandle: dbInst {} not found in NB map!",
               pb_->getGroup() ? pb_->getGroup()->getName() : "Top-level",
               db_inst->getName());
    return false;
  }
  nb_gcells_[it->second].updateHandle(nbc_.get(), handle);
  return true;
}

std::optional<std::pair<odb::dbInst*, size_t>>
NesterovBaseCommon::destroyCbkGCell(odb::dbInst* db_inst)
{
  auto it = db_inst_to_nbc_index_map_.find(db_inst);
  if (it == db_inst_to_nbc_index_map_.end()) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "warn db_inst ({}) not found in db_inst_to_NBC_index_map_ when "
               "trying to "
               "destroy GCell on NBC",
               db_inst->getName());
    return std::nullopt;
  }

  size_t index_remove = it->second;
  db_inst_to_nbc_index_map_.erase(it);

  size_t last_index = gCellStor_.size() - 1;

  std::optional<std::pair<odb::dbInst*, size_t>> replacement = std::nullopt;
  if (index_remove != last_index) {
    std::swap(gCellStor_[index_remove], gCellStor_[last_index]);

    odb::dbInst* swapped_inst = gCellStor_[index_remove].insts()[0]->dbInst();
    db_inst_to_nbc_index_map_[swapped_inst] = index_remove;
    replacement = {swapped_inst, index_remove};
  } else {
    replacement = {nullptr, index_remove};
  }

  int64_t area_change = static_cast<int64_t>(gCellStor_.back().dx())
                        * static_cast<int64_t>(gCellStor_.back().dy());
  delta_area_ -= area_change;
  deleted_gcells_count_++;

  gCellStor_.pop_back();
  return replacement;
}

void NesterovBase::cutFillerCells(int64_t inflation_area)
{
  // Snapshots per-filler host vector state below — must be fresh.
  pullCoordsFromDevice();
  dbBlock* block = pb_->db()->getChip()->getBlock();
  if (inflation_area < 0) {
    log_->warn(GPL,
               313,
               "Negative area provided to remove fillers: {}. Expected "
               "positive value, ignoring.",
               block->dbuAreaToMicrons(inflation_area));
    return;
  }

  int removed_count = 0;
  const int64_t single_filler_area = getFillerCellArea();
  const int64_t max_fllers_to_remove
      = std::min(inflation_area / single_filler_area,
                 static_cast<int64_t>(fillerStor_.size()));

  int64_t filler_area_before_removal = totalFillerArea_;
  size_t num_filler_before_removal = fillerStor_.size();
  int64_t availableFillerArea = single_filler_area * fillerStor_.size();
  int64_t originalInflationArea = inflation_area;

  for (int i = nb_gcells_.size() - 1;
       i >= 0 && removed_count < max_fllers_to_remove;
       --i) {
    if (nb_gcells_[i]->isFiller()) {
      destroyFillerGCell(i);
      availableFillerArea -= single_filler_area;
      inflation_area -= single_filler_area;
      ++removed_count;
    }
  }

  totalFillerArea_ = availableFillerArea;

  if (single_filler_area * fillerStor_.size() != totalFillerArea_) {
    log_->warn(GPL,
               312,
               "Unexpected filler area! The value {}, should be equal to "
               "totalFillerArea_ {}.",
               block->dbuAreaToMicrons(single_filler_area * fillerStor_.size()),
               block->dbuAreaToMicrons(totalFillerArea_));
  }

  debugPrint(log_,
             GPL,
             "routability",
             1,
             "Removing fillers, count: Before: {}, After: {} ({:+.2f}%)",
             num_filler_before_removal,
             fillerStor_.size(),
             (num_filler_before_removal != 0)
                 ? (static_cast<double>(
                        static_cast<int64_t>(fillerStor_.size())
                        - static_cast<int64_t>(num_filler_before_removal))
                    / num_filler_before_removal * 100.0)
                 : 0.0);

  debugPrint(
      log_,
      GPL,
      "routability",
      1,
      "Filler area (um^2)     : Before: {:.3f}, After: {:.3f} ({:+.2f}%)",
      block->dbuAreaToMicrons(filler_area_before_removal),
      block->dbuAreaToMicrons(totalFillerArea_),
      (filler_area_before_removal != 0)
          ? (static_cast<double>(totalFillerArea_ - filler_area_before_removal)
             / filler_area_before_removal * 100.0)
          : 0.0);

  int64_t removedFillerArea = single_filler_area * removed_count;
  int64_t remainingInflationArea = originalInflationArea - removedFillerArea;

  debugPrint(log_,
             GPL,
             "routability",
             1,
             "Removed fillers count: {}, area removed: {:.3f} um^2. Remaining "
             "area to be "
             "compensated by modifying density: {:.3f} um^2",
             removed_count,
             block->dbuAreaToMicrons(removedFillerArea),
             block->dbuAreaToMicrons(remainingInflationArea));

  if (remainingInflationArea > single_filler_area) {
    int64_t totalGCellArea = getNesterovInstsArea() + removedFillerArea
                             + totalFillerArea_ + remainingInflationArea;
    setTargetDensity(static_cast<float>(totalGCellArea)
                     / static_cast<float>(getWhiteSpaceArea()));
    movableArea_ = whiteSpaceArea_ * targetDensity_;
    debugPrint(
        log_, GPL, "routability", 1, "New target density: {}", targetDensity_);
  }

  // nb_gcells_ has shrunk; rebuild the GPU device context against the new
  // size so subsequent Nesterov iterations keep running on the GPU instead
  // of silently falling through the nb_device_ctx_ guards on the CPU path.
  rebuildNbDeviceCtx();
}

void NesterovBase::ensureFillerIndexMap()
{
  if (filler_stor_index_to_nb_index_.size() == fillerStor_.size()) {
    return;
  }
  filler_stor_index_to_nb_index_.assign(fillerStor_.size(), 0);
  for (size_t idx = 0; idx < nb_gcells_.size(); ++idx) {
    if (!nb_gcells_[idx].isNesterovBaseCommon()) {
      filler_stor_index_to_nb_index_[nb_gcells_[idx].getStorageIndex()] = idx;
    }
  }
}

void NesterovBase::destroyFillerGCell(size_t nb_index_remove)
{
  ensureFillerIndexMap();
  debugPrint(log_,
             GPL,
             "callbacks",
             2,
             "destroy filler nb index: {}, nb_gcells_ size: {}",
             nb_index_remove,
             nb_gcells_.size());
  size_t stor_last_index = fillerStor_.size() - 1;
  GCellHandle& gcell_remove = nb_gcells_[nb_index_remove];
  size_t stor_index_remove = gcell_remove.getStorageIndex();
  if (!gcell_remove->isFiller()) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "trying to destroy filler, but gcell ({}) is not filler!",
               gcell_remove->getName());
    return;
  }
  if (stor_index_remove > stor_last_index) {
    debugPrint(
        log_,
        GPL,
        "callbacks",
        1,
        "destroy filler: index {} out of bounds for fillerStor_ (max:{})",
        stor_index_remove,
        stor_last_index);
    return;
  }

  size_t nb_last_index = nb_gcells_.size() - 1;
  if (nb_index_remove != nb_last_index) {
    std::swap(nb_gcells_[nb_index_remove], nb_gcells_[nb_last_index]);
  }
  swapAndPopParallelVectors(nb_index_remove, nb_last_index);
  nb_gcells_.pop_back();
  if (nb_index_remove != nb_last_index) {
    rebindHandleIndex(nb_index_remove);
  }
  io_cell_indices_dirty_ = true;

  if (stor_index_remove != stor_last_index) {
    size_t replacer_index = filler_stor_index_to_nb_index_[stor_last_index];
    std::swap(fillerStor_[stor_index_remove], fillerStor_[stor_last_index]);
    nb_gcells_[replacer_index].updateHandle(this, stor_index_remove);
    filler_stor_index_to_nb_index_[stor_index_remove] = replacer_index;
  }
  filler_stor_index_to_nb_index_.pop_back();
  fillerStor_.pop_back();
}

void NesterovBase::redistributeFillerCells()
{
  // Reads and overwrites the per-filler host vectors below directly; they
  // must be fresh first. Mirrors the very first line of cutFillerCells().
  pullCoordsFromDevice();

  if (fillerStor_.empty()) {
    return;
  }

  dbBlock* block = pb_->db()->getChip()->getBlock();

  // Free capacity per bin (filler area is excluded)
  std::vector<Bin>& bins = getBins();
  std::vector<double> free_capacity(bins.size(), 0.0);
  double total_free_capacity = 0.0;
  for (size_t b = 0; b < bins.size(); ++b) {
    const Bin& bin = bins[b];
    const double scaled_bin_area
        = static_cast<double>(bin.getBinArea()) * bin.getTargetDensity();
    const double free = scaled_bin_area
                        - static_cast<double>(bin.getInstPlacedArea())
                        - static_cast<double>(bin.getNonPlaceAreaBinormal());
    free_capacity[b] = std::max(0.0, free);
    total_free_capacity += free_capacity[b];
  }

  const size_t num_fillers = fillerStor_.size();
  const double free_capacity_um2
      = block->dbuAreaToMicrons(static_cast<int64_t>(total_free_capacity));
  const double filler_area_um2 = block->dbuAreaToMicrons(totalFillerArea_);
  if (total_free_capacity <= 0.0
      || total_free_capacity < static_cast<double>(totalFillerArea_)) {
    log_->warn(GPL,
               332,
               "Not enough free bin capacity ({:.3f} um^2) to redistribute "
               "{} filler cells ({:.3f} um^2); leaving filler positions "
               "unchanged.",
               free_capacity_um2,
               num_fillers,
               filler_area_um2);
    return;
  }

  // Give every bin an integer filler quota proportional to its free
  // capacity (largest-remainder method, so the quotas sum to exactly
  // num_fillers instead of drifting from independent rounding).
  std::vector<size_t> quota(bins.size(), 0);
  std::vector<double> remainder(bins.size(), 0.0);
  size_t assigned = 0;
  for (size_t b = 0; b < bins.size(); ++b) {
    const double exact = free_capacity[b] / total_free_capacity
                         * static_cast<double>(num_fillers);
    quota[b] = static_cast<size_t>(exact);
    remainder[b] = exact - static_cast<double>(quota[b]);
    assigned += quota[b];
  }
  assigned = std::min(assigned, num_fillers);
  const size_t leftover = num_fillers - assigned;
  if (leftover > 0) {
    std::vector<size_t> order;
    order.reserve(bins.size());
    for (size_t b = 0; b < bins.size(); ++b) {
      order.push_back(b);
    }
    std::partial_sort(
        order.begin(),
        order.begin() + leftover,
        order.end(),
        [&](size_t a, size_t b) { return remainder[a] > remainder[b]; });
    for (size_t k = 0; k < leftover; ++k) {
      quota[order[k]]++;
    }
  }

  // Walk the fillers once, handing them out to bins in quota order.
  size_t bin_idx = 0;
  size_t remaining_in_bin = quota[0];
  size_t repositioned = 0;
  for (size_t i = 0; i < nb_gcells_.size(); ++i) {
    if (!nb_gcells_[i]->isFiller()) {
      continue;
    }
    while (remaining_in_bin == 0 && bin_idx + 1 < bins.size()) {
      ++bin_idx;
      remaining_in_bin = quota[bin_idx];
    }
    if (remaining_in_bin == 0) {
      // Quotas sum to num_fillers, so this should not happen; leave any
      // stragglers where they are rather than crash.
      break;
    }

    const Bin& bin = bins[bin_idx];
    GCell* gcell = nb_gcells_[i];
    const int half_dx = gcell->dx() / 2;
    const int half_dy = gcell->dy() / 2;

    // Jitter within the bin instead of always landing on its exact center
    const int range_x = std::max(0, bin.dx() / 2 - half_dx);
    const int range_y = std::max(0, bin.dy() / 2 - half_dy);
    int jitter_x = 0;
    int jitter_y = 0;
    if (range_x > 0) {
      jitter_x = boost::random::uniform_int_distribution<int>(
          -range_x, range_x)(generator_);
    }
    if (range_y > 0) {
      jitter_y = boost::random::uniform_int_distribution<int>(
          -range_y, range_y)(generator_);
    }
    const int cx = bin.cx() + jitter_x;
    const int cy = bin.cy() + jitter_y;
    gcell->setCenterLocation(cx, cy);

    // Update location in NesterovBase
    const FloatPoint pos(static_cast<float>(cx), static_cast<float>(cy));
    curCoordi_[i] = pos;
    curSLPCoordi_[i] = pos;
    prevSLPCoordi_[i] = pos;
    nextCoordi_[i] = pos;
    nextSLPCoordi_[i] = pos;
    initCoordi_[i] = pos;
    if (snapshot_saved_) {
      snapshotCoordi_[i] = pos;
      snapshotSLPCoordi_[i] = pos;
    }

    // Reset the gradients
    wireLengthGrads_[i] = FloatPoint();
    densityGrads_[i] = FloatPoint();
    curSLPSumGrads_[i] = FloatPoint();

    --remaining_in_bin;
    ++repositioned;
  }
  updateGCellDensityCenterLocation(curCoordi_);
  updateDensityFieldBin();

#ifdef ENABLE_GPU
  // The loop above wrote the new filler positions to the host vectors only;
  // push them to the device context (built earlier, before this call, by
  // Replace::initNesterovPlace) so the Nesterov loop does not start from the
  // pre-redistribution filler positions. Mirrors revertToSnapshot().
  if (nb_device_ctx_) {
    nb_device_ctx_->syncCoordsToDevice(curSLPCoordi_,
                                       prevSLPCoordi_,
                                       curCoordi_,
                                       curSLPSumGrads_,
                                       prevSLPSumGrads_);
    commitCoordsToDeviceState(SlpSlot::Cur);
    host_coords_fresh_ = true;
  }
#endif

  log_->info(GPL,
             333,
             "Redistributed {} filler cells into free bin capacity ({:.3f} "
             "um^2 available, {:.3f} um^2 needed).",
             repositioned,
             free_capacity_um2,
             filler_area_um2);
}

void NesterovBaseCommon::destroyCbkGNet(odb::dbNet* db_net)
{
  debugPrint(log_, GPL, "callbacks", 3, "NBC destroyGNet");
  auto db_it = db_net_to_index_map_.find(db_net);
  if (db_it == db_net_to_index_map_.end()) {
    log_->error(GPL,
                308,
                "db_net not found in db_net_to_NBC_index_map_ for net: {}",
                db_net->getName());
    return;
  }

  size_t index_remove = db_it->second;
  size_t last_index = gNetStor_.size() - 1;

  if (index_remove > last_index) {
    log_->error(GPL,
                309,
                "index {} out of bounds for gNetStor_ (max: {})",
                index_remove,
                last_index);
  }

  if (index_remove != last_index) {
    std::swap(gNetStor_[index_remove], gNetStor_[last_index]);

    // Update index map for the swapped net
    odb::dbNet* swapped_net
        = gNetStor_[index_remove].getPbNets()[0]->getDbNet();
    db_net_to_index_map_[swapped_net] = index_remove;
  }

  gNetStor_.pop_back();
  db_net_to_index_map_.erase(db_it);
}

void NesterovBaseCommon::destroyCbkITerm(odb::dbITerm* db_iterm)
{
  debugPrint(log_, GPL, "callbacks", 3, "NBC destroyITerm");
  auto db_it = db_iterm_to_index_map_.find(db_iterm);
  if (db_it != db_iterm_to_index_map_.end()) {
    size_t last_index = gPinStor_.size() - 1;
    size_t index_remove = db_it->second;

    if (index_remove > last_index) {
      log_->error(GPL,
                  310,
                  "index {} out of bounds for gPinStor_ (max:{})",
                  index_remove,
                  last_index);
    }
    if (index_remove != last_index) {
      std::swap(gPinStor_[index_remove], gPinStor_[last_index]);
      odb::dbITerm* swapped_iterm
          = gPinStor_[index_remove].getPbPin()->getDbITerm();
      db_iterm_to_index_map_[swapped_iterm] = index_remove;
    }
    gPinStor_.pop_back();
    db_iterm_to_index_map_.erase(db_it);

  } else {
    log_->error(GPL,
                311,
                "db_iterm not found in db_iterm_map_ for iterm: {}",
                db_iterm->getMTerm()->getName());
  }
}

void NesterovBase::swapAndPop(std::vector<FloatPoint>& vec,
                              size_t remove_index,
                              size_t last_index)
{
  if (vec.empty()) {
    debugPrint(
        log_, GPL, "callbacks", 1, "Warn Attempted to pop from empty vector.");
    return;
  }

  if (remove_index >= vec.size()) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "remove_index {} out of bounds for vector size {}.",
               remove_index,
               vec.size());
    return;
  }

  if (remove_index != last_index) {
    std::swap(vec[remove_index], vec[last_index]);
  }
  vec.pop_back();
}

void NesterovBase::swapAndPopParallelVectors(size_t remove_index,
                                             size_t last_index)
{
  debugPrint(log_,
             GPL,
             "callbacks",
             3,
             "Swapping and popping parallel vectors with remove_index {} and "
             "last_index {}",
             remove_index,
             last_index);

  // Avoid modifying this if snapshot has not been saved yet.
  if (snapshot_saved_) {
    swapAndPop(snapshotCoordi_, remove_index, last_index);
    swapAndPop(snapshotSLPCoordi_, remove_index, last_index);
    swapAndPop(snapshotSLPSumGrads_, remove_index, last_index);
    swapAndPop(snapshotPrevSLPSumGrads_, remove_index, last_index);
  }
  swapAndPop(curSLPCoordi_, remove_index, last_index);
  swapAndPop(curSLPSumGrads_, remove_index, last_index);
  swapAndPop(nextSLPCoordi_, remove_index, last_index);
  swapAndPop(nextSLPSumGrads_, remove_index, last_index);
  swapAndPop(prevSLPCoordi_, remove_index, last_index);
  swapAndPop(prevSLPSumGrads_, remove_index, last_index);
  swapAndPop(wireLengthGrads_, remove_index, last_index);
  swapAndPop(densityGrads_, remove_index, last_index);
  swapAndPop(curCoordi_, remove_index, last_index);
  swapAndPop(nextCoordi_, remove_index, last_index);
  swapAndPop(initCoordi_, remove_index, last_index);
}

void NesterovBase::rebindHandleIndex(size_t nb_index)
{
  // Which map to touch follows from the storage the handle names, not from what
  // the GCell happens to hold. The handle is already registered, so a missing
  // key is a bug: report it instead of inserting a second entry, which would
  // later resolve to a popped nb_gcells_ slot.
  GCellHandle& handle = nb_gcells_[nb_index];
  const size_t stor_index = handle.getStorageIndex();

  if (handle.isNesterovBaseCommon()) {
    odb::dbInst* db_inst = handle->insts()[0]->dbInst();
    auto it = db_inst_to_nb_index_.find(db_inst);
    if (it == db_inst_to_nb_index_.end()) {
      debugPrint(log_,
                 GPL,
                 "callbacks",
                 1,
                 "rebindHandleIndex: dbInst {} missing from "
                 "db_inst_to_nb_index_",
                 db_inst->getName());
      return;
    }
    it->second = nb_index;
    return;
  }

  if (filler_stor_index_to_nb_index_.empty()) {
    return;
  }
  if (stor_index >= filler_stor_index_to_nb_index_.size()) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "rebindHandleIndex: filler storage index {} missing from "
               "filler_stor_index_to_nb_index_",
               stor_index);
    return;
  }
  filler_stor_index_to_nb_index_[stor_index] = nb_index;
}

void NesterovBase::appendParallelVectors()
{
  if (snapshot_saved_) {
    snapshotCoordi_.emplace_back();
    snapshotSLPCoordi_.emplace_back();
    snapshotSLPSumGrads_.emplace_back();
    snapshotPrevSLPSumGrads_.emplace_back();
  }
  curSLPCoordi_.emplace_back();
  curSLPSumGrads_.emplace_back();
  nextSLPCoordi_.emplace_back();
  nextSLPSumGrads_.emplace_back();
  prevSLPCoordi_.emplace_back();
  prevSLPSumGrads_.emplace_back();
  wireLengthGrads_.emplace_back();
  densityGrads_.emplace_back();
  curCoordi_.emplace_back();
  nextCoordi_.emplace_back();
  initCoordi_.emplace_back();
}

void NesterovBaseCommon::printGCells()
{
  log_->report("gCellStor_.size():{}", gCellStor_.size());
  for (size_t i = 0; i < gCellStor_.size(); ++i) {
    log_->reportLiteral(fmt::format("idx:{}", i));
    gCellStor_[i].print(log_);
  }
}

void NesterovBaseCommon::printGPins()
{
  for (auto& gpin : gPinStor_) {
    gpin.print(log_);
  }
}

void NesterovBase::appendGCellCSVNote(const std::string& filename,
                                      int iteration,
                                      const std::string& message) const
{
  std::ofstream file(filename, std::ios::app);
  if (!file.is_open()) {
    log_->report("Could not open CSV file for appending message: {}", filename);
    return;
  }

  file << "# NOTE @ iteration " << iteration << ": " << message << "\n";
  file.close();
}

void NesterovBase::writeGCellVectorsToCSV(const std::string& filename,
                                          int iteration,
                                          int start_iteration,
                                          int iteration_stride,
                                          int gcell_index_stride) const
{
  if (iteration != 0
      && (iteration < start_iteration || iteration % iteration_stride != 0)) {
    return;
  }

  bool file_exists = std::ifstream(filename).good();
  std::ofstream file(filename, std::ios::app);
  if (!file.is_open()) {
    file.open(filename, std::ios::out | std::ios::app);
    if (!file.is_open()) {
      log_->report("Could not create or open file: {}", filename);
      return;
    }
  }

  // Write header only if file didn't exist before
  if (!file_exists) {
    file << "iteration,index,name";
    file << ",insts_size,gPins_size";
    file << ",lx,ly,ux,uy";
    file << ",dLx,dLy,dUx,dUy";
    file << ",smoothingScale,gradientX,gradientY";

    auto add_header = [&](const std::string& name) {
      file << "," << name << "_x" << "," << name << "_y";
    };

    add_header("curSLPCoordi");
    add_header("wireLengthGrads");
    add_header("densityGrads");
    add_header("curSLPSumGrads");

    add_header("nextSLPCoordi");
    add_header("nextSLPSumGrads");

    add_header("prevSLPCoordi");
    add_header("prevSLPSumGrads");

    add_header("curCoordi");
    add_header("nextCoordi");
    add_header("initCoordi");

    add_header("snapshotCoordi");
    add_header("snapshotSLPCoordi");
    add_header("snapshotSLPSumGrads");
    add_header("snapshotPrevSLPSumGrads");

    file << "\n";
  }

  size_t num_rows = curSLPCoordi_.size();

  for (size_t i = 0; i < num_rows; i += gcell_index_stride) {
    file << iteration << "," << i;
    file << "," << nb_gcells_[i]->getName();
    nb_gcells_[i]->writeAttributesToCSV(file);
    // file << "," << nb_gcells_[i]->insts().size() << "," <<
    // nb_gcells_[i]->gPins().size();

    auto add_value = [&](const std::vector<FloatPoint>& vec) {
      file << "," << vec[i].x << "," << vec[i].y;
    };

    add_value(curSLPCoordi_);
    add_value(wireLengthGrads_);
    add_value(densityGrads_);
    add_value(curSLPSumGrads_);

    add_value(nextSLPCoordi_);
    add_value(nextSLPSumGrads_);

    add_value(prevSLPCoordi_);
    add_value(prevSLPSumGrads_);

    add_value(curCoordi_);
    add_value(nextCoordi_);
    add_value(initCoordi_);

    if (snapshot_saved_) {
      add_value(snapshotCoordi_);
      add_value(snapshotSLPCoordi_);
      add_value(snapshotSLPSumGrads_);
      add_value(snapshotPrevSLPSumGrads_);
    } else {
      // Snapshot vectors are allocated on the first snapshot; write zeros
      // until then so every row matches the header.
      for (int k = 0; k < 4; ++k) {
        file << ",0,0";
      }
    }

    file << "\n";
  }

  file.close();
}

static int64_t getOverlapAreaBinormal(const Bin* bin,
                                      const Instance* inst,
                                      int dbu_per_micron)
{
  int rectLx = std::max(bin->lx(), inst->lx()),
      rectLy = std::max(bin->ly(), inst->ly()),
      rectUx = std::min(bin->ux(), inst->ux()),
      rectUy = std::min(bin->uy(), inst->uy());

  if (rectLx >= rectUx || rectLy >= rectUy) {
    return 0;
  }

  if (inst->isMacro()) {
    const float meanX = (inst->cx() - inst->lx()) / (float) dbu_per_micron;
    const float meanY = (inst->cy() - inst->ly()) / (float) dbu_per_micron;

    // For the bivariate normal distribution, we are using
    // the shifted means of X and Y.
    // Sigma is used as the mean/4 for both dimensions
    const biNormalParameters i
        = {meanX,
           meanY,
           meanX / 6,
           meanY / 6,
           (rectLx - inst->lx()) / (float) dbu_per_micron,
           (rectLy - inst->ly()) / (float) dbu_per_micron,
           (rectUx - inst->lx()) / (float) dbu_per_micron,
           (rectUy - inst->ly()) / (float) dbu_per_micron};

    const float original = static_cast<float>(rectUx - rectLx)
                           * static_cast<float>(rectUy - rectLy);
    const float scaled = calculateBiVariateNormalCDF(i)
                         * static_cast<float>(inst->ux() - inst->lx())
                         * static_cast<float>(inst->uy() - inst->ly());

    // For heavily dense regions towards the center of the macro,
    // we are using an upper limit of 1.10*(overlap) between the macro
    // and the bin.
    if (scaled >= original) {
      return std::min<float>(scaled, original * 1.10);
    }
    // If the scaled value is smaller than the actual overlap
    // then use the original overlap value instead.
    // This is implemented to prevent cells from being placed
    // at the outer sides of the macro.
    return original;
  }
  return static_cast<int64_t>(rectUx - rectLx)
         * static_cast<int64_t>(rectUy - rectLy);
}

// A function that does 2D integration to the density function of a
// bivariate normal distribution with 0 correlation.
// Essentially, the function being integrated is the product
// of 2 1D probability density functions (for x and y). The means and standard
// deviation of the probablity density functions are parametarized. In this
// function, I am using the closed-form solution of the integration. The limits
// of integration are lx->ux and ly->uy For reference: the equation that is
// being integrated is:
//      (1/(2*pi*sigmaX*sigmaY))*e^(-(y-meanY)^2/(2*sigmaY*sigmaY))*e^(-(x-meanX)^2/(2*sigmaX*sigmaX))
static float calculateBiVariateNormalCDF(biNormalParameters i)
{
  const float x1 = (i.meanX - i.lx) / (std::sqrt(2) * i.sigmaX);
  const float x2 = (i.meanX - i.ux) / (std::sqrt(2) * i.sigmaX);

  const float y1 = (i.meanY - i.ly) / (std::sqrt(2) * i.sigmaY);
  const float y2 = (i.meanY - i.uy) / (std::sqrt(2) * i.sigmaY);

  // cr_erff rather than std::erf: libm's last bit varies with the host's
  // glibc version, which would make placement depend on the host.
  const float ex1 = cr_erff(x1);
  const float ex2 = cr_erff(x2);
  const float ey1 = cr_erff(y1);
  const float ey2 = cr_erff(y2);
  return 0.25 * (ex1 * ey1 + ex2 * ey2 - ex1 * ey2 - ex2 * ey1);
}
//
// https://codingforspeed.com/using-faster-exponential-approximation/
static float fastExp(float exp)
{
  exp = 1.0f + exp / 1024.0f;
  exp *= exp;
  exp *= exp;
  exp *= exp;
  exp *= exp;
  exp *= exp;
  exp *= exp;
  exp *= exp;
  exp *= exp;
  exp *= exp;
  exp *= exp;
  return exp;
}

static float getDistance(const std::vector<FloatPoint>& a,
                         const std::vector<FloatPoint>& b)
{
  float sumDistance = 0.0f;
  for (size_t i = 0; i < a.size(); i++) {
    sumDistance += (a[i].x - b[i].x) * (a[i].x - b[i].x);
    sumDistance += (a[i].y - b[i].y) * (a[i].y - b[i].y);
  }

  return std::sqrt(sumDistance / (2.0 * a.size()));
}

static float getSecondNorm(const std::vector<FloatPoint>& a)
{
  float norm = 0;
  for (auto& coordi : a) {
    norm += coordi.x * coordi.x + coordi.y * coordi.y;
  }
  return std::sqrt(norm / (2.0 * a.size()));
}
}  // namespace gpl

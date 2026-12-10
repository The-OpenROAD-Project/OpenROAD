// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#pragma once

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "boost/random/mersenne_twister.hpp"
#include "boost/unordered/unordered_flat_map.hpp"
#include "gpl/Replace.h"
#include "hpwlBackend.h"
#include "odb/db.h"
#include "placerBase.h"
#include "point.h"
#include "routeBase.h"
#include "utl/Logger.h"
namespace odb {
class dbInst;
class dbITerm;
class dbBTerm;
class dbNet;
}  // namespace odb

namespace utl {
class Logger;
}

namespace gpl {

class Instance;
class Die;
class PlacerBaseCommon;
class PlacerBase;
class GCellHandle;

class Instance;
class Pin;
class Net;

class GPin;
class FFT;
class nesterovDbCbk;
class DeviceState;         // gpu/deviceState.h (GPU-only, forward decl here)
class RegionDensityField;  // gpu/regionDensityField.h (GPU-only)
class WirelengthGradientBackend;  // wirelengthGradientBackend.h
class DensityGradientBackend;     // densityGradientBackend.h
class NesterovDeviceContext;      // gpu/nesterovDeviceContext.h
class IoPinBase;                  // ioPinBase.h
enum class SlpSlot : int;         // gpu/nesterovDeviceContext.h
enum class SumGradSlot : int;     // gpu/nesterovDeviceContext.h

class GCell
{
 public:
  enum class GCellChange : uint8_t
  {
    kNone,
    kRoutability,
    kTimingDriven,
    kNewInstance,
    kDownsize,
    kUpsize,
    kResizeNoChange
  };

  // instance cells
  GCell(Instance* inst);
  GCell(const std::vector<Instance*>& insts);

  // filler cells
  GCell(int cx, int cy, int dx, int dy);

  const std::vector<Instance*>& insts() const { return insts_; }
  const std::vector<GPin*>& gPins() const { return gPins_; }

  std::string getName() const;

  void addGPin(GPin* gPin);
  void clearGPins() { gPins_.clear(); }

  void updateLocations();

  bool isLocked() const;
  void lock();

  // normal coordinates
  int lx() const;
  int ly() const;
  int ux() const;
  int uy() const;
  int cx() const;
  int cy() const;
  int dx() const;
  int dy() const;

  // virtual density coordinates
  int dLx() const;
  int dLy() const;
  int dUx() const;
  int dUy() const;
  int dCx() const;
  int dCy() const;
  int dDx() const;
  int dDy() const;

  void setCenterLocation(int cx, int cy);
  // void setLocation(int x, int y);
  void setSize(int dx, int dy, GCellChange change = GCellChange::kNone);
  int64_t getInflationArea() const;
  void setAreaChangeType(GCellChange change) { change_ = change; }
  GCellChange changeType() const { return change_; }
  void setAllLocations(int lx, int ly, int ux, int uy);

  void setDensityLocation(int dLx, int dLy);
  void setDensityCenterLocation(int dCx, int dCy);
  void setDensitySize(int dDx, int dDy);

  void setDensityScale(float densityScale);
  void setGradientX(float gradientX);
  void setGradientY(float gradientY);

  float getGradientX() const { return gradientX_; }
  float getGradientY() const { return gradientY_; }
  float getDensityScale() const { return densityScale_; }

  void setWireLengthPreconditioner(float precond) { wlPrecond_ = precond; }
  float wireLengthPreconditioner() const { return wlPrecond_; }

  bool isInstance() const;
  bool isFiller() const;
  bool isMacroInstance() const;
  bool isStdInstance() const;
  bool contains(odb::dbInst* db_inst) const;

  void print(utl::Logger* logger, bool print_only_name) const;
  void writeAttributesToCSV(std::ostream& out) const;

 private:
  std::vector<Instance*> insts_;
  std::vector<GPin*> gPins_;
  int lx_ = 0;
  int ly_ = 0;
  int ux_ = 0;
  int uy_ = 0;

  int dLx_ = 0;
  int dLy_ = 0;
  int dUx_ = 0;
  int dUy_ = 0;

  float densityScale_ = 0;
  float gradientX_ = 0;
  float gradientY_ = 0;
  float wlPrecond_ = 0.0f;

  GCellChange change_ = GCellChange::kNone;
};

inline int GCell::lx() const
{
  return lx_;
}
inline int GCell::ly() const
{
  return ly_;
}

inline int GCell::ux() const
{
  return ux_;
}

inline int GCell::uy() const
{
  return uy_;
}

inline int GCell::cx() const
{
  return (lx_ + ux_) / 2;
}

inline int GCell::cy() const
{
  return (ly_ + uy_) / 2;
}

inline int GCell::dx() const
{
  return ux_ - lx_;
}

inline int GCell::dy() const
{
  return uy_ - ly_;
}

inline int GCell::dLx() const
{
  return dLx_;
}

inline int GCell::dLy() const
{
  return dLy_;
}

inline int GCell::dUx() const
{
  return dUx_;
}

inline int GCell::dUy() const
{
  return dUy_;
}

inline int GCell::dCx() const
{
  return (dUx_ + dLx_) / 2;
}

inline int GCell::dCy() const
{
  return (dUy_ + dLy_) / 2;
}

inline int GCell::dDx() const
{
  return dUx_ - dLx_;
}

inline int GCell::dDy() const
{
  return dUy_ - dLy_;
}

class GNet
{
 public:
  GNet(Net* net);
  GNet(const std::vector<Net*>& nets);

  Net* getPbNet() const;
  const std::vector<Net*>& getPbNets() const { return nets_; }
  const std::vector<GPin*>& getGPins() const { return gPins_; }

  int lx() const;
  int ly() const;
  int ux() const;
  int uy() const;

  void setTimingWeight(float timingWeight);
  void setCustomWeight(float customWeight);
  void setPowerWeight(float powerWeight);

  float getTotalWeight() const
  {
    return (timingWeight_ + powerWeight_) * customWeight_;
  }
  float getTimingWeight() const { return timingWeight_; }
  float getCustomWeight() const { return customWeight_; }

  void addGPin(GPin* gPin);
  void clearGPins() { gPins_.clear(); }
  void updateBox();
  // GPU path writes the device-computed bbox back so lx()/ly()/ux()/uy() stay
  // consistent with updateBox() without re-walking pins on the host. Caller
  // must pass updateBox()-equivalent values; no validation is done.
  void setBox(int lx, int ly, int ux, int uy);
  int64_t getHpwl() const;

  void setDontCare();
  bool isDontCare() const;

  // clear WA(Weighted Average) variables.
  void clearWaVars();

  void addWaExpMinSumX(float waExpMinSumX);
  void addWaXExpMinSumX(float waXExpMinSumX);

  void addWaExpMinSumY(float waExpMinSumY);
  void addWaYExpMinSumY(float waYExpMinSumY);

  void addWaExpMaxSumX(float waExpMaxSumX);
  void addWaXExpMaxSumX(float waXExpMaxSumX);

  void addWaExpMaxSumY(float waExpMaxSumY);
  void addWaYExpMaxSumY(float waYExpMaxSumY);

  float waExpMinSumX() const;
  float waXExpMinSumX() const;

  float waExpMinSumY() const;
  float waYExpMinSumY() const;

  float waExpMaxSumX() const;
  float waXExpMaxSumX() const;

  float waExpMaxSumY() const;
  float waYExpMaxSumY() const;

  void print(utl::Logger* log) const;

 private:
  std::vector<GPin*> gPins_;
  std::vector<Net*> nets_;
  int lx_ = 0;
  int ly_ = 0;
  int ux_ = 0;
  int uy_ = 0;

  float timingWeight_ = 1;
  float customWeight_ = 1;
  float powerWeight_ = 0;

  //
  // weighted average WL model stor for better indexing
  // Please check the equation (4) in the ePlace-MS paper.
  //
  // WA: weighted Average
  // saving four variable will be helpful for
  // calculating the WA gradients/wirelengths.
  //
  // gamma: modeling accuracy.
  //
  // X forces.
  //
  // waExpMinSumX_: store sigma {exp(x_i/gamma)}
  // waXExpMinSumX_: store signa {x_i*exp(e_i/gamma)}
  // waExpMaxSumX_ : store sigma {exp(-x_i/gamma)}
  // waXExpMaxSumX_: store sigma {x_i*exp(-x_i/gamma)}
  //
  float waExpMinSumX_ = 0;
  float waXExpMinSumX_ = 0;

  float waExpMaxSumX_ = 0;
  float waXExpMaxSumX_ = 0;

  //
  // Y forces.
  //
  // waExpMinSumY_: store sigma {exp(y_i/gamma)}
  // waYExpMinSumY_: store signa {y_i*exp(e_i/gamma)}
  // waExpMaxSumY_ : store sigma {exp(-y_i/gamma)}
  // waYExpMaxSumY_: store sigma {y_i*exp(-y_i/gamma)}
  //
  float waExpMinSumY_ = 0;
  float waYExpMinSumY_ = 0;

  float waExpMaxSumY_ = 0;
  float waYExpMaxSumY_ = 0;

  bool isDontCare_ = false;
};

inline int GNet::lx() const
{
  return lx_;
}

inline int GNet::ly() const
{
  return ly_;
}

inline int GNet::ux() const
{
  return ux_;
}

inline int GNet::uy() const
{
  return uy_;
}

// eight add functions
inline void GNet::addWaExpMinSumX(float waExpMinSumX)
{
  waExpMinSumX_ += waExpMinSumX;
}

inline void GNet::addWaXExpMinSumX(float waXExpMinSumX)
{
  waXExpMinSumX_ += waXExpMinSumX;
}

inline void GNet::addWaExpMinSumY(float waExpMinSumY)
{
  waExpMinSumY_ += waExpMinSumY;
}

inline void GNet::addWaYExpMinSumY(float waYExpMinSumY)
{
  waYExpMinSumY_ += waYExpMinSumY;
}

inline void GNet::addWaExpMaxSumX(float waExpMaxSumX)
{
  waExpMaxSumX_ += waExpMaxSumX;
}

inline void GNet::addWaXExpMaxSumX(float waXExpMaxSumX)
{
  waXExpMaxSumX_ += waXExpMaxSumX;
}

inline void GNet::addWaExpMaxSumY(float waExpMaxSumY)
{
  waExpMaxSumY_ += waExpMaxSumY;
}

inline void GNet::addWaYExpMaxSumY(float waYExpMaxSumY)
{
  waYExpMaxSumY_ += waYExpMaxSumY;
}

inline float GNet::waExpMinSumX() const
{
  return waExpMinSumX_;
}

inline float GNet::waXExpMinSumX() const
{
  return waXExpMinSumX_;
}

inline float GNet::waExpMinSumY() const
{
  return waExpMinSumY_;
}

inline float GNet::waYExpMinSumY() const
{
  return waYExpMinSumY_;
}

inline float GNet::waExpMaxSumX() const
{
  return waExpMaxSumX_;
}

inline float GNet::waXExpMaxSumX() const
{
  return waXExpMaxSumX_;
}

inline float GNet::waExpMaxSumY() const
{
  return waExpMaxSumY_;
}

inline float GNet::waYExpMaxSumY() const
{
  return waYExpMaxSumY_;
}

class GPin
{
 public:
  GPin(Pin* pin);
  GPin(const std::vector<Pin*>& pins);

  Pin* getPbPin() const;
  const std::vector<Pin*>& getPbPins() const { return pins_; }

  GCell* getGCell() const { return gCell_; }
  GNet* getGNet() const { return gNet_; }

  void setGCell(GCell* gCell);
  void setGNet(GNet* gNet);

  int cx() const { return cx_; }
  int cy() const { return cy_; }

  // Offset from the owning GCell's center. The absolute pin center
  // (cx_/cy_) is recomputed by updateLocation() as gCell->cx() + offsetCx_.
  // Exposed for GPU paths that maintain pin coordinates device-side from
  // inst centers + per-pin offsets (gpu/deviceState.cpp).
  int offsetCx() const { return offsetCx_; }
  int offsetCy() const { return offsetCy_; }

  // clear WA(Weighted Average) variables.
  void clearWaVars();

  void setMaxExpSumX(float maxExpSumX);
  void setMaxExpSumY(float maxExpSumY);
  void setMinExpSumX(float minExpSumX);
  void setMinExpSumY(float minExpSumY);

  float maxExpSumX() const { return maxExpSumX_; }
  float maxExpSumY() const { return maxExpSumY_; }
  float minExpSumX() const { return minExpSumX_; }
  float minExpSumY() const { return minExpSumY_; }

  bool hasMaxExpSumX() const { return hasMaxExpSumX_; }
  bool hasMaxExpSumY() const { return hasMaxExpSumY_; }
  bool hasMinExpSumX() const { return hasMinExpSumX_; }
  bool hasMinExpSumY() const { return hasMinExpSumY_; }

  void setCenterLocation(int cx, int cy);
  void updateLocation(const GCell* gCell);
  void updateDensityLocation(const GCell* gCell);

  void print(utl::Logger* log) const;
  void updateCoordi();

 private:
  GCell* gCell_ = nullptr;
  GNet* gNet_ = nullptr;
  std::vector<Pin*> pins_;

  int offsetCx_ = 0;
  int offsetCy_ = 0;
  int cx_ = 0;
  int cy_ = 0;

  // weighted average WL vals stor for better indexing
  // Please check the equation (4) in the ePlace-MS paper.
  //
  // maxExpSum_: holds exp(x_i/gamma)
  // minExpSum_: holds exp(-x_i/gamma)
  // the x_i is equal to cx_ variable.
  //
  float maxExpSumX_ = 0;
  float maxExpSumY_ = 0;

  float minExpSumX_ = 0;
  float minExpSumY_ = 0;

  // flag variables
  //
  // check whether
  // this pin is considered in a WA models.
  bool hasMaxExpSumX_ = false;
  bool hasMaxExpSumY_ = false;

  bool hasMinExpSumX_ = false;
  bool hasMinExpSumY_ = false;
};

class alignas(64) Bin
{
 public:
  Bin() = default;
  Bin(int x, int y, int lx, int ly, int ux, int uy, float targetDensity);

  int lx() const { return lx_; }
  int ly() const { return ly_; }
  int ux() const { return ux_; }
  int uy() const { return uy_; }
  int cx() const;
  int cy() const;
  int dx() const;
  int dy() const;

  float electroFieldX() const { return electroFieldX_; }
  float electroFieldY() const { return electroFieldY_; }
  float getTargetDensity() const { return targetDensity_; }
  float getDensity() const { return density_; }

  void setDensity(float density) { density_ = density; }
  void setBinTargetDensity(float density) { targetDensity_ = density; }
  void setElectroField(float electroFieldX, float electroFieldY)
  {
    electroFieldX_ = electroFieldX;
    electroFieldY_ = electroFieldY;
  }

  void setNonPlaceArea(int64_t area);
  void setFillerArea(int64_t area);

  void setNonPlaceAreaUnscaled(int64_t area);
  void setInstPlacedAreaUnscaled(int64_t area);

  void addNonPlaceArea(int64_t area);
  void addFillerArea(int64_t area);
  void atomicAddFillerArea(int64_t area);

  void addNonPlaceAreaUnscaled(int64_t area);
  void addInstPlacedAreaUnscaled(int64_t area);
  void atomicAddInstPlacedAreaUnscaled(int64_t area);

  int64_t getBinArea() const
  {
    return static_cast<int64_t>(dx()) * static_cast<int64_t>(dy());
  }
  int64_t getNonPlaceArea() const { return nonPlaceArea_; }
  int64_t instPlacedArea() const { return instPlacedAreaUnscaled_; }
  int64_t getNonPlaceAreaUnscaled() const { return nonPlaceAreaUnscaled_; }
  int64_t getInstPlacedAreaUnscaled() const { return instPlacedAreaUnscaled_; }

  int64_t getFillerArea() const { return fillerArea_; }

 private:
  // Packed into one 64-byte cache line: coordinates + E-field + areas.
  int lx_ = 0;
  int ly_ = 0;
  int ux_ = 0;
  int uy_ = 0;

  float electroFieldX_ = 0;
  float electroFieldY_ = 0;
  float targetDensity_ = 0;  // will enable bin-wise density screening
  float density_ = 0;

  int64_t instPlacedAreaUnscaled_ = 0;
  int64_t fillerArea_ = 0;
  int64_t nonPlaceArea_ = 0;
  int64_t nonPlaceAreaUnscaled_ = 0;
};
static_assert(sizeof(Bin) == 64, "Bin must fit in a single 64-byte cache line");

inline int Bin::cx() const
{
  return (ux_ + lx_) / 2;
}

inline int Bin::cy() const
{
  return (uy_ + ly_) / 2;
}

inline int Bin::dx() const
{
  return (ux_ - lx_);
}

inline int Bin::dy() const
{
  return (uy_ - ly_);
}

inline void Bin::setNonPlaceArea(int64_t area)
{
  nonPlaceArea_ = area;
}

inline void Bin::setNonPlaceAreaUnscaled(int64_t area)
{
  nonPlaceAreaUnscaled_ = area;
}

inline void Bin::setInstPlacedAreaUnscaled(int64_t area)
{
  instPlacedAreaUnscaled_ = area;
}

inline void Bin::setFillerArea(int64_t area)
{
  fillerArea_ = area;
}

inline void Bin::addNonPlaceArea(int64_t area)
{
  nonPlaceArea_ += area;
}

inline void Bin::addNonPlaceAreaUnscaled(int64_t area)
{
  nonPlaceAreaUnscaled_ += area;
}

inline void Bin::addInstPlacedAreaUnscaled(int64_t area)
{
  instPlacedAreaUnscaled_ += area;
}

inline void Bin::addFillerArea(int64_t area)
{
  fillerArea_ += area;
}

// For the threaded density scatter. The accumulators are integers and each
// addend is truncated before it is added, so the sum is over a fixed multiset
// of integers -- associative and commutative, hence independent of the order
// threads reach it. Relaxed suffices: we need atomicity, not ordering, and the
// result is consumed only after the parallel region's implicit barrier.
// atomic_ref rather than an atomic member so the field stays a plain int64_t:
// Bin remains trivially copyable for its vector, and the serial path keeps its
// non-atomic add.
inline void Bin::atomicAddInstPlacedAreaUnscaled(int64_t area)
{
  std::atomic_ref<int64_t> ref(instPlacedAreaUnscaled_);
  ref.fetch_add(area, std::memory_order_relaxed);
}

inline void Bin::atomicAddFillerArea(int64_t area)
{
  std::atomic_ref<int64_t> ref(fillerArea_);
  ref.fetch_add(area, std::memory_order_relaxed);
}

//
// The bin can be non-uniform because of
// "integer" coordinates
//
class BinGrid
{
 public:
  BinGrid() = default;
  BinGrid(int lx, int ly, int ux, int uy);

  void setPlacerBase(std::shared_ptr<PlacerBase> pb);
  void setLogger(utl::Logger* log);
  void setRegionPoints(int lx, int ly, int ux, int uy);
  void setBinCnt(int binCntX, int binCntY);
  void setBinTargetDensity(float density);
  void updateBinsGCellDensityArea(const std::vector<GCellHandle>& cells,
                                  int parallel_threads = 1);
  void scatterDensityAreaInPlace(const std::vector<GCellHandle>& cells,
                                 int parallel_threads);
  void setNumThreads(int num_threads) { num_threads_ = num_threads; }

  void initBins();

  // lx, ly, ux, uy will hold region area
  int lx() const { return lx_; }
  int ly() const { return ly_; }
  int ux() const { return ux_; }
  int uy() const { return uy_; }
  int cx() const { return (ux_ + lx_) / 2; }
  int cy() const { return (uy_ + ly_) / 2; }
  int dx() const { return (ux_ - lx_); }
  int dy() const { return (uy_ - ly_); }

  int getBinCntX() const { return binCntX_; }
  int getBinCntY() const { return binCntY_; }
  double getBinSizeX() const { return binSizeX_; }
  double getBinSizeY() const { return binSizeY_; }

  int64_t getOverflowArea() const;
  int64_t getOverflowAreaUnscaled() const;

  // GPU device-resident density path: the per-iteration scatter runs on
  // device, so the host bins are not updated; the device-reduced overflow
  // sums are stored here for the updateNextIter consumers.
  void setOverflowAreas(int64_t overflow_area, int64_t overflow_area_unscaled)
  {
    sumOverflowArea_ = overflow_area;
    sumOverflowAreaUnscaled_ = overflow_area_unscaled;
  }

  // return bins_ index with given gcell
  std::pair<int, int> getDensityMinMaxIdxX(const GCell* gcell) const;
  std::pair<int, int> getDensityMinMaxIdxY(const GCell* gcell) const;

  std::pair<int, int> getMinMaxIdxX(const Instance* inst) const;
  std::pair<int, int> getMinMaxIdxY(const Instance* inst) const;

  std::vector<Bin>& getBins();
  const std::vector<Bin>& getBinsConst() const { return bins_; };

  void updateBinsNonPlaceArea();

 private:
  std::vector<Bin> bins_;
  std::shared_ptr<PlacerBase> pb_;
  utl::Logger* log_ = nullptr;
  int lx_ = 0;
  int ly_ = 0;
  int ux_ = 0;
  int uy_ = 0;
  int binCntX_ = 0;
  int binCntY_ = 0;
  double binSizeX_ = 0;
  double binSizeY_ = 0;
  std::vector<int> binLx_;
  std::vector<int> binUx_;
  std::vector<int> binLy_;
  std::vector<int> binUy_;
  float targetDensity_ = 0;
  int64_t sumOverflowArea_ = 0;
  int64_t sumOverflowAreaUnscaled_ = 0;
  bool isSetBinCnt_ = false;
  int num_threads_ = 1;
};

inline std::vector<Bin>& BinGrid::getBins()
{
  return bins_;
}

inline std::pair<int, int> BinGrid::getDensityMinMaxIdxX(
    const GCell* gcell) const
{
  int lowerIdx = (gcell->dLx() - lx()) / binSizeX_;
  int upperIdx = std::ceil((gcell->dUx() - lx()) / binSizeX_);

  lowerIdx = std::max(lowerIdx, 0);
  upperIdx = std::min(upperIdx, binCntX_);
  return std::make_pair(lowerIdx, upperIdx);
}

inline std::pair<int, int> BinGrid::getDensityMinMaxIdxY(
    const GCell* gcell) const
{
  int lowerIdx = (gcell->dLy() - ly()) / binSizeY_;
  int upperIdx = std::ceil((gcell->dUy() - ly()) / binSizeY_);

  lowerIdx = std::max(lowerIdx, 0);
  upperIdx = std::min(upperIdx, binCntY_);
  return std::make_pair(lowerIdx, upperIdx);
}

// Note that int64_t is ideal in the following function, but runtime is doubled
// compared with float.
inline float getOverlapDensityArea(const Bin& bin, const GCell* cell)
{
  const int rectLx = std::max(bin.lx(), cell->dLx());
  const int rectLy = std::max(bin.ly(), cell->dLy());
  const int rectUx = std::min(bin.ux(), cell->dUx());
  const int rectUy = std::min(bin.uy(), cell->dUy());

  if (rectLx >= rectUx || rectLy >= rectUy) {
    return 0;
  }
  return static_cast<float>(rectUx - rectLx)
         * static_cast<float>(rectUy - rectLy);
}

struct NesterovBaseVars
{
  NesterovBaseVars(const PlaceOptions& options);

  const bool isSetBinCnt;
  const bool useUniformTargetDensity;
  bool placeIosMode = false;
  bool isMaxPhiCoefChanged = false;  // not user config
  const float targetDensity;
  const int binCntX;
  const int binCntY;

  const float minPhiCoef;
  float maxPhiCoef;  // may be updated after initialization
  const int initialPlacePerturbationSeed;
  const float initialPlacePerturbationDist;

  static constexpr float minWireLengthForceBar = -300;
};

struct NesterovPlaceVars
{
  // design_hpwl resolves referenceHpwl when the option is left at 0.
  NesterovPlaceVars(const PlaceOptions& options, int64_t design_hpwl = 0);

  int maxNesterovIter;
  static constexpr int maxBackTrack = 10;
  const float initDensityPenalty;                  // INIT_LAMBDA
  const float initWireLengthCoef;                  // base_wcof
  float targetOverflow;                            // overflow
  static constexpr float minPreconditioner = 1.0;  // MIN_PRE
  float initialPrevCoordiUpdateCoef = 100;         // z_ref_alpha
  const float referenceHpwl;                       // refDeltaHpwl

  // Floor for a derived referenceHpwl, the value this was hard-coded to
  // before it was derived at all. Designs at or below this scale keep exactly
  // the controller they had.
  static constexpr float kReferenceHpwlFloor = 446000000.0f;

  // Fraction of the design's HPWL a derived referenceHpwl spans. A wirelength
  // change of this size is what pulls the penalty ramp from its maximum to its
  // minimum, so it sets the controller's headroom before it saturates.
  static constexpr float kReferenceHpwlFraction = 0.01f;
  const float routability_end_overflow;
  const float routability_snapshot_overflow;
  const float keepResizeBelowOverflow;

  static constexpr int maxRecursionWlCoef = 10;
  static constexpr int maxRecursionInitSLPCoef = 10;

  bool timingDrivenMode;
  bool timingDrivenRepairTiming;
  float timingDrivenRepairTnsEndPercent;
  int timingDrivenIterCounter = 0;
  const std::vector<int> powerDrivenClockLeafOverflows;
  int powerDrivenIterCounter = 0;
  const bool routability_driven_mode;
  const bool disableRevertIfDiverge;

  bool debug = false;
  int debug_pause_iterations = 10;
  int debug_update_iterations = 10;
  bool debug_draw_bins = true;
  odb::dbInst* debug_inst = nullptr;
  odb::dbBTerm* debug_pin = nullptr;
  int debug_start_iter = 0;
  int debug_rudy_start = 5000;
  int debug_rudy_stride = 1;
  bool debug_generate_images = false;
  std::string debug_images_path = "REPORTS_DIR";
};

// Stores all pins, nets, and actual instances (static and movable)
// Used for calculating WL gradient
class NesterovBaseCommon
{
 public:
  NesterovBaseCommon(NesterovBaseVars nbVars,
                     std::shared_ptr<PlacerBaseCommon> pb,
                     utl::Logger* log,
                     int num_threads,
                     const Clusters& clusters);
  // Defined out-of-line (in nesterovBase.cpp) so the device_state_
  // std::unique_ptr<DeviceState> can default-destruct without exposing the
  // DeviceState definition (and its Kokkos types) in this header.
  ~NesterovBaseCommon();

  void reportInstanceExtensionByPinDensity() const;
  const std::vector<GCell*>& getGCells() const { return nbc_gcells_; }
  const std::vector<GNet*>& getGNets() const { return gNets_; }
  const std::vector<GPin*>& getGPins() const { return gPins_; }

  //
  // placerBase To NesterovBase functions
  //
  GCell* pbToNb(Instance* inst) const;
  GPin* pbToNb(Pin* pin) const;
  GNet* pbToNb(Net* net) const;

  //
  // OpenDB To NesterovBase functions
  //
  GCell* dbToNb(odb::dbInst* inst) const;
  GPin* dbToNb(odb::dbITerm* pin) const;
  GPin* dbToNb(odb::dbBTerm* pin) const;
  GNet* dbToNb(odb::dbNet* net) const;

  // WL force update based on WeightedAverage model
  // wlCoeffX : WireLengthCoefficient for X.
  //            equal to 1 / gamma_x
  // wlCoeffY : WireLengthCoefficient for Y.
  //            equal to 1 / gamma_y
  //
  // Gamma is described in the ePlaceMS paper.
  //
  // Public entry point — dispatches through wl_grad_backend_ (CPU or GPU).
  // Defined in wirelengthGradient.cpp.
  void updateWireLengthForceWA(float wlCoeffX, float wlCoeffY);

  // Native CPU body of updateWireLengthForceWA (the original OMP loop).
  // Called by CpuWirelengthGradientBackend; public so the backend in a
  // separate TU can dispatch into it. Defined in nesterovBase.cpp.
  void updateWireLengthForceWA_native(float wlCoeffX, float wlCoeffY);

  // Bulk per-cell wirelength gradient (hot path — replaces the
  // per-cell loop in NesterovBase::updateGradients). `out` is indexed
  // parallel to `gCells` (typically nb_gcells_, a per-NesterovBase view
  // into nbc gCellStor_). Defined in wirelengthGradient.cpp.
  void getAllWireLengthGradientsWA(const std::vector<GCellHandle>& gCells,
                                   std::vector<FloatPoint>& out);

  // Bulk wirelength gradient routine that iterates and accumulates over pins.
  // Called by CpuWirelengthGradientBackend::getCellGradients. Defined in
  // nesterovBase.cpp.
  void getWireLengthGradientsWA(const std::vector<GCellHandle>& gCells,
                                std::vector<FloatPoint>& out,
                                float wlCoeffX,
                                float wlCoeffY);

  void invalidatePinGradients() { pin_grads_valid_ = false; }

  bool needPinGradientsUpdate(float wlCoeffX, float wlCoeffY) const
  {
    return !pin_grads_valid_ || pin_grads_.size() != gPinStor_.size()
           || pin_grads_wl_coeff_x_ != wlCoeffX
           || pin_grads_wl_coeff_y_ != wlCoeffY;
  }

  // GPU path: run the per-inst gradient gather on device only (no host
  // copy) so the NB-level device scatter can consume it. No-op on the CPU
  // backend. Defined in wirelengthGradient.cpp.
  void prepareDeviceWlGradients();

  bool isWireLengthGradientOnDevice() const;

  FloatPoint getWireLengthGradientPinWA(const GPin* gPin,
                                        float wlCoeffX,
                                        float wlCoeffY) const;

  FloatPoint getWireLengthGradientWA(const GCell* gCell,
                                     float wlCoeffX,
                                     float wlCoeffY) const;

  // for preconditioner
  FloatPoint getWireLengthPreconditioner(const GCell* gCell) const;
  void refreshWireLengthPreconditioners();

  int64_t getHpwl();

  // Refreshes host GNet boxes from the HPWL backend's last computeHpwl —
  // no-op on the CPU backend (always fresh). See hpwlBackend.h contract.
  void mirrorNetBoxesToHost();

  void updateDbGCells();

  // Device-resident state accessor (may be null when ENABLE_GPU is off).
  DeviceState* getDeviceState() { return device_state_.get(); }

  // Raw gCellStor_ accessor for DeviceState init (index correspondence).
  const std::vector<GCell>& getGCellStor() const { return gCellStor_; }

  // Number of threads of execution
  size_t getNumThreads() { return num_threads_; }

  GCell* getGCellByIndex(size_t i);

  void setCbk(nesterovDbCbk* cbk) { db_cbk_ = cbk; }
  size_t createCbkGCell(odb::dbInst* db_inst);
  void createCbkGNet(odb::dbNet* net, bool skip_io_mode);
  void createCbkITerm(odb::dbITerm* iTerm);
  std::optional<std::pair<odb::dbInst*, size_t>> destroyCbkGCell(
      odb::dbInst* db_inst);
  void destroyCbkGNet(odb::dbNet*);
  void destroyCbkITerm(odb::dbITerm*);
  void resizeGCell(odb::dbInst* db_inst);
  void moveGCell(odb::dbInst* db_inst);
  void fixPointers();

  // Device-side sync for the timing-driven boundary; no-ops on CPU builds
  // and on the CPU runtime path. Non-virtual TD iterations create, destroy
  // (permuting storage indices), and resize instances — rebuildDeviceState()
  // reloads the DeviceState topology (sizes, CSRs, pin offsets, net weights)
  // from the repaired host storage. Virtual TD iterations only reweight
  // nets — refreshDeviceNetWeights() pushes the new weights.
  void rebuildDeviceState();
  void refreshDeviceNetWeights();

  void resetMinRcCellSize();
  void resizeMinRcCellSize();
  void updateMinRcCellSize();
  void revertGCellSizeToMinRc();

  // Virtual power-driven clock leaf nets, WA gradient only.
  struct VirtualClockLeafNet
  {
    std::vector<GPin*> pins;
    float weight = 0;
  };
  void setVirtualClockLeafNets(std::vector<VirtualClockLeafNet> nets);
  const std::vector<VirtualClockLeafNet>& getVirtualClockLeafNets() const
  {
    return virtual_clock_leaf_nets_;
  }
  void clearVirtualClockLeafNets();
  bool hasVirtualClockLeafNets() const
  {
    return !virtual_clock_leaf_net_grads_.empty();
  }

  GCell& getGCell(size_t index)
  {
    if (index >= gCellStor_.size()) [[unlikely]] {
      reportGCellIndexOutOfBounds(index);
    }
    return gCellStor_[index];
  }
  size_t getGCellIndex(const GCell* gCell) const;

  void printGCells();
  void printGPins();

  // TODO do this for each region? Also, manage this properly if other callbacks
  // are implemented.
  int64_t getDeltaArea() { return delta_area_; }
  void resetDeltaArea() { delta_area_ = 0; }
  int getNewGcellsCount() { return new_gcells_count_; }
  int getDeletedGcellsCount() { return deleted_gcells_count_; }
  void resetNewGcellsCount()
  {
    new_gcells_count_ = 0;
    deleted_gcells_count_ = 0;
  }

  NesterovBaseVars& getNbVars() { return nbVars_; }

 private:
  NesterovBaseVars nbVars_;
  std::shared_ptr<PlacerBaseCommon> pbc_;
  utl::Logger* log_ = nullptr;

  [[noreturn]] void reportGCellIndexOutOfBounds(size_t index) const;
  std::vector<GCell> gCellStor_;
  std::vector<GNet> gNetStor_;
  std::vector<GPin> gPinStor_;

  std::vector<GCell*> nbc_gcells_;
  // For usage in routability mode, parallel to nbc_gcells_
  std::vector<odb::Rect> minRcCellSize_;
  std::vector<GNet*> gNets_;
  std::vector<GPin*> gPins_;

  boost::unordered::unordered_flat_map<Instance*, GCell*> gCellMap_;
  boost::unordered::unordered_flat_map<Pin*, GPin*> gPinMap_;
  boost::unordered::unordered_flat_map<Net*, GNet*> gNetMap_;

  boost::unordered::unordered_flat_map<odb::dbInst*, size_t>
      db_inst_to_nbc_index_map_;
  boost::unordered::unordered_flat_map<odb::dbNet*, size_t>
      db_net_to_index_map_;
  boost::unordered::unordered_flat_map<odb::dbITerm*, size_t>
      db_iterm_to_index_map_;
  boost::unordered::unordered_flat_map<odb::dbBTerm*, size_t>
      db_bterm_to_index_map_;

  // These three deques should not be required if placerBase allows for dynamic
  // modifications on its vectors.
  std::deque<Instance> pb_insts_stor_;
  std::deque<Net> pb_nets_stor_;
  std::deque<Pin> pb_pins_stor_;

  int num_threads_;
  // Device-resident state for GPU backends (pin coords + per-net/per-pin
  // buffers; HPWL, WL grad, density gather all read from this).
  // Constructed in the ctor body after gCellStor_ / gPinStor_ / gNetStor_
  // are populated; null when ENABLE_GPU is off or gpl::gpuEnabled() returns
  // false. Must outlive hpwl_backend_ (backend borrows it), so it is
  // declared first and (since C++ destroys members in reverse declaration
  // order) destroyed last.
  std::unique_ptr<DeviceState> device_state_;
  std::unique_ptr<HpwlBackend> hpwl_backend_;
  // WA wirelength gradient dispatcher. CPU backend wraps the
  // updateWireLengthForceWA_native + per-cell helpers below; GPU backend
  // runs the 5-kernel Kokkos pipeline against device_state_'s pool.
  std::unique_ptr<WirelengthGradientBackend> wl_grad_backend_;
  int64_t delta_area_;
  int new_gcells_count_;
  int deleted_gcells_count_;
  nesterovDbCbk* db_cbk_{nullptr};
  std::vector<FloatPoint> pin_grads_;
  bool pin_grads_valid_ = false;
  float pin_grads_wl_coeff_x_ = 0.0f;
  float pin_grads_wl_coeff_y_ = 0.0f;

  // For power-driven clock leaf nets, grads parallel to gCellStor_
  void updateVirtualClockLeafNetForceWA(float wlCoeffX, float wlCoeffY);
  std::vector<VirtualClockLeafNet> virtual_clock_leaf_nets_;
  std::vector<FloatPoint> virtual_clock_leaf_net_grads_;
};

// Stores instances belonging to a specific power domain
// along with fillers and virtual blockages
// Also stores the bin grid for the power domain
// Used to calculate density gradient
class NesterovBase
{
 public:
  NesterovBase(NesterovBaseVars nbVars,
               std::shared_ptr<PlacerBase> pb,
               std::shared_ptr<NesterovBaseCommon> nbc,
               utl::Logger* log);
  ~NesterovBase();

  GCell& getFillerGCell(size_t index)
  {
    if (index >= fillerStor_.size()) [[unlikely]] {
      reportFillerGCellIndexOutOfBounds(index);
    }
    return fillerStor_[index];
  }

  NesterovBaseCommon* getNbc() { return nbc_.get(); }

  const std::vector<GCellHandle>& getGCells() const { return nb_gcells_; }

  // Live instances created since the last optimizer-state update. Their
  // callbacks have already built GCells; some may since have been resized.
  const std::unordered_set<odb::dbInst*>& getNewInstances() const
  {
    return new_instances_;
  }

  float getSumOverflow() const { return sum_overflow_; }
  // The region's unscaled overflow: its iterate's once settleOnIterate()
  // measured it, else its look-ahead's.
  float getSumOverflowUnscaled() const
  {
    return iterate_overflow_unscaled_.value_or(sum_overflow_unscaled_);
  }
  // Unscaled overflow of the placement the bins hold now, normalized as
  // updateNextIter(iter) normalizes it.  Unlike getSumOverflowUnscaled(),
  // this reflects a revert to the snapshot or a change in cell sizes since
  // the last update.
  float getCurrentSumOverflowUnscaled(int iter) const;
  float getBaseWireLengthCoef() const { return baseWireLengthCoef_; }
  float getDensityPenalty() const { return densityPenalty_; }
  // HPWL that the last updateNextIter() measured.  A converged region skips
  // the update, so its value is from an earlier iteration.
  int64_t getIterHpwl() const { return prev_hpwl_; }
  bool isConverged() const { return isConverged_; }
  // Sets densityPenalty_ from the wirelength/density gradient ratio times
  // factor
  void updateDensityPenaltyFromRatio(float factor);

  float getWireLengthGradSum() const { return wireLengthGradSum_; }
  float getDensityGradSum() const { return densityGradSum_; }

  // update gCells with cx, cy
  void updateGCellCenterLocation(const std::vector<FloatPoint>& coordis);

  void updateGCellDensityCenterLocation(const std::vector<FloatPoint>& coordis);

  int getBinCntX() const;
  int getBinCntY() const;
  double getBinSizeX() const;
  double getBinSizeY() const;
  int64_t getOverflowArea() const;
  int64_t getOverflowAreaUnscaled() const;

  std::vector<Bin>& getBins();
  const std::vector<Bin>& getBinsConst() const { return bg_.getBinsConst(); };

  // filler cells / area control
  // will be used in Routability-driven loop
  int getFillerDx() const;
  int getFillerDy() const;
  int getFillerCnt() const;
  int64_t getFillerCellArea() const;
  int64_t getWhiteSpaceArea() const;
  int64_t getMovableArea() const;
  int64_t getTotalFillerArea() const;

  void setMovableArea(int64_t area) { movableArea_ = area; }

  // update
  // fillerArea, whiteSpaceArea, movableArea
  // and totalFillerArea after changing gCell's size
  void updateAreas();

  // update density sizes with changed dx and dy
  void updateDensitySize();

  // Account for retained timing repair and congestion inflation in this region.
  void updateTimingDrivenDensity();

  // should be separately defined.
  // This is mainly used for NesterovLoop
  int64_t getNesterovInstsArea() const;
  int64_t getInflationArea() const;
  int64_t getStdInstArea() const { return this->stdInstsArea_; }
  int64_t getMacroInstArea() const { return this->macroInstsArea_; }

  // sum phi and target density
  // used in NesterovPlace
  float getSumPhi() const;

  //
  // return uniform (lower bound) target density
  // LB of target density is required for massive runs.
  //
  float getUniformTargetDensity() const;

  // estimate target density based on the current placement
  float estimateTargetDensity(float overflow);

  // initTargetDensity is set by users
  // targetDensity is equal to initTargetDensity and
  // would be changed dynamically in RD loop
  //
  float initTargetDensity() const;
  float getTargetDensity() const;

  void setTargetDensity(float targetDensity);
  void checkConsistency();

  // RD can shrink the number of fillerCells.
  void cutFillerCells(int64_t targetFillerArea);

  void updateDensityCoordiLayoutInside(GCell* gcell);

  float getDensityCoordiLayoutInsideX(const GCell* gCell, float cx) const;
  float getDensityCoordiLayoutInsideY(const GCell* gCell, float cy) const;

  // FloatPoint getRegionGradient(const GCell* gCell, FloatPoint nextLocation)
  // const;

  // for preconditioner
  FloatPoint getDensityPreconditioner(const GCell* gCell) const;

  FloatPoint getDensityGradient(const GCell* gCell) const;

  // Fill out[i] with the density gradient for every filler cell in gCells, in
  // parallel. Used by the GPU density backend, whose per-inst gradients come
  // from the device but whose fillers (not in DeviceState) need the host
  // bin-overlap computation — a serial hotspot on the GPU path. Instance
  // entries (NesterovBaseCommon-backed) are left untouched.
  void fillFillerDensityGradients(const std::vector<GCellHandle>& gCells,
                                  std::vector<FloatPoint>& out) const;

  // update electrostatic field within Bin
  void updateDensityFieldBin();

  BinGrid& getBinGrid() { return bg_; }

  // Moves movable instances that start at exactly the same density center,
  // after clamping into the region, with the same size and the same
  // multi-pin nets at the same pin offsets, apart onto a grid of distinct
  // slots around that center. Such cells get identical forces, so they would
  // otherwise never separate. Stacked cells that differ in their pins are left
  // alone: the wirelength gradient separates them.
  void spreadStackedGCells();

  // Nesterov Loop
  void initDensity1();
  float initDensity2(float wlCoeffX, float wlCoeffY);
  void setNpVars(const NesterovPlaceVars* npVars) { npVars_ = npVars; }
  void setIter(int iter) { iter_ = iter; }
  void setMaxPhiCoefChanged(bool maxPhiCoefChanged)
  {
    nbVars_.isMaxPhiCoefChanged = maxPhiCoefChanged;
  }

  void updateGradients(std::vector<FloatPoint>& sumGrads,
                       std::vector<FloatPoint>& wireLengthGrads,
                       std::vector<FloatPoint>& densityGrads,
                       float wlCoeffX,
                       float wlCoeffY);

  void nbUpdatePrevGradient(float wlCoeffX, float wlCoeffY);
  void nbUpdateCurGradient(float wlCoeffX, float wlCoeffY);
  void nbUpdateNextGradient(float wlCoeffX, float wlCoeffY);

  void updateInitialPrevSLPCoordi();

  float getStepLength(const std::vector<FloatPoint>& prevSLPCoordi_,
                      const std::vector<FloatPoint>& prevSLPSumGrads_,
                      const std::vector<FloatPoint>& curSLPCoordi_,
                      const std::vector<FloatPoint>& curSLPSumGrads_);

  void updateNextIter(int iter);
  float getOverflowDenominator(int iter) const;
  void setTrueReprintIterHeader() { reprint_iter_header_ = true; }
  float getPhiCoef(float scaledDiffHpwl) const;
  float getStoredPhiCoef() const { return phiCoef_; }
  float getStoredStepLength() const { return stepLength_; }
  float getStoredCoordiDistance() const { return coordiDistance_; }

  // True once the cells have stopped moving as fast as they were: the
  // per-iteration displacement has come down from its peak.
  //
  // Routability measures where wire will be from where the cells are, so it
  // needs a placement close to where it is going. That is a statement about
  // motion, not about density, and overflow does not capture it: the same
  // overflow can sit at very different displacements depending on how fast
  // the penalty schedule happens to be ramping.
  bool isSettled() const;
  float getSettleRatio() const;
  static constexpr float getSettleFraction() { return kSettleFraction; }

  float getStoredGradDistance() const { return gradDistance_; }

  bool checkConvergence(int gpl_iter_count,
                        int routability_gpl_iter_count,
                        RouteBase* rb);
  // The loop measures the placement at the look-ahead point (curSLPCoordi_),
  // where the gradient is evaluated, one momentum step past Nesterov's
  // iterate (curCoordi_). Once the look-ahead reaches the target overflow,
  // convergence is judged by the iterate's overflow: at the target, the
  // region moves onto its iterate, with the HPWL measured there; above it,
  // the descent goes on from the look-ahead.
  void settleOnIterate(int iter);
  void resetConverged() { isConverged_ = false; }

  bool checkDivergence();
  void saveSnapshot();
  bool revertToSnapshot();

  // GPU device-resident density path: the hot loop no longer syncs coords
  // (or host GCell density centers) every iteration. Cold-path consumers
  // (snapshot save/revert, updateDb, routability filler cut/restore) call
  // this first to lazily refresh host state from the device cur slot.
  // No-op on the CPU path or when host state is already fresh. (TD and
  // routability runs never hold a device context, so they need no call.)
  void pullCoordsFromDevice();
  // pullCoordsFromDevice() plus the cur/prev SLP sum-grads, which the GPU
  // path keeps only on device. No-op on the CPU path.
  void pullSlpFromDevice();

  void updateDensityCenterCur();
  void updateDensityCenterCurSLP();
  void updateDensityCenterPrevSLP();
  void updateDensityCenterNextSLP();

  void nesterovUpdateCoordinates(float coeff);
  bool nesterovUpdateStepLength();
  void nesterovAdjustPhi();

  void resetMinSumOverflow();
  void setPrevHpwl(int64_t prev_hpwl) { prev_hpwl_ = prev_hpwl; }

  bool isDiverged() const { return isDiverged_; }
  // Resets isDiverged_ when no snapshot exists to revert to instead (the only
  // other place that clears it is revertToSnapshot()).
  void clearDivergence() { isDiverged_ = false; }

  void createCbkGCell(odb::dbInst* db_inst, size_t stor_index);
  std::optional<std::pair<odb::dbInst*, size_t>> destroyCbkGCell(
      odb::dbInst* db_inst);
  bool updateHandle(odb::dbInst* db_inst, size_t handle);

  // Must be called after fixPointers() to initialize internal values of gcells,
  // including parallel vectors.
  void updateGCellState();

  // Previous and current position and stored gradient of the instance's GCell
  // (the current gradient is the one the next Nesterov step uses).
  struct SlpState
  {
    FloatPoint prev_pos;
    FloatPoint prev_grad;
    FloatPoint cur_pos;
    FloatPoint cur_grad;
  };
  // std::nullopt when the instance is not in this region. Pulls from the
  // device first on the GPU path.
  std::optional<SlpState> getSlpState(odb::dbInst* db_inst);

  void destroyFillerGCell(size_t index_remove);
  void restoreRemovedFillers();
  void clearRemovedFillers() { removed_fillers_.clear(); }

  // Directly redistributes the existing filler into the free space.
  void redistributeFillerCells();

  void appendGCellCSVNote(const std::string& filename,
                          int iteration,
                          const std::string& message) const;
  // Helper to be used at nesterovPlace.cpp, inside core nesterov loop
  // Example:
  // for(auto& nb : nbVec_) {
  //   nb->writeGCellVectorsToCSV("gcells_vector.csv", nesterov_iter, 320, 1,
  //   1);
  // }
  void writeGCellVectorsToCSV(const std::string& filename,
                              int iteration,
                              int start_iteration = 0,
                              int iteration_stride = 50,
                              int gcell_index_stride = 10) const;

  std::shared_ptr<PlacerBase> getPb() const { return pb_; }

  odb::dbGroup* getGroup() const { return pb_->getGroup(); }

  std::pair<int, int> calculatePlacementPerturbationOffset(
      int dbu_per_micron) const;

  void updateDbIoPins();
  void refreshIoPins();
  // Null unless this region places the IO pins (-place_ios).
  IoPinBase* getIoPins() const { return io_.get(); }
  void setIoPins(std::unique_ptr<IoPinBase> io_pins);

 private:
  friend class TimingRepairIntegrationTest;
  friend class EndOfDescentTest;

  NesterovBaseVars nbVars_;
  std::shared_ptr<PlacerBase> pb_;
  std::shared_ptr<NesterovBaseCommon> nbc_;
  utl::Logger* log_ = nullptr;
  mutable boost::random::mt19937 generator_;

  // Build (or rebuild) the GPU Nesterov device context against the current
  // nb_gcells_ size and sync host coords/grads into it. Called from
  // initDensity1 for the initial construction and from cutFillerCells /
  // restoreRemovedFillers after they resize nb_gcells_. No-op on CPU builds
  // and on GPU builds without a DeviceState (CPU runtime fallback).
  void rebuildNbDeviceCtx();

  // Scatter the named nb_device_ctx_ vector slot into DeviceState's per-inst
  // coord views, refresh device pin locations, and mark the DeviceState
  // coord flag fresh. Called after every GPU coord update (initDensity1,
  // updateInitialPrevSLPCoordi, nesterovUpdateCoordinates, revertToSnapshot,
  // rebuildNbDeviceCtx). No-op on CPU builds and when nb_device_ctx_ is null.
  void commitCoordsToDeviceState(SlpSlot source);

  BinGrid bg_;
  // Per-region FFT field Views (GPU). Declared before fft_ /
  // density_grad_backend_ / nb_device_ctx_ so it outlives the backends that
  // borrow it. Null on CPU builds and when the GPU path is off. Used by both
  // the device-resident density path (via nb_device_ctx_) and the host-staged
  // FFT path (fft_ / density_grad_backend_), so it lives on NesterovBase
  // rather than inside the device context (which is disabled in TD mode).
  std::unique_ptr<RegionDensityField> region_density_field_;
  std::unique_ptr<FFT> fft_;
  std::unique_ptr<DensityGradientBackend> density_grad_backend_;
  std::unique_ptr<NesterovDeviceContext> nb_device_ctx_;

  // True while the host coord vectors / GCell density centers mirror the
  // device state. The device-resident hot loop clears it each iteration;
  // pullCoordsFromDevice() restores it on demand. Always true on CPU.
  // Only ENABLE_GPU code reads it, but the field stays unconditional so
  // the class layout is identical in both builds (the ctor references it
  // to keep CPU-only clang builds quiet about the unused private field).
  bool host_coords_fresh_ = true;

  // Escape hatch for the device-resident density pipeline: set
  // GPL_GPU_HOST_DENSITY=1 to fall back to the per-iteration host
  // scatter/FFT staging path. Read in rebuildNbDeviceCtx() (reached from
  // initDensity1 and the filler cut/restore paths); always false in
  // TD/routability modes regardless of the env var. Same ENABLE_GPU-only
  // readers (and the same ctor reference) as host_coords_fresh_.
  bool use_device_density_ = false;

  int fillerDx_ = 0;
  int fillerDy_ = 0;
  int64_t whiteSpaceArea_ = 0;
  int64_t movableArea_ = 0;
  int64_t totalFillerArea_ = 0;
  int64_t initial_filler_area_ = 0;

  int64_t stdInstsArea_ = 0;
  int64_t macroInstsArea_ = 0;

  [[noreturn]] void reportFillerGCellIndexOutOfBounds(size_t index) const;
  std::vector<GCell> fillerStor_;
  std::vector<GCellHandle> nb_gcells_;

  std::unordered_map<odb::dbInst*, size_t> db_inst_to_nb_index_;
  std::unordered_map<size_t, size_t> filler_stor_index_to_nb_index_;

  // used to update gcell states after fixPointers() is called. Holds only
  // instances that are still alive: destroyCbkGCell() drops its entry, so a
  // deleted dbInst whose memory odb reuses cannot appear twice.
  std::unordered_set<odb::dbInst*> new_instances_;

  struct RemovedFillerState
  {
    GCell gcell;
    FloatPoint curSLPCoordi;
    FloatPoint curSLPWireLengthGrads;
    FloatPoint curSLPDensityGrads;
    FloatPoint curSLPSumGrads;
    FloatPoint nextSLPCoordi;
    FloatPoint nextSLPWireLengthGrads;
    FloatPoint nextSLPDensityGrads;
    FloatPoint nextSLPSumGrads;
    FloatPoint prevSLPCoordi;
    FloatPoint prevSLPWireLengthGrads;
    FloatPoint prevSLPDensityGrads;
    FloatPoint prevSLPSumGrads;
    FloatPoint curCoordi;
    FloatPoint nextCoordi;
    FloatPoint initCoordi;
    FloatPoint snapshotCoordi;
    FloatPoint snapshotSLPCoordi;
    FloatPoint snapshotSLPSumGrads;
    FloatPoint snapshotPrevSLPSumGrads;
  };

  std::vector<RemovedFillerState> removed_fillers_;

  float sumPhi_ = 0;
  float phiCoef_ = 0;
  float targetDensity_ = 0;
  float uniformTargetDensity_ = 0;

  // StepLength parameters (also included in the np debugPrint)
  // alpha
  float stepLength_ = 0;
  float coordiDistance_ = 0;
  float gradDistance_ = 0;

  // Largest per-iteration displacement seen so far, the yardstick isSettled()
  // measures the current one against.
  float peak_coordi_distance_ = 0;

  // Fraction of its own peak the per-iteration displacement must fall to for
  // the placement to count as settled. A ratio rather than a length, so it
  // carries no bin size, no DBU constant, and no dependence on the penalty
  // schedule's rate.
  static constexpr float kSettleFraction = 0.6f;

  // Nesterov loop data for each region, using parallel vectors
  // SLP is Step Length Prediction.
  //
  // y_st, y_dst, y_wdst, w_pdst
  std::vector<FloatPoint> curSLPCoordi_;
  std::vector<FloatPoint> curSLPWireLengthGrads_;
  std::vector<FloatPoint> curSLPDensityGrads_;
  std::vector<FloatPoint> curSLPSumGrads_;

  // y0_st, y0_dst, y0_wdst, y0_pdst
  std::vector<FloatPoint> nextSLPCoordi_;
  std::vector<FloatPoint> nextSLPWireLengthGrads_;
  std::vector<FloatPoint> nextSLPDensityGrads_;
  std::vector<FloatPoint> nextSLPSumGrads_;

  // z_st, z_dst, z_wdst, z_pdst
  std::vector<FloatPoint> prevSLPCoordi_;
  std::vector<FloatPoint> prevSLPWireLengthGrads_;
  std::vector<FloatPoint> prevSLPDensityGrads_;
  std::vector<FloatPoint> prevSLPSumGrads_;

  // x_st and x0_st
  std::vector<FloatPoint> curCoordi_;
  std::vector<FloatPoint> nextCoordi_;

  // save initial coordinates -- needed for RD
  std::vector<FloatPoint> initCoordi_;

  // Snapshot data for routability, parallel vectors
  std::vector<FloatPoint> snapshotCoordi_;
  std::vector<FloatPoint> snapshotSLPCoordi_;
  std::vector<FloatPoint> snapshotSLPSumGrads_;
  std::vector<FloatPoint> snapshotPrevSLPSumGrads_;
  float snapshotDensityPenalty_ = 0;
  float snapshotStepLength_ = 0;

  // For destroying elements in parallel vectors
  void swapAndPop(std::vector<FloatPoint>& vec,
                  size_t remove_index,
                  size_t last_index);
  void swapAndPopParallelVectors(size_t remove_index, size_t last_index);
  void appendParallelVectors();
  // Point whichever storage owns nb_gcells_[nb_index] back at nb_index.
  void rebindHandleIndex(size_t nb_index);

  float wireLengthGradSum_ = 0;
  float densityGradSum_ = 0;

  // opt_phi_cof
  float densityPenalty_ = 0;

  // base_wcof
  float baseWireLengthCoef_ = 0;

  // phi is described in ePlace paper.
  float sum_overflow_ = 0;
  float sum_overflow_unscaled_ = 0;
  // Overflow at Nesterov's iterate (curCoordi_), measured by settleOnIterate()
  // once the look-ahead reaches the target overflow; cleared when the
  // look-ahead's overflow is measured again.
  std::optional<float> iterate_overflow_unscaled_;
  float prev_reported_overflow_unscaled_ = 0;

  // half-parameter-wire-length
  int64_t prev_hpwl_ = 0;
  int64_t prev_reported_hpwl_ = 0;

  bool isDiverged_ = false;

  const NesterovPlaceVars* npVars_ = nullptr;

  float minSumOverflow_ = 1e30;
  float hpwlWithMinSumOverflow_ = 1e30;
  int iter_ = 0;
  bool isConverged_ = false;
  bool reprint_iter_header_ = false;

  void initFillerGCells();

  std::unique_ptr<IoPinBase> io_;
};

inline std::vector<Bin>& NesterovBase::getBins()
{
  return bg_.getBins();
}

class biNormalParameters
{
 public:
  float meanX;
  float meanY;
  float sigmaX;
  float sigmaY;
  float lx;
  float ly;
  float ux;
  float uy;
};

class GCellHandle
{
 public:
  GCellHandle(NesterovBaseCommon* nbc, size_t idx)
      : storage_(nbc), storage_index_(idx)
  {
  }

  GCellHandle(NesterovBase* nb, size_t idx) : storage_(nb), storage_index_(idx)
  {
  }

  // Non-const versions
  GCell* operator->() { return &getGCell(); }
  GCell& operator*() { return getGCell(); }
  operator GCell*() { return &getGCell(); }

  // Const versions
  const GCell* operator->() const { return &getGCell(); }
  const GCell& operator*() const { return getGCell(); }
  operator const GCell*() const { return &getGCell(); }

  bool isNesterovBaseCommon() const
  {
    return std::holds_alternative<NesterovBaseCommon*>(storage_);
  }

  void updateHandle(NesterovBaseCommon* nbc, size_t new_index)
  {
    storage_ = nbc;
    storage_index_ = new_index;
  }

  void updateHandle(NesterovBase* nb, size_t new_index)
  {
    storage_ = nb;
    storage_index_ = new_index;
  }

  size_t getStorageIndex() const { return storage_index_; }

 private:
  using StorageVariant = std::variant<NesterovBaseCommon*, NesterovBase*>;

  GCell& getGCell() const
  {
    if (std::holds_alternative<NesterovBaseCommon*>(storage_)) {
      return std::get<NesterovBaseCommon*>(storage_)->getGCell(storage_index_);
    }
    return std::get<NesterovBase*>(storage_)->getFillerGCell(storage_index_);
  }

  StorageVariant storage_;
  size_t storage_index_;
};

inline bool isValidSigType(const odb::dbSigType& db_type)
{
  return (db_type == odb::dbSigType::SIGNAL
          || db_type == odb::dbSigType::CLOCK);
}

inline constexpr const char* format_label_int = "{:27} {:10}";
inline constexpr const char* format_label_float = "{:27} {:10.4f}";
inline constexpr const char* format_label_um2 = "{:27} {:10.3f} um^2";
inline constexpr const char* format_label_percent = "{:27} {:10.2f} %";
inline constexpr const char* format_label_um2_with_delta
    = "{:27} {:10.3f} um^2 ({:+.2f}%)";

inline FloatPoint NesterovBase::getDensityGradient(const GCell* gCell) const
{
  const std::pair<int, int> pairX = bg_.getDensityMinMaxIdxX(gCell);
  const std::pair<int, int> pairY = bg_.getDensityMinMaxIdxY(gCell);

  FloatPoint electroForce;

  const int bin_cnt_x = bg_.getBinCntX();
  const auto& bins = bg_.getBinsConst();
  const float scale = gCell->getDensityScale();

  for (int i = pairX.first; i < pairX.second; i++) {
    for (int j = pairY.first; j < pairY.second; j++) {
      const Bin& bin = bins[j * bin_cnt_x + i];
      const float overlapArea = getOverlapDensityArea(bin, gCell) * scale;

      electroForce.x += overlapArea * bin.electroFieldX();
      electroForce.y += overlapArea * bin.electroFieldY();
    }
  }

  return electroForce;
}

}  // namespace gpl

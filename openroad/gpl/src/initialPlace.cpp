// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include "initialPlace.h"

#include <Kokkos_Core.hpp>
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

#include "AbstractGraphics.h"
#include "kokkosRuntime.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "placerBase.h"
#include "solver.h"
#include "utl/Logger.h"

namespace gpl {

using T = Eigen::Triplet<float>;

// Only movable IO port pins are excluded from the initial B2B solve;
// fixed ports (LOCKED/FIRM/COVER) keep anchoring cells here.
static bool isMovableIoPin(const Pin* pin, bool place_ios_mode)
{
  return place_ios_mode && pin->isBTerm()
         && !pin->getDbBTerm()->getFirstPinPlacementStatus().isFixed();
}

static std::pair<int, int> getRegionCenter(odb::dbRegion* region,
                                           const int fallback_cx,
                                           const int fallback_cy)
{
  auto boundaries = region->getBoundaries();
  if (boundaries.empty()) {
    return {fallback_cx, fallback_cy};
  }
  int x_min = std::numeric_limits<int>::max();
  int y_min = std::numeric_limits<int>::max();
  int x_max = std::numeric_limits<int>::min();
  int y_max = std::numeric_limits<int>::min();
  for (auto boundary : boundaries) {
    x_min = std::min(x_min, boundary->xMin());
    y_min = std::min(y_min, boundary->yMin());
    x_max = std::max(x_max, boundary->xMax());
    y_max = std::max(y_max, boundary->yMax());
  }
  return {x_max - (x_max - x_min) / 2, y_max - (y_max - y_min) / 2};
}

InitialPlaceVars::InitialPlaceVars(const PlaceOptions& options,
                                   const bool debug)
    : maxIter(options.initialPlaceMaxIter),
      minDiffLength(options.initialPlaceMinDiffLength),
      maxSolverIter(options.initialPlaceMaxSolverIter),
      maxFanout(options.initialPlaceMaxFanout),
      netWeightScale(options.initialPlaceNetWeightScale),
      debug(debug),
      forceCenter(options.forceCenterInitialPlace),
      placeIosMode(options.placeIosMode)
{
}

InitialPlace::InitialPlace(InitialPlaceVars ipVars,
                           std::shared_ptr<PlacerBaseCommon> pbc,
                           std::vector<std::shared_ptr<PlacerBase>>& pbVec,
                           std::unique_ptr<AbstractGraphics> graphics,
                           utl::Logger* log)
    : ipVars_(ipVars),
      pbc_(std::move(pbc)),
      pbVec_(pbVec),
      graphics_(std::move(graphics)),
      log_(log)
{
}

void InitialPlace::doConjugateGradientPlace(int threads)
{
  log_->info(utl::GPL, 5, "---- Execute Conjugate Gradient Initial Placement.");
  ResidualError error;

  if (graphics_) {
    graphics_->setDebugOn(ipVars_.debug);
  }
  const bool graphics_enabled = graphics_ && graphics_->enabled();
  if (graphics_enabled) {
    graphics_->debugForInitialPlace(pbc_, pbVec_);
  }

  placeInstsInitialPositions();

  // set ExtId for idx reference // easy recovery
  setPlaceInstExtId();

  // Regularize any connected component that has no fixed anchor on solved nets
  // (e.g. under -place_ios on unanchored logic/clock islands), so its B2B
  // Laplacian is SPD instead of drifting along the constant nullspace.
  markUnanchoredComponents();

  if (graphics_enabled) {
    gif_key_ = graphics_->gifStart("initPlacement.gif");
  }

  const KokkosContext kokkos_ctx{hostExecutionSpace(log_, threads)};
  for (size_t iter = 1; iter <= ipVars_.maxIter; iter++) {
    updatePinInfo();
    createSparseMatrix(kokkos_ctx);
    error = cpuSparseSolve(ipVars_.maxSolverIter,
                           iter,
                           placeInstForceMatrixX_,
                           fixedInstForceVecX_,
                           instLocVecX_,
                           placeInstForceMatrixY_,
                           fixedInstForceVecY_,
                           instLocVecY_,
                           log_,
                           threads);

    if (graphics_enabled) {
      graphics_->cellPlot(true);

      odb::Rect region;
      odb::Rect bbox = pbc_->db()->getChip()->getBlock()->getBBox()->getBox();
      int max_dim = std::max(bbox.dx(), bbox.dy());
      double dbu_per_pixel = static_cast<double>(max_dim) / 1000.0;
      graphics_->gifAddFrame(gif_key_, region, 500, dbu_per_pixel, 20);
    }

    if (!std::isfinite(error.x) || !std::isfinite(error.y)) {
      log_->warn(utl::GPL,
                 325,
                 "Conjugate gradient initial placement solver failed at "
                 "iteration {}. ",
                 iter);
      break;
    }

    float error_max = std::max(error.x, error.y);
    log_->report(
        "[InitialPlace]  Iter: {} conjugate gradient residual: {:0.8f} HPWL: "
        "{}",
        iter,
        error_max,
        pbc_->getHpwl());
    updateCoordi();

    if (error_max <= 1e-5 && iter >= 5) {
      break;
    }
  }

  if (graphics_enabled) {
    graphics_->gifEnd(gif_key_);
    graphics_->setDebugOn(false);
    graphics_->cellPlot(false);
  }
}

void InitialPlace::markUnanchoredComponents()
{
  const size_t place_cnt = pbc_->placeInsts().size();
  inst_needs_center_reg_.assign(place_cnt, false);
  if (!ipVars_.placeIosMode || place_cnt == 0) {
    return;
  }

  std::vector<int> parent(place_cnt);
  std::iota(parent.begin(), parent.end(), 0);
  auto find_root = [&parent](int x) {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  };

  std::vector<bool> anchored(place_cnt, false);
  for (const auto& net : pbc_->getNets()) {
    const auto& pins = net->getPins();
    if (pins.size() <= 1 || pins.size() >= ipVars_.maxFanout) {
      continue;
    }
    bool has_fixed = false;
    int first_mov = -1;
    for (const Pin* pin : pins) {
      if (isMovableIoPin(pin, ipVars_.placeIosMode)) {
        continue;
      }
      if (pin->isPlaceInstConnected() && !pin->getInstance()->isLocked()) {
        const int idx = pin->getInstance()->getExtId();
        if (first_mov < 0) {
          first_mov = idx;
        } else {
          const int ra = find_root(first_mov);
          const int rb = find_root(idx);
          if (ra != rb) {
            parent[rb] = ra;
            if (anchored[rb]) {
              anchored[ra] = true;
            }
          }
        }
      } else {
        has_fixed = true;
      }
    }
    if (has_fixed && first_mov >= 0) {
      anchored[find_root(first_mov)] = true;
    }
  }

  for (size_t i = 0; i < place_cnt; ++i) {
    inst_needs_center_reg_[i] = !anchored[find_root(static_cast<int>(i))];
  }
}

void InitialPlace::placeInstsInitialPositions()
{
  const int core_center_x = pbc_->getDie().coreCx();
  const int core_center_y = pbc_->getDie().coreCy();

  int count_region_center = 0;
  int count_db_location = 0;
  int count_core_center = 0;

  for (auto& inst : pbc_->placeInsts()) {
    if (inst->isLocked()) {
      continue;
    }

    const auto db_inst = inst->dbInst();
    const auto group = db_inst->getGroup();

    if (group && group->getRegion()) {
      const auto [rx, ry]
          = getRegionCenter(group->getRegion(), core_center_x, core_center_y);
      inst->setCenterLocation(rx, ry);
      ++count_region_center;
    } else if (!ipVars_.forceCenter && db_inst->isPlaced()) {
      const auto bbox = db_inst->getBBox()->getBox();
      inst->setCenterLocation(bbox.xCenter(), bbox.yCenter());
      ++count_db_location;
    } else {
      inst->setCenterLocation(core_center_x, core_center_y);
      ++count_core_center;
    }
  }

  log_->info(utl::GPL,
             51,
             "Source of initial instance position counters:\n"
             "\tOdb location = {}"
             "\tCore center = {}"
             "\tRegion center = {}",
             count_db_location,
             count_core_center,
             count_region_center);
}

void InitialPlace::setPlaceInstExtId()
{
  // reset ExtId for all instances
  for (auto& inst : pbc_->getInsts()) {
    inst->setExtId(INT_MAX);
  }
  // set index only with place-able instances
  for (auto& inst : pbc_->placeInsts()) {
    inst->setExtId(&inst - pbc_->placeInsts().data());
  }
}

namespace {
// Per-chunk B2B buffers merged in chunk order for deterministic assembly.
struct alignas(64) AxisAccum
{
  std::vector<T> triplets;
  std::vector<std::pair<int, float>> rhs;
};

void addB2bEdge(const Pin* p1,
                const Pin* p2,
                const bool is_x,
                const float net_w,
                const InitialPlaceVars& vars,
                AxisAccum& out)
{
  // No need to fill in when both pins belong to the same instance.
  if (p1->getInstance() == p2->getInstance()) {
    return;
  }
  const auto pos = [is_x](const auto* o) { return is_x ? o->cx() : o->cy(); };
  const int x1 = pos(p1);
  const int x2 = pos(p2);
  const float w = net_w / std::max(std::abs(x1 - x2), vars.minDiffLength);
  const Instance* i1 = p1->getInstance();
  const Instance* i2 = p2->getInstance();
  const bool c1 = p1->isPlaceInstConnected();
  const bool c2 = p2->isPlaceInstConnected();
  auto add_fixed_terminal
      = [&](const Instance* inst, const int pin_pos, const int fixed_pos) {
          const int id = inst->getExtId();
          out.triplets.emplace_back(id, id, w);
          out.rhs.emplace_back(id, w * (fixed_pos - (pin_pos - pos(inst))));
        };

  if (c1 && c2) {
    // Both pins come from placement instances.
    const bool locked1 = i1->isLocked();
    const bool locked2 = i2->isLocked();
    if (!locked1 && !locked2) {
      // Both movable: standard B2B matrix terms.
      const int id1 = i1->getExtId();
      const int id2 = i2->getExtId();
      const float f = w * ((x1 - pos(i1)) - (x2 - pos(i2)));
      out.triplets.insert(
          out.triplets.end(),
          {{id1, id1, w}, {id2, id2, w}, {id1, id2, -w}, {id2, id1, -w}});
      out.rhs.insert(out.rhs.end(), {{id1, -f}, {id2, f}});
    } else if (locked1 && !locked2) {
      // inst1 is fixed: treat pin1 as a fixed terminal for inst2.
      add_fixed_terminal(i2, x2, x1);
    } else if (!locked1 && locked2) {
      // inst2 is fixed: treat pin2 as a fixed terminal for inst1.
      add_fixed_terminal(i1, x1, x2);
    }
    // Both locked: no matrix or RHS contribution needed.
  } else if (!c1 && c2) {
    // pin1 from IO port / pin2 from placement instance.
    add_fixed_terminal(i2, x2, x1);
  } else if (c1 && !c2) {
    // pin1 from placement instance / pin2 from IO port.
    add_fixed_terminal(i1, x1, x2);
  }
}

void accumulateNetB2b(const Net* net,
                      const InitialPlaceVars& vars,
                      std::vector<Pin*>& solve_pins,
                      std::array<AxisAccum, 2>& local)
{
  // Skip small nets and escape long calculations on huge fanout.
  // Preserve prior semantics where negative maxFanout means never skip.
  const size_t raw_pins = net->getPins().size();
  if (raw_pins <= 1
      || (vars.maxFanout >= 0
          && std::cmp_greater_equal(raw_pins, vars.maxFanout))) {
    return;
  }
  const float net_w = vars.netWeightScale / (raw_pins - 1);
  solve_pins.clear();
  constexpr size_t kNoExt = std::numeric_limits<size_t>::max();
  std::array<size_t, 4> ext{kNoExt, kNoExt, kNoExt, kNoExt};
  for (Pin* pin : net->getPins()) {
    if (!isMovableIoPin(pin, vars.placeIosMode)) {
      const size_t idx = solve_pins.size();
      ext[0] = pin->isMinPinX() ? idx : ext[0];
      ext[1] = pin->isMaxPinX() ? idx : ext[1];
      ext[2] = pin->isMinPinY() ? idx : ext[2];
      ext[3] = pin->isMaxPinY() ? idx : ext[3];
      solve_pins.push_back(pin);
    }
  }
  // B2B modeling on min/max X and Y pins for each pair of pins on the net.
  for (size_t i = 1; i < solve_pins.size(); ++i) {
    for (size_t j = 0; j < i; ++j) {
      for (size_t a = 0; a < 2; ++a) {
        if (i == ext[2 * a] || i == ext[2 * a + 1] || j == ext[2 * a]
            || j == ext[2 * a + 1]) {
          addB2bEdge(
              solve_pins[i], solve_pins[j], a == 0, net_w, vars, local[a]);
        }
      }
    }
  }
}

void finalizeAxis(std::vector<T>& base_list,
                  const std::vector<std::array<AxisAccum, 2>>& local,
                  const int axis,
                  Eigen::VectorXf& rhs_vec,  // NOLINT(misc-include-cleaner)
                  SMatrix& mat)
{
  size_t total = base_list.size();
  for (const auto& loc : local) {
    total += loc[axis].triplets.size();
  }
  base_list.reserve(total);
  for (const auto& loc : local) {
    const auto& ax = loc[axis];
    base_list.insert(base_list.end(), ax.triplets.begin(), ax.triplets.end());
    for (const auto& [idx, val] : ax.rhs) {
      rhs_vec(idx) += val;
    }
  }
  mat.setFromTriplets(base_list.begin(), base_list.end());
}
}  // namespace

void InitialPlace::updatePinInfo()
{
  for (auto& pin : pbc_->getPins()) {
    pin->unsetMinPinX();
    pin->unsetMinPinY();
    pin->unsetMaxPinX();
    pin->unsetMaxPinY();
  }

  for (auto& net : pbc_->getNets()) {
    Pin *pinMinX = nullptr, *pinMinY = nullptr;
    Pin *pinMaxX = nullptr, *pinMaxY = nullptr;
    int lx = INT_MAX, ly = INT_MAX;
    int ux = INT_MIN, uy = INT_MIN;

    // Mark B2B info on Pin structures
    for (auto& pin : net->getPins()) {
      if (isMovableIoPin(pin, ipVars_.placeIosMode)) {
        continue;
      }
      if (lx > pin->cx()) {
        if (pinMinX) {
          pinMinX->unsetMinPinX();
        }
        lx = pin->cx();
        pinMinX = pin;
        pinMinX->setMinPinX();
      }

      if (ux < pin->cx()) {
        if (pinMaxX) {
          pinMaxX->unsetMaxPinX();
        }
        ux = pin->cx();
        pinMaxX = pin;
        pinMaxX->setMaxPinX();
      }

      if (ly > pin->cy()) {
        if (pinMinY) {
          pinMinY->unsetMinPinY();
        }
        ly = pin->cy();
        pinMinY = pin;
        pinMinY->setMinPinY();
      }

      if (uy < pin->cy()) {
        if (pinMaxY) {
          pinMaxY->unsetMaxPinY();
        }
        uy = pin->cy();
        pinMaxY = pin;
        pinMaxY->setMaxPinY();
      }
    }
  }
}

// solve placeInstForceMatrixX_ * xcg_x_ = xcg_b_ and placeInstForceMatrixY_ *
// ycg_x_ = ycg_b_ eq.
void InitialPlace::createSparseMatrix(const KokkosContext& kokkos_ctx)
{
  const int placeCnt = pbc_->placeInsts().size();
  instLocVecX_.resize(placeCnt);
  fixedInstForceVecX_.resize(placeCnt);
  instLocVecY_.resize(placeCnt);
  fixedInstForceVecY_.resize(placeCnt);

  placeInstForceMatrixX_.resize(placeCnt, placeCnt);
  placeInstForceMatrixY_.resize(placeCnt, placeCnt);

  // listX/listY hold Eigen triplets (row, col, val) for SparseMatrix assembly.
  std::vector<T> listX, listY;
  const int core_cx = pbc_->getDie().coreCx();
  const int core_cy = pbc_->getDie().coreCy();
  constexpr float kCenterAnchorWeight = 1e-4f;

  // Initialize coordinate/RHS vectors and pin locked/unanchored instances.
  for (auto& inst : pbc_->placeInsts()) {
    int idx = inst->getExtId();
    instLocVecX_(idx) = inst->cx();
    instLocVecY_(idx) = inst->cy();
    fixedInstForceVecX_(idx) = fixedInstForceVecY_(idx) = 0;
    if (inst->isLocked()) {
      listX.emplace_back(idx, idx, 1.0f);
      listY.emplace_back(idx, idx, 1.0f);
      fixedInstForceVecX_(idx) = inst->cx();
      fixedInstForceVecY_(idx) = inst->cy();
    } else if (inst_needs_center_reg_[idx]) {
      int anchor_x = core_cx;
      int anchor_y = core_cy;
      const auto group = inst->dbInst()->getGroup();
      if (group && group->getRegion()) {
        const auto [rx, ry]
            = getRegionCenter(group->getRegion(), core_cx, core_cy);
        anchor_x = rx;
        anchor_y = ry;
      }
      listX.emplace_back(idx, idx, kCenterAnchorWeight);
      listY.emplace_back(idx, idx, kCenterAnchorWeight);
      fixedInstForceVecX_(idx) = kCenterAnchorWeight * anchor_x;
      fixedInstForceVecY_(idx) = kCenterAnchorWeight * anchor_y;
    }
  }

  const auto& nets = pbc_->getNets();
  // Contiguous net chunks merged in chunk order reproduce the serial triplet
  // order, so setFromTriplets' float sums match at any thread count.
  const std::size_t num_nets = nets.size();
  const std::size_t num_chunks = std::max<std::size_t>(
      1, std::min<std::size_t>(kokkos_ctx.space.concurrency(), num_nets));
  std::vector<std::array<AxisAccum, 2>> local(num_chunks);
  Kokkos::parallel_for(
      "gpl::accumulateNetB2b",
      HostRange(kokkos_ctx.space, 0, num_chunks),
      [&](const std::size_t chunk) {
        const std::size_t begin = chunk * num_nets / num_chunks;
        const std::size_t end = (chunk + 1) * num_nets / num_chunks;
        std::vector<Pin*> solve_pins;
        for (std::size_t i = begin; i < end; ++i) {
          accumulateNetB2b(nets[i], ipVars_, solve_pins, local[chunk]);
        }
      });

  // The X and Y systems are independent.
  Kokkos::parallel_for(
      "gpl::finalizeB2bAxes",
      HostRange(kokkos_ctx.space, 0, 2),
      [&](const std::size_t axis) {
        if (axis == 0) {
          finalizeAxis(
              listX, local, 0, fixedInstForceVecX_, placeInstForceMatrixX_);
        } else {
          finalizeAxis(
              listY, local, 1, fixedInstForceVecY_, placeInstForceMatrixY_);
        }
      });
}

void InitialPlace::updateCoordi()
{
  // A non-finite solution keeps the current coordinate.
  const auto clamp_to_core = [](double v, double lo, double hi, int cur) {
    return std::isfinite(v) ? static_cast<int>(std::clamp(v, lo, hi)) : cur;
  };
  for (auto& inst : pbc_->placeInsts()) {
    int idx = inst->getExtId();
    if (!inst->isLocked()) {
      // Constrain to core area before float -> int conversion.
      const auto& die = pbc_->getDie();
      int new_x = clamp_to_core(
          instLocVecX_(idx), die.coreLx(), die.coreUx(), inst->cx());
      int new_y = clamp_to_core(
          instLocVecY_(idx), die.coreLy(), die.coreUy(), inst->cy());

      // If instance has a region constraint, use that instead
      const auto db_inst = inst->dbInst();
      const auto group = db_inst->getGroup();
      if (group && group->getRegion()) {
        auto boundaries = group->getRegion()->getBoundaries();
        if (!boundaries.empty()) {
          int region_x_min = std::numeric_limits<int>::max();
          int region_y_min = std::numeric_limits<int>::max();
          int region_x_max = std::numeric_limits<int>::min();
          int region_y_max = std::numeric_limits<int>::min();

          for (auto boundary : boundaries) {
            region_x_min = std::min(region_x_min, boundary->xMin());
            region_y_min = std::min(region_y_min, boundary->yMin());
            region_x_max = std::max(region_x_max, boundary->xMax());
            region_y_max = std::max(region_y_max, boundary->yMax());
          }

          new_x = std::max(new_x, region_x_min);
          new_x = std::min(new_x, region_x_max);
          new_y = std::max(new_y, region_y_min);
          new_y = std::min(new_y, region_y_max);
        }
      }

      inst->dbSetCenterLocation(new_x, new_y);
      inst->dbSetPlaced();
    }
  }
}

}  // namespace gpl

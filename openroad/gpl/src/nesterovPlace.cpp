// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

// Debug controls: npinit, updateGrad, np, updateNextIter

#include "nesterovPlace.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "AbstractGraphics.h"
#include "clockBase.h"
#include "gpl/Replace.h"
#include "ioPinBase.h"
#include "nesterovBase.h"
#include "odb/db.h"
#include "placerBase.h"
#include "powerBase.h"
#include "routeBase.h"
#include "timingBase.h"
#include "utl/Logger.h"

namespace gpl {
using utl::GPL;

NesterovPlace::NesterovPlace(const NesterovPlaceVars& npVars,
                             const std::shared_ptr<PlacerBaseCommon>& pbc,
                             const std::shared_ptr<NesterovBaseCommon>& nbc,
                             std::vector<std::shared_ptr<PlacerBase>>& pbVec,
                             std::vector<std::shared_ptr<NesterovBase>>& nbVec,
                             std::shared_ptr<RouteBase> rb,
                             std::shared_ptr<TimingBase> tb,
                             std::shared_ptr<ClockBase> cb,
                             std::shared_ptr<PowerBase> pwb,
                             std::unique_ptr<gpl::AbstractGraphics> graphics,
                             utl::Logger* log)
    : npVars_(npVars)
{
  pbc_ = pbc;
  nbc_ = nbc;
  pbVec_ = pbVec;
  nbVec_ = nbVec;
  rb_ = std::move(rb);
  tb_ = std::move(tb);
  cb_ = std::move(cb);
  pwb_ = std::move(pwb);
  log_ = log;

  db_cbk_ = std::make_unique<nesterovDbCbk>(this);
  nbc_->setCbk(db_cbk_.get());
  if (npVars_.timingDrivenMode) {
    db_cbk_->addOwner(pbc_->db()->getChip()->getBlock());
  }

  if (graphics) {
    graphics_ = std::move(graphics);
    graphics_->setDebugOn(npVars.debug);
    graphics_->debugForNesterovPlace(this,
                                     pbc_,
                                     nbc_,
                                     rb_,
                                     pbVec_,
                                     nbVec_,
                                     npVars_.debug_draw_bins,
                                     npVars_.debug_inst,
                                     npVars_.debug_pin);
  }

  // An empty schedule has no step to take; readers index the thresholds.
  is_routability_need_ = !npVars_.routabilityInflationOverflows.empty();
  init();
}

NesterovPlace::~NesterovPlace()
{
  reset();
}

void NesterovPlace::npUpdatePrevGradient(
    const std::shared_ptr<NesterovBase>& nb)
{
  nb->nbUpdatePrevGradient(wireLengthCoefX_, wireLengthCoefY_);
  float wireLengthGradSum = nb->getWireLengthGradSum();
  float densityGradSum = nb->getDensityGradSum();

  if (wireLengthGradSum == 0
      && recursionCntWlCoef_ < gpl::NesterovPlaceVars::maxRecursionWlCoef) {
    wireLengthCoefX_ *= 0.5;
    wireLengthCoefY_ *= 0.5;
    baseWireLengthCoef_ *= 0.5;
    debugPrint(
        log_,
        GPL,
        "updateGrad",
        1,
        "sum(WL gradient) = 0 detected, trying again with wlCoef: {:g} {:g}",
        wireLengthCoefX_,
        wireLengthCoefY_);

    // update WL forces
    nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);

    // recursive call again with smaller wirelength coef
    recursionCntWlCoef_++;
    npUpdatePrevGradient(nb);
    return;
  }

  checkInvalidValues(wireLengthGradSum, densityGradSum);
}

void NesterovPlace::npUpdateCurGradient(const std::shared_ptr<NesterovBase>& nb)
{
  nb->nbUpdateCurGradient(wireLengthCoefX_, wireLengthCoefY_);
  float wireLengthGradSum = nb->getWireLengthGradSum();
  float densityGradSum = nb->getDensityGradSum();

  if (wireLengthGradSum == 0
      && recursionCntWlCoef_ < gpl::NesterovPlaceVars::maxRecursionWlCoef) {
    wireLengthCoefX_ *= 0.5;
    wireLengthCoefY_ *= 0.5;
    baseWireLengthCoef_ *= 0.5;
    debugPrint(
        log_,
        GPL,
        "updateGrad",
        1,
        "sum(WL gradient) = 0 detected, trying again with wlCoef: {:g} {:g}",
        wireLengthCoefX_,
        wireLengthCoefY_);

    // update WL forces
    nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);

    // recursive call again with smaller wirelength coef
    recursionCntWlCoef_++;
    npUpdateCurGradient(nb);
    return;
  }

  checkInvalidValues(wireLengthGradSum, densityGradSum);
}

void NesterovPlace::npUpdateNextGradient(
    const std::shared_ptr<NesterovBase>& nb)
{
  nb->nbUpdateNextGradient(wireLengthCoefX_, wireLengthCoefY_);

  float wireLengthGradSum = nb->getWireLengthGradSum();
  float densityGradSum = nb->getDensityGradSum();

  if (wireLengthGradSum == 0
      && recursionCntWlCoef_ < gpl::NesterovPlaceVars::maxRecursionWlCoef) {
    wireLengthCoefX_ *= 0.5;
    wireLengthCoefY_ *= 0.5;
    baseWireLengthCoef_ *= 0.5;
    debugPrint(
        log_,
        GPL,
        "updateGrad",
        1,
        "sum(WL gradient) = 0 detected, trying again with wlCoef: {:g} {:g}",
        wireLengthCoefX_,
        wireLengthCoefY_);

    // update WL forces
    nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);

    // recursive call again with smaller wirelength coef
    recursionCntWlCoef_++;
    npUpdateNextGradient(nb);
    return;
  }
  checkInvalidValues(wireLengthGradSum, densityGradSum);
}

void NesterovPlace::init()
{
  // foreach nesterovbase call init
  total_sum_overflow_binormal_ = 0;
  total_sum_overflow_ = 0;
  float totalBaseWireLengthCoeff = 0;
  std::vector<odb::dbGroup*> region_groups;
  region_groups.reserve(nbVec_.size());
  for (size_t r = 0; r < nbVec_.size(); ++r) {
    auto& nb = nbVec_[r];
    nb->setRegionIndex(r);
    region_groups.push_back(nb->getGroup());
    nb->setNpVars(&npVars_);
    nb->spreadStackedGCells();
    nb->initDensity1();
    total_sum_overflow_binormal_ += nb->getSumOverflowBinormal();
    total_sum_overflow_ += nb->getSumOverflow();
    totalBaseWireLengthCoeff += nb->getBaseWireLengthCoef();
  }
  nbc_->registerIoHomotopyRegions(region_groups);

  average_overflow_binormal_ = total_sum_overflow_binormal_ / nbVec_.size();
  average_overflow_ = total_sum_overflow_ / nbVec_.size();

  if (IoPinBase* io = nbVec_[0]->getIoPins()) {
    for (size_t r = 0; r < nbVec_.size(); ++r) {
      nbVec_[r]->initIoHomotopyAlpha(npVars_.targetOverflow);
      nbc_->setRegionIoHomotopyAlpha(r, nbVec_[r]->getIoHomotopyAlpha());
    }
    io->placeGPins(IoPinBase::Iterate::kCur);
  }

  std::shared_ptr<utl::PrometheusRegistry> registry = log_->getRegistry();
  auto& hpwl_gauge_family
      = utl::BuildGauge()
            .Name("ord_hpwl")
            .Help("The half perimeter wire length of the block")
            .Register(*registry);
  auto& hpwl_gauge = hpwl_gauge_family.Add({});
  hpwl_gauge_ = &hpwl_gauge;

  baseWireLengthCoef_ = totalBaseWireLengthCoeff / nbVec_.size();
  updateWireLengthCoef(average_overflow_binormal_);

  nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);

  for (auto& nb : nbVec_) {
    // fill in curSLPSumGrads_
    npUpdateCurGradient(nb);

    // approximately fill in
    // prevSLPCoordi_ to calculate lc vars
    nb->updateInitialPrevSLPCoordi();

    // bin, FFT, wlen update with prevSLPCoordi.
    nb->updateDensityCenterPrevSLP();
    nb->updateDensityFieldBin();
  }

  nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);

  for (auto& nb : nbVec_) {
    // update prevSLPSumGrads_
    npUpdatePrevGradient(nb);
  }

  for (auto& nb : nbVec_) {
    auto stepL = nb->initDensity2(wireLengthCoefX_, wireLengthCoefY_);
    if ((std::isnan(stepL) || std::isinf(stepL))
        && recursionCntInitSLPCoef_
               < gpl::NesterovPlaceVars::maxRecursionInitSLPCoef) {
      npVars_.initialPrevCoordiUpdateCoef *= 10;
      debugPrint(log_,
                 GPL,
                 "npinit",
                 1,
                 "steplength = 0 detected. Rerunning Nesterov::init() "
                 "with initPrevSLPCoef {:g}",
                 npVars_.initialPrevCoordiUpdateCoef);
      recursionCntInitSLPCoef_++;
      init();
      break;
    }

    if (std::isnan(stepL) || std::isinf(stepL)) {
      log_->error(
          GPL,
          304,
          "RePlAce diverged at initial iteration with steplength being {}. "
          "Re-run with a smaller init_density_penalty value.",
          stepL);
    }
  }
}

// clear reset
void NesterovPlace::reset()
{
  log_ = nullptr;

  baseWireLengthCoef_ = 0;
  wireLengthCoefX_ = wireLengthCoefY_ = 0;
  num_region_diverged_ = 0;
  diverge_revert_count_ = 0;
  is_diverge_snapshot_saved_ = false;
  diverge_snapshot_wl_coef_x_ = 0;
  diverge_snapshot_wl_coef_y_ = 0;
  diverge_snapshot_hpwl_ = 0;
  diverge_snapshot_average_overflow_ = 0;
  diverge_snapshot_iter_ = 0;
  min_hpwl_ = std::numeric_limits<int64_t>::max();
  min_hpwl_overflow_ = 0;
  min_hpwl_iter_ = 0;
  is_min_hpwl_ = false;
  is_routability_need_ = true;
  routability_next_index_ = 0;
  routability_last_step_iter_ = -1;
  routability_wait_start_iter_ = -1;
  routability_convergence_held_ = 0;

  divergeMsg_ = "";
  divergeCode_ = 0;

  recursionCntWlCoef_ = 0;
  recursionCntInitSLPCoef_ = 0;
}

void NesterovPlace::updateIterGraphics(
    int iter,
    const std::string& reports_dir,
    const std::string& routability_driven_dir,
    int routability_step_count,
    int timing_driven_count,
    bool& final_routability_image_saved)
{
  if (!graphics_ || !graphics_->enabled() || !npVars_.debug) {
    return;
  }

  graphics_->addIter(iter, average_overflow_);

  // For JPEG Saving
  updateDb();

  // Calculate RUDY every stride iteration, depending on debug_rudy_start
  if (npVars_.routability_driven_mode && npVars_.debug
      && npVars_.debug_rudy_start > 0 && iter >= npVars_.debug_rudy_start
      && npVars_.debug_rudy_stride > 0
      && (iter - npVars_.debug_rudy_start) % npVars_.debug_rudy_stride == 0) {
    rb_->calculateRudyTiles();
    rb_->updateRudyAverage(/*verbose=*/false);
  }

  int debug_start_iter = npVars_.debug_start_iter;
  if (debug_start_iter == 0 || iter + 1 >= debug_start_iter) {
    bool update
        = (iter == 0 || (iter + 1) % npVars_.debug_update_iterations == 0);
    if (update) {
      bool pause
          = (iter == 0 || (iter + 1) % npVars_.debug_pause_iterations == 0);
      graphics_->cellPlot(pause);
    }
  }

  if (npVars_.debug_generate_images && iter % 10 == 0) {
    odb::Rect region;
    int width_px = 500;
    odb::Rect bbox = pbc_->db()->getChip()->getBlock()->getBBox()->getBox();
    int max_dim = std::max(bbox.dx(), bbox.dy());
    double dbu_per_pixel = static_cast<double>(max_dim) / 1000.0;
    int delay = 20;
    std::string label = fmt::format("Iter {} |R: {} |T: {}",
                                    iter,
                                    routability_step_count,
                                    timing_driven_count);
    std::string label_name = fmt::format("frame_label_{}", iter);

    graphics_->addFrameLabel(bbox, label, label_name);
    graphics_->gifAddFrame(
        placement_gif_key_, region, width_px, dbu_per_pixel, delay);
    graphics_->deleteLabel(label_name);
  }

  // Save image once routability finishes.
  if (npVars_.routability_driven_mode && !is_routability_need_
      && !final_routability_image_saved) {
    if (npVars_.debug_generate_images) {
      const std::string label = fmt::format("Iter {} |R: {} |T: {}",
                                            iter,
                                            routability_step_count,
                                            timing_driven_count);

      graphics_->saveLabeledImage(
          fmt::format("{}/1_routability_final_{:05d}.png",
                      routability_driven_dir,
                      iter),
          label);

      graphics_->saveLabeledImage(
          fmt::format("{}/1_density_routability_final_{:05d}.png",
                      routability_driven_dir,
                      iter),
          label,
          "Heat Maps/Placement Density");

      graphics_->saveLabeledImage(
          fmt::format("{}/1_rudy_routability_final_{:05d}.png",
                      routability_driven_dir,
                      iter),
          label,
          "Heat Maps/Estimated Congestion (RUDY)");

      graphics_->saveLabeledImage(
          fmt::format("{}/1_routability_final_{:05d}.png",
                      routability_driven_dir,
                      iter),
          fmt::format("Iter {} |R: {} |T: {} final route",
                      iter,
                      routability_step_count,
                      timing_driven_count));
    }
    final_routability_image_saved = true;
  }
}

void NesterovPlace::runTimingDriven(int iter,
                                    const std::string& timing_driven_dir,
                                    int routability_step_count,
                                    int& timing_driven_count,
                                    int64_t& td_accumulated_delta_area,
                                    int& virtual_cts_count)
{
  // timing driven feature
  // if virtual, do reweight on timing-critical nets,
  // otherwise keep all modifications by rsz.
  if (npVars_.timingDrivenMode
      && tb_->isTimingNetWeightOverflow(average_overflow_)) {
    // update db's instance location from current density coordinates
    updateDb();

    if (cb_ && cb_->executeVirtualCts()) {
      log_->info(GPL,
                 164,
                 "Virtual CTS iteration {}, overflow: {:.3f}.",
                 ++virtual_cts_count,
                 average_overflow_);
    }

    if (graphics_ && graphics_->enabled()) {
      graphics_->addTimingDrivenIter(iter);

      if (npVars_.debug_generate_images) {
        graphics_->saveLabeledImage(
            fmt::format("{}/timing_{:05d}_0.png", timing_driven_dir, iter),
            fmt::format("Iter {} |R: {} |T: {} before TD",
                        iter,
                        routability_step_count,
                        timing_driven_count));
      }
    }

    // Call resizer's estimateRC API to fill in PEX using placed locations,
    // Call sta's API to extract worst timing paths,
    // and update GNet's weights from worst timing paths.
    //
    // See timingBase.cpp in detail
    bool virtual_td_iter
        = (average_overflow_ > npVars_.keepResizeBelowOverflow);

    log_->info(GPL,
               100,
               "Timing-driven iteration {}/{}, virtual: {}.",
               ++npVars_.timingDrivenIterCounter,
               tb_->getTimingNetWeightOverflowSize(),
               virtual_td_iter);

    log_->info(GPL,
               101,
               "   Iter: {}, overflow: {:.3f}, keep resizer changes at: {}, "
               "HPWL: {}",
               iter + 1,
               average_overflow_,
               npVars_.keepResizeBelowOverflow,
               nbc_->getHpwl());

    if (!virtual_td_iter) {
      db_cbk_->addOwner(pbc_->db()->getChip()->getBlock());
    } else {
      db_cbk_->removeOwner();
    }

    auto block = pbc_->db()->getChip()->getBlock();
    int nb_gcells_before_td = 0;
    int nb_gcells_after_td = 0;
    int nbc_total_gcells_before_td = nbc_->getGCells().size();

    for (auto& nb : nbVec_) {
      for (const auto& cell : nb->getGCells()) {
        if (cell->isInstance()) {
          ++nb_gcells_before_td;
        }
      }
    }

    bool enable_repair_timing = npVars_.timingDrivenIterCounter
                                == tb_->getTimingNetWeightOverflowSize();

    // Refresh host GNet boxes before handing control to rsz/STA — the GPU
    // HPWL backend keeps them device-resident during the loop (no-op on the
    // CPU backend, whose computeHpwl maintains them eagerly).
    nbc_->mirrorNetBoxesToHost();

    nbc_->clearVirtualClockLeafNets();
    bool shouldTdProceed
        = tb_->executeTimingDriven(virtual_td_iter, enable_repair_timing);
    // fixPointers() may have moved the GPins the IO pins point at.
    getTopLevelNB()->refreshIoPins();
    // is_routability_need_ stays true until the routability schedule finishes.
    const bool retained_inflation = !virtual_td_iter
                                    && npVars_.routability_driven_mode
                                    && !is_routability_need_;
    if (retained_inflation) {
      // Inflate before initializing the new cells' optimizer/device state.
      rb_->inflateNewCells();
    }
    // Virtual iterations undo their netlist edits, so activity is unchanged.
    if (pwb_ && !virtual_td_iter) {
      pwb_->setPowerNetWeights();
    }
    // Device-side sync (no-op on the CPU path). Non-virtual iterations ran
    // repair_design, whose callbacks created/destroyed/resized instances —
    // the DeviceState topology must be rebuilt from the repaired host
    // storage (this also reloads net weights and pin offsets). Virtual
    // iterations only reweighted nets.
    if (virtual_td_iter) {
      nbc_->refreshDeviceNetWeights();
    } else {
      nbc_->rebuildDeviceState();
    }
    // TODO remove fillers for TD iterations
    // for (auto& nesterov : nbVec_) {
    //   nesterov->cutFillerCells(nbc_->getDeltaArea());
    // }

    getTopLevelNB()->setTrueReprintIterHeader();
    ++timing_driven_count;

    const int nbc_total_gcells_delta
        = nbc_->getNewGcellsCount() - nbc_->getDeletedGcellsCount();
    td_accumulated_delta_area += nbc_->getDeltaArea();
    for (auto& nb : nbVec_) {
      for (const auto& cell : nb->getGCells()) {
        if (cell->isInstance()) {
          ++nb_gcells_after_td;
        }
      }
    }
    const int nb_total_gcells_delta = nb_gcells_after_td - nb_gcells_before_td;
    if (nb_total_gcells_delta != nbc_total_gcells_delta) {
      log_->warn(GPL,
                 92,
                 "Mismatch in #cells between central object and all regions. "
                 "NesterovBaseCommon: {}, Summing all regions: {}",
                 nbc_total_gcells_delta,
                 nb_total_gcells_delta);
    }

    if (graphics_ && graphics_->enabled() && npVars_.debug_generate_images) {
      updateDb();
      graphics_->saveLabeledImage(
          fmt::format("{}/timing_{:05d}_1.png", timing_driven_dir, iter),
          fmt::format("Iter {} |R: {} |T: {} after TD",
                      iter,
                      routability_step_count,
                      timing_driven_count));
    }

    if (!virtual_td_iter) {
      for (auto& nesterov : nbVec_) {
        nesterov->updateGCellState();
        // updates order in routability:
        // 1. change areas
        // 2. set target density with delta area
        // 3. updateareas
        // 4. updateDensitySize

        const int64_t previous_area = nesterov->getNesterovInstsArea();
        if (retained_inflation) {
          // New inflation needs region-local live area, not a global repair
          // delta. Keep this accounting out of the ordinary placement path.
          nesterov->updateTimingDrivenDensity();
        } else {
          nesterov->setTargetDensity(
              static_cast<float>(nbc_->getDeltaArea()
                                 + nesterov->getNesterovInstsArea()
                                 + nesterov->getTotalFillerArea())
              / static_cast<float>(nesterov->getWhiteSpaceArea()));
          nesterov->setMovableArea(nesterov->getTargetDensity()
                                   * nesterov->getWhiteSpaceArea());
        }
        float rsz_delta_area_microns
            = block->dbuAreaToMicrons(nbc_->getDeltaArea());
        float rsz_delta_area_percentage
            = (nbc_->getDeltaArea()
               / static_cast<float>(retained_inflation
                                        ? previous_area
                                        : nesterov->getNesterovInstsArea()))
              * 100.0f;
        log_->info(
            GPL,
            107,
            "Timing-driven: repair_design delta area: {:.3f} um^2 ({:+.2f}%)",
            rsz_delta_area_microns,
            rsz_delta_area_percentage);

        float delta_gcells_percentage = 0.0f;
        if (nbc_total_gcells_before_td > 0) {
          delta_gcells_percentage
              = ((nbc_total_gcells_delta)
                 / static_cast<float>(nbc_total_gcells_before_td))
                * 100.0f;
        }
        log_->info(
            GPL,
            108,
            "Timing-driven: repair_design, gpl delta gcells: {} ({:+.2f}%)",
            (nbc_total_gcells_delta),
            delta_gcells_percentage);
        log_->info(
            GPL,
            109,
            "Timing-driven: repair_design, gcells created: {}, deleted: {}",
            nbc_->getNewGcellsCount(),
            nbc_->getDeletedGcellsCount());

        log_->info(GPL,
                   110,
                   "Timing-driven: new target density: {}",
                   nesterov->getTargetDensity());
        if (!retained_inflation) {
          nbc_->resetDeltaArea();
          nbc_->resetNewGcellsCount();
          nesterov->updateAreas();
          nesterov->updateDensitySize();
        }
        nesterov->checkConsistency();
        nesterov->resetMinSumOverflow();
        nesterov->setPrevHpwl(nbc_->getHpwl());
      }
      nbc_->resetDeltaArea();
      nbc_->resetNewGcellsCount();

      refreshCurGradients();

      // update snapshot after non-virtual TD
      int64_t hpwl = nbc_->getHpwl();
      if (average_overflow_ <= 0.25) {
        min_hpwl_ = hpwl;
        min_hpwl_overflow_ = average_overflow_;
        min_hpwl_iter_ = iter + 1;
        is_min_hpwl_ = true;
      } else {
        min_hpwl_ = std::numeric_limits<int64_t>::max();
        is_min_hpwl_ = false;
      }

      reset_nesterov_momentum_ = true;
    }

    // problem occured
    // escape timing driven later
    if (!shouldTdProceed) {
      npVars_.timingDrivenMode = false;
    }
  }
}

void NesterovPlace::runPowerDriven()
{
  if (!pwb_ || !pwb_->clockLeafNetsEnabled()) {
    return;
  }
  const int overflow = std::round(average_overflow_ * 100);
  const int reached = std::ranges::count_if(
      npVars_.powerDrivenClockLeafOverflows,
      [overflow](const int threshold) { return threshold > overflow; });
  const bool next = reached > npVars_.powerDrivenIterCounter;
  const bool dropped
      = npVars_.powerDrivenIterCounter > 0 && !nbc_->hasVirtualClockLeafNets();
  if (!next && !dropped) {
    return;
  }
  if (next) {
    npVars_.powerDrivenIterCounter = reached;
    log_->info(GPL,
               435,
               "Power-driven iteration {}/{}, overflow: {:.3f}.",
               npVars_.powerDrivenIterCounter,
               npVars_.powerDrivenClockLeafOverflows.size(),
               average_overflow_);
  }
  updateDb();
  pwb_->updateClockLeafNets();
  // The leaf nets change the objective, as timing-driven iterations do.
  refreshCurGradients();
}

// Evaluate every gradient at curSLP on the repaired
// netlist, in the same order as init().
void NesterovPlace::refreshCurGradients()
{
  for (auto& nb : nbVec_) {
    nb->updateDensityCenterCurSLP();
    nb->updateDensityFieldBin();
  }

  nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);

  for (auto& nb : nbVec_) {
    npUpdateCurGradient(nb);
  }
}

void NesterovPlace::enableIncrementalDensityPenaltyGuard()
{
  incremental_penalty_guard_requested_ = true;
}

void NesterovPlace::clearDivergence()
{
  num_region_diverged_ = 0;
  divergeMsg_ = "";
  divergeCode_ = 0;
  for (auto& nb : nbVec_) {
    nb->clearDivergence();
  }
}

void NesterovPlace::applyDensityPenaltyFactor(float factor)
{
  for (auto& nb : nbVec_) {
    nb->updateDensityPenaltyFromRatio(factor);
  }
}

void NesterovPlace::guardIncrementalDensityPenalty(float& current_factor,
                                                   float& best_overflow,
                                                   int& retries)
{
  // React on the very first regression (a guard-parameter sweep found no
  // patience delay to be best) by escalating the density penalty in place.
  constexpr float kOverflowTolerance = 0.005f;
  constexpr float kGrowthRatio = 2.0f;
  constexpr int kMaxRetries = 10;

  if (average_overflow_ < best_overflow - kOverflowTolerance) {
    best_overflow = average_overflow_;
    return;
  }

  if (average_overflow_ <= best_overflow + kOverflowTolerance) {
    return;
  }

  if (retries >= kMaxRetries) {
    return;
  }

  ++retries;
  current_factor *= kGrowthRatio;
  applyDensityPenaltyFactor(current_factor);
  log_->info(GPL,
             193,
             "Incremental density-penalty guard: overflow regressed past "
             "{:.3f}; escalating the penalty factor to {:g} in place "
             "(retry {}).",
             best_overflow,
             current_factor,
             retries);
}

void NesterovPlace::revertToDivergeSnapshot()
{
  log_->warn(GPL,
             999,
             "Revert to iter: {:4d} overflow: {:.3f} HPWL: {}",
             diverge_snapshot_iter_,
             diverge_snapshot_average_overflow_,
             diverge_snapshot_hpwl_);
  wireLengthCoefX_ = diverge_snapshot_wl_coef_x_;
  wireLengthCoefY_ = diverge_snapshot_wl_coef_y_;
  nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);
  for (auto& nb : nbVec_) {
    nb->revertToSnapshot();
    nb->resetMinSumOverflow();
  }
  overflow_update_is_stale_ = true;
}

NesterovPlace::DivergeAction NesterovPlace::isDiverged(float& curA)
{
  // diverge detection on
  // large max_phi_cof value + large design
  //
  // 1) happen overflow < 20%
  // 2) Hpwl is growing

  num_region_diverged_ = 0;
  for (auto& nb : nbVec_) {
    num_region_diverged_ += nb->checkDivergence();
  }

  if (num_region_diverged_ == 0 && is_min_hpwl_
      && !npVars_.disableRevertIfDiverge) {
    diverge_snapshot_wl_coef_x_ = wireLengthCoefX_;
    diverge_snapshot_wl_coef_y_ = wireLengthCoefY_;
    diverge_snapshot_hpwl_ = min_hpwl_;
    diverge_snapshot_average_overflow_ = min_hpwl_overflow_;
    diverge_snapshot_iter_ = min_hpwl_iter_;
    for (auto& nb : nbVec_) {
      nb->saveSnapshot();
    }
    is_diverge_snapshot_saved_ = true;
  }

  if (num_region_diverged_ == 0) {
    return DivergeAction::kNone;
  }

  log_->report("Divergence occured in {} regions.", num_region_diverged_);

  if (!npVars_.disableRevertIfDiverge && is_diverge_snapshot_saved_
      && diverge_revert_count_ < kMaxDivergeReverts) {
    // Go back to the min hpwl placement stored since overflow below 0.25 and
    // descend from there again.
    ++diverge_revert_count_;
    log_->warn(GPL,
               998,
               "Divergence detected, reverting to snapshot with min hpwl "
               "and resuming ({} of {} reverts allowed).",
               diverge_revert_count_,
               kMaxDivergeReverts);
    revertToDivergeSnapshot();
    // Reset momentum due to divergence.
    curA = 1.0;
    // Resuming from the same snapshot replays the same descent, so another
    // revert is only allowed once a new min hpwl snapshot has been saved.
    is_diverge_snapshot_saved_ = false;

    num_region_diverged_ = 0;
    return DivergeAction::kResume;
  }

  // A previous revert means the Diverge slot still holds a min hpwl
  // placement, even when resuming from it again is not allowed.
  if (!npVars_.disableRevertIfDiverge && diverge_revert_count_ > 0) {
    log_->warn(GPL,
               997,
               "Divergence detected again, reverting to snapshot with min "
               "hpwl and stopping.");
    revertToDivergeSnapshot();
    num_region_diverged_ = 0;
    return DivergeAction::kStop;
  }

  divergeMsg_
      = "RePlAce divergence detected: "
        "Current overflow is low and increasing relative to minimum,"
        "and the HPWL has significantly worsened. "
        "Consider re-running with a smaller max_phi_cof value.";
  divergeCode_ = 307;
  return DivergeAction::kStop;
}

bool NesterovPlace::runRoutability(const int iter, float& curA)
{
  if (!npVars_.routability_driven_mode || !is_routability_need_) {
    return false;
  }
  const std::vector<float>& thresholds = npVars_.routabilityInflationOverflows;
  if (average_overflow_ > thresholds[routability_next_index_]) {
    return false;
  }
  if (routability_last_step_iter_ >= 0
      && iter - routability_last_step_iter_ < kRoutabilityCooldown) {
    if (routability_wait_start_iter_ < 0) {
      routability_wait_start_iter_ = iter;
    }
    return false;
  }

  // GRT and RUDY read the IO pins from the db
  getTopLevelNB()->updateDbIoPins();
  const int64_t added = rb_->inflateInDescent(
      npVars_.routabilityMaxInflationStep, average_overflow_);
  if (graphics_ && graphics_->enabled()) {
    graphics_->addRoutabilityIter(iter);
  }
  const int waited = routability_wait_start_iter_ >= 0
                         ? iter - routability_wait_start_iter_
                         : 0;
  routability_wait_start_iter_ = -1;
  if (added > 0) {
    routability_last_step_iter_ = iter;
    ++routability_next_index_;
  } else {
    // No inflation was needed at this overflow; advance past all thresholds
    // already crossed so we do not re-measure congestion before a lower
    // threshold.
    while (routability_next_index_ < thresholds.size()
           && thresholds[routability_next_index_] >= average_overflow_) {
      ++routability_next_index_;
    }
  }
  if (routability_next_index_ >= thresholds.size()
      || rb_->isInflationExhausted()) {
    // From here on timing-driven repair keeps (and inflates) its new cells.
    is_routability_need_ = false;
    log_->info(GPL, 43, "Routability finished.");
  }
  if (added <= 0) {
    return false;
  }

  // Continue from the current positions with the new sizes: re-evaluate the
  // gradients, restart momentum and the divergence baselines, and start the
  // search for a min hpwl snapshot over on the inflated design. Easing the
  // density penalty per region by the area actually added lets the placement
  // re-spread around the inflated cells without collapsing regions that
  // barely grew.
  getTopLevelNB()->setTrueReprintIterHeader();
  const std::vector<int64_t> region_deltas = rb_->inflatedAreaDelta();
  const std::vector<int64_t>& region_orig = rb_->originalRegionMovableArea();
  double top_factor = 1.0;
  double top_exponent = 0.0;
  for (size_t i = 0; i < nbVec_.size(); ++i) {
    const double exponent
        = routabilityEasingExponent(region_deltas[i], region_orig[i]);
    if (exponent >= 0.0) {
      const float factor
          = std::pow(kRoutabilityPenaltyFactor, static_cast<float>(exponent));
      nbVec_[i]->scaleDensityPenalty(factor);
      if (i == 0) {
        top_factor = factor;
        top_exponent = exponent;
      }
    }
    nbVec_[i]->resetMinSumOverflow();
  }
  log_->report(
      "Routability step: density penalty x{:.3f} (exponent {:.3f}), waited {} "
      "iterations on the cooldown.",
      top_factor,
      top_exponent,
      waited);
  refreshCurGradients();
  curA = 1.0;
  min_hpwl_ = std::numeric_limits<int64_t>::max();
  // The old divergence snapshot predates the inflation; never revert to it.
  is_diverge_snapshot_saved_ = false;
  diverge_revert_count_ = 0;
  is_min_hpwl_ = false;
  overflow_update_is_stale_ = true;
  return true;
}

double NesterovPlace::routabilityEasingExponent(const int64_t region_added,
                                                const int64_t region_orig)
{
  if (region_added <= 0 || region_orig <= 0) {
    return -1.0;
  }
  // Concave in the added area, with a floor, so a step that adds well under
  // its ration still eases the penalty enough to re-spread the cells.
  return std::clamp(
      std::sqrt(static_cast<double>(region_added)
                / (static_cast<double>(kRoutabilityEaseRef) * region_orig)),
      static_cast<double>(kRoutabilityEaseFloor),
      1.0);
}

bool NesterovPlace::isRoutabilityStepPending(const int iter) const
{
  if (!npVars_.routability_driven_mode || !is_routability_need_
      || routability_convergence_held_ >= kMaxRoutabilityConvergenceHold
      || routability_last_step_iter_ < 0) {
    return false;
  }
  const std::vector<float>& thresholds = npVars_.routabilityInflationOverflows;
  const float threshold
      = thresholds[std::min(routability_next_index_, thresholds.size() - 1)];
  return average_overflow_ <= threshold
         && iter - routability_last_step_iter_ < kRoutabilityCooldown;
}

bool NesterovPlace::isConverged(int gpl_iter_count)
{
  // check each for converge and if all are converged then stop
  IoPinBase* io = nbVec_.empty() ? nullptr : nbVec_[0]->getIoPins();
  int num_region_converge = 0;
  for (auto& nb : nbVec_) {
    num_region_converge += nb->checkConvergence(gpl_iter_count, rb_.get(), io);
  }

  if (num_region_converge == nbVec_.size()) {
    if (graphics_ && graphics_->enabled() && npVars_.debug_generate_images) {
      graphics_->gifEnd(placement_gif_key_);
      placement_gif_key_ = -1;
    }
    return true;
  }
  return false;
}

NesterovBase* NesterovPlace::getTopLevelNB() const
{
  if (nbVec_.empty()) {
    log_->error(GPL, 116, "Top-level NesterovBase is not initialized.");
  }
  return nbVec_[0].get();
}

std::string NesterovPlace::getReportsDir() const
{
  if (npVars_.debug_images_path == "REPORTS_DIR") {
    const char* reports_dir_env = std::getenv("REPORTS_DIR");
    return reports_dir_env ? reports_dir_env : "reports";
  }
  return npVars_.debug_images_path;
}

void NesterovPlace::cleanReportsDirs(
    const std::string& timing_driven_dir,
    const std::string& routability_driven_dir) const
{
  namespace fs = std::filesystem;
  auto clean_directory
      = [](const fs::path& dir, const std::string& exclude = "") {
          if (!fs::exists(dir)) {
            fs::create_directories(dir);
            return;
          }
          for (const auto& entry : fs::directory_iterator(dir)) {
            if (exclude.empty() || entry.path().filename() != exclude) {
              fs::remove_all(entry.path());
            }
          }
        };

  if (graphics_ && graphics_->enabled() && npVars_.debug_generate_images) {
    clean_directory(timing_driven_dir);
    clean_directory(routability_driven_dir);
  }
}

void NesterovPlace::doBackTracking(const float coeff)
{
  // Back-Tracking loop
  int numBackTrak = 0;
  for (numBackTrak = 0; numBackTrak < NesterovPlaceVars::maxBackTrack;
       numBackTrak++) {
    // fill in nextCoordinates with given stepLength_
    for (auto& nb : nbVec_) {
      nb->nesterovUpdateCoordinates(coeff);
    }

    nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);

    num_region_diverged_ = 0;
    for (auto& nb : nbVec_) {
      npUpdateNextGradient(nb);
      num_region_diverged_ += nb->isDiverged();
    }

    // NaN or inf is detected in WireLength/Density Coef
    if (num_region_diverged_ > 0) {
      divergeMsg_ = "RePlAce diverged at wire/density gradient Sum.";
      divergeCode_ = 306;
      break;
    }

    int stepLengthLimitOK = 0;
    num_region_diverged_ = 0;
    for (auto& nb : nbVec_) {
      stepLengthLimitOK += nb->nesterovUpdateStepLength();
      num_region_diverged_ += nb->isDiverged();
    }

    if (num_region_diverged_ > 0) {
      divergeMsg_
          = "RePlAce diverged during gradient descent calculation, resulting "
            "in an invalid step length (Inf or NaN). This is often caused by "
            "numerical instability or high placement density. Consider "
            "reducing placement density to potentially resolve the issue.";
      divergeCode_ = 305;
      break;
    }

    if (stepLengthLimitOK != nbVec_.size()) {
      break;
    }
  }

  debugPrint(log_, GPL, "np", 1, "NumBackTrak: {}", numBackTrak + 1);
  if (NesterovPlaceVars::maxBackTrack == numBackTrak) {
    debugPrint(log_,
               GPL,
               "np",
               1,
               "Backtracking limit reached so a small step will be taken");
  }
}

void NesterovPlace::reportResults(int nesterov_iter,
                                  int64_t original_area,
                                  int64_t td_accumulated_delta_area)
{
  auto block = pbc_->db()->getChip()->getBlock();
  const auto percent_of_original = [original_area](const int64_t area) {
    return original_area == 0 ? 0.0 : 100.0 * area / original_area;
  };

  if (graphics_ && graphics_->enabled()) {
    // Final plot point
    graphics_->addIter(nesterov_iter, average_overflow_);

    if (npVars_.debug_generate_images) {
      updateDb();
      std::string label
          = fmt::format("Final Iter {} |R: ? |T: ?", nesterov_iter);

      graphics_->saveLabeledImage(
          fmt::format(
              "{}/final_nesterov_{:05d}.png", getReportsDir(), nesterov_iter),
          label);
    }
  }

  if (nesterov_iter >= npVars_.maxNesterovIter) {
    log_->warn(GPL,
               1010,
               "GPL reached the maximum number of iterations for nesterov {}. "
               "Placement may have failed to converge.",
               npVars_.maxNesterovIter);
  }

  if (npVars_.routability_driven_mode || npVars_.timingDrivenMode) {
    log_->info(GPL,
               1011,
               "Original area (um^2): {:.2f}",
               block->dbuAreaToMicrons(original_area));
    log_->metric("gpl__area__original", block->dbuAreaToMicrons(original_area));
  }

  if (npVars_.routability_driven_mode) {
    const int64_t routability_inflation_area = rb_->getTotalInflation();
    const float routability_diff
        = percent_of_original(routability_inflation_area);
    log_->info(GPL,
               1012,
               "Total routability artificial inflation: {:.2f} ({:+.2f}%)",
               block->dbuAreaToMicrons(routability_inflation_area),
               routability_diff);
    log_->metric("gpl__area__routability_inflation",
                 block->dbuAreaToMicrons(routability_inflation_area));
    log_->metric("gpl__area__routability_inflation__percent", routability_diff);
  }

  if (npVars_.timingDrivenMode) {
    const float td_diff = percent_of_original(td_accumulated_delta_area);
    log_->info(GPL,
               1013,
               "Total timing-driven delta area: {:.2f} ({:+.2f}%)",
               block->dbuAreaToMicrons(td_accumulated_delta_area),
               td_diff);
    log_->metric("gpl__area__timing_delta",
                 block->dbuAreaToMicrons(td_accumulated_delta_area));
    log_->metric("gpl__area__timing_delta__percent", td_diff);
  }

  int64_t new_area = 0;
  for (auto& nb : nbVec_) {
    new_area += nb->getNesterovInstsArea();
  }
  const float placement_diff = percent_of_original(new_area - original_area);
  log_->info(GPL,
             1014,
             "Final placement area: {:.2f} ({:+.2f}%)",
             block->dbuAreaToMicrons(new_area),
             placement_diff);
  log_->metric("gpl__area__final", block->dbuAreaToMicrons(new_area));
  log_->metric("gpl__area__final__percent", placement_diff);
}

PlaceResult NesterovPlace::doNesterovPlace(int start_iter)
{
  trace_.clear();
  if (npVars_.maxNesterovIter > start_iter) {
    trace_.reserve(npVars_.maxNesterovIter - start_iter);
  }
  // The overflow of the placement this call starts from, which may be a
  // snapshot an earlier call reverted to. Only the penalty guard uses it.
  const float start_overflow
      = incremental_penalty_guard_requested_ ? getFinalOverflow() : 0;
  // Until this call's first update, average_overflow_ is from
  // init() or an earlier call, if it was set at all.
  overflow_update_is_stale_ = true;
  last_overflow_iter_ = start_iter;

  // if replace diverged in init() function, Nesterov must be skipped.
  if (num_region_diverged_ > 0) {
    if (allow_divergence_recovery_) {
      log_->warn(GPL, divergeCode_, divergeMsg_);
      PlaceResult result;
      result.final_iteration = start_iter;
      result.overflow = getFinalOverflow();
      result.stop = PlaceStop::kDiverged;
      return result;
    }
    log_->error(GPL, divergeCode_, divergeMsg_);
  }

  // Placement converges at the target overflow, before any lower threshold.
  if (npVars_.routability_driven_mode && start_iter == 0) {
    const auto& thresholds = npVars_.routabilityInflationOverflows;
    const auto unreachable
        = std::ranges::count_if(thresholds, [this](const float threshold) {
            return threshold < npVars_.targetOverflow;
          });
    if (unreachable > 0) {
      log_->warn(GPL,
                 437,
                 "{} of {} routability thresholds are below the target "
                 "overflow {:.3f} and will not run.",
                 unreachable,
                 thresholds.size(),
                 npVars_.targetOverflow);
    }
  }

  // divergence snapshot info
  is_diverge_snapshot_saved_ = false;
  diverge_snapshot_wl_coef_x_ = 0;
  diverge_snapshot_wl_coef_y_ = 0;
  diverge_snapshot_hpwl_ = 0;
  diverge_snapshot_average_overflow_ = 0;
  diverge_snapshot_iter_ = 0;
  diverge_revert_count_ = 0;
  min_hpwl_ = std::numeric_limits<int64_t>::max();
  min_hpwl_overflow_ = 0;
  min_hpwl_iter_ = 0;
  is_min_hpwl_ = false;

  // backTracking variable.
  float curA = 1.0;

  // density penalty guard info
  bool penalty_guard_active = incremental_penalty_guard_requested_
                              && !npVars_.routability_driven_mode;
  incremental_penalty_guard_requested_ = false;
  float penalty_guard_factor = 1;
  float penalty_guard_best_overflow = start_overflow;
  int penalty_guard_retries = 0;

  if (penalty_guard_active) {
    applyDensityPenaltyFactor(penalty_guard_factor);
    log_->info(GPL,
               191,
               "Incremental density-penalty guard enabled: penalty factor "
               "{:g}, starting overflow {:.3f}.",
               penalty_guard_factor,
               penalty_guard_best_overflow);
  }

  int timing_driven_count = 0;
  int virtual_cts_count = 0;
  bool final_routability_image_saved = false;
  int64_t original_area = 0;
  int64_t td_accumulated_delta_area = 0;

  if (graphics_ && graphics_->enabled() && npVars_.debug
      && npVars_.debug_start_iter == start_iter) {
    graphics_->cellPlot(true);
  }

  for (auto& nb : nbVec_) {
    nb->setMaxPhiCoefChanged(false);
    nb->resetMinSumOverflow();
    nb->resetConverged();
    original_area += nb->getNesterovInstsArea();
  }

  const std::string reports_dir = getReportsDir();
  const std::string timing_driven_dir = reports_dir + "/gpl_timing_driven";
  const std::string routability_driven_dir
      = reports_dir + "/gpl_routability_driven";

  cleanReportsDirs(timing_driven_dir, routability_driven_dir);
  if (graphics_ && graphics_->enabled() && npVars_.debug
      && npVars_.debug_generate_images) {
    if (placement_gif_key_ != -1) {
      graphics_->gifEnd(placement_gif_key_);
    }
    const std::string gif_name
        = (start_iter == 0) ? "placement.gif" : "placement_stage2.gif";
    placement_gif_key_
        = graphics_->gifStart(fmt::format("{}/{}", reports_dir, gif_name));
  }
  if (graphics_ && graphics_->enabled() && npVars_.debug_generate_images) {
    updateDb();
    std::string label = fmt::format("init_nesterov");

    graphics_->saveLabeledImage(
        fmt::format("{}/init_nesterov.png", getReportsDir()), label);
  }

  // Core Nesterov Loop
  PlaceStop stop = PlaceStop::kIterationLimit;
  int nesterov_iter = start_iter;
  for (; nesterov_iter < npVars_.maxNesterovIter; nesterov_iter++) {
    if (reset_nesterov_momentum_) {
      curA = 1.0;
      reset_nesterov_momentum_ = false;
      log_->info(GPL, 111, "Timing-driven: restarting Nesterov momentum.");
    }

    const float prevA = curA;

    // here, prevA is a_(k), curA is a_(k+1)
    // See, the ePlace-MS paper's Algorithm 1
    curA = (1.0 + sqrt(4.0 * prevA * prevA + 1.0)) * 0.5;

    // coeff is (a_k - 1) / ( a_(k+1) ) in paper.
    const float coeff = (prevA - 1.0) / curA;

    doBackTracking(coeff);

    // Adjust Phi dynamically for larger designs
    for (auto& nb : nbVec_) {
      nb->nesterovAdjustPhi();
    }

    if (num_region_diverged_ > 0) {
      stop = PlaceStop::kDiverged;
      break;
    }

    updateNextIter(nesterov_iter);

    if (penalty_guard_active) {
      guardIncrementalDensityPenalty(penalty_guard_factor,
                                     penalty_guard_best_overflow,
                                     penalty_guard_retries);
    }

    updateIterGraphics(nesterov_iter,
                       reports_dir,
                       routability_driven_dir,
                       rb_->getStepCount(),
                       timing_driven_count,
                       final_routability_image_saved);

    runTimingDriven(nesterov_iter,
                    timing_driven_dir,
                    rb_->getStepCount(),
                    timing_driven_count,
                    td_accumulated_delta_area,
                    virtual_cts_count);

    runPowerDriven();

    const DivergeAction diverge_action = isDiverged(curA);
    if (diverge_action == DivergeAction::kStop) {
      // A stop that left no region diverged reverted to the snapshot first.
      stop = num_region_diverged_ > 0 ? PlaceStop::kDiverged
                                      : PlaceStop::kRevertedAfterDivergence;
      break;
    }
    if (diverge_action == DivergeAction::kResume) {
      // Skip due to snapshot revert.
      continue;
    }

    if (runRoutability(nesterov_iter, curA)) {
      // The overflow on record predates the inflation.
      continue;
    }
    // A step waiting on its cooldown must not be lost to convergence, which
    // needs every region, so their average, at the target overflow.
    if (average_overflow_ <= npVars_.targetOverflow
        && isRoutabilityStepPending(nesterov_iter)) {
      ++routability_convergence_held_;
      continue;
    }

    if (isConverged(nesterov_iter)) {
      stop = PlaceStop::kConverged;
      break;
    }
  }

  // Unlike a divergence, running out of iterations says nothing about the
  // final placement, so only take the min hpwl snapshot when its overflow is
  // no worse as well.
  if (nesterov_iter >= npVars_.maxNesterovIter
      && !npVars_.disableRevertIfDiverge
      && (is_diverge_snapshot_saved_ || diverge_revert_count_ > 0)
      && diverge_snapshot_average_overflow_ <= average_overflow_
      && diverge_snapshot_hpwl_ < nbc_->getHpwl()) {
    log_->warn(GPL,
               121,
               "Reached the maximum number of iterations, reverting to "
               "snapshot with min hpwl.");
    revertToDivergeSnapshot();
  }

  // Remove virtual clock tree insertions before final timing analysis.
  if (cb_) {
    cb_->removeVirtualCts();
  }
  nbc_->clearVirtualClockLeafNets();
  nbc_->resetIoHomotopyAlphas();

  // The GPU HPWL backend keeps per-net boxes device-resident during the
  // loop (no host reader exists there — see hpwlBackend.h). Materialize
  // them once now so any post-placement host consumer sees the final
  // boxes. No-op on the CPU backend.
  nbc_->mirrorNetBoxesToHost();

  reportResults(nesterov_iter, original_area, td_accumulated_delta_area);

  // In all case, including divergence, the db should be updated.
  updateDb();

  if (num_region_diverged_ > 0) {
    if (allow_divergence_recovery_) {
      log_->warn(GPL, divergeCode_, divergeMsg_);
    } else {
      log_->error(GPL, divergeCode_, divergeMsg_);
    }
  }

  if (graphics_ && graphics_->enabled() && npVars_.debug) {
    graphics_->status("End placement");
    graphics_->cellPlot(true);

    if (npVars_.debug_generate_images) {
      const std::string label = fmt::format("Iter {} |R: {} |T: {}",
                                            nesterov_iter,
                                            rb_->getStepCount(),
                                            timing_driven_count);

      graphics_->saveLabeledImage(fmt::format("{}/2_final_placement_{:05d}.png",
                                              routability_driven_dir,
                                              nesterov_iter),
                                  label);
    }
  }

  if (db_cbk_ != nullptr) {
    db_cbk_->removeOwner();
  }

  PlaceResult result;
  result.final_iteration = nesterov_iter;
  result.overflow = getFinalOverflow();
  result.stop = stop;
  result.trace = std::move(trace_);
  trace_.clear();
  return result;
}

void NesterovPlace::updateWireLengthCoef(float overflow)
{
  if (overflow > 1.0) {
    wireLengthCoefX_ = wireLengthCoefY_ = 0.1;
  } else if (overflow < 0.1) {
    wireLengthCoefX_ = wireLengthCoefY_ = 10.0;
  } else {
    wireLengthCoefX_ = wireLengthCoefY_
        = 1.0 / pow(10.0, (overflow - 0.1) * 20 / 9.0 - 1.0);
  }

  wireLengthCoefX_ *= baseWireLengthCoef_;
  wireLengthCoefY_ *= baseWireLengthCoef_;
  debugPrint(log_, GPL, "np", 1, "NewWireLengthCoef: {:g}", wireLengthCoefX_);
}

void NesterovPlace::updateNextIter(int iter)
{
  total_sum_overflow_binormal_ = 0;
  total_sum_overflow_ = 0;

  // The penalty before this update is the one the iteration table reports.
  const float density_penalty = nbVec_[0]->getDensityPenalty();
  bool any_unconverged = false;
  for (auto& nb : nbVec_) {
    nb->rotateIter(iter);
    if (!nb->isConverged()) {
      any_unconverged = true;
    }
    total_sum_overflow_binormal_ += nb->getSumOverflowBinormal();
    total_sum_overflow_ += nb->getSumOverflow();
  }

  average_overflow_binormal_ = total_sum_overflow_binormal_ / nbVec_.size();
  average_overflow_ = total_sum_overflow_ / nbVec_.size();

  if (any_unconverged) {
    if (IoPinBase* io = nbVec_[0]->getIoPins()) {
      // Update IO pins once per accepted cell step rather than inside
      // backtracking, so Lipschitz step-length estimation sees fixed IO pins
      // and rejected backtrack trials never pollute IO pin positions.
      bool alpha_changed = false;
      for (size_t r = 0; r < nbVec_.size(); ++r) {
        if (!nbVec_[r]->isConverged()) {
          nbVec_[r]->updateIoHomotopyAlpha(npVars_.targetOverflow);
          if (nbc_->setRegionIoHomotopyAlpha(
                  r, nbVec_[r]->getIoHomotopyAlpha(), /*invalidate=*/false)) {
            alpha_changed = true;
          }
        }
      }
      io->computeNext();
      io->commitNext(iter);
      std::vector<const GNet*> moved_nets;
      io->placeGPins(IoPinBase::Iterate::kCur, &moved_nets);
      const std::vector<const GNet*>& dirty_nets
          = alpha_changed ? nbc_->getIoHomotopyNets() : moved_nets;
      // Incrementally refresh WA/sum gradients only for changed IO nets and
      // their incident cells (reusing the already-rotated curSLPDensityGrads_)
      // BEFORE densityPenalty_ *= phiCoef.
      if (!dirty_nets.empty()) {
        if (nbc_->updateIoNetPinGradientsWA(
                wireLengthCoefX_, wireLengthCoefY_, dirty_nets)) {
          for (auto& nb : nbVec_) {
            if (!nb->isConverged()) {
              nb->refreshIoCellCurGradients(dirty_nets);
            }
          }
        } else {
          nbc_->updateWireLengthForceWA(wireLengthCoefX_, wireLengthCoefY_);
          for (auto& nb : nbVec_) {
            if (!nb->isConverged()) {
              nb->nbUpdateCurGradient(wireLengthCoefX_, wireLengthCoefY_);
            }
          }
        }
      }
    }
  }

  // Each region measures HPWL in its update.  Converged regions skip the
  // update and move nothing, so the last region that does update measures
  // the HPWL of the whole placement after this iteration.
  std::optional<int64_t> updated_hpwl;
  for (auto& nb : nbVec_) {
    const bool updates = !nb->isConverged();
    nb->finishNextIter(iter);
    if (updates) {
      updated_hpwl = nb->getIterHpwl();
    }
  }

  // For coefficient, using average regions' overflow
  updateWireLengthCoef(average_overflow_binormal_);

  overflow_update_is_stale_ = false;
  last_overflow_iter_ = iter;

  const int64_t hpwl = updated_hpwl ? *updated_hpwl : nbc_->getHpwl();
  trace_.push_back({.iteration = iter,
                    .overflow = average_overflow_,
                    .hpwl = hpwl,
                    .density_penalty = density_penalty});

  // Update divergence snapshot
  if (!npVars_.disableRevertIfDiverge) {
    hpwl_gauge_->Set(hpwl);
    if (hpwl < min_hpwl_ && average_overflow_ <= 0.25) {
      min_hpwl_ = hpwl;
      min_hpwl_overflow_ = average_overflow_;
      min_hpwl_iter_ = iter + 1;
      is_min_hpwl_ = true;
    } else {
      is_min_hpwl_ = false;
    }
  }
}

float NesterovPlace::getFinalOverflow() const
{
  if (!overflow_update_is_stale_) {
    return average_overflow_;
  }
  // The bins hold the placement as it is now, including any regions a
  // revert left alone because they had converged.
  float sum = 0;
  for (const auto& nb : nbVec_) {
    sum += nb->getCurrentSumOverflow(last_overflow_iter_);
  }
  return sum / nbVec_.size();
}

void NesterovPlace::updateDb()
{
  // The GPU device-resident density pipeline leaves host GCell coords
  // stale during the hot loop; refresh them before writing to the DB.
  for (auto& nb : nbVec_) {
    nb->pullCoordsFromDevice();
  }
  nbc_->updateDbGCells();
  for (auto& nb : nbVec_) {
    nb->updateDbIoPins();
  }
}

// divergence detection on
// Wirelength / density gradient calculation
void NesterovPlace::checkInvalidValues(float wireLengthGradSum,
                                       float densityGradSum)
{
  if (std::isnan(wireLengthGradSum) || std::isnan(densityGradSum)
      || std::isinf(wireLengthGradSum) || std::isinf(densityGradSum)) {
    divergeMsg_
        = "RePlAce diverged at wire/density gradient Sum. An internal value is "
          "NaN or Inf.";
    divergeCode_ = 306;
    num_region_diverged_ = 1;
    return;
  }
}

nesterovDbCbk::nesterovDbCbk(NesterovPlace* nesterov_place)
    : nesterov_place_(nesterov_place)
{
}

void NesterovPlace::createCbkGCell(odb::dbInst* db_inst)
{
  auto gcell_index = nbc_->createCbkGCell(db_inst);

  odb::dbRegion* region = db_inst->getRegion();
  if (!region) {
    getTopLevelNB()->createCbkGCell(db_inst, gcell_index);
    return;
  }

  for (auto group : region->getGroups()) {
    bool found_nb = false;
    for (auto& nb : nbVec_) {
      if (group == nb->getGroup()) {
        nb->createCbkGCell(db_inst, gcell_index);
        found_nb = true;
      }
    }
    if (!found_nb) {
      log_->warn(
          GPL,
          85,
          "Unable to find NesterovBase for group ({}) to insert instance ({}).",
          group->getName(),
          db_inst->getName());
    }
  }
}

void NesterovPlace::destroyCbkGCell(odb::dbInst* db_inst)
{
  if (db_inst == nullptr) {
    log_->warn(GPL, 328, "Trying to destroy odb::dbInst* nullptr");
    return;
  }
  if (graphics_) {
    graphics_->instDestroyed(db_inst);
  }

  bool destroyed = false;
  for (auto& nesterov : nbVec_) {
    std::optional<std::pair<odb::dbInst*, size_t>> replaced
        = nesterov->destroyCbkGCell(db_inst);
    if (!replaced) {
      continue;
    }
    destroyed = true;
    if (replaced->first) {
      bool updated = false;
      for (auto& nesterov : nbVec_) {
        updated |= nesterov->updateHandle(replaced->first, replaced->second);
      }
      if (!updated) {
        log_->error(GPL,
                    329,
                    "NesterovPlace destroyCbkGCell failed to update db_inst {}",
                    replaced->first->getName());
      }
    }
  }
  if (!destroyed) {
    debugPrint(log_,
               GPL,
               "callbacks",
               1,
               "warn db_inst ({}) not destroyed inside GPL",
               db_inst->getName());
  }
}

void NesterovPlace::createGNet(odb::dbNet* db_net)
{
  odb::dbSigType netType = db_net->getSigType();
  if (!isValidSigType(netType)) {
    return;
  }
  nbc_->createCbkGNet(db_net, pbc_->isSkipIoMode());
}

void NesterovPlace::destroyCbkGNet(odb::dbNet* db_net)
{
  nbc_->destroyCbkGNet(db_net);
}

void NesterovPlace::createCbkITerm(odb::dbITerm* iterm)
{
  if (!isValidSigType(iterm->getSigType())) {
    return;
  }
  nbc_->createCbkITerm(iterm);
}

void NesterovPlace::destroyCbkITerm(odb::dbITerm* iterm)
{
  if (!isValidSigType(iterm->getSigType())) {
    return;
  }
  nbc_->destroyCbkITerm(iterm);
}

void NesterovPlace::resizeGCell(odb::dbInst* db_inst)
{
  nbc_->resizeGCell(db_inst);
}

void NesterovPlace::moveGCell(odb::dbInst* db_inst)
{
  nbc_->moveGCell(db_inst);
}

void nesterovDbCbk::inDbInstSwapMasterAfter(odb::dbInst* db_inst)
{
  nesterov_place_->resizeGCell(db_inst);
}

void nesterovDbCbk::inDbPostMoveInst(odb::dbInst* db_inst)
{
  nesterov_place_->moveGCell(db_inst);
}

void nesterovDbCbk::inDbInstCreate(odb::dbInst* db_inst)
{
  nesterov_place_->createCbkGCell(db_inst);
}

void nesterovDbCbk::inDbInstDestroy(odb::dbInst* db_inst)
{
  nesterov_place_->destroyCbkGCell(db_inst);
}

void nesterovDbCbk::inDbITermCreate(odb::dbITerm* iterm)
{
  nesterov_place_->createCbkITerm(iterm);
}

void nesterovDbCbk::inDbITermDestroy(odb::dbITerm* iterm)
{
  nesterov_place_->destroyCbkITerm(iterm);
}

void nesterovDbCbk::inDbNetCreate(odb::dbNet* db_net)
{
  nesterov_place_->createGNet(db_net);
}

void nesterovDbCbk::inDbNetDestroy(odb::dbNet* db_net)
{
  nesterov_place_->destroyCbkGNet(db_net);
}

}  // namespace gpl

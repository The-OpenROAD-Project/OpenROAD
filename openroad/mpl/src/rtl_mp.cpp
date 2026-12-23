// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2021-2025, The OpenROAD Authors

#include "mpl/rtl_mp.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "MplObserver.h"
#include "feasibilityChecker.h"
#include "fmt/format.h"
#include "hardMacroFactory.h"
#include "hier_rtlmp.h"
#include "object.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "shapes.h"
#include "snapper.h"
#include "utl/Logger.h"
#include "utl/timer.h"

namespace mpl {
using std::string;
using utl::MPL;

class Snapper;

namespace {

// The core intersected with the global fence, which defaults to the core.
odb::Rect computeFloorplanShape(odb::dbBlock* block,
                                const odb::Rect& global_fence,
                                utl::Logger* logger)
{
  const odb::Rect core = block->getCoreArea();
  const odb::Rect fence = global_fence.area() > 0 ? global_fence : core;
  if (!core.overlaps(fence)) {
    logger->error(
        MPL, 68, "The global fence set is completely outside the core area.");
  }
  return core.intersect(fence);
}

bool runFeasibilityChecks(odb::dbBlock* block,
                          utl::Logger* logger,
                          const MacroPlacerOptions& options,
                          const Channel& min_channel,
                          odb::Rect& floorplan_shape,
                          InstToHardMap& hard_macros)
{
  floorplan_shape = computeFloorplanShape(block, options.global_fence, logger);

  HardMacroFactory factory(
      block, logger, floorplan_shape, min_channel, options.pin_aware_channels);
  hard_macros = factory.create();

  FeasibilityChecker checker(
      block, logger, hard_macros, floorplan_shape, options.target_util);
  checker.run();
  return checker.foundMacrosToPlace();
}

}  // namespace

MacroPlacer::MacroPlacer(odb::dbDatabase* db,
                         sta::dbSta* sta,
                         utl::Logger* logger,
                         par::PartitionMgr* tritonpart)
    : logger_{logger}, db_{db}, tritonpart_{tritonpart}
{
}

MacroPlacer::~MacroPlacer() = default;

bool MacroPlacer::run(int threads, const MacroPlacerOptions& options)
{
  utl::Timer timer;

  odb::dbBlock* block = getDbBlock();
  odb::Rect floorplan_shape;
  InstToHardMap hard_macros;
  if (runFeasibilityChecks(block,
                           logger_,
                           options,
                           min_channel_,
                           floorplan_shape,
                           hard_macros)) {
    HierRTLMP hier_rtlmp(block,
                         logger_,
                         tritonpart_,
                         graphics_.get(),
                         is_debug_only_final_result_);
    hier_rtlmp.run(threads,
                   options,
                   floorplan_shape,
                   min_channel_,
                   guidance_regions_,
                   std::move(hard_macros));
  } else {
    logger_->info(
        MPL, 13, "No unfixed macros found. Skipping macro placement.");
  }

  logger_->info(MPL, 500, "Runtime: {:.2f}s", timer.elapsed());
  return true;
}

void MacroPlacer::checkMacroPlacement(
    const MacroPlacerOptions& options,
    std::optional<std::pair<int, int>> min_channel)
{
  odb::dbBlock* block = getDbBlock();
  const Channel resolved_min_channel
      = min_channel.has_value()
            ? Channel(min_channel->first, min_channel->second)
            : min_channel_;

  odb::Rect floorplan_shape;
  InstToHardMap hard_macros;
  runFeasibilityChecks(block,
                       logger_,
                       options,
                       resolved_min_channel,
                       floorplan_shape,
                       hard_macros);
}

odb::dbBlock* MacroPlacer::getDbBlock() const
{
  odb::dbChip* chip = db_ ? db_->getChip() : nullptr;
  odb::dbBlock* block = chip ? chip->getBlock() : nullptr;
  if (block == nullptr) {
    logger_->error(MPL, 85, "No block found for Macro Placement.");
  }
  return block;
}

void MacroPlacer::placeMacro(odb::dbInst* inst,
                             const float& x_origin,
                             const float& y_origin,
                             const odb::dbOrientType& orientation,
                             const bool exact,
                             const bool allow_overlap,
                             const bool snap_to_site_grid)
{
  odb::dbBlock* block = inst->getBlock();

  const int x1 = block->micronsToDbu(x_origin);
  const int y1 = block->micronsToDbu(y_origin);

  // Orientation must be set before checking if the macro fits in the core and
  // before setting its location.
  inst->setOrient(orientation);

  const int x2 = x1 + inst->getBBox()->getDX();
  const int y2 = y1 + inst->getBBox()->getDY();

  odb::Rect macro_new_bbox(x1, y1, x2, y2);
  odb::Rect core_area = inst->getBlock()->getCoreArea();

  if (!core_area.contains(macro_new_bbox)) {
    logger_->error(MPL,
                   34,
                   "Cannot place {} at ({}, {}) ({}, {}), outside of the core "
                   "({}, {}) ({}, {}).",
                   inst->getName(),
                   block->dbuToMicrons(macro_new_bbox.xMin()),
                   block->dbuToMicrons(macro_new_bbox.yMin()),
                   block->dbuToMicrons(macro_new_bbox.xMax()),
                   block->dbuToMicrons(macro_new_bbox.yMax()),
                   block->dbuToMicrons(core_area.xMin()),
                   block->dbuToMicrons(core_area.yMin()),
                   block->dbuToMicrons(core_area.xMax()),
                   block->dbuToMicrons(core_area.yMax()));
  }

  inst->setLocation(x1, y1);

  if (!allow_overlap) {
    std::vector<odb::dbInst*> overlapped_macros = findOverlappedMacros(inst);
    if (!overlapped_macros.empty()) {
      std::string overlapped_macros_names;
      for (odb::dbInst* overlapped_macro : overlapped_macros) {
        overlapped_macros_names
            += fmt::format(" {}", overlapped_macro->getName());
      }

      logger_->error(MPL,
                     41,
                     "Couldn't place {}. Found overlap with other macros:{}.",
                     inst->getName(),
                     overlapped_macros_names);
    }
  }

  if (orientation.isRightAngleRotation()) {
    logger_->warn(MPL,
                  36,
                  "Orientation {} specified for macro {} is a right angle "
                  "rotation. Snapping is not possible.",
                  orientation.getString(),
                  inst->getName());
  } else if (!exact) {
    Snapper snapper(logger_, inst);
    snapper.setSnapToSiteGrid(snap_to_site_grid);
    snapper.setAllowOverlap(allow_overlap);
    snapper.snapMacro();
  }

  inst->setPlacementStatus(odb::dbPlacementStatus::LOCKED);

  logger_->info(MPL,
                35,
                "Macro {} placed. Bounding box ({:.3f}um, {:.3f}um), "
                "({:.3f}um, {:.3f}um). Orientation {}",
                inst->getName(),
                block->dbuToMicrons(inst->getBBox()->xMin()),
                block->dbuToMicrons(inst->getBBox()->yMin()),
                block->dbuToMicrons(inst->getBBox()->xMax()),
                block->dbuToMicrons(inst->getBBox()->yMax()),
                orientation.getString());
}

std::vector<odb::dbInst*> MacroPlacer::findOverlappedMacros(odb::dbInst* macro)
{
  std::vector<odb::dbInst*> overlapped_macros;
  odb::dbBlock* block = macro->getBlock();
  const odb::Rect& source_macro_bbox = macro->getBBox()->getBox();

  for (odb::dbInst* inst : block->getInsts()) {
    if (inst == macro || !inst->isBlock() || !inst->isPlaced()) {
      continue;
    }

    const odb::Rect& target_macro_bbox = inst->getBBox()->getBox();
    if (source_macro_bbox.overlaps(target_macro_bbox)) {
      overlapped_macros.push_back(inst);
    }
  }

  return overlapped_macros;
}

void MacroPlacer::addGuidanceRegion(odb::dbInst* macro, odb::Rect region)
{
  odb::dbBlock* block = db_->getChip()->getBlock();
  const odb::Rect& core = block->getCoreArea();

  if (!core.contains(region)) {
    logger_->error(MPL,
                   42,
                   "Specified guidance region ({}, {}) ({}, {}) for the macro "
                   "{} is outside of the core ({}, {}) ({}, {}).",
                   region.xMin(),
                   region.yMin(),
                   region.xMax(),
                   region.yMax(),
                   macro->getName(),
                   block->dbuToMicrons(core.xMin()),
                   block->dbuToMicrons(core.yMin()),
                   block->dbuToMicrons(core.xMax()),
                   block->dbuToMicrons(core.yMax()));
  }

  if (guidance_regions_.find(macro) != guidance_regions_.end()) {
    logger_->warn(
        MPL, 44, "Overwriting guidance region for macro {}", macro->getName());
  }

  guidance_regions_[macro] = region;
}

void MacroPlacer::setMinChannelSize(int width, int height)
{
  min_channel_ = Channel(width, height);
}

void MacroPlacer::blockMacroChannels()
{
  odb::dbBlock* block = db_->getChip()->getBlock();

  int blockage_count = 0;
  for (odb::dbInst* inst : block->getInsts()) {
    if (!inst->isBlock() || !inst->isFixed()) {
      continue;
    }

    // There is no need to create blockages for soft halos since other
    // tools capable of placement are aware of them.
    if (inst->getHalo() != nullptr && inst->getHalo()->isSoft()) {
      continue;
    }

    HardMacro::Halo halo;

    if (inst->getHalo() != nullptr) {
      const HardMacro::Halo inst_halo(inst->getHalo());
      halo = inst_halo.flooredToChannel(min_channel_);
    } else {
      halo = halo.flooredToChannel(min_channel_);
    }

    HardMacro hard_macro(inst, halo);
    hard_macro.setOrientation(inst->getOrient());
    hard_macro.setRealLocation(inst->getLocation());

    const odb::Rect box = hard_macro.getBBox();
    odb::dbBlockage* blockage = odb::dbBlockage::create(block, box, inst);
    blockage->setSoft();

    ++blockage_count;
  }

  logger_->info(
      MPL, 76, "Created {} soft blockages around macros.", blockage_count);
}

void MacroPlacer::configureDebug(MacroPlacerDebugOptions options)
{
  graphics_ = std::move(options.graphics);
  graphics_->setShowBundledNets(options.show_bundled_nets);
  graphics_->setShowClustersIds(options.show_clusters_ids);
  graphics_->setSkipSteps(options.skip_steps);
  graphics_->setOnlyFinalResult(options.only_final_result);
  graphics_->setTargetClusterId(options.target_cluster_id);

  is_debug_only_final_result_ = options.only_final_result;
}

}  // namespace mpl

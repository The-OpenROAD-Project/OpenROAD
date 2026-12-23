// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "domain.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "grid.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "pdn/PdnGen.hh"
#include "polygon.h"
#include "utl/Logger.h"

namespace pdn {

VoltageDomain::VoltageDomain(PdnGen* pdngen,
                             odb::dbBlock* block,
                             odb::dbNet* power,
                             odb::dbNet* ground,
                             const std::vector<odb::dbNet*>& secondary_nets,
                             utl::Logger* logger)
    : name_("Core"),
      pdngen_(pdngen),
      block_(block),
      power_(power),
      switched_power_(nullptr),
      ground_(ground),
      secondary_(secondary_nets),
      region_(nullptr),
      logger_(logger)
{
  determinePowerGroundNets();
  populatePadRingInnerArea();
}

VoltageDomain::VoltageDomain(PdnGen* pdngen,
                             const std::string& name,
                             odb::dbBlock* block,
                             odb::dbNet* power,
                             odb::dbNet* ground,
                             const std::vector<odb::dbNet*>& secondary_nets,
                             odb::dbRegion* region,
                             utl::Logger* logger)
    : name_(name),
      pdngen_(pdngen),
      block_(block),
      power_(power),
      switched_power_(nullptr),
      ground_(ground),
      secondary_(secondary_nets),
      region_(region),
      logger_(logger)
{
  if (hasRegion()) {
    const int rect_count = getRegionRectCount(region_);
    if (rect_count == 0) {
      logger_->error(
          utl::PDN, 103, "{} region must have a shape.", region_->getName());
    } else if (rect_count > 1) {
      logger_->error(utl::PDN,
                     104,
                     "{} region contains {} shapes, but only one is supported.",
                     region_->getName(),
                     rect_count);
    }
  }
}

std::vector<odb::dbNet*> VoltageDomain::getNets(bool start_with_power) const
{
  std::vector<odb::dbNet*> nets;

  if (start_with_power) {
    nets.push_back(power_);
    if (switched_power_ != nullptr) {
      nets.push_back(switched_power_);
    }
    nets.push_back(ground_);
  } else {
    nets.push_back(ground_);
    nets.push_back(power_);
    if (switched_power_ != nullptr) {
      nets.push_back(switched_power_);
    }
  }

  nets.insert(nets.end(), secondary_.begin(), secondary_.end());

  return nets;
}

void VoltageDomain::addGrid(std::unique_ptr<Grid> grid)
{
  grids_.push_back(std::move(grid));
}

void VoltageDomain::resetGrids()
{
  for (const auto& grid : grids_) {
    grid->resetShapes();
  }
}

std::vector<odb::dbRow*> VoltageDomain::getRows() const
{
  if (hasRegion()) {
    return getRegionRows();
  }
  return getDomainRows();
}

odb::Rect VoltageDomain::getDomainArea() const
{
  if (hasRegion()) {
    return getRegionBoundary(region_);
  }
  return block_->getCoreArea();
}

Region VoltageDomain::getDomainRegion() const
{
  const odb::Rect area = getDomainArea();
  if (hasRegion()) {
    // a region is required to be a single rectangle, PDN-0104
    return Region(area);
  }

  // dbBlock::getCoreAreaPolygon() cannot serve: it is the merged row
  // footprint, so once rows have been cut around a macro it carries a bite for
  // every macro, and getCoreArea() is only its bounding box.  Rebuild the
  // outline by merging the rows with the macros standing in them and closing
  // the holes that leaves.
  //
  // Every row in the block, not getRows(): that hands back the rows this
  // domain owns, which for the core domain excludes whatever sits inside
  // another domain's region.  A region carved out of the core is a place a
  // different grid gets built, not a place the core stops.
  std::vector<odb::Rect> shapes;
  for (odb::dbRow* row : block_->getRows()) {
    if (row->getSite()->getClass() == odb::dbSiteClass::PAD) {
      continue;
    }
    shapes.push_back(row->getBBox());
  }
  if (shapes.empty()) {
    return Region(area);
  }

  Region outline(shapes);
  for (odb::dbInst* inst : block_->getInsts()) {
    if (inst->isBlock() && inst->isFixed()) {
      // the real outline, not the bounding box: on a polygon die the bounding
      // box of a macro tucked into a corner reaches into the part of the die
      // that is not there, and adding that back would claim it as core
      outline = outline.unite(getInstanceOutline(inst));
    }
  }

  // Clip to the core bounding box so a macro sitting outside the core cannot
  // drag the outline out with it, and to the die so the core stays inside it
  // by construction -- Rings::checkDieArea measures against that.
  outline = outline.fillHoles().intersect(area).intersect(
      Region(block_->getDieAreaPolygon()));

  // And it has to look like an outline before it is trusted: one piece,
  // reaching every side of the core bounding box.  Anything else is a
  // floorplan whose rows do not describe its core, and the bounding box is the
  // better answer there.
  if (outline.getPolygons().size() != 1 || outline.getEnclosingRect() != area) {
    return Region(area);
  }

  return outline;
}

int VoltageDomain::getRegionRectCount(odb::dbRegion* region) const
{
  if (region == nullptr) {
    return 0;
  }

  auto boundaries = region->getBoundaries();
  return boundaries.size();
}

odb::Rect VoltageDomain::getRegionBoundary(odb::dbRegion* region) const
{
  if (region == nullptr) {
    return {};
  }

  auto boundaries = region->getBoundaries();
  if (!boundaries.empty()) {
    odb::Rect box_rect = boundaries.begin()->getBox();
    return box_rect;
  }
  return {};
}

std::vector<odb::dbRow*> VoltageDomain::getRegionRows() const
{
  std::vector<odb::dbRow*> rows;

  const odb::Rect region = getRegionBoundary(region_);

  for (auto* row : block_->getRows()) {
    if (row->getSite()->getClass() == odb::dbSiteClass::PAD) {
      continue;
    }
    odb::Rect row_bbox = row->getBBox();

    if (row_bbox.overlaps(region)) {
      rows.push_back(row);
    }
  }

  return rows;
}

std::vector<odb::dbRow*> VoltageDomain::getDomainRows() const
{
  odb::PtrSet<odb::dbRow> claimed_rows;
  for (auto* domain : pdngen_->getDomains()) {
    if (domain == this) {
      continue;
    }

    auto rows = domain->getRows();
    claimed_rows.insert(rows.begin(), rows.end());
  }
  std::vector<odb::dbRow*> rows;

  std::set<odb::Rect> regions;
  for (auto* region : block_->getRegions()) {
    regions.insert(getRegionBoundary(region));
  }

  for (auto* row : block_->getRows()) {
    if (row->getSite()->getClass() == odb::dbSiteClass::PAD) {
      continue;
    }
    if (claimed_rows.find(row) == claimed_rows.end()) {
      rows.push_back(row);
    }
  }

  return rows;
}

void VoltageDomain::report() const
{
  logger_->report("Voltage domain: {}", name_);

  if (region_ != nullptr) {
    logger_->report("  Floorplan region: {}", region_->getName());
  }

  logger_->report("  Power net: {}", power_->getName());
  logger_->report("  Ground net: {}", ground_->getName());

  if (switched_power_ != nullptr) {
    logger_->report("  Switched power net: {}", switched_power_->getName());
  }

  if (!secondary_.empty()) {
    std::string nets;
    for (auto* net : secondary_) {
      nets += net->getName() + " ";
    }
    logger_->report("  Secondary nets: {}", nets);
  }

  for (const auto& grid : grids_) {
    grid->report();
  }
}

odb::dbNet* VoltageDomain::findDomainNet(const odb::dbSigType& type) const
{
  odb::PtrSet<odb::dbNet> nets;

  for (auto* net : block_->getNets()) {
    if (net->getSigType() == type) {
      nets.insert(net);
    }
  }

  if (nets.empty()) {
    logger_->error(utl::PDN,
                   100,
                   "Unable to find {} net for {} domain.",
                   type.getString(),
                   name_);
  }
  if (nets.size() > 1) {
    logger_->error(utl::PDN,
                   181,
                   "Found multiple possible nets for {} net for {} domain.",
                   type.getString(),
                   name_);
  }

  return *nets.begin();
}

void VoltageDomain::determinePowerGroundNets()
{
  // look for power
  if (power_ == nullptr) {
    power_ = findDomainNet(odb::dbSigType::POWER);
    logger_->info(utl::PDN,
                  101,
                  "Using {} as power net for {} domain.",
                  power_->getName(),
                  name_);
  }
  // look for ground
  if (ground_ == nullptr) {
    ground_ = findDomainNet(odb::dbSigType::GROUND);
    logger_->info(utl::PDN,
                  102,
                  "Using {} as ground net for {} domain.",
                  ground_->getName(),
                  name_);
  }
}

void VoltageDomain::removeGrid(Grid* grid)
{
  std::erase_if(grids_,
                [grid](const auto& other) { return other.get() == grid; });
}

void VoltageDomain::checkSetup() const
{
  for (const auto& grid : grids_) {
    grid->checkSetup();
  }
}

odb::dbNet* VoltageDomain::getPower() const
{
  if (switched_power_ != nullptr) {
    return switched_power_;
  }
  return power_;
}

void VoltageDomain::populatePadRingInnerArea()
{
  auto* block = getBlock();
  const odb::Rect core = block->getCoreArea();

  odb::Rect pads_inner = block->getDieArea();
  bool found = false;

  // look for placed pads
  for (auto* inst : block->getInsts()) {
    if (!inst->getPlacementStatus().isPlaced()) {
      continue;
    }

    auto type = inst->getMaster()->getType();
    // only looking for pads
    if (!type.isPad()) {
      continue;
    }

    if (type == odb::dbMasterType::PAD_AREAIO) {
      continue;
    }

    odb::Rect box = inst->getBBox()->getBox();

    const bool is_ns_with_core
        = box.xMin() >= core.xMin() && box.xMax() <= core.xMax();
    const bool is_ew_with_core
        = box.yMin() >= core.yMin() && box.yMax() <= core.yMax();
    const bool is_north = box.yMin() > core.yMax() && is_ns_with_core;
    const bool is_south = box.yMax() < core.yMin() && is_ns_with_core;
    const bool is_west = box.xMax() < core.xMin() && is_ew_with_core;
    const bool is_east = box.xMin() > core.xMax() && is_ew_with_core;

    // find the inner edge of the pad outline
    if (is_north) {
      pads_inner.set_yhi(std::min(pads_inner.yMax(), box.yMin()));
    } else if (is_south) {
      pads_inner.set_ylo(std::max(pads_inner.yMin(), box.yMax()));
    } else if (is_west) {
      pads_inner.set_xlo(std::max(pads_inner.xMin(), box.xMax()));
    } else if (is_east) {
      pads_inner.set_xhi(std::min(pads_inner.xMax(), box.xMin()));
    } else {
      continue;
    }
    found = true;
  }

  pad_ring_inner_area_
      = found ? std::optional<odb::Rect>(pads_inner) : std::nullopt;
}

}  // namespace pdn

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include "odb/util.h"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "utl/Logger.h"

namespace odb {

using std::string;
using std::vector;

std::string replaceBracketsWithUnderscores(std::string_view name)
{
  std::string sanitized_name;
  sanitized_name.reserve(name.size());
  size_t backslash_run = 0;

  for (size_t i = 0; i < name.size(); i++) {
    const char ch = name[i];
    // An escaped bracket ("\[" or "\]") collapses into a single underscore.
    if (ch == '\\' && i + 1 < name.size() && backslash_run % 2 == 0
        && (name[i + 1] == '[' || name[i + 1] == ']')) {
      sanitized_name += '_';
      i++;
      backslash_run = 0;
      continue;
    }
    sanitized_name += (ch == '[' || ch == ']') ? '_' : ch;
    backslash_run = ch == '\\' ? backslash_run + 1 : 0;
  }

  return sanitized_name;
}

static void buildRow(dbBlock* block,
                     const string& name,
                     dbSite* site,
                     int start_x,
                     int end_x,
                     int y,
                     dbOrientType& orient,
                     dbRowDir& direction,
                     int min_row_width)
{
  const int site_width = site->getWidth();
  const int new_row_num_sites = (end_x - start_x) / site_width;
  const int new_row_width = new_row_num_sites * site_width;

  if (new_row_num_sites > 0 && new_row_width >= min_row_width) {
    dbRow::create(block,
                  name.c_str(),
                  site,
                  start_x,
                  y,
                  orient,
                  direction,
                  new_row_num_sites,
                  site_width);
  }
}

// Cuts a row into segments delimited by pre-computed blockage x-intervals
// (halo already applied). The original row is destroyed.
static void cutRow(dbBlock* block,
                   dbRow* row,
                   vector<std::pair<int, int>>& row_blockage_xs,
                   int min_row_width)
{
  string row_name = row->getName();
  Rect row_bb = row->getBBox();

  dbSite* row_site = row->getSite();
  const int site_width = row_site->getWidth();
  dbOrientType orient = row->getOrient();
  dbRowDir direction = row->getDirection();

  const int curr_min_row_width = min_row_width + 2 * site_width;

  std::ranges::sort(row_blockage_xs);

  // Compute segment boundaries between blockages.
  std::vector<std::pair<int, int>> segments;
  int start_origin_x = row_bb.xMin();
  for (const auto& blockage : row_blockage_xs) {
    const int seg_end
        = makeSiteLoc(blockage.first, site_width, true, start_origin_x);
    segments.emplace_back(start_origin_x, seg_end);
    start_origin_x = std::max(
        start_origin_x,
        makeSiteLoc(blockage.second, site_width, false, start_origin_x));
  }
  // Last segment: from after the last blockage to the row's right edge
  segments.emplace_back(start_origin_x, row_bb.xMax());

  // Fix steps between cut and uncut rows that are too small for endcap
  // corner cells.
  const int min_step_for_endcap = min_row_width / 2;
  if (min_step_for_endcap > 0) {
    /// @brief Returns true if a segment is wide enough to be created.
    auto isValid = [&](const std::pair<int, int>& seg) {
      const int width = (seg.second - seg.first) / site_width * site_width;
      return width >= curr_min_row_width;
    };

    // Left-side: push the first valid segment right if its left edge
    // creates a step too small for an endcap corner cell.
    auto seg = std::ranges::find_if(segments, isValid);
    if (seg != segments.end()) {
      const int left_step = seg->first - row_bb.xMin();
      if (left_step > 0 && left_step < min_step_for_endcap) {
        seg->first = makeSiteLoc(row_bb.xMin() + min_step_for_endcap,
                                 site_width,
                                 false,
                                 row_bb.xMin());
      }
    }

    // Right-side: pull the last valid segment left if its right edge
    // creates a step too small for an endcap corner cell.
    auto rseg = std::ranges::find_if(std::views::reverse(segments), isValid);
    if (rseg != segments.rend()) {
      const int actual_end
          = rseg->first
            + (rseg->second - rseg->first) / site_width * site_width;
      const int right_step = row_bb.xMax() - actual_end;
      if (right_step > 0 && right_step < min_step_for_endcap) {
        rseg->second = makeSiteLoc(
            row_bb.xMax() - min_step_for_endcap, site_width, true, rseg->first);
      }
    }
  }

  // Create rows from the computed (and possibly adjusted) segments
  int row_sub_idx = 1;
  for (const auto& [seg_start, seg_end] : segments) {
    buildRow(block,
             row_name + "_" + std::to_string(row_sub_idx),
             row_site,
             seg_start,
             seg_end,
             row_bb.yMin(),
             orient,
             direction,
             curr_min_row_width);
    row_sub_idx++;
  }

  // Remove current row
  dbRow::destroy(row);
}

int makeSiteLoc(int x, double site_width, bool at_left_from_macro, int offset)
{
  double site_x = (x - offset) / site_width;
  int site_x1 = at_left_from_macro ? floor(site_x) : ceil(site_x);
  return site_x1 * site_width + offset;
}

template <typename T>
static bool hasOverflow(T a, T b)
{
  return (b > 0 && a > std::numeric_limits<T>::max() - b)
         || (b < 0 && a < std::numeric_limits<T>::lowest() - b);
}

void cutRows(dbBlock* block,
             const int min_row_width,
             const int min_row_height,
             const vector<dbBox*>& blockages,
             int halo_x,
             int halo_y,
             utl::Logger* logger)
{
  if (blockages.empty()) {
    return;
  }
  auto rows = block->getRows();
  const int initial_rows_count = rows.size();
  const std::int64_t initial_sites_count = std::accumulate(
      rows.begin(),
      rows.end(),
      static_cast<std::int64_t>(0),
      [&](std::int64_t sum, dbRow* row) {
        return sum + static_cast<std::int64_t>(row->getSiteCount());
      });

  odb::PtrMap<dbRow, int> placed_row_insts;
  for (dbInst* inst : block->getInsts()) {
    if (!inst->isFixed()) {
      continue;
    }
    if (inst->getMaster()->isCoreAutoPlaceable()
        && !inst->getMaster()->isBlock()) {
      const Rect inst_bbox = inst->getBBox()->getBox();
      for (dbRow* row : block->getRows()) {
        const Rect row_bbox = row->getBBox();
        if (row_bbox.contains(inst_bbox)) {
          placed_row_insts[row]++;
        }
      }
    }
  }

  odb::dbTechLayer* overlap = nullptr;
  for (odb::dbTechLayer* layer : block->getTech()->getLayers()) {
    if (layer->getType() == odb::dbTechLayerType::OVERLAP) {
      overlap = layer;
      break;
    }
  }

  vector<Rect> effective_blockages;
  effective_blockages.reserve(blockages.size());
  auto insert_blockage = [&effective_blockages](const Rect& blockage,
                                                int halo_x_min,
                                                int halo_x_max,
                                                int halo_y_min,
                                                int halo_y_max) {
    const Rect effective_blockage(blockage.xMin() - halo_x_min,
                                  blockage.yMin() - halo_y_min,
                                  blockage.xMax() + halo_x_max,
                                  blockage.yMax() + halo_y_max);
    effective_blockages.push_back(effective_blockage);
  };
  for (auto blockage : blockages) {
    if (blockage->getOwnerType() == dbBoxOwner::INST) {
      dbInst* inst = static_cast<dbInst*>(blockage->getBoxOwner());
      odb::dbBox* halo = inst->getHalo();
      const odb::Rect transformed_halo = inst->getTransformedHalo();
      const bool use_inst_halo = halo != nullptr && !halo->isSoft();
      int use_halo_x_min = halo_x;
      int use_halo_x_max = halo_x;
      int use_halo_y_min = halo_y;
      int use_halo_y_max = halo_y;

      if (use_inst_halo) {
        use_halo_x_min = transformed_halo.xMin();
        use_halo_x_max = transformed_halo.xMax();
        use_halo_y_min = transformed_halo.yMin();
        use_halo_y_max = transformed_halo.yMax();
      }

      bool has_overlap = false;
      if (overlap != nullptr) {
        const auto xform = inst->getTransform();
        for (auto* box : inst->getMaster()->getObstructions()) {
          if (box->getTechLayer() == overlap) {
            has_overlap = true;
            Rect box_rect = box->getBox();
            xform.apply(box_rect);
            insert_blockage(box_rect,
                            use_halo_x_min,
                            use_halo_x_max,
                            use_halo_y_min,
                            use_halo_y_max);
          }
        }
      }
      if (!has_overlap) {
        insert_blockage(inst->getBBox()->getBox(),
                        use_halo_x_min,
                        use_halo_x_max,
                        use_halo_y_min,
                        use_halo_y_max);
      }
    } else {
      insert_blockage(blockage->getBox(), halo_x, halo_x, halo_y, halo_y);
    }
  }

  // Regions between two vertically stacked blockages that are too narrow to
  // fit endcaps and placed cells later.
  vector<Rect> narrow_regions;
  if (min_row_height > 0) {
    // A region is narrow if the rows lying entirely inside it stack up to
    // less than min_row_height. Measuring the rows, not the distance between
    // the blockages, keeps a stack of exactly min_row_height in a region
    // aligned to the rows, and counts only the whole rows that fit in a
    // region that is not.
    vector<int> row_bottoms;
    vector<int> row_tops;
    for (dbRow* row : rows) {
      const Rect row_bbox = row->getBBox();
      row_bottoms.push_back(row_bbox.yMin());
      row_tops.push_back(row_bbox.yMax());
    }
    std::ranges::sort(row_bottoms);
    std::ranges::sort(row_tops);
    auto stacked_rows_height = [&](const int y_min, const int y_max) {
      const auto bottom = std::ranges::lower_bound(row_bottoms, y_min);
      const auto top = std::ranges::upper_bound(row_tops, y_max);
      if (bottom == row_bottoms.end() || top == row_tops.begin()) {
        return 0;
      }
      return std::max(0, *std::prev(top) - *bottom);
    };
    // Core top/bottom edges are added as
    // sentinel obstruction bands so slivers between a blockage and the
    // core boundary are captured by the same pair scan. A sentinel is only
    // ever paired with a real blockage: pairing the two sentinels with each
    // other measures the core height itself, which would mark the whole core
    // narrow - and so cut away every row - on a core shorter than
    // min_row_height.
    const Rect core = block->getCoreArea();
    vector<Rect> bands = effective_blockages;
    const size_t blockage_count = bands.size();
    bands.emplace_back(core.xMin(), core.yMax(), core.xMax(), core.yMax() + 1);
    bands.emplace_back(core.xMin(), core.yMin() - 1, core.xMax(), core.yMin());

    for (size_t i = 0; i < bands.size(); i++) {
      for (size_t j = 0; j < bands.size(); j++) {
        if (i >= blockage_count && j >= blockage_count) {
          continue;
        }
        const Rect& below = bands[i];
        const Rect& above = bands[j];
        if (below.yMax() >= above.yMin()) {
          continue;
        }
        if (stacked_rows_height(below.yMax(), above.yMin()) >= min_row_height) {
          continue;
        }
        const int xMin = std::max(below.xMin(), above.xMin());
        const int xMax = std::min(below.xMax(), above.xMax());
        if (xMax <= xMin) {
          continue;
        }
        narrow_regions.emplace_back(xMin, below.yMax(), xMax, above.yMin());
      }
    }
  }

  for (dbRow* row : rows) {
    vector<std::pair<int, int>> row_blockage_xs;
    const Rect row_box = row->getBBox();

    for (Rect blockage : effective_blockages) {
      if (row_box.overlaps(blockage)) {
        row_blockage_xs.emplace_back(blockage.xMin(), blockage.xMax());
      }
    }
    for (const auto& narrow_region : narrow_regions) {
      if (row_box.overlaps(narrow_region)) {
        row_blockage_xs.emplace_back(narrow_region.xMin(),
                                     narrow_region.xMax());
      }
    }
    if (row_blockage_xs.empty()) {
      continue;
    }

    if (placed_row_insts.contains(row)) {
      logger->warn(utl::ODB,
                   386,
                   "{} contains {} placed instances and will not be cut.",
                   row->getName(),
                   placed_row_insts[row]);
      continue;
    }
    cutRow(block, row, row_blockage_xs, min_row_width);
  }

  const std::int64_t final_sites_count = std::accumulate(
      rows.begin(),
      rows.end(),
      static_cast<std::int64_t>(0),
      [&](std::int64_t sum, dbRow* row) {
        return sum + static_cast<std::int64_t>(row->getSiteCount());
      });

  logger->info(utl::ODB,
               303,
               "The initial {} rows ({} sites) were cut with {} shapes for a "
               "total of {} rows ({} sites).",
               initial_rows_count,
               initial_sites_count,
               blockages.size(),
               block->getRows().size(),
               final_sites_count);
}

std::string generateMacroPlacementString(dbBlock* block)
{
  std::string macro_placement;

  for (odb::dbInst* inst : block->getInsts()) {
    if (inst->isBlock()) {
      macro_placement += fmt::format(
          "place_macro -macro_name {{{}}} -location {{{} {}}} -orientation "
          "{}\n",
          inst->getName(),
          block->dbuToMicrons(inst->getLocation().x()),
          block->dbuToMicrons(inst->getLocation().y()),
          inst->getOrient().getString());
    }
  }

  return macro_placement;
}

void set_bterm_top_layer_grid(dbBlock* block,
                              dbTechLayer* layer,
                              int x_step,
                              int y_step,
                              Rect region,
                              int width,
                              int height,
                              int keepout)
{
  Polygon polygon_region(region);
  dbBlock::dbBTermTopLayerGrid top_layer_grid = {
      .layer = layer,
      .x_step = x_step,
      .y_step = y_step,
      .region = polygon_region,
      .pin_width = width,
      .pin_height = height,
      .keepout = keepout,
  };
  block->setBTermTopLayerGrid(top_layer_grid);
}

bool dbHasCoreRows(dbDatabase* db)
{
  if (!db->getChip() || !db->getChip()->getBlock()) {
    return false;
  }

  for (odb::dbRow* row : db->getChip()->getBlock()->getRows()) {
    if (row->getSite()->getClass() != odb::dbSiteClass::PAD) {
      return true;
    }
  }

  return false;
}

bool hasOneSiteMaster(dbDatabase* db)
{
  for (dbLib* lib : db->getLibs()) {
    for (dbMaster* master : lib->getMasters()) {
      if (master->isBlock() || master->isPad() || master->isCover()) {
        continue;
      }

      // Ignore IO corner cells
      dbMasterType type = master->getType();
      if (type == dbMasterType::ENDCAP_TOPLEFT
          || type == dbMasterType::ENDCAP_TOPRIGHT
          || type == dbMasterType::ENDCAP_BOTTOMLEFT
          || type == dbMasterType::ENDCAP_BOTTOMRIGHT) {
        continue;
      }

      dbSite* site = master->getSite();
      if (site == nullptr) {
        continue;
      }

      if (site->getClass() == dbSiteClass::PAD) {
        continue;
      }

      if (site->getWidth() == master->getWidth()) {
        return true;
      }
    }
  }

  return false;
}

MasterPowerRails getMasterPowerRails(dbMaster* master)
{
  Rect bbox;
  master->getPlacementBoundary(bbox);
  const int y_bot = bbox.yMin();
  const int y_top = bbox.yMax();

  // Range of the shapes' y-centers per supply.
  int max_pwr = std::numeric_limits<int>::min();
  int min_pwr = std::numeric_limits<int>::max();
  int max_gnd = std::numeric_limits<int>::min();
  int min_gnd = std::numeric_limits<int>::max();

  // Full y-extent of the shapes per supply.
  int pwr_hi = std::numeric_limits<int>::min();
  int pwr_lo = std::numeric_limits<int>::max();
  int gnd_hi = std::numeric_limits<int>::min();
  int gnd_lo = std::numeric_limits<int>::max();

  for (dbMTerm* mterm : master->getMTerms()) {
    const dbSigType st = mterm->getSigType();
    const bool is_pwr = (st == dbSigType::POWER);
    const bool is_gnd = (st == dbSigType::GROUND);
    if (!is_pwr && !is_gnd) {
      continue;
    }

    for (dbMPin* mpin : mterm->getMPins()) {
      for (dbBox* box : mpin->getGeometry()) {
        dbTechLayer* layer = box->getTechLayer();
        // Skip wells, implants, cuts, and null layers
        if (layer == nullptr || layer->getType() != dbTechLayerType::ROUTING) {
          continue;
        }
        const Rect rect = box->getBox();
        // A full-height strap touches both edges, so it identifies neither
        // rail.
        if (rect.yMin() <= y_bot && rect.yMax() >= y_top) {
          continue;
        }
        const int y = rect.yCenter();
        if (is_pwr) {
          min_pwr = std::min(min_pwr, y);
          max_pwr = std::max(max_pwr, y);
          pwr_lo = std::min(pwr_lo, rect.yMin());
          pwr_hi = std::max(pwr_hi, rect.yMax());
        } else {
          min_gnd = std::min(min_gnd, y);
          max_gnd = std::max(max_gnd, y);
          gnd_lo = std::min(gnd_lo, rect.yMin());
          gnd_hi = std::max(gnd_hi, rect.yMax());
        }
      }
    }
  }

  MasterPowerRails rails;
  if (max_pwr > max_gnd && pwr_hi >= y_top) {
    rails.top = dbSigType::POWER;
  } else if (max_gnd > max_pwr && gnd_hi >= y_top) {
    rails.top = dbSigType::GROUND;
  }
  if (min_pwr < min_gnd && pwr_lo <= y_bot) {
    rails.bottom = dbSigType::POWER;
  } else if (min_gnd < min_pwr && gnd_lo <= y_bot) {
    rails.bottom = dbSigType::GROUND;
  }
  return rails;
}

void blockMetrics(dbBlock* block, utl::Logger* logger)
{
  if (block == nullptr) {
    return;
  }

  const double dbu_per_uu = block->getDbUnitsPerMicron();

  const odb::Rect die_bbox = block->getDieArea();
  const auto die_area = die_bbox.area();

  const odb::Rect core_bbox = block->getCoreArea();
  const auto core_area = core_bbox.area();

  const int num_ios = block->getBTerms().size();

  const int num_insts = block->getInsts().size();
  int num_stdcells = 0;
  int num_macros = 0;
  int num_padcells = 0;
  int num_cover = 0;

  double stdcell_area = 0.0;
  double macro_area = 0.0;
  double padcell_area = 0.0;
  double cover_area = 0.0;

  for (odb::dbInst* inst : block->getInsts()) {
    odb::dbMaster* inst_master = inst->getMaster();
    if (inst_master->isFiller()) {
      continue;
    }

    const int wid = inst_master->getWidth();
    const int ht = inst_master->getHeight();
    const double inst_area = static_cast<double>(wid) * ht;

    if (inst_master->isBlock()) {
      num_macros++;
      macro_area += inst_area;
    } else if (inst_master->isCover()) {
      num_cover++;
      cover_area += inst_area;
    } else if (inst_master->isPad()) {
      num_padcells++;
      padcell_area += inst_area;
    } else {
      num_stdcells++;
      stdcell_area += inst_area;
    }
  }

  const double die_area_um = die_area / (dbu_per_uu * dbu_per_uu);
  const double core_area_um = core_area / (dbu_per_uu * dbu_per_uu);
  stdcell_area /= (dbu_per_uu * dbu_per_uu);
  macro_area /= (dbu_per_uu * dbu_per_uu);
  padcell_area /= (dbu_per_uu * dbu_per_uu);
  cover_area /= (dbu_per_uu * dbu_per_uu);

  const double total_active_area = stdcell_area + macro_area;

  logger->metric("design__io", num_ios);
  logger->metric("design__nets", block->getNets().size());
  logger->metric("design__die__area", die_area_um);
  logger->metric("design__core__area", core_area_um);
  logger->metric("design__instance__count", num_insts);
  logger->metric("design__instance__area", total_active_area);
  logger->metric("design__instance__count__stdcell", num_stdcells);
  logger->metric("design__instance__area__stdcell", stdcell_area);
  logger->metric("design__instance__count__macros", num_macros);
  logger->metric("design__instance__area__macros", macro_area);
  logger->metric("design__instance__count__padcells", num_padcells);
  logger->metric("design__instance__area__padcells", padcell_area);
  logger->metric("design__instance__count__cover", num_cover);
  logger->metric("design__instance__area__cover", cover_area);

  if (core_area_um > 0) {
    logger->metric("design__instance__utilization",
                   total_active_area / core_area_um);
    double stdcell_util = 0.0;
    if (core_area_um > macro_area) {
      stdcell_util = stdcell_area / (core_area_um - macro_area);
    }
    logger->metric("design__instance__utilization__stdcell", stdcell_util);
  }

  int std_rows = 0;
  int64_t std_sites = 0;
  std::map<std::string, int> rows;
  std::map<std::string, int64_t> sites;

  for (odb::dbRow* row : block->getRows()) {
    odb::dbSite* site = row->getSite();

    if (site->getClass() == odb::dbSiteClass::NONE
        || site->getClass() == odb::dbSiteClass::CORE) {
      std_rows++;
      std_sites += row->getSiteCount();
    }

    rows[site->getName()]++;
    sites[site->getName()] += row->getSiteCount();
  }

  logger->metric("design__rows", std_rows);
  for (const auto& [site_name, count] : rows) {
    logger->metric("design__rows:" + site_name, count);
  }

  logger->metric("design__sites", std_sites);
  for (const auto& [site_name, count] : sites) {
    logger->metric("design__sites:" + site_name, count);
  }
}

int64_t WireLengthEvaluator::hpwl() const
{
  int64_t hpwl_sum = 0;
  for (dbNet* net : block_->getNets()) {
    int64_t net_hpwl_x, net_hpwl_y;
    hpwl_sum += hpwl(net, net_hpwl_x, net_hpwl_y);
  }
  return hpwl_sum;
}

int64_t WireLengthEvaluator::hpwl(int64_t& hpwl_x, int64_t& hpwl_y) const
{
  int64_t hpwl_sum = 0;
  for (dbNet* net : block_->getNets()) {
    int64_t net_hpwl_x = 0;
    int64_t net_hpwl_y = 0;
    hpwl_sum += hpwl(net, net_hpwl_x, net_hpwl_y);
    hpwl_x += net_hpwl_x;
    hpwl_y += net_hpwl_y;
  }
  return hpwl_sum;
}

int64_t WireLengthEvaluator::hpwl(dbNet* net,
                                  int64_t& hpwl_x,
                                  int64_t& hpwl_y) const
{
  hpwl_x = 0;
  hpwl_y = 0;

  if (net->getSigType().isSupply() || net->isSpecial()) {
    return 0;
  }

  Rect bbox = net->getTermBBox();
  if (bbox.isInverted()) {
    return 0;
  }

  hpwl_x = bbox.dx();
  hpwl_y = bbox.dy();

  return hpwl_x + hpwl_y;
}

void WireLengthEvaluator::reportEachNetHpwl(utl::Logger* logger) const
{
  for (dbNet* net : block_->getNets()) {
    int64_t tmp_x, tmp_y;
    logger->report("{} {}",
                   net->getConstName(),
                   block_->dbuToMicrons(hpwl(net, tmp_x, tmp_y)));
  }
}

void WireLengthEvaluator::reportHpwl(utl::Logger* logger) const
{
  logger->report("{}", block_->dbuToMicrons(hpwl()));
}

}  // namespace odb

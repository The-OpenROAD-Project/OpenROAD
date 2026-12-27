// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2026, The OpenROAD Authors

#include "NegotiationLegalizer.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <utility>
#include <vector>

#include "PlacementDRC.h"
#include "dpl/Opendp.h"
#include "graphics/DplObserver.h"
#include "infrastructure/Grid.h"
#include "infrastructure/Objects.h"
#include "infrastructure/Padding.h"
#include "infrastructure/architecture.h"
#include "infrastructure/network.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "optimization/detailed_orient.h"
#include "utl/Logger.h"

namespace dpl {

// ===========================================================================
// FenceRegion
// ===========================================================================

bool FenceRegion::contains(int x, int y, int w, int h) const
{
  for (const auto& r : rects) {
    if (x >= r.xlo && y >= r.ylo && x + w <= r.xhi && y + h <= r.yhi) {
      return true;
    }
  }
  return false;
}

FenceRect FenceRegion::nearestRect(int cx, int cy) const
{
  assert(!rects.empty());
  const FenceRect* best = rects.data();
  int best_dist = std::numeric_limits<int>::max();
  for (const auto& r : rects) {
    const int d = odb::manhattanDistance(odb::Rect(r.xlo, r.ylo, r.xhi, r.yhi),
                                         odb::Point(cx, cy));
    if (d < best_dist) {
      best_dist = d;
      best = &r;
    }
  }
  return *best;
}

// ===========================================================================
// Constructor
// ===========================================================================

NegotiationLegalizer::NegotiationLegalizer(odb::dbDatabase* db,
                                           utl::Logger* logger,
                                           const NegotiationOptions& options,
                                           Grid* grid,
                                           PlacementDRC* drc_engine,
                                           const LegalSiteFinder& site_finder,
                                           Network* network,
                                           DplObserver* debug_observer)
    : db_(db),
      logger_(logger),
      options_(options),
      dpl_grid_(grid),
      drc_engine_(drc_engine),
      site_finder_(site_finder),
      debug_observer_(debug_observer),
      network_(network)
{
}

// ===========================================================================
// legalize – top-level entry point
// ===========================================================================

void NegotiationLegalizer::legalize()
{
  debugPrint(logger_,
             utl::DPL,
             "negotiation",
             1,
             "NegotiationLegalizer: starting legalization.");

  if (!options_.quiet) {
    logger_->info(utl::DPL,
                  1103,
                  "Negotiation base search window: +/-{} sites horizontally, "
                  "+/-{} rows vertically ",
                  options_.site_search_window,
                  options_.row_search_window);
    logger_->report("\tAutomatic search window extension {}.",
                    options_.disable_window_extension ? "disabled" : "enabled");
    if (!options_.disable_window_extension) {
      logger_->report(
          "\tSearch window extendable up to the max displacement cap of +/-{} "
          "sites, +/-{} rows near walls.",
          options_.max_displacement_x,
          options_.max_displacement_y);
    }

    logger_->info(utl::DPL,
                  1104,
                  "NegotiationLegalizer DRC penalty: {}.",
                  options_.drc_penalty);
  }

  if (debug_observer_ && db_->getChip() && db_->getChip()->getBlock()) {
    debug_observer_->startPlacement(db_->getChip()->getBlock());
  }

  if (!initFromDb()) {
    return;
  }

  buildGrid();

  initFenceRegions();

  // Snap movable cells off invalid initial positions (no site, fixed
  // blockage, or outside their fence) and populate grid usage. Must run after
  // buildGrid()/initFenceRegions() so it can see fixed-cell blockages and
  // fence regions. Row legality (site type, orientation, power) is left to
  // negotiation.
  initialSnap();

  debugPause("Pause after initialization.");

  debugPrint(logger_,
             utl::DPL,
             "negotiation",
             1,
             "NegotiationLegalizer: {} cells, grid {}x{}.",
             cells_.size(),
             grid_w_,
             grid_h_);

  // --- Part 1: initial state (usage, grid sync, legality scan) ------------
  std::vector<int> illegal;
  debugPrint(logger_,
             utl::DPL,
             "negotiation",
             1,
             "NegotiationLegalizer: skipping Abacus pass.");
  // Grid usage was already populated by initialSnap().
  // Sync all movable cells to the DPL Grid, initialize dirty-tile tracking,
  // and collect initial illegal cells.
  initDirtyLegality(illegal);
  debugPrint(
      logger_, utl::DPL, "negotiation", 1, "{} illegal cells", illegal.size());

  if (debug_observer_) {
    commitNegotiationPosToDpl();
    // this flush may imply functional changes. It hides initial movements for
    // clean debugging negotiation phase.
    logger_->report(
        "Committing post-init positions to odb; debug move line drawings will "
        "exclude gpl-to-init displacement.");
    commitNegotiationPosToOdb();
    pushNegotiationPixels();
    logger_->report("Pause after initialization.");
    debug_observer_->redrawAndPause();
  }

  // --- Part 2: Negotiation (main legalization) -------------------
  if (!illegal.empty()) {
    debugPrint(logger_,
               utl::DPL,
               "negotiation",
               1,
               "NegotiationLegalizer: negotiation pass on {} cells.",
               illegal.size());
    runNegotiation(illegal);
  }

  // Re-sync the DPL pixel grid after negotiation.  During negotiation,
  // overlapping cells share a single pixel->cell slot; when one is ripped
  // up, the other's presence is lost.  A full re-sync ensures every cell
  // is correctly painted so subsequent DRC checks (numViolations, etc.)
  // see the true placement state.
  syncAllCellsToDplGrid();
  reportRecovery();

  debugPause("Pause after negotiation pass");

  if (logger_->debugCheck(utl::DPL, "negotiation", 1)) {
    const double avgDisp = avgDisplacement();
    const int maxDisp = maxDisplacement();
    const int nViol = numViolations();
    debugPrint(
        logger_,
        utl::DPL,
        "negotiation",
        1,
        "NegotiationLegalizer: done. AvgDisp={:.2f} MaxDisp={} Violations={}.",
        avgDisp,
        maxDisp,
        nViol);
  }

  const Grid* dplGrid = dpl_grid_;
  for (const auto& cell : cells_) {
    if (cell.fixed || cell.db_inst == nullptr) {
      continue;
    }
    // Set orientation from the row so cells are properly flipped.
    odb::dbSite* site = cell.db_inst->getMaster()->getSite();
    if (site != nullptr) {
      auto orient
          = dplGrid->getSiteOrientation(GridX{cell.x}, GridY{cell.y}, site);
      if (orient.has_value()) {
        cell.db_inst->setOrient(orient.value());
      }
    }
  }

  debugPause("Pause after legalization complete.");
}

// ===========================================================================
// commitNegotiationPosToOdb – write current cell positions to ODB so the GUI
// reflects them
// ===========================================================================

void NegotiationLegalizer::commitNegotiationPosToOdb()
{
  const Grid* dplGrid = dpl_grid_;
  for (const auto& cell : cells_) {
    if (cell.fixed || cell.db_inst == nullptr) {
      continue;
    }
    const int db_x = die_xlo_ + cell.x * site_width_;
    const int db_y = die_ylo_ + dplGrid->gridYToDbu(GridY{cell.y}).v;
    cell.db_inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    cell.db_inst->setLocation(db_x, db_y);
  }
}

// ===========================================================================
// pushNegotiationPixels – send grid state to the debug observer for rendering
// ===========================================================================

void NegotiationLegalizer::pushNegotiationPixels()
{
  if (!debug_observer_) {
    return;
  }
  std::vector<NegotiationPixelState> pixels(static_cast<size_t>(grid_w_)
                                            * grid_h_);
  for (int gy = 0; gy < grid_h_; ++gy) {
    for (int gx = 0; gx < grid_w_; ++gx) {
      const NegPixel& g = gridAt(gx, gy);
      const int idx = gy * grid_w_ + gx;
      if (g.capacity == 0) {
        pixels[idx] = (g.usage > 0) ? NegotiationPixelState::kBlocked
                                    : NegotiationPixelState::kNoRow;
      } else if (g.overuse() > 0) {
        pixels[idx] = NegotiationPixelState::kOveruse;
      } else if (g.usage > 0) {
        pixels[idx] = NegotiationPixelState::kOccupied;
      } else {
        pixels[idx] = NegotiationPixelState::kFree;
      }
    }
  }
  // Overlay cells that fail PlacementDRC checks.
  if (drc_engine_ && network_) {
    for (const auto& cell : cells_) {
      if (cell.fixed) {
        continue;
      }
      Node* node = cell.node;
      if (node == nullptr) {
        continue;
      }
      if (!drc_engine_->checkDRC(
              node, GridX{cell.x}, GridY{cell.y}, node->getOrient())) {
        for (int dy = 0; dy < cell.height; ++dy) {
          for (int gx = cell.x; gx < cell.x + cell.width; ++gx) {
            const int pidx = (cell.y + dy) * grid_w_ + gx;
            if (pidx >= 0 && pidx < static_cast<int>(pixels.size())) {
              pixels[pidx] = NegotiationPixelState::kDrcViolation;
            }
          }
        }
      }
    }
  }

  const Grid* dplGrid = dpl_grid_;
  std::vector<int> row_y_dbu(grid_h_ + 1);
  for (int r = 0; r <= grid_h_; ++r) {
    row_y_dbu[r] = dplGrid->gridYToDbu(GridY{r}).v;
  }
  debug_observer_->setNegotiationPixels(
      pixels, grid_w_, grid_h_, die_xlo_, die_ylo_, site_width_, row_y_dbu);
}

void NegotiationLegalizer::debugPause(const std::string& msg)
{
  if (!debug_observer_) {
    return;
  }
  commitNegotiationPosToDpl();
  pushNegotiationPixels();
  logger_->report("{}", msg);
  debug_observer_->redrawAndPause();
  debug_observer_->clearAllDiamondSearches();
}

// ===========================================================================
// commitNegotiationPosToDpl – pass the positions to the DPL original structure
// (Node)
// ===========================================================================

void NegotiationLegalizer::commitNegotiationPosToDpl()
{
  if (!network_) {
    return;
  }
  for (const auto& cell : cells_) {
    if (cell.fixed || cell.db_inst == nullptr || cell.node == nullptr) {
      continue;
    }
    const int coreX = cell.x * site_width_;
    const int coreY = dpl_grid_->gridYToDbu(GridY{cell.y}).v;
    cell.node->setLeft(DbuX(coreX));
    cell.node->setBottom(DbuY(coreY));
    cell.node->setPlaced(true);

    // Update orientation to match the row.
    odb::dbSite* site = cell.db_inst->getMaster()->getSite();
    if (site != nullptr) {
      auto orient
          = dpl_grid_->getSiteOrientation(GridX{cell.x}, GridY{cell.y}, site);
      if (orient.has_value()) {
        cell.node->setOrient(orient.value());
      }
    }
  }
}

// ===========================================================================
// Initialisation
// ===========================================================================

bool NegotiationLegalizer::initFromDb()
{
  if (db_->getChip() == nullptr || !dpl_grid_ || !network_) {
    return false;
  }
  auto* block = db_->getChip()->getBlock();
  if (block == nullptr) {
    return false;
  }

  const Grid* dpl_grid = dpl_grid_;

  const odb::Rect core_area = dpl_grid->getCore();
  die_xlo_ = core_area.xMin();
  die_ylo_ = core_area.yMin();
  die_xhi_ = core_area.xMax();
  die_yhi_ = core_area.yMax();

  site_width_ = dpl_grid->getSiteWidth().v;
  assert(site_width_ > 0);

  // Grid dimensions from the DPL grid (accounts for actual DB rows).
  grid_w_ = dpl_grid->getRowSiteCount().v;
  grid_h_ = dpl_grid->getRowCount().v;

  // legalize() can run again on this same object, and grid_w_/grid_h_ may be
  // different next time.
  hist_seen_stamp_.assign(static_cast<size_t>(grid_w_) * grid_h_, 0);
  hist_gen_ = 0;

  // Cached, not derived per candidate: findBestLocation prices every position
  // in every active cell's window on every negotiation iteration.
  row_y_dbu_.resize(grid_h_ + 1);
  for (int gy = 0; gy <= grid_h_; ++gy) {
    row_y_dbu_[gy] = dpl_grid->gridYToDbu(GridY{gy}).v;
  }

  cells_.clear();
  cells_.reserve(block->getInsts().size());

  for (auto* db_inst : block->getInsts()) {
    const auto status = db_inst->getPlacementStatus();
    if (status == odb::dbPlacementStatus::NONE) {
      continue;
    }
    // Skip non-core-auto-placeable instances (pads, blocks, etc.) — these
    // are absent from the Opendp network so DRC/legality checks can't be
    // performed on them.  They are handled separately by setFixedGridCells().
    if (!db_inst->getMaster()->isCoreAutoPlaceable()) {
      continue;
    }

    NegCell cell;
    cell.db_inst = db_inst;
    cell.node = network_ ? network_->getNode(db_inst) : nullptr;
    // Placed macros are forced fixed in the Opendp network (DPL-0404).
    cell.fixed = status.isFixed() || (cell.node && cell.node->isFixed());

    if (cell.fixed) {
      // Cover the oriented footprint at its actual location.
      const auto footprint
          = dpl_grid->gridCovering(network_->instBBox(db_inst));
      cell.init_x = footprint.xlo.v;
      cell.init_y = footprint.ylo.v;
      cell.width = footprint.xhi.v - footprint.xlo.v;
      cell.height = footprint.yhi.v - footprint.ylo.v;
    } else {
      int db_x = 0;
      int db_y = 0;
      db_inst->getLocation(db_x, db_y);
      // Snap to grid, findBestLocation() iterates over grid positions
      cell.init_x = dpl_grid->gridRoundX(DbuX{db_x - die_xlo_}).v;
      cell.init_y = dpl_grid->gridRoundY(DbuY{db_y - die_ylo_}).v;

      // Width/height must be computed before clamping so the upper bounds
      // account for the full cell footprint (x + width <= grid_w_, etc.).
      auto* master = db_inst->getMaster();
      cell.width = std::max(
          1,
          static_cast<int>(std::round(static_cast<double>(master->getWidth())
                                      / site_width_)));
      cell.height = dpl_grid->gridHeight(master).v;

      // Clamp to valid grid range. gridRoundY can return grid_h_ when the
      // instance is near the top edge.  Use (grid_w_ - width) so the full
      // footprint stays within the grid (matches Opendp::legalPt behaviour).
      cell.init_x = std::max(0, std::min(cell.init_x, grid_w_ - cell.width));
      cell.init_y = std::max(0, std::min(cell.init_y, grid_h_ - cell.height));
    }
    cell.x = cell.init_x;
    cell.y = cell.init_y;

    debugPrint(logger_,
               utl::DPL,
               "negotiation",
               2,
               "DEBUG cell init: {} height={}",
               db_inst->getName(),
               cell.height);

    cells_.push_back(cell);
  }

  if (!options_.quiet) {
    std::map<int, int> neg_height_counts;
    for (const NegCell& c : cells_) {
      neg_height_counts[c.height]++;
    }
    logger_->info(
        utl::DPL,
        392,
        "Negotiation cell height distribution ({} unique row-count(s)):",
        neg_height_counts.size());
    for (const auto& [height, count] : neg_height_counts) {
      logger_->info(
          utl::DPL, 393, "  height {} row(s): {} cells", height, count);
    }
  }

  return true;
}

void NegotiationLegalizer::buildGrid()
{
  Grid* dplGrid = dpl_grid_;

  // Reset all pixels to default negotiation state.  Also clear any cell
  // and padding pointers (including dummy_cell_ set by groupInitPixels2 for
  // region boundaries) — fixed cells and movable cells are re-painted later
  // by syncAllCellsToDplGrid() before any DRC check runs.
  neg_pixels_.assign(static_cast<size_t>(grid_w_) * grid_h_, NegPixel{});
  dplGrid->clearPaddingReservations();
  for (int gy = 0; gy < grid_h_; ++gy) {
    for (int gx = 0; gx < grid_w_; ++gx) {
      Pixel& pixel = dplGrid->pixel(GridY{gy}, GridX{gx});
      gridAt(gx, gy).capacity = pixel.is_valid ? 1 : 0;
      pixel.cell = nullptr;
    }
  }

  // Derive per-row existence: a row "has sites" if at least one site
  // on that row has capacity > 0.
  row_has_sites_.assign(grid_h_, false);
  for (int gy = 0; gy < grid_h_; ++gy) {
    for (int gx = 0; gx < grid_w_; ++gx) {
      if (gridAt(gx, gy).capacity > 0) {
        row_has_sites_[gy] = true;
        break;
      }
    }
  }

  // Blockade each fixed cell and record its usage in one pass.  Footprint
  // only: padding is left to PlacementDRC, which knows both masters and so
  // can apply the class-pair rules that a plain capacity cannot express.
  // Block the same pixels checkPlacement checks for overlap, so an off-grid
  // fixed cell's partially covered edge sites are blocked too.  Fixed cells
  // without a Node lie outside the rows, where capacity is already 0.
  for (const NegCell& cell : cells_) {
    if (!cell.fixed || cell.node == nullptr) {
      continue;
    }
    dplGrid->visitCellPixels(
        *cell.node, /*padded=*/false, [&](Pixel* pixel, bool /*padded*/) {
          const size_t idx = dplGrid->pixelIndex(pixel);
          assert(idx < neg_pixels_.size());
          neg_pixels_[idx].capacity = 0;
          neg_pixels_[idx].usage = 1;
        });
  }
}

void NegotiationLegalizer::initFenceRegions()
{
  fences_.clear();  // Guard against double-population if legalize() is re-run.

  auto* block = db_->getChip()->getBlock();

  for (auto* region : block->getRegions()) {
    FenceRegion fr;
    fr.id = region->getId();

    const Grid* dpl_grid = dpl_grid_;
    for (auto* box : region->getBoundaries()) {
      FenceRect r;
      r.xlo = (box->xMin() - die_xlo_) / site_width_;
      r.ylo = dpl_grid->gridEndY(DbuY{box->yMin() - die_ylo_}).v;
      r.xhi = (box->xMax() - die_xlo_) / site_width_;
      r.yhi = dpl_grid->gridSnapDownY(DbuY{box->yMax() - die_ylo_}).v;
      fr.rects.push_back(r);
    }

    if (!fr.rects.empty()) {
      fences_.push_back(std::move(fr));
    }
  }

  // Map each instance to its fence region (if any).
  // Instances are assigned to regions via GROUPS in DEF, which sets
  // dbInst::group_ but NOT dbInst::region_.  We must go through the group.
  for (auto& cell : cells_) {
    if (cell.db_inst == nullptr) {
      continue;
    }
    // Try direct region first, then group-based region.
    odb::dbRegion* region = cell.db_inst->getRegion();
    if (region == nullptr) {
      auto* grp = cell.db_inst->getGroup();
      if (grp != nullptr) {
        region = grp->getRegion();
      }
    }
    if (region == nullptr) {
      continue;
    }
    const int rid = region->getId();
    for (int fi = 0; fi < static_cast<int>(fences_.size()); ++fi) {
      if (fences_[fi].id == rid) {
        cell.fence_id = fi;
        break;
      }
    }
  }
}

// ===========================================================================
// initialSnap – relocate movable cells off invalid initial
// positions and record their usage on the grid (density-aware).
// ===========================================================================

void NegotiationLegalizer::initialSnap()
{
  const Grid* dpl_grid = dpl_grid_;

  // Mirrors PlacementDRC::checkOneSiteGap against fixed cells only: the DPL
  // grid has no cells painted yet, and movable usage is added after the snap,
  // so usage > 0 here means a fixed cell. Off-grid counts as a wall, as there.
  auto occupied = [&](int gx, int gy) {
    return !gridExists(gx, gy) || gridAt(gx, gy).usage > 0;
  };
  auto oneSiteGap = [&](const NegCell& cell, int px, int py) {
    if (!options_.disallow_one_site_gaps) {
      return false;
    }
    const int left = px - 1;
    const int right = px + cell.width;
    for (int gy = py; gy < py + cell.height; ++gy) {
      if ((!occupied(left, gy) && occupied(left - 1, gy))
          || (!occupied(right, gy) && occupied(right + 1, gy))) {
        return true;
      }
    }
    return false;
  };

  // Can cell `ci` geometrically occupy (px, py)? True when the body footprint
  // is in-die, on real sites (capacity 0 = no site or fixed blockage), inside
  // the fence and leaves no one-site gap to a fixed cell. Deliberately ignores
  // row legality (site type, orientation, power), movable overlap and padding —
  // negotiation handles all of those; the snap only keeps cells off fixed
  // blockages and off-die.
  auto placeable = [&](int ci, int px, int py) -> bool {
    const NegCell& cell = cells_[ci];
    if (!inDie(px, py, cell.width, cell.height)) {
      return false;
    }
    for (int dy = 0; dy < cell.height; ++dy) {
      for (int gx = px; gx < px + cell.width; ++gx) {
        if (gridAt(gx, py + dy).capacity == 0) {
          return false;
        }
      }
    }
    return respectsFence(ci, px, py) && !oneSiteGap(cell, px, py);
  };

  for (int idx = 0; idx < static_cast<int>(cells_.size()); ++idx) {
    NegCell& cell = cells_[idx];
    if (cell.fixed) {
      continue;
    }

    if (!placeable(idx, cell.init_x, cell.init_y)) {
      debugPrint(logger_,
                 utl::DPL,
                 "negotiation",
                 1,
                 "Instance '{}' has an invalid initial position at dbu "
                 "({}, {}). Will search for the nearest valid site.",
                 cell.db_inst->getName(),
                 die_xlo_ + cell.init_x * site_width_,
                 die_ylo_ + dpl_grid->gridYToDbu(GridY{cell.init_y}).v);

      const int init_y_dbu = dpl_grid->gridYToDbu(GridY{cell.init_y}).v;
      // Farthest an in-grid site can sit from the initial position; once the
      // budget reaches it the whole grid has been covered.
      const int max_budget
          = grid_w_ * site_width_
            + std::max(init_y_dbu - dpl_grid->gridYToDbu(GridY{0}).v,
                       dpl_grid->gridYToDbu(GridY{grid_h_ - cell.height}).v
                           - init_y_dbu);

      int best_x = cell.init_x;
      int best_y = cell.init_y;
      int best_dist = std::numeric_limits<int>::max();
      bool found = false;

      for (int budget = site_width_; !found;
           budget = std::min(budget * 2, max_budget)) {
        // Rows in rings of increasing distance from init_y. `reach` is the
        // current budget, tightened by the incumbent once a hit is seen.
        for (int r = 0;; ++r) {
          const int reach = std::min(budget, best_dist);
          const int ring_rows[2] = {cell.init_y - r, cell.init_y + r};
          bool ring_in_reach = false;
          for (int s = 0; s < (r == 0 ? 1 : 2); ++s) {
            const int py = ring_rows[s];
            if (py < 0 || py + cell.height > grid_h_) {
              continue;
            }
            const int vdist
                = std::abs(dpl_grid->gridYToDbu(GridY{py}).v - init_y_dbu);
            if (vdist >= reach) {
              continue;  // this row is beyond the current reach
            }
            ring_in_reach = true;
            // Nearest placeable column on this row within the reach budget.
            // dx == 0 first, then outward (left wins ties).
            const int max_dx = (reach - vdist) / site_width_;
            for (int dx = 0; dx <= max_dx; ++dx) {
              int hit_x = -1;
              if (cell.init_x - dx >= 0
                  && placeable(idx, cell.init_x - dx, py)) {
                hit_x = cell.init_x - dx;
              } else if (dx > 0 && cell.init_x + dx + cell.width <= grid_w_
                         && placeable(idx, cell.init_x + dx, py)) {
                hit_x = cell.init_x + dx;
              }
              if (hit_x >= 0) {
                const int total = vdist + dx * site_width_;
                if (total < best_dist) {
                  best_dist = total;
                  best_x = hit_x;
                  best_y = py;
                  found = true;
                }
                break;  // nearest column on this row
              }
            }
          }
          if (!ring_in_reach) {
            break;
          }
        }
        if (budget >= max_budget) {
          break;  // whole grid covered, nothing placeable
        }
      }

      if (found) {
        cell.init_x = best_x;
        cell.init_y = best_y;
        cell.x = cell.init_x;
        cell.y = cell.init_y;
      } else {
        debugPrint(
            logger_,
            utl::DPL,
            "negotiation",
            1,
            "No placeable site found for instance '{}' near its initial "
            "position dbu ({}, {}). Diamond search covered the grid with "
            "no match. Leaving instance at its initial position; "
            "negotiation will need to legalize it.",
            cell.db_inst->getName(),
            die_xlo_ + cell.init_x * site_width_,
            die_ylo_ + dpl_grid->gridYToDbu(GridY{cell.init_y}).v);
      }
    } else if (!isValidRow(cell.y, cell, cell.x)) {
      // Shift only cell.y (keeping cell.init_y as the GP anchor) to the nearest
      // placeable hosting row so iter-0 usage reflects legal host rows.
      int target_y = row_y_dbu_[cell.y];
      if (cell.db_inst != nullptr) {
        int db_x = 0;
        int db_y = 0;
        cell.db_inst->getLocation(db_x, db_y);
        target_y = db_y - die_ylo_;
      }
      const int max_step = effectiveRowCap(cell);
      int best = cell.y;
      int best_d = std::numeric_limits<int>::max();
      for (int step : {-1, 1}) {
        for (int offset = 1; offset <= max_step; ++offset) {
          const int r = cell.y + step * offset;
          if (r < 0 || r + cell.height > grid_h_
              || !placeable(idx, cell.x, r)) {
            break;
          }
          if (isValidRow(r, cell, cell.x)) {
            const int d = std::abs(row_y_dbu_[r] - target_y);
            if (d < best_d || (d == best_d && (idx % 2) == 1)) {
              best_d = d;
              best = r;
            }
            break;
          }
        }
      }
      cell.y = best;
    }
  }

  // Record grid usage for movable cells.
  // The snap search does not read usage, so this is done after all cells are
  // placed
  for (int idx = 0; idx < static_cast<int>(cells_.size()); ++idx) {
    if (!cells_[idx].fixed) {
      addUsage(idx, 1);
    }
  }
}

// ===========================================================================
// Grid helpers for Negotiation Legalizer
// ===========================================================================

void NegotiationLegalizer::addUsage(int cell_idx, int delta)
{
  const NegCell& cell = cells_[cell_idx];
  for (int dy = 0; dy < cell.height; ++dy) {
    const int gy = cell.y + dy;
    for (int gx = cell.x; gx < cell.x + cell.width; ++gx) {
      if (gridExists(gx, gy)) {
        gridAt(gx, gy).usage += delta;
      }
    }
  }
}

// ===========================================================================
// DPL Grid synchronisation
// ===========================================================================

void NegotiationLegalizer::syncCellToDplGrid(int cell_idx)
{
  if (!dpl_grid_ || !network_) {
    return;
  }
  const NegCell& neg_cell = cells_[cell_idx];
  if (neg_cell.db_inst == nullptr) {
    return;
  }
  Node* node = neg_cell.node;
  if (node == nullptr) {
    return;
  }
  // Update the Node's position to match the NegCell so Grid operations
  // (which read Node left/bottom) see the current placement.
  node->setLeft(DbuX(neg_cell.x * site_width_));
  node->setBottom(DbuY(dpl_grid_->gridYToDbu(GridY{neg_cell.y}).v));

  // Update orientation to match the row.
  odb::dbSite* site = neg_cell.db_inst->getMaster()->getSite();
  if (site != nullptr) {
    auto orient = dpl_grid_->getSiteOrientation(
        GridX{neg_cell.x}, GridY{neg_cell.y}, site);
    if (orient.has_value()) {
      node->setOrient(orient.value());
    }
  }

  dpl_grid_->paintPixel(node, GridX{neg_cell.x}, GridY{neg_cell.y});
}

void NegotiationLegalizer::eraseCellFromDplGrid(int cell_idx)
{
  if (!dpl_grid_ || !network_) {
    return;
  }
  const NegCell& neg_cell = cells_[cell_idx];
  if (neg_cell.db_inst == nullptr) {
    return;
  }
  Node* node = neg_cell.node;
  if (node == nullptr) {
    return;
  }
  // Ensure the Node's position matches the current NegCell position so
  // erasePixel clears the correct pixels (it reads gridCoveringPadded).
  node->setLeft(DbuX(neg_cell.x * site_width_));
  node->setBottom(DbuY(dpl_grid_->gridYToDbu(GridY{neg_cell.y}).v));
  dpl_grid_->erasePixel(node);
}

void NegotiationLegalizer::syncAllCellsToDplGrid()
{
  if (!dpl_grid_ || !network_) {
    return;
  }
  const int num_cells = static_cast<int>(cells_.size());
  const int threads = effectiveThreads();
  if (threads <= 1 || num_cells < 4096 || grid_h_ < 16) {
    // Clear all movable cells from the DPL Grid first, then repaint at
    // their current positions.  Fixed cells were already painted during
    // Grid::setFixedGridCells() and should not be touched.
    for (const NegCell& neg_cell : cells_) {
      if (neg_cell.fixed || neg_cell.db_inst == nullptr) {
        continue;
      }
      Node* node = neg_cell.node;
      if (node == nullptr) {
        continue;
      }
      // Update Node position then erase whatever was previously painted.
      node->setLeft(DbuX(neg_cell.x * site_width_));
      node->setBottom(DbuY(dpl_grid_->gridYToDbu(GridY{neg_cell.y}).v));
      dpl_grid_->erasePixel(node);
    }
    for (const NegCell& neg_cell : cells_) {
      if (neg_cell.fixed || neg_cell.db_inst == nullptr) {
        continue;
      }
      Node* node = neg_cell.node;
      if (node == nullptr) {
        continue;
      }
      // Set orientation to match the row, same as syncCellToDplGrid.
      odb::dbSite* site = neg_cell.db_inst->getMaster()->getSite();
      if (site != nullptr) {
        auto orient = dpl_grid_->getSiteOrientation(
            GridX{neg_cell.x}, GridY{neg_cell.y}, site);
        if (orient.has_value()) {
          node->setOrient(orient.value());
        }
      }
      dpl_grid_->paintPixel(node, GridX{neg_cell.x}, GridY{neg_cell.y});
    }
    dpl_grid_->setFixedGridCells(*network_);
    return;
  }

#pragma omp parallel for num_threads(threads) schedule(static)
  for (int i = 0; i < num_cells; ++i) {
    const NegCell& neg_cell = cells_[i];
    if (neg_cell.fixed || neg_cell.db_inst == nullptr
        || neg_cell.node == nullptr) {
      continue;
    }
    Node* node = neg_cell.node;
    node->setLeft(DbuX(neg_cell.x * site_width_));
    node->setBottom(DbuY(row_y_dbu_[neg_cell.y]));
    odb::dbSite* site = neg_cell.db_inst->getMaster()->getSite();
    if (site != nullptr) {
      auto orient = dpl_grid_->getSiteOrientation(
          GridX{neg_cell.x}, GridY{neg_cell.y}, site);
      if (orient.has_value()) {
        node->setOrient(orient.value());
      }
    }
  }

  const Padding* padding = drc_engine_ ? drc_engine_->getPadding() : nullptr;
  const bool has_padding = padding != nullptr && padding->havePadding();
  if (has_padding) {
    dpl_grid_->ensurePaddingReservations();
  } else {
    dpl_grid_->clearPaddingReservations();
  }

  // Partition rows into disjoint bands so each thread clears and repaints its
  // band in cells_ index order without races.
  const int num_bands = std::min(threads, grid_h_);
#pragma omp parallel for num_threads(num_bands) schedule(static, 1)
  for (int b = 0; b < num_bands; ++b) {
    const int y_lo = (b * grid_h_) / num_bands;
    const int y_hi = ((b + 1) * grid_h_) / num_bands;
    for (int gy = y_lo; gy < y_hi; ++gy) {
      for (int gx = 0; gx < grid_w_; ++gx) {
        if (Pixel* p = dpl_grid_->gridPixel(GridX{gx}, GridY{gy})) {
          if (p->cell != nullptr && p->cell->getType() == Node::CELL
              && !p->cell->isFixed()) {
            p->cell = nullptr;
            p->util = 0.0f;
          }
          if (has_padding) {
            const Node* pr = dpl_grid_->paddingReservedBy(p);
            if (pr != nullptr && pr->getType() == Node::CELL
                && !pr->isFixed()) {
              dpl_grid_->setPaddingReservedBy(p, nullptr);
            }
          }
        }
      }
    }
    const int64_t band_y_lo_dbu = row_y_dbu_[y_lo];
    for (int i = 0; i < num_cells; ++i) {
      const NegCell& neg_cell = cells_[i];
      if (neg_cell.fixed || neg_cell.db_inst == nullptr
          || neg_cell.node == nullptr || neg_cell.y >= y_hi) {
        continue;
      }
      const int64_t cell_top_dbu = static_cast<int64_t>(row_y_dbu_[neg_cell.y])
                                   + neg_cell.node->getHeight().v;
      if (cell_top_dbu <= band_y_lo_dbu) {
        continue;
      }
      Node* node = neg_cell.node;
      const GridRect body = dpl_grid_->gridCovering(node);
      const GridRect padded = dpl_grid_->gridCoveringPadded(node);
      const int ry0 = std::max(y_lo, padded.ylo.v);
      const int ry1 = std::min(y_hi, padded.yhi.v);
      const int rx0 = std::max(0, padded.xlo.v);
      const int rx1 = std::min(grid_w_, padded.xhi.v);
      for (int gy = ry0; gy < ry1; ++gy) {
        for (int gx = rx0; gx < rx1; ++gx) {
          if (Pixel* p = dpl_grid_->gridPixel(GridX{gx}, GridY{gy})) {
            if (gx >= body.xlo.v && gx < body.xhi.v) {
              p->cell = node;
              p->util = 1.0f;
            } else if (has_padding) {
              dpl_grid_->setPaddingReservedBy(p, node);
            }
          }
        }
      }
    }
  }
  dpl_grid_->setFixedGridCells(*network_);
}

// ===========================================================================
// Constraint helpers
// ===========================================================================

bool NegotiationLegalizer::inDie(int x, int y, int w, int h) const
{
  return x >= 0 && y >= 0 && x + w <= grid_w_ && y + h <= grid_h_;
}

bool NegotiationLegalizer::isValidRow(int rowIdx,
                                      const NegCell& cell,
                                      int gridX) const
{
  if (rowIdx < 0 || rowIdx + cell.height > grid_h_) {
    return false;
  }
  for (int dy = 0; dy < cell.height; ++dy) {
    if (!row_has_sites_[rowIdx + dy]) {
      return false;
    }
  }
  // Mirror LegalSiteFinder::canBePlaced: the row must offer the cell's site,
  // cell master must be able to take the orientation the row requires and a
  // multi-row cell's power stack must line up across the span.
  if (cell.db_inst != nullptr && dpl_grid_ && network_ != nullptr) {
    auto* dbMaster = cell.db_inst->getMaster();
    odb::dbSite* site = dbMaster->getSite();
    if (site != nullptr) {
      const auto orient
          = dpl_grid_->getSiteOrientation(GridX{gridX}, GridY{rowIdx}, site);
      if (!orient) {
        return false;
      }
      const unsigned masterSym = DetailedOrient::getMasterSymmetry(dbMaster);
      if (!LegalSiteFinder::checkMasterSym(masterSym, orient.value())) {
        return false;
      }
    }
    Node* node = cell.node;
    if (node != nullptr && node->getMaster()->isMultiRow()
        && !site_finder_.checkRowPowerCompatible(node, GridY{rowIdx})) {
      return false;
    }
  }
  return true;
}

bool NegotiationLegalizer::isHardWall(int row, int cell_height) const
{
  if (row < 0 || row + cell_height > grid_h_) {
    return true;
  }
  for (int dy = 0; dy < cell_height; ++dy) {
    if (!row_has_sites_[row + dy]) {
      return true;
    }
  }
  return false;
}

bool NegotiationLegalizer::isRowUsable(int row, const RowProbe& probe) const
{
  if (isHardWall(row, probe.cell_height)) {
    return false;
  }
  if (probe.multi_row
      && !site_finder_.checkRowPowerCompatible(probe.node, GridY{row})) {
    return false;
  }
  if (probe.site == nullptr) {
    for (int x = probe.probe_lo; x <= probe.probe_hi; ++x) {
      if (gridAt(x, row).capacity > 0) {
        return true;
      }
    }
    return false;
  }
  for (const Grid::RowSiteSpan& span : dpl_grid_->getRowSiteSpans(GridY{row})) {
    if (span.x_lo > probe.probe_hi) {
      break;
    }
    if (span.site != probe.site
        || !LegalSiteFinder::checkMasterSym(probe.master_sym, span.orient)) {
      continue;
    }
    const int lo = std::max(probe.probe_lo, span.x_lo);
    const int hi = std::min(probe.probe_hi, span.x_hi - 1);
    for (int x = lo; x <= hi; ++x) {
      if (gridAt(x, row).capacity > 0) {
        return true;
      }
    }
  }
  return false;
}

std::vector<int> NegotiationLegalizer::verticalWindowRows(const NegCell& cell,
                                                          int seed_y,
                                                          int x_lo,
                                                          int x_hi,
                                                          int count_per_side,
                                                          int max_scan) const
{
  // A row counts toward the quota only when it can host the cell somewhere
  // inside the horizontal span: probing a single column would declare rows
  // beside a macro usable (or dead) based on one pixel.
  RowProbe probe;
  probe.probe_lo = std::max(0, x_lo);
  probe.probe_hi = std::min(grid_w_ - cell.width, x_hi);
  probe.cell_height = cell.height;
  if (cell.db_inst != nullptr && dpl_grid_ && network_ != nullptr) {
    odb::dbMaster* dbMaster = cell.db_inst->getMaster();
    probe.site = dbMaster->getSite();
    if (probe.site != nullptr) {
      probe.master_sym = DetailedOrient::getMasterSymmetry(dbMaster);
    }
    probe.node = cell.node;
    probe.multi_row
        = probe.node != nullptr && probe.node->getMaster()->isMultiRow();
  }

  // Each side walks outward collecting usable rows against its own quota
  // (`count_per_side`) and distance cap (`max_scan`). A side closes when it
  // hits a macro/off-core wall, exhausts its distance cap, or fills its
  // quota. Whatever quota a closing side could not fill — whether it was cut
  // short by a wall or ran out of steps over unusable rows (e.g. rows
  // fully covered by a macro inside the span, fences, power mismatch) — is
  // handed to the other side along with a longer distance cap
  // (`extended_cap`) to spend it in. A side that merely filled its quota is
  // reopened by a donation; a walled side cannot take one. If both sides
  // are walled short, the unspent quota is simply never used.
  const int extended_cap = std::min(2 * max_scan, options_.max_displacement_y);
  struct Side
  {
    int dir;
    int step;
    int quota;
    int cap;
    bool closed;
    bool walled;  // closed at a wall or distance cap: cannot take donations
    std::vector<int> found;
  };
  Side below{+1, 0, count_per_side, max_scan, false, false, {}};
  Side above{-1, 0, count_per_side, max_scan, false, false, {}};

  auto close = [&](Side& self, Side& other) {
    self.closed = true;
    self.walled = true;
    if (!options_.disable_window_extension && self.quota > 0 && !other.walled) {
      other.quota += self.quota;
      other.cap = extended_cap;
      other.closed = false;  // reopen if it had merely filled its quota
      self.quota = 0;
    }
  };
  auto stepSide = [&](Side& self, Side& other) {
    if (self.closed) {
      return;
    }
    if (self.quota == 0) {
      self.closed = true;  // quota filled; a later donation may reopen us
      return;
    }
    if (self.step >= self.cap
        || isHardWall(seed_y + self.dir * (self.step + 1), cell.height)) {
      close(self, other);
      return;
    }
    const int r = seed_y + self.dir * ++self.step;
    if (isRowUsable(r, probe)) {
      self.found.push_back(r);
      --self.quota;
    }
  };

  while (!below.closed || !above.closed) {
    stepSide(below, above);
    stepSide(above, below);
  }

  std::vector<int> rows;
  rows.reserve(below.found.size() + above.found.size() + 1);
  if (isRowUsable(seed_y, probe)) {
    rows.push_back(seed_y);
  }
  rows.insert(rows.end(), below.found.begin(), below.found.end());
  rows.insert(rows.end(), above.found.begin(), above.found.end());
  return rows;
}

bool NegotiationLegalizer::respectsFence(int cell_idx, int x, int y) const
{
  const NegCell& cell = cells_[cell_idx];
  if (cell.fence_id < 0) {
    // Default region: must not overlap any named fence.
    for (const auto& fence : fences_) {
      if (fence.contains(x, y, cell.width, cell.height)) {
        return false;
      }
    }
    return true;
  }
  return fences_[cell.fence_id].contains(x, y, cell.width, cell.height);
}

bool NegotiationLegalizer::isCellLegal(int cell_idx) const
{
  const NegCell& cell = cells_[cell_idx];
  if (!inDie(cell.x, cell.y, cell.width, cell.height)) {
    return false;
  }
  if (!isValidRow(cell.y, cell, cell.x)) {
    return false;
  }
  if (!respectsFence(cell_idx, cell.x, cell.y)) {
    return false;
  }

  for (int dy = 0; dy < cell.height; ++dy) {
    for (int gx = cell.x; gx < cell.x + cell.width; ++gx) {
      const NegPixel& g = gridAt(gx, cell.y + dy);
      if (g.capacity == 0 || g.overuse() > 0) {
        return false;
      }
    }
  }

  // Check placement DRCs (edge spacing, blocked layers, padding, one-site
  // gaps, and fixed supply vias) using the DPL Grid.
  if (drc_engine_ && network_) {
    Node* node = cell.node;
    if (node != nullptr
        && !drc_engine_->checkDRC(
            node, GridX{cell.x}, GridY{cell.y}, node->getOrient())) {
      return false;
    }
  } else {
    logger_->report("DRC objects not available!");
    return false;
  }
  return true;
}

// ===========================================================================
// Metrics
// ===========================================================================

double NegotiationLegalizer::avgDisplacement() const
{
  double sum = 0.0;
  int count = 0;
  for (const auto& cell : cells_) {
    if (!cell.fixed) {
      sum += displacementInSites(cell, cell.x, cell.y);
      ++count;
    }
  }
  return count > 0 ? sum / count : 0.0;
}

int NegotiationLegalizer::maxDisplacement() const
{
  int mx = 0;
  for (const auto& cell : cells_) {
    if (!cell.fixed) {
      mx = std::max(mx, displacementInSites(cell, cell.x, cell.y));
    }
  }
  return mx;
}

void NegotiationLegalizer::initDirtyLegality(std::vector<int>& illegal)
{
  syncAllCellsToDplGrid();
  dirty_tiles_w_ = grid_w_ / kDirtyTileSize + 1;
  dirty_tile_gen_.assign(
      static_cast<size_t>(dirty_tiles_w_) * (grid_h_ / kDirtyTileSize + 1), 0);
  dirty_gen_ = 1;

  int max_left_pad = 0;
  int max_right_pad = 0;
  const Padding* padding = drc_engine_ ? drc_engine_->getPadding() : nullptr;
  const bool check_padding = padding != nullptr && padding->havePadding();

  const int num_cells = static_cast<int>(cells_.size());
  if (check_padding) {
    for (int i = 0; i < num_cells; ++i) {
      if (const Node* node = cells_[i].node) {
        max_left_pad = std::max(max_left_pad, padding->padLeft(node).v);
        max_right_pad = std::max(max_right_pad, padding->padRight(node).v);
      }
    }
  }
  const int threads = effectiveThreads();
  const bool parallel = threads > 1 && num_cells >= 1024;
  if (parallel && drc_engine_ != nullptr) {
    drc_engine_->setDeferSupplyWarnings(true);
  }
#pragma omp parallel for num_threads(threads) if (parallel) schedule(guided, 64)
  for (int i = 0; i < num_cells; ++i) {
    if (!cells_[i].fixed) {
      cells_[i].legal = isCellLegal(i);
      cells_[i].legal_gen = dirty_gen_;
    }
  }
  if (parallel && drc_engine_ != nullptr) {
    drc_engine_->setDeferSupplyWarnings(false);
  }
  for (int i = 0; i < num_cells; ++i) {
    if (!cells_[i].fixed && !cells_[i].legal) {
      illegal.push_back(i);
    }
  }

  max_pad_ = std::max({kMinGapHalo, max_left_pad, max_right_pad});
  const int pad_halo = std::max(kMinGapHalo, max_left_pad + max_right_pad + 1);
  const int spc = drc_engine_ ? drc_engine_->getMaxSpacing() : 0;
  drc_halo_x_ = pad_halo + (spc > 0 ? spc / site_width_ + 3 : 0);
  drc_halo_dbu_y_ = spc > 0 ? spc + 1 : 0;
}

void NegotiationLegalizer::markFootprintDirty(const int cell_idx,
                                              const int x,
                                              const int y)
{
  const NegCell& c = cells_[cell_idx];
  const Grid* g = dpl_grid_;
  const int y0 = drc_halo_dbu_y_ > 0
                     ? g->gridSnapDownY(DbuY{row_y_dbu_[y] - drc_halo_dbu_y_}).v
                     : y;
  const int y1
      = drc_halo_dbu_y_ > 0
            ? g->gridEndY(DbuY{row_y_dbu_[y + c.height] + drc_halo_dbu_y_}).v
            : y + c.height;
  // Symmetric [x - drc_halo_x_, x + c.width - 1 + drc_halo_x_] bounds around
  // the cell's inclusive [x, x + c.width - 1] site span.
  const int tx_hi
      = std::min(grid_w_ - 1, x + c.width - 1 + drc_halo_x_) / kDirtyTileSize;
  const int ty_hi = std::min(grid_h_ - 1, y1 + 2) / kDirtyTileSize;
  for (int ty = std::max(0, y0 - 2) / kDirtyTileSize; ty <= ty_hi; ++ty) {
    for (int tx = std::max(0, x - drc_halo_x_) / kDirtyTileSize; tx <= tx_hi;
         ++tx) {
      dirty_tile_gen_[ty * dirty_tiles_w_ + tx] = dirty_gen_;
    }
  }
}

bool NegotiationLegalizer::isCellDirty(const int cell_idx) const
{
  const NegCell& c = cells_[cell_idx];
  if (c.legal_gen == 0) {
    return true;
  }
  const int tx_hi
      = std::clamp(c.x + c.width - 1, 0, grid_w_ - 1) / kDirtyTileSize;
  const int ty_hi
      = std::clamp(c.y + c.height - 1, 0, grid_h_ - 1) / kDirtyTileSize;
  for (int ty = std::clamp(c.y, 0, grid_h_ - 1) / kDirtyTileSize; ty <= ty_hi;
       ++ty) {
    for (int tx = std::clamp(c.x, 0, grid_w_ - 1) / kDirtyTileSize; tx <= tx_hi;
         ++tx) {
      if (dirty_tile_gen_[ty * dirty_tiles_w_ + tx] >= c.legal_gen) {
        return true;
      }
    }
  }
  return false;
}

void NegotiationLegalizer::resyncAndRefreshLegality()
{
  syncAllCellsToDplGrid();
  refreshDirtyCellLegality();
}

void NegotiationLegalizer::refreshDirtyCellLegality()
{
  const uint32_t gen = ++dirty_gen_;
  const int num_cells = static_cast<int>(cells_.size());
  const int threads = effectiveThreads();
  const bool parallel = threads > 1 && num_cells >= 1024;
  if (parallel && drc_engine_ != nullptr) {
    drc_engine_->setDeferSupplyWarnings(true);
  }
#pragma omp parallel for num_threads(threads) if (parallel) schedule(guided, 64)
  for (int i = 0; i < num_cells; ++i) {
    if (!cells_[i].fixed && isCellDirty(i)) {
      cells_[i].legal = isCellLegal(i);
      cells_[i].legal_gen = gen;
    }
  }
  if (parallel && drc_engine_ != nullptr) {
    drc_engine_->setDeferSupplyWarnings(false);
  }
  if (logger_->debugCheck(utl::DPL, "negotiation_check", 1)) {
    for (int i = 0; std::cmp_less(i, cells_.size()); ++i) {
      if (cells_[i].fixed) {
        continue;
      }
      const bool actual = isCellLegal(i);
      if (cells_[i].legal != actual) {
        logger_->error(
            utl::DPL,
            704,
            "Dirty-tile legality cache mismatch for cell {} at ({}, {}): "
            "cached={}, actual={}.",
            cells_[i].db_inst ? cells_[i].db_inst->getName() : "<unknown>",
            cells_[i].x,
            cells_[i].y,
            cells_[i].legal,
            actual);
      }
    }
  }
}

int NegotiationLegalizer::numViolations() const
{
  int count = 0;
  for (int i = 0; std::cmp_less(i, cells_.size()); ++i) {
    if (!cells_[i].fixed && !isCellLegal(i)) {
      ++count;
    }
  }
  return count;
}

NegotiationStats NegotiationLegalizer::stats() const
{
  return NegotiationStats{
      .total_moves = total_moves_,
      .phase1_iterations = phase1_iterations_,
      .phase2_iterations = phase2_iterations_,
      .converge_phase = convergePhase(),
      .diamond_recoveries = diamond_recoveries_,
      .finish = finishDescription(),
  };
}

int NegotiationLegalizer::convergePhase() const
{
  switch (finish_) {
    case Finish::kNotRun:
      return 0;
    case Finish::kPhase1Converged:
      return 1;
    case Finish::kPhase2Converged:
      return 2;
    case Finish::kPhase2Recovery:
    case Finish::kPhase2IterLimit:
      return -1;
  }
  return -1;
}

std::string NegotiationLegalizer::finishDescription() const
{
  switch (finish_) {
    case Finish::kNotRun:
      return "not run (no illegal cells)";
    case Finish::kPhase1Converged:
      return "phase 1 (converged)";
    case Finish::kPhase2Converged:
      return "phase 2 (converged)";
    case Finish::kPhase2Recovery:
      return "phase 2 (stalled, diamond search recovery)";
    case Finish::kPhase2IterLimit:
      return "phase 2 (iteration limit)";
  }
  return "unknown";
}

std::vector<Node*> NegotiationLegalizer::getIllegalNodes() const
{
  std::vector<Node*> illegal;
  if (!network_) {
    return illegal;
  }
  const int num_cells = static_cast<int>(cells_.size());
  const int threads = effectiveThreads();
  const bool parallel = threads > 1 && num_cells >= 1024;
  std::vector<uint8_t> is_illegal(num_cells, 0);
  if (parallel && drc_engine_ != nullptr) {
    drc_engine_->setDeferSupplyWarnings(true);
  }
#pragma omp parallel for num_threads(threads) if (parallel) schedule(guided, 64)
  for (int i = 0; i < num_cells; ++i) {
    if (!cells_[i].fixed && cells_[i].node != nullptr && !isCellLegal(i)) {
      is_illegal[i] = 1;
    }
  }
  if (parallel && drc_engine_ != nullptr) {
    drc_engine_->setDeferSupplyWarnings(false);
  }
  for (int i = 0; i < num_cells; ++i) {
    if (is_illegal[i] != 0) {
      illegal.push_back(cells_[i].node);
    }
  }
  return illegal;
}

}  // namespace dpl

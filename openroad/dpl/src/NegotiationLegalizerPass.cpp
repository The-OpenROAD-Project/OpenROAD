// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2026, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <ranges>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "NegotiationLegalizer.h"
#include "PlacementDRC.h"
#include "dpl/Opendp.h"
#include "fmt/format.h"
#include "graphics/DplObserver.h"
#include "infrastructure/Coordinates.h"
#include "infrastructure/Grid.h"
#include "infrastructure/Objects.h"
#include "infrastructure/network.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace dpl {

// ===========================================================================
// printStuckSummary – shared formatter for per-iter and run-wide tallies
// ===========================================================================

void NegotiationLegalizer::printStuckSummary(
    const char* label,
    int no_cand_count,
    int same_pos_count,
    const std::unordered_map<int, int>& no_cand_by_height,
    const std::unordered_map<int, int>& same_pos_by_height) const
{
  if (no_cand_count == 0 && same_pos_count == 0) {
    return;
  }
  if (!logger_->debugCheck(utl::DPL, "negotiation", 1)) {
    return;
  }
  debugPrint(logger_,
             utl::DPL,
             "negotiation",
             1,
             "{} | no-valid-site {} | kept-at-current-position {}.",
             label,
             no_cand_count,
             same_pos_count);
  auto print_by_height
      = [&](const char* sub_label, const std::unordered_map<int, int>& m) {
          if (m.empty()) {
            return;
          }
          std::vector<std::pair<int, int>> entries(m.begin(), m.end());
          std::ranges::sort(entries, [](const auto& a, const auto& b) {
            return a.first < b.first;
          });
          for (const auto& [h, n] : entries) {
            debugPrint(logger_,
                       utl::DPL,
                       "negotiation",
                       1,
                       "  {} | height={} | {} occurrences.",
                       sub_label,
                       h,
                       n);
          }
        };
  print_by_height("no-valid-site:", no_cand_by_height);
  print_by_height("kept-at-current-position", same_pos_by_height);
}

// ===========================================================================
// runNegotiation – top-level negotiation driver
// ===========================================================================

void NegotiationLegalizer::runNegotiation(const std::vector<int>& illegalCells)
{
  // Reset stuck-cell tallies for this negotiation run.
  stuck_no_candidate_count_ = 0;
  stuck_same_pos_count_ = 0;
  stuck_no_candidate_by_height_.clear();
  stuck_same_pos_by_height_.clear();

  // Reset convergence stats for this negotiation run.
  phase1_iterations_ = 0;
  phase2_iterations_ = 0;
  diamond_recoveries_ = 0;
  finish_ = Finish::kNotRun;

  // Seed with illegal cells and all movable neighbors within the search
  // window so the loop can create space organically.
  std::unordered_set<int> active_set(illegalCells.begin(), illegalCells.end());

  // Build a spatial index once: bucket movable cells by their bottom row (y),
  // each bucket sorted by x.  Each seed then only scans the few rows in its
  // y-window and binary-searches the x-range, so the total cost is proportional
  // to the number of cells actually inside the search windows.
  std::vector<std::vector<std::pair<int, int>>> row_buckets(grid_h_);
  for (int i = 0; std::cmp_less(i, cells_.size()); ++i) {
    const NegCell& nb = cells_[i];
    if (nb.fixed || nb.y < 0 || nb.y >= grid_h_ || active_set.contains(i)) {
      continue;
    }
    row_buckets[nb.y].emplace_back(nb.x, i);
  }
  for (auto& bucket : row_buckets) {
    std::ranges::sort(bucket);
  }

  for (int idx : illegalCells) {
    const NegCell& seed = cells_[idx];
    const int site_window = effectiveSiteWindow(seed);
    const int row_cap = effectiveRowCap(seed);
    const int xlo = seed.x - site_window;
    const int xhi = seed.x + seed.width + site_window;
    const int ylo = std::max(0, seed.y - row_cap);
    const int yhi = std::min(grid_h_ - 1, seed.y + seed.height + row_cap);

    for (int yy = ylo; yy <= yhi; ++yy) {
      const auto& bucket = row_buckets[yy];
      auto it = std::ranges::lower_bound(  // NOLINT(misc-include-cleaner)
          bucket,
          xlo,
          {},
          [](const auto& p) { return p.first; });
      for (; it != bucket.end() && it->first <= xhi; ++it) {
        active_set.insert(it->second);
      }
    }
  }

  std::vector<int> active(active_set.begin(), active_set.end());

  debugPause("Pause before negotiation phase 1.");

  // Phase 1 – all active cells rip-up every iteration (isolation point = 0).
  debugPrint(logger_,
             utl::DPL,
             "negotiation",
             1,
             "Negotiation phase 1: {} active cells, {} iterations.",
             active.size(),
             options_.max_iter_neg);

  if (!options_.quiet) {
    logger_->report("          |      Total |  Illegal |  Illegal");
    logger_->report("Iteration | Violations |    Cells |    Sites");
    logger_->report("---------------------------------------------");
  }

  auto print_last_if_needed = [&]() {
    if (!options_.quiet && last_iter_ >= 0
        && last_iter_ != last_printed_iter_) {
      logger_->report("{:>9} | {:>10} | {:>9} | {:>9}",
                      last_iter_,
                      last_violations_,
                      last_illegal_cells_,
                      last_illegal_sites_);
      last_printed_iter_ = last_iter_;
    }
  };

  int prev_violations = -1;
  int stall_count = 0;
  // True once the violation count has repeated for 3 consecutive iterations.
  auto is_stalled = [&](const int violations) {
    stall_count = (violations == prev_violations) ? stall_count + 1 : 0;
    prev_violations = violations;
    return stall_count == 3;
  };
  auto recover_stall = [&](const int phase, const int violations) {
    print_last_if_needed();
    sortByNegotiationOrder(active);
    const std::vector<int> illegal_cells = collectIllegalCells(active);
    logger_->warn(utl::DPL,
                  700,
                  "Negotiation phase {}: violations stuck at {} for 3 "
                  "consecutive iterations. Using diamond search for {} "
                  "remaining illegal cells.",
                  phase,
                  violations,
                  illegal_cells.size());
    diamondRecovery(illegal_cells);
  };

  for (int iter = 0; iter < options_.max_iter_neg; ++iter) {
    const bool print_row = shouldPrintIteration(iter);
    const int phase_1_violations
        = negotiationIter(active, iter, /*updateHistory=*/true, print_row);
    phase1_iterations_ = iter + 1;
    if (print_row) {
      last_printed_iter_ = iter;
    }
    if (phase_1_violations == 0) {
      finish_ = Finish::kPhase1Converged;
      print_last_if_needed();
      if (!options_.quiet) {
        logger_->report("Negotiation phase 1 converged at iteration {}.", iter);
      }
      printStuckSummary("Total stuck cells summary",
                        stuck_no_candidate_count_,
                        stuck_same_pos_count_,
                        stuck_no_candidate_by_height_,
                        stuck_same_pos_by_height_);
      debugPause("Pause after convergence at phase 1.");
      return;
    }
    if (is_stalled(phase_1_violations)) {
      recover_stall(1, phase_1_violations);
      break;
    }
  }
  print_last_if_needed();

  debugPause("Pause before negotiation phase 2.");

  if (debug_observer_) {
    debug_observer_->addNegotiationPhase2Marker(options_.max_iter_neg);
  }

  // Phase 2 – isolation point active: skip already-legal cells.
  if (!options_.quiet) {
    logger_->report(
        "Negotiation phase 2: isolation point active, {} iterations.",
        kMaxIterNeg2);
  }

  prev_violations = -1;
  stall_count = 0;
  for (int iter = 0; iter < kMaxIterNeg2; ++iter) {
    const int actual_iter = iter + options_.max_iter_neg;
    const bool print_row = shouldPrintIteration(actual_iter);
    const int phase_2_violations = negotiationIter(
        active, actual_iter, /*updateHistory=*/true, print_row);
    phase2_iterations_ = iter + 1;
    if (print_row) {
      last_printed_iter_ = actual_iter;
    }
    if (phase_2_violations == 0) {
      finish_ = Finish::kPhase2Converged;
      print_last_if_needed();
      if (!options_.quiet) {
        logger_->report("Negotiation phase 2 converged at iteration {}.", iter);
      }
      printStuckSummary("negotiation totals",
                        stuck_no_candidate_count_,
                        stuck_same_pos_count_,
                        stuck_no_candidate_by_height_,
                        stuck_same_pos_by_height_);
      debugPause("Pause after convergence at phase 2.");
      return;
    }
    if (is_stalled(phase_2_violations)) {
      finish_ = Finish::kPhase2Recovery;
      recover_stall(2, phase_2_violations);
      break;
    }
  }
  print_last_if_needed();

  if (finish_ != Finish::kPhase2Recovery) {
    finish_ = Finish::kPhase2IterLimit;
    sortByNegotiationOrder(active);
    const std::vector<int> illegal_cells = collectIllegalCells(active);
    logger_->warn(utl::DPL,
                  703,
                  "Negotiation phase 2: iteration limit {} reached. Using "
                  "diamond search for {} remaining illegal cells.",
                  kMaxIterNeg2,
                  illegal_cells.size());
    diamondRecovery(illegal_cells);
  }

  // Non-convergence is reported by the caller (Opendp::detailedPlacement)
  // via numViolations(), which avoids registering a message ID in this file.
  debugPrint(logger_,
             utl::DPL,
             "negotiation",
             1,
             "Negotiation did not fully converge. Remaining violations: {}.",
             numViolations());
  printStuckSummary("negotiation totals",
                    stuck_no_candidate_count_,
                    stuck_same_pos_count_,
                    stuck_no_candidate_by_height_,
                    stuck_same_pos_by_height_);
  debugPause("Pause after non-convergence at negotiation phases 1 and 2.");
}

// ===========================================================================
// negotiationIter – one full rip-up/replace sweep over activeCells
// ===========================================================================

int NegotiationLegalizer::negotiationIter(std::vector<int>& activeCells,
                                          int iter,
                                          bool updateHistory,
                                          bool print_row)
{
  if (debug_observer_) {
    debug_observer_->clearNegotiationSearchWindows();
    debug_observer_->clearCurrentIterMovers();
  }

  current_iter_ = iter;

  // Reset per-iteration stuck-cell tallies.
  stuck_no_candidate_count_iter_ = 0;
  stuck_same_pos_count_iter_ = 0;
  stuck_no_candidate_by_height_iter_.clear();
  stuck_same_pos_by_height_iter_.clear();

  int moves_count = 0;
  sortByNegotiationOrder(activeCells);

  // Parallel speculation requires findBestLocation to stay read-only, which
  // holds when debug_observer_ is null and debug level < 2 (the mutable
  // stuck_* counters are gated on debug level 2).
  const bool run_parallel = effectiveThreads() > 1 && !debug_observer_
                            && !logger_->debugCheck(utl::DPL, "negotiation", 2)
                            && activeCells.size() >= 64;
  if (run_parallel) {
    moves_count = negotiationIterParallel(activeCells, iter);
  } else {
    for (int idx : activeCells) {
      if (!tryMoveCellSerial(idx, iter)) {
        continue;
      }
      moves_count++;
      debugPrint(logger_,
                 utl::DPL,
                 "negotiation",
                 2,
                 "Negotiation iter {}, cell {}, moves {}, best location {}, {}",
                 iter,
                 cells_[idx].db_inst->getName(),
                 moves_count,
                 cells_[idx].x,
                 cells_[idx].y);
    }
  }

  // Re-sync the DPL pixel grid before checking violations.  During the
  // rip-up/place loop above, overlapping cells can lose their pixel->cell
  // entry when a co-located cell is ripped up, leaving bystander cells
  // invisible to DRC checks.  A full re-sync restores every cell so the
  // violation scan below is accurate.
  if (moves_count > 0) {
    resyncAndRefreshLegality();
  }

  // Count remaining violations (grid overuse) AND DRC violations.
  // Both must reach zero for the negotiation to converge.
  // Also detect any non-active cells that have become DRC-illegal
  // (e.g. a move created a one-site gap with a neighbor outside the
  // active set) and pull them in so the negotiation can fix them.
  int totalViolations = 0;
  int illegalCellCount = 0;
  int illegalSiteCount = 0;
  for (int idx : activeCells) {
    if (cells_[idx].fixed || cells_[idx].legal) {
      continue;
    }
    const NegCell& cell = cells_[idx];
    const int xBegin = cell.x;
    const int xEnd = cell.x + cell.width;
    for (int dy = 0; dy < cell.height; ++dy) {
      for (int gx = xBegin; gx < xEnd; ++gx) {
        if (gridExists(gx, cell.y + dy)) {
          const int overuse = gridAt(gx, cell.y + dy).overuse();
          totalViolations += overuse;
          if (overuse > 0) {
            ++illegalSiteCount;
          }
        }
      }
    }
    if (!cell.legal) {
      ++totalViolations;
      ++illegalCellCount;
    }
  }

  // Scan all movable cells for newly-created DRC violations outside the
  // current active set.  This handles cases where a move in the active
  // set created a one-site gap (or other DRC issue) with a bystander.
  std::vector<char> is_active(cells_.size(), 0);
  for (int idx : activeCells) {
    is_active[idx] = 1;
  }
  for (int i = 0; i < static_cast<int>(cells_.size()); ++i) {
    if (cells_[i].fixed || is_active[i]) {
      continue;
    }
    if (!cells_[i].legal) {
      activeCells.push_back(i);
      ++totalViolations;
      ++illegalCellCount;
    }
  }

  if (totalViolations > 0 && updateHistory) {
    updateHistoryCosts(activeCells);
    updateDrcHistoryCosts(activeCells);
  }

  last_iter_ = iter;
  last_violations_ = totalViolations;
  last_illegal_cells_ = illegalCellCount;
  last_illegal_sites_ = illegalSiteCount;

  const std::string iter_label
      = "-> Stuck cells summary | iter " + std::to_string(iter);
  printStuckSummary(iter_label.c_str(),
                    stuck_no_candidate_count_iter_,
                    stuck_same_pos_count_iter_,
                    stuck_no_candidate_by_height_iter_,
                    stuck_same_pos_by_height_iter_);

  if (print_row) {
    logger_->report("{:>9} | {:>10} | {:>9} | {:>9}",
                    iter,
                    totalViolations,
                    illegalCellCount,
                    illegalSiteCount);
  }
  if (debug_observer_) {
    debug_observer_->addNegotiationViolationsPoint(
        iter, totalViolations, illegalCellCount, illegalSiteCount);
  }
  if (options_.iterative_debug && debug_observer_
      && iter >= options_.debug_start
      && ((iter - options_.debug_start) % options_.debug_interval == 0)) {
    commitNegotiationPosToDpl();
    pushNegotiationPixels();
    logger_->report("Pause after negotiation iteration {}.", iter);
    debug_observer_->redrawAndPause();
  }
  total_moves_ += moves_count;
  return totalViolations;
}

// ===========================================================================
// ripUp / place and speculative parallel iteration
// ===========================================================================

int NegotiationLegalizer::cellEndY(const NegCell& cell, const int y) const
{
  int y_end = y + cell.height;
  if (cell.node != nullptr && y >= 0 && y < grid_h_) {
    y_end = std::max(
        y_end,
        dpl_grid_->gridEndY(DbuY{row_y_dbu_[y] + cell.node->getHeight().v}).v);
  }
  return std::min(grid_h_, y_end);
}

bool NegotiationLegalizer::tryMoveCellSerial(const int cell_idx, const int iter)
{
  if (cells_[cell_idx].fixed
      || (iter >= kIsolationPt
          && (isCellDirty(cell_idx) ? isCellLegal(cell_idx)
                                    : cells_[cell_idx].legal))) {
    return false;
  }
  ripUp(cell_idx);
  const auto [bx, by] = findBestLocation(cell_idx, iter);
  place(cell_idx, bx, by);
  return true;
}

int NegotiationLegalizer::negotiationIterParallel(
    const std::vector<int>& activeCells,
    const int iter)
{
  const int threads = effectiveThreads();
  if (commit_tile_stamp_.size() != dirty_tile_gen_.size()) {
    commit_tile_stamp_.assign(dirty_tile_gen_.size(), 0);
    commit_stamp_ = 0;
  }
  struct TileBox
  {
    int tx0{0};
    int ty0{0};
    int tx1{-1};
    int ty1{-1};
  };
  struct SpecResult
  {
    int bx{0};
    int by{0};
    TileBox box;
    bool skip{true};
  };

  auto compute_read_box
      = [&](const NegCell& cell, const ReadBounds* rb) -> TileBox {
    int x_min = cell.x;
    int x_max = cell.x + cell.width - 1;
    int y_min = cell.y;
    int y_max = cellEndY(cell, cell.y) - 1;
    if (rb != nullptr && rb->x_max >= rb->x_min) {
      x_min = std::min(x_min, rb->x_min);
      x_max = std::max(x_max, rb->x_max);
      y_min = std::min(y_min, rb->y_min);
      y_max = std::max(y_max, rb->y_max);
    }
    const int x0 = std::clamp(x_min - drc_halo_x_, 0, grid_w_ - 1);
    const int x1 = std::clamp(x_max + drc_halo_x_, 0, grid_w_ - 1);
    const int y_lo = std::clamp(y_min, 0, grid_h_ - 1);
    const int y_hi = std::clamp(y_max + 1, 0, grid_h_);
    const int y0
        = drc_halo_dbu_y_ > 0
              ? dpl_grid_
                    ->gridSnapDownY(DbuY{row_y_dbu_[y_lo] - drc_halo_dbu_y_})
                    .v
              : y_lo;
    const int y1
        = drc_halo_dbu_y_ > 0
              ? dpl_grid_->gridEndY(DbuY{row_y_dbu_[y_hi] + drc_halo_dbu_y_}).v
              : y_hi;
    return {
        .tx0 = x0 / kDirtyTileSize,
        .ty0 = std::max(0, y0 - 3) / kDirtyTileSize,
        .tx1 = x1 / kDirtyTileSize,
        .ty1 = std::min(grid_h_ - 1, y1 + 3) / kDirtyTileSize,
    };
  };

  auto stamp_footprint = [&](const int cell_idx, const int x, const int y) {
    const NegCell& c = cells_[cell_idx];
    const int tx0 = std::max(0, x - max_pad_) / kDirtyTileSize;
    const int tx1
        = std::min(grid_w_ - 1, x + c.width - 1 + max_pad_) / kDirtyTileSize;
    const int ty0 = std::max(0, y) / kDirtyTileSize;
    const int ty1 = std::min(grid_h_ - 1, cellEndY(c, y)) / kDirtyTileSize;
    for (int ty = ty0; ty <= ty1; ++ty) {
      const int row_off = ty * dirty_tiles_w_;
      for (int tx = tx0; tx <= tx1; ++tx) {
        commit_tile_stamp_[row_off + tx] = commit_stamp_;
      }
    }
  };

  auto has_conflict = [&](const TileBox& box) {
    for (int ty = box.ty0; ty <= box.ty1; ++ty) {
      const int row_off = ty * dirty_tiles_w_;
      for (int tx = box.tx0; tx <= box.tx1; ++tx) {
        if (commit_tile_stamp_[row_off + tx] == commit_stamp_) {
          return true;
        }
      }
    }
    return false;
  };

  constexpr int kChunkSize = 256;
  constexpr int kMinParallelChunk = 8;
  std::vector<SpecResult> results(kChunkSize);
  const int n = static_cast<int>(activeCells.size());
  const bool check_dirty = iter >= kIsolationPt;
  int moves = 0;

  for (int pos = 0; pos < n;) {
    if (check_dirty) {
      while (pos < n
             && (cells_[activeCells[pos]].fixed
                 || (!isCellDirty(activeCells[pos])
                     && cells_[activeCells[pos]].legal))) {
        ++pos;
      }
      if (pos >= n) {
        break;
      }
    }
    const int stop = std::min(n, pos + kChunkSize);
    const int len = stop - pos;
    int active = 0;
    for (int k = 0; k < len; ++k) {
      const int cidx = activeCells[pos + k];
      if (!cells_[cidx].fixed
          && (!check_dirty || isCellDirty(cidx) || !cells_[cidx].legal)) {
        ++active;
      }
    }
    if (active < kMinParallelChunk) {
      for (int k = 0; k < len; ++k) {
        moves += tryMoveCellSerial(activeCells[pos + k], iter) ? 1 : 0;
      }
      pos = stop;
      continue;
    }

    const int pthreads = std::min(threads, std::max(1, active / 2));
    const bool defer_warnings = pthreads > 1 && drc_engine_ != nullptr;
    if (defer_warnings) {
      drc_engine_->setDeferSupplyWarnings(true);
    }
#pragma omp parallel for num_threads(pthreads) if (pthreads > 1) \
    schedule(guided, 4)
    for (int k = 0; k < len; ++k) {
      const int idx = activeCells[pos + k];
      const NegCell& c = cells_[idx];
      SpecResult& r = results[k];
      if (c.fixed) {
        r = SpecResult{};
        continue;
      }
      r.skip = check_dirty && (isCellDirty(idx) ? isCellLegal(idx) : c.legal);
      ReadBounds rb;
      if (!r.skip) {
        std::tie(r.bx, r.by) = findBestLocation(idx, iter, &rb, true);
      }
      r.box = compute_read_box(c, r.skip ? nullptr : &rb);
    }
    if (defer_warnings) {
      drc_engine_->setDeferSupplyWarnings(false);
    }

    if (++commit_stamp_ == 0) {
      std::ranges::fill(commit_tile_stamp_, 0);
      commit_stamp_ = 1;
    }
    for (int k = 0; k < len; ++k) {
      const int idx = activeCells[pos + k];
      if (cells_[idx].fixed) {
        continue;
      }
      const SpecResult& r = results[k];
      const int old_x = cells_[idx].x;
      const int old_y = cells_[idx].y;
      bool moved = false;
      if (has_conflict(r.box)) {
        moved = tryMoveCellSerial(idx, iter);
      } else if (!r.skip) {
        ripUp(idx);
        place(idx, r.bx, r.by);
        moved = true;
      }
      if (moved) {
        ++moves;
        stamp_footprint(idx, old_x, old_y);
        if (cells_[idx].x != old_x || cells_[idx].y != old_y) {
          stamp_footprint(idx, cells_[idx].x, cells_[idx].y);
        }
      }
    }
    pos = stop;
  }
  return moves;
}

void NegotiationLegalizer::ripUp(int cell_idx)
{
  eraseCellFromDplGrid(cell_idx);
  addUsage(cell_idx, -1);
}

void NegotiationLegalizer::place(int cell_idx, int x, int y)
{
  const int old_x = cells_[cell_idx].x;
  const int old_y = cells_[cell_idx].y;
  const bool did_move = (x != old_x || y != old_y);
  cells_[cell_idx].x = x;
  cells_[cell_idx].y = y;
  addUsage(cell_idx, 1);
  syncCellToDplGrid(cell_idx);
  markFootprintDirty(cell_idx, old_x, old_y);
  if (did_move) {
    markFootprintDirty(cell_idx, x, y);
  }
  cells_[cell_idx].legal_gen = 0;
  if (did_move && debug_observer_
      && (options_.iterative_debug || options_.deep_iterative_debug)) {
    debug_observer_->addCurrentIterMover(cells_[cell_idx].db_inst);
  }
  if (options_.deep_iterative_debug && debug_observer_
      && current_iter_ >= options_.debug_start) {
    const odb::dbInst* debug_inst = debug_observer_->getDebugInstance();
    if (!debug_inst || cells_[cell_idx].db_inst == debug_inst) {
      pushNegotiationPixels();
      const NegCell& c = cells_[cell_idx];
      const int orig_x_dbu = die_xlo_ + c.init_x * site_width_;
      const int orig_y_dbu
          = die_ylo_ + dpl_grid_->gridYToDbu(GridY{c.init_y}).v;
      const int tgt_x_dbu = die_xlo_ + c.x * site_width_;
      const int tgt_y_dbu = die_ylo_ + dpl_grid_->gridYToDbu(GridY{c.y}).v;
      logger_->report(
          "Pause at placing of cell {}. orig=({},{}) target=({},{}) dbu. "
          "rowidx={}.",
          c.db_inst->getName(),
          orig_x_dbu,
          orig_y_dbu,
          tgt_x_dbu,
          tgt_y_dbu,
          c.y);
      debug_observer_->drawSelected(c.db_inst, !debug_inst);
    }
  }
}

// ===========================================================================
// Search-window helpers – single source of truth for how the window scales
// with cell size and is capped by the user's max-displacement limits.
// ===========================================================================

int NegotiationLegalizer::effectiveSiteWindow(const NegCell& cell) const
{
  if (options_.disable_window_extension || options_.site_search_window == 0) {
    return std::min(options_.site_search_window, options_.max_displacement_x);
  }
  return std::min(std::max(options_.site_search_window, cell.width),
                  options_.max_displacement_x);
}

int NegotiationLegalizer::effectiveRowCap(const NegCell& cell) const
{
  if (options_.disable_window_extension) {
    return std::min(options_.row_search_window, options_.max_displacement_y);
  }
  return std::min(cell.height * options_.row_search_window,
                  options_.max_displacement_y);
}

std::pair<int, int> NegotiationLegalizer::horizontalWindowBounds(
    const NegCell& cell,
    int base_x,
    int target_y,
    int site_window) const
{
  // Only the core boundary (off-die) is a hard stop for the window walk.
  auto offDie = [&](int target_x) {
    return !inDie(target_x, target_y, cell.width, cell.height);
  };
  // True when the cell footprint at target_x is free of blockage (fixed
  // cells, macros and row-less gaps all have capacity == 0).
  auto openAt = [&](int target_x) {
    for (int dy = 0; dy < cell.height; ++dy) {
      for (int dx = 0; dx < cell.width; ++dx) {
        if (gridAt(target_x + dx, target_y + dy).capacity == 0) {
          return false;
        }
      }
    }
    return true;
  };

  int dx_lo = -site_window;
  int dx_hi = site_window;

  if (!options_.disable_window_extension) {
    // Both sides walk outward, sharing one budget of 2 * site_window open
    // positions. Blocked positions cost nothing, so a side keeps looking
    // past a fixed instance; it stops at the die edge or after step_cap
    // steps. Budget one side cannot spend is left for the other.
    const int step_cap = std::min(4 * site_window, options_.max_displacement_x);
    int budget = 2 * site_window;
    int left = 0;
    int right = 0;
    int left_reach = 0;
    int right_reach = 0;
    bool left_open = true;
    bool right_open = true;
    while (budget > 0 && (left_open || right_open)) {
      if (left_open) {
        if (left >= step_cap || offDie(base_x - (left + 1))) {
          left_open = false;
        } else if (openAt(base_x - ++left)) {
          left_reach = left;
          --budget;
        }
      }
      if (right_open && budget > 0) {
        if (right >= step_cap || offDie(base_x + (right + 1))) {
          right_open = false;
        } else if (openAt(base_x + ++right)) {
          right_reach = right;
          --budget;
        }
      }
    }
    // Clip each side to its furthest open position (a walk that dies
    // mid-macro must not drag the window over blocked sites), but never
    // below the base window.
    dx_lo = -std::max(site_window, left_reach);
    dx_hi = std::max(site_window, right_reach);
  }

  // Hard cap limit
  dx_lo = std::max(dx_lo, -options_.max_displacement_x);
  dx_hi = std::min(dx_hi, options_.max_displacement_x);
  return {dx_lo, dx_hi};
}

NegotiationLegalizer::SearchWindow NegotiationLegalizer::buildSearchWindow(
    const NegCell& cell,
    int anchor_x,
    int anchor_y) const
{
  SearchWindow window;
  // Horizontal reach first: computed once at the anchor row, shifted away
  // from any macro/off-core wall onto the open side.
  std::tie(window.dx_lo, window.dx_hi) = horizontalWindowBounds(
      cell, anchor_x, anchor_y, effectiveSiteWindow(cell));
  // Vertical reach: nearest rows around the anchor that can host the cell
  // somewhere inside the horizontal span, extended past an off-core wall or
  // a macro onto the open side.
  window.rows = verticalWindowRows(cell,
                                   anchor_y,
                                   anchor_x + window.dx_lo,
                                   anchor_x + window.dx_hi,
                                   options_.row_search_window,
                                   effectiveRowCap(cell));
  return window;
}

// ===========================================================================
// findBestLocation – enumerate candidates within the search window in
// wavefronts of increasing displacement, with branch-and-bound pruning
// ===========================================================================

std::pair<int, int> NegotiationLegalizer::findBestLocation(
    int cell_idx,
    int iter,
    ReadBounds* read_bounds,
    const bool ignore_self) const
{
  const NegCell& cell = cells_[cell_idx];
  const bool read_only = (read_bounds != nullptr || ignore_self);

  auto best_cost = static_cast<double>(kInfCost);
  int best_x = cell.x;
  int best_y = cell.y;

  // Look up the DPL Node once for DRC checks (may be null if no
  // Opendp integration is available).
  Node* node = drc_engine_ ? cell.node : nullptr;
  const odb::dbOrientType default_orient
      = node != nullptr ? node->getOrient() : odb::dbOrientType();
  odb::dbSite* site = cell.db_inst->getMaster()->getSite();

  // DRC penalty escalates with iteration count: early iterations are
  // lenient (cells can tolerate DRC violations to resolve overlaps first),
  // later iterations strongly penalise DRC violations to force resolution.
  const double drc_penalty = options_.drc_penalty * (1.0 + iter);

  // Every pixel of a placeable footprint contributes at least
  // hist_cost * (usage + 1) / capacity >= 1.0 to negotiationCost (capacity
  // is 0 or 1 and hist_cost only grows from 1.0), so any candidate's final
  // cost is at least targetCost + width * height. This floor lets the
  // bound below stop the search right after the first uncontended
  // location instead of a footprint's worth of wavefronts later.
  const double congestion_floor
      = static_cast<double>(cell.width) * static_cast<double>(cell.height);

  // Cost ties are broken by the row-major scan rank (window, row position,
  // dx) the plain window scan would visit candidates in, so the wavefront
  // visit order below returns the same location an exhaustive scan picks.
  // Starts minimal so the initial kInfCost incumbent never loses a tie.
  using ScanRank = std::tuple<int, int, int>;
  ScanRank best_rank{-1, -1, -1};
  int max_target_y = -1;

  auto tryLocation = [&](int target_x, int target_y, const ScanRank& rank) {
    // Lower-bound prune: the displacement term plus the congestion floor
    // already exceeds the incumbent cost, and the congestion and DRC terms
    // below only add to it. Candidates that tie the incumbent are kept for
    // the rank comparison.
    if (targetCost(cell_idx, target_x, target_y) + congestion_floor
        > best_cost) {
      return;
    }
    if (!inDie(target_x, target_y, cell.width, cell.height)
        || !isValidRow(target_y, cell, target_x)
        || !respectsFence(cell_idx, target_x, target_y)) {
      return;
    }
    odb::dbOrientType targetOrient = default_orient;
    if (site != nullptr) {
      targetOrient
          = dpl_grid_
                ->getSiteOrientation(GridX{target_x}, GridY{target_y}, site)
                .value_or(default_orient);
    }
    if (node != nullptr
        && !drc_engine_->checkFixedSupplyVias(
            node, GridX{target_x}, GridY{target_y}, targetOrient)) {
      return;
    }

    if (read_bounds != nullptr) {
      read_bounds->x_min = std::min(read_bounds->x_min, target_x);
      read_bounds->x_max
          = std::max(read_bounds->x_max, target_x + cell.width - 1);
      read_bounds->y_min = std::min(read_bounds->y_min, target_y);
      max_target_y = std::max(max_target_y, target_y);
    }
    double cost
        = negotiationCost(cell_idx, target_x, target_y, best_cost, ignore_self);
    if (cost > best_cost || (cost == best_cost && rank >= best_rank)) {
      // Already loses on displacement + congestion, or ties the incumbent
      // with a losing rank — the DRC term below only adds cost, so neither
      // can win. Skip the DRC count, the most expensive term to evaluate.
      // Ties with a winning rank proceed: a DRC violation would still
      // disqualify them.
      return;
    }

    // Add a DRC penalty so clean positions are strongly preferred,
    // but a DRC-violating position can still be chosen if nothing
    // better is available (avoids infinite non-convergence).
    if (node != nullptr) {
      int max_drc = std::numeric_limits<int>::max();
      if (drc_penalty > 0.0 && best_cost < static_cast<double>(kInfCost)) {
        for (int k = 1; k <= PlacementDRC::kNumCoreDrcChecks; ++k) {
          const double bound = cost + drc_penalty * k;
          if (bound > best_cost || (bound == best_cost && rank >= best_rank)) {
            max_drc = k;
            break;
          }
        }
      }
      const int drcCount = drc_engine_->countDRCViolations(
          node,
          GridX{target_x},
          GridY{target_y},
          targetOrient,
          /* include_fixed_supply_vias */ false,
          max_drc);
      if (drcCount >= max_drc) {
        return;
      }
      cost += drc_penalty * drcCount;
    }
    if (cost < best_cost || (cost == best_cost && rank < best_rank)) {
      best_cost = cost;
      best_rank = rank;
      best_x = target_x;
      best_y = target_y;
    }
  };

  // Search around the initial (GP) position. The window's rows and asymmetric
  // dx reach are already shifted away from macros/off-core walls (built once,
  // see buildSearchWindow).
  //
  // Candidates are visited in wavefronts of increasing Manhattan
  // displacement from the init position — the diamond-search order.
  // targetCost is monotone in that displacement and every other cost term
  // is non-negative, so once a wavefront's displacement cost plus the
  // congestion floor exceeds the incumbent cost, no remaining candidate
  // can win or tie and the search stops. In an uncontended region this
  // ends the scan right after the first overlap/DRC-free location; under
  // contention the bound stays above best_cost and the full window is
  // searched, where the effort is justified.
  const SearchWindow init_window
      = buildSearchWindow(cell, cell.init_x, cell.init_y);
  std::vector<int> row_disp(init_window.rows.size());
  int max_row_disp = 0;
  for (int row_pos = 0; std::cmp_less(row_pos, init_window.rows.size());
       ++row_pos) {
    row_disp[row_pos] = rowDispInSites(cell.init_y, init_window.rows[row_pos]);
    max_row_disp = std::max(max_row_disp, row_disp[row_pos]);
  }
  // dx_lo <= 0 <= dx_hi always holds (see horizontalWindowBounds).
  const int max_horiz_disp = std::max(-init_window.dx_lo, init_window.dx_hi);
  const int max_disp = max_row_disp + max_horiz_disp;
  for (int total_disp = 0; total_disp <= max_disp; ++total_disp) {
    if (targetCostFromDisp(total_disp) + congestion_floor > best_cost) {
      break;
    }
    for (int row_pos = 0; std::cmp_less(row_pos, init_window.rows.size());
         ++row_pos) {
      const int target_y = init_window.rows[row_pos];
      // Landing on the wavefront means spending what is left of its budget
      // horizontally, so the candidates sit exactly horiz_disp either side.
      const int horiz_disp = total_disp - row_disp[row_pos];
      if (horiz_disp < 0 || horiz_disp > max_horiz_disp) {
        continue;
      }
      if (-horiz_disp >= init_window.dx_lo) {
        tryLocation(
            cell.init_x - horiz_disp, target_y, {0, row_pos, -horiz_disp});
      }
      // horiz_disp == 0 would retry the column the call above just took.
      if (horiz_disp > 0 && horiz_disp <= init_window.dx_hi) {
        tryLocation(
            cell.init_x + horiz_disp, target_y, {0, row_pos, horiz_disp});
      }
    }
  }

  // TODO: check if this second call is actually impactful, maybe this impacts
  // runtime without actual better convergence, mostly considering first
  // iteration, maybe always skip this at first iteration.
  //
  // Also search around the current position — critical when the cell has
  // already been displaced far from init_x and needs to explore its local
  // neighbourhood to resolve DRC violations (e.g. one-site gaps).
  //
  // targetCost is anchored at the init position, so wavefront ordering
  // around the current position gives no usable bound here; the window is
  // scanned in full, with the O(1) prune in tryLocation rejecting
  // candidates that cannot beat the incumbent.
  const bool displaced = (cell.x != cell.init_x || cell.y != cell.init_y);
  SearchWindow curr_window;
  if (displaced) {
    curr_window = buildSearchWindow(cell, cell.x, cell.y);
    for (int row_pos = 0; std::cmp_less(row_pos, curr_window.rows.size());
         ++row_pos) {
      const int target_y = curr_window.rows[row_pos];
      for (int dx = curr_window.dx_lo; dx <= curr_window.dx_hi; ++dx) {
        tryLocation(cell.x + dx, target_y, {1, row_pos, dx});
      }
    }
  }

  if (read_bounds != nullptr && max_target_y >= 0) {
    read_bounds->y_max
        = std::max(read_bounds->y_max, cellEndY(cell, max_target_y) - 1);
  }

  if (!read_only && debug_observer_) {
    const odb::Rect core = dpl_grid_->getCore();
    const DbuX sw = dpl_grid_->getSiteWidth();
    const auto toX = [&](int gx) {
      return core.xMin() + gridToDbu(GridX{std::clamp(gx, 0, grid_w_)}, sw).v;
    };
    const auto toY = [&](int gy) {
      return core.yMin()
             + dpl_grid_->gridYToDbu(GridY{std::clamp(gy, 0, grid_h_)}).v;
    };
    // Y extent reflects the actual sparse set of valid rows visited
    // (bounding rect: lowest to highest+1). Falls back to the seed row
    // when no valid rows were found within row_search_cap.
    auto y_range = [&](const std::vector<int>& rows, int fallback_y) {
      if (rows.empty()) {
        return std::pair{fallback_y, fallback_y + 1};
      }
      const auto [lo, hi] = std::ranges::minmax_element(rows);
      return std::pair{*lo, *hi + 1};
    };
    const auto [init_ylo, init_yhi] = y_range(init_window.rows, cell.init_y);
    const odb::Rect init_win(toX(cell.init_x + init_window.dx_lo),
                             toY(init_ylo),
                             toX(cell.init_x + init_window.dx_hi + 1),
                             toY(init_yhi));
    odb::Rect curr_win;
    if (displaced) {
      const auto [curr_ylo, curr_yhi] = y_range(curr_window.rows, cell.y);
      curr_win = odb::Rect(toX(cell.x + curr_window.dx_lo),
                           toY(curr_ylo),
                           toX(cell.x + curr_window.dx_hi + 1),
                           toY(curr_yhi));
    }
    debug_observer_->setNegotiationSearchWindow(
        cell.db_inst, init_win, curr_win);

    if (options_.deep_iterative_debug && iter >= options_.debug_start
        && cell.db_inst == debug_observer_->getDebugInstance()) {
      odb::dbBlock* block = cell.db_inst->getBlock();
      const double inst_area_um2
          = block->dbuAreaToMicrons(cell.db_inst->getBBox()->getBox().area());
      logger_->report(
          "  Search window for {}: ll ({}, {}) ur ({}, {}) dbu, {:.3f} x "
          "{:.3f} um, area {:.3f} um^2 (instance area {:.3f} um^2).",
          cell.db_inst->getName(),
          init_win.xMin(),
          init_win.yMin(),
          init_win.xMax(),
          init_win.yMax(),
          block->dbuToMicrons(init_win.dx()),
          block->dbuToMicrons(init_win.dy()),
          block->dbuAreaToMicrons(init_win.area()),
          inst_area_um2);
      if (displaced) {
        logger_->report(
            "  current-position window ll ({}, {}) ur ({}, {}) dbu, {:.3f} "
            "x {:.3f} um, area {:.3f} um^2.",
            curr_win.xMin(),
            curr_win.yMin(),
            curr_win.xMax(),
            curr_win.yMax(),
            block->dbuToMicrons(curr_win.dx()),
            block->dbuToMicrons(curr_win.dy()),
            block->dbuAreaToMicrons(curr_win.area()));
      }
      // Reported in absolute dbu (like the windows above), so the location
      // can be compared against the search window and the cell's own
      // orig/target coordinates.
      logger_->report("  Best location for {} is ({}, {}) with cost {}.",
                      cell.db_inst->getName(),
                      toX(best_x),
                      toY(best_y),
                      best_cost == static_cast<double>(kInfCost)
                          ? "inf"
                          : std::to_string(best_cost));
      if (node != nullptr) {
        odb::dbOrientType targetOrient = default_orient;
        if (site != nullptr) {
          auto orient = dpl_grid_->getSiteOrientation(
              GridX{best_x}, GridY{best_y}, site);
          if (orient.has_value()) {
            targetOrient = orient.value();
          }
        }
        const int drcCount = drc_engine_->countDRCViolations(
            node, GridX{best_x}, GridY{best_y}, targetOrient);
        logger_->report("  DRC violations at best location: {}.", drcCount);
      }
    }
  }

  if (!read_only && logger_->debugCheck(utl::DPL, "negotiation", 2)) {
    if (best_cost == static_cast<double>(kInfCost)) {
      // Every candidate in the search window was filtered out (out-of-die,
      // invalid row, or fence violation).  The cell falls back to its current
      // position, which may already be illegal — a likely stuck-cell scenario.
      ++stuck_no_candidate_count_;
      ++stuck_no_candidate_by_height_[cell.height];
      ++stuck_no_candidate_count_iter_;
      ++stuck_no_candidate_by_height_iter_[cell.height];
      debugPrint(logger_,
                 utl::DPL,
                 "negotiation",
                 2,
                 "findBestLocation: no valid candidate found for cell '{}' "
                 "(iter {}, size {} rows x {} sites) — all candidates "
                 "filtered, cell may be stuck.",
                 cell.db_inst->getName(),
                 iter,
                 cell.height,
                 cell.width);
    }

    else if (best_x == cell.x && best_y == cell.y) {
      // Valid sites are available, although the best choice is the current
      // position.
      ++stuck_same_pos_count_;
      ++stuck_same_pos_by_height_[cell.height];
      ++stuck_same_pos_count_iter_;
      ++stuck_same_pos_by_height_iter_[cell.height];
      debugPrint(logger_,
                 utl::DPL,
                 "negotiation",
                 2,
                 "Negotiation: best location for cell '{}' at iteration {} "
                 "(size {} rows x {} sites) is its current position.",
                 cell.db_inst->getName(),
                 iter,
                 cell.height,
                 cell.width);
    }
  }
  return {best_x, best_y};
}

// ===========================================================================
// negotiationCost – Eq. 10 from the NBLG paper
//   Cost(x,y) = b(x,y) + Σ_grids h(g) * p(g)
// ===========================================================================

// The aborts are strict (>) rather than >=: partial sums only grow, so a
// candidate whose true cost is <= abort_bound is never aborted and its
// exact cost is returned. findBestLocation relies on this to tell a true
// cost tie (returned value == abort_bound after a complete sum) apart
// from an aborted partial sum, which its scan-rank tie-breaking needs.
double NegotiationLegalizer::negotiationCost(int cell_idx,
                                             int x,
                                             int y,
                                             double abort_bound,
                                             const bool ignore_self) const
{
  const NegCell& cell = cells_[cell_idx];
  double cost = targetCost(cell_idx, x, y);
  if (cost > abort_bound) {
    return cost;
  }

  for (int dy = 0; dy < cell.height; ++dy) {
    for (int gx = x; gx < x + cell.width; ++gx) {
      const int gy = y + dy;
      if (!gridExists(gx, gy)) {
        return cost + kInfCost;
      }
      const NegPixel& g = gridAt(gx, gy);
      if (g.capacity == 0) {
        return cost + kInfCost;  // blockage
      }
      // Congestion term: h * p  (Eq. 10).
      const bool in_self = ignore_self && gx >= cell.x
                           && gx < cell.x + cell.width && gy >= cell.y
                           && gy < cell.y + cell.height;
      const auto usageWithCell
          = static_cast<double>(g.usage + (in_self ? 0 : 1));
      const auto cap = static_cast<double>(g.capacity);
      const double penalty = usageWithCell / cap;
      cost += g.hist_cost * penalty;
      if (cost > abort_bound) {
        return cost;
      }
    }
  }
  return cost;
}

// ===========================================================================
// targetCost – Eq. 11 from the NBLG paper
//   b(x,y) = δ + mf * max(δ − th, 0)
// δ is the Manhattan displacement from the init position measured in site
// widths on both axes (rowDispInSites converts rows), so it tracks real
// distance the way LegalSiteFinder::calcDist does.  Monotone increasing in δ
// (mf >= 0), which findBestLocation relies on to bound the cost of unvisited
// wavefronts.
// ===========================================================================

double NegotiationLegalizer::targetCostFromDisp(int disp) const
{
  return static_cast<double>(disp)
         + options_.max_disp_multiplier
               * static_cast<double>(
                   std::max(0, disp - options_.max_disp_threshold));
}

double NegotiationLegalizer::targetCost(int cell_idx, int x, int y) const
{
  return targetCostFromDisp(displacementInSites(cells_[cell_idx], x, y));
}

// ===========================================================================
// adaptivePf – Eq. 14 from the NBLG paper
//   pf = 1.0 + α * exp(−β * exp(−γ * (i − ith)))
// ===========================================================================

double NegotiationLegalizer::adaptivePf(int iter) const
{
  return 1.0 + kAlpha * std::exp(-kBeta * std::exp(-kGamma * (iter - kIth)));
}

// ===========================================================================
// updateHistoryCosts – Eq. 12 from the NBLG paper
//   h_new = h_old + hf * overuse
// ===========================================================================

void NegotiationLegalizer::updateHistoryCosts(
    const std::vector<int>& activeCells)
{
  // Walk active-cell footprints instead of the full grid: every overused
  // pixel whose hist_cost is read has >= 2 overlapping cells, and at least
  // one of them is illegal (hence active). Dedupe shared pixels so each is
  // bumped once.
  ++hist_gen_;
  for (int idx : activeCells) {
    const NegCell& cell = cells_[idx];
    if (cell.fixed) {
      continue;
    }
    const int xBegin = cell.x;
    const int xEnd = cell.x + cell.width;
    for (int dy = 0; dy < cell.height; ++dy) {
      const int gy = cell.y + dy;
      for (int gx = xBegin; gx < xEnd; ++gx) {
        if (!gridExists(gx, gy)) {
          continue;
        }
        const int pid = gy * grid_w_ + gx;
        if (hist_seen_stamp_[pid] == hist_gen_) {
          continue;
        }
        hist_seen_stamp_[pid] = hist_gen_;
        NegPixel& g = gridAt(gx, gy);
        const int ov = g.overuse();
        if (ov > 0) {
          g.hist_cost += kHfDefault * ov;
        }
      }
    }
  }
}

// ===========================================================================
// updateDrcHistoryCosts – bump history on pixels occupied by cells that
// have DRC violations, so the negotiation loop builds pressure to move
// them away from DRC-problematic positions over iterations.
// ===========================================================================

void NegotiationLegalizer::updateDrcHistoryCosts(
    const std::vector<int>& activeCells)
{
  if (!drc_engine_ || !network_) {
    return;
  }
  for (int idx : activeCells) {
    if (cells_[idx].fixed || cells_[idx].legal) {
      continue;
    }
    const NegCell& cell = cells_[idx];
    Node* node = cell.node;
    if (node == nullptr) {
      continue;
    }
    odb::dbOrientType orient = node->getOrient();
    odb::dbSite* site = cell.db_inst->getMaster()->getSite();
    if (site != nullptr) {
      auto o
          = dpl_grid_->getSiteOrientation(GridX{cell.x}, GridY{cell.y}, site);
      if (o.has_value()) {
        orient = o.value();
      }
    }
    const int drcCount = drc_engine_->countDRCViolations(
        node, GridX{cell.x}, GridY{cell.y}, orient);
    if (drcCount > 0) {
      const int xBegin = cell.x;
      const int xEnd = cell.x + cell.width;
      for (int dy = 0; dy < cell.height; ++dy) {
        for (int gx = xBegin; gx < xEnd; ++gx) {
          if (gridExists(gx, cell.y + dy)) {
            gridAt(gx, cell.y + dy).hist_cost += kHfDefault * drcCount;
          }
        }
      }
    }
  }
}

// ===========================================================================
// sortByNegotiationOrder
//   Primary:   total overuse descending  (most congested processed first)
//   Secondary: height ascending           (smaller cells settle before larger)
//   Tertiary:  width ascending
// ===========================================================================

void NegotiationLegalizer::sortByNegotiationOrder(
    std::vector<int>& indices) const
{
  auto cellOveruse = [this](int idx) {
    const NegCell& cell = cells_[idx];
    int ov = 0;
    const int xBegin = cell.x;
    const int xEnd = cell.x + cell.width;
    for (int dy = 0; dy < cell.height; ++dy) {
      for (int gx = xBegin; gx < xEnd; ++gx) {
        if (gridExists(gx, cell.y + dy)) {
          ov += gridAt(gx, cell.y + dy).overuse();
        }
      }
    }
    return ov;
  };

  // Decorate-sort: compute each cell's overuse (a footprint scan) once into a
  // key, rather than recomputing it the O(log n) times per element a
  // comparison-time call would.  The comparator below yields identical results
  // to scoring (a, b) directly, so the resulting order is unchanged.
  struct SortKey
  {
    int overuse;
    int height;
    int width;
    int idx;
  };
  const int n = static_cast<int>(indices.size());
  std::vector<SortKey> keys(n);
  const int threads = effectiveThreads();
#pragma omp parallel for num_threads(threads) if (threads > 1 && n >= 4096) \
    schedule(static)
  for (int i = 0; i < n; ++i) {
    const int idx = indices[i];
    keys[i] = {
        .overuse = cellOveruse(idx),
        .height = cells_[idx].height,
        .width = cells_[idx].width,
        .idx = idx,
    };
  }

  std::ranges::sort(keys, [](const SortKey& a, const SortKey& b) {
    if (a.overuse != b.overuse) {
      return a.overuse > b.overuse;
    }
    if (a.height != b.height) {
      return a.height < b.height;
    }
    if (a.width != b.width) {
      return a.width < b.width;
    }
    return a.idx < b.idx;
  });

  for (size_t i = 0; i < keys.size(); ++i) {
    indices[i] = keys[i].idx;
  }
}

// Movable cells in `cells` that are currently illegal.
std::vector<int> NegotiationLegalizer::collectIllegalCells(
    const std::vector<int>& cells) const
{
  std::vector<int> illegal;
  for (const int idx : cells) {
    if (!cells_[idx].fixed && !isCellLegal(idx)) {
      illegal.push_back(idx);
    }
  }
  return illegal;
}

// ===========================================================================
// diamondRecovery – break stalls by trying the Opendp BFS diamond search on
// each illegal cell.  Unlike findBestLocation (bounded rectangular window),
// the diamond search expands outward in physical Manhattan order until it
// finds a pixel where canBePlaced() passes, so it can escape local congestion
// pockets that the rectangular window cannot resolve.
// ===========================================================================

void NegotiationLegalizer::diamondRecovery(const std::vector<int>& activeCells)
{
  if (!network_) {
    return;
  }
  ++diamond_recoveries_;
  noteOverFixed(activeCells);
  for (int idx : activeCells) {
    if (cells_[idx].fixed) {
      continue;
    }
    RecoveryNote& note = recovery_notes_[idx];
    note.last = RecoveryNote::Result::kAlreadyLegal;
    if (isCellLegal(idx)) {
      continue;
    }
    note.last = RecoveryNote::Result::kNoSite;
    const NegCell& cell = cells_[idx];
    // The windows negotiation searched: around the initial position and,
    // once the cell has moved, around its current one.
    std::vector<std::pair<int, SearchWindow>> windows;
    windows.emplace_back(cell.init_x,
                         buildSearchWindow(cell, cell.init_x, cell.init_y));
    if (cell.x != cell.init_x || cell.y != cell.init_y) {
      windows.emplace_back(cell.x, buildSearchWindow(cell, cell.x, cell.y));
    }
    if (std::ranges::none_of(windows, [&](const auto& w) {
          return hasGap(cell, w.second, w.first);
        })) {
      note.no_gap = true;
    }
    Node* node = cell.node;
    if (node == nullptr) {
      continue;
    }
    // diamondSearch uses canBePlaced which reads the DPL pixel grid, so the
    // cell must be ripped up first to avoid blocking itself.
    ripUp(idx);
    const PixelPt pt
        = site_finder_.diamondSearch(node, GridX{cell.x}, GridY{cell.y});
    if (pt.pixel) {
      place(idx, pt.x.v, pt.y.v);
      note.last = RecoveryNote::Result::kPlaced;
      note.outside_window = std::ranges::none_of(windows, [&](const auto& w) {
        const auto& [anchor_x, window] = w;
        const int dx = cell.x - anchor_x;
        return dx >= window.dx_lo && dx <= window.dx_hi
               && std::ranges::find(window.rows, cell.y) != window.rows.end();
      });
      note.dx = std::abs(cell.x - cell.init_x);
      note.dy = std::abs(cell.y - cell.init_y);
      debugPrint(logger_,
                 utl::DPL,
                 "negotiation",
                 2,
                 "diamondRecovery: cell {} recovered at ({}, {}).",
                 cell.db_inst->getName(),
                 pt.x.v,
                 pt.y.v);
    } else {
      // No legal site found — restore at current position so the negotiation
      // loop can keep trying.
      place(idx, cell.x, cell.y);
    }
  }
  resyncAndRefreshLegality();
}

// ===========================================================================
// Recovery diagnosis – why cells were left to the diamond search, in numbers
// that name the fix.  It reads the grid and the cells' positions only, so
// the placement is the same with or without it.
// ===========================================================================

bool NegotiationLegalizer::hasGap(const NegCell& cell,
                                  const SearchWindow& window,
                                  const int anchor_x) const
{
  const int x_lo = std::max(0, anchor_x + window.dx_lo);
  const int x_hi = std::min(grid_w_, anchor_x + window.dx_hi + cell.width);
  for (const int y : window.rows) {
    if (y < 0 || y + cell.height > grid_h_) {
      continue;
    }
    int run = 0;
    for (int x = x_lo; x < x_hi; ++x) {
      const bool own_x = x >= cell.x && x < cell.x + cell.width;
      bool empty = true;
      for (int dy = 0; empty && dy < cell.height; ++dy) {
        const int gy = y + dy;
        const bool own = own_x && gy >= cell.y && gy < cell.y + cell.height;
        const NegPixel& pixel = gridAt(x, gy);
        empty = pixel.capacity > 0 && pixel.usage == (own ? 1 : 0);
      }
      run = empty ? run + 1 : 0;
      if (run >= cell.width) {
        return true;
      }
    }
  }
  return false;
}

// Did global placement put the cells over fixed instances?  The grid's
// pixels do not name fixed cells here, and the cells' grid coordinates are
// not all taken from the same origin, so this compares the database's
// boxes: a stuck cell where global placement left it (its position is
// written back only at the end) against the fixed cells on the rows it
// spans, collected in one pass.
void NegotiationLegalizer::noteOverFixed(const std::vector<int>& activeCells)
{
  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::dbRow* first_row = *block->getRows().begin();
  const int row_h = first_row->getSite()->getHeight();
  std::vector<int> stuck;
  std::unordered_map<int, std::vector<const NegCell*>> fixed_by_row;
  for (int idx : activeCells) {
    const NegCell& cell = cells_[idx];
    if (cell.fixed || isCellLegal(idx) || cell.db_inst == nullptr) {
      continue;
    }
    stuck.push_back(idx);
    const odb::Rect box = cell.db_inst->getBBox()->getBox();
    for (int r = box.yMin() / row_h; r <= (box.yMax() - 1) / row_h; ++r) {
      fixed_by_row.try_emplace(r);
    }
  }
  if (stuck.empty()) {
    return;
  }
  for (const NegCell& f : cells_) {
    if (!f.fixed || f.db_inst == nullptr) {
      continue;
    }
    const odb::Rect box = f.db_inst->getBBox()->getBox();
    for (int r = box.yMin() / row_h; r <= (box.yMax() - 1) / row_h; ++r) {
      auto it = fixed_by_row.find(r);
      if (it != fixed_by_row.end()) {
        it->second.push_back(&f);
      }
    }
  }
  for (const int idx : stuck) {
    const odb::Rect box = cells_[idx].db_inst->getBBox()->getBox();
    const NegCell* owner = nullptr;
    for (int r = box.yMin() / row_h;
         owner == nullptr && r <= (box.yMax() - 1) / row_h;
         ++r) {
      for (const NegCell* f : fixed_by_row[r]) {
        if (f->db_inst->getBBox()->getBox().overlaps(box)) {
          owner = f;
          break;
        }
      }
    }
    if (owner == nullptr) {
      continue;
    }
    // Group by the owner's parent hierarchy, so a generator's tiles show as
    // one line; a top-level instance is its own group.  Flattened netlists
    // separate the levels with '.', hierarchical ones with '/'.
    const std::string name = owner->db_inst->getName();
    const size_t sep = name.find_last_of("./");
    recovery_notes_[idx].over_fixed
        = sep == std::string::npos ? "on " + name : "in " + name.substr(0, sep);
  }
}

void NegotiationLegalizer::reportRecovery() const
{
  if (recovery_notes_.empty()) {
    return;
  }
  int placed = 0;
  int freed = 0;
  int left = 0;
  int over_fixed = 0;
  int no_gap = 0;
  int outside = 0;
  int no_site = 0;
  int max_dx = 0;
  int max_dy = 0;
  std::map<std::string, int> by_fixed;
  for (const auto& [idx, note] : recovery_notes_) {
    if (!note.over_fixed.empty()) {
      ++over_fixed;
      ++by_fixed[note.over_fixed];
    }
    if (note.no_gap) {
      ++no_gap;
    }
    if (!isCellLegal(idx)) {
      ++left;
      if (note.last == RecoveryNote::Result::kNoSite) {
        ++no_site;
      }
    } else if (note.last == RecoveryNote::Result::kPlaced) {
      ++placed;
      if (note.outside_window) {
        ++outside;
        max_dx = std::max(max_dx, note.dx);
        max_dy = std::max(max_dy, note.dy);
      }
    } else {
      ++freed;
    }
  }

  std::string text = fmt::format(
      "Diamond search took {} cells negotiation could not legalize: {} "
      "placed by it, {} became legal without it, {} still illegal.",
      recovery_notes_.size(),
      placed,
      freed,
      left);
  if (over_fixed + no_gap + outside > 0) {
    text += "\n  Why negotiation got stuck (a cell can have several reasons):";
  }
  if (over_fixed > 0) {
    text += fmt::format(
        "\n    {} started on top of fixed instances (no sites there).",
        over_fixed);
  }
  if (no_gap > 0) {
    text += fmt::format(
        "\n    {} had no empty gap as wide as the cell in the search window "
        "(+/-{} sites, +/-{} rows).",
        no_gap,
        options_.site_search_window,
        options_.row_search_window);
  }
  if (outside > 0) {
    const double dbu = db_->getTech()->getDbUnitsPerMicron();
    text += fmt::format(
        "\n    {} had a legal spot only outside the search window (up to {} "
        "sites / {:.2f} um, {} rows away; -site_search_window {} "
        "-row_search_window {} reaches them).",
        outside,
        max_dx,
        max_dx * site_width_ / dbu,
        max_dy,
        std::max(max_dx, options_.site_search_window),
        std::max(max_dy, options_.row_search_window));
  }
  if (no_site > 0) {
    text += fmt::format(
        "\n  Why the diamond search failed:"
        "\n    {} had no legal site within -max_displacement (+/-{} sites, "
        "+/-{} rows).",
        no_site,
        options_.max_displacement_x,
        options_.max_displacement_y);
  }
  if (!by_fixed.empty()) {
    std::vector<std::pair<std::string, int>> groups(by_fixed.begin(),
                                                    by_fixed.end());
    std::ranges::stable_sort(
        groups, std::ranges::greater{}, &std::pair<std::string, int>::second);
    // Cap the list like DPL-0705's.
    constexpr size_t kMaxGroupsReported = 10;
    text += "\n  Fixed instances they started on:";
    for (size_t i = 0; i < std::min(groups.size(), kMaxGroupsReported); ++i) {
      text += fmt::format("\n    {} {}", groups[i].second, groups[i].first);
    }
    if (groups.size() > kMaxGroupsReported) {
      text += fmt::format("\n    ... and {} more",
                          groups.size() - kMaxGroupsReported);
    }
  }
  logger_->info(utl::DPL, 706, "{}", text);
}

}  // namespace dpl

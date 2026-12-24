// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2026, The OpenROAD Authors

#pragma once

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "LegalSiteFinder.h"
#include "infrastructure/Grid.h"
#include "odb/db.h"
#include "utl/Logger.h"

namespace dpl {

class DplObserver;
class PlacementDRC;
class Node;
class Network;
class Group;
class Master;
class Edge;

// ---------------------------------------------------------------------------
// Constants  (defaults match the NBLG paper)
// ---------------------------------------------------------------------------
constexpr int kInfCost = std::numeric_limits<int>::max() / 2;
constexpr int kSiteSearchWindow = 20;  // search width, current row (sites)
constexpr int kRowSearchWindow = 5;    // search width, adjacent rows
constexpr double kDrcPenalty = 5.0;    // base DRC penalty (scaled per iter)
constexpr int kMaxIterNeg = 400;       // negotiation phase-1 limit
constexpr int kMaxIterNeg2 = 1000;     // negotiation phase-2 limit
constexpr int kIsolationPt = 1;        // isolation-point parameter I
constexpr double kMfDefault = 1.5;     // max-disp penalty multiplier
constexpr int kThDefault = 30;         // max-disp threshold (sites)
constexpr double kHfDefault = 1.0;     // history-cost increment factor
constexpr double kAlpha = 0.7;         // adaptive-pf α
constexpr double kBeta = 10.0;         // adaptive-pf β
constexpr double kGamma = 0.005;       // adaptive-pf γ
constexpr int kIth = 300;              // pf ramp-up threshold iteration
constexpr int kDirtyTileSize = 8;  // dirty-tracking grid tile edge (sites/rows)
constexpr int kMinGapHalo
    = 2;  // min horizontal halo (sites) for one-site-gap checks

// ---------------------------------------------------------------------------
// FenceRect / FenceRegion
// ---------------------------------------------------------------------------
struct FenceRect
{
  int xlo{0};
  int ylo{0};
  int xhi{0};
  int yhi{0};
};

struct FenceRegion
{
  int id{-1};
  std::vector<FenceRect> rects;

  // True when footprint [x, x+w) × [y, y+h) lies inside at least one rect.
  [[nodiscard]] bool contains(int x, int y, int w, int h) const;

  // Sub-rectangle whose centre is nearest (cx, cy).
  [[nodiscard]] FenceRect nearestRect(int cx, int cy) const;
};

// ---------------------------------------------------------------------------
// NegCell – per-instance legalisation state
// ---------------------------------------------------------------------------
struct NegCell
{
  odb::dbInst* db_inst{nullptr};
  Node* node{nullptr};  // cached network_->getNode(db_inst)

  int init_x{0};  // position after global placement (sites)
  int init_y{0};  // position after global placement (rows)
  int x{0};       // current legalised position (sites)
  int y{0};       // current legalised position (rows)
  int width{0};   // footprint width  (sites)
  int height{0};  // footprint height (row units: 1–4)

  bool fixed{false};
  int fence_id{-1};   // -1 → default region
  bool legal{false};  // updated each negotiation iteration
  // Generation stamp of the last legal check; 0 forces a recheck on the next
  // refresh (set when a cell moves). Otherwise dirty iff an overlapped tile
  // has dirty_tile_gen_ >= legal_gen.
  uint32_t legal_gen{0};
};

// ---------------------------------------------------------------------------
// NegotiationOptions – settings fixed for the lifetime of a legalizer
// ---------------------------------------------------------------------------
struct NegotiationOptions
{
  // Hard displacement caps from detailed_placement.
  int max_displacement_x{0};  // sites
  int max_displacement_y{0};  // rows
  bool disallow_one_site_gaps{false};

  int site_search_window{kSiteSearchWindow};
  int row_search_window{kRowSearchWindow};
  // Uses site_search_window/row_search_window as hard ranges: disables both
  // window extensions.
  bool disable_window_extension{false};
  double drc_penalty{kDrcPenalty};
  int max_iter_neg{kMaxIterNeg};
  double max_disp_multiplier{kMfDefault};  // mf on the paper
  int max_disp_threshold{kThDefault};      // th on the paper

  // Suppresses the configuration and per-iteration progress output.  Warnings
  // (stalls, non-convergence) are always reported.
  bool quiet{false};
  int num_threads{1};

  // Debug-observer pauses: every debug_interval iterations from debug_start
  // when iterative_debug is set, and per cell when deep_iterative_debug is.
  bool iterative_debug{false};
  bool deep_iterative_debug{false};
  int debug_start{0};
  int debug_interval{1};
};

// ---------------------------------------------------------------------------
// NegotiationStats – convergence results of one legalize() call
// ---------------------------------------------------------------------------
struct NegotiationStats
{
  int total_moves{0};
  // Iterations actually executed by each phase.
  int phase1_iterations{0};
  int phase2_iterations{0};
  // Phase that drove the violation count to zero: 1 or 2.  -1 when the run
  // ended without converging (phase-2 iteration limit, or a stall handed to
  // the diamond search), 0 when negotiation never ran because every cell was
  // already legal.
  int converge_phase{0};
  int diamond_recoveries{0};
  std::string finish{"not run"};
};

// ---------------------------------------------------------------------------
// NegotiationLegalizer
// ---------------------------------------------------------------------------
class NegotiationLegalizer
{
 public:
  NegotiationLegalizer(odb::dbDatabase* db,
                       utl::Logger* logger,
                       const NegotiationOptions& options,
                       Grid* grid,
                       PlacementDRC* drc_engine,
                       const LegalSiteFinder& site_finder,
                       Network* network,
                       DplObserver* debug_observer = nullptr);
  ~NegotiationLegalizer() = default;

  NegotiationLegalizer(const NegotiationLegalizer&) = delete;
  NegotiationLegalizer& operator=(const NegotiationLegalizer&) = delete;
  NegotiationLegalizer(NegotiationLegalizer&&) = delete;
  NegotiationLegalizer& operator=(NegotiationLegalizer&&) = delete;

  // Main entry point – call instead of (or after) the existing opendp path.
  // May be called multiple times on the same object; internal state is reset
  // at the start of each call (cells_, grid_, fences_ are cleared).
  void legalize();

  // Pass positions back to the DPL original structure.
  void commitNegotiationPosToDpl();

  // Metrics (valid after legalize()), in site widths on both axes.
  [[nodiscard]] double avgDisplacement() const;
  [[nodiscard]] int maxDisplacement() const;
  [[nodiscard]] int numViolations() const;
  [[nodiscard]] NegotiationStats stats() const;
  [[nodiscard]] std::vector<Node*> getIllegalNodes() const;

 private:
  friend class CheckPlacementTest_FindBestLocationIgnoreSelfAndReadBounds_Test;

  // How runNegotiation terminated.  Phase 1 falling back to the diamond
  // search is not a terminal state: the run continues into phase 2.
  enum class Finish
  {
    kNotRun,           // negotiation was never entered (no illegal cell)
    kPhase1Converged,  // zero violations reached during phase 1
    kPhase2Converged,  // zero violations reached during phase 2
    kPhase2Recovery,   // phase 2 stalled, diamond search took over
    kPhase2IterLimit   // phase-2 iteration limit exhausted
  };

  [[nodiscard]] int convergePhase() const;
  [[nodiscard]] std::string finishDescription() const;

  // Initialisation
  bool initFromDb();
  void buildGrid();
  void initFenceRegions();
  void initialSnap();
  void commitNegotiationPosToOdb();  // Write current cell positions to ODB (for
                                     // GUI updates)
  void pushNegotiationPixels();
  void debugPause(const std::string& msg);

  [[nodiscard]] bool isCellLegal(int cell_idx) const;
  // Sync the DPL pixel grid, initialize the kDirtyTileSize dirty-tile grid
  // and DRC halos, and compute initial cell legalities into `illegal`.
  void initDirtyLegality(std::vector<int>& illegal);
  // Stamp every dirty tile overlapped by a cell footprint at (x, y) widened
  // by (drc_halo_x_, +/-2 rows + drc_halo_dbu_y_) with dirty_gen_.
  void markFootprintDirty(int cell_idx, int x, int y);
  // True if cell has legal_gen == 0 or overlaps any tile with
  // dirty_tile_gen_ >= legal_gen.
  [[nodiscard]] bool isCellDirty(int cell_idx) const;
  // Re-evaluate isCellLegal() for dirty movable cells and advance dirty_gen_.
  // Invariant: must only be called immediately after syncAllCellsToDplGrid()
  // so DRC checks see every overlapping cell on the DPL grid; prefer calling
  // resyncAndRefreshLegality().
  void refreshDirtyCellLegality();
  [[nodiscard]] int effectiveThreads() const
  {
    return std::max(1, options_.num_threads);
  }
  // Full DPL grid re-sync followed by dirty-cell legality refresh.
  void resyncAndRefreshLegality();

  // Negotiation pass
  void runNegotiation(const std::vector<int>& illegalCells);
  int negotiationIter(std::vector<int>& activeCells,
                      int iter,
                      bool updateHistory,
                      bool print_row);
  int negotiationIterParallel(const std::vector<int>& activeCells, int iter);
  bool tryMoveCellSerial(int cell_idx, int iter);
  int cellEndY(const NegCell& cell, int y) const;
  void ripUp(int cell_idx);
  void place(int cell_idx, int x, int y);
  // Records inclusive site and row bounds where findBestLocation reads mutable
  // grid state for candidate footprints. Bounds are empty when x_max < x_min.
  struct ReadBounds
  {
    int x_min{std::numeric_limits<int>::max()};
    int x_max{-1};
    int y_min{std::numeric_limits<int>::max()};
    int y_max{-1};
  };
  // When ignore_self is true, cell_idx must remain on the grid because its
  // current footprint is omitted from the usage increment.
  // Passing read_bounds or ignore_self skips debug logs along with
  // debug_observer_ and stuck_* state so speculative or parallel calls stay
  // read-only.
  [[nodiscard]] std::pair<int, int> findBestLocation(int cell_idx,
                                                     int iter = 0,
                                                     ReadBounds* read_bounds
                                                     = nullptr,
                                                     bool ignore_self
                                                     = false) const;
  [[nodiscard]] double negotiationCost(int cell_idx,
                                       int x,
                                       int y,
                                       double abort_bound,
                                       bool ignore_self = false) const;
  [[nodiscard]] double targetCost(int cell_idx, int x, int y) const;
  [[nodiscard]] double targetCostFromDisp(int disp) const;
  // A row is several site widths tall (7.4x on nangate45), so adding raw row
  // and site counts would price a row jump like a single site step.
  [[nodiscard]] int rowDispInSites(int y_from, int y_to) const
  {
    const int dy_dbu = std::abs(row_y_dbu_[y_to] - row_y_dbu_[y_from]);
    return (dy_dbu + site_width_ / 2) / site_width_;
  }
  // The one definition of displacement: site widths on both axes. Pass the
  // cell's own x/y for how far it has moved.
  [[nodiscard]] int displacementInSites(const NegCell& cell,
                                        int at_x,
                                        int at_y) const
  {
    return std::abs(at_x - cell.init_x) + rowDispInSites(cell.init_y, at_y);
  }
  [[nodiscard]] double adaptivePf(int iter) const;
  void updateHistoryCosts(const std::vector<int>& activeCells);
  void updateDrcHistoryCosts(const std::vector<int>& activeCells);
  void sortByNegotiationOrder(std::vector<int>& indices) const;

  // Print a stuck-cell summary (overall counts + per-height breakdown).
  // No-op when both counts are zero.
  void printStuckSummary(
      const char* label,
      int no_cand_count,
      int same_pos_count,
      const std::unordered_map<int, int>& no_cand_by_height,
      const std::unordered_map<int, int>& same_pos_by_height) const;

  [[nodiscard]] bool shouldPrintIteration(int iter) const
  {
    return !options_.quiet && (iter < 10 || iter % 10 == 0);
  }

  // Stall recovery
  [[nodiscard]] std::vector<int> collectIllegalCells(
      const std::vector<int>& cells) const;
  void diamondRecovery(const std::vector<int>& activeCells);
  // Why a cell was left to the diamond search, for DPL-0706.  Kept per cell
  // across diamond recoveries, so a cell handed over twice counts once.
  struct RecoveryNote
  {
    enum class Result
    {
      kAlreadyLegal,  // legal by the time the diamond search reached it
      kPlaced,
      kNoSite,
    };
    Result last{Result::kAlreadyLegal};  // the last diamond search's result
    // "in <hierarchy>" or "on <instance>" of the fixed instance it started
    // on; empty if none.
    std::string over_fixed;
    bool no_gap{false};          // no empty gap of its size in its windows
    bool outside_window{false};  // placed outside the negotiation windows
    int dx{0};                   // sites from its initial position
    int dy{0};                   // rows from its initial position
  };
  void noteOverFixed(const std::vector<int>& activeCells);
  // DPL-0706: one report for all diamond recoveries.  Reads final legality,
  // so call it after the DPL grid is re-synced.
  void reportRecovery() const;

  // Constraint helpers
  struct RowProbe
  {
    int probe_lo{0};
    int probe_hi{0};
    int cell_height{0};
    odb::dbSite* site{nullptr};
    unsigned master_sym{0};
    Node* node{nullptr};
    bool multi_row{false};
  };
  [[nodiscard]] bool isValidRow(int rowIdx,
                                const NegCell& cell,
                                int gridX) const;
  [[nodiscard]] bool isHardWall(int row, int cell_height) const;
  [[nodiscard]] bool isRowUsable(int row, const RowProbe& probe) const;
  // Collect up to `count_per_side` rows on each side of `seed_y`
  // that can host the cell somewhere in [x_lo, x_hi]. A side
  // stops after `max_scan` steps or at an off-core wall; quota it could not
  // fill extends the other side.
  [[nodiscard]] std::vector<int> verticalWindowRows(const NegCell& cell,
                                                    int seed_y,
                                                    int x_lo,
                                                    int x_hi,
                                                    int count_per_side,
                                                    int max_scan) const;
  [[nodiscard]] bool respectsFence(int cell_idx, int x, int y) const;
  [[nodiscard]] bool inDie(int x, int y, int w, int h) const;
  [[nodiscard]] int effectiveSiteWindow(const NegCell& cell) const;
  [[nodiscard]] int effectiveRowCap(const NegCell& cell) const;

  // The rectangular candidate region findBestLocation scans around an anchor
  // point. The horizontal reach (dx_lo..dx_hi, inclusive offsets from
  // anchor_x) is already shifted away from any macro/off-core wall, and `rows`
  // is the set of valid rows to visit, vertically extended past an off-core
  // wall. Built once per anchor by buildSearchWindow().
  struct SearchWindow
  {
    int dx_lo{0};
    int dx_hi{0};
    std::vector<int> rows;
  };
  [[nodiscard]] SearchWindow buildSearchWindow(const NegCell& cell,
                                               int anchor_x,
                                               int anchor_y) const;
  // Is there an empty gap of the cell's size in `window` around anchor_x?
  // The cell's own pixels count as empty.
  [[nodiscard]] bool hasGap(const NegCell& cell,
                            const SearchWindow& window,
                            int anchor_x) const;

  // Asymmetric X search bounds around base_x on row target_y. When a macro or
  // the core boundary cuts one side of the symmetric [-site_window,
  // +site_window] window short, the lost reach is shifted to the opposite side
  // so the same number of candidate sites is still explored. Returns the
  // inclusive (dx_lo, dx_hi) offsets.
  [[nodiscard]] std::pair<int, int> horizontalWindowBounds(
      const NegCell& cell,
      int base_x,
      int target_y,
      int site_window) const;
  // DPL Grid synchronisation helpers – keep the Opendp pixel grid in sync
  // with NegotiationLegalizer cell positions so that PlacementDRC neighbour
  // lookups (edge spacing, padding, one-site gaps) see correct data.
  void syncCellToDplGrid(int cell_idx);
  void eraseCellFromDplGrid(int cell_idx);
  void syncAllCellsToDplGrid();

  // Negotiation-specific per-site state kept separate from dpl::Pixel so
  // check_placement and diamond legalization do not pay for it.
  struct NegPixel
  {
    double hist_cost{1.0};
    int capacity{0};
    int usage{0};

    [[nodiscard]] int overuse() const { return std::max(usage - capacity, 0); }
  };

  NegPixel& gridAt(int x, int y)
  {
    assert(gridExists(x, y));
    return neg_pixels_[static_cast<size_t>(y) * grid_w_ + x];
  }
  [[nodiscard]] const NegPixel& gridAt(int x, int y) const
  {
    assert(gridExists(x, y));
    return neg_pixels_[static_cast<size_t>(y) * grid_w_ + x];
  }
  [[nodiscard]] bool gridExists(int x, int y) const
  {
    return x >= 0 && x < grid_w_ && y >= 0 && y < grid_h_;
  }
  void addUsage(int cell_idx, int delta);

  // Data
  odb::dbDatabase* db_{nullptr};
  utl::Logger* logger_{nullptr};
  const NegotiationOptions options_;
  // Opendp's pixel grid and DRC engine, shared with this legalizer.
  Grid* dpl_grid_{nullptr};
  PlacementDRC* drc_engine_{nullptr};
  const LegalSiteFinder site_finder_;
  DplObserver* debug_observer_{nullptr};
  Network* network_{nullptr};

  int site_width_{0};
  int die_xlo_{0};
  int die_ylo_{0};
  int die_xhi_{0};
  int die_yhi_{0};
  int grid_w_{0};
  int grid_h_{0};

  std::vector<NegPixel> neg_pixels_;
  std::vector<NegCell> cells_;
  std::vector<FenceRegion> fences_;
  std::vector<bool>
      row_has_sites_;  // true when at least one DB row exists at y
  // Per-row y origins from Grid::gridYToDbu, so hybrid (non-uniform) row
  // heights are exact.  Monotone in y, which findBestLocation's wavefront
  // relies on.  One extra entry for the core top edge (index grid_h_).
  std::vector<int> row_y_dbu_;

  // Per-pixel "already bumped this call" marker for updateHistoryCosts().
  std::vector<uint32_t> hist_seen_stamp_;
  uint32_t hist_gen_{0};

  // Coarse kDirtyTileSize x kDirtyTileSize tile grid used to skip isCellLegal()
  // on clean bystanders.  Each place() stamps affected tiles with dirty_gen_;
  // refreshDirtyCellLegality() rechecks cells whose legal_gen == 0 or whose
  // footprint hits a tile with dirty_tile_gen_ >= legal_gen, then increments
  // dirty_gen_ once per refresh.
  //
  // Halo bounds cover the max reach of any bystander DRC interaction:
  //   drc_halo_x_ = max(kMinGapHalo, max_left_pad + max_right_pad + 1)
  //               + (spc > 0 ? spc / site_width_ + 3 : 0)
  //     (max_left + max_right + 1 catches asymmetric cross-cell padding pairs;
  //     kMinGapHalo = 2 covers 1-site-gap probes at x - 2 / x + w + 1;
  //     spc / site_width_ + 3 covers LEF58 edge-spacing query boxes + 1).
  //   drc_halo_dbu_y_ = spc > 0 ? spc + 1 : 0
  //     (+ 1 DBU accounts for EXACT edge-spacing rules; markFootprintDirty
  //     adds +/- 2 rows to cover row-snapping boundaries).
  int dirty_tiles_w_{0};
  int max_pad_{kMinGapHalo};
  int drc_halo_x_{kMinGapHalo};
  int drc_halo_dbu_y_{0};
  uint32_t dirty_gen_{1};
  std::vector<uint32_t> dirty_tile_gen_;
  std::vector<uint32_t> commit_tile_stamp_;
  uint32_t commit_stamp_{0};

  int current_iter_{0};  // updated at the start of each negotiationIter call

  // Last-iteration stats, kept so runNegotiation can print the final row.
  int last_iter_{-1};
  int last_printed_iter_{-1};
  int last_violations_{0};
  int last_illegal_cells_{0};
  int last_illegal_sites_{0};

  int total_moves_{0};

  // Convergence stats for the current runNegotiation call.
  int phase1_iterations_{0};
  int phase2_iterations_{0};
  int diamond_recoveries_{0};
  std::map<int, RecoveryNote> recovery_notes_;  // by cell index
  Finish finish_{Finish::kNotRun};

  // Stuck-cell tallies for the current runNegotiation call. Reset at the
  // start of runNegotiation and printed at the end. The per-height maps are
  // keyed by cell.height (row units).
  mutable int stuck_no_candidate_count_{0};
  mutable int stuck_same_pos_count_{0};
  mutable std::unordered_map<int, int> stuck_no_candidate_by_height_;
  mutable std::unordered_map<int, int> stuck_same_pos_by_height_;

  // Per-iteration variants. Reset at the start of each negotiationIter and
  // printed at the end of that iteration.
  mutable int stuck_no_candidate_count_iter_{0};
  mutable int stuck_same_pos_count_iter_{0};
  mutable std::unordered_map<int, int> stuck_no_candidate_by_height_iter_;
  mutable std::unordered_map<int, int> stuck_same_pos_by_height_iter_;
};

}  // namespace dpl

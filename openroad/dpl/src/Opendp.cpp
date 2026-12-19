// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2018-2025, The OpenROAD Authors

#include "dpl/Opendp.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "LegalSiteFinder.h"
#include "NegotiationLegalizer.h"
#include "PlacementDRC.h"
#include "boost/polygon/polygon.hpp"
#include "dpl/OptMirror.h"
#include "graphics/DplObserver.h"
#include "infrastructure/Coordinates.h"
#include "infrastructure/DecapObjects.h"  // NOLINT(misc-include-cleaner) Needed for DecapCell/GapInfo completeness in ~Opendp()
#include "infrastructure/Grid.h"
#include "infrastructure/Objects.h"
#include "infrastructure/Padding.h"
#include "infrastructure/network.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "odb/util.h"
#include "util/journal.h"
#include "utl/Logger.h"
#include "utl/timer.h"

namespace dpl {

using std::round;
using std::string;

using utl::DPL;

using odb::dbInst;
using odb::Rect;

////////////////////////////////////////////////////////////////

bool Opendp::isMultiRow(const Node* cell) const
{
  return network_->getMaster(cell->getDbMaster())->isMultiRow();
}

////////////////////////////////////////////////////////////////

Opendp::Opendp(odb::dbDatabase* db, utl::Logger* logger)
    : logger_(logger), db_(db)
{
  dummy_cell_ = std::make_unique<Node>();
  dummy_cell_->setPlaced(true);
  dummy_cell_->setFixed(true);
  padding_ = std::make_shared<Padding>();
  grid_ = std::make_unique<Grid>(logger);
  network_ = std::make_unique<Network>(logger);
  arch_ = std::make_unique<Architecture>();
}

Opendp::~Opendp() = default;

void Opendp::setPaddingGlobal(const int left, const int right)
{
  padding_->setPaddingGlobal(GridX{left}, GridX{right});
}

void Opendp::setPadding(odb::dbInst* inst, const int left, const int right)
{
  padding_->setPadding(inst, GridX{left}, GridX{right});
}

void Opendp::setPadding(odb::dbMaster* master, const int left, const int right)
{
  padding_->setPadding(master, GridX{left}, GridX{right});
}

void Opendp::setDebug(std::unique_ptr<DplObserver>& observer)
{
  debug_observer_ = std::move(observer);
}

void Opendp::setJumpMoves(const int jump_moves)
{
  jump_moves_ = jump_moves;
}

void Opendp::setIterativePlacement(const bool iterative)
{
  iterative_debug_ = iterative;
}

void Opendp::setDeepIterativePlacement(const bool deep_iterative)
{
  deep_iterative_debug_ = deep_iterative;
  if (deep_iterative) {
    iterative_debug_ = true;
  }
}

void Opendp::setNegotiationDebugInterval(const int iterative_jump)
{
  negotiation_debug_interval_ = std::max(1, iterative_jump);
}

void Opendp::setNegotiationDebugStart(const int iterative_start)
{
  negotiation_debug_start_ = std::max(0, iterative_start);
}

void Opendp::setJournal(Journal* journal)
{
  journal_ = journal;
}

Journal* Opendp::getJournal() const
{
  return journal_;
}

void Opendp::detailedPlacement(const int max_displacement_x,
                               const int max_displacement_y,
                               const std::string& report_file_name,
                               bool incremental,
                               const bool use_diamond_legalizer,
                               const int site_search_window,
                               const int row_search_window,
                               const double drc_penalty,
                               const bool disable_window_extension,
                               const bool quiet,
                               const bool pdn_aware)
{
  utl::Timer timer;
  incremental_ = incremental;
  use_diamond_legalizer_ |= use_diamond_legalizer;
  quiet_ = quiet;
  importDb();
  adjustNodesOrient();
  pdn_aware_block_observer_.reset();
  pdn_aware_ = pdn_aware;
  pdn_aware_block_ = block_;
  if (pdn_aware_) {
    pdn_aware_block_observer_ = std::make_unique<odb::dbBlockCallBackObj>();
    pdn_aware_block_observer_->addOwner(block_);
  }
  if (!incremental_) {
    for (const auto& node : network_->getNodes()) {
      if (node->getType() == Node::CELL && !node->isFixed()) {
        node->setPlaced(false);
      }
    }
  }

  if (have_fillers_) {
    logger_->warn(DPL, 37, "Use remove_fillers before detailed placement.");
  }

  {
    const int64_t core_area
        = static_cast<int64_t>(core_.dx()) * static_cast<int64_t>(core_.dy());
    int64_t inst_area = 0;
    for (const auto& node : network_->getNodes()) {
      if (node->getType() == Node::CELL && !node->isFixed()) {
        inst_area += static_cast<int64_t>(node->getWidth().v)
                     * static_cast<int64_t>(node->getHeight().v);
      }
    }
    // Area of fixed instances (macros, pads, endcaps, ...) clipped to the
    // core: only the part that overlaps the core blocks placement sites. A
    // rectilinear instance blocks only its OVERLAP obstruction rects.
    using boost::polygon::operators::operator+=;
    int64_t fixed_area = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (!inst->isFixed()) {
        continue;
      }
      const odb::Rect bbox = inst->getBBox()->getBox();
      if (!bbox.intersects(core_)) {
        continue;
      }
      bool have_overlap_obs = false;
      // OVERLAP rects may overlap each other; count their union once.
      boost::polygon::polygon_90_set_data<int> outline;
      const odb::dbTransform xfm = inst->getTransform();
      for (odb::dbBox* obs : inst->getMaster()->getObstructions()) {
        odb::dbTechLayer* layer = obs->getTechLayer();
        if (layer == nullptr
            || layer->getType() != odb::dbTechLayerType::Value::OVERLAP) {
          continue;
        }
        have_overlap_obs = true;
        odb::Rect rect = obs->getBox();
        xfm.apply(rect);
        if (rect.overlaps(core_)) {
          const odb::Rect clipped = rect.intersect(core_);
          outline += boost::polygon::rectangle_data<int>(
              clipped.xMin(), clipped.yMin(), clipped.xMax(), clipped.yMax());
        }
      }
      if (have_overlap_obs) {
        fixed_area += boost::polygon::area(outline);
      } else {
        fixed_area += bbox.intersect(core_).area();
      }
    }

    const int64_t used_area = inst_area + fixed_area;
    const double utilization = core_area > 0
                                   ? (static_cast<double>(used_area)
                                      / static_cast<double>(core_area))
                                         * 100.0
                                   : 0.0;
    if (!quiet_) {
      logger_->info(DPL,
                    6,
                    "Core area: {:.2f} um^2",
                    block_->dbuAreaToMicrons(core_area));
      logger_->info(DPL,
                    7,
                    "Movable instances area: {:.2f} um^2",
                    block_->dbuAreaToMicrons(inst_area));
      logger_->info(DPL,
                    8,
                    "Fixed instances area within core: {:.2f} um^2",
                    block_->dbuAreaToMicrons(fixed_area));
      logger_->metric("utilization__before__dpl", utilization);
    }
    logger_->info(DPL, 9, "Utilization: {:.1f}%", utilization);
    if (utilization > 100.0) {
      logger_->error(
          DPL, 38, "Utilization greater than 100%, impossible to legalize");
    }
  }

  odb::WireLengthEvaluator eval(block_);
  hpwl_before_ = eval.hpwl();

  if (max_displacement_x == 0 || max_displacement_y == 0) {
    max_displacement_x_ = 500;
    max_displacement_y_ = 100;
  } else {
    max_displacement_x_ = max_displacement_x;
    max_displacement_y_ = max_displacement_y;
  }

  if (!quiet_) {
    logger_->info(DPL,
                  5,
                  "Diamond search max displacement: +/- {} sites horizontally, "
                  "+/- {} rows vertically.",
                  max_displacement_x_,
                  max_displacement_y_);
  }

  if (use_diamond_legalizer_) {
    if (!quiet_) {
      logger_->info(DPL, 1101, "Legalizing using diamond search.");
    }
    diamondDPL();
    findDisplacementStats();
    updateDbInstLocations();
    if (!placement_failures_.empty()) {
      logger_->info(DPL,
                    34,
                    "Detailed placement failed on the following {} instances:",
                    placement_failures_.size());
      for (auto cell : placement_failures_) {
        logger_->info(DPL, 35, " {}", cell->name());
      }

      saveFailures({}, {}, {}, {}, {}, {}, {}, placement_failures_, {}, {}, {});
      if (!report_file_name.empty()) {
        writeJsonReport(report_file_name);
      }
      logger_->error(DPL, 36, "Detailed placement failed inside DPL.");
    }
  } else {
    initGrid(pdn_aware_);
    grid_->setFixedGridCells(*network_);
    // Set each pixel's group (Grid::setPixelGroup) for each fence region so
    // diamondRecovery's underlying diamondSearch enforces region constraints.
    if (!arch_->getRegions().empty()) {
      groupInitPixels2();
      groupInitPixels();
    }
    // The negotiation can move a cell further than its window, so a
    // shortfall within the windows is a warning here, not a stop.
    checkWindowSupply(/*fatal=*/false);
    if (!quiet_) {
      logger_->info(DPL, 1102, "Legalizing using negotiation legalizer.");
    }

    NegotiationOptions options{
        .max_displacement_x = max_displacement_x_,
        .max_displacement_y = max_displacement_y_,
        .disallow_one_site_gaps = disallow_one_site_gaps_,
        .disable_window_extension = disable_window_extension,
        .quiet = quiet_,
        .num_threads = num_threads_,
        .iterative_debug = iterative_debug_,
        .deep_iterative_debug = deep_iterative_debug_,
        .debug_start = negotiation_debug_start_,
        .debug_interval = negotiation_debug_interval_,
    };
    if (site_search_window >= 0) {
      options.site_search_window = site_search_window;
    }
    if (row_search_window >= 0) {
      options.row_search_window = row_search_window;
    }
    if (drc_penalty >= 0.0) {
      options.drc_penalty = drc_penalty;
    }
    NegotiationLegalizer negotiation(db_,
                                     logger_,
                                     options,
                                     grid_.get(),
                                     drc_engine_.get(),
                                     siteFinder(),
                                     network_.get(),
                                     debug_observer_.get());
    negotiation.legalize();
    negotiation.commitNegotiationPosToDpl();

    // Authoritative from-scratch check at the API boundary, reused for the
    // log, metric, failure list, and final error instead of scanning twice.
    const std::vector<Node*> illegal_nodes = negotiation.getIllegalNodes();
    if (!illegal_nodes.empty()) {
      logger_->info(DPL,
                    705,
                    "NegotiationLegalizer did not fully converge. "
                    "Violations remain: {}",
                    illegal_nodes.size());
      logger_->metric("NL__no__converge__final_violations",
                      illegal_nodes.size());
      // Cap the list; saveFailures keeps the full set for the report file.
      constexpr size_t kMaxIllegalNodesReported = 10;
      const size_t num_reported
          = std::min(illegal_nodes.size(), kMaxIllegalNodesReported);
      for (size_t i = 0; i < num_reported; ++i) {
        const Node* node = illegal_nodes[i];
        logger_->report("  {} ({}) at dbu ({}, {})",
                        node->name(),
                        node->getDbMaster()->getName(),
                        (core_.xMin() + node->getLeft()).v,
                        (core_.yMin() + node->getBottom()).v);
      }
      if (illegal_nodes.size() > num_reported) {
        logger_->report("  ... and {} more (see -report_file_name).",
                        illegal_nodes.size() - num_reported);
      }
      saveFailures({}, {}, {}, {}, {}, {}, {}, illegal_nodes, {}, {}, {});
      if (!report_file_name.empty()) {
        writeJsonReport(report_file_name);
      }
    }

    negotiation_stats_
        = std::make_unique<NegotiationStats>(negotiation.stats());
    total_moves_ = negotiation_stats_->total_moves;
    findDisplacementStats();
    updateDbInstLocations();
    if (!illegal_nodes.empty()) {
      logger_->error(DPL,
                     701,
                     "Detailed placement failed: {} instances remain illegal.",
                     illegal_nodes.size());
    }
  }
  // A pixel per site of the core: every command that reads them makes them
  // again (initGrid), and on a large die they are tens of GB that the
  // steps after placement would otherwise start on.
  grid_->releasePixels();
  const double runtime = timer.elapsed();
  if (quiet_) {
    reportLegalizationSummary(runtime);
  }
  logger_->info(DPL, 500, "Runtime: {:.2f}s", runtime);
}

void Opendp::detailedPlacementQuiet()
{
  detailedPlacement(0,
                    0,
                    /* report_file_name */ "",
                    /* incremental */ false,
                    /* use_diamond_legalizer */ false,
                    /* site_search_window */ -1,
                    /* row_search_window */ -1,
                    /* drc_penalty */ -1.0,
                    /* disable_window_extension */ false,
                    /* quiet */ true);
}

// Compact stand-in for reportLegalizationStats() under -quiet.
void Opendp::reportLegalizationSummary(const double runtime)
{
  odb::WireLengthEvaluator eval(block_);
  const double hpwl_legal = eval.hpwl();
  const double hpwl_delta = (hpwl_before_ == 0.0) ? 0.0
                                                  : (hpwl_legal - hpwl_before_)
                                                        / hpwl_before_ * 100;
  logger_->info(DPL,
                501,
                "Legalized with {} moves: displacement total {:.1f} u, max "
                "{:.1f} u; HPWL {:.1f} -> {:.1f} u ({:+.1f} %).",
                total_moves_,
                block_->dbuToMicrons(displacement_sum_),
                block_->dbuToMicrons(displacement_max_),
                block_->dbuToMicrons(hpwl_before_),
                block_->dbuToMicrons(hpwl_legal),
                hpwl_delta);

  cumulative_moves_ += total_moves_;
  cumulative_displacement_ += displacement_sum_;
  cumulative_displacement_max_
      = std::max(cumulative_displacement_max_, displacement_max_);
  // Sum of the per-call deltas.
  // Other tools move the design between two legalizations, and their HPWL cost
  // is not detailed placement's.
  cumulative_hpwl_delta_ += hpwl_legal - hpwl_before_;
  cumulative_runtime_ += runtime;

  logger_->metric("dpl__total__moves", cumulative_moves_);
  logger_->metric("dpl__instance__displacement__total",
                  block_->dbuToMicrons(cumulative_displacement_));
  logger_->metric("dpl__instance__displacement__max",
                  block_->dbuToMicrons(cumulative_displacement_max_));
  logger_->metric("dpl__hpwl__delta",
                  block_->dbuToMicrons(cumulative_hpwl_delta_));
  logger_->metric("dpl__legalize__runtime", cumulative_runtime_);
}

void Opendp::updateDbInstLocations()
{
  for (auto& cell : network_->getNodes()) {
    if (!cell->isFixed() && cell->isStdCell()) {
      odb::dbInst* db_inst_ = cell->getDbInst();
      // Only move the instance if necessary to avoid triggering callbacks.
      if (db_inst_->getOrient() != cell->getOrient()) {
        db_inst_->setOrient(cell->getOrient());
      }
      const DbuX x = core_.xMin() + cell->getLeft();
      const DbuY y = core_.yMin() + cell->getBottom();
      int inst_x, inst_y;
      db_inst_->getLocation(inst_x, inst_y);
      if (x != inst_x || y != inst_y) {
        db_inst_->setLocation(x.v, y.v);
      }
    }
  }
}

void Opendp::reportLegalizationStats() const
{
  logger_->report("Detailed Placement Analysis");
  logger_->report("---------------------------------");
  const std::string legalizer_name
      = use_diamond_legalizer_ ? "diamond search" : "negotiation";
  logger_->report("legalizer            {}", legalizer_name);
  logger_->metric("dpl__legalizer__type", legalizer_name);
  logger_->metric("dpl__total__moves", total_moves_);

  logger_->report("total moves          {:10d}", total_moves_);
  if (isUseNegotiationLegalizer()) {
    const NegotiationStats stats
        = negotiation_stats_ ? *negotiation_stats_ : NegotiationStats{};
    const int negotiation_iters
        = stats.phase1_iterations + stats.phase2_iterations;
    if (logger_->debugCheck(utl::GPL, "negotiation", 1)) {
      logger_->report("negotiation finish   {}", stats.finish);
      logger_->report("total iterations     {:10d}", negotiation_iters);
      logger_->report("  phase 1 iterations {:10d}", stats.phase1_iterations);
      logger_->report("  phase 2 iterations {:10d}", stats.phase2_iterations);
      logger_->report("diamond recoveries   {:10d}", stats.diamond_recoveries);
    }
    logger_->metric("dpl__negotiation__iterations__total", negotiation_iters);
    // Phase that converged (1 or 2), -1 when negotiation did not converge,
    // 0 when it never ran because every cell was already legal.
    logger_->metric("dpl__negotiation__converge__phase", stats.converge_phase);
    logger_->metric("dpl__negotiation__diamond__recovery__count",
                    stats.diamond_recoveries);
  }
  logger_->report("total displacement   {:10.1f} u",
                  block_->dbuToMicrons(displacement_sum_));
  logger_->metric("dpl__instance__displacement__total",
                  block_->dbuToMicrons(displacement_sum_));
  logger_->report("average displacement {:10.1f} u",
                  block_->dbuToMicrons(displacement_avg_));
  logger_->metric("dpl__instance__displacement__mean",
                  block_->dbuToMicrons(displacement_avg_));
  logger_->report("max displacement     {:10.1f} u",
                  block_->dbuToMicrons(displacement_max_));
  logger_->metric("dpl__instance__displacement__max",
                  block_->dbuToMicrons(displacement_max_));
  logger_->report("original HPWL        {:10.1f} u",
                  block_->dbuToMicrons(hpwl_before_));
  odb::WireLengthEvaluator eval(block_);
  const double hpwl_legal = eval.hpwl();
  logger_->report("legalized HPWL       {:10.1f} u",
                  block_->dbuToMicrons(hpwl_legal));
  const int hpwl_delta
      = (hpwl_before_ == 0.0)
            ? 0.0
            : round((hpwl_legal - hpwl_before_) / hpwl_before_ * 100);
  logger_->report("delta HPWL           {:10} %", hpwl_delta);
  logger_->report("");
  logger_->metric("dpl__route__wirelength__estimated",
                  block_->dbuToMicrons(hpwl_legal));
  logger_->metric("dpl__hpwl__delta",
                  block_->dbuToMicrons(hpwl_legal - hpwl_before_));
  logger_->metric("dpl__hpwl__delta__percent", hpwl_delta);
}

////////////////////////////////////////////////////////////////

void Opendp::findDisplacementStats()
{
  displacement_avg_ = 0;
  displacement_sum_ = 0;
  displacement_max_ = 0;
  for (auto& cell : network_->getNodes()) {
    if (cell->getType() != Node::CELL) {
      continue;
    }
    const int displacement = disp(cell.get());
    displacement_sum_ += displacement;
    displacement_max_ = std::max<int64_t>(displacement, displacement_max_);
  }
  if (network_->getNumCells() != 0) {
    displacement_avg_ = displacement_sum_ / network_->getNumCells();
  } else {
    displacement_avg_ = 0.0;
  }
}

////////////////////////////////////////////////////////////////

void Opendp::optimizeMirroring()
{
  // Mirroring swaps the left/right cell edges, so the cell edge spacing rules
  // have to be rechecked for every candidate, which needs the grid and the
  // DRC engine.
  importDb();
  adjustNodesOrient();
  initGrid(isPdnAwareForCurrentBlock());
  setGridCells();
  OptimizeMirroring opt(
      logger_, db_, network_.get(), grid_.get(), drc_engine_.get());
  opt.run();
}

void Opendp::resetGlobalSwapParams()
{
  global_swap_params_ = GlobalSwapParams();
}

void Opendp::configureGlobalSwapParams(
    int passes,
    double tolerance,
    double tradeoff,
    double area_weight,
    double pin_weight,
    double user_weight,
    int sampling_moves,
    int normalization_interval,
    double profiling_excess,
    const std::vector<double>& budget_multipliers)
{
  if (passes > 0) {
    global_swap_params_.passes = passes;
  }
  if (tolerance > 0.0) {
    global_swap_params_.tolerance = tolerance;
  }
  if (tradeoff >= 0.0) {
    global_swap_params_.tradeoff = std::max(0.0, std::min(1.0, tradeoff));
  }
  if (area_weight >= 0.0) {
    global_swap_params_.area_weight = area_weight;
  }
  if (pin_weight >= 0.0) {
    global_swap_params_.pin_weight = pin_weight;
  }
  if (user_weight > 0.0) {
    global_swap_params_.user_congestion_weight = user_weight;
  }
  if (sampling_moves > 0) {
    global_swap_params_.sampling_moves = sampling_moves;
  }
  if (normalization_interval > 0) {
    global_swap_params_.normalization_interval = normalization_interval;
  }
  if (profiling_excess > 0.0) {
    global_swap_params_.profiling_excess = profiling_excess;
  }
  if (!budget_multipliers.empty()) {
    global_swap_params_.budget_multipliers = budget_multipliers;
  }
  if (global_swap_params_.budget_multipliers.empty()) {
    global_swap_params_.budget_multipliers = {1.0};
  }
  if (global_swap_params_.area_weight < 0.0
      || global_swap_params_.pin_weight < 0.0) {
    logger_->error(DPL, 1280, "Utilization weights must be non-negative.");
  }
  if (global_swap_params_.area_weight == 0.0
      && global_swap_params_.pin_weight == 0.0) {
    logger_->error(
        DPL, 1281, "At least one utilization weight must be greater than 0.");
  }
}

int Opendp::disp(const Node* cell) const
{
  const DbuPt init = initialLocation(cell, false);
  return sumXY(abs(init.x - cell->getLeft()), abs(init.y - cell->getBottom()));
}

int Opendp::padGlobalLeft() const
{
  return padding_->padGlobalLeft().v;
}

int Opendp::padGlobalRight() const
{
  return padding_->padGlobalRight().v;
}

int Opendp::padLeft(odb::dbInst* inst) const
{
  return padding_->padLeft(inst).v;
}

int Opendp::padRight(odb::dbInst* inst) const
{
  return padding_->padRight(inst).v;
}

bool Opendp::isPdnAwareForCurrentBlock()
{
  odb::dbBlock* current_block
      = db_->getChip() == nullptr ? nullptr : db_->getChip()->getBlock();
  // ODB may reuse a destroyed block's address.
  if (pdn_aware_block_ != current_block
      || (pdn_aware_ && !pdn_aware_block_observer_->hasOwner())) {
    pdn_aware_ = false;
    pdn_aware_block_ = current_block;
    pdn_aware_block_observer_.reset();
  }
  return pdn_aware_;
}

void Opendp::initGrid(const bool check_fixed_supply_vias)
{
  grid_->initGrid(
      db_, block_, padding_, max_displacement_x_, max_displacement_y_);
  if (check_fixed_supply_vias) {
    drc_engine_->initFixedSupplyVias(block_);
  } else {
    drc_engine_->clearFixedSupplyVias();
  }
}

void Opendp::deleteGrid()
{
  grid_->clear();
}

void Opendp::setInitialGridCells()
{
  std::unordered_set<Node*> conflicted;
  const DbuX site_width = grid_->getSiteWidth();

  // Check which cells are missaligned with rows
  const LegalSiteFinder site_finder = siteFinder();
  for (auto& node : network_->getNodes()) {
    if (node->getType() == Node::CELL && !node->isFixed() && node->isPlaced()) {
      const GridX x = grid_->gridX(node.get());
      const GridY y = grid_->gridSnapDownY(node.get());
      if (node->getLeft() != gridToDbu(x, site_width)
          || node->getBottom() != grid_->gridYToDbu(y)
          || !site_finder.canBePlaced(node.get(), x, y)) {
        conflicted.insert(node.get());
      }
    }
  }

  // Check which cells are overlapping with other cells
  for (auto& node : network_->getNodes()) {
    if (node->getType() == Node::CELL && !node->isFixed() && node->isPlaced()) {
      if (conflicted.contains(node.get())) {
        continue;
      }

      bool node_conflicted = false;
      grid_->visitCellPixels(
          *node, false, [&](Pixel* pixel, [[maybe_unused]] bool padded) {
            if (pixel->cell != nullptr && pixel->cell != node.get()) {
              node_conflicted = true;
              if (!pixel->cell->isFixed()) {
                conflicted.insert(pixel->cell);
              }
            } else {
              pixel->cell = node.get();
            }
          });

      if (node_conflicted) {
        conflicted.insert(node.get());
      }
    }
  }

  for (GridY y{0}; y < grid_->getRowCount(); y++) {
    for (GridX x{0}; x < grid_->getRowSiteCount(); x++) {
      Pixel& pixel = grid_->pixel(y, x);
      if (pixel.cell != nullptr && !pixel.cell->isFixed()) {
        pixel.cell = nullptr;
      }
    }
  }

  for (auto& node : network_->getNodes()) {
    if (node->getType() == Node::CELL && !node->isFixed() && node->isPlaced()) {
      if (conflicted.find(node.get()) == conflicted.end()) {
        // This cell is perfectly legal and has no conflicts.
        grid_->visitCellPixels(
            *node, false, [&](Pixel* pixel, [[maybe_unused]] bool padded) {
              pixel->cell = node.get();
              pixel->util = 1.0;
            });
        grid_->paintCellPadding(node.get());
      } else {
        // This cell is either illegal or was part of an overlap conflict.
        // Unplace it.
        unplaceCell(node.get());
      }
    }
  }
}

LegalSiteFinder Opendp::siteFinder() const
{
  return LegalSiteFinder(logger_,
                         grid_.get(),
                         arch_.get(),
                         drc_engine_.get(),
                         &regions_rtree_,
                         debug_observer_.get(),
                         {
                             .max_displacement_x = max_displacement_x_,
                             .max_displacement_y = max_displacement_y_,
                             .disallow_one_site_gaps = disallow_one_site_gaps_,
                         });
}

void Opendp::groupAssignCellRegions()
{
  const int64_t site_width = grid_->getSiteWidth().v;
  const GridX row_site_count = grid_->getRowSiteCount();
  const GridY row_count = grid_->getRowCount();

  for (auto& group : arch_->getRegions()) {
    int64_t total_site_area = 0;
    if (!group->getCells().empty()) {
      for (GridX x{0}; x < row_site_count; x++) {
        for (GridY y{0}; y < row_count; y++) {
          const Pixel* pixel = grid_->gridPixel(x, y);
          if (pixel->is_valid && grid_->pixelGroup(pixel) == group) {
            total_site_area += grid_->rowHeight(y).v * site_width;
          }
        }
      }
    }

    double cell_area = 0;
    for (Node* cell : group->getCells()) {
      cell_area += cell->area();

      for (const auto& rect : group->getRects()) {
        if (isInside(cell, rect)) {
          cell->setRegion(&rect);
        }
      }
      if (cell->getRegion() == nullptr) {
        cell->setRegion(group->getRects().data());
      }
    }
    group->setUtil(total_site_area ? cell_area / total_site_area : 0.0);
  }
}

void Opendp::groupInitPixels2()
{
  for (GridX x{0}; x < grid_->getRowSiteCount(); x++) {
    for (GridY y{0}; y < grid_->getRowCount(); y++) {
      const Rect sub(x.v * grid_->getSiteWidth().v,
                     grid_->gridYToDbu(y).v,
                     (x + 1).v * grid_->getSiteWidth().v,
                     grid_->gridYToDbu(y + 1).v);
      Pixel* pixel = grid_->gridPixel(x, y);
      for (auto& group : arch_->getRegions()) {
        for (const Rect& rect : group->getRects()) {
          if (!isInside(sub, rect) && checkOverlap(sub, rect)) {
            pixel->util = 0.0;
            pixel->cell = dummy_cell_.get();
            pixel->is_valid = false;
            debugPrint(logger_,
                       DPL,
                       "group",
                       1,
                       "Block pixel [({}, {}) on region boundary",
                       x.v,
                       y.v);
          }
        }
      }
    }
  }
}

odb::dbInst* Opendp::getAdjacentInstance(odb::dbInst* inst, bool left) const
{
  const Rect inst_rect = inst->getBBox()->getBox();
  DbuX x_dbu = left ? DbuX{inst_rect.xMin() - 1} : DbuX{inst_rect.xMax() + 1};
  x_dbu -= core_.xMin();
  GridX x = grid_->gridX(x_dbu);

  GridY y = grid_->gridSnapDownY(DbuY{inst_rect.yMin() - core_.yMin()});

  Pixel* pixel = grid_->gridPixel(x, y);

  odb::dbInst* adjacent_inst = nullptr;

  // do not return macros, endcaps and tapcells
  if (pixel != nullptr && pixel->cell && pixel->cell->getDbInst()->isCore()) {
    adjacent_inst = pixel->cell->getDbInst();
  }

  return adjacent_inst;
}

std::vector<dbInst*> Opendp::getAdjacentInstancesCluster(dbInst* inst) const
{
  const bool left = true;
  const bool right = false;
  std::vector<odb::dbInst*> adj_inst_cluster;

  odb::dbInst* left_inst = getAdjacentInstance(inst, left);
  while (left_inst != nullptr) {
    adj_inst_cluster.push_back(left_inst);
    // the right instance can be ignored, since it was added in the line above
    left_inst = getAdjacentInstance(left_inst, left);
  }

  std::ranges::reverse(adj_inst_cluster);
  adj_inst_cluster.push_back(inst);

  odb::dbInst* right_inst = getAdjacentInstance(inst, right);
  while (right_inst != nullptr) {
    adj_inst_cluster.push_back(right_inst);
    // the left instance can be ignored, since it was added in the line above
    right_inst = getAdjacentInstance(right_inst, right);
  }

  return adj_inst_cluster;
}

/* static */
bool Opendp::isInside(const Rect& cell, const Rect& box)
{
  return cell.xMin() >= box.xMin() && cell.xMax() <= box.xMax()
         && cell.yMin() >= box.yMin() && cell.yMax() <= box.yMax();
}

bool Opendp::checkOverlap(const Rect& cell, const Rect& box)
{
  return box.xMin() < cell.xMax() && box.xMax() > cell.xMin()
         && box.yMin() < cell.yMax() && box.yMax() > cell.yMin();
}

void Opendp::groupInitPixels()
{
  for (GridX x{0}; x < grid_->getRowSiteCount(); x++) {
    for (GridY y{0}; y < grid_->getRowCount(); y++) {
      Pixel* pixel = grid_->gridPixel(x, y);
      pixel->util = 0.0;
    }
  }
  for (auto& group : arch_->getRegions()) {
    if (group->getCells().empty()) {
      if (group->getId() != 0) {
        logger_->warn(
            DPL, 42, "No cells found in group {}. ", group->getName());
      }
      continue;
    }
    const DbuX site_width = grid_->getSiteWidth();
    for (const DbuRect rect : group->getRects()) {
      debugPrint(logger_,
                 DPL,
                 "detailed",
                 1,
                 "Group {} region [x{} y{}] [x{} y{}]",
                 group->getName(),
                 rect.xl.v,
                 rect.yl.v,
                 rect.xh.v,
                 rect.yh.v);
      const GridRect grid_rect{grid_->gridWithin(rect)};

      for (GridY k{grid_rect.ylo}; k < grid_rect.yhi; k++) {
        for (GridX l{grid_rect.xlo}; l < grid_rect.xhi; l++) {
          Pixel* pixel = grid_->gridPixel(l, k);
          pixel->util += 1.0;
        }
        if (rect.xl % site_width != 0) {
          Pixel* pixel = grid_->gridPixel(grid_rect.xlo, k);
          pixel->util
              -= (rect.xl % site_width).v / static_cast<double>(site_width.v);
        }
        if (rect.xh % site_width != 0) {
          Pixel* pixel = grid_->gridPixel(grid_rect.xhi - 1, k);
          pixel->util -= ((site_width - rect.xh) % site_width).v
                         / static_cast<double>(site_width.v);
        }
      }
    }
    for (const DbuRect rect : group->getRects()) {
      const GridRect grid_rect{grid_->gridWithin(rect)};

      for (GridY k{grid_rect.ylo}; k < grid_rect.yhi; k++) {
        for (GridX l{grid_rect.xlo}; l < grid_rect.xhi; l++) {
          // Assign group to each pixel.
          Pixel* pixel = grid_->gridPixel(l, k);
          if (pixel->util == 1.0) {
            grid_->setPixelGroup(pixel, group);
            pixel->is_valid = true;
            pixel->util = 1.0;
          } else if (pixel->util > 0.0 && pixel->util < 1.0) {
            pixel->cell = dummy_cell_.get();
            pixel->util = 0.0;
            pixel->is_valid = false;
          }
        }
      }
    }
  }
}

odb::Point Opendp::getOdbLocation(const Node* cell) const
{
  odb::dbBox* odb_bbox = cell->getDbInst()->getBBox();
  return {odb_bbox->xMin(), odb_bbox->yMin()};
}

odb::Point Opendp::getDplLocation(const Node* cell) const
{
  DbuX final_x{core_.xMin() + cell->getLeft()};
  DbuY final_y{core_.yMin() + cell->getBottom()};
  return {final_x.v, final_y.v};
}

int divRound(const int dividend, const int divisor)
{
  return round(static_cast<double>(dividend) / divisor);
}

int divCeil(const int dividend, const int divisor)
{
  return ceil(static_cast<double>(dividend) / divisor);
}

int divFloor(const int dividend, const int divisor)
{
  return dividend / divisor;
}

}  // namespace dpl

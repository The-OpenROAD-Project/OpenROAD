// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "LPFill.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "FillCommon.h"
#include "odb/db.h"
#include "ortools/linear_solver/linear_solver.h"

namespace fin {
namespace {
using operations_research::MPConstraint;
using operations_research::MPSolver;
using operations_research::MPVariable;
using Clock = std::chrono::steady_clock;

const char* solverStatus(const MPSolver::ResultStatus status)
{
  switch (status) {
    case MPSolver::OPTIMAL:
      return "optimal";
    case MPSolver::FEASIBLE:
      return "feasible";
    case MPSolver::INFEASIBLE:
      return "infeasible";
    case MPSolver::UNBOUNDED:
      return "unbounded";
    case MPSolver::ABNORMAL:
      return "abnormal";
    case MPSolver::MODEL_INVALID:
      return "invalid model";
    case MPSolver::NOT_SOLVED:
      return "not solved";
  }
  return "unknown";
}

void validateProblem(const FillLPProblem& problem)
{
  const size_t count = problem.tile_areas.size();
  if (count == 0 || problem.metal_areas.size() != count
      || problem.capacities.size() != count || problem.windows.empty()) {
    throw std::invalid_argument(
        "LP input must have matching tile arrays and nonempty windows.");
  }
  for (size_t i = 0; i < count; ++i) {
    if (!std::isfinite(problem.tile_areas[i]) || problem.tile_areas[i] <= 0
        || !std::isfinite(problem.metal_areas[i]) || problem.metal_areas[i] < 0
        || !std::isfinite(problem.capacities[i]) || problem.capacities[i] < 0) {
      throw std::invalid_argument(
          "LP areas must be finite and nonnegative, with positive tile areas.");
    }
  }
  for (const auto& window : problem.windows) {
    if (window.tiles.empty()) {
      throw std::invalid_argument("LP windows must contain at least one tile.");
    }
    auto indices = window.tiles;
    std::ranges::sort(indices);
    if (indices.back() >= count
        || std::adjacent_find(indices.begin(), indices.end())
               != indices.end()) {
      throw std::invalid_argument(
          "LP windows must reference distinct valid tiles.");
    }
  }
}

double tileFillUpperBound(const FillLPProblem& problem,
                          const LPFillOptions& options,
                          const size_t tile)
{
  return std::min(problem.capacities[tile],
                  std::max(options.max_tile_density * problem.tile_areas[tile]
                               - problem.metal_areas[tile],
                           0.0));
}

MPVariable* makeTileFillVariable(MPSolver& solver,
                                 const FillLPProblem& problem,
                                 const size_t tile,
                                 const LPFillOptions& options,
                                 const double scale,
                                 FillLPSolution& solution)
{
  const double requested
      = std::max(options.min_tile_density * problem.tile_areas[tile]
                     - problem.metal_areas[tile],
                 0.0);
  const double upper = tileFillUpperBound(problem, options, tile);
  const double lower = std::min(requested, upper);
  solution.relaxed_tiles += lower < requested;
  return solver.MakeNumVar(
      lower / scale, upper / scale, "fill_" + std::to_string(tile));
}

bool addWindowConstraints(MPSolver& solver,
                          const FillLPProblem& problem,
                          const size_t window_index,
                          const LPFillOptions& options,
                          const std::vector<MPVariable*>& fills,
                          MPVariable* minimum_density,
                          const double scale,
                          FillLPSolution& solution)
{
  const auto& window = problem.windows[window_index];
  double area = 0.0;
  double metal = 0.0;
  double capacity = 0.0;
  double tile_minimum = 0.0;
  for (const size_t tile : window.tiles) {
    area += problem.tile_areas[tile];
    metal += problem.metal_areas[tile];
    capacity += tileFillUpperBound(problem, options, tile);
    tile_minimum += fills[tile]->lb();
  }
  const double requested = std::max(options.min_density * area - metal, 0.0);
  const double lower = std::min(requested, capacity);
  const double upper
      = std::max(options.max_density * area - metal, 0.0) / scale;
  if (tile_minimum > upper + 1e-9) {
    std::ostringstream message;
    message << "Conflicting density bounds in window " << window_index
            << ": tile lower bounds require at least " << tile_minimum * scale
            << " DBU^2 of fill, but -max_density " << options.max_density
            << " permits only " << upper * scale
            << " DBU^2. Reduce -min_tile_density (currently "
            << options.min_tile_density << ") or increase -max_density.";
    solution.status = message.str();
    return false;
  }
  MPConstraint* bounds = solver.MakeRowConstraint(
      lower / scale, upper, "window_" + std::to_string(window_index));
  MPConstraint* objective_bound = nullptr;
  if (minimum_density != nullptr) {
    objective_bound
        = solver.MakeRowConstraint(-metal / scale,
                                   solver.infinity(),
                                   "minimum_" + std::to_string(window_index));
    objective_bound->SetCoefficient(minimum_density, -area / scale);
  }
  for (const size_t tile : window.tiles) {
    bounds->SetCoefficient(fills[tile], 1.0);
    if (objective_bound != nullptr) {
      objective_bound->SetCoefficient(fills[tile], 1.0);
    }
  }
  if (lower < requested) {
    ++solution.relaxed_windows;
    solution.relaxed_minimums.push_back(
        {window_index, (metal + lower) / area, requested, capacity});
  }
  return true;
}

struct LayerCandidates
{
  FillLPProblem problem;
  std::vector<std::vector<Rectangle>> candidates;
  std::vector<Polygon90Set> available;
};

LayerCandidates prepareLayer(odb::dbBlock* block,
                             odb::dbTechLayer* layer,
                             const FillGrid& grid,
                             const FillShapesConfig& config,
                             const int num_threads)
{
  Polygon90Set metal = collectLayerMetal(block, layer);
  std::vector<Rectangle> rectangles;
  metal.get_rectangles(rectangles);
  LayerCandidates result;
  result.problem.metal_areas = grid.metalAreas(rectangles, num_threads);
  const auto [space_x, space_y] = getSpacing(layer, config);
  Polygon90Set blocked = collectNonFillShapes(block, layer);
  blocked = blocked + config.space_to_non_fill;
  auto existing_fill = collectFillShapes(block, layer);
  bloat(existing_fill, space_x, space_x, space_y, space_y);
  blocked += existing_fill;
  rectangles.clear();
  blocked.get_rectangles(rectangles);
  auto obstacles = grid.partition(rectangles);
  const size_t count = grid.tiles().size();
  result.candidates.resize(count);
  result.available.resize(count);
  result.problem.capacities.resize(count);
  result.problem.tile_areas.resize(count);
  result.problem.windows = grid.windows();
  result.problem.fill_spacing = odb::Point(space_x, space_y);
  const int64_t manufacturing_grid
      = std::max(block->getDb()->getTech()->getManufacturingGrid(), 1);
  // The two grid-rounded half margins provide the inter-tile fill spacing.
  const auto half_margin = [manufacturing_grid](const int spacing) {
    return static_cast<int>((int64_t{spacing} + 2 * manufacturing_grid - 1)
                            / (2 * manufacturing_grid) * manufacturing_grid);
  };
  const int margin_x = half_margin(space_x);
  const int margin_y = half_margin(space_y);
  forEachFillTile(count, num_threads, [&](const size_t i) {
    const auto& tile = grid.tiles()[i];
    Polygon90Set area;
    area.insert(makeRect(tile.xMin(), tile.yMin(), tile.xMax(), tile.yMax()));
    shrink(area, margin_x, margin_x, margin_y, margin_y);
    area -= obstacles[i];
    pruneFillArea(area, layer, config);
    result.candidates[i] = makeFillCandidates(area, layer, config);
    for (const auto& candidate : result.candidates[i]) {
      result.problem.capacities[i] += rectangleArea(candidate);
    }
    result.problem.tile_areas[i] = static_cast<double>(tile.area());
    result.available[i] = std::move(area);
  });
  return result;
}

std::vector<std::vector<Rectangle>> selectLayerCandidates(
    const LayerCandidates& candidates,
    odb::dbTechLayer* layer,
    const FillShapesConfig& config,
    const std::vector<double>& targets,
    const LPFillOptions& options)
{
  return selectLPFillCandidates(candidates.problem,
                                candidates.candidates,
                                targets,
                                options,
                                [&](const size_t tile,
                                    const std::vector<Rectangle>& placed,
                                    const double required,
                                    const double maximum) {
                                  return makeFillAlternatives(
                                      candidates.available[tile],
                                      layer,
                                      config,
                                      placed,
                                      required,
                                      maximum);
                                });
}

struct PlacedLayer
{
  std::vector<double> metal_areas;
  double area = 0.0;
  size_t fill_count = 0;
};

PlacedLayer insertLayerFills(
    odb::dbBlock* block,
    odb::dbTechLayer* layer,
    const std::vector<std::vector<Rectangle>>& selected,
    const std::vector<double>& metal_areas,
    const int num_masks,
    std::vector<odb::dbFill*>& created)
{
  PlacedLayer result{metal_areas};
  const int masks = std::max(num_masks, 1);
  for (size_t i = 0; i < selected.size(); ++i) {
    for (const auto& rectangle : selected[i]) {
      const int mask = masks == 1 ? 0 : result.fill_count % masks + 1;
      created.push_back(odb::dbFill::create(block,
                                            false,
                                            mask,
                                            layer,
                                            xl(rectangle),
                                            yl(rectangle),
                                            xh(rectangle),
                                            yh(rectangle)));
      const double area = rectangleArea(rectangle);
      result.metal_areas[i] += area;
      result.area += area;
      ++result.fill_count;
    }
  }
  return result;
}

struct LayerFillStatistics
{
  FillDensitySummary density;
  double area_um2;
  size_t fill_count;
  double prepare_seconds;
  double solve_seconds;
  double placement_seconds;
};

void reportWindowDensity(utl::Logger* logger,
                         odb::dbTechLayer* layer,
                         const size_t count,
                         const double minimum,
                         const double maximum,
                         const FillDensitySummary& before,
                         const FillDensitySummary& after)
{
  logger->info(utl::FIN,
               22,
               "LP density: layer={}, scope=window, count={}, "
               "requested=[{:.4f}%, {:.4f}%].",
               layer->getConstName(),
               count,
               minimum * 100,
               maximum * 100);
  const auto report
      = [&](const char* phase, const FillDensitySummary& summary) {
          logger->info(utl::FIN,
                       23,
                       "  {}: min={:.4f}%, max={:.4f}%, mean={:.4f}%, "
                       "range={:.4f} pp, below_minimum={}, above_maximum={}.",
                       phase,
                       summary.minimum * 100,
                       summary.maximum * 100,
                       summary.mean * 100,
                       (summary.maximum - summary.minimum) * 100,
                       summary.below_minimum,
                       summary.above_maximum);
        };
  report("before fill", before);
  report("after fill", after);
}

void reportLayerFill(utl::Logger* logger,
                     odb::dbTechLayer* layer,
                     const LPFillOptions& options,
                     const FillLPSolution& solution,
                     const size_t window_count,
                     const LayerFillStatistics& statistics)
{
  if (solution.relaxed_tiles != 0) {
    logger->warn(utl::FIN,
                 19,
                 "Layer {}: {} tile lower bounds are limited by candidate "
                 "capacity; requested minimum tile density is {:.6f}.",
                 layer->getConstName(),
                 solution.relaxed_tiles,
                 options.min_tile_density);
  }
  if (solution.relaxed_windows != 0) {
    logger->warn(utl::FIN,
                 15,
                 "Layer {}: {} of {} window lower bounds are limited by "
                 "candidate capacity or tile density upper bounds; "
                 "requested minimum density is {:.6f}.",
                 layer->getConstName(),
                 solution.relaxed_windows,
                 window_count,
                 options.min_density);
  }
  for (const auto& window : solution.relaxed_minimums) {
    debugPrint(logger,
               utl::FIN,
               "lp_fill",
               1,
               "Layer {}, window {}: requested_minimum={:.6f}, "
               "effective_minimum={:.6f}, "
               "required_fill={:.6f} DBU^2, available_fill={:.6f} DBU^2.",
               layer->getConstName(),
               window.window_index,
               options.min_density,
               window.effective_density,
               window.requested_fill_area,
               window.available_fill_area);
  }
  logger->info(utl::FIN,
               16,
               "LP fill: layer={}, objective={}, solver={}, iterations={}, "
               "fills={}, area={:.6f} um^2, "
               "density_min={:.6f}, density_max={:.6f}, below_minimum={}, "
               "above_maximum={}, "
               "prepare={:.3f}s, solve={:.3f}s, placement={:.3f}s.",
               layer->getConstName(),
               options.objective,
               options.solver,
               solution.iterations,
               statistics.fill_count,
               statistics.area_um2,
               statistics.density.minimum,
               statistics.density.maximum,
               statistics.density.below_minimum,
               statistics.density.above_maximum,
               statistics.prepare_seconds,
               statistics.solve_seconds,
               statistics.placement_seconds);
}

struct WindowFillBounds
{
  std::vector<std::vector<size_t>> by_tile;
  std::vector<double> metal;
  std::vector<double> minimum;
  std::vector<double> maximum;
};

WindowFillBounds makeWindowFillBounds(const FillLPProblem& problem,
                                      const std::vector<double>& placed,
                                      const LPFillOptions& options)
{
  WindowFillBounds result;
  result.by_tile.resize(placed.size());
  for (size_t w = 0; w < problem.windows.size(); ++w) {
    double area = 0.0;
    double original = 0.0;
    double metal = 0.0;
    for (const size_t tile : problem.windows[w].tiles) {
      result.by_tile[tile].push_back(w);
      area += problem.tile_areas[tile];
      original += problem.metal_areas[tile];
      metal += problem.metal_areas[tile] + placed[tile];
    }
    result.metal.push_back(metal);
    result.minimum.push_back(options.min_density * area);
    result.maximum.push_back(std::max(original, options.max_density * area));
  }
  return result;
}

bool respectsFillSpacing(const Rectangle& candidate,
                         const std::vector<Rectangle>& selected,
                         const odb::Point& spacing)
{
  return std::all_of(selected.begin(), selected.end(), [&](const auto& shape) {
    return int64_t{xl(candidate)} - xh(shape) >= spacing.x()
           || int64_t{xl(shape)} - xh(candidate) >= spacing.x()
           || int64_t{yl(candidate)} - yh(shape) >= spacing.y()
           || int64_t{yl(shape)} - yh(candidate) >= spacing.y();
  });
}

void repairAlternativeCandidates(const FillLPProblem& problem,
                                 const FillCandidateGenerator& generate,
                                 const LPFillOptions& options,
                                 WindowFillBounds& windows,
                                 std::vector<std::vector<Rectangle>>& selected,
                                 std::vector<double>& placed)
{
  for (const bool tile_only : {true, false}) {
    for (size_t tile = 0; tile < selected.size(); ++tile) {
      if (problem.capacities[tile] == 0) {
        continue;
      }
      const auto required = [&] {
        double deficit
            = tile_only ? options.min_tile_density * problem.tile_areas[tile]
                              - problem.metal_areas[tile] - placed[tile]
                        : 0.0;
        if (!tile_only) {
          for (const size_t w : windows.by_tile[tile]) {
            deficit = std::max(deficit, windows.minimum[w] - windows.metal[w]);
          }
        }
        return std::max(deficit, 0.0);
      };
      const auto available = [&] {
        double slack
            = std::max(problem.metal_areas[tile],
                       options.max_tile_density * problem.tile_areas[tile])
              - problem.metal_areas[tile] - placed[tile];
        for (const size_t w : windows.by_tile[tile]) {
          slack = std::min(slack, windows.maximum[w] - windows.metal[w]);
        }
        return slack;
      };
      while (required() > 0 && available() > 0) {
        const auto candidates
            = generate(tile, selected[tile], required(), available());
        bool added = false;
        for (const auto& candidate : candidates) {
          if (required() <= 0) {
            break;
          }
          const double area = rectangleArea(candidate);
          if (area <= 0 || area > available()
              || !respectsFillSpacing(
                  candidate, selected[tile], problem.fill_spacing)) {
            continue;
          }
          selected[tile].push_back(candidate);
          placed[tile] += area;
          for (const size_t w : windows.by_tile[tile]) {
            windows.metal[w] += area;
          }
          added = true;
        }
        if (!added) {
          break;
        }
      }
    }
  }
}
}  // namespace

std::vector<std::vector<Rectangle>> selectLPFillCandidates(
    const FillLPProblem& problem,
    const std::vector<std::vector<Rectangle>>& candidates,
    const std::vector<double>& targets,
    const LPFillOptions& options,
    const FillCandidateGenerator& alternatives)
{
  const size_t count = candidates.size();
  std::vector<std::vector<Rectangle>> selected(count);
  std::vector<std::vector<size_t>> remaining(count);
  std::vector<double> placed(count, 0.0);
  forEachFillTile(count, options.num_threads, [&](const size_t tile) {
    for (size_t i = 0; i < candidates[tile].size(); ++i) {
      const double area = rectangleArea(candidates[tile][i]);
      if (placed[tile] + area <= targets[tile]) {
        selected[tile].push_back(candidates[tile][i]);
        placed[tile] += area;
      } else {
        remaining[tile].push_back(i);
      }
    }
  });
  auto windows = makeWindowFillBounds(problem, placed, options);
  const auto& tile_windows = windows.by_tile;
  auto& window_metal = windows.metal;
  const auto& window_min = windows.minimum;
  const auto& window_max = windows.maximum;
  // Repair tile minima first so window repair accounts for those additions.
  for (const bool tile_only : {true, false}) {
    for (size_t tile = 0; tile < count; ++tile) {
      const double tile_min
          = options.min_tile_density * problem.tile_areas[tile];
      const double tile_max
          = std::max(problem.metal_areas[tile],
                     options.max_tile_density * problem.tile_areas[tile]);
      std::erase_if(remaining[tile], [&](const size_t i) {
        const double metal = problem.metal_areas[tile] + placed[tile];
        const bool needed = tile_only
                                ? metal < tile_min
                                : std::any_of(
                                      tile_windows[tile].begin(),
                                      tile_windows[tile].end(),
                                      [&](const size_t w) {
                                        return window_metal[w] < window_min[w];
                                      });
        if (!needed) {
          return false;
        }
        const auto& candidate = candidates[tile][i];
        const double area = rectangleArea(candidate);
        if (metal + area > tile_max
            || std::any_of(tile_windows[tile].begin(),
                           tile_windows[tile].end(),
                           [&](const size_t w) {
                             return window_metal[w] + area > window_max[w];
                           })) {
          return false;
        }
        selected[tile].push_back(candidate);
        placed[tile] += area;
        for (const size_t w : tile_windows[tile]) {
          window_metal[w] += area;
        }
        return true;
      });
    }
  }
  if (alternatives) {
    repairAlternativeCandidates(
        problem, alternatives, options, windows, selected, placed);
  }
  return selected;
}

void validateLPFillOptions(const LPFillOptions& options)
{
  if (options.rules_file.empty()) {
    throw std::invalid_argument("A fill rules file is required.");
  }
  if (options.objective != "min_fill" && options.objective != "min_var") {
    throw std::invalid_argument("Objective must be min_fill or min_var.");
  }
  if (options.solver != "glop" && options.solver != "pdlp") {
    throw std::invalid_argument("Solver must be glop or pdlp.");
  }
  if (options.num_threads < 1) {
    throw std::invalid_argument("Thread count must be positive.");
  }
  if (!std::isfinite(options.window_size) || options.window_size <= 0) {
    throw std::invalid_argument("Window size must be finite and positive.");
  }
  if (options.resolution < 1) {
    throw std::invalid_argument("Resolution must be a positive integer.");
  }
  if (!std::isfinite(options.min_density) || !std::isfinite(options.max_density)
      || options.min_density < 0 || options.max_density > 1
      || options.min_density > options.max_density) {
    throw std::invalid_argument(
        "Density bounds must satisfy 0 <= min_density <= max_density <= 1.");
  }
  if (!std::isfinite(options.min_tile_density)
      || !std::isfinite(options.max_tile_density)
      || options.min_tile_density < 0 || options.max_tile_density > 1
      || options.min_tile_density > options.max_tile_density) {
    throw std::invalid_argument(
        "Tile density bounds must satisfy 0 <= min_tile_density <= "
        "max_tile_density <= 1.");
  }
}

FillLPSolution solveFillLP(const FillLPProblem& problem,
                           const LPFillOptions& options)
{
  validateLPFillOptions(options);
  validateProblem(problem);
  FillLPSolution solution;
  std::unique_ptr<MPSolver> solver(
      MPSolver::CreateSolver(options.solver == "glop" ? "GLOP" : "PDLP"));
  if (solver == nullptr) {
    solution.status
        = "Requested LP solver '" + options.solver + "' is unavailable.";
    return solution;
  }
  if (options.solver == "pdlp") {
    const auto status = solver->SetNumThreads(options.num_threads);
    if (!status.ok()) {
      solution.status = "Cannot configure PDLP with "
                        + std::to_string(options.num_threads)
                        + " thread(s): " + status.ToString();
      return solution;
    }
  }
  const double scale = *std::ranges::max_element(problem.tile_areas);
  std::vector<MPVariable*> fills;
  for (size_t i = 0; i < problem.tile_areas.size(); ++i) {
    fills.push_back(
        makeTileFillVariable(*solver, problem, i, options, scale, solution));
  }
  MPVariable* minimum = options.objective == "min_var"
                            ? solver->MakeNumVar(0.0, 1.0, "minimum_density")
                            : nullptr;
  for (size_t i = 0; i < problem.windows.size(); ++i) {
    if (!addWindowConstraints(
            *solver, problem, i, options, fills, minimum, scale, solution)) {
      return solution;
    }
  }
  auto* objective = solver->MutableObjective();
  if (minimum != nullptr) {
    objective->SetCoefficient(minimum, 1.0);
    objective->SetMaximization();
  } else {
    for (const auto* fill : fills) {
      objective->SetCoefficient(fill, 1.0);
    }
    objective->SetMinimization();
  }
  const auto status = solver->Solve();
  solution.status = solverStatus(status);
  solution.iterations = solver->iterations();
  solution.solved = status == MPSolver::OPTIMAL;
  if (solution.solved) {
    for (size_t i = 0; i < fills.size(); ++i) {
      solution.fill_areas.push_back(std::clamp(
          fills[i]->solution_value() * scale, 0.0, problem.capacities[i]));
    }
  }
  return solution;
}

LPFill::LPFill(odb::dbDatabase* db, utl::Logger* logger)
    : db_(db), logger_(logger)
{
}

void LPFill::fill(const LPFillOptions& options)
{
  validateLPFillOptions(options);
  if (db_->getTech() == nullptr || db_->getChip() == nullptr
      || db_->getChip()->getBlock() == nullptr) {
    logger_->error(utl::FIN, 11, "lp_fill requires a loaded design.");
  }
  auto* block = db_->getChip()->getBlock();
  const auto area = resolveFillArea(block, options.area);
  const auto grid_config
      = makeDensityGridConfig(db_->getTech(),
                              area,
                              options.window_size,
                              options.resolution,
                              "lp_fill",
                              options.area.empty() ? "core" : "specified area",
                              logger_);
  const FillGrid grid(
      area,
      odb::Point(grid_config.window_size, grid_config.window_size),
      odb::Point(grid_config.tile_size, grid_config.tile_size));
  const auto layers
      = loadFillRules(options.rules_file.c_str(), db_->getTech(), logger_);
  std::vector<odb::dbFill*> created;
  try {
    for (auto* layer : db_->getTech()->getLayers()) {
      const auto it = layers.find(layer);
      if (it != layers.end()) {
        auto config = it->second;
        config.non_opc.pattern_origin = area.ll();
        validateFillShapes(config.non_opc);
        fillLayer(block, layer, grid, config, options, created);
      }
    }
  } catch (...) {
    for (auto* fill : created) {
      odb::dbFill::destroy(fill);
    }
    throw;
  }
}

void LPFill::fillLayer(odb::dbBlock* block,
                       odb::dbTechLayer* layer,
                       const FillGrid& grid,
                       const FillLayerConfig& config,
                       const LPFillOptions& options,
                       std::vector<odb::dbFill*>& created)
{
  if (config.has_opc) {
    logger_->error(
        utl::FIN,
        13,
        "lp_fill supports non-OPC rules only; layer {} has OPC rules.",
        layer->getConstName());
  }
  const auto start = Clock::now();
  warnUncharacterizedWindows(
      block, layer, grid, "lp_fill", options.num_threads, logger_);
  auto candidates
      = prepareLayer(block, layer, grid, config.non_opc, options.num_threads);
  const auto prepared = Clock::now();
  const auto solution = solveFillLP(candidates.problem, options);
  const auto solved = Clock::now();
  if (!solution.solved) {
    logger_->error(utl::FIN,
                   14,
                   "LP fill failed on layer {}: {}. No fill from this command "
                   "is retained.",
                   layer->getConstName(),
                   solution.status);
  }
  const auto selected = selectLayerCandidates(
      candidates, layer, config.non_opc, solution.fill_areas, options);
  const auto placed = insertLayerFills(block,
                                       layer,
                                       selected,
                                       candidates.problem.metal_areas,
                                       config.num_masks,
                                       created);
  const auto summary
      = summarizeFillDensity(grid.windowDensities(placed.metal_areas),
                             options.min_density,
                             options.max_density);
  if (summary.below_minimum != 0) {
    logger_->warn(utl::FIN,
                  35,
                  "Layer {}: {} of {} windows remain below the requested "
                  "minimum density after discrete fill repair. Remaining "
                  "candidates cannot be added without exceeding tile or window "
                  "maximum densities, or candidate capacity is exhausted.",
                  layer->getConstName(),
                  summary.below_minimum,
                  grid.windows().size());
  }
  const auto before_summary = summarizeFillDensity(
      grid.windowDensities(candidates.problem.metal_areas),
      options.min_density,
      options.max_density);
  reportWindowDensity(logger_,
                      layer,
                      grid.windows().size(),
                      options.min_density,
                      options.max_density,
                      before_summary,
                      summary);
  const auto placed_time = Clock::now();
  const auto seconds = [](const auto from, const auto to) {
    return std::chrono::duration<double>(to - from).count();
  };
  const double dbu = db_->getTech()->getDbUnitsPerMicron();
  reportLayerFill(logger_,
                  layer,
                  options,
                  solution,
                  grid.windows().size(),
                  {summary,
                   placed.area / (dbu * dbu),
                   placed.fill_count,
                   seconds(start, prepared),
                   seconds(prepared, solved),
                   seconds(solved, placed_time)});
}
}  // namespace fin

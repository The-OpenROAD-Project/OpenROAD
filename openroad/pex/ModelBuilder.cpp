// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/ModelBuilder.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <ios>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "fsv/Scene.h"
#include "fsv/Solver.h"
#include "fsv/Stack.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/Patterns.h"
#include "utl/ThreadPool.h"

namespace pex {

namespace {

// Each of `factors` times `unit`.
std::vector<double> scaled(const std::vector<double>& factors,
                           const double unit)
{
  std::vector<double> out;
  out.reserve(factors.size());
  for (const double factor : factors) {
    out.push_back(factor * unit);
  }
  return out;
}

// `grid` extended past its last value to `reach` in steps of at most the
// ratio `step`, evenly in the logarithm.
void extendGrid(std::vector<double>& grid,
                const double reach,
                const double step)
{
  if (!(step > 1) || !std::isfinite(step)) {
    throw std::invalid_argument("a reach step must be finite and above 1");
  }
  if (grid.empty() || grid.back() <= 0 || reach <= grid.back() * 1.05) {
    return;
  }
  const double last = grid.back();
  const int step_count = static_cast<int>(
      std::ceil(std::log(reach / last) / std::log(step) - 1e-9));
  for (int i = 1; i <= step_count; i++) {
    grid.push_back(
        last * std::pow(reach / last, static_cast<double>(i) / step_count));
  }
}

// A reach option must be finite and not negative; 0 adds no grid points.
void requireReach(const char* name, const double reach)
{
  if (!(reach >= 0) || !std::isfinite(reach)) {
    throw std::invalid_argument(std::string(name)
                                + " must be finite and not negative");
  }
}

// A conductor a wire can be on: the stack's, with a minimum width and
// spacing, and off the ground plane.
const fsv::Stack::Conductor& requireConductor(const fsv::Stack& stack,
                                              const Layer layer)
{
  const fsv::Stack::Conductor& conductor = stack.conductor(layer);
  if (conductor.min_width <= 0 || conductor.min_spacing <= 0) {
    throw std::invalid_argument("conductor " + conductor.name
                                + " needs a minimum width and spacing");
  }
  if (conductor.bottom <= 0) {
    throw std::invalid_argument("conductor " + conductor.name
                                + " sits on the ground plane");
  }
  return conductor;
}

// The options' layers, when given, must all be in the stack: a misspelled
// name would otherwise drop a layer silently.
void requireLayers(const fsv::Stack& stack, const BuildOptions& options)
{
  for (const std::string& name : options.layers) {
    if (!stack.isConductor(stack.layer(name))) {
      throw std::invalid_argument("the stack has no conductor " + name);
    }
  }
}

// Whether a layer takes part: not on the ground plane, and among the
// options' layers when those are given.
bool usable(const fsv::Stack& stack,
            const BuildOptions& options,
            const Layer layer)
{
  const fsv::Stack::Conductor& conductor = stack.conductor(layer);
  if (conductor.bottom <= 0) {
    return false;
  }
  return options.layers.empty()
         || std::ranges::find(options.layers, conductor.name)
                != options.layers.end();
}

// The covers by depth and far factors.
std::vector<Layer> fixedCovers(const fsv::Stack& stack,
                               const BuildOptions& options,
                               const Layer layer,
                               const std::vector<Layer>& layers,
                               const int depth)
{
  requireLayers(stack, options);
  std::vector<Layer> out{Layer()};
  std::vector<Layer> far;  // usable layers past the depth, nearest first
  for (const Layer cover : layers) {
    if (!usable(stack, options, cover)) {
      continue;
    }
    if (std::cmp_less_equal(out.size(), depth)) {
      out.push_back(cover);
    } else {
      far.push_back(cover);
    }
  }
  if (far.empty() || options.far_cover_factors.empty()) {
    return out;
  }
  // The far layers nearest in distance to the factors' targets, and the
  // farthest, each once, nearest first.
  const double first = coverDistance(stack, layer, far.front());
  std::vector<Layer> picked{far.back()};
  for (const double factor : options.far_cover_factors) {
    const double target = logCoverDistance(first) + std::log(factor);
    Layer best;
    double best_error = 0;
    for (const Layer cover : far) {
      const double error = std::abs(
          logCoverDistance(coverDistance(stack, layer, cover)) - target);
      if (!best.valid() || error < best_error) {
        best = cover;
        best_error = error;
      }
    }
    if (std::ranges::find(picked, best) == picked.end()) {
      picked.push_back(best);
    }
  }
  for (const Layer cover : far) {
    if (std::ranges::find(picked, cover) != picked.end()) {
      out.push_back(cover);
    }
  }
  return out;
}

// The name a model key holds for a layer: "" for none (the substrate
// below, open above).
std::string keyName(const fsv::Stack& stack, const Layer layer)
{
  return layer.valid() ? stack.name(layer) : std::string();
}

// A table the model holds already is reused by a resumed build, as long
// as it is on the grid the options would build; one on another grid came
// from another build and would make the model inconsistent.
// Grids are compared at the model file's precision (seven significant
// digits), so a table read back from a saved model matches the grid the
// same options compute.
void requireGrid(const std::string& what,
                 const std::vector<double>& have,
                 const std::vector<double>& want)
{
  bool same = have.size() == want.size();
  for (size_t i = 0; same && i < have.size(); i++) {
    same = std::abs(have[i] - want[i])
           <= 1e-6 * std::max(std::abs(have[i]), std::abs(want[i]));
  }
  if (!same) {
    throw std::invalid_argument("the model holds a " + what
                                + " built on another grid; a build resumes "
                                  "only from a model built with the same "
                                  "options");
  }
}

// The reach factors ascend strictly from 0, so the reach grid starts at a
// crossing ending flush with the wire.
void requireReachFactors(const BuildOptions& options)
{
  const std::vector<double>& factors = options.reach_factors;
  if (factors.empty() || factors.front() != 0
      || std::ranges::adjacent_find(factors, std::greater_equal<>())
             != factors.end()
      || !std::isfinite(factors.back())) {
    throw std::invalid_argument(
        "the reach factors must ascend from 0 and be finite");
  }
}

fsv::SolveOptions solveOptions(const double tol)
{
  fsv::SolveOptions options;
  options.tol_total = tol;
  options.tol_coupling = tol;
  return options;
}

// A single-threaded solver seeded for one job, so a job's result does not
// depend on which thread runs it.
fsv::Solver jobSolver(const BuildOptions& options, const int job)
{
  fsv::SolverOptions solver_options;
  solver_options.threads = 1;
  solver_options.seed
      = options.seed ^ (0x9E3779B97F4A7C15ull * static_cast<uint64_t>(job + 1));
  return fsv::Solver(solver_options);
}

// Runs `count` jobs on the options' threads, reporting progress.
void runJobs(const BuildOptions& options,
             const int count,
             const std::function<void(int job, fsv::Solver& solver)>& run)
{
  if (count == 0) {
    return;  // a resumed build with nothing left
  }
  int done = 0;
  std::mutex progress_mutex;
  // The caller only waits, so every requested thread is a worker.
  utl::ThreadPool pool(std::max(1, options.threads));
  std::vector<int> jobs(count);
  for (int i = 0; i < count; i++) {
    jobs[i] = i;
  }
  pool.parallelFor(jobs, [&](const int job) {
    fsv::Solver solver = jobSolver(options, job);
    run(job, solver);
    if (options.progress) {
      const std::scoped_lock lock(progress_mutex);
      options.progress(++done, count);
    }
  });
}

// The per-unit-length capacitances of the lateral pattern: a wire of the
// layer at a width, its neighbors at spacings (none when negative), and a
// plane on each cover (none when no layer).
LateralCap solveSection(const fsv::Stack& stack,
                        const Layer layer,
                        const double width,
                        const double left,
                        const double right,
                        const Layer below,
                        const Layer above,
                        const BuildOptions& options,
                        fsv::Solver& solver,
                        const double tol)
{
  LateralPattern pattern;
  pattern.layer = layer;
  pattern.width = width;
  pattern.left = left;
  pattern.right = right;
  pattern.below = below;
  pattern.above = above;
  pattern.extent = options.extent;
  const LateralPattern::Section section = pattern.build(stack);
  const fsv::Scene2D scene(section.geometry, stack);
  const fsv::CapRow row = solver.solve(scene, section.wire, solveOptions(tol));
  auto coupling = [&](const NetIndex net) {
    return net != kNullNetIndex ? row.coupling(net) : 0.0;
  };
  LateralCap cap;
  cap.left = coupling(section.left);
  cap.right = coupling(section.right);
  cap.below = coupling(section.below);
  cap.above = coupling(section.above);
  cap.ground = row.total() - cap.left - cap.right - cap.below - cap.above;
  return cap;
}

}  // namespace

namespace {

// The stack's dielectrics, conductors and vias as fingerprint text.
void stackLayers(const fsv::Stack& stack, std::ostringstream& text)
{
  for (const fsv::Stack::Dielectric& dielectric : stack.dielectrics()) {
    text << 'd' << dielectric.name << ' ' << dielectric.bottom << ' '
         << dielectric.top << ' ' << dielectric.eps << '|';
  }
  for (const fsv::Stack::Conductor& conductor : stack.conductors()) {
    text << 'c' << conductor.name << ' ' << conductor.bottom << ' '
         << conductor.top << ' ' << conductor.min_width << ' '
         << conductor.min_spacing;
    for (const fsv::Stack::ConformalDielectric& conformal :
         conductor.conformals) {
      text << " [" << conformal.name << ' ' << conformal.side_thickness << ' '
           << conformal.top_thickness << ' ' << conformal.eps << ']';
    }
    text << '|';
  }
  for (const fsv::Stack::Via& via : stack.vias()) {
    text << 'v' << via.name << ' ' << stack.name(via.upper) << ' '
         << (via.lower.valid() ? stack.name(via.lower) : "SUBSTRATE") << '|';
  }
}

// FNV-1a, so the fingerprint is the same on every platform and standard
// library; std::hash is not.
std::string hashText(const std::string& text)
{
  uint64_t hash = 0xcbf29ce484222325ull;
  for (const unsigned char byte : text) {
    hash = (hash ^ byte) * 0x100000001b3ull;
  }
  std::ostringstream hex;
  hex << std::hex << hash;
  return hex.str();
}

}  // namespace

std::string stackFingerprint(const fsv::Stack& stack)
{
  std::ostringstream text;
  text.precision(17);
  text << stack.technology() << '|' << stack.backgroundEps() << '|';
  stackLayers(stack, text);
  return hashText(text.str());
}

std::string buildFingerprint(const fsv::Stack& stack,
                             const BuildOptions& options)
{
  // A canonical text of the inputs, hashed.
  std::ostringstream text;
  text.precision(17);
  text << stack.technology() << '|' << stack.backgroundEps() << '|';
  for (const std::string& name : options.layers) {
    text << 'l' << name << '|';
  }
  stackLayers(stack, text);
  auto list = [&](const char* name, const std::vector<double>& values) {
    text << name;
    for (const double value : values) {
      text << ' ' << value;
    }
    text << '|';
  };
  list("w", options.width_factors);
  list("s", options.spacing_factors);
  text << "lr " << options.lateral_reach << ' '
       << options.lateral_reach_one_sided << ' ' << options.lateral_reach_step
       << " dr " << options.diagonal_reach << '|';
  list("rf", options.reach_factors);
  list("cw", options.crossing_width_factors);
  list("cf", options.coverages);
  list("dw", options.diagonal_width_factors);
  list("dg", options.diagonal_gap_factors);
  list("ds", options.diagonal_spacing_factors);
  list("df", options.diagonal_far_spacing_factors);
  list("xs", options.crossing_spacing_factors);
  list("es", options.end_spacing_factors);
  list("ff", options.facing_factors);
  // Only the cover settings in use: the tolerance, or the depths and far
  // factors.
  if (options.cover_tolerance > 0) {
    text << 'c' << options.cover_tolerance << '|';
  } else {
    list("fc", options.far_cover_factors);
    text << 'd' << options.below_depth << ' ' << options.above_depth << '|';
  }
  text << options.diagonal_depth << ' ' << options.crossing_length << ' '
       << options.crossing_length_long << ' ' << options.end_length << ' '
       << options.tol << ' ' << options.seed << ' ' << options.extent;
  return hashText(text.str());
}

std::vector<int> pickCovers(const std::vector<double>& distances,
                            const std::vector<ProbeCurve>& curves,
                            const double tol)
{
  const int candidate_count = static_cast<int>(distances.size());
  if (candidate_count <= 2) {
    std::vector<int> all(candidate_count);
    for (int i = 0; i < candidate_count; i++) {
      all[i] = i;
    }
    return all;
  }
  std::vector<double> logs(candidate_count);
  for (int i = 0; i < candidate_count; i++) {
    logs[i] = logCoverDistance(distances[i]);
  }
  // Whether consecutive picks `from` and `to` predict every candidate
  // between.
  auto spans = [&](const int from, const int to) {
    for (int between = from + 1; between < to; between++) {
      const double mix = logs[to] > logs[from] ? (logs[between] - logs[from])
                                                     / (logs[to] - logs[from])
                                               : 0;
      for (const ProbeCurve& curve : curves) {
        const double predicted
            = (1 - mix) * curve.value[from] + mix * curve.value[to];
        if (std::abs(predicted - curve.value[between])
            > tol * curve.scale[between]) {
          return false;
        }
      }
    }
    return true;
  };
  // The fewest picks reaching each candidate from the first.
  std::vector<int> count(candidate_count, candidate_count + 1);
  std::vector<int> before(candidate_count, -1);
  count[0] = 1;
  for (int j = 1; j < candidate_count; j++) {
    for (int i = 0; i < j; i++) {
      if (count[i] + 1 < count[j] && spans(i, j)) {
        count[j] = count[i] + 1;
        before[j] = i;
      }
    }
  }
  std::vector<int> picks;
  for (int pick = candidate_count - 1; pick >= 0; pick = before[pick]) {
    picks.push_back(pick);
  }
  std::ranges::reverse(picks);
  return picks;
}

CoverPlan planCovers(const fsv::Stack& stack,
                     const Layer layer,
                     const BuildOptions& options)
{
  if (!(options.cover_tolerance >= 0)
      || !std::isfinite(options.cover_tolerance)) {
    throw std::invalid_argument(
        "the cover tolerance must be finite and not negative");
  }
  for (const double factor : options.far_cover_factors) {
    if (!(factor > 0) || !std::isfinite(factor)) {
      throw std::invalid_argument("the far cover factor "
                                  + std::to_string(factor)
                                  + " is not positive");
    }
  }
  if (options.cover_tolerance == 0) {
    return {
        .below = fixedCovers(stack,
                             options,
                             layer,
                             layersBelow(stack, layer),
                             options.below_depth),
        .above = fixedCovers(stack,
                             options,
                             layer,
                             layersAbove(stack, layer),
                             options.above_depth),
    };
  }
  const fsv::Stack::Conductor& conductor = requireConductor(stack, layer);
  requireLayers(stack, options);
  // Every usable layer on each side, nearest first.
  std::vector<Layer> sides[2];
  for (const int side : {0, 1}) {
    for (const Layer cover :
         side == 0 ? layersBelow(stack, layer) : layersAbove(stack, layer)) {
      if (usable(stack, options, cover)) {
        sides[side].push_back(cover);
      }
    }
  }
  // The probe variants: the grid's narrowest and widest width, neighbors
  // or none, and the other side open or with its nearest cover (when it
  // has one).
  const auto [narrowest, widest]
      = std::ranges::minmax_element(options.width_factors);
  if (narrowest == options.width_factors.end()) {
    throw std::invalid_argument("the width grid is empty");
  }
  struct Variant
  {
    double width;
    double spacing;  // to both neighbors; none when negative
    bool other;      // the other side's nearest cover present
  };
  auto variants = [&](const int side) {
    std::vector<Variant> out;
    std::vector<double> factors{*narrowest};
    if (*widest != *narrowest) {
      factors.push_back(*widest);
    }
    for (const double factor : factors) {
      for (const double spacing : {-1.0, conductor.min_spacing}) {
        for (const bool other : {false, true}) {
          if (!other || !sides[1 - side].empty()) {
            out.push_back({
                .width = factor * conductor.min_width,
                .spacing = spacing,
                .other = other,
            });
          }
        }
      }
    }
    return out;
  };
  struct Job
  {
    int side;
    int cover;
    Variant variant;
    int index;  // the variant's
    LateralCap cap;
  };
  std::vector<Job> jobs;
  for (const int side : {0, 1}) {
    if (sides[side].size() <= 2) {
      continue;  // all of them are picked
    }
    const std::vector<Variant> list = variants(side);
    for (int cover_index = 0; std::cmp_less(cover_index, sides[side].size());
         cover_index++) {
      for (int variant_index = 0; std::cmp_less(variant_index, list.size());
           variant_index++) {
        jobs.push_back({
            .side = side,
            .cover = cover_index,
            .variant = list[variant_index],
            .index = variant_index,
            .cap = LateralCap(),
        });
      }
    }
  }
  runJobs(options, jobs.size(), [&](const int i, fsv::Solver& solver) {
    Job& job = jobs[i];
    const Layer cover = sides[job.side][job.cover];
    const Layer opposite
        = job.variant.other ? sides[1 - job.side].front() : Layer();
    job.cap = solveSection(stack,
                           layer,
                           job.variant.width,
                           job.variant.spacing,
                           job.variant.spacing,
                           job.side == 0 ? cover : opposite,
                           job.side == 0 ? opposite : cover,
                           options,
                           solver,
                           options.tol / 3);
  });
  CoverPlan plan{.below = {Layer()}, .above = {Layer()}};
  for (const int side : {0, 1}) {
    const std::vector<Layer>& candidates = sides[side];
    std::vector<Layer>& picked = side == 0 ? plan.below : plan.above;
    if (candidates.size() <= 2) {
      // Nothing was probed: the nearest and the farthest are all there is.
      picked.insert(picked.end(), candidates.begin(), candidates.end());
      continue;
    }
    std::vector<double> distances;
    distances.reserve(candidates.size());
    for (const Layer cover : candidates) {
      distances.push_back(coverDistance(stack, layer, cover));
    }
    // Per variant, every part CoverMap interpolates: the total, the plane
    // coupling, the ground and the neighbor coupling, all against the
    // total.
    constexpr int kParts = 4;
    std::vector<ProbeCurve> curves;
    for (const Job& job : jobs) {
      if (job.side != side) {
        continue;
      }
      const size_t first = static_cast<size_t>(kParts) * job.index;
      if (curves.size() < first + kParts) {
        curves.resize(first + kParts);
        for (ProbeCurve& curve : curves) {
          curve.value.resize(candidates.size(), 0);
          curve.scale.resize(candidates.size(), 0);
        }
      }
      const LateralCap& cap = job.cap;
      const double parts[kParts] = {
          cap.total(),
          side == 0 ? cap.below : cap.above,
          cap.ground,
          cap.left + cap.right,
      };
      for (int q = 0; q < kParts; q++) {
        curves[first + q].value[job.cover] = parts[q];
        curves[first + q].scale[job.cover] = cap.total();
      }
    }
    for (const int pick :
         pickCovers(distances, curves, options.cover_tolerance)) {
      picked.push_back(candidates[pick]);
    }
  }
  return plan;
}

std::vector<Layer> coversBelow(const fsv::Stack& stack,
                               const Layer layer,
                               const BuildOptions& options)
{
  return planCovers(stack, layer, options).below;
}

std::vector<Layer> coversAbove(const fsv::Stack& stack,
                               const Layer layer,
                               const BuildOptions& options)
{
  return planCovers(stack, layer, options).above;
}

void buildLateral(const fsv::Stack& stack,
                  const Layer layer,
                  const BuildOptions& options,
                  Model& model)
{
  buildLateral(stack, layer, planCovers(stack, layer, options), options, model);
}

namespace {

// Extends a lateral table's `spacings` to the options' reach, a multiple of
// the distance from `conductor` to the nearest plane: the substrate or a
// cover.
void extendLateralSpacings(const fsv::Stack& stack,
                           const fsv::Stack::Conductor& conductor,
                           const Layer below,
                           const Layer above,
                           const BuildOptions& options,
                           std::vector<double>& spacings)
{
  double plane_distance
      = below.valid() ? conductor.bottom - requireConductor(stack, below).top
                      : conductor.bottom;
  if (above.valid()) {
    plane_distance = std::min(
        plane_distance, requireConductor(stack, above).bottom - conductor.top);
  }
  requireReach("lateral_reach", options.lateral_reach);
  requireReach("lateral_reach_one_sided", options.lateral_reach_one_sided);
  const double reach = below.valid() != above.valid()
                           ? options.lateral_reach_one_sided
                           : options.lateral_reach;
  if (reach > 0 && plane_distance > 0) {
    extendGrid(spacings, reach * plane_distance, options.lateral_reach_step);
  }
}

}  // namespace

void buildLateral(const fsv::Stack& stack,
                  const Layer layer,
                  const CoverPlan& plan,
                  const BuildOptions& options,
                  Model& model)
{
  const fsv::Stack::Conductor& conductor = requireConductor(stack, layer);
  struct Job
  {
    Layer below;
    Layer above;
    LateralTable* table;
    int width;
    int left;  // spacing indices; spacings.size() is open
    int right;
  };
  // A point and its mirror share one solve; the table stores both.
  std::vector<Job> jobs;
  for (const Layer below : plan.below) {
    for (const Layer above : plan.above) {
      const LateralKey key{
          .layer = conductor.name,
          .below = keyName(stack, below),
          .above = keyName(stack, above),
      };
      const std::vector<double> widths
          = scaled(options.width_factors, conductor.min_width);
      std::vector<double> spacings
          = scaled(options.spacing_factors, conductor.min_spacing);
      extendLateralSpacings(stack, conductor, below, above, options, spacings);
      if (const LateralTable* built = model.lateral(key)) {
        requireGrid("lateral table of " + key.layer, built->widths(), widths);
        requireGrid(
            "lateral table of " + key.layer, built->spacings(), spacings);
        continue;
      }
      LateralTable& table
          = model.addLateral(key, LateralTable(widths, spacings));
      const int spacing_count = table.spacingCount();
      for (int width_index = 0; width_index < table.widthCount();
           width_index++) {
        for (int left_index = 0; left_index < spacing_count; left_index++) {
          for (int right_index = left_index; right_index < spacing_count;
               right_index++) {
            jobs.push_back({
                .below = below,
                .above = above,
                .table = &table,
                .width = width_index,
                .left = left_index,
                .right = right_index,
            });
          }
        }
      }
    }
  }
  runJobs(options, jobs.size(), [&](const int i, fsv::Solver& solver) {
    const Job& job = jobs[i];
    LateralTable& table = *job.table;
    const int open = static_cast<int>(table.spacings().size());
    LateralCap cap
        = solveSection(stack,
                       layer,
                       table.widths()[job.width],
                       job.left == open ? -1 : table.spacings()[job.left],
                       job.right == open ? -1 : table.spacings()[job.right],
                       job.below,
                       job.above,
                       options,
                       solver,
                       options.tol);
    if (job.left == job.right) {
      // One quantity estimated twice.
      cap.left = cap.right = (cap.left + cap.right) / 2;
    }
    // Tables are sized before the jobs start; writes go to distinct points.
    table.set(job.width, job.left, job.right, cap);
  });
}

double keptShare(const double length, const double gap)
{
  if (gap <= 0) {
    return 1;
  }
  return length / gap * -std::expm1(-gap / length);
}

KeptFit fitKept(const std::vector<double>& gaps,
                const std::vector<double>& shares)
{
  if (gaps.empty() || gaps.size() != shares.size()) {
    throw std::invalid_argument("a kept fit needs a share per gap");
  }
  // The squared residual of the kept amounts, gap x share, at a length.
  auto residual = [&](const double length) {
    double sum = 0;
    for (size_t i = 0; i < gaps.size(); i++) {
      const double misfit = gaps[i] * (shares[i] - keptShare(length, gaps[i]));
      sum += misfit * misfit;
    }
    return sum;
  };
  // A scan in the logarithm from a thousandth of the narrowest gap to a
  // thousand times the widest, then golden sections around the best.
  const double log_lo = std::log(1e-3 * gaps.front());
  const double log_hi = std::log(1e3 * gaps.back());
  constexpr int kScan = 200;
  int best = 0;
  double best_residual = residual(std::exp(log_lo));
  for (int i = 1; i <= kScan; i++) {
    const double step_residual
        = residual(std::exp(log_lo + (log_hi - log_lo) * i / kScan));
    if (step_residual < best_residual) {
      best = i;
      best_residual = step_residual;
    }
  }
  double bracket_lo
      = log_lo + (log_hi - log_lo) * std::max(0, best - 1) / kScan;
  double bracket_hi
      = log_lo + (log_hi - log_lo) * std::min(kScan, best + 1) / kScan;
  const double phi = (std::sqrt(5.0) - 1) / 2;
  for (int i = 0; i < 60; i++) {
    const double probe_lo = bracket_hi - phi * (bracket_hi - bracket_lo);
    const double probe_hi = bracket_lo + phi * (bracket_hi - bracket_lo);
    if (residual(std::exp(probe_lo)) < residual(std::exp(probe_hi))) {
      bracket_hi = probe_hi;
    } else {
      bracket_lo = probe_lo;
    }
  }
  const double length = std::exp((bracket_lo + bracket_hi) / 2);
  return {
      .length = length,
      .residual = std::sqrt(residual(length) / gaps.size()),
  };
}

namespace {

// The reach of each of the layer's crossing tables that has none. Per
// table, the wire running each past factor beyond one crossing running
// each extent factor past it, one running on, and none.
void buildReach(const fsv::Stack& stack,
                const Layer layer,
                const std::vector<Layer>& covers,
                const BuildOptions& options,
                Model& model)
{
  const fsv::Stack::Conductor& conductor = requireConductor(stack, layer);
  requireReachFactors(options);
  const std::vector<double>& factors = options.reach_factors;
  struct Job
  {
    double total = 0;
    double cross = 0;
  };
  struct Table
  {
    Layer cover;
    CrossingKey key;
    double width;  // the crossing's
    std::vector<double> grid;
    double running_on;
    std::vector<Job> jobs;  // [past][extent, running on, none]
  };
  std::vector<Table> tables;
  for (const Layer cover : covers) {
    const fsv::Stack::Conductor& cover_conductor
        = requireConductor(stack, cover);
    const CrossingKey key{
        .layer = conductor.name,
        .cover = cover_conductor.name,
        .opposite = "",
    };
    const CrossingTable* held = model.crossing(key);
    if (held == nullptr) {
      continue;
    }
    const double unit
        = std::max(conductor.min_width, cover_conductor.min_width);
    Table table{
        .cover = cover,
        .key = key,
        .width = cover_conductor.min_width,
        .grid = {},
        .running_on = 0,
        .jobs = {},
    };
    for (const double factor : factors) {
      table.grid.push_back(factor * unit);
    }
    if (held->hasReach()) {
      requireGrid("crossing reach of " + key.layer + " and " + key.cover,
                  held->reach().past,
                  table.grid);
      continue;
    }
    table.running_on = std::max(options.extent, 2 * table.grid.back() + unit);
    table.jobs.resize(table.grid.size() * (table.grid.size() + 2));
    tables.push_back(std::move(table));
  }
  std::vector<std::pair<int, int>> tasks;
  for (int table_index = 0; std::cmp_less(table_index, tables.size());
       table_index++) {
    for (int job_index = 0;
         std::cmp_less(job_index, tables[table_index].jobs.size());
         job_index++) {
      tasks.emplace_back(table_index, job_index);
    }
  }
  runJobs(options, tasks.size(), [&](const int i, fsv::Solver& solver) {
    Table& table = tables[tasks[i].first];
    const int job_index = tasks[i].second;
    const int per_past = static_cast<int>(table.grid.size()) + 2;
    const int extent_index = job_index % per_past;
    ReachPattern pattern;
    pattern.layer = layer;
    pattern.cover = table.cover;
    pattern.width = conductor.min_width;
    pattern.crossing_width = table.width;
    pattern.past = table.grid[job_index / per_past];
    if (extent_index < per_past - 2) {
      pattern.extent = table.grid[extent_index];
    } else if (extent_index == per_past - 2) {
      pattern.extent = table.running_on;
    } else {
      pattern.extent = -1;
    }
    const ReachPattern::Pair pair = pattern.build(stack);
    const fsv::Scene scene(pair.geometry, stack);
    const fsv::CapRow row
        = solver.solve(scene, pair.wire, solveOptions(options.tol / 3));
    table.jobs[job_index].total = row.total();
    table.jobs[job_index].cross
        = pair.cross == kNullNetIndex ? 0 : row.coupling(pair.cross);
  });
  for (const Table& table : tables) {
    const int grid_size = static_cast<int>(table.grid.size());
    CrossingReach reach;
    reach.width = table.width;
    reach.past = table.grid;
    reach.extents = table.grid;
    reach.extents.push_back(table.running_on);
    for (int past_index = 0; past_index < grid_size; past_index++) {
      const Job* row
          = &table.jobs[static_cast<size_t>(past_index) * (grid_size + 2)];
      const Job& on = row[grid_size];
      const Job& none = row[grid_size + 1];
      // A total the crossing changes too little against the solver's
      // error takes the coupling's ratio.
      const double effect = on.total - none.total;
      const bool total_usable = std::abs(effect) > 0.05 * none.total;
      for (int extent_index = 0; extent_index <= grid_size; extent_index++) {
        const Job& job = extent_index < grid_size ? row[extent_index] : on;
        const double cross = on.cross > 0 ? job.cross / on.cross : 1;
        const double total
            = total_usable ? (job.total - none.total) / effect : cross;
        reach.values.push_back({.total = total, .cross = cross});
      }
    }
    CrossingTable updated = *model.crossing(table.key);
    updated.setReach(std::move(reach));
    model.addCrossing(table.key, std::move(updated));
  }
}

}  // namespace

void buildCrossing(const fsv::Stack& stack,
                   const Layer layer,
                   const Layer cover,
                   const BuildOptions& options,
                   Model& model)
{
  buildCrossings(stack, layer, {cover}, options, model);
}

void buildCrossings(const fsv::Stack& stack,
                    const Layer layer,
                    const std::vector<Layer>& covers,
                    const BuildOptions& options,
                    Model& model,
                    const Layer plane_below,
                    const Layer plane_above)
{
  // Each coverage sets a pitch (width / `coverage`) and a gap (width (1 /
  // `coverage` - 1)), and the share divides by 1 - `coverage`: the fraction
  // has to be strictly inside (0, 1), checked before any solve runs, as are
  // the reach factors.
  requireReachFactors(options);
  for (const double coverage : options.coverages) {
    // Written so that a NaN is rejected too.
    const bool in_range = coverage > 0 && coverage < 1;
    if (!in_range) {
      throw std::invalid_argument("the crossing coverage "
                                  + std::to_string(coverage)
                                  + " is not between 0 and 1");
    }
  }
  const fsv::Stack::Conductor& conductor = requireConductor(stack, layer);
  const double wire_width = conductor.min_width;
  const std::vector<double> spacings
      = scaled(options.crossing_spacing_factors, conductor.min_spacing);
  const int spacing_count = static_cast<int>(spacings.size()) + 1;
  auto spacingOf = [&](const int spacing_index) {
    return spacing_index < spacing_count - 1 ? spacings[spacing_index] : -1.0;
  };
  // For each cover and spacing column (no neighbor last): one 3D solve per
  // (crossing width, coverage, length), then the two per-length
  // references. The two lengths are whole pitches and differ by at least
  // one, so their difference is never zero.
  struct Job
  {
    int spacing;
    double crossing_width;
    double coverage;
    double length;
    double total = 0;
    double cross = 0;
  };
  struct Table
  {
    Layer cover;
    Layer opposite;  // the plane on the wire's other side, if any
    CrossingKey key;
    bool over;
    std::vector<Job> jobs;
    std::vector<LateralCap> open_cap;
    std::vector<LateralCap> plane_cap;
  };
  std::vector<Table> tables;
  for (const Layer cover : covers) {
    const fsv::Stack::Conductor& cover_conductor
        = requireConductor(stack, cover);
    const bool over = cover_conductor.bottom >= conductor.top;
    if (!over && cover_conductor.top > conductor.bottom) {
      throw std::invalid_argument(cover_conductor.name + " is beside "
                                  + conductor.name + ", not over or under");
    }
    std::vector<Layer> opposites{Layer()};
    if (const Layer plane = over ? plane_below : plane_above;
        plane.valid() && plane != cover) {
      opposites.push_back(plane);
    }
    for (const Layer opposite : opposites) {
      CrossingKey key{
          .layer = conductor.name,
          .cover = cover_conductor.name,
          .opposite = "",
      };
      if (opposite.valid()) {
        key.opposite = requireConductor(stack, opposite).name;
      }
      if (const CrossingTable* built = model.crossing(key)) {
        requireGrid(
            "crossing table of " + key.layer, built->spacings(), spacings);
        continue;  // built before; the reach follows below
      }
      Table table{
          .cover = cover,
          .opposite = opposite,
          .key = key,
          .over = over,
          .jobs = {},
          .open_cap = std::vector<LateralCap>(spacing_count),
          .plane_cap = std::vector<LateralCap>(spacing_count),
      };
      for (int spacing_index = 0; spacing_index < spacing_count;
           spacing_index++) {
        for (const double width_factor : options.crossing_width_factors) {
          for (const double coverage : options.coverages) {
            const double crossing_width
                = width_factor * cover_conductor.min_width;
            const double pitch = crossing_width / coverage;
            const int n_short = std::max(
                1,
                static_cast<int>(std::lround(options.crossing_length / pitch)));
            const int n_long = std::max(
                n_short + 1,
                static_cast<int>(
                    std::lround(options.crossing_length_long / pitch)));
            table.jobs.push_back({
                .spacing = spacing_index,
                .crossing_width = crossing_width,
                .coverage = coverage,
                .length = n_short * pitch,
            });
            table.jobs.push_back({
                .spacing = spacing_index,
                .crossing_width = crossing_width,
                .coverage = coverage,
                .length = n_long * pitch,
            });
          }
        }
      }
      tables.push_back(std::move(table));
    }
  }
  // All the layer's solves in one pool, the long arrays first so the last
  // to finish are short: (table, job) for an array, (table, -1 -
  // `reference`) for a reference (open and plane per spacing).
  std::vector<std::pair<int, int>> tasks;
  for (int table_index = 0; std::cmp_less(table_index, tables.size());
       table_index++) {
    for (int job_index = 0;
         std::cmp_less(job_index, tables[table_index].jobs.size());
         job_index++) {
      tasks.emplace_back(table_index, job_index);
    }
  }
  std::ranges::stable_sort(tasks, [&](const auto& x, const auto& y) {
    return tables[x.first].jobs[x.second].length
           > tables[y.first].jobs[y.second].length;
  });
  for (int table_index = 0; std::cmp_less(table_index, tables.size());
       table_index++) {
    for (int reference = 0; reference < 2 * spacing_count; reference++) {
      tasks.emplace_back(table_index, -1 - reference);
    }
  }
  runJobs(options, tasks.size(), [&](const int i, fsv::Solver& solver) {
    Table& table = tables[tasks[i].first];
    const int job_index = tasks[i].second;
    if (job_index < 0) {
      const int reference = -1 - job_index;
      const int spacing_index = reference / 2;
      const bool is_open = reference % 2 == 0;
      LateralCap& cap = is_open ? table.open_cap[spacing_index]
                                : table.plane_cap[spacing_index];
      // The plane sits where the cover is; the open wire has none. The
      // plane on the other side is in both.
      const Layer covered = is_open ? Layer() : table.cover;
      const Layer below = table.over ? table.opposite : covered;
      const Layer above = table.over ? covered : table.opposite;
      const double spacing = spacingOf(spacing_index);
      cap = solveSection(stack,
                         layer,
                         wire_width,
                         spacing,
                         spacing,
                         below,
                         above,
                         options,
                         solver,
                         options.tol / 3);
      return;
    }
    Job& job = table.jobs[job_index];
    CrossingPattern pattern;
    pattern.layer = layer;
    pattern.cover = table.cover;
    pattern.width = wire_width;
    pattern.crossing_width = job.crossing_width;
    pattern.pitch = job.crossing_width / job.coverage;
    pattern.length = job.length;
    pattern.spacing = spacingOf(job.spacing);
    pattern.other = table.opposite;
    pattern.extent = options.extent;
    const CrossingPattern::Array array = pattern.build(stack);
    job.length = array.length;
    const fsv::Scene scene(array.geometry, stack);
    const fsv::CapRow row
        = solver.solve(scene, array.wire, solveOptions(options.tol));
    job.total = row.total();
    job.cross = row.coupling(array.cross);
  });
  for (const Table& table : tables) {
    // Pairs of lengths give per-length values, then the share over the
    // gap, relative to what the plane adds with the same neighbors; a
    // plane that adds nothing has no shares to tabulate.
    std::vector<double> gaps;
    // The raw shares per column, then a fitted kept amount per column for
    // the total and the coupling. A column the neighbors leave the plane
    // nothing to add to, or whose fit fails, takes its length from a wider
    // spacing (the coupling) or from its coupling's, scaled as without
    // neighbors (the total).
    std::vector<std::vector<CrossingShare>> raw(spacing_count);
    std::vector<bool> usable(spacing_count, false);
    const int per_column = static_cast<int>(table.jobs.size()) / spacing_count;
    for (int spacing_index = 0; spacing_index < spacing_count;
         spacing_index++) {
      const LateralCap& open = table.open_cap[spacing_index];
      const LateralCap& plane = table.plane_cap[spacing_index];
      const double plane_total = plane.total();
      const double plane_cross = table.over ? plane.above : plane.below;
      usable[spacing_index] = plane_total > open.total() && plane_cross > 0;
      if (!usable[spacing_index]) {
        continue;
      }
      std::vector<std::pair<double, CrossingShare>> points;
      for (int i = spacing_index * per_column;
           i + 1 < (spacing_index + 1) * per_column;
           i += 2) {
        const Job& short_job = table.jobs[i];
        const Job& long_job = table.jobs[i + 1];
        const double length_delta = long_job.length - short_job.length;
        const double total = (long_job.total - short_job.total) / length_delta;
        const double cross = (long_job.cross - short_job.cross) / length_delta;
        const double coverage = short_job.coverage;
        const double kept_total
            = (total - open.total()) / (plane_total - open.total());
        const double kept_cross = cross / plane_cross;
        const double gap = short_job.crossing_width * (1 / coverage - 1);
        points.push_back({gap,
                          {
                              .total = (kept_total - coverage) / (1 - coverage),
                              .cross = (kept_cross - coverage) / (1 - coverage),
                          }});
      }
      std::ranges::sort(points, [](const auto& x, const auto& y) {
        return x.first < y.first;
      });
      // Points at the same gap (within rounding) average into one; every
      // column has the same gaps.
      std::vector<double> column_gaps;
      std::vector<CrossingShare> column;
      std::vector<int> counts;
      for (const auto& [gap, share] : points) {
        if (!column_gaps.empty()
            && gap - column_gaps.back() <= 1e-9 * std::max(gap, 1.0)) {
          CrossingShare& last = column.back();
          const int count = ++counts.back();
          last.total += (share.total - last.total) / count;
          last.cross += (share.cross - last.cross) / count;
          continue;
        }
        column_gaps.push_back(gap);
        column.push_back(share);
        counts.push_back(1);
      }
      gaps = column_gaps;
      raw[spacing_index] = std::move(column);
    }
    auto fitted = [&](const int spacing_index, const bool cross) {
      std::vector<double> shares;
      for (const CrossingShare& share : raw[spacing_index]) {
        shares.push_back(cross ? share.cross : share.total);
      }
      const KeptFit fit = fitKept(gaps, shares);
      const bool good = fit.length > 0.01 * wire_width
                        && fit.residual <= kKeptFitTolerance * fit.length;
      return good ? fit.length : -1.0;
    };
    std::vector<double> length_total(spacing_count, -1);
    std::vector<double> length_cross(spacing_count, -1);
    const int none = spacing_count - 1;
    if (usable[none]) {
      length_total[none] = fitted(none, false);
      length_cross[none] = fitted(none, true);
    }
    if (length_cross[none] <= 0 && table.opposite.valid()) {
      // The table without the plane stands in, held under this key too so
      // that a resumed build finds it; its reach stays with that table.
      // The planeless table comes first in `tables` or was held before.
      const CrossingTable* plain = model.crossing(
          {.layer = table.key.layer, .cover = table.key.cover, .opposite = ""});
      model.addCrossing(
          table.key,
          CrossingTable(plain->gaps(), plain->values(), plain->spacings()));
      continue;
    }
    if (length_cross[none] <= 0) {
      throw std::runtime_error("the crossing shares of " + table.key.layer
                               + " under or over " + table.key.cover
                               + " fit no kept amount; solve them tighter");
    }
    // A far cover changes the total too little for its shares to fit; its
    // coupling's length stands in.
    if (length_total[none] <= 0) {
      length_total[none] = length_cross[none];
    }
    const double ratio = length_total[none] / length_cross[none];
    for (int spacing_index = none - 1; spacing_index >= 0; spacing_index--) {
      if (usable[spacing_index]) {
        length_cross[spacing_index] = fitted(spacing_index, true);
        length_total[spacing_index] = fitted(spacing_index, false);
      }
      if (length_cross[spacing_index] <= 0) {
        length_cross[spacing_index] = length_cross[spacing_index + 1];
      }
      if (length_total[spacing_index] <= 0) {
        length_total[spacing_index] = length_cross[spacing_index] * ratio;
      }
    }
    std::vector<CrossingShare> values;
    for (int spacing_index = 0; spacing_index < spacing_count;
         spacing_index++) {
      for (const double gap : gaps) {
        values.push_back({
            .total = keptShare(length_total[spacing_index], gap),
            .cross = keptShare(length_cross[spacing_index], gap),
        });
      }
    }
    model.addCrossing(table.key, CrossingTable(gaps, values, spacings));
  }
  buildReach(stack, layer, covers, options, model);
}

void buildEnds(const fsv::Stack& stack,
               const Layer layer,
               const BuildOptions& options,
               Model& model)
{
  buildEnds(stack, layer, planCovers(stack, layer, options), options, model);
}

namespace {

// The corners of wires of a width meeting, from a straight wire, a cross
// and a bend of the corner pattern and the per-length reference. As the
// evaluator adds them, a cross is the two wires with the
// overlap once and four inner corners; a bend is the two wires without
// the ends at the turn, with the overlap once, an inner and an outer
// corner.
Corners solveCorners(const fsv::Stack& stack,
                     const Layer layer,
                     const double width,
                     const Layer below,
                     const Layer above,
                     const BuildOptions& options,
                     fsv::Solver& solver)
{
  const LateralCap unit = solveSection(stack,
                                       layer,
                                       width,
                                       -1,
                                       -1,
                                       below,
                                       above,
                                       options,
                                       solver,
                                       options.tol / 3);
  CornerPattern pattern;
  pattern.layer = layer;
  pattern.width = width;
  pattern.length = std::max(options.end_length, 5 * width);
  pattern.below = below;
  pattern.above = above;
  pattern.extent = options.extent;
  auto solve = [&](const CornerPattern::Shape shape) {
    pattern.shape = shape;
    const CornerPattern::Wire wire = pattern.build(stack);
    const fsv::Scene scene(wire.geometry, stack);
    const fsv::CapRow row
        = solver.solve(scene, wire.wire, solveOptions(options.tol));
    auto coupling = [&](const NetIndex net) {
      return net == kNullNetIndex ? 0.0 : row.coupling(net);
    };
    return CornerValue{
        .total = row.total(),
        .below = coupling(wire.below),
        .above = coupling(wire.above),
    };
  };
  const CornerValue straight = solve(CornerPattern::Shape::kStraight);
  const CornerValue cross = solve(CornerPattern::Shape::kCross);
  const CornerValue bend = solve(CornerPattern::Shape::kBend);
  const double length = pattern.length;
  auto part = [&](const double straight_cap,
                  const double cross_cap,
                  const double bend_cap,
                  const double per_length) {
    const double end = (straight_cap - (per_length * length)) / 2;
    const double inner
        = (cross_cap - (2 * straight_cap) + (width * per_length)) / 4;
    const double outer
        = bend_cap - ((2 * straight_cap) - (2 * end) - (width * per_length))
          - inner;
    return std::pair{inner, outer};
  };
  const auto [inner_total, outer_total]
      = part(straight.total, cross.total, bend.total, unit.total());
  const auto [inner_below, outer_below]
      = part(straight.below, cross.below, bend.below, unit.below);
  const auto [inner_above, outer_above]
      = part(straight.above, cross.above, bend.above, unit.above);
  return {
      .inner
      = {.total = inner_total, .below = inner_below, .above = inner_above},
      .outer
      = {.total = outer_total, .below = outer_below, .above = outer_above},
  };
}

}  // namespace

void buildEnds(const fsv::Stack& stack,
               const Layer layer,
               const CoverPlan& plan,
               const BuildOptions& options,
               Model& model)
{
  const fsv::Stack::Conductor& conductor = requireConductor(stack, layer);
  const std::vector<double> widths
      = scaled(options.width_factors, conductor.min_width);
  const std::vector<double> spacings
      = scaled(options.end_spacing_factors, conductor.min_spacing);
  const std::vector<double> gaps
      = scaled(options.facing_factors, conductor.min_spacing);
  const int spacing_count = static_cast<int>(spacings.size()) + 1;
  const int gap_count = static_cast<int>(gaps.size()) + 1;
  // One job per context, width and pair of spacing indices (the last is
  // none): the per-length reference, then the end. A like-sided pair
  // solves the end at each gap (and none), a different-sided one, left
  // first, at none only. And one job per context and width for the
  // corners. A table held without its different-sided ends or corners gets
  // those.
  struct Job
  {
    LateralKey key;
    Layer below;
    Layer above;
    int width;
    int left;
    int right;
    bool corner = false;
    std::vector<EndValue> values;  // like-sided: by gap
    EndSides sides;                // different-sided
    Corners corners;
  };
  std::vector<Job> jobs;
  for (const Layer below : plan.below) {
    for (const Layer above : plan.above) {
      const LateralKey key{
          .layer = conductor.name,
          .below = keyName(stack, below),
          .above = keyName(stack, above),
      };
      const EndTable* built = model.end(key);
      if (built != nullptr) {
        const std::string what = "end table of " + key.layer;
        requireGrid(what, built->widths(), widths);
        requireGrid(what, built->spacings(), spacings);
        requireGrid(what, built->gaps(), gaps);
      }
      const bool need_sides = built == nullptr || !built->hasSides();
      const bool need_corners = built == nullptr || !built->hasCorners();
      for (int width_index = 0; std::cmp_less(width_index, widths.size());
           width_index++) {
        for (int left_index = 0; left_index < spacing_count; left_index++) {
          for (int right_index = left_index; right_index < spacing_count;
               right_index++) {
            if (right_index == left_index ? built == nullptr : need_sides) {
              jobs.push_back({
                  .key = key,
                  .below = below,
                  .above = above,
                  .width = width_index,
                  .left = left_index,
                  .right = right_index,
                  .corner = false,
                  .values = std::vector<EndValue>(),
                  .sides = EndSides(),
                  .corners = Corners(),
              });
            }
          }
        }
        if (need_corners) {
          jobs.push_back({
              .key = key,
              .below = below,
              .above = above,
              .width = width_index,
              .left = 0,
              .right = 0,
              .corner = true,
              .values = std::vector<EndValue>(),
              .sides = EndSides(),
              .corners = Corners(),
          });
        }
      }
    }
  }
  runJobs(options, jobs.size(), [&](const int i, fsv::Solver& solver) {
    Job& job = jobs[i];
    const double width = widths[job.width];
    if (job.corner) {
      job.corners = solveCorners(
          stack, layer, width, job.below, job.above, options, solver);
      return;
    }
    const double spacing_left
        = job.left < spacing_count - 1 ? spacings[job.left] : -1;
    const double spacing_right
        = job.right < spacing_count - 1 ? spacings[job.right] : -1;
    const LateralCap unit = solveSection(stack,
                                         layer,
                                         width,
                                         spacing_left,
                                         spacing_right,
                                         job.below,
                                         job.above,
                                         options,
                                         solver,
                                         options.tol / 3);
    EndPattern pattern;
    pattern.layer = layer;
    pattern.width = width;
    pattern.length = std::max(options.end_length, 5 * width);
    pattern.below = job.below;
    pattern.above = job.above;
    pattern.extent = options.extent;
    pattern.margin = options.extent;
    pattern.left_spacing = spacing_left;
    pattern.right_spacing = spacing_right;
    const int solved_gaps = job.left == job.right ? gap_count : 1;
    for (int k = 0; k < solved_gaps; k++) {
      // The like-sided ends' gaps, ending at none; else none alone.
      const int gap_index = job.left == job.right ? k : gap_count - 1;
      pattern.facing_gap = gap_index < gap_count - 1 ? gaps[gap_index] : -1;
      const EndPattern::Wire wire = pattern.build(stack);
      const fsv::Scene scene(wire.geometry, stack);
      const fsv::CapRow row
          = solver.solve(scene, wire.wire, solveOptions(options.tol));
      // The pattern has two like ends: half of what it holds beyond the
      // per-length reference.
      auto excess = [&](const double cap, const double per_length) {
        return (cap - per_length * pattern.length) / 2;
      };
      auto coupling = [&](const NetIndex net) {
        return net == kNullNetIndex ? 0.0 : row.coupling(net);
      };
      const double total = excess(row.total(), unit.total());
      const double to_below = excess(coupling(wire.below), unit.below);
      const double to_above = excess(coupling(wire.above), unit.above);
      const double to_left = excess(coupling(wire.left), unit.left);
      const double to_right = excess(coupling(wire.right), unit.right);
      if (job.left == job.right) {
        job.values.push_back({
            .total = total,
            .below = to_below,
            .above = to_above,
            .lateral = to_left + to_right,
            .facing = coupling(wire.facing) / 2,
        });
      } else {
        job.sides = {
            .total = total,
            .below = to_below,
            .above = to_above,
            .left = to_left,
            .right = to_right,
        };
      }
    }
  });
  std::map<LateralKey, EndTable> tables;
  for (const Job& job : jobs) {
    auto it = tables.find(job.key);
    if (it == tables.end()) {
      const EndTable* built = model.end(job.key);
      it = tables
               .emplace(
                   job.key,
                   built != nullptr ? *built : EndTable(widths, spacings, gaps))
               .first;
    }
    if (job.corner) {
      it->second.setCorners(job.width, job.corners);
    } else if (job.left == job.right) {
      for (int gap_index = 0; gap_index < gap_count; gap_index++) {
        it->second.set(job.width, job.left, gap_index, job.values[gap_index]);
      }
    } else {
      it->second.setSides(job.width, job.left, job.right, job.sides);
    }
  }
  for (auto& [key, table] : tables) {
    model.addEnd(key, std::move(table));
  }
}

std::vector<Layer> diagonalLayers(const fsv::Stack& stack,
                                  const Layer layer,
                                  const BuildOptions& options)
{
  requireLayers(stack, options);
  std::vector<Layer> out;
  for (const std::vector<Layer>& side :
       {layersBelow(stack, layer), layersAbove(stack, layer)}) {
    int depth = 0;
    for (const Layer other : side) {
      if (depth >= options.diagonal_depth) {
        break;
      }
      if (!usable(stack, options, other)) {
        continue;
      }
      out.push_back(other);
      depth++;
    }
  }
  return out;
}

void buildDiagonal(const fsv::Stack& stack,
                   const Layer layer,
                   const Layer other,
                   const BuildOptions& options,
                   Model& model,
                   const Layer opposite)
{
  const fsv::Stack::Conductor& conductor = requireConductor(stack, layer);
  const fsv::Stack::Conductor& other_conductor = requireConductor(stack, other);
  DiagonalKey key{
      .layer = conductor.name,
      .other = other_conductor.name,
      .opposite = "",
  };
  if (opposite.valid()) {
    const fsv::Stack::Conductor& opposite_conductor
        = requireConductor(stack, opposite);
    const bool other_above = other_conductor.bottom >= conductor.top;
    const bool opposite_above = opposite_conductor.bottom >= conductor.top;
    if (other_above == opposite_above
        || (!opposite_above && opposite_conductor.top > conductor.bottom)) {
      throw std::invalid_argument(
          opposite_conductor.name + " is not on the other side of "
          + conductor.name + " from " + other_conductor.name);
    }
    key.opposite = opposite_conductor.name;
  }
  const double wire_width = conductor.min_width;
  const std::vector<double> widths
      = scaled(options.diagonal_width_factors, other_conductor.min_width);
  std::vector<double> gaps = scaled(options.diagonal_gap_factors, wire_width);
  requireReach("diagonal_reach", options.diagonal_reach);
  if (options.diagonal_reach > 0) {
    const double vertical_distance
        = other_conductor.bottom >= conductor.top
              ? other_conductor.bottom - conductor.top
              : conductor.bottom - other_conductor.top;
    extendGrid(gaps, options.diagonal_reach * vertical_distance, 2);
  }
  const std::vector<double> spacings
      = scaled(options.diagonal_spacing_factors, conductor.min_spacing);
  const std::vector<double> far_spacings
      = scaled(options.diagonal_far_spacing_factors, conductor.min_spacing);
  if (const DiagonalTable* built = model.diagonal(key)) {
    const std::string what = "diagonal table of " + key.layer;
    requireGrid(what, built->widths(), widths);
    requireGrid(what, built->gaps(), gaps);
    requireGrid(what, built->spacings(), spacings);
    requireGrid(what, built->farSpacings(), far_spacings);
    return;
  }
  DiagonalTable& table = model.addDiagonal(
      key, DiagonalTable(widths, gaps, spacings, far_spacings));
  const int spacing_count = table.spacingCount();
  const int far_count = table.farCount();
  const int gap_count = table.gapCount();
  // The wire with its neighbors, with and without the parallel wire: one
  // base solve per pair of spacings, then one per point.
  struct Base
  {
    double total = 0;
    double right = 0;
    double plane = 0;  // the coupling to the opposite plane, if any
  };
  std::vector<Base> bases(static_cast<size_t>(spacing_count) * far_count);
  const int points = table.widthCount() * gap_count * spacing_count * far_count;
  std::vector<DiagonalCap> raw(points);
  auto section = [&](const int spacing_index,
                     const int far_index,
                     const double other_width,
                     const double gap) {
    DiagonalPattern pattern;
    pattern.layer = layer;
    pattern.other = other;
    pattern.width = wire_width;
    pattern.other_width = other_width;
    pattern.gap = gap;
    pattern.spacing = spacing_index == spacing_count - 1
                          ? -1
                          : table.spacings()[spacing_index];
    pattern.far_spacing
        = far_index == far_count - 1 ? -1 : table.farSpacings()[far_index];
    pattern.opposite = opposite;
    pattern.extent = options.extent;
    return pattern.build(stack);
  };
  runJobs(options,
          points + spacing_count * far_count,
          [&](const int i, fsv::Solver& solver) {
            if (i >= points) {
              const int base = i - points;
              const DiagonalPattern::Section cross_section
                  = section(base / far_count, base % far_count, 0, 0);
              const fsv::Scene2D scene(cross_section.geometry, stack);
              const fsv::CapRow row = solver.solve(
                  scene, cross_section.wire, solveOptions(options.tol / 3));
              bases[base] = {
                  .total = row.total(),
                  .right = cross_section.right != kNullNetIndex
                               ? row.coupling(cross_section.right)
                               : 0,
                  .plane = cross_section.opposite != kNullNetIndex
                               ? row.coupling(cross_section.opposite)
                               : 0,
              };
              return;
            }
            const int far_index = i % far_count;
            const int spacing_index = (i / far_count) % spacing_count;
            const int gap_index = (i / far_count / spacing_count) % gap_count;
            const int width_index = i / far_count / spacing_count / gap_count;
            const DiagonalPattern::Section cross_section
                = section(spacing_index,
                          far_index,
                          table.widths()[width_index],
                          table.gaps()[gap_index]);
            const fsv::Scene2D scene(cross_section.geometry, stack);
            const fsv::CapRow row = solver.solve(
                scene, cross_section.wire, solveOptions(options.tol));
            DiagonalCap& cap = raw[i];
            cap.coupling = row.coupling(cross_section.diagonal);
            cap.total_delta = row.total();
            cap.lateral_delta = cross_section.right != kNullNetIndex
                                    ? row.coupling(cross_section.right)
                                    : 0;
            cap.plane_delta = cross_section.opposite != kNullNetIndex
                                  ? row.coupling(cross_section.opposite)
                                  : 0;
          });
  // Deltas are against the wire without the parallel one.
  for (int i = 0; i < points; i++) {
    const int far_index = i % far_count;
    const int spacing_index = (i / far_count) % spacing_count;
    const int gap_index = (i / far_count / spacing_count) % gap_count;
    const int width_index = i / far_count / spacing_count / gap_count;
    DiagonalCap cap = raw[i];
    cap.total_delta -= bases[spacing_index * far_count + far_index].total;
    cap.lateral_delta -= bases[spacing_index * far_count + far_index].right;
    cap.plane_delta -= bases[spacing_index * far_count + far_index].plane;
    table.set(width_index, gap_index, spacing_index, far_index, cap);
  }
}

std::optional<CoverPlan> heldCovers(const fsv::Stack& stack,
                                    const Model& model,
                                    const Layer layer)
{
  std::set<std::string> held[2];
  const std::string& name = stack.conductor(layer).name;
  for (const auto& [key, table] : model.laterals()) {
    if (key.layer == name) {
      held[0].insert(key.below);
      held[1].insert(key.above);
    }
  }
  if (held[0].empty()) {
    return std::nullopt;
  }
  CoverPlan plan;
  for (const int side : {0, 1}) {
    std::vector<Layer>& covers = side == 0 ? plan.below : plan.above;
    covers.emplace_back();
    for (const Layer cover :
         side == 0 ? layersBelow(stack, layer) : layersAbove(stack, layer)) {
      if (held[side].contains(stack.name(cover))) {
        covers.push_back(cover);
      }
    }
  }
  return plan;
}

namespace {

// The nearest cover of a side of a plan; none when it has none.
Layer nearestCover(const std::vector<Layer>& side)
{
  for (const Layer cover : side) {
    if (cover.valid()) {
      return cover;
    }
  }
  return Layer();
}

}  // namespace

void buildLayer(const fsv::Stack& stack,
                const Layer layer,
                const BuildOptions& options,
                Model& model)
{
  buildLayer(stack, layer, planCovers(stack, layer, options), options, model);
}

void buildLayer(const fsv::Stack& stack,
                const Layer layer,
                const CoverPlan& plan,
                const BuildOptions& options,
                Model& model)
{
  buildLateral(stack, layer, plan, options, model);
  buildEnds(stack, layer, plan, options, model);
  std::vector<Layer> covers;
  for (const std::vector<Layer>* side : {&plan.below, &plan.above}) {
    for (const Layer cover : *side) {
      if (cover.valid()) {
        covers.push_back(cover);
      }
    }
  }
  buildCrossings(stack,
                 layer,
                 covers,
                 options,
                 model,
                 nearestCover(plan.below),
                 nearestCover(plan.above));
  // The nearest cover on each side, the plane opposite a parallel wire on
  // the other.
  const Layer nearest_below = nearestCover(plan.below);
  const Layer nearest_above = nearestCover(plan.above);
  for (const Layer other : diagonalLayers(stack, layer, options)) {
    buildDiagonal(stack, layer, other, options, model);
    const bool above = requireConductor(stack, other).bottom
                       >= requireConductor(stack, layer).top;
    const Layer opposite = above ? nearest_below : nearest_above;
    if (opposite.valid()) {
      buildDiagonal(stack, layer, other, options, model, opposite);
    }
  }
}

}  // namespace pex

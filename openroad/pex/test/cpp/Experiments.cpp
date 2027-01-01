// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The modeling experiments: each measures, against fsv, the error of one
// simplification the extractor's model makes, on one conductor layer of a
// process stack. See README.md for what each decides.
// - e1 additivity: a wire whose neighbor and cover change along it,
//   against the sum of its pieces plus the end terms.
// - e2 crossing: a wire under or over an array of crossing wires, against
//   the plane × coverage rule.
// - e3 ends: the capacitance of short wires against per-unit-length ×
//   length, and two line ends facing each other.
// - e4 lateral: neighbors beyond the nearest, and the neighbor's width.
// - e5 vertical: covering planes beyond the nearest on each side.
// - e6 asymmetric: different spacings on the two sides against a mix of the
//   symmetric cases.
// - e7 interpolation: the lateral table's interpolation at off-grid points.
// - e8 vias: what a via adds to a wire, at its end and in its middle.
// - e9 nets: nets of a routed design, solved within a halo, against the
//   model applied to the same geometry by the reference evaluator.
// - e11 diagonal: a parallel wire on a nearby layer beside the wire rather
//   than over it, which the lateral and crossing tables do not see.
// - e12 far covers: each layer past the depth the builder would not
//   tabulate against the tabulated covers it resolves to.
// - e13 probed covers: the covers chosen from probes, checked at widths
//   and spacings the probes did not use.
// - e14 attribution: e9's nets in nested windows (alone, own layers, next
//   layers, everything) to find the interaction behind the error.
// - e15 junctions: bends, T, layer changes, landing pads, crossings and
//   facing ends against the reference evaluator.
// - e16 one-sided ends: a line end with a neighbor on one side.
// - e17 dense context: a wire among rails, a strap, crossings and
//   neighbors, built up part by part.
// - e18 power grid, only when named: e9's nets with the power and ground
//   nets alone, merged, and with groups of signal wires added back.
// - e19 lateral reach: neighbors at spacings in multiples of the distance
//   to the nearest plane, against the wire alone.
// - e20 end length: the ends' excess against the wire's length, alone and
//   with neighbors that run past the ends, end with the wire, or sit on
//   one side.
// - e21 neighbor ends, only when named: a wire beside shapes whose ends
//   lie along it, against the reference evaluator.
// - model, only when named: build the model for --layers (or every
//   conductor off the ground plane) into --model, timing each layer; with
//   --coarse, on the small grids of the regressions' model.
//
// bazelisk run starts it in its runfiles, where the default files are:
//   bazelisk run //openroad/pex/test:Experiments -- [--groups e1,e2,...]
//       [--itf FILE] [--layer NAME] [--threads N] [--tol X] [--csv FILE]
//       [--smoke] [--coarse]
// and for e9 and e14 the design and the model, built and saved when the
// file does not exist:
//       [--lef FILE]... [--def FILE | --odb FILE] [--model FILE]
//       [--nets a,b,... | --sample N] [--halo UM] [--margin UM]
//       [--cover_tol X | --depth N] [--model_tol X]
// and for e9 and e14 the layers each way whose parallel wires count in
// the estimate, and to skip the solves, the truth of an earlier run's
// --csv:
//       [--diagonal_depth N]
//       [--truth FILE]
// and for e9, to leave out the cells' pins, every box below a layer:
//       [--drop_below LAYER]
// and for e12 and e13 the layers that may cover (default: every
// conductor), and for e13 the cover tolerance:
//       [--layers a,b,...] [--cover_tol X]
// --depth applies when --cover_tol is 0.
// Every row prints as it is measured; --csv also writes them as
// experiment,stack,layer,case,quantity,truth,sigma,model,error, where model
// is the simplification's value and error = model / truth - 1.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "fsv/Geometry.h"
#include "fsv/Itf.h"
#include "fsv/NetWindow.h"
#include "fsv/Scene.h"
#include "fsv/Solver.h"
#include "fsv/Stack.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/defin.h"
#include "odb/lefin.h"
#include "openroad/pex/CoverMap.h"
#include "openroad/pex/Evaluator.h"
#include "openroad/pex/ExtractOptions.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/ModelBuilder.h"
#include "openroad/pex/ModelJson.h"
#include "openroad/pex/Patterns.h"
#include "utl/Logger.h"

namespace {

struct Options
{
  std::vector<std::string> groups{
      "e1",
      "e2",
      "e3",
      "e4",
      "e5",
      "e6",
      "e7",
      "e8",
      "e9",
      "e11",
      "e12",
      "e13",
      "e14",
      "e15",
      "e16",
      "e17",
      "e19",
      "e20",
  };
  std::string itf = "openroad/fsv/test/sky130.itf";
  std::string layer = "met2";
  int threads = 1;
  double tol = 0.003;
  std::string csv;
  std::string truth;       // e9, e14: truth rows from an earlier --csv
  std::string drop_below;  // e9: boxes below this layer's bottom removed
  pex::EvaluatorOptions reference;
  double extent = 10;
  bool smoke = false;
  // The model group's coarse grids: the small model of the regressions.
  bool coarse = false;
  // e9
  std::vector<std::string> lefs{
      "openroad/pex/test/sky130hd/sky130hd.tlef",
      "openroad/pex/test/sky130hd/sky130_fd_sc_hd_merged.lef",
  };
  std::string def = "openroad/fsv/test/field_solver_gcd.def";
  std::string odb;
  std::string model;
  std::vector<std::string> nets;
  int sample = 50;
  double halo = 10;
  double margin = 2;
  // The model's covering depth each way (the builder's default) and its
  // solver tolerance; 0 means the run's.
  int depth = 2;
  double model_tol = 0;
  bool dump = false;                // print every box of each e9 window
  std::vector<std::string> layers;  // e12, e13: the layers that may cover
  double cover_tol = 0.02;          // e9, e13; 0 uses --depth
};

std::vector<std::string> split(const std::string& list)
{
  std::vector<std::string> out;
  std::stringstream in(list);
  std::string item;
  while (std::getline(in, item, ',')) {
    if (!item.empty()) {
      out.push_back(item);
    }
  }
  return out;
}

Options parse(const int argc, char** argv)
{
  Options options;
  bool lefs_given = false;
  for (int i = 1; i < argc; i++) {
    const std::string_view arg = argv[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= argc) {
        throw std::invalid_argument(std::string(arg) + " needs a value");
      }
      return argv[++i];
    };
    if (arg == "--groups") {
      options.groups = split(value());
    } else if (arg == "--itf") {
      options.itf = value();
    } else if (arg == "--layer") {
      options.layer = value();
    } else if (arg == "--threads") {
      options.threads = std::stoi(value());
    } else if (arg == "--tol") {
      options.tol = std::stod(value());
    } else if (arg == "--csv") {
      options.csv = value();
    } else if (arg == "--truth") {
      options.truth = value();
    } else if (arg == "--drop_below") {
      options.drop_below = value();
    } else if (arg == "--diagonal_depth") {
      options.reference.diagonal_depth = std::stoi(value());
    } else if (arg == "--extent") {
      options.extent = std::stod(value());
    } else if (arg == "--smoke") {
      options.smoke = true;
    } else if (arg == "--coarse") {
      options.coarse = true;
    } else if (arg == "--lef") {
      if (!lefs_given) {
        options.lefs.clear();
        lefs_given = true;
      }
      options.lefs.push_back(value());
    } else if (arg == "--def") {
      options.def = value();
    } else if (arg == "--odb") {
      options.odb = value();
    } else if (arg == "--model") {
      options.model = value();
    } else if (arg == "--nets") {
      options.nets = split(value());
    } else if (arg == "--layers") {
      options.layers = split(value());
    } else if (arg == "--cover_tol") {
      options.cover_tol = std::stod(value());
    } else if (arg == "--sample") {
      options.sample = std::stoi(value());
    } else if (arg == "--halo") {
      options.halo = std::stod(value());
    } else if (arg == "--margin") {
      options.margin = std::stod(value());
    } else if (arg == "--depth") {
      options.depth = std::stoi(value());
    } else if (arg == "--model_tol") {
      options.model_tol = std::stod(value());
    } else if (arg == "--dump") {
      options.dump = true;
    } else {
      throw std::invalid_argument("unknown argument " + std::string(arg));
    }
  }
  if (options.smoke) {
    options.tol = 0.05;
    options.halo = 3;
    options.margin = 1;
  }
  return options;
}

std::string join(const std::vector<std::string>& names, const char* sep = "+")
{
  std::string out;
  for (const std::string& name : names) {
    if (!out.empty()) {
      out += sep;
    }
    out += name;
  }
  return out;
}

// In a smoke run, only the first `keep` entries of a list.
template <class T>
std::vector<T> trim(std::vector<T> list, const bool smoke, const int keep = 1)
{
  if (smoke && static_cast<int>(list.size()) > keep) {
    list.resize(keep);
  }
  return list;
}

std::string fmt(const double value)
{
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.6g", value);
  return buf;
}

// One measurement: a quantity's truth, its standard error, and the value a
// simplification gives for it, when one applies.
struct Row
{
  std::string experiment;
  std::string name;
  std::string quantity;
  double truth;
  double sigma;
  std::optional<double> model;
};

class Lab
{
 public:
  explicit Lab(const Options& options)
      : options_(options),
        stack_(readStack(options.itf)),
        solver_({.threads = options.threads}),
        layer_(layer(options.layer))
  {
    if (!layer_.valid()) {
      throw std::invalid_argument("the experiments need a layer (--layer)");
    }
    for (const pex::Layer below_layer : pex::layersBelow(stack_, layer_)) {
      below_.push_back(stack_.name(below_layer));
    }
    for (const pex::Layer above_layer : pex::layersAbove(stack_, layer_)) {
      above_.push_back(stack_.name(above_layer));
    }
    if (!options.csv.empty()) {
      csv_.open(options.csv);
      if (!csv_.good()) {
        throw std::runtime_error("cannot write " + options.csv);
      }
      csv_ << "experiment,stack,layer,case,quantity,truth,sigma,model,error\n";
    }
  }

  // The stack, with whatever the reader skipped reported.
  static fsv::Stack readStack(const std::string& itf)
  {
    std::vector<fsv::ItfWarning> warnings;
    fsv::Stack stack = fsv::readItfFile(itf, &warnings);
    for (const fsv::ItfWarning& warning : warnings) {
      std::printf("# %s line %d: %s\n",
                  itf.c_str(),
                  warning.line,
                  warning.message.c_str());
    }
    return stack;
  }

  // The handle of a layer the experiments name; none for "". Throws for
  // a name the stack lacks.
  pex::Layer layer(const std::string& name) const
  {
    if (name.empty()) {
      return {};
    }
    const pex::Layer handle = stack_.layer(name);
    if (!handle.valid()) {
      throw std::invalid_argument("the stack has no layer " + name);
    }
    return handle;
  }
  const fsv::Stack::Conductor& conductor(const std::string& name) const
  {
    return stack_.conductor(layer(name));
  }

  const fsv::Stack& stack() const { return stack_; }
  const Options& options() const { return options_; }
  pex::Layer layer() const { return layer_; }
  double minWidth() const { return stack_.conductor(layer_).min_width; }
  double minSpacing() const { return stack_.conductor(layer_).min_spacing; }
  // The covering layers, nearest first.
  const std::vector<std::string>& below() const { return below_; }
  const std::vector<std::string>& above() const { return above_; }
  std::string nearestBelow() const
  {
    return below_.empty() ? "" : below_.front();
  }
  std::string nearestAbove() const
  {
    return above_.empty() ? "" : above_.front();
  }

  fsv::CapRow solve(const fsv::Geometry& geometry,
                    const int master,
                    const double tol)
  {
    const fsv::Scene scene(geometry, stack_);
    return solver_.solve(scene, master, solveOptions(tol));
  }

  fsv::CapRow solve(const fsv::Geometry2D& geometry,
                    const int master,
                    const double tol)
  {
    const fsv::Scene2D scene(geometry, stack_);
    return solver_.solve(scene, master, solveOptions(tol));
  }

  void row(const std::string& experiment,
           const std::string& name,
           const std::string& quantity,
           const double truth,
           const double sigma,
           const std::optional<double> model = std::nullopt)
  {
    const Row measurement{
        .experiment = experiment,
        .name = name,
        .quantity = quantity,
        .truth = truth,
        .sigma = sigma,
        .model = model,
    };
    rows_.push_back(measurement);
    std::string error;
    if (model) {
      error = fmt(*model / truth - 1);
    }
    std::printf("%-4s %-40s %-12s %12s %10s %12s %10s\n",
                experiment.c_str(),
                name.c_str(),
                quantity.c_str(),
                fmt(truth).c_str(),
                fmt(sigma).c_str(),
                model ? fmt(*model).c_str() : "",
                error.c_str());
    std::fflush(stdout);
    if (csv_.is_open()) {
      csv_ << experiment << ',' << stack_.technology() << ',' << options_.layer
           << ',' << name << ',' << quantity << ',' << fmt(truth) << ','
           << fmt(sigma) << ',' << (model ? fmt(*model) : "") << ',' << error
           << '\n';
      csv_.flush();
    }
  }

 private:
  static fsv::SolveOptions solveOptions(const double tol)
  {
    fsv::SolveOptions options;
    options.tol_total = tol;
    options.tol_coupling = tol;
    return options;
  }

  Options options_;
  fsv::Stack stack_;
  fsv::Solver solver_;
  const pex::Layer layer_;
  std::vector<std::string> below_;
  std::vector<std::string> above_;
  std::vector<Row> rows_;
  std::ofstream csv_;
};

// A covering context: the plane below and above, "" for none.
struct Context
{
  std::string below;
  std::string above;

  std::string name() const
  {
    return (below.empty() ? "sub" : below) + "/"
           + (above.empty() ? "open" : above);
  }
};

std::vector<Context> contexts(const Lab& lab, const bool all)
{
  std::vector<Context> out{{.below = "", .above = ""}};
  if (all) {
    out.push_back({.below = lab.nearestBelow(), .above = ""});
    out.push_back({.below = "", .above = lab.nearestAbove()});
  }
  out.push_back({.below = lab.nearestBelow(), .above = lab.nearestAbove()});
  return out;
}

// Per-unit-length values of a wire alone in a context, from the 2D pattern:
// total and, with a plane above or below, the couplings to them.
struct PerLength
{
  double total;
  double below;
  double above;
  double ground() const { return total - below - above; }
};

PerLength perLength(Lab& lab,
                    const Context& ctx,
                    const double width,
                    const double tol)
{
  pex::LateralPattern pattern;
  pattern.layer = lab.layer();
  pattern.width = width;
  pattern.below = lab.layer(ctx.below);
  pattern.above = lab.layer(ctx.above);
  pattern.extent = lab.options().extent;
  const pex::LateralPattern::Section section = pattern.build(lab.stack());
  const fsv::CapRow row = lab.solve(section.geometry, section.wire, tol);
  return {
      .total = row.total(),
      .below
      = section.below != pex::kNullNetIndex ? row.coupling(section.below) : 0,
      .above
      = section.above != pex::kNullNetIndex ? row.coupling(section.above) : 0,
  };
}

// A 3D wire along y over [0, length], centered on x = 0, with the context's
// planes extending `margin` past its ends.
struct Wire3D
{
  pex::PatternBuilder builder;
  pex::NetIndex wire;
  pex::NetIndex below = pex::kNullNetIndex;
  pex::NetIndex above = pex::kNullNetIndex;
};

Wire3D wire3D(const Lab& lab,
              const Context& ctx,
              const double width,
              const double length,
              const double margin)
{
  pex::EndPattern pattern;
  pattern.layer = lab.layer();
  pattern.width = width;
  pattern.length = length;
  pattern.below = lab.layer(ctx.below);
  pattern.above = lab.layer(ctx.above);
  pattern.extent = lab.options().extent;
  pattern.margin = margin;
  pex::EndPattern::Wire wire = pattern.build(lab.stack());
  return {
      .builder = pex::PatternBuilder(lab.stack(), std::move(wire.geometry)),
      .wire = wire.wire,
      .below = wire.below,
      .above = wire.above,
  };
}

// Per-length values of a wire in a context from the 2D pattern, with or
// without neighbors at minimum spacing on both sides: the total, the
// couplings to the planes, and to the left neighbor.
struct PerLength2
{
  double total = 0;
  double below = 0;
  double above = 0;
  double left = 0;
  double plane(const bool over) const { return over ? above : below; }
};

PerLength2 perLength2(Lab& lab,
                      const Context& ctx,
                      const bool neighbors,
                      const double tol)
{
  const Options& options = lab.options();
  pex::LateralPattern pattern;
  pattern.layer = lab.layer();
  pattern.width = lab.minWidth();
  pattern.left = pattern.right = neighbors ? lab.minSpacing() : -1;
  pattern.below = lab.layer(ctx.below);
  pattern.above = lab.layer(ctx.above);
  pattern.extent = options.extent;
  const pex::LateralPattern::Section section = pattern.build(lab.stack());
  const fsv::CapRow row = lab.solve(section.geometry, section.wire, tol);
  PerLength2 per_length;
  per_length.total = row.total();
  per_length.below
      = section.below != pex::kNullNetIndex ? row.coupling(section.below) : 0;
  per_length.above
      = section.above != pex::kNullNetIndex ? row.coupling(section.above) : 0;
  per_length.left
      = section.left != pex::kNullNetIndex ? row.coupling(section.left) : 0;
  return per_length;
}

// Per-length values of a wire of minimum width along y under (or over) an
// array of crossing wires of width `crossing_width` at `pitch` on `cover`, from
// two lengths, which cancels the ends. Optionally with neighbors at minimum
// spacing on both sides, and with a plane on the nearest layer on the
// other side.
struct Crossed
{
  double total = 0;
  double cross = 0;
  double ground = 0;
  double left = 0;
  double other = 0;  // the plane on the other side
  double sigma = 0;
};

Crossed crossed(Lab& lab,
                const std::string& cover,
                const bool over,
                const double crossing_width,
                const double pitch,
                const bool neighbors,
                const std::string& other)
{
  const Options& options = lab.options();
  const std::vector<double> wanted
      = options.smoke ? std::vector<double>{4, 8} : std::vector<double>{10, 30};
  // Whole pitches, differing by at least one.
  const int pitches_short
      = std::max(1, static_cast<int>(std::lround(wanted[0] / pitch)));
  const int pitches_long = std::max(
      pitches_short + 1, static_cast<int>(std::lround(wanted[1] / pitch)));
  Crossed sum[2];
  double length[2];
  for (int i = 0; i < 2; i++) {
    pex::CrossingPattern pattern;
    pattern.layer = lab.layer();
    pattern.cover = lab.layer(cover);
    pattern.width = lab.minWidth();
    pattern.crossing_width = crossing_width;
    pattern.pitch = pitch;
    pattern.length = (i == 0 ? pitches_short : pitches_long) * pitch;
    pattern.spacing = neighbors ? lab.minSpacing() : -1;
    pattern.other = lab.layer(other);
    pattern.extent = options.extent;
    const pex::CrossingPattern::Array array = pattern.build(lab.stack());
    const fsv::CapRow row = lab.solve(array.geometry, array.wire, options.tol);
    sum[i].total = row.total();
    sum[i].cross = row.coupling(array.cross);
    sum[i].ground = -row.ground;
    sum[i].left
        = array.left != pex::kNullNetIndex ? row.coupling(array.left) : 0;
    sum[i].other
        = array.other != pex::kNullNetIndex ? row.coupling(array.other) : 0;
    sum[i].sigma = row.sigma[array.wire];
    length[i] = array.length;
  }
  const double length_delta = length[1] - length[0];
  Crossed per_length;
  per_length.total = (sum[1].total - sum[0].total) / length_delta;
  per_length.cross = (sum[1].cross - sum[0].cross) / length_delta;
  per_length.ground = (sum[1].ground - sum[0].ground) / length_delta;
  per_length.left = (sum[1].left - sum[0].left) / length_delta;
  per_length.other = (sum[1].other - sum[0].other) / length_delta;
  per_length.sigma = std::hypot(sum[0].sigma, sum[1].sigma) / length_delta;
  return per_length;
}

// e2: a wire of minimum width under (or over) an array of crossing wires on
// the nearest covering layer, at a coverage fraction `coverage` = width /
// pitch. Two simplifications: the plane × coverage rule (`coverage` times the
// plane's per-length value plus 1 - `coverage` times the open one), and a
// blend, where the array's share (`share_total`, `share_cross`) of the plane's
// effect is measured on the wire alone and then applied to the wire with
// neighbors, with a plane on the other side, and with both: a blend table per
// (layer, cover, `crossing_width`, pitch) that stays separate from the lateral
// table.
void crossing(Lab& lab)
{
  const Options& options = lab.options();
  for (const std::string& cover : {lab.nearestAbove(), lab.nearestBelow()}) {
    if (cover.empty()) {
      continue;
    }
    const bool over = cover == lab.nearestAbove();
    const std::string other = over ? lab.nearestBelow() : lab.nearestAbove();
    const Context plane{.below = over ? "" : cover, .above = over ? cover : ""};
    const Context with_other{
        .below = over ? other : "",
        .above = over ? "" : other,
    };
    const Context both{
        .below = over ? other : cover,
        .above = over ? cover : other,
    };
    const double cover_min_width = lab.conductor(cover).min_width;
    // 2D values: [neighbors][other plane] for the open and the plane case.
    PerLength2 open[2][2];
    PerLength2 covered[2][2];
    for (const int with_neighbors : {0, 1}) {
      for (const int other_plane : {0, 1}) {
        if (other_plane == 1 && other.empty()) {
          continue;
        }
        open[with_neighbors][other_plane] = perLength2(
            lab,
            other_plane ? with_other : Context{.below = "", .above = ""},
            with_neighbors,
            options.tol / 3);
        covered[with_neighbors][other_plane] = perLength2(
            lab, other_plane ? both : plane, with_neighbors, options.tol / 3);
      }
    }
    for (const double width_factor :
         trim(std::vector<double>{1, 2, 5}, options.smoke)) {
      const double crossing_width = width_factor * cover_min_width;
      for (const double coverage :
           trim(std::vector<double>{0.1, 0.25, 0.5, 0.75}, options.smoke)) {
        const double pitch = crossing_width / coverage;
        const Crossed base
            = crossed(lab, cover, over, crossing_width, pitch, false, "");
        const std::string name = (over ? "over " : "under ") + cover
                                 + " wc=" + fmt(width_factor)
                                 + "wmin f=" + fmt(coverage);
        const PerLength2& open_alone = open[0][0];
        const PerLength2& covered_alone = covered[0][0];
        lab.row(
            "e2",
            name,
            "total/len",
            base.total,
            base.sigma,
            coverage * covered_alone.total + (1 - coverage) * open_alone.total);
        lab.row("e2",
                name,
                "cross/len",
                base.cross,
                base.sigma,
                coverage * covered_alone.plane(over));
        lab.row("e2",
                name,
                "ground/len",
                base.ground,
                base.sigma,
                coverage * (covered_alone.total - covered_alone.plane(over))
                    + (1 - coverage) * open_alone.total);
        // The array's share of the plane's effect, on the wire alone.
        const double share_total = (base.total - open_alone.total)
                                   / (covered_alone.total - open_alone.total);
        const double share_cross = base.cross / covered_alone.plane(over);
        lab.row("e2",
                name,
                "g_total",
                share_total,
                base.sigma / (covered_alone.total - open_alone.total));
        lab.row("e2",
                name,
                "g_cross",
                share_cross,
                base.sigma / covered_alone.plane(over));
        for (const int with_neighbors : {1, 0}) {
          for (const int other_plane : {0, 1}) {
            if (with_neighbors == 0 && other_plane == 0) {
              continue;
            }
            if (other_plane == 1 && other.empty()) {
              continue;
            }
            const Crossed measured = crossed(lab,
                                             cover,
                                             over,
                                             crossing_width,
                                             pitch,
                                             with_neighbors,
                                             other_plane ? other : "");
            const PerLength2& open_case = open[with_neighbors][other_plane];
            const PerLength2& covered_case
                = covered[with_neighbors][other_plane];
            const std::string variant = name
                                        + (with_neighbors ? " +neighbors" : "")
                                        + (other_plane ? " +" + other : "");
            lab.row("e2",
                    variant,
                    "total/len",
                    measured.total,
                    measured.sigma,
                    (1 - share_total) * open_case.total
                        + share_total * covered_case.total);
            lab.row("e2",
                    variant,
                    "cross/len",
                    measured.cross,
                    measured.sigma,
                    share_cross * covered_case.plane(over));
            if (with_neighbors) {
              lab.row("e2",
                      variant,
                      "left/len",
                      measured.left,
                      measured.sigma,
                      (1 - share_total) * open_case.left
                          + share_total * covered_case.left);
            }
            if (other_plane) {
              lab.row("e2",
                      variant,
                      "other/len",
                      measured.other,
                      measured.sigma,
                      (1 - share_total) * open_case.plane(!over)
                          + share_total * covered_case.plane(!over));
            }
          }
        }
      }
    }
  }
}

// e3: short wires against per-unit-length × length. The excess is what the
// two ends add; it should settle to a constant once the ends stop
// interacting. Then two line ends facing each other across a gap.
void ends(Lab& lab)
{
  const Options& options = lab.options();
  const std::vector<double> lengths
      = options.smoke ? std::vector<double>{0.5, 2}
                      : std::vector<double>{0.3, 0.5, 1, 2, 5, 10};
  for (const Context& ctx : trim(contexts(lab, true), options.smoke)) {
    for (const double width_factor :
         trim(std::vector<double>{1, 2, 5}, options.smoke)) {
      const double width = width_factor * lab.minWidth();
      const PerLength per_length = perLength(lab, ctx, width, options.tol / 3);
      for (const double length : lengths) {
        Wire3D layout = wire3D(lab, ctx, width, length, options.extent);
        const fsv::CapRow row
            = lab.solve(layout.builder.geometry(), layout.wire, options.tol);
        const std::string name
            = ctx.name() + " w=" + fmt(width_factor) + "wmin L=" + fmt(length);
        lab.row("e3",
                name,
                "total",
                row.total(),
                row.sigma[layout.wire],
                per_length.total * length);
        lab.row("e3",
                name,
                "end_excess",
                row.total() - per_length.total * length,
                row.sigma[layout.wire]);
      }
    }
  }
  // Facing ends: wire a over [0, L], wire b (`facing_wire`) over [L + gap, 2L +
  // gap].
  const double width = lab.minWidth();
  const double length = options.smoke ? 2 : 5;
  const Context ctx{.below = "", .above = ""};
  Wire3D alone = wire3D(lab, ctx, width, length, 0);
  const double single
      = lab.solve(alone.builder.geometry(), alone.wire, options.tol).total();
  for (const double gap_factor :
       trim(std::vector<double>{1, 2, 5}, options.smoke)) {
    const double gap = gap_factor * lab.minSpacing();
    Wire3D layout = wire3D(lab, ctx, width, length, 0);
    const pex::NetIndex facing_wire = layout.builder.net("b");
    layout.builder.add(lab.layer(),
                       facing_wire,
                       -width / 2,
                       length + gap,
                       width / 2,
                       2 * length + gap);
    const fsv::CapRow row
        = lab.solve(layout.builder.geometry(), layout.wire, options.tol);
    const std::string name
        = "facing gap=" + fmt(gap_factor) + "smin L=" + fmt(length);
    lab.row("e3", name, "total", row.total(), row.sigma[layout.wire], single);
    lab.row("e3",
            name,
            "end_coupling",
            row.coupling(facing_wire),
            row.sigma[facing_wire]);
  }
}

// A cross section with `count` neighbors on each side of a minimum-width wire,
// all at the same spacing, in a context.
struct Neighbors
{
  fsv::Geometry2D geometry;
  pex::NetIndex wire;
  std::vector<int> left;
  std::vector<int> right;
};

Neighbors neighbors(const Lab& lab,
                    const Context& ctx,
                    const int count,
                    const double spacing,
                    const double neighbor_width)
{
  const Options& options = lab.options();
  pex::SectionBuilder builder(lab.stack());
  Neighbors section;
  const double half = lab.minWidth() / 2;
  section.wire = builder.net("wire");
  builder.add(lab.layer(), section.wire, -half, half);
  for (int i = 1; i <= count; i++) {
    const double edge = half + i * spacing + (i - 1) * neighbor_width;
    section.left.push_back(builder.net("l" + std::to_string(i)));
    builder.add(
        lab.layer(), section.left.back(), -edge - neighbor_width, -edge);
    section.right.push_back(builder.net("r" + std::to_string(i)));
    builder.add(lab.layer(), section.right.back(), edge, edge + neighbor_width);
  }
  if (!ctx.below.empty()) {
    builder.add(lab.layer(ctx.below),
                builder.net("below"),
                -options.extent,
                options.extent);
  }
  if (!ctx.above.empty()) {
    builder.add(lab.layer(ctx.above),
                builder.net("above"),
                -options.extent,
                options.extent);
  }
  section.geometry = std::move(builder.geometry());
  return section;
}

// e4: neighbors beyond the nearest, and the nearest neighbor's width.
// The simplification keeps only the nearest neighbor at minimum width.
void lateral(Lab& lab)
{
  const Options& options = lab.options();
  for (const Context& ctx : trim(contexts(lab, false), options.smoke)) {
    for (const double spacing_factor :
         trim(std::vector<double>{1, 2, 3}, options.smoke)) {
      const double spacing = spacing_factor * lab.minSpacing();
      double total_nearest_only = 0;
      double coupling_nearest_only = 0;
      for (const int neighbor_count :
           trim(std::vector<int>{1, 2, 3}, options.smoke, 2)) {
        const Neighbors section
            = neighbors(lab, ctx, neighbor_count, spacing, lab.minWidth());
        const fsv::CapRow row
            = lab.solve(section.geometry, section.wire, options.tol);
        const std::string name = ctx.name() + " s=" + fmt(spacing_factor)
                                 + "smin k=" + std::to_string(neighbor_count);
        if (neighbor_count == 1) {
          total_nearest_only = row.total();
          coupling_nearest_only = row.coupling(section.left[0]);
          lab.row(
              "e4", name, "total", total_nearest_only, row.sigma[section.wire]);
          lab.row("e4",
                  name,
                  "c1",
                  coupling_nearest_only,
                  row.sigma[section.left[0]]);
        } else {
          lab.row("e4",
                  name,
                  "total",
                  row.total(),
                  row.sigma[section.wire],
                  total_nearest_only);
          lab.row("e4",
                  name,
                  "c1",
                  row.coupling(section.left[0]),
                  row.sigma[section.left[0]],
                  coupling_nearest_only);
          lab.row("e4",
                  name,
                  "c" + std::to_string(neighbor_count),
                  row.coupling(section.left[neighbor_count - 1]),
                  row.sigma[section.left[neighbor_count - 1]]);
        }
      }
    }
    double total_min = 0;
    double coupling_min = 0;
    for (const double width_factor :
         trim(std::vector<double>{1, 3, 10}, options.smoke, 2)) {
      const Neighbors section = neighbors(
          lab, ctx, 1, lab.minSpacing(), width_factor * lab.minWidth());
      const fsv::CapRow row
          = lab.solve(section.geometry, section.wire, options.tol);
      const std::string name
          = ctx.name() + " s=1smin wn=" + fmt(width_factor) + "wmin";
      if (width_factor == 1) {
        total_min = row.total();
        coupling_min = row.coupling(section.left[0]);
        lab.row("e4", name, "total", total_min, row.sigma[section.wire]);
        lab.row("e4", name, "c1", coupling_min, row.sigma[section.left[0]]);
      } else {
        lab.row("e4",
                name,
                "total",
                row.total(),
                row.sigma[section.wire],
                total_min);
        lab.row("e4",
                name,
                "c1",
                row.coupling(section.left[0]),
                row.sigma[section.left[0]],
                coupling_min);
      }
    }
  }
}

// e5: planes on the three nearest layers below and above, present or absent
// in every combination. The simplification keeps only the nearest present
// plane on each side.
void vertical(Lab& lab)
{
  const Options& options = lab.options();
  const std::vector<std::string> below = trim(lab.below(), options.smoke, 1);
  const std::vector<std::string> above = trim(lab.above(), options.smoke, 1);
  const unsigned below_count = std::min<size_t>(3, below.size());
  const unsigned above_count = std::min<size_t>(3, above.size());
  std::map<std::string, double> nearest_only;
  auto run = [&](const std::vector<std::string>& planes_below,
                 const std::vector<std::string>& planes_above) {
    pex::SectionBuilder builder(lab.stack());
    const pex::NetIndex wire = builder.net("wire");
    builder.add(lab.layer(), wire, -lab.minWidth() / 2, lab.minWidth() / 2);
    for (const std::string& layer : planes_below) {
      builder.add(lab.layer(layer),
                  builder.net(layer),
                  -options.extent,
                  options.extent);
    }
    for (const std::string& layer : planes_above) {
      builder.add(lab.layer(layer),
                  builder.net(layer),
                  -options.extent,
                  options.extent);
    }
    const fsv::CapRow row = lab.solve(builder.geometry(), wire, options.tol);
    return std::pair{row.total(), row.sigma[wire]};
  };
  for (unsigned below_mask = 0; below_mask < (1U << below_count);
       below_mask++) {
    for (unsigned above_mask = 0; above_mask < (1U << above_count);
         above_mask++) {
      std::vector<std::string> present_below;
      std::vector<std::string> present_above;
      for (unsigned i = 0; i < below_count; i++) {
        if (((below_mask >> i) & 1U) != 0) {
          present_below.push_back(below[i]);
        }
      }
      for (unsigned i = 0; i < above_count; i++) {
        if (((above_mask >> i) & 1U) != 0) {
          present_above.push_back(above[i]);
        }
      }
      const std::string key
          = (present_below.empty() ? "sub" : present_below.front()) + "/"
            + (present_above.empty() ? "open" : present_above.front());
      const auto [total, sigma] = run(present_below, present_above);
      const std::string name
          = (present_below.empty() ? "sub" : join(present_below)) + "/"
            + (present_above.empty() ? "open" : join(present_above));
      const bool nearest
          = present_below.size() <= 1 && present_above.size() <= 1;
      if (nearest) {
        nearest_only[key] = total;
        lab.row("e5", name, "total", total, sigma);
      } else {
        lab.row("e5", name, "total", total, sigma, nearest_only.at(key));
      }
    }
  }
}

// The lateral tables of the layer, for e6 and e7: two contexts, the wire
// alone and between the nearest covers.
pex::Model buildTables(const Lab& lab)
{
  const Options& options = lab.options();
  pex::BuildOptions build_options;
  build_options.cover_tolerance = 0;  // the contexts below, by depth
  if (options.smoke) {
    build_options.width_factors = {1};
    build_options.spacing_factors = {1, 3};
    build_options.lateral_reach = build_options.lateral_reach_one_sided = 0;
  }
  build_options.below_depth = options.smoke ? 0 : 1;
  build_options.above_depth = options.smoke ? 0 : 1;
  build_options.tol = options.tol;
  build_options.threads = options.threads;
  build_options.extent = options.extent;
  const auto start = std::chrono::steady_clock::now();
  build_options.progress = [&](const int done, const int total) {
    if (done % 50 == 0 || done == total) {
      const double seconds = std::chrono::duration<double>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();
      std::printf("# tables: %d of %d solves, %.0f s\n", done, total, seconds);
      std::fflush(stdout);
    }
  };
  pex::Model model;
  pex::buildLateral(lab.stack(), lab.layer(), build_options, model);
  return model;
}

std::string spacingName(const pex::LateralTable& table, const int spacing_index)
{
  return std::cmp_equal(spacing_index, table.spacings().size())
             ? "open"
             : fmt(table.spacings()[spacing_index]);
}

// e6: unequal spacings against the mix of the two symmetric cases: the
// ground averaged, each coupling from its own side's symmetric case.
void asymmetric(Lab& lab, const pex::Model& model)
{
  const double tol = lab.options().tol;
  for (const auto& [key, table] : model.laterals()) {
    if (!key.below.empty() && key.above.empty()) {
      continue;  // the wire alone and between covers are enough
    }
    if (key.below.empty() != key.above.empty()) {
      continue;
    }
    const Context ctx{.below = key.below, .above = key.above};
    const int spacing_count = table.spacingCount();
    for (int width_index = 0; width_index < table.widthCount(); width_index++) {
      for (int left_index = 0; left_index < spacing_count; left_index++) {
        {
          // The grid itself, for offline checks of the interpolation.
          const pex::LateralCap& cap
              = table.at(width_index, left_index, left_index);
          const std::string name = ctx.name()
                                   + " w=" + fmt(table.widths()[width_index])
                                   + " s=" + spacingName(table, left_index)
                                   + "/" + spacingName(table, left_index);
          const double total = cap.total();
          lab.row("e6", name, "ground", cap.rest(), tol * total);
          if (left_index < spacing_count - 1) {
            lab.row("e6", name, "left", cap.left, tol * total);
          }
        }
        for (int right_index = left_index + 1; right_index < spacing_count;
             right_index++) {
          const pex::LateralCap& truth
              = table.at(width_index, left_index, right_index);
          const pex::LateralCap& left_symmetric
              = table.at(width_index, left_index, left_index);
          const pex::LateralCap& right_symmetric
              = table.at(width_index, right_index, right_index);
          const double total = truth.total();
          const std::string name = ctx.name()
                                   + " w=" + fmt(table.widths()[width_index])
                                   + " s=" + spacingName(table, left_index)
                                   + "/" + spacingName(table, right_index);
          lab.row("e6",
                  name,
                  "ground",
                  truth.rest(),
                  tol * total,
                  (left_symmetric.rest() + right_symmetric.rest()) / 2);
          if (left_index < spacing_count - 1) {
            lab.row("e6",
                    name,
                    "left",
                    truth.left,
                    tol * total,
                    left_symmetric.left);
          }
          if (right_index < spacing_count - 1) {
            lab.row("e6",
                    name,
                    "right",
                    truth.right,
                    tol * total,
                    right_symmetric.right);
          }
        }
      }
    }
  }
}

// e7: the interpolated table against solves at off-grid widths and
// spacings, including spacings past the grid, which the table treats as
// open.
void interpolation(Lab& lab, const pex::Model& model)
{
  const Options& options = lab.options();
  struct Pair
  {
    double left;  // multiples of the minimum spacing; < 0 is open
    double right;
  };
  const std::vector<Pair> pairs
      = options.smoke ? std::vector<Pair>{{.left = 1.12, .right = 1.12},
                                          {.left = 1.73, .right = -1},}
                      : std::vector<Pair>{
                            {.left = 1.12, .right = 1.12},
                            {.left = 1.73, .right = 1.73},
                            {.left = 2.45, .right = 2.45},
                            {.left = 3.87, .right = 3.87},
                            {.left = 7.07, .right = 7.07},
                            {.left = 1.12, .right = 3.87},
                            {.left = 1.73, .right = -1},
                            {.left = 12, .right = 12},
                            {.left = 15, .right = -1},
                        };
  for (const auto& [key, table] : model.laterals()) {
    if (key.below.empty() != key.above.empty()) {
      continue;
    }
    const Context ctx{.below = key.below, .above = key.above};
    // 20 is past the grid: the table clamps it to its widest wire.
    for (const double width_factor :
         trim(std::vector<double>{1.22, 2.45, 7.07, 20}, options.smoke)) {
      const double width = width_factor * lab.minWidth();
      for (const Pair& pair : pairs) {
        const double spacing_left
            = pair.left < 0 ? -1 : pair.left * lab.minSpacing();
        const double spacing_right
            = pair.right < 0 ? -1 : pair.right * lab.minSpacing();
        pex::LateralPattern pattern;
        pattern.layer = lab.layer();
        pattern.width = width;
        pattern.left = spacing_left;
        pattern.right = spacing_right;
        pattern.below = lab.layer(key.below);
        pattern.above = lab.layer(key.above);
        pattern.extent = options.extent;
        const pex::LateralPattern::Section section = pattern.build(lab.stack());
        const fsv::CapRow row
            = lab.solve(section.geometry, section.wire, options.tol);
        const double left = section.left != pex::kNullNetIndex
                                ? row.coupling(section.left)
                                : 0;
        const double right = section.right != pex::kNullNetIndex
                                 ? row.coupling(section.right)
                                 : 0;
        const pex::LateralCap model_cap
            = model.lateral(key, width, spacing_left, spacing_right);
        const std::string name
            = ctx.name() + " w=" + fmt(width_factor)
              + "wmin s=" + (pair.left < 0 ? "open" : fmt(pair.left)) + "/"
              + (pair.right < 0 ? "open" : fmt(pair.right)) + "smin";
        lab.row("e7",
                name,
                "ground",
                row.total() - left - right,
                row.sigma[section.wire],
                model_cap.rest());
        if (section.left != pex::kNullNetIndex) {
          lab.row("e7",
                  name,
                  "left",
                  left,
                  row.sigma[section.left],
                  model_cap.left);
        }
        if (section.right != pex::kNullNetIndex) {
          lab.row("e7",
                  name,
                  "right",
                  right,
                  row.sigma[section.right],
                  model_cap.right);
        }
      }
    }
  }
}

// The end excess of a wire of minimum width in a context: its 3D total
// less per-unit-length × length, for a length past which the ends no
// longer interact.
double endExcess(Lab& lab, const Context& ctx, const double length)
{
  const Options& options = lab.options();
  const double width = lab.minWidth();
  const PerLength per_length = perLength(lab, ctx, width, options.tol / 3);
  Wire3D layout = wire3D(lab, ctx, width, length, options.extent);
  return lab.solve(layout.builder.geometry(), layout.wire, options.tol).total()
         - per_length.total * length;
}

// e1: a wire of minimum width whose context changes along it: a neighbor
// at minimum spacing beside its first third, and the nearest cover above
// its second half. The simplification sums the pieces' per-unit-length
// values and adds half the end excess of each end's context.
void additivity(Lab& lab)
{
  const Options& options = lab.options();
  if (lab.nearestAbove().empty()) {
    return;
  }
  const double width = lab.minWidth();
  const double spacing = lab.minSpacing();
  const double length = options.smoke ? 3 : 10;
  const Context open{.below = "", .above = ""};
  const Context covered{.below = "", .above = lab.nearestAbove()};
  // Per-unit-length values of the three pieces.
  pex::LateralPattern pattern;
  pattern.layer = lab.layer();
  pattern.width = width;
  pattern.left = spacing;
  pattern.extent = options.extent;
  const pex::LateralPattern::Section beside = pattern.build(lab.stack());
  const fsv::CapRow beside_row
      = lab.solve(beside.geometry, beside.wire, options.tol / 3);
  const PerLength alone = perLength(lab, open, width, options.tol / 3);
  const PerLength under = perLength(lab, covered, width, options.tol / 3);
  const double end_excess_open = endExcess(lab, open, length);
  const double end_excess_cover = endExcess(lab, covered, length);

  Wire3D layout = wire3D(lab, open, width, length, 0);
  const pex::NetIndex neighbor = layout.builder.net("neighbor");
  const double neighbor_end = length / 3;
  const double cover_start = length / 2;
  layout.builder.add(lab.layer(),
                     neighbor,
                     -width / 2 - spacing - width,
                     0,
                     -width / 2 - spacing,
                     neighbor_end);
  const pex::NetIndex cover = layout.builder.net("cover");
  layout.builder.add(lab.layer(lab.nearestAbove()),
                     cover,
                     -options.extent,
                     cover_start,
                     options.extent,
                     length + options.extent);
  const fsv::CapRow row
      = lab.solve(layout.builder.geometry(), layout.wire, options.tol);
  const std::string name = "neighbor 0-" + fmt(neighbor_end) + " cover "
                           + fmt(cover_start) + "-" + fmt(length);
  lab.row("e1",
          name,
          "total",
          row.total(),
          row.sigma[layout.wire],
          beside_row.total() * neighbor_end
              + alone.total * (cover_start - neighbor_end)
              + under.total * (length - cover_start) + end_excess_open / 2
              + end_excess_cover / 2);
  lab.row("e1",
          name,
          "neighbor",
          row.coupling(neighbor),
          row.sigma[neighbor],
          beside_row.coupling(beside.left) * neighbor_end);
  lab.row("e1",
          name,
          "cover",
          row.coupling(cover),
          row.sigma[cover],
          under.above * (length - cover_start));
}

// e8: what a via adds to a wire's total: a wire on the layer with a via
// to the layer above (a square cut of the smaller minimum width) and a
// 1 µm perpendicular stub there, with and without the cut. The stub's share
// stands in as the simplification: the via's own capacitance is what the
// model would miss.
void vias(Lab& lab)
{
  const Options& options = lab.options();
  const std::string upper = lab.nearestAbove();
  if (upper.empty()) {
    return;
  }
  std::string cut;
  for (const fsv::Stack::Via& via : lab.stack().vias()) {
    if (via.lower == lab.layer() && via.upper == lab.layer(upper)) {
      cut = via.name;
    }
  }
  if (cut.empty()) {
    std::printf(
        "# e8: no via from %s to %s\n", options.layer.c_str(), upper.c_str());
    return;
  }
  const double width = lab.minWidth();
  const double side = std::min(width, lab.conductor(upper).min_width);
  const double length = options.smoke ? 1 : 2;
  for (const std::string& where :
       trim(std::vector<std::string>{"end", "middle"}, options.smoke)) {
    const double y = where == "end" ? length - side : (length - side) / 2;
    double totals[2];
    double sigma = 0;
    for (const bool with_cut : {false, true}) {
      Wire3D layout = wire3D(lab, {.below = "", .above = ""}, width, length, 0);
      layout.builder.add(lab.layer(upper),
                         layout.wire,
                         -0.5 - side / 2,
                         y,
                         0.5 + side / 2,
                         y + side);
      if (with_cut) {
        layout.builder.add(
            lab.layer(cut), layout.wire, -side / 2, y, side / 2, y + side);
      }
      const fsv::CapRow row
          = lab.solve(layout.builder.geometry(), layout.wire, options.tol / 3);
      totals[with_cut] = row.total();
      sigma = std::hypot(sigma, row.sigma[layout.wire]);
    }
    std::string name = cut;
    name.append(" at the ").append(where).append(" L=").append(fmt(length));
    lab.row("e8", name, "total", totals[1], sigma, totals[0]);
    lab.row("e8", name, "via_excess", totals[1] - totals[0], sigma);
  }
}

// The design for e9: LEF and DEF, or an ODB file.
struct Design
{
  std::unique_ptr<odb::dbDatabase, void (*)(odb::dbDatabase*)> db{
      nullptr,
      &odb::dbDatabase::destroy};
  odb::dbBlock* block = nullptr;
};

Design readDesign(const Options& options, utl::Logger& logger)
{
  Design design;
  design.db.reset(odb::dbDatabase::create());
  design.db->setLogger(&logger);
  if (!options.odb.empty()) {
    std::ifstream in(options.odb, std::ios::binary);
    if (!in.good()) {
      throw std::runtime_error("cannot read " + options.odb);
    }
    design.db->read(in);
    if (design.db->getChip() == nullptr
        || design.db->getChip()->getBlock() == nullptr) {
      throw std::runtime_error(options.odb + " has no block");
    }
    design.block = design.db->getChip()->getBlock();
    return design;
  }
  odb::lefin lef_reader(design.db.get(), &logger, false);
  std::vector<odb::dbLib*> libs;
  odb::dbTech* tech = nullptr;
  for (size_t i = 0; i < options.lefs.size(); i++) {
    const std::string lib_name = "lib" + std::to_string(i);
    odb::dbLib* lib
        = i == 0 ? lef_reader.createTechAndLib(
                       "tech", lib_name.c_str(), options.lefs[i].c_str())
                 : lef_reader.createLib(
                       tech, lib_name.c_str(), options.lefs[i].c_str());
    if (lib == nullptr) {
      throw std::runtime_error("cannot read " + options.lefs[i]);
    }
    tech = lib->getTech();
    libs.push_back(lib);
  }
  odb::dbChip* chip = odb::dbChip::create(design.db.get(), tech);
  odb::defin def_reader(design.db.get(), &logger);
  if (!def_reader.readChip(libs, options.def.c_str(), chip)) {
    throw std::runtime_error("cannot read " + options.def);
  }
  design.block = chip->getBlock();
  return design;
}

// The model for the given layers: read from --model when the file exists
// and was built from this stack with these settings, then built for the
// layers it lacks, and saved there after each layer, so a build that stops
// resumes where it was. Each layer's solves and time are printed.
pex::Model buildModel(const Lab& lab, const std::vector<std::string>& layers)
{
  const Options& options = lab.options();
  pex::BuildOptions build_options;
  build_options.below_depth = build_options.above_depth = options.depth;
  build_options.cover_tolerance = options.cover_tol;
  if (options.smoke) {
    build_options.width_factors = {1};
    build_options.spacing_factors = {1};
    build_options.below_depth = build_options.above_depth = 0;
    build_options.far_cover_factors = {};
    build_options.cover_tolerance = 0;
    build_options.end_length = 1;
    build_options.crossing_spacing_factors = {1};
    build_options.end_spacing_factors = {1};
    build_options.facing_factors = {1};
    build_options.diagonal_width_factors = {1};
    build_options.diagonal_gap_factors = {0, 2};
    build_options.diagonal_spacing_factors = {1};
    build_options.diagonal_far_spacing_factors = {1};
    build_options.diagonal_depth = 1;
    build_options.lateral_reach = build_options.lateral_reach_one_sided = 0;
    build_options.diagonal_reach = 0;
  }
  if (options.coarse) {
    build_options.width_factors = {1, 3};
    build_options.spacing_factors = {1, 2, 5};
    build_options.below_depth = build_options.above_depth = 1;
    build_options.far_cover_factors = {};
    build_options.cover_tolerance = 0;
    build_options.crossing_width_factors = {1};
    build_options.crossing_spacing_factors = {1};
    build_options.coverages = {0.25, 0.75};
    build_options.reach_factors = {0, 5};
    build_options.end_spacing_factors = {1};
    build_options.facing_factors = {1};
    build_options.diagonal_width_factors = {1};
    build_options.diagonal_gap_factors = {0, 1, 4};
    build_options.diagonal_spacing_factors = {1};
    build_options.diagonal_far_spacing_factors = {1};
    build_options.diagonal_depth = 1;
  }
  build_options.tol = options.model_tol > 0 ? options.model_tol : options.tol;
  build_options.threads = options.threads;
  build_options.extent = options.extent;
  build_options.layers = layers;
  const pex::ModelSource expected{
      .technology = lab.stack().technology(),
      .file = options.itf,
      .fingerprint = pex::buildFingerprint(lab.stack(), build_options),
      .stack = pex::stackFingerprint(lab.stack()),
  };
  pex::Model model;
  if (!options.model.empty()) {
    std::ifstream in(options.model);
    if (in.good()) {
      pex::ModelSource source;
      model = pex::readModel(in, &source);
      if (source.fingerprint != expected.fingerprint) {
        throw std::runtime_error(
            options.model + " was built from " + source.file + " ("
            + source.technology
            + ") with other settings, or the stack has changed since "
              "(fingerprint "
            + source.fingerprint + ", these settings "
            + expected.fingerprint + "); delete it or name another file");
      }
      std::printf("# reading the model from %s\n", options.model.c_str());
    }
  }
  const auto start = std::chrono::steady_clock::now();
  auto seconds_since = [](const auto time_point) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now()
                                         - time_point)
        .count();
  };
  int all_solves = 0;
  for (const std::string& layer : layers) {
    int solves = 0;
    build_options.progress = [&](int, int) { solves++; };
    const auto layer_start = std::chrono::steady_clock::now();
    // The model read above matches these options (its fingerprint did), so
    // a layer it holds keeps its plan without probing again.
    const std::optional<pex::CoverPlan> held
        = pex::heldCovers(lab.stack(), model, lab.layer(layer));
    pex::buildLayer(
        lab.stack(),
        lab.layer(layer),
        held ? *held
             : pex::planCovers(lab.stack(), lab.layer(layer), build_options),
        build_options,
        model);
    all_solves += solves;
    std::printf("# %s: %d solves, %.0f s; %d solves, %.0f s in all\n",
                layer.c_str(),
                solves,
                seconds_since(layer_start),
                all_solves,
                seconds_since(start));
    std::fflush(stdout);
    if (solves > 0 && !options.model.empty()) {
      pex::writeModelFile(model, expected, options.model);
      std::printf("# model written to %s\n", options.model.c_str());
    }
  }
  return model;
}

// A shape of the wire's layer beside it, for e21.
struct BesideShape
{
  BesideShape(const char* net,
              const double x_lo,
              const double x_hi,
              const double y_lo,
              const double y_hi)
      : net(net), x_lo(x_lo), x_hi(x_hi), y_lo(y_lo), y_hi(y_hi)
  {
  }

  const char* net;
  double x_lo;
  double x_hi;
  double y_lo;
  double y_hi;
};

struct BesideCase
{
  BesideCase(std::string name,
             const double width,
             std::vector<BesideShape> shapes)
      : name(std::move(name)), width(width), shapes(std::move(shapes))
  {
  }

  std::string name;
  double width;  // of the wire
  std::vector<BesideShape> shapes;
};

// The geometry without a net's boxes; the net keeps its index.
fsv::Geometry without(const fsv::Geometry& geometry, const int net)
{
  fsv::Geometry result;
  for (int net_index = 0; net_index < geometry.netCount(); net_index++) {
    result.addNet(geometry.netName(net_index));
    if (geometry.grounded(net_index)) {
      result.setGrounded(net_index);
    }
  }
  for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
       box_index++) {
    if (geometry.boxNet(box_index) != net) {
      result.addBox(geometry.boxNet(box_index), geometry.boxes()[box_index]);
    }
  }
  return result;
}

// e21's cases at one spacing: a wire along y over [0, 8] with a neighbor
// `n` of minimum width on its left, and for some a second net `m` or
// another shape of the wire's net, `wire`.
std::vector<BesideCase> besideCases(const Lab& lab, const double spacing_factor)
{
  const double min_width = lab.minWidth();
  const double spacing = spacing_factor * lab.minSpacing();
  const double length = 8;
  const double far = 2.9;
  const std::string tag = "s=" + fmt(spacing_factor) + " ";
  // The neighbor over [`y_lo`, `y_hi`], left of a wire `width` wide.
  auto left = [&](const double width, const double y_lo, const double y_hi) {
    const double x = (width / 2) + spacing;
    return BesideShape{"n", -x - min_width, -x, y_lo, y_hi};
  };
  std::vector<BesideCase> cases;
  // The neighbor's end against the wire's end at 8: running past it,
  // ending with it, and ending short of it.
  for (const double neighbor_end :
       {10.9, 8.8, 8.4, 8.2, 8.1, 8.0, 7.9, 7.8, 7.6, 7.2, 6.4, 4.0}) {
    cases.push_back({tag + "end=" + fmt(neighbor_end),
                     min_width,
                     {left(min_width, -far, neighbor_end)}});
  }
  // The neighbor wholly before the wire's start.
  for (const double distance : {0.0, 0.1, 0.2, 0.4, 0.8}) {
    cases.push_back({tag + "before=" + fmt(distance),
                     min_width,
                     {left(min_width, -far, -distance)}});
  }
  // A short neighbor at the wire's middle.
  for (const double pad_length : {0.14, 0.28, 0.56, 1.12, 2.24}) {
    cases.push_back(
        {tag + "pad=" + fmt(pad_length),
         min_width,
         {left(min_width, 4 - (pad_length / 2), 4 + (pad_length / 2))}});
  }
  // A second neighbor facing the first one's end across a gap.
  for (const double gap_factor : {1.0, 2.0, 4.0}) {
    BesideShape facing
        = left(min_width, 4 + (gap_factor * lab.minSpacing()), length + far);
    facing.net = "m";
    cases.push_back({tag + "gap=" + fmt(gap_factor),
                     min_width,
                     {left(min_width, -far, 4), facing}});
  }
  if (spacing_factor != 1.0) {
    return cases;
  }
  const BesideShape to_middle = left(min_width, -far, 4);
  const BesideShape all = left(min_width, -far, length + far);
  // The neighbor turns away from the wire at 4.
  cases.push_back(
      {tag + "bend",
       min_width,
       {
           to_middle,
           {"n", to_middle.x_lo - 2, to_middle.x_hi, 4 - min_width, 4},
       }});
  // The neighbor comes from the side and turns to run 2 um along the wire:
  // the shorter leg is the one beside the wire.
  cases.push_back(
      {tag + "turn",
       min_width,
       {
           {"n", to_middle.x_lo - 4, to_middle.x_hi, 4 - min_width, 4},
           left(min_width, 2, 4),
       }});
  // Another neighbor along the wire's other side.
  const BesideShape other{"m",
                          (min_width / 2) + spacing,
                          (min_width / 2) + spacing + min_width,
                          -far,
                          length + far};
  cases.push_back({tag + "other+all", min_width, {other, all}});
  cases.push_back({tag + "other+end", min_width, {other, to_middle}});
  // A wire three times as wide.
  cases.push_back({tag + "wide+all",
                   3 * min_width,
                   {left(3 * min_width, -far, length + far)}});
  cases.push_back(
      {tag + "wide+end", 3 * min_width, {left(3 * min_width, -far, 4)}});
  // A farther neighbor behind the one that ends.
  const BesideShape behind{"m",
                           to_middle.x_lo - spacing - min_width,
                           to_middle.x_lo - spacing,
                           -far,
                           length + far};
  cases.push_back({tag + "behind+all", min_width, {behind, all}});
  cases.push_back({tag + "behind+end", min_width, {behind, to_middle}});
  // The same with the wire's own net behind.
  BesideShape own = behind;
  own.net = "wire";
  cases.push_back({tag + "own+all", min_width, {own, all}});
  cases.push_back({tag + "own+end", min_width, {own, to_middle}});
  // The neighbor in two boxes that face each other across a gap.
  for (const double gap_factor : {1.0, 2.0}) {
    cases.push_back(
        {tag + "split=" + fmt(gap_factor),
         min_width,
         {
             to_middle,
             left(min_width, 4 + (gap_factor * lab.minSpacing()), length + far),
         }});
  }
  return cases;
}

// e21: a wire beside shapes of its layer whose ends lie along it, in each
// context, against the reference evaluator: the wire's couplings to the
// shapes' nets, the neighbor's coupling to the wire estimated from the
// neighbor (`from n`, the same value in the field solver), what the wire
// adds to the neighbor's total (`n added`, with two more solves), and
// what the shapes add to the wire's total over the wire alone. The
// neighbor's end runs past the wire's end, ends with it or short of it,
// or lies before the wire starts; a short neighbor; a second one facing
// the end across a gap, of another net or its own; a neighbor that turns
// away, or comes from the side and turns along the wire; and an end
// with another neighbor on the wire's other side, with a wider wire, and
// with a farther neighbor or the wire's own net behind it. The model is
// for --layers (default: the layer and those next to it).
void neighborEnds(Lab& lab)
{
  const Options& options = lab.options();
  std::vector<std::string> layers = options.layers;
  if (layers.empty()) {
    for (const std::string& layer :
         {lab.nearestBelow(), options.layer, lab.nearestAbove()}) {
      if (!layer.empty() && lab.conductor(layer).bottom > 0) {
        layers.push_back(layer);
      }
    }
  }
  const pex::Model model = buildModel(lab, layers);
  for (const Context& ctx : trim(contexts(lab, true), options.smoke)) {
    // The wire alone at each width, solved and estimated.
    std::map<double, std::pair<double, double>> alone;
    auto run = [&](const BesideCase& beside_case, const bool report) {
      Wire3D layout = wire3D(lab, ctx, beside_case.width, 8, 3);
      for (const BesideShape& shape : beside_case.shapes) {
        layout.builder.add(lab.layer(),
                           layout.builder.net(shape.net),
                           shape.x_lo,
                           shape.y_lo,
                           shape.x_hi,
                           shape.y_hi);
      }
      const fsv::CapRow row
          = lab.solve(layout.builder.geometry(), layout.wire, options.tol);
      const pex::NetEstimate est = pex::estimate(layout.builder.geometry(),
                                                 lab.stack(),
                                                 model,
                                                 layout.wire,
                                                 options.reference);
      if (!report) {
        alone[beside_case.width] = {row.total(), est.total()};
        return;
      }
      const std::string name = ctx.name() + " " + beside_case.name;
      const double sigma = row.sigma[layout.wire];
      for (const char* net : {"n", "m"}) {
        const pex::NetIndex index = layout.builder.net(net);
        const auto it = est.couplings.find(index);
        if (std::ranges::any_of(beside_case.shapes,
                                [&](const BesideShape& shape) {
                                  return std::string(shape.net) == net;
                                })) {
          lab.row("e21",
                  name,
                  std::string("to ") + net,
                  row.coupling(index),
                  sigma,
                  it == est.couplings.end() ? 0.0 : it->second);
        }
      }
      if (std::ranges::any_of(beside_case.shapes, [](const BesideShape& shape) {
            return std::string(shape.net) == "n";
          })) {
        const pex::NetIndex neighbor = layout.builder.net("n");
        const pex::NetEstimate back = pex::estimate(layout.builder.geometry(),
                                                    lab.stack(),
                                                    model,
                                                    neighbor,
                                                    options.reference);
        const auto it = back.couplings.find(layout.wire);
        lab.row("e21",
                name,
                "from n",
                row.coupling(neighbor),
                sigma,
                it == back.couplings.end() ? 0.0 : it->second);
        const fsv::Geometry bare
            = without(layout.builder.geometry(), layout.wire);
        const fsv::CapRow with
            = lab.solve(layout.builder.geometry(), neighbor, options.tol);
        const fsv::CapRow neighbor_alone
            = lab.solve(bare, neighbor, options.tol);
        lab.row(
            "e21",
            name,
            "n added",
            with.total() - neighbor_alone.total(),
            std::hypot(with.sigma[neighbor], neighbor_alone.sigma[neighbor]),
            back.total()
                - pex::estimate(
                      bare, lab.stack(), model, neighbor, options.reference)
                      .total());
      }
      const auto& [solved, estimated] = alone.at(beside_case.width);
      lab.row("e21",
              name,
              "added",
              row.total() - solved,
              sigma,
              est.total() - estimated);
    };
    const double min_width = lab.minWidth();
    run({"", min_width, {}}, false);
    run({"", 3 * min_width, {}}, false);
    for (const double spacing_factor :
         trim(std::vector<double>{1, 2}, options.smoke)) {
      std::vector<BesideCase> cases = besideCases(lab, spacing_factor);
      if (options.smoke) {
        cases.erase(cases.begin() + 3, cases.end());
      }
      for (const BesideCase& beside_case : cases) {
        run(beside_case, true);
      }
    }
  }
}

// e12: the far cover state. Past the context depth every cover shares one
// context, solved with the nearest of those layers in place. For each
// farther layer: a wire alone under or over a plane on it, against the far
// state's plane and against the open context, which is what a lookup
// falls back to without the far state.
void farCovers(Lab& lab)
{
  const Options& options = lab.options();
  const double width = lab.minWidth();
  pex::BuildOptions build_options;
  build_options.layers = options.layers;
  build_options.below_depth = build_options.above_depth = options.depth;
  build_options.cover_tolerance = 0;  // the ladder, which e12 measures
  if (options.smoke) {
    // Depth 1 and no far layers, so every layer past the nearest resolves
    // to it; one such layer per side keeps the run short.
    build_options.below_depth = build_options.above_depth = 1;
    build_options.far_cover_factors = {};
  }
  // A model with the contexts the builder would pick, empty tables and
  // all, so the cover map resolves every other layer the way the
  // reference evaluator will.
  pex::Model model;
  for (const pex::Layer below :
       pex::coversBelow(lab.stack(), lab.layer(), build_options)) {
    for (const pex::Layer above :
         pex::coversAbove(lab.stack(), lab.layer(), build_options)) {
      const std::string below_name
          = below.valid() ? lab.stack().name(below) : "";
      const std::string above_name
          = above.valid() ? lab.stack().name(above) : "";
      model.addLateral(
          {
              .layer = lab.stack().name(lab.layer()),
              .below = below_name,
              .above = above_name,
          },
          pex::LateralTable({width}, {lab.minSpacing()}));
    }
  }
  const pex::CoverMap map(lab.stack(), model, lab.layer());
  std::map<std::string, PerLength> solved;
  auto per_length = [&](const bool above, const std::string& cover) {
    const auto it = solved.find(cover);
    if (it != solved.end()) {
      return it->second;
    }
    const Context ctx = above ? Context{.below = "", .above = cover}
                              : Context{.below = cover, .above = ""};
    return solved[cover] = perLength(lab, ctx, width, options.tol);
  };
  for (const bool above : {false, true}) {
    int measured = 0;
    for (const std::string& name : above ? lab.above() : lab.below()) {
      if (options.smoke && measured > 0) {
        break;
      }
      const pex::Layer cover = lab.layer(name);
      if (lab.conductor(name).bottom <= 0
          || (!options.layers.empty()
              && std::ranges::find(options.layers, name)
                     == options.layers.end())) {
        continue;
      }
      const std::vector<pex::CoverMap::Part> parts = map.resolve(cover);
      if (parts.size() == 1 && parts[0].key == name) {
        continue;  // tabulated: exact
      }
      measured++;
      const PerLength truth = per_length(above, name);
      PerLength mapped{.total = 0, .below = 0, .above = 0};
      std::string how;
      for (const pex::CoverMap::Part& part : parts) {
        const PerLength tabulated = per_length(above, part.key);
        mapped.total += part.weight * tabulated.total;
        mapped.below += part.weight * tabulated.below;
        mapped.above += part.weight * tabulated.above;
        how += (how.empty() ? "" : "+") + part.key;
      }
      const PerLength open = per_length(above, "");
      std::string label = above ? "over " : "under ";
      label.append(name).append(" (").append(how).push_back(')');
      lab.row("e12", label, "total", truth.total, 0, mapped.total);
      lab.row("e12", label + " open", "total", truth.total, 0, open.total);
      lab.row("e12",
              label,
              "plane",
              above ? truth.above : truth.below,
              0,
              above ? mapped.above : mapped.below);
    }
  }
}

// e13: the covers planCovers chooses from probes, checked where the probes
// did not look. For every usable layer it left out, a wire under or over a
// plane on that layer, at widths and neighbor spacings off the probes'
// grid, against what the chosen covers it resolves to give for the same
// wire: the total and the plane coupling.
void probedCovers(Lab& lab)
{
  const Options& options = lab.options();
  pex::BuildOptions build_options;
  build_options.layers = options.layers;
  build_options.below_depth = build_options.above_depth = options.depth;
  build_options.cover_tolerance = options.cover_tol;
  build_options.tol = options.tol;
  build_options.threads = options.threads;
  build_options.extent = options.extent;
  const pex::CoverPlan plan
      = pex::planCovers(lab.stack(), lab.layer(), build_options);
  const std::string name = lab.stack().name(lab.layer());
  pex::Model model;
  for (const pex::Layer below : plan.below) {
    for (const pex::Layer above : plan.above) {
      model.addLateral(
          {
              .layer = name,
              .below = below.valid() ? lab.stack().name(below) : "",
              .above = above.valid() ? lab.stack().name(above) : "",
          },
          pex::LateralTable({lab.minWidth()}, {lab.minSpacing()}));
    }
  }
  const pex::CoverMap map(lab.stack(), model, lab.layer());
  struct Variant
  {
    double width;  // multiples of the minimum width
    double left;   // multiples of the minimum spacing; none when negative
    double right;
  };
  std::vector<Variant> variants{
      {.width = 1.5, .left = 1.25, .right = 1.25},
      {.width = 3, .left = 2, .right = 5},
      {.width = 1, .left = -1, .right = 1.5},
  };
  if (options.smoke) {
    variants.resize(1);
  }
  // A wire with a plane on `cover` on one side and the other side's
  // nearest kept cover, or none.
  auto solve = [&](const Variant& variant,
                   const bool above,
                   const pex::Layer cover,
                   const pex::Layer opposite) {
    pex::LateralPattern pattern;
    pattern.layer = lab.layer();
    pattern.width = variant.width * lab.minWidth();
    pattern.left = variant.left < 0 ? -1 : variant.left * lab.minSpacing();
    pattern.right = variant.right < 0 ? -1 : variant.right * lab.minSpacing();
    pattern.below = above ? opposite : cover;
    pattern.above = above ? cover : opposite;
    pattern.extent = options.extent;
    const pex::LateralPattern::Section section = pattern.build(lab.stack());
    const fsv::CapRow row
        = lab.solve(section.geometry, section.wire, options.tol);
    return std::make_pair(row.total(),
                          row.coupling(above ? section.above : section.below));
  };
  for (const bool above : {false, true}) {
    const std::vector<pex::Layer>& kept = above ? plan.above : plan.below;
    const std::vector<pex::Layer>& others = above ? plan.below : plan.above;
    std::string kept_names;
    for (const pex::Layer kept_layer : kept) {
      if (kept_layer.valid()) {
        kept_names
            += (kept_names.empty() ? "" : " ") + lab.stack().name(kept_layer);
      }
    }
    std::printf(
        "# e13 %s: kept %s\n", above ? "above" : "below", kept_names.c_str());
    const std::vector<pex::Layer> candidates
        = above ? pex::layersAbove(lab.stack(), lab.layer())
                : pex::layersBelow(lab.stack(), lab.layer());
    for (const pex::Layer cover : candidates) {
      const std::string cover_name = lab.stack().name(cover);
      if (std::ranges::find(kept, cover) != kept.end()
          || lab.stack().conductor(cover).bottom <= 0
          || (!options.layers.empty()
              && std::ranges::find(options.layers, cover_name)
                     == options.layers.end())) {
        continue;
      }
      const std::vector<pex::CoverMap::Part> parts = map.resolve(cover);
      for (const bool with_other : {false, true}) {
        const pex::Layer opposite
            = with_other && others.size() > 1 ? others[1] : pex::Layer();
        for (const Variant& variant : variants) {
          const auto [total, plane] = solve(variant, above, cover, opposite);
          double mapped_total = 0;
          double mapped_plane = 0;
          std::string how;
          for (const pex::CoverMap::Part& part : parts) {
            const auto [part_total, part_plane]
                = solve(variant, above, lab.stack().layer(part.key), opposite);
            mapped_total += part.weight * part_total;
            mapped_plane += part.weight * part_plane;
            how += (how.empty() ? "" : "+") + part.key;
          }
          char label[160];
          std::snprintf(label,
                        sizeof label,
                        "%s %s (%s) w=%g s=%g/%g%s",
                        above ? "over" : "under",
                        cover_name.c_str(),
                        how.c_str(),
                        variant.width,
                        variant.left,
                        variant.right,
                        with_other ? " other" : "");
          lab.row("e13", label, "total", total, 0, mapped_total);
          lab.row("e13", label, "plane", plane, 0, mapped_plane);
        }
      }
    }
  }
}

// The model for e9: every routing layer of the design that the stack has.
pex::Model netsModel(const Lab& lab, const Design& design)
{
  std::vector<std::string> layers;
  for (odb::dbTechLayer* layer : design.block->getTech()->getLayers()) {
    if (layer->getType() == odb::dbTechLayerType::ROUTING
        && lab.stack().isConductor(lab.stack().layer(layer->getName()))) {
      layers.push_back(layer->getName());
    }
  }
  return buildModel(lab, layers);
}

// model: build (or finish building) the model for --layers, or for every
// conductor off the ground plane, into --model, timing each layer.
void modelOnly(Lab& lab)
{
  const Options& options = lab.options();
  std::vector<std::string> layers = options.layers;
  if (layers.empty()) {
    for (const fsv::Stack::Conductor& conductor : lab.stack().conductors()) {
      if (conductor.bottom > 0) {
        layers.push_back(conductor.name);
      }
    }
  }
  const pex::Model model = buildModel(lab, layers);
  std::printf(
      "# model: %zu lateral, %zu end, %zu crossing, %zu diagonal "
      "tables\n",
      model.laterals().size(),
      model.ends().size(),
      model.crossings().size(),
      model.diagonals().size());
}

// The nets e9 and e14 look at: --nets, or --sample routed nets evenly
// spaced through the block.
std::vector<odb::dbNet*> targetNets(const Options& options, odb::dbBlock* block)
{
  std::vector<odb::dbNet*> targets;
  if (!options.nets.empty()) {
    for (const std::string& name : options.nets) {
      odb::dbNet* net = block->findNet(name.c_str());
      if (net == nullptr) {
        throw std::invalid_argument("net " + name + " is not in the design");
      }
      targets.push_back(net);
    }
    return targets;
  }
  std::vector<odb::dbNet*> routed;
  for (odb::dbNet* net : block->getNets()) {
    if (!net->isSpecial() && net->getWire() != nullptr) {
      routed.push_back(net);
    }
  }
  const int want = options.smoke ? 1 : options.sample;
  const int step = std::max<int>(1, routed.size() / std::max(1, want));
  for (size_t i = 0; i < routed.size() && std::cmp_less(targets.size(), want);
       i += step) {
    targets.push_back(routed[i]);
  }
  return targets;
}

fsv::NetWindow netWindow(const Lab& lab, odb::dbBlock* block, odb::dbNet* net)
{
  const Options& options = lab.options();
  const fsv::LayerExtent extent = [&](const std::string_view layer) {
    const fsv::Stack::ZExtent z_extent
        = pex::layerExtent(lab.stack(), lab.layer(std::string(layer)));
    return std::make_pair(z_extent.bottom, z_extent.top);
  };
  return fsv::readNetWindow(block,
                            {net},
                            extent,
                            {
                                .halo = options.halo,
                                .margin = options.margin,
                                .pins_as_context = true,
                            });
}

// The pex::Source names, in order.
constexpr std::array<const char*, static_cast<size_t>(pex::Source::kCount)>
    kSourceNames{
        "lateral",
        "cover",
        "rest",
        "diagonal",
        "end_lateral",
        "end_facing",
        "end_cover",
        "end_rest",
};

// An estimate's coupling to a net by source, as a comment.
void printSourcesOf(const pex::NetEstimate& est, const pex::NetIndex net)
{
  const auto parts = est.sources.find(net);
  if (parts == est.sources.end()) {
    return;
  }
  std::string line = "#     by source:";
  for (size_t k = 0; k < parts->second.size(); k++) {
    if (parts->second[k] != 0) {
      line += " " + std::string(kSourceNames[k]) + " " + fmt(parts->second[k]);
    }
  }
  std::printf("%s\n", line.c_str());
}

// A net of a geometry solved and estimated: rows for the total, the ground
// (the plane and the grounded obstructions), the sum of the couplings to
// other nets, and, when `couplings`, every coupling above 1% of the total.
void compareNet(Lab& lab,
                const std::string& experiment,
                const std::string& name,
                const fsv::Geometry& geometry,
                const pex::NetIndex target,
                const pex::Model& model,
                const bool couplings)
{
  const Options& options = lab.options();
  // The target's instance pins, context at its potential.
  pex::NetIndex pins = pex::kNullNetIndex;
  for (pex::NetIndex net = 0; net < geometry.netCount(); net++) {
    if (geometry.netName(net) == fsv::pinsNetName(geometry.netName(target))) {
      pins = net;
    }
  }
  const pex::NetEstimate est = pex::estimate(geometry,
                                             lab.stack(),
                                             model,
                                             target,
                                             options.reference,
                                             pex::kEstimateDbu,
                                             pins);
  // The estimate's coupling to a net by source, as a comment.
  auto printSources
      = [&](const pex::NetIndex net) { printSourcesOf(est, net); };
  // The net's ground and its couplings to signal nets, summed by source.
  {
    std::array<double, static_cast<size_t>(pex::Source::kCount)> coupled{};
    std::array<double, static_cast<size_t>(pex::Source::kCount)> grounded{};
    for (const auto& [net, parts] : est.sources) {
      for (size_t k = 0; k < parts.size(); k++) {
        (geometry.grounded(net) ? grounded : coupled)[k] += parts[k];
      }
    }
    std::string line = "#     sums: ground piece " + fmt(est.ground_sources[0])
                       + " diagonal " + fmt(est.ground_sources[1]) + " end "
                       + fmt(est.ground_sources[2]);
    for (size_t k = 0; k < coupled.size(); k++) {
      line += " g_" + std::string(kSourceNames[k]) + " " + fmt(grounded[k]);
    }
    for (size_t k = 0; k < coupled.size(); k++) {
      line += " c_" + std::string(kSourceNames[k]) + " " + fmt(coupled[k]);
    }
    std::printf("%s %s\n", line.c_str(), name.c_str());
  }
  if (!options.truth.empty()) {
    // The truth from an earlier run: (case, quantity) -> (truth, sigma).
    static const std::map<std::pair<std::string, std::string>,
                          std::pair<double, double>>
        earlier = [&] {
          std::map<std::pair<std::string, std::string>,
                   std::pair<double, double>>
              rows;
          std::ifstream in(options.truth);
          if (!in) {
            throw std::invalid_argument("cannot read " + options.truth);
          }
          std::string line;
          std::getline(in, line);
          while (std::getline(in, line)) {
            std::vector<std::string> fields;
            std::stringstream line_stream(line);
            std::string cell;
            while (std::getline(line_stream, cell, ',')) {
              fields.push_back(cell);
            }
            if (fields.size() >= 7) {
              rows[{fields[3], fields[4]}]
                  = {std::stod(fields[5]), std::stod(fields[6])};
            }
          }
          return rows;
        }();
    double grounded = est.ground;
    double est_coupled = 0;
    for (const auto& [net, estimated] : est.couplings) {
      (geometry.grounded(net) ? grounded : est_coupled) += estimated;
    }
    const std::pair<std::string, double> quantities[] = {
        {"total", est.total()},
        {"ground", grounded},
        {"coupled", est_coupled},
    };
    for (const auto& [quantity, value] : quantities) {
      const auto it = earlier.find({name, quantity});
      if (it == earlier.end()) {
        std::string msg = name;
        msg.append(" ")
            .append(quantity)
            .append(" is not in ")
            .append(options.truth);
        throw std::invalid_argument(msg);
      }
      lab.row(experiment,
              name,
              quantity,
              it->second.first,
              it->second.second,
              value);
    }
    for (pex::NetIndex net = 0; couplings && net < geometry.netCount(); net++) {
      const auto it = earlier.find({name, "c:" + geometry.netName(net)});
      if (net == target || net == pins || geometry.grounded(net)
          || it == earlier.end()) {
        continue;
      }
      const auto found = est.couplings.find(net);
      lab.row(experiment,
              name,
              "c:" + geometry.netName(net),
              it->second.first,
              it->second.second,
              found == est.couplings.end() ? 0 : found->second);
      printSources(net);
    }
    std::printf(
        "#   %s: %d wires, %d pieces, %d ends (%d via), %d vias; %d corners, "
        "%d bends, %d tees, %d crosses\n",
        name.c_str(),
        est.wires,
        est.pieces,
        est.ends,
        est.via_ends,
        est.vias,
        est.corners,
        est.bends,
        est.tees,
        est.crosses);
    return;
  }
  const fsv::CapRow row = lab.solve(geometry, target, options.tol);
  // What couples to the pins is not the routing's.
  const double total
      = row.total() - (pins == pex::kNullNetIndex ? 0 : row.coupling(pins));
  lab.row(experiment, name, "total", total, row.sigma[target], est.total());
  double grounded = est.ground;
  double est_coupled = 0;
  double coupled = 0;
  for (pex::NetIndex net = 0; net < geometry.netCount(); net++) {
    if (net == target || net == pins) {
      continue;
    }
    const auto it = est.couplings.find(net);
    const double estimated = it == est.couplings.end() ? 0 : it->second;
    if (geometry.grounded(net)) {
      grounded += estimated;
      continue;
    }
    coupled += row.coupling(net);
    est_coupled += estimated;
    if (couplings && row.coupling(net) > 0.01 * total) {
      lab.row(experiment,
              name,
              "c:" + geometry.netName(net),
              row.coupling(net),
              row.sigma[net],
              estimated);
      printSources(net);
    }
  }
  lab.row(experiment, name, "ground", -row.ground, row.ground_sigma, grounded);
  lab.row(experiment, name, "coupled", coupled, row.sigma[target], est_coupled);
  std::printf(
      "#   %s: %d wires, %d pieces, %d ends (%d via), %d vias; %d corners, %d "
      "bends, %d tees, %d crosses; leakage %.3g\n",
      name.c_str(),
      est.wires,
      est.pieces,
      est.ends,
      est.via_ends,
      est.vias,
      est.corners,
      est.bends,
      est.tees,
      est.crosses,
      row.window_leakage);
}

// e9: nets of a routed design, each solved within a halo, against the
// model applied to the same boxes.
void nets(Lab& lab)
{
  const Options& options = lab.options();
  utl::Logger logger;
  const Design design = readDesign(options, logger);
  const pex::Model model = netsModel(lab, design);
  // Below --drop_below, nothing is kept, of any net: the cells' pins and
  // the contacts to them.
  const double floor
      = options.drop_below.empty()
            ? -std::numeric_limits<double>::infinity()
            : pex::layerExtent(lab.stack(), lab.layer(options.drop_below))
                  .bottom;
  for (odb::dbNet* net : targetNets(options, design.block)) {
    const fsv::NetWindow window = netWindow(lab, design.block, net);
    fsv::Geometry geometry;
    pex::NetIndex target = window.targets.front();
    {
      const fsv::Geometry& all = window.geometry;
      std::vector<int> index(all.netCount(), -1);
      for (int box_index = 0; std::cmp_less(box_index, all.boxes().size());
           box_index++) {
        const int box_net = all.boxNet(box_index);
        if (all.boxes()[box_index].lo[2] < floor - 1e-9) {
          continue;
        }
        if (index[box_net] < 0) {
          index[box_net] = geometry.addNet(all.netName(box_net));
          if (all.grounded(box_net)) {
            geometry.setGrounded(index[box_net]);
          }
        }
        geometry.addBox(index[box_net], all.boxes()[box_index]);
      }
      if (all.window()) {
        geometry.setWindow(*all.window());
      }
      if (index[target] < 0) {
        continue;  // nothing of the net is left
      }
      target = index[target];
    }
    if (options.dump) {
      for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
           box_index++) {
        const fsv::Box& box = geometry.boxes()[box_index];
        std::printf("#   box %-24s z %.3f-%.3f  x %.3f-%.3f  y %.3f-%.3f\n",
                    geometry.netName(geometry.boxNet(box_index)).c_str(),
                    box.lo[2],
                    box.hi[2],
                    box.lo[0],
                    box.hi[0],
                    box.lo[1],
                    box.hi[1]);
      }
    }
    compareNet(lab, "e9", net->getName(), geometry, target, model, true);
  }
}

// The conductors ascending by bottom.
std::vector<pex::Layer> conductorsByHeight(const Lab& lab)
{
  std::vector<pex::Layer> layers = lab.stack().conductorLayers();
  std::ranges::stable_sort(layers,

                           [&](const pex::Layer a, const pex::Layer b) {
                             return pex::layerExtent(lab.stack(), a).bottom
                                    < pex::layerExtent(lab.stack(), b).bottom;
                           });
  return layers;
}

// The conductor a box lies on, by its z extent, as an index into
// conductorsByHeight; -1 for a via.
int conductorIndex(const Lab& lab, const fsv::Box& box)
{
  const std::vector<pex::Layer> layers = conductorsByHeight(lab);
  for (int i = 0; std::cmp_less(i, layers.size()); i++) {
    const fsv::Stack::ZExtent extent = pex::layerExtent(lab.stack(), layers[i]);
    if (std::abs(extent.bottom - box.lo[2]) < 1e-6
        && std::abs(extent.top - box.hi[2]) < 1e-6) {
      return i;
    }
  }
  return -1;
}

// e14: where e9's error comes from. Each net is compared in nested windows:
// the net alone, with the other shapes on its own layers, with the layers
// next to those as well, and with everything (e9's window). The step whose
// error jumps holds the interaction the model gets wrong.
void attribution(Lab& lab)
{
  const Options& options = lab.options();
  utl::Logger logger;
  const Design design = readDesign(options, logger);
  const pex::Model model = netsModel(lab, design);
  for (odb::dbNet* net : targetNets(options, design.block)) {
    const fsv::NetWindow window = netWindow(lab, design.block, net);
    const fsv::Geometry& geometry = window.geometry;
    const pex::NetIndex target = window.targets.front();
    std::vector<int> layer(geometry.boxes().size());
    std::set<int> own;
    for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
         box_index++) {
      layer[box_index] = conductorIndex(lab, geometry.boxes()[box_index]);
      if (geometry.boxNet(box_index) == target && layer[box_index] >= 0) {
        own.insert(layer[box_index]);
      }
    }
    // The shapes of other nets within `reach` layers of the net's own.
    auto filtered = [&](const int reach) {
      fsv::Geometry result;
      std::vector<int> index(geometry.netCount(), -1);
      auto netOf = [&](const int original_net) {
        if (index[original_net] < 0) {
          index[original_net] = result.addNet(geometry.netName(original_net));
          if (geometry.grounded(original_net)) {
            result.setGrounded(index[original_net]);
          }
        }
        return index[original_net];
      };
      netOf(target);
      for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
           box_index++) {
        const int box_net = geometry.boxNet(box_index);
        bool keep = box_net == target;
        if (!keep && layer[box_index] >= 0 && reach >= 0) {
          for (const int own_layer : own) {
            keep = keep || std::abs(layer[box_index] - own_layer) <= reach;
          }
        }
        if (keep) {
          result.addBox(netOf(box_net), geometry.boxes()[box_index]);
        }
      }
      if (geometry.window()) {
        result.setWindow(*geometry.window());
      }
      return result;
    };
    const std::string name = net->getName();
    compareNet(lab, "e14", name + "/alone", filtered(-1), 0, model, false);
    compareNet(lab, "e14", name + "/layer", filtered(0), 0, model, false);
    compareNet(lab, "e14", name + "/next", filtered(1), 0, model, false);
    compareNet(lab, "e14", name + "/all", geometry, target, model, false);
  }
}

// e18: how the model sees the power grid. Each net is compared in its e9
// window, with the power and ground nets alone, and with those nets' boxes
// merged where they overlap or abut along a side (a rail drawn as one box
// with every cell's pin over it becomes one box). The solver sees the same
// conductors either way, so a change between the last two is the model
// reading fragments as separate wires.
void powerGrid(Lab& lab)
{
  const Options& options = lab.options();
  utl::Logger logger;
  const Design design = readDesign(options, logger);
  const pex::Model model = netsModel(lab, design);
  for (odb::dbNet* net : targetNets(options, design.block)) {
    const fsv::NetWindow window = netWindow(lab, design.block, net);
    const fsv::Geometry& geometry = window.geometry;
    const pex::NetIndex target = window.targets.front();
    std::vector<bool> supply(geometry.netCount(), false);
    for (int net_index = 0; net_index < geometry.netCount(); net_index++) {
      odb::dbNet* found
          = design.block->findNet(geometry.netName(net_index).c_str());
      supply[net_index] = found != nullptr && found->getSigType().isSupply();
    }
    auto build = [&](const bool merge) {
      fsv::Geometry result;
      std::vector<int> index(geometry.netCount(), -1);
      auto netOf = [&](const int original_net) {
        if (index[original_net] < 0) {
          index[original_net] = result.addNet(geometry.netName(original_net));
          if (geometry.grounded(original_net)) {
            result.setGrounded(index[original_net]);
          }
        }
        return index[original_net];
      };
      netOf(target);
      std::map<int, std::vector<fsv::Box>> boxes;
      for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
           box_index++) {
        const int box_net = geometry.boxNet(box_index);
        if (box_net == target || supply[box_net]) {
          boxes[box_net].push_back(geometry.boxes()[box_index]);
        }
      }
      for (auto& [list_net, list] : boxes) {
        if (merge && list_net != target) {
          // Join pairs on the same z that share a side's extent and
          // overlap or touch along the other axis, or where one holds the
          // other, until none is left.
          for (bool joined = true; joined;) {
            joined = false;
            for (size_t i = 0; i < list.size() && !joined; i++) {
              for (size_t j = i + 1; j < list.size() && !joined; j++) {
                fsv::Box& kept_box = list[i];
                const fsv::Box& joining_box = list[j];
                if (kept_box.lo[2] != joining_box.lo[2]
                    || kept_box.hi[2] != joining_box.hi[2]) {
                  continue;
                }
                bool inside = true;
                bool holds = true;
                for (int k = 0; k < 2; k++) {
                  inside = inside && joining_box.lo[k] >= kept_box.lo[k]
                           && joining_box.hi[k] <= kept_box.hi[k];
                  holds = holds && kept_box.lo[k] >= joining_box.lo[k]
                          && kept_box.hi[k] <= joining_box.hi[k];
                }
                bool along = false;
                for (int k = 0; k < 2 && !along; k++) {
                  const int other_axis = 1 - k;
                  along
                      = kept_box.lo[other_axis] == joining_box.lo[other_axis]
                        && kept_box.hi[other_axis] == joining_box.hi[other_axis]
                        && joining_box.lo[k] <= kept_box.hi[k]
                        && joining_box.hi[k] >= kept_box.lo[k];
                }
                if (inside || holds || along) {
                  for (int k = 0; k < 2; k++) {
                    kept_box.lo[k]
                        = std::min(kept_box.lo[k], joining_box.lo[k]);
                    kept_box.hi[k]
                        = std::max(kept_box.hi[k], joining_box.hi[k]);
                  }
                  list.erase(list.begin() + j);
                  joined = true;
                }
              }
            }
          }
        }
        for (const fsv::Box& box : list) {
          result.addBox(netOf(list_net), box);
        }
      }
      if (geometry.window()) {
        result.setWindow(*geometry.window());
      }
      return result;
    };
    // The power and ground nets with the signal nets' boxes on the
    // conductors `keep` accepts (vias of signal nets left out).
    std::vector<int> layer(geometry.boxes().size());
    std::set<int> own;
    std::set<int> present;
    for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
         box_index++) {
      layer[box_index] = conductorIndex(lab, geometry.boxes()[box_index]);
      if (layer[box_index] >= 0) {
        present.insert(layer[box_index]);
        if (geometry.boxNet(box_index) == target) {
          own.insert(layer[box_index]);
        }
      }
    }
    auto withSignals = [&](const std::function<bool(int)>& keep) {
      fsv::Geometry result;
      std::vector<int> index(geometry.netCount(), -1);
      auto netOf = [&](const int original_net) {
        if (index[original_net] < 0) {
          index[original_net] = result.addNet(geometry.netName(original_net));
          if (geometry.grounded(original_net)) {
            result.setGrounded(index[original_net]);
          }
        }
        return index[original_net];
      };
      netOf(target);
      for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
           box_index++) {
        const int box_net = geometry.boxNet(box_index);
        if (box_net == target || supply[box_net] || geometry.grounded(box_net)
            || (layer[box_index] >= 0 && keep(layer[box_index]))) {
          result.addBox(netOf(box_net), geometry.boxes()[box_index]);
        }
      }
      if (geometry.window()) {
        result.setWindow(*geometry.window());
      }
      return result;
    };
    auto near = [&](const int layer_index, const int reach) {
      for (const int own_layer : own) {
        if (std::abs(layer_index - own_layer) <= reach) {
          return true;
        }
      }
      return false;
    };
    const std::string name = net->getName();
    compareNet(lab, "e18", name + "/all", geometry, target, model, true);
    compareNet(lab, "e18", name + "/power", build(false), 0, model, true);
    compareNet(lab, "e18", name + "/merged", build(true), 0, model, true);
    // The signal wires added back a group at a time: on the net's own
    // conductors, on those and the next ones, and one conductor alone.
    compareNet(lab,
               "e18",
               name + "/own",
               withSignals(
                   [&](const int layer_index) { return near(layer_index, 0); }),
               0,
               model,
               true);
    compareNet(lab,
               "e18",
               name + "/next",
               withSignals(
                   [&](const int layer_index) { return near(layer_index, 1); }),
               0,
               model,
               true);
    const std::vector<pex::Layer> conductors = conductorsByHeight(lab);
    for (const int layer_index : present) {
      compareNet(lab,
                 "e18",
                 name + "/only_" + lab.stack().name(conductors[layer_index]),
                 withSignals([layer_index](const int candidate) {
                   return candidate == layer_index;
                 }),
                 0,
                 model,
                 true);
    }
    // Each power and ground net split into one net per conductor (its vias
    // as one more), so the solver reports the coupling to the rails and to
    // each strap layer apart: in the full window and with power alone.
    auto split = [&](const bool signals) {
      fsv::Geometry result;
      std::map<std::pair<int, int>, int> index;
      auto netOf = [&](const int original_net, const int layer_index) {
        const std::pair<int, int> key{original_net,
                                      supply[original_net] ? layer_index : -2};
        const auto it = index.find(key);
        if (it != index.end()) {
          return it->second;
        }
        std::string label = geometry.netName(original_net);
        if (supply[original_net]) {
          label += layer_index >= 0
                       ? "@" + lab.stack().name(conductors[layer_index])
                       : "@via";
        }
        const int added_net = result.addNet(label);
        if (geometry.grounded(original_net)) {
          result.setGrounded(added_net);
        }
        index[key] = added_net;
        return added_net;
      };
      netOf(target, -2);
      for (int box_index = 0; std::cmp_less(box_index, geometry.boxes().size());
           box_index++) {
        const int box_net = geometry.boxNet(box_index);
        if (signals || box_net == target || supply[box_net]
            || geometry.grounded(box_net)) {
          result.addBox(netOf(box_net, layer[box_index]),
                        geometry.boxes()[box_index]);
        }
      }
      if (geometry.window()) {
        result.setWindow(*geometry.window());
      }
      return result;
    };
    compareNet(lab, "e18", name + "/split", split(true), 0, model, true);
    compareNet(lab, "e18", name + "/power_split", split(false), 0, model, true);
  }
}

// e19: how far a neighbor's coupling reaches on the layer, by the distance
// to the nearest plane (the substrate, or the nearest cover below or above
// in the context). The wire at minimum width with neighbors on both sides at
// spacings in multiples of that distance, against the wire alone, which is
// what a lookup past the lateral table's last spacing gives: the error of
// the total and of the ground.
void lateralReach(Lab& lab)
{
  const Options& options = lab.options();
  const fsv::Stack& stack = lab.stack();
  const fsv::Stack::ZExtent z_extent = pex::layerExtent(stack, lab.layer());
  auto usable = [&](const std::string& name) {
    return !name.empty() && lab.conductor(name).bottom > 0 ? name
                                                           : std::string();
  };
  const std::string lower = usable(lab.nearestBelow());
  const std::string upper = usable(lab.nearestAbove());
  const double width = lab.minWidth();
  const std::vector<double> factors
      = options.smoke ? std::vector<double>{1}
                      : std::vector<double>{0.25, 0.5, 1, 1.5, 2, 3, 4, 6, 8};
  std::vector<Context> ctxs{{.below = "", .above = ""}};
  if (!lower.empty()) {
    ctxs.push_back({.below = lower, .above = ""});
  }
  if (!upper.empty()) {
    ctxs.push_back({.below = "", .above = upper});
  }
  if (!lower.empty() && !upper.empty()) {
    ctxs.push_back({.below = lower, .above = upper});
  }
  for (const Context& ctx : trim(ctxs, options.smoke)) {
    double plane_distance = z_extent.bottom;
    if (!ctx.below.empty()) {
      plane_distance
          = z_extent.bottom - pex::layerExtent(stack, lab.layer(ctx.below)).top;
    }
    if (!ctx.above.empty()) {
      plane_distance = std::min(
          plane_distance,
          pex::layerExtent(stack, lab.layer(ctx.above)).bottom - z_extent.top);
    }
    auto solve = [&](const double spacing) {
      pex::LateralPattern pattern;
      pattern.layer = lab.layer();
      pattern.width = width;
      pattern.left = spacing;
      pattern.right = spacing;
      pattern.below = lab.layer(ctx.below);
      pattern.above = lab.layer(ctx.above);
      pattern.extent = options.extent;
      const pex::LateralPattern::Section sec = pattern.build(stack);
      const fsv::CapRow row = lab.solve(sec.geometry, sec.wire, options.tol);
      double coupled = 0;
      for (const pex::NetIndex neighbor : {sec.left, sec.right}) {
        if (neighbor != pex::kNullNetIndex) {
          coupled += row.coupling(neighbor);
        }
      }
      return std::tuple{row.total(), coupled, row.sigma[sec.wire]};
    };
    const double alone = std::get<0>(solve(-1));
    std::printf("# e19 %s: nearest plane %s µm, 10 smin = %s h\n",
                ctx.name().c_str(),
                fmt(plane_distance).c_str(),
                fmt(10 * lab.minSpacing() / plane_distance).c_str());
    std::vector<std::pair<std::string, double>> spacings;
    for (const double factor : factors) {
      if (factor * plane_distance >= lab.minSpacing()) {
        spacings.emplace_back(fmt(factor) + "h", factor * plane_distance);
      }
    }
    spacings.emplace_back("10smin", 10 * lab.minSpacing());
    for (const auto& [tag, spacing] : spacings) {
      const auto [total, coupled, sigma] = solve(spacing);
      const std::string name
          = ctx.name() + " s=" + tag + "=" + fmt(spacing / plane_distance)
            + "h=" + fmt(spacing / lab.minSpacing()) + "smin";
      lab.row("e19", name, "total", total, sigma, alone);
      lab.row("e19", name, "ground", total - coupled, sigma, alone);
    }
  }
}

// e20 end length: what a wire's two ends add over its per-length value, at
// lengths from well under to well over the distance to the nearest plane,
// in each context: alone, between neighbors at minimum spacing that run
// past the ends, between neighbors that end where the wire does, and with
// one neighbor running past. The builder measures the excess at one
// length; this shows how far from settled it is there. The slope of the
// two longest checks the 2D per-length value the excess is taken against.
void endLength(Lab& lab)
{
  const Options& options = lab.options();
  const fsv::Stack& stack = lab.stack();
  const double width = lab.minWidth();
  const double spacing = lab.minSpacing();
  const std::vector<double> lengths
      = options.smoke ? std::vector<double>{1, 4}
                      : std::vector<double>{0.5, 1, 2, 3, 5, 10, 20, 40};
  enum class Neighbors : std::uint8_t
  {
    kNone,
    kPast,
    kFlush,
    kOneSide,
  };
  const std::vector<std::pair<Neighbors, std::string>> kinds{
      {Neighbors::kNone, "alone"},
      {Neighbors::kPast, "past"},
      {Neighbors::kFlush, "flush"},
      {Neighbors::kOneSide, "one side"},
  };
  for (const Context& ctx : trim(contexts(lab, true), options.smoke)) {
    for (const auto& [kind, kind_name] : trim(kinds, options.smoke)) {
      const bool left = kind != Neighbors::kNone;
      const bool right = kind == Neighbors::kPast || kind == Neighbors::kFlush;
      pex::LateralPattern section;
      section.layer = lab.layer();
      section.width = width;
      section.left = left ? spacing : -1;
      section.right = right ? spacing : -1;
      section.below = lab.layer(ctx.below);
      section.above = lab.layer(ctx.above);
      section.extent = options.extent;
      const pex::LateralPattern::Section sec = section.build(stack);
      const double per_length
          = lab.solve(sec.geometry, sec.wire, options.tol / 3).total();
      std::vector<double> totals;
      for (const double length : lengths) {
        pex::EndPattern pattern;
        pattern.layer = lab.layer();
        pattern.width = width;
        pattern.length = length;
        pattern.below = lab.layer(ctx.below);
        pattern.above = lab.layer(ctx.above);
        pattern.extent = options.extent;
        pattern.margin = options.extent;
        const bool past
            = kind == Neighbors::kPast || kind == Neighbors::kOneSide;
        pattern.left_spacing = past ? spacing : -1;
        pattern.right_spacing = kind == Neighbors::kPast ? spacing : -1;
        pex::EndPattern::Wire wire = pattern.build(stack);
        pex::PatternBuilder builder(stack, std::move(wire.geometry));
        if (kind == Neighbors::kFlush) {
          const double x = width / 2 + spacing;
          builder.add(
              lab.layer(), builder.net("left"), -x - width, 0, -x, length);
          builder.add(
              lab.layer(), builder.net("right"), x, 0, x + width, length);
        }
        const fsv::CapRow row
            = lab.solve(builder.geometry(), wire.wire, options.tol);
        totals.push_back(row.total());
        lab.row("e20",
                ctx.name() + " " + kind_name + " L=" + fmt(length),
                "end_excess",
                (row.total() - per_length * length) / 2,
                row.sigma[wire.wire] / 2);
      }
      if (totals.size() >= 2) {
        const size_t count = totals.size();
        lab.row("e20",
                ctx.name() + " " + kind_name,
                "slope",
                (totals[count - 1] - totals[count - 2])
                    / (lengths[count - 1] - lengths[count - 2]),
                0,
                per_length);
      }
    }
  }
}

// The via between two conductors, or "" when the stack has none.
std::string viaBetween(const Lab& lab,
                       const std::string& lower,
                       const std::string& upper)
{
  for (const fsv::Stack::Via& via : lab.stack().vias()) {
    if (via.lower == lab.layer(lower) && via.upper == lab.layer(upper)) {
      return via.name;
    }
  }
  return "";
}

// e16: a line end with a neighbor on one side against one on both sides.
// The end table holds neighbors on both sides; one side alone is read as the
// mean of the ends at the spacing and with none. Each end is the excess of a
// 3D wire over the 2D section with the same neighbors, from wires of two
// lengths: the total, the coupling to the neighbors and to the planes.
void oneSided(Lab& lab)
{
  const Options& options = lab.options();
  std::vector<std::string> layers = options.layers;
  if (layers.empty()) {
    for (const std::string& layer :
         {lab.nearestBelow(), options.layer, lab.nearestAbove()}) {
      if (!layer.empty() && lab.conductor(layer).bottom > 0) {
        layers.push_back(layer);
      }
    }
  }
  const pex::Model model = buildModel(lab, layers);
  const std::string far = lab.above().size() > 1 ? lab.above()[1] : "";
  std::vector<Context> ctxs{
      {.below = "", .above = ""},
      {.below = "", .above = far},
  };
  if (!lab.nearestBelow().empty() && !lab.nearestAbove().empty()) {
    ctxs.push_back({.below = lab.nearestBelow(), .above = lab.nearestAbove()});
  }
  const double width = lab.minWidth();
  const double length = 4;
  for (const Context& ctx : trim(ctxs, options.smoke)) {
    const pex::LateralKey key{
        .layer = options.layer,
        .below = ctx.below,
        .above = ctx.above,
    };
    for (const double spacing_factor :
         trim(std::vector<double>{1, 2, 4}, options.smoke)) {
      const double spacing = spacing_factor * lab.minSpacing();
      for (const bool both : {true, false}) {
        pex::LateralPattern pattern;
        pattern.layer = lab.layer();
        pattern.width = width;
        pattern.left = spacing;
        pattern.right = both ? spacing : -1;
        pattern.below = lab.layer(ctx.below);
        pattern.above = lab.layer(ctx.above);
        pattern.extent = options.extent;
        const pex::LateralPattern::Section sec = pattern.build(lab.stack());
        const fsv::CapRow section_row
            = lab.solve(sec.geometry, sec.wire, options.tol / 3);
        auto section_coupling = [&](const pex::NetIndex net) {
          return net == pex::kNullNetIndex ? 0.0 : section_row.coupling(net);
        };
        const double unit_lateral
            = section_coupling(sec.left) + section_coupling(sec.right);
        const double unit_planes
            = section_coupling(sec.below) + section_coupling(sec.above);
        Wire3D layout = wire3D(lab, ctx, width, length, options.extent);
        const pex::NetIndex neighbor_net = layout.builder.net("neighbors");
        const double x = (width / 2) + spacing;
        const double neighbor_width = lab.minWidth();
        layout.builder.add(lab.layer(),
                           neighbor_net,
                           -x - neighbor_width,
                           -options.extent,
                           -x,
                           length + options.extent);
        if (both) {
          layout.builder.add(lab.layer(),
                             neighbor_net,
                             x,
                             -options.extent,
                             x + neighbor_width,
                             length + options.extent);
        }
        const fsv::CapRow wire_row
            = lab.solve(layout.builder.geometry(), layout.wire, options.tol);
        auto wire_coupling = [&](const pex::NetIndex net) {
          return net == pex::kNullNetIndex ? 0.0 : wire_row.coupling(net);
        };
        const pex::EndCap end_cap
            = model.end(key, width, spacing, both ? spacing : -1, -1);
        const std::string name = ctx.name() + " s=" + fmt(spacing_factor)
                                 + "smin " + (both ? "both" : "one");
        lab.row("e16",
                name,
                "end_total",
                (wire_row.total() - (section_row.total() * length)) / 2,
                wire_row.sigma[layout.wire] / 2,
                end_cap.total);
        lab.row("e16",
                name,
                "end_lateral",
                (wire_coupling(neighbor_net) - (unit_lateral * length)) / 2,
                wire_row.sigma[layout.wire] / 2,
                end_cap.left + end_cap.right);
        lab.row("e16",
                name,
                "end_planes",
                (wire_coupling(layout.below) + wire_coupling(layout.above)
                 - (unit_planes * length))
                    / 2,
                wire_row.sigma[layout.wire] / 2,
                end_cap.below + end_cap.above);
      }
    }
  }
}

// e15: the pieces of a routed net that are not straight wires, each solved and
// estimated by the reference evaluator: a bend with the boxes overlapping at
// the corner and flush, a T, a cross of two wires of the net, a change to the
// layer above and below through a via, a landing pad between vias from the
// layer below to the layer above, a wire of another net crossing from below and
// from above, the net's own wire crossing and that wire as the target with the
// first as another net, short boxes 1-8 widths long, and a line end facing
// another net's wire. Each coupling is compared too. The wire runs along x on
// --layer; branches go to +y. Open: nothing else. Dense: a neighbor at minimum
// spacing on the -y side and a plane two layers up. Tight, for the cases whose
// net stays on the wire's track: neighbors at minimum spacing on both sides and
// the plane; the cross, open only. The model is for --layers (default: the
// layer and those next to it).
void junctions(Lab& lab)
{
  const Options& options = lab.options();
  const std::string wire_layer = options.layer;
  const std::string lower = lab.nearestBelow();
  const std::string upper = lab.nearestAbove();
  std::vector<std::string> layers = options.layers;
  if (layers.empty()) {
    for (const std::string& layer : {lower, wire_layer, upper}) {
      if (!layer.empty() && lab.conductor(layer).bottom > 0) {
        layers.push_back(layer);
      }
    }
  }
  const pex::Model model = buildModel(lab, layers);
  const std::string far = lab.above().size() > 1 ? lab.above()[1] : "";
  const std::string cut_up
      = upper.empty() ? "" : viaBetween(lab, wire_layer, upper);
  const std::string cut_down
      = lower.empty() ? "" : viaBetween(lab, lower, wire_layer);
  const double width = lab.minWidth();
  const double spacing = lab.minSpacing();
  const double length = 2;
  auto side = [&](const std::string& other) {
    return std::min(width, lab.conductor(other).min_width);
  };
  struct Case
  {
    std::string name;
    std::function<void(pex::PatternBuilder&, pex::NetIndex)> add;
    bool straight = false;  // nothing of the wire's net off its track
    bool below = false;     // the net reaches -y, where dense has a neighbor
  };
  std::vector<Case> cases;
  auto straight = [&](pex::PatternBuilder& builder, const pex::NetIndex net) {
    builder.add(lab.layer(wire_layer), net, 0, 0, length, width);
  };
  cases.push_back({.name = "straight", .add = straight, .straight = true});
  cases.push_back({
      .name = "bend",
      .add =
          [&](pex::PatternBuilder& builder, const pex::NetIndex net) {
            straight(builder, net);
            builder.add(
                lab.layer(wire_layer), net, length - width, 0, length, length);
          },
  });
  cases.push_back({
      .name = "bend_flush",
      .add =
          [&](pex::PatternBuilder& builder, const pex::NetIndex net) {
            straight(builder, net);
            builder.add(lab.layer(wire_layer),
                        net,
                        length - width,
                        width,
                        length,
                        length);
          },
  });
  cases.push_back({
      .name = "tee",
      .add =
          [&](pex::PatternBuilder& builder, const pex::NetIndex net) {
            straight(builder, net);
            builder.add(lab.layer(wire_layer),
                        net,
                        (length - width) / 2,
                        0,
                        (length + width) / 2,
                        length);
          },
  });
  cases.push_back({
      .name = "cross",
      .add =
          [&](pex::PatternBuilder& builder, const pex::NetIndex net) {
            straight(builder, net);
            builder.add(lab.layer(wire_layer),
                        net,
                        (length - width) / 2,
                        (width - length) / 2,
                        (length + width) / 2,
                        (width + length) / 2);
          },
      .straight = false,
      .below = true,
  });
  if (!cut_up.empty()) {
    cases.push_back({
        .name = "via_up",
        .add =
            [&](pex::PatternBuilder& builder, const pex::NetIndex net) {
              straight(builder, net);
              const double cut_side = side(upper);
              const double upper_width = lab.conductor(upper).min_width;
              const double y = (width - cut_side) / 2;
              builder.add(lab.layer(cut_up),
                          net,
                          length - cut_side,
                          y,
                          length,
                          y + cut_side);
              builder.add(lab.layer(upper),
                          net,
                          length - (cut_side + upper_width) / 2,
                          -length / 2,
                          length - (cut_side - upper_width) / 2,
                          length / 2);
            },
    });
  }
  if (!cut_down.empty()) {
    cases.push_back({
        .name = "via_down",
        .add =
            [&](pex::PatternBuilder& builder, const pex::NetIndex net) {
              straight(builder, net);
              const double cut_side = side(lower);
              const double lower_width = lab.conductor(lower).min_width;
              const double y = (width - cut_side) / 2;
              builder.add(lab.layer(cut_down),
                          net,
                          length - cut_side,
                          y,
                          length,
                          y + cut_side);
              builder.add(lab.layer(lower),
                          net,
                          length - (cut_side + lower_width) / 2,
                          -length / 2,
                          length - (cut_side - lower_width) / 2,
                          length / 2);
            },
    });
  }
  if (!cut_up.empty() && !cut_down.empty()) {
    cases.push_back({
        .name = "pad",
        .add =
            [&](pex::PatternBuilder& builder, const pex::NetIndex net) {
              // From the layer below along x through a pad on the layer to the
              // layer above along y.
              const double cut_side = std::max(side(lower), side(upper));
              const double lower_width = lab.conductor(lower).min_width;
              const double upper_width = lab.conductor(upper).min_width;
              const double x = length;
              const double y = (width - cut_side) / 2;
              builder.add(lab.layer(lower),
                          net,
                          0,
                          (width - lower_width) / 2,
                          x + cut_side,
                          (width + lower_width) / 2);
              builder.add(
                  lab.layer(cut_down), net, x, y, x + cut_side, y + cut_side);
              builder.add(lab.layer(wire_layer),
                          net,
                          x - 0.06,
                          y - 0.03,
                          x + cut_side + 0.06,
                          y + cut_side + 0.03);
              builder.add(
                  lab.layer(cut_up), net, x, y, x + cut_side, y + cut_side);
              builder.add(lab.layer(upper),
                          net,
                          x + (cut_side - upper_width) / 2,
                          -length / 2,
                          x + (cut_side + upper_width) / 2,
                          length / 2);
            },
    });
  }
  // A wire of another net crossing the middle, from below and from above.
  for (const std::string& other : {lower, upper}) {
    if (other.empty()) {
      continue;
    }
    cases.push_back({
        .name = "crossed_" + other,
        .add =
            [&, other](pex::PatternBuilder& builder, const pex::NetIndex net) {
              straight(builder, net);
              const double crossing_width = lab.conductor(other).min_width;
              builder.add(lab.layer(other),
                          builder.net("crossing"),
                          (length - crossing_width) / 2,
                          -length,
                          (length + crossing_width) / 2,
                          length);
            },
        .straight = true,
    });
    // The crossing at the wire's end, of another net and of the wire's own
    // net, and the wire's own net crossing its middle.
    for (const bool own : {false, true}) {
      for (const bool at_end : {false, true}) {
        if (!own && !at_end) {
          continue;  // crossed_ above
        }
        cases.push_back({
            .name = std::string(own ? "own" : "other")
                    + (at_end ? "_end_" : "_mid_") + other,
            .add =
                [&, other, own, at_end](pex::PatternBuilder& builder,
                                        const pex::NetIndex net) {
                  straight(builder, net);
                  const double crossing_width = lab.conductor(other).min_width;
                  const double x
                      = at_end ? length - (crossing_width / 2) : length / 2;
                  builder.add(lab.layer(other),
                              own ? net : builder.net("crossing"),
                              x - (crossing_width / 2),
                              -length,
                              x + (crossing_width / 2),
                              length);
                },
            .straight = false,
        });
      }
    }
    // The own-net crossing's other wire as the target, the wire as
    // another net: the crossing then ends short of the target's fringe.
    cases.push_back({
        .name = "flip_mid_" + other,
        .add =
            [&, other](pex::PatternBuilder& builder, const pex::NetIndex net) {
              builder.add(lab.layer(wire_layer),
                          builder.net("crossing"),
                          0,
                          0,
                          length,
                          width);
              const double crossing_width = lab.conductor(other).min_width;
              const double x = length / 2;
              builder.add(lab.layer(other),
                          net,
                          x - (crossing_width / 2),
                          -length,
                          x + (crossing_width / 2),
                          length);
            },
        .straight = false,
    });
    // Three crossings of one net at four of their widths' pitch.
    cases.push_back({
        .name = "crossed3_" + other,
        .add =
            [&, other](pex::PatternBuilder& builder, const pex::NetIndex net) {
              straight(builder, net);
              const double crossing_width = lab.conductor(other).min_width;
              for (const int step : {-1, 0, 1}) {
                const double x = (length / 2) + (step * 4 * crossing_width);
                builder.add(lab.layer(other),
                            builder.net("crossing"),
                            x - (crossing_width / 2),
                            -length,
                            x + (crossing_width / 2),
                            length);
              }
            },
        .straight = true,
    });
  }
  // Short boxes at twice the minimum width, as a landing pad is.
  for (const double length_factor : {1.0, 2.0, 4.0, 8.0}) {
    cases.push_back({
        .name = "short_" + fmt(length_factor) + "w",
        .add =
            [&, length_factor](pex::PatternBuilder& builder,
                               const pex::NetIndex net) {
              builder.add(lab.layer(wire_layer),
                          net,
                          0,
                          0,
                          length_factor * width,
                          2 * width);
            },
    });
  }
  for (const double gap_factor : {1.0, 2.0, 4.0}) {
    cases.push_back({
        .name = "facing_" + fmt(gap_factor) + "s",
        .add =
            [&, gap_factor](pex::PatternBuilder& builder,
                            const pex::NetIndex net) {
              straight(builder, net);
              builder.add(lab.layer(wire_layer),
                          builder.net("facing"),
                          length + gap_factor * spacing,
                          0,
                          2 * length + gap_factor * spacing,
                          width);
            },
        .straight = true,
    });
  }
  // A crossing of another net over the middle reaching past the wire's
  // sides by different amounts: ending at the -y edge (the dense context's
  // neighbor side) and running 10 µm past +y, the reverse, and 10 µm past
  // both.
  for (const std::string& other : {lower, upper}) {
    if (other.empty()) {
      continue;
    }
    const double run = 10;
    for (const auto& [tag, reach_lo, reach_hi] : {
             std::tuple{"reach_lo_", 0.0, run},
             std::tuple{"reach_hi_", run, 0.0},
             std::tuple{"reach_both_", run, run},
         }) {
      cases.push_back({
          .name = tag + other,
          .add =
              [&, other, reach_lo, reach_hi](pex::PatternBuilder& builder,
                                             const pex::NetIndex net) {
                straight(builder, net);
                const double crossing_width = lab.conductor(other).min_width;
                builder.add(lab.layer(other),
                            builder.net("crossing"),
                            (length - crossing_width) / 2,
                            -reach_lo,
                            (length + crossing_width) / 2,
                            width + reach_hi);
              },
          .straight = true,
      });
    }
  }
  for (const std::string context : {"open", "dense", "tight"}) {
    for (const Case& junction_case : trim(cases, options.smoke)) {
      if ((context == "tight" && !junction_case.straight)
          || (context != "open" && junction_case.below)) {
        continue;
      }
      pex::PatternBuilder builder(lab.stack());
      const pex::NetIndex wire = builder.net("wire");
      junction_case.add(builder, wire);
      if (context == "tight") {
        builder.add(lab.layer(wire_layer),
                    builder.net("neighbor_up"),
                    -2,
                    width + spacing,
                    (2 * length) + 2,
                    (2 * width) + spacing);
      }
      if (context != "open") {
        builder.add(lab.layer(wire_layer),
                    builder.net("neighbor"),
                    -2,
                    -spacing - width,
                    2 * length + 2,
                    -spacing);
        if (!far.empty()) {
          builder.add(lab.layer(far),
                      builder.net("plane"),
                      -2 - length,
                      -2 - length,
                      2 * length + 4,
                      length + 2);
        }
      }
      const fsv::CapRow row = lab.solve(builder.geometry(), wire, options.tol);
      const pex::NetEstimate est = pex::estimate(
          builder.geometry(), lab.stack(), model, wire, options.reference);
      const std::string name = junction_case.name + " " + context;
      lab.row("e15", name, "total", row.total(), row.sigma[wire], est.total());
      for (pex::NetIndex net = 0; net < builder.geometry().netCount(); net++) {
        if (net != wire) {
          const auto it = est.couplings.find(net);
          lab.row("e15",
                  name,
                  "c:" + builder.geometry().netName(net),
                  row.coupling(net),
                  row.sigma[net],
                  it == est.couplings.end() ? 0 : it->second);
        }
      }
      std::printf(
          "#   %s: model - truth %+.4f fF; %d pieces, %d ends (%d via), "
          "%d corners; %d bends, %d tees, %d crosses; ground %.4f "
          "(pieces %.4f, parallel %.4f, ends %.4f)\n",
          name.c_str(),
          est.total() - row.total(),
          est.pieces,
          est.ends,
          est.via_ends,
          est.corners,
          est.bends,
          est.tees,
          est.crosses,
          est.ground,
          est.ground_sources[0],
          est.ground_sources[1],
          est.ground_sources[2]);
      for (const auto& [net, src] : est.sources) {
        std::printf("#     net %d by source:", static_cast<int>(net));
        for (const double value : src) {
          std::printf(" %.4f", value);
        }
        std::printf("\n");
      }
    }
  }
}

// e17: a wire in the dense surroundings of a routed block, built up part by
// part: rails of two nets crossing under it on the layer below (3.5 of that
// layer's minimum widths wide at a pitch of 20), a strap on the layer two
// up running beside it 25 of its minimum widths away (5 of the strap layer's
// minimum widths wide), wires of two nets crossing on the layer above at a
// coverage of 0.4 between them, and neighbors at minimum spacing on both
// sides. Each case compares the ground, the total and every coupling, and
// prints the model's coupling by source. The wire runs along x on --layer;
// the model is for --layers.
void denseContext(Lab& lab)
{
  const Options& options = lab.options();
  const std::string wire_layer = options.layer;
  const std::string below = lab.nearestBelow();
  const std::string above = lab.nearestAbove();
  const std::string two_above = lab.above().size() > 1 ? lab.above()[1] : "";
  if (below.empty() || above.empty() || two_above.empty()) {
    std::printf("# e17 needs a layer below and two above %s\n",
                wire_layer.c_str());
    return;
  }
  std::vector<std::string> layers = options.layers;
  if (layers.empty()) {
    layers = {below, wire_layer, above, two_above};
  }
  const pex::Model model = buildModel(lab, layers);
  const double width = lab.minWidth();
  const double spacing = lab.minSpacing();
  const double length = 10;
  const double margin = 3;
  const double rail_width = 3.5 * lab.conductor(below).min_width;
  const double rail_pitch = 20 * lab.conductor(below).min_width;
  const double strap_width = 5 * lab.conductor(two_above).min_width;
  const double strap_y = width + (25 * width);
  const double cross_width = lab.conductor(above).min_width;
  const double cross_pitch = cross_width / 0.4;
  const double y_lo = -margin - spacing - width;
  const double y_hi = strap_y + strap_width + margin;
  struct Parts
  {
    bool rails;
    bool strap;
    bool crossings;
    bool neighbors;
    // The rails' coverage of the wire: 0 for the default pitch, 1 for one
    // plane of the first rail net.
    double coverage = 0;
  };
  std::vector<std::pair<std::string, Parts>> cases{
      {
          "rails",
          {
              .rails = true,
              .strap = false,
              .crossings = false,
              .neighbors = false,
          },
      },
      {
          "strap",
          {
              .rails = false,
              .strap = true,
              .crossings = false,
              .neighbors = false,
          },
      },
      {
          "crossings",
          {
              .rails = false,
              .strap = false,
              .crossings = true,
              .neighbors = false,
          },
      },
      {
          "rails+strap",
          {
              .rails = true,
              .strap = true,
              .crossings = false,
              .neighbors = false,
          },
      },
      {
          "rails+crossings",
          {
              .rails = true,
              .strap = false,
              .crossings = true,
              .neighbors = false,
          },
      },
      {
          "strap+crossings",
          {
              .rails = false,
              .strap = true,
              .crossings = true,
              .neighbors = false,
          },
      },
      {
          "rails+strap+crossings",
          {.rails = true, .strap = true, .crossings = true, .neighbors = false},
      },
      {
          "rails+strap neighbors",
          {.rails = true, .strap = true, .crossings = false, .neighbors = true},
      },
      {
          "all neighbors",
          {.rails = true, .strap = true, .crossings = true, .neighbors = true},
      },
  };
  // The strap with a plane below and with rails at other coverages: the
  // parallel-wire tables blend the plane's effect in by the cover's share.
  for (const double coverage : {1.0, 0.75, 0.5, 0.25, 0.1}) {
    cases.push_back({"rails@" + fmt(coverage) + "+strap",
                     {
                         .rails = true,
                         .strap = true,
                         .crossings = false,
                         .neighbors = false,
                         .coverage = coverage,
                     }});
  }
  for (const auto& [name, parts] : trim(cases, options.smoke)) {
    pex::PatternBuilder builder(lab.stack());
    const pex::NetIndex wire = builder.net("wire");
    builder.add(lab.layer(wire_layer), wire, 0, 0, length, width);
    if (parts.rails && parts.coverage >= 1) {
      builder.add(lab.layer(below),
                  builder.net("rail_a"),
                  -margin,
                  y_lo,
                  length + margin,
                  y_hi);
    } else if (parts.rails) {
      const double pitch
          = parts.coverage > 0 ? rail_width / parts.coverage : rail_pitch;
      const pex::NetIndex nets[2]
          = {builder.net("rail_a"), builder.net("rail_b")};
      for (int k = 0;; k++) {
        const double x = -margin + (pitch / 2) + k * pitch;
        if (x >= length + margin) {
          break;
        }
        builder.add(
            lab.layer(below), nets[k % 2], x, y_lo, x + rail_width, y_hi);
      }
    }
    if (parts.strap) {
      builder.add(lab.layer(two_above),
                  builder.net("strap"),
                  -margin,
                  strap_y,
                  length + margin,
                  strap_y + strap_width);
    }
    if (parts.crossings) {
      const pex::NetIndex nets[2]
          = {builder.net("cross_a"), builder.net("cross_b")};
      for (int k = 0;; k++) {
        const double x = -margin + (cross_pitch / 2) + k * cross_pitch;
        if (x >= length + margin) {
          break;
        }
        builder.add(
            lab.layer(above), nets[k % 2], x, y_lo, x + cross_width, y_hi);
      }
    }
    if (parts.neighbors) {
      builder.add(lab.layer(wire_layer),
                  builder.net("left"),
                  -margin,
                  -spacing - width,
                  length + margin,
                  -spacing);
      builder.add(lab.layer(wire_layer),
                  builder.net("right"),
                  -margin,
                  width + spacing,
                  length + margin,
                  width + spacing + width);
    }
    const fsv::CapRow row = lab.solve(builder.geometry(), wire, options.tol);
    const pex::NetEstimate est = pex::estimate(
        builder.geometry(), lab.stack(), model, wire, options.reference);
    double coupled = 0;
    for (pex::NetIndex net = 0; net < builder.geometry().netCount(); net++) {
      if (net != wire) {
        coupled += row.coupling(net);
      }
    }
    lab.row("e17", name, "total", row.total(), row.sigma[wire], est.total());
    lab.row("e17",
            name,
            "ground",
            row.total() - coupled,
            row.sigma[wire],
            est.ground);
    for (pex::NetIndex net = 0; net < builder.geometry().netCount(); net++) {
      if (net == wire) {
        continue;
      }
      const auto it = est.couplings.find(net);
      lab.row("e17",
              name,
              "c:" + builder.geometry().netName(net),
              row.coupling(net),
              row.sigma[net],
              it == est.couplings.end() ? 0 : it->second);
      printSourcesOf(est, net);
    }
    std::printf("#   %s: ground piece %s parallel %s end %s\n",
                name.c_str(),
                fmt(est.ground_sources[0]).c_str(),
                fmt(est.ground_sources[1]).c_str(),
                fmt(est.ground_sources[2]).c_str());
  }
}

// e11: a parallel wire on a layer below or above, laterally offset from the
// wire by an edge-to-edge gap (negative: overlapping by that much), alone
// and with neighbors at minimum spacing on the wire's own layer. The
// lateral tables see such a wire only as a cover when it overlaps half the
// width, so the coupling to it is what the model misses; the simplification
// is the wire's value without it.
void diagonal(Lab& lab)
{
  const Options& options = lab.options();
  const double width = lab.minWidth();
  std::vector<std::string> others;
  if (!lab.below().empty()) {
    others.push_back(lab.below()[0]);
  }
  if (!lab.above().empty()) {
    others.push_back(lab.above()[0]);
  }
  if (lab.below().size() > 1) {
    others.push_back(lab.below()[1]);
  }
  for (const std::string& other : trim(others, options.smoke)) {
    const double other_min_width = lab.conductor(other).min_width;
    // Alone, with neighbors on both sides, and with the far side open.
    for (const int variant : trim(std::vector<int>{0, 1, 2}, options.smoke)) {
      const bool neighbors = variant > 0;
      pex::DiagonalPattern pattern;
      pattern.layer = lab.layer();
      pattern.other = lab.layer(other);
      pattern.width = width;
      pattern.spacing = neighbors ? lab.minSpacing() : -1;
      pattern.far_spacing = variant == 1 ? lab.minSpacing() : -1;
      // The wire without the diagonal one.
      const pex::DiagonalPattern::Section base = pattern.build(lab.stack());
      const fsv::CapRow base_row
          = lab.solve(base.geometry, base.wire, options.tol / 3);
      for (const double width_factor :
           trim(std::vector<double>{1, 3, 10}, options.smoke)) {
        pattern.other_width = width_factor * other_min_width;
        for (const double gap :
             trim(std::vector<double>{-width / 2, 0, 0.1, 0.2, 0.5, 1, 2, 4},
                  options.smoke,
                  2)) {
          pattern.gap = gap;
          const pex::DiagonalPattern::Section section
              = pattern.build(lab.stack());
          const fsv::CapRow row
              = lab.solve(section.geometry, section.wire, options.tol);
          const char* variant_suffix = "";
          if (variant == 1) {
            variant_suffix = " +neighbors";
          } else if (variant == 2) {
            variant_suffix = " +neighbor near only";
          }
          const std::string name = other + " wd=" + fmt(width_factor)
                                   + "wmin gap=" + fmt(gap) + variant_suffix;
          lab.row("e11",
                  name,
                  "diag/len",
                  row.coupling(section.diagonal),
                  row.sigma[section.diagonal]);
          lab.row("e11",
                  name,
                  "total/len",
                  row.total(),
                  row.sigma[section.wire],
                  base_row.total());
          if (neighbors) {
            lab.row("e11",
                    name,
                    "right/len",
                    row.coupling(section.right),
                    row.sigma[section.right],
                    base_row.coupling(base.right));
          }
        }
      }
    }
  }
}

bool wanted(const Options& options, const std::string& group)
{
  return std::ranges::find(options.groups, group) != options.groups.end();
}

}  // namespace

int main(int argc, char** argv)
{
  try {
    const Options options = parse(argc, argv);
    Lab lab(options);
    std::printf("# %s %s, tol %g, %d threads\n",
                lab.stack().technology().c_str(),
                options.layer.c_str(),
                options.tol,
                options.threads);
    std::printf("%-4s %-40s %-12s %12s %10s %12s %10s\n",
                "exp",
                "case",
                "quantity",
                "truth",
                "sigma",
                "model",
                "error");
    if (wanted(options, "e1")) {
      additivity(lab);
    }
    if (wanted(options, "e2")) {
      crossing(lab);
    }
    if (wanted(options, "e3")) {
      ends(lab);
    }
    if (wanted(options, "e4")) {
      lateral(lab);
    }
    if (wanted(options, "e5")) {
      vertical(lab);
    }
    if (wanted(options, "e6") || wanted(options, "e7")) {
      const pex::Model model = buildTables(lab);
      if (wanted(options, "e6")) {
        asymmetric(lab, model);
      }
      if (wanted(options, "e7")) {
        interpolation(lab, model);
      }
    }
    if (wanted(options, "e8")) {
      vias(lab);
    }
    if (wanted(options, "e9")) {
      nets(lab);
    }
    if (wanted(options, "e11")) {
      diagonal(lab);
    }
    if (wanted(options, "e12")) {
      farCovers(lab);
    }
    if (wanted(options, "e13")) {
      probedCovers(lab);
    }
    if (wanted(options, "e14")) {
      attribution(lab);
    }
    if (wanted(options, "e15")) {
      junctions(lab);
    }
    if (wanted(options, "e16")) {
      oneSided(lab);
    }
    if (wanted(options, "e17")) {
      denseContext(lab);
    }
    if (wanted(options, "e18")) {  // not among the default groups
      powerGrid(lab);
    }
    if (wanted(options, "e19")) {
      lateralReach(lab);
    }
    if (wanted(options, "e20")) {
      endLength(lab);
    }
    if (wanted(options, "e21")) {  // not among the default groups
      neighborEnds(lab);
    }
    if (wanted(options, "model")) {  // not among the default groups
      modelOnly(lab);
    }
  } catch (const std::exception& error) {
    std::fprintf(stderr, "error: %s\n", error.what());
    return 1;
  }
  return 0;
}

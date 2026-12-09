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
#include <fstream>
#include <functional>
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

#include "CoverMap.h"
#include "Evaluator.h"
#include "Model.h"
#include "ModelBuilder.h"
#include "ModelJson.h"
#include "Patterns.h"
#include "fsv/Geometry.h"
#include "fsv/Itf.h"
#include "fsv/NetWindow.h"
#include "fsv/Scene.h"
#include "fsv/Solver.h"
#include "fsv/Stack.h"
#include "odb/db.h"
#include "odb/defin.h"
#include "odb/lefin.h"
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
  Options o;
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
      o.groups = split(value());
    } else if (arg == "--itf") {
      o.itf = value();
    } else if (arg == "--layer") {
      o.layer = value();
    } else if (arg == "--threads") {
      o.threads = std::stoi(value());
    } else if (arg == "--tol") {
      o.tol = std::stod(value());
    } else if (arg == "--csv") {
      o.csv = value();
    } else if (arg == "--truth") {
      o.truth = value();
    } else if (arg == "--drop_below") {
      o.drop_below = value();
    } else if (arg == "--diagonal_depth") {
      o.reference.diagonal_depth = std::stoi(value());
    } else if (arg == "--extent") {
      o.extent = std::stod(value());
    } else if (arg == "--smoke") {
      o.smoke = true;
    } else if (arg == "--coarse") {
      o.coarse = true;
    } else if (arg == "--lef") {
      if (!lefs_given) {
        o.lefs.clear();
        lefs_given = true;
      }
      o.lefs.push_back(value());
    } else if (arg == "--def") {
      o.def = value();
    } else if (arg == "--odb") {
      o.odb = value();
    } else if (arg == "--model") {
      o.model = value();
    } else if (arg == "--nets") {
      o.nets = split(value());
    } else if (arg == "--layers") {
      o.layers = split(value());
    } else if (arg == "--cover_tol") {
      o.cover_tol = std::stod(value());
    } else if (arg == "--sample") {
      o.sample = std::stoi(value());
    } else if (arg == "--halo") {
      o.halo = std::stod(value());
    } else if (arg == "--margin") {
      o.margin = std::stod(value());
    } else if (arg == "--depth") {
      o.depth = std::stoi(value());
    } else if (arg == "--model_tol") {
      o.model_tol = std::stod(value());
    } else if (arg == "--dump") {
      o.dump = true;
    } else {
      throw std::invalid_argument("unknown argument " + std::string(arg));
    }
  }
  if (o.smoke) {
    o.tol = 0.05;
    o.halo = 3;
    o.margin = 1;
  }
  return o;
}

std::string join(const std::vector<std::string>& names, const char* sep = "+")
{
  std::string out;
  for (const std::string& n : names) {
    if (!out.empty()) {
      out += sep;
    }
    out += n;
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

std::string fmt(const double x)
{
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.6g", x);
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
  explicit Lab(const Options& o)
      : o_(o),
        stack_(readStack(o.itf)),
        solver_({.threads = o.threads}),
        layer_(layer(o.layer))
  {
    if (!layer_.valid()) {
      throw std::invalid_argument("the experiments need a layer (--layer)");
    }
    for (const pex::Layer l : pex::layersBelow(stack_, layer_)) {
      below_.push_back(stack_.name(l));
    }
    for (const pex::Layer l : pex::layersAbove(stack_, layer_)) {
      above_.push_back(stack_.name(l));
    }
    if (!o.csv.empty()) {
      csv_.open(o.csv);
      if (!csv_.good()) {
        throw std::runtime_error("cannot write " + o.csv);
      }
      csv_ << "experiment,stack,layer,case,quantity,truth,sigma,model,error\n";
    }
  }

  // The stack, with whatever the reader skipped reported.
  static fsv::Stack readStack(const std::string& itf)
  {
    std::vector<fsv::ItfWarning> warnings;
    fsv::Stack stack = fsv::readItfFile(itf, &warnings);
    for (const fsv::ItfWarning& w : warnings) {
      std::printf("# %s line %d: %s\n", itf.c_str(), w.line, w.message.c_str());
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
    const pex::Layer l = stack_.layer(name);
    if (!l.valid()) {
      throw std::invalid_argument("the stack has no layer " + name);
    }
    return l;
  }
  const fsv::Stack::Conductor& conductor(const std::string& name) const
  {
    return stack_.conductor(layer(name));
  }

  const fsv::Stack& stack() const { return stack_; }
  const Options& options() const { return o_; }
  pex::Layer layer() const { return layer_; }
  double wmin() const { return stack_.conductor(layer_).min_width; }
  double smin() const { return stack_.conductor(layer_).min_spacing; }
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
    const Row r{experiment, name, quantity, truth, sigma, model};
    rows_.push_back(r);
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
      csv_ << experiment << ',' << stack_.technology() << ',' << o_.layer << ','
           << name << ',' << quantity << ',' << fmt(truth) << ',' << fmt(sigma)
           << ',' << (model ? fmt(*model) : "") << ',' << error << '\n';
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

  Options o_;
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
  std::vector<Context> out{{"", ""}};
  if (all) {
    out.push_back({lab.nearestBelow(), ""});
    out.push_back({"", lab.nearestAbove()});
  }
  out.push_back({lab.nearestBelow(), lab.nearestAbove()});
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
  pex::LateralPattern p;
  p.layer = lab.layer();
  p.width = width;
  p.below = lab.layer(ctx.below);
  p.above = lab.layer(ctx.above);
  p.extent = lab.options().extent;
  const pex::LateralPattern::Section s = p.build(lab.stack());
  const fsv::CapRow row = lab.solve(s.geometry, s.wire, tol);
  return {row.total(),
          s.below != pex::kNullNetIndex ? row.coupling(s.below) : 0,
          s.above != pex::kNullNetIndex ? row.coupling(s.above) : 0};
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
  return {pex::PatternBuilder(lab.stack(), std::move(wire.geometry)),
          wire.wire,
          wire.below,
          wire.above};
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
  const Options& o = lab.options();
  pex::LateralPattern p;
  p.layer = lab.layer();
  p.width = lab.wmin();
  p.left = p.right = neighbors ? lab.smin() : -1;
  p.below = lab.layer(ctx.below);
  p.above = lab.layer(ctx.above);
  p.extent = o.extent;
  const pex::LateralPattern::Section s = p.build(lab.stack());
  const fsv::CapRow row = lab.solve(s.geometry, s.wire, tol);
  PerLength2 c;
  c.total = row.total();
  c.below = s.below != pex::kNullNetIndex ? row.coupling(s.below) : 0;
  c.above = s.above != pex::kNullNetIndex ? row.coupling(s.above) : 0;
  c.left = s.left != pex::kNullNetIndex ? row.coupling(s.left) : 0;
  return c;
}

// Per-length values of a wire of minimum width along y under (or over) an
// array of crossing wires of width `wc` at `pitch` on `cover`, from two
// lengths, which cancels the ends. Optionally with neighbors at minimum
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
                const double wc,
                const double pitch,
                const bool neighbors,
                const std::string& other)
{
  const Options& o = lab.options();
  const std::vector<double> wanted
      = o.smoke ? std::vector<double>{4, 8} : std::vector<double>{10, 30};
  // Whole pitches, differing by at least one.
  const int n_short
      = std::max(1, static_cast<int>(std::lround(wanted[0] / pitch)));
  const int n_long
      = std::max(n_short + 1, static_cast<int>(std::lround(wanted[1] / pitch)));
  Crossed sum[2];
  double len[2];
  for (int i = 0; i < 2; i++) {
    pex::CrossingPattern pattern;
    pattern.layer = lab.layer();
    pattern.cover = lab.layer(cover);
    pattern.width = lab.wmin();
    pattern.crossing_width = wc;
    pattern.pitch = pitch;
    pattern.length = (i == 0 ? n_short : n_long) * pitch;
    pattern.spacing = neighbors ? lab.smin() : -1;
    pattern.other = lab.layer(other);
    pattern.extent = o.extent;
    const pex::CrossingPattern::Array g = pattern.build(lab.stack());
    const fsv::CapRow row = lab.solve(g.geometry, g.wire, o.tol);
    sum[i].total = row.total();
    sum[i].cross = row.coupling(g.cross);
    sum[i].ground = -row.ground;
    sum[i].left = g.left != pex::kNullNetIndex ? row.coupling(g.left) : 0;
    sum[i].other = g.other != pex::kNullNetIndex ? row.coupling(g.other) : 0;
    sum[i].sigma = row.sigma[g.wire];
    len[i] = g.length;
  }
  const double dl = len[1] - len[0];
  Crossed c;
  c.total = (sum[1].total - sum[0].total) / dl;
  c.cross = (sum[1].cross - sum[0].cross) / dl;
  c.ground = (sum[1].ground - sum[0].ground) / dl;
  c.left = (sum[1].left - sum[0].left) / dl;
  c.other = (sum[1].other - sum[0].other) / dl;
  c.sigma = std::hypot(sum[0].sigma, sum[1].sigma) / dl;
  return c;
}

// e2: a wire of minimum width under (or over) an array of crossing wires on
// the nearest covering layer, at a coverage fraction f = width / pitch.
// Two simplifications: the plane × coverage rule (f times the plane's
// per-length value plus 1 - f times the open one), and a blend, where the
// array's share g of the plane's effect is measured on the wire alone and
// then applied to the wire with neighbors, with a plane on the other side,
// and with both: a blend table per (layer, cover, wc, pitch) that stays
// separate from the lateral table.
void crossing(Lab& lab)
{
  const Options& o = lab.options();
  for (const std::string& cover : {lab.nearestAbove(), lab.nearestBelow()}) {
    if (cover.empty()) {
      continue;
    }
    const bool over = cover == lab.nearestAbove();
    const std::string other = over ? lab.nearestBelow() : lab.nearestAbove();
    const Context plane{over ? "" : cover, over ? cover : ""};
    const Context with_other{over ? other : "", over ? "" : other};
    const Context both{over ? other : cover, over ? cover : other};
    const double cmin = lab.conductor(cover).min_width;
    // 2D values: [neighbors][other plane] for the open and the plane case.
    PerLength2 open[2][2];
    PerLength2 covered[2][2];
    for (const int n : {0, 1}) {
      for (const int p : {0, 1}) {
        if (p == 1 && other.empty()) {
          continue;
        }
        open[n][p]
            = perLength2(lab, p ? with_other : Context{"", ""}, n, o.tol / 3);
        covered[n][p] = perLength2(lab, p ? both : plane, n, o.tol / 3);
      }
    }
    for (const double wf : trim(std::vector<double>{1, 2, 5}, o.smoke)) {
      const double wc = wf * cmin;
      for (const double f :
           trim(std::vector<double>{0.1, 0.25, 0.5, 0.75}, o.smoke)) {
        const double pitch = wc / f;
        const Crossed base = crossed(lab, cover, over, wc, pitch, false, "");
        const std::string name = (over ? "over " : "under ") + cover
                                 + " wc=" + fmt(wf) + "wmin f=" + fmt(f);
        const PerLength2& o00 = open[0][0];
        const PerLength2& c00 = covered[0][0];
        lab.row("e2",
                name,
                "total/len",
                base.total,
                base.sigma,
                f * c00.total + (1 - f) * o00.total);
        lab.row("e2",
                name,
                "cross/len",
                base.cross,
                base.sigma,
                f * c00.plane(over));
        lab.row("e2",
                name,
                "ground/len",
                base.ground,
                base.sigma,
                f * (c00.total - c00.plane(over)) + (1 - f) * o00.total);
        // The array's share of the plane's effect, on the wire alone.
        const double g_total
            = (base.total - o00.total) / (c00.total - o00.total);
        const double g_cross = base.cross / c00.plane(over);
        lab.row("e2",
                name,
                "g_total",
                g_total,
                base.sigma / (c00.total - o00.total));
        lab.row("e2", name, "g_cross", g_cross, base.sigma / c00.plane(over));
        for (const int n : {1, 0}) {
          for (const int p : {0, 1}) {
            if (n == 0 && p == 0) {
              continue;
            }
            if (p == 1 && other.empty()) {
              continue;
            }
            const Crossed c
                = crossed(lab, cover, over, wc, pitch, n, p ? other : "");
            const PerLength2& op = open[n][p];
            const PerLength2& cp = covered[n][p];
            const std::string variant
                = name + (n ? " +neighbors" : "") + (p ? " +" + other : "");
            lab.row("e2",
                    variant,
                    "total/len",
                    c.total,
                    c.sigma,
                    (1 - g_total) * op.total + g_total * cp.total);
            lab.row("e2",
                    variant,
                    "cross/len",
                    c.cross,
                    c.sigma,
                    g_cross * cp.plane(over));
            if (n) {
              lab.row("e2",
                      variant,
                      "left/len",
                      c.left,
                      c.sigma,
                      (1 - g_total) * op.left + g_total * cp.left);
            }
            if (p) {
              lab.row(
                  "e2",
                  variant,
                  "other/len",
                  c.other,
                  c.sigma,
                  (1 - g_total) * op.plane(!over) + g_total * cp.plane(!over));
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
  const Options& o = lab.options();
  const std::vector<double> lengths
      = o.smoke ? std::vector<double>{0.5, 2}
                : std::vector<double>{0.3, 0.5, 1, 2, 5, 10};
  for (const Context& ctx : trim(contexts(lab, true), o.smoke)) {
    for (const double wf : trim(std::vector<double>{1, 2, 5}, o.smoke)) {
      const double w = wf * lab.wmin();
      const PerLength c = perLength(lab, ctx, w, o.tol / 3);
      for (const double length : lengths) {
        Wire3D g = wire3D(lab, ctx, w, length, o.extent);
        const fsv::CapRow row = lab.solve(g.builder.geometry(), g.wire, o.tol);
        const std::string name
            = ctx.name() + " w=" + fmt(wf) + "wmin L=" + fmt(length);
        lab.row("e3",
                name,
                "total",
                row.total(),
                row.sigma[g.wire],
                c.total * length);
        lab.row("e3",
                name,
                "end_excess",
                row.total() - c.total * length,
                row.sigma[g.wire]);
      }
    }
  }
  // Facing ends: wire a over [0, L], wire b over [L + gap, 2L + gap].
  const double w = lab.wmin();
  const double length = o.smoke ? 2 : 5;
  const Context ctx{"", ""};
  Wire3D alone = wire3D(lab, ctx, w, length, 0);
  const double single
      = lab.solve(alone.builder.geometry(), alone.wire, o.tol).total();
  for (const double gf : trim(std::vector<double>{1, 2, 5}, o.smoke)) {
    const double gap = gf * lab.smin();
    Wire3D g = wire3D(lab, ctx, w, length, 0);
    const pex::NetIndex b = g.builder.net("b");
    g.builder.add(
        lab.layer(), b, -w / 2, length + gap, w / 2, 2 * length + gap);
    const fsv::CapRow row = lab.solve(g.builder.geometry(), g.wire, o.tol);
    const std::string name = "facing gap=" + fmt(gf) + "smin L=" + fmt(length);
    lab.row("e3", name, "total", row.total(), row.sigma[g.wire], single);
    lab.row("e3", name, "end_coupling", row.coupling(b), row.sigma[b]);
  }
}

// A cross section with k neighbors on each side of a minimum-width wire,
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
                    const int k,
                    const double spacing,
                    const double neighbor_width)
{
  const Options& o = lab.options();
  pex::SectionBuilder b(lab.stack());
  Neighbors n;
  const double half = lab.wmin() / 2;
  n.wire = b.net("wire");
  b.add(lab.layer(), n.wire, -half, half);
  for (int i = 1; i <= k; i++) {
    const double edge = half + i * spacing + (i - 1) * neighbor_width;
    n.left.push_back(b.net("l" + std::to_string(i)));
    b.add(lab.layer(), n.left.back(), -edge - neighbor_width, -edge);
    n.right.push_back(b.net("r" + std::to_string(i)));
    b.add(lab.layer(), n.right.back(), edge, edge + neighbor_width);
  }
  if (!ctx.below.empty()) {
    b.add(lab.layer(ctx.below), b.net("below"), -o.extent, o.extent);
  }
  if (!ctx.above.empty()) {
    b.add(lab.layer(ctx.above), b.net("above"), -o.extent, o.extent);
  }
  n.geometry = std::move(b.geometry());
  return n;
}

// e4: neighbors beyond the nearest, and the nearest neighbor's width.
// The simplification keeps only the nearest neighbor at minimum width.
void lateral(Lab& lab)
{
  const Options& o = lab.options();
  for (const Context& ctx : trim(contexts(lab, false), o.smoke)) {
    for (const double sf : trim(std::vector<double>{1, 2, 3}, o.smoke)) {
      const double s = sf * lab.smin();
      double total1 = 0;
      double c1 = 0;
      for (const int k : trim(std::vector<int>{1, 2, 3}, o.smoke, 2)) {
        const Neighbors n = neighbors(lab, ctx, k, s, lab.wmin());
        const fsv::CapRow row = lab.solve(n.geometry, n.wire, o.tol);
        const std::string name
            = ctx.name() + " s=" + fmt(sf) + "smin k=" + std::to_string(k);
        if (k == 1) {
          total1 = row.total();
          c1 = row.coupling(n.left[0]);
          lab.row("e4", name, "total", total1, row.sigma[n.wire]);
          lab.row("e4", name, "c1", c1, row.sigma[n.left[0]]);
        } else {
          lab.row("e4", name, "total", row.total(), row.sigma[n.wire], total1);
          lab.row("e4",
                  name,
                  "c1",
                  row.coupling(n.left[0]),
                  row.sigma[n.left[0]],
                  c1);
          lab.row("e4",
                  name,
                  "c" + std::to_string(k),
                  row.coupling(n.left[k - 1]),
                  row.sigma[n.left[k - 1]]);
        }
      }
    }
    double total_min = 0;
    double c_min = 0;
    for (const double wf : trim(std::vector<double>{1, 3, 10}, o.smoke, 2)) {
      const Neighbors n = neighbors(lab, ctx, 1, lab.smin(), wf * lab.wmin());
      const fsv::CapRow row = lab.solve(n.geometry, n.wire, o.tol);
      const std::string name = ctx.name() + " s=1smin wn=" + fmt(wf) + "wmin";
      if (wf == 1) {
        total_min = row.total();
        c_min = row.coupling(n.left[0]);
        lab.row("e4", name, "total", total_min, row.sigma[n.wire]);
        lab.row("e4", name, "c1", c_min, row.sigma[n.left[0]]);
      } else {
        lab.row("e4", name, "total", row.total(), row.sigma[n.wire], total_min);
        lab.row("e4",
                name,
                "c1",
                row.coupling(n.left[0]),
                row.sigma[n.left[0]],
                c_min);
      }
    }
  }
}

// e5: planes on the three nearest layers below and above, present or absent
// in every combination. The simplification keeps only the nearest present
// plane on each side.
void vertical(Lab& lab)
{
  const Options& o = lab.options();
  const std::vector<std::string> below = trim(lab.below(), o.smoke, 1);
  const std::vector<std::string> above = trim(lab.above(), o.smoke, 1);
  const int nb = std::min<int>(3, below.size());
  const int na = std::min<int>(3, above.size());
  std::map<std::string, double> nearest_only;
  auto run = [&](const std::vector<std::string>& b,
                 const std::vector<std::string>& a) {
    pex::SectionBuilder sb(lab.stack());
    const pex::NetIndex wire = sb.net("wire");
    sb.add(lab.layer(), wire, -lab.wmin() / 2, lab.wmin() / 2);
    for (const std::string& layer : b) {
      sb.add(lab.layer(layer), sb.net(layer), -o.extent, o.extent);
    }
    for (const std::string& layer : a) {
      sb.add(lab.layer(layer), sb.net(layer), -o.extent, o.extent);
    }
    const fsv::CapRow row = lab.solve(sb.geometry(), wire, o.tol);
    return std::pair{row.total(), row.sigma[wire]};
  };
  for (int mb = 0; mb < (1 << nb); mb++) {
    for (int ma = 0; ma < (1 << na); ma++) {
      std::vector<std::string> b;
      std::vector<std::string> a;
      for (int i = 0; i < nb; i++) {
        if (mb & (1 << i)) {
          b.push_back(below[i]);
        }
      }
      for (int i = 0; i < na; i++) {
        if (ma & (1 << i)) {
          a.push_back(above[i]);
        }
      }
      const std::string key = (b.empty() ? "sub" : b.front()) + "/"
                              + (a.empty() ? "open" : a.front());
      const auto [total, sigma] = run(b, a);
      const std::string name = (b.empty() ? "sub" : join(b)) + "/"
                               + (a.empty() ? "open" : join(a));
      const bool nearest = b.size() <= 1 && a.size() <= 1;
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
  const Options& o = lab.options();
  pex::BuildOptions b;
  b.cover_tolerance = 0;  // the contexts below, by depth
  if (o.smoke) {
    b.width_factors = {1};
    b.spacing_factors = {1, 3};
    b.lateral_reach = b.lateral_reach_one_sided = 0;
  }
  b.below_depth = o.smoke ? 0 : 1;
  b.above_depth = o.smoke ? 0 : 1;
  b.tol = o.tol;
  b.threads = o.threads;
  b.extent = o.extent;
  const auto start = std::chrono::steady_clock::now();
  b.progress = [&](const int done, const int total) {
    if (done % 50 == 0 || done == total) {
      const double seconds = std::chrono::duration<double>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();
      std::printf("# tables: %d of %d solves, %.0f s\n", done, total, seconds);
      std::fflush(stdout);
    }
  };
  pex::Model model;
  pex::buildLateral(lab.stack(), lab.layer(), b, model);
  return model;
}

std::string spacingName(const pex::LateralTable& t, const int s)
{
  return s == static_cast<int>(t.spacings().size()) ? "open"
                                                    : fmt(t.spacings()[s]);
}

// e6: unequal spacings against the mix of the two symmetric cases: the
// ground averaged, each coupling from its own side's symmetric case.
void asymmetric(Lab& lab, const pex::Model& model)
{
  const double tol = lab.options().tol;
  for (const auto& [key, t] : model.laterals()) {
    if (!key.below.empty() && key.above.empty()) {
      continue;  // the wire alone and between covers are enough
    }
    if (key.below.empty() != key.above.empty()) {
      continue;
    }
    const Context ctx{key.below, key.above};
    const int n = t.spacingCount();
    for (int w = 0; w < t.widthCount(); w++) {
      for (int l = 0; l < n; l++) {
        {
          // The grid itself, for offline checks of the interpolation.
          const pex::LateralCap& v = t.at(w, l, l);
          const std::string name = ctx.name() + " w=" + fmt(t.widths()[w])
                                   + " s=" + spacingName(t, l) + "/"
                                   + spacingName(t, l);
          const double total = v.total();
          lab.row("e6", name, "ground", v.rest(), tol * total);
          if (l < n - 1) {
            lab.row("e6", name, "left", v.left, tol * total);
          }
        }
        for (int r = l + 1; r < n; r++) {
          const pex::LateralCap& truth = t.at(w, l, r);
          const pex::LateralCap& ll = t.at(w, l, l);
          const pex::LateralCap& rr = t.at(w, r, r);
          const double total = truth.total();
          const std::string name = ctx.name() + " w=" + fmt(t.widths()[w])
                                   + " s=" + spacingName(t, l) + "/"
                                   + spacingName(t, r);
          lab.row("e6",
                  name,
                  "ground",
                  truth.rest(),
                  tol * total,
                  (ll.rest() + rr.rest()) / 2);
          if (l < n - 1) {
            lab.row("e6", name, "left", truth.left, tol * total, ll.left);
          }
          if (r < n - 1) {
            lab.row("e6", name, "right", truth.right, tol * total, rr.right);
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
  const Options& o = lab.options();
  struct Pair
  {
    double left;  // multiples of the minimum spacing; < 0 is open
    double right;
  };
  const std::vector<Pair> pairs
      = o.smoke ? std::vector<Pair>{{1.12, 1.12}, {1.73, -1}}
                : std::vector<Pair>{{1.12, 1.12},
                                    {1.73, 1.73},
                                    {2.45, 2.45},
                                    {3.87, 3.87},
                                    {7.07, 7.07},
                                    {1.12, 3.87},
                                    {1.73, -1},
                                    {12, 12},
                                    {15, -1}};
  for (const auto& [key, t] : model.laterals()) {
    if (key.below.empty() != key.above.empty()) {
      continue;
    }
    const Context ctx{key.below, key.above};
    // 20 is past the grid: the table clamps it to its widest wire.
    for (const double wf :
         trim(std::vector<double>{1.22, 2.45, 7.07, 20}, o.smoke)) {
      const double w = wf * lab.wmin();
      for (const Pair& p : pairs) {
        const double sl = p.left < 0 ? -1 : p.left * lab.smin();
        const double sr = p.right < 0 ? -1 : p.right * lab.smin();
        pex::LateralPattern pattern;
        pattern.layer = lab.layer();
        pattern.width = w;
        pattern.left = sl;
        pattern.right = sr;
        pattern.below = lab.layer(key.below);
        pattern.above = lab.layer(key.above);
        pattern.extent = o.extent;
        const pex::LateralPattern::Section s = pattern.build(lab.stack());
        const fsv::CapRow row = lab.solve(s.geometry, s.wire, o.tol);
        const double left
            = s.left != pex::kNullNetIndex ? row.coupling(s.left) : 0;
        const double right
            = s.right != pex::kNullNetIndex ? row.coupling(s.right) : 0;
        const pex::LateralCap m = model.lateral(key, w, sl, sr);
        const std::string name
            = ctx.name() + " w=" + fmt(wf)
              + "wmin s=" + (p.left < 0 ? "open" : fmt(p.left)) + "/"
              + (p.right < 0 ? "open" : fmt(p.right)) + "smin";
        lab.row("e7",
                name,
                "ground",
                row.total() - left - right,
                row.sigma[s.wire],
                m.rest());
        if (s.left != pex::kNullNetIndex) {
          lab.row("e7", name, "left", left, row.sigma[s.left], m.left);
        }
        if (s.right != pex::kNullNetIndex) {
          lab.row("e7", name, "right", right, row.sigma[s.right], m.right);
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
  const Options& o = lab.options();
  const double w = lab.wmin();
  const PerLength c = perLength(lab, ctx, w, o.tol / 3);
  Wire3D g = wire3D(lab, ctx, w, length, o.extent);
  return lab.solve(g.builder.geometry(), g.wire, o.tol).total()
         - c.total * length;
}

// e1: a wire of minimum width whose context changes along it: a neighbor
// at minimum spacing beside its first third, and the nearest cover above
// its second half. The simplification sums the pieces' per-unit-length
// values and adds half the end excess of each end's context.
void additivity(Lab& lab)
{
  const Options& o = lab.options();
  if (lab.nearestAbove().empty()) {
    return;
  }
  const double w = lab.wmin();
  const double s = lab.smin();
  const double length = o.smoke ? 3 : 10;
  const Context open{"", ""};
  const Context covered{"", lab.nearestAbove()};
  // Per-unit-length values of the three pieces.
  pex::LateralPattern p;
  p.layer = lab.layer();
  p.width = w;
  p.left = s;
  p.extent = o.extent;
  const pex::LateralPattern::Section beside = p.build(lab.stack());
  const fsv::CapRow beside_row
      = lab.solve(beside.geometry, beside.wire, o.tol / 3);
  const PerLength alone = perLength(lab, open, w, o.tol / 3);
  const PerLength under = perLength(lab, covered, w, o.tol / 3);
  const double e_open = endExcess(lab, open, length);
  const double e_cover = endExcess(lab, covered, length);

  Wire3D g = wire3D(lab, open, w, length, 0);
  const pex::NetIndex neighbor = g.builder.net("neighbor");
  const double l1 = length / 3;
  const double l2 = length / 2;
  g.builder.add(lab.layer(), neighbor, -w / 2 - s - w, 0, -w / 2 - s, l1);
  const pex::NetIndex cover = g.builder.net("cover");
  g.builder.add(lab.layer(lab.nearestAbove()),
                cover,
                -o.extent,
                l2,
                o.extent,
                length + o.extent);
  const fsv::CapRow row = lab.solve(g.builder.geometry(), g.wire, o.tol);
  const std::string name
      = "neighbor 0-" + fmt(l1) + " cover " + fmt(l2) + "-" + fmt(length);
  lab.row("e1",
          name,
          "total",
          row.total(),
          row.sigma[g.wire],
          beside_row.total() * l1 + alone.total * (l2 - l1)
              + under.total * (length - l2) + e_open / 2 + e_cover / 2);
  lab.row("e1",
          name,
          "neighbor",
          row.coupling(neighbor),
          row.sigma[neighbor],
          beside_row.coupling(beside.left) * l1);
  lab.row("e1",
          name,
          "cover",
          row.coupling(cover),
          row.sigma[cover],
          under.above * (length - l2));
}

// e8: what a via adds to a wire's total: a wire on the layer with a via
// to the layer above (a square cut of the smaller minimum width) and a
// 1 µm perpendicular stub there, with and without the cut. The stub's share
// stands in as the simplification: the via's own capacitance is what the
// model would miss.
void vias(Lab& lab)
{
  const Options& o = lab.options();
  const std::string upper = lab.nearestAbove();
  if (upper.empty()) {
    return;
  }
  std::string cut;
  for (const fsv::Stack::Via& v : lab.stack().vias()) {
    if (v.lower == lab.layer() && v.upper == lab.layer(upper)) {
      cut = v.name;
    }
  }
  if (cut.empty()) {
    std::printf("# e8: no via from %s to %s\n", o.layer.c_str(), upper.c_str());
    return;
  }
  const double w = lab.wmin();
  const double side = std::min(w, lab.conductor(upper).min_width);
  const double length = o.smoke ? 1 : 2;
  for (const std::string& where :
       trim(std::vector<std::string>{"end", "middle"}, o.smoke)) {
    const double y = where == "end" ? length - side : (length - side) / 2;
    double totals[2];
    double sigma = 0;
    for (const bool with_cut : {false, true}) {
      Wire3D g = wire3D(lab, {"", ""}, w, length, 0);
      g.builder.add(lab.layer(upper),
                    g.wire,
                    -0.5 - side / 2,
                    y,
                    0.5 + side / 2,
                    y + side);
      if (with_cut) {
        g.builder.add(lab.layer(cut), g.wire, -side / 2, y, side / 2, y + side);
      }
      const fsv::CapRow row
          = lab.solve(g.builder.geometry(), g.wire, o.tol / 3);
      totals[with_cut] = row.total();
      sigma = std::hypot(sigma, row.sigma[g.wire]);
    }
    const std::string name = cut + " at the " + where + " L=" + fmt(length);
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

Design readDesign(const Options& o, utl::Logger& logger)
{
  Design d;
  d.db.reset(odb::dbDatabase::create());
  d.db->setLogger(&logger);
  if (!o.odb.empty()) {
    std::ifstream in(o.odb, std::ios::binary);
    if (!in.good()) {
      throw std::runtime_error("cannot read " + o.odb);
    }
    d.db->read(in);
    if (d.db->getChip() == nullptr || d.db->getChip()->getBlock() == nullptr) {
      throw std::runtime_error(o.odb + " has no block");
    }
    d.block = d.db->getChip()->getBlock();
    return d;
  }
  odb::lefin lef_reader(d.db.get(), &logger, false);
  std::vector<odb::dbLib*> libs;
  odb::dbTech* tech = nullptr;
  for (size_t i = 0; i < o.lefs.size(); i++) {
    const std::string lib_name = "lib" + std::to_string(i);
    odb::dbLib* lib = i == 0 ? lef_reader.createTechAndLib(
                                   "tech", lib_name.c_str(), o.lefs[i].c_str())
                             : lef_reader.createLib(
                                   tech, lib_name.c_str(), o.lefs[i].c_str());
    if (lib == nullptr) {
      throw std::runtime_error("cannot read " + o.lefs[i]);
    }
    tech = lib->getTech();
    libs.push_back(lib);
  }
  odb::dbChip* chip = odb::dbChip::create(d.db.get(), tech);
  odb::defin def_reader(d.db.get(), &logger);
  if (!def_reader.readChip(libs, o.def.c_str(), chip)) {
    throw std::runtime_error("cannot read " + o.def);
  }
  d.block = chip->getBlock();
  return d;
}

// The model for the given layers: read from --model when the file exists
// and was built from this stack with these settings, then built for the
// layers it lacks, and saved there after each layer, so a build that stops
// resumes where it was. Each layer's solves and time are printed.
pex::Model buildModel(const Lab& lab, const std::vector<std::string>& layers)
{
  const Options& o = lab.options();
  pex::BuildOptions b;
  b.below_depth = b.above_depth = o.depth;
  b.cover_tolerance = o.cover_tol;
  if (o.smoke) {
    b.width_factors = {1};
    b.spacing_factors = {1};
    b.below_depth = b.above_depth = 0;
    b.far_cover_factors = {};
    b.cover_tolerance = 0;
    b.end_length = 1;
    b.crossing_spacing_factors = {1};
    b.end_spacing_factors = {1};
    b.facing_factors = {1};
    b.diagonal_width_factors = {1};
    b.diagonal_gap_factors = {0, 2};
    b.diagonal_spacing_factors = {1};
    b.diagonal_far_spacing_factors = {1};
    b.diagonal_depth = 1;
    b.lateral_reach = b.lateral_reach_one_sided = 0;
    b.diagonal_reach = 0;
  }
  if (o.coarse) {
    b.width_factors = {1, 3};
    b.spacing_factors = {1, 2, 5};
    b.below_depth = b.above_depth = 1;
    b.far_cover_factors = {};
    b.cover_tolerance = 0;
    b.crossing_width_factors = {1};
    b.crossing_spacing_factors = {1};
    b.coverages = {0.25, 0.75};
    b.reach_factors = {0, 5};
    b.end_spacing_factors = {1};
    b.facing_factors = {1};
    b.diagonal_width_factors = {1};
    b.diagonal_gap_factors = {0, 1, 4};
    b.diagonal_spacing_factors = {1};
    b.diagonal_far_spacing_factors = {1};
    b.diagonal_depth = 1;
  }
  b.tol = o.model_tol > 0 ? o.model_tol : o.tol;
  b.threads = o.threads;
  b.extent = o.extent;
  b.layers = layers;
  const pex::ModelSource expected{
      .technology = lab.stack().technology(),
      .file = o.itf,
      .fingerprint = pex::buildFingerprint(lab.stack(), b),
      .stack = pex::stackFingerprint(lab.stack()),
  };
  pex::Model model;
  if (!o.model.empty()) {
    std::ifstream in(o.model);
    if (in.good()) {
      pex::ModelSource source;
      model = pex::readModel(in, &source);
      if (source.fingerprint != expected.fingerprint) {
        throw std::runtime_error(
            o.model + " was built from " + source.file + " ("
            + source.technology
            + ") with other settings, or the stack has changed since "
              "(fingerprint "
            + source.fingerprint + ", these settings "
            + expected.fingerprint + "); delete it or name another file");
      }
      std::printf("# reading the model from %s\n", o.model.c_str());
    }
  }
  const auto start = std::chrono::steady_clock::now();
  auto seconds_since = [](const auto t) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t)
        .count();
  };
  int all_solves = 0;
  for (const std::string& layer : layers) {
    int solves = 0;
    b.progress = [&](int, int) { solves++; };
    const auto layer_start = std::chrono::steady_clock::now();
    // The model read above matches these options (its fingerprint did), so
    // a layer it holds keeps its plan without probing again.
    const std::optional<pex::CoverPlan> held
        = pex::heldCovers(lab.stack(), model, lab.layer(layer));
    pex::buildLayer(
        lab.stack(),
        lab.layer(layer),
        held ? *held : pex::planCovers(lab.stack(), lab.layer(layer), b),
        b,
        model);
    all_solves += solves;
    std::printf("# %s: %d solves, %.0f s; %d solves, %.0f s in all\n",
                layer.c_str(),
                solves,
                seconds_since(layer_start),
                all_solves,
                seconds_since(start));
    std::fflush(stdout);
    if (solves > 0 && !o.model.empty()) {
      pex::writeModelFile(model, expected, o.model);
      std::printf("# model written to %s\n", o.model.c_str());
    }
  }
  return model;
}

// A shape of the wire's layer beside it, for e21.
struct BesideShape
{
  BesideShape(const char* net,
              const double x0,
              const double x1,
              const double y0,
              const double y1)
      : net(net), x0(x0), x1(x1), y0(y0), y1(y1)
  {
  }

  const char* net;
  double x0;
  double x1;
  double y0;
  double y1;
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
  for (int n = 0; n < geometry.netCount(); n++) {
    result.addNet(geometry.netName(n));
    if (geometry.grounded(n)) {
      result.setGrounded(n);
    }
  }
  for (int b = 0; std::cmp_less(b, geometry.boxes().size()); b++) {
    if (geometry.boxNet(b) != net) {
      result.addBox(geometry.boxNet(b), geometry.boxes()[b]);
    }
  }
  return result;
}

// e21's cases at one spacing: a wire along y over [0, 8] with a neighbor
// `n` of minimum width on its left, and for some a second net `m` or
// another shape of the wire's net, `wire`.
std::vector<BesideCase> besideCases(const Lab& lab, const double sf)
{
  const double w = lab.wmin();
  const double s = sf * lab.smin();
  const double len = 8;
  const double far = 2.9;
  const std::string tag = "s=" + fmt(sf) + " ";
  // The neighbor over [y0, y1], left of a wire `width` wide.
  auto left = [&](const double width, const double y0, const double y1) {
    const double x = (width / 2) + s;
    return BesideShape{"n", -x - w, -x, y0, y1};
  };
  std::vector<BesideCase> cases;
  // The neighbor's end against the wire's end at 8: running past it,
  // ending with it, and ending short of it.
  for (const double n1 :
       {10.9, 8.8, 8.4, 8.2, 8.1, 8.0, 7.9, 7.8, 7.6, 7.2, 6.4, 4.0}) {
    cases.push_back({tag + "end=" + fmt(n1), w, {left(w, -far, n1)}});
  }
  // The neighbor wholly before the wire's start.
  for (const double d : {0.0, 0.1, 0.2, 0.4, 0.8}) {
    cases.push_back({tag + "before=" + fmt(d), w, {left(w, -far, -d)}});
  }
  // A short neighbor at the wire's middle.
  for (const double l : {0.14, 0.28, 0.56, 1.12, 2.24}) {
    cases.push_back(
        {tag + "pad=" + fmt(l), w, {left(w, 4 - (l / 2), 4 + (l / 2))}});
  }
  // A second neighbor facing the first one's end across a gap.
  for (const double gf : {1.0, 2.0, 4.0}) {
    BesideShape facing = left(w, 4 + (gf * lab.smin()), len + far);
    facing.net = "m";
    cases.push_back({tag + "gap=" + fmt(gf), w, {left(w, -far, 4), facing}});
  }
  if (sf != 1.0) {
    return cases;
  }
  const BesideShape to4 = left(w, -far, 4);
  const BesideShape all = left(w, -far, len + far);
  // The neighbor turns away from the wire at 4.
  cases.push_back(
      {tag + "bend", w, {to4, {"n", to4.x0 - 2, to4.x1, 4 - w, 4}}});
  // The neighbor comes from the side and turns to run 2 um along the wire:
  // the shorter leg is the one beside the wire.
  cases.push_back(
      {tag + "turn", w, {{"n", to4.x0 - 4, to4.x1, 4 - w, 4}, left(w, 2, 4)}});
  // Another neighbor along the wire's other side.
  const BesideShape other{"m", (w / 2) + s, (w / 2) + s + w, -far, len + far};
  cases.push_back({tag + "other+all", w, {other, all}});
  cases.push_back({tag + "other+end", w, {other, to4}});
  // A wire three times as wide.
  cases.push_back({tag + "wide+all", 3 * w, {left(3 * w, -far, len + far)}});
  cases.push_back({tag + "wide+end", 3 * w, {left(3 * w, -far, 4)}});
  // A farther neighbor behind the one that ends.
  const BesideShape behind{"m", to4.x0 - s - w, to4.x0 - s, -far, len + far};
  cases.push_back({tag + "behind+all", w, {behind, all}});
  cases.push_back({tag + "behind+end", w, {behind, to4}});
  // The same with the wire's own net behind.
  BesideShape own = behind;
  own.net = "wire";
  cases.push_back({tag + "own+all", w, {own, all}});
  cases.push_back({tag + "own+end", w, {own, to4}});
  // The neighbor in two boxes that face each other across a gap.
  for (const double gf : {1.0, 2.0}) {
    cases.push_back({tag + "split=" + fmt(gf),
                     w,
                     {to4, left(w, 4 + (gf * lab.smin()), len + far)}});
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
  const Options& o = lab.options();
  std::vector<std::string> layers = o.layers;
  if (layers.empty()) {
    for (const std::string& l :
         {lab.nearestBelow(), o.layer, lab.nearestAbove()}) {
      if (!l.empty() && lab.conductor(l).bottom > 0) {
        layers.push_back(l);
      }
    }
  }
  const pex::Model model = buildModel(lab, layers);
  for (const Context& ctx : trim(contexts(lab, true), o.smoke)) {
    // The wire alone at each width, solved and estimated.
    std::map<double, std::pair<double, double>> alone;
    auto run = [&](const BesideCase& c, const bool report) {
      Wire3D g = wire3D(lab, ctx, c.width, 8, 3);
      for (const BesideShape& sh : c.shapes) {
        g.builder.add(
            lab.layer(), g.builder.net(sh.net), sh.x0, sh.y0, sh.x1, sh.y1);
      }
      const fsv::CapRow row = lab.solve(g.builder.geometry(), g.wire, o.tol);
      const pex::NetEstimate est = pex::estimate(
          g.builder.geometry(), lab.stack(), model, g.wire, o.reference);
      if (!report) {
        alone[c.width] = {row.total(), est.total()};
        return;
      }
      const std::string name = ctx.name() + " " + c.name;
      const double sigma = row.sigma[g.wire];
      for (const char* net : {"n", "m"}) {
        const pex::NetIndex index = g.builder.net(net);
        const auto it = est.couplings.find(index);
        if (std::ranges::any_of(c.shapes, [&](const BesideShape& sh) {
              return std::string(sh.net) == net;
            })) {
          lab.row("e21",
                  name,
                  std::string("to ") + net,
                  row.coupling(index),
                  sigma,
                  it == est.couplings.end() ? 0.0 : it->second);
        }
      }
      if (std::ranges::any_of(c.shapes, [](const BesideShape& sh) {
            return std::string(sh.net) == "n";
          })) {
        const pex::NetIndex n = g.builder.net("n");
        const pex::NetEstimate back = pex::estimate(
            g.builder.geometry(), lab.stack(), model, n, o.reference);
        const auto it = back.couplings.find(g.wire);
        lab.row("e21",
                name,
                "from n",
                row.coupling(n),
                sigma,
                it == back.couplings.end() ? 0.0 : it->second);
        const fsv::Geometry bare = without(g.builder.geometry(), g.wire);
        const fsv::CapRow with = lab.solve(g.builder.geometry(), n, o.tol);
        const fsv::CapRow alone_n = lab.solve(bare, n, o.tol);
        lab.row("e21",
                name,
                "n added",
                with.total() - alone_n.total(),
                std::hypot(with.sigma[n], alone_n.sigma[n]),
                back.total()
                    - pex::estimate(bare, lab.stack(), model, n, o.reference)
                          .total());
      }
      const auto& [solved, estimated] = alone.at(c.width);
      lab.row("e21",
              name,
              "added",
              row.total() - solved,
              sigma,
              est.total() - estimated);
    };
    const double w = lab.wmin();
    run({"", w, {}}, false);
    run({"", 3 * w, {}}, false);
    for (const double sf : trim(std::vector<double>{1, 2}, o.smoke)) {
      std::vector<BesideCase> cases = besideCases(lab, sf);
      if (o.smoke) {
        cases.erase(cases.begin() + 3, cases.end());
      }
      for (const BesideCase& c : cases) {
        run(c, true);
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
  const Options& o = lab.options();
  const double w = lab.wmin();
  pex::BuildOptions b;
  b.layers = o.layers;
  b.below_depth = b.above_depth = o.depth;
  b.cover_tolerance = 0;  // the ladder, which e12 measures
  if (o.smoke) {
    // Depth 1 and no far layers, so every layer past the nearest resolves
    // to it; one such layer per side keeps the run short.
    b.below_depth = b.above_depth = 1;
    b.far_cover_factors = {};
  }
  // A model with the contexts the builder would pick, empty tables and
  // all, so the cover map resolves every other layer the way the
  // reference evaluator will.
  pex::Model model;
  for (const pex::Layer below : pex::coversBelow(lab.stack(), lab.layer(), b)) {
    for (const pex::Layer above :
         pex::coversAbove(lab.stack(), lab.layer(), b)) {
      const std::string b_name = below.valid() ? lab.stack().name(below) : "";
      const std::string a_name = above.valid() ? lab.stack().name(above) : "";
      model.addLateral({lab.stack().name(lab.layer()), b_name, a_name},
                       pex::LateralTable({w}, {lab.smin()}));
    }
  }
  const pex::CoverMap map(lab.stack(), model, lab.layer());
  std::map<std::string, PerLength> solved;
  auto per_length = [&](const bool above, const std::string& cover) {
    const auto it = solved.find(cover);
    if (it != solved.end()) {
      return it->second;
    }
    const Context ctx = above ? Context{"", cover} : Context{cover, ""};
    return solved[cover] = perLength(lab, ctx, w, o.tol);
  };
  for (const bool above : {false, true}) {
    int measured = 0;
    for (const std::string& name : above ? lab.above() : lab.below()) {
      if (o.smoke && measured > 0) {
        break;
      }
      const pex::Layer cover = lab.layer(name);
      if (lab.conductor(name).bottom <= 0
          || (!o.layers.empty()
              && std::find(o.layers.begin(), o.layers.end(), name)
                     == o.layers.end())) {
        continue;
      }
      const std::vector<pex::CoverMap::Part> parts = map.resolve(cover);
      if (parts.size() == 1 && parts[0].key == name) {
        continue;  // tabulated: exact
      }
      measured++;
      const PerLength truth = per_length(above, name);
      PerLength mapped{0, 0, 0};
      std::string how;
      for (const pex::CoverMap::Part& part : parts) {
        const PerLength p = per_length(above, part.key);
        mapped.total += part.weight * p.total;
        mapped.below += part.weight * p.below;
        mapped.above += part.weight * p.above;
        how += (how.empty() ? "" : "+") + part.key;
      }
      const PerLength open = per_length(above, "");
      const std::string label
          = std::string(above ? "over " : "under ") + name + " (" + how + ")";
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
  const Options& o = lab.options();
  pex::BuildOptions b;
  b.layers = o.layers;
  b.below_depth = b.above_depth = o.depth;
  b.cover_tolerance = o.cover_tol;
  b.tol = o.tol;
  b.threads = o.threads;
  b.extent = o.extent;
  const pex::CoverPlan plan = pex::planCovers(lab.stack(), lab.layer(), b);
  const std::string name = lab.stack().name(lab.layer());
  pex::Model model;
  for (const pex::Layer below : plan.below) {
    for (const pex::Layer above : plan.above) {
      model.addLateral({name,
                        below.valid() ? lab.stack().name(below) : "",
                        above.valid() ? lab.stack().name(above) : ""},
                       pex::LateralTable({lab.wmin()}, {lab.smin()}));
    }
  }
  const pex::CoverMap map(lab.stack(), model, lab.layer());
  struct Variant
  {
    double width;  // multiples of the minimum width
    double left;   // multiples of the minimum spacing; none when negative
    double right;
  };
  std::vector<Variant> variants{{1.5, 1.25, 1.25}, {3, 2, 5}, {1, -1, 1.5}};
  if (o.smoke) {
    variants.resize(1);
  }
  // A wire with a plane on `cover` on one side and the other side's
  // nearest kept cover, or none.
  auto solve = [&](const Variant& v,
                   const bool above,
                   const pex::Layer cover,
                   const pex::Layer opposite) {
    pex::LateralPattern p;
    p.layer = lab.layer();
    p.width = v.width * lab.wmin();
    p.left = v.left < 0 ? -1 : v.left * lab.smin();
    p.right = v.right < 0 ? -1 : v.right * lab.smin();
    p.below = above ? opposite : cover;
    p.above = above ? cover : opposite;
    p.extent = o.extent;
    const pex::LateralPattern::Section s = p.build(lab.stack());
    const fsv::CapRow row = lab.solve(s.geometry, s.wire, o.tol);
    return std::make_pair(row.total(), row.coupling(above ? s.above : s.below));
  };
  for (const bool above : {false, true}) {
    const std::vector<pex::Layer>& kept = above ? plan.above : plan.below;
    const std::vector<pex::Layer>& others = above ? plan.below : plan.above;
    std::string kept_names;
    for (const pex::Layer l : kept) {
      if (l.valid()) {
        kept_names += (kept_names.empty() ? "" : " ") + lab.stack().name(l);
      }
    }
    std::printf(
        "# e13 %s: kept %s\n", above ? "above" : "below", kept_names.c_str());
    const std::vector<pex::Layer> candidates
        = above ? pex::layersAbove(lab.stack(), lab.layer())
                : pex::layersBelow(lab.stack(), lab.layer());
    for (const pex::Layer cover : candidates) {
      const std::string cover_name = lab.stack().name(cover);
      if (std::find(kept.begin(), kept.end(), cover) != kept.end()
          || lab.stack().conductor(cover).bottom <= 0
          || (!o.layers.empty()
              && std::find(o.layers.begin(), o.layers.end(), cover_name)
                     == o.layers.end())) {
        continue;
      }
      const std::vector<pex::CoverMap::Part> parts = map.resolve(cover);
      for (const bool with_other : {false, true}) {
        const pex::Layer opposite
            = with_other && others.size() > 1 ? others[1] : pex::Layer();
        for (const Variant& v : variants) {
          const auto [total, plane] = solve(v, above, cover, opposite);
          double mapped_total = 0;
          double mapped_plane = 0;
          std::string how;
          for (const pex::CoverMap::Part& part : parts) {
            const auto [t, pl]
                = solve(v, above, lab.stack().layer(part.key), opposite);
            mapped_total += part.weight * t;
            mapped_plane += part.weight * pl;
            how += (how.empty() ? "" : "+") + part.key;
          }
          char label[160];
          std::snprintf(label,
                        sizeof label,
                        "%s %s (%s) w=%g s=%g/%g%s",
                        above ? "over" : "under",
                        cover_name.c_str(),
                        how.c_str(),
                        v.width,
                        v.left,
                        v.right,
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
  const Options& o = lab.options();
  std::vector<std::string> layers = o.layers;
  if (layers.empty()) {
    for (const fsv::Stack::Conductor& c : lab.stack().conductors()) {
      if (c.bottom > 0) {
        layers.push_back(c.name);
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
std::vector<odb::dbNet*> targetNets(const Options& o, odb::dbBlock* block)
{
  std::vector<odb::dbNet*> targets;
  if (!o.nets.empty()) {
    for (const std::string& name : o.nets) {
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
  const int want = o.smoke ? 1 : o.sample;
  const int step = std::max<int>(1, routed.size() / std::max(1, want));
  for (size_t i = 0;
       i < routed.size() && static_cast<int>(targets.size()) < want;
       i += step) {
    targets.push_back(routed[i]);
  }
  return targets;
}

fsv::NetWindow netWindow(const Lab& lab, odb::dbBlock* block, odb::dbNet* net)
{
  const Options& o = lab.options();
  const fsv::LayerExtent extent = [&](const std::string_view layer) {
    const fsv::Stack::ZExtent z
        = pex::layerExtent(lab.stack(), lab.layer(std::string(layer)));
    return std::make_pair(z.bottom, z.top);
  };
  return fsv::readNetWindow(
      block,
      {net},
      extent,
      {.halo = o.halo, .margin = o.margin, .pins_as_context = true});
}

// The pex::Source names, in order.
constexpr std::array<const char*, static_cast<size_t>(pex::Source::kCount)>
    kSourceNames{"lateral",
                 "cover",
                 "rest",
                 "diagonal",
                 "end_lateral",
                 "end_facing",
                 "end_cover",
                 "end_rest"};

// An estimate's coupling to a net by source, as a comment.
void printSourcesOf(const pex::NetEstimate& est, const pex::NetIndex n)
{
  const auto parts = est.sources.find(n);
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
                const fsv::Geometry& g,
                const pex::NetIndex target,
                const pex::Model& model,
                const bool couplings)
{
  const Options& o = lab.options();
  // The target's instance pins, context at its potential.
  pex::NetIndex pins = pex::kNullNetIndex;
  for (pex::NetIndex n = 0; n < g.netCount(); n++) {
    if (g.netName(n) == fsv::pinsNetName(g.netName(target))) {
      pins = n;
    }
  }
  const pex::NetEstimate est = pex::estimate(
      g, lab.stack(), model, target, o.reference, pex::kEstimateDbu, pins);
  // The estimate's coupling to a net by source, as a comment.
  auto printSources = [&](const pex::NetIndex n) { printSourcesOf(est, n); };
  // The net's ground and its couplings to signal nets, summed by source.
  {
    std::array<double, static_cast<size_t>(pex::Source::kCount)> coupled{};
    std::array<double, static_cast<size_t>(pex::Source::kCount)> grounded{};
    for (const auto& [n, parts] : est.sources) {
      for (size_t k = 0; k < parts.size(); k++) {
        (g.grounded(n) ? grounded : coupled)[k] += parts[k];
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
  if (!o.truth.empty()) {
    // The truth from an earlier run: (case, quantity) -> (truth, sigma).
    static const std::map<std::pair<std::string, std::string>,
                          std::pair<double, double>>
        earlier = [&] {
          std::map<std::pair<std::string, std::string>,
                   std::pair<double, double>>
              rows;
          std::ifstream in(o.truth);
          if (!in) {
            throw std::invalid_argument("cannot read " + o.truth);
          }
          std::string line;
          std::getline(in, line);
          while (std::getline(in, line)) {
            std::vector<std::string> f;
            std::stringstream ss(line);
            std::string cell;
            while (std::getline(ss, cell, ',')) {
              f.push_back(cell);
            }
            if (f.size() >= 7) {
              rows[{f[3], f[4]}] = {std::stod(f[5]), std::stod(f[6])};
            }
          }
          return rows;
        }();
    double grounded = est.ground;
    double est_coupled = 0;
    for (const auto& [n, e] : est.couplings) {
      (g.grounded(n) ? grounded : est_coupled) += e;
    }
    const std::pair<std::string, double> quantities[] = {
        {"total", est.total()}, {"ground", grounded}, {"coupled", est_coupled}};
    for (const auto& [quantity, value] : quantities) {
      const auto it = earlier.find({name, quantity});
      if (it == earlier.end()) {
        throw std::invalid_argument(name + " " + quantity + " is not in "
                                    + o.truth);
      }
      lab.row(experiment,
              name,
              quantity,
              it->second.first,
              it->second.second,
              value);
    }
    for (pex::NetIndex n = 0; couplings && n < g.netCount(); n++) {
      const auto it = earlier.find({name, "c:" + g.netName(n)});
      if (n == target || n == pins || g.grounded(n) || it == earlier.end()) {
        continue;
      }
      const auto e = est.couplings.find(n);
      lab.row(experiment,
              name,
              "c:" + g.netName(n),
              it->second.first,
              it->second.second,
              e == est.couplings.end() ? 0 : e->second);
      printSources(n);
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
  const fsv::CapRow row = lab.solve(g, target, o.tol);
  // What couples to the pins is not the routing's.
  const double total
      = row.total() - (pins == pex::kNullNetIndex ? 0 : row.coupling(pins));
  lab.row(experiment, name, "total", total, row.sigma[target], est.total());
  double grounded = est.ground;
  double est_coupled = 0;
  double coupled = 0;
  for (pex::NetIndex n = 0; n < g.netCount(); n++) {
    if (n == target || n == pins) {
      continue;
    }
    const auto it = est.couplings.find(n);
    const double e = it == est.couplings.end() ? 0 : it->second;
    if (g.grounded(n)) {
      grounded += e;
      continue;
    }
    coupled += row.coupling(n);
    est_coupled += e;
    if (couplings && row.coupling(n) > 0.01 * total) {
      lab.row(experiment,
              name,
              "c:" + g.netName(n),
              row.coupling(n),
              row.sigma[n],
              e);
      printSources(n);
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
  const Options& o = lab.options();
  utl::Logger logger;
  const Design design = readDesign(o, logger);
  const pex::Model model = netsModel(lab, design);
  // Below --drop_below, nothing is kept, of any net: the cells' pins and
  // the contacts to them.
  const double floor
      = o.drop_below.empty()
            ? -std::numeric_limits<double>::infinity()
            : pex::layerExtent(lab.stack(), lab.layer(o.drop_below)).bottom;
  for (odb::dbNet* net : targetNets(o, design.block)) {
    const fsv::NetWindow window = netWindow(lab, design.block, net);
    fsv::Geometry g;
    pex::NetIndex target = window.targets.front();
    {
      const fsv::Geometry& all = window.geometry;
      std::vector<int> index(all.netCount(), -1);
      for (int b = 0; b < static_cast<int>(all.boxes().size()); b++) {
        const int n = all.boxNet(b);
        if (all.boxes()[b].lo[2] < floor - 1e-9) {
          continue;
        }
        if (index[n] < 0) {
          index[n] = g.addNet(all.netName(n));
          if (all.grounded(n)) {
            g.setGrounded(index[n]);
          }
        }
        g.addBox(index[n], all.boxes()[b]);
      }
      if (all.window()) {
        g.setWindow(*all.window());
      }
      if (index[target] < 0) {
        continue;  // nothing of the net is left
      }
      target = index[target];
    }
    if (o.dump) {
      for (int b = 0; b < static_cast<int>(g.boxes().size()); b++) {
        const fsv::Box& box = g.boxes()[b];
        std::printf("#   box %-24s z %.3f-%.3f  x %.3f-%.3f  y %.3f-%.3f\n",
                    g.netName(g.boxNet(b)).c_str(),
                    box.lo[2],
                    box.hi[2],
                    box.lo[0],
                    box.hi[0],
                    box.lo[1],
                    box.hi[1]);
      }
    }
    compareNet(lab, "e9", net->getName(), g, target, model, true);
  }
}

// The conductors ascending by bottom.
std::vector<pex::Layer> conductorsByHeight(const Lab& lab)
{
  std::vector<pex::Layer> layers = lab.stack().conductorLayers();
  std::stable_sort(layers.begin(),
                   layers.end(),
                   [&](const pex::Layer x, const pex::Layer y) {
                     return pex::layerExtent(lab.stack(), x).bottom
                            < pex::layerExtent(lab.stack(), y).bottom;
                   });
  return layers;
}

// The conductor a box lies on, by its z extent, as an index into
// conductorsByHeight; -1 for a via.
int conductorIndex(const Lab& lab, const fsv::Box& box)
{
  const std::vector<pex::Layer> layers = conductorsByHeight(lab);
  for (int i = 0; i < static_cast<int>(layers.size()); i++) {
    const fsv::Stack::ZExtent e = pex::layerExtent(lab.stack(), layers[i]);
    if (std::abs(e.bottom - box.lo[2]) < 1e-6
        && std::abs(e.top - box.hi[2]) < 1e-6) {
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
  const Options& o = lab.options();
  utl::Logger logger;
  const Design design = readDesign(o, logger);
  const pex::Model model = netsModel(lab, design);
  for (odb::dbNet* net : targetNets(o, design.block)) {
    const fsv::NetWindow window = netWindow(lab, design.block, net);
    const fsv::Geometry& g = window.geometry;
    const pex::NetIndex target = window.targets.front();
    std::vector<int> layer(g.boxes().size());
    std::set<int> own;
    for (int b = 0; b < static_cast<int>(g.boxes().size()); b++) {
      layer[b] = conductorIndex(lab, g.boxes()[b]);
      if (g.boxNet(b) == target && layer[b] >= 0) {
        own.insert(layer[b]);
      }
    }
    // The shapes of other nets within `reach` layers of the net's own.
    auto filtered = [&](const int reach) {
      fsv::Geometry f;
      std::vector<int> index(g.netCount(), -1);
      auto netOf = [&](const int n) {
        if (index[n] < 0) {
          index[n] = f.addNet(g.netName(n));
          if (g.grounded(n)) {
            f.setGrounded(index[n]);
          }
        }
        return index[n];
      };
      netOf(target);
      for (int b = 0; b < static_cast<int>(g.boxes().size()); b++) {
        const int n = g.boxNet(b);
        bool keep = n == target;
        if (!keep && layer[b] >= 0 && reach >= 0) {
          for (const int l : own) {
            keep = keep || std::abs(layer[b] - l) <= reach;
          }
        }
        if (keep) {
          f.addBox(netOf(n), g.boxes()[b]);
        }
      }
      if (g.window()) {
        f.setWindow(*g.window());
      }
      return f;
    };
    const std::string name = net->getName();
    compareNet(lab, "e14", name + "/alone", filtered(-1), 0, model, false);
    compareNet(lab, "e14", name + "/layer", filtered(0), 0, model, false);
    compareNet(lab, "e14", name + "/next", filtered(1), 0, model, false);
    compareNet(lab, "e14", name + "/all", g, target, model, false);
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
  const Options& o = lab.options();
  utl::Logger logger;
  const Design design = readDesign(o, logger);
  const pex::Model model = netsModel(lab, design);
  for (odb::dbNet* net : targetNets(o, design.block)) {
    const fsv::NetWindow window = netWindow(lab, design.block, net);
    const fsv::Geometry& g = window.geometry;
    const pex::NetIndex target = window.targets.front();
    std::vector<bool> supply(g.netCount(), false);
    for (int n = 0; n < g.netCount(); n++) {
      odb::dbNet* found = design.block->findNet(g.netName(n).c_str());
      supply[n] = found != nullptr && found->getSigType().isSupply();
    }
    auto build = [&](const bool merge) {
      fsv::Geometry f;
      std::vector<int> index(g.netCount(), -1);
      auto netOf = [&](const int n) {
        if (index[n] < 0) {
          index[n] = f.addNet(g.netName(n));
          if (g.grounded(n)) {
            f.setGrounded(index[n]);
          }
        }
        return index[n];
      };
      netOf(target);
      std::map<int, std::vector<fsv::Box>> boxes;
      for (int b = 0; b < static_cast<int>(g.boxes().size()); b++) {
        const int n = g.boxNet(b);
        if (n == target || supply[n]) {
          boxes[n].push_back(g.boxes()[b]);
        }
      }
      for (auto& [n, list] : boxes) {
        if (merge && n != target) {
          // Join pairs on the same z that share a side's extent and
          // overlap or touch along the other axis, or where one holds the
          // other, until none is left.
          for (bool joined = true; joined;) {
            joined = false;
            for (size_t i = 0; i < list.size() && !joined; i++) {
              for (size_t j = i + 1; j < list.size() && !joined; j++) {
                fsv::Box& a = list[i];
                const fsv::Box& c = list[j];
                if (a.lo[2] != c.lo[2] || a.hi[2] != c.hi[2]) {
                  continue;
                }
                bool inside = true;
                bool holds = true;
                for (int k = 0; k < 2; k++) {
                  inside = inside && c.lo[k] >= a.lo[k] && c.hi[k] <= a.hi[k];
                  holds = holds && a.lo[k] >= c.lo[k] && a.hi[k] <= c.hi[k];
                }
                bool along = false;
                for (int k = 0; k < 2 && !along; k++) {
                  const int q = 1 - k;
                  along = a.lo[q] == c.lo[q] && a.hi[q] == c.hi[q]
                          && c.lo[k] <= a.hi[k] && c.hi[k] >= a.lo[k];
                }
                if (inside || holds || along) {
                  for (int k = 0; k < 2; k++) {
                    a.lo[k] = std::min(a.lo[k], c.lo[k]);
                    a.hi[k] = std::max(a.hi[k], c.hi[k]);
                  }
                  list.erase(list.begin() + j);
                  joined = true;
                }
              }
            }
          }
        }
        for (const fsv::Box& b : list) {
          f.addBox(netOf(n), b);
        }
      }
      if (g.window()) {
        f.setWindow(*g.window());
      }
      return f;
    };
    // The power and ground nets with the signal nets' boxes on the
    // conductors `keep` accepts (vias of signal nets left out).
    std::vector<int> layer(g.boxes().size());
    std::set<int> own;
    std::set<int> present;
    for (int b = 0; b < static_cast<int>(g.boxes().size()); b++) {
      layer[b] = conductorIndex(lab, g.boxes()[b]);
      if (layer[b] >= 0) {
        present.insert(layer[b]);
        if (g.boxNet(b) == target) {
          own.insert(layer[b]);
        }
      }
    }
    auto withSignals = [&](const std::function<bool(int)>& keep) {
      fsv::Geometry f;
      std::vector<int> index(g.netCount(), -1);
      auto netOf = [&](const int n) {
        if (index[n] < 0) {
          index[n] = f.addNet(g.netName(n));
          if (g.grounded(n)) {
            f.setGrounded(index[n]);
          }
        }
        return index[n];
      };
      netOf(target);
      for (int b = 0; b < static_cast<int>(g.boxes().size()); b++) {
        const int n = g.boxNet(b);
        if (n == target || supply[n] || g.grounded(n)
            || (layer[b] >= 0 && keep(layer[b]))) {
          f.addBox(netOf(n), g.boxes()[b]);
        }
      }
      if (g.window()) {
        f.setWindow(*g.window());
      }
      return f;
    };
    auto near = [&](const int l, const int reach) {
      for (const int k : own) {
        if (std::abs(l - k) <= reach) {
          return true;
        }
      }
      return false;
    };
    const std::string name = net->getName();
    compareNet(lab, "e18", name + "/all", g, target, model, true);
    compareNet(lab, "e18", name + "/power", build(false), 0, model, true);
    compareNet(lab, "e18", name + "/merged", build(true), 0, model, true);
    // The signal wires added back a group at a time: on the net's own
    // conductors, on those and the next ones, and one conductor alone.
    compareNet(lab,
               "e18",
               name + "/own",
               withSignals([&](const int l) { return near(l, 0); }),
               0,
               model,
               true);
    compareNet(lab,
               "e18",
               name + "/next",
               withSignals([&](const int l) { return near(l, 1); }),
               0,
               model,
               true);
    const std::vector<pex::Layer> conductors = conductorsByHeight(lab);
    for (const int l : present) {
      compareNet(lab,
                 "e18",
                 name + "/only_" + lab.stack().name(conductors[l]),
                 withSignals([l](const int k) { return k == l; }),
                 0,
                 model,
                 true);
    }
    // Each power and ground net split into one net per conductor (its vias
    // as one more), so the solver reports the coupling to the rails and to
    // each strap layer apart: in the full window and with power alone.
    auto split = [&](const bool signals) {
      fsv::Geometry f;
      std::map<std::pair<int, int>, int> index;
      auto netOf = [&](const int n, const int l) {
        const std::pair<int, int> key{n, supply[n] ? l : -2};
        const auto it = index.find(key);
        if (it != index.end()) {
          return it->second;
        }
        std::string label = g.netName(n);
        if (supply[n]) {
          label += l >= 0 ? "@" + lab.stack().name(conductors[l]) : "@via";
        }
        const int k = f.addNet(label);
        if (g.grounded(n)) {
          f.setGrounded(k);
        }
        index[key] = k;
        return k;
      };
      netOf(target, -2);
      for (int b = 0; b < static_cast<int>(g.boxes().size()); b++) {
        const int n = g.boxNet(b);
        if (signals || n == target || supply[n] || g.grounded(n)) {
          f.addBox(netOf(n, layer[b]), g.boxes()[b]);
        }
      }
      if (g.window()) {
        f.setWindow(*g.window());
      }
      return f;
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
  const Options& o = lab.options();
  const fsv::Stack& stack = lab.stack();
  const fsv::Stack::ZExtent z = pex::layerExtent(stack, lab.layer());
  auto usable = [&](const std::string& l) {
    return !l.empty() && lab.conductor(l).bottom > 0 ? l : std::string();
  };
  const std::string lower = usable(lab.nearestBelow());
  const std::string upper = usable(lab.nearestAbove());
  const double w = lab.wmin();
  const std::vector<double> factors
      = o.smoke ? std::vector<double>{1}
                : std::vector<double>{0.25, 0.5, 1, 1.5, 2, 3, 4, 6, 8};
  std::vector<Context> ctxs{{"", ""}};
  if (!lower.empty()) {
    ctxs.push_back({lower, ""});
  }
  if (!upper.empty()) {
    ctxs.push_back({"", upper});
  }
  if (!lower.empty() && !upper.empty()) {
    ctxs.push_back({lower, upper});
  }
  for (const Context& ctx : trim(ctxs, o.smoke)) {
    double h = z.bottom;
    if (!ctx.below.empty()) {
      h = z.bottom - pex::layerExtent(stack, lab.layer(ctx.below)).top;
    }
    if (!ctx.above.empty()) {
      h = std::min(
          h, pex::layerExtent(stack, lab.layer(ctx.above)).bottom - z.top);
    }
    auto solve = [&](const double s) {
      pex::LateralPattern pattern;
      pattern.layer = lab.layer();
      pattern.width = w;
      pattern.left = s;
      pattern.right = s;
      pattern.below = lab.layer(ctx.below);
      pattern.above = lab.layer(ctx.above);
      pattern.extent = o.extent;
      const pex::LateralPattern::Section sec = pattern.build(stack);
      const fsv::CapRow row = lab.solve(sec.geometry, sec.wire, o.tol);
      double coupled = 0;
      for (const pex::NetIndex k : {sec.left, sec.right}) {
        if (k != pex::kNullNetIndex) {
          coupled += row.coupling(k);
        }
      }
      return std::tuple{row.total(), coupled, row.sigma[sec.wire]};
    };
    const double alone = std::get<0>(solve(-1));
    std::printf("# e19 %s: nearest plane %s µm, 10 smin = %s h\n",
                ctx.name().c_str(),
                fmt(h).c_str(),
                fmt(10 * lab.smin() / h).c_str());
    std::vector<std::pair<std::string, double>> spacings;
    for (const double f : factors) {
      if (f * h >= lab.smin()) {
        spacings.emplace_back(fmt(f) + "h", f * h);
      }
    }
    spacings.emplace_back("10smin", 10 * lab.smin());
    for (const auto& [tag, s] : spacings) {
      const auto [total, coupled, sigma] = solve(s);
      const std::string name = ctx.name() + " s=" + tag + "=" + fmt(s / h)
                               + "h=" + fmt(s / lab.smin()) + "smin";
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
  const Options& o = lab.options();
  const fsv::Stack& stack = lab.stack();
  const double w = lab.wmin();
  const double s = lab.smin();
  const std::vector<double> lengths
      = o.smoke ? std::vector<double>{1, 4}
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
  for (const Context& ctx : trim(contexts(lab, true), o.smoke)) {
    for (const auto& [kind, kind_name] : trim(kinds, o.smoke)) {
      const bool left = kind != Neighbors::kNone;
      const bool right = kind == Neighbors::kPast || kind == Neighbors::kFlush;
      pex::LateralPattern section;
      section.layer = lab.layer();
      section.width = w;
      section.left = left ? s : -1;
      section.right = right ? s : -1;
      section.below = lab.layer(ctx.below);
      section.above = lab.layer(ctx.above);
      section.extent = o.extent;
      const pex::LateralPattern::Section sec = section.build(stack);
      const double per_length
          = lab.solve(sec.geometry, sec.wire, o.tol / 3).total();
      std::vector<double> totals;
      for (const double length : lengths) {
        pex::EndPattern pattern;
        pattern.layer = lab.layer();
        pattern.width = w;
        pattern.length = length;
        pattern.below = lab.layer(ctx.below);
        pattern.above = lab.layer(ctx.above);
        pattern.extent = o.extent;
        pattern.margin = o.extent;
        const bool past
            = kind == Neighbors::kPast || kind == Neighbors::kOneSide;
        pattern.left_spacing = past ? s : -1;
        pattern.right_spacing = kind == Neighbors::kPast ? s : -1;
        pex::EndPattern::Wire wire = pattern.build(stack);
        pex::PatternBuilder builder(stack, std::move(wire.geometry));
        if (kind == Neighbors::kFlush) {
          const double x = w / 2 + s;
          builder.add(lab.layer(), builder.net("left"), -x - w, 0, -x, length);
          builder.add(lab.layer(), builder.net("right"), x, 0, x + w, length);
        }
        const fsv::CapRow row = lab.solve(builder.geometry(), wire.wire, o.tol);
        totals.push_back(row.total());
        lab.row("e20",
                ctx.name() + " " + kind_name + " L=" + fmt(length),
                "end_excess",
                (row.total() - per_length * length) / 2,
                row.sigma[wire.wire] / 2);
      }
      if (totals.size() >= 2) {
        const size_t n = totals.size();
        lab.row(
            "e20",
            ctx.name() + " " + kind_name,
            "slope",
            (totals[n - 1] - totals[n - 2]) / (lengths[n - 1] - lengths[n - 2]),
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
  for (const fsv::Stack::Via& v : lab.stack().vias()) {
    if (v.lower == lab.layer(lower) && v.upper == lab.layer(upper)) {
      return v.name;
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
  const Options& o = lab.options();
  std::vector<std::string> layers = o.layers;
  if (layers.empty()) {
    for (const std::string& l :
         {lab.nearestBelow(), o.layer, lab.nearestAbove()}) {
      if (!l.empty() && lab.conductor(l).bottom > 0) {
        layers.push_back(l);
      }
    }
  }
  const pex::Model model = buildModel(lab, layers);
  const std::string far = lab.above().size() > 1 ? lab.above()[1] : "";
  std::vector<Context> ctxs{{"", ""}, {"", far}};
  if (!lab.nearestBelow().empty() && !lab.nearestAbove().empty()) {
    ctxs.push_back({lab.nearestBelow(), lab.nearestAbove()});
  }
  const double w = lab.wmin();
  const double length = 4;
  for (const Context& ctx : trim(ctxs, o.smoke)) {
    const pex::LateralKey key{o.layer, ctx.below, ctx.above};
    for (const double sf : trim(std::vector<double>{1, 2, 4}, o.smoke)) {
      const double s = sf * lab.smin();
      for (const bool both : {true, false}) {
        pex::LateralPattern p;
        p.layer = lab.layer();
        p.width = w;
        p.left = s;
        p.right = both ? s : -1;
        p.below = lab.layer(ctx.below);
        p.above = lab.layer(ctx.above);
        p.extent = o.extent;
        const pex::LateralPattern::Section sec = p.build(lab.stack());
        const fsv::CapRow r2 = lab.solve(sec.geometry, sec.wire, o.tol / 3);
        auto c2 = [&](const pex::NetIndex k) {
          return k == pex::kNullNetIndex ? 0.0 : r2.coupling(k);
        };
        const double unit_lateral = c2(sec.left) + c2(sec.right);
        const double unit_planes = c2(sec.below) + c2(sec.above);
        Wire3D g = wire3D(lab, ctx, w, length, o.extent);
        const pex::NetIndex nb = g.builder.net("neighbors");
        const double x = (w / 2) + s;
        const double nw = lab.wmin();
        g.builder.add(
            lab.layer(), nb, -x - nw, -o.extent, -x, length + o.extent);
        if (both) {
          g.builder.add(
              lab.layer(), nb, x, -o.extent, x + nw, length + o.extent);
        }
        const fsv::CapRow r3 = lab.solve(g.builder.geometry(), g.wire, o.tol);
        auto c3 = [&](const pex::NetIndex k) {
          return k == pex::kNullNetIndex ? 0.0 : r3.coupling(k);
        };
        const pex::EndCap e = model.end(key, w, s, both ? s : -1, -1);
        const std::string name
            = ctx.name() + " s=" + fmt(sf) + "smin " + (both ? "both" : "one");
        lab.row("e16",
                name,
                "end_total",
                (r3.total() - (r2.total() * length)) / 2,
                r3.sigma[g.wire] / 2,
                e.total);
        lab.row("e16",
                name,
                "end_lateral",
                (c3(nb) - (unit_lateral * length)) / 2,
                r3.sigma[g.wire] / 2,
                e.left + e.right);
        lab.row("e16",
                name,
                "end_planes",
                (c3(g.below) + c3(g.above) - (unit_planes * length)) / 2,
                r3.sigma[g.wire] / 2,
                e.below + e.above);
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
  const Options& o = lab.options();
  const std::string m = o.layer;
  const std::string lower = lab.nearestBelow();
  const std::string upper = lab.nearestAbove();
  std::vector<std::string> layers = o.layers;
  if (layers.empty()) {
    for (const std::string& l : {lower, m, upper}) {
      if (!l.empty() && lab.conductor(l).bottom > 0) {
        layers.push_back(l);
      }
    }
  }
  const pex::Model model = buildModel(lab, layers);
  const std::string far = lab.above().size() > 1 ? lab.above()[1] : "";
  const std::string cut_up = upper.empty() ? "" : viaBetween(lab, m, upper);
  const std::string cut_down = lower.empty() ? "" : viaBetween(lab, lower, m);
  const double w = lab.wmin();
  const double s = lab.smin();
  const double length = 2;
  auto side = [&](const std::string& other) {
    return std::min(w, lab.conductor(other).min_width);
  };
  struct Case
  {
    std::string name;
    std::function<void(pex::PatternBuilder&, pex::NetIndex)> add;
    bool straight = false;  // nothing of the wire's net off its track
    bool below = false;     // the net reaches -y, where dense has a neighbor
  };
  std::vector<Case> cases;
  auto straight = [&](pex::PatternBuilder& b, const pex::NetIndex n) {
    b.add(lab.layer(m), n, 0, 0, length, w);
  };
  cases.push_back({"straight", straight, true});
  cases.push_back({"bend", [&](pex::PatternBuilder& b, const pex::NetIndex n) {
                     straight(b, n);
                     b.add(lab.layer(m), n, length - w, 0, length, length);
                   }});
  cases.push_back(
      {"bend_flush", [&](pex::PatternBuilder& b, const pex::NetIndex n) {
         straight(b, n);
         b.add(lab.layer(m), n, length - w, w, length, length);
       }});
  cases.push_back(
      {"tee", [&](pex::PatternBuilder& b, const pex::NetIndex n) {
         straight(b, n);
         b.add(lab.layer(m), n, (length - w) / 2, 0, (length + w) / 2, length);
       }});
  cases.push_back({"cross",
                   [&](pex::PatternBuilder& b, const pex::NetIndex n) {
                     straight(b, n);
                     b.add(lab.layer(m),
                           n,
                           (length - w) / 2,
                           (w - length) / 2,
                           (length + w) / 2,
                           (w + length) / 2);
                   },
                   false,
                   true});
  if (!cut_up.empty()) {
    cases.push_back(
        {"via_up", [&](pex::PatternBuilder& b, const pex::NetIndex n) {
           straight(b, n);
           const double c = side(upper);
           const double wu = lab.conductor(upper).min_width;
           const double y = (w - c) / 2;
           b.add(lab.layer(cut_up), n, length - c, y, length, y + c);
           b.add(lab.layer(upper),
                 n,
                 length - (c + wu) / 2,
                 -length / 2,
                 length - (c - wu) / 2,
                 length / 2);
         }});
  }
  if (!cut_down.empty()) {
    cases.push_back(
        {"via_down", [&](pex::PatternBuilder& b, const pex::NetIndex n) {
           straight(b, n);
           const double c = side(lower);
           const double wl = lab.conductor(lower).min_width;
           const double y = (w - c) / 2;
           b.add(lab.layer(cut_down), n, length - c, y, length, y + c);
           b.add(lab.layer(lower),
                 n,
                 length - (c + wl) / 2,
                 -length / 2,
                 length - (c - wl) / 2,
                 length / 2);
         }});
  }
  if (!cut_up.empty() && !cut_down.empty()) {
    cases.push_back(
        {"pad", [&](pex::PatternBuilder& b, const pex::NetIndex n) {
           // From the layer below along x through a pad on the layer to the
           // layer above along y.
           const double c = std::max(side(lower), side(upper));
           const double wl = lab.conductor(lower).min_width;
           const double wu = lab.conductor(upper).min_width;
           const double x = length;
           const double y = (w - c) / 2;
           b.add(lab.layer(lower), n, 0, (w - wl) / 2, x + c, (w + wl) / 2);
           b.add(lab.layer(cut_down), n, x, y, x + c, y + c);
           b.add(
               lab.layer(m), n, x - 0.06, y - 0.03, x + c + 0.06, y + c + 0.03);
           b.add(lab.layer(cut_up), n, x, y, x + c, y + c);
           b.add(lab.layer(upper),
                 n,
                 x + (c - wu) / 2,
                 -length / 2,
                 x + (c + wu) / 2,
                 length / 2);
         }});
  }
  // A wire of another net crossing the middle, from below and from above.
  for (const std::string& other : {lower, upper}) {
    if (other.empty()) {
      continue;
    }
    cases.push_back({"crossed_" + other,
                     [&, other](pex::PatternBuilder& b, const pex::NetIndex n) {
                       straight(b, n);
                       const double wc = lab.conductor(other).min_width;
                       b.add(lab.layer(other),
                             b.net("crossing"),
                             (length - wc) / 2,
                             -length,
                             (length + wc) / 2,
                             length);
                     },
                     true});
    // The crossing at the wire's end, of another net and of the wire's own
    // net, and the wire's own net crossing its middle.
    for (const bool own : {false, true}) {
      for (const bool at_end : {false, true}) {
        if (!own && !at_end) {
          continue;  // crossed_ above
        }
        cases.push_back({std::string(own ? "own" : "other")
                             + (at_end ? "_end_" : "_mid_") + other,
                         [&, other, own, at_end](pex::PatternBuilder& b,
                                                 const pex::NetIndex n) {
                           straight(b, n);
                           const double wc = lab.conductor(other).min_width;
                           const double x
                               = at_end ? length - (wc / 2) : length / 2;
                           b.add(lab.layer(other),
                                 own ? n : b.net("crossing"),
                                 x - (wc / 2),
                                 -length,
                                 x + (wc / 2),
                                 length);
                         },
                         false});
      }
    }
    // The own-net crossing's other wire as the target, the wire as
    // another net: the crossing then ends short of the target's fringe.
    cases.push_back({"flip_mid_" + other,
                     [&, other](pex::PatternBuilder& b, const pex::NetIndex n) {
                       b.add(lab.layer(m), b.net("crossing"), 0, 0, length, w);
                       const double wc = lab.conductor(other).min_width;
                       const double x = length / 2;
                       b.add(lab.layer(other),
                             n,
                             x - (wc / 2),
                             -length,
                             x + (wc / 2),
                             length);
                     },
                     false});
    // Three crossings of one net at four of their widths' pitch.
    cases.push_back({"crossed3_" + other,
                     [&, other](pex::PatternBuilder& b, const pex::NetIndex n) {
                       straight(b, n);
                       const double wc = lab.conductor(other).min_width;
                       for (const int k : {-1, 0, 1}) {
                         const double x = (length / 2) + (k * 4 * wc);
                         b.add(lab.layer(other),
                               b.net("crossing"),
                               x - (wc / 2),
                               -length,
                               x + (wc / 2),
                               length);
                       }
                     },
                     true});
  }
  // Short boxes at twice the minimum width, as a landing pad is.
  for (const double l : {1.0, 2.0, 4.0, 8.0}) {
    cases.push_back({"short_" + fmt(l) + "w",
                     [&, l](pex::PatternBuilder& b, const pex::NetIndex n) {
                       b.add(lab.layer(m), n, 0, 0, l * w, 2 * w);
                     }});
  }
  for (const double f : {1.0, 2.0, 4.0}) {
    cases.push_back({"facing_" + fmt(f) + "s",
                     [&, f](pex::PatternBuilder& b, const pex::NetIndex n) {
                       straight(b, n);
                       b.add(lab.layer(m),
                             b.net("facing"),
                             length + f * s,
                             0,
                             2 * length + f * s,
                             w);
                     },
                     true});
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
    for (const auto& [tag, lo, hi] : {std::tuple{"reach_lo_", 0.0, run},
                                      std::tuple{"reach_hi_", run, 0.0},
                                      std::tuple{"reach_both_", run, run}}) {
      cases.push_back(
          {tag + other,
           [&, other, lo, hi](pex::PatternBuilder& b, const pex::NetIndex n) {
             straight(b, n);
             const double wc = lab.conductor(other).min_width;
             b.add(lab.layer(other),
                   b.net("crossing"),
                   (length - wc) / 2,
                   -lo,
                   (length + wc) / 2,
                   w + hi);
           },
           true});
    }
  }
  for (const std::string context : {"open", "dense", "tight"}) {
    for (const Case& c : trim(cases, o.smoke)) {
      if ((context == "tight" && !c.straight)
          || (context != "open" && c.below)) {
        continue;
      }
      pex::PatternBuilder b(lab.stack());
      const pex::NetIndex n = b.net("wire");
      c.add(b, n);
      if (context == "tight") {
        b.add(lab.layer(m),
              b.net("neighbor_up"),
              -2,
              w + s,
              (2 * length) + 2,
              (2 * w) + s);
      }
      if (context != "open") {
        b.add(lab.layer(m), b.net("neighbor"), -2, -s - w, 2 * length + 2, -s);
        if (!far.empty()) {
          b.add(lab.layer(far),
                b.net("plane"),
                -2 - length,
                -2 - length,
                2 * length + 4,
                length + 2);
        }
      }
      const fsv::CapRow row = lab.solve(b.geometry(), n, o.tol);
      const pex::NetEstimate est
          = pex::estimate(b.geometry(), lab.stack(), model, n, o.reference);
      const std::string name = c.name + " " + context;
      lab.row("e15", name, "total", row.total(), row.sigma[n], est.total());
      for (pex::NetIndex k = 0; k < b.geometry().netCount(); k++) {
        if (k != n) {
          const auto it = est.couplings.find(k);
          lab.row("e15",
                  name,
                  "c:" + b.geometry().netName(k),
                  row.coupling(k),
                  row.sigma[k],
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
      for (const auto& [k, src] : est.sources) {
        std::printf("#     net %d by source:", static_cast<int>(k));
        for (const double v : src) {
          std::printf(" %.4f", v);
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
  const Options& o = lab.options();
  const std::string m = o.layer;
  const std::string below = lab.nearestBelow();
  const std::string up1 = lab.nearestAbove();
  const std::string up2 = lab.above().size() > 1 ? lab.above()[1] : "";
  if (below.empty() || up1.empty() || up2.empty()) {
    std::printf("# e17 needs a layer below and two above %s\n", m.c_str());
    return;
  }
  std::vector<std::string> layers = o.layers;
  if (layers.empty()) {
    layers = {below, m, up1, up2};
  }
  const pex::Model model = buildModel(lab, layers);
  const double w = lab.wmin();
  const double s = lab.smin();
  const double length = 10;
  const double margin = 3;
  const double rail_w = 3.5 * lab.conductor(below).min_width;
  const double rail_pitch = 20 * lab.conductor(below).min_width;
  const double strap_w = 5 * lab.conductor(up2).min_width;
  const double strap_y = w + (25 * w);
  const double cross_w = lab.conductor(up1).min_width;
  const double cross_pitch = cross_w / 0.4;
  const double y0 = -margin - s - w;
  const double y1 = strap_y + strap_w + margin;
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
      {"rails", {true, false, false, false}},
      {"strap", {false, true, false, false}},
      {"crossings", {false, false, true, false}},
      {"rails+strap", {true, true, false, false}},
      {"rails+crossings", {true, false, true, false}},
      {"strap+crossings", {false, true, true, false}},
      {"rails+strap+crossings", {true, true, true, false}},
      {"rails+strap neighbors", {true, true, false, true}},
      {"all neighbors", {true, true, true, true}},
  };
  // The strap with a plane below and with rails at other coverages: the
  // parallel-wire tables blend the plane's effect in by the cover's share.
  for (const double f : {1.0, 0.75, 0.5, 0.25, 0.1}) {
    cases.push_back(
        {"rails@" + fmt(f) + "+strap", {true, true, false, false, f}});
  }
  for (const auto& [name, parts] : trim(cases, o.smoke)) {
    pex::PatternBuilder b(lab.stack());
    const pex::NetIndex n = b.net("wire");
    b.add(lab.layer(m), n, 0, 0, length, w);
    if (parts.rails && parts.coverage >= 1) {
      b.add(
          lab.layer(below), b.net("rail_a"), -margin, y0, length + margin, y1);
    } else if (parts.rails) {
      const double pitch
          = parts.coverage > 0 ? rail_w / parts.coverage : rail_pitch;
      const pex::NetIndex nets[2] = {b.net("rail_a"), b.net("rail_b")};
      int k = 0;
      for (double x = -margin + (pitch / 2); x < length + margin;
           x += pitch, k++) {
        b.add(lab.layer(below), nets[k % 2], x, y0, x + rail_w, y1);
      }
    }
    if (parts.strap) {
      b.add(lab.layer(up2),
            b.net("strap"),
            -margin,
            strap_y,
            length + margin,
            strap_y + strap_w);
    }
    if (parts.crossings) {
      const pex::NetIndex nets[2] = {b.net("cross_a"), b.net("cross_b")};
      int k = 0;
      for (double x = -margin + (cross_pitch / 2); x < length + margin;
           x += cross_pitch, k++) {
        b.add(lab.layer(up1), nets[k % 2], x, y0, x + cross_w, y1);
      }
    }
    if (parts.neighbors) {
      b.add(lab.layer(m), b.net("left"), -margin, -s - w, length + margin, -s);
      b.add(lab.layer(m),
            b.net("right"),
            -margin,
            w + s,
            length + margin,
            w + s + w);
    }
    const fsv::CapRow row = lab.solve(b.geometry(), n, o.tol);
    const pex::NetEstimate est
        = pex::estimate(b.geometry(), lab.stack(), model, n, o.reference);
    double coupled = 0;
    for (pex::NetIndex k = 0; k < b.geometry().netCount(); k++) {
      if (k != n) {
        coupled += row.coupling(k);
      }
    }
    lab.row("e17", name, "total", row.total(), row.sigma[n], est.total());
    lab.row(
        "e17", name, "ground", row.total() - coupled, row.sigma[n], est.ground);
    for (pex::NetIndex k = 0; k < b.geometry().netCount(); k++) {
      if (k == n) {
        continue;
      }
      const auto it = est.couplings.find(k);
      lab.row("e17",
              name,
              "c:" + b.geometry().netName(k),
              row.coupling(k),
              row.sigma[k],
              it == est.couplings.end() ? 0 : it->second);
      printSourcesOf(est, k);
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
  const Options& o = lab.options();
  const double w = lab.wmin();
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
  for (const std::string& other : trim(others, o.smoke)) {
    const double omin = lab.conductor(other).min_width;
    // Alone, with neighbors on both sides, and with the far side open.
    for (const int variant : trim(std::vector<int>{0, 1, 2}, o.smoke)) {
      const bool neighbors = variant > 0;
      pex::DiagonalPattern pattern;
      pattern.layer = lab.layer();
      pattern.other = lab.layer(other);
      pattern.width = w;
      pattern.spacing = neighbors ? lab.smin() : -1;
      pattern.far_spacing = variant == 1 ? lab.smin() : -1;
      // The wire without the diagonal one.
      const pex::DiagonalPattern::Section base = pattern.build(lab.stack());
      const fsv::CapRow base_row
          = lab.solve(base.geometry, base.wire, o.tol / 3);
      for (const double wf : trim(std::vector<double>{1, 3, 10}, o.smoke)) {
        pattern.other_width = wf * omin;
        for (const double gap :
             trim(std::vector<double>{-w / 2, 0, 0.1, 0.2, 0.5, 1, 2, 4},
                  o.smoke,
                  2)) {
          pattern.gap = gap;
          const pex::DiagonalPattern::Section d = pattern.build(lab.stack());
          const fsv::CapRow row = lab.solve(d.geometry, d.wire, o.tol);
          const std::string name = other + " wd=" + fmt(wf)
                                   + "wmin gap=" + fmt(gap)
                                   + (variant == 1   ? " +neighbors"
                                      : variant == 2 ? " +neighbor near only"
                                                     : "");
          lab.row("e11",
                  name,
                  "diag/len",
                  row.coupling(d.diagonal),
                  row.sigma[d.diagonal]);
          lab.row("e11",
                  name,
                  "total/len",
                  row.total(),
                  row.sigma[d.wire],
                  base_row.total());
          if (neighbors) {
            lab.row("e11",
                    name,
                    "right/len",
                    row.coupling(d.right),
                    row.sigma[d.right],
                    base_row.coupling(base.right));
          }
        }
      }
    }
  }
}

bool wanted(const Options& o, const std::string& group)
{
  return std::find(o.groups.begin(), o.groups.end(), group) != o.groups.end();
}

}  // namespace

int main(int argc, char** argv)
{
  try {
    const Options o = parse(argc, argv);
    Lab lab(o);
    std::printf("# %s %s, tol %g, %d threads\n",
                lab.stack().technology().c_str(),
                o.layer.c_str(),
                o.tol,
                o.threads);
    std::printf("%-4s %-40s %-12s %12s %10s %12s %10s\n",
                "exp",
                "case",
                "quantity",
                "truth",
                "sigma",
                "model",
                "error");
    if (wanted(o, "e1")) {
      additivity(lab);
    }
    if (wanted(o, "e2")) {
      crossing(lab);
    }
    if (wanted(o, "e3")) {
      ends(lab);
    }
    if (wanted(o, "e4")) {
      lateral(lab);
    }
    if (wanted(o, "e5")) {
      vertical(lab);
    }
    if (wanted(o, "e6") || wanted(o, "e7")) {
      const pex::Model model = buildTables(lab);
      if (wanted(o, "e6")) {
        asymmetric(lab, model);
      }
      if (wanted(o, "e7")) {
        interpolation(lab, model);
      }
    }
    if (wanted(o, "e8")) {
      vias(lab);
    }
    if (wanted(o, "e9")) {
      nets(lab);
    }
    if (wanted(o, "e11")) {
      diagonal(lab);
    }
    if (wanted(o, "e12")) {
      farCovers(lab);
    }
    if (wanted(o, "e13")) {
      probedCovers(lab);
    }
    if (wanted(o, "e14")) {
      attribution(lab);
    }
    if (wanted(o, "e15")) {
      junctions(lab);
    }
    if (wanted(o, "e16")) {
      oneSided(lab);
    }
    if (wanted(o, "e17")) {
      denseContext(lab);
    }
    if (wanted(o, "e18")) {  // not among the default groups
      powerGrid(lab);
    }
    if (wanted(o, "e19")) {
      lateralReach(lab);
    }
    if (wanted(o, "e20")) {
      endLength(lab);
    }
    if (wanted(o, "e21")) {  // not among the default groups
      neighborEnds(lab);
    }
    if (wanted(o, "model")) {  // not among the default groups
      modelOnly(lab);
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return 0;
}

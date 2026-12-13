// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "Evaluator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "CoverMap.h"
#include "Model.h"
#include "Patterns.h"
#include "Surroundings.h"
#include "fsv/Geometry.h"
#include "fsv/Stack.h"
#include "odb/geom.h"

namespace pex {

double NetEstimate::total() const
{
  double sum = ground;
  for (const auto& [net, c] : couplings) {
    sum += c;
  }
  return sum;
}

LayerTables::LayerTables(const fsv::Stack& stack,
                         const Model& model,
                         const std::vector<fsv::Stack::Layer>& layers,
                         const std::vector<std::string>& names,
                         const int layer)
    : names_(names), layer_(layer), count_(static_cast<int>(names.size()))
{
  const int n = count_;
  const std::string& name = names[layer];
  auto nameOf = [&](const int i) { return i < 0 ? std::string() : names[i]; };
  auto indexOf = [&](const std::string& key) {
    if (key.empty()) {
      return -1;
    }
    const auto it = std::ranges::find(names, key);
    if (it == names.end()) {
      throw std::invalid_argument("pex: the model's layer " + key
                                  + " is not a conductor of the stack");
    }
    return static_cast<int>(it - names.begin());
  };
  auto lateralAt = [&](const int b, const int a) {
    return model.lateral(
        {.layer = name, .below = nameOf(b), .above = nameOf(a)});
  };
  std::vector<const LateralTable*> grids;
  auto gridOf = [&](const LateralTable* table) {
    if (table == nullptr) {
      return -1;
    }
    for (size_t g = 0; g < grids.size(); g++) {
      if (grids[g]->widths() == table->widths()
          && grids[g]->spacings() == table->spacings()) {
        return static_cast<int>(g);
      }
    }
    grids.push_back(table);
    return static_cast<int>(grids.size()) - 1;
  };
  const size_t pairs = static_cast<size_t>(n + 1) * (n + 1);
  lateral_.resize(pairs);
  end_.resize(pairs);
  for (int b = -1; b < n; b++) {
    for (int a = -1; a < n; a++) {
      Lateral l{.table = lateralAt(b, a), .below = b, .above = a};
      if (l.table == nullptr) {
        if (a >= 0 && lateralAt(b, -1) != nullptr) {
          l = {.table = lateralAt(b, -1), .below = b, .above = -1};
        } else if (b >= 0 && lateralAt(-1, a) != nullptr) {
          l = {.table = lateralAt(-1, a), .below = -1, .above = a};
        } else {
          l = {.table = lateralAt(-1, -1), .below = -1, .above = -1};
        }
      }
      l.grid = gridOf(l.table);
      lateral_[pair(b, a)] = l;
      const LateralKey end_key{
          .layer = name,
          .below = nameOf(l.below),
          .above = nameOf(l.above),
      };
      End e{.table = model.end(end_key), .below = l.below, .above = l.above};
      if (e.table == nullptr) {
        const LateralKey open{.layer = name, .below = "", .above = ""};
        e = {.table = model.end(open), .below = -1, .above = -1};
      }
      end_[pair(b, a)] = e;
    }
  }
  grid_count_ = static_cast<int>(grids.size());
  const CoverMap map(stack, model, layers[layer]);
  parts_.resize(n + 1);
  crossing_covers_.resize(n);
  crossing_.assign(pairs, nullptr);
  diagonal_.assign(pairs, nullptr);
  for (int c = -1; c < n; c++) {
    const fsv::Stack::Layer cover = c < 0 ? fsv::Stack::Layer() : layers[c];
    for (const CoverMap::Part& part : map.resolve(cover)) {
      parts_[c + 1].push_back(
          {.layer = indexOf(part.key), .weight = part.weight});
    }
    if (c < 0) {
      continue;
    }
    crossing_covers_[c] = map.crossingCover(cover);
    for (int o = -1; o < n; o++) {
      crossing_[pair(c, o)] = model.crossing(
          {.layer = name, .cover = crossing_covers_[c], .opposite = nameOf(o)});
      diagonal_[pair(c, o)] = model.diagonal(
          {.layer = name, .other = names[c], .opposite = nameOf(o)});
    }
  }
}

const LateralTable& LayerTables::lateralTable(const Lateral& lateral) const
{
  if (lateral.table == nullptr) {
    throw std::out_of_range(
        "no lateral table for layer " + names_[layer_] + " below "
        + (lateral.below < 0 ? std::string() : names_[lateral.below])
        + " above "
        + (lateral.above < 0 ? std::string() : names_[lateral.above]));
  }
  return *lateral.table;
}

const EndTable& LayerTables::endTable(const End& end) const
{
  if (end.table == nullptr) {
    throw std::out_of_range(
        "no end table for layer " + names_[layer_] + " below "
        + (end.below < 0 ? std::string() : names_[end.below]) + " above "
        + (end.above < 0 ? std::string() : names_[end.above]));
  }
  return *end.table;
}

const CrossingTable& LayerTables::crossingTable(const int cover) const
{
  const CrossingTable* table = crossing(cover);
  if (table == nullptr) {
    throw std::out_of_range("no crossing table for layer " + names_[layer_]
                            + " under or over " + crossing_covers_[cover]);
  }
  return *table;
}

namespace {

constexpr double kEps = 1e-9;  // for z extents in µm

// A box's extent along axis k (0: x, 1: y), in database units.
int lo(const EvalBox& b, const int k)
{
  return k == 0 ? b.rect.xMin() : b.rect.yMin();
}

int hi(const EvalBox& b, const int k)
{
  return k == 0 ? b.rect.xMax() : b.rect.yMax();
}

// What a wire looks up besides its boxes: the evaluator's tables and
// reaches.
struct Context
{
  const fsv::Stack& stack;
  const Model& model;
  const EvaluatorOptions& options;
  const std::vector<fsv::Stack::Layer>& layers;
  const std::vector<LayerTables>& tables;
  double dbu;  // per µm
  const std::vector<int>& lateral_reach;
  const std::vector<int>& crossing_reach;
  const std::vector<int>& facing_reach;
  const std::vector<std::vector<int>>& diagonal_reach;
};

struct Cover
{
  int layer = -1;
  double share = 0;            // of the total
  double cross = 0;            // of the plane's coupling
  std::map<int, double> nets;  // weight by box, summing to 1 when any
  // A box covering the piece: the span along the wire of the layer's runs
  // joined to it. Unbounded for crossings.
  int64_t reach0 = std::numeric_limits<int>::min();
  int64_t reach1 = std::numeric_limits<int>::max();
  // Behind crossings, a farther layer covering the piece: it, not open,
  // is what the rest of the piece sees.
  int rest = -1;
  std::map<int, double> rest_nets;
  int64_t rest_reach0 = 0;
  int64_t rest_reach1 = 0;
};

// Along the wire and across it, in database units.
struct Run
{
  int box;
  int a0;  // over the wire; the whole box when past an end
  int a1;
  int e0;  // the whole box
  int e1;
  // How far the box runs past the wire's two sides.
  int past_lo;
  int past_hi;
};

struct Lateral
{
  int box;
  int gap;
  // Over the wire, and as far past a line end of the box as the wire
  // sees the box run on.
  int a0;
  int a1;
};

// The span at an end of a wire over [a0, a1] over which the end's covers
// and neighbors are taken: a nanometer, within half the wire's length.
int spanAtEnd(const double dbu, const int a0, const int a1)
{
  const int nm = std::max(1, static_cast<int>(std::lround(dbu / 1000)));
  return std::max(1, std::min(nm, (a1 - a0) / 2));
}

// An end of a box along a wire beside it, as that wire sees it.
struct BoxEnd
{
  int x = 0;  // where the end lies along the wire
  // The box's net runs on past the end, so it is no end.
  bool continued = false;
  // The end face's extent across the wire, with what of the net joins the
  // box at the end without running on: a bend's other wire. That reaches
  // past the box's low or high side across the wire.
  int face = 0;
  bool joined_lo = false;
  bool joined_hi = false;
  // The gap to the nearest shape beyond the face (-1 for none) and the
  // share of the box's width that shape overlaps.
  int facing_gap = -1;
  double faced = 0;
  // The gap to the nearest shape beside the end on the box's other side
  // from the wire; -1 for none.
  int far_gap = -1;
};

// What an end `distance` along the wire from another end keeps of its
// reach `length` to the side: all of it far apart, none where the two
// meet. The crossing tables' kept share is the same law over a gap.
double keptBeside(const double length, const double distance)
{
  return length > 0 ? -std::expm1(-std::max(0.0, distance) / (2 * length)) : 1;
}

// A crossing table's kept amount `d` database units from a run's edge at
// neighbor spacings `left` and `right`.
struct KeptAt
{
  const CrossingTable* table = nullptr;
  int64_t d = 0;
  double left = 0;
  double right = 0;
  CrossingShare kept;
};

// A diagonal table's value at the arguments of a lookup.
struct DiagonalAt
{
  const DiagonalTable* table = nullptr;
  double width = 0;
  double gap = 0;
  double spacing = 0;
  double far = 0;
  DiagonalCap cap;
};

// The nearest of a layer's runs before a piece and after it (indices into
// the runs, -1 for none), and what each one's reach past the wire's sides
// keeps of its part over the piece once that is known: the same for
// every crossing table of the layer.
struct Flanks
{
  bool found = false;
  int before = -1;
  int after = -1;
  std::optional<CrossingShare> reach_before;
  std::optional<CrossingShare> reach_after;
};

// Two partial covers of one layer mixed, `b` by t: the shares, and the
// boxes by their part of the coupling.
Cover blend(const Cover& a, const Cover& b, const double t)
{
  Cover out = a;
  out.share = ((1 - t) * a.share) + (t * b.share);
  out.cross = ((1 - t) * a.cross) + (t * b.cross);
  out.nets.clear();
  for (const auto& [net, wt] : a.nets) {
    out.nets[net] += (1 - t) * a.cross * wt;
  }
  for (const auto& [net, wt] : b.nets) {
    out.nets[net] += t * b.cross * wt;
  }
  double sum = 0;
  for (const auto& [net, wt] : out.nets) {
    sum += wt;
  }
  for (auto& [net, wt] : out.nets) {
    wt = sum > 0 ? wt / sum : 0;
  }
  return out;
}

// A cover state of a piece: the tabulated layers below and above (-1:
// none).
struct State
{
  int below;
  int above;
};

// One wire of the target, along axis `a`, with what lies around it: the
// boxes `near` (indices into `boxes`, ascending) within its layer's reach.
// A piece's lateral table values summed over its cover states, per unit
// length. The plane couplings are per covered state, so they divide out
// the share of that side.
struct PieceCaps
{
  double total = 0;
  double left = 0;
  double right = 0;
  double plane_below = 0;
  double plane_above = 0;
  double rest_below = 0;  // to the farther cover in the other state
  double rest_above = 0;
  // The ground with one side's cover only.
  double ground_below_only = 0;
  double ground_above_only = 0;
};

// An end's table values summed over its cover states, the plane couplings
// per covered state as in PieceCaps.
struct EndCaps
{
  double total = 0;
  double left = 0;
  double right = 0;
  // The wire's couplings to the same neighbors per unit length there.
  double lateral_left = 0;
  double lateral_right = 0;
  double facing = 0;
  double plane_below = 0;
  double plane_above = 0;
  double rest_below = 0;
  double rest_above = 0;
};

class Wire
{
 public:
  Wire(const int self,
       const std::vector<EvalBox>& boxes,
       const std::vector<int>& near,
       const Context& context,
       std::vector<Contribution>& out,
       EvalCounts& counts,
       const int axis)
      : self_(self),
        shape_(boxes[self]),
        net_(shape_.net),
        boxes_(boxes),
        near_(near),
        stack_(context.stack),
        layers_(context.layers),
        options_(context.options),
        tables_(context.tables[shape_.layer]),
        dbu_(context.dbu),
        lateral_reach_(context.lateral_reach[shape_.layer]),
        crossing_reach_(context.crossing_reach[shape_.layer]),
        facing_reach_(context.facing_reach[shape_.layer]),
        diagonal_reach_(context.diagonal_reach[shape_.layer]),
        out_(out),
        counts_(counts),
        a_(axis),
        p_(1 - a_),
        a0_(lo(shape_, a_)),
        a1_(hi(shape_, a_)),
        p0_(lo(shape_, p_)),
        p1_(hi(shape_, p_)),
        w_(p1_ - p0_),
        w_um_(w_ / dbu_)
  {
    collect();
  }

  // Adds the wire's pieces and line ends.
  void estimate();

  // The corners where another wire of the net meets this one over [x0, x1]
  // along it: `inner` inner and `outer` outer corners, with the covers
  // there. The parts to the planes go to the covering nets as a line
  // end's do.
  void addCorners(int x0, int x1, int inner, int outer) const;

 private:
  // The span at an end over which its covers and neighbors are taken.
  int endSpan() const { return spanAtEnd(dbu_, a0_, a1_); }

  // Lateral candidates with their gap, cover runs by layer, and the cuts
  // where any of them starts or ends and changes what a piece looks up.
  void collect();

  // Keeps as cuts the candidates (where a box across the wire starts or
  // ends, and where the wire sees a neighbor beside it do so) across which
  // a piece's lookups change: the span a longer box of the net counts, the
  // nearest neighbor on a side, the nearest parallel wire on a nearby
  // layer, or a run of a layer that no nearer layer covers on both sides
  // of it. Elsewhere the pieces on either side see the same boxes.
  void pruneCuts(std::vector<int>& candidates);

  // Adds to `points` where the neighbors beside the wire start and end,
  // and leaves them ascending, each once, and inside the wire.
  void addNeighborEnds(std::vector<int>& points) const;

  // Each side's nearest neighbor over each elementary piece between the
  // sorted `points` inside the wire: an index into left_ and into right_,
  // -1 for none.
  std::array<std::vector<int>, 2> besideByPiece(
      const std::vector<int>& points) const;

  // Sets the pieces and their nearest neighbors from the neighbors' spans
  // as drawn, for extending them.
  void indexNeighbors();

  // The elementary piece starting at x among the sorted `candidates`
  // inside the wire (piece p runs from candidate p - 1 to candidate p),
  // or one past the last piece at the wire's end.
  int pieceAt(const std::vector<int>& candidates, int x) const;

  // Marks in `keep` the candidates where a run of a layer starts or ends
  // that no run of a layer between it and the wire covers across.
  void keepRunEdges(const std::vector<int>& candidates,
                    std::vector<bool>& keep) const;

  // Adds box i, across the wire, as a run of its layer over [a0, a1] along
  // the wire.
  void addRun(int i, int a0, int a1);

  // A box past an end of the wire: kept in `past_start` or `past_end` when
  // it is the nearest on its layer covering the wire's line there.
  void notePast(int i,
                std::map<int, int>& past_start,
                std::map<int, int>& past_end) const;

  // Whether a box of the net counts an overlap with this wire rather than
  // this wire: never a pin; between two wires the longer one, or the first
  // of two as long; when either is a pad (not twice as long as wide), the
  // wider one, then the longer, then the first.
  bool dominates(const int i) const
  {
    if (boxes_[i].pin) {
      return false;
    }
    const odb::Rect& s = boxes_[i].rect;
    const odb::Rect& w = shape_.rect;
    auto pad = [](const odb::Rect& r) {
      return r.maxDXDY() < 2 * int64_t{r.minDXDY()};
    };
    if ((pad(s) || pad(w)) && s.minDXDY() != w.minDXDY()) {
      return s.minDXDY() > w.minDXDY();
    }
    const int ls = s.maxDXDY();
    const int lw = w.maxDXDY();
    return ls > lw || (ls == lw && i < self_);
  }

  bool insideOther(const int x0, const int x1) const
  {
    for (const auto& [o0, o1] : inside_) {
      if (o0 <= x0 && o1 >= x1) {
        return true;
      }
    }
    return false;
  }

  // The nearest neighbor on a side over a piece.
  static const Lateral* nearest(const std::vector<Lateral>& side,
                                const int x0,
                                const int x1)
  {
    const Lateral* best = nullptr;
    for (const Lateral& l : side) {
      if (l.a0 <= x0 && l.a1 >= x1 && (best == nullptr || l.gap < best->gap)) {
        best = &l;
      }
    }
    return best;
  }

  // The same over a span of the wire, from the pieces when they are set:
  // a span within a piece has the piece's neighbors.
  const Lateral* nearestBeside(bool right_side, int x0, int x1) const;

  bool coveredOn(int layer, int x0, int x1) const;

  // The covers below and above a span, each side's crossings sharing as
  // they do with the other side's cover.
  std::pair<Cover, Cover> coversOn(int x0, int x1) const;

  // The cover on a side: the nearest layer with a run over the piece, or
  // else the layer whose crossings keep the largest share.
  // A side's crossings keep less where a cover on the other side pulls
  // the field to it: with `other`, the crossing table with a plane on that
  // cover's layer blends in by its share.
  // `sl` and `sr` are the span's neighbor spacings in µm (negative: none).
  Cover coverOn(bool below,
                int x0,
                int x1,
                double sl,
                double sr,
                const Cover* other = nullptr) const;

  // The share of a layer's crossings over a piece [x0, x1] that no run
  // covers: from the nearest run before and after, through the one-sided
  // shares integrated over the piece, each as much as the run reaches past
  // the wire's sides keeps (Model::crossingReach).
  // The crossing table is `table`, one of `layer`'s (LayerTables::crossing),
  // at the piece's neighbor spacings `left` and `right` in µm (negative:
  // none); the reach is that of `layer`'s table with no plane opposite.
  // `flanks` is the piece's on the layer, filled in as found.
  Cover partialCover(int layer,
                     const CrossingTable* table,
                     const std::vector<Run>& runs,
                     int x0,
                     int x1,
                     double left,
                     double right,
                     Flanks& flanks) const;

  // What a layer's runs `runs` give the span [x0, x1] with neighbor
  // spacings `sl` and `sr`: the run covering all of it (an index into
  // runs, or -1), else the partial cover of its crossings with no plane
  // opposite, and the runs that gives it, for the layer's other crossing
  // tables. Kept for the last span and spacings asked about.
  struct Scan
  {
    bool done = false;
    int full = -1;
    Cover plain;
    Flanks flanks;
  };
  Scan& scanOn(int layer,
               const std::vector<Run>& runs,
               int x0,
               int x1,
               double sl,
               double sr) const;

  // The cover of a run of `layer` over the whole span, which depends only
  // on the run (its index `k` in runs_): its reach joined with the layer's
  // runs touching it, and, when the joined runs only cross the wire, the
  // share a crossing keeps.
  const Cover& fullCover(int layer, size_t k) const;

  // The weighted cover states of a piece: (rest, 1 - share) and (layer,
  // share) on each side, where rest is open unless a farther layer covers
  // the piece behind crossings; the layers resolved onto the model's
  // tabulated covers. f gets the state's key, its weight, and whether each
  // side is covered by the nearer layer in it.
  template <class F>
  void forStates(const Cover& below, const Cover& above, F&& f) const;

  // The lateral blend over the cover states, the covers' couplings, and
  // the parallel wires on nearby layers beside the piece.
  void addPiece(int x0, int x1, const Cover& below, const Cover& above) const;

  // The lateral table l's result for the wire at gaps sl and sr.
  LateralCap lateralCap(const LayerTables::Lateral& l,
                        double sl,
                        double sr) const;
  // Where the gaps sl and sr fall on a crossing table's columns.
  CrossingSides sidesOn(const CrossingTable& table, double sl, double sr) const;
  PieceCaps pieceCaps(const Cover& below,
                      const Cover& above,
                      double sl,
                      double sr) const;

  // The nearest parallel wire on each nearby layer beside the piece, on
  // each side, where no run of that layer covers it, shielded by the
  // piece's neighbor on that side and on the other, and by covers on the
  // layers between. One of the net's own shields like any other but adds
  // no coupling. A cover on the piece's other side from the parallel wire
  // takes part of its coupling: the table with a plane on the nearest
  // cover there blends in by that cover's share, and what the parallel wire
  // takes from that plane comes off the coupling to the cover (`to_below`
  // or `to_above`, per unit length) as much as the cover keeps of the
  // plane's coupling.
  void addDiagonals(int x0,
                    int x1,
                    double sl,
                    double sr,
                    const Cover& below,
                    const Cover& above,
                    double ground_below_only,
                    double ground_above_only,
                    double& cl,
                    double& cr,
                    double& to_below,
                    double& to_above) const;

  // The part of the parallel wires on layer k that the layers between
  // leave open beside the piece: none where a box covers it, the
  // crossings' share otherwise.
  double openTo(int k, int x0, int x1, double sl, double sr) const;

  // The nearest wire on layer k on one side of the piece, over all of it
  // and within the diagonal table's gaps: its box (or -1) and gap.
  std::pair<int, int> nearestParallel(int k,
                                      int x0,
                                      int x1,
                                      bool right_side) const;

  // The diagonal table with the parallel wire on layer k on the wire's
  // right or left, the table with a plane on the `opposite` cover blending
  // in by its share.
  DiagonalCap diagonalCap(int k,
                          bool right_side,
                          double width,
                          double gap,
                          double spacing,
                          double far,
                          const Cover& opposite) const;
  // Model::diagonal, or `last` when it is the same lookup.
  static const DiagonalCap& diagonalAt(DiagonalAt& last,
                                       const DiagonalTable& table,
                                       double width,
                                       double gap,
                                       double spacing,
                                       double far);

  // A line end at x, unless something of the net on this layer touches
  // the end face (a wire continuing, or one meeting it at a corner); its
  // excess takes the end piece's cover states.
  void addEnd(int x, const Cover& below, const Cover& above) const;

  // Whether something of the net on this layer touches the end face at x:
  // a wire continuing, or a shape flush against a side over the end's last
  // width [e0, e1], which makes the end the outer corner of a bend. A pin
  // joins nothing: the end on it stays, as if the pin stood a spacing off.
  bool endJoined(int x, int e0, int e1) const;

  // The low (or high) end of box `box` of this layer along this wire.
  // Boxes past the wire's reaches are left out, so that the result
  // depends only on the boxes within radius().
  BoxEnd boxEnd(int box, bool at_lo) const;

  // A neighbor's line end beside the wire draws field from the wire past
  // the end, as if the neighbor ran on a little: by the length over which
  // the wire's coupling to it per unit length makes up the end's coupling
  // to the wire in the end tables, so that both nets see the same
  // coupling. Along that length the wire's pieces take the neighbor, and
  // with it the total and the parts to the covers and ground that go with
  // it. Another end nearby keeps the length shorter: a shape facing the
  // end across a gap, or the wire's own end. Extends the spans of the
  // other nets' neighbors so.
  void extendNeighbors();

  // How far the neighbor `n` on the left (or right) looks to run on past
  // the low (or high) end of its box, in database units; 0 where that is
  // no end, the wire does not run past it, or a nearer neighbor hides it.
  int extension(const Lateral& n, bool on_left, bool at_lo) const;

  // The end at x where the net turns to one side: no end of the wire, but
  // a neighbor that runs past it on the other side takes the wire as
  // ending there, as wide as what joins it (see extendNeighbors). The same
  // part of the end tables couples to that neighbor, out of the ground,
  // so that both nets see the same coupling; with it what the wire couples
  // to the neighbor along the corner, where a longer box of the net counts
  // the wire.
  void addBendEnd(int x, const Cover& below, const Cover& above) const;

  // What a neighbor at the end at x keeps of its part of the end's
  // coupling, `coupling`, where the wire's coupling to it per unit length
  // is `per_length`: less when the neighbor itself ends a little past the
  // end, none when the two end together.
  double keptAtEnd(const Lateral& n,
                   int x,
                   double coupling,
                   double per_length) const;

  // The nearest shape on the layer beyond the end face at x, over the part
  // of the face it overlaps: its box (or -1) and gap.
  std::pair<int, int> facingAt(int x) const;

  EndCaps endCaps(const Cover& below,
                  const Cover& above,
                  const Lateral* l,
                  const Lateral* r,
                  double faced,
                  int gap) const;

  // The end with the neighbors at it, blended over the facing wire's
  // presence, but for the neighbors' parts, which are those with nothing
  // facing the end: addEnd shortens them as a neighbor's extension is. The
  // tables' neighbors run past the end; one that ends where the wire does or a
  // little past takes their end too, which the field solver puts 15-18% above
  // its own but below the end with no neighbor.
  EndCap endCap(const EndTable& table,
                const Lateral* l,
                const Lateral* r,
                double faced,
                int gap) const;

  // The tables' planes run on past the end. A cover stopping short of
  // that takes a part as far as it reaches past the end face at x, against
  // its distance from the wire.
  double reachPast(int x,
                   int layer,
                   int64_t reach0,
                   int64_t reach1,
                   bool is_below) const;

  // Couplings of `value`, weighted by share, to each box in `nets` of
  // another net.
  void coupleNets(const std::map<int, double>& nets,
                  Source source,
                  double value) const;

  // A coupling of the current part to box `other`.
  void couple(const int other, const Source source, const double value) const
  {
    out_.push_back({
        .box = self_,
        .other = other,
        .source = source,
        .ground = Ground::kPiece,
        .value = value,
        .at = at_,
    });
  }

  void ground(const Ground kind, const double value) const
  {
    out_.push_back({
        .box = self_,
        .other = -1,
        .source = Source::kLateral,
        .ground = kind,
        .value = value,
        .at = at_,
    });
  }

  const int self_;
  const EvalBox& shape_;
  const NetIndex net_;
  const std::vector<EvalBox>& boxes_;
  const std::vector<int>& near_;
  const fsv::Stack& stack_;
  const std::vector<fsv::Stack::Layer>& layers_;
  const EvaluatorOptions& options_;
  const LayerTables& tables_;
  const double dbu_;  // per µm
  const int lateral_reach_;
  const int crossing_reach_;
  const int facing_reach_;
  const std::vector<int>& diagonal_reach_;
  std::vector<Contribution>& out_;
  EvalCounts& counts_;
  // Where along the wire the part being added lies.
  mutable double at_ = 0;
  // The axes along and across the wire, and its extent, in database units.
  const int a_;
  const int p_;
  const int a0_;
  const int a1_;
  const int p0_;
  const int p1_;
  const int w_;
  const double w_um_;
  std::vector<Lateral> left_;
  std::vector<Lateral> right_;
  // Of near_, in its order: the other boxes of the wire's layer, and the
  // boxes of its net on other layers.
  std::vector<int> same_layer_;
  std::vector<int> net_other_layers_;
  // Whether the net runs on past the wire's low and high end.
  bool continued_lo_ = false;
  bool continued_hi_ = false;
  std::map<int, std::vector<Run>> runs_;  // covers by layer
  // By layer, the boxes beside the wire within the diagonal table's gaps
  // on one side or the other, in the order of near_.
  std::map<int, std::vector<int>> parallels_;
  // Spans along the wire that a longer box of the net counts.
  std::vector<std::pair<int, int>> inside_;
  // The wire's ends and the cuts between them, ascending, and each
  // piece's nearest neighbor on the left and on the right (an index into
  // left_ or right_, -1 for none): where the neighbors as drawn start and
  // end while they are extended, then the cuts chosen. Empty in between.
  std::vector<int> cuts_;
  std::array<std::vector<int>, 2> beside_;
  // The lateral lookups at the last piece's gaps, which most pieces
  // share with the one before: the place on each of the layer's lateral
  // grids, by grid, and each table's result.
  struct LateralLookups
  {
    double sl = std::numeric_limits<double>::quiet_NaN();
    double sr = std::numeric_limits<double>::quiet_NaN();
    std::vector<std::optional<LateralPoint>> points;
    std::vector<std::pair<const LateralTable*, LateralCap>> caps;
  };
  mutable LateralLookups lateral_lookups_;
  // The same for the crossing tables: where the last piece's gaps fall on
  // each table's columns.
  struct CrossingLookups
  {
    double sl = std::numeric_limits<double>::quiet_NaN();
    double sr = std::numeric_limits<double>::quiet_NaN();
    std::vector<std::pair<const CrossingTable*, CrossingSides>> sides;
  };
  mutable CrossingLookups crossing_lookups_;
  // The kept amounts last found at a piece's edge toward the next piece,
  // from the run before the piece and from the one after: by layer, for
  // its table with no plane opposite and then for one with.
  mutable std::vector<std::array<KeptAt, 2>> kept_at_;
  // The last diagonal lookups, which most pieces repeat from the one
  // before: by layer and side, for the layer's table with no plane
  // opposite and then for one with.
  mutable std::vector<DiagonalAt> diagonal_at_;
  // scanOn's span and gaps to the neighbors, with its scans by layer, and
  // fullCover's by layer and run.
  mutable std::tuple<int, int, double, double> scan_key_{0, 0, 0, 0};
  mutable std::vector<Scan> scans_;
  mutable std::map<int, std::vector<std::optional<Cover>>> full_;
};

void Wire::estimate()
{
  const std::vector<int>& edges = cuts_;
  for (size_t i = 0; i + 1 < edges.size(); i++) {
    if (insideOther(edges[i], edges[i + 1])) {
      continue;
    }
    counts_.pieces++;
    const auto [below, above] = coversOn(edges[i], edges[i + 1]);
    addPiece(edges[i], edges[i + 1], below, above);
  }
  // An end takes the covers at the end itself, crossings by their share
  // there rather than over the end piece.
  const int d = endSpan();
  const auto [start_below, start_above] = coversOn(a0_, a0_ + d);
  addEnd(a0_, start_below, start_above);
  const auto [end_below, end_above] = coversOn(a1_ - d, a1_);
  addEnd(a1_, end_below, end_above);
}

void Wire::addCorners(const int x0,
                      const int x1,
                      const int inner,
                      const int outer) const
{
  at_ = (x0 + x1) / 2.0;
  const auto [below, above] = coversOn(x0, x1);
  double total = 0;
  double plane_below = 0;
  double plane_above = 0;
  double rest_below = 0;
  double rest_above = 0;
  forStates(
      below,
      above,
      [&](const State& state, const double weight, const bool b, const bool t) {
        const Corners c = Model::corners(
            tables_.endTable(tables_.end(state.below, state.above)), w_um_);
        const double to_total
            = (inner * c.inner.total) + (outer * c.outer.total);
        const double to_below
            = (inner * c.inner.below) + (outer * c.outer.below);
        const double to_above
            = (inner * c.inner.above) + (outer * c.outer.above);
        total += weight * to_total;
        if (b) {
          plane_below += weight / below.share * to_below;
        } else {
          rest_below += weight * to_below;
        }
        if (t) {
          plane_above += weight / above.share * to_above;
        } else {
          rest_above += weight * to_above;
        }
      });
  const double to_below = below.cross * plane_below;
  const double to_above = above.cross * plane_above;
  ground(Ground::kEnd, total - to_below - to_above - rest_below - rest_above);
  for (const auto& [box, share] : below.rest_nets) {
    if (boxes_[box].net != net_) {
      couple(box, Source::kEndRest, rest_below * share);
    }
  }
  for (const auto& [box, share] : above.rest_nets) {
    if (boxes_[box].net != net_) {
      couple(box, Source::kEndRest, rest_above * share);
    }
  }
  for (const auto& [box, share] : below.nets) {
    if (boxes_[box].net != net_) {
      couple(box, Source::kEndCover, to_below * share);
    }
  }
  for (const auto& [box, share] : above.nets) {
    if (boxes_[box].net != net_) {
      couple(box, Source::kEndCover, to_above * share);
    }
  }
}

void Wire::collect()
{
  std::vector<int> candidates;
  // On each other layer, the nearest box covering the wire's line past
  // each end: the end pieces and the ends take a share of it.
  // Boxes past the layer's reaches change no lookup and are skipped, so
  // that the result depends only on the boxes within radius().
  std::map<int, int> past_start;
  std::map<int, int> past_end;
  for (const int i : near_) {
    if (i == self_) {
      continue;
    }
    const EvalBox& s = boxes_[i];
    if (s.layer == shape_.layer) {
      same_layer_.push_back(i);
    } else if (s.net == net_) {
      net_other_layers_.push_back(i);
    }
    const int o0 = std::max(a0_, lo(s, a_));
    const int o1 = std::min(a1_, hi(s, a_));
    if (o1 <= o0) {
      notePast(i, past_start, past_end);
      continue;
    }
    if (s.layer == shape_.layer) {
      if (hi(s, p_) <= p0_) {
        if (p0_ - hi(s, p_) > lateral_reach_) {
          continue;
        }
        left_.push_back({
            .box = i,
            .gap = p0_ - hi(s, p_),
            .a0 = o0,
            .a1 = o1,
        });
        continue;  // cut where the wire sees it end
      }
      if (lo(s, p_) >= p1_) {
        if (lo(s, p_) - p1_ > lateral_reach_) {
          continue;
        }
        right_.push_back({
            .box = i,
            .gap = lo(s, p_) - p1_,
            .a0 = o0,
            .a1 = o1,
        });
        continue;
      }
      if (s.net != shape_.net || lo(s, p_) > p0_ || hi(s, p_) < p1_
          || !dominates(i)) {
        continue;  // overlapping on the same layer: a junction
      }
      // A box of the net across the wire's whole width that counts the
      // overlap.
      inside_.emplace_back(o0, o1);
    } else if (s.layer >= 0) {
      if (std::abs(s.layer - shape_.layer) <= options_.diagonal_depth
          && std::max(lo(s, p_) - p1_, p0_ - hi(s, p_))
                 <= diagonal_reach_[s.layer]) {
        parallels_[s.layer].push_back(i);
      }
      const int overlap = std::min(p1_, hi(s, p_)) - std::max(p0_, lo(s, p_));
      if (overlap < options_.cover_overlap * w_) {
        // Beside the wire: a diagonal candidate on a nearby layer, within
        // its table's gaps.
        if (std::abs(s.layer - shape_.layer) > options_.diagonal_depth
            || std::max(lo(s, p_) - p1_, p0_ - hi(s, p_))
                   > diagonal_reach_[s.layer]) {
          continue;
        }
      } else {
        addRun(i, o0, o1);
      }
    } else {
      continue;
    }
    candidates.push_back(o0);
    candidates.push_back(o1);
  }
  for (const auto* past : {&past_start, &past_end}) {
    for (const auto& [layer, i] : *past) {
      addRun(i, lo(boxes_[i], a_), hi(boxes_[i], a_));
    }
  }
  indexNeighbors();
  extendNeighbors();
  pruneCuts(candidates);
}

void Wire::addRun(const int i, const int a0, const int a1)
{
  const EvalBox& s = boxes_[i];
  runs_[s.layer].push_back({
      .box = i,
      .a0 = a0,
      .a1 = a1,
      .e0 = lo(s, a_),
      .e1 = hi(s, a_),
      .past_lo = p0_ - lo(s, p_),
      .past_hi = hi(s, p_) - p1_,
  });
}

namespace {

// Boxes beside a wire over its elementary pieces [from, to), at a gap.
struct PieceSpan
{
  int from;
  int to;
  int gap;
};

// The nearest span over each of `pieces` elementary pieces: the one of
// least gap over it, the first of those in order, as Wire::nearest and
// Wire::nearestParallel choose; -1 where there is none.
class NearestSpans
{
 public:
  const std::vector<int>& find(const std::vector<PieceSpan>& spans,
                               const int pieces)
  {
    order_.clear();
    for (int q = 0; std::cmp_less(q, spans.size()); q++) {
      if (spans[q].from < spans[q].to) {
        order_.push_back(q);
      }
    }
    std::ranges::sort(order_, [&](const int a, const int b) {
      return std::pair{spans[a].gap, a} < std::pair{spans[b].gap, b};
    });
    nearest_.assign(pieces, -1);
    // The first piece at or after each that no span has taken yet.
    open_.resize(pieces + 1);
    std::iota(open_.begin(), open_.end(), 0);
    for (const int q : order_) {
      for (int p = firstOpen(spans[q].from); p < spans[q].to;
           p = firstOpen(p + 1)) {
        nearest_[p] = q;
        open_[p] = p + 1;
      }
    }
    return nearest_;
  }

 private:
  int firstOpen(int p)
  {
    int end = p;
    while (open_[end] != end) {
      end = open_[end];
    }
    while (open_[p] != end) {
      p = std::exchange(open_[p], end);
    }
    return end;
  }

  std::vector<int> order_;
  std::vector<int> open_;
  std::vector<int> nearest_;
};

// Marks keep[p - 1] for each piece p > 0 whose nearest span differs from
// piece p - 1's.
void markChanges(const std::vector<int>& nearest, std::vector<bool>& keep)
{
  for (size_t p = 1; p < nearest.size(); p++) {
    if (nearest[p] != nearest[p - 1]) {
      keep[p - 1] = true;
    }
  }
}

}  // namespace

int Wire::pieceAt(const std::vector<int>& candidates, const int x) const
{
  if (x >= a1_) {
    return static_cast<int>(candidates.size()) + 1;
  }
  return static_cast<int>(std::ranges::upper_bound(candidates, x)
                          - candidates.begin());
}

void Wire::addNeighborEnds(std::vector<int>& points) const
{
  for (const std::vector<Lateral>* side : {&left_, &right_}) {
    for (const Lateral& n : *side) {
      points.push_back(n.a0);
      points.push_back(n.a1);
    }
  }
  std::ranges::sort(points);
  const auto [first, last] = std::ranges::unique(points);
  points.erase(first, last);
  std::erase_if(points, [&](const int x) { return x <= a0_ || x >= a1_; });
}

std::array<std::vector<int>, 2> Wire::besideByPiece(
    const std::vector<int>& points) const
{
  const int pieces = static_cast<int>(points.size()) + 1;
  std::array<std::vector<int>, 2> beside;
  std::vector<PieceSpan> spans;
  NearestSpans nearest;
  for (const bool right_side : {false, true}) {
    spans.clear();
    for (const Lateral& l : right_side ? right_ : left_) {
      spans.push_back({
          .from = pieceAt(points, l.a0),
          .to = pieceAt(points, l.a1),
          .gap = l.gap,
      });
    }
    beside[right_side ? 1 : 0] = nearest.find(spans, pieces);
  }
  return beside;
}

void Wire::indexNeighbors()
{
  std::vector<int> points;
  addNeighborEnds(points);
  beside_ = besideByPiece(points);
  cuts_.assign(1, a0_);
  cuts_.insert(cuts_.end(), points.begin(), points.end());
  cuts_.push_back(a1_);
}

void Wire::pruneCuts(std::vector<int>& candidates)
{
  addNeighborEnds(candidates);
  const int pieces = static_cast<int>(candidates.size()) + 1;
  std::vector<bool> keep(candidates.size(), false);
  const std::array<std::vector<int>, 2> beside = besideByPiece(candidates);
  markChanges(beside[0], keep);
  markChanges(beside[1], keep);
  std::vector<PieceSpan> spans;
  NearestSpans nearest;
  for (const auto& [k, boxes] : parallels_) {
    for (const bool right_side : {false, true}) {
      spans.clear();
      for (const int b : boxes) {
        const EvalBox& s = boxes_[b];
        const int gap = right_side ? lo(s, p_) - p1_ : p0_ - hi(s, p_);
        // Out of the table's gaps: never nearest, kept for the order.
        if (2 * int64_t{gap} < -w_ || gap > diagonal_reach_[k]) {
          spans.push_back({.from = 0, .to = 0, .gap = 0});
          continue;
        }
        spans.push_back({
            .from = pieceAt(candidates, std::max(a0_, lo(s, a_))),
            .to = pieceAt(candidates, std::min(a1_, hi(s, a_))),
            .gap = gap,
        });
      }
      markChanges(nearest.find(spans, pieces), keep);
    }
  }
  for (const auto& [o0, o1] : inside_) {
    for (const int x : {o0, o1}) {
      const auto it = std::ranges::lower_bound(candidates, x);
      if (it != candidates.end() && *it == x) {
        keep[it - candidates.begin()] = true;
      }
    }
  }
  keepRunEdges(candidates, keep);
  // A piece between cuts has the neighbors of its first elementary piece.
  cuts_ = {a0_};
  beside_ = {{{beside[0][0]}, {beside[1][0]}}};
  for (size_t c = 0; c < candidates.size(); c++) {
    if (keep[c]) {
      cuts_.push_back(candidates[c]);
      beside_[0].push_back(beside[0][c + 1]);
      beside_[1].push_back(beside[1][c + 1]);
    }
  }
  cuts_.push_back(a1_);
}

const Lateral* Wire::nearestBeside(const bool right_side,
                                   const int x0,
                                   const int x1) const
{
  const std::vector<Lateral>& side = right_side ? right_ : left_;
  if (x0 < x1 && !cuts_.empty()) {
    const auto after = std::ranges::upper_bound(cuts_, x0);
    if (after != cuts_.begin() && after != cuts_.end() && x1 <= *after) {
      const int n = beside_[right_side ? 1 : 0][after - cuts_.begin() - 1];
      return n < 0 ? nullptr : &side[n];
    }
  }
  return nearest(side, x0, x1);
}

void Wire::keepRunEdges(const std::vector<int>& candidates,
                        std::vector<bool>& keep) const
{
  // Per layer, the runs over each piece, those ending at each bound (piece
  // p starts at bound p), and whether a run starts or ends there.
  const int pieces = static_cast<int>(candidates.size()) + 1;
  const int n = static_cast<int>(layers_.size());
  std::vector<std::vector<int>> over(n);
  std::vector<std::vector<int>> ending(n);
  std::vector<std::vector<bool>> edge(n);
  for (const auto& [layer, runs] : runs_) {
    std::vector<int> diff(pieces + 1, 0);
    ending[layer].assign(pieces + 1, 0);
    edge[layer].assign(pieces + 1, false);
    for (const Run& r : runs) {
      if (r.a1 <= a0_ || r.a0 >= a1_) {
        continue;
      }
      const int from = pieceAt(candidates, r.a0);
      const int to = pieceAt(candidates, r.a1);
      diff[from]++;
      diff[to]--;
      ending[layer][to]++;
      edge[layer][from] = true;
      edge[layer][to] = true;
    }
    over[layer].assign(pieces, 0);
    int count = 0;
    for (int p = 0; p < pieces; p++) {
      count += diff[p];
      over[layer][p] = count;
    }
  }
  for (size_t c = 0; c < candidates.size(); c++) {
    // Candidate c is bound c + 1, between pieces c and c + 1; a run of a
    // layer between covering both shields it.
    const int b = static_cast<int>(c) + 1;
    for (const auto& [layer, runs] : runs_) {
      if (keep[c] || !edge[layer][b]) {
        continue;
      }
      const int step = layer < shape_.layer ? -1 : 1;
      bool shielded = false;
      for (int j = shape_.layer + step; j != layer && !shielded; j += step) {
        shielded = !over[j].empty() && over[j][c] - ending[j][b] > 0;
      }
      keep[c] = !shielded;
    }
  }
}

void Wire::notePast(const int i,
                    std::map<int, int>& past_start,
                    std::map<int, int>& past_end) const
{
  const EvalBox& s = boxes_[i];
  const int overlap = std::min(p1_, hi(s, p_)) - std::max(p0_, lo(s, p_));
  if (s.layer < 0 || s.layer == shape_.layer
      || overlap < options_.cover_overlap * w_) {
    return;
  }
  if (hi(s, a_) <= a0_ && a0_ - hi(s, a_) <= crossing_reach_) {
    auto [it, fresh] = past_start.try_emplace(s.layer, i);
    if (!fresh && hi(s, a_) > hi(boxes_[it->second], a_)) {
      it->second = i;
    }
  } else if (lo(s, a_) >= a1_ && lo(s, a_) - a1_ <= crossing_reach_) {
    auto [it, fresh] = past_end.try_emplace(s.layer, i);
    if (!fresh && lo(s, a_) < lo(boxes_[it->second], a_)) {
      it->second = i;
    }
  }
}

bool Wire::coveredOn(const int layer, const int x0, const int x1) const
{
  const auto it = runs_.find(layer);
  if (it == runs_.end()) {
    return false;
  }
  for (const Run& r : it->second) {
    if (r.a0 <= x0 && r.a1 >= x1) {
      return true;
    }
  }
  return false;
}

std::pair<Cover, Cover> Wire::coversOn(const int x0, const int x1) const
{
  // The neighbors over the span, which hold the crossings' reach.
  const Lateral* l = nearestBeside(false, x0, x1);
  const Lateral* r = nearestBeside(true, x0, x1);
  const double sl = l == nullptr ? -1 : l->gap / dbu_;
  const double sr = r == nullptr ? -1 : r->gap / dbu_;
  const Cover below = coverOn(true, x0, x1, sl, sr);
  const Cover above = coverOn(false, x0, x1, sl, sr);
  return {coverOn(true, x0, x1, sl, sr, &above),
          coverOn(false, x0, x1, sl, sr, &below)};
}

Cover Wire::partialCover(const int layer,
                         const CrossingTable* table,
                         const std::vector<Run>& runs,
                         const int x0,
                         const int x1,
                         const double left,
                         const double right,
                         Flanks& flanks) const
{
  Cover cover;
  cover.layer = layer;
  if (table == nullptr) {
    return cover;
  }
  if (!flanks.found) {
    flanks.found = true;
    for (int k = 0; std::cmp_less(k, runs.size()); k++) {
      const Run& r = runs[k];
      if (r.a1 <= x0 && (flanks.before < 0 || r.a1 > runs[flanks.before].a1)) {
        flanks.before = k;
      }
      if (r.a0 >= x1 && (flanks.after < 0 || r.a0 < runs[flanks.after].a0)) {
        flanks.after = k;
      }
    }
  }
  const double len = (x1 - x0) / dbu_;
  double total = 0;
  double cross = 0;
  const CrossingSides sides = sidesOn(*table, left, right);
  const CrossingTable& plain = tables_.crossingTable(layer);
  // The kept amount at the edge the piece shares with the next one is
  // found once: at its far edge from a run before, its near edge from one
  // after.
  if (kept_at_.empty()) {
    kept_at_.resize(2 * layers_.size());
  }
  std::array<KeptAt, 2>& edges
      = kept_at_[(2 * layer) + (table == &plain ? 0 : 1)];
  auto kept = [&](const int64_t d, KeptAt& edge, const bool shared) {
    if (edge.table == table && edge.d == d && edge.left == left
        && edge.right == right) {
      return edge.kept;
    }
    const CrossingShare k = Model::crossingKept(*table, d / dbu_, sides);
    if (shared) {
      edge = {.table = table, .d = d, .left = left, .right = right, .kept = k};
    }
    return k;
  };
  // The one-sided share integrated from a crossing's edge over [near, far]
  // (both at least 0), as much as the crossing's reach keeps.
  auto add = [&](const Run& r,
                 const int64_t near,
                 const int64_t far,
                 const bool before,
                 std::optional<CrossingShare>& reach) {
    KeptAt& edge = edges[before ? 0 : 1];
    // The edge shared with the last piece first, before this piece's
    // takes its place.
    const CrossingShare last = kept(before ? near : far, edge, false);
    const CrossingShare next = kept(before ? far : near, edge, true);
    const CrossingShare& k0 = before ? last : next;
    const CrossingShare& k1 = before ? next : last;
    if (!reach.has_value()) {
      // The reach's kept amounts are the plain table's, found above for it.
      reach = table == &plain ? Model::crossingReachKept(plain,
                                                         near / dbu_,
                                                         far / dbu_,
                                                         r.past_lo / dbu_,
                                                         r.past_hi / dbu_,
                                                         k0,
                                                         k1)
                              : Model::crossingReach(plain,
                                                     plain,
                                                     near / dbu_,
                                                     far / dbu_,
                                                     r.past_lo / dbu_,
                                                     r.past_hi / dbu_,
                                                     left,
                                                     right);
    }
    const CrossingShare& f = reach.value();
    const double c = f.cross * (k1.cross - k0.cross);
    total += f.total * (k1.total - k0.total);
    cross += c;
    cover.nets[r.box] += c;
  };
  if (flanks.before >= 0) {
    const Run& before = runs[flanks.before];
    add(before, x0 - before.a1, x1 - before.a1, true, flanks.reach_before);
  }
  if (flanks.after >= 0) {
    const Run& after = runs[flanks.after];
    add(after, after.a0 - x1, after.a0 - x0, false, flanks.reach_after);
  }
  cover.share = total / (2 * len);
  cover.cross = cross / (2 * len);
  double sum = 0;
  for (const auto& [net, wt] : cover.nets) {
    sum += wt;
  }
  if (sum > 0) {
    for (auto& [net, wt] : cover.nets) {
      wt /= sum;
    }
  }
  return cover;
}

Wire::Scan& Wire::scanOn(const int layer,
                         const std::vector<Run>& runs,
                         const int x0,
                         const int x1,
                         const double sl,
                         const double sr) const
{
  if (scan_key_ != std::tuple{x0, x1, sl, sr} || scans_.empty()) {
    scan_key_ = {x0, x1, sl, sr};
    scans_.assign(layers_.size(), {});
  }
  Scan& scan = scans_[layer];
  if (scan.done) {
    return scan;
  }
  scan.done = true;
  for (size_t k = 0; k < runs.size(); k++) {
    if (runs[k].a0 <= x0 && runs[k].a1 >= x1) {
      scan.full = static_cast<int>(k);
      return scan;
    }
  }
  scan.plain = partialCover(
      layer, tables_.crossing(layer), runs, x0, x1, sl, sr, scan.flanks);
  return scan;
}

const Cover& Wire::fullCover(const int layer, const size_t k) const
{
  const std::vector<Run>& runs = runs_.at(layer);
  std::vector<std::optional<Cover>>& covers = full_[layer];
  covers.resize(runs.size());
  std::optional<Cover>& slot = covers[k];
  if (slot.has_value()) {
    return slot.value();
  }
  const Run& r = runs[k];
  Cover full;
  full.layer = layer;
  full.share = full.cross = 1;
  full.nets[r.box] = 1;
  full.reach0 = r.e0;
  full.reach1 = r.e1;
  for (bool grew = true; grew;) {
    grew = false;
    for (const Run& q : runs) {
      if (q.e0 <= full.reach1 && q.e1 >= full.reach0
          && (q.e0 < full.reach0 || q.e1 > full.reach1)) {
        full.reach0 = std::min<int64_t>(full.reach0, q.e0);
        full.reach1 = std::max<int64_t>(full.reach1, q.e1);
        grew = true;
      }
    }
  }
  // A box crossing the wire keeps as much of a plane's effect as it runs
  // past the wire's sides; under the crossing that does not depend on the
  // neighbors.
  const CrossingTable* plain = tables_.crossing(layer);
  if (full.reach1 - full.reach0 <= int64_t{r.past_lo} + r.past_hi + w_
      && plain != nullptr) {
    const CrossingShare f = Model::crossingReach(
        *plain, *plain, 0, 0, r.past_lo / dbu_, r.past_hi / dbu_, -1, -1);
    full.share = std::clamp(f.total, 0.0, 1.0);
    full.cross = std::clamp(f.cross, 0.0, 1.0);
  }
  return slot.emplace(std::move(full));
}

Cover Wire::coverOn(const bool below,
                    const int x0,
                    const int x1,
                    const double sl,
                    const double sr,
                    const Cover* other) const
{
  Cover best;
  for (int l = below ? shape_.layer - 1 : shape_.layer + 1;
       l >= 0 && std::cmp_less(l, layers_.size());
       l += below ? -1 : 1) {
    const auto it = runs_.find(l);
    if (it == runs_.end()) {
      continue;
    }
    Scan& scan = scanOn(l, it->second, x0, x1, sl, sr);
    if (scan.full >= 0) {
      const Cover& full = fullCover(l, scan.full);
      if (best.share > 0) {
        best.rest = full.layer;
        best.rest_nets = full.nets;
        best.rest_reach0 = full.reach0;
        best.rest_reach1 = full.reach1;
        return best;
      }
      return full;
    }
    Cover partial = scan.plain;
    if (other != nullptr && other->share > 0 && other->layer >= 0) {
      const CrossingTable* planed = tables_.crossing(l, other->layer);
      if (planed != nullptr) {
        // The plain table's reach applies; see ModelBuilder.h.
        const Cover with
            = partialCover(l, planed, it->second, x0, x1, sl, sr, scan.flanks);
        partial = blend(partial, with, std::clamp(other->share, 0.0, 1.0));
      }
    }
    if (partial.share > best.share) {
      best = partial;
    }
  }
  return best;
}

template <class F>
void Wire::forStates(const Cover& below, const Cover& above, F&& f) const
{
  using Parts = std::vector<LayerTables::Part>;
  const Parts& none = tables_.parts(-1);
  const Parts& covered_below
      = below.share > 0 ? tables_.parts(below.layer) : none;
  const Parts& covered_above
      = above.share > 0 ? tables_.parts(above.layer) : none;
  const Parts& rest_below = tables_.parts(below.rest);
  const Parts& rest_above = tables_.parts(above.rest);
  for (const bool b : {false, true}) {
    const double wb = b ? below.share : 1 - below.share;
    if (wb == 0) {
      continue;
    }
    const Parts& parts_below = b ? covered_below : rest_below;
    for (const bool t : {false, true}) {
      const double wt = t ? above.share : 1 - above.share;
      if (wt == 0) {
        continue;
      }
      const Parts& parts_above = t ? covered_above : rest_above;
      for (const LayerTables::Part& pb : parts_below) {
        for (const LayerTables::Part& pt : parts_above) {
          f(State{.below = pb.layer, .above = pt.layer},
            wb * pb.weight * wt * pt.weight,
            b,
            t);
        }
      }
    }
  }
}

void Wire::addPiece(const int x0,
                    const int x1,
                    const Cover& below,
                    const Cover& above) const
{
  at_ = (x0 + x1) / 2.0;
  const double len = (x1 - x0) / dbu_;
  const Lateral* l = nearestBeside(false, x0, x1);
  const Lateral* r = nearestBeside(true, x0, x1);
  const double sl = l == nullptr ? -1 : l->gap / dbu_;
  const double sr = r == nullptr ? -1 : r->gap / dbu_;
  const PieceCaps caps = pieceCaps(below, above, sl, sr);
  // The lateral couplings; diagonal wires adjust them.
  double cl = caps.left;
  double cr = caps.right;
  double to_below = below.cross * caps.plane_below;
  double to_above = above.cross * caps.plane_above;
  const double piece_ground = len
                              * (caps.total - cl - cr - to_below - to_above
                                 - caps.rest_below - caps.rest_above);
  ground(Ground::kPiece, piece_ground);
  coupleNets(below.rest_nets, Source::kRest, len * caps.rest_below);
  coupleNets(above.rest_nets, Source::kRest, len * caps.rest_above);
  addDiagonals(x0,
               x1,
               sl,
               sr,
               below,
               above,
               caps.ground_below_only,
               caps.ground_above_only,
               cl,
               cr,
               to_below,
               to_above);
  if (l != nullptr && boxes_[l->box].net != net_) {
    couple(l->box, Source::kLateral, len * cl);
  }
  if (r != nullptr && boxes_[r->box].net != net_) {
    couple(r->box, Source::kLateral, len * cr);
  }
  coupleNets(below.nets, Source::kCover, len * to_below);
  coupleNets(above.nets, Source::kCover, len * to_above);
}

CrossingSides Wire::sidesOn(const CrossingTable& table,
                            const double sl,
                            const double sr) const
{
  CrossingLookups& lookups = crossing_lookups_;
  if (lookups.sl != sl || lookups.sr != sr) {
    lookups.sl = sl;
    lookups.sr = sr;
    lookups.sides.clear();
  }
  for (const auto& [cached, sides] : lookups.sides) {
    if (cached == &table) {
      return sides;
    }
  }
  return lookups.sides.emplace_back(&table, Model::crossingSides(table, sl, sr))
      .second;
}

LateralCap Wire::lateralCap(const LayerTables::Lateral& l,
                            const double sl,
                            const double sr) const
{
  LateralLookups& lookups = lateral_lookups_;
  if (lookups.sl != sl || lookups.sr != sr) {
    lookups.sl = sl;
    lookups.sr = sr;
    lookups.points.assign(tables_.gridCount(), std::nullopt);
    lookups.caps.clear();
  }
  const LateralTable& table = tables_.lateralTable(l);
  for (const auto& [cached, cap] : lookups.caps) {
    if (cached == &table) {
      return cap;
    }
  }
  std::optional<LateralPoint>& point = lookups.points[l.grid];
  if (!point.has_value()) {
    point.emplace(Model::lateralPoint(table, w_um_, sl, sr));
  }
  const LateralCap cap = Model::lateral(table, point.value());
  lookups.caps.emplace_back(&table, cap);
  return cap;
}

PieceCaps Wire::pieceCaps(const Cover& below,
                          const Cover& above,
                          const double sl,
                          const double sr) const
{
  PieceCaps caps;
  forStates(
      below,
      above,
      [&](const State& state, const double weight, const bool b, const bool t) {
        auto lookup = [&](const LayerTables::Lateral& l) {
          return lateralCap(l, sl, sr);
        };
        caps.ground_below_only
            += weight * lookup(tables_.lateral(state.below, -1)).ground;
        caps.ground_above_only
            += weight * lookup(tables_.lateral(-1, state.above)).ground;
        const LayerTables::Lateral& key
            = tables_.lateral(state.below, state.above);
        const LateralCap cap = lookup(key);
        caps.total += weight * cap.total();
        caps.left += weight * cap.left;
        caps.right += weight * cap.right;
        if (key.below >= 0) {
          if (b) {
            caps.plane_below += weight / below.share * cap.below;
          } else {
            caps.rest_below += weight * cap.below;
          }
        }
        if (key.above >= 0) {
          if (t) {
            caps.plane_above += weight / above.share * cap.above;
          } else {
            caps.rest_above += weight * cap.above;
          }
        }
      });
  return caps;
}

void Wire::addDiagonals(const int x0,
                        const int x1,
                        const double sl,
                        const double sr,
                        const Cover& below,
                        const Cover& above,
                        const double ground_below_only,
                        const double ground_above_only,
                        double& cl,
                        double& cr,
                        double& to_below,
                        double& to_above) const
{
  const double len = (x1 - x0) / dbu_;
  // The diagonal tables have no covers on the parallel wire's side. A
  // parallel wire below takes ground the piece's cover below would
  // otherwise take, and one above ground the cover above would: its part
  // taken from ground scales by the piece's ground with that side's cover
  // alone over the ground with no cover. Its coupling stays, since the
  // wire beside is nearer than the cover.
  const double open_ground = lateralCap(tables_.lateral(-1, -1), sl, sr).ground;
  auto ratio = [&](const double g) {
    return open_ground > 0 ? std::clamp(g / open_ground, 0.0, 1.0) : 1.0;
  };
  const double covered_below = ratio(ground_below_only);
  const double covered_above = ratio(ground_above_only);
  for (const bool right_side : {false, true}) {
    const double spacing = right_side ? sr : sl;
    double& lateral = right_side ? cr : cl;
    const int first = std::max(0, shape_.layer - options_.diagonal_depth);
    const int last = std::min(static_cast<int>(layers_.size()) - 1,
                              shape_.layer + options_.diagonal_depth);
    for (int k = first; k <= last; k++) {
      if (k == shape_.layer || coveredOn(k, x0, x1)) {
        continue;
      }
      if (tables_.diagonal(k) == nullptr) {
        continue;
      }
      const double open = openTo(k, x0, x1, sl, sr);
      if (open <= 0) {
        continue;
      }
      const auto [best, best_gap] = nearestParallel(k, x0, x1, right_side);
      if (best < 0) {
        continue;
      }
      const double width = (hi(boxes_[best], p_) - lo(boxes_[best], p_)) / dbu_;
      const double gap = best_gap / dbu_;
      const double far = right_side ? sl : sr;
      DiagonalCap d = diagonalCap(k,
                                  right_side,
                                  width,
                                  gap,
                                  spacing,
                                  far,
                                  k < shape_.layer ? above : below);
      d.coupling *= open;
      d.total_delta *= open;
      d.lateral_delta *= open;
      d.plane_delta *= open;
      const double taken
          = d.total_delta - d.coupling - d.lateral_delta - d.plane_delta;
      d.total_delta
          = (taken * (k < shape_.layer ? covered_below : covered_above))
            + d.coupling + d.lateral_delta + d.plane_delta;
      if (boxes_[best].net != net_) {
        couple(best, Source::kDiagonal, len * d.coupling);
      }
      (k < shape_.layer ? to_above : to_below) += d.plane_delta;
      const double diagonal_ground
          = len
            * (d.total_delta - d.coupling - d.lateral_delta - d.plane_delta);
      ground(Ground::kDiagonal, diagonal_ground);
      lateral += d.lateral_delta;
    }
  }
}

double Wire::openTo(const int k,
                    const int x0,
                    const int x1,
                    const double sl,
                    const double sr) const
{
  double open = 1;
  const int step = k < shape_.layer ? -1 : 1;
  for (int j = shape_.layer + step; j != k; j += step) {
    const auto runs = runs_.find(j);
    if (runs == runs_.end()) {
      continue;
    }
    const Scan& scan = scanOn(j, runs->second, x0, x1, sl, sr);
    if (scan.full >= 0) {
      return 0;
    }
    open *= 1 - scan.plain.share;
  }
  return open;
}

std::pair<int, int> Wire::nearestParallel(const int k,
                                          const int x0,
                                          const int x1,
                                          const bool right_side) const
{
  int best = -1;
  int best_gap = 0;
  const auto candidates = parallels_.find(k);
  if (candidates == parallels_.end()) {
    return {best, best_gap};
  }
  for (const int i : candidates->second) {
    const EvalBox& s = boxes_[i];
    if (lo(s, a_) > x0 || hi(s, a_) < x1) {
      continue;
    }
    const int gap = right_side ? lo(s, p_) - p1_ : p0_ - hi(s, p_);
    if (2 * int64_t{gap} < -w_ || gap > diagonal_reach_[k]
        || (best >= 0 && gap >= best_gap)) {
      continue;
    }
    best = i;
    best_gap = gap;
  }
  return {best, best_gap};
}

const DiagonalCap& Wire::diagonalAt(DiagonalAt& last,
                                    const DiagonalTable& table,
                                    const double width,
                                    const double gap,
                                    const double spacing,
                                    const double far)
{
  if (last.table != &table || last.width != width || last.gap != gap
      || last.spacing != spacing || last.far != far) {
    last = {
        .table = &table,
        .width = width,
        .gap = gap,
        .spacing = spacing,
        .far = far,
        .cap = Model::diagonal(table, width, gap, spacing, far),
    };
  }
  return last.cap;
}

DiagonalCap Wire::diagonalCap(const int k,
                              const bool right_side,
                              const double width,
                              const double gap,
                              const double spacing,
                              const double far,
                              const Cover& opposite) const
{
  if (diagonal_at_.empty()) {
    diagonal_at_.resize(4 * layers_.size());
  }
  DiagonalAt* const last = &diagonal_at_[(4 * k) + (right_side ? 2 : 0)];
  DiagonalCap d
      = diagonalAt(last[0], *tables_.diagonal(k), width, gap, spacing, far);
  const DiagonalTable* planed
      = opposite.layer >= 0 ? tables_.diagonal(k, opposite.layer) : nullptr;
  if (opposite.share > 0 && planed != nullptr) {
    const double t = std::clamp(opposite.share, 0.0, 1.0);
    const DiagonalCap& c
        = diagonalAt(last[1], *planed, width, gap, spacing, far);
    d.coupling = ((1 - t) * d.coupling) + (t * c.coupling);
    d.total_delta = ((1 - t) * d.total_delta) + (t * c.total_delta);
    d.lateral_delta = ((1 - t) * d.lateral_delta) + (t * c.lateral_delta);
    d.plane_delta = std::clamp(opposite.cross, 0.0, 1.0) * c.plane_delta;
  }
  return d;
}

void Wire::addEnd(const int x, const Cover& below, const Cover& above) const
{
  at_ = x;
  // The end's last width along the wire.
  const int e0 = x == a0_ ? a0_ : a1_ - std::min(w_, a1_ - a0_);
  const int e1 = x == a0_ ? a0_ + std::min(w_, a1_ - a0_) : a1_;
  if (endJoined(x, e0, e1)) {
    addBendEnd(x, below, above);
    return;
  }
  counts_.ends++;
  // Reached by the net's own shape on another layer or a via.
  for (const int i : net_other_layers_) {
    const EvalBox& s = boxes_[i];
    if (std::min(p1_, hi(s, p_)) > std::max(p0_, lo(s, p_))
        && std::min(e1, hi(s, a_)) > std::max(e0, lo(s, a_))) {
      counts_.via_ends++;
      break;
    }
  }
  // The end table's facing wire is as wide as the part of the face the
  // nearest shape beyond it overlaps.
  const auto [facing, gap] = facingAt(x);
  const double faced = facing < 0
                           ? 0
                           : std::min(1.0,
                                      (std::min(p1_, hi(boxes_[facing], p_))
                                       - std::max(p0_, lo(boxes_[facing], p_)))
                                          / static_cast<double>(w_));
  // The neighbor on each side at the end.
  const int d = endSpan();
  const int t0 = x == a0_ ? a0_ : a1_ - d;
  const Lateral* l = nearestBeside(false, t0, t0 + d);
  const Lateral* r = nearestBeside(true, t0, t0 + d);
  EndCaps caps = endCaps(below, above, l, r, faced, gap);
  // A shape facing the end leaves a neighbor the share of its part that
  // it leaves of the neighbor's extension past an end it faces, so that
  // both nets see the same coupling.
  auto leftBy = [&](const double coupling, const double per_length) {
    if (faced <= 0 || coupling <= 0 || per_length <= 0) {
      return 1.0;
    }
    return 1 - (faced * (1 - keptBeside(coupling / per_length, gap / dbu_)));
  };
  // What a neighbor stopping short past the end does not take is ground.
  if (l != nullptr) {
    caps.left *= keptAtEnd(*l, x, caps.left, caps.lateral_left)
                 * leftBy(caps.left, caps.lateral_left);
  }
  if (r != nullptr) {
    caps.right *= keptAtEnd(*r, x, caps.right, caps.lateral_right)
                  * leftBy(caps.right, caps.lateral_right);
  }
  if (l != nullptr && boxes_[l->box].net != net_) {
    couple(l->box, Source::kEndLateral, caps.left);
  }
  if (r != nullptr && boxes_[r->box].net != net_) {
    couple(r->box, Source::kEndLateral, caps.right);
  }
  if (caps.facing > 0) {
    counts_.facing_ends++;
    if (boxes_[facing].net != net_) {
      couple(facing, Source::kEndFacing, caps.facing);
    }
  }
  // The rest of what the covers do not reach is ground.
  const double to_below
      = below.cross * caps.plane_below
        * reachPast(x, below.layer, below.reach0, below.reach1, true);
  const double to_above
      = above.cross * caps.plane_above
        * reachPast(x, above.layer, above.reach0, above.reach1, false);
  const double rest_below
      = caps.rest_below
        * reachPast(x, below.rest, below.rest_reach0, below.rest_reach1, true);
  const double rest_above
      = caps.rest_above
        * reachPast(x, above.rest, above.rest_reach0, above.rest_reach1, false);
  const double end_ground = caps.total - caps.facing - caps.left - caps.right
                            - to_below - to_above - rest_below - rest_above;
  ground(Ground::kEnd, end_ground);
  coupleNets(below.rest_nets, Source::kEndRest, rest_below);
  coupleNets(above.rest_nets, Source::kEndRest, rest_above);
  coupleNets(below.nets, Source::kEndCover, to_below);
  coupleNets(above.nets, Source::kEndCover, to_above);
}

bool Wire::endJoined(const int x, const int e0, const int e1) const
{
  for (const int i : same_layer_) {
    const EvalBox& s = boxes_[i];
    if (s.net != net_ || s.pin) {
      continue;
    }
    const bool overlaps_p = std::min(p1_, hi(s, p_)) > std::max(p0_, lo(s, p_));
    const bool reaches = lo(s, a_) <= x && hi(s, a_) >= x;
    if (overlaps_p && reaches) {
      return true;
    }
  }
  for (const int i : same_layer_) {
    const EvalBox& s = boxes_[i];
    if (s.net != net_ || s.pin) {
      continue;
    }
    const bool flush = hi(s, p_) == p0_ || lo(s, p_) == p1_;
    if (flush && std::min(e1, hi(s, a_)) > std::max(e0, lo(s, a_))) {
      counts_.corners++;
      return true;
    }
  }
  return false;
}

BoxEnd Wire::boxEnd(const int box, const bool at_lo) const
{
  const EvalBox& b = boxes_[box];
  const int b0 = lo(b, p_);
  const int b1 = hi(b, p_);
  BoxEnd end;
  end.x = at_lo ? lo(b, a_) : hi(b, a_);
  // The end's last width along the wire.
  const int wn = std::min(b1 - b0, hi(b, a_) - lo(b, a_));
  const int e0 = at_lo ? end.x : end.x - wn;
  const int e1 = at_lo ? end.x + wn : end.x;
  // The wire lies on the box's low or high side.
  const bool wire_below = p1_ <= b0;
  int f0 = b0;
  int f1 = b1;
  for (const int i : same_layer_) {
    const EvalBox& s = boxes_[i];
    if (i == box || std::max(lo(s, p_) - p1_, p0_ - hi(s, p_)) > lateral_reach_
        || std::max(lo(s, a_) - a1_, a0_ - hi(s, a_)) > facing_reach_) {
      continue;
    }
    const int s0 = lo(s, p_);
    const int s1 = hi(s, p_);
    const int overlap = std::min(b1, s1) - std::max(b0, s0);
    const bool beside_end = std::min(e1, hi(s, a_)) > std::max(e0, lo(s, a_));
    const bool touching = lo(s, a_) <= hi(b, a_) && hi(s, a_) >= lo(b, a_);
    if (s.net == b.net && !s.pin && overlap >= 0 && touching) {
      // Of the net and touching the box: running on past the end, or
      // joining it there.
      const bool past = at_lo ? lo(s, a_) < end.x && hi(s, a_) >= end.x
                              : hi(s, a_) > end.x && lo(s, a_) <= end.x;
      if (past) {
        end.continued = true;
        return end;
      }
      if (beside_end) {
        f0 = std::min(f0, s0);
        f1 = std::max(f1, s1);
      }
      continue;
    }
    const int ahead = at_lo ? end.x - hi(s, a_) : lo(s, a_) - end.x;
    if (overlap > 0 && ahead > 0 && ahead <= facing_reach_
        && (end.facing_gap < 0 || ahead < end.facing_gap)) {
      end.facing_gap = ahead;
      end.faced = std::min(1.0, overlap / static_cast<double>(b1 - b0));
    }
    const int far = wire_below ? s0 - b1 : b0 - s1;
    if (beside_end && far > 0 && (end.far_gap < 0 || far < end.far_gap)) {
      end.far_gap = far;
    }
  }
  end.face = f1 - f0;
  end.joined_lo = f0 < b0;
  end.joined_hi = f1 > b1;
  return end;
}

void Wire::extendNeighbors()
{
  continued_lo_ = boxEnd(self_, true).continued;
  continued_hi_ = boxEnd(self_, false).continued;
  struct Extension
  {
    Lateral* neighbor;
    bool at_lo;
    int by;
  };
  // All from the spans as drawn, then applied.
  std::vector<Extension> extensions;
  for (const bool on_left : {true, false}) {
    for (Lateral& n : on_left ? left_ : right_) {
      if (boxes_[n.box].net == net_) {
        continue;
      }
      for (const bool at_lo : {true, false}) {
        const int by = extension(n, on_left, at_lo);
        if (by > 0) {
          extensions.push_back({.neighbor = &n, .at_lo = at_lo, .by = by});
        }
      }
    }
  }
  // The pieces' neighbors were those of the spans as drawn.
  cuts_.clear();
  for (const Extension& e : extensions) {
    (e.at_lo ? e.neighbor->a0 : e.neighbor->a1) += e.at_lo ? -e.by : e.by;
  }
}

int Wire::extension(const Lateral& n,
                    const bool on_left,
                    const bool at_lo) const
{
  const int x = at_lo ? lo(boxes_[n.box], a_) : hi(boxes_[n.box], a_);
  const int d = endSpan();
  if (x - d < a0_ || x + d > a1_) {
    return 0;
  }
  // Just inside the end: a longer box of the net counts this wire there,
  // and a nearer neighbor hides the end.
  const int t0 = at_lo ? x : x - d;
  if (insideOther(t0, t0 + d) || nearestBeside(!on_left, t0, t0 + d) != &n) {
    return 0;
  }
  const BoxEnd end = boxEnd(n.box, at_lo);
  if (end.continued) {
    return 0;
  }
  const Lateral* other = nearestBeside(on_left, t0, t0 + d);
  const double gap = n.gap / dbu_;
  const double other_gap = other == nullptr ? -1 : other->gap / dbu_;
  const double far = end.far_gap < 0 ? -1 : end.far_gap / dbu_;
  const double face = end.face / dbu_;
  const auto [below, above] = coversOn(t0, t0 + d);
  double to_end = 0;      // the end's coupling to this wire
  double per_length = 0;  // this wire's coupling to the neighbor
  forStates(
      below,
      above,
      [&](const State& state,
          const double share,
          const bool /* b */,
          const bool /* t */) {
        const LateralCap c = Model::lateral(
            tables_.lateralTable(tables_.lateral(state.below, state.above)),
            w_um_,
            on_left ? gap : other_gap,
            on_left ? other_gap : gap);
        per_length += share * (on_left ? c.left : c.right);
        const EndTable& table
            = tables_.endTable(tables_.end(state.below, state.above));
        // This wire is on the neighbor's other side from what lies
        // beside its end.
        const EndCap e = on_left ? Model::end(table, face, far, gap, -1)
                                 : Model::end(table, face, gap, far, -1);
        to_end += share * (on_left ? e.right : e.left);
      });
  if (to_end <= 0 || per_length <= 0) {
    return 0;
  }
  const double length = to_end / per_length;
  const int room = at_lo ? end.x - a0_ : a1_ - end.x;
  double kept = 1;
  if (!(at_lo ? continued_lo_ : continued_hi_)) {
    kept = keptBeside(length, room / dbu_);
  }
  int limit = room;
  if (end.facing_gap >= 0) {
    kept *= 1 - (end.faced * (1 - keptBeside(length, end.facing_gap / dbu_)));
    limit = std::min(limit, end.facing_gap);
  }
  // Clamped before rounding: a coupling per length near zero makes the
  // length as large as it likes.
  return static_cast<int>(
      std::lround(std::min<double>(limit, length * kept * dbu_)));
}

void Wire::addBendEnd(const int x, const Cover& below, const Cover& above) const
{
  const bool at_lo = x == a0_;
  const BoxEnd end = boxEnd(self_, at_lo);
  if (end.continued || end.joined_lo == end.joined_hi) {
    return;
  }
  // The neighbor on the side the net does not turn to.
  const bool on_left = end.joined_hi;
  const int d = endSpan();
  const int t0 = at_lo ? a0_ : a1_ - d;
  const Lateral* n = nearestBeside(!on_left, t0, t0 + d);
  if (n == nullptr || boxes_[n->box].net == net_) {
    return;
  }
  const double gap = n->gap / dbu_;
  const double face = end.face / dbu_;
  double to_neighbor = 0;  // the end's coupling to the neighbor
  double per_length = 0;   // the wire's coupling to it
  double rest = 0;         // what the neighbor adds to the rest, per length
  forStates(
      below,
      above,
      [&](const State& state,
          const double share,
          const bool /* b */,
          const bool /* t */) {
        const LateralTable& lateral
            = tables_.lateralTable(tables_.lateral(state.below, state.above));
        const LateralCap c = Model::lateral(
            lateral, w_um_, on_left ? gap : -1, on_left ? -1 : gap);
        per_length += share * (on_left ? c.left : c.right);
        rest += share
                * (c.rest() - Model::lateral(lateral, w_um_, -1, -1).rest());
        const EndTable& table
            = tables_.endTable(tables_.end(state.below, state.above));
        const EndCap e = on_left ? Model::end(table, face, gap, -1, -1)
                                 : Model::end(table, face, -1, gap, -1);
        to_neighbor += share * (on_left ? e.left : e.right);
      });
  if (to_neighbor <= 0 || per_length <= 0) {
    return;
  }
  double kept = keptAtEnd(*n, x, to_neighbor, per_length);
  if (end.facing_gap >= 0) {
    const double length = to_neighbor / per_length;
    kept *= 1 - (end.faced * (1 - keptBeside(length, end.facing_gap / dbu_)));
  }
  // Past the corner the coupling is flux that went to ground.
  double coupling = to_neighbor * kept;
  double from_ground = coupling;
  // Where a longer box of the net counts the wire, the wire's side still
  // faces the neighbor, as along the rest of the wire.
  for (const auto& [o0, o1] : inside_) {
    if (o0 <= t0 && o1 >= t0 + d) {
      const double beside = (std::min(o1, n->a1) - std::max(o0, n->a0)) / dbu_;
      coupling += per_length * beside;
      from_ground -= rest * beside;
      break;
    }
  }
  couple(n->box, Source::kEndLateral, coupling);
  ground(Ground::kEnd, -from_ground);
}

double Wire::keptAtEnd(const Lateral& n,
                       const int x,
                       const double coupling,
                       const double per_length) const
{
  if (boxes_[n.box].net == net_ || coupling <= 0 || per_length <= 0) {
    return 1;
  }
  const bool at_lo = x == a0_;
  const BoxEnd end = boxEnd(n.box, at_lo);
  if (end.continued) {
    return 1;
  }
  const double length = coupling / per_length;
  const int past = at_lo ? a0_ - end.x : end.x - a1_;
  double lost = 1 - keptBeside(length, past / dbu_);
  if (end.facing_gap >= 0) {
    // A shape facing the neighbor's end takes its place past it.
    lost *= 1 - (end.faced * (1 - keptBeside(length, end.facing_gap / dbu_)));
  }
  return 1 - lost;
}

std::pair<int, int> Wire::facingAt(const int x) const
{
  int facing = -1;
  int gap = 0;
  for (const int i : same_layer_) {
    const EvalBox& s = boxes_[i];
    if (std::min(p1_, hi(s, p_)) <= std::max(p0_, lo(s, p_))) {
      continue;
    }
    const int g = x == a0_ ? a0_ - hi(s, a_) : lo(s, a_) - a1_;
    if (g > 0 && g <= facing_reach_ && (facing < 0 || g < gap)) {
      facing = i;
      gap = g;
    }
  }
  return {facing, gap};
}

// The parts to the planes go to the nets covering the end as the pieces'
// plane couplings do (per covered state, scaled by the cover's kept
// coupling), nothing to the net's own.
EndCaps Wire::endCaps(const Cover& below,
                      const Cover& above,
                      const Lateral* l,
                      const Lateral* r,
                      const double faced,
                      const int gap) const
{
  EndCaps caps;
  forStates(
      below,
      above,
      [&](const State& state, const double weight, const bool b, const bool t) {
        const LateralCap beside = Model::lateral(
            tables_.lateralTable(tables_.lateral(state.below, state.above)),
            w_um_,
            l != nullptr ? l->gap / dbu_ : -1,
            r != nullptr ? r->gap / dbu_ : -1);
        caps.lateral_left += weight * beside.left;
        caps.lateral_right += weight * beside.right;
        const LayerTables::End& key = tables_.end(state.below, state.above);
        const EndCap c = endCap(tables_.endTable(key), l, r, faced, gap);
        caps.total += weight * c.total;
        caps.facing += weight * c.facing;
        caps.left += weight * c.left;
        caps.right += weight * c.right;
        if (key.below >= 0) {
          if (b) {
            caps.plane_below += weight / below.share * c.below;
          } else {
            caps.rest_below += weight * c.below;
          }
        }
        if (key.above >= 0) {
          if (t) {
            caps.plane_above += weight / above.share * c.above;
          } else {
            caps.rest_above += weight * c.above;
          }
        }
      });
  return caps;
}

EndCap Wire::endCap(const EndTable& table,
                    const Lateral* l,
                    const Lateral* r,
                    const double faced,
                    const int gap) const
{
  const double left = l != nullptr ? l->gap / dbu_ : -1;
  const double right = r != nullptr ? r->gap / dbu_ : -1;
  EndCap c;
  for (const bool hf : {false, true}) {
    const double weight = hf ? faced : 1 - faced;
    if (weight == 0) {
      continue;
    }
    const EndCap e
        = Model::end(table, w_um_, left, right, hf ? gap / dbu_ : -1);
    c.total += weight * e.total;
    c.below += weight * e.below;
    c.above += weight * e.above;
    c.facing += weight * e.facing;
    if (!hf || faced == 1) {
      // The neighbors' parts are those with nothing facing the end.
      const EndCap open = hf ? Model::end(table, w_um_, left, right, -1) : e;
      c.left = open.left;
      c.right = open.right;
    }
  }
  return c;
}

double Wire::reachPast(const int x,
                       const int layer,
                       const int64_t reach0,
                       const int64_t reach1,
                       const bool is_below) const
{
  if (layer < 0) {
    return 0.0;
  }
  const double past = (x == a0_ ? x - reach0 : reach1 - x) / dbu_;
  const fsv::Stack::Conductor& c = stack_.conductor(layers_[layer]);
  const fsv::Stack::Conductor& m = stack_.conductor(layers_[shape_.layer]);
  const double gap = is_below ? m.bottom - c.top : c.bottom - m.top;
  return gap <= 0 ? 1.0 : std::clamp(past / gap, 0.0, 1.0);
}

void Wire::coupleNets(const std::map<int, double>& nets,
                      const Source source,
                      const double value) const
{
  for (const auto& [box, share] : nets) {
    if (boxes_[box].net != net_) {
      couple(box, source, value * share);
    }
  }
}

// A junction of two wires of a net on one layer, on the wire along which
// the two meet over [x0, x1], with its inner and outer corners.
struct Junction
{
  int x0;
  int x1;
  int inner;
  int outer;
};

// The junctions among the `target` boxes, by the box that takes them:
// wires (at least twice as long as wide) of the net on one layer crossing
// or touching each other. A bend has an inner and an outer corner, a T two
// inner corners and a cross four. Each junction's corners go to the wire
// along which the two meet over a length.
std::map<int, std::vector<Junction>> findJunctions(
    const std::vector<EvalBox>& boxes,
    const std::vector<int>& target,
    EvalCounts& count)
{
  std::map<int, std::vector<Junction>> junctions;
  auto axis
      = [](const EvalBox& s) { return s.rect.dx() >= s.rect.dy() ? 0 : 1; };
  auto wire = [&](const EvalBox& s) {
    return s.rect.maxDXDY() >= 2 * int64_t{s.rect.minDXDY()};
  };
  for (size_t ti = 0; ti < target.size(); ti++) {
    const int i = target[ti];
    const EvalBox& x = boxes[i];
    if (x.layer < 0 || !wire(x)) {
      continue;
    }
    for (size_t tj = ti + 1; tj < target.size(); tj++) {
      const int j = target[tj];
      const EvalBox& y = boxes[j];
      if (y.layer != x.layer || !wire(y) || axis(x) == axis(y)) {
        continue;
      }
      std::array<int, 2> o0{};
      std::array<int, 2> o1{};
      bool touch = true;
      bool overlap = false;
      for (int d = 0; d < 2; d++) {
        o0[d] = std::max(lo(x, d), lo(y, d));
        o1[d] = std::min(hi(x, d), hi(y, d));
        touch = touch && o1[d] >= o0[d];
        overlap = overlap || o1[d] > o0[d];
      }
      if (!touch || !overlap) {
        continue;
      }
      auto atEnd = [&](const EvalBox& s) {
        const int a = axis(s);
        return o0[a] <= lo(s, a) || o1[a] >= hi(s, a);
      };
      const int ends = atEnd(x) + atEnd(y);
      // By the wires' ends at the junction: a cross, a tee, a bend.
      constexpr std::array<int, 3> kInner{4, 2, 1};
      if (ends == 2) {
        count.bends++;
      } else if (ends == 1) {
        count.tees++;
      } else {
        count.crosses++;
      }
      const int ax = axis(x);
      const bool along_x = o1[ax] > o0[ax];
      const int a = along_x ? ax : axis(y);
      junctions[along_x ? i : j].push_back({
          .x0 = o0[a],
          .x1 = o1[a],
          .inner = kInner[ends],
          .outer = ends == 2 ? 1 : 0,
      });
    }
  }
  return junctions;
}

// Estimates the square box `i`, which has no long axis: the mean of it
// estimated along each, placed at its center. `at` is along x for either
// estimate, the axis a Contribution takes as a square's long one
// (dx >= dy).
void estimateSquare(const int i,
                    const std::vector<EvalBox>& boxes,
                    const std::vector<int>& near,
                    const Context& context,
                    std::vector<Contribution>& out,
                    EvalCounts& count)
{
  for (const int a : {0, 1}) {
    const size_t start = out.size();
    EvalCounts once;
    Wire wire(i, boxes, near, context, out, a == 0 ? count : once, a);
    wire.estimate();
    for (size_t k = start; k < out.size(); k++) {
      out[k].value /= 2;
      out[k].at = boxes[i].rect.xCenter();
    }
  }
}

}  // namespace

Evaluator::Evaluator(const fsv::Stack& stack,
                     const Model& model,
                     const int dbu,
                     const EvaluatorOptions& options)
    : stack_(stack), model_(model), options_(options), dbu_(dbu)
{
  if (dbu < 1) {
    throw std::invalid_argument("pex: database units per µm must be positive");
  }
  layers_ = stack.conductorLayers();
  std::ranges::stable_sort(
      layers_, [&](const fsv::Stack::Layer a, const fsv::Stack::Layer b) {
        return stack.conductor(a).bottom < stack.conductor(b).bottom;
      });
  const int n = layerCount();
  for (const fsv::Stack::Layer layer : layers_) {
    names_.push_back(stack.name(layer));
  }
  tables_.reserve(n);
  for (int l = 0; l < n; l++) {
    tables_.emplace_back(stack, model, layers_, names_, l);
  }
  auto index = [&](const std::string& name) {
    const auto it = std::ranges::find(names_, name);
    if (it == names_.end()) {
      throw std::invalid_argument("pex: the model's layer " + name
                                  + " is not a conductor of the stack");
    }
    return static_cast<int>(it - names_.begin());
  };
  lateral_reach_.assign(n, 0);
  crossing_reach_.assign(n, 0);
  facing_reach_.assign(n, 0);
  diagonal_reach_.assign(n, std::vector<int>(n, 0));
  // A table's last point in database units, to the nearest one.
  auto widen = [&](int& reach, const std::vector<double>& grid) {
    if (!grid.empty()) {
      reach = std::max(reach, static_cast<int>(std::lround(grid.back() * dbu)));
    }
  };
  for (const auto& [key, table] : model.laterals()) {
    widen(lateral_reach_[index(key.layer)], table.spacings());
  }
  for (const auto& [key, table] : model.crossings()) {
    widen(crossing_reach_[index(key.layer)], table.gaps());
  }
  for (const auto& [key, table] : model.ends()) {
    widen(facing_reach_[index(key.layer)], table.gaps());
  }
  for (const auto& [key, table] : model.diagonals()) {
    widen(diagonal_reach_[index(key.layer)][index(key.other)], table.gaps());
  }
  radius_.assign(n, 0);
  for (int i = 0; i < n; i++) {
    radius_[i] = std::max<int>({
        lateral_reach_[i],
        crossing_reach_[i],
        facing_reach_[i],
        *std::ranges::max_element(diagonal_reach_[i]),
    });
  }
}

namespace {

// In 64 bits and clamped, so a box near the coordinate limits still finds
// its neighbors.
int clamped(const int64_t v)
{
  return static_cast<int>(std::clamp<int64_t>(
      v, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

// The rectangle over [a0, a1] along `axis` and [c0, c1] across it.
odb::Rect along(const int axis,
                const int64_t a0,
                const int64_t a1,
                const int64_t c0,
                const int64_t c1)
{
  return axis == 0
             ? odb::Rect(clamped(a0), clamped(c0), clamped(a1), clamped(c1))
             : odb::Rect(clamped(c0), clamped(a0), clamped(c1), clamped(a1));
}

int lo(const odb::Rect& r, const int axis)
{
  return axis == 0 ? r.xMin() : r.yMin();
}

int hi(const odb::Rect& r, const int axis)
{
  return axis == 0 ? r.xMax() : r.yMax();
}

// `rect` grown by `by` along `axis` and by `across` across it.
odb::Rect grown(const odb::Rect& rect,
                const int axis,
                const int64_t by,
                const int64_t across)
{
  return along(axis,
               lo(rect, axis) - by,
               hi(rect, axis) + by,
               lo(rect, 1 - axis) - across,
               hi(rect, 1 - axis) + across);
}

}  // namespace

void Evaluator::reach(const EvalBox& box, std::vector<ReachRect>& rects) const
{
  const int l = box.layer;
  // A square is estimated along both axes, so it reaches along both.
  const bool along_x = box.rect.dx() >= box.rect.dy();
  const bool along_y = box.rect.dy() >= box.rect.dx();
  auto add = [&](const int layer, const int by, const int across) {
    if (along_x) {
      rects.push_back({.layer = layer, .rect = grown(box.rect, 0, by, across)});
    }
    if (along_y && (!along_x || by != across)) {
      rects.push_back({.layer = layer, .rect = grown(box.rect, 1, by, across)});
    }
  };
  rects.clear();
  for (int k = 0; k < layerCount(); k++) {
    if (k == l) {
      add(k, facing_reach_[l], lateral_reach_[l]);
      continue;
    }
    const int beside = std::abs(k - l) <= options_.diagonal_depth
                           ? diagonal_reach_[l][k]
                           : 0;
    if (beside > 0) {
      add(k, 0, beside);
    }
    if (beside == 0 || crossing_reach_[l] > 0) {
      add(k, crossing_reach_[l], 0);
    }
  }
}

void Evaluator::gather(const std::vector<EvalBox>& boxes,
                       const int box,
                       Surroundings& around,
                       std::vector<int>& out) const
{
  const EvalBox& b = boxes[box];
  const auto base = static_cast<std::ptrdiff_t>(out.size());
  for (const int axis : {0, 1}) {
    // A square is estimated along both axes.
    if (axis == 0 ? b.rect.dx() >= b.rect.dy() : b.rect.dy() >= b.rect.dx()) {
      gatherOwnLayer(boxes, b, axis, around, out);
      gatherOtherLayers(b, axis, around, out);
    }
  }
  std::sort(out.begin() + base, out.end());
  out.erase(std::unique(out.begin() + base, out.end()), out.end());
}

void Evaluator::gatherOwnLayer(const std::vector<EvalBox>& boxes,
                               const EvalBox& box,
                               const int axis,
                               Surroundings& around,
                               std::vector<int>& out) const
{
  const int l = box.layer;
  const int p = 1 - axis;
  const int facing = facing_reach_[l];
  const odb::Rect bound = grown(box.rect, axis, facing, lateral_reach_[l]);
  const int a0 = lo(box.rect, axis);
  const int a1 = hi(box.rect, axis);
  const int d = spanAtEnd(dbu_, a0, a1);
  // Touching the box, where the net joins or overlaps it, and facing each
  // end across a gap.
  around.overlapping(l, grown(box.rect, axis, facing, 0), out);
  for (const bool high : {false, true}) {
    const size_t first = out.size();
    around.beside(l,
                  {
                      .rect = box.rect,
                      .axis = axis,
                      .high = high,
                      .min_gap = 0,
                      .reach = lateral_reach_[l],
                      .within = bound,
                  },
                  out);
    const size_t last = out.size();
    auto gap = [&](const odb::Rect& r) {
      return high ? lo(r, p) - hi(box.rect, p) : lo(box.rect, p) - hi(r, p);
    };
    // The least gap of the neighbors over the start of each end of the box
    // (0: its low end) and of those over the end's whole span.
    constexpr int kNone = std::numeric_limits<int>::max();
    std::array<int, 2> over{kNone, kNone};
    std::array<int, 2> whole{kNone, kNone};
    for (size_t i = first; i < last; i++) {
      const odb::Rect& r = boxes[out[i]].rect;
      if (lo(r, axis) <= a0) {
        over[0] = std::min(over[0], gap(r));
        whole[0]
            = hi(r, axis) >= a0 + d ? std::min(whole[0], gap(r)) : whole[0];
      }
      if (hi(r, axis) >= a1) {
        over[1] = std::min(over[1], gap(r));
        whole[1]
            = lo(r, axis) <= a1 - d ? std::min(whole[1], gap(r)) : whole[1];
      }
    }
    // The estimate reads an end of a neighbor that lies inside the box's
    // span, and the same end as the box's of the nearest neighbor there.
    for (size_t i = first; i < last; i++) {
      const odb::Rect r = boxes[out[i]].rect;
      for (const bool at_lo : {true, false}) {
        const int x = at_lo ? lo(r, axis) : hi(r, axis);
        const int e = at_lo ? 0 : 1;
        const bool inside = int64_t{x} - d >= a0 && int64_t{x} + d <= a1;
        const bool runs_past = at_lo ? x <= a0 : x >= a1;
        if (inside
            || (runs_past && (gap(r) == over[e] || gap(r) == whole[e]))) {
          gatherNeighborEnd(r, at_lo, box, axis, high, bound, around, out);
        }
      }
    }
  }
}

void Evaluator::gatherNeighborEnd(const odb::Rect& neighbor,
                                  const bool at_lo,
                                  const EvalBox& box,
                                  const int axis,
                                  const bool high,
                                  const odb::Rect& bound,
                                  Surroundings& around,
                                  std::vector<int>& out) const
{
  const int l = box.layer;
  const int p = 1 - axis;
  const int width = std::min(hi(neighbor, p) - lo(neighbor, p),
                             hi(neighbor, axis) - lo(neighbor, axis));
  const int64_t end = at_lo ? lo(neighbor, axis) : hi(neighbor, axis);
  // The end's last width along the axis.
  const int64_t e0 = at_lo ? end : end - width;
  const int64_t e1 = at_lo ? end + width : end;
  // Touching the neighbor there, or facing the end across a gap. A box
  // that also touches `bound` touches this much of it, a slice of its edge
  // where the end lies outside.
  auto within = [&](const int64_t v, const int a) {
    return static_cast<int>(std::clamp<int64_t>(v, lo(bound, a), hi(bound, a)));
  };
  around.overlapping(l,
                     along(axis,
                           within(at_lo ? e0 - facing_reach_[l] : e0, axis),
                           within(at_lo ? e1 : e1 + facing_reach_[l], axis),
                           within(lo(neighbor, p), p),
                           within(hi(neighbor, p), p)),
                     out);
  // Beyond the neighbor beside the end, as far as the box's own reach goes.
  const int64_t room
      = high ? int64_t{hi(box.rect, p)} + lateral_reach_[l] - hi(neighbor, p)
             : int64_t{lo(neighbor, p)} + lateral_reach_[l] - lo(box.rect, p);
  if (room < 1) {
    return;
  }
  around.beside(
      l,
      {
          .rect = along(axis, e0, e1, lo(neighbor, p), hi(neighbor, p)),
          .axis = axis,
          .high = high,
          .min_gap = 1,
          .reach = clamped(room),
          .within = bound,
      },
      out);
}

void Evaluator::gatherOtherLayers(const EvalBox& box,
                                  const int axis,
                                  Surroundings& around,
                                  std::vector<int>& out) const
{
  const int l = box.layer;
  const int p = 1 - axis;
  const double overlap
      = options_.cover_overlap * (hi(box.rect, p) - lo(box.rect, p));
  for (int k = 0; k < layerCount(); k++) {
    if (k == l) {
      continue;
    }
    // Over the box, and beside it where parallel wires count.
    const int beside = std::abs(k - l) <= options_.diagonal_depth
                           ? diagonal_reach_[l][k]
                           : 0;
    around.overlapping(k, grown(box.rect, axis, 0, beside), out);
    if (crossing_reach_[l] <= 0) {
      continue;
    }
    for (const bool high : {false, true}) {
      around.past(k,
                  {
                      .rect = box.rect,
                      .axis = axis,
                      .high = high,
                      .reach = crossing_reach_[l],
                      .overlap = overlap,
                  },
                  out);
    }
  }
}

int Evaluator::layerOf(const fsv::Box& box) const
{
  for (int i = 0; i < layerCount(); i++) {
    const fsv::Stack::Conductor& c = stack_.conductor(layers_[i]);
    if (std::abs(c.bottom - box.lo[2]) < kEps
        && std::abs(c.top - box.hi[2]) < kEps) {
      return i;
    }
  }
  return -1;
}

void Evaluator::evaluate(const std::vector<EvalBox>& boxes,
                         const std::vector<int>& target,
                         const Candidates& candidates,
                         std::vector<Contribution>& out,
                         EvalCounts* counts) const
{
  EvalCounts unused;
  EvalCounts& count = counts != nullptr ? *counts : unused;
  const std::map<int, std::vector<Junction>> junctions
      = findJunctions(boxes, target, count);
  const Context context{
      .stack = stack_,
      .model = model_,
      .options = options_,
      .layers = layers_,
      .tables = tables_,
      .dbu = static_cast<double>(dbu_),
      .lateral_reach = lateral_reach_,
      .crossing_reach = crossing_reach_,
      .facing_reach = facing_reach_,
      .diagonal_reach = diagonal_reach_,
  };
  std::vector<int> near;
  for (const int i : target) {
    if (boxes[i].layer < 0) {
      continue;
    }
    count.wires++;
    near.clear();
    candidates(i, near);
    const odb::Rect& r = boxes[i].rect;
    if (r.dx() == r.dy()) {
      estimateSquare(i, boxes, near, context, out, count);
      continue;
    }
    Wire wire(i, boxes, near, context, out, count, r.dx() >= r.dy() ? 0 : 1);
    wire.estimate();
    const auto found = junctions.find(i);
    if (found != junctions.end()) {
      for (const Junction& j : found->second) {
        wire.addCorners(j.x0, j.x1, j.inner, j.outer);
      }
    }
  }
}

std::vector<int> mergePads(std::vector<EvalBox>& boxes, const size_t first)
{
  auto pad = [](const EvalBox& b) {
    return b.layer >= 0 && !b.pin
           && b.rect.maxDXDY() < 2 * int64_t{b.rect.minDXDY()};
  };
  // The pads by net, layer and left edge; each absorbs the pads after it
  // that start before it ends.
  std::vector<size_t> pads;
  for (size_t i = first; i < boxes.size(); i++) {
    if (pad(boxes[i])) {
      pads.push_back(i);
    }
  }
  std::ranges::sort(pads, [&](const size_t x, const size_t y) {
    const EvalBox& a = boxes[x];
    const EvalBox& b = boxes[y];
    return std::tuple(a.net, a.layer, a.rect.xMin(), x)
           < std::tuple(b.net, b.layer, b.rect.xMin(), y);
  });
  std::vector<bool> gone(boxes.size() - first, false);
  for (size_t pi = 0; pi < pads.size(); pi++) {
    const size_t i = pads[pi];
    if (gone[i - first]) {
      continue;
    }
    EvalBox& a = boxes[i];
    for (size_t pj = pi + 1; pj < pads.size(); pj++) {
      const EvalBox& b = boxes[pads[pj]];
      if (b.net != a.net || b.layer != a.layer
          || b.rect.xMin() > a.rect.xMax()) {
        break;
      }
      if (gone[pads[pj] - first] || !a.rect.overlaps(b.rect)) {
        continue;
      }
      odb::Rect bound = a.rect;
      bound.merge(b.rect);
      const double filled
          = static_cast<double>(a.rect.area())
            + static_cast<double>(b.rect.area())
            - static_cast<double>(a.rect.intersect(b.rect).area());
      if (filled >= kPadFill * static_cast<double>(bound.area())) {
        a.rect = bound;
        gone[pads[pj] - first] = true;
      }
    }
  }
  std::vector<int> from;
  size_t out = first;
  for (size_t i = first; i < boxes.size(); i++) {
    if (!gone[i - first]) {
      from.push_back(static_cast<int>(i));
      boxes[out++] = boxes[i];
    }
  }
  boxes.resize(out);
  return from;
}

NetEstimate estimate(const fsv::Geometry& geometry,
                     const fsv::Stack& stack,
                     const Model& model,
                     const NetIndex target,
                     const EvaluatorOptions& options,
                     const int dbu,
                     const NetIndex pins)
{
  const Evaluator evaluator(stack, model, dbu, options);
  NetEstimate est;
  std::vector<EvalBox> boxes;
  std::vector<int> mine;
  boxes.reserve(geometry.boxes().size());
  for (int b = 0; std::cmp_less(b, geometry.boxes().size()); b++) {
    const fsv::Box& box = geometry.boxes()[b];
    const NetIndex net = geometry.boxNet(b);
    const int layer = evaluator.layerOf(box);
    if (layer < 0) {
      // A via spans from one conductor's top to another's bottom.
      bool via = false;
      for (const fsv::Stack::Layer v : stack.viaLayers()) {
        if (!stack.via(v).lower.valid()) {
          continue;  // a substrate via would ground the net
        }
        const fsv::Stack::ZExtent z = stack.zExtent(v);
        if (std::abs(z.bottom - box.lo[2]) < kEps
            && std::abs(z.top - box.hi[2]) < kEps) {
          via = true;
        }
      }
      if (!via) {
        throw std::invalid_argument("a box of net " + geometry.netName(net)
                                    + " lies on no layer of the stack");
      }
      if (net == target) {
        est.vias++;
      }
    }
    auto units = [dbu](const double um) {
      const double v = std::round(um * dbu);
      if (std::abs(v) > std::numeric_limits<int>::max()) {
        throw std::invalid_argument("pex: a coordinate is too far out for "
                                    + std::to_string(dbu) + " units per µm");
      }
      return static_cast<int>(v);
    };
    boxes.push_back({
        .net = net,
        .layer = layer,
        .rect = odb::Rect(units(box.lo[0]),
                          units(box.lo[1]),
                          units(box.hi[0]),
                          units(box.hi[1])),
    });
  }
  // Pins are marked before the merge, which leaves them as they are.
  if (pins != kNullNetIndex) {
    for (EvalBox& b : boxes) {
      if (b.net == pins) {
        b.net = target;
        b.pin = true;
      }
    }
  }
  mergePads(boxes);
  for (int b = 0; std::cmp_less(b, boxes.size()); b++) {
    if (boxes[b].net == target && !boxes[b].pin) {
      mine.push_back(b);
    }
  }
  const int n = static_cast<int>(boxes.size());
  std::vector<Contribution> parts;
  evaluator.evaluate(
      boxes,
      mine,
      [n](int, std::vector<int>& out) {
        out.resize(n);
        std::iota(out.begin(), out.end(), 0);
      },
      parts,
      &est);
  for (const Contribution& c : parts) {
    if (c.other < 0) {
      est.ground += c.value;
      est.ground_sources[static_cast<size_t>(c.ground)] += c.value;
    } else {
      const NetIndex net = boxes[c.other].net;
      est.couplings[net] += c.value;
      est.sources[net][static_cast<size_t>(c.source)] += c.value;
    }
  }
  return est;
}

}  // namespace pex

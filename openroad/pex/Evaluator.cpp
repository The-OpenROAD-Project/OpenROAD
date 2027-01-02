// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "openroad/pex/Evaluator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "fsv/Geometry.h"
#include "fsv/Stack.h"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "openroad/pex/CoverMap.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/Patterns.h"
#include "openroad/pex/Surroundings.h"

namespace pex {

double NetEstimate::total() const
{
  double sum = ground;
  for (const auto& [net, coupling] : couplings) {
    sum += coupling;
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
  const std::string& name = names[layer];
  auto lateralAt = [&](const int below, const int above) {
    return model.lateral(
        {.layer = name, .below = nameOf(below), .above = nameOf(above)});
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
  const size_t pairs = static_cast<size_t>(count_ + 1) * (count_ + 1);
  lateral_.resize(pairs);
  end_.resize(pairs);
  for (int below = -1; below < count_; below++) {
    for (int above = -1; above < count_; above++) {
      Lateral lateral{
          .table = lateralAt(below, above),
          .below = below,
          .above = above,
      };
      if (lateral.table == nullptr) {
        if (above >= 0 && lateralAt(below, -1) != nullptr) {
          lateral
              = {.table = lateralAt(below, -1), .below = below, .above = -1};
        } else if (below >= 0 && lateralAt(-1, above) != nullptr) {
          lateral
              = {.table = lateralAt(-1, above), .below = -1, .above = above};
        } else {
          lateral = {.table = lateralAt(-1, -1), .below = -1, .above = -1};
        }
      }
      lateral.grid = gridOf(lateral.table);
      lateral_[pair(below, above)] = lateral;
      const LateralKey end_key{
          .layer = name,
          .below = nameOf(lateral.below),
          .above = nameOf(lateral.above),
      };
      End end{
          .table = model.end(end_key),
          .below = lateral.below,
          .above = lateral.above,
      };
      if (end.table == nullptr) {
        const LateralKey open{.layer = name, .below = "", .above = ""};
        end = {.table = model.end(open), .below = -1, .above = -1};
      }
      end_[pair(below, above)] = end;
    }
  }
  grid_count_ = static_cast<int>(grids.size());
  findCoverTables(stack, model, layers);
}

std::string LayerTables::nameOf(const int layer) const
{
  return layer < 0 ? std::string() : names_[layer];
}

void LayerTables::findCoverTables(const fsv::Stack& stack,
                                  const Model& model,
                                  const std::vector<fsv::Stack::Layer>& layers)
{
  const std::string& name = names_[layer_];
  auto indexOf = [&](const std::string& key) {
    if (key.empty()) {
      return -1;
    }
    const auto it = std::ranges::find(names_, key);
    if (it == names_.end()) {
      throw std::invalid_argument("pex: the model's layer " + key
                                  + " is not a conductor of the stack");
    }
    return static_cast<int>(it - names_.begin());
  };
  const size_t pairs = static_cast<size_t>(count_ + 1) * (count_ + 1);
  const CoverMap map(stack, model, layers[layer_]);
  parts_.resize(count_ + 1);
  crossing_covers_.resize(count_);
  crossing_.assign(pairs, nullptr);
  diagonal_.assign(pairs, nullptr);
  for (int cover = -1; cover < count_; cover++) {
    const fsv::Stack::Layer cover_layer
        = cover < 0 ? fsv::Stack::Layer() : layers[cover];
    for (const CoverMap::Part& part : map.resolve(cover_layer)) {
      parts_[cover + 1].push_back(
          {.layer = indexOf(part.key), .weight = part.weight});
    }
    if (cover < 0) {
      continue;
    }
    crossing_covers_[cover] = map.crossingCover(cover_layer);
    for (int opposite = -1; opposite < count_; opposite++) {
      crossing_[pair(cover, opposite)] = model.crossing({
          .layer = name,
          .cover = crossing_covers_[cover],
          .opposite = nameOf(opposite),
      });
      diagonal_[pair(cover, opposite)] = model.diagonal({
          .layer = name,
          .other = names_[cover],
          .opposite = nameOf(opposite),
      });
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

// A box's extent along an axis, in database units.
int lo(const EvalBox& b, const odb::Orientation2D axis)
{
  return b.rect.low(axis);
}

int hi(const EvalBox& b, const odb::Orientation2D axis)
{
  return b.rect.high(axis);
}

// A pad rather than a wire: not twice as long as wide.
bool isPad(const odb::Rect& rect)
{
  return rect.maxDXDY() < 2 * int64_t{rect.minDXDY()};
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
  int64_t reach_lo = std::numeric_limits<int>::min();
  int64_t reach_hi = std::numeric_limits<int>::max();
  // Behind crossings, a farther layer covering the piece: it, not open,
  // is what the rest of the piece sees.
  int rest = -1;
  std::map<int, double> rest_nets;
  int64_t rest_reach_lo = 0;
  int64_t rest_reach_hi = 0;
};

// Along the wire and across it, in database units.
struct Run
{
  int box;
  int along_lo;  // over the wire; the whole box when past an end
  int along_hi;
  int box_lo;  // the whole box
  int box_hi;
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
  int along_lo;
  int along_hi;
};

// The span at an end of a wire over [end_lo, end_hi] over which the end's
// covers and neighbors are taken: a nanometer, within half the wire's
// length.
int spanAtEnd(const double dbu, const int end_lo, const int end_hi)
{
  const int nm = std::max(1, static_cast<int>(std::lround(dbu / 1000)));
  return std::max(1, std::min(nm, (end_hi - end_lo) / 2));
}

// An end of a box along a wire beside it, as that wire sees it.
struct BoxEnd
{
  int at = 0;  // where the end lies along the wire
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
  int64_t distance = 0;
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

// Finds the runs flanking [span_lo, span_hi], unless `flanks` holds them.
void findFlanks(const std::vector<Run>& runs,
                const int span_lo,
                const int span_hi,
                Flanks& flanks)
{
  if (flanks.found) {
    return;
  }
  flanks.found = true;
  for (int k = 0; std::cmp_less(k, runs.size()); k++) {
    const Run& run = runs[k];
    if (run.along_hi <= span_lo
        && (flanks.before < 0 || run.along_hi > runs[flanks.before].along_hi)) {
      flanks.before = k;
    }
    if (run.along_lo >= span_hi
        && (flanks.after < 0 || run.along_lo < runs[flanks.after].along_lo)) {
      flanks.after = k;
    }
  }
}

// Scales weights to sum to 1, when any is positive.
void normalize(std::map<int, double>& weights)
{
  double sum = 0;
  for (const auto& [key, weight] : weights) {
    sum += weight;
  }
  if (sum > 0) {
    for (auto& [key, weight] : weights) {
      weight /= sum;
    }
  }
}

// Two partial covers of one layer mixed, `other` by `mix`: the shares,
// and the boxes by their part of the coupling.
Cover blend(const Cover& base, const Cover& other, const double mix)
{
  Cover out = base;
  out.share = ((1 - mix) * base.share) + (mix * other.share);
  out.cross = ((1 - mix) * base.cross) + (mix * other.cross);
  out.nets.clear();
  for (const auto& [net, weight] : base.nets) {
    out.nets[net] += (1 - mix) * base.cross * weight;
  }
  for (const auto& [net, weight] : other.nets) {
    out.nets[net] += mix * other.cross * weight;
  }
  double sum = 0;
  for (const auto& [net, weight] : out.nets) {
    sum += weight;
  }
  for (auto& [net, weight] : out.nets) {
    weight = sum > 0 ? weight / sum : 0;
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

// One wire of the target, along `axis`, with what lies around it: the
// boxes `near` (indices into `boxes`, ascending) within its layer's reach.
class Wire
{
 public:
  Wire(const int self,
       const std::vector<EvalBox>& boxes,
       const std::vector<int>& near,
       const Context& context,
       std::vector<Contribution>& out,
       EvalCounts& counts,
       const odb::Orientation2D axis)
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
        along_(axis),
        across_(along_.turn_90()),
        end_lo_(lo(shape_, along_)),
        end_hi_(hi(shape_, along_)),
        side_lo_(lo(shape_, across_)),
        side_hi_(hi(shape_, across_)),
        width_(side_hi_ - side_lo_),
        width_um_(width_ / dbu_)
  {
    collect();
  }

  // Adds the wire's pieces and line ends.
  void estimate();

  // The corners where another wire of the net meets this one over [span_lo,
  // span_hi] along it: `inner` inner and `outer` outer corners, with the covers
  // there. The parts to the planes go to the covering nets as a line
  // end's do.
  void addCorners(int span_lo, int span_hi, int inner, int outer) const;

 private:
  // The span at an end over which its covers and neighbors are taken.
  int endSpan() const { return spanAtEnd(dbu_, end_lo_, end_hi_); }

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

  // The elementary piece starting at `point` among the sorted `candidates`
  // inside the wire (piece p runs from candidate p - 1 to candidate p),
  // or one past the last piece at the wire's end.
  int pieceAt(const std::vector<int>& candidates, int point) const;

  // Marks in `keep` the candidates where a run of a layer starts or ends
  // that no run of a layer between it and the wire covers across.
  void keepRunEdges(const std::vector<int>& candidates,
                    std::vector<bool>& keep) const;

  // Adds `box`, across the wire, as a run of its layer over [along_lo,
  // along_hi] along the wire.
  void addRun(int box, int along_lo, int along_hi);

  // A box past an end of the wire: kept in `past_start` or `past_end` when
  // it is the nearest on its layer covering the wire's line there.
  void notePast(int box,
                std::map<int, int>& past_start,
                std::map<int, int>& past_end) const;

  // Whether a box of the net counts an overlap with this wire rather than
  // this wire: never a pin; between two wires the longer one, or the first
  // of two as long; between a pad (not twice as long as wide) and a wire,
  // the wider across the wire, or the wire when they are as wide; between
  // two pads the wider one, then the longer, then the first.
  bool dominates(int box) const;

  bool insideOther(const int span_lo, const int span_hi) const
  {
    for (const auto& [inside_lo, inside_hi] : inside_) {
      if (inside_lo <= span_lo && inside_hi >= span_hi) {
        return true;
      }
    }
    return false;
  }

  // The nearest neighbor on a side over a piece.
  static const Lateral* nearest(const std::vector<Lateral>& side,
                                const int span_lo,
                                const int span_hi)
  {
    const Lateral* best = nullptr;
    for (const Lateral& neighbor : side) {
      if (neighbor.along_lo <= span_lo && neighbor.along_hi >= span_hi
          && (best == nullptr || neighbor.gap < best->gap)) {
        best = &neighbor;
      }
    }
    return best;
  }

  // The same over a span of the wire, from the pieces when they are set:
  // a span within a piece has the piece's neighbors.
  const Lateral* nearestBeside(bool right_side, int span_lo, int span_hi) const;

  bool coveredOn(int layer, int span_lo, int span_hi) const;

  // The covers below and above a span, each side's crossings sharing as
  // they do with the other side's cover.
  std::pair<Cover, Cover> coversOn(int span_lo, int span_hi) const;

  // The cover on a side: the nearest layer with a run over the piece, or
  // else the layer whose crossings keep the largest share.
  // A side's crossings keep less where a cover on the other side pulls
  // the field to it: with `other`, the crossing table with a plane on that
  // cover's layer blends in by its share.
  // `spacing_left` and `spacing_right` are the span's neighbor spacings in µm
  // (negative: none).
  Cover coverOn(bool below,
                int span_lo,
                int span_hi,
                double spacing_left,
                double spacing_right,
                const Cover* other = nullptr) const;

  // The share of a layer's crossings over a piece [span_lo, span_hi] that no
  // run covers: from the nearest run before and after, through the one-sided
  // shares integrated over the piece, each as much as the run reaches past
  // the wire's sides keeps (Model::crossingReach).
  // The crossing table is `table`, one of `layer`'s (LayerTables::crossing),
  // at the piece's neighbor spacings `left` and `right` in µm (negative:
  // none); the reach is that of `layer`'s table with no plane opposite.
  // `flanks` is the piece's on the layer, filled in as found.
  Cover partialCover(int layer,
                     const CrossingTable* table,
                     const std::vector<Run>& runs,
                     int span_lo,
                     int span_hi,
                     double left,
                     double right,
                     Flanks& flanks) const;

  // What a layer's runs `runs` give the span [span_lo, span_hi] with neighbor
  // spacings `spacing_left` and `spacing_right`: the run covering all of it (an
  // index into runs, or -1), else the partial cover of its crossings with no
  // plane opposite, and the runs that gives it, for the layer's other crossing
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
               int span_lo,
               int span_hi,
               double spacing_left,
               double spacing_right) const;

  // The cover of a run of `layer` over the whole span, which depends only
  // on the run (its `index` in runs_): its reach joined with the layer's
  // runs touching it, and, when the joined runs only cross the wire, the
  // share a crossing keeps.
  const Cover& fullCover(int layer, size_t index) const;

  // The weighted cover states of a piece: (rest, 1 - share) and (layer,
  // share) on each side, where rest is open unless a farther layer covers
  // the piece behind crossings; the layers resolved onto the model's
  // tabulated covers. f gets the state's key, its weight, and whether each
  // side is covered by the nearer layer in it.
  template <class F>
  void forStates(const Cover& below, const Cover& above, F&& f) const;

  // The lateral blend over the cover states, the covers' couplings, and
  // the parallel wires on nearby layers beside the piece.
  void addPiece(int span_lo,
                int span_hi,
                const Cover& below,
                const Cover& above) const;

  // The result of `key`'s lateral table for the wire at gaps spacing_left and
  // spacing_right.
  LateralCap lateralCap(const LayerTables::Lateral& key,
                        double spacing_left,
                        double spacing_right) const;
  // Where the gaps spacing_left and spacing_right fall on a crossing table's
  // columns.
  CrossingSides sidesOn(const CrossingTable& table,
                        double spacing_left,
                        double spacing_right) const;
  PieceCaps pieceCaps(const Cover& below,
                      const Cover& above,
                      double spacing_left,
                      double spacing_right) const;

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
  void addDiagonals(int span_lo,
                    int span_hi,
                    double spacing_left,
                    double spacing_right,
                    const Cover& below,
                    const Cover& above,
                    double ground_below_only,
                    double ground_above_only,
                    double& coupling_left,
                    double& coupling_right,
                    double& to_below,
                    double& to_above) const;

  // The part of the parallel wires on `layer` that the layers between
  // leave open beside the piece: none where a box covers it, the
  // crossings' share otherwise.
  double openTo(int layer,
                int span_lo,
                int span_hi,
                double spacing_left,
                double spacing_right) const;

  // The nearest wire on `layer` on one side of the piece, over all of it
  // and within the diagonal table's gaps: its box (or -1) and gap.
  std::pair<int, int> nearestParallel(int layer,
                                      int span_lo,
                                      int span_hi,
                                      bool right_side) const;

  // The diagonal table with the parallel wire on `layer` on the wire's
  // right or left, the table with a plane on the `opposite` cover blending
  // in by its share.
  DiagonalCap diagonalCap(int layer,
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

  // A line end at `end_at`, unless something of the net on this layer touches
  // the end face (a wire continuing, or one meeting it at a corner); its
  // excess takes the end piece's cover states.
  void addEnd(int end_at, const Cover& below, const Cover& above) const;

  // Whether a shape of the net on another layer, or a via, overlaps the
  // end's last width [tip_lo, tip_hi].
  bool reachedFromOtherLayer(int tip_lo, int tip_hi) const;

  // Whether something of the net on this layer touches the end face at
  // `end_at`: a wire continuing, or a shape flush against a side over the end's
  // last width [tip_lo, tip_hi], which makes the end the outer corner of a
  // bend. A pin joins nothing: the end on it stays, as if the pin stood a
  // spacing off.
  bool endJoined(int end_at, int tip_lo, int tip_hi) const;

  // Whether the wire keeps the end at `end_at` that `box`, of its net and
  // layer, reaches: a pad and a wire, one within the other's width, that
  // end there together have one line end between them, and the one that
  // counts their overlap keeps it.
  bool keepsSharedEnd(int box, int end_at) const;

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
  int extension(const Lateral& neighbor, bool on_left, bool at_lo) const;

  // The end at `end_at` where the net turns to one side: no end of the wire,
  // but a neighbor that runs past it on the other side takes the wire as ending
  // there, as wide as what joins it (see extendNeighbors). The same part of the
  // end tables couples to that neighbor, out of the ground, so that both nets
  // see the same coupling; with it what the wire couples to the neighbor along
  // the corner, where a longer box of the net counts the wire.
  void addBendEnd(int end_at, const Cover& below, const Cover& above) const;

  // What a neighbor at the end at `end_at` keeps of its part of the end's
  // coupling, `coupling`, where the wire's coupling to it per unit length
  // is `per_length`: less when the neighbor itself ends a little past the
  // end, none when the two end together.
  double keptAtEnd(const Lateral& neighbor,
                   int end_at,
                   double coupling,
                   double per_length) const;

  // The nearest shape on the layer beyond the end face at `end_at`, over the
  // part of the face it overlaps: its box (or -1) and gap.
  std::pair<int, int> facingAt(int end_at) const;

  EndCaps endCaps(const Cover& below,
                  const Cover& above,
                  const Lateral* left_neighbor,
                  const Lateral* right_neighbor,
                  double faced,
                  int gap) const;

  // The end with the neighbors at it, blended over the facing wire's
  // presence, but for the neighbors' parts, which are those with nothing
  // facing the end: addEnd shortens them as a neighbor's extension is. The
  // tables' neighbors run past the end; one that ends where the wire does or a
  // little past takes their end too, which the field solver puts 15-18% above
  // its own but below the end with no neighbor.
  EndCap endCap(const EndTable& table,
                const Lateral* left_neighbor,
                const Lateral* right_neighbor,
                double faced,
                int gap) const;

  // The tables' planes run on past the end. A cover stopping short of
  // that takes a part as far as it reaches past the end face at `end_at`,
  // against its distance from the wire.
  double reachPast(int end_at,
                   int layer,
                   int64_t reach_lo,
                   int64_t reach_hi,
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
  const odb::Orientation2D along_;
  const odb::Orientation2D across_;
  const int end_lo_;
  const int end_hi_;
  const int side_lo_;
  const int side_hi_;
  const int width_;
  const double width_um_;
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
    double spacing_left = std::numeric_limits<double>::quiet_NaN();
    double spacing_right = std::numeric_limits<double>::quiet_NaN();
    std::vector<std::optional<LateralPoint>> points;
    std::vector<std::pair<const LateralTable*, LateralCap>> caps;
  };
  mutable LateralLookups lateral_lookups_;
  // The same for the crossing tables: where the last piece's gaps fall on
  // each table's columns.
  struct CrossingLookups
  {
    double spacing_left = std::numeric_limits<double>::quiet_NaN();
    double spacing_right = std::numeric_limits<double>::quiet_NaN();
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
  const int end_span = endSpan();
  const auto [start_below, start_above] = coversOn(end_lo_, end_lo_ + end_span);
  addEnd(end_lo_, start_below, start_above);
  const auto [end_below, end_above] = coversOn(end_hi_ - end_span, end_hi_);
  addEnd(end_hi_, end_below, end_above);
}

void Wire::addCorners(const int span_lo,
                      const int span_hi,
                      const int inner,
                      const int outer) const
{
  at_ = (span_lo + span_hi) / 2.0;
  const auto [below, above] = coversOn(span_lo, span_hi);
  double total = 0;
  double plane_below = 0;
  double plane_above = 0;
  double rest_below = 0;
  double rest_above = 0;
  forStates(
      below,
      above,
      [&](const State& state,
          const double weight,
          const bool covered_below,
          const bool covered_above) {
        const Corners corners = Model::corners(
            tables_.endTable(tables_.end(state.below, state.above)), width_um_);
        const double to_total
            = (inner * corners.inner.total) + (outer * corners.outer.total);
        const double to_below
            = (inner * corners.inner.below) + (outer * corners.outer.below);
        const double to_above
            = (inner * corners.inner.above) + (outer * corners.outer.above);
        total += weight * to_total;
        if (covered_below) {
          plane_below += weight / below.share * to_below;
        } else {
          rest_below += weight * to_below;
        }
        if (covered_above) {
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
  for (const int box : near_) {
    if (box == self_) {
      continue;
    }
    const EvalBox& shape = boxes_[box];
    if (shape.layer == shape_.layer) {
      same_layer_.push_back(box);
    } else if (shape.net == net_) {
      net_other_layers_.push_back(box);
    }
    const int overlap_lo = std::max(end_lo_, lo(shape, along_));
    const int overlap_hi = std::min(end_hi_, hi(shape, along_));
    if (overlap_hi <= overlap_lo) {
      notePast(box, past_start, past_end);
      continue;
    }
    if (shape.layer == shape_.layer) {
      if (hi(shape, across_) <= side_lo_) {
        if (side_lo_ - hi(shape, across_) > lateral_reach_) {
          continue;
        }
        left_.push_back({
            .box = box,
            .gap = side_lo_ - hi(shape, across_),
            .along_lo = overlap_lo,
            .along_hi = overlap_hi,
        });
        continue;  // cut where the wire sees it end
      }
      if (lo(shape, across_) >= side_hi_) {
        if (lo(shape, across_) - side_hi_ > lateral_reach_) {
          continue;
        }
        right_.push_back({
            .box = box,
            .gap = lo(shape, across_) - side_hi_,
            .along_lo = overlap_lo,
            .along_hi = overlap_hi,
        });
        continue;
      }
      if (shape.net != shape_.net || lo(shape, across_) > side_lo_
          || hi(shape, across_) < side_hi_ || !dominates(box)) {
        continue;  // overlapping on the same layer: a junction
      }
      // A box of the net across the wire's whole width that counts the
      // overlap.
      inside_.emplace_back(overlap_lo, overlap_hi);
    } else if (shape.layer >= 0) {
      if (std::abs(shape.layer - shape_.layer) <= options_.diagonal_depth
          && std::max(lo(shape, across_) - side_hi_,
                      side_lo_ - hi(shape, across_))
                 <= diagonal_reach_[shape.layer]) {
        parallels_[shape.layer].push_back(box);
      }
      const int overlap = std::min(side_hi_, hi(shape, across_))
                          - std::max(side_lo_, lo(shape, across_));
      if (overlap < options_.cover_overlap * width_) {
        // Beside the wire: a diagonal candidate on a nearby layer, within
        // its table's gaps.
        if (std::abs(shape.layer - shape_.layer) > options_.diagonal_depth
            || std::max(lo(shape, across_) - side_hi_,
                        side_lo_ - hi(shape, across_))
                   > diagonal_reach_[shape.layer]) {
          continue;
        }
      } else {
        addRun(box, overlap_lo, overlap_hi);
      }
    } else {
      continue;
    }
    candidates.push_back(overlap_lo);
    candidates.push_back(overlap_hi);
  }
  for (const auto* past : {&past_start, &past_end}) {
    for (const auto& [layer, box] : *past) {
      addRun(box, lo(boxes_[box], along_), hi(boxes_[box], along_));
    }
  }
  indexNeighbors();
  extendNeighbors();
  pruneCuts(candidates);
}

void Wire::addRun(const int box, const int along_lo, const int along_hi)
{
  const EvalBox& shape = boxes_[box];
  runs_[shape.layer].push_back({
      .box = box,
      .along_lo = along_lo,
      .along_hi = along_hi,
      .box_lo = lo(shape, along_),
      .box_hi = hi(shape, along_),
      .past_lo = side_lo_ - lo(shape, across_),
      .past_hi = hi(shape, across_) - side_hi_,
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

int Wire::pieceAt(const std::vector<int>& candidates, const int point) const
{
  if (point >= end_hi_) {
    return static_cast<int>(candidates.size()) + 1;
  }
  return static_cast<int>(std::ranges::upper_bound(candidates, point)
                          - candidates.begin());
}

void Wire::addNeighborEnds(std::vector<int>& points) const
{
  for (const std::vector<Lateral>* side : {&left_, &right_}) {
    for (const Lateral& neighbor : *side) {
      points.push_back(neighbor.along_lo);
      points.push_back(neighbor.along_hi);
    }
  }
  std::ranges::sort(points);
  const auto [first, last] = std::ranges::unique(points);
  points.erase(first, last);
  std::erase_if(points, [&](const int point) {
    return point <= end_lo_ || point >= end_hi_;
  });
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
    for (const Lateral& neighbor : right_side ? right_ : left_) {
      spans.push_back({
          .from = pieceAt(points, neighbor.along_lo),
          .to = pieceAt(points, neighbor.along_hi),
          .gap = neighbor.gap,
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
  cuts_.assign(1, end_lo_);
  cuts_.insert(cuts_.end(), points.begin(), points.end());
  cuts_.push_back(end_hi_);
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
  for (const auto& [layer, boxes] : parallels_) {
    for (const bool right_side : {false, true}) {
      spans.clear();
      for (const int box : boxes) {
        const EvalBox& shape = boxes_[box];
        const int gap = right_side ? lo(shape, across_) - side_hi_
                                   : side_lo_ - hi(shape, across_);
        // Out of the table's gaps: never nearest, kept for the order.
        if (2 * int64_t{gap} < -width_ || gap > diagonal_reach_[layer]) {
          spans.push_back({.from = 0, .to = 0, .gap = 0});
          continue;
        }
        spans.push_back({
            .from = pieceAt(candidates, std::max(end_lo_, lo(shape, along_))),
            .to = pieceAt(candidates, std::min(end_hi_, hi(shape, along_))),
            .gap = gap,
        });
      }
      markChanges(nearest.find(spans, pieces), keep);
    }
  }
  for (const auto& [inside_lo, inside_hi] : inside_) {
    for (const int edge : {inside_lo, inside_hi}) {
      const auto it = std::ranges::lower_bound(candidates, edge);
      if (it != candidates.end() && *it == edge) {
        keep[it - candidates.begin()] = true;
      }
    }
  }
  keepRunEdges(candidates, keep);
  // A piece between cuts has the neighbors of its first elementary piece.
  cuts_ = {end_lo_};
  beside_ = {{{beside[0][0]}, {beside[1][0]}}};
  for (size_t c = 0; c < candidates.size(); c++) {
    if (keep[c]) {
      cuts_.push_back(candidates[c]);
      beside_[0].push_back(beside[0][c + 1]);
      beside_[1].push_back(beside[1][c + 1]);
    }
  }
  cuts_.push_back(end_hi_);
}

const Lateral* Wire::nearestBeside(const bool right_side,
                                   const int span_lo,
                                   const int span_hi) const
{
  const std::vector<Lateral>& side = right_side ? right_ : left_;
  if (span_lo < span_hi && !cuts_.empty()) {
    const auto after = std::ranges::upper_bound(cuts_, span_lo);
    if (after != cuts_.begin() && after != cuts_.end() && span_hi <= *after) {
      const int index = beside_[right_side ? 1 : 0][after - cuts_.begin() - 1];
      return index < 0 ? nullptr : &side[index];
    }
  }
  return nearest(side, span_lo, span_hi);
}

void Wire::keepRunEdges(const std::vector<int>& candidates,
                        std::vector<bool>& keep) const
{
  // Per layer, the runs over each piece, those ending at each bound (piece
  // p starts at bound p), and whether a run starts or ends there.
  const int pieces = static_cast<int>(candidates.size()) + 1;
  const int layer_count = static_cast<int>(layers_.size());
  std::vector<std::vector<int>> over(layer_count);
  std::vector<std::vector<int>> ending(layer_count);
  std::vector<std::vector<bool>> edge(layer_count);
  for (const auto& [layer, runs] : runs_) {
    std::vector<int> diff(pieces + 1, 0);
    ending[layer].assign(pieces + 1, 0);
    edge[layer].assign(pieces + 1, false);
    for (const Run& run : runs) {
      if (run.along_hi <= end_lo_ || run.along_lo >= end_hi_) {
        continue;
      }
      const int from = pieceAt(candidates, run.along_lo);
      const int to = pieceAt(candidates, run.along_hi);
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
    const int bound = static_cast<int>(c) + 1;
    for (const auto& [layer, runs] : runs_) {
      if (keep[c] || !edge[layer][bound]) {
        continue;
      }
      const int step = layer < shape_.layer ? -1 : 1;
      bool shielded = false;
      for (int between = shape_.layer + step; between != layer && !shielded;
           between += step) {
        shielded = !over[between].empty()
                   && over[between][c] - ending[between][bound] > 0;
      }
      keep[c] = !shielded;
    }
  }
}

void Wire::notePast(const int box,
                    std::map<int, int>& past_start,
                    std::map<int, int>& past_end) const
{
  const EvalBox& shape = boxes_[box];
  const int overlap = std::min(side_hi_, hi(shape, across_))
                      - std::max(side_lo_, lo(shape, across_));
  if (shape.layer < 0 || shape.layer == shape_.layer
      || overlap < options_.cover_overlap * width_) {
    return;
  }
  if (hi(shape, along_) <= end_lo_
      && end_lo_ - hi(shape, along_) <= crossing_reach_) {
    auto [it, fresh] = past_start.try_emplace(shape.layer, box);
    if (!fresh && hi(shape, along_) > hi(boxes_[it->second], along_)) {
      it->second = box;
    }
  } else if (lo(shape, along_) >= end_hi_
             && lo(shape, along_) - end_hi_ <= crossing_reach_) {
    auto [it, fresh] = past_end.try_emplace(shape.layer, box);
    if (!fresh && lo(shape, along_) < lo(boxes_[it->second], along_)) {
      it->second = box;
    }
  }
}

bool Wire::coveredOn(const int layer,
                     const int span_lo,
                     const int span_hi) const
{
  const auto it = runs_.find(layer);
  if (it == runs_.end()) {
    return false;
  }
  for (const Run& run : it->second) {
    if (run.along_lo <= span_lo && run.along_hi >= span_hi) {
      return true;
    }
  }
  return false;
}

std::pair<Cover, Cover> Wire::coversOn(const int span_lo,
                                       const int span_hi) const
{
  // The neighbors over the span, which hold the crossings' reach.
  const Lateral* left_neighbor = nearestBeside(false, span_lo, span_hi);
  const Lateral* right_neighbor = nearestBeside(true, span_lo, span_hi);
  const double spacing_left
      = left_neighbor == nullptr ? -1 : left_neighbor->gap / dbu_;
  const double spacing_right
      = right_neighbor == nullptr ? -1 : right_neighbor->gap / dbu_;
  const Cover below
      = coverOn(true, span_lo, span_hi, spacing_left, spacing_right);
  const Cover above
      = coverOn(false, span_lo, span_hi, spacing_left, spacing_right);
  return {
      coverOn(true, span_lo, span_hi, spacing_left, spacing_right, &above),
      coverOn(false, span_lo, span_hi, spacing_left, spacing_right, &below)};
}

Cover Wire::partialCover(const int layer,
                         const CrossingTable* table,
                         const std::vector<Run>& runs,
                         const int span_lo,
                         const int span_hi,
                         const double left,
                         const double right,
                         Flanks& flanks) const
{
  Cover cover;
  cover.layer = layer;
  if (table == nullptr) {
    return cover;
  }
  findFlanks(runs, span_lo, span_hi, flanks);
  const double length = (span_hi - span_lo) / dbu_;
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
  auto kept = [&](const int64_t distance, KeptAt& edge, const bool shared) {
    if (edge.table == table && edge.distance == distance && edge.left == left
        && edge.right == right) {
      return edge.kept;
    }
    const CrossingShare share
        = Model::crossingKept(*table, distance / dbu_, sides);
    if (shared) {
      edge = {
          .table = table,
          .distance = distance,
          .left = left,
          .right = right,
          .kept = share,
      };
    }
    return share;
  };
  // The one-sided share integrated from a crossing's edge over [near, far]
  // (both at least 0), as much as the crossing's reach keeps.
  auto add = [&](const Run& run,
                 const int64_t near,
                 const int64_t far,
                 const bool before,
                 std::optional<CrossingShare>& reach) {
    KeptAt& edge = edges[before ? 0 : 1];
    // The edge shared with the last piece first, before this piece's
    // takes its place.
    const CrossingShare last = kept(before ? near : far, edge, false);
    const CrossingShare next = kept(before ? far : near, edge, true);
    const CrossingShare& kept_near = before ? last : next;
    const CrossingShare& kept_far = before ? next : last;
    if (!reach.has_value()) {
      const double near_um = near / dbu_;
      const double far_um = far / dbu_;
      const double past_lo = run.past_lo / dbu_;
      const double past_hi = run.past_hi / dbu_;
      // The reach's kept amounts are the plain table's, found above for it.
      if (table == &plain) {
        reach = Model::crossingReachKept(
            plain, near_um, far_um, past_lo, past_hi, kept_near, kept_far);
      } else {
        reach = Model::crossingReach(
            plain, plain, near_um, far_um, past_lo, past_hi, left, right);
      }
    }
    const double coupling = reach->cross * (kept_far.cross - kept_near.cross);
    total += reach->total * (kept_far.total - kept_near.total);
    cross += coupling;
    cover.nets[run.box] += coupling;
  };
  if (flanks.before >= 0) {
    const Run& before = runs[flanks.before];
    add(before,
        int64_t{span_lo} - before.along_hi,
        int64_t{span_hi} - before.along_hi,
        true,
        flanks.reach_before);
  }
  if (flanks.after >= 0) {
    const Run& after = runs[flanks.after];
    add(after,
        int64_t{after.along_lo} - span_hi,
        int64_t{after.along_lo} - span_lo,
        false,
        flanks.reach_after);
  }
  cover.share = total / (2 * length);
  cover.cross = cross / (2 * length);
  normalize(cover.nets);
  return cover;
}

Wire::Scan& Wire::scanOn(const int layer,
                         const std::vector<Run>& runs,
                         const int span_lo,
                         const int span_hi,
                         const double spacing_left,
                         const double spacing_right) const
{
  if (scan_key_ != std::tuple{span_lo, span_hi, spacing_left, spacing_right}
      || scans_.empty()) {
    scan_key_ = {span_lo, span_hi, spacing_left, spacing_right};
    scans_.assign(layers_.size(), {});
  }
  Scan& scan = scans_[layer];
  if (scan.done) {
    return scan;
  }
  scan.done = true;
  for (size_t k = 0; k < runs.size(); k++) {
    if (runs[k].along_lo <= span_lo && runs[k].along_hi >= span_hi) {
      scan.full = static_cast<int>(k);
      return scan;
    }
  }
  scan.plain = partialCover(layer,
                            tables_.crossing(layer),
                            runs,
                            span_lo,
                            span_hi,
                            spacing_left,
                            spacing_right,
                            scan.flanks);
  return scan;
}

const Cover& Wire::fullCover(const int layer, const size_t index) const
{
  const std::vector<Run>& runs = runs_.at(layer);
  std::vector<std::optional<Cover>>& covers = full_[layer];
  covers.resize(runs.size());
  std::optional<Cover>& slot = covers[index];
  if (slot.has_value()) {
    return slot.value();
  }
  const Run& run = runs[index];
  Cover full;
  full.layer = layer;
  full.share = full.cross = 1;
  full.nets[run.box] = 1;
  full.reach_lo = run.box_lo;
  full.reach_hi = run.box_hi;
  for (bool grew = true; grew;) {
    grew = false;
    for (const Run& other : runs) {
      if (other.box_lo <= full.reach_hi && other.box_hi >= full.reach_lo
          && (other.box_lo < full.reach_lo || other.box_hi > full.reach_hi)) {
        full.reach_lo = std::min<int64_t>(full.reach_lo, other.box_lo);
        full.reach_hi = std::max<int64_t>(full.reach_hi, other.box_hi);
        grew = true;
      }
    }
  }
  // A box crossing the wire keeps as much of a plane's effect as it runs
  // past the wire's sides; under the crossing that does not depend on the
  // neighbors.
  const CrossingTable* plain = tables_.crossing(layer);
  if (full.reach_hi - full.reach_lo
          <= int64_t{run.past_lo} + run.past_hi + width_
      && plain != nullptr) {
    const CrossingShare reach = Model::crossingReach(
        *plain, *plain, 0, 0, run.past_lo / dbu_, run.past_hi / dbu_, -1, -1);
    full.share = std::clamp(reach.total, 0.0, 1.0);
    full.cross = std::clamp(reach.cross, 0.0, 1.0);
  }
  return slot.emplace(std::move(full));
}

Cover Wire::coverOn(const bool below,
                    const int span_lo,
                    const int span_hi,
                    const double spacing_left,
                    const double spacing_right,
                    const Cover* other) const
{
  Cover best;
  for (int layer = below ? shape_.layer - 1 : shape_.layer + 1;
       layer >= 0 && std::cmp_less(layer, layers_.size());
       layer += below ? -1 : 1) {
    const auto it = runs_.find(layer);
    if (it == runs_.end()) {
      continue;
    }
    Scan& scan = scanOn(
        layer, it->second, span_lo, span_hi, spacing_left, spacing_right);
    if (scan.full >= 0) {
      const Cover& full = fullCover(layer, scan.full);
      if (best.share > 0) {
        best.rest = full.layer;
        best.rest_nets = full.nets;
        best.rest_reach_lo = full.reach_lo;
        best.rest_reach_hi = full.reach_hi;
        return best;
      }
      return full;
    }
    Cover partial = scan.plain;
    if (other != nullptr && other->share > 0 && other->layer >= 0) {
      const CrossingTable* planed = tables_.crossing(layer, other->layer);
      if (planed != nullptr) {
        // The plain table's reach applies; see ModelBuilder.h.
        const Cover with = partialCover(layer,
                                        planed,
                                        it->second,
                                        span_lo,
                                        span_hi,
                                        spacing_left,
                                        spacing_right,
                                        scan.flanks);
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
  const Parts& cover_below
      = below.share > 0 ? tables_.parts(below.layer) : none;
  const Parts& cover_above
      = above.share > 0 ? tables_.parts(above.layer) : none;
  const Parts& rest_below = tables_.parts(below.rest);
  const Parts& rest_above = tables_.parts(above.rest);
  for (const bool covered_below : {false, true}) {
    const double weight_below = covered_below ? below.share : 1 - below.share;
    if (weight_below == 0) {
      continue;
    }
    const Parts& parts_below = covered_below ? cover_below : rest_below;
    for (const bool covered_above : {false, true}) {
      const double weight_above = covered_above ? above.share : 1 - above.share;
      if (weight_above == 0) {
        continue;
      }
      const Parts& parts_above = covered_above ? cover_above : rest_above;
      for (const LayerTables::Part& part_below : parts_below) {
        for (const LayerTables::Part& part_above : parts_above) {
          f(State{.below = part_below.layer, .above = part_above.layer},
            weight_below * part_below.weight * weight_above * part_above.weight,
            covered_below,
            covered_above);
        }
      }
    }
  }
}

void Wire::addPiece(const int span_lo,
                    const int span_hi,
                    const Cover& below,
                    const Cover& above) const
{
  at_ = (span_lo + span_hi) / 2.0;
  const double length = (span_hi - span_lo) / dbu_;
  const Lateral* left_neighbor = nearestBeside(false, span_lo, span_hi);
  const Lateral* right_neighbor = nearestBeside(true, span_lo, span_hi);
  const double spacing_left
      = left_neighbor == nullptr ? -1 : left_neighbor->gap / dbu_;
  const double spacing_right
      = right_neighbor == nullptr ? -1 : right_neighbor->gap / dbu_;
  const PieceCaps caps = pieceCaps(below, above, spacing_left, spacing_right);
  // The lateral couplings; diagonal wires adjust them.
  double coupling_left = caps.left;
  double coupling_right = caps.right;
  double to_below = below.cross * caps.plane_below;
  double to_above = above.cross * caps.plane_above;
  const double piece_ground
      = length
        * (caps.total - coupling_left - coupling_right - to_below - to_above
           - caps.rest_below - caps.rest_above);
  ground(Ground::kPiece, piece_ground);
  coupleNets(below.rest_nets, Source::kRest, length * caps.rest_below);
  coupleNets(above.rest_nets, Source::kRest, length * caps.rest_above);
  addDiagonals(span_lo,
               span_hi,
               spacing_left,
               spacing_right,
               below,
               above,
               caps.ground_below_only,
               caps.ground_above_only,
               coupling_left,
               coupling_right,
               to_below,
               to_above);
  if (left_neighbor != nullptr && boxes_[left_neighbor->box].net != net_) {
    couple(left_neighbor->box, Source::kLateral, length * coupling_left);
  }
  if (right_neighbor != nullptr && boxes_[right_neighbor->box].net != net_) {
    couple(right_neighbor->box, Source::kLateral, length * coupling_right);
  }
  coupleNets(below.nets, Source::kCover, length * to_below);
  coupleNets(above.nets, Source::kCover, length * to_above);
}

CrossingSides Wire::sidesOn(const CrossingTable& table,
                            const double spacing_left,
                            const double spacing_right) const
{
  CrossingLookups& lookups = crossing_lookups_;
  if (lookups.spacing_left != spacing_left
      || lookups.spacing_right != spacing_right) {
    lookups.spacing_left = spacing_left;
    lookups.spacing_right = spacing_right;
    lookups.sides.clear();
  }
  for (const auto& [cached, sides] : lookups.sides) {
    if (cached == &table) {
      return sides;
    }
  }
  return lookups.sides
      .emplace_back(&table,
                    Model::crossingSides(table, spacing_left, spacing_right))
      .second;
}

LateralCap Wire::lateralCap(const LayerTables::Lateral& key,
                            const double spacing_left,
                            const double spacing_right) const
{
  LateralLookups& lookups = lateral_lookups_;
  if (lookups.spacing_left != spacing_left
      || lookups.spacing_right != spacing_right) {
    lookups.spacing_left = spacing_left;
    lookups.spacing_right = spacing_right;
    lookups.points.assign(tables_.gridCount(), std::nullopt);
    lookups.caps.clear();
  }
  const LateralTable& table = tables_.lateralTable(key);
  for (const auto& [cached, cap] : lookups.caps) {
    if (cached == &table) {
      return cap;
    }
  }
  std::optional<LateralPoint>& point = lookups.points[key.grid];
  if (!point.has_value()) {
    point.emplace(
        Model::lateralPoint(table, width_um_, spacing_left, spacing_right));
  }
  const LateralCap cap = Model::lateral(table, point.value());
  lookups.caps.emplace_back(&table, cap);
  return cap;
}

PieceCaps Wire::pieceCaps(const Cover& below,
                          const Cover& above,
                          const double spacing_left,
                          const double spacing_right) const
{
  PieceCaps caps;
  forStates(below,
            above,
            [&](const State& state,
                const double weight,
                const bool covered_below,
                const bool covered_above) {
              auto lookup = [&](const LayerTables::Lateral& entry) {
                return lateralCap(entry, spacing_left, spacing_right);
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
                if (covered_below) {
                  caps.plane_below += weight / below.share * cap.below;
                } else {
                  caps.rest_below += weight * cap.below;
                }
              }
              if (key.above >= 0) {
                if (covered_above) {
                  caps.plane_above += weight / above.share * cap.above;
                } else {
                  caps.rest_above += weight * cap.above;
                }
              }
            });
  return caps;
}

void Wire::addDiagonals(const int span_lo,
                        const int span_hi,
                        const double spacing_left,
                        const double spacing_right,
                        const Cover& below,
                        const Cover& above,
                        const double ground_below_only,
                        const double ground_above_only,
                        double& coupling_left,
                        double& coupling_right,
                        double& to_below,
                        double& to_above) const
{
  const double length = (span_hi - span_lo) / dbu_;
  // The diagonal tables have no covers on the parallel wire's side. A
  // parallel wire below takes ground the piece's cover below would
  // otherwise take, and one above ground the cover above would: its part
  // taken from ground scales by the piece's ground with that side's cover
  // alone over the ground with no cover. Its coupling stays, since the
  // wire beside is nearer than the cover.
  const double open_ground
      = lateralCap(tables_.lateral(-1, -1), spacing_left, spacing_right).ground;
  auto ratio = [&](const double covered_ground) {
    return open_ground > 0 ? std::clamp(covered_ground / open_ground, 0.0, 1.0)
                           : 1.0;
  };
  const double covered_below = ratio(ground_below_only);
  const double covered_above = ratio(ground_above_only);
  for (const bool right_side : {false, true}) {
    const double spacing = right_side ? spacing_right : spacing_left;
    double& lateral = right_side ? coupling_right : coupling_left;
    const int first = std::max(0, shape_.layer - options_.diagonal_depth);
    const int last = std::min(static_cast<int>(layers_.size()) - 1,
                              shape_.layer + options_.diagonal_depth);
    for (int layer = first; layer <= last; layer++) {
      if (layer == shape_.layer || coveredOn(layer, span_lo, span_hi)) {
        continue;
      }
      if (tables_.diagonal(layer) == nullptr) {
        continue;
      }
      const double open
          = openTo(layer, span_lo, span_hi, spacing_left, spacing_right);
      if (open <= 0) {
        continue;
      }
      const auto [best, best_gap]
          = nearestParallel(layer, span_lo, span_hi, right_side);
      if (best < 0) {
        continue;
      }
      const double width
          = (hi(boxes_[best], across_) - lo(boxes_[best], across_)) / dbu_;
      const double gap = best_gap / dbu_;
      const double far = right_side ? spacing_left : spacing_right;
      DiagonalCap cap = diagonalCap(layer,
                                    right_side,
                                    width,
                                    gap,
                                    spacing,
                                    far,
                                    layer < shape_.layer ? above : below);
      cap.coupling *= open;
      cap.total_delta *= open;
      cap.lateral_delta *= open;
      cap.plane_delta *= open;
      const double taken = cap.total_delta - cap.coupling - cap.lateral_delta
                           - cap.plane_delta;
      cap.total_delta
          = (taken * (layer < shape_.layer ? covered_below : covered_above))
            + cap.coupling + cap.lateral_delta + cap.plane_delta;
      if (boxes_[best].net != net_) {
        couple(best, Source::kDiagonal, length * cap.coupling);
      }
      (layer < shape_.layer ? to_above : to_below) += cap.plane_delta;
      const double diagonal_ground = length
                                     * (cap.total_delta - cap.coupling
                                        - cap.lateral_delta - cap.plane_delta);
      ground(Ground::kDiagonal, diagonal_ground);
      lateral += cap.lateral_delta;
    }
  }
}

double Wire::openTo(const int layer,
                    const int span_lo,
                    const int span_hi,
                    const double spacing_left,
                    const double spacing_right) const
{
  double open = 1;
  const int step = layer < shape_.layer ? -1 : 1;
  for (int between = shape_.layer + step; between != layer; between += step) {
    const auto runs = runs_.find(between);
    if (runs == runs_.end()) {
      continue;
    }
    const Scan& scan = scanOn(
        between, runs->second, span_lo, span_hi, spacing_left, spacing_right);
    if (scan.full >= 0) {
      return 0;
    }
    open *= 1 - scan.plain.share;
  }
  return open;
}

std::pair<int, int> Wire::nearestParallel(const int layer,
                                          const int span_lo,
                                          const int span_hi,
                                          const bool right_side) const
{
  int best = -1;
  int best_gap = 0;
  const auto candidates = parallels_.find(layer);
  if (candidates == parallels_.end()) {
    return {best, best_gap};
  }
  for (const int box : candidates->second) {
    const EvalBox& shape = boxes_[box];
    if (lo(shape, along_) > span_lo || hi(shape, along_) < span_hi) {
      continue;
    }
    const int gap = right_side ? lo(shape, across_) - side_hi_
                               : side_lo_ - hi(shape, across_);
    if (2 * int64_t{gap} < -width_ || gap > diagonal_reach_[layer]
        || (best >= 0 && gap >= best_gap)) {
      continue;
    }
    best = box;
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

DiagonalCap Wire::diagonalCap(const int layer,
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
  DiagonalAt* const last = &diagonal_at_[(4 * layer) + (right_side ? 2 : 0)];
  DiagonalCap cap
      = diagonalAt(last[0], *tables_.diagonal(layer), width, gap, spacing, far);
  const DiagonalTable* planed
      = opposite.layer >= 0 ? tables_.diagonal(layer, opposite.layer) : nullptr;
  if (opposite.share > 0 && planed != nullptr) {
    const double mix = std::clamp(opposite.share, 0.0, 1.0);
    const DiagonalCap& planed_cap
        = diagonalAt(last[1], *planed, width, gap, spacing, far);
    cap.coupling = ((1 - mix) * cap.coupling) + (mix * planed_cap.coupling);
    cap.total_delta
        = ((1 - mix) * cap.total_delta) + (mix * planed_cap.total_delta);
    cap.lateral_delta
        = ((1 - mix) * cap.lateral_delta) + (mix * planed_cap.lateral_delta);
    cap.plane_delta
        = std::clamp(opposite.cross, 0.0, 1.0) * planed_cap.plane_delta;
  }
  return cap;
}

void Wire::addEnd(const int end_at,
                  const Cover& below,
                  const Cover& above) const
{
  at_ = end_at;
  // The end's last width along the wire.
  const int tip_lo = end_at == end_lo_
                         ? end_lo_
                         : end_hi_ - std::min(width_, end_hi_ - end_lo_);
  const int tip_hi = end_at == end_lo_
                         ? end_lo_ + std::min(width_, end_hi_ - end_lo_)
                         : end_hi_;
  if (endJoined(end_at, tip_lo, tip_hi)) {
    addBendEnd(end_at, below, above);
    return;
  }
  counts_.ends++;
  if (reachedFromOtherLayer(tip_lo, tip_hi)) {
    counts_.via_ends++;
  }
  // The end table's facing wire is as wide as the part of the face the
  // nearest shape beyond it overlaps.
  const auto [facing, gap] = facingAt(end_at);
  const double faced
      = facing < 0
            ? 0
            : std::min(1.0,
                       (std::min(side_hi_, hi(boxes_[facing], across_))
                        - std::max(side_lo_, lo(boxes_[facing], across_)))
                           / static_cast<double>(width_));
  // The neighbor on each side at the end.
  const int end_span = endSpan();
  const int span_lo = end_at == end_lo_ ? end_lo_ : end_hi_ - end_span;
  const Lateral* left_neighbor
      = nearestBeside(false, span_lo, span_lo + end_span);
  const Lateral* right_neighbor
      = nearestBeside(true, span_lo, span_lo + end_span);
  EndCaps caps
      = endCaps(below, above, left_neighbor, right_neighbor, faced, gap);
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
  if (left_neighbor != nullptr) {
    caps.left *= keptAtEnd(*left_neighbor, end_at, caps.left, caps.lateral_left)
                 * leftBy(caps.left, caps.lateral_left);
  }
  if (right_neighbor != nullptr) {
    caps.right
        *= keptAtEnd(*right_neighbor, end_at, caps.right, caps.lateral_right)
           * leftBy(caps.right, caps.lateral_right);
  }
  if (left_neighbor != nullptr && boxes_[left_neighbor->box].net != net_) {
    couple(left_neighbor->box, Source::kEndLateral, caps.left);
  }
  if (right_neighbor != nullptr && boxes_[right_neighbor->box].net != net_) {
    couple(right_neighbor->box, Source::kEndLateral, caps.right);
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
        * reachPast(end_at, below.layer, below.reach_lo, below.reach_hi, true);
  const double to_above
      = above.cross * caps.plane_above
        * reachPast(end_at, above.layer, above.reach_lo, above.reach_hi, false);
  const double rest_below
      = caps.rest_below
        * reachPast(
            end_at, below.rest, below.rest_reach_lo, below.rest_reach_hi, true);
  const double rest_above = caps.rest_above
                            * reachPast(end_at,
                                        above.rest,
                                        above.rest_reach_lo,
                                        above.rest_reach_hi,
                                        false);
  const double end_ground = caps.total - caps.facing - caps.left - caps.right
                            - to_below - to_above - rest_below - rest_above;
  ground(Ground::kEnd, end_ground);
  coupleNets(below.rest_nets, Source::kEndRest, rest_below);
  coupleNets(above.rest_nets, Source::kEndRest, rest_above);
  coupleNets(below.nets, Source::kEndCover, to_below);
  coupleNets(above.nets, Source::kEndCover, to_above);
}

bool Wire::reachedFromOtherLayer(const int tip_lo, const int tip_hi) const
{
  for (const int box : net_other_layers_) {
    const EvalBox& shape = boxes_[box];
    if (std::min(side_hi_, hi(shape, across_))
            > std::max(side_lo_, lo(shape, across_))
        && std::min(tip_hi, hi(shape, along_))
               > std::max(tip_lo, lo(shape, along_))) {
      return true;
    }
  }
  return false;
}

bool Wire::endJoined(const int end_at, const int tip_lo, const int tip_hi) const
{
  for (const int box : same_layer_) {
    const EvalBox& shape = boxes_[box];
    if (shape.net != net_ || shape.pin) {
      continue;
    }
    const bool overlaps_across = std::min(side_hi_, hi(shape, across_))
                                 > std::max(side_lo_, lo(shape, across_));
    const bool reaches
        = lo(shape, along_) <= end_at && hi(shape, along_) >= end_at;
    if (overlaps_across && reaches && !keepsSharedEnd(box, end_at)) {
      return true;
    }
  }
  for (const int box : same_layer_) {
    const EvalBox& shape = boxes_[box];
    if (shape.net != net_ || shape.pin) {
      continue;
    }
    const bool flush
        = hi(shape, across_) == side_lo_ || lo(shape, across_) == side_hi_;
    if (flush
        && std::min(tip_hi, hi(shape, along_))
               > std::max(tip_lo, lo(shape, along_))) {
      counts_.corners++;
      return true;
    }
  }
  return false;
}

bool Wire::dominates(const int box) const
{
  if (boxes_[box].pin) {
    return false;
  }
  const odb::Rect& other = boxes_[box].rect;
  const odb::Rect& own = shape_.rect;
  const bool other_pad = isPad(other);
  const bool own_pad = isPad(own);
  if (other_pad != own_pad) {
    const odb::Orientation2D across
        = (own_pad ? other : own).getDir().turn_90();
    const int other_width = other.high(across) - other.low(across);
    const int own_width = own.high(across) - own.low(across);
    return other_width != own_width ? other_width > own_width : own_pad;
  }
  if (other_pad && other.minDXDY() != own.minDXDY()) {
    return other.minDXDY() > own.minDXDY();
  }
  const int other_length = other.maxDXDY();
  const int own_length = own.maxDXDY();
  return other_length > own_length
         || (other_length == own_length && box < self_);
}

bool Wire::keepsSharedEnd(const int box, const int end_at) const
{
  const EvalBox& shape = boxes_[box];
  if (isPad(shape.rect) == isPad(shape_.rect)) {
    return false;
  }
  const bool ends_together = end_at == end_lo_ ? lo(shape, along_) == end_at
                                               : hi(shape, along_) == end_at;
  const bool within
      = (lo(shape, across_) <= side_lo_ && hi(shape, across_) >= side_hi_)
        || (lo(shape, across_) >= side_lo_ && hi(shape, across_) <= side_hi_);
  return ends_together && within && !dominates(box);
}

BoxEnd Wire::boxEnd(const int box, const bool at_lo) const
{
  const EvalBox& owner = boxes_[box];
  const int box_side_lo = lo(owner, across_);
  const int box_side_hi = hi(owner, across_);
  BoxEnd end;
  end.at = at_lo ? lo(owner, along_) : hi(owner, along_);
  // The end's last width along the wire.
  const int box_width = std::min(box_side_hi - box_side_lo,
                                 hi(owner, along_) - lo(owner, along_));
  const int tip_lo = at_lo ? end.at : end.at - box_width;
  const int tip_hi = at_lo ? end.at + box_width : end.at;
  // The wire lies on the box's low or high side.
  const bool wire_below = side_hi_ <= box_side_lo;
  int face_lo = box_side_lo;
  int face_hi = box_side_hi;
  for (const int other : same_layer_) {
    const EvalBox& shape = boxes_[other];
    if (other == box
        || std::max(lo(shape, across_) - side_hi_,
                    side_lo_ - hi(shape, across_))
               > lateral_reach_
        || std::max(lo(shape, along_) - end_hi_, end_lo_ - hi(shape, along_))
               > facing_reach_) {
      continue;
    }
    const int shape_side_lo = lo(shape, across_);
    const int shape_side_hi = hi(shape, across_);
    const int overlap = std::min(box_side_hi, shape_side_hi)
                        - std::max(box_side_lo, shape_side_lo);
    const bool beside_end = std::min(tip_hi, hi(shape, along_))
                            > std::max(tip_lo, lo(shape, along_));
    const bool touching = lo(shape, along_) <= hi(owner, along_)
                          && hi(shape, along_) >= lo(owner, along_);
    if (shape.net == owner.net && !shape.pin && overlap >= 0 && touching) {
      // Of the net and touching the box: running on past the end, or
      // joining it there.
      const bool past
          = at_lo ? lo(shape, along_) < end.at && hi(shape, along_) >= end.at
                  : hi(shape, along_) > end.at && lo(shape, along_) <= end.at;
      if (past) {
        end.continued = true;
        return end;
      }
      if (beside_end) {
        face_lo = std::min(face_lo, shape_side_lo);
        face_hi = std::max(face_hi, shape_side_hi);
      }
      continue;
    }
    const int ahead
        = at_lo ? end.at - hi(shape, along_) : lo(shape, along_) - end.at;
    if (overlap > 0 && ahead > 0 && ahead <= facing_reach_
        && (end.facing_gap < 0 || ahead < end.facing_gap)) {
      end.facing_gap = ahead;
      end.faced = std::min(
          1.0, overlap / static_cast<double>(box_side_hi - box_side_lo));
    }
    const int far = wire_below ? shape_side_lo - box_side_hi
                               : box_side_lo - shape_side_hi;
    if (beside_end && far > 0 && (end.far_gap < 0 || far < end.far_gap)) {
      end.far_gap = far;
    }
  }
  end.face = face_hi - face_lo;
  end.joined_lo = face_lo < box_side_lo;
  end.joined_hi = face_hi > box_side_hi;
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
    for (Lateral& neighbor : on_left ? left_ : right_) {
      if (boxes_[neighbor.box].net == net_) {
        continue;
      }
      for (const bool at_lo : {true, false}) {
        const int by = extension(neighbor, on_left, at_lo);
        if (by > 0) {
          extensions.push_back(
              {.neighbor = &neighbor, .at_lo = at_lo, .by = by});
        }
      }
    }
  }
  // The pieces' neighbors were those of the spans as drawn.
  cuts_.clear();
  for (const Extension& extended : extensions) {
    (extended.at_lo ? extended.neighbor->along_lo : extended.neighbor->along_hi)
        += extended.at_lo ? -extended.by : extended.by;
  }
}

int Wire::extension(const Lateral& neighbor,
                    const bool on_left,
                    const bool at_lo) const
{
  const int neighbor_end = at_lo ? lo(boxes_[neighbor.box], along_)
                                 : hi(boxes_[neighbor.box], along_);
  const int end_span = endSpan();
  if (neighbor_end - end_span < end_lo_ || neighbor_end + end_span > end_hi_) {
    return 0;
  }
  // Just inside the end: a longer box of the net counts this wire there,
  // and a nearer neighbor hides the end.
  const int span_lo = at_lo ? neighbor_end : neighbor_end - end_span;
  if (insideOther(span_lo, span_lo + end_span)
      || nearestBeside(!on_left, span_lo, span_lo + end_span) != &neighbor) {
    return 0;
  }
  const BoxEnd end = boxEnd(neighbor.box, at_lo);
  if (end.continued) {
    return 0;
  }
  const Lateral* other = nearestBeside(on_left, span_lo, span_lo + end_span);
  const double gap = neighbor.gap / dbu_;
  const double other_gap = other == nullptr ? -1 : other->gap / dbu_;
  const double far = end.far_gap < 0 ? -1 : end.far_gap / dbu_;
  const double face = end.face / dbu_;
  const auto [below, above] = coversOn(span_lo, span_lo + end_span);
  double to_end = 0;      // the end's coupling to this wire
  double per_length = 0;  // this wire's coupling to the neighbor
  forStates(
      below,
      above,
      [&](const State& state,
          const double share,
          const bool /* covered_below */,
          const bool /* covered_above */) {
        const LateralCap cap = Model::lateral(
            tables_.lateralTable(tables_.lateral(state.below, state.above)),
            width_um_,
            on_left ? gap : other_gap,
            on_left ? other_gap : gap);
        per_length += share * (on_left ? cap.left : cap.right);
        const EndTable& table
            = tables_.endTable(tables_.end(state.below, state.above));
        // This wire is on the neighbor's other side from what lies
        // beside its end.
        const EndCap end_cap = on_left ? Model::end(table, face, far, gap, -1)
                                       : Model::end(table, face, gap, far, -1);
        to_end += share * (on_left ? end_cap.right : end_cap.left);
      });
  if (to_end <= 0 || per_length <= 0) {
    return 0;
  }
  const double length = to_end / per_length;
  const int room = at_lo ? end.at - end_lo_ : end_hi_ - end.at;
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

void Wire::addBendEnd(const int end_at,
                      const Cover& below,
                      const Cover& above) const
{
  const bool at_lo = end_at == end_lo_;
  const BoxEnd end = boxEnd(self_, at_lo);
  if (end.continued || end.joined_lo == end.joined_hi) {
    return;
  }
  // The neighbor on the side the net does not turn to.
  const bool on_left = end.joined_hi;
  const int end_span = endSpan();
  const int span_lo = at_lo ? end_lo_ : end_hi_ - end_span;
  const Lateral* neighbor
      = nearestBeside(!on_left, span_lo, span_lo + end_span);
  if (neighbor == nullptr || boxes_[neighbor->box].net == net_) {
    return;
  }
  const double gap = neighbor->gap / dbu_;
  const double face = end.face / dbu_;
  double to_neighbor = 0;  // the end's coupling to the neighbor
  double per_length = 0;   // the wire's coupling to it
  double rest = 0;         // what the neighbor adds to the rest, per length
  forStates(
      below,
      above,
      [&](const State& state,
          const double share,
          const bool /* covered_below */,
          const bool /* covered_above */) {
        const LateralTable& lateral
            = tables_.lateralTable(tables_.lateral(state.below, state.above));
        const LateralCap cap = Model::lateral(
            lateral, width_um_, on_left ? gap : -1, on_left ? -1 : gap);
        per_length += share * (on_left ? cap.left : cap.right);
        rest += share
                * (cap.rest()
                   - Model::lateral(lateral, width_um_, -1, -1).rest());
        const EndTable& table
            = tables_.endTable(tables_.end(state.below, state.above));
        const EndCap end_cap = on_left ? Model::end(table, face, gap, -1, -1)
                                       : Model::end(table, face, -1, gap, -1);
        to_neighbor += share * (on_left ? end_cap.left : end_cap.right);
      });
  if (to_neighbor <= 0 || per_length <= 0) {
    return;
  }
  double kept = keptAtEnd(*neighbor, end_at, to_neighbor, per_length);
  if (end.facing_gap >= 0) {
    const double length = to_neighbor / per_length;
    kept *= 1 - (end.faced * (1 - keptBeside(length, end.facing_gap / dbu_)));
  }
  // Past the corner the coupling is flux that went to ground.
  double coupling = to_neighbor * kept;
  double from_ground = coupling;
  // Where a longer box of the net counts the wire, the wire's side still
  // faces the neighbor, as along the rest of the wire.
  for (const auto& [inside_lo, inside_hi] : inside_) {
    if (inside_lo <= span_lo && inside_hi >= span_lo + end_span) {
      const double beside = (std::min(inside_hi, neighbor->along_hi)
                             - std::max(inside_lo, neighbor->along_lo))
                            / dbu_;
      coupling += per_length * beside;
      from_ground -= rest * beside;
      break;
    }
  }
  couple(neighbor->box, Source::kEndLateral, coupling);
  ground(Ground::kEnd, -from_ground);
}

double Wire::keptAtEnd(const Lateral& neighbor,
                       const int end_at,
                       const double coupling,
                       const double per_length) const
{
  if (boxes_[neighbor.box].net == net_ || coupling <= 0 || per_length <= 0) {
    return 1;
  }
  const bool at_lo = end_at == end_lo_;
  const BoxEnd end = boxEnd(neighbor.box, at_lo);
  if (end.continued) {
    return 1;
  }
  const double length = coupling / per_length;
  const int past = at_lo ? end_lo_ - end.at : end.at - end_hi_;
  double lost = 1 - keptBeside(length, past / dbu_);
  if (end.facing_gap >= 0) {
    // A shape facing the neighbor's end takes its place past it.
    lost *= 1 - (end.faced * (1 - keptBeside(length, end.facing_gap / dbu_)));
  }
  return 1 - lost;
}

std::pair<int, int> Wire::facingAt(const int end_at) const
{
  int facing = -1;
  int gap = 0;
  for (const int box : same_layer_) {
    const EvalBox& shape = boxes_[box];
    if (std::min(side_hi_, hi(shape, across_))
        <= std::max(side_lo_, lo(shape, across_))) {
      continue;
    }
    const int ahead = end_at == end_lo_ ? end_lo_ - hi(shape, along_)
                                        : lo(shape, along_) - end_hi_;
    if (ahead > 0 && ahead <= facing_reach_ && (facing < 0 || ahead < gap)) {
      facing = box;
      gap = ahead;
    }
  }
  return {facing, gap};
}

// The parts to the planes go to the nets covering the end as the pieces'
// plane couplings do (per covered state, scaled by the cover's kept
// coupling), nothing to the net's own.
EndCaps Wire::endCaps(const Cover& below,
                      const Cover& above,
                      const Lateral* left_neighbor,
                      const Lateral* right_neighbor,
                      const double faced,
                      const int gap) const
{
  EndCaps caps;
  forStates(
      below,
      above,
      [&](const State& state,
          const double weight,
          const bool covered_below,
          const bool covered_above) {
        const LateralCap beside = Model::lateral(
            tables_.lateralTable(tables_.lateral(state.below, state.above)),
            width_um_,
            left_neighbor != nullptr ? left_neighbor->gap / dbu_ : -1,
            right_neighbor != nullptr ? right_neighbor->gap / dbu_ : -1);
        caps.lateral_left += weight * beside.left;
        caps.lateral_right += weight * beside.right;
        const LayerTables::End& key = tables_.end(state.below, state.above);
        const EndCap cap = endCap(
            tables_.endTable(key), left_neighbor, right_neighbor, faced, gap);
        caps.total += weight * cap.total;
        caps.facing += weight * cap.facing;
        caps.left += weight * cap.left;
        caps.right += weight * cap.right;
        if (key.below >= 0) {
          if (covered_below) {
            caps.plane_below += weight / below.share * cap.below;
          } else {
            caps.rest_below += weight * cap.below;
          }
        }
        if (key.above >= 0) {
          if (covered_above) {
            caps.plane_above += weight / above.share * cap.above;
          } else {
            caps.rest_above += weight * cap.above;
          }
        }
      });
  return caps;
}

EndCap Wire::endCap(const EndTable& table,
                    const Lateral* left_neighbor,
                    const Lateral* right_neighbor,
                    const double faced,
                    const int gap) const
{
  const double left = left_neighbor != nullptr ? left_neighbor->gap / dbu_ : -1;
  const double right
      = right_neighbor != nullptr ? right_neighbor->gap / dbu_ : -1;
  EndCap cap;
  for (const bool has_facing : {false, true}) {
    const double weight = has_facing ? faced : 1 - faced;
    if (weight == 0) {
      continue;
    }
    const EndCap state_cap = Model::end(
        table, width_um_, left, right, has_facing ? gap / dbu_ : -1);
    cap.total += weight * state_cap.total;
    cap.below += weight * state_cap.below;
    cap.above += weight * state_cap.above;
    cap.facing += weight * state_cap.facing;
    if (!has_facing || faced == 1) {
      // The neighbors' parts are those with nothing facing the end.
      const EndCap open = has_facing
                              ? Model::end(table, width_um_, left, right, -1)
                              : state_cap;
      cap.left = open.left;
      cap.right = open.right;
    }
  }
  return cap;
}

double Wire::reachPast(const int end_at,
                       const int layer,
                       const int64_t reach_lo,
                       const int64_t reach_hi,
                       const bool is_below) const
{
  if (layer < 0) {
    return 0.0;
  }
  const double past
      = (end_at == end_lo_ ? end_at - reach_lo : reach_hi - end_at) / dbu_;
  const fsv::Stack::Conductor& cover = stack_.conductor(layers_[layer]);
  const fsv::Stack::Conductor& own = stack_.conductor(layers_[shape_.layer]);
  const double gap = is_below ? own.bottom - cover.top : cover.bottom - own.top;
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
// the two meet over [span_lo, span_hi], with its inner and outer corners.
struct Junction
{
  int span_lo;
  int span_hi;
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
  auto longAxis = [](const EvalBox& box) { return box.rect.getDir(); };
  auto isWire = [](const EvalBox& box) { return !isPad(box.rect); };
  for (size_t i = 0; i < target.size(); i++) {
    const int first = target[i];
    const EvalBox& first_box = boxes[first];
    if (first_box.layer < 0 || !isWire(first_box)) {
      continue;
    }
    for (size_t j = i + 1; j < target.size(); j++) {
      const int second = target[j];
      const EvalBox& second_box = boxes[second];
      if (second_box.layer != first_box.layer || !isWire(second_box)
          || longAxis(first_box) == longAxis(second_box)) {
        continue;
      }
      // The two boxes' overlap, by axis.
      std::array<int, 2> overlap_lo{};
      std::array<int, 2> overlap_hi{};
      bool touch = true;
      bool overlap = false;
      for (const odb::Orientation2D axis : {odb::horizontal, odb::vertical}) {
        overlap_lo[axis] = std::max(lo(first_box, axis), lo(second_box, axis));
        overlap_hi[axis] = std::min(hi(first_box, axis), hi(second_box, axis));
        touch = touch && overlap_hi[axis] >= overlap_lo[axis];
        overlap = overlap || overlap_hi[axis] > overlap_lo[axis];
      }
      if (!touch || !overlap) {
        continue;
      }
      auto atEnd = [&](const EvalBox& box) {
        const odb::Orientation2D axis = longAxis(box);
        return overlap_lo[axis] <= lo(box, axis)
               || overlap_hi[axis] >= hi(box, axis);
      };
      const int ends = atEnd(first_box) + atEnd(second_box);
      // By the wires' ends at the junction: a cross, a tee, a bend.
      constexpr std::array<int, 3> kInner{4, 2, 1};
      if (ends == 2) {
        count.bends++;
      } else if (ends == 1) {
        count.tees++;
      } else {
        count.crosses++;
      }
      const odb::Orientation2D first_axis = longAxis(first_box);
      const bool along_first = overlap_hi[first_axis] > overlap_lo[first_axis];
      const odb::Orientation2D along
          = along_first ? first_axis : longAxis(second_box);
      junctions[along_first ? first : second].push_back({
          .span_lo = overlap_lo[along],
          .span_hi = overlap_hi[along],
          .inner = kInner[ends],
          .outer = ends == 2 ? 1 : 0,
      });
    }
  }
  return junctions;
}

// The axis a pad takes from its net's wires: that of the wires among `near`
// that overlap box `i` on its layer, when `i` is a pad and not a pin and
// they all run one way. The parts of such a pad beside a wire then widen the
// wire there, and are not line ends of their own.
std::optional<odb::Orientation2D> padAxis(const int i,
                                          const std::vector<EvalBox>& boxes,
                                          const std::span<const int> near)
{
  const EvalBox& pad = boxes[i];
  if (pad.pin || !isPad(pad.rect)) {
    return std::nullopt;
  }
  std::optional<odb::Orientation2D> axis;
  for (const int other : near) {
    const EvalBox& box = boxes[other];
    if (other == i || box.net != pad.net || box.layer != pad.layer || box.pin
        || isPad(box.rect) || !box.rect.overlaps(pad.rect)) {
      continue;
    }
    if (axis && *axis != box.rect.getDir()) {
      return std::nullopt;
    }
    axis = box.rect.getDir();
  }
  return axis;
}

// Places the parts of `out` from `first` on at the center of `rect` along
// its long axis, the axis a Contribution's `at` is along (x for a square):
// those of a box estimated along another axis.
void placeAtCenter(const odb::Rect& rect,
                   const size_t first,
                   std::vector<Contribution>& out)
{
  const int center
      = rect.getDir() == odb::horizontal ? rect.xCenter() : rect.yCenter();
  for (size_t k = first; k < out.size(); k++) {
    out[k].at = center;
  }
}

// Estimates the square box `i`, which has no long axis: the mean of it
// estimated along each, placed at its center.
void estimateSquare(const int i,
                    const std::vector<EvalBox>& boxes,
                    const std::vector<int>& near,
                    const Context& context,
                    std::vector<Contribution>& out,
                    EvalCounts& count)
{
  for (const odb::Orientation2D axis : {odb::horizontal, odb::vertical}) {
    const size_t start = out.size();
    EvalCounts once;
    Wire wire(i,
              boxes,
              near,
              context,
              out,
              axis == odb::horizontal ? count : once,
              axis);
    wire.estimate();
    for (size_t k = start; k < out.size(); k++) {
      out[k].value /= 2;
    }
    placeAtCenter(boxes[i].rect, start, out);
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
  const int layer_count = layerCount();
  for (const fsv::Stack::Layer layer : layers_) {
    names_.push_back(stack.name(layer));
  }
  tables_.reserve(layer_count);
  for (int layer = 0; layer < layer_count; layer++) {
    tables_.emplace_back(stack, model, layers_, names_, layer);
  }
  auto index = [&](const std::string& name) {
    const auto it = std::ranges::find(names_, name);
    if (it == names_.end()) {
      throw std::invalid_argument("pex: the model's layer " + name
                                  + " is not a conductor of the stack");
    }
    return static_cast<int>(it - names_.begin());
  };
  lateral_reach_.assign(layer_count, 0);
  crossing_reach_.assign(layer_count, 0);
  facing_reach_.assign(layer_count, 0);
  diagonal_reach_.assign(layer_count, std::vector<int>(layer_count, 0));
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
  radius_.assign(layer_count, 0);
  for (int i = 0; i < layer_count; i++) {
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
int clamped(const int64_t value)
{
  return static_cast<int>(std::clamp<int64_t>(
      value, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

// The rectangle over [along_lo, along_hi] along `axis` and [across_lo,
// across_hi] across it.
odb::Rect along(const odb::Orientation2D axis,
                const int64_t along_lo,
                const int64_t along_hi,
                const int64_t across_lo,
                const int64_t across_hi)
{
  return axis == odb::horizontal ? odb::Rect(clamped(along_lo),
                                             clamped(across_lo),
                                             clamped(along_hi),
                                             clamped(across_hi))
                                 : odb::Rect(clamped(across_lo),
                                             clamped(along_lo),
                                             clamped(across_hi),
                                             clamped(along_hi));
}

// `rect` grown by `by` along `axis` and by `across` across it.
odb::Rect grown(const odb::Rect& rect,
                const odb::Orientation2D axis,
                const int64_t by,
                const int64_t across)
{
  const odb::Orientation2D across_axis = axis.turn_90();
  return along(axis,
               rect.low(axis) - by,
               rect.high(axis) + by,
               rect.low(across_axis) - across,
               rect.high(across_axis) + across);
}

}  // namespace

void Evaluator::gather(const std::vector<EvalBox>& boxes,
                       const int box,
                       Surroundings& around,
                       std::vector<int>& out) const
{
  const EvalBox& shape = boxes[box];
  const auto base = static_cast<std::ptrdiff_t>(out.size());
  // A pad's axis comes from the wires overlapping it, which are among the
  // boxes gathered along either axis.
  std::optional<odb::Orientation2D> pad_axis;
  if (!shape.pin && isPad(shape.rect)) {
    around.overlapping(shape.layer, shape.rect, out);
    pad_axis = padAxis(
        box, boxes, std::span(out).subspan(static_cast<size_t>(base)));
  }
  for (const odb::Orientation2D axis : {odb::horizontal, odb::vertical}) {
    // A box is estimated along its long axis, a pad on wires along theirs,
    // and any other square along both.
    const bool long_axis = axis == odb::horizontal
                               ? shape.rect.dx() >= shape.rect.dy()
                               : shape.rect.dy() >= shape.rect.dx();
    if (pad_axis ? axis == *pad_axis : long_axis) {
      gatherOwnLayer(boxes, shape, axis, around, out);
      gatherOtherLayers(shape, axis, around, out);
    }
  }
  std::sort(out.begin() + base, out.end());
  out.erase(std::unique(out.begin() + base, out.end()), out.end());
}

void Evaluator::gatherOwnLayer(const std::vector<EvalBox>& boxes,
                               const EvalBox& box,
                               const odb::Orientation2D axis,
                               Surroundings& around,
                               std::vector<int>& out) const
{
  const int layer = box.layer;
  const odb::Orientation2D across = axis.turn_90();
  const int facing = facing_reach_[layer];
  const odb::Rect bound = grown(box.rect, axis, facing, lateral_reach_[layer]);
  const int along_lo = box.rect.low(axis);
  const int along_hi = box.rect.high(axis);
  const int end_span = spanAtEnd(dbu_, along_lo, along_hi);
  // Touching the box, where the net joins or overlaps it, and facing each
  // end across a gap.
  around.overlapping(layer, grown(box.rect, axis, facing, 0), out);
  for (const bool high : {false, true}) {
    const size_t first = out.size();
    around.beside(layer,
                  {
                      .rect = box.rect,
                      .axis = axis,
                      .high = high,
                      .min_gap = 0,
                      .reach = lateral_reach_[layer],
                      .within = bound,
                  },
                  out);
    const size_t last = out.size();
    auto gap = [&](const odb::Rect& neighbor) {
      return high ? neighbor.low(across) - box.rect.high(across)
                  : box.rect.low(across) - neighbor.high(across);
    };
    // The least gap of the neighbors over the start of each end of the box
    // (0: its low end) and of those over the end's whole span.
    constexpr int kNone = std::numeric_limits<int>::max();
    std::array<int, 2> over{kNone, kNone};
    std::array<int, 2> whole{kNone, kNone};
    for (size_t i = first; i < last; i++) {
      const odb::Rect& neighbor = boxes[out[i]].rect;
      if (neighbor.low(axis) <= along_lo) {
        over[0] = std::min(over[0], gap(neighbor));
        whole[0] = neighbor.high(axis) >= along_lo + end_span
                       ? std::min(whole[0], gap(neighbor))
                       : whole[0];
      }
      if (neighbor.high(axis) >= along_hi) {
        over[1] = std::min(over[1], gap(neighbor));
        whole[1] = neighbor.low(axis) <= along_hi - end_span
                       ? std::min(whole[1], gap(neighbor))
                       : whole[1];
      }
    }
    // The estimate reads an end of a neighbor that lies inside the box's
    // span, and the same end as the box's of the nearest neighbor there.
    for (size_t i = first; i < last; i++) {
      const odb::Rect neighbor = boxes[out[i]].rect;
      for (const bool at_lo : {true, false}) {
        const int end = at_lo ? neighbor.low(axis) : neighbor.high(axis);
        const int end_index = at_lo ? 0 : 1;
        const bool inside = int64_t{end} - end_span >= along_lo
                            && int64_t{end} + end_span <= along_hi;
        const bool runs_past = at_lo ? end <= along_lo : end >= along_hi;
        if (inside
            || (runs_past
                && (gap(neighbor) == over[end_index]
                    || gap(neighbor) == whole[end_index]))) {
          gatherNeighborEnd(
              neighbor, at_lo, box, axis, high, bound, around, out);
        }
      }
    }
  }
}

void Evaluator::gatherNeighborEnd(const odb::Rect& neighbor,
                                  const bool at_lo,
                                  const EvalBox& box,
                                  const odb::Orientation2D axis,
                                  const bool high,
                                  const odb::Rect& bound,
                                  Surroundings& around,
                                  std::vector<int>& out) const
{
  const int layer = box.layer;
  const odb::Orientation2D across = axis.turn_90();
  const int width = std::min(neighbor.high(across) - neighbor.low(across),
                             neighbor.high(axis) - neighbor.low(axis));
  const int64_t end = at_lo ? neighbor.low(axis) : neighbor.high(axis);
  // The end's last width along the axis.
  const int64_t tip_lo = at_lo ? end : end - width;
  const int64_t tip_hi = at_lo ? end + width : end;
  // Touching the neighbor there, or facing the end across a gap. A box
  // that also touches `bound` touches this much of it, a slice of its edge
  // where the end lies outside.
  auto within = [&](const int64_t value, const odb::Orientation2D dir) {
    return static_cast<int>(
        std::clamp<int64_t>(value, bound.low(dir), bound.high(dir)));
  };
  around.overlapping(
      layer,
      along(axis,
            within(at_lo ? tip_lo - facing_reach_[layer] : tip_lo, axis),
            within(at_lo ? tip_hi : tip_hi + facing_reach_[layer], axis),
            within(neighbor.low(across), across),
            within(neighbor.high(across), across)),
      out);
  // Beyond the neighbor beside the end, as far as the box's own reach goes.
  const int64_t room = high
                           ? int64_t{box.rect.high(across)}
                                 + lateral_reach_[layer] - neighbor.high(across)
                           : int64_t{neighbor.low(across)}
                                 + lateral_reach_[layer] - box.rect.low(across);
  if (room < 1) {
    return;
  }
  around.beside(layer,
                {
                    .rect = along(axis,
                                  tip_lo,
                                  tip_hi,
                                  neighbor.low(across),
                                  neighbor.high(across)),
                    .axis = axis,
                    .high = high,
                    .min_gap = 1,
                    .reach = clamped(room),
                    .within = bound,
                },
                out);
}

void Evaluator::gatherOtherLayers(const EvalBox& box,
                                  const odb::Orientation2D axis,
                                  Surroundings& around,
                                  std::vector<int>& out) const
{
  const int layer = box.layer;
  const odb::Orientation2D across = axis.turn_90();
  const double overlap
      = options_.cover_overlap * (box.rect.high(across) - box.rect.low(across));
  for (int other = 0; other < layerCount(); other++) {
    if (other == layer) {
      continue;
    }
    // Over the box, and beside it where parallel wires count.
    const int beside = std::abs(other - layer) <= options_.diagonal_depth
                           ? diagonal_reach_[layer][other]
                           : 0;
    around.overlapping(other, grown(box.rect, axis, 0, beside), out);
    if (crossing_reach_[layer] <= 0) {
      continue;
    }
    for (const bool high : {false, true}) {
      around.past(other,
                  {
                      .rect = box.rect,
                      .axis = axis,
                      .high = high,
                      .reach = crossing_reach_[layer],
                      .overlap = overlap,
                  },
                  out);
    }
  }
}

int Evaluator::layerOf(const fsv::Box& box) const
{
  for (int i = 0; i < layerCount(); i++) {
    const fsv::Stack::Conductor& conductor = stack_.conductor(layers_[i]);
    if (std::abs(conductor.bottom - box.lo[2]) < kEps
        && std::abs(conductor.top - box.hi[2]) < kEps) {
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
  for (const int box : target) {
    if (boxes[box].layer < 0) {
      continue;
    }
    count.wires++;
    near.clear();
    candidates(box, near);
    const odb::Rect& rect = boxes[box].rect;
    const std::optional<odb::Orientation2D> pad_axis
        = padAxis(box, boxes, near);
    if (!pad_axis && rect.dx() == rect.dy()) {
      estimateSquare(box, boxes, near, context, out, count);
      continue;
    }
    const odb::Orientation2D axis = pad_axis.value_or(rect.getDir());
    const size_t first_part = out.size();
    Wire wire(box, boxes, near, context, out, count, axis);
    wire.estimate();
    if (axis != rect.getDir()) {
      placeAtCenter(rect, first_part, out);
    }
    const auto found = junctions.find(box);
    if (found != junctions.end()) {
      for (const Junction& junction : found->second) {
        wire.addCorners(
            junction.span_lo, junction.span_hi, junction.inner, junction.outer);
      }
    }
  }
}

std::vector<int> mergePads(std::vector<EvalBox>& boxes, const size_t first)
{
  auto pad = [](const EvalBox& box) {
    return box.layer >= 0 && !box.pin && isPad(box.rect);
  };
  // The pads by net, layer and left edge; each absorbs the pads after it
  // that start before it ends.
  std::vector<size_t> pads;
  for (size_t i = first; i < boxes.size(); i++) {
    if (pad(boxes[i])) {
      pads.push_back(i);
    }
  }
  std::ranges::sort(pads, [&](const size_t i, const size_t j) {
    const EvalBox& one = boxes[i];
    const EvalBox& other = boxes[j];
    return std::tuple(one.net, one.layer, one.rect.xMin(), i)
           < std::tuple(other.net, other.layer, other.rect.xMin(), j);
  });
  std::vector<bool> gone(boxes.size() - first, false);
  for (size_t i = 0; i < pads.size(); i++) {
    if (gone[pads[i] - first]) {
      continue;
    }
    EvalBox& kept = boxes[pads[i]];
    for (size_t j = i + 1; j < pads.size(); j++) {
      const EvalBox& later = boxes[pads[j]];
      if (later.net != kept.net || later.layer != kept.layer
          || later.rect.xMin() > kept.rect.xMax()) {
        break;
      }
      if (gone[pads[j] - first] || !kept.rect.overlaps(later.rect)) {
        continue;
      }
      odb::Rect bound = kept.rect;
      bound.merge(later.rect);
      const double filled
          = static_cast<double>(kept.rect.area())
            + static_cast<double>(later.rect.area())
            - static_cast<double>(kept.rect.intersect(later.rect).area());
      if (filled >= kPadFill * static_cast<double>(bound.area())) {
        kept.rect = bound;
        gone[pads[j] - first] = true;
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
  NetEstimate result;
  std::vector<EvalBox> boxes;
  std::vector<int> mine;
  boxes.reserve(geometry.boxes().size());
  for (int index = 0; std::cmp_less(index, geometry.boxes().size()); index++) {
    const fsv::Box& box = geometry.boxes()[index];
    const NetIndex net = geometry.boxNet(index);
    const int layer = evaluator.layerOf(box);
    if (layer < 0) {
      // A via spans from one conductor's top to another's bottom.
      bool via = false;
      for (const fsv::Stack::Layer via_layer : stack.viaLayers()) {
        if (!stack.via(via_layer).lower.valid()) {
          continue;  // a substrate via would ground the net
        }
        const fsv::Stack::ZExtent extent = stack.zExtent(via_layer);
        if (std::abs(extent.bottom - box.lo[2]) < kEps
            && std::abs(extent.top - box.hi[2]) < kEps) {
          via = true;
        }
      }
      if (!via) {
        throw std::invalid_argument("a box of net " + geometry.netName(net)
                                    + " lies on no layer of the stack");
      }
      if (net == target) {
        result.vias++;
      }
    }
    auto units = [dbu](const double um) {
      const double rounded = std::round(um * dbu);
      if (std::abs(rounded) > std::numeric_limits<int>::max()) {
        throw std::invalid_argument("pex: a coordinate is too far out for "
                                    + std::to_string(dbu) + " units per µm");
      }
      return static_cast<int>(rounded);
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
    for (EvalBox& box : boxes) {
      if (box.net == pins) {
        box.net = target;
        box.pin = true;
      }
    }
  }
  mergePads(boxes);
  for (int index = 0; std::cmp_less(index, boxes.size()); index++) {
    if (boxes[index].net == target && !boxes[index].pin) {
      mine.push_back(index);
    }
  }
  const int box_count = static_cast<int>(boxes.size());
  std::vector<Contribution> parts;
  evaluator.evaluate(
      boxes,
      mine,
      [box_count](int, std::vector<int>& out) {
        out.resize(box_count);
        std::iota(out.begin(), out.end(), 0);
      },
      parts,
      &result);
  for (const Contribution& part : parts) {
    if (part.other < 0) {
      result.ground += part.value;
      result.ground_sources[static_cast<size_t>(part.ground)] += part.value;
    } else {
      const NetIndex net = boxes[part.other].net;
      result.couplings[net] += part.value;
      result.sources[net][static_cast<size_t>(part.source)] += part.value;
    }
  }
  return result;
}

}  // namespace pex

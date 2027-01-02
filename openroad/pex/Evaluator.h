// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The model applied to conductor boxes: every box of a target net is cut
// into pieces wherever its nearest neighbor or cover changes, and each
// piece looks up the tables. Each part of the result names the target box
// it belongs to and the box it couples to, so the extractor can place it
// in the net's RC network. The boxes around a target box come from the
// caller: an index in extraction, or every box of a solver geometry in the
// brute-force estimate below, which the experiments use and against which
// extraction is checked.

#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "fsv/Geometry.h"
#include "fsv/Stack.h"
#include "odb/geom.h"
#include "odb/isotropy.h"
#include "openroad/pex/ExtractOptions.h"
#include "openroad/pex/Model.h"
#include "openroad/pex/Patterns.h"
#include "openroad/pex/Surroundings.h"

namespace pex {

// Where a coupling comes from: a piece's lateral neighbor, its cover (a
// crossing's share included), a farther cover behind crossings, a parallel
// wire on a nearby layer, and at a line end the neighbors, the facing wire,
// the cover and the farther cover.
enum class Source
{
  kLateral,
  kCover,
  kRest,
  kDiagonal,
  kEndLateral,
  kEndFacing,
  kEndCover,
  kEndRest,
  kCount
};

// Where a ground capacitance comes from: the pieces, the parallel wires,
// the line ends and corners.
enum class Ground
{
  kPiece,
  kDiagonal,
  kEnd,
  kCount
};

// A conductor box: its net, its layer (an index into Evaluator's layers,
// which ascend by height; -1 for a via) and its x-y extent in database
// units. A pin is an instance pin: of its net, but not measured, so it
// never takes the overlap of a wire of the net.
struct EvalBox
{
  NetIndex net;
  int layer;
  odb::Rect rect;
  bool pin = false;
};

// One part of a target box's capacitance, in fF: to ground when `other` is
// negative, else coupling to box `other`. `at` is where along the target
// box's long axis it lies (a piece's middle, an end's face), in database
// units; a middle may lie halfway between two.
struct Contribution
{
  int box;
  int other;
  Source source;  // a coupling's
  Ground ground;  // a ground part's
  double value;
  double at;
};

// Counts of what a net's boxes held.
struct EvalCounts
{
  int wires = 0;  // boxes on conductor layers
  int pieces = 0;
  int ends = 0;         // line ends
  int via_ends = 0;     // of them, those the net's via or other layers reach
  int corners = 0;      // wire ends at a bend, which add nothing
  int facing_ends = 0;  // line ends facing a shape across a tabulated gap
  // Perpendicular wires of the net on one layer overlapping: at both
  // wires' ends, at one's end, and at neither.
  int bends = 0;
  int tees = 0;
  int crosses = 0;
};

// Positions are compared exactly in database units, `dbu` per µm, and
// converted to µm for the model's lookups.
// A wire layer's model tables, found once by the index of each layer they
// name (-1: none), so that a lookup needs no string keys. A lateral context
// the model lacks falls back to its cover below alone, then above alone,
// then none; an end context to the same, then to the open end.
class LayerTables
{
 public:
  struct Lateral
  {
    const LateralTable* table;  // null if even the open context is missing
    int below;                  // the context after falling back
    int above;
    int grid = -1;  // the same for tables on the same grids
  };
  struct End
  {
    const EndTable* table;  // null if even the open end is missing
    int below;
    int above;
  };
  // A cover resolved onto the tabulated ones (CoverMap::Part).
  struct Part
  {
    int layer;
    double weight;
  };

  LayerTables(const fsv::Stack& stack,
              const Model& model,
              const std::vector<fsv::Stack::Layer>& layers,
              const std::vector<std::string>& names,
              int layer);

  const Lateral& lateral(const int below, const int above) const
  {
    return lateral_[pair(below, above)];
  }
  int gridCount() const { return grid_count_; }
  const End& end(const int below, const int above) const
  {
    return end_[pair(below, above)];
  }
  const std::vector<Part>& parts(const int cover) const
  {
    return parts_[cover + 1];
  }
  // The crossing table for crossings on layer `cover`, by the tabulated
  // cover nearest it, with a plane on layer `opposite` (-1: none); null
  // if the model has none.
  const CrossingTable* crossing(const int cover, const int opposite = -1) const
  {
    return crossing_[pair(cover, opposite)];
  }
  const DiagonalTable* diagonal(const int other, const int opposite = -1) const
  {
    return diagonal_[pair(other, opposite)];
  }

  // The tables of a context, or std::out_of_range naming it.
  const LateralTable& lateralTable(const Lateral& lateral) const;
  const EndTable& endTable(const End& end) const;
  const CrossingTable& crossingTable(int cover) const;

 private:
  // A layer's name by its index; empty for -1.
  std::string nameOf(int layer) const;
  // Resolves each cover onto the tabulated ones, and finds the crossing and
  // diagonal tables by cover and by the plane opposite.
  void findCoverTables(const fsv::Stack& stack,
                       const Model& model,
                       const std::vector<fsv::Stack::Layer>& layers);

  // The place of a pair of layers (-1: none) in the tables held by pair.
  int pair(const int first, const int second) const
  {
    return ((first + 1) * (count_ + 1)) + second + 1;
  }

  std::vector<std::string> names_;
  int layer_;
  int count_;
  std::vector<Lateral> lateral_;
  int grid_count_ = 0;
  std::vector<End> end_;
  std::vector<std::vector<Part>> parts_;
  std::vector<std::string> crossing_covers_;  // by layer: the tabulated name
  std::vector<const CrossingTable*> crossing_;
  std::vector<const DiagonalTable*> diagonal_;
};

class Evaluator
{
 public:
  // Throws std::invalid_argument for a model layer the stack lacks or a
  // `dbu` below 1.
  Evaluator(const fsv::Stack& stack,
            const Model& model,
            int dbu,
            const EvaluatorOptions& options = {});

  // The stack's conductors ascending by bottom.
  int layerCount() const { return static_cast<int>(layers_.size()); }
  const std::string& layerName(int layer) const { return names_[layer]; }
  // The layer whose z extent `box` has, -1 for none.
  int layerOf(const fsv::Box& box) const;
  int dbu() const { return dbu_; }
  // How far around a box of `layer` the boxes that can change its lookups
  // reach, in x-y and database units: the farthest last spacing, gap or
  // reach of the layer's tables, to the nearest unit. Boxes beyond it are
  // ignored.
  int radius(int layer) const { return radius_[layer]; }

  // Appends to `out` the boxes that can change the estimate of box `box`,
  // a box of `boxes` on a conductor layer, from the answers of `around`
  // about them; ascending, each once, all within radius() of it.
  // On its own layer: those touching it; those facing its ends; on each
  // side the nearest neighbors (BesideQuery); and at each end of those
  // that the estimate reads (one within the box's span, or the end on the
  // side of a box's end of the nearest neighbor running past that), within
  // the box's reach, those touching the neighbor there, facing the end,
  // and nearest beyond it beside the end. On any other layer: those over
  // the box, those beside it within the diagonal reach, and the nearest
  // over its line past each end (PastQuery). A box has these along the
  // axis it is estimated along: its long axis; for a pad (not twice as long
  // as wide) that wires of its net overlap, all running one way, theirs;
  // for any other square, both.
  void gather(const std::vector<EvalBox>& boxes,
              int box,
              Surroundings& around,
              std::vector<int>& out) const;

  // Gives, for box `box`, ascending indices of at least the boxes that
  // gather() gives, each once.
  using Candidates = std::function<void(int box, std::vector<int>& out)>;

  // Adds the contributions of the net whose boxes are `target` (indices
  // into `boxes`, ascending; its vias included) to `out`, in a fixed order.
  // Throws std::out_of_range for a context the model has no table for,
  // after falling back to the contexts with fewer covers.
  void evaluate(const std::vector<EvalBox>& boxes,
                const std::vector<int>& target,
                const Candidates& candidates,
                std::vector<Contribution>& out,
                EvalCounts* counts = nullptr) const;

 private:
  // gather() on the box's own layer, for its estimate along `axis`.
  void gatherOwnLayer(const std::vector<EvalBox>& boxes,
                      const EvalBox& box,
                      odb::Orientation2D axis,
                      Surroundings& around,
                      std::vector<int>& out) const;
  // What the estimate of `box` reads around the low or high end along
  // `axis` of `neighbor`, a box beside it on its `high` or low side across
  // the axis: within `bound`, the box's reach on the layer.
  void gatherNeighborEnd(const odb::Rect& neighbor,
                         bool at_lo,
                         const EvalBox& box,
                         odb::Orientation2D axis,
                         bool high,
                         const odb::Rect& bound,
                         Surroundings& around,
                         std::vector<int>& out) const;
  // gather() on the other layers, for the box's estimate along `axis`.
  void gatherOtherLayers(const EvalBox& box,
                         odb::Orientation2D axis,
                         Surroundings& around,
                         std::vector<int>& out) const;

  const fsv::Stack& stack_;
  const Model& model_;
  const EvaluatorOptions options_;
  const int dbu_;
  std::vector<fsv::Stack::Layer> layers_;
  std::vector<std::string> names_;
  std::vector<LayerTables> tables_;  // per layer
  // In database units.
  std::vector<int> radius_;
  // Per layer, the farthest lateral spacing, crossing gap and facing gap.
  std::vector<int> lateral_reach_;
  std::vector<int> crossing_reach_;
  std::vector<int> facing_reach_;
  // Per (layer, other layer), the diagonal table's last gap; 0 for none.
  std::vector<std::vector<int>> diagonal_reach_;
};

// A net's capacitance by brute force: the contributions summed.
struct NetEstimate : EvalCounts
{
  double ground = 0;  // to the ground plane, fF
  // The ground by source.
  std::array<double, static_cast<size_t>(Ground::kCount)> ground_sources{};
  std::map<NetIndex, double> couplings;  // by net; the target excluded
  // The couplings by source.
  std::map<NetIndex, std::array<double, static_cast<size_t>(Source::kCount)>>
      sources;
  int vias = 0;  // boxes on via layers, which add nothing yet

  double total() const;
};

// The database units per µm estimate() rounds a geometry's x-y to: exact
// for layout read from a database at 1000, 2000 or 4000 per µm, fine enough
// (0.01 nm) that patterns off any grid lose nothing measurable, and ±21 mm
// of range.
constexpr int kEstimateDbu = 100000;

// Merges overlapping pads of [first, end) of `boxes`: two boxes of one net
// on one conductor layer, neither a pin nor at least twice as long as wide,
// whose union fills at least kPadFill of their bounding box become that
// bounding box, so that a via stack's pads count as one shape with two ends.
// Returns, for each box left in [first, end), the index of the first box it
// came from.
constexpr double kPadFill = 0.9;
std::vector<int> mergePads(std::vector<EvalBox>& boxes, size_t first = 0);

// Estimates a target net of a geometry whose boxes lie on the stack's
// layers, with every box of the geometry as candidates, its x-y rounded to
// `dbu` units per µm. Boxes between layers are vias; pads merge as
// mergePads does. Throws
// std::invalid_argument for a box on no layer or out of range, and
// std::out_of_range as Evaluator::evaluate does. The boxes of net `pins`,
// when given, are the target's instance pins: of its net, but context, as
// extraction treats them.
NetEstimate estimate(const fsv::Geometry& geometry,
                     const fsv::Stack& stack,
                     const Model& model,
                     NetIndex target,
                     const EvaluatorOptions& options = {},
                     int dbu = kEstimateDbu,
                     NetIndex pins = kNullNetIndex);

}  // namespace pex

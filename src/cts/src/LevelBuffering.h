// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#pragma once

#include <vector>

#include "ClockDelayModel.h"
#include "sta/Liberty.hh"

namespace cts {

// Phase 2 of LoadDrivenBufferingPlan.md: pick the buffering for one H-tree
// level from the load it actually drives.
//
// The signature is the whole point.  computeMinDelaySegment() takes an input
// cap and *returns* a load, which inverts the physics -- a segment's load is
// determined by the subtree beneath it, not chosen to minimize delay.  Here
// load goes in and input capacitance comes out, so levels compose into a
// recurrence that can be solved leaf-to-root:
//
//   C_load(k)    = fanout(k) * C_in(buf(k+1)) + c_wire * len(k)
//   C_load(leaf) = cluster load
//
// This is solvable in a single bottom-up pass because input pin capacitance is
// a cell property: constant under NLDM, only weakly driver-dependent under CCS
// effective-cap.  It therefore does not depend on slew, so the load recurrence
// and the slew recurrence separate.  Slew still propagates top-down, but once
// the masters are chosen that is an evaluation, not a decision -- which is why
// pass C verifies rather than selects.
class LevelBuffering
{
 public:
  struct Plan
  {
    sta::LibertyCell* master = nullptr;
    int count = 0;          // buffers placed along the segment
    double in_cap = 0.0;    // load this segment presents to its parent
    double delay = 0.0;     // segment delay, seconds
    double out_slew = 0.0;  // slew delivered to the far end
    double area = 0.0;      // total cell area of this segment's buffers
    bool feasible = false;  // no candidate met the slew/cap limits

    // Buffer positions as fractions of segment length, ascending.  The first
    // is 0: a buffer sits at the head of the segment, on the parent's
    // branching point.
    //
    // Head placement is deliberate.  It makes the parent see only C_in, with
    // no wire of this segment, so each level's delay depends solely on its own
    // geometry.  That decoupling is what a skew-driven tree wants, and it is
    // why in_cap is a pure pin capacitance.  Note it produces a different
    // topology from the LUT path, which spreads buffers at fractional offsets
    // and therefore hands the parent wire as well -- level loads are not
    // comparable between the two, only path-level quantities are.
    std::vector<double> offsets;
  };

  LevelBuffering(const ClockDelayModel* model,
                 std::vector<sta::LibertyCell*> buffers);

  // NOTE: an unbuffered level is priced here with a closed-form wireDelay,
  // because it has no driver of its own to hand the calculator.  Physically it
  // belongs to the stage of whichever buffer sits above it -- a run of
  // unbuffered levels between two buffered ones IS one stage -- so the
  // per-level split is an artefact.  Worse, the buffered level above receives
  // that run as a lumped capacitance (evaluate()'s extra_load), so the
  // calculator never sees its resistance and gets no resistive shielding.
  // Deferring the unbuffered case until a real driver is known would fix both,
  // but the span is a tree (stem plus fanout branches), which needs a branched
  // parasitic that stageDelay cannot build, and it makes an Option's delay
  // incomplete, which breaks the soundness of prune()'s dominance test.
  // See the appendix of the algorithm report.

  // Look up a liberty cell by name from the model's network.  HTreeBuilder
  // has odb but not sta, so it cannot do this itself.
  sta::LibertyCell* findCell(const std::string& name) const;

  double wireCapPerDbu() const;

  // Buffering for a segment of length_dbu driving load_cap farads, entered
  // with in_slew.  Minimizes delay subject to each stage meeting the master's
  // max wire length; ties break toward fewer and smaller buffers.
  Plan select(double length_dbu, double load_cap, double in_slew) const;

  // Buffering for the whole level chain.  lengths and fanouts are root-first;
  // fanouts[k] is how many level-k segments each level-(k-1) segment drives.
  // leaf_load is what the deepest level drives.  Returns one plan per level,
  // root-first.
  //
  // This is a dynamic program, not a greedy sweep, and it has to be.  A
  // buffer's value is isolating load, and that value is realized at the
  // *parent*: leaving a segment unbuffered costs nothing locally (no gate
  // delay, no area) and hands the parent the whole downstream capacitance.
  // Choosing level by level, cheapest first, therefore always drops buffers
  // and pushes the bill upward -- measured at +193% insertion delay on
  // jpeg_sky130hd.
  //
  // So instead of committing to one plan per level, carry the set of
  // non-inferior (in_cap, cumulative delay, cumulative area) options up from
  // the leaves and let each parent choose against the whole frontier.  A
  // level can then accept a worse local delay when the isolation it buys pays
  // for itself above.  This is van Ginneken's option-set DP specialized to a
  // chain: the H-tree is symmetric, so the levels form a chain rather than a
  // tree, which makes the DP an order simpler than the general case.
  //
  // leaf_load_sigma is the branch-to-branch standard deviation of leaf_load.
  // It is not a refinement: without it the DP optimizes delay against a mean
  // leaf load that no actual branch has, and since a level left unbuffered
  // hands its parent the whole downstream subtree capacitance, that dispersion
  // reaches the top undamped.  See the skew term in solve().
  // The stage below the deepest trunk level: one leaf buffer driving its
  // cluster.  It is not a choice -- the master and the count are fixed by sink
  // clustering -- but it has to be modelled, because it is where the edge the
  // trunk delivers turns into arrival spread.  Without it the slew-dispersion
  // term has to take its d(delay)/d(slew) from the driving stage as a
  // stand-in, which is the wrong operating point.
  struct LeafStage
  {
    sta::LibertyCell* cell = nullptr;  // sink buffer
    double load = 0.0;                 // mean cluster pin capacitance, F
    double load_sigma = 0.0;           // its spread across clusters
    double wire_dbu = 0.0;             // mean star out to the cluster
    bool valid() const { return cell != nullptr && load > 0.0; }
  };

  // The level-0 buffer that drives fanouts[0] level-1 segments.
  struct RootStage
  {
    sta::LibertyCell* cell = nullptr;
    double load = 0.0;
    double delay = 0.0;
    double out_slew = 0.0;
  };

  // root_cell: the root master actually built.  When set, root_slew is the
  // edge at its input and level 1 is entered with the root's output edge on
  // that option's load.  When null, root_slew is the edge entering level 1.
  std::vector<Plan> solve(const std::vector<double>& lengths_dbu,
                          const std::vector<int>& fanouts,
                          double leaf_load,
                          double leaf_load_sigma,
                          double leaf_load_max,
                          double root_slew,
                          const LeafStage& leaf,
                          sta::LibertyCell* root_cell = nullptr,
                          RootStage* root = nullptr) const;

 private:
  // One entry on a level's Pareto frontier: a choice at this level plus the
  // consequences of everything below it.
  struct Option
  {
    Plan plan;
    double in_cap = 0.0;  // presented to the parent
    double delay = 0.0;   // cumulative, this level down to the leaves
    double area = 0.0;    // cumulative, weighted by branch count
    int child = -1;       // index into the level below's frontier

    // Branch-to-branch standard deviation of in_cap, in farads.  A buffered
    // segment presents its head buffer's pin capacitance, which is the same on
    // every branch, so this is zero; an unbuffered segment presents whatever
    // the subtree below it happens to weigh, so the dispersion passes through.
    double in_cap_sigma = 0.0;
    // Cumulative arrival spread this chain admits, in seconds, combined in
    // quadrature down the levels.
    double skew = 0.0;

    // Wire, in dbu, that the nearest buffer above this level has to reach
    // across: this segment plus every unbuffered level beneath it, weighted by
    // fanout.  Zero once a level is buffered, because head placement ends the
    // parent's net at that buffer's input pin.  This is the length rsz's
    // repair_clock_nets measures -- it looks at the net's Steiner span, not one
    // level's segment -- so it is what has to be bounded to keep repair out of
    // the tree.
    double span_dbu = 0.0;
  };

  // Candidate options for one level given the load it must drive, and the
  // dispersion of that load across branches.  With root_cell set the level is
  // driven by the root, and in_slew is the root's input edge.
  std::vector<Option> expand(double length_dbu,
                             double load_cap,
                             double load_sigma,
                             double in_slew,
                             double child_span_dbu = 0.0,
                             bool tail = false,
                             const LeafStage* leaf = nullptr,
                             double limit_load = 0.0,
                             sta::LibertyCell* root_cell = nullptr,
                             double root_fanout = 1.0) const;

  // Delay and slew of the leaf stage entered with in_slew.  Uses the real
  // calculator over the cluster star, so it is the same machinery as any
  // buffered trunk stage.
  ClockDelayModel::StageResult leafStage(const LeafStage& leaf,
                                         double in_slew) const;

  // The root driving root_fanout level-1 segments of seg_in_cap each.
  ClockDelayModel::Result rootDrive(sta::LibertyCell* root_cell,
                                    double root_fanout,
                                    double seg_in_cap,
                                    double in_slew) const;

  // Drop options that another option beats on every axis.
  static void prune(std::vector<Option>& options);

  // tail: put the last buffer at the far end of the segment, on the branching
  // point, instead of at the head.  Used for the deepest level, where the
  // buffer's job is to drive the sink cluster rather than the segment -- see
  // the note in solve().
  Plan evaluate(sta::LibertyCell* master,
                int count,
                double length_dbu,
                double load_cap,
                double in_slew,
                bool tail = false) const;

  const ClockDelayModel* model_;
  std::vector<sta::LibertyCell*> buffers_;
};

}  // namespace cts

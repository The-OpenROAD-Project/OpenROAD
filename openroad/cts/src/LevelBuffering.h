// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#pragma once

#include <vector>

#include "ClockDelayModel.h"
#include "sta/Liberty.hh"

namespace cts {

// Selects the buffering of each H-tree level from the load it drives, solving
// leaf to root:
//
//   C_load(k)    = fanout(k) * C_in(level k+1) + c_wire * len(k)
//   C_load(leaf) = cluster load
class LevelBuffering
{
 public:
  // Limits a plan is checked against.
  enum class Limit
  {
    kNone,
    kSlew,
    kCapacitance,
    kWireLength
  };
  static const char* limitName(Limit limit);

  struct Plan
  {
    sta::LibertyCell* master = nullptr;
    int count = 0;          // buffers placed along the segment
    double in_cap = 0.0;    // load this segment presents to its parent
    double delay = 0.0;     // segment delay, seconds
    double out_slew = 0.0;  // slew delivered to the far end
    double area = 0.0;      // total cell area of this segment's buffers
    // Largest relative excess over the slew, capacitance, and wire length
    // limits; 0 unless solved relaxed.
    double violation = 0.0;
    Limit violated = Limit::kNone;  // limit with that excess
    bool feasible = false;          // false if no candidate meets the limits

    // Buffer positions as ascending fractions of segment length.
    std::vector<double> offsets;
  };

  LevelBuffering(const ClockDelayModel* model,
                 std::vector<sta::LibertyCell*> buffers);

  // Liberty cell by name, from the candidates or the model's network.
  sta::LibertyCell* findCell(const std::string& name) const;

  double wireCapPerDbu() const;

  // The sink buffer below the deepest trunk level driving its cluster.
  struct LeafStage
  {
    sta::LibertyCell* cell = nullptr;  // sink buffer
    double load = 0.0;                 // mean cluster pin capacitance, F
    double load_sigma = 0.0;           // its spread across clusters
    double wire_dbu = 0.0;             // mean star out to the cluster
    bool valid() const { return cell != nullptr && load > 0.0; }
  };

  // Buffering for the level chain by dynamic programming over a Pareto
  // frontier of (in_cap, delay, area, skew) options, leaf to root.  lengths
  // and fanouts are root first; fanouts[k] is how many level-k segments each
  // level-(k-1) segment drives.  leaf_load_sigma is the branch-to-branch
  // deviation of leaf_load and leaf_load_max its heaviest branch.  When
  // root_cell is set, root_slew is the root's input slew; otherwise it is the
  // slew entering level 1.  With relaxed, limits are not enforced and the
  // chain with the smallest violation is chosen.  Returns one plan per level,
  // root first; all infeasible if no chain meets the limits.
  std::vector<Plan> solve(const std::vector<double>& lengths_dbu,
                          const std::vector<int>& fanouts,
                          double leaf_load,
                          double leaf_load_sigma,
                          double leaf_load_max,
                          double root_slew,
                          const LeafStage& leaf,
                          sta::LibertyCell* root_cell = nullptr,
                          bool relaxed = false) const;

 private:
  // A level's choice combined with the chosen options below it.
  struct Option
  {
    Plan plan;
    double in_cap = 0.0;  // presented to the parent
    double delay = 0.0;   // cumulative, this level down to the leaves
    double area = 0.0;    // cumulative, weighted by branch count
    int child = -1;       // index into the level below's frontier

    // Branch-to-branch standard deviation of in_cap; 0 when buffered.
    double in_cap_sigma = 0.0;
    // Cumulative arrival spread, seconds, combined in quadrature over levels.
    double skew = 0.0;
    // Unbuffered wire the buffer above must drive, in dbu; 0 when buffered.
    double span_dbu = 0.0;
    // Largest Plan::violation of this level and those below.
    double violation = 0.0;
  };

  // Feasible (master, count) options for one level, plus the unbuffered one,
  // driving load_cap with deviation load_sigma.  With root_cell set the level
  // is driven by the root and in_slew is the root's input slew.
  std::vector<Option> expand(double length_dbu,
                             double load_cap,
                             double load_sigma,
                             double in_slew,
                             double child_span_dbu = 0.0,
                             bool tail = false,
                             const LeafStage* leaf = nullptr,
                             double limit_load = 0.0,
                             sta::LibertyCell* root_cell = nullptr,
                             double root_fanout = 1.0,
                             bool relaxed = false) const;

  // Delay and slew of the leaf stage entered with in_slew.
  ClockDelayModel::StageResult leafStage(const LeafStage& leaf,
                                         double in_slew) const;

  // The root driving root_fanout level-1 segments of seg_in_cap each.
  ClockDelayModel::Result rootDrive(sta::LibertyCell* root_cell,
                                    double root_fanout,
                                    double seg_in_cap,
                                    double in_slew) const;

  // Drop dominated options, then keep the kMaxFrontier lowest-delay ones.
  static void prune(std::vector<Option>& options);
  // Drop options that another option beats on every axis.
  static void removeDominated(std::vector<Option>& options);

  // Delay, slew, and load of count buffers of master along the segment.
  // Buffers sit at the head of each stage, or at the far end with tail.
  // Infeasible if a limit is exceeded, unless relaxed.
  Plan evaluate(sta::LibertyCell* master,
                int count,
                double length_dbu,
                double load_cap,
                double in_slew,
                bool tail = false,
                bool relaxed = false) const;

  const ClockDelayModel* model_;
  std::vector<sta::LibertyCell*> buffers_;
};

}  // namespace cts

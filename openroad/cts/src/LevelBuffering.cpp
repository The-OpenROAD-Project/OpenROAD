// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#include "LevelBuffering.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>

namespace cts {

// Maximum buffers per segment.
static constexpr int kMaxBuffersPerSegment = 32;

// Fraction above the best delay accepted in exchange for less area.
static constexpr double kDelayTolerance = 0.02;

// Maximum Pareto frontier size per level.
static constexpr size_t kMaxFrontier = 64;

// Weight of skew against delay in the root objective; both are seconds.
static constexpr double kSkewWeight = 1.0;

LevelBuffering::LevelBuffering(const ClockDelayModel* model,
                               std::vector<sta::LibertyCell*> buffers)
    : model_(model), buffers_(std::move(buffers))
{
}

// The segment is split into count equal stages, each driving its wire and the
// next buffer's input; the last stage drives load_cap.
LevelBuffering::Plan LevelBuffering::evaluate(sta::LibertyCell* master,
                                              const int count,
                                              const double length_dbu,
                                              const double load_cap,
                                              const double in_slew,
                                              const bool tail) const
{
  Plan plan;
  plan.master = master;
  plan.count = count;

  // count == 0: plain wire; the parent drives its capacitance and load_cap.
  if (count == 0) {
    const ClockDelayModel::Result wire
        = model_->wireDelay(length_dbu, load_cap, in_slew);

    // Without a master, use the tightest limits among the candidates.
    double tightest_slew = 0.0;
    double tightest_len = 0.0;
    for (sta::LibertyCell* candidate : buffers_) {
      const double limit = model_->maxSlew(candidate);
      if (limit > 0.0 && (tightest_slew == 0.0 || limit < tightest_slew)) {
        tightest_slew = limit;
      }
      const double len = model_->maxWireLength(candidate);
      if (len > 0.0 && (tightest_len == 0.0 || len < tightest_len)) {
        tightest_len = len;
      }
    }
    if (tightest_slew > 0.0 && wire.out_slew > tightest_slew) {
      return plan;
    }
    if (tightest_len > 0.0 && length_dbu > tightest_len) {
      return plan;
    }

    plan.delay = wire.delay;
    plan.out_slew = wire.out_slew;
    plan.in_cap = model_->capPerDBU() * length_dbu + load_cap;
    plan.area = 0.0;
    plan.feasible = true;
    return plan;
  }

  const double stage_len = length_dbu / std::max(count, 1);
  const double max_len = model_->maxWireLength(master);
  if (max_len > 0.0 && stage_len > max_len) {
    return plan;  // infeasible: this stage cannot drive its own wire
  }

  // A zero limit means the library declares none, not a limit of zero.
  const double slew_limit = model_->maxSlew(master);
  const double load_limit = model_->maxLoad(master);

  const double buf_in_cap = model_->inputCap(master);
  double slew = in_slew;
  double delay = 0.0;

  // Tail placement: buffers at 1/count .. 1, the last on the branching point;
  // the parent drives the first stage's wire.
  if (tail) {
    const ClockDelayModel::Result lead
        = model_->wireDelay(stage_len, buf_in_cap, in_slew);
    delay = lead.delay;
    slew = lead.out_slew;

    for (int stage = 0; stage < count; ++stage) {
      const bool last = (stage == count - 1);
      if (last) {
        // Last buffer drives the leaf distribution wire, estimated as one
        // stage length, plus load_cap.
        const double leaf_wire_cap = model_->capPerDBU() * stage_len;
        if (load_limit > 0.0 && load_cap + leaf_wire_cap > load_limit) {
          return plan;
        }
        const double extra = std::max(0.0, load_cap - buf_in_cap);
        const ClockDelayModel::StageResult st
            = model_->stageDelay(master, stage_len, extra, slew);
        if (st.valid) {
          delay += st.delay;
          slew = st.out_slew;
        } else {
          const ClockDelayModel::Result gate
              = model_->bufferDelay(master, load_cap + leaf_wire_cap, slew);
          const ClockDelayModel::Result wire
              = model_->wireDelay(stage_len, load_cap, gate.out_slew);
          delay += gate.delay + wire.delay;
          slew = wire.out_slew;
        }
      } else {
        const double stage_load = model_->capPerDBU() * stage_len + buf_in_cap;
        if (load_limit > 0.0 && stage_load > load_limit) {
          return plan;
        }
        const ClockDelayModel::StageResult st
            = model_->stageDelay(master, stage_len, 0.0, slew);
        if (st.valid) {
          delay += st.delay;
          slew = st.out_slew;
        } else {
          const ClockDelayModel::Result gate
              = model_->bufferDelay(master, stage_load, slew);
          const ClockDelayModel::Result wire
              = model_->wireDelay(stage_len, buf_in_cap, gate.out_slew);
          delay += gate.delay + wire.delay;
          slew = wire.out_slew;
        }
      }
      if (slew_limit > 0.0 && slew > slew_limit) {
        return plan;
      }
    }

    plan.area = model_->area(master) * count;
    plan.delay = delay;
    plan.out_slew = slew;
    // The parent drives the lead wire as well as the first buffer's pin.
    plan.in_cap = model_->capPerDBU() * stage_len + buf_in_cap;
    plan.offsets.reserve(count);
    for (int stage = 1; stage <= count; ++stage) {
      plan.offsets.push_back(static_cast<double>(stage) / count);
    }
    plan.feasible = true;
    return plan;
  }

  for (int stage = 0; stage < count; ++stage) {
    const bool last = (stage == count - 1);
    const double downstream_pin = last ? load_cap : buf_in_cap;
    const double wire_cap = model_->capPerDBU() * stage_len;
    const double stage_load = wire_cap + downstream_pin;

    if (load_limit > 0.0 && stage_load > load_limit) {
      return plan;  // infeasible: over the cell's max capacitance
    }

    // stageDelay's load is a copy of master, so only the excess over its input
    // pin is extra; fall back to the closed form if it fails.
    const double extra
        = std::max(0.0, downstream_pin - model_->inputCap(master));
    const ClockDelayModel::StageResult st
        = model_->stageDelay(master, stage_len, extra, slew);
    if (st.valid) {
      delay += st.delay;
      slew = st.out_slew;
    } else {
      const ClockDelayModel::Result gate
          = model_->bufferDelay(master, stage_load, slew);
      const ClockDelayModel::Result wire
          = model_->wireDelay(stage_len, downstream_pin, gate.out_slew);
      delay += gate.delay + wire.delay;
      slew = wire.out_slew;
    }

    if (slew_limit > 0.0 && slew > slew_limit) {
      return plan;  // infeasible: over the cell's max transition
    }
  }

  plan.area = model_->area(master) * count;

  plan.delay = delay;
  plan.out_slew = slew;
  // Head placement: the parent drives only the first buffer's input.
  plan.in_cap = buf_in_cap;
  plan.offsets.reserve(count);
  for (int stage = 0; stage < count; ++stage) {
    plan.offsets.push_back(static_cast<double>(stage) / count);
  }
  plan.feasible = true;
  return plan;
}

LevelBuffering::Plan LevelBuffering::select(const double length_dbu,
                                            const double load_cap,
                                            const double in_slew) const
{
  std::vector<Plan> feasible;

  const Plan unbuffered = evaluate(nullptr, 0, length_dbu, load_cap, in_slew);
  if (unbuffered.feasible) {
    feasible.push_back(unbuffered);
  }

  for (sta::LibertyCell* master : buffers_) {
    if (master == nullptr) {
      continue;
    }
    // Fewest buffers that keep every stage within the master's max length.
    const double max_len = model_->maxWireLength(master);
    int min_count = 1;
    if (max_len > 0.0) {
      min_count
          = std::max(1, static_cast<int>(std::ceil(length_dbu / max_len)));
    }
    if (min_count > kMaxBuffersPerSegment) {
      continue;
    }

    double best_for_master = 0.0;
    for (int count = min_count; count <= kMaxBuffersPerSegment; ++count) {
      const Plan plan = evaluate(master, count, length_dbu, load_cap, in_slew);
      if (!plan.feasible) {
        // A larger count may still meet the limits.
        continue;
      }
      // Delay is convex in count; stop once it rises.
      if (best_for_master > 0.0 && plan.delay > best_for_master) {
        break;
      }
      best_for_master = plan.delay;
      feasible.push_back(plan);
    }
  }

  if (feasible.empty()) {
    return Plan{};
  }

  double best_delay = feasible.front().delay;
  for (const Plan& plan : feasible) {
    best_delay = std::min(best_delay, plan.delay);
  }

  const double budget = best_delay * (1.0 + kDelayTolerance);
  const Plan* cheapest = nullptr;
  for (const Plan& plan : feasible) {
    if (plan.delay > budget) {
      continue;
    }
    if (cheapest == nullptr || plan.area < cheapest->area
        || (plan.area == cheapest->area && plan.delay < cheapest->delay)) {
      cheapest = &plan;
    }
  }

  return cheapest ? *cheapest : feasible.front();
}

sta::LibertyCell* LevelBuffering::findCell(const std::string& name) const
{
  for (sta::LibertyCell* cell : buffers_) {
    if (cell != nullptr && name == cell->name()) {
      return cell;
    }
  }
  return model_->findCell(name);
}

double LevelBuffering::wireCapPerDbu() const
{
  return model_->capPerDBU();
}

ClockDelayModel::StageResult LevelBuffering::leafStage(
    const LeafStage& leaf,
    const double in_slew) const
{
  ClockDelayModel::StageResult r;
  if (!leaf.valid()) {
    return r;
  }
  const double extra = std::max(0.0, leaf.load - model_->inputCap(leaf.cell));
  r = model_->stageDelay(leaf.cell, leaf.wire_dbu, extra, in_slew);
  if (!r.valid) {
    const ClockDelayModel::Result gate
        = model_->bufferDelay(leaf.cell, leaf.load, in_slew);
    r.delay = gate.delay;
    r.out_slew = gate.out_slew;
    r.valid = true;
  }
  return r;
}

ClockDelayModel::Result LevelBuffering::rootDrive(sta::LibertyCell* root_cell,
                                                  const double root_fanout,
                                                  const double seg_in_cap,
                                                  const double in_slew) const
{
  return model_->bufferDelay(root_cell, root_fanout * seg_in_cap, in_slew);
}

std::vector<LevelBuffering::Option> LevelBuffering::expand(
    const double length_dbu,
    const double load_cap,
    const double load_sigma,
    const double in_slew,
    const double child_span_dbu,
    const bool tail,
    const LeafStage* leaf,
    const double limit_load,
    sta::LibertyCell* root_cell,
    const double root_fanout) const
{
  std::vector<Option> options;
  // Limits hold on the heaviest branch, not just the mean one.
  const bool check_heaviest = limit_load > load_cap;

  // Slew entering this level: in_slew, or the root's output slew on the
  // candidate's in_cap when the root drives it.
  const auto entry_slew = [&](sta::LibertyCell* master, const int count) {
    if (root_cell == nullptr) {
      return in_slew;
    }
    const Plan probe
        = evaluate(master, count, length_dbu, load_cap, in_slew, tail);
    if (!probe.feasible) {
      return in_slew;
    }
    return rootDrive(root_cell, root_fanout, probe.in_cap, in_slew).out_slew;
  };

  // Shortest max wire length among the candidates.
  double tightest_len = 0.0;
  for (sta::LibertyCell* candidate : buffers_) {
    const double len = model_->maxWireLength(candidate);
    if (len > 0.0 && (tightest_len == 0.0 || len < tightest_len)) {
      tightest_len = len;
    }
  }

  // Arrival spread caused by load_sigma, by finite differences: the change in
  // this stage's delay plus the change in its output slew times the next
  // stage's delay sensitivity to slew.
  const auto sensitivity = [&](const Plan& plan,
                               sta::LibertyCell* master,
                               const int count,
                               const double slew) {
    if (load_sigma <= 0.0 || load_cap <= 0.0) {
      return 0.0;
    }
    const double step = 0.05 * load_cap;
    const Plan bumped
        = evaluate(master, count, length_dbu, load_cap + step, slew, tail);
    if (!bumped.feasible) {
      return 0.0;
    }
    const double d_delay_dcap = std::abs(bumped.delay - plan.delay) / step;

    // Next stage's delay per unit of input slew: the leaf stage when known,
    // otherwise this stage's master as a stand-in.
    double d_delay_dslew = 0.0;
    if (leaf != nullptr && leaf->valid() && plan.out_slew > 0.0) {
      const double sstep = 0.05 * plan.out_slew;
      const double a = leafStage(*leaf, plan.out_slew).delay;
      const double b = leafStage(*leaf, plan.out_slew + sstep).delay;
      d_delay_dslew = std::abs(b - a) / sstep;
    } else {
      sta::LibertyCell* probe = master != nullptr ? master : buffers_.front();
      if (probe != nullptr && plan.out_slew > 0.0) {
        const double sstep = 0.05 * plan.out_slew;
        const double a
            = model_->bufferDelay(probe, load_cap, plan.out_slew).delay;
        const double b
            = model_->bufferDelay(probe, load_cap, plan.out_slew + sstep).delay;
        d_delay_dslew = std::abs(b - a) / sstep;
      }
    }
    const double d_slew_dcap = std::abs(bumped.out_slew - plan.out_slew) / step;

    // Both terms come from the same deviation, so they add linearly.
    return (d_delay_dcap + d_slew_dcap * d_delay_dslew) * load_sigma;
  };

  const double unbuffered_slew = entry_slew(nullptr, 0);
  Plan unbuffered = evaluate(nullptr, 0, length_dbu, load_cap, unbuffered_slew);
  // The parent's net spans this segment and the unbuffered wire below it.
  const double unbuffered_span = length_dbu + child_span_dbu;
  if (tightest_len > 0.0 && unbuffered_span > tightest_len) {
    unbuffered.feasible = false;
  }
  if (unbuffered.feasible && check_heaviest
      && !evaluate(nullptr, 0, length_dbu, limit_load, unbuffered_slew)
              .feasible) {
    unbuffered.feasible = false;
  }
  if (unbuffered.feasible) {
    Option option{unbuffered, unbuffered.in_cap, 0.0, 0.0, -1};
    option.span_dbu = unbuffered_span;
    // Unbuffered, the load deviation passes through to the parent.
    option.in_cap_sigma = load_sigma;
    option.skew = sensitivity(unbuffered, nullptr, 0, unbuffered_slew);
    options.push_back(option);
  }

  for (sta::LibertyCell* master : buffers_) {
    if (master == nullptr) {
      continue;
    }
    const double max_len = model_->maxWireLength(master);
    int min_count = 1;
    if (max_len > 0.0) {
      min_count
          = std::max(1, static_cast<int>(std::ceil(length_dbu / max_len)));
    }
    if (min_count > kMaxBuffersPerSegment) {
      continue;
    }

    double best_delay = 0.0;
    for (int count = min_count; count <= kMaxBuffersPerSegment; ++count) {
      const double slew = entry_slew(master, count);
      Plan plan = evaluate(master, count, length_dbu, load_cap, slew, tail);
      if (!plan.feasible) {
        continue;
      }
      // Delay is convex in count; stop once it rises.
      if (best_delay > 0.0 && plan.delay > best_delay) {
        break;
      }
      // The last buffer also drives the unbuffered wire below.
      if (max_len > 0.0 && (length_dbu / count) + child_span_dbu > max_len) {
        continue;
      }
      if (check_heaviest
          && !evaluate(master, count, length_dbu, limit_load, slew, tail)
                  .feasible) {
        continue;
      }
      best_delay = plan.delay;
      Option option{plan, plan.in_cap, 0.0, 0.0, -1};
      // Buffered: the parent sees a fixed pin cap, so in_cap_sigma stays 0.
      option.span_dbu = 0.0;
      option.skew = sensitivity(plan, master, count, slew);
      options.push_back(option);
    }
  }

  return options;
}

// Keeps options not dominated on in_cap, delay, area, and skew, then trims the
// frontier to the kMaxFrontier lowest-delay entries.
void LevelBuffering::prune(std::vector<Option>& options)
{
  std::vector<Option> kept;
  kept.reserve(options.size());
  for (const Option& a : options) {
    bool dominated = false;
    for (const Option& b : options) {
      if (&a == &b) {
        continue;
      }
      const bool better_or_equal = b.in_cap <= a.in_cap && b.delay <= a.delay
                                   && b.area <= a.area && b.skew <= a.skew;
      const bool strictly_better = b.in_cap < a.in_cap || b.delay < a.delay
                                   || b.area < a.area || b.skew < a.skew;
      if (better_or_equal && strictly_better) {
        dominated = true;
        break;
      }
    }
    if (!dominated) {
      kept.push_back(a);
    }
  }

  if (kept.size() > kMaxFrontier) {
    std::sort(kept.begin(), kept.end(), [](const Option& a, const Option& b) {
      return a.delay < b.delay;
    });
    kept.resize(kMaxFrontier);
  }

  options.swap(kept);
}

std::vector<LevelBuffering::Plan> LevelBuffering::solve(
    const std::vector<double>& lengths_dbu,
    const std::vector<int>& fanouts,
    const double leaf_load,
    const double leaf_load_sigma,
    const double leaf_load_max,
    const double root_slew,
    const LeafStage& leaf,
    sta::LibertyCell* root_cell) const
{
  const int levels = static_cast<int>(lengths_dbu.size());
  std::vector<Plan> plans(levels);
  if (levels == 0) {
    return plans;
  }
  // The root drives fanouts[0] level-1 segments.
  const double root_fanout = std::max(fanouts[0], 1);

  // Number of segments at each level, to count area over the whole tree.
  std::vector<double> branches(levels, 1.0);
  for (int k = 0; k < levels; ++k) {
    const double fan = std::max(fanouts[k], 1);
    branches[k] = (k == 0) ? fan : branches[k - 1] * fan;
  }

  std::vector<double> slews(levels, root_slew);

  // Two sweeps: the second uses the slews delivered by the first's solution.
  for (int sweep = 0; sweep < 2; ++sweep) {
    std::vector<std::vector<Option>> frontier(levels);

    for (int k = levels - 1; k >= 0; --k) {
      if (k == levels - 1) {
        // Deepest level: buffered with tail placement, because
        // createClockSubNets() forces a buffer at the end of every deepest
        // segment anyway.
        frontier[k] = expand(lengths_dbu[k],
                             leaf_load,
                             leaf_load_sigma,
                             slews[k],
                             /* child_span_dbu */ 0.0,
                             /* tail */ true,
                             leaf.valid() ? &leaf : nullptr,
                             leaf_load_max,
                             k == 0 ? root_cell : nullptr,
                             root_fanout);
        std::vector<Option> buffered;
        for (const Option& option : frontier[k]) {
          if (option.plan.count > 0) {
            buffered.push_back(option);
          }
        }
        // Keep unbuffered options only if no buffered one is feasible.
        if (!buffered.empty()) {
          frontier[k].swap(buffered);
        }
        for (Option& option : frontier[k]) {
          option.delay = option.plan.delay;
          option.area = option.plan.area * branches[k];
          // Add the leaf stage delay and the skew from its load deviation.
          if (leaf.valid()) {
            const ClockDelayModel::StageResult ls
                = leafStage(leaf, option.plan.out_slew);
            if (ls.valid) {
              option.delay += ls.delay;
              if (leaf.load_sigma > 0.0 && leaf.load > 0.0) {
                const double step = 0.05 * leaf.load;
                LeafStage bumped = leaf;
                bumped.load = leaf.load + step;
                const ClockDelayModel::StageResult lb
                    = leafStage(bumped, option.plan.out_slew);
                if (lb.valid) {
                  const double s
                      = std::abs(lb.delay - ls.delay) / step * leaf.load_sigma;
                  option.skew = std::hypot(option.skew, s);
                }
              }
            }
          }
        }
      } else {
        // This level drives fanouts[k+1] copies of each child option.
        const double fan = std::max(fanouts[k + 1], 1);
        std::vector<Option> combined;
        for (size_t c = 0; c < frontier[k + 1].size(); ++c) {
          const Option& child = frontier[k + 1][c];
          const double load = fan * child.in_cap;
          // Independent siblings: deviations add in quadrature.
          const double load_sigma = std::sqrt(fan) * child.in_cap_sigma;
          const double child_span = fan * child.span_dbu;
          std::vector<Option> here = expand(lengths_dbu[k],
                                            load,
                                            load_sigma,
                                            slews[k],
                                            child_span,
                                            /* tail */ false,
                                            /* leaf */ nullptr,
                                            /* limit_load */ 0.0,
                                            k == 0 ? root_cell : nullptr,
                                            root_fanout);
          for (Option& option : here) {
            option.delay = child.delay + option.plan.delay;
            option.area = child.area + option.plan.area * branches[k];
            option.skew = std::hypot(child.skew, option.skew);
            option.child = static_cast<int>(c);
            combined.push_back(option);
          }
        }
        frontier[k] = std::move(combined);
      }

      prune(frontier[k]);
      if (frontier[k].empty()) {
        return plans;  // infeasible; caller reports
      }
    }

    // Root objective: chain delay, root delay driving root_fanout copies of
    // in_cap, and weighted skew.  Without root_cell the fastest candidate
    // stands in for the root.
    const auto root_cost = [&](const Option& option) {
      double best = 0.0;
      if (root_cell != nullptr) {
        best
            = rootDrive(root_cell, root_fanout, option.in_cap, root_slew).delay;
      } else {
        for (sta::LibertyCell* master : buffers_) {
          const double delay
              = rootDrive(master, root_fanout, option.in_cap, root_slew).delay;
          if (best == 0.0 || delay < best) {
            best = delay;
          }
        }
      }
      return option.delay + best + kSkewWeight * option.skew;
    };

    double best_delay = root_cost(frontier[0].front());
    for (const Option& option : frontier[0]) {
      best_delay = std::min(best_delay, root_cost(option));
    }
    const double budget = best_delay * (1.0 + kDelayTolerance);
    const Option* chosen = nullptr;
    for (const Option& option : frontier[0]) {
      if (root_cost(option) > budget) {
        continue;
      }
      // Within the budget, the smallest area.
      if (chosen == nullptr || option.area < chosen->area
          || (option.area == chosen->area
              && root_cost(option) < root_cost(*chosen))) {
        chosen = &option;
      }
    }
    if (chosen == nullptr) {
      chosen = &frontier[0].front();
    }

    // Walk the back-pointers to recover the per-level choices.
    int index = static_cast<int>(chosen - frontier[0].data());
    for (int k = 0; k < levels; ++k) {
      plans[k] = frontier[k][index].plan;
      index = frontier[k][index].child;
      if (index < 0 && k + 1 < levels) {
        break;
      }
    }

    // Slews the chosen chain delivers, for the next sweep.
    double slew = root_slew;
    for (int k = 0; k < levels; ++k) {
      slews[k] = slew;
      slew = plans[k].out_slew;
    }
  }

  // Recompute each level's delay and out_slew top-down from the slew its
  // parent delivers; the choices are unchanged.
  double slew = root_slew;
  if (root_cell != nullptr && plans[0].feasible) {
    const ClockDelayModel::Result drive
        = rootDrive(root_cell, root_fanout, plans[0].in_cap, root_slew);
    slew = drive.out_slew;
  }
  for (int k = 0; k < levels; ++k) {
    if (!plans[k].feasible) {
      break;
    }
    const double load = (k + 1 < levels)
                            ? std::max(fanouts[k + 1], 1) * plans[k + 1].in_cap
                            : leaf_load;
    const Plan settled = evaluate(plans[k].master,
                                  plans[k].count,
                                  lengths_dbu[k],
                                  load,
                                  slew,
                                  /* tail */ k == levels - 1);
    if (settled.feasible) {
      plans[k].delay = settled.delay;
      plans[k].out_slew = settled.out_slew;
    }
    slew = plans[k].out_slew;
  }

  return plans;
}

}  // namespace cts

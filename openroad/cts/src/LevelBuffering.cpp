// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2026, The OpenROAD Authors

#include "LevelBuffering.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>

#include "utl/Logger.h"

namespace cts {

// Cap on buffers per segment.  A segment needing more than this is better
// handled by splitting the level, and the bound keeps select() from walking a
// long way past the optimum on a degenerate cost curve.
static constexpr int kMaxBuffersPerSegment = 32;

// How much delay we are willing to give up to save area.  Delay in a clock
// tree is insertion delay, not a timing path, so a little is cheap; the clock
// network's share of dynamic power is not.
//
// Applied to the whole-chain cost, which dilutes it: 5% of a six-level tree's
// total exceeds the entire delay range of any single level, so area wins every
// per-level choice.  Seen directly on jpeg_sky130hd, where clkbuf_16 beat
// clkbuf_8 at the deepest level on *both* delay (1.6162e-10 against 1.8765e-10)
// and skew (1.6337e-11 against 3.1391e-11), lost on area alone, and the
// 4.1e-11 combined penalty sat inside the ~3e-11 of slack 5% buys on a 6e-10
// chain.
//
// Swept over 0.05, 0.02 and 0.005 across sixteen designs.  0.02 wins on every
// aggregate -- median 0.843 -> 0.791, mean 0.881 -> 0.827, 10 better/5 worse ->
// 12/3, worst case 1.430 -> 1.320 -- for almost no extra buffers.  0.005 gains
// nothing further and loses one design.
static constexpr double kDelayTolerance = 0.02;

// Ceiling on Pareto frontier size per level.  With a normal buffer library the
// frontier settles well below this; the bound only guards against a
// pathological library making the DP blow up.
static constexpr size_t kMaxFrontier = 64;

// Weight on the skew term in the root objective.  Both it and the delay it
// trades against are seconds of arrival, so 1.0 is the natural exchange rate
// and needs no calibration.  Swept on ariane136 over 0, 1, 3, 10 and 30: the
// term earns its place (dropping it costs 0.21 against 0.15) but saturates
// immediately, every weight from 1 up landing within 0.15-0.16.  Nothing to
// tune, so there is no option for it.
static constexpr double kSkewWeight = 1.0;

LevelBuffering::LevelBuffering(const ClockDelayModel* model,
                               std::vector<sta::LibertyCell*> buffers)
    : model_(model), buffers_(std::move(buffers))
{
}

// One master, one buffer count.  The segment is modeled as `count` equal
// stages, each driving its share of wire plus the next stage's input pin;
// the last stage drives the real load.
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

  // count == 0: leave the segment as plain wire.  The LUT path does this
  // routinely on short, lightly loaded levels, and without it the model is
  // forced to add a stage -- and a gate delay -- to every level whether it
  // earns its place or not.
  //
  // Note the parent then sees the whole segment: wire capacitance *and*
  // everything downstream, not just a pin.  That is the honest number, and it
  // is what makes the parent's own selection respond to the choice.
  if (count == 0) {
    const ClockDelayModel::Result wire
        = model_->wireDelay(length_dbu, load_cap, in_slew);

    // No master here to take a limit from, so use the most restrictive among
    // the candidates: whichever buffer ends up driving this from the level
    // above will have to live with the slew arriving at its input.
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
    // Same bound the buffered path applies per stage, applied here too.
    // Without it a level could be planned as bare wire at any length, and
    // rsz's repair_clock_nets -- which checks nothing but wire length, taking
    // the minimum over buffers, exactly this quantity -- would split it
    // afterwards with a cell the selector never chose and a stage its delay
    // and skew accounting never saw.  Measured on a 12nm design where two
    // H-tree subnets were being repaired that way.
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

  // Tail placement: buffers sit at 1/count .. 1, so the last one lands on the
  // branching point and drives the sink cluster directly with no segment wire
  // between.  The parent then drives the first stage's wire, which is why
  // in_cap carries it below.  Head placement is the opposite -- see the note on
  // Plan::offsets.
  if (tail) {
    const ClockDelayModel::Result lead
        = model_->wireDelay(stage_len, buf_in_cap, in_slew);
    delay = lead.delay;
    slew = lead.out_slew;

    for (int stage = 0; stage < count; ++stage) {
      const bool last = (stage == count - 1);
      if (last) {
        // On the branching point, driving the cluster.  There are two wires at
        // the deepest level, not one: the trunk segment that brought the clock
        // to this branching point, charged as the lead wire above, and the leaf
        // distribution that fans out from it to the clusters.  Charging only
        // the first makes drive strength look free here and the area objective
        // takes the smallest cell that fits -- clkbuf_8 instead of clkbuf_16 on
        // jpeg_sky130hs, which doubled its arrival spread.  The leaf region is
        // outside this model, so take the sub-region's own segment length as
        // the scale of that distribution; it is the right order and it is the
        // only length the planner has.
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
    // Everything downstream of this buffer up to the next one.
    const bool last = (stage == count - 1);
    const double downstream_pin = last ? load_cap : buf_in_cap;
    const double wire_cap = model_->capPerDBU() * stage_len;
    const double stage_load = wire_cap + downstream_pin;

    if (load_limit > 0.0 && stage_load > load_limit) {
      return plan;  // infeasible: over the cell's max capacitance
    }

    // Prefer the session's configured ArcDelayCalc on a real parasitic
    // network.  It agrees with the timer that will judge this tree to within
    // ~0%, where the closed form is off by 16% on sky130 and 57% on ASAP7's
    // resistive wires.  It costs ~4us against ~170ns, which the DP can afford.
    //
    // stageDelay's probe load is an instance of the same master, so its input
    // pin is already in the parasitic; only the excess counts as extra.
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
  // A buffer sits at the head of the segment, so the parent sees its pin cap.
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
  // Minimizing delay alone always picks the largest cell that fits: drive
  // strength buys delay monotonically, and nothing pushes back.  A clock tree
  // is a large share of dynamic power, so that is the wrong answer.
  //
  // Instead: find the best achievable delay, then take the cheapest plan that
  // stays within kDelayTolerance of it.  This avoids inventing a weighting
  // constant between seconds and area -- there is no principled exchange rate
  // -- while still refusing to spend area for delay it cannot use.  Slew and
  // capacitance limits are hard constraints either way, checked in evaluate().
  std::vector<Plan> feasible;

  // The do-nothing option, competing on equal terms.  Zero area, so it wins
  // any tie and any near-tie inside the delay budget -- which is the intent:
  // a buffer that does not pay for its own gate delay should not be there.
  const Plan unbuffered = evaluate(nullptr, 0, length_dbu, load_cap, in_slew);
  if (unbuffered.feasible) {
    feasible.push_back(unbuffered);
  }

  for (sta::LibertyCell* master : buffers_) {
    if (master == nullptr) {
      continue;
    }
    // At least enough buffers that no stage exceeds the master's reach.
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
        // Short counts can fail the slew or cap limit while longer ones pass,
        // so keep going rather than giving up on this master.
        continue;
      }
      // Delay is convex in count for a fixed master: once adding a buffer
      // stops helping, more only costs area.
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

// Every (master, count) that is feasible for this segment and load, plus the
// unbuffered option.  These become frontier entries once the child's
// cumulative cost is folded in.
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

  // Edge entering this level for one candidate.  Driven by the root, it is
  // the root's output on the load that candidate presents; in_cap does not
  // depend on slew, so one evaluation at the input edge gives that load.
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

  // Longest wire the most restrictive candidate can drive.  rsz's
  // findMaxWireLength() takes the same minimum over buffers, and
  // repair_clock_nets splits anything past it.
  double tightest_len = 0.0;
  for (sta::LibertyCell* candidate : buffers_) {
    const double len = model_->maxWireLength(candidate);
    if (len > 0.0 && (tightest_len == 0.0 || len < tightest_len)) {
      tightest_len = len;
    }
  }

  // How much this stage's own delay moves when the load below it deviates from
  // nominal, taken as a finite difference rather than an analytic resistance.
  // Doing it numerically keeps one formula for both cases: unbuffered, the
  // segment's whole wire resistance sits between the parent and the varying
  // capacitance and the slope comes out as that resistance -- measured on
  // ariane136 as 216 ohms over a 560k dbu level, turning 1.07e-13 F of load
  // spread into 2.31e-11 s of arrival spread.  Buffered, the slope is the
  // driver's output resistance instead, which is far smaller and gets smaller
  // still with drive strength.
  //
  // Both cases must be charged.  A buffer stops dispersion from reaching its
  // *parent*, but it still drives the varying load itself, so its own stage
  // delay varies.  Charging only the unbuffered case leaves the deepest level
  // free: it buffers, zeroes sigma, and the leaf dispersion -- the largest in
  // the tree -- is never priced anywhere.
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

    // Second path: the edge this stage delivers.  A load deviation does not
    // only lengthen this stage, it slows the transition handed downstream, and
    // every stage below inherits that.  Charging only the first path prices the
    // axis buffers barely differ on and ignores the one they differ on most:
    // across sky130hs's clkbuf family d(slew)/dC spans 14x (6.6769e+03 for
    // clkbuf_1 against 4.8078e+02 for clkbuf_16) where d(delay)/dC hardly
    // moves.  That is why the selector was content to take clkbuf_8 over
    // clkbuf_16 at the leaf on jpeg_sky130hs, which costs 2.2x the spread
    // through this path alone.
    //
    // Note this is slew *dispersion*, not slew.  A uniform edge, however slow,
    // gives every branch the same delay and no spread at all -- which is why
    // charging out_slew directly was wrong.
    //
    // The gain is measured at the slew actually delivered, using this stage's
    // own master as a stand-in for the cell below it; d(delay)/d(slew) is a
    // family-level property and the DP does not know the child's choice here.
    // How much the stage BELOW this one lengthens per unit of input slew.
    // When that stage is the leaf -- the sink buffer driving its cluster --
    // use it directly.  That is the correct operating point, and it is the
    // whole reason for modelling the leaf stage: everywhere else this has to
    // fall back on the driving master as a stand-in, because the DP does not
    // know the child's choice at this point.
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

    // The two paths share one cause -- the same load deviation -- and push the
    // same way, so they add rather than combining in quadrature.  Levels are
    // independent of each other and still combine in quadrature in solve().
    const double s = (d_delay_dcap + d_slew_dcap * d_delay_dslew) * load_sigma;
    debugPrint(model_->logger(),
               utl::CTS,
               "sens",
               1,
               "sens len {:.0f} load {:.3e} sigma {:.3e} count {} "
               "dD/dC {:.3e} dS/dC {:.3e} dD/dS {:.3f} skew {:.4e}",
               length_dbu,
               load_cap,
               load_sigma,
               count,
               d_delay_dcap,
               d_slew_dcap,
               d_delay_dslew,
               s);
    return s;
  };

  const double unbuffered_slew = entry_slew(nullptr, 0);
  Plan unbuffered = evaluate(nullptr, 0, length_dbu, load_cap, unbuffered_slew);
  // The parent's net reaches across this segment and everything unbuffered
  // below it.  Past the bound, rsz would buffer it after the fact.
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
    // Unbuffered, the parent sees the subtree itself, so the dispersion passes
    // through undamped as well as costing delay here.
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
      // Delay is convex in count for a fixed master; past the minimum, extra
      // buffers only add area and cannot enter the frontier.
      if (best_delay > 0.0 && plan.delay > best_delay) {
        break;
      }
      // The last buffer of this segment drives its own stage plus whatever
      // unbuffered levels hang below, so bound that, not just the stage.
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
      // Buffered: head placement ends the parent's net here.
      option.span_dbu = 0.0;
      // in_cap_sigma stays 0: the head buffer presents a fixed pin cap, so
      // none of the spread below reaches the parent.  That isolation is the
      // value a buffer adds beyond drive strength, and it is what the old
      // delay+area objective never priced.  The stage still pays for the
      // dispersion it drives itself.
      option.skew = sensitivity(plan, master, count, slew);
      options.push_back(option);
    }
  }

  return options;
}

// An option survives unless some other option is at least as good on load,
// delay and area at once.  Load matters as much as delay here: a heavier
// in_cap is a bill the parent has to pay.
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
      // Skew is a fourth axis, not a tiebreak.  An option that is worse on
      // delay and area can still be the one the root wants, if it is the only
      // one that keeps the leaf load dispersion from reaching the top;
      // dominating on the other three alone would prune it away first.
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

  // Bound the frontier so a pathological library cannot make this quadratic
  // blowup unbounded.  Keeping the lowest-delay entries preserves the end
  // that the root objective actually selects from.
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
    sta::LibertyCell* root_cell,
    RootStage* root) const
{
  const int levels = static_cast<int>(lengths_dbu.size());
  std::vector<Plan> plans(levels);
  if (levels == 0) {
    return plans;
  }
  // The root drives fanouts[0] level-1 segments.
  const double root_fanout = std::max(fanouts[0], 1);

  // Instances of each level's segment in the whole tree, so area is counted
  // per tree rather than per path.  fanouts[k] is level-k segments per
  // level-(k-1) segment.
  std::vector<double> branches(levels, 1.0);
  for (int k = 0; k < levels; ++k) {
    const double fan = std::max(fanouts[k], 1);
    branches[k] = (k == 0) ? fan : branches[k - 1] * fan;
  }

  std::vector<double> slews(levels, root_slew);

  // Two sweeps: the DP needs an input slew per level, but slew propagates
  // top-down while the DP runs bottom-up.  Solve, read the slews the chosen
  // chain actually delivers, solve again against those.
  for (int sweep = 0; sweep < 2; ++sweep) {
    std::vector<std::vector<Option>> frontier(levels);

    for (int k = levels - 1; k >= 0; --k) {
      if (k == levels - 1) {
        // The deepest level always ends up buffered, and the buffer always ends
        // up on the branching point, so plan it that way instead of discovering
        // it afterwards.
        //
        // Every leaf branch point has to drive its own sink subnet, and
        // createClockSubNets guarantees that with forceBufferInSegment(), which
        // drops a buffer at the far end of any deepest-level segment that came
        // out empty -- built from the root buffer master.  Leaving count == 0
        // here therefore does not avoid a buffer.  It hands the choice of
        // master to that fallback and keeps the stage out of the delay and load
        // recurrences, so the DP optimizes a chain one stage shorter than the
        // one that gets built.
        //
        // Placement is not incidental.  Planning the buffer but leaving it at
        // the head of the segment measured *worse* than the fallback --
        // gcd_sky130hs 0.760 -> 1.216 with an identical master and buffer count
        // -- because a buffer on the branching point drives the sink cluster
        // over a short wire, where one at the head drives the whole segment and
        // hands every sink its length variation.  Restoring far-end placement
        // returned it to 0.760.  Hence tail = true.
        //
        // This is long-standing CTS behaviour rather than something the model
        // introduced: on ariane136 the LUT path takes the same fallback for 256
        // of its 383 trunk buffers.  Only the model path changes -- solve() is
        // not reached in LUT mode -- and forceBufferInSegment remains the
        // backstop, now a no-op because the segment already has its buffer.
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
        // Unless nothing buffered is feasible, in which case an unbuffered
        // level beats reporting the whole chain infeasible.
        if (!buffered.empty()) {
          frontier[k].swap(buffered);
        }
        for (Option& option : frontier[k]) {
          option.delay = option.plan.delay;
          option.area = option.plan.area * branches[k];
          // Charge the leaf stage.  Its master and count are fixed, but its
          // delay depends on the edge this level delivers, so it differs
          // between options and belongs in the comparison -- an option that
          // hands the leaf a slower edge pays for it here.  Its own load
          // varies across clusters, which is arrival spread the trunk cannot
          // remove and the chain has to carry.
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
        // Each child option presents a load; this level drives fanouts[k+1]
        // of them.
        const double fan = std::max(fanouts[k + 1], 1);
        std::vector<Option> combined;
        for (size_t c = 0; c < frontier[k + 1].size(); ++c) {
          const Option& child = frontier[k + 1][c];
          const double load = fan * child.in_cap;
          // Sibling subtrees vary independently, so their capacitances add in
          // quadrature: fan of them contribute sqrt(fan) * sigma, not
          // fan * sigma.
          const double load_sigma = std::sqrt(fan) * child.in_cap_sigma;
          // The parent's net fans out to `fan` copies of whatever wire the
          // child leaves unbuffered.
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
            // Levels contribute independent spread, so combine in quadrature
            // rather than summing.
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

    // Root objective, applied once to whole-path totals rather than per level.
    //
    // Crucially this charges for driving frontier[0]'s in_cap.  Without that
    // term nothing ever pays for the load left at the top of the chain: an
    // all-unbuffered chain accumulates enormous capacitance, presents it to
    // the root, and scores a *lower* total than a buffered one because no
    // level and no root cost was ever attributed to it.  That is the same
    // blind spot the greedy rule had, just relocated to the root -- which is
    // why the DP alone did not change the answer.
    //
    // The root drives root_fanout copies of frontier[0]'s in_cap.  With the
    // root master known it is charged directly; otherwise the fastest master
    // on that load stands in, a lower bound on what the real root pays.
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
      // Within the delay budget, the cheapest chain.
      //
      // The budget is over root_cost, which now includes the chain's skew, so
      // an option that concentrates delay into long unbuffered stages is
      // charged for the spread that concentration admits.
      //
      // This corrects an earlier reading.  The argument for having no such
      // term was that the H-tree plans branch points on a regular bisection
      // grid, so every branch at a level has an identical planned *length* and
      // the spread visible here is zero.  The length half of that holds.  But
      // arrival spread on ariane136 tracks load, not length: r(load) = +0.89
      // to +0.97 across levels while r(len) is inconsistent in sign (+0.80,
      // -0.53, +0.57).  Load spread comes from leaf clusters of unequal size
      // -- 1752 sinks on one branch against 63 on another -- which is known at
      // plan time and has nothing to do with legalization or routing.  So the
      // planner can see it, and pricing it is its job.
      if (chosen == nullptr || option.area < chosen->area
          || (option.area == chosen->area
              && root_cost(option) < root_cost(*chosen))) {
        chosen = &option;
      }
    }
    if (chosen == nullptr) {
      chosen = &frontier[0].front();
    }
    debugPrint(model_->logger(),
               utl::CTS,
               "shadow",
               1,
               "sweep {}: chain delay {:.4e} skew {:.4e} area {:.1f} of {} "
               "frontier options, budget {:.4e}",
               sweep,
               chosen->delay,
               chosen->skew,
               chosen->area,
               frontier[0].size(),
               budget);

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

  // Reconcile the chain before handing it back.
  //
  // The loop above is a Jacobi iteration: every level is evaluated against
  // slews carried from the *previous* sweep, because the DP runs bottom-up
  // while slew propagates top-down, so level k-1 has not been chosen yet when
  // level k is evaluated.  The correct slew front therefore advances only one
  // level per sweep, and with two sweeps a six-level tree still has its bottom
  // four carrying values derived from the root seed.  The plans come out
  // internally inconsistent -- on jpeg_sky130hd, level 4 reported an out_slew
  // of 7.4217e-13 sitting directly beneath a level delivering 2.7315e-10, an
  // unbuffered segment apparently sharpening an edge 400x.
  //
  // Masters and counts are settled now, and in_cap does not depend on slew, so
  // the load chain is already right.  One top-down pass re-evaluates each level
  // against the slew its parent actually delivers, which costs one evaluate()
  // per level and makes the reported delay and out_slew self-consistent.
  //
  // This deliberately does not change any decision: the DP ranked its options
  // against the stale slews and that ranking stands.  Fixing the ranking means
  // iterating the DP itself to convergence, which was measured and is not yet
  // worth taking -- see LoadDrivenBufferingPlan.md.  What it does fix is the
  // plan being lied about, which is the primary diagnostic for all of this.
  double slew = root_slew;
  if (root_cell != nullptr && plans[0].feasible) {
    const ClockDelayModel::Result drive
        = rootDrive(root_cell, root_fanout, plans[0].in_cap, root_slew);
    slew = drive.out_slew;
    if (root != nullptr) {
      root->cell = root_cell;
      root->load = root_fanout * plans[0].in_cap;
      root->delay = drive.delay;
      root->out_slew = drive.out_slew;
    }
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

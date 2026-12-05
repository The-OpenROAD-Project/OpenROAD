// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The search: the slides, and the arrivals and tails they change.

#include "RetimeSearch.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <limits>
#include <optional>
#include <queue>
#include <utility>
#include <vector>

#include "RetimeGraph.h"
#include "odb/db.h"
#include "utl/Logger.h"
#include "utl/algorithms.h"

namespace ret {

RetimeSearch::RetimeSearch(const RetimeGraph* graph,
                           sta::dbSta* sta,
                           utl::Logger* logger,
                           odb::dbMTerm* flop_d_mterm,
                           CellsOf cells_of)
    : graph_(graph),
      sta_(sta),
      logger_(logger),
      flop_d_mterm_(flop_d_mterm),
      cells_of_(std::move(cells_of)),
      base_cells_(cells_of_(flop_d_mterm->getMaster()))
{
}

void RetimeSearch::Scratch::init(const int n)
{
  queue.assign(n, 0);
  marked.clear();
  marked.reserve(n);
  is_marked.assign(n, 0);
  pending.assign(n, 0);
  saved_arrivals.reserve(n);
}

void RetimeSearch::run(const int max_moves, const double margin_fraction)
{
  runSearch(max_moves, margin_fraction, /*full_read=*/false);
  if (logger_->debugCheck(utl::RET, "model_check", 1)) {
    RetimeSearch reference(graph_, sta_, logger_, flop_d_mterm_, cells_of_);
    reference.runSearch(max_moves, margin_fraction, /*full_read=*/true);
    if (!sameModel(reference) || slides_ != reference.slides_
        || gains_ != reference.gains_ || r_ != reference.r_
        || tails_ != reference.tails_ || out_tails_ != reference.out_tails_) {
      logger_->error(
          utl::RET,
          54,
          "The incremental retiming search differs from a full read.");
    }
  }
}

void RetimeSearch::runSearch(const int max_moves,
                             const double margin_fraction,
                             const bool full_read)
{
  const int n = graph_->size();
  r_.assign(n, 0);
  slides_.clear();
  gains_.clear();
  arrivals_.assign(n, 0.0);
  scratch_.init(n);

  buildModel(full_read);
  if (!full_read) {
    const auto& adj = graph_->adj();
    registered_outputs_.resize(n);
    for (int v = 0; v < n; ++v) {
      registered_outputs_[v] = static_cast<int>(std::ranges::count_if(
          adj[v], [](const Edge& e) { return e.weight > 0; }));
    }
  }
  computeArrivals();
  search(max_moves, margin_fraction);
  rankSlides();
}

void RetimeSearch::FailingGates::init(const int n)
{
  order.clear();
  slacks.assign(n, 0.0);
}

void RetimeSearch::FailingGates::set(const int gate, const double slack)
{
  const double negative = std::min(slack, 0.0);
  if (negative == slacks[gate]) {
    return;
  }
  if (slacks[gate] < 0.0) {
    order.erase(FailingGate{.slack = slacks[gate], .gate = gate});
  }
  if (negative < 0.0) {
    order.insert(FailingGate{.slack = negative, .gate = gate});
  }
  slacks[gate] = negative;
}

void RetimeSearch::updateFailing()
{
  for (const int v : scratch_.marked) {
    negative_.set(v, negativeSlackAt(v));
    failing_.set(v, forwardMovable(v) ? slackThrough(v) : 0.0);
  }
}

void RetimeSearch::search(const int max_moves, const double margin_fraction)
{
  const int cap = max_moves <= 0 ? std::numeric_limits<int>::max() : max_moves;
  const double margin = margin_fraction * graph_->clockPeriod();
  const int n = graph_->size();
  failing_.init(n);
  negative_.init(n);
  slide_effects_.assign(full_read_ ? 0 : n, std::nullopt);
  computeTails();
  updateFailing();  // computeTails marked every gate
  while (getMoves() < cap) {
    const std::optional<Slide> slide = pickSlide(margin);
    if (!slide) {
      break;
    }
    const int v = slide->gate;
    applySlide(v);
    updateFailing();
    invalidateSlideEffects(v);
    slides_.push_back(v);
    gains_.push_back(slide->gain);
    debugPrint(logger_,
               utl::RET,
               "search",
               1,
               "slide {} across {}",
               getMoves(),
               graph_->nodes()[v]->getName());
    updateTails(v);
    updateFailing();
  }
}

std::optional<RetimeSearch::Slide> RetimeSearch::pickSlide(const double margin)
{
  const double worst
      = negative_.order.empty() ? 0.0 : negative_.order.begin()->slack;
  for (const auto& [before, v] : failing_.order) {
    SlideEffect effect;
    if (full_read_) {
      effect = slideEffect(v);
    } else {
      auto& cached = slide_effects_[v];
      if (!cached) {
        cached = slideEffect(v);
      }
      effect = *cached;
    }
    const double after = std::min(effect.into, effect.out);
    const bool harms = effect.total_change < -margin || after < worst - margin;
    const bool helps = after - before > margin || effect.total_change > margin;
    if (helps && !harms) {
      return Slide{.gate = v, .gain = effect.total_change};
    }
  }
  return std::nullopt;
}

void RetimeSearch::invalidateSlideEffects(const int v)
{
  if (full_read_) {
    return;
  }
  Scratch& s = scratch_;
  size_t changed = 0;
  for (size_t i = 0; i < s.marked.size(); ++i) {
    const int t = s.marked[i];
    if (arrivals_[t] != s.saved_arrivals[i]) {
      s.marked[changed++] = t;
      s.is_marked[t] = 1;
    }
  }
  s.marked.resize(changed);
  // A cone can also read an arrival from an unmarked side input.
  for (size_t i = 0; i < changed; ++i) {
    const int t = s.marked[i];
    for (const Edge& e : graph_->adj()[t]) {
      if (isCombinational(t, e)) {
        mark(e.target);
      }
    }
  }
  markSlideNeighbors(v);
  markUpstream();
  // A slide's cone starts at the gate and both ends of its incident
  // edges. A slide changes only edges whose two ends are already seeds.
  for (const int t : s.marked) {
    slide_effects_[t].reset();
    for (const FaninEdge& fe : fanin_[t]) {
      slide_effects_[fe.source].reset();
    }
    for (const Edge& e : graph_->adj()[t]) {
      slide_effects_[e.target].reset();
    }
    s.is_marked[t] = 0;
  }
}

std::vector<std::vector<int>> RetimeSearch::slideNeeds() const
{
  const int count = getMoves();
  std::vector<std::vector<int>> needs(count);
  // Per gate, the slides across it so far.
  std::vector<std::vector<int>> across(graph_->size());
  for (int i = 0; i < count; ++i) {
    const int v = slides_[i];
    const int nth = static_cast<int>(across[v].size()) + 1;
    if (nth > 1) {
      needs[i].push_back(across[v].back());
    }
    for (const FaninEdge& fe : fanin_[v]) {
      // The edge held fe.weight registers; slides across fe.source brought the
      // rest.
      const int from_source = nth - fe.weight;
      if (from_source > 0) {
        needs[i].push_back(across[fe.source][from_source - 1]);
      }
    }
    across[v].push_back(i);
  }
  return needs;
}

std::vector<int> RetimeSearch::pathOf(
    const int end,
    const std::vector<std::vector<int>>& needs)
{
  std::vector<int> path = {end};
  for (size_t next = 0; next < path.size(); ++next) {
    for (const int needed : needs[path[next]]) {
      if (std::ranges::find(path, needed) == path.end()) {
        path.push_back(needed);
      }
    }
  }
  std::ranges::sort(path);
  return path;
}

void RetimeSearch::rankSlides()
{
  const int count = getMoves();
  const std::vector<std::vector<int>> needs = slideNeeds();
  std::vector<bool> needed(count, false);
  for (const std::vector<int>& of_slide : needs) {
    for (const int i : of_slide) {
      needed[i] = true;
    }
  }
  std::vector<std::vector<int>> paths;
  for (int i = 0; i < count; ++i) {
    if (!needed[i]) {
      paths.push_back(pathOf(i, needs));
    }
  }
  std::vector<int> ranked;
  for (const int i : rankPaths(paths, gains_)) {
    ranked.push_back(slides_[i]);
  }
  slides_ = std::move(ranked);
}

std::vector<int> rankPaths(const std::vector<std::vector<int>>& paths,
                           const std::vector<double>& gains)
{
  const int path_count = static_cast<int>(paths.size());
  std::vector<std::vector<int>> paths_of(gains.size());
  for (int p = 0; p < path_count; ++p) {
    for (const int i : paths[p]) {
      paths_of[i].push_back(p);
    }
  }

  // An entry is stale once a slide of its path got listed: the path is
  // entered again with what is left of its gain.
  struct Entry
  {
    double gain;
    int path;
    int version;
  };
  const auto later = [](const Entry& a, const Entry& b) {
    return a.gain < b.gain || (a.gain == b.gain && a.path > b.path);
  };
  std::priority_queue<Entry, std::vector<Entry>, decltype(later)> queue(later);
  std::vector<int> version(path_count, 0);
  std::vector<bool> listed(gains.size(), false);
  const auto enqueue = [&](const int p) {
    double gain = 0.0;
    bool open = false;
    for (const int i : paths[p]) {
      if (!listed[i]) {
        gain += gains[i];
        open = true;
      }
    }
    if (open) {
      queue.push({.gain = gain, .path = p, .version = version[p]});
    }
  };
  for (int p = 0; p < path_count; ++p) {
    enqueue(p);
  }

  std::vector<int> ranked;
  while (!queue.empty()) {
    const Entry best = queue.top();
    queue.pop();
    if (best.version != version[best.path]) {
      continue;
    }
    std::vector<int> changed;
    for (const int i : paths[best.path]) {
      if (!listed[i]) {
        listed[i] = true;
        ranked.push_back(i);
        changed.insert(changed.end(), paths_of[i].begin(), paths_of[i].end());
      }
    }
    utl::sort_and_unique(changed);
    for (const int p : changed) {
      ++version[p];
      enqueue(p);
    }
  }
  return ranked;
}

RetimeSearch::SlideEffect RetimeSearch::slideEffect(const int v)
{
  SlideEffect effect;
  applySlide(v);
  effect.into = slackOf(arrivals_[v], endShift(v));
  const std::vector<int>& changed = scratch_.marked;
  for (const int t : changed) {
    effect.total_change += negativeSlackAt(t);
  }
  undoSlide(v);
  for (const int t : changed) {
    effect.total_change -= negativeSlackAt(t);
  }
  effect.out = slackOf(new_launch_[v], out_tails_[v]);
  return effect;
}

double RetimeSearch::negativeSlackAt(const int t) const
{
  if (!hasEndpoint(t)) {
    return 0.0;
  }
  return std::min(slackOf(arrivals_[t], endShift(t)), 0.0);
}

double RetimeSearch::slackThrough(const int v) const
{
  return slackOf(arrivals_[v], tails_[v]);
}

double RetimeSearch::slackOf(const double arrival, const double tail) const
{
  if (arrival <= kUnreached / 2 || tail == kNegInf) {
    return std::numeric_limits<double>::infinity();
  }
  return requiredTime() - (arrival + tail);
}

double RetimeSearch::requiredTime() const
{
  return launch_offset_ + graph_->clockPeriod();
}

double RetimeSearch::endShift(const int v) const
{
  const bool fixed = fixed_end_shift_[v] > kNegInf;
  double shift = fixed ? fixed_end_shift_[v] : 0.0;
  if (outputRegistered(v)) {
    // Untouched: the registers on the output are the ones STA timed, and
    // no endpoint when STA does not constrain them.
    const double registered = r_[v] == 0 ? orig_end_shift_[v] : new_setup_[v];
    shift = fixed ? std::max(shift, registered) : registered;
  }
  return shift;
}

bool RetimeSearch::forwardMovable(const int v) const
{
  return !graph_->pinned()[v] && !fanin_[v].empty()
         && !outputRegisteredInGraph(v)
         && std::ranges::all_of(fanin_[v], [&](const FaninEdge& fe) {
              return registersOn(v, fe) >= 1;
            });
}

bool RetimeSearch::outputRegistered(const int v) const
{
  if (!full_read_) {
    return registered_outputs_[v] > 0;
  }
  return std::ranges::any_of(
      graph_->adj()[v], [&](const Edge& e) { return registersOn(v, e) >= 1; });
}

bool RetimeSearch::outputRegisteredInGraph(const int v) const
{
  return std::ranges::any_of(graph_->adj()[v],
                             [](const Edge& e) { return e.weight > 0; });
}

bool RetimeSearch::hasEndpoint(const int v) const
{
  return outputRegistered(v) || fixed_end_shift_[v] > kNegInf;
}

bool RetimeSearch::isCombinational(const int u, const Edge& e) const
{
  return registersOn(u, e) == 0;
}

bool RetimeSearch::isCombinational(const int t, const FaninEdge& fe) const
{
  return registersOn(t, fe) == 0;
}

void RetimeSearch::changeRetiming(const int v, const int delta)
{
  if (!full_read_) {
    // Only weights crossing between 0 and 1 change the count. Both
    // ends of a self-loop move together, so its weight stays fixed.
    const int outgoing_boundary = delta < 0 ? 0 : 1;
    const int incoming_boundary = delta < 0 ? 1 : 0;
    for (const Edge& e : graph_->adj()[v]) {
      if (e.target != v && registersOn(v, e) == outgoing_boundary) {
        registered_outputs_[v] -= delta;
      }
    }
    for (const FaninEdge& fe : fanin_[v]) {
      if (fe.source != v && registersOn(v, fe) == incoming_boundary) {
        registered_outputs_[fe.source] += delta;
      }
    }
  }
  r_[v] += delta;
}

void RetimeSearch::applySlide(const int v)
{
  changeRetiming(v, -1);
  scratch_.marked.clear();
  markSlideNeighbors(v);
  markDownstream();
  propagateArrivals();
}

void RetimeSearch::undoSlide(const int v)
{
  changeRetiming(v, 1);
  const Scratch& s = scratch_;
  for (size_t i = 0; i < s.marked.size(); ++i) {
    arrivals_[s.marked[i]] = s.saved_arrivals[i];
  }
}

void RetimeSearch::computeArrivals()
{
  markAll();
  propagateArrivals();
}

void RetimeSearch::propagateArrivals()
{
  Scratch& s = scratch_;
  s.saved_arrivals.clear();
  for (const int t : s.marked) {
    s.saved_arrivals.push_back(arrivals_[t]);
  }
  visitMarked(/*forward=*/true, [this](const int t) { setArrival(t); });
  for (const int t : s.marked) {
    if (s.is_marked[t]) {  // on a combinational loop
      arrivals_[t] = 0.0;
      s.is_marked[t] = 0;
    }
  }
}

void RetimeSearch::setArrival(const int t)
{
  const bool registered = outputRegistered(t);
  double a = kUnreached;
  for (const FaninEdge& fe : fanin_[t]) {
    const double arc = registered ? fe.arc_reg : fe.arc_comb;
    if (!isCombinational(t, fe)) {
      a = std::max(a, launchArrival(t, fe) + arc);
      continue;
    }
    const double extra = fe.cross_extra;
    a = std::max(
        a, arrivals_[fe.source] + fe.driver_shift + fe.wire + arc + extra);
  }
  arrivals_[t] = std::max(a, pinned_floor_[t]);
}

double RetimeSearch::launchArrival(const int t, const FaninEdge& fe) const
{
  // Untouched ends: the registers on the edge are the ones STA timed.
  if (r_[fe.source] == 0 && r_[t] == 0) {
    return fe.launch;
  }
  return new_launch_[fe.source] + fe.wire;
}

void RetimeSearch::computeTails()
{
  const int n = graph_->size();
  tails_.assign(n, kNegInf);
  out_tails_.assign(n, kNegInf);
  unresolved_tails_.clear();
  markAll();
  propagateTails(/*record_unresolved=*/true);
}

void RetimeSearch::updateTails(const int v)
{
  if (!unresolved_tails_.empty()) {
    if (full_read_) {
      computeTails();
      return;
    }
    // A forward slide has registered inputs before it and registered outputs
    // after it. Only the moved gate can lose a path to a combinational loop.
    unresolved_tails_[v] = 0;
  }
  scratch_.marked.clear();
  markWithFanins(v);
  markUpstream(/*for_tails=*/true);
  propagateTails(/*record_unresolved=*/false);
}

void RetimeSearch::propagateTails(const bool record_unresolved)
{
  Scratch& s = scratch_;
  visitMarked(/*forward=*/false, [this](const int u) { setTail(u); });
  for (const int u : s.marked) {
    if (s.is_marked[u]) {
      setTail(u);
      if (record_unresolved) {
        if (unresolved_tails_.empty()) {
          unresolved_tails_.resize(graph_->size(), 0);
        }
        unresolved_tails_[u] = 1;
      }
    }
  }
  for (const int u : s.marked) {
    s.is_marked[u] = 0;
  }
}

bool RetimeSearch::tailUnresolved(const int v) const
{
  return !unresolved_tails_.empty() && unresolved_tails_[v];
}

void RetimeSearch::setTail(const int u)
{
  double tail = hasEndpoint(u) ? endShift(u) : kNegInf;
  double out_tail = kNegInf;
  for (const auto& [s, k] : fanout_[u]) {
    const FaninEdge& fe = fanin_[s][k];
    if (!isCombinational(s, fe) || scratch_.is_marked[s] || tailUnresolved(s)
        || tails_[s] == kNegInf) {
      continue;
    }
    const float arc = outputRegistered(s) ? fe.arc_reg : fe.arc_comb;
    const double extra = fe.cross_extra;
    const double through = fe.wire + arc + extra + tails_[s];
    tail = std::max(tail, fe.driver_shift + through);
    out_tail = std::max(out_tail, through);
  }
  tails_[u] = tail;
  if (!full_read_ && out_tails_[u] != out_tail) {
    slide_effects_[u].reset();
  }
  out_tails_[u] = out_tail;
}

void RetimeSearch::mark(const int t)
{
  Scratch& s = scratch_;
  if (!s.is_marked[t]) {
    s.is_marked[t] = 1;
    s.marked.push_back(t);
  }
}

void RetimeSearch::markAll()
{
  scratch_.marked.clear();
  const int n = graph_->size();
  for (int t = 0; t < n; ++t) {
    mark(t);
  }
}

void RetimeSearch::markWithFanins(const int v)
{
  mark(v);
  for (const FaninEdge& fe : fanin_[v]) {
    mark(fe.source);
  }
}

void RetimeSearch::markSlideNeighbors(const int v)
{
  markWithFanins(v);
  for (const Edge& e : graph_->adj()[v]) {
    mark(e.target);
  }
}

void RetimeSearch::markDownstream()
{
  // mark() appends to the list being read.
  size_t next = 0;
  while (next < scratch_.marked.size()) {
    const int u = scratch_.marked[next++];
    for (const Edge& e : graph_->adj()[u]) {
      if (isCombinational(u, e)) {
        mark(e.target);
      }
    }
  }
}

void RetimeSearch::markUpstream(const bool for_tails)
{
  size_t next = 0;
  while (next < scratch_.marked.size()) {
    const int t = scratch_.marked[next++];
    if (for_tails && tailUnresolved(t)) {
      continue;
    }
    for (const FaninEdge& fe : fanin_[t]) {
      if (isCombinational(t, fe)) {
        mark(fe.source);
      }
    }
  }
}

void RetimeSearch::visitMarked(const bool forward,
                               const std::function<void(int)>& visit)
{
  Scratch& s = scratch_;
  int tail = 0;
  for (const int t : s.marked) {
    s.pending[t] = markedDependencies(t, forward);
    if (s.pending[t] == 0) {
      s.queue[tail++] = t;
    }
  }
  const auto release = [&](const int t) {
    if (s.is_marked[t] && --s.pending[t] == 0) {
      s.queue[tail++] = t;
    }
  };
  int head = 0;
  while (head < tail) {
    const int t = s.queue[head++];
    visit(t);
    s.is_marked[t] = 0;
    if (forward) {
      for (const Edge& e : graph_->adj()[t]) {
        if (isCombinational(t, e)) {
          release(e.target);
        }
      }
    } else {
      for (const FaninEdge& fe : fanin_[t]) {
        if (isCombinational(t, fe)) {
          release(fe.source);
        }
      }
    }
  }
}

int RetimeSearch::markedDependencies(const int t, const bool forward) const
{
  const Scratch& s = scratch_;
  if (forward) {
    return static_cast<int>(
        std::ranges::count_if(fanin_[t], [&](const FaninEdge& fe) {
          return isCombinational(t, fe) && s.is_marked[fe.source];
        }));
  }
  return static_cast<int>(
      std::ranges::count_if(graph_->adj()[t], [&](const Edge& e) {
        return isCombinational(t, e) && s.is_marked[e.target];
      }));
}

}  // namespace ret

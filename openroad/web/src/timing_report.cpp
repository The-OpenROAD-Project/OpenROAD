// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "timing_report.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "boost/json/array.hpp"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "endpoint_slack.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/ExceptionPath.hh"
#include "sta/Graph.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PathExpanded.hh"
#include "sta/PathGroup.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/SearchClass.hh"
#include "sta/Sta.hh"
#include "sta/StringUtil.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "sta/VisitPathEnds.hh"

namespace web {

TimingReport::TimingReport(sta::dbSta* sta) : sta_(sta)
{
}

void TimingReport::expandPath(sta::Path* path,
                              float offset,
                              bool clock_expanded,
                              std::vector<TimingNode>& nodes,
                              int& logic_depth,
                              int& total_fanout) const
{
  if (!path) {
    return;
  }

  float arrival_prev = 0.0f;
  float arrival_cur = 0.0f;

  const float time_scale = sta_->units()->timeUnit()->scale();
  const float cap_scale = sta_->units()->capacitanceUnit()->scale();

  sta::PathExpanded expand(path, sta_);
  auto* graph = sta_->graph();
  auto* network = sta_->network();
  auto* db_network = sta_->getDbNetwork();
  auto* mode = sta_->cmdMode();
  auto* sdc = mode->sdc();

  // Track logic instances for depth computation
  std::set<sta::Instance*> logic_insts;

  for (size_t i = 0; i < expand.size(); i++) {
    const auto* ref = expand.path(i);
    sta::Vertex* vertex = ref->vertex(sta_);
    const auto pin = vertex->pin();
    const bool pin_is_clock = sta_->isClock(pin, mode);
    const bool is_driver = network->isDriver(pin);
    const bool is_rising = ref->transition(sta_) == sta::RiseFall::rise();

    // Compute fanout (wire edges from this vertex)
    int node_fanout = 0;
    sta::VertexOutEdgeIterator iter(vertex, graph);
    while (iter.hasNext()) {
      sta::Edge* edge = iter.next();
      if (edge->isWire()) {
        const sta::Pin* to_pin = edge->to(graph)->pin();
        if (network->isTopLevelPort(to_pin)) {
          sta::Port* port = network->port(to_pin);
          node_fanout += sdc->portExtFanout(port, sta::MinMax::max()) + 1;
        } else {
          node_fanout++;
        }
      }
    }

    // Load capacitance
    float cap = 0.0f;
    if (is_driver && (clock_expanded || (!network->isCheckClk(pin) && i))) {
      sta::GraphDelayCalc* gdc = sta_->graphDelayCalc();
      cap = gdc->loadCap(
          pin, ref->transition(sta_), ref->scene(sta_), ref->minMax(sta_));
    }

    // Pin name via dbNetwork
    odb::dbITerm* term;
    odb::dbBTerm* port;
    odb::dbModITerm* moditerm;
    db_network->staToDb(pin, term, port, moditerm);

    std::string pin_name;
    std::string inst_name = term ? term->getInst()->getName() : "";
    odb::dbBlock* block = nullptr;
    if (term) {
      pin_name = term->getName();
      block = term->getBlock();
    } else if (port) {
      pin_name = port->getName();
      block = port->getBlock();
    }

    // 3DBlox: the name above is local to the chiplet's block, so prefix the
    // chip-inst that placed it -- what resolvePin (tile_generator.cpp) strips
    // back off, and what dbNetwork composes for the unfolded model.
    if (block != nullptr) {
      if (odb::dbChipInst* chip_inst = db_network->chipInstOf(block)) {
        const std::string prefix
            = chip_inst->getName() + odb::kChipletPathDelimiter;
        pin_name.insert(0, prefix);
        if (term) {
          inst_name.insert(0, prefix);
        }
      }
    }

    // Arrival and slew
    float slew = 0.0f;
    if (!sta_->isIdealClock(pin, mode)) {
      arrival_cur = ref->arrival();
      slew = ref->slew(sta_);
    }
    const float pin_delay = arrival_cur - arrival_prev;

    // Track logic depth for data path nodes
    if (!pin_is_clock) {
      sta::Instance* inst = network->instance(pin);
      if (inst) {
        sta::LibertyCell* lib_cell = network->libertyCell(inst);
        if (lib_cell && !lib_cell->isBuffer() && !lib_cell->isInverter()) {
          logic_insts.insert(inst);
        }
      }
      total_fanout += node_fanout;
    }

    nodes.push_back(TimingNode{.pin_name = std::move(pin_name),
                               .inst_name = std::move(inst_name),
                               .fanout = node_fanout,
                               .is_rising = is_rising,
                               .is_clock = pin_is_clock,
                               .time = (arrival_cur + offset) / time_scale,
                               .delay = pin_delay / time_scale,
                               .slew = slew / time_scale,
                               .load = cap / cap_scale});

    arrival_prev = arrival_cur;
  }

  logic_depth = static_cast<int>(logic_insts.size());
}

std::vector<TimingPathSummary> TimingReport::getReport(
    const bool is_setup,
    const int max_paths,
    const float slack_min,
    const float slack_max,
    const bool include_unconstrained,
    const std::vector<std::string>& path_groups,
    const std::string& clock_name,
    const ClockMode clock_mode) const
{
  // findPathEnds needs at least one path per group.
  if (!sta_ || max_paths <= 0) {
    return {};
  }
  // A slack histogram bar's drill-down.
  if (slack_min > -sta::INF || slack_max < sta::INF || !path_groups.empty()
      || !clock_name.empty()) {
    return endpointReport(is_setup,
                          max_paths,
                          slack_min,
                          slack_max,
                          path_groups,
                          clock_name,
                          clock_mode);
  }

  sta_->ensureGraph();
  sta_->searchPreamble();

  const sta::SceneSeq scenes = sta_->scenes();
  sta::StringSeq group_names;
  const sta::PathEndSeq path_ends = sta_->search()->findPathEnds(
      /*from*/ nullptr,
      /*thrus*/ nullptr,
      /*to*/ nullptr,
      /*unconstrained*/ include_unconstrained,
      scenes,
      is_setup ? sta::MinMaxAll::max() : sta::MinMaxAll::min(),
      /*group_count*/ max_paths,
      /*endpoint_count*/ 1,
      /*unique_pins*/ true,
      /*unique_edges*/ true,
      /*slack_min*/ -sta::INF,
      /*slack_max*/ sta::INF,
      /*sort_by_slack*/ true,
      group_names,
      /*setup*/ is_setup,
      /*hold*/ !is_setup,
      /*recovery*/ false,
      /*removal*/ false,
      /*clk_gating_setup*/ false,
      /*clk_gating_hold*/ false);

  std::vector<TimingPathSummary> result;
  result.reserve(
      std::min(path_ends.size(), static_cast<std::size_t>(kMaxPaths)));
  // max_paths counts per path group; take() bounds the total.
  for (sta::PathEnd* path_end : path_ends | std::views::take(kMaxPaths)) {
    result.push_back(summarizePathEnd(*path_end));
  }
  return result;
}

TimingPathSummary TimingReport::summarizePathEnd(sta::PathEnd& path_end) const
{
  TimingPathSummary summary;
  const float time_scale = sta_->units()->timeUnit()->scale();

  // Clocks
  const auto* src_edge = path_end.sourceClkEdge(sta_);
  summary.start_clk = src_edge ? src_edge->clock()->name() : "<No clock>";
  const auto* end_clk = path_end.targetClk(sta_);
  summary.end_clk = end_clk ? end_clk->name() : "<No clock>";

  // Path-level metrics (convert from internal units to user units)
  summary.slack = path_end.slack(sta_) / time_scale;
  summary.arrival = path_end.dataArrivalTime(sta_) / time_scale;
  summary.required = path_end.requiredTime(sta_) / time_scale;
  summary.skew = path_end.clkSkew(sta_) / time_scale;
  const auto* pd = path_end.pathDelay();
  summary.path_delay = pd ? pd->delay() / time_scale : 0.0f;

  const bool clock_propagated = src_edge && src_edge->clock()->isPropagated();

  // Expand data path
  expandPath(path_end.path(),
             0.0f,
             clock_propagated,
             summary.data_nodes,
             summary.logic_depth,
             summary.fanout);

  // Expand capture path
  int capture_depth = 0;
  int capture_fanout = 0;
  expandPath(path_end.targetClkPath(),
             path_end.targetClkOffset(sta_),
             clock_propagated,
             summary.capture_nodes,
             capture_depth,
             capture_fanout);

  // The path starts at its first non-clock node, else at its first node.
  if (!summary.data_nodes.empty()) {
    const auto start = std::ranges::find_if(
        summary.data_nodes, [](const TimingNode& n) { return !n.is_clock; });
    summary.start_pin = start != summary.data_nodes.end()
                            ? start->pin_name
                            : summary.data_nodes.front().pin_name;
    summary.end_pin = summary.data_nodes.back().pin_name;
  }
  return summary;
}

// Snap an exact bin interval to a "nice" value (1, 2, 5, or 10 × 10^n).
// Matches the Qt GUI algorithm in chartsWidget.cpp:computeSnapBucketInterval().
static float snapBinInterval(float exact_interval)
{
  const int exp = static_cast<int>(std::floor(std::log10(exact_interval)));
  const double mag = std::pow(10.0, exp);
  const double residual = exact_interval / mag;

  double nice_coeff;
  if (residual < 1.5) {
    nice_coeff = 1.0;
  } else if (residual < 3.0) {
    nice_coeff = 2.0;
  } else if (residual < 7.0) {
    nice_coeff = 5.0;
  } else {
    nice_coeff = 10.0;
  }

  return static_cast<float>(nice_coeff * mag);
}

// Worst path end per endpoint in the path group named `group` (any group when
// empty), optionally launched or captured by `clk` as `clock_mode` says.
// Mirrors staGuiInterface's visitor.
class PathGroupSlackVisitor : public sta::PathEndVisitor
{
 public:
  PathGroupSlackVisitor(std::string group,
                        const sta::Clock* clk,
                        const ClockMode clock_mode,
                        const bool keep_path_end,
                        sta::Sta* sta)
      : group_(std::move(group)),
        clk_(clk),
        clock_mode_(clock_mode),
        keep_path_end_(keep_path_end),
        sta_(sta)
  {
  }

  sta::PathEndVisitor* copy() const override
  {
    return new PathGroupSlackVisitor(
        group_, clk_, clock_mode_, keep_path_end_, sta_);
  }

  void visit(sta::PathEnd* path_end) override
  {
    if (clk_) {
      // An unconstrained end has no capture clock; its launch clock alone
      // does not put it under the filter either.
      if (path_end->isUnconstrained()) {
        return;
      }
      const sta::Clock* path_clk = clock_mode_ == ClockMode::kLaunch
                                       ? path_end->path()->clock(sta_)
                                       : path_end->targetClk(sta_);
      if (path_clk != clk_) {
        return;
      }
    }
    if (!group_.empty()
        && !sta::PathGroups::inPathGroupNamed(path_end, group_, sta_)) {
      return;
    }
    const float slack = path_end->slack(sta_);
    if (slack < worst_slack_) {
      worst_slack_ = slack;
      has_slack_ = true;
      if (keep_path_end_) {
        worst_path_end_.reset(path_end->copy());
      }
    }
  }

  float worstSlack() const { return worst_slack_; }
  bool hasSlack() const { return has_slack_; }
  std::unique_ptr<sta::PathEnd> takeWorstPathEnd()
  {
    return std::move(worst_path_end_);
  }
  void reset()
  {
    worst_slack_ = std::numeric_limits<float>::max();
    has_slack_ = false;
    worst_path_end_.reset();
  }

 private:
  const std::string group_;
  const sta::Clock* clk_;
  const ClockMode clock_mode_;
  const bool keep_path_end_;
  sta::Sta* sta_;
  bool has_slack_ = false;
  float worst_slack_ = std::numeric_limits<float>::max();
  std::unique_ptr<sta::PathEnd> worst_path_end_;
};

namespace {

// An endpoint as a slack histogram counts it: its worst slack (user units) in
// the path group of its series.
struct EndpointSlack
{
  sta::Vertex* vertex;
  std::size_t series;
  float slack;
};

using SlackSeries
    = std::vector<std::pair<std::string, std::vector<EndpointSlack>>>;

// The endpoints a slack histogram counts, one series per requested group.
struct HistogramSlacks
{
  SlackSeries series;
  // The path group each series counts, parallel to `series` (any when empty).
  std::vector<std::string> groups;
  int total_endpoints = 0;
  int unconstrained_count = 0;
};

}  // namespace

// The worst slack (STA units) of each endpoint in the path group named `group`,
// optionally launched or captured by `clk`; `vertices` gets their vertices.
static EndpointSlacks collectFilteredSlacks(
    sta::dbSta* sta,
    const bool is_setup,
    const std::string& group,
    const sta::Clock* clk,
    const ClockMode clock_mode,
    std::map<const sta::Pin*, sta::Vertex*>& vertices)
{
  EndpointSlacks slacks;
  const sta::MinMax* min_max
      = is_setup ? sta::MinMax::max() : sta::MinMax::min();
  sta::VisitPathEnds visit_ends(sta);
  const sta::SceneSet scenes = sta::Scene::sceneSet(sta->scenes());
  PathGroupSlackVisitor visitor(
      group, clk, clock_mode, /*keep_path_end=*/false, sta);

  for (sta::Vertex* vertex : sta->endpoints()) {
    visit_ends.visitPathEnds(
        vertex, scenes, min_max->asMinMaxAll(), /*filtered=*/false, &visitor);
    // hasSlack() is false when no path end of the endpoint matched.
    if (visitor.hasSlack()) {
      slacks[vertex->pin()] = visitor.worstSlack();
      vertices[vertex->pin()] = vertex;
    }
    visitor.reset();
  }
  return slacks;
}

// Shared bin geometry so an aggregate histogram and its per-group series use
// identical edges.
struct SlackBinEdges
{
  float bin_min;
  float bin_width;
  int num_bins;

  // Edge i, 0 <= i <= num_bins: bin i is [edge(i), edge(i + 1)), the
  // half-open range a bar's drill-down asks timing_report for.
  float edge(const int i) const { return bin_min + i * bin_width; }
};

// The bin edges of the union of every series, which must not all be empty.
static SlackBinEdges computeSlackBinEdges(const SlackSeries& series)
{
  float min_value = std::numeric_limits<float>::max();
  float max_value = std::numeric_limits<float>::lowest();
  for (const auto& [name, slacks] : series) {
    for (const EndpointSlack& s : slacks) {
      min_value = std::min(min_value, s.slack);
      max_value = std::max(max_value, s.slack);
    }
  }

  // Extend range to include zero so negative/positive split is meaningful.
  const float min_slack = std::min(0.0f, min_value);
  const float max_slack = std::max(0.0f, max_value);

  if (min_slack == max_slack) {
    return {min_slack - 0.1f, 0.3f, 1};
  }
  constexpr int kDefaultBuckets = 10;
  const float bin_width
      = snapBinInterval((max_slack - min_slack) / kDefaultBuckets);
  const float bin_min = std::floor(min_slack / bin_width) * bin_width;
  const float bin_max = std::ceil(max_slack / bin_width) * bin_width;
  int num_bins = static_cast<int>(std::round((bin_max - bin_min) / bin_width));
  SlackBinEdges edges{
      .bin_min = bin_min,
      .bin_width = bin_width,
      .num_bins = std::max(num_bins, 1),
  };
  // The bins are half-open, so a maximum value on the top edge needs a bin
  // above it, and rounding must not leave the minimum below the bottom edge.
  while (edges.edge(0) > min_value) {
    edges.bin_min -= bin_width;
    edges.num_bins++;
  }
  while (edges.edge(edges.num_bins) <= max_value) {
    edges.num_bins++;
  }
  return edges;
}

// The bin holding `value`, edge(i) <= value < edge(i + 1), clamped to the
// first and last bins.
static int binIndex(const SlackBinEdges& edges, const float value)
{
  int idx
      = static_cast<int>(std::floor((value - edges.bin_min) / edges.bin_width));
  idx = std::clamp(idx, 0, edges.num_bins - 1);
  // The division can round a value across an edge.
  if (idx > 0 && value < edges.edge(idx)) {
    idx--;
  } else if (idx + 1 < edges.num_bins && value >= edges.edge(idx + 1)) {
    idx++;
  }
  return idx;
}

// Count `slacks` into the given bin edges (parallel to the edges' bins).
// computeSlackBinEdges puts every value in [edge(0), edge(num_bins)).
static std::vector<int> binIntoEdges(const std::vector<EndpointSlack>& slacks,
                                     const SlackBinEdges& edges)
{
  std::vector<int> counts(edges.num_bins, 0);
  for (const EndpointSlack& s : slacks) {
    counts[binIndex(edges, s.slack)]++;
  }
  return counts;
}

// Adds the per-endpoint slacks (user units) of the unfiltered case.
static void collectUnfilteredSlacks(sta::dbSta* sta,
                                    const bool is_setup,
                                    HistogramSlacks& result)
{
  const std::size_t series = result.series.size();
  std::vector<EndpointSlack>& slacks
      = result.series.emplace_back("", std::vector<EndpointSlack>{}).second;
  result.groups.emplace_back();
  const sta::MinMax* min_max
      = is_setup ? sta::MinMax::max() : sta::MinMax::min();
  const sta::SceneSeq scenes = sta->scenes();
  const sta::SceneSet scene_set = sta::Scene::sceneSet(scenes);
  const float time_scale = sta->units()->timeUnit()->scale();
  sta::VisitPathEnds visit_ends(sta);
  PathGroupSlackVisitor visitor(/*group=*/"",
                                /*clk=*/nullptr,
                                ClockMode::kCapture,
                                /*keep_path_end=*/false,
                                sta);
  for (sta::Vertex* vertex : sta->endpoints()) {
    result.total_endpoints++;
    float slack = sta::INF;
    if (vertex->hasFanout()) {
      // Its path slacks include downstream requireds; take its own path
      // ends', as Search::wnsSlacks does.
      visit_ends.visitPathEnds(vertex,
                               scene_set,
                               min_max->asMinMaxAll(),
                               /*filtered=*/false,
                               &visitor);
      if (visitor.hasSlack()) {
        slack = visitor.worstSlack();
      }
      visitor.reset();
    } else {
      slack = sta->slack(
          vertex->pin(), sta::RiseFallBoth::riseFall(), scenes, min_max);
    }
    if (slack >= sta::INF || slack <= -sta::INF) {
      result.unconstrained_count++;
      continue;
    }
    slacks.push_back(
        {.vertex = vertex, .series = series, .slack = slack / time_scale});
  }
}

// The clock a chart filter names; nullptr both for no name and for a name
// that is no clock.
static const sta::Clock* findChartClock(const sta::dbSta* sta,
                                        const std::string& clock_name)
{
  if (clock_name.empty()) {
    return nullptr;
  }
  return sta->cmdScene()->sdc()->findClock(clock_name);
}

// The endpoints a slack histogram with these filters counts: one series per
// group in `path_groups`, else one for the whole filter.
static HistogramSlacks collectHistogramSlacks(
    sta::dbSta* sta,
    const bool is_setup,
    const std::string& clock_name,
    const std::vector<std::string>& path_groups,
    const ClockMode clock_mode)
{
  HistogramSlacks result;
  const sta::Clock* clk = findChartClock(sta, clock_name);
  if (!clock_name.empty() && clk == nullptr) {
    return result;
  }
  // VisitPathEnds reads only the paths the search has already stored.
  sta->updateTiming(/*full=*/false);
  if (path_groups.empty() && clk == nullptr) {
    collectUnfilteredSlacks(sta, is_setup, result);
    return result;
  }
  // One series per group in `path_groups`, else one for every path of clk.
  const std::vector<std::string> names
      = path_groups.empty() ? std::vector<std::string>{""} : path_groups;
  std::vector<EndpointSlacks> per_group;
  std::map<const sta::Pin*, sta::Vertex*> vertices;
  per_group.reserve(names.size());
  result.groups.reserve(names.size());
  for (const std::string& name : names) {
    // A requested name that is no path group, "" included, counts nothing.
    per_group.push_back(
        path_groups.empty()
                || sta->isPathGroupName(name, sta->cmdScene()->sdc())
            ? collectFilteredSlacks(
                  sta, is_setup, name, clk, clock_mode, vertices)
            : EndpointSlacks{});
    result.series.emplace_back(name, std::vector<EndpointSlack>{});
    result.groups.push_back(name);
  }
  std::vector<const EndpointSlacks*> group_slacks;
  group_slacks.reserve(per_group.size());
  for (const EndpointSlacks& slacks : per_group) {
    group_slacks.push_back(&slacks);
  }

  // An endpoint in several groups counts once, in the group where it is worst.
  const auto winners = assignEndpointsToWorstGroup(group_slacks);
  const float time_scale = sta->units()->timeUnit()->scale();
  for (sta::Vertex* vertex : sta->endpoints()) {
    const auto it = winners.find(vertex->pin());
    if (it == winners.end() || vertices.at(vertex->pin()) != vertex) {
      continue;
    }
    const EndpointGroupSlack& winner = it->second;
    result.total_endpoints++;
    if (winner.slack >= sta::INF || winner.slack <= -sta::INF) {
      result.unconstrained_count++;
    } else {
      result.series[winner.group].second.push_back({
          .vertex = vertex,
          .series = winner.group,
          .slack = winner.slack / time_scale,
      });
    }
  }
  return result;
}

std::vector<TimingPathSummary> TimingReport::endpointReport(
    const bool is_setup,
    const int max_paths,
    const float slack_min,
    const float slack_max,
    const std::vector<std::string>& path_groups,
    const std::string& clock_name,
    const ClockMode clock_mode) const
{
  sta_->ensureGraph();

  const HistogramSlacks slacks = collectHistogramSlacks(
      sta_, is_setup, clock_name, path_groups, clock_mode);
  std::vector<EndpointSlack> bar;
  for (const auto& [name, series] : slacks.series) {
    for (const EndpointSlack& s : series) {
      // The bar binIndex counts the slack in.
      if (slack_min <= s.slack && s.slack < slack_max) {
        bar.push_back(s);
      }
    }
  }
  std::ranges::stable_sort(bar, {}, &EndpointSlack::slack);
  bar.resize(
      std::min(bar.size(), static_cast<std::size_t>(std::max(max_paths, 0))));

  const sta::MinMaxAll* side
      = is_setup ? sta::MinMaxAll::max() : sta::MinMaxAll::min();
  const sta::Clock* clk = findChartClock(sta_, clock_name);
  const sta::SceneSet scenes = sta::Scene::sceneSet(sta_->scenes());
  sta::VisitPathEnds visit_ends(sta_);
  std::vector<TimingPathSummary> result;
  result.reserve(bar.size());
  for (const EndpointSlack& s : bar) {
    PathGroupSlackVisitor visitor(slacks.groups[s.series],
                                  clk,
                                  clock_mode,
                                  /*keep_path_end=*/true,
                                  sta_);
    visit_ends.visitPathEnds(
        s.vertex, scenes, side, /*filtered=*/false, &visitor);
    if (const std::unique_ptr<sta::PathEnd> path_end
        = visitor.takeWorstPathEnd()) {
      result.push_back(summarizePathEnd(*path_end));
    }
  }
  return result;
}

SlackHistogramResult TimingReport::getSlackHistogram(
    const bool is_setup,
    const std::string& clock_name,
    const std::vector<std::string>& path_groups,
    const ClockMode clock_mode) const
{
  SlackHistogramResult result;
  if (!sta_) {
    return result;
  }

  sta_->ensureGraph();
  sta_->searchPreamble();
  sta::Unit* time_unit = sta_->units()->timeUnit();
  result.time_unit = time_unit->scaleAbbrevSuffix();
  for (sta::Clock* clk : sta_->cmdScene()->sdc()->clocks()) {
    if (clock_name.empty() || clock_name == clk->name()) {
      result.clocks.push_back(
          {clk->name(),
           static_cast<float>(time_unit->staToUser(clk->period()))});
    }
  }

  const HistogramSlacks slacks = collectHistogramSlacks(
      sta_, is_setup, clock_name, path_groups, clock_mode);
  result.total_endpoints = slacks.total_endpoints;
  result.unconstrained_count = slacks.unconstrained_count;
  if (std::ranges::all_of(slacks.series,
                          [](const auto& s) { return s.second.empty(); })) {
    return result;
  }

  // The bins count the union of the series; >1 series are also stacked.
  const SlackBinEdges edges = computeSlackBinEdges(slacks.series);
  std::vector<int> counts(edges.num_bins, 0);
  for (const auto& [name, series] : slacks.series) {
    std::vector<int> series_counts = binIntoEdges(series, edges);
    for (int i = 0; i < edges.num_bins; i++) {
      counts[i] += series_counts[i];
    }
    if (slacks.series.size() > 1) {
      result.series.push_back(
          {.name = name, .counts = std::move(series_counts)});
    }
  }
  result.bins.reserve(edges.num_bins);
  for (int i = 0; i < edges.num_bins; i++) {
    const float lower = edges.edge(i);
    const float upper = edges.edge(i + 1);
    const float center = (lower + upper) / 2.0f;
    result.bins.push_back({lower, upper, counts[i], center < 0});
  }

  return result;
}

ChartFilters TimingReport::getChartFilters() const
{
  ChartFilters filters;
  if (!sta_) {
    return filters;
  }

  // Path groups.
  sta::Sdc* sdc = sta_->cmdScene()->sdc();
  for (const auto& [name, group_paths] : sdc->groupPaths()) {
    filters.path_groups.emplace_back(name);
  }

  // Clocks.
  for (sta::Clock* clk : sdc->clocks()) {
    filters.clocks.emplace_back(clk->name());
  }

  return filters;
}

// ── Timing cone ──

namespace {

// Walk the STA timing graph from `source_pin`, one logic level at a time, over
// the pins reachable in the given direction (`seed_pins` = findFanin/FanoutPins
// result).  Returns depth (>0) → pins.  Register clock pins are dropped, as in
// the Qt GUI.  `max_depth` (>0) caps the number of levels; 0 = unlimited.
std::map<int, std::set<const sta::Pin*>> walkConeLevels(
    sta::dbSta* sta,
    const sta::Pin* source_pin,
    sta::PinSet seed_pins,
    bool is_fanin,
    int max_depth)
{
  auto* network = sta->getDbNetwork();
  auto* graph = sta->graph();

  seed_pins.erase(source_pin);

  std::map<int, std::set<const sta::Pin*>> levels;
  levels[0].insert(source_pin);

  int level = 0;
  int remaining = -1;
  while (!seed_pins.empty()
         && remaining != static_cast<int>(seed_pins.size())) {
    if (max_depth > 0 && level >= max_depth) {
      break;
    }
    remaining = static_cast<int>(seed_pins.size());
    const int next_level = level + 1;

    auto& current = levels[level];
    auto& next = levels[next_level];

    for (const auto* pin : current) {
      // Graph::pinDrvrVertex returns the pin's single vertex for everything
      // except a bidirect pin, where it looks up a separate driver vertex and
      // can come back null.  Fall back to the load vertex so a bidirect pin
      // still expands.
      auto* pin_vertex = graph->pinDrvrVertex(pin);
      if (pin_vertex == nullptr) {
        pin_vertex = graph->pinLoadVertex(pin);
      }
      if (pin_vertex == nullptr) {
        continue;
      }

      std::unique_ptr<sta::VertexEdgeIterator> itr;
      if (is_fanin) {
        itr = std::make_unique<sta::VertexInEdgeIterator>(pin_vertex, graph);
      } else {
        itr = std::make_unique<sta::VertexOutEdgeIterator>(pin_vertex, graph);
      }

      while (itr->hasNext()) {
        auto* edge = itr->next();
        sta::Vertex* next_vertex = edge->to(graph);
        if (next_vertex == pin_vertex) {
          next_vertex = edge->from(graph);
        }
        const auto* next_pin = next_vertex->pin();
        auto found = seed_pins.find(next_pin);
        if (found != seed_pins.end()) {
          if (!network->isRegClkPin(next_pin)) {
            next.insert(next_pin);
          }
          seed_pins.erase(found);
        }
      }
    }

    level = next_level;
  }

  levels.erase(0);  // source is added separately by the caller
  return levels;
}

}  // namespace

TimingConeResult TimingReport::computeTimingCone(const std::string& pin_name,
                                                 bool fanin,
                                                 bool fanout,
                                                 int fanin_depth,
                                                 int fanout_depth) const
{
  TimingConeResult result;
  if (!sta_) {
    result.error = "no STA";
    return result;
  }
  if (!fanin && !fanout) {
    result.ok = true;  // nothing requested — an empty cone is valid (clear)
    return result;
  }

  auto* network = sta_->getDbNetwork();
  odb::dbBlock* block = network->block();
  if (block == nullptr) {
    result.error = "no design";
    return result;
  }

  // Resolve the pin (ITerm "inst/pin" or top-level BTerm).
  odb::dbITerm* src_iterm = block->findITerm(pin_name.c_str());
  odb::dbBTerm* src_bterm
      = src_iterm ? nullptr : block->findBTerm(pin_name.c_str());
  if (src_iterm == nullptr && src_bterm == nullptr) {
    result.error = "pin not found: " + pin_name;
    return result;
  }
  if ((src_iterm && src_iterm->getSigType().isSupply())
      || (src_bterm && src_bterm->getSigType().isSupply())) {
    result.error = "cannot build a timing cone from a supply pin";
    return result;
  }

  const sta::Pin* source_pin
      = src_iterm ? network->dbToSta(src_iterm) : network->dbToSta(src_bterm);
  if (source_pin == nullptr) {
    result.error = "pin has no timing graph vertex";
    return result;
  }

  sta_->ensureGraph();
  sta_->searchPreamble();
  auto* graph = sta_->graph();
  const sta::Mode* mode = sta_->cmdMode();

  // depth (signed) → pins.  Fanin levels are negative, fanout positive.
  std::map<int, std::set<const sta::Pin*>> depth_map;
  depth_map[0].insert(source_pin);

  if (fanin) {
    sta::PinSeq seed;
    seed.push_back(source_pin);
    sta::PinSet pins = sta_->findFaninPins(&seed,
                                           true,   // flat
                                           false,  // startpoints_only
                                           0,
                                           0,
                                           true,  // thru_disabled
                                           true,  // thru_constants
                                           mode);
    for (auto& [level, pin_list] :
         walkConeLevels(sta_, source_pin, std::move(pins), true, fanin_depth)) {
      depth_map[-level].insert(pin_list.begin(), pin_list.end());
    }
  }
  if (fanout) {
    sta::PinSeq seed;
    seed.push_back(source_pin);
    sta::PinSet pins = sta_->findFanoutPins(&seed,
                                            true,   // flat
                                            false,  // endpoints_only
                                            0,
                                            0,
                                            true,  // thru_disabled
                                            true,  // thru_constants
                                            mode);
    for (auto& [level, pin_list] : walkConeLevels(
             sta_, source_pin, std::move(pins), false, fanout_depth)) {
      depth_map[level].insert(pin_list.begin(), pin_list.end());
    }
  }

  // Materialize nodes and remember, per sta::Pin, its node index so we can wire
  // up flight-line source→sink pairs afterwards.
  std::map<const sta::Pin*, int> pin_to_index;
  const float time_scale = sta_->units()->timeUnit()->scale();
  float min_slack = std::numeric_limits<float>::max();
  float max_slack = std::numeric_limits<float>::lowest();

  for (const auto& [depth, pins] : depth_map) {
    for (const auto* pin : pins) {
      odb::dbITerm* iterm = nullptr;
      odb::dbBTerm* bterm = nullptr;
      odb::dbModITerm* moditerm = nullptr;
      network->staToDb(pin, iterm, bterm, moditerm);
      if (iterm == nullptr && bterm == nullptr) {
        continue;  // modITerm / hierarchical pin — not drawable on the layout
      }

      TimingConeNode node;
      node.iterm = iterm;
      node.bterm = bterm;
      node.inst = iterm ? iterm->getInst() : nullptr;
      node.depth = depth;

      // Same bidirect fallback as the level walk above, so those pins are
      // still slack-annotated.
      sta::Vertex* vertex = graph->pinDrvrVertex(pin);
      if (vertex == nullptr) {
        vertex = graph->pinLoadVertex(pin);
      }
      if (vertex != nullptr) {
        const sta::Slack slack = sta_->slack(vertex, sta::MinMax::max());
        if (!sta::delayInf(slack, sta_)) {
          node.slack = sta::delayAsFloat(slack) / time_scale;
          node.has_slack = true;
          min_slack = std::min(min_slack, node.slack);
          max_slack = std::max(max_slack, node.slack);
        }
      }

      pin_to_index[pin] = static_cast<int>(result.nodes.size());
      result.nodes.push_back(std::move(node));
    }
  }

  // Pair each node at level L with nodes at level L+1 it drives (matches the Qt
  // GUI's buildConeConnectivity): the flight line runs source(L) → sink(L+1).
  // Iterate the depth_map in order so L / L+1 are adjacent.
  auto level_it = depth_map.begin();
  for (; level_it != depth_map.end(); ++level_it) {
    const int level = level_it->first;
    auto next_level_it = depth_map.find(level + 1);
    if (next_level_it == depth_map.end()) {
      continue;
    }

    // Map both driver and load vertices of the next level's pins to node
    // index.  They are the same vertex except on a bidirect pin.  Skip a null
    // rather than storing it: every pin lacking a vertex would otherwise
    // collide on a single null key.
    std::map<sta::Vertex*, int> next_vertices;
    for (const auto* next_pin : next_level_it->second) {
      auto idx_it = pin_to_index.find(next_pin);
      if (idx_it == pin_to_index.end()) {
        continue;
      }
      if (sta::Vertex* v = graph->pinDrvrVertex(next_pin); v != nullptr) {
        next_vertices[v] = idx_it->second;
      }
      if (sta::Vertex* v = graph->pinLoadVertex(next_pin); v != nullptr) {
        next_vertices[v] = idx_it->second;
      }
    }

    for (const auto* src_pin : level_it->second) {
      auto src_idx_it = pin_to_index.find(src_pin);
      if (src_idx_it == pin_to_index.end()) {
        continue;
      }
      sta::Vertex* drvr = graph->pinDrvrVertex(src_pin);
      if (drvr == nullptr) {
        continue;
      }
      sta::VertexOutEdgeIterator fanout_iter(drvr, graph);
      while (fanout_iter.hasNext()) {
        sta::Edge* edge = fanout_iter.next();
        auto found = next_vertices.find(edge->to(graph));
        if (found != next_vertices.end()) {
          result.nodes[found->second].source_indices.push_back(
              src_idx_it->second);
        }
      }
    }
  }

  result.constrained = max_slack >= min_slack;
  if (result.constrained) {
    result.min_slack = min_slack;
    result.max_slack = max_slack;
  }
  auto* time_unit = sta_->units()->timeUnit();
  result.time_unit = std::string(time_unit->scaleAbbreviation())
                     + std::string(time_unit->suffix());
  result.ok = true;
  return result;
}

// ── JSON serialization helpers ──

boost::json::object serializeTimingNode(const TimingNode& n)
{
  boost::json::object o;
  o["pin"] = n.pin_name;
  o["inst"] = n.inst_name;
  o["fanout"] = n.fanout;
  o["rise"] = n.is_rising;
  o["clk"] = n.is_clock;
  o["time"] = n.time;
  o["delay"] = n.delay;
  o["slew"] = n.slew;
  o["load"] = n.load;
  return o;
}

boost::json::object serializeTimingPath(const TimingPathSummary& p)
{
  boost::json::object o;
  o["start_clk"] = p.start_clk;
  o["end_clk"] = p.end_clk;
  o["required"] = p.required;
  o["arrival"] = p.arrival;
  o["slack"] = p.slack;
  o["skew"] = p.skew;
  o["path_delay"] = p.path_delay;
  o["logic_depth"] = p.logic_depth;
  o["fanout"] = p.fanout;
  o["start_pin"] = p.start_pin;
  o["end_pin"] = p.end_pin;
  boost::json::array data;
  data.reserve(p.data_nodes.size());
  for (const auto& n : p.data_nodes) {
    data.emplace_back(serializeTimingNode(n));
  }
  o["data_nodes"] = std::move(data);
  boost::json::array capture;
  capture.reserve(p.capture_nodes.size());
  for (const auto& n : p.capture_nodes) {
    capture.emplace_back(serializeTimingNode(n));
  }
  o["capture_nodes"] = std::move(capture);
  return o;
}

boost::json::object serializeTimingPaths(
    const std::vector<TimingPathSummary>& paths)
{
  boost::json::object o;
  boost::json::array arr;
  arr.reserve(paths.size());
  for (const auto& p : paths) {
    arr.emplace_back(serializeTimingPath(p));
  }
  o["paths"] = std::move(arr);
  return o;
}

boost::json::object serializeSlackHistogram(const SlackHistogramResult& h)
{
  boost::json::object o;
  boost::json::array bins;
  bins.reserve(h.bins.size());
  for (const auto& bin : h.bins) {
    boost::json::object b;
    b["lower"] = bin.lower;
    b["upper"] = bin.upper;
    b["count"] = bin.count;
    b["negative"] = bin.is_negative;
    bins.emplace_back(std::move(b));
  }
  o["bins"] = std::move(bins);
  o["unconstrained_count"] = h.unconstrained_count;
  o["total_endpoints"] = h.total_endpoints;
  o["time_unit"] = h.time_unit;
  boost::json::array clocks;
  clocks.reserve(h.clocks.size());
  for (const auto& c : h.clocks) {
    boost::json::object co;
    co["name"] = c.name;
    co["period"] = c.period;
    clocks.emplace_back(std::move(co));
  }
  o["clocks"] = std::move(clocks);
  if (!h.series.empty()) {
    boost::json::array series;
    series.reserve(h.series.size());
    for (const auto& s : h.series) {
      boost::json::object so;
      so["name"] = s.name;
      boost::json::array counts;
      counts.reserve(s.counts.size());
      for (int c : s.counts) {
        counts.emplace_back(c);
      }
      so["counts"] = std::move(counts);
      series.emplace_back(std::move(so));
    }
    o["series"] = std::move(series);
  }
  return o;
}

boost::json::object serializeChartFilters(const ChartFilters& f)
{
  boost::json::object o;
  boost::json::array groups;
  groups.reserve(f.path_groups.size());
  for (const auto& name : f.path_groups) {
    groups.emplace_back(name);
  }
  o["path_groups"] = std::move(groups);
  boost::json::array clocks;
  clocks.reserve(f.clocks.size());
  for (const auto& name : f.clocks) {
    clocks.emplace_back(name);
  }
  o["clocks"] = std::move(clocks);
  return o;
}

// ── Net fanout histogram ──

FanoutHistogramResult computeFanoutHistogram(
    const std::vector<odb::dbBlock*>& blocks)
{
  FanoutHistogramResult result;

  std::vector<int> fanouts;
  int max_fanout = 0;
  for (odb::dbBlock* block : blocks) {
    if (!block) {
      continue;
    }
    for (odb::dbNet* net : block->getNets()) {
      if (net->getSigType().isSupply()) {
        continue;
      }
      const int term_count = static_cast<int>(net->getITermCount())
                             + static_cast<int>(net->getBTermCount());
      const int fanout = std::max(0, term_count - 1);
      fanouts.push_back(fanout);
      max_fanout = std::max(max_fanout, fanout);
    }
  }
  result.total_nets = static_cast<int>(fanouts.size());
  if (fanouts.empty()) {
    return result;
  }

  int bin_width;
  if (max_fanout <= 20) {
    bin_width = 1;
  } else {
    constexpr int kDefaultBuckets = 10;
    const float exact
        = static_cast<float>(max_fanout) / static_cast<float>(kDefaultBuckets);
    bin_width = std::max(1, static_cast<int>(snapBinInterval(exact)));
  }
  const int num_bins = std::max(1, max_fanout / bin_width + 1);

  std::vector<int> counts(num_bins, 0);
  for (int f : fanouts) {
    int idx = f / bin_width;
    idx = std::clamp(idx, 0, num_bins - 1);
    counts[idx]++;
  }
  result.bins.reserve(num_bins);
  for (int i = 0; i < num_bins; i++) {
    const int lo = i * bin_width;
    const int hi = lo + bin_width;
    result.bins.push_back({lo, hi, counts[i]});
  }
  return result;
}

boost::json::object serializeFanoutHistogram(const FanoutHistogramResult& h)
{
  boost::json::object o;
  boost::json::array bins;
  bins.reserve(h.bins.size());
  for (const auto& bin : h.bins) {
    boost::json::object b;
    b["lower"] = bin.lower;
    b["upper"] = bin.upper;
    b["count"] = bin.count;
    bins.emplace_back(std::move(b));
  }
  o["bins"] = std::move(bins);
  o["total_nets"] = h.total_nets;
  return o;
}

// ── Net-length (HPWL) histogram ──

int netHpwlDbu(odb::dbNet* net)
{
  if (!net) {
    return 0;
  }
  const odb::Rect bbox = net->getTermBBox();
  if (bbox.dx() < 0 || bbox.dy() < 0) {
    return 0;  // no terminals with valid locations
  }
  return bbox.dx() + bbox.dy();
}

NetLengthHistogramResult computeNetLengthHistogram(odb::dbBlock* block,
                                                   bool use_dbu)
{
  NetLengthHistogramResult result;
  if (!block) {
    return result;
  }
  const double dbu_per_micron = std::max(1, block->getDbUnitsPerMicron());
  const double scale = use_dbu ? 1.0 : (1.0 / dbu_per_micron);
  result.length_unit = use_dbu ? "DBU" : "µm";  // µm

  std::vector<float> lengths;
  float max_len = 0.0f;
  for (odb::dbNet* net : block->getNets()) {
    if (net->getSigType().isSupply()) {
      continue;
    }
    const float len = static_cast<float>(netHpwlDbu(net) * scale);
    lengths.push_back(len);
    max_len = std::max(max_len, len);
  }
  result.total_nets = static_cast<int>(lengths.size());
  if (lengths.empty() || max_len <= 0.0f) {
    return result;
  }

  constexpr int kDefaultBuckets = 10;
  const float bin_width = snapBinInterval(max_len / kDefaultBuckets);
  // floor+1, not ceil: the bins are upper-exclusive, and so is the
  // select-by-bin drilldown.  With ceil, a max_len that is an exact multiple
  // of bin_width makes the last bin [max_len - width, max_len) — the longest
  // nets get clamped into a bar that then selects none of them.  floor+1
  // keeps the last upper edge above max_len, and cannot leave an empty
  // trailing bar since the longest net always lands in it.
  const int num_bins
      = std::max(1, static_cast<int>(std::floor(max_len / bin_width)) + 1);

  std::vector<int> counts(num_bins, 0);
  for (float len : lengths) {
    int idx = static_cast<int>(len / bin_width);
    idx = std::clamp(idx, 0, num_bins - 1);
    counts[idx]++;
  }
  result.bins.reserve(num_bins);
  for (int i = 0; i < num_bins; i++) {
    const float lower = i * bin_width;
    const float upper = lower + bin_width;
    result.bins.push_back({lower, upper, counts[i]});
  }
  return result;
}

boost::json::object serializeNetLengthHistogram(
    const NetLengthHistogramResult& h)
{
  boost::json::object o;
  boost::json::array bins;
  bins.reserve(h.bins.size());
  for (const auto& bin : h.bins) {
    boost::json::object b;
    b["lower"] = bin.lower;
    b["upper"] = bin.upper;
    b["count"] = bin.count;
    bins.emplace_back(std::move(b));
  }
  o["bins"] = std::move(bins);
  o["total_nets"] = h.total_nets;
  o["length_unit"] = h.length_unit;
  return o;
}

}  // namespace web

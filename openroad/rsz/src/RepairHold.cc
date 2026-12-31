// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "RepairHold.hh"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "PathGroupFilter.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "est/EstimateParasitics.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/ClkNetwork.hh"
#include "sta/Clock.hh"
#include "sta/ContainerHelpers.hh"
#include "sta/Delay.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/GraphDelayCalc.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Parasitics.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PathExpanded.hh"
#include "sta/PortDirection.hh"
#include "sta/Sdc.hh"
#include "sta/Search.hh"
#include "sta/SearchPred.hh"
#include "sta/TimingArc.hh"
#include "sta/Transition.hh"
#include "sta/Units.hh"
#include "sta/VisitPathEnds.hh"
#include "utl/Logger.h"
#include "utl/mem_stats.h"

namespace rsz {

using std::min;
using std::string;
using std::vector;

using utl::RSZ;

RepairHold::RepairHold(Resizer* resizer) : resizer_(resizer)
{
}

void RepairHold::init()
{
  logger_ = resizer_->logger_;
  dbStaState::init(resizer_->sta_);
  db_network_ = resizer_->db_network_;
  estimate_parasitics_ = resizer_->estimate_parasitics_;
  initial_design_area_ = resizer_->computeDesignArea();
  clk_tree_pins_.clear();
  clk_tree_pins_valid_ = false;
}

bool RepairHold::repairHold(
    const double setup_margin,
    const double hold_margin,
    const bool allow_setup_violations,
    // Max buffer count as percent of design instance count.
    const float max_buffer_percent,
    const int max_passes,
    const int max_iterations,
    const bool verbose)
{
  bool repaired = false;
  init();
  sta_->checkSlewsPreamble();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta::LibertyCell* buffer_cell = findHoldBuffer();

  sta_->findRequireds();
  sta::VertexSet& ends = sta_->search()->endpoints();
  const PathGroupFilter path_group_filter(resizer_);
  sta::VertexSeq ends1;
  if (path_group_filter.enabled()) {
    // Hold paths are min delay paths, so ask the group against min_. One
    // query returns every endpoint whose own hold slack in the group needs
    // repairing; merely hosting an in-group path would let nearly every
    // register through.
    for (const auto& [pin, slack] :
         path_group_filter.groupEndpointSlacks(min_, hold_margin)) {
      // slack_max is inclusive; the margin test here is strict.
      sta::Vertex* vertex = graph_->pinLoadVertex(pin);
      if (vertex != nullptr && sta::fuzzyLess(slack, hold_margin)) {
        ends1.push_back(vertex);
      }
    }
  } else {
    ends1.assign(ends.begin(), ends.end());
  }
  sta::sort(ends1, sta::VertexIdLess(graph_));

  int max_buffer_count = max_buffer_percent * network_->instanceCount();
  // Prevent it from being too small on trivial designs
  max_buffer_count = std::max(max_buffer_count, 100);

  {
    est::IncrementalParasiticsGuard guard(estimate_parasitics_);
    repaired = repairHold(ends1,
                          buffer_cell,
                          setup_margin,
                          hold_margin,
                          allow_setup_violations,
                          max_buffer_count,
                          max_passes,
                          max_iterations,
                          verbose);
  }

  return repaired;
}

// For testing/debug.
void RepairHold::repairHold(const sta::Pin* end_pin,
                            const double setup_margin,
                            const double hold_margin,
                            const bool allow_setup_violations,
                            const float max_buffer_percent,
                            const int max_passes)
{
  init();
  sta_->checkSlewsPreamble();
  sta_->checkCapacitancesPreamble(sta_->scenes());
  sta::LibertyCell* buffer_cell = findHoldBuffer();

  sta::Vertex* end = graph_->pinLoadVertex(end_pin);
  sta::VertexSeq ends;
  ends.push_back(end);

  sta_->findRequireds();
  const int max_buffer_count = max_buffer_percent * network_->instanceCount();

  {
    est::IncrementalParasiticsGuard guard(estimate_parasitics_);
    repairHold(ends,
               buffer_cell,
               setup_margin,
               hold_margin,
               allow_setup_violations,
               max_buffer_count,
               max_passes,
               // set max_iterations to max_passes for testing
               max_passes,
               false);
  }
}

sta::LibertyCell* RepairHold::reportHoldBuffer()
{
  init();
  return findHoldBuffer();
}

// Find a good hold buffer using delay/area as the metric.
sta::LibertyCell* RepairHold::findHoldBuffer()
{
  // Build a vector of buffers sorted by the metric
  struct MetricBuffer
  {
    float metric;
    sta::LibertyCell* cell;
  };
  std::vector<MetricBuffer> buffers;
  sta::LibertyCellSeq* hold_buffers = nullptr;
  sta::LibertyCellSeq buffer_list;
  if (resizer_->disable_buffer_pruning_) {
    hold_buffers = &resizer_->buffer_cells_;
  } else {
    filterHoldBuffers(buffer_list);
    hold_buffers = &buffer_list;
  }

  for (sta::LibertyCell* buffer : *hold_buffers) {
    const float buffer_area = buffer->area();
    if (buffer_area != 0.0) {
      const float buffer_cost = bufferHoldDelay(buffer) / buffer_area;
      buffers.push_back({buffer_cost, buffer});
    }
  }

  std::ranges::sort(buffers,
                    [](const MetricBuffer& lhs, const MetricBuffer& rhs) {
                      return lhs.metric < rhs.metric;
                    });

  if (buffers.empty()) {
    return nullptr;
  }

  // Select the highest metric
  MetricBuffer& best_buffer = *buffers.rbegin();
  const MetricBuffer& highest_metric = best_buffer;

  // See if there is a smaller choice with nearly as good a metric.
  const float margin = 0.95;
  for (auto itr = buffers.rbegin() + 1; itr != buffers.rend(); itr++) {
    if (itr->metric >= margin * highest_metric.metric) {
      // buffer within margin, so check if area is smaller
      const float best_buffer_area = best_buffer.cell->area();
      const float buffer_area = itr->cell->area();

      if (buffer_area < best_buffer_area) {
        best_buffer = *itr;
      }
    }
  }

  return best_buffer.cell;
}

// Only DEL, DLY, and dlygate are supported in current PDKs
// leading  3 nm:  DEL
// common   7 nm:  DLY
//         12 nm:  DLY
// skywater130hs:  dlygate
static bool isDelayCell(const std::string& cell_name)
{
  return (!cell_name.empty()
          && (cell_name.find("DEL") != std::string::npos
              || cell_name.find("DLY") != std::string::npos
              || cell_name.find("dlygate") != std::string::npos));
}

void RepairHold::filterHoldBuffers(sta::LibertyCellSeq& hold_buffers)
{
  sta::LibertyCellSeq buffer_list;
  resizer_->getBufferList(buffer_list);

  // Pick the least leaky VT for multiple VTs
  // One identified VT leaves nothing to choose between.  Filtering on it
  // would drop the buffers without an implant layer in a mixed library.
  int best_vt_index = -1;
  int num_vt = resizer_->lib_data_->sorted_vt_categories.size();
  if (num_vt > 1) {
    best_vt_index = resizer_->lib_data_->sorted_vt_categories[0].first.vt_index;
  }

  // Pick the shortest cell site because this offers the most flexibility for
  // hold fixing
  int best_height = std::numeric_limits<int>::max();
  odb::dbSite* best_site = nullptr;
  for (const auto& site_data : resizer_->lib_data_->cells_by_site) {
    int height = site_data.first->getHeight();
    if (height < best_height) {
      best_height = height;
      best_site = site_data.first;
    }
  }

  // Use DELAY cell footprint if available
  bool lib_has_footprints = false;
  for (const auto& [ft_str, count] : resizer_->lib_data_->cells_by_footprint) {
    if (isDelayCell(ft_str)) {
      lib_has_footprints = true;
      break;
    }
  }

  bool match = false;
  // Match site, footprint and vt
  if (addMatchingBuffers(buffer_list,
                         hold_buffers,
                         best_vt_index,
                         best_site,
                         lib_has_footprints,
                         true /* match_site */,
                         true /* match_vt */,
                         true /* match_footprint */)) {
    match = true;
    // Match footprint and vt only
  } else if (addMatchingBuffers(buffer_list,
                                hold_buffers,
                                best_vt_index,
                                best_site,
                                lib_has_footprints,
                                false /* match_site */,
                                true /* match_vt */,
                                true /* match_footprint */)) {
    match = true;
    // Match footprint only
  } else if (addMatchingBuffers(buffer_list,
                                hold_buffers,
                                best_vt_index,
                                best_site,
                                lib_has_footprints,
                                false /* match_site */,
                                false /* match_vt */,
                                true /* match_footprint */)) {
    match = true;
    // Relax all
  } else if (addMatchingBuffers(buffer_list,

                                hold_buffers,
                                best_vt_index,
                                best_site,
                                lib_has_footprints,
                                false /* match_site */,
                                false /* match_vt */,
                                false /* match_footprint */)) {
    match = true;
  }

  if (!match) {
    logger_->error(RSZ, 167, "No suitable hold buffers have been found");
  }
}

bool RepairHold::addMatchingBuffers(const sta::LibertyCellSeq& buffer_list,
                                    sta::LibertyCellSeq& hold_buffers,
                                    int best_vt_index,
                                    odb::dbSite* best_site,
                                    bool lib_has_footprints,
                                    bool match_site,
                                    bool match_vt,
                                    bool match_footprint)
{
  bool hold_buffer_found = false;
  for (sta::LibertyCell* buffer : buffer_list) {
    odb::dbMaster* master = db_network_->staToDb(buffer);

    bool site_matches = true;
    if (match_site) {
      site_matches = master->getSite() == best_site;
    }

    bool vt_matches = true;
    if (match_vt) {
      auto vt_type = resizer_->cellVTType(master);
      vt_matches = best_vt_index == -1 || vt_type.vt_index == best_vt_index;
    }

    bool footprint_matches = true;
    if (match_footprint) {
      const std::string& footprint = buffer->footprint();
      footprint_matches = !lib_has_footprints || isDelayCell(footprint);
    }

    if (site_matches && vt_matches && footprint_matches) {
      hold_buffers.emplace_back(buffer);
      debugPrint(logger_,
                 RSZ,
                 "resizer",
                 1,
                 "{} added to hold buffer",
                 buffer->name());
      hold_buffer_found = true;
    }
  }

  return hold_buffer_found;
}

float RepairHold::bufferHoldDelay(sta::LibertyCell* buffer)
{
  sta::Delay delays[sta::RiseFall::index_count];
  bufferHoldDelays(buffer, delays);
  return min(delays[sta::RiseFall::riseIndex()],
             delays[sta::RiseFall::fallIndex()]);
}

// Min self delay across corners; buffer -> buffer
void RepairHold::bufferHoldDelays(sta::LibertyCell* buffer,
                                  // Return values.
                                  sta::Delay delays[sta::RiseFall::index_count])
{
  sta::LibertyPort *input, *output;
  buffer->bufferPorts(input, output);

  for (int rf_index : sta::RiseFall::rangeIndex()) {
    delays[rf_index] = sta::MinMax::min()->initValue();
  }
  for (sta::Scene* corner : sta_->scenes()) {
    const sta::LibertyPort* corner_port
        = static_cast<const sta::LibertyPort*>(input)->scenePort(
            corner->libertyIndex(max_));

    const float load_cap = corner_port->capacitance();
    sta::ArcDelay gate_delays[sta::RiseFall::index_count];
    sta::Slew slews[sta::RiseFall::index_count];
    resizer_->gateDelays(output, load_cap, corner, max_, gate_delays, slews);
    for (int rf_index : sta::RiseFall::rangeIndex()) {
      delays[rf_index] = min(delays[rf_index], gate_delays[rf_index]);
    }
  }
}

bool RepairHold::repairHold(sta::VertexSeq& ends,
                            sta::LibertyCell* buffer_cell,
                            const double setup_margin,
                            const double hold_margin,
                            const bool allow_setup_violations,
                            const int max_buffer_count,
                            const int max_passes,
                            const int max_iterations,
                            const bool verbose)
{
  bool repaired = false;
  // Find endpoints with hold violations.
  sta::VertexSeq hold_failures;
  sta::Slack worst_slack;
  findHoldViolations(ends, hold_margin, worst_slack, hold_failures);
  inserted_buffer_count_ = 0;
  resize_count_ = 0;
  print_interval_ = printInterval(search_->endpoints().size());
  if (!hold_failures.empty()) {
    logger_->info(RSZ,
                  46,
                  "Found {} endpoints with hold violations.",
                  hold_failures.size());
    warnInputLatencyHold(hold_failures);
    bool progress = true;
    printProgress(0, true, false);
    int pass = 1;
    while (worst_slack < hold_margin && progress && !resizer_->overMaxArea()
           && inserted_buffer_count_ <= max_buffer_count && pass <= max_passes
           && (max_iterations < 0 || pass <= max_iterations)) {
      if (verbose || pass == 1) {
        printProgress(pass, false, false);
      }
      debugPrint(logger_,
                 RSZ,
                 "repair_hold",
                 1,
                 "pass {} hold slack {} setup slack {}",
                 pass,
                 delayAsString(worst_slack, 3, sta_),
                 delayAsString(sta_->worstSlack(max_), 3, sta_));
      int hold_buffer_count_before = inserted_buffer_count_;
      repairHoldPass(hold_failures,
                     buffer_cell,
                     setup_margin,
                     hold_margin,
                     allow_setup_violations,
                     max_buffer_count,
                     verbose,
                     pass);
      debugPrint(logger_,
                 RSZ,
                 "repair_hold",
                 1,
                 "inserted {}",
                 inserted_buffer_count_ - hold_buffer_count_before);
      sta_->findRequireds();
      findHoldViolations(ends, hold_margin, worst_slack, hold_failures);
      progress = inserted_buffer_count_ > hold_buffer_count_before;
    }
    printProgress(pass, true, true);
    if (hold_margin == 0.0 && sta::fuzzyLess(worst_slack, 0.0)) {
      logger_->warn(RSZ, 66, "Unable to repair all hold violations.");
    } else if (sta::fuzzyLess(worst_slack, hold_margin)) {
      logger_->warn(RSZ, 64, "Unable to repair all hold checks within margin.");
    }

    if (resize_count_ > 0) {
      logger_->info(RSZ, 132, "Resized {} instances.", resize_count_);
    }
    if (inserted_buffer_count_ > 0) {
      repaired = true;
      logger_->info(
          RSZ, 32, "Inserted {} hold buffers.", inserted_buffer_count_);
    }
    if (inserted_buffer_count_ > max_buffer_count) {
      logger_->error(RSZ, 60, "Max buffer count reached.");
    }
    if (resizer_->overMaxArea()) {
      logger_->error(RSZ, 50, "Max utilization reached.");
    }
  } else {
    repaired = false;
    logger_->info(RSZ, 33, "No hold violations found.");
  }
  logger_->metric("design__instance__count__hold_buffer",
                  inserted_buffer_count_);

  return repaired;
}

int RepairHold::printInterval(const size_t endpoint_count)
{
  const int interval = static_cast<int>(
      std::min<size_t>(endpoint_count / 1000, max_print_interval_ / 10) * 10);
  return std::clamp(interval, min_print_interval_, max_print_interval_);
}

sta::Slack RepairHold::holdSlack(sta::Vertex* end) const
{
  if (resizer_->pathGroup().empty()) {
    return sta_->slack(end, min_);
  }
  // A worse hold path of another group at the same endpoint is not this
  // repair's to fix, and would keep the endpoint failing once its group
  // path is met. An endpoint with no path in the group has none to fix.
  return PathGroupFilter(resizer_).groupSlack(end, min_).value_or(sta::INF);
}

void RepairHold::findHoldViolations(sta::VertexSeq& ends,
                                    const double hold_margin,
                                    // Return values.
                                    sta::Slack& worst_slack,
                                    sta::VertexSeq& hold_violations)
{
  worst_slack = sta::INF;
  hold_violations.clear();
  debugPrint(logger_, RSZ, "repair_hold", 3, "Hold violations");
  for (sta::Vertex* end : ends) {
    const sta::Slack slack = holdSlack(end);
    // Skip endpoints that lie on the clock network so we do not try to fix
    // hold on the clock tree itself.  isClock() reports any pin in a clock
    // network's combinational fanout, which incorrectly includes register
    // data (D) pins that sample a signal sourced from a clock (e.g. a clock
    // used as data crossing into a different sampling-clock domain).  Such
    // register data pins are genuine hold endpoints: they carry a timing
    // check (hasChecks()).  Only exclude clock pins that are NOT data check
    // endpoints, so real cross-clock-domain hold violations are not silently
    // skipped.  See OpenROAD issue #8075.
    const bool clk_tree_endpoint
        = sta_->isClock(end->pin(), sta_->cmdMode()) && !end->hasChecks();
    if (!clk_tree_endpoint && slack < hold_margin) {
      debugPrint(logger_,
                 RSZ,
                 "repair_hold",
                 3,
                 " {} hold_slack={} setup_slack={}",
                 end->name(sdc_network_),
                 delayAsString(slack, sta_),
                 delayAsString(sta_->slack(end, max_), sta_));
      worst_slack = std::min(slack, worst_slack);
      hold_violations.push_back(end);
    }
  }
}

namespace {

// The worst-slack path end of one path at its endpoint.
class PathEndOfPath final : public sta::PathEndVisitor
{
 public:
  PathEndOfPath(const sta::Path* path, const sta::StaState* sta)
      : path_(path), sta_(sta)
  {
  }
  sta::PathEndVisitor* copy() const override
  {
    return new PathEndOfPath(path_, sta_);
  }
  void visit(sta::PathEnd* path_end) override
  {
    if (path_end->path() == path_) {
      const sta::Slack slack = path_end->slack(sta_);
      if (path_end_ == nullptr || slack < slack_) {
        path_end_.reset(path_end->copy());
        slack_ = slack;
      }
    }
  }
  const sta::PathEnd* pathEnd() const { return path_end_.get(); }

 private:
  const sta::Path* path_;
  const sta::StaState* sta_;
  std::unique_ptr<sta::PathEnd> path_end_;
  sta::Slack slack_ = 0.0;
};

}  // namespace

void RepairHold::warnInputLatencyHold(const sta::VertexSeq& hold_failures) const
{
  // An input path counts when its hold violation is at least this fraction
  // of the capture clock latency the I/O constraints leave out.
  constexpr float kMinViolationFraction = 0.25;
  // Below this fraction of the clock period the latency is too small to
  // matter.
  constexpr float kMinLatencyPeriodFraction = 0.05;
  constexpr int kMinInputEndpoints = 10;
  constexpr int kMinInputPercent = 25;

  const PathGroupFilter path_group_filter(resizer_);
  int input_count = 0;
  sta::Delay worst_latency = 0.0;
  for (sta::Vertex* end : hold_failures) {
    const sta::Path* path = path_group_filter.findWorstSlackPath(end, min_);
    if (path == nullptr || network_->isTopLevelPort(end->pin())) {
      continue;
    }
    const sta::PathExpanded expanded(path, sta_);
    const sta::Path* start = expanded.startPath();
    if (start == nullptr || !network_->isTopLevelPort(start->pin(sta_))) {
      continue;
    }
    PathEndOfPath visitor(path, sta_);
    search_->visitPathEnds()->visitPathEnds(end, &visitor);
    const sta::PathEnd* path_end = visitor.pathEnd();
    if (path_end == nullptr || !path_end->isCheck()
        || path_end->targetClk(sta_) == nullptr) {
      continue;
    }
    // Capture clock latency at the register that the launch side, as the
    // constraints model it, does not have.
    const sta::Delay latency = path_end->targetClkDelay(sta_)
                               - path_end->sourceClkInsertionDelay(sta_)
                               - path_end->sourceClkLatency(sta_);
    const float period = path_end->targetClk(sta_)->period();
    if (latency >= period * kMinLatencyPeriodFraction
        && -path_end->slack(sta_) >= latency * kMinViolationFraction) {
      input_count++;
      worst_latency = std::max(worst_latency, latency);
    }
  }
  const int failure_count = hold_failures.size();
  if (input_count >= kMinInputEndpoints
      && input_count * 100 >= failure_count * kMinInputPercent) {
    logger_->warn(RSZ,
                  3285,
                  "{} of {} hold violations are on input paths whose clock "
                  "arrives up to {}{} later than the constraints assume, hold "
                  "buffers are not the fix. See the RSZ-3285 documentation.",
                  input_count,
                  failure_count,
                  units_->timeUnit()->asString(worst_latency),
                  units_->timeUnit()->scaleAbbrevSuffix());
  }
}

void RepairHold::repairHoldPass(sta::VertexSeq& hold_failures,
                                sta::LibertyCell* buffer_cell,
                                const double setup_margin,
                                const double hold_margin,
                                const bool allow_setup_violations,
                                const int max_buffer_count,
                                bool verbose,
                                int& pass)
{
  estimate_parasitics_->updateParasitics();
  // Under -path_group each slack is a path query, so read it once per
  // endpoint rather than on every comparison.
  std::unordered_map<sta::Vertex*, sta::Slack> end_slacks;
  end_slacks.reserve(hold_failures.size());
  for (sta::Vertex* end : hold_failures) {
    end_slacks[end] = holdSlack(end);
  }
  sta::sort(hold_failures, [&](sta::Vertex* end1, sta::Vertex* end2) {
    return end_slacks.at(end1) < end_slacks.at(end2);
  });
  for (sta::Vertex* end_vertex : hold_failures) {
    if (verbose) {
      printProgress(pass, false, false);
    }

    repairEndHold(end_vertex,
                  buffer_cell,
                  setup_margin,
                  hold_margin,
                  allow_setup_violations);
    pass++;
    if (inserted_buffer_count_ > max_buffer_count) {
      break;
    }
  }
}

class RepairHoldPredicate : public sta::SearchPred1
{
 public:
  RepairHoldPredicate(sta::StaState* sta) : sta::SearchPred1(sta) {}

  bool searchThru(sta::Edge* edge, const sta::Mode* mode) const override
  {
    const sta::TimingRole* role = edge->role();
    return sta::SearchPred1::searchThru(edge, mode)
           && role != sta::TimingRole::latchDtoQ();
  }
};

bool RepairHold::isClockTreeDriver(const sta::Pin* drvr_pin)
{
  if (!sta_->isClock(drvr_pin, sta_->cmdMode())) {
    return false;
  }
  if (!clk_tree_pins_valid_) {
    findClockTreePins();
  }
  return clk_tree_pins_.contains(drvr_pin);
}

// Walk backward from every clock sink in the clock network (register or
// timing-check clock pins and clock output ports) through clock-network
// fanin.  The pins reached form the clock tree proper.  Clock-network pins
// that only feed data pins (clock used as data) are not included.
void RepairHold::findClockTreePins()
{
  clk_tree_pins_.clear();
  const sta::Mode* mode = sta_->cmdMode();
  sta_->ensureClkNetwork(mode);
  sta::ClkNetwork* clk_network = mode->clkNetwork();
  std::vector<const sta::Pin*> queue;
  for (const sta::Clock* clk : mode->sdc()->clocks()) {
    const sta::PinSet* clk_pins = clk_network->pins(clk);
    if (clk_pins == nullptr) {
      continue;
    }
    for (const sta::Pin* pin : *clk_pins) {
      const bool clk_sink = network_->isRegClkPin(pin)
                            || network_->isCheckClk(pin)
                            || (network_->isTopLevelPort(pin)
                                && network_->direction(pin)->isAnyOutput());
      if (clk_sink && clk_tree_pins_.insert(pin).second) {
        queue.push_back(pin);
      }
    }
  }
  while (!queue.empty()) {
    const sta::Pin* pin = queue.back();
    queue.pop_back();
    sta::Vertex* vertex;
    sta::Vertex* bidir_drvr_vertex;
    graph_->pinVertices(pin, vertex, bidir_drvr_vertex);
    for (sta::Vertex* to_vertex : {vertex, bidir_drvr_vertex}) {
      if (to_vertex == nullptr) {
        continue;
      }
      sta::VertexInEdgeIterator edge_iter(to_vertex, graph_);
      while (edge_iter.hasNext()) {
        sta::Edge* edge = edge_iter.next();
        if (edge->role()->isTimingCheck()) {
          continue;
        }
        const sta::Pin* from_pin = edge->from(graph_)->pin();
        if (clk_network->isClock(from_pin)
            && clk_tree_pins_.insert(from_pin).second) {
          queue.push_back(from_pin);
        }
      }
    }
  }
  clk_tree_pins_valid_ = true;
  debugPrint(logger_,
             RSZ,
             "repair_hold",
             2,
             "found {} clock tree pins",
             clk_tree_pins_.size());
}

void RepairHold::repairEndHold(sta::Vertex* end_vertex,
                               sta::LibertyCell* buffer_cell,
                               const double setup_margin,
                               const double hold_margin,
                               const bool allow_setup_violations)
{
  // The endpoint is here because the group's hold slack violates, which its
  // worst hold path need not belong to. Repair the group's own path so the
  // buffers land on what was asked for.
  const PathGroupFilter path_group_filter(resizer_);
  sta::Path* end_path = path_group_filter.findWorstSlackPath(end_vertex, min_);
  if (end_path) {
    sta::Mode* mode = end_path->mode(sta_);
    debugPrint(logger_,
               RSZ,
               "repair_hold",
               3,
               "repair end {} hold_slack={} setup_slack={}",
               end_vertex->name(network_),
               delayAsString(end_path->slack(sta_), sta_),
               delayAsString(sta_->slack(end_vertex, max_), sta_));
    // Under -path_group a load's own hold slack also counts other groups'
    // paths, so it neither decides where a buffer goes nor how much delay
    // it must add: only the group's path at this endpoint does, until it is
    // met. Other failing loads still share the buffer, setup checked.
    const bool group_only = path_group_filter.enabled();
    sta::Slack group_hold_slack = end_path->slack(sta_);
    sta::PathExpanded expanded(end_path, sta_);
    RepairHoldPredicate pred(sta_);
    const int path_length = expanded.size();
    if (path_length > 1) {
      sta::VertexSeq path_vertices;
      // Inserting bufferes invalidates the paths so copy out the vertices
      // in the path.
      for (int i = expanded.startIndex(); i < path_length; i++) {
        path_vertices.push_back(expanded.path(i)->vertex(sta_));
      }
      // Stop one short of the end so we can get the load.
      for (int i = 0; i < path_vertices.size() - 1; i++) {
        sta::Vertex* path_vertex = path_vertices[i];
        sta::Pin* path_pin = path_vertex->pin();

        if (group_only && !(group_hold_slack < hold_margin)) {
          break;
        }
        // Hold paths that start at a clock source (clock used as data)
        // run through clock-network drivers.  Only buffer on the data
        // side so the clock latency of other sinks is not changed.
        if (path_vertex->isDriver(network_) && resizer_->okToBufferNet(path_pin)
            && !isClockTreeDriver(path_pin)) {
          sta::PinSeq load_pins;
          Slacks slacks;
          mergeInit(slacks);
          bool loads_have_out_port = false;
          sta::VertexOutEdgeIterator edge_iter(path_vertex, graph_);
          while (edge_iter.hasNext()) {
            sta::Edge* edge = edge_iter.next();
            sta::Vertex* fanout = edge->to(graph_);
            if (pred.searchTo(fanout, mode) && pred.searchThru(edge, mode)) {
              sta::Slack fanout_hold_slack = sta_->slack(fanout, min_);
              sta::Pin* load_pin = fanout->pin();
              if (load_pin == nullptr) {
                continue;
              }
              if (!network_->direction(load_pin)->isAnyInput()
                  && !network_->isTopLevelPort(load_pin)) {
                continue;
              }
              if (fanout_hold_slack < hold_margin) {
                load_pins.push_back(load_pin);
                Slacks fanout_slacks;
                sta_->slacks(fanout, fanout_slacks);
                if (group_only) {
                  // The buffer delays both transitions by what the group
                  // needs; setup still answers for every path.
                  fanout_slacks[rise_index_][min_index_] = group_hold_slack;
                  fanout_slacks[fall_index_][min_index_] = group_hold_slack;
                }
                mergeInto(fanout_slacks, slacks);
                if (network_->direction(load_pin)->isAnyOutput()
                    && network_->isTopLevelPort(load_pin)) {
                  loads_have_out_port = true;
                }
              }
            }
          }
          if (!load_pins.empty()) {
            debugPrint(logger_,
                       RSZ,
                       "repair_hold",
                       3,
                       " {} hold_slack={}/{} setup_slack={}/{} fanouts={}",
                       path_vertex->name(network_),
                       delayAsString(slacks[rise_index_][min_index_], sta_),
                       delayAsString(slacks[fall_index_][min_index_], sta_),
                       delayAsString(slacks[rise_index_][max_index_], sta_),
                       delayAsString(slacks[fall_index_][max_index_], sta_),
                       load_pins.size());
            sta::Scene* corner = sta_->cmdScene();
            // Compute load cap as the sum of the pin capacitances that the
            // inserted hold buffer will drive. Using loadCap on the driver pin
            // would include the full original-net parasitics which are absent
            // on the post-split net, causing the guard below to over-reject
            // valid insertions.
            float load_cap = 0.0;
            for (const sta::Pin* load_pin : load_pins) {
              sta::LibertyPort* load_port = network_->libertyPort(load_pin);
              if (load_port) {
                load_cap += load_port->capacitance();
              }
            }
            sta::ArcDelay buffer_delays[sta::RiseFall::index_count];
            sta::Slew buffer_slews[sta::RiseFall::index_count];
            resizer_->bufferDelays(buffer_cell,
                                   load_cap,
                                   corner,
                                   max_,
                                   buffer_delays,
                                   buffer_slews);
            // setup_slack > -hold_slack
            if (allow_setup_violations
                || (slacks[rise_index_][max_index_] - setup_margin
                        > -(slacks[rise_index_][min_index_] - hold_margin)
                    && slacks[fall_index_][max_index_] - setup_margin
                           > -(slacks[fall_index_][min_index_] - hold_margin)
                    // enough slack to insert the buffer
                    // setup_slack > buffer_delay
                    && (slacks[rise_index_][max_index_] - setup_margin)
                           > buffer_delays[rise_index_]
                    && (slacks[fall_index_][max_index_] - setup_margin)
                           > buffer_delays[fall_index_])) {
              sta::Vertex* path_load = path_vertices[i + 1];
              odb::Point path_load_loc
                  = db_network_->location(path_load->pin());
              odb::Point drvr_loc = db_network_->location(path_vertex->pin());
              odb::Point buffer_loc((drvr_loc.x() + path_load_loc.x()) / 2,
                                    (drvr_loc.y() + path_load_loc.y()) / 2);
              // Despite checking for setup slack to insert the bufffer,
              // increased slews downstream can increase delays and
              // reduce setup slack in ways that are too expensive to
              // predict. Open a journal so a failed hold fix can be
              // rolled back via journalRestore().
              resizer_->journalBegin();
              sta::Slack setup_slack_before = sta_->worstSlack(max_);
              sta::Slew slew_before = sta_->slew(path_vertex,
                                                 sta::RiseFallBoth::riseFall(),
                                                 sta_->scenes(),
                                                 max_);
              const HoldMoveStats move = makeHoldDelay(path_vertex,
                                                       load_pins,
                                                       loads_have_out_port,
                                                       buffer_cell,
                                                       buffer_loc);
              sta::Slew slew_after = sta_->slew(path_vertex,
                                                sta::RiseFallBoth::riseFall(),
                                                sta_->scenes(),
                                                max_);
              sta::Slack setup_slack_after = sta_->worstSlack(max_);
              float slew_factor
                  = (slew_before > 0) ? slew_after / slew_before : 1.0;

              if (slew_factor > 1.20
                  || (!allow_setup_violations
                      && sta::fuzzyLess(setup_slack_after, setup_slack_before)
                      && setup_slack_after < setup_margin)) {
                resizer_->journalRestore();
              } else {
                resizer_->journalEnd();
                inserted_buffer_count_ += move.buffers;
                resize_count_ += move.resizes;
                if (group_only) {
                  group_hold_slack = holdSlack(end_vertex);
                }
              }
            }
          }
        }
      }
    }
  }
}

void RepairHold::mergeInit(Slacks& slacks)
{
  slacks[rise_index_][min_index_] = sta::INF;
  slacks[fall_index_][min_index_] = sta::INF;
  slacks[rise_index_][max_index_] = sta::INF;
  slacks[fall_index_][max_index_] = sta::INF;
}

void RepairHold::mergeInto(Slacks& from, Slacks& result)
{
  result[rise_index_][min_index_]
      = min(result[rise_index_][min_index_], from[rise_index_][min_index_]);
  result[fall_index_][min_index_]
      = min(result[fall_index_][min_index_], from[fall_index_][min_index_]);
  result[rise_index_][max_index_]
      = min(result[rise_index_][max_index_], from[rise_index_][max_index_]);
  result[fall_index_][max_index_]
      = min(result[fall_index_][max_index_], from[fall_index_][max_index_]);
}

RepairHold::HoldMoveStats RepairHold::makeHoldDelay(
    sta::Vertex* drvr,
    sta::PinSeq& load_pins,
    bool loads_have_out_port,  // top level port
    sta::LibertyCell* buffer_cell,
    const odb::Point& loc)
{
  HoldMoveStats stats;
  sta::Instance* buffer = nullptr;
  sta::Pin* buffer_out_pin = nullptr;

  // New insert buffer behavior
  sta::Pin* drvr_pin = drvr->pin();
  odb::dbNet* drvr_dbnet = db_network_->findFlatDbNet(drvr_pin);

  sta::Net* drvr_net = db_network_->dbToSta(drvr_dbnet);

  // PinSeq -> PinSet
  sta::PinSet load_pins_set(network_);
  for (const sta::Pin* load_pin : load_pins) {
    if (load_pin != nullptr) {
      if (resizer_->dontTouch(load_pin)) {
        continue;
      }
      load_pins_set.insert(const_cast<sta::Pin*>(load_pin));
    }
  }
  if (load_pins_set.empty()) {
    return stats;
  }

  buffer = resizer_->insertBufferBeforeLoads(
      drvr_net, &load_pins_set, buffer_cell, &loc, "hold");
  if (buffer == nullptr) {
    std::string drvr_pin_name = db_network_->pathName(drvr_pin);
    logger_->error(RSZ,
                   3009,
                   "insert_buffer failed on drvr_pin '{}'.",
                   drvr_pin_name.empty() ? "<unknown>" : drvr_pin_name);
    return stats;
  }
  stats.buffers = 1;

  odb::dbInst* new_buffer = db_network_->staToDb(buffer);
  debugPrint(
      logger_, RSZ, "repair_hold", 3, " insert {}", new_buffer->getName());

  buffer_out_pin = db_network_->dbToSta(new_buffer->getFirstOutput());

  // Update RC and delay. Resize if necessary
  sta::Vertex* buffer_out_vertex = graph_->pinDrvrVertex(buffer_out_pin);
  estimate_parasitics_->updateParasitics();
  // Sta::checkMaxSlewCap does not force dcalc update so do it explicitly.
  sta_->findDelays(buffer_out_vertex);
  if (!checkMaxSlewCap(buffer_out_pin)
      && resizer_->resizeToTargetSlew(buffer_out_pin)) {
    estimate_parasitics_->updateParasitics();
    stats.resizes = 1;
  }
  return stats;
}

bool RepairHold::checkMaxSlewCap(const sta::Pin* drvr_pin)
{
  float cap, limit, slack;
  const sta::Scene* corner;
  const sta::RiseFall* tr;
  float slack_limit_ratio;

  sta_->checkCapacitance(
      drvr_pin, sta_->scenes(), max_, cap, limit, slack, tr, corner);
  // checkCapacitance returns sentinel limit=-1E+30 when no
  // limit exists, making slack/limit=-1.0 which falsely fails the threshold
  // check.
  if (corner) {
    slack_limit_ratio = slack / limit;
    if (slack_limit_ratio < hold_slack_limit_ratio_max_) {
      return false;
    }
  }

  sta::Slew slew;
  sta_->checkSlew(
      drvr_pin, sta_->scenes(), max_, false, slew, limit, slack, tr, corner);
  // checkSlew returns sentinel limit=0.0 when no limit exists, avoid
  // divide-by-zero
  if (corner) {
    slack_limit_ratio = slack / limit;
    if (slack_limit_ratio < hold_slack_limit_ratio_max_) {
      return false;
    }
  }

  resizer_->checkLoadSlews(drvr_pin, 0.0, slew, limit, slack, corner);
  slack_limit_ratio = slack / limit;
  return slack_limit_ratio >= hold_slack_limit_ratio_max_;
}

void RepairHold::printProgress(int iteration, bool force, bool end) const
{
  const bool start = iteration == 0;

  if (start) {
    logger_->report(
        "Iteration | Resized | Buffers | Cloned Gates |   Area   |   WNS   "
        "|   TNS   | Endpoint");
    logger_->report("{:->86}", "");
  }

  if (iteration % print_interval_ == 0 || force || end) {
    sta::Slack wns = sta::INF;
    sta::Vertex* worst_vertex = nullptr;
    sta::Slack tns = 0.0;
    const PathGroupFilter path_group_filter(resizer_);
    if (path_group_filter.enabled()) {
      // Report the group being repaired, as the setup progress table does.
      const std::optional<PathGroupFilter::GroupWorst> worst
          = path_group_filter.groupWorst(min_);
      if (worst.has_value()) {
        wns = worst->slack;
        worst_vertex = graph_->pinLoadVertex(worst->endpoint);
      }
      for (const auto& [endpoint_pin, slack] :
           path_group_filter.groupEndpointSlacks(min_, 0.0)) {
        tns = sta::delayAsFloat(tns) + sta::delayAsFloat(slack);
      }
    } else {
      sta_->worstSlack(min_, wns, worst_vertex);
      tns = sta_->totalNegativeSlack(min_);
    }

    std::string itr_field = fmt::format("{}", iteration);
    if (end) {
      itr_field = "final";
    }

    const double design_area = resizer_->computeDesignArea();
    const double area_growth = design_area - initial_design_area_;

    logger_->report(
        "{: >9s} | {: >7d} | {: >7d} | {: >12d} | {: >+7.1f}% | {: >7s} | {: "
        ">7s} | {}",
        itr_field,
        resize_count_,
        inserted_buffer_count_,
        cloned_gate_count_,
        area_growth / initial_design_area_ * 1e2,
        delayAsString(wns, 3, sta_),
        delayAsString(tns, 3, sta_),
        worst_vertex != nullptr ? worst_vertex->name(network_) : "");

    debugPrint(logger_, RSZ, "memory", 1, "RSS = {}", utl::getCurrentRSS());
  }

  if (end) {
    logger_->report("{:->86}", "");
  }
}

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "engine/PathGroupFilter.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "db_sta/dbSta.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/ExceptionPath.hh"
#include "sta/Graph.hh"
#include "sta/GraphClass.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/Path.hh"
#include "sta/PathEnd.hh"
#include "sta/PathGroup.hh"
#include "sta/PocvMode.hh"
#include "sta/PortDirection.hh"
#include "sta/Scene.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Search.hh"
#include "sta/SearchClass.hh"
#include "sta/Sta.hh"
#include "sta/StaState.hh"
#include "sta/StringUtil.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"
#include "sta/VisitPathEnds.hh"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"

namespace rsz {

namespace {

// The "<start>2<end>" names split back into the two ends they describe.
// gated_clock is the exception: OpenSTA groups every clock gating check
// together regardless of where the enable path started.
StartpointKind groupStartpointKind(const PathGroupType type)
{
  switch (type) {
    case PathGroupType::kIn2Reg:
    case PathGroupType::kIn2Out:
      return StartpointKind::kPrimaryInput;
    case PathGroupType::kReg2Reg:
    case PathGroupType::kReg2Out:
      return StartpointKind::kRegister;
    case PathGroupType::kGatedClock:
    case PathGroupType::kUser:
    case PathGroupType::kNone:
      break;
  }
  return StartpointKind::kAny;
}

EndpointKind groupEndpointKind(const PathGroupType type)
{
  switch (type) {
    case PathGroupType::kReg2Out:
    case PathGroupType::kIn2Out:
      return EndpointKind::kPrimaryOutput;
    case PathGroupType::kGatedClock:
      return EndpointKind::kGatedClockEnable;
    case PathGroupType::kReg2Reg:
    case PathGroupType::kIn2Reg:
    case PathGroupType::kUser:
    case PathGroupType::kNone:
      break;
  }
  return EndpointKind::kRegister;
}

bool groupStartsAtInput(const PathGroupType type)
{
  return groupStartpointKind(type) == StartpointKind::kPrimaryInput;
}

// Labels for the "path_group" debug channel.
const char* endpointKindName(const EndpointKind kind)
{
  switch (kind) {
    case EndpointKind::kRegister:
      return "register";
    case EndpointKind::kPrimaryOutput:
      return "primary_output";
    case EndpointKind::kGatedClockEnable:
      return "gated_clock_enable";
  }
  return "?";
}

// The name OpenSTA knows the group by.  Only gated_clock differs: it has a
// built-in group, so there is never a group_path to make for it.
std::string_view staPathGroupName(const PathGroupType type)
{
  switch (type) {
    case PathGroupType::kReg2Reg:
      return "reg2reg";
    case PathGroupType::kIn2Reg:
      return "in2reg";
    case PathGroupType::kReg2Out:
      return "reg2out";
    case PathGroupType::kIn2Out:
      return "in2out";
    case PathGroupType::kGatedClock:
      return sta::PathGroups::gatedClkGroupName();
    case PathGroupType::kUser:
    case PathGroupType::kNone:
      break;
  }
  return "";
}

// Top level port pins on one side.  Mirrors all_inputs -no_clocks /
// all_outputs.  Caller owns the set.
sta::PinSet* primaryPins(Resizer* resizer, const bool inputs)
{
  sta::dbSta* sta = resizer->sta();
  sta::Network* network = resizer->network();
  auto* pins = new sta::PinSet(network);
  sta::Instance* top = network->topInstance();
  if (top != nullptr) {
    std::unique_ptr<sta::InstancePinIterator> pin_iter(
        network->pinIterator(top));
    if (pin_iter != nullptr) {
      while (pin_iter->hasNext()) {
        const sta::Pin* pin = pin_iter->next();
        const sta::PortDirection* direction = network->direction(pin);
        if (inputs) {
          if (direction->isAnyInput() && !sta->isClockSrc(pin, sta->cmdSdc())) {
            pins->insert(pin);
          }
        } else if (direction->isAnyOutput()) {
          pins->insert(pin);
        }
      }
    }
  }
  return pins;
}

// Register/latch data or clock pins.  Mirrors all_registers -data_pins /
// -clock_pins.  Caller owns the set.
sta::PinSet* registerPins(Resizer* resizer, const bool data_pins)
{
  sta::dbSta* sta = resizer->sta();
  sta::Mode* mode = sta->cmdMode();
  sta::PinSet pins
      = data_pins ? sta->findRegisterDataPins(/*clks=*/nullptr,
                                              sta::RiseFallBoth::riseFall(),
                                              /*registers=*/true,
                                              /*latches=*/true,
                                              mode)
                  : sta->findRegisterClkPins(/*clks=*/nullptr,
                                             sta::RiseFallBoth::riseFall(),
                                             /*registers=*/true,
                                             /*latches=*/true,
                                             mode);
  return new sta::PinSet(std::move(pins));
}

// Makes the group_path that matches `type`, unless the design has nothing on
// one of its two sides.
void makePathGroup(Resizer* resizer,
                   const std::string& name,
                   const PathGroupType type)
{
  const EndpointKind endpoint_kind = groupEndpointKind(type);
  if (endpoint_kind == EndpointKind::kGatedClockEnable) {
    // OpenSTA finds clock gating check ends itself rather than naming them
    // by pin, so no group_path can express them and none is needed.
    return;
  }

  sta::dbSta* sta = resizer->sta();
  sta::Sdc* sdc = sta->cmdSdc();
  sta::PinSet* from_pins = groupStartsAtInput(type)
                               ? primaryPins(resizer, /*inputs=*/true)
                               : registerPins(resizer, /*data_pins=*/false);
  sta::PinSet* to_pins = endpoint_kind == EndpointKind::kPrimaryOutput
                             ? primaryPins(resizer, /*inputs=*/false)
                             : registerPins(resizer, /*data_pins=*/true);
  if (from_pins->empty() || to_pins->empty()) {
    // No path can belong to the group.  repair_timing still honors the
    // restriction; it simply finds nothing to repair.
    delete from_pins;
    delete to_pins;
    return;
  }

  sta::ExceptionFrom* from
      = sta->makeExceptionFrom(from_pins,
                               /*from_clks=*/nullptr,
                               /*from_insts=*/nullptr,
                               sta::RiseFallBoth::riseFall(),
                               sdc);
  sta::ExceptionTo* to = sta->makeExceptionTo(to_pins,
                                              /*to_clks=*/nullptr,
                                              /*to_insts=*/nullptr,
                                              sta::RiseFallBoth::riseFall(),
                                              sta::RiseFallBoth::riseFall(),
                                              sdc);
  sta->makeGroupPath(
      name, /*is_default=*/false, from, /*thrus=*/nullptr, to, "", sdc);
  resizer->logger()->info(utl::RSZ, 228, "Created path group '{}'.", name);
}

constexpr size_t kScanBlocksPerWorker = 4;

// Conservative lower bound on every constrained PathEnd slack at `vertex` for
// `min_max` across `scenes` in PocvMode::scalar, read from cached
// arrival/required times.  RequiredCmp::requiredSet() retains the first
// required time within fuzzyEqual's 1e-6 relative (1e-15 absolute) tolerance,
// so a tighter required time on another PathEnd can produce a smaller slack
// when arrival ~= required; subtract 2e-6 * max(|required|, |arrival|) + 2e-15
// to cover that gap and float32 rounding.  Callers disable this prune outside
// PocvMode::scalar, where RSS variance combination breaks monotonicity.
sta::Slack vertexMinSlack(sta::Vertex* vertex,
                          const sta::MinMax* min_max,
                          const sta::SceneSet& scenes,
                          const sta::Sta* sta)
{
  sta::Slack min_slack = sta::MinMax::min()->initValue();
  sta::VertexPathIterator path_iter(vertex, sta);
  while (path_iter.hasNext()) {
    const sta::Path* path = path_iter.next();
    if (path->minMax(sta) != min_max || !scenes.contains(path->scene(sta))) {
      continue;
    }
    const sta::Slack slack = path->slack(sta);
    if (sta::delayIsInitValue(slack, sta::MinMax::min())) {
      continue;
    }
    const float req = std::abs(sta::delayAsFloat(path->required()));
    const float arr = std::abs(sta::delayAsFloat(path->arrival()));
    const float scale = std::max(req, arr);
    const sta::Slack lower = scale < sta::INF
                                 ? sta::Slack(sta::delayAsFloat(slack)
                                              - (2.0e-6f * scale + 2.0e-15f))
                                 : slack;
    if (sta::delayLess(lower, min_slack, sta)) {
      min_slack = lower;
    }
  }
  return min_slack;
}

// Read-only visitor for the worst PathEnd in `group_name` at a single endpoint
// vertex, avoiding Search::findPathEnds() mutation and PathGroup lock traffic.
class GroupEndVisitor final : public sta::PathEndVisitor
{
 public:
  GroupEndVisitor(const std::string_view group_name,
                  const sta::Slack slack_max,
                  const sta::StaState* sta)
      : group_name_(group_name),
        slack_max_(slack_max),
        sta_(sta),
        less_(/*cmp_slack=*/true, sta)
  {
  }

  void reset(const sta::Slack slack_max)
  {
    slack_max_ = slack_max;
    best_end_.reset();
    best_slack_ = sta::MinMax::min()->initValue();
  }

  sta::PathEndVisitor* copy() const override
  {
    return new GroupEndVisitor(group_name_, slack_max_, sta_);
  }

  void visit(sta::PathEnd* path_end) override
  {
    if (path_end->isUnconstrained()) {
      return;
    }
    if (path_end->isCheck() || path_end->isLatchCheck()) {
      const sta::TimingRole* check_role = path_end->checkRole(sta_);
      if ((check_role == sta::TimingRole::recovery()
           || check_role == sta::TimingRole::removal())
          && sta_->search()->groupPathsTo(path_end).empty()) {
        return;
      }
    }
    if (!sta::PathGroups::inPathGroupNamed(path_end, group_name_, sta_)) {
      return;
    }
    // PathEndLatchCheck overrides requiredTime() via Latches::latchRequired()
    // without overriding requiredTimeNoCrpr(), so slackNoCrpr() is not a valid
    // lower bound on its true slack.
    if (!path_end->isLatchCheck()) {
      const sta::Slack slack_no_crpr = path_end->slackNoCrpr(sta_);
      if (sta::delayIsInitValue(slack_no_crpr, sta::MinMax::min())
          || !sta::delayLessEqual(slack_no_crpr, slack_max_, sta_)) {
        return;
      }
      if (best_end_ != nullptr
          && !sta::delayLessEqual(slack_no_crpr, best_slack_, sta_)) {
        return;
      }
    }
    const sta::Slack slack = path_end->slack(sta_);
    if (sta::delayIsInitValue(slack, sta::MinMax::min())
        || !sta::delayLessEqual(slack, slack_max_, sta_)) {
      return;
    }
    if (best_end_ == nullptr
        || (sta::delayLessEqual(slack, best_slack_, sta_)
            && less_(path_end, best_end_.get()))) {
      best_end_.reset(path_end->copy());
      best_slack_ = slack;
    }
  }

  std::optional<PathGroupFilter::GroupEndpointEnd> result(
      sta::Vertex* vertex) const
  {
    if (best_end_ == nullptr) {
      return std::nullopt;
    }
    return PathGroupFilter::GroupEndpointEnd{
        .vertex = vertex,
        .pin = vertex->pin(),
        .slack = best_slack_,
        .path = best_end_->path(),
    };
  }

 private:
  std::string_view group_name_;
  sta::Slack slack_max_;
  const sta::StaState* sta_;
  sta::PathEndLess less_;
  std::unique_ptr<sta::PathEnd> best_end_;
  sta::Slack best_slack_ = sta::MinMax::min()->initValue();
};

}  // namespace

const std::vector<std::string_view>& pathGroupNames()
{
  static const std::vector<std::string_view> names{
      "reg2reg", "in2reg", "reg2out", "in2out", "gated_clock"};
  return names;
}

PathGroupType findPathGroupType(const std::string_view name)
{
  if (name == "reg2reg") {
    return PathGroupType::kReg2Reg;
  }
  if (name == "in2reg") {
    return PathGroupType::kIn2Reg;
  }
  if (name == "reg2out") {
    return PathGroupType::kReg2Out;
  }
  if (name == "in2out") {
    return PathGroupType::kIn2Out;
  }
  if (name == "gated_clock") {
    return PathGroupType::kGatedClock;
  }
  return PathGroupType::kNone;
}

std::string resolvePathGroupName(Resizer* resizer, const char* name)
{
  std::string group_name = name != nullptr ? name : "";
  const PathGroupType type = findPathGroupType(group_name);
  sta::dbSta* sta = resizer->sta();
  if (type == PathGroupType::kNone && !group_name.empty()
      && sta->isPathGroupName(group_name, sta->cmdSdc())) {
    // A group the SDC defines: OpenSTA decides which paths are in it.
    return group_name;
  }
  if (type == PathGroupType::kNone) {
    std::string valid;
    for (const std::string_view path_group_name : pathGroupNames()) {
      if (!valid.empty()) {
        valid += ", ";
      }
      valid += path_group_name;
    }
    resizer->logger()->warn(utl::RSZ,
                            227,
                            "Unknown -path_group '{}'. Valid path groups are "
                            "{} or a group the SDC defines with group_path. "
                            "Timing optimization is not restricted to a path "
                            "group.",
                            group_name,
                            valid);
    return "";
  }

  if (!sta->isPathGroupName(staPathGroupName(type), sta->cmdSdc())) {
    makePathGroup(resizer, group_name, type);
  }
  return group_name;
}

PathGroupFilter::PathGroupFilter(Resizer* resizer)
    : sta_(resizer->sta()),
      network_(resizer->network()),
      sdc_(resizer->sta()->cmdSdc()),
      logger_(resizer->logger()),
      type_(findPathGroupType(resizer->pathGroup())),
      name_(resizer->pathGroup())
{
  if (type_ == PathGroupType::kNone && !name_.empty()
      && sta_->isPathGroupName(name_, sdc_)) {
    type_ = PathGroupType::kUser;
  }
  if (enabled()) {
    // Endpoint classification asks whether pins are on the clock network.
    sta_->ensureClkNetwork(sta_->cmdMode());
  }
}

bool PathGroupFilter::isPrimaryInput(const sta::Pin* pin) const
{
  return network_->isTopLevelPort(pin)
         && network_->direction(pin)->isAnyInput();
}

bool PathGroupFilter::isPrimaryOutput(const sta::Pin* pin) const
{
  return network_->isTopLevelPort(pin)
         && network_->direction(pin)->isAnyOutput();
}

// A clock gating check ends at the enable input of a gate whose output drives
// the clock network.  OpenSTA reports those under its own "gated clock" group,
// so they must not count as register endpoints.
bool PathGroupFilter::isGatedClockEnable(const sta::Vertex* vertex) const
{
  const sta::Pin* pin = vertex->pin();
  const sta::Mode* mode = sta_->cmdMode();
  if (sta_->isClock(pin, mode)) {
    // On the clock network, so this is the gate's clock side, not enable.
    return false;
  }
  const sta::Instance* inst = network_->instance(pin);
  if (inst == nullptr || inst == network_->topInstance()) {
    return false;
  }
  std::unique_ptr<sta::InstancePinIterator> pin_iter(
      network_->pinIterator(inst));
  while (pin_iter->hasNext()) {
    const sta::Pin* inst_pin = pin_iter->next();
    if (network_->direction(inst_pin)->isAnyOutput()
        && sta_->isClock(inst_pin, mode)) {
      return true;
    }
  }
  return false;
}

EndpointKind PathGroupFilter::endpointKind(const sta::Vertex* endpoint) const
{
  const sta::Pin* pin = endpoint->pin();
  if (isPrimaryOutput(pin)) {
    return EndpointKind::kPrimaryOutput;
  }
  if (isGatedClockEnable(endpoint)) {
    return EndpointKind::kGatedClockEnable;
  }
  return EndpointKind::kRegister;
}

bool PathGroupFilter::endpointInGroup(sta::Vertex* endpoint,
                                      const sta::MinMax* min_max) const
{
  if (!enabled()) {
    return true;
  }
  if (endpoint == nullptr) {
    return false;
  }
  // Structural: a primary output ends *2out, a clock gate enable ends
  // gated_clock, a register/latch data pin ends *2reg.
  const EndpointKind kind = endpointKind(endpoint);
  if (type_ != PathGroupType::kUser && kind != groupEndpointKind(type_)) {
    debugPrint(logger_,
               utl::RSZ,
               "path_group",
               2,
               "{} rejected from {}: endpoint is {}",
               network_->pathName(endpoint->pin()),
               groupName(),
               endpointKindName(kind));
    return false;
  }
  // The kind above cannot tell reg2reg from in2reg (nor reg2out from
  // in2out): those share endpoints and differ only in where the path started.
  // Ask OpenSTA for the group's slack instead of guessing from the endpoint's
  // worst path, which frequently belongs to another group.
  const std::optional<sta::Slack> slack = groupSlack(endpoint, min_max);
  if (!slack.has_value()) {
    debugPrint(logger_,
               utl::RSZ,
               "path_group",
               2,
               "{} rejected from {}: no path in group",
               network_->pathName(endpoint->pin()),
               groupName());
    return false;
  }
  debugPrint(logger_,
             utl::RSZ,
             "path_group",
             2,
             "{} kept in {}: group slack {} (endpoint slack {})",
             network_->pathName(endpoint->pin()),
             groupName(),
             sta::delayAsString(*slack, 4, sta_),
             sta::delayAsString(sta_->slack(endpoint, min_max), 4, sta_));
  return true;
}

std::optional<sta::Slack> PathGroupFilter::groupSlack(
    sta::Vertex* endpoint,
    const sta::MinMax* min_max) const
{
  if (!enabled()) {
    return sta_->slack(endpoint, min_max);
  }
  if (endpoint == nullptr) {
    return std::nullopt;
  }
  const std::optional<GroupEndpointEnd> end = worstGroupEnd(endpoint, min_max);
  return end.has_value() ? std::optional<sta::Slack>(end->slack) : std::nullopt;
}

sta::Path* PathGroupFilter::findWorstSlackPath(sta::Vertex* endpoint,
                                               const sta::MinMax* min_max) const
{
  if (endpoint == nullptr) {
    return nullptr;
  }
  if (enabled()) {
    if (const std::optional<GroupEndpointEnd> end
        = worstGroupEnd(endpoint, min_max)) {
      return end->path;
    }
  }
  return sta_->vertexWorstSlackPath(endpoint, min_max);
}

PathGroupFilter::GroupPaths PathGroupFilter::groupEndpointPaths(
    const sta::MinMax* min_max,
    const sta::Slack slack_max,
    const size_t max_endpoints,
    const sta::RiseFall* end_rf,
    const sta::PinSet* to_pins) const
{
  GroupPaths paths;
  if (!enabled() || (to_pins != nullptr && to_pins->empty())) {
    return paths;
  }

  const bool setup = min_max == sta::MinMax::max();
  sta::StringSeq group_names{std::string(groupName())};
  // findPathEnds takes ownership of `to`; a -to-only ExceptionTo keeps
  // Search::findFilteredArrivals() on the unfiltered path while restricting
  // PathGroups::makeGroupPathEnds() to the requested endpoints.
  sta::ExceptionTo* to = nullptr;
  if (to_pins != nullptr || end_rf != nullptr) {
    auto* owned_to_pins
        = to_pins != nullptr ? new sta::PinSet(*to_pins) : nullptr;
    to = sta_->makeExceptionTo(owned_to_pins,
                               /*to_clks=*/nullptr,
                               /*to_insts=*/nullptr,
                               sta::RiseFallBoth::riseFall(),
                               end_rf != nullptr
                                   ? end_rf->asRiseFallBoth()
                                   : sta::RiseFallBoth::riseFall(),
                               sdc_);
  }
  const sta::PathEndSeq ends = sta_->findPathEnds(
      /*from=*/nullptr,
      /*thrus=*/nullptr,
      to,
      /*unconstrained=*/false,
      sta_->scenes(),
      setup ? sta::MinMaxAll::max() : sta::MinMaxAll::min(),
      /*group_path_count=*/max_endpoints != 0
          ? max_endpoints
          : sta::PathGroup::group_path_count_max,
      /*endpoint_path_count=*/1,
      /*unique_pins=*/true,
      /*unique_edges=*/false,
      -sta::INF,
      sta::delayAsFloat(slack_max),
      /*sort_by_slack=*/true,
      group_names,
      /*setup=*/setup,
      /*hold=*/!setup,
      /*recovery=*/false,
      /*removal=*/false,
      /*clk_gating_setup=*/setup,
      /*clk_gating_hold=*/!setup);

  paths.reserve(ends.size());
  for (sta::PathEnd* end : ends) {
    sta::Vertex* vertex = end->vertex(sta_);
    if (vertex != nullptr) {
      paths.push_back({
          .pin = vertex->pin(),
          .slack = end->slack(sta_),
          .path = end->path(),
      });
    }
  }
  return paths;
}

std::vector<PathGroupFilter::GroupEndpointEnd>
PathGroupFilter::groupEndpointEnds(const sta::MinMax* min_max,
                                   const sta::Slack slack_max,
                                   const size_t max_endpoints,
                                   utl::ThreadPool* pool,
                                   const size_t min_parallel_endpoints) const
{
  std::vector<GroupEndpointEnd> results;
  if (!enabled()) {
    return results;
  }

  sta_->findRequireds();
  sta_->search()->ensureDownstreamClkPins();
  const sta::VertexSet& endpoint_set = sta_->endpoints();
  std::vector<sta::Vertex*> endpoints(endpoint_set.begin(), endpoint_set.end());
  const sta::SceneSet scenes = sta::Scene::sceneSet(sta_->scenes());
  const sta::MinMaxAll* min_max_all = min_max == sta::MinMax::max()
                                          ? sta::MinMaxAll::max()
                                          : sta::MinMaxAll::min();
  const bool filter_by_slack
      = sta_->pocvMode() == sta::PocvMode::scalar
        && !sta::delayIsInitValue(slack_max, sta::MinMax::min());
  const std::string_view name = groupName();

  // Check endpoint count only after findRequireds() so sta_->endpoints() is
  // never cached against stale constant-propagation or clock-network state, and
  // treat a null or zero-worker pool strictly as caller-thread execution.
  utl::ThreadPool* active_pool = (pool != nullptr && pool->threadCount() > 0
                                  && endpoints.size() >= min_parallel_endpoints)
                                     ? pool
                                     : nullptr;

  auto scan_slice = [&](const size_t begin,
                        const size_t end,
                        std::vector<GroupEndpointEnd>& local) {
    sta::VisitPathEnds visit_ends(sta_);
    GroupEndVisitor visitor(name, slack_max, sta_);
    for (size_t i = begin; i < end; ++i) {
      sta::Vertex* vertex = endpoints[i];
      if (filter_by_slack
          && !sta::delayLessEqual(
              vertexMinSlack(vertex, min_max, scenes, sta_), slack_max, sta_)) {
        continue;
      }
      visitor.reset(slack_max);
      visit_ends.visitPathEnds(
          vertex, scenes, min_max_all, /*filtered=*/false, &visitor);
      if (std::optional<GroupEndpointEnd> ep = visitor.result(vertex)) {
        local.push_back(*ep);
      }
    }
  };

  if (active_pool == nullptr || endpoints.empty()) {
    scan_slice(0, endpoints.size(), results);
  } else {
    const size_t block_count = std::min(
        endpoints.size(), active_pool->threadCount() * kScanBlocksPerWorker);
    const size_t block_size
        = (endpoints.size() + block_count - 1) / block_count;
    std::vector<std::vector<GroupEndpointEnd>> block_results(block_count);
    std::vector<size_t> blocks(block_count);
    std::iota(blocks.begin(), blocks.end(), size_t{0});
    active_pool->parallelFor(blocks, [&](const size_t& block) {
      const size_t begin = block * block_size;
      const size_t end = std::min(begin + block_size, endpoints.size());
      scan_slice(begin, end, block_results[block]);
    });
    size_t total_size = 0;
    for (const std::vector<GroupEndpointEnd>& local : block_results) {
      total_size += local.size();
    }
    results.reserve(total_size);
    for (const std::vector<GroupEndpointEnd>& local : block_results) {
      results.insert(results.end(), local.begin(), local.end());
    }
  }

  std::ranges::stable_sort(
      results, [&](const GroupEndpointEnd& a, const GroupEndpointEnd& b) {
        return sta::delayLess(a.slack, b.slack, sta_);
      });
  if (max_endpoints != 0 && results.size() > max_endpoints) {
    results.resize(max_endpoints);
  }
  return results;
}

PathGroupFilter::GroupSlacks PathGroupFilter::groupEndpointSlacks(
    const sta::MinMax* min_max,
    const sta::Slack slack_max,
    const size_t max_endpoints,
    utl::ThreadPool* pool,
    const size_t min_parallel_endpoints) const
{
  const std::vector<GroupEndpointEnd> ends = groupEndpointEnds(
      min_max, slack_max, max_endpoints, pool, min_parallel_endpoints);
  GroupSlacks slacks;
  slacks.reserve(ends.size());
  for (const GroupEndpointEnd& end : ends) {
    slacks.emplace_back(end.pin, end.slack);
  }
  return slacks;
}

std::optional<PathGroupFilter::GroupWorst> PathGroupFilter::groupWorst(
    const sta::MinMax* min_max,
    utl::ThreadPool* pool,
    const size_t min_parallel_endpoints) const
{
  // Try violating (and zero-slack) endpoints first so vertexMinSlack skips
  // positive-slack endpoints; fall back to INF only when violation-free.
  std::vector<GroupEndpointEnd> worst = groupEndpointEnds(
      min_max, 0.0, /*max_endpoints=*/1, pool, min_parallel_endpoints);
  if (worst.empty()) {
    worst = groupEndpointEnds(
        min_max, sta::INF, /*max_endpoints=*/1, pool, min_parallel_endpoints);
  }
  if (worst.empty()) {
    return std::nullopt;
  }
  return GroupWorst{
      .slack = worst.front().slack,
      .endpoint = worst.front().pin,
  };
}

std::optional<PathGroupFilter::GroupEndpointEnd> PathGroupFilter::worstGroupEnd(
    sta::Vertex* endpoint,
    const sta::MinMax* min_max) const
{
  sta_->updateTiming(false);
  if (!sta_->search()->isEndpoint(endpoint)) {
    return std::nullopt;
  }
  sta_->search()->ensureDownstreamClkPins();
  const sta::SceneSet scenes = sta::Scene::sceneSet(sta_->scenes());
  const sta::MinMaxAll* min_max_all = min_max == sta::MinMax::max()
                                          ? sta::MinMaxAll::max()
                                          : sta::MinMaxAll::min();
  sta::VisitPathEnds visit_ends(sta_);
  GroupEndVisitor visitor(groupName(), sta::Slack(sta::INF), sta_);
  visit_ends.visitPathEnds(
      endpoint, scenes, min_max_all, /*filtered=*/false, &visitor);
  return visitor.result(endpoint);
}

std::string_view PathGroupFilter::groupName() const
{
  return type_ == PathGroupType::kUser ? std::string_view(name_)
                                       : staPathGroupName(type_);
}

bool PathGroupFilter::startpointInGroup(sta::Vertex* startpoint) const
{
  if (!enabled()) {
    return true;
  }
  if (startpoint == nullptr) {
    return false;
  }
  if (groupStartpointKind(type_) == StartpointKind::kAny) {
    return true;
  }
  return isPrimaryInput(startpoint->pin()) == groupStartsAtInput(type_);
}

}  // namespace rsz

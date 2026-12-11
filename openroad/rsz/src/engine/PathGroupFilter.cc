// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "engine/PathGroupFilter.hh"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "db_sta/dbSta.hh"
#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/ExceptionPath.hh"
#include "sta/Fuzzy.hh"
#include "sta/Graph.hh"
#include "sta/Mode.hh"
#include "sta/Network.hh"
#include "sta/NetworkClass.hh"
#include "sta/PathEnd.hh"
#include "sta/PathGroup.hh"
#include "sta/PortDirection.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Search.hh"
#include "sta/Sta.hh"
#include "sta/StringUtil.hh"
#include "sta/Transition.hh"
#include "utl/Logger.h"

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
  sta::PathEnd* end = worstGroupEnd(endpoint, min_max);
  if (end == nullptr) {
    return std::nullopt;
  }
  return end->slack(sta_);
}

sta::Path* PathGroupFilter::findWorstSlackPath(sta::Vertex* endpoint,
                                               const sta::MinMax* min_max) const
{
  if (endpoint == nullptr) {
    return nullptr;
  }
  if (enabled()) {
    if (sta::PathEnd* end = worstGroupEnd(endpoint, min_max)) {
      return end->path();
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

PathGroupFilter::GroupSlacks PathGroupFilter::groupEndpointSlacks(
    const sta::MinMax* min_max,
    const sta::Slack slack_max,
    const size_t max_endpoints) const
{
  const GroupPaths paths
      = groupEndpointPaths(min_max, slack_max, max_endpoints);
  GroupSlacks slacks;
  slacks.reserve(paths.size());
  for (const GroupEndpointPath& entry : paths) {
    slacks.emplace_back(entry.pin, entry.slack);
  }
  return slacks;
}

std::optional<PathGroupFilter::GroupWorst> PathGroupFilter::groupWorst(
    const sta::MinMax* min_max) const
{
  // Only the single worst end is wanted, so cap the query at one.
  const GroupSlacks worst
      = groupEndpointSlacks(min_max, sta::INF, /*max_endpoints=*/1);
  if (worst.empty()) {
    return std::nullopt;
  }
  return GroupWorst{worst.front().second, worst.front().first};
}

sta::PathEnd* PathGroupFilter::worstGroupEnd(sta::Vertex* endpoint,
                                             const sta::MinMax* min_max) const
{
  // findPathEnds takes ownership of the ExceptionTo.
  auto* to_pins = new sta::PinSet(network_);
  to_pins->insert(endpoint->pin());
  sta::ExceptionTo* to = sta_->makeExceptionTo(to_pins,
                                               /*to_clks=*/nullptr,
                                               /*to_insts=*/nullptr,
                                               sta::RiseFallBoth::riseFall(),
                                               sta::RiseFallBoth::riseFall(),
                                               sdc_);

  const bool setup = min_max == sta::MinMax::max();
  sta::StringSeq group_names{std::string(groupName())};
  const sta::PathEndSeq ends = sta_->findPathEnds(
      /*from=*/nullptr,
      /*thrus=*/nullptr,
      to,
      /*unconstrained=*/false,
      sta_->scenes(),
      setup ? sta::MinMaxAll::max() : sta::MinMaxAll::min(),
      /*group_path_count=*/1,
      /*endpoint_path_count=*/1,
      /*unique_pins=*/true,
      /*unique_edges=*/false,
      -sta::INF,
      sta::INF,
      /*sort_by_slack=*/true,
      group_names,
      /*setup=*/setup,
      /*hold=*/!setup,
      /*recovery=*/false,
      /*removal=*/false,
      /*clk_gating_setup=*/setup,
      /*clk_gating_hold=*/!setup);
  // The PathEnd dies on the next query, but only its slack and its graph
  // owned path are read from it.
  return ends.empty() ? nullptr : ends[0];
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

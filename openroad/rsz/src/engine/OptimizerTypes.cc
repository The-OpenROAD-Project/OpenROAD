// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "engine/OptimizerTypes.hh"

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "rsz/Resizer.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/MinMax.hh"
#include "sta/Network.hh"
#include "sta/Path.hh"
#include "sta/PathExpanded.hh"
#include "sta/Scene.hh"
#include "sta/TimingArc.hh"
#include "sta/TimingRole.hh"
#include "sta/Transition.hh"

namespace rsz {

const char* failReasonName(const FailReason reason)
{
  switch (reason) {
    // General status.
    case FailReason::kNone:
      return "";
    case FailReason::kEstimateLegal:
      return "estimate_legal";
    case FailReason::kEstimateNonImproving:
      return "estimate_non_improving";

    // Target identity and move eligibility.
    case FailReason::kMissingTargetInstance:
      return "missing_target_instance";

    // Path and current timing-arc context.
    case FailReason::kPathIndexOutOfRange:
      return "path_index_out_of_range";
    case FailReason::kMissingPrevTimingArc:
      return "missing_prev_timing_arc";
    case FailReason::kMissingArcTransition:
      return "missing_arc_transition";
    case FailReason::kMissingSceneOrMinMax:
      return "missing_scene_or_minmax";
    case FailReason::kMissingOutputPort:
      return "missing_output_port";
    case FailReason::kMissingCurrentPortMap:
      return "missing_current_port_map";
    case FailReason::kMissingCurrentTimingArc:
      return "missing_current_timing_arc";

    // Candidate timing context.
    case FailReason::kMissingCandidatePort:
      return "missing_candidate_port";
    case FailReason::kMissingCandidateTimingArc:
      return "missing_candidate_timing_arc";

    // Buffer insertion timing context.
    case FailReason::kInvalidBufferInsertion:
      return "invalid_buffer_insertion";
    case FailReason::kMissingBufferTimingArc:
      return "missing_buffer_timing_arc";
    case FailReason::kSideSlackFloorViolation:
      return "side_slack_floor_violation";
    case FailReason::kDualRfNonImproving:
      return "dual_rf_non_improving";
  }
  return "unknown_fail_reason";
}

// Precondition: ref_arc is non-null (guaranteed by buildSelectedArc).
const sta::LibertyPort* SelectedArc::inputPort() const
{
  return ref_arc->from();
}

const sta::LibertyPort* SelectedArc::outputPort() const
{
  return ref_arc->to();
}

const sta::RiseFall* SelectedArc::inputRiseFall() const
{
  return ref_arc->fromEdge()->asRiseFall();
}

const sta::RiseFall* SelectedArc::outputRiseFall() const
{
  return ref_arc->toEdge()->asRiseFall();
}

sta::LibertyCell* SelectedArc::currentCell() const
{
  return const_cast<sta::LibertyPort*>(outputPort())->libertyCell();
}

namespace {

bool isExactArcMatch(const sta::TimingArc* reference,
                     const sta::TimingArc* candidate_arc)
{
  // Arc-set identity (same condition, mode, functional form) plus per-arc
  // edge/role equivalence.  TimingArcSet::equiv covers from/to/role/cond/sdf;
  // mode and isCondDefault must be checked explicitly.
  const sta::TimingArcSet* ref_set = reference->set();
  const sta::TimingArcSet* candidate_set = candidate_arc->set();
  return sta::TimingArcSet::equiv(ref_set, candidate_set)
         && ref_set->isCondDefault() == candidate_set->isCondDefault()
         && ref_set->modeName() == candidate_set->modeName()
         && ref_set->modeValue() == candidate_set->modeValue()
         && sta::TimingArc::equiv(reference, candidate_arc);
}

bool canTryRelaxedMatch(const sta::TimingArc* reference,
                        const sta::TimingArc* candidate_arc)
{
  // Relax only from a default/unconditional reference arc into a non-check
  // candidate arc.  Conditional reference arcs must keep exact semantics.
  const sta::TimingArcSet* ref_set = reference->set();
  return (ref_set->cond() == nullptr || ref_set->isCondDefault())
         && !candidate_arc->set()->role()->isTimingCheck();
}

bool isRelaxedArcMatch(const sta::TimingArc* reference,
                       const sta::TimingArc* candidate_arc)
{
  // Same port-name + RF transition + mode; condition is allowed to differ.
  if (!canTryRelaxedMatch(reference, candidate_arc)) {
    return false;
  }
  const sta::TimingArcSet* ref_set = reference->set();
  const sta::TimingArcSet* candidate_set = candidate_arc->set();
  return sta::LibertyPort::equiv(reference->from(), candidate_arc->from())
         && sta::LibertyPort::equiv(reference->to(), candidate_arc->to())
         && reference->fromEdge() == candidate_arc->fromEdge()
         && reference->toEdge() == candidate_arc->toEdge()
         && ref_set->modeName() == candidate_set->modeName()
         && ref_set->modeValue() == candidate_set->modeValue();
}

}  // namespace

ArcMatchType matchTimingArc(const sta::TimingArc* reference,
                            const sta::TimingArc* candidate_arc,
                            const ArcMatchMode match_mode)
{
  if (reference == nullptr || candidate_arc == nullptr) {
    return ArcMatchType::kNone;
  }
  if (isExactArcMatch(reference, candidate_arc)) {
    return ArcMatchType::kExact;
  }
  if (match_mode == ArcMatchMode::kRelaxedCandidate
      && isRelaxedArcMatch(reference, candidate_arc)) {
    return ArcMatchType::kRelaxed;
  }
  return ArcMatchType::kNone;
}

const sta::TimingArc* findMatchingTimingArc(const sta::TimingArc* reference,
                                            const sta::TimingArcSet* candidate,
                                            const ArcMatchMode match_mode,
                                            ArcMatchType* match_type)
{
  if (match_type != nullptr) {
    *match_type = ArcMatchType::kNone;
  }
  if (reference == nullptr || candidate == nullptr) {
    return nullptr;
  }

  // Exact match always wins, even when relaxed fallback is enabled.
  for (const sta::TimingArc* arc : candidate->arcs()) {
    if (matchTimingArc(reference, arc, ArcMatchMode::kExact)
        == ArcMatchType::kExact) {
      if (match_type != nullptr) {
        *match_type = ArcMatchType::kExact;
      }
      return arc;
    }
  }

  if (match_mode != ArcMatchMode::kRelaxedCandidate) {
    return nullptr;
  }

  for (const sta::TimingArc* arc : candidate->arcs()) {
    if (matchTimingArc(reference, arc, ArcMatchMode::kRelaxedCandidate)
        == ArcMatchType::kRelaxed) {
      if (match_type != nullptr) {
        *match_type = ArcMatchType::kRelaxed;
      }
      return arc;
    }
  }
  return nullptr;
}

// Find the timing arc in `candidate` that matches the reference arc's
// conditional/mode/sense.  Returns nullptr when no match exists.
const sta::TimingArc* findMatchingTimingArc(const sta::TimingArc* reference,
                                            const sta::TimingArcSet* candidate)
{
  return findMatchingTimingArc(
      reference, candidate, ArcMatchMode::kExact, nullptr);
}

std::vector<float> relativeCellCosts(const std::vector<float>& cost_ratios)
{
  // The cheapest option that costs more than the current cell is the
  // reference; without one, no option pays.
  float reference = 0.0f;
  for (const float ratio : cost_ratios) {
    if (ratio > 1.0f && (reference == 0.0f || ratio < reference)) {
      reference = ratio;
    }
  }

  // Clamp at 1 after taking the relative cost, so a cheaper option never
  // scores above its cost-free score.
  std::vector<float> divisors;
  divisors.reserve(cost_ratios.size());
  for (const float ratio : cost_ratios) {
    divisors.push_back(reference > 0.0f ? std::max(1.0f, ratio / reference)
                                        : 1.0f);
  }
  return divisors;
}

bool driveResNoHigherOnBothRf(const sta::LibertyPort* current,
                              const sta::LibertyPort* candidate)
{
  const sta::MinMax* min_max = sta::MinMax::max();
  return candidate->driveResistance(sta::RiseFall::rise(), min_max)
             <= current->driveResistance(sta::RiseFall::rise(), min_max)
         && candidate->driveResistance(sta::RiseFall::fall(), min_max)
                <= current->driveResistance(sta::RiseFall::fall(), min_max);
}

const sta::Path* latchDataPath(const sta::PathExpanded& expanded)
{
  const sta::Path* d_path = nullptr;
  const sta::Path* q_path = nullptr;
  sta::Edge* d_q_edge = nullptr;
  expanded.latchPaths(d_path, q_path, d_q_edge);
  return d_path;
}

bool visitLatchFaninSegments(
    const sta::PathExpanded& expanded,
    const sta::StaState* sta,
    const std::function<bool(const sta::Path*, sta::PathExpanded&)>& visitor)
{
  // Guard against accidental latch loops while following D-side fanin chains.
  std::set<const sta::Pin*> visited_latch_d;
  const sta::Path* d_path = latchDataPath(expanded);
  while (d_path != nullptr) {
    const sta::Pin* d_pin = d_path->pin(sta);
    if (visited_latch_d.contains(d_pin)) {
      break;
    }
    visited_latch_d.insert(d_pin);

    sta::PathExpanded d_expanded(d_path, sta);
    if (visitor(d_path, d_expanded)) {
      return true;
    }
    d_path = latchDataPath(d_expanded);
  }
  return false;
}

bool visitPathSegments(
    const sta::Path* path,
    sta::PathExpanded& expanded,
    const sta::StaState* sta,
    const std::function<bool(const sta::Path*, sta::PathExpanded&)>& visitor)
{
  if (visitor(path, expanded)) {
    return true;
  }

  return visitLatchFaninSegments(expanded, sta, visitor);
}

sta::Slack vertexCachedSlack(sta::Vertex* vertex,
                             const sta::Scene* scene,
                             const sta::MinMax* min_max,
                             const sta::RiseFall* rf,
                             const sta::StaState* sta)
{
  sta::Slack min_slack = sta::MinMax::min()->initValue();
  if (vertex == nullptr) {
    return min_slack;
  }
  sta::VertexPathIterator path_iter(vertex, scene, min_max, rf, sta);
  while (path_iter.hasNext()) {
    const sta::Path* path = path_iter.next();
    const sta::Slack path_slack = path->slack(sta);
    if (sta::delayLess(path_slack, min_slack, sta)) {
      min_slack = path_slack;
    }
  }
  return min_slack;
}

sta::Slack vertexCachedRfSlacks(
    sta::Vertex* vertex,
    const sta::MinMax* min_max,
    const sta::StaState* sta,
    std::array<float, sta::RiseFall::index_count>& rf_slacks)
{
  const float inf = std::numeric_limits<float>::infinity();
  rf_slacks = {inf, inf};
  sta::Slack min_slack = sta::MinMax::min()->initValue();
  if (vertex == nullptr) {
    return min_slack;
  }
  std::array<sta::Slack, sta::RiseFall::index_count> rf_min{
      min_slack,
      min_slack,
  };
  sta::VertexPathIterator path_iter(vertex, nullptr, min_max, nullptr, sta);
  while (path_iter.hasNext()) {
    const sta::Path* path = path_iter.next();
    const sta::Slack path_slack = path->slack(sta);
    if (sta::delayLess(path_slack, min_slack, sta)) {
      min_slack = path_slack;
    }
    const int rf_idx = path->rfIndex(sta);
    if (sta::delayLess(path_slack, rf_min[rf_idx], sta)) {
      rf_min[rf_idx] = path_slack;
    }
  }
  for (const int rf_idx : sta::RiseFall::rangeIndex()) {
    if (!sta::delayInf(rf_min[rf_idx], sta)) {
      rf_slacks[rf_idx] = sta::delayAsFloat(rf_min[rf_idx]);
    }
  }
  return min_slack;
}

bool Target::canBePathDriver() const
{
  return (views & kPathDriverView) != 0 && driver_pin != nullptr
         && endpoint_path != nullptr && driver_path != nullptr
         && path_index >= 0;
}

bool Target::canBeInstance() const
{
  return (views & kInstanceView) != 0 && driver_pin != nullptr;
}

bool Target::canBeCaptureCell() const
{
  return (views & kCaptureCellView) != 0 && driver_pin != nullptr
         && endpoint_pin != nullptr;
}

Target makePathDriverTarget(const sta::Path* endpoint_path,
                            const sta::PathExpanded& expanded,
                            const int path_index,
                            const sta::Slack slack,
                            const Resizer& resizer,
                            const sta::Pin* violated_endpoint_pin)
{
  Target target;
  target.views = kPathDriverView;
  target.endpoint_path = endpoint_path;
  target.endpoint_pin = endpoint_path != nullptr
                            ? endpoint_path->pin(resizer.staState())
                            : nullptr;
  target.violated_endpoint_pin = violated_endpoint_pin;
  target.driver_path = expanded.path(path_index);
  target.driver_rf = target.driver_path != nullptr
                         ? target.driver_path->transition(resizer.staState())
                         : nullptr;
  target.scene = endpoint_path != nullptr
                     ? endpoint_path->scene(resizer.staState())
                     : nullptr;
  target.min_max = endpoint_path != nullptr
                       ? endpoint_path->minMax(resizer.staState())
                       : resizer.maxAnalysisMode();
  target.driver_pin = target.driver_path != nullptr
                          ? target.driver_path->pin(resizer.staState())
                          : nullptr;
  const int load_index = path_index + 1;
  const sta::Path* load_path = load_index < static_cast<int>(expanded.size())
                                   ? expanded.path(load_index)
                                   : nullptr;
  target.load_pin
      = load_path != nullptr ? load_path->pin(resizer.staState()) : nullptr;
  target.path_index = path_index;
  target.slack = slack;
  if (resizer.network()->instance(target.driver_pin) != nullptr) {
    target.views |= kInstanceView;
  }
  return target;
}

const sta::Pin* Target::endpointPin(const Resizer& resizer) const
{
  if (endpoint_pin != nullptr) {
    return endpoint_pin;
  }
  return endpoint_path != nullptr ? endpoint_path->pin(resizer.staState())
                                  : nullptr;
}

const sta::Pin* Target::violatedEndpointPin(const Resizer& resizer) const
{
  return violated_endpoint_pin != nullptr ? violated_endpoint_pin
                                          : endpointPin(resizer);
}

sta::Pin* Target::resolvedPin(const Resizer& resizer) const
{
  if (driver_pin != nullptr) {
    return driver_pin;
  }
  return endpoint_path != nullptr ? endpoint_path->pin(resizer.staState())
                                  : nullptr;
}

sta::Instance* Target::inst(const Resizer& resizer) const
{
  sta::Pin* target_pin = resolvedPin(resizer);
  return target_pin != nullptr ? resizer.network()->instance(target_pin)
                               : nullptr;
}

sta::Vertex* Target::vertex(const Resizer& resizer) const
{
  sta::Pin* target_pin = resolvedPin(resizer);
  return target_pin != nullptr ? resizer.graph()->pinDrvrVertex(target_pin)
                               : nullptr;
}

sta::Vertex* Target::repairVertex(const Resizer& resizer) const
{
  // A capture-cell swap repairs the setup check at its constrained input,
  // not the arrival at the output that driver_pin names.
  if (canBeCaptureCell()) {
    return endpoint_pin != nullptr
               ? resizer.graph()->pinLoadVertex(endpoint_pin)
               : nullptr;
  }
  return vertex(resizer);
}

const sta::Scene* Target::activeScene(const Resizer& resizer) const
{
  if (scene != nullptr) {
    return scene;
  }
  return endpoint_path != nullptr ? endpoint_path->scene(resizer.staState())
                                  : nullptr;
}

const sta::Mode* Target::mode(const Resizer& resizer) const
{
  const sta::Scene* active_scene = activeScene(resizer);
  return active_scene != nullptr ? active_scene->mode() : nullptr;
}

const sta::MinMax* Target::minMax(const Resizer& resizer) const
{
  // Prefer the value cached at construction: endpoint_path may be stale here
  // (an earlier move in the sequence can invalidate it), and dereferencing it
  // for the tag/min-max would then crash.
  if (min_max != nullptr) {
    return min_max;
  }
  if (endpoint_path == nullptr) {
    return resizer.maxAnalysisMode();
  }
  const sta::MinMax* path_min_max = endpoint_path->minMax(resizer.staState());
  return path_min_max != nullptr ? path_min_max : resizer.maxAnalysisMode();
}

const sta::Path* Target::driverPath(const Resizer&) const
{
  return driver_path;
}

const sta::Path* Target::inputPath(const Resizer&) const
{
  return driver_path != nullptr ? driver_path->prevPath() : nullptr;
}

const sta::Path* Target::prevDriverPath(const Resizer& resizer) const
{
  const sta::Path* input_path = inputPath(resizer);
  return input_path != nullptr ? input_path->prevPath() : nullptr;
}

std::string Target::name(const Resizer& resizer) const
{
  sta::Pin* target_pin = resolvedPin(resizer);
  if (target_pin != nullptr) {
    return resizer.network()->pathName(target_pin);
  }

  sta::Instance* target_inst = inst(resizer);
  if (target_inst != nullptr) {
    return resizer.network()->pathName(target_inst);
  }

  return "<none>";
}

}  // namespace rsz

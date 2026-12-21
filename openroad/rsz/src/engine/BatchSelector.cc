// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "engine/BatchSelector.hh"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "OptimizationPolicyConfig.hh"

namespace rsz {

namespace {

template <typename T, typename K>
void insertAll(const std::vector<T>& objects, std::unordered_set<K>& set)
{
  set.insert(objects.begin(), objects.end());
}

template <typename T, typename K>
bool sharesAny(const std::vector<T>& objects, const std::unordered_set<K>& set)
{
  return std::ranges::any_of(
      objects, [&set](const T& object) { return set.contains(object); });
}

}  // namespace

const char* batchConflictReasonName(const BatchConflictReason reason)
{
  switch (reason) {
    case BatchConflictReason::kIncompleteImpact:
      return "incomplete_impact";
    case BatchConflictReason::kWriteInstance:
      return "write_instance";
    case BatchConflictReason::kWriteNet:
      return "write_net";
    case BatchConflictReason::kReconnectPin:
      return "reconnect_pin";
    case BatchConflictReason::kWriteReconnectInstance:
      return "write_reconnect_instance";
    case BatchConflictReason::kForwardDependency:
      return "forward_dependency";
    case BatchConflictReason::kEndpointBudget:
      return "endpoint_budget";
    case BatchConflictReason::kCount:
      break;
  }

  return "unknown";
}

BatchSelector::BatchSelector(BatchSelectorConfig config)
    : config_(std::move(config))
{
}

BatchSelection BatchSelector::select(
    const std::vector<BatchCandidate>& candidates,
    const int batch_cap,
    const bool reserve_worst,
    const AdmissionGuard& admission_guard) const
{
  std::vector<const BatchCandidate*> ranked;
  ranked.reserve(candidates.size());
  for (const BatchCandidate& candidate : candidates) {
    ranked.push_back(&candidate);
  }

  std::ranges::stable_sort(
      ranked, [](const BatchCandidate* lhs, const BatchCandidate* rhs) {
        return lhs->priority_score > rhs->priority_score;
      });

  // The reserve serves the worst endpoints with any move.
  Admission admission;
  fillWorstReserve(ranked,
                   worstReserve(ranked.size(), batch_cap, reserve_worst),
                   admission,
                   admission_guard);
  fillByScore(std::move(ranked), batch_cap, admission, admission_guard);
  if (admission.selection.stats.wns_reserved > 0) {
    orderByScore(candidates, admission.selection);
  }

  return admission.selection;
}

bool BatchSelector::admit(const BatchCandidate& candidate,
                          Admission& admission,
                          const AdmissionGuard& admission_guard) const
{
  BatchSelection& selection = admission.selection;
  ++selection.stats.considered;
  if (!candidate.impact.complete) {
    ++selection.stats.deferred[static_cast<size_t>(
        BatchConflictReason::kIncompleteImpact)];
    return false;
  }

  const MoveImpact& impact = candidate.impact;
  std::optional<BatchConflictReason> conflict;
  if (sharesAny(impact.write_instances, admission.write_instances)) {
    conflict = BatchConflictReason::kWriteInstance;
  } else if (sharesAny(impact.write_nets, admission.write_nets)) {
    conflict = BatchConflictReason::kWriteNet;
  } else if (sharesAny(impact.reconnect_pins, admission.reconnect_pins)) {
    conflict = BatchConflictReason::kReconnectPin;
  } else if (sharesAny(impact.reconnect_instances, admission.write_instances)
             || sharesAny(impact.write_instances,
                          admission.reconnect_instances)) {
    conflict = BatchConflictReason::kWriteReconnectInstance;
  }

  // The check is one way.  A member whose estimate read timing this candidate
  // changes does not stop it, though that estimate goes stale too: every
  // estimate reads the pre-batch timing, and the batch verdict and the salvage
  // catch a batch that misses.  A two-way check would defer more candidates.
  if (!conflict.has_value()
      && (sharesAny(impact.timing_dependency_instances,
                    admission.timing_effect_instances)
          || sharesAny(impact.timing_dependency_nets,
                       admission.timing_effect_nets))) {
    conflict = BatchConflictReason::kForwardDependency;
  }

  if (!conflict.has_value() && admission_guard && !admission_guard(candidate)) {
    conflict = BatchConflictReason::kEndpointBudget;
  }

  if (conflict.has_value()) {
    ++selection.stats.deferred[static_cast<size_t>(*conflict)];
    return false;
  }

  selection.evaluation_indices.push_back(candidate.evaluation_index);
  insertAll(impact.write_instances, admission.write_instances);
  insertAll(impact.write_nets, admission.write_nets);
  insertAll(impact.reconnect_pins, admission.reconnect_pins);
  insertAll(impact.reconnect_instances, admission.reconnect_instances);
  insertAll(impact.timing_effect_instances, admission.timing_effect_instances);
  insertAll(impact.timing_effect_nets, admission.timing_effect_nets);
  admission.taken.insert(&candidate);
  selection.stats.capture_cells += candidate.is_capture_cell;

  return true;
}

int BatchSelector::worstReserve(const size_t candidate_count,
                                const int batch_cap,
                                const bool reserve_worst) const
{
  // The score order favors TNS: with many winners per batch, the small-gain
  // moves on the worst path never get in and WNS stalls.  The reserve matters
  // only when the batch is oversubscribed.
  const bool oversubscribed = static_cast<int>(candidate_count) > batch_cap;
  if (!reserve_worst || config_.wns_reserve_pct <= 0 || !oversubscribed) {
    return 0;
  }

  return std::clamp(batch_cap * config_.wns_reserve_pct / 100, 1, batch_cap);
}

void BatchSelector::fillWorstReserve(
    const std::vector<const BatchCandidate*>& ranked,
    const int reserve,
    Admission& admission,
    const AdmissionGuard& admission_guard) const
{
  if (reserve <= 0) {
    return;
  }

  std::vector<const BatchCandidate*> critical = ranked;
  std::ranges::stable_sort(
      critical, [](const BatchCandidate* lhs, const BatchCandidate* rhs) {
        return lhs->endpoint_slack < rhs->endpoint_slack;
      });
  BatchSelectionStats& stats = admission.selection.stats;
  for (const BatchCandidate* candidate : critical) {
    if (stats.wns_reserved >= reserve
        || candidate->endpoint_slack >= config_.slack_margin) {
      break;
    }
    if (admit(*candidate, admission, admission_guard)) {
      ++stats.wns_reserved;
    }
  }
}

void BatchSelector::fillByScore(std::vector<const BatchCandidate*> ranked,
                                const int batch_cap,
                                Admission& admission,
                                const AdmissionGuard& admission_guard) const
{
  // Capture-cell moves compete directly by priority score alongside path-driver
  // moves.  Anchor the score floor on the best path-driver move when any are
  // present so a high-scoring capture-cell move does not filter out valid
  // path-driver moves.
  const bool has_path_drivers
      = std::ranges::any_of(ranked, [](const BatchCandidate* candidate) {
          return !candidate->is_capture_cell;
        });
  float best_local_score = 0.0f;
  bool local_score_ordered = true;
  for (size_t index = 0; index < ranked.size(); ++index) {
    if (!has_path_drivers || !ranked[index]->is_capture_cell) {
      best_local_score = std::max(best_local_score, ranked[index]->local_score);
    }
    if (index > 0
        && ranked[index]->local_score > ranked[index - 1]->local_score) {
      local_score_ordered = false;
    }
  }

  BatchSelection& selection = admission.selection;
  for (size_t ranked_index = 0; ranked_index < ranked.size(); ++ranked_index) {
    if (static_cast<int>(selection.evaluation_indices.size()) >= batch_cap) {
      selection.stats.batch_limited
          = static_cast<int>(ranked.size() - ranked_index);
      break;
    }

    if (admission.taken.contains(ranked[ranked_index])) {
      continue;
    }

    if (config_.min_score_ratio > 0.0f && best_local_score > 0.0f
        && static_cast<int>(selection.evaluation_indices.size())
               >= config_.score_floor_start
        && ranked[ranked_index]->local_score
               < best_local_score * config_.min_score_ratio) {
      if (local_score_ordered) {
        selection.stats.score_limited
            = static_cast<int>(ranked.size() - ranked_index);
        break;
      }

      ++selection.stats.score_limited;
      continue;
    }

    admit(*ranked[ranked_index], admission, admission_guard);
  }
}

void BatchSelector::orderByScore(const std::vector<BatchCandidate>& candidates,
                                 BatchSelection& selection)
{
  std::unordered_map<size_t, float> score_of;
  score_of.reserve(candidates.size());
  for (const BatchCandidate& candidate : candidates) {
    score_of[candidate.evaluation_index] = candidate.priority_score;
  }

  std::ranges::stable_sort(selection.evaluation_indices,
                           [&score_of](const size_t lhs, const size_t rhs) {
                             return score_of[lhs] > score_of[rhs];
                           });
}

}  // namespace rsz

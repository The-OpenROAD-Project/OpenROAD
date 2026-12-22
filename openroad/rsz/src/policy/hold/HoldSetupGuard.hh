// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <unordered_map>
#include <vector>

#include "sta/Delay.hh"

namespace sta {
class Instance;
class Path;
class Pin;
class Scene;
class Vertex;
}  // namespace sta

namespace rsz {

class MoveCandidate;
class Resizer;

// Lightweight policy-local setup WNS/TNS non-degradation guard (global and
// per-scene) with fanin culprit attribution for 2-pass batch salvage.
class HoldSetupGuard
{
 public:
  void init(Resizer& resizer, float setup_margin, bool enabled);
  void captureBaseline();
  void savePreBatchEndpoints();
  bool isKept() const;
  std::vector<size_t> findCulprits(
      const std::vector<MoveCandidate*>& candidates) const;

 private:
  struct SenseQor
  {
    sta::Slack wns{0.0f};
    sta::Slack tns{0.0f};
  };

  struct SenseState
  {
    const sta::Scene* scene{nullptr};  // nullptr = global across all scenes.
    sta::Slack base_wns{0.0f};
    sta::Slack base_tns{0.0f};
    std::unordered_map<const sta::Pin*, float> pre_batch_slacks{};
  };

  struct BrokenEndpoint
  {
    sta::Vertex* vertex{nullptr};
    const sta::Scene* scene{nullptr};
  };

  using InstCandidateMap
      = std::unordered_map<const sta::Instance*, std::vector<size_t>>;

  static bool wnsKept(sta::Slack now_ws, sta::Slack base_ws, float margin);
  static bool tnsKept(sta::Slack now_tns, sta::Slack base_tns);
  SenseQor measureSense(const sta::Scene* scene) const;
  std::vector<SenseQor> measureAll() const;
  bool allKept(const std::vector<SenseQor>& now) const;
  sta::Slack vertexSetupSlack(sta::Vertex* vertex,
                              const SenseState& sense) const;
  const sta::Path* worstSetupPath(sta::Vertex* endpoint,
                                  const sta::Scene* scene) const;
  std::vector<sta::Vertex*> sortedEndpoints() const;
  void collectBrokenForSense(const std::vector<sta::Vertex*>& endpoints,
                             const SenseState& sense,
                             const SenseQor& now,
                             std::vector<BrokenEndpoint>& broken) const;
  InstCandidateMap buildInstanceMap(
      const std::vector<MoveCandidate*>& candidates) const;
  void collectDirectCulprits(const std::vector<MoveCandidate*>& candidates,
                             const std::vector<SenseQor>& now,
                             std::vector<size_t>& culprits) const;
  void collectPathCulprits(const InstCandidateMap& inst_to_indices,
                           const std::vector<BrokenEndpoint>& broken,
                           std::vector<size_t>& culprits) const;

  Resizer* resizer_{nullptr};
  float setup_margin_{0.0f};
  bool enabled_{false};
  std::vector<SenseState> senses_;
};

}  // namespace rsz

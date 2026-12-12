// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "move/RebufferPlannerPool.hh"

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "Rebuffer.hh"
#include "fmt/format.h"
#include "rsz/Resizer.hh"
#include "utl/Logger.h"

namespace rsz {

RebufferPlannerPool::RebufferPlannerPool(Resizer& resizer) : resizer_(resizer)
{
}

RebufferPlannerPool::~RebufferPlannerPool() = default;

void RebufferPlannerPool::reset(sta::Scene* scene, const size_t count)
{
  planners_.clear();
  idle_.clear();
  for (size_t index = 0; index < count; ++index) {
    std::unique_ptr<Rebuffer> planner = std::make_unique<Rebuffer>(&resizer_);
    planner->initForPlanning(scene, /* worker */ true);
    idle_.push_back(planner.get());
    planners_.push_back(std::move(planner));
  }
}

std::map<int, int> RebufferPlannerPool::workerWarningCounts() const
{
  std::map<int, int> counts;
  for (const std::unique_ptr<Rebuffer>& planner : planners_) {
    for (const std::pair<const int, int>& id_count :
         planner->workerWarningCounts()) {
      counts[id_count.first] += id_count.second;
    }
  }
  return counts;
}

void RebufferPlannerPool::reportWorkerWarnings() const
{
  const std::map<int, int> warning_counts = workerWarningCounts();
  if (warning_counts.empty()) {
    return;
  }
  int total = 0;
  std::string counts;
  for (const std::pair<const int, int>& id_count : warning_counts) {
    counts += fmt::format("{}RSZ-{:04d} x{}",
                          counts.empty() ? "" : ", ",
                          id_count.first,
                          id_count.second);
    total += id_count.second;
  }
  resizer_.logger()->warn(utl::RSZ,
                          2034,
                          "{} RebufferMt planning warnings on worker threads "
                          "were not logged: {}. Run with set_thread_count 1 "
                          "to log them.",
                          total,
                          counts);
}

Rebuffer& RebufferPlannerPool::acquire()
{
  // Inline tasks keep the Resizer's planner.
  if (planners_.empty()) {
    return resizer_.rebuffer();
  }

  const std::lock_guard<std::mutex> lock(mutex_);
  // One planner per worker thread; a second lease on a thread, such as nested
  // pool work inside planning, finds none.
  if (idle_.empty()) {
    resizer_.logger()->error(
        utl::RSZ, 2036, "RebufferMt planner pool has no idle planner.");
  }
  Rebuffer* planner = idle_.back();
  idle_.pop_back();
  return *planner;
}

void RebufferPlannerPool::release(Rebuffer& planner)
{
  if (planners_.empty()) {
    return;
  }

  const std::lock_guard<std::mutex> lock(mutex_);
  idle_.push_back(&planner);
}

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "db_sta/LevelizedNldmTimer.hh"

#include <Kokkos_Core.hpp>  // NOLINT(misc-include-cleaner): umbrella header
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "KokkosNldmKernels.hh"
#include "NldmTemplateTable.hh"
#include "sta/Transition.hh"

namespace sta {

namespace {

using CpuExecSpace
    = Kokkos::DefaultHostExecutionSpace;  // NOLINT(misc-include-cleaner)
#ifdef ENABLE_GPU
using GpuExecSpace = Kokkos::DefaultExecutionSpace;
#endif

bool isGpuEnvEnabled()
{
  static const bool enabled = [] {
    const char* env = std::getenv("ENABLE_GPU");
    if (env == nullptr) {
      return true;
    }
    std::string value(env);
    for (char& c : value) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return !(value.empty() || value == "0" || value == "off" || value == "false"
             || value == "no");
  }();
  return enabled;
}

void ensureKokkosInitialized()
{
  static std::once_flag once;
  std::call_once(once, [] {
    if (Kokkos::is_finalized()) {  // NOLINT(misc-include-cleaner)
      throw std::runtime_error("Kokkos has already been finalized");
    }
    if (Kokkos::is_initialized()) {  // NOLINT(misc-include-cleaner)
      return;
    }
    Kokkos::initialize();  // NOLINT(misc-include-cleaner)
    std::atexit([] {
      if (Kokkos::is_initialized()       // NOLINT(misc-include-cleaner)
          && !Kokkos::is_finalized()) {  // NOLINT(misc-include-cleaner)
        Kokkos::finalize();              // NOLINT(misc-include-cleaner)
      }
    });
  });
}

}  // namespace

struct LevelizedNldmTimer::Impl
{
  dbSta* sta = nullptr;
  bool use_gpu = false;
  bool built = false;
  bool timing_valid = false;
  LevelizedTimerSummary last_summary;

  int num_vertices = 0;
  int num_nets = 0;
  int num_levels = 0;
  int num_templates = 0;
  int num_cell_arcs = 0;
  int num_wire_arcs = 0;
  int num_endpoints = 0;

  std::unordered_map<const Pin*, int32_t> pin_to_vertex;
  std::unique_ptr<nldm::KokkosTimerState<CpuExecSpace>> cpu_state;
#ifdef ENABLE_GPU
  std::unique_ptr<nldm::KokkosTimerState<GpuExecSpace>> gpu_state;
#endif

  // Lazily mirrored per-vertex timing results and mutex for thread-safe const
  // queries (host cache mirroring and evaluateTemplate).
  mutable std::mutex query_mutex;
  mutable std::atomic<bool> host_cache_valid{false};
  mutable std::vector<float> h_at_r;
  mutable std::vector<float> h_at_f;
  mutable std::vector<float> h_slew_r;
  mutable std::vector<float> h_slew_f;
  mutable std::vector<float> h_rat_r;
  mutable std::vector<float> h_rat_f;

  void invalidateHostCache()
  {
    std::scoped_lock lock(query_mutex);
    host_cache_valid.store(false, std::memory_order_release);
  }

  void ensureHostCache() const
  {
    if (host_cache_valid.load(std::memory_order_acquire) || !timing_valid) {
      return;
    }
    std::scoped_lock lock(query_mutex);
    if (host_cache_valid.load(std::memory_order_relaxed) || !timing_valid) {
      return;
    }
#ifdef ENABLE_GPU
    if (use_gpu && gpu_state) {
      nldm::copyToHost(gpu_state->d_at_r, h_at_r);
      nldm::copyToHost(gpu_state->d_at_f, h_at_f);
      nldm::copyToHost(gpu_state->d_slew_r, h_slew_r);
      nldm::copyToHost(gpu_state->d_slew_f, h_slew_f);
      nldm::copyToHost(gpu_state->d_rat_r, h_rat_r);
      nldm::copyToHost(gpu_state->d_rat_f, h_rat_f);
      host_cache_valid.store(true, std::memory_order_release);
      return;
    }
#endif
    if (cpu_state) {
      nldm::copyToHost(cpu_state->d_at_r, h_at_r);
      nldm::copyToHost(cpu_state->d_at_f, h_at_f);
      nldm::copyToHost(cpu_state->d_slew_r, h_slew_r);
      nldm::copyToHost(cpu_state->d_slew_f, h_slew_f);
      nldm::copyToHost(cpu_state->d_rat_r, h_rat_r);
      nldm::copyToHost(cpu_state->d_rat_f, h_rat_f);
      host_cache_valid.store(true, std::memory_order_release);
    }
  }

  int32_t findVertex(const Pin* pin) const
  {
    if (pin == nullptr) {
      return -1;
    }
    const auto it = pin_to_vertex.find(pin);
    return (it != pin_to_vertex.end()) ? it->second : -1;
  }
};

LevelizedNldmTimer::LevelizedNldmTimer(
    dbSta* sta,
    [[maybe_unused]] const TimerBackend backend)
    : impl_(std::make_unique<Impl>())
{
  impl_->sta = sta;
#ifdef ENABLE_GPU
  if (backend == TimerBackend::kGpu) {
    impl_->use_gpu = true;
  } else if (backend == TimerBackend::kAuto) {
    impl_->use_gpu = isGpuEnvEnabled();
  } else {
    impl_->use_gpu = false;
  }
#else
  impl_->use_gpu = false;
#endif
}

LevelizedNldmTimer::~LevelizedNldmTimer() = default;
LevelizedNldmTimer::LevelizedNldmTimer(LevelizedNldmTimer&&) noexcept = default;
LevelizedNldmTimer& LevelizedNldmTimer::operator=(LevelizedNldmTimer&&) noexcept
    = default;

bool LevelizedNldmTimer::gpuCompiledIn()
{
#ifdef ENABLE_GPU
  return true;
#else
  return false;
#endif
}

bool LevelizedNldmTimer::gpuRuntimeEnabled()
{
  return gpuCompiledIn() && isGpuEnvEnabled();
}

void LevelizedNldmTimer::build(const Scene* scene, const MinMax* min_max)
{
  if (!impl_) {
    return;
  }
  ensureKokkosInitialized();

  LevelizedGraphHostData host
      = buildLevelizedNldmGraph(impl_->sta, scene, min_max);
  impl_->num_vertices = host.num_vertices;
  impl_->num_nets = host.num_nets;
  impl_->num_levels = host.num_levels;
  impl_->num_templates = host.templates.num_templates;
  impl_->num_cell_arcs = static_cast<int>(host.arc_from_vertex.size());
  impl_->num_wire_arcs = static_cast<int>(host.wire_from_vertex.size());
  impl_->num_endpoints = static_cast<int>(host.endpoint_vertices.size());
  impl_->pin_to_vertex = std::move(host.pin_to_vertex);
  impl_->built = false;
  impl_->timing_valid = false;
  impl_->invalidateHostCache();
  impl_->last_summary = LevelizedTimerSummary{};

#ifdef ENABLE_GPU
  if (impl_->use_gpu) {
    impl_->cpu_state.reset();
    impl_->gpu_state = std::make_unique<nldm::KokkosTimerState<GpuExecSpace>>();
    impl_->gpu_state->upload(host);
    impl_->built = true;
    return;
  }
  impl_->gpu_state.reset();
#endif
  impl_->cpu_state = std::make_unique<nldm::KokkosTimerState<CpuExecSpace>>();
  impl_->cpu_state->upload(host);
  impl_->built = true;
}

LevelizedTimerSummary LevelizedNldmTimer::updateTiming()
{
  if (!impl_ || !impl_->built) {
    return LevelizedTimerSummary{};
  }
  impl_->invalidateHostCache();
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    impl_->gpu_state->computeNetLoadCaps();
    impl_->gpu_state->runForwardPass();
    impl_->gpu_state->runBackwardPass();
    impl_->last_summary = impl_->gpu_state->computeEndpointSummary();
    impl_->timing_valid = true;
    return impl_->last_summary;
  }
#endif
  if (impl_->cpu_state) {
    impl_->cpu_state->computeNetLoadCaps();
    impl_->cpu_state->runForwardPass();
    impl_->cpu_state->runBackwardPass();
    impl_->last_summary = impl_->cpu_state->computeEndpointSummary();
    impl_->timing_valid = true;
  }
  return impl_->last_summary;
}

bool LevelizedNldmTimer::isBuilt() const
{
  return impl_ && impl_->built;
}

bool LevelizedNldmTimer::isGpuActive() const
{
  return impl_ && impl_->use_gpu;
}

const char* LevelizedNldmTimer::backendName() const
{
#ifdef ENABLE_GPU
  if (impl_ && impl_->use_gpu) {
    return GpuExecSpace::name();
  }
#endif
  return CpuExecSpace::name();
}

int LevelizedNldmTimer::numVertices() const
{
  return impl_ ? impl_->num_vertices : 0;
}

int LevelizedNldmTimer::numNets() const
{
  return impl_ ? impl_->num_nets : 0;
}

int LevelizedNldmTimer::numLevels() const
{
  return impl_ ? impl_->num_levels : 0;
}

int LevelizedNldmTimer::numTemplates() const
{
  return impl_ ? impl_->num_templates : 0;
}

int LevelizedNldmTimer::numCellArcs() const
{
  return impl_ ? impl_->num_cell_arcs : 0;
}

int LevelizedNldmTimer::numWireArcs() const
{
  return impl_ ? impl_->num_wire_arcs : 0;
}

int LevelizedNldmTimer::numEndpoints() const
{
  return impl_ ? impl_->num_endpoints : 0;
}

LevelizedTimerSummary LevelizedNldmTimer::summary() const
{
  return impl_ ? impl_->last_summary : LevelizedTimerSummary{};
}

float LevelizedNldmTimer::arrival(const Pin* pin, const RiseFall* rf) const
{
  if (!impl_ || !impl_->timing_valid || rf == nullptr) {
    return -kTimerInf;
  }
  const int32_t v = impl_->findVertex(pin);
  if (v < 0) {
    return -kTimerInf;
  }
  impl_->ensureHostCache();
  if (static_cast<size_t>(v) >= impl_->h_at_r.size()) {
    return -kTimerInf;
  }
  return (rf == RiseFall::rise()) ? impl_->h_at_r[v] : impl_->h_at_f[v];
}

float LevelizedNldmTimer::slew(const Pin* pin, const RiseFall* rf) const
{
  if (!impl_ || !impl_->timing_valid || rf == nullptr) {
    return 0.0f;
  }
  const int32_t v = impl_->findVertex(pin);
  if (v < 0) {
    return 0.0f;
  }
  impl_->ensureHostCache();
  if (static_cast<size_t>(v) >= impl_->h_slew_r.size()) {
    return 0.0f;
  }
  return (rf == RiseFall::rise()) ? impl_->h_slew_r[v] : impl_->h_slew_f[v];
}

float LevelizedNldmTimer::required(const Pin* pin, const RiseFall* rf) const
{
  if (!impl_ || !impl_->timing_valid || rf == nullptr) {
    return kTimerInf;
  }
  const int32_t v = impl_->findVertex(pin);
  if (v < 0) {
    return kTimerInf;
  }
  impl_->ensureHostCache();
  if (static_cast<size_t>(v) >= impl_->h_rat_r.size()) {
    return kTimerInf;
  }
  return (rf == RiseFall::rise()) ? impl_->h_rat_r[v] : impl_->h_rat_f[v];
}

float LevelizedNldmTimer::slack(const Pin* pin, const RiseFall* rf) const
{
  const float at = arrival(pin, rf);
  const float rat = required(pin, rf);
  if (at <= -kTimerValidThreshold || rat >= kTimerValidThreshold) {
    return kTimerInf;
  }
  return rat - at;
}

bool LevelizedNldmTimer::evaluateTemplate(const int template_id,
                                          const float in_slew,
                                          const float load_cap,
                                          float& delay,
                                          float& out_slew) const
{
  if (!impl_ || !impl_->built) {
    return false;
  }
  std::scoped_lock lock(impl_->query_mutex);
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    return impl_->gpu_state->evaluateTemplateSingle(
        template_id, in_slew, load_cap, delay, out_slew);
  }
#endif
  if (impl_->cpu_state) {
    return impl_->cpu_state->evaluateTemplateSingle(
        template_id, in_slew, load_cap, delay, out_slew);
  }
  return false;
}

}  // namespace sta

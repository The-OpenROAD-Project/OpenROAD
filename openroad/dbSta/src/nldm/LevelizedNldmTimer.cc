// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "db_sta/LevelizedNldmTimer.hh"

#include <Kokkos_Core.hpp>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "KokkosNldmKernels.hh"
#include "NldmTemplateTable.hh"
#include "sta/Transition.hh"

namespace sta {

namespace {

using CpuExecSpace = Kokkos::DefaultHostExecutionSpace;
#ifdef ENABLE_GPU
using GpuExecSpace = Kokkos::DefaultExecutionSpace;
#endif

}  // namespace

struct LevelizedNldmTimer::Impl
{
  dbSta* sta = nullptr;
  TimerBackend requested_backend = TimerBackend::kAuto;
  bool use_gpu = false;
  bool built = false;
  bool host_cache_valid = false;
  LevelizedTimerSummary last_summary;

  std::unordered_map<const Pin*, int32_t> pin_to_vertex;
  std::unique_ptr<nldm::KokkosTimerState<CpuExecSpace>> cpu_state;
#ifdef ENABLE_GPU
  std::unique_ptr<nldm::KokkosTimerState<GpuExecSpace>> gpu_state;
#endif

  // Lazily mirrored per-vertex timing results for host queries.
  std::vector<float> h_at_r;
  std::vector<float> h_at_f;
  std::vector<float> h_slew_r;
  std::vector<float> h_slew_f;
  std::vector<float> h_rat_r;
  std::vector<float> h_rat_f;

  void ensureHostCache()
  {
    if (host_cache_valid || !built) {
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
      host_cache_valid = true;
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
      host_cache_valid = true;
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

LevelizedNldmTimer::LevelizedNldmTimer(dbSta* const sta,
                                       const TimerBackend backend)
    : impl_(std::make_unique<Impl>())
{
  impl_->sta = sta;
  impl_->requested_backend = backend;
#ifdef ENABLE_GPU
  if (backend == TimerBackend::kGpu) {
    impl_->use_gpu = true;
  } else if (backend == TimerBackend::kAuto) {
    impl_->use_gpu = nldm::isGpuRuntimeEnabled();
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
  return nldm::isGpuRuntimeEnabled();
}

void LevelizedNldmTimer::build(const Scene* const scene,
                               const MinMax* const min_max)
{
  nldm::ensureKokkosInitialized();

  const LevelizedGraphHostData host
      = buildLevelizedNldmGraph(impl_->sta, scene, min_max);
  impl_->pin_to_vertex = host.pin_to_vertex;
  impl_->host_cache_valid = false;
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
  if (!impl_->built) {
    return LevelizedTimerSummary{};
  }
  impl_->host_cache_valid = false;
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    impl_->gpu_state->computeNetLoadCaps();
    impl_->gpu_state->runForwardPass();
    impl_->gpu_state->runBackwardPass();
    impl_->last_summary = impl_->gpu_state->computeEndpointSummary();
    return impl_->last_summary;
  }
#endif
  if (impl_->cpu_state) {
    impl_->cpu_state->computeNetLoadCaps();
    impl_->cpu_state->runForwardPass();
    impl_->cpu_state->runBackwardPass();
    impl_->last_summary = impl_->cpu_state->computeEndpointSummary();
  }
  return impl_->last_summary;
}

bool LevelizedNldmTimer::isBuilt() const
{
  return impl_->built;
}

bool LevelizedNldmTimer::isGpuActive() const
{
  return impl_->use_gpu;
}

const char* LevelizedNldmTimer::backendName() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu) {
    return "Kokkos::CUDA";
  }
#endif
  return "Kokkos::OpenMP";
}

int LevelizedNldmTimer::numVertices() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    return impl_->gpu_state->num_vertices;
  }
#endif
  return impl_->cpu_state ? impl_->cpu_state->num_vertices : 0;
}

int LevelizedNldmTimer::numNets() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    return impl_->gpu_state->num_nets;
  }
#endif
  return impl_->cpu_state ? impl_->cpu_state->num_nets : 0;
}

int LevelizedNldmTimer::numLevels() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    return impl_->gpu_state->num_levels;
  }
#endif
  return impl_->cpu_state ? impl_->cpu_state->num_levels : 0;
}

int LevelizedNldmTimer::numTemplates() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    return impl_->gpu_state->num_templates;
  }
#endif
  return impl_->cpu_state ? impl_->cpu_state->num_templates : 0;
}

int LevelizedNldmTimer::numCellArcs() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    return impl_->gpu_state->num_cell_arcs;
  }
#endif
  return impl_->cpu_state ? impl_->cpu_state->num_cell_arcs : 0;
}

int LevelizedNldmTimer::numWireArcs() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    return impl_->gpu_state->num_wire_arcs;
  }
#endif
  return impl_->cpu_state ? impl_->cpu_state->num_wire_arcs : 0;
}

int LevelizedNldmTimer::numEndpoints() const
{
#ifdef ENABLE_GPU
  if (impl_->use_gpu && impl_->gpu_state) {
    return impl_->gpu_state->num_endpoints;
  }
#endif
  return impl_->cpu_state ? impl_->cpu_state->num_endpoints : 0;
}

LevelizedTimerSummary LevelizedNldmTimer::summary() const
{
  return impl_->last_summary;
}

float LevelizedNldmTimer::arrival(const Pin* const pin,
                                  const RiseFall* const rf) const
{
  const int32_t v = impl_->findVertex(pin);
  if (v < 0 || rf == nullptr) {
    return -kTimerInf;
  }
  impl_->ensureHostCache();
  return (rf == RiseFall::rise()) ? impl_->h_at_r[v] : impl_->h_at_f[v];
}

float LevelizedNldmTimer::slew(const Pin* const pin,
                               const RiseFall* const rf) const
{
  const int32_t v = impl_->findVertex(pin);
  if (v < 0 || rf == nullptr) {
    return 0.0f;
  }
  impl_->ensureHostCache();
  return (rf == RiseFall::rise()) ? impl_->h_slew_r[v] : impl_->h_slew_f[v];
}

float LevelizedNldmTimer::required(const Pin* const pin,
                                   const RiseFall* const rf) const
{
  const int32_t v = impl_->findVertex(pin);
  if (v < 0 || rf == nullptr) {
    return kTimerInf;
  }
  impl_->ensureHostCache();
  return (rf == RiseFall::rise()) ? impl_->h_rat_r[v] : impl_->h_rat_f[v];
}

float LevelizedNldmTimer::slack(const Pin* const pin,
                                const RiseFall* const rf) const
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
  if (!impl_->built) {
    return false;
  }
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

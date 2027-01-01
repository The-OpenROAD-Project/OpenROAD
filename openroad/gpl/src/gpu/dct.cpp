// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2026, The OpenROAD Authors

// The density force is calculated by solving the Poisson equation.
// Derived from UCSD's DG-RePlAce (github.com/ABKGroup/DG-RePlAce,
// BSD-3-Clause, Copyright (c) The Regents of the University of California),
// via the Kokkos conversion in PR #5352. The Poisson solver itself was
// originally written by Jaekyung Im (jkim97@postech.ac.kr, POSTECH); we
// thank him for his contribution.

#include "dct.h"

#include <KokkosFFT.hpp>
#include <Kokkos_Core.hpp>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

#include "kokkosUtil.h"

namespace gpl {

namespace {

using ExecSpace = Kokkos::DefaultExecutionSpace;

// Execute FFTs directly on the default execution space (cuFFT when built with
// CUDA). Keep a Kokkos::Serial host fallback when CUDA is unavailable so @fftw
// stays single-threaded (matching Bazel's non-threaded @fftw build).
#if defined(KOKKOS_ENABLE_CUDA)
using FftExecSpace = ExecSpace;
#else
#if !defined(KOKKOS_ENABLE_SERIAL)
#error \
    "gpl's GPU FFT needs Kokkos built with the Serial backend to keep host FFTs single-threaded; the @kokkos registry module always enables it."
#endif
using FftExecSpace = Kokkos::Serial;
#endif

constexpr bool kSameFftExecSpace = std::is_same_v<ExecSpace, FftExecSpace>;
constexpr bool kDirectDeviceFft
    = Kokkos::SpaceAccessibility<FftExecSpace,
                                 ExecSpace::memory_space>::accessible;

using FftRealView2D = Kokkos::View<float**,
                                   Kokkos::LayoutRight,
                                   FftExecSpace,
                                   Kokkos::MemoryTraits<Kokkos::Unmanaged>>;
using FftComplexView2D = Kokkos::View<Kokkos::complex<float>**,
                                      Kokkos::LayoutRight,
                                      FftExecSpace,
                                      Kokkos::MemoryTraits<Kokkos::Unmanaged>>;
using FwdPlan
    = KokkosFFT::Plan<FftExecSpace, FftRealView2D, FftComplexView2D, 2>;
using BwdPlan
    = KokkosFFT::Plan<FftExecSpace, FftComplexView2D, FftRealView2D, 2>;

// Defensive guard: PoissonSolver's ctor validates power-of-2 dimensions at
// construction, so callers going through GpuFftBackend can't reach here
// with a bad N or M. Keep the per-function check as a safety net for any
// future caller of dct.cpp that bypasses PoissonSolver.
void requirePowerOf2Dims(int M, int N, const char* fn_name)
{
  if (!isPowerOf2(N) || !isPowerOf2(M)) {
    throw std::runtime_error(std::string(fn_name)
                             + ": input length is not a power of 2");
  }
}

template <typename ExecT, typename FftT>
void syncFftExec(const ExecT& exec, FftT& fft_exec)
{
  if constexpr (std::is_same_v<ExecT, FftT>) {
    fft_exec = exec;
  }
}

}  // namespace

struct DctPlanCache::Impl
{
  Impl(int m,
       int n,
       const Kokkos::View<float*>& work_real,
       const Kokkos::View<Kokkos::complex<float>*>& work_complex)
      : M(m), N(n)
  {
    requirePowerOf2Dims(M, N, "DctPlanCache");
    const std::size_t real_elems = static_cast<std::size_t>(M) * N;
    const std::size_t complex_elems
        = static_cast<std::size_t>(M) * ((N / 2) + 1);
    if (work_real.size() < real_elems || work_complex.size() < complex_elems) {
      throw std::runtime_error(
          "DctPlanCache: workspace views are smaller than M x N grid");
    }

    syncFftExec(exec, fft_exec);

    if constexpr (kDirectDeviceFft) {
      FftRealView2D real2d(work_real.data(), M, N);
      FftComplexView2D complex2d(work_complex.data(), M, (N / 2) + 1);
      fwd_plan = std::make_unique<FwdPlan>(fft_exec,
                                           real2d,
                                           complex2d,
                                           KokkosFFT::Direction::forward,
                                           KokkosFFT::axis_type<2>{-2, -1});
      bwd_plan = std::make_unique<BwdPlan>(fft_exec,
                                           complex2d,
                                           real2d,
                                           KokkosFFT::Direction::backward,
                                           KokkosFFT::axis_type<2>{-2, -1});
    } else {
      h_real_buf = Kokkos::View<float**, Kokkos::LayoutRight, FftExecSpace>(
          "dct_h_real", M, N);
      h_complex_buf
          = Kokkos::View<Kokkos::complex<float>**,
                         Kokkos::LayoutRight,
                         FftExecSpace>("dct_h_complex", M, (N / 2) + 1);
      FftRealView2D real2d(h_real_buf.data(), M, N);
      FftComplexView2D complex2d(h_complex_buf.data(), M, (N / 2) + 1);
      fwd_plan = std::make_unique<FwdPlan>(fft_exec,
                                           real2d,
                                           complex2d,
                                           KokkosFFT::Direction::forward,
                                           KokkosFFT::axis_type<2>{-2, -1});
      bwd_plan = std::make_unique<BwdPlan>(fft_exec,
                                           complex2d,
                                           real2d,
                                           KokkosFFT::Direction::backward,
                                           KokkosFFT::axis_type<2>{-2, -1});
    }
  }

  ~Impl()
  {
    // KokkosFFT::Plan::~Plan() calls cufftDestroy without fencing its
    // execution space, and async host-mirror deep_copies run on exec. Fence
    // before member destructors release plans and mirror buffers.
    exec.fence();
    if constexpr (!kSameFftExecSpace) {
      fft_exec.fence();
    }
  }

  int M;
  int N;
  ExecSpace exec;
  FftExecSpace fft_exec;
  std::unique_ptr<FwdPlan> fwd_plan;
  std::unique_ptr<BwdPlan> bwd_plan;
  Kokkos::View<float**, Kokkos::LayoutRight, FftExecSpace> h_real_buf;
  Kokkos::View<Kokkos::complex<float>**, Kokkos::LayoutRight, FftExecSpace>
      h_complex_buf;
};

DctPlanCache::DctPlanCache(
    int M,
    int N,
    const Kokkos::View<float*>& work_real,
    const Kokkos::View<Kokkos::complex<float>*>& work_complex)
    : impl_(std::make_unique<Impl>(M, N, work_real, work_complex))
{
}

DctPlanCache::~DctPlanCache() = default;
DctPlanCache::DctPlanCache(DctPlanCache&&) noexcept = default;
DctPlanCache& DctPlanCache::operator=(DctPlanCache&&) noexcept = default;

namespace {

const DctPlanCache::Impl* matchPlanCache(const DctPlanCache* plans,
                                         int M,
                                         int N)
{
  if (plans != nullptr && plans->impl() != nullptr && plans->impl()->M == M
      && plans->impl()->N == N) {
    return plans->impl();
  }
  return nullptr;
}

template <typename PlanType, typename InView, typename OutView>
void executeDirectFft(const ExecSpace& exec,
                      const DctPlanCache::Impl* cache,
                      const PlanType* cached_plan,
                      const InView& in,
                      const OutView& out,
                      KokkosFFT::Direction direction)
{
  if constexpr (!kSameFftExecSpace) {
    // Pre/post kernels run on exec (e.g., OpenMP or Threads) while FFT runs
    // on FftExecSpace (Serial); fence exec before reading `in`.
    exec.fence();
  }
  if (cached_plan != nullptr) {
    KokkosFFT::execute(*cached_plan, in, out, KokkosFFT::Normalization::none);
    if constexpr (!kSameFftExecSpace) {
      cache->fft_exec.fence();
    }
    return;
  }
  auto run_uncached = [&](const FftExecSpace& fft_space) {
    PlanType fftplan(
        fft_space, in, out, direction, KokkosFFT::axis_type<2>{-2, -1});
    KokkosFFT::execute(fftplan, in, out, KokkosFFT::Normalization::none);
    // KokkosFFT::Plan::~Plan() destroys the backend plan (e.g., cufftDestroy)
    // without fencing, so synchronize before fftplan goes out of scope.
    fft_space.fence();
  };
  if constexpr (kSameFftExecSpace) {
    run_uncached(exec);
  } else {
    run_uncached(FftExecSpace{});
  }
}

template <typename PlanType,
          typename ExecInView,
          typename ExecOutView,
          typename HostInBuf,
          typename HostOutBuf>
void executeHostMirroredFft(const ExecSpace& exec,
                            const DctPlanCache::Impl* cache,
                            const PlanType* cached_plan,
                            const ExecInView& in,
                            const ExecOutView& out,
                            const HostInBuf* h_in_buf,
                            const HostOutBuf* h_out_buf,
                            KokkosFFT::Direction direction)
{
  using HostInView = Kokkos::View<typename HostInBuf::non_const_value_type**,
                                  Kokkos::LayoutRight,
                                  FftExecSpace,
                                  Kokkos::MemoryTraits<Kokkos::Unmanaged>>;
  using HostOutView = Kokkos::View<typename HostOutBuf::non_const_value_type**,
                                   Kokkos::LayoutRight,
                                   FftExecSpace,
                                   Kokkos::MemoryTraits<Kokkos::Unmanaged>>;
  if (cached_plan != nullptr) {
    Kokkos::deep_copy(exec, *h_in_buf, in);
    exec.fence();
    HostInView h_in(h_in_buf->data(), in.extent(0), in.extent(1));
    HostOutView h_out(h_out_buf->data(), out.extent(0), out.extent(1));
    KokkosFFT::execute(
        *cached_plan, h_in, h_out, KokkosFFT::Normalization::none);
    if constexpr (!kSameFftExecSpace) {
      cache->fft_exec.fence();
    }
    Kokkos::deep_copy(exec, out, *h_out_buf);
  } else {
    exec.fence();
    FftExecSpace host_space;
    auto h_in = Kokkos::create_mirror_view_and_copy(host_space, in);
    auto h_out = Kokkos::create_mirror_view(host_space, out);
    KokkosFFT::Plan fftplan(
        host_space, h_in, h_out, direction, KokkosFFT::axis_type<2>{-2, -1});
    KokkosFFT::execute(fftplan, h_in, h_out, KokkosFFT::Normalization::none);
    host_space.fence();
    Kokkos::deep_copy(out, h_out);
  }
}

void executeForwardFft(int M,
                       int N,
                       const ExecSpace& exec,
                       const Kokkos::View<float*>& pre,
                       const Kokkos::View<Kokkos::complex<float>*>& fft,
                       const DctPlanCache::Impl* cache)
{
  if constexpr (kDirectDeviceFft) {
    FftRealView2D pre2d(pre.data(), M, N);
    FftComplexView2D fft2d(fft.data(), M, (N / 2) + 1);
    executeDirectFft(exec,
                     cache,
                     cache != nullptr ? cache->fwd_plan.get() : nullptr,
                     pre2d,
                     fft2d,
                     KokkosFFT::Direction::forward);
  } else {
    Kokkos::View<float**,
                 Kokkos::LayoutRight,
                 ExecSpace,
                 Kokkos::MemoryTraits<Kokkos::Unmanaged>>
        pre2d(pre.data(), M, N);
    Kokkos::View<Kokkos::complex<float>**,
                 Kokkos::LayoutRight,
                 ExecSpace,
                 Kokkos::MemoryTraits<Kokkos::Unmanaged>>
        fft2d(fft.data(), M, (N / 2) + 1);
    executeHostMirroredFft(exec,
                           cache,
                           cache != nullptr ? cache->fwd_plan.get() : nullptr,
                           pre2d,
                           fft2d,
                           cache != nullptr ? &cache->h_real_buf : nullptr,
                           cache != nullptr ? &cache->h_complex_buf : nullptr,
                           KokkosFFT::Direction::forward);
  }
}

void executeBackwardFft(int M,
                        int N,
                        const ExecSpace& exec,
                        const Kokkos::View<Kokkos::complex<float>*>& pre,
                        const Kokkos::View<float*>& ifft,
                        const DctPlanCache::Impl* cache)
{
  if constexpr (kDirectDeviceFft) {
    FftComplexView2D pre2d(pre.data(), M, (N / 2) + 1);
    FftRealView2D ifft2d(ifft.data(), M, N);
    executeDirectFft(exec,
                     cache,
                     cache != nullptr ? cache->bwd_plan.get() : nullptr,
                     pre2d,
                     ifft2d,
                     KokkosFFT::Direction::backward);
  } else {
    Kokkos::View<Kokkos::complex<float>**,
                 Kokkos::LayoutRight,
                 ExecSpace,
                 Kokkos::MemoryTraits<Kokkos::Unmanaged>>
        pre2d(pre.data(), M, (N / 2) + 1);
    Kokkos::View<float**,
                 Kokkos::LayoutRight,
                 ExecSpace,
                 Kokkos::MemoryTraits<Kokkos::Unmanaged>>
        ifft2d(ifft.data(), M, N);
    executeHostMirroredFft(exec,
                           cache,
                           cache != nullptr ? cache->bwd_plan.get() : nullptr,
                           pre2d,
                           ifft2d,
                           cache != nullptr ? &cache->h_complex_buf : nullptr,
                           cache != nullptr ? &cache->h_real_buf : nullptr,
                           KokkosFFT::Direction::backward);
  }
}

}  // namespace

void dct_2d_fft(const int M,
                const int N,
                const Kokkos::View<const Kokkos::complex<float>*>& expkM,
                const Kokkos::View<const Kokkos::complex<float>*>& expkN,
                const Kokkos::View<const float*>& input,
                const Kokkos::View<float*>& pre,
                const Kokkos::View<Kokkos::complex<float>*>& fft,
                const Kokkos::View<float*>& post,
                const DctPlanCache* plans)
{
  requirePowerOf2Dims(M, N, "dct_2d_fft");
  const DctPlanCache::Impl* cache = matchPlanCache(plans, M, N);
  const ExecSpace default_exec;
  const ExecSpace& exec = cache != nullptr ? cache->exec : default_exec;

  auto halfN = N / 2;
  Kokkos::parallel_for(
      Kokkos::MDRangePolicy<ExecSpace, Kokkos::Rank<2>>(exec, {0, 0}, {N, M}),
      KOKKOS_LAMBDA(const int wid, const int hid) {
        int index;
        int cond = (((hid & 1) == 0) << 1) | ((wid & 1) == 0);
        switch (cond) {
          case 0:
            index = INDEX((M << 1) - (hid + 1), N - ((wid + 1) >> 1), halfN);
            break;
          case 1:
            index = INDEX((M << 1) - (hid + 1), (wid >> 1), halfN);
            break;
          case 2:
            index = INDEX(hid, N - ((wid + 1) >> 1), halfN);
            break;
          case 3:
            index = INDEX(hid, (wid >> 1), halfN);
            break;
          default:
            Kokkos::abort("dct_2d_fft: unhandled cond");
            break;
        }
        pre[index] = input[INDEX(hid, wid, N)];
      });

  executeForwardFft(M, N, exec, pre, fft, cache);

  auto halfM = M / 2;
  auto two_over_MN = 2.0 / (M * N), four_over_MN = 4.0 / (M * N);
  Kokkos::parallel_for(
      Kokkos::MDRangePolicy<ExecSpace, Kokkos::Rank<2>>(
          exec, {0, 0}, {N / 2, M / 2}),
      KOKKOS_LAMBDA(const int wid, const int hid) {
        int cond = ((hid != 0) << 1) | (wid != 0);
        switch (cond) {
          case 0: {
            post[0] = fft[0].real() * four_over_MN;
            post[halfN]
                = RealPartOfMul(expkN[halfN], fft[halfN]) * four_over_MN;

            post[INDEX(halfM, 0, N)] = expkM[halfM].real()
                                       * fft[INDEX(halfM, 0, halfN + 1)].real()
                                       * four_over_MN;

            post[INDEX(halfM, halfN, N)]
                = expkM[halfM].real()
                  * RealPartOfMul(expkN[halfN],
                                  fft[INDEX(halfM, halfN, halfN + 1)])
                  * four_over_MN;
            break;
          }

          case 1: {
            Kokkos::complex<float> tmp;

            tmp = fft[wid];
            post[wid] = RealPartOfMul(expkN[wid], tmp) * four_over_MN;
            post[N - wid] = -ImaginaryPartOfMul(expkN[wid], tmp) * four_over_MN;

            tmp = fft[INDEX(halfM, wid, halfN + 1)];
            post[INDEX(halfM, wid, N)] = expkM[halfM].real()
                                         * RealPartOfMul(expkN[wid], tmp)
                                         * four_over_MN;
            post[INDEX(halfM, N - wid, N)]
                = -expkM[halfM].real() * ImaginaryPartOfMul(expkN[wid], tmp)
                  * four_over_MN;
            break;
          }

          case 2: {
            Kokkos::complex<float> tmp1, tmp2, tmp_up, tmp_down;
            tmp1 = fft[INDEX(hid, 0, halfN + 1)];
            tmp2 = fft[INDEX(M - hid, 0, halfN + 1)];
            tmp_up.real() = expkM[hid].real() * (tmp1.real() + tmp2.real())
                            + expkM[hid].imag() * (tmp2.imag() - tmp1.imag());
            tmp_down.real() = -expkM[hid].imag() * (tmp1.real() + tmp2.real())
                              + expkM[hid].real() * (tmp2.imag() - tmp1.imag());
            post[INDEX(hid, 0, N)] = tmp_up.real() * two_over_MN;
            post[INDEX(M - hid, 0, N)] = tmp_down.real() * two_over_MN;

            tmp1 = complexAdd(fft[INDEX(hid, halfN, halfN + 1)],
                              fft[INDEX(M - hid, halfN, halfN + 1)]);
            tmp2 = complexSubtract(fft[INDEX(hid, halfN, halfN + 1)],
                                   fft[INDEX(M - hid, halfN, halfN + 1)]);
            tmp_up.real() = expkM[hid].real() * tmp1.real()
                            - expkM[hid].imag() * tmp2.imag();
            tmp_up.imag() = expkM[hid].real() * tmp1.imag()
                            + expkM[hid].imag() * tmp2.real();
            tmp_down.real() = -expkM[hid].imag() * tmp1.real()
                              - expkM[hid].real() * tmp2.imag();
            tmp_down.imag() = -expkM[hid].imag() * tmp1.imag()
                              + expkM[hid].real() * tmp2.real();
            post[INDEX(hid, halfN, N)]
                = RealPartOfMul(expkN[halfN], tmp_up) * two_over_MN;
            post[INDEX(M - hid, halfN, N)]
                = RealPartOfMul(expkN[halfN], tmp_down) * two_over_MN;
            break;
          }

          case 3: {
            Kokkos::complex<float> tmp1, tmp2, tmp_up, tmp_down;
            tmp1 = complexAdd(fft[INDEX(hid, wid, halfN + 1)],
                              fft[INDEX(M - hid, wid, halfN + 1)]);
            tmp2 = complexSubtract(fft[INDEX(hid, wid, halfN + 1)],
                                   fft[INDEX(M - hid, wid, halfN + 1)]);
            tmp_up.real() = expkM[hid].real() * tmp1.real()
                            - expkM[hid].imag() * tmp2.imag();
            tmp_up.imag() = expkM[hid].real() * tmp1.imag()
                            + expkM[hid].imag() * tmp2.real();
            tmp_down.real() = -expkM[hid].imag() * tmp1.real()
                              - expkM[hid].real() * tmp2.imag();
            tmp_down.imag() = -expkM[hid].imag() * tmp1.imag()
                              + expkM[hid].real() * tmp2.real();
            post[INDEX(hid, wid, N)]
                = RealPartOfMul(expkN[wid], tmp_up) * two_over_MN;
            post[INDEX(M - hid, wid, N)]
                = RealPartOfMul(expkN[wid], tmp_down) * two_over_MN;
            post[INDEX(hid, N - wid, N)]
                = -ImaginaryPartOfMul(expkN[wid], tmp_up) * two_over_MN;
            post[INDEX(M - hid, N - wid, N)]
                = -ImaginaryPartOfMul(expkN[wid], tmp_down) * two_over_MN;
            break;
          }

          default:
            Kokkos::abort("dct_2d_fft post: unhandled cond");
            break;
        }
      });
}

void idct_2d_fft(
    const int M,
    const int N,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMForInverse,
    const Kokkos::View<const Kokkos::complex<float>*>& expkNForInverse,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMN1,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMN2,
    const Kokkos::View<const float*>& input,
    const Kokkos::View<Kokkos::complex<float>*>& pre,
    const Kokkos::View<float*>& ifft,
    const Kokkos::View<float*>& post,
    const DctPlanCache* plans)
{
  requirePowerOf2Dims(M, N, "idct_2d_fft");
  const DctPlanCache::Impl* cache = matchPlanCache(plans, M, N);
  const ExecSpace default_exec;
  const ExecSpace& exec = cache != nullptr ? cache->exec : default_exec;

  // For M >= 2 and N >= 2, the pre-processing kernel overwrites every entry
  // in the M x (N/2 + 1) complex buffer; avoid a blocking deep_copy(pre, 0).
  if (M < 2 || N < 2
      || pre.size() > static_cast<std::size_t>(M) * ((N / 2) + 1)) {
    Kokkos::deep_copy(exec, pre, 0);
  }

  auto halfM = M / 2, halfN = N / 2;
  Kokkos::parallel_for(
      Kokkos::MDRangePolicy<ExecSpace, Kokkos::Rank<2>>(
          exec, {0, 0}, {N / 2, M / 2}),
      KOKKOS_LAMBDA(const int wid, const int hid) {
        int cond = ((hid != 0) << 1) | (wid != 0);
        switch (cond) {
          case 0: {
            float tmp1;
            Kokkos::complex<float> tmp_up;

            pre[0].real() = input[0];
            pre[0].imag() = 0;

            tmp1 = input[halfN];
            tmp_up.real() = tmp1;
            tmp_up.imag() = tmp1;
            pre[halfN] = complexMulConj(expkNForInverse[halfN], tmp_up);

            tmp1 = input[INDEX(halfM, 0, N)];
            tmp_up.real() = tmp1;
            tmp_up.imag() = tmp1;
            pre[INDEX(halfM, 0, halfN + 1)]
                = complexMulConj(expkMForInverse[halfM], tmp_up);

            tmp1 = input[INDEX(halfM, halfN, N)];
            tmp_up.real() = 0;
            tmp_up.imag() = 2 * tmp1;
            pre[INDEX(halfM, halfN, halfN + 1)]
                = complexMulConj(expkMN1[halfM + halfN], tmp_up);
            break;
          }

          case 1: {
            Kokkos::complex<float> tmp_up;
            tmp_up.real() = input[wid];
            tmp_up.imag() = input[N - wid];
            pre[wid] = complexMulConj(expkNForInverse[wid], tmp_up);

            float tmp1 = input[INDEX(halfM, wid, N)];
            float tmp2 = input[INDEX(halfM, N - wid, N)];
            tmp_up.real() = tmp1 - tmp2;
            tmp_up.imag() = tmp1 + tmp2;
            pre[INDEX(halfM, wid, halfN + 1)]
                = complexMulConj(expkMN1[halfM + wid], tmp_up);
            break;
          }

          case 2: {
            float tmp1, tmp3;
            Kokkos::complex<float> tmp_up, tmp_down;

            tmp1 = input[INDEX(hid, 0, N)];
            tmp3 = input[INDEX(M - hid, 0, N)];
            tmp_down.real() = tmp3;
            tmp_down.imag() = tmp1;

            // two outputs are conjugate
            tmp_up = complexMul(expkMForInverse[M - hid], tmp_down);
            pre[INDEX(hid, 0, halfN + 1)] = tmp_up;
            pre[INDEX(M - hid, 0, halfN + 1)] = complexConj(tmp_up);

            tmp1 = input[INDEX(hid, halfN, N)];
            tmp3 = input[INDEX(M - hid, halfN, N)];
            tmp_up.real() = tmp1 - tmp3;
            tmp_up.imag() = tmp3 + tmp1;
            tmp_down.real() = tmp3 - tmp1;
            tmp_down.imag() = tmp1 + tmp3;

            pre[INDEX(hid, halfN, halfN + 1)]
                = complexMulConj(expkMN1[hid + halfN], tmp_up);
            pre[INDEX(M - hid, halfN, halfN + 1)]
                = complexMulConj(expkMN2[halfN - hid + (N - 1)], tmp_down);
            break;
          }

          case 3: {
            float tmp1 = input[INDEX(hid, wid, N)];
            float tmp2 = input[INDEX(hid, N - wid, N)];
            float tmp3 = input[INDEX(M - hid, wid, N)];
            float tmp4 = input[INDEX(M - hid, N - wid, N)];
            Kokkos::complex<float> tmp_up, tmp_down;
            tmp_up.real() = tmp1 - tmp4;
            tmp_up.imag() = tmp3 + tmp2;
            tmp_down.real() = tmp3 - tmp2;
            tmp_down.imag() = tmp1 + tmp4;

            pre[INDEX(hid, wid, halfN + 1)]
                = complexMulConj(expkMN1[hid + wid], tmp_up);
            pre[INDEX(M - hid, wid, halfN + 1)]
                = complexMulConj(expkMN2[wid - hid + (N - 1)], tmp_down);
            break;
          }

          default:
            Kokkos::abort("idct_2d_fft pre: unhandled cond");
            break;
        }
      });

  executeBackwardFft(M, N, exec, pre, ifft, cache);

  Kokkos::parallel_for(
      Kokkos::MDRangePolicy<ExecSpace, Kokkos::Rank<2>>(exec, {0, 0}, {N, M}),
      KOKKOS_LAMBDA(const int wid, const int hid) {
        int cond = ((hid < M / 2) << 1) | (wid < N / 2);
        int index;
        switch (cond) {
          case 0:
            index = INDEX(((M - hid) << 1) - 1, ((N - wid) << 1) - 1, N);
            break;
          case 1:
            index = INDEX(((M - hid) << 1) - 1, wid << 1, N);
            break;
          case 2:
            index = INDEX(hid << 1, ((N - wid) << 1) - 1, N);
            break;
          case 3:
            index = INDEX(hid << 1, wid << 1, N);
            break;
          default:
            Kokkos::abort("idct_2d_fft: unhandled cond");
            break;
        }
        post[index] = ifft[INDEX(hid, wid, N)];
      });
}

void idct_idxst(
    const int M,
    const int N,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMForInverse,
    const Kokkos::View<const Kokkos::complex<float>*>& expkNForInverse,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMN1,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMN2,
    const Kokkos::View<const float*>& input,
    const Kokkos::View<float*>& workSpaceReal1,
    const Kokkos::View<Kokkos::complex<float>*>& workSpaceComplex,
    const Kokkos::View<float*>& workSpaceReal2,
    const Kokkos::View<float*>& workSpaceReal3,
    const Kokkos::View<float*>& output,
    const DctPlanCache* plans)
{
  requirePowerOf2Dims(M, N, "idct_idxst");
  const DctPlanCache::Impl* cache = matchPlanCache(plans, M, N);
  const ExecSpace default_exec;
  const ExecSpace& exec = cache != nullptr ? cache->exec : default_exec;

  Kokkos::parallel_for(
      Kokkos::MDRangePolicy<ExecSpace, Kokkos::Rank<2>>(exec, {0, 0}, {N, M}),
      KOKKOS_LAMBDA(const int wid, const int hid) {
        int idx_in = INDEX(M - hid, wid, N);
        int idx_out = INDEX(hid, wid, N);

        if (hid == 0) {
          workSpaceReal1[idx_out] = 0;
        } else {
          workSpaceReal1[idx_out] = input[idx_in];
        }
      });

  idct_2d_fft(M,
              N,
              expkMForInverse,
              expkNForInverse,
              expkMN1,
              expkMN2,
              workSpaceReal1,
              workSpaceComplex,
              workSpaceReal2,
              workSpaceReal3,
              plans);

  Kokkos::parallel_for(
      Kokkos::MDRangePolicy<ExecSpace, Kokkos::Rank<2>>(exec, {0, 0}, {N, M}),
      KOKKOS_LAMBDA(const int wid, const int hid) {
        int idx = INDEX(hid, wid, N);

        if (hid % 2 == 0) {
          output[idx] = +workSpaceReal3[idx];
        } else {
          output[idx] = -workSpaceReal3[idx];
        }
      });
}

void idxst_idct(
    const int M,
    const int N,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMForInverse,
    const Kokkos::View<const Kokkos::complex<float>*>& expkNForInverse,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMN1,
    const Kokkos::View<const Kokkos::complex<float>*>& expkMN2,
    const Kokkos::View<const float*>& input,
    const Kokkos::View<float*>& workSpaceReal1,
    const Kokkos::View<Kokkos::complex<float>*>& workSpaceComplex,
    const Kokkos::View<float*>& workSpaceReal2,
    const Kokkos::View<float*>& workSpaceReal3,
    const Kokkos::View<float*>& output,
    const DctPlanCache* plans)
{
  requirePowerOf2Dims(M, N, "idxst_idct");
  const DctPlanCache::Impl* cache = matchPlanCache(plans, M, N);
  const ExecSpace default_exec;
  const ExecSpace& exec = cache != nullptr ? cache->exec : default_exec;

  Kokkos::parallel_for(
      Kokkos::MDRangePolicy<ExecSpace, Kokkos::Rank<2>>(exec, {0, 0}, {N, M}),
      KOKKOS_LAMBDA(const int wid, const int hid) {
        int idx_in = INDEX(hid, N - wid, N);
        int idx_out = INDEX(hid, wid, N);

        if (wid == 0) {
          workSpaceReal1[idx_out] = 0;
        } else {
          workSpaceReal1[idx_out] = input[idx_in];
        }
      });

  idct_2d_fft(M,
              N,
              expkMForInverse,
              expkNForInverse,
              expkMN1,
              expkMN2,
              workSpaceReal1,
              workSpaceComplex,
              workSpaceReal2,
              workSpaceReal3,
              plans);

  Kokkos::parallel_for(
      Kokkos::MDRangePolicy<ExecSpace, Kokkos::Rank<2>>(exec, {0, 0}, {N, M}),
      KOKKOS_LAMBDA(const int wid, const int hid) {
        int idx = INDEX(hid, wid, N);

        if (wid % 2 == 0) {
          output[idx] = +workSpaceReal3[idx];
        } else {
          output[idx] = -workSpaceReal3[idx];
        }
      });
}

}  // namespace gpl

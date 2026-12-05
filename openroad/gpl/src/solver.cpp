// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "solver.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace gpl {
namespace {

constexpr int kMaxBlocks = 128;
constexpr int64_t kRowCostWeight = 4;
constexpr double kDiagShift = 1e-6;
constexpr double kFloatEps = std::numeric_limits<float>::epsilon();
constexpr double kTolSq = kFloatEps * kFloatEps;

// Partition rows by (nnz + kRowCostWeight * rows) for thread-invariant sums.
std::vector<int> buildRowBlocks(int n, int64_t total_nnz, const int* outer)
{
  const int num_blocks = std::min(kMaxBlocks, n);
  std::vector<int> bounds(num_blocks + 1, n);
  bounds[0] = 0;
  const int64_t total_cost = total_nnz + kRowCostWeight * n;
  for (int i = 0, b = 1; i < n && b < num_blocks; ++i) {
    while (b < num_blocks
           && outer[i] + kRowCostWeight * i >= (total_cost * b) / num_blocks) {
      bounds[b++] = i;
    }
  }
  return bounds;
}

// Eigen symbols come from solver.h's "Eigen/*" headers; Eigen has no
// IWYU-mappable headers for misc-include-cleaner.
// NOLINTBEGIN(misc-include-cleaner)
float solveAxis(const int maxSolverIter,
                SMatrix& placeInstForceMatrix,
                const Eigen::VectorXf& fixedInstForceVec,
                Eigen::VectorXf& instLocVec,
                const int threads)
{
  // With no pin or locked cell holding a position in an axis, the right-hand
  // side is zero and the solve would collapse the cells together. Keep the
  // current positions instead.
  if (fixedInstForceVec.squaredNorm() == 0) {
    return 0;
  }
  const auto n = static_cast<int>(placeInstForceMatrix.rows());
  placeInstForceMatrix.makeCompressed();
  const auto* outer = placeInstForceMatrix.outerIndexPtr();
  const auto* inner = placeInstForceMatrix.innerIndexPtr();
  const float* vals = placeInstForceMatrix.valuePtr();
  float* x_ptr = instLocVec.data();
  const auto bounds = buildRowBlocks(n, placeInstForceMatrix.nonZeros(), outer);
  const int num_blocks = static_cast<int>(bounds.size()) - 1;
  std::vector<double> r(n);
  std::vector<double> z(n);
  std::vector<double> p(n);
  std::vector<double> q(n);
  std::vector<double> inv_diag(n);
  std::vector<double> dx(n, 0.0);
  std::vector<std::array<double, 3>> blk(num_blocks);
  const int max_iters = maxSolverIter > 0 ? maxSolverIter : n;
  float final_res = std::numeric_limits<float>::quiet_NaN();
  double b_norm2 = 0.0;
  double r_norm2 = 0.0;
  double rz_old = 0.0;
  double alpha = 0.0;
  double beta = 0.0;
  bool failed = false;
  bool done = false;
  auto sum_blk = [&](const int k) {
    double s = 0.0;
    for (const auto& v : blk) {
      s += v[k];
    }
    return s;
  };

#pragma omp parallel num_threads(std::clamp(threads, 1, num_blocks))
  {
#pragma omp for schedule(static)
    for (int b = 0; b < num_blocks; ++b) {
      std::array<double, 3> loc{};
      for (int i = bounds[b]; i < bounds[b + 1]; ++i) {
        double ax = 0.0;
        double diag = 0.0;
        for (auto idx = outer[i]; idx < outer[i + 1]; ++idx) {
          ax += static_cast<double>(vals[idx]) * x_ptr[inner[idx]];
          diag += (inner[idx] == i) ? vals[idx] : 0.0;
        }
        const double bi = fixedInstForceVec[i];
        r[i] = bi - ax;
        // Small diagonal shift keeps the matrix positive definite.
        const double d = diag + kDiagShift;
        inv_diag[i] = d != 0.0 ? 1.0 / d : 1.0;
        p[i] = z[i] = inv_diag[i] * r[i];
        loc[0] += bi * bi;
        loc[1] += r[i] * r[i];
        loc[2] += r[i] * z[i];
      }
      blk[b] = loc;
    }
#pragma omp single
    {
      b_norm2 = sum_blk(0);
      r_norm2 = sum_blk(1);
      rz_old = sum_blk(2);
    }
    const double threshold = kTolSq * r_norm2;
    for (int iter = 0; iter < max_iters && r_norm2 > threshold; ++iter) {
#pragma omp for schedule(static)
      for (int b = 0; b < num_blocks; ++b) {
        double pq_loc = 0.0;
        for (int i = bounds[b]; i < bounds[b + 1]; ++i) {
          double sum = kDiagShift * p[i];
          for (auto idx = outer[i]; idx < outer[i + 1]; ++idx) {
            sum += static_cast<double>(vals[idx]) * p[inner[idx]];
          }
          q[i] = sum;
          pq_loc += p[i] * sum;
        }
        blk[b][0] = pq_loc;
      }
#pragma omp single
      {
        const double pq = sum_blk(0);
        if (!std::isfinite(pq) || pq <= 0.0) {
          failed = (pq != 0.0);
          done = true;
        } else {
          alpha = rz_old / pq;
        }
      }
      if (done) {
        break;
      }
#pragma omp for schedule(static)
      for (int b = 0; b < num_blocks; ++b) {
        double r2_loc = 0.0;
        double rz_loc = 0.0;
        for (int i = bounds[b]; i < bounds[b + 1]; ++i) {
          dx[i] += alpha * p[i];
          r[i] -= alpha * q[i];
          z[i] = inv_diag[i] * r[i];
          r2_loc += r[i] * r[i];
          rz_loc += r[i] * z[i];
        }
        blk[b][1] = r2_loc;
        blk[b][2] = rz_loc;
      }
#pragma omp single
      {
        r_norm2 = sum_blk(1);
        const double rz_new = sum_blk(2);
        if (!std::isfinite(r_norm2) || r_norm2 <= threshold
            || iter + 1 >= max_iters || rz_old == 0.0) {
          failed = !std::isfinite(r_norm2);
          done = true;
        } else {
          beta = rz_new / rz_old;
          rz_old = rz_new;
        }
      }
      if (done) {
        break;
      }
#pragma omp for schedule(static)
      for (int b = 0; b < num_blocks; ++b) {
        for (int i = bounds[b]; i < bounds[b + 1]; ++i) {
          p[i] = z[i] + beta * p[i];
        }
      }
    }
    if (!failed) {
#pragma omp single nowait
      final_res = static_cast<float>(std::sqrt(r_norm2 / b_norm2));
#pragma omp for schedule(static)
      for (int b = 0; b < num_blocks; ++b) {
        for (int i = bounds[b]; i < bounds[b + 1]; ++i) {
          x_ptr[i] = static_cast<float>(static_cast<double>(x_ptr[i]) + dx[i]);
        }
      }
    }
  }
  return final_res;
}
// NOLINTEND(misc-include-cleaner)

}  // namespace

ResidualError cpuSparseSolve(int maxSolverIter,
                             int iter,
                             SMatrix& placeInstForceMatrixX,
                             Eigen::VectorXf& fixedInstForceVecX,
                             Eigen::VectorXf& instLocVecX,
                             SMatrix& placeInstForceMatrixY,
                             Eigen::VectorXf& fixedInstForceVecY,
                             Eigen::VectorXf& instLocVecY,
                             utl::Logger* logger,
                             int threads)
{
  const auto solve = [&](SMatrix& m, const Eigen::VectorXf& b, auto& x) {
    return solveAxis(maxSolverIter, m, b, x, threads);
  };
  return {
      .x = solve(placeInstForceMatrixX, fixedInstForceVecX, instLocVecX),
      .y = solve(placeInstForceMatrixY, fixedInstForceVecY, instLocVecY),
  };
}
}  // namespace gpl

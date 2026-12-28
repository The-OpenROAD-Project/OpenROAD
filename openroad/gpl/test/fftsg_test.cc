// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Checks the Ooura cosine and sine transforms (fftsg.cpp, fftsg2d.cpp)
// against their definitions, summed directly in double precision.
//
// The routines take different code paths above 4, 8, 32, 128 and 512 points,
// and the forward and inverse directions use different butterflies, so every
// power-of-two length from 2 up to the placer's largest bin grid (2048) is
// checked in both directions.  The density solve's own tests (fft_test.cc)
// can't stand in for these: dividing by kx^2 + ky^2 hides errors in the high
// frequencies, and its grids stop at 32 bins.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include "gtest/gtest.h"
#include "openroad/gpl/src/fft.h"

namespace gpl {
namespace {

enum class Kind
{
  kCosine,
  kSine,
};

// The transform of `a` by the definitions in fftsg.cpp:
//   DCT  (isgn < 0):  C[k] = sum_{j=0..n-1} a[j] cos(pi (j + 1/2) k / n)
//   IDCT (isgn >= 0): C[k] = sum_{j=0..n-1} a[j] cos(pi j (k + 1/2) / n)
//   DST  (isgn < 0):  S[k] = sum_{j=0..n-1} a[j] sin(pi (j + 1/2) k / n),
//                     0 < k <= n, with S[n] stored in slot 0
//   IDST (isgn >= 0): S[k] = sum_{j=1..n} A[j] sin(pi j (k + 1/2) / n),
//                     with A[n] read from slot 0
std::vector<double> reference(const Kind kind,
                              const int isgn,
                              const std::vector<double>& a)
{
  const int64_t n = static_cast<int64_t>(a.size());
  // The phase is in units of pi / (2n), reduced mod 4n so that cos and sin
  // stay accurate for long transforms.
  const auto trig = [n, kind](const int64_t phase) {
    const double angle
        = std::numbers::pi * static_cast<double>(phase % (4 * n)) / (2.0 * n);
    return kind == Kind::kCosine ? std::cos(angle) : std::sin(angle);
  };
  const bool sine = kind == Kind::kSine;
  std::vector<double> out(n, 0.0);
  for (int64_t k = 0; k < n; k++) {
    const int64_t kk = (sine && isgn < 0 && k == 0) ? n : k;
    for (int64_t j = 0; j < n; j++) {
      const int64_t jj = (sine && isgn >= 0 && j == 0) ? n : j;
      const int64_t phase = isgn < 0 ? (2 * jj + 1) * kk : jj * (2 * kk + 1);
      out[k] += a[j] * trig(phase);
    }
  }
  return out;
}

// Uniform values in [-1, 1], already rounded to float so that the reference
// and the float routines see the same input.
std::vector<double> randomValues(const std::size_t size, const unsigned seed)
{
  std::mt19937 rng(seed);
  std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
  std::vector<double> values(size);
  for (double& v : values) {
    v = dist(rng);
  }
  return values;
}

// The largest difference, relative to the largest expected magnitude; infinite
// if any result is not finite.
double relativeError(const std::vector<double>& expected,
                     const std::vector<double>& actual)
{
  double scale = 1.0;
  double error = 0.0;
  for (std::size_t i = 0; i < expected.size(); i++) {
    const double difference = std::abs(expected[i] - actual[i]);
    if (!std::isfinite(difference)) {
      return std::numeric_limits<double>::infinity();
    }
    scale = std::max(scale, std::abs(expected[i]));
    error = std::max(error, difference);
  }
  return error / scale;
}

// Table sizes from the usage notes in fftsg.cpp and fftsg2d.cpp, with room to
// spare: ip needs 2 + sqrt(n) entries and w needs n * 3 / 2.
struct Tables
{
  explicit Tables(const int n)
      : ip(3 + static_cast<int>(std::sqrt(n)), 0), w(n * 3 / 2 + 1, 0.0f)
  {
  }
  std::vector<int> ip;
  std::vector<float> w;
};

constexpr double kTolerance = 1e-5;

using Case1d = std::tuple<Kind, int, int>;  // kind, isgn, length

class Transform1dTest : public ::testing::TestWithParam<Case1d>
{
};

TEST_P(Transform1dTest, MatchesDefinition)
{
  const auto [kind, isgn, n] = GetParam();
  const std::vector<double> input = randomValues(n, n);

  std::vector<float> data(input.begin(), input.end());
  Tables tables(n);
  if (kind == Kind::kCosine) {
    ddct(n, isgn, data.data(), tables.ip.data(), tables.w.data());
  } else {
    ddst(n, isgn, data.data(), tables.ip.data(), tables.w.data());
  }

  const std::vector<double> actual(data.begin(), data.end());
  EXPECT_LE(relativeError(reference(kind, isgn, input), actual), kTolerance);
}

std::string name1d(const ::testing::TestParamInfo<Case1d>& info)
{
  const auto [kind, isgn, n] = info.param;
  return std::string(isgn < 0 ? "" : "Inverse")
         + (kind == Kind::kCosine ? "Dct" : "Dst") + std::to_string(n);
}

INSTANTIATE_TEST_SUITE_P(
    Lengths,
    Transform1dTest,
    ::testing::Combine(
        ::testing::Values(Kind::kCosine, Kind::kSine),
        ::testing::Values(-1, 1),
        ::testing::Values(2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048)),
    name1d);

using Transform2d = void (*)(int, int, int, float**, float*, int*, float*);

struct Case2d
{
  std::string name;
  Transform2d transform;
  Kind kind1;  // along the first index (x in the placer)
  Kind kind2;  // along the second index (y)
  int isgn;
  int n1;
  int n2;
};

class Transform2dTest : public ::testing::TestWithParam<Case2d>
{
};

// The 2D routines apply the 1D transform along each index, so the reference
// is the 1D reference applied to every row and then every column.
TEST_P(Transform2dTest, MatchesDefinition)
{
  const Case2d& c = GetParam();
  const std::vector<double> input
      = randomValues(static_cast<std::size_t>(c.n1) * c.n2, c.n1 * 4096 + c.n2);

  std::vector<double> expected = input;
  for (int i = 0; i < c.n1; i++) {
    const auto row = expected.begin() + static_cast<std::ptrdiff_t>(i) * c.n2;
    const std::vector<double> out
        = reference(c.kind2, c.isgn, std::vector<double>(row, row + c.n2));
    std::ranges::copy(out, row);
  }
  for (int j = 0; j < c.n2; j++) {
    std::vector<double> column(c.n1);
    for (int i = 0; i < c.n1; i++) {
      column[i] = expected[static_cast<std::size_t>(i) * c.n2 + j];
    }
    column = reference(c.kind1, c.isgn, column);
    for (int i = 0; i < c.n1; i++) {
      expected[static_cast<std::size_t>(i) * c.n2 + j] = column[i];
    }
  }

  std::vector<float> data(input.begin(), input.end());
  std::vector<float*> rows(c.n1);
  for (int i = 0; i < c.n1; i++) {
    rows[i] = data.data() + static_cast<std::size_t>(i) * c.n2;
  }
  Tables tables(std::max(c.n1, c.n2));
  c.transform(c.n1,
              c.n2,
              c.isgn,
              rows.data(),
              nullptr,
              tables.ip.data(),
              tables.w.data());

  const std::vector<double> actual(data.begin(), data.end());
  EXPECT_LE(relativeError(expected, actual), kTolerance);
}

// The shapes cover the column pass's branches for n2 > 4, n2 == 4 and
// n2 == 2, and tables shared by two different lengths, as in the placer.
std::vector<Case2d> cases2d()
{
  struct Shape
  {
    int n1;
    int n2;
  };
  const Shape shapes[] = {
      {.n1 = 2048, .n2 = 4},
      {.n1 = 4, .n2 = 2048},
      {.n1 = 512, .n2 = 2},
      {.n1 = 16, .n2 = 1024},
      {.n1 = 128, .n2 = 64},
  };
  struct Function
  {
    std::string name;
    Transform2d transform;
    Kind kind1;
    Kind kind2;
  };
  const Function functions[] = {
      {
          .name = "Ddct2d",
          .transform = ddct2d,
          .kind1 = Kind::kCosine,
          .kind2 = Kind::kCosine,
      },
      {
          .name = "Ddsct2d",
          .transform = ddsct2d,
          .kind1 = Kind::kSine,
          .kind2 = Kind::kCosine,
      },
      {
          .name = "Ddcst2d",
          .transform = ddcst2d,
          .kind1 = Kind::kCosine,
          .kind2 = Kind::kSine,
      },
  };

  std::vector<Case2d> cases;
  for (const Function& f : functions) {
    for (const int isgn : {-1, 1}) {
      for (const Shape& s : shapes) {
        cases.push_back({
            .name = f.name + (isgn < 0 ? "" : "Inverse") + std::to_string(s.n1)
                    + "x" + std::to_string(s.n2),
            .transform = f.transform,
            .kind1 = f.kind1,
            .kind2 = f.kind2,
            .isgn = isgn,
            .n1 = s.n1,
            .n2 = s.n2,
        });
      }
    }
  }
  return cases;
}

INSTANTIATE_TEST_SUITE_P(Shapes,
                         Transform2dTest,
                         ::testing::ValuesIn(cases2d()),
                         [](const ::testing::TestParamInfo<Case2d>& info) {
                           return info.param.name;
                         });

}  // namespace
}  // namespace gpl

// SPDX-License-Identifier: BSD-3-Clause
#include "bazel/mull/smoke_math.h"

namespace mull_smoke {

int clamp_add(int a, int b, int max_val)
{
  int sum = a + b;
  if (sum < 0) {
    return -1;
  }
  if (sum > max_val) {
    return max_val + 1;
  }
  return sum;
}

}  // namespace mull_smoke

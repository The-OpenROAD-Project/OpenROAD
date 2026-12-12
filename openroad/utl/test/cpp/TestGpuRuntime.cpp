// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "gtest/gtest.h"
#include "utl/GpuRuntime.h"

namespace utl {

namespace {

TEST(TestGpuRuntime, ParseGpuEnabledEnv)
{
  EXPECT_TRUE(parseGpuEnabledEnv(nullptr));
  EXPECT_TRUE(parseGpuEnabledEnv("1"));
  EXPECT_TRUE(parseGpuEnabledEnv("true"));
  EXPECT_TRUE(parseGpuEnabledEnv("TRUE"));
  EXPECT_TRUE(parseGpuEnabledEnv("yes"));
  EXPECT_TRUE(parseGpuEnabledEnv("on"));

  EXPECT_FALSE(parseGpuEnabledEnv(""));
  EXPECT_FALSE(parseGpuEnabledEnv("0"));
  EXPECT_FALSE(parseGpuEnabledEnv("off"));
  EXPECT_FALSE(parseGpuEnabledEnv("OFF"));
  EXPECT_FALSE(parseGpuEnabledEnv("false"));
  EXPECT_FALSE(parseGpuEnabledEnv("False"));
  EXPECT_FALSE(parseGpuEnabledEnv("no"));
  EXPECT_FALSE(parseGpuEnabledEnv("NO"));
}

TEST(TestGpuRuntime, SetAndGetKokkosNumThreads)
{
  const int orig = getKokkosNumThreads();
  EXPECT_EQ(getKokkosPoolThreads(), 0);

  EXPECT_TRUE(setKokkosNumThreads(4));
  EXPECT_EQ(getKokkosNumThreads(), 4);

  EXPECT_TRUE(setKokkosNumThreads(1));
  EXPECT_EQ(getKokkosNumThreads(), 1);

  EXPECT_TRUE(setKokkosNumThreads(0));
  EXPECT_EQ(getKokkosNumThreads(), 0);

  EXPECT_TRUE(setKokkosNumThreads(-3));
  EXPECT_EQ(getKokkosNumThreads(), 0);

  setKokkosNumThreads(orig);
}

}  // namespace

}  // namespace utl

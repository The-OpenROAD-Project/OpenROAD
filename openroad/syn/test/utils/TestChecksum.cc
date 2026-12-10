// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for deterministic 64-bit checksum primitives.

#include <cstdint>
#include <string>

#include "gtest/gtest.h"
#include "syn/utils/Checksum.h"

namespace syn::test {
namespace {

using ::syn::checksumBytes;
using ::syn::checksumCombine;
using ::syn::checksumMix;
using ::syn::kChecksumSeed;

TEST(ChecksumTest, MixAndCombineAreDeterministicAndOrderDependent)
{
  EXPECT_EQ(checksumMix(0), checksumMix(0));
  EXPECT_NE(checksumMix(0), checksumMix(1));
  EXPECT_EQ(checksumCombine(kChecksumSeed, 42),
            checksumCombine(kChecksumSeed, 42));

  const uint64_t ab = checksumCombine(checksumCombine(kChecksumSeed, 1), 2);
  const uint64_t ba = checksumCombine(checksumCombine(kChecksumSeed, 2), 1);
  EXPECT_NE(ab, ba);
}

TEST(ChecksumTest, BytesHandlesEmptyShortWordAndMultiWordInputs)
{
  const uint64_t empty = checksumBytes(kChecksumSeed, "");
  const uint64_t short_a = checksumBytes(kChecksumSeed, "abc");
  const uint64_t short_b = checksumBytes(kChecksumSeed, "abd");
  const uint64_t exact_8 = checksumBytes(kChecksumSeed, "12345678");
  const uint64_t multi_11 = checksumBytes(kChecksumSeed, "123456789ab");
  const uint64_t multi_11_diff = checksumBytes(kChecksumSeed, "123456789ac");

  EXPECT_EQ(empty, checksumBytes(kChecksumSeed, ""));
  EXPECT_NE(empty, short_a);
  EXPECT_NE(short_a, short_b);
  EXPECT_NE(exact_8, multi_11);
  EXPECT_NE(multi_11, multi_11_diff);

  // Embedded NUL bytes and trailing NUL bytes affect the checksum.
  const std::string with_nul("abc\0", 4);
  EXPECT_NE(short_a, checksumBytes(kChecksumSeed, with_nul));

  // Changing seed changes the output.
  EXPECT_NE(checksumBytes(kChecksumSeed, "12345678"),
            checksumBytes(kChecksumSeed + 1, "12345678"));
}

}  // namespace
}  // namespace syn::test

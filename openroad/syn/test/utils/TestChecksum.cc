// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for deterministic 64-bit checksum primitives.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "gtest/gtest.h"
#include "syn/utils/Checksum.h"

namespace syn::test {
namespace {

using ::syn::checksumBytes;
using ::syn::checksumCombine;
using ::syn::checksumMix;
using ::syn::kChecksumSeed;

TEST(ChecksumTest, MixAndCombineMatchReferenceValuesAndOrderDependence)
{
  EXPECT_EQ(checksumMix(0), 0x0000000000000000ULL);
  EXPECT_EQ(checksumMix(1), 0x5692161d100b05e5ULL);
  EXPECT_EQ(checksumMix(0x123456789abcdef0ULL), 0x9629f58e8ec5b906ULL);
  EXPECT_EQ(checksumMix(0xffffffffffffffffULL), 0xb4d055fcf2cbbd7bULL);
  EXPECT_NE(checksumMix(0), checksumMix(1));

  EXPECT_EQ(checksumCombine(0, 0), 0xe220a8397b1dcdafULL);
  EXPECT_EQ(checksumCombine(kChecksumSeed, 0), 0xac2148d9c5bb8f75ULL);
  EXPECT_EQ(checksumCombine(kChecksumSeed, 1), 0xaf428f66f5558871ULL);
  EXPECT_EQ(checksumCombine(0x123456789abcdef0ULL, 0xfedcba9876543210ULL),
            0xfc10ef2950f9e99cULL);
  EXPECT_EQ(checksumCombine(kChecksumSeed, 42),
            checksumCombine(kChecksumSeed, 42));
  EXPECT_NE(checksumCombine(checksumCombine(kChecksumSeed, 1), 2),
            checksumCombine(checksumCombine(kChecksumSeed, 2), 1));
}

TEST(ChecksumTest, BytesMatchesLittleEndianChunksSeedNulAndAvalanche)
{
  const uint64_t empty = checksumBytes(kChecksumSeed, "");
  const uint64_t short_a = checksumBytes(kChecksumSeed, "abc");
  EXPECT_EQ(empty, checksumBytes(kChecksumSeed, ""));
  EXPECT_NE(empty, short_a);
  EXPECT_NE(short_a, checksumBytes(kChecksumSeed, "abd"));
  EXPECT_NE(short_a,
            checksumBytes(kChecksumSeed, std::string_view("abc\0", 4)));
  EXPECT_NE(checksumBytes(kChecksumSeed, "12345678"),
            checksumBytes(kChecksumSeed, "123456789ab"));
  EXPECT_NE(checksumBytes(kChecksumSeed, "123456789ab"),
            checksumBytes(kChecksumSeed, "123456789ac"));
  EXPECT_NE(checksumBytes(kChecksumSeed, "12345678"),
            checksumBytes(kChecksumSeed + 1, "12345678"));

  // Exact little-endian 8-byte chunk + zero-padded tail contract with high-bit
  // bytes (>= 0x80), NUL padding, and single-bit avalanche at every position.
  constexpr std::array<size_t, 9> kLengths = {0, 1, 7, 8, 9, 15, 16, 17, 24};
  constexpr uint64_t kSeed = 0x123456789abcdef0ULL;
  for (const size_t len : kLengths) {
    std::string data(len, '\0');
    for (size_t i = 0; i < len; ++i) {
      data[i] = static_cast<char>((0x85u + 19u * i) & 0xffu);
    }

    uint64_t expected = checksumCombine(kSeed, len);
    for (size_t offset = 0; offset < len; offset += 8) {
      uint64_t word = 0;
      const size_t chunk = (len - offset < 8) ? (len - offset) : 8;
      for (size_t b = 0; b < chunk; ++b) {
        const uint8_t byte = static_cast<uint8_t>(data[offset + b]);
        word |= static_cast<uint64_t>(byte) << (8u * b);
      }
      expected = checksumCombine(expected, word);
    }
    const uint64_t actual = checksumBytes(kSeed, data);
    EXPECT_EQ(actual, expected) << "length=" << len;
    EXPECT_EQ(actual, checksumBytes(kSeed, data)) << "determinism len=" << len;

    std::string padded = data;
    padded.push_back('\0');
    EXPECT_NE(actual, checksumBytes(kSeed, padded)) << "nul-pad len=" << len;

    for (size_t pos = 0; pos < len; ++pos) {
      for (const uint8_t mask : {uint8_t{0x01}, uint8_t{0x80}}) {
        std::string flipped = data;
        flipped[pos]
            = static_cast<char>(static_cast<uint8_t>(flipped[pos]) ^ mask);
        EXPECT_NE(checksumBytes(kSeed, flipped), actual)
            << "len=" << len << " pos=" << pos << " mask=" << int{mask};
      }
    }
  }
}

}  // namespace
}  // namespace syn::test

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"
#include "syn/lir/Ids.h"
#include "syn/lir/NameInterner.h"

namespace syn::test {
namespace {

using ::syn::lir::NameId;
using ::syn::lir::NameInterner;
using ::syn::lir::TableMode;

TEST(NameInternerTest, ModesInternFindContainsAndReadOnlyLookups)
{
  NameInterner names;
  EXPECT_TRUE(names.isReadOnly());
  EXPECT_FALSE(names.isWritable());
  EXPECT_FALSE(names.isConcurrentWrite());
  EXPECT_FALSE(names.find("clk").isValid());
  EXPECT_FALSE(names.contains(NameId(0)));

  names.setMode(TableMode::kConcurrentWrite);
  EXPECT_FALSE(names.isReadOnly());
  EXPECT_TRUE(names.isWritable());
  EXPECT_TRUE(names.isConcurrentWrite());

  names.setMode(TableMode::kExclusiveWrite);
  EXPECT_TRUE(names.isWritable());
  EXPECT_FALSE(names.isConcurrentWrite());
  EXPECT_FALSE(names.find("missing").isValid());
  EXPECT_EQ(names.size(), 0u);

  const NameId clk = names.intern("clk");
  EXPECT_TRUE(clk.isValid());
  EXPECT_TRUE(names.contains(clk));
  EXPECT_FALSE(names.contains(NameId(1)));
  EXPECT_FALSE(names.contains(NameId()));
  EXPECT_EQ(names.intern("clk"), clk);
  EXPECT_EQ(names.find("clk"), clk);
  EXPECT_EQ(names.name(clk), "clk");

  // Read-only mode allows existing lookups and rejects misses without adding.
  names.setMode(TableMode::kReadOnly);
  EXPECT_TRUE(names.isReadOnly());
  EXPECT_EQ(names.intern("clk"), clk);
  EXPECT_EQ(names.find("clk"), clk);
  EXPECT_FALSE(names.find("rst").isValid());
  EXPECT_EQ(names.name(clk), "clk");
  EXPECT_EQ(names.size(), 1u);

  names.setMode(TableMode::kExclusiveWrite);
  const NameId rst = names.intern("rst");
  EXPECT_TRUE(rst.isValid());
  EXPECT_NE(clk, rst);
  EXPECT_EQ(names.name(rst), "rst");
  EXPECT_EQ(names.size(), 2u);
}

TEST(NameInternerTest, EmptyLargeStringsAndVarintChunkBoundaries)
{
  NameInterner names;
  names.setMode(TableMode::kExclusiveWrite);
  const std::string large(100000, 'x');
  const NameId empty = names.intern("");
  const NameId big = names.intern(large);
  const NameId small = names.intern("after_large");
  EXPECT_EQ(names.name(empty), "");
  EXPECT_EQ(names.name(big), large);
  EXPECT_EQ(names.name(small), "after_large");

  // Large string inserted into an empty interner followed by small and large.
  NameInterner large_first;
  large_first.setMode(TableMode::kExclusiveWrite);
  const std::string huge1(5000, 'a');
  const std::string huge2(5000, 'b');
  const NameId id_h1 = large_first.intern(huge1);
  const NameId id_s1 = large_first.intern("small_after_huge");
  const NameId id_h2 = large_first.intern(huge2);
  const NameId id_s2 = large_first.intern("another_small");
  EXPECT_EQ(large_first.name(id_h1), huge1);
  EXPECT_EQ(large_first.name(id_s1), "small_after_huge");
  EXPECT_EQ(large_first.name(id_h2), huge2);
  EXPECT_EQ(large_first.name(id_s2), "another_small");

  // Lengths around 1-, 2-, and 3-byte varint and chunk boundaries.
  NameInterner varints;
  varints.setMode(TableMode::kExclusiveWrite);
  std::vector<std::string> texts;
  for (const int length :
       {0, 1, 127, 128, 129, 1000, 16383, 16384, 16385, 300000}) {
    texts.emplace_back(static_cast<size_t>(length),
                       static_cast<char>('a' + length % 26));
    texts.push_back(absl::StrCat("small", length));
  }
  std::vector<NameId> ids;
  ids.reserve(texts.size());
  for (const std::string& text : texts) {
    ids.push_back(varints.intern(text));
  }
  for (size_t i = 0; i < texts.size(); ++i) {
    ASSERT_EQ(varints.name(ids[i]), texts[i]) << i;
    ASSERT_EQ(varints.find(texts[i]), ids[i]) << i;
  }
}

TEST(NameInternerTest, DenseIdsManyNamesAndSmallFootprint)
{
  NameInterner dense;
  dense.setMode(TableMode::kExclusiveWrite);
  for (int i = 0; i < 1000; ++i) {
    ASSERT_EQ(dense.intern(absl::StrCat("n", i)),
              NameId(static_cast<uint32_t>(i)));
  }
  EXPECT_EQ(dense.intern("n500"), NameId(500));
  EXPECT_EQ(dense.intern("new"), NameId(1000));

  constexpr int kMany = 12000;
  const std::string path = absl::StrCat("top/", std::string(80, 'h'), "/u");
  NameInterner many;
  many.setMode(TableMode::kExclusiveWrite);
  std::vector<NameId> ids;
  ids.reserve(kMany);
  for (int i = 0; i < kMany; ++i) {
    ids.push_back(many.intern(absl::StrCat(path, i, "/net")));
  }
  for (int i = 0; i < kMany; ++i) {
    ASSERT_EQ(many.name(ids[i]), absl::StrCat(path, i, "/net"));
  }
  const absl::flat_hash_set<NameId> unique(ids.begin(), ids.end());
  EXPECT_EQ(unique.size(), ids.size());
  EXPECT_GT(many.memoryBytes(), size_t{kMany} * 10);

  EXPECT_LT(NameInterner().memoryBytes(), 1024u);
  NameInterner footprint;
  footprint.setMode(TableMode::kExclusiveWrite);
  constexpr int kFootprint = 16000;
  size_t text_bytes = 0;
  for (int i = 0; i < kFootprint; ++i) {
    const std::string text = absl::StrCat("top/u", i, "/net");
    text_bytes += text.size();
    footprint.intern(text);
  }
  EXPECT_LT((footprint.memoryBytes() - text_bytes) / kFootprint, 40u)
      << footprint.memoryBytes();
}

TEST(NameInternerTest, InternPrefixedJoinsPrefixAndLeaf)
{
  NameInterner names;
  names.setMode(TableMode::kExclusiveWrite);
  const NameId leaf = names.intern("q");
  const NameId path = names.internPrefixed("u1/u2/", leaf);
  EXPECT_EQ(names.name(path), "u1/u2/q");
  EXPECT_EQ(names.find("u1/u2/q"), path);
  EXPECT_EQ(names.internPrefixed("u1/u2/", leaf), path);
  EXPECT_EQ(names.internPrefixed("", leaf), leaf);

  const NameId longer = names.internPrefixed(std::string(300, 'p'), leaf);
  EXPECT_EQ(names.name(longer), std::string(300, 'p') + "q");

  // Prefix aliasing an existing interned view.
  const NameId pfx = names.intern("u0/");
  EXPECT_EQ(names.name(names.internPrefixed(names.name(pfx), leaf)), "u0/q");

  names.setMode(TableMode::kReadOnly);
  EXPECT_EQ(names.internPrefixed("u1/u2/", leaf), path);
}

TEST(NameInternerTest, ChecksumIsCanonicalAndDistinguishesEmptyFromInvalid)
{
  NameInterner a;
  NameInterner b;
  a.setMode(TableMode::kExclusiveWrite);
  b.setMode(TableMode::kExclusiveWrite);
  EXPECT_EQ(a.checksum(NameId::invalid()), uint64_t{0});

  b.intern("padding_name");
  const NameId empty_a = a.intern("");
  const NameId empty_b = b.intern("");
  const NameId clk_a = a.intern("clk");
  const NameId clk_b = b.intern("clk");
  const NameId rst_a = a.intern("rst");
  ASSERT_NE(clk_a, clk_b);

  EXPECT_NE(a.checksum(empty_a), uint64_t{0});
  EXPECT_EQ(a.checksum(empty_a), b.checksum(empty_b));
  EXPECT_EQ(a.checksum(clk_a), b.checksum(clk_b));
  EXPECT_NE(a.checksum(clk_a), a.checksum(rst_a));
  EXPECT_NE(a.checksum(clk_a), a.checksum(empty_a));
}

}  // namespace
}  // namespace syn::test

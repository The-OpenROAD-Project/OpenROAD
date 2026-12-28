// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Unit tests for NetNamePriority ranking, generated-name classification, and
// deterministic tie-breakers.

#include <array>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "syn/lir/Design.h"
#include "syn/lir/Ids.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/NetNamePriority.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/SourceLoc.h"

namespace syn::test {
namespace {

using ::syn::lir::Design;
using ::syn::lir::isGeneratedNetName;
using ::syn::lir::isPreferredNetName;
using ::syn::lir::NameId;
using ::syn::lir::NameInterner;
using ::syn::lir::NetNameCandidate;
using ::syn::lir::netNameConstraintRank;
using ::syn::lir::NetNamePriorityRank;
using ::syn::lir::ObjAttributes;
using ::syn::lir::SourceLoc;

void expectStrictlyPreferred(const NetNameCandidate& better,
                             const NetNameCandidate& worse,
                             const NameInterner* names)
{
  EXPECT_TRUE(isPreferredNetName(better, worse, names));
  EXPECT_FALSE(isPreferredNetName(worse, better, names));
}

TEST(NetNamePriorityTest, ConstraintRankIgnoresInstanceConstrainedBit)
{
  EXPECT_EQ(netNameConstraintRank(ObjAttributes().setFrozen()),
            NetNamePriorityRank::kFrozen);
  EXPECT_EQ(netNameConstraintRank(ObjAttributes().setFrozenLocked()),
            NetNamePriorityRank::kFrozen);
  EXPECT_EQ(netNameConstraintRank(ObjAttributes().setFrozen().setKeepValue()),
            NetNamePriorityRank::kFrozen);
  EXPECT_EQ(netNameConstraintRank(ObjAttributes().setKeepValue()),
            NetNamePriorityRank::kKeepValue);
  for (const ObjAttributes attr : {
           ObjAttributes().setPinsFrozen(),
           ObjAttributes().setConstrained(),
           ObjAttributes().setDontTouch(),
           ObjAttributes().setSizeOnly(),
           ObjAttributes().setKeepHierarchy(),
           ObjAttributes(),
       }) {
    EXPECT_EQ(netNameConstraintRank(attr), NetNamePriorityRank::kNormal);
  }
}

TEST(NetNamePriorityTest, GeneratedNetNameClassificationAndDigitBounds)
{
  constexpr auto kGenerated = std::to_array<std::string_view>({
      "",
      "$",
      "$tmp_a",
      "$abc$123",
      "_0_",
      "_9_",
      "_42_",
      "lir_net_0",
      "lir_net_9",
      "lir_net_42",
      "lir_net_0[1][2]",
      "lir_net_/",
      "u0/",
      "u0/_42_",
      "u0/sub/$abc$123",
      "u0/lir_net_7",
      "_42_[0]",
      "u0/_42_[3][0]",
      "u0/_42_[-1]",
      "u0/$tmp[0]",
      "u0/lir_net_7[0]",
      R"(a\\/_0_)",
  });
  for (const std::string_view s : kGenerated) {
    EXPECT_TRUE(isGeneratedNetName(s)) << s;
  }

  constexpr auto kUser = std::to_array<std::string_view>({
      R"(foo\/_0_)", R"(a\\\/_0_)", R"(u0/_42_\[0\])",
      "_",           "_._",         "_:_",
      "_foo_",       "__",          "_0_bar",
      "foo_0_",      "a_sig",       "n1",
      "net1",        "net_1",       "w0",
      "lir_net_",    "lir_net_.",   "lir_net_:",
      "lir_net_foo", "lir_net_0_a", "u0/[0]",
  });
  for (const std::string_view s : kUser) {
    EXPECT_FALSE(isGeneratedNetName(s)) << s;
  }

  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const NameId gen = design.names().intern("u0/_123_[0]");
  const NameId user = design.names().intern("u0/sig[0]");
  EXPECT_TRUE(isGeneratedNetName(gen, &design.names()));
  EXPECT_FALSE(isGeneratedNetName(user, &design.names()));
  EXPECT_FALSE(isGeneratedNetName(gen, nullptr));
  EXPECT_FALSE(isGeneratedNetName(NameId(), &design.names()));
  EXPECT_FALSE(isGeneratedNetName(NameId(9998), &design.names()));
}

TEST(NetNamePriorityTest, PriorityOrderSourceLocAndStrictWeakOrdering)
{
  Design design(kCheckWellFormed);
  const Design::ExclusiveWriteScope write(design);
  const NameInterner* names = &design.names();
  const NameId file_a = design.names().intern("a.sv");
  const NameId file_b = design.names().intern("b.sv");
  const NameId sig_a = design.names().intern("a_sig");
  const NameId sig_z = design.names().intern("z_sig");
  const NameId gen_a = design.names().intern("$tmp_a");
  const NameId uninterned_file(9999);
  const NameId uninterned_name(9998);

  // 1-2. Named always beats unnamed, even when the unnamed candidate is
  // protected; among named candidates, constraint_rank beats all lower
  // criteria.
  const NetNameCandidate frozen{
      .name = gen_a,
      .constraint_rank = NetNamePriorityRank::kFrozen,
      .alias_depth = 5,
      .is_generated = true,
      .tie_breaker = 9,
  };
  const NetNameCandidate keep{
      .name = sig_a,
      .loc = SourceLoc(file_a, 1),
      .constraint_rank = NetNamePriorityRank::kKeepValue,
      .tie_breaker = 1,
  };
  const NetNameCandidate normal{.name = sig_a, .loc = SourceLoc(file_a, 1)};
  const NetNameCandidate unnamed_frozen{
      .loc = SourceLoc(file_a, 1),
      .constraint_rank = NetNamePriorityRank::kFrozen,
      .tie_breaker = 1,
  };
  const NetNameCandidate unnamed_keep{
      .loc = SourceLoc(file_a, 1),
      .constraint_rank = NetNamePriorityRank::kKeepValue,
      .tie_breaker = 1,
  };
  expectStrictlyPreferred(
      {.name = gen_a, .alias_depth = 4, .is_generated = true, .tie_breaker = 9},
      {.loc = SourceLoc(file_a, 1), .tie_breaker = 1},
      names);
  expectStrictlyPreferred(normal, unnamed_frozen, names);
  expectStrictlyPreferred(normal, unnamed_keep, names);
  expectStrictlyPreferred(unnamed_frozen, unnamed_keep, names);
  expectStrictlyPreferred(frozen, keep, names);
  expectStrictlyPreferred(keep, normal, names);

  // 3. Shorter alias_depth beats user name and earlier SourceLoc.
  expectStrictlyPreferred(
      {
          .name = gen_a,
          .loc = SourceLoc(file_b, 99),
          .is_generated = true,
          .tie_breaker = 9,
      },
      {
          .name = sig_a,
          .loc = SourceLoc(file_a, 1),
          .alias_depth = 1,
          .tie_breaker = 1,
      },
      names);

  // 4. User name beats generated name.
  expectStrictlyPreferred({.name = sig_z, .alias_depth = 1, .tie_breaker = 9},
                          {
                              .name = gen_a,
                              .loc = SourceLoc(file_a, 1),
                              .alias_depth = 1,
                              .is_generated = true,
                              .tie_breaker = 1,
                          },
                          names);

  // 5. Same-file line order (known > 0 beats unknown 0), cross-file filename
  // order, valid/interned loc vs invalid/uninterned loc, and names == nullptr.
  const NetNameCandidate line_10{
      .name = sig_z,
      .loc = SourceLoc(file_b, 10),
      .tie_breaker = 9,
  };
  const NetNameCandidate line_20{
      .name = sig_a,
      .loc = SourceLoc(file_b, 20),
      .tie_breaker = 1,
  };
  const NetNameCandidate line_0{.name = sig_a, .loc = SourceLoc(file_b, 0)};
  expectStrictlyPreferred(line_10, line_20, names);
  expectStrictlyPreferred(line_20, line_0, names);
  expectStrictlyPreferred(line_20, line_10, nullptr);

  const NetNameCandidate early_file{
      .name = sig_z,
      .loc = SourceLoc(file_a, 99),
      .tie_breaker = 9,
  };
  const NetNameCandidate late_file{
      .name = sig_a,
      .loc = SourceLoc(file_b, 1),
      .tie_breaker = 1,
  };
  expectStrictlyPreferred(early_file, late_file, names);
  expectStrictlyPreferred(late_file, early_file, nullptr);

  const NetNameCandidate with_loc0{
      .name = sig_a,
      .loc = SourceLoc(file_a, 0),
      .tie_breaker = 10,
  };
  expectStrictlyPreferred(with_loc0, {.name = sig_a, .tie_breaker = 1}, names);
  expectStrictlyPreferred(
      with_loc0,
      {.name = sig_a, .loc = SourceLoc(uninterned_file, 1), .tie_breaker = 1},
      names);

  // 6. Interned name beats uninterned, alphabetical beats tie_breaker, then
  // tie_breaker decides; identical candidates are irreflexive.
  expectStrictlyPreferred({.name = sig_a, .tie_breaker = 10},
                          {.name = uninterned_name, .tie_breaker = 1},
                          names);
  expectStrictlyPreferred(
      {.name = sig_a, .loc = SourceLoc(file_a, 5), .tie_breaker = 10},
      {.name = sig_z, .loc = SourceLoc(file_a, 5), .tie_breaker = 1},
      names);
  const NetNameCandidate same_low{.name = sig_a, .tie_breaker = 1};
  expectStrictlyPreferred(same_low, {.name = sig_a, .tie_breaker = 2}, names);
  EXPECT_FALSE(isPreferredNetName(same_low, same_low, names));

  // Strict weak ordering (irreflexivity, asymmetry, transitivity) holds for
  // both interned and null interner across mixed candidates.
  const std::vector<NetNameCandidate> mixed = {
      {.name = sig_a, .loc = SourceLoc(file_a, 20), .tie_breaker = 1},
      {.name = sig_z, .loc = SourceLoc(file_b, 10), .tie_breaker = 2},
      {.name = sig_a, .loc = SourceLoc(file_a, 10), .tie_breaker = 3},
      {
          .name = uninterned_name,
          .loc = SourceLoc(uninterned_file, 5),
          .tie_breaker = 4,
      },
      {.name = sig_a, .loc = SourceLoc(file_a, 0), .tie_breaker = 5},
      {.name = sig_z, .tie_breaker = 6},
  };
  for (const NameInterner* interner :
       {names, static_cast<const NameInterner*>(nullptr)}) {
    for (const NetNameCandidate& a : mixed) {
      EXPECT_FALSE(isPreferredNetName(a, a, interner));
      for (const NetNameCandidate& b : mixed) {
        const bool ab = isPreferredNetName(a, b, interner);
        EXPECT_FALSE(ab && isPreferredNetName(b, a, interner));
        for (const NetNameCandidate& c : mixed) {
          if (ab && isPreferredNetName(b, c, interner)) {
            EXPECT_TRUE(isPreferredNetName(a, c, interner));
          }
        }
      }
    }
  }
}

}  // namespace
}  // namespace syn::test

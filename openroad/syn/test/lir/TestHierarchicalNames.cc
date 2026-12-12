// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// lir/HierarchicalNames.h: escaping, splitting and round trips.

#include <optional>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "syn/lir/HierarchicalNames.h"

namespace syn::test {
namespace {

using ::syn::lir::appendEscapedName;
using ::syn::lir::escapeName;
using ::syn::lir::findValidTrailingBusBracket;
using ::syn::lir::formatRegInstName;
using ::syn::lir::kHierSeparator;
using ::syn::lir::kNameEscape;
using ::syn::lir::leafName;
using ::syn::lir::splitPath;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

TEST(HierarchicalNamesTest, MatchesOpenStaDefaults)
{
  EXPECT_EQ(kHierSeparator, '/');
  EXPECT_EQ(kNameEscape, '\\');
}

TEST(HierarchicalNamesTest, EscapesSeparatorAndEscape)
{
  EXPECT_EQ(escapeName("q"), "q");
  EXPECT_EQ(escapeName("q[3]"), "q\\[3\\]");
  EXPECT_EQ(escapeName("a/b"), "a\\/b");
  EXPECT_EQ(escapeName("a\\b"), "a\\\\b");
  EXPECT_EQ(escapeName(""), "");
  std::string path = "u1/";
  appendEscapedName(path, "x/y");
  EXPECT_EQ(path, "u1/x\\/y");
  std::string path2 = "u1/";
  appendEscapedName(path2, "x[0]");
  EXPECT_EQ(path2, "u1/x\\[0\\]");
}

TEST(HierarchicalNamesTest, EscapedBracketsDistinctFromAppendedBusSubscripts)
{
  const std::string escaped = escapeName("w/esc[0]");
  EXPECT_EQ(escaped, R"(w\/esc\[0\])");
  EXPECT_EQ(findValidTrailingBusBracket(escaped), std::nullopt);
  EXPECT_EQ(formatRegInstName(escaped), R"(w\/esc\[0\]_reg)");

  const std::string indexed = escaped + "[3]";
  EXPECT_EQ(findValidTrailingBusBracket(indexed), escaped.size());
  EXPECT_EQ(formatRegInstName(indexed), R"(w\/esc\[0\]_reg[3])");
}

TEST(HierarchicalNamesTest, FormatRegInstNameAppliesTemplateToLeafOnly)
{
  EXPECT_EQ(formatRegInstName("q"), "q_reg");
  EXPECT_EQ(formatRegInstName("r[4]"), "r_reg[4]");
  EXPECT_EQ(formatRegInstName("u/q", "ff_%s_inst%s"), "u/ff_q_inst");
  EXPECT_EQ(formatRegInstName("u/q[3]", "ff_%s_inst%s"), "u/ff_q_inst[3]");
  EXPECT_EQ(formatRegInstName("u/sub/mem[3][2]", "ff_%s_inst%s"),
            "u/sub/ff_mem_inst[3][2]");
  // Escaped '/' inside the leaf component is NOT a hierarchy separator,
  // whereas an escaped backslash immediately before '/' leaves '/' unescaped.
  EXPECT_EQ(formatRegInstName(R"(u_a/u_leaf/n\/x\[0\])", "ff_%s_inst%s"),
            R"(u_a/u_leaf/ff_n\/x\[0\]_inst)");
  EXPECT_EQ(formatRegInstName(R"(u_a/n\/x\[0\][2])", "ff_%s_inst%s"),
            R"(u_a/ff_n\/x\[0\]_inst[2])");
  EXPECT_EQ(formatRegInstName(R"(a\\/q)", "ff_%s_inst%s"), R"(a\\/ff_q_inst)");
  EXPECT_EQ(formatRegInstName(R"(a\\\/q)", "ff_%s_inst%s"),
            R"(ff_a\\\/q_inst)");
  EXPECT_EQ(formatRegInstName(R"(a\\[0])", "ff_%s_inst%s"),
            R"(ff_a\\_inst[0])");
  EXPECT_EQ(formatRegInstName(R"(a\\\[0\])", "ff_%s_inst%s"),
            R"(ff_a\\\[0\]_inst)");
  // Non-empty suffix after the second %s, single-%s, and literal-suffix
  // templates also preserve parent prefix and subscripts.
  EXPECT_EQ(formatRegInstName("u/q[3]", "ff_%s%s_q"), "u/ff_q[3]_q");
  EXPECT_EQ(formatRegInstName("u/q[3]", "ff_%s_inst"), "u/ff_q_inst[3]");
  EXPECT_EQ(formatRegInstName("u/q", "_ff"), "u/q_ff");
  EXPECT_EQ(formatRegInstName("u/q[3]", "_ff"), "u/q_ff[3]");
  EXPECT_EQ(formatRegInstName("", "ff_%s_inst%s"), "");
  // Negative bus indices are valid subscripts, while [-], [-0], [-01], etc.
  // are rejected.
  EXPECT_EQ(findValidTrailingBusBracket("q[-4]"), 1u);
  EXPECT_EQ(formatRegInstName("q[-4]"), "q_reg[-4]");
  EXPECT_EQ(formatRegInstName("u/a[-1][-2]", "ff_%s_inst%s"),
            "u/ff_a_inst[-1][-2]");
  EXPECT_EQ(findValidTrailingBusBracket("q[-]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("q[-0]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("q[-01]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("q[--4]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("[-4]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("q[-123456789]"), 1u);
  EXPECT_EQ(findValidTrailingBusBracket("q[-1234567890]"), std::nullopt);
  EXPECT_EQ(formatRegInstName("q[-0]"), "q[-0]_reg");
  EXPECT_EQ(formatRegInstName("q[-]"), "q[-]_reg");
  // Positive malformed brackets, empty leaf after '/', and trailing '/' cases.
  EXPECT_EQ(findValidTrailingBusBracket("q[]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("q[01]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("q[abc]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("q[123456789]"), 1u);
  EXPECT_EQ(findValidTrailingBusBracket("q[1234567890]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket("u/[0]"), std::nullopt);
  EXPECT_EQ(findValidTrailingBusBracket(R"(u\/[0])"), 3u);
  EXPECT_EQ(formatRegInstName("u/"), "u/");
  EXPECT_EQ(formatRegInstName("u/[0]"), "u/[0]_reg");
}

TEST(HierarchicalNamesTest, LeafNameRespectsEscapes)
{
  EXPECT_EQ(leafName(""), "");
  EXPECT_EQ(leafName("q"), "q");
  EXPECT_EQ(leafName("u0/q[3]"), "q[3]");
  EXPECT_EQ(leafName("u0/sub/_42_"), "_42_");
  EXPECT_EQ(leafName("u0/"), "");
  // Escaped '/' belongs to the leaf; escaped '\\' before '/' leaves '/' active.
  EXPECT_EQ(leafName(R"(foo\/_0_)"), R"(foo\/_0_)");
  EXPECT_EQ(leafName(R"(u0/foo\/_0_)"), R"(foo\/_0_)");
  EXPECT_EQ(leafName(R"(a\\/_0_)"), "_0_");
  EXPECT_EQ(leafName(R"(a\\\/_0_)"), R"(a\\\/_0_)");
}

TEST(HierarchicalNamesTest, SplitsAndUnescapes)
{
  EXPECT_THAT(splitPath(""), IsEmpty());
  EXPECT_THAT(splitPath("q"), ElementsAre("q"));
  EXPECT_THAT(splitPath("u1/u2/q[3]"), ElementsAre("u1", "u2", "q[3]"));
  EXPECT_THAT(splitPath("u\\/0/x\\\\y"), ElementsAre("u/0", "x\\y"));
  EXPECT_THAT(splitPath("u_a/u_leaf/i\\/x\\[0\\]"),
              ElementsAre("u_a", "u_leaf", "i/x[0]"));
  EXPECT_THAT(splitPath(R"(a\\/b)"), ElementsAre("a\\", "b"));
  EXPECT_THAT(splitPath(R"(a\\\/b)"), ElementsAre(R"(a\/b)"));
  EXPECT_THAT(splitPath(R"(a\\\\/b)"), ElementsAre(R"(a\\)", "b"));
  EXPECT_THAT(splitPath("a/"), ElementsAre("a", ""));
  EXPECT_THAT(splitPath("a\\"), ElementsAre("a\\"));  // trailing escape
}

TEST(HierarchicalNamesTest, ComposedPathsRoundTrip)
{
  const std::vector<std::string> segments
      = {"top", "u/0", "plain", "back\\slash", "q[7]"};
  std::string path;
  for (const std::string& segment : segments) {
    if (!path.empty()) {
      path.push_back(kHierSeparator);
    }
    appendEscapedName(path, segment);
  }
  EXPECT_EQ(splitPath(path), segments);
}

}  // namespace
}  // namespace syn::test

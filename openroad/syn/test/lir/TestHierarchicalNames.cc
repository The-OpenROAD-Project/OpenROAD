// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// lir/HierarchicalNames.h: escaping, splitting and round trips.

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/HierarchicalNames.h"

namespace syn::test {
namespace {

using ::syn::lir::appendEscapedName;
using ::syn::lir::BitRange;
using ::syn::lir::escapeName;
using ::syn::lir::findValidTrailingBusBracket;
using ::syn::lir::formatRegInstName;
using ::syn::lir::kDefaultRegNameTemplate;
using ::syn::lir::kHierSeparator;
using ::syn::lir::kNameEscape;
using ::syn::lir::leafName;
using ::syn::lir::splitPath;
using ::syn::lir::unescapeName;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

TEST(HierarchicalNamesTest, EscapesDefaultsAndAppendedBrackets)
{
  EXPECT_EQ(kHierSeparator, '/');
  EXPECT_EQ(kNameEscape, '\\');

  EXPECT_EQ(escapeName("q"), "q");
  EXPECT_EQ(escapeName("q[3]"), "q\\[3\\]");
  EXPECT_EQ(escapeName("a/b"), "a\\/b");
  EXPECT_EQ(escapeName("a\\b"), "a\\\\b");
  EXPECT_EQ(escapeName(""), "");

  for (const std::string_view name :
       {"", "q", "q[3]", "a/b", R"(a\b)", R"(\[/])"}) {
    EXPECT_EQ(unescapeName(escapeName(name)), name);
  }
  EXPECT_EQ(unescapeName(R"(a\[0\][3])"), "a[0][3]");
  EXPECT_EQ(unescapeName(R"(a\)"), R"(a\)");

  std::string path = "u1/";
  appendEscapedName(path, "x/y");
  EXPECT_EQ(path, "u1/x\\/y");
  std::string path2 = "u1/";
  appendEscapedName(path2, "x[0]");
  EXPECT_EQ(path2, "u1/x\\[0\\]");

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
  EXPECT_EQ(formatRegInstName("q[-4]"), "q_reg[-4]");
  EXPECT_EQ(formatRegInstName("q[-0]"), "q[-0]_reg");
  EXPECT_EQ(formatRegInstName("q[-]"), "q[-]_reg");
  EXPECT_EQ(formatRegInstName("u/"), "u/");
  EXPECT_EQ(formatRegInstName("u/[0]"), "u/[0]_reg");
  EXPECT_EQ(formatRegInstName(R"(a\/)"), R"(a\/_reg)");

  constexpr auto kCustom
      = std::to_array<std::pair<std::string_view, std::string_view>>({
          {"u/q", "u/ff_q_inst"},
          {"u/q[3]", "u/ff_q_inst[3]"},
          {"u/sub/mem[3][2]", "u/sub/ff_mem_inst[3][2]"},
          {R"(u_a/u_leaf/n\/x\[0\])", R"(u_a/u_leaf/ff_n\/x\[0\]_inst)"},
          {R"(u_a/n\/x\[0\][2])", R"(u_a/ff_n\/x\[0\]_inst[2])"},
          {R"(a\\/q)", R"(a\\/ff_q_inst)"},
          {R"(a\\\/q)", R"(ff_a\\\/q_inst)"},
          {R"(a\\[0])", R"(ff_a\\_inst[0])"},
          {R"(a\\\[0\])", R"(ff_a\\\[0\]_inst)"},
          {"u/a[-1][-2]", "u/ff_a_inst[-1][-2]"},
      });
  for (const auto [input, expected] : kCustom) {
    EXPECT_EQ(formatRegInstName(input, "ff_%s_inst%s"), expected) << input;
  }
  EXPECT_EQ(formatRegInstName("", "ff_%s_inst%s"), "");
  EXPECT_EQ(formatRegInstName("u/q[3]", "ff_%s%s_q"), "u/ff_q[3]_q");
  EXPECT_EQ(formatRegInstName("u/q[3]", "ff_%s_inst"), "u/ff_q_inst[3]");
  EXPECT_EQ(formatRegInstName("u/q", "_ff"), "u/q_ff");
  EXPECT_EQ(formatRegInstName("u/q[3]", "_ff"), "u/q_ff[3]");
  // Defense-in-depth: literal template segments escape L-IR metacharacters
  // without altering parent hierarchy prefixes or trailing bus subscripts.
  EXPECT_EQ(formatRegInstName("u/q[3]", R"(p/1%s_m\2[0]%s_e])"),
            R"(u/p\/1q_m\\2\[0\][3]_e\])");
}

TEST(HierarchicalNamesTest, FormatRegInstNameHandlesBitRange)
{
  EXPECT_EQ(formatRegInstName("q", kDefaultRegNameTemplate, std::nullopt),
            "q_reg");
  EXPECT_EQ(formatRegInstName("q", kDefaultRegNameTemplate, BitRange(3, 3)),
            "q_reg[3]");
  EXPECT_EQ(formatRegInstName("u/q", kDefaultRegNameTemplate, BitRange(3, 3)),
            "u/q_reg[3]");
  EXPECT_EQ(formatRegInstName("u/q", "ff_%s_inst%s", BitRange(3, 3)),
            "u/ff_q_inst[3]");
  EXPECT_EQ(formatRegInstName("u/q", "ff_%s%s_q", BitRange(3, 3)),
            "u/ff_q[3]_q");
  EXPECT_EQ(formatRegInstName("q", kDefaultRegNameTemplate, BitRange(-4, -4)),
            "q_reg[-4]");
  constexpr int32_t kMin = std::numeric_limits<int32_t>::min();
  constexpr int32_t kMax = std::numeric_limits<int32_t>::max();
  EXPECT_EQ(
      formatRegInstName("q", kDefaultRegNameTemplate, BitRange(kMin, kMin)),
      "q_reg[-2147483648]");
  EXPECT_EQ(
      formatRegInstName("q", kDefaultRegNameTemplate, BitRange(kMax, kMax)),
      "q_reg[2147483647]");
  // Already-subscripted names also append a 1-bit declared range.
  EXPECT_EQ(formatRegInstName("q[3]", kDefaultRegNameTemplate, BitRange(3, 3)),
            "q_reg[3][3]");
  EXPECT_EQ(
      formatRegInstName("mem[2]", kDefaultRegNameTemplate, BitRange(0, 0)),
      "mem_reg[2][0]");
  EXPECT_EQ(
      formatRegInstName("mem[2]", kDefaultRegNameTemplate, BitRange(1, 1)),
      "mem_reg[2][1]");
  EXPECT_EQ(
      formatRegInstName("mem[2][3]", kDefaultRegNameTemplate, BitRange(3, 3)),
      "mem_reg[2][3][3]");
  // Multi-bit declared ranges do not append a scalar subscript.
  EXPECT_EQ(formatRegInstName("q", kDefaultRegNameTemplate, BitRange(7, 0)),
            "q_reg");
  EXPECT_EQ(formatRegInstName("q", kDefaultRegNameTemplate, BitRange(0, 7)),
            "q_reg");
  // Empty names, empty leaves, and escaped brackets.
  EXPECT_EQ(formatRegInstName("", kDefaultRegNameTemplate, BitRange(3, 3)), "");
  EXPECT_EQ(formatRegInstName("u/", kDefaultRegNameTemplate, BitRange(3, 3)),
            "u/");
  EXPECT_EQ(formatRegInstName(
                R"(w\/esc\[0\])", kDefaultRegNameTemplate, BitRange(5, 5)),
            R"(w\/esc\[0\]_reg[5])");
}

TEST(HierarchicalNamesTest, TrailingBusBracketValidationAndBoundaries)
{
  constexpr auto kValid = std::to_array<std::pair<std::string_view, size_t>>({
      {"a[0]", 1u},
      {"a[9]", 1u},
      {"a[-1]", 1u},
      {"q[-4]", 1u},
      {"q[-123456789]", 1u},
      {"q[123456789]", 1u},
      {"q[-1234567890]", 1u},
      {"q[1234567890]", 1u},
      {"q[2147483647]", 1u},
      {"q[-2147483648]", 1u},
      {R"(u\/[0])", 3u},
      {R"(a\\\\[0])", 5u},
  });
  for (const auto [text, pos] : kValid) {
    EXPECT_EQ(findValidTrailingBusBracket(text), pos) << text;
  }

  constexpr auto kInvalid = std::to_array<std::string_view>({
      "",         "[0]",      "ab[]",          "ab0]",
      "a[/]",     "a[:]",     "a[-/]",         "a[-:]",
      R"(a[0\])", R"(a\[0])", "q[-]",          "q[-0]",
      "q[-01]",   "q[--4]",   "[-4]",          "q[-2147483649]",
      "q[01]",    "q[abc]",   "q[2147483648]", "u/[0]",
  });
  for (const std::string_view text : kInvalid) {
    EXPECT_EQ(findValidTrailingBusBracket(text), std::nullopt) << text;
  }
}

TEST(HierarchicalNamesTest, LeafNameSplitAndComposedPathRoundTrip)
{
  constexpr auto kLeaves
      = std::to_array<std::pair<std::string_view, std::string_view>>({
          {"", ""},
          {"q", "q"},
          {"u0/q[3]", "q[3]"},
          {"u0/sub/_42_", "_42_"},
          {"u0/", ""},
          {R"(foo\/_0_)", R"(foo\/_0_)"},
          {R"(u0/foo\/_0_)", R"(foo\/_0_)"},
          {R"(a\\/_0_)", "_0_"},
          {R"(a\\\/_0_)", R"(a\\\/_0_)"},
      });
  for (const auto [path, expected] : kLeaves) {
    EXPECT_EQ(leafName(path), expected) << path;
  }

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
  EXPECT_THAT(splitPath("a\\"), ElementsAre("a\\"));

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

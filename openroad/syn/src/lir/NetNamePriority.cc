// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/NetNamePriority.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <string_view>
#include <tuple>

#include "syn/lir/HierarchicalNames.h"
#include "syn/lir/Ids.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/SourceLoc.h"

namespace syn::lir {
namespace {

bool isAllAsciiDigits(std::string_view text)
{
  return !text.empty() && std::ranges::all_of(text, [](char ch) {
    return ch >= '0' && ch <= '9';
  });
}

}  // namespace

NetNamePriorityRank netNameConstraintRank(ObjAttributes attrs)
{
  if (attrs.frozen()) {
    return NetNamePriorityRank::kFrozen;
  }
  if (attrs.keepValue()) {
    return NetNamePriorityRank::kKeepValue;
  }
  return NetNamePriorityRank::kNormal;
}

bool isGeneratedNetName(std::string_view name)
{
  std::string_view leaf = leafName(name);
  while (const std::optional<size_t> left = findValidTrailingBusBracket(leaf)) {
    leaf = leaf.substr(0, *left);
  }
  if (leaf.empty() || leaf.front() == '$') {
    return true;
  }
  if (leaf.size() >= 3 && leaf.front() == '_' && leaf.back() == '_') {
    return isAllAsciiDigits(leaf.substr(1, leaf.size() - 2));
  }
  constexpr std::string_view kLirNetPrefix = "lir_net_";
  if (leaf.starts_with(kLirNetPrefix)) {
    return isAllAsciiDigits(leaf.substr(kLirNetPrefix.size()));
  }
  return false;
}

bool isGeneratedNetName(NameId name, const NameInterner* names)
{
  return names != nullptr && names->contains(name)
         && isGeneratedNetName(names->name(name));
}

bool isPreferredNetName(const NetNameCandidate& cand,
                        const NetNameCandidate& incumbent,
                        const NameInterner* names)
{
  auto key = [names](const NetNameCandidate& c) {
    const bool unnamed = !c.name.isValid();
    const bool no_loc = !c.loc.isValid();
    const bool has_file_str
        = !no_loc && names != nullptr && names->contains(c.loc.file());
    const std::string_view file_str
        = has_file_str ? names->name(c.loc.file()) : std::string_view();
    // 0 means unknown line in SourceLoc; rank known 1-based lines ahead of 0.
    const int line = has_file_str && c.loc.line() > 0
                         ? c.loc.line()
                         : std::numeric_limits<int>::max();
    const bool has_name_str
        = !unnamed && names != nullptr && names->contains(c.name);
    const std::string_view name_str
        = has_name_str ? names->name(c.name) : std::string_view();
    return std::tuple(unnamed,
                      c.constraint_rank,
                      c.alias_depth,
                      c.is_generated,
                      no_loc,
                      !has_file_str,
                      file_str,
                      line,
                      !has_name_str,
                      name_str,
                      c.tie_breaker);
  };
  return key(cand) < key(incumbent);
}

}  // namespace syn::lir

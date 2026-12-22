// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Deterministic net-name alias priority shared by ModuleBuilder and
// net legalization passes.

#pragma once

#include <cstdint>
#include <string_view>

#include "syn/lir/Ids.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/SourceLoc.h"

namespace syn::lir {

class NameInterner;

// Net-protection rank used as the primary priority criterion among named
// candidates (evaluated after named-over-unnamed; lower value wins).
enum class NetNamePriorityRank : uint8_t
{
  kFrozen = 0,
  kKeepValue = 1,
  kNormal = 2,
};

// Competing net-name candidate ranked by isPreferredNetName().
struct NetNameCandidate
{
  NameId name{};
  SourceLoc loc{};
  NetNamePriorityRank constraint_rank = NetNamePriorityRank::kNormal;
  // 0 = direct driver, >= 1 = placeholder or kBuf alias hops.
  int alias_depth = 0;
  bool is_generated = false;
  // Deterministic non-negative ordinal (e.g. ObjIndex or insertion sequence).
  uint64_t tie_breaker = 0;
};

// Maps net protection bits (frozen > keep_value > normal) to a priority rank;
// instance-only attributes such as constrained do not elevate rank.
NetNamePriorityRank netNameConstraintRank(ObjAttributes attrs);

// Returns true when the leaf name (after the last unescaped '/' and with
// trailing unescaped bus subscripts stripped) is empty or matches a
// tool-generated pattern: "$...", "_<digits>_", or "lir_net_<digits>".
bool isGeneratedNetName(std::string_view name);

// Returns true if `name` is interned in `names` and matches a generated name.
bool isGeneratedNetName(NameId name, const NameInterner* names);

// Returns true if `cand` beats `incumbent` under the deterministic net-name
// precedence: named over unnamed, constraint_rank (frozen > keep_value >
// normal), alias_depth, user over generated, SourceLoc (valid, then file and
// known 1-based line when interned in `names`), alphabetical name (when
// interned in `names`), tie_breaker. Passing `names == nullptr` skips
// file/line and alphabetical name tie-breaks uniformly while preserving a
// strict weak ordering.
bool isPreferredNetName(const NetNameCandidate& cand,
                        const NetNameCandidate& incumbent,
                        const NameInterner* names);

}  // namespace syn::lir

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <string_view>

namespace drc {

// A kind of design rule the DRC engine checks. Rules, the violations and
// markers that name a broken rule, and check filters all use it.
enum class RuleType : std::uint8_t
{
  kNone,  // no rule
  kShort,
  kArea,
  kMinWidth,
  kSpacing,
  kSpacingEndOfLine,
  kSpacingEndOfLineParallelEdge,
  kSpacingTable,
  kSpacingTablePrl,
  kSpacingTableTw,
  kLef58SpacingTable,
  kLef58CutSpacingTable,
  kLef58CutSpacingTablePrl,
  kLef58CutSpacingTableLayer,
  kLef58CutSpacing,
  kLef58CutSpacingParallelWithin,
  kLef58CutSpacingAdjacentCuts,
  kLef58CutSpacingLayer,
  kCutSpacing,
  kMinStep,
  kLef58MinStep,
  kMinimumcut,
  kOffGrid,
  kMinEnclosedArea,
  kLef58CornerSpacing,
  kLef58CornerSpacingConcaveCorner,
  kLef58CornerSpacingConvexCorner,
  kLef58CornerSpacingSpacing,
  kLef58CornerSpacingSpacing1D,
  kLef58CornerSpacingSpacing2D,
  kLef58SpacingEndOfLine,
  kLef58SpacingEndOfLineWithin,
  kLef58SpacingEndOfLineWithinEndToEnd,
  kLef58SpacingEndOfLineWithinEncloseCut,
  kLef58SpacingEndOfLineWithinParallelEdge,
  kLef58SpacingEndOfLineWithinMaxMinLength,
  kLef58SpacingWrongDir,
  kLef58CutClass,
  kNonSufficientMetal,
  kSpacingSamenet,
  kLef58RightWayOnGridOnly,
  kLef58RectOnly,
  kSpacingTableInfluence,
  kLef58EolExtension,
  kLef58EolKeepOut,
  kLef58MinimumCut,
  kMetalWidthVia,
  kLef58Area,
  kLef58KeepOutZone,
  kLef58TwoWiresForbiddenSpc,
  kLef58ForbiddenSpc,
  kLef58Enclosure,
  kLef58EnclosureTable,
  kSpacingRange,
  kLef58MaxSpacing,
  kSpacingTableOrth,
  kLef58WidthTableOrth,
  // The number of rule types, not a rule type; it must stay last.
  kCount,
};

// The name reports use for a violation of a rule of type; empty for kNone
// and kCount.
std::string_view getRuleTypeName(RuleType type);

}  // namespace drc

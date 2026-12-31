// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "drc/RuleType.h"

#include <string_view>

namespace drc {

std::string_view getRuleTypeName(const RuleType type)
{
  switch (type) {
    case RuleType::kNone:
    case RuleType::kCount:
      return "";
    case RuleType::kShort:
      return "Short";
    case RuleType::kArea:
      return "Min Area";
    case RuleType::kMinWidth:
      return "Min Width";
    case RuleType::kSpacing:
      return "Metal Spacing";
    case RuleType::kSpacingEndOfLine:
      return "EOL Spacing";
    case RuleType::kSpacingEndOfLineParallelEdge:
      return "SpacingEOLParallelEdge";
    case RuleType::kSpacingTable:
      return "SpacingTable";
    case RuleType::kSpacingTablePrl:
      return "Metal Spacing";
    case RuleType::kSpacingTableTw:
      return "SpacingTableTw";
    case RuleType::kLef58SpacingTable:
      return "Lef58SpacingTable";
    case RuleType::kLef58CutSpacingTable:
      return "Lef58CutSpacingTable";
    case RuleType::kLef58CutSpacingTablePrl:
      return "Lef58CutSpacingTablePrl";
    case RuleType::kLef58CutSpacingTableLayer:
      return "Lef58CutSpacingTableLayer";
    case RuleType::kLef58CutSpacing:
      return "Cut Spacing";
    case RuleType::kLef58CutSpacingParallelWithin:
      return "Lef58CutSpacingParallelWithin";
    case RuleType::kLef58CutSpacingAdjacentCuts:
      return "Lef58CutSpacingAdjacentCuts";
    case RuleType::kLef58CutSpacingLayer:
      return "Lef58CutSpacingLayer";
    case RuleType::kCutSpacing:
      return "Cut Spacing";
    case RuleType::kMinStep:
      return "Min Step";
    case RuleType::kLef58MinStep:
      return "Min Step";
    case RuleType::kMinimumcut:
      return "Minimum Cut";
    case RuleType::kOffGrid:
      return "Off Grid";
    case RuleType::kMinEnclosedArea:
      return "Min Hole";
    case RuleType::kLef58CornerSpacing:
      return "Corner Spacing";
    case RuleType::kLef58CornerSpacingConcaveCorner:
      return "Lef58CornerSpacingConcaveCorner";
    case RuleType::kLef58CornerSpacingConvexCorner:
      return "Lef58CornerSpacingConvexCorner";
    case RuleType::kLef58CornerSpacingSpacing:
      return "Lef58CornerSpacingSpacing";
    case RuleType::kLef58CornerSpacingSpacing1D:
      return "Lef58CornerSpacingSpacing1D";
    case RuleType::kLef58CornerSpacingSpacing2D:
      return "Lef58CornerSpacingSpacing2D";
    case RuleType::kLef58SpacingEndOfLine:
      return "Lef58SpacingEndOfLine";
    case RuleType::kLef58SpacingEndOfLineWithin:
      return "Lef58SpacingEndOfLineWithin";
    case RuleType::kLef58SpacingEndOfLineWithinEndToEnd:
      return "Lef58SpacingEndOfLineWithinEndToEnd";
    case RuleType::kLef58SpacingEndOfLineWithinEncloseCut:
      return "Lef58SpacingEndOfLineWithinEncloseCut";
    case RuleType::kLef58SpacingEndOfLineWithinParallelEdge:
      return "Lef58SpacingEndOfLineWithinParallelEdge";
    case RuleType::kLef58SpacingEndOfLineWithinMaxMinLength:
      return "Lef58SpacingEndOfLineWithinMaxMinLength";
    case RuleType::kLef58SpacingWrongDir:
      return "Lef58SpacingWrongDir";
    case RuleType::kLef58CutClass:
      return "Lef58CutClass";
    case RuleType::kNonSufficientMetal:
      return "NS Metal";
    case RuleType::kSpacingSamenet:
      return "Metal Spacing";
    case RuleType::kLef58RightWayOnGridOnly:
      return "RightWayOnGridOnly";
    case RuleType::kLef58RectOnly:
      return "Rect Only";
    case RuleType::kSpacingTableInfluence:
      return "MetSpacingInf";
    case RuleType::kLef58EolExtension:
      return "Lef58EolExtension";
    case RuleType::kLef58EolKeepOut:
      return "Lef58EolKeepOut";
    case RuleType::kLef58MinimumCut:
      return "Minimum Cut";
    case RuleType::kMetalWidthVia:
      return "MetalWidthViaMap";
    case RuleType::kLef58Area:
      return "Lef58Area";
    case RuleType::kLef58KeepOutZone:
      return "KeepOutZone";
    case RuleType::kLef58TwoWiresForbiddenSpc:
      return "TwoWiresForbiddenSpc";
    case RuleType::kLef58ForbiddenSpc:
      return "ForbiddenSpc";
    case RuleType::kLef58Enclosure:
      return "Lef58Enclosure";
    case RuleType::kLef58EnclosureTable:
      return "Lef58EnclosureTable";
    case RuleType::kSpacingRange:
      return "SpacingRange";
    case RuleType::kLef58MaxSpacing:
      return "Lef58MaxSpacing";
    case RuleType::kSpacingTableOrth:
      return "SpacingTableOrth";
    case RuleType::kLef58WidthTableOrth:
      return "WidthTableOrth";
  }
  return "";
}

}  // namespace drc

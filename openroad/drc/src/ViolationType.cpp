// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "drc/ViolationType.h"

#include <string_view>

namespace drc {

std::string_view getViolationName(const ViolationType type)
{
  switch (type) {
    case ViolationType::kNone:
      return "";
    case ViolationType::kShort:
      return "Short";
    case ViolationType::kArea:
      return "Min Area";
    case ViolationType::kMinWidth:
      return "Min Width";
    case ViolationType::kSpacing:
      return "Metal Spacing";
    case ViolationType::kSpacingEndOfLine:
      return "EOL Spacing";
    case ViolationType::kSpacingEndOfLineParallelEdge:
      return "SpacingEOLParallelEdge";
    case ViolationType::kSpacingTable:
      return "SpacingTable";
    case ViolationType::kSpacingTablePrl:
      return "Metal Spacing";
    case ViolationType::kSpacingTableTw:
      return "SpacingTableTw";
    case ViolationType::kLef58SpacingTable:
      return "Lef58SpacingTable";
    case ViolationType::kLef58CutSpacingTable:
      return "Lef58CutSpacingTable";
    case ViolationType::kLef58CutSpacingTablePrl:
      return "Lef58CutSpacingTablePrl";
    case ViolationType::kLef58CutSpacingTableLayer:
      return "Lef58CutSpacingTableLayer";
    case ViolationType::kLef58CutSpacing:
      return "Cut Spacing";
    case ViolationType::kLef58CutSpacingParallelWithin:
      return "Lef58CutSpacingParallelWithin";
    case ViolationType::kLef58CutSpacingAdjacentCuts:
      return "Lef58CutSpacingAdjacentCuts";
    case ViolationType::kLef58CutSpacingLayer:
      return "Lef58CutSpacingLayer";
    case ViolationType::kCutSpacing:
      return "Cut Spacing";
    case ViolationType::kMinStep:
      return "Min Step";
    case ViolationType::kLef58MinStep:
      return "Min Step";
    case ViolationType::kMinimumcut:
      return "Minimum Cut";
    case ViolationType::kOffGrid:
      return "Off Grid";
    case ViolationType::kMinEnclosedArea:
      return "Min Hole";
    case ViolationType::kLef58CornerSpacing:
      return "Corner Spacing";
    case ViolationType::kLef58CornerSpacingConcaveCorner:
      return "Lef58CornerSpacingConcaveCorner";
    case ViolationType::kLef58CornerSpacingConvexCorner:
      return "Lef58CornerSpacingConvexCorner";
    case ViolationType::kLef58CornerSpacingSpacing:
      return "Lef58CornerSpacingSpacing";
    case ViolationType::kLef58CornerSpacingSpacing1D:
      return "Lef58CornerSpacingSpacing1D";
    case ViolationType::kLef58CornerSpacingSpacing2D:
      return "Lef58CornerSpacingSpacing2D";
    case ViolationType::kLef58SpacingEndOfLine:
      return "Lef58SpacingEndOfLine";
    case ViolationType::kLef58SpacingEndOfLineWithin:
      return "Lef58SpacingEndOfLineWithin";
    case ViolationType::kLef58SpacingEndOfLineWithinEndToEnd:
      return "Lef58SpacingEndOfLineWithinEndToEnd";
    case ViolationType::kLef58SpacingEndOfLineWithinEncloseCut:
      return "Lef58SpacingEndOfLineWithinEncloseCut";
    case ViolationType::kLef58SpacingEndOfLineWithinParallelEdge:
      return "Lef58SpacingEndOfLineWithinParallelEdge";
    case ViolationType::kLef58SpacingEndOfLineWithinMaxMinLength:
      return "Lef58SpacingEndOfLineWithinMaxMinLength";
    case ViolationType::kLef58SpacingWrongDir:
      return "Lef58SpacingWrongDir";
    case ViolationType::kLef58CutClass:
      return "Lef58CutClass";
    case ViolationType::kNonSufficientMetal:
      return "NS Metal";
    case ViolationType::kSpacingSamenet:
      return "Metal Spacing";
    case ViolationType::kLef58RightWayOnGridOnly:
      return "RightWayOnGridOnly";
    case ViolationType::kLef58RectOnly:
      return "Rect Only";
    case ViolationType::kSpacingTableInfluence:
      return "MetSpacingInf";
    case ViolationType::kLef58EolExtension:
      return "Lef58EolExtension";
    case ViolationType::kLef58EolKeepOut:
      return "Lef58EolKeepOut";
    case ViolationType::kLef58MinimumCut:
      return "Minimum Cut";
    case ViolationType::kMetalWidthVia:
      return "MetalWidthViaMap";
    case ViolationType::kLef58Area:
      return "Lef58Area";
    case ViolationType::kLef58KeepOutZone:
      return "KeepOutZone";
    case ViolationType::kLef58TwoWiresForbiddenSpc:
      return "TwoWiresForbiddenSpc";
    case ViolationType::kLef58ForbiddenSpc:
      return "ForbiddenSpc";
    case ViolationType::kLef58Enclosure:
      return "Lef58Enclosure";
    case ViolationType::kLef58EnclosureTable:
      return "Lef58EnclosureTable";
    case ViolationType::kSpacingRange:
      return "SpacingRange";
    case ViolationType::kLef58MaxSpacing:
      return "Lef58MaxSpacing";
    case ViolationType::kSpacingTableOrth:
      return "SpacingTableOrth";
    case ViolationType::kLef58WidthTableOrth:
      return "WidthTableOrth";
  }
  return "";
}

}  // namespace drc

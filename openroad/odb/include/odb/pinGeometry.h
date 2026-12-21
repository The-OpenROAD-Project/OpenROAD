// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <vector>

#include "odb/PtrSetMap.h"
#include "odb/geom.h"

namespace odb {

class dbBlock;
class dbBTerm;
class dbInst;
class dbITerm;
class dbMaster;

// For iterm pins this is the edge on a macro/pad cell that the pin lies on.
// For bterm pins this is the edge on block that the pin lies on.
// It is none for standard cells.
enum class PinEdge
{
  north,
  south,
  east,
  west,
  none
};

// Finds instance outlines, scanning each master's obstructions only once.
class InstOutlines
{
 public:
  // Returns inst's OVERLAP obstructions, or its bounding box if it has none.
  std::vector<Rect> find(dbInst* inst);
  void clear() { master_overlaps_.clear(); }

 private:
  // The OVERLAP obstructions of each master, in master coordinates.
  PtrMap<dbMaster, std::vector<Rect>> master_overlaps_;
};

// Returns the rects of block's die area.
std::vector<Rect> findDieOutline(dbBlock* block);

// Returns whether master is a pad or macro, whose pins are reached from
// outside the cell at the edge they lie on.
bool isPadOrMacro(const dbMaster* master);

// Returns whether edge is an edge of outline (not empty) closest to box.
bool isClosestEdge(const std::vector<Rect>& outline,
                   const Rect& box,
                   PinEdge edge);

// Returns the edge of outline (not empty) that most boxes are closest to.
PinEdge findPinEdge(const std::vector<Rect>& outline,
                    const std::vector<Rect>& boxes);

// Returns the edge of iterm's instance that iterm lies on.
PinEdge findITermEdge(dbITerm* iterm, InstOutlines& outlines);

// Returns a coordinate of point that increases toward edge.
int coordinateTowardEdge(PinEdge edge, const Point& point);

// Returns a same-net iterm whose metal covers bterm's shapes, or nullptr.
dbITerm* findCoveringITerm(dbBTerm* bterm);

}  // namespace odb

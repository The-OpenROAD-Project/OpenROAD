// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <vector>

#include "odb/geom.h"

namespace odb {

class dbBTerm;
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

// Returns whether master is a pad or macro, whose pins are reached from
// outside the cell at the edge they lie on.
bool isPadOrMacro(const dbMaster* master);

// Returns whether edge is one of the edges of bounds closest to box.
bool isClosestEdge(const Rect& bounds, const Rect& box, PinEdge edge);

// Returns the edge of bounds that most of the boxes are closest to.
PinEdge findPinEdge(const Rect& bounds, const std::vector<Rect>& boxes);

// Returns the edge of iterm's instance that iterm lies on.
PinEdge findITermEdge(dbITerm* iterm);

// Returns a coordinate of point that increases toward edge.
int coordinateTowardEdge(PinEdge edge, const Point& point);

// Returns a same-net iterm whose metal covers bterm's shapes, or nullptr.
dbITerm* findCoveringITerm(dbBTerm* bterm);

}  // namespace odb

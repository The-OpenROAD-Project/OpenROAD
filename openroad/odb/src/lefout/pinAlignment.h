// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include "odb/db.h"
#include "odb/dbTypes.h"

namespace odb {

// Whether the block's pins on RightWayOnGridOnly layers can all be aligned
// with its track-grid in the orientation, wherever the block is placed.
bool orientAllowsRightWayOnGridAlignment(dbBlock* block,
                                         const dbOrientType& orientation);

}  // namespace odb

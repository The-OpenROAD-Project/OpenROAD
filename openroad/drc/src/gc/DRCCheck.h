// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <string>

#include "db/obj/frMarker.h"
#include "drcBaseTypes.h"
#include "drt-global.h"
#include "drt_compat.h"
#include "frDesign.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace drc {

// Runs GC over the design in tiles of GCells and appends to markers each
// distinct violation that intersects requiredDrcBox.
void getDRCMarkers(frDesign* design,
                   utl::Logger* logger,
                   RouterConfiguration* router_cfg,
                   frList<std::unique_ptr<frMarker>>& markers,
                   const odb::Rect& requiredDrcBox);

// Records markers inside drcBox (all of them when drcBox is empty) as odb
// markers under the category marker_name, and writes them to file_name in
// the TritonRoute report format unless file_name is empty.
void reportDRC(const frDesign* design,
               odb::dbDatabase* db,
               utl::Logger* logger,
               const RouterConfiguration* router_cfg,
               const std::string& file_name,
               const frList<std::unique_ptr<frMarker>>& markers,
               const std::string& marker_name,
               odb::Rect drcBox);

}  // namespace drc

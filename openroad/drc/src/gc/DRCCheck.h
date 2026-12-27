// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <string>

#include "db/obj/frMarker.h"
#include "drt-global.h"
#include "drt_compat.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "gc/GCOptions.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace drc {

struct DRCCheckOptions
{
  GCOptions gc;
  // Number of tiles whose workers are held in memory at once.
  int batch_size = 1024;
  int max_threads = 1;
};

// Runs GC over the design in tiles of GCells and appends to markers each
// distinct violation that intersects requiredDrcBox.
void getDRCMarkers(frDesign* design,
                   utl::Logger* logger,
                   const DRCCheckOptions& options,
                   frList<std::unique_ptr<frMarker>>& markers,
                   const odb::Rect& requiredDrcBox);

// Records markers inside drcBox (all of them when drcBox is empty) as odb
// markers under the category marker_name, and writes them to file_name in
// the TritonRoute report format. When file_name is empty no report is written,
// with a warning if warn_no_file is set.
void reportDRC(const frDesign* design,
               odb::dbDatabase* db,
               utl::Logger* logger,
               const std::string& file_name,
               const frList<std::unique_ptr<frMarker>>& markers,
               const std::string& marker_name,
               odb::Rect drcBox,
               bool warn_no_file);

}  // namespace drc

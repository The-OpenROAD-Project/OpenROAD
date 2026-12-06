// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "bmapWriter.h"

#include <fstream>
#include <string>

#include "odb/db.h"
#include "odb/geom.h"
#include "spdlog/fmt/fmt.h"
#include "utl/Logger.h"

namespace odb {

BmapWriter::BmapWriter(utl::Logger* logger) : logger_(logger)
{
}

void BmapWriter::writeFile(const std::string& filename,
                           odb::dbChipRegion* region)
{
  const double u = region->getDb()->getDbuPerMicron();
  const Point offset = region->getChip()->getOffset();
  std::ofstream bmap_file(filename);
  if (bmap_file.is_open()) {
    for (auto bump : region->getChipBumps()) {
      std::string line;
      dbInst* inst = bump->getInst();
      const auto inst_name = inst->getName();
      const auto cell_type = inst->getMaster()->getName();
      // The bump map holds the bump center. This must stay the inverse of
      // ThreeDBlox::createBump so that a written bump map reads back to the
      // same placement.
      Rect bbox;
      inst->getMaster()->getPlacementBoundary(bbox);
      const Point origin = inst->getOrigin();
      const double x = (origin.getX() + bbox.xCenter() - offset.getX()) / u;
      const double y = (origin.getY() + bbox.yCenter() - offset.getY()) / u;
      line.append(inst_name);
      line.append(" ");
      line.append(cell_type);
      line.append(" ");
      line.append(fmt::format("{}", x));
      line.append(" ");
      line.append(fmt::format("{}", y));
      line.append(" ");
      if (bump->getBTerm() != nullptr) {
        line.append(bump->getBTerm()->getName());
      } else {
        line.append("-");
      }
      line.append(" ");
      if (bump->getNet() != nullptr) {
        line.append(bump->getNet()->getName());
      } else {
        line.append("-");
      }
      line.append("\n");
      bmap_file << line;
    }
    bmap_file.close();
  } else {
    logError("Unable to open file");
  }
}

void BmapWriter::logError(const std::string& message)
{
  logger_->error(utl::ODB, 562, "Write Error: {}", message);
}

}  // namespace odb
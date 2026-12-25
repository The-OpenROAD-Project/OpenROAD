// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "odb/dbTypes.h"

namespace utl {
class Logger;
}

namespace odb {
class dbBlock;
class dbBox;
class dbDatabase;
class dbMaster;
class dbNet;
class dbTechLayer;
class Rect;
class Polygon;

// Replaces bare and escaped brackets in generated scalar names.
std::string replaceBracketsWithUnderscores(std::string_view name);

int makeSiteLoc(int x, double site_width, bool at_left_from_macro, int offset);

bool hasOneSiteMaster(dbDatabase* db);

// Power rail supply on the bottom and top edge of a master; std::nullopt when
// an edge has no rail.
struct MasterPowerRails
{
  std::optional<dbSigType> bottom;
  std::optional<dbSigType> top;
};

// For each edge the supply with the outermost shape center is the candidate;
// it is a rail only if its metal reaches that edge. Full-height straps are
// ignored, and an edge where both supplies tie has no rail.
MasterPowerRails getMasterPowerRails(dbMaster* master);

void cutRows(dbBlock* block,
             int min_row_width,
             int min_row_height,
             const std::vector<dbBox*>& blockages,
             int halo_x,
             int halo_y,
             utl::Logger* logger);

// Generates a string with the macro placement in mpl input format for
// individual macro placement
std::string generateMacroPlacementString(dbBlock* block);

void set_bterm_top_layer_grid(dbBlock* block,
                              dbTechLayer* layer,
                              int x_step,
                              int y_step,
                              Rect region,
                              int width,
                              int height,
                              int keepout);

bool dbHasCoreRows(dbDatabase* db);

void blockMetrics(dbBlock* block, utl::Logger* logger);

class WireLengthEvaluator
{
 public:
  WireLengthEvaluator(dbBlock* block) : block_(block) {}
  int64_t hpwl() const;
  int64_t hpwl(int64_t& hpwl_x, int64_t& hpwl_y) const;
  int64_t hpwl(dbNet* net, int64_t& hpwl_x, int64_t& hpwl_y) const;
  void reportEachNetHpwl(utl::Logger* logger) const;
  void reportHpwl(utl::Logger* logger) const;

 private:
  dbBlock* block_;
};

}  // namespace odb

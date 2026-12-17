// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include "gpl/Replace.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "tst/fixture.h"

namespace gpl {

struct Design
{
  const char* def;
  const char* tech_lef;
  // nullptr when tech_lef holds the cells too.
  const char* lib_lef = nullptr;
  // Macro masters, in a library of their own; nullptr when there are none.
  const char* macro_lef = nullptr;
};

// A design on the Nangate45 cells, with optional macro masters.
constexpr Design nangate45(const char* def, const char* macro_lef = nullptr)
{
  return {.def = def, .tech_lef = "nangate45.lef", .macro_lef = macro_lef};
}

// A placed cell, to compare placements and to restore the input.
struct CellState
{
  odb::dbInst* inst;
  odb::Point location;
  odb::dbPlacementStatus status;

  bool operator==(const CellState& other) const
  {
    return inst == other.inst && location == other.location
           && status == other.status;
  }
};

std::ostream& operator<<(std::ostream& os, const CellState& cell);

class NesterovPlaceTest : public tst::Fixture
{
 protected:
  void load(const Design& design);

  // A placer that has not seen the design, as a separate command would be.
  Replace placer();

  // Runs global placement and returns what it logged.
  std::string placeAndLog(const PlaceOptions& options,
                          PlaceResult* result = nullptr);

  int64_t hpwl() const;

  std::vector<CellState> cells() const;

  static void restore(const std::vector<CellState>& saved);

  // HPWL of the movable cells dropped at uniformly random spots in the core,
  // which spreads them about as evenly as global placement does but ignores
  // the nets.
  int64_t randomSpreadHpwl();

  // Area of all cells inside area.
  int64_t coveredArea(const odb::Rect& area) const;

  int movableCount() const;

  // The target density the run logged (GPL-0023).
  static std::optional<float> targetDensity(const std::string& log);

  // Fixed cells kept their place; movable cells are placed with their center
  // in the core.
  void expectInvariants(const std::vector<CellState>& before) const;

  // Overflow mostly falls, with only small upticks, and the density penalty
  // ramps up.
  static void expectConvergencePath(const PlaceResult& result);

  // The run converged within the overflow target, and its HPWL and iteration
  // count are within tolerance of the recorded ones, in both directions.
  void expectRecordedResult(const PlaceResult& result,
                            const PlaceOptions& options,
                            int64_t recorded_hpwl,
                            int recorded_iterations) const;

  odb::dbBlock* block_ = nullptr;
};

}  // namespace gpl

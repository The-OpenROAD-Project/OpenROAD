// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2020-2025, The OpenROAD Authors

#include "fin/Finale.h"

#include <stdexcept>

#include "DensityFill.h"
#include "FillCheck.h"
#include "LPFill.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace fin {

////////////////////////////////////////////////////////////////

Finale::Finale(odb::dbDatabase* db, utl::Logger* logger)
    : db_(db), logger_(logger)
{
}

void Finale::setDebug()
{
  debug_ = true;
}

void Finale::densityFill(const char* rules_filename, const odb::Rect& fill_area)
{
  try {
    DensityFill filler(db_, logger_, debug_);
    filler.fill(rules_filename, fill_area);
  } catch (const std::invalid_argument& error) {
    logger_->error(
        utl::FIN, 41, "Invalid density_fill input: {}", error.what());
  }
}

void Finale::lpFill(const LPFillOptions& options)
{
  try {
    LPFill filler(db_, logger_);
    filler.fill(options);
  } catch (const std::invalid_argument& error) {
    logger_->error(utl::FIN, 36, "Invalid lp_fill input: {}", error.what());
  }
}

void Finale::discreteDensityCheck(const DiscreteDensityCheckOptions& options)
{
  try {
    checkDiscreteDensity(db_, logger_, options);
  } catch (const std::invalid_argument& error) {
    logger_->error(
        utl::FIN, 37, "Invalid discrete_density_check input: {}", error.what());
  }
}

void Finale::continuousDensityCheck(
    const ContinuousDensityCheckOptions& options)
{
  try {
    checkContinuousDensity(db_, logger_, options);
  } catch (const std::invalid_argument& error) {
    logger_->error(utl::FIN,
                   38,
                   "Invalid continuous_density_check input: {}",
                   error.what());
  }
}

}  // namespace fin

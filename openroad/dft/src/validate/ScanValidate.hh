// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <string>

#include "ScanValidateTypes.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "utl/Logger.h"

namespace dft::validate {

// Orchestrates non-mutating scan chain validation against the expected
// odb::dbDft scan chain specifications loaded in OpenDB.
class ScanValidate
{
 public:
  ScanValidate(odb::dbDatabase* db, sta::dbSta* sta, utl::Logger* logger);

  // Validates all scan chains currently populated in odb::dbDft against the
  // stitched netlist. Does not mutate the design.
  ChainVerificationSummary validate(const std::string& shift_constraints_path
                                    = "") const;

  // Formats a human-readable validation report from `summary`.
  std::string formatReport(const ChainVerificationSummary& summary) const;

 private:
  odb::dbDatabase* db_;
  [[maybe_unused]] sta::dbSta* sta_;
  utl::Logger* logger_;
};

}  // namespace dft::validate

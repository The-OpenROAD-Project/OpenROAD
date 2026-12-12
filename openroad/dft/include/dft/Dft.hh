// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "utl/Logger.h"

namespace dft {
class ScanReplace;
class DftConfig;
class ScanChain;

struct ScanValidateConfig
{
  std::string shift_constraints_path;
  std::string report_path;
};

struct ScanValidateResult
{
  int total_chains = 0;
  int verified_chains = 0;
  int failed_chains = 0;

  bool passed() const { return total_chains > 0 && failed_chains == 0; }
};

// The main DFT implementation.
//
// We can split the DFT process in 3 main steps:
//
// 1) Scan Replace: Where non scan sequential cells are replaced by the scan
// equivalent.
//
// 2) Scan Architect: We create the scan chains and decide what scan cells are
// going to be in them. This is an instance of the Bin-Packing problem where we
// have elements of different size (cells of different bits) and bins (scan
// chains) where to put them.
//
// 3 Scan Stitching: Where we take the scan chains from Scan Architect and
// connect the cells together to form the scan chains in the design. This is
// done by connecting the output of each scan scell to the scan input of the
// next scan cell, based on the order defined in Scan Architect.
//
// See:
//  VLSI Test Principles and Architectures, 2006, Chapter 2.7: Scan Design Flow
//
class Dft
{
 public:
  Dft(odb::dbDatabase* db,
      sta::dbSta* sta,
      rsz::Resizer* resizer,
      utl::Logger* logger);
  ~Dft();

  // Pre-work for insert_dft. We collect the cells that need to be
  // scan replaced. This function doesn't mutate the design.
  void pre_dft();

  // Calls pre_dft performing scan replace and scan architect.
  // A report is going to be generated and printed followed by a rollback to
  // undo the work of scan replace. Use this command/function to iterate
  // different options like max_length
  //
  // Here we do:
  //  - Scan Replace
  //  - Scan Architect
  //  - Rollback
  //  - Shows Scan Architect report
  //
  // If verbose is true, then we show all the cells that are inside the scan
  // chains
  void reportDftPlan(bool verbose);

  // Inserts the scan chains into the design. For now this just replace the
  // cells in the design with scan equivalent. This functions mutates the
  // design.
  //
  // Here we do:
  //  - Scan Replace
  //
  void scanReplace();

  // Runs the complete flow for scan insertion based on the user's settings
  //
  // Here we do:
  //  - Scan Replace
  //  - Scan Architect
  //  - Scan Insertion
  //  - Store the inserted DFT (scan chains) into odb for later optimization
  void executeDftPlan();

  // Returns a mutable version of DftConfig
  DftConfig* getMutableDftConfig();

  // Returns a const version of DftConfig
  const DftConfig& getDftConfig() const;

  // Prints to stdout
  void reportDftConfig() const;

  // Reorders the cells of each scan chain in odb to reduce scan wire length
  // and rewires the chains to match. With rebalance_chains, first moves cells
  // between chains of the same clock domain to make each chain compact.
  void scanOpt(bool rebalance_chains);

  // Reports order-independent spatial metrics per scan chain (HPWL, MST,
  // sum of pairwise Manhattan distances).  Output is CSV-formatted to
  // stdout for sweep collectors.  These metrics measure clustering
  // quality without depending on intra-chain ordering.
  void reportChainMetrics() const;

  // Validates stitched scan chains in odb against the expected scan chain
  // specification in odb::dbDft. Does not mutate the design.
  ScanValidateResult scanValidate(const ScanValidateConfig& config = {});

  // Reports the most recent scan validation results to the logger, and writes
  // the formatted report to report_path when non-empty.
  void scanReport(const std::string& report_path = "") const;

 private:
  // If we need to run pre_dft to create the internal state
  bool need_to_run_pre_dft_{true};

  // Resets the internal state
  void reset();

  void writeToOdb();

  // Common function to perform scan replace and scan architect. Shared between
  // report_dft_plan and execute_dft_plan
  std::vector<std::unique_ptr<ScanChain>> scanArchitect();

  // Global state
  odb::dbDatabase* db_;
  sta::dbSta* sta_;
  rsz::Resizer* resizer_;
  utl::Logger* logger_;

  // Internal state
  std::unique_ptr<ScanReplace> scan_replace_;
  std::unique_ptr<DftConfig> dft_config_;
  std::vector<std::unique_ptr<ScanChain>> scan_chains_;
  std::string last_scan_report_;
};

}  // namespace dft

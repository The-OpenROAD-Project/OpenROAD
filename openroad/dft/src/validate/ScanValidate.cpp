// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "ScanValidate.hh"

#include <sstream>
#include <string>
#include <utility>

#include "ScanValidateTypes.hh"
#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "utl/Logger.h"

namespace dft::validate {

ScanValidate::ScanValidate(odb::dbDatabase* db,
                           sta::dbSta* sta,
                           utl::Logger* logger)
    : db_(db), sta_(sta), logger_(logger)
{
}

ChainVerificationSummary ScanValidate::validate(
    const std::string& shift_constraints_path) const
{
  ChainVerificationSummary summary;
  if (!shift_constraints_path.empty()) {
    if (logger_ != nullptr) {
      logger_->error(
          utl::DFT,
          56,
          "scan_validate -shift_constraints ('{}') is not yet implemented.",
          shift_constraints_path);
    }
    return summary;
  }

  odb::dbChip* chip = db_ != nullptr ? db_->getChip() : nullptr;
  odb::dbBlock* block = chip != nullptr ? chip->getBlock() : nullptr;
  if (block == nullptr) {
    return summary;
  }

  odb::dbDft* db_dft = block->getDft();
  if (db_dft == nullptr || db_dft->getScanChains().empty()) {
    return summary;
  }

  if (logger_ != nullptr) {
    logger_->warn(
        utl::DFT,
        57,
        "Scan chain backtracing and verification are not yet implemented; "
        "reporting {} enumerated chain(s) as unverified.",
        db_dft->getScanChains().size());
  }

  // Skeleton enumeration over populated db_dft chains until the
  // component-aware backtracer and chain verifier are wired in.
  int chain_index = 0;
  for (odb::dbScanChain* chain : db_dft->getScanChains()) {
    ChainVerificationResult chain_result;
    chain_result.chain_index = chain_index++;
    chain_result.chain_name = chain->getName();

    int expected_entries = 0;
    for (odb::dbScanPartition* partition : chain->getScanPartitions()) {
      for (odb::dbScanList* list : partition->getScanLists()) {
        expected_entries += static_cast<int>(list->getScanInsts().size());
      }
    }
    chain_result.expected_entry_count = expected_entries;
    chain_result.is_verified = false;
    chain_result.failure_reasons.emplace_back(
        "Scan chain backtracing and verification are not yet implemented.");

    summary.chain_results.push_back(std::move(chain_result));
    summary.total_chains++;
    summary.failed_chains++;
  }

  return summary;
}

std::string ScanValidate::formatReport(
    const ChainVerificationSummary& summary) const
{
  std::ostringstream oss;
  oss << "Scan validation summary: " << summary.verified_chains << '/'
      << summary.total_chains << " chain(s) verified (" << summary.failed_chains
      << " failed).\n";

  for (const ChainVerificationResult& chain : summary.chain_results) {
    if (chain.is_verified) {
      continue;
    }
    oss << "  FAIL [" << chain.chain_index << "] " << chain.chain_name;
    if (chain.trace_failure.error != ScanErrorType::None) {
      oss << " (" << toString(chain.trace_failure.error) << ')';
      if (!chain.trace_failure.stuck_at_pin.empty()) {
        oss << " at " << chain.trace_failure.stuck_at_pin;
      }
    }
    oss << '\n';
    for (const std::string& reason : chain.failure_reasons) {
      oss << "    - " << reason << '\n';
    }
  }

  return oss.str();
}

}  // namespace dft::validate

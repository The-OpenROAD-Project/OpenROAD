// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <stdexcept>
#include <string>

#include "ClockDomain.hh"
#include "ScanValidate.hh"
#include "ScanValidateTypes.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "utl/Logger.h"

namespace dft::test {
namespace {

using DbPtr = std::unique_ptr<odb::dbDatabase, void (*)(odb::dbDatabase*)>;
using validate::ChainVerificationResult;
using validate::ChainVerificationSummary;
using validate::ComponentCategory;
using validate::ComponentKind;
using validate::FlipFlopType;
using validate::LatchType;
using validate::LogicValue;
using validate::LowPowerCellType;
using validate::MacroType;
using validate::ScanErrorType;
using validate::ScanValidate;
using validate::toString;
using validate::TracedElement;

DbPtr createEmptyBlockDb(utl::Logger* logger, odb::dbBlock*& block_out)
{
  DbPtr db(odb::dbDatabase::create(), &odb::dbDatabase::destroy);
  db->setLogger(logger);
  odb::dbTech* tech = odb::dbTech::create(db.get(), "tech");
  odb::dbChip* chip = odb::dbChip::create(db.get(), tech);
  block_out = odb::dbBlock::create(chip, "top");
  return db;
}

TEST(TestScanValidate, GenericToStringConversions)
{
  EXPECT_EQ(toString(LogicValue::Zero), "0");
  EXPECT_EQ(toString(LogicValue::One), "1");
  EXPECT_EQ(toString(LogicValue::Unknown), "X");
  EXPECT_EQ(toString(LogicValue::HighZ), "Z");

  EXPECT_EQ(toString(ScanErrorType::None), "None");
  EXPECT_EQ(toString(ScanErrorType::HangingPin), "HangingPin");
  EXPECT_EQ(toString(ScanErrorType::MultiDriverNet), "MultiDriverNet");
  EXPECT_EQ(toString(ScanErrorType::LoopDetected), "LoopDetected");
  EXPECT_EQ(toString(ScanErrorType::BlockedByLogic), "BlockedByLogic");
  EXPECT_EQ(toString(ScanErrorType::MuxNotSensitized), "MuxNotSensitized");
  EXPECT_EQ(toString(ScanErrorType::UnmatchedElement), "UnmatchedElement");
  EXPECT_EQ(toString(ScanErrorType::MissingExpectedElement),
            "MissingExpectedElement");
}

TEST(TestScanValidate, ComponentKindSubtypesAndEquality)
{
  const ComponentKind mbff
      = ComponentKind::flipFlop(FlipFlopType::MultiBitScan);
  EXPECT_EQ(mbff.category(), ComponentCategory::FlipFlop);
  EXPECT_EQ(mbff.flipFlopType(), FlipFlopType::MultiBitScan);
  EXPECT_FALSE(mbff.macroType().has_value());

  const ComponentKind sram = ComponentKind::macro(MacroType::Memory);
  const ComponentKind edt = ComponentKind::macro(MacroType::Edt);
  EXPECT_EQ(sram.category(), ComponentCategory::Macro);
  EXPECT_EQ(sram.macroType(), MacroType::Memory);
  EXPECT_NE(sram, edt);

  const ComponentKind iso
      = ComponentKind::lowPowerCell(LowPowerCellType::Isolation);
  EXPECT_EQ(iso.category(), ComponentCategory::LowPowerCell);
  EXPECT_EQ(iso.lowPowerCellType(), LowPowerCellType::Isolation);

  const ComponentKind lockup = ComponentKind::latch(LatchType::Lockup);
  EXPECT_EQ(lockup.category(), ComponentCategory::Latch);
  EXPECT_EQ(lockup.latchType(), LatchType::Lockup);

  const ComponentKind mux = ComponentKind::mux();
  EXPECT_EQ(mux.category(), ComponentCategory::Mux);
  EXPECT_FALSE(mux.flipFlopType().has_value());
}

TEST(TestScanValidate, TracedElementDefaultsAndClockEdgeReuse)
{
  TracedElement elem;
  EXPECT_EQ(elem.inst, nullptr);
  EXPECT_EQ(elem.component_kind, ComponentKind::flipFlop(FlipFlopType::Scan));
  EXPECT_FALSE(elem.is_inverted);
  EXPECT_FALSE(elem.clock_edge.has_value());
  EXPECT_FALSE(elem.bit_index.has_value());

  elem.clock_edge = ClockEdge::Rising;
  elem.bit_index = 3;
  EXPECT_TRUE(elem.clock_edge.has_value());
  EXPECT_EQ(*elem.clock_edge, ClockEdge::Rising);
  EXPECT_TRUE(elem.bit_index.has_value());
  EXPECT_EQ(*elem.bit_index, 3);
}

TEST(TestScanValidate, SummaryPassedAndDerivedCountSemantics)
{
  ChainVerificationResult chain;
  chain.expected_entry_count = 10;
  chain.covered_entry_count = 8;
  chain.traced_element_count = 9;
  chain.matched_element_count = 7;
  EXPECT_EQ(chain.missingEntryCount(), 2);
  EXPECT_EQ(chain.unmatchedElementCount(), 2);

  ChainVerificationSummary summary;
  EXPECT_FALSE(summary.passed());

  summary.total_chains = 2;
  summary.verified_chains = 2;
  summary.failed_chains = 0;
  EXPECT_TRUE(summary.passed());

  summary.verified_chains = 1;
  summary.failed_chains = 1;
  EXPECT_FALSE(summary.passed());
}

TEST(TestScanValidate, FormatReportIncludesFailureDetails)
{
  utl::Logger logger;
  ScanValidate validator(/*db=*/nullptr, /*sta=*/nullptr, &logger);

  ChainVerificationSummary summary;
  summary.total_chains = 2;
  summary.verified_chains = 1;
  summary.failed_chains = 1;

  ChainVerificationResult ok_chain;
  ok_chain.chain_index = 0;
  ok_chain.chain_name = "chain_0";
  ok_chain.is_verified = true;
  summary.chain_results.push_back(ok_chain);

  ChainVerificationResult bad_chain;
  bad_chain.chain_index = 1;
  bad_chain.chain_name = "chain_1";
  bad_chain.is_verified = false;
  bad_chain.trace_failure.error = ScanErrorType::MuxNotSensitized;
  bad_chain.trace_failure.stuck_at_pin = "u_mux/S";
  bad_chain.failure_reasons.emplace_back("Select pin evaluated to X");
  summary.chain_results.push_back(bad_chain);

  const std::string report = validator.formatReport(summary);
  EXPECT_NE(report.find("1/2 chain(s) verified (1 failed)."),
            std::string::npos);
  EXPECT_EQ(report.find("chain_0"), std::string::npos);
  EXPECT_NE(report.find("FAIL [1] chain_1 (MuxNotSensitized) at u_mux/S"),
            std::string::npos);
  EXPECT_NE(report.find("Select pin evaluated to X"), std::string::npos);
}

// Verifies skeleton chain enumeration over populated odb::dbDft scan chains
// prior to full backtracing and chain-verification integration.
TEST(TestScanValidate, ValidateEnumeratesPopulatedDbScanChains)
{
  utl::Logger logger;
  odb::dbBlock* block = nullptr;
  DbPtr db = createEmptyBlockDb(&logger, block);

  ScanValidate validator(db.get(), /*sta=*/nullptr, &logger);
  const ChainVerificationSummary empty_summary = validator.validate();
  EXPECT_FALSE(empty_summary.passed());
  EXPECT_EQ(empty_summary.total_chains, 0);

  odb::dbDft* db_dft = block->getDft();
  odb::dbScanChain* chain0 = odb::dbScanChain::create(db_dft);
  chain0->setName("chain_0");
  odb::dbScanChain* chain1 = odb::dbScanChain::create(db_dft);
  chain1->setName("chain_1");

  EXPECT_THROW(validator.validate("shift.sdc"), std::runtime_error);

  const ChainVerificationSummary populated_summary = validator.validate();
  EXPECT_FALSE(populated_summary.passed());
  EXPECT_EQ(populated_summary.total_chains, 2);
  EXPECT_EQ(populated_summary.verified_chains, 0);
  EXPECT_EQ(populated_summary.failed_chains, 2);
  ASSERT_EQ(populated_summary.chain_results.size(), 2);
  EXPECT_EQ(populated_summary.chain_results[0].chain_name, "chain_0");
  EXPECT_FALSE(populated_summary.chain_results[0].is_verified);
  ASSERT_FALSE(populated_summary.chain_results[0].failure_reasons.empty());
  EXPECT_NE(populated_summary.chain_results[0].failure_reasons[0].find(
                "not yet implemented"),
            std::string::npos);
  EXPECT_EQ(populated_summary.chain_results[1].chain_name, "chain_1");
  EXPECT_FALSE(populated_summary.chain_results[1].is_verified);
}

}  // namespace
}  // namespace dft::test

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "ScanValidateTypes.hh"

#include <string_view>

namespace dft::validate {

std::string_view toString(const LogicValue value)
{
  switch (value) {
    case LogicValue::Zero:
      return "0";
    case LogicValue::One:
      return "1";
    case LogicValue::Unknown:
      return "X";
    case LogicValue::HighZ:
      return "Z";
  }
  return "X";
}

std::string_view toString(const ScanErrorType error)
{
  switch (error) {
    case ScanErrorType::None:
      return "None";
    case ScanErrorType::TestModeNotActive:
      return "TestModeNotActive";
    case ScanErrorType::HangingPin:
      return "HangingPin";
    case ScanErrorType::MultiDriverNet:
      return "MultiDriverNet";
    case ScanErrorType::LoopDetected:
      return "LoopDetected";
    case ScanErrorType::BlockedByLogic:
      return "BlockedByLogic";
    case ScanErrorType::MuxNotSensitized:
      return "MuxNotSensitized";
    case ScanErrorType::ScanEnableInvalid:
      return "ScanEnableInvalid";
    case ScanErrorType::ClockOrResetInvalid:
      return "ClockOrResetInvalid";
    case ScanErrorType::GroupMismatch:
      return "GroupMismatch";
    case ScanErrorType::EdgeOrderViolation:
      return "EdgeOrderViolation";
    case ScanErrorType::WrongStartPinReached:
      return "WrongStartPinReached";
    case ScanErrorType::FlopCountMismatch:
      return "FlopCountMismatch";
    case ScanErrorType::UnmatchedElement:
      return "UnmatchedElement";
    case ScanErrorType::MissingExpectedElement:
      return "MissingExpectedElement";
  }
  return "Unknown";
}

}  // namespace dft::validate

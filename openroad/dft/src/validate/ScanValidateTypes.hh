// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "ClockDomain.hh"
#include "odb/db.h"

namespace dft::validate {

// Four-valued logic state used during shift-mode constant propagation.
// HighZ represents a disabled (disconnected) tristate/INOUT driver, which is
// ignored when checking for multi-driver contention on a net.
enum class LogicValue
{
  Zero,     // Logic 0
  One,      // Logic 1
  Unknown,  // X (undetermined or conflicting drivers)
  HighZ     // Z (high-impedance / switched-off tristate or INOUT driver)
};

// DFT operating mode under which scan connectivity is evaluated.
enum class ModeOfOperation
{
  ShiftMode,
  CaptureMode
};

// Coarse circuit component categories encountered while backtracing scan paths.
enum class ComponentCategory
{
  ExternalPin,        // Top-level block port (e.g. scan-in / scan-out)
  FlipFlop,           // Sequential flip-flop (see FlipFlopType)
  Latch,              // Transparent latch (see LatchType)
  Mux,                // Multiplexer (e.g. pin-sharing or bypass MUX)
  Buffer,             // Non-inverting repeater buffer
  Inverter,           // Inverting gate (flips inversion parity)
  TristateBuffer,     // Tristate buffer or bidirectional I/O driver
  CombinationalGate,  // Functional combinational gate (AND, OR, NAND, NOR, XOR)
  Macro,              // Hard macro / IP block (see MacroType)
  LowPowerCell,       // UPF power-domain cell (see LowPowerCellType)
  Unknown             // Unclassified instance
};

// Flip-flop subcategories under ComponentCategory::FlipFlop.
enum class FlipFlopType
{
  Scan,          // Single-bit scannable flip-flop (SDFF)
  MultiBitScan,  // Banked multi-bit scannable flip-flop (MBFF)
  Regular        // Non-scan flip-flop (missing scan-in / scan-enable)
};

// Latch subcategories under ComponentCategory::Latch.
enum class LatchType
{
  Lockup,  // Lockup latch inserted between clock domains or edges
  Regular  // Functional transparent latch
};

// Hard macro subcategories under ComponentCategory::Macro.
enum class MacroType
{
  Memory,  // SRAM, ROM, or register file with scan collar/wrapper
  Edt,     // Embedded deterministic test decompressor or compactor
  Ijtag,   // IEEE 1687 IJTAG SIB, TDR, or access port
  Mbist,   // Memory BIST controller or collar logic
  HardIp,  // Analog, PHY, PLL, or SerDes hard IP block
  Generic  // Unclassified hard macro
};

// UPF low-power cell subcategories under ComponentCategory::LowPowerCell.
enum class LowPowerCellType
{
  Isolation,     // Isolation clamp cell between power domains
  LevelShifter,  // Voltage level-shifter (including enable level-shifter)
  Retention      // State-retention flip-flop with save/restore control
};

using ComponentSubtype = std::variant<std::monostate,
                                      FlipFlopType,
                                      LatchType,
                                      MacroType,
                                      LowPowerCellType>;

// Type-safe combination of coarse component category and family-specific
// subcategory. Private construction and typed factory methods enforce that
// category and subtype always match (invalid pairs cannot be constructed).
class ComponentKind
{
 public:
  static ComponentKind flipFlop(FlipFlopType type)
  {
    return ComponentKind(ComponentCategory::FlipFlop, type);
  }

  static ComponentKind latch(LatchType type)
  {
    return ComponentKind(ComponentCategory::Latch, type);
  }

  static ComponentKind macro(MacroType type)
  {
    return ComponentKind(ComponentCategory::Macro, type);
  }

  static ComponentKind lowPowerCell(LowPowerCellType type)
  {
    return ComponentKind(ComponentCategory::LowPowerCell, type);
  }

  static ComponentKind externalPin()
  {
    return ComponentKind(ComponentCategory::ExternalPin, std::monostate{});
  }

  static ComponentKind mux()
  {
    return ComponentKind(ComponentCategory::Mux, std::monostate{});
  }

  static ComponentKind buffer()
  {
    return ComponentKind(ComponentCategory::Buffer, std::monostate{});
  }

  static ComponentKind inverter()
  {
    return ComponentKind(ComponentCategory::Inverter, std::monostate{});
  }

  static ComponentKind tristateBuffer()
  {
    return ComponentKind(ComponentCategory::TristateBuffer, std::monostate{});
  }

  static ComponentKind combinationalGate()
  {
    return ComponentKind(ComponentCategory::CombinationalGate,
                         std::monostate{});
  }

  static ComponentKind unknown()
  {
    return ComponentKind(ComponentCategory::Unknown, std::monostate{});
  }

  ComponentKind() = default;

  ComponentCategory category() const { return category_; }
  const ComponentSubtype& subtype() const { return subtype_; }

  std::optional<FlipFlopType> flipFlopType() const
  {
    if (const auto* val = std::get_if<FlipFlopType>(&subtype_)) {
      return *val;
    }
    return std::nullopt;
  }

  std::optional<LatchType> latchType() const
  {
    if (const auto* val = std::get_if<LatchType>(&subtype_)) {
      return *val;
    }
    return std::nullopt;
  }

  std::optional<MacroType> macroType() const
  {
    if (const auto* val = std::get_if<MacroType>(&subtype_)) {
      return *val;
    }
    return std::nullopt;
  }

  std::optional<LowPowerCellType> lowPowerCellType() const
  {
    if (const auto* val = std::get_if<LowPowerCellType>(&subtype_)) {
      return *val;
    }
    return std::nullopt;
  }

  bool operator==(const ComponentKind& other) const
  {
    return category_ == other.category_ && subtype_ == other.subtype_;
  }

  bool operator!=(const ComponentKind& other) const
  {
    return !(*this == other);
  }

 private:
  ComponentKind(ComponentCategory category, ComponentSubtype subtype)
      : category_(category), subtype_(subtype)
  {
  }

  ComponentCategory category_ = ComponentCategory::Unknown;
  ComponentSubtype subtype_ = std::monostate{};
};

// Specific failure codes produced when scan backtracing or verification fails.
enum class ScanErrorType
{
  None,
  TestModeNotActive,
  HangingPin,
  // More than one active (non-HighZ) driver contends on the same net in shift
  // mode; INOUT ports or disabled tristate drivers in HighZ do not trigger it.
  MultiDriverNet,
  LoopDetected,
  BlockedByLogic,
  MuxNotSensitized,
  ScanEnableInvalid,
  ClockOrResetInvalid,
  GroupMismatch,
  EdgeOrderViolation,
  WrongStartPinReached,
  FlopCountMismatch,
  UnmatchedElement,
  MissingExpectedElement
};

// Enum-to-string formatters for types emitted in validation diagnostics and
// debug output.
std::string_view toString(LogicValue value);
std::string_view toString(ScanErrorType error);

// A single sequential or macro scan element visited along a traced chain.
struct TracedElement
{
  odb::dbInst* inst = nullptr;
  std::string instance_name;
  ComponentKind component_kind = ComponentKind::flipFlop(FlipFlopType::Scan);
  // Cumulative signal inversion parity relative to the chain's stop pin.
  bool is_inverted = false;
  // Clock edge when applicable and known (reuses ClockEdge from ClockDomain).
  std::optional<dft::ClockEdge> clock_edge;
  // Bit lane index for multi-bit flip-flops (std::nullopt for single-bit).
  std::optional<int> bit_index;
};

// Diagnostic details captured at the point where backtracing stopped.
struct TraceFailureInfo
{
  ScanErrorType error = ScanErrorType::None;
  std::string stuck_at_pin;
  std::string reason;
};

// Raw structural backtrace output for one scan chain (ordered start -> stop).
struct ChainTraceResult
{
  std::string chain_name;
  std::string start_pin;
  std::string stop_pin;
  bool traced_success = false;
  TraceFailureInfo failure;
  std::vector<TracedElement> elements;
};

// Detailed verification outcome for a single scan chain against its expected
// OpenDB / SCANDEF specification.
struct ChainVerificationResult
{
  int chain_index = 0;
  std::string chain_name;

  // True when structural backtracing reached START from STOP without errors.
  bool reached_start_from_stop = false;
  // True when every traced element belongs to this chain's OpenDB spec.
  bool all_elements_in_spec = false;
  // True when every expected OpenDB spec entry was visited by the backtrace.
  bool all_spec_elements_covered = false;
  // Overall PASS/FAIL verdict (logical AND of all three checks above).
  bool is_verified = false;

  // Number of scan instances listed in OpenDB / SCANDEF for this chain.
  int expected_entry_count = 0;
  // Number of expected OpenDB / SCANDEF entries covered by the backtrace.
  int covered_entry_count = 0;
  // Total scan elements (or multi-bit lanes) physically traced STOP -> START.
  int traced_element_count = 0;
  // Number of traced elements that matched an expected entry on this chain.
  int matched_element_count = 0;

  TraceFailureInfo trace_failure;

  // Index of the first off-chain traced element (-1 if none).
  int first_unmatched_index = -1;
  std::string last_valid_element;
  std::string first_unmatched_element;
  std::string first_missing_element;
  std::vector<std::string> failure_reasons;

  int missingEntryCount() const
  {
    return expected_entry_count - covered_entry_count;
  }

  int unmatchedElementCount() const
  {
    return traced_element_count - matched_element_count;
  }
};

// Aggregated validation metrics and per-chain outcomes across all chains.
struct ChainVerificationSummary
{
  int total_chains = 0;
  int verified_chains = 0;
  int failed_chains = 0;
  int backtrace_failed_count = 0;
  int unmatched_elements_chain_count = 0;
  int incomplete_coverage_count = 0;
  std::vector<ChainVerificationResult> chain_results;

  bool passed() const { return total_chains > 0 && failed_chains == 0; }
};

}  // namespace dft::validate

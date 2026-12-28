// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Design-wide table of Liberty cells used by kCell objects, mapped registers,
// and Liberty black-box modules. Each cell gets a dense LibCellId.
//
// LibCellInfo exposes two views of a cell's signal pins (power/ground,
// internal, bundle containers, unknown-direction, and invalid bus ports are
// excluded from both):
//   - Bit-blasted pins: inputs(), outputs(), and triPins() (buses expanded
//     bit-0-first = rightmost toIndex first), used by kCell, mapped registers,
//     mappers, and functional/timing models.
//   - Declared interface ports: declaredPorts() (buses unexpanded, computed on
//     demand), used by black-box modules and RTL importer stubs.
//
// Read-only by default, like NameInterner: adding a new cell requires write
// mode (Design::ExclusiveWriteScope). The table keeps pointers into the Liberty
// library, which must outlive it (and its Design).

#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>  // IWYU pragma: keep (used in asserts)
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/Ids.h"
#include "syn/lir/TriTypes.h"

namespace sta {
class LibertyCell;
class LibertyPort;
}  // namespace sta

namespace syn::lir {

// How instances of a Liberty cell are represented.
enum class LibCellKind : uint8_t
{
  // No state, and every output is a known function of the inputs only: a
  // kCell.
  kCombinational,
  // Integrated clock gate: a kCell; in cycle semantics GCLK = CLK & enable
  // (latch_posedge) or CLK | !enable (latch_negedge).
  kClockGate,
  // An ff or latch (async flops included) whose every output depends only
  // on the state: a mapped RegOut/RegIn pair.
  kRegister,
  // Any cell not modeled by the kinds above: an instance of a black-box
  // module, which passes leave alone. Examples: cells with `bus` pins; cells
  // without outputs (antenna, filler); cells with bidirectional or tristate
  // (three_state) pins (pads, TBUF/TINV, tristate latches/flops); hard macros,
  // memories, interface-timing models; outputs with no function or reading
  // another output or an internal pin; clock-to-output arcs without an ff or
  // latch; statetable cells other than clock gates; stateful cells whose
  // output reads an input; state only in the test_cell.
  kBlackBox,
};

// One bidirectional or tristate bit pin on a Liberty cell.
struct LibTriPin
{
  sta::LibertyPort* port = nullptr;
  TriPortDir dir = TriPortDir::kInout;

  bool operator==(const LibTriPin&) const = default;
};

// Signal direction of a declared Liberty cell port.
enum class LibCellPortDir : uint8_t
{
  kInput,
  kOutput,
  kInout,
  kTristateOutput,
};

// One declared interface port of a Liberty cell (scalar pin, bundle member, or
// unexpanded bus), as RTL instantiates it.
struct LibCellPortDecl
{
  sta::LibertyPort* port = nullptr;
  LibCellPortDir dir = LibCellPortDir::kInput;
  // Inclusive [from:to] bounds for Liberty `bus` ports; nullopt for scalar
  // pins and `bundle` members.
  std::optional<BitRange> bus_range;

  bool operator==(const LibCellPortDecl&) const = default;
};

// Bit width of `decl` (1 for scalar pins and bundle members).
constexpr int libCellPortWidth(const LibCellPortDecl& decl)
{
  if (!decl.bus_range.has_value()) {
    return 1;
  }
  const int64_t width = decl.bus_range->width();
  assert(width <= std::numeric_limits<int>::max());
  return static_cast<int>(width);
}

// Returns "combinational", "clock_gate", "register" or "black_box".
std::string_view libCellKindName(LibCellKind kind);

class LibCellInfo
{
 public:
  explicit LibCellInfo(sta::LibertyCell* cell);
  LibCellInfo(const LibCellInfo&) = delete;
  LibCellInfo& operator=(const LibCellInfo&) = delete;

  sta::LibertyCell* cell() const { return cell_; }
  std::string_view name() const;
  // True if the cell has an ff/latch group or a statetable (clock gates
  // included), in the cell or only in its test_cell. Use kind() to choose a
  // representation.
  bool isSequential() const;
  LibCellKind kind() const { return kind_; }
  // Isolation, level-shifter, always-on and coarse-grain switch cells, and
  // cells with a switch pin or a backup or internal (switched) rail.
  bool isPowerSensitive() const { return is_power_sensitive_; }
  // 1-bit kRegister cells matching RegisterModel: one ff or latch using every
  // input, state read only by next_state, no pulse clock. Power-sensitive
  // cells included: passes that must not touch them check isPowerSensitive().
  bool isModeledRegister() const { return is_modeled_register_; }

  // Bit-blasted signal pins in Liberty port order. Buses expand bit-0-first
  // (rightmost toIndex first, matching BitRange); bundle containers are
  // skipped because OpenSTA exposes their scalar members directly.
  std::span<sta::LibertyPort* const> inputs() const
      ABSL_ATTRIBUTE_LIFETIME_BOUND
  {
    return inputs_;
  }
  // Plain output bit pins (tristate outputs live in triPins()). On a kCell or
  // mapped register, output 0 is the owner's value and output k >= 1 is a kFan.
  std::span<sta::LibertyPort* const> outputs() const
      ABSL_ATTRIBUTE_LIFETIME_BOUND
  {
    return outputs_;
  }
  // Bidirectional (kInout) and tristate/three_state (kTristateOutput) bit pins.
  std::span<const LibTriPin> triPins() const ABSL_ATTRIBUTE_LIFETIME_BOUND
  {
    return tri_pins_;
  }
  // Declared interface ports in Liberty order (buses unexpanded; bundle
  // containers, power/ground, internal, and invalid ports skipped), computed
  // on demand from `cell_`.
  std::vector<LibCellPortDecl> declaredPorts() const;

  int numInputs() const { return static_cast<int>(inputs_.size()); }
  int numOutputs() const { return static_cast<int>(outputs_.size()); }
  int numTriPins() const { return static_cast<int>(tri_pins_.size()); }

  sta::LibertyPort* input(int k) const
  {
    assert(k >= 0 && k < numInputs());
    return inputs_[k];
  }
  sta::LibertyPort* output(int k) const
  {
    assert(k >= 0 && k < numOutputs());
    return outputs_[k];
  }
  LibTriPin triPin(int k) const;

  // Index of `port` (or port named `name`) in inputs(), outputs(), or
  // triPins(), or -1.
  int findInput(const sta::LibertyPort* port) const;
  int findInput(std::string_view name) const;
  int findOutput(const sta::LibertyPort* port) const;
  int findOutput(std::string_view name) const;
  int findTriPin(const sta::LibertyPort* port) const;
  int findTriPin(std::string_view name) const;

  size_t memoryBytes() const;

  // Pin shape flags for importers and mapper library filters:
  // True for cells with any non-PG, non-internal Liberty `bus` port (not
  // `bundle` containers). Valid bus cells classify as kBlackBox and pass
  // checkSupported().
  bool hasBusPins() const { return has_bus_pins_; }
  // True for a `bus` port with negative bounds or inconsistent member
  // directions/tristate attributes; rejected by checkSupported().
  bool hasUnsupportedBusPins() const { return has_unsupported_bus_pins_; }
  // True for cells with any `inout` pin; classifies as kBlackBox.
  bool hasBidirectionalPins() const { return has_bidirectional_pins_; }
  // True for cells with any pin lacking a direction; rejected by
  // checkSupported().
  bool hasUnknownDirectionPins() const { return has_unknown_direction_pins_; }
  // True for cells with any tristate / three_state output; classifies as
  // kBlackBox.
  bool hasTristateOutputs() const { return has_tristate_outputs_; }

  // OK if instances of the cell can be represented, else Unimplemented
  // (hasUnknownDirectionPins() or hasUnsupportedBusPins()).
  absl::Status checkSupported() const;

  // Deterministic checksum of the name, kind and port names.
  uint64_t checksum() const;

 private:
  void collectPins();

  sta::LibertyCell* cell_ = nullptr;
  std::vector<sta::LibertyPort*> inputs_;
  std::vector<sta::LibertyPort*> outputs_;
  std::vector<LibTriPin> tri_pins_;
  LibCellKind kind_ = LibCellKind::kCombinational;
  bool is_power_sensitive_ = false;
  bool is_modeled_register_ = false;
  bool has_bus_pins_ = false;
  bool has_unsupported_bus_pins_ = false;
  bool has_bidirectional_pins_ = false;
  bool has_unknown_direction_pins_ = false;
  bool has_tristate_outputs_ = false;
};

class LibCellTable
{
 public:
  LibCellTable() = default;
  LibCellTable(const LibCellTable&) = delete;
  LibCellTable& operator=(const LibCellTable&) = delete;

  // Returns the id of non-null `cell`, adding it if needed. In read-only mode
  // `cell` must already be interned.
  LibCellId intern(sta::LibertyCell* cell);
  // Returns the id of `cell`, or an invalid id. Not allowed in
  // concurrent-write mode.
  LibCellId find(const sta::LibertyCell* cell) const;

  // The descriptor of a valid id. The reference lives as long as the table.
  const LibCellInfo& info(LibCellId id) const;
  sta::LibertyCell* cell(LibCellId id) const { return info(id).cell(); }
  // Deterministic checksum of the cell of `id` (0 if `id` is invalid).
  uint64_t checksum(LibCellId id) const
  {
    return id.isValid() ? info(id).checksum() : 0;
  }

  size_t size() const;
  size_t memoryBytes() const;

  TableMode mode() const { return mode_.load(std::memory_order_relaxed); }
  bool isReadOnly() const { return mode() == TableMode::kReadOnly; }
  bool isWritable() const { return mode() != TableMode::kReadOnly; }
  bool isConcurrentWrite() const
  {
    return mode() == TableMode::kConcurrentWrite;
  }
  // Call only while no other thread uses the table.
  void setMode(TableMode mode) { mode_.store(mode, std::memory_order_relaxed); }

 private:
  absl::Mutex* lockIfConcurrent() const
  {
    return isConcurrentWrite() ? &mutex_ : nullptr;
  }
  // Unlocked: the caller holds `mutex_` or no other thread is writing.
  LibCellId lookup(const sta::LibertyCell* cell) const
      ABSL_NO_THREAD_SAFETY_ANALYSIS;
  const LibCellInfo& infoAt(LibCellId id) const ABSL_NO_THREAD_SAFETY_ANALYSIS;
  size_t cellCount() const ABSL_NO_THREAD_SAFETY_ANALYSIS;
  LibCellId internUnlocked(sta::LibertyCell* cell)
      ABSL_NO_THREAD_SAFETY_ANALYSIS;

  std::atomic<TableMode> mode_{TableMode::kReadOnly};
  mutable absl::Mutex mutex_;
  // unique_ptr keeps LibCellInfo addresses stable while the table grows.
  std::vector<std::unique_ptr<LibCellInfo>> cells_ ABSL_GUARDED_BY(mutex_);
  absl::flat_hash_map<const sta::LibertyCell*, LibCellId> ids_
      ABSL_GUARDED_BY(mutex_);
};

}  // namespace syn::lir

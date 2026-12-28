// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/LibCellTable.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>  // IWYU pragma: keep (used in asserts)
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "sta/FuncExpr.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Sequential.hh"
#include "syn/lir/BitRange.h"
#include "syn/lir/Ids.h"
#include "syn/lir/TriTypes.h"
#include "syn/utils/Checksum.h"

namespace syn::lir {
namespace {

enum class PortScanStatus : uint8_t
{
  kSkip,
  kPort,
  kUnknownDir,
  kUnsupportedBus,
};

struct ScannedPort
{
  PortScanStatus status = PortScanStatus::kSkip;
  LibCellPortDecl decl;
};

enum class BitKind : uint8_t
{
  kPg,
  kInternal,
  kUnknown,
  kInput,
  kOutput,
  kInout,
  kTristateOutput,
};

BitKind classifyBit(const sta::LibertyPort* port,
                    bool parent_has_tristate_en = false)
{
  const sta::PortDirection* d = port->direction();
  if (port->isPwrGnd() || d->isPowerGround()) {
    return BitKind::kPg;
  }
  if (d->isInternal()) {
    return BitKind::kInternal;
  }
  if (d->isUnknown()) {
    return BitKind::kUnknown;
  }
  if (d->isBidirect()) {
    return BitKind::kInout;
  }
  if (d->isTristate()
      || (d->isOutput()
          && (parent_has_tristate_en || port->tristateEnable() != nullptr))) {
    return BitKind::kTristateOutput;
  }
  if (d->isInput()) {
    return BitKind::kInput;
  }
  if (d->isOutput()) {
    return BitKind::kOutput;
  }
  assert(false && "unhandled sta::PortDirection");
  return BitKind::kUnknown;
}

LibCellPortDir toPortDir(BitKind kind)
{
  switch (kind) {
    case BitKind::kInput:
      return LibCellPortDir::kInput;
    case BitKind::kOutput:
      return LibCellPortDir::kOutput;
    case BitKind::kInout:
      return LibCellPortDir::kInout;
    case BitKind::kTristateOutput:
      return LibCellPortDir::kTristateOutput;
    case BitKind::kPg:
    case BitKind::kInternal:
    case BitKind::kUnknown:
      break;
  }
  assert(false && "non-signal BitKind");
  return LibCellPortDir::kInput;
}

ScannedPort scanBusPort(sta::LibertyPort* port)
{
  const bool parent_tri = port->tristateEnable() != nullptr;
  std::optional<BitKind> uniform;
  bool any_unknown = false;
  int64_t count = 0;

  sta::LibertyPortMemberIterator members(port);
  while (members.hasNext()) {
    const BitKind kind = classifyBit(members.next(), parent_tri);
    ++count;
    if (kind == BitKind::kUnknown) {
      any_unknown = true;
      continue;
    }
    if (!uniform.has_value()) {
      uniform = kind;
    } else if (*uniform != kind) {
      return {.status = PortScanStatus::kUnsupportedBus, .decl = {}};
    }
  }
  if (count == 0) {
    return {.status = PortScanStatus::kUnsupportedBus, .decl = {}};
  }
  if (any_unknown || !uniform.has_value()) {
    return {.status = PortScanStatus::kUnknownDir, .decl = {}};
  }
  // Skip all-PG and all-internal buses (including OpenSTA ff_bank's internal
  // IQ/IQN state buses) before treating the cell as having bus pins.
  if (*uniform == BitKind::kPg || *uniform == BitKind::kInternal) {
    return {};
  }
  const int from = port->fromIndex();
  const int to = port->toIndex();
  if (from < 0 || to < 0) {
    return {.status = PortScanStatus::kUnsupportedBus, .decl = {}};
  }
  const BitRange range(static_cast<int32_t>(from), static_cast<int32_t>(to));
  if (range.width() != count
      || range.width() > std::numeric_limits<int>::max()) {
    return {.status = PortScanStatus::kUnsupportedBus, .decl = {}};
  }
  return {
      .status = PortScanStatus::kPort,
      .decl = LibCellPortDecl{
          .port = port,
          .dir = toPortDir(*uniform),
          .bus_range = range,
      },
  };
}

// Classifies one top-level Liberty port from `LibertyCellPortIterator`.
// Shared by `collectPins()` and `declaredPorts()` so pin expansion, black-box
// ports, and importer stubs stay consistent.
ScannedPort scanPort(sta::LibertyPort* port)
{
  // OpenSTA visits both a bundle container and its scalar members as top-level
  // ports. Skip the container before direction checks so a bundle without a
  // group-level direction does not falsely flag unknown-direction pins.
  if (port->isPwrGnd() || port->isBundle()) {
    return {};
  }
  if (port->isBus()) {
    return scanBusPort(port);
  }
  const BitKind kind = classifyBit(port);
  if (kind == BitKind::kPg || kind == BitKind::kInternal) {
    return {};
  }
  if (kind == BitKind::kUnknown) {
    return {.status = PortScanStatus::kUnknownDir, .decl = {}};
  }
  return {
      .status = PortScanStatus::kPort,
      .decl = LibCellPortDecl{
          .port = port,
          .dir = toPortDir(kind),
          .bus_range = std::nullopt,
      },
  };
}

// Appends `make(bit)` for each bit of non-bundle `port`. A bus expands
// bit-0-first (rightmost `toIndex` first), matching BitRange.
template <typename Out, typename Make>
void appendPortBits(sta::LibertyPort* port, Out& out, Make make)
{
  if (!port->isBus()) {
    out.push_back(make(port));
    return;
  }
  const std::ptrdiff_t begin = std::ssize(out);
  sta::LibertyPortMemberIterator members(port);
  while (members.hasNext()) {
    out.push_back(make(members.next()));
  }
  // LibertyPortMemberIterator always yields [fromIndex .. toIndex] (MSB..LSB),
  // whereas L-IR bit 0 is always the rightmost (`toIndex`) bit.
  std::reverse(out.begin() + begin, out.end());
}

int findTriPinByPtr(std::span<const LibTriPin> pins,
                    const sta::LibertyPort* target)
{
  const int n = static_cast<int>(pins.size());
  for (int i = 0; i < n; ++i) {
    if (pins[i].port == target) {
      return i;
    }
  }
  return -1;
}

int findTriPinByName(std::span<const LibTriPin> pins, std::string_view name)
{
  const int n = static_cast<int>(pins.size());
  for (int i = 0; i < n; ++i) {
    if (pins[i].port->name() == name) {
      return i;
    }
  }
  return -1;
}

int findPortByPtr(std::span<sta::LibertyPort* const> ports,
                  const sta::LibertyPort* target)
{
  const int n = static_cast<int>(ports.size());
  for (int i = 0; i < n; ++i) {
    if (ports[i] == target) {
      return i;
    }
  }
  return -1;
}

int findPortByName(std::span<sta::LibertyPort* const> ports,
                   std::string_view name)
{
  const int n = static_cast<int>(ports.size());
  for (int i = 0; i < n; ++i) {
    if (ports[i]->name() == name) {
      return i;
    }
  }
  return -1;
}

// True if `port` is a state variable of one of `cell`'s ff or latch groups
// (e.g. IQ or IQN of ff (IQ, IQN)).
bool isStatePort(const sta::LibertyCell* cell, const sta::LibertyPort* port)
{
  for (const sta::Sequential& seq : cell->sequentials()) {
    if (seq.output() == port || seq.outputInv() == port) {
      return true;
    }
  }
  return false;
}

// True if output `port` depends only on the state of `cell`'s ff or latch:
// it is a state variable, or its function reads state variables only.
// Tristate outputs (by direction or by three_state expression) and outputs
// without a known function are false.
bool dependsOnlyOnState(const sta::LibertyCell* cell,
                        const sta::LibertyPort* port)
{
  if (port->direction()->isTristate() || port->tristateEnable() != nullptr) {
    return false;
  }
  if (isStatePort(cell, port)) {
    return true;
  }
  const sta::FuncExpr* function = port->function();
  if (function == nullptr) {
    return false;
  }
  const sta::LibertyPortSet reads = function->ports();
  if (reads.empty()) {
    return false;  // a constant
  }
  for (const sta::LibertyPort* read : reads) {
    if (!isStatePort(cell, read)) {
      return false;
    }
  }
  return true;
}

bool isSupportedFuncExpr(const sta::FuncExpr* expr)
{
  switch (expr->op()) {
    case sta::FuncExpr::Op::port:
      return expr->port() != nullptr;
    case sta::FuncExpr::Op::not_:
      return expr->left() != nullptr && isSupportedFuncExpr(expr->left());
    case sta::FuncExpr::Op::and_:
    case sta::FuncExpr::Op::or_:
    case sta::FuncExpr::Op::xor_:
      return expr->left() != nullptr && expr->right() != nullptr
             && isSupportedFuncExpr(expr->left())
             && isSupportedFuncExpr(expr->right());
    case sta::FuncExpr::Op::one:
    case sta::FuncExpr::Op::zero:
      return true;
  }
  return false;
}

// True if every output has a known function that reads only the cell's
// inputs (a combinational cell can then be a kCell). An output reading
// another output or an internal pin is false.
bool allOutputsAreInputFunctions(std::span<sta::LibertyPort* const> inputs,
                                 std::span<sta::LibertyPort* const> outputs)
{
  for (const sta::LibertyPort* port : outputs) {
    const sta::FuncExpr* function = port->function();
    if (function == nullptr || !isSupportedFuncExpr(function)) {
      return false;
    }
    for (const sta::LibertyPort* read : function->ports()) {
      if (findPortByPtr(inputs, read) < 0) {
        return false;
      }
    }
  }
  return true;
}

// True for pads, hard macros, memories and interface-timing models: never
// logic to restructure, whatever their functions say (as in rsz and cut).
bool isOpaqueBlock(const sta::LibertyCell* cell)
{
  return cell->isPad() || cell->isMacro() || cell->isMemory()
         || cell->interfaceTiming();
}

// True if `cell`'s ff, latch or statetable is only in its test_cell, which
// OpenSTA keeps as a separate cell.
bool hasOnlyTestCellState(const sta::LibertyCell* cell)
{
  return !cell->isSequential() && cell->testCell() != nullptr
         && cell->testCell()->isSequential();
}

LibCellKind classify(const sta::LibertyCell* cell,
                     bool has_bus_pins,
                     std::span<sta::LibertyPort* const> inputs,
                     std::span<sta::LibertyPort* const> outputs,
                     std::span<const LibTriPin> tri_pins)
{
  if (has_bus_pins || !tri_pins.empty() || outputs.empty()
      || isOpaqueBlock(cell)) {
    return LibCellKind::kBlackBox;
  }
  if (cell->isClockGate()) {
    return LibCellKind::kClockGate;
  }
  // The test cell's ports are separate objects, not tied to the cell's
  // outputs yet: a black box for now.
  if (hasOnlyTestCellState(cell)) {
    return LibCellKind::kBlackBox;
  }
  // Other statetable cells (synchronizers, retention flops, ...) have no ff
  // or latch and OpenSTA does not read their state_function: black boxes.
  if (cell->statetable() != nullptr) {
    return LibCellKind::kBlackBox;
  }
  if (!cell->isSequential()) {
    // A clock-to-output arc without an ff or latch is state OpenSTA did not
    // model.
    if (cell->hasInferedRegTimingArcs()) {
      return LibCellKind::kBlackBox;
    }
    return allOutputsAreInputFunctions(inputs, outputs)
               ? LibCellKind::kCombinational
               : LibCellKind::kBlackBox;
  }
  for (const sta::LibertyPort* port : outputs) {
    if (!dependsOnlyOnState(cell, port)) {
      return LibCellKind::kBlackBox;
    }
  }
  return LibCellKind::kRegister;
}

// Backup rails (retention, always-on) and internal rails (the switched
// supply of a power switch). Primary rails and wells do not count: most
// cells have well pins.
bool isBackupOrSwitchedRail(const sta::LibertyPort* port)
{
  const sta::PwrGndType pg = port->pwrGndType();
  return pg == sta::PwrGndType::backup_power
         || pg == sta::PwrGndType::backup_ground
         || pg == sta::PwrGndType::internal_power
         || pg == sta::PwrGndType::internal_ground;
}

bool hasPowerPortFlag(const sta::LibertyPort* port)
{
  return port->isolationCellData() || port->isolationCellEnable()
         || port->levelShifterData() || port->isSwitch();
}

bool hasPowerPinFlag(const sta::LibertyPort* port)
{
  if (hasPowerPortFlag(port)) {
    return true;
  }
  if (!port->isBus()) {
    return false;
  }
  sta::LibertyPortMemberIterator members(port);
  while (members.hasNext()) {
    if (hasPowerPortFlag(members.next())) {
      return true;
    }
  }
  return false;
}

bool isPowerSensitiveCell(const sta::LibertyCell* cell)
{
  // switchCellType() is fine_grain by default on every cell; only
  // coarse_grain comes from the library.
  if (cell->isIsolationCell() || cell->isLevelShifter() || cell->alwaysOn()
      || cell->switchCellType() == sta::SwitchCellType::coarse_grain) {
    return true;
  }
  sta::LibertyCellPortIterator ports(cell);
  while (ports.hasNext()) {
    const sta::LibertyPort* port = ports.next();
    if (port->isPwrGnd()) {
      if (isBackupOrSwitchedRail(port)) {
        return true;
      }
      continue;
    }
    // Internal pins included: a switch_pin may be internal.
    if (hasPowerPinFlag(port)) {
      return true;
    }
  }
  return false;
}

bool isModeledRegisterCell(const LibCellInfo& info)
{
  if (info.kind() != LibCellKind::kRegister || info.hasTristateOutputs()
      || !info.checkSupported().ok()) {
    return false;
  }
  const sta::LibertyCell* cell = info.cell();
  if (cell->sequentials().size() != 1) {
    return false;
  }
  const sta::Sequential& seq = cell->sequentials()[0];
  if (seq.output() == nullptr || seq.data() == nullptr
      || (seq.isLatch() && seq.clock() == nullptr)) {
    return false;
  }
  const std::array<const sta::FuncExpr*, 4> exprs
      = {seq.clock(), seq.data(), seq.clear(), seq.preset()};
  for (const sta::LibertyPort* input : info.inputs()) {
    // A pulse latch or pulse flop expects a pulse, not a level or an edge.
    if (input->pulseClkTrigger() != nullptr) {
      return false;
    }
    const bool used
        = std::ranges::any_of(exprs, [input](const sta::FuncExpr* expr) {
            return expr != nullptr && expr->hasPort(input);
          });
    if (!used) {
      return false;
    }
  }
  for (const sta::FuncExpr* expr : exprs) {
    if (expr == nullptr) {
      continue;
    }
    if (!isSupportedFuncExpr(expr)) {
      return false;
    }
    // Only next_state may read the state: a clock, clear or preset reading
    // it would let the register drive its own control.
    const bool may_read_state = expr == seq.data();
    for (const sta::LibertyPort* read : expr->ports()) {
      const bool is_state = read == seq.output() || read == seq.outputInv();
      if (is_state ? !may_read_state : info.findInput(read) < 0) {
        return false;
      }
    }
  }
  for (const sta::LibertyPort* out : info.outputs()) {
    if (out != seq.output() && out != seq.outputInv()
        && (out->function() == nullptr
            || !isSupportedFuncExpr(out->function()))) {
      return false;
    }
  }
  return true;
}

}  // namespace

std::string_view libCellKindName(LibCellKind kind)
{
  switch (kind) {
    case LibCellKind::kCombinational:
      return "combinational";
    case LibCellKind::kClockGate:
      return "clock_gate";
    case LibCellKind::kRegister:
      return "register";
    case LibCellKind::kBlackBox:
      return "black_box";
  }
  return "?";
}

LibCellInfo::LibCellInfo(sta::LibertyCell* cell) : cell_(cell)
{
  assert(cell != nullptr);
  collectPins();
  kind_ = classify(cell_, has_bus_pins_, inputs_, outputs_, tri_pins_);
  is_power_sensitive_ = isPowerSensitiveCell(cell_);
  is_modeled_register_ = isModeledRegisterCell(*this);
}

void LibCellInfo::collectPins()
{
  auto identity = [](sta::LibertyPort* bit) { return bit; };
  auto makeTriPin = [](TriPortDir dir) {
    return [dir](sta::LibertyPort* bit) {
      return LibTriPin{.port = bit, .dir = dir};
    };
  };
  sta::LibertyCellPortIterator ports(cell_);
  while (ports.hasNext()) {
    sta::LibertyPort* port = ports.next();
    const ScannedPort scanned = scanPort(port);
    if (scanned.status == PortScanStatus::kSkip) {
      continue;
    }
    if (port->isBus()) {
      has_bus_pins_ = true;
    }
    if (scanned.status == PortScanStatus::kUnknownDir) {
      has_unknown_direction_pins_ = true;
      continue;
    }
    if (scanned.status == PortScanStatus::kUnsupportedBus) {
      has_unsupported_bus_pins_ = true;
      continue;
    }
    switch (scanned.decl.dir) {
      case LibCellPortDir::kInput:
        appendPortBits(port, inputs_, identity);
        break;
      case LibCellPortDir::kOutput:
        appendPortBits(port, outputs_, identity);
        break;
      case LibCellPortDir::kInout:
        has_bidirectional_pins_ = true;
        appendPortBits(port, tri_pins_, makeTriPin(TriPortDir::kInout));
        break;
      case LibCellPortDir::kTristateOutput:
        has_tristate_outputs_ = true;
        appendPortBits(
            port, tri_pins_, makeTriPin(TriPortDir::kTristateOutput));
        break;
    }
  }
  assert(inputs_.size()
         <= static_cast<size_t>(std::numeric_limits<int>::max()));
  assert(outputs_.size()
         <= static_cast<size_t>(std::numeric_limits<int>::max()));
  assert(tri_pins_.size()
         <= static_cast<size_t>(std::numeric_limits<int>::max()));
}

std::vector<LibCellPortDecl> LibCellInfo::declaredPorts() const
{
  std::vector<LibCellPortDecl> result;
  sta::LibertyCellPortIterator ports(cell_);
  while (ports.hasNext()) {
    const ScannedPort scanned = scanPort(ports.next());
    if (scanned.status == PortScanStatus::kPort) {
      result.push_back(scanned.decl);
    }
  }
  return result;
}

absl::Status LibCellInfo::checkSupported() const
{
  if (has_unsupported_bus_pins_) {
    return absl::UnimplementedError(
        absl::StrCat("Liberty cell ",
                     name(),
                     " has unsupported bus pins (negative bounds or mixed "
                     "member directions)"));
  }
  if (has_unknown_direction_pins_) {
    return absl::UnimplementedError(
        absl::StrCat("Liberty cell ",
                     name(),
                     " has pins without a direction, which are not supported "
                     "yet"));
  }
  return absl::OkStatus();
}

std::string_view LibCellInfo::name() const
{
  return cell_->name();
}

bool LibCellInfo::isSequential() const
{
  return cell_->isSequential() || hasOnlyTestCellState(cell_);
}

LibTriPin LibCellInfo::triPin(int k) const
{
  assert(k >= 0 && k < numTriPins());
  return tri_pins_[k];
}

int LibCellInfo::findInput(const sta::LibertyPort* port) const
{
  return findPortByPtr(inputs_, port);
}

int LibCellInfo::findInput(std::string_view name) const
{
  return findPortByName(inputs_, name);
}

int LibCellInfo::findOutput(const sta::LibertyPort* port) const
{
  return findPortByPtr(outputs_, port);
}

int LibCellInfo::findOutput(std::string_view name) const
{
  return findPortByName(outputs_, name);
}

int LibCellInfo::findTriPin(const sta::LibertyPort* port) const
{
  return findTriPinByPtr(tri_pins_, port);
}

int LibCellInfo::findTriPin(std::string_view name) const
{
  return findTriPinByName(tri_pins_, name);
}

size_t LibCellInfo::memoryBytes() const
{
  return (inputs_.capacity() + outputs_.capacity()) * sizeof(sta::LibertyPort*)
         + tri_pins_.capacity() * sizeof(LibTriPin);
}

uint64_t LibCellInfo::checksum() const
{
  uint64_t h = checksumBytes(kChecksumSeed, name());
  h = checksumCombine(h, static_cast<uint64_t>(kind_));
  h = checksumCombine(h, inputs_.size());
  for (const sta::LibertyPort* port : inputs_) {
    h = checksumBytes(h, port->name());
  }
  h = checksumCombine(h, outputs_.size());
  for (const sta::LibertyPort* port : outputs_) {
    h = checksumBytes(h, port->name());
  }
  h = checksumCombine(h, tri_pins_.size());
  for (const LibTriPin& pin : tri_pins_) {
    h = checksumBytes(h, pin.port->name());
    h = checksumCombine(h, static_cast<uint64_t>(pin.dir));
  }
  return h;
}

LibCellId LibCellTable::lookup(const sta::LibertyCell* cell) const
{
  const auto it = ids_.find(cell);
  return it != ids_.end() ? it->second : LibCellId();
}

const LibCellInfo& LibCellTable::infoAt(LibCellId id) const
{
  assert(id.isValid() && id.rawIndex() < cells_.size());
  return *cells_[id.rawIndex()];
}

size_t LibCellTable::cellCount() const
{
  return cells_.size();
}

LibCellId LibCellTable::internUnlocked(sta::LibertyCell* cell)
{
  const LibCellId id(static_cast<uint32_t>(cells_.size()));
  const auto [it, inserted] = ids_.try_emplace(cell, id);
  if (!inserted) {
    return it->second;
  }
  cells_.push_back(std::make_unique<LibCellInfo>(cell));
  return id;
}

LibCellId LibCellTable::intern(sta::LibertyCell* cell)
{
  // Without asserts, a null cell yields the invalid id.
  assert(cell != nullptr);
  if (cell == nullptr) {
    return LibCellId();
  }
  if (isReadOnly()) {
    const LibCellId found = lookup(cell);
    assert(found.isValid()
           && "LibCellTable::intern() cannot add a new cell in read-only "
              "mode");
    return found;
  }
  absl::MutexLockMaybe lock(lockIfConcurrent());
  return internUnlocked(cell);
}

LibCellId LibCellTable::find(const sta::LibertyCell* cell) const
{
  // Concurrent-write mode would make the result depend on thread order.
  assert(!isConcurrentWrite()
         && "LibCellTable::find() cannot be called in concurrent write mode");
  absl::MutexLockMaybe lock(lockIfConcurrent());
  return lookup(cell);
}

const LibCellInfo& LibCellTable::info(LibCellId id) const
{
  absl::MutexLockMaybe lock(lockIfConcurrent());
  return infoAt(id);
}

size_t LibCellTable::size() const
{
  absl::MutexLockMaybe lock(lockIfConcurrent());
  return cellCount();
}

size_t LibCellTable::memoryBytes() const
{
  absl::MutexLock lock(mutex_);
  size_t total
      = cells_.capacity() * sizeof(std::unique_ptr<LibCellInfo>)
        + ids_.capacity()
              * (sizeof(std::pair<const sta::LibertyCell*, LibCellId>) + 1);
  for (const auto& info : cells_) {
    total += sizeof(LibCellInfo) + info->memoryBytes();
  }
  return total;
}

}  // namespace syn::lir

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/Editor.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegPinTypes.h"  // IWYU pragma: keep (used in asserts)
#include "syn/lir/SourceLoc.h"
#include "syn/lir/Traversal.h"
#include "syn/lir/WellFormed.h"

namespace syn::lir {
namespace {

// Ops that add() refuses, as in ModuleBuilder.
[[maybe_unused]] bool hasDedicatedMethod(Op op)
{
  return op == Op::kPi || op == Op::kPo || op == Op::kConst || isStateOut(op)
         || isStateIn(op) || isReserved(op);
}

Op stateInOf(Op out)
{
  return out == Op::kRegOut ? Op::kRegIn : Op::kLoopIn;
}

// Ops that own kFans.
bool ownsFans(Op op)
{
  return op == Op::kInst || op == Op::kCell || op == Op::kRegOut;
}

// Follows pending kBulk redirects without path compression (read-only, for
// asserts).
[[maybe_unused]] ObjId followRedirects(std::span<const ObjId> redirects,
                                       ObjId id)
{
  while (id.value() < redirects.size() && redirects[id.value()].isValid()) {
    id = redirects[id.value()];
  }
  return id;
}

// True if `reader` has a fanin that (after following pending `redirects`) is
// `target`. Used in asserts to catch immediate self-loops.
[[maybe_unused]] bool directlyReads(const Module& module,
                                    std::span<const ObjId> redirects,
                                    ObjId reader,
                                    ObjId target)
{
  for (const ObjId fanin : module.fanins(reader)) {
    if (followRedirects(redirects, fanin) == target) {
      return true;
    }
  }
  return false;
}

// Same number of ports, port by port the same widths.
bool samePortWidths(const Module& a,
                    std::span<const ObjId> a_ports,
                    const Module& b,
                    std::span<const ObjId> b_ports)
{
  if (a_ports.size() != b_ports.size()) {
    return false;
  }
  const int n = static_cast<int>(a_ports.size());
  for (int k = 0; k < n; ++k) {
    if (a.width(a_ports[k]) != b.width(b_ports[k])) {
      return false;
    }
  }
  return true;
}

// Same input and output port names, port by port.
bool samePortNames(const Module& a, const Module& b)
{
  const int num_inputs = static_cast<int>(a.inputs().size());
  for (int k = 0; k < num_inputs; ++k) {
    if (a.inputName(k) != b.inputName(k)) {
      return false;
    }
  }
  const int num_outputs = static_cast<int>(a.outputs().size());
  for (int k = 0; k < num_outputs; ++k) {
    if (a.outputName(k) != b.outputName(k)) {
      return false;
    }
  }
  return true;
}

// True if every fanin of `m` points to a smaller id.
bool faninsPointBackward(const Module& m)
{
  for (const ObjId id : m.objects()) {
    for (const ObjId fanin : m.fanins(id)) {
      if (fanin.value() >= id.value()) {
        return false;
      }
    }
  }
  return true;
}

// Refusal for an invalid RegClassId, e.g. from RegClassPool::intern().
absl::Status invalidRegClassError(const char* what)
{
  return absl::FailedPreconditionError(
      absl::StrCat("Editor::",
                   what,
                   ": invalid register class (its initial state may "
                   "need a new constant, and the constant pool is read-only)"));
}

}  // namespace

Editor::Editor(Module& module, EditMode mode) : module_(module), mode_(mode)
{
}

Editor::~Editor()
{
  applyPendingRedirects();
}

// Refusals --------------------------------------------------------------------

void Editor::fail(absl::Status status)
{
  if (error_.ok()) {
    error_ = std::move(status);
  }
}

absl::Status Editor::fullError(const char* what) const
{
  return absl::ResourceExhaustedError(
      absl::StrCat("Editor: ",
                   what,
                   " is full (",
                   module_.size(),
                   " objects, ",
                   module_.faninArenaSize(),
                   " fanin slots; ",
                   kObjIdBits,
                   "-bit object ids, see Module::kMaxObjects)"));
}

bool Editor::checkRoom(size_t objects, size_t fanin_slots)
{
  // +1: appendObject() keeps room for an escape header.
  if (module_.objectsFit(objects) && fanin_slots < Module::kMaxFaninSlots
      && module_.faninArenaFits(fanin_slots + 1)) {
    return true;
  }
  fail(fullError("module"));
  return false;
}

absl::Status Editor::reserve(int64_t objects, int64_t fanin_slots)
{
  assert(objects >= 0 && fanin_slots >= 0);
  if (!ok()) {
    return error_;
  }
  const auto extra_objects = static_cast<size_t>(objects);
  const auto extra_slots = static_cast<size_t>(fanin_slots);
  if (!module_.objectsFit(extra_objects)
      || extra_slots >= Module::kMaxFaninSlots
      || !module_.faninArenaFits(extra_slots + 1)) {
    return absl::ResourceExhaustedError(
        absl::StrCat("Editor::reserve(): ",
                     objects,
                     " more objects and ",
                     fanin_slots,
                     " more fanin slots do not fit; ",
                     fullError("module").message()));
  }
  // At least 1.5x growth, so that many small reservations (one per edit)
  // stay amortized O(1) per object.
  const auto grow = [](auto& v, size_t extra) {
    const size_t needed = v.size() + extra;
    if (needed > v.capacity()) {
      v.reserve(std::max(needed, v.capacity() + v.capacity() / 2));
    }
  };
  grow(module_.objs_, extra_objects);
  grow(module_.fanins_, extra_slots);
  return absl::OkStatus();
}

bool Editor::checkAttrs(bool allowed, ObjId id, const char* what)
{
  if (!allowed) [[unlikely]] {
    fail(absl::FailedPreconditionError(absl::StrCat(
        "Editor::",
        what,
        ": object ",
        id.value(),
        " (",
        opName(module_.op(id)),
        ") has attributes that forbid it (ObjAttributes, ObjAttributes.h)")));
  }
  return allowed;
}

bool Editor::checkCanRestructure(ObjId id, const char* what)
{
  if (module_.canRestructure(id)) {
    return true;
  }
  const ObjId offending
      = !module_.objAttributes(id).canRestructure() ? id : module_.stateOut(id);
  return checkAttrs(false, offending, what);
}

bool Editor::checkCanRemoveReader(ObjId driver, const char* what)
{
  if (!module_.hasObjAttributes() || !module_.isValid(driver)) {
    return true;
  }
  const ObjId resolved = resolve(driver);
  return checkAttrs(
      module_.objAttributes(resolved).canMoveReadersOff(), resolved, what);
}

bool Editor::checkCanAddReader(ObjId driver, const char* what)
{
  if (!module_.hasObjAttributes() || !module_.isValid(driver)) {
    return true;
  }
  const ObjId resolved = resolve(driver);
  return checkAttrs(
      module_.objAttributes(resolved).canAddReader(), resolved, what);
}

bool Editor::checkCanAddReaders(std::span<const ObjId> fanins, const char* what)
{
  if (!module_.hasObjAttributes()) {
    return true;
  }
  for (const ObjId fanin : fanins) {
    if (!checkCanAddReader(fanin, what)) {
      return false;
    }
  }
  return true;
}

ObjId Editor::frozenFaninOf(ObjId id)
{
  if (!module_.hasObjAttributes() || module_.op(id) == Op::kFan) {
    return ObjId();
  }
  for (const ObjId raw_fanin : module_.fanins(id)) {
    if (!module_.isValid(raw_fanin)) {
      continue;
    }
    const ObjId fanin = resolve(raw_fanin);
    if (!module_.objAttributes(fanin).canAddReader()) {
      return fanin;
    }
  }
  return ObjId();
}

bool Editor::hasNonFanFanouts(ObjId id, ObjId dying_reader)
{
  ensureFanouts();
  for (ObjIndex s = fanouts_.head[id.value()]; s != kNone;
       s = fanouts_.next[s]) {
    const ObjId owner(fanouts_.owner[s]);
    if (module_.op(owner) != Op::kFan && owner != dying_reader) {
      return true;
    }
  }
  return false;
}

// Adding ----------------------------------------------------------------------

ObjId Editor::finishAdd(ObjId id)
{
  // Module::appendObject() returns an invalid id, without appending, when
  // the module is full.
  if (!id.isValid()) {
    fail(fullError("module"));
    return ObjId();
  }
  if (fanouts_built_) {
    growFanoutLists();
    linkFaninsOf(id);
  }
  touch();
  return id;
}

ObjId Editor::add(Op op,
                  int width,
                  std::span<const ObjId> fanins,
                  uint32_t data)
{
  if (!ok()) {
    return ObjId();
  }
  assert(static_cast<int>(op) < kNumOps && !hasDedicatedMethod(op));
  assert(
      op != Op::kFan
      && "Editor::add(): a kFan is created only by getOrAddFan() (Editor.h)");
  for ([[maybe_unused]] const ObjId fanin : fanins) {
    assert(module_.isValid(fanin)
           && !module_.isDead(followRedirects(redirects_, fanin)));
  }
  if (!checkCanAddReaders(fanins, "add()")) {
    return ObjId();
  }
  return finishAdd(module_.appendObject(op, width, fanins, data, ObjFlags{}));
}

ObjId Editor::addConst(int width, uint32_t bits, uint32_t x_mask)
{
  if (!ok()) {
    return ObjId();
  }
  assert(width >= 0 && width <= kMaxInlineConstWidth);
  return finishAdd(module_.appendInlineConst(width, bits, x_mask));
}

ObjId Editor::addConst(ConstView value, ConstPool& pool)
{
  if (!ok()) {
    return ObjId();
  }
  if (value.width() <= kMaxInlineConstWidth) {
    const bool empty = value.numWords() == 0;
    return addConst(value.width(),
                    empty ? 0 : static_cast<uint32_t>(value.bits()[0]),
                    empty ? 0 : static_cast<uint32_t>(value.xMask()[0]));
  }
  // Checked first, so that a refusal adds nothing to the pool either.
  if (!checkRoom(1, 0)) {
    return ObjId();
  }
  const ConstId id = pool.intern(value.width(), value.bits(), value.xMask());
  if (!id.isValid()) {
    fail(absl::FailedPreconditionError(
        "Editor::addConst(): constant pool is read-only: cannot add a new "
        "constant"));
    return ObjId();
  }
  return finishAdd(module_.appendObject(
      Op::kConst, value.width(), {}, id.rawIndex(), ObjFlags{}));
}

ObjId Editor::addRegisterOut(int width, RegClassId reg_class)
{
  if (!ok()) {
    return ObjId();
  }
  if (!reg_class.isValid()) {
    fail(invalidRegClassError("addRegisterOut()"));
    return ObjId();
  }
  return finishAdd(module_.appendObject(
      Op::kRegOut, width, {}, reg_class.rawIndex(), ObjFlags{}));
}

ObjId Editor::addRegisterIn(ObjId reg_out, std::span<const ObjId> pins)
{
  if (!ok()) {
    return ObjId();
  }
  assert(module_.isValid(reg_out) && !module_.isDead(reg_out)
         && module_.op(reg_out) == Op::kRegOut);
  assert(!module_.stateIn(reg_out).isValid() && "already has an input");
  for ([[maybe_unused]] const ObjId pin : pins) {
    assert(module_.isValid(pin)
           && !module_.isDead(followRedirects(redirects_, pin)));
  }
  if (!checkCanAddReaders(pins, "addRegisterIn()")) {
    return ObjId();
  }
  const ObjId id = finishAdd(module_.appendObject(
      Op::kRegIn, module_.width(reg_out), pins, reg_out.value(), ObjFlags{}));
  if (id.isValid()) {
    module_.linkStateIn(reg_out, id);
  }
  return id;
}

ObjId Editor::addLoopOut(int width)
{
  if (!ok()) {
    return ObjId();
  }
  return finishAdd(
      module_.appendObject(Op::kLoopOut, width, {}, 0, ObjFlags{}));
}

ObjId Editor::addLoopIn(ObjId loop_out, ObjId driver)
{
  if (!ok()) {
    return ObjId();
  }
  assert(module_.isValid(loop_out) && !module_.isDead(loop_out)
         && module_.op(loop_out) == Op::kLoopOut);
  assert(!module_.stateIn(loop_out).isValid() && "already has an input");
  assert(module_.isValid(driver)
         && !module_.isDead(followRedirects(redirects_, driver))
         && module_.width(driver) == module_.width(loop_out));
  if (!checkCanAddReader(driver, "addLoopIn()")) {
    return ObjId();
  }
  const ObjId id = finishAdd(module_.appendObject(Op::kLoopIn,
                                                  module_.width(loop_out),
                                                  std::span(&driver, 1),
                                                  loop_out.value(),
                                                  ObjFlags{}));
  if (id.isValid()) {
    module_.linkStateIn(loop_out, id);
  }
  return id;
}

// Rewiring --------------------------------------------------------------------

void Editor::clearOrderedIfForward(ObjId user, ObjId driver)
{
  if (driver.value() >= user.value()) {
    module_.ordered_ = false;
  }
}

bool Editor::checkRewire(ObjId id, std::span<const ObjId> fanins)
{
  if (!checkCanRestructure(id, "setFanin(s)()")) {
    return false;
  }
  // Compute net use-count deltas (`new_count - old_count`) for protected
  // drivers in O(|old| + |fanins|) time, preserving deterministic refusal
  // order. Unprotected drivers do not enter `delta`, so the common case
  // allocates nothing.
  absl::flat_hash_map<ObjIndex, int64_t> delta;
  std::vector<ObjId> protected_drivers;
  auto record_delta = [&](ObjId raw_driver, int64_t step) {
    if (!module_.isValid(raw_driver)) {
      return;
    }
    const ObjId driver = resolve(raw_driver);
    const ObjAttributes attrs = module_.objAttributes(driver);
    if (attrs.canMoveReadersOff() && attrs.canAddReader()) {
      return;
    }
    auto [it, inserted] = delta.try_emplace(driver.value(), 0);
    if (inserted) {
      protected_drivers.push_back(driver);
    }
    it->second += step;
  };
  for (const ObjId raw_driver : module_.fanins(id)) {
    record_delta(raw_driver, -1);
  }
  for (const ObjId raw_driver : fanins) {
    record_delta(raw_driver, +1);
  }
  for (const ObjId driver : protected_drivers) {
    const int64_t net_change = delta.at(driver.value());
    if (net_change < 0
        && !checkCanRemoveReader(
            driver, "setFanin(s)() (moves a reader away from it)")) {
      return false;
    }
    if (net_change > 0
        && !checkCanAddReader(
            driver, "setFanin(s)() (adds a reader to a frozen net)")) {
      return false;
    }
  }
  return true;
}

void Editor::setFanin(ObjId id, int index, ObjId driver)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  assert(module_.isValid(driver));
  assert((!isStateOut(module_.op(id))
          && (index != 0 || module_.op(id) != Op::kFan))
         && "setFanin() of a pair link or a kFan's owner (any fanin of a "
            "state output, fanin 0 of a kFan; Editor.h)");
  assert(index >= 0 && index < module_.faninCount(id));
  const ObjIndex slot = firstSlot(id) + static_cast<ObjIndex>(index);
  const ObjId old = module_.fanins_[slot];
  if (module_.hasObjAttributes()) {
    if (!checkCanRestructure(id, "setFanin(s)()")) {
      return;
    }
    const ObjId old_resolved = module_.isValid(old) ? resolve(old) : old;
    const ObjId new_resolved = resolve(driver);
    if (old_resolved != new_resolved
        && (!checkCanRemoveReader(old_resolved,
                                  "setFanin(s)() (moves a reader away from it)")
            || !checkCanAddReader(
                new_resolved,
                "setFanin(s)() (adds a reader to a frozen net)"))) {
      return;
    }
  }
  if (fanouts_built_) {
    unlinkFanout(slot);
  }
  module_.fanins_[slot] = driver;
  if (fanouts_built_) {
    linkFanout(slot, id);
  }
  clearOrderedIfForward(id, driver);
  touch();
}

void Editor::setFanins(ObjId id, std::span<const ObjId> fanins)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  assert(module_.op(id) != Op::kConst);
  assert(!isStateOut(module_.op(id)) && module_.op(id) != Op::kFan
         && "setFanins() of a pair link or a kFan's owner (a state output "
            "or a kFan; Editor.h)");
  for ([[maybe_unused]] const ObjId fanin : fanins) {
    assert(module_.isValid(fanin));
  }
  const std::vector<ObjId> copy(fanins.begin(), fanins.end());
  if (module_.hasObjAttributes() && !checkRewire(id, copy)) {
    return;
  }
  const int old_count = module_.faninCount(id);
  std::vector<ObjId>& arena = module_.fanins_;
  ObjRecord& r = record(id);
  const bool fits_in_place = std::ssize(copy) <= old_count
                             && copy.size() < kFaninCountEscape
                             && r.fanin_count != kFaninCountEscape;
  // Growing appends to the arena: refused, before any change, if it is full.
  if (!fits_in_place
      && (copy.size() > static_cast<size_t>(std::numeric_limits<int>::max())
          || !module_.faninArenaFits(copy.size() + 1))) {
    fail(fullError("fanin arena"));
    return;
  }
  if (fanouts_built_) {
    unlinkFaninsOf(id);
  }
  if (fits_in_place) {
    const ObjIndex first = old_count == 0 ? 0 : firstSlot(id);
    const int new_count = static_cast<int>(copy.size());
    for (int k = 0; k < new_count; ++k) {
      arena[first + k] = copy[k];
    }
    if (fanouts_built_) {
      for (int k = new_count; k < old_count; ++k) {
        fanouts_.owner[first + k] = kNone;  // now a hole
      }
    }
    r.fanin_count = static_cast<uint16_t>(copy.size());
  } else {
    if (fanouts_built_ && old_count > 0) {
      const ObjIndex first = firstSlot(id);
      for (int k = 0; k < old_count; ++k) {
        fanouts_.owner[first + k] = kNone;
      }
    }
    Module::appendFaninHeader(r, arena, copy.size());
    arena.insert(arena.end(), copy.begin(), copy.end());
  }
  if (fanouts_built_) {
    growFanoutLists();
    linkFaninsOf(id);
  }
  for (const ObjId driver : copy) {
    clearOrderedIfForward(id, driver);
  }
  touch();
}

void Editor::setData(ObjId id, uint32_t data)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  const Op op = module_.op(id);
  assert(op != Op::kConst && op != Op::kPi && op != Op::kPo
         && op != Op::kLoopOut && !isStateIn(op));
  assert(op != Op::kFan && op != Op::kInst
         && "setData() of a kFan's output number or an instance's module "
            "(use setInstModule(); Editor.h)");
  const ObjAttributes attrs = module_.objAttributes(id);
  const bool master = op == Op::kCell || op == Op::kRegOut;
  if (!checkAttrs(master ? attrs.canResize() : attrs.canRestructure(),
                  id,
                  "setData()")) {
    return;
  }
  if (op == Op::kRegOut && !RegClassId(data).isValid()) {
    fail(invalidRegClassError("setData()"));
    return;
  }
  record(id).data = data;
  touch();
}

absl::Status Editor::setInstModule(const Design& design,
                                   ObjId inst,
                                   ModId child)
{
  if (!ok()) {
    return error_;
  }
  if (!module_.isValid(inst) || module_.isDead(inst)
      || module_.op(inst) != Op::kInst) {
    return absl::InvalidArgumentError(absl::StrCat(
        "setInstModule(): object ", inst.value(), " is not a live instance"));
  }
  if (!module_.objAttributes(inst).canRestructure()) {
    return absl::FailedPreconditionError(
        absl::StrCat("setInstModule(): instance ",
                     inst.value(),
                     " has attributes that forbid it"));
  }
  const auto num_modules = static_cast<uint32_t>(design.numModules());
  if (!child.isValid() || child.value() >= num_modules) {
    return absl::NotFoundError(
        absl::StrCat("setInstModule(): no module with id ", child.value()));
  }
  const Module& to = design.module(child);
  if (to.isRemoved()) {
    return absl::FailedPreconditionError(
        absl::StrCat("setInstModule(): module ", child.value(), " is removed"));
  }
  const ModId current = module_.instModule(inst);
  if (current.value() >= num_modules) {
    return absl::FailedPreconditionError(
        "setInstModule(): the instance names no module");
  }
  const Module& from = design.module(current);
  if (!samePortWidths(to, to.inputs(), from, from.inputs())
      || !samePortWidths(to, to.outputs(), from, from.outputs())) {
    return absl::InvalidArgumentError(
        absl::StrCat("setInstModule(): module ",
                     child.value(),
                     " does not have the interface of module ",
                     current.value()));
  }
  if (module_.objAttributes(inst).boundaryOpt() != BoundaryOpt::kFull
      && !samePortNames(to, from)) {
    return absl::FailedPreconditionError(
        absl::StrCat("setInstModule(): instance ",
                     inst.value(),
                     " has a boundary restriction, and module ",
                     child.value(),
                     " does not have the port names of module ",
                     current.value()));
  }
  record(inst).data = child.value();
  touch();
  return absl::OkStatus();
}

void Editor::setName(ObjId id, NameId name)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  assert(name.isValid()
         || (module_.op(id) != Op::kPi && module_.op(id) != Op::kPo));
  const NameId old = module_.objName(id);
  if (module_.hasObjAttributes()) {
    const ObjAttributes attrs = module_.objAttributes(id);
    const bool allowed
        = !old.isValid() || old == name
          || (attrs.canRenameInst()
              && (attrs.canRenameNet() || !module_.nameIsNetName(id)));
    if (!checkAttrs(allowed, id, "setName()")) {
      return;
    }
  }
  module_.assignName(id, name);
  touch();
}

void Editor::setObjAttributes(ObjId id, ObjAttributes attrs)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  module_.assignObjAttributes(id, attrs);
  touch();
}

void Editor::setModuleSourceLoc(SourceLoc loc)
{
  if (!ok()) {
    return;
  }
  module_.source_loc_ = loc;
  touch();
}

void Editor::setObjSourceLoc(ObjId id, SourceLoc loc)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  module_.assignObjSourceLoc(id, loc);
  touch();
}

// Fanouts ---------------------------------------------------------------------

ObjId Editor::getOrAddFan(ObjId owner, int output, int width)
{
  if (!ok()) {
    return ObjId();
  }
  assert(output >= 0 && width >= 0);
  assert(module_.isValid(owner) && !module_.isDead(owner));
  ObjId found;
  forEachFanout(owner, [&](const Fanout& f) {
    if (!found.isValid() && module_.op(f.object) == Op::kFan
        && module_.fanOutput(f.object) == output) {
      found = f.object;
    }
  });
  if (found.isValid()) {
    assert(module_.width(found) == width
           && "Editor::getOrAddFan(): the output's kFan has another width");
    return found;
  }
  return newFan(owner, output, width);
}

ObjId Editor::newFan(ObjId owner, int output, int width)
{
  assert(output >= 0);
  [[maybe_unused]] const Op op = module_.op(owner);
  assert(ownsFans(op)
         && "Editor::getOrAddFan(): the object cannot own kFans (Editor.h)");
  assert((op != Op::kRegOut || module_.regClass(owner).isMapped()
          || output == static_cast<int>(RegOutput::kQN)
          || output == static_cast<int>(RegOutput::kScanOut))
         && "Editor::getOrAddFan(): an output of a generic register is not QN or "
            "scan-out");
  const ObjId owner_copy = owner;
  return finishAdd(module_.appendObject(Op::kFan,
                                        width,
                                        std::span(&owner_copy, 1),
                                        static_cast<ObjIndex>(output),
                                        ObjFlags{}));
}

bool Editor::hasPinFans(ObjId id) const
{
  const Op op = module_.op(id);
  return op == Op::kCell
         || (op == Op::kRegOut && module_.regClass(id).isMapped());
}

bool Editor::isPinFan(ObjId fan) const
{
  const ObjId owner = module_.fanOwner(fan);
  return module_.isValid(owner) && !module_.isDead(owner) && hasPinFans(owner);
}

std::vector<ObjId> Editor::fansOf(ObjId owner)
{
  std::vector<ObjId> fans;
  forEachFanout(owner, [&](const Fanout& f) {
    if (module_.op(f.object) == Op::kFan) {
      fans.push_back(f.object);
    }
  });
  return fans;
}

bool Editor::hasFanouts(ObjId id)
{
  assert(module_.isValid(id));
  ensureFanouts();
  return fanouts_.head[id.value()] != kNone;
}

int64_t Editor::numFanouts(ObjId id)
{
  assert(module_.isValid(id));
  ensureFanouts();
  int64_t count = 0;
  for (ObjIndex s = fanouts_.head[id.value()]; s != kNone;
       s = fanouts_.next[s]) {
    ++count;
  }
  return count;
}

std::vector<Editor::Fanout> Editor::fanouts(ObjId id)
{
  assert(module_.isValid(id));
  ensureFanouts();
  std::vector<Fanout> result;
  for (ObjIndex s = fanouts_.head[id.value()]; s != kNone;
       s = fanouts_.next[s]) {
    const ObjId object(fanouts_.owner[s]);
    result.push_back(Fanout{
        .object = object,
        .index = static_cast<int>(s - firstSlot(object)),
    });
  }
  return result;
}

int64_t Editor::transferFanouts(ObjId from, ObjId to)
{
  if (!ok()) {
    return 0;
  }
  assert(module_.isValid(from) && module_.isValid(to) && from != to);
  assert(!module_.isDead(from) && !module_.isDead(to));
  const Op op = module_.op(from);
  assert(op != Op::kInst
         && "Editor::transferFanouts() of an instance, which has no output "
            "0; transfer each kFan");
  assert(module_.width(from) == module_.width(to));
  assert(!directlyReads(module_, redirects_, to, from)
         && "Editor::transferFanouts(): `to` reads `from`");
  if (!checkCanRemoveReader(from, "transferFanouts() / replace()")) {
    return 0;
  }
  if (module_.hasObjAttributes() && !module_.objAttributes(to).canAddReader()
      && hasNonFanFanouts(from)) {
    checkCanAddReader(to, "transferFanouts() / replace()");
    return 0;
  }
  ensureFanouts();
  auto read_by_fan = [&] {
    for (ObjIndex s = fanouts_.head[from.value()]; s != kNone;
         s = fanouts_.next[s]) {
      if (module_.op(ObjId(fanouts_.owner[s])) == Op::kFan) {
        return true;
      }
    }
    return false;
  };
  if ((op == Op::kCell || op == Op::kRegOut) && read_by_fan()) {
    // An owner's kFans stay: only the readers of output 0 move. Moved slots
    // go to the front of `to`'s list, so this walk never revisits them.
    int64_t count = 0;
    for (ObjIndex s = fanouts_.head[from.value()]; s != kNone;) {
      const ObjIndex next = fanouts_.next[s];
      const ObjId owner(fanouts_.owner[s]);
      if (module_.op(owner) != Op::kFan) {
        unlinkFanout(s);
        module_.fanins_[s] = to;
        linkFanout(s, owner);
        clearOrderedIfForward(owner, to);
        ++count;
      }
      s = next;
    }
    if (count > 0) {
      touch();
    }
    return count;
  }
  int64_t count = 0;
  ObjIndex last = kNone;
  for (ObjIndex s = fanouts_.head[from.value()]; s != kNone;
       s = fanouts_.next[s]) {
    module_.fanins_[s] = to;
    clearOrderedIfForward(ObjId(fanouts_.owner[s]), to);
    last = s;
    ++count;
  }
  if (count == 0) {
    return 0;
  }
  // Splice the whole list onto the front of `to`'s list.
  const ObjIndex to_head = fanouts_.head[to.value()];
  fanouts_.next[last] = to_head;
  if (to_head != kNone) {
    fanouts_.prev[to_head] = last;
  }
  fanouts_.head[to.value()] = fanouts_.head[from.value()];
  fanouts_.head[from.value()] = kNone;
  touch();
  return count;
}

void Editor::replace(ObjId from, ObjId to)
{
  if (!ok()) {
    return;
  }
  if (mode_ == EditMode::kBulk) {
    redirect(from, to);
    return;
  }
  assert(module_.isValid(from) && module_.isValid(to));
  assert(!module_.isDead(from) && !module_.isDead(to) && to != from);
  assert(module_.width(from) == module_.width(to));
  assert(!directlyReads(module_, redirects_, to, from)
         && "Editor::replace(): `to` reads `from`");
  const Op op = module_.op(from);
  assert(op != Op::kPo && !isStateIn(op));
  assert((op != Op::kFan || !isPinFan(from))
         && "replace() of a Liberty pin (it dies with its cell; Editor.h)");
  // Check every refusal before the first change, so a refused replace()
  // changes nothing.
  const ObjId state_in = pairedStateIn(from);
  const bool allowed
      = op == Op::kPi
            ? checkCanRemoveReader(from, "transferFanouts() / replace()")
            : checkRemovable(from,
                             ownsFans(op) ? fansOf(from) : std::vector<ObjId>(),
                             state_in,
                             "replace()");
  if (!allowed) {
    return;
  }
  const bool has_readers = op != Op::kInst && hasNonFanFanouts(from, state_in);
  if (has_readers && !checkCanAddReader(to, "replace()")) {
    return;
  }
  if (ownsFans(op) && !moveFanReaders(from, to)) {
    return;
  }
  inheritMetadata(from, to);
  if (has_readers) {
    transferFanouts(from, to);
  }
  if (op != Op::kPi) {
    remove(from);  // with its kFans, now unread
  }
}

bool Editor::moveFanReaders(ObjId from, ObjId to)
{
  ensureFanouts();
  // `from`'s own state input dies with `from` in remove(), so a kFan read
  // only by it needs no kFan on `to`.
  const ObjId state_in = pairedStateIn(from);
  std::vector<ObjId> read;
  forEachFanout(from, [&](const Fanout& f) {
    if (module_.op(f.object) != Op::kFan) {
      return;
    }
    for (ObjIndex s = fanouts_.head[f.object.value()]; s != kNone;
         s = fanouts_.next[s]) {
      if (!state_in.isValid() || fanouts_.owner[s] != state_in.value()) {
        read.push_back(f.object);
        return;
      }
    }
  });
  if (read.empty()) {
    return true;
  }
  assert(ownsFans(module_.op(to))
         && "Editor::replace(): a kFan of `from` is read, and `to` cannot "
            "own kFans (Editor.h)");
  // `to`'s kFans by output, from one walk of its fanouts.
  std::vector<ObjId> to_fans;
  forEachFanout(to, [&](const Fanout& f) {
    if (module_.op(f.object) == Op::kFan) {
      const int output = module_.fanOutput(f.object);
      if (output >= std::ssize(to_fans)) {
        to_fans.resize(output + 1);
      }
      to_fans[output] = f.object;
    }
  });
  int missing = 0;
  for (const ObjId fan : read) {
    assert(!directlyReads(module_, redirects_, to, fan)
           && "Editor::replace(): `to` reads a kFan of `from`");
    const int output = module_.fanOutput(fan);
    if (output >= std::ssize(to_fans) || !to_fans[output].isValid()) {
      ++missing;
    } else if (!checkCanAddReader(to_fans[output], "replace()")) {
      return false;
    }
  }
  // Each new kFan has one fanin, its owner.
  if (missing > 0
      && !checkRoom(static_cast<size_t>(missing),
                    static_cast<size_t>(missing))) {
    return false;
  }
  for (const ObjId fan : read) {
    const int output = module_.fanOutput(fan);
    ObjId target = output < std::ssize(to_fans) ? to_fans[output] : ObjId();
    if (!target.isValid()) {
      target = newFan(to, output, module_.width(fan));
    }
    assert(module_.width(target) == module_.width(fan)
           && "Editor::replace(): `to`'s kFan of the output has another "
              "width");
    inheritMetadata(fan, target);
    transferFanouts(fan, target);
  }
  return true;
}

void Editor::inheritMetadata(ObjId from, ObjId to)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(from) && module_.isValid(to));
  if (from == to || !module_.takesNetName(to)) {
    return;
  }
  // A port name stays on its port, and an instance name is not a net name.
  const Op from_op = module_.op(from);
  const NameId name = module_.objName(from);
  if (name.isValid() && from_op != Op::kPi && from_op != Op::kPo
      && module_.nameIsNetName(from) && !module_.objName(to).isValid()) {
    module_.assignName(to, name);
  }
  if (record(from).flags.has_loc && !record(to).flags.has_loc) {
    module_.assignObjSourceLoc(to, module_.objSourceLoc(from));
  }
}

// Redirects -------------------------------------------------------------------

void Editor::redirect(ObjId from, ObjId to)
{
  assert(module_.isValid(from) && module_.isValid(to));
  assert(!module_.isDead(from) && "replace() of a dead object");
  assert(
      (from.value() >= redirects_.size() || !redirects_[from.value()].isValid())
      && "replace() of an object already redirected in EditMode::kBulk");
  const Op op = module_.op(from);
  assert(op != Op::kPo && !isStateIn(op)
         && "EditMode::kBulk cannot replace output ports or state inputs");
  assert(!isStateOut(op) && op != Op::kCell && op != Op::kInst
         && "replace() in EditMode::kBulk of a state output or an owner of "
            "kFans (kBulk is for plain values; use kIncremental)");
  assert((op != Op::kFan || !isPinFan(from))
         && "replace() in EditMode::kBulk of a Liberty pin");
  const bool from_ok = op == Op::kPi
                           ? checkCanRemoveReader(from, "replace()")
                           : checkRemovable(from, {}, ObjId(), "replace()");
  if (!from_ok) {
    return;
  }
  to = resolve(to);
  assert(to != from && !module_.isDead(to));
  assert(module_.width(from) == module_.width(to));
  assert(!directlyReads(module_, redirects_, to, from)
         && "Editor::replace(): `to` reads `from`");
  // kBulk does not track fanouts, so redirecting onto a frozenLocked() target
  // is conservatively refused even when `from` is unread.
  if (!checkCanAddReader(to, "replace()")) {
    return;
  }
  // A later redirect of `to` passes this metadata on to its final target.
  inheritMetadata(from, to);
  if (redirects_.size() < module_.size()) {
    redirects_.resize(module_.size());
  }
  redirects_[from.value()] = to;
  // Readers of `from` have larger ids than `from` in an ordered module, but
  // not necessarily larger than `to`.
  if (to.value() > from.value()) {
    module_.ordered_ = false;
  }
  if (op != Op::kPi) {
    markDead(from);
  }
  touch();
}

ObjId Editor::resolveChain(ObjId id)
{
  ObjId root = id;
  while (root.value() < redirects_.size()
         && redirects_[root.value()].isValid()) {
    root = redirects_[root.value()];
  }
  while (id != root) {
    const ObjId next = redirects_[id.value()];
    redirects_[id.value()] = root;
    id = next;
  }
  return root;
}

void Editor::applyRedirects()
{
  if (!ok()) {
    return;
  }
  applyPendingRedirects();
}

void Editor::dissolveLoopPair(ObjId loop_out)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(loop_out) && !module_.isDead(loop_out)
         && module_.op(loop_out) == Op::kLoopOut);
  const ObjId loop_in = pairedStateIn(loop_out);
  assert(loop_in.isValid() && "dissolveLoopPair() of an unpaired LoopOut");
  // Also rejects a frozenLocked() driver on `loop_in` via frozenFaninOf().
  if (!checkRemovable(loop_out, {}, loop_in, "dissolveLoopPair()")) {
    return;
  }
  const ObjId driver = resolve(module_.fanin(loop_in, 0));
  assert(module_.isValid(driver) && driver != loop_out
         && !module_.isDead(driver));
  assert(!directlyReads(module_, redirects_, driver, loop_out)
         && "Editor::dissolveLoopPair(): `driver` reads `loop_out`");
  inheritMetadata(loop_out, driver);
  if (mode_ == EditMode::kIncremental) {
    transferFanouts(loop_out, driver);
    remove(loop_out);  // with its LoopIn
    return;
  }
  if (redirects_.size() < module_.size()) {
    redirects_.resize(module_.size());
  }
  redirects_[loop_out.value()] = driver;
  if (driver.value() > loop_out.value()) {
    module_.ordered_ = false;
  }
  markDead(loop_in);
  markDead(loop_out);
  touch();
}

void Editor::applyPendingRedirects()
{
  if (redirects_.empty()) {
    return;
  }
  for (const ObjId id : module_.objects()) {
    if (module_.isDead(id)) {
      continue;
    }
    const int count = module_.faninCount(id);
    if (count == 0) {
      continue;
    }
    const ObjIndex first = firstSlot(id);
    for (int k = 0; k < count; ++k) {
      ObjId& fanin = module_.fanins_[first + k];
      fanin = resolve(fanin);
    }
  }
  redirects_.clear();
  touch();
}

// Deletion --------------------------------------------------------------------

ObjId Editor::pairedStateIn(ObjId id) const
{
  const Op op = module_.op(id);
  if (!isStateOut(op)) {
    return ObjId();
  }
  const ObjId in = module_.stateIn(id);
  if (module_.isValid(in) && module_.op(in) == stateInOf(op)
      && module_.stateOut(in) == id) {
    return in;
  }
  return ObjId();
}

bool Editor::checkRemovable(ObjId id,
                            std::span<const ObjId> fans,
                            ObjId state_in,
                            const char* what)
{
  if (!checkAttrs(module_.objAttributes(id).canRemove(), id, what)) {
    return false;
  }
  for (const ObjId fan : fans) {
    if (!checkAttrs(module_.objAttributes(fan).canRemove(), fan, what)) {
      return false;
    }
  }
  if (state_in.isValid()
      && !checkAttrs(
          module_.objAttributes(state_in).canRemove(), state_in, what)) {
    return false;
  }
  for (const ObjId obj : {id, state_in}) {
    if (!obj.isValid()) {
      continue;
    }
    if (const ObjId frozen = frozenFaninOf(obj); frozen.isValid()) {
      return checkCanAddReader(frozen, what);
    }
  }
  return true;
}

void Editor::remove(ObjId id)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  const Op op = module_.op(id);
  assert(op != Op::kPi && op != Op::kPo && !isStateIn(op));
  ensureFanouts();
  assert((op != Op::kFan || !isPinFan(id))
         && "remove() of a Liberty pin (it dies with its cell; Editor.h)");
  const ObjId state_in = pairedStateIn(id);
  // An owner's kFans die with it; the only reader allowed is the
  // state input dying with it.
  const std::vector<ObjId> fans
      = ownsFans(op) ? fansOf(id) : std::vector<ObjId>();
  for ([[maybe_unused]] const ObjId fan : fans) {
    for (ObjIndex s = fanouts_.head[fan.value()]; s != kNone;
         s = fanouts_.next[s]) {
      assert(state_in.isValid() && fanouts_.owner[s] == state_in.value()
             && "Editor::remove(): a kFan of the object is still read");
    }
  }
  // Every refusal before the first change.
  if (!checkRemovable(id, fans, state_in, "remove()")) {
    return;
  }
  if (state_in.isValid()) {
    unlinkFaninsOf(state_in);
    markDead(state_in);
  }
  for (const ObjId fan : fans) {
    unlinkFaninsOf(fan);
    markDead(fan);
  }
  assert(fanouts_.head[id.value()] == kNone
         && "remove() of an object that still has fanouts");
  unlinkFaninsOf(id);
  markDead(id);
  touch();
}

int64_t Editor::sweep()
{
  if (!ok()) {
    return 0;
  }
  applyPendingRedirects();
  const ObjIndex size = module_.size();
  std::vector<uint8_t> needed(size, 0);
  std::vector<ObjId> stack;
  auto need = [&](ObjId id) {
    if (module_.isValid(id) && !module_.isDead(id) && !needed[id.value()]) {
      needed[id.value()] = 1;
      stack.push_back(id);
    }
  };
  for (const ObjId id : module_.objects()) {
    const ObjRecord& r = module_.record(id);
    if (r.flags.dead) {
      continue;
    }
    // Objects with attributes and non-kFan readers of frozen_locked drivers
    // are kept, like outputs.
    if (r.op == Op::kPo || r.op == Op::kInst || r.op == Op::kPi
        || r.flags.has_attr || frozenFaninOf(id).isValid()) {
      need(id);
    }
  }
  while (!stack.empty()) {
    const ObjId id = stack.back();
    stack.pop_back();
    for (const ObjId fanin : module_.fanins(id)) {
      need(fanin);
    }
    // Pair links are not fanins: keep both halves of a pair.
    const Op op = module_.op(id);
    if (isStateOut(op)) {
      need(module_.stateIn(id));
    } else if (isStateIn(op)) {
      need(module_.stateOut(id));
    }
  }
  // Liberty pins of a live cell stay even if unread.
  for (const ObjId id : module_.objects()) {
    if (module_.isDead(id) || needed[id.value()]
        || module_.op(id) != Op::kFan) {
      continue;
    }
    const ObjId owner = module_.fanOwner(id);
    if (needed[owner.value()] && hasPinFans(owner)) {
      needed[id.value()] = 1;
    }
  }
  int64_t removed = 0;
  for (const ObjId id : module_.objects()) {
    if (module_.isDead(id) || needed[id.value()]) {
      continue;
    }
    if (fanouts_built_) {
      unlinkFaninsOf(id);
    }
    markDead(id);
    ++removed;
  }
  if (removed > 0) {
    touch();
  }
  return removed;
}

IdRemap Editor::compact()
{
  // After a refusal, nothing changes: every id maps to itself.
  if (!ok()) {
    return IdRemap::identity();
  }
  applyPendingRedirects();
  const ObjIndex size = module_.size();
  // The live objects and the fanin slots they use.
  ObjIndex num_live = 0;
  size_t used_slots = 0;
  for (const ObjId id : module_.objects()) {
    if (!module_.isDead(id)) {
      ++num_live;
      used_slots += module_.faninSlotsUsed(id);
    }
  }
  const bool ordered = module_.isOrdered();
  const bool ids_stay = ordered && num_live == size;
  if (ids_stay && used_slots == module_.fanins_.size()) {
    return IdRemap::identity();  // nothing to reclaim
  }

  const std::vector<ObjId> order = topologicalOrder(module_);
  const int64_t num_ordered = std::ssize(order);

  std::vector<ObjId> map(size);
  for (int64_t i = 0; i < num_ordered; ++i) {
    map[order[i].value()] = ObjId(static_cast<ObjIndex>(i));
  }
  auto remap = [&](ObjId old_id) {
    return old_id.value() < size ? map[old_id.value()] : ObjId();
  };

  std::vector<ObjRecord> objs;
  objs.reserve(order.size());
  std::vector<ObjId> arena;
  arena.reserve(used_slots);
  absl::flat_hash_map<ObjIndex, ObjAttributes> attrs;
  attrs.reserve(module_.obj_attrs_.size());
  absl::flat_hash_map<ObjIndex, SourceLoc> locs;
  locs.reserve(module_.obj_locs_.size());
  for (const ObjId old : order) {
    const ObjIndex old_id = old.value();
    ObjRecord r = module_.objs_[old_id];
    if (isStateOut(r.op)) {
      r.fanin_begin = remap(module_.stateIn(old)).value();  // the pair link
    } else if (!r.flags.inline_const) {
      const std::span<const ObjId> fanins = module_.fanins(ObjId(old_id));
      Module::appendFaninHeader(r, arena, fanins.size());
      for (const ObjId fanin : fanins) {
        arena.push_back(remap(fanin));
      }
    }
    if (isStateIn(r.op)) {
      r.data = remap(module_.stateOut(old)).value();  // the pair link
      assert(ObjId(r.data).isValid()
             && "compact(): a state input is live but its state output is "
                "dead");
    }
    if (r.flags.has_attr) {
      attrs.emplace(static_cast<ObjIndex>(objs.size()),
                    module_.findObjAttributes(old));
    }
    if (r.flags.has_loc) {
      locs.emplace(static_cast<ObjIndex>(objs.size()),
                   module_.findObjSourceLoc(old));
    }
    objs.push_back(r);
  }
  module_.obj_attrs_ = std::move(attrs);
  module_.obj_locs_ = std::move(locs);

  if (!module_.obj_names_.empty()) {
    const std::vector<NameId>& old_names = module_.obj_names_;
    std::vector<NameId> names(order.size());
    for (int64_t i = 0; i < num_ordered; ++i) {
      if (order[i].value() < old_names.size()) {
        names[i] = old_names[order[i].value()];
      }
    }
    module_.obj_names_ = std::move(names);
  }
  for (ObjId& id : module_.inputs_) {
    id = remap(id);
  }
  for (ObjId& id : module_.outputs_) {
    id = remap(id);
  }
  module_.objs_ = std::move(objs);
  module_.fanins_ = std::move(arena);

  module_.ordered_ = faninsPointBackward(module_);
  dropFanouts();
  touch();
  return ids_stay ? IdRemap::identity() : IdRemap(std::move(map));
}

absl::Status Editor::commit(const Design& design)
{
  // Redirects of replace() calls accepted before a refusal are still due.
  applyPendingRedirects();
  if (!ok()) {
    return error_;
  }
  if (!design.options().check_well_formed) {
    return absl::OkStatus();
  }
  return checkWellFormed(design, module_);
}

// FanoutLists upkeep ----------------------------------------------------------

void Editor::ensureFanouts()
{
  if (fanouts_built_) {
    return;
  }
  assert(mode_ == EditMode::kIncremental
         && "fanout queries need EditMode::kIncremental");
  fanouts_.head.assign(module_.size(), kNone);
  const size_t slots = module_.fanins_.size();
  fanouts_.next.assign(slots, kNone);
  fanouts_.prev.assign(slots, kNone);
  fanouts_.owner.assign(slots, kNone);
  fanouts_built_ = true;
  for (const ObjId id : module_.objects()) {
    if (!module_.isDead(id)) {
      linkFaninsOf(id);
    }
  }
}

void Editor::dropFanouts()
{
  fanouts_built_ = false;
  fanouts_ = {};
}

void Editor::growFanoutLists()
{
  fanouts_.head.resize(module_.size(), kNone);
  const size_t slots = module_.fanins_.size();
  fanouts_.next.resize(slots, kNone);
  fanouts_.prev.resize(slots, kNone);
  fanouts_.owner.resize(slots, kNone);
}

void Editor::linkFanout(ObjIndex slot, ObjId owner)
{
  fanouts_.owner[slot] = owner.value();
  const ObjId driver = module_.fanins_[slot];
  if (!module_.isValid(driver)) {
    return;  // a broken fanin; left to checkWellFormed
  }
  const ObjIndex head = fanouts_.head[driver.value()];
  fanouts_.prev[slot] = kNone;
  fanouts_.next[slot] = head;
  if (head != kNone) {
    fanouts_.prev[head] = slot;
  }
  fanouts_.head[driver.value()] = slot;
}

void Editor::unlinkFanout(ObjIndex slot)
{
  const ObjId driver = module_.fanins_[slot];
  if (!module_.isValid(driver)) {
    return;
  }
  const ObjIndex prev = fanouts_.prev[slot];
  const ObjIndex next = fanouts_.next[slot];
  if (prev != kNone) {
    fanouts_.next[prev] = next;
  } else {
    fanouts_.head[driver.value()] = next;
  }
  if (next != kNone) {
    fanouts_.prev[next] = prev;
  }
  fanouts_.prev[slot] = kNone;
  fanouts_.next[slot] = kNone;
}

void Editor::linkFaninsOf(ObjId id)
{
  const int count = module_.faninCount(id);
  if (count == 0) {
    return;
  }
  const ObjIndex first = firstSlot(id);
  for (int k = 0; k < count; ++k) {
    linkFanout(first + k, id);
  }
}

void Editor::unlinkFaninsOf(ObjId id)
{
  const int count = module_.faninCount(id);
  if (count == 0) {
    return;
  }
  const ObjIndex first = firstSlot(id);
  for (int k = 0; k < count; ++k) {
    unlinkFanout(first + k);
  }
}

void Editor::markDead(ObjId id)
{
  // The record keeps its data until compact(), so a removal is reversible.
  record(id).flags.dead = true;
}

}  // namespace syn::lir

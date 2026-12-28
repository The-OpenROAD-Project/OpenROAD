// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/Editor.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/inlined_vector.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/HierarchicalNames.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"  // IWYU pragma: keep (used in asserts)
#include "syn/lir/ModuleEditObserver.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"  // IWYU pragma: keep (used in asserts)
#include "syn/lir/SourceLoc.h"
#include "syn/lir/Traversal.h"
#include "syn/lir/TriTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::lir {
namespace {

Op stateInOf(Op out)
{
  return out == Op::kRegOut ? Op::kRegIn : Op::kLoopIn;
}

ObjId pairedLoopOut(const Module& module, ObjId loop_in)
{
  const ObjId loop_out = module.stateOut(loop_in);
  return module.isValid(loop_out) && !module.isDead(loop_out)
                 && module.op(loop_out) == Op::kLoopOut
             ? loop_out
             : ObjId();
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

// True if every id in `ids` is valid in `module`.
[[maybe_unused]] bool allValidIds(const Module& module,
                                  std::span<const ObjId> ids)
{
  for (const ObjId id : ids) {
    if (!module.isValid(id)) {
      return false;
    }
  }
  return true;
}

// True if every id in `ids` is valid and (after pending `redirects`) live.
[[maybe_unused]] bool allLiveIds(const Module& module,
                                 std::span<const ObjId> redirects,
                                 std::span<const ObjId> ids)
{
  for (const ObjId id : ids) {
    if (!module.isValid(id) || module.isDead(followRedirects(redirects, id))) {
      return false;
    }
  }
  return true;
}

// Same input, output, and tri_port names, port by port.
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
  const int num_tri = a.numTriPorts();
  for (int k = 0; k < num_tri; ++k) {
    if (a.triPort(k).name != b.triPort(k).name) {
      return false;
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

Editor::Editor(Module& module, EditMode mode, ModuleEditObserver* observer)
    : module_(module),
      mode_(mode),
      observer_(observer),
      initial_size_(module.size())
{
}

Editor::Editor(Design& design,
               Module& module,
               EditMode mode,
               ModuleEditObserver* observer)
    : design_(&design),
      module_(module),
      mode_(mode),
      observer_(observer),
      initial_size_(module.size())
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

bool Editor::checkRoom(size_t objects, size_t fanin_slots, CheckMode mode)
{
  // +1: appendObject() keeps room for an escape header.
  if (module_.objectsFit(objects) && fanin_slots < Module::kMaxFaninSlots
      && module_.faninArenaFits(fanin_slots + 1)) {
    return true;
  }
  if (mode == CheckMode::kEnforce) {
    fail(fullError("module"));
  }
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

void Editor::refuse(ObjId id, std::string_view what)
{
  fail(absl::FailedPreconditionError(absl::StrCat(
      "Editor::",
      what,
      ": object ",
      id.value(),
      " (",
      opName(module_.op(id)),
      ") has attributes that forbid it (ObjAttributes, ObjAttributes.h)")));
}

bool Editor::refuseIf(bool forbidden,
                      ObjId id,
                      std::string_view what,
                      CheckMode mode)
{
  if (forbidden && mode == CheckMode::kEnforce) [[unlikely]] {
    refuse(id, what);
  }
  return forbidden;
}

// Nets and their readers ------------------------------------------------------

ObjId Editor::netDriver(ObjId id, ObjId stop_at)
{
  id = resolveIfValid(id);
  // Brent's cycle detection: an undriven loop-pair cycle has no driver.
  ObjId mark = id;
  size_t steps = 0;
  size_t limit = 1;
  while (module_.isValid(id) && id != stop_at && !module_.isDead(id)
         && module_.op(id) == Op::kLoopOut) {
    id = resolveIfValid(module_.loopInputDriver(id));
    if (id == mark) {
      return ObjId();
    }
    if (++steps == limit) {
      mark = id;
      steps = 0;
      limit *= 2;
    }
  }
  return module_.isValid(id) && !module_.isDead(id) ? id : ObjId();
}

ObjAttributes Editor::netProtection(ObjId id)
{
  if (!module_.isValid(id)) {
    return ObjAttributes();
  }
  ObjAttributes attrs = module_.objAttributes(id);
  if (module_.op(id) == Op::kLoopOut) {
    if (const ObjId driver = netDriver(id); driver.isValid()) {
      attrs |= module_.objAttributes(driver);
    }
  }
  return attrs.netProtectionAttrs();
}

bool Editor::failIfLoopPairCycle(ObjId to,
                                 ObjId from,
                                 const char* what,
                                 CheckMode mode)
{
  if (netDriver(to, from) != from) {
    return false;
  }
  if (mode == CheckMode::kEnforce) {
    fail(absl::FailedPreconditionError(
        absl::StrCat("Editor::",
                     what,
                     ": object ",
                     to.value(),
                     " would close an undriven loop-pair cycle")));
  }
  return true;
}

ObjId Editor::frozenFaninOf(ObjId id)
{
  if (!module_.hasObjAttributes() || module_.op(id) == Op::kFan) {
    return ObjId();
  }
  for (const ObjId raw_fanin : module_.fanins(id)) {
    const ObjId fanin = resolveIfValid(raw_fanin);
    if (module_.isValid(fanin)
        && !module_.objAttributes(fanin).canAddReader()) {
      return fanin;
    }
  }
  if (module_.op(id) == Op::kTriDrive) {
    const ObjId tri_net = module_.triDriveNet(id);
    if (module_.isValid(tri_net)
        && !module_.objAttributes(tri_net).canAddReader()) {
      return tri_net;
    }
  }
  return ObjId();
}

bool Editor::isReaderPinProtected(ObjId reader) const
{
  if (module_.objAttributes(reader).dontTouch()) {
    return true;
  }
  if (module_.op(reader) == Op::kRegIn) {
    const ObjId reg_out = module_.stateOut(reader);
    if (module_.isValid(reg_out)
        && module_.objAttributes(reg_out).dontTouch()) {
      return true;
    }
  }
  return false;
}

ObjId Editor::firstProtectedReader(ObjId from)
{
  if (!module_.hasObjAttributes()) {
    return ObjId();
  }
  if (mode_ == EditMode::kBulk) {
    return bulk_cache_.firstProtectedReader(*this, from);
  }
  ensureFanouts();
  // A kLoopOut has one kLoopIn, which reads one net. So the walk can only meet
  // a kLoopOut twice by coming back to `from`.
  std::vector<ObjId> loop_outs;
  for (ObjId net = from;; net = loop_outs.back(), loop_outs.pop_back()) {
    for (ObjIndex slot = fanouts_.head[net.value()]; slot != kNone;
         slot = fanouts_.next[slot]) {
      const ObjId reader(fanouts_.owner[slot]);
      const Op op = module_.op(reader);
      if (op == Op::kFan) {
        continue;
      }
      if (isReaderPinProtected(reader)) {
        return reader;
      }
      if (op == Op::kLoopIn) {
        const ObjId loop_out = pairedLoopOut(module_, reader);
        if (loop_out.isValid() && loop_out != from
            && module_.stateIn(loop_out) == reader) {
          loop_outs.push_back(loop_out);
        }
      }
    }
    if (loop_outs.empty()) {
      return ObjId();
    }
  }
}

bool Editor::hasReaders(ObjId id, ObjId dying_reader)
{
  if (mode_ == EditMode::kBulk) {
    return true;
  }
  ensureFanouts();
  for (ObjIndex slot = fanouts_.head[id.value()]; slot != kNone;
       slot = fanouts_.next[slot]) {
    const ObjId owner(fanouts_.owner[slot]);
    if (owner != dying_reader && module_.op(owner) != Op::kFan) {
      return true;
    }
  }
  return false;
}

bool Editor::readersMovable(ObjId id)
{
  assert(module_.isValid(id));
  if (!module_.hasObjAttributes()) {
    return true;
  }
  id = resolve(id);
  return !netProtection(id).hasNetProtection()
         && !firstProtectedReader(id).isValid();
}

bool Editor::startsNewNet(ObjId id)
{
  const Op op = module_.op(id);
  if (op == Op::kPi || isSink(op) || op == Op::kConst || op == Op::kUndriven
      || op == Op::kLoopOut || op == Op::kTriNet || isWiring(op)) {
    return false;
  }
  const ObjId owner = op == Op::kFan ? module_.fanOwner(id) : id;
  return module_.isValid(owner) && owner.value() >= initial_size_
         && (module_.width(id) == 0 || !module_.netName(id).isValid())
         && !module_.objAttributes(id).hasNetProtection() && !hasReaders(id);
}

// Rules for the steps of an edit ----------------------------------------------

bool Editor::checkCanRestructure(ObjId id, const char* what, CheckMode mode)
{
  if (module_.canRestructure(id)) {
    return true;
  }
  if (mode == CheckMode::kEnforce) {
    const ObjId offending = !module_.objAttributes(id).canRestructure()
                                ? id
                                : module_.stateOut(id);
    refuse(offending, what);
  }
  return false;
}

// replace(), transferFanouts(), and setFanin() all end up here, so a new rule
// for moving pins belongs here or in checkProtectedPinMove().
bool Editor::checkPinMove(const PinMove& move, const char* what, CheckMode mode)
{
  const ObjId from = resolveIfValid(move.from);
  const ObjId to = resolveIfValid(move.to);
  if (from == to) {
    return true;
  }
  // The object whose readers all get the new driver, if there is one. The
  // driver of a kLoopIn also drives the readers of its kLoopOut.
  ObjId source;
  if (!move.reader.isValid()) {
    source = from;
  } else if (module_.op(move.reader) == Op::kLoopIn) {
    source = pairedLoopOut(module_, move.reader);
  }
  if (closesLoopPairCycle(to, source, what, mode)) {
    return false;
  }
  return !module_.hasObjAttributes()
         || checkProtectedPinMove(from, to, source, move, what, mode);
}

bool Editor::checkProtectedPinMove(ObjId from,
                                   ObjId to,
                                   ObjId source,
                                   const PinMove& move,
                                   const char* what,
                                   CheckMode mode)
{
  // The rule that may forbid this move, if any.
  ObjId blocked;
  const char* why = nullptr;
  const ObjAttributes from_net = netProtection(from);
  if (from_net.hasNetProtection()) {
    blocked = module_.objAttributes(from).hasNetProtection() ? from
                                                             : netDriver(from);
    why = from_net.frozen() ? " (disconnects a reader from a frozen net)"
                            : " (disconnects a reader from a kept net)";
  } else if (netProtection(to).frozenLocked()) {
    blocked = to;
    why = " (adds a reader to a frozen net)";
  } else if (source.isValid()) {
    blocked = firstProtectedReader(source);
    if (blocked.isValid() && !(move.takeover && startsNewNet(to))) {
      why = " (moves a reader whose pins are protected)";
    }
  }
  if (why == nullptr) {
    return true;
  }
  // It forbids nothing if the pins stay on their net, or if no pin moves.
  const ObjId net = netDriver(to);
  if ((net.isValid() && net == netDriver(from))
      || (source.isValid() && source == from
          && !hasReaders(from, move.dying_reader))) {
    return true;
  }
  if (mode == CheckMode::kEnforce) {
    refuse(blocked, absl::StrCat(what, why));
  }
  return false;
}

// The pins may be swapped, so this compares how many pins read each protected
// net, before and after.
bool Editor::checkSetFanins(ObjId id, std::span<const ObjId> fanins)
{
  if (!checkCanRestructure(id, "setFanins()")) {
    return false;
  }
  const Op op = module_.op(id);
  const bool fixed_pins
      = op == Op::kCell || op == Op::kInst || op == Op::kLut
        || (op == Op::kRegIn && module_.regClass(id).isMapped());
  struct Use
  {
    ObjId net;
    size_t pin;  // for a locked net on fixed pins, else 0
    int delta;
    ObjAttributes protection;
  };
  absl::InlinedVector<Use, 8> uses;
  const auto count = [&](std::span<const ObjId> pins, int delta) {
    for (size_t k = 0; k < pins.size(); ++k) {
      const ObjId driver = resolveIfValid(pins[k]);
      if (!module_.isValid(driver)) {
        continue;
      }
      const ObjAttributes protection = netProtection(driver);
      if (protection.hasNetProtection()) {
        const ObjId net = netDriver(driver);
        uses.push_back({
            .net = net.isValid() ? net : driver,
            .pin = protection.frozenLocked() && fixed_pins ? k : 0,
            .delta = delta,
            .protection = protection,
        });
      }
    }
  };
  count(module_.fanins(id), -1);
  count(fanins, +1);
  std::ranges::sort(
      uses, {}, [](const Use& u) { return std::pair(u.net.value(), u.pin); });
  for (size_t i = 0; i < uses.size();) {
    const Use& first = uses[i];
    int delta = 0;
    for (; i < uses.size() && uses[i].net == first.net
           && uses[i].pin == first.pin;
         ++i) {
      delta += uses[i].delta;
    }
    if (delta < 0 || (delta > 0 && first.protection.frozenLocked())) {
      const char* what = "setFanins() (disconnects a reader from a kept net)";
      if (delta > 0) {
        what = "setFanins() (adds a reader to a frozen net)";
      } else if (first.protection.frozen()) {
        what = "setFanins() (disconnects a reader from a frozen net)";
      }
      refuse(first.net, what);
      return false;
    }
  }
  return true;
}

bool Editor::checkCanAddReaders(std::span<const ObjId> drivers,
                                const char* what)
{
  if (!module_.hasObjAttributes()) {
    return true;
  }
  for (const ObjId raw : drivers) {
    const ObjId driver = resolveIfValid(raw);
    if (netProtection(driver).frozenLocked()) {
      refuse(driver, absl::StrCat(what, " (adds a reader to a frozen net)"));
      return false;
    }
  }
  return true;
}

bool Editor::checkTriUnused(ObjId id, const char* what, CheckMode mode)
{
  const char* reason = nullptr;
  if (module_.op(id) == Op::kInst) {
    if (!module_.triPinsOf(id).empty()) {
      reason = " still has tri_pins (remove them first)";
    }
  } else if (module_.op(id) == Op::kTriNet) {
    // A scan of all objects is fine: no pass removes many kTriNets.
    const auto on_net = [&](const auto& entry) { return entry.net == id; };
    if (std::ranges::any_of(module_.triPorts(), on_net)) {
      reason = " backs a tri_port";
    } else if (std::ranges::any_of(module_.triPins(), on_net)) {
      reason = " is attached to a tri_pin";
    } else if (std::ranges::any_of(module_.objects(), [&](ObjId obj) {
                 return !module_.isDead(obj) && module_.op(obj) == Op::kTriDrive
                        && module_.triDriveNet(obj) == id;
               })) {
      reason = " is still driven by a tri_drive";
    }
  }
  if (reason != nullptr && mode == CheckMode::kEnforce) {
    fail(absl::FailedPreconditionError(
        absl::StrCat("Editor::",
                     what,
                     ": ",
                     module_.op(id) == Op::kInst ? "instance " : "tri_net ",
                     id.value(),
                     reason)));
  }
  return reason == nullptr;
}

bool Editor::checkDies(ObjId id,
                       std::span<const ObjId> fans,
                       ObjId state_in,
                       const char* what,
                       CheckMode mode)
{
  const Op op = module_.op(id);
  if ((op == Op::kInst || op == Op::kTriNet)
      && !checkTriUnused(id, what, mode)) {
    return false;
  }
  if (!module_.hasObjAttributes()) {
    return true;
  }
  const auto may_die = [&](ObjId obj) {
    if (const ObjId frozen = frozenFaninOf(obj); frozen.isValid()) {
      if (mode == CheckMode::kEnforce) {
        fail(absl::FailedPreconditionError(absl::StrCat("Editor::",
                                                        what,
                                                        ": disconnects ",
                                                        opName(module_.op(obj)),
                                                        " ",
                                                        obj.value(),
                                                        " from frozen net ",
                                                        frozen.value())));
      }
      return false;
    }
    return !refuseIf(!module_.objAttributes(obj).canRemove(), obj, what, mode);
  };
  return may_die(id) && (!state_in.isValid() || may_die(state_in))
         && std::ranges::all_of(fans, may_die);
}

// Checks of whole edits -------------------------------------------------------

bool Editor::checkSetFanin(ObjId id,
                           ObjId old_driver,
                           ObjId new_driver,
                           CheckMode mode)
{
  // Without attributes, only a kLoopIn can break a rule.
  if (!module_.hasObjAttributes() && module_.op(id) != Op::kLoopIn) {
    return true;
  }
  return checkCanRestructure(id, "setFanin()", mode)
         && checkPinMove({.from = old_driver, .to = new_driver, .reader = id},
                         "setFanin()",
                         mode);
}

bool Editor::checkTransferFanouts(ObjId from, ObjId to, CheckMode mode)
{
  assert(mode_ == EditMode::kIncremental
         && "transferFanouts() needs EditMode::kIncremental");
  assert(module_.isValid(from) && module_.isValid(to) && from != to);
  assert(!module_.isDead(from) && !module_.isDead(to));
  assert(module_.op(from) != Op::kInst
         && "Editor::transferFanouts() of an instance, which has no output "
            "0; transfer each kFan");
  assert(module_.width(from) == module_.width(to));
  assert(!directlyReads(module_, redirects_, to, from)
         && "Editor::transferFanouts(): `to` reads `from`");
  return checkPinMove({.from = from, .to = to}, "transferFanouts()", mode);
}

inline bool Editor::isPlainReplace(ObjId from, ObjId to)
{
  const Op op = module_.op(from);
  if (isStateOut(op) || ownsFans(op) || op == Op::kTriNet
      || module_.op(to) == Op::kLoopOut || to == from
      || resolve(from) != from) {
    return false;
  }
  return !module_.hasObjAttributes()
         || (!record(from).flags.has_attr && !record(to).flags.has_attr
             && !frozenFaninOf(from).isValid()
             && !firstProtectedReader(from).isValid());
}

bool Editor::planReplace(ObjId from,
                         ObjId to,
                         ReplacePlan& plan,
                         CheckMode mode)
{
  const Op op = module_.op(from);
  if (mode_ == EditMode::kBulk && (to == from || resolve(from) != from)) {
    // A replaced id already means its replacement.
    if (mode == CheckMode::kEnforce) {
      fail(absl::FailedPreconditionError(
          absl::StrCat("Editor::replace(): object ",
                       from.value(),
                       " is already replaced, or would replace itself (call "
                       "applyRedirects() before reusing a replaced port)")));
    }
    return false;
  }
  if (op != Op::kPi) {
    plan.state_in = pairedStateIn(from);
    if (ownsFans(op)) {
      plan.fans = fansOf(from);
    }
    if (!checkDies(from, plan.fans, plan.state_in, "replace()", mode)) {
      return false;
    }
  }
  // The net of a kPi or kLoopOut stays, so nothing can take it over.
  return (op == Op::kInst
          || checkPinMove(
              {
                  .from = from,
                  .to = to,
                  .dying_reader = plan.state_in,
                  .takeover = op != Op::kPi && op != Op::kLoopOut,
              },
              "replace()",
              mode))
         && (plan.fans.empty() || planFanMoves(to, plan, mode));
}

bool Editor::planFanMoves(ObjId to, ReplacePlan& plan, CheckMode mode)
{
  absl::InlinedVector<ObjId, 4> to_fans;  // kFans of `to`, by output
  if (ownsFans(module_.op(to))) {
    forEachFanout(to, [&](const Fanout& f) {
      if (module_.op(f.object) == Op::kFan) {
        const size_t output = module_.fanOutput(f.object);
        to_fans.resize(std::max(to_fans.size(), output + 1));
        to_fans[output] = f.object;
      }
    });
  }
  size_t missing = 0;
  for (const ObjId fan : plan.fans) {
    if (!hasReaders(fan, plan.state_in)) {
      continue;
    }
    assert(ownsFans(module_.op(to))
           && "Editor::replace(): a kFan of `from` is read, and `to` cannot "
              "own kFans");
    assert(!directlyReads(module_, redirects_, to, fan)
           && "Editor::replace(): `to` reads a kFan of `from`");
    const size_t output = module_.fanOutput(fan);
    const ObjId target = output < to_fans.size() ? to_fans[output] : ObjId();
    if (target.isValid()) {
      assert(module_.width(target) == module_.width(fan)
             && "Editor::replace(): `to`'s kFan of the output has another "
                "width");
      if (!checkPinMove(
              {
                  .from = fan,
                  .to = target,
                  .dying_reader = plan.state_in,
                  .takeover = true,
              },
              "replace()",
              mode)) {
        return false;
      }
    } else {
      // The new kFan starts a net if its owner is new.
      ++missing;
      const ObjId blocked
          = to.value() < initial_size_ ? firstProtectedReader(fan) : ObjId();
      if (refuseIf(blocked.isValid(),
                   blocked,
                   "replace() (moves a reader whose pins are protected)",
                   mode)) {
        return false;
      }
    }
    plan.fan_moves.push_back({.from = fan, .to = target});
  }
  // Each missing kFan needs one object record and one fanin slot (its owner).
  return missing == 0 || checkRoom(missing, missing, mode);
}

// BulkReaderCache -------------------------------------------------------------

ObjId Editor::BulkReaderCache::firstProtectedReader(Editor& editor, ObjId from)
{
  if (!valid_) {
    rebuild(editor);
  }
  if (reader_by_driver_.empty()) {
    return ObjId();
  }
  const auto it = reader_by_driver_.find(from.value());
  return it != reader_by_driver_.end() ? it->second : ObjId();
}

void Editor::BulkReaderCache::onReaderChanged(Editor& editor, ObjId reader)
{
  if (!valid_) {
    return;
  }
  // A kLoopIn matters only if a dont_touch pin reads its kLoopOut.
  if (editor.isReaderPinProtected(reader)
      || (editor.module_.op(reader) == Op::kLoopIn
          && reader_by_driver_.contains(
              editor.module_.stateOut(reader).value()))) {
    valid_ = false;
  }
}

// Populates the sparse driver -> lowest-id dont_touch reader map by scanning
// only obj_attrs_ and walking upstream through kLoopOut/kLoopIn relays.
void Editor::BulkReaderCache::rebuild(Editor& editor)
{
  const Module& module = editor.module_;
  reader_by_driver_.clear();
  valid_ = true;
  if (!module.hasObjAttributes()) {
    return;
  }
  std::vector<ObjIndex> readers;
  for (const auto& [obj_index, attrs] : module.obj_attrs_) {
    if (!attrs.dontTouch()) {
      continue;
    }
    const ObjId obj(obj_index);
    if (!module.isValid(obj) || module.isDead(obj)) {
      continue;
    }
    const ObjId reader
        = module.op(obj) == Op::kRegOut ? editor.pairedStateIn(obj) : obj;
    if (reader.isValid() && !module.isDead(reader)
        && module.op(reader) != Op::kFan) {
      readers.push_back(reader.value());
    }
  }
  std::ranges::sort(readers);
  for (const ObjIndex reader_index : readers) {
    const ObjId reader(reader_index);
    for (const ObjId fanin : module.fanins(reader)) {
      ObjId driver = editor.resolveIfValid(fanin);
      while (driver.isValid()) {
        if (!reader_by_driver_.emplace(driver.value(), reader).second) {
          // Already stamped by this reader (cycle) or a smaller one.
          break;
        }
        if (!module.isValid(driver) || module.isDead(driver)
            || module.op(driver) != Op::kLoopOut) {
          break;
        }
        driver = editor.resolveIfValid(module.loopInputDriver(driver));
      }
    }
  }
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
  if (mode_ == EditMode::kBulk) {
    bulk_cache_.onReaderChanged(*this, id);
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
  assert(ModuleBuilder::canAdd(op));
  assert(op != Op::kFan
         && "Editor::add(): a kFan is created only by getOrAddFan()");
  assert(allLiveIds(module_, redirects_, fanins));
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
  assert(allLiveIds(module_, redirects_, pins));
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
  // closesLoopPairCycle() must run even without attributes;
  // checkCanAddReaders() handles attribute checks.
  if (closesLoopPairCycle(driver, loop_out, "addLoopIn()", CheckMode::kEnforce)
      || !checkCanAddReaders(std::span(&driver, 1), "addLoopIn()")) {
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

ObjId Editor::addTriNet(int width, TriNetKind kind)
{
  if (!ok()) {
    return ObjId();
  }
  return finishAdd(module_.appendObject(
      Op::kTriNet, width, {}, static_cast<ObjIndex>(kind), ObjFlags{}));
}

ObjId Editor::addTriDrive(ObjId tri_net, ObjId enable, ObjId data)
{
  if (!ok()) {
    return ObjId();
  }
  assert(module_.isValid(tri_net) && !module_.isDead(tri_net)
         && module_.op(tri_net) == Op::kTriNet);
  const std::array<ObjId, 2> fanins = {enable, data};
  assert(allLiveIds(module_, redirects_, fanins));
  const int w = module_.width(tri_net);
  assert(module_.width(enable) == w && module_.width(data) == w);
  if (!checkCanAddReaders(fanins, "addTriDrive()")
      || !checkCanAddReaders(std::span(&tri_net, 1), "addTriDrive()")) {
    return ObjId();
  }
  return finishAdd(module_.appendObject(
      Op::kTriDrive, w, fanins, tri_net.value(), ObjFlags{}));
}

void Editor::addTriPin(ObjId owner,
                       int pin,
                       ObjId tri_net,
                       int net_lsb,
                       int pin_lsb,
                       int width)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(owner) && !module_.isDead(owner)
         && module_.op(owner) == Op::kInst);
  assert(module_.isValid(tri_net) && !module_.isDead(tri_net)
         && module_.op(tri_net) == Op::kTriNet);
  assert(pin >= 0 && net_lsb >= 0 && pin_lsb >= 0 && width > 0
         && static_cast<int64_t>(net_lsb) + width <= module_.width(tri_net));
  assert(module_.tri_pins_.size()
         < static_cast<size_t>(std::numeric_limits<int>::max()));
  if (module_.hasObjAttributes()
      && (!checkCanRestructure(owner, "addTriPin()")
          || !checkCanAddReaders(std::span(&tri_net, 1), "addTriPin()"))) {
    return;
  }
  const TriPin entry{
      .owner = owner,
      .net = tri_net,
      .pin = pin,
      .net_lsb = net_lsb,
      .pin_lsb = pin_lsb,
      .width = width,
  };
  const auto pos
      = std::ranges::upper_bound(module_.tri_pins_, entry, triPinLess);
  module_.tri_pins_.insert(pos, entry);
  touch();
}

void Editor::addTriPin(ObjId owner, int pin, ObjId tri_net)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(tri_net) && !module_.isDead(tri_net));
  addTriPin(owner, pin, tri_net, 0, 0, module_.width(tri_net));
}

bool Editor::removeTriPin(const TriPin& pin)
{
  if (!ok() || module_.tri_pins_.empty()) {
    return false;
  }
  const auto [first, last]
      = std::ranges::equal_range(module_.tri_pins_, pin, triPinLess);
  const auto it = std::find(first, last, pin);
  if (it == last) {
    return false;
  }
  if (module_.hasObjAttributes()
      && (!checkCanRestructure(pin.owner, "removeTriPin()")
          || !checkPinMove(
              {.from = pin.net, .to = ObjId(), .reader = pin.owner},
              "removeTriPin()",
              CheckMode::kEnforce))) {
    return false;
  }
  module_.tri_pins_.erase(it);
  touch();
  return true;
}

int64_t Editor::removeTriPinsOf(ObjId owner)
{
  if (!ok() || module_.tri_pins_.empty()) {
    return 0;
  }
  const std::span<const TriPin> owned = module_.triPinsOf(owner);
  if (owned.empty()) {
    return 0;
  }
  if (module_.hasObjAttributes()) {
    if (!checkCanRestructure(owner, "removeTriPinsOf()")) {
      return 0;
    }
    for (const TriPin& p : owned) {
      if (!checkPinMove({.from = p.net, .to = ObjId(), .reader = owner},
                        "removeTriPinsOf()",
                        CheckMode::kEnforce)) {
        return 0;
      }
    }
  }
  const auto first
      = module_.tri_pins_.begin() + (owned.data() - module_.tri_pins_.data());
  const int64_t removed = std::ssize(owned);
  module_.tri_pins_.erase(first, first + removed);
  touch();
  return removed;
}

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
  assert(ownsFans(op) && "Editor::getOrAddFan(): the object cannot own kFans");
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

// Fanout queries --------------------------------------------------------------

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
  for (ObjIndex slot = fanouts_.head[id.value()]; slot != kNone;
       slot = fanouts_.next[slot]) {
    ++count;
  }
  return count;
}

std::vector<Editor::Fanout> Editor::fanouts(ObjId id)
{
  assert(module_.isValid(id));
  ensureFanouts();
  std::vector<Fanout> result;
  for (ObjIndex slot = fanouts_.head[id.value()]; slot != kNone;
       slot = fanouts_.next[slot]) {
    const ObjId object(fanouts_.owner[slot]);
    result.push_back(Fanout{
        .object = object,
        .index = static_cast<int>(slot - firstSlot(object)),
    });
  }
  return result;
}

// Rewiring & replacing --------------------------------------------------------

void Editor::clearOrderedIfForward(ObjId user, ObjId driver)
{
  if (driver.value() >= user.value()) {
    module_.ordered_ = false;
  }
}

bool Editor::canSetFanin(ObjId id, int index, ObjId driver)
{
  if (!ok()) {
    return false;
  }
  const ObjIndex slot = faninSlotChecked(id, index, driver);
  return checkSetFanin(id, module_.fanins_[slot], driver, CheckMode::kDryRun);
}

void Editor::setFanin(ObjId id, int index, ObjId driver)
{
  if (!ok()) {
    return;
  }
  const ObjIndex slot = faninSlotChecked(id, index, driver);
  if (!checkSetFanin(id, module_.fanins_[slot], driver, CheckMode::kEnforce)) {
    return;
  }
  if (fanouts_built_) {
    unlinkFanout(slot);
  }
  module_.fanins_[slot] = driver;
  if (fanouts_built_) {
    linkFanout(slot, id);
  }
  if (mode_ == EditMode::kBulk) {
    bulk_cache_.onReaderChanged(*this, id);
  }
  clearOrderedIfForward(id, driver);
  touch();
}

// Writes `fanins` into `id`'s fanin arena slots (reusing existing slots when
// `fits_in_place`, else appending a fresh slice and marking old slots as
// holes) and keeps fanout lists synchronized when built.
void Editor::writeFaninSlots(ObjId id,
                             std::span<const ObjId> fanins,
                             bool fits_in_place)
{
  const int old_count = module_.faninCount(id);
  std::vector<ObjId>& arena = module_.fanins_;
  ObjRecord& r = record(id);
  if (fanouts_built_) {
    unlinkFaninsOf(id);
  }
  if (fits_in_place) {
    const ObjIndex first = old_count == 0 ? 0 : firstSlot(id);
    const int new_count = static_cast<int>(fanins.size());
    for (int k = 0; k < new_count; ++k) {
      arena[first + k] = fanins[k];
    }
    if (fanouts_built_) {
      for (int k = new_count; k < old_count; ++k) {
        fanouts_.owner[first + k] = kNone;  // now a hole
      }
    }
    r.fanin_count = static_cast<uint16_t>(fanins.size());
  } else {
    if (fanouts_built_ && old_count > 0) {
      const ObjIndex first = firstSlot(id);
      for (int k = 0; k < old_count; ++k) {
        fanouts_.owner[first + k] = kNone;
      }
    }
    Module::appendFaninHeader(r, arena, fanins.size());
    arena.insert(arena.end(), fanins.begin(), fanins.end());
  }
  if (fanouts_built_) {
    growFanoutLists();
    linkFaninsOf(id);
  }
}

void Editor::setFanins(ObjId id, std::span<const ObjId> fanins)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  assert(module_.op(id) != Op::kConst);
  assert(!isStateOut(module_.op(id)) && module_.op(id) != Op::kFan
         && "setFanins() cannot change a state pair link or a kFan's owner");
  assert(allValidIds(module_, fanins));
  if (module_.op(id) == Op::kLoopIn) {
    if (fanins.size() != 1) {
      fail(absl::FailedPreconditionError(
          absl::StrCat("Editor::setFanins(): kLoopIn ",
                       id.value(),
                       " takes one fanin, not ",
                       fanins.size())));
      return;
    }
    setFanin(id, 0, fanins[0]);
    return;
  }
  // Copy first: `fanins` may alias module_.fanins_ if appending reallocates.
  const absl::InlinedVector<ObjId, 8> copy(fanins.begin(), fanins.end());
  if (module_.hasObjAttributes() && !checkSetFanins(id, copy)) {
    return;
  }
  const int old_count = module_.faninCount(id);
  const bool fits_in_place = std::ssize(copy) <= old_count
                             && copy.size() < kFaninCountEscape
                             && record(id).fanin_count != kFaninCountEscape;
  // Growing appends to the arena: refused, before any change, if it is full.
  if (!fits_in_place
      && (copy.size() > static_cast<size_t>(std::numeric_limits<int>::max())
          || !module_.faninArenaFits(copy.size() + 1))) {
    fail(fullError("fanin arena"));
    return;
  }
  writeFaninSlots(id, copy, fits_in_place);
  for (const ObjId driver : copy) {
    clearOrderedIfForward(id, driver);
  }
  if (mode_ == EditMode::kBulk) {
    bulk_cache_.onReaderChanged(*this, id);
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
         && op != Op::kLoopOut && !isStateIn(op) && op != Op::kTriDrive);
  assert(op != Op::kFan && op != Op::kInst
         && "setData() cannot change a kFan's output number or an instance's "
            "module (use setInstModule())");
  const ObjAttributes attrs = module_.objAttributes(id);
  const bool resizes = op == Op::kCell || op == Op::kRegOut;
  // Changing the resolution kind of a protected kTriNet alters its value.
  if (refuseIf(
          op == Op::kTriNet && attrs.hasNetProtection(), id, "setData()")) {
    return;
  }
  if (refuseIf(!(resizes ? attrs.canResize() : attrs.canRestructure()),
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
  if (std::cmp_greater_equal(record(inst).data, num_modules)) {
    return absl::FailedPreconditionError(
        "setInstModule(): the instance names no module");
  }
  const ModId current = module_.instModule(inst);
  const Module& from = design.module(current);
  if (!samePortWidths(to, to.inputs(), from, from.inputs())
      || !samePortWidths(to, to.outputs(), from, from.outputs())
      || !sameTriPorts(to, from)) {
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

bool Editor::canTransferFanouts(ObjId from, ObjId to)
{
  return ok() && checkTransferFanouts(from, to, CheckMode::kDryRun);
}

int64_t Editor::transferFanouts(ObjId from, ObjId to)
{
  if (!ok() || !checkTransferFanouts(from, to, CheckMode::kEnforce)) {
    return 0;
  }
  return moveNonFanReaders(from, to);
}

// Rewires every live non-kFan reader of `from` onto `to` after attribute
// checks have already passed. Non-owner ops splice the entire fanout list onto
// `to` in one pass; owner ops (kCell / kRegOut) leave their kFans attached.
int64_t Editor::moveNonFanReaders(ObjId from, ObjId to)
{
  assert(module_.isValid(from) && module_.isValid(to) && from != to);
  const Op op = module_.op(from);
  assert(op != Op::kInst);
  assert(module_.width(from) == module_.width(to));
  ensureFanouts();
  if (fanouts_.head[from.value()] == kNone) {
    return 0;
  }
  int64_t count = 0;
  if (op == Op::kCell || op == Op::kRegOut) {
    // An owner's kFans stay attached to `from`; only readers of output 0 move.
    // Moved slots go to the front of `to`'s list, so this walk never revisits
    // them.
    for (ObjIndex slot = fanouts_.head[from.value()]; slot != kNone;) {
      const ObjIndex next = fanouts_.next[slot];
      const ObjId owner(fanouts_.owner[slot]);
      if (module_.op(owner) != Op::kFan) {
        unlinkFanout(slot);
        module_.fanins_[slot] = to;
        linkFanout(slot, owner);
        clearOrderedIfForward(owner, to);
        ++count;
      }
      slot = next;
    }
  } else {
    // In an ordered module, readers of `from` have larger ids than `from`.
    const bool may_unorder = module_.ordered_ && to.value() > from.value();
    ObjIndex* const head = fanouts_.head.data();
    ObjId* const fanins = module_.fanins_.data();
    ObjIndex* const next = fanouts_.next.data();
    const ObjIndex* const owner = fanouts_.owner.data();
    ObjIndex last = kNone;
    for (ObjIndex slot = head[from.value()]; slot != kNone; slot = next[slot]) {
      fanins[slot] = to;
      if (may_unorder) {
        clearOrderedIfForward(ObjId(owner[slot]), to);
      }
      last = slot;
      ++count;
    }
    if (count > 0) {
      // Splice the whole list onto the front of `to`'s list.
      const ObjIndex to_head = head[to.value()];
      next[last] = to_head;
      if (to_head != kNone) {
        fanouts_.prev[to_head] = last;
      }
      head[to.value()] = head[from.value()];
      head[from.value()] = kNone;
    }
  }
  if (count > 0) {
    touch();
  }
  return count;
}

ObjId Editor::resolveReplaceTarget([[maybe_unused]] ObjId from, ObjId to)
{
  assert(module_.isValid(from) && module_.isValid(to));
  assert(!module_.isDead(from) && "replace() of a dead object");
  [[maybe_unused]] const Op op = module_.op(from);
  if (mode_ == EditMode::kBulk) {
    assert(!isSink(op)
           && "EditMode::kBulk cannot replace output ports, state inputs, or "
              "tri_drives");
    assert(!isStateOut(op) && op != Op::kCell && op != Op::kInst
           && "replace() in EditMode::kBulk of a state output or an owner of "
              "kFans (kBulk is for plain values; use kIncremental)");
    assert((op != Op::kFan || !isPinFan(from))
           && "replace() in EditMode::kBulk of a Liberty pin");
    to = resolve(to);
  } else {
    assert(!isSink(op));
    assert((op != Op::kFan || !isPinFan(from))
           && "replace() cannot replace a Liberty pin (it dies with its cell)");
    assert(to != from);
  }
  assert(!module_.isDead(to) && !isSink(module_.op(to)));
  assert(module_.width(from) == module_.width(to));
  assert(!directlyReads(module_, redirects_, to, from)
         && "Editor::replace(): `to` reads `from`");
  return to;
}

bool Editor::canReplace(ObjId from, ObjId to)
{
  if (!ok()) {
    return false;
  }
  to = resolveReplaceTarget(from, to);
  ReplacePlan plan;
  if (isPlainReplace(from, to)) {
    assert(planReplace(from, to, plan, CheckMode::kDryRun));
    return true;
  }
  return planReplace(from, to, plan, CheckMode::kDryRun);
}

void Editor::replace(ObjId from, ObjId to)
{
  if (!ok()) {
    return;
  }
  to = resolveReplaceTarget(from, to);
  ReplacePlan plan;
  if (isPlainReplace(from, to)) {
    assert(planReplace(from, to, plan, CheckMode::kDryRun));
  } else if (!planReplace(from, to, plan, CheckMode::kEnforce)) {
    return;
  }
  const Op op = module_.op(from);
  migrateNetMetadata(from, to);
  if (observer_ != nullptr) {
    observer_->onReplace(from, to);
  }
  if (mode_ == EditMode::kBulk) {
    redirect(from, to);
    if (op != Op::kPi) {
      markDead(from);
      if (observer_ != nullptr) {
        observer_->onRemove(from);
      }
    }
    touch();
    return;
  }
  // Unlink a dying paired state_in first so self-feedback edges (e.g., q <= q
  // or q <= qn) are gone before moving surviving readers.
  if (plan.state_in.isValid()) {
    ensureFanouts();
    unlinkFaninsOf(plan.state_in);
  }
  for (const FanMove& move : plan.fan_moves) {
    const ObjId target
        = move.to.isValid()
              ? move.to
              : newFan(
                    to, module_.fanOutput(move.from), module_.width(move.from));
    migrateNetMetadata(move.from, target);
    if (observer_ != nullptr) {
      observer_->onReplace(move.from, target);
    }
    moveNonFanReaders(move.from, target);
  }
  if (op != Op::kInst) {
    moveNonFanReaders(from, to);
  }
  if (op != Op::kPi) {
    if (plan.state_in.isValid()) {
      markDead(plan.state_in);
      if (observer_ != nullptr) {
        observer_->onRemove(plan.state_in);
      }
    }
    removeUnchecked(from, plan.fans, ObjId());  // with its kFans, now unread
  }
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
  const ObjId driver = resolve(module_.fanin(loop_in, 0));
  assert(module_.isValid(driver) && !module_.isDead(driver));
  assert(!directlyReads(module_, redirects_, driver, loop_out)
         && "Editor::dissolveLoopPair(): `driver` reads `loop_out`");
  // Undriven loop-pair cycles are refused even without attributes.
  if (closesLoopPairCycle(
          driver, loop_out, "dissolveLoopPair()", CheckMode::kEnforce)) {
    return;
  }
  if (module_.hasObjAttributes()
      && refuseIf(!isValidLoopPairAttrs(module_.objAttributes(loop_out),
                                        module_.objAttributes(loop_in),
                                        netProtection(driver)),
                  loop_out,
                  "dissolveLoopPair()")) {
    return;
  }
  migrateNetMetadata(loop_out, driver);
  if (observer_ != nullptr) {
    observer_->onReplace(loop_out, driver);
  }
  if (mode_ == EditMode::kIncremental) {
    moveNonFanReaders(loop_out, driver);
    removeUnchecked(loop_out, {}, loop_in);  // with its LoopIn
    return;
  }
  redirect(loop_out, driver);
  markDead(loop_in);
  markDead(loop_out);
  if (observer_ != nullptr) {
    observer_->onRemove(loop_in);
    observer_->onRemove(loop_out);
  }
  touch();
}

// Redirects (kBulk) -----------------------------------------------------------

// Records that `from` means `to` until applyRedirects().
void Editor::redirect(ObjId from, ObjId to)
{
  if (redirects_.size() < module_.size()) {
    redirects_.resize(module_.size());
  }
  redirects_[from.value()] = to;
  // Readers of `from` have larger ids than `from` in an ordered module, but
  // not necessarily larger than `to`.
  if (to.value() > from.value()) {
    module_.ordered_ = false;
  }
}

// Follows a kBulk redirect chain to its root with path compression.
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

// Rewrites every live object's fanins through pending kBulk redirects and
// clears redirects_. Runs even after a refusal so accepted redirects commit.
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

// Names, ranges, attributes & locations ---------------------------------------

std::optional<std::string> Editor::formatInferredRegInst(ObjId reg_out,
                                                         NameId q_name) const
{
  if (!q_name.isValid() || design_ == nullptr
      || !design_->names().contains(q_name)) {
    return std::nullopt;
  }
  return formatRegInstName(design_->names().name(q_name),
                           design_->regNameTemplate(),
                           module_.bitRange(reg_out));
}

bool Editor::matchesInferredRegInstName(ObjId reg_out,
                                        NameId q_name,
                                        NameId candidate) const
{
  if (!candidate.isValid() || design_ == nullptr
      || !design_->names().contains(candidate)) {
    return false;
  }
  const std::optional<std::string> inferred
      = formatInferredRegInst(reg_out, q_name);
  return inferred.has_value() && design_->names().name(candidate) == *inferred;
}

// Formats and interns (or looks up if read-only) the derived register instance
// name for inferred `reg_out` from its old Q net name `q_name`.
absl::StatusOr<NameId> Editor::materializeRegInstName(ObjId reg_out,
                                                      NameId q_name,
                                                      const char* what) const
{
  if (design_ == nullptr) {
    return absl::FailedPreconditionError(
        absl::StrCat("Editor::",
                     what,
                     ": cannot materialize register instance name for inferred "
                     "register ",
                     reg_out.value(),
                     " without a Design"));
  }
  NameInterner& names = design_->names();
  if (!names.contains(q_name)) {
    return absl::FailedPreconditionError(
        absl::StrCat("Editor::",
                     what,
                     ": cannot materialize register instance name for inferred "
                     "register ",
                     reg_out.value(),
                     ": Q net name id ",
                     q_name.rawIndex(),
                     " is not in the Design's NameInterner"));
  }
  const std::string reg_inst = formatRegInstName(names.name(q_name),
                                                 design_->regNameTemplate(),
                                                 module_.bitRange(reg_out));
  if (names.isWritable()) {
    return names.intern(reg_inst);
  }
  if (const NameId existing = names.find(reg_inst); existing.isValid()) {
    return existing;
  }
  return absl::FailedPreconditionError(
      absl::StrCat("Editor::",
                   what,
                   ": cannot materialize register instance name '",
                   reg_inst,
                   "' for inferred register ",
                   reg_out.value(),
                   " while NameInterner is read-only"));
}

void Editor::setNetName(ObjId id, NameId name, std::optional<BitRange> range)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  const Op op = module_.op(id);
  assert(module_.width(id) > 0
         && "Editor::setNetName() requires width > 0 (not kInst)");
  assert(name.isValid() || (op != Op::kPi && op != Op::kPo));
  assert(name.isValid() || !range.has_value());
  const NameId old = module_.netName(id);
  const std::optional<BitRange> old_range = module_.bitRange(id);
  if (old == name && old_range == range) {
    return;
  }
  if (module_.hasObjAttributes()
      && refuseIf(!module_.objAttributes(id).canRenameNet() && old.isValid(),
                  id,
                  "setNetName()")) {
    return;
  }
  // An inferred kRegOut derives its instance name from (netName, bitRange);
  // materialize instName before changing it so the register instance name stays
  // stable.
  if (op == Op::kRegOut && old.isValid() && !module_.instName(id).isValid()) {
    const absl::StatusOr<NameId> materialized
        = materializeRegInstName(id, old, "setNetName()");
    if (!materialized.ok()) {
      fail(materialized.status());
      return;
    }
    module_.assignInstName(id, *materialized);
    if (observer_ != nullptr) {
      observer_->onRename(id, NameKind::kInstance, NameId(), *materialized);
    }
  }
  // Clearing the name clears the range too.
  const bool cleared_by_name = old != name && !name.isValid();
  if (old != name) {
    module_.assignNetName(id, name);
  }
  if (old_range != range && !cleared_by_name) {
    module_.assignBitRange(id, range);
  }
  if (observer_ != nullptr && old != name) {
    observer_->onRename(id, NameKind::kNet, old, name);
  }
  touch();
}

void Editor::setInstName(ObjId id, NameId name)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  const Op op = module_.op(id);
  assert(isInstanceOp(op)
         && "Editor::setInstName() requires an instance op "
            "(kInst, kCell, kRegOut, kLut)");
  const NameId old = module_.instName(id);
  if (old == name) {
    return;
  }
  if (module_.hasObjAttributes()
      && !module_.objAttributes(id).canRenameInst()) {
    const NameId q_name = op == Op::kRegOut ? module_.netName(id) : NameId();
    const bool blocked = old.isValid()
                         || (q_name.isValid()
                             && !matchesInferredRegInstName(id, q_name, name));
    if (refuseIf(blocked, id, "setInstName()")) {
      return;
    }
  }
  module_.assignInstName(id, name);
  if (observer_ != nullptr) {
    observer_->onRename(id, NameKind::kInstance, old, name);
  }
  touch();
}

// Offers the instance name of dying register `from` to `to`. A register that
// has an instance name, explicit or derived from its net name, keeps it.
bool Editor::migrateRegInstName(ObjId from, ObjId to)
{
  const NameId from_inst = module_.instName(from);
  const NameId to_inst = module_.instName(to);
  const NameId to_name = module_.netName(to);
  if (!from_inst.isValid() || from_inst == to_inst) {
    return false;
  }
  if (!to_inst.isValid() && !to_name.isValid()) {
    module_.assignInstName(to, from_inst);
    if (observer_ != nullptr) {
      observer_->onRename(to, NameKind::kInstance, NameId(), from_inst);
    }
    return true;
  }
  if (observer_ != nullptr
      && (to_inst.isValid()
          || !matchesInferredRegInstName(to, to_name, from_inst))) {
    observer_->onAliasDropped(to, from_inst, to_inst);
  }
  return false;
}

// `from` is an alias of the net of `to` from now on. An alias offers its name
// and range, as one value, to an unnamed and unprotected net; it never changes
// a name. Its location fills a missing one.
void Editor::migrateNetMetadata(ObjId from, ObjId to)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(from) && module_.isValid(to));
  const Op from_op = module_.op(from);
  if (from == to || from_op == Op::kPo || module_.width(from) <= 0) {
    return;
  }
  // A kPi stays, and keeps its port name.
  const NameId name = from_op != Op::kPi ? module_.netName(from) : NameId();
  if (!name.isValid() && !record(from).flags.has_loc
      && from_op != Op::kRegOut) {
    return;
  }
  const Op to_op = module_.op(to);
  // Only another kRegOut may name an unnamed kRegOut: a combinational wire or
  // dissolved loop pair must not change a flop's derived instance name.
  const bool may_name
      = to_op == Op::kRegOut ? from_op == Op::kRegOut : aliasMayNameNet(to_op);
  bool changed = from_op == Op::kRegOut && to_op == Op::kRegOut
                 && migrateRegInstName(from, to);
  if (name.isValid()) {
    const NameId to_name
        = module_.width(to) > 0 ? module_.netName(to) : NameId();
    if (may_name && !to_name.isValid()
        && module_.objAttributes(to).canRenameNet()) {
      module_.assignNetName(to, name);
      if (module_.width(from) == module_.width(to)) {
        if (const std::optional<BitRange> range = module_.bitRange(from);
            range.has_value()) {
          module_.assignBitRange(to, range);
        }
      }
      changed = true;
      if (observer_ != nullptr) {
        observer_->onRename(to, NameKind::kNet, NameId(), name);
      }
    } else if (observer_ != nullptr && name != to_name) {
      observer_->onAliasDropped(to, name, to_name);
    }
  }
  if (may_name && record(from).flags.has_loc && !record(to).flags.has_loc) {
    module_.assignObjSourceLoc(to, module_.objSourceLoc(from));
    changed = true;
  }
  if (changed) {
    touch();
  }
}

int64_t Editor::lockFrozenNets()
{
  if (!ok()) {
    return 0;
  }
  applyPendingRedirects();
  if (!module_.hasObjAttributes()) {
    return 0;
  }
  bool changed = false;
  // A kBuf must be legalized first; a kLoopOut copies its driver's lock.
  for (auto& [index, attrs] : module_.obj_attrs_) {
    const ObjId id(index);
    if (attrs.frozen() && !attrs.frozenLocked() && module_.isValid(id)
        && !module_.isDead(id) && module_.op(id) != Op::kBuf
        && module_.op(id) != Op::kLoopOut) {
      attrs.setFrozenLocked();
      changed = true;
    }
  }
  const Module::LockStamps stamps = module_.stampLockedNets();
  if (changed || stamps.changed) {
    touch();
  }
  return stamps.stamped;
}

void Editor::setObjAttributes(ObjId id, ObjAttributes attrs)
{
  if (!ok()) {
    return;
  }
  assert(module_.isValid(id) && !module_.isDead(id));
  const bool dont_touch_changed
      = module_.objAttributes(id).dontTouch() != attrs.dontTouch();
  module_.assignObjAttributes(id, attrs);
  if (mode_ == EditMode::kBulk && dont_touch_changed) {
    bulk_cache_.invalidate();
  }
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

// Deletion & sweep ------------------------------------------------------------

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

// Unlinks and marks dead `state_in` (if valid), `fans`, and `id` after
// checkDies() has already succeeded. Unlinking `state_in` first ensures
// self-feedback edges onto `id` or its kFans are cleared before asserting zero
// remaining fanouts.
void Editor::removeUnchecked(ObjId id,
                             std::span<const ObjId> fans,
                             ObjId state_in)
{
  assert(module_.isValid(id) && !module_.isDead(id));
  [[maybe_unused]] const Op op = module_.op(id);
  assert(op != Op::kPi && op != Op::kPo && !isStateIn(op));
  assert((op != Op::kFan || !isPinFan(id))
         && "remove() cannot remove a Liberty pin (it dies with its cell)");
  ensureFanouts();
  if (state_in.isValid()) {
    unlinkFaninsOf(state_in);
    markDead(state_in);
    if (observer_ != nullptr) {
      observer_->onRemove(state_in);
    }
  }
  for (const ObjId fan : fans) {
    assert(fanouts_.head[fan.value()] == kNone
           && "Editor::remove(): a kFan of the object is still read");
    unlinkFaninsOf(fan);
    markDead(fan);
    if (observer_ != nullptr) {
      observer_->onRemove(fan);
    }
  }
  assert(fanouts_.head[id.value()] == kNone
         && "remove() of an object that still has fanouts");
  unlinkFaninsOf(id);
  markDead(id);
  if (observer_ != nullptr) {
    observer_->onRemove(id);
  }
  touch();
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
         && "remove() cannot remove a Liberty pin (it dies with its cell)");
  const ObjId state_in = pairedStateIn(id);
  // An owner's kFans die with it; the only reader allowed is the state input
  // dying with it.
  const std::vector<ObjId> fans
      = ownsFans(op) ? fansOf(id) : std::vector<ObjId>();
  // Every refusal before the first change.
  if (!checkDies(id, fans, state_in, "remove()", CheckMode::kEnforce)) {
    return;
  }
  removeUnchecked(id, fans, state_in);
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
    // Objects with attributes, tri-state drivers, and non-kFan readers of
    // frozen_locked drivers are kept, like outputs.
    if (r.op == Op::kPo || r.op == Op::kInst || r.op == Op::kPi
        || r.op == Op::kTriDrive || r.flags.has_attr
        || frozenFaninOf(id).isValid()) {
      need(id);
    }
  }
  for (const TriPort& tp : module_.triPorts()) {
    need(tp.net);
  }
  for (const TriPin& p : module_.triPins()) {
    need(p.owner);
    need(p.net);
  }
  while (!stack.empty()) {
    const ObjId id = stack.back();
    stack.pop_back();
    for (const ObjId fanin : module_.fanins(id)) {
      need(fanin);
    }
    // Pair links and kTriDrive targets are not fanins: keep their targets.
    const Op op = module_.op(id);
    if (isStateOut(op)) {
      need(module_.stateIn(id));
    } else if (isStateIn(op)) {
      need(module_.stateOut(id));
    } else if (op == Op::kTriDrive) {
      need(module_.triDriveNet(id));
    }
  }
  // Liberty pins of a live cell stay even if unread.
  for (const ObjId id : module_.objects()) {
    if (module_.isDead(id) || needed[id.value()] || module_.op(id) != Op::kFan
        || module_.faninCount(id) != 1) {
      continue;
    }
    const ObjId owner = module_.fanOwner(id);
    if (module_.isValid(owner) && needed[owner.value()] && hasPinFans(owner)) {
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
    if (observer_ != nullptr) {
      observer_->onRemove(id);
    }
    ++removed;
  }
  if (removed > 0) {
    bulk_cache_.invalidate();
    touch();
  }
  return removed;
}

// Compaction & commit ---------------------------------------------------------

// Rebuilds compacted objs_, fanins_, and obj_attrs_ in `order`, translating
// every fanin, state-pair link, and kTriDrive target via `old_to_new`.
void Editor::rebuildCompactedStorage(std::span<const ObjId> order,
                                     std::span<const ObjId> old_to_new,
                                     size_t used_slots)
{
  const size_t size = old_to_new.size();
  auto remap = [&](ObjId old_id) {
    return old_id.value() < size ? old_to_new[old_id.value()] : ObjId();
  };

  std::vector<ObjRecord> objs;
  objs.reserve(order.size());
  std::vector<ObjId> arena;
  arena.reserve(used_slots);
  absl::flat_hash_map<ObjIndex, ObjAttributes> attrs;
  attrs.reserve(module_.obj_attrs_.size());
  // Stays true unless a combinational cycle leaves a fanin behind its reader.
  bool ordered = true;
  for (const ObjId old : order) {
    const ObjIndex old_id = old.value();
    const auto new_id = static_cast<ObjIndex>(objs.size());
    ObjRecord r = module_.objs_[old_id];
    if (isStateOut(r.op)) {
      r.fanin_begin = remap(module_.stateIn(old)).value();  // the pair link
    } else if (!r.flags.inline_const) {
      const std::span<const ObjId> fanins = module_.fanins(ObjId(old_id));
      Module::appendFaninHeader(r, arena, fanins.size());
      for (const ObjId fanin : fanins) {
        const ObjId new_fanin = remap(fanin);
        ordered = ordered && new_fanin.value() < new_id;
        arena.push_back(new_fanin);
      }
    }
    if (isStateIn(r.op)) {
      r.data = remap(module_.stateOut(old)).value();  // the pair link
      assert(ObjId(r.data).isValid()
             && "compact(): a state input is live but its state output is "
                "dead");
    } else if (r.op == Op::kTriDrive) {
      r.data = remap(module_.triDriveNet(old)).value();
      assert(ObjId(r.data).isValid()
             && "compact(): a tri_drive is live but its tri_net is dead");
    }
    if (r.flags.has_attr) {
      attrs.emplace(new_id, module_.findObjAttributes(old));
    }
    objs.push_back(r);
  }
  module_.obj_attrs_ = std::move(attrs);
  module_.objs_ = std::move(objs);
  module_.fanins_ = std::move(arena);
  module_.ordered_ = ordered;
}

// Re-keys surviving declared BitRange entries after compaction.
void Editor::remapBitRanges(std::span<const ObjId> old_to_new)
{
  if (module_.bit_ranges_.empty()) {
    return;
  }
  const size_t size = old_to_new.size();
  absl::flat_hash_map<ObjIndex, BitRange> bit_ranges;
  for (const auto& [old_id, range] : module_.bit_ranges_) {
    if (old_id < size && old_to_new[old_id].isValid()) {
      if (bit_ranges.empty()) {
        bit_ranges.reserve(module_.bit_ranges_.size());
      }
      bit_ranges.emplace(old_to_new[old_id].value(), range);
    }
  }
  module_.bit_ranges_ = std::move(bit_ranges);
}

// Remaps tri_ports_ and tri_pins_ after compaction, keeping tri_pins_ sorted
// by (owner, pin, pin_lsb).
void Editor::remapTriTables(std::span<const ObjId> old_to_new)
{
  const size_t size = old_to_new.size();
  auto remap = [&](ObjId old_id) {
    return old_id.value() < size ? old_to_new[old_id.value()] : ObjId();
  };
  for (TriPort& tp : module_.tri_ports_) {
    tp.net = remap(tp.net);
    assert(tp.net.isValid()
           && "compact(): a tri_port references a dead tri_net");
  }
  if (!module_.tri_pins_.empty()) {
    for (TriPin& p : module_.tri_pins_) {
      p.owner = remap(p.owner);
      p.net = remap(p.net);
      assert(p.owner.isValid() && p.net.isValid()
             && "compact(): a tri_pin references a dead object");
    }
    std::ranges::stable_sort(module_.tri_pins_, triPinLess);
  }
}

void Editor::resetCachesAfterCompact()
{
  dropFanouts();
  initial_size_ = module_.size();
  bulk_cache_.invalidate();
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
  bool ids_stay = ordered && num_live == size;
  if (ids_stay && used_slots == module_.fanins_.size()) {
    module_.repackTables();
    initial_size_ = module_.size();
    return IdRemap::identity();  // nothing to reclaim
  }

  const std::vector<ObjId> order = topologicalOrder(module_);
  const int64_t num_ordered = std::ssize(order);
  if (!ids_stay && num_live == size
      && order.size() == static_cast<size_t>(size)) {
    ids_stay = true;
    for (size_t i = 0; i < order.size(); ++i) {
      if (order[i].value() != static_cast<ObjIndex>(i)) {
        ids_stay = false;
        break;
      }
    }
  }

  std::vector<ObjId> map(size);
  for (int64_t i = 0; i < num_ordered; ++i) {
    map[order[i].value()] = ObjId(static_cast<ObjIndex>(i));
  }

  rebuildCompactedStorage(order, map, used_slots);
  remapBitRanges(map);
  auto old_of_new
      = [&](ObjIndex new_idx) -> ObjIndex { return order[new_idx].value(); };
  auto new_of_old = [&](ObjIndex old_idx) -> std::optional<ObjIndex> {
    if (old_idx >= size || !map[old_idx].isValid()) {
      return std::nullopt;
    }
    return map[old_idx].value();
  };
  module_.net_names_.remap(order.size(), old_of_new, new_of_old);
  module_.inst_names_.remap(order.size(), old_of_new, new_of_old);
  module_.obj_locs_.remap(order.size(), old_of_new, new_of_old);
  for (ObjId& id : module_.inputs_) {
    id = id.value() < size ? map[id.value()] : ObjId();
  }
  for (ObjId& id : module_.outputs_) {
    id = id.value() < size ? map[id.value()] : ObjId();
  }
  remapTriTables(map);

  resetCachesAfterCompact();
  touch();
  IdRemap result = ids_stay ? IdRemap::identity() : IdRemap(std::move(map));
  if (!ids_stay && observer_ != nullptr) {
    observer_->onRemap(result);
  }
  return result;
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

void Editor::buildFanouts()
{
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

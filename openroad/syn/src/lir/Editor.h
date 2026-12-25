// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// In-place edits of one Module (to rebuild a whole module, use ModuleBuilder).
// An Editor needs exclusive access to its module. In addition, adding new
// pooled constants requires a Design write scope. Every edit bumps
// Module::revision(); isOrdered() is cleared when a fanin comes to point to an
// equal or larger id.
//
// Edit modes:
//   - kIncremental (default): replace() rewrites readers immediately; fanout
//     queries build and maintain per-object lists on first use.
//   - kBulk: replace() records a redirect and marks non-Pi `from` dead.
//     Recorded redirects are later applied by applyRedirects(), sweep(),
//     compact(), commit(), or ~Editor(). Use resolve() to look through
//     pending redirects. Fanout queries, getOrAddFan(), transferFanouts(), and
//     remove() are disallowed in kBulk. kBulk replace() supports plain
//     value-producing ops, non-pin kFans, and Op::kPi (use kIncremental to
//     replace kFan owners or state outputs, or dissolveLoopPair() for loop
//     pairs; Op::kPo, state inputs, and Liberty pins cannot be replaced).
//
// Preconditions (asserted): valid object ids, live targets and replacements,
// matching widths on rewiring/loop/fan operations (replace(),
// transferFanouts(), addLoopIn(), getOrAddFan()), no direct self-reads on
// replace()/transferFanouts()/dissolveLoopPair(), and structural identity.
// Full op-specific arity, liveness, and width checks run in checkWellFormed().
//
// Multi-output ops (kInst, kCell, kRegOut) represent secondary outputs as
// Op::kFan objects whose sole fanin is their owner. Create kFans only via
// getOrAddFan(); no edit may change a kFan's owner (fanin 0) or output index
// (setData()), a state pair link, or an instance's module (use
// setInstModule()). Replacing or removing an owner moves or removes its kFans
// together. An unread optional kFan (instance or generic-register output) may
// be removed individually, whereas a Liberty pin kFan lives and dies with its
// cell.
//
// Edits can fail due to resource exhaustion (ResourceExhausted), being blocked
// by object attributes, ConstPool being read-only, or an invalid RegClassId
// (FailedPrecondition). A failed edit leaves the module unchanged. After the
// first failed edit (ok(), status()), all later edits are no-ops,
// object-creating calls return an invalid id, sweep() returns 0, compact()
// returns an identity IdRemap, and commit() returns the error. (reserve() and
// setInstModule() return errors directly without entering this error state.)
// Per-method ObjAttributes preconditions are documented on each mutator;
// attributes are never dropped silently (clear with setObjAttributes(id, {})).

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <vector>

#include "absl/status/status.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/SourceLoc.h"

namespace syn::lir {

class ConstPool;

enum class EditMode : uint8_t
{
  kIncremental,  // immediate replace, fanout queries available
  kBulk,         // deferred replace (redirects), no fanout queries
};

class Editor
{
 public:
  // A fanout of an object: fanin `index` of `object` reads it.
  struct Fanout
  {
    ObjId object;
    int index = 0;
  };

  // Construction and edit mode.
  explicit Editor(Module& module, EditMode mode = EditMode::kIncremental);
  // Applies pending redirects (kBulk), also after a refusal (see above).
  ~Editor();
  Editor(const Editor&) = delete;
  Editor& operator=(const Editor&) = delete;
  const Module& module() const { return module_; }
  EditMode mode() const { return mode_; }

  // Adding objects.
  // Reserves memory for `objects` more objects and `fanin_slots` more fanin
  // slots. Returns ResourceExhausted if they do not fit in the module; this
  // is not a refusal and edits nothing.
  absl::Status reserve(int64_t objects, int64_t fanin_slots);
  // Adds an object. Fanins must already exist and satisfy canAddReader()
  // (refuses adding a reader to a frozen_locked net). Takes the same ops as
  // ModuleBuilder::add(), except kFan (use getOrAddFan()). After adding a
  // kCell, call getOrAddFan() for each output >= 1.
  ObjId add(Op op, int width, std::span<const ObjId> fanins, uint32_t data = 0);
  ObjId add(Op op,
            int width,
            std::initializer_list<ObjId> fanins,
            uint32_t data = 0);
  ObjId addConst(int width, uint32_t bits, uint32_t x_mask = 0);
  ObjId addConst(ConstView value, ConstPool& pool);
  // As in ModuleBuilder: the output first (its pair link unset), then the
  // input once its pins exist. Every pin must satisfy canAddReader().
  ObjId addRegisterOut(int width, RegClassId reg_class);
  ObjId addRegisterIn(ObjId reg_out, std::span<const ObjId> pins);
  ObjId addRegisterIn(ObjId reg_out, std::initializer_list<ObjId> pins);
  // A loop pair (a wire cut in two): add the output first, then the input
  // with the wire's driver (same width, must satisfy canAddReader()). The
  // driver may read the output.
  ObjId addLoopOut(int width);
  ObjId addLoopIn(ObjId loop_out, ObjId driver);
  // Returns the kFan of output `output` of `owner` (kInst, kCell or RegOut),
  // creating it if missing; an existing one must have `width` bits. For a
  // generic register, `output` must be QN or scan-out. kIncremental only.
  ObjId getOrAddFan(ObjId owner, int output, int width);

  // Fanout queries (kIncremental only).
  bool hasFanouts(ObjId id);
  int64_t numFanouts(ObjId id);
  std::vector<Fanout> fanouts(ObjId id);
  // Calls fn(Fanout) for every fanout of `id`, without allocating. The
  // fanouts must not change during the walk.
  template <typename F>
  void forEachFanout(ObjId id, F&& fn);

  // Rewiring: moving readers, replacing objects and redirects.
  // Moves every reader of `from` to `to` (same width) and returns how many
  // moved. For a kCell or kRegOut, only readers of output 0 move; not for a
  // kInst. `from` stays alive; no metadata moves. `to` must not depend on
  // `from`. Requires canMoveReadersOff() on `from` and (if `from` has readers)
  // canAddReader() on `to`.
  int64_t transferFanouts(ObjId from, ObjId to);
  // Moves every reader of `from` to `to` (same width, `to` independent of
  // `from`), passes net name and source location through inheritMetadata(),
  // and removes non-Pi `from`. For a kFan owner, each kFan k moves to
  // getOrAddFan(to, k). In kBulk, records a deferred redirect instead and
  // conservatively requires canAddReader() on `to` even when `from` is unread
  // (use kIncremental for fanout-aware replacement, or sweep() to remove
  // unread objects). Preconditions: `from` must be removable (or
  // canMoveReadersOff() if Pi), and `to` (plus each target kFan) needs
  // canAddReader() whenever readers move (unconditionally on `to` in kBulk).
  void replace(ObjId from, ObjId to);
  // Gives `from`'s net name and source location to `to` if `to` has none
  // and can take a net name (takesNetName()); else they are dropped. Never
  // adds objects. Attributes do not move.
  void inheritMetadata(ObjId from, ObjId to);
  // The object that finally replaces `id` through redirects, or `id`.
  ObjId resolve(ObjId id);
  // Applies pending redirects to every fanin. No-op after a refusal.
  void applyRedirects();
  // Replaces loop pair `loop_out` (with its kLoopIn) by a wire: its readers
  // read the kLoopIn's driver, which must not depend on `loop_out`, and both
  // objects die. Name and location follow through inheritMetadata(). kBulk
  // records a redirect, as replace() does. Requires canRemove() on both
  // `loop_out` and `loop_in`, and no frozen_locked fanin on `loop_in`.
  void dissolveLoopPair(ObjId loop_out);

  // Changing fanins, data and instance modules.
  // Sets one fanin. Not for a state output or fanin 0 of a kFan. Requires
  // canRestructure() on `id` (and paired kRegOut for kRegIn), plus — when the
  // driver changes — canMoveReadersOff() on the old driver and canAddReader()
  // on the new driver.
  void setFanin(ObjId id, int index, ObjId driver);
  // Replaces all fanins of `id` (not a kConst, a state output, or a kFan).
  // Requires canRestructure() on `id` (and paired kRegOut for kRegIn),
  // preserves use counts of drivers that forbid losing readers
  // (canMoveReadersOff()), and forbids increasing use counts of drivers that
  // forbid new readers (canAddReader()).
  void setFanins(ObjId id, std::span<const ObjId> fanins);
  void setFanins(ObjId id, std::initializer_list<ObjId> fanins);
  // Low-level setter for the data field (slice lsb, LibCellId, RegClassId,
  // ...). Not for kConst, ports, state inputs, loop outputs, kFan, or kInst
  // (use setInstModule()). Requires canResize() for a kCell or kRegOut
  // master, else canRestructure(). Intentionally does not validate master/pin
  // compatibility on kCell or kRegOut so multi-step edits (e.g. mapping or
  // adding pins alongside setFanins()/getOrAddFan()) can update them in place;
  // checkWellFormed() validates the final state at commit().
  void setData(ObjId id, uint32_t data);
  // Retargets kInst `inst` to module `child`, which must exist and match its
  // port widths (and port names if `inst` has a boundary restriction), and
  // requires canRestructure() on `inst`. Fails without editing and without
  // setting the sticky error state. The caller keeps the hierarchy acyclic.
  absl::Status setInstModule(const Design& design, ObjId inst, ModId child);

  // Names, attributes and source locations.
  // Names an object. On a Pi or Po this renames the port, and the name must
  // be valid. Changing or clearing an existing name requires canRenameInst()
  // on `id`, plus canRenameNet() when Module::nameIsNetName(id) is true.
  void setName(ObjId id, NameId name);
  // Replaces the attributes of live object `id`; ObjAttributes{} clears them.
  void setObjAttributes(ObjId id, ObjAttributes attrs);
  // Sets the module's own source location (SourceLoc{} clears it).
  void setModuleSourceLoc(SourceLoc loc);
  // Sets the source location of live object `id` (SourceLoc{} clears it).
  void setObjSourceLoc(ObjId id, SourceLoc loc);

  // Removal and compaction.
  // Marks an unread object dead, with its state input or its kFans (which
  // must be unread). Not for Pi, Po, state inputs, or Liberty pins. Requires
  // canRemove() on `id`, its kFans, and its paired state input, and no
  // frozen_locked fanins on non-kFan removed objects.
  void remove(ObjId id);
  // Removes every object that no Po or Inst depends on, including dead
  // register loops. Keeps Pis, objects with attributes, non-kFan readers of
  // frozen_locked nets, and the pins of live cells. Returns the number of
  // objects removed.
  int64_t sweep();
  // Reclaims dead objects and arena holes and renumbers live objects in
  // topological order (topologicalOrder(): ports and state keep their
  // order). Returns the old-to-new id map (dead objects map to an invalid
  // id), or IdRemap::identity() if no id changed; translate ids held
  // elsewhere through it.
  IdRemap compact();

  // Status and commit.
  // False once an edit was refused; status() is the first refusal, or OK.
  bool ok() const { return error_.ok(); }
  const absl::Status& status() const { return error_; }
  // Ends the edit: applies pending redirects and returns the first refusal,
  // else the checkWellFormed result if check_well_formed is set, else OK.
  absl::Status commit(const Design& design);

 private:
  static constexpr ObjIndex kNone = ObjId::kInvalidValue;

  // Fanout lists threaded through the fanin arena: fanin slot s of U, which
  // reads D, is a node of D's list (head[d], next[s]; owner[s] = U), so a
  // fanout needs no allocation. Holes left by setFanins have owner kNone.
  struct FanoutLists
  {
    std::vector<ObjIndex> head;   // by object: first slot of its list
    std::vector<ObjIndex> next;   // by slot: next slot of the same list
    std::vector<ObjIndex> prev;   // by slot: previous slot (O(1) unlink)
    std::vector<ObjIndex> owner;  // by slot: the object owning the fanin
  };

  ObjRecord& record(ObjId id) { return module_.objs_[id.value()]; }
  ObjIndex firstSlot(ObjId id) const;
  ObjId finishAdd(ObjId id);     // fanout and revision upkeep after append
  ObjId resolveChain(ObjId id);  // resolve(), with path compression
  void redirect(ObjId from, ObjId to);  // kBulk replace()
  void applyPendingRedirects();         // applyRedirects(), even if !ok()
  void touch() { ++module_.revision_; }
  void clearOrderedIfForward(ObjId user, ObjId driver);
  // Records `status` as the refusal unless one is recorded already.
  void fail(absl::Status status);
  // Refuses (ResourceExhausted) unless `objects` more objects and
  // `fanin_slots` more fanin slots fit in the module.
  bool checkRoom(size_t objects, size_t fanin_slots);
  // The capacity error for a full module or fanin arena.
  absl::Status fullError(const char* what) const;
  // Refuses (FailedPrecondition) unless `allowed`: `id`'s attributes forbid
  // `what`. Returns `allowed`.
  bool checkAttrs(bool allowed, ObjId id, const char* what);
  // Checks Module::canRestructure(id) (bridging kRegIn to its paired kRegOut).
  bool checkCanRestructure(ObjId id, const char* what);
  // Checks canMoveReadersOff() on resolved `driver`.
  bool checkCanRemoveReader(ObjId driver, const char* what);
  // Checks canAddReader() on resolved `driver`.
  bool checkCanAddReader(ObjId driver, const char* what);
  // Checks canAddReader() on every resolved fanin.
  bool checkCanAddReaders(std::span<const ObjId> fanins, const char* what);
  // First frozen_locked fanin of non-kFan `id`, or invalid if none.
  ObjId frozenFaninOf(ObjId id);
  // kIncremental: true if `id` has a live non-kFan reader other than
  // `dying_reader`.
  bool hasNonFanFanouts(ObjId id, ObjId dying_reader = ObjId());
  // Attribute checks for replacing the fanins of `id` by `fanins`.
  bool checkRewire(ObjId id, std::span<const ObjId> fanins);
  // Attribute checks for removing `id` with its kFans `fans` and its state
  // input `state_in` (invalid if none), as remove() does.
  bool checkRemovable(ObjId id,
                      std::span<const ObjId> fans,
                      ObjId state_in,
                      const char* what);
  // The state input paired with state output `id`, or an invalid id.
  ObjId pairedStateIn(ObjId id) const;

  // FanoutLists upkeep.
  void ensureFanouts();  // builds the lists if they are not built yet
  void dropFanouts();
  void growFanoutLists();  // sizes the lists after objects or slots grew
  // Adds fanin slot `slot` of `owner` to its driver's list, or removes it.
  void linkFanout(ObjIndex slot, ObjId owner);
  void unlinkFanout(ObjIndex slot);
  // linkFanout / unlinkFanout for every fanin slot of `id`.
  void linkFaninsOf(ObjId id);
  void unlinkFaninsOf(ObjId id);
  void markDead(ObjId id);
  // True for a Liberty cell (kCell, mapped RegOut): its kFans are pins.
  bool hasPinFans(ObjId id) const;
  // True for kFan `fan` of a live Liberty cell: a pin.
  bool isPinFan(ObjId fan) const;
  // A new kFan of output `output` of `owner` (getOrAddFan() without the
  // lookup).
  ObjId newFan(ObjId owner, int output, int width);
  // replace(): the readers of each read kFan of owner `from` move to `to`'s
  // kFan of the same output (created if missing). Returns false, having
  // changed nothing, if the missing kFans do not fit (a refusal).
  bool moveFanReaders(ObjId from, ObjId to);
  // The live kFans reading `owner` (fanout walk).
  std::vector<ObjId> fansOf(ObjId owner);

  Module& module_;
  const EditMode mode_;
  bool fanouts_built_ = false;
  FanoutLists fanouts_;
  // kBulk: by object, the object replacing it (invalid: none). Empty when
  // no redirect is pending.
  std::vector<ObjId> redirects_;
  // The first refused edit (see the header); OK while none was refused.
  absl::Status error_;
};

// Inline definitions.

inline ObjId Editor::add(Op op,
                         int width,
                         std::initializer_list<ObjId> fanins,
                         uint32_t data)
{
  return add(op, width, std::span(fanins.begin(), fanins.size()), data);
}

inline ObjId Editor::addRegisterIn(ObjId reg_out,
                                   std::initializer_list<ObjId> pins)
{
  return addRegisterIn(reg_out, std::span(pins.begin(), pins.size()));
}

template <typename F>
inline void Editor::forEachFanout(ObjId id, F&& fn)
{
  assert(module_.isValid(id));
  ensureFanouts();
  for (ObjIndex slot = fanouts_.head[id.value()]; slot != kNone;
       slot = fanouts_.next[slot]) {
    const ObjId object(fanouts_.owner[slot]);
    fn(Fanout{
        .object = object,
        .index = static_cast<int>(slot - firstSlot(object)),
    });
  }
}

inline ObjId Editor::resolve(ObjId id)
{
  if (redirects_.empty() || id.value() >= redirects_.size()
      || !redirects_[id.value()].isValid()) {
    return id;
  }
  return resolveChain(id);
}

inline void Editor::setFanins(ObjId id, std::initializer_list<ObjId> fanins)
{
  setFanins(id, std::span(fanins.begin(), fanins.size()));
}

inline ObjIndex Editor::firstSlot(ObjId id) const
{
  return Module::firstFaninSlot(module_.objs_[id.value()]);
}

}  // namespace syn::lir

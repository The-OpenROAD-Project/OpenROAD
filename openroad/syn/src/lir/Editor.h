// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// In-place edits of one Module (to rebuild a whole module, use ModuleBuilder).
// An Editor needs exclusive access to its module. In addition, adding new
// pooled constants requires a Design write scope. Every edit bumps
// Module::revision(); isOrdered() is cleared when a fanin comes to point to an
// equal or larger id. An optional ModuleEditObserver receives rename, alias,
// replace, remove, and compact remap events.
//
// Edit modes:
//   - kIncremental (default): replace() rewrites readers immediately; fanout
//     queries build and maintain per-object lists on first use.
//   - kBulk: replace() records a redirect and marks non-Pi `from` dead.
//     Recorded redirects are later applied by applyRedirects(),
//     lockFrozenNets(), sweep(), compact(), commit(), or ~Editor(). Use
//     resolve() to look through pending redirects. Until they are applied, a
//     replaced id passed as a fanin (including a kPi, which stays live) means
//     its replacement: call applyRedirects() before using the original kPi
//     again. A kTriNet passed to addTriDrive() or addTriPin() must be live.
//     Fanout queries, getOrAddFan(), transferFanouts(), and remove() are
//     disallowed.
//     kBulk replace() supports plain value-producing ops, non-pin kFans, and
//     Op::kPi (use kIncremental to replace kFan owners or state outputs, or
//     dissolveLoopPair() for loop pairs; Op::kPo, Op::kTriDrive, state
//     inputs, and Liberty pins cannot be replaced).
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
// by object attributes, closing an undriven kLoopOut/kLoopIn loop-pair cycle
// (even without attributes), ConstPool or NameInterner being read-only, or an
// invalid RegClassId (FailedPrecondition). A failed edit leaves the module
// unchanged. After the first failed edit (ok(), status()), all later edits are
// no-ops, object-creating calls return an invalid id, sweep() returns 0,
// compact() returns an identity IdRemap, and commit() returns the error.
// (reserve() and setInstModule() return errors directly without entering this
// error state.) Each mutator lists what it requires. An edit that breaks this
// is refused, unless it breaks one of the asserted preconditions above. To
// allow an edit that attributes forbid, clear them with
// setObjAttributes(id, {}). keep_hierarchy and boundary restrictions forbid no
// removal: they disappear with their kInst. See doc/LirDataModel.md (Editing
// Rules) for the shared editing, protection, and alias-naming rules.

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleEditObserver.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/TriTypes.h"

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

  // Construction, edit mode, and observer -------------------------------------

  // Pass `design` if edits may change names. Without it, the instance name that
  // a kRegOut derives from its net name is unknown: setNetName() refuses to
  // rename such a register, setInstName() refuses to give a locked one that
  // name, and onAliasDropped() can report a dropped name that equals it.
  explicit Editor(Module& module,
                  EditMode mode = EditMode::kIncremental,
                  ModuleEditObserver* observer = nullptr);
  explicit Editor(Design& design,
                  Module& module,
                  EditMode mode = EditMode::kIncremental,
                  ModuleEditObserver* observer = nullptr);

  // Applies pending redirects (kBulk), even if an edit was refused before.
  ~Editor();
  Editor(const Editor&) = delete;
  Editor& operator=(const Editor&) = delete;
  const Module& module() const { return module_; }
  EditMode mode() const { return mode_; }
  ModuleEditObserver* observer() const { return observer_; }
  void setObserver(ModuleEditObserver* observer) { observer_ = observer; }

  // Adding objects ------------------------------------------------------------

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

  // A loop pair (a wire cut in two): add the output first, then the input with
  // the wire's driver. The driver may read the output through logic, but not
  // through loop pairs alone, which would leave the wire undriven.
  // Requires: the same width, and canAddReader() on `driver`.
  ObjId addLoopOut(int width);
  ObjId addLoopIn(ObjId loop_out, ObjId driver);

  // Tri-state net, conditional driver, and child instance pin attachments.
  // addTriDrive() requires canAddReader() on `enable`, `data`, and `tri_net`.
  ObjId addTriNet(int width, TriNetKind kind = TriNetKind::kTri);
  ObjId addTriDrive(ObjId tri_net, ObjId enable, ObjId data);

  // Inserts a TriPin into module.triPins() in canonical (owner, pin, pin_lsb)
  // order. Requires canRestructure() on `owner` (live kInst) and canAddReader()
  // on `tri_net` (live kTriNet).
  void addTriPin(ObjId owner,
                 int pin,
                 ObjId tri_net,
                 int net_lsb,
                 int pin_lsb,
                 int width);

  // Full-width attachment (`net_lsb = 0, pin_lsb = 0, width = width(tri_net)`).
  void addTriPin(ObjId owner, int pin, ObjId tri_net);

  // Removes an exact TriPin entry if present, returning true if removed.
  // Invalidates any `module.triPins()` / `triPinsOf()` spans. Requires
  // canRestructure() on `pin.owner` and canMoveReadersOff() on `pin.net`.
  bool removeTriPin(const TriPin& pin);

  // Removes all TriPins owned by `owner`, returning how many were removed.
  // Invalidates any `module.triPins()` / `triPinsOf()` spans. Requires
  // canRestructure() on `owner` and canMoveReadersOff() on every attached net,
  // unless `owner` has no TriPins.
  int64_t removeTriPinsOf(ObjId owner);

  // Returns the kFan of output `output` of `owner` (kInst, kCell or RegOut),
  // creating it if missing; an existing one must have `width` bits. For a
  // generic register, `output` must be QN or scan-out. kIncremental only.
  ObjId getOrAddFan(ObjId owner, int output, int width);

  // Fanout queries (kIncremental only) ----------------------------------------

  bool hasFanouts(ObjId id);
  int64_t numFanouts(ObjId id);
  std::vector<Fanout> fanouts(ObjId id);

  // Calls fn(Fanout) for every fanout of `id`, without allocating. The
  // fanouts must not change during the walk.
  template <typename F>
  void forEachFanout(ObjId id, F&& fn);

  // True if `reader` (or its paired kRegOut for kRegIn) carries dont_touch.
  bool isReaderPinProtected(ObjId reader) const;

  // True if the readers of `id` may move to another net: canMoveReadersOff()
  // holds on `id` and on its driver through loop pairs, and no reader, also
  // behind loop pairs, is isReaderPinProtected(). Works in both modes.
  bool readersMovable(ObjId id);

  // Dry-run precondition queries sharing the exact validators of
  // transferFanouts(), replace(), and setFanin(). Return false without setting
  // the sticky error state if the edit would be refused (or if !ok()).
  bool canTransferFanouts(ObjId from, ObjId to);
  bool canReplace(ObjId from, ObjId to);
  bool canSetFanin(ObjId id, int index, ObjId driver);

  // Rewiring: moving readers, replacing objects and redirects -----------------
  //
  // A pin can move to another net if canMoveReadersOff() holds on the old net,
  // canAddReader() holds on the new one, and the pin is not on a dont_touch
  // instance. If the pin of a kLoopIn moves, the readers of its kLoopOut move
  // too, so the same must hold for them. A loop pair is on the net of its
  // driver, so a pin can always move between the two.

  // Moves every reader of `from` to `to` and returns how many moved. `from`
  // stays alive and no metadata moves. For a kCell or kRegOut, only readers of
  // output 0 move. Not for a kInst.
  // Requires: the pins can move. Without readers, only a path from `to` to
  // `from` through loop pairs alone is refused; the caller makes sure that `to`
  // does not depend on `from` in another way.
  int64_t transferFanouts(ObjId from, ObjId to);

  // Moves the readers of `from` to `to`, offers `to` its name and location
  // (migrateNetMetadata()), and removes `from`; a kPi stays. A read kFan of
  // `from` is replaced by the kFan of `to` for the same output, which is added
  // if missing. In kBulk, the readers move later, when redirects are applied.
  // See the banner for what cannot be replaced.
  // Requires:
  //   - What remove() requires on `from`, except that it may be read. Not for a
  //     kPi, which stays.
  //   - `to` does not reach `from` through loop pairs alone.
  //   - The pins of `from` and of its kFans can move. In kIncremental, `to` may
  //     also take over the net from a dont_touch reader (Editing Rules,
  //     "`dont_touch` pins").
  //   - In kBulk, the same as if `from` had a reader. `from` is not replaced
  //     yet, and resolve(to) != from.
  void replace(ObjId from, ObjId to);

  // Offers the name of `from`, with its bit range if the widths match, and its
  // source location to `to`. `to` keeps a name or location it already has. A
  // port, kInst, kConst, kUndriven, kLoopOut, kTriNet, kTriDrive, or state
  // input takes neither, and a kRegOut takes them only from another kRegOut. A
  // protected net takes no name (Editing Rules, "Aliases"). A kPi offers only
  // its location. Between two kRegOuts, also offers the explicit instance name,
  // which `to` takes only if it has no instance name and no net name. Tells the
  // observer about names taken and dropped. Adds no object and moves no
  // attributes.
  void migrateNetMetadata(ObjId from, ObjId to);

  // The object that finally replaces `id` through redirects, or `id`.
  ObjId resolve(ObjId id);

  // Applies pending redirects to every fanin. No-op after a refusal.
  void applyRedirects();

  // Turns a loop pair back into a wire: the readers of `loop_out` read the
  // driver of its kLoopIn, which is offered the name and location of `loop_out`
  // (migrateNetMetadata()), and both halves die. In kBulk, the readers move
  // later, when redirects are applied.
  // Requires: the attributes of the pair match the net protection of the driver
  // (isValidLoopPairAttrs()). In a well-formed module they always do. Locked
  // nets and dont_touch readers do not forbid this edit, because the pair is on
  // the net of its driver. The caller makes sure that the driver does not
  // depend on `loop_out`; only a path through loop pairs alone is refused.
  void dissolveLoopPair(ObjId loop_out);

  // Changing fanins, data and instance modules --------------------------------

  // Sets fanin `index` of `id`. Not for a state output or fanin 0 of a kFan.
  // Requires: canRestructure() on `id` (for a kRegIn, also on its kRegOut). The
  // pin can move (see "Rewiring"). For a kLoopIn, `driver` must not reach its
  // kLoopOut through loop pairs alone.
  void setFanin(ObjId id, int index, ObjId driver);

  // Replaces all fanins of `id`; a kLoopIn takes exactly one. Not for a kConst,
  // state output, or kFan.
  // Requires: as setFanin(), counted over all fanins: a net whose readers may
  // not move loses no use, and a frozen_locked one gains none. Fixed-pin ops
  // (kCell, kInst, kLut, mapped kRegIn) also keep a frozen_locked fanin on its
  // pin, so when mapping a generic register, call this on its kRegIn before
  // setData() on its kRegOut.
  void setFanins(ObjId id, std::span<const ObjId> fanins);
  void setFanins(ObjId id, std::initializer_list<ObjId> fanins);

  // Sets the data field (slice lsb, LibCellId, RegClassId, ...). Not for a
  // kConst, port, state input, kLoopOut, kFan, kTriDrive, or kInst (use
  // setInstModule()). A new library cell or register class is not checked
  // against the pins, so that several edits can change both; checkWellFormed()
  // checks the result. To map a generic register, call setFanins() first (see
  // there).
  // Requires: canResize() for a kCell or kRegOut, else canRestructure(). A
  // kTriNet must also have no net protection, because its kind changes the
  // value of the net.
  void setData(ObjId id, uint32_t data);

  // Retargets kInst `inst` to module `child`, which must exist and match its
  // port widths and tri-port directions (plus port names if `inst` has a
  // boundary restriction), and requires canRestructure() on `inst`. Fails
  // without editing or setting the sticky error state. The caller keeps the
  // hierarchy acyclic.
  absl::Status setInstModule(const Design& design, ObjId inst, ModId child);

  // Names, bit ranges, frozen-net locking, attributes and source locations ----

  // Sets the net name and bit range of `id` (width > 0) as one value: without a
  // range, the net has none. On a kPi or kPo, renames the port; a TriPort keeps
  // its own name. A range needs a name, and so does a kPi or kPo. Setting the
  // same value does nothing. The name of a kLoopOut is only an alias: the net
  // has the name of its driver.
  // A kRegOut that has a net name but no instance name first gets the instance
  // name derived from the old net name and range, so that it does not change.
  // This is refused without a Design, or if the Design cannot provide the name.
  // checkWellFormed() checks that it is unique.
  // Requires: canRenameNet(), if `id` already has a name.
  void setNetName(ObjId id,
                  NameId name,
                  std::optional<BitRange> range = std::nullopt);

  // Sets (or clears, if invalid) the explicit instance name of an
  // isInstanceOp(op) object. When !canRenameInst(), refuses to:
  //   - change or clear an existing explicit instance name;
  //   - name a kRegOut with a netName() unless `name` equals its inferred
  //     instance name (requires constructing Editor with a Design).
  void setInstName(ObjId id, NameId name);

  // Locks the fanout of frozen nets. Applies pending redirects, sets
  // frozen_locked on every frozen driver except a kBuf (net legalization must
  // replace it first), copies it across loop pairs, and sets pins_frozen on the
  // readers. Returns how many readers newly got pins_frozen. Calling it again
  // changes nothing.
  int64_t lockFrozenNets();

  // Replaces the attributes of live object `id`; ObjAttributes{} clears them.
  // Unchecked: does not validate placement, propagate frozen_locked across loop
  // pairs, or stamp pins_frozen (use lockFrozenNets(); checkWellFormed()
  // verifies placement).
  void setObjAttributes(ObjId id, ObjAttributes attrs);

  // Sets the module's own source location (SourceLoc{} clears it).
  void setModuleSourceLoc(SourceLoc loc);

  // Sets the source location of live object `id` (SourceLoc{} clears it).
  void setObjSourceLoc(ObjId id, SourceLoc loc);

  // Removal and compaction ----------------------------------------------------

  // Removes `id` with its state input or its kFans. Nothing else may read them.
  // Not for a port, state input, or Liberty pin.
  // Requires: canRemove() on all of them, and no frozen_locked fanin (the owner
  // of a kFan does not count). For a kTriDrive, canAddReader() on its kTriNet,
  // as in addTriDrive(). A kInst must have no TriPins, and a kTriNet no
  // TriPort, TriPin, or kTriDrive.
  void remove(ObjId id);

  // Removes every object that no Po, Inst, TriPort, TriPin, or kTriDrive
  // depends on, including dead register loops. Keeps Pis, objects with
  // attributes, non-kFan readers of frozen_locked nets, and the Liberty pins
  // of live cells. Returns the number of objects removed.
  int64_t sweep();

  // Reclaims dead objects and arena holes and renumbers live objects in
  // topological order (topologicalOrder(): ports and state keep their
  // order), as far as combinational cycles allow. Returns the old-to-new id map
  // (dead objects map to an invalid id), or IdRemap::identity() if no id
  // changed; translate ids held elsewhere through it. Resets the fresh-object
  // baseline for replace().
  IdRemap compact();

  // Status and commit ---------------------------------------------------------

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

  // For EditMode::kBulk: the drivers that a dont_touch pin reads, directly or
  // through loop pairs, each with its reader of the lowest id. Built when first
  // needed. replace() and dissolveLoopPair() do not change it, because they
  // move no dont_touch pin to another net.
  class BulkReaderCache
  {
   public:
    ObjId firstProtectedReader(Editor& editor, ObjId from);
    void onReaderChanged(Editor& editor, ObjId reader);
    void invalidate() { valid_ = false; }

   private:
    void rebuild(Editor& editor);

    bool valid_ = false;
    absl::flat_hash_map<ObjIndex, ObjId> reader_by_driver_;
  };

  // Pins that read `from` come to read `to`, or no net if `to` is invalid.
  struct PinMove
  {
    ObjId from;
    ObjId to;
    // The object whose pin moves, or invalid if all readers of `from` move.
    ObjId reader = ObjId();
    ObjId dying_reader = ObjId();  // reads `from`, but dies with it
    // `from` dies, so `to` may take the place of its net.
    bool takeover = false;
  };

  // The readers of kFan `from` move to kFan `to`.
  struct FanMove
  {
    ObjId from;
    ObjId to;  // invalid: to be added
  };

  // What replace() is going to do.
  struct ReplacePlan
  {
    ObjId state_in = ObjId();      // dies with `from`
    std::vector<ObjId> fans = {};  // die with `from`
    std::vector<FanMove> fan_moves = {};
  };

  enum class CheckMode : uint8_t
  {
    kDryRun = 0,
    kEnforce = 1,
  };

  // Objects and redirects -----------------------------------------------------

  ObjRecord& record(ObjId id) { return module_.objs_[id.value()]; }
  ObjIndex firstSlot(ObjId id) const;
  ObjId finishAdd(ObjId id);     // fanout and revision upkeep after append
  ObjId resolveChain(ObjId id);  // resolve(), with path compression

  // Resolves pending kBulk redirects if `id` is valid; returns `id` otherwise.
  ObjId resolveIfValid(ObjId id);
  void redirect(ObjId from, ObjId to);  // records a kBulk redirect
  void applyPendingRedirects();         // applyRedirects(), even if !ok()
  void touch() { ++module_.revision_; }
  void clearOrderedIfForward(ObjId user, ObjId driver);

  // Refusals ------------------------------------------------------------------

  // Records `status` as the refusal unless one is recorded already.
  void fail(absl::Status status);

  // Refuses (ResourceExhausted) unless `objects` more objects and
  // `fanin_slots` more fanin slots fit in the module.
  bool checkRoom(size_t objects,
                 size_t fanin_slots,
                 CheckMode mode = CheckMode::kEnforce);

  // The capacity error for a full module or fanin arena.
  absl::Status fullError(const char* what) const;

  // Refuses (FailedPrecondition) because `id`'s attributes forbid `what`.
  void refuse(ObjId id, std::string_view what);

  // Refuses (FailedPrecondition) if `forbidden`: `id`'s attributes forbid
  // `what`. Returns `forbidden`.
  bool refuseIf(bool forbidden,
                ObjId id,
                std::string_view what,
                CheckMode mode = CheckMode::kEnforce);

  // Nets and their readers ----------------------------------------------------

  // The object driving `id` through pending redirects and loop pairs (not
  // through kBuf), or `stop_at` if that comes first. Invalid on a broken pair
  // or undriven loop-pair cycle.
  ObjId netDriver(ObjId id, ObjId stop_at = ObjId());

  // The net protection of the net of `id`.
  ObjAttributes netProtection(ObjId id);

  // True (with refusal in kEnforce) if `to` reaches `from` through loop pairs
  // alone. Moving the readers of `from` to `to` would then close an undriven
  // loop-pair cycle.
  bool closesLoopPairCycle(ObjId to,
                           ObjId from,
                           const char* what,
                           CheckMode mode);

  // The part of closesLoopPairCycle() that follows the loop pairs.
  bool failIfLoopPairCycle(ObjId to,
                           ObjId from,
                           const char* what,
                           CheckMode mode);

  // The first frozen_locked net that `id` reads or, as a kTriDrive, drives; or
  // an invalid id. The link of a kFan to its owner does not count.
  ObjId frozenFaninOf(ObjId id);

  // A reader of `from`, directly or through loop pairs, whose pins are
  // protected by dont_touch, or an invalid id.
  ObjId firstProtectedReader(ObjId from);

  // True if a live object other than `dying_reader` and the kFans reads `id`.
  // kBulk has no fanout lists, so the answer there is always true.
  bool hasReaders(ObjId id, ObjId dying_reader = ObjId());

  // True if `id` is a new object that starts a net of its own: not a port, a
  // sink, a shared constant, a forwarded net, or a kFan of an older object. It
  // has no reader, net name, or net protection yet.
  bool startsNewNet(ObjId id);

  // Rules for the steps of an edit --------------------------------------------
  //
  // Every edit is made of these steps: pins move to another driver, pins are
  // added, or objects are removed. Each step has one function with all its
  // rules.

  // Checks canRestructure() on `id` (and on paired kRegOut when `id` is
  // kRegIn).
  bool checkCanRestructure(ObjId id,
                           const char* what,
                           CheckMode mode = CheckMode::kEnforce);

  // Pins move to another driver.
  bool checkPinMove(const PinMove& move, const char* what, CheckMode mode);

  // The part of checkPinMove() about attributes. `from` and `to` are those of
  // `move`, with redirects resolved. If all readers of an object get the new
  // driver, `source` is that object.
  bool checkProtectedPinMove(ObjId from,
                             ObjId to,
                             ObjId source,
                             const PinMove& move,
                             const char* what,
                             CheckMode mode);

  // All fanins of `id` change, and may be swapped. On an op with fixed pins, a
  // frozen_locked net also stays on its pin.
  bool checkSetFanins(ObjId id, std::span<const ObjId> fanins);

  // Each of `drivers` gets a new pin.
  bool checkCanAddReaders(std::span<const ObjId> drivers, const char* what);

  // Refuses to remove a kInst that has TriPins, or a kTriNet that something
  // uses.
  bool checkTriUnused(ObjId id, const char* what, CheckMode mode);

  // `id` is removed, with its kFans `fans` and its state input `state_in`
  // (invalid if none).
  bool checkDies(ObjId id,
                 std::span<const ObjId> fans,
                 ObjId state_in,
                 const char* what,
                 CheckMode mode);

  // Checks of whole edits -----------------------------------------------------

  // Checks setFanin(). For a kLoopIn, the readers of its kLoopOut move too.
  bool checkSetFanin(ObjId id,
                     ObjId old_driver,
                     ObjId new_driver,
                     CheckMode mode);

  // Checks transferFanouts(), and asserts its preconditions.
  bool checkTransferFanouts(ObjId from, ObjId to, CheckMode mode);

  // Quick answer for most replacements: a plain gate and its replacement have
  // no attributes, and no net or pin around the gate is locked. planReplace()
  // has the full rules, and debug builds check that it agrees.
  bool isPlainReplace(ObjId from, ObjId to);

  // Checks replace() and fills `plan`, before the first change. canReplace() is
  // the same with kDryRun, so the two cannot disagree.
  bool planReplace(ObjId from, ObjId to, ReplacePlan& plan, CheckMode mode);

  // The second half of planReplace(): the readers of the dying kFans move to
  // the kFans of `to` for the same outputs.
  bool planFanMoves(ObjId to, ReplacePlan& plan, CheckMode mode);

  // Helpers that make the edits -----------------------------------------------

  // Checks setFanin()/canSetFanin() preconditions and returns the arena slot.
  ObjIndex faninSlotChecked(ObjId id, int index, ObjId driver) const;

  // Writes `fanins` into `id`'s arena slots (in place or appended) and updates
  // fanout lists when built.
  void writeFaninSlots(ObjId id,
                       std::span<const ObjId> fanins,
                       bool fits_in_place);

  // Asserts replace()/canReplace() preconditions (resolving `to` in kBulk) and
  // returns the effective target.
  ObjId resolveReplaceTarget(ObjId from, ObjId to);

  // Marks `id`, its unread kFans `fans`, and `state_in` (if valid) dead after
  // checkDies() has already succeeded.
  void removeUnchecked(ObjId id, std::span<const ObjId> fans, ObjId state_in);

  // Rewires non-kFan readers of `from` to `to` after attribute checks have
  // already succeeded.
  int64_t moveNonFanReaders(ObjId from, ObjId to);

  // Formats `reg_out`'s derived inferred instance name for `q_name`, or
  // nullopt if unavailable (safe in kConcurrentWrite; no find()).
  std::optional<std::string> formatInferredRegInst(ObjId reg_out,
                                                   NameId q_name) const;

  // True if `candidate` equals `reg_out`'s derived inferred instance name.
  bool matchesInferredRegInstName(ObjId reg_out,
                                  NameId q_name,
                                  NameId candidate) const;

  // Materializes an inferred kRegOut's derived instance name before its Q net
  // name changes so the physical flop instance name stays stable.
  absl::StatusOr<NameId> materializeRegInstName(ObjId reg_out,
                                                NameId q_name,
                                                const char* what) const;

  // Offers `from`'s explicit instance name to `to`; true if it was taken.
  bool migrateRegInstName(ObjId from, ObjId to);

  // Rebuilds the objects, fanins, and attributes in `order`, and sets
  // isOrdered().
  void rebuildCompactedStorage(std::span<const ObjId> order,
                               std::span<const ObjId> old_to_new,
                               size_t used_slots);
  void remapBitRanges(std::span<const ObjId> old_to_new);
  void remapTriTables(std::span<const ObjId> old_to_new);
  void resetCachesAfterCompact();

  // The state input paired with state output `id`, or an invalid id.
  ObjId pairedStateIn(ObjId id) const;

  // FanoutLists upkeep --------------------------------------------------------

  void ensureFanouts();  // builds the lists if they are not built yet
  void buildFanouts();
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

  // The live kFans reading `owner` (fanout walk).
  std::vector<ObjId> fansOf(ObjId owner);

  Design* design_ = nullptr;
  Module& module_;
  const EditMode mode_;
  ModuleEditObserver* observer_ = nullptr;
  ObjIndex initial_size_ = 0;
  bool fanouts_built_ = false;
  FanoutLists fanouts_;
  BulkReaderCache bulk_cache_;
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

inline ObjId Editor::resolveIfValid(ObjId id)
{
  return module_.isValid(id) ? resolve(id) : id;
}

inline void Editor::setFanins(ObjId id, std::initializer_list<ObjId> fanins)
{
  setFanins(id, std::span(fanins.begin(), fanins.size()));
}

inline ObjIndex Editor::firstSlot(ObjId id) const
{
  return Module::firstFaninSlot(module_.objs_[id.value()]);
}

inline bool Editor::closesLoopPairCycle(ObjId to,
                                        ObjId from,
                                        const char* what,
                                        CheckMode mode)
{
  if (!from.isValid()) {
    return false;
  }
  to = resolveIfValid(to);
  return module_.isValid(to) && module_.op(to) == Op::kLoopOut
         && failIfLoopPairCycle(to, from, what, mode);
}

inline ObjIndex Editor::faninSlotChecked(ObjId id,
                                         int index,
                                         [[maybe_unused]] ObjId driver) const
{
  assert(module_.isValid(id) && !module_.isDead(id));
  assert(module_.isValid(driver));
  assert((!isStateOut(module_.op(id))
          && (index != 0 || module_.op(id) != Op::kFan))
         && "setFanin() cannot change a state pair link or a kFan's owner");
  assert(index >= 0 && index < module_.faninCount(id));
  return firstSlot(id) + static_cast<ObjIndex>(index);
}

inline void Editor::ensureFanouts()
{
  if (!fanouts_built_) {
    buildFanouts();
  }
}

inline void Editor::linkFanout(ObjIndex slot, ObjId owner)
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

inline void Editor::unlinkFanout(ObjIndex slot)
{
  const ObjId driver = module_.fanins_[slot];
  if (!module_.isValid(driver)) {
    return;
  }
  const ObjIndex prev = fanouts_.prev[slot];
  const ObjIndex next = fanouts_.next[slot];
  if (prev == kNone && fanouts_.head[driver.value()] != slot) {
    return;
  }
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

}  // namespace syn::lir

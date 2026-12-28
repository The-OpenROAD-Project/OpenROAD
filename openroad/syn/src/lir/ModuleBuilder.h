// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Appends objects to build a Module (fresh build -> finish(), or whole-module
// rebuild via ModuleBuilder(src) -> copy() -> install()). Placeholders support
// forward references; finish() resolves them, bypasses plain Op::kBufs, and
// cuts combinational cycles. Sticky errors (ok()); no fanout lists; not
// thread-safe. See doc/LirDataModel.md (Editing Rules) for the shared editing,
// protection, and alias-naming rules.

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleEditObserver.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/TriTypes.h"

namespace syn::lir {

class ModuleBuilder
{
 public:
  // Half of the id space: ids with the top bit set are placeholders.
  // A larger module fails with ResourceExhausted.
  static constexpr ObjIndex kMaxObjects
      = (ObjIndex{1} << (kObjIdBits - 1u)) - 1;

  // Construction and reserve --------------------------------------------------

  ModuleBuilder();
  explicit ModuleBuilder(NameId name);

  // Starts a rebuild of `src`, which must not change until install(). Copies
  // its name, attributes, source location, register classes, and input ports
  // (see input()).
  // Next, add or copy() objects, with the outputs in port order, and call
  // install(). finish() carries over the tri_ports, unless addTriPort() was
  // called.
  explicit ModuleBuilder(const Module& src);
  ModuleBuilder(ModuleBuilder&&) noexcept = default;
  ModuleBuilder& operator=(ModuleBuilder&&) noexcept = default;
  ModuleBuilder(const ModuleBuilder&) = delete;
  ModuleBuilder& operator=(const ModuleBuilder&) = delete;
  void reserve(int64_t objects, int64_t fanin_slots);

  // Hints that most built objects will receive explicit instance names (e.g.
  // gate-level netlist import) so inst_names_ stages densely during build.
  void hintDenseInstNames();

  // Optional observer. It receives alias-drop events from finish(), and from
  // install() also onRemap().
  void setObserver(ModuleEditObserver* observer) { observer_ = observer; }

  // Optional names for finish(). It uses them to recognize generated names and
  // to break ties between names. If names can be added (isWritable()), bit i of
  // placeholder `x` is named `x[i]`, instead of `x` with range [i:i], when a
  // 1-bit register or a 1-bit piece of a protected `x` drives it.
  // Without them, install() uses the names of its Design, read-only, and
  // finish() skips these steps.
  void setNameInterner(NameInterner* names);

  // Ports ---------------------------------------------------------------------

  // Adds a module input at the next port index. Port names must be valid and
  // unique across all inputs, outputs, and tri_ports; finish() fails otherwise.
  ObjId addPi(NameId name, int width);

  // Adds a module output driven by `driver` (real object or placeholder) at the
  // next port index, inheriting its width from `driver`. In a rebuild, an
  // invalid `name` keeps the name of the source output at the same port index,
  // if there is one, and also its bit range if the width is the same.
  ObjId addPo(NameId name, ObjId driver);

  // Adds an inout or tristate port at the next tri_port index, on an existing
  // Op::kTriNet (not a placeholder). Port names must be valid and unique across
  // inputs, outputs, and tri_ports; in a rebuild, an invalid `name` keeps the
  // name of the source port at that index, and also its range if none is given
  // and the width is the same. `range` is the declared range of the port; the
  // name and range of the net itself are separate.
  void addTriPort(NameId name,
                  ObjId tri_net,
                  TriPortDir dir = TriPortDir::kInout,
                  std::optional<BitRange> range = std::nullopt);

  // Attaches slice `[pin_lsb, pin_lsb + width)` of child `owner`'s TriPort
  // `pin` to slice `[net_lsb, net_lsb + width)` of `tri_net`. `owner` must be a
  // real Op::kInst and `tri_net` a real Op::kTriNet. finish() sorts tri_pins_.
  void addTriPin(ObjId owner,
                 int pin,
                 ObjId tri_net,
                 int net_lsb,
                 int pin_lsb,
                 int width);

  // Full-width attachment (`net_lsb = 0, pin_lsb = 0, width = width(tri_net)`).
  void addTriPin(ObjId owner, int pin, ObjId tri_net);

  // Objects: gates, constants, registers, loop pairs, and tri-state nets ------

  // True if add() can create `op`. Ports, constants, registers, loop pairs, and
  // tri-state ops have their own methods. Reserved ops cannot be created yet.
  static bool canAdd(Op op);

  // Adds an object; canAdd(op) must hold. Every fanin must already exist in
  // this builder (real object or placeholder). The owner of a kFan must be a
  // real object.
  ObjId add(Op op, int width, std::span<const ObjId> fanins, uint32_t data = 0);
  ObjId add(Op op,
            int width,
            std::initializer_list<ObjId> fanins,
            uint32_t data = 0);

  // Inline constant only: `width` must be at most kMaxInlineConstWidth (bits
  // above `width` are ignored).
  ObjId addConst(int width, uint32_t bits, uint32_t x_mask = 0);

  // Constant of any width. Values wider than kMaxInlineConstWidth are interned
  // in `pool`; adding a new value to a read-only pool fails
  // (FailedPrecondition).
  ObjId addConst(ConstView value, ConstPool& pool);

  // Copies kConst `obj` from `from` (a module of the same Design) without a
  // ConstPool lookup, so it works while pools are read-only.
  ObjId copyConst(const Module& from, ObjId obj);

  // Register classes for addRegisterOut(). A rebuild starts with a copy of
  // `src`'s classes, so source RegClassIds stay valid.
  RegClassPool& regClasses() { return module_.regClasses(); }

  // Two-step register construction: add the output (Q) first so it can be used
  // as a fanin immediately, then pair it with addRegisterIn() before finish().
  // `pins` are the present pin drivers in RegPinType order. An invalid
  // `reg_class` fails with FailedPrecondition.
  ObjId addRegisterOut(int width, RegClassId reg_class);

  // Updates the RegClassId of an already-added non-placeholder kRegOut.
  void setRegisterClass(ObjId reg_out, RegClassId reg_class);
  ObjId addRegisterIn(ObjId reg_out, std::span<const ObjId> pins);
  ObjId addRegisterIn(ObjId reg_out, std::initializer_list<ObjId> pins);

  // Two-step combinational loop-breaker pair: add the output first, then close
  // the pair with addLoopIn() before finish(). `driver` must match the loop
  // output's width.
  ObjId addLoopOut(int width);
  ObjId addLoopIn(ObjId loop_out, ObjId driver);

  // Tri-state net and conditional driver: add the kTriNet first, then attach
  // zero or more kTriDrive objects targeting it. `enable` and `data` must
  // match `tri_net`'s width (per-bit enable and data).
  ObjId addTriNet(int width, TriNetKind kind = TriNetKind::kTri);
  ObjId addTriDrive(ObjId tri_net, ObjId enable, ObjId data);

  // Placeholders --------------------------------------------------------------

  // Allocates a forward-reference id (top bit set) usable as a fanin before its
  // driver exists. Bind it either as a whole or piecewise via
  // drivePlaceholder(); each bit may be driven at most once. Chains of
  // placeholders are resolved by finish() (cycles fail).
  ObjId addPlaceholder(int width);

  // Binds the full width of `placeholder` to `driver` (real object or
  // placeholder of matching width).
  void drivePlaceholder(ObjId placeholder, ObjId driver);

  // Binds bits [lsb, lsb + width(driver)) of `placeholder` to `driver`;
  // finish() assembles the pieces into an LSB-first kConcat. Fails if the bits
  // are outside of the placeholder, or if `driver` carries no value (a kPo,
  // kTriDrive, or state input).
  void drivePlaceholder(ObjId placeholder, int lsb, ObjId driver);

  // True if `id` is a valid placeholder id (top bit set).
  static bool isPlaceholder(ObjId id);

  // 0-based sequential index of a placeholder id allocated by addPlaceholder().
  static ObjIndex placeholderIndex(ObjId id);

  // Sets what finish() does with a placeholder bit that nothing drives. If
  // false (the default), it fails. If true, it drives the bit with
  // Op::kUndriven; a placeholder with no driver at all, no reader, and no net
  // protection is ignored.
  void setAllowUndriven(bool allow) { allow_undriven_ = allow; }

  // Metadata: module and object names, bit ranges, attributes and locations ---

  void setModuleName(NameId name);

  // Sets module-level attributes (isOrdered() is computed by finish()).
  void setModuleAttributes(const ModuleAttributes& attributes);
  void setModuleSourceLoc(SourceLoc loc);

  // Sets the net name and bit range of a real object or placeholder (width > 0)
  // as one value; the last call wins. Without a range, the net has none. An
  // invalid `name` clears both. On a port, renames the port. Fails if there is
  // a range but no name. If several names end up on one driver, finish() picks
  // one (NetNamePriority): among placeholders and plain kBufs, the closest.
  void setNetName(ObjId id,
                  NameId name,
                  std::optional<BitRange> range = std::nullopt);

  // Sets the explicit instance name of a real isInstanceOp(op) object (invalid
  // NameId clears). Placeholders and non-instance ops fail stickily, except
  // that an invalid name on a non-instance op does nothing.
  void setInstName(ObjId id, NameId name);

  // On a real object, ORs `attrs` directly. On a placeholder, finish() places
  // netProtectionAttrs() on its driver if that can carry net protection, is not
  // an Op::kTriNet, has no other direct reader, and has no name of its own. A
  // named kPi or netAnchored() driver also works if the placeholder is unnamed.
  // Otherwise finish() places them on a new Op::kBuf after the driver. If the
  // placeholder is driven in pieces, this is done for each piece on its own,
  // and each piece takes its part of the name. Declare a protected net once:
  // name and protect either the object or one placeholder. A second declaration
  // makes a second net with the same name, which checkWellFormed() rejects.
  // Fails stickily on unknown `id` or if frozenLocked() would go on an
  // Op::kBuf.
  void addObjAttributes(ObjId id, ObjAttributes attrs);

  // Puts netProtectionAttrs() of `attrs` on `driver` right away, or on a new
  // Op::kBuf that reads it if `driver` cannot carry them
  // (Module::driverCarriesNetProtection()). Returns the object that carries
  // them; readers that `driver` already has do not move. Fails on an unknown
  // `driver`, or if frozenLocked() would go on an Op::kBuf.
  ObjId addNetAttributes(ObjId driver, ObjAttributes attrs);

  // Sets the source location of a real object or placeholder; the last call
  // wins, and an invalid one clears it. finish() gives the location of a
  // placeholder to its driver, if that has none.
  void setObjSourceLoc(ObjId id, SourceLoc loc);

  // Reading back added objects ------------------------------------------------

  // Width of a real object or placeholder added to this builder (0 if unknown).
  int width(ObjId id) const;

  // True if `id` is an object, not a placeholder, that can carry net
  // protection. For a kFan, this depends on its owner.
  bool driverCarriesNetProtection(ObjId id) const;

  // The accessors below require `id` to be a valid non-placeholder object added
  // to this builder.
  Op op(ObjId id) const { return module_.op(id); }

  // Fanins of `id` (elements may still be unresolved placeholders).
  std::span<const ObjId> fanins(ObjId id) const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  ConstView constValue(ObjId id, const ConstPool& pool) const;
  NameId netName(ObjId id) const { return module_.netName(id); }
  NameId instName(ObjId id) const { return module_.instName(id); }
  std::optional<BitRange> bitRange(ObjId id) const;
  ObjAttributes objAttributes(ObjId id) const;
  SourceLoc objSourceLoc(ObjId id) const { return module_.objSourceLoc(id); }

  // Number of real objects added so far (placeholders excluded).
  ObjIndex size() const { return module_.size(); }

  // Number of bidirectional/tristate ports added so far.
  int numTriPorts() const { return module_.numTriPorts(); }

  // Copying from a source module ----------------------------------------------
  // Rebuild only: ModuleBuilder(const Module&).

  // Returns the new Pi for input port `port` of `src`, or for one added after
  // them. Returns an invalid id if not a rebuild or out of range.
  ObjId input(int port) const;

  // Copies live `src_obj` with its name, attributes, and source location. The
  // copy reads `fanins`, which are objects of this builder.
  //   - A kPi returns input(port). Copy the kPos in port order.
  //   - A kPi, kConst, state output, and kTriNet take no fanins.
  //   - Copy a state output before its state input, which links the two, and a
  //     kTriNet before the kTriDrives on it.
  //   - finish() copies the TriPins of a kInst, unless addTriPin() was called
  //     on the new one.
  //   - A copy that has pins_frozen must still read a frozen_locked net, or
  //     checkWellFormed() reports it.
  // Memory ops are not supported yet.
  ObjId copy(ObjId src_obj, std::span<const ObjId> fanins);
  ObjId copy(ObjId src_obj, std::initializer_list<ObjId> fanins);

  // Returns the copy of `src_obj` created so far, or an invalid id.
  ObjId copyOf(ObjId src_obj) const;

  // Finish and install (single-use; consumes `*this`) -------------------------

  // Returns the finished Module, or the first error. Resolves placeholders with
  // their names and attributes, removes every Op::kBuf without attributes (its
  // slot stays as a dead object), checks the port names, and cuts
  // combinational cycles with loop pairs. Leaves malformed kBufs, and kBufs on
  // or behind a cycle of kBufs, for checkWellFormed() to report. For every
  // frozen_locked net, sets frozen_locked on its kLoopOuts and pins_frozen on
  // its readers. Computes isOrdered() and bumps the revision. Does not run
  // checkWellFormed(); install() does, if its Design enables it. After an
  // error, names that it added can stay in the NameInterner.
  absl::StatusOr<Module> finish() &&;

  // Rebuild only. Finishes the module and replaces module `id` of `design` with
  // it. Returns the map from source ids to new ids: a removed plain kBuf maps
  // to its driver, and an object that was not copied to an invalid id. Fails if
  // module `id` is removed, if its name or the number, width, or tri-port
  // direction of its ports would change, or if checkWellFormed() is enabled and
  // finds an error. On any failure, the modules of `design` are unchanged, but
  // names that finish() added can stay in its names(). The caller keeps the
  // hierarchy acyclic.
  absl::StatusOr<IdRemap> install(Design& design, ModId id) &&;

  // Status --------------------------------------------------------------------

  // True until the first error is recorded; once false, later mutating calls
  // are no-ops and creating calls return an invalid ObjId.
  bool ok() const { return error_.empty(); }

 private:
  static constexpr ObjIndex kPlaceholderBit = ObjIndex{1} << (kObjIdBits - 1u);

  // A driver of bits [lsb, lsb + width(driver)) of a placeholder.
  struct Piece
  {
    ObjIndex placeholder = 0;  // placeholder index
    int32_t lsb = 0;
    ObjId driver;
  };
  static_assert(sizeof(Piece) == 3 * sizeof(ObjIndex),
                "Piece must stay 12 bytes (24 with 64-bit object ids)");

  // Saturating count of direct 1-hop readers of a real object (object fanins,
  // whole placeholder drivers, and piecewise drivers).
  enum class DirectReaderCount : uint8_t
  {
    kNone = 0,
    kOne = 1,
    kMultiple = 2,
  };

  enum class PairLinkCheck : uint8_t
  {
    kAny = 0,
    kUnlinked = 1,
  };

  // A net name and its declared bit range, always read and written together.
  struct NetIdentity
  {
    NameId name;
    std::optional<BitRange> range;
  };

  // A net as a placeholder, plain kBuf, or bus piece describes it.
  struct DeclaredNet
  {
    NameId name;
    std::optional<BitRange> range;
    SourceLoc loc;
    ObjAttributes protection;
    bool isProtected() const { return protection.hasNetProtection(); }
  };

  // Placeholders and unattributed Op::kBufs, resolved to the real object that
  // drives them. Slots are the placeholders, then (if any kBuf) the objects.
  struct Aliases
  {
    size_t num_placeholders = 0;
    std::vector<ObjId> bufs;
    std::vector<ObjId> driver;  // by slot; invalid: not an alias
    std::vector<int> depth;     // by slot: hops to `driver`

    size_t slot(ObjId id) const;

    // The i-th alias: placeholders by index, then kBufs by id.
    ObjId at(size_t i) const;
    size_t size() const { return num_placeholders + bufs.size(); }

    bool contains(ObjId id) const
    {
      const size_t i = slot(id);
      return i < driver.size() && driver[i].isValid();
    }

    // The real driver of alias `id`, or `id` if it is not an alias.
    ObjId resolve(ObjId id) const;
    // resolve(id), and the number of aliases on the way, `id` included.
    std::pair<ObjId, int> follow(ObjId id) const;
  };

  // Finish pipeline -----------------------------------------------------------

  // Shared non-&& body of finish() && and install() && so install() can safely
  // move src_map_ after finalizing module_ without using *this after std::move.
  absl::StatusOr<Module> finishImpl();

  // Carries src_->triPorts() in finish() when addTriPort() was not called.
  bool carryCopiedTriPorts();

  // Finish: protected nets ----------------------------------------------------
  //
  // Each protected net gets its name when it gets its protection, so no later
  // step can rename it.

  // Rejects placeholders that only drive each other.
  bool checkPlaceholderCycles();

  // What setNetName(), addObjAttributes(), and setObjSourceLoc() said about
  // each placeholder. The last name and location win; attributes add up. Empty
  // if they were never called.
  std::vector<DeclaredNet> takeDeclaredNets();

  // Puts the protected nets of driven placeholders on their drivers. False on
  // error.
  bool placeProtectedNets(std::span<const DeclaredNet> nets);

  // Puts the protected net `net` on `driver`, or on a new Op::kBuf that reads
  // it, and names it. Returns the object that carries the net.
  ObjId placeProtectedNet(ObjId driver,
                          const DeclaredNet& net,
                          std::span<const DirectReaderCount> direct_readers);

  // How often each real object is read: as a fanin (not by a kFan) and as the
  // driver of a placeholder or piece.
  std::vector<DirectReaderCount> countDirectReaders() const;

  // True if `driver` can take the protection of a placeholder: nothing else
  // reads it, and at most one of the two has a name.
  bool canProtectInPlace(
      ObjId driver,
      bool named_net,
      std::span<const DirectReaderCount> direct_readers) const;

  // Adds an Op::kBuf with `net_protection` that reads `driver`.
  ObjId wrapInProtectedBuf(ObjId driver,
                           ObjAttributes net_protection,
                           const char* caller);

  // The part of `net` of width `net_width` that starts at bit `lsb`: bit i of
  // `x` is `x[i]`, or `x` with range [i:i] if no name can be added.
  DeclaredNet pieceOf(DeclaredNet net, int net_width, int lsb, int width);

  // Names an unnamed object, and fills in its location.
  void setIdentity(ObjId id, const DeclaredNet& net);

  // Turns placeholders that are driven in pieces into kConcats. Bits without a
  // driver become kUndriven. False on error.
  bool assemblePiecewisePlaceholders(std::span<const DeclaredNet> nets);

  // Drives the remaining placeholders with a kUndriven, if they are read or
  // protected, or rejects them. False on error.
  bool fillUndrivenPlaceholders(std::span<const DeclaredNet> nets);

  // Finish: aliases -----------------------------------------------------------
  //
  // An unprotected name moves from an alias to its driver.

  // The object or placeholder that the kBuf `id` reads. Invalid if `id` is not
  // a kBuf, or is malformed: add() leaves that to checkWellFormed().
  ObjId bufDriver(ObjId id) const;

  // Resolves chains of placeholders and plain kBufs in O(N). The kBufs of a
  // ring, and those that read it through aliases, are not aliases themselves:
  // they stay for checkWellFormed() to report.
  Aliases resolveAliases();

  // Gives every unnamed, unprotected net the best name among its aliases, and
  // every object without a location the best location.
  void nameByAliases(const Aliases& aliases, std::span<const DeclaredNet> nets);

  // A register that is still unnamed takes the name of the bus bits it drives,
  // or else of those it drives through a protected Op::kBuf, the most protected
  // bus first, then the closest. This gives it a readable instance name.
  void nameRegistersByPieces(const Aliases& aliases,
                             std::span<const DeclaredNet> nets);

  // Lets every reader of an alias read its driver, and removes the plain kBufs.
  void replaceAliases(const Aliases& aliases);

  // Finish: ports, order, and events ------------------------------------------

  // Every port has a valid name, unique among the ports; false on error.
  bool checkPortNames();

  // Carries TriPins of copied kInsts that did not receive explicit addTriPin()
  // calls, resolving each pin's target kTriNet via src_map_; false on error.
  bool carryCopiedTriPins();

  // True if every fanin of a live object has a smaller id than the object.
  bool faninsAreOrdered() const;

  // Cuts each back edge `u -> w` of a DFS over fanins with a loop pair: `u`
  // reads the LoopOut and the LoopIn reads `w`.
  void cutCombinationalLoops();

  // Emits buffered alias-drop notifications after finish() / install()
  // succeeds.
  void flushPendingObserverEvents(const Module& module) const;

  // Rebuild & copy ------------------------------------------------------------

  // Pre-creates input ports during a ModuleBuilder(src) rebuild.
  void copySourceInputs(const Module& src);

  // Copies names (net when `copy_net_name` is true, and instance), attributes,
  // source location, and declared bit range from `src_obj` onto `dst_obj`.
  void copySourceMetadata(ObjId src_obj, ObjId dst_obj, bool copy_net_name);

  // Fails if copy() got fanins for an op that takes none.
  bool copyTakesNoFanins(const ObjRecord& r,
                         ObjId src_obj,
                         std::span<const ObjId> fanins);

  // The op-specific part of copy().
  ObjId copyByOp(const ObjRecord& r,
                 ObjId src_obj,
                 std::span<const ObjId> fanins);

  // Internal helpers ----------------------------------------------------------

  // Appends an object to `module_`, or fails if it is full.
  ObjId append(Op op, int width, std::span<const ObjId> fanins, ObjIndex data);

  // Fails if a fanin is unknown. Records if one is a placeholder.
  bool checkFanins(std::span<const ObjId> fanins);

  // Verifies that `target` is a live non-placeholder kRegOut/kLoopOut matching
  // `expected_op` (and unlinked when `link_check == PairLinkCheck::kUnlinked`);
  // records an error prefixed with `caller` and returns false otherwise.
  bool checkStateOutTarget(ObjId target,
                           Op expected_op,
                           const char* caller,
                           PairLinkCheck link_check);

  // True if `id` is an object or placeholder of this builder.
  bool isKnown(ObjId id) const;

  // Records the first error.
  void fail(std::string message,
            absl::StatusCode code = absl::StatusCode::kInvalidArgument);

  // An invalid RegClassId (FailedPrecondition).
  void failInvalidRegClass(const char* what);

  void failTooLarge();  // the module is full (ResourceExhausted)

  absl::Status error() const { return absl::Status(error_code_, error_); }

  Module module_;
  std::vector<int> placeholder_width_;
  std::vector<ObjId> placeholder_driver_;       // whole-width driver
  std::vector<uint8_t> placeholder_has_piece_;  // driven piecewise
  std::vector<Piece> pieces_;
  std::vector<std::pair<ObjIndex, NetIdentity>> placeholder_names_;
  std::vector<std::pair<ObjIndex, ObjAttributes>> placeholder_attrs_;
  std::vector<std::pair<ObjIndex, SourceLoc>> placeholder_locs_;
  std::vector<std::pair<ObjId, NameId>> pending_alias_drops_;
  ModuleEditObserver* observer_ = nullptr;
  const NameInterner* names_ = nullptr;
  NameInterner* mutable_names_ = nullptr;
  bool has_placeholder_fanins_ = false;
  bool allow_undriven_ = false;
  int64_t buf_count_ = 0;
  int64_t open_pairs_ = 0;  // RegOuts/LoopOuts still waiting for their input
  std::string error_;
  absl::StatusCode error_code_ = absl::StatusCode::kOk;
  // Rebuild only.
  const Module* src_ = nullptr;
  std::vector<ObjId> src_map_;  // by source object: its copy, or invalid
  // (src_inst, new_inst) pairs whose source kInst owned TriPins.
  std::vector<std::pair<ObjId, ObjId>> copied_tri_pin_owners_;
};

// Inline definitions.

inline ObjId ModuleBuilder::add(Op op,
                                int width,
                                std::initializer_list<ObjId> fanins,
                                uint32_t data)
{
  return add(op, width, std::span(fanins.begin(), fanins.size()), data);
}

inline ObjId ModuleBuilder::addRegisterIn(ObjId reg_out,
                                          std::initializer_list<ObjId> pins)
{
  return addRegisterIn(reg_out, std::span(pins.begin(), pins.size()));
}

inline bool ModuleBuilder::isPlaceholder(ObjId id)
{
  return id.isValid() && (id.value() & kPlaceholderBit) != 0;
}

inline ObjIndex ModuleBuilder::placeholderIndex(ObjId id)
{
  assert(isPlaceholder(id));
  return id.value() & ~kPlaceholderBit;
}

inline std::span<const ObjId> ModuleBuilder::fanins(ObjId id) const
{
  return module_.fanins(id);
}

inline ConstView ModuleBuilder::constValue(ObjId id,
                                           const ConstPool& pool) const
{
  return module_.constValue(id, pool);
}

inline std::optional<BitRange> ModuleBuilder::bitRange(ObjId id) const
{
  return module_.bitRange(id);
}

inline ObjAttributes ModuleBuilder::objAttributes(ObjId id) const
{
  return module_.objAttributes(id);
}

inline ObjId ModuleBuilder::copy(ObjId src_obj,
                                 std::initializer_list<ObjId> fanins)
{
  return copy(src_obj, std::span(fanins.begin(), fanins.size()));
}

inline ObjId ModuleBuilder::copyOf(ObjId src_obj) const
{
  return src_obj.value() < src_map_.size() ? src_map_[src_obj.value()]
                                           : ObjId();
}

}  // namespace syn::lir

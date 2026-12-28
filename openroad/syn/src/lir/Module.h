// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// L-IR module storage: a flat table of objects in which every object is also
// its own output value. Each object is one 16-byte ObjRecord; fanins live in
// one shared arena. A Module is created by ModuleBuilder and changed in place
// by the Editor. Concurrent reads are safe; mutation needs exclusive access.

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/container/flat_hash_map.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Ids.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/OperatorSpec.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/TriTypes.h"
#include "syn/utils/SparseDenseMap.h"

namespace syn::lir {

class Design;

class ConstPool;

// Per-object flags, one byte in ObjRecord. The fields have no default
// initializers (ObjRecord stays trivial): value-initialize with ObjFlags{}.
struct ObjFlags
{
  bool dead : 1;  // removed; reclaimed by compact()
  // A kConst of at most kMaxInlineConstWidth bits, stored in the record:
  // `bits` in `data`, `x_mask` in `fanin_begin`. Small kConsts are always
  // inline.
  bool inline_const : 1;
  // Has an entry in the attribute table (Module::objAttributes). Dead
  // objects keep it until Editor::compact().
  bool has_attr : 1;
  // Has an entry in the source location table (Module::objSourceLoc). Dead
  // objects keep it until Editor::compact().
  bool has_loc : 1;
  // Reserved for persistent flags. False.
  bool reserved0 : 1;
  bool reserved1 : 1;
  // Scratch marks; prefer a pass-local vector. Only a pass that holds the
  // Editor exclusively may use them, and it must clear them before
  // returning. Not thread-safe.
  bool mark1 : 1;
  bool mark2 : 1;

  bool operator==(const ObjFlags&) const = default;
};
static_assert(sizeof(ObjFlags) == 1, "ObjFlags must stay one byte");

// fanin_count value meaning "too many to count here": the real count is
// stored in the fanin arena at fanin_begin, and the fanins follow it.
inline constexpr uint16_t kFaninCountEscape = 0xFFFF;

// fanin_begin and data are ObjIndex wide because they can hold the pair links
// (ObjIds) between state halves.
struct ObjRecord
{
  Op op;
  ObjFlags flags;
  uint16_t fanin_count;
  int32_t width;
  // Index into the fanin arena. Without fanins, it holds the `x_mask` of an
  // inline kConst, or a state output's link to its input (or kInvalidValue).
  ObjIndex fanin_begin;
  ObjIndex data;  // by op: port index, ConstId, inline kConst `bits`, ModId,
                  // slice lsb, LibCellId, RegClassId, state input's link to
                  // its output, ...
};
static_assert(sizeof(ObjRecord) == 8 + 2 * sizeof(ObjIndex),
              "ObjRecord must stay 16 bytes (24 with 64-bit object ids)");

// The ids 0..size-1 of a module, as a range for range-based for loops.
// Includes dead objects; callers skip them with Module::isDead.
class ObjRange
{
 public:
  class Iterator
  {
   public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = ObjId;
    using difference_type = std::ptrdiff_t;
    using pointer = const ObjId*;
    using reference = ObjId;

    Iterator() = default;
    explicit Iterator(ObjIndex value) : value_(value) {}
    ObjId operator*() const { return ObjId(value_); }
    Iterator& operator++();
    Iterator operator++(int);
    friend bool operator==(Iterator a, Iterator b) = default;

   private:
    ObjIndex value_ = 0;
  };

  explicit ObjRange(ObjIndex size) : size_(size) {}
  Iterator begin() const { return Iterator(0); }
  Iterator end() const { return Iterator(size_); }
  ObjIndex size() const { return size_; }

 private:
  ObjIndex size_;
};

// Maps old object ids to new ones after Editor::compact() or a rebuild
// (ModuleBuilder::install). Removed objects, and objects a rebuild did not
// copy, map to an invalid id.
class IdRemap
{
 public:
  IdRemap() = default;
  explicit IdRemap(std::vector<ObjId> map) : map_(std::move(map)) {}
  IdRemap(IdRemap&&) noexcept = default;
  IdRemap& operator=(IdRemap&&) noexcept = default;
  IdRemap(const IdRemap&) = delete;
  IdRemap& operator=(const IdRemap&) = delete;

  // Every id maps to itself (nothing changed).
  static IdRemap identity();

  bool isIdentity() const { return identity_; }
  ObjId operator()(ObjId old_id) const;

 private:
  std::vector<ObjId> map_;
  bool identity_ = false;
};

// Module attributes, set by importers and passes (ModuleBuilder::
// setModuleAttributes, Design::setModuleAttributes) and kept by rebuilds.
struct ModuleAttributes
{
  bool blackbox : 1 = false;        // interface only; never inlined
  bool keep_hierarchy : 1 = false;  // never inlined
  // Not optimized, and not copied by uniquify; implies frozen.
  bool dont_touch : 1 = false;
  // Derived, set by Design::markFrozenModules: the module is dont_touch, or
  // is instantiated by a dont_touch instance or from a frozen module.
  bool frozen_by_parent : 1 = false;

  bool operator==(const ModuleAttributes&) const = default;
};

class Module
{
 public:
  // Capacity: object ids 0..kMaxObjects-1 (the all-ones id is invalid) and
  // fanin arena slots 0..kMaxFaninSlots-1. Appending past the limit fails
  // with an error (ResourceExhausted from the Editor).
  static constexpr ObjIndex kMaxObjects = ObjId::kInvalidValue;
  static constexpr ObjIndex kMaxFaninSlots = ObjId::kInvalidValue;
  // Test hook: lowers the capacity of every module. The defaults restore
  // the limits. Not thread-safe.
  static void setCapacityForTesting(ObjIndex max_objects = kMaxObjects,
                                    ObjIndex max_fanin_slots = kMaxFaninSlots);

  // Construction and copy.
  Module() = default;
  Module(Module&&) noexcept = default;
  Module& operator=(Module&&) noexcept = default;
  Module& operator=(const Module&) = delete;
  // Explicit deep copy.
  Module clone() const { return Module(*this); }

  // Size and liveness.
  // Number of object slots, including dead objects.
  ObjIndex size() const { return static_cast<ObjIndex>(objs_.size()); }
  ObjRange objects() const { return ObjRange(size()); }
  bool isValid(ObjId id) const { return id.value() < objs_.size(); }
  bool isDead(ObjId id) const { return record(id).flags.dead; }

  // Op, width and flags.
  const ObjRecord& record(ObjId id) const;
  Op op(ObjId id) const { return record(id).op; }
  int width(ObjId id) const { return record(id).width; }
  // The raw payload. Prefer the typed accessors below; raw access is for
  // checks and copies. ObjIndex wide; only a state input's link to its
  // output or a kTriDrive's target kTriNet (an ObjId) can exceed 32 bits.
  ObjIndex data(ObjId id) const { return record(id).data; }
  bool isInlineConst(ObjId id) const { return record(id).flags.inline_const; }

  // Fanins.
  int faninCount(ObjId id) const;
  std::span<const ObjId> fanins(ObjId id) const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  ObjId fanin(ObjId id, int k) const;

  // Typed reads of the payload of each op (Op.h); each asserts the op.
  //
  // The value of a kConst object, inline or pooled. Always read constants
  // through this, never through data(). `pool` is the owning Design's pool.
  ConstView constValue(ObjId id, const ConstPool& pool) const;
  // Position of a kPi in inputs(), or of a kPo in outputs().
  int portIndex(ObjId port) const;
  // First bit of its fanin that a kSlice selects.
  int sliceLsb(ObjId slice) const;
  // Number of copies of its fanin that a kReplicate concatenates.
  int replicateCount(ObjId replicate) const;
  // Module that a kInst instantiates.
  ModId instModule(ObjId inst) const;
  // Liberty cell of a kCell.
  LibCellId cellId(ObjId cell) const;
  // Truth table of a kLut: a pooled constant of 2^faninCount bits.
  ConstId lutTable(ObjId lut) const;
  // Register class of a kRegOut, an id in regClasses() (see regClass()).
  RegClassId regClassId(ObjId reg_out) const;
  // Owner of a kFan (a kInst, kCell or kRegOut): its only fanin.
  ObjId fanOwner(ObjId fan) const;
  // Output index of its owner that a kFan carries: an output port index of the
  // child of a kInst, a Liberty output pin index of a kCell or mapped kRegOut,
  // or a RegOutput of a generic kRegOut (see fanRegOutput()).
  int fanOutput(ObjId fan) const;
  // Output (QN or scan-out) that a kFan of a generic kRegOut carries.
  RegOutput fanRegOutput(ObjId fan) const;
  // Resolution kind of a kTriNet.
  TriNetKind triNetKind(ObjId tri_net) const;
  // Target kTriNet driven by a kTriDrive.
  ObjId triDriveNet(ObjId tri_drive) const;

  // Ports.
  // Pi objects in port order; portIndex(pi) is the index in this list.
  std::span<const ObjId> inputs() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  // Po objects in port order; portIndex(po) is the index in this list.
  std::span<const ObjId> outputs() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  // Port names are part of the interface: every port of a well-formed module
  // has one, unique among the module's inputs, outputs, and tri_ports.
  NameId inputName(int port) const;
  NameId outputName(int port) const;
  // Bidirectional and tristate ports in port order (empty when unused).
  std::span<const TriPort> triPorts() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  int numTriPorts() const { return static_cast<int>(tri_ports_.size()); }
  const TriPort& triPort(int port) const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  bool hasTriPorts() const { return !tri_ports_.empty(); }
  // Child bidirectional / tristate pin attachments, sorted by
  // (owner, pin, pin_lsb) (empty when unused).
  std::span<const TriPin> triPins() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
  int numTriPins() const { return static_cast<int>(tri_pins_.size()); }
  bool hasTriPins() const { return !tri_pins_.empty(); }
  // Contiguous sub-span of triPins() belonging to `owner` (empty in O(1) when
  // triPins() is empty).
  std::span<const TriPin> triPinsOf(ObjId owner) const
      ABSL_ATTRIBUTE_LIFETIME_BOUND;

  // Typed names, declared bit ranges, attributes and source locations.
  // Net name driven by `id` (port name for kPi/kPo, else stored net name; valid
  // only on width > 0 objects), or invalid if anonymous.
  NameId netName(ObjId id) const;
  // Explicit instance name of `id` (valid only on isInstanceOp(op)), or invalid
  // if anonymous / derived from netName() on export (inferred kRegOut).
  NameId instName(ObjId id) const;
  // hasAnyNetNames()/numNetNames() cover non-port objects only; all four
  // include dead entries until compact().
  bool hasAnyNetNames() const { return !net_names_.empty(); }
  bool hasAnyInstNames() const { return !inst_names_.empty(); }
  size_t numNetNames() const { return net_names_.size(); }
  size_t numInstNames() const { return inst_names_.size(); }

  // Declared RTL bit range [left:right] for a port or named vector signal.
  std::optional<BitRange> bitRange(ObjId id) const;
  bool hasBitRanges() const { return !bit_ranges_.empty(); }
  int64_t numBitRanges() const { return std::ssize(bit_ranges_); }
  size_t bitRangesMemoryBytes() const;
  // Attributes of object `id` (ObjAttributes.h); none for most objects.
  ObjAttributes objAttributes(ObjId id) const;
  // True if `id` (and its paired kRegOut, for Op::kRegIn) permits
  // restructuring its non-frozen fanins and its data other than the library
  // cell or register class.
  bool canRestructure(ObjId id) const;
  // True if `id` (or its paired state input, for Op::kRegOut / Op::kLoopOut)
  // carries pinsFrozen() (reads at least one frozen_locked driver).
  bool pinsFrozen(ObjId id) const;
  // True if some object (dead ones included) has attributes.
  bool hasObjAttributes() const { return !obj_attrs_.empty(); }
  // Number of objects that have attributes, dead ones included.
  int64_t numObjAttributes() const { return std::ssize(obj_attrs_); }
  // True if `id` can carry net protection (keep_value / frozen) directly:
  // surviving structural drivers (kPi, kTriNet, kRegOut, kCell, and kFan of
  // kCell / kInst / mapped kRegOut) and Op::kBuf anchors.
  bool driverCarriesNetProtection(ObjId id) const;
  // Source location of object `id`; invalid for most objects.
  SourceLoc objSourceLoc(ObjId id) const;
  // True if some object, possibly a dead one, has a source location.
  bool hasObjSourceLocs() const { return !obj_locs_.empty(); }
  // Number of objects that have a source location, dead ones included.
  int64_t numObjSourceLocs() const { return std::ssize(obj_locs_); }

  // State pairs.
  // The input of a state output (kRegOut, kLoopOut), or an invalid id until
  // the input is added. The pair link is not a fanin: a state output has
  // none.
  ObjId stateIn(ObjId out) const;
  // The output of a state input (kRegIn, kLoopIn).
  ObjId stateOut(ObjId in) const;
  // The single-hop driver of a kLoopOut (fanin 0 of its paired kLoopIn), or an
  // invalid id if the pair is unlinked, dead, or non-unary. `loop_out` must be
  // a valid kLoopOut.
  ObjId loopInputDriver(ObjId loop_out) const;

  // Module name, attributes, revision and operator status.
  NameId name() const { return name_; }
  const ModuleAttributes& attributes() const { return attributes_; }
  // True if passes must leave the module alone: frozen by a parent or
  // dont_touch.
  bool isFrozen() const;
  SourceLoc sourceLoc() const { return source_loc_; }
  // Id order is topological: every fanin of an object has a smaller id (a
  // state output's pair link, stateIn(), is not a fanin). Computed by
  // ModuleBuilder::finish() (left false when cutCombinationalLoops() runs) and
  // compact(); cleared by an edit that breaks it.
  bool isOrdered() const { return ordered_; }
  // Removed by Design::removeModule(): empty and anonymous; its ModId stays
  // reserved and no instance may refer to it.
  bool isRemoved() const { return removed_; }
  // Incremented by every structural change; analyses cache against it.
  int64_t revision() const { return revision_; }
  // Operator implementation record (OperatorSpec.h); empty for an
  // ordinary module. Set by Design::setOperatorImpl().
  const std::optional<OperatorImpl>& operatorImpl() const { return impl_; }
  bool isOperatorImpl() const { return impl_.has_value(); }
  // An implementation module not edited since its record was set: its
  // gates are still exactly its architecture's.
  bool isPristineOperator() const;

  // Pools, memory and checksums.
  // The module's register classes (regClassId() is an id in this pool). Per
  // module, so the module's owner adds classes freely.
  RegClassPool& regClasses() { return reg_classes_; }
  const RegClassPool& regClasses() const { return reg_classes_; }
  // Class of register `reg` (a RegOut or RegIn of this module).
  RegClass regClass(ObjId reg) const;
  // Slots used in the fanin arena, including escape headers and holes.
  size_t faninArenaSize() const { return fanins_.size(); }
  // Heap bytes held by this module (capacities, not sizes).
  size_t memoryBytes() const;
  // Deterministic checksum of object `id` (ids and resolved pooled values).
  uint64_t objChecksum(const Design& design, ObjId id) const;
  // Deterministic module checksum for debugging and divergence checks.
  uint64_t checksum(const Design& design) const;

 private:
  // copyModule(), setModuleAttributes(), setOperatorImpl(), removeModule()
  friend class Design;
  friend class Editor;
  friend class ModuleBuilder;
  friend class WellFormedChecker;

  struct LockStamps
  {
    int64_t stamped = 0;  // readers that newly got pins_frozen
    bool changed = false;
  };

  Module(const Module&) = default;

  // Appends a record and its fanins. A state output takes no fanins and starts
  // unlinked. Returns an invalid id if the module or its fanin arena is full.
  ObjId appendObject(Op op,
                     int width,
                     std::span<const ObjId> fanins,
                     ObjIndex data,
                     ObjFlags flags);
  // Sets the pair link of state output `out` to its input `in` (stateIn()).
  void linkStateIn(ObjId out, ObjId in);
  // True if `extra_slots` more fanin slots fit in the arena.
  bool faninArenaFits(size_t extra_slots) const;
  // True if `extra_objects` more objects fit in the module.
  bool objectsFit(size_t extra_objects) const;
  // Appends an inline kConst; width <= kMaxInlineConstWidth. Bits above the
  // width are cleared.
  ObjId appendInlineConst(int width, uint32_t bits, uint32_t x_mask);
  // Arena index of fanin 0 of a record that has fanins.
  static ObjIndex firstFaninSlot(const ObjRecord& r);
  // The fanins of `r` in `arena`, a view of fanins_ (mutable for the
  // builder and the Editor).
  template <typename T>
  static std::span<T> faninSpan(const ObjRecord& r, std::span<T> arena);
  // Slots object `id` uses in the fanin arena: its fanins and, if it has
  // one, its escape header.
  size_t faninSlotsUsed(ObjId id) const;
  // Points `r` at the end of `arena` for `count` fanins: sets fanin_count
  // and fanin_begin, and appends the escape header if `count` needs one.
  // The caller then appends the fanins.
  static void appendFaninHeader(ObjRecord& r,
                                std::vector<ObjId>& arena,
                                size_t count);
  // Assigns the net name of `id`: the port name of a Pi or Po, else the
  // net_names_ entry (clearing any declared bit range when `name` is invalid).
  void assignNetName(ObjId id, NameId name);
  // Assigns (or clears when invalid) the explicit instance name of `id`.
  void assignInstName(ObjId id, NameId name);
  // Assigns (or clears when nullopt) the declared bit range of `id`.
  void assignBitRange(ObjId id, std::optional<BitRange> range);
  // Repacks net_names_, inst_names_, and obj_locs_ between sparse and dense
  // storage.
  void repackTables();
  // Map entry of `id`, which must have one (has_attr).
  ObjAttributes findObjAttributes(ObjId id) const;
  // Sets (or, with no attribute set, removes) the entry of `id`, keeping
  // has_attr in step.
  void assignObjAttributes(ObjId id, ObjAttributes attrs);
  // Copies frozen_locked onto the kLoopOuts relaying a locked net, then stamps
  // pins_frozen on every live non-kFan reader of a locked net.
  LockStamps stampLockedNets();
  // Map entry of `id`, which must have one (has_loc).
  SourceLoc findObjSourceLoc(ObjId id) const;
  // Sets (or, when `!loc.isValid()`, removes) the source location of `id`,
  // keeping has_loc in step.
  void assignObjSourceLoc(ObjId id, SourceLoc loc);

  NameId name_;
  ModuleAttributes attributes_;
  SourceLoc source_loc_;
  bool ordered_ = false;
  bool removed_ = false;
  int64_t revision_ = 0;
  std::optional<OperatorImpl> impl_;
  std::vector<ObjRecord> objs_;
  std::vector<ObjId> fanins_;
  std::vector<ObjId> inputs_;
  std::vector<ObjId> outputs_;
  std::vector<NameId> input_names_;   // by input port
  std::vector<NameId> output_names_;  // by output port
  std::vector<TriPort> tri_ports_;    // by tri_port index
  std::vector<TriPin> tri_pins_;      // sorted by (owner, pin, pin_lsb)
  syn::SparseDenseMap<ObjIndex, NameId> net_names_;   // non-port net names
  syn::SparseDenseMap<ObjIndex, NameId> inst_names_;  // explicit instance names
  absl::flat_hash_map<ObjIndex, BitRange> bit_ranges_;
  // By object id; never iterated in an order-dependent way (see ObjAttributes).
  absl::flat_hash_map<ObjIndex, ObjAttributes> obj_attrs_;
  syn::SparseDenseMap<ObjIndex, SourceLoc> obj_locs_;
  RegClassPool reg_classes_;  // empty (no allocation) without registers
};

// True if `a_ports` of `a` and `b_ports` of `b` are equally many and have, port
// by port, the same widths.
bool samePortWidths(const Module& a,
                    std::span<const ObjId> a_ports,
                    const Module& b,
                    std::span<const ObjId> b_ports);
// Same for the tri_ports of `a` and `b`, which must also have the same
// directions.
bool sameTriPorts(const Module& a, const Module& b);

// Inline definitions.

inline ObjRange::Iterator& ObjRange::Iterator::operator++()
{
  ++value_;
  return *this;
}

inline ObjRange::Iterator ObjRange::Iterator::operator++(int)
{
  Iterator old = *this;
  ++value_;
  return old;
}

inline IdRemap IdRemap::identity()
{
  IdRemap remap;
  remap.identity_ = true;
  return remap;
}

inline ObjId IdRemap::operator()(ObjId old_id) const
{
  if (identity_) {
    return old_id;
  }
  return old_id.value() < map_.size() ? map_[old_id.value()] : ObjId();
}

inline const ObjRecord& Module::record(ObjId id) const
{
  assert(isValid(id));
  return objs_[id.value()];
}

inline int Module::faninCount(ObjId id) const
{
  const ObjRecord& r = record(id);
  return r.fanin_count != kFaninCountEscape
             ? r.fanin_count
             : static_cast<int>(fanins_[r.fanin_begin].value());
}

inline std::span<const ObjId> Module::fanins(ObjId id) const
    ABSL_ATTRIBUTE_LIFETIME_BOUND
{
  return faninSpan(record(id), std::span<const ObjId>(fanins_));
}

inline ObjId Module::fanin(ObjId id, int k) const
{
  assert(k >= 0 && k < faninCount(id));
  return fanins(id)[k];
}

inline int Module::portIndex(ObjId port) const
{
  assert(op(port) == Op::kPi || op(port) == Op::kPo);
  return static_cast<int>(record(port).data);
}

inline int Module::sliceLsb(ObjId slice) const
{
  assert(op(slice) == Op::kSlice);
  return static_cast<int>(record(slice).data);
}

inline int Module::replicateCount(ObjId replicate) const
{
  assert(op(replicate) == Op::kReplicate);
  return static_cast<int>(record(replicate).data);
}

inline ModId Module::instModule(ObjId inst) const
{
  assert(op(inst) == Op::kInst);
  return ModId(static_cast<uint32_t>(record(inst).data));
}

inline LibCellId Module::cellId(ObjId cell) const
{
  assert(op(cell) == Op::kCell);
  return LibCellId(static_cast<uint32_t>(record(cell).data));
}

inline ConstId Module::lutTable(ObjId lut) const
{
  assert(op(lut) == Op::kLut);
  return ConstId(static_cast<uint32_t>(record(lut).data));
}

inline RegClassId Module::regClassId(ObjId reg_out) const
{
  assert(op(reg_out) == Op::kRegOut);
  return RegClassId(static_cast<uint32_t>(record(reg_out).data));
}

inline ObjId Module::fanOwner(ObjId fan) const
{
  assert(op(fan) == Op::kFan);
  return fanin(fan, 0);
}

inline int Module::fanOutput(ObjId fan) const
{
  assert(op(fanOwner(fan)) == Op::kInst || op(fanOwner(fan)) == Op::kCell
         || op(fanOwner(fan)) == Op::kRegOut);
  return static_cast<int>(record(fan).data);
}

inline RegOutput Module::fanRegOutput(ObjId fan) const
{
  assert(op(fanOwner(fan)) == Op::kRegOut
         && !regClass(fanOwner(fan)).isMapped());
  return static_cast<RegOutput>(record(fan).data);
}

inline TriNetKind Module::triNetKind(ObjId tri_net) const
{
  assert(op(tri_net) == Op::kTriNet);
  return static_cast<TriNetKind>(record(tri_net).data);
}

inline ObjId Module::triDriveNet(ObjId tri_drive) const
{
  assert(op(tri_drive) == Op::kTriDrive);
  return ObjId(record(tri_drive).data);
}

inline std::span<const ObjId> Module::inputs() const
    ABSL_ATTRIBUTE_LIFETIME_BOUND
{
  return inputs_;
}

inline std::span<const ObjId> Module::outputs() const
    ABSL_ATTRIBUTE_LIFETIME_BOUND
{
  return outputs_;
}

inline NameId Module::inputName(int port) const
{
  assert(port >= 0 && port < std::ssize(input_names_));
  return input_names_[port];
}

inline NameId Module::outputName(int port) const
{
  assert(port >= 0 && port < std::ssize(output_names_));
  return output_names_[port];
}

inline std::span<const TriPort> Module::triPorts() const
    ABSL_ATTRIBUTE_LIFETIME_BOUND
{
  return tri_ports_;
}

inline const TriPort& Module::triPort(int port) const
    ABSL_ATTRIBUTE_LIFETIME_BOUND
{
  assert(port >= 0 && port < std::ssize(tri_ports_));
  return tri_ports_[port];
}

inline std::span<const TriPin> Module::triPins() const
    ABSL_ATTRIBUTE_LIFETIME_BOUND
{
  return tri_pins_;
}

inline NameId Module::netName(ObjId id) const
{
  const ObjRecord& r = record(id);
  if (r.op == Op::kPi) {
    return r.data < input_names_.size() ? input_names_[r.data] : NameId();
  }
  if (r.op == Op::kPo) {
    return r.data < output_names_.size() ? output_names_[r.data] : NameId();
  }
  return net_names_.get(id.value());
}

inline NameId Module::instName(ObjId id) const
{
  assert(isValid(id));
  return inst_names_.get(id.value());
}

inline std::optional<BitRange> Module::bitRange(ObjId id) const
{
  assert(isValid(id));
  if (bit_ranges_.empty()) {
    return std::nullopt;
  }
  const auto it = bit_ranges_.find(id.value());
  return it != bit_ranges_.end() ? std::optional<BitRange>(it->second)
                                 : std::nullopt;
}

inline size_t Module::bitRangesMemoryBytes() const
{
  const size_t empty_buckets = decltype(bit_ranges_)().bucket_count();
  const size_t buckets = bit_ranges_.bucket_count();
  return buckets > empty_buckets
             ? buckets * (sizeof(std::pair<const ObjIndex, BitRange>) + 1)
             : 0;
}

inline ObjAttributes Module::objAttributes(ObjId id) const
{
  return record(id).flags.has_attr ? findObjAttributes(id) : ObjAttributes();
}

inline bool Module::canRestructure(ObjId id) const
{
  assert(isValid(id));
  if (!hasObjAttributes()) {
    return true;
  }
  if (!objAttributes(id).canRestructure()) {
    return false;
  }
  if (op(id) == Op::kRegIn) {
    const ObjId reg_out = stateOut(id);
    return !isValid(reg_out) || objAttributes(reg_out).canRestructure();
  }
  return true;
}

inline bool Module::pinsFrozen(ObjId id) const
{
  assert(isValid(id));
  if (!hasObjAttributes()) {
    return false;
  }
  if (objAttributes(id).pinsFrozen()) {
    return true;
  }
  if (isStateOut(op(id))) {
    const ObjId state_in = stateIn(id);
    return isValid(state_in) && objAttributes(state_in).pinsFrozen();
  }
  return false;
}

inline SourceLoc Module::objSourceLoc(ObjId id) const
{
  return record(id).flags.has_loc ? findObjSourceLoc(id) : SourceLoc();
}

inline ObjId Module::stateIn(ObjId out) const
{
  assert(isStateOut(op(out)));
  return ObjId(record(out).fanin_begin);
}

inline ObjId Module::stateOut(ObjId in) const
{
  assert(isStateIn(op(in)));
  return ObjId(record(in).data);
}

inline ObjId Module::loopInputDriver(ObjId loop_out) const
{
  assert(op(loop_out) == Op::kLoopOut);
  const ObjId loop_in = stateIn(loop_out);
  return isValid(loop_in) && !isDead(loop_in) && op(loop_in) == Op::kLoopIn
                 && faninCount(loop_in) == 1
             ? fanin(loop_in, 0)
             : ObjId();
}

inline bool Module::isFrozen() const
{
  return attributes_.frozen_by_parent || attributes_.dont_touch;
}

inline void Module::linkStateIn(ObjId out, ObjId in)
{
  assert(isStateOut(op(out)));
  objs_[out.value()].fanin_begin = in.value();
}

inline ObjIndex Module::firstFaninSlot(const ObjRecord& r)
{
  return r.fanin_begin + (r.fanin_count == kFaninCountEscape ? 1 : 0);
}

template <typename T>
inline std::span<T> Module::faninSpan(const ObjRecord& r, std::span<T> arena)
{
  if (r.fanin_count == 0) {
    return {};  // fanin_begin may hold other data (ObjRecord)
  }
  if (r.fanin_count != kFaninCountEscape) {
    return {arena.data() + r.fanin_begin, r.fanin_count};
  }
  return {arena.data() + r.fanin_begin + 1, arena[r.fanin_begin].value()};
}

}  // namespace syn::lir

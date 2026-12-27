// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/ModuleBuilder.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>  // IWYU pragma: keep (used in asserts)
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "syn/lir/BitRange.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/ConstView.h"
#include "syn/lir/Design.h"
#include "syn/lir/Ids.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleEditObserver.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/NetNamePriority.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/TriTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::lir {

namespace {

// Bits [lsb, lsb + width) of a net declared as `range`.
BitRange sliceRange(std::optional<BitRange> range, int lsb, int width)
{
  const int32_t start = range.has_value() ? range->bitIndex(lsb) : lsb;
  return width > 1 && range.has_value() && range->isAscending()
             ? BitRange::ascending(start, width)
             : BitRange::descending(start, width);
}

// Gives every object its best offer. `target(i)` is the object that offer `i`
// is for (invalid: none). `rank(i)` is asked for only when offers compete.
template <typename Target, typename Rank, typename Write>
void awardBestOffers(size_t num_objs,
                     size_t num_offers,
                     const NameInterner* names,
                     Target target,
                     Rank rank,
                     Write write)
{
  std::vector<ObjIndex> best;  // by object: 1 + its best offer
  for (size_t i = 0; i < num_offers; ++i) {
    const ObjId id = target(i);
    if (!id.isValid()) {
      continue;
    }
    if (best.empty()) {
      best.assign(num_objs, 0);
    }
    ObjIndex& slot = best[id.value()];
    if (slot != 0) {
      NetNameCandidate offer = rank(i);
      NetNameCandidate incumbent = rank(slot - 1);
      if (offer.constraint_rank == incumbent.constraint_rank
          && offer.alias_depth == incumbent.alias_depth) {
        // Scans the text, so only when it can matter.
        offer.is_generated = isGeneratedNetName(offer.name, names);
        incumbent.is_generated = isGeneratedNetName(incumbent.name, names);
      }
      if (!isPreferredNetName(offer, incumbent, names)) {
        continue;
      }
    }
    slot = static_cast<ObjIndex>(i + 1);
  }
  for (size_t i = 0; i < best.size(); ++i) {
    if (best[i] != 0) {
      write(ObjId(static_cast<ObjIndex>(i)), best[i] - 1);
    }
  }
}

}  // namespace

// Construction & configuration ------------------------------------------------

ModuleBuilder::ModuleBuilder()
{
  // Stage net_names_ densely on fresh builds to avoid flat_hash_map rehashing;
  // keep inst_names_ sparse (most RTL/synthesized modules have few explicit
  // instance names; finish() repacks both tables).
  module_.net_names_.beginDenseBuild();
}

ModuleBuilder::ModuleBuilder(NameId name) : ModuleBuilder()
{
  module_.name_ = name;
}

ModuleBuilder::ModuleBuilder(const Module& src) : src_(&src)
{
  module_.name_ = src.name();
  module_.attributes_ = src.attributes();
  module_.source_loc_ = src.sourceLoc();
  if (src.net_names_.isDense()) {
    module_.net_names_.beginDenseBuild();
  }
  if (src.inst_names_.isDense()) {
    module_.inst_names_.beginDenseBuild();
  }
  if (src.obj_locs_.isDense()) {
    module_.obj_locs_.beginDenseBuild();
  }
  // install() keeps the interface, so the operator spec still holds, but the
  // rebuilt gates may no longer match its architecture.
  module_.impl_ = src.impl_;
  if (module_.impl_.has_value()) {
    module_.impl_->modified = true;
  }
  // Same class ids, so copy() keeps a register's class as is.
  module_.reg_classes_ = src.reg_classes_;
  src_map_.assign(src.size(), ObjId());
  copySourceInputs(src);
}

void ModuleBuilder::reserve(int64_t objects, int64_t fanin_slots)
{
  assert(objects >= 0 && fanin_slots >= 0);
  module_.objs_.reserve(static_cast<size_t>(objects));
  module_.fanins_.reserve(static_cast<size_t>(fanin_slots));
}

void ModuleBuilder::hintDenseInstNames()
{
  if (!module_.inst_names_.isDense() && module_.inst_names_.empty()) {
    module_.inst_names_.beginDenseBuild();
  }
}

void ModuleBuilder::setNameInterner(NameInterner* names)
{
  names_ = names;
  mutable_names_ = names;
}

// Adding objects --------------------------------------------------------------

ObjId ModuleBuilder::addPi(NameId name, int width)
{
  if (!ok()) {
    return ObjId();
  }
  assert(module_.inputs_.size()
         < static_cast<size_t>(std::numeric_limits<int>::max()));
  const int port = static_cast<int>(module_.inputs_.size());
  const ObjId id = append(Op::kPi, width, {}, static_cast<ObjIndex>(port));
  if (id.isValid()) {
    module_.inputs_.push_back(id);
    module_.input_names_.push_back(name);
  }
  return id;
}

ObjId ModuleBuilder::addPo(NameId name, ObjId driver)
{
  if (!ok() || !checkFanins(std::span(&driver, 1))) {
    return ObjId();
  }
  assert(module_.outputs_.size()
         < static_cast<size_t>(std::numeric_limits<int>::max()));
  const int port = static_cast<int>(module_.outputs_.size());
  std::optional<BitRange> range;
  if (!name.isValid() && src_ != nullptr
      && port < std::ssize(src_->outputs())) {
    name = src_->outputName(port);
    range = src_->bitRange(src_->outputs()[port]);
  }
  const ObjId id = append(Op::kPo,
                          width(driver),
                          std::span(&driver, 1),
                          static_cast<ObjIndex>(port));
  if (id.isValid()) {
    module_.outputs_.push_back(id);
    module_.output_names_.push_back(name);
    if (range.has_value() && range->width() == module_.width(id)) {
      module_.assignBitRange(id, range);
    }
  }
  return id;
}

void ModuleBuilder::addTriPort(NameId name,
                               ObjId tri_net,
                               TriPortDir dir,
                               std::optional<BitRange> range)
{
  if (!ok()) {
    return;
  }
  if (isPlaceholder(tri_net) || !module_.isValid(tri_net)
      || module_.op(tri_net) != Op::kTriNet) {
    fail(absl::StrCat(
        "addTriPort(): object ", tri_net.value(), " is not a tri_net"));
    return;
  }
  assert(module_.tri_ports_.size()
         < static_cast<size_t>(std::numeric_limits<int>::max()));
  const int port = static_cast<int>(module_.tri_ports_.size());
  if (!name.isValid() && src_ != nullptr && port < src_->numTriPorts()) {
    const TriPort& src_port = src_->triPort(port);
    name = src_port.name;
    if (!range.has_value() && src_port.range.has_value()
        && src_port.range->width() == module_.width(tri_net)) {
      range = src_port.range;
    }
  }
  module_.tri_ports_.push_back(
      TriPort{.net = tri_net, .name = name, .dir = dir, .range = range});
}

void ModuleBuilder::addTriPin(ObjId owner,
                              int pin,
                              ObjId tri_net,
                              int net_lsb,
                              int pin_lsb,
                              int width)
{
  if (!ok()) {
    return;
  }
  if (isPlaceholder(owner) || !module_.isValid(owner)
      || module_.op(owner) != Op::kInst) {
    fail(
        absl::StrCat("addTriPin(): object ", owner.value(), " is not an Inst"));
    return;
  }
  if (isPlaceholder(tri_net) || !module_.isValid(tri_net)
      || module_.op(tri_net) != Op::kTriNet) {
    fail(absl::StrCat(
        "addTriPin(): object ", tri_net.value(), " is not a tri_net"));
    return;
  }
  assert(module_.tri_pins_.size()
         < static_cast<size_t>(std::numeric_limits<int>::max()));
  module_.tri_pins_.push_back(TriPin{
      .owner = owner,
      .net = tri_net,
      .pin = pin,
      .net_lsb = net_lsb,
      .pin_lsb = pin_lsb,
      .width = width,
  });
}

void ModuleBuilder::addTriPin(ObjId owner, int pin, ObjId tri_net)
{
  if (!ok()) {
    return;
  }
  const int w = (!isPlaceholder(tri_net) && module_.isValid(tri_net))
                    ? module_.width(tri_net)
                    : 0;
  addTriPin(owner, pin, tri_net, 0, 0, w);
}

bool ModuleBuilder::canAdd(Op op)
{
  return static_cast<int>(op) < kNumOps && op != Op::kPi && op != Op::kPo
         && op != Op::kConst && !isStateOut(op) && !isStateIn(op)
         && op != Op::kTriNet && op != Op::kTriDrive && !isReserved(op);
}

ObjId ModuleBuilder::add(Op op,
                         int width,
                         std::span<const ObjId> fanins,
                         uint32_t data)
{
  if (!ok()) {
    return ObjId();
  }
  if (!canAdd(op)) {
    fail(absl::StrCat("add() cannot create a '", opName(op), "' object"));
    return ObjId();
  }
  if (!checkFanins(fanins)) {
    return ObjId();
  }
  if (op == Op::kFan && !fanins.empty() && isPlaceholder(fanins[0])) {
    fail("add(): the owner of a kFan cannot be a placeholder");
    return ObjId();
  }
  return append(op, width, fanins, data);
}

ObjId ModuleBuilder::addConst(int width, uint32_t bits, uint32_t x_mask)
{
  assert(width >= 0);
  if (!ok()) {
    return ObjId();
  }
  if (width > kMaxInlineConstWidth) {
    fail(absl::StrCat("addConst(): width ",
                      width,
                      " is above ",
                      kMaxInlineConstWidth,
                      "; pass a ConstPool"));
    return ObjId();
  }
  const ObjId id = module_.size() >= kMaxObjects
                       ? ObjId()
                       : module_.appendInlineConst(width, bits, x_mask);
  if (!id.isValid()) {
    failTooLarge();
  }
  return id;
}

ObjId ModuleBuilder::addConst(ConstView value, ConstPool& pool)
{
  if (!ok()) {
    return ObjId();
  }
  if (value.width() <= kMaxInlineConstWidth) {
    const int n = value.numWords();
    return addConst(value.width(),
                    n == 0 ? 0 : static_cast<uint32_t>(value.bits()[0]),
                    n == 0 ? 0 : static_cast<uint32_t>(value.xMask()[0]));
  }
  const ConstId id = pool.intern(value.width(), value.bits(), value.xMask());
  if (!id.isValid()) {
    fail("addConst(): constant pool is read-only: cannot add a new constant",
         absl::StatusCode::kFailedPrecondition);
    return ObjId();
  }
  return append(Op::kConst, value.width(), {}, id.rawIndex());
}

ObjId ModuleBuilder::copyConst(const Module& from, ObjId obj)
{
  if (!ok()) {
    return ObjId();
  }
  if (!from.isValid(obj) || from.op(obj) != Op::kConst) {
    fail(absl::StrCat(
        "copyConst(): object ", obj.value(), " is not a constant"));
    return ObjId();
  }
  const ObjRecord& r = from.record(obj);
  return r.flags.inline_const
             ? addConst(r.width,
                        static_cast<uint32_t>(r.data),
                        static_cast<uint32_t>(r.fanin_begin))
             : append(Op::kConst, r.width, {}, r.data);  // pooled
}

ObjId ModuleBuilder::addRegisterOut(int width, RegClassId reg_class)
{
  if (!ok()) {
    return ObjId();
  }
  if (!reg_class.isValid()) {
    failInvalidRegClass("addRegisterOut()");
    return ObjId();
  }
  // The pair link (stateIn()) stays unset until addRegisterIn().
  const ObjId id = append(Op::kRegOut, width, {}, reg_class.rawIndex());
  ++open_pairs_;
  return id;
}

void ModuleBuilder::setRegisterClass(ObjId reg_out, RegClassId reg_class)
{
  if (!ok()) {
    return;
  }
  if (!checkStateOutTarget(
          reg_out, Op::kRegOut, "setRegisterClass()", PairLinkCheck::kAny)) {
    return;
  }
  if (!reg_class.isValid()) {
    failInvalidRegClass("setRegisterClass()");
    return;
  }
  module_.objs_[reg_out.value()].data = reg_class.rawIndex();
}

ObjId ModuleBuilder::addRegisterIn(ObjId reg_out, std::span<const ObjId> pins)
{
  if (!ok()) {
    return ObjId();
  }
  if (!checkStateOutTarget(
          reg_out, Op::kRegOut, "addRegisterIn()", PairLinkCheck::kUnlinked)) {
    return ObjId();
  }
  if (!checkFanins(pins)) {
    return ObjId();
  }
  const ObjId id
      = append(Op::kRegIn, module_.width(reg_out), pins, reg_out.value());
  module_.linkStateIn(reg_out, id);
  --open_pairs_;
  return id;
}

ObjId ModuleBuilder::addLoopOut(int width)
{
  if (!ok()) {
    return ObjId();
  }
  // The pair link (stateIn()) stays unset until addLoopIn().
  const ObjId id = append(Op::kLoopOut, width, {}, 0);
  ++open_pairs_;
  return id;
}

ObjId ModuleBuilder::addLoopIn(ObjId loop_out, ObjId driver)
{
  if (!ok()) {
    return ObjId();
  }
  if (!checkStateOutTarget(
          loop_out, Op::kLoopOut, "addLoopIn()", PairLinkCheck::kUnlinked)) {
    return ObjId();
  }
  if (!checkFanins(std::span(&driver, 1))) {
    return ObjId();
  }
  const int w = module_.width(loop_out);
  if (width(driver) != w) {
    fail(absl::StrCat("addLoopIn(): loop output ",
                      loop_out.value(),
                      " has width ",
                      w,
                      " but its driver has width ",
                      width(driver)));
    return ObjId();
  }
  const ObjId id
      = append(Op::kLoopIn, w, std::span(&driver, 1), loop_out.value());
  module_.linkStateIn(loop_out, id);
  --open_pairs_;
  return id;
}

ObjId ModuleBuilder::addTriNet(int width, TriNetKind kind)
{
  if (!ok()) {
    return ObjId();
  }
  return append(Op::kTriNet, width, {}, static_cast<ObjIndex>(kind));
}

ObjId ModuleBuilder::addTriDrive(ObjId tri_net, ObjId enable, ObjId data)
{
  if (!ok()) {
    return ObjId();
  }
  if (isPlaceholder(tri_net) || !module_.isValid(tri_net)
      || module_.op(tri_net) != Op::kTriNet) {
    fail(absl::StrCat(
        "addTriDrive(): object ", tri_net.value(), " is not a tri_net"));
    return ObjId();
  }
  const std::array<ObjId, 2> fanins = {enable, data};
  if (!checkFanins(fanins)) {
    return ObjId();
  }
  const int w = module_.width(tri_net);
  if (width(enable) != w) {
    fail(absl::StrCat("addTriDrive(): tri_net ",
                      tri_net.value(),
                      " has width ",
                      w,
                      " but enable has width ",
                      width(enable)));
    return ObjId();
  }
  if (width(data) != w) {
    fail(absl::StrCat("addTriDrive(): tri_net ",
                      tri_net.value(),
                      " has width ",
                      w,
                      " but data has width ",
                      width(data)));
    return ObjId();
  }
  return append(Op::kTriDrive, w, fanins, tri_net.value());
}

// Placeholders ----------------------------------------------------------------

ObjId ModuleBuilder::addPlaceholder(int width)
{
  assert(width >= 0);
  if (!ok()) {
    return ObjId();
  }
  const ObjIndex index = static_cast<ObjIndex>(placeholder_width_.size());
  if (index >= kPlaceholderBit - 1) {
    fail("too many placeholders", absl::StatusCode::kResourceExhausted);
    return ObjId();
  }
  placeholder_width_.push_back(width);
  placeholder_driver_.emplace_back();
  placeholder_has_piece_.push_back(0);
  return ObjId(kPlaceholderBit | index);
}

void ModuleBuilder::drivePlaceholder(ObjId placeholder, ObjId driver)
{
  if (!ok()) {
    return;
  }
  if (isPlaceholder(placeholder) && isKnown(placeholder) && isKnown(driver)) {
    const ObjIndex index = placeholderIndex(placeholder);
    if (width(driver) != placeholder_width_[index]) {
      fail(absl::StrCat("drivePlaceholder(): placeholder ",
                        index,
                        " has width ",
                        placeholder_width_[index],
                        " but its driver has width ",
                        width(driver)));
      return;
    }
  }
  drivePlaceholder(placeholder, 0, driver);
}

void ModuleBuilder::drivePlaceholder(ObjId placeholder, int lsb, ObjId driver)
{
  if (!ok()) {
    return;
  }
  if (!isPlaceholder(placeholder) || !isKnown(placeholder)) {
    fail(absl::StrCat(
        "drivePlaceholder(): ", placeholder.value(), " is not a placeholder"));
    return;
  }
  if (!isKnown(driver)) {
    fail(absl::StrCat("drivePlaceholder(): unknown driver ", driver.value()));
    return;
  }
  if (!isPlaceholder(driver) && isSink(module_.op(driver))) {
    fail(absl::StrCat("drivePlaceholder(): driver ",
                      driver.value(),
                      " (",
                      opName(module_.op(driver)),
                      ") does not carry a value"));
    return;
  }
  const ObjIndex index = placeholderIndex(placeholder);
  const int placeholder_width = placeholder_width_[index];
  const int driver_width = width(driver);
  if (driver_width == 0 || lsb < 0 || lsb > placeholder_width
      || driver_width > placeholder_width - lsb) {
    fail(absl::StrCat("drivePlaceholder(): bits [",
                      lsb,
                      ", ",
                      int64_t{lsb} + driver_width,
                      ") are outside placeholder ",
                      index,
                      " of width ",
                      placeholder_width));
    return;
  }
  if (placeholder_driver_[index].isValid()) {
    fail(absl::StrCat(
        "drivePlaceholder(): placeholder ", index, " is already resolved"));
    return;
  }
  if (lsb == 0 && driver_width == placeholder_width
      && !placeholder_has_piece_[index]) {
    placeholder_driver_[index] = driver;  // the common, whole-width case
    return;
  }
  placeholder_has_piece_[index] = 1;
  pieces_.push_back(Piece{.placeholder = index, .lsb = lsb, .driver = driver});
  if (isPlaceholder(driver)) {
    has_placeholder_fanins_ = true;  // it becomes a Concat fanin
  }
}

// Metadata & attributes -------------------------------------------------------

void ModuleBuilder::setModuleName(NameId name)
{
  module_.name_ = name;
}

void ModuleBuilder::setModuleAttributes(const ModuleAttributes& attributes)
{
  module_.attributes_ = attributes;
}

void ModuleBuilder::setModuleSourceLoc(SourceLoc loc)
{
  module_.source_loc_ = loc;
}

void ModuleBuilder::setNetName(ObjId id,
                               NameId name,
                               std::optional<BitRange> range)
{
  if (!ok()) {
    return;
  }
  if (!isKnown(id)) {
    fail(absl::StrCat("setNetName(): unknown object ", id.value()));
    return;
  }
  if (!name.isValid() && range.has_value()) {
    fail("setNetName(): bit range requires a valid net name");
    return;
  }
  if (isPlaceholder(id)) {
    const ObjIndex index = placeholderIndex(id);
    if (name.isValid() && placeholder_width_[index] == 0) {
      fail(absl::StrCat("setNetName(): width-0 placeholder ",
                        index,
                        " cannot have a net name"));
      return;
    }
    if (name.isValid() || !placeholder_names_.empty()) {
      placeholder_names_.emplace_back(
          index, NetIdentity{.name = name, .range = range});
    }
    return;
  }
  if (name.isValid() && module_.width(id) == 0) {
    fail(absl::StrCat("setNetName(): width-0 '",
                      opName(module_.op(id)),
                      "' object ",
                      id.value(),
                      " cannot have a net name"));
    return;
  }
  const Op op = module_.op(id);
  const bool is_port = op == Op::kPi || op == Op::kPo;
  if (name.isValid() && !is_port && !module_.hasAnyNetNames()
      && module_.net_names_.isDense() && module_.objs_.capacity() > 0) {
    module_.net_names_.reserve(module_.objs_.capacity());
  }
  // Clearing the name also clears the range.
  const bool clear_prior_range = !range.has_value() && module_.hasBitRanges()
                                 && module_.netName(id).isValid()
                                 && name.isValid();
  module_.assignNetName(id, name);
  if (range.has_value() || clear_prior_range) {
    module_.assignBitRange(id, range);
  }
}

void ModuleBuilder::setInstName(ObjId id, NameId name)
{
  if (!ok()) {
    return;
  }
  if (!isKnown(id)) {
    fail(absl::StrCat("setInstName(): unknown object ", id.value()));
    return;
  }
  if (isPlaceholder(id)) {
    fail(absl::StrCat("setInstName(): placeholder ",
                      placeholderIndex(id),
                      " cannot have an instance name"));
    return;
  }
  if (name.isValid() && !isInstanceOp(module_.op(id))) {
    fail(absl::StrCat("setInstName(): '",
                      opName(module_.op(id)),
                      "' object ",
                      id.value(),
                      " cannot have an instance name"));
    return;
  }
  if (name.isValid() && !module_.hasAnyInstNames()
      && module_.inst_names_.isDense() && module_.objs_.capacity() > 0) {
    module_.inst_names_.reserve(module_.objs_.capacity());
  }
  module_.assignInstName(id, name);
}

void ModuleBuilder::addObjAttributes(ObjId id, ObjAttributes attrs)
{
  if (!ok()) {
    return;
  }
  if (!isKnown(id)) {
    fail(absl::StrCat("addObjAttributes(): unknown object ", id.value()));
    return;
  }
  if (!attrs.any()) {
    return;
  }
  if (isPlaceholder(id)) {
    placeholder_attrs_.emplace_back(placeholderIndex(id), attrs);
    return;
  }
  if (attrs.frozenLocked() && module_.op(id) == Op::kBuf) {
    fail(
        "addObjAttributes(): cannot place frozen_locked on an Op::kBuf "
        "anchor");
    return;
  }
  module_.obj_attrs_[id.value()] |= attrs;
  module_.objs_[id.value()].flags.has_attr = true;
}

// Immediately attaches keep_value/frozen from `attrs` to `driver` if it can
// carry net protection directly, or wraps `driver` in a new Op::kBuf anchor.
ObjId ModuleBuilder::addNetAttributes(ObjId driver, ObjAttributes attrs)
{
  if (!ok()) {
    return ObjId();
  }
  if (!isKnown(driver)) {
    fail(absl::StrCat("addNetAttributes(): unknown object ", driver.value()));
    return ObjId();
  }
  const ObjAttributes net_protection = attrs.netProtectionAttrs();
  if (!net_protection.hasNetProtection()) {
    return driver;
  }
  if (isPlaceholder(driver) || !module_.driverCarriesNetProtection(driver)) {
    return wrapInProtectedBuf(driver, net_protection, "addNetAttributes()");
  }
  // Also rejects frozen_locked when `driver` is already an Op::kBuf.
  addObjAttributes(driver, net_protection);
  return ok() ? driver : ObjId();
}

void ModuleBuilder::setObjSourceLoc(ObjId id, SourceLoc loc)
{
  if (!ok()) {
    return;
  }
  if (!isKnown(id)) {
    fail(absl::StrCat("setObjSourceLoc(): unknown object ", id.value()));
    return;
  }
  if (isPlaceholder(id)) {
    if (loc.isValid() || !placeholder_locs_.empty()) {
      placeholder_locs_.emplace_back(placeholderIndex(id), loc);
    }
    return;
  }
  if (loc.isValid() && !module_.hasObjSourceLocs()
      && module_.obj_locs_.isDense() && module_.objs_.capacity() > 0) {
    module_.obj_locs_.reserve(module_.objs_.capacity());
  }
  module_.assignObjSourceLoc(id, loc);
}

// Reading back added objects --------------------------------------------------

int ModuleBuilder::width(ObjId id) const
{
  if (!isKnown(id)) {
    return 0;
  }
  return isPlaceholder(id) ? placeholder_width_[placeholderIndex(id)]
                           : module_.width(id);
}

bool ModuleBuilder::driverCarriesNetProtection(ObjId id) const
{
  return !isPlaceholder(id) && module_.isValid(id)
         && module_.driverCarriesNetProtection(id);
}

// Finish pipeline -------------------------------------------------------------

absl::StatusOr<Module> ModuleBuilder::finish() &&
{
  absl::StatusOr<Module> built = finishImpl();
  if (!built.ok()) {
    return built.status();
  }
  flushPendingObserverEvents(*built);
  return built;
}

// Finalizes a rebuild, checks port-interface stability and well-formedness,
// atomically replaces module `id` in `design`, and returns the source-to-new
// IdRemap.
absl::StatusOr<IdRemap> ModuleBuilder::install(Design& design, ModId id) &&
{
  if (src_ == nullptr) {
    return absl::FailedPreconditionError(
        "install() needs a builder made from a source module");
  }
  if (!id.isValid()
      || id.value() >= static_cast<uint32_t>(design.numModules())) {
    return absl::InvalidArgumentError(
        absl::StrCat("install(): module ", id.value(), " does not exist"));
  }
  if (design.module(id).isRemoved()) {
    return absl::FailedPreconditionError(
        absl::StrCat("install(): module ", id.value(), " is removed"));
  }
  // Read-only use: ranks competing net names without interning new ones.
  if (names_ == nullptr) {
    names_ = &design.names();
  }
  absl::StatusOr<Module> built = finishImpl();
  if (!built.ok()) {
    return built.status();
  }
  std::vector<ObjId> src_map = std::move(src_map_);
  Module& module = *built;
  const Module& old = design.module(id);
  if (!samePortWidths(module, module.inputs(), old, old.inputs())) {
    return absl::InvalidArgumentError(absl::StrCat(
        "install(): the inputs of module ", id.value(), " would change"));
  }
  if (!samePortWidths(module, module.outputs(), old, old.outputs())) {
    return absl::InvalidArgumentError(absl::StrCat(
        "install(): the outputs of module ", id.value(), " would change"));
  }
  if (!sameTriPorts(module, old)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "install(): the tri_ports of module ", id.value(), " would change"));
  }
  if (design.options().check_well_formed) {
    if (absl::Status status = checkWellFormed(design, module); !status.ok()) {
      return status;
    }
  }
  // replaceModule() sets the revision to the old one plus one.
  if (absl::Status status = design.replaceModule(id, std::move(module));
      !status.ok()) {
    return status;
  }
  IdRemap remap(std::move(src_map));
  if (observer_ != nullptr) {
    observer_->onRemap(remap);
    flushPendingObserverEvents(design.module(id));
  }
  return remap;
}

// Finalizes the module in a fixed order:
//   1. Carry the tri_ports of a rebuild.
//   2. Protected nets: give each its protection and name, assemble pieces, and
//      fill undriven placeholders.
//   3. Aliases: resolve placeholders and plain kBufs, give their names to
//      unprotected nets and then to registers, and replace them.
//   4. Check the port names, and carry and sort the tri_pins.
//   5. Set isOrdered(), or cut combinational cycles.
//   6. Stamp the kLoopOuts and readers of frozen_locked nets.
// Kept non-&& so install() can safely move src_map_ after finalizing module_.
absl::StatusOr<Module> ModuleBuilder::finishImpl()
{
  if (!ok()) {
    return error();
  }
  if (open_pairs_ != 0) {
    return absl::InvalidArgumentError(
        absl::StrCat(open_pairs_, " register or loop output(s) have no input"));
  }
  if (!carryCopiedTriPorts() || !checkPlaceholderCycles()) {
    return error();
  }
  const std::vector<DeclaredNet> nets = takeDeclaredNets();
  if (!placeProtectedNets(nets) || !assemblePiecewisePlaceholders(nets)
      || !fillUndrivenPlaceholders(nets)) {
    return error();
  }
  if (!placeholder_width_.empty() || buf_count_ != 0) {
    const Aliases aliases = resolveAliases();
    if (aliases.size() != 0) {
      nameByAliases(aliases, nets);
      nameRegistersByPieces(aliases, nets);
      replaceAliases(aliases);
    }
  }
  if (!checkPortNames()) {
    return error();
  }
  if (!carryCopiedTriPins()) {
    return error();
  }
  if (!module_.tri_pins_.empty()) {
    std::ranges::stable_sort(module_.tri_pins_, triPinLess);
  }
  // Without placeholder fanins, every fanin ID is strictly smaller than its
  // reader ID, and bypassing plain kBuf chains can only decrease fanin IDs.
  if (!has_placeholder_fanins_) {
    assert(faninsAreOrdered());
    module_.ordered_ = true;
  } else if (faninsAreOrdered()) {
    module_.ordered_ = true;
  } else {
    cutCombinationalLoops();
    if (!ok()) {
      return error();
    }
  }
  module_.stampLockedNets();
  module_.repackTables();
  ++module_.revision_;
  return std::move(module_);
}

bool ModuleBuilder::carryCopiedTriPorts()
{
  if (src_ == nullptr || !module_.tri_ports_.empty() || !src_->hasTriPorts()) {
    return true;
  }
  const int n = src_->numTriPorts();
  for (int i = 0; i < n; ++i) {
    const TriPort& tp = src_->triPort(i);
    const ObjId net = copyOf(tp.net);
    if (!net.isValid()) {
      fail(absl::StrCat("finish(): tri_port ",
                        i,
                        " refers to tri_net ",
                        tp.net.value(),
                        " which was not copied"));
      return false;
    }
    addTriPort(tp.name, net, tp.dir, tp.range);
    if (!ok()) {
      return false;
    }
  }
  return true;
}

// Finish: protected nets ------------------------------------------------------

bool ModuleBuilder::checkPlaceholderCycles()
{
  const size_t num_placeholders = placeholder_driver_.size();
  std::vector<ObjIndex> seen_from(num_placeholders, 0);  // 1-based start
  for (ObjIndex i = 0; i < num_placeholders; ++i) {
    ObjId current(kPlaceholderBit | i);
    while (isPlaceholder(current)
           && seen_from[placeholderIndex(current)] == 0) {
      seen_from[placeholderIndex(current)] = i + 1;
      current = placeholder_driver_[placeholderIndex(current)];
    }
    if (isPlaceholder(current)
        && seen_from[placeholderIndex(current)] == i + 1) {
      fail(absl::StrCat(
          "placeholder ", i, " resolves to itself through a cycle"));
      return false;
    }
  }
  return true;
}

std::vector<ModuleBuilder::DeclaredNet> ModuleBuilder::takeDeclaredNets()
{
  std::vector<DeclaredNet> nets;
  if (placeholder_names_.empty() && placeholder_attrs_.empty()
      && placeholder_locs_.empty()) {
    return nets;
  }
  nets.resize(placeholder_width_.size());
  for (const auto& [index, net] : placeholder_names_) {
    nets[index].name = net.name;
    nets[index].range = net.range;
  }
  for (const auto& [index, attrs] : placeholder_attrs_) {
    nets[index].protection |= attrs.netProtectionAttrs();
  }
  for (const auto& [index, loc] : placeholder_locs_) {
    nets[index].loc = loc;
  }
  placeholder_names_ = {};
  placeholder_attrs_ = {};
  placeholder_locs_ = {};
  return nets;
}

bool ModuleBuilder::placeProtectedNets(std::span<const DeclaredNet> nets)
{
  if (std::ranges::none_of(nets, &DeclaredNet::isProtected)) {
    return true;
  }
  const std::vector<DirectReaderCount> direct_readers = countDirectReaders();
  for (ObjIndex i = 0; i < nets.size() && ok(); ++i) {
    if (ObjId& driver = placeholder_driver_[i];
        nets[i].isProtected() && driver.isValid()) {
      driver = placeProtectedNet(driver, nets[i], direct_readers);
    }
  }
  for (Piece& piece : pieces_) {
    if (!ok()) {
      break;
    }
    if (const DeclaredNet& net = nets[piece.placeholder]; net.isProtected()) {
      piece.driver
          = placeProtectedNet(piece.driver,
                              pieceOf(net,
                                      placeholder_width_[piece.placeholder],
                                      piece.lsb,
                                      width(piece.driver)),
                              direct_readers);
    }
  }
  return ok();
}

ObjId ModuleBuilder::placeProtectedNet(
    ObjId driver,
    const DeclaredNet& net,
    std::span<const DirectReaderCount> direct_readers)
{
  if (canProtectInPlace(driver, net.name.isValid(), direct_readers)) {
    addObjAttributes(driver, net.protection);
  } else {
    driver = wrapInProtectedBuf(driver, net.protection, "addObjAttributes()");
  }
  if (!ok()) {
    return ObjId();
  }
  setIdentity(driver, net);
  return driver;
}

std::vector<ModuleBuilder::DirectReaderCount>
ModuleBuilder::countDirectReaders() const
{
  const ObjIndex num_objs = module_.size();
  std::vector<DirectReaderCount> direct_readers(num_objs,
                                                DirectReaderCount::kNone);
  auto recordDirectReader = [&](ObjId driver) {
    if (!driver.isValid() || isPlaceholder(driver)
        || driver.value() >= num_objs) {
      return;
    }
    DirectReaderCount& count = direct_readers[driver.value()];
    count = count == DirectReaderCount::kNone ? DirectReaderCount::kOne
                                              : DirectReaderCount::kMultiple;
  };

  for (ObjIndex i = 0; i < num_objs; ++i) {
    const ObjRecord& r = module_.objs_[i];
    if (r.flags.dead || r.op == Op::kFan) {
      continue;
    }
    for (const ObjId fanin :
         Module::faninSpan(r, std::span<const ObjId>(module_.fanins_))) {
      recordDirectReader(fanin);
    }
  }
  for (const ObjId driver : placeholder_driver_) {
    recordDirectReader(driver);
  }
  for (const Piece& piece : pieces_) {
    recordDirectReader(piece.driver);
  }
  return direct_readers;
}

// A named driver must be a port or already protected: it has its final name
// then. A port always counts as named, so that a missing port name is reported
// and not filled in.
bool ModuleBuilder::canProtectInPlace(
    ObjId driver,
    bool named_net,
    std::span<const DirectReaderCount> direct_readers) const
{
  if (!driverCarriesNetProtection(driver)
      || module_.op(driver) == Op::kTriNet) {
    return false;
  }
  const bool is_port = module_.op(driver) == Op::kPi;
  const bool named = is_port || module_.netName(driver).isValid();
  return !(named && named_net) && driver.value() < direct_readers.size()
         && direct_readers[driver.value()] == DirectReaderCount::kOne
         && (!named || is_port || module_.objAttributes(driver).netAnchored());
}

ObjId ModuleBuilder::wrapInProtectedBuf(ObjId driver,
                                        ObjAttributes net_protection,
                                        const char* caller)
{
  if (net_protection.frozenLocked()) {
    fail(absl::StrCat(caller,
                      ": cannot place frozen_locked on an Op::kBuf anchor"));
    return ObjId();
  }
  const ObjId buf = add(Op::kBuf, width(driver), {driver});
  if (!ok()) {
    return ObjId();
  }
  addObjAttributes(buf, net_protection);
  return ok() ? buf : ObjId();
}

ModuleBuilder::DeclaredNet ModuleBuilder::pieceOf(DeclaredNet net,
                                                  int net_width,
                                                  int lsb,
                                                  int width)
{
  if (!net.name.isValid() || width == net_width) {
    return net;
  }
  if (net.range.has_value() && net.range->width() != net_width) {
    net.range.reset();
  }
  const BitRange range = sliceRange(net.range, lsb, width);
  net.range = range;
  if (width == 1 && mutable_names_ != nullptr && mutable_names_->isWritable()
      && names_->contains(net.name)) {
    net.name = mutable_names_->intern(
        absl::StrCat(names_->name(net.name), "[", range.right(), "]"));
    net.range.reset();
  }
  return net;
}

void ModuleBuilder::setIdentity(ObjId id, const DeclaredNet& net)
{
  if (net.name.isValid()) {
    assert(!module_.netName(id).isValid());
    module_.assignNetName(id, net.name);
    if (net.range.has_value()) {
      module_.assignBitRange(id, net.range);
    }
  }
  if (net.loc.isValid() && !module_.objSourceLoc(id).isValid()) {
    module_.assignObjSourceLoc(id, net.loc);
  }
}

bool ModuleBuilder::assemblePiecewisePlaceholders(
    std::span<const DeclaredNet> nets)
{
  if (pieces_.empty()) {
    return true;
  }
  const auto fillGap = [&](ObjIndex index, int lsb, int gap_width) {
    if (!allow_undriven_) {
      fail(absl::StrCat("bits [",
                        lsb,
                        ", ",
                        int64_t{lsb} + gap_width,
                        ") of placeholder ",
                        index,
                        " are never driven"));
      return ObjId();
    }
    const ObjId obj = append(Op::kUndriven, gap_width, {}, 0);
    return obj.isValid() && !nets.empty() && nets[index].isProtected()
               ? placeProtectedNet(obj,
                                   pieceOf(nets[index],
                                           placeholder_width_[index],
                                           lsb,
                                           gap_width),
                                   {})
               : obj;
  };

  // Piecewise placeholders: one LSB-first Concat each, gaps filled.
  std::ranges::sort(pieces_, [](const Piece& a, const Piece& b) {
    return a.placeholder != b.placeholder ? a.placeholder < b.placeholder
                                          : a.lsb < b.lsb;
  });
  std::vector<ObjId> parts;
  const int64_t num_pieces = std::ssize(pieces_);
  int64_t i = 0;
  while (i < num_pieces) {
    const ObjIndex index = pieces_[i].placeholder;
    const int placeholder_width = placeholder_width_[index];
    parts.clear();
    int next_bit = 0;
    for (; i < num_pieces && pieces_[i].placeholder == index; ++i) {
      const Piece& piece = pieces_[i];
      if (piece.lsb < next_bit) {
        fail(absl::StrCat("bit ",
                          piece.lsb,
                          " of placeholder ",
                          index,
                          " is driven more than once"));
        return false;
      }
      if (piece.lsb > next_bit) {
        const ObjId gap = fillGap(index, next_bit, piece.lsb - next_bit);
        if (!gap.isValid()) {
          return false;
        }
        parts.push_back(gap);
      }
      parts.push_back(piece.driver);
      next_bit = piece.lsb + width(piece.driver);
    }
    if (next_bit < placeholder_width) {
      const ObjId gap = fillGap(index, next_bit, placeholder_width - next_bit);
      if (!gap.isValid()) {
        return false;
      }
      parts.push_back(gap);
    }
    placeholder_driver_[index]
        = parts.size() == 1 ? parts[0]
                            : append(Op::kConcat, placeholder_width, parts, 0);
    if (!ok()) {
      return false;
    }
  }
  return true;
}

bool ModuleBuilder::fillUndrivenPlaceholders(std::span<const DeclaredNet> nets)
{
  // Placeholders that nothing drives at all.
  std::vector<uint8_t> referenced;
  if (allow_undriven_) {
    referenced.assign(placeholder_width_.size(), 0);
    auto markIfPlaceholder = [&](ObjId id) {
      if (isPlaceholder(id)) {
        referenced[placeholderIndex(id)] = 1;
      }
    };
    for (const ObjId driver : placeholder_driver_) {
      markIfPlaceholder(driver);
    }
    for (const Piece& piece : pieces_) {
      markIfPlaceholder(piece.driver);
    }
    for (const ObjId fanin : module_.fanins_) {
      markIfPlaceholder(fanin);
    }
  }
  for (ObjIndex index = 0; index < placeholder_width_.size(); ++index) {
    if (placeholder_driver_[index].isValid()) {
      continue;
    }
    if (!allow_undriven_) {
      fail(absl::StrCat("placeholder ", index, " is never resolved"));
      return false;
    }
    const bool is_protected = !nets.empty() && nets[index].isProtected();
    if (referenced[index] || is_protected) {
      ObjId obj = append(Op::kUndriven, placeholder_width_[index], {}, 0);
      if (obj.isValid() && is_protected) {
        obj = placeProtectedNet(obj, nets[index], {});
      }
      if (!ok() || !obj.isValid()) {
        return false;
      }
      placeholder_driver_[index] = obj;
    }
  }
  return true;
}

// Finish: aliases -------------------------------------------------------------

size_t ModuleBuilder::Aliases::slot(ObjId id) const
{
  return isPlaceholder(id) ? size_t{placeholderIndex(id)}
                           : num_placeholders + id.value();
}

ObjId ModuleBuilder::Aliases::at(size_t i) const
{
  return i < num_placeholders
             ? ObjId(kPlaceholderBit | static_cast<ObjIndex>(i))
             : bufs[i - num_placeholders];
}

ObjId ModuleBuilder::Aliases::resolve(ObjId id) const
{
  if (!id.isValid()) {
    return id;
  }
  const size_t i = slot(id);
  return i < driver.size() && driver[i].isValid() ? driver[i] : id;
}

std::pair<ObjId, int> ModuleBuilder::Aliases::follow(ObjId id) const
{
  const bool is_alias = id.isValid() && contains(id);
  return {resolve(id), is_alias ? depth[slot(id)] : 0};
}

inline ObjId ModuleBuilder::bufDriver(ObjId id) const
{
  if (module_.op(id) != Op::kBuf || module_.faninCount(id) != 1) {
    return ObjId();
  }
  const ObjId driver = module_.fanin(id, 0);
  if (module_.width(id) <= 0 || width(driver) != module_.width(id)
      || (!isPlaceholder(driver) && isSink(module_.op(driver)))) {
    return ObjId();
  }
  return driver;
}

ModuleBuilder::Aliases ModuleBuilder::resolveAliases()
{
  Aliases aliases;
  aliases.num_placeholders = placeholder_driver_.size();
  aliases.driver = std::move(placeholder_driver_);
  if (buf_count_ != 0) {
    for (const ObjId id : module_.objects()) {
      if (module_.op(id) == Op::kBuf && !module_.objAttributes(id).any()
          && bufDriver(id).isValid()) {
        aliases.bufs.push_back(id);
      }
    }
  }
  if (!aliases.bufs.empty()) {
    aliases.driver.resize(aliases.num_placeholders + module_.size());
    for (const ObjId buf : aliases.bufs) {
      aliases.driver[aliases.slot(buf)] = module_.fanin(buf, 0);
    }
  }
  aliases.depth.assign(aliases.driver.size(), 0);

  constexpr int kVisiting = -1;
  constexpr int kStays = -2;  // a kBuf on or behind a ring
  const auto keep_buf = [&](ObjId buf) {
    aliases.driver[aliases.slot(buf)] = ObjId();
    aliases.depth[aliases.slot(buf)] = kStays;
  };
  std::vector<ObjId> chain;
  for (size_t i = 0; i < aliases.size(); ++i) {
    const ObjId start = aliases.at(i);
    while (aliases.contains(start) && aliases.depth[aliases.slot(start)] == 0) {
      if (const ObjId next = aliases.driver[aliases.slot(start)];
          !aliases.contains(next)
          && (aliases.bufs.empty() || module_.op(next) != Op::kBuf)) {
        aliases.depth[aliases.slot(start)] = 1;  // the usual case
        break;
      }
      chain.clear();
      ObjId cur = start;
      while (true) {
        const size_t slot = aliases.slot(cur);
        if (!aliases.contains(cur) || aliases.depth[slot] != 0) {
          break;
        }
        aliases.depth[slot] = kVisiting;
        chain.push_back(cur);
        cur = aliases.driver[slot];
      }
      if (aliases.contains(cur)
          && aliases.depth[aliases.slot(cur)] == kVisiting) {
        // A ring has a kBuf. Without its kBufs, the placeholders end somewhere.
        for (const ObjId id : chain) {
          if (isPlaceholder(id)) {
            aliases.depth[aliases.slot(id)] = 0;  // walk again
          } else {
            keep_buf(id);
          }
        }
        continue;
      }
      ObjId driver = aliases.resolve(cur);
      int depth = aliases.contains(cur) ? aliases.depth[aliases.slot(cur)] : 0;
      const size_t end = aliases.slot(driver);
      const bool behind_ring
          = end < aliases.depth.size() && aliases.depth[end] == kStays;
      for (const ObjId id : std::views::reverse(chain)) {
        if (behind_ring && !isPlaceholder(id)) {
          keep_buf(id);
          driver = id;
          depth = 0;
          continue;
        }
        aliases.driver[aliases.slot(id)] = driver;
        aliases.depth[aliases.slot(id)] = ++depth;
      }
    }
  }
  return aliases;
}

void ModuleBuilder::nameByAliases(const Aliases& aliases,
                                  std::span<const DeclaredNet> nets)
{
  // Offer `i` comes from alias `i`.
  const auto name_of = [&](size_t i) {
    if (i < aliases.num_placeholders) {
      return nets.empty() ? NameId() : nets[i].name;
    }
    return module_.netName(aliases.at(i));
  };
  const auto range_of = [&](size_t i) {
    return i < aliases.num_placeholders ? nets[i].range
                                        : module_.bitRange(aliases.at(i));
  };
  const auto loc_of = [&](size_t i) {
    if (i < aliases.num_placeholders) {
      return nets.empty() ? SourceLoc() : nets[i].loc;
    }
    return module_.objSourceLoc(aliases.at(i));
  };
  // A placeholder also describes the constant, kUndriven, or kLoopOut that it
  // is bound to. A plain kBuf only reads it.
  const auto driver_of = [&](size_t i) {
    const ObjId driver = aliases.driver[aliases.slot(aliases.at(i))];
    if (!driver.isValid() || isPlaceholder(driver)
        || module_.width(driver) == 0) {
      return ObjId();
    }
    const Op op = module_.op(driver);
    return i < aliases.num_placeholders || op == Op::kRegOut
                   || aliasMayNameNet(op)
               ? driver
               : ObjId();
  };
  const auto rank = [&](size_t i, NameId name) {
    return NetNameCandidate{
        .name = name,
        .loc = loc_of(i),
        .alias_depth = aliases.depth[aliases.slot(aliases.at(i))],
        .tie_breaker = i,
    };
  };
  if (observer_ != nullptr) {
    // flushPendingObserverEvents() skips the names that were kept.
    for (size_t i = 0; i < aliases.size(); ++i) {
      const ObjId driver = aliases.resolve(aliases.at(i));
      if (const NameId name = name_of(i);
          name.isValid() && driver.isValid() && !isPlaceholder(driver)) {
        pending_alias_drops_.emplace_back(driver, name);
      }
    }
  }
  awardBestOffers(
      module_.size(),
      aliases.size(),
      names_,
      [&](size_t i) {
        const ObjId driver = name_of(i).isValid() ? driver_of(i) : ObjId();
        return driver.isValid() && module_.op(driver) != Op::kPi
                       && module_.op(driver) != Op::kTriNet
                       && !module_.netName(driver).isValid()
                       && !module_.objAttributes(driver).netAnchored()
                   ? driver
                   : ObjId();
      },
      [&](size_t i) { return rank(i, name_of(i)); },
      [&](ObjId driver, size_t i) {
        setIdentity(driver,
                    {
                        .name = name_of(i),
                        .range = range_of(i),
                        .loc = loc_of(i),
                        .protection = ObjAttributes(),
                    });
      });
  awardBestOffers(
      module_.size(),
      aliases.size(),
      names_,
      [&](size_t i) {
        const ObjId driver = loc_of(i).isValid() ? driver_of(i) : ObjId();
        return driver.isValid() && !module_.objSourceLoc(driver).isValid()
                   ? driver
                   : ObjId();
      },
      [&](size_t i) { return rank(i, NameId()); },
      [&](ObjId driver, size_t i) {
        module_.assignObjSourceLoc(driver, loc_of(i));
      });
}

void ModuleBuilder::nameRegistersByPieces(const Aliases& aliases,
                                          std::span<const DeclaredNet> nets)
{
  const auto bus_of = [&](size_t i) {
    return aliases.resolve(ObjId(kPlaceholderBit | pieces_[i].placeholder));
  };
  for (const bool direct : {true, false}) {
    // What drives piece `i`, and the number of aliases on the way.
    const auto source_of = [&](size_t i) -> std::pair<ObjId, int> {
      const auto [driver, num_aliases] = aliases.follow(pieces_[i].driver);
      if (direct) {
        return {driver, num_aliases};
      }
      const auto [buf_driver, num_more] = aliases.follow(bufDriver(driver));
      return {buf_driver, num_aliases + num_more};
    };
    const auto target = [&](size_t i) {
      const ObjId reg = source_of(i).first;
      return reg.isValid() && module_.op(reg) == Op::kRegOut
                     && module_.width(reg) == width(pieces_[i].driver)
                     && !module_.netName(reg).isValid()
                     && !module_.objAttributes(reg).netAnchored()
                     && module_.op(bus_of(i)) == Op::kConcat
                     && module_.netName(bus_of(i)).isValid()
                 ? reg
                 : ObjId();
    };
    const auto rank = [&](size_t i) {
      const DeclaredNet declared
          = nets.empty() ? DeclaredNet() : nets[pieces_[i].placeholder];
      // A bus that got its name from another alias is one step further away.
      return NetNameCandidate{
          .name = module_.netName(bus_of(i)),
          .loc = module_.objSourceLoc(bus_of(i)),
          .constraint_rank = netNameConstraintRank(declared.protection),
          .alias_depth
          = (declared.name.isValid() ? 0 : 1) + source_of(i).second,
          .tie_breaker = i,
      };
    };
    const auto name_it = [&](ObjId reg, size_t i) {
      const ObjId bus = bus_of(i);
      setIdentity(reg,
                  pieceOf(
                      {
                          .name = module_.netName(bus),
                          .range = module_.bitRange(bus),
                          .loc = module_.objSourceLoc(bus),
                          .protection = ObjAttributes(),
                      },
                      module_.width(bus),
                      pieces_[i].lsb,
                      module_.width(reg)));
    };
    awardBestOffers(
        module_.size(), pieces_.size(), names_, target, rank, name_it);
  }
}

void ModuleBuilder::replaceAliases(const Aliases& aliases)
{
  for (const ObjRecord& r : module_.objs_) {
    for (ObjId& fanin : Module::faninSpan(r, std::span(module_.fanins_))) {
      if (isPlaceholder(fanin) || !aliases.bufs.empty()) {
        fanin = aliases.resolve(fanin);
      }
    }
  }
  for (ObjId& copy : src_map_) {
    copy = aliases.resolve(copy);
  }
  for (const ObjId buf : aliases.bufs) {
    if (aliases.contains(buf)) {
      if (module_.netName(buf).isValid()) {
        module_.assignNetName(buf, NameId());  // clears the range too
      } else if (module_.hasBitRanges()) {
        module_.assignBitRange(buf, std::nullopt);
      }
      if (module_.objs_[buf.value()].flags.has_loc) {
        module_.assignObjSourceLoc(buf, SourceLoc());
      }
      module_.objs_[buf.value()].flags.dead = true;
    }
  }
}

// Finish: ports, order, and events --------------------------------------------

bool ModuleBuilder::checkPortNames()
{
  if (absl::Status status = lir::checkPortNames(module_); !status.ok()) {
    fail(std::string(status.message()));
    return false;
  }
  return true;
}

bool ModuleBuilder::carryCopiedTriPins()
{
  if (copied_tri_pin_owners_.empty()) {
    return true;
  }
  absl::flat_hash_set<ObjIndex> explicit_owners;
  if (!module_.tri_pins_.empty()) {
    explicit_owners.reserve(module_.tri_pins_.size());
    for (const TriPin& pin : module_.tri_pins_) {
      explicit_owners.insert(pin.owner.value());
    }
  }
  for (const auto& [src_owner, new_owner] : copied_tri_pin_owners_) {
    if (explicit_owners.contains(new_owner.value())) {
      continue;
    }
    for (const TriPin& p : src_->triPinsOf(src_owner)) {
      const ObjId new_net = copyOf(p.net);
      if (!new_net.isValid()) {
        fail(absl::StrCat("finish(): tri_pin ",
                          p.pin,
                          " of instance ",
                          src_owner.value(),
                          " refers to tri_net ",
                          p.net.value(),
                          " which was not copied"));
        return false;
      }
      addTriPin(new_owner, p.pin, new_net, p.net_lsb, p.pin_lsb, p.width);
      if (!ok()) {
        return false;
      }
    }
  }
  return true;
}

bool ModuleBuilder::faninsAreOrdered() const
{
  for (const ObjId id : module_.objects()) {
    if (module_.isDead(id)) {
      continue;
    }
    for (const ObjId fanin : module_.fanins(id)) {
      if (fanin.value() >= id.value()) {
        return false;
      }
    }
  }
  return true;
}

// Breaks every combinational cycle via an iterative DFS over fanins: each back
// edge `u -> w` is cut by inserting (or reusing) a kLoopOut/kLoopIn pair on
// `w` and rewiring `u`'s fanin slot to the kLoopOut.
void ModuleBuilder::cutCombinationalLoops()
{
  std::vector<ObjRecord>& objs = module_.objs_;
  std::vector<ObjId>& fanins = module_.fanins_;
  const ObjIndex initial_size = static_cast<ObjIndex>(objs.size());

  enum class VisitState : uint8_t
  {
    kNew,
    kOpen,
    kDone,
  };
  std::vector<VisitState> state(initial_size, VisitState::kNew);
  std::vector<ObjId> loop_out_of(initial_size);
  struct Frame
  {
    ObjIndex id = 0;
    int next = 0;
  };
  std::vector<Frame> stack;

  for (ObjIndex root = 0; root < initial_size && ok(); ++root) {
    if (state[root] != VisitState::kNew || objs[root].flags.dead
        || objs[root].op == Op::kInst) {
      continue;
    }
    state[root] = VisitState::kOpen;
    stack.push_back(Frame{.id = root, .next = 0});
    while (!stack.empty() && ok()) {
      const ObjIndex u = stack.back().id;
      const int count = module_.faninCount(ObjId(u));
      if (stack.back().next >= count) {
        state[u] = VisitState::kDone;
        stack.pop_back();
        continue;
      }
      const int k = stack.back().next++;
      const ObjIndex slot
          = Module::firstFaninSlot(objs[u]) + static_cast<ObjIndex>(k);
      const ObjId w = fanins[slot];
      if (!w.isValid() || w.value() >= initial_size
          || objs[w.value()].flags.dead) {
        continue;
      }
      ObjId target = w;
      if (state[target.value()] == VisitState::kNew
          && objs[w.value()].op == Op::kFan && module_.faninCount(w) == 1) {
        const ObjId owner = module_.fanin(w, 0);
        if (owner.isValid() && owner.value() < initial_size
            && state[owner.value()] == VisitState::kOpen) {
          target = owner;
        }
      }
      const VisitState target_state = state[target.value()];
      if (target_state == VisitState::kNew) {
        state[w.value()] = VisitState::kOpen;
        stack.push_back(Frame{.id = w.value(), .next = 0});
        continue;
      }
      if (target_state != VisitState::kOpen) {
        continue;
      }
      // Back edge: cut `u -> w` with a loop pair. A Fan's link to its owner
      // and an instance (width 0) are not wires; another edge gets cut.
      if (objs[u].op == Op::kFan || objs[w.value()].width == 0) {
        continue;
      }
      ObjId& loop_out = loop_out_of[w.value()];
      if (!loop_out.isValid()) {
        loop_out = addLoopOut(objs[w.value()].width);
        if (!loop_out.isValid()) {
          return;
        }
        if (!addLoopIn(loop_out, w).isValid()) {
          return;
        }
        // Relay driver net protection onto the unnamed loop_out so downstream
        // readers see the same net constraints.
        addObjAttributes(loop_out,
                         module_.objAttributes(w).netProtectionAttrs());
      }
      fanins[slot] = loop_out;
    }
  }
}

void ModuleBuilder::flushPendingObserverEvents(const Module& module) const
{
  if (observer_ == nullptr) {
    return;
  }
  for (const auto& [survivor, dropped] : pending_alias_drops_) {
    if (!module.isValid(survivor) || module.isDead(survivor)) {
      continue;
    }
    const NameId kept
        = module.width(survivor) > 0 ? module.netName(survivor) : NameId();
    if (dropped.isValid() && dropped != kept) {
      observer_->onAliasDropped(survivor, dropped, kept);
    }
  }
}

// Rebuild & copy --------------------------------------------------------------

ObjId ModuleBuilder::input(int port) const
{
  return src_ != nullptr && port >= 0 && port < std::ssize(module_.inputs_)
             ? module_.inputs_[port]
             : ObjId();
}

void ModuleBuilder::copySourceInputs(const Module& src)
{
  const int num_inputs = static_cast<int>(src.inputs().size());
  for (int port = 0; port < num_inputs; ++port) {
    const ObjId pi = src.inputs()[port];
    const ObjId id = addPi(src.inputName(port), src.width(pi));
    if (!id.isValid()) {
      return;
    }
    src_map_[pi.value()] = id;
    copySourceMetadata(pi, id, /*copy_net_name=*/false);
  }
}

void ModuleBuilder::copySourceMetadata(ObjId src_obj,
                                       ObjId dst_obj,
                                       bool copy_net_name)
{
  const std::optional<BitRange> range = src_->bitRange(src_obj);
  if (copy_net_name) {
    if (const NameId net_name = src_->netName(src_obj); net_name.isValid()) {
      setNetName(dst_obj, net_name, range);
    }
  } else if (range.has_value()) {
    if (const NameId dst_name = module_.netName(dst_obj); dst_name.isValid()) {
      setNetName(dst_obj, dst_name, range);
    }
  }
  if (const NameId inst_name = src_->instName(src_obj); inst_name.isValid()) {
    setInstName(dst_obj, inst_name);
  }
  addObjAttributes(dst_obj, src_->objAttributes(src_obj));
  if (const SourceLoc loc = src_->objSourceLoc(src_obj); loc.isValid()) {
    setObjSourceLoc(dst_obj, loc);
  }
}

ObjId ModuleBuilder::copy(ObjId src_obj, std::span<const ObjId> fanins)
{
  if (!ok()) {
    return ObjId();
  }
  if (src_ == nullptr) {
    fail("copy() needs a builder made from a source module");
    return ObjId();
  }
  if (!src_->isValid(src_obj) || src_->isDead(src_obj)) {
    fail(absl::StrCat(
        "copy(): source object ", src_obj.value(), " does not exist"));
    return ObjId();
  }
  const ObjRecord& r = src_->record(src_obj);
  const ObjId id = copyByOp(r, src_obj, fanins);
  // A Pi is input(port): no mapping or metadata to copy.
  if (r.op == Op::kPi || !id.isValid()) {
    return id;
  }
  src_map_[src_obj.value()] = id;
  if (r.op == Op::kInst && !src_->triPinsOf(src_obj).empty()) {
    copied_tri_pin_owners_.emplace_back(src_obj, id);
  }
  copySourceMetadata(src_obj, id, /*copy_net_name=*/r.op != Op::kPo);
  return ok() ? id : ObjId();
}

bool ModuleBuilder::copyTakesNoFanins(const ObjRecord& r,
                                      ObjId src_obj,
                                      std::span<const ObjId> fanins)
{
  if (!fanins.empty()) {
    fail(absl::StrCat("copy(): a '",
                      opName(r.op),
                      "' object (source ",
                      src_obj.value(),
                      ") takes no fanins"));
    return false;
  }
  return true;
}

ObjId ModuleBuilder::copyByOp(const ObjRecord& r,
                              ObjId src_obj,
                              std::span<const ObjId> fanins)
{
  switch (r.op) {
    case Op::kPi:
      return copyTakesNoFanins(r, src_obj, fanins)
                 ? input(src_->portIndex(src_obj))
                 : ObjId();
    case Op::kPo: {
      const int port = src_->portIndex(src_obj);
      if (fanins.size() != 1) {
        fail(absl::StrCat("copy(): output ", port, " takes one fanin"));
        return ObjId();
      }
      if (port != std::ssize(module_.outputs_)) {
        fail(absl::StrCat(
            "copy(): output ", port, " is copied out of port order"));
        return ObjId();
      }
      return addPo(src_->outputName(port), fanins[0]);
    }
    case Op::kConst:
      return copyTakesNoFanins(r, src_obj, fanins) ? copyConst(*src_, src_obj)
                                                   : ObjId();
    case Op::kRegOut:
      if (!copyTakesNoFanins(r, src_obj, fanins)) {
        return ObjId();
      }
      return addRegisterOut(r.width, src_->regClassId(src_obj));
    case Op::kRegIn: {
      const ObjId reg_out = copyOf(src_->stateOut(src_obj));
      if (!reg_out.isValid()) {
        fail(absl::StrCat("copy(): the register output of source object ",
                          src_obj.value(),
                          " has not been copied"));
        return ObjId();
      }
      return addRegisterIn(reg_out, fanins);
    }
    case Op::kLoopOut:
      if (!copyTakesNoFanins(r, src_obj, fanins)) {
        return ObjId();
      }
      return addLoopOut(r.width);
    case Op::kLoopIn: {
      const ObjId loop_out = copyOf(src_->stateOut(src_obj));
      if (!loop_out.isValid()) {
        fail(absl::StrCat("copy(): the loop output of source object ",
                          src_obj.value(),
                          " has not been copied"));
        return ObjId();
      }
      if (fanins.size() != 1) {
        fail(absl::StrCat("copy(): loop input (source ",
                          src_obj.value(),
                          ") takes one fanin"));
        return ObjId();
      }
      return addLoopIn(loop_out, fanins[0]);
    }
    case Op::kTriNet:
      if (!copyTakesNoFanins(r, src_obj, fanins)) {
        return ObjId();
      }
      return addTriNet(r.width, src_->triNetKind(src_obj));
    case Op::kTriDrive: {
      const ObjId tri_net = copyOf(src_->triDriveNet(src_obj));
      if (!tri_net.isValid()) {
        fail(absl::StrCat("copy(): the tri_net of source object ",
                          src_obj.value(),
                          " has not been copied"));
        return ObjId();
      }
      if (fanins.size() != 2) {
        fail(absl::StrCat("copy(): tri_drive (source ",
                          src_obj.value(),
                          ") takes two fanins"));
        return ObjId();
      }
      return addTriDrive(tri_net, fanins[0], fanins[1]);
    }
    default:
      // Not a state input or tri_drive, so data fits 32 bits.
      return add(r.op, r.width, fanins, static_cast<uint32_t>(r.data));
  }
}

// Internal helpers ------------------------------------------------------------

ObjId ModuleBuilder::append(Op op,
                            int width,
                            std::span<const ObjId> fanins,
                            ObjIndex data)
{
  // The builder's cap is lower than the Module's: ids with kPlaceholderBit
  // set are placeholders.
  const ObjId id
      = module_.size() >= kMaxObjects
            ? ObjId()
            : module_.appendObject(op, width, fanins, data, ObjFlags{});
  if (!id.isValid()) {
    failTooLarge();
  } else if (op == Op::kBuf) {
    ++buf_count_;
  }
  return id;
}

bool ModuleBuilder::checkFanins(std::span<const ObjId> fanins)
{
  for (const ObjId fanin : fanins) {
    if (!isKnown(fanin)) {
      fail(absl::StrCat("fanin ",
                        fanin.value(),
                        " does not exist yet; use a placeholder for forward "
                        "references"));
      return false;
    }
    if (isPlaceholder(fanin)) {
      has_placeholder_fanins_ = true;
    }
  }
  return true;
}

bool ModuleBuilder::checkStateOutTarget(ObjId target,
                                        Op expected_op,
                                        const char* caller,
                                        PairLinkCheck link_check)
{
  const char* kind
      = expected_op == Op::kRegOut ? "register output" : "loop output";
  if (isPlaceholder(target) || !module_.isValid(target)
      || module_.op(target) != expected_op) {
    fail(absl::StrCat(caller, ": object ", target.value(), " is not a ", kind));
    return false;
  }
  if (link_check == PairLinkCheck::kUnlinked
      && module_.stateIn(target).isValid()) {
    fail(absl::StrCat(
        caller, ": ", kind, " ", target.value(), " already has an input"));
    return false;
  }
  return true;
}

bool ModuleBuilder::isKnown(ObjId id) const
{
  if (!id.isValid()) {
    return false;
  }
  if (isPlaceholder(id)) {
    return placeholderIndex(id) < placeholder_width_.size();
  }
  return module_.isValid(id);
}

void ModuleBuilder::fail(std::string message, absl::StatusCode code)
{
  if (error_.empty()) {
    error_ = std::move(message);
    error_code_ = code;
  }
}

void ModuleBuilder::failInvalidRegClass(const char* what)
{
  fail(absl::StrCat(what,
                    ": invalid register class (its initial state may "
                    "need a new constant, and the constant pool is "
                    "read-only)"),
       absl::StatusCode::kFailedPrecondition);
}

void ModuleBuilder::failTooLarge()
{
  fail(absl::StrCat("module is too large: ",
                    module_.size(),
                    " objects and ",
                    module_.faninArenaSize(),
                    " fanin slots; the limits are ",
                    kMaxObjects,
                    " objects and ",
                    Module::kMaxFaninSlots,
                    " slots with ",
                    kObjIdBits,
                    "-bit object ids",
                    kObjIdBits == 64
                        ? ""
                        : " (split the module into a hierarchy, or build with "
                          "LIR_OBJ_ID_BITS=64)"),
       absl::StatusCode::kResourceExhausted);
}

}  // namespace syn::lir

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "syn/lir/WellFormed.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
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
#include "syn/lir/LibCellTable.h"
#include "syn/lir/Module.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/OperatorPool.h"
#include "syn/lir/OperatorSpec.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/TriTypes.h"

namespace syn::lir {
namespace {

constexpr int kMaxLutInputs = 16;

// True if `op` stores something in ObjRecord::data; other ops keep it 0.
bool hasPayload(Op op)
{
  switch (op) {
    case Op::kPi:
    case Op::kPo:
    case Op::kConst:
    case Op::kSlice:
    case Op::kReplicate:
    case Op::kInst:
    case Op::kFan:
    case Op::kRegOut:
    case Op::kRegIn:
    case Op::kLoopIn:
    case Op::kLut:
    case Op::kCell:
    case Op::kTriNet:
    case Op::kTriDrive:
      return true;
    default:
      return false;
  }
}

// Control pins are 1 bit; value pins have the register's width.
bool isOneBitPin(RegPinType type)
{
  switch (type) {
    case RegPinType::kClock:
    case RegPinType::kEnable:
    case RegPinType::kSyncReset:
    case RegPinType::kSyncSet:
    case RegPinType::kAsyncReset:
    case RegPinType::kAsyncSet:
    case RegPinType::kAsyncLoad:
    case RegPinType::kScanEnable:
      return true;
    default:
      return false;
  }
}

bool isValidBoundaryOpt(BoundaryOpt opt)
{
  switch (opt) {
    case BoundaryOpt::kFull:
    case BoundaryOpt::kConstOnly:
    case BoundaryOpt::kNone:
      return true;
  }
  return false;
}

bool isValidTriPortDir(TriPortDir dir)
{
  switch (dir) {
    case TriPortDir::kInout:
    case TriPortDir::kTristateOutput:
      return true;
  }
  return false;
}

bool isValidTriNetKind(ObjIndex raw)
{
  if (raw > std::numeric_limits<uint8_t>::max()) {
    return false;
  }
  switch (static_cast<TriNetKind>(raw)) {
    case TriNetKind::kTri:
    case TriNetKind::kTri0:
    case TriNetKind::kTri1:
    case TriNetKind::kWand:
    case TriNetKind::kWor:
      return true;
  }
  return false;
}

std::string moduleLabel(const Design& design, const Module& module)
{
  if (!module.name().isValid()) {
    return "module <anonymous>";
  }
  if (!design.names().contains(module.name())) {
    return absl::StrCat(
        "module <unknown name id ", module.name().rawIndex(), ">");
  }
  return absl::StrCat("module '", design.names().name(module.name()), "'");
}

struct ConstrainedSpan
{
  int64_t lo = 0;
  int64_t hi = 0;
  ObjId owner;
  NameId net_name;
};

using ConstrainedSpanMap
    = absl::flat_hash_map<std::string_view,
                          absl::InlinedVector<ConstrainedSpan, 1>>;

struct TrailingBusIndex
{
  std::string_view base;
  int64_t index = 0;
};

std::optional<TrailingBusIndex> parseTrailingBusIndex(std::string_view name)
{
  const std::optional<size_t> left = findValidTrailingBusBracket(name);
  if (!left.has_value()) {
    return std::nullopt;
  }
  const std::string_view digits
      = name.substr(*left + 1, name.size() - *left - 2);
  int64_t index = 0;
  const auto [ptr, ec]
      = std::from_chars(digits.data(), digits.data() + digits.size(), index);
  if (ec != std::errc() || ptr != digits.data() + digits.size()) {
    return std::nullopt;
  }
  return TrailingBusIndex{.base = name.substr(0, *left), .index = index};
}

// Finds a deterministic overlapping (earlier, later) span pair across all bases
// (first overlap between distinct owners by sorted `(lo, hi, owner)` within
// each base, choosing the smallest `(later.owner, earlier.owner, base)` across
// bases).
std::optional<std::pair<ConstrainedSpan, ConstrainedSpan>> findFirstSpanOverlap(
    ConstrainedSpanMap by_base)
{
  std::optional<std::pair<ConstrainedSpan, ConstrainedSpan>> first_overlap;
  std::string_view first_base;
  for (auto& [base, spans] : by_base) {
    if (spans.size() <= 1) {
      continue;
    }
    std::ranges::stable_sort(
        spans, [](const ConstrainedSpan& a, const ConstrainedSpan& b) {
          const ObjIndex ao = a.owner.value();
          const ObjIndex bo = b.owner.value();
          return std::tie(a.lo, a.hi, ao) < std::tie(b.lo, b.hi, bo);
        });
    // Track the furthest-reaching active span (`best`); all spans still active
    // at `spans[i].lo` share `best->owner`, so equivalent names on the same
    // object (e.g. 1-bit TriPort `bus` [0:0] with netName `bus[0]`) never
    // self-collide.
    const ConstrainedSpan* best = spans.data();
    for (size_t i = 1; i < spans.size(); ++i) {
      if (spans[i].owner == best->owner) {
        if (spans[i].hi > best->hi) {
          best = &spans[i];
        }
        continue;
      }
      if (spans[i].lo <= best->hi) {
        const bool prev_first = best->owner.value() < spans[i].owner.value();
        const ConstrainedSpan& earlier = prev_first ? *best : spans[i];
        const ConstrainedSpan& later = prev_first ? spans[i] : *best;
        const ObjIndex later_id = later.owner.value();
        const ObjIndex earlier_id = earlier.owner.value();
        bool better = !first_overlap.has_value();
        if (!better) {
          const ObjIndex best_later = first_overlap->second.owner.value();
          const ObjIndex best_earlier = first_overlap->first.owner.value();
          better = std::tie(later_id, earlier_id, base)
                   < std::tie(best_later, best_earlier, first_base);
        }
        if (better) {
          first_overlap = {earlier, later};
          first_base = base;
        }
        break;
      }
      best = &spans[i];
    }
  }
  return first_overlap;
}

// The instance hierarchy must be a DAG. Iterative DFS with colors. Child
// ids are in range: the module checks ran first.
absl::Status checkHierarchyIsAcyclic(const Design& design)
{
  const int num_modules = design.numModules();
  std::vector<std::vector<int>> children(num_modules);
  for (int i = 0; i < num_modules; ++i) {
    const Module& module = design.module(ModId(static_cast<uint32_t>(i)));
    for (const ObjId id : module.objects()) {
      if (!module.isDead(id) && module.op(id) == Op::kInst) {
        children[i].push_back(static_cast<int>(module.data(id)));
      }
    }
  }
  enum class VisitState : uint8_t
  {
    kWhite,
    kGray,
    kBlack,
  };
  std::vector<VisitState> color(num_modules, VisitState::kWhite);
  std::vector<std::pair<int, int>> stack;  // module, next child
  for (int root = 0; root < num_modules; ++root) {
    if (color[root] != VisitState::kWhite) {
      continue;
    }
    stack.emplace_back(root, 0);
    color[root] = VisitState::kGray;
    while (!stack.empty()) {
      auto& [module, next] = stack.back();
      if (next == std::ssize(children[module])) {
        color[module] = VisitState::kBlack;
        stack.pop_back();
        continue;
      }
      const int child = children[module][next++];
      if (color[child] == VisitState::kGray) {
        return absl::InvalidArgumentError(absl::StrCat(
            moduleLabel(design,
                        design.module(ModId(static_cast<uint32_t>(child)))),
            ": the instance hierarchy has a cycle through it"));
      }
      if (color[child] == VisitState::kWhite) {
        color[child] = VisitState::kGray;
        stack.emplace_back(child, 0);
      }
    }
  }
  return absl::OkStatus();
}

// A module under a dont_touch instance or module must be marked frozen, or
// passes would optimize it. A stale mark only costs optimization.
absl::Status checkFrozenMarks(const Design& design)
{
  const std::vector<uint8_t> frozen = design.computeFrozenModules();
  const int n = static_cast<int>(frozen.size());
  for (int i = 0; i < n; ++i) {
    const Module& module = design.module(ModId(static_cast<uint32_t>(i)));
    if (frozen[i] != 0 && !module.attributes().frozen_by_parent) {
      return absl::InvalidArgumentError(absl::StrCat(
          moduleLabel(design, module),
          ": it is under a dont_touch instance or module but not marked "
          "frozen (run Design::markFrozenModules)"));
    }
  }
  return absl::OkStatus();
}

// setTop() checks the top only when it is set; a computed top qualifies by
// construction.
absl::Status checkTop(const Design& design)
{
  const absl::StatusOr<ModId> top = design.top();
  if (!top.ok()) {
    return absl::OkStatus();
  }
  const Module& top_module = design.module(*top);
  if (top_module.attributes().blackbox || top_module.isOperatorImpl()) {
    return absl::InvalidArgumentError(
        absl::StrCat(moduleLabel(design, top_module),
                     ": the top is a blackbox or an operator implementation"));
  }
  const int num_modules = design.numModules();
  for (int i = 0; i < num_modules; ++i) {
    const Module& module = design.module(ModId(static_cast<uint32_t>(i)));
    for (const ObjId id : module.objects()) {
      if (!module.isDead(id) && module.op(id) == Op::kInst
          && module.instModule(id) == *top) {
        return absl::InvalidArgumentError(
            absl::StrCat(moduleLabel(design, top_module),
                         ": the top is instantiated by ",
                         moduleLabel(design, module)));
      }
    }
  }
  return absl::OkStatus();
}

}  // namespace

class WellFormedChecker
{
 public:
  explicit WellFormedChecker(const Design& design,
                             const Module& module,
                             ModId self)
      : design_(design),
        module_(module),
        self_(self),
        num_consts_(design.consts().size()),
        num_reg_classes_(module.regClasses().size()),
        num_cells_(design.cells().size()),
        num_modules_(design.numModules())
  {
  }

  absl::Status run()
  {
    if (checkPorts() && checkOperatorImpl() && checkObjects()) {
      checkAcyclic();
    }
    if (error_.empty()) {
      return absl::OkStatus();
    }
    return absl::InvalidArgumentError(
        absl::StrCat(moduleLabel(design_, module_), ": ", error_));
  }

 private:
  // Records the first error; always returns false.
  bool fail(std::string message)
  {
    if (error_.empty()) {
      error_ = std::move(message);
    }
    return false;
  }
  bool fail(ObjId id, std::string_view message)
  {
    std::string label = absl::StrCat("object ", id.value());
    NameId name = module_.instName(id);
    if (!name.isValid()) {
      name = module_.netName(id);
    }
    if (name.isValid() && design_.names().contains(name)) {
      absl::StrAppend(&label, " '", design_.names().name(name), "'");
    }
    return fail(
        absl::StrCat(label, " (", opName(module_.op(id)), "): ", message));
  }

  bool expectFaninCount(ObjId id, int64_t actual, int64_t expected)
  {
    if (actual == expected) {
      return true;
    }
    return fail(id,
                absl::StrCat("has ", actual, " fanins, expected ", expected));
  }
  bool expectMinFaninCount(ObjId id, int64_t actual, int64_t min)
  {
    if (actual >= min) {
      return true;
    }
    return fail(
        id, absl::StrCat("has ", actual, " fanins, expected at least ", min));
  }
  // A binary select of `sel_width` bits: 1 << sel_width must fit 32 bits.
  bool expectNarrowSelect(ObjId id, int64_t sel_width)
  {
    if (sel_width >= 0 && sel_width < 32) {
      return true;
    }
    return fail(id, absl::StrCat("select of ", sel_width, " bits is too wide"));
  }
  bool expectFaninWidth(ObjId id, int k, int64_t expected)
  {
    const int actual = module_.width(module_.fanin(id, k));
    if (actual == expected) {
      return true;
    }
    return fail(
        id,
        absl::StrCat(
            "fanin ", k, " has width ", actual, ", expected ", expected));
  }
  bool expectWidth(ObjId id, int64_t expected)
  {
    if (module_.width(id) == expected) {
      return true;
    }
    return fail(
        id,
        absl::StrCat("has width ", module_.width(id), ", expected ", expected));
  }
  // `count` fanins, each as wide as the object.
  bool expectUniform(ObjId id, int64_t count)
  {
    const int n = module_.faninCount(id);
    if (!expectFaninCount(id, n, count)) {
      return false;
    }
    for (int k = 0; k < n; ++k) {
      if (!expectFaninWidth(id, k, module_.width(id))) {
        return false;
      }
    }
    return true;
  }

  bool checkPorts()
  {
    const std::span<const ObjId> inputs = module_.inputs();
    const int num_inputs = static_cast<int>(inputs.size());
    for (int i = 0; i < num_inputs; ++i) {
      const ObjId id = inputs[i];
      if (!module_.isValid(id) || module_.isDead(id)
          || module_.op(id) != Op::kPi
          || module_.data(id) != static_cast<ObjIndex>(i)) {
        return fail(absl::StrCat(
            "input ", i, " is not a live Pi with port ", "index ", i));
      }
    }
    const std::span<const ObjId> outputs = module_.outputs();
    const int num_outputs = static_cast<int>(outputs.size());
    for (int i = 0; i < num_outputs; ++i) {
      const ObjId id = outputs[i];
      if (!module_.isValid(id) || module_.isDead(id)
          || module_.op(id) != Op::kPo
          || module_.data(id) != static_cast<ObjIndex>(i)) {
        return fail(absl::StrCat(
            "output ", i, " is not a live Po with port ", "index ", i));
      }
    }
    const int num_tri = module_.numTriPorts();
    for (int i = 0; i < num_tri; ++i) {
      const TriPort& tp = module_.triPort(i);
      if (!module_.isValid(tp.net) || module_.isDead(tp.net)
          || module_.op(tp.net) != Op::kTriNet) {
        return fail(absl::StrCat(
            "tri_port ", i, " (", tp.net.value(), ") is not a live tri_net"));
      }
      if (!isValidTriPortDir(tp.dir)) {
        return fail(absl::StrCat("tri_port ",
                                 i,
                                 " has unknown TriPortDir ",
                                 static_cast<int>(tp.dir)));
      }
      if (tp.range.has_value()) {
        const int w = module_.width(tp.net);
        if (tp.range->width() != w) {
          return fail(absl::StrCat("tri_port ",
                                   i,
                                   " bit range [",
                                   tp.range->left(),
                                   ":",
                                   tp.range->right(),
                                   "] has width ",
                                   tp.range->width(),
                                   ", expected ",
                                   w));
        }
      }
    }
    if (absl::Status status = checkPortNames(module_); !status.ok()) {
      return fail(std::string(status.message()));
    }
    for (int i = 0; i < num_inputs; ++i) {
      if (!design_.names().contains(module_.inputName(i))) {
        return fail(absl::StrCat("input ",
                                 i,
                                 " has an unknown name id ",
                                 module_.inputName(i).rawIndex()));
      }
    }
    for (int i = 0; i < num_outputs; ++i) {
      if (!design_.names().contains(module_.outputName(i))) {
        return fail(absl::StrCat("output ",
                                 i,
                                 " has an unknown name id ",
                                 module_.outputName(i).rawIndex()));
      }
    }
    for (int i = 0; i < num_tri; ++i) {
      const NameId name = module_.triPort(i).name;
      if (!design_.names().contains(name)) {
        return fail(absl::StrCat(
            "tri_port ", i, " has an unknown name id ", name.rawIndex()));
      }
    }
    if (module_.name().isValid() && !design_.names().contains(module_.name())) {
      return fail(absl::StrCat("module has an unknown name id ",
                               module_.name().rawIndex()));
    }
    if (module_.sourceLoc().isValid()
        && !design_.names().contains(module_.sourceLoc().file())) {
      return fail(
          absl::StrCat("module source location has an unknown file "
                       "name id ",
                       module_.sourceLoc().file().rawIndex()));
    }
    return true;
  }

  // An implementation module's ports follow its spec.
  bool checkOperatorImpl()
  {
    const std::optional<OperatorImpl>& impl = module_.operatorImpl();
    if (!impl.has_value()) {
      return true;
    }
    const OpSpecId spec = impl->key.spec;
    // Defensive: Design::setOperatorImpl() rejects such a spec.
    if (spec.rawIndex() >= design_.operators().size()) {
      return fail(absl::StrCat(
          "operator spec ", spec.rawIndex(), " is not in the pool"));
    }
    const absl::Status status = checkOperatorInterface(
        design_, module_, design_.operators().get(spec));
    return status.ok() || fail(std::string(status.message()));
  }

  bool checkObjects()
  {
    int64_t flagged_attrs = 0;
    int64_t flagged_locs = 0;
    for (const ObjId id : module_.objects()) {
      const ObjRecord& r = module_.record(id);
      if (r.flags.has_attr) {
        ++flagged_attrs;
      }
      if (!r.flags.dead && !checkObject(id)) {
        return false;
      }
      if (r.flags.has_loc) {
        if (!checkObjSourceLoc(id)) {
          return false;
        }
        ++flagged_locs;
      }
    }
    if (flagged_locs != module_.numObjSourceLocs()) {
      return fail(absl::StrCat(flagged_locs,
                               " objects have the has_loc flag, but ",
                               "the source location map has ",
                               module_.numObjSourceLocs(),
                               " entries"));
    }
    return checkCellFans() && checkTriPins()
           && checkObjAttributes(flagged_attrs) && checkLockedFrozenNets()
           && checkNameTables() && checkBitRanges()
           && checkUniqueCanonicalNetNames();
  }

  bool checkTriPinSlice(ObjId owner,
                        int pin,
                        std::string_view slice_kind,
                        int lsb,
                        int width,
                        int limit,
                        std::string_view target_kind)
  {
    if (lsb >= 0 && int64_t{lsb} + width <= limit) {
      return true;
    }
    return fail(owner,
                absl::StrCat("tri_pin ",
                             pin,
                             " ",
                             slice_kind,
                             " slice [",
                             lsb,
                             " +: ",
                             width,
                             "] is outside a ",
                             limit,
                             "-bit ",
                             target_kind));
  }

  bool checkTriPin(int index, const TriPin& p)
  {
    if (!module_.isValid(p.owner) || module_.isDead(p.owner)
        || module_.op(p.owner) != Op::kInst) {
      return fail(absl::StrCat("tri_pin ",
                               index,
                               " owner (",
                               p.owner.value(),
                               ") is not a live Inst"));
    }
    const ObjIndex child_id = module_.data(p.owner);
    if (std::cmp_greater_equal(child_id, num_modules_)) {
      return fail(p.owner, absl::StrCat("ModId ", child_id, " does not exist"));
    }
    const Module& child
        = design_.module(ModId(static_cast<uint32_t>(child_id)));
    if (child.isRemoved()) {
      return fail(p.owner, absl::StrCat("module ", child_id, " is removed"));
    }
    if (p.pin < 0 || p.pin >= child.numTriPorts()) {
      return fail(
          p.owner,
          absl::StrCat("tri_pin ", p.pin, " does not exist on the child"));
    }
    if (!module_.isValid(p.net) || module_.isDead(p.net)
        || module_.op(p.net) != Op::kTriNet) {
      return fail(p.owner,
                  absl::StrCat("tri_pin ",
                               p.pin,
                               " net (",
                               p.net.value(),
                               ") is not a live tri_net"));
    }
    if (p.width <= 0) {
      return fail(p.owner,
                  absl::StrCat("tri_pin ", p.pin, " has width ", p.width));
    }
    if (!checkTriPinSlice(p.owner,
                          p.pin,
                          "net",
                          p.net_lsb,
                          p.width,
                          module_.width(p.net),
                          "tri_net")) {
      return false;
    }
    const TriPort& child_port = child.triPort(p.pin);
    if (!child.isValid(child_port.net) || child.isDead(child_port.net)
        || child.op(child_port.net) != Op::kTriNet) {
      return fail(p.owner,
                  absl::StrCat("tri_pin ",
                               p.pin,
                               " names a child tri_port without a live "
                               "tri_net"));
    }
    return checkTriPinSlice(p.owner,
                            p.pin,
                            "pin",
                            p.pin_lsb,
                            p.width,
                            child.width(child_port.net),
                            "child tri_port");
  }

  // Validates child bidirectional/tristate pin bindings: sorted by
  // (owner, pin, pin_lsb), valid live kInst owner and kTriNet target,
  // in-bounds positive slice widths on both sides, and each pin bit attached
  // at most once.
  bool checkTriPins()
  {
    if (!module_.hasTriPins()) {
      return true;
    }
    const std::span<const TriPin> pins = module_.triPins();
    const int n = static_cast<int>(pins.size());
    for (int i = 0; i < n; ++i) {
      const TriPin& p = pins[i];
      if (i > 0 && triPinLess(p, pins[i - 1])) {
        return fail("tri_pins is not sorted by (owner, pin, pin_lsb)");
      }
      if (!checkTriPin(i, p)) {
        return false;
      }
      if (i > 0) {
        const TriPin& prev = pins[i - 1];
        if (prev.owner == p.owner && prev.pin == p.pin
            && p.pin_lsb < int64_t{prev.pin_lsb} + prev.width) {
          return fail(p.owner,
                      absl::StrCat("tri_pin ",
                                   p.pin,
                                   " bit ",
                                   p.pin_lsb,
                                   " is attached more than once"));
        }
      }
    }
    return true;
  }

  // Each output other than 0 of a Liberty cell is a pin, so it has exactly
  // one kFan, read or not. checkFan() already rejected duplicates.
  bool checkCellFans()
  {
    if (multi_output_cells_.empty()) {
      return true;
    }
    if (multi_output_cells_.size() > 1) {
      std::ranges::sort(multi_output_cells_, {}, [](const auto& entry) {
        return entry.first.value();
      });
    }
    for (const auto& [id, cell] : multi_output_cells_) {
      const LibCellInfo& info = design_.cells().info(cell);
      for (int k = 1; k < info.numOutputs(); ++k) {
        if (!fans_.contains({id.value(), static_cast<ObjIndex>(k)})) {
          return fail(
              id,
              absl::StrCat(
                  "cell '", info.name(), "' has no Fan for output ", k));
        }
      }
    }
    return true;
  }

  bool checkLiveObjAttributes(ObjId id, ObjAttributes attrs)
  {
    if (!isValidBoundaryOpt(attrs.boundaryOpt())) {
      return fail(id,
                  absl::StrCat("unknown BoundaryOpt ",
                               static_cast<int>(attrs.boundaryOpt())));
    }
    if (attrs.boundaryOpt() != BoundaryOpt::kFull
        && module_.op(id) != Op::kInst) {
      return fail(id,
                  "boundary restriction on an object that is not an "
                  "Inst");
    }
    if (attrs.keepHierarchy() && module_.op(id) != Op::kInst) {
      return fail(id,
                  "keep_hierarchy attribute on an object that is not "
                  "an Inst");
    }
    if (attrs.hasInstanceAttrs() && !isInstanceOp(module_.op(id))) {
      return fail(id,
                  "instance attributes on an object that is not an "
                  "instance op (kInst, kCell, kRegOut, kLut)");
    }
    if (attrs.hasNetProtection() && module_.width(id) <= 0) {
      return fail(id, "net protection attributes on a zero-width object");
    }
    // Driver-side net protection bits (keep_value, frozen) live only on
    // objects where Module::driverCarriesNetProtection(id) holds, or on a
    // kLoopOut relaying its kLoopIn driver's net protection (checked in
    // checkLoopIn).
    if (attrs.hasNetProtection() && !module_.driverCarriesNetProtection(id)
        && module_.op(id) != Op::kLoopOut) {
      return fail(id,
                  "net protection attributes (keep_value/frozen) are valid "
                  "only on driverCarriesNetProtection objects or kLoopOut "
                  "relays");
    }
    // pins_frozen is a reader-side witness valid only on live non-kFan
    // readers of a frozen_locked driver (checked in checkLockedFrozenNets).
    if (attrs.pinsFrozen() && module_.op(id) == Op::kFan) {
      return fail(id, "pins_frozen on a kFan");
    }
    if (attrs.frozenLocked() || attrs.pinsFrozen()) {
      has_locked_or_pins_frozen_ = true;
    }
    return true;
  }

  // Dead objects keep their entries until Editor::compact().
  bool checkObjAttributes(int64_t flagged_attrs)
  {
    if (flagged_attrs == 0 && !module_.hasObjAttributes()) {
      return true;
    }
    int64_t flagged = 0;
    for (const ObjId id : module_.objects()) {
      if (!module_.record(id).flags.has_attr) {
        continue;
      }
      const ObjAttributes attrs = module_.objAttributes(id);
      if (!attrs.any()) {
        return fail(id, "has_attr flag without attributes");
      }
      ++flagged;
      if (!module_.isDead(id) && !checkLiveObjAttributes(id, attrs)) {
        return false;
      }
    }
    if (flagged != module_.numObjAttributes()) {
      return fail(absl::StrCat(flagged,
                               " objects have the has_attr flag, but ",
                               "the attribute map has ",
                               module_.numObjAttributes(),
                               " entries"));
    }
    return true;
  }

  // Every live non-kFan reader of a frozen_locked driver carries pins_frozen,
  // and every pins_frozen object reads at least one frozen_locked driver
  // (kFan's fanin 0 is its owner link, not a net read).
  bool checkLockedFrozenNets()
  {
    if (!has_locked_or_pins_frozen_) {
      return true;
    }
    for (const ObjId id : module_.objects()) {
      if (module_.isDead(id) || module_.op(id) == Op::kFan) {
        continue;
      }
      const bool has_pins_frozen = module_.objAttributes(id).pinsFrozen();
      bool reads_locked = false;
      ObjId locked_driver;
      for (const ObjId fanin : module_.fanins(id)) {
        if (module_.objAttributes(fanin).frozenLocked()) {
          reads_locked = true;
          locked_driver = fanin;
          break;
        }
      }
      if (reads_locked && !has_pins_frozen) {
        return fail(id,
                    absl::StrCat("reads frozen_locked driver ",
                                 locked_driver.value(),
                                 " without pins_frozen"));
      }
      if (has_pins_frozen && !reads_locked) {
        return fail(id,
                    "has pins_frozen without reading any frozen_locked driver");
      }
    }
    return true;
  }

  // Validates net/instance name placement, NameInterner membership, and
  // module-wide uniqueness of explicit instance names.
  bool checkNameTables()
  {
    const bool has_net_names = module_.hasAnyNetNames();
    const bool has_inst_names = module_.hasAnyInstNames();
    if (!has_net_names && !has_inst_names) {
      return true;
    }
    absl::flat_hash_map<NameId, ObjId> seen_inst_names;
    if (has_inst_names) {
      seen_inst_names.reserve(module_.numInstNames());
    }
    for (const ObjId id : module_.objects()) {
      if (module_.isDead(id)) {
        continue;
      }
      const Op op = module_.op(id);
      if (has_net_names && op != Op::kPi && op != Op::kPo) {
        if (const NameId net_name = module_.netName(id); net_name.isValid()) {
          if (module_.width(id) <= 0) {
            return fail(id, "net name on a zero-width object");
          }
          if (!design_.names().contains(net_name)) {
            return fail(id,
                        absl::StrCat("net name has an unknown name id ",
                                     net_name.rawIndex()));
          }
        }
      }
      if (has_inst_names) {
        if (const NameId inst_name = module_.instName(id);
            inst_name.isValid()) {
          if (!isInstanceOp(op)) {
            return fail(id,
                        "instance name on an object that is not an instance op "
                        "(kInst, kCell, kRegOut, kLut)");
          }
          if (!design_.names().contains(inst_name)) {
            return fail(id,
                        absl::StrCat("instance name has an unknown name id ",
                                     inst_name.rawIndex()));
          }
          const auto [it, inserted]
              = seen_inst_names.try_emplace(inst_name, id);
          if (!inserted) {
            return fail(id,
                        absl::StrCat("instance name '",
                                     design_.names().name(inst_name),
                                     "' duplicates object ",
                                     it->second.value()));
          }
        }
      }
    }
    return true;
  }

  bool checkLiveBitRange(ObjId id, BitRange range)
  {
    const Op op = module_.op(id);
    const int w = module_.width(id);
    if (w <= 0) {
      return fail(id, "bit range on a zero-width object");
    }
    if (op != Op::kPi && op != Op::kPo && !module_.netName(id).isValid()) {
      return fail(id, "bit range on an unnamed non-port object");
    }
    if (range.width() != w) {
      return fail(id,
                  absl::StrCat("bit range [",
                               range.left(),
                               ":",
                               range.right(),
                               "] has width ",
                               range.width(),
                               ", expected ",
                               w));
    }
    return true;
  }

  // Bit ranges belong only to kPi/kPo ports or named width > 0 objects whose
  // width matches BitRange::width(). Dead objects keep entries until compact().
  bool checkBitRanges()
  {
    if (!module_.hasBitRanges()) {
      return true;
    }
    bool all_ok = true;
    for (const auto& [raw_id, range] : module_.bit_ranges_) {
      const ObjId id(raw_id);
      if (!module_.isValid(id)) {
        all_ok = false;
        break;
      }
      if (!module_.isDead(id) && !checkLiveBitRange(id, range)) {
        all_ok = false;
        break;
      }
    }
    if (all_ok) {
      return true;
    }
    error_.clear();
    int64_t seen = 0;
    for (const ObjId id : module_.objects()) {
      const std::optional<BitRange> range = module_.bitRange(id);
      if (!range.has_value()) {
        continue;
      }
      ++seen;
      if (!module_.isDead(id) && !checkLiveBitRange(id, *range)) {
        return false;
      }
    }
    if (seen != module_.numBitRanges()) {
      return fail(absl::StrCat(seen,
                               " objects have a bit range, but the bit range "
                               "map has ",
                               module_.numBitRanges(),
                               " entries"));
    }
    return true;
  }

  struct ResolvedLoopDriver
  {
    ObjId driver;
    bool is_cycle = false;
  };

  // Follows live kLoopOut -> kLoopIn -> fanin(0) edges with raw bounds checks
  // (safe on forward unchecked objects during checkLoopIn()), memoizing each
  // visited kLoopOut to its live non-kLoopOut driver, or invalid ObjId on a
  // cycle (`is_cycle == true`) or unpaired/dead/malformed link. Intentionally
  // kept independent of Editor/ModuleBuilder loop-pair helpers.
  ResolvedLoopDriver resolveLoopBackingDriver(ObjId start)
  {
    std::vector<ObjIndex> chain;
    auto finish = [&](ResolvedLoopDriver resolved) {
      if (resolved.driver.isValid() || !resolved.is_cycle) {
        for (const ObjIndex idx : chain) {
          loop_backing_driver_[idx] = resolved;
        }
      }
      return resolved;
    };
    ObjId cur = start;
    while (module_.isValid(cur) && !module_.isDead(cur)
           && module_.op(cur) == Op::kLoopOut) {
      const auto [it, inserted] = loop_backing_driver_.try_emplace(
          cur.value(), ResolvedLoopDriver{.driver = ObjId(), .is_cycle = true});
      if (!inserted) {
        return finish(it->second);
      }
      chain.push_back(cur.value());
      const ObjId li = module_.stateIn(cur);
      if (!module_.isValid(li) || module_.isDead(li)
          || module_.op(li) != Op::kLoopIn) {
        return finish({});
      }
      const ObjRecord& lr = module_.record(li);
      if (lr.fanin_count != 1
          || std::cmp_greater_equal(lr.fanin_begin, module_.faninArenaSize())) {
        return finish({});
      }
      cur = module_.fanin(li, 0);
    }
    return finish(module_.isValid(cur) && !module_.isDead(cur)
                      ? ResolvedLoopDriver{.driver = cur, .is_cycle = false}
                      : ResolvedLoopDriver{});
  }

  struct ConstrainedNetTable
  {
    absl::flat_hash_map<NameId, ObjId> scalars;
    ConstrainedSpanMap indexed;
  };

  bool recordConstrainedNetName(ObjId id,
                                NameId net_name,
                                std::optional<BitRange> range,
                                ConstrainedNetTable& seen)
  {
    if (!net_name.isValid()) {
      return true;
    }
    const int64_t w = module_.width(id);
    const std::string_view name_str = design_.names().name(net_name);
    if (w > 1 || range.has_value()) {
      int64_t lo = 0;
      int64_t hi = w - 1;
      if (range.has_value()) {
        lo = std::min(range->left(), range->right());
        hi = std::max(range->left(), range->right());
      }
      seen.indexed[name_str].push_back(ConstrainedSpan{
          .lo = lo,
          .hi = hi,
          .owner = id,
          .net_name = net_name,
      });
    } else if (const std::optional<TrailingBusIndex> bus
               = parseTrailingBusIndex(name_str);
               bus.has_value()) {
      seen.indexed[bus->base].push_back(ConstrainedSpan{
          .lo = bus->index,
          .hi = bus->index,
          .owner = id,
          .net_name = net_name,
      });
    } else if (const auto [it, inserted]
               = seen.scalars.try_emplace(net_name, id);
               !inserted && it->second != id) {
      const auto [first, second]
          = std::minmax({id.value(), it->second.value()});
      return fail(ObjId(second),
                  absl::StrCat("constrained net name '",
                               name_str,
                               "' duplicates object ",
                               first));
    }
    return true;
  }

  // Ensures constrained driver canonical post-blast net names are disjoint.
  bool checkUniqueCanonicalNetNames()
  {
    if (!module_.hasObjAttributes()) {
      return true;
    }
    ConstrainedNetTable seen;
    absl::flat_hash_set<ObjIndex> covered_tri_nets;
    if (module_.hasTriPorts()) {
      for (const TriPort& tp : module_.triPorts()) {
        if (!module_.objAttributes(tp.net).netAnchored()) {
          continue;
        }
        if (!recordConstrainedNetName(tp.net, tp.name, tp.range, seen)) {
          return false;
        }
        const std::optional<BitRange> net_range = module_.bitRange(tp.net);
        if (module_.netName(tp.net) == tp.name
            && (!net_range.has_value() || net_range == tp.range)) {
          covered_tri_nets.insert(tp.net.value());
        }
      }
    }
    for (const ObjId id : module_.objects()) {
      // The name of a kLoopOut is an alias of its driver's net.
      if (!module_.objAttributes(id).netAnchored() || module_.isDead(id)
          || module_.op(id) == Op::kLoopOut
          || covered_tri_nets.contains(id.value())) {
        continue;
      }
      if (!recordConstrainedNetName(
              id, module_.netName(id), module_.bitRange(id), seen)) {
        return false;
      }
    }
    if (const auto overlap = findFirstSpanOverlap(std::move(seen.indexed));
        overlap.has_value()) {
      const auto& [earlier, later] = *overlap;
      return fail(later.owner,
                  absl::StrCat("constrained net name '",
                               design_.names().name(later.net_name),
                               "' duplicates object ",
                               earlier.owner.value()));
    }
    return true;
  }

  // Validates a single object's source location entry (dead objects keep
  // their locations until Editor::compact()).
  bool checkObjSourceLoc(ObjId id)
  {
    const SourceLoc loc = module_.objSourceLoc(id);
    if (!loc.isValid()) {
      return fail(id, "has_loc flag without a source location");
    }
    if (!design_.names().contains(loc.file())) {
      return fail(id,
                  absl::StrCat("source location has an unknown file "
                               "name id ",
                               loc.file().rawIndex()));
    }
    return true;
  }

  // Many of these checks are sanity checks: ModuleBuilder and Editor never
  // produce such records.
  bool checkObject(ObjId id)
  {
    if (!checkRecord(id)) {
      return false;
    }
    switch (module_.op(id)) {
      case Op::kPi:
      case Op::kPo:
      case Op::kConst:
      case Op::kUndriven:
      case Op::kBuf:
      case Op::kSlice:
      case Op::kConcat:
      case Op::kReplicate:
      case Op::kZext:
      case Op::kSext:
      case Op::kInst:
      case Op::kFan:
        return checkStructureOp(id);
      case Op::kRegOut:
      case Op::kLoopOut:
        return checkStateOut(id);
      case Op::kRegIn:
        return checkRegister(id);
      case Op::kLoopIn:
        return checkLoopIn(id);
      case Op::kNot:
      case Op::kAnd:
      case Op::kOr:
      case Op::kXor:
      case Op::kReduceAnd:
      case Op::kReduceOr:
      case Op::kReduceXor:
        return checkBitwiseOp(id);
      case Op::kMux:
      case Op::kPmux:
      case Op::kBmux:
      case Op::kDemux:
        return checkSelectOp(id);
      case Op::kTriNet:
        return checkTriNet(id);
      case Op::kTriDrive:
        return checkTriDrive(id);
      case Op::kNeg:
      case Op::kAdd:
      case Op::kSub:
      case Op::kUdiv:
      case Op::kSdiv:
      case Op::kUmod:
      case Op::kSmod:
      case Op::kUmul:
      case Op::kSmul:
      case Op::kUpow:
      case Op::kSpow:
      case Op::kEq:
      case Op::kUlt:
      case Op::kSlt:
      case Op::kShl:
      case Op::kLshr:
      case Op::kAshr:
      case Op::kShiftx:
        return checkArithmeticOp(id);
      case Op::kLut:
        return checkLut(id);
      case Op::kCell:
        return checkCell(id);
      default:
        return fail(id, "unhandled op");
    }
  }

  // Op, flags, width and fanin ids, common to every op.
  bool checkRecord(ObjId id)
  {
    const ObjRecord& r = module_.record(id);
    const Op op = r.op;
    if (static_cast<int>(op) >= kNumOps) {
      return fail(absl::StrCat(
          "object ", id.value(), ": unknown op ", static_cast<int>(op)));
    }
    if (isReserved(op)) {
      return fail(id, "reserved op");
    }
    if (r.data != 0 && !hasPayload(op)) {
      return fail(id, absl::StrCat("data is ", r.data, ", must be 0"));
    }
    if (r.flags.inline_const && op != Op::kConst) {
      return fail(id, "inline-constant flag on a non-constant");
    }
    if (r.flags.reserved0 || r.flags.reserved1) {
      return fail(id, "reserved flag bits set");
    }
    if (r.flags.mark1 || r.flags.mark2) {
      return fail(id, "scratch mark left set");
    }
    if (op == Op::kInst ? r.width != 0 : r.width <= 0) {
      return fail(id,
                  op == Op::kInst ? "an instance must have width 0"
                                  : absl::StrCat("width ", r.width));
    }
    if (r.fanin_count != 0) {
      if (isStateOut(op) || r.flags.inline_const) {
        return fail(id, "has non-zero fanin_count");
      }
      const size_t arena_size = module_.faninArenaSize();
      if (r.fanin_count == kFaninCountEscape) {
        if (std::cmp_greater_equal(r.fanin_begin, arena_size)) {
          return fail(id, "fanin arena escape header out of range");
        }
        const size_t begin = static_cast<size_t>(r.fanin_begin);
        const ObjIndex raw_count = module_.fanins_[begin].value();
        if (std::cmp_greater(raw_count, arena_size - 1 - begin)
            || std::cmp_greater(raw_count, std::numeric_limits<int>::max())) {
          return fail(id, "fanin arena count out of range");
        }
        if (raw_count < kFaninCountEscape) {
          return fail(id, "non-canonical escaped fanin count");
        }
      } else if (std::cmp_greater(r.fanin_begin, arena_size)
                 || r.fanin_count
                        > arena_size - static_cast<size_t>(r.fanin_begin)) {
        return fail(id, "fanin arena range out of range");
      }
    }
    return checkFaninIds(id);
  }

  // Ports, constants, wiring, instances and Fans.
  bool checkStructureOp(ObjId id)
  {
    const ObjRecord& r = module_.record(id);
    const std::span<const ObjId> f = module_.fanins(id);
    const int n = static_cast<int>(f.size());
    const int w = r.width;
    auto fw = [&](int k) -> int64_t { return module_.width(f[k]); };
    switch (r.op) {
      case Op::kPi:
        return expectFaninCount(id, n, 0)
               && checkPortIndex(id, module_.inputs());
      case Op::kPo:
        return expectUniform(id, 1) && checkPortIndex(id, module_.outputs());
      case Op::kConst:
        return checkConst(id);
      case Op::kUndriven:
        return expectFaninCount(id, n, 0);
      case Op::kBuf: {
        if (!expectUniform(id, 1)) {
          return false;
        }
        // Live Op::kBuf anchors carry net protection (keep_value or unlocked
        // frozen) and are legalized before locking frozen nets.
        const ObjAttributes attrs = module_.objAttributes(id);
        if (!attrs.hasNetProtection()) {
          return fail(
              id,
              "kBuf must carry net protection attributes (keep_value or "
              "frozen)");
        }
        if (attrs.frozenLocked()) {
          return fail(id,
                      "kBuf cannot be frozen_locked (legalize it before "
                      "locking frozen nets)");
        }
        return true;
      }
      case Op::kSlice:
        if (!expectFaninCount(id, n, 1)) {
          return false;
        }
        if (w > fw(0) || uint64_t{r.data} > static_cast<uint64_t>(fw(0) - w)) {
          return fail(id,
                      absl::StrCat("bits [",
                                   r.data,
                                   " +: ",
                                   w,
                                   "] are outside a ",
                                   fw(0),
                                   "-bit fanin"));
        }
        return true;
      case Op::kConcat: {
        if (!expectMinFaninCount(id, n, 2)) {
          return false;
        }
        int64_t total = 0;
        for (int k = 0; k < n; ++k) {
          total += fw(k);
        }
        return total == w
               || fail(id,
                       absl::StrCat(
                           "fanins add up to ", total, " bits, expected ", w));
      }
      case Op::kReplicate:
        return checkReplicate(id);
      case Op::kZext:
      case Op::kSext:
        if (!expectFaninCount(id, n, 1)) {
          return false;
        }
        if (w <= fw(0)) {
          return fail(id,
                      absl::StrCat("extension width ",
                                   w,
                                   " must be greater than fanin width ",
                                   fw(0)));
        }
        return true;
      case Op::kInst:
        return checkInstance(id);
      case Op::kFan:
        return expectFaninCount(id, n, 1) && checkFan(id);
      default:
        return fail(id, "unhandled op");
    }
  }

  // Bitwise ops and reductions.
  bool checkBitwiseOp(ObjId id)
  {
    const int n = static_cast<int>(module_.fanins(id).size());
    switch (module_.op(id)) {
      case Op::kNot:
        return expectUniform(id, 1);
      case Op::kAnd:
      case Op::kOr:
      case Op::kXor:
        return expectMinFaninCount(id, n, 2) && expectUniform(id, n);
      case Op::kReduceAnd:
      case Op::kReduceOr:
      case Op::kReduceXor:
        return expectFaninCount(id, n, 1) && expectWidth(id, 1);
      default:
        return fail(id, "unhandled op");
    }
  }

  // Muxes.
  bool checkSelectOp(ObjId id)
  {
    const std::span<const ObjId> f = module_.fanins(id);
    const int n = static_cast<int>(f.size());
    const int w = module_.width(id);
    auto fw = [&](int k) -> int64_t { return module_.width(f[k]); };
    switch (module_.op(id)) {
      case Op::kMux:
        return expectFaninCount(id, n, 3) && expectFaninWidth(id, 0, 1)
               && expectFaninWidth(id, 1, w) && expectFaninWidth(id, 2, w);
      case Op::kPmux:
        // [one_hot_sel(s), packed alternatives(s * W), default(W)]
        return expectFaninCount(id, n, 3) && expectFaninWidth(id, 1, fw(0) * w)
               && expectFaninWidth(id, 2, w);
      case Op::kBmux:
        // [binary_sel(s), packed alternatives((1 << s) * W)]
        if (!expectFaninCount(id, n, 2) || !expectNarrowSelect(id, fw(0))) {
          return false;
        }
        return expectFaninWidth(
            id,
            1,
            static_cast<int64_t>(uint64_t{static_cast<uint32_t>(w)}
                                 << static_cast<uint32_t>(fw(0))));
      case Op::kDemux:
        // [binary_sel(s), a(A)] -> (A << s) bits
        if (!expectFaninCount(id, n, 2) || !expectNarrowSelect(id, fw(0))) {
          return false;
        }
        return expectWidth(
            id,
            static_cast<int64_t>(static_cast<uint64_t>(fw(1))
                                 << static_cast<uint32_t>(fw(0))));
      default:
        return fail(id, "unhandled op");
    }
  }

  bool checkTriNet(ObjId id)
  {
    if (!expectFaninCount(id, module_.faninCount(id), 0)) {
      return false;
    }
    const ObjIndex kind = module_.data(id);
    if (!isValidTriNetKind(kind)) {
      return fail(id, absl::StrCat("unknown TriNetKind ", kind));
    }
    return true;
  }

  bool checkTriDrive(ObjId id)
  {
    const int n = module_.faninCount(id);
    const int w = module_.width(id);
    if (!expectFaninCount(id, n, 2) || !expectFaninWidth(id, 0, w)
        || !expectFaninWidth(id, 1, w)) {
      return false;
    }
    const ObjId target = module_.triDriveNet(id);
    if (!module_.isValid(target) || module_.isDead(target)
        || module_.op(target) != Op::kTriNet) {
      return fail(
          id,
          absl::StrCat("target (", target.value(), ") is not a live tri_net"));
    }
    return expectWidth(id, module_.width(target));
  }

  // Arithmetic, comparisons and shifts.
  bool checkArithmeticOp(ObjId id)
  {
    const std::span<const ObjId> f = module_.fanins(id);
    const int n = static_cast<int>(f.size());
    const int w = module_.width(id);
    switch (module_.op(id)) {
      case Op::kNeg:
        return expectUniform(id, 1);
      case Op::kAdd:
      case Op::kSub:
      case Op::kUdiv:
      case Op::kSdiv:
      case Op::kUmod:
      case Op::kSmod:
        return expectUniform(id, 2);
      case Op::kUmul:
      case Op::kSmul:
      case Op::kUpow:
      case Op::kSpow:
        return expectFaninCount(id, n, 2);  // operands keep their widths
      case Op::kEq:
      case Op::kUlt:
      case Op::kSlt:
        return expectFaninCount(id, n, 2) && expectWidth(id, 1)
               && expectFaninWidth(id, 1, module_.width(f[0]));
      case Op::kShl:
      case Op::kLshr:
      case Op::kAshr:
      case Op::kShiftx:
        return expectFaninCount(id, n, 2) && expectFaninWidth(id, 0, w);
      default:
        return fail(id, "unhandled op");
    }
  }

  // Fanins name live objects that carry a value.
  bool checkFaninIds(ObjId id)
  {
    const Op op = module_.op(id);
    const std::span<const ObjId> f = module_.fanins(id);
    const int n = static_cast<int>(f.size());
    for (int k = 0; k < n; ++k) {
      const ObjId fanin = f[k];
      if (!module_.isValid(fanin)) {
        return fail(
            id,
            absl::StrCat(
                "fanin ", k, " (", fanin.value(), ") is not an object"));
      }
      if (module_.isDead(fanin)) {
        return fail(
            id, absl::StrCat("fanin ", k, " (", fanin.value(), ") is dead"));
      }
      const Op fanin_op = module_.op(fanin);
      if (isSink(fanin_op)) {
        return fail(id,
                    absl::StrCat("fanin ",
                                 k,
                                 " (",
                                 fanin.value(),
                                 ", ",
                                 opName(fanin_op),
                                 ") does not carry a value"));
      }
      if (fanin_op == Op::kInst && op != Op::kFan) {
        return fail(id,
                    absl::StrCat("fanin ",
                                 k,
                                 " (",
                                 fanin.value(),
                                 ") is an instance; read it through a "
                                 "Fan"));
      }
    }
    return true;
  }

  bool checkPortIndex(ObjId id, std::span<const ObjId> ports)
  {
    const ObjIndex index = module_.data(id);
    if (index < ports.size() && ports[index] == id) {
      return true;
    }
    return fail(
        id, absl::StrCat("port index ", index, " does not point back to it"));
  }

  bool checkReplicate(ObjId id)
  {
    const ObjRecord& r = module_.record(id);
    const std::span<const ObjId> f = module_.fanins(id);
    if (!expectFaninCount(id, static_cast<int>(f.size()), 1)) {
      return false;
    }
    if (r.data == 0) {
      return fail(id, "replication count 0");
    }
    const int64_t fanin_w = module_.width(f[0]);
    if (fanin_w <= 0) {
      return fail(id, absl::StrCat("fanin 0 has invalid width ", fanin_w));
    }
    if (uint64_t{r.data} > static_cast<uint64_t>(r.width)
        && uint64_t{r.data}
               > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
                     / static_cast<uint64_t>(fanin_w)) {
      return fail(id,
                  absl::StrCat("replication count ",
                               r.data,
                               " overflows width for ",
                               fanin_w,
                               "-bit fanin"));
    }
    return expectWidth(id, fanin_w * static_cast<int64_t>(r.data));
  }

  bool checkConst(ObjId id)
  {
    const ObjRecord& r = module_.record(id);
    if (r.fanin_count != 0) {
      return fail(id, "constant has non-zero fanin_count");
    }
    const bool is_inline = r.flags.inline_const;
    if (r.width <= kMaxInlineConstWidth) {
      if (!is_inline) {
        return fail(id,
                    absl::StrCat("a constant of at most ",
                                 kMaxInlineConstWidth,
                                 " bits must be inline"));
      }
      const uint32_t mask
          = r.width == 32 ? ~uint32_t{0}
                          : (uint32_t{1} << static_cast<uint32_t>(r.width)) - 1;
      if (r.data > mask || r.fanin_begin > mask) {
        return fail(id, "inline value has bits above its width");
      }
      if ((r.data & r.fanin_begin) != 0) {
        return fail(id, "inline value has both bits and x_mask set");
      }
      return true;
    }
    if (is_inline) {
      return fail(id,
                  absl::StrCat("a constant wider than ",
                               kMaxInlineConstWidth,
                               " bits cannot be inline"));
    }
    if (r.data >= num_consts_) {
      return fail(id, absl::StrCat("ConstId ", r.data, " is not in the pool"));
    }
    const int pooled
        = design_.consts().get(ConstId(static_cast<uint32_t>(r.data))).width();
    return pooled == r.width
           || fail(id, absl::StrCat("pooled value has width ", pooled));
  }

  bool checkInstance(ObjId id)
  {
    const ObjIndex child_id = module_.data(id);
    if (std::cmp_greater_equal(child_id, num_modules_)) {
      return fail(id, absl::StrCat("ModId ", child_id, " does not exist"));
    }
    if (self_.isValid() && child_id == self_.value()) {
      return fail(id, "instantiates its own module");
    }
    const Module& child
        = design_.module(ModId(static_cast<uint32_t>(child_id)));
    if (child.isRemoved()) {
      return fail(id, absl::StrCat("module ", child_id, " is removed"));
    }
    const std::span<const ObjId> inputs = child.inputs();
    const int num_inputs = static_cast<int>(inputs.size());
    if (!expectFaninCount(id, module_.faninCount(id), num_inputs)) {
      return false;
    }
    for (int k = 0; k < num_inputs; ++k) {
      const ObjId child_in = inputs[k];
      if (!child.isValid(child_in) || child.isDead(child_in)) {
        return fail(
            id, absl::StrCat("child input ", k, " is not a valid live object"));
      }
      if (!expectFaninWidth(id, k, child.width(child_in))) {
        return false;
      }
    }
    return true;
  }

  bool checkFan(ObjId id)
  {
    const ObjId owner = module_.fanin(id, 0);
    switch (module_.op(owner)) {
      case Op::kInst:
        return checkInstFan(id, owner);
      case Op::kRegOut:
        return checkRegFan(id, owner);
      case Op::kCell:
        return checkCellFan(id, owner);
      default:
        return fail(id, "owner is not an Inst, Cell or RegOut");
    }
  }

  // Records that `owner` has a Fan for `output`; fails on a second one.
  bool claimFan(ObjId id,
                ObjId owner,
                ObjIndex output,
                std::string_view owner_kind,
                const absl::AlphaNum& output_name)
  {
    if (fans_.insert({owner.value(), output}).second) {
      return true;
    }
    return fail(id,
                absl::StrCat(owner_kind,
                             " ",
                             owner.value(),
                             " already has a Fan for output ",
                             output_name));
  }

  bool checkInstFan(ObjId id, ObjId owner)
  {
    // An owner with a larger id is not checked yet.
    if (module_.data(owner) >= static_cast<ObjIndex>(num_modules_)) {
      return fail(id, "owner instance names no module");
    }
    const Module& child
        = design_.module(ModId(static_cast<uint32_t>(module_.data(owner))));
    const ObjIndex index = module_.data(id);
    if (index >= child.outputs().size()) {
      return fail(
          id, absl::StrCat("output ", index, " does not exist on the child"));
    }
    if (!claimFan(id, owner, index, "instance", index)) {
      return false;
    }
    const ObjId child_out = child.outputs()[index];
    if (!child.isValid(child_out) || child.isDead(child_out)) {
      return fail(
          id,
          absl::StrCat("child output ", index, " is not a valid live object"));
    }
    return expectWidth(id, child.width(child_out));
  }

  // Fan.data is a RegOutput for a generic register (Q is the owner itself),
  // or a Liberty output index for a mapped one.
  bool checkRegFan(ObjId id, ObjId owner)
  {
    const ObjIndex output = module_.data(id);
    // An owner with a larger id is not checked yet.
    if (module_.data(owner) >= num_reg_classes_) {
      return fail(id, "owner register has an unknown RegClassId");
    }
    const RegClass c = module_.regClass(owner);
    if (c.isMapped()) {
      if (c.cell().rawIndex() >= num_cells_) {
        return fail(id,
                    absl::StrCat("owner register LibCellId ",
                                 c.cell().rawIndex(),
                                 " is not in the table"));
      }
      const LibCellInfo& info = design_.cells().info(c.cell());
      if (std::cmp_greater_equal(output, info.numOutputs())) {
        return fail(id,
                    absl::StrCat("output ",
                                 output,
                                 " does not exist on cell '",
                                 info.name(),
                                 "'"));
      }
      if (output == 0) {
        return fail(id, "output 0 is the register itself");
      }
      return claimFan(id, owner, output, "register", output)
             && expectWidth(id, 1);
    }
    if (output == 0 || output >= static_cast<ObjIndex>(kNumRegOutputs)) {
      return fail(
          id,
          absl::StrCat("register output ", output, " is not QN or scan-out"));
    }
    return claimFan(id,
                    owner,
                    output,
                    "register",
                    regOutputName(static_cast<RegOutput>(output)))
           && expectWidth(id, module_.width(owner));
  }

  bool checkCellFan(ObjId id, ObjId owner)
  {
    const ObjIndex cell_id = module_.data(owner);
    if (cell_id >= num_cells_) {
      return fail(
          id,
          absl::StrCat(
              "owner cell LibCellId ", cell_id, " is not in the table"));
    }
    const LibCellInfo& info
        = design_.cells().info(LibCellId(static_cast<uint32_t>(cell_id)));
    const ObjIndex output = module_.data(id);
    if (output == 0 || std::cmp_greater_equal(output, info.numOutputs())) {
      return fail(id,
                  absl::StrCat("cell output ",
                               output,
                               " is out of range for '",
                               info.name(),
                               "'"));
    }
    return claimFan(id, owner, output, "cell", output) && expectWidth(id, 1);
  }

  // RegOut / LoopOut: no fanins; the pair link (stateIn()) names the input.
  bool checkStateOut(ObjId id)
  {
    const Op in_op = module_.op(id) == Op::kRegOut ? Op::kRegIn : Op::kLoopIn;
    // faninCount() would misread the pair link as an escape header.
    if (!expectFaninCount(id, module_.record(id).fanin_count, 0)) {
      return false;
    }
    const ObjId in = module_.stateIn(id);
    if (!module_.isValid(in) || module_.isDead(in) || module_.op(in) != in_op
        || module_.data(in) != id.value()) {
      return fail(
          id,
          absl::StrCat(
              "pair link (", in.value(), ") is not its ", opName(in_op)));
    }
    if (module_.op(id) == Op::kRegOut && module_.data(id) >= num_reg_classes_) {
      return fail(
          id,
          absl::StrCat("RegClassId ", module_.data(id), " is not in the pool"));
    }
    return true;
  }

  // RegIn / LoopIn: data links back to the output, same width.
  bool checkPairLink(ObjId id, Op out_op)
  {
    const ObjId out(module_.data(id));
    if (!module_.isValid(out) || module_.isDead(out)
        || module_.op(out) != out_op || module_.stateIn(out) != id) {
      return fail(id, absl::StrCat("is not paired with a ", opName(out_op)));
    }
    return expectWidth(id, module_.width(out));
  }

  bool checkLoopIn(ObjId id)
  {
    if (!checkPairLink(id, Op::kLoopOut) || !expectUniform(id, 1)) {
      return false;
    }
    if (!module_.hasObjAttributes()) {
      return true;
    }
    const ObjId out(module_.data(id));
    // Compare with the net's driver: a relay on the way may carry less
    // protection than the net has. A broken pair is reported on its own.
    const ResolvedLoopDriver net = resolveLoopBackingDriver(out);
    if (!net.driver.isValid() && !net.is_cycle) {
      return true;
    }
    const ObjAttributes lo = module_.objAttributes(out);
    if (net.is_cycle) {
      return !lo.hasNetProtection()
             || fail(out,
                     "kLoopOut cycle carries net protection without a driver");
    }
    const ObjAttributes drv = module_.objAttributes(net.driver);
    if (lo.frozenLocked() != drv.frozenLocked()) {
      return fail(out, "kLoopOut frozen_locked does not match its driver");
    }
    if (lo.frozen() && !drv.frozen()) {
      return fail(out, "kLoopOut carries frozen without a frozen driver");
    }
    if (lo.keepValue() && !drv.hasNetProtection()) {
      return fail(out,
                  "kLoopOut carries keep_value without a protected driver");
    }
    return true;
  }

  bool checkRegister(ObjId id)
  {
    if (!checkPairLink(id, Op::kRegOut)) {
      return false;
    }
    const ObjId q(module_.data(id));
    if (module_.data(q) >= num_reg_classes_) {
      return fail(
          id,
          absl::StrCat("RegClassId ", module_.data(q), " is not in the pool"));
    }
    const RegClass c = module_.regClasses().get(
        RegClassId(static_cast<uint32_t>(module_.data(q))));
    const int w = module_.width(id);
    if (c.isMapped()) {
      return checkMappedRegister(id, c);
    }
    if (!checkGenericRegClass(id, c)) {
      return false;
    }
    if (!checkRegInit(id, c.init(), w)) {
      return false;
    }
    if (!checkRegPins(id, c, w)) {
      return false;
    }
    if (!checkResetNormalForm(id, c, w)) {
      return false;
    }
    if (c.has(RegPinType::kAsyncLoad) != c.has(RegPinType::kAsyncData)) {
      return fail(id, "async load and async data must come together");
    }
    if (c.has(RegPinType::kScanEnable) != c.has(RegPinType::kScanIn)) {
      return fail(id, "scan enable and scan in must come together");
    }
    return true;
  }

  // A register mapped to a Liberty cell: 1 bit, one 1-bit fanin per input.
  bool checkMappedRegister(ObjId id, const RegClass& c)
  {
    if (!expectWidth(id, 1)) {
      return false;
    }
    if (c.cell().rawIndex() >= num_cells_) {
      return fail(
          id,
          absl::StrCat(
              "LibCellId ", c.cell().rawIndex(), " is not in the table"));
    }
    const LibCellInfo& info = design_.cells().info(c.cell());
    if (const absl::Status supported = info.checkSupported(); !supported.ok()) {
      return fail(id, supported.message());
    }
    if (info.kind() != LibCellKind::kRegister) {
      return fail(id,
                  absl::StrCat("mapped register cell '",
                               info.name(),
                               "' is a ",
                               libCellKindName(info.kind()),
                               " cell, not a register"));
    }
    if (!expectFaninCount(id, module_.faninCount(id), info.numInputs())) {
      return false;
    }
    for (int k = 0; k < info.numInputs(); ++k) {
      if (!expectFaninWidth(id, k, 1)) {
        return false;
      }
    }
    if (info.numOutputs() > 1) {
      multi_output_cells_.emplace_back(ObjId(module_.data(id)), c.cell());
    }
    return true;
  }

  // The pin set and flags of a generic register's class.
  bool checkGenericRegClass(ObjId id, const RegClass& c)
  {
    if ((c.pins() >> static_cast<uint32_t>(kNumRegPinTypes)) != 0) {
      return fail(id, "RegClass has unknown pins");
    }
    if (c.flags().reserved != 0) {
      return fail(id, "RegClass has reserved flags set");
    }
    if (!c.has(RegPinType::kData) || !c.has(RegPinType::kClock)) {
      return fail(id, "RegClass lacks a data or clock pin");
    }
    if (c.isLatch()) {
      constexpr uint32_t kLatchPins = uint32_t{regPinBit(RegPinType::kData)}
                                      | regPinBit(RegPinType::kClock)
                                      | regPinBit(RegPinType::kAsyncReset)
                                      | regPinBit(RegPinType::kAsyncSet)
                                      | regPinBit(RegPinType::kAsyncResetValue);
      if ((c.pins() & ~kLatchPins) != 0) {
        return fail(id,
                    "a latch has only data, gate and async reset/set "
                    "pins");
      }
    }
    return true;
  }

  // One fanin per pin of `c`, 1 bit for control pins, else `w` bits.
  bool checkRegPins(ObjId id, const RegClass& c, int w)
  {
    if (!expectFaninCount(id, module_.faninCount(id), c.numPins())) {
      return false;
    }
    for (int t = 0; t < kNumRegPinTypes; ++t) {
      const RegPinType type = static_cast<RegPinType>(t);
      if (!c.has(type)) {
        continue;
      }
      const int k = c.pinIndex(type);
      const int want = isOneBitPin(type) ? 1 : w;
      if (module_.width(module_.fanin(id, k)) != want) {
        return fail(id,
                    absl::StrCat("pin ",
                                 regPinTypeName(type),
                                 " has width ",
                                 module_.width(module_.fanin(id, k)),
                                 ", expected ",
                                 want));
      }
    }
    return true;
  }

  bool checkResetNormalForm(ObjId id, const RegClass& c, int w)
  {
    struct ResetPins
    {
      RegPinType reset;
      RegPinType value;
    };
    for (const ResetPins pins : {
             ResetPins{
                 .reset = RegPinType::kSyncReset,
                 .value = RegPinType::kSyncResetValue,
             },
             ResetPins{
                 .reset = RegPinType::kAsyncReset,
                 .value = RegPinType::kAsyncResetValue,
             },
         }) {
      if (!c.has(pins.value)) {
        continue;
      }
      const std::string_view name = regPinTypeName(pins.value);
      if (!c.has(pins.reset)) {
        return fail(id, absl::StrCat("pin ", name, " without its reset"));
      }
      if (w == 1) {
        return fail(
            id,
            absl::StrCat(
                "a bit register uses reset or set, not ", "pin ", name));
      }
      const ObjId value = module_.fanin(id, c.pinIndex(pins.value));
      if (module_.op(value) != Op::kConst) {
        return fail(id, absl::StrCat("pin ", name, " is not a constant"));
      }
      // In an unordered module the constant may come after the register and
      // not be checked yet; check it before reading its value.
      if (!checkConst(value)) {
        return false;
      }
      const ConstView v = module_.constValue(value, design_.consts());
      if (v.isFill(LogicValue::kZero)) {
        return fail(
            id,
            absl::StrCat("pin ", name, " is all 0; use the ", "reset alone"));
      }
      if (v.isFill(LogicValue::kOne)) {
        return fail(id, absl::StrCat("pin ", name, " is all 1; use a set"));
      }
    }
    return true;
  }

  // Initial state of a generic register of width `w`: inline values for at
  // most kMaxInlineConstWidth bits, else a pooled constant of width `w`.
  bool checkRegInit(ObjId id, const RegInit& init, int w)
  {
    if (!init.isPooled()) {
      if (init.isNone()) {
        return true;
      }
      if (w > kMaxInlineConstWidth) {
        return fail(id,
                    absl::StrCat("a ",
                                 w,
                                 "-bit register needs a pooled "
                                 "initial state"));
      }
      const uint32_t mask = w == 32
                                ? ~uint32_t{0}
                                : (uint32_t{1} << static_cast<uint32_t>(w)) - 1;
      if ((init.known() & ~mask) != 0 || (init.value() & ~init.known()) != 0) {
        return fail(id, "initial state has bits outside the register");
      }
      return true;
    }
    if (w <= kMaxInlineConstWidth) {
      return fail(
          id,
          absl::StrCat("a ", w, "-bit register needs an inline initial state"));
    }
    if (init.constId().rawIndex() >= num_consts_) {
      return fail(id,
                  absl::StrCat("initial state ConstId ",
                               init.constId().rawIndex(),
                               " is not in the pool"));
    }
    const ConstView v = design_.consts().get(init.constId());
    if (v.width() != w) {
      return fail(
          id,
          absl::StrCat("initial state has ", v.width(), " bits, expected ", w));
    }
    return true;
  }

  bool checkLut(ObjId id)
  {
    const std::span<const ObjId> f = module_.fanins(id);
    if (!expectWidth(id, 1)) {
      return false;
    }
    const int n = static_cast<int>(f.size());
    if (n == 0 || n > kMaxLutInputs) {
      return fail(
          id,
          absl::StrCat("has ", n, " inputs, expected 1 to ", kMaxLutInputs));
    }
    for (int k = 0; k < n; ++k) {
      if (!expectFaninWidth(id, k, 1)) {
        return false;
      }
    }
    const ObjIndex table = module_.data(id);
    if (table >= num_consts_) {
      return fail(
          id,
          absl::StrCat("truth table ConstId ", table, " is not in the pool"));
    }
    const int want = static_cast<int>(uint32_t{1} << static_cast<uint32_t>(n));
    const int width
        = design_.consts().get(ConstId(static_cast<uint32_t>(table))).width();
    return width == want
           || fail(id,
                   absl::StrCat(
                       "truth table has ", width, " bits, expected ", want));
  }

  bool checkCell(ObjId id)
  {
    if (!expectWidth(id, 1)) {
      return false;
    }
    const ObjIndex cell_id = module_.data(id);
    if (cell_id >= num_cells_) {
      return fail(id,
                  absl::StrCat("LibCellId ", cell_id, " is not in the table"));
    }
    const LibCellInfo& info
        = design_.cells().info(LibCellId(static_cast<uint32_t>(cell_id)));
    if (const absl::Status supported = info.checkSupported(); !supported.ok()) {
      return fail(id, supported.message());
    }
    if (info.numOutputs() == 0 && info.numTriPins() == 0) {
      return fail(id, absl::StrCat("cell '", info.name(), "' has no outputs"));
    }
    if (info.kind() == LibCellKind::kRegister) {
      return fail(id,
                  absl::StrCat("cell '",
                               info.name(),
                               "' is sequential; use a mapped RegOut/RegIn "
                               "pair"));
    }
    if (info.kind() == LibCellKind::kBlackBox) {
      return fail(id,
                  absl::StrCat("cell '",
                               info.name(),
                               "' is not a combinational or clock-gate cell; "
                               "instantiate it as a black box"));
    }
    if (!expectFaninCount(id, module_.faninCount(id), info.numInputs())) {
      return false;
    }
    for (int k = 0; k < info.numInputs(); ++k) {
      if (!expectFaninWidth(id, k, 1)) {
        return false;
      }
    }
    if (info.numOutputs() > 1) {
      multi_output_cells_.emplace_back(
          id, LibCellId(static_cast<uint32_t>(cell_id)));
    }
    return true;
  }

  bool checkAcyclic()
  {
    if (module_.isOrdered()) {
      for (const ObjId id : module_.objects()) {
        if (module_.isDead(id)) {
          continue;
        }
        for (const ObjId fanin : module_.fanins(id)) {
          if (fanin.value() >= id.value()) {
            return fail(id,
                        absl::StrCat("module is marked ordered but fanin ",
                                     fanin.value(),
                                     " is not below it"));
          }
        }
      }
      return true;
    }

    // Kahn's algorithm over the live objects.
    const size_t size = module_.size();
    std::vector<int> pending(size, 0);  // unprocessed comb fanins
    std::vector<size_t> fanout_begin(size + 1, 0);
    for (const ObjId id : module_.objects()) {
      if (module_.isDead(id)) {
        continue;
      }
      for (const ObjId fanin : module_.fanins(id)) {
        ++pending[id.value()];
        ++fanout_begin[size_t{fanin.value()} + 1];
      }
    }
    for (size_t i = 0; i < size; ++i) {
      fanout_begin[i + 1] += fanout_begin[i];
    }
    std::vector<ObjIndex> fanouts(fanout_begin[size]);
    std::vector<size_t> cursor(fanout_begin.begin(), fanout_begin.end() - 1);
    for (const ObjId id : module_.objects()) {
      if (module_.isDead(id)) {
        continue;
      }
      for (const ObjId fanin : module_.fanins(id)) {
        fanouts[cursor[fanin.value()]++] = id.value();
      }
    }
    std::vector<ObjIndex> ready;
    for (const ObjId id : module_.objects()) {
      if (!module_.isDead(id) && pending[id.value()] == 0) {
        ready.push_back(id.value());
      }
    }
    while (!ready.empty()) {
      const ObjIndex id = ready.back();
      ready.pop_back();
      for (size_t e = fanout_begin[id]; e < fanout_begin[size_t{id} + 1]; ++e) {
        if (--pending[fanouts[e]] == 0) {
          ready.push_back(fanouts[e]);
        }
      }
    }
    for (const ObjId start : module_.objects()) {
      if (module_.isDead(start) || pending[start.value()] == 0) {
        continue;
      }
      // Walk back through unprocessed fanins until the first repeated object,
      // which lies on a combinational cycle.
      ObjId on_cycle = start;
      while (pending[on_cycle.value()] > 0) {
        pending[on_cycle.value()] = -1;
        for (const ObjId fanin : module_.fanins(on_cycle)) {
          if (pending[fanin.value()] != 0) {
            on_cycle = fanin;
            break;
          }
        }
      }
      return fail(on_cycle, "is on a combinational cycle");
    }
    return true;
  }

  const Design& design_;
  const Module& module_;
  const ModId self_;  // invalid if the module is not installed
  const size_t num_consts_;
  const size_t num_reg_classes_;
  const size_t num_cells_;
  // (owner, output) of the kFans seen so far.
  absl::flat_hash_set<std::pair<ObjIndex, ObjIndex>> fans_;
  // Live kCells and mapped kRegOuts with > 1 Liberty output pin.
  std::vector<std::pair<ObjId, LibCellId>> multi_output_cells_;
  const int num_modules_;
  // Memoized kLoopOut -> backing non-kLoopOut driver for checkLoopIn().
  absl::flat_hash_map<ObjIndex, ResolvedLoopDriver> loop_backing_driver_;
  bool has_locked_or_pins_frozen_ = false;
  std::string error_;
};

absl::Status checkWellFormed(const Design& design, const Module& module)
{
  return WellFormedChecker(design, module, ModId()).run();
}

absl::Status checkWellFormed(const Design& design)
{
  const int num_modules = design.numModules();
  for (int i = 0; i < num_modules; ++i) {
    const auto id = ModId(static_cast<uint32_t>(i));
    const absl::Status status
        = WellFormedChecker(design, design.module(id), id).run();
    if (!status.ok()) {
      return status;
    }
  }
  if (absl::Status status = checkHierarchyIsAcyclic(design); !status.ok()) {
    return status;
  }
  if (absl::Status status = checkFrozenMarks(design); !status.ok()) {
    return status;
  }
  return checkTop(design);
}

absl::Status checkOperatorInterface(const Design& design,
                                    const Module& module,
                                    const OpSpec& spec)
{
  if (absl::Status status = checkOpSpec(spec); !status.ok()) {
    return status;
  }
  const std::span<const ObjId> inputs = module.inputs();
  const int ports = numInputPorts(spec);
  if (std::ssize(inputs) != ports) {
    return absl::InvalidArgumentError(
        absl::StrCat("operator implementation has ",
                     inputs.size(),
                     " inputs, its spec has ",
                     ports,
                     " port operands"));
  }
  const size_t num_consts = design.consts().size();
  int port = 0;
  const int num_operands = static_cast<int>(spec.operands.size());
  for (int k = 0; k < num_operands; ++k) {
    const OpOperand& operand = spec.operands[k];
    if (!isPort(operand)) {
      if (operand.constant.rawIndex() >= num_consts) {
        return absl::InvalidArgumentError(absl::StrCat(
            "operator spec: constant operand ", k, " is not in the pool"));
      }
      const int width = design.consts().get(operand.constant).width();
      if (width != operand.width) {
        return absl::InvalidArgumentError(
            absl::StrCat("operator spec: constant operand ",
                         k,
                         " has width ",
                         width,
                         ", expected ",
                         operand.width));
      }
      continue;
    }
    const ObjId in = inputs[port];
    if (!module.isValid(in) || module.isDead(in) || module.op(in) != Op::kPi) {
      return absl::InvalidArgumentError(absl::StrCat(
          "operator implementation: input ", port, " is not a live Pi"));
    }
    const int width = module.width(in);
    if (width != operand.width) {
      return absl::InvalidArgumentError(
          absl::StrCat("operator implementation: input ",
                       port,
                       " has width ",
                       width,
                       ", its operand ",
                       k,
                       " has width ",
                       operand.width));
    }
    ++port;
  }
  const std::span<const ObjId> outputs = module.outputs();
  if (outputs.size() != 1) {
    return absl::InvalidArgumentError(
        absl::StrCat("operator implementation has ",
                     outputs.size(),
                     " outputs, expected 1"));
  }
  const ObjId out = outputs[0];
  if (!module.isValid(out) || module.isDead(out) || module.op(out) != Op::kPo) {
    return absl::InvalidArgumentError(
        "operator implementation: output 0 is not a live Po");
  }
  if (module.width(out) != spec.result_width) {
    return absl::InvalidArgumentError(
        absl::StrCat("operator implementation: output has width ",
                     module.width(out),
                     ", its spec's result has width ",
                     spec.result_width));
  }
  if (module.hasTriPorts()) {
    return absl::InvalidArgumentError(
        "operator implementation cannot have tri_ports");
  }
  return absl::OkStatus();
}

absl::Status checkPortNames(const Module& module)
{
  enum class PortKind : uint8_t
  {
    kInput,
    kOutput,
    kTriPort,
  };
  struct Port
  {
    NameId name;
    PortKind kind = PortKind::kInput;
    int index = 0;
  };
  auto label = [](const Port& port) {
    const char* kind = "tri_port ";
    switch (port.kind) {
      case PortKind::kInput:
        kind = "input ";
        break;
      case PortKind::kOutput:
        kind = "output ";
        break;
      case PortKind::kTriPort:
        kind = "tri_port ";
        break;
    }
    return absl::StrCat(kind, port.index);
  };
  std::vector<Port> ports;
  ports.reserve(module.inputs().size() + module.outputs().size()
                + module.triPorts().size());
  const int num_inputs = static_cast<int>(module.inputs().size());
  for (int i = 0; i < num_inputs; ++i) {
    ports.push_back(Port{
        .name = module.inputName(i),
        .kind = PortKind::kInput,
        .index = i,
    });
  }
  const int num_outputs = static_cast<int>(module.outputs().size());
  for (int i = 0; i < num_outputs; ++i) {
    ports.push_back(Port{
        .name = module.outputName(i),
        .kind = PortKind::kOutput,
        .index = i,
    });
  }
  const int num_tri = module.numTriPorts();
  for (int i = 0; i < num_tri; ++i) {
    ports.push_back(Port{
        .name = module.triPort(i).name,
        .kind = PortKind::kTriPort,
        .index = i,
    });
  }
  for (const Port& port : ports) {
    if (!port.name.isValid()) {
      return absl::InvalidArgumentError(
          absl::StrCat(label(port), " has no name"));
    }
  }
  // The first clash in port order, whatever the NameId values.
  absl::flat_hash_map<NameId, const Port*> first_with_name;
  for (const Port& port : ports) {
    const auto [it, inserted] = first_with_name.try_emplace(port.name, &port);
    if (!inserted) {
      return absl::InvalidArgumentError(absl::StrCat(
          label(*it->second), " and ", label(port), " have the same name"));
    }
  }
  return absl::OkStatus();
}

}  // namespace syn::lir

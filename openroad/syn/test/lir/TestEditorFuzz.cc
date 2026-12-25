// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Randomized tests of the Editor, compact() and the rebuild path.
//
// A fuzzer applies random edits to a random module with registers. After
// every edit the module must be well-formed, the fanout lists must match the
// fanins, and behavior-preserving edits must keep the simulated outputs and
// register next states. Each round ends with a rebuild that must reproduce
// the module record for record. The multi-threaded test is meant for TSan.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "helpers/TestLiberty.h"
#include "sta/Liberty.hh"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/LibCellTable.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/Op.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::checkWellFormed;
using ::syn::lir::Design;
using ::syn::lir::EditMode;
using ::syn::lir::Editor;
using ::syn::lir::IdRemap;
using ::syn::lir::isStateIn;
using ::syn::lir::LibCellId;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::ObjId;
using ::syn::lir::ObjIndex;
using ::syn::lir::ObjRecord;
using ::syn::lir::Op;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinType;

constexpr int kNumVectors = 4;
constexpr int kMaxLiveObjects = 250;

uint64_t mix(uint64_t x)  // splitmix64 finalizer
{
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27u)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31u);
}

uint64_t widthMask(int width)
{
  return width >= 64 ? ~uint64_t{0}
                     : (uint64_t{1} << static_cast<uint32_t>(width)) - 1;
}

bool carriesValue(Op op)
{
  return op != Op::kPo && !isStateIn(op) && op != Op::kInst;
}

// Ops the fuzzer creates and duplicates.
bool isGate(Op op)
{
  switch (op) {
    case Op::kNot:
    case Op::kNeg:
    case Op::kAnd:
    case Op::kOr:
    case Op::kXor:
    case Op::kAdd:
    case Op::kSub:
    case Op::kMux:
    case Op::kEq:
    case Op::kReduceXor:
    case Op::kSlice:
      return true;
    default:
      return false;
  }
}

// Simulated behavior: output values, and the next data value of every
// register (keyed by the name of its RegOut), for kNumVectors input
// vectors. Pis get values from their port index and RegOuts from their
// name, so the values survive renumbering.
struct Signature
{
  std::vector<uint64_t> outputs;
  std::map<uint32_t, std::vector<uint64_t>> registers;
};

class Evaluator
{
 public:
  Evaluator(const Module& module, uint64_t seed) : module_(module), seed_(seed)
  {
  }

  Signature run()
  {
    Signature s;
    for (vector_ = 0; vector_ < kNumVectors; ++vector_) {
      values_.assign(module_.size(), 0);
      done_.assign(module_.size(), 0);
      for (const ObjId out : module_.outputs()) {
        s.outputs.push_back(value(out));
      }
      for (const ObjId id : module_.objects()) {
        if (!module_.isDead(id) && module_.op(id) == Op::kRegIn) {
          const NameId name = module_.netName(module_.stateOut(id));
          s.registers[name.rawIndex()].push_back(value(module_.fanin(id, 0)));
        }
      }
    }
    return s;
  }

 private:
  uint64_t value(ObjId id)
  {
    if (done_[id.value()]) {
      return values_[id.value()];
    }
    const ObjRecord& r = module_.record(id);
    auto in = [&](int k) { return value(module_.fanin(id, k)); };
    const uint64_t salt = seed_ ^ (static_cast<uint64_t>(vector_) << 40u);
    uint64_t v = 0;
    switch (r.op) {
      case Op::kPi:
        v = mix(salt ^ static_cast<uint64_t>(module_.portIndex(id)));
        break;
      case Op::kRegOut:
        v = mix(salt ^ (uint64_t{1} << 32u) ^ module_.netName(id).rawIndex());
        break;
      case Op::kConst:
        v = r.data;  // inline, 2-state
        break;
      case Op::kPo:
        v = in(0);
        break;
      case Op::kNot:
        v = ~in(0);
        break;
      case Op::kNeg:
        v = uint64_t{0} - in(0);
        break;
      case Op::kAnd:
        v = ~uint64_t{0};
        for (int k = 0; k < module_.faninCount(id); ++k) {
          v &= in(k);
        }
        break;
      case Op::kOr:
        for (int k = 0; k < module_.faninCount(id); ++k) {
          v |= in(k);
        }
        break;
      case Op::kXor:
        for (int k = 0; k < module_.faninCount(id); ++k) {
          v ^= in(k);
        }
        break;
      case Op::kAdd:
        v = in(0) + in(1);
        break;
      case Op::kSub:
        v = in(0) - in(1);
        break;
      case Op::kMux:
        v = (in(0) & 1u) != 0 ? in(1) : in(2);
        break;
      case Op::kEq:
        v = in(0) == in(1) ? 1 : 0;
        break;
      case Op::kReduceXor:
        v = std::popcount(in(0)) % 2;
        break;
      case Op::kSlice:
        v = in(0) >> static_cast<uint32_t>(module_.sliceLsb(id));
        break;
      // The multi-output fixtures (buildMultiOutputFixture): the cell is a
      // half adder, S = A ^ B on the cell itself and CO = A & B on its kFan;
      // the child module has outputs ~a and a ^ b.
      case Op::kCell:
        v = in(0) ^ in(1);
        break;
      case Op::kFan: {
        const ObjId owner = module_.fanOwner(id);
        const uint64_t a = value(module_.fanin(owner, 0));
        const uint64_t b = value(module_.fanin(owner, 1));
        if (module_.op(owner) == Op::kCell) {
          v = a & b;
        } else {
          v = module_.fanOutput(id) == 0 ? ~a : a ^ b;
        }
        break;
      }
      default:
        ADD_FAILURE() << "the fuzzer does not create " << opName(r.op);
        break;
    }
    v &= widthMask(r.width);
    values_[id.value()] = v;
    done_[id.value()] = 1;
    return v;
  }

  const Module& module_;
  const uint64_t seed_;
  int vector_ = 0;
  std::vector<uint64_t> values_;
  std::vector<uint8_t> done_;
};

// Adds a random 8-bit or 1-bit gate or constant through a ModuleBuilder or
// an Editor. pick(width) returns an existing object of that width.
template <typename Sink, typename Pick>
ObjId addRandomGate(Sink& sink, std::mt19937_64& rng, Pick&& pick)
{
  static constexpr std::array kBitwise = {Op::kAnd, Op::kOr, Op::kXor};
  auto below = [&](int n) {
    return static_cast<int>(rng() % static_cast<uint64_t>(n));
  };
  if (below(10) < 7) {
    switch (below(8)) {
      case 0: {
        const ObjId a = pick(8);
        return sink.add(Op::kNot, 8, {a});
      }
      case 1: {
        const ObjId a = pick(8);
        return sink.add(Op::kNeg, 8, {a});
      }
      case 2:
      case 3: {
        std::vector<ObjId> fanins(2 + below(3));
        for (ObjId& fanin : fanins) {
          fanin = pick(8);
        }
        return sink.add(kBitwise[below(3)], 8, fanins);
      }
      case 4: {
        const ObjId a = pick(8);
        const ObjId b = pick(8);
        return sink.add(below(2) != 0 ? Op::kAdd : Op::kSub, 8, {a, b});
      }
      case 5:
      case 6: {
        const ObjId sel = pick(1);
        const ObjId a = pick(8);
        const ObjId b = pick(8);
        return sink.add(Op::kMux, 8, {sel, a, b});
      }
      default:
        return sink.addConst(8, below(256));
    }
  }
  switch (below(6)) {
    case 0: {
      const ObjId a = pick(8);
      const ObjId b = pick(8);
      return sink.add(Op::kEq, 1, {a, b});
    }
    case 1: {
      const ObjId a = pick(8);
      return sink.add(Op::kReduceXor, 1, {a});
    }
    case 2: {
      const ObjId a = pick(8);
      return sink.add(Op::kSlice, 1, {a}, below(8));
    }
    case 3: {
      const ObjId a = pick(1);
      const ObjId b = pick(1);
      return sink.add(kBitwise[below(3)], 1, {a, b});
    }
    case 4: {
      const ObjId a = pick(1);
      return sink.add(Op::kNot, 1, {a});
    }
    default:
      return sink.addConst(1, below(2));
  }
}

// Multi-output owners for the random module: `child`, a module with 8-bit
// inputs a and b and outputs ~a and a ^ b, and `cell`, a half adder whose
// output 0 is S and output 1 (a kFan) is CO.
struct MultiOutputFixture
{
  ModId child;
  LibCellId cell;
};

// The half adder HA(A, B) -> (S, CO), shared by every design of a test.
sta::LibertyCell* halfAdderCell()
{
  static TestLiberty* lib = new TestLiberty("fuzz_lib", "fuzz.lib");
  static sta::LibertyCell* cell = lib->halfAdder();
  return cell;
}

// Adds the child module and registers the cell in `design` (write mode).
MultiOutputFixture buildMultiOutputFixture(Design& design)
{
  int next_port = 0;
  auto port = [&] {
    return design.names().intern(absl::StrCat("port", next_port++));
  };
  ModuleBuilder b(design.names().intern("pair"));
  const ObjId a = b.addPi(port(), 8);
  const ObjId c = b.addPi(port(), 8);
  b.addPo(port(), b.add(Op::kNot, 8, {a}));
  b.addPo(port(), b.add(Op::kXor, 8, {a, c}));
  const ModId child = addModuleOrFail(design, std::move(b));
  if (!child.isValid()) {
    return {};
  }
  return {.child = child, .cell = design.cells().intern(halfAdderCell())};
}

// A random module: a clock, three 8-bit and two 1-bit inputs, one 8-bit
// register per name (each also read by an output, so sweep keeps it), with
// `multi` two instances of its child (both kFans) and two of its cell (with
// the CO pin), 40 random gates and four more outputs. Needs write mode.
ModId buildRandomModule(Design& design,
                        NameId name,
                        std::span<const NameId> reg_names,
                        const RegClass& flop,
                        uint64_t seed,
                        const MultiOutputFixture* multi = nullptr)
{
  std::mt19937_64 rng(seed);
  ModuleBuilder b(name);
  const RegClassId reg_class = b.regClasses().intern(flop);
  std::array<std::vector<ObjId>, 2> by_width;  // [0]: 1 bit, [1]: 8 bits
  auto pick = [&](int width) {
    const std::vector<ObjId>& ids = by_width[width == 8 ? 1 : 0];
    return ids[rng() % ids.size()];
  };
  int next_port = 0;
  auto port = [&] {
    return design.names().intern(absl::StrCat("port", next_port++));
  };
  const ObjId clk = b.addPi(port(), 1);
  for (int i = 0; i < 3; ++i) {
    by_width[1].push_back(b.addPi(port(), 8));
  }
  for (int i = 0; i < 2; ++i) {
    by_width[0].push_back(b.addPi(port(), 1));
  }
  std::vector<ObjId> regs;
  for (const NameId reg_name : reg_names) {
    const ObjId q = b.addRegisterOut(8, reg_class);
    b.setNetName(q, reg_name);
    regs.push_back(q);
    by_width[1].push_back(q);
  }
  if (multi != nullptr) {
    for (int i = 0; i < 2; ++i) {
      const ObjId inst
          = b.add(Op::kInst, 0, {pick(8), pick(8)}, multi->child.value());
      by_width[1].push_back(b.add(Op::kFan, 8, {inst}, 0));
      by_width[1].push_back(b.add(Op::kFan, 8, {inst}, 1));
      const ObjId cell
          = b.add(Op::kCell, 1, {pick(1), pick(1)}, multi->cell.rawIndex());
      by_width[0].push_back(cell);
      by_width[0].push_back(b.add(Op::kFan, 1, {cell}, 1));
    }
  }
  for (int i = 0; i < 40; ++i) {
    const ObjId gate = addRandomGate(b, rng, pick);
    by_width[b.width(gate) == 8 ? 1 : 0].push_back(gate);
  }
  for (const ObjId q : regs) {
    const ObjId d = pick(8);
    b.addRegisterIn(q, {d, clk});
  }
  for (int i = 0; i < 3; ++i) {
    b.addPo(port(), pick(8));
  }
  b.addPo(port(), pick(1));
  for (const ObjId q : regs) {
    b.addPo(port(), q);
  }
  return addModuleOrFail(design, std::move(b));
}

// A rebuild that copies every live object of an ordered module.
ModuleBuilder copyAll(const Module& src)
{
  ModuleBuilder b(src);
  std::vector<ObjId> fanins;
  for (const ObjId id : src.objects()) {
    if (src.isDead(id)) {
      continue;
    }
    fanins.clear();
    for (const ObjId fanin : src.fanins(id)) {
      fanins.push_back(b.copyOf(fanin));
    }
    b.copy(id, fanins);
  }
  return b;
}

// One fanout: `user` reads `object` at fanin `index`.
struct FanoutEntry
{
  ObjIndex object;
  ObjIndex user;
  int index;

  auto operator<=>(const FanoutEntry&) const = default;
};

class Fuzzer
{
 public:
  // `multi_output`: the module has instances and cells (MultiOutputFixture),
  // and the identity-rule edits run too.
  Fuzzer(Design& design, ModId id, uint64_t seed, bool multi_output = false)
      : design_(design),
        id_(id),
        seed_(seed),
        multi_output_(multi_output),
        rng_(seed)
  {
  }

  // Runs `rounds` rounds of edits. Rounds before `first_checked_round` only
  // replay their edits (the same ones: checks draw no random numbers) to
  // reach the state of the first checked round; they are neither checked
  // nor counted.
  absl::Status run(int rounds, int edits_per_round, int first_checked_round = 0)
  {
    for (int round = 0; round < rounds; ++round) {
      checking_ = round >= first_checked_round;
      Module& m = design_.module(id_);
      if (checking_) {
        baseline_ = evaluate(m);
      }
      {
        Editor e(m);
        for (int step = 0; step < edits_per_round; ++step) {
          if (absl::Status s = randomEdit(e); !s.ok()) {
            return annotate(s, round, step);
          }
        }
        if (absl::Status s = compactAndCheck(e, "final compact"); !s.ok()) {
          return annotate(s, round, edits_per_round);
        }
      }
      edit_ = "rebuild";
      if (absl::Status s = rebuildAndCheck(); !s.ok()) {
        return annotate(s, round, edits_per_round);
      }
    }
    return absl::OkStatus();
  }

  int numEdits() const { return num_edits_; }
  // Edits applied (not skipped), by kind.
  const std::map<std::string, int>& applied() const { return applied_; }

 private:
  enum class Effect
  {
    kSkipped,    // nothing applicable
    kChanged,    // behavior may change
    kPreserved,  // same behavior
    kSwept,      // same outputs; unread registers may be gone
  };

  absl::Status annotate(const absl::Status& s, int round, int step) const
  {
    return absl::Status(s.code(),
                        absl::StrCat("seed ",
                                     seed_,
                                     ", round ",
                                     round,
                                     ", step ",
                                     step,
                                     " (",
                                     edit_,
                                     "): ",
                                     s.message()));
  }

  int below(int n)
  {
    return static_cast<int>(rng_() % static_cast<uint64_t>(n));
  }

  Signature evaluate(const Module& m) const
  {
    return Evaluator(m, seed_ * 7919 + 1).run();
  }

  // A random live object satisfying `pred`, or an invalid id.
  template <typename Pred>
  ObjId pickLive(const Module& m, Pred&& pred)
  {
    std::vector<ObjId>& candidates = candidates_;  // reused: no allocation
    candidates.clear();
    for (const ObjId id : m.objects()) {
      if (!m.isDead(id) && pred(id)) {
        candidates.push_back(id);
      }
    }
    return candidates.empty()
               ? ObjId()
               : candidates[below(static_cast<int>(candidates.size()))];
  }

  ObjId pickValue(const Module& m, int width)
  {
    return pickLive(m, [&](ObjId id) {
      return carriesValue(m.op(id)) && m.width(id) == width;
    });
  }

  // `id` and every object that depends on it combinationally (its
  // transitive fanout). Valid until the next call.
  const std::vector<uint8_t>& fanoutCone(Editor& e, ObjId id)
  {
    std::vector<uint8_t>& in_cone = cone_;
    in_cone.assign(e.module().size(), 0);
    std::vector<ObjId>& stack = cone_stack_;
    stack.assign(1, id);
    in_cone[id.value()] = 1;
    while (!stack.empty()) {
      const ObjId current = stack.back();
      stack.pop_back();
      for (const Editor::Fanout& fanout : e.fanouts(current)) {
        if (!in_cone[fanout.object.value()]) {
          in_cone[fanout.object.value()] = 1;
          stack.push_back(fanout.object);
        }
      }
    }
    return in_cone;
  }

  // A value of `width` that does not depend on anything in `cone`.
  ObjId pickOutside(const Module& m,
                    int width,
                    const std::vector<uint8_t>& cone)
  {
    return pickLive(m, [&](ObjId id) {
      return carriesValue(m.op(id)) && m.width(id) == width
             && !cone[id.value()];
    });
  }

  int numLive(const Module& m) const
  {
    int n = 0;
    for (const ObjId id : m.objects()) {
      n += m.isDead(id) ? 0 : 1;
    }
    return n;
  }

  // A Liberty pin: a kFan of a kCell, which lives and dies with its cell.
  static bool isLibertyPin(const Module& m, ObjId id)
  {
    return m.op(id) == Op::kFan && m.op(m.fanin(id, 0)) == Op::kCell;
  }

  absl::Status randomEdit(Editor& e)
  {
    const Module& m = e.module();
    num_edits_ += checking_ ? 1 : 0;
    Effect effect = Effect::kSkipped;
    if (multi_output_ && below(100) < 20) {
      const int which = below(3);
      if (which == 0) {
        effect = replaceOwnerByDuplicate(e);
      } else if (which == 1) {
        effect = getOrAddFan(e);
      } else {
        edit_ = "commit";
        if (absl::Status s = e.commit(design_); !s.ok()) {
          return s;
        }
        effect = Effect::kPreserved;
      }
      if (effect != Effect::kSkipped && checking_) {
        ++applied_[edit_];
      }
      return check(e, effect);
    }
    int choice = below(100);
    if (choice < 20 && numLive(m) > kMaxLiveObjects) {
      choice = 99;  // sweep instead of growing further
    }
    if (choice < 20) {
      edit_ = "add gate";
      addRandomGate(e, rng_, [&](int w) { return pickValue(m, w); });
      effect = Effect::kPreserved;  // nothing reads it yet
    } else if (choice < 42) {
      effect = rewireOneFanin(e);
    } else if (choice < 50) {
      effect = resizeBitwise(e);
    } else if (choice < 60) {
      effect = transferFanouts(e);
    } else if (choice < 70) {
      effect = replaceByDuplicate(e);
    } else if (choice < 78) {
      effect = insertDoubleInversion(e);
    } else if (choice < 92) {
      effect = removeUnused(e);
    } else if (choice < 96) {
      return compactAndCheck(e);
    } else {
      edit_ = "sweep";
      e.sweep();
      effect = Effect::kSwept;
    }
    if (effect != Effect::kSkipped && checking_) {
      ++applied_[edit_];
    }
    return check(e, effect);
  }

  Effect rewireOneFanin(Editor& e)
  {
    edit_ = "setFanin";
    const Module& m = e.module();
    // A kFan's fanin is its owner (Editor.h).
    const ObjId user = pickLive(m, [&](ObjId id) {
      return m.faninCount(id) > 0 && m.op(id) != Op::kFan;
    });
    if (!user.isValid()) {
      return Effect::kSkipped;
    }
    const int k = below(m.faninCount(user));
    const int width = m.width(m.fanin(user, k));
    const ObjId driver = pickOutside(m, width, fanoutCone(e, user));
    if (!driver.isValid()) {
      return Effect::kSkipped;
    }
    e.setFanin(user, k, driver);
    return Effect::kChanged;
  }

  Effect resizeBitwise(Editor& e)
  {
    edit_ = "setFanins";
    const Module& m = e.module();
    const ObjId user = pickLive(m, [&](ObjId id) {
      const Op op = m.op(id);
      return op == Op::kAnd || op == Op::kOr || op == Op::kXor;
    });
    if (!user.isValid()) {
      return Effect::kSkipped;
    }
    const std::vector<uint8_t>& cone = fanoutCone(e, user);
    std::vector<ObjId> fanins(2 + below(3));
    for (ObjId& fanin : fanins) {
      fanin = pickOutside(m, m.width(user), cone);
      if (!fanin.isValid()) {
        return Effect::kSkipped;
      }
    }
    e.setFanins(user, fanins);
    return Effect::kChanged;
  }

  Effect transferFanouts(Editor& e)
  {
    edit_ = "transferFanouts";
    const Module& m = e.module();
    const ObjId from = pickLive(m, [&](ObjId id) {
      return carriesValue(m.op(id)) && m.op(id) != Op::kRegOut
             && e.hasFanouts(id);
    });
    if (!from.isValid()) {
      return Effect::kSkipped;
    }
    const ObjId to = pickOutside(m, m.width(from), fanoutCone(e, from));
    if (!to.isValid()) {
      return Effect::kSkipped;
    }
    e.transferFanouts(from, to);
    // A cell keeps its pins, which may be read; a pin dies with its cell.
    if (m.op(from) != Op::kPi && m.op(from) != Op::kCell
        && !isLibertyPin(m, from) && below(2) == 0) {
      edit_ = "transferFanouts + remove";
      e.remove(from);
    }
    return Effect::kChanged;
  }

  Effect replaceByDuplicate(Editor& e)
  {
    edit_ = "replace by duplicate";
    const Module& m = e.module();
    const ObjId old = pickLive(m, [&](ObjId id) {
      return isGate(m.op(id)) || m.op(id) == Op::kConst;
    });
    if (!old.isValid()) {
      return Effect::kSkipped;
    }
    const ObjRecord r = m.record(old);
    ObjId copy;
    if (r.op == Op::kConst) {
      if (!m.isInlineConst(old)) {
        return fail("replaceByDuplicate() encountered a pooled constant");
      }
      copy = e.addConst(r.width, r.data, r.fanin_begin);
    } else {
      const std::span<const ObjId> old_fanins = m.fanins(old);
      const std::vector<ObjId> fanins(old_fanins.begin(), old_fanins.end());
      copy = e.add(r.op, r.width, fanins, r.data);
    }
    e.replace(old, copy);
    return Effect::kPreserved;
  }

  Effect insertDoubleInversion(Editor& e)
  {
    edit_ = "double inversion";
    const Module& m = e.module();
    const ObjId value = pickLive(m, [&](ObjId id) {
      return carriesValue(m.op(id)) && e.hasFanouts(id);
    });
    if (!value.isValid()) {
      return Effect::kSkipped;
    }
    // A kFan reading its owner is identity, not a rewirable fanout.
    std::vector<Editor::Fanout> fanouts;
    for (const Editor::Fanout& f : e.fanouts(value)) {
      if (m.op(f.object) != Op::kFan) {
        fanouts.push_back(f);
      }
    }
    if (fanouts.empty()) {
      return Effect::kSkipped;
    }
    const Editor::Fanout fanout
        = fanouts[below(static_cast<int>(fanouts.size()))];
    const int width = m.width(value);
    const ObjId once = e.add(Op::kNot, width, {value});
    const ObjId twice = e.add(Op::kNot, width, {once});
    e.setFanin(fanout.object, fanout.index, twice);
    return Effect::kPreserved;
  }

  Effect removeUnused(Editor& e)
  {
    edit_ = "remove";
    const Module& m = e.module();
    const ObjId victim = pickLive(m, [&](ObjId id) {
      const Op op = m.op(id);
      return op != Op::kPi && op != Op::kPo && !isStateIn(op)
             && op != Op::kRegOut && !isLibertyPin(m, id) && !e.hasFanouts(id);
    });
    if (!victim.isValid()) {
      return Effect::kSkipped;
    }
    e.remove(victim);
    return Effect::kPreserved;
  }

  // replace() of an instance or a cell by a fresh duplicate (same module or
  // master, same fanins): the readers of each read kFan of the old owner
  // move to the duplicate's kFan of the same output, and the old owner dies
  // with all its kFans.
  Effect replaceOwnerByDuplicate(Editor& e)
  {
    edit_ = "replace owner";
    const Module& m = e.module();
    const ObjId old = pickLive(m, [&](ObjId id) {
      return m.op(id) == Op::kInst || m.op(id) == Op::kCell;
    });
    if (!old.isValid()) {
      return Effect::kSkipped;
    }
    std::vector<ObjId> old_fans;
    for (const Editor::Fanout& f : e.fanouts(old)) {
      if (m.op(f.object) == Op::kFan) {
        old_fans.push_back(f.object);
      }
    }
    const std::span<const ObjId> old_fanins = m.fanins(old);
    const std::vector<ObjId> fanins(old_fanins.begin(), old_fanins.end());
    const ObjId copy = e.add(m.op(old), m.width(old), fanins, m.data(old));
    if (m.op(old) == Op::kCell) {
      e.getOrAddFan(copy, 1, 1);  // Liberty pins exist from the cell's creation
    }
    e.replace(old, copy);
    if (!m.isDead(old)) {
      return fail("the replaced owner is alive");
    }
    for (const ObjId fan : old_fans) {
      if (!m.isDead(fan)) {
        return fail("a kFan of the replaced owner is alive");
      }
    }
    return Effect::kPreserved;
  }

  // getOrAddFan() of a random output of an instance or a cell: the same kFan on
  // a second call, and an existing kFan if the output had one. Half the
  // time a gate that the owner does not depend on then reads it.
  Effect getOrAddFan(Editor& e)
  {
    edit_ = "getOrAddFan";
    const Module& m = e.module();
    const ObjId owner = pickLive(m, [&](ObjId id) {
      return m.op(id) == Op::kInst || m.op(id) == Op::kCell;
    });
    if (!owner.isValid()) {
      return Effect::kSkipped;
    }
    const bool is_cell = m.op(owner) == Op::kCell;
    const int output = is_cell ? 1 : below(2);
    const int width = is_cell ? 1 : 8;
    ObjId existing;
    for (const Editor::Fanout& f : e.fanouts(owner)) {
      if (m.op(f.object) == Op::kFan && m.fanOutput(f.object) == output) {
        existing = f.object;
      }
    }
    const ObjId fan = e.getOrAddFan(owner, output, width);
    if ((existing.isValid() && fan != existing)
        || e.getOrAddFan(owner, output, width) != fan) {
      return fail("getOrAddFan() made a second kFan for one output");
    }
    if (below(2) == 0) {
      return Effect::kPreserved;  // unread
    }
    const ObjId user = pickLive(m, [&](ObjId id) {
      return isGate(m.op(id)) && m.width(m.fanin(id, 0)) == width;
    });
    // Reading the kFan from the owner's own fanin cone would close a cycle.
    if (!user.isValid() || fanoutCone(e, user)[owner.value()]) {
      return Effect::kPreserved;
    }
    edit_ = "getOrAddFan + read";
    e.setFanin(user, 0, fan);
    return Effect::kChanged;
  }

  // Records an identity violation found by an edit; check() reports it.
  Effect fail(const char* message)
  {
    fail_ = message;
    return Effect::kPreserved;
  }

  absl::Status compactAndCheck(Editor& e, const char* label = "compact")
  {
    edit_ = label;
    if (!checking_) {
      e.compact();
      return absl::OkStatus();
    }
    ++applied_["compact"];
    const Module& m = e.module();
    struct Before
    {
      Op op;
      int width;
      NameId name;
      bool dead;
    };
    std::vector<Before> before;
    for (const ObjId id : m.objects()) {
      before.push_back({
          .op = m.op(id),
          .width = m.width(id),
          .name = m.netName(id),
          .dead = m.isDead(id),
      });
    }
    const IdRemap remap = e.compact();
    if (!m.isOrdered()) {
      return absl::InternalError("compact() left the module unordered");
    }
    for (ObjIndex i = 0; i < before.size(); ++i) {
      const ObjId now = remap(ObjId(i));
      if (before[i].dead) {
        if (now.isValid()) {
          return absl::InternalError(
              absl::StrCat("dead object ", i, " maps to ", now.value()));
        }
        continue;
      }
      if (!m.isValid(now) || m.op(now) != before[i].op
          || m.width(now) != before[i].width
          || m.netName(now) != before[i].name) {
        return absl::InternalError(absl::StrCat(
            "object ", i, " maps to a different object ", now.value()));
      }
    }
    return check(e, Effect::kPreserved);
  }

  absl::Status check(Editor& e, Effect effect)
  {
    if (!fail_.empty()) {
      return absl::InternalError(fail_);
    }
    if (effect == Effect::kSkipped || !checking_) {
      return absl::OkStatus();
    }
    const Module& m = e.module();
    if (absl::Status s = checkWellFormed(design_, m); !s.ok()) {
      return s;
    }
    if (absl::Status s = checkFanouts(e); !s.ok()) {
      return s;
    }
    Signature now = evaluate(m);
    if (effect == Effect::kPreserved || effect == Effect::kSwept) {
      if (now.outputs != baseline_.outputs) {
        return absl::InternalError("the outputs changed");
      }
      for (const auto& [name, values] : now.registers) {
        const auto it = baseline_.registers.find(name);
        if (it == baseline_.registers.end() || it->second != values) {
          return absl::InternalError(
              absl::StrCat("register ", name, " changed"));
        }
      }
      if (effect == Effect::kPreserved
          && now.registers.size() != baseline_.registers.size()) {
        return absl::InternalError("a register disappeared");
      }
    }
    baseline_ = std::move(now);
    return absl::OkStatus();
  }

  // The Editor's fanout lists against the fanins: both as sorted
  // (object, user, index) lists over the live objects, in reused buffers.
  absl::Status checkFanouts(Editor& e)
  {
    const Module& m = e.module();
    std::vector<FanoutEntry>& expected = expected_fanouts_;
    std::vector<FanoutEntry>& got = got_fanouts_;
    expected.clear();
    got.clear();
    for (const ObjId user : m.objects()) {
      if (m.isDead(user)) {
        if (e.hasFanouts(user)) {
          return absl::InternalError(
              absl::StrCat("dead object ", user.value(), " still has fanouts"));
        }
        continue;
      }
      const std::span<const ObjId> fanins = m.fanins(user);
      const int num_fanins = static_cast<int>(fanins.size());
      for (int k = 0; k < num_fanins; ++k) {
        expected.push_back(
            {.object = fanins[k].value(), .user = user.value(), .index = k});
      }
      const int64_t before_got = static_cast<int64_t>(got.size());
      e.forEachFanout(user, [&](const Editor::Fanout& fanout) {
        got.push_back({
            .object = user.value(),
            .user = fanout.object.value(),
            .index = fanout.index,
        });
      });
      const int64_t walked = static_cast<int64_t>(got.size()) - before_got;
      if (e.numFanouts(user) != walked || e.hasFanouts(user) != (walked > 0)) {
        return absl::InternalError(
            absl::StrCat("fanout count mismatch on object ", user.value()));
      }
    }
    std::ranges::sort(expected);
    std::ranges::sort(got);
    if (got == expected) {
      return absl::OkStatus();
    }
    // The first object whose list differs.
    const auto [g, x] = std::ranges::mismatch(got, expected);
    ObjIndex id = 0;
    if (g == got.end()) {
      id = x->object;
    } else if (x == expected.end()) {
      id = g->object;
    } else {
      id = std::min(g->object, x->object);
    }
    auto count = [id](const std::vector<FanoutEntry>& list) {
      return std::count_if(list.begin(), list.end(), [id](const auto& f) {
        return f.object == id;
      });
    };
    return absl::InternalError(absl::StrCat("the fanout list of object ",
                                            id,
                                            " has ",
                                            count(got),
                                            " entries, expected ",
                                            count(expected)));
  }

  absl::Status rebuildAndCheck()
  {
    const Module before = design_.module(id_).clone();
    absl::StatusOr<IdRemap> remap = copyAll(before).install(design_, id_);
    if (!remap.ok()) {
      return remap.status();
    }
    if (!checking_) {
      return absl::OkStatus();
    }
    const Module& after = design_.module(id_);
    if (after.size() != before.size()
        || after.faninArenaSize() != before.faninArenaSize()
        || after.revision() != before.revision() + 1) {
      return absl::InternalError("the rebuild changed the module's shape");
    }
    for (const ObjId id : before.objects()) {
      const ObjRecord& r0 = before.record(id);
      const ObjRecord& r1 = after.record(id);
      const std::span<const ObjId> f0 = before.fanins(id);
      const std::span<const ObjId> f1 = after.fanins(id);
      if ((*remap)(id) != id || r0.op != r1.op || r0.flags != r1.flags
          || r0.width != r1.width || r0.data != r1.data
          || r0.fanin_count != r1.fanin_count
          || r0.fanin_begin != r1.fanin_begin || !std::ranges::equal(f0, f1)
          || before.netName(id) != after.netName(id)
          || before.instName(id) != after.instName(id)) {
        return absl::InternalError(
            absl::StrCat("the rebuild changed object ", id.value()));
      }
    }
    Signature now = evaluate(after);
    if (now.outputs != baseline_.outputs
        || now.registers != baseline_.registers) {
      return absl::InternalError("the rebuild changed the behavior");
    }
    return absl::OkStatus();
  }

  Design& design_;
  const ModId id_;
  const uint64_t seed_;
  const bool multi_output_;
  std::mt19937_64 rng_;
  bool checking_ = true;
  Signature baseline_;
  std::string edit_;
  std::string fail_;
  int num_edits_ = 0;
  std::map<std::string, int> applied_;
  // Scratch buffers, reused across edits.
  std::vector<ObjId> candidates_;
  std::vector<uint8_t> cone_;
  std::vector<ObjId> cone_stack_;
  std::vector<FanoutEntry> expected_fanouts_;
  std::vector<FanoutEntry> got_fanouts_;
};

RegClass flopClass()
{
  return RegClass::generic(
      RegFlags(), regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock));
}

std::vector<NameId> internRegisterNames(Design& design, int count)
{
  std::vector<NameId> names;
  names.reserve(count);
  for (int i = 0; i < count; ++i) {
    names.push_back(design.names().intern(absl::StrCat("r", i)));
  }
  return names;
}

// Edit counts summed over the cases (one per seed and round) of a fuzz
// suite. The suite checks them once every case ran, not when a filter runs
// only some.
struct FuzzTotals
{
  int cases = 0;
  int edits = 0;
  std::map<std::string, int> applied;
};

// Fuzzes one random module (`multi_output`: with instances and cells) for
// `seed`, checking round `round` after replaying the rounds before it, and
// adds its edit counts to `totals`.
void fuzzRound(uint64_t seed,
               bool multi_output,
               int round,
               int edits_per_round,
               FuzzTotals& totals)
{
  Design design(kCheckWellFormed);
  ModId id;
  {
    Design::ExclusiveWriteScope write(design);
    MultiOutputFixture multi;
    if (multi_output) {
      multi = buildMultiOutputFixture(design);
    }
    const std::vector<NameId> regs = internRegisterNames(design, 2);
    id = buildRandomModule(design,
                           design.names().intern("m"),
                           regs,
                           flopClass(),
                           seed,
                           multi_output ? &multi : nullptr);
  }
  ASSERT_TRUE(checkWellFormed(design, design.module(id)).ok());
  Fuzzer fuzzer(design, id, seed, multi_output);
  const absl::Status status = fuzzer.run(round + 1, edits_per_round, round);
  ASSERT_TRUE(status.ok()) << status;
  ++totals.cases;
  totals.edits += fuzzer.numEdits();
  for (const auto& [kind, count] : fuzzer.applied()) {
    totals.applied[kind] += count;
  }
}

// Every kind of edit in `kinds` ran at least `min_count` times.
void expectApplied(const FuzzTotals& totals,
                   std::span<const char* const> kinds,
                   int min_count)
{
  for (const char* kind : kinds) {
    const auto it = totals.applied.find(kind);
    EXPECT_GE(it == totals.applied.end() ? 0 : it->second, min_count) << kind;
  }
}

constexpr int kRandomSeeds = 16;
constexpr int kRandomRounds = 4;
constexpr int kRandomEdits = 300;

// One case per seed and round, so each stays short.
using SeedRound = std::tuple<uint64_t, int>;

std::string seedRoundName(const ::testing::TestParamInfo<SeedRound>& info)
{
  return absl::StrCat(
      "Seed", std::get<0>(info.param), "Round", std::get<1>(info.param));
}

class RandomEditsTest : public ::testing::TestWithParam<SeedRound>
{
 protected:
  static FuzzTotals& totals()
  {
    static FuzzTotals* t = new FuzzTotals;
    return *t;
  }
  static void SetUpTestSuite() { totals() = {}; }
  static void TearDownTestSuite()
  {
    const FuzzTotals& t = totals();
    if (t.cases != kRandomSeeds * kRandomRounds) {
      return;
    }
    EXPECT_EQ(t.edits, kRandomSeeds * kRandomRounds * kRandomEdits);
    // Every kind of edit ran often enough to matter.
    static constexpr std::array kKinds = {
        "add gate",
        "setFanin",
        "setFanins",
        "transferFanouts",
        "transferFanouts + remove",
        "replace by duplicate",
        "double inversion",
        "remove",
        "sweep",
        "compact",
    };
    expectApplied(t, kKinds, 100);
  }
};

TEST_P(RandomEditsTest, RandomEditsKeepTheModuleConsistent)
{
  const auto [seed, round] = GetParam();
  fuzzRound(seed, /*multi_output=*/false, round, kRandomEdits, totals());
}

INSTANTIATE_TEST_SUITE_P(
    Fuzz,
    RandomEditsTest,
    ::testing::Combine(::testing::Range<uint64_t>(1, kRandomSeeds + 1),
                       ::testing::Range(0, kRandomRounds)),
    seedRoundName);

constexpr int kMultiSeeds = 10;
constexpr int kMultiRounds = 3;

// Instances and Liberty cells with their kFans under the same random edits,
// plus replace() of owners, getOrAddFan() and commit() (the identity rules).
// One case per seed and round.
class MultiOutputOwnersTest : public ::testing::TestWithParam<SeedRound>
{
 protected:
  static FuzzTotals& totals()
  {
    static FuzzTotals* t = new FuzzTotals;
    return *t;
  }
  static void SetUpTestSuite() { totals() = {}; }
  static void TearDownTestSuite()
  {
    const FuzzTotals& t = totals();
    if (t.cases != kMultiSeeds * kMultiRounds) {
      return;
    }
    static constexpr std::array kKinds = {
        "replace owner",
        "getOrAddFan",
        "getOrAddFan + read",
        "commit",
        "transferFanouts",
        "double inversion",
        "sweep",
        "compact",
    };
    expectApplied(t, kKinds, 30);
  }
};

TEST_P(MultiOutputOwnersTest, MultiOutputOwnersKeepTheirFans)
{
  const auto [seed, round] = GetParam();
  fuzzRound(
      seed, /*multi_output=*/true, round, /*edits_per_round=*/200, totals());
}

INSTANTIATE_TEST_SUITE_P(
    Fuzz,
    MultiOutputOwnersTest,
    ::testing::Combine(::testing::Range<uint64_t>(1, kMultiSeeds + 1),
                       ::testing::Range(0, kMultiRounds)),
    seedRoundName);

// EditMode::kBulk: rounds of duplicate-and-redirect edits, in both directions,
// with an occasional sweep mid-round. After each round's compact() the module
// is ordered, well-formed and simulates the same.
TEST(EditorFuzzTest, BulkRedirectsPreserveBehavior)
{
  constexpr int kSeeds = 20;
  constexpr int kRounds = 4;
  constexpr int kSteps = 100;
  int redirects = 0;
  for (uint64_t seed = 1; seed <= uint64_t{kSeeds}; ++seed) {
    Design design(kCheckWellFormed);
    ModId id;
    {
      Design::ExclusiveWriteScope write(design);
      const std::vector<NameId> regs = internRegisterNames(design, 2);
      id = buildRandomModule(
          design, design.names().intern("m"), regs, flopClass(), seed);
    }
    Module& m = design.module(id);
    const Signature before = Evaluator(m, seed).run();
    std::mt19937_64 rng(seed);
    std::vector<ObjId> gates;
    std::vector<ObjId> fanins;
    for (int round = 0; round < kRounds; ++round) {
      {
        Editor e(m, EditMode::kBulk);
        for (int step = 0; step < kSteps; ++step) {
          gates.clear();
          for (const ObjId obj : m.objects()) {
            if (!m.isDead(obj) && isGate(m.op(obj))) {
              gates.push_back(obj);
            }
          }
          ASSERT_FALSE(gates.empty()) << "seed " << seed;
          const ObjId old = gates[rng() % gates.size()];
          fanins.clear();
          for (const ObjId f : m.fanins(old)) {
            fanins.push_back(e.resolve(f));
          }
          const ObjId copy
              = e.add(m.op(old), m.width(old), fanins, m.data(old));
          if (rng() % 2 == 0) {
            e.replace(old, copy);
          } else {
            e.replace(copy, old);
          }
          ++redirects;
          if (rng() % 20 == 0) {
            e.sweep();
          }
        }
        e.compact();
      }
      ASSERT_TRUE(m.isOrdered()) << "seed " << seed;
      const absl::Status s = checkWellFormed(design, m);
      ASSERT_TRUE(s.ok()) << "seed " << seed << ", round " << round << ": "
                          << s;
      const Signature now = Evaluator(m, seed).run();
      ASSERT_EQ(now.outputs, before.outputs) << "seed " << seed;
      ASSERT_EQ(now.registers, before.registers) << "seed " << seed;
    }
  }
  EXPECT_EQ(redirects, kSeeds * kRounds * kSteps);
}

// One thread per module, all on a read-only design: edits, compaction and
// rebuild + install (Design::replaceModule) of different modules run in
// parallel while the design-wide tables are only read. One case per checked
// round; the rounds before it are replayed, in parallel too.
class ParallelEditsTest : public ::testing::TestWithParam<int>
{
};

TEST_P(ParallelEditsTest, ParallelEditsOfDifferentModules)
{
  const int round = GetParam();
  constexpr int kModules = 8;
  Design design(kCheckWellFormed);
  std::vector<ModId> ids;
  {
    Design::ExclusiveWriteScope write(design);
    const std::vector<NameId> regs = internRegisterNames(design, 2);
    const RegClass flop = flopClass();
    for (int i = 0; i < kModules; ++i) {
      ids.push_back(
          buildRandomModule(design,
                            design.names().intern(absl::StrCat("m", i)),
                            regs,
                            flop,
                            100 + i));
    }
  }
  ASSERT_TRUE(design.isReadOnly());

  std::vector<absl::Status> results(kModules);
  std::vector<std::thread> threads;
  threads.reserve(kModules);
  for (int i = 0; i < kModules; ++i) {
    threads.emplace_back([&, i] {
      Fuzzer fuzzer(design, ids[i], 100 + i);
      results[i] = fuzzer.run(round + 1, /*edits_per_round=*/100, round);
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  for (const absl::Status& status : results) {
    EXPECT_TRUE(status.ok()) << status;
  }
  EXPECT_TRUE(checkWellFormed(design).ok());
  EXPECT_EQ(design.consts().size(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Rounds, ParallelEditsTest, ::testing::Range(0, 3));

}  // namespace
}  // namespace syn::test

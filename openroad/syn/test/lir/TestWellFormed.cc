// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/LirTestUtils.h"
#include "helpers/TestLiberty.h"
#include "helpers/WellFormedFixtures.h"
#include "sta/PortDirection.hh"
#include "syn/lir/BitRange.h"
#include "syn/lir/ConstPool.h"
#include "syn/lir/Design.h"
#include "syn/lir/Editor.h"
#include "syn/lir/Ids.h"
#include "syn/lir/LibCellTable.h"
#include "syn/lir/Module.h"
#include "syn/lir/ModuleBuilder.h"
#include "syn/lir/NameInterner.h"
#include "syn/lir/ObjAttributes.h"
#include "syn/lir/Op.h"
#include "syn/lir/OperatorSpec.h"
#include "syn/lir/RegClassPool.h"
#include "syn/lir/RegPinTypes.h"
#include "syn/lir/SourceLoc.h"
#include "syn/lir/TriTypes.h"
#include "syn/lir/WellFormed.h"

namespace syn::test {
namespace {

using ::syn::lir::BitRange;
using ::syn::lir::BoundaryOpt;
using ::syn::lir::checkOperatorInterface;
using ::syn::lir::checkWellFormed;
using ::syn::lir::ConstId;
using ::syn::lir::ConstPool;
using ::syn::lir::Design;
using ::syn::lir::Editor;
using ::syn::lir::kFaninCountEscape;
using ::syn::lir::kObjIdBits;
using ::syn::lir::LibCellId;
using ::syn::lir::ModId;
using ::syn::lir::Module;
using ::syn::lir::ModuleBuilder;
using ::syn::lir::NameId;
using ::syn::lir::ObjAttributes;
using ::syn::lir::ObjId;
using ::syn::lir::ObjIndex;
using ::syn::lir::ObjRecord;
using ::syn::lir::Op;
using ::syn::lir::opName;
using ::syn::lir::OpOperand;
using ::syn::lir::OpSpec;
using ::syn::lir::RegClass;
using ::syn::lir::RegClassId;
using ::syn::lir::RegFlags;
using ::syn::lir::RegInit;
using ::syn::lir::regPinBit;
using ::syn::lir::RegPinMask;
using ::syn::lir::RegPinType;
using ::syn::lir::SourceLoc;
using ::syn::lir::TableMode;
using ::syn::lir::TriPortDir;

using ::testing::HasSubstr;

// Expects an InvalidArgument error whose message contains `substr`.
void expectInvalid(const absl::Status& status,
                   std::string_view substr,
                   const std::source_location loc
                   = std::source_location::current())
{
  const ::testing::ScopedTrace trace(
      loc.file_name(), static_cast<int>(loc.line()), "expectInvalid()");
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument) << status;
  EXPECT_THAT(status.message(), HasSubstr(substr));
}

TEST_F(WellFormedTest, AcceptsEveryOpWhenWellFormed)
{
  // A child for Inst/Fan: y = ~a.
  ModuleBuilder child(design_.names().intern("inv"));
  child.addPo(pn(design_),
              child.add(Op::kNot, 4, {child.addPi(pn(design_), 4)}));
  const ModId inv = addModuleOrFail(design_, std::move(child));
  ASSERT_TRUE(inv.isValid());
  const ConstId and2_table = design_.consts().internUint(4, 0b1000);
  const ConstId wide = design_.consts().internUint(40, 0x12345);

  ModuleBuilder b(design_.names().intern("top"));
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId c = b.addPi(pn(design_), 8);
  const ObjId s = b.addPi(pn(design_), 1);
  const ObjId sel2 = b.addPi(pn(design_), 2);
  const ObjId lo = b.add(Op::kSlice, 4, {a}, 0);
  const ObjId hi = b.add(Op::kSlice, 4, {a}, 4);
  b.addPo(pn(design_), b.add(Op::kConcat, 8, {hi, lo}));
  b.addPo(pn(design_), b.add(Op::kReplicate, 12, {lo}, 3));
  b.addPo(pn(design_), b.add(Op::kSext, 16, {a}));
  b.addPo(pn(design_), b.add(Op::kZext, 16, {a}));
  b.addPo(pn(design_), b.add(Op::kMux, 8, {s, a, c}));
  b.addPo(pn(design_),
          b.add(Op::kPmux, 8, {sel2, b.add(Op::kConcat, 16, {a, c}), a}));
  b.addPo(pn(design_),
          b.add(Op::kBmux, 4, {sel2, b.add(Op::kConcat, 16, {a, c})}));
  b.addPo(pn(design_), b.add(Op::kDemux, 32, {sel2, a}));
  b.addPo(pn(design_), b.add(Op::kAnd, 8, {a, c, a}));
  b.addPo(pn(design_), b.add(Op::kAdd, 8, {a, b.addConst(8, 1)}));
  b.addPo(pn(design_), b.add(Op::kUmul, 16, {a, lo}));
  b.addPo(pn(design_), b.add(Op::kSmul, 16, {a, lo}));
  // Pow keeps native operand widths, each may differ from the result's.
  b.addPo(pn(design_), b.add(Op::kSpow, 6, {a, sel2}));
  b.addPo(pn(design_), b.add(Op::kUpow, 1, {lo, a}));
  b.addPo(pn(design_), b.add(Op::kUlt, 1, {a, c}));
  b.addPo(pn(design_), b.add(Op::kSlt, 1, {a, c}));
  b.addPo(pn(design_), b.add(Op::kLshr, 8, {a, sel2}));
  b.addPo(pn(design_), b.add(Op::kAshr, 8, {a, sel2}));
  b.addPo(pn(design_), b.add(Op::kReduceXor, 1, {a}));
  const ObjId s0 = b.add(Op::kSlice, 1, {a}, 0);
  b.addPo(pn(design_), b.add(Op::kLut, 1, {s0, s}, and2_table.rawIndex()));
  b.addPo(pn(design_),
          b.addConst(design_.consts().get(wide), design_.consts()));
  const ObjId inst = b.add(Op::kInst, 0, {lo}, inv.value());
  b.addPo(pn(design_), b.add(Op::kFan, 4, {inst}, 0));
  // A resolved tri-state bus: two conditional drivers and a strong driver.
  const ObjId tri_net = b.addTriNet(8, lir::TriNetKind::kTri0);
  b.addTriDrive(tri_net, b.add(Op::kReplicate, 8, {s}, 8), a);
  b.addTriDrive(
      tri_net, b.add(Op::kReplicate, 8, {b.add(Op::kNot, 1, {s})}, 8), c);
  b.addTriDrive(tri_net, b.addConst(8, 0xff), a);
  b.addPo(pn(design_), tri_net);
  absl::StatusOr<Module> top = std::move(b).finish();
  ASSERT_TRUE(top.ok()) << top.status();
  EXPECT_TRUE(top->isOrdered());
  EXPECT_TRUE(checkWellFormed(design_, *top).ok())
      << checkWellFormed(design_, *top);

  ASSERT_TRUE(design_.addModule(*std::move(top)).ok());
  EXPECT_TRUE(checkWellFormed(design_).ok()) << checkWellFormed(design_);
}

TEST_F(WellFormedTest, ReportsWidthErrors)
{
  struct Case
  {
    std::function<void(ModuleBuilder&, ObjId, ObjId)> build;  // a: 8, s: 1
    std::string message;
  };
  const ConstId table3 = design_.consts().internUint(3, 0);
  const std::vector<Case> cases = {
      {
          .build =
              [](ModuleBuilder& b, ObjId a, ObjId) {
                b.add(Op::kAdd, 8, {a, b.add(Op::kSlice, 4, {a}, 0)});
              },
          .message = "(add): fanin 1 has width 4, expected 8",
      },
      {
          .build = [](ModuleBuilder& b,
                      ObjId a,
                      ObjId) { b.add(Op::kMux, 8, {a, a, a}); },
          .message = "(mux): fanin 0 has width 8, expected 1",
      },
      {
          .build
          = [](ModuleBuilder& b, ObjId a, ObjId) { b.add(Op::kEq, 2, {a, a}); },
          .message = "(eq): has width 2, expected 1",
      },
      {
          .build = [](ModuleBuilder& b,
                      ObjId a,
                      ObjId) { b.add(Op::kSlice, 4, {a}, 6); },
          .message = "are outside a 8-bit fanin",
      },
      {
          .build = [](ModuleBuilder& b,
                      ObjId a,
                      ObjId s) { b.add(Op::kConcat, 8, {a, s}); },
          .message = "fanins add up to 9 bits, expected 8",
      },
      {
          .build
          = [](ModuleBuilder& b, ObjId a, ObjId) { b.add(Op::kAnd, 8, {a}); },
          .message = "has 1 fanins, expected at least 2",
      },
      {
          .build = [](ModuleBuilder& b,
                      ObjId a,
                      ObjId) { b.add(Op::kNot, 8, {a, a}); },
          .message = "has 2 fanins, expected 1",
      },
      {
          .build = [](ModuleBuilder& b,
                      ObjId a,
                      ObjId) { b.add(Op::kShl, 4, {a, a}); },
          .message = "(shl): fanin 0 has width 8, expected 4",
      },
      {
          .build =
              [&](ModuleBuilder& b, ObjId, ObjId s) {
                b.add(Op::kLut, 1, {s, s}, table3.rawIndex());
              },
          .message = "truth table has 3 bits, expected 4",
      },
      {
          .build
          = [](ModuleBuilder& b, ObjId a, ObjId) { b.add(Op::kBuf, 0, {a}); },
          .message = "(buf): width 0",
      },
      {
          .build
          = [](ModuleBuilder& b, ObjId a, ObjId) { b.add(Op::kUpow, 8, {a}); },
          .message = "(upow): has 1 fanins, expected 2",
      },
      {
          .build = [](ModuleBuilder& b,
                      ObjId a,
                      ObjId s) { b.add(Op::kSpow, 8, {a, s, s}); },
          .message = "(spow): has 3 fanins, expected 2",
      },
      {
          .build = [](ModuleBuilder& b,
                      ObjId a,
                      ObjId s) { b.add(Op::kUpow, 0, {a, s}); },
          .message = "(upow): width 0",
      },
      {
          .build
          = [](ModuleBuilder& b, ObjId a, ObjId) { b.add(Op::kZext, 8, {a}); },
          .message = "extension width 8 must be greater than fanin width 8",
      },
      {
          .build
          = [](ModuleBuilder& b, ObjId a, ObjId) { b.add(Op::kSext, 4, {a}); },
          .message = "extension width 4 must be greater than fanin width 8",
      },
  };
  for (const Case& c : cases) {
    ModuleBuilder b;
    const ObjId a = b.addPi(pn(design_), 8);
    const ObjId s = b.addPi(pn(design_), 1);
    c.build(b, a, s);
    EXPECT_THAT(error(std::move(b)), HasSubstr(c.message));
  }
}

TEST_F(WellFormedTest, NamesTheModuleAndTheObject)
{
  ModuleBuilder b(design_.names().intern("m"));
  const ObjId a = b.addPi(pn(design_), 8);
  const ObjId bad = b.add(Op::kNeg, 4, {a});
  b.setNetName(bad, design_.names().intern("minus_a"));
  EXPECT_THAT(error(std::move(b)),
              HasSubstr("module 'm': object 1 'minus_a' (neg): fanin 0 has "
                        "width 8, expected 4"));
}

TEST_F(WellFormedTest, AcceptsUnorderedAcyclicModules)
{
  ModuleBuilder b;
  const ObjId p = b.addPlaceholder(1);
  b.addPo(pn(design_), b.add(Op::kNot, 1, {p}));
  b.drivePlaceholder(p,
                     b.addPi(pn(design_), 1));  // the Pi comes after its load
  absl::StatusOr<Module> module = std::move(b).finish();
  ASSERT_TRUE(module.ok());
  EXPECT_FALSE(module->isOrdered());
  EXPECT_TRUE(checkWellFormed(design_, *module).ok());
}

TEST_F(WellFormedTest, AcceptsUndriven)
{
  ModuleBuilder b;
  b.setAllowUndriven(true);
  b.addPo(pn(design_), b.addPlaceholder(4));
  EXPECT_TRUE(check(std::move(b)).ok());
}

TEST_F(WellFormedTest, AcceptsRegistersInNormalForm)
{
  // Bit register with async reset; the cycle through Q is fine.
  const RegClass bit_class = regClass(
      {RegPinType::kData, RegPinType::kClock, RegPinType::kAsyncReset});
  EXPECT_TRUE(
      check(registerModule(1, bit_class, [this](ModuleBuilder& b, ObjId q) {
        const ObjId clk = b.addPi(pn(design_), 1);
        const ObjId rst = b.addPi(pn(design_), 1);
        return std::vector<ObjId>{b.add(Op::kNot, 1, {q}), clk, rst};
      })).ok());

  // Word register with a mixed async reset value (inline and pooled).
  const RegClass word_class = regClass({
      RegPinType::kData,
      RegPinType::kClock,
      RegPinType::kEnable,
      RegPinType::kAsyncReset,
      RegPinType::kAsyncResetValue,
  });
  for (const int width : {8, 40}) {
    const ConstId value = design_.consts().internUint(width, 0b1010);
    const absl::Status status
        = check(registerModule(width, word_class, [&](ModuleBuilder& b, ObjId) {
            const ObjId d = b.addPi(pn(design_), width);
            const ObjId clk = b.addPi(pn(design_), 1);
            const ObjId en = b.addPi(pn(design_), 1);
            const ObjId rst = b.addPi(pn(design_), 1);
            const ObjId v
                = b.addConst(design_.consts().get(value), design_.consts());
            return std::vector<ObjId>{d, clk, en, rst, v};
          }));
    EXPECT_TRUE(status.ok()) << width << ": " << status;
  }
}

TEST_F(WellFormedTest, ReportsRegisterErrors)
{
  const RegClass no_clock = regClass({RegPinType::kData});
  EXPECT_THAT(
      error(registerModule(1,
                           no_clock,
                           [this](ModuleBuilder& b, ObjId) {
                             return std::vector<ObjId>{b.addPi(pn(design_), 1)};
                           })),
      HasSubstr("lacks a data or clock pin"));

  const RegClass with_enable
      = regClass({RegPinType::kData, RegPinType::kClock, RegPinType::kEnable});
  EXPECT_THAT(error(registerModule(4,
                                   with_enable,
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 4),
                                         b.addPi(pn(design_), 1)};
                                   })),
              HasSubstr("has 2 fanins, expected 3"));
  EXPECT_THAT(error(registerModule(4,
                                   with_enable,
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 4),
                                         b.addPi(pn(design_), 1),
                                         b.addPi(pn(design_), 2)};
                                   })),
              HasSubstr("has width 2, expected 1"));

  const RegClass mapped = RegClass::mapped(LibCellId(0));
  EXPECT_THAT(error(registerModule(4,
                                   mapped,
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 4),
                                         b.addPi(pn(design_), 1)};
                                   })),
              HasSubstr("has width 4, expected 1"));
  EXPECT_THAT(error(registerModule(1,
                                   mapped,
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 1),
                                         b.addPi(pn(design_), 1)};
                                   })),
              HasSubstr("LibCellId 0 is not in the table"));

  EXPECT_THAT(error(registerModule(1,
                                   RegClassId(999),
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 1),
                                         b.addPi(pn(design_), 1)};
                                   })),
              HasSubstr("RegClassId 999 is not in the pool"));
}

TEST_F(WellFormedTest, ChecksLatchesInitialStatesAndRegisterFans)
{
  auto dataClock = [this](int width) {
    return [this, width](ModuleBuilder& b, ObjId) {
      return std::vector<ObjId>{
          b.addPi(pn(design_), width),
          b.addPi(pn(design_), 1),
      };
    };
  };

  // Latches: data, gate and async reset/set only.
  EXPECT_TRUE(check(registerModule(1,
                                   regClass({RegPinType::kData,
                                             RegPinType::kClock,
                                             RegPinType::kAsyncReset},
                                            RegFlags{.latch = true}),
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 1),
                                         b.addPi(pn(design_), 1),
                                         b.addPi(pn(design_), 1)};
                                   }))
                  .ok());
  EXPECT_THAT(
      error(registerModule(
          1,
          regClass({RegPinType::kData, RegPinType::kClock, RegPinType::kEnable},
                   RegFlags{.latch = true}),
          [this](ModuleBuilder& b, ObjId) {
            return std::vector<ObjId>{b.addPi(pn(design_), 1),
                                      b.addPi(pn(design_), 1),
                                      b.addPi(pn(design_), 1)};
          })),
      HasSubstr("a latch has only data, gate and async reset/set pins"));

  // Initial states.
  const auto flop = {RegPinType::kData, RegPinType::kClock};
  EXPECT_TRUE(
      check(registerModule(4,
                           regClass(flop, {}, RegInit::inlineValue(0b101, 0xF)),
                           dataClock(4)))
          .ok());
  EXPECT_THAT(
      error(registerModule(
          4, regClass(flop, {}, RegInit::inlineValue(0, 0x1F)), dataClock(4))),
      HasSubstr("initial state has bits outside the register"));
  EXPECT_THAT(
      error(registerModule(
          40, regClass(flop, {}, RegInit::inlineValue(0, 1)), dataClock(40))),
      HasSubstr("needs a pooled initial state"));
  EXPECT_THAT(
      error(registerModule(
          4,
          regClass(
              flop, {}, RegInit::pooled(design_.consts().internUint(4, 5))),
          dataClock(4))),
      HasSubstr("needs an inline initial state"));
  const ConstId wide = design_.consts().internUint(40, 3);
  EXPECT_TRUE(
      check(registerModule(
                40, regClass(flop, {}, RegInit::pooled(wide)), dataClock(40)))
          .ok());
  const ConstId narrow = design_.consts().internUint(48, 3);
  EXPECT_THAT(
      error(registerModule(
          40, regClass(flop, {}, RegInit::pooled(narrow)), dataClock(40))),
      HasSubstr("initial state has 48 bits, expected 40"));

  // Register Fans: Fan.data is a RegOutput other than Q, at most one each.
  auto withFans = [&](std::initializer_list<uint32_t> outputs) {
    ModuleBuilder b(design_.names().intern("fans"));
    const ObjId q = b.addRegisterOut(4, b.regClasses().intern(regClass(flop)));
    b.addRegisterIn(q, {b.addPi(pn(design_), 4), b.addPi(pn(design_), 1)});
    for (const uint32_t output : outputs) {
      b.addPo(pn(design_), b.add(Op::kFan, 4, {q}, output));
    }
    return b;
  };
  EXPECT_TRUE(check(withFans({1, 2})).ok());
  EXPECT_THAT(error(withFans({0})), HasSubstr("is not QN or scan-out"));
  EXPECT_THAT(error(withFans({3})), HasSubstr("is not QN or scan-out"));
  EXPECT_THAT(error(withFans({1, 1})),
              HasSubstr("already has a Fan for output qn"));
}

TEST_F(WellFormedTest, ReportsResetNormalFormViolations)
{
  const RegClass with_value = regClass({
      RegPinType::kData,
      RegPinType::kClock,
      RegPinType::kSyncReset,
      RegPinType::kSyncResetValue,
  });
  auto build = [&](int width, auto make_value) {
    return registerModule(width, with_value, [&](ModuleBuilder& b, ObjId) {
      const ObjId d = b.addPi(pn(design_), width);
      const ObjId clk = b.addPi(pn(design_), 1);
      const ObjId rst = b.addPi(pn(design_), 1);
      return std::vector<ObjId>{d, clk, rst, make_value(b, width)};
    });
  };
  auto constant = [](uint32_t value) {
    return [value](ModuleBuilder& b, int width) {
      return b.addConst(width, value);
    };
  };
  EXPECT_THAT(error(build(1, constant(1))), HasSubstr("a bit register"));
  EXPECT_THAT(error(build(4, constant(0))),
              HasSubstr("is all 0; use the reset alone"));
  EXPECT_THAT(error(build(4, constant(0xF))), HasSubstr("is all 1; use a set"));
  EXPECT_THAT(error(build(4,
                          [this](ModuleBuilder& b, int width) {
                            return b.addPi(pn(design_), width);
                          })),
              HasSubstr("is not a constant"));
  EXPECT_TRUE(check(build(4, constant(0b0110))).ok());

  // In an unordered module the reset value comes after the register, so the
  // register's check reaches it first: an unknown ConstId is an error there,
  // not an assert in the pool.
  {
    ConstPool other;
    other.setMode(TableMode::kExclusiveWrite);
    const ConstId unknown = other.internUint(40, 0b0110);
    ASSERT_EQ(unknown.rawIndex(), 0u);
    ASSERT_EQ(design_.consts().size(), 0u);
    ObjId placeholder;
    ModuleBuilder b = build(40, [&](ModuleBuilder& mb, int width) {
      placeholder = mb.addPlaceholder(width);
      return placeholder;
    });
    b.drivePlaceholder(placeholder, b.addConst(other.get(unknown), other));
    EXPECT_THAT(error(std::move(b)), HasSubstr("ConstId 0 is not in the pool"));
  }

  const RegClass value_only = regClass(
      {RegPinType::kData, RegPinType::kClock, RegPinType::kSyncResetValue});
  EXPECT_THAT(error(registerModule(4,
                                   value_only,
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 4),
                                         b.addPi(pn(design_), 1),
                                         b.addConst(4, 0b0110)};
                                   })),
              HasSubstr("without its reset"));
}

TEST_F(WellFormedTest, ChecksInstances)
{
  ModuleBuilder child(design_.names().intern("inv"));
  child.addPo(pn(design_),
              child.add(Op::kNot, 4, {child.addPi(pn(design_), 4)}));
  const ModId inv = addModuleOrFail(design_, std::move(child));
  ASSERT_TRUE(inv.isValid());

  {
    ModuleBuilder b;
    b.add(Op::kInst, 0, {b.addPi(pn(design_), 3)}, inv.value());
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("(inst): fanin 0 has width 3, expected 4"));
  }
  {
    ModuleBuilder b;
    const ObjId inst
        = b.add(Op::kInst, 0, {b.addPi(pn(design_), 4)}, inv.value());
    b.addPo(pn(design_), b.add(Op::kFan, 4, {inst}, 1));
    EXPECT_THAT(error(std::move(b)), HasSubstr("output 1 does not exist"));
  }
  {
    ModuleBuilder b;
    const ObjId inst
        = b.add(Op::kInst, 0, {b.addPi(pn(design_), 4)}, inv.value());
    b.addPo(pn(design_), b.add(Op::kNot, 4, {inst}));
    EXPECT_THAT(error(std::move(b)), HasSubstr("read it through a Fan"));
  }
  {
    ModuleBuilder b;
    b.add(Op::kInst, 0, {}, 77);
    EXPECT_THAT(error(std::move(b)), HasSubstr("ModId 77 does not exist"));
  }
}

TEST(WellFormedDesignTest, SelfAndMutualInstantiation)
{
  {
    Design design(kCheckWellFormed);
    Design::ExclusiveWriteScope write(design);
    ModuleBuilder self(design.names().intern("self"));
    self.add(Op::kInst, 0, {}, 0);  // it will be ModId 0
    ASSERT_TRUE(design.addModule(*std::move(self).finish()).ok());
    const absl::Status status = checkWellFormed(design);
    expectInvalid(status,
                  "module 'self': object 0 (inst): instantiates its "
                  "own module");
  }
  {
    Design design(kCheckWellFormed);
    Design::ExclusiveWriteScope write(design);
    ModuleBuilder a(design.names().intern("a"));
    a.add(Op::kInst, 0, {}, 1);
    ModuleBuilder b(design.names().intern("b"));
    b.add(Op::kInst, 0, {}, 0);
    ASSERT_TRUE(design.addModule(*std::move(a).finish()).ok());
    ASSERT_TRUE(design.addModule(*std::move(b).finish()).ok());
    expectInvalid(checkWellFormed(design), "instance hierarchy has a cycle");
  }
}

TEST(WellFormedDesignTest, WorksInReadOnlyMode)
{
  Design design(kCheckWellFormed);
  {
    Design::ExclusiveWriteScope write(design);
    ModuleBuilder b(design.names().intern("m"));
    b.addPo(pn(design), b.add(Op::kNot, 1, {b.addPi(pn(design), 1)}));
    ASSERT_TRUE(design.addModule(*std::move(b).finish()).ok());
  }
  ASSERT_TRUE(design.isReadOnly());
  EXPECT_TRUE(checkWellFormed(design).ok());
}

TEST_F(WellFormedTest, ReportsUnknownPortNameId)
{
  ModuleBuilder b(design_.names().intern("m"));
  const ObjId a = b.addPi(NameId(999999), 1);
  b.addPo(pn(design_), a);
  const absl::StatusOr<Module> m = std::move(b).finish();
  ASSERT_TRUE(m.ok()) << m.status();
  expectInvalid(checkWellFormed(design_, *m), "has an unknown name id 999999");
}

// The Liberty cells of the cell and mapped register tests.
TEST_F(WellFormedCellTest, ChecksCombinationalCells)
{
  // Valid combinational cell: output 0 is the kCell itself, output 1 is a Fan.
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(pn(design_), 1);
    const ObjId bi = b.addPi(pn(design_), 1);
    const ObjId cell = b.add(Op::kCell, 1, {a, bi}, ha_id_.rawIndex());
    b.addPo(pn(design_), cell);
    b.addPo(pn(design_), b.add(Op::kFan, 1, {cell}, 1));
    EXPECT_TRUE(check(std::move(b)).ok());
  }

  // Combinational cell errors.
  {
    ModuleBuilder b;
    b.add(Op::kCell, 1, {}, 999);
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("LibCellId 999 is not in the table"));
  }
  // A combinational cell without outputs.
  {
    const LibCellId sink_id
        = design_.cells().intern(lib_.combinational("SINK", {"A"}, {}));
    ModuleBuilder b;
    b.add(Op::kCell, 1, {b.addPi(pn(design_), 1)}, sink_id.rawIndex());
    EXPECT_THAT(error(std::move(b)), HasSubstr("cell 'SINK' has no outputs"));
  }
  {
    ModuleBuilder b;
    b.add(Op::kCell,
          1,
          {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)},
          dff_id_.rawIndex());
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("is sequential; use a mapped RegOut/RegIn pair"));
  }
  // A clock gate is a combinational kCell.
  {
    ModuleBuilder b;
    const ObjId gclk = b.add(Op::kCell,
                             1,
                             {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)},
                             icg_id_.rawIndex());
    b.addPo(pn(design_), gclk);
    EXPECT_TRUE(check(std::move(b)).ok());
  }
  // A stateful cell with an input-dependent output is neither a kCell nor a
  // register.
  {
    ModuleBuilder b;
    b.add(Op::kCell,
          1,
          {
              b.addPi(pn(design_), 1),
              b.addPi(pn(design_), 1),
              b.addPi(pn(design_), 1),
          },
          tdff_id_.rawIndex());
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("instantiate it as a black box"));
  }
  {
    ModuleBuilder b;
    b.add(Op::kCell,
          2,
          {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)},
          ha_id_.rawIndex());
    EXPECT_THAT(error(std::move(b)), HasSubstr("has width 2, expected 1"));
  }
  {
    ModuleBuilder b;
    b.add(Op::kCell, 1, {b.addPi(pn(design_), 1)}, ha_id_.rawIndex());
    EXPECT_THAT(error(std::move(b)), HasSubstr("has 1 fanins, expected 2"));
  }
  {
    ModuleBuilder b;
    b.add(Op::kCell,
          1,
          {b.addPi(pn(design_), 2), b.addPi(pn(design_), 1)},
          ha_id_.rawIndex());
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("fanin 0 has width 2, expected 1"));
  }
  {
    ModuleBuilder b;
    const ObjId cell = b.add(Op::kCell,
                             1,
                             {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)},
                             ha_id_.rawIndex());
    b.addPo(pn(design_), b.add(Op::kFan, 1, {cell}, 0));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("cell output 0 is out of range for 'HA'"));
  }
  {
    ModuleBuilder b;
    const ObjId cell = b.add(Op::kCell,
                             1,
                             {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)},
                             ha_id_.rawIndex());
    b.addPo(pn(design_), b.add(Op::kFan, 1, {cell}, 2));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("cell output 2 is out of range for 'HA'"));
  }
  // Tristate-output cell classifies as kBlackBox (even with 0 plain outputs);
  // unknown-direction cell is rejected by checkSupported().
  {
    sta::LibertyCell* tri = lib_.cell("TRIBUF");
    sta::LibertyPort* ta = lib_.port(tri, "A", sta::PortDirection::input());
    sta::LibertyPort* tz = lib_.port(tri, "Z", sta::PortDirection::tristate());
    TestLiberty::setFunction(tz, TestLiberty::andOf({ta}));
    const LibCellId tri_id = design_.cells().intern(tri);
    ModuleBuilder b;
    b.add(Op::kCell, 1, {b.addPi(pn(design_), 1)}, tri_id.rawIndex());
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("not a combinational or clock-gate cell"));
  }
  {
    sta::LibertyCell* undir = lib_.combinational("UNDIR_BUF", {"A"}, {"Y"});
    lib_.port(undir, "ANA", sta::PortDirection::unknown());
    const LibCellId undir_id = design_.cells().intern(undir);
    ModuleBuilder b;
    b.add(Op::kCell, 1, {b.addPi(pn(design_), 1)}, undir_id.rawIndex());
    EXPECT_THAT(error(std::move(b)), HasSubstr("pins without a direction"));
  }
  {
    // Unknown-direction-only cell (0 outputs, kBlackBox): checkSupported()
    // reports the unsupported pin rather than "has no outputs" or black box.
    sta::LibertyCell* undir_only = lib_.cell("UNDIR_ONLY");
    lib_.port(undir_only, "ANA", sta::PortDirection::unknown());
    const LibCellId undir_only_id = design_.cells().intern(undir_only);
    ModuleBuilder b;
    b.add(Op::kCell, 1, {}, undir_only_id.rawIndex());
    EXPECT_THAT(error(std::move(b)), HasSubstr("pins without a direction"));
    EXPECT_THAT(error(registerModule(1,
                                     RegClass::mapped(undir_only_id),
                                     [](ModuleBuilder&, ObjId) {
                                       return std::vector<ObjId>{};
                                     })),
                HasSubstr("pins without a direction"));
  }
}

TEST_F(WellFormedCellTest, ChecksMappedRegisters)
{
  // A mapped register bound to a combinational cell.
  {
    ModuleBuilder b;
    const RegClassId rc = b.regClasses().intern(RegClass::mapped(ha_id_));
    const ObjId q = b.addRegisterOut(1, rc);
    b.addRegisterIn(q, {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)});
    b.addPo(pn(design_), q);
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("mapped register cell 'HA' is a combinational cell, "
                          "not a register"));
  }

  // Valid mapped register with QN Fan output.
  {
    ModuleBuilder b;
    const RegClassId rc = b.regClasses().intern(RegClass::mapped(dff_id_));
    const ObjId q = b.addRegisterOut(1, rc);
    b.addRegisterIn(q, {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)});
    b.addPo(pn(design_), q);
    b.addPo(pn(design_), b.add(Op::kFan, 1, {q}, 1));
    EXPECT_TRUE(check(std::move(b)).ok());
  }

  // Mapped register errors.
  EXPECT_THAT(
      error(registerModule(1,
                           RegClass::mapped(ha_id_),
                           [this](ModuleBuilder& b, ObjId) {
                             return std::vector<ObjId>{b.addPi(pn(design_), 1),
                                                       b.addPi(pn(design_), 1)};
                           })),
      HasSubstr("mapped register cell 'HA' is a combinational cell, not a "
                "register"));
  EXPECT_THAT(error(registerModule(1,
                                   RegClass::mapped(tdff_id_),
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 1),
                                         b.addPi(pn(design_), 1),
                                         b.addPi(pn(design_), 1)};
                                   })),
              HasSubstr("'TDFF' is a black_box cell, not a register"));
  {
    sta::LibertyCell* undir_dff = lib_.dff("UNDIR_DFF");
    lib_.port(undir_dff, "ANA", sta::PortDirection::unknown());
    const LibCellId undir_id = design_.cells().intern(undir_dff);
    EXPECT_THAT(error(registerModule(1,
                                     RegClass::mapped(undir_id),
                                     [this](ModuleBuilder& b, ObjId) {
                                       return std::vector<ObjId>{
                                           b.addPi(pn(design_), 1),
                                           b.addPi(pn(design_), 1)};
                                     })),
                HasSubstr("pins without a direction"));
  }
  EXPECT_THAT(error(registerModule(1,
                                   RegClass::mapped(icg_id_),
                                   [this](ModuleBuilder& b, ObjId) {
                                     return std::vector<ObjId>{
                                         b.addPi(pn(design_), 1),
                                         b.addPi(pn(design_), 1)};
                                   })),
              HasSubstr("'ICG' is a clock_gate cell, not a register"));
  {
    ModuleBuilder b;
    const RegClassId rc = b.regClasses().intern(RegClass::mapped(dff_id_));
    const ObjId q = b.addRegisterOut(1, rc);
    b.addRegisterIn(q, {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)});
    b.addPo(pn(design_), b.add(Op::kFan, 1, {q}, 0));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("output 0 is the register itself"));
  }
}

// Every output pin of a Liberty cell has exactly one kFan, read or not.
TEST_F(WellFormedCellTest, RequiresOneFanPerCellOutput)
{
  {
    ModuleBuilder b;
    const ObjId cell = b.add(Op::kCell,
                             1,
                             {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)},
                             ha_id_.rawIndex());
    b.addPo(pn(design_), cell);  // CO has no kFan
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("cell 'HA' has no Fan for output 1"));
  }
  {
    ModuleBuilder b;
    const ObjId cell = b.add(Op::kCell,
                             1,
                             {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)},
                             ha_id_.rawIndex());
    b.add(Op::kFan, 1, {cell}, 1);  // unread: fine
    b.addPo(pn(design_), cell);
    EXPECT_TRUE(check(std::move(b)).ok());
  }
  {
    ModuleBuilder b;
    const ObjId cell = b.add(Op::kCell,
                             1,
                             {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)},
                             ha_id_.rawIndex());
    b.addPo(pn(design_), b.add(Op::kFan, 1, {cell}, 1));
    b.addPo(pn(design_), b.add(Op::kFan, 1, {cell}, 1));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("already has a Fan for output 1"));
  }
  {
    ModuleBuilder b;
    const RegClassId rc = b.regClasses().intern(RegClass::mapped(dff_id_));
    const ObjId q = b.addRegisterOut(1, rc);
    b.addRegisterIn(q, {b.addPi(pn(design_), 1), b.addPi(pn(design_), 1)});
    b.addPo(pn(design_), q);  // QN has no kFan
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("cell 'DFF' has no Fan for output 1"));
  }
}

// A file name id that the design never interned.
constexpr uint32_t kUnknownFile = 12345;

TEST_F(WellFormedTest, ReportsUnknownSourceFiles)
{
  {
    ModuleBuilder b(design_.names().intern("m"));
    b.setModuleSourceLoc(SourceLoc(NameId(kUnknownFile), 3));
    b.addPo(pn(design_), b.addPi(pn(design_), 1));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("module source location has an unknown file name "
                          "id 12345"));
  }
  {
    ModuleBuilder b(design_.names().intern("m"));
    const ObjId y = b.add(Op::kNot, 1, {b.addPi(pn(design_), 1)});
    b.setObjSourceLoc(y, SourceLoc(NameId(kUnknownFile), 3));
    b.addPo(pn(design_), y);
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("source location has an unknown file name id 12345"));
  }
}

TEST_F(WellFormedTest, ReportsAttributeAndFlagMisuse)
{
  {
    ModuleBuilder b;
    const ObjId y = b.add(Op::kNot, 1, {b.addPi(pn(design_), 1)});
    b.addObjAttributes(y,
                       ObjAttributes().setBoundaryOpt(BoundaryOpt::kConstOnly));
    b.addPo(pn(design_), y);
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("boundary restriction on an object that is not an "
                          "Inst"));
  }
  {
    ModuleBuilder b;
    const ObjId y = b.add(Op::kNot, 1, {b.addPi(pn(design_), 1)});
    b.addObjAttributes(y, ObjAttributes().setKeepHierarchy());
    b.addPo(pn(design_), y);
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("keep_hierarchy attribute on an object that is not "
                          "an Inst"));
  }
  {
    ModuleBuilder child(design_.names().intern("child"));
    child.addPo(pn(design_), child.addPi(pn(design_), 1));
    const ModId child_id = addModuleOrFail(design_, std::move(child));
    ASSERT_TRUE(child_id.isValid());
    ModuleBuilder b;
    b.add(Op::kInst, 1, {b.addPi(pn(design_), 1)}, child_id.value());
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("an instance must have width 0"));
  }
}

TEST_F(WellFormedTest, ReportsOperatorShapeErrors)
{
  {
    ModuleBuilder b;
    b.addPo(pn(design_),
            b.add(Op::kReplicate, 4, {b.addPi(pn(design_), 4)}, 0));
    EXPECT_THAT(error(std::move(b)), HasSubstr("replication count 0"));
  }
  {
    ModuleBuilder b;
    const ObjId a = b.addPi(pn(design_), 4);
    b.addPo(pn(design_), b.add(Op::kConcat, 9, {a, a}));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("fanins add up to 8 bits, expected 9"));
  }
  for (const Op op : {Op::kBmux, Op::kDemux}) {
    SCOPED_TRACE(opName(op));
    ModuleBuilder b;
    const ObjId sel = b.addPi(pn(design_), 32);
    b.addPo(pn(design_), b.add(op, 1, {sel, b.addPi(pn(design_), 1)}));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("select of 32 bits is too wide"));
  }
  {
    // A Po is a sink: reading it is an error.
    ModuleBuilder b;
    const ObjId po = b.addPo(pn(design_), b.addPi(pn(design_), 1));
    b.addPo(pn(design_), b.add(Op::kNot, 1, {po}));
    EXPECT_THAT(error(std::move(b)), HasSubstr("does not carry a value"));
  }
}

TEST_F(WellFormedTest, ReportsUnknownPoolReferences)
{
  // A pooled constant whose ConstId belongs to another pool.
  const ConstId forty = design_.consts().internUint(40, 1);
  ASSERT_EQ(forty.rawIndex(), 0u);
  ConstPool other;
  other.setMode(TableMode::kExclusiveWrite);
  const ConstId wide48 = other.internUint(48, 1);  // index 0, 48 bits
  ConstId far;
  for (int i = 0; i < 4; ++i) {
    far = other.internUint(48, uint64_t{100} + static_cast<uint64_t>(i));
  }
  {
    ModuleBuilder b;
    b.addPo(pn(design_), b.addConst(other.get(wide48), other));
    EXPECT_THAT(error(std::move(b)), HasSubstr("pooled value has width 40"));
  }
  {
    ModuleBuilder b;
    b.addPo(pn(design_), b.addConst(other.get(far), other));
    EXPECT_THAT(error(std::move(b)), HasSubstr("ConstId 4 is not in the pool"));
  }

  // Truth tables.
  {
    ModuleBuilder b;
    b.addPo(pn(design_), b.add(Op::kLut, 1, {}, forty.rawIndex()));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("has 0 inputs, expected 1 to 16"));
  }
  {
    ModuleBuilder b;
    b.addPo(pn(design_), b.add(Op::kLut, 1, {b.addPi(pn(design_), 1)}, 999));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("truth table ConstId 999 is not in the pool"));
  }
  {
    const ConstId eight = design_.consts().internUint(8, 0x80);
    ModuleBuilder b;
    const ObjId s = b.addPi(pn(design_), 1);
    b.addPo(pn(design_), b.add(Op::kLut, 1, {s, s}, eight.rawIndex()));
    EXPECT_THAT(error(std::move(b)),
                HasSubstr("truth table has 8 bits, expected 4"));
  }

  // Register initial state.
  {
    const RegClass rc = regClass({RegPinType::kData, RegPinType::kClock},
                                 RegFlags(),
                                 RegInit::pooled(ConstId(999)));
    EXPECT_THAT(error(registerModule(40,
                                     rc,
                                     [&](ModuleBuilder& b, ObjId) {
                                       return std::vector<ObjId>{
                                           b.addPi(pn(design_), 40),
                                           b.addPi(pn(design_), 1)};
                                     })),
                HasSubstr("initial state ConstId 999 is not in the pool"));
  }
}

// With 64-bit object ids, an inline kConst's bits and x_mask fields are 64
// bits wide; bits above 32 are above every inline width.
TEST_F(WellFormedTest, ReportsInlineConstBitsAbove32)
{
  if (kObjIdBits != 64) {
    GTEST_SKIP() << "the record fields are 32 bits wide in this build";
  }
  for (const bool corrupt_x_mask : {false, true}) {
    SCOPED_TRACE(corrupt_x_mask ? "x_mask" : "bits");
    ModuleBuilder b;
    const ObjId c = b.addConst(8, 0x5);
    b.addPo(pn(design_), c);
    absl::StatusOr<Module> module = std::move(b).finish();
    ASSERT_TRUE(module.ok()) << module.status();
    ASSERT_TRUE(module->isInlineConst(c));
    // No API writes these bits; the module itself is not const.
    ObjRecord& r = const_cast<ObjRecord&>(module->record(c));
    ObjIndex& field = corrupt_x_mask ? r.fanin_begin : r.data;
    field = static_cast<ObjIndex>(field | (uint64_t{1} << 40u));
    expectInvalid(checkWellFormed(design_, *module),
                  "inline value has bits above its width");
  }
}

TEST_F(WellFormedTest, ReportsRegisterClassErrors)
{
  auto pins = [&](const std::vector<int>& widths) {
    return [this, widths](ModuleBuilder& b, ObjId) {
      std::vector<ObjId> out;
      out.reserve(widths.size());
      for (const int w : widths) {
        out.push_back(b.addPi(pn(design_), w));
      }
      return out;
    };
  };
  {
    const RegClass rc = RegClass::generic(
        RegFlags(),
        static_cast<RegPinMask>(uint32_t{regPinBit(RegPinType::kData)}
                                | regPinBit(RegPinType::kClock)
                                | regPinBit(RegPinType::kNumTypes)));
    EXPECT_THAT(error(registerModule(4, rc, pins({4, 1, 1}))),
                HasSubstr("RegClass has unknown pins"));
  }
  {
    RegFlags flags;
    flags.reserved = 1;
    EXPECT_THAT(error(registerModule(
                    4,
                    regClass({RegPinType::kData, RegPinType::kClock}, flags),
                    pins({4, 1}))),
                HasSubstr("RegClass has reserved flags set"));
  }
  EXPECT_THAT(error(registerModule(4,
                                   regClass({RegPinType::kData,
                                             RegPinType::kClock,
                                             RegPinType::kAsyncLoad}),
                                   pins({4, 1, 1}))),
              HasSubstr("async load and async data must come together"));
  EXPECT_THAT(error(registerModule(4,
                                   regClass({RegPinType::kData,
                                             RegPinType::kClock,
                                             RegPinType::kScanEnable}),
                                   pins({4, 1, 1}))),
              HasSubstr("scan enable and scan in must come together"));
}

// checkOperatorInterface() against a spec whose operands do not match.
TEST_F(WellFormedTest, ReportsOperatorInterfaceErrors)
{
  ModuleBuilder b(design_.names().intern("impl"));
  const ObjId a = b.addPi(pn(design_), 8);
  b.addPi(pn(design_), 4);
  b.addPo(pn(design_), a);
  absl::StatusOr<Module> m = std::move(b).finish();
  ASSERT_TRUE(m.ok()) << m.status();

  OpSpec spec;
  spec.op = Op::kAdd;
  spec.result_width = 8;
  spec.operands = {OpOperand{.width = 8}, OpOperand{.width = 8}};
  expectInvalid(checkOperatorInterface(design_, *m, spec),
                "operator implementation: input 1 has width 4, its "
                "operand 1 has width 8");

  spec.operands = {
      OpOperand{.width = 8},
      OpOperand{.width = 4},
      OpOperand{.width = 8, .constant = ConstId(999)},
  };
  expectInvalid(checkOperatorInterface(design_, *m, spec),
                "operator spec: constant operand 2 is not in the "
                "pool");
}

TEST_F(WellFormedTest, RejectsUnknownModuleNameAndDuplicateConstrainedTriPorts)
{
  const auto finish_or_fail = [](ModuleBuilder&& b) {
    absl::StatusOr<Module> m = std::move(b).finish();
    EXPECT_TRUE(m.ok()) << m.status();
    return m.ok() ? *std::move(m) : Module();
  };
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes frozen = ObjAttributes().setFrozen();

  // 1. Unknown module name must not read OOB in moduleLabel() and must fail.
  {
    ModuleBuilder b(NameId(999999));
    b.addPo(pn(design_), b.addPi(pn(design_), 1));
    const absl::Status status
        = checkWellFormed(design_, finish_or_fail(std::move(b)));
    expectInvalid(status, "module <unknown name id 999999>");
    expectInvalid(status, "unknown name id 999999");
  }

  // 2. Constrained TriPorts resolve canonical name and BitRange from TriPort,
  //    while unconstrained TriPorts are ignored and distinct setNetName()
  //    aliases are also checked.
  struct NetSpec
  {
    int width = 1;
    std::string_view name;
    std::optional<BitRange> range = std::nullopt;
    ObjAttributes attrs;
  };
  const auto check_tri = [&](const char* label,
                             const NetSpec& tri,
                             std::string_view explicit_name,
                             const NetSpec& buf,
                             bool expect_ok) {
    SCOPED_TRACE(label);
    ModuleBuilder b(design_.names().intern(label));
    const ObjId tn = b.addTriNet(tri.width);
    if (!explicit_name.empty()) {
      b.setNetName(tn, design_.names().intern(explicit_name));
    }
    if (tri.attrs.any()) {
      b.addObjAttributes(tn, tri.attrs);
    }
    b.addTriPort(
        design_.names().intern(tri.name), tn, TriPortDir::kInout, tri.range);
    const ObjId anchor
        = b.add(Op::kBuf, buf.width, {b.addPi(pn(design_), buf.width)});
    b.setNetName(anchor, design_.names().intern(buf.name), buf.range);
    b.addObjAttributes(anchor, buf.attrs);
    b.addPo(pn(design_), anchor);
    if (expect_ok) {
      EXPECT_TRUE(check(std::move(b)).ok());
    } else {
      EXPECT_THAT(error(std::move(b)), HasSubstr("constrained net name"));
    }
  };
  check_tri("tri_scalar_dup",
            {.width = 1, .name = "io", .attrs = keep},
            "",
            {.width = 1, .name = "io", .attrs = keep},
            false);
  check_tri("tri_unconstrained_ok",
            {.width = 1, .name = "io", .attrs = {}},
            "",
            {.width = 1, .name = "io", .attrs = keep},
            true);
  for (const std::string_view explicit_name : {"", "bus"}) {
    check_tri("tri_vec_disjoint",
              {
                  .width = 4,
                  .name = "bus",
                  .range = BitRange::descending(4, 4),
                  .attrs = frozen,
              },
              explicit_name,
              {
                  .width = 4,
                  .name = "bus",
                  .range = BitRange::descending(0, 4),
                  .attrs = frozen,
              },
              true);
    check_tri("tri_vec_overlap",
              {
                  .width = 4,
                  .name = "bus",
                  .range = BitRange::descending(4, 4),
                  .attrs = frozen,
              },
              explicit_name,
              {.width = 1, .name = "bus[5]", .attrs = frozen},
              false);
  }
  check_tri("tri_distinct_explicit_dup",
            {.width = 1, .name = "io_port", .attrs = keep},
            "alias_net",
            {.width = 1, .name = "alias_net", .attrs = keep},
            false);
  // A 1-bit TriPort `bus` [0:0] with explicit netName `bus[0]` refers to the
  // same object and must not self-collide, while still colliding with others.
  check_tri("tri_1bit_same_canonical_ok",
            {
                .width = 1,
                .name = "bus",
                .range = BitRange::descending(0, 1),
                .attrs = keep,
            },
            "bus[0]",
            {.width = 1, .name = "other", .attrs = keep},
            true);
  check_tri("tri_1bit_same_canonical_dup",
            {
                .width = 1,
                .name = "bus",
                .range = BitRange::descending(0, 1),
                .attrs = keep,
            },
            "bus[0]",
            {.width = 1, .name = "bus[0]", .attrs = keep},
            false);

  // A constrained TriPort whose net also carries a distinct explicit BitRange
  // still checks that explicit BitRange for collisions.
  {
    ModuleBuilder b(design_.names().intern("tri_distinct_bit_range_dup"));
    const ObjId tn = b.addTriNet(4);
    b.setNetName(tn, design_.names().intern("bus"), BitRange::descending(0, 4));
    b.addObjAttributes(tn, frozen);
    b.addTriPort(design_.names().intern("bus"),
                 tn,
                 TriPortDir::kInout,
                 BitRange::descending(4, 4));
    const ObjId buf = b.add(Op::kBuf, 1, {b.addPi(pn(design_), 1)});
    b.setNetName(buf, design_.names().intern("bus[2]"));
    b.addObjAttributes(buf, frozen);
    b.addPo(pn(design_), buf);
    EXPECT_THAT(error(std::move(b)), HasSubstr("constrained net name"));
  }

  // Named kLoopOut relaying a frozen/frozen_locked driver does not collide
  // with its driver in checkUniqueCanonicalNetNames().
  {
    const ObjAttributes locked = ObjAttributes().setFrozenLocked();
    const ObjAttributes pins_frozen = ObjAttributes().setPinsFrozen();
    ModuleBuilder b(design_.names().intern("loop_out_same_name_ok"));
    const ObjId fr = b.addPi(design_.names().intern("fr"), 1);
    b.addObjAttributes(fr, locked);
    const ObjId lo = b.addLoopOut(1);
    b.setNetName(lo, design_.names().intern("fr"));
    b.addObjAttributes(lo, locked);
    const ObjId li = b.addLoopIn(lo, fr);
    b.addObjAttributes(li, pins_frozen);
    const ObjId po = b.addPo(pn(design_), lo);
    b.addObjAttributes(po, pins_frozen);
    EXPECT_TRUE(check(std::move(b)).ok());
  }

  // Deterministic tie-breaking by base name when the same owner pair collides
  // across two bases ("a_bus" beats "z_bus" regardless of hash order), plus
  // 10-digit int32_t BitRange collision detection.
  {
    ModuleBuilder b(design_.names().intern("same_pair_two_bases"));
    const ObjId t0 = b.addTriNet(2);
    const ObjId t1 = b.addTriNet(2);
    b.addObjAttributes(t0, keep);
    b.addObjAttributes(t1, keep);
    b.addTriPort(design_.names().intern("a_bus"), t0, TriPortDir::kInout);
    b.setNetName(t0, design_.names().intern("z_bus"));
    b.addTriPort(design_.names().intern("z_bus"), t1, TriPortDir::kInout);
    b.setNetName(t1, design_.names().intern("a_bus"));
    EXPECT_THAT(error(std::move(b)), HasSubstr("constrained net name 'a_bus'"));
  }
  {
    ModuleBuilder b(design_.names().intern("ten_digit_bus_index"));
    const ObjId b0 = b.add(Op::kBuf, 2, {b.addPi(pn(design_), 2)});
    b.setNetName(
        b0, design_.names().intern("big"), BitRange::descending(1000000000, 2));
    b.addObjAttributes(b0, keep);
    const ObjId b1 = b.add(Op::kBuf, 1, {b.addPi(pn(design_), 1)});
    b.setNetName(b1, design_.names().intern("big[1000000000]"));
    b.addObjAttributes(b1, keep);
    b.addPo(pn(design_), b0);
    b.addPo(pn(design_), b1);
    EXPECT_THAT(error(std::move(b)), HasSubstr("constrained net name"));
  }
}

TEST_F(WellFormedTest, RejectsCorruptFaninCountsAndArenaBoundsBeforeDereference)
{
  const auto finish_or_fail = [](ModuleBuilder&& b) {
    absl::StatusOr<Module> m = std::move(b).finish();
    EXPECT_TRUE(m.ok()) << m.status();
    return m.ok() ? *std::move(m) : Module();
  };

  // 1. kRegOut, kLoopOut, and inline kConst with fanin_count != 0 must fail
  //    before module_.fanins(id) treats fanin_begin as an arena offset.
  {
    ModuleBuilder b(design_.names().intern("bad_zero_fanin_counts"));
    const ObjId clk = b.addPi(pn(design_), 1);
    const ObjId d = b.addPi(pn(design_), 1);
    const RegClassId rc = b.regClasses().intern(
        regClass({RegPinType::kData, RegPinType::kClock}));
    const ObjId q = b.addRegisterOut(1, rc);
    b.addRegisterIn(q, {d, clk});
    const ObjId lo = b.addLoopOut(1);
    b.addLoopIn(lo, d);
    const ObjId c = b.addConst(16, 0u, 0xFFFFu);
    b.addPo(pn(design_), q);
    b.addPo(pn(design_), lo);
    b.addPo(pn(design_), c);
    const Module base = finish_or_fail(std::move(b));
    for (const auto& [obj, bad_count] : {
             std::pair{q, uint16_t{1}},
             std::pair{q, kFaninCountEscape},
             std::pair{lo, uint16_t{1}},
             std::pair{c, uint16_t{1}},
         }) {
      Module m = base.clone();
      const_cast<ObjRecord&>(m.record(obj)).fanin_count = bad_count;
      expectInvalid(checkWellFormed(design_, m), "has non-zero fanin_count");
    }
  }

  // 2. Forward unchecked kConst referenced from checkResetNormalForm() must
  //    check r.fanin_count == 0 directly without calling module_.faninCount().
  {
    ModuleBuilder b(design_.names().intern("bad_fwd_reset_const"));
    const ObjId d = b.addPi(pn(design_), 4);
    const ObjId clk = b.addPi(pn(design_), 1);
    const ObjId arst = b.addPi(pn(design_), 1);
    const RegClassId rc = b.regClasses().intern(regClass({
        RegPinType::kData,
        RegPinType::kClock,
        RegPinType::kAsyncReset,
        RegPinType::kAsyncResetValue,
    }));
    const ObjId q = b.addRegisterOut(4, rc);
    const ObjId ph_val = b.addPlaceholder(4);
    b.addRegisterIn(q, {d, clk, arst, ph_val});
    const ObjId rst_val = b.addConst(4, 0b0101u);
    b.drivePlaceholder(ph_val, rst_val);
    b.addPo(pn(design_), q);
    Module m = finish_or_fail(std::move(b));
    ObjRecord& cr = const_cast<ObjRecord&>(m.record(rst_val));
    cr.fanin_count = kFaninCountEscape;
    cr.fanin_begin = 999999;
    expectInvalid(checkWellFormed(design_, m), "has non-zero fanin_count");
  }

  // 3. Forward unchecked kLoopIn traversed by checkLoopIn()'s cycle walk must
  //    validate fanin_count == 1 and fanin_begin < arena_size before fanin().
  {
    const ObjAttributes keep = ObjAttributes().setKeepValue();
    ModuleBuilder b(design_.names().intern("bad_fwd_loop_in"));
    const ObjId a = b.addPi(pn(design_), 1);
    b.addObjAttributes(a, keep);
    const ObjId lo1 = b.addLoopOut(1);
    b.addObjAttributes(lo1, keep);
    const ObjId ph_lo2 = b.addPlaceholder(1);
    const ObjId li1 = b.addLoopIn(lo1, ph_lo2);
    const ObjId lo2 = b.addLoopOut(1);
    b.addObjAttributes(lo2, keep);
    const ObjId li2 = b.addLoopIn(lo2, a);
    b.drivePlaceholder(ph_lo2, lo2);
    b.addPo(pn(design_), lo1);
    const Module base = finish_or_fail(std::move(b));
    ASSERT_LT(li1.value(), li2.value());
    const ObjIndex arena_size = static_cast<ObjIndex>(base.faninArenaSize());
    for (const auto& [bad_count, substr] : {
             std::pair{uint16_t{1}, "fanin arena range out of range"},
             std::pair{kFaninCountEscape,
                       "fanin arena escape header out of range"},
         }) {
      Module m = base.clone();
      ObjRecord& r = const_cast<ObjRecord&>(m.record(li2));
      r.fanin_count = bad_count;
      r.fanin_begin = arena_size;
      expectInvalid(checkWellFormed(design_, m), substr);
    }
  }

  // 4. Exact off-by-one fanin_begin / fanin_count boundaries (normal and
  //    escaped).
  {
    ModuleBuilder b(design_.names().intern("bad_fanin_arena"));
    const ObjId a = b.addPi(pn(design_), 1);
    const ObjId n0 = b.add(Op::kNot, 1, {a});
    const ObjId n1 = b.add(Op::kNot, 1, {a});
    b.addPo(pn(design_), n1);
    const Module base = finish_or_fail(std::move(b));
    const ObjIndex arena_size = static_cast<ObjIndex>(base.faninArenaSize());
    const auto expect_arena = [&](const auto& mutate, std::string_view substr) {
      Module m = base.clone();
      mutate(m);
      expectInvalid(checkWellFormed(design_, m), substr);
    };
    expect_arena(
        [&](Module& m) {
          const_cast<ObjRecord&>(m.record(n1)).fanin_begin = arena_size;
        },
        "fanin arena range out of range");
    expect_arena(
        [&](Module& m) {
          ObjRecord& r = const_cast<ObjRecord&>(m.record(n1));
          r.fanin_count = kFaninCountEscape;
          r.fanin_begin = arena_size;
        },
        "fanin arena escape header out of range");
    expect_arena(
        [&](Module& m) {
          const ObjIndex begin = m.record(n0).fanin_begin;
          const_cast<ObjId&>(m.fanins(n0)[0]) = ObjId(arena_size - begin);
          const_cast<ObjRecord&>(m.record(n0)).flags.dead = true;
          ObjRecord& r = const_cast<ObjRecord&>(m.record(n1));
          r.fanin_count = kFaninCountEscape;
          r.fanin_begin = begin;
        },
        "fanin arena count out of range");
    expect_arena(
        [&](Module& m) {
          const ObjIndex begin = m.record(n0).fanin_begin;
          const_cast<ObjId&>(m.fanins(n0)[0]) = ObjId(1);
          const_cast<ObjRecord&>(m.record(n0)).flags.dead = true;
          ObjRecord& r = const_cast<ObjRecord&>(m.record(n1));
          r.fanin_count = kFaninCountEscape;
          r.fanin_begin = begin;
        },
        "non-canonical escaped fanin count");
    expect_arena(
        [&](Module& m) { const_cast<ObjRecord&>(m.record(n1)).data = 1; },
        "data is 1, must be 0");
  }

  // 5. checkOperatorInterface() guards malformed/dead/wrong-op module ports.
  {
    OpSpec spec;
    spec.op = Op::kAdd;
    spec.result_width = 4;
    spec.operands = {OpOperand{.width = 4}, OpOperand{.width = 4}};
    ModuleBuilder b(design_.names().intern("op_bad_ports"));
    const ObjId a = b.addPi(pn(design_), 4);
    const ObjId c = b.addPi(pn(design_), 4);
    b.addPo(pn(design_), b.add(Op::kAdd, 4, {a, c}));
    const Module base = finish_or_fail(std::move(b));
    {
      Module m = base.clone();
      const_cast<ObjId&>(m.inputs()[0]) = ObjId(999);
      expectInvalid(checkOperatorInterface(design_, m, spec),
                    "input 0 is not a live Pi");
    }
    {
      Module m = base.clone();
      const_cast<ObjRecord&>(m.record(m.outputs()[0])).flags.dead = true;
      expectInvalid(checkOperatorInterface(design_, m, spec),
                    "output 0 is not a live Po");
    }
  }
}

TEST_F(WellFormedTest, ChecksInvalidBoundaryOpt64BitWrapAndDeadChildPorts)
{
  const auto finish_or_fail = [](ModuleBuilder&& b) {
    absl::StatusOr<Module> m = std::move(b).finish();
    EXPECT_TRUE(m.ok()) << m.status();
    return m.ok() ? *std::move(m) : Module();
  };
  const auto add_unary_child = [&](std::string_view mod_name, int width) {
    ModuleBuilder cb(design_.names().intern(mod_name));
    cb.addPo(pn(design_),
             cb.add(Op::kNot, width, {cb.addPi(pn(design_), width)}));
    return addModuleOrFail(design_, std::move(cb));
  };
  const ModId child = add_unary_child("minor_guards_child", 4);
  ASSERT_TRUE(child.isValid());

  // 1. Invalid 2-bit BoundaryOpt value 3 on Op::kInst.
  {
    ModuleBuilder b(design_.names().intern("bad_boundary_opt"));
    const ObjId a = b.addPi(pn(design_), 4);
    const ObjId u = b.add(Op::kInst, 0, {a}, child.value());
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    const auto bad_opt = static_cast<BoundaryOpt>(3);
    b.addObjAttributes(u, ObjAttributes().setBoundaryOpt(bad_opt));
    b.addPo(pn(design_), b.add(Op::kFan, 4, {u}, 0));
    EXPECT_THAT(error(std::move(b)), HasSubstr("unknown BoundaryOpt 3"));
  }

  // 2. kSlice full-width boundary and kSlice/kReplicate overflow/wrap guards
  //    (including uint64_t mod 2^64 wrap when LIR_OBJ_ID_BITS=64 and
  //    divide-by-zero protection on a zero-width out-of-order fanin).
  {
    ModuleBuilder b(design_.names().intern("slice_wrap"));
    const ObjId a = b.addPi(pn(design_), 8);
    const ObjId s = b.add(Op::kSlice, 8, {a}, 0);
    b.addPo(pn(design_), s);
    Module m = finish_or_fail(std::move(b));
    EXPECT_TRUE(checkWellFormed(design_, m).ok());
    const_cast<ObjRecord&>(m.record(s)).data
        = std::numeric_limits<ObjIndex>::max();
    expectInvalid(checkWellFormed(design_, m), "are outside a 8-bit fanin");
  }
  {
    ModuleBuilder b(design_.names().intern("replicate_wrap"));
    const ObjId a = b.addPi(pn(design_), 4);
    const ObjId rep = b.add(Op::kReplicate, 8, {a}, 2);
    b.addPo(pn(design_), rep);
    Module m = finish_or_fail(std::move(b));
    if (kObjIdBits == 64) {
      const_cast<ObjRecord&>(m.record(rep)).data
          = static_cast<ObjIndex>((uint64_t{1} << 62u) + 2u);
      expectInvalid(checkWellFormed(design_, m), "overflows width");
    } else {
      const_cast<ObjRecord&>(m.record(rep)).data
          = std::numeric_limits<ObjIndex>::max();
      expectInvalid(checkWellFormed(design_, m), "expected");
    }
  }
  {
    ModuleBuilder b(design_.names().intern("replicate_zero_fanin"));
    const ObjId a = b.addPi(pn(design_), 4);
    const ObjId ph = b.addPlaceholder(4);
    const ObjId rep = b.add(Op::kReplicate, 8, {ph}, 2);
    const ObjId fwd = b.add(Op::kNot, 4, {a});
    b.drivePlaceholder(ph, fwd);
    b.addPo(pn(design_), rep);
    Module m = finish_or_fail(std::move(b));
    ASSERT_LT(rep.value(), fwd.value());
    const_cast<ObjRecord&>(m.record(fwd)).width = 0;
    const_cast<ObjRecord&>(m.record(rep)).data = 9;
    expectInvalid(checkWellFormed(design_, m), "fanin 0 has invalid width 0");
  }

  // 3. Dead and invalid child ports in checkInstance() and checkInstFan().
  {
    const ModId corrupt_child = add_unary_child("corrupt_ports_ch", 4);
    ASSERT_TRUE(corrupt_child.isValid());
    ModuleBuilder b(design_.names().intern("corrupt_child_parent"));
    const ObjId a = b.addPi(pn(design_), 4);
    const ObjId u = b.add(Op::kInst, 0, {a}, corrupt_child.value());
    b.addPo(pn(design_), b.add(Op::kFan, 4, {u}, 0));
    const Module parent = finish_or_fail(std::move(b));

    Module& cm = design_.module(corrupt_child);
    const auto expect_bad_port = [&](ObjId& slot, std::string_view label) {
      const ObjId saved = slot;
      slot = ObjId(999);
      expectInvalid(checkWellFormed(design_, parent), label);
      slot = saved;
      const_cast<ObjRecord&>(cm.record(saved)).flags.dead = true;
      expectInvalid(checkWellFormed(design_, parent), label);
      const_cast<ObjRecord&>(cm.record(saved)).flags.dead = false;
    };
    expect_bad_port(const_cast<ObjId&>(cm.inputs()[0]),
                    "child input 0 is not a valid live object");
    expect_bad_port(const_cast<ObjId&>(cm.outputs()[0]),
                    "child output 0 is not a valid live object");
  }
}

TEST_F(WellFormedTest, AttributeAndBitRangeErrorsReportSmallestObject)
{
  const auto finish_or_fail = [](ModuleBuilder&& b) {
    absl::StatusOr<Module> m = std::move(b).finish();
    EXPECT_TRUE(m.ok()) << m.status();
    return m.ok() ? *std::move(m) : Module();
  };
  auto make_chain = [&](std::string_view mod_name,
                        std::vector<ObjId>& nodes) -> ModuleBuilder {
    ModuleBuilder b(design_.names().intern(mod_name));
    ObjId cur = b.addPi(pn(design_), 4);
    nodes.push_back(cur);
    for (int i = 0; i < 4; ++i) {
      cur = b.add(Op::kNot, 4, {cur});
      nodes.push_back(cur);
    }
    b.addPo(pn(design_), cur);
    return b;
  };

  // 1. Valid attributes and BitRange.
  {
    std::vector<ObjId> nodes;
    ModuleBuilder b = make_chain("attr_valid", nodes);
    const ObjId anchor
        = b.addNetAttributes(nodes[3], ObjAttributes().setKeepValue());
    b.setNetName(anchor, design_.names().intern("sig"), BitRange(3, 0));
    const Module m = finish_or_fail(std::move(b));
    EXPECT_TRUE(checkWellFormed(design_, m).ok());
  }

  // 2. Two invalid attributes report the smaller ObjId.
  {
    std::vector<ObjId> nodes;
    ModuleBuilder b = make_chain("attr_two_bad_attrs", nodes);
    b.addObjAttributes(nodes[2], ObjAttributes().setKeepHierarchy());
    b.addObjAttributes(nodes[4], ObjAttributes().setKeepHierarchy());
    const Module m = finish_or_fail(std::move(b));
    expectInvalid(checkWellFormed(design_, m),
                  absl::StrCat("object ", nodes[2].value()));
  }

  // 3. netAnchored() collision caught in checkUniqueCanonicalNetNames.
  {
    std::vector<ObjId> nodes;
    ModuleBuilder b = make_chain("attr_dup_net", nodes);
    const NameId dup = design_.names().intern("dup_net");
    const ObjId a1
        = b.addNetAttributes(nodes[2], ObjAttributes().setKeepValue());
    const ObjId a2
        = b.addNetAttributes(nodes[4], ObjAttributes().setKeepValue());
    b.setNetName(a1, dup);
    b.setNetName(a2, dup);
    const Module m = finish_or_fail(std::move(b));
    const absl::Status dup_status = checkWellFormed(design_, m);
    EXPECT_EQ(dup_status.code(), absl::StatusCode::kInvalidArgument);
    const std::string dup_msg(dup_status.message());
    EXPECT_THAT(dup_msg, HasSubstr(absl::StrCat("object ", a2.value())));
    EXPECT_THAT(
        dup_msg,
        HasSubstr(absl::StrCat(
            "constrained net name 'dup_net' duplicates object ", a1.value())));
  }

  // The larger id is the duplicate, also if its name is recorded first, as for
  // the kTriNet of a TriPort.
  {
    ModuleBuilder b(design_.names().intern("attr_dup_tri_net"));
    const NameId dup = design_.names().intern("dup_tri");
    const ObjId a = b.addPi(pn(design_), 1);
    const ObjId kept = b.addNetAttributes(b.add(Op::kNot, 1, {a}),
                                          ObjAttributes().setKeepValue());
    b.setNetName(kept, dup);
    const ObjId tri_net = b.addTriNet(1);
    b.addTriPort(dup, tri_net, TriPortDir::kInout);
    b.addObjAttributes(tri_net, ObjAttributes().setKeepValue());
    b.addPo(pn(design_), kept);
    b.addPo(pn(design_), tri_net);
    const Module m = finish_or_fail(std::move(b));
    expectInvalid(checkWellFormed(design_, m),
                  absl::StrCat("object ",
                               tri_net.value(),
                               " (tri_net): constrained net name 'dup_tri' "
                               "duplicates object ",
                               kept.value()));
  }

  // 4. Two invalid BitRanges report the smaller ObjId.
  {
    std::vector<ObjId> nodes;
    ModuleBuilder b = make_chain("attr_two_bad_ranges", nodes);
    b.setNetName(nodes[2], design_.names().intern("r1"), BitRange(2, 0));
    b.setNetName(nodes[4], design_.names().intern("r2"), BitRange(1, 0));
    const Module m = finish_or_fail(std::move(b));
    expectInvalid(checkWellFormed(design_, m),
                  absl::StrCat("object ", nodes[2].value()));
  }
}

TEST_F(WellFormedTest, AnchoredLoopOutNetNamesSkippedForUniqueness)
{
  const ObjAttributes keep = ObjAttributes().setKeepValue();
  const ObjAttributes locked = ObjAttributes().setFrozenLocked();
  const NameId dup = design_.names().intern("dup");
  const NameId same = design_.names().intern("same");
  const NameId fr = design_.names().intern("fr");
  auto build_relay =
      [&](NameId drv_name, bool locked_pi, NameId lo_name, NameId other_name) {
        ModuleBuilder b;
        const ObjId a = b.addPi(locked_pi ? drv_name : pn(design_), 1);
        const ObjId drv
            = locked_pi ? a : b.addNetAttributes(b.add(Op::kNot, 1, {a}), keep);
        if (locked_pi) {
          b.addObjAttributes(drv, locked);
        } else if (drv_name.isValid()) {
          b.setNetName(drv, drv_name);
        }
        const ObjId lo = b.addLoopOut(1);
        b.setNetName(lo, lo_name);
        if (!locked_pi) {
          b.addObjAttributes(lo, keep);
        }
        b.addLoopIn(lo, drv);
        b.addPo(pn(design_), lo);
        if (other_name.isValid()) {
          const ObjId other = b.addNetAttributes(b.add(Op::kNot, 1, {a}), keep);
          b.setNetName(other, other_name);
          b.addPo(pn(design_), other);
        }
        return b;
      };
  // Relay names are aliases of their driver's net and are not checked for
  // uniqueness on their own.
  EXPECT_TRUE(check(build_relay(NameId(), false, dup, dup)).ok());
  EXPECT_TRUE(check(build_relay(same, false, same, NameId())).ok());
  EXPECT_TRUE(check(build_relay(fr, true, dup, dup)).ok());

  // A protected outer relay behind an unattributed inner relay over a protected
  // driver is valid and can be dissolved via netProtection().
  {
    ModuleBuilder b(pn(design_));
    const ObjId drv = b.addPi(pn(design_), 1);
    b.addObjAttributes(drv, keep);
    const ObjId inner = b.addLoopOut(1);
    b.addLoopIn(inner, drv);
    const ObjId outer = b.addLoopOut(1);
    b.addObjAttributes(outer, keep);
    b.addLoopIn(outer, inner);
    b.addPo(pn(design_), outer);
    absl::StatusOr<Module> mod = std::move(b).finish();
    ASSERT_TRUE(mod.ok()) << mod.status();
    EXPECT_TRUE(checkWellFormed(design_, *mod).ok());
    Editor e(*mod);
    e.dissolveLoopPair(outer);
    const absl::Status status = e.commit(design_);
    EXPECT_TRUE(status.ok()) << status;
  }
}

}  // namespace
}  // namespace syn::test

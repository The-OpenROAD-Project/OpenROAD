// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "helpers/TestLiberty.h"
#include "liberty/LibertyBuilder.hh"
#include "sta/ConcreteLibrary.hh"
#include "sta/FuncExpr.hh"
#include "sta/Liberty.hh"
#include "sta/LibertyClass.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"
#include "sta/Transition.hh"
#include "syn/lir/BitRange.h"
#include "syn/lir/Ids.h"
#include "syn/lir/LibCellTable.h"
#include "syn/lir/TriTypes.h"

namespace syn::test {
namespace {

using ::syn::lir::BitRange;
using ::syn::lir::LibCellId;
using ::syn::lir::LibCellInfo;
using ::syn::lir::LibCellKind;
using ::syn::lir::libCellKindName;
using ::syn::lir::LibCellPortDecl;
using ::syn::lir::LibCellPortDir;
using ::syn::lir::libCellPortWidth;
using ::syn::lir::LibCellTable;
using ::syn::lir::LibTriPin;
using ::syn::lir::TableMode;
using ::syn::lir::TriPortDir;

const sta::PortDirection* inDir()
{
  return sta::PortDirection::input();
}
const sta::PortDirection* outDir()
{
  return sta::PortDirection::output();
}
const sta::PortDirection* intDir()
{
  return sta::PortDirection::internal();
}

sta::FuncExpr* portExpr(sta::LibertyPort* p)
{
  return sta::FuncExpr::makePort(p);
}

void addSeqGroup(sta::LibertyCell* cell,
                 bool is_register,
                 sta::FuncExpr* clock,
                 sta::FuncExpr* next_state,
                 sta::LibertyPort* iq,
                 sta::LibertyPort* iqn = nullptr,
                 sta::FuncExpr* clear = nullptr,
                 sta::FuncExpr* preset = nullptr,
                 sta::LogicValue clr_val = sta::LogicValue::unknown,
                 sta::LogicValue pre_val = sta::LogicValue::unknown,
                 int size = 1)
{
  cell->makeSequential(size,
                       is_register,
                       clock,
                       next_state,
                       clear,
                       preset,
                       clr_val,
                       pre_val,
                       iq,
                       iqn);
}

void expectUnimplemented(const LibCellInfo& info, std::string_view substr)
{
  const absl::Status status = info.checkSupported();
  EXPECT_EQ(status.code(), absl::StatusCode::kUnimplemented) << status;
  EXPECT_THAT(status.message(), ::testing::HasSubstr(std::string(info.name())));
  EXPECT_THAT(status.message(), ::testing::HasSubstr(std::string(substr)));
}

class LibCellTableTest : public ::testing::Test
{
 protected:
  sta::LibertyPort* makeBus(sta::LibertyCell* cell,
                            const char* dcl_name,
                            const char* port_name,
                            int from,
                            int to,
                            const sta::PortDirection* dir = nullptr)
  {
    sta::BusDcl* dcl = dcl_name != nullptr
                           ? lib_.library().makeBusDcl(dcl_name, from, to)
                           : nullptr;
    sta::LibertyPort* bus
        = lib_.builder().makeBusPort(cell, port_name, from, to, dcl);
    if (dir != nullptr) {
      bus->setDirection(dir);
    }
    return bus;
  }

  sta::LibertyPort* makeBundle(sta::LibertyCell* cell,
                               const char* bundle_name,
                               const std::vector<const char*>& member_names,
                               const sta::PortDirection* member_dir,
                               const sta::PortDirection* bundle_dir = nullptr)
  {
    auto* members = new sta::ConcretePortSeq;  // owned by the bundle port
    for (const char* m : member_names) {
      members->push_back(lib_.port(cell, m, member_dir));
    }
    sta::LibertyPort* bundle
        = lib_.builder().makeBundlePort(cell, bundle_name, members);
    if (bundle_dir != nullptr) {
      bundle->setDirection(bundle_dir);
    }
    return bundle;
  }

  // Builds a single-output D/CK/Q/IQ sequential cell with optional Q output
  // direction; caller may add pins or customize before calling addSeqGroup().
  struct SeqParts
  {
    sta::LibertyCell* cell = nullptr;
    sta::LibertyPort* d = nullptr;
    sta::LibertyPort* ck = nullptr;
    sta::LibertyPort* q = nullptr;
    sta::LibertyPort* iq = nullptr;
  };

  SeqParts makeSeqSkeleton(const char* name,
                           const sta::PortDirection* q_dir = outDir(),
                           const char* d_name = "D",
                           const char* ck_name = "CK",
                           const char* q_name = "Q")
  {
    sta::LibertyCell* c = lib_.cell(name);
    return SeqParts{
        .cell = c,
        .d = d_name != nullptr ? lib_.port(c, d_name, inDir()) : nullptr,
        .ck = ck_name != nullptr ? lib_.port(c, ck_name, inDir()) : nullptr,
        .q = q_name != nullptr ? lib_.port(c, q_name, q_dir) : nullptr,
        .iq = lib_.port(c, "IQ", intDir()),
    };
  }

  void addTestCellFlop(sta::LibertyCell* cell,
                       const char* d_name,
                       const char* q_name)
  {
    auto* test = new sta::TestCell(&lib_.library(),
                                   absl::StrCat(cell->name(), "/test_cell"),
                                   lib_.library().filename());
    cell->setTestCell(test);
    lib_.port(test, d_name, inDir());
    lib_.port(test, "CK", inDir());
    sta::LibertyPort* tq = lib_.port(test, q_name, outDir());
    sta::LibertyPort* tiq = lib_.port(test, "IQ", intDir());
    TestLiberty::flop(test, true, tiq, nullptr);
    tq->setFunction(portExpr(tiq));
  }

  TestLiberty lib_{"test_lib", "test.lib"};
};

TEST_F(LibCellTableTest, InternAndLookupCombinationalAndSequentialCells)
{
  sta::LibertyCell* inv = lib_.cell("INV_X1");
  sta::LibertyPort* inv_a = lib_.port(inv, "A", inDir());
  sta::LibertyPort* inv_y = lib_.port(inv, "Y", outDir());
  inv_y->setFunction(sta::FuncExpr::makeNot(portExpr(inv_a)));
  sta::LibertyCell* dff = lib_.dff("DFF_X1");

  LibCellTable table;
  EXPECT_EQ(table.size(), 0u);
  EXPECT_TRUE(table.isReadOnly());
  EXPECT_FALSE(table.find(nullptr).isValid());
  EXPECT_FALSE(table.find(inv).isValid());

  table.setMode(TableMode::kExclusiveWrite);
  EXPECT_FALSE(table.isReadOnly());

  const LibCellId inv_id = table.intern(inv);
  EXPECT_EQ(inv_id, LibCellId(0));
  EXPECT_EQ(table.size(), 1u);
  EXPECT_EQ(table.intern(inv), inv_id);
  EXPECT_EQ(table.size(), 1u);
  EXPECT_EQ(table.find(inv), inv_id);
  EXPECT_EQ(table.cell(inv_id), inv);

  const LibCellId dff_id = table.intern(dff);
  EXPECT_EQ(dff_id, LibCellId(1));
  EXPECT_EQ(table.size(), 2u);
  EXPECT_EQ(table.find(dff), dff_id);
  EXPECT_EQ(table.cell(dff_id), dff);

  const LibCellInfo& inv_info = table.info(inv_id);
  EXPECT_EQ(inv_info.cell(), inv);
  EXPECT_EQ(inv_info.name(), "INV_X1");
  EXPECT_FALSE(inv_info.isSequential());
  EXPECT_EQ(inv_info.kind(), LibCellKind::kCombinational);
  EXPECT_EQ(inv_info.numInputs(), 1);
  EXPECT_EQ(inv_info.numOutputs(), 1);
  EXPECT_EQ(inv_info.input(0), inv_a);
  EXPECT_EQ(inv_info.output(0), inv_y);
  EXPECT_EQ(inv_info.findInput(inv_a), 0);
  EXPECT_EQ(inv_info.findInput("A"), 0);
  EXPECT_EQ(inv_info.findInput("Z"), -1);
  EXPECT_EQ(inv_info.findOutput(inv_y), 0);
  EXPECT_EQ(inv_info.findOutput("Y"), 0);
  EXPECT_EQ(inv_info.findOutput("A"), -1);

  const LibCellInfo& dff_info = table.info(dff_id);
  EXPECT_EQ(dff_info.cell(), dff);
  EXPECT_EQ(dff_info.name(), "DFF_X1");
  EXPECT_TRUE(dff_info.isSequential());
  EXPECT_EQ(dff_info.kind(), LibCellKind::kRegister);
  EXPECT_EQ(dff_info.numInputs(), 2);
  EXPECT_EQ(dff_info.numOutputs(), 2);
  EXPECT_EQ(dff_info.findInput("D"), 0);
  EXPECT_EQ(dff_info.findInput("CLK"), 1);
  EXPECT_EQ(dff_info.findOutput("Q"), 0);
  EXPECT_EQ(dff_info.findOutput("QN"), 1);
  EXPECT_GT(table.memoryBytes(), 0u);
}

TEST_F(LibCellTableTest, ClassifiesCellKinds)
{
  // ff (IQ, IQN) with Q = IQ and QN = IQN.
  const SeqParts dff = makeSeqSkeleton("DFF");
  sta::LibertyPort* dff_qn = lib_.port(dff.cell, "QN", outDir());
  sta::LibertyPort* dff_iqn = lib_.port(dff.cell, "IQN", intDir());
  TestLiberty::flop(dff.cell, true, dff.iq, dff_iqn);
  dff.q->setFunction(portExpr(dff.iq));
  dff_qn->setFunction(portExpr(dff_iqn));

  // Latch: output reads only state.
  const SeqParts latch = makeSeqSkeleton("LATCH", outDir(), "D", "G");
  TestLiberty::flop(latch.cell, false, latch.iq, nullptr);
  latch.q->setFunction(portExpr(latch.iq));

  // Statetable synchronizer (reads state) and opaque statetable (no fn).
  const SeqParts sync = makeSeqSkeleton("SYNC2");
  sta::LibertyPort* sync_s2 = lib_.port(sync.cell, "S2", intDir());
  TestLiberty::statetable(sync.cell, {sync.ck, sync.d}, {sync.iq, sync_s2});
  sync.q->setFunction(portExpr(sync_s2));

  sta::LibertyCell* opaque = lib_.cell("ST");
  sta::LibertyPort* opaque_a = lib_.port(opaque, "A", inDir());
  lib_.port(opaque, "Y", outDir());
  TestLiberty::statetable(
      opaque, {opaque_a}, {lib_.port(opaque, "S", intDir())});

  // Gated output Q = IQ & OE depends on an input -> black box.
  const SeqParts gated = makeSeqSkeleton("GDFF");
  sta::LibertyPort* gated_oe = lib_.port(gated.cell, "OE", inDir());
  TestLiberty::flop(gated.cell, true, gated.iq, nullptr);
  gated.q->setFunction(
      sta::FuncExpr::makeAnd(portExpr(gated.iq), portExpr(gated_oe)));

  // Statetable clock gate: recognized as kClockGate before statetable check.
  sta::LibertyCell* icg = lib_.cell("ICG");
  sta::LibertyPort* icg_ck = lib_.port(icg, "CK", inDir());
  sta::LibertyPort* icg_en = lib_.port(icg, "EN", inDir());
  lib_.port(icg, "GCLK", outDir());
  TestLiberty::statetable(
      icg, {icg_ck, icg_en}, {lib_.port(icg, "IQ", intDir())});
  icg->setClockGateType(sta::ClockGateType::latch_posedge);

  // Sequential cell without outputs -> black box.
  const SeqParts sink = makeSeqSkeleton("SINK", outDir(), "D", "CK", nullptr);
  TestLiberty::flop(sink.cell, true, sink.iq, nullptr);

  EXPECT_EQ(LibCellInfo(dff.cell).kind(), LibCellKind::kRegister);
  EXPECT_EQ(LibCellInfo(latch.cell).kind(), LibCellKind::kRegister);
  EXPECT_EQ(LibCellInfo(sync.cell).kind(), LibCellKind::kBlackBox);
  EXPECT_TRUE(LibCellInfo(sync.cell).isSequential());
  EXPECT_EQ(LibCellInfo(opaque).kind(), LibCellKind::kBlackBox);
  EXPECT_EQ(LibCellInfo(gated.cell).kind(), LibCellKind::kBlackBox);
  EXPECT_EQ(LibCellInfo(icg).kind(), LibCellKind::kClockGate);
  EXPECT_TRUE(LibCellInfo(icg).isSequential());
  EXPECT_EQ(LibCellInfo(sink.cell).kind(), LibCellKind::kBlackBox);
}

TEST_F(LibCellTableTest, ZeroOutputCellsAreBlackBoxes)
{
  auto checkZeroOut
      = [](sta::LibertyCell* cell, int expected_in, bool check_non_seq) {
          const LibCellInfo info(cell);
          EXPECT_EQ(info.numInputs(), expected_in);
          EXPECT_EQ(info.numOutputs(), 0);
          if (check_non_seq) {
            EXPECT_FALSE(info.isSequential());
          }
          EXPECT_EQ(info.kind(), LibCellKind::kBlackBox);
          EXPECT_TRUE(info.checkSupported().ok()) << info.checkSupported();
        };

  sta::LibertyCell* sink = lib_.cell("ANTENNA_X1");
  lib_.port(sink, "A", inDir());
  checkZeroOut(sink, 1, /*check_non_seq=*/true);

  checkZeroOut(lib_.cell("FILLCELL_X1"), 0, /*check_non_seq=*/true);

  sta::LibertyCell* icg_sink = lib_.cell("ICG_SINK");
  lib_.port(icg_sink, "CK", inDir());
  lib_.port(icg_sink, "EN", inDir());
  icg_sink->setClockGateType(sta::ClockGateType::latch_posedge);
  checkZeroOut(icg_sink, 2, /*check_non_seq=*/false);
}

TEST_F(LibCellTableTest, OpaqueBlocksAndNonPureCombinationalOutputs)
{
  EXPECT_EQ(LibCellInfo(lib_.combinational("PLAIN", {"A"}, {"Y"})).kind(),
            LibCellKind::kCombinational);

  auto checkOpaque = [&](const char* name,
                         std::initializer_list<std::string_view> ins,
                         std::initializer_list<std::string_view> outs,
                         auto&& mark) {
    sta::LibertyCell* c = lib_.combinational(name, ins, outs);
    mark(c);
    EXPECT_EQ(LibCellInfo(c).kind(), LibCellKind::kBlackBox) << name;
  };
  checkOpaque("PAD_IN", {"PAD"}, {"P2C"}, [](sta::LibertyCell* c) {
    c->setIsPad(true);
  });
  checkOpaque(
      "MACRO", {"A"}, {"Y"}, [](sta::LibertyCell* c) { c->setIsMacro(true); });
  checkOpaque("MEMORY", {"A"}, {"Y"}, [](sta::LibertyCell* c) {
    c->setIsMemory(true);
  });
  checkOpaque("ETM", {"A"}, {"Y"}, [](sta::LibertyCell* c) {
    c->setInterfaceTiming(true);
  });
  checkOpaque("INFERRED", {"CK"}, {"Q"}, [](sta::LibertyCell* c) {
    c->setHasInferedRegTimingArcs(true);
  });

  // Y2 = !Y1 reads another output; Y = IQ reads an internal pin.
  sta::LibertyCell* chained
      = lib_.combinational("CHAINED", {"A", "B"}, {"Y1", "Y2"});
  TestLiberty::setFunction(
      chained->findLibertyPort("Y2"),
      sta::FuncExpr::makeNot(portExpr(chained->findLibertyPort("Y1"))));
  EXPECT_EQ(LibCellInfo(chained).kind(), LibCellKind::kBlackBox);

  sta::LibertyCell* reads_internal
      = lib_.combinational("READS_INTERNAL", {"A"}, {"Y"});
  sta::LibertyPort* internal_pin = lib_.port(reads_internal, "IQ", intDir());
  TestLiberty::setFunction(reads_internal->findLibertyPort("Y"),
                           portExpr(internal_pin));
  EXPECT_EQ(LibCellInfo(reads_internal).kind(), LibCellKind::kBlackBox);

  // Unknown-function outputs make a black box; constant tie stays
  // combinational.
  sta::LibertyCell* macro = lib_.cell("HM_1x1");
  lib_.port(macro, "A", inDir());
  lib_.port(macro, "Y", outDir());
  const LibCellInfo macro_info(macro);
  EXPECT_FALSE(macro_info.isSequential());
  EXPECT_EQ(macro_info.kind(), LibCellKind::kBlackBox);
  EXPECT_TRUE(macro_info.checkSupported().ok()) << macro_info.checkSupported();

  sta::LibertyCell* half = lib_.combinational("HALF_KNOWN", {"A"}, {"Y"});
  lib_.port(half, "Z", outDir());
  EXPECT_EQ(LibCellInfo(half).kind(), LibCellKind::kBlackBox);

  sta::LibertyCell* tieh = lib_.combinational("TIEH", {}, {"Y"});
  TestLiberty::setFunction(tieh->findLibertyPort("Y"),
                           sta::FuncExpr::makeOne());
  EXPECT_EQ(LibCellInfo(tieh).kind(), LibCellKind::kCombinational);

  sta::LibertyCell* tiel = lib_.cell("LOGIC0");
  lib_.port(tiel, "Z", outDir())->setFunction(sta::FuncExpr::makeZero());
  EXPECT_EQ(LibCellInfo(tiel).kind(), LibCellKind::kCombinational);
}

TEST_F(LibCellTableTest, FiltersPowerGroundAndInternalPorts)
{
  sta::LibertyCell* cell = lib_.cell("BUF_PG");
  sta::LibertyPort* vdd = lib_.port(cell, "VDD", sta::PortDirection::power());
  vdd->setPwrGndType(sta::PwrGndType::primary_power);
  sta::LibertyPort* vss = lib_.port(cell, "VSS", sta::PortDirection::ground());
  vss->setPwrGndType(sta::PwrGndType::primary_ground);
  sta::LibertyPort* iq = lib_.port(cell, "IQ", intDir());
  sta::LibertyPort* a = lib_.port(cell, "A", inDir());
  sta::LibertyPort* y = lib_.port(cell, "Y", outDir());

  const LibCellInfo info(cell);
  ASSERT_EQ(info.numInputs(), 1);
  EXPECT_EQ(info.input(0), a);
  ASSERT_EQ(info.numOutputs(), 1);
  EXPECT_EQ(info.output(0), y);
  EXPECT_EQ(info.findInput(vdd), -1);
  EXPECT_EQ(info.findInput(vss), -1);
  EXPECT_EQ(info.findOutput(iq), -1);
}

TEST_F(LibCellTableTest, ExpandsBusPortsLsbFirstAndSupportsOrdinaryCells)
{
  sta::LibertyCell* cell = lib_.cell("BUS_CELL");
  makeBus(cell, "bus4_desc", "D", 3, 0, inDir());
  makeBus(cell, "bus2_asc", "Q", 0, 1, outDir());

  const LibCellInfo info(cell);
  ASSERT_EQ(info.numInputs(), 4);
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(std::string_view(info.input(i)->name()),
              absl::StrCat("D[", i, "]"));
  }
  ASSERT_EQ(info.numOutputs(), 2);
  EXPECT_EQ(std::string_view(info.output(0)->name()), "Q[1]");
  EXPECT_EQ(std::string_view(info.output(1)->name()), "Q[0]");

  sta::LibertyCell* nand = lib_.cell("NAND2");
  lib_.port(nand, "A", inDir());
  lib_.port(nand, "B", inDir());
  lib_.port(nand, "Y", outDir());
  const LibCellInfo nand_info(nand);
  EXPECT_FALSE(nand_info.hasBusPins());
  EXPECT_FALSE(nand_info.hasBidirectionalPins());
  EXPECT_FALSE(nand_info.hasUnknownDirectionPins());
  EXPECT_FALSE(nand_info.hasTristateOutputs());
  EXPECT_TRUE(nand_info.checkSupported().ok());
}

TEST_F(LibCellTableTest, SupportsBusPinsAsBlackBox)
{
  // Combinational function on a bus-pin cell still classifies as kBlackBox.
  sta::LibertyCell* bus = lib_.cell("BUS_AND");
  sta::LibertyPort* d_bus = makeBus(bus, "bus2", "D", 1, 0, inDir());
  sta::LibertyPort* y = lib_.port(bus, "Y", outDir());
  y->setFunction(sta::FuncExpr::makeAnd(portExpr(d_bus->findLibertyBusBit(0)),
                                        portExpr(d_bus->findLibertyBusBit(1))));
  const LibCellInfo bus_info(bus);
  EXPECT_EQ(bus_info.kind(), LibCellKind::kBlackBox);
  EXPECT_TRUE(bus_info.hasBusPins());
  EXPECT_FALSE(bus_info.hasUnsupportedBusPins());
  EXPECT_FALSE(bus_info.hasBidirectionalPins());
  EXPECT_FALSE(bus_info.hasTristateOutputs());
  EXPECT_EQ(bus_info.numInputs(), 2);
  EXPECT_TRUE(bus_info.checkSupported().ok()) << bus_info.checkSupported();
  const std::vector<LibCellPortDecl> bus_ports = bus_info.declaredPorts();
  ASSERT_EQ(bus_ports.size(), 2u);
  EXPECT_EQ(bus_ports[0],
            (LibCellPortDecl{.port = d_bus,
                             .dir = LibCellPortDir::kInput,
                             .bus_range = BitRange(1, 0)}));
  EXPECT_EQ(libCellPortWidth(bus_ports[0]), 2);
  EXPECT_EQ(bus_ports[1],
            (LibCellPortDecl{.port = y,
                             .dir = LibCellPortDir::kOutput,
                             .bus_range = std::nullopt}));
  EXPECT_EQ(libCellPortWidth(bus_ports[1]), 1);

  // Ascending, non-zero-based, 1-bit, member-only direction, inout, and
  // uniform tristate-output buses.
  sta::LibertyCell* macro = lib_.cell("BUS_MACRO");
  sta::LibertyPort* p_en = lib_.port(macro, "OE", inDir());
  sta::LibertyPort* p_asc = makeBus(macro, "asc3", "A", 0, 2, inDir());
  sta::LibertyPort* p_hi = makeBus(macro, "hi8", "HI", 15, 8);
  for (int i = 8; i <= 15; ++i) {
    p_hi->findLibertyBusBit(i)->setDirection(outDir());
  }
  sta::LibertyPort* p_one = makeBus(macro, "one1", "ONE", 3, 3, inDir());
  sta::LibertyPort* p_io
      = makeBus(macro, "io2", "IO", 1, 0, sta::PortDirection::bidirect());
  sta::LibertyPort* p_tri = makeBus(macro, "tri2", "Z", 1, 0, outDir());
  p_tri->setTristateEnable(portExpr(p_en));

  const LibCellInfo macro_info(macro);
  EXPECT_EQ(macro_info.kind(), LibCellKind::kBlackBox);
  EXPECT_TRUE(macro_info.hasBusPins());
  EXPECT_TRUE(macro_info.hasBidirectionalPins());
  EXPECT_TRUE(macro_info.hasTristateOutputs());
  EXPECT_TRUE(macro_info.checkSupported().ok()) << macro_info.checkSupported();
  const std::vector<LibCellPortDecl> expected_ports = {
      {.port = p_en, .dir = LibCellPortDir::kInput, .bus_range = std::nullopt},
      {
          .port = p_asc,
          .dir = LibCellPortDir::kInput,
          .bus_range = BitRange(0, 2),
      },
      {
          .port = p_hi,
          .dir = LibCellPortDir::kOutput,
          .bus_range = BitRange(15, 8),
      },
      {
          .port = p_one,
          .dir = LibCellPortDir::kInput,
          .bus_range = BitRange(3, 3),
      },
      {
          .port = p_io,
          .dir = LibCellPortDir::kInout,
          .bus_range = BitRange(1, 0),
      },
      {
          .port = p_tri,
          .dir = LibCellPortDir::kTristateOutput,
          .bus_range = BitRange(1, 0),
      },
  };
  EXPECT_EQ(macro_info.declaredPorts(), expected_ports);

  // All-PG and all-internal-member buses are skipped without setting
  // hasBusPins() or forcing kBlackBox.
  sta::LibertyCell* pg_bus_inv = lib_.combinational("PG_BUS_INV", {"A"}, {"Y"});
  makeBus(pg_bus_inv, "pg2", "VDD", 1, 0, sta::PortDirection::power());
  const LibCellInfo pg_info(pg_bus_inv);
  EXPECT_FALSE(pg_info.hasBusPins());
  EXPECT_EQ(pg_info.kind(), LibCellKind::kCombinational);
  EXPECT_TRUE(pg_info.checkSupported().ok()) << pg_info.checkSupported();
  EXPECT_EQ(pg_info.declaredPorts().size(), 2u);

  sta::LibertyCell* int_bus = lib_.combinational("INT_MEM_BUS", {"A"}, {"Y"});
  sta::LibertyPort* iq_bus = makeBus(int_bus, "int_mem", "IQ", 1, 0);
  iq_bus->findLibertyBusBit(0)->setDirection(intDir());
  iq_bus->findLibertyBusBit(1)->setDirection(intDir());
  const LibCellInfo int_info(int_bus);
  EXPECT_FALSE(int_info.hasBusPins());
  EXPECT_EQ(int_info.kind(), LibCellKind::kCombinational);
  EXPECT_TRUE(int_info.checkSupported().ok());
}

TEST_F(LibCellTableTest, RejectsNegativeAndMixedDirectionBusPins)
{
  // Negative toIndex and negative fromIndex.
  for (const auto [cell_name, dcl_name, from, to] :
       std::vector<std::tuple<const char*, const char*, int, int>>{
           {"NEG_BUS", "neg_bus", 2, -1},
           {"NEG_FROM_BUS", "neg_from", -1, 2},
       }) {
    sta::LibertyCell* c = lib_.cell(cell_name);
    makeBus(c, dcl_name, "D", from, to, inDir());
    lib_.port(c, "Y", outDir());
    const LibCellInfo info(c);
    EXPECT_TRUE(info.hasBusPins());
    EXPECT_TRUE(info.hasUnsupportedBusPins());
    expectUnimplemented(info, "unsupported bus pins");
  }

  // Mixed input/output member directions.
  {
    sta::LibertyCell* mixed = lib_.cell("MIXED_BUS");
    sta::LibertyPort* p = makeBus(mixed, "mix2", "M", 1, 0);
    p->findLibertyBusBit(0)->setDirection(inDir());
    p->findLibertyBusBit(1)->setDirection(outDir());
    const LibCellInfo info(mixed);
    EXPECT_TRUE(info.hasBusPins());
    EXPECT_TRUE(info.hasUnsupportedBusPins());
    expectUnimplemented(info, "unsupported bus pins");
  }

  // Mixed tristate and plain-output member bits.
  {
    sta::LibertyCell* mixed_tri = lib_.cell("MIXED_TRI_BUS");
    sta::LibertyPort* en = lib_.port(mixed_tri, "EN", inDir());
    sta::LibertyPort* p = makeBus(mixed_tri, "mtri2", "Z", 1, 0, outDir());
    p->findLibertyBusBit(0)->setTristateEnable(portExpr(en));
    const LibCellInfo info(mixed_tri);
    EXPECT_TRUE(info.hasBusPins());
    EXPECT_TRUE(info.hasUnsupportedBusPins());
    expectUnimplemented(info, "unsupported bus pins");
  }

  // Unknown member direction.
  {
    sta::LibertyCell* unk = lib_.cell("UNK_BUS");
    sta::LibertyPort* p = makeBus(unk, "unk2", "U", 1, 0);
    p->findLibertyBusBit(0)->setDirection(inDir());
    p->findLibertyBusBit(1)->setDirection(sta::PortDirection::unknown());
    const LibCellInfo info(unk);
    EXPECT_TRUE(info.hasBusPins());
    EXPECT_TRUE(info.hasUnknownDirectionPins());
    expectUnimplemented(info, "pins without a direction");
  }

  // Bus with parent direction `internal` and a member bit overridden to a
  // signal direction must be rejected as mixed/unsupported rather than skipped.
  {
    sta::LibertyCell* int_mix
        = lib_.combinational("INT_OVERRIDE_BUS", {"A"}, {"Y"});
    sta::LibertyPort* p = makeBus(int_mix, "int_ov2", "B", 1, 0, intDir());
    p->findLibertyBusBit(0)->setDirection(inDir());
    const LibCellInfo info(int_mix);
    EXPECT_EQ(info.kind(), LibCellKind::kBlackBox);
    EXPECT_TRUE(info.hasBusPins());
    EXPECT_TRUE(info.hasUnsupportedBusPins());
    expectUnimplemented(info, "unsupported bus pins");
  }
}

TEST_F(LibCellTableTest, SupportsBundlePinsAndMbffAndTestCellState)
{
  // Bundle container lacking a direction attribute is skipped cleanly.
  sta::LibertyCell* bundle = lib_.cell("BUNDLE_AND");
  makeBundle(bundle, "D", {"D0", "D1"}, inDir());
  sta::LibertyPort* d0 = bundle->findLibertyPort("D0");
  sta::LibertyPort* d1 = bundle->findLibertyPort("D1");
  sta::LibertyPort* y = lib_.port(bundle, "Y", outDir());
  y->setFunction(sta::FuncExpr::makeAnd(portExpr(d0), portExpr(d1)));
  const LibCellInfo bundle_info(bundle);
  EXPECT_EQ(bundle_info.kind(), LibCellKind::kCombinational);
  EXPECT_FALSE(bundle_info.hasBusPins());
  EXPECT_FALSE(bundle_info.hasUnknownDirectionPins());
  EXPECT_FALSE(bundle_info.hasBidirectionalPins());
  ASSERT_EQ(bundle_info.numInputs(), 2);
  EXPECT_EQ(bundle_info.input(0), d0);
  EXPECT_EQ(bundle_info.input(1), d1);
  EXPECT_EQ(bundle_info.findInput("D"), -1);
  EXPECT_TRUE(bundle_info.checkSupported().ok())
      << bundle_info.checkSupported();
  const std::vector<LibCellPortDecl> ports = bundle_info.declaredPorts();
  ASSERT_EQ(ports.size(), 3u);
  EXPECT_EQ(ports[0].port, d0);
  EXPECT_EQ(ports[1].port, d1);
  EXPECT_EQ(ports[2].port, y);

  // Cell-level ff_bank MBFF with internal bus IQ/IQN -> unmodeled kRegister.
  sta::LibertyCell* mbff = lib_.cell("MBFF2");
  sta::LibertyPort* d_bundle
      = makeBundle(mbff, "D", {"D0", "D1"}, inDir(), inDir());
  sta::LibertyPort* ck = lib_.port(mbff, "CP", inDir());
  sta::LibertyPort* q_bundle
      = makeBundle(mbff, "Q", {"Q0", "Q1"}, outDir(), outDir());
  sta::LibertyPort* iq = makeBus(mbff, nullptr, "IQ", 1, 0, intDir());
  sta::LibertyPort* iqn = makeBus(mbff, nullptr, "IQN", 1, 0, intDir());
  addSeqGroup(mbff,
              true,
              portExpr(ck),
              portExpr(d_bundle),
              iq,
              iqn,
              nullptr,
              nullptr,
              sta::LogicValue::unknown,
              sta::LogicValue::unknown,
              2);
  q_bundle->setFunction(portExpr(iq));
  const LibCellInfo mbff_info(mbff);
  EXPECT_FALSE(mbff_info.hasBusPins());
  EXPECT_EQ(mbff_info.kind(), LibCellKind::kRegister);
  EXPECT_FALSE(mbff_info.isModeledRegister());
  EXPECT_TRUE(mbff_info.checkSupported().ok()) << mbff_info.checkSupported();
  ASSERT_EQ(mbff_info.numInputs(), 3);
  ASSERT_EQ(mbff_info.numOutputs(), 2);
  EXPECT_EQ(mbff_info.findInput("D0"), 0);
  EXPECT_EQ(mbff_info.findInput("D1"), 1);
  EXPECT_EQ(mbff_info.findInput("CP"), 2);
  EXPECT_EQ(mbff_info.findOutput("Q0"), 0);
  EXPECT_EQ(mbff_info.findOutput("Q1"), 1);
  EXPECT_EQ(mbff_info.declaredPorts().size(), 5u);

  // Bundle flop with state only in test_cell -> black box.
  sta::LibertyCell* mbff_tc = lib_.cell("MBFF2_SET_X1");
  makeBundle(mbff_tc, "D", {"D1", "D2"}, inDir(), inDir());
  lib_.port(mbff_tc, "CK", inDir());
  lib_.port(mbff_tc, "SN", inDir());
  makeBundle(mbff_tc, "Q", {"Q1", "Q2"}, outDir(), outDir());
  addTestCellFlop(mbff_tc, "D1", "Q1");
  const LibCellInfo tc_info(mbff_tc);
  ASSERT_EQ(tc_info.numInputs(), 4);
  EXPECT_EQ(tc_info.findInput("D1"), 0);
  EXPECT_EQ(tc_info.findInput("D2"), 1);
  EXPECT_EQ(tc_info.findInput("CK"), 2);
  EXPECT_EQ(tc_info.findInput("SN"), 3);
  ASSERT_EQ(tc_info.numOutputs(), 2);
  EXPECT_EQ(tc_info.findOutput("Q1"), 0);
  EXPECT_EQ(tc_info.findOutput("Q2"), 1);
  EXPECT_TRUE(tc_info.isSequential());
  EXPECT_FALSE(tc_info.hasBusPins());
  EXPECT_EQ(tc_info.kind(), LibCellKind::kBlackBox);
  EXPECT_TRUE(tc_info.checkSupported().ok()) << tc_info.checkSupported();

  // Scan flop with state only in test_cell -> black box.
  sta::LibertyCell* sdff
      = lib_.combinational("SDFF", {"D", "SI", "SE", "CK"}, {"Q"});
  addTestCellFlop(sdff, "D", "Q");
  const LibCellInfo sdff_info(sdff);
  EXPECT_TRUE(sdff_info.isSequential());
  EXPECT_EQ(sdff_info.kind(), LibCellKind::kBlackBox);
  EXPECT_EQ(sdff_info.numInputs(), 4);
  EXPECT_EQ(sdff_info.numOutputs(), 1);
  EXPECT_TRUE(sdff_info.checkSupported().ok()) << sdff_info.checkSupported();

  // Statetable clock gate whose output has no function still classifies as
  // kClockGate.
  sta::LibertyCell* icg = lib_.cell("CLKGATE_POSEDGE_X1");
  sta::LibertyPort* cp = lib_.port(icg, "CP", inDir());
  sta::LibertyPort* e = lib_.port(icg, "E", inDir());
  sta::LibertyPort* te = lib_.port(icg, "TE", inDir());
  sta::LibertyPort* q = lib_.port(icg, "Q", outDir());
  TestLiberty::statetable(icg, {cp, te, e}, {lib_.port(icg, "QD", intDir())});
  icg->setClockGateType(sta::ClockGateType::latch_posedge);
  const LibCellInfo icg_info(icg);
  EXPECT_EQ(icg_info.kind(), LibCellKind::kClockGate);
  EXPECT_TRUE(icg_info.isSequential());
  EXPECT_EQ(icg_info.numInputs(), 3);
  ASSERT_EQ(icg_info.numOutputs(), 1);
  EXPECT_EQ(icg_info.output(0), q);
  EXPECT_TRUE(icg_info.checkSupported().ok()) << icg_info.checkSupported();
}

TEST_F(LibCellTableTest, CollectsBidirectionalAndTristatePinsAsBlackBox)
{
  // Bidirectional scalar pin.
  sta::LibertyCell* pad = lib_.cell("PAD_IO");
  lib_.port(pad, "A", inDir());
  sta::LibertyPort* pad_pin
      = lib_.port(pad, "PAD", sta::PortDirection::bidirect());
  lib_.port(pad, "Y", outDir());
  const LibCellInfo pad_info(pad);
  EXPECT_EQ(pad_info.kind(), LibCellKind::kBlackBox);
  EXPECT_FALSE(pad_info.hasBusPins());
  EXPECT_TRUE(pad_info.hasBidirectionalPins());
  EXPECT_FALSE(pad_info.hasTristateOutputs());
  EXPECT_FALSE(pad_info.hasUnknownDirectionPins());
  EXPECT_EQ(pad_info.numInputs(), 1);
  EXPECT_EQ(pad_info.numOutputs(), 1);
  ASSERT_EQ(pad_info.numTriPins(), 1);
  EXPECT_EQ(pad_info.triPin(0),
            (LibTriPin{.port = pad_pin, .dir = TriPortDir::kInout}));
  EXPECT_EQ(pad_info.findInput("PAD"), -1);
  EXPECT_EQ(pad_info.findOutput("PAD"), -1);
  EXPECT_EQ(pad_info.findTriPin("PAD"), 0);
  EXPECT_EQ(pad_info.findTriPin(pad_pin), 0);
  EXPECT_EQ(pad_info.findTriPin("A"), -1);
  EXPECT_TRUE(pad_info.checkSupported().ok()) << pad_info.checkSupported();

  // Combinational tristate buffer (direction: tristate).
  sta::LibertyCell* tbuf = lib_.cell("TBUF");
  sta::LibertyPort* tbuf_a = lib_.port(tbuf, "A", inDir());
  sta::LibertyPort* tbuf_en = lib_.port(tbuf, "EN", inDir());
  sta::LibertyPort* tbuf_z
      = lib_.port(tbuf, "Z", sta::PortDirection::tristate());
  tbuf_z->setFunction(portExpr(tbuf_a));
  tbuf_z->setTristateEnable(portExpr(tbuf_en));
  const LibCellInfo tbuf_info(tbuf);
  EXPECT_EQ(tbuf_info.kind(), LibCellKind::kBlackBox);
  EXPECT_FALSE(tbuf_info.hasBusPins());
  EXPECT_FALSE(tbuf_info.hasBidirectionalPins());
  EXPECT_TRUE(tbuf_info.hasTristateOutputs());
  EXPECT_EQ(tbuf_info.numInputs(), 2);
  EXPECT_EQ(tbuf_info.numOutputs(), 0);
  ASSERT_EQ(tbuf_info.numTriPins(), 1);
  EXPECT_EQ(tbuf_info.triPin(0).port->name(), "Z");
  EXPECT_EQ(tbuf_info.triPin(0).dir, TriPortDir::kTristateOutput);
  EXPECT_EQ(tbuf_info.findOutput("Z"), -1);
  EXPECT_EQ(tbuf_info.findTriPin("Z"), 0);
  EXPECT_TRUE(tbuf_info.checkSupported().ok()) << tbuf_info.checkSupported();

  // Output pin with three_state enable.
  sta::LibertyCell* tinv = lib_.cell("TINV");
  sta::LibertyPort* tinv_a = lib_.port(tinv, "A", inDir());
  sta::LibertyPort* tinv_en = lib_.port(tinv, "EN", inDir());
  sta::LibertyPort* tinv_zn = lib_.port(tinv, "ZN", outDir());
  tinv_zn->setFunction(sta::FuncExpr::makeNot(portExpr(tinv_a)));
  tinv_zn->setTristateEnable(portExpr(tinv_en));
  const LibCellInfo tinv_info(tinv);
  EXPECT_EQ(tinv_info.kind(), LibCellKind::kBlackBox);
  EXPECT_TRUE(tinv_info.hasTristateOutputs());
  EXPECT_EQ(tinv_info.numOutputs(), 0);
  ASSERT_EQ(tinv_info.numTriPins(), 1);
  EXPECT_EQ(tinv_info.triPin(0),
            (LibTriPin{.port = tinv_zn, .dir = TriPortDir::kTristateOutput}));
  EXPECT_TRUE(tinv_info.checkSupported().ok()) << tinv_info.checkSupported();

  // Sequential tristate cell.
  const SeqParts tdff = makeSeqSkeleton("TDFF", sta::PortDirection::tristate());
  sta::LibertyPort* tdff_oe = lib_.port(tdff.cell, "OE", inDir());
  TestLiberty::flop(tdff.cell, true, tdff.iq, nullptr);
  tdff.q->setFunction(portExpr(tdff.iq));
  tdff.q->setTristateEnable(portExpr(tdff_oe));
  const LibCellInfo tdff_info(tdff.cell);
  EXPECT_EQ(tdff_info.kind(), LibCellKind::kBlackBox);
  EXPECT_TRUE(tdff_info.hasTristateOutputs());
  EXPECT_EQ(tdff_info.numOutputs(), 0);
  ASSERT_EQ(tdff_info.numTriPins(), 1);
  EXPECT_EQ(tdff_info.triPin(0),
            (LibTriPin{.port = tdff.q, .dir = TriPortDir::kTristateOutput}));
  EXPECT_TRUE(tdff_info.checkSupported().ok()) << tdff_info.checkSupported();

  // Bus triPins expand LSB-first and checksum distinguishes kInout vs
  // kTristateOutput.
  sta::LibertyCell* bus_io = lib_.cell("BUS_IO");
  makeBus(bus_io, "tri_bus2", "IO", 1, 0, sta::PortDirection::bidirect());
  const LibCellInfo bus_info(bus_io);
  EXPECT_EQ(bus_info.kind(), LibCellKind::kBlackBox);
  EXPECT_TRUE(bus_info.hasBusPins());
  EXPECT_TRUE(bus_info.hasBidirectionalPins());
  ASSERT_EQ(bus_info.numTriPins(), 2);
  EXPECT_EQ(bus_info.triPin(0).port->name(), "IO[0]");
  EXPECT_EQ(bus_info.triPin(0).dir, TriPortDir::kInout);
  EXPECT_EQ(bus_info.triPin(1).port->name(), "IO[1]");
  EXPECT_EQ(bus_info.triPin(1).dir, TriPortDir::kInout);
  EXPECT_GE(bus_info.memoryBytes(), 2 * sizeof(LibTriPin));

  sta::LibertyCell* c_inout = lib_.cell("TRI_DIR_SAME");
  lib_.port(c_inout, "P", sta::PortDirection::bidirect());
  TestLiberty lib2("test_lib2", "test2.lib");
  sta::LibertyCell* c_triout = lib2.cell("TRI_DIR_SAME");
  lib2.port(c_triout, "P", sta::PortDirection::tristate());
  EXPECT_NE(LibCellInfo(c_inout).checksum(), LibCellInfo(c_triout).checksum());
}

TEST_F(LibCellTableTest, RejectsPinsWithoutDirectionAndStillInternsThem)
{
  sta::LibertyCell* nodir = lib_.cell("NODIR");
  lib_.port(nodir, "A", inDir());
  lib_.port(nodir, "B", sta::PortDirection::unknown());
  lib_.port(nodir, "Y", outDir());
  const LibCellInfo nodir_info(nodir);
  EXPECT_FALSE(nodir_info.hasBusPins());
  EXPECT_FALSE(nodir_info.hasBidirectionalPins());
  EXPECT_TRUE(nodir_info.hasUnknownDirectionPins());
  EXPECT_EQ(nodir_info.numInputs(), 1);
  EXPECT_EQ(nodir_info.findInput("B"), -1);
  expectUnimplemented(nodir_info, "pins without a direction");

  LibCellTable table;
  table.setMode(TableMode::kExclusiveWrite);
  const LibCellId id = table.intern(nodir);
  ASSERT_TRUE(id.isValid());
  EXPECT_EQ(table.info(id).checkSupported().code(),
            absl::StatusCode::kUnimplemented);
}

TEST_F(LibCellTableTest, RegisterOutputsReadOnlyTheState)
{
  // Non-state internal node in Q function -> black box.
  const SeqParts other = makeSeqSkeleton("DFF_OTHER_NODE");
  sta::LibertyPort* other_x = lib_.port(other.cell, "X", intDir());
  TestLiberty::flop(other.cell, true, other.iq, nullptr);
  other.q->setFunction(
      sta::FuncExpr::makeAnd(portExpr(other.iq), portExpr(other_x)));
  EXPECT_EQ(LibCellInfo(other.cell).kind(), LibCellKind::kBlackBox);

  // Constant secondary output alongside state Q -> black box.
  const SeqParts constant = makeSeqSkeleton("DFF_TIE");
  sta::LibertyPort* lo = lib_.port(constant.cell, "LO", outDir());
  TestLiberty::flop(constant.cell, true, constant.iq, nullptr);
  constant.q->setFunction(portExpr(constant.iq));
  lo->setFunction(sta::FuncExpr::makeZero());
  EXPECT_EQ(LibCellInfo(constant.cell).kind(), LibCellKind::kBlackBox);

  // Sequential output without function -> black box.
  const SeqParts no_fn = makeSeqSkeleton("DFF_NO_OUT_FN");
  TestLiberty::flop(no_fn.cell, true, no_fn.iq, nullptr);
  EXPECT_EQ(LibCellInfo(no_fn.cell).kind(), LibCellKind::kBlackBox);
}

TEST_F(LibCellTableTest, DetectsPowerSensitiveCells)
{
  struct ExpectedLayout
  {
    sta::LibertyCell* cell;
    std::vector<sta::LibertyPort*> inputs;
    std::vector<sta::LibertyPort*> outputs;
    std::vector<LibTriPin> tri_pins;
    LibCellKind kind;
    bool b0;
    bool b1;
    bool b2;
    bool b3;
  };
  static_assert(sizeof(LibCellInfo) == sizeof(ExpectedLayout));

  // Ordinary cell with primary power/ground rails is not power-sensitive.
  sta::LibertyCell* plain = lib_.combinational("PLAIN_BUF", {"A"}, {"Y"});
  lib_.port(plain, "VDD", sta::PortDirection::power())
      ->setPwrGndType(sta::PwrGndType::primary_power);
  lib_.port(plain, "VSS", sta::PortDirection::ground())
      ->setPwrGndType(sta::PwrGndType::primary_ground);
  const LibCellInfo plain_info(plain);
  EXPECT_FALSE(plain_info.isPowerSensitive());
  EXPECT_FALSE(plain_info.isModeledRegister());

  // Same name, kind, and ports: checksum() does not depend on power flags.
  TestLiberty other_lib{"other_lib", "other.lib"};
  sta::LibertyCell* same_aon
      = other_lib.combinational("PLAIN_BUF", {"A"}, {"Y"});
  same_aon->setAlwaysOn(true);
  const LibCellInfo same_aon_info(same_aon);
  EXPECT_TRUE(same_aon_info.isPowerSensitive());
  EXPECT_EQ(same_aon_info.checksum(), plain_info.checksum());

  auto checkComb = [&](const char* name,
                       std::initializer_list<std::string_view> ins,
                       std::initializer_list<std::string_view> outs,
                       bool expected,
                       auto&& mutate) {
    sta::LibertyCell* c = lib_.combinational(name, ins, outs);
    mutate(c);
    const LibCellInfo info(c);
    EXPECT_EQ(info.isPowerSensitive(), expected) << name;
    return info.kind();
  };

  checkComb("ISO_BUF", {"A"}, {"Y"}, true, [](sta::LibertyCell* c) {
    c->setIsIsolationCell(true);
  });
  checkComb("LVL_BUF", {"A"}, {"Y"}, true, [](sta::LibertyCell* c) {
    c->setIsLevelShifter(true);
  });
  checkComb("ISO_DATA", {"A", "EN"}, {"Y"}, true, [](sta::LibertyCell* c) {
    c->findLibertyPort("A")->setIsolationCellData(true);
  });
  checkComb("ISO_EN", {"A", "EN"}, {"Y"}, true, [](sta::LibertyCell* c) {
    c->findLibertyPort("EN")->setIsolationCellEnable(true);
  });
  checkComb("LVL_DATA", {"A"}, {"Y"}, true, [](sta::LibertyCell* c) {
    c->findLibertyPort("A")->setLevelShifterData(true);
  });
  checkComb("PSW", {"SLEEP"}, {"VDDOUT"}, true, [](sta::LibertyCell* c) {
    c->findLibertyPort("VDDOUT")->setIsSwitch(true);
  });
  checkComb("BKPWR_BUF", {"A"}, {"Y"}, true, [&](sta::LibertyCell* c) {
    lib_.port(c, "VPB", sta::PortDirection::power())
        ->setPwrGndType(sta::PwrGndType::backup_power);
  });
  checkComb("BKGND_BUF", {"A"}, {"Y"}, true, [&](sta::LibertyCell* c) {
    lib_.port(c, "VNB", sta::PortDirection::ground())
        ->setPwrGndType(sta::PwrGndType::backup_ground);
  });
  checkComb("WELL_BUF", {"A"}, {"Y"}, false, [&](sta::LibertyCell* c) {
    lib_.port(c, "VPB", sta::PortDirection::power())
        ->setPwrGndType(sta::PwrGndType::nwell);
    lib_.port(c, "VNB", sta::PortDirection::ground())
        ->setPwrGndType(sta::PwrGndType::pwell);
  });
  checkComb(
      "HEADER_COARSE", {"SLEEP"}, {"SLEEP_OUT"}, true, [](sta::LibertyCell* c) {
        c->setSwitchCellType(sta::SwitchCellType::coarse_grain);
      });
  checkComb(
      "HEADER_FINE", {"SLEEP"}, {"SLEEP_OUT"}, false, [](sta::LibertyCell* c) {
        c->setSwitchCellType(sta::SwitchCellType::fine_grain);
      });
  const LibCellKind sw_pin_kind
      = checkComb("HEADER_SW_PIN",
                  {"SLEEP"},
                  {"SLEEP_OUT"},
                  true,
                  [&](sta::LibertyCell* c) {
                    lib_.port(c, "VVDD", intDir())->setIsSwitch(true);
                  });
  EXPECT_EQ(sw_pin_kind, LibCellKind::kCombinational);
  checkComb(
      "HEADER_VVDD", {"SLEEP"}, {"SLEEP_OUT"}, true, [&](sta::LibertyCell* c) {
        lib_.port(c, "VVDD", sta::PortDirection::power())
            ->setPwrGndType(sta::PwrGndType::internal_power);
      });
  checkComb(
      "FOOTER_VVSS", {"SLEEP"}, {"SLEEP_OUT"}, true, [&](sta::LibertyCell* c) {
        lib_.port(c, "VVSS", sta::PortDirection::ground())
            ->setPwrGndType(sta::PwrGndType::internal_ground);
      });

  // Port-level flag on an expanded bus bit member.
  sta::LibertyCell* bus_iso = lib_.cell("BUS_ISO");
  sta::LibertyPort* bus_in = makeBus(bus_iso, "bus2_pwr", "A", 1, 0, inDir());
  sta::LibertyPortMemberIterator members(bus_in);
  ASSERT_TRUE(members.hasNext());
  members.next()->setIsolationCellData(true);
  lib_.port(bus_iso, "Y", outDir());
  EXPECT_TRUE(LibCellInfo(bus_iso).isPowerSensitive());
}

TEST_F(LibCellTableTest, ClassifiesModeledAndUnmodeledRegisters)
{
  auto expectReg = [](sta::LibertyCell* cell, bool modeled) {
    const LibCellInfo info(cell);
    EXPECT_EQ(info.kind(), LibCellKind::kRegister) << cell->name();
    EXPECT_EQ(info.isModeledRegister(), modeled) << cell->name();
    return info.isPowerSensitive();
  };

  // Ordinary flip-flop: modeled.
  {
    const SeqParts p = makeSeqSkeleton("DFF_PLAIN");
    addSeqGroup(p.cell, true, portExpr(p.ck), portExpr(p.d), p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, true);
  }
  // No next_state (TestLiberty::dff) vs full async set/reset (dffrs).
  expectReg(lib_.dff("DFF_NO_NEXT"), false);
  expectReg(
      lib_.dffrs("DFFRS_PLAIN", sta::LogicValue::zero, sta::LogicValue::one),
      true);

  // Scan flop with scan mux in next_state: modeled.
  {
    const SeqParts p = makeSeqSkeleton("SDFF_PLAIN");
    sta::LibertyPort* si = lib_.port(p.cell, "SI", inDir());
    sta::LibertyPort* se = lib_.port(p.cell, "SE", inDir());
    sta::FuncExpr* mux = sta::FuncExpr::makeOr(
        sta::FuncExpr::makeAnd(portExpr(se), portExpr(si)),
        sta::FuncExpr::makeAnd(sta::FuncExpr::makeNot(portExpr(se)),
                               portExpr(p.d)));
    addSeqGroup(p.cell, true, portExpr(p.ck), mux, p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, true);
  }

  // 1-FF retention flop with unmodeled SAVE/NRESTORE inputs: not modeled.
  {
    const SeqParts p = makeSeqSkeleton("RET_DFF_1");
    lib_.port(p.cell, "SAVE", inDir());
    lib_.port(p.cell, "NRESTORE", inDir());
    addSeqGroup(p.cell, true, portExpr(p.ck), portExpr(p.d), p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }

  // 2-sequential-group retention cell (balloon latch + main FF): not modeled.
  {
    const SeqParts p = makeSeqSkeleton("RET_DFF_2");
    sta::LibertyPort* save = lib_.port(p.cell, "SAVE", inDir());
    sta::LibertyPort* nrestore = lib_.port(p.cell, "NRESTORE", inDir());
    sta::LibertyPort* ret = lib_.port(p.cell, "RET", intDir());
    addSeqGroup(p.cell, false, portExpr(save), portExpr(p.iq), ret);
    addSeqGroup(
        p.cell,
        true,
        portExpr(p.ck),
        portExpr(p.d),
        p.iq,
        nullptr,
        sta::FuncExpr::makeAnd(sta::FuncExpr::makeNot(portExpr(nrestore)),
                               sta::FuncExpr::makeNot(portExpr(ret))),
        sta::FuncExpr::makeAnd(sta::FuncExpr::makeNot(portExpr(nrestore)),
                               portExpr(ret)),
        sta::LogicValue::zero,
        sta::LogicValue::zero);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }

  // Power-sensitive isolation latch: modeled kRegister, flagged powerSensitive.
  {
    const SeqParts p = makeSeqSkeleton("ISO_LATCH", outDir(), "D", "SLEEP_B");
    p.ck->setIsolationCellEnable(true);
    addSeqGroup(p.cell, false, portExpr(p.ck), portExpr(p.d), p.iq);
    p.q->setFunction(portExpr(p.iq));
    EXPECT_TRUE(expectReg(p.cell, true));
  }

  // 1-bit bus-pin register: bus pins force kBlackBox (not modeled).
  {
    const SeqParts p = makeSeqSkeleton("BUS_DFF", outDir(), nullptr, "CK");
    sta::LibertyPort* bus_d = makeBus(p.cell, "bus1_reg", "D", 0, 0, inDir());
    sta::LibertyPortMemberIterator d_members(bus_d);
    ASSERT_TRUE(d_members.hasNext());
    addSeqGroup(p.cell, true, portExpr(p.ck), portExpr(d_members.next()), p.iq);
    p.q->setFunction(portExpr(p.iq));
    const LibCellInfo info(p.cell);
    EXPECT_EQ(info.kind(), LibCellKind::kBlackBox);
    EXPECT_TRUE(info.hasBusPins());
    EXPECT_FALSE(info.isModeledRegister());
    EXPECT_TRUE(info.checkSupported().ok()) << info.checkSupported();
  }

  // Missing primary state variable (output == nullptr): not modeled.
  {
    const SeqParts p
        = makeSeqSkeleton("IQN_ONLY_DFF", outDir(), "D", "CK", "QN");
    addSeqGroup(p.cell, true, portExpr(p.ck), portExpr(p.d), nullptr, p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }

  // Tristate-direction output (no three_state expr): kBlackBox, not modeled.
  {
    const SeqParts p
        = makeSeqSkeleton("TRI_DIR_DFF", sta::PortDirection::tristate());
    addSeqGroup(p.cell, true, portExpr(p.ck), portExpr(p.d), p.iq);
    p.q->setFunction(portExpr(p.iq));
    const LibCellInfo info(p.cell);
    EXPECT_EQ(info.kind(), LibCellKind::kBlackBox);
    EXPECT_TRUE(info.hasTristateOutputs());
    EXPECT_FALSE(info.isModeledRegister());
  }

  // Pulse latch: kRegister, not modeled.
  {
    const SeqParts p = makeSeqSkeleton("PULSE_LATCH");
    p.ck->setPulseClk(sta::RiseFall::rise(), sta::RiseFall::rise());
    addSeqGroup(p.cell, false, portExpr(p.ck), portExpr(p.d), p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }

  // Toggle flop (next_state = T ^ IQ): modeled.
  {
    const SeqParts p = makeSeqSkeleton("TFF", outDir(), "T", "CK");
    addSeqGroup(p.cell,
                true,
                portExpr(p.ck),
                sta::FuncExpr::makeXor(portExpr(p.d), portExpr(p.iq)),
                p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, true);
  }

  // Self-clearing flop (clear = RN & IQ): not modeled.
  {
    const SeqParts p = makeSeqSkeleton("SELF_CLEAR_DFF");
    sta::LibertyPort* rn = lib_.port(p.cell, "RN", inDir());
    addSeqGroup(p.cell,
                true,
                portExpr(p.ck),
                portExpr(p.d),
                p.iq,
                nullptr,
                sta::FuncExpr::makeAnd(portExpr(rn), portExpr(p.iq)));
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }

  // Latch missing clock expression (clock == nullptr): not modeled.
  {
    const SeqParts p = makeSeqSkeleton("NO_CLK_LATCH", outDir(), "D", nullptr);
    addSeqGroup(p.cell, false, nullptr, portExpr(p.d), p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }

  // Self-presetting flop reading IQN in preset: not modeled.
  {
    const SeqParts p = makeSeqSkeleton("SELF_PRESET_DFF");
    sta::LibertyPort* sn = lib_.port(p.cell, "SN", inDir());
    sta::LibertyPort* iqn = lib_.port(p.cell, "IQN", intDir());
    addSeqGroup(p.cell,
                true,
                portExpr(p.ck),
                portExpr(p.d),
                p.iq,
                iqn,
                nullptr,
                sta::FuncExpr::makeAnd(portExpr(sn), portExpr(iqn)));
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }

  // next_state reading a non-state internal pin: not modeled.
  {
    const SeqParts p = makeSeqSkeleton("BAD_NEXT_DFF");
    sta::LibertyPort* extra = lib_.port(p.cell, "EXTRA", intDir());
    addSeqGroup(p.cell,
                true,
                portExpr(p.ck),
                sta::FuncExpr::makeAnd(portExpr(p.d), portExpr(extra)),
                p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }

  // Unknown-direction pin on a flop: kRegister, not modeled.
  {
    const SeqParts p = makeSeqSkeleton("UNK_PIN_DFF");
    lib_.port(p.cell, "ANA", sta::PortDirection::unknown());
    addSeqGroup(p.cell, true, portExpr(p.ck), portExpr(p.d), p.iq);
    p.q->setFunction(portExpr(p.iq));
    expectReg(p.cell, false);
  }
}

TEST_F(LibCellTableTest, KindNamesReadOnlyInternAndChecksums)
{
  EXPECT_EQ(libCellKindName(LibCellKind::kCombinational), "combinational");
  EXPECT_EQ(libCellKindName(LibCellKind::kClockGate), "clock_gate");
  EXPECT_EQ(libCellKindName(LibCellKind::kRegister), "register");
  EXPECT_EQ(libCellKindName(LibCellKind::kBlackBox), "black_box");
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
  EXPECT_EQ(libCellKindName(static_cast<LibCellKind>(99)), "?");

  sta::LibertyCell* or_xor = lib_.cell("OR_XOR");
  sta::LibertyPort* ox_a = lib_.port(or_xor, "A", inDir());
  sta::LibertyPort* ox_b = lib_.port(or_xor, "B", inDir());
  sta::LibertyPort* ox_y1 = lib_.port(or_xor, "Y1", outDir());
  sta::LibertyPort* ox_y2 = lib_.port(or_xor, "Y2", outDir());
  ox_y1->setFunction(sta::FuncExpr::makeOr(portExpr(ox_a), portExpr(ox_b)));
  ox_y2->setFunction(sta::FuncExpr::makeXor(portExpr(ox_a), portExpr(ox_b)));
  const LibCellInfo ox_info(or_xor);
  EXPECT_EQ(ox_info.kind(), LibCellKind::kCombinational);
  EXPECT_EQ(ox_info.findInput(ox_b), 1);
  EXPECT_EQ(ox_info.findOutput(ox_y2), 1);
  EXPECT_EQ(ox_info.findTriPin(ox_a), -1);

  LibCellTable table;
  EXPECT_EQ(table.checksum(LibCellId::invalid()), uint64_t{0});
  table.setMode(TableMode::kExclusiveWrite);
  const LibCellId id = table.intern(or_xor);
  table.setMode(TableMode::kReadOnly);
  EXPECT_EQ(table.intern(or_xor), id);
  EXPECT_EQ(table.checksum(id), ox_info.checksum());
  EXPECT_NE(table.checksum(id), uint64_t{0});

  sta::LibertyCell* other_name
      = lib_.combinational("OR_XOR_2", {"A", "B"}, {"Y1", "Y2"});
  EXPECT_NE(LibCellInfo(other_name).checksum(), ox_info.checksum());
  TestLiberty lib2("test_lib2", "test2.lib");
  sta::LibertyCell* diff_in
      = lib2.combinational("OR_XOR", {"A", "C"}, {"Y1", "Y2"});
  EXPECT_NE(LibCellInfo(diff_in).checksum(), ox_info.checksum());
}

}  // namespace
}  // namespace syn::test

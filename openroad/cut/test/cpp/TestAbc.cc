// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <string.h>  // NOLINT(modernize-deprecated-headers,misc-include-cleaner): for strdup()

#include <array>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/abc/abc.h"
#include "base/main/abcapis.h"
#include "cut/abc_library_factory.h"
#include "cut/logic_cut.h"
#include "cut/logic_extractor.h"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbReadVerilog.hh"
#include "db_sta/dbSta.hh"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "map/mio/mio.h"
#include "map/scl/sclLib.h"
#include "misc/vec/vecPtr.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/lefin.h"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "sta/SdcClass.hh"
#include "sta/Sta.hh"
#include "sta/Units.hh"
#include "sta/VerilogReader.hh"
#include "tst/fixture.h"
#include "utl/deleter.h"
#include "utl/unique_name.h"

// Without explicit main the main from ABC is picked over gtest's one
int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

// Headers have duplicate declarations so we include
// a forward one to get at this function without angering
// gcc.
namespace abc {
void* Abc_FrameReadLibGen();
}

namespace cut {
namespace {

using cut::AbcLibrary;
using cut::AbcLibraryFactory;
using cut::LogicCut;
using cut::LogicExtractorFactory;
using ::testing::Contains;

std::once_flag init_abc_flag;

constexpr const char* kPrefix = "_main/openroad/cut/test/";

std::string testPath(const char* path)
{
  return std::string(kPrefix) + path;
}

class AbcTest : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    std::call_once(init_abc_flag, [] { abc::Abc_Start(); });
    library_ = readLiberty(testPath("Nangate45/Nangate45_typ.lib"));

    odb::dbTech* tech
        = loadTechLef("nangate45", testPath("Nangate45/Nangate45_tech.lef"));
    loadLibaryLef(
        tech, "nangate45", testPath("Nangate45/Nangate45_stdcell.lef"));

    sta::Units* units = library_->units();
    power_unit_ = units->powerUnit();
  }

  void CreateClock(const std::string& clk_net_name,
                   const std::string& sta_clk_name,
                   double period_ns)
  {
    sta::dbNetwork* network = sta_->getDbNetwork();

    sta::Cell* top_cell = network->cell(network->topInstance());
    sta::Port* clk_port = network->findPort(top_cell, clk_net_name);
    sta::Pin* clk_pin = network->findPin(network->topInstance(), clk_port);

    sta::PinSet pinset(network);
    pinset.insert(clk_pin);

    double period = sta_->units()->timeUnit()->userToSta(period_ns);
    sta::FloatSeq waveform;
    waveform.push_back(0);
    waveform.push_back(period / 2.0);

    sta_->makeClock(sta_clk_name,
                    pinset,
                    /*add_to_pins=*/false,
                    /*period=*/period,
                    waveform,
                    /*comment=*/"",
                    /*mode=*/sta_->cmdMode());
  }

  void LoadVerilog(const std::string& file_name,
                   const std::string& top = "top",
                   const bool hierarchy = false)
  {
    // Assumes module name is "top" and clock name is "clk"
    ord::dbVerilogNetwork verilog_network(sta_.get());

    sta::VerilogReader verilog_reader(&verilog_network);
    verilog_reader.read(getFilePath(file_name));

    ord::dbLinkDesign(
        top.c_str(), &verilog_network, db_.get(), &logger_, hierarchy);
    if (hierarchy) {
      sta_->getDbNetwork()->setHierarchy();
    }

    sta_->postReadDb(db_.get());

    CreateClock("clk", "core_clock", 0.5);

    sta_->ensureGraph();
    sta_->ensureLevelized();
  }
  std::map<std::string, int> AbcLogicNetworkNameToPrimaryOutputIds(
      abc::Abc_Ntk_t* network)
  {
    std::map<std::string, int> primary_output_name_to_index;
    for (int i = 0; i < abc::Abc_NtkPoNum(network); i++) {
      abc::Abc_Obj_t* po = abc::Abc_NtkPo(network, i);
      std::string po_name = abc::Abc_ObjName(po);
      primary_output_name_to_index[po_name] = i;
    }

    return primary_output_name_to_index;
  }

  sta::Unit* power_unit_;
  sta::LibertyLibrary* library_;
};

class AbcTestSky130 : public AbcTest
{
 protected:
  void SetUp() override
  {
    std::call_once(init_abc_flag, [] { abc::Abc_Start(); });

    library_
        = readLiberty(testPath("sky130/sky130_fd_sc_hd__ss_n40C_1v40.lib"));

    odb::dbTech* tech = loadTechLef("sky130", testPath("sky130/sky130hd.tlef"));
    odb::dbLib* lib = loadLibaryLef(
        tech, "sky130", testPath("sky130/sky130hd_std_cell.lef"));

    sta_->postReadLef(tech, lib);

    sta::Units* units = library_->units();
    power_unit_ = units->powerUnit();
  }
};

class AbcTestAsap7 : public AbcTest
{
 protected:
  void SetUp() override
  {
    std::call_once(init_abc_flag, [] { abc::Abc_Start(); });

    std::array<const char*, 5> liberty_paths = {
        "asap7/asap7sc7p5t_AO_RVT_FF_nldm_211120.lib.gz",
        "asap7/asap7sc7p5t_INVBUF_RVT_FF_nldm_220122.lib.gz",
        "asap7/asap7sc7p5t_OA_RVT_FF_nldm_211120.lib.gz",
        "asap7/asap7sc7p5t_SEQ_RVT_FF_nldm_220123.lib",
        "asap7/asap7sc7p5t_SIMPLE_RVT_FF_nldm_211120.lib.gz",
    };

    for (const char* liberty_path : liberty_paths) {
      library_ = readLiberty(testPath(liberty_path));
    }

    odb::dbTech* tech
        = loadTechLef("asap7", testPath("asap7/asap7_tech_1x_201209.lef"));
    odb::dbLib* lib = loadLibaryLef(
        tech, "asap7", testPath("asap7/asap7sc7p5t_28_R_1x_220121a.lef"));

    sta_->postReadLef(tech, lib);

    sta::Units* units = library_->units();
    power_unit_ = units->powerUnit();
  }
};

TEST_F(AbcTest, CellPropertiesMatchOpenSta)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  for (int i = 0; i < Vec_PtrSize(&abc_library.abc_library()->vCells); i++) {
    abc::SC_Cell* abc_cell = static_cast<abc::SC_Cell*>(
        abc::Vec_PtrEntry(&abc_library.abc_library()->vCells, i));
    sta::LibertyCell* sta_cell = library_->findLibertyCell(abc_cell->pName);
    EXPECT_NE(nullptr, sta_cell);
    // Expect area matches
    EXPECT_FLOAT_EQ(abc_cell->area, sta_cell->area());

    float leakage_power = -1;
    bool exists;
    sta_cell->leakagePower(leakage_power, exists);
    if (exists) {
      EXPECT_FLOAT_EQ(abc_cell->leakage, power_unit_->staToUser(leakage_power));
    }
  }
}

TEST_F(AbcTest, DoesNotContainPhysicalCells)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  std::set<std::string> abc_cells;
  using ::testing::Contains;
  using ::testing::Not;

  for (int i = 0; i < Vec_PtrSize(&abc_library.abc_library()->vCells); i++) {
    abc::SC_Cell* abc_cell = static_cast<abc::SC_Cell*>(
        abc::Vec_PtrEntry(&abc_library.abc_library()->vCells, i));
    abc_cells.emplace(abc_cell->pName);
  }

  EXPECT_THAT(abc_cells, Not(Contains("ANTENNA_X1")));
  EXPECT_THAT(abc_cells, Not(Contains("FILLCELL_X1")));
}

TEST_F(AbcTestAsap7, ImportsWithoutErrors)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  EXPECT_NO_THROW(factory.Build());
}

TEST_F(AbcTest, DoesNotContainSequentialCells)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  std::set<std::string> abc_cells;
  using ::testing::Contains;
  using ::testing::Not;

  for (int i = 0; i < Vec_PtrSize(&abc_library.abc_library()->vCells); i++) {
    abc::SC_Cell* abc_cell = static_cast<abc::SC_Cell*>(
        abc::Vec_PtrEntry(&abc_library.abc_library()->vCells, i));
    abc_cells.emplace(abc_cell->pName);
  }

  EXPECT_THAT(abc_cells, Not(Contains("DFFRS_X2")));
}

TEST_F(AbcTest, ContainsLogicCells)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  std::set<std::string> abc_cells;
  using ::testing::Contains;
  using ::testing::Not;

  for (int i = 0; i < Vec_PtrSize(&abc_library.abc_library()->vCells); i++) {
    abc::SC_Cell* abc_cell = static_cast<abc::SC_Cell*>(
        abc::Vec_PtrEntry(&abc_library.abc_library()->vCells, i));
    abc_cells.emplace(abc_cell->pName);
  }

  EXPECT_THAT(abc_cells, Contains("AND2_X1"));
  EXPECT_THAT(abc_cells, Contains("AND2_X2"));
  EXPECT_THAT(abc_cells, Contains("AND2_X4"));
  EXPECT_THAT(abc_cells, Contains("AOI21_X1"));
}

// Create standard cell library from dbsta. Then create an
// abc network with a single and gate, and make sure that it
// simulates correctly.
TEST_F(AbcTest, TestLibraryInstallation)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  // When you set these params to zero they are essentially turned off.
  abc::Abc_SclInstallGenlib(abc_library.abc_library(),
                            /*Slew=*/0,
                            /*Gain=*/0,
                            /*fUseAll=*/0,
                            /*nGatesMin=*/0);
  abc::Mio_LibraryTransferCellIds();
  abc::Mio_Library_t* lib
      = static_cast<abc::Mio_Library_t*>(abc::Abc_FrameReadLibGen());

  std::map<std::string, abc::Mio_Gate_t*> gates;
  abc::Mio_Gate_t* gate = abc::Mio_LibraryReadGates(lib);
  while (gate) {
    gates[abc::Mio_GateReadName(gate)] = gate;
    gate = abc::Mio_GateReadNext(gate);
  }

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> network(
      abc::Abc_NtkAlloc(abc::Abc_NtkType_t::ABC_NTK_NETLIST,
                        abc::Abc_NtkFunc_t::ABC_FUNC_MAP,
                        /*fUseMemMan=*/1),
      &abc::Abc_NtkDelete);
  abc::Abc_NtkSetName(network.get(), strdup("test_module"));

  abc::Abc_Obj_t* input_1 = abc::Abc_NtkCreatePi(network.get());
  abc::Abc_Obj_t* input_1_net = abc::Abc_NtkCreateNet(network.get());
  abc::Abc_Obj_t* input_2 = abc::Abc_NtkCreatePi(network.get());
  abc::Abc_Obj_t* input_2_net = abc::Abc_NtkCreateNet(network.get());
  abc::Abc_Obj_t* output = abc::Abc_NtkCreatePo(network.get());
  abc::Abc_Obj_t* output_net = abc::Abc_NtkCreateNet(network.get());
  abc::Abc_Obj_t* and_gate = abc::Abc_NtkCreateNode(network.get());

  abc::Abc_ObjSetData(and_gate, gates["AND2_X1"]);

  abc::Abc_ObjAddFanin(input_1_net, input_1);
  abc::Abc_ObjAddFanin(input_2_net, input_2);

  // Gate order is technically dependent on the order in which the port
  // appears in the Mio_Gate_t struct. In practice you should go a build
  // a port_name -> index map type thing to make sure the right ports
  // are connected.
  abc::Abc_ObjAddFanin(and_gate, input_1_net);  // A
  abc::Abc_ObjAddFanin(and_gate, input_2_net);  // B

  std::string output_name = "out";
  abc::Abc_ObjAssignName(output_net, output_name.data(), /*pSuffix=*/nullptr);
  abc::Abc_ObjAddFanin(output_net, and_gate);

  abc::Abc_ObjAddFanin(output, output_net);

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> logic_network(
      abc::Abc_NtkToLogic(network.get()), &abc::Abc_NtkDelete);

  std::array<int, 2> input_vector = {1, 1};
  utl::UniquePtrWithDeleter<int> output_vector(
      abc::Abc_NtkVerifySimulatePattern(logic_network.get(),
                                        input_vector.data()),
      &free);

  EXPECT_EQ(output_vector.get()[0], 1);  // Expect that 1 & 1 == 1
}

TEST_F(AbcTest, ExtractsAndGateCorrectly)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("simple_and_gate_extract.v"));

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "output_flop/D") {
      flop_input_vertex = vertex;
    }
  }
  EXPECT_NE(flop_input_vertex, nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  LogicCut cut = logic_extractor.BuildLogicCut(abc_library);

  EXPECT_EQ(cut.cut_instances().size(), 1);
  EXPECT_EQ(std::string(network->name(*cut.cut_instances().begin())), "_403_");
}

TEST_F(AbcTest, ExtractsCutWithCombinationalEndpointCorrectly)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();
  sta::dbNetwork* network = sta_->getDbNetwork();

  LoadVerilog(testPath("combinational_endpoint.v"));
  CreateClock("clk2", "clock2", 0.5);
  sta_->setDataCheck(network->findPin("and_gate/ZN"),
                     sta::RiseFallBoth::riseFall(),
                     network->findPin("or_gate/A1"),
                     sta::RiseFallBoth::riseFall(),
                     nullptr,
                     sta::MinMaxAll::max(),
                     0.1e-9,
                     sta_->cmdSdc());
  sta_->setDataCheck(network->findPin("d"),
                     sta::RiseFallBoth::riseFall(),
                     network->findPin("or_gate2/A1"),
                     sta::RiseFallBoth::riseFall(),
                     nullptr,
                     sta::MinMaxAll::max(),
                     0.1e-9,
                     sta_->cmdSdc());
  sta_->searchPreamble();
  sta_->ensureClkNetwork(sta_->cmdMode());

  LogicExtractorFactory extractor(sta_.get(), &logger_);
  for (auto vtx : sta_->endpoints()) {
    extractor.AppendEndpoint(vtx);
  }
  LogicCut cut = extractor.BuildLogicCut(abc_library);

  std::set<std::string> instances;
  for (const sta::Instance* inst : cut.cut_instances()) {
    instances.insert(network->name(inst));
  }
  EXPECT_EQ(instances,
            (std::set<std::string>{"gated_clk2_buf",
                                   "gated_clk3_buf",
                                   "and_gate",
                                   "const0_gate",
                                   "or_gate2_buf"}));
  std::set<std::string> inputs;
  for (sta::Net* net : cut.primary_inputs()) {
    inputs.insert(network->name(net));
  }
  EXPECT_EQ(
      inputs,
      (std::set<std::string>{"gated_clk2", "gated_clk3", "d", "d2", "w3"}));
  std::set<std::string> outputs;
  for (sta::Net* net : cut.primary_outputs()) {
    outputs.insert(network->name(net));
  }
  EXPECT_EQ(outputs,
            (std::set<std::string>{"gclk2", "gclk3", "w", "const0", "w4"}));
}

TEST_F(AbcTest, ExtractsEmptyCutSetCorrectly)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("empty_cut_set.v"));

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "output_flop/D") {
      flop_input_vertex = vertex;
    }
  }
  EXPECT_NE(flop_input_vertex, nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  LogicCut cut = logic_extractor.BuildLogicCut(abc_library);

  EXPECT_TRUE(cut.IsEmpty());
}

TEST_F(AbcTest, ExtractSideOutputsCorrectly)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("side_outputs_extract.v"));

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "output_flop/D") {
      flop_input_vertex = vertex;
    }
  }
  EXPECT_NE(flop_input_vertex, nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  LogicCut cut = logic_extractor.BuildLogicCut(abc_library);

  std::unordered_set<std::string> primary_output_names;
  for (sta::Net* net : cut.primary_outputs()) {
    primary_output_names.insert(network->name(net));
  }

  // Since a single net feeds both of these outputs should expect just 1 output
  EXPECT_EQ(cut.primary_outputs().size(), 1);
  EXPECT_THAT(primary_output_names, Contains("flop_net"));
}

TEST_F(AbcTest, BuildAbcMappedNetworkFromLogicCut)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("side_outputs_extract_logic_depth.v"));

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "output_flop/D") {
      flop_input_vertex = vertex;
    }
  }
  EXPECT_NE(flop_input_vertex, nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  LogicCut cut = logic_extractor.BuildLogicCut(abc_library);

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> abc_network
      = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);

  abc::Abc_NtkSetName(abc_network.get(), strdup("temp_network_name"));

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> logic_network(
      abc::Abc_NtkToLogic(abc_network.get()), &abc::Abc_NtkDelete);

  // Build map of primary output names to primary output indicies in ABC
  std::map<std::string, int> primary_output_name_to_index
      = AbcLogicNetworkNameToPrimaryOutputIds(logic_network.get());

  std::array<int, 2> input_vector = {1, 1};
  utl::UniquePtrWithDeleter<int> output_vector(
      abc::Abc_NtkVerifySimulatePattern(logic_network.get(),
                                        input_vector.data()),
      &free);

  // Both outputs are just the and gate.
  EXPECT_EQ(output_vector.get()[primary_output_name_to_index.at("flop_net")],
            0);  // Expect that !(1 & 1) == 0
  EXPECT_EQ(output_vector.get()[primary_output_name_to_index.at("and_output")],
            1);  // Expect that (1 & 1) == 1
}

TEST_F(AbcTest, BuildComplexLogicCone)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("aes_nangate45.v"), /*top=*/"aes_cipher_top");

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "_32989_/D") {
      flop_input_vertex = vertex;
    }
  }
  EXPECT_NE(flop_input_vertex, nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  LogicCut cut = logic_extractor.BuildLogicCut(abc_library);

  EXPECT_NO_THROW(cut.BuildMappedAbcNetwork(abc_library, network, &logger_));
}

TEST_F(AbcTest, InsertingMappedLogicCutDoesNotThrow)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("aes_nangate45.v"), /*top=*/"aes_cipher_top");

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "_33122_/D") {
      flop_input_vertex = vertex;
    }
  }
  EXPECT_NE(flop_input_vertex, nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  LogicCut cut = logic_extractor.BuildLogicCut(abc_library);

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> mapped_abc_network
      = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);

  utl::UniqueName unique_name;
  EXPECT_NO_THROW(cut.InsertMappedAbcNetwork(
      mapped_abc_network.get(), abc_library, network, unique_name, &logger_));
}

// In a design linked with hierarchy every net of the cut is a hierarchical
// net with a flat net.  The new cells join both, and a net inside the cut is
// deleted in both.
TEST_F(AbcTest, InsertingMappedLogicCutKeepsHierarchicalNetsConsistent)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(
      testPath("internal_net_extract.v"), /*top=*/"top", /*hierarchy=*/true);

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "output_flop/D") {
      flop_input_vertex = vertex;
    }
  }
  ASSERT_NE(flop_input_vertex, nullptr);

  odb::dbBlock* block = db_->getChip()->getBlock();
  ASSERT_NE(block->findNet("and_output"), nullptr);
  ASSERT_NE(block->getTopModule()->getModNet("and_output"), nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  LogicCut cut = logic_extractor.BuildLogicCut(abc_library);

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> mapped_abc_network
      = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);

  utl::UniqueName unique_name;
  cut.InsertMappedAbcNetwork(
      mapped_abc_network.get(), abc_library, network, unique_name, &logger_);

  // The net inside the cut is gone in both views.
  EXPECT_EQ(block->findNet("and_output"), nullptr);
  EXPECT_EQ(block->getTopModule()->getModNet("and_output"), nullptr);

  // The cell that now drives the flop is on the hierarchical net and the flat
  // net of the cell it replaced.
  odb::dbITerm* flop_input = block->findITerm("output_flop/D");
  ASSERT_NE(flop_input, nullptr);
  odb::dbNet* flop_net = flop_input->getNet();
  odb::dbModNet* flop_mod_net = flop_input->getModNet();
  ASSERT_NE(flop_net, nullptr);
  ASSERT_NE(flop_mod_net, nullptr);
  odb::dbITerm* driver = flop_net->getFirstOutput();
  ASSERT_NE(driver, nullptr);
  EXPECT_EQ(driver->getModNet(), flop_mod_net);

  // The inputs of the cut have a new load each, on both nets.
  for (const char* input : std::array{"a", "b"}) {
    odb::dbModNet* input_mod_net = block->getTopModule()->getModNet(input);
    ASSERT_NE(input_mod_net, nullptr);
    ASSERT_EQ(input_mod_net->getITerms().size(), 1);
    odb::dbITerm* load = *input_mod_net->getITerms().begin();
    EXPECT_EQ(load->getNet(), block->findNet(input));
  }

  EXPECT_NO_THROW(network->checkAxioms());
}

// In a design linked with hierarchy a cone that runs through a module is one
// cut for each module.  Each cut is replaced inside its module, on the nets
// of that module.
TEST_F(AbcTest, ExtractsOneCutForEachModuleWithHierarchy)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(
      testPath("module_cuts_extract.v"), /*top=*/"top", /*hierarchy=*/true);

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "output_flop/D") {
      flop_input_vertex = vertex;
    }
  }
  ASSERT_NE(flop_input_vertex, nullptr);

  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::dbModInst* child_inst = block->findModInst("u");
  ASSERT_NE(child_inst, nullptr);
  odb::dbModule* child = child_inst->getMaster();

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  std::vector<LogicCut> cuts = logic_extractor.BuildLogicCuts(abc_library);
  ASSERT_EQ(cuts.size(), 2);

  // The cut of the top module comes first: the search starts at the flop.
  const LogicCut& top_cut = cuts[0];
  const LogicCut& child_cut = cuts[1];
  EXPECT_EQ(top_cut.cut_instances().size(), 1);
  EXPECT_EQ(child_cut.cut_instances().size(), 2);

  // The outputs of the cut of child are the nets of child on its output
  // ports, read or not, and its inputs are the nets of child on its input
  // ports.
  std::unordered_set<sta::Net*> child_outputs(
      child_cut.primary_outputs().begin(), child_cut.primary_outputs().end());
  EXPECT_EQ(child_outputs.size(), 2);
  EXPECT_TRUE(child_outputs.contains(network->dbToSta(child->getModNet("y"))));
  EXPECT_TRUE(child_outputs.contains(network->dbToSta(child->getModNet("t"))));
  std::unordered_set<sta::Net*> child_inputs(child_cut.primary_inputs().begin(),
                                             child_cut.primary_inputs().end());
  EXPECT_EQ(child_inputs.size(), 2);
  EXPECT_TRUE(child_inputs.contains(network->dbToSta(child->getModNet("a"))));
  EXPECT_TRUE(child_inputs.contains(network->dbToSta(child->getModNet("b"))));

  utl::UniqueName unique_name;
  for (LogicCut& cut : cuts) {
    utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> mapped_abc_network
        = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);
    cut.InsertMappedAbcNetwork(
        mapped_abc_network.get(), abc_library, network, unique_name, &logger_);
  }

  // The cells of child were replaced by cells of child, which are named with
  // the path of child.
  EXPECT_EQ(block->findInst("u/child_and"), nullptr);
  EXPECT_EQ(block->findInst("u/child_inv"), nullptr);
  EXPECT_FALSE(child->getInsts().empty());
  for (odb::dbInst* inst : child->getInsts()) {
    EXPECT_TRUE(inst->getName().starts_with("u/")) << inst->getName();
  }
  EXPECT_EQ(block->findInst("top_or"), nullptr);

  // The ports of child and the flop are still driven.
  for (const char* port : {"y", "t"}) {
    odb::dbModNet* child_output = child->getModNet(port);
    ASSERT_NE(child_output, nullptr) << port;
    int drivers = 0;
    for (odb::dbITerm* iterm : child_output->getITerms()) {
      if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
        drivers++;
        EXPECT_EQ(iterm->getInst()->getModule(), child) << port;
      }
    }
    EXPECT_EQ(drivers, 1) << port;
  }
  odb::dbITerm* flop_input = block->findITerm("output_flop/D");
  ASSERT_NE(flop_input, nullptr);
  ASSERT_NE(flop_input->getNet(), nullptr);
  EXPECT_NE(flop_input->getNet()->getFirstOutput(), nullptr);

  // A pin on a hierarchical net is on a flat net too, and no net is left
  // without pins.
  for (odb::dbInst* inst : block->getInsts()) {
    for (odb::dbITerm* iterm : inst->getITerms()) {
      if (iterm->getModNet() != nullptr) {
        EXPECT_NE(iterm->getNet(), nullptr) << iterm->getName();
      }
    }
  }
  for (odb::dbNet* net : block->getNets()) {
    EXPECT_FALSE(net->getITerms().empty() && net->getBTerms().empty())
        << net->getName();
  }

  EXPECT_NO_THROW(network->checkAxioms());
}

// An output of a module that is wired back to one of its inputs is two nets
// inside the module.  The gate on the input is in the cut with the gate on
// the output, and the net of the input is an input of the cut.
TEST_F(AbcTest, AnEndpointWithNoNetIsNotAnOutputOfACut)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(
      testPath("module_loop_extract.v"), /*top=*/"top", /*hierarchy=*/true);

  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::dbInst* open_flop
      = odb::dbInst::create(block, db_->findMaster("DFF_X1"), "open_flop");
  sta::dbNetwork* network = sta_->getDbNetwork();
  sta_->ensureGraph();
  sta::Vertex* open_vertex = sta_->graph()->pinLoadVertex(
      network->dbToSta(open_flop->findITerm("D")));
  ASSERT_NE(open_vertex, nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(open_vertex);
  for (sta::Vertex* vertex : sta_->endpoints()) {
    logic_extractor.AppendEndpoint(vertex);
  }

  std::vector<LogicCut> cuts = logic_extractor.BuildLogicCuts(abc_library);
  ASSERT_EQ(cuts.size(), 1);
  EXPECT_EQ(cuts[0].cut_instances().size(), 2);
  EXPECT_EQ(cuts[0].primary_outputs().size(), 2);
}

TEST_F(AbcTest, ASignalThatComesBackThroughAPortIsAnInputOfTheCut)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(
      testPath("module_loop_extract.v"), /*top=*/"top", /*hierarchy=*/true);

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "output_flop/D") {
      flop_input_vertex = vertex;
    }
  }
  ASSERT_NE(flop_input_vertex, nullptr);

  odb::dbBlock* block = db_->getChip()->getBlock();
  odb::dbModule* child = block->findModInst("u")->getMaster();

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  std::vector<LogicCut> cuts = logic_extractor.BuildLogicCuts(abc_library);
  ASSERT_EQ(cuts.size(), 1);
  LogicCut& cut = cuts[0];
  EXPECT_EQ(cut.cut_instances().size(), 2);

  std::unordered_set<sta::Net*> inputs(cut.primary_inputs().begin(),
                                       cut.primary_inputs().end());
  EXPECT_EQ(inputs.size(), 3);
  EXPECT_TRUE(inputs.contains(network->dbToSta(child->getModNet("a2"))));
  std::unordered_set<sta::Net*> outputs(cut.primary_outputs().begin(),
                                        cut.primary_outputs().end());
  EXPECT_EQ(outputs.size(), 2);
  EXPECT_TRUE(outputs.contains(network->dbToSta(child->getModNet("y1"))));
  EXPECT_TRUE(outputs.contains(network->dbToSta(child->getModNet("y"))));

  utl::UniqueName unique_name;
  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> mapped_abc_network
      = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);
  cut.InsertMappedAbcNetwork(
      mapped_abc_network.get(), abc_library, network, unique_name, &logger_);

  EXPECT_EQ(block->findInst("u/drives_y1"), nullptr);
  EXPECT_EQ(block->findInst("u/reads_a2"), nullptr);
  EXPECT_EQ(child->getInsts().size(), 2);
  for (const char* port : {"y1", "y"}) {
    int drivers = 0;
    for (odb::dbITerm* iterm : child->getModNet(port)->getITerms()) {
      if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
        drivers++;
      }
    }
    EXPECT_EQ(drivers, 1) << port;
  }
  EXPECT_EQ(child->getModNet("a2")->getITerms().size(), 1);

  EXPECT_NO_THROW(network->checkAxioms());
}

TEST_F(AbcTest,
       AfterExtractingAndReinsertingCuttingAgainResultsInCorrectSimulation)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("side_outputs_extract_logic_depth.v"));

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Vertex* flop_input_vertex = nullptr;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    if (std::string(vertex->name(network)) == "output_flop/D") {
      flop_input_vertex = vertex;
    }
  }
  EXPECT_NE(flop_input_vertex, nullptr);

  LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
  logic_extractor.AppendEndpoint(flop_input_vertex);
  LogicCut cut = logic_extractor.BuildLogicCut(abc_library);

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> mapped_abc_network
      = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);

  utl::UniqueName unique_name;
  cut.InsertMappedAbcNetwork(
      mapped_abc_network.get(), abc_library, network, unique_name, &logger_);

  // Re-extract the same cone, and try to simulate it to make sure everything
  // still simulates correctly
  LogicExtractorFactory logic_extractor_post_insert(sta_.get(), &logger_);
  logic_extractor_post_insert.AppendEndpoint(flop_input_vertex);
  LogicCut cut_post_insert
      = logic_extractor_post_insert.BuildLogicCut(abc_library);

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> mapped_abc_network_post_insert
      = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);

  abc::Abc_NtkSetName(mapped_abc_network_post_insert.get(),
                      strdup("temp_network_name"));

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> logic_network(
      abc::Abc_NtkToLogic(mapped_abc_network_post_insert.get()),
      &abc::Abc_NtkDelete);

  // Build map of primary output names to primary output indicies in ABC
  std::map<std::string, int> primary_output_name_to_index
      = AbcLogicNetworkNameToPrimaryOutputIds(logic_network.get());

  std::array<int, 2> input_vector = {1, 1};
  utl::UniquePtrWithDeleter<int> output_vector(
      abc::Abc_NtkVerifySimulatePattern(logic_network.get(),
                                        input_vector.data()),
      &free);

  // Both outputs are just the and gate.
  EXPECT_EQ(output_vector.get()[primary_output_name_to_index.at("flop_net")],
            0);  // Expect that !(1 & 1) == 0
  EXPECT_EQ(output_vector.get()[primary_output_name_to_index.at("and_output")],
            1);  // Expect that (1 & 1) == 1
}

TEST_F(AbcTestSky130, EnsureThatSky130MultiOutputConstCellsAreMapped)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("sky130_const_cells.v"));

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Instance* tie_hi = network->findInstance("tie_hi");
  sta::Instance* tie_lo = network->findInstance("tie_lo");
  EXPECT_NE(tie_hi, nullptr);
  EXPECT_NE(tie_lo, nullptr);
  sta::Net* tie_hi_net = network->findNet("tie_hi_net");
  sta::Net* tie_lo_net = network->findNet("tie_lo_net");
  EXPECT_NE(tie_hi_net, nullptr);
  EXPECT_NE(tie_lo_net, nullptr);

  std::vector<sta::Net*> primary_inputs;
  std::vector<sta::Net*> primary_outputs = {tie_hi_net, tie_lo_net};
  sta::InstanceSet cut_instances(network);
  cut_instances.insert(tie_hi);
  cut_instances.insert(tie_lo);
  LogicCut cut(std::move(primary_inputs),
               std::move(primary_outputs),
               std::move(cut_instances));

  // Create abc network that matches the underlying LogicCut
  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> abc_network(
      abc::Abc_NtkAlloc(abc::Abc_NtkType_t::ABC_NTK_NETLIST,
                        abc::Abc_NtkFunc_t::ABC_FUNC_MAP,
                        /*fUseMemMan=*/1),
      &abc::Abc_NtkDelete);
  abc::Abc_NtkSetName(abc_network.get(), strdup("test_module"));

  abc::Mio_Library_t* mio_library
      = abc::Abc_SclDeriveGenlibSimple(abc_library.abc_library());
  abc_network->pManFunc = mio_library;

  abc::Abc_Obj_t* hi_output = abc::Abc_NtkCreatePo(abc_network.get());
  abc::Abc_Obj_t* hi_output_net = abc::Abc_NtkCreateNet(abc_network.get());
  abc::Abc_Obj_t* const_1 = abc::Abc_NtkCreateNode(abc_network.get());
  abc::Abc_ObjSetData(const_1, abc::Mio_LibraryReadConst1(mio_library));
  abc::Abc_ObjAddFanin(hi_output, hi_output_net);
  abc::Abc_ObjAddFanin(hi_output_net, const_1);
  std::string hi_output_name = "tie_hi_net";
  abc::Abc_ObjAssignName(
      hi_output_net, hi_output_name.data(), /*pSuffix=*/nullptr);

  abc::Abc_Obj_t* lo_output = abc::Abc_NtkCreatePo(abc_network.get());
  abc::Abc_Obj_t* lo_output_net = abc::Abc_NtkCreateNet(abc_network.get());
  abc::Abc_Obj_t* const_0 = abc::Abc_NtkCreateNode(abc_network.get());
  abc::Abc_ObjSetData(const_0, abc::Mio_LibraryReadConst0(mio_library));
  abc::Abc_ObjAddFanin(lo_output, lo_output_net);
  abc::Abc_ObjAddFanin(lo_output_net, const_0);
  std::string lo_output_name = "tie_lo_net";
  abc::Abc_ObjAssignName(
      lo_output_net, lo_output_name.data(), /*pSuffix=*/nullptr);

  utl::UniqueName unique_namer;

  // We want to make sure this thing correctly maps to the multi-output sky130
  // cells.
  cut.InsertMappedAbcNetwork(
      abc_network.get(), abc_library, network, unique_namer, &logger_);

  // Go searching for our const cells. Each one has a random name now.
  odb::dbSet<odb::dbInst> insts = db_->getChip()->getBlock()->getInsts();
  std::vector<odb::dbInst*> constant_cells;
  for (odb::dbInst* inst : insts) {
    odb::dbMaster* master = inst->getMaster();
    if (std::string(master->getName()) == "sky130_fd_sc_hd__conb_1") {
      constant_cells.push_back(inst);
    }
  }

  EXPECT_EQ(constant_cells.size(), 2);
  for (odb::dbInst* inst : constant_cells) {
    EXPECT_NE(std::string(inst->getName()), "tie_hi");
    EXPECT_NE(std::string(inst->getName()), "tie_lo");
    odb::dbITerm* hi_pin = inst->findITerm("HI");
    odb::dbITerm* lo_pin = inst->findITerm("LO");
    sta::Net* hi_net = network->net(network->dbToSta(hi_pin));
    sta::Net* lo_net = network->net(network->dbToSta(lo_pin));
    if (hi_net != nullptr) {
      EXPECT_EQ(hi_net, tie_hi_net);
      EXPECT_EQ(lo_net, nullptr);
    } else {
      EXPECT_EQ(lo_net, tie_lo_net);
      EXPECT_EQ(hi_net, nullptr);
    }
  }
}

TEST_F(AbcTestSky130,
       EnsureThatSky130MultiOutputConstCellsAreTranslatedToCorrectMioConstants)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  LoadVerilog(testPath("sky130_const_cells.v"));

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Instance* tie_hi = network->findInstance("tie_hi");
  sta::Instance* tie_lo = network->findInstance("tie_lo");
  ASSERT_NE(tie_hi, nullptr);
  ASSERT_NE(tie_lo, nullptr);
  sta::Net* tie_hi_net = network->findNet("tie_hi_net");
  sta::Net* tie_lo_net = network->findNet("tie_lo_net");
  ASSERT_NE(tie_hi_net, nullptr);
  ASSERT_NE(tie_lo_net, nullptr);

  std::vector<sta::Net*> primary_inputs;
  std::vector<sta::Net*> primary_outputs = {tie_hi_net, tie_lo_net};
  sta::InstanceSet cut_instances(network);
  cut_instances.insert(tie_hi);
  cut_instances.insert(tie_lo);
  LogicCut cut(std::move(primary_inputs),
               std::move(primary_outputs),
               std::move(cut_instances));

  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> abc_network
      = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);
  ASSERT_NE(abc_network, nullptr);
  ASSERT_EQ(abc::Abc_NtkPoNum(abc_network.get()), 2);
  EXPECT_EQ(abc::Abc_NtkNodeNum(abc_network.get()), 2);
  abc::Mio_Library_t* mio_library
      = static_cast<abc::Mio_Library_t*>(abc_network->pManFunc);

  std::string tie_hi_name = "tie_hi";
  abc::Abc_Obj_t* abc_tie_hi
      = abc::Abc_NtkFindNode(abc_network.get(), tie_hi_name.data());
  ASSERT_NE(abc_tie_hi, nullptr);
  EXPECT_EQ(abc::Abc_ObjData(abc_tie_hi),
            abc::Mio_LibraryReadConst1(mio_library));

  std::string tie_lo_name = "tie_lo";
  abc::Abc_Obj_t* abc_tie_lo
      = abc::Abc_NtkFindNode(abc_network.get(), tie_lo_name.data());
  ASSERT_NE(abc_tie_lo, nullptr);
  EXPECT_EQ(abc::Abc_ObjData(abc_tie_lo),
            abc::Mio_LibraryReadConst0(mio_library));
}

}  // namespace
}  // namespace cut

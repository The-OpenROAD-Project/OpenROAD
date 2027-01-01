// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "base/abc/abc.h"
#include "base/main/abcapis.h"
#include "cut/abc_library_factory.h"
#include "cut/logic_cut.h"
#include "cut/logic_extractor.h"
#include "db_sta/dbReadVerilog.hh"
#include "db_sta/dbSta.hh"
#include "delay_optimization_strategy.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/lefin.h"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "sta/SdcClass.hh"
#include "sta/Sta.hh"
#include "sta/VerilogReader.hh"
#include "tst/fixture.h"
#include "utils.h"
#include "utl/deleter.h"
#include "utl/unique_name.h"
#include "zero_slack_strategy.h"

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

namespace rmp {

using cut::AbcLibrary;
using cut::AbcLibraryFactory;
using cut::LogicCut;
using cut::LogicExtractorFactory;

namespace {

constexpr const char* kPrefix = "_main/openroad/rmp/test/";

std::once_flag init_abc_flag;

class AbcTest : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    using namespace std::string_literals;
    std::call_once(init_abc_flag, [] { abc::Abc_Start(); });

    library_ = readLiberty(kPrefix + "Nangate45/Nangate45_typ.lib"s);

    odb::dbTech* tech
        = loadTechLef("nangate45", kPrefix + "Nangate45/Nangate45_tech.lef"s);
    loadLibaryLef(
        tech, "nangate45", kPrefix + "Nangate45/Nangate45_stdcell.lef"s);
  }

  void LoadVerilog(const std::string& file_name,
                   const std::string& top = "top",
                   bool hierarchy = false)
  {
    // Assumes module name is "top" and clock name is "clk"
    sta::dbNetwork* network = sta_->getDbNetwork();
    if (hierarchy) {
      network->setHierarchy();
    }
    ord::dbVerilogNetwork verilog_network(sta_.get());

    sta::VerilogReader verilog_reader(&verilog_network);
    verilog_reader.read(getFilePath(file_name));

    ord::dbLinkDesign(
        top.c_str(), &verilog_network, db_.get(), &logger_, hierarchy);

    sta_->postReadDb(db_.get());

    sta::Cell* top_cell = network->cell(network->topInstance());
    sta::Port* clk_port = network->findPort(top_cell, "clk");
    sta::Pin* clk_pin = network->findPin(network->topInstance(), clk_port);

    sta::PinSet pinset(network);
    pinset.insert(clk_pin);

    // 0.5ns
    double period = sta_->units()->timeUnit()->userToSta(0.5);
    sta::FloatSeq waveform;
    waveform.push_back(0);
    waveform.push_back(period / 2.0);

    sta_->makeClock("core_clock",
                    pinset,
                    /*add_to_pins=*/false,
                    /*period=*/period,
                    waveform,
                    /*comment=*/"",
                    /*mode=*/sta_->cmdMode());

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

  sta::LibertyLibrary* library_;
};

}  // namespace

TEST_F(AbcTest, InsertingMappedLogicAfterOptimizationCutDoesNotThrow)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  using namespace std::string_literals;
  LoadVerilog(kPrefix + "aes_nangate45.v"s,
              /*top=*/"aes_cipher_top");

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

  DelayOptimizationStrategy strat;
  utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> remapped
      = strat.Optimize(mapped_abc_network.get(), abc_library, &logger_);

  utl::UniqueName unique_name;
  EXPECT_NO_THROW(cut.InsertMappedAbcNetwork(
      remapped.get(), abc_library, network, unique_name, &logger_));
}

TEST_F(AbcTest, ResynthesisStrategyDoesNotThrow)
{
  using namespace std::string_literals;
  LoadVerilog(kPrefix + "aes_nangate45.v"s,
              /*top=*/"aes_cipher_top");

  utl::UniqueName name_generator;
  ZeroSlackStrategy zero_slack;
  EXPECT_NO_THROW(
      zero_slack.OptimizeDesign(sta_.get(), name_generator, nullptr, &logger_));
}

TEST_F(AbcTest,
       InsertingMappedLogicAfterHierarchicalOptimizationCutDoesNotThrow)
{
  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  using namespace std::string_literals;
  LoadVerilog(kPrefix + "aes_nangate45_hier.v"s,
              /*top=*/"aes_cipher_top",
              /*hierarchy=*/true);

  sta::dbNetwork* network = sta_->getDbNetwork();
  odb::dbSet<odb::dbModule> modules = network->block()->getModules();
  std::vector<sta::Vertex*> endpoints;
  for (sta::Vertex* vertex : sta_->endpoints()) {
    endpoints.push_back(vertex);
  }
  auto module_endpoints = AssignVerticesToModules(network, endpoints);

  utl::UniqueName unique_name;
  for (odb::dbModule* module : modules) {
    auto it = module_endpoints.find(module);
    if (it == module_endpoints.end()) {
      continue;
    }

    LogicExtractorFactory logic_extractor(sta_.get(), &logger_);
    for (sta::Vertex* endpoint : it->second) {
      logic_extractor.AppendEndpoint(endpoint);
    }
    LogicCut cut = logic_extractor.BuildLogicCut(abc_library, module);

    utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> mapped_abc_network
        = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);

    DelayOptimizationStrategy strat;
    utl::UniquePtrWithDeleter<abc::Abc_Ntk_t> remapped
        = strat.Optimize(mapped_abc_network.get(), abc_library, &logger_);
    EXPECT_NO_THROW(cut.InsertMappedAbcNetwork(
        remapped.get(), abc_library, network, unique_name, &logger_));
  }
}

TEST_F(AbcTest, HierarchicalResynthesisStrategyDoesNotThrow)
{
  using namespace std::string_literals;
  LoadVerilog(kPrefix + "aes_nangate45_hier.v"s,
              /*top=*/"aes_cipher_top",
              /*hierarchy=*/true);

  utl::UniqueName name_generator;
  ZeroSlackStrategy zero_slack;
  EXPECT_NO_THROW(
      zero_slack.OptimizeDesign(sta_.get(), name_generator, nullptr, &logger_));
}

/* In hierarchical mode module ports are not listed as endpoints by sta (and
  they have no vertices). To compensate for that inputs of cells driving module
  outputs are added to endpoint list in GetEndpoints(). Ensure that those are
  added correctly */
TEST_F(AbcTest, HierarchicalEndpointSelection)
{
  using namespace std::string_literals;
  LoadVerilog(kPrefix + "hierarchical_endpoints.v"s,
              "top",
              /*hierarchy=*/true);

  const auto endpoints = GetEndpoints(
      sta_.get(), nullptr, std::numeric_limits<float>::infinity());
  sta::dbNetwork* network = sta_->getDbNetwork();

  // clock pins must not be included
  std::set<std::string> endpoint_names;
  for (const sta::Vertex* endpoint : endpoints) {
    EXPECT_FALSE(endpoint->isRegClk());
    endpoint_names.insert(endpoint->name(network));
  }

  std::set<std::string> sta_endpoint_names;
  for (const sta::Vertex* endpoint : sta_->endpoints()) {
    sta_endpoint_names.insert(endpoint->name(network));
  }
  for (const char* pin_name :
       {"child/gate/A1", "child/gate/A2", "child/buf/A"}) {
    EXPECT_FALSE(sta_endpoint_names.contains(pin_name));
    EXPECT_TRUE(endpoint_names.contains(pin_name));
  }

  const std::set<std::string> expected_endpoints{
      "child/gate/A1",
      "child/gate/A2",
      "child/buf/A",
      "child/flop/D",
  };
  EXPECT_EQ(endpoint_names, expected_endpoints);
  EXPECT_EQ(endpoints.size(), expected_endpoints.size());
}

}  // namespace rmp

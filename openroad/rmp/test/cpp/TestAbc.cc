// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "base/abc/abc.h"
#include "base/main/abcapis.h"
#include "cut/abc_library_factory.h"
#include "cut/logic_cut.h"
#include "cut/logic_extractor.h"
#include "db_sta/dbReadVerilog.hh"
#include "db_sta/dbSta.hh"
#include "delay_optimization_strategy.h"
#include "gtest/gtest.h"
#include "map/mio/mio.h"
#include "odb/db.h"
#include "odb/lefin.h"
#include "sta/Graph.hh"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "sta/SdcClass.hh"
#include "sta/Sta.hh"
#include "sta/VerilogReader.hh"
#include "tst/fixture.h"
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
void Abc_FrameSetLibGen(void* library);
}  // namespace abc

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

  void LoadVerilog(const std::string& file_name, const std::string& top = "top")
  {
    // Assumes module name is "top" and clock name is "clk"
    sta::dbNetwork* network = sta_->getDbNetwork();
    ord::dbVerilogNetwork verilog_network(sta_.get());

    sta::VerilogReader verilog_reader(&verilog_network);
    verilog_reader.read(getFilePath(file_name));

    ord::dbLinkDesign(top.c_str(),
                      &verilog_network,
                      db_.get(),
                      &logger_,
                      /*hierarchy = */ false);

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

TEST_F(AbcTest, OptimizationWithConstantsDoesNotCrashWithoutGlobalLibrary)
{
  using namespace std::string_literals;
  LoadVerilog(kPrefix + "ties_driving_output.v"s, /*top=*/"top");

  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();

  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::InstanceSet cut_instances(network);
  for (const char* name : {"tie_zero", "tie_one", "buffer"}) {
    sta::Instance* instance = network->findInstance(name);
    ASSERT_NE(instance, nullptr);
    cut_instances.insert(instance);
  }
  sta::Net* input = network->findNet("clk");
  sta::Net* zero = network->findNet("zero");
  sta::Net* one = network->findNet("one");
  sta::Net* output = network->findNet("out");
  ASSERT_NE(input, nullptr);
  ASSERT_NE(zero, nullptr);
  ASSERT_NE(one, nullptr);
  ASSERT_NE(output, nullptr);
  LogicCut cut({input}, {zero, one, output}, std::move(cut_instances));
  auto ntk = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);

  // Ensure that lib is null, this normally happens before the first call
  // to DelayOptimizationStrategy::Optimize()
  abc::Abc_FrameSetLibGen(nullptr);
  DelayOptimizationStrategy strategy;
  auto optimized = strategy.Optimize(ntk.get(), abc_library, &logger_);
  ASSERT_NE(optimized, nullptr);
}

TEST_F(AbcTest, OptimizationDoesNotChangeTiePolarityDuringSubsequentCall)
{
  using namespace std::string_literals;
  LoadVerilog(kPrefix + "ties_driving_output.v"s, /*top=*/"top");

  AbcLibraryFactory factory(&logger_);
  factory.AddDbSta(sta_.get());
  AbcLibrary abc_library = factory.Build();
  sta::dbNetwork* network = sta_->getDbNetwork();

  // Process a cut without TIEs first. This in comparison to
  // OptimizationWithConstantsDoesNotCrashWithoutGlobalLibrary
  // wouldn't crash when issue with ABC library is not fixed
  // and will allow us to continue to the second cut with ABC
  // library installed
  sta::Net* input = network->findNet("clk");
  sta::Net* zero = network->findNet("zero");
  sta::Net* one = network->findNet("one");
  sta::Net* output = network->findNet("out");
  ASSERT_NE(input, nullptr);
  ASSERT_NE(zero, nullptr);
  ASSERT_NE(one, nullptr);
  ASSERT_NE(output, nullptr);
  DelayOptimizationStrategy strategy;
  sta::InstanceSet buffer_instances(network);
  buffer_instances.insert(network->findInstance("buffer"));
  LogicCut buffer_cut({input}, {output}, std::move(buffer_instances));
  auto buffer_ntk
      = buffer_cut.BuildMappedAbcNetwork(abc_library, network, &logger_);
  auto optimized_buffer
      = strategy.Optimize(buffer_ntk.get(), abc_library, &logger_);
  ASSERT_NE(optimized_buffer, nullptr);

  // Process a cut with TIEs. If ABC library issue is not fixed
  // the library set previously will be used in Abc_NtkToLogic
  // instead of the new one and this will result in
  // a different constess check result in ABC
  sta::InstanceSet cut_instances(network);
  for (const char* name : {"tie_zero", "tie_one", "buffer"}) {
    sta::Instance* instance = network->findInstance(name);
    ASSERT_NE(instance, nullptr);
    cut_instances.insert(instance);
  }

  LogicCut cut({input}, {zero, one, output}, std::move(cut_instances));
  auto ntk = cut.BuildMappedAbcNetwork(abc_library, network, &logger_);

  auto optimized = strategy.Optimize(ntk.get(), abc_library, &logger_);
  ASSERT_NE(optimized, nullptr);
  char zero_name[] = "zero";
  auto* const zero_net = abc::Abc_NtkFindNet(optimized.get(), zero_name);
  ASSERT_NE(zero_net, nullptr);
  ASSERT_EQ(abc::Abc_ObjFaninNum(zero_net), 1);
  auto* const zero_driver = abc::Abc_ObjFanin0(zero_net);
  auto* const zero_gate = static_cast<abc::Mio_Gate_t*>(zero_driver->pData);
  EXPECT_STREQ(abc::Mio_GateReadSop(zero_gate), " 0\n");

  char one_name[] = "one";
  auto* const one_net = abc::Abc_NtkFindNet(optimized.get(), one_name);
  ASSERT_NE(one_net, nullptr);
  ASSERT_EQ(abc::Abc_ObjFaninNum(one_net), 1);
  auto* const one_driver = abc::Abc_ObjFanin0(one_net);
  auto* const one_gate = static_cast<abc::Mio_Gate_t*>(one_driver->pData);
  EXPECT_STREQ(abc::Mio_GateReadSop(one_gate), " 1\n");
}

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

}  // namespace rmp

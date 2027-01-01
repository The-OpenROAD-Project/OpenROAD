// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <filesystem>
#include <string>
#include <tuple>

#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "tst/db_fixture.h"
#include "tst/loaded_design.h"
#include "utl/Logger.h"

namespace odb {
namespace {

class InsertBufferPortNamesTest
    : public testing::TestWithParam<std::tuple<bool, bool, bool>>
{
 protected:
  void checkConnectivity(dbBlock* block,
                         const std::string& buffer_name,
                         bool move_both)
  {
    auto* buffer = block->findInst(buffer_name.c_str());
    auto* driver = block->findInst("drv");
    auto* load = block->findInst("ld");
    ASSERT_NE(buffer, nullptr);
    ASSERT_NE(driver, nullptr);
    ASSERT_NE(load, nullptr);
    auto* input_net = buffer->findITerm("A")->getNet();
    auto* output_net = buffer->findITerm("Z")->getNet();
    ASSERT_NE(input_net, nullptr);
    ASSERT_NE(output_net, nullptr);
    EXPECT_NE(input_net, output_net);
    EXPECT_EQ(driver->findITerm("ZN")->getNet(), input_net);
    EXPECT_EQ(load->findITerm("A")->getNet(), input_net);
    EXPECT_EQ(block->findBTerm("p")->getNet(), output_net);
    EXPECT_EQ(block->findBTerm("q")->getNet(),
              move_both ? output_net : input_net);
    EXPECT_NE(input_net->getName(), "p");
    if (move_both) {
      EXPECT_NE(input_net->getName(), "q");
    }
  }
};

TEST_P(InsertBufferPortNamesTest, PreservesConnectivityThroughVerilog)
{
  const auto [hierarchy, named_after_q, move_both] = GetParam();
  const auto output_path
      = std::filesystem::path(testing::TempDir())
        / (std::string("insert_buffer_") + (hierarchy ? "hier_" : "flat_")
           + (named_after_q ? "q_" : "p_") + (move_both ? "both.v" : "one.v"));
  std::string buffer_name;
  {
    tst::LoadedDesign design(
        tst::Technology::kNangate45,
        tst::getRunfilePath(
            "_main/openroad/odb/test/cpp/insert_buffer_port_alias.v"),
        "top",
        hierarchy);
    auto* block = design.getBlock();
    auto* p = block->findBTerm("p");
    auto* q = block->findBTerm("q");
    ASSERT_NE(p, nullptr);
    ASSERT_NE(q, nullptr);
    auto* original_net = p->getNet();
    ASSERT_EQ(original_net, q->getNet());
    const char* original_name = named_after_q ? "q" : "p";
    if (original_net->getName() != original_name) {
      ASSERT_TRUE(original_net->rename(original_name));
    }

    PtrSet<dbObject> loads{p};
    if (move_both) {
      loads.insert(q);
    }
    auto* buffer_master = design.getDb()->findMaster("BUF_X1");
    ASSERT_NE(buffer_master, nullptr);
    const Point location{20000, 10000};
    auto* buffer = original_net->insertBufferBeforeLoads(
        loads, buffer_master, &location, "rbuf");
    ASSERT_NE(buffer, nullptr);
    buffer_name = buffer->getName();
    checkConnectivity(block, buffer_name, move_both);
    if (!move_both && named_after_q) {
      EXPECT_EQ(original_net->getName(), "q");
    }
    design.writeVerilog(output_path.string());
  }

  {
    tst::LoadedDesign reread(
        tst::Technology::kNangate45, output_path.string(), "top", hierarchy);
    checkConnectivity(reread.getBlock(), buffer_name, move_both);
  }
  std::filesystem::remove(output_path);
}

INSTANTIATE_TEST_SUITE_P(FlatAndHierarchical,
                         InsertBufferPortNamesTest,
                         testing::Combine(testing::Bool(),
                                          testing::Bool(),
                                          testing::Bool()));

TEST(TestInsertBufferNullName, HandlesNullBaseNamesWithoutCrash)
{
  tst::LoadedDesign design(
      tst::Technology::kNangate45,
      tst::getRunfilePath(
          "_main/openroad/odb/test/cpp/insert_buffer_port_alias.v"),
      "top",
      false);
  auto* block = design.getBlock();
  auto* p = block->findBTerm("p");
  ASSERT_NE(p, nullptr);
  auto* original_net = p->getNet();
  ASSERT_NE(original_net, nullptr);
  auto* buffer_master = design.getDb()->findMaster("BUF_X1");
  ASSERT_NE(buffer_master, nullptr);

  const Point location{20000, 10000};
  PtrSet<dbObject> loads{p};

  // Exercises the fix for issue #12016: passing nullptr for base names
  // must fall back to default names ("buf", "net") rather than crashing
  // in _dbBlock::makeNewName.
  auto* buffer = original_net->insertBufferBeforeLoads(
      loads, buffer_master, &location, nullptr, nullptr);
  ASSERT_NE(buffer, nullptr);
  EXPECT_FALSE(buffer->getName().empty());

  auto* ld = block->findInst("ld");
  ASSERT_NE(ld, nullptr);
  auto* load_pin = ld->findITerm("A");
  ASSERT_NE(load_pin, nullptr);
  auto* ld_net = load_pin->getNet();
  ASSERT_NE(ld_net, nullptr);

  // Exercises insertBufferBeforeLoad (single-load path) with nullptr base
  // names.
  auto* single_buffer = ld_net->insertBufferBeforeLoad(
      load_pin, buffer_master, &location, nullptr, nullptr);
  ASSERT_NE(single_buffer, nullptr);
  EXPECT_FALSE(single_buffer->getName().empty());
}

// Buffer insertion in a design with hierarchy: the net it creates gets a
// hierarchical net in the module of the buffer.
class InsertBufferHierNetTest : public testing::Test
{
 protected:
  explicit InsertBufferHierNetTest(const bool hierarchy = true)
      : design_(tst::Technology::kNangate45,
                tst::getRunfilePath(
                    "_main/openroad/odb/test/cpp/insert_buffer_hier.v"),
                "top",
                hierarchy),
        block_(design_.getBlock()),
        buffer_master_(design_.getDb()->findMaster("BUF_X1"))
  {
  }

  dbITerm* pin(const char* inst_name, const char* pin_name) const
  {
    return block_->findInst(inst_name)->findITerm(pin_name);
  }

  // Every pin of a signal net is on a hierarchical net of its own module,
  // and that net has the signal net as its flat net.  The consistency check
  // of each net reports a violation as a warning.
  void expectHierNetOnEveryPin()
  {
    const int warnings_before = design_.getLogger()->getWarningCount();
    for (dbNet* net : block_->getNets()) {
      if (net->getSigType().isSupply()) {
        continue;
      }
      for (dbITerm* iterm : net->getITerms()) {
        const dbModNet* mod_net = iterm->getModNet();
        ASSERT_NE(mod_net, nullptr) << iterm->getName();
        EXPECT_EQ(mod_net->getParent(), iterm->getInst()->getModule())
            << iterm->getName();
        EXPECT_EQ(mod_net->findRelatedNet(), net) << iterm->getName();
      }
      for (dbBTerm* bterm : net->getBTerms()) {
        const dbModNet* mod_net = bterm->getModNet();
        ASSERT_NE(mod_net, nullptr) << bterm->getName();
        EXPECT_EQ(mod_net->getParent(), block_->getTopModule())
            << bterm->getName();
        EXPECT_EQ(mod_net->findRelatedNet(), net) << bterm->getName();
      }
      net->checkSanityModNetConsistency();
    }
    EXPECT_EQ(design_.getLogger()->getWarningCount(), warnings_before);
  }

  // The net of `moved` is new, and `moved` and `buffer_pin` are on its
  // hierarchical net in `module`.
  void expectNewNetWithHierNet(const dbNet* original_net,
                               const dbITerm* buffer_pin,
                               dbNet* new_net,
                               dbModNet* moved_mod_net,
                               const dbModule* module) const
  {
    ASSERT_NE(new_net, nullptr);
    EXPECT_NE(new_net, original_net);
    ASSERT_NE(moved_mod_net, nullptr);
    EXPECT_EQ(moved_mod_net->getParent(), module);
    EXPECT_EQ(moved_mod_net->findRelatedNet(), new_net);
    EXPECT_EQ(buffer_pin->getNet(), new_net);
    EXPECT_EQ(buffer_pin->getModNet(), moved_mod_net);
    EXPECT_EQ(moved_mod_net->getName(),
              block_->getBaseName(new_net->getConstName()));
  }

  tst::LoadedDesign design_;
  dbBlock* block_;
  dbMaster* buffer_master_;
};

TEST_F(InsertBufferHierNetTest, DesignStartsWithAHierNetOnEveryPin)
{
  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, BeforeLoadInAChildModule)
{
  dbITerm* load = pin("u/c2", "A");
  dbNet* original_net = load->getNet();
  dbModNet* original_mod_net = load->getModNet();
  const dbModule* child = load->getInst()->getModule();
  ASSERT_NE(child, block_->getTopModule());

  dbInst* buffer = original_net->insertBufferBeforeLoad(load, buffer_master_);
  ASSERT_NE(buffer, nullptr);

  EXPECT_EQ(buffer->getModule(), child);
  expectNewNetWithHierNet(original_net,
                          buffer->findITerm("Z"),
                          load->getNet(),
                          load->getModNet(),
                          child);
  EXPECT_EQ(buffer->findITerm("A")->getNet(), original_net);
  EXPECT_EQ(buffer->findITerm("A")->getModNet(), original_mod_net);
  EXPECT_EQ(pin("u/c3", "A")->getModNet(), original_mod_net);
  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, AfterDriverInTheTopModule)
{
  dbITerm* driver = pin("drv", "ZN");
  dbNet* original_net = driver->getNet();
  dbModNet* original_mod_net = driver->getModNet();

  dbInst* buffer
      = original_net->insertBufferAfterDriver(driver, buffer_master_);
  ASSERT_NE(buffer, nullptr);

  expectNewNetWithHierNet(original_net,
                          buffer->findITerm("A"),
                          driver->getNet(),
                          driver->getModNet(),
                          block_->getTopModule());
  EXPECT_EQ(buffer->findITerm("Z")->getNet(), original_net);
  EXPECT_EQ(buffer->findITerm("Z")->getModNet(), original_mod_net);
  EXPECT_EQ(pin("ld", "A")->getModNet(), original_mod_net);
  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, BeforeLoadsInTheModuleOfTheBuffer)
{
  dbITerm* load = pin("ld", "A");
  dbNet* original_net = load->getNet();

  const PtrSet<dbObject> loads{load};
  dbInst* buffer = original_net->insertBufferBeforeLoads(loads, buffer_master_);
  ASSERT_NE(buffer, nullptr);

  expectNewNetWithHierNet(original_net,
                          buffer->findITerm("Z"),
                          load->getNet(),
                          load->getModNet(),
                          block_->getTopModule());
  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, BeforeLoadsInAChildModule)
{
  dbITerm* load_c2 = pin("u/c2", "A");
  dbITerm* load_c3 = pin("u/c3", "A");
  dbNet* original_net = load_c2->getNet();
  const dbModule* child = load_c2->getInst()->getModule();

  const PtrSet<dbObject> loads{load_c2, load_c3};
  dbInst* buffer = original_net->insertBufferBeforeLoads(loads, buffer_master_);
  ASSERT_NE(buffer, nullptr);

  EXPECT_EQ(buffer->getModule(), child);
  expectNewNetWithHierNet(original_net,
                          buffer->findITerm("Z"),
                          load_c2->getNet(),
                          load_c2->getModNet(),
                          child);
  EXPECT_EQ(load_c3->getModNet(), load_c2->getModNet());
  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, BeforeLoadThatIsAnOutputPort)
{
  dbBTerm* port = block_->findBTerm("y");
  dbNet* original_net = port->getNet();

  dbInst* buffer = original_net->insertBufferBeforeLoad(port, buffer_master_);
  ASSERT_NE(buffer, nullptr);

  dbNet* port_net = port->getNet();
  ASSERT_NE(port_net, nullptr);
  EXPECT_NE(port_net, original_net);
  EXPECT_EQ(port_net->getName(), "y");
  dbModNet* port_mod_net = port->getModNet();
  ASSERT_NE(port_mod_net, nullptr);
  EXPECT_EQ(port_mod_net->getName(), "y");
  EXPECT_EQ(port_mod_net->findRelatedNet(), port_net);
  EXPECT_EQ(buffer->findITerm("Z")->getModNet(), port_mod_net);
  EXPECT_EQ(buffer->findITerm("A")->getNet(), original_net);
  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, AfterDriverThatIsAnInputPort)
{
  dbBTerm* port = block_->findBTerm("a");
  dbNet* original_net = port->getNet();

  dbInst* buffer = original_net->insertBufferAfterDriver(port, buffer_master_);
  ASSERT_NE(buffer, nullptr);

  dbNet* port_net = port->getNet();
  ASSERT_NE(port_net, nullptr);
  EXPECT_NE(port_net, original_net);
  EXPECT_EQ(port_net->getName(), "a");
  dbModNet* port_mod_net = port->getModNet();
  ASSERT_NE(port_mod_net, nullptr);
  EXPECT_EQ(port_mod_net->findRelatedNet(), port_net);
  EXPECT_EQ(buffer->findITerm("A")->getModNet(), port_mod_net);
  EXPECT_EQ(buffer->findITerm("Z")->getNet(), original_net);
  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, PortsWithDebugLoggingOn)
{
  design_.getLogger()->setDebugLevel(utl::ODB, "insert_buffer", 1);
  dbBTerm* input = block_->findBTerm("a");
  dbBTerm* output = block_->findBTerm("y");

  ASSERT_NE(input->getNet()->insertBufferAfterDriver(input, buffer_master_),
            nullptr);
  ASSERT_NE(output->getNet()->insertBufferBeforeLoad(output, buffer_master_),
            nullptr);

  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, UndoRemovesTheHierNet)
{
  dbITerm* load = pin("u/c2", "A");
  dbNet* original_net = load->getNet();
  dbModNet* original_mod_net = load->getModNet();
  const uint32_t net_count = block_->getNets().size();
  const uint32_t mod_net_count = block_->getModNets().size();

  dbDatabase::beginEco(block_);
  ASSERT_NE(original_net->insertBufferBeforeLoad(load, buffer_master_),
            nullptr);
  EXPECT_EQ(block_->getModNets().size(), mod_net_count + 1);
  dbDatabase::undoEco(block_);

  EXPECT_EQ(block_->getNets().size(), net_count);
  EXPECT_EQ(block_->getModNets().size(), mod_net_count);
  EXPECT_EQ(load->getNet(), original_net);
  EXPECT_EQ(load->getModNet(), original_mod_net);
  expectHierNetOnEveryPin();
}

TEST_F(InsertBufferHierNetTest, HierarchicalConnectOfTwoUnconnectedPins)
{
  dbITerm* driver = pin("u/c3", "ZN");
  dbITerm* load = pin("u/c2", "A");
  const dbModule* child = load->getInst()->getModule();
  load->disconnect();
  ASSERT_EQ(driver->getNet(), nullptr);
  ASSERT_EQ(load->getNet(), nullptr);

  block_->findNet("n")->hierarchicalConnect(driver, load);

  dbNet* net = driver->getNet();
  ASSERT_NE(net, nullptr);
  EXPECT_EQ(load->getNet(), net);
  EXPECT_TRUE(net->isInternalTo(child));
  dbModNet* mod_net = driver->getModNet();
  ASSERT_NE(mod_net, nullptr);
  EXPECT_EQ(mod_net->getParent(), child);
  EXPECT_EQ(mod_net->findRelatedNet(), net);
  EXPECT_EQ(load->getModNet(), mod_net);
  expectHierNetOnEveryPin();
}

class InsertBufferFlatDesignTest : public InsertBufferHierNetTest
{
 protected:
  InsertBufferFlatDesignTest() : InsertBufferHierNetTest(false) {}
};

TEST_F(InsertBufferFlatDesignTest, GetsNoHierNet)
{
  ASSERT_TRUE(block_->getModNets().empty());
  dbITerm* load = pin("u/c2", "A");
  dbITerm* driver = pin("drv", "ZN");
  dbITerm* top_load = pin("ld", "A");

  ASSERT_NE(load->getNet()->insertBufferBeforeLoad(load, buffer_master_),
            nullptr);
  ASSERT_NE(driver->getNet()->insertBufferAfterDriver(driver, buffer_master_),
            nullptr);
  const PtrSet<dbObject> loads{top_load};
  ASSERT_NE(top_load->getNet()->insertBufferBeforeLoads(loads, buffer_master_),
            nullptr);

  EXPECT_TRUE(block_->getModNets().empty());
}

}  // namespace
}  // namespace odb

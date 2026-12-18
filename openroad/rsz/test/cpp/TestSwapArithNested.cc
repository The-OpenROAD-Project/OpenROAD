// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <string>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "tst/IntegratedFixture.h"
#include "utl/Logger.h"

namespace rsz {
namespace {

class SwapArithNested : public tst::IntegratedFixture
{
 protected:
  SwapArithNested()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

  // Setup slack at an instance input pin.
  float slack(const char* pin)
  {
    odb::dbITerm* iterm = block_->findITerm(pin);
    sta::Vertex* vertex
        = sta_->graph()->pinLoadVertex(db_network_->dbToSta(iterm));
    return sta_->slack(vertex, sta::MinMax::max());
  }
};

// A MACC instance with an ALU instance inside it, each on a critical path,
// are both collected for swapping.  Only the MACC is swapped; its new module
// brings its own ALU, which replaces the one inside it.
TEST_F(SwapArithNested, SwapsOnlyOutermostInstance)
{
  readVerilogAndSetup("TestSwapArithNested.v");
  logger_.setDebugLevel(utl::ODB, "replace_design_check_sanity", 1);

  const float r3_before = slack("r3/D");

  // Every endpoint below this slack is critical.
  resizer_.swapArithModules(10, "setup", 1.0);

  // Each instantiated module with its instance: m and the ALU m's new
  // module brought.
  std::vector<std::string> instantiated;
  for (odb::dbModule* module : block_->getModules()) {
    if (odb::dbModInst* mod_inst = module->getModInst()) {
      instantiated.push_back(std::string(module->getName()) + " "
                             + mod_inst->getHierarchicalName());
    }
  }
  std::ranges::sort(instantiated);
  EXPECT_EQ(
      instantiated,
      (std::vector<std::string>{"ALU_8_KOGGE_STONE m/a", "MACC_8_BASE m"}));
  EXPECT_GT(slack("r3/D"), r3_before);
}

}  // namespace
}  // namespace rsz

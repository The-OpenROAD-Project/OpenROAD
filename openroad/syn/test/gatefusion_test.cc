// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <memory>
#include <sstream>
#include <string>

#include "flow/opt_gatefusion.h"
#include "gtest/gtest.h"
#include "sta/Liberty.hh"
#include "sta/Network.hh"
#include "syn/ir/Bundle.h"
#include "syn/ir/Graph.h"
#include "syn/ir/Instance.h"
#include "syn/synthesis.h"
#include "tst/fixture.h"

// ABC ships its own main() that wins over gtest_main when linked in.
// Provide our own to force the gtest entry point.
int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace syn {

namespace {

class GateFusionTest : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    Fixture::SetUp();
    readLiberty(
        getFilePath("_main/openroad/syn/test/gatefusion_test_cells.lib"));
    synthesis_ = std::make_unique<Synthesis>(getDb(),
                                             getSta(),
                                             /*resizer=*/nullptr,
                                             getLogger());
  }

  sta::LibertyCell* cell(const char* name)
  {
    return getSta()->network()->findLibertyCell(name);
  }

  std::unique_ptr<Synthesis> synthesis_;
};

// GROUND_ORNOT is the cheapest cell shaped like ORNOT2, but one of its literals
// is a ground pin, so it must not be picked over ORNOT2.
TEST_F(GateFusionTest, IgnoresCellWhoseFunctionReadsGroundPin)
{
  ASSERT_NE(cell("GROUND_ORNOT"), nullptr);

  Graph g;
  const Bundle a = g.add<Input>("a", 1);
  const Bundle b = g.add<Input>("b", 1);
  const Bundle inv = g.add<Target>(cell("INV"), b);
  const Bundle either = g.add<Target>(cell("OR2"), a.concat(inv));
  g.add<Output>("y", either);

  gateFusionOpt(g, getSta()->network(), getLogger(), *synthesis_);

  std::ostringstream os;
  g.dump(os);
  EXPECT_EQ(os.str(), R"(%3:1 = input "a"
%4:1 = input "b"
%5:0 = output "y" %6
%6:1 = target "ORNOT2" {
  input "A" = %3
  input "B" = %4
  %6:1 = output "Y"
}
)");
}

}  // namespace

}  // namespace syn

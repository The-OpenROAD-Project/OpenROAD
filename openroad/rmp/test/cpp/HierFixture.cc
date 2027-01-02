// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2027-2027, The OpenROAD Authors

#include "HierFixture.h"

#include <string>
#include <vector>

#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "sta/NetworkClass.hh"
#include "sta/Units.hh"
#include "tst/IntegratedFixture.h"
#include "tst/loaded_design.h"

namespace rmp {

HierFixture::HierFixture()
    : tst::IntegratedFixture(tst::Technology::kNangate45,
                             "_main/openroad/rmp/test/"),
      restructure_(&logger_, sta_.get(), db_.get(), &resizer_, &ep_)
{
}

void HierFixture::readDesign(const std::string& verilog_file, const char* top)
{
  block_ = tst::readVerilogAndLink(getFilePath(test_root_path_ + verilog_file),
                                   top,
                                   /*hierarchy=*/true,
                                   db_.get(),
                                   sta_.get(),
                                   &logger_,
                                   lib_);

  sta::PinSet clk_pins(db_network_);
  clk_pins.insert(db_network_->dbToSta(block_->findBTerm("clk")));
  const double period = sta_->units()->timeUnit()->userToSta(0.2);
  sta_->makeClock("clk",
                  clk_pins,
                  /*add_to_pins=*/false,
                  period,
                  sta::FloatSeq{0, static_cast<float>(period / 2)},
                  /*comment=*/"",
                  sta_->cmdMode());
}

void HierFixture::expectInstancesNamedByModule()
{
  for (odb::dbInst* inst : block_->getInsts()) {
    const std::string name = inst->getName();
    const odb::dbModInst* mod_inst = inst->getModule()->getModInst();
    if (mod_inst == nullptr) {
      EXPECT_EQ(name.find('/'), std::string::npos) << name;
    } else {
      const std::string path = mod_inst->getHierarchicalName() + "/";
      EXPECT_TRUE(name.starts_with(path)) << name << " in " << path;
    }
  }
}

std::vector<odb::dbITerm*> HierFixture::portDrivers(const odb::dbModule* module,
                                                    const char* port)
{
  std::vector<odb::dbITerm*> drivers;
  const odb::dbModNet* mod_net = module->findModBTerm(port)->getModNet();
  for (odb::dbITerm* iterm : mod_net->getITerms()) {
    if (iterm->getIoType() == odb::dbIoType::OUTPUT) {
      drivers.push_back(iterm);
    }
  }
  return drivers;
}

}  // namespace rmp

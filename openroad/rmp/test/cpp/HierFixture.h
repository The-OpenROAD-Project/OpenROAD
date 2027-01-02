// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2027-2027, The OpenROAD Authors

#pragma once

#include <string>
#include <vector>

#include "odb/db.h"
#include "rmp/Restructure.h"
#include "tst/IntegratedFixture.h"

namespace rmp {

// A design of the rmp test directory that is linked with hierarchy, and
// checks on the netlist that a command leaves behind.
class HierFixture : public tst::IntegratedFixture
{
 protected:
  HierFixture();

  // Reads a netlist of the test directory, links it with hierarchy, and
  // gives its port clk a clock.
  void readDesign(const std::string& verilog_file, const char* top);

  // Each instance of a module is named under the path of the module.
  void expectInstancesNamedByModule();

  // The pins of instances that drive the hierarchical net of a module port.
  static std::vector<odb::dbITerm*> portDrivers(const odb::dbModule* module,
                                                const char* port);

  Restructure restructure_;
};

}  // namespace rmp

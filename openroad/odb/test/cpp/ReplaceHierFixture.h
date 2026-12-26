// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors
#pragma once

#include <string>
#include <string_view>

#include "db_sta/dbNetwork.hh"
#include "odb/db.h"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "tst/IntegratedFixture.h"
#include "utl/Logger.h"

namespace odb {

// A hierarchical design read from Verilog, with timing, for
// dbModInst::swapMaster (replace_hier_module) tests.
class ReplaceHierFixture : public tst::IntegratedFixture
{
 protected:
  ReplaceHierFixture()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/odb/test/")
  {
  }

  // Read cpp/<verilog_file>, link top hierarchically, and check every swap
  // with the swap sanity checker.
  void load(const std::string& verilog_file)
  {
    readVerilogAndSetup(verilog_file);
    logger_.setDebugLevel(utl::ODB, "replace_design_check_sanity", 1);
  }

  // Whether the top block itself holds a module of that name, not counting
  // the child blocks dbBlock::findModule also searches.
  bool ownsModule(const char* name) const
  {
    for (dbModule* module : block_->getModules()) {
      if (std::string_view(module->getName()) == name) {
        return true;
      }
    }
    return false;
  }

  // The flat net name on an instance pin, e.g. "outer/b2/A", or "" if none.
  std::string netOf(const char* pin) const
  {
    dbITerm* iterm = block_->findITerm(pin);
    if (iterm == nullptr || iterm->getNet() == nullptr) {
      return "";
    }
    return iterm->getNet()->getName();
  }

  // Setup slack at an instance input pin.
  float slack(const char* pin)
  {
    dbITerm* iterm = block_->findITerm(pin);
    sta::Vertex* vertex
        = sta_->graph()->pinLoadVertex(db_network_->dbToSta(iterm));
    return sta_->slack(vertex, sta::MinMax::max());
  }
};

}  // namespace odb

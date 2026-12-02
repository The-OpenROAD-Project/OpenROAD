// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "tst/IntegratedFixture.h"

namespace rsz {

namespace {

constexpr int kDriverCount = 1000;
constexpr int kLoadsPerDriver = 4;
constexpr int kDieSizeUm = 1000;
constexpr int kMinLoadXUm = 100;
constexpr int kLoadSpanUm = 900;

}  // namespace

class RebufferDesign : public tst::IntegratedFixture
{
 public:
  RebufferDesign()
      : tst::IntegratedFixture(Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

  // Rebuffers kDriverCount port-driven inverters that each drive distant flops,
  // and returns every instance with its master, location and nets.
  std::vector<std::string> rebuffer(const int threads)
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip, "top");
    const int um = block_->getDbUnitsPerMicron();
    block_->setDieArea(odb::Rect(0, 0, kDieSizeUm * um, kDieSizeUm * um));
    sta_->postReadDef(block_);
    odb::dbBoolProperty::create(block_, "rebuffer_size_driver", true);
    makeBTerm(block_, "clk");
    for (int i = 0; i < kDriverCount; i++) {
      const std::string in = "in" + std::to_string(i);
      const std::string out = "n" + std::to_string(i);
      const int y = i * um;
      makeBTerm(
          block_,
          in.c_str(),
          {.bpins = {{.layer_name = "metal1", .rect = {0, y, 10, y + 10}}}});
      makeInst(block_,
               db_->findMaster("INV_X1"),
               ("d" + out).c_str(),
               {.location = {0, y},
                .status = odb::dbPlacementStatus::PLACED,
                .iterms = {{in.c_str(), "A"}, {out.c_str(), "ZN"}}});
      for (int k = 0; k < kLoadsPerDriver; k++) {
        makeInst(
            block_,
            db_->findMaster("DFF_X1"),
            (out + "_" + std::to_string(k)).c_str(),
            {.location
             = {(kMinLoadXUm + ((7 * i) + (211 * k)) % kLoadSpanUm) * um, y},
             .status = odb::dbPlacementStatus::PLACED,
             .iterms = {{out.c_str(), "D"}, {"clk", "CK"}}});
      }
    }
    initStaDefaultSdc();
    ep_.setHWireSignalRC(nullptr, sta_->cmdScene(), 5.0e6, 1.6e-10);
    ep_.setVWireSignalRC(nullptr, sta_->cmdScene(), 5.0e6, 1.6e-10);
    resizer_.initBlock();
    ep_.estimateWireParasitics();
    sta_->setThreadCount(threads);
    resizer_.resizeSlackPreamble();
    resizer_.fullyRebuffer(nullptr);

    std::vector<std::string> netlist;
    for (odb::dbInst* inst : block_->getInsts()) {
      std::string line = inst->getName() + " " + inst->getMaster()->getName()
                         + " " + std::to_string(inst->getLocation().x()) + " "
                         + std::to_string(inst->getLocation().y());
      for (odb::dbITerm* iterm : inst->getITerms()) {
        if (iterm->getNet() != nullptr) {
          line += " " + iterm->getNet()->getName();
        }
      }
      netlist.push_back(line);
    }
    return netlist;
  }

 private:
  void TestBody() override {}
};

// Large designs plan the drivers of a timing level in parallel.
TEST(TestRebufferMt, ParallelPlanningMatchesSerial)
{
  const std::vector<std::string> serial = RebufferDesign().rebuffer(1);
  const std::vector<std::string> parallel = RebufferDesign().rebuffer(4);
  EXPECT_GT(serial.size(), 5000);
  EXPECT_EQ(serial, parallel);
}

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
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

constexpr int kStage1Count = 500;
constexpr int kStage2PerStage1 = 2;
constexpr int kLoadsPerDriver = 4;
constexpr int kDieSizeUm = 1000;
constexpr int kStage2XUm = 80;
constexpr int kBufXUm = 400;
constexpr int kMinLoadXUm = 600;
constexpr int kLoadSpanUm = 400;

class RebufferDesign : public tst::IntegratedFixture
{
 public:
  RebufferDesign()
      : tst::IntegratedFixture(Technology::kNangate45,
                               "_main/openroad/rsz/test/")
  {
  }

  // Rebuffers a 2-stage design where each stage-1 inverter drives two stage-2
  // inverters (shared upstream driver for upstreamSideLoadsOk() and cross-level
  // refresh_timing()), and each stage-2 net contains an existing buffer driving
  // half of its flops (for buffer removal). Returns every instance with its
  // master, location and nets.
  std::vector<std::string> rebuffer(const int threads)
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip, "top");
    const int um = block_->getDbUnitsPerMicron();
    block_->setDieArea(odb::Rect(0, 0, kDieSizeUm * um, kDieSizeUm * um));
    sta_->postReadDef(block_);
    odb::dbBoolProperty::create(block_, "rebuffer_size_driver", true);
    makeBTerm(block_, "clk");
    for (int i = 0; i < kStage1Count; i++) {
      const std::string in = "in" + std::to_string(i);
      const std::string mid = "m" + std::to_string(i);
      const int y1 = (i * kStage2PerStage1) * um;
      makeBTerm(
          block_,
          in.c_str(),
          {.bpins = {{.layer_name = "metal1", .rect = {0, y1, 10, y1 + 10}}}});
      makeInst(block_,
               db_->findMaster("INV_X1"),
               ("s1_" + std::to_string(i)).c_str(),
               {.location = {0, y1},
                .status = odb::dbPlacementStatus::PLACED,
                .iterms = {{.net_name = in.c_str(), .term_name = "A"},
                           {.net_name = mid.c_str(), .term_name = "ZN"},},});
      for (int s = 0; s < kStage2PerStage1; s++) {
        const int idx = (i * kStage2PerStage1) + s;
        const int y2 = idx * um;
        const std::string out = "n" + std::to_string(idx);
        const std::string buf_out = "nb" + std::to_string(idx);
        makeInst(block_,
                 db_->findMaster("INV_X1"),
                 ("s2_" + std::to_string(idx)).c_str(),
                 {.location = {kStage2XUm * um, y2},
                  .status = odb::dbPlacementStatus::PLACED,
                  .iterms = {{.net_name = mid.c_str(), .term_name = "A"},
                             {.net_name = out.c_str(), .term_name = "ZN"},},});
        makeInst(block_,
                 db_->findMaster("BUF_X1"),
                 ("b_" + std::to_string(idx)).c_str(),
                 {.location = {kBufXUm * um, y2},
                  .status = odb::dbPlacementStatus::PLACED,
                  .iterms = {{.net_name = out.c_str(), .term_name = "A"},
                             {.net_name = buf_out.c_str(), .term_name = "Z"},},});
        for (int k = 0; k < kLoadsPerDriver; k++) {
          const std::string& load_net = (k < 2) ? out : buf_out;
          makeInst(
              block_,
              db_->findMaster("DFF_X1"),
              (out + "_" + std::to_string(k)).c_str(),
              {.location
               = {(kMinLoadXUm + ((7 * idx) + (211 * k)) % kLoadSpanUm) * um,
                  y2,},
               .status = odb::dbPlacementStatus::PLACED,
               .iterms = {{.net_name = load_net.c_str(), .term_name = "D"},
                          {.net_name = "clk", .term_name = "CK"},},});
        }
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

}  // namespace

// Large multi-stage designs plan each timing level in parallel and match serial
// output across shared-driver sizing, cross-level refresh, and buffer removal.
TEST(TestRebufferMt, ParallelPlanningMatchesSerial)
{
  const std::vector<std::string> serial = RebufferDesign().rebuffer(1);
  const std::vector<std::string> parallel = RebufferDesign().rebuffer(4);
  EXPECT_GT(serial.size(), 5500);
  EXPECT_TRUE(std::ranges::none_of(serial, [](const std::string& line) {
    return line.starts_with("b_0 ");
  }));
  EXPECT_EQ(serial, parallel);
}

}  // namespace rsz

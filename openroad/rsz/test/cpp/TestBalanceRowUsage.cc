// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <string>
#include <vector>

#include "ant/AntennaChecker.hh"
#include "db_sta/dbNetwork.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "est/EstimateParasitics.h"
#include "grt/GlobalRouter.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/Resizer.hh"
#include "sta/Clock.hh"
#include "sta/Delay.hh"
#include "sta/Graph.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/SdcClass.hh"
#include "sta/Transition.hh"
#include "stt/SteinerTreeBuilder.h"
#include "tst/fixture.h"
#include "utl/ServiceRegistry.h"

namespace rsz {
namespace {

class TestBalanceRowUsage : public tst::Fixture
{
 protected:
  static constexpr int kSiteWidth = 200;
  static constexpr int kShortHeight = 2000;
  static constexpr int kTallHeight = 3000;
  static constexpr int kPairHeight = kShortHeight + kTallHeight;
  static constexpr int kPairs = 4;
  static constexpr int kSitesPerRow = 20;

  TestBalanceRowUsage()
      : stt_(&logger_),
        service_registry_(&logger_),
        dp_(db_.get(), &logger_),
        ant_(db_.get(), &logger_),
        grt_(&logger_,
             &service_registry_,
             &stt_,
             db_.get(),
             sta_.get(),
             &ant_,
             &dp_),
        ep_(&logger_, &service_registry_, db_.get(), sta_.get(), &stt_, &grt_),
        resizer_(&logger_, db_.get(), sta_.get(), &stt_, &grt_, &dp_, &ep_)
  {
  }

  void SetUp() override
  {
    const std::string lef_path
        = getFilePath("_main/openroad/rsz/test/cpp/TestBalanceRowUsage.lef");
    const std::string lib_path
        = getFilePath("_main/openroad/rsz/test/cpp/TestBalanceRowUsage.lib");
    lib_ = loadTechAndLib("hyb_tech", "hyb_lib", lef_path);
    ASSERT_NE(lib_, nullptr);
    ASSERT_NE(readLiberty(lib_path), nullptr);

    short_site_ = lib_->findSite("HYB_SHORT_SITE");
    tall_site_ = lib_->findSite("HYB_TALL_SITE");
    pair_site_ = lib_->findSite("HYB_PAIR_SITE");
    ASSERT_NE(short_site_, nullptr);
    ASSERT_NE(tall_site_, nullptr);
    ASSERT_NE(pair_site_, nullptr);
    pair_site_->setRowPattern({
        {.site = short_site_, .orientation = odb::dbOrientType::R0},
        {.site = tall_site_, .orientation = odb::dbOrientType::MX},
    });

    db_->setLogger(&logger_);
    db_network_ = sta_->getDbNetwork();

    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip, "top");
    block_->setDefUnits(1000);

    const int core_w = kSitesPerRow * kSiteWidth;
    const int core_h = kPairs * kPairHeight;
    block_->setDieArea(odb::Rect(0, 0, core_w, core_h));
    for (int p = 0; p < kPairs; ++p) {
      odb::dbRow::create(block_,
                         ("R_SHORT_" + std::to_string(p)).c_str(),
                         short_site_,
                         0,
                         p * kPairHeight,
                         odb::dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kSitesPerRow,
                         kSiteWidth);
      odb::dbRow::create(block_,
                         ("R_TALL_" + std::to_string(p)).c_str(),
                         tall_site_,
                         0,
                         (p * kPairHeight) + kShortHeight,
                         odb::dbOrientType::MX,
                         odb::dbRowDir::HORIZONTAL,
                         kSitesPerRow,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());
    sta_->postReadDef(block_);
  }

  odb::dbBTerm* makePort(const std::string& name, odb::dbIoType io_type)
  {
    odb::dbNet* net = odb::dbNet::create(block_, name.c_str());
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, name.c_str());
    bterm->setIoType(io_type);
    return bterm;
  }

  odb::dbInst* makeInst(const std::string& name,
                        const std::string& master_name,
                        int x,
                        int y,
                        odb::dbPlacementStatus status
                        = odb::dbPlacementStatus::PLACED)
  {
    odb::dbMaster* master = db_->findMaster(master_name.c_str());
    EXPECT_NE(master, nullptr) << master_name;
    odb::dbInst* inst = odb::dbInst::create(block_, master, name.c_str());
    inst->setLocation(x, y);
    inst->setPlacementStatus(status);
    return inst;
  }

  void connect(odb::dbInst* inst, const char* pin, odb::dbNet* net)
  {
    odb::dbITerm* iterm = inst->findITerm(pin);
    ASSERT_NE(iterm, nullptr) << inst->getName() << "/" << pin;
    iterm->connect(net);
  }

  void connectNewChain(odb::dbInst* inst,
                       const std::string& prefix,
                       const char* in_pin,
                       const char* out_pin)
  {
    odb::dbBTerm* in_port = makePort(prefix + "_in", odb::dbIoType::INPUT);
    odb::dbBTerm* out_port = makePort(prefix + "_out", odb::dbIoType::OUTPUT);
    connect(inst, in_pin, in_port->getNet());
    connect(inst, out_pin, out_port->getNet());
  }

  int countBySite(odb::dbSite* site) const
  {
    int count = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->getMaster()->getSite() == site) {
        ++count;
      }
    }
    return count;
  }

  int64_t widthBySite(odb::dbSite* site) const
  {
    int64_t width = 0;
    for (odb::dbInst* inst : block_->getInsts()) {
      if (inst->getMaster()->getSite() == site) {
        width += inst->getMaster()->getWidth();
      }
    }
    return width;
  }

  BalanceRowUsageOptions singleBinOptions(double target_util = 0.85,
                                          bool allow_higher_vt = true) const
  {
    BalanceRowUsageOptions opts;
    opts.target_utilization = target_util;
    opts.bin_size_dbu = 100000;  // Single bin spanning the small test core.
    opts.allow_higher_vt = allow_higher_vt;
    return opts;
  }

  sta::Clock* createClock(const std::string& port_name, float period)
  {
    sta::Pin* clk_pin = db_network_->findPin(port_name);
    EXPECT_NE(clk_pin, nullptr);
    sta::PinSet clk_pins(db_network_);
    clk_pins.insert(clk_pin);
    sta_->makeClock("clk",
                    clk_pins,
                    false,
                    period,
                    {0.0f, period / 2.0f},
                    "",
                    sta_->cmdMode());
    return sta_->cmdMode()->sdc()->findClock("clk");
  }

  void setInputDelay(const std::string& port_name, sta::Clock* clk, float delay)
  {
    sta::Pin* pin = db_network_->findPin(port_name);
    ASSERT_NE(pin, nullptr);
    sta_->setInputDelay(pin,
                        sta::RiseFallBoth::riseFall(),
                        clk,
                        sta::RiseFall::rise(),
                        nullptr,
                        false,
                        false,
                        sta::MinMaxAll::all(),
                        false,
                        delay,
                        sta_->cmdMode()->sdc());
  }

  void setOutputDelay(const std::string& port_name,
                      sta::Clock* clk,
                      float delay)
  {
    sta::Pin* pin = db_network_->findPin(port_name);
    ASSERT_NE(pin, nullptr);
    sta_->setOutputDelay(pin,
                         sta::RiseFallBoth::riseFall(),
                         clk,
                         sta::RiseFall::rise(),
                         nullptr,
                         false,
                         false,
                         sta::MinMaxAll::all(),
                         false,
                         delay,
                         sta_->cmdMode()->sdc());
  }

  stt::SteinerTreeBuilder stt_;
  utl::ServiceRegistry service_registry_;
  dpl::Opendp dp_;
  ant::AntennaChecker ant_;
  grt::GlobalRouter grt_;
  est::EstimateParasitics ep_;
  rsz::Resizer resizer_;

  odb::dbLib* lib_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  sta::dbNetwork* db_network_ = nullptr;
  odb::dbSite* short_site_ = nullptr;
  odb::dbSite* tall_site_ = nullptr;
  odb::dbSite* pair_site_ = nullptr;
};

TEST_F(TestBalanceRowUsage, NoOpWhenUnderTargetUtilization)
{
  // Short supply = 4 * 20 = 80 sites; place 20 short inverters (40 sites = 50%)
  // and 5 tall inverters (10 sites = 12.5%). Under 85% target -> zero swaps.
  for (int i = 0; i < 20; ++i) {
    odb::dbInst* inst
        = makeInst("s" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    connectNewChain(inst, "s" + std::to_string(i), "A", "ZN");
  }
  for (int i = 0; i < 5; ++i) {
    odb::dbInst* inst
        = makeInst("t" + std::to_string(i), "HYB_INV_T1_LVT", 0, kShortHeight);
    connectNewChain(inst, "t" + std::to_string(i), "A", "ZN");
  }

  resizer_.balanceRowUsage(singleBinOptions(0.85));
  EXPECT_EQ(countBySite(short_site_), 20);
  EXPECT_EQ(countBySite(tall_site_), 5);
}

TEST_F(TestBalanceRowUsage, RelievesShortOverflowAndAccountsForMultiRowDemand)
{
  // Short supply = 80 sites; 4 multi-row DFFs (width 8 sites each) consume 32
  // short sites + 32 tall sites. Adding 30 short inverters (60 sites) pushes
  // total short demand to 92 sites (115% > 85%), even though 1-row short cells
  // alone (60 sites = 75%) would appear under target.
  odb::dbBTerm* clk_port = makePort("clk", odb::dbIoType::INPUT);
  for (int i = 0; i < 4; ++i) {
    odb::dbInst* ff = makeInst(
        "ff" + std::to_string(i), "HYB_DFF_PAIR_LVT", 0, i * kPairHeight);
    connect(ff, "CP", clk_port->getNet());
    connectNewChain(ff, "ff" + std::to_string(i), "D", "Q");
  }
  for (int i = 0; i < 30; ++i) {
    odb::dbInst* inv
        = makeInst("inv" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    connectNewChain(inv, "inv" + std::to_string(i), "A", "ZN");
  }

  resizer_.balanceRowUsage(singleBinOptions(0.85));

  // Multi-row DFFs must stay untouched on pair_site_.
  EXPECT_EQ(countBySite(pair_site_), 4);
  // Short demand (32 from DFFs + 1-row short cells) must drop to <= 85% (68
  // sites = 13600 DBU -> 1-row short width <= 7200 DBU, i.e. <= 18 cells).
  EXPECT_LE(countBySite(short_site_), 18);
  EXPECT_GE(countBySite(tall_site_), 12);
}

TEST_F(TestBalanceRowUsage, BidirectionalRelievesTallOverflow)
{
  // Tall supply = 80 sites; place 46 tall inverters (92 sites = 115%) and
  // 5 short inverters (10 sites = 12.5%). Must swap tall -> short.
  for (int i = 0; i < 46; ++i) {
    odb::dbInst* inst
        = makeInst("t" + std::to_string(i), "HYB_INV_T1_LVT", 0, kShortHeight);
    connectNewChain(inst, "t" + std::to_string(i), "A", "ZN");
  }
  for (int i = 0; i < 5; ++i) {
    odb::dbInst* inst
        = makeInst("s" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    connectNewChain(inst, "s" + std::to_string(i), "A", "ZN");
  }

  resizer_.balanceRowUsage(singleBinOptions(0.85));
  EXPECT_LE(countBySite(tall_site_), 34);
  EXPECT_GE(countBySite(short_site_), 17);
}

TEST_F(TestBalanceRowUsage, PrefersAreaEfficientSwapsOverBloatedGates)
{
  // Short supply = 80 sites. Place 4 area-shrinking wide gates (width 10 sites
  // each = 40 sites; HYB_WIDE_S_LVT area 4.0 -> HYB_WIDE_T_LVT area 3.6 = -10%)
  // plus 30 small inverters (width 2 sites = 60 sites; area 0.8 -> 1.2 = +50%).
  // Total short demand = 100 sites (125%); relieving to <= 68 sites requires
  // freeing >= 32 sites. All 4 wide gates (40 sites) must be chosen first,
  // leaving all 30 small inverters untouched.
  std::vector<odb::dbInst*> wide_insts;
  for (int i = 0; i < 4; ++i) {
    odb::dbInst* w = makeInst("w" + std::to_string(i), "HYB_WIDE_S_LVT", 0, 0);
    odb::dbBTerm* a = makePort("wa" + std::to_string(i), odb::dbIoType::INPUT);
    odb::dbBTerm* b = makePort("wb" + std::to_string(i), odb::dbIoType::INPUT);
    odb::dbBTerm* z = makePort("wz" + std::to_string(i), odb::dbIoType::OUTPUT);
    connect(w, "A", a->getNet());
    connect(w, "B", b->getNet());
    connect(w, "Z", z->getNet());
    wide_insts.push_back(w);
  }
  std::vector<odb::dbInst*> small_insts;
  for (int i = 0; i < 30; ++i) {
    odb::dbInst* inv
        = makeInst("inv" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    connectNewChain(inv, "inv" + std::to_string(i), "A", "ZN");
    small_insts.push_back(inv);
  }

  resizer_.balanceRowUsage(singleBinOptions(0.85));

  for (odb::dbInst* w : wide_insts) {
    EXPECT_EQ(w->getMaster()->getName(), "HYB_WIDE_T_LVT") << w->getName();
  }
  for (odb::dbInst* inv : small_insts) {
    EXPECT_EQ(inv->getMaster()->getName(), "HYB_INV_S1_LVT") << inv->getName();
  }
}

TEST_F(TestBalanceRowUsage, RespectsBlockagesFixedAndDontTouch)
{
  // Hard blockage removes the right half of the core -> unblocked short supply
  // drops from 80 sites to 40 sites. Place 25 short inverters (50 sites = 125%
  // of unblocked supply) in the unblocked half, marking one FIXED and one
  // dont_touch.
  odb::dbBlockage::create(block_,
                          10 * kSiteWidth,
                          0,
                          kSitesPerRow * kSiteWidth,
                          kPairs * kPairHeight);

  odb::dbInst* fixed_inst = makeInst(
      "fixed_inv", "HYB_INV_S1_LVT", 0, 0, odb::dbPlacementStatus::FIRM);
  connectNewChain(fixed_inst, "fixed_inv", "A", "ZN");

  odb::dbInst* dt_inst = makeInst("dt_inv", "HYB_INV_S1_LVT", 0, 0);
  connectNewChain(dt_inst, "dt_inv", "A", "ZN");
  dt_inst->setDoNotTouch(true);

  for (int i = 0; i < 23; ++i) {
    odb::dbInst* inv
        = makeInst("m" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    connectNewChain(inv, "m" + std::to_string(i), "A", "ZN");
  }

  resizer_.balanceRowUsage(singleBinOptions(0.85));

  // Unblocked supply = 40 sites -> 85% = 34 sites (<= 17 short cells).
  EXPECT_LE(countBySite(short_site_), 17);
  EXPECT_EQ(fixed_inst->getMaster()->getSite(), short_site_);
  EXPECT_EQ(dt_inst->getMaster()->getSite(), short_site_);
}

TEST_F(TestBalanceRowUsage, PreservesCriticalSetupAndMultiFanoutFaninCap)
{
  // Build a critical negative-slack multi-fanout net driven by a high-R weak
  // buffer (HYB_WEAK_S_LVT, marked dont_touch) fanning out to 4 short
  // inverters, where swapping those loads to HYB_INV_T1_LVT doubles their
  // input cap and slows the weak driver dramatically. Put 40 non-critical
  // high-slack short inverters in the same overloaded bin.
  makePort("clk", odb::dbIoType::INPUT);
  odb::dbBTerm* crit_in = makePort("crit_in", odb::dbIoType::INPUT);
  odb::dbInst* weak_drvr = makeInst("weak_drvr", "HYB_WEAK_S_LVT", 0, 0);
  odb::dbNet* crit_net = odb::dbNet::create(block_, "crit_net");
  connect(weak_drvr, "A", crit_in->getNet());
  connect(weak_drvr, "Z", crit_net);
  weak_drvr->setDoNotTouch(true);

  // Critical path branch through a fixed/dont_touch load whose delay does not
  // benefit from sibling swaps, plus 4 movable sibling loads on crit_net.
  odb::dbInst* crit_victim = makeInst("crit_victim", "HYB_INV_S1_LVT", 0, 0);
  odb::dbBTerm* crit_out = makePort("crit_out", odb::dbIoType::OUTPUT);
  connect(crit_victim, "A", crit_net);
  connect(crit_victim, "ZN", crit_out->getNet());
  crit_victim->setDoNotTouch(true);

  std::vector<odb::dbInst*> crit_siblings;
  for (int i = 0; i < 4; ++i) {
    odb::dbInst* sib
        = makeInst("sib" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    odb::dbBTerm* out
        = makePort("sib_out" + std::to_string(i), odb::dbIoType::OUTPUT);
    connect(sib, "A", crit_net);
    connect(sib, "ZN", out->getNet());
    crit_siblings.push_back(sib);
  }

  // Non-critical short inverters pushing total short demand to 92 sites (115%).
  for (int i = 0; i < 40; ++i) {
    odb::dbInst* slack_inv
        = makeInst("slack" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    connectNewChain(slack_inv, "slack" + std::to_string(i), "A", "ZN");
  }

  sta::Clock* clk = createClock("clk", 1.0e-9f);
  // Make crit_in -> crit_out negative slack while all slack* paths have large
  // positive slack (~ +0.9 ns).
  setInputDelay("crit_in", clk, 0.50e-9f);
  setOutputDelay("crit_out", clk, 0.35e-9f);
  for (int i = 0; i < 4; ++i) {
    setOutputDelay("sib_out" + std::to_string(i), clk, 0.0f);
  }
  for (int i = 0; i < 40; ++i) {
    setInputDelay("slack" + std::to_string(i) + "_in", clk, 0.0f);
    setOutputDelay("slack" + std::to_string(i) + "_out", clk, 0.0f);
  }

  sta_->updateTiming(false);
  const float wns_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  ASSERT_LT(wns_before, 0.0f);

  resizer_.balanceRowUsage(singleBinOptions(0.85));

  sta_->updateTiming(false);
  const float wns_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::max()));
  // Setup WNS must not degrade, and critical multi-fanout sibling loads must
  // not be swapped to higher-cap tall cells.
  EXPECT_GE(wns_after, wns_before - 1.0e-13f);
  for (odb::dbInst* sib : crit_siblings) {
    EXPECT_EQ(sib->getMaster()->getSite(), short_site_) << sib->getName();
  }
  EXPECT_LE(countBySite(short_site_), 34);
}

TEST_F(TestBalanceRowUsage, ProtectsTightHoldAndPrefersHigherVtOnHighSlack)
{
  // Short supply = 80 sites.
  // Path A: FF_launch -> u_hold (HYB_INV_S1_LVT) -> FF_cap.
  //   With FF clk->Q ~0.05ns, S1 delay ~0.055ns, FF hold req 0.04ns:
  //   hold slack ~ 0.05 + 0.055 - 0.04 = +0.065ns? Add output/clock latency or
  //   check exact hold slack: make u_hold tight by setting input delay = 0.00
  //   on hold_in -> u_hold -> FF_cap so arrival ~0.055 vs hold 0.04 (+0.015ns)!
  //   Swapping u_hold to fast HYB_INV_T1_LVT (~0.022ns) would drop arrival to
  //   0.022ns < 0.04ns -> HOLD VIOLATION (-0.018ns)!
  // Path B: 45 high-slack short inverters -> in the overloaded bin, u_hold
  //   must not break hold, and high-slack swaps must pick HYB_INV_T1_HVT
  //   (5x lower leakage, timing-neutral) over HYB_INV_T1_LVT!
  odb::dbBTerm* clk_port = makePort("clk", odb::dbIoType::INPUT);
  odb::dbBTerm* hold_in = makePort("hold_in", odb::dbIoType::INPUT);
  odb::dbInst* u_hold = makeInst("u_hold", "HYB_INV_S1_LVT", 0, 0);
  odb::dbInst* ff_cap = makeInst("ff_cap", "HYB_DFF_PAIR_LVT", 0, 0);
  odb::dbNet* hold_d = odb::dbNet::create(block_, "hold_d");
  odb::dbBTerm* ff_q_out = makePort("ff_q_out", odb::dbIoType::OUTPUT);
  connect(u_hold, "A", hold_in->getNet());
  connect(u_hold, "ZN", hold_d);
  connect(ff_cap, "CP", clk_port->getNet());
  connect(ff_cap, "D", hold_d);
  connect(ff_cap, "Q", ff_q_out->getNet());

  std::vector<odb::dbInst*> high_slack_insts;
  for (int i = 0; i < 45; ++i) {
    odb::dbInst* inv
        = makeInst("hs" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    connectNewChain(inv, "hs" + std::to_string(i), "A", "ZN");
    high_slack_insts.push_back(inv);
  }

  sta::Clock* clk = createClock("clk", 2.0e-9f);
  setInputDelay("hold_in", clk, 0.0f);
  setOutputDelay("ff_q_out", clk, 0.0f);
  for (int i = 0; i < 45; ++i) {
    setInputDelay("hs" + std::to_string(i) + "_in", clk, 0.0f);
    setOutputDelay("hs" + std::to_string(i) + "_out", clk, 0.0f);
  }

  sta_->updateTiming(false);
  const float hold_before
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::min()));
  ASSERT_GE(hold_before, 0.0f);
  ASSERT_LT(hold_before, 0.03e-9f);

  resizer_.balanceRowUsage(singleBinOptions(0.85, /*allow_higher_vt=*/true));

  sta_->updateTiming(false);
  const float hold_after
      = sta::delayAsFloat(sta_->worstSlack(sta::MinMax::min()));
  // Hold must remain non-negative (u_hold must not swap to fast T1_LVT).
  EXPECT_GE(hold_after, -1.0e-13f);
  EXPECT_NE(u_hold->getMaster()->getName(), "HYB_INV_T1_LVT");

  // Swapped high-slack inverters should prefer lower-leakage HYB_INV_T1_HVT.
  int hvt_count = 0;
  int lvt_tall_count = 0;
  for (odb::dbInst* inv : high_slack_insts) {
    if (inv->getMaster()->getName() == "HYB_INV_T1_HVT") {
      ++hvt_count;
    } else if (inv->getMaster()->getName() == "HYB_INV_T1_LVT") {
      ++lvt_tall_count;
    }
  }
  EXPECT_GT(hvt_count, 0);
  EXPECT_EQ(lvt_tall_count, 0);
}

TEST_F(TestBalanceRowUsage, RespectsClockNetworkAndKeepVtOption)
{
  // Clock buffer clk_buf on the clock network + 45 movable short inverters.
  // With allow_higher_vt = false, clk_buf must never swap, and every swapped
  // data inverter must remain LVT (HYB_INV_T1_LVT, never HVT).
  odb::dbBTerm* clk_port = makePort("clk", odb::dbIoType::INPUT);
  odb::dbInst* clk_buf = makeInst("clk_buf", "HYB_BUF_S_LVT", 0, 0);
  odb::dbNet* clk_leaf = odb::dbNet::create(block_, "clk_leaf");
  connect(clk_buf, "A", clk_port->getNet());
  connect(clk_buf, "Z", clk_leaf);

  odb::dbInst* ff = makeInst("ff0", "HYB_DFF_PAIR_LVT", 0, 0);
  connect(ff, "CP", clk_leaf);
  connectNewChain(ff, "ff0", "D", "Q");

  std::vector<odb::dbInst*> data_insts;
  for (int i = 0; i < 45; ++i) {
    odb::dbInst* inv
        = makeInst("d" + std::to_string(i), "HYB_INV_S1_LVT", 0, 0);
    connectNewChain(inv, "d" + std::to_string(i), "A", "ZN");
    data_insts.push_back(inv);
  }

  sta::Clock* clk = createClock("clk", 2.0e-9f);
  setInputDelay("ff0_in", clk, 0.0f);
  setOutputDelay("ff0_out", clk, 0.0f);
  for (int i = 0; i < 45; ++i) {
    setInputDelay("d" + std::to_string(i) + "_in", clk, 0.0f);
    setOutputDelay("d" + std::to_string(i) + "_out", clk, 0.0f);
  }

  resizer_.balanceRowUsage(singleBinOptions(0.85, /*allow_higher_vt=*/false));

  EXPECT_EQ(clk_buf->getMaster()->getName(), "HYB_BUF_S_LVT");
  int tall_lvt = 0;
  int tall_hvt = 0;
  for (odb::dbInst* inv : data_insts) {
    if (inv->getMaster()->getName() == "HYB_INV_T1_LVT") {
      ++tall_lvt;
    } else if (inv->getMaster()->getName() == "HYB_INV_T1_HVT") {
      ++tall_hvt;
    }
  }
  EXPECT_GT(tall_lvt, 0);
  EXPECT_EQ(tall_hvt, 0);
}

TEST_F(TestBalanceRowUsage, ProtectsOutputMaxCapDrv)
{
  // Tall-overloaded bin (tall supply = 80 sites):
  // - u_heavy_buf (HYB_BUF_T_LVT, max_cap = 0.80) drives an output port with
  //   0.20 pF load, which exceeds HYB_BUF_S_LVT's max_cap = 0.10 pF!
  // - 45 lightly loaded HYB_INV_T1_LVT cells (90 sites + 3 = 93 sites = 116%).
  // u_heavy_buf must NOT swap to HYB_BUF_S_LVT, while light tall cells swap
  // to short to relieve the tall overflow.
  makePort("clk", odb::dbIoType::INPUT);
  odb::dbInst* heavy
      = makeInst("u_heavy_buf", "HYB_BUF_T_LVT", 0, kShortHeight);
  connectNewChain(heavy, "heavy", "A", "Z");

  for (int i = 0; i < 45; ++i) {
    odb::dbInst* inv
        = makeInst("t" + std::to_string(i), "HYB_INV_T1_LVT", 0, kShortHeight);
    connectNewChain(inv, "t" + std::to_string(i), "A", "ZN");
  }

  sta::Clock* clk = createClock("clk", 2.0e-9f);
  setInputDelay("heavy_in", clk, 0.0f);
  setOutputDelay("heavy_out", clk, 0.0f);
  sta::Port* heavy_out_port = db_network_->findPort(
      db_network_->cell(db_network_->topInstance()), "heavy_out");
  ASSERT_NE(heavy_out_port, nullptr);
  // 0.20 pF = 0.20e-12 F (exceeds HYB_BUF_S_LVT max_cap 0.10 pF).
  sta_->setPortExtPinCap(heavy_out_port,
                         sta::RiseFallBoth::riseFall(),
                         sta::MinMaxAll::all(),
                         0.20e-12f,
                         sta_->cmdMode()->sdc());
  for (int i = 0; i < 45; ++i) {
    setInputDelay("t" + std::to_string(i) + "_in", clk, 0.0f);
    setOutputDelay("t" + std::to_string(i) + "_out", clk, 0.0f);
  }

  resizer_.balanceRowUsage(singleBinOptions(0.85));

  EXPECT_EQ(heavy->getMaster()->getSite(), tall_site_);
  EXPECT_LE(widthBySite(tall_site_), static_cast<int64_t>(68 * kSiteWidth));
}

}  // namespace
}  // namespace rsz

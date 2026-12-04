// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <stdexcept>
#include <string>
#include <vector>

#include "ant/AntennaChecker.hh"
#include "db_sta/dbSta.hh"
#include "dpl/Opendp.h"
#include "grt/GlobalRouter.h"
#include "grt/Rudy.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/dbWireCodec.h"
#include "odb/defin.h"
#include "odb/geom.h"
#include "stt/SteinerTreeBuilder.h"
#include "tst/IntegratedFixture.h"
#include "tst/fixture.h"
#include "utl/ServiceRegistry.h"

namespace grt {
namespace {

class GlobalRouterTest : public tst::IntegratedFixture
{
 protected:
  GlobalRouterTest()
      : tst::IntegratedFixture(tst::IntegratedFixture::Technology::kNangate45,
                               "_main/openroad/grt/test/")
  {
  }

  void SetUp() override
  {
    odb::dbChip* chip = odb::dbChip::create(db_.get(), db_->getTech());
    odb::defin def_reader(db_.get(), &logger_, odb::defin::DEFAULT);
    std::vector<odb::dbLib*> search_libs;
    for (odb::dbLib* lib : db_->getLibs()) {
      search_libs.push_back(lib);
    }
    const std::string def = getFilePath("_main/openroad/grt/test/gcd.def");
    def_reader.readChip(search_libs, def.c_str(), chip);
    block_ = db_->getChip()->getBlock();
    sta_->postReadDef(block_);

    grt_.setMinRoutingLayer(2);
    grt_.setMaxRoutingLayer(10);
  }
};

TEST_F(GlobalRouterTest, DesignIsPlacedChecksSignalNetPins)
{
  EXPECT_TRUE(grt_.designIsPlaced());

  // A signal-net BTerm with no dbBPin (placement status NONE) must report the
  // design as unplaced even before FastRoute initializes db_net_map_.
  odb::dbNet* signal_net = block_->findNet("req_val");
  ASSERT_NE(signal_net, nullptr);
  odb::dbBTerm* bterm = odb::dbBTerm::create(signal_net, "unplaced_port");
  ASSERT_NE(bterm, nullptr);
  EXPECT_FALSE(grt_.designIsPlaced());

  // A dbBPin with UNPLACED status is still unplaced.
  odb::dbBPin* bpin = odb::dbBPin::create(bterm);
  odb::dbTechLayer* metal3 = db_->getTech()->findLayer("metal3");
  ASSERT_NE(metal3, nullptr);
  odb::dbBox::create(bpin, metal3, 0, 0, 100, 100);
  bpin->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);
  EXPECT_FALSE(grt_.designIsPlaced());

  // Placing the pin restores designIsPlaced().
  bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  EXPECT_TRUE(grt_.designIsPlaced());

  // Unplaced BTerms on special supply nets are ignored.
  odb::dbNet* power_net = odb::dbNet::create(block_, "VDD_PORT_NET");
  power_net->setSpecial();
  power_net->setSigType(odb::dbSigType::POWER);
  odb::dbBTerm::create(power_net, "VDD_PORT");
  EXPECT_TRUE(grt_.designIsPlaced());

  // Unconnected BTerms (not attached to any net, skipped by IO placement) are
  // ignored.
  odb::dbNet* temp_net = odb::dbNet::create(block_, "DISCONNECTED_PORT_NET");
  odb::dbBTerm* disconnected_bterm
      = odb::dbBTerm::create(temp_net, "DISCONNECTED_PORT");
  disconnected_bterm->disconnect();
  ASSERT_EQ(disconnected_bterm->getNet(), nullptr);
  EXPECT_TRUE(grt_.designIsPlaced());
}

TEST_F(GlobalRouterTest, RudySkipsUnplacedPinsWhenPinPlacementCheckDisabled)
{
  // BTerm without any dbBPin geometries (previously triggered GRT-0042 because
  // initNets() called findNets() before updating check_pin_placement_).
  odb::dbNet* req_val = block_->findNet("req_val");
  ASSERT_NE(req_val, nullptr);
  odb::dbBTerm::create(req_val, "port_without_bpin");

  // BTerm with an UNPLACED dbBPin (previously triggered GRT-0011).
  odb::dbNet* resp_val = block_->findNet("resp_val");
  ASSERT_NE(resp_val, nullptr);
  odb::dbBTerm* unplaced_bterm
      = odb::dbBTerm::create(resp_val, "port_with_unplaced_bpin");
  odb::dbBPin* bpin = odb::dbBPin::create(unplaced_bterm);
  odb::dbTechLayer* metal3 = db_->getTech()->findLayer("metal3");
  ASSERT_NE(metal3, nullptr);
  odb::dbBox::create(bpin, metal3, 0, 0, 100, 100);
  bpin->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);

  grt::Rudy* rudy = nullptr;
  ASSERT_NO_THROW(rudy = grt_.getRudy());
  ASSERT_NE(rudy, nullptr);
  EXPECT_NO_THROW(rudy->calculateRudy());
  const auto [grid_x, grid_y] = rudy->getGridSize();
  EXPECT_GT(grid_x, 0);
  EXPECT_GT(grid_y, 0);

  // Full global routing still enforces pin placement checks.
  EXPECT_THROW(grt_.globalRoute(), std::runtime_error);
}

odb::dbMaster* cloneMaster(odb::dbLib* lib,
                           odb::dbMaster* src,
                           const char* name,
                           const int pin_dx = 0,
                           const bool add_extra_obs = false,
                           odb::dbTechVia* add_pin_via = nullptr)
{
  odb::dbMaster* dst = odb::dbMaster::create(lib, name);
  dst->setType(src->getType());
  dst->setWidth(src->getWidth());
  dst->setHeight(src->getHeight());
  const odb::Point origin = src->getOrigin();
  dst->setOrigin(origin.getX(), origin.getY());
  if (src->getSite() != nullptr) {
    dst->setSite(src->getSite());
  }
  for (odb::dbBox* obs :
       src->getObstructions(/*include_decomposed_polygons=*/false)) {
    const odb::Rect r = obs->getBox();
    odb::dbBox::create(
        dst, obs->getTechLayer(), r.xMin(), r.yMin(), r.xMax(), r.yMax());
  }
  if (add_extra_obs) {
    odb::dbTechLayer* metal2 = lib->getTech()->findLayer("metal2");
    odb::dbBox::create(dst, metal2, 0, 0, 200, 200);
  }
  bool added_via = false;
  for (odb::dbMTerm* src_mterm : src->getMTerms()) {
    odb::dbMTerm* dst_mterm = odb::dbMTerm::create(dst,
                                                   src_mterm->getConstName(),
                                                   src_mterm->getIoType(),
                                                   src_mterm->getSigType());
    for (odb::dbMPin* src_mpin : src_mterm->getMPins()) {
      odb::dbMPin* dst_mpin = odb::dbMPin::create(dst_mterm);
      for (odb::dbBox* box :
           src_mpin->getGeometry(/*include_decomposed_polygons=*/false)) {
        const odb::Rect r = box->getBox();
        const int dx = src_mterm->getSigType().isSupply() ? 0 : pin_dx;
        odb::dbBox::create(dst_mpin,
                           box->getTechLayer(),
                           r.xMin() + dx,
                           r.yMin(),
                           r.xMax() + dx,
                           r.yMax());
      }
      if (add_pin_via != nullptr && !added_via
          && !src_mterm->getSigType().isSupply()) {
        odb::dbBox::create(dst_mpin, add_pin_via, 100, 100);
        added_via = true;
      }
    }
  }
  dst->setFrozen();
  return dst;
}

void attachDummyWire(odb::dbNet* net, odb::dbTechLayer* layer)
{
  if (net->getWire() != nullptr) {
    return;
  }
  odb::dbWire* wire = odb::dbWire::create(net);
  odb::dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(layer, odb::dbWireType::ROUTED);
  encoder.addPoint(1000, 1000);
  encoder.addPoint(2000, 1000);
  encoder.end();
}

class IncrementalSwapMasterWireTest : public tst::Fixture,
                                      public testing::WithParamInterface<bool>
{
 protected:
  void SetUp() override
  {
    odb::dbLib* lib = loadTechAndLib(
        "nangate45", "nangate45", "_main/test/Nangate45/Nangate45.lef");
    ASSERT_NE(lib, nullptr);
    odb::dbChip* chip = odb::dbChip::create(db_.get(), lib->getTech());
    odb::defin def_reader(db_.get(), &logger_, odb::defin::DEFAULT);
    std::vector<odb::dbLib*> search_libs{lib};
    const std::string def = getFilePath("_main/openroad/grt/test/gcd.def");
    ASSERT_TRUE(def_reader.readChip(search_libs, def.c_str(), chip));
    block_ = chip->getBlock();

    grt_.setMinRoutingLayer(2);
    grt_.setMaxRoutingLayer(10);
  }

  odb::dbBlock* block_ = nullptr;
  utl::ServiceRegistry registry_{&logger_};
  stt::SteinerTreeBuilder stt_{&logger_};
  ant::AntennaChecker ant_{db_.get(), &logger_};
  dpl::Opendp dpl_{db_.get(), &logger_};
  GlobalRouter
      grt_{&logger_, &registry_, &stt_, db_.get(), sta_.get(), &ant_, &dpl_};
};

TEST_P(IncrementalSwapMasterWireTest, PreservesWiresAcrossSameGeometrySwaps)
{
  grt_.setUseCUGR(GetParam());
  grt_.globalRoute(/*save_guides=*/true);

  // Pick a placed standard-cell instance connected to at least two signal nets.
  odb::dbInst* target = nullptr;
  std::vector<odb::dbNet*> target_nets;
  for (odb::dbInst* inst : block_->getInsts()) {
    std::vector<odb::dbNet*> nets;
    for (odb::dbITerm* iterm : inst->getITerms()) {
      odb::dbNet* net = iterm->getNet();
      if (net != nullptr && !net->isSpecial()
          && !net->getSigType().isSupply()) {
        nets.push_back(net);
      }
    }
    if (nets.size() >= 2) {
      target = inst;
      target_nets = std::move(nets);
      break;
    }
  }
  ASSERT_NE(target, nullptr);

  odb::dbMaster* orig_master = target->getMaster();
  odb::dbLib* lib = orig_master->getLib();
  odb::dbMaster* same_geom = cloneMaster(lib, orig_master, "CLONE_SAME_GEOM");
  odb::dbMaster* diff_obs = cloneMaster(
      lib, orig_master, "CLONE_DIFF_OBS", /*pin_dx=*/0, /*add_extra_obs=*/true);
  odb::dbTechVia* tech_via = *db_->getTech()->getVias().begin();
  ASSERT_NE(tech_via, nullptr);
  odb::dbMaster* diff_pin = cloneMaster(lib,
                                        orig_master,
                                        "CLONE_DIFF_PIN",
                                        /*pin_dx=*/200,
                                        /*add_extra_obs=*/false);
  odb::dbMaster* diff_via = cloneMaster(lib,
                                        orig_master,
                                        "CLONE_DIFF_VIA",
                                        /*pin_dx=*/0,
                                        /*add_extra_obs=*/false,
                                        tech_via);
  sta_->postReadLef(nullptr, lib);

  odb::dbTechLayer* metal2 = db_->getTech()->findLayer("metal2");
  ASSERT_NE(metal2, nullptr);
  for (odb::dbNet* net : target_nets) {
    attachDummyWire(net, metal2);
    ASSERT_NE(net->getWire(), nullptr);
  }

  IncrementalGRoute incr(&grt_, block_);

  // 1. Same-geometry master swap (e.g. VT swap) must not dirty nets or drop
  // detailed wires.
  ASSERT_TRUE(target->swapMaster(same_geom));
  EXPECT_TRUE(incr.updateRoutes(/*save_guides=*/false).empty());
  for (odb::dbNet* net : target_nets) {
    EXPECT_NE(net->getWire(), nullptr) << net->getName();
  }

  // 2. Access-point update on a net that still has detailed wires must not
  // dirty the net or destroy its wire.
  odb::dbITerm* routed_iterm = nullptr;
  for (odb::dbITerm* iterm : target->getITerms()) {
    odb::dbNet* net = iterm->getNet();
    if (net != nullptr && !net->isSpecial() && net->getWire() != nullptr) {
      routed_iterm = iterm;
      break;
    }
  }
  ASSERT_NE(routed_iterm, nullptr);
  odb::dbMPin* mpin = *routed_iterm->getMTerm()->getMPins().begin();
  odb::dbAccessPoint* ap = odb::dbAccessPoint::create(block_, mpin, 0);
  ap->setPoint(odb::Point(1000, 1000));
  ap->setLayer(metal2);
  routed_iterm->setAccessPoint(mpin, ap);
  EXPECT_TRUE(incr.updateRoutes(/*save_guides=*/false).empty());
  for (odb::dbNet* net : target_nets) {
    EXPECT_NE(net->getWire(), nullptr) << net->getName();
  }

  // 3. Swapping to a master with different routing obstructions must dirty the
  // nets and drop their stale detailed wires.
  ASSERT_TRUE(target->swapMaster(diff_obs));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    EXPECT_EQ(net->getWire(), nullptr) << net->getName();
  }

  // 4. Restore orig_master first so the next swap differs only in pin geometry
  // (not obstructions), then verify shifted pin geometry drops stale wires.
  ASSERT_TRUE(target->swapMaster(orig_master));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    attachDummyWire(net, metal2);
    ASSERT_NE(net->getWire(), nullptr);
  }
  ASSERT_TRUE(target->swapMaster(diff_pin));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    EXPECT_EQ(net->getWire(), nullptr) << net->getName();
  }

  // 5. Swapping to a master that adds a LEF tech-via box on a pin must also
  // drop stale detailed wires.
  ASSERT_TRUE(target->swapMaster(orig_master));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    attachDummyWire(net, metal2);
    ASSERT_NE(net->getWire(), nullptr);
  }
  ASSERT_TRUE(target->swapMaster(diff_via));
  incr.updateRoutes(/*save_guides=*/false);
  for (odb::dbNet* net : target_nets) {
    EXPECT_EQ(net->getWire(), nullptr) << net->getName();
  }
}

INSTANTIATE_TEST_SUITE_P(RouterEngines,
                         IncrementalSwapMasterWireTest,
                         testing::Values(false, true),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "CUGR" : "FastRoute";
                         });

}  // namespace
}  // namespace grt

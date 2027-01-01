// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

#include "boost/polygon/polygon.hpp"
#include "gtest/gtest.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/dbWireCodec.h"
#include "odb/geom.h"
#include "odb/geom_boost.h"  // IWYU pragma: keep
#include "odb/normalizeWireConnectivity.h"
#include "tst/fixture.h"

namespace odb {
namespace {

class TestWireNormalizer : public tst::Fixture
{
 protected:
  struct InputBumpNet
  {
    dbNet* net;
    dbITerm* receiver_iterm;
    dbITerm* bump_iterm;
    int receiver_x;
    int receiver_y;
    int bump_x;
    int bump_y;
  };

  void SetUp() override
  {
    loadTechAndLib(
        "tech", "Nangate45.lef", "_main/test/Nangate45/Nangate45.lef");
    dbChip* chip = dbChip::create(db_.get(), db_->getTech());
    block_ = dbBlock::create(chip, "top");
  }

  InputBumpNet buildInputBumpNet()
  {
    InputBumpNet bump_net;

    dbInst* bump
        = makeInst(block_,
                   db_->findMaster("INV_X1"),
                   "bump",
                   {
                       .location = {50000, 10000},
                       .status = dbPlacementStatus::PLACED,
                       .iterms = {{.net_name = "net", .term_name = "A"}},
                   });

    // Note that here we could use any type of logical cell.
    dbInst* receiver
        = makeInst(block_,
                   db_->findMaster("INV_X1"),
                   "receiver",
                   {
                       .location = {10000, 10000},
                       .status = dbPlacementStatus::PLACED,
                       .iterms = {{.net_name = "net", .term_name = "A"}},
                   });

    // The bterm associated to the bump has no geometry.
    dbBTerm* bterm
        = makeBTerm(block_, "net", {.io_type = dbIoType::INPUT, .bpins = {}});

    bump_net.net = block_->findNet("net");
    bump_net.receiver_iterm = receiver->findITerm("A");
    bump_net.bump_iterm = bump->findITerm("A");

    dbChipRegion* chip_region = dbChipRegion::create(
        db_->getChip(), "R1", dbChipRegion::Side::FRONT, nullptr);
    dbChipBump* chip_bump = dbChipBump::create(chip_region, bump);
    chip_bump->setNet(bump_net.net);
    chip_bump->setBTerm(bterm);

    bump_net.receiver_iterm->getAvgXY(&bump_net.receiver_x,
                                      &bump_net.receiver_y);
    bump_net.bump_iterm->getAvgXY(&bump_net.bump_x, &bump_net.bump_y);

    return bump_net;
  }

  // A driver and a receiver 40 µm apart.
  void buildDriverReceiverNet()
  {
    makeInst(block_,
             db_->findMaster("INV_X1"),
             "driver",
             {
                 .location = {10000, 10000},
                 .status = dbPlacementStatus::PLACED,
                 .iterms = {{.net_name = "net", .term_name = "ZN"}},
             });
    makeInst(block_,
             db_->findMaster("INV_X1"),
             "receiver",
             {
                 .location = {50000, 10000},
                 .status = dbPlacementStatus::PLACED,
                 .iterms = {{.net_name = "net", .term_name = "A"}},
             });

    net_ = block_->findNet("net");
  }

  void createSimpleHorizontalWire()
  {
    dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
    dbWireEncoder encoder;
    encoder.begin(wire_);
    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(0, 0);
    encoder.addPoint(1000, 0);
    encoder.end();
  }

  //   (driver_x, above_y)                        (receiver_x, above_y)
  //         +--------------- path 1 ----------------+
  //         |                                       |
  //       [ZN]                                     [A]
  //       driver                               receiver
  //         |                                       |
  //         +--------------- path 2 ----------------+
  //   (driver_x, below_y)                        (receiver_x, below_y)
  void createRingWire()
  {
    dbITerm* driver = block_->findInst("driver")->findITerm("ZN");
    dbITerm* receiver = block_->findInst("receiver")->findITerm("A");

    int driver_x, driver_y, receiver_x, receiver_y;
    driver->getAvgXY(&driver_x, &driver_y);
    receiver->getAvgXY(&receiver_x, &receiver_y);

    const int above_y = driver_y + 8000;
    const int below_y = driver_y - 8000;

    dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
    wire_ = dbWire::create(net_);
    dbWireEncoder encoder;
    encoder.begin(wire_);

    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(driver_x, driver_y);
    encoder.addPoint(driver_x, above_y);
    encoder.addPoint(receiver_x, above_y);
    encoder.addPoint(receiver_x, receiver_y);

    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(driver_x, driver_y);
    encoder.addPoint(driver_x, below_y);
    encoder.addPoint(receiver_x, below_y);
    encoder.addPoint(receiver_x, receiver_y);
    encoder.end();
  }

  //                      (meet_x, meet_y + 8000)
  //                               |
  //                               | path 3
  //                               |
  //      +------- path 1 ---------+----------- path 2 -----------+
  //      |                (meet_x, meet_y)                       |
  //    [ZN]                                                     [A]
  //    driver                                               receiver
  void createThreePathsWire()
  {
    dbITerm* driver = block_->findInst("driver")->findITerm("ZN");
    dbITerm* receiver = block_->findInst("receiver")->findITerm("A");

    int driver_x, driver_y, receiver_x, receiver_y;
    driver->getAvgXY(&driver_x, &driver_y);
    receiver->getAvgXY(&receiver_x, &receiver_y);

    const int meet_x = (driver_x + receiver_x) / 2;
    const int meet_y = driver_y + 4000;

    dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
    wire_ = dbWire::create(net_);
    dbWireEncoder encoder;
    encoder.begin(wire_);

    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(driver_x, driver_y);
    encoder.addPoint(driver_x, meet_y);
    encoder.addPoint(meet_x, meet_y);

    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(receiver_x, receiver_y);
    encoder.addPoint(receiver_x, meet_y);
    encoder.addPoint(meet_x, meet_y);

    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(meet_x, meet_y);
    encoder.addPoint(meet_x, meet_y + 8000);
    encoder.end();
  }

  // A metal1 route from the driver to the receiver with a via up to a
  // metal2 stub at its middle, where the route has no point of its own.
  // Returns the via's location.
  Point createWireWithViaStub()
  {
    dbITerm* driver = block_->findInst("driver")->findITerm("ZN");
    dbITerm* receiver = block_->findInst("receiver")->findITerm("A");

    int driver_x, driver_y, receiver_x, receiver_y;
    driver->getAvgXY(&driver_x, &driver_y);
    receiver->getAvgXY(&receiver_x, &receiver_y);

    const Point via_at((driver_x + receiver_x) / 2, driver_y + 4000);

    dbTech* tech = db_->getTech();
    dbTechLayer* metal1 = tech->findLayer("metal1");
    wire_ = dbWire::create(net_);
    dbWireEncoder encoder;
    encoder.begin(wire_);

    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(driver_x, driver_y);
    encoder.addPoint(driver_x, via_at.y());
    encoder.addPoint(receiver_x, via_at.y());
    encoder.addPoint(receiver_x, receiver_y);

    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(via_at.x(), via_at.y());
    encoder.addTechVia(tech->findVia("via1_4"));
    encoder.addPoint(via_at.x(), via_at.y() + 4000);
    encoder.end();
    return via_at;
  }

  // Adds a patch to the wire the way the detailed router writes one: a
  // path of its own, of one point and the patch.
  void appendPatch(const char* layer, const Point origin, const Rect& offsets)
  {
    dbWireEncoder encoder;
    encoder.append(wire_);
    encoder.newPath(db_->getTech()->findLayer(layer), dbWireType::ROUTED);
    encoder.addPoint(origin.x(), origin.y());
    encoder.addRect(
        offsets.xMin(), offsets.yMin(), offsets.xMax(), offsets.yMax());
    encoder.end();
  }

  struct Patch
  {
    std::string layer;
    Rect rect;
    // Whether the patch is all there is on its path.
    bool alone;

    auto operator<=>(const Patch&) const = default;
  };

  // The patches of the wire, in order.
  std::vector<Patch> patchesInWire(dbWire* wire)
  {
    std::vector<Patch> patches;
    dbWireDecoder decoder;
    decoder.begin(wire);
    Point origin;
    int path_points = 0;
    size_t path_first = 0;
    for (dbWireDecoder::OpCode opcode = decoder.next();
         opcode != dbWireDecoder::END_DECODE;
         opcode = decoder.next()) {
      if (opcode == dbWireDecoder::PATH || opcode == dbWireDecoder::JUNCTION
          || opcode == dbWireDecoder::SHORT) {
        path_points = 0;
        path_first = patches.size();
      } else if (opcode == dbWireDecoder::POINT
                 || opcode == dbWireDecoder::TECH_VIA) {
        if (opcode == dbWireDecoder::POINT) {
          int x, y;
          decoder.getPoint(x, y);
          origin = {x, y};
        }
        if (++path_points > 1) {
          for (size_t i = path_first; i < patches.size(); i++) {
            patches[i].alone = false;
          }
        }
      } else if (opcode == dbWireDecoder::RECT) {
        int xlo, ylo, xhi, yhi;
        decoder.getRect(xlo, ylo, xhi, yhi);
        Rect rect(xlo, ylo, xhi, yhi);
        rect.moveDelta(origin.x(), origin.y());
        patches.push_back({
            .layer = decoder.getLayer()->getName(),
            .rect = rect,
            .alone = path_points == 1,
        });
      }
    }
    std::ranges::sort(patches);
    return patches;
  }

  PtrMap<dbITerm, int> itermMarkersInWire(dbWire* wire)
  {
    // Start every terminal at zero, so one that the wire never marks shows
    // up as a count of 0 rather than as a missing key.
    PtrMap<dbITerm, int> markers;
    for (dbITerm* iterm : net_->getITerms()) {
      markers[iterm] = 0;
    }

    dbWireDecoder decoder;
    decoder.begin(wire);
    for (dbWireDecoder::OpCode opcode = decoder.next();
         opcode != dbWireDecoder::END_DECODE;
         opcode = decoder.next()) {
      if (opcode == dbWireDecoder::ITERM) {
        markers[decoder.getITerm()]++;
      }
    }

    return markers;
  }

  // The metal of the wire's segments, which are all on one layer.
  boost::polygon::polygon_90_set_data<int> segmentMetal(dbWire* wire)
  {
    boost::polygon::polygon_90_set_data<int> metal;
    dbWireShapeItr shapes;
    dbShape shape;
    for (shapes.begin(wire); shapes.next(shape);) {
      if (!shape.isVia()) {
        metal.insert(shape.getBox());
      }
    }
    return metal;
  }

  // The parts that the wire's segments cover and the given metal does not,
  // or the other way around.
  std::vector<Rect> segmentMetalDifference(
      dbWire* wire,
      const boost::polygon::polygon_90_set_data<int>& metal)
  {
    using boost::polygon::operators::operator^=;
    boost::polygon::polygon_90_set_data<int> changed = segmentMetal(wire);
    changed ^= metal;
    std::vector<Rect> difference;
    changed.get_rectangles(difference);
    return difference;
  }

  // The shape that the wire gives for a segment's id is the segment.
  void testSegmentsById()
  {
    dbWireShapeItr shapes;
    dbShape shape;
    for (shapes.begin(wire_); shapes.next(shape);) {
      if (!shape.isVia()) {
        dbShape by_id;
        wire_->getShape(shapes.getShapeId(), by_id);
        EXPECT_EQ(by_id.getBox(), shape.getBox());
      }
    }
  }

  void testNormalizedConnectivity()
  {
    EXPECT_TRUE(wire_->hasNormalizedConnectivity());

    const PtrMap<dbITerm, int> markers = itermMarkersInWire(wire_);
    for (dbITerm* iterm : net_->getITerms()) {
      EXPECT_EQ(markers.at(iterm), 1) << iterm->getName();
    }
  }

  dbBlock* block_;
  dbNet* net_{nullptr};
  dbWire* wire_{nullptr};
};

TEST_F(TestWireNormalizer, InputBumpNetWithPatchAtTheBeginning)
{
  const InputBumpNet bump_net = buildInputBumpNet();
  dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
  dbWire* wire = dbWire::create(bump_net.net);

  dbWireEncoder encoder;
  encoder.begin(wire);

  // First path: a lone patch RECT, making a wire point without edges.
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(bump_net.bump_x, bump_net.bump_y);
  encoder.addRect(-70, -70, 70, 70);

  // Second path: a real segment from the receiver pin to the bump pad.
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(bump_net.receiver_x, bump_net.receiver_y);
  encoder.addPoint(bump_net.bump_x, bump_net.bump_y);
  encoder.end();

  normalizeWireConnectivity(&logger_, block_);
  EXPECT_TRUE(wire->hasNormalizedConnectivity());

  dbWireDecoder decoder;
  decoder.begin(bump_net.net->getWire());
  EXPECT_EQ(decoder.next(), dbWireDecoder::PATH);

  // Operation codes of the bump pin.
  EXPECT_EQ(decoder.next(), dbWireDecoder::POINT);
  int x, y;
  decoder.getPoint(x, y);
  EXPECT_EQ(x, bump_net.bump_x);
  EXPECT_EQ(y, bump_net.bump_y);
  EXPECT_EQ(decoder.next(), dbWireDecoder::ITERM);
  EXPECT_EQ(decoder.getITerm(), bump_net.bump_iterm);

  // The patch, kept at the point it was on.
  EXPECT_EQ(decoder.next(), dbWireDecoder::RECT);
  int xlo, ylo, xhi, yhi;
  decoder.getRect(xlo, ylo, xhi, yhi);
  EXPECT_EQ(Rect(xlo, ylo, xhi, yhi), Rect(-70, -70, 70, 70));

  // Operation codes of the receiver.
  EXPECT_EQ(decoder.next(), dbWireDecoder::POINT);
  decoder.getPoint(x, y);
  EXPECT_EQ(x, bump_net.receiver_x);
  EXPECT_EQ(y, bump_net.receiver_y);
  EXPECT_EQ(decoder.next(), dbWireDecoder::ITERM);
  EXPECT_EQ(decoder.getITerm(), bump_net.receiver_iterm);

  EXPECT_EQ(decoder.next(), dbWireDecoder::END_DECODE);
}

// Patches at the two ends of a via, which the route crosses mid-segment:
// each stays on its own layer, on a path with the wire.
TEST_F(TestWireNormalizer, PatchesAtAViaAreKept)
{
  buildDriverReceiverNet();
  const Point via_at = createWireWithViaStub();
  appendPatch("metal1", via_at, {-300, -35, 300, 35});
  appendPatch("metal2", via_at, {-35, -200, 35, 200});
  appendPatch("metal2", via_at, {-35, -400, 35, -200});

  normalizeWireConnectivity(&logger_, block_);
  testNormalizedConnectivity();

  const std::vector<Patch> expected = {
      {
          .layer = "metal1",
          .rect = Rect(via_at.x() - 300,
                       via_at.y() - 35,
                       via_at.x() + 300,
                       via_at.y() + 35),
          .alone = false,
      },
      {
          .layer = "metal2",
          .rect = Rect(via_at.x() - 35,
                       via_at.y() - 400,
                       via_at.x() + 35,
                       via_at.y() - 200),
          .alone = false,
      },
      {
          .layer = "metal2",
          .rect = Rect(via_at.x() - 35,
                       via_at.y() - 200,
                       via_at.x() + 35,
                       via_at.y() + 200),
          .alone = false,
      },
  };
  EXPECT_EQ(patchesInWire(wire_), expected);

  // Normalizing the normalized wire keeps them too.
  normalizeWireConnectivity(&logger_, block_);
  testNormalizedConnectivity();
  EXPECT_EQ(patchesInWire(wire_), expected);
}

// A patch whose origin is no point of the wire stays where it is, written
// from the nearest point of the wire on its layer.
TEST_F(TestWireNormalizer, PatchAwayFromTheWireIsKept)
{
  buildDriverReceiverNet();
  const Point via_at = createWireWithViaStub();
  const Point origin(via_at.x() + 3000, via_at.y() + 3000);
  appendPatch("metal1", origin, {-100, -35, 100, 35});

  normalizeWireConnectivity(&logger_, block_);
  testNormalizedConnectivity();

  const std::vector<Patch> expected = {
      {
          .layer = "metal1",
          .rect = Rect(origin.x() - 100,
                       origin.y() - 35,
                       origin.x() + 100,
                       origin.y() + 35),
          .alone = false,
      },
  };
  EXPECT_EQ(patchesInWire(wire_), expected);
}

TEST_F(TestWireNormalizer, PatchOnALayerWithoutWireIsAnError)
{
  buildDriverReceiverNet();
  const Point via_at = createWireWithViaStub();
  appendPatch("metal3", via_at, {-100, -35, 100, 35});

  EXPECT_THROW(normalizeWireConnectivity(&logger_, block_), std::runtime_error);
}

// The detailed router writes the two segments of a corner on two paths,
// each with its own extension there. Joined into one path, each segment
// keeps its own.
TEST_F(TestWireNormalizer, SegmentsKeepTheirExtensionsAtACorner)
{
  buildDriverReceiverNet();
  int driver_x, driver_y, receiver_x, receiver_y;
  block_->findInst("driver")->findITerm("ZN")->getAvgXY(&driver_x, &driver_y);
  block_->findInst("receiver")
      ->findITerm("A")
      ->getAvgXY(&receiver_x, &receiver_y);
  const int turn_x = (driver_x + receiver_x) / 2;
  const int top_y = driver_y + 8000;
  const int mid_y = driver_y + 4000;

  dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
  wire_ = dbWire::create(net_);
  dbWireEncoder encoder;
  encoder.begin(wire_);
  // No extension where the segment arrives, the default where one leaves.
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(driver_x, driver_y);
  encoder.addPoint(driver_x, top_y, /*ext=*/0);
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(driver_x, top_y);
  encoder.addPoint(turn_x, top_y);
  // The default where the segment arrives, none where one leaves.
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(turn_x, top_y, /*ext=*/0);
  encoder.addPoint(turn_x, mid_y, /*ext=*/200);
  // One extension where the segment arrives, another where one leaves.
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(turn_x, mid_y, /*ext=*/10);
  encoder.addPoint(receiver_x, mid_y);
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(receiver_x, mid_y);
  encoder.addPoint(receiver_x, receiver_y);
  encoder.end();
  const boost::polygon::polygon_90_set_data<int> routed = segmentMetal(wire_);

  normalizeWireConnectivity(&logger_, block_);
  testNormalizedConnectivity();
  EXPECT_EQ(segmentMetalDifference(wire_, routed), std::vector<Rect>());
  testSegmentsById();

  // Normalizing the normalized wire keeps the metal too.
  normalizeWireConnectivity(&logger_, block_);
  testNormalizedConnectivity();
  EXPECT_EQ(segmentMetalDifference(wire_, routed), std::vector<Rect>());
  testSegmentsById();
}

// A path that holds only a zero-length segment cannot repeat its point with
// an extension, so the segment that leaves it with one starts a branch there.
TEST_F(TestWireNormalizer, ExtensionAfterAZeroLengthSegmentStartsABranch)
{
  buildDriverReceiverNet();
  int driver_x, driver_y, receiver_x, receiver_y;
  block_->findInst("driver")->findITerm("ZN")->getAvgXY(&driver_x, &driver_y);
  block_->findInst("receiver")
      ->findITerm("A")
      ->getAvgXY(&receiver_x, &receiver_y);
  const int top_y = driver_y + 8000;

  dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
  wire_ = dbWire::create(net_);
  dbWireEncoder encoder;
  encoder.begin(wire_);
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(driver_x, driver_y, /*ext=*/0);
  encoder.addPoint(driver_x, top_y);
  encoder.addPoint(receiver_x, top_y);
  encoder.addPoint(receiver_x, receiver_y);
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(driver_x, driver_y);
  encoder.addPoint(driver_x, driver_y);
  encoder.end();
  const boost::polygon::polygon_90_set_data<int> routed = segmentMetal(wire_);

  normalizeWireConnectivity(&logger_, block_);
  testNormalizedConnectivity();
  EXPECT_EQ(segmentMetalDifference(wire_, routed), std::vector<Rect>());
  testSegmentsById();

  dbWireDecoder decoder;
  decoder.begin(wire_);
  EXPECT_EQ(decoder.next(), dbWireDecoder::PATH);
  EXPECT_EQ(decoder.next(), dbWireDecoder::POINT);
  EXPECT_EQ(decoder.next(), dbWireDecoder::ITERM);
  EXPECT_EQ(decoder.next(), dbWireDecoder::POINT);
  EXPECT_EQ(decoder.next(), dbWireDecoder::JUNCTION);
  ASSERT_EQ(decoder.next(), dbWireDecoder::POINT_EXT);
  int x, y, ext;
  decoder.getPoint(x, y, ext);
  EXPECT_EQ(Point(x, y), Point(driver_x, driver_y));
  EXPECT_EQ(ext, 0);
}

// One short at each pin; together with the path edges they close one loop.
// Wire loop removal has to break it by dropping a short, and the wire must
// still reach both pins.
TEST_F(TestWireNormalizer, RingOfTwoPaths)
{
  buildDriverReceiverNet();
  createRingWire();

  normalizeWireConnectivity(&logger_, block_);
  testNormalizedConnectivity();
}

// Three paths meet at one point, creating three shorts (one per pair) which
// close a loop on their own before any path edge is in the graph. Short loop
// removal should break it.
TEST_F(TestWireNormalizer, ThreePathsMeetingAtOnePoint)
{
  buildDriverReceiverNet();
  createThreePathsWire();

  normalizeWireConnectivity(&logger_, block_);
  testNormalizedConnectivity();
}

TEST_F(TestWireNormalizer, ReencodedWireIsNotNormalized)
{
  buildDriverReceiverNet();
  wire_ = dbWire::create(net_);

  createSimpleHorizontalWire();
  normalizeWireConnectivity(&logger_, block_);
  ASSERT_TRUE(wire_->hasNormalizedConnectivity());

  createSimpleHorizontalWire();
  EXPECT_FALSE(wire_->hasNormalizedConnectivity());
}

TEST_F(TestWireNormalizer, ParallelMatchesSerialAboveThreshold)
{
  constexpr int kNumNets = 600;
  dbMaster* inv_master = db_->findMaster("INV_X1");
  ASSERT_NE(inv_master, nullptr);
  dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);

  auto populate_nets = [&](std::vector<dbNet*>& nets) {
    nets.reserve(kNumNets);
    for (int i = 0; i < kNumNets; ++i) {
      const int y = i * 4000;
      dbInst* drv = dbInst::create(
          block_, inv_master, ("p_drv_" + std::to_string(i)).c_str());
      drv->setOrigin(0, y);
      drv->setPlacementStatus(dbPlacementStatus::PLACED);

      dbInst* rcv = dbInst::create(
          block_, inv_master, ("p_rcv_" + std::to_string(i)).c_str());
      rcv->setOrigin(10000, y);
      rcv->setPlacementStatus(dbPlacementStatus::PLACED);

      dbNet* net
          = dbNet::create(block_, ("p_net_" + std::to_string(i)).c_str());
      drv->findITerm("ZN")->connect(net);
      rcv->findITerm("A")->connect(net);

      int x1, y1, x2, y2;
      drv->findITerm("ZN")->getAvgXY(&x1, &y1);
      rcv->findITerm("A")->getAvgXY(&x2, &y2);

      dbWire* wire = dbWire::create(net);
      dbWireEncoder encoder;
      encoder.begin(wire);
      encoder.newPath(metal1, dbWireType::ROUTED);
      encoder.addPoint(x1, y1);
      encoder.addPoint(x2, y1);
      encoder.addPoint(x2, y2);
      encoder.end();
      nets.push_back(net);
    }
  };

  std::vector<dbNet*> nets;
  populate_nets(nets);

  // Run parallel normalization (>= 512 nets threshold).
  normalizeWireConnectivity(&logger_, block_, /*num_threads=*/4);

  std::vector<boost::polygon::polygon_90_set_data<int>> parallel_shapes;
  parallel_shapes.reserve(kNumNets);
  for (dbNet* net : nets) {
    dbWire* wire = net->getWire();
    ASSERT_NE(wire, nullptr);
    ASSERT_TRUE(wire->hasNormalizedConnectivity());
    parallel_shapes.push_back(segmentMetal(wire));
  }

  // Re-encode the exact same input wires and run serial 1-thread normalization.
  for (int i = 0; i < kNumNets; ++i) {
    dbNet* net = nets[i];
    dbInst* drv = block_->findInst(("p_drv_" + std::to_string(i)).c_str());
    dbInst* rcv = block_->findInst(("p_rcv_" + std::to_string(i)).c_str());
    int x1, y1, x2, y2;
    drv->findITerm("ZN")->getAvgXY(&x1, &y1);
    rcv->findITerm("A")->getAvgXY(&x2, &y2);
    dbWire* wire = net->getWire();
    dbWireEncoder encoder;
    encoder.begin(wire);
    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(x1, y1);
    encoder.addPoint(x2, y1);
    encoder.addPoint(x2, y2);
    encoder.end();
    ASSERT_FALSE(wire->hasNormalizedConnectivity());
  }

  normalizeWireConnectivity(&logger_, block_, /*num_threads=*/1);
  for (int i = 0; i < kNumNets; ++i) {
    dbWire* wire = nets[i]->getWire();
    ASSERT_TRUE(wire->hasNormalizedConnectivity());
    EXPECT_EQ(segmentMetalDifference(wire, parallel_shapes[i]),
              std::vector<Rect>());
  }
}

TEST_F(TestWireNormalizer, ParallelExceptionLeavesWorkersCleanAndRethrows)
{
  constexpr int kNumNets = 600;
  constexpr int kBadIndex = 123;
  dbMaster* inv_master = db_->findMaster("INV_X1");
  ASSERT_NE(inv_master, nullptr);
  dbTechLayer* metal1 = db_->getTech()->findLayer("metal1");
  dbTechLayer* metal3 = db_->getTech()->findLayer("metal3");
  ASSERT_NE(metal1, nullptr);
  ASSERT_NE(metal3, nullptr);

  dbNet* bad_net = nullptr;
  for (int i = 0; i < kNumNets; ++i) {
    const int y = i * 4000;
    dbInst* drv = dbInst::create(
        block_, inv_master, ("e_drv_" + std::to_string(i)).c_str());
    drv->setOrigin(0, y);
    drv->setPlacementStatus(dbPlacementStatus::PLACED);

    dbInst* rcv = dbInst::create(
        block_, inv_master, ("e_rcv_" + std::to_string(i)).c_str());
    rcv->setOrigin(10000, y);
    rcv->setPlacementStatus(dbPlacementStatus::PLACED);

    dbNet* net = dbNet::create(block_, ("e_net_" + std::to_string(i)).c_str());
    drv->findITerm("ZN")->connect(net);
    rcv->findITerm("A")->connect(net);

    int x1, y1, x2, y2;
    drv->findITerm("ZN")->getAvgXY(&x1, &y1);
    rcv->findITerm("A")->getAvgXY(&x2, &y2);

    dbWire* wire = dbWire::create(net);
    dbWireEncoder encoder;
    encoder.begin(wire);
    encoder.newPath(metal1, dbWireType::ROUTED);
    encoder.addPoint(x1, y1);
    encoder.addPoint(x2, y1);
    encoder.addPoint(x2, y2);
    if (i == kBadIndex) {
      // Patch on a layer with no wire triggers logger_->error() inside worker.
      encoder.newPath(metal3, dbWireType::ROUTED);
      encoder.addPoint(x1, y1);
      encoder.addRect(-100, -35, 100, 35);
      bad_net = net;
    }
    encoder.end();
  }

  EXPECT_THROW(normalizeWireConnectivity(&logger_, block_, /*num_threads=*/4),
               std::runtime_error);

  // Remove the invalid net and confirm parallel normalization succeeds cleanly.
  dbNet::destroy(bad_net);
  normalizeWireConnectivity(&logger_, block_, /*num_threads=*/4);
  for (dbNet* net : block_->getNets()) {
    if (net->getWire()) {
      EXPECT_TRUE(net->getWire()->hasNormalizedConnectivity());
    }
  }
}

}  // namespace
}  // namespace odb

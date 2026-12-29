// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbShape.h"
#include "odb/dbTypes.h"
#include "odb/dbWireCodec.h"
#include "odb/dbWireGraph.h"
#include "odb/lefin.h"
#include "tst/fixture.h"

namespace odb {
namespace {

class OdbMultiPatternedTest : public tst::Fixture
{
 protected:
  void SetUp() override
  {
    lib_ = loadTechAndLib(
        "multipatterned",
        "multipatterned",
        "_main/openroad/odb/test/data/sky130hd/sky130hd_multi_patterned.tlef");

    chip_ = odb::dbChip::create(db_.get(), db_->getTech());
    block_ = odb::dbBlock::create(chip_, "top");
    block_->setDefUnits(lib_->getTech()->getLefUnits());
    block_->setDieArea(odb::Rect(0, 0, 1000, 1000));
  }

  // The width of each of the wire's segments, in order. Reading a
  // segment back by its shape id must give the same box.
  std::vector<int> segmentWidths(dbWire* wire) const;

  // Routes a met2 stub under the rule, a via, and a met3 staircase with
  // enough points that the encoder repeats the rule op along it.
  void encodeStaircase(dbWire* wire, dbTechLayerRule* met2_rule) const;

  static constexpr int kStairSteps = 20;
  static constexpr int kStairSegments = 2 * kStairSteps;

  odb::dbLib* lib_;
  odb::dbChip* chip_;
  odb::dbBlock* block_;
};

std::vector<int> OdbMultiPatternedTest::segmentWidths(dbWire* wire) const
{
  std::vector<int> widths;
  dbWireShapeItr it;
  dbShape shape;
  for (it.begin(wire); it.next(shape);) {
    if (shape.isVia()) {
      continue;
    }
    dbShape by_id;
    wire->getShape(it.getShapeId(), by_id);
    EXPECT_EQ(by_id.getBox(), shape.getBox());
    widths.push_back(shape.getBox().minDXDY());
  }
  return widths;
}

void OdbMultiPatternedTest::encodeStaircase(dbWire* wire,
                                            dbTechLayerRule* met2_rule) const
{
  dbTech* tech = lib_->getTech();
  const int step = 10000;
  dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(tech->findLayer("met2"), dbWireType::ROUTED, met2_rule);
  encoder.addPoint(0, 0);
  encoder.addPoint(0, step);
  encoder.addTechVia(tech->findVia("M2M3_PR"));
  for (int i = 1; i <= kStairSteps; ++i) {
    encoder.addPoint(i * step, i * step);
    encoder.addPoint(i * step, (i + 1) * step);
  }
  encoder.end();
}

TEST_F(OdbMultiPatternedTest, NdrWidth)
{
  dbTechLayer* met1 = lib_->getTech()->findLayer("met1");
  ASSERT_NE(met1, nullptr);

  // Setup an NDR
  dbTechNonDefaultRule* ndr = dbTechNonDefaultRule::create(block_, "ndr");
  dbTechLayerRule* rule = dbTechLayerRule::create(ndr, met1);
  const int width = 42;
  rule->setWidth(width);

  // Apply it to some routing
  dbNet* net = dbNet::create(block_, "net");
  dbWire* wire = dbWire::create(net);
  dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(met1, dbWireType::ROUTED, rule);
  encoder.addPoint(0, 0);
  encoder.addPoint(0, 100000);
  encoder.addPoint(100000, 100000);
  encoder.end();

  // Check the width in both directions is correct
  int shape_cnt = 0;
  odb::dbWireShapeItr it;
  it.begin(wire);
  odb::dbShape shape;
  while (it.next(shape)) {
    EXPECT_EQ(shape.getBox().minDXDY(), width);
    ++shape_cnt;
  }
  EXPECT_EQ(shape_cnt, 2);
}

// A path's non-default rule gives each layer the path runs on its own
// width, and ends with the path.
TEST_F(OdbMultiPatternedTest, ShapeWidthsFollowThePathRule)
{
  dbTech* tech = lib_->getTech();
  dbTechLayer* met2 = tech->findLayer("met2");
  dbTechLayer* met3 = tech->findLayer("met3");
  dbTechVia* via = tech->findVia("M2M3_PR");
  ASSERT_NE(via, nullptr);
  ASSERT_NE(met2->getWidth(), met3->getWidth());

  dbTechNonDefaultRule* ndr = dbTechNonDefaultRule::create(block_, "ndr");
  dbTechLayerRule* met2_rule = dbTechLayerRule::create(ndr, met2);
  met2_rule->setWidth(400);
  dbTechLayerRule::create(ndr, met3)->setWidth(800);

  dbNet* net = dbNet::create(block_, "net");
  dbWire* wire = dbWire::create(net);
  dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(met2, dbWireType::ROUTED, met2_rule);
  encoder.addPoint(0, 0);
  encoder.addPoint(0, 10000);
  encoder.addTechVia(via);
  encoder.addPoint(10000, 10000);
  encoder.newPath(met2, dbWireType::ROUTED);
  encoder.addPoint(0, 50000);
  encoder.addPoint(0, 60000);
  encoder.addTechVia(via);
  encoder.addPoint(10000, 60000);
  encoder.end();

  const std::vector<int> expected = {
      400,
      800,
      static_cast<int>(met2->getWidth()),
      static_cast<int>(met3->getWidth()),
  };
  EXPECT_EQ(segmentWidths(wire), expected);
}

// The rule op that the encoder repeats along a long path names the
// path's first layer; the layer the path is on keeps its own rule.
TEST_F(OdbMultiPatternedTest, ShapeWidthsKeepTheLayerRuleOnALongPath)
{
  dbTech* tech = lib_->getTech();
  dbTechNonDefaultRule* ndr = dbTechNonDefaultRule::create(block_, "ndr");
  dbTechLayerRule* met2_rule
      = dbTechLayerRule::create(ndr, tech->findLayer("met2"));
  met2_rule->setWidth(400);
  dbTechLayerRule::create(ndr, tech->findLayer("met3"))->setWidth(800);

  dbWire* wire = dbWire::create(dbNet::create(block_, "net"));
  encodeStaircase(wire, met2_rule);

  std::vector<int> expected = {400};
  expected.insert(expected.end(), kStairSegments, 800);
  EXPECT_EQ(segmentWidths(wire), expected);
}

// Past a via, a layer that the path's rule doesn't cover takes its own
// widths, the wrong-way one included.
TEST_F(OdbMultiPatternedTest, ShapeWidthsWhereTheRuleHasNoLayer)
{
  dbTech* tech = lib_->getTech();
  dbTechLayer* met3 = tech->findLayer("met3");
  ASSERT_EQ(met3->getDirection(), dbTechLayerDir::HORIZONTAL);
  const int wrong_way_width = 2 * met3->getWidth();
  met3->setWrongWayWidth(wrong_way_width);

  dbTechNonDefaultRule* ndr = dbTechNonDefaultRule::create(block_, "ndr");
  dbTechLayerRule* met2_rule
      = dbTechLayerRule::create(ndr, tech->findLayer("met2"));
  met2_rule->setWidth(400);

  dbWire* wire = dbWire::create(dbNet::create(block_, "net"));
  encodeStaircase(wire, met2_rule);

  std::vector<int> expected = {400};
  for (int i = 0; i < kStairSteps; ++i) {
    expected.push_back(met3->getWidth());
    expected.push_back(wrong_way_width);
  }
  EXPECT_EQ(segmentWidths(wire), expected);
}

TEST_F(OdbMultiPatternedTest, CanColorColoredLayer)
{
  // Arrange
  dbNet* net = dbNet::create(block_, "net0");
  dbTech* tech = lib_->getTech();
  dbTechLayer* met1 = tech->findLayer("met1");
  dbWire* wire = dbWire::create(net);

  // Wire shape
  // (50,50) ----------(color 1)-----------(100,50)

  dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(met1, dbWireType::ROUTED);
  encoder.addPoint(50, 50);
  encoder.setColor(/*mask_color=*/1);
  encoder.addPoint(100, 50);
  encoder.end();

  // Act & Assert
  dbWireDecoder decoder;
  decoder.begin(wire);
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::PATH);
  EXPECT_FALSE(decoder.getColor().has_value());
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  EXPECT_FALSE(decoder.getColor().has_value());
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  const auto color = decoder.getColor();
  ASSERT_TRUE(color.has_value());
  EXPECT_EQ(*color, /*mask_color=*/1);
}

TEST_F(OdbMultiPatternedTest, WireColorIsClearedOnNewPath)
{
  // Arrange
  dbNet* net = dbNet::create(block_, "net0");
  dbTech* tech = lib_->getTech();
  dbTechLayer* met1 = tech->findLayer("met1");
  dbTechVia* met1_met2 = tech->findVia("M1M2_PR_MR");
  dbWire* wire = dbWire::create(net);

  // Wire shape
  //                                       M2
  //                                    (100, 50)--(color 2)---(130,50)
  //                                       |
  //                                       |
  //                                   VIA=(M1M2_PR_MR)
  //                                       |
  //                      M1               |
  // (50,50) ----------(color 1)--------(100,50)(junction_1)

  dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(met1, dbWireType::ROUTED);
  encoder.addPoint(50, 50);
  encoder.setColor(/*mask_color=*/1);
  int junction_1 = encoder.addPoint(100, 50);
  encoder.addTechVia(met1_met2);
  encoder.newPath(junction_1);
  encoder.setColor(/*mask_color=*/2);
  encoder.addPoint(130, 50);
  encoder.end();

  // Act & Assert
  dbWireDecoder decoder;
  decoder.begin(wire);
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::PATH);
  EXPECT_FALSE(decoder.getColor().has_value());
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  EXPECT_FALSE(decoder.getColor().has_value());
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  const auto color1 = decoder.getColor();
  ASSERT_TRUE(color1.has_value());
  EXPECT_EQ(*color1, /*mask_color=*/1);
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::TECH_VIA);
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::JUNCTION);
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  EXPECT_FALSE(decoder.getColor().has_value());
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  const auto color2 = decoder.getColor();
  ASSERT_TRUE(color2.has_value());
  EXPECT_EQ(*color2, /*mask_color=*/2);
}

TEST_F(OdbMultiPatternedTest, WireColorClearedOnNextPoint)
{
  dbNet* net = dbNet::create(block_, "net1");
  dbTech* tech = lib_->getTech();
  dbTechLayer* met1 = tech->findLayer("met1");
  dbWire* wire = dbWire::create(net);

  dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(met1, dbWireType::ROUTED);
  encoder.addPoint(50, 50);
  encoder.setColor(/*mask_color=*/1);
  encoder.addPoint(100, 50);
  encoder.addPoint(150, 50);
  encoder.end();

  dbWireDecoder decoder;
  decoder.begin(wire);
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::PATH);
  EXPECT_FALSE(decoder.getColor().has_value());
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  EXPECT_FALSE(decoder.getColor().has_value());
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  const auto color = decoder.getColor();
  ASSERT_TRUE(color.has_value());
  EXPECT_EQ(*color, /*mask_color=*/1);
  EXPECT_EQ(decoder.next(), dbWireDecoder::OpCode::POINT);
  EXPECT_FALSE(decoder.getColor().has_value());
}

// For a wire with two segments connected by a kColinear junction
// with extensions, check if the shape of the second segment is
// correctly computed.
TEST_F(OdbMultiPatternedTest, GetSegmentWithColinearExtension)
{
  dbTech* tech = lib_->getTech();
  dbTechLayer* metal1 = tech->findLayer("met1");
  ASSERT_NE(metal1, nullptr);

  dbNet* net = dbNet::create(block_, "net");
  dbWire* wire = dbWire::create(net);
  dbWireEncoder encoder;
  encoder.begin(wire);

  // Create segment A.
  const int junction_x = 50000;
  const int junction_y = 10000;
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(0, junction_y);
  const int junction_id = encoder.addPoint(junction_x, junction_y);

  // Create segment B.
  const int extension = 800;
  encoder.newPathExt(junction_id, extension);  // Inserts kColinear junction.
  const int segment_b_length = 500;
  const int segment_b_shape_id
      = encoder.addPoint(junction_x + segment_b_length, junction_y);
  encoder.end();

  dbShape shape;
  wire->getSegment(segment_b_shape_id, shape);

  const int half_width = metal1->getWidth() / 2;
  const odb::Rect expected(junction_x - extension,
                           junction_y - half_width,
                           junction_x + segment_b_length + half_width,
                           junction_y + half_width);

  EXPECT_EQ(shape.getBox(), expected);
}

// Decoding a wire into a dbWireGraph and encoding it back must keep a
// change of variable extension at a colinear junction.
TEST_F(OdbMultiPatternedTest, WireGraphKeepsVariableExtensionChange)
{
  dbTech* tech = lib_->getTech();
  dbTechLayer* metal1 = tech->findLayer("met1");
  ASSERT_NE(metal1, nullptr);

  dbNet* net = dbNet::create(block_, "net");
  dbWire* wire = dbWire::create(net);
  dbWireEncoder encoder;
  encoder.begin(wire);

  const int junction_x = 50000;
  const int junction_y = 10000;
  encoder.newPath(metal1, dbWireType::ROUTED);
  encoder.addPoint(0, junction_y);
  encoder.addPoint(junction_x, junction_y, /*ext=*/300);
  // Same point, new extension for the next segment.
  encoder.addPoint(junction_x, junction_y, /*ext=*/800);
  encoder.addPoint(junction_x + 500, junction_y);
  encoder.end();

  auto get_boxes = [wire] {
    std::vector<Rect> boxes;
    dbWireShapeItr itr;
    dbShape shape;
    for (itr.begin(wire); itr.next(shape);) {
      boxes.push_back(shape.getBox());
    }
    return boxes;
  };

  const std::vector<Rect> before = get_boxes();
  ASSERT_EQ(before.size(), 2);

  dbWireGraph graph;
  graph.decode(wire);
  graph.encode(wire);

  EXPECT_EQ(get_boxes(), before);
}

// The shape iterator gives a patch as a shape and says which one it is.
TEST_F(OdbMultiPatternedTest, ShapeIteratorMarksPatches)
{
  dbTechLayer* met1 = lib_->getTech()->findLayer("met1");
  dbNet* net = dbNet::create(block_, "net");
  dbWire* wire = dbWire::create(net);
  dbWireEncoder encoder;
  encoder.begin(wire);
  encoder.newPath(met1, dbWireType::ROUTED);
  encoder.addPoint(0, 0);
  encoder.addRect(-100, -200, 300, 400);
  encoder.addPoint(10000, 0);
  encoder.end();

  dbWireShapeItr it;
  dbShape shape;
  it.begin(wire);
  ASSERT_TRUE(it.next(shape));
  EXPECT_TRUE(it.isPatch());
  EXPECT_EQ(shape.getBox(), Rect(-100, -200, 300, 400));
  ASSERT_TRUE(it.next(shape));
  EXPECT_FALSE(it.isPatch());
  EXPECT_FALSE(it.next(shape));
}

}  // namespace
}  // namespace odb

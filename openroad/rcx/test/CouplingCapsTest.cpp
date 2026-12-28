// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cmath>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "rcx/extRCap.h"
#include "utl/Logger.h"

namespace rcx {
namespace {

struct TestNet
{
  odb::dbNet* net;
  odb::dbCapNode* source;
  odb::dbCapNode* target;
  odb::dbRSeg* rseg;
};

class CouplingCapsTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    db_ = odb::dbDatabase::create();
    db_->setLogger(&logger_);
    odb::dbTech* tech = odb::dbTech::create(db_, "tech");
    odb::dbChip* chip = odb::dbChip::create(db_, tech, "chip");
    block_ = odb::dbBlock::create(chip, "block");
    block_->setCornerCount(kCornerCount);
    extractor_.init(db_, &logger_);
    extractor_.setBlockFromChip(chip);
  }

  void TearDown() override { odb::dbDatabase::destroy(db_); }

  TestNet makeNet(const char* name, uint32_t node_base)
  {
    odb::dbNet* net = odb::dbNet::create(block_, name);
    return makeNetOn(net, node_base);
  }

  TestNet makeNetOn(odb::dbNet* net, uint32_t node_base)
  {
    odb::dbCapNode* source = odb::dbCapNode::create(net, node_base, true);
    odb::dbCapNode* target = odb::dbCapNode::create(net, node_base + 1, true);
    odb::dbRSeg* rseg = odb::dbRSeg::create(net, 0, 0, 0, true);
    rseg->setSourceNode(source->getId());
    rseg->setTargetNode(target->getId());
    return {net, source, target, rseg};
  }

  static void expectConnected(odb::dbCCSeg* seg,
                              odb::dbCapNode* node1,
                              odb::dbCapNode* node2)
  {
    ASSERT_NE(seg, nullptr);
    const bool forward
        = seg->getSourceCapNode() == node1 && seg->getTargetCapNode() == node2;
    const bool reverse
        = seg->getSourceCapNode() == node2 && seg->getTargetCapNode() == node1;
    EXPECT_TRUE(forward || reverse);
  }

  static constexpr int kCornerCount = 2;
  utl::Logger logger_;
  odb::dbDatabase* db_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  extMain extractor_;
};

TEST_F(CouplingCapsTest, SplitsCrossNetCouplingBetweenSegmentEnds)
{
  TestNet a = makeNet("a", 1);
  TestNet b = makeNet("b", 3);

  CouplingCaps caps = extractor_.createCouplingCaps(a.rseg, b.rseg);
  ASSERT_FALSE(caps.empty());
  ASSERT_NE(caps.source, nullptr);
  ASSERT_NE(caps.target, nullptr);
  ASSERT_NE(caps.source, caps.target);
  expectConnected(caps.source, a.source, b.source);
  expectConnected(caps.target, a.target, b.target);

  EXPECT_NEAR(extractor_.addCouplingCaps(caps, 0, 10.0), 10.0, 1e-4);
  EXPECT_NEAR(caps.source->getCapacitance(0), 5.0, 1e-4);
  EXPECT_NEAR(caps.target->getCapacitance(0), 5.0, 1e-4);
  EXPECT_NEAR(a.net->getTotalCouplingCap(0), 10.0, 1e-4);
  EXPECT_NEAR(b.net->getTotalCouplingCap(0), 10.0, 1e-4);

  EXPECT_NEAR(extractor_.addCouplingCaps(caps, 1, 20.0), 20.0, 1e-4);
  EXPECT_NEAR(caps.source->getCapacitance(1), 10.0, 1e-4);
  EXPECT_NEAR(caps.target->getCapacitance(1), 10.0, 1e-4);
  EXPECT_NEAR(caps.source->getCapacitance(0), 5.0, 1e-4);

  // Recreating the pair reuses the existing caps and accumulates.
  CouplingCaps reused = extractor_.createCouplingCaps(a.rseg, b.rseg);
  EXPECT_EQ(reused.source, caps.source);
  EXPECT_EQ(reused.target, caps.target);
  EXPECT_NEAR(extractor_.addCouplingCaps(reused, 0, 2.0), 12.0, 1e-4);
  EXPECT_NEAR(caps.source->getCapacitance(0), 6.0, 1e-4);
  EXPECT_NEAR(caps.target->getCapacitance(0), 6.0, 1e-4);
}

TEST_F(CouplingCapsTest, SameNetCouplingKeepsTargetSegment)
{
  odb::dbNet* net = odb::dbNet::create(block_, "same");
  TestNet a = makeNetOn(net, 1);
  TestNet b = makeNetOn(net, 3);

  CouplingCaps caps = extractor_.createCouplingCaps(a.rseg, b.rseg);
  ASSERT_FALSE(caps.empty());
  EXPECT_EQ(caps.source, nullptr);
  ASSERT_NE(caps.target, nullptr);
  expectConnected(caps.target, a.target, b.target);

  EXPECT_NEAR(extractor_.addCouplingCaps(caps, 0, 10.0), 10.0, 1e-4);
  EXPECT_NEAR(caps.target->getCapacitance(0), 10.0, 1e-4);
}

TEST_F(CouplingCapsTest, MissingSourceFallsBackToTargetSegment)
{
  TestNet a = makeNet("a", 1);
  TestNet b = makeNet("b", 3);
  a.rseg->setSourceNode(0);

  CouplingCaps caps = extractor_.createCouplingCaps(a.rseg, b.rseg);
  ASSERT_FALSE(caps.empty());
  EXPECT_EQ(caps.source, nullptr);
  ASSERT_NE(caps.target, nullptr);
  expectConnected(caps.target, a.target, b.target);

  EXPECT_NEAR(extractor_.addCouplingCaps(caps, 0, 10.0), 10.0, 1e-4);
  EXPECT_NEAR(caps.target->getCapacitance(0), 10.0, 1e-4);
}

TEST_F(CouplingCapsTest, NullSegmentHasNoCoupling)
{
  TestNet b = makeNet("b", 1);
  CouplingCaps caps = extractor_.createCouplingCaps(nullptr, b.rseg);
  EXPECT_TRUE(caps.empty());
  EXPECT_DOUBLE_EQ(extractor_.addCouplingCaps(caps, 0, 10.0), 0.0);
  EXPECT_DOUBLE_EQ(extractor_.addCouplingCaps(nullptr, b.rseg, 0, 10.0), 0.0);
}

TEST_F(CouplingCapsTest, NetGndTotalCapIncludesRootCoupling)
{
  TestNet a = makeNet("a", 1);
  odb::dbRSeg* zero_rseg = odb::dbRSeg::create(a.net, 0, 0, 0, true);
  zero_rseg->setTargetNode(a.source->getId());
  TestNet b = makeNet("b", 3);

  CouplingCaps caps = extractor_.createCouplingCaps(a.rseg, b.rseg);
  ASSERT_FALSE(caps.empty());
  ASSERT_NE(caps.source, nullptr);
  extractor_.addCouplingCaps(caps, 0, 10.0);

  double gnd[2] = {};
  double total[2] = {};
  a.net->getGndTotalCap(gnd, total, 1.0);
  EXPECT_NEAR(total[0], 10.0, 1e-4);
}

}  // namespace
}  // namespace rcx

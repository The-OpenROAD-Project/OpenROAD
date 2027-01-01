// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdlib>
#include <optional>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "stt/SteinerTreeBuilder.h"
#include "stt/pd.h"
#include "tst/db_fixture.h"
#include "tst/logger_checks.h"
#include "tst/physical_builder.h"
#include "utl/Logger.h"

namespace stt {
namespace {

using std::vector;

struct Net
{
  vector<int> x;
  vector<int> y;
};

// Eleven pins, driver 0.  Prim-Dijkstra at alpha 0.3 returns a tree that
// checkTree rejects.
Net rejectedByCheckTree()
{
  return {
      .x = {0, 9, 1, 12, 14, 15, 2, 4, 19, 0, 15},
      .y = {10, 2, 17, 14, 6, 12, 14, 14, 3, 9, 0},
  };
}

// Prim-Dijkstra at alpha 0.3 returns a valid tree that is longer than the
// Steiner tree for these pins.
Net primDijkstraLongerThanFlute()
{
  return {.x = {10, 50, 10, 90, 40}, .y = {30, 10, 10, 50, 90}};
}

int treeLength(const Tree& tree)
{
  int length = 0;
  for (const Branch& branch : tree.branch) {
    const Branch& neighbor = tree.branch[branch.n];
    length += std::abs(branch.x - neighbor.x) + std::abs(branch.y - neighbor.y);
  }
  return length;
}

void expectSameTree(const Tree& actual, const Tree& expected)
{
  ASSERT_EQ(actual.deg, expected.deg);
  ASSERT_EQ(actual.length, expected.length);
  ASSERT_EQ(actual.branchCount(), expected.branchCount());
  for (int i = 0; i < actual.branchCount(); ++i) {
    EXPECT_EQ(actual.branch[i].x, expected.branch[i].x);
    EXPECT_EQ(actual.branch[i].y, expected.branch[i].y);
    EXPECT_EQ(actual.branch[i].n, expected.branch[i].n);
  }
}

class SteinerTreeBuilderTest : public ::testing::Test
{
 protected:
  utl::Logger logger_;
  SteinerTreeBuilder builder_{&logger_};
};

TEST_F(SteinerTreeBuilderTest, ZeroAlphaIsFlute)
{
  const Net net = primDijkstraLongerThanFlute();
  const Tree tree = builder_.makeSteinerTree(net.x, net.y, 0, 0.0f);
  expectSameTree(tree, builder_.flute(net.x, net.y, 3));
}

TEST_F(SteinerTreeBuilderTest, PositiveAlphaIsPrimDijkstra)
{
  const Net net = primDijkstraLongerThanFlute();
  const Tree pd = pdr::primDijkstra(net.x, net.y, 0, 0.3f, &logger_);
  ASSERT_TRUE(builder_.checkTree(pd));

  const Tree tree = builder_.makeSteinerTree(net.x, net.y, 0, 0.3f);
  expectSameTree(tree, pd);
  EXPECT_GT(tree.length, builder_.flute(net.x, net.y, 3).length);
}

TEST_F(SteinerTreeBuilderTest, DefaultAlphaSelectsBuilder)
{
  const Net net = primDijkstraLongerThanFlute();
  builder_.setAlpha(0.0f);
  expectSameTree(builder_.makeSteinerTree(net.x, net.y, 0),
                 builder_.flute(net.x, net.y, 3));

  builder_.setAlpha(0.3f);
  expectSameTree(builder_.makeSteinerTree(net.x, net.y, 0),
                 pdr::primDijkstra(net.x, net.y, 0, 0.3f, &logger_));
}

TEST_F(SteinerTreeBuilderTest, RejectedPrimDijkstraFallsBackToFlute)
{
  const Net net = rejectedByCheckTree();
  const Tree pd = pdr::primDijkstra(net.x, net.y, 0, 0.3f, &logger_);
  ASSERT_FALSE(builder_.checkTree(pd));

  const Tree tree = builder_.makeSteinerTree(net.x, net.y, 0, 0.3f);
  expectSameTree(tree, builder_.flute(net.x, net.y, 3));
  EXPECT_TRUE(builder_.checkTree(tree));
}

TEST_F(SteinerTreeBuilderTest, TwoPinNet)
{
  const vector<int> x = {10, 40};
  const vector<int> y = {20, 60};
  for (const float alpha : {0.0f, 0.3f}) {
    const Tree tree = builder_.makeSteinerTree(x, y, 0, alpha);
    EXPECT_EQ(tree.deg, 2);
    EXPECT_EQ(tree.length, 70);
    EXPECT_EQ(treeLength(tree), 70);
  }
}

// Degree 9 is the largest handled by the lookup table.
TEST_F(SteinerTreeBuilderTest, NinePinGrid)
{
  vector<int> x;
  vector<int> y;
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      x.push_back(i * 10);
      y.push_back(j * 10);
    }
  }
  for (const float alpha : {0.0f, 0.3f}) {
    const Tree tree = builder_.makeSteinerTree(x, y, 4, alpha);
    EXPECT_EQ(tree.deg, 9);
    EXPECT_EQ(tree.length, 80);
    EXPECT_EQ(treeLength(tree), 80);
    EXPECT_TRUE(builder_.checkTree(tree));
  }
}

TEST_F(SteinerTreeBuilderTest, CheckTreeRejectsCrossingBranches)
{
  // (0,5)-(10,5) crosses (5,0)-(5,10) and they share no corner.
  Tree tree;
  tree.deg = 4;
  tree.length = 20;
  tree.branch = {
      {.x = 0, .y = 5, .n = 1},
      {.x = 10, .y = 5, .n = 1},
      {.x = 5, .y = 0, .n = 3},
      {.x = 5, .y = 10, .n = 3},
  };
  EXPECT_FALSE(builder_.checkTree(tree));
}

TEST_F(SteinerTreeBuilderTest, CheckTreeAcceptsBranchesSharingCorner)
{
  Tree tree;
  tree.deg = 3;
  tree.length = 20;
  tree.branch = {
      {.x = 0, .y = 0, .n = 1},
      {.x = 10, .y = 0, .n = 1},
      {.x = 10, .y = 10, .n = 1},
  };
  EXPECT_TRUE(builder_.checkTree(tree));
}

TEST_F(SteinerTreeBuilderTest, CheckTreeSkipsHighFanout)
{
  Tree tree;
  tree.deg = 101;
  tree.length = 20;
  tree.branch = {
      {.x = 0, .y = 5, .n = 1},
      {.x = 10, .y = 5, .n = 1},
      {.x = 5, .y = 0, .n = 3},
      {.x = 5, .y = 10, .n = 3},
  };
  EXPECT_TRUE(builder_.checkTree(tree));
}

class SteinerTreeBuilderDbTest : public tst::DbFixture
{
 protected:
  void SetUp() override
  {
    tech_ = tst::makeTech(getDb());
    m1_ = tst::addRoutingLayer(tech_, "M1");
    lib_ = tst::makeLib(getDb(), tech_);
    block_ = tst::makeBlock(getDb(), tech_);
    master_ = tst::makeMaster(lib_,
                              "BUF",
                              1000,
                              1000,
                              {
                                  {
                                      .name = "A",
                                      .io_type = odb::dbIoType::INPUT,
                                      .layer = m1_,
                                      .rect = {0, 0, 100, 100},
                                  },
                                  {
                                      .name = "Y",
                                      .io_type = odb::dbIoType::OUTPUT,
                                      .layer = m1_,
                                      .rect = {900, 0, 1000, 100},
                                  },
                              });
  }

  odb::dbBTerm* addBTerm(odb::dbNet* net,
                         const char* name,
                         std::optional<odb::Rect> pin_rect = std::nullopt,
                         odb::dbPlacementStatus status
                         = odb::dbPlacementStatus::PLACED)
  {
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, name);
    EXPECT_NE(bterm, nullptr);
    if (pin_rect.has_value()) {
      odb::dbBPin* pin = odb::dbBPin::create(bterm);
      odb::dbBox::create(pin, m1_, *pin_rect);
      pin->setPlacementStatus(status);
    }
    return bterm;
  }

  odb::dbTech* tech_{nullptr};
  odb::dbTechLayer* m1_{nullptr};
  odb::dbLib* lib_{nullptr};
  odb::dbBlock* block_{nullptr};
  odb::dbMaster* master_{nullptr};
  SteinerTreeBuilder builder_{&logger_};
};

TEST_F(SteinerTreeBuilderDbTest, MinHpwlAlphaErrorsOnBTermWithoutBPin)
{
  auto [net] = makeNets(block_, "n1");
  addBTerm(net, "p1");
  builder_.setMinHPWLAlpha(1, 0.3f);

  const Net pins = primDijkstraLongerThanFlute();
  EXPECT_LOGGER_ERROR(builder_.makeSteinerTree(net, pins.x, pins.y, 0),
                      "STT-0005");
}

TEST_F(SteinerTreeBuilderDbTest, MinHpwlAlphaErrorsOnUnplacedBTerm)
{
  auto [net] = makeNets(block_, "n1");
  addBTerm(
      net, "p1", odb::Rect{0, 0, 100, 100}, odb::dbPlacementStatus::UNPLACED);
  builder_.setMinHPWLAlpha(1, 0.3f);

  const Net pins = primDijkstraLongerThanFlute();
  EXPECT_LOGGER_ERROR(builder_.makeSteinerTree(net, pins.x, pins.y, 0),
                      "STT-0005");
}

TEST_F(SteinerTreeBuilderDbTest, MinHpwlAlphaErrorsOnUnplacedITerm)
{
  makeInst(block_,
           master_,
           "u1",
           {
               .location = {0, 0},
               .status = odb::dbPlacementStatus::UNPLACED,
               .iterms = {{.net_name = "n1", .term_name = "A"}},
           });
  odb::dbNet* net = block_->findNet("n1");
  ASSERT_NE(net, nullptr);
  builder_.setMinHPWLAlpha(1, 0.3f);

  const Net pins = primDijkstraLongerThanFlute();
  EXPECT_LOGGER_ERROR(builder_.makeSteinerTree(net, pins.x, pins.y, 0),
                      "STT-0004");
}

TEST_F(SteinerTreeBuilderDbTest, MinHpwlAlphaSelectsAlgorithmByPlacedBTermHpwl)
{
  auto [net] = makeNets(block_, "n1");
  // Pin centers at (50, 50) and (1050, 2050) -> HPWL = 1000 + 2000 = 3000.
  addBTerm(net, "p1", odb::Rect{0, 0, 100, 100});
  addBTerm(net, "p2", odb::Rect{1000, 2000, 1100, 2100});

  const Net pins = primDijkstraLongerThanFlute();
  builder_.setAlpha(0.0f);

  builder_.setMinHPWLAlpha(3001, 0.3f);
  expectSameTree(builder_.makeSteinerTree(net, pins.x, pins.y, 0),
                 builder_.flute(pins.x, pins.y, 3));

  builder_.setMinHPWLAlpha(3000, 0.3f);
  expectSameTree(builder_.makeSteinerTree(net, pins.x, pins.y, 0),
                 pdr::primDijkstra(pins.x, pins.y, 0, 0.3f, &logger_));
}

TEST_F(SteinerTreeBuilderDbTest, NetAlphaAndMinFanoutAlphaPrecedence)
{
  auto [net] = makeNets(block_, "n1");
  addBTerm(net, "p1", odb::Rect{0, 0, 100, 100});
  addBTerm(net, "p2", odb::Rect{200, 0, 300, 100});
  addBTerm(net, "p3", odb::Rect{400, 0, 500, 100});

  const Net pins = primDijkstraLongerThanFlute();
  builder_.setAlpha(0.0f);

  // 3 terminals -> fanout (termCount - 1) == 2.
  builder_.setMinFanoutAlpha(3, 0.3f);
  expectSameTree(builder_.makeSteinerTree(net, pins.x, pins.y, 0),
                 builder_.flute(pins.x, pins.y, 3));

  builder_.setMinFanoutAlpha(2, 0.3f);
  expectSameTree(builder_.makeSteinerTree(net, pins.x, pins.y, 0),
                 pdr::primDijkstra(pins.x, pins.y, 0, 0.3f, &logger_));

  // Per-net alpha overrides min_fanout_alpha.
  builder_.setNetAlpha(net, 0.0f);
  expectSameTree(builder_.makeSteinerTree(net, pins.x, pins.y, 0),
                 builder_.flute(pins.x, pins.y, 3));
}

}  // namespace
}  // namespace stt

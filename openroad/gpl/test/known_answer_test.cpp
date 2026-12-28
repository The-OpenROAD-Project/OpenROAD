// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Global placement on synthetic designs built so that the good placement is
// known in advance, checked for the structure the placer must recover. Each
// connected design runs with and without initial placement; without it,
// every cell starts at the core center and Nesterov placement alone has to
// find the structure.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <string>
#include <vector>

#include "gpl/Replace.h"
#include "gpl_design_builder.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "ppl/IOPlacer.h"
#include "tst/fixture.h"

namespace gpl {
namespace {

// Each value's rank in v, with ties given their mean rank.
std::vector<double> ranks(const std::vector<double>& v)
{
  std::vector<std::size_t> order(v.size());
  std::iota(order.begin(), order.end(), 0);
  std::ranges::sort(order, [&](const std::size_t a, const std::size_t b) {
    return v[a] < v[b];
  });
  std::vector<double> rank(v.size());
  for (std::size_t first = 0; first < order.size();) {
    std::size_t last = first;
    while (last + 1 < order.size() && v[order[last + 1]] == v[order[first]]) {
      ++last;
    }
    for (std::size_t k = first; k <= last; ++k) {
      rank[order[k]] = (first + last) / 2.0;
    }
    first = last + 1;
  }
  return rank;
}

// Spearman rank correlation: 1 when b increases with a.
double spearman(const std::vector<double>& a, const std::vector<double>& b)
{
  const std::vector<double> ra = ranks(a);
  const std::vector<double> rb = ranks(b);
  const double mean = (a.size() - 1) / 2.0;
  double cov = 0;
  double var_a = 0;
  double var_b = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    cov += (ra[i] - mean) * (rb[i] - mean);
    var_a += (ra[i] - mean) * (ra[i] - mean);
    var_b += (rb[i] - mean) * (rb[i] - mean);
  }
  return cov / std::sqrt(var_a * var_b);
}

odb::Point center(odb::dbInst* inst)
{
  return inst->getBBox()->getBox().center();
}

class KnownAnswerTest : public tst::Fixture
{
 protected:
  PlaceResult place(const PlaceOptions& options)
  {
    Replace replace{
        db_.get(), sta_.get(), nullptr, nullptr, nullptr, nullptr, &logger_};
    return replace.doPlace(1, options);
  }
};

class ConnectedTest : public KnownAnswerTest,
                      public testing::WithParamInterface<bool>
{
 protected:
  PlaceResult place()
  {
    PlaceOptions options;
    if (!GetParam()) {
      options.initialPlaceMaxIter = 0;
    }
    return KnownAnswerTest::place(options);
  }
};

// A chain between IOs at mid height on the left and right die edges lines
// up between them in chain order.
TEST_P(ConnectedTest, ChainLinesUpInOrder)
{
  DesignBuilder builder(db_.get());
  const std::vector<odb::dbInst*> chain = makeChain(builder, 20);

  EXPECT_EQ(place().stop, PlaceStop::kConverged);

  std::vector<double> order;
  std::vector<double> x;
  for (std::size_t i = 0; i < chain.size(); ++i) {
    order.push_back(i);
    x.push_back(center(chain[i]).x());
    EXPECT_LE(std::abs(center(chain[i]).y() - builder.core().yCenter()),
              DesignBuilder::kRowHeight)
        << chain[i]->getName();
  }
  EXPECT_GT(spearman(order, x), 0.95);
}

// A lattice whose boundary cells are tied to IOs at matching places on the
// die edges is placed as a lattice: column order along x, row order along y.
// The cells cover 60% of the core.
TEST_P(ConnectedTest, LatticeKeepsItsShape)
{
  DesignBuilder builder(db_.get(), /*cell_sites=*/6);
  const std::vector<std::vector<odb::dbInst*>> lattice
      = makeLattice(builder, 10, 10);

  EXPECT_EQ(place().stop, PlaceStop::kConverged);

  std::vector<double> column;
  std::vector<double> row;
  std::vector<double> x;
  std::vector<double> y;
  for (std::size_t i = 0; i < lattice.size(); ++i) {
    for (std::size_t j = 0; j < lattice[i].size(); ++j) {
      column.push_back(i);
      row.push_back(j);
      x.push_back(center(lattice[i][j]).x());
      y.push_back(center(lattice[i][j]).y());
    }
  }
  EXPECT_GT(spearman(column, x), 0.95);
  EXPECT_GT(spearman(row, y), 0.95);

  // Ordered is not enough: the lattice must also spread over the core.
  odb::Rect extent;
  extent.mergeInit();
  for (const std::vector<odb::dbInst*>& column_cells : lattice) {
    for (odb::dbInst* inst : column_cells) {
      extent.merge(inst->getBBox()->getBox());
    }
  }
  const odb::Rect core = builder.core();
  // Measured 0.88 of the core width and 0.92 of its height.
  EXPECT_GT(extent.dx(), 0.8 * core.dx());
  EXPECT_GT(extent.dy(), 0.8 * core.dy());
}

// Two lattices with no nets between them, anchored to opposite die edges,
// end up on their anchors' sides of the core, apart from each other.
TEST_P(ConnectedTest, UnrelatedClustersStayApart)
{
  DesignBuilder builder(db_.get());
  const TwoClusters clusters = makeTwoClusters(builder, 5);

  EXPECT_EQ(place().stop, PlaceStop::kConverged);

  const int middle = builder.core().xCenter();
  auto bbox = [](const std::vector<odb::dbInst*>& cells) {
    odb::Rect box;
    box.mergeInit();
    for (odb::dbInst* inst : cells) {
      box.merge(inst->getBBox()->getBox());
    }
    return box;
  };
  for (odb::dbInst* inst : clusters.left) {
    EXPECT_LT(center(inst).x(), middle) << inst->getName();
  }
  for (odb::dbInst* inst : clusters.right) {
    EXPECT_GT(center(inst).x(), middle) << inst->getName();
  }
  const odb::Rect left = bbox(clusters.left);
  const odb::Rect right = bbox(clusters.right);
  const int64_t shared
      = left.overlaps(right) ? left.intersect(right).area() : 0;
  EXPECT_LT(shared, 0.1 * std::min(left.area(), right.area()));
}

INSTANTIATE_TEST_SUITE_P(Placement,
                         ConnectedTest,
                         testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return std::string(info.param ? "WithInitialPlace"
                                                         : "NesterovOnly");
                         });

// Checks that cells, together 60% of the core, fill it evenly: the cell area
// in each tile of a 4 x 4 grid over the core is within 0.5 to 1.5 times the
// mean. Each tile covers 2 x 2 of gpl's 8 x 8 density bins, the grid its
// overflow is measured on; tiles that cut across bins see unevenness the
// overflow target allows.
void expectEvenlySpread(const std::vector<odb::dbInst*>& cells,
                        const odb::Rect& core)
{
  constexpr int kTiles = 4;
  const int width = core.dx() / kTiles;
  const int height = core.dy() / kTiles;
  std::vector<double> used(static_cast<std::size_t>(kTiles) * kTiles);
  for (odb::dbInst* inst : cells) {
    const odb::Rect box = inst->getBBox()->getBox();
    for (int tx = 0; tx < kTiles; ++tx) {
      for (int ty = 0; ty < kTiles; ++ty) {
        const odb::Rect tile(core.xMin() + tx * width,
                             core.yMin() + ty * height,
                             core.xMin() + (tx + 1) * width,
                             core.yMin() + (ty + 1) * height);
        if (tile.overlaps(box)) {
          used[tx * kTiles + ty] += tile.intersect(box).area();
        }
      }
    }
  }
  const double mean
      = std::accumulate(used.begin(), used.end(), 0.0) / used.size();
  for (std::size_t t = 0; t < used.size(); ++t) {
    EXPECT_GT(used[t], 0.5 * mean) << "tile " << t;
    EXPECT_LT(used[t], 1.5 * mean) << "tile " << t;
  }
}

// Cells on no nets, piled up in the lower-left corner of the core, are
// spread by Nesterov placement's density force alone until every part of
// the core holds about the same cell area. Measured 0.76 to 1.29 times the
// mean tile area.
TEST_F(KnownAnswerTest, DensitySpreadsUnconnectedCells)
{
  constexpr int kCellSites = 6;
  DesignBuilder builder(db_.get(), kCellSites);
  const std::vector<odb::dbInst*> cells = makeUnconnected(builder, 100);
  const odb::Rect core = builder.core();
  // A 10 x 10 pile of overlapping cells, a half cell wide and a quarter row
  // apart, covering the lower-left third of the core in each direction.
  constexpr int kPerRow = 10;
  constexpr int kStepX = kCellSites * DesignBuilder::kSiteWidth / 2;
  constexpr int kStepY = DesignBuilder::kRowHeight / 4;
  for (std::size_t k = 0; k < cells.size(); ++k) {
    cells[k]->setLocation(core.xMin() + (k % kPerRow) * kStepX,
                          core.yMin() + (k / kPerRow) * kStepY);
    cells[k]->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  PlaceOptions options;
  options.initialPlaceMaxIter = 0;
  options.uniformTargetDensityMode = true;
  EXPECT_EQ(place(options).stop, PlaceStop::kConverged);
  expectEvenlySpread(cells, core);
}

// Unplaced cells on no nets, through the whole flow: initial placement
// leaves them at the core center, and Nesterov placement spreads them over
// the core. When no net anchors any position, initial placement must still
// hold each cell where it is, not move them all to one point. Measured 0.73
// to 1.21 times the mean tile area.
TEST_F(KnownAnswerTest, UnplacedUnconnectedCellsSpread)
{
  DesignBuilder builder(db_.get(), /*cell_sites=*/6);
  const std::vector<odb::dbInst*> cells = makeUnconnected(builder, 100);

  PlaceOptions options;
  options.uniformTargetDensityMode = true;
  EXPECT_EQ(place(options).stop, PlaceStop::kConverged);
  expectEvenlySpread(cells, builder.core());
}

// Cells on no nets, all saved at one spot in the core's corner, as tie cells
// left unconnected are. Nothing tells them apart, so Nesterov placement can
// separate them only if they start at distinct spots; without the random
// start offsets, so the result doesn't rest on them.
TEST_F(KnownAnswerTest, StackedUnconnectedCellsSpread)
{
  DesignBuilder builder(db_.get(), /*cell_sites=*/6);
  const std::vector<odb::dbInst*> cells = makeUnconnected(builder, 100);
  const odb::Rect core = builder.core();
  for (odb::dbInst* inst : cells) {
    inst->setLocation(core.xMin(), core.yMin());
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  PlaceOptions options;
  options.initialPlaceMaxIter = 0;
  options.initialPlacePerturbationDist = 0;
  options.uniformTargetDensityMode = true;
  EXPECT_EQ(place(options).stop, PlaceStop::kConverged);
  expectEvenlySpread(cells, core);
}

// Tie cells saved at the core's corner, each driving its own output port.
// Placement that skips IOs drops the ports, which leaves every tie net with a
// single pin and no force, so the cells are as interchangeable as unconnected
// ones.
TEST_F(KnownAnswerTest, StackedTieCellsSpreadWhenSkippingIos)
{
  DesignBuilder builder(db_.get(), /*cell_sites=*/6);
  const odb::Rect core = builder.core();
  std::vector<odb::dbInst*> cells;
  constexpr int kCells = 100;
  for (int i = 0; i < kCells; ++i) {
    odb::dbBTerm* port = builder.addIo("out" + std::to_string(i),
                                       DesignBuilder::Edge::kRight,
                                       (i + 0.5) / kCells);
    odb::dbInst* inst = builder.addCell("tie" + std::to_string(i));
    builder.connect(inst, "E", port);
    inst->setLocation(core.xMin(), core.yMin());
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    cells.push_back(inst);
  }

  PlaceOptions options;
  options.skipIoMode = true;
  options.initialPlacePerturbationDist = 0;
  options.uniformTargetDensityMode = true;
  EXPECT_EQ(place(options).stop, PlaceStop::kConverged);
  expectEvenlySpread(cells, core);
}

// Cells on the same nets, between an IO on the left die edge and one on the
// right, are interchangeable: started at one spot, each gets the same
// wirelength and density force as the others. They separate only if they
// start at distinct spots.
TEST_F(KnownAnswerTest, StackedInterchangeableCellsSeparate)
{
  DesignBuilder builder(db_.get(), /*cell_sites=*/6);
  odb::dbBTerm* in = builder.addIo("in", DesignBuilder::Edge::kLeft, 0.5);
  odb::dbBTerm* out = builder.addIo("out", DesignBuilder::Edge::kRight, 0.5);
  std::vector<odb::dbInst*> cells;
  for (int i = 0; i < 100; ++i) {
    odb::dbInst* inst = builder.addCell("c" + std::to_string(i));
    builder.connect(inst, "W", in);
    builder.connect(inst, "E", out);
    cells.push_back(inst);
  }

  // Without initial placement the cells start at the core center.
  PlaceOptions options;
  options.initialPlaceMaxIter = 0;
  options.initialPlacePerturbationDist = 0;
  const PlaceResult result = place(options);
  EXPECT_EQ(result.stop, PlaceStop::kConverged);
  EXPECT_LE(result.overflow, options.overflow);
}

// Under -place_ios, a chain whose only IOs are unplaced reaches no fixed pin,
// so its block of the initial placement matrix is singular. Initial
// placement still lines up the anchored chain and leaves the loose one in
// the core.
TEST_F(KnownAnswerTest, UnanchoredClusterUnderPlaceIos)
{
  using Edge = DesignBuilder::Edge;
  DesignBuilder builder(db_.get());
  const std::vector<odb::dbInst*> chain = makeChain(builder, 11);
  std::vector<odb::dbInst*> loose;
  loose.reserve(5);
  for (int i = 0; i < 5; ++i) {
    loose.push_back(builder.addCell("loose" + std::to_string(i)));
  }
  for (std::size_t i = 1; i < loose.size(); ++i) {
    builder.connect(loose[i - 1], "E", "l" + std::to_string(i));
    builder.connect(loose[i], "W", "l" + std::to_string(i));
  }
  builder.connect(loose.front(), "W", builder.addIo("lin", Edge::kBottom, 0.5));
  builder.connect(loose.back(), "E", builder.addIo("lout", Edge::kTop, 0.5));
  odb::dbBlock* block = builder.block();
  // Unplaced ports are movable under -place_ios.
  for (const char* name : {"lin", "lout"}) {
    const auto bpins = block->findBTerm(name)->getBPins();
    for (odb::dbBPin* bpin :
         std::vector<odb::dbBPin*>(bpins.begin(), bpins.end())) {
      odb::dbBPin::destroy(bpin);
    }
  }
  odb::dbStringProperty::create(block, "placer_config_io_pin_hor_layers", "M1");
  odb::dbStringProperty::create(block, "placer_config_io_pin_ver_layers", "M1");

  PlaceOptions options;
  options.placeIosMode = true;
  ppl::IOPlacer pin_placer{db_.get(), &logger_};
  Replace replace{
      db_.get(), sta_.get(), nullptr, nullptr, &pin_placer, nullptr, &logger_};
  replace.doInitialPlace(1, options);

  for (std::size_t i = 1; i < chain.size(); ++i) {
    EXPECT_LT(center(chain[i - 1]).x(), center(chain[i]).x());
  }
  for (odb::dbInst* inst : loose) {
    EXPECT_TRUE(builder.core().intersects(center(inst))) << inst->getName();
  }
}

// The center of one of an instance's pins.
odb::Point pinCenter(odb::dbInst* inst, const char* pin)
{
  return inst->findITerm(pin)->getBBox().center();
}

// Two chains of two movable cells between fixed cells: one joins E pins to
// W pins left to right, the other N pins to S pins bottom to top.  The gap
// between each chain's fixed ends fits its movable cells exactly, so the only
// placement with zero wirelength puts every pair of joined pins on top of
// each other.  Any positive-weighted quadratic model has that same minimum,
// so initial placement must reach it, as long as it accounts for where each
// pin sits on its cell.
TEST_F(KnownAnswerTest, InitialPlaceLinesUpPinsOnFixedEnds)
{
  DesignBuilder builder(db_.get());
  const odb::Rect core = builder.core();
  const auto fixed = [&](const std::string& name, const int x, const int y) {
    odb::dbInst* inst = builder.addCell(name);
    inst->setLocation(core.xMin() + x, core.yMin() + y);
    inst->setPlacementStatus(odb::dbPlacementStatus::FIRM);
    return inst;
  };
  const auto join = [&](odb::dbInst* from,
                        const char* from_pin,
                        odb::dbInst* to,
                        const char* to_pin,
                        const std::string& net) {
    builder.connect(from, from_pin, net);
    builder.connect(to, to_pin, net);
  };

  // A cell is 800 x 2000 with 100-wide pins at the middle of each side, so
  // its W and E pins are 700 apart and its S and N pins 1900.
  odb::dbInst* left = fixed("left", 2000, 8000);
  odb::dbInst* right = fixed("right", 2000 + 3 * 700, 8000);
  odb::dbInst* bottom = fixed("bottom", 14000, 2000);
  odb::dbInst* top = fixed("top", 14000, 2000 + 3 * 1900);
  odb::dbInst* h0 = builder.addCell("h0");
  odb::dbInst* h1 = builder.addCell("h1");
  odb::dbInst* v0 = builder.addCell("v0");
  odb::dbInst* v1 = builder.addCell("v1");
  join(left, "E", h0, "W", "h_a");
  join(h0, "E", h1, "W", "h_b");
  join(h1, "E", right, "W", "h_c");
  join(bottom, "N", v0, "S", "v_a");
  join(v0, "N", v1, "S", "v_b");
  join(v1, "N", top, "S", "v_c");

  Replace replace{
      db_.get(), sta_.get(), nullptr, nullptr, nullptr, nullptr, &logger_};
  replace.doInitialPlace(1, PlaceOptions{});

  // The solve stops at a tolerance and positions round to DBU.
  constexpr int kTolerance = 10;
  const auto expect_joined =
      [](odb::dbInst* a, const char* a_pin, odb::dbInst* b, const char* b_pin) {
        const odb::Point pa = pinCenter(a, a_pin);
        const odb::Point pb = pinCenter(b, b_pin);
        EXPECT_NEAR(pa.x(), pb.x(), kTolerance)
            << a->getName() << "/" << a_pin << " to " << b->getName() << "/"
            << b_pin;
        EXPECT_NEAR(pa.y(), pb.y(), kTolerance)
            << a->getName() << "/" << a_pin << " to " << b->getName() << "/"
            << b_pin;
      };
  expect_joined(left, "E", h0, "W");
  expect_joined(h0, "E", h1, "W");
  expect_joined(h1, "E", right, "W");
  expect_joined(bottom, "N", v0, "S");
  expect_joined(v0, "N", v1, "S");
  expect_joined(v1, "N", top, "S");
}

// Cells on no nets have empty rows in the initial placement matrix. They
// stay at the core center and do not disturb the solve for the chain.
TEST_F(KnownAnswerTest, InitialPlaceKeepsCellsOnNoNets)
{
  DesignBuilder builder(db_.get());
  const std::vector<odb::dbInst*> chain = makeChain(builder, 11);
  // makeUnconnected's names would collide with the chain's.
  std::vector<odb::dbInst*> unconnected;
  unconnected.reserve(3);
  for (int i = 0; i < 3; ++i) {
    unconnected.push_back(builder.addCell("spare" + std::to_string(i)));
  }

  PlaceOptions options;
  Replace replace{
      db_.get(), sta_.get(), nullptr, nullptr, nullptr, nullptr, &logger_};
  replace.doInitialPlace(1, options);

  for (std::size_t i = 1; i < chain.size(); ++i) {
    EXPECT_LT(center(chain[i - 1]).x(), center(chain[i]).x());
  }
  for (odb::dbInst* inst : unconnected) {
    EXPECT_NEAR(center(inst).x(), builder.core().xCenter(), 1)
        << inst->getName();
    EXPECT_NEAR(center(inst).y(), builder.core().yCenter(), 1)
        << inst->getName();
  }
}

TEST_F(KnownAnswerTest, InitialPlaceLargeParallelDeterministic)
{
  constexpr int kGrid = 36;
  constexpr int kDieSize = 44000;
  DesignBuilder builder(db_.get(), /*cell_sites=*/1);
  odb::dbSite* site = (*builder.block()->getRows().begin())->getSite();
  while (!builder.block()->getRows().empty()) {
    odb::dbRow::destroy(*builder.block()->getRows().begin());
  }
  builder.block()->setDieArea({0, 0, kDieSize, kDieSize});
  for (int r = 0; r < 20; ++r) {
    odb::dbRow::create(builder.block(),
                       ("r" + std::to_string(r)).c_str(),
                       site,
                       2000,
                       2000 + r * DesignBuilder::kRowHeight,
                       odb::dbOrientType::R0,
                       odb::dbRowDir::HORIZONTAL,
                       200,
                       DesignBuilder::kSiteWidth);
  }
  builder.block()->setCoreArea(builder.block()->computeCoreArea());
  const auto lattice = makeLattice(builder, kGrid, kGrid);
  auto run_initial = [&](const int threads, const int max_fanout = 200) {
    for (const auto& col : lattice) {
      for (odb::dbInst* inst : col) {
        inst->setPlacementStatus(odb::dbPlacementStatus::UNPLACED);
      }
    }
    Replace{db_.get(), sta_.get(), nullptr, nullptr, nullptr, nullptr, &logger_}
        .doInitialPlace(threads,
                        PlaceOptions{.initialPlaceMaxFanout = max_fanout});
    std::vector<odb::Point> centers;
    for (const auto& col : lattice) {
      for (odb::dbInst* inst : col) {
        centers.push_back(center(inst));
      }
    }
    return centers;
  };
  const std::vector<odb::Point> p1 = run_initial(1);
  ASSERT_EQ(run_initial(16), p1);
  ASSERT_EQ(run_initial(64), p1);
  ASSERT_EQ(run_initial(1, /*max_fanout=*/-1), p1);
  std::vector<double> col_idx;
  std::vector<double> row_idx;
  std::vector<double> xs;
  std::vector<double> ys;
  for (std::size_t i = 0; i < kGrid; ++i) {
    for (std::size_t j = 0; j < kGrid; ++j) {
      col_idx.push_back(i);
      row_idx.push_back(j);
      xs.push_back(p1[i * kGrid + j].x());
      ys.push_back(p1[i * kGrid + j].y());
    }
  }
  EXPECT_GT(spearman(col_idx, xs), 0.95);
  EXPECT_GT(spearman(row_idx, ys), 0.95);
}

}  // namespace
}  // namespace gpl

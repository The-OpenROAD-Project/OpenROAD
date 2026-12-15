// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "rsz/PlacementDensityGrid.hh"
#include "tst/db_fixture.h"

namespace rsz {
namespace {

using odb::dbBlock;
using odb::dbInst;
using odb::dbLib;
using odb::dbMaster;
using odb::dbMasterType;
using odb::dbOrientType;
using odb::dbPlacementStatus;
using odb::dbSite;
using odb::Rect;

// The block's callback list holds a grid, so it must stay where it is.
static_assert(!std::is_copy_constructible_v<PlacementDensityGrid>);
static_assert(!std::is_copy_assignable_v<PlacementDensityGrid>);
static_assert(!std::is_move_constructible_v<PlacementDensityGrid>);
static_assert(!std::is_move_assignable_v<PlacementDensityGrid>);

// A core of kRows rows of kRowSites sites, and a master of each kind the
// heat map tells apart.
class PlacementDensityGridTest : public tst::DbFixture
{
 protected:
  static constexpr int kDbuPerMicron = 1000;
  static constexpr int kSiteWidth = 200;
  static constexpr int kRowHeight = 2000;
  static constexpr int kRowSites = 100;
  static constexpr int kRows = 10;
  // The core, 20 microns a side, starts one site and one row in from the
  // die origin.
  static constexpr int kCoreLx = kSiteWidth;
  static constexpr int kCoreLy = kRowHeight;
  static constexpr int kCoreUx = kCoreLx + (kRowSites * kSiteWidth);
  static constexpr int kCoreUy = kCoreLy + (kRows * kRowHeight);
  // Bins of ten sites by one row, which the tests line up on the core.
  static constexpr int kBinWidth = 10 * kSiteWidth;
  static constexpr int kBinHeight = kRowHeight;
  // The track pitches on metal2, metal3 and metal4.  The router's gcells are
  // 15 of the middle one.
  static constexpr int kTrackPitches[] = {200, 300, 400};
  static constexpr int kGCellSize = 15 * 300;

  void SetUp() override
  {
    db_->setDbuPerMicron(kDbuPerMicron);
    odb::dbTech* tech = odb::dbTech::create(db_.get(), "tech");
    odb::dbTechLayer::create(tech, "metal1", odb::dbTechLayerType::ROUTING);
    for (const char* name : {"metal2", "metal3", "metal4"}) {
      odb::dbTechLayer::create(tech, name, odb::dbTechLayerType::ROUTING)
          ->setDirection(odb::dbTechLayerDir::VERTICAL);
    }

    lib_ = dbLib::create(db_.get(), "lib", tech);
    site_ = dbSite::create(lib_, "site");
    site_->setWidth(kSiteWidth);
    site_->setHeight(kRowHeight);
    site_->setClass(odb::dbSiteClass::CORE);

    odb::dbChip* chip = odb::dbChip::create(db_.get(), tech);
    block_ = dbBlock::create(chip, "top");
    block_->setDieArea(Rect(0, 0, kCoreUx + kSiteWidth, kCoreUy + kRowHeight));
    for (int row = 0; row < kRows; ++row) {
      odb::dbRow::create(block_,
                         ("row" + std::to_string(row)).c_str(),
                         site_,
                         kCoreLx,
                         rowY(row),
                         dbOrientType::R0,
                         odb::dbRowDir::HORIZONTAL,
                         kRowSites,
                         kSiteWidth);
    }
    block_->setCoreArea(block_->computeCoreArea());

    cell_ = makeMaster("cell", dbMasterType::CORE, 2, 1);
    wide_cell_ = makeMaster("wide_cell", dbMasterType::CORE, 4, 1);
    tap_ = makeMaster("tap", dbMasterType::CORE_WELLTAP, 1, 1);
    endcap_ = makeMaster("endcap", dbMasterType::ENDCAP, 1, 1);
    filler_ = makeMaster("filler", dbMasterType::CORE_SPACER, 1, 1);
    pad_ = makeMaster("pad", dbMasterType::PAD, 4, 1);
    cover_ = makeMaster("cover", dbMasterType::COVER, 4, 1);
    macro_ = makeMaster("macro", dbMasterType::BLOCK, 20, 3);
  }

  // A master sites wide and rows tall.
  dbMaster* makeMaster(const char* name,
                       const dbMasterType::Value type,
                       const int sites,
                       const int rows)
  {
    dbMaster* master = dbMaster::create(lib_, name);
    master->setType(dbMasterType(type));
    master->setWidth(sites * kSiteWidth);
    master->setHeight(rows * kRowHeight);
    master->setSite(site_);
    master->setFrozen();
    return master;
  }

  // An instance of master with its lower left corner at (x, y).
  dbInst* place(dbMaster* master,
                const int x,
                const int y,
                const dbPlacementStatus status = dbPlacementStatus::PLACED)
  {
    dbInst* inst = dbInst::create(
        block_, master, ("u" + std::to_string(inst_count_++)).c_str());
    inst->setLocation(x, y);
    inst->setPlacementStatus(status);
    return inst;
  }

  // What the router's gcells need: tracks on metal2 to metal4, and the
  // routing layers set.
  void addRoutingTracks()
  {
    for (int level = 2; level <= 4; level++) {
      odb::dbTechLayer* layer = db_->getTech()->findRoutingLayer(level);
      const int pitch = kTrackPitches[level - 2];
      odb::dbTrackGrid::create(block_, layer)
          ->addGridPatternX(0, kCoreUx / pitch, pitch);
    }
    block_->setMaxRoutingLayer(4);
  }

  // A row over sites [first, last) of row.
  void addRow(const int row, const int first, const int last)
  {
    odb::dbRow::create(
        block_,
        ("row" + std::to_string(row) + "_" + std::to_string(first)).c_str(),
        site_,
        siteX(first),
        rowY(row),
        dbOrientType::R0,
        odb::dbRowDir::HORIZONTAL,
        last - first,
        kSiteWidth);
  }

  // Takes sites [lo, hi) out of row, as cut_rows does around a macro.
  void cutRow(const int row, const int lo, const int hi)
  {
    const std::string name = "row" + std::to_string(row);
    for (odb::dbRow* db_row : block_->getRows()) {
      if (db_row->getName() == name) {
        odb::dbRow::destroy(db_row);
        break;
      }
    }
    for (const auto& [first, last] :
         {std::pair{0, lo}, std::pair{hi, kRowSites}}) {
      if (last > first) {
        addRow(row, first, last);
      }
    }
  }

  static int siteX(const int site) { return kCoreLx + (site * kSiteWidth); }
  static int rowY(const int row) { return kCoreLy + (row * kRowHeight); }
  static Rect core() { return {kCoreLx, kCoreLy, kCoreUx, kCoreUy}; }
  // The box of a cell_ with its lower left corner at site of row.
  static Rect cellBox(const int site, const int row)
  {
    return {siteX(site), rowY(row), siteX(site + 2), rowY(row + 1)};
  }
  static int64_t area(const dbMaster* master)
  {
    return int64_t{master->getWidth()} * master->getHeight();
  }

  // Whether the heat map counts inst: placed, and not a filler, a pad or a
  // cover.
  static bool counted(dbInst* inst)
  {
    dbMaster* master = inst->getMaster();
    return inst->getPlacementStatus().isPlaced() && !master->isFiller()
           && !master->isPad() && !master->isCover();
  }

  // The instance area the heat map counts in rect, from scratch.
  int64_t expectedArea(const Rect& rect) const
  {
    int64_t area = 0;
    for (dbInst* inst : block_->getInsts()) {
      const Rect box = inst->getBBox()->getBox();
      if (counted(inst) && box.overlaps(rect)) {
        area += box.intersect(rect).area();
      }
    }
    return area;
  }

  // The blocked area in rect, which must lie in the core, from scratch: rect
  // is cut at every edge of the shapes that decide it, and each piece is in
  // or out as a whole.
  int64_t expectedBlockedArea(const Rect& rect) const
  {
    std::vector<Rect> rows;
    for (odb::dbRow* row : block_->getRows()) {
      rows.push_back(row->getBBox());
    }
    std::vector<Rect> blocking;
    for (odb::dbBlockage* blockage : block_->getBlockages()) {
      if (!blockage->isSoft()) {
        blocking.push_back(blockage->getBBox()->getBox());
      }
    }
    // Instance area, not blocked: under macros and instances with a hard
    // halo.
    std::vector<Rect> own;
    for (dbInst* inst : block_->getInsts()) {
      if (!inst->getPlacementStatus().isPlaced()) {
        continue;
      }
      const Rect box = inst->getBBox()->getBox();
      const odb::dbBox* halo = inst->getHalo();
      const bool hard_halo = halo != nullptr && !halo->isSoft();
      if (hard_halo) {
        const Rect widths = inst->getTransformedHalo();
        blocking.emplace_back(box.xMin() - widths.xMin(),
                              box.yMin() - widths.yMin(),
                              box.xMax() + widths.xMax(),
                              box.yMax() + widths.yMax());
      }
      if ((hard_halo || inst->getMaster()->isBlock()) && counted(inst)) {
        own.push_back(box);
      }
    }

    std::vector<int> xs = {rect.xMin(), rect.xMax()};
    std::vector<int> ys = {rect.yMin(), rect.yMax()};
    for (const std::vector<Rect>* shapes : {&rows, &blocking, &own}) {
      for (const Rect& shape : *shapes) {
        for (const int x : {shape.xMin(), shape.xMax()}) {
          if (x > rect.xMin() && x < rect.xMax()) {
            xs.push_back(x);
          }
        }
        for (const int y : {shape.yMin(), shape.yMax()}) {
          if (y > rect.yMin() && y < rect.yMax()) {
            ys.push_back(y);
          }
        }
      }
    }
    std::ranges::sort(xs);
    xs.erase(std::ranges::unique(xs).begin(), xs.end());
    std::ranges::sort(ys);
    ys.erase(std::ranges::unique(ys).begin(), ys.end());

    // Whether the piece with its lower left corner at (x, y) is in shapes.
    const auto covers
        = [](const std::vector<Rect>& shapes, const int x, const int y) {
            return std::ranges::any_of(shapes, [&](const Rect& shape) {
              return shape.xMin() <= x && x < shape.xMax() && shape.yMin() <= y
                     && y < shape.yMax();
            });
          };
    int64_t area = 0;
    for (size_t i = 0; i + 1 < xs.size(); i++) {
      for (size_t j = 0; j + 1 < ys.size(); j++) {
        const int x = xs[i];
        const int y = ys[j];
        if ((!covers(rows, x, y) || covers(blocking, x, y))
            && !covers(own, x, y)) {
          area += int64_t{xs[i + 1] - x} * (ys[j + 1] - y);
        }
      }
    }
    return area;
  }

  // Every bin holds what a count from scratch gives.
  void expectBinsMatchTheDb(PlacementDensityGrid& grid) const
  {
    grid.ensureBuilt();
    ASSERT_GT(grid.getBinCountX(), 0);
    for (int y = 0; y < grid.getBinCountY(); y++) {
      for (int x = 0; x < grid.getBinCountX(); x++) {
        const Rect bin = grid.getBinRect(x, y);
        EXPECT_EQ(grid.getBinOccupiedArea(x, y), expectedArea(bin))
            << "bin " << x << ", " << y;
        EXPECT_EQ(grid.getBinBlockedArea(x, y), expectedBlockedArea(bin))
            << "bin " << x << ", " << y;
      }
    }
  }

  dbLib* lib_ = nullptr;
  dbSite* site_ = nullptr;
  dbBlock* block_ = nullptr;
  dbMaster* cell_ = nullptr;
  dbMaster* wide_cell_ = nullptr;
  dbMaster* tap_ = nullptr;
  dbMaster* endcap_ = nullptr;
  dbMaster* filler_ = nullptr;
  dbMaster* pad_ = nullptr;
  dbMaster* cover_ = nullptr;
  dbMaster* macro_ = nullptr;
  int inst_count_ = 0;
};

TEST_F(PlacementDensityGridTest, CountsWhatTheHeatMapCounts)
{
  // Counted: a placed cell, a fixed macro, a tap and an endcap.
  place(cell_, siteX(0), rowY(0));
  place(macro_, siteX(50), rowY(5), dbPlacementStatus::FIRM);
  place(tap_, siteX(10), rowY(1), dbPlacementStatus::LOCKED);
  place(endcap_, siteX(99), rowY(2), dbPlacementStatus::FIRM);
  // Left out: a filler, a pad, a cover and an unplaced cell.
  place(filler_, siteX(20), rowY(0));
  place(pad_, siteX(30), rowY(0), dbPlacementStatus::FIRM);
  place(cover_, siteX(30), rowY(1), dbPlacementStatus::COVER);
  place(cell_, siteX(40), rowY(0), dbPlacementStatus::UNPLACED);

  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  const PlacementDensity density = grid.getDensity(core());
  const int64_t counted
      = area(cell_) + area(macro_) + area(tap_) + area(endcap_);
  EXPECT_EQ(density.region_area, core().area());
  EXPECT_DOUBLE_EQ(density.instance_area, static_cast<double>(counted));
  EXPECT_DOUBLE_EQ(
      density.getDensity(),
      static_cast<double>(counted) / static_cast<double>(core().area()));
  expectBinsMatchTheDb(grid);
}

TEST_F(PlacementDensityGridTest, QueriesNeedAnUpToDateGrid)
{
  place(cell_, siteX(0), rowY(0));
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  // The queries go through a const grid, as from the threads of a parallel
  // move scoring, which cannot build it.
  const PlacementDensityGrid& view = grid;
  EXPECT_EQ(view.getBinCountX(), 0);
  // Unbuilt, a grid gives an error, not an empty core.
  EXPECT_THROW(view.getDensity(core()), std::runtime_error);

  // An edit before the build is read by it.
  place(cell_, siteX(50), rowY(5));
  grid.ensureBuilt();
  EXPECT_DOUBLE_EQ(view.getDensity(core()).instance_area,
                   static_cast<double>(2 * area(cell_)));
  EXPECT_EQ(view.getBinCountX(), kRowSites / 10);
  EXPECT_EQ(view.getBinCountY(), kRows);

  // Callbacks keep it up to date through instance edits.
  place(cell_, siteX(80), rowY(5));
  EXPECT_DOUBLE_EQ(view.getDensity(core()).instance_area,
                   static_cast<double>(3 * area(cell_)));
  // But a new blockage has it build afresh, and queries give errors until
  // it is.
  odb::dbBlockage::create(block_, siteX(0), rowY(9), siteX(10), rowY(10));
  EXPECT_THROW(view.getDensity(core()), std::runtime_error);
  grid.ensureBuilt();
  EXPECT_DOUBLE_EQ(view.getDensity(core()).blocked_area,
                   static_cast<double>(int64_t{kBinWidth} * kBinHeight));
}

TEST_F(PlacementDensityGridTest, DefaultBinsAreTheRoutersGCells)
{
  addRoutingTracks();
  // Cells across gcell edges, a macro over several gcells, and a cell in the
  // top right corner, in the gcells the router stretches to the die edge.
  place(wide_cell_, kGCellSize - kSiteWidth, rowY(1));
  place(cell_, siteX(30), kGCellSize - (kRowHeight / 2));
  place(macro_, siteX(40), rowY(3), dbPlacementStatus::FIRM);
  place(cell_, kCoreUx - (2 * kSiteWidth), rowY(kRows - 1));

  PlacementDensityGrid grid(block_, getLogger());
  grid.ensureBuilt();
  EXPECT_EQ(grid.getBinWidth(), kGCellSize);
  EXPECT_EQ(grid.getBinHeight(), kGCellSize);
  // The gcells start at the die origin, below and left of the core.
  EXPECT_EQ(grid.getBinRect(0, 0),
            Rect(kCoreLx, kCoreLy, kGCellSize, kGCellSize));
  expectBinsMatchTheDb(grid);

  // Every gcell, as the router lays them out, gets its exact area, and so
  // does a query by any point in it.
  const Rect die = block_->getDieArea();
  const int x_grids = die.dx() / kGCellSize;
  const int y_grids = die.dy() / kGCellSize;
  for (int y = 0; y < y_grids; y++) {
    for (int x = 0; x < x_grids; x++) {
      const Rect gcell(
          die.xMin() + (x * kGCellSize),
          die.yMin() + (y * kGCellSize),
          x == x_grids - 1 ? die.xMax() : die.xMin() + ((x + 1) * kGCellSize),
          y == y_grids - 1 ? die.yMax() : die.yMin() + ((y + 1) * kGCellSize));
      const PlacementDensity density = grid.getDensity(gcell);
      EXPECT_DOUBLE_EQ(density.instance_area,
                       static_cast<double>(expectedArea(gcell)))
          << "gcell " << x << ", " << y;
      for (const odb::Point& point : {
               gcell.ll(),
               gcell.center(),
               odb::Point(gcell.xMax() - 1, gcell.yMin()),
               odb::Point(gcell.xMin(), gcell.yMax() - 1),
               odb::Point(gcell.xMax() - 1, gcell.yMax() - 1),
           }) {
        const PlacementDensity at_point = grid.getDensity(point);
        EXPECT_EQ(at_point.region_area, density.region_area)
            << "gcell " << x << ", " << y << " at " << point;
        EXPECT_DOUBLE_EQ(at_point.instance_area, density.instance_area)
            << "gcell " << x << ", " << y << " at " << point;
      }
    }
  }

  // A point off the die counts as in the nearest gcell.
  const Rect last_gcell(die.xMin() + ((x_grids - 1) * kGCellSize),
                        die.yMin() + ((y_grids - 1) * kGCellSize),
                        die.xMax(),
                        die.yMax());
  for (const auto& [point, gcell] : {
           std::pair(odb::Point(die.xMin() - 1, die.yMin() - kGCellSize),
                     Rect(die.xMin(),
                          die.yMin(),
                          die.xMin() + kGCellSize,
                          die.yMin() + kGCellSize)),
           std::pair(odb::Point(die.xMax(), die.yMax() + kGCellSize),
                     last_gcell),
       }) {
    EXPECT_DOUBLE_EQ(grid.getDensity(point).instance_area,
                     static_cast<double>(expectedArea(gcell)))
        << point;
  }
}

TEST_F(PlacementDensityGridTest, TheGCellsFollowTheDieAndRoutingLayers)
{
  addRoutingTracks();
  place(cell_, siteX(0), rowY(0));
  PlacementDensityGrid grid(block_, getLogger());
  grid.ensureBuilt();
  EXPECT_EQ(grid.getBinRect(0, 0),
            Rect(kCoreLx, kCoreLy, kGCellSize, kGCellSize));

  // A die reaching further down and left moves the gcells with it.
  const int shift = kGCellSize / 3;
  block_->setDieArea(
      Rect(-shift, -shift, kCoreUx + kSiteWidth, kCoreUy + kRowHeight));
  grid.ensureBuilt();
  EXPECT_EQ(grid.getBinRect(0, 0),
            Rect(kCoreLx, kCoreLy, kGCellSize - shift, kGCellSize - shift));
  expectBinsMatchTheDb(grid);

  // With two routing layers, the gcells are 15 metal2 pitches, though odb
  // has no callback for the change.
  block_->setMaxRoutingLayer(2);
  grid.ensureBuilt();
  EXPECT_EQ(grid.getBinWidth(), 15 * kTrackPitches[0]);
  expectBinsMatchTheDb(grid);
}

TEST_F(PlacementDensityGridTest, RegionQueries)
{
  // A wide cell over the first four sites of bin (0, 0), a cell straddling
  // bins (0, 3) and (1, 3), and a macro over bins (3..4, 5..7).
  place(wide_cell_, siteX(0), rowY(0));
  place(cell_, siteX(9), rowY(3));
  place(macro_, siteX(30), rowY(5), dbPlacementStatus::FIRM);
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();

  // Regions made of whole bins are exact.
  for (const Rect& region : {
           core(),
           Rect(siteX(0), rowY(0), siteX(10), rowY(1)),
           Rect(siteX(0), rowY(3), siteX(10), rowY(4)),
           Rect(siteX(10), rowY(2), siteX(50), rowY(8)),
       }) {
    const PlacementDensity density = grid.getDensity(region);
    EXPECT_EQ(density.region_area, region.area());
    EXPECT_DOUBLE_EQ(density.instance_area,
                     static_cast<double>(expectedArea(region)));
  }

  // A region over part of a bin takes that part of the bin's area, as if
  // spread evenly: the right half of bin (0, 0) gets half the wide cell,
  // though the cell sits in the left half.
  const Rect right_half(siteX(5), rowY(0), siteX(10), rowY(1));
  EXPECT_DOUBLE_EQ(grid.getDensity(right_half).instance_area,
                   0.5 * static_cast<double>(area(wide_cell_)));
  // And so across the edges of a region over several bins: a quarter of
  // bin (0, 3) and half of bin (1, 3) each hold half of the cell.
  const Rect across(siteX(7) + (kSiteWidth / 2), rowY(3), siteX(15), rowY(4));
  EXPECT_DOUBLE_EQ(grid.getDensity(across).instance_area,
                   (0.25 + 0.5) * 0.5 * static_cast<double>(area(cell_)));

  // A region reaching out of the core is clipped to it.
  const Rect hanging(0, 0, siteX(10), rowY(1));
  const PlacementDensity clipped = grid.getDensity(hanging);
  EXPECT_EQ(clipped.region_area,
            Rect(kCoreLx, kCoreLy, siteX(10), rowY(1)).area());
  EXPECT_DOUBLE_EQ(clipped.instance_area,
                   static_cast<double>(area(wide_cell_)));

  // Nothing outside the core, or in an empty region.
  for (const Rect& region : {
           Rect(0, 0, kCoreLx, kCoreLy),
           Rect(siteX(5), rowY(5), siteX(5), rowY(6)),
       }) {
    const PlacementDensity density = grid.getDensity(region);
    EXPECT_EQ(density.region_area, 0);
    EXPECT_EQ(density.instance_area, 0);
    EXPECT_EQ(density.getDensity(), 0);
  }

  // A point gives the bin holding it, whose upper and right edges belong to
  // the next bins: bin (0, 0) holds the wide cell and bin (1, 0) nothing.
  const PlacementDensity in_bin
      = grid.getDensity(odb::Point(siteX(10) - 1, rowY(1) - 1));
  EXPECT_EQ(in_bin.region_area, int64_t{kBinWidth} * kBinHeight);
  EXPECT_DOUBLE_EQ(in_bin.instance_area, static_cast<double>(area(wide_cell_)));
  EXPECT_DOUBLE_EQ(
      grid.getDensity(odb::Point(siteX(10), rowY(0))).instance_area, 0);
  // The bin of a point off the core is off it too.
  EXPECT_EQ(grid.getDensity(odb::Point(0, 0)).region_area, 0);
}

TEST_F(PlacementDensityGridTest, BinsMatchTheDbUnderRandomEdits)
{
  // A fixed seed keeps the edit sequence reproducible.
  std::mt19937 rng(1);  // NOLINT(bugprone-random-generator-seed)
  const auto pick = [&rng](const int lo, const int hi) {
    return std::uniform_int_distribution<int>(lo, hi)(rng);
  };
  // Anywhere over the core, at times hanging out of it.
  const auto random_x = [&] { return pick(0, kCoreUx); };
  const auto random_y = [&] { return pick(0, kCoreUy); };
  const std::vector<dbMaster*> masters
      = {cell_, wide_cell_, tap_, endcap_, filler_, pad_, cover_, macro_};
  const std::vector<dbPlacementStatus> statuses = {
      dbPlacementStatus::PLACED,
      dbPlacementStatus::UNPLACED,
      dbPlacementStatus::FIRM,
      dbPlacementStatus::LOCKED,
      dbPlacementStatus::COVER,
  };
  const std::vector<dbOrientType> orients = {
      dbOrientType::R0,
      dbOrientType::R90,
      dbOrientType::R180,
      dbOrientType::MX,
      dbOrientType::MYR90,
  };

  std::vector<dbInst*> insts;
  insts.reserve(60);
  for (int i = 0; i < 60; i++) {
    insts.push_back(place(masters[pick(0, 3)], random_x(), random_y()));
  }
  // Blocked area: a row cut, a hard blockage and a soft one, and below, the
  // hard halos of macros and pads.
  cutRow(4, 30, 60);
  odb::dbBlockage::create(block_, siteX(10), rowY(6), siteX(25), rowY(8));
  odb::dbBlockage::create(block_, siteX(60), rowY(1), siteX(90), rowY(3))
      ->setSoft();
  // Bins on a grid through the die origin that lines up with neither the
  // sites, the rows nor the core, so the first and last ones are clipped to
  // the core.
  PlacementDensityGrid grid(block_, getLogger(), odb::Point(0, 0), 1700, 1300);
  expectBinsMatchTheDb(grid);

  for (int step = 1; step <= 1000; step++) {
    dbInst* inst = insts[pick(0, static_cast<int>(insts.size()) - 1)];
    const bool fixed = inst->getPlacementStatus().isFixed();
    switch (pick(0, 5)) {
      case 0:
        if (!fixed) {
          inst->setLocation(random_x(), random_y());
        }
        break;
      case 1:
        if (!fixed) {
          inst->setOrient(orients[pick(0, 4)]);
        }
        break;
      case 2:
        if (!fixed && inst->getMaster() == cell_) {
          inst->swapMaster(wide_cell_);
        } else if (!fixed && inst->getMaster() == wide_cell_) {
          inst->swapMaster(cell_);
        }
        break;
      case 3:
        inst->setPlacementStatus(statuses[pick(0, 4)]);
        break;
      case 4: {
        dbMaster* master = masters[pick(0, 7)];
        dbInst* made = dbInst::create(
            block_, master, ("u" + std::to_string(inst_count_++)).c_str());
        // odb has no callback for a halo, so it is set before the instance
        // is placed.
        if (master == macro_ || master == pad_) {
          made->setHalo(
              pick(0, 500), pick(0, 500), pick(0, 500), pick(0, 500), false);
        }
        made->setLocation(random_x(), random_y());
        made->setPlacementStatus(statuses[pick(0, 4)]);
        insts.push_back(made);
        break;
      }
      default:
        if (insts.size() > 1) {
          std::erase(insts, inst);
          dbInst::destroy(inst);
        }
        break;
    }
    if (step % 25 == 0) {
      expectBinsMatchTheDb(grid);
      // A grid built afresh answers alike.
      PlacementDensityGrid fresh(
          block_, getLogger(), odb::Point(0, 0), 1700, 1300);
      fresh.ensureBuilt();
      for (int query = 0; query < 10; query++) {
        const Rect region(random_x(), random_y(), random_x(), random_y());
        const PlacementDensity got = grid.getDensity(region);
        const PlacementDensity want = fresh.getDensity(region);
        EXPECT_EQ(got.region_area, want.region_area);
        EXPECT_DOUBLE_EQ(got.instance_area, want.instance_area);
        EXPECT_DOUBLE_EQ(got.blocked_area, want.blocked_area);
      }
    }
  }
}

TEST_F(PlacementDensityGridTest, JournalUndoLeavesNothingBehind)
{
  dbInst* moved = place(cell_, siteX(0), rowY(0));
  dbInst* resized = place(cell_, siteX(20), rowY(2));
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  expectBinsMatchTheDb(grid);

  // A repair move rolled back: a buffer added, placed and turned, a cell
  // moved and another resized.
  odb::dbDatabase::beginEco(block_);
  dbInst* buffer = dbInst::create(block_, cell_, "buffer");
  buffer->setLocation(siteX(60), rowY(6));
  buffer->setPlacementStatus(dbPlacementStatus::PLACED);
  buffer->setOrient(dbOrientType::R90);
  moved->setLocation(siteX(35), rowY(4));
  resized->swapMaster(wide_cell_);
  expectBinsMatchTheDb(grid);
  odb::dbDatabase::undoEco(block_);

  // Undo restores the buffer's placement status without a callback, yet
  // nothing of it is left.
  EXPECT_EQ(block_->findInst("buffer"), nullptr);
  expectBinsMatchTheDb(grid);
}

TEST_F(PlacementDensityGridTest, ANewCoreIsCutIntoBinsAfresh)
{
  place(cell_, siteX(0), rowY(0));
  place(cell_, siteX(80), rowY(0));
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  EXPECT_DOUBLE_EQ(grid.getDensity(core()).instance_area,
                   static_cast<double>(2 * area(cell_)));

  // The left half of the core holds one of the cells.
  const Rect left_half(kCoreLx, kCoreLy, siteX(50), kCoreUy);
  block_->setCoreArea(left_half);
  grid.ensureBuilt();
  const PlacementDensity density = grid.getDensity(core());
  EXPECT_EQ(grid.getBinCountX(), 5);
  EXPECT_EQ(density.region_area, left_half.area());
  EXPECT_DOUBLE_EQ(density.instance_area, static_cast<double>(area(cell_)));
  expectBinsMatchTheDb(grid);
}

TEST_F(PlacementDensityGridTest, BlockedAreaIsWhereNoCellCanGo)
{
  // Row 9 stops 20 sites short of the core's right edge.
  cutRow(9, 80, kRowSites);
  // Hard blockages: one hanging out of the core, two that overlap, which
  // count once, and one over the end of row 9, which is blocked anyway.  A
  // partial blockage blocks whole, as in detailed placement; a soft one
  // does not block.
  odb::dbBlockage::create(block_, 0, 0, siteX(5), rowY(1));
  odb::dbBlockage::create(block_, siteX(70), rowY(2), siteX(80), rowY(4));
  odb::dbBlockage::create(block_, siteX(75), rowY(3), siteX(85), rowY(4));
  odb::dbBlockage::create(block_, siteX(85), rowY(9), siteX(95), rowY(10));
  odb::dbBlockage::create(block_, siteX(80), rowY(2), siteX(90), rowY(3))
      ->setMaxDensity(50);
  odb::dbBlockage::create(block_, siteX(90), rowY(2), siteX(100), rowY(4))
      ->setSoft();
  place(cell_, siteX(0), rowY(5));

  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  const PlacementDensity density = grid.getDensity(core());
  // Half of bin (0, 0), bins (7, 2) and (7, 3), half of bin (8, 3), bin
  // (8, 2), and bins (8, 9) and (9, 9).
  const int64_t bin = int64_t{kBinWidth} * kBinHeight;
  const int64_t blocked = (bin / 2) + (2 * bin) + (bin / 2) + bin + (2 * bin);
  EXPECT_DOUBLE_EQ(density.blocked_area, static_cast<double>(blocked));
  EXPECT_EQ(grid.getBinBlockedArea(8, 3), bin / 2);
  EXPECT_EQ(grid.getBinBlockedArea(9, 2), 0);
  EXPECT_DOUBLE_EQ(density.getFreeArea(),
                   static_cast<double>(core().area() - blocked - area(cell_)));
  // The heat map's density leaves the blocked area out.
  EXPECT_DOUBLE_EQ(
      density.getDensity(),
      static_cast<double>(area(cell_)) / static_cast<double>(core().area()));
  expectBinsMatchTheDb(grid);
}

TEST_F(PlacementDensityGridTest, MacrosAreInstanceAreaAndTheirHalosBlocked)
{
  // A macro over sites 40 to 60 of rows 5 to 7, with a hard halo a site
  // wide on its left and right, and the rows cut around both, as cut_rows
  // does.
  place(macro_, siteX(40), rowY(5), dbPlacementStatus::FIRM)
      ->setHalo(kSiteWidth, 0, kSiteWidth, 0, false);
  for (int row = 5; row < 8; row++) {
    cutRow(row, 39, 61);
  }
  // A macro on the rows, over sites 0 to 20 of rows 0 to 2, with a hard halo
  // two sites wide on its right.
  place(macro_, siteX(0), rowY(0), dbPlacementStatus::FIRM)
      ->setHalo(0, 0, 2 * kSiteWidth, 0, false);
  // A cell with a hard halo a site wide, and a wide cell with a soft one.
  place(cell_, siteX(80), rowY(8))
      ->setHalo(kSiteWidth, 0, kSiteWidth, 0, false);
  place(wide_cell_, siteX(80), rowY(0))
      ->setHalo(2 * kSiteWidth, 0, 2 * kSiteWidth, 0, true);

  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  // The area of a site in a row.
  const int64_t site = int64_t{kSiteWidth} * kRowHeight;
  const auto expect_areas = [&](const Rect& region,
                                const int64_t instance,
                                const int64_t blocked) {
    const PlacementDensity density = grid.getDensity(region);
    EXPECT_DOUBLE_EQ(density.instance_area, static_cast<double>(instance));
    EXPECT_DOUBLE_EQ(density.blocked_area, static_cast<double>(blocked));
    EXPECT_DOUBLE_EQ(density.getFreeArea(),
                     static_cast<double>(region.area() - instance - blocked));
  };
  // Sites 30 to 70 of rows 5 to 7: the macro is instance area and its halo,
  // 2 sites by 3 rows, blocked, though neither is on a row, which leaves 18
  // sites a row free.
  expect_areas(
      Rect(siteX(30), rowY(5), siteX(70), rowY(8)), area(macro_), 6 * site);
  // Sites 0 to 30 of rows 0 to 2: the same, on the rows.
  expect_areas(
      Rect(siteX(0), rowY(0), siteX(30), rowY(3)), area(macro_), 6 * site);
  // Sites 70 to 90 of row 8: the cell is instance area, its halo blocked.
  expect_areas(
      Rect(siteX(70), rowY(8), siteX(90), rowY(9)), area(cell_), 2 * site);
  // Sites 70 to 90 of row 0: the soft halo blocks nothing.
  expect_areas(
      Rect(siteX(70), rowY(0), siteX(90), rowY(1)), area(wide_cell_), 0);
  expectBinsMatchTheDb(grid);
}

TEST_F(PlacementDensityGridTest, BlockedAreaFollowsTheDb)
{
  dbInst* macro = place(macro_, siteX(40), rowY(5));
  macro->setHalo(kSiteWidth, kRowHeight, kSiteWidth, kRowHeight, false);
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  const auto blocked = [&] {
    grid.ensureBuilt();
    return grid.getDensity(core()).blocked_area;
  };
  // The halo: 22 sites by 5 rows, less the macro's 20 by 3.
  const int64_t site = int64_t{kSiteWidth} * kRowHeight;
  const int64_t halo = ((22 * 5) - (20 * 3)) * site;
  EXPECT_DOUBLE_EQ(blocked(), static_cast<double>(halo));

  // A blockage over 10 sites of rows 0 and 1, and row 9 gone and back.
  odb::dbBlockage* blockage
      = odb::dbBlockage::create(block_, siteX(0), rowY(0), siteX(10), rowY(2));
  EXPECT_DOUBLE_EQ(blocked(), static_cast<double>(halo + (20 * site)));
  cutRow(9, 0, kRowSites);
  EXPECT_DOUBLE_EQ(blocked(), static_cast<double>(halo + (120 * site)));
  addRow(9, 0, kRowSites);
  EXPECT_DOUBLE_EQ(blocked(), static_cast<double>(halo + (20 * site)));
  expectBinsMatchTheDb(grid);

  // The halo follows the macro as it moves and grows, and goes with it when
  // unplaced.
  macro->setLocation(siteX(10), rowY(3));
  expectBinsMatchTheDb(grid);
  macro->swapMaster(makeMaster("wide_macro", dbMasterType::BLOCK, 30, 3));
  expectBinsMatchTheDb(grid);
  macro->setPlacementStatus(dbPlacementStatus::UNPLACED);
  EXPECT_DOUBLE_EQ(blocked(), static_cast<double>(20 * site));

  // A macro over the blockage takes its area as instance area, until it is
  // swapped for a cell.
  dbInst* bare = place(macro_, siteX(0), rowY(0));
  EXPECT_DOUBLE_EQ(blocked(), 0);
  bare->swapMaster(cell_);
  EXPECT_DOUBLE_EQ(blocked(), static_cast<double>(20 * site));
  expectBinsMatchTheDb(grid);
  odb::dbBlockage::destroy(blockage);
  EXPECT_DOUBLE_EQ(blocked(), 0);
  expectBinsMatchTheDb(grid);
}

TEST_F(PlacementDensityGridTest, ObstructionsAreMacrosHardHalosAndBlockages)
{
  // An unplaced macro, a soft halo, and a soft blockage obstruct nothing.
  place(macro_, siteX(0), rowY(0), dbPlacementStatus::UNPLACED);
  place(cell_, siteX(80), rowY(8))->setHalo(kSiteWidth, 0, kSiteWidth, 0, true);
  odb::dbBlockage::create(block_, siteX(90), rowY(0), siteX(100), rowY(2))
      ->setSoft();
  EXPECT_FALSE(PlacementDensityGrid::hasObstructions(block_));
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  EXPECT_FALSE(grid.overlapsObstruction(core()));

  // A macro, a cell with a hard halo, and a hard blockage.
  dbInst* macro = place(macro_, siteX(40), rowY(5));
  place(cell_, siteX(80), rowY(4))
      ->setHalo(kSiteWidth, 0, kSiteWidth, 0, false);
  odb::dbBlockage::create(block_, siteX(10), rowY(8), siteX(20), rowY(10));
  EXPECT_TRUE(PlacementDensityGrid::hasObstructions(block_));
  grid.ensureBuilt();
  EXPECT_TRUE(grid.overlapsObstruction(cellBox(50, 6)));
  EXPECT_TRUE(grid.overlapsObstruction(cellBox(59, 5)));
  EXPECT_TRUE(grid.overlapsObstruction(cellBox(78, 4)));
  EXPECT_TRUE(grid.overlapsObstruction(cellBox(15, 9)));
  // Touching one does not count.
  EXPECT_FALSE(grid.overlapsObstruction(cellBox(60, 5)));
  EXPECT_FALSE(grid.overlapsObstruction(cellBox(38, 7)));
  EXPECT_FALSE(grid.overlapsObstruction(cellBox(77, 4)));
  EXPECT_FALSE(grid.overlapsObstruction(cellBox(50, 8)));
  EXPECT_FALSE(grid.overlapsObstruction(cellBox(0, 0)));
  EXPECT_FALSE(grid.overlapsObstruction(cellBox(90, 0)));
  EXPECT_FALSE(grid.overlapsObstruction(cellBox(78, 8)));

  // The outline follows the macro.
  macro->setLocation(siteX(0), rowY(0));
  grid.ensureBuilt();
  EXPECT_FALSE(grid.overlapsObstruction(cellBox(50, 6)));
  EXPECT_TRUE(grid.overlapsObstruction(cellBox(10, 1)));
}

TEST_F(PlacementDensityGridTest, FindsTheNearestSpotOffAMacro)
{
  // A macro over sites 40 to 60 of rows 3 to 5.  A row is 10 sites high.
  place(macro_, siteX(40), rowY(3), dbPlacementStatus::FIRM);
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  const auto spot = [&](const int site, const int row) {
    return grid.findFreeLocation(cellBox(site, row));
  };
  // Left edge (10 sites), not the right (12) or a row edge (2 rows).
  EXPECT_EQ(spot(48, 4), odb::Point(siteX(38), rowY(4)));
  // Bottom edge (1 row), not a side edge (11 sites).
  EXPECT_EQ(spot(49, 3), odb::Point(siteX(49), rowY(2)));
  // A spot off the macro stays where it is.
  EXPECT_EQ(spot(20, 4), odb::Point(siteX(20), rowY(4)));
}

TEST_F(PlacementDensityGridTest, AbuttingMacrosAreOneObstruction)
{
  // Two abutting macros over sites 40 to 48; the cell must clear both.
  dbMaster* tall = makeMaster("tall_macro", dbMasterType::BLOCK, 4, 8);
  place(tall, siteX(40), rowY(1), dbPlacementStatus::FIRM);
  place(tall, siteX(44), rowY(1), dbPlacementStatus::FIRM);
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  EXPECT_EQ(grid.findFreeLocation(cellBox(42, 4)),
            odb::Point(siteX(38), rowY(4)));
}

TEST_F(PlacementDensityGridTest, FreeSpotsAreOnTheRows)
{
  // A macro over sites 40 to 60, with the rows cut from site 38 to 62.
  place(macro_, siteX(40), rowY(3), dbPlacementStatus::FIRM);
  for (int row = 3; row < 6; row++) {
    cutRow(row, 38, 62);
  }
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  EXPECT_EQ(grid.findFreeLocation(cellBox(48, 4)),
            odb::Point(siteX(36), rowY(4)));
}

TEST_F(PlacementDensityGridTest, FreeSpotsPreferBinsWithRoom)
{
  // A macro over sites 40 to 60 of rows 3 to 5.
  place(macro_, siteX(40), rowY(3), dbPlacementStatus::FIRM);
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  EXPECT_EQ(grid.findFreeLocation(cellBox(48, 4)),
            odb::Point(siteX(38), rowY(4)));
  // With sites 30 to 40 of row 4 full, the right edge, 2 sites farther, wins.
  for (int site = 30; site < 40; site += 2) {
    place(cell_, siteX(site), rowY(4));
  }
  grid.ensureBuilt();
  EXPECT_EQ(grid.findFreeLocation(cellBox(48, 4)),
            odb::Point(siteX(60), rowY(4)));
}

TEST_F(PlacementDensityGridTest, FreeSpotsSkipMultipleFullBins)
{
  // Block sites [40, 100) across all rows, and fill the three bin columns
  // [10, 40) in front of it.  Only bin column [0, 10) has room.
  dbMaster* wall = makeMaster("wall", dbMasterType::BLOCK, 60, kRows);
  dbMaster* full_bin = makeMaster("full_bin", dbMasterType::CORE, 10, 1);
  place(wall, siteX(40), rowY(0), dbPlacementStatus::FIRM);
  for (int row = 0; row < kRows; row++) {
    for (int site = 10; site < 40; site += 10) {
      place(full_bin, siteX(site), rowY(row));
    }
  }
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();

  // Skips all three full bin columns and stops at site 8 so the 2-site cell
  // stays inside [0, 10) instead of straddling full bin [10, 20).
  EXPECT_EQ(grid.findFreeLocation(cellBox(41, 4)),
            odb::Point(siteX(8), rowY(4)));
}

TEST_F(PlacementDensityGridTest, FreeSpotsDoNotSpillIntoFullNeighborBin)
{
  dbMaster* wall = makeMaster("wall", dbMasterType::BLOCK, 60, kRows);
  place(wall, siteX(40), rowY(0), dbPlacementStatus::FIRM);
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();

  // 4-site cells do not evenly divide 10-site bins, so a burst of 20 cells
  // exercises both partial-bin straddling and full-neighbor clamping.
  const Rect query(siteX(41), rowY(4), siteX(45), rowY(5));
  for (int i = 0; i < 20; i++) {
    const auto spot = grid.findFreeLocation(query);
    ASSERT_TRUE(spot.has_value()) << "cell " << i;
    dbInst* inst = place(wide_cell_, spot->x(), spot->y());
    EXPECT_FALSE(grid.overlapsObstruction(inst->getBBox()->getBox()))
        << "cell " << i;
  }
  for (int y = 0; y < grid.getBinCountY(); y++) {
    for (int x = 0; x < grid.getBinCountX(); x++) {
      EXPECT_GE(grid.getDensity(grid.getBinRect(x, y)).getFreeArea(), 0.0)
          << "bin " << x << ", " << y;
    }
  }
}

TEST_F(PlacementDensityGridTest, FreeSpotsFitCellWiderThanOneBin)
{
  // Block [30, 100), fill bin column [20, 30), leave [10, 20) empty, and leave
  // 4 of 10 sites free in [0, 10).  A 14-site cell fits only at [6, 20).
  dbMaster* wall = makeMaster("wall", dbMasterType::BLOCK, 70, kRows);
  dbMaster* full_bin = makeMaster("full_bin", dbMasterType::CORE, 10, 1);
  dbMaster* six_site = makeMaster("six_site", dbMasterType::CORE, 6, 1);
  dbMaster* wider = makeMaster("wider", dbMasterType::CORE, 14, 1);
  place(wall, siteX(30), rowY(0), dbPlacementStatus::FIRM);
  for (int row = 0; row < kRows; row++) {
    place(six_site, siteX(0), rowY(row));
    place(full_bin, siteX(20), rowY(row));
  }
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();

  const Rect query(siteX(31), rowY(4), siteX(45), rowY(5));
  const auto spot = grid.findFreeLocation(query);
  ASSERT_TRUE(spot.has_value());
  EXPECT_EQ(*spot, odb::Point(siteX(6), rowY(4)));
  place(wider, spot->x(), spot->y());
  EXPECT_DOUBLE_EQ(grid.getDensity(grid.getBinRect(0, 4)).getFreeArea(), 0.0);
  EXPECT_DOUBLE_EQ(grid.getDensity(grid.getBinRect(1, 4)).getFreeArea(), 0.0);
  EXPECT_DOUBLE_EQ(grid.getDensity(grid.getBinRect(2, 4)).getFreeArea(), 0.0);
}

TEST_F(PlacementDensityGridTest, FreeSpotsIgnoreMovedInstanceArea)
{
  // Hard blockage over [18, 100) leaves 8 usable sites in each bin (1, row).
  // Fill every row of column 1 except row 4, where 6 sites of other cells and
  // the 2-site moved cell at [17, 19) leave 0 free area until moved is ignored.
  odb::dbBlockage::create(
      block_, siteX(18), rowY(0), siteX(kRowSites), rowY(kRows));
  dbMaster* six_site = makeMaster("six_site", dbMasterType::CORE, 6, 1);
  dbMaster* eight_site = makeMaster("eight_site", dbMasterType::CORE, 8, 1);
  for (int row = 0; row < kRows; row++) {
    place(row == 4 ? six_site : eight_site, siteX(10), rowY(row));
  }
  dbInst* moved = place(cell_, siteX(17), rowY(4));
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();

  const Rect box = moved->getBBox()->getBox();
  EXPECT_EQ(grid.findFreeLocation(box), odb::Point(siteX(8), rowY(4)));
  EXPECT_EQ(grid.findFreeLocation(box, moved), odb::Point(siteX(16), rowY(4)));
}

TEST_F(PlacementDensityGridTest, FreeSpotsFallBackToNearestWhenCoreIsFull)
{
  dbMaster* wall = makeMaster("wall", dbMasterType::BLOCK, 60, kRows);
  dbMaster* full_bin = makeMaster("full_bin", dbMasterType::CORE, 10, 1);
  place(wall, siteX(40), rowY(0), dbPlacementStatus::FIRM);
  for (int row = 0; row < kRows; row++) {
    for (int site = 0; site < 40; site += 10) {
      place(full_bin, siteX(site), rowY(row));
    }
  }
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();

  EXPECT_EQ(grid.findFreeLocation(cellBox(45, 4)),
            odb::Point(siteX(38), rowY(4)));
}

TEST_F(PlacementDensityGridTest, NoFreeSpotWithoutRows)
{
  place(macro_, siteX(40), rowY(3), dbPlacementStatus::FIRM);
  std::vector<odb::dbRow*> rows;
  for (odb::dbRow* row : block_->getRows()) {
    rows.push_back(row);
  }
  for (odb::dbRow* row : rows) {
    odb::dbRow::destroy(row);
  }
  PlacementDensityGrid grid(
      block_, getLogger(), core().ll(), kBinWidth, kBinHeight);
  grid.ensureBuilt();
  EXPECT_TRUE(grid.overlapsObstruction(cellBox(48, 4)));
  EXPECT_FALSE(grid.findFreeLocation(cellBox(48, 4)).has_value());
}

}  // namespace
}  // namespace rsz

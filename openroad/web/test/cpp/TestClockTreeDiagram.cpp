// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "clock_tree_diagram.h"
#include "clock_tree_fixture.h"
#include "color.h"
#include "db_sta/dbNetwork.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "script_view.h"
#include "sta/Clock.hh"
#include "sta/MinMax.hh"
#include "sta/Mode.hh"
#include "sta/NetworkClass.hh"
#include "sta/Sdc.hh"
#include "sta/Transition.hh"
#include "tile_generator.h"
#include "tst/physical_builder.h"
#include "web/clockTree.h"

namespace web {
namespace {

using Kind = ClockTreeDiagram::Kind;
using Node = ClockTreeDiagram::Node;

class ClockTreeDiagramTest : public ClockTreeTest
{
 protected:
  ClockTreeDiagram layout()
  {
    const std::vector<std::unique_ptr<ClockTree>> built = trees();
    EXPECT_EQ(built.size(), 1);
    return layoutClockTreeDiagram(*built.front());
  }

  static std::map<std::string, Node> byName(const ClockTreeDiagram& diagram)
  {
    std::map<std::string, Node> nodes;
    for (const Node& node : diagram.nodes) {
      nodes[node.name] = node;
    }
    return nodes;
  }
};

// ClockTreeView's layout: a node per port, cell and register, each where its
// arrival puts it, so every level sits below the one that drives it.
TEST_F(ClockTreeDiagramTest, EachLevelSitsBelowItsDriver)
{
  const ClockTreeDiagram diagram = layout();
  std::map<std::string, Node> nodes = byName(diagram);
  ASSERT_EQ(nodes.size(), 10);
  EXPECT_EQ(nodes["clk"].kind, Kind::kRoot);
  EXPECT_EQ(nodes["b1"].kind, Kind::kBuffer);
  EXPECT_EQ(nodes["ff0"].kind, Kind::kRegister);
  // One net per driver: clk, b0, b1, b2, b3 and b4.
  EXPECT_EQ(diagram.nets.size(), 6);

  for (const auto& [driver, sink] :
       std::vector<std::pair<const char*, const char*>>{
           {"b0", "b1"},
           {"b1", "b3"},
           {"b3", "ff0"},
           {"b2", "ff2"},
       }) {
    EXPECT_GT(nodes[driver].delay_y, 0) << driver;
    EXPECT_LE(nodes[driver].pos.y + nodes[driver].delay_y, nodes[sink].pos.y)
        << driver << " -> " << sink;
  }
  // The root is drawn above its output, which is where it sits.
  EXPECT_LE(nodes["clk"].pos.y, nodes["b0"].pos.y);
  EXPECT_NE(nodes["b3"].pos.x, nodes["b4"].pos.x);
  EXPECT_NE(nodes["ff2"].pos.x, nodes["ff3"].pos.x);

  // y is linear in the arrival, over the scene's height.
  EXPECT_DOUBLE_EQ(diagram.delayToY(diagram.min_delay), 0);
  EXPECT_DOUBLE_EQ(diagram.delayToY(diagram.max_delay), diagram.time_scale);
  EXPECT_NEAR(diagram.yToDelay(diagram.delayToY(diagram.max_delay / 3)),
              diagram.max_delay / 3,
              1e-15);
  for (const Node& node : diagram.nodes) {
    EXPECT_GE(node.pos.x, diagram.scene_min.x) << node.name;
    EXPECT_LE(node.pos.x, diagram.scene_max.x) << node.name;
    EXPECT_GE(node.pos.y, diagram.scene_min.y) << node.name;
    EXPECT_LE(node.pos.y, diagram.scene_max.y) << node.name;
  }
}

// ClockTreeView::save: white, the requested size, the root and the buffers
// filled with their outline color lightened, the time scale on the left.
TEST_F(ClockTreeDiagramTest, TheImageIsTheSizeAskedOnWhite)
{
  const ClockTreeDiagram diagram = layout();
  TileGenerator tiles(getDb(), /*sta=*/nullptr, getLogger());
  constexpr int kWidth = 300;
  constexpr int kHeight = 200;
  const std::vector<unsigned char> image
      = renderClockTreeDiagram(diagram, kWidth, kHeight, tiles);
  ASSERT_EQ(image.size(), 4UL * kWidth * kHeight);

  auto pixel = [&](const int x, const int y) {
    const size_t i = 4 * (static_cast<size_t>(y) * kWidth + x);
    return Color{
        .r = image[i],
        .g = image[i + 1],
        .b = image[i + 2],
        .a = image[i + 3],
    };
  };
  auto count = [&](const Color& color) {
    int n = 0;
    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        n += pixel(x, y) == color ? 1 : 0;
      }
    }
    return n;
  };
  constexpr Color kWhite{.r = 255, .g = 255, .b = 255, .a = 255};
  EXPECT_EQ(pixel(kWidth - 1, 0), kWhite);
  EXPECT_EQ(pixel(kWidth - 1, kHeight - 1), kWhite);
  EXPECT_GT(count(Color{.r = 255, .g = 127, .b = 127, .a = 255}), 0)
      << "the root, Qt::red lighter";
  EXPECT_GT(count(Color{.r = 127, .g = 127, .b = 255, .a = 255}), 0)
      << "the buffers, Qt::blue lighter";
  int dark = 0;
  for (int y = 0; y < kHeight; ++y) {
    dark += pixel(0, y).r < 200 ? 1 : 0;
  }
  EXPECT_GT(dark, kHeight / 2) << "the time scale's edge";
}

// A clock that reaches no register has no node: an empty scene, drawn as a
// blank image.
TEST_F(ClockTreeDiagramTest, AClockWithNoTreeIsBlank)
{
  const std::vector<std::unique_ptr<ClockTree>> built = trees();
  ASSERT_FALSE(built.empty());
  const ClockTree empty(built.front()->getClock(), sta_->getDbNetwork());
  const ClockTreeDiagram diagram = layoutClockTreeDiagram(empty);
  EXPECT_TRUE(diagram.nodes.empty());
  EXPECT_TRUE(std::isfinite(diagram.scene_min.x));
  EXPECT_TRUE(std::isfinite(diagram.scene_max.y));

  TileGenerator tiles(getDb(), /*sta=*/nullptr, getLogger());
  const std::vector<unsigned char> image
      = renderClockTreeDiagram(diagram, 40, 30, tiles);
  EXPECT_TRUE(std::ranges::all_of(
      image, [](const unsigned char channel) { return channel == 255; }));
}

// With no room inside fitInView's margin Qt keeps the scale at 1, so the tree
// spreads across a thin image instead of collapsing to its center.
TEST_F(ClockTreeDiagramTest, ATinyImageKeepsQtsScale)
{
  const ClockTreeDiagram diagram = layout();
  TileGenerator tiles(getDb(), /*sta=*/nullptr, getLogger());
  constexpr int kWidth = 300;
  constexpr int kHeight = 4;
  const std::vector<unsigned char> image
      = renderClockTreeDiagram(diagram, kWidth, kHeight, tiles);
  std::set<int> columns;
  for (int y = 0; y < kHeight; ++y) {
    for (int x = 1; x < kWidth; ++x) {
      const size_t i = 4 * (static_cast<size_t>(y) * kWidth + x);
      if (image[i] != 255 || image[i + 1] != 255 || image[i + 2] != 255) {
        columns.insert(x);
      }
    }
  }
  EXPECT_GT(columns.size(), 3) << "beyond the time scale's edge";
}

// 300 ns in picoseconds is past where a float can step by a hundredth: the
// time scale still ends, with its ticks drawn.
TEST_F(ClockTreeDiagramTest, ALateClockStillEndsItsTimeScale)
{
  ClockTreeDiagram diagram;
  diagram.unit_scale = 1e-12;
  diagram.unit_suffix = "ps";
  diagram.min_delay = 300e-9;
  diagram.max_delay = 300e-9 + 0.1e-12;
  diagram.time_scale = 100;
  diagram.scene_max = {.x = 100, .y = 100};
  TileGenerator tiles(getDb(), /*sta=*/nullptr, getLogger());
  constexpr int kSize = 64;
  const std::vector<unsigned char> image
      = renderClockTreeDiagram(diagram, kSize, kSize, tiles);
  ASSERT_EQ(image.size(), 4UL * kSize * kSize);
  int ticks = 0;
  for (int y = 0; y < kSize; ++y) {
    ticks += image[4 * (static_cast<size_t>(y) * kSize + 2)] < 200 ? 1 : 0;
  }
  EXPECT_GT(ticks, 0) << "a tick crosses column 2";
}

// A clock that drives its registers directly has no driver delay to scale
// by: the scene's width stands in, so the registers still spread by arrival.
TEST_F(ClockTreeDiagramTest, AClockWithNoBufferSpreadsByArrival)
{
  odb::dbMaster* dff = lib_->findMaster("DFF_X1");
  place(dff, "fa", {20000, 10000}, {{"clk2", "CK"}});
  place(dff, "fb", {40000, 10000}, {{"clk2", "CK"}});
  odb::dbBTerm* port = odb::dbBTerm::create(block_->findNet("clk2"), "clk2");
  port->setIoType(odb::dbIoType::INPUT);
  sta::dbNetwork* network = sta_->getDbNetwork();
  sta::Pin* driver = network->dbToSta(port);
  sta::Pin* load = network->dbToSta(block_->findInst("fb")->findITerm("CK"));
  // A wire delay to fb alone tells the two arrivals apart.
  const float elmore = sta_->units()->timeUnit()->userToSta(0.01);
  for (const sta::RiseFall* rf : sta::RiseFall::range()) {
    sta_->makePiElmore(driver, rf, sta::MinMaxAll::all(), 0, 0, 0);
    sta_->setElmore(driver, load, rf, sta::MinMaxAll::all(), elmore);
  }
  defineClock("clk2");

  const std::vector<std::unique_ptr<ClockTree>> built
      = buildClockTrees(sta_.get(),
                        sta_->scenes().front(),
                        sta_->cmdMode()->sdc()->findClock("clk2"));
  ASSERT_EQ(built.size(), 1);
  ASSERT_EQ(built.front()->getTotalFanout(true), 1);
  const ClockTreeDiagram diagram = layoutClockTreeDiagram(*built.front());
  ASSERT_GT(diagram.max_delay, diagram.min_delay);
  std::map<std::string, Node> nodes = byName(diagram);
  EXPECT_GT(nodes["fb"].pos.y - nodes["fa"].pos.y, 1);
}

// A macro is as tall as the insertion delay at its clock pin, which a source
// latency, moving the whole tree, leaves as it is.
TEST_F(ClockTreeDiagramTest, AMacrosHeightIgnoresTheSourceLatency)
{
  odb::dbLib* macros = tst::makeLib(getDb(), getDb()->getTech(), "macros");
  odb::dbMaster* macro
      = tst::makeMaster(macros,
                        "CLOCK_MACRO",
                        10000,
                        10000,
                        {{.name = "CK", .sig_type = odb::dbSigType::CLOCK},
                         {.name = "D"},
                         {.name = "Q", .io_type = odb::dbIoType::OUTPUT}},
                        odb::dbMasterType::BLOCK);
  sta_->postReadLef(/*tech=*/nullptr, macros);
  readLiberty("_main/openroad/web/test/clock_tree_macro.lib");
  place(macro, "m0", {60000, 30000}, {{"c4", "CK"}});

  const Node before = byName(layout())["m0"];
  ASSERT_EQ(before.kind, Kind::kMacro);
  ASSERT_GT(before.delay_y, 0);
  setSourceLatency(0.5);
  const Node after = byName(layout())["m0"];
  EXPECT_NEAR(after.delay_y, before.delay_y, 1e-3 * before.delay_y);
}

// Clock gates are circles, filled lighter than their outline as Qt fills them:
// a circle covers more than the buffer triangle of the same size.
TEST_F(ClockTreeDiagramTest, ClockGatesAreFilled)
{
  TileGenerator tiles(getDb(), /*sta=*/nullptr, getLogger());
  constexpr int kWidth = 300;
  constexpr int kHeight = 200;
  auto count = [&](const ClockTreeDiagram& diagram, const Color& color) {
    const std::vector<unsigned char> image
        = renderClockTreeDiagram(diagram, kWidth, kHeight, tiles);
    int n = 0;
    for (size_t i = 0; i + 3 < image.size(); i += 4) {
      n += image[i] == color.r && image[i + 1] == color.g
                   && image[i + 2] == color.b
               ? 1
               : 0;
    }
    return n;
  };
  ClockTreeDiagram diagram = layout();
  const int buffers = count(diagram, {.r = 127, .g = 127, .b = 255, .a = 255});
  ASSERT_GT(buffers, 0);
  for (Node& node : diagram.nodes) {
    if (node.kind == Kind::kBuffer) {
      node.kind = Kind::kClockGate;
    }
  }
  EXPECT_GT(count(diagram, {.r = 255, .g = 127, .b = 255, .a = 255}), buffers)
      << "Qt::magenta lighter";
}

class ScriptViewClockImageTest : public ClockTreeTest
{
 protected:
  struct Saved
  {
    std::string clock;
    std::string filename;
    int width;
    int height;
  };

  void SetUp() override
  {
    ClockTreeTest::SetUp();
    view_.setClockTreeImageWriter([this](const ClockTree& tree,
                                         const std::string& filename,
                                         const int width,
                                         const int height) {
      saved_.push_back({
          .clock = tree.getClock()->name(),
          .filename = filename,
          .width = width,
          .height = height,
      });
    });
  }

  ScriptView view_{getDb(), getSta(), getLogger()};
  std::vector<Saved> saved_;
};

// As ClockWidget::saveImage: the clock becomes the viewer's, and the viewer
// is left hidden, as it was.
TEST_F(ScriptViewClockImageTest, SavesTheClockAndLeavesTheViewerAsItWas)
{
  view_.saveClockTreeImage("clk", "tree.png", "", 300, std::nullopt);
  ASSERT_EQ(saved_.size(), 1);
  EXPECT_EQ(saved_[0].clock, "clk");
  EXPECT_EQ(saved_[0].filename, "tree.png");
  EXPECT_EQ(saved_[0].width, 300);
  EXPECT_EQ(saved_[0].height, 1024) << "save_image -web's default size";
  EXPECT_EQ(view_.frame().clock_tree, nullptr) << "the viewer stays hidden";

  view_.showWidget("Clock Tree Viewer", true);
  ASSERT_NE(view_.frame().clock_tree, nullptr);
  EXPECT_EQ(view_.frame().clock_tree->getClock()->name(), "clk");
}

// As save_image -web, a size too large to draw is clamped, with a warning.
TEST_F(ScriptViewClockImageTest, AHugeSizeIsClamped)
{
  getLogger()->redirectStringBegin();
  view_.saveClockTreeImage("clk", "tree.png", "", 100000, std::nullopt);
  EXPECT_NE(getLogger()->redirectStringEnd().find("WEB-0144"),
            std::string::npos);
  ASSERT_EQ(saved_.size(), 1);
  EXPECT_EQ(saved_[0].width, 8192);
  EXPECT_EQ(saved_[0].height, 1024);
}

// The error leaves the viewer hidden, as it was.
TEST_F(ScriptViewClockImageTest, AnUnknownSceneOrClockIsAnError)
{
  EXPECT_THROW(view_.saveClockTreeImage(
                   "clk", "tree.png", "nope", std::nullopt, std::nullopt),
               std::runtime_error);
  EXPECT_THROW(view_.saveClockTreeImage(
                   "nope", "tree.png", "", std::nullopt, std::nullopt),
               std::runtime_error);
  EXPECT_TRUE(saved_.empty());
  EXPECT_EQ(view_.frame().clock_tree, nullptr) << "the viewer stays hidden";
}

}  // namespace
}  // namespace web

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// What save_image -web draws of the registered renderers and heat maps.

#include <unistd.h>

#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "shape_collector.h"
#include "tcl.h"
#include "third-party/lodepng/lodepng.h"
#include "tst/nangate45_fixture.h"
#include "utl/Logger.h"
#include "web/core.h"
#include "web/heatMap.h"
#include "web/web.h"

namespace web {
namespace {

constexpr int kSide = 100000;
constexpr int kWidth = 200;
// The middle of the die, where nothing else is drawn.
odb::Rect objectsRect()
{
  return {40000, 40000, 60000, 60000};
}
odb::Rect layerRect()
{
  return {20000, 70000, 30000, 80000};
}

// Draws a semi-transparent square in drawObjects and another in drawLayer
// (metal1 only), each while its control is on.
class SquaresRenderer : public Renderer
{
 public:
  SquaresRenderer()
  {
    addDisplayControl("Objects", true);
    addDisplayControl("Layer", true);
  }

  const char* getDisplayControlGroupName() override { return "Squares"; }

  void drawObjects(Painter& painter) override
  {
    if (checkDisplayControl("Objects")) {
      fill(painter, objectsRect());
    }
  }

  void drawLayer(odb::dbTechLayer* layer, Painter& painter) override
  {
    if (layer->getName() == "metal1" && checkDisplayControl("Layer")) {
      fill(painter, layerRect());
    }
  }

 private:
  static void fill(Painter& painter, const odb::Rect& rect)
  {
    const Painter::Color color(255, 0, 0, 100);
    painter.setPen(color, /*cosmetic=*/true);
    painter.setBrush(color);
    painter.drawRect(rect);
  }
};

// One value everywhere, counting what the renderer and the image ask of it.
class CountingHeatMap : public HeatMapDataSource
{
 public:
  CountingHeatMap(utl::Logger* logger, const std::string& name)
      : HeatMapDataSource(logger, name, name)
  {
  }

  void onShow() override
  {
    ++shows;
    HeatMapDataSource::onShow();
  }
  void onHide() override
  {
    ++hides;
    HeatMapDataSource::onHide();
  }

  int populates = 0;
  int shows = 0;
  int hides = 0;
  // False: populating fails, as RUDY's does with an unplaced instance.
  bool populate_ok = true;

 protected:
  bool populateMap() override
  {
    ++populates;
    if (!populate_ok) {
      return false;
    }
    addToMap(getBounds(), 50.0);
    return true;
  }

  void combineMapData(bool /* base_has_value */,
                      double& base,
                      const double new_data,
                      double /* data_area */,
                      double /* intersection_area */,
                      double /* rect_area */) override
  {
    base = new_data;
  }

  // As Placement and Pin Density: hiding it releases the map.
  bool destroyMapOnNotVisible() const override { return true; }
};

class ImageRenderersTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, kSide, kSide));
    interp_ = Tcl_CreateInterp();
    server_ = std::make_unique<WebServer>(
        getDb(), /*sta=*/nullptr, getLogger(), interp_);
  }

  void TearDown() override
  {
    // ~WebServer leaves the renderer hooks and the headless viewer installed;
    // stop() removes them, so no later test sees this server's.
    if (server_->isRunning()) {
      server_->stop();
    }
    server_.reset();
    Tcl_DeleteInterp(interp_);
    for (const std::string& path : files_) {
      std::filesystem::remove(path);
    }
  }

  // Installs the renderer hooks that draw debug renderers into tiles.
  void serve()
  {
    server_->serve(0, "127.0.0.1", BrowserLaunch::kNever, std::string(32, 'a'));
  }

  // The RGBA pixels of save_image -web over the die with `options`.
  std::vector<unsigned char> image(const std::map<std::string, bool>& options
                                   = {})
  {
    const std::string path
        = std::filesystem::temp_directory_path()
          / ("web_image_renderers_" + std::to_string(::getpid()) + "_"
             + std::to_string(files_.size()) + ".png");
    files_.push_back(path);
    server_->saveImage(path, 0, 0, kSide, kSide, kWidth, 0, options);
    std::vector<unsigned char> rgba;
    unsigned width = 0;
    unsigned height = 0;
    EXPECT_EQ(lodepng::decode(rgba, width, height, path), 0u);
    EXPECT_EQ(width, static_cast<unsigned>(kWidth));
    return rgba;
  }

  // The pixel at the middle of `rect`.
  static std::array<unsigned char, 4> pixel(
      const std::vector<unsigned char>& rgba,
      const odb::Rect& rect)
  {
    const int x = rect.xCenter() * kWidth / kSide;
    const int y = (kSide - rect.yCenter()) * kWidth / kSide;
    const size_t at = (static_cast<size_t>(y) * kWidth + x) * 4;
    return {rgba.at(at), rgba.at(at + 1), rgba.at(at + 2), rgba.at(at + 3)};
  }

  Tcl_Interp* interp_ = nullptr;
  std::unique_ptr<WebServer> server_;
  std::vector<std::string> files_;
};

// A renderer that draws only in drawLayer shows in the image, once per
// visible layer as in Qt, and not on a hidden layer.
TEST_F(ImageRenderersTest, DrawLayerIsDrawnForTheVisibleLayers)
{
  const std::vector<unsigned char> plain = image();
  SquaresRenderer squares;
  Gui::get()->registerRenderer(&squares);
  const std::vector<unsigned char> drawn = image();
  const std::vector<unsigned char> hidden = image({{"Layers/metal1", false}});
  Gui::get()->unregisterRenderer(&squares);
  EXPECT_NE(pixel(drawn, layerRect()), pixel(plain, layerRect()));
  EXPECT_NE(pixel(drawn, objectsRect()), pixel(plain, objectsRect()));
  EXPECT_EQ(pixel(hidden, layerRect()), pixel(plain, layerRect()));
}

// With debug_renderers on and the hooks installed, the image's own pass still
// draws each renderer once: a second draw comes out darker in a
// semi-transparent fill.
TEST_F(ImageRenderersTest, DebugRenderersDrawEachRendererOnce)
{
  serve();
  SquaresRenderer squares;
  Gui::get()->registerRenderer(&squares);
  const std::vector<unsigned char> once = image();
  const std::vector<unsigned char> debug = image({{"debug_renderers", true}});
  Gui::get()->unregisterRenderer(&squares);
  EXPECT_EQ(pixel(debug, objectsRect()), pixel(once, objectsRect()));
  EXPECT_EQ(pixel(debug, layerRect()), pixel(once, layerRect()));
}

// An image's renderer option holds with debug_renderers on too, and the shared
// control is left as it was.
TEST_F(ImageRenderersTest, AnOptionHoldsWithDebugRenderersOn)
{
  serve();
  const std::vector<unsigned char> plain = image({{"debug_renderers", true}});
  SquaresRenderer squares;
  Gui::get()->registerRenderer(&squares);
  const std::vector<unsigned char> off = image({
      {"debug_renderers", true},
      {"Squares/Objects", false},
      {"Squares/Layer", false},
  });
  const std::vector<unsigned char> on = image({{"debug_renderers", true}});
  Gui::get()->unregisterRenderer(&squares);
  EXPECT_EQ(pixel(off, objectsRect()), pixel(plain, objectsRect()));
  EXPECT_EQ(pixel(off, layerRect()), pixel(plain, layerRect()));
  EXPECT_NE(pixel(on, objectsRect()), pixel(plain, objectsRect()));
  EXPECT_TRUE(Gui::get()->checkRendererControl("Squares/Objects"))
      << "the shared control is left as it was";
}

// A heat map only the image turns on is built for that image, from its data,
// without showing it: no onShow/onHide, the shared control stays off.
TEST_F(ImageRenderersTest, AnImagesHeatMapLeavesTheSharedStateAlone)
{
  CountingHeatMap heat_map(getLogger(), "Counting");
  heat_map.setChip(chip_);
  Gui::get()->registerHeatMap(&heat_map);
  const std::vector<unsigned char> plain = image();
  const std::vector<unsigned char> first
      = image({{"Heat Maps/Counting", true}});
  const std::vector<unsigned char> second
      = image({{"Heat Maps/Counting", true}});
  const std::vector<unsigned char> after = image();
  Gui::get()->unregisterHeatMap(&heat_map);
  EXPECT_NE(pixel(first, objectsRect()), pixel(plain, objectsRect()));
  EXPECT_EQ(pixel(second, objectsRect()), pixel(first, objectsRect()));
  EXPECT_EQ(after, plain);
  EXPECT_EQ(heat_map.shows, 0);
  EXPECT_EQ(heat_map.hides, 0);
  EXPECT_EQ(heat_map.populates, 2) << "built for each image that shows it";
  EXPECT_FALSE(Gui::get()->checkRendererControl("Heat Maps/Counting"));
}

// The shared controls' heat map is shown, kept and reused from image to
// image; an image of another heat map, which turns it off in the image's
// copy, neither hides it nor releases its map, and an image that turns it off
// does not draw it.
TEST_F(ImageRenderersTest, AnotherHeatMapsImageLeavesTheSharedOneShown)
{
  CountingHeatMap shared(getLogger(), "Shared");
  CountingHeatMap other(getLogger(), "Other");
  shared.setChip(chip_);
  other.setChip(chip_);
  Gui::get()->registerHeatMap(&shared);
  Gui::get()->registerHeatMap(&other);
  const std::vector<unsigned char> plain = image();
  Gui::get()->setRendererControl("Heat Maps/Shared", true);
  const std::vector<unsigned char> first = image();
  image({{"Heat Maps/Other", true}});
  const std::vector<unsigned char> off = image({{"Heat Maps/Shared", false}});
  const std::vector<unsigned char> again = image();
  Gui::get()->setRendererControl("Heat Maps/Shared", false);
  Gui::get()->unregisterHeatMap(&other);
  Gui::get()->unregisterHeatMap(&shared);
  EXPECT_EQ(again, first);
  EXPECT_NE(first, plain);
  EXPECT_EQ(off, plain) << "drawn in an image that turns it off";
  EXPECT_EQ(shared.shows, 1);
  EXPECT_EQ(shared.hides, 0);
  EXPECT_EQ(shared.populates, 1) << "the shown map is reused";
  EXPECT_EQ(other.shows, 0);
  EXPECT_EQ(other.hides, 0);
}

// The shared controls' heat map moved to another chip, as a new design read
// moves it, is shown again there, so its callbacks follow the new block.
TEST_F(ImageRenderersTest, ASharedHeatMapIsShownAgainOnANewChip)
{
  CountingHeatMap heat_map(getLogger(), "Moving");
  heat_map.setChip(chip_);
  Gui::get()->registerHeatMap(&heat_map);
  Gui::get()->setRendererControl("Heat Maps/Moving", true);
  image();
  odb::dbChip* other
      = odb::dbChip::create(getDb(), getDb()->getTech(), "other");
  odb::dbBlock* block = odb::dbBlock::create(other, "other");
  block->setDieArea(odb::Rect(0, 0, kSide, kSide));
  // What Gui::getHeatMaps does when the design changes.
  heat_map.setChip(other);
  heat_map.destroyMap();
  image();
  Gui::get()->setRendererControl("Heat Maps/Moving", false);
  Gui::get()->unregisterHeatMap(&heat_map);
  EXPECT_EQ(heat_map.shows, 2);
  EXPECT_EQ(heat_map.hides, 1) << "hidden from the old chip first";
}

// A block destroyed and created again on the same chip, as a new design read
// can do at the old addresses, is shown again and its map built anew.
TEST_F(ImageRenderersTest, ASharedHeatMapIsShownAgainOnANewBlock)
{
  CountingHeatMap heat_map(getLogger(), "Reborn");
  heat_map.setChip(chip_);
  Gui::get()->registerHeatMap(&heat_map);
  Gui::get()->setRendererControl("Heat Maps/Reborn", true);
  image();
  odb::dbBlock::destroy(block_);
  block_ = odb::dbBlock::create(chip_, "reborn");
  block_->setDieArea(odb::Rect(0, 0, kSide, kSide));
  image();
  Gui::get()->setRendererControl("Heat Maps/Reborn", false);
  Gui::get()->unregisterHeatMap(&heat_map);
  EXPECT_EQ(heat_map.shows, 2);
  EXPECT_EQ(heat_map.hides, 1);
  EXPECT_EQ(heat_map.populates, 2) << "the old block's map is not reused";
}

// A heat map shown before it has a chip, as Qt paints a 3DBlox design before
// MainWindow::setBlock, is shown again once it is given one.
TEST_F(ImageRenderersTest, AHeatMapShownWithoutAChipIsShownAgainOnOne)
{
  CountingHeatMap heat_map(getLogger(), "Late");
  Gui* gui = Gui::get();
  gui->registerHeatMap(&heat_map);
  gui->setRendererControl("Heat Maps/Late", true);
  Renderer* renderer = nullptr;
  for (Renderer* candidate : gui->renderers()) {
    if (gui->isHeatMapRenderer(candidate)
        && candidate->getDisplayControls().contains("Late")) {
      renderer = candidate;
    }
  }
  ASSERT_NE(renderer, nullptr);
  ShapeCollector painter;
  renderer->drawObjects(painter);
  heat_map.setChip(chip_);
  renderer->drawObjects(painter);
  gui->setRendererControl("Heat Maps/Late", false);
  gui->unregisterHeatMap(&heat_map);
  EXPECT_EQ(heat_map.shows, 2) << "not shown again on the chip";
  EXPECT_EQ(heat_map.hides, 1);
}

// A map that fails to populate is tried once per image, so its warning (such
// as RUDY's GRT-0120) is printed once.
TEST_F(ImageRenderersTest, AFailingMapIsPopulatedOncePerImage)
{
  CountingHeatMap heat_map(getLogger(), "Failing");
  heat_map.setChip(chip_);
  heat_map.populate_ok = false;
  Gui::get()->registerHeatMap(&heat_map);
  image({{"Heat Maps/Failing", true}});
  Gui::get()->unregisterHeatMap(&heat_map);
  EXPECT_EQ(heat_map.populates, 1);
}

}  // namespace
}  // namespace web

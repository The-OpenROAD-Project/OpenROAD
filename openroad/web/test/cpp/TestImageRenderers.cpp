// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// What save_image -web draws of the registered renderers.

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

// Counts when its first viewer shows it and its last one hides it.
class CountingHeatMap : public HeatMapDataSource
{
 public:
  explicit CountingHeatMap(utl::Logger* logger)
      : HeatMapDataSource(logger, "Counting", "Counting")
  {
  }

  void onShow() override { ++shows; }
  void onHide() override { ++hides; }

  int shows = 0;
  int hides = 0;

 protected:
  bool populateMap() override
  {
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

// The image draws its heat map itself, so the heat map's renderer is not drawn
// with the others: it would draw the map a second time and still show it once
// its control is off.
TEST_F(ImageRenderersTest, AHeatMapIsNotDrawnAmongTheRenderers)
{
  CountingHeatMap heat_map(getLogger());
  heat_map.setChip(chip_);
  Gui::get()->registerHeatMap(&heat_map);
  const std::vector<unsigned char> plain = image();
  Gui::get()->setRendererControl("Heat Maps/Counting", true);
  const std::vector<unsigned char> drawn = image();
  Gui::get()->setRendererControl("Heat Maps/Counting", false);
  const int hides = heat_map.hides;
  Gui::get()->unregisterHeatMap(&heat_map);
  EXPECT_NE(pixel(drawn, objectsRect()), pixel(plain, objectsRect()));
  EXPECT_EQ(heat_map.shows, 1);
  EXPECT_EQ(hides, 1) << "a renderer still shows the map";
}

}  // namespace
}  // namespace web

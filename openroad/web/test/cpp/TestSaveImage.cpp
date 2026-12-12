// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <unistd.h>

#include <algorithm>
#include <any>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "boost/json/parse.hpp"
#include "color.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "third-party/lodepng/lodepng.h"
#include "tile_generator.h"
#include "timing_path_painter.h"
#include "timing_report.h"
#include "tst/nangate45_fixture.h"
#include "web/core.h"
#include "web/descriptor_registry.h"
#include "web/heatMap.h"
#include "web/web.h"

namespace web {
namespace {

class SaveImageTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
    placeInst("BUF_X16", "buf1", 10000, 10000);
    makeTileGen();
  }

  void TearDown() override
  {
    // Clean up any output files.
    for (const auto& path : output_files_) {
      std::filesystem::remove(path);
    }
  }

  void makeTileGen()
  {
    tile_gen_ = std::make_unique<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
    tile_gen_->eagerInit();
  }

  odb::dbInst* placeInst(const char* master_name,
                         const char* inst_name,
                         int x,
                         int y)
  {
    odb::dbMaster* master = lib_->findMaster(master_name);
    EXPECT_NE(master, nullptr) << "Master not found: " << master_name;
    odb::dbInst* inst = odb::dbInst::create(block_, master, inst_name);
    inst->setLocation(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return inst;
  }

  // Create a BTerm pin on a metal layer at the die boundary.
  void makeBTermAtEdge(const char* name,
                       const char* layer_name,
                       int x,
                       int y,
                       int w,
                       int h,
                       odb::dbIoType io_type = odb::dbIoType::INPUT)
  {
    odb::dbNet* net = odb::dbNet::create(block_, name);
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, name);
    bterm->setIoType(io_type);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbTechLayer* layer = getDb()->getTech()->findLayer(layer_name);
    ASSERT_NE(layer, nullptr);
    odb::dbBox::create(bpin, layer, x, y, x + w, y + h);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  // Save to a temp file and register for cleanup.
  std::string tempPng(const std::string& label)
  {
    std::string path
        = std::filesystem::temp_directory_path()
          / ("web_test_" + label + "_" + std::to_string(::getpid()) + ".png");
    output_files_.push_back(path);
    return path;
  }

  // Decode a PNG file from disk; returns RGBA pixels.
  std::vector<unsigned char> decodePngFile(const std::string& path,
                                           unsigned& width,
                                           unsigned& height)
  {
    std::vector<unsigned char> pixels;
    unsigned err = lodepng::decode(pixels, width, height, path);
    EXPECT_EQ(err, 0u) << lodepng_error_text(err);
    return pixels;
  }

  static bool hasNonTransparentPixel(const std::vector<unsigned char>& rgba)
  {
    for (size_t i = 3; i < rgba.size(); i += 4) {
      if (rgba[i] > 0) {
        return true;
      }
    }
    return false;
  }

  // True if any visible pixel isn't part of the always-on die/core outline,
  // which getBounds() now guarantees is in every saved image.  Matches
  // TileGeneratorTest::hasNonOutlinePixel: the outline is kOutlineGray and
  // alpha is NOT checked, because its edge pixels can come back at partial
  // coverage while the RGB stays put.  Testing by colour rather than by carving
  // out a border keeps the die edge itself in scope — that is where pin markers
  // are drawn.
  static bool hasNonOutlinePixel(const std::vector<unsigned char>& rgba)
  {
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
      if (rgba[i + 3] == 0) {
        continue;
      }
      if (rgba[i] != kOutlineGray.r || rgba[i + 1] != kOutlineGray.g
          || rgba[i + 2] != kOutlineGray.b) {
        return true;
      }
    }
    return false;
  }

  static size_t countNonTransparentPixels(
      const std::vector<unsigned char>& rgba)
  {
    size_t count = 0;
    for (size_t i = 3; i < rgba.size(); i += 4) {
      if (rgba[i] > 0) {
        ++count;
      }
    }
    return count;
  }

  static constexpr Color kBg{.r = 0x12, .g = 0x34, .b = 0x56, .a = 255};

  static bool isOnlyBackground(const std::vector<unsigned char>& rgba)
  {
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
      if (rgba[i] != kBg.r || rgba[i + 1] != kBg.g || rgba[i + 2] != kBg.b
          || rgba[i + 3] != kBg.a) {
        return false;
      }
    }
    return true;
  }

  // An area that misses the design: a side x side image of kBg only, with the
  // warning that says so.
  void expectOnlyBackground(const odb::Rect& area,
                            const int width_px,
                            const int side)
  {
    int w = 0;
    int h = 0;
    std::vector<unsigned char> rgba;
    getLogger()->redirectStringBegin();
    EXPECT_NO_THROW(rgba = tile_gen_->renderImageBuffer(
                        area, width_px, 0, {}, kBg, &w, &h));
    EXPECT_NE(getLogger()->redirectStringEnd().find("WEB-0144"),
              std::string::npos);
    EXPECT_EQ(w, side);
    EXPECT_EQ(h, side);
    EXPECT_EQ(rgba.size(), static_cast<std::size_t>(w) * h * 4);
    EXPECT_TRUE(isOnlyBackground(rgba));
  }

  // Only _instances and the tech layers stacked: the pins and every overlay
  // off, including `regions` and the instance names, which default ON.
  static TileVisibility noOverlaysVis()
  {
    TileVisibility vis;
    vis.pins = false;
    vis.regions = false;
    vis.mfg_grid = false;
    vis.access_points = false;
    vis.gcell_grid = false;
    vis.rudy = false;
    vis.routing_congestion = false;
    vis.inst_names = false;
    return vis;
  }

  std::unique_ptr<TileGenerator> tile_gen_;
  std::vector<std::string> output_files_;
};

// ─── Basic functionality ─────────────────────────────────────────────────────

TEST_F(SaveImageTest, DefaultProducesValidPng)
{
  const std::string path = tempPng("default");
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 0, 0, {});

  ASSERT_TRUE(std::filesystem::exists(path));
  unsigned w = 0, h = 0;
  auto pixels = decodePngFile(path, w, h);
  EXPECT_GT(w, 0u);
  EXPECT_GT(h, 0u);
  // Should contain visible content (placed instance).
  EXPECT_TRUE(hasNonTransparentPixel(pixels));
  // No background named, so what the tiles did not draw stays transparent --
  // which is what the GIF frames want.
  EXPECT_EQ(pixels[3], 0) << "the corner is outside the die";
}

// A saved image is looked at on its own, not composited over something else,
// so it carries a background the way the Qt save_image does (which passes
// options_->background()).  Everything the tiles leave untouched must come out
// in that color, opaque.
TEST_F(SaveImageTest, BackgroundFillsWhatTheTilesDoNotDraw)
{
  const std::string path = tempPng("bg_blue");
  const Color blue{.r = 0x12, .g = 0x34, .b = 0x56, .a = 255};
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 0, 0, {}, blue);

  unsigned w = 0, h = 0;
  const auto pixels = decodePngFile(path, w, h);
  ASSERT_GT(w * h, 0u);
  for (size_t i = 3; i < pixels.size(); i += 4) {
    ASSERT_EQ(pixels[i], 255) << "transparent pixel at " << (i / 4);
  }
  // The corner is outside the die, so nothing composites over it.
  EXPECT_EQ(pixels[0], blue.r);
  EXPECT_EQ(pixels[1], blue.g);
  EXPECT_EQ(pixels[2], blue.b);
}

// `save_image -web` goes through WebServer, which picks the background out of
// the state the browser last synced -- that is what makes the file match what
// the user is looking at.  Anything else, a plain headless run with no browser
// included, falls back to black.
TEST_F(SaveImageTest, BackgroundComesFromTheViewerState)
{
  constexpr Color kBlack{.r = 0, .g = 0, .b = 0, .a = 255};
  struct Case
  {
    const char* label;
    const char* state;  // nullptr: nothing ever synced
    Color want;
  };
  const Case cases[] = {
      {"nostate", nullptr, kBlack},
      {"color",
       R"({"version":1,"entries":{"or_bg_color":"#123456"}})",
       Color{.r = 0x12, .g = 0x34, .b = 0x56, .a = 255}},
      {"garbage",
       R"({"version":1,"entries":{"or_bg_color":"nonsense"}})",
       kBlack},
  };

  for (const Case& c : cases) {
    WebServer server(getDb(), /*sta=*/nullptr, getLogger(), /*interp=*/nullptr);
    if (c.state != nullptr) {
      server.initLogger();  // creates the hook that holds the synced state
      server.setDisplayState(c.state);
    }
    const std::string path = tempPng(c.label);
    server.saveImage(path, 0, 0, 0, 0, /*width_px=*/0, /*dbu_per_pixel=*/0, {});

    unsigned w = 0, h = 0;
    const auto pixels = decodePngFile(path, w, h);
    ASSERT_GE(pixels.size(), 4u) << c.label;
    // The corner is outside the die: the background and nothing else.
    EXPECT_EQ(pixels[0], c.want.r) << c.label;
    EXPECT_EQ(pixels[1], c.want.g) << c.label;
    EXPECT_EQ(pixels[2], c.want.b) << c.label;
    EXPECT_EQ(pixels[3], c.want.a) << c.label;
  }
}

// `save_image -web -display_option {cluster_view true}` is the headless path
// to the per-cluster plot the MPL clustering data exists for: it must paint
// the palette color of each instance's dbGroup on top of the base layers.
TEST_F(SaveImageTest, ClusterViewColorsInstancesByGroup)
{
  odb::dbGroup* group = odb::dbGroup::create(block_, "cluster_1");
  group->setType(odb::dbGroupType::VISUAL_DEBUG);
  group->addInst(block_->findInst("buf1"));

  TileVisibility vis;
  vis.cluster_view = true;
  const std::string path = tempPng("cluster_view");
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 512, 0, vis);

  ASSERT_TRUE(std::filesystem::exists(path));
  unsigned w = 0, h = 0;
  auto pixels = decodePngFile(path, w, h);
  EXPECT_EQ(w, 512u);

  // The first palette color is opaque red at alpha 100, blended over the
  // instance's own dark fill, so look for a pixel whose red channel clearly
  // dominates instead of an exact match.
  bool reddish = false;
  for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
    if (pixels[i + 3] > 0 && pixels[i] > 60 && pixels[i] > 2 * pixels[i + 1]
        && pixels[i] > 2 * pixels[i + 2]) {
      reddish = true;
      break;
    }
  }
  EXPECT_TRUE(reddish) << "no cluster-colored pixel in the saved image";
}

// The sibling overlay: both save paths stack their layer from the same
// visibility flag, so neither one can be wired up without the other.
TEST_F(SaveImageTest, ModuleViewColorsInstancesByModule)
{
  // Needs a generator with STA: the module report — and so the default color
  // map — is empty without one.  The fixture's instances already belong to the
  // top module, which is what the overlay colors them by.
  TileGenerator gen(getDb(), getSta(), getLogger());
  gen.eagerInit();

  const std::string plain_path = tempPng("module_off");
  gen.saveImage(plain_path, odb::Rect(0, 0, 0, 0), 256, 0, {});

  TileVisibility vis;
  vis.module_view = true;
  const std::string module_path = tempPng("module_on");
  gen.saveImage(module_path, odb::Rect(0, 0, 0, 0), 256, 0, vis);

  unsigned w1 = 0, h1 = 0, w2 = 0, h2 = 0;
  auto plain = decodePngFile(plain_path, w1, h1);
  auto with_option = decodePngFile(module_path, w2, h2);
  ASSERT_EQ(w1, w2);
  ASSERT_EQ(h1, h2);
  EXPECT_NE(plain, with_option)
      << "module_view produced the same image as no option at all";
}

// Without any group in the database the option must not change the output —
// and must not error out either, just warn.
TEST_F(SaveImageTest, ClusterViewWithoutGroupsMatchesTheDefaultImage)
{
  const std::string plain_path = tempPng("cluster_off");
  tile_gen_->saveImage(plain_path, odb::Rect(0, 0, 0, 0), 256, 0, {});

  TileVisibility vis;
  vis.cluster_view = true;
  const std::string cluster_path = tempPng("cluster_on_nogroups");
  tile_gen_->saveImage(cluster_path, odb::Rect(0, 0, 0, 0), 256, 0, vis);

  unsigned w1 = 0, h1 = 0, w2 = 0, h2 = 0;
  auto plain = decodePngFile(plain_path, w1, h1);
  auto with_option = decodePngFile(cluster_path, w2, h2);
  EXPECT_EQ(w1, w2);
  EXPECT_EQ(h1, h2);
  EXPECT_EQ(plain, with_option);
}

// A file that cannot be written is an error, not a "Saved" message.
TEST_F(SaveImageTest, UnwritableFileIsAnError)
{
  const std::filesystem::path missing
      = std::filesystem::temp_directory_path()
        / ("web_test_missing_" + std::to_string(::getpid()));
  const std::string path = (missing / "image.png").string();
  ASSERT_FALSE(std::filesystem::exists(missing));

  EXPECT_THROW(tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 0, 0, {}),
               std::exception);
  EXPECT_FALSE(std::filesystem::exists(path));
}

// Tiles are rasterized on transparency, so the pixels no layer covers come out
// transparent by default.  A caller saving what a viewer shows passes that
// viewer's background instead -- what WebServer::saveImage does, so that
// `save_image -web` matches the Qt GUI's opaque background rather than writing
// a transparent PNG.
TEST_F(SaveImageTest, BackgroundFillsUncoveredPixels)
{
  const std::string default_path = tempPng("bg_default");
  tile_gen_->saveImage(default_path, odb::Rect(0, 0, 0, 0), 256, 0, {});

  // Deliberately not black: black would also be what a transparent pixel
  // decodes to, and this has to show the fill color is the one honoured.
  constexpr Color kMagenta{.r = 255, .g = 0, .b = 255, .a = 255};
  const std::string filled_path = tempPng("bg_filled");
  tile_gen_->saveImage(
      filled_path, odb::Rect(0, 0, 0, 0), 256, 0, {}, kMagenta);

  unsigned default_w = 0, default_h = 0;
  const auto default_pixels = decodePngFile(default_path, default_w, default_h);
  EXPECT_LT(countNonTransparentPixels(default_pixels),
            default_pixels.size() / 4)
      << "the default should leave the uncovered pixels transparent";

  unsigned filled_w = 0, filled_h = 0;
  const auto filled_pixels = decodePngFile(filled_path, filled_w, filled_h);
  ASSERT_EQ(filled_w, default_w);
  ASSERT_EQ(filled_h, default_h);
  EXPECT_EQ(countNonTransparentPixels(filled_pixels), filled_pixels.size() / 4)
      << "a background makes every pixel opaque";
  // The margin corner is outside the die, so no layer draws there and the
  // background is all that is left.
  ASSERT_GE(filled_pixels.size(), 4u);
  EXPECT_EQ(filled_pixels[0], kMagenta.r);
  EXPECT_EQ(filled_pixels[1], kMagenta.g);
  EXPECT_EQ(filled_pixels[2], kMagenta.b);
  EXPECT_EQ(filled_pixels[3], kMagenta.a);
}

TEST_F(SaveImageTest, WidthOption)
{
  const std::string path = tempPng("width");
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 512, 0, {});

  unsigned w = 0, h = 0;
  decodePngFile(path, w, h);
  EXPECT_EQ(w, 512u);
}

TEST_F(SaveImageTest, ResolutionOption)
{
  const std::string path = tempPng("resolution");
  // 10 dbu per pixel on a 100000 dbu (+margin) design → ~10000+ pixels wide.
  // Use a coarser resolution to keep the test fast.
  const double dbu_per_pixel = 100.0;
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 0, dbu_per_pixel, {});

  unsigned w = 0, h = 0;
  decodePngFile(path, w, h);
  // Expected: ~100000 / 100 * 1.05 (bloat) ≈ 1050.
  // Allow some tolerance for rounding and bloat margin.
  EXPECT_GT(w, 500u);
  EXPECT_LT(w, 2000u);
}

// A zero-area request means the rect the viewer frames on -- the die area
// unioned with the block bbox -- plus 5% of its smaller dimension.  That is
// the rule Gui::saveImage gives the Qt path, so the two renderers frame a
// default save_image identically; framing on the die alone (or bloating by the
// LARGER dimension) put them a percent apart.
TEST_F(SaveImageTest, ZeroAreaFramesDieUnionBBoxWithMargin)
{
  // Place an instance past the right die edge so the bbox is not contained in
  // the die and the union is the only rect that covers both.
  placeInst("BUF_X16", "overhang", 99000, 50000);
  makeTileGen();

  odb::Rect expected = block_->getBBox()->getBox();
  expected.merge(block_->getDieArea());
  ASSERT_GT(expected.xMax(), block_->getDieArea().xMax())
      << "the overhanging instance should widen the union";
  expected.bloat(
      static_cast<int>(std::min(expected.dx(), expected.dy()) * 0.05),
      expected);

  const std::string zero_area_path = tempPng("frame_zero_area");
  tile_gen_->saveImage(zero_area_path, odb::Rect(0, 0, 0, 0), 512, 0, {});

  const std::string explicit_path = tempPng("frame_explicit");
  tile_gen_->saveImage(explicit_path, expected, 512, 0, {});

  unsigned zero_w = 0, zero_h = 0;
  const auto zero_pixels = decodePngFile(zero_area_path, zero_w, zero_h);
  unsigned explicit_w = 0, explicit_h = 0;
  const auto explicit_pixels
      = decodePngFile(explicit_path, explicit_w, explicit_h);

  EXPECT_EQ(zero_w, explicit_w);
  EXPECT_EQ(zero_h, explicit_h);
  EXPECT_EQ(zero_pixels, explicit_pixels)
      << "a zero-area save should render exactly that rect";
}

TEST_F(SaveImageTest, ExplicitAreaOption)
{
  const std::string path = tempPng("area");
  // Render only the bottom-left quadrant.
  const odb::Rect area(0, 0, 50000, 50000);
  tile_gen_->saveImage(path, area, 256, 0, {});

  unsigned w = 0, h = 0;
  auto pixels = decodePngFile(path, w, h);
  EXPECT_EQ(w, 256u);
  // Aspect ratio should be ~1:1 for a square area.
  EXPECT_EQ(h, 256u);
}

// ─── Visibility options ──────────────────────────────────────────────────────

TEST_F(SaveImageTest, VisibilityStdcellsOff)
{
  const std::string path = tempPng("vis_off");
  TileVisibility vis;
  vis.stdcells = false;
  // With stdcells hidden and no routing, the _instances layer holds nothing
  // but the die outline, which Qt draws regardless of instance visibility.
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 256, 0, vis);

  unsigned w = 0, h = 0;
  auto pixels = decodePngFile(path, w, h);
  EXPECT_FALSE(hasNonOutlinePixel(pixels));
}

TEST_F(SaveImageTest, VisibilityPinsOff_Markers)
{
  // Place a BTerm to generate pin markers.
  makeBTermAtEdge("clk", "metal1", 0, 50000, 200, 200);
  makeTileGen();

  const std::string path_on = tempPng("pins_on");
  TileVisibility vis_on;
  vis_on.stdcells = false;
  tile_gen_->saveImage(path_on, odb::Rect(0, 0, 0, 0), 512, 0, vis_on);

  const std::string path_off = tempPng("pins_off");
  TileVisibility vis_off;
  vis_off.stdcells = false;
  vis_off.pins = false;
  tile_gen_->saveImage(path_off, odb::Rect(0, 0, 0, 0), 512, 0, vis_off);

  unsigned w1 = 0, h1 = 0, w2 = 0, h2 = 0;
  auto pixels_on = decodePngFile(path_on, w1, h1);
  auto pixels_off = decodePngFile(path_off, w2, h2);

  // With pins on, there should be visible content from the marker.
  // With it off, no content.
  EXPECT_TRUE(hasNonTransparentPixel(pixels_on));
  EXPECT_NE(pixels_on, pixels_off);
}

TEST_F(SaveImageTest, VisibilityPinsOff)
{
  // BTerm shapes (tech layers + markers) should be hidden when vis.pins=false.
  makeBTermAtEdge("clk", "metal1", 0, 50000, 5000, 5000);
  makeTileGen();

  const std::string path_on = tempPng("bterm_on");
  TileVisibility vis_on;
  vis_on.stdcells = false;
  vis_on.pins = true;
  tile_gen_->saveImage(path_on, odb::Rect(0, 0, 0, 0), 512, 0, vis_on);

  const std::string path_off = tempPng("bterm_off");
  TileVisibility vis_off;
  vis_off.stdcells = false;
  vis_off.pins = false;
  tile_gen_->saveImage(path_off, odb::Rect(0, 0, 0, 0), 512, 0, vis_off);

  unsigned w1 = 0, h1 = 0, w2 = 0, h2 = 0;
  auto pixels_on = decodePngFile(path_on, w1, h1);
  auto pixels_off = decodePngFile(path_off, w2, h2);

  // The die and core outlines are drawn unconditionally on the _instances
  // pass (Qt drawChip parity), so the "pins off" image is never fully
  // transparent.  What the toggle must guarantee is that hiding pins only
  // ever takes pixels away — every BTerm shape and marker disappears and
  // nothing new is drawn in their place.
  EXPECT_TRUE(hasNonTransparentPixel(pixels_on))
      << "BTerm shapes should appear with vis.pins=true";
  EXPECT_LT(countNonTransparentPixels(pixels_off),
            countNonTransparentPixels(pixels_on))
      << "BTerm shapes should be hidden with vis.pins=false";
}

// ─── Edge cases ──────────────────────────────────────────────────────────────

TEST_F(SaveImageTest, EmptyDesign)
{
  // Create a fresh block with no instances.
  odb::dbChip::destroy(chip_);
  chip_ = odb::dbChip::create(getDb(), getDb()->getTech());
  block_ = odb::dbBlock::create(chip_, "empty");
  block_->setDefUnits(lib_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  makeTileGen();

  const std::string path = tempPng("empty");
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 256, 0, {});

  ASSERT_TRUE(std::filesystem::exists(path));
  unsigned w = 0, h = 0;
  auto pixels = decodePngFile(path, w, h);
  EXPECT_EQ(w, 256u);
  // A design with no shapes still has a floorplan: the die outline is drawn
  // and nothing else.
  EXPECT_FALSE(hasNonOutlinePixel(pixels));
  EXPECT_TRUE(hasNonTransparentPixel(pixels))
      << "the die outline should still be drawn";
}

// A hairline is authored as one CSS pixel, and drawLine's brush has to cover
// that many pixels: its radius came out (width-1)/2, so an EVEN width -- which
// is what hairlineCss() returns at dpr 2 -- lost a pixel and the stroke went
// down at half its width.  Measured on the GCell grid at dpr 2, where each
// vertical grid line must be two device pixels wide.
TEST_F(SaveImageTest, HairlineStrokesKeepTheirWidth)
{
  odb::dbGCellGrid* grid = odb::dbGCellGrid::create(block_);
  ASSERT_NE(grid, nullptr);
  grid->addGridPatternX(0, 11, 10000);
  grid->addGridPatternY(0, 11, 10000);
  makeTileGen();

  TileVisibility vis;
  vis.gcell_grid = true;
  const std::vector<unsigned char> png = tile_gen_->generateTile("_gcell_grid",
                                                                 0,
                                                                 0,
                                                                 0,
                                                                 vis,
                                                                 {},
                                                                 {},
                                                                 {},
                                                                 {},
                                                                 nullptr,
                                                                 nullptr,
                                                                 nullptr,
                                                                 nullptr,
                                                                 /*dpr=*/2.0);
  std::vector<unsigned char> pixels;
  unsigned w = 0, h = 0;
  ASSERT_EQ(lodepng::decode(pixels, w, h, png), 0u);
  constexpr unsigned kTileDimension = 512;
  ASSERT_EQ(w, kTileDimension);
  ASSERT_EQ(h, kTileDimension);
  ASSERT_EQ(pixels.size(),
            static_cast<size_t>(kTileDimension) * kTileDimension * 4);
  // Sampled on rows that hold only the vertical lines: a row ALONG a
  // horizontal line is lit all the way across.
  int runs = 0;
  for (unsigned y = 0; y < kTileDimension; ++y) {
    const size_t row = static_cast<size_t>(y) * kTileDimension * 4;
    int lit = 0;
    for (unsigned x = 0; x < kTileDimension; ++x) {
      lit += pixels[row + static_cast<size_t>(x) * 4 + 3] > 0;
    }
    if (lit == 0 || lit > 60) {
      continue;
    }
    int run = 0;
    for (unsigned x = 0; x <= kTileDimension; ++x) {
      const bool on = x < kTileDimension
                      && pixels[row + static_cast<size_t>(x) * 4 + 3] > 0;
      if (on) {
        ++run;
      } else if (run > 0) {
        EXPECT_GE(run, 2) << "grid line at x=" << x - run << " y=" << y
                          << " is thinner than the hairline width asked for";
        ++runs;
        run = 0;
      }
    }
  }
  EXPECT_GT(runs, 0) << "no vertical grid line was sampled";
}

// The die outline is a one-pixel stroke, and it has to survive the
// mosaic-to-image resample a saved image goes through, which picked a single
// nearest sample and so dropped whole edges at some widths.
// Checked across widths because which edge fell in a skipped column depended on
// the step between the two scales.
TEST_F(SaveImageTest, DieOutlineSurvivesEveryWidth)
{
  odb::dbChip::destroy(chip_);
  chip_ = odb::dbChip::create(getDb(), getDb()->getTech());
  block_ = odb::dbBlock::create(chip_, "outline_only");
  block_->setDefUnits(lib_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  makeTileGen();

  for (const int width : {300, 512, 700, 1024}) {
    const std::string path = tempPng("die_outline_" + std::to_string(width));
    tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), width, 0, {});

    unsigned w = 0, h = 0;
    const std::vector<unsigned char> pixels = decodePngFile(path, w, h);
    const unsigned expected_dimension = static_cast<unsigned>(width);
    ASSERT_EQ(w, expected_dimension);
    ASSERT_EQ(h, expected_dimension);
    ASSERT_EQ(pixels.size(),
              static_cast<size_t>(expected_dimension) * expected_dimension * 4);

    // The middle row crosses the left and right edges of the die and nothing
    // else, so it must carry exactly two runs of outline.
    int lit = 0;
    const size_t mid_row
        = static_cast<size_t>(expected_dimension / 2) * expected_dimension * 4;
    for (unsigned x = 0; x < expected_dimension; ++x) {
      if (pixels[mid_row + x * 4 + 3] > 0) {
        ++lit;
      }
    }
    EXPECT_GE(lit, 2) << "at width " << width
                      << " the die outline lost an edge";
  }
}

TEST_F(SaveImageTest, NothingToFrameRaisesAnError)
{
  // Neither a die area nor a shape to fall back on.
  odb::dbChip::destroy(chip_);
  chip_ = odb::dbChip::create(getDb(), getDb()->getTech());
  block_ = odb::dbBlock::create(chip_, "bare");
  makeTileGen();

  EXPECT_ANY_THROW(
      tile_gen_->renderImagePng(odb::Rect(0, 0, 0, 0), 256, 0, {}));
}

TEST_F(SaveImageTest, InfiniteResolutionRaisesAnError)
{
  // save_image -resolution Inf: the scale underflows to zero.
  EXPECT_ANY_THROW(tile_gen_->renderImageBuffer(
      odb::Rect(0, 0, 0, 0), 0, std::numeric_limits<double>::infinity(), {}));
}

TEST_F(SaveImageTest, ThinRegionAtHighScaleIsClamped)
{
  // 1 DBU wide at the default 1024 px: the height alone would overflow an int.
  int w = 0;
  int h = 0;
  const std::vector<unsigned char> rgba = tile_gen_->renderImageBuffer(
      odb::Rect(0, 0, 1, 3000000), 0, 0, {}, {}, &w, &h);
  EXPECT_GE(w, 1);
  EXPECT_LE(h, 16384);
  EXPECT_EQ(rgba.size(), static_cast<std::size_t>(w) * h * 4);
}

// An area that misses the design draws nothing, as in the Qt viewer: the image
// keeps its size and holds only the background, on every side.
TEST_F(SaveImageTest, AreaBesideTheDesignIsBackground)
{
  // The die is 100000 square; each area is the same size, 300000 away, or
  // ends 1 DBU short of the tile grid.
  const odb::Rect grid = tile_gen_->getBounds();
  const std::vector<std::pair<std::string, odb::Rect>> areas = {
      {"just left",
       odb::Rect(grid.xMin() - 100001, 0, grid.xMin() - 1, 100000)},
      {"just below",
       odb::Rect(0, grid.yMin() - 100001, 100000, grid.yMin() - 1)},
      {"left", odb::Rect(-400000, 0, -300000, 100000)},
      {"right", odb::Rect(400000, 0, 500000, 100000)},
      {"below", odb::Rect(0, -400000, 100000, -300000)},
      {"above", odb::Rect(0, 400000, 100000, 500000)},
      {"lower left", odb::Rect(-400000, -400000, -300000, -300000)},
      {"upper right", odb::Rect(400000, 400000, 500000, 500000)},
      {"upper left", odb::Rect(-400000, 400000, -300000, 500000)},
      {"lower right", odb::Rect(400000, -400000, 500000, -300000)},
  };
  for (const auto& [side, area] : areas) {
    SCOPED_TRACE(side);
    expectOnlyBackground(area, 256, 256);
  }
}

// The tile grid is a square on the design's longer side; an area in the rest of
// that square misses the design all the same.
TEST_F(SaveImageTest, AreaOnTheTileGridBesideTheDesignIsBackground)
{
  const std::vector<std::pair<std::string, odb::Rect>> dies = {
      {"right of a tall die", odb::Rect(0, 0, 20000, 100000)},
      {"above a wide die", odb::Rect(0, 0, 100000, 20000)},
  };
  for (const auto& [side, die] : dies) {
    SCOPED_TRACE(side);
    block_->setDieArea(die);
    makeTileGen();
    const odb::Rect grid = tile_gen_->getBounds();
    const odb::Rect area
        = grid.dx() < grid.dy()
              ? odb::Rect(grid.xMax() + 1, 0, grid.xMax() + 50001, 50000)
              : odb::Rect(0, grid.yMax() + 1, 50000, grid.yMax() + 50001);
    ASSERT_LE(area.xMax(), grid.xMin() + grid.maxDXDY()) << "off the grid";
    ASSERT_LE(area.yMax(), grid.yMin() + grid.maxDXDY()) << "off the grid";
    expectOnlyBackground(area, 256, 256);
  }
}

TEST_F(SaveImageTest, AreaFarFromTheDesignIsBackground)
{
  // At the default 1024 px a 1 DBU area this far out lies ~10^10 tiles away.
  expectOnlyBackground(
      odb::Rect(2000000000, 2000000000, 2000000001, 2000000001), 0, 1024);
  expectOnlyBackground(
      odb::Rect(-2000000001, -2000000001, -2000000000, -2000000000), 0, 1024);
}

TEST_F(SaveImageTest, AreaWiderThanAnIntIsAnError)
{
  EXPECT_ANY_THROW(tile_gen_->renderImageBuffer(
      odb::Rect(-2000000000, 0, 2000000000, 1000), 0, 0, {}));
  EXPECT_ANY_THROW(tile_gen_->renderImageBuffer(
      odb::Rect(0, -2000000000, 1000, 2000000000), 0, 0, {}));
}

TEST_F(SaveImageTest, HugeAreaBesideATinyDieIsBackground)
{
  // Areas from near INT_MIN up to a 100 DBU die at the origin: their offsets
  // from the die and their widths in tile pixels pass an int.
  odb::dbChip::destroy(chip_);
  chip_ = odb::dbChip::create(getDb(), getDb()->getTech());
  block_ = odb::dbBlock::create(chip_, "tiny");
  block_->setDefUnits(lib_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 100, 100));
  makeTileGen();
  const odb::Rect grid = tile_gen_->getBounds();
  ASSERT_LT(grid.maxDXDY(), 256)
      << "a tile pixel no longer spans less than a DBU";
  ASSERT_LT(grid.xMin(), -1) << "the area beside the die misses the tile grid";
  ASSERT_LT(grid.yMin(), -1) << "the area beside the die misses the tile grid";

  constexpr int kMin = std::numeric_limits<int>::min();
  auto render = [&](const odb::Rect& area) {
    int w = 0;
    int h = 0;
    std::vector<unsigned char> rgba
        = tile_gen_->renderImageBuffer(area, 0, 0, {}, kBg, &w, &h);
    EXPECT_EQ(w, 1024);
    EXPECT_EQ(h, 1024);
    EXPECT_EQ(rgba.size(), static_cast<std::size_t>(w) * h * 4);
    return rgba;
  };
  EXPECT_TRUE(isOnlyBackground(render(odb::Rect(kMin, kMin, -1, -1))));
  // Half the die, as wide as an int allows.  The label has the overlays drawn
  // over the whole image.
  tile_gen_->addLabel(odb::Point(50, 50),
                      "L",
                      Color{.r = 255, .g = 255, .b = 255, .a = 255},
                      20,
                      "center",
                      "die");
  EXPECT_FALSE(
      isOnlyBackground(render(odb::Rect(kMin + 100, kMin + 100, 50, 50))))
      << "the die is missing";
}

TEST_F(SaveImageTest, DeepZoomStaysOnTheTileGrid)
{
  // 2 DBU around the corner of a die this large asks for zoom 31, a 2^31-tile
  // grid; the die outline still has to show.
  block_->setDieArea(odb::Rect(0, 0, 600000000, 600000000));
  makeTileGen();

  int w = 0;
  int h = 0;
  const std::vector<unsigned char> rgba = tile_gen_->renderImageBuffer(
      odb::Rect(-1, -1, 1, 1), 0, 0, {}, {}, &w, &h);
  EXPECT_EQ(w, 1024);
  EXPECT_EQ(h, 1024);
  EXPECT_TRUE(hasNonTransparentPixel(rgba)) << "the die outline is missing";
}

TEST_F(SaveImageTest, ExplicitAreaWithNothingToDrawIsBackground)
{
  // Neither a die area nor a shape, so the tile grid has no size.
  odb::dbChip::destroy(chip_);
  chip_ = odb::dbChip::create(getDb(), getDb()->getTech());
  block_ = odb::dbBlock::create(chip_, "bare");
  makeTileGen();

  expectOnlyBackground(odb::Rect(0, 0, 1000, 1000), 256, 256);
}

TEST_F(SaveImageTest, AreaAcrossTheDieEdgeKeepsItsContent)
{
  // The lower-left quarter is outside the die, the upper-right one holds buf1.
  int w = 0;
  int h = 0;
  getLogger()->redirectStringBegin();
  const std::vector<unsigned char> rgba
      = tile_gen_->renderImageBuffer(odb::Rect(-50000, -50000, 50000, 50000),
                                     256,
                                     0,
                                     noOverlaysVis(),
                                     kBg,
                                     &w,
                                     &h);
  EXPECT_EQ(getLogger()->redirectStringEnd().find("WEB-0144"),
            std::string::npos);
  ASSERT_EQ(w, 256);
  ASSERT_EQ(h, 256);
  ASSERT_EQ(rgba.size(), static_cast<std::size_t>(w) * h * 4);
  EXPECT_FALSE(isOnlyBackground(rgba)) << "buf1 and the die are missing";
  const std::size_t lower_left = 4UL * (h - 1) * w;
  EXPECT_EQ(rgba[lower_left], kBg.r);
  EXPECT_EQ(rgba[lower_left + 1], kBg.g);
  EXPECT_EQ(rgba[lower_left + 2], kBg.b);
}

TEST_F(SaveImageTest, UnwritablePathRaisesAnError)
{
  const std::string path = tempPng("no_dir") + "/out.png";
  EXPECT_ANY_THROW(
      tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 256, 0, {}));
  EXPECT_FALSE(std::filesystem::exists(path));
}

TEST_F(SaveImageTest, LargeWidthClamped)
{
  const std::string path = tempPng("clamped");
  // Request a very large image; should be clamped to max dimension.
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 100000, 0, {});

  unsigned w = 0, h = 0;
  decodePngFile(path, w, h);
  EXPECT_LE(w, 16384u);
  EXPECT_LE(h, 16384u);
}

TEST_F(SaveImageTest, PinMarkersRendered)
{
  makeBTermAtEdge("in_pin", "metal1", 0, 40000, 200, 200, odb::dbIoType::INPUT);
  makeBTermAtEdge(
      "out_pin", "metal1", 99800, 60000, 200, 200, odb::dbIoType::OUTPUT);
  makeTileGen();

  const std::string path = tempPng("pin_markers");
  TileVisibility vis;
  vis.stdcells = false;
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 512, 0, vis);

  unsigned w = 0, h = 0;
  auto pixels = decodePngFile(path, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels));
}

// The marker's size follows the region being drawn, as Qt's does
// (RenderThread::setupIOPins takes min(die, bounds)).  A tile's own span is
// that region only for a client showing a handful of tiles; saveImage
// composites every tile of the level, so sizing off one tile shrank the
// markers by 2^z -- a 2 px nub where Qt draws a 20 px arrow.
//
// Measured against the SAME image with the markers off, so only the arrows are
// in the difference: the BTerm shapes and the die outline cancel out.
TEST_F(SaveImageTest, PinMarkersSizedForTheImageNotTheTile)
{
  makeBTermAtEdge("in_pin", "metal1", 0, 40000, 200, 200, odb::dbIoType::INPUT);
  makeBTermAtEdge(
      "out_pin", "metal1", 99800, 60000, 200, 200, odb::dbIoType::OUTPUT);
  makeTileGen();

  TileVisibility vis;
  vis.stdcells = false;
  const std::string with_markers = tempPng("markers_on");
  tile_gen_->saveImage(with_markers, odb::Rect(0, 0, 0, 0), 512, 0, vis);

  vis.pin_markers = false;
  const std::string without_markers = tempPng("markers_off");
  tile_gen_->saveImage(without_markers, odb::Rect(0, 0, 0, 0), 512, 0, vis);

  unsigned on_w = 0, on_h = 0, off_w = 0, off_h = 0;
  const auto on = decodePngFile(with_markers, on_w, on_h);
  const auto off = decodePngFile(without_markers, off_w, off_h);
  ASSERT_EQ(on_w, off_w);
  ASSERT_EQ(on_h, off_h);

  const size_t marker_px
      = countNonTransparentPixels(on) - countNonTransparentPixels(off);

  // Two markers, each an arrow of pin_max_size = 0.02 * 100000 DBU rendered at
  // 512px / (die + 5%), i.e. ~9 px long and half that across: ~20 px of
  // triangle apiece.  Sized off a tile instead it is ~6 px apiece, so the
  // threshold below separates the two cases with room for rasterization.
  EXPECT_GT(marker_px, 25u)
      << "IO pin markers are too small for the image they are drawn in";
}

TEST_F(SaveImageTest, PinMarkersCanBeHidden)
{
  makeBTermAtEdge("in_pin", "metal1", 0, 40000, 200, 200, odb::dbIoType::INPUT);
  makeTileGen();

  TileVisibility vis;
  vis.stdcells = false;
  const std::string shown = tempPng("markers_shown");
  tile_gen_->saveImage(shown, odb::Rect(0, 0, 0, 0), 512, 0, vis);

  // pin_markers gates the direction arrow alone -- the BTerm's own shape stays,
  // because that is what vis.pins covers.
  vis.pin_markers = false;
  const std::string hidden = tempPng("markers_hidden");
  tile_gen_->saveImage(hidden, odb::Rect(0, 0, 0, 0), 512, 0, vis);

  unsigned w1 = 0, h1 = 0, w2 = 0, h2 = 0;
  const auto shown_px = decodePngFile(shown, w1, h1);
  const auto hidden_px = decodePngFile(hidden, w2, h2);
  EXPECT_LT(countNonTransparentPixels(hidden_px),
            countNonTransparentPixels(shown_px))
      << "pin_markers=false should remove the direction arrows";
  EXPECT_TRUE(hasNonTransparentPixel(hidden_px))
      << "the BTerm shape and die outline should survive";
}

TEST_F(SaveImageTest, MultipleLayersComposited)
{
  // Place instances to generate content on multiple layers.
  placeInst("BUF_X16", "buf2", 50000, 50000);
  makeTileGen();

  const std::string path = tempPng("multi_layer");
  tile_gen_->saveImage(path, odb::Rect(0, 0, 0, 0), 512, 0, {});

  unsigned w = 0, h = 0;
  auto pixels = decodePngFile(path, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels));
}

// ─── Composition order ───────────────────────────────────────────────────────

// One die's rows, as paintOrderLayers() hands them to saveImageLayerOrder().
std::vector<PaintLayer> rowsOf(const std::vector<std::string>& names,
                               const std::string& chiplet = "top")
{
  std::vector<PaintLayer> rows;
  for (const std::string& name : names) {
    rows.push_back({.layer = name, .chiplet = chiplet});
  }
  return rows;
}

std::vector<std::string> namesOf(const std::vector<PaintLayer>& order)
{
  std::vector<std::string> names;
  for (const PaintLayer& entry : order) {
    names.push_back(entry.layer);
  }
  return names;
}

// saveImage must composite in the same z order Leaflet stacks the layers in on
// screen (display-controls.js addPseudoLayer), otherwise the saved PNG is not
// the view the user was looking at.  Before the fix every pseudo layer was
// appended after the tech layers, which put the manufacturing grid over the
// routing and the pin markers over the tech layers (PR #10806 review).
//
// Asserted on the layer list rather than on pixels: every layer here is
// semi-transparent, so a dot drawn over the routing still blends with it and no
// pixel test can tell the two orders apart reliably.
TEST_F(SaveImageTest, LayerCompositionOrderMatchesClientZIndex)
{
  const std::vector<PaintLayer> tech_layers = rowsOf({"metal1", "metal2"});
  TileVisibility vis;
  vis.pins = true;
  vis.mfg_grid = true;
  vis.access_points = true;
  vis.regions = true;
  vis.gcell_grid = true;
  vis.rudy = true;
  vis.routing_congestion = true;

  // zIndex on screen: _instances 0, _pins 1, _mfg_grid 2, tech layers 3.., then
  // _inst_labels 999, _access_points 1000, _regions 1001, _gcell_grid 1002,
  // _rudy 1003, _routing_congestion 1004.
  const std::vector<std::string> expected = {"_instances",
                                             "_pins",
                                             "_mfg_grid",
                                             "metal1",
                                             "metal2",
                                             "_inst_labels",
                                             "_access_points",
                                             "_regions",
                                             "_gcell_grid",
                                             "_rudy",
                                             "_routing_congestion"};
  EXPECT_EQ(namesOf(TileGenerator::saveImageLayerOrder(vis, tech_layers)),
            expected);
}

// _inst_labels is composited, above the tech layers, whenever either kind of
// label is on; pin names only count while the pins are shown.
TEST_F(SaveImageTest, InstLabelsLayerFollowsNamesAndPinNames)
{
  const std::vector<PaintLayer> tech_layers = rowsOf({"metal1"});
  const auto has_labels
      = [&](const bool names, const bool pins, const bool pin_names) {
          TileVisibility vis;
          vis.inst_names = names;
          vis.inst_pins = pins;
          vis.inst_pin_names = pin_names;
          const auto order
              = namesOf(TileGenerator::saveImageLayerOrder(vis, tech_layers));
          const auto it = std::ranges::find(order, "_inst_labels");
          if (it == order.end()) {
            return false;
          }
          EXPECT_GT(it - std::ranges::find(order, "metal1"), 0)
              << "labels must go over the tech layers";
          return true;
        };

  EXPECT_TRUE(has_labels(true, false, false));
  EXPECT_TRUE(has_labels(false, true, true));
  EXPECT_FALSE(has_labels(false, false, true));
  EXPECT_FALSE(has_labels(false, true, false));
}

TEST_F(SaveImageTest, LayerCompositionOrderHonorsVisibility)
{
  const std::vector<PaintLayer> tech_layers = rowsOf({"metal1"});
  const TileVisibility vis = noOverlaysVis();

  EXPECT_EQ(namesOf(TileGenerator::saveImageLayerOrder(vis, tech_layers)),
            (std::vector<std::string>{"_instances", "metal1"}))
      << "hidden overlays must not be composited at all";
}

TEST_F(SaveImageTest, ParseFromJsonRudyOption)
{
  TileVisibility vis;
  EXPECT_FALSE(vis.rudy);
  auto json_obj = boost::json::parse("{\"rudy\":true}").as_object();
  vis.parseFromJson(json_obj);
  EXPECT_TRUE(vis.rudy);
}

class TestRUDYHeatMap : public web::HeatMapDataSource
{
 public:
  explicit TestRUDYHeatMap(utl::Logger* logger)
      : web::HeatMapDataSource(logger,
                               "Estimated Congestion (RUDY)",
                               "RUDY",
                               "RUDY")
  {
  }

  odb::Rect getBounds() const override
  {
    return getBlock() ? getBlock()->getDieArea()
                      : odb::Rect(0, 0, 100000, 100000);
  }

 protected:
  bool populateMap() override
  {
    addToMap(odb::Rect(20000, 20000, 80000, 80000), 10.0);
    return true;
  }

  void combineMapData(bool /*base_has_value*/,
                      double& base,
                      double new_data,
                      double /*data_area*/,
                      double /*intersection_area*/,
                      double /*rect_area*/) override
  {
    base = new_data;
  }
};

TEST_F(SaveImageTest, RudyHeatmapRendersInSavedImage)
{
  auto logger = getLogger();
  web::registerHeatMapSource(
      "Estimated Congestion (RUDY)", "RUDY", "RUDY", [logger]() {
        return std::make_shared<TestRUDYHeatMap>(logger);
      });

  const std::string path_no_rudy = tempPng("no_rudy");
  TileVisibility vis_off;
  vis_off.rudy = false;
  tile_gen_->saveImage(path_no_rudy, odb::Rect(0, 0, 0, 0), 512, 0, vis_off);

  const std::string path_rudy = tempPng("with_rudy");
  TileVisibility vis_on;
  vis_on.rudy = true;
  tile_gen_->saveImage(path_rudy, odb::Rect(0, 0, 0, 0), 512, 0, vis_on);

  ASSERT_TRUE(std::filesystem::exists(path_no_rudy));
  ASSERT_TRUE(std::filesystem::exists(path_rudy));

  unsigned w1 = 0, h1 = 0;
  auto pixels_no_rudy = decodePngFile(path_no_rudy, w1, h1);
  unsigned w2 = 0, h2 = 0;
  auto pixels_rudy = decodePngFile(path_rudy, w2, h2);

  EXPECT_EQ(w1, 512u);
  EXPECT_EQ(w2, 512u);
  EXPECT_GT(countNonTransparentPixels(pixels_rudy),
            countNonTransparentPixels(pixels_no_rudy))
      << "Enabling rudy heatmap should render additional heatmap pixels";
}

class TestRoutingCongestionHeatMap : public web::HeatMapDataSource
{
 public:
  explicit TestRoutingCongestionHeatMap(utl::Logger* logger)
      : web::HeatMapDataSource(logger,
                               "Routing Congestion",
                               "Routing",
                               "RoutingCongestion")
  {
  }

  odb::Rect getBounds() const override
  {
    return getBlock() ? getBlock()->getDieArea()
                      : odb::Rect(0, 0, 100000, 100000);
  }

 protected:
  bool populateMap() override
  {
    addToMap(odb::Rect(20000, 20000, 80000, 80000), 10.0);
    return true;
  }

  void combineMapData(bool /*base_has_value*/,
                      double& base,
                      double new_data,
                      double /*data_area*/,
                      double /*intersection_area*/,
                      double /*rect_area*/) override
  {
    base = new_data;
  }
};

TEST_F(SaveImageTest, RoutingCongestionHeatmapRendersInSavedImage)
{
  auto logger = getLogger();
  web::registerHeatMapSource(
      "Routing Congestion", "Routing", "RoutingCongestion", [logger]() {
        return std::make_shared<TestRoutingCongestionHeatMap>(logger);
      });

  const std::string path_no_congestion = tempPng("no_routing_congestion");
  TileVisibility vis_off;
  EXPECT_FALSE(vis_off.routing_congestion);
  tile_gen_->saveImage(
      path_no_congestion, odb::Rect(0, 0, 0, 0), 512, 0, vis_off);

  const std::string path_congestion = tempPng("with_routing_congestion");
  TileVisibility vis_on;
  vis_on.parseFromJson(
      boost::json::parse("{\"routing_congestion\":true}").as_object());
  EXPECT_TRUE(vis_on.routing_congestion);
  tile_gen_->saveImage(path_congestion, odb::Rect(0, 0, 0, 0), 512, 0, vis_on);

  ASSERT_TRUE(std::filesystem::exists(path_no_congestion));
  ASSERT_TRUE(std::filesystem::exists(path_congestion));

  unsigned w1 = 0, h1 = 0;
  auto pixels_no_congestion = decodePngFile(path_no_congestion, w1, h1);
  unsigned w2 = 0, h2 = 0;
  auto pixels_congestion = decodePngFile(path_congestion, w2, h2);

  EXPECT_EQ(w1, 512u);
  EXPECT_EQ(w2, 512u);
  EXPECT_GT(countNonTransparentPixels(pixels_congestion),
            countNonTransparentPixels(pixels_no_congestion))
      << "Enabling routing_congestion heatmap should render additional "
         "heatmap pixels";
}

TEST_F(SaveImageTest, LayerCompositionOrderHonorsTechLayerVisibility)
{
  const std::vector<PaintLayer> tech_layers
      = rowsOf({"metal1", "metal2", "metal3"});
  TileVisibility vis = noOverlaysVis();
  vis.has_visible_layers = true;
  vis.visible_layers = {"metal2"};

  EXPECT_EQ(namesOf(TileGenerator::saveImageLayerOrder(vis, tech_layers)),
            (std::vector<std::string>{"_instances", "metal2"}))
      << "tech layers hidden via visible_layers must not be composited";
}

// Two dies sharing a name: hiding it on one keeps the other's row, because
// visible_layers is the union and the per-die exception names the die.
TEST_F(SaveImageTest, LayerCompositionOrderHonorsPerDieHiddenLayers)
{
  std::vector<PaintLayer> tech_layers = rowsOf({"metal1"}, "top/die0");
  tech_layers.push_back({.layer = "metal1", .chiplet = "top/die1"});
  TileVisibility vis = noOverlaysVis();
  vis.has_visible_layers = true;
  vis.visible_layers = {"metal1"};
  ASSERT_EQ(namesOf(TileGenerator::saveImageLayerOrder(vis, tech_layers)),
            (std::vector<std::string>{"_instances", "metal1", "metal1"}))
      << "with nothing hidden both dies' rows composite";

  vis.chiplet_hidden_layers = {{"top/die0", {"metal1"}}};
  const std::vector<PaintLayer> order
      = TileGenerator::saveImageLayerOrder(vis, tech_layers);
  ASSERT_EQ(namesOf(order), (std::vector<std::string>{"_instances", "metal1"}))
      << "a layer hidden on one die must still composite on the other";
  EXPECT_EQ(order[1].chiplet, "top/die1");
}

// However many rows the dies bring, they all stay under the overlays, as the
// merged panes keep them on screen.
TEST_F(SaveImageTest, LayerCompositionOrderKeepsOverlaysAboveManyRows)
{
  std::vector<std::string> names;
  for (int i = 0; i < 1200; ++i) {
    names.push_back("m" + std::to_string(i));
  }
  const TileVisibility vis;  // instance names on, so _inst_labels composites
  const std::vector<std::string> order
      = namesOf(TileGenerator::saveImageLayerOrder(vis, rowsOf(names)));
  const auto labels = std::ranges::find(order, "_inst_labels");
  const auto last_row = std::ranges::find(order, "m1199");
  ASSERT_NE(labels, order.end());
  ASSERT_NE(last_row, order.end());
  EXPECT_LT(last_row - order.begin(), labels - order.begin())
      << "the last rows were composited over the instance names";
}

TEST_F(SaveImageTest, HiddenTechLayerIsNotDrawn)
{
  placeInst("BUF_X16", "buf2", 50000, 50000);
  makeTileGen();
  const odb::Rect region = tile_gen_->getBounds();

  TileVisibility all;
  const auto with_all = tile_gen_->renderImageBuffer(region, 512, 0, all);
  TileVisibility none;
  none.has_visible_layers = true;  // visible_layers empty: hide every one
  const auto with_none = tile_gen_->renderImageBuffer(region, 512, 0, none);

  ASSERT_FALSE(with_all.empty());
  ASSERT_EQ(with_all.size(), with_none.size());
  EXPECT_LT(countNonTransparentPixels(with_none),
            countNonTransparentPixels(with_all))
      << "hiding all tech layers must remove their pixels";
}

// Tiles are rendered concurrently into disjoint output rectangles, so the
// result must not depend on the thread count.  This is the test that catches
// a shared-state race in the render path.
TEST_F(SaveImageTest, ThreadCountDoesNotChangeOutput)
{
  for (int i = 0; i < 40; ++i) {
    placeInst("BUF_X16", ("b" + std::to_string(i)).c_str(), 2000 * i, 3000 * i);
  }
  makeTileGen();
  const odb::Rect region = tile_gen_->getBounds();
  TileVisibility vis;

  tile_gen_->setThreadCount(1);
  const auto one = tile_gen_->renderImageBuffer(region, 1024, 0, vis);
  tile_gen_->setThreadCount(8);
  const auto eight = tile_gen_->renderImageBuffer(region, 1024, 0, vis);

  ASSERT_FALSE(one.empty());
  EXPECT_EQ(one, eight);
}

// Qt gates drawLabels on the Misc/"Labels" control, and its save_image goes
// through the same painter, so a saved image reproduces a view with labels
// hidden.  save_image -display_option {labels false} has to do the same here.
TEST_F(SaveImageTest, LabelsFollowTheVisibilityFlag)
{
  // Render the generator's own bounds: labels outside them fall off every
  // tile and would make this pass for the wrong reason.
  const odb::Rect region = tile_gen_->getBounds();
  ASSERT_GT(region.maxDXDY(), 0);
  const Color white{.r = 255, .g = 255, .b = 255, .a = 255};

  TileVisibility vis;
  const std::vector<unsigned char> before
      = tile_gen_->renderImagePng(region, 512, 0, vis);
  ASSERT_FALSE(before.empty());

  const odb::Point centre((region.xMin() + region.xMax()) / 2,
                          (region.yMin() + region.yMax()) / 2);
  ASSERT_FALSE(
      tile_gen_->addLabel(centre, "PROBE", white, 24, "center", "L").empty());

  const std::vector<unsigned char> shown
      = tile_gen_->renderImagePng(region, 512, 0, vis);
  vis.labels = false;
  const std::vector<unsigned char> hidden
      = tile_gen_->renderImagePng(region, 512, 0, vis);

  // Drawn when on...
  EXPECT_NE(shown, before) << "label did not change the image";
  // ...and with it off the image is the one from before the label existed.
  EXPECT_EQ(hidden, before) << "label still drawn with labels off";
}

//------------------------------------------------------------------------------
// Debug graphics in save_image.  The layer loop carries only the per-layer
// Renderer::drawLayer half, so the layer-independent drawObjects pass needs a
// composite step of its own -- once per tile, where it used to be stamped once
// per visible layer.
//------------------------------------------------------------------------------

TEST_F(SaveImageTest, DebugRendererObjectsPassCompositedOncePerTile)
{
  int object_calls = 0;
  std::vector<std::string> layer_calls;
  TileGenerator::setRendererHooks({.draw = [&](std::vector<unsigned char>&,
                                               const TileFrame&,
                                               bool,
                                               odb::dbTechLayer* layer) {
    if (layer != nullptr) {
      layer_calls.emplace_back(layer->getName());
    } else {
      ++object_calls;
    }
  }});

  TileVisibility vis;
  vis.debug_renderers = true;
  vis.debug_live = true;
  // 256 px wide => a single tile, so the count is exactly the per-tile count.
  tile_gen_->renderImagePng(odb::Rect(0, 0, 0, 0), 256, 0, vis);
  TileGenerator::setRendererHooks({});

  EXPECT_EQ(object_calls, 1)
      << "drawObjects must be composited once, not once per rendered layer";
  EXPECT_GT(layer_calls.size(), 1u)
      << "the per-layer drawLayer pass still runs for every layer";
}

TEST_F(SaveImageTest, DebugRendererPassIsSkippedWhenToggledOff)
{
  int calls = 0;
  TileGenerator::setRendererHooks(
      {.draw = [&calls](std::vector<unsigned char>&,
                        const TileFrame&,
                        bool,
                        odb::dbTechLayer*) { ++calls; }});

  TileVisibility vis;  // debug_renderers defaults off
  tile_gen_->renderImagePng(odb::Rect(0, 0, 0, 0), 256, 0, vis);
  TileGenerator::setRendererHooks({});

  EXPECT_EQ(calls, 0);
}

// A size from -resolution is truncated, as Qt's QRegion of the screen rect is,
// so the two renderers give the same dimensions; an exact -width is kept.
TEST_F(SaveImageTest, SizeIsTruncatedLikeQt)
{
  // The default frame is the 100000 dbu die plus 5% each side: 110000 dbu,
  // which at this resolution is 1099.98 pixels.
  int w = 0;
  int h = 0;
  tile_gen_->renderImagePng(odb::Rect(0, 0, 0, 0),
                            0,
                            110000 / 1099.98,
                            TileVisibility(),
                            Color(),
                            &w,
                            &h);
  EXPECT_EQ(w, 1099);
  EXPECT_EQ(h, 1099);

  tile_gen_->renderImagePng(
      odb::Rect(0, 0, 0, 0), 1000, 0, TileVisibility(), Color(), &w, &h);
  EXPECT_EQ(w, 1000);
}

// Qt draws the IO pin names only when the longest fits in the margin around
// the die.  The default 5% margin is too narrow for them here; a region with
// room around the die has space for them.
TEST_F(SaveImageTest, PinNamesOnlyWhereTheyFit)
{
  makeBTermAtEdge(
      "a_long_pin_name", "metal1", 0, 40000, 200, 200, odb::dbIoType::INPUT);
  makeTileGen();

  TileVisibility with_names;
  with_names.stdcells = false;
  TileVisibility without_names = with_names;
  without_names.pin_names = false;

  const odb::Rect fit(0, 0, 0, 0);
  EXPECT_EQ(tile_gen_->renderImagePng(fit, 512, 0, with_names),
            tile_gen_->renderImagePng(fit, 512, 0, without_names));

  // Wide enough that the markers reach the size names need, too.
  const odb::Rect roomy(-50000, -50000, 150000, 150000);
  EXPECT_NE(tile_gen_->renderImagePng(roomy, 2048, 0, with_names),
            tile_gen_->renderImagePng(roomy, 2048, 0, without_names));
}

// ─── save_image -web through the server, from the script view ──────────────

class SaveImageViewTest : public SaveImageTest
{
 protected:
  std::string save(const std::string& label,
                   const std::map<std::string, bool>& options = {})
  {
    const std::string path = tempPng(label);
    server_.saveImage(path, 0, 0, 0, 0, 256, 0, options);
    return path;
  }

  static std::string readBytes(const std::string& path)
  {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f),
            std::istreambuf_iterator<char>()};
  }

  WebServer server_{getDb(), /*sta=*/nullptr, getLogger(), /*interp=*/nullptr};
};

TEST_F(SaveImageViewTest, DrawsByTheDisplayControls)
{
  const std::string shown = save("controls_shown");
  Gui::get()->setDisplayControlsVisible("Instances/*", false);
  const std::string hidden = save("controls_hidden");
  EXPECT_NE(readBytes(shown), readBytes(hidden));
}

// A -display_option pattern applies to its image only, and gives the image the
// same control would.
TEST_F(SaveImageViewTest, DisplayOptionsTakeControlPaths)
{
  const std::string option = save("option", {{"Instances/*", false}});
  EXPECT_TRUE(Gui::get()->checkDisplayControlsVisible("Instances/Macro"))
      << "the option must not stick";

  Gui::get()->setDisplayControlsVisible("Instances/*", false);
  const std::string control = save("control");
  EXPECT_EQ(readBytes(option), readBytes(control));
}

TEST_F(SaveImageViewTest, DisplayOptionsStillTakeTheirOwnKeys)
{
  EXPECT_EQ(readBytes(save("key", {{"stdcells", false}})),
            readBytes(save("path", {{"Instances/StdCells/*", false}})));
  EXPECT_THROW(save("bogus", {{"Bogus", true}}), std::runtime_error);
}

// Only PNG is written, so another extension gets ".png" added, as Qt does when
// it has no writer for the one asked for.
TEST_F(SaveImageViewTest, OtherExtensionsGetPngAdded)
{
  const std::string webp = tempPng("ext") + ".webp";
  output_files_.push_back(webp + ".png");
  server_.saveImage(webp, 0, 0, 0, 0, 64, 0, {});
  EXPECT_FALSE(std::filesystem::exists(webp));
  unsigned w = 0, h = 0;
  decodePngFile(webp + ".png", w, h);
  EXPECT_EQ(w, 64u);

  const std::string upper = tempPng("upper") + ".PNG";
  output_files_.push_back(upper);
  server_.saveImage(upper, 0, 0, 0, 0, 64, 0, {});
  EXPECT_TRUE(std::filesystem::exists(upper));
}

TEST_F(SaveImageViewTest, ScriptBackgroundIsUsed)
{
  Gui::get()->setDisplayControlsColor("Misc/Background",
                                      Painter::Color(255, 0, 255));
  unsigned w = 0, h = 0;
  const auto pixels = decodePngFile(save("background"), w, h);
  ASSERT_GE(pixels.size(), 4u);
  EXPECT_EQ(pixels[0], 255);
  EXPECT_EQ(pixels[1], 0);
  EXPECT_EQ(pixels[2], 255);
}

// ─── Overlays drawn once over the image ─────────────────────────────────────

namespace {

// The pixels of an RGBA buffer that are (close to) `c`.
std::vector<std::pair<int, int>> pixelsOf(
    const std::vector<unsigned char>& rgba,
    const int width,
    const Painter::Color& c)
{
  std::vector<std::pair<int, int>> found;
  for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
    if (std::abs(rgba[i] - c.r) < 8 && std::abs(rgba[i + 1] - c.g) < 8
        && std::abs(rgba[i + 2] - c.b) < 8 && rgba[i + 3] > 0) {
      const int p = static_cast<int>(i / 4);
      found.emplace_back(p % width, p / width);
    }
  }
  return found;
}

}  // namespace

// The pass is drawn at the image's own scale from the same crop as the layout,
// so a rect lands on the pixels its DBU map to, at any width.
TEST_F(SaveImageTest, OverlaysLineUpWithTheImage)
{
  const Painter::Color kMarker(255, 0, 255);
  const odb::Rect box(20000, 30000, 60000, 70000);
  ImageOverlays overlays;
  overlays.passes.emplace_back([&box, &kMarker](Painter& painter) {
    painter.setPen(kMarker, true, 1);
    painter.setBrush(Painter::kTransparent);
    painter.drawRect(box);
  });
  // The default frame: the die plus 5% of it on each side.
  const odb::Rect area(-5000, -5000, 105000, 105000);
  for (const int width : {300, 511, 1024, 1500}) {
    int w = 0;
    int h = 0;
    const auto rgba = tile_gen_->renderImageBuffer(odb::Rect(0, 0, 0, 0),
                                                   width,
                                                   0,
                                                   TileVisibility(),
                                                   Color(),
                                                   &w,
                                                   &h,
                                                   &overlays);
    const auto marker = pixelsOf(rgba, w, kMarker);
    ASSERT_FALSE(marker.empty()) << width;
    int min_x = w;
    int min_y = h;
    for (const auto& [x, y] : marker) {
      min_x = std::min(min_x, x);
      min_y = std::min(min_y, y);
    }
    const double scale = static_cast<double>(w) / area.dx();
    EXPECT_NEAR(min_x, (box.xMin() - area.xMin()) * scale, 1.0) << width;
    EXPECT_NEAR(min_y, (area.yMax() - box.yMax()) * scale, 1.0) << width;
  }
}

// Labels are drawn at the image's scale, so they are the size asked for
// whatever the width of the image.
TEST_F(SaveImageTest, LabelsKeepTheirSizeAtAnyWidth)
{
  constexpr Color kWhite{.r = 255, .g = 255, .b = 255, .a = 255};
  tile_gen_->addLabel(
      odb::Point(50000, 50000), "LABEL", kWhite, 20, "center", "size");
  TileVisibility vis = noOverlaysVis();
  vis.stdcells = false;
  auto label_height = [&](const int width) {
    int w = 0;
    int h = 0;
    const auto rgba = tile_gen_->renderImageBuffer(
        odb::Rect(0, 0, 0, 0), width, 0, vis, Color(), &w, &h);
    int top = h;
    int bottom = -1;
    for (const auto& [x, y] :
         pixelsOf(rgba, w, Painter::Color(255, 255, 255))) {
      if (std::abs(x - w / 2) < w / 4) {
        top = std::min(top, y);
        bottom = std::max(bottom, y);
      }
    }
    return bottom - top;
  };
  const int small = label_height(512);
  EXPECT_GT(small, 5);
  EXPECT_NEAR(label_height(2048), small, 1);
}

// A label in an area off the design is drawn over its background.
TEST_F(SaveImageTest, LabelsBesideTheDesignAreDrawn)
{
  constexpr Color kWhite{.r = 255, .g = 255, .b = 255, .a = 255};
  tile_gen_->addLabel(
      odb::Point(450000, 50000), "LABEL", kWhite, 20, "center", "beside");
  int w = 0;
  int h = 0;
  getLogger()->redirectStringBegin();
  const auto rgba = tile_gen_->renderImageBuffer(
      odb::Rect(400000, 0, 500000, 100000), 256, 0, {}, kBg, &w, &h);
  EXPECT_NE(getLogger()->redirectStringEnd().find("WEB-0144"),
            std::string::npos);
  EXPECT_FALSE(pixelsOf(rgba, w, Painter::Color(255, 255, 255)).empty())
      << "the label is missing";
}

TEST_F(SaveImageTest, OverlaysDoNotDependOnTheThreadCount)
{
  for (int i = 0; i < 20; ++i) {
    placeInst("BUF_X16", ("b" + std::to_string(i)).c_str(), 4000 * i, 4000 * i);
  }
  makeTileGen();
  ImageOverlays overlays;
  overlays.passes.emplace_back([](Painter& painter) {
    painter.setPen(Painter::kYellow, true, 1);
    painter.setBrush(Painter::Color(Painter::kRed, 100));
    for (int i = 0; i < 20; ++i) {
      painter.drawRect(
          odb::Rect(4000 * i, 4000 * i, 4000 * i + 3000, 4000 * i + 3000));
    }
  });
  tile_gen_->setThreadCount(1);
  const auto one = tile_gen_->renderImageBuffer(odb::Rect(0, 0, 0, 0),
                                                1024,
                                                0,
                                                TileVisibility(),
                                                Color(),
                                                nullptr,
                                                nullptr,
                                                &overlays);
  tile_gen_->setThreadCount(8);
  const auto eight = tile_gen_->renderImageBuffer(odb::Rect(0, 0, 0, 0),
                                                  1024,
                                                  0,
                                                  TileVisibility(),
                                                  Color(),
                                                  nullptr,
                                                  nullptr,
                                                  &overlays);
  ASSERT_FALSE(one.empty());
  EXPECT_EQ(one, eight);
}

// select draws as Qt's drawSelected and drawHighlighted do: the selection in
// a yellow outline unless Misc/Highlight selected is off, and each highlight
// group filled in its color.
TEST_F(SaveImageViewTest, SelectionAndHighlightGroupsAreDrawn)
{
  placeInst("BUF_X16", "buf2", 60000, 60000);
  DescriptorRegistry::instance()->initDescriptors(getDb(), getSta());
  Gui* gui = Gui::get();
  const std::string plain = save("plain");

  // A highlight is drawn over the selection, so the outline is checked on an
  // instance that is only selected.
  EXPECT_EQ(gui->select("Inst", "buf2", "", std::any(), true, -1), 1);
  EXPECT_EQ(gui->select("Inst", "buf1", "", std::any(), true, 4), 1);
  unsigned w = 0, h = 0;
  const auto plain_pixels = decodePngFile(plain, w, h);
  // Pixels the red group's fill made redder than in the plain image.
  auto reddened = [&plain_pixels](const std::vector<unsigned char>& rgba) {
    int count = 0;
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
      if (rgba[i] > plain_pixels[i] + 30
          && rgba[i + 1] <= plain_pixels[i + 1] + 8) {
        ++count;
      }
    }
    return count;
  };
  auto pixels = decodePngFile(save("highlighted"), w, h);
  EXPECT_FALSE(pixelsOf(pixels, w, Painter::kHighlight).empty());
  EXPECT_GT(reddened(pixels), 0);

  gui->setDisplayControlsVisible("Misc/Highlight selected", false);
  pixels = decodePngFile(save("unselected"), w, h);
  EXPECT_TRUE(pixelsOf(pixels, w, Painter::kHighlight).empty());
  EXPECT_GT(reddened(pixels), 0);

  gui->setDisplayControlsVisible("Misc/Highlight selected", true);
  gui->clearHighlights(-1);
  gui->clearSelections();
  EXPECT_EQ(readBytes(save("cleared")), readBytes(plain));
}

// The DRC viewer's markers, as DRCRenderer draws them: a white outline and a
// cross hatch, and an X for a marker too small to see.
TEST_F(SaveImageViewTest, DrcMarkersAreDrawn)
{
  DescriptorRegistry::instance()->initDescriptors(getDb(), getSta());
  const std::string plain = save("no_markers");

  odb::dbMarkerCategory* drc = odb::dbMarkerCategory::create(block_, "DRC");
  odb::dbMarkerCategory* shorts = odb::dbMarkerCategory::create(drc, "Short");
  odb::dbMarker::create(shorts)->addShape(
      odb::Rect(30000, 30000, 70000, 70000));
  odb::dbMarker::create(shorts)->addShape(
      odb::Rect(85000, 85000, 85100, 85100));
  Gui::get()->selectMarkers(shorts);

  unsigned w = 0, h = 0;
  const auto before = decodePngFile(plain, w, h);
  const auto pixels = decodePngFile(save("markers"), w, h);
  // Inside the large marker, away from its outline: hatched, not filled.
  int hatched = 0;
  int untouched = 0;
  const double scale = static_cast<double>(w) / 110000;
  for (int y = static_cast<int>((105000 - 65000) * scale);
       y < static_cast<int>((105000 - 35000) * scale);
       ++y) {
    for (int x = static_cast<int>((35000 + 5000) * scale);
         x < static_cast<int>((65000 + 5000) * scale);
         ++x) {
      const size_t i = (static_cast<size_t>(y) * w + x) * 4;
      if (pixels[i] > before[i] + 20) {
        ++hatched;
      } else if (pixels[i] == before[i]) {
        ++untouched;
      }
    }
  }
  EXPECT_GT(hatched, 0);
  EXPECT_GT(untouched, hatched) << "a hatch leaves most pixels alone";
  // The small marker's X, around its center.
  int near_x = 0;
  for (const auto& [x, y] : pixelsOf(pixels, w, Painter::kWhite)) {
    if (std::abs(x - (85050 + 5000) * scale) < 12
        && std::abs(y - (105000 - 85050) * scale) < 12) {
      ++near_x;
    }
  }
  EXPECT_GT(near_x, 0);

  Gui::get()->selectMarkers(nullptr);
  EXPECT_EQ(readBytes(save("markers_cleared")), readBytes(plain));
}

namespace {

// Every bin the same value, so the map covers the whole design.
class UniformHeatMap : public HeatMapDataSource
{
 public:
  explicit UniformHeatMap(utl::Logger* logger,
                          const std::string& name = "Uniform")
      : HeatMapDataSource(logger, name, name)
  {
  }

 protected:
  bool populateMap() override
  {
    addToMap(getBounds(), 1.0);
    return true;
  }

  void combineMapData(bool /* base_has_value */,
                      double& base,
                      double new_data,
                      double /* data_area */,
                      double /* intersection_area */,
                      double /* rect_area */) override
  {
    base = new_data;
  }
};

// No bins at all, so it draws nothing; its name sorts before "Uniform".
class BlankHeatMap : public UniformHeatMap
{
 public:
  explicit BlankHeatMap(utl::Logger* logger) : UniformHeatMap(logger, "Blank")
  {
  }

 protected:
  bool populateMap() override { return true; }
};

}  // namespace

// The heat map whose control is on is drawn as HeatMapRenderer draws it, and
// its legend once, in the image's top right corner.
TEST_F(SaveImageViewTest, HeatMapAndLegendAreDrawn)
{
  UniformHeatMap heat_map(getLogger());
  heat_map.setChip(chip_);
  Gui* gui = Gui::get();
  gui->registerHeatMap(&heat_map);

  const std::string plain = save("no_heat_map");
  gui->setDisplayControlsVisible("Heat Maps/Uniform", true);
  const std::string shown = save("heat_map");
  EXPECT_NE(readBytes(shown), readBytes(plain));

  gui->setHeatMapSetting("Uniform", "ShowLegend", true);
  unsigned w = 0, h = 0;
  const auto without_legend = decodePngFile(shown, w, h);
  const auto with_legend = decodePngFile(save("legend"), w, h);
  int in_corner = 0;
  int elsewhere = 0;
  for (size_t i = 0; i + 3 < with_legend.size(); i += 4) {
    const auto at = static_cast<std::ptrdiff_t>(i);
    if (std::equal(with_legend.begin() + at,
                   with_legend.begin() + at + 4,
                   without_legend.begin() + at)) {
      continue;
    }
    const int p = static_cast<int>(i / 4);
    const int x = p % static_cast<int>(w);
    const int y = p / static_cast<int>(w);
    (x > static_cast<int>(w) / 2 && y < static_cast<int>(h) * 3 / 4 ? in_corner
                                                                    : elsewhere)
        += 1;
  }
  EXPECT_GT(in_corner, 0);
  EXPECT_EQ(elsewhere, 0);

  // A -display_option naming the control turns it on for that image.
  gui->setDisplayControlsVisible("Heat Maps/Uniform", false);
  getLogger()->redirectStringBegin();
  const std::string via_option = save("option", {{"Heat Maps/Uniform", true}});
  EXPECT_EQ(getLogger()->redirectStringEnd().find("WEB-0135"),
            std::string::npos);
  gui->setDisplayControlsVisible("Heat Maps/Uniform", true);
  EXPECT_EQ(readBytes(via_option), readBytes(save("legend_again")));
  gui->unregisterHeatMap(&heat_map);
}

// TimingPathRenderer's look: the path's instances in magenta, its terminals in
// blue, its nets from driver to sink; each control drops its part and only it.
TEST_F(SaveImageTest, TimingPathIsDrawnAsQtDraws)
{
  DescriptorRegistry::instance()->initDescriptors(getDb(), getSta());
  makeBTermAtEdge("clk", "metal2", 0, 50000, 400, 400);
  odb::dbBTerm* clk = block_->findBTerm("clk");
  odb::dbInst* buf1 = block_->findInst("buf1");
  odb::dbInst* buf2 = placeInst("BUF_X16", "buf2", 60000, 60000);
  odb::dbInst* buf3 = placeInst("BUF_X16", "buf3", 20000, 80000);
  odb::dbInst* buf4 = placeInst("BUF_X16", "buf4", 80000, 20000);
  buf1->findITerm("A")->connect(clk->getNet());
  // driver's Z to sink's A on a net of its own.
  auto hop = [&](odb::dbInst* driver, odb::dbInst* sink, const bool is_clock) {
    odb::dbNet* net = odb::dbNet::create(
        block_, (driver->getName() + "_" + sink->getName()).c_str());
    odb::dbITerm* z = driver->findITerm("Z");
    odb::dbITerm* a = sink->findITerm("A");
    z->connect(net);
    a->connect(net);
    return std::vector<TimingNode>{
        TimingNode{
            .pin_name = z->getName(),
            .is_clock = is_clock,
            .iterm = z,
            .is_driver = true,
        },
        TimingNode{
            .pin_name = a->getName(),
            .is_clock = is_clock,
            .iterm = a,
        },
    };
  };
  const std::vector<TimingNode> launch = {
      TimingNode{
          .pin_name = "clk",
          .is_clock = true,
          .bterm = clk,
          .is_driver = true,
      },
      TimingNode{
          .pin_name = "buf1/A",
          .is_clock = true,
          .iterm = buf1->findITerm("A"),
      },
  };
  const std::vector<TimingNode> data = hop(buf1, buf2, false);
  const std::vector<TimingNode> capture = hop(buf3, buf4, true);
  std::vector<TimingNode> launch_and_data = launch;
  launch_and_data.insert(launch_and_data.end(), data.begin(), data.end());
  makeTileGen();

  auto render = [&](const std::vector<TimingNode>& data_nodes,
                    const std::vector<TimingNode>& capture_nodes,
                    const TimingPathParts& parts) {
    TimingPathSummary path;
    path.data_nodes = data_nodes;
    path.capture_nodes = capture_nodes;
    ImageOverlays overlays;
    overlays.passes.emplace_back([path, parts](Painter& painter) {
      paintTimingPath(path, parts, painter);
    });
    return tile_gen_->renderImageBuffer(odb::Rect(0, 0, 0, 0),
                                        512,
                                        0,
                                        TileVisibility(),
                                        Color(),
                                        nullptr,
                                        nullptr,
                                        &overlays);
  };
  const auto plain = tile_gen_->renderImageBuffer(
      odb::Rect(0, 0, 0, 0), 512, 0, TileVisibility(), Color());
  // Pixels the overlay brightened in `hue`'s channels (r, g, b) and no other:
  // what blending one of the path's colors over the plain image does.
  using Hue = std::array<bool, 3>;
  auto tinted
      = [&plain](const std::vector<unsigned char>& rgba, const Hue& hue) {
          int n = 0;
          for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
            bool match = true;
            for (int c = 0; c < 3; ++c) {
              const int delta = int{rgba[i + c]} - int{plain[i + c]};
              match = match && (hue[c] ? delta > 10 : delta <= 0);
            }
            n += match ? 1 : 0;
          }
          return n;
        };
  constexpr Hue kMagenta{true, false, true};
  constexpr Hue kBlue{false, false, true};
  constexpr Hue kCyan{false, true, true};
  constexpr Hue kRed{true, false, false};
  constexpr Hue kGreen{false, true, false};

  EXPECT_GT(tinted(render(data, {}, {}), kMagenta), 0) << "instances";
  EXPECT_GT(tinted(render({launch.front()}, {}, {}), kBlue), 0) << "terms";
  EXPECT_GT(tinted(render(launch, {}, {}), kCyan), 0) << "launch clock";
  EXPECT_GT(tinted(render(data, {}, {}), kRed), 0) << "data";
  EXPECT_GT(tinted(render({}, capture, {}), kGreen), 0) << "capture clock";
  EXPECT_EQ(tinted(render(data, {}, {}), kCyan), 0);
  EXPECT_EQ(tinted(render(data, {}, {}), kGreen), 0);

  EXPECT_EQ(render(launch_and_data, capture, {.data = false}),
            render(launch, capture, {}));
  EXPECT_EQ(render(launch_and_data, capture, {.launch_clock = false}),
            render(data, capture, {}));
  EXPECT_EQ(render(launch_and_data, capture, {.capture_clock = false}),
            render(launch_and_data, {}, {}));
  EXPECT_EQ(
      render(launch_and_data,
             capture,
             {.data = false, .launch_clock = false, .capture_clock = false}),
      plain);
}

// An image's option turns its map on over the one the controls show, as Qt's
// exclusive heat map rows would.
TEST_F(SaveImageViewTest, AnImagesHeatMapOptionWins)
{
  UniformHeatMap uniform(getLogger());
  uniform.setChip(chip_);
  BlankHeatMap blank(getLogger());
  blank.setChip(chip_);
  Gui* gui = Gui::get();
  gui->registerHeatMap(&uniform);
  gui->registerHeatMap(&blank);

  gui->setDisplayControlsVisible("Heat Maps/Uniform", true);
  const std::string uniform_shown = save("uniform_shown");
  gui->setDisplayControlsVisible("Heat Maps/Blank", true);
  const std::string blank_shown = save("blank_shown");
  ASSERT_NE(readBytes(blank_shown), readBytes(uniform_shown));
  EXPECT_EQ(readBytes(save("uniform_option", {{"Heat Maps/Uniform", true}})),
            readBytes(uniform_shown));

  gui->unregisterHeatMap(&blank);
  gui->unregisterHeatMap(&uniform);
}

// The image draws the RUDY or routing congestion map it shows itself, so the
// tiles' own layer for it does not draw it again.
TEST_F(SaveImageViewTest, AShownCongestionMapIsDrawnOnce)
{
  auto* logger = getLogger();
  registerHeatMapSource(
      "Estimated Congestion (RUDY)", "RUDY", "RUDY", [logger]() {
        return std::make_shared<TestRUDYHeatMap>(logger);
      });
  registerHeatMapSource(
      "Routing Congestion", "Routing", "RoutingCongestion", [logger]() {
        return std::make_shared<TestRoutingCongestionHeatMap>(logger);
      });
  TestRUDYHeatMap rudy(logger);
  TestRoutingCongestionHeatMap routing(logger);
  const std::vector<std::pair<HeatMapDataSource*, std::string>> cases
      = {{&rudy, "rudy"}, {&routing, "routing_congestion"}};
  Gui* gui = Gui::get();
  for (const auto& [heat_map, flag] : cases) {
    heat_map->setChip(chip_);
    gui->registerHeatMap(heat_map);
    const std::string control = "Heat Maps/" + heat_map->getName();
    gui->setDisplayControlsVisible(control, true);
    EXPECT_EQ(readBytes(save(flag + "_and_map", {{flag, true}})),
              readBytes(save(flag + "_map")))
        << heat_map->getName();
    gui->setDisplayControlsVisible(control, false);
    gui->unregisterHeatMap(heat_map);
  }
}

}  // namespace
}  // namespace web

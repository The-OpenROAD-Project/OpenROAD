// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <any>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "dbDescriptors.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbBlockCallBackObj.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "script_view.h"
#include "tile_generator.h"
#include "tst/nangate45_fixture.h"
#include "web/core.h"
#include "web/descriptor_registry.h"
#include "web/heatMap.h"
#include "web_painter.h"
#include "web_viewer_hook.h"

namespace web {
namespace {

constexpr const char* kSite = "Rows/FreePDK45_38x28_10R_NP_162NW_34O";

class ScriptViewTest : public tst::Nangate45Fixture
{
 protected:
  ScriptView view_{getDb(), getLogger()};
};

// A renderer that only exists to carry display controls.
class ControlsOnlyRenderer : public Renderer
{
 public:
  const char* getDisplayControlGroupName() override { return "Test Group"; }
  using Renderer::addDisplayControl;
};

// The defaults DisplayControls' constructor and addTech give the same rows.
TEST_F(ScriptViewTest, DefaultsAreTheQtOnes)
{
  EXPECT_TRUE(view_.checkDisplayControlVisible("Nets/Power"));
  EXPECT_TRUE(view_.checkDisplayControlSelectable("Nets/Power"));
  EXPECT_TRUE(view_.checkDisplayControlVisible("Instances/Physical/Fill cell"));
  EXPECT_TRUE(view_.checkDisplayControlVisible("Misc/Scale bar"));
  EXPECT_TRUE(view_.checkDisplayControlVisible("Misc/Highlight selected"));
  EXPECT_TRUE(view_.checkDisplayControlVisible("Timing Path/Data path"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Tracks/Pref"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Shape Types/Fills"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Misc/Instances/Pin Names"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Misc/Detailed view"));

  // Routing and cut layers are on; masterslice and overlap go under Other,
  // which starts off; the lib's site starts as Rows does, off.
  EXPECT_TRUE(view_.checkDisplayControlVisible("Layers/metal1"));
  EXPECT_TRUE(view_.checkDisplayControlVisible("Layers/via1"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Layers/Other/poly"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Layers/Other/OVERLAP"));
  EXPECT_FALSE(view_.checkDisplayControlVisible(kSite));
}

// Even before anything else asks, a parent with rows under it is not one.
TEST_F(ScriptViewTest, TheFirstCheckOfAParentWarns)
{
  getLogger()->redirectStringBegin();
  EXPECT_FALSE(view_.checkDisplayControlVisible("Rows"));
  EXPECT_NE(getLogger()->redirectStringEnd().find("WEB-0137"),
            std::string::npos);
}

// Only leaves are controls: a parent with rows under it is not one.
TEST_F(ScriptViewTest, ParentsWithRowsAreNotControls)
{
  const std::vector<std::string> paths = view_.displayControlPaths();
  auto has = [&](const std::string& path) {
    return std::ranges::find(paths, path) != paths.end();
  };
  EXPECT_TRUE(has("Layers/Implant")) << "no implant layers, so still a leaf";
  EXPECT_FALSE(has("Layers/Other"));
  EXPECT_FALSE(has("Rows"));
  EXPECT_FALSE(has("Nets"));
  EXPECT_FALSE(has("Misc/Background")) << "it has no visible box";
  EXPECT_TRUE(std::ranges::is_sorted(paths));

  EXPECT_THROW(view_.setDisplayControlVisible("Nets", false),
               std::runtime_error);
}

TEST_F(ScriptViewTest, WildcardsMatchAsInQt)
{
  view_.setDisplayControlVisible("*", false);
  EXPECT_FALSE(view_.checkDisplayControlVisible("Nets/Signal"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Layers/metal1"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Timing Path/Legend"));

  // Case does not matter, and '*' crosses '/'.
  view_.setDisplayControlVisible("nets/power", true);
  EXPECT_TRUE(view_.checkDisplayControlVisible("Nets/Power"));
  view_.setDisplayControlVisible("Instances/*", true);
  EXPECT_TRUE(view_.checkDisplayControlVisible(
      "Instances/StdCells/Clock tree/Clock gate"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Nets/Ground"));

  EXPECT_THROW(view_.setDisplayControlVisible("Bogus/*", true),
               std::runtime_error);
}

TEST_F(ScriptViewTest, CheckingSeveralControlsAtOnceIsFalse)
{
  EXPECT_FALSE(view_.checkDisplayControlVisible("Nets/*"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Bogus"));
}

// With nothing changed, the tile renderer draws as it does by default, except
// that the layers Qt hides start hidden.
TEST_F(ScriptViewTest, DefaultsDrawLikeTheTileRendererDefaults)
{
  const TileVisibility vis = view_.frame().vis;
  const TileVisibility defaults;
  for (const char* key : {
           "stdcells",       "macros",         "pad_input",     "phys_fill",
           "std_bufinv",     "std_sequential", "net_signal",    "net_power",
           "routing",        "routing_vias",   "special_nets",  "pins",
           "pin_markers",    "pin_names",      "access_points", "regions",
           "mfg_grid",       "gcell_grid",     "inst_names",    "inst_pins",
           "inst_pin_names", "blockages",      "fills",         "rows",
           "tracks_pref",    "detailed",       "labels",
       }) {
    EXPECT_EQ(vis.flag(key), defaults.flag(key)) << key;
  }

  EXPECT_TRUE(vis.has_visible_layers);
  EXPECT_TRUE(vis.visible_layers.contains("metal1"));
  EXPECT_TRUE(vis.visible_layers.contains("via9"));
  EXPECT_FALSE(vis.visible_layers.contains("poly"));
  EXPECT_FALSE(vis.visible_layers.contains("OVERLAP"));
}

TEST_F(ScriptViewTest, ControlsMapOntoTheTileRenderer)
{
  view_.setDisplayControlVisible("Nets/Power", false);
  view_.setDisplayControlVisible("Instances/StdCells/Sequential", false);
  view_.setDisplayControlVisible("Shape Types/Pins", false);
  view_.setDisplayControlVisible("Layers/metal2", false);
  view_.setDisplayControlVisible("Rows/*", true);
  TileVisibility vis = view_.frame().vis;
  EXPECT_FALSE(vis.net_power);
  EXPECT_TRUE(vis.net_ground);
  EXPECT_FALSE(vis.std_sequential);
  EXPECT_TRUE(vis.stdcells) << "the other std cell rows are still on";
  EXPECT_FALSE(vis.pins);
  EXPECT_FALSE(vis.pin_markers);
  EXPECT_FALSE(vis.visible_layers.contains("metal2"));
  EXPECT_TRUE(vis.rows);
  EXPECT_TRUE(vis.isSiteVisible("FreePDK45_38x28_10R_NP_162NW_34O"));

  view_.setDisplayControlVisible("Instances/StdCells/*", false);
  view_.setDisplayControlVisible("Shape Types/Routing/*", false);
  vis = view_.frame().vis;
  EXPECT_FALSE(vis.stdcells);
  EXPECT_FALSE(vis.routing);
  EXPECT_TRUE(vis.special_nets);
}

TEST_F(ScriptViewTest, RestoreBringsBackWhatWasSaved)
{
  view_.saveDisplayControls();
  view_.setDisplayControlVisible("*", false);
  view_.setDisplayControlVisible("Tracks/Pref", true);
  view_.restoreDisplayControls();
  EXPECT_TRUE(view_.checkDisplayControlVisible("Nets/Power"));
  EXPECT_TRUE(view_.checkDisplayControlVisible("Layers/metal1"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Tracks/Pref"));
}

TEST_F(ScriptViewTest, OnlyTheBackgroundColorIsKept)
{
  constexpr Painter::Color kWhite{255, 255, 255};
  view_.setDisplayControlColor("Misc/Background", kWhite);
  EXPECT_EQ(view_.frame().background, kWhite);
  EXPECT_NO_THROW(view_.setDisplayControlColor("Nets/Power", kWhite));
  EXPECT_THROW(view_.setDisplayControlColor("Bogus", kWhite),
               std::runtime_error);
}

// A renderer's controls are rows too, with its own defaults and exclusivity,
// and the web viewer's hook reads the same values.
TEST_F(ScriptViewTest, RendererControlsAreSharedWithTheHook)
{
  ControlsOnlyRenderer renderer;
  renderer.addDisplayControl("A", true, {}, {"B"});
  renderer.addDisplayControl("B", false);
  Gui::get()->registerRenderer(&renderer);

  EXPECT_TRUE(view_.checkDisplayControlVisible("Test Group/A"));
  EXPECT_FALSE(view_.checkDisplayControlVisible("Test Group/B"));
  const std::vector<std::string> paths = view_.displayControlPaths();
  EXPECT_NE(std::ranges::find(paths, "Test Group/B"), paths.end());

  view_.setDisplayControlVisible("Test Group/B", true);
  view_.setDisplayControlVisible("Test Group/A", true);
  EXPECT_FALSE(view_.checkDisplayControlVisible("Test Group/B"))
      << "turning A on turns off what it excludes";

  WebViewerHook hook;
  hook.setRendererControls(&view_.rendererControls());
  hook.setDisplayControlVisible("Test Group/A", false);
  EXPECT_FALSE(view_.checkDisplayControlVisible("Test Group/A"));

  Gui::get()->unregisterRenderer(&renderer);
}

// Only Misc/Background has a color here; a renderer's control has none either.
TEST_F(ScriptViewTest, ARendererControlsColorIsIgnored)
{
  ControlsOnlyRenderer renderer;
  renderer.addDisplayControl("A", true);
  Gui::get()->registerRenderer(&renderer);
  getLogger()->redirectStringBegin();
  view_.setDisplayControlColor("Test Group/A", Painter::kRed);
  EXPECT_NE(getLogger()->redirectStringEnd().find("WEB-0141"),
            std::string::npos);
  Gui::get()->unregisterRenderer(&renderer);
}

// A renderer's control is shared with the browser, so an image's option holds
// only for the renderers drawn into that image, on the thread drawing it, by
// the rule set_display_controls follows.
TEST_F(ScriptViewTest, ARendererControlInAnImagesOptionsHoldsForTheImage)
{
  ControlsOnlyRenderer renderer;
  renderer.addDisplayControl("A", true, {}, {"B"});
  renderer.addDisplayControl("B", true);
  Gui::get()->registerRenderer(&renderer);
  const ScriptView::Frame frame = view_.frame({{"Test Group/A", true}});
  ASSERT_NE(frame.renderer_controls, nullptr);
  EXPECT_TRUE(frame.renderer_controls->check("Test Group/A"));
  EXPECT_FALSE(frame.renderer_controls->check("Test Group/B"))
      << "turning A on turns off what it excludes";

  const ScriptView::Frame off = view_.frame({{"Test Group/A", false}});
  {
    const ScriptView::ImageRendererControls scope(off.renderer_controls.get());
    EXPECT_FALSE(view_.checkRendererControl("Test Group/A"));
    bool other_thread = false;
    std::thread([&] {
      other_thread = view_.checkRendererControl("Test Group/A");
    }).join();
    EXPECT_TRUE(other_thread) << "another thread reads the shared controls";
  }
  EXPECT_TRUE(view_.checkRendererControl("Test Group/A"));
  EXPECT_TRUE(view_.checkRendererControl("Test Group/B"));
  Gui::get()->unregisterRenderer(&renderer);
}

// An image's own pass draws the renderers, so its tiles draw none: they are
// drawn by whichever command or pool thread runs, and only where a tile is.
TEST_F(ScriptViewTest, AnImagesTilesDrawNoRenderers)
{
  const ScriptView::Frame frame = view_.frame({{"debug_renderers", true}});
  EXPECT_TRUE(frame.draw_renderers);
  EXPECT_FALSE(frame.vis.debug_renderers);
}

// A backend with a window, as Qt's MainWindow is.
class WindowBackend : public GuiBackend
{
 public:
  bool hasWindow() const override { return true; }
  void redraw() override {}
  void pause(int) override {}
  bool isPaused() const override { return false; }
};

// With a Qt window open, Qt's display controls and its RenderThread own the
// renderers: an image draws none of them and ignores, with a warning, the
// renderer options it is given.
TEST_F(ScriptViewTest, WithAQtWindowAnImageDrawsNoRenderers)
{
  ControlsOnlyRenderer renderer;
  renderer.addDisplayControl("A", true);
  Gui::get()->registerRenderer(&renderer);
  WindowBackend window;
  Gui::get()->setBackend(&window);
  EXPECT_TRUE(Gui::hasUI());
  getLogger()->redirectStringBegin();
  const ScriptView::Frame frame
      = view_.frame({{"Test Group/A", false}, {"debug_renderers", true}});
  const std::string log = getLogger()->redirectStringEnd();
  Gui::get()->setBackend(nullptr);
  EXPECT_NE(log.find("WEB-0135"), std::string::npos);
  EXPECT_FALSE(frame.draw_renderers);
  EXPECT_TRUE(frame.renderer_layers.empty());
  EXPECT_FALSE(frame.vis.debug_renderers)
      << "the tiles would draw the renderers that Qt draws";

  const ScriptView::Frame without = view_.frame({{"Test Group/A", false}});
  EXPECT_TRUE(without.draw_renderers);
  Gui::get()->unregisterRenderer(&renderer);
}

// With no Qt window the Gui's display-control calls land here, and a script
// view is not a backend: Gui::enabled() stays false.
TEST_F(ScriptViewTest, GuiRoutesToTheScriptView)
{
  Gui* gui = Gui::get();
  GuiBackend* previous = gui->getScriptView();
  gui->setScriptView(&view_);

  gui->setDisplayControlsVisible("Nets/Power", false);
  EXPECT_FALSE(view_.checkDisplayControlVisible("Nets/Power"));
  EXPECT_FALSE(gui->checkDisplayControlsVisible("Nets/Power"));
  EXPECT_TRUE(Gui::hasViewer());
  EXPECT_FALSE(Gui::enabled());

  gui->setScriptView(previous);
}

// Renderers ask from the render threads: a path nobody registered draws, and
// setting one is no error.  The display-control commands stay strict.
TEST_F(ScriptViewTest, RendererControlsAreLenient)
{
  Gui* gui = Gui::get();
  GuiBackend* previous = gui->getScriptView();
  gui->setScriptView(&view_);

  EXPECT_TRUE(gui->checkRendererControl("Nobody/Registered"));
  EXPECT_NO_THROW(gui->setRendererControl("Nobody/Registered", false));
  EXPECT_FALSE(gui->checkRendererControl("Nobody/Registered"));
  EXPECT_THROW(gui->setDisplayControlsVisible("Bogus/Control", true),
               std::runtime_error);

  gui->setScriptView(previous);
}

// As the browser's payload with no keys of their own: std_physical and
// std_other follow a stdcells option, unless given too.
TEST_F(ScriptViewTest, StdcellsTakesThePhysicalAndOtherCells)
{
  TileVisibility vis = view_.frame({{"stdcells", false}}).vis;
  EXPECT_FALSE(vis.std_physical);
  EXPECT_FALSE(vis.std_other);
  vis = view_.frame({{"stdcells", false}, {"std_physical", true}}).vis;
  EXPECT_TRUE(vis.std_physical);
  EXPECT_FALSE(vis.std_other);
}

// Counts the show and hide hooks its viewers' calls lead to.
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
  bool populateMap() override { return true; }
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

// A script view is one of a heat map's viewers: going, it hides the map it
// shows.
TEST_F(ScriptViewTest, GoingHidesTheHeatMapItShows)
{
  CountingHeatMap heat_map(getLogger());
  heat_map.setChip(chip_);
  Gui::get()->registerHeatMap(&heat_map);
  {
    ScriptView view(getDb(), getLogger());
    view.setDisplayControlVisible("Heat Maps/Counting", true);
    EXPECT_EQ(view.frame().heat_map, &heat_map);
    EXPECT_EQ(heat_map.shows, 1);
    EXPECT_EQ(heat_map.hides, 0);
  }
  EXPECT_EQ(heat_map.hides, 1);
  Gui::get()->unregisterHeatMap(&heat_map);
}

// So is the renderer the map is registered with, once it has drawn it.
TEST_F(ScriptViewTest, UnregisteringAHeatMapHidesWhatItsRendererShowed)
{
  CountingHeatMap heat_map(getLogger());
  heat_map.setChip(chip_);
  Gui* gui = Gui::get();
  GuiBackend* previous = gui->getScriptView();
  gui->setScriptView(&view_);
  const std::set<Renderer*> before = gui->renderers();
  gui->registerHeatMap(&heat_map);
  Renderer* renderer = nullptr;
  for (Renderer* added : gui->renderers()) {
    if (!before.contains(added)) {
      renderer = added;
    }
  }
  ASSERT_NE(renderer, nullptr);
  view_.setDisplayControlVisible("Heat Maps/Counting", true);
  WebPainter painter(block_->getDieArea(), 1.0);
  renderer->drawObjects(painter);
  EXPECT_EQ(heat_map.shows, 1);
  gui->unregisterHeatMap(&heat_map);
  EXPECT_EQ(heat_map.hides, 1);
  gui->setScriptView(previous);
}

// A map Gui drops is no longer the one shown, so another of the same name, as
// a debug renderer makes on each run, is shown afresh.
TEST_F(ScriptViewTest, ADroppedHeatMapIsNoLongerShown)
{
  Gui* gui = Gui::get();
  GuiBackend* previous = gui->getScriptView();
  gui->setScriptView(&view_);
  auto first = std::make_unique<CountingHeatMap>(getLogger());
  first->setChip(chip_);
  gui->registerHeatMap(first.get());
  view_.setDisplayControlVisible("Heat Maps/Counting", true);
  EXPECT_EQ(view_.frame().heat_map, first.get());
  gui->unregisterHeatMap(first.get());
  EXPECT_EQ(first->hides, 1);
  first.reset();

  CountingHeatMap second(getLogger());
  second.setChip(chip_);
  gui->registerHeatMap(&second);
  view_.setDisplayControlVisible("Heat Maps/Counting", true);
  EXPECT_EQ(view_.frame().heat_map, &second);
  EXPECT_EQ(second.shows, 1);
  gui->unregisterHeatMap(&second);
  gui->setScriptView(previous);
}

// Counts the instances created in the block it is added to.
class CreateCounter : public odb::dbBlockCallBackObj
{
 public:
  void inDbInstCreate(odb::dbInst* /* inst */) override { ++creates; }

  int creates = 0;
};

// Follows its block only while shown, as the density and RUDY maps do.
class OwnerHeatMap : public CountingHeatMap
{
 public:
  using CountingHeatMap::CountingHeatMap;

  void onShow() override
  {
    CountingHeatMap::onShow();
    block_events.addOwner(getBlock());
  }
  void onHide() override
  {
    CountingHeatMap::onHide();
    block_events.removeOwner();
  }

  CreateCounter block_events;
};

// Another design: the map shown on the old one is shown afresh, so it follows
// the new block.
TEST_F(ScriptViewTest, AHeatMapFollowsANewDesign)
{
  Gui* gui = Gui::get();
  GuiBackend* previous = gui->getScriptView();
  gui->setScriptView(&view_);
  OwnerHeatMap heat_map(getLogger());
  heat_map.setChip(chip_);
  gui->registerHeatMap(&heat_map);
  view_.setDisplayControlVisible("Heat Maps/Counting", true);
  EXPECT_EQ(view_.frame().heat_map, &heat_map);
  EXPECT_TRUE(heat_map.block_events.hasOwner());

  odb::dbChip::destroy(chip_);
  chip_ = odb::dbChip::create(getDb(), getDb()->getTech());
  block_ = odb::dbBlock::create(chip_, "next");
  block_->setDefUnits(lib_->getTech()->getLefUnits());
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  heat_map.setChip(chip_);
  EXPECT_FALSE(heat_map.block_events.hasOwner()) << "the old block dropped it";

  EXPECT_EQ(view_.frame().heat_map, &heat_map);
  EXPECT_EQ(heat_map.shows, 2);
  EXPECT_EQ(heat_map.hides, 1);
  EXPECT_TRUE(heat_map.block_events.hasOwner());
  odb::dbInst::create(block_, lib_->findMaster("BUF_X1"), "b1");
  EXPECT_EQ(heat_map.block_events.creates, 1)
      << "edits to the new block reach the map";

  gui->unregisterHeatMap(&heat_map);
  gui->setScriptView(previous);
}

// However its control goes off, the map is hidden at once; turned on, it waits
// for an image.
TEST_F(ScriptViewTest, TurningAHeatMapOffHidesIt)
{
  Gui* gui = Gui::get();
  GuiBackend* previous = gui->getScriptView();
  gui->setScriptView(&view_);
  CountingHeatMap heat_map(getLogger());
  heat_map.setChip(chip_);
  gui->registerHeatMap(&heat_map);
  const std::string control = "Heat Maps/Counting";

  view_.setDisplayControlVisible(control, true);
  EXPECT_EQ(heat_map.shows, 0);
  view_.frame();
  view_.setDisplayControlVisible(control, false);
  EXPECT_EQ(heat_map.hides, 1);

  view_.saveDisplayControls();
  view_.setDisplayControlVisible(control, true);
  view_.frame();
  view_.restoreDisplayControls();
  EXPECT_EQ(heat_map.hides, 2);

  view_.setRendererControl(control, true);
  view_.frame();
  view_.setRendererControl(control, false);
  EXPECT_EQ(heat_map.shows, 3);
  EXPECT_EQ(heat_map.hides, 3);

  gui->unregisterHeatMap(&heat_map);
  gui->setScriptView(previous);
}

// A map only an image's options turn on is hidden once the image is drawn; one
// its control turns on stays shown for the next image.
TEST_F(ScriptViewTest, AnImagesHeatMapIsHiddenAfterIt)
{
  Gui* gui = Gui::get();
  GuiBackend* previous = gui->getScriptView();
  gui->setScriptView(&view_);
  CountingHeatMap heat_map(getLogger());
  heat_map.setChip(chip_);
  gui->registerHeatMap(&heat_map);
  const std::string control = "Heat Maps/Counting";

  EXPECT_EQ(view_.frame({{control, true}}).heat_map, &heat_map);
  view_.endImage();
  EXPECT_EQ(heat_map.shows, 1);
  EXPECT_EQ(heat_map.hides, 1);

  view_.setDisplayControlVisible(control, true);
  view_.frame();
  view_.endImage();
  EXPECT_EQ(heat_map.shows, 2);
  EXPECT_EQ(heat_map.hides, 1);

  gui->unregisterHeatMap(&heat_map);
  gui->setScriptView(previous);
}

class ScriptViewSelectionTest : public ScriptViewTest
{
 protected:
  void SetUp() override
  {
    DescriptorRegistry::instance()->initDescriptors(getDb(), getSta());
    inst_ = odb::dbInst::create(block_, lib_->findMaster("BUF_X1"), "b1");
    selected_ = DescriptorRegistry::instance()->makeSelected(std::any(inst_));
  }

  odb::dbInst* inst_ = nullptr;
  Selected selected_;
};

// MainWindow's rules: a selection only shows with Misc/Highlight selected, an
// object can be in any of the groups, and -1 clears every group.
TEST_F(ScriptViewSelectionTest, FollowsMainWindowRules)
{
  ASSERT_TRUE(selected_);
  view_.addSelected(selected_);
  EXPECT_EQ(view_.frame().selection.size(), 1);
  view_.setDisplayControlVisible("Misc/Highlight selected", false);
  EXPECT_TRUE(view_.frame().selection.empty());
  view_.setDisplayControlVisible("Misc/Highlight selected", true);
  EXPECT_EQ(view_.frame().selection.size(), 1) << "hidden, not dropped";
  view_.setSelected(Selected());
  EXPECT_TRUE(view_.frame().selection.empty());

  view_.addHighlighted({selected_}, 3);
  view_.addHighlighted({selected_}, 5);
  view_.addHighlighted({selected_}, -1);
  view_.addHighlighted({selected_}, kNumHighlightSet);
  ScriptView::Frame frame = view_.frame();
  EXPECT_EQ(frame.highlights[3].size(), 1);
  EXPECT_EQ(frame.highlights[5].size(), 1);
  view_.clearHighlighted(3);
  EXPECT_TRUE(view_.frame().highlights[3].empty());
  EXPECT_EQ(view_.frame().highlights[5].size(), 1);
  view_.clearHighlighted(-1);
  EXPECT_TRUE(view_.frame().highlights[5].empty());
}

// The Selected holds the raw dbInst*, so destroying it drops everything.
TEST_F(ScriptViewSelectionTest, DestroyingAnObjectDropsTheSelection)
{
  view_.addSelected(selected_);
  view_.addHighlighted({selected_}, 0);
  odb::dbInst::destroy(inst_);
  EXPECT_TRUE(view_.frame().selection.empty());
  EXPECT_TRUE(view_.frame().highlights[0].empty());
}

// Whatever a select can hold is watched, the markers on the chip included.
TEST_F(ScriptViewSelectionTest, DestroyingARowOrAMarkerDropsTheSelection)
{
  odb::dbSite* site = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
  ASSERT_NE(site, nullptr);
  odb::dbRow* row = odb::dbRow::create(block_,
                                       "row0",
                                       site,
                                       0,
                                       0,
                                       odb::dbOrientType::R0,
                                       odb::dbRowDir::HORIZONTAL,
                                       1,
                                       site->getWidth());
  view_.addSelected(DescriptorRegistry::instance()->makeSelected(row));
  ASSERT_EQ(view_.frame().selection.size(), 1);
  odb::dbRow::destroy(row);
  EXPECT_TRUE(view_.frame().selection.empty());

  odb::dbMarker* marker
      = odb::dbMarker::create(odb::dbMarkerCategory::create(block_, "DRC"));
  view_.addSelected(DescriptorRegistry::instance()->makeSelected(marker));
  ASSERT_EQ(view_.frame().selection.size(), 1);
  odb::dbMarker::destroy(marker);
  EXPECT_TRUE(view_.frame().selection.empty());
}

// Groups, and boxes removed one at a time from a pin or a special wire.
TEST_F(ScriptViewSelectionTest, DestroyingAGroupOrABoxDropsTheSelection)
{
  auto* registry = DescriptorRegistry::instance();
  odb::dbGroup* group = odb::dbGroup::create(block_, "g0");
  view_.setSelected(registry->makeSelected(group));
  ASSERT_EQ(view_.frame().selection.size(), 1);
  odb::dbGroup::destroy(group);
  EXPECT_TRUE(view_.frame().selection.empty());

  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  odb::dbNet* vdd = odb::dbNet::create(block_, "vdd");
  odb::dbSWire* swire = odb::dbSWire::create(vdd, odb::dbWireType::ROUTED);
  odb::dbSBox* sbox = odb::dbSBox::create(
      swire, metal1, 0, 0, 100, 100, odb::dbWireShapeType::STRIPE);
  view_.setSelected(registry->makeSelected(sbox));
  ASSERT_EQ(view_.frame().selection.size(), 1);
  odb::dbSBox::destroy(sbox);
  EXPECT_TRUE(view_.frame().selection.empty());

  odb::dbBPin* bpin = odb::dbBPin::create(odb::dbBTerm::create(vdd, "vdd"));
  odb::dbBox* box = odb::dbBox::create(bpin, metal1, 0, 0, 100, 100);
  view_.setSelected(registry->makeSelected(box));
  ASSERT_EQ(view_.frame().selection.size(), 1);
  odb::dbBox::destroy(box);
  EXPECT_TRUE(view_.frame().selection.empty());
}

// As detailed_route does: the master's access points go with no callback,
// then each iterm gets its new ones.
TEST_F(ScriptViewSelectionTest, RewritingAccessPointsDropsTheSelection)
{
  odb::dbITerm* iterm = inst_->findITerm("A");
  ASSERT_NE(iterm, nullptr);
  odb::dbMPin* mpin = *iterm->getMTerm()->getMPins().begin();
  odb::dbAccessPoint* ap = odb::dbAccessPoint::create(block_, mpin, 0);
  view_.addSelected(DescriptorRegistry::instance()->makeSelected(
      std::any(DbTermAccessPoint{ap, iterm})));
  ASSERT_EQ(view_.frame().selection.size(), 1);
  inst_->getMaster()->clearPinAccess(0);
  iterm->setAccessPoint(mpin, odb::dbAccessPoint::create(block_, mpin, 0));
  EXPECT_TRUE(view_.frame().selection.empty());
}

// As insert_dft does again: the scan chains and their scan insts all go.
TEST_F(ScriptViewSelectionTest, ResettingTheScanChainsDropsTheSelection)
{
  odb::dbScanChain* chain = odb::dbScanChain::create(block_->getDft());
  odb::dbScanList* list
      = odb::dbScanList::create(odb::dbScanPartition::create(chain));
  odb::dbScanInst* scan_inst = list->add(inst_);
  auto* registry = DescriptorRegistry::instance();
  view_.addSelected(registry->makeSelected(scan_inst));
  view_.addSelected(registry->makeSelected(chain));
  ASSERT_EQ(view_.frame().selection.size(), 2);
  block_->getDft()->reset();
  EXPECT_TRUE(view_.frame().selection.empty());
}

// dbBlock::clear() empties the block with its callbacks set aside, so it says
// so first.
TEST_F(ScriptViewSelectionTest, ClearingTheBlockDropsTheSelection)
{
  view_.addSelected(selected_);
  view_.addHighlighted({selected_}, 0);
  ASSERT_EQ(view_.frame().selection.size(), 1);
  block_->clear();
  EXPECT_TRUE(view_.frame().selection.empty());
  EXPECT_TRUE(view_.frame().highlights[0].empty());
}

// Renderers read Gui::selection() from the render threads, so with no Qt
// window it is not the script view's.
TEST_F(ScriptViewSelectionTest, GuiSelectionIsNotTheScriptViews)
{
  Gui* gui = Gui::get();
  GuiBackend* previous = gui->getScriptView();
  gui->setScriptView(&view_);

  view_.addSelected(selected_);
  EXPECT_EQ(view_.frame().selection.size(), 1);
  EXPECT_TRUE(gui->selection().empty());

  gui->setScriptView(previous);
}

// In 3DBlox the top chip has no block: a destroy in a chiplet's block drops
// the selection all the same.
TEST_F(ScriptViewSelectionTest, ADestroyInAChipletDropsTheSelection)
{
  odb::dbChip* root = odb::dbChip::create(
      getDb(), nullptr, "root", odb::dbChip::ChipType::HIER);
  getDb()->setTopChip(root);
  odb::dbChipInst::create(root, chip_, "die0");
  ASSERT_EQ(getDb()->getChip()->getBlock(), nullptr);

  view_.addSelected(selected_);
  view_.addHighlighted({selected_}, 0);
  odb::dbInst::destroy(inst_);
  EXPECT_TRUE(view_.frame().selection.empty());
  EXPECT_TRUE(view_.frame().highlights[0].empty());
}

// As DRCWidget::selectCategory: the top category is shown, and one destroyed
// since is simply not drawn.
TEST_F(ScriptViewTest, MarkersAreTheTopCategory)
{
  odb::dbMarkerCategory* drc = odb::dbMarkerCategory::create(block_, "DRC");
  odb::dbMarkerCategory* shorts = odb::dbMarkerCategory::create(drc, "Short");
  view_.selectMarkers(shorts);
  EXPECT_EQ(view_.frame().markers, drc);
  odb::dbMarkerCategory::destroy(drc);
  EXPECT_EQ(view_.frame().markers, nullptr);
  view_.selectMarkers(nullptr);
  EXPECT_EQ(view_.frame().markers, nullptr);
}

}  // namespace
}  // namespace web

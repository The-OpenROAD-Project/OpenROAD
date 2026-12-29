// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors
//
// Gui's own image paths, save_image and save_animated_gif without -web,
// against a backend and a launcher that only record what they are asked.

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "tst/nangate45_fixture.h"
#include "web/core.h"

namespace web {
namespace {

// A window backend that records the calls Gui makes on it.
class FakeBackend : public GuiBackend
{
 public:
  bool hasWindow() const override { return true; }
  void redraw() override {}
  void pause(int /*timeout_ms*/) override {}
  bool isPaused() const override { return false; }
  void saveDisplayControls() override { ++saves; }
  void restoreDisplayControls() override { ++restores; }

  void saveImage(const std::string& /*filename*/,
                 const odb::Rect& region,
                 int /*width_px*/,
                 double /*dbu_per_pixel*/) override
  {
    saved_region = region;
    if (fail_save) {
      throw std::runtime_error("render failed");
    }
  }

  RenderedImage renderImage(
      const odb::Rect& region,
      int /*width_px*/,
      double /*dbu_per_pixel*/,
      std::optional<std::pair<int, int>> /*scale_to*/) override
  {
    rendered_region = region;
    constexpr int kSide = 64;
    RenderedImage image;
    image.width = kSide;
    image.height = kSide;
    image.rgba.assign(static_cast<std::size_t>(kSide) * kSide * 4, 255);
    return image;
  }

  int saves = 0;
  int restores = 0;
  bool fail_save = false;
  std::optional<odb::Rect> saved_region;
  std::optional<odb::Rect> rendered_region;
};

class FakeLauncher : public GuiLauncher
{
 public:
  void openAndRun(const std::string& cmds) override { runs.push_back(cmds); }

  std::vector<std::string> runs;
};

// The fixture's block has a die and nothing in it, so its bbox is (0,0,0,0).
class GuiDispatchTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    gui_ = Gui::get();
    gui_->initCommon(getDb(), getSta(), getLogger());
    gui_->setBackend(&backend_);
  }

  void TearDown() override
  {
    gui_->setBackend(nullptr);
    gui_->setLauncher(nullptr);
  }

  Gui* gui_ = nullptr;
  FakeBackend backend_;
  FakeLauncher launcher_;
};

TEST_F(GuiDispatchTest, SaveImageRestoresControlsWhenRenderingFails)
{
  backend_.fail_save = true;
  EXPECT_ANY_THROW(
      gui_->saveImage("unused.png", odb::Rect(0, 0, 1000, 1000), 64, 0, {}));
  EXPECT_EQ(backend_.saves, 1);
  EXPECT_EQ(backend_.restores, 1);
}

// The empty block's (0,0,0,0) bbox is left out of the frame.
TEST_F(GuiDispatchTest, SaveImageIgnoresAnEmptyBlockBBox)
{
  block_->setDieArea(odb::Rect(10000, 10000, 20000, 20000));
  gui_->saveImage("unused.png", odb::Rect(0, 0, 0, 0), 64, 0, {});
  ASSERT_TRUE(backend_.saved_region.has_value());
  // The die, bloated by 5% of its smaller side.
  EXPECT_EQ(*backend_.saved_region, odb::Rect(9500, 9500, 20500, 20500));
}

// With no die either, nothing is merged and the region is still mergeInit()'s
// inverted rect, whose dx() overflows.
TEST_F(GuiDispatchTest, SaveImageWithNothingToFrameFallsBackToTheChip)
{
  block_->setDieArea(odb::Rect(0, 0, 0, 0));
  gui_->saveImage("unused.png", odb::Rect(0, 0, 0, 0), 64, 0, {});
  ASSERT_TRUE(backend_.saved_region.has_value());
  EXPECT_EQ(*backend_.saved_region, getDb()->getChip()->getBBox());
}

TEST_F(GuiDispatchTest, GifFrameIgnoresAnEmptyBlockBBox)
{
  block_->setDieArea(odb::Rect(10000, 10000, 20000, 20000));
  const std::filesystem::path path
      = std::filesystem::path(::testing::TempDir()) / "empty_bbox.gif";
  const int key = gui_->gifStart(path.string());
  gui_->gifAddFrame(key, odb::Rect(0, 0, 0, 0), 64, 0, std::nullopt);
  gui_->gifEnd(key);
  ASSERT_TRUE(backend_.rendered_region.has_value());
  EXPECT_EQ(*backend_.rendered_region, odb::Rect(9500, 9500, 20500, 20500));
}

// With no window the image comes from reopening the gui on a script that
// takes microns; with no DBU per micron there is nothing to convert by.
TEST_F(GuiDispatchTest, SaveImageWithoutDbuIsAnError)
{
  const std::unique_ptr<odb::dbDatabase, void (*)(odb::dbDatabase*)> db(
      odb::dbDatabase::create(), &odb::dbDatabase::destroy);
  odb::dbChip::create(
      db.get(), /*tech=*/nullptr, "top", odb::dbChip::ChipType::HIER);
  gui_->initCommon(db.get(), /*sta=*/nullptr, getLogger());
  gui_->setBackend(nullptr);
  gui_->setLauncher(&launcher_);

  EXPECT_ANY_THROW(
      gui_->saveImage("unused.png", odb::Rect(0, 0, 1000, 1000), 64, 0, {}));
  EXPECT_TRUE(launcher_.runs.empty());

  // Nothing may keep pointing at the database about to go.
  gui_->initCommon(getDb(), getSta(), getLogger());
}

// A full disk must not pass for a saved GIF.  The frame may still sit in the
// stdio buffer, so the error has to come by the end at the latest.
TEST_F(GuiDispatchTest, AnimatedGifReportsWriteErrors)
{
  if (!std::filesystem::exists("/dev/full")) {
    GTEST_SKIP() << "needs /dev/full";
  }
  const int key = gui_->gifStart("/dev/full");
  EXPECT_ANY_THROW({
    gui_->gifAddFrame(key, odb::Rect(0, 0, 1000, 1000), 64, 0, std::nullopt);
    gui_->gifEnd(key);
  });
}

}  // namespace
}  // namespace web

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): for setenv/unsetenv

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "boost/json/object.hpp"
#include "boost/json/parse.hpp"
#include "boost/json/serialize.hpp"
#include "color.h"
#include "db_sta/dbSta.hh"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "spdlog/details/log_msg.h"
#include "spdlog/details/os.h"
#include "spdlog/sinks/callback_sink.h"
#include "third-party/lodepng/lodepng.h"
#include "tile_generator.h"
#include "timing_report.h"
#include "tst/nangate45_fixture.h"
#include "tst/physical_builder.h"
#include "utl/Logger.h"
#include "web/heatMap.h"

namespace web {
namespace {

// Helper: parse a JSON literal into a boost::json::object for tests.
boost::json::object parseObj(std::string_view json)
{
  return boost::json::parse(json).as_object();
}

// Fixed tile dimensions produced by TileGenerator (kTileSizeInPixel).
constexpr int kTileSize = 256;
// Square die side used by the tile-seam tests (DBU; 45 um at 2000 dbu/um).
constexpr int kSeamDieSide = 90000;

// The (CSS tile size, device pixel ratio) pairs the viewer actually asks for.
//
// A tile's CSS box is a whole number of device pixels only when the two
// multiply out whole, which is why the viewer uses 240 rather than 256 (see
// TILE_SIZE_CSS in tile-request.js).  The ratios are real ones: display
// scaling, browser zoom, and the two multiplied.  1.6666666269302368 is
// verbatim from the display the tile seams were reported on — a float32 5/3,
// which is why nothing here can be asserted bit-exactly.
//
// Rendering is checked across all of them because every dpr bug in this
// pipeline was invisible at 1 and 2 and only appeared at a fractional ratio.
struct DprCase
{
  int css_tile_size;
  double dpr;
  const char* what;
};

constexpr DprCase kDprCases[] = {
    {.css_tile_size = 240, .dpr = 1.0, .what = "no scaling"},
    {.css_tile_size = 240, .dpr = 1.25, .what = "125% display"},
    {
        .css_tile_size = 240,
        .dpr = 1.3333333333333333,
        .what = "133%, or 166% at 80% zoom",
    },
    {.css_tile_size = 240, .dpr = 1.5, .what = "150% display"},
    {
        .css_tile_size = 240,
        .dpr = 1.6666666269302368,
        .what = "166% display -- the reported case",
    },
    {.css_tile_size = 240, .dpr = 1.75, .what = "175% display"},
    {.css_tile_size = 240, .dpr = 2.0, .what = "200%"},
    {.css_tile_size = 240, .dpr = 3.0, .what = "300%"},
    // The size a static report bakes its tiles at, which the viewer keeps.
    {.css_tile_size = 256, .dpr = 1.0, .what = "static report"},
};

// What the client asks the server to render for a case: the exact device-pixel
// square the tile will occupy, from the REAL ratio (mirrors tileDevicePx()).
int tilePxFor(const DprCase& c)
{
  return static_cast<int>(std::lround(c.css_tile_size * c.dpr));
}

enum class Axis
{
  kColumn,
  kRow,
};

// Minimal concrete heat map with a single populated bin, used to exercise
// number rendering across tile boundaries (issue #10925).  getBounds() returns
// the block bbox passed by the caller (which the tests align to a tile seam);
// the tile grid uses TileGenerator::getBounds(), which adds a symmetric
// pin-label margin, so the seam stays at the bbox center where the bin sits.
class BoundaryHeatMap : public web::HeatMapDataSource
{
 public:
  BoundaryHeatMap(utl::Logger* logger,
                  const odb::Rect& bounds,
                  const odb::Rect& cell)
      : web::HeatMapDataSource(logger,
                               "Boundary HM",
                               "BoundaryHM",
                               "BoundaryHM"),
        bounds_(bounds),
        cell_(cell)
  {
  }

  odb::Rect getBounds() const override { return bounds_; }

  // The label text is hardcoded here, so the numeric bin value is arbitrary --
  // it only needs to mark the bin populated (see populateMap).
  std::string formatValue(double /*value*/, bool /*legend*/) const override
  {
    return "29.89";
  }

 protected:
  bool populateMap() override
  {
    // A sub-rectangle strictly inside the target bin, so addToMap (which marks
    // every bin returned by getMapView, including zero-overlap neighbors)
    // populates only that single bin.  The value is arbitrary (see
    // formatValue).
    addToMap(odb::Rect(cell_.xMin() + 1,
                       cell_.yMin() + 1,
                       cell_.xMax() - 1,
                       cell_.yMax() - 1),
             1.0);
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

 private:
  odb::Rect bounds_;
  odb::Rect cell_;
};

// Return the set of columns (Axis::kColumn) or rows (Axis::kRow) where two RGBA
// tile buffers differ.  Toggling "show numbers" leaves the bin fill untouched,
// so the diff isolates the rendered text pixels regardless of the fill color.
std::set<int> textPixels(const std::vector<unsigned char>& a,
                         const std::vector<unsigned char>& b,
                         Axis axis)
{
  EXPECT_EQ(a.size(), b.size());
  std::set<int> result;
  const size_t num_pixels = std::min(a.size(), b.size()) / 4;
  for (size_t p = 0; p < num_pixels; ++p) {
    const size_t i = p * 4;
    if (std::memcmp(&a[i], &b[i], 4) != 0) {
      result.insert(axis == Axis::kColumn ? static_cast<int>(p % kTileSize)
                                          : static_cast<int>(p / kTileSize));
    }
  }
  return result;
}

// Sub-pixel x of a vertical coverage edge along `row`: the total UNCOVERED area
// to the left of it, in pixels.  For a monotone left-to-right transition that
// integral *is* the edge position, whatever the reconstruction filter spreads
// over the pixels either side of it — a normalized filter preserves total
// coverage.  The row must be fully covered at its right end; the alpha there is
// taken as the "covered" reference, so a fill drawn at any constant alpha
// works.
double coverageEdgeX(const std::vector<unsigned char>& rgba,
                     const int dim,
                     const int row)
{
  const size_t base = static_cast<size_t>(row) * dim * 4;
  const double full = rgba[base + static_cast<size_t>(dim - 1) * 4 + 3];
  EXPECT_GT(full, 0.0) << "row " << row << " is not covered at its right edge";
  if (full <= 0.0) {
    return -1.0;
  }
  double uncovered = 0.0;
  for (int x = 0; x < dim; ++x) {
    const double a = rgba[base + static_cast<size_t>(x) * 4 + 3];
    uncovered += 1.0 - std::min(1.0, a / full);
  }
  return uncovered;
}

// Columns of `row` with any coverage at all.  Used where the fill is a faint
// wash under an opaque border (overlay highlights are alpha 30 with an alpha
// 255 outline), which defeats an alpha-weighted integral -- the border would
// count for eight times the fill it encloses.
int coveredColumns(const std::vector<unsigned char>& rgba,
                   const int dim,
                   const int row)
{
  const size_t base = static_cast<size_t>(row) * dim * 4;
  int covered = 0;
  for (int x = 0; x < dim; ++x) {
    if (rgba[base + static_cast<size_t>(x) * 4 + 3] > 0) {
      covered++;
    }
  }
  return covered;
}

using Rgba = std::array<unsigned char, 4>;

// The `n` pixels of a straight line through an RGBA image: `n` steps of
// `stride` pixels from pixel `first`.
std::vector<Rgba> linePixels(const std::vector<unsigned char>& rgba,
                             const size_t first,
                             const size_t stride,
                             const size_t n)
{
  std::vector<Rgba> line;
  for (size_t i = 0; i < n; ++i) {
    const size_t p = (first + i * stride) * 4;
    line.push_back({rgba[p], rgba[p + 1], rgba[p + 2], rgba[p + 3]});
  }
  return line;
}

// The middle row of a `width` x `height` RGBA image, left to right.
std::vector<Rgba> middleRow(const std::vector<unsigned char>& rgba,
                            const unsigned width,
                            const unsigned height)
{
  return linePixels(rgba, static_cast<size_t>(height / 2) * width, 1, width);
}

// The middle column of a `width` x `height` RGBA image, top to bottom.
std::vector<Rgba> middleColumn(const std::vector<unsigned char>& rgba,
                               const unsigned width,
                               const unsigned height)
{
  return linePixels(rgba, width / 2, width, height);
}

// Lengths of the runs of `color` along `line`, in order.
std::vector<int> colorRuns(const std::vector<Rgba>& line, const Rgba& color)
{
  std::vector<int> runs;
  int run = 0;
  for (const Rgba& px : line) {
    if (px == color) {
      run++;
    } else if (run > 0) {
      runs.push_back(run);
      run = 0;
    }
  }
  if (run > 0) {
    runs.push_back(run);
  }
  return runs;
}

// The non-transparent colors of an RGBA image, most frequent first.
std::vector<Rgba> opaqueColorsByCount(const std::vector<unsigned char>& rgba)
{
  std::map<Rgba, size_t> counts;
  for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
    if (rgba[i + 3] != 0) {
      counts[{rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]}]++;
    }
  }
  std::vector<std::pair<size_t, Rgba>> by_count;
  by_count.reserve(counts.size());
  for (const auto& [color, count] : counts) {
    by_count.emplace_back(count, color);
  }
  std::ranges::sort(by_count, std::greater{});
  std::vector<Rgba> colors;
  colors.reserve(by_count.size());
  for (const auto& [count, color] : by_count) {
    colors.push_back(color);
  }
  return colors;
}

// Covered width over columns [x0, x1) of `row`, in pixels: the coverage
// integral, normalized by the row's strongest alpha (the fill's own).
// Filter-independent for the same reason as coverageEdgeX.
double coveredWidthPx(const std::vector<unsigned char>& rgba,
                      const int dim,
                      const int row,
                      const int x0,
                      const int x1)
{
  const size_t base = static_cast<size_t>(row) * dim * 4;
  double full = 0.0;
  for (int x = 0; x < dim; ++x) {
    full = std::max(
        full, static_cast<double>(rgba[base + static_cast<size_t>(x) * 4 + 3]));
  }
  if (full <= 0.0) {
    return 0.0;
  }
  double covered = 0.0;
  for (int x = x0; x < x1; ++x) {
    covered += rgba[base + static_cast<size_t>(x) * 4 + 3] / full;
  }
  return covered;
}

constexpr double kPi = std::numbers::pi;

// Fraction of AC energy that sits in the moiré "beat band" (spatial periods
// 16..128 px), computed from the per-column and per-row alpha profiles (max of
// the two, so vertical/horizontal/diagonal beats are all caught).  A real beat
// concentrates energy at long periods → high fraction; a finely-resolved grid
// concentrates at short periods → low fraction.  This is the metric that
// distinguishes aliasing from legitimate detail (block-CV alone cannot).
double beatBandFraction1D(const std::vector<double>& sig)
{
  const int n = static_cast<int>(sig.size());
  if (n < 4) {
    return 0.0;
  }
  double mean = 0.0;
  for (const double v : sig) {
    mean += v;
  }
  mean /= n;
  double total = 0.0;
  double band = 0.0;
  for (int k = 1; k <= n / 2; ++k) {
    double re = 0.0;
    double im = 0.0;
    for (int x = 0; x < n; ++x) {
      const double ang = -2.0 * kPi * k * x / n;
      const double centered = sig[x] - mean;
      re += centered * std::cos(ang);
      im += centered * std::sin(ang);
    }
    const double power = re * re + im * im;
    total += power;
    const double period = static_cast<double>(n) / k;
    if (period >= 16.0 && period <= 128.0) {
      band += power;
    }
  }
  return total > 0.0 ? band / total : 0.0;
}

// Beat-band fraction measured over a sub-window of the tile.  Measuring a
// central macro-uniform window (rather than the whole tile) avoids the
// low-frequency envelope from the array's outer edge / surrounding empty
// margin, which would otherwise masquerade as a beat.  (x0,y0)-(x1,y1) half-
// open in pixels.
double beatFracWindow(const std::vector<unsigned char>& rgba,
                      int w,
                      int x0,
                      int y0,
                      int x1,
                      int y1)
{
  const int ww = x1 - x0;
  const int hh = y1 - y0;
  std::vector<double> cols(ww, 0.0);
  std::vector<double> rows(hh, 0.0);
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      const double a = rgba[(static_cast<size_t>(y) * w + x) * 4 + 3];
      cols[x - x0] += a;
      rows[y - y0] += a;
    }
  }
  for (double& v : cols) {
    v /= hh;
  }
  for (double& v : rows) {
    v /= ww;
  }
  return std::max(beatBandFraction1D(cols), beatBandFraction1D(rows));
}

// Coefficient of variation of per-block mean alpha.  High when the image has
// structure at the block scale (a resolved grid); ~0 for a uniform tint.
double blockAlphaCV(const std::vector<unsigned char>& rgba,
                    int w,
                    int h,
                    int block)
{
  std::vector<double> means;
  for (int by = 0; by + block <= h; by += block) {
    for (int bx = 0; bx + block <= w; bx += block) {
      double s = 0.0;
      for (int y = by; y < by + block; ++y) {
        for (int x = bx; x < bx + block; ++x) {
          s += rgba[(static_cast<size_t>(y) * w + x) * 4 + 3];
        }
      }
      means.push_back(s / (block * block));
    }
  }
  if (means.empty()) {
    return 0.0;
  }
  double mean = 0.0;
  for (const double v : means) {
    mean += v;
  }
  mean /= means.size();
  if (mean <= 0.0) {
    return 0.0;
  }
  double var = 0.0;
  for (const double v : means) {
    var += (v - mean) * (v - mean);
  }
  var /= means.size();
  return std::sqrt(var) / mean;
}

class TileGeneratorTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    // Nangate45Fixture gives us a chip + block with die area (0,0)-(1000,1000).
    // Enlarge to fit standard cells (Nangate45 LEF units = 2000, so
    // 100000 dbu = 50 um).
    block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  }

  // Create TileGenerator.  Call this after placing any instances so
  // that the block BBox (used by getBounds) is up to date.
  void makeTileGen()
  {
    tile_gen_ = std::make_unique<TileGenerator>(
        getDb(), /*sta=*/nullptr, getLogger());
  }

  // Shrink the die onto the placed content.  getBounds() covers the die area
  // too, so a test whose shapes sit in one corner of the fixture's 50 um die
  // would otherwise frame the whole die and render those shapes sub-pixel.
  // Call after placing content and before makeTileGen().
  void fitDieToContent() { block_->setDieArea(block_->getBBox()->getBox()); }

  // A metal1 power stripe on net VDD in block_.
  void addM1Stripe(const int x0, const int y0, const int x1, const int y1)
  {
    odb::dbTechLayer* m1 = getDb()->getTech()->findLayer("metal1");
    ASSERT_NE(m1, nullptr);
    odb::dbNet* vdd = odb::dbNet::create(block_, "VDD");
    vdd->setSigType(odb::dbSigType::POWER);
    odb::dbSWire* swire = odb::dbSWire::create(vdd, odb::dbWireType::ROUTED);
    odb::dbSBox::create(
        swire, m1, x0, y0, x1, y1, odb::dbWireShapeType::STRIPE);
  }

  // Decode a PNG byte vector into raw RGBA pixels.
  std::vector<unsigned char> decodePng(
      const std::vector<unsigned char>& png_data,
      unsigned& width,
      unsigned& height)
  {
    std::vector<unsigned char> pixels;
    unsigned err = lodepng::decode(pixels, width, height, png_data);
    EXPECT_EQ(err, 0u) << lodepng_error_text(err);
    return pixels;
  }

  // Return true if any pixel in the RGBA buffer has alpha > 0.
  static bool hasNonTransparentPixel(const std::vector<unsigned char>& rgba)
  {
    for (size_t i = 3; i < rgba.size(); i += 4) {
      if (rgba[i] > 0) {
        return true;
      }
    }
    return false;
  }

  // Whether the z=0 tile of layer draws anything.
  bool tileDrawn(const char* layer,
                 const TileVisibility& vis,
                 const std::set<uint32_t>* focus_net_ids = nullptr)
  {
    const auto png = tile_gen_->generateTile(
        layer, 0, 0, 0, vis, {}, {}, {}, {}, nullptr, nullptr, focus_net_ids);
    unsigned w = 0, h = 0;
    return hasNonTransparentPixel(decodePng(png, w, h));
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

  // Dark, mostly opaque pixels: the black outline Qt strokes around block and
  // pad names.  The label's own yellow never comes near it.
  static int countOutlinePixels(const std::vector<unsigned char>& rgba)
  {
    int count = 0;
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
      if (rgba[i] < 64 && rgba[i + 1] < 64 && rgba[i + 2] < 64
          && rgba[i + 3] > 128) {
        ++count;
      }
    }
    return count;
  }

  // What save_image composites for `vis` over getBounds(), at the z=0 tile's
  // resolution.
  std::vector<unsigned char> renderStack(const TileVisibility& vis,
                                         unsigned& w,
                                         unsigned& h)
  {
    const odb::Rect bounds = tile_gen_->getBounds();
    int iw = 0, ih = 0;
    auto px = tile_gen_->renderImageBuffer(
        bounds, 0, bounds.maxDXDY() / 256.0, vis, Color(), &iw, &ih);
    w = iw;
    h = ih;
    return px;
  }

  // A pin of a test master: boxes and/or one polygon on `layer`.
  struct TestPin
  {
    const char* name;
    const char* layer;
    std::vector<odb::Rect> boxes;
    std::vector<odb::Point> polygon;
  };

  // A master of `type` with an obstruction over its whole footprint on each of
  // `obs_layers`.  The fixture's LEF only carries standard cells.
  odb::dbMaster* makeBlockMaster(const char* name,
                                 const int w,
                                 const int h,
                                 const std::vector<const char*>& obs_layers,
                                 const odb::dbMasterType type
                                 = odb::dbMasterType::BLOCK,
                                 const std::vector<TestPin>& pins = {})
  {
    odb::dbMaster* master = odb::dbMaster::create(lib_, name);
    master->setType(type);
    master->setWidth(w);
    master->setHeight(h);
    for (const char* layer_name : obs_layers) {
      odb::dbTechLayer* layer = lib_->getTech()->findLayer(layer_name);
      EXPECT_NE(layer, nullptr) << layer_name;
      odb::dbBox::create(master, layer, 0, 0, w, h);
    }
    for (const TestPin& pin : pins) {
      odb::dbTechLayer* layer = lib_->getTech()->findLayer(pin.layer);
      EXPECT_NE(layer, nullptr) << pin.layer;
      odb::dbMPin* mpin = odb::dbMPin::create(odb::dbMTerm::create(
          master, pin.name, odb::dbIoType::INPUT, odb::dbSigType::SIGNAL));
      for (const odb::Rect& r : pin.boxes) {
        odb::dbBox::create(mpin, layer, r);
      }
      if (!pin.polygon.empty()) {
        odb::dbPolygon::create(mpin, layer, pin.polygon);
      }
      // Creation prepends; lefin restores the declared order the same way.
      odb::dbSet<odb::dbBox> geoms = mpin->getGeometry();
      if (geoms.reversible() && geoms.orderReversed()) {
        geoms.reverse();
      }
    }
    master->setFrozen();
    return master;
  }

  // A 40000 DBU square macro of `type` placed alone at the origin, with the die
  // fitted to it and the generator built and indexed.
  odb::dbInst* placeMacro(const char* inst_name,
                          const std::vector<const char*>& obs_layers,
                          const std::vector<TestPin>& pins = {},
                          const odb::dbMasterType type
                          = odb::dbMasterType::BLOCK)
  {
    const std::string master = "MACRO_" + std::to_string(++macro_count_);
    makeBlockMaster(master.c_str(), 40000, 40000, obs_layers, type, pins);
    odb::dbInst* inst = placeInst(master.c_str(), inst_name, 0, 0);
    fitDieToContent();
    makeTileGen();
    tile_gen_->eagerInit();
    return inst;
  }

  // One metal1 pin "A" over most of the macro: big enough at z=0 for Qt's
  // two-font-heights rule.
  void makeBigPinMacro()
  {
    placeMacro("macro",
               {},
               {
                   {
                       .name = "A",
                       .layer = "metal1",
                       .boxes = {odb::Rect(2000, 2000, 38000, 20000)},
                       .polygon = {},
                   },
               });
  }

  // Lit pixels of `rgba` outside `rect` (DBU) grown by one pixel.
  static int pixelsOutside(const std::vector<unsigned char>& rgba,
                           const odb::Rect& bounds,
                           const unsigned w,
                           const unsigned h,
                           const odb::Rect& rect)
  {
    constexpr unsigned kSize = static_cast<unsigned>(kTileSize);
    // A tile must have its fixed dimensions before indexing its RGBA pixels.
    if (w != kSize || h != kSize || rgba.size() != 4UL * kSize * kSize) {
      ADD_FAILURE() << "invalid decoded tile dimensions";
      return 0;
    }
    const int left = colOf(bounds, kSize, rect.xMin()) - 1;
    const int right = colOf(bounds, kSize, rect.xMax()) + 1;
    const int top = rowOf(bounds, kSize, kSize, rect.yMax()) - 1;
    const int bottom = rowOf(bounds, kSize, kSize, rect.yMin()) + 1;
    int outside = 0;
    for (int y = 0; y < kTileSize; ++y) {
      for (int x = 0; x < kTileSize; ++x) {
        const bool inside = x >= left && x <= right && y >= top && y <= bottom;
        if (!inside && rgba[4UL * (y * kSize + x) + 3] > 0) {
          ++outside;
        }
      }
    }
    return outside;
  }

  // Render the layer stack twice, with and without the shapes `cover` turns
  // on, and report how many of the label's solid pixels they washed out.
  //
  // The cover shows up in the blue channel: the label over a hatch line or an
  // obstruction stays strongly yellow (min(R,G) - B ~ 210), while a hatch line
  // or an obstruction over the label flattens it.  Alpha is only tested for
  // "mostly covered" because a glyph's anti-aliased pixels come back below the
  // 220 the label colour carries.
  struct LabelWash
  {
    int label_px = 0;
    int washed_out = 0;
    int min_yellowness = 255;
    std::vector<unsigned char> hatched;
    unsigned w = 0;
    unsigned h = 0;
  };

  // No pin or obstruction shapes on the tech layers, so only the cover under
  // test can reach the label.
  static TileVisibility labelOnlyVis()
  {
    TileVisibility vis;
    vis.blockages = false;
    vis.inst_pins = false;
    return vis;
  }

  // Pin names alone: the instance names share _inst_labels.
  static TileVisibility pinNamesOnlyVis()
  {
    TileVisibility vis;
    vis.inst_names = false;
    vis.inst_pin_names = true;
    return vis;
  }

  // The z=0 _inst_labels tile.
  std::vector<unsigned char> labelsTile(const TileVisibility& vis)
  {
    return tile_gen_->generateTile("_inst_labels", 0, 0, 0, vis);
  }

  // A label crossing a tile seam lands alike in both tiles: the stitched pair
  // matches the same label drawn whole in one tile at the same sub-pixel
  // phase.  The instance's name, or with `pin_name` its one pin's.
  void expectLabelLandsTheSameAcrossASeam(const bool pin_name)
  {
    block_->setDieArea(odb::Rect(0, 0, 200000, 200000));
    makeTileGen();
    const odb::Rect bounds = tile_gen_->getBounds();
    // At z=2 a tile spans a quarter of the bounds in 256 px, so half a tile is
    // a whole 128 px shift as long as it is a whole number of DBU.
    ASSERT_EQ(bounds.maxDXDY() % 8, 0);
    const int tile_dbu = bounds.maxDXDY() / 4;
    const int half_tile = tile_dbu / 2;
    // Tile column 1, row 1 from the bottom (Leaflet row 2); the macro starts a
    // fraction of a pixel past 5/8 of the column, so its name crosses into
    // column 2.
    const int x0 = bounds.xMin() + tile_dbu + tile_dbu * 5 / 8 + 37;
    const int y0 = bounds.yMin() + tile_dbu + tile_dbu / 4;

    // Tiles 1 and 2 of Leaflet row 2, side by side.
    const auto stitch = [&](unsigned& w, unsigned& h) {
      makeTileGen();
      tile_gen_->eagerInit();
      EXPECT_EQ(tile_gen_->getBounds(), bounds);
      const TileVisibility vis
          = pin_name ? pinNamesOnlyVis() : TileVisibility{};
      unsigned left_w = 0, left_h = 0, right_w = 0, right_h = 0;
      const auto left
          = decodePng(tile_gen_->generateTile("_inst_labels", 2, 1, 2, vis),
                      left_w,
                      left_h);
      const auto right
          = decodePng(tile_gen_->generateTile("_inst_labels", 2, 2, 2, vis),
                      right_w,
                      right_h);
      constexpr unsigned kSize = static_cast<unsigned>(kTileSize);
      // Both decoded tiles must fit the fixed-size stitched image.
      if (left_w != kSize || left_h != kSize || right_w != kSize
          || right_h != kSize || left.size() != 4UL * kSize * kSize
          || right.size() != 4UL * kSize * kSize) {
        ADD_FAILURE() << "invalid decoded tile dimensions";
        return std::vector<unsigned char>{};
      }
      w = h = kSize;
      std::vector<unsigned char> out(8UL * w * h);
      for (unsigned y = 0; y < h; ++y) {
        std::memcpy(&out[8UL * y * w], &left[4UL * y * w], 4UL * w);
        std::memcpy(&out[8UL * y * w + 4UL * w], &right[4UL * y * w], 4UL * w);
      }
      return out;
    };

    // Widths a fraction of a pixel apart, so the rounded box takes both
    // parities.
    for (int i = 0; i < 6; ++i) {
      const std::string master = "SEAM_MACRO_" + std::to_string(i);
      const int width = 40000 + 61 * i;
      std::vector<TestPin> pins;
      if (pin_name) {
        pins.push_back({
            .name = "a_long_pin_name_to_label",
            .layer = "metal1",
            .boxes = {odb::Rect(0, 5000, width, 15000)},
            .polygon = {},
        });
      }
      makeBlockMaster(
          master.c_str(), width, 20000, {}, odb::dbMasterType::BLOCK, pins);
      odb::dbInst* inst
          = placeInst(master.c_str(), "a_long_instance_name_to_label", x0, y0);
      SCOPED_TRACE(master);
      unsigned w = 0, h = 0;
      const auto across = stitch(w, h);
      inst->setLocation(x0 + half_tile, y0);
      const auto inside = stitch(w, h);
      odb::dbInst::destroy(inst);
      if (across.size() != 8UL * kTileSize * kTileSize
          || inside.size() != 8UL * kTileSize * kTileSize) {
        ADD_FAILURE() << "invalid stitched tile size";
        return;
      }
      ASSERT_EQ(w, 256u);

      int lit = 0;
      int mismatched = 0;
      for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 128; x < 2 * w; ++x) {
          const size_t a = 4UL * (y * 2 * w + x - 128);
          const size_t b = 4UL * (y * 2 * w + x);
          lit += across[a + 3] > 0;
          mismatched += std::memcmp(&across[a], &inside[b], 4) != 0;
        }
      }
      ASSERT_GT(lit, 100) << "precondition: the label is drawn";
      EXPECT_EQ(mismatched, 0);
    }
  }

  LabelWash measureLabelWash(bool TileVisibility::* cover
                             = &TileVisibility::placement_blockages,
                             const TileVisibility& base_vis = labelOnlyVis())
  {
    LabelWash out;
    TileVisibility vis = base_vis;
    vis.inst_names = true;

    unsigned pw = 0, ph = 0;
    vis.*cover = false;
    const auto plain = renderStack(vis, pw, ph);
    vis.*cover = true;
    out.hatched = renderStack(vis, out.w, out.h);
    EXPECT_EQ(pw, out.w);
    EXPECT_EQ(ph, out.h);

    for (size_t i = 0; i + 3 < plain.size() && i + 3 < out.hatched.size();
         i += 4) {
      const bool solid_label = plain[i] > 200 && plain[i + 1] > 200
                               && plain[i + 2] < 40 && plain[i + 3] > 128;
      if (!solid_label) {
        continue;
      }
      ++out.label_px;
      const int yellowness = std::min<int>(out.hatched[i], out.hatched[i + 1])
                             - out.hatched[i + 2];
      out.min_yellowness = std::min(out.min_yellowness, yellowness);
      if (yellowness < 100) {
        ++out.washed_out;
      }
    }
    return out;
  }

  static void expectLabelSurvived(const LabelWash& wash,
                                  const int min_label_px = 150)
  {
    ASSERT_GT(wash.label_px, min_label_px)
        << "precondition: the label must be large enough to meet several "
           "covering shapes; only "
        << wash.label_px << " solid pixels";
    EXPECT_EQ(wash.washed_out, 0)
        << wash.washed_out << " of " << wash.label_px
        << " label pixels were painted over by the covering shapes (weakest "
           "yellowness "
        << wash.min_yellowness << ")";
  }

  // True if the RGBA pixel at `p` carries the die/core outline colour.  Alpha
  // is NOT checked because edge pixels can come back with partial coverage
  // while the RGB stays kOutlineGray.  Read from the shared
  // constant rather than spelled out, so the renderer cannot drift from it.
  static bool isOutlineGray(const unsigned char* p)
  {
    return p[0] == kOutlineGray.r && p[1] == kOutlineGray.g
           && p[2] == kOutlineGray.b;
  }

  // True if any visible pixel isn't part of the always-on die/core outline
  // drawn on the _instances pass.
  static bool hasNonOutlinePixel(const std::vector<unsigned char>& rgba)
  {
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
      if (rgba[i + 3] == 0) {
        continue;
      }
      if (!isOutlineGray(&rgba[i])) {
        return true;
      }
    }
    return false;
  }

  // True if any pixel carries the green of a row/site outline (row_color in
  // renderTileBuffer).  Distinguishes them from the neutral gray die/core
  // outline, which a plain "is anything drawn" check cannot: the outline is
  // always painted on the _instances pass, so it satisfies that check on its
  // own.  Tested by dominance rather than equality because the green blends
  // with whatever it crosses.
  static bool hasRowColorPixel(const std::vector<unsigned char>& rgba)
  {
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
      if (rgba[i + 3] == 0) {
        continue;
      }
      if (rgba[i + 1] > rgba[i] + 10 && rgba[i + 1] > rgba[i + 2] + 10) {
        return true;
      }
    }
    return false;
  }

  // DBU -> tile pixel, for the tile the generator produced at some zoom.  The
  // scale (bounds.maxDXDY() spread over the tile's width) and the Y flip are
  // the tile georeference; keeping one copy means a change to it breaks the
  // tests loudly instead of leaving them measuring the wrong pixel.
  // Unclamped: callers that inset or window around the result need to see
  // out-of-range values before they clamp.
  static int colOf(const odb::Rect& bounds, unsigned w, int dbu)
  {
    const double dbu_per_px = static_cast<double>(bounds.maxDXDY()) / w;
    return static_cast<int>((dbu - bounds.xMin()) / dbu_per_px);
  }

  static int rowOf(const odb::Rect& bounds, unsigned w, unsigned h, int dbu)
  {
    const double dbu_per_px = static_cast<double>(bounds.maxDXDY()) / w;
    return static_cast<int>((h - 1) - (dbu - bounds.yMin()) / dbu_per_px);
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

  // Create a BTerm on an existing net (for net-type filtering tests).
  void makeBTermOnNet(const char* name,
                      odb::dbNet* net,
                      const char* layer_name,
                      int x,
                      int y,
                      int w,
                      int h)
  {
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, name);
    bterm->setIoType(odb::dbIoType::INPUT);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbTechLayer* layer = getDb()->getTech()->findLayer(layer_name);
    ASSERT_NE(layer, nullptr);
    odb::dbBox::create(bpin, layer, x, y, x + w, y + h);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  }

  // Build a square design whose z=1 tile seam is centered on the die, attach a
  // single-bin heat map (bin grid over the block bbox) whose populated bin is
  // `cell`, and stash it in heatmap_.  Invoke via ASSERT_NO_FATAL_FAILURE so a
  // geometry-assert failure aborts the caller.
  void buildSeamDesign(const odb::Rect& cell)
  {
    odb::dbMaster* master = lib_->findMaster("BUF_X16");
    ASSERT_NE(master, nullptr);
    const int w = master->getWidth();
    const int h = master->getHeight();
    block_->setDieArea(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide));
    placeInst("BUF_X16", "buf_ll", 0, 0);
    placeInst("BUF_X16", "buf_ur", kSeamDieSide - w, kSeamDieSide - h);

    makeTileGen();
    // The bin grid uses the (clean) block bbox; the tile grid uses getBounds(),
    // which adds a symmetric pin-label margin, so both seams stay at the bbox
    // center -- where the target bin is centered -- and bins/tiles agree there.
    const odb::Rect blk = block_->getBBox()->getBox();
    ASSERT_EQ(blk.xMin(), 0);
    ASSERT_EQ(blk.yMin(), 0);
    ASSERT_EQ(blk.xMax(), kSeamDieSide);
    ASSERT_EQ(blk.yMax(), kSeamDieSide);
    const odb::Rect bounds = tile_gen_->getBounds();
    ASSERT_EQ(bounds.dx(), bounds.dy());  // square => seams at center...
    ASSERT_EQ(bounds.xMin() + bounds.xMax(), kSeamDieSide);  // ...x = kSide/2
    ASSERT_EQ(bounds.yMin() + bounds.yMax(), kSeamDieSide);  // ...y = kSide/2

    heatmap_ = std::make_unique<BoundaryHeatMap>(getLogger(), blk, cell);
    heatmap_->setChip(chip_);
    heatmap_->setGridSizes(15.0, 15.0);  // 15 um bins -> 30000 DBU (3x3 grid)
    // Never gate the bin out of the visible map on value range.
    heatmap_->setDrawBelowRangeMin(true);
    heatmap_->setDrawAboveRangeMax(true);
  }

  // Render tile (zoom,x,y) of heatmap_ with numbers on and off and return the
  // columns/rows (per `axis`) whose pixels the label adds.
  std::set<int> seamTextPixels(int zoom, int x, int y, Axis axis)
  {
    unsigned width = 0;
    unsigned height = 0;
    heatmap_->setShowNumbers(true);
    const std::vector<unsigned char> on = decodePng(
        tile_gen_->generateHeatMapTile(*heatmap_, zoom, x, y), width, height);
    heatmap_->setShowNumbers(false);
    const std::vector<unsigned char> off = decodePng(
        tile_gen_->generateHeatMapTile(*heatmap_, zoom, x, y), width, height);
    return textPixels(on, off, axis);
  }

  // Create an IO pin (net+bterm+bpin box on metal1) carrying one
  // dbAccessPoint at (2000,2000) with access granted.  Returns nullptr
  // if metal1 is missing.
  odb::dbAccessPoint* makeMetal1AccessPoint()
  {
    odb::dbNet* net = odb::dbNet::create(block_, "ap_pin");
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, "ap_pin");
    bterm->setIoType(odb::dbIoType::INPUT);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
    if (!metal1) {
      return nullptr;
    }
    odb::dbBox::create(bpin, metal1, 1900, 1900, 2100, 2100);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbAccessPoint* ap = odb::dbAccessPoint::create(bpin);
    ap->setPoint(odb::Point(2000, 2000));
    ap->setLayer(metal1);
    ap->setAccess(true, odb::dbDirection::EAST);
    return ap;
  }

  std::unique_ptr<TileGenerator> tile_gen_;
  int macro_count_ = 0;
  std::unique_ptr<BoundaryHeatMap> heatmap_;
};

// The overlay PNG goes over the browser's tiles, so no kind of cell may show
// through it.
TEST(OverlayVisibilityTest, HidesEveryInstanceCategory)
{
  const TileVisibility vis = overlayOnlyVisibility();
  for (int cat = static_cast<int>(InstCategory::kStdCells);
       cat <= static_cast<int>(InstCategory::kStdOther);
       ++cat) {
    EXPECT_FALSE(vis.isCategoryVisible(static_cast<InstCategory>(cat))) << cat;
  }
}

TEST_F(TileGeneratorTest, HasStaFalseWhenNull)
{
  makeTileGen();
  EXPECT_FALSE(tile_gen_->hasSta());
}

TEST_F(TileGeneratorTest, GetBoundsReflectsInstances)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  odb::Rect bounds = tile_gen_->getBounds();
  // Bounds should encompass the placed instance.
  EXPECT_GT(bounds.dx(), 0);
  EXPECT_GT(bounds.dy(), 0);
  EXPECT_LE(bounds.xMin(), 10000);
  EXPECT_LE(bounds.yMin(), 10000);
}

TEST_F(TileGeneratorTest, BoundsIncludeLabelMargin)
{
  // Place instances to fill the BBox across the die.
  placeInst("BUF_X16", "buf_ll", 0, 0);
  placeInst("BUF_X16", "buf_ur", 90000, 90000);

  // Create a BTerm pin at the right die edge.
  const char* pin_name = "my_long_pin_name";
  odb::dbNet* net = odb::dbNet::create(block_, pin_name);
  odb::dbBTerm* bterm = odb::dbBTerm::create(net, pin_name);
  bterm->setIoType(odb::dbIoType::INPUT);
  odb::dbBPin* bpin = odb::dbBPin::create(bterm);
  odb::dbTechLayer* m1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(m1, nullptr);
  // Place at right die edge (x=99800..100000).
  odb::dbBox::create(bpin, m1, 99800, 50000, 100000, 50200);
  bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  makeTileGen();
  const odb::Rect die = block_->getDieArea();
  const odb::Rect bounds = tile_gen_->getBounds();

  // The margin should be larger than just the pin marker size,
  // because it now accounts for the label text width.
  const int pin_max = tile_gen_->getPinMaxSize();
  const int margin = bounds.xMax() - die.xMax();
  EXPECT_GT(margin, pin_max);
}

// The request path quantizes dpr into [1, 3] before it ever reaches the
// generator, but generateTile() takes it as a plain argument, and several
// derived quantities are unsafe at zero -- a zero font height, a zero hatch
// period, and latticeAnchor()'s modulo by that period.  So the generator
// clamps too, and a caller that skips the request path still gets a tile
// rendered at the nearest supported ratio instead of a crash.
TEST_F(TileGeneratorTest, OutOfRangeDprIsClampedNotHonored)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  const auto tile_at = [&](double dpr) {
    return tile_gen_->generateTile("_instances",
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
                                   dpr);
  };

  unsigned w = 0, h = 0;
  auto baseline = decodePng(tile_at(1.0), w, h);
  ASSERT_GT(w, 0u);
  const unsigned baseline_px = w;

  // Below the range, and degenerate values, all render as dpr 1.
  for (const double dpr : {0.001, 0.5, 0.0, -1.0}) {
    SCOPED_TRACE(dpr);
    unsigned dw = 0, dh = 0;
    auto pixels = decodePng(tile_at(dpr), dw, dh);
    EXPECT_EQ(dw, baseline_px);
    EXPECT_EQ(pixels, baseline);
  }

  // Above the range it saturates rather than scaling without bound.
  unsigned hw = 0, hh = 0;
  decodePng(tile_at(1000.0), hw, hh);
  EXPECT_EQ(hw, baseline_px * 3);
}

// Issue #11280: a floorplan holding one macro in a corner of a much larger die
// framed on the macro, because dbBlock::getBBox() covers the placed SHAPES and
// not the die.  Qt's LayoutViewer::getBounds() merges the die area; so must
// this one.
TEST_F(TileGeneratorTest, BoundsCoverDieAreaWhenContentIsSmaller)
{
  placeInst("BUF_X16", "lone", 90000, 90000);
  makeTileGen();

  const odb::Rect die = block_->getDieArea();
  const odb::Rect bbox = block_->getBBox()->getBox();
  ASSERT_LT(bbox.dx(), die.dx()) << "precondition: content smaller than die";

  const odb::Rect bounds = tile_gen_->getBounds();
  EXPECT_LE(bounds.xMin(), die.xMin());
  EXPECT_LE(bounds.yMin(), die.yMin());
  EXPECT_GE(bounds.xMax(), die.xMax());
  EXPECT_GE(bounds.yMax(), die.yMax());
}

// Issue #11338: getBounds() reserves room for the pin labels that hang outward
// from the die edge, because the tile grid is clamped to it and labels outside
// would have no tiles.  That margin must not reach the zoom-to-fit box, or the
// design is framed with it as dead space around the design.
TEST_F(TileGeneratorTest, FitBoundsExcludesThePinLabelMargin)
{
  placeInst("BUF_X16", "inst", 0, 0);
  // A long name, so the label margin is large enough to be unmistakable.
  makeBTermAtEdge("a_deliberately_long_pin_name", "metal1", 0, 40000, 200, 200);
  makeTileGen();

  const odb::Rect fit = tile_gen_->getFitBounds();
  const odb::Rect geo = tile_gen_->getBounds();

  // The fit box is the design proper: the die, as Qt's LayoutViewer::getBounds
  // returns it.
  const odb::Rect die = block_->getDieArea();
  EXPECT_LE(fit.xMin(), die.xMin());
  EXPECT_LE(fit.yMin(), die.yMin());
  EXPECT_GE(fit.xMax(), die.xMax());
  EXPECT_GE(fit.yMax(), die.yMax());

  // The georeference rect is that box grown by the same margin on all four
  // sides -- which is what the tiles need and the fit must not carry.
  const int margin = fit.xMin() - geo.xMin();
  EXPECT_GT(margin, 0) << "precondition: this design has a label margin";
  EXPECT_EQ(geo.xMax() - fit.xMax(), margin);
  EXPECT_EQ(fit.yMin() - geo.yMin(), margin);
  EXPECT_EQ(geo.yMax() - fit.yMax(), margin);
}

// The margin scales with the longest pin name, so the georeference rect grows
// as names get longer.  The framing rect must not move with them at all --
// that is the whole point of keeping the two apart.
TEST_F(TileGeneratorTest, FitBoundsIsIndifferentToPinNameLength)
{
  placeInst("BUF_X16", "inst", 0, 0);
  makeBTermAtEdge("s", "metal1", 0, 40000, 200, 200);
  makeTileGen();
  const odb::Rect short_fit = tile_gen_->getFitBounds();
  const odb::Rect short_geo = tile_gen_->getBounds();

  makeBTermAtEdge(
      "a_very_much_longer_pin_name_indeed", "metal1", 0, 50000, 200, 200);
  makeTileGen();

  EXPECT_EQ(tile_gen_->getFitBounds(), short_fit);
  EXPECT_LT(tile_gen_->getBounds().xMin(), short_geo.xMin());
}

// The consequence of the bug above, and the one the reporter saw: the tile
// grid is georeferenced on getBounds() and its indices are clamped to it, so
// die area outside those bounds had no tiles at all and simply went missing.
TEST_F(TileGeneratorTest, DieOutlineFarFromContentIsRasterized)
{
  // One instance in the upper-right corner; the die's lower-left corner is as
  // far from it as this fixture allows.
  placeInst("BUF_X16", "lone", 90000, 90000);
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  auto png = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  // Both dimensions: they bound the std::clamp ranges below, which need
  // lo <= hi.
  ASSERT_GT(w, 0u);
  ASSERT_GT(h, 0u);

  // Sample where the die's lower-left corner lands at z=0.
  const odb::Rect bounds = tile_gen_->getBounds();
  const odb::Rect die = block_->getDieArea();
  const auto col_of = [&](int dbu) {
    return static_cast<unsigned>(
        std::clamp(colOf(bounds, w, dbu), 0, static_cast<int>(w) - 1));
  };
  const auto row_of = [&](int dbu) {
    return static_cast<unsigned>(
        std::clamp(rowOf(bounds, w, h, dbu), 0, static_cast<int>(h) - 1));
  };

  // The outline is a hairline that antialiasing spreads a pixel or two, so
  // accept a hit anywhere in a small window around the corner.
  const auto drawn_near = [&](unsigned cx, unsigned cy) {
    for (unsigned y = (cy > 2 ? cy - 2 : 0); y <= std::min(cy + 2, h - 1);
         ++y) {
      for (unsigned x = (cx > 2 ? cx - 2 : 0); x <= std::min(cx + 2, w - 1);
           ++x) {
        if (pixels[4UL * (y * w + x) + 3] > 0) {
          return true;
        }
      }
    }
    return false;
  };

  EXPECT_TRUE(drawn_near(col_of(die.xMin()), row_of(die.yMin() + die.dy() / 2)))
      << "the die's left edge must be rasterized, not clipped away";
  EXPECT_TRUE(drawn_near(col_of(die.xMin() + die.dx() / 2), row_of(die.yMin())))
      << "the die's bottom edge must be rasterized, not clipped away";
}

// Qt draws a diagonal across the master's origin corner
// (drawInstanceOutlines), which is what tells a flipped instance from an
// unflipped one.  The tag rides the instance transform, so R0 puts it at the
// bottom-left of the footprint and MX at the top-left.
//
// Renders the instance alone: the hatch and the name would both put ink in the
// interior, and the tag is the only thing left that can.
TEST_F(TileGeneratorTest, OrientationTagMarksTheMasterOrigin)
{
  odb::dbInst* inst
      = placeInst("BUF_X16", "a_long_instance_name_to_label", 0, 0);

  TileVisibility vis;
  vis.placement_blockages = false;
  vis.inst_names = false;

  // Counts interior ink per half of the footprint, ignoring a 3 px frame so
  // the instance outline itself is never sampled.
  const std::pair<odb::dbOrientType, bool> cases[]
      = {{odb::dbOrientType::R0, true}, {odb::dbOrientType::MX, false}};
  for (const auto& [orient, expect_bottom] : cases) {
    SCOPED_TRACE(odb::dbOrientType(orient).getString());
    inst->setOrient(orient);
    fitDieToContent();
    makeTileGen();
    tile_gen_->eagerInit();

    auto png = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
    unsigned w = 0, h = 0;
    auto pixels = decodePng(png, w, h);
    ASSERT_GT(w, 16u);

    const odb::Rect bounds = tile_gen_->getBounds();
    const odb::Rect box = inst->getBBox()->getBox();
    // Rows grow downwards, so the footprint's yMin is the LAST row.
    const int top = rowOf(bounds, w, h, box.yMax()) + 3;
    const int bottom = rowOf(bounds, w, h, box.yMin()) - 3;
    const int left = colOf(bounds, w, box.xMin()) + 3;
    const int right = colOf(bounds, w, box.xMax()) - 3;
    ASSERT_LT(top, bottom) << "footprint too small to sample";
    const int mid = (top + bottom) / 2;

    int ink_top = 0, ink_bottom = 0;
    for (int y = std::max(top, 0); y <= std::min<int>(bottom, h - 1); ++y) {
      for (int x = std::max(left, 0); x <= std::min<int>(right, w - 1); ++x) {
        if (pixels[4UL * (y * w + x) + 3] > 0) {
          if (y < mid) {
            ++ink_top;
          } else {
            ++ink_bottom;
          }
        }
      }
    }
    ASSERT_GT(ink_top + ink_bottom, 0) << "no orientation tag was drawn";
    EXPECT_EQ(ink_bottom > ink_top, expect_bottom);
  }
}

// Qt fills every visible instance with the placement-blockage hatch, in
// drawBlockages(), whether or not the design has a real dbBlockage — that is
// what makes a lone macro read as a solid object rather than an empty frame.
TEST_F(TileGeneratorTest, InstanceFootprintIsHatched)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  fitDieToContent();
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.inst_names = false;

  vis.placement_blockages = true;
  auto png_on = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels_on = decodePng(png_on, w, h);

  vis.placement_blockages = false;
  auto png_off = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  auto pixels_off = decodePng(png_off, w, h);

  // The hatch is many pixels; the outline and the tag under it are a handful.
  EXPECT_GT(countNonTransparentPixels(pixels_on),
            2 * countNonTransparentPixels(pixels_off))
      << "the instance footprint should be hatched when blockages are shown";
}

// Qt brushes blockages with Qt::BDiagPattern, whose lines run "/" -- up to the
// right.  Mirroring them to "\" is the same texture but not the same picture,
// and the two GUIs sit side by side in review screenshots.
TEST_F(TileGeneratorTest, BlockageHatchRunsUpToTheRightLikeQt)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  fitDieToContent();
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.inst_names = false;
  vis.placement_blockages = true;
  unsigned w = 0, h = 0;
  const auto px
      = decodePng(tile_gen_->generateTile("_instances", 0, 0, 0, vis), w, h);

  // Chase each lit pixel along both diagonals and keep the longest unbroken
  // run.  A "/" line runs its whole length up-to-the-right, while across the
  // other diagonal it is only as long as the band is wide -- a separation that
  // holds whatever the lattice period is, unlike counting neighbours, where a
  // band a quarter of the period wide already answers to both directions.
  const int iw = static_cast<int>(w);
  const int ih = static_cast<int>(h);
  const auto is_hatch = [&](int x, int y) {
    if (x < 0 || y < 0 || x >= iw || y >= ih) {
      return false;
    }
    const size_t i = 4UL * (static_cast<unsigned>(y) * w + x);
    // Any coverage counts: a 1 px line at 45 degrees need not leave a fully
    // covered pixel.  The hatch is the only neutral grey on this tile once the
    // outline is excluded.
    const bool neutral = px[i] == px[i + 1] && px[i + 1] == px[i + 2];
    return px[i + 3] > 0 && px[i] > 20 && neutral && !isOutlineGray(&px[i]);
  };
  const auto longest_run = [&](int dy) {
    int best = 0;
    for (int y = 0; y < ih; ++y) {
      for (int x = 0; x < iw; ++x) {
        if (!is_hatch(x, y) || is_hatch(x - 1, y - dy)) {
          continue;  // not the start of a run
        }
        int run = 0;
        while (is_hatch(x + run, y + run * dy)) {
          ++run;
        }
        best = std::max(best, run);
      }
    }
    return best;
  };
  const int up_right = longest_run(-1);
  const int down_right = longest_run(1);
  ASSERT_GT(up_right + down_right, 20) << "precondition: no hatch was drawn";
  EXPECT_GT(up_right, 3 * down_right)
      << "hatch runs the wrong way: longest run is " << up_right
      << " up-right vs " << down_right << " down-right";
}

// Qt paints instance names near the END of drawBlock, after drawBlockages, so
// a hatch line never crosses a label.  The web renderer must do the same.
TEST_F(TileGeneratorTest, BlockageHatchDoesNotCrossInstanceNames)
{
  placeInst("BUF_X16", "a_long_instance_name_to_label", 0, 0);
  fitDieToContent();
  makeTileGen();
  tile_gen_->eagerInit();

  expectLabelSurvived(measureLabelWash());
}

// Same rule for a standalone dbBlockage laid over the instance: Qt hatches
// every blockage before it labels any instance, so the label still wins.
TEST_F(TileGeneratorTest, StandaloneBlockageDoesNotCrossInstanceNames)
{
  odb::dbInst* inst
      = placeInst("BUF_X16", "a_long_instance_name_to_label", 0, 0);
  // A die a little larger than the instance, so the blockage reaches past the
  // instance footprint -- the two hatch sources cannot be confused -- while
  // the instance still fills enough of the tile to carry a long label.
  const odb::Rect box = inst->getBBox()->getBox();
  const odb::Rect die(box.xMin() - box.dx() / 10,
                      box.yMin() - box.dy() / 10,
                      box.xMax() + box.dx() / 10,
                      box.yMax() + box.dy() / 10);
  block_->setDieArea(die);
  odb::dbBlockage::create(block_, die);
  makeTileGen();
  tile_gen_->eagerInit();

  const LabelWash wash = measureLabelWash();
  expectLabelSurvived(wash);

  // The die margin the instance footprint does not reach: hatch there can only
  // have come from the standalone-blockage pass, so it keeps this test from
  // passing vacuously if that pass ever stops running.
  int margin_hatch = 0;
  const unsigned qx = wash.w / 8;
  for (unsigned y = 0; y < wash.h; ++y) {
    for (unsigned x = 0; x < qx; ++x) {
      const size_t i = 4UL * (y * wash.w + x);
      if (wash.hatched[i + 3] > 0 && !isOutlineGray(&wash.hatched[i])
          && wash.hatched[i] > 100) {
        ++margin_hatch;
      }
    }
  }
  EXPECT_GT(margin_hatch, 0)
      << "the standalone-blockage pass drew nothing; the test above proves "
         "nothing";
}

// A macro's name stays readable over its own obstructions: Qt paints names
// after every layer.
TEST_F(TileGeneratorTest, InstanceNameStaysAboveMasterObstructions)
{
  placeMacro("a_long_instance_name_to_label", {"metal1", "metal2", "metal3"});

  TileVisibility vis = labelOnlyVis();
  vis.placement_blockages = false;
  // The obstructions cover the whole macro, so every label pixel meets them;
  // a block's outlined name just has fewer pure-yellow pixels than a plain one.
  expectLabelSurvived(measureLabelWash(&TileVisibility::blockages, vis), 100);
}

// Instance names live on _inst_labels, not on the _instances tile.
TEST_F(TileGeneratorTest, InstanceNamesLeaveTheInstancesTile)
{
  placeInst("BUF_X16", "a_long_instance_name_to_label", 0, 0);
  fitDieToContent();
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility on;
  on.inst_names = true;
  TileVisibility off;
  off.inst_names = false;

  EXPECT_EQ(tile_gen_->generateTile("_instances", 0, 0, 0, on),
            tile_gen_->generateTile("_instances", 0, 0, 0, off))
      << "instance names must not be drawn on the _instances tile";
  EXPECT_FALSE(TileGenerator::isBlankTilePng(labelsTile(on)))
      << "_inst_labels should carry the instance name";
  EXPECT_TRUE(TileGenerator::isBlankTilePng(labelsTile(off)));
}

// Qt outlines block and pad names (drawTextInBBox strokes the text path black
// before filling it), which keeps them readable over the macro's own shapes.
TEST_F(TileGeneratorTest, BlockAndPadNamesGetQtOutline)
{
  for (const odb::dbMasterType::Value type :
       {odb::dbMasterType::BLOCK, odb::dbMasterType::PAD}) {
    const char* type_name = odb::dbMasterType(type).getString();
    SCOPED_TRACE(type_name);
    odb::dbInst* inst
        = placeMacro("a_long_instance_name_to_label", {}, {}, type);

    unsigned w = 0, h = 0;
    const auto px = decodePng(labelsTile(TileVisibility{}), w, h);
    EXPECT_GT(countOutlinePixels(px), 0) << "no black outline around the name";
    odb::dbInst::destroy(inst);
  }
}

// ... and leaves standard-cell names plain.
TEST_F(TileGeneratorTest, StdCellNamesStayPlain)
{
  placeInst("BUF_X16", "a_long_instance_name_to_label", 0, 0);
  fitDieToContent();
  makeTileGen();
  tile_gen_->eagerInit();

  unsigned w = 0, h = 0;
  const auto px = decodePng(labelsTile(TileVisibility{}), w, h);
  EXPECT_TRUE(hasNonTransparentPixel(px)) << "the name should be drawn";
  EXPECT_EQ(countOutlinePixels(px), 0)
      << "standard-cell names are not outlined";
}

TEST_F(TileGeneratorTest, GetLayers)
{
  makeTileGen();
  std::vector<std::string> layers = tile_gen_->getLayers();
  // getLayers() now returns every tech layer (all types) so the Implant/
  // Other categories and the saveReport prerender can cover them: Nangate45
  // has 10 routing + 9 cut plus poly/active (MASTERSLICE) and OVERLAP = 22,
  // ordered bottom-up starting at "poly" and ending at "OVERLAP".
  EXPECT_EQ(layers.size(), 22);
  EXPECT_EQ(layers.front(), "poly");
  EXPECT_EQ(layers.back(), "OVERLAP");
}

// The client's stack: the Implant folder (IMP), then Other (Nangate45's poly,
// active, OVERLAP), then the routing layers, each in tech order.
TEST_F(TileGeneratorTest, PaintOrderPutsCategoriesFirst)
{
  ASSERT_NE(odb::dbTechLayer::create(
                lib_->getTech(), "IMP", odb::dbTechLayerType::IMPLANT),
            nullptr);
  makeTileGen();
  const std::vector<PaintLayer> layers = tile_gen_->paintOrderLayers();
  ASSERT_EQ(layers.size(), 23);
  EXPECT_EQ(layers[0].layer, "IMP");
  EXPECT_EQ(layers[1].layer, "poly");
  EXPECT_EQ(layers[2].layer, "active");
  EXPECT_EQ(layers[3].layer, "OVERLAP");
  EXPECT_EQ(layers[4].layer, "metal1");
  EXPECT_EQ(layers[5].layer, "via1");
  EXPECT_EQ(layers.back().layer, "metal10");
  // A single die owns every row.
  for (const PaintLayer& entry : layers) {
    EXPECT_EQ(entry.chiplet, tile_gen_->chiplets().front().path);
  }
}

// save_image -web composites in that order: an OVERLAP obstruction over the
// whole macro stays under metal1's.
TEST_F(TileGeneratorTest, SaveImageStacksCategoriesUnderMetals)
{
  placeMacro("macro", {"OVERLAP", "metal1"});

  TileVisibility vis;
  vis.inst_names = false;
  vis.placement_blockages = false;
  int w = 0, h = 0;
  const auto px = tile_gen_->renderImageBuffer(
      tile_gen_->getBounds(), 64, 0, vis, Color(), &w, &h);
  ASSERT_GT(w, 0);
  const size_t centre = 4UL * ((h / 2) * w + w / 2);
  // metal1's obstruction is blue (126,126,255); on top it keeps red near 155,
  // where OVERLAP's near-white one on top would push it past 220.
  EXPECT_LT(px[centre], 190) << "OVERLAP is composited over metal1";
  EXPECT_GT(px[centre + 2], 240);
}

// Master obstructions take the layer colour's QColor::lighter(), as in
// RenderThread::drawInstanceShapes: metal4 (190,244,81) gives (235,255,196).
TEST_F(TileGeneratorTest, ObstructionsUseQtLighterColour)
{
  placeMacro("macro", {"metal4"});

  unsigned w = 0, h = 0;
  const auto px = decodePng(
      tile_gen_->generateTile("metal4", 0, 0, 0, TileVisibility{}), w, h);
  constexpr unsigned kSize = static_cast<unsigned>(kTileSize);
  // The fixed tile dimensions must match the decoded RGBA buffer.
  if (w != kSize || h != kSize || px.size() != 4UL * kSize * kSize) {
    ADD_FAILURE() << "invalid decoded tile dimensions";
    return;
  }
  const size_t centre = 4UL * ((kTileSize / 2) * kTileSize + kTileSize / 2);
  EXPECT_EQ(px[centre], 235);
  EXPECT_EQ(px[centre + 1], 255);
  EXPECT_EQ(px[centre + 2], 196);
  EXPECT_EQ(px[centre + 3], 180);
}

// Expected values from QColor itself.  Columns: input, lighter(), lighter(50),
// lighter(300).
TEST(ColorTest, LighterAndDarkerMatchQColor)
{
  struct Case
  {
    Color in, lighter, lighter50, lighter300;
  };
  // NOLINTBEGIN(modernize-use-designated-initializers)
  const Case cases[] = {
      {
          {0, 0, 254, 180},
          {126, 126, 255, 180},
          {0, 0, 127, 180},
          {255, 255, 255, 180},
      },
      {
          {254, 0, 0, 180},
          {255, 126, 126, 180},
          {127, 0, 0, 180},
          {255, 255, 255, 180},
      },
      {
          {9, 221, 0, 180},
          {84, 255, 76, 180},
          {4, 110, 0, 180},
          {255, 255, 255, 180},
      },
      {
          {190, 244, 81, 180},
          {235, 255, 196, 180},
          {95, 122, 40, 180},
          {255, 255, 255, 180},
      },
      {
          {222, 33, 96, 180},
          {255, 116, 162, 180},
          {111, 17, 48, 180},
          {255, 255, 255, 180},
      },
      {
          {32, 216, 253, 180},
          {157, 239, 255, 180},
          {16, 108, 126, 180},
          {255, 255, 255, 180},
      },
      {
          {253, 108, 160, 180},
          {255, 233, 241, 180},
          {126, 54, 80, 180},
          {255, 255, 255, 180},
      },
      {
          {117, 63, 194, 180},
          {175, 119, 255, 180},
          {58, 32, 97, 180},
          {255, 255, 255, 180},
      },
      {
          {128, 155, 49, 180},
          {192, 232, 74, 180},
          {64, 77, 24, 180},
          {255, 255, 255, 180},
      },
      {
          {234, 63, 252, 180},
          {249, 187, 255, 180},
          {117, 32, 126, 180},
          {255, 255, 255, 180},
      },
      {
          {9, 96, 19, 180},
          {14, 144, 29, 180},
          {5, 48, 10, 180},
          {57, 255, 80, 180},
      },
      {
          {214, 120, 239, 180},
          {250, 232, 255, 180},
          {107, 60, 119, 180},
          {255, 255, 255, 180},
      },
      {
          {192, 222, 164, 180},
          {255, 255, 255, 180},
          {96, 111, 82, 180},
          {255, 255, 255, 180},
      },
      {
          {110, 68, 107, 180},
          {165, 102, 160, 180},
          {55, 34, 53, 180},
          {255, 233, 253, 180},
      },
      {
          {126, 126, 255, 180},
          {253, 253, 255, 180},
          {63, 63, 127, 180},
          {255, 255, 255, 180},
      },
      {
          {255, 126, 126, 180},
          {255, 253, 253, 180},
          {127, 63, 63, 180},
          {255, 255, 255, 180},
      },
      {{4, 110, 0, 180}, {6, 165, 0, 180}, {2, 55, 0, 180}, {82, 255, 75, 180}},
      {
          {95, 122, 40, 180},
          {142, 183, 60, 180},
          {47, 61, 20, 180},
          {235, 255, 195, 180},
      },
      {
          {111, 17, 48, 180},
          {166, 25, 72, 180},
          {55, 8, 24, 180},
          {255, 117, 163, 180},
      },
      {
          {16, 108, 126, 180},
          {24, 162, 189, 180},
          {8, 54, 63, 180},
          {155, 239, 255, 180},
      },
      {
          {126, 54, 80, 180},
          {189, 81, 120, 180},
          {63, 27, 40, 180},
          {255, 232, 240, 180},
      },
      {
          {58, 32, 97, 180},
          {87, 48, 145, 180},
          {29, 16, 48, 180},
          {174, 120, 255, 180},
      },
      {
          {225, 255, 136, 180},
          {255, 255, 255, 180},
          {112, 127, 68, 180},
          {255, 255, 255, 180},
      },
      {
          {117, 32, 126, 180},
          {176, 48, 189, 180},
          {59, 16, 63, 180},
          {249, 188, 255, 180},
      },
      {
          {18, 192, 38, 180},
          {57, 255, 80, 180},
          {9, 96, 19, 180},
          {255, 255, 255, 180},
      },
      {
          {107, 60, 119, 180},
          {161, 90, 178, 180},
          {53, 30, 59, 180},
          {250, 231, 255, 180},
      },
      {
          {96, 111, 82, 180},
          {144, 166, 123, 180},
          {48, 55, 41, 180},
          {255, 255, 255, 180},
      },
      {
          {220, 136, 214, 180},
          {255, 233, 253, 180},
          {110, 68, 107, 180},
          {255, 255, 255, 180},
      },
      {{0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}},
      {
          {255, 255, 255, 255},
          {255, 255, 255, 255},
          {127, 127, 127, 255},
          {255, 255, 255, 255},
      },
      {
          {128, 128, 128, 100},
          {192, 192, 192, 100},
          {64, 64, 64, 100},
          {255, 255, 255, 100},
      },
      {
          {209, 191, 141, 180},
          {255, 249, 231, 180},
          {104, 95, 70, 180},
          {255, 255, 255, 180},
      },
  };
  // NOLINTEND(modernize-use-designated-initializers)
  for (const Case& c : cases) {
    SCOPED_TRACE(::testing::Message()
                 << int(c.in.r) << "," << int(c.in.g) << "," << int(c.in.b));
    EXPECT_EQ(c.in.lighter(), c.lighter);
    EXPECT_EQ(c.in.lighter(50), c.lighter50);
    EXPECT_EQ(c.in.darker(200), c.lighter50)
        << "lighter(50) is darker(200), as in Qt";
    EXPECT_EQ(c.in.lighter(300), c.lighter300);
    EXPECT_EQ(c.in.lighter(0), c.in) << "factor <= 0 is a no-op";
  }
}

// The per-layer "pattern" request field maps to TileVisibility::fill_pattern,
// with out-of-range values clamped to solid so a bad payload can't index
// outside the FillPattern enum.
TEST_F(TileGeneratorTest, FillPatternParsingClampsToEnum)
{
  // Absent → solid (the historical default).
  TileVisibility vis_default;
  vis_default.parseFromJson(parseObj(R"({})"));
  EXPECT_EQ(vis_default.fill_pattern, FillPattern::kSolid);

  // In-range values map straight through.
  TileVisibility vis_none;
  vis_none.parseFromJson(parseObj(R"({"pattern":0})"));
  EXPECT_EQ(vis_none.fill_pattern, FillPattern::kNone);

  TileVisibility vis_dots;
  vis_dots.parseFromJson(parseObj(R"({"pattern":4})"));
  EXPECT_EQ(vis_dots.fill_pattern, FillPattern::kDots);

  // Out-of-range (above and below) clamps back to solid.
  TileVisibility vis_high;
  vis_high.parseFromJson(parseObj(R"({"pattern":99})"));
  EXPECT_EQ(vis_high.fill_pattern, FillPattern::kSolid);

  TileVisibility vis_neg;
  vis_neg.parseFromJson(parseObj(R"({"pattern":-1})"));
  EXPECT_EQ(vis_neg.fill_pattern, FillPattern::kSolid);
}

// The bool fields are read before visible_layers, so a payload rejected there
// must not leave them applied.
TEST(TileVisibilityTest, RejectedPayloadLeavesItUnchanged)
{
  TileVisibility vis;
  vis.stdcells = false;
  EXPECT_ANY_THROW(vis.parseFromJson(
      parseObj(R"({"stdcells":true,"visible_layers":true})")));
  EXPECT_FALSE(vis.stdcells);
  EXPECT_FALSE(vis.has_visible_layers);
}

// A non-solid fill pattern thins a layer's own shapes (fewer painted pixels
// than solid, but still some), and kNone paints nothing.  Uses a large metal1
// BTerm as the only content so the pixel counts reflect just the pattern.
TEST_F(TileGeneratorTest, FillPatternControlsShapeCoverage)
{
  makeBTermAtEdge("pad", "metal1", 30000, 30000, 40000, 40000);
  makeTileGen();
  tile_gen_->eagerInit();

  auto paintedPixels = [&](const FillPattern pattern) {
    TileVisibility vis;
    vis.fill_pattern = pattern;
    const auto png = tile_gen_->generateTile("metal1", 0, 0, 0, vis);
    unsigned w = 0, h = 0;
    const auto px = decodePng(png, w, h);
    size_t painted = 0;
    for (size_t i = 3; i < px.size(); i += 4) {
      if (px[i] > 0) {
        ++painted;
      }
    }
    return painted;
  };

  const size_t solid = paintedPixels(FillPattern::kSolid);
  const size_t diagonal = paintedPixels(FillPattern::kDiagonal);
  const size_t none = paintedPixels(FillPattern::kNone);

  EXPECT_GT(solid, 0u) << "solid fill should paint the shape";
  EXPECT_EQ(none, 0u) << "kNone should paint nothing";
  EXPECT_GT(diagonal, 0u) << "a hatch should still paint some pixels";
  EXPECT_LT(diagonal, solid) << "a hatch should paint fewer pixels than solid";
}

// Layer colors must mirror web::DisplayControls::techInit so the GUI and the
// web frontend show the same color for the same layer.  Nangate45 only has 10
// routing + 9 cut layers, all within the 14-entry built-in palettes, so we
// extend the tech to 20 routing + 19 cut layers to also exercise the overflow
// path: layers past the palette get deterministic mt19937(1)-seeded random
// colors.  The expected RGB values below were computed by replaying the exact
// blue/green/red draw order (matching web::DisplayControls::techInit) over the
// full getLayers() iteration, including the MASTERSLICE/OVERLAP layers that
// also consume random draws.
TEST_F(TileGeneratorTest, GetLayerColorMapMatchesGuiPalette)
{
  odb::dbTech* tech = getDb()->getTech();
  ASSERT_NE(tech, nullptr);

  // Grow the stack to 20 routing + 19 cut layers (metal11..metal20 +
  // via10..via19), created interleaved (metalN, via(N-1)) just like a real
  // LEF, so getLayers() yields them in that order.
  for (int i = 11; i <= 20; ++i) {
    odb::dbTechLayer::create(tech,
                             ("metal" + std::to_string(i)).c_str(),
                             odb::dbTechLayerType::ROUTING);
    odb::dbTechLayer::create(tech,
                             ("via" + std::to_string(i - 1)).c_str(),
                             odb::dbTechLayerType::CUT);
  }

  makeTileGen();
  const auto& colors = tile_gen_->getLayerColorMap();

  // Helper: assert a layer's color matches an expected RGB (alpha is always
  // 180 in both the GUI and the web palette).
  auto expectColor = [&](const char* name, int r, int g, int b) {
    odb::dbTechLayer* layer = tech->findLayer(name);
    ASSERT_NE(layer, nullptr) << "missing layer " << name;
    const Color c = colors.at(layer);
    EXPECT_EQ(c.r, r) << name << " red";
    EXPECT_EQ(c.g, g) << name << " green";
    EXPECT_EQ(c.b, b) << name << " blue";
    EXPECT_EQ(c.a, 180) << name << " alpha";
  };

  struct LayerColor
  {
    const char* name;
    int r;
    int g;
    int b;
  };

  // All 20 routing layers: metal1..metal14 are the seeded kMetalColors palette
  // (#00F, #F00, #0D0, ...), metal15..metal20 are the mt19937(1) overflow.
  const LayerColor kRouting[] = {
      {.name = "metal1", .r = 0, .g = 0, .b = 254},
      {.name = "metal2", .r = 254, .g = 0, .b = 0},
      {.name = "metal3", .r = 9, .g = 221, .b = 0},
      {.name = "metal4", .r = 190, .g = 244, .b = 81},
      {.name = "metal5", .r = 222, .g = 33, .b = 96},
      {.name = "metal6", .r = 32, .g = 216, .b = 253},
      {.name = "metal7", .r = 253, .g = 108, .b = 160},
      {.name = "metal8", .r = 117, .g = 63, .b = 194},
      {.name = "metal9", .r = 128, .g = 155, .b = 49},
      {.name = "metal10", .r = 234, .g = 63, .b = 252},
      {.name = "metal11", .r = 9, .g = 96, .b = 19},
      {.name = "metal12", .r = 214, .g = 120, .b = 239},
      {.name = "metal13", .r = 192, .g = 222, .b = 164},
      {.name = "metal14", .r = 110, .g = 68, .b = 107},
      // Overflow (random_color past the 14-entry palette).
      {.name = "metal15", .r = 99, .g = 98, .b = 82},
      {.name = "metal16", .r = 63, .g = 193, .b = 166},
      {.name = "metal17", .r = 200, .g = 166, .b = 92},
      {.name = "metal18", .r = 124, .g = 126, .b = 173},
      {.name = "metal19", .r = 137, .g = 246, .b = 68},
      {.name = "metal20", .r = 242, .g = 216, .b = 153},
  };

  // All 19 cut layers: via1..via14 are the seeded kCutColors palette,
  // via15..via19 are the mt19937(1) overflow.
  const LayerColor kCut[] = {
      {.name = "via1", .r = 126, .g = 126, .b = 255},
      {.name = "via2", .r = 255, .g = 126, .b = 126},
      {.name = "via3", .r = 4, .g = 110, .b = 0},
      {.name = "via4", .r = 95, .g = 122, .b = 40},
      {.name = "via5", .r = 111, .g = 17, .b = 48},
      {.name = "via6", .r = 16, .g = 108, .b = 126},
      {.name = "via7", .r = 126, .g = 54, .b = 80},
      {.name = "via8", .r = 58, .g = 32, .b = 97},
      {.name = "via9", .r = 225, .g = 255, .b = 136},
      {.name = "via10", .r = 117, .g = 32, .b = 126},
      {.name = "via11", .r = 18, .g = 192, .b = 38},
      {.name = "via12", .r = 107, .g = 60, .b = 119},
      {.name = "via13", .r = 96, .g = 111, .b = 82},
      {.name = "via14", .r = 220, .g = 136, .b = 214},
      // Overflow (random_color past the 14-entry palette).
      {.name = "via15", .r = 171, .g = 152, .b = 190},
      {.name = "via16", .r = 54, .g = 196, .b = 143},
      {.name = "via17", .r = 104, .g = 79, .b = 102},
      {.name = "via18", .r = 123, .g = 187, .b = 153},
      {.name = "via19", .r = 179, .g = 175, .b = 160},
  };

  for (const LayerColor& lc : kRouting) {
    expectColor(lc.name, lc.r, lc.g, lc.b);
  }
  for (const LayerColor& lc : kCut) {
    expectColor(lc.name, lc.r, lc.g, lc.b);
  }
}

// Only frontside metals should consume the palette colors.
TEST_F(TileGeneratorTest, GetLayerColorMapWithBacksideMetals)
{
  odb::dbTech* tech = getDb()->getTech();
  ASSERT_NE(tech, nullptr);

  // make metals 1 -> 3 backside
  for (const char* name :
       {"metal1", "via1", "metal2", "via2", "metal3", "via3"}) {
    odb::dbTechLayer* layer = tech->findLayer(name);
    ASSERT_NE(layer, nullptr) << "missing layer " << name;
    layer->setBackside(true);
  }

  makeTileGen();
  const auto& colors = tile_gen_->getLayerColorMap();

  // Helper: assert a layer's color matches an expected RGB (alpha is always
  // 180 in both the GUI and the web palette).
  auto expectColor = [&](const char* name, int r, int g, int b) {
    odb::dbTechLayer* layer = tech->findLayer(name);
    ASSERT_NE(layer, nullptr) << "missing layer " << name;
    const Color c = colors.at(layer);
    EXPECT_EQ(c.r, r) << name << " red";
    EXPECT_EQ(c.g, g) << name << " green";
    EXPECT_EQ(c.b, b) << name << " blue";
    EXPECT_EQ(c.a, 180) << name << " alpha";
  };

  struct LayerColor
  {
    const char* name;
    int r;
    int g;
    int b;
  };

  // All 20 routing layers: metal1..metal14 are the seeded kMetalColors palette
  // (#00F, #F00, #0D0, ...), metal15..metal20 are the mt19937(1) overflow.
  const LayerColor kRouting[] = {
      // Backside
      {.name = "metal1", .r = 209, .g = 191, .b = 141},
      {.name = "metal2", .r = 63, .g = 193, .b = 166},
      {.name = "metal3", .r = 200, .g = 166, .b = 92},
      // Frontside
      {.name = "metal4", .r = 0, .g = 0, .b = 254},
      {.name = "metal5", .r = 254, .g = 0, .b = 0},
      {.name = "metal6", .r = 9, .g = 221, .b = 0},
      {.name = "metal7", .r = 190, .g = 244, .b = 81},
      {.name = "metal8", .r = 222, .g = 33, .b = 96},
      {.name = "metal9", .r = 32, .g = 216, .b = 253},
  };

  // All 19 cut layers: via1..via14 are the seeded kCutColors palette,
  // via15..via19 are the mt19937(1) overflow.
  const LayerColor kCut[] = {
      // Backside
      {.name = "via1", .r = 99, .g = 98, .b = 82},
      {.name = "via2", .r = 171, .g = 152, .b = 190},
      {.name = "via3", .r = 54, .g = 196, .b = 143},
      // Frontside
      {.name = "via4", .r = 126, .g = 126, .b = 255},
      {.name = "via5", .r = 255, .g = 126, .b = 126},
      {.name = "via6", .r = 4, .g = 110, .b = 0},
      {.name = "via7", .r = 95, .g = 122, .b = 40},
      {.name = "via8", .r = 111, .g = 17, .b = 48},
      {.name = "via9", .r = 16, .g = 108, .b = 126},
  };

  for (const LayerColor& lc : kRouting) {
    expectColor(lc.name, lc.r, lc.g, lc.b);
  }
  for (const LayerColor& lc : kCut) {
    expectColor(lc.name, lc.r, lc.g, lc.b);
  }
}

TEST_F(TileGeneratorTest, GetLayerColorMapIsCached)
{
  makeTileGen();
  // Identity check: same tech ⇒ same map object.  This is the contract that
  // makes caching observable to callers (no rebuild between tile renders).
  const auto& first = tile_gen_->getLayerColorMap();
  const auto& second = tile_gen_->getLayerColorMap();
  EXPECT_EQ(&first, &second);
}

TEST_F(TileGeneratorTest, EagerInitClearsLayerColorCache)
{
  makeTileGen();
  // Prime the cache.
  tile_gen_->getLayerColorMap();
  // eagerInit must drop cached entries so a reloaded design with a new
  // dbTech allocated at the same address can't read stale colors.
  tile_gen_->eagerInit();
  // Recomputing still produces correct values.
  const auto& colors = tile_gen_->getLayerColorMap();
  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  EXPECT_EQ(colors.at(metal1).r, 0);
  EXPECT_EQ(colors.at(metal1).g, 0);
  EXPECT_EQ(colors.at(metal1).b, 254);
}

// The per-instance render pass reads master OBS and pin shapes out of the
// layer-bucketed geometry cache, so a master's shapes must appear on the layer
// they belong to and nowhere else.  Nangate45 cells carry pin geometry on
// metal1 only, so a metal2 tile over the same instance must come back empty.
TEST_F(TileGeneratorTest, MasterPinGeometryOnlyDrawnOnItsOwnLayer)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  unsigned w = 0, h = 0;
  auto m1 = decodePng(tile_gen_->generateTile("metal1", 0, 0, 0), w, h);
  EXPECT_TRUE(hasNonTransparentPixel(m1))
      << "metal1 tile should show the cell's pin shapes";

  auto m2 = decodePng(tile_gen_->generateTile("metal2", 0, 0, 0), w, h);
  EXPECT_FALSE(hasNonTransparentPixel(m2))
      << "metal2 tile should be empty: no Nangate45 master has geometry there";
}

// The cache is handed out as a snapshot; repeat calls with no intervening edit
// must return the same one, otherwise every tile would rewalk every master.
TEST_F(TileGeneratorTest, GeomCacheReusedWhenDesignUnchanged)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  EXPECT_EQ(tile_gen_->geomCache(), tile_gen_->geomCache());
}

// Regression: the geometry cache must not be tied to the design-changed
// callback, which is debounced to a valid→invalid index transition.  The second
// edit below leaves the instance index already invalid, so that callback stays
// silent -- and a cache keyed on it would keep serving a pre-edit snapshot,
// silently dropping the geometry of any master or via the edit introduced.
TEST_F(TileGeneratorTest, GeomCacheRebuiltAfterDebouncedEdit)
{
  odb::dbInst* inst
      = placeInst("BUF_X16", "a_long_instance_name_to_label", 0, 0);
  makeTileGen();
  // Registers Search as a db callback object and builds the indices, so the
  // first edit below is the valid→invalid transition and the second is not.
  tile_gen_->eagerInit();

  auto before = tile_gen_->geomCache();
  ASSERT_NE(before, nullptr);

  // First edit: index was valid, so the debounced callback does fire.
  inst->setLocation(2000, 2000);
  auto after_first = tile_gen_->geomCache();
  EXPECT_NE(before, after_first);

  // Second edit: index is already invalid, so the callback does NOT fire.  The
  // cache still has to notice, via Search::revision().
  inst->setLocation(4000, 4000);
  auto after_second = tile_gen_->geomCache();
  EXPECT_NE(after_first, after_second)
      << "geometry cache went stale across an edit that the debounced "
         "design-changed callback does not report";
}

// ─── Name-group overlay (flat designs) ──────────────────────────────────────
//
// A flat design has no dbModule tree, so the module overlay colors by groups
// synthesized from instance names instead.  The mapping lives on Search, which
// drops it once an edit makes it stale -- these cover the renderer reading it
// and the drop actually taking effect.

// Count pixels matching an RGB triple exactly.
static size_t countPixelsOfColor(const std::vector<unsigned char>& rgba,
                                 const Color& color)
{
  size_t count = 0;
  for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
    if (rgba[i] == color.r && rgba[i + 1] == color.g && rgba[i + 2] == color.b
        && rgba[i + 3] > 0) {
      ++count;
    }
  }
  return count;
}

// The display option that turns the overlay on; without it the pseudo-layer
// draws nothing, whatever colors it is handed.
TileVisibility moduleViewVis()
{
  TileVisibility vis;
  vis.module_view = true;
  return vis;
}

TEST_F(TileGeneratorTest, ModuleOverlayColorsByNameGroupMapping)
{
  odb::dbInst* left = placeInst("BUF_X16", "grp_a/_1_", 0, 0);
  odb::dbInst* right = placeInst("BUF_X16", "grp_b/_2_", 50000, 50000);
  makeTileGen();
  tile_gen_->eagerInit();

  // The ids are opaque keys as far as the renderer is concerned; what matters
  // is that it resolves an instance through the mapping rather than through
  // dbInst::getModule(), which on a flat design returns the top for both.
  constexpr uint32_t kGroupA = 7;
  constexpr uint32_t kGroupB = 8;
  auto groups = std::make_shared<std::vector<uint32_t>>(
      std::max(left->getId(), right->getId()) + 1, 0);
  (*groups)[left->getId()] = kGroupA;
  (*groups)[right->getId()] = kGroupB;
  tile_gen_->setInstGroups(block_, groups, tile_gen_->searchRevision());

  const Color red{.r = 255, .g = 0, .b = 0, .a = 255};
  const Color blue{.r = 0, .g = 0, .b = 255, .a = 255};
  const std::map<uint32_t, Color> colors{{kGroupA, red}, {kGroupB, blue}};

  unsigned w = 0, h = 0;
  const auto pixels = decodePng(
      tile_gen_->generateTile(
          "_modules", 0, 0, 0, moduleViewVis(), {}, {}, {}, {}, &colors),
      w,
      h);

  EXPECT_GT(countPixelsOfColor(pixels, red), 0u)
      << "the instance mapped to group " << kGroupA << " was not colored";
  EXPECT_GT(countPixelsOfColor(pixels, blue), 0u)
      << "the instance mapped to group " << kGroupB << " was not colored";
}

// The thread count set on the generator reaches its spatial index: with one
// thread, every build runs on the thread that asked for it.
TEST_F(TileGeneratorTest, SearchFollowsTheThreadCount)
{
  placeInst("BUF_X16", "b0", 0, 0);
  // The generator starts from the timer's thread count.
  getSta()->setThreadCount(4);
  TileGenerator gen(getDb(), getSta(), getLogger());
  gen.setThreadCount(1);

  std::set<size_t> threads;
  const auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
      [&](const spdlog::details::log_msg& msg) {
        const std::string_view line(msg.payload.data(), msg.payload.size());
        if (line.find("updateShapes collect") != std::string_view::npos
            || line.find("updateInsts took") != std::string_view::npos) {
          threads.insert(msg.thread_id);
        }
      });
  getLogger()->addSink(sink);
  getLogger()->setDebugLevel(utl::WEB, "timing", 1);
  getLogger()->setDebugLevel(utl::WEB, "search", 1);
  gen.eagerInit();
  getLogger()->setDebugLevel(utl::WEB, "search", 0);
  getLogger()->setDebugLevel(utl::WEB, "timing", 0);
  getLogger()->removeSink(sink);

  const std::set<size_t> caller{spdlog::details::os::thread_id()};
  EXPECT_EQ(threads, caller);
}

// The default palette of a flat design is keyed by name group, so building it
// has to install the mapping too.  Without it -- `save_image -web` with
// module_view, or the checkbox with the Hierarchy tab never opened -- every
// instance resolved to the top module and the design came out in one color.
TEST_F(TileGeneratorTest, DefaultModuleColorsColorAFlatDesignByNameGroup)
{
  placeInst("BUF_X16", "grp_a/_1_", 0, 0);
  placeInst("BUF_X16", "grp_b/_2_", 50000, 50000);
  // With STA: the hierarchy report, and so the palette, is empty without it.
  TileGenerator gen(getDb(), getSta(), getLogger());
  gen.eagerInit();

  const TileGenerator::OwnerColorMap colors = gen.defaultModuleColors();
  ASSERT_TRUE(colors);
  unsigned w = 0, h = 0;
  const auto pixels = decodePng(
      gen.generateTile(
          "_modules", 0, 0, 0, moduleViewVis(), {}, {}, {}, {}, colors.get()),
      w,
      h);

  int colors_drawn = 0;
  for (const auto& [group, color] : *colors) {
    colors_drawn += countPixelsOfColor(pixels, color) > 0 ? 1 : 0;
  }
  EXPECT_GE(colors_drawn, 2) << "both name groups should get their own color";
}

// Module colours are drawn as given, not through the coverage path, so the
// coverage quantization must leave them alone: a translucent module colour has
// to reach the client with its own alpha, not rounded onto the coverage grid.
TEST_F(TileGeneratorTest, TranslucentModuleColourIsNotQuantized)
{
  odb::dbInst* inst = placeInst("BUF_X16", "grp_a/_1_", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  constexpr uint32_t kGroupA = 7;
  auto groups = std::make_shared<std::vector<uint32_t>>(inst->getId() + 1, 0);
  (*groups)[inst->getId()] = kGroupA;
  tile_gen_->setInstGroups(block_, groups, tile_gen_->searchRevision());

  // 180 is not a multiple of 255/15, so any snapping onto that grid moves it.
  const Color translucent{.r = 40, .g = 200, .b = 90, .a = 180};
  const std::map<uint32_t, Color> colors{{kGroupA, translucent}};

  unsigned w = 0, h = 0;
  const auto pixels = decodePng(
      tile_gen_->generateTile(
          "_modules", 0, 0, 0, moduleViewVis(), {}, {}, {}, {}, &colors),
      w,
      h);
  size_t exact = 0;
  for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
    exact += pixels[i] == translucent.r && pixels[i + 1] == translucent.g
             && pixels[i + 2] == translucent.b
             && pixels[i + 3] == translucent.a;
  }
  EXPECT_GT(exact, 0u) << "the module colour did not reach the client with "
                          "its own alpha";
}

TEST_F(TileGeneratorTest, NameGroupMappingIsDroppedAfterAnEdit)
{
  odb::dbInst* inst = placeInst("BUF_X16", "grp_a/_1_", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  constexpr uint32_t kGroupA = 7;
  auto groups = std::make_shared<std::vector<uint32_t>>(inst->getId() + 1, 0);
  (*groups)[inst->getId()] = kGroupA;
  tile_gen_->setInstGroups(block_, groups, tile_gen_->searchRevision());

  const Color red{.r = 255, .g = 0, .b = 0, .a = 255};
  const std::map<uint32_t, Color> colors{{kGroupA, red}};

  auto renderModules = [&] {
    unsigned w = 0, h = 0;
    return countPixelsOfColor(
        decodePng(
            tile_gen_->generateTile(
                "_modules", 0, 0, 0, moduleViewVis(), {}, {}, {}, {}, &colors),
            w,
            h),
        red);
  };

  ASSERT_GT(renderModules(), 0u) << "mapping was not picked up to begin with";

  // Moving an instance bumps Search::revision(), which is what the mapping is
  // stamped against.  The group ids it holds may no longer describe the
  // design, and coloring instances by a group they are not in reads as
  // authoritative while being wrong -- so the overlay goes uncolored until the
  // client installs a fresh mapping.
  inst->setLocation(20000, 20000);

  EXPECT_EQ(renderModules(), 0u)
      << "a stale instance -> name-group mapping survived a design edit";
}

// Build a HIER root chip holding `num_insts` instances of the fixture's chip,
// and make it the top chip so chiplets() traverses down into that one block
// once per instance.  Returns the root.
odb::dbChip* makeSharedChipletRoot(odb::dbDatabase* db,
                                   odb::dbChip* master,
                                   const int num_insts)
{
  odb::dbChip* root
      = odb::dbChip::create(db, nullptr, "root", odb::dbChip::ChipType::HIER);
  db->setTopChip(root);
  for (int i = 0; i < num_insts; ++i) {
    odb::dbChipInst::create(root, master, "die" + std::to_string(i));
  }
  return root;
}

// Add a block via with one cut box on `layer`, which is what the geometry
// cache's via_boxes map is built from.
odb::dbVia* makeBlockVia(odb::dbBlock* block,
                         odb::dbTechLayer* layer,
                         const char* name)
{
  odb::dbVia* via = odb::dbVia::create(block, name);
  odb::dbBox::create(via, layer, -50, -50, 50, 50);
  return via;
}

// Regression: chiplets() reports one node per dbChipInst, so instances sharing
// a master chip all report the same block.  Collecting that block's vias once
// per instance would leave the render pass redrawing every box once per
// instance of the chiplet -- invisible in the output (fills are opaque) but
// quadratic in the repeat count, and it multiplies the cache's memory by it
// too.
TEST_F(TileGeneratorTest, GeomCacheVisitsASharedChipletBlockOnce)
{
  odb::dbTechLayer* via1 = getDb()->getTech()->findLayer("via1");
  ASSERT_NE(via1, nullptr);
  odb::dbVia* via = makeBlockVia(block_, via1, "V1");
  makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/3);
  makeTileGen();

  auto cache = tile_gen_->geomCache();
  ASSERT_NE(cache, nullptr);
  const auto layer_it = cache->via_boxes.find(via1);
  ASSERT_NE(layer_it, cache->via_boxes.end());
  const auto via_it = layer_it->second.find(via);
  ASSERT_NE(via_it, layer_it->second.end());
  EXPECT_EQ(via_it->second.size(), 1u)
      << "block via decomposed once per dbChipInst instead of once per block";
}

// Regression: creating a dbChipInst fires no dbBlockCallBackObj, so it cannot
// move Search::revision() -- but it does make an already-populated block's vias
// newly reachable, which is what via_boxes is keyed off.  A cache keyed on the
// revision alone keeps a snapshot built before the chiplet existed, and the new
// chiplet's special-net vias silently stop drawing.
TEST_F(TileGeneratorTest, GeomCacheRebuiltAfterChipletInstCreated)
{
  odb::dbTechLayer* via1 = getDb()->getTech()->findLayer("via1");
  ASSERT_NE(via1, nullptr);

  // A second chip, off to the side of the hierarchy and carrying a via of its
  // own, so the cache built below provably cannot contain it yet.
  odb::dbChip* other
      = odb::dbChip::create(getDb(), getDb()->getTech(), "other");
  odb::dbBlock* other_block = odb::dbBlock::create(other, "other_top");
  other_block->setDieArea(odb::Rect(0, 0, 1000, 1000));
  odb::dbVia* other_via = makeBlockVia(other_block, via1, "V1_other");

  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  makeTileGen();
  tile_gen_->eagerInit();

  auto before = tile_gen_->geomCache();
  ASSERT_NE(before, nullptr);
  {
    const auto layer_it = before->via_boxes.find(via1);
    if (layer_it != before->via_boxes.end()) {
      EXPECT_EQ(layer_it->second.find(other_via), layer_it->second.end())
          << "unreachable chip's via cached before its chiplet existed";
    }
  }

  odb::dbChipInst::create(root, other, "other_die");

  auto after = tile_gen_->geomCache();
  EXPECT_NE(before, after)
      << "geometry cache went stale across a chiplet-hierarchy edit, which no "
         "block callback reports";
  const auto layer_it = after->via_boxes.find(via1);
  ASSERT_NE(layer_it, after->via_boxes.end());
  EXPECT_NE(layer_it->second.find(other_via), layer_it->second.end())
      << "new chiplet's block vias missing from the cache, so its special-net "
         "vias would not draw";
}

// A 3DBlox top chip owns no dbBlock, so the frame has to come from the chiplet
// union; framing on the (absent) top block yielded a blank overlay.
TEST_F(TileGeneratorTest, RenderOverlayPngFramesChipletsWithNoTopBlock)
{
  makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  makeTileGen();
  ASSERT_EQ(tile_gen_->getBlock(), nullptr)
      << "fixture no longer reproduces the block-less top chip";

  const odb::Rect bounds = tile_gen_->getBounds();
  ASSERT_GT(bounds.dx(), 0);
  // A filled rect over the middle half of the design, so it survives the
  // crop-and-resample down to the final image whatever the exact framing is.
  const std::vector<ColoredRect> rects = {
      ColoredRect{
          .rect = odb::Rect(bounds.xMin() + bounds.dx() / 4,
                            bounds.yMin() + bounds.dy() / 4,
                            bounds.xMin() + 3 * bounds.dx() / 4,
                            bounds.yMin() + 3 * bounds.dy() / 4),
          .color = Color{.r = 255, .g = 255, .b = 0, .a = 255},
          .layer = "",
          .filled = true,
      },
  };

  auto png = tile_gen_->renderOverlayPng(/*width_px=*/512, rects, {});
  ASSERT_FALSE(png.empty()) << "overlay dropped for a block-less top chip";
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_GT(w, 0u);
  EXPECT_TRUE(hasNonTransparentPixel(pixels))
      << "overlay rendered but drew nothing over the chiplets";
}

// Overlays leave the die frame to the layer passes: on a multi-die design a
// _inst_labels tile with no name to draw stays blank.
TEST_F(TileGeneratorTest, OverlaysLeaveTheDieOutlineToLayers)
{
  makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/2);
  makeTileGen();
  tile_gen_->eagerInit();
  EXPECT_TRUE(TileGenerator::isBlankTilePng(labelsTile(TileVisibility{})));
}

// A block's outlined name reads the same in a mirrored chiplet as in an
// upright one: _inst_labels holds it back and draws it after compositing.
TEST_F(TileGeneratorTest, InstLabelsStayUprightInAMirroredChiplet)
{
  placeMacro("a_long_instance_name_to_label", {});
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  odb::dbChipInst* die0 = *root->getChipInsts().begin();

  // The lit pixels of the z=0 tile cropped to their bounding box, with its
  // width.
  const auto label = [&] {
    makeTileGen();
    tile_gen_->eagerInit();
    unsigned w = 0, h = 0;
    const auto px = decodePng(labelsTile(TileVisibility{}), w, h);
    constexpr unsigned kSize = static_cast<unsigned>(kTileSize);
    // The crop loops index a fixed-size tile decoded from the PNG.
    if (w != kSize || h != kSize || px.size() != 4UL * kSize * kSize) {
      ADD_FAILURE() << "invalid decoded tile dimensions";
      return std::pair{0U, std::vector<unsigned char>{}};
    }
    w = h = kSize;
    unsigned x0 = w, y0 = h, x1 = 0, y1 = 0;
    for (unsigned y = 0; y < h; ++y) {
      for (unsigned x = 0; x < w; ++x) {
        if (px[4UL * (y * w + x) + 3] > 0) {
          x0 = std::min(x0, x);
          y0 = std::min(y0, y);
          x1 = std::max(x1, x);
          y1 = std::max(y1, y);
        }
      }
    }
    std::vector<unsigned char> out;
    if (x0 > x1) {
      return std::pair{0U, out};
    }
    for (unsigned y = y0; y <= y1; ++y) {
      out.insert(out.end(),
                 px.begin() + 4L * (y * w + x0),
                 px.begin() + 4L * (y * w + x1 + 1));
    }
    return std::pair{x1 - x0 + 1, out};
  };

  const auto upright = label();
  ASSERT_GT(countOutlinePixels(upright.second), 0)
      << "the block's name is not drawn outlined";
  die0->setOrient(
      odb::dbOrientType3D(odb::dbOrientType::MY, /*mirror_z=*/false));
  EXPECT_EQ(label(), upright)
      << "the name reads mirrored, or lost its outline, in an MY chiplet";
}

// The viewer stretches this image over exactly getBounds() (app.fitBounds in
// main.js), so framing on anything wider lands the highlight off the tiles.
TEST_F(TileGeneratorTest, RenderOverlayPngCropsToBoundsWithNoMargin)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  // A filled rect covering the whole frame: whatever the viewer stretches this
  // image over, the color has to reach all four edges of the image.
  const odb::Rect bounds = tile_gen_->getBounds();
  ASSERT_GT(bounds.dx(), 0);
  const std::vector<ColoredRect> rects = {
      ColoredRect{
          .rect = bounds,
          .color = Color{.r = 255, .g = 255, .b = 0, .a = 255},
          .layer = "",
          .filled = true,
      },
  };

  constexpr int kWidthPx = 512;
  auto png = tile_gen_->renderOverlayPng(kWidthPx, rects, {});
  ASSERT_FALSE(png.empty());
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  ASSERT_GT(w, 0u);
  ASSERT_GT(h, 0u);

  // Match the overlay's own color rather than mere opacity: the _instances pass
  // always draws the gray die outline, which would otherwise count as content.
  auto is_overlay = [&](unsigned x, unsigned y) {
    const size_t i = 4UL * (y * w + x);
    return pixels[i] > 200 && pixels[i + 1] > 200 && pixels[i + 2] < 100;
  };
  // Inset absorbs the partial coverage at the very edge.
  const unsigned inset_x = std::max(2u, w / 50);
  const unsigned inset_y = std::max(2u, h / 50);

  EXPECT_TRUE(is_overlay(inset_x, h / 2))
      << "overlay inset from the left edge: a margin here shifts every "
         "highlight off the tiles it labels";
  EXPECT_TRUE(is_overlay(w - 1 - inset_x, h / 2)) << "inset from the right";
  EXPECT_TRUE(is_overlay(w / 2, inset_y)) << "inset from the top";
  EXPECT_TRUE(is_overlay(w / 2, h - 1 - inset_y)) << "inset from the bottom";
}

// An overlay with nothing to draw stays empty -- the caller uses the byte size
// to decide whether a path got an image at all.
TEST_F(TileGeneratorTest, RenderOverlayPngIsEmptyWithNoShapes)
{
  makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  makeTileGen();

  EXPECT_TRUE(tile_gen_->renderOverlayPng(/*width_px=*/512, {}, {}).empty());
}

// A design far taller than wide keeps to the 16384 px ceiling of save_image,
// scaled down rather than cut off.
TEST_F(TileGeneratorTest, RenderOverlayPngOfATallDesignIsCapped)
{
  block_->setDieArea(odb::Rect(0, 0, 2000, 2000000));
  makeTileGen();

  // A rect over the bottom tenth only: cutting the image would drop it.
  const odb::Rect bounds = tile_gen_->getBounds();
  ASSERT_GT(bounds.dx(), 0);
  const std::vector<ColoredRect> rects = {
      ColoredRect{
          .rect = odb::Rect(bounds.xMin(),
                            bounds.yMin(),
                            bounds.xMax(),
                            bounds.yMin() + bounds.dy() / 10),
          .color = Color{.r = 255, .g = 255, .b = 0, .a = 255},
          .layer = "",
          .filled = true,
      },
  };
  // Wide enough that the height comes out 1.5 times the ceiling.
  const int width_px
      = static_cast<int>(1.5 * 16384 * bounds.dx() / bounds.dy());
  const auto png = tile_gen_->renderOverlayPng(width_px, rects, {});
  ASSERT_FALSE(png.empty());
  unsigned w = 0, h = 0;
  const auto pixels = decodePng(png, w, h);
  ASSERT_GE(w, 1u);
  EXPECT_LE(h, 16384u);
  ASSERT_GE(h, 3u);
  const size_t i = 4UL * ((h - 1 - std::max(2u, h / 50)) * w + w / 2);
  EXPECT_TRUE(pixels[i] > 200 && pixels[i + 1] > 200 && pixels[i + 2] < 100)
      << "the bottom of the design is missing from the overlay";
}

// Regression: getPinLocation falls back to the die origin for a null terminal,
// so an unrouted net with an unresolved end used to draw a flight line from the
// pin off to the corner of the die.  The stage highlight passes no sink at all.
TEST_F(TileGeneratorTest, CollectNetShapesSkipsFlightLineWithoutBothPins)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 0, 0);
  ASSERT_NE(inst, nullptr);
  odb::dbITerm* drv = inst->findITerm("Z");
  ASSERT_NE(drv, nullptr);
  odb::dbNet* net = odb::dbNet::create(block_, "n1");
  drv->connect(net);
  ASSERT_EQ(net->getWire(), nullptr) << "net must be unrouted for this test";

  const Color color{.r = 255, .g = 255, .b = 0, .a = 255};
  std::vector<ColoredRect> rects;
  std::vector<FlightLine> lines;
  collectNetShapes(net,
                   drv,
                   /*drv_bterm=*/nullptr,
                   /*snk_iterm=*/nullptr,
                   /*snk_bterm=*/nullptr,
                   color,
                   rects,
                   lines,
                   odb::dbTransform{});
  EXPECT_TRUE(lines.empty())
      << "flight line drawn to the die origin for a missing sink pin";
  EXPECT_TRUE(rects.empty());
}

// The chiplet-aware resolvePin keys off the chip-inst name, which is the prefix
// TimingReport::expandPath puts on a 3DBlox pin name.
TEST_F(TileGeneratorTest, ResolvePinFindsAChipletPinByChipInstPrefix)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 0, 0);
  ASSERT_NE(inst, nullptr);
  makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  makeTileGen();

  const std::vector<ChipletNode>& chiplets = tile_gen_->chiplets();
  auto [iterm, bterm, node] = resolvePin(chiplets, "die0/buf1/Z");
  EXPECT_EQ(bterm, nullptr);
  ASSERT_NE(iterm, nullptr) << "chip-inst-prefixed pin name did not resolve";
  EXPECT_EQ(iterm, inst->findITerm("Z"));
  ASSERT_NE(node, nullptr) << "resolved pin carries no chiplet, so the caller "
                              "cannot transform it into world coordinates";
  EXPECT_EQ(node->block, block_);

  // A prefix that names a chiplet claims the pin: not finding it there must not
  // fall through and resolve it against a different chiplet.
  auto [claimed_iterm, claimed_bterm, claimed_node]
      = resolvePin(chiplets, "die0/no_such_inst/Z");
  EXPECT_EQ(claimed_iterm, nullptr);
  EXPECT_EQ(claimed_bterm, nullptr);
  EXPECT_EQ(claimed_node, nullptr);

  // An unprefixed name still resolves -- this is the single-die path, where the
  // root node carries the top block and contributes no prefix of its own.
  auto [flat_iterm, flat_bterm, flat_node] = resolvePin(chiplets, "buf1/Z");
  EXPECT_EQ(flat_bterm, nullptr);
  EXPECT_EQ(flat_iterm, inst->findITerm("Z"));
  ASSERT_NE(flat_node, nullptr);
  EXPECT_EQ(flat_node->block, block_);
}

// Regression: dbBlock::findITerm splits the name at its last '/' and looks the
// rest up as one instance name, and flattened hierarchical names do contain
// '/'.  Searching the chiplets with the whole name before honoring the prefix
// therefore let an earlier die claim a pin naming a later one -- drawn on the
// wrong die, with the wrong transform.
TEST_F(TileGeneratorTest, ResolvePinPrefersThePrefixedChiplet)
{
  // die0 holds a decoy: an instance whose flat name is exactly the prefixed
  // pin's instance path.
  odb::dbInst* decoy = placeInst("BUF_X16", "die1/buf2", 0, 0);
  ASSERT_NE(decoy, nullptr);
  ASSERT_EQ(block_->findITerm("die1/buf2/Z"), decoy->findITerm("Z"))
      << "die0 no longer answers the whole prefixed name, so this test cannot "
         "reproduce the collision";

  // die1 is a chiplet of its own, holding the real buf2.
  odb::dbChip* die1_chip
      = odb::dbChip::create(getDb(), getDb()->getTech(), "die1_chip");
  odb::dbBlock* die1_block = odb::dbBlock::create(die1_chip, "die1_top");
  die1_block->setDieArea(odb::Rect(0, 0, 20000, 20000));
  odb::dbInst* real
      = odb::dbInst::create(die1_block, lib_->findMaster("BUF_X16"), "buf2");
  real->setLocation(5000, 5000);
  real->setPlacementStatus(odb::dbPlacementStatus::PLACED);

  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  // Stacked above die0, which is also what puts die0 first in chiplets() --
  // the search order the collision needs.
  odb::dbChipInst::create(root, die1_chip, "die1")
      ->setLoc(odb::Point3D(0, 0, 1));
  makeTileGen();

  const std::vector<ChipletNode>& chiplets = tile_gen_->chiplets();
  const auto die0_at = std::ranges::find(chiplets, "die0", &ChipletNode::name);
  const auto die1_at = std::ranges::find(chiplets, "die1", &ChipletNode::name);
  ASSERT_NE(die0_at, chiplets.end());
  ASSERT_NE(die1_at, chiplets.end());
  ASSERT_LT(die0_at, die1_at) << "die0 must be searched first for this test to "
                                 "reproduce the collision";

  auto [iterm, bterm, node] = resolvePin(chiplets, "die1/buf2/Z");
  EXPECT_EQ(bterm, nullptr);
  ASSERT_NE(iterm, nullptr);
  EXPECT_EQ(iterm, real->findITerm("Z"))
      << "prefixed pin resolved against an earlier chiplet holding a "
         "same-named hierarchical instance";
  ASSERT_NE(node, nullptr);
  EXPECT_EQ(node->block, die1_block);
}

// Regression: getPinLocation has no location for a bterm with no dbBPin, and
// used to answer the die origin, so an unrouted net ending on an unplaced port
// drew a flight line off to the corner of the die.
TEST_F(TileGeneratorTest, CollectNetShapesSkipsFlightLineForBTermWithoutBPin)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 0, 0);
  ASSERT_NE(inst, nullptr);
  odb::dbITerm* drv = inst->findITerm("Z");
  ASSERT_NE(drv, nullptr);
  odb::dbNet* net = odb::dbNet::create(block_, "n1");
  drv->connect(net);
  odb::dbBTerm* port = odb::dbBTerm::create(net, "out1");
  ASSERT_NE(port, nullptr);
  ASSERT_TRUE(port->getBPins().empty()) << "port must be unplaced here";
  ASSERT_EQ(net->getWire(), nullptr) << "net must be unrouted for this test";

  std::vector<ColoredRect> rects;
  std::vector<FlightLine> lines;
  collectNetShapes(net,
                   drv,
                   /*drv_bterm=*/nullptr,
                   /*snk_iterm=*/nullptr,
                   port,
                   Color{.r = 255, .g = 255, .b = 0, .a = 255},
                   rects,
                   lines,
                   odb::dbTransform{});
  EXPECT_TRUE(lines.empty())
      << "flight line drawn to the die origin for a port with no pin box";
}

// A path pin pair that shares no net is only a connection to draw when it
// actually crosses chiplets; PathExpanded emits every vertex, so within one die
// such a pair is just a cell's own input-to-output arc.
TEST_F(TileGeneratorTest, CollectTimingPathShapesSkipsIntraCellHop)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 0, 0);
  ASSERT_NE(inst, nullptr);
  makeTileGen();

  TimingPathSummary path;
  path.data_nodes
      = {TimingNode{.pin_name = "buf1/A"}, TimingNode{.pin_name = "buf1/Z"}};

  std::vector<ColoredRect> rects;
  std::vector<FlightLine> lines;
  collectTimingPathShapes(tile_gen_->chiplets(), path, rects, lines);
  EXPECT_TRUE(lines.empty())
      << "flight line drawn across a cell's own input-to-output arc";
  EXPECT_TRUE(rects.empty());
}

// ─── Chiplet orientation (issue #11329) ──────────────────────────────────

// Find a chiplet by path, or null.
const ChipletNode* findChiplet(const std::vector<ChipletNode>& chiplets,
                               std::string_view path)
{
  const auto at = std::ranges::find(chiplets, path, &ChipletNode::path);
  return at == chiplets.end() ? nullptr : &*at;
}

// The web builds its chiplet list from ODB's unfolded model, but keeps the
// recursive walk for designs whose model was never built.  The two have to
// agree on paths: a path is the key of the per-chiplet visibility filter and
// of the or_hidden_chiplets cookie, so a mismatch would silently drop a user's
// saved state on designs that take the other route.
TEST_F(TileGeneratorTest, CollectChipletsAgreesWithTheUnfoldedModel)
{
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/2);

  // Nothing has built the unfolded model yet, so this takes the fallback.
  const std::vector<ChipletNode> walked = collectChiplets(root);
  getDb()->constructUnfoldedModel();
  const std::vector<ChipletNode> unfolded = collectChiplets(root);

  auto paths = [](const std::vector<ChipletNode>& nodes) {
    std::set<std::string> out;
    for (const ChipletNode& node : nodes) {
      out.insert(node.path);
    }
    return out;
  };
  EXPECT_EQ(paths(walked), paths(unfolded))
      << "the unfolded and fallback traversals disagree on chiplet paths, "
         "which are persisted in user cookies";
  EXPECT_EQ(paths(unfolded),
            (std::set<std::string>{"root", "root/die0", "root/die1"}));
}

// A face-down chiplet is MZ: {orient_2d=R0, mirror_z=true}.  Reading only the
// 2D half reports it as R0 and the viewer draws it face-up, which is the bug.
TEST_F(TileGeneratorTest, ChipletReportsMirrorZAsFlipped)
{
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/2);
  auto insts = root->getChipInsts().begin();
  odb::dbChipInst* die0 = *insts;
  odb::dbChipInst* die1 = *++insts;
  die1->setOrient(odb::dbOrientType3D("MZ"));
  getDb()->constructUnfoldedModel();

  const std::vector<ChipletNode> chiplets = collectChiplets(root);
  const ChipletNode* up = findChiplet(chiplets, "root/" + die0->getName());
  const ChipletNode* down = findChiplet(chiplets, "root/" + die1->getName());
  ASSERT_NE(up, nullptr);
  ASSERT_NE(down, nullptr);
  EXPECT_FALSE(up->isFlipped());
  EXPECT_TRUE(down->isFlipped())
      << "an MZ chiplet is not reported as face-down, "
         "so the viewer cannot reverse its stack";
  // MZ leaves XY alone, which is what lets the R0 fast path still render it.
  EXPECT_EQ(down->world_xfm.getOrient(), odb::dbOrientType::R0);
}

// mirror_z accumulates by XOR down the hierarchy: a flipped chiplet inside a
// flipped one is face-up again.  The transform already carries that, so the
// node must not re-derive the flag from its own dbChipInst.
TEST_F(TileGeneratorTest, ChipletFlipCancelsWhenNested)
{
  odb::dbChip* mid = odb::dbChip::create(
      getDb(), nullptr, "mid", odb::dbChip::ChipType::HIER);
  odb::dbChipInst* inner = odb::dbChipInst::create(mid, chip_, "inner");
  inner->setOrient(odb::dbOrientType3D("MZ"));

  odb::dbChip* root = odb::dbChip::create(
      getDb(), nullptr, "root", odb::dbChip::ChipType::HIER);
  getDb()->setTopChip(root);
  odb::dbChipInst* outer = odb::dbChipInst::create(root, mid, "outer");
  outer->setOrient(odb::dbOrientType3D("MZ"));
  getDb()->constructUnfoldedModel();

  const std::vector<ChipletNode> chiplets = collectChiplets(root);
  const ChipletNode* leaf = findChiplet(chiplets, "root/outer/inner");
  ASSERT_NE(leaf, nullptr) << "the HIER ancestor's leaf is missing: the "
                              "unfolded model skips HIER chips, so its "
                              "descendants have to be rebuilt from the path";
  EXPECT_FALSE(leaf->isFlipped())
      << "MZ inside MZ is face-up again, but the chiplet reports face-down";

  // The HIER node itself owns no block but still groups the UI trees.
  const ChipletNode* group = findChiplet(chiplets, "root/outer");
  ASSERT_NE(group, nullptr) << "HIER grouping node dropped from the tree";
  EXPECT_TRUE(group->isFlipped());
}

// The cache fingerprint used to be (root, chip-inst count), which a reorient
// does not change: flipping a chiplet from Tcl left the viewer showing the old
// stack until the design was reloaded.
TEST_F(TileGeneratorTest, ChipletCacheNoticesAReorient)
{
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  odb::dbChipInst* die0 = *root->getChipInsts().begin();
  makeTileGen();

  const ChipletNode* before
      = findChiplet(tile_gen_->chiplets(), "root/" + die0->getName());
  ASSERT_NE(before, nullptr);
  ASSERT_FALSE(before->isFlipped());

  die0->setOrient(odb::dbOrientType3D("MZ"));

  const ChipletNode* after
      = findChiplet(tile_gen_->chiplets(), "root/" + die0->getName());
  ASSERT_NE(after, nullptr);
  EXPECT_TRUE(after->isFlipped())
      << "the chiplet cache did not notice setOrient, so the viewer keeps "
         "drawing the die face-up";

  // The unfolded model is a load-time snapshot and this read path must not
  // rebuild it (that would free objects a concurrent reader is walking), so
  // the edit has to stay visible on later calls too — not just the one that
  // detected it.
  const ChipletNode* later
      = findChiplet(tile_gen_->chiplets(), "root/" + die0->getName());
  ASSERT_NE(later, nullptr);
  EXPECT_TRUE(later->isFlipped())
      << "the reorient was reported once and then lost, which means a stale "
         "unfolded model was read back";
}

// Compare the two routes node by node.  `path` orders them, so a disagreement
// is reported against the node it belongs to rather than an index.
void expectSameChiplets(const std::vector<ChipletNode>& from_model,
                        const std::vector<ChipletNode>& walked)
{
  ASSERT_EQ(from_model.size(), walked.size());
  for (size_t i = 0; i < walked.size(); ++i) {
    EXPECT_EQ(from_model[i].path, walked[i].path);
    EXPECT_EQ(from_model[i].isFlipped(), walked[i].isFlipped())
        << "flip disagrees at " << walked[i].path;
    // The sort key: if the two routes disagree here they stack the dies
    // differently, which is the whole feature.
    EXPECT_EQ(from_model[i].global_z, walked[i].global_z)
        << "z disagrees at " << walked[i].path;
    EXPECT_EQ(from_model[i].world_xfm, walked[i].world_xfm)
        << "transform disagrees at " << walked[i].path;
  }
}

// A HIER wrapper holding two dies, all of them at a non-zero z.  A HIER chip
// declares no dimensions, so its own cuboid is degenerate — the wrapper's z can
// only come from what it contains, and the offsets are what make the two ways
// of deciding that tell apart.
odb::dbChip* makeNestedChipletRoot(odb::dbDatabase* db,
                                   odb::dbChip* master,
                                   const int wrapper_z,
                                   const int lower_z,
                                   const int upper_z)
{
  odb::dbChip* wrapper = odb::dbChip::create(
      db, nullptr, "wrapper", odb::dbChip::ChipType::HIER);
  odb::dbChipInst* lower = odb::dbChipInst::create(wrapper, master, "lower");
  lower->setLoc(odb::Point3D(0, 0, lower_z));
  odb::dbChipInst* upper = odb::dbChipInst::create(wrapper, master, "upper");
  upper->setLoc(odb::Point3D(0, 0, upper_z));

  odb::dbChip* root
      = odb::dbChip::create(db, nullptr, "root", odb::dbChip::ChipType::HIER);
  db->setTopChip(root);
  odb::dbChipInst* wrap_inst = odb::dbChipInst::create(root, wrapper, "wrap");
  wrap_inst->setLoc(odb::Point3D(0, 0, wrapper_z));
  return root;
}

// Regression for the PR #11429 review: a HIER wrapper's z was decided one way
// when read off the unfolded model (lowest leaf it contains) and another way
// when walked (the wrapper's own degenerate cuboid).  The two agree only when
// the lowest child sits at local z 0; with real offsets they diverge, and since
// global_z is the sort key, sibling wrappers can swap order the moment an edit
// switches the cache to the walked route.
TEST_F(TileGeneratorTest, NestedHierGroupsGetTheSameZFromBothRoutes)
{
  odb::dbChip* root = makeNestedChipletRoot(getDb(),
                                            chip_,
                                            /*wrapper_z=*/7000,
                                            /*lower_z=*/1000,
                                            /*upper_z=*/5000);
  getDb()->constructUnfoldedModel();

  expectSameChiplets(collectChiplets(root, /*use_unfolded_model=*/true),
                     collectChiplets(root, /*use_unfolded_model=*/false));
}

// Reading the model is opt-out precisely so an edited hierarchy can be walked
// instead of rebuilt.  Both routes have to agree, or that fallback silently
// changes what the viewer shows.
TEST_F(TileGeneratorTest, WalkingMatchesTheUnfoldedModelAfterAReorient)
{
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/2);
  auto insts = root->getChipInsts().begin();
  odb::dbChipInst* die0 = *insts;
  die0->setOrient(odb::dbOrientType3D("MZ_MX"));
  getDb()->constructUnfoldedModel();

  const std::vector<ChipletNode> from_model
      = collectChiplets(root, /*use_unfolded_model=*/true);
  const std::vector<ChipletNode> walked
      = collectChiplets(root, /*use_unfolded_model=*/false);

  expectSameChiplets(from_model, walked);
}

// save_image composites in paintOrderLayers() order, so an exported PNG has to
// follow the same reversal the screen does — otherwise the two disagree for the
// exact designs this feature is about (PR #11429 review).
TEST_F(TileGeneratorTest, SaveImageOrderReversesAFlippedChiplet)
{
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  odb::dbChipInst* die0 = *root->getChipInsts().begin();
  getDb()->constructUnfoldedModel();
  makeTileGen();

  const std::vector<PaintLayer> upright = tile_gen_->paintOrderLayers();
  ASSERT_GT(upright.size(), 1u) << "the fixture tech has to contribute layers";

  die0->setOrient(odb::dbOrientType3D("MZ"));
  const std::vector<PaintLayer> flipped = tile_gen_->paintOrderLayers();

  // With a single die, turning it over reverses its whole stack: the routing
  // layers come first and the category folders trail them, which is the exact
  // reverse of the upright walk.
  std::vector<PaintLayer> upright_reversed = upright;
  std::ranges::reverse(upright_reversed);
  EXPECT_EQ(flipped, upright_reversed)
      << "a face-down die exports in the same order as it is drawn on screen";
}

// Two dies on one tech list their rows apart, a face-down die's in reverse, so
// the export can order them as the screen does (#11886).
TEST_F(TileGeneratorTest, PaintOrderSeparatesDiesSharingATech)
{
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/2);
  root->findChipInst("die1")->setOrient(odb::dbOrientType3D("MZ"));
  getDb()->constructUnfoldedModel();
  makeTileGen();

  const std::vector<PaintLayer> order = tile_gen_->paintOrderLayers();
  auto rows_of = [&order](const std::string& path) {
    std::vector<std::string> names;
    for (const PaintLayer& entry : order) {
      if (entry.chiplet == path) {
        names.push_back(entry.layer);
      }
    }
    return names;
  };
  const std::vector<std::string> die0 = rows_of("root/die0");
  std::vector<std::string> die1 = rows_of("root/die1");
  ASSERT_GT(die0.size(), 1u) << "the fixture tech has to contribute layers";
  EXPECT_EQ(die0.size() + die1.size(), order.size())
      << "a row belongs to neither die";
  std::ranges::reverse(die1);
  EXPECT_EQ(die1, die0)
      << "the face-down die must list the same layers, in reverse";
}

// Two instances of the fixture's chip side by side with a gap between them, so
// a z=0 tile splits into a die0 part and a die1 part at splitPx().
class SideBySideDiesTest : public TileGeneratorTest
{
 protected:
  static constexpr int kDie1X = 200000;  // die0 spans x 0..100000
  static constexpr int kGapMidX = 150000;

  void makeDies()
  {
    odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, 2);
    root->findChipInst("die1")->setLoc(odb::Point3D(kDie1X, 0, 0));
    makeTileGen();
    tile_gen_->eagerInit();
  }

  // The z=0 tile of `layer` under the visibility in `json`, decoded.
  std::vector<unsigned char> tile(const std::string& layer,
                                  std::string_view json,
                                  unsigned& width)
  {
    TileVisibility vis;
    vis.parseFromJson(parseObj(json));
    unsigned height = 0;
    return decodePng(
        tile_gen_->generateTile(layer, 0, 0, 0, vis), width, height);
  }

  // The tile column in the gap between the dies.
  int splitPx(const unsigned width) const
  {
    return colOf(tile_gen_->getBounds(), width, kGapMidX);
  }

  // Columns [x0, x1) of a decoded tile, row by row.
  static std::vector<unsigned char> columns(
      const std::vector<unsigned char>& rgba,
      const unsigned width,
      const int x0,
      const int x1)
  {
    std::vector<unsigned char> out;
    const size_t row_bytes = 4UL * width;
    for (size_t row = 0; row + row_bytes <= rgba.size(); row += row_bytes) {
      out.insert(out.end(),
                 rgba.begin() + static_cast<std::ptrdiff_t>(row + 4UL * x0),
                 rgba.begin() + static_cast<std::ptrdiff_t>(row + 4UL * x1));
    }
    return out;
  }
};

// Each Display Controls row asks for its own die.  A metal1 tile drawing both
// dies is why hiding one die's row changed nothing, and why the topmost metal1
// pane painted both dies in its own die's order (#11886).
TEST_F(SideBySideDiesTest, ScopedTileDrawsOnlyItsOwnDie)
{
  addM1Stripe(10000, 40000, 90000, 60000);
  makeDies();

  unsigned w = 0;
  const auto both = tile("metal1", "{}", w);
  const auto die0 = tile("metal1", R"({"chiplet":"root/die0"})", w);
  const auto die1 = tile("metal1", R"({"chiplet":"root/die1"})", w);
  const int split = splitPx(w);
  const int end = static_cast<int>(w);

  ASSERT_TRUE(hasNonTransparentPixel(columns(both, w, 0, split)));
  ASSERT_TRUE(hasNonTransparentPixel(columns(both, w, split, end)));
  EXPECT_FALSE(hasNonTransparentPixel(columns(die0, w, split, end)))
      << "a metal1 row of die0 drew die1's metal1";
  EXPECT_FALSE(hasNonTransparentPixel(columns(die1, w, 0, split)))
      << "a metal1 row of die1 drew die0's metal1";
  EXPECT_TRUE(columns(die0, w, 0, split) == columns(both, w, 0, split))
      << "die0's own metal1 changed when drawn alone";
  EXPECT_TRUE(columns(die1, w, split, end) == columns(both, w, split, end))
      << "die1's own metal1 changed when drawn alone";
}

TEST_F(TileGeneratorTest, TileVisibilityParsesChipletScopeAndExceptions)
{
  TileVisibility vis;
  vis.parseFromJson(parseObj(R"({"chiplet":"top/die0",
      "visible_layers":["metal1","metal2"],
      "chiplet_hidden_layers":{"top/die0":["metal1"]},
      "chiplet_nonselectable_layers":{"top/die1":["metal2"]}})"));
  EXPECT_EQ(vis.chiplet, "top/die0");
  EXPECT_TRUE(vis.isLayerHiddenOn("top/die0", "metal1"));
  EXPECT_FALSE(vis.isLayerHiddenOn("top/die1", "metal1"));
  EXPECT_FALSE(vis.isLayerSelectableOn("top/die1", "metal2"));
  EXPECT_TRUE(vis.isLayerSelectableOn("top/die0", "metal2"));

  // The die being drawn hides its own names on top of visible_layers, and
  // still does when no visible_layers list was sent.
  EXPECT_TRUE(vis.isLayerShown("metal1"));
  vis.hidden_here = &vis.chiplet_hidden_layers.at("top/die0");
  EXPECT_FALSE(vis.isLayerShown("metal1"));
  EXPECT_TRUE(vis.isLayerShown("metal2"));
  EXPECT_FALSE(vis.isLayerShown("metal3")) << "not in visible_layers";
  vis.has_visible_layers = false;
  EXPECT_FALSE(vis.isLayerShown("metal1"));
  EXPECT_TRUE(vis.isLayerShown("metal3"));
  vis.hidden_here = nullptr;

  // The entry cap counts paths too, not only the names under them.
  std::string many = R"({"chiplet_hidden_layers":{)";
  for (int i = 0; i < 20000; ++i) {
    many += (i ? ",\"p" : "\"p") + std::to_string(i) + "\":[]";
  }
  many += "}}";
  TileVisibility capped;
  capped.parseFromJson(parseObj(many));
  EXPECT_LE(capped.chiplet_hidden_layers.size(), 10000u);

  // A request without the fields leaves nothing behind from the last one.
  vis.parseFromJson(parseObj("{}"));
  EXPECT_TRUE(vis.chiplet.empty());
  EXPECT_FALSE(vis.isLayerHiddenOn("top/die0", "metal1"));
  EXPECT_TRUE(vis.isLayerSelectableOn("top/die1", "metal2"));
}

// visible_layers is the union over the dies, so hiding metal1 on die0 alone has
// to reach the _pins pass through the per-die exception.
TEST_F(SideBySideDiesTest, PinMarkersHideOnOneDieOnly)
{
  makeBTermAtEdge("pin_m1", "metal1", 0, 40000, 200, 200);
  makeDies();

  unsigned w = 0;
  const auto shown
      = tile("_pins", R"({"pins":true,"visible_layers":["metal1"]})", w);
  const auto hidden = tile("_pins", R"({"pins":true,"visible_layers":[]})", w);
  const auto mixed = tile("_pins",
                          R"({"pins":true,"visible_layers":["metal1"],
      "chiplet_hidden_layers":{"root/die0":["metal1"]}})",
                          w);
  const int split = splitPx(w);
  const int end = static_cast<int>(w);

  ASSERT_FALSE(columns(shown, w, 0, split) == columns(hidden, w, 0, split))
      << "the fixture's pin marker does not show on die0";
  EXPECT_TRUE(columns(mixed, w, 0, split) == columns(hidden, w, 0, split))
      << "die0 still draws the pin of a layer it hides";
  EXPECT_TRUE(columns(mixed, w, split, end) == columns(shown, w, split, end))
      << "die1 lost the pin of a layer only die0 hides";

  // With no visible_layers list (save_image -web), the exception still holds.
  const auto unlisted = tile("_pins",
                             R"({"pins":true,
      "chiplet_hidden_layers":{"root/die0":["metal1"]}})",
                             w);
  EXPECT_TRUE(columns(unlisted, w, 0, split) == columns(hidden, w, 0, split))
      << "die0 draws a hidden layer's pin when no visible_layers was sent";
  EXPECT_TRUE(columns(unlisted, w, split, end)
              == columns(shown, w, split, end));
}

TEST_F(SideBySideDiesTest, SelectAtHonoursPerDieHiddenAndUnselectableLayers)
{
  makeBTermAtEdge("pin_m1", "metal1", 1000, 40000, 2000, 2000);
  makeDies();

  // Inside the pin box on die0, and the same spot on die1.
  constexpr int kX0 = 2000;
  constexpr int kX1 = kX0 + kDie1X;
  constexpr int kY = 41000;
  auto picks = [&](const int x, std::string_view json) {
    TileVisibility vis;
    vis.parseFromJson(parseObj(json));
    return tile_gen_->selectAt(x, kY, /*zoom=*/0, vis).size();
  };
  ASSERT_EQ(picks(kX0, "{}"), 1u);
  ASSERT_EQ(picks(kX1, "{}"), 1u);

  constexpr std::string_view kHidden
      = R"({"chiplet_hidden_layers":{"root/die0":["metal1"]}})";
  EXPECT_EQ(picks(kX0, kHidden), 0u) << "picked a layer die0 hides";
  EXPECT_EQ(picks(kX1, kHidden), 1u);

  constexpr std::string_view kUnselectable
      = R"({"chiplet_nonselectable_layers":{"root/die0":["metal1"]}})";
  EXPECT_EQ(picks(kX0, kUnselectable), 0u)
      << "picked a layer die0 made unselectable";
  EXPECT_EQ(picks(kX1, kUnselectable), 1u);
}

// Several dies get extents of their own, in world DBU, so a row's tiles can be
// skipped outside its die.
TEST_F(SideBySideDiesTest, LayerExtentsCoverEachDie)
{
  addM1Stripe(10000, 40000, 90000, 60000);
  makeDies();

  const auto extents = tile_gen_->layerExtents();
  ASSERT_TRUE(extents->supported);
  EXPECT_TRUE(extents->layers.empty())
      << "the single-die extents must not stand in for several dies";
  ASSERT_TRUE(extents->chiplets.contains("root/die0"));
  ASSERT_TRUE(extents->chiplets.contains("root/die1"));
  const auto& die0 = extents->chiplets.at("root/die0");
  const auto& die1 = extents->chiplets.at("root/die1");

  const std::optional<odb::Rect>& m1_die0 = die0.layers.at("metal1").shapes;
  const std::optional<odb::Rect>& m1_die1 = die1.layers.at("metal1").shapes;
  ASSERT_TRUE(m1_die0.has_value());
  ASSERT_TRUE(m1_die1.has_value());
  EXPECT_EQ(m1_die1->xMin(), m1_die0->xMin() + kDie1X)
      << "die1's extent was left in its own frame";
  EXPECT_EQ(m1_die1->yMin(), m1_die0->yMin());

  // The outline edges, together, span the die where it sits in the world; a
  // rectangle has four, with no point left over from the closed ring.
  ASSERT_EQ(die1.outline.size(), 4u);
  odb::Rect outline = die1.outline.front();
  for (const odb::Rect& edge : die1.outline) {
    outline.merge(edge);
  }
  EXPECT_EQ(outline, odb::Rect(kDie1X, 0, kDie1X + 100000, 100000));

  // What the client reads: the same entries, per die.
  const boost::json::object resp = serializeLayerExtentsResponse(*tile_gen_);
  ASSERT_TRUE(resp.at("supported").as_bool());
  EXPECT_TRUE(resp.at("layers").as_object().empty());
  ASSERT_TRUE(resp.contains("chiplets"));
  const auto& json_die1
      = resp.at("chiplets").as_object().at("root/die1").as_object();
  EXPECT_FALSE(json_die1.at("outline").as_array().empty());
  EXPECT_TRUE(json_die1.at("layers").as_object().contains("metal1"));
  EXPECT_TRUE(json_die1.at("gated").as_object().contains("inst_pins"));
}

// save_image and save_report skip a row's tile by the same test the client
// makes before requesting it.
TEST_F(SideBySideDiesTest, RowMayDrawFollowsTheDieExtents)
{
  addM1Stripe(40000, 40000, 60000, 60000);
  makeDies();

  const auto extents = tile_gen_->layerExtents();
  const PaintLayer die0_m1{.layer = "metal1", .chiplet = "root/die0"};
  const odb::Rect on_die0(45000, 45000, 55000, 55000);
  const odb::Rect on_die1(45000 + kDie1X, 45000, 55000 + kDie1X, 55000);
  const odb::Rect inside_die0_empty(20000, 20000, 30000, 30000);
  TileVisibility vis;
  EXPECT_TRUE(TileGenerator::rowMayDraw(*extents, die0_m1, on_die0, vis));
  EXPECT_FALSE(TileGenerator::rowMayDraw(*extents, die0_m1, on_die1, vis))
      << "die0's row would render over die1";
  EXPECT_FALSE(
      TileGenerator::rowMayDraw(*extents, die0_m1, inside_die0_empty, vis))
      << "nothing of metal1 there, and the outline is far";

  const PaintLayer pseudo{.layer = "_instances", .chiplet = ""};
  EXPECT_TRUE(TileGenerator::rowMayDraw(*extents, pseudo, on_die1, vis));
  vis.tracks_pref = true;
  EXPECT_TRUE(TileGenerator::rowMayDraw(*extents, die0_m1, on_die1, vis))
      << "tracks draw without being in the extents";
}

// A Tcl setLoc moves a die without any callback; the tcl_eval handler has to
// turn it into the edit clients refresh on.
TEST_F(SideBySideDiesTest, ChipletEditsCountAsDesignEdits)
{
  makeDies();
  int refreshes = 0;
  tile_gen_->setDesignChangedCallback([&refreshes] { ++refreshes; });
  tile_gen_->tileCachePut("key", {1, 2, 3}, tile_gen_->searchRevision());

  // eagerInit() took the loaded design as the baseline.
  tile_gen_->noticeChipletEdits();
  EXPECT_EQ(refreshes, 0);
  EXPECT_EQ(tile_gen_->tileCacheSize(), 1u);

  getDb()->getChip()->findChipInst("die1")->setLoc(
      odb::Point3D(kDie1X + 50000, 0, 0));
  tile_gen_->noticeChipletEdits();
  EXPECT_EQ(refreshes, 1) << "a moved die did not reach the clients";
  EXPECT_EQ(tile_gen_->tileCacheSize(), 0u)
      << "tiles of the die's old position stayed cached";

  tile_gen_->noticeChipletEdits();
  EXPECT_EQ(refreshes, 1) << "an edit already announced was announced again";
  tile_gen_->setDesignChangedCallback(nullptr);
}

// A tile drawn before a die moved is not cached once the move is noticed.
TEST_F(SideBySideDiesTest, ATileRenderedBeforeAChipletMoveIsNotCached)
{
  makeDies();
  const uint64_t rendered_at = tile_gen_->searchRevision();
  getDb()->getChip()->findChipInst("die1")->setLoc(
      odb::Point3D(kDie1X + 50000, 0, 0));
  tile_gen_->noticeChipletEdits();

  tile_gen_->tileCachePut("before", {1}, rendered_at);
  EXPECT_EQ(tile_gen_->tileCacheSize(), 0u);
  tile_gen_->tileCachePut("after", {1}, tile_gen_->searchRevision());
  EXPECT_EQ(tile_gen_->tileCacheSize(), 1u);
}

// Records the tech layer of each Renderer::drawLayer pass while it lives.
struct LayerPassRecorder
{
  std::vector<odb::dbTechLayer*> layers;

  LayerPassRecorder()
  {
    TileGenerator::setRendererHooks({
        .draw =
            [this](std::vector<unsigned char>&,
                   const TileFrame&,
                   bool,
                   odb::dbTechLayer* layer) {
              if (layer != nullptr) {
                layers.push_back(layer);
              }
            },
    });
  }
  LayerPassRecorder(const LayerPassRecorder&) = delete;
  LayerPassRecorder& operator=(const LayerPassRecorder&) = delete;
  ~LayerPassRecorder() { TileGenerator::setRendererHooks({}); }
};

// Renderers draw in world space and know nothing of dies: their per-layer pass
// goes on the row the client names host, not once per die sharing the layer.
TEST_F(SideBySideDiesTest, RendererLayerPassRunsOnTheHostRow)
{
  makeDies();
  LayerPassRecorder recorder;
  unsigned w = 0;
  tile("metal1",
       R"({"chiplet":"root/die0","debug_renderers":true,"debug_live":true})",
       w);
  EXPECT_TRUE(recorder.layers.empty())
      << "a row that is not the host drew the pass";
  tile("metal1",
       R"({"chiplet":"root/die1","renderer_host":true,
           "debug_renderers":true,"debug_live":true})",
       w);
  EXPECT_EQ(recorder.layers.size(), 1u)
      << "the host row skipped the renderer's pass";
}

// Two techs can both have a "metal1"; a die's row hands the renderer its own.
TEST_F(TileGeneratorTest, RendererLayerComesFromTheScopedDiesTech)
{
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  odb::dbTech* tech2 = odb::dbTech::create(getDb(), "tech2");
  odb::dbTechLayer* tech2_m1 = odb::dbTechLayer::create(
      tech2, "metal1", odb::dbTechLayerType::ROUTING);
  ASSERT_NE(tech2_m1, nullptr);
  odb::dbChip* chip2 = odb::dbChip::create(getDb(), tech2, "chip2");
  odb::dbBlock* block2 = odb::dbBlock::create(chip2, "block2");
  block2->setDieArea(odb::Rect(0, 0, 100000, 100000));
  odb::dbChipInst::create(root, chip2, "die_b")
      ->setLoc(odb::Point3D(200000, 0, 0));
  makeTileGen();
  tile_gen_->eagerInit();

  LayerPassRecorder recorder;
  TileVisibility vis;
  vis.parseFromJson(parseObj(R"({"chiplet":"root/die_b","renderer_host":true,
      "debug_renderers":true,"debug_live":true})"));
  tile_gen_->generateTile("metal1", 0, 0, 0, vis);

  ASSERT_EQ(recorder.layers.size(), 1u);
  EXPECT_EQ(recorder.layers[0], tech2_m1)
      << "die_b's row was handed the metal1 of another tech";
}

// What the frontend reads to reverse a flipped chiplet's draw order.
TEST_F(TileGeneratorTest, TechResponseReportsTheFullOrientation)
{
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  odb::dbChipInst* die0 = *root->getChipInsts().begin();
  die0->setOrient(odb::dbOrientType3D("MZ"));
  makeTileGen();

  const auto resp = serializeTechResponse(*tile_gen_);

  ASSERT_TRUE(resp.contains("chiplets"));
  const boost::json::object* die_entry = nullptr;
  for (const auto& entry : resp.at("chiplets").as_array()) {
    if (entry.as_object().at("name").as_string() == die0->getName()) {
      die_entry = &entry.as_object();
      break;
    }
  }
  if (die_entry == nullptr) {
    ADD_FAILURE() << "tech response has no chiplet " << die0->getName();
    return;
  }
  EXPECT_EQ(die_entry->at("orient").as_string(), "MZ")
      << "the 3D orientation collapsed to its 2D half, losing the flip";
  EXPECT_TRUE(die_entry->at("mirror_z").as_bool());

  // layer_hierarchy carries it too: that is the tree the frontend walks when
  // it assigns z-indices.
  const auto& hier = resp.at("layer_hierarchy").as_object();
  ASSERT_TRUE(hier.contains("flipped"));
  EXPECT_FALSE(hier.at("flipped").as_bool()) << "the top chip is not flipped";
  const auto& instances = hier.at("instances").as_array();
  ASSERT_FALSE(instances.empty());
  bool saw_flipped_die = false;
  for (const auto& inst : instances) {
    const auto& obj = inst.as_object();
    if (obj.at("name").as_string() == die0->getName()) {
      saw_flipped_die = obj.at("flipped").as_bool();
    }
  }
  EXPECT_TRUE(saw_flipped_die)
      << "layer_hierarchy does not mark the die as flipped, so the frontend "
         "cannot reverse its layer stack";
}

// The 3DBlox case collectTimingPathShapes exists for: a top chip with no block
// of its own, and a pin pair split across two placed chiplets.  Each end has to
// land in top-level coordinates, or the highlight sits on the raw in-die
// position of a die that is elsewhere on the stack.
TEST_F(TileGeneratorTest,
       CollectTimingPathShapesDrawsCrossChipletLineInWorldCoords)
{
  odb::dbInst* buf1 = placeInst("BUF_X16", "buf1", 0, 0);
  odb::dbInst* buf2 = placeInst("BUF_X16", "buf2", 10000, 10000);
  ASSERT_NE(buf1, nullptr);
  ASSERT_NE(buf2, nullptr);

  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/2);
  odb::dbChipInst* die1 = root->findChipInst("die1");
  ASSERT_NE(die1, nullptr);
  // Flipped and offset, so a missing transform is unmistakable.
  die1->setOrient(
      odb::dbOrientType3D(odb::dbOrientType::MY, /*mirror_z=*/true));
  die1->setLoc(odb::Point3D(300000, 40000, 1));

  makeTileGen();
  ASSERT_EQ(tile_gen_->getBlock(), nullptr)
      << "fixture no longer reproduces the block-less top chip";

  TimingPathSummary path;
  path.data_nodes = {
      TimingNode{.pin_name = "die0/buf1/Z"},
      TimingNode{.pin_name = "die1/buf2/A"},
  };

  std::vector<ColoredRect> rects;
  std::vector<FlightLine> lines;
  collectTimingPathShapes(tile_gen_->chiplets(), path, rects, lines);
  ASSERT_EQ(lines.size(), 1u)
      << "cross-chiplet pin pair drew " << lines.size() << " flight lines";

  auto pin_center = [](odb::dbITerm* iterm) {
    int x = 0;
    int y = 0;
    EXPECT_TRUE(iterm->getAvgXY(&x, &y));
    return odb::Point(x, y);
  };
  const odb::Point p1 = pin_center(buf1->findITerm("Z"));
  odb::Point p2 = pin_center(buf2->findITerm("A"));
  const odb::Point p2_raw = p2;
  die1->getTransform().apply(p2);

  // die0 sits at the origin unrotated, so its end is the raw pin location.
  EXPECT_EQ(lines[0].p1, p1);
  EXPECT_NE(lines[0].p2, p2_raw)
      << "chiplet end left at its in-die position, ignoring the placement";
  EXPECT_EQ(lines[0].p2, p2);
}

// Both node lists walk the common clock, and only the wire branch keeps a seen
// set, so a clock hop across chiplets used to be drawn twice -- the capture
// pass repainting the launch pass's line in another color.
TEST_F(TileGeneratorTest, CollectTimingPathShapesDrawsACommonClockHopOnce)
{
  ASSERT_NE(placeInst("BUF_X16", "buf1", 0, 0), nullptr);
  ASSERT_NE(placeInst("BUF_X16", "buf2", 10000, 10000), nullptr);
  odb::dbChip* root = makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/2);
  ASSERT_NE(root->findChipInst("die1"), nullptr);
  makeTileGen();

  const std::vector<TimingNode> hop = {
      TimingNode{.pin_name = "die0/buf1/Z", .is_clock = true},
      TimingNode{.pin_name = "die1/buf2/A", .is_clock = true},
  };
  TimingPathSummary path;
  path.data_nodes = hop;
  path.capture_nodes = hop;

  std::vector<ColoredRect> rects;
  std::vector<FlightLine> lines;
  collectTimingPathShapes(tile_gen_->chiplets(), path, rects, lines);
  EXPECT_EQ(lines.size(), 1u) << "common clock hop drawn once per node list";
}

// Selecting a pin in the path detail highlights its stage.  On an unrouted net
// that is a flight line, which needs the neighbor pin on the net as its other
// end; either end of the hop selects the same line.
TEST_F(TileGeneratorTest, CollectTimingStageShapesDrawsUnroutedHop)
{
  odb::dbInst* buf1 = placeInst("BUF_X16", "buf1", 0, 0);
  odb::dbInst* buf2 = placeInst("BUF_X16", "buf2", 10000, 10000);
  ASSERT_NE(buf1, nullptr);
  ASSERT_NE(buf2, nullptr);
  odb::dbNet* net = odb::dbNet::create(block_, "n1");
  buf1->findITerm("Z")->connect(net);
  buf2->findITerm("A")->connect(net);
  ASSERT_EQ(net->getWire(), nullptr) << "net must be unrouted for this test";
  makeTileGen();

  TimingPathSummary path;
  path.data_nodes = {
      TimingNode{.pin_name = "buf1/A"},
      TimingNode{.pin_name = "buf1/Z"},
      TimingNode{.pin_name = "buf2/A"},
      TimingNode{.pin_name = "buf2/Z"},
  };

  int x = 0;
  int y = 0;
  ASSERT_TRUE(buf1->findITerm("Z")->getAvgXY(&x, &y));
  const odb::Point drv(x, y);
  ASSERT_TRUE(buf2->findITerm("A")->getAvgXY(&x, &y));
  const odb::Point snk(x, y);

  const Color yellow{.r = 255, .g = 255, .b = 0, .a = 180};
  for (const char* pin : {"buf1/Z", "buf2/A"}) {
    std::vector<ColoredRect> rects;
    std::vector<FlightLine> lines;
    collectTimingStageShapes(
        tile_gen_->chiplets(), path, pin, yellow, rects, lines);
    ASSERT_EQ(lines.size(), 1u) << "no stage flight line for " << pin;
    EXPECT_EQ(lines[0].p1, drv) << pin;
    EXPECT_EQ(lines[0].p2, snk) << pin;
    EXPECT_TRUE(rects.empty()) << pin;
  }
}

TEST_F(TileGeneratorTest, SerializeTechResponseIncludesLayerColors)
{
  makeTileGen();
  const std::string json
      = boost::json::serialize(serializeTechResponse(*tile_gen_));

  EXPECT_NE(json.find("\"layer_colors\""), std::string::npos)
      << "tech response missing layer_colors key; got: " << json;
  // The metal1 color [0,0,254] should appear since metal1 is layers[0].
  EXPECT_NE(json.find("[0,0,254]"), std::string::npos)
      << "tech response missing metal1 color [0,0,254]; got: " << json;
}

TEST_F(TileGeneratorTest, GenerateTileReturnsValidPng)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  auto png = tile_gen_->generateTile("metal1", 0, 0, 0);
  ASSERT_FALSE(png.empty());

  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_EQ(w, 256u);
  EXPECT_EQ(h, 256u);
}

// A tile must render exactly the DBU window the client's coordinate transform
// assigns to it: [xMin + x*T, xMin + (x+1)*T) with T = maxDXDY/2^z.  T is
// fractional, so the window's origin is fractional too, and truncating it to an
// int (as this code used to) shifts the tile's content by frac(origin) DBU — by
// a DIFFERENT amount in each tile, since each has its own fractional part. That
// is what tears content apart along a shared edge and shows up as a hairline
// seam in the viewer.  The shift is frac * (256*dpr/T) device px: invisible
// while a DBU is smaller than a pixel, and past a pixel wide once you zoom in —
// sooner, and twice as wide, on a HiDPI display.
TEST_F(TileGeneratorTest, TileContentRegistersWithIdealGrid)
{
  constexpr int kZoom = 10;
  const int num_tiles = static_cast<int>(1u << static_cast<unsigned>(kZoom));

  // Pin the block bbox to the same known square as the die, so getBounds()
  // (their union, plus the label margin) is that square, and with it the
  // tile grid derived from it.
  odb::dbMaster* master = lib_->findMaster("BUF_X16");
  ASSERT_NE(master, nullptr);
  block_->setDieArea(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide));
  placeInst("BUF_X16", "buf_ll", 0, 0);
  placeInst("BUF_X16",
            "buf_ur",
            kSeamDieSide - master->getWidth(),
            kSeamDieSide - master->getHeight());

  makeTileGen();
  const odb::Rect bounds = tile_gen_->getBounds();
  ASSERT_EQ(bounds.dx(), bounds.dy()) << "test derives T from a square bounds";
  const double tile_dbu = static_cast<double>(bounds.maxDXDY()) / num_tiles;
  // A fractional tile size is the whole point: with an integer one every origin
  // is exact and there is nothing to get wrong.
  ASSERT_NE(tile_dbu, std::floor(tile_dbu));

  // The two tile columns whose ideal origins have the smallest and the largest
  // fractional part.  Their truncation errors differ the most, so content in
  // one is offset from content in the other by the most the bug can produce.
  int k_lo = -1;
  int k_hi = -1;
  double frac_lo = 2.0;
  double frac_hi = -1.0;
  for (int k = num_tiles / 4; k < num_tiles / 2; ++k) {
    const double org = bounds.xMin() + k * tile_dbu;
    const double frac = org - std::floor(org);
    if (frac < frac_lo) {
      frac_lo = frac;
      k_lo = k;
    }
    if (frac > frac_hi) {
      frac_hi = frac;
      k_hi = k;
    }
  }
  ASSERT_GE(k_lo, 0);
  ASSERT_GE(k_hi, 0);
  // Each stripe below spans 1.5 tiles, so the two must not be neighbours.
  ASSERT_GE(std::abs(k_hi - k_lo), 2);

  // One metal1 stripe per column, its left edge at the column's mid-point.  The
  // stripe runs past the tile's right edge and past both its horizontal edges,
  // so the measured row is uncovered left of the edge and fully covered right
  // of it all the way to the tile border.
  const int row_tile = num_tiles / 2;
  const int y_lo = static_cast<int>(
      std::llround(bounds.yMin() + (row_tile - 1) * tile_dbu));
  const int y_hi = static_cast<int>(
      std::llround(bounds.yMin() + (row_tile + 2) * tile_dbu));
  odb::dbTechLayer* m1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(m1, nullptr);
  odb::dbNet* pwr = odb::dbNet::create(block_, "VDD");
  pwr->setSigType(odb::dbSigType::POWER);
  odb::dbSWire* swire = odb::dbSWire::create(pwr, odb::dbWireType::ROUTED);
  const std::array<int, 2> columns = {k_lo, k_hi};
  std::array<int, 2> edge_dbu = {0, 0};
  for (size_t i = 0; i < columns.size(); ++i) {
    const double org = bounds.xMin() + columns[i] * tile_dbu;
    edge_dbu[i] = static_cast<int>(std::llround(org + tile_dbu / 2));
    odb::dbSBox::create(swire,
                        m1,
                        edge_dbu[i],
                        y_lo,
                        static_cast<int>(std::llround(org + 1.5 * tile_dbu)),
                        y_hi,
                        odb::dbWireShapeType::STRIPE);
  }

  makeTileGen();
  // The stripes sit inside the die, so they must not have moved the bounds the
  // placements above were derived from.
  ASSERT_EQ(tile_gen_->getBounds(), bounds);

  // Client tile y is top-down, the renderer's is bottom-up.
  const int tile_y = num_tiles - 1 - row_tile;
  const TileVisibility vis;
  for (const DprCase& dpr_case : kDprCases) {
    const int dim = tilePxFor(dpr_case);
    const double dpr = dpr_case.dpr;
    const double px_per_dbu = dim / tile_dbu;
    for (size_t i = 0; i < columns.size(); ++i) {
      unsigned w = 0;
      unsigned h = 0;
      const std::vector<unsigned char> rgba
          = decodePng(tile_gen_->generateTile("metal1",
                                              kZoom,
                                              columns[i],
                                              tile_y,
                                              vis,
                                              {},
                                              {},
                                              {},
                                              {},
                                              nullptr,
                                              nullptr,
                                              nullptr,
                                              nullptr,
                                              dpr,
                                              dim),
                      w,
                      h);
      ASSERT_EQ(w, static_cast<unsigned>(dim));
      const double org = bounds.xMin() + columns[i] * tile_dbu;
      const double expected = (edge_dbu[i] - org) * px_per_dbu;
      const double measured = coverageEdgeX(rgba, dim, dim / 2);
      EXPECT_NEAR(measured, expected, 1.0)
          << dpr_case.what << ": tile column " << columns[i] << " at dpr "
          << dpr << " (" << dim << " px)" << ": stripe edge at " << edge_dbu[i]
          << " dbu renders " << (measured - expected)
          << " px from where the ideal tile origin " << org
          << " puts it (tile size " << tile_dbu << " dbu)";
    }
  }
}

// The client names the pixel count it will display the tile in, instead of the
// server deriving it from a rounded dpr.  A tile's CSS box is a whole number of
// device pixels only when tileSize*dpr is an integer: at a 1.6667 display scale
// (a 166% desktop, and the ratio this was reported on) 256 CSS px is 426.67
// device px, so any size derived here is one the browser has to resample —
// which softens every tile edge and puts the boundaries off the device grid.
TEST_F(TileGeneratorTest, ExplicitTilePixelCountIsHonoured)
{
  constexpr int kZoom = 10;
  const int num_tiles = static_cast<int>(1u << static_cast<unsigned>(kZoom));
  // What a 255 CSS px tile is worth on a 1.6667 display: whole, unlike 256.
  constexpr int kDeviceExactPx = 425;
  const double dpr = 425.0 / 255.0;

  odb::dbMaster* master = lib_->findMaster("BUF_X16");
  ASSERT_NE(master, nullptr);
  block_->setDieArea(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide));
  placeInst("BUF_X16", "buf_ll", 0, 0);
  placeInst("BUF_X16",
            "buf_ur",
            kSeamDieSide - master->getWidth(),
            kSeamDieSide - master->getHeight());

  makeTileGen();
  const odb::Rect bounds = tile_gen_->getBounds();
  const double tile_dbu = static_cast<double>(bounds.maxDXDY()) / num_tiles;

  const int column = num_tiles / 2;
  const int row_tile = num_tiles / 2;
  const double org = bounds.xMin() + column * tile_dbu;
  const int edge_dbu = static_cast<int>(std::llround(org + tile_dbu / 2));
  odb::dbTechLayer* m1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(m1, nullptr);
  odb::dbNet* pwr = odb::dbNet::create(block_, "VDD");
  pwr->setSigType(odb::dbSigType::POWER);
  odb::dbSWire* swire = odb::dbSWire::create(pwr, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      swire,
      m1,
      edge_dbu,
      static_cast<int>(std::llround(bounds.yMin() + (row_tile - 1) * tile_dbu)),
      static_cast<int>(std::llround(org + 1.5 * tile_dbu)),
      static_cast<int>(std::llround(bounds.yMin() + (row_tile + 2) * tile_dbu)),
      odb::dbWireShapeType::STRIPE);

  makeTileGen();
  ASSERT_EQ(tile_gen_->getBounds(), bounds);

  const TileVisibility vis;
  unsigned w = 0;
  unsigned h = 0;
  const std::vector<unsigned char> rgba
      = decodePng(tile_gen_->generateTile("metal1",
                                          kZoom,
                                          column,
                                          num_tiles - 1 - row_tile,
                                          vis,
                                          {},
                                          {},
                                          {},
                                          {},
                                          nullptr,
                                          nullptr,
                                          nullptr,
                                          nullptr,
                                          dpr,
                                          kDeviceExactPx),
                  w,
                  h);
  // Exactly the count asked for -- NOT lround(256*dpr), which would be 427.
  EXPECT_EQ(w, static_cast<unsigned>(kDeviceExactPx));
  EXPECT_EQ(h, static_cast<unsigned>(kDeviceExactPx));
  EXPECT_NE(w, static_cast<unsigned>(std::lround(kTileSize * dpr)));

  // ...and the content still registers on the ideal grid at that size.
  const double expected = (edge_dbu - org) * (kDeviceExactPx / tile_dbu);
  EXPECT_NEAR(
      coverageEdgeX(rgba, kDeviceExactPx, kDeviceExactPx / 2), expected, 1.0);
}

// The symptom the registration above is the cause of: a shape crossing a tile
// boundary must arrive whole.  Two neighbours each rendering their own
// slightly-shifted DBU window either skip a strip of the design between them
// (the dark hairline the viewer shows) or draw one strip twice.
//
// Measured differentially, against an identical stripe that crosses no seam:
// a stripe's own edges cost a pixel or two of coverage to the band-limiting
// filter (whose undershoot clips at alpha 0), and charging that to the seam
// would make this test fail on a perfectly continuous tiling.  The difference
// between the two isolates what the seam alone costs.
TEST_F(TileGeneratorTest, ShapeCrossingTileSeamStaysWhole)
{
  constexpr int kZoom = 10;
  const int num_tiles = static_cast<int>(1u << static_cast<unsigned>(kZoom));

  odb::dbMaster* master = lib_->findMaster("BUF_X16");
  ASSERT_NE(master, nullptr);
  block_->setDieArea(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide));
  placeInst("BUF_X16", "buf_ll", 0, 0);
  placeInst("BUF_X16",
            "buf_ur",
            kSeamDieSide - master->getWidth(),
            kSeamDieSide - master->getHeight());

  makeTileGen();
  const odb::Rect bounds = tile_gen_->getBounds();
  const double tile_dbu = static_cast<double>(bounds.maxDXDY()) / num_tiles;
  ASSERT_NE(tile_dbu, std::floor(tile_dbu));

  // Two stripes of the same width in the same tile row: the reference sits
  // inside one tile, the subject straddles that tile's right edge.  A vertical
  // gap between them (0.7T .. 0.75T) keeps their coverage separable by column.
  const int column = num_tiles / 2;
  const double org = bounds.xMin() + column * tile_dbu;
  const int ref_lo = static_cast<int>(std::llround(org + 0.2 * tile_dbu));
  const int ref_hi = static_cast<int>(std::llround(org + 0.7 * tile_dbu));
  const int seam_lo = static_cast<int>(std::llround(org + 0.75 * tile_dbu));
  const int seam_hi = static_cast<int>(std::llround(org + 1.25 * tile_dbu));
  const int row_tile = num_tiles / 2;
  const int y_lo = static_cast<int>(
      std::llround(bounds.yMin() + (row_tile - 1) * tile_dbu));
  const int y_hi = static_cast<int>(
      std::llround(bounds.yMin() + (row_tile + 2) * tile_dbu));

  odb::dbTechLayer* m1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(m1, nullptr);
  odb::dbNet* pwr = odb::dbNet::create(block_, "VDD");
  pwr->setSigType(odb::dbSigType::POWER);
  odb::dbSWire* swire = odb::dbSWire::create(pwr, odb::dbWireType::ROUTED);
  odb::dbSBox::create(
      swire, m1, ref_lo, y_lo, ref_hi, y_hi, odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(
      swire, m1, seam_lo, y_lo, seam_hi, y_hi, odb::dbWireShapeType::STRIPE);

  makeTileGen();
  ASSERT_EQ(tile_gen_->getBounds(), bounds);

  const int tile_y = num_tiles - 1 - row_tile;
  const TileVisibility vis;
  for (const DprCase& dpr_case : kDprCases) {
    const int dim = tilePxFor(dpr_case);
    const double dpr = dpr_case.dpr;
    const double px_per_dbu = dim / tile_dbu;
    std::vector<std::vector<unsigned char>> tiles;
    for (const int tx : {column, column + 1}) {
      unsigned w = 0;
      unsigned h = 0;
      tiles.push_back(decodePng(tile_gen_->generateTile("metal1",
                                                        kZoom,
                                                        tx,
                                                        tile_y,
                                                        vis,
                                                        {},
                                                        {},
                                                        {},
                                                        {},
                                                        nullptr,
                                                        nullptr,
                                                        nullptr,
                                                        nullptr,
                                                        dpr,
                                                        dim),
                                w,
                                h));
      ASSERT_EQ(w, static_cast<unsigned>(dim));
    }
    // Split the first tile's row in the gap between the two stripes.
    const int split = static_cast<int>(0.725 * tile_dbu * px_per_dbu);
    const double ref_covered = coveredWidthPx(tiles[0], dim, dim / 2, 0, split);
    const double seam_covered
        = coveredWidthPx(tiles[0], dim, dim / 2, split, dim)
          + coveredWidthPx(tiles[1], dim, dim / 2, 0, dim);
    const double ref_loss = ref_covered - (ref_hi - ref_lo) * px_per_dbu;
    const double seam_loss = seam_covered - (seam_hi - seam_lo) * px_per_dbu;
    EXPECT_NEAR(seam_loss, ref_loss, 1.0)
        << dpr_case.what << ": at dpr " << dpr
        << " a stripe across the seam between tiles " << column << " and "
        << (column + 1) << " renders " << (seam_loss - ref_loss)
        << " px differently from the same stripe inside one tile: the tiles "
        << (seam_loss < ref_loss ? "skip" : "repeat")
        << " a strip of the design at their shared edge";
  }
}

// Every ratio the viewer can ask for produces a tile of exactly the requested
// size -- the invariant the whole seam fix rests on, since a tile that is not
// the size of its box gets resampled by the browser and its edges fade into its
// neighbours.
TEST_F(TileGeneratorTest, TilePixelCountIsExactAcrossDprMatrix)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  for (const DprCase& dpr_case : kDprCases) {
    const int expected_px = tilePxFor(dpr_case);
    unsigned w = 0;
    unsigned h = 0;
    const std::vector<unsigned char> rgba
        = decodePng(tile_gen_->generateTile("_instances",
                                            0,
                                            0,
                                            0,
                                            TileVisibility(),
                                            {},
                                            {},
                                            {},
                                            {},
                                            nullptr,
                                            nullptr,
                                            nullptr,
                                            nullptr,
                                            dpr_case.dpr,
                                            expected_px),
                    w,
                    h);
    EXPECT_EQ(w, static_cast<unsigned>(expected_px)) << dpr_case.what;
    EXPECT_EQ(h, static_cast<unsigned>(expected_px)) << dpr_case.what;
    EXPECT_EQ(rgba.size(), static_cast<size_t>(expected_px) * expected_px * 4)
        << dpr_case.what;
  }
}

// A client that names no pixel count still gets the historical 256*dpr, so an
// older viewer served by a newer binary is unaffected.
TEST_F(TileGeneratorTest, TilePixelCountFallsBackToDprWhenUnspecified)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  for (const double dpr : {1.0, 1.25, 1.6666666269302368, 2.0, 3.0}) {
    unsigned w = 0;
    unsigned h = 0;
    decodePng(tile_gen_->generateTile("_instances",
                                      0,
                                      0,
                                      0,
                                      TileVisibility(),
                                      {},
                                      {},
                                      {},
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      dpr,
                                      /*tile_px=*/0),
              w,
              h);
    EXPECT_EQ(w, static_cast<unsigned>(std::lround(kTileSize * dpr)))
        << "dpr " << dpr;
    EXPECT_EQ(h, w) << "dpr " << dpr;
  }
}

// The pixel count sizes the tile; the ratio scales what is authored in CSS px
// (fonts, stroke widths, the sub-resolution cull).  They are independent inputs
// -- rendering the same tile at the same size with a different ratio must not
// change its dimensions, only that CSS-authored detail.
TEST_F(TileGeneratorTest, TilePixelCountAndDprAreIndependent)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  constexpr int kPx = 400;
  for (const double dpr : {1.0, 1.6666666269302368, 3.0}) {
    unsigned w = 0;
    unsigned h = 0;
    decodePng(tile_gen_->generateTile("_instances",
                                      0,
                                      0,
                                      0,
                                      TileVisibility(),
                                      {},
                                      {},
                                      {},
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      dpr,
                                      kPx),
              w,
              h);
    EXPECT_EQ(w, static_cast<unsigned>(kPx)) << "dpr " << dpr;
  }
}

// Overlay tiles (selection, DRC markers, timing paths, route guides) are drawn
// on top of the layer tiles, so they have to be rendered at the same pixel
// count and on the same grid.  A 256 px overlay stretched over a 400 px layer
// tile is both blurry and misregistered against the shapes it annotates.
TEST_F(TileGeneratorTest, OverlayTileHonoursTheRequestedPixelCount)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  const odb::Rect bounds = tile_gen_->getBounds();
  const std::vector<odb::Rect> highlight = {bounds};

  for (const DprCase& dpr_case : kDprCases) {
    const int expected_px = tilePxFor(dpr_case);
    unsigned w = 0;
    unsigned h = 0;
    const std::vector<unsigned char> rgba
        = decodePng(tile_gen_->generateOverlayTile(0,
                                                   0,
                                                   0,
                                                   highlight,
                                                   {},
                                                   {},
                                                   {},
                                                   nullptr,
                                                   false,
                                                   {},
                                                   dpr_case.dpr,
                                                   expected_px),
                    w,
                    h);
    EXPECT_EQ(w, static_cast<unsigned>(expected_px)) << dpr_case.what;
    EXPECT_EQ(h, static_cast<unsigned>(expected_px)) << dpr_case.what;
    EXPECT_TRUE(hasNonTransparentPixel(rgba))
        << dpr_case.what << ": highlight must be drawn at every size";
  }
}

// The highlight lands where the layer tile puts the shape, at every size: both
// paths derive their frame from the same exact tile origin.
TEST_F(TileGeneratorTest, OverlayTileRegistersWithTheLayerTileGrid)
{
  constexpr int kZoom = 4;
  const int num_tiles = static_cast<int>(1u << static_cast<unsigned>(kZoom));
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  const odb::Rect bounds = tile_gen_->getBounds();
  const double tile_dbu = static_cast<double>(bounds.maxDXDY()) / num_tiles;

  // A highlight covering the left half of one tile: its right edge is a
  // measurable feature at a known place in the tile.
  const int column = num_tiles / 2;
  const int row = num_tiles / 2;
  const double org_x = bounds.xMin() + column * tile_dbu;
  const double org_y = bounds.yMin() + row * tile_dbu;
  const int edge_dbu = static_cast<int>(std::llround(org_x + tile_dbu / 2));
  const std::vector<odb::Rect> highlight = {
      odb::Rect(static_cast<int>(std::llround(org_x - tile_dbu)),
                static_cast<int>(std::llround(org_y - tile_dbu)),
                edge_dbu,
                static_cast<int>(std::llround(org_y + 2 * tile_dbu))),
  };

  for (const DprCase& dpr_case : kDprCases) {
    const int dim = tilePxFor(dpr_case);
    unsigned w = 0;
    unsigned h = 0;
    const std::vector<unsigned char> rgba
        = decodePng(tile_gen_->generateOverlayTile(kZoom,
                                                   column,
                                                   num_tiles - 1 - row,
                                                   highlight,
                                                   {},
                                                   {},
                                                   {},
                                                   nullptr,
                                                   false,
                                                   {},
                                                   dpr_case.dpr,
                                                   dim),
                    w,
                    h);
    ASSERT_EQ(w, static_cast<unsigned>(dim)) << dpr_case.what;
    // Covered from the tile's left edge up to the highlight's right edge, so
    // the covered-column count is that edge's position in pixels.
    const double expected = (edge_dbu - org_x) * (dim / tile_dbu);
    const double measured = coveredColumns(rgba, dim, dim / 2);
    EXPECT_NEAR(measured, expected, 2.0)
        << dpr_case.what << ": highlight edge at " << edge_dbu
        << " dbu renders " << (measured - expected) << " px from where the "
        << "layer tile grid puts it";
  }
}

TEST_F(TileGeneratorTest, OverlayTileFallsBackToDprWhenUnspecified)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  for (const double dpr : {1.0, 1.25, 1.6666666269302368, 2.0}) {
    unsigned w = 0;
    unsigned h = 0;
    decodePng(tile_gen_->generateOverlayTile(0,
                                             0,
                                             0,
                                             {tile_gen_->getBounds()},
                                             {},
                                             {},
                                             {},
                                             nullptr,
                                             false,
                                             {},
                                             dpr,
                                             /*tile_px=*/0),
              w,
              h);
    EXPECT_EQ(w, static_cast<unsigned>(std::lround(kTileSize * dpr)))
        << "dpr " << dpr;
  }
}

// A net ID kept from before `clear` names no net: the cleared block has no net
// table pages until a net is created.
TEST_F(TileGeneratorTest, RouteGuidesSkipNetsOfAClearedBlock)
{
  odb::dbNet* net = odb::dbNet::create(block_, "guided");
  tst::addGuide(net,
                getDb()->getTech()->findLayer("metal1"),
                odb::Rect(10000, 10000, 90000, 90000));
  const std::set<uint32_t> route_guides = {net->getId()};
  makeTileGen();
  const auto overlay = [&] {
    unsigned w = 0;
    unsigned h = 0;
    return decodePng(
        tile_gen_->generateOverlayTile(0, 0, 0, {}, {}, {}, {}, &route_guides),
        w,
        h);
  };
  ASSERT_TRUE(hasNonTransparentPixel(overlay())) << "the guide is drawn";

  block_->clear();
  block_->setDieArea(odb::Rect(0, 0, 100000, 100000));
  EXPECT_FALSE(hasNonTransparentPixel(overlay()));
}

// Heat-map tiles sit over the layer tiles like overlays do, and were the last
// path still rendering a flat 256 px whatever the display was doing.
TEST_F(TileGeneratorTest, HeatMapTileHonoursTheRequestedPixelCount)
{
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(30000, 30000, 60000, 60000)));

  for (const DprCase& dpr_case : kDprCases) {
    const int expected_px = tilePxFor(dpr_case);
    unsigned w = 0;
    unsigned h = 0;
    const std::vector<unsigned char> rgba
        = decodePng(tile_gen_->generateHeatMapTile(
                        *heatmap_, 0, 0, 0, dpr_case.dpr, expected_px),
                    w,
                    h);
    EXPECT_EQ(w, static_cast<unsigned>(expected_px)) << dpr_case.what;
    EXPECT_EQ(h, static_cast<unsigned>(expected_px)) << dpr_case.what;
    EXPECT_TRUE(hasNonTransparentPixel(rgba))
        << dpr_case.what << ": the populated bin must be drawn at every size";
  }
}

// The bin lands on the same grid as the layers under it, at every size.
TEST_F(TileGeneratorTest, HeatMapTileRegistersWithTheLayerTileGrid)
{
  // A bin covering the middle third of the design, so its edges are interior
  // features whose pixel positions are predictable from the tile frame.
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(30000, 30000, 60000, 60000)));
  const odb::Rect bounds = tile_gen_->getBounds();
  // A bin is 15 um = 30000 DBU (buildSeamDesign's setGridSizes) and at zoom 0
  // one tile spans the whole bounds, so the populated bin covers this fraction
  // of the tile however many pixels wide it is.
  constexpr double kBinDbu = 30000.0;
  const double bin_fraction = kBinDbu / bounds.maxDXDY();

  for (const DprCase& dpr_case : kDprCases) {
    const int dim = tilePxFor(dpr_case);
    unsigned w = 0;
    unsigned h = 0;
    const std::vector<unsigned char> rgba = decodePng(
        tile_gen_->generateHeatMapTile(*heatmap_, 0, 0, 0, dpr_case.dpr, dim),
        w,
        h);
    ASSERT_EQ(w, static_cast<unsigned>(dim)) << dpr_case.what;
    const int covered = coveredColumns(rgba, dim, dim / 2);
    const double expected = bin_fraction * dim;
    EXPECT_NEAR(covered, expected, 0.06 * dim)
        << dpr_case.what << ": bin covers " << covered << " of " << dim
        << " px, expected about " << expected;
  }
}

// Labels are authored in CSS px, so they have to scale with the display: a
// fixed 14 px label on a 3x tile is a third the size it should be.
TEST_F(TileGeneratorTest, HeatMapLabelsScaleWithTheDisplay)
{
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(30000, 30000, 60000, 60000)));

  const auto labelPixels = [&](const double dpr, const int px) {
    unsigned w = 0;
    unsigned h = 0;
    heatmap_->setShowNumbers(true);
    const std::vector<unsigned char> on = decodePng(
        tile_gen_->generateHeatMapTile(*heatmap_, 0, 0, 0, dpr, px), w, h);
    heatmap_->setShowNumbers(false);
    const std::vector<unsigned char> off = decodePng(
        tile_gen_->generateHeatMapTile(*heatmap_, 0, 0, 0, dpr, px), w, h);
    // Pixels the label adds, whatever the fill under it is.
    return textPixels(on, off, Axis::kColumn).size();
  };

  const size_t at_1x = labelPixels(1.0, 256);
  const size_t at_2x = labelPixels(2.0, 512);
  ASSERT_GT(at_1x, 0u) << "the label must render at all";
  // Twice the pixels per CSS px in each direction, so the label spans about
  // twice the columns.  Loose bounds: glyph rasterization is not linear.
  EXPECT_GT(at_2x, at_1x * 3 / 2)
      << "label spanned " << at_2x << " columns at 2x vs " << at_1x
      << " at 1x -- it is not scaling with the display";
  EXPECT_LT(at_2x, at_1x * 3)
      << "label spanned " << at_2x << " columns at 2x vs " << at_1x << " at 1x";
}

TEST_F(TileGeneratorTest, HeatMapTileFallsBackToDprWhenUnspecified)
{
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(30000, 30000, 60000, 60000)));
  for (const double dpr : {1.0, 1.25, 1.6666666269302368, 2.0}) {
    unsigned w = 0;
    unsigned h = 0;
    decodePng(tile_gen_->generateHeatMapTile(*heatmap_, 0, 0, 0, dpr, 0), w, h);
    EXPECT_EQ(w, static_cast<unsigned>(std::lround(kTileSize * dpr)))
        << "dpr " << dpr;
  }
}

TEST_F(TileGeneratorTest, EmptyDesignProducesTransparentTile)
{
  makeTileGen();

  // No instances or routing, so the tile should be transparent.
  auto png = tile_gen_->generateTile("metal1", 0, 0, 0);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels));
}

TEST_F(TileGeneratorTest, PlacedInstanceDrawsPixels)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  // Use the special "_instances" layer to draw instance borders.
  auto png = tile_gen_->generateTile("_instances", 0, 0, 0);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels));
}

TEST_F(TileGeneratorTest, StdcellVisibilityFilter)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  TileVisibility vis;
  vis.stdcells = false;

  auto png = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  // The _instances pass always draws the gray die/core outline (Qt
  // parity); with stdcells hidden nothing else may be visible.
  EXPECT_FALSE(hasNonOutlinePixel(pixels));
}

TEST_F(TileGeneratorTest, IsNetVisibleRespectsSignalType)
{
  odb::dbNet* sig_net = odb::dbNet::create(block_, "sig");
  sig_net->setSigType(odb::dbSigType::SIGNAL);

  odb::dbNet* pwr_net = odb::dbNet::create(block_, "vdd");
  pwr_net->setSigType(odb::dbSigType::POWER);

  odb::dbNet* clk_net = odb::dbNet::create(block_, "clk");
  clk_net->setSigType(odb::dbSigType::CLOCK);

  // Default visibility: all visible
  TileVisibility vis;
  EXPECT_TRUE(vis.isNetVisible(sig_net));
  EXPECT_TRUE(vis.isNetVisible(pwr_net));
  EXPECT_TRUE(vis.isNetVisible(clk_net));

  // Disable signal nets
  vis.net_signal = false;
  EXPECT_FALSE(vis.isNetVisible(sig_net));
  EXPECT_TRUE(vis.isNetVisible(pwr_net));

  // Disable power nets
  vis.net_power = false;
  EXPECT_FALSE(vis.isNetVisible(pwr_net));

  // Disable clock nets
  vis.net_clock = false;
  EXPECT_FALSE(vis.isNetVisible(clk_net));
}

TEST_F(TileGeneratorTest, TileVisibilityDefaults)
{
  TileVisibility vis;
  EXPECT_TRUE(vis.stdcells);
  EXPECT_TRUE(vis.macros);
  EXPECT_TRUE(vis.routing);
  EXPECT_TRUE(vis.special_nets);
  EXPECT_TRUE(vis.pins);
  EXPECT_TRUE(vis.pin_markers);
  EXPECT_TRUE(vis.pin_names);
  EXPECT_TRUE(vis.inst_pins);
  // The one unchecked leaf under Instances in the Qt display controls.
  EXPECT_FALSE(vis.inst_pin_names);
  EXPECT_TRUE(vis.blockages);
  EXPECT_TRUE(vis.net_signal);
  EXPECT_TRUE(vis.net_power);
  EXPECT_TRUE(vis.net_ground);
  EXPECT_TRUE(vis.net_clock);
  EXPECT_TRUE(vis.phys_fill);
  EXPECT_TRUE(vis.phys_endcap);
  EXPECT_FALSE(vis.has_visible_layers);
}

//------------------------------------------------------------------------------
// BTerm / ITerm pin visibility tests
//------------------------------------------------------------------------------

TEST_F(TileGeneratorTest, BTermShapesGatedByPinsNotRouting)
{
  // BTerm shapes on tech layers should be controlled by vis.pins,
  // independently of vis.routing.
  makeBTermAtEdge("clk", "metal1", 0, 40000, 5000, 5000);
  makeTileGen();
  tile_gen_->eagerInit();

  // pins=true, routing=false → BTerm shapes should appear.
  TileVisibility vis_pins_on;
  vis_pins_on.stdcells = false;
  vis_pins_on.routing = false;
  vis_pins_on.special_nets = false;
  vis_pins_on.pins = true;
  auto png_on = tile_gen_->generateTile("metal1", 0, 0, 0, vis_pins_on);
  unsigned w = 0, h = 0;
  auto pixels_on = decodePng(png_on, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_on))
      << "BTerm shapes should appear when vis.pins is true";

  // pins=false, routing=false → no BTerm shapes.
  TileVisibility vis_pins_off;
  vis_pins_off.stdcells = false;
  vis_pins_off.routing = false;
  vis_pins_off.special_nets = false;
  vis_pins_off.pins = false;
  auto png_off = tile_gen_->generateTile("metal1", 0, 0, 0, vis_pins_off);
  auto pixels_off = decodePng(png_off, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_off))
      << "BTerm shapes should be hidden when vis.pins is false";
}

TEST_F(TileGeneratorTest, VisibleLayersFiltersPinMarkers)
{
  // Pin markers on _pins layer should respect visible_layers filtering.
  makeBTermAtEdge("pin_m1", "metal1", 0, 40000, 200, 200);
  makeBTermAtEdge("pin_m3", "metal3", 0, 60000, 200, 200);
  makeTileGen();
  tile_gen_->eagerInit();

  // Default (no visible_layers) → both pins rendered.
  TileVisibility vis_default;
  vis_default.stdcells = false;
  auto png_default = tile_gen_->generateTile("_pins", 0, 0, 0, vis_default);
  unsigned w = 0, h = 0;
  auto pixels_default = decodePng(png_default, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_default))
      << "Pin markers should render with default visibility";

  // visible_layers = ["metal1"] → only metal1 pin rendered.
  TileVisibility vis_m1;
  vis_m1.stdcells = false;
  vis_m1.parseFromJson(
      parseObj(R"({"pins":true,"visible_layers":["metal1"]})"));
  auto png_m1 = tile_gen_->generateTile("_pins", 0, 0, 0, vis_m1);
  auto pixels_m1 = decodePng(png_m1, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_m1))
      << "metal1 pin should render when visible_layers includes metal1";
  EXPECT_NE(pixels_default, pixels_m1)
      << "Filtering to metal1 should differ from rendering both pins";

  // visible_layers = ["metal5"] → neither pin rendered.
  TileVisibility vis_m5;
  vis_m5.stdcells = false;
  vis_m5.parseFromJson(
      parseObj(R"({"pins":true,"visible_layers":["metal5"]})"));
  auto png_m5 = tile_gen_->generateTile("_pins", 0, 0, 0, vis_m5);
  auto pixels_m5 = decodePng(png_m5, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_m5))
      << "No pins should render when visible_layers has no matching layers";

  // visible_layers = [] (empty) → all layers hidden.
  TileVisibility vis_empty;
  vis_empty.stdcells = false;
  vis_empty.parseFromJson(parseObj(R"({"pins":true,"visible_layers":[]})"));
  auto png_empty = tile_gen_->generateTile("_pins", 0, 0, 0, vis_empty);
  auto pixels_empty = decodePng(png_empty, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_empty))
      << "Empty visible_layers should hide all pin markers";
}

TEST_F(TileGeneratorTest, PinMarkersRespectNetVisibility)
{
  // Pin markers on _pins layer should respect net type visibility.
  odb::dbNet* pwr_net = odb::dbNet::create(block_, "VDD");
  pwr_net->setSigType(odb::dbSigType::POWER);
  makeBTermOnNet("vdd_pin", pwr_net, "metal1", 0, 40000, 200, 200);

  odb::dbNet* sig_net = odb::dbNet::create(block_, "data");
  sig_net->setSigType(odb::dbSigType::SIGNAL);
  makeBTermOnNet("data_pin", sig_net, "metal1", 0, 60000, 200, 200);

  makeTileGen();
  tile_gen_->eagerInit();

  // Default: both visible.
  TileVisibility vis_all;
  vis_all.stdcells = false;
  auto png_all = tile_gen_->generateTile("_pins", 0, 0, 0, vis_all);
  unsigned w = 0, h = 0;
  auto pixels_all = decodePng(png_all, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_all));

  // Hide power nets → only signal pin.
  TileVisibility vis_no_pwr;
  vis_no_pwr.stdcells = false;
  vis_no_pwr.net_power = false;
  auto png_no_pwr = tile_gen_->generateTile("_pins", 0, 0, 0, vis_no_pwr);
  auto pixels_no_pwr = decodePng(png_no_pwr, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_no_pwr))
      << "Signal pin should still be visible";
  EXPECT_NE(pixels_all, pixels_no_pwr)
      << "Hiding power net should change the output";

  // Hide both power and signal → transparent.
  TileVisibility vis_none;
  vis_none.stdcells = false;
  vis_none.net_power = false;
  vis_none.net_signal = false;
  auto png_none = tile_gen_->generateTile("_pins", 0, 0, 0, vis_none);
  auto pixels_none = decodePng(png_none, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_none))
      << "Both net types hidden → no pin markers";
}

// A port left with no net, as disconnect_pin leaves it: no net type hides it,
// a focus does, a click picks no net, and the snap still finds its edges.
TEST_F(TileGeneratorTest, UnconnectedPortIsDrawnButNotPicked)
{
  makeBTermAtEdge("open", "metal1", 40000, 40000, 5000, 5000);
  odb::dbBTerm* const port = block_->findBTerm("open");
  port->disconnect();
  ASSERT_EQ(port->getNet(), nullptr);
  const odb::dbNet* const other = odb::dbNet::create(block_, "other");
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;
  TileVisibility no_net_types = vis;
  no_net_types.net_signal = false;
  no_net_types.net_power = false;
  no_net_types.net_ground = false;
  no_net_types.net_clock = false;
  no_net_types.net_reset = false;
  no_net_types.net_tieoff = false;
  no_net_types.net_scan = false;
  no_net_types.net_analog = false;
  for (const char* layer : {"_pins", "metal1"}) {
    SCOPED_TRACE(layer);
    EXPECT_TRUE(tileDrawn(layer, vis));
    EXPECT_TRUE(tileDrawn(layer, no_net_types));
  }

  const std::set<uint32_t> focus{other->getId()};
  EXPECT_FALSE(tileDrawn("metal1", vis, &focus))
      << "a focus on another net draws the port";

  EXPECT_TRUE(tile_gen_->selectAt(42500, 42500, /*zoom=*/0, vis).empty());

  const auto snap
      = tile_gen_->snapAt(45100, 42500, 500, 50, true, true, vis, {"metal1"});
  ASSERT_TRUE(snap.found);
  EXPECT_EQ(snap.edge.first, odb::Point(45000, 40000));
  EXPECT_EQ(snap.edge.second, odb::Point(45000, 45000));
}

// The index keeps each pin box with its port's net, so a disconnect or a
// connect after it was built has to reach it.
TEST_F(TileGeneratorTest, PortNetChangesReachTheIndex)
{
  makeBTermAtEdge("p", "metal1", 40000, 40000, 5000, 5000);
  odb::dbBTerm* const port = block_->findBTerm("p");
  odb::dbNet* const other = odb::dbNet::create(block_, "other");
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;
  const auto pick = [&] { return tile_gen_->selectAt(42500, 42500, 0, vis); };
  const auto first = pick();
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(first[0].name, "p");

  port->disconnect();
  EXPECT_TRUE(pick().empty()) << "picked the net the port left";

  port->connect(other);
  const auto picks = pick();
  ASSERT_EQ(picks.size(), 1u);
  EXPECT_EQ(picks[0].name, "other");
  const std::set<uint32_t> focus{other->getId()};
  EXPECT_TRUE(tileDrawn("metal1", vis, &focus))
      << "a focus on the port's new net hides it";
}

TEST_F(TileGeneratorTest, PinNamesGatesBTermLabels)
{
  // Use a tiny die so that pin markers are large enough for labels:
  // die_pin_size = max(0.02 * 64, 8) = 8, and getBounds() spans the die plus
  // a symmetric pin-label margin, so scale = 256 / (64 + 2 * margin).  The
  // margin grows with the pin NAME, hence the one-character name here — it
  // keeps 8 * scale above kMinPinNameSizePixels (20), which is what makes the
  // renderer emit labels at all.
  block_->setDieArea(odb::Rect(0, 0, 64, 64));
  makeBTermAtEdge("p", "metal1", 0, 40, 10, 10);
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis_names_on;
  vis_names_on.stdcells = false;
  vis_names_on.pin_names = true;
  auto png_on = tile_gen_->generateTile("_pins", 0, 0, 0, vis_names_on);

  TileVisibility vis_names_off;
  vis_names_off.stdcells = false;
  vis_names_off.pin_names = false;
  auto png_off = tile_gen_->generateTile("_pins", 0, 0, 0, vis_names_off);

  // The two should differ because labels are suppressed in the second.
  EXPECT_NE(png_on, png_off)
      << "pin_names=false should suppress BTerm name labels";
}

TEST_F(TileGeneratorTest, InstPinsGatesItermShapes)
{
  // ITerm (cell pin) shapes should be controlled by vis.inst_pins.
  // Use a small die so that cell pin geometry occupies visible pixels.
  block_->setDieArea(odb::Rect(0, 0, 2000, 2000));
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();  // build search R-trees for tech-layer rendering

  // inst_pins on, other shapes off → ITerm geometry visible on metal1.
  // stdcells must be true so isInstVisible() allows the instance through.
  TileVisibility vis_on;
  vis_on.routing = false;
  vis_on.special_nets = false;
  vis_on.pins = false;

  vis_on.blockages = false;
  vis_on.inst_pins = true;
  auto png_on = tile_gen_->generateTile("metal1", 0, 0, 0, vis_on);
  unsigned w = 0, h = 0;
  auto pixels_on = decodePng(png_on, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_on))
      << "ITerm shapes should appear when vis.inst_pins is true";

  // inst_pins off → no pin geometry, but instance still visible for other
  // sub-shapes.  With blockages also off, metal1 should be transparent.
  TileVisibility vis_off;
  vis_off.routing = false;
  vis_off.special_nets = false;
  vis_off.pins = false;

  vis_off.blockages = false;
  vis_off.inst_pins = false;
  auto png_off = tile_gen_->generateTile("metal1", 0, 0, 0, vis_off);
  auto pixels_off = decodePng(png_off, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_off))
      << "ITerm shapes should be hidden when vis.inst_pins is false";
}

TEST_F(TileGeneratorTest, InstPinNamesRendered)
{
  makeBigPinMacro();

  const TileVisibility vis_on = pinNamesOnlyVis();
  TileVisibility vis_off = vis_on;
  vis_off.inst_pin_names = false;

  EXPECT_FALSE(TileGenerator::isBlankTilePng(labelsTile(vis_on)))
      << "inst_pin_names should draw ITerm labels on _inst_labels";
  EXPECT_TRUE(TileGenerator::isBlankTilePng(labelsTile(vis_off)));

  // Pin names are not drawn on the pin's own tech layer.
  EXPECT_EQ(tile_gen_->generateTile("metal1", 0, 0, 0, vis_on),
            tile_gen_->generateTile("metal1", 0, 0, 0, vis_off))
      << "ITerm labels must not be drawn on the tech-layer tiles";

  // With inst_pins=false, labels should not appear even if inst_pin_names=true.
  TileVisibility vis_no_pins = vis_on;
  vis_no_pins.inst_pins = false;
  EXPECT_TRUE(TileGenerator::isBlankTilePng(labelsTile(vis_no_pins)))
      << "ITerm labels should not render when inst_pins is false";
}

// Qt's drawITermLabels only labels a pin on a layer that is shown.
TEST_F(TileGeneratorTest, InstPinNamesFollowLayerVisibility)
{
  makeBigPinMacro();

  TileVisibility vis = pinNamesOnlyVis();
  vis.has_visible_layers = true;

  vis.visible_layers = {"metal1"};
  EXPECT_FALSE(TileGenerator::isBlankTilePng(labelsTile(vis)));

  vis.visible_layers = {"metal2"};
  EXPECT_TRUE(TileGenerator::isBlankTilePng(labelsTile(vis)))
      << "a pin on a hidden layer must not be labelled";
}

// Pin names are elided to their pin, as by Qt's drawTextInBBox, so none spills
// past a tile seam the instance does not reach.
TEST_F(TileGeneratorTest, PinNamesStayInsideTheirPin)
{
  // About 77 x 38 px at z=0: tall enough for the name, too narrow for all of
  // it.
  const odb::Rect pin(14000, 17000, 26000, 23000);
  placeMacro("macro",
             {},
             {
                 {
                     .name = "a_pin_name_much_too_long_for_its_box_to_hold",
                     .layer = "metal1",
                     .boxes = {pin},
                     .polygon = {},
                 },
             });

  unsigned w = 0, h = 0;
  const auto px = decodePng(labelsTile(pinNamesOnlyVis()), w, h);
  ASSERT_TRUE(hasNonTransparentPixel(px)) << "the pin name should be drawn";
  EXPECT_EQ(pixelsOutside(px, tile_gen_->getBounds(), w, h, pin), 0);
}

// A box too small for the name hands it on to the pin's next box, as Qt's
// drawITermLabels does when drawTextInBBox declines.
TEST_F(TileGeneratorTest, PinNamesSkipBoxesTooSmallForThem)
{
  const odb::Rect small(1000, 1000, 3000, 3000);
  const odb::Rect big(2000, 10000, 38000, 30000);
  placeMacro(
      "macro",
      {},
      {{.name = "B", .layer = "metal1", .boxes = {small, big}, .polygon = {}}});

  unsigned w = 0, h = 0;
  const auto px = decodePng(labelsTile(pinNamesOnlyVis()), w, h);
  ASSERT_TRUE(hasNonTransparentPixel(px)) << "the pin name should be drawn";
  EXPECT_EQ(pixelsOutside(px, tile_gen_->getBounds(), w, h, big), 0);
}

// A pin drawn only as a polygon is labelled too: Qt's getGeometry() includes
// the boxes a polygon decomposes into.
TEST_F(TileGeneratorTest, PinNamesIncludePolygonPins)
{
  placeMacro(
      "macro",
      {},
      {
          {
              .name = "P",
              .layer = "metal1",
              .boxes = {},
              .polygon
              = {{2000, 2000}, {38000, 2000}, {38000, 20000}, {2000, 20000}},
          },
      });

  EXPECT_FALSE(TileGenerator::isBlankTilePng(labelsTile(pinNamesOnlyVis())));
}

// A name too wide for its box is elided however short it is, so no label
// leaves the box it lands on.
TEST_F(TileGeneratorTest, LabelsNeverLeaveTheirBox)
{
  // About 28 px square at z=0: room for the pin font twice over, not for
  // "WWWW".
  const odb::Rect pin(18000, 18000, 22400, 22400);
  placeMacro(
      "macro",
      {},
      {{.name = "WWWW", .layer = "metal1", .boxes = {pin}, .polygon = {}}});

  unsigned w = 0, h = 0;
  const auto px = decodePng(labelsTile(pinNamesOnlyVis()), w, h);
  ASSERT_TRUE(hasNonTransparentPixel(px)) << "the elided name should show";
  EXPECT_EQ(pixelsOutside(px, tile_gen_->getBounds(), w, h, pin), 0);
}

// The tech response lists the overlays the client builds its panes from, each
// with its pane order and when it shows, in keys the tile request knows.
TEST_F(TileGeneratorTest, TechResponsePublishesOverlays)
{
  makeTileGen();
  const auto find = [](const boost::json::object& resp,
                       std::string_view name) -> const boost::json::object* {
    for (const auto& overlay : resp.at("overlays").as_array()) {
      if (overlay.as_object().at("name").as_string() == name) {
        return &overlay.as_object();
      }
    }
    return nullptr;
  };

  boost::json::object resp = serializeTechResponse(*tile_gen_);
  const TileVisibility vis;
  for (const auto& overlay : resp.at("overlays").as_array()) {
    for (const char* field : {"shown_by", "layers_by"}) {
      for (const auto& group : overlay.as_object().at(field).as_array()) {
        for (const auto& key : group.as_array()) {
          EXPECT_TRUE(vis.flag(key.as_string()).has_value()) << key;
        }
      }
    }
  }

  const boost::json::object* labels = find(resp, kInstLabelsLayer);
  ASSERT_NE(labels, nullptr);
  EXPECT_EQ(labels->at("z_index").as_int64(), 999);
  EXPECT_EQ(boost::json::serialize(labels->at("shown_by")),
            R"([["inst_names"],["inst_pins","inst_pin_names"]])");
  EXPECT_EQ(boost::json::serialize(labels->at("layers_by")),
            R"([["inst_pins","inst_pin_names"]])");

  EXPECT_EQ(find(resp, "_regions"), nullptr)
      << "a design without regions has no region overlay";
  odb::dbRegion::create(block_, "dom");
  resp = serializeTechResponse(*tile_gen_);
  EXPECT_NE(find(resp, "_regions"), nullptr);
}

// The label layer's extents: instances by size class, each class covering
// every larger instance, then an empty class past the largest.
TEST_F(TileGeneratorTest, LayerExtentsGroupLabelsBySize)
{
  // BUF_X16 is 9500 DBU at its longest side (class 13), the macro 40000
  // (class 15).
  odb::dbInst* buf = placeInst("BUF_X16", "buf", 1000, 1000);
  makeBlockMaster("BIG", 40000, 40000, {});
  odb::dbInst* big = placeInst("BIG", "big", 50000, 50000);
  makeTileGen();

  const auto extents = tile_gen_->layerExtents();
  ASSERT_TRUE(extents->supported);
  ASSERT_TRUE(extents->inst_labels.has_value());
  EXPECT_EQ(extents->inst_labels->min_css_px, 14);
  const auto& by_size = extents->inst_labels->by_size;
  ASSERT_EQ(by_size.size(), 4u);
  odb::Rect both = buf->getBBox()->getBox();
  both.merge(big->getBBox()->getBox());
  EXPECT_EQ(by_size[0], std::make_pair(13, std::optional<odb::Rect>(both)));
  EXPECT_EQ(by_size[1],
            std::make_pair(14, std::optional(big->getBBox()->getBox())));
  EXPECT_EQ(by_size[2],
            std::make_pair(15, std::optional(big->getBBox()->getBox())));
  EXPECT_EQ(by_size[3], std::make_pair(16, std::optional<odb::Rect>()));
  EXPECT_TRUE(serializeLayerExtentsResponse(*tile_gen_)
                  .at("sized")
                  .as_object()
                  .contains(kInstLabelsLayer));
}

TEST_F(TileGeneratorTest, InstanceNameLandsTheSameAcrossASeam)
{
  expectLabelLandsTheSameAcrossASeam(/*pin_name=*/false);
}

TEST_F(TileGeneratorTest, PinNameLandsTheSameAcrossASeam)
{
  expectLabelLandsTheSameAcrossASeam(/*pin_name=*/true);
}

// Whether a name shows does not depend on the Pin Names toggle: the R-tree
// pre-cull for names alone keeps every box the per-name gate would.
TEST_F(TileGeneratorTest, NameCullDoesNotDependOnPinNames)
{
  // z=0 frames the fixture's 100000 DBU die at 256 px.  Heights step a quarter
  // pixel through twice the name font's height, on half-pixel offsets.
  constexpr double kDbuPerPx = 100000.0 / 256;
  for (int i = 0; i < 33; ++i) {
    const std::string master = "CULL_" + std::to_string(i);
    makeBlockMaster(master.c_str(),
                    static_cast<int>(36 * kDbuPerPx),
                    static_cast<int>((25 + 0.25 * i) * kDbuPerPx),
                    {});
    const int row = i / 7;
    placeInst(master.c_str(),
              ("i" + std::to_string(i)).c_str(),
              static_cast<int>(((i % 7) * 36 + 0.5) * kDbuPerPx),
              static_cast<int>((row * 36 + 0.5) * kDbuPerPx));
  }
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility names_only;
  TileVisibility with_pin_names;
  with_pin_names.inst_pin_names = true;
  EXPECT_EQ(labelsTile(names_only), labelsTile(with_pin_names));
}

//------------------------------------------------------------------------------
// Access-point overlay tests (_access_points pseudo-layer)
//------------------------------------------------------------------------------

// One table-driven test for the overlay visibility flags: default value,
// explicit set, and omitted-key fallback (same table shape as kFields).
TEST_F(TileGeneratorTest, OverlayFlagsParsedFromJson)
{
  struct FlagCase
  {
    const char* key;
    bool TileVisibility::* field;
    bool default_val;
  };
  const FlagCase cases[] = {
      {
          .key = "access_points",
          .field = &TileVisibility::access_points,
          .default_val = false,
      },
      {
          .key = "regions",
          .field = &TileVisibility::regions,
          .default_val = true,
      },
      {
          .key = "mfg_grid",
          .field = &TileVisibility::mfg_grid,
          .default_val = false,
      },
      {
          .key = "gcell_grid",
          .field = &TileVisibility::gcell_grid,
          .default_val = false,
      },
  };
  for (const auto& c : cases) {
    TileVisibility vis_default;
    EXPECT_EQ(vis_default.*c.field, c.default_val) << c.key;

    // Explicitly set to the opposite of the default.
    TileVisibility vis_set;
    const std::string json = std::string("{\"") + c.key
                             + "\":" + (c.default_val ? "false" : "true") + "}";
    vis_set.parseFromJson(parseObj(json));
    EXPECT_EQ(vis_set.*c.field, !c.default_val) << c.key;

    // Omitting the key falls back to the default.
    TileVisibility vis_omitted;
    vis_omitted.parseFromJson(parseObj(R"({"pins":true})"));
    EXPECT_EQ(vis_omitted.*c.field, c.default_val) << c.key;
  }
}

TEST_F(TileGeneratorTest, AccessPointsOverlayGatedByFlag)
{
  // Small die so the fixed 100-DBU marker is well above the sub-pixel LOD.
  block_->setDieArea(odb::Rect(0, 0, 4000, 4000));

  ASSERT_NE(makeMetal1AccessPoint(), nullptr);

  makeTileGen();
  tile_gen_->eagerInit();

  unsigned w = 0, h = 0;

  // access_points=true → marker rendered.
  TileVisibility vis_on;
  vis_on.stdcells = false;
  vis_on.access_points = true;
  auto png_on = tile_gen_->generateTile("_access_points", 0, 0, 0, vis_on);
  auto pixels_on = decodePng(png_on, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_on))
      << "Access-point marker should render when vis.access_points is true";

  // access_points=false → nothing on the pseudo-layer.
  TileVisibility vis_off;
  vis_off.stdcells = false;
  vis_off.access_points = false;
  auto png_off = tile_gen_->generateTile("_access_points", 0, 0, 0, vis_off);
  auto pixels_off = decodePng(png_off, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_off))
      << "Access points should be hidden when vis.access_points is false";
}

TEST_F(TileGeneratorTest, AccessPointsRespectLayerVisibility)
{
  block_->setDieArea(odb::Rect(0, 0, 4000, 4000));

  ASSERT_NE(makeMetal1AccessPoint(), nullptr);

  makeTileGen();
  tile_gen_->eagerInit();

  unsigned w = 0, h = 0;

  // visible_layers = ["metal1"] → the metal1 access point renders.
  TileVisibility vis_m1;
  vis_m1.stdcells = false;
  vis_m1.parseFromJson(
      parseObj(R"({"access_points":true,"visible_layers":["metal1"]})"));
  auto png_m1 = tile_gen_->generateTile("_access_points", 0, 0, 0, vis_m1);
  auto pixels_m1 = decodePng(png_m1, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_m1))
      << "AP on metal1 should render when metal1 is visible";

  // visible_layers = ["metal5"] → the metal1 access point is hidden.
  TileVisibility vis_m5;
  vis_m5.stdcells = false;
  vis_m5.parseFromJson(
      parseObj(R"({"access_points":true,"visible_layers":["metal5"]})"));
  auto png_m5 = tile_gen_->generateTile("_access_points", 0, 0, 0, vis_m5);
  auto pixels_m5 = decodePng(png_m5, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_m5))
      << "AP on metal1 should be hidden when only metal5 is visible";
}

//------------------------------------------------------------------------------
// Region overlay tests (_regions pseudo-layer)
//------------------------------------------------------------------------------

TEST_F(TileGeneratorTest, RegionsOverlayGatedByFlag)
{
  block_->setDieArea(odb::Rect(0, 0, 4000, 4000));
  placeInst("BUF_X16", "buf1", 0, 0);

  odb::dbRegion* region = odb::dbRegion::create(block_, "test_dom");
  ASSERT_NE(region, nullptr);
  odb::dbBox::create(region, 1000, 1000, 3000, 3000);

  makeTileGen();
  tile_gen_->eagerInit();

  unsigned w = 0, h = 0;

  // regions=true → boundary rendered on the _regions pseudo-layer.
  TileVisibility vis_on;
  vis_on.stdcells = false;
  vis_on.regions = true;
  auto png_on = tile_gen_->generateTile("_regions", 0, 0, 0, vis_on);
  auto pixels_on = decodePng(png_on, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_on))
      << "Region boundary should render when vis.regions is true";

  // regions=false → nothing on the pseudo-layer.
  TileVisibility vis_off;
  vis_off.stdcells = false;
  vis_off.regions = false;
  auto png_off = tile_gen_->generateTile("_regions", 0, 0, 0, vis_off);
  auto pixels_off = decodePng(png_off, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_off))
      << "Regions should be hidden when vis.regions is false";
}

TEST_F(TileGeneratorTest, RegionsSkipZeroAreaBoundaries)
{
  block_->setDieArea(odb::Rect(0, 0, 4000, 4000));
  placeInst("BUF_X16", "buf1", 0, 0);

  // Degenerate boundary (zero width) must be skipped (GUI parity:
  // drawRegions only draws boundaries with area() > 0).
  odb::dbRegion* region = odb::dbRegion::create(block_, "empty_dom");
  ASSERT_NE(region, nullptr);
  odb::dbBox::create(region, 2000, 1000, 2000, 3000);

  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;
  vis.regions = true;
  auto png = tile_gen_->generateTile("_regions", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels))
      << "Zero-area region boundaries should not be drawn";
}

//------------------------------------------------------------------------------
// Manufacturing-grid overlay tests (_mfg_grid pseudo-layer)
//------------------------------------------------------------------------------

TEST_F(TileGeneratorTest, MfgGridGatedByFlagAndLod)
{
  // Nangate45 fixture LEF has MANUFACTURINGGRID 0.0050 (= 10 DBU).
  ASSERT_TRUE(getDb()->getTech()->hasManufacturingGrid());
  placeInst("BUF_X16", "buf1", 0, 0);  // anchor block bbox
  makeTileGen();
  tile_gen_->eagerInit();

  unsigned w = 0, h = 0;

  // Deep zoom (z=5): grid spacing >= 5 px → dots rendered.
  TileVisibility vis_on;
  vis_on.stdcells = false;
  vis_on.mfg_grid = true;
  auto png_on = tile_gen_->generateTile("_mfg_grid", 5, 0, 0, vis_on);
  auto pixels_on = decodePng(png_on, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_on))
      << "Grid dots should render at deep zoom when vis.mfg_grid is true";

  // Same zoom, flag off → transparent.
  TileVisibility vis_off;
  vis_off.stdcells = false;
  vis_off.mfg_grid = false;
  auto png_off = tile_gen_->generateTile("_mfg_grid", 5, 0, 0, vis_off);
  auto pixels_off = decodePng(png_off, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_off))
      << "Grid dots should be hidden when vis.mfg_grid is false";
}

// Mirrors kMinViewablePx in tile_generator.cpp (the on-screen spacing the
// decimation keeps between grid dots).
constexpr int kMinViewablePxForTest = 5;

// The marker must survive tile seams.  Culling access points on their CENTRE
// made the neighbouring tile skip the marker entirely, so the X was chopped
// along every seam (reported on the PR #10806 review).
//
// The access point sits JUST INSIDE the left tile, close enough to the seam
// that the right leg of its X reaches into the right tile.  The right tile does
// not contain the centre, so with the old centre-based cull it came back empty
// — which is exactly the truncated X from the report.  (Placing the point
// exactly on the seam would not test anything: Rect::intersects is inclusive on
// edges, so every neighbouring tile would "contain" it and draw.)
TEST_F(TileGeneratorTest, AccessPointXCompleteAcrossTileSeams)
{
  constexpr int kExtent = 4000;  // anchors the block bbox → z=1 seam at 2000
  constexpr int kApX = 1990;     // 10 DBU left of the seam; marker reach is 50
  constexpr int kApY = 1000;
  block_->setDieArea(odb::Rect(0, 0, kExtent, kExtent));
  odb::dbMaster* m = lib_->findMaster("INV_X1");
  ASSERT_NE(m, nullptr);
  placeInst("INV_X1", "anchor_ll", 0, 0);
  placeInst("INV_X1",
            "anchor_ur",
            kExtent - static_cast<int>(m->getWidth()),
            kExtent - static_cast<int>(m->getHeight()));

  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  odb::dbNet* net = odb::dbNet::create(block_, "seam_pin");
  odb::dbBTerm* bterm = odb::dbBTerm::create(net, "seam_pin");
  bterm->setIoType(odb::dbIoType::INPUT);
  odb::dbBPin* bpin = odb::dbBPin::create(bterm);
  odb::dbBox::create(bpin, metal1, kApX - 20, kApY - 20, kApX + 20, kApY + 20);
  bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
  odb::dbAccessPoint* ap = odb::dbAccessPoint::create(bpin);
  ASSERT_NE(ap, nullptr);
  ap->setPoint(odb::Point(kApX, kApY));
  ap->setLayer(metal1);
  ap->setAccess(true, odb::dbDirection::EAST);

  makeTileGen();
  tile_gen_->eagerInit();
  const odb::Rect b = tile_gen_->getBounds();
  const int seam = (b.xMin() + b.xMax()) / 2;
  ASSERT_GT(kApX, seam - 50)
      << "access point must be within marker reach of the "
         "seam for this test to mean anything";
  ASSERT_LT(kApX, seam) << "access point must sit inside the LEFT tile";

  TileVisibility vis;
  vis.stdcells = false;
  vis.access_points = true;

  auto green_px = [&](int tx) {
    unsigned w = 0;
    unsigned h = 0;
    auto px = decodePng(
        tile_gen_->generateTile("_access_points", 1, tx, 1, vis), w, h);
    int n = 0;
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
      if (px[i + 3] > 0 && px[i] == 0 && px[i + 1] == 255 && px[i + 2] == 0) {
        ++n;
      }
    }
    return n;
  };
  EXPECT_GT(green_px(0), 0)
      << "left tile (owns the centre) must draw the marker";
  EXPECT_GT(green_px(1), 0)
      << "right tile drew nothing: the leg crossing the seam is being dropped, "
         "so the X renders chopped";
}

// Below the legibility limit the overlay DECIMATES instead of hiding (this
// replaces the old Qt-parity behaviour of showing nothing: a manufacturing grid
// is so much finer than a die that the Qt rule made the overlay unreachable in
// practice — see the PR #10806 review).  What is drawn there is a subgrid.
TEST_F(TileGeneratorTest, MfgGridDecimatesBelowLodInsteadOfHiding)
{
  ASSERT_TRUE(getDb()->getTech()->hasManufacturingGrid());
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  // z=0: whole design in one tile, so the raw 10 DBU grid is far below one
  // pixel — the old code returned an empty tile here.
  TileVisibility vis;
  vis.stdcells = false;
  vis.mfg_grid = true;
  unsigned w = 0;
  unsigned h = 0;
  auto pixels
      = decodePng(tile_gen_->generateTile("_mfg_grid", 0, 0, 0, vis), w, h);
  ASSERT_TRUE(hasNonTransparentPixel(pixels))
      << "the grid must stay reachable at zoom-out via decimation";

  // And it must be a readable lattice, not a smear: consecutive dot columns
  // have to sit at least ~kMinViewablePx apart.
  const int iw = static_cast<int>(w);
  const int ih = static_cast<int>(h);
  std::set<int> cols;
  for (int y = 0; y < ih; ++y) {
    for (int x = 0; x < iw; ++x) {
      if (pixels[(static_cast<size_t>(y) * iw + x) * 4 + 3] > 0) {
        cols.insert(x);
      }
    }
  }
  ASSERT_GE(cols.size(), 2u) << "expected several dot columns";
  // Measure the PERIOD between dots (distance between the starts of runs of
  // contiguous lit columns), not the gap between lit columns: each dot is
  // itself a couple of pixels wide, so the gap understates the spacing.
  std::vector<int> run_starts;
  int prev = -2;
  for (const int c : cols) {
    if (c != prev + 1) {
      run_starts.push_back(c);
    }
    prev = c;
  }
  ASSERT_GE(run_starts.size(), 2u) << "expected at least two dot columns";
  int min_period = iw;
  for (size_t i = 1; i < run_starts.size(); ++i) {
    min_period = std::min(min_period, run_starts[i] - run_starts[i - 1]);
  }
  EXPECT_GE(min_period, static_cast<int>(kMinViewablePxForTest))
      << "dot period is " << min_period
      << " px — that is a smear, not a readable grid";
}

// "Detailed view" tightens the decimation target from kMinViewablePx (5 px) to
// kDetailedGridPx (4 px), so the lattice gets denser and closer to the real
// manufacturing grid — mirroring what the toggle already does to shapes.  It
// deliberately stops short of a 1 px target: that lights every pixel of the
// tile, and the raw grid's loop is O(points in tile), unbounded at zoom-out.
TEST_F(TileGeneratorTest, MfgGridDenserUnderDetailedView)
{
  ASSERT_TRUE(getDb()->getTech()->hasManufacturingGrid());
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  auto dots = [&](bool detailed) {
    TileVisibility vis;
    vis.stdcells = false;
    vis.mfg_grid = true;
    vis.detailed = detailed;
    unsigned w = 0;
    unsigned h = 0;
    auto px
        = decodePng(tile_gen_->generateTile("_mfg_grid", 0, 0, 0, vis), w, h);
    return static_cast<int>(countNonTransparentPixels(px));
  };
  const int off = dots(false);
  const int on = dots(true);
  ASSERT_GT(off, 0) << "baseline grid must be visible via decimation";
  EXPECT_GT(on, off) << "detailed view must draw a denser lattice (" << on
                     << " vs " << off << " dots)";
  // Denser must still be a lattice: with a tighter target the dots merge into a
  // solid sheet that hides the design, so cap the coverage well below full.
  const int tile_px = kTileSize * kTileSize;
  EXPECT_LT(on, tile_px / 2)
      << "detailed grid covers " << on << " of " << tile_px
      << " pixels — that is a solid sheet, not a grid";
}

// The decimation step must depend only on the zoom, never on the tile, or
// neighbouring tiles would land on different lattices and the seam would jump.
TEST_F(TileGeneratorTest, MfgGridLatticeIsSeamlessAcrossTiles)
{
  ASSERT_TRUE(getDb()->getTech()->hasManufacturingGrid());
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;
  vis.mfg_grid = true;

  // Two horizontally adjacent tiles at the same zoom.  Their dot rows must
  // coincide: same absolute lattice, so the same y positions light up.
  unsigned w = 0;
  unsigned h = 0;
  auto left
      = decodePng(tile_gen_->generateTile("_mfg_grid", 1, 0, 0, vis), w, h);
  auto right
      = decodePng(tile_gen_->generateTile("_mfg_grid", 1, 1, 0, vis), w, h);
  const int iw = static_cast<int>(w);
  auto rows = [&](const std::vector<unsigned char>& px) {
    const int ih = static_cast<int>(h);
    std::set<int> r;
    for (int y = 0; y < ih; ++y) {
      for (int x = 0; x < iw; ++x) {
        if (px[(static_cast<size_t>(y) * iw + x) * 4 + 3] > 0) {
          r.insert(y);
          break;
        }
      }
    }
    return r;
  };
  const std::set<int> lr = rows(left);
  const std::set<int> rr = rows(right);
  ASSERT_FALSE(lr.empty());
  ASSERT_FALSE(rr.empty());
  EXPECT_EQ(lr, rr)
      << "dot rows differ between adjacent tiles — the lattice is "
         "tile-dependent and the seam will visibly jump";
}

//------------------------------------------------------------------------------
// Die / core outline tests (_instances pass, always on — Qt parity)
//------------------------------------------------------------------------------

TEST_F(TileGeneratorTest, DieAndCoreOutlinesOnInstancesLayer)
{
  block_->setDieArea(odb::Rect(0, 0, 4000, 4000));
  block_->setCoreArea(odb::Rect(500, 500, 3500, 3500));
  placeInst("BUF_X16", "buf1", 0, 0);  // anchor block bbox
  makeTileGen();
  tile_gen_->eagerInit();

  // Everything hidden — only the die/core outlines may remain.
  TileVisibility vis;
  vis.stdcells = false;
  auto png = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);

  EXPECT_TRUE(hasNonTransparentPixel(pixels))
      << "Die/core outlines should be drawn on the _instances pass";
  EXPECT_FALSE(hasNonOutlinePixel(pixels))
      << "Only the gray outline color may be visible";

  // Two nested frames -> some row crosses 4 vertical outline pixels
  // (die left/right + core left/right).  Find a row with >= 4 gray pixels.
  // Alpha varies with the decimation coverage, so only the RGB is matched.
  int max_gray_in_row = 0;
  for (unsigned yy = 0; yy < h; ++yy) {
    int gray = 0;
    for (unsigned xx = 0; xx < w; ++xx) {
      const size_t i = 4UL * (yy * w + xx);
      if (pixels[i + 3] > 0 && isOutlineGray(&pixels[i])) {
        ++gray;
      }
    }
    max_gray_in_row = std::max(max_gray_in_row, gray);
  }
  EXPECT_GE(max_gray_in_row, 4)
      << "Expected die + core vertical edges crossing the same row";
}

TEST_F(TileGeneratorTest, PolygonFloorplanOutlineFollowsDiagonalEdge)
{
  const odb::Polygon die({
      odb::Point(0, 0),
      odb::Point(4000, 0),
      odb::Point(4000, 3000),
      odb::Point(2500, 4000),
      odb::Point(0, 4000),
  });
  block_->setDieArea(die);
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;
  unsigned w = 0, h = 0;
  const auto pixels
      = decodePng(tile_gen_->generateTile("_instances", 0, 0, 0, vis), w, h);
  ASSERT_GT(w, 0u);
  ASSERT_GT(h, 0u);

  const odb::Rect bounds = tile_gen_->getBounds();
  const auto grayNear = [&](double x, double y) {
    const int cx = colOf(bounds, w, static_cast<int>(x));
    const int cy = rowOf(bounds, w, h, static_cast<int>(y));
    for (int yy = std::max(cy - 2, 0);
         yy <= std::min(cy + 2, static_cast<int>(h) - 1);
         ++yy) {
      for (int xx = std::max(cx - 2, 0);
           xx <= std::min(cx + 2, static_cast<int>(w) - 1);
           ++xx) {
        const size_t i = 4UL * (static_cast<size_t>(yy) * w + xx);
        if (pixels[i + 3] > 0 && isOutlineGray(&pixels[i])) {
          return true;
        }
      }
    }
    return false;
  };

  // The slanted edge runs from (4000,3000) to (2500,4000).  A rectangular
  // renderer would leave all of these points empty.
  for (const double t : {0.2, 0.5, 0.8}) {
    SCOPED_TRACE(t);
    EXPECT_TRUE(grayNear(4000.0 - 1500.0 * t, 3000.0 + 1000.0 * t));
  }
}

TEST_F(TileGeneratorTest, NoOutlineOnTechLayerTiles)
{
  // Guard against the regression that motivated the original multi-die-only
  // gating: tech-layer tiles must stay transparent (no gray frame).
  block_->setDieArea(odb::Rect(0, 0, 4000, 4000));
  block_->setCoreArea(odb::Rect(500, 500, 3500, 3500));
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;
  vis.routing = false;
  vis.special_nets = false;
  vis.pins = false;
  vis.inst_pins = false;
  vis.blockages = false;
  auto png = tile_gen_->generateTile("metal1", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels))
      << "Tech-layer tiles must not carry the die/core outline";
}

//------------------------------------------------------------------------------
// Track rendering: the tracks must stop at the die area, as in the Qt GUI
// (RenderThread::drawTracks clips to block->getDieArea()).
//------------------------------------------------------------------------------

constexpr int kTrackDieSide = 40000;  // die: (0,0)-(40000,40000)
constexpr int kTrackPitch = 2000;     // 21 tracks per axis across the die

// Visibility that draws the tracks and nothing else, so any lit pixel in the
// assertions below is a track.
TileVisibility trackOnlyVisibility()
{
  TileVisibility vis;
  vis.stdcells = false;
  vis.routing = false;
  vis.special_nets = false;
  vis.pins = false;
  vis.inst_pins = false;
  vis.blockages = false;
  vis.tracks_pref = true;
  vis.tracks_non_pref = true;
  return vis;
}

// Tracks are lines in their layer's RGB at alpha 150, drawn into the same
// tile as that layer's coverage-filled shapes.  Coverage quantization must
// leave them alone: only pixels the coverage fills produced are snapped, so a
// track keeps its alpha even though its RGB is the pins'.
TEST_F(TileGeneratorTest, TracksKeepTheirAlphaNextToCoverageShapes)
{
  block_->setDieArea(odb::Rect(0, 0, kTrackDieSide, kTrackDieSide));
  placeInst("BUF_X16", "buf", 0, 0);
  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  odb::dbTrackGrid* grid = odb::dbTrackGrid::create(block_, metal1);
  grid->addGridPatternX(0, kTrackDieSide / kTrackPitch + 1, kTrackPitch);
  grid->addGridPatternY(0, kTrackDieSide / kTrackPitch + 1, kTrackPitch);
  makeTileGen();
  tile_gen_->eagerInit();

  const auto& colors = tile_gen_->getLayerColorMap(getDb()->getTech());
  const auto entry = colors.find(metal1);
  ASSERT_NE(entry, colors.end());
  const Color layer = entry->second;

  TileVisibility vis = trackOnlyVisibility();
  vis.stdcells = true;
  vis.inst_pins = true;
  unsigned w = 0, h = 0;
  const auto pixels
      = decodePng(tile_gen_->generateTile("metal1", 0, 0, 0, vis), w, h);
  size_t pin = 0;
  size_t track = 0;
  for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
    if (pixels[i] != layer.r || pixels[i + 1] != layer.g
        || pixels[i + 2] != layer.b) {
      continue;
    }
    pin += pixels[i + 3] == layer.a;
    track += pixels[i + 3] == 150;
  }
  ASSERT_GT(pin, 0u) << "precondition: the pins must be drawn by coverage";
  EXPECT_GT(track, 0u) << "coverage quantization changed the tracks' alpha";
}

TEST_F(TileGeneratorTest, TracksAreClippedToTheDieArea)
{
  block_->setDieArea(odb::Rect(0, 0, kTrackDieSide, kTrackDieSide));
  // getBounds() is the union of the die area and the block bbox, so an
  // instance placed beyond the die stretches the viewport past it.  That gap
  // outside the die is where the tracks used to run on, drawn to the tile edge
  // instead of stopping at the die boundary.
  placeInst("BUF_X16", "inside", 0, 0);
  placeInst("BUF_X16", "outside", kTrackDieSide + 20000, kTrackDieSide + 20000);

  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  odb::dbTrackGrid* grid = odb::dbTrackGrid::create(block_, metal1);
  grid->addGridPatternX(0, kTrackDieSide / kTrackPitch + 1, kTrackPitch);
  grid->addGridPatternY(0, kTrackDieSide / kTrackPitch + 1, kTrackPitch);

  makeTileGen();
  tile_gen_->eagerInit();

  ASSERT_NE(block_->findTrackGrid(metal1), nullptr)
      << "precondition: the track grid must be reachable from the block";

  auto png = tile_gen_->generateTile("metal1", 0, 0, 0, trackOnlyVisibility());
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  ASSERT_GT(w, 0u);

  // Map pixels back to DBU exactly as the renderer does at z=0: one tile
  // spanning getBounds().maxDXDY(), Y flipped.
  const odb::Rect bounds = tile_gen_->getBounds();
  const double dbu_per_px = static_cast<double>(bounds.maxDXDY()) / w;
  ASSERT_GT(dbu_per_px, 0.0);
  // Three pixels of slack for a hairline's partial coverage either side of
  // it, so a track sitting on the die edge may tint just past it.
  // The defect this guards against is nothing like that: it drew tracks to the
  // tile edge, tens of pixels beyond the die.
  const double slack = 3 * dbu_per_px;

  size_t inside = 0;
  size_t outside = 0;
  // First offender only: enough to point at the failure, and cheaper than
  // tracking the whole bounding box of the strays.
  double stray_x = 0;
  double stray_y = 0;
  for (unsigned py = 0; py < h; ++py) {
    for (unsigned px = 0; px < w; ++px) {
      if (pixels[4UL * (py * w + px) + 3] == 0) {
        continue;
      }
      const double dbu_x = bounds.xMin() + px * dbu_per_px;
      const double dbu_y = bounds.yMin() + (h - 1 - py) * dbu_per_px;
      const bool in_die = dbu_x >= -slack && dbu_x <= kTrackDieSide + slack
                          && dbu_y >= -slack && dbu_y <= kTrackDieSide + slack;
      if (in_die) {
        ++inside;
      } else if (outside++ == 0) {
        stray_x = dbu_x;
        stray_y = dbu_y;
      }
    }
  }

  EXPECT_EQ(outside, 0u) << "tracks must stop at the die area (die side "
                         << kTrackDieSide << ", slack " << slack
                         << " dbu; first stray pixel at " << stray_x << ","
                         << stray_y << "; inside=" << inside << ")";
  EXPECT_GT(inside, 0u) << "the tracks inside the die must still be drawn";
}

TEST_F(TileGeneratorTest, TracksSpanTheWholeTileWhenTheDieCoversIt)
{
  // The common case — every design in the flow has die == bbox — must be
  // untouched by the clip: the tracks still run edge to edge.
  // Anchor the viewport to the die corners (the bbox covers shapes, not the
  // die area).
  placeInst("BUF_X16", "ll", 0, 0);
  placeInst("BUF_X16", "ur", 90000, 90000);

  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  odb::dbTrackGrid* grid = odb::dbTrackGrid::create(block_, metal1);
  // The fixture's die, set in SetUp(); cover it entirely.
  constexpr int kFixtureDieSide = 100000;
  grid->addGridPatternX(0, kFixtureDieSide / kTrackPitch + 1, kTrackPitch);
  grid->addGridPatternY(0, kFixtureDieSide / kTrackPitch + 1, kTrackPitch);

  makeTileGen();
  tile_gen_->eagerInit();

  auto png = tile_gen_->generateTile("metal1", 0, 0, 0, trackOnlyVisibility());
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  // Both dimensions: they bound the std::clamp ranges below, which need
  // lo <= hi.
  ASSERT_GT(w, 0u);
  ASSERT_GT(h, 0u);

  // Rows reuse the fixture's coveredColumns(); columns have no equivalent.
  const auto row_has_pixel
      = [&](unsigned py) { return coveredColumns(pixels, w, py) > 0; };
  const auto col_has_pixel = [&](unsigned px) {
    for (unsigned py = 0; py < h; ++py) {
      if (pixels[4UL * (py * w + px) + 3] > 0) {
        return true;
      }
    }
    return false;
  };

  // getBounds() adds a symmetric pin-label margin, so the die does not reach
  // the tile edge; sample just inside each die border instead of at pixel 0.
  const odb::Rect bounds = tile_gen_->getBounds();
  const auto col_of = [&](int dbu) {
    return static_cast<unsigned>(
        std::clamp(colOf(bounds, w, dbu), 0, static_cast<int>(w) - 1));
  };
  const auto row_of = [&](int dbu) {
    return static_cast<unsigned>(
        std::clamp(rowOf(bounds, w, h, dbu), 0, static_cast<int>(h) - 1));
  };

  EXPECT_TRUE(row_has_pixel(row_of(2000)) && row_has_pixel(row_of(98000)))
      << "horizontal tracks must still reach both ends of the die";
  EXPECT_TRUE(col_has_pixel(col_of(2000)) && col_has_pixel(col_of(98000)))
      << "vertical tracks must still reach both ends of the die";
}

//------------------------------------------------------------------------------
// GCell-grid overlay tests (_gcell_grid pseudo-layer)
//------------------------------------------------------------------------------

TEST_F(TileGeneratorTest, GcellGridGatedByFlag)
{
  placeInst("BUF_X16", "buf1", 0, 0);  // anchor block bbox

  // Create a GCell grid the same way grt does (absolute-DBU patterns).
  odb::dbGCellGrid* grid = odb::dbGCellGrid::create(block_);
  ASSERT_NE(grid, nullptr);
  grid->addGridPatternX(0, 5, 1000);
  grid->addGridPatternY(0, 5, 1000);

  makeTileGen();
  tile_gen_->eagerInit();

  unsigned w = 0, h = 0;

  // No LOD: grid lines render even at z=0 (unlike the mfg grid).
  TileVisibility vis_on;
  vis_on.stdcells = false;
  vis_on.gcell_grid = true;
  auto png_on = tile_gen_->generateTile("_gcell_grid", 0, 0, 0, vis_on);
  auto pixels_on = decodePng(png_on, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_on))
      << "GCell grid lines should render when vis.gcell_grid is true";

  // Flag off → transparent.
  TileVisibility vis_off;
  vis_off.stdcells = false;
  vis_off.gcell_grid = false;
  auto png_off = tile_gen_->generateTile("_gcell_grid", 0, 0, 0, vis_off);
  auto pixels_off = decodePng(png_off, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_off))
      << "GCell grid should be hidden when vis.gcell_grid is false";
}

TEST_F(TileGeneratorTest, GcellGridClosedAtDieBoundary)
{
  // The dbGCellGrid stores only the gcell START edges, so the top/right
  // die edges have no grid line.  The web renderer must close the mesh at
  // the die boundary (the Qt GUI gets this from its separate die outline).
  block_->setDieArea(odb::Rect(0, 0, 4000, 4000));
  placeInst("BUF_X16", "buf1", 0, 0);  // bbox ~7000 DBU wide, die inside tile

  odb::dbGCellGrid* grid = odb::dbGCellGrid::create(block_);
  ASSERT_NE(grid, nullptr);
  // Single interior line per axis at 2000 — far from the die top/right.
  grid->addGridPatternX(2000, 1, 1);
  grid->addGridPatternY(2000, 1, 1);

  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;
  vis.gcell_grid = true;
  auto png = tile_gen_->generateTile("_gcell_grid", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);

  // Count rows containing a long horizontal run of white pixels: expect 3
  // (die bottom edge, interior line at y=2000, die top edge).  Vertical
  // lines only contribute isolated pixels per row, so a >=20px run filter
  // isolates the horizontal lines.
  // A single 1-CSS-px line can land on more than one output row with partial
  // alpha.  Count contiguous BANDS of such rows, not the rows themselves.
  int bands = 0;
  bool in_band = false;
  for (unsigned yy = 0; yy < h; ++yy) {
    int run = 0, best = 0;
    for (unsigned xx = 0; xx < w; ++xx) {
      const size_t i = 4UL * (yy * w + xx);
      // Alpha varies with the decimation coverage; match the RGB only.
      const bool white = pixels[i] == 255 && pixels[i + 1] == 255
                         && pixels[i + 2] == 255 && pixels[i + 3] > 0;
      run = white ? run + 1 : 0;
      best = std::max(best, run);
    }
    const bool row_has_line = best >= 20;
    if (row_has_line && !in_band) {
      ++bands;
    }
    in_band = row_has_line;
  }
  EXPECT_EQ(bands, 3)
      << "Expected bottom edge + interior line + top edge horizontal lines";
}

TEST_F(TileGeneratorTest, GcellGridAbsentWithoutGrid)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  // No dbGCellGrid created (pre-global-route design) → nothing to draw.
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;
  vis.gcell_grid = true;
  auto png = tile_gen_->generateTile("_gcell_grid", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels))
      << "GCell grid layer should be empty when the block has no grid";
}

// The per-block gcell cache is only correct as long as the grid it copied is
// unchanged, so it must be dropped on a design change, not only on a design
// reload.  Rerouting a live session changes the grid (global_route replaces the
// patterns), and before the fix the overlay kept drawing the OLD lattice until
// the page was reloaded (reported on the PR #10806 review).
TEST_F(TileGeneratorTest, GcellGridCacheInvalidatedOnDesignChange)
{
  constexpr int kExtent = 10000;
  block_->setDieArea(odb::Rect(0, 0, kExtent, kExtent));
  placeInst("BUF_X16", "buf1", 0, 0);

  // A coarse grid: 2 lines per axis.
  odb::dbGCellGrid* grid = odb::dbGCellGrid::create(block_);
  ASSERT_NE(grid, nullptr);
  grid->addGridPatternX(0, 2, 5000);
  grid->addGridPatternY(0, 2, 5000);

  makeTileGen();
  tile_gen_->eagerInit();  // also installs the design-changed hook

  TileVisibility vis;
  vis.stdcells = false;
  vis.gcell_grid = true;

  // First render copies the coarse grid into the cache.
  unsigned w = 0, h = 0;
  auto pixels_before
      = decodePng(tile_gen_->generateTile("_gcell_grid", 0, 0, 0, vis), w, h);
  const size_t lit_before = countNonTransparentPixels(pixels_before);
  ASSERT_GT(lit_before, 0u) << "the coarse grid should be drawn";

  // Reroute: a much finer grid, plus the routing whose odb callback is what
  // announces the design change (Search::inDbSWireCreate -> clearShapes ->
  // on_modified).  Dropping the PNG cache alone is not enough here — the
  // overlay cache still holds the coarse lattice.
  grid->addGridPatternX(0, 40, 250);
  grid->addGridPatternY(0, 40, 250);

  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  odb::dbNet* net = odb::dbNet::create(block_, "grt_special");
  net->setSpecial();
  odb::dbSWire* swire = odb::dbSWire::create(net, odb::dbWireType::ROUTED);
  ASSERT_NE(swire, nullptr);
  odb::dbSBox::create(
      swire, metal1, 0, 0, 1000, 100, odb::dbWireShapeType::NONE);

  auto pixels_after
      = decodePng(tile_gen_->generateTile("_gcell_grid", 0, 0, 0, vis), w, h);
  EXPECT_GT(countNonTransparentPixels(pixels_after), lit_before)
      << "the re-created, denser grid must replace the cached one";
}

// toPxX/toPxY saturate each axis on its own, so feeding them a segment whose
// endpoints are far outside the tile used to CHANGE ITS SLOPE (only one axis
// clipped) instead of shortening it.  Flight lines therefore have to go through
// the double conversion + drawLineF (reported on the PR #10806 review).
TEST_F(TileGeneratorTest, FlywireSlopePreservedAtExtremeZoom)
{
  constexpr int kSpan = 100000;
  block_->setDieArea(odb::Rect(0, 0, kSpan, kSpan));
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();
  tile_gen_->eagerInit();

  // Pick an exact DBU point on the bounds' diagonal, then ask for the tile that
  // contains it — aiming at a fixed tile index instead would not work, because
  // beyond z~17 a tile is narrower than one DBU and an odb::Point cannot be
  // placed inside a chosen one.
  //
  // The segment must be SHALLOW, not diagonal: saturating both axes at the same
  // +/-1e7 turns any segment into a 45-degree one, so a 45-degree input is the
  // single slope the old conversion happened to get right.  Here dy is an
  // eighth of dx, and both endpoints are far enough out (~10^8 px at z=15) that
  // both axes used to saturate.
  constexpr int kZoom = 15;
  constexpr int kSlopeDivisor = 8;
  const odb::Rect bounds = tile_gen_->getBounds();
  const int num_tiles = static_cast<int>(1u << static_cast<unsigned>(kZoom));
  const double tile_dbu = bounds.maxDXDY() / static_cast<double>(num_tiles);
  // Offsets are relative to the bounds, not to the die area.
  const int diag_offset = bounds.maxDXDY() / 4;
  const int far = 100 * bounds.maxDXDY();
  const odb::Point on_diagonal(bounds.xMin() + diag_offset,
                               bounds.yMin() + diag_offset);
  // Same index on both axes, so the tile origin is on the bounds' diagonal too.
  const int tile_idx = static_cast<int>(diag_offset / tile_dbu);
  ASSERT_LT(tile_idx, num_tiles);
  const std::vector<FlightLine> lines = {
      FlightLine{
          .p1 = odb::Point(on_diagonal.x() - far,
                           on_diagonal.y() - far / kSlopeDivisor),
          .p2 = odb::Point(on_diagonal.x() + far,
                           on_diagonal.y() + far / kSlopeDivisor),
          .color = Color{.r = 255, .g = 255, .b = 0, .a = 255},
      },
  };

  // Leaflet y counts from the top, hence the flip on the y index only.
  auto png = tile_gen_->generateOverlayTile(kZoom,
                                            tile_idx,
                                            num_tiles - 1 - tile_idx,
                                            /*highlight_rects=*/{},
                                            /*highlight_polys=*/{},
                                            /*colored_rects=*/{},
                                            lines);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  ASSERT_GT(w, 0u);

  // The segment crosses the whole tile, so it must span the full width while
  // rising only about 1/kSlopeDivisor of it.  A rotated (45-degree) segment
  // would span both dimensions equally.
  int min_x = static_cast<int>(w);
  int max_x = -1;
  int min_y = static_cast<int>(h);
  int max_y = -1;
  for (unsigned yy = 0; yy < h; ++yy) {
    for (unsigned xx = 0; xx < w; ++xx) {
      if (pixels[4UL * (yy * w + xx) + 3] == 0) {
        continue;
      }
      min_x = std::min(min_x, static_cast<int>(xx));
      max_x = std::max(max_x, static_cast<int>(xx));
      min_y = std::min(min_y, static_cast<int>(yy));
      max_y = std::max(max_y, static_cast<int>(yy));
    }
  }
  ASSERT_GE(max_x, 0) << "the flywire must cross the requested tile";
  const int x_span = max_x - min_x + 1;
  const int y_span = max_y - min_y + 1;
  EXPECT_GT(x_span, static_cast<int>(w) / 2)
      << "the segment should run across the tile";
  // Half-way between the true ratio (1/8) and the rotated one (1/1).
  EXPECT_LT(y_span * 4, x_span)
      << "the segment's slope must survive the DBU->pixel conversion";
}

TEST_F(TileGeneratorTest, InvalidLayerProducesValidPng)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  auto png = tile_gen_->generateTile("nonexistent_layer", 0, 0, 0);
  ASSERT_FALSE(png.empty());

  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_EQ(w, 256u);
  EXPECT_EQ(h, 256u);
  // The tech has no such layer, so nothing of the design is on it: not even
  // the master shapes of the layers it does have.
  EXPECT_FALSE(hasNonTransparentPixel(pixels));
}

// "_modules" without module colors is still no tech layer: before any colors
// arrive it must stay empty instead of falling into the tech-layer passes.
TEST_F(TileGeneratorTest, ModulesTileWithoutColorsDrawsNothing)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  unsigned w = 0, h = 0;
  EXPECT_FALSE(hasNonTransparentPixel(
      decodePng(tile_gen_->generateTile("_modules", 0, 0, 0), w, h)));
}

// One answer to "does this tile read layer names", shared by the cache key
// and the per-die view of the visibility.
TEST_F(TileGeneratorTest, ReadsLayerVisibilityFollowsLayersBy)
{
  TileVisibility vis;
  vis.inst_pins = true;
  vis.inst_pin_names = false;
  EXPECT_TRUE(TileGenerator::readsLayerVisibility("_pins", vis));
  EXPECT_TRUE(TileGenerator::readsLayerVisibility("_access_points", vis));
  EXPECT_FALSE(TileGenerator::readsLayerVisibility("_inst_labels", vis));
  EXPECT_FALSE(TileGenerator::readsLayerVisibility("metal1", vis));
  EXPECT_FALSE(TileGenerator::readsLayerVisibility("_instances", vis));
  EXPECT_FALSE(TileGenerator::readsLayerVisibility("_regions", vis));

  vis.inst_pin_names = true;
  EXPECT_TRUE(TileGenerator::readsLayerVisibility("_inst_labels", vis))
      << "pin names follow the layers their pins are on";
}

TEST_F(TileGeneratorTest, OutOfBoundsTileIsTransparent)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  // At zoom=1 valid tiles are (0,0),(0,1),(1,0),(1,1).  Tile (5,5) is out.
  auto png = tile_gen_->generateTile("_instances", 1, 5, 5);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels));
}

TEST_F(TileGeneratorTest, DebugModeDrawsBorder)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  TileVisibility vis;
  vis.debug = true;

  auto png = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  ASSERT_EQ(w, 256u);
  ASSERT_EQ(h, 256u);

  // Check corners for yellow border pixels (R=255, G=255, B=0, A=255).
  // Pixel at (0,0):
  EXPECT_EQ(pixels[0], 255);  // R
  EXPECT_EQ(pixels[1], 255);  // G
  EXPECT_EQ(pixels[2], 0);    // B
  EXPECT_EQ(pixels[3], 255);  // A

  // Pixel at (255,255):
  const int last = (255 * 256 + 255) * 4;
  EXPECT_EQ(pixels[last + 0], 255);  // R
  EXPECT_EQ(pixels[last + 1], 255);  // G
  EXPECT_EQ(pixels[last + 2], 0);    // B
  EXPECT_EQ(pixels[last + 3], 255);  // A
}

TEST_F(TileGeneratorTest, DebugBorderTracesFullHiDpiTile)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  TileVisibility vis;
  vis.debug = true;

  // dpr=2 → a 512px tile.  The border must trace the 512px edges: drawing it
  // at a hardcoded 256 boxed the outline into the top-left quadrant, so the
  // debug "tile" was only 1/dpr of the tile it claimed to outline.
  auto png = tile_gen_->generateTile("_instances",
                                     0,
                                     0,
                                     0,
                                     vis,
                                     /*highlight_rects=*/{},
                                     /*highlight_polys=*/{},
                                     /*colored_rects=*/{},
                                     /*flight_lines=*/{},
                                     /*module_colors=*/nullptr,
                                     /*group_colors=*/nullptr,
                                     /*focus_net_ids=*/nullptr,
                                     /*route_guide_net_ids=*/nullptr,
                                     /*dpr=*/2.0);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  ASSERT_EQ(w, 512u);
  ASSERT_EQ(h, 512u);

  const auto is_yellow = [&pixels, w](const unsigned px, const unsigned py) {
    const size_t i = (static_cast<size_t>(py) * w + px) * 4;
    return pixels[i] == 255 && pixels[i + 1] == 255 && pixels[i + 2] == 0
           && pixels[i + 3] == 255;
  };

  // All four true corners of the 512px tile.
  EXPECT_TRUE(is_yellow(0, 0));
  EXPECT_TRUE(is_yellow(w - 1, 0));
  EXPECT_TRUE(is_yellow(0, h - 1));
  EXPECT_TRUE(is_yellow(w - 1, h - 1));

  // Midpoints of the right and bottom edges, which the 256px border missed
  // entirely.
  EXPECT_TRUE(is_yellow(w - 1, h / 2));
  EXPECT_TRUE(is_yellow(w / 2, h - 1));
}

TEST_F(TileGeneratorTest, DebugDefaultOff)
{
  TileVisibility vis;
  EXPECT_FALSE(vis.debug);
}

//------------------------------------------------------------------------------
// Focus net filtering tests
//------------------------------------------------------------------------------

// A non-null focus always filters: an empty set draws no net, like a focus on a
// net without shapes.  Covers wires, special wires, and special vias.
TEST_F(TileGeneratorTest, FocusNetEmptySetHidesEveryNet)
{
  // Small enough that no shape is under a pixel at z=0.
  block_->setDieArea(odb::Rect(0, 0, 2000, 2000));
  odb::dbTech* tech = getDb()->getTech();
  addM1Stripe(0, 0, 2000, 200);
  odb::dbNet* vss = odb::dbNet::create(block_, "VSS");
  vss->setSigType(odb::dbSigType::GROUND);
  odb::dbSBox::create(odb::dbSWire::create(vss, odb::dbWireType::ROUTED),
                      tech->findVia("via1_0"),
                      1000,
                      1000,
                      odb::dbWireShapeType::STRIPE);
  tst::RoutePath(odb::dbNet::create(block_, "sig"))
      .on(tech->findLayer("metal1"), {0, 1800})
      .to({2000, 1800})
      .build();
  const odb::dbNet* idle = odb::dbNet::create(block_, "idle");
  makeTileGen();
  tile_gen_->eagerInit();

  const TileVisibility vis;
  const std::set<uint32_t> none;
  const std::set<uint32_t> only_idle{idle->getId()};
  for (const char* layer : {"metal1", "via1"}) {
    SCOPED_TRACE(layer);
    const auto tile = [&](const std::set<uint32_t>* focus) {
      return tile_gen_->generateTile(
          layer, 0, 0, 0, vis, {}, {}, {}, {}, nullptr, nullptr, focus);
    };
    const auto focused_elsewhere = tile(&only_idle);
    ASSERT_NE(tile(nullptr), focused_elsewhere) << "nets are drawn unfocused";
    EXPECT_EQ(tile(&none), focused_elsewhere);
  }
}

TEST_F(TileGeneratorTest, FocusNetNonMatchingIdProducesValidTile)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  // Focus on a net ID that doesn't correspond to any routing.
  // Should produce a valid tile (instances still drawn, just net shapes
  // filtered).
  std::set<uint32_t> focus_ids{99999};
  auto png = tile_gen_->generateTile("metal1",
                                     0,
                                     0,
                                     0,
                                     TileVisibility(),
                                     {},
                                     {},
                                     {},
                                     {},
                                     nullptr,
                                     nullptr,
                                     &focus_ids);
  ASSERT_FALSE(png.empty());

  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_EQ(w, 256u);
  EXPECT_EQ(h, 256u);
}

TEST_F(TileGeneratorTest, FocusNetWithRealNetId)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  odb::dbNet* net = odb::dbNet::create(block_, "focus_test_net");
  makeTileGen();

  // Focus on the created net's ID.  Even without routing shapes,
  // the tile should be generated without errors.
  std::set<uint32_t> focus_ids{net->getId()};
  auto png = tile_gen_->generateTile("metal1",
                                     0,
                                     0,
                                     0,
                                     TileVisibility(),
                                     {},
                                     {},
                                     {},
                                     {},
                                     nullptr,
                                     nullptr,
                                     &focus_ids);
  ASSERT_FALSE(png.empty());

  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_EQ(w, 256u);
  EXPECT_EQ(h, 256u);
}

TEST_F(TileGeneratorTest, FocusNetNullPtrAllowsAllNets)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  // nullptr means no focus filtering — should match default behavior.
  auto png_default = tile_gen_->generateTile("metal1", 0, 0, 0);
  auto png_null = tile_gen_->generateTile(
      "metal1", 0, 0, 0, TileVisibility(), {}, {}, {}, {}, nullptr, nullptr);
  EXPECT_EQ(png_default, png_null);
}

TEST_F(TileGeneratorTest, SemiTransparentOverlayUsesStraightAlpha)
{
  placeInst("BUF_X16", "buf0", 0, 0);
  placeInst("BUF_X16", "buf1", 90000, 90000);
  makeTileGen();

  const odb::Rect rect(0, 0, 100000, 100000);
  auto png = tile_gen_->generateTile(
      "nonexistent_layer", 0, 0, 0, TileVisibility(), {rect}, {});

  unsigned w = 0;
  unsigned h = 0;
  const auto pixels = decodePng(png, w, h);
  ASSERT_EQ(w, 256u);
  ASSERT_EQ(h, 256u);

  const int center = (128 * 256 + 128) * 4;
  EXPECT_EQ(pixels[center + 0], 255);
  EXPECT_EQ(pixels[center + 1], 255);
  EXPECT_EQ(pixels[center + 2], 0);
  EXPECT_EQ(pixels[center + 3], 30);
}

//------------------------------------------------------------------------------
// Via enclosure rendering tests
//------------------------------------------------------------------------------

TEST_F(TileGeneratorTest, SpecialNetViaEnclosureDrawnOnMetalLayer)
{
  // Create a power net with a special wire containing a tech via.
  // via1_0 has boxes on via1 (cut), metal1 (enclosure), metal2 (enclosure).
  // The search index stores vias under the cut layer.  The renderer must
  // look up adjacent cut layers when rendering a metal layer to find and
  // draw the enclosure boxes.

  odb::dbTech* tech = getDb()->getTech();
  odb::dbTechVia* via_def = tech->findVia("via1_0");
  ASSERT_NE(via_def, nullptr);
  odb::dbTechLayer* m1 = tech->findLayer("metal1");
  ASSERT_NE(m1, nullptr);

  odb::dbNet* pwr = odb::dbNet::create(block_, "VDD");
  pwr->setSigType(odb::dbSigType::POWER);
  odb::dbSWire* swire = odb::dbSWire::create(pwr, odb::dbWireType::ROUTED);

  // Add a metal1 power strap that defines a small bounding box (1000 dbu)
  // so the via enclosure (280 dbu) occupies many pixels at zoom 0.
  odb::dbSBox::create(
      swire, m1, 0, 0, 1000, 1000, odb::dbWireShapeType::STRIPE);
  odb::dbSBox* sbox = odb::dbSBox::create(
      swire, via_def, 500, 500, odb::dbWireShapeType::IOWIRE);
  ASSERT_NE(sbox, nullptr);

  fitDieToContent();
  makeTileGen();
  tile_gen_->eagerInit();

  TileVisibility vis;
  vis.stdcells = false;

  // Sanity check: the cut layer itself should have pixels (existing code).
  auto png_cut = tile_gen_->generateTile("via1", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels_cut = decodePng(png_cut, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_cut))
      << "Via cut should be drawn on via1 (sanity check)";

  // Render metal1 with special_nets enabled — should see the enclosure.
  auto png = tile_gen_->generateTile("metal1", 0, 0, 0, vis);
  auto pixels = decodePng(png, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels))
      << "Via enclosure should be drawn on metal1";

  // Also check metal2 enclosure.
  auto png_m2 = tile_gen_->generateTile("metal2", 0, 0, 0, vis);
  auto pixels_m2 = decodePng(png_m2, w, h);
  EXPECT_TRUE(hasNonTransparentPixel(pixels_m2))
      << "Via enclosure should be drawn on metal2";

  // Disable special_nets — tile should be transparent.
  vis.special_nets = false;
  auto png_off = tile_gen_->generateTile("metal1", 0, 0, 0, vis);
  auto pixels_off = decodePng(png_off, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_off))
      << "Via enclosure should be hidden when special_nets is off";
}

//------------------------------------------------------------------------------
// Row and site rendering tests
//------------------------------------------------------------------------------

// Helper to create a row with the Nangate45 site.
class RowRenderingTest : public TileGeneratorTest
{
 protected:
  void SetUp() override
  {
    TileGeneratorTest::SetUp();
    site_ = lib_->findSite("FreePDK45_38x28_10R_NP_162NW_34O");
    ASSERT_NE(site_, nullptr);
    // Site is 380 x 2800 DBU (0.19 x 1.4 um at 2000 DBU/um).
    // Create a row with 100 sites starting at origin.
    row_ = odb::dbRow::create(block_,
                              "row0",
                              site_,
                              0,
                              0,
                              odb::dbOrientType::R0,
                              odb::dbRowDir::HORIZONTAL,
                              100,
                              site_->getWidth());
    ASSERT_NE(row_, nullptr);
  }

  odb::dbSite* site_ = nullptr;
  odb::dbRow* row_ = nullptr;
};

TEST_F(RowRenderingTest, RowOutlineDrawnWhenVisible)
{
  makeTileGen();

  TileVisibility vis;
  vis.rows = true;
  vis.stdcells = false;
  // Enable site visibility via raw JSON.
  vis.parseFromJson(parseObj(
      R"({"rows":true,"stdcells":false,"site_FreePDK45_38x28_10R_NP_162NW_34O":true})"));

  auto png = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  // By colour, not by "anything drawn": the gray die/core outline is painted
  // on every _instances tile, so a plain non-transparent test passes even with
  // row drawing removed entirely.
  EXPECT_TRUE(hasRowColorPixel(pixels))
      << "Row outline should be drawn when rows are visible";
}

TEST_F(RowRenderingTest, RowHiddenWhenSiteNotVisible)
{
  makeTileGen();

  TileVisibility vis;
  vis.rows = true;
  vis.stdcells = false;
  // Rows enabled but this specific site is not visible.
  vis.parseFromJson(parseObj(R"({"rows":true,"stdcells":false})"));

  auto png = tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  // Ignore the always-on gray die/core outline (Qt parity).
  EXPECT_FALSE(hasNonOutlinePixel(pixels))
      << "Row should be hidden when its site is not in the visibility list";
}

// Samples a tile lying STRICTLY inside the row, so neither the row's own
// edges nor the die outline reach it and the only thing that can ink it is a
// site edge.  A tile at the row origin would be inked by the row corner and by
// the die corner alike, and so would pass with site drawing removed.
TEST_F(RowRenderingTest, IndividualSitesDrawnWhenZoomedIn)
{
  makeTileGen();

  TileVisibility vis;
  vis.parseFromJson(parseObj(
      R"({"rows":true,"stdcells":false,"site_FreePDK45_38x28_10R_NP_162NW_34O":true})"));

  // 256 tiles → ~400 DBU per tile, so the 380 DBU site clears the 5 px gate
  // and a whole tile still fits inside the row's 2800 DBU height.
  const int zoom = 8;
  const int num_tiles = static_cast<int>(1u << static_cast<unsigned>(zoom));
  const odb::Rect bounds = tile_gen_->getBounds();
  const double tile_dbu = static_cast<double>(bounds.maxDXDY()) / num_tiles;
  const odb::Rect row_box = row_->getBBox();

  // First tile index whose whole DBU span sits between `lo` and `hi`.
  const auto index_inside = [&](int origin, int lo, int hi) {
    for (int i = 0; i < num_tiles; ++i) {
      const double a = origin + i * tile_dbu;
      if (a > lo && a + tile_dbu < hi) {
        return i;
      }
    }
    return -1;
  };
  const int tx = index_inside(bounds.xMin(), row_box.xMin(), row_box.xMax());
  const int dbu_y_idx
      = index_inside(bounds.yMin(), row_box.yMin(), row_box.yMax());
  ASSERT_GE(tx, 0) << "no tile column falls strictly inside the row";
  ASSERT_GE(dbu_y_idx, 0) << "no tile row falls strictly inside the row";
  // Leaflet y is flipped: dbu_y_index = num_tiles - 1 - leaflet_y.
  const int ly = num_tiles - 1 - dbu_y_idx;

  auto png = tile_gen_->generateTile("_instances", zoom, tx, ly, vis);
  unsigned w = 0, h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_TRUE(hasRowColorPixel(pixels))
      << "site outlines should ink a tile inside the row";

  // Control: with rows off the same tile is empty, which is what proves the
  // ink above came from the sites and not from something always drawn.
  TileVisibility vis_off;
  vis_off.parseFromJson(parseObj(R"({"rows":false,"stdcells":false})"));
  auto png_off = tile_gen_->generateTile("_instances", zoom, tx, ly, vis_off);
  auto pixels_off = decodePng(png_off, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels_off))
      << "nothing but rows should reach a tile inside the row";
}

TEST_F(RowRenderingTest, RowsDefaultOff)
{
  TileVisibility vis;
  EXPECT_FALSE(vis.rows);
}

//------------------------------------------------------------------------------
// serializeTechResponse — exercises the contract main.js relies on for the
// document title (techData.block_name).
//------------------------------------------------------------------------------

//------------------------------------------------------------------------------
// Selectability — parallel column added to the display panel, mirroring the
// Qt GUI's selectability column.  Picks (selectAt) require both visible AND
// selectable, but rendering ignores the selectability flags.
//------------------------------------------------------------------------------

TEST_F(TileGeneratorTest, SelectableDefaultAllTrue)
{
  TileVisibility vis;
  EXPECT_TRUE(vis.stdcells_selectable);
  EXPECT_TRUE(vis.macros_selectable);
  EXPECT_TRUE(vis.net_signal_selectable);
  EXPECT_TRUE(vis.net_power_selectable);
  EXPECT_TRUE(vis.net_clock_selectable);
  EXPECT_TRUE(vis.pins_selectable);
  EXPECT_TRUE(vis.inst_pins_selectable);
  EXPECT_TRUE(vis.placement_blockages_selectable);
  EXPECT_TRUE(vis.routing_obstructions_selectable);
  EXPECT_FALSE(vis.has_selectable_layers);
}

TEST_F(TileGeneratorTest, ParseFromJsonReadsSelectableKeys)
{
  TileVisibility vis;
  vis.parseFromJson(
      parseObj(R"({"s_stdcells":false,"s_macros":true,"s_net_signal":false,)"
               R"("s_pins":false,"s_inst_pins":false,)"
               R"("selectable_layers":["metal1","metal2"]})"));
  EXPECT_FALSE(vis.stdcells_selectable);
  EXPECT_TRUE(vis.macros_selectable);
  EXPECT_FALSE(vis.net_signal_selectable);
  EXPECT_FALSE(vis.pins_selectable);
  EXPECT_FALSE(vis.inst_pins_selectable);
  EXPECT_TRUE(vis.has_selectable_layers);
  EXPECT_TRUE(vis.isLayerSelectable("metal1"));
  EXPECT_TRUE(vis.isLayerSelectable("metal2"));
  EXPECT_FALSE(vis.isLayerSelectable("metal3"));
}

TEST_F(TileGeneratorTest, IsNetSelectableRespectsSignalType)
{
  odb::dbNet* sig_net = odb::dbNet::create(block_, "sig");
  sig_net->setSigType(odb::dbSigType::SIGNAL);
  odb::dbNet* pwr_net = odb::dbNet::create(block_, "vdd");
  pwr_net->setSigType(odb::dbSigType::POWER);

  TileVisibility vis;
  EXPECT_TRUE(vis.isNetSelectable(sig_net));
  EXPECT_TRUE(vis.isNetSelectable(pwr_net));

  vis.net_signal_selectable = false;
  EXPECT_FALSE(vis.isNetSelectable(sig_net));
  EXPECT_TRUE(vis.isNetSelectable(pwr_net));
}

TEST_F(TileGeneratorTest, IsLayerSelectableDefaultsTrueWhenUnspecified)
{
  TileVisibility vis;
  // No selectable_layers list ⇒ every layer is selectable.
  EXPECT_TRUE(vis.isLayerSelectable("metal1"));
  EXPECT_TRUE(vis.isLayerSelectable("anything"));
}

TEST_F(TileGeneratorTest, SelectAtGatesInstancesBySelectability)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();
  tile_gen_->eagerInit();

  const odb::Rect bbox = inst->getBBox()->getBox();
  const int cx = (bbox.xMin() + bbox.xMax()) / 2;
  const int cy = (bbox.yMin() + bbox.yMax()) / 2;

  // Default visibility + selectability ⇒ the inst is picked.
  TileVisibility vis;
  auto results = tile_gen_->selectAt(cx, cy, /*zoom=*/0, vis);
  EXPECT_EQ(results.size(), 1u);

  // Visible but not selectable ⇒ no pick.
  TileVisibility vis_no_sel;
  vis_no_sel.stdcells_selectable = false;
  auto results_no_sel = tile_gen_->selectAt(cx, cy, /*zoom=*/0, vis_no_sel);
  EXPECT_EQ(results_no_sel.size(), 0u);

  // Confirm the path-through-parseFromJson works too.
  TileVisibility vis_json;
  vis_json.parseFromJson(parseObj(R"({"s_stdcells":false})"));
  auto results_json = tile_gen_->selectAt(cx, cy, /*zoom=*/0, vis_json);
  EXPECT_EQ(results_json.size(), 0u);
}

TEST_F(TileGeneratorTest, SelectAtGatesInstancesByLayerSelectability)
{
  // Layer selectability does NOT gate instance picks (insts aren't on a
  // layer) — only routing-shape picks.  Confirm an inst still picks when
  // the selectable_layers list is non-empty but doesn't list anything.
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();
  tile_gen_->eagerInit();

  const odb::Rect bbox = inst->getBBox()->getBox();
  const int cx = (bbox.xMin() + bbox.xMax()) / 2;
  const int cy = (bbox.yMin() + bbox.yMax()) / 2;

  TileVisibility vis;
  vis.parseFromJson(parseObj(R"({"selectable_layers":[]})"));
  EXPECT_TRUE(vis.has_selectable_layers);
  auto results = tile_gen_->selectAt(cx, cy, /*zoom=*/0, vis);
  EXPECT_EQ(results.size(), 1u);
}

//------------------------------------------------------------------------------
// Renderer::select — a click can hit an object a renderer owns.  Qt walks the
// layers in reverse, visible AND selectable only, then makes one pass with a
// null layer (LayoutViewer::selectAt).
//------------------------------------------------------------------------------

// Records the layers it is asked about and can claim the click.
struct RendererSelectRecorder
{
  std::vector<std::string> asked;   // "" for the layer-independent pass
  bool claim_on_null_pass = false;  // return an object on that pass

  void install()
  {
    TileGenerator::setRendererHooks({
        .select =
            [this](odb::dbTechLayer* layer,
                   const odb::Rect& region,
                   std::vector<SelectionResult>& out) {
              asked.emplace_back(layer != nullptr ? layer->getName() : "");
              if (layer == nullptr && claim_on_null_pass) {
                out.push_back({
                    .object = std::any{},
                    .name = "renderer-object",
                    .type_name = "GCell",
                    .bbox = region,
                    .world_xfm = odb::dbTransform(),
                    .is_inst = false,
                });
              }
            },
    });
  }

  static void clear() { TileGenerator::setRendererHooks({}); }
};

TEST_F(TileGeneratorTest, RendererSelectAsksEveryLayerThenTheNullPassLast)
{
  placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();
  tile_gen_->eagerInit();

  RendererSelectRecorder recorder;
  recorder.install();
  TileVisibility vis;
  tile_gen_->selectAt(20000, 20000, /*zoom=*/0, vis);
  RendererSelectRecorder::clear();

  ASSERT_FALSE(recorder.asked.empty());
  // psm::DebugGui::select clears its state on the null pass, so it has to be
  // the last thing asked.
  EXPECT_EQ(recorder.asked.back(), "")
      << "the layer-independent pass must come after every layer";
  EXPECT_EQ(std::ranges::count(recorder.asked, std::string()), 1)
      << "and it must happen exactly once";
  // Reverse layer order, as in Qt: metal2 is asked before metal1.
  const auto m1 = std::ranges::find(recorder.asked, std::string("metal1"));
  const auto m2 = std::ranges::find(recorder.asked, std::string("metal2"));
  ASSERT_NE(m1, recorder.asked.end());
  ASSERT_NE(m2, recorder.asked.end());
  EXPECT_LT(m2 - recorder.asked.begin(), m1 - recorder.asked.begin());
}

TEST_F(TileGeneratorTest, RendererSelectSkipsHiddenAndUnselectableLayers)
{
  placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();
  tile_gen_->eagerInit();

  // Only metal1 visible.
  RendererSelectRecorder hidden;
  hidden.install();
  TileVisibility vis;
  tile_gen_->selectAt(20000, 20000, /*zoom=*/0, vis, {"metal1"});
  RendererSelectRecorder::clear();
  EXPECT_EQ(hidden.asked, (std::vector<std::string>{"metal1", ""}));

  // Visible but not selectable ⇒ not asked at all.
  RendererSelectRecorder unselectable;
  unselectable.install();
  TileVisibility vis_no_sel;
  vis_no_sel.parseFromJson(parseObj(R"({"selectable_layers":[]})"));
  tile_gen_->selectAt(20000, 20000, /*zoom=*/0, vis_no_sel, {"metal1"});
  RendererSelectRecorder::clear();
  EXPECT_EQ(unselectable.asked, (std::vector<std::string>{""}))
      << "only the layer-independent pass survives";
}

// Qt pushes renderer hits before searching the design, so a renderer's object
// wins the click.  Here the sort that promotes instances must not bury it.
TEST_F(TileGeneratorTest, RendererSelectResultsComeBeforeDesignObjects)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();
  tile_gen_->eagerInit();

  const odb::Rect bbox = inst->getBBox()->getBox();
  const int cx = (bbox.xMin() + bbox.xMax()) / 2;
  const int cy = (bbox.yMin() + bbox.yMax()) / 2;

  RendererSelectRecorder recorder;
  recorder.claim_on_null_pass = true;
  recorder.install();
  TileVisibility vis;
  auto results = tile_gen_->selectAt(cx, cy, /*zoom=*/0, vis);
  RendererSelectRecorder::clear();

  ASSERT_GE(results.size(), 2u) << "the instance and the renderer object";
  EXPECT_EQ(results.front().name, "renderer-object");
  EXPECT_EQ(results.front().type_name, "GCell");
  EXPECT_TRUE(std::ranges::any_of(results, [](const SelectionResult& r) {
    return r.is_inst;
  })) << "the instance is still picked, just behind";
}

// With no callback installed nothing changes: the plain openroad binary with
// no web server never installs one.
TEST_F(TileGeneratorTest, RendererSelectIsANoOpWithoutACallback)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();
  tile_gen_->eagerInit();

  const odb::Rect bbox = inst->getBBox()->getBox();
  TileVisibility vis;
  auto results = tile_gen_->selectAt((bbox.xMin() + bbox.xMax()) / 2,
                                     (bbox.yMin() + bbox.yMax()) / 2,
                                     /*zoom=*/0,
                                     vis);
  EXPECT_EQ(results.size(), 1u);
}

//------------------------------------------------------------------------------

TEST_F(TileGeneratorTest, SerializeTechResponseContainsBlockName)
{
  // Nangate45Fixture creates the block with name "top".
  makeTileGen();
  const std::string json
      = boost::json::serialize(serializeTechResponse(*tile_gen_));
  // Field name and value should both appear.  Looser than a full JSON
  // parse but sufficient: this is the contract main.js consumes.
  EXPECT_NE(json.find("\"block_name\""), std::string::npos)
      << "tech response missing block_name key; got: " << json;
  EXPECT_NE(json.find("\"top\""), std::string::npos)
      << "tech response missing block name value \"top\"; got: " << json;
}

TEST_F(TileGeneratorTest, LayerHierarchyBacksideCategory)
{
  odb::dbTech* tech = getDb()->getTech();

  // Mark metal1 and via1 as backside.
  tech->findLayer("metal1")->setBackside(true);
  tech->findLayer("via1")->setBackside(true);

  makeTileGen();
  const auto resp = serializeTechResponse(*tile_gen_);
  ASSERT_TRUE(resp.contains("layer_hierarchy"));
  const auto& hier = resp.at("layer_hierarchy").as_object();

  // Top-level layers should NOT contain the backside layers.
  const auto& top_layers = hier.at("layers").as_array();
  for (const auto& l : top_layers) {
    const auto& name = l.as_object().at("name").as_string();
    EXPECT_NE(name, "metal1") << "backside metal1 should not be at top level";
    EXPECT_NE(name, "via1") << "backside via1 should not be at top level";
  }

  // A "Backside" category node should exist in instances.
  const auto& instances = hier.at("instances").as_array();
  const boost::json::object* backside_node = nullptr;
  for (const auto& inst : instances) {
    const auto& obj = inst.as_object();
    if (obj.at("name").as_string() == "Backside") {
      backside_node = &obj;
      break;
    }
  }
  if (backside_node == nullptr) {
    ADD_FAILURE() << "layer_hierarchy missing Backside category node";
    return;
  }
  EXPECT_EQ(backside_node->at("type").as_string(), "category");

  // The backside node should contain exactly metal1 and via1.
  const auto& bs_layers = backside_node->at("layers").as_array();
  std::set<std::string> bs_names;
  for (const auto& l : bs_layers) {
    bs_names.insert(std::string(l.as_object().at("name").as_string()));
  }
  EXPECT_EQ(bs_names, (std::set<std::string>{"metal1", "via1"}));
}

TEST_F(TileGeneratorTest, LayerHierarchyNoBacksideCategory)
{
  // No layers marked backside — there should be no Backside category.
  makeTileGen();
  const auto resp = serializeTechResponse(*tile_gen_);
  const auto& hier = resp.at("layer_hierarchy").as_object();
  const auto& instances = hier.at("instances").as_array();
  for (const auto& inst : instances) {
    EXPECT_NE(inst.as_object().at("name").as_string(), "Backside")
        << "Backside category should not appear when no layers are backside";
  }
}

// ─── Anti-moiré band-limit (issue #10463) ────────────────────────────────

// Build a dense periodic array of small cells whose OUTPUT pitch lands in the
// sub-pixel regime that aliases into a moiré beat without band-limiting.  N
// cells per row over the die => output pitch ~ 256/N px at z=0.
class MoireArrayTest : public TileGeneratorTest
{
 protected:
  // Returns the cell pitch in DBU.
  int buildArray(int n)
  {
    odb::dbMaster* m = lib_->findMaster("INV_X1");
    EXPECT_NE(m, nullptr);
    const int pitch = 2 * std::max(m->getWidth(), m->getHeight());
    const int die = n * pitch;
    block_->setDieArea(odb::Rect(0, 0, die, die));
    int id = 0;
    for (int iy = 0; iy < n; ++iy) {
      for (int ix = 0; ix < n; ++ix) {
        odb::dbInst* inst = odb::dbInst::create(
            block_, m, ("d" + std::to_string(id++)).c_str());
        inst->setLocation(ix * pitch, iy * pitch);
        inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      }
    }
    return pitch;
  }

  // Build an n x n bump array (master tagged COVER_BUMP) sized so each bump
  // renders ~target_px CSS px at z=0 (where bounds ~= die, so output size =
  // cell*256/die).  Used to land bump sizes inside the LOD crossfade band.
  void buildBumpArrayTargetPx(int n, double target_px)
  {
    odb::dbMaster* m = lib_->findMaster("INV_X1");
    EXPECT_NE(m, nullptr);
    m->setType(odb::dbMasterType::COVER_BUMP);
    const int cell = std::max(m->getWidth(), m->getHeight());
    const int die = static_cast<int>(cell * 256.0 / target_px);
    const int pitch = die / n;  // output pitch = 256/n px; > cell ⇒ gaps
    block_->setDieArea(odb::Rect(0, 0, die, die));
    int id = 0;
    for (int iy = 0; iy < n; ++iy) {
      for (int ix = 0; ix < n; ++ix) {
        odb::dbInst* inst = odb::dbInst::create(
            block_, m, ("b" + std::to_string(id++)).c_str());
        inst->setLocation(ix * pitch, iy * pitch);
        inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
      }
    }
  }
};

TEST_F(MoireArrayTest, DenseArraySubPixelHasNoBeat)
{
  buildArray(/*n=*/128);  // output pitch ~2 px — the regime that aliases
  makeTileGen();
  unsigned w = 0;
  unsigned h = 0;
  auto pixels = decodePng(tile_gen_->generateTile("_instances", 0, 0, 0), w, h);
  EXPECT_EQ(w, 256u);
  const int iw = static_cast<int>(w);
  const int ih = static_cast<int>(h);
  // Measure the central macro-uniform window: the full-tile profile is
  // dominated by the array's outer edge / surrounding margin (a legitimate
  // low-frequency envelope, not a beat).  In the interior the beat band must
  // stay nearly empty.
  const double beat
      = beatFracWindow(pixels, iw, iw / 4, ih / 4, 3 * iw / 4, 3 * ih / 4);
  EXPECT_LT(beat, 0.06) << "moiré beat present in dense sub-pixel bump array";
}

TEST_F(MoireArrayTest, DenseBumpArrayOffGridPitchHasNoBeat)
{
  // Property guard: a kPhysBump array whose super-pixel pitch (512/n at z=0)
  // is off an integer (n=126 → 4.063, etc.) must stay beat-free.  NOTE: this
  // synthetic (INV_X1-as-bump) does NOT reproduce the strong beat seen on
  // real designs — that needed large near-pitch footprints whose floor/ceil
  // rounding closed the sub-pixel gaps (→ sheet) and jittered ±1 px (→ beat).
  // The AUTHORITATIVE regression check for this fix was a visual A/B on the
  // real multi_tech_stack.3dbx (RODADA 18): RODADA-17 rendered SUB_M2 as
  // solid blue sheets; exact-area coverage renders faithful discrete dots / a
  // faint tint with no beat.  Keep this as a cheap lower-bound guard; the
  // real gate stays visual (see plan).  Exact area coverage integrates each
  // pixel independent of sub-pixel phase → no jitter → no beat for any
  // off-grid pitch.
  odb::dbMaster* m = lib_->findMaster("INV_X1");
  ASSERT_NE(m, nullptr);
  m->setType(odb::dbMasterType::COVER_BUMP);

  for (const int n : {126, 127, 130}) {  // super-pitch 4.063 / 4.031 / 3.938
    std::vector<odb::dbInst*> existing;
    for (odb::dbInst* inst : block_->getInsts()) {
      existing.push_back(inst);
    }
    for (odb::dbInst* inst : existing) {
      odb::dbInst::destroy(inst);
    }
    buildArray(n);
    makeTileGen();
    unsigned w = 0;
    unsigned h = 0;
    auto pixels
        = decodePng(tile_gen_->generateTile("_instances", 0, 0, 0), w, h);
    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const double beat
        = beatFracWindow(pixels, iw, iw / 4, ih / 4, 3 * iw / 4, 3 * ih / 4);
    EXPECT_LT(beat, 0.06) << "moiré beat at off-grid bump array n=" << n;
  }
}

TEST_F(MoireArrayTest, ResolvedArrayStaysSharp)
{
  // Same array, but viewed zoomed-in (z=3) so the pitch resolves to ~16 px.
  // Band-limiting must NOT smear it into a flat tint: structure (high block
  // CV) survives while the beat band stays empty.
  buildArray(/*n=*/128);
  makeTileGen();
  unsigned w = 0;
  unsigned h = 0;
  // Central tile at z=3 (8x8 tiles); guaranteed to sit inside the array.
  auto pixels = decodePng(tile_gen_->generateTile("_instances", 3, 4, 4), w, h);
  // The resolved grid's fundamental (~16 px pitch) legitimately lives in the
  // beat band, so beatFrac is NOT a valid check here — the point is only that
  // the structure survived (high block-CV), i.e. it wasn't smeared to a tint.
  EXPECT_GT(blockAlphaCV(pixels, w, h, 8), 0.10)
      << "resolved grid was over-blurred into a flat tint";
}

// Spread of the per-column and per-row mean alpha over the central half of a
// tile, relative to their mean: 0 for a flat tint.  A beat shows up as bands of
// columns or rows carrying more or less ink.
double profileSpread(const std::vector<unsigned char>& rgba, const int w)
{
  const int x0 = w / 4;
  const int x1 = 3 * w / 4;
  std::vector<double> cols(x1 - x0, 0.0);
  std::vector<double> rows(x1 - x0, 0.0);
  for (int y = x0; y < x1; ++y) {
    for (int x = x0; x < x1; ++x) {
      const double a = rgba[(static_cast<size_t>(y) * w + x) * 4 + 3];
      cols[x - x0] += a;
      rows[y - x0] += a;
    }
  }
  double worst = 0.0;
  for (const auto* v : {&cols, &rows}) {
    const auto [lo, hi] = std::ranges::minmax(*v);
    double mean = 0.0;
    for (const double c : *v) {
      mean += c;
    }
    mean /= v->size();
    if (mean > 0.0) {
      worst = std::max(worst, (hi - lo) / mean);
    }
  }
  return worst;
}

// Place an n x n array of INV_X1 tagged COVER_BUMP on `pitch`, with the die
// fitted to it.
void placeBumpArray(odb::dbBlock* block,
                    odb::dbMaster* m,
                    const int n,
                    const int pitch)
{
  m->setType(odb::dbMasterType::COVER_BUMP);
  block->setDieArea(odb::Rect(0, 0, n * pitch, n * pitch));
  int id = 0;
  for (int iy = 0; iy < n; ++iy) {
    for (int ix = 0; ix < n; ++ix) {
      odb::dbInst* inst = odb::dbInst::create(
          block, m, ("bump" + std::to_string(id++)).c_str());
      inst->setLocation(ix * pitch, iy * pitch);
      inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    }
  }
}

// "Detailed view" re-admits sub-pixel instances and their pin shapes, which the
// coverage rasterizer must still draw without a beat: an array of sub-pixel
// bumps on a ~2 px pitch, on both the instance pass and a metal layer.  Snapped
// rendering makes each bump 1 or 2 px depending on its phase, which shows up
// here as whole columns and rows of extra ink.
TEST_F(MoireArrayTest, DetailedViewSubPixelBumpArrayHasNoBeat)
{
  odb::dbMaster* m = lib_->findMaster("INV_X1");
  ASSERT_NE(m, nullptr);
  placeBumpArray(block_, m, /*n=*/128, 2 * m->getHeight());
  makeTileGen();
  TileVisibility vis;
  vis.detailed = true;
  for (const char* layer : {"_instances", "metal1"}) {
    const std::vector<unsigned char> png
        = tile_gen_->generateTile(layer, 0, 0, 0, vis);
    unsigned w = 0;
    unsigned h = 0;
    const auto pixels = decodePng(png, w, h);
    ASSERT_TRUE(hasNonTransparentPixel(pixels)) << layer;
    // A tint lying near an alpha-quantization boundary can tip single
    // columns or rows one level (1/15 of the colour's alpha, ~8% of the
    // mean here) up or down; a beat moves whole bands by far more.
    EXPECT_LT(profileSpread(pixels, static_cast<int>(w)), 0.10)
        << "moiré beat on " << layer;
    // Coverage is quantized so the tile keeps the indexed PNG path; byte 25
    // of a PNG is the IHDR colour type, 3 for a palette.
    ASSERT_GT(png.size(), 25u);
    EXPECT_EQ(png[25], 3) << layer << " fell back to full-colour PNG";
  }
}

// A dot's coverage footprint reaches past the dot, so dots just across a tile
// boundary must still paint this tile's edge pixels.  Sub-pixel dots on a 2 px
// pitch at z=1: any four adjacent columns span two periods, so the four
// columns straddling the boundary between tiles x=0 and x=1 must carry the
// same ink as the average column.
TEST_F(MoireArrayTest, DotFootprintsCrossTileEdgesWithoutASeam)
{
  odb::dbMaster* m = lib_->findMaster("INV_X1");
  ASSERT_NE(m, nullptr);
  placeBumpArray(block_, m, /*n=*/256, 4 * m->getHeight());
  makeTileGen();
  TileVisibility vis;
  vis.detailed = true;
  unsigned w = 0;
  unsigned h = 0;
  const auto left
      = decodePng(tile_gen_->generateTile("_instances", 1, 0, 0, vis), w, h);
  const auto right
      = decodePng(tile_gen_->generateTile("_instances", 1, 1, 0, vis), w, h);
  ASSERT_EQ(w, 256u);
  // Column ink across the two tiles side by side.
  std::vector<double> ink(static_cast<size_t>(w) * 2, 0.0);
  for (unsigned y = 0; y < h; ++y) {
    for (unsigned x = 0; x < w; ++x) {
      ink[x] += left[(static_cast<size_t>(y) * w + x) * 4 + 3];
      ink[w + x] += right[(static_cast<size_t>(y) * w + x) * 4 + 3];
    }
  }
  double interior = 0.0;
  for (unsigned x = 32; x < 2 * w - 32; ++x) {
    interior += ink[x];
  }
  interior /= 2 * w - 64;
  ASSERT_GT(interior, 0.0);
  const double seam = (ink[w - 2] + ink[w - 1] + ink[w] + ink[w + 1]) / 4;
  EXPECT_NEAR(seam / interior, 1.0, 0.03)
      << "tile edges lost the ink of dots just across the boundary";
}

// The die outline is drawn on the pixel just inside the die.  A 3DBlox top
// chip has no block, so no label margin widens the bounds and at z=0 the die
// fills the tile exactly: there is no neighbouring tile beyond its right and
// top edges, so the one tile must draw all four.
// Instances are drawn into a buffer that extends kTileApronPx past every tile
// edge, and the checks that decide whether an outline edge falls in the tile
// must span all of it.  An instance whose right edge lies 1.2 px inside the
// tile's right boundary must have that edge drawn; the neighbouring tile only
// draws it into its own apron, which is cropped.
TEST_F(TileGeneratorTest, InstanceEdgeInTheLastPixelsOfATileIsDrawn)
{
  makeTileGen();
  const odb::Rect bounds = tile_gen_->getBounds();
  const double tile_dbu = bounds.maxDXDY() / 2.0;  // z=1
  const double dbu_per_px = tile_dbu / 256.0;
  odb::dbMaster* m = lib_->findMaster("BUF_X16");
  ASSERT_NE(m, nullptr);
  const int xh = static_cast<int>(bounds.xMin() + tile_dbu - 1.2 * dbu_per_px);
  const int y = static_cast<int>(bounds.yMin() + tile_dbu / 2);
  placeInst("BUF_X16", "edge", xh - static_cast<int>(m->getWidth()), y);
  makeTileGen();
  ASSERT_EQ(tile_gen_->getBounds(), bounds)
      << "placing the instance moved the tile grid";

  TileVisibility vis;
  vis.placement_blockages = false;
  unsigned w = 0, h = 0;
  // z=1 x=0 is the left column; y=1 is the lower row (Leaflet counts down).
  const auto pixels
      = decodePng(tile_gen_->generateTile("_instances", 1, 0, 1, vis), w, h);
  ASSERT_EQ(w, 256u);
  int lit = 0;
  for (unsigned row = 0; row < h; ++row) {
    lit += pixels[(static_cast<size_t>(row) * w + 255) * 4 + 3] > 0;
  }
  const int height_px = static_cast<int>(m->getHeight() / dbu_per_px);
  EXPECT_GE(lit, height_px - 2)
      << "the instance's right edge was dropped near the tile boundary";
}

TEST_F(TileGeneratorTest, DieOutlineDrawsAllFourEdgesWhenItFillsTheTile)
{
  makeSharedChipletRoot(getDb(), chip_, /*num_insts=*/1);
  makeTileGen();
  ASSERT_EQ(tile_gen_->getBounds(), block_->getDieArea())
      << "fixture no longer frames the die exactly";
  unsigned w = 0;
  unsigned h = 0;
  const auto pixels
      = decodePng(tile_gen_->generateTile("_instances", 0, 0, 0), w, h);
  ASSERT_EQ(w, 256u);
  ASSERT_EQ(h, 256u);
  auto lit = [&](const int x, const int y) {
    return pixels[(static_cast<size_t>(y) * w + x) * 4 + 3] > 0;
  };
  int left = 0;
  int right = 0;
  int top = 0;
  int bottom = 0;
  for (int i = 0; i < 256; ++i) {
    left += lit(0, i);
    right += lit(255, i);
    top += lit(i, 0);
    bottom += lit(i, 255);
  }
  EXPECT_GT(left, 250) << "left die edge";
  EXPECT_GT(right, 250) << "right die edge";
  EXPECT_GT(top, 250) << "top die edge";
  EXPECT_GT(bottom, 250) << "bottom die edge";
}

TEST_F(MoireArrayTest, BumpArrayBelowThresholdIsCulled)
{
  // Mark the small master as a bump so classifyInstance() returns kPhysBump
  // (the fixture has no STA, so it falls back to the COVER_BUMP master type).
  odb::dbMaster* m = lib_->findMaster("INV_X1");
  ASSERT_NE(m, nullptr);
  m->setType(odb::dbMasterType::COVER_BUMP);

  buildArray(
      /*n=*/128);  // bumps render ~1 px at z=0 → below the cull threshold
  makeTileGen();
  unsigned w = 0;
  unsigned h = 0;
  auto pixels = decodePng(tile_gen_->generateTile("_instances", 0, 0, 0), w, h);
  const int iw = static_cast<int>(w);
  const int ih = static_cast<int>(h);

  // Sub-resolution geometry (a dense bump array whose cells render ~1 px) is
  // culled at the RTree level by searchInsts(size_limit_dbu), matching the Qt
  // GUI: below the viewable threshold it is dropped entirely rather than drawn
  // as a faint coverage tint or a merged opaque sheet.  So the central
  // interior stays fully transparent — no tint, no sheet, no beat.  The
  // above-threshold and resolved-zoom regimes are guarded by
  // BandRendersDiscreteBumpsNotSlab / ResolvedArrayStaysSharp.
  const int x0 = iw / 4;
  const int x1 = 3 * iw / 4;
  const int y0 = ih / 4;
  const int y1 = 3 * ih / 4;
  double alpha_sum = 0.0;
  int n_px = 0;
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      alpha_sum += pixels[(static_cast<size_t>(y) * iw + x) * 4 + 3];
      ++n_px;
    }
  }
  const double mean_alpha = alpha_sum / n_px;
  EXPECT_EQ(mean_alpha, 0.0)
      << "sub-resolution bump array was not culled (Qt parity: it must vanish "
         "at zoom-out, not render a coverage tint or an opaque sheet)";
}

TEST_F(MoireArrayTest, DetailedViewRendersSubResolutionInstances)
{
  // With "Detailed view" on, the sub-resolution cull is relaxed
  // (instance_size_limit_dbu == 0, mirroring the Qt GUI's instanceSizeLimit()
  // in detailed view), so the same dense bump array that vanishes at zoom-out
  // by default is drawn instead.  Off by default so the moiré fix is
  // unchanged in the normal view.
  odb::dbMaster* m = lib_->findMaster("INV_X1");
  ASSERT_NE(m, nullptr);
  m->setType(odb::dbMasterType::COVER_BUMP);

  buildArray(
      /*n=*/128);  // bumps render ~1 px at z=0 → below the cull threshold
  makeTileGen();

  TileVisibility vis;
  vis.detailed = true;

  unsigned w = 0;
  unsigned h = 0;
  auto pixels
      = decodePng(tile_gen_->generateTile("_instances", 0, 0, 0, vis), w, h);
  const int iw = static_cast<int>(w);
  const int ih = static_cast<int>(h);

  const int x0 = iw / 4;
  const int x1 = 3 * iw / 4;
  const int y0 = ih / 4;
  const int y1 = 3 * ih / 4;
  double alpha_sum = 0.0;
  int n_px = 0;
  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      alpha_sum += pixels[(static_cast<size_t>(y) * iw + x) * 4 + 3];
      ++n_px;
    }
  }
  const double mean_alpha = alpha_sum / n_px;
  EXPECT_GT(mean_alpha, 0.0)
      << "detailed view must render sub-resolution instances that the default "
         "view culls (Qt parity: instanceSizeLimit() == 0)";
}

TEST_F(MoireArrayTest, BandRendersDiscreteBumpsNotSlab)
{
  // A bump that renders just below the LOD threshold (~6 px) is drawn as a
  // single discrete coverage mark at its real footprint — NOT a slab covering
  // the inter-bump gaps.  So the interior shows solid bumps separated by
  // transparent gaps: moderate coverage (well under a slab's ~full fill) with
  // some near-opaque bump pixels present.
  buildBumpArrayTargetPx(/*n=*/16, /*target_px=*/6.0);
  makeTileGen();
  unsigned w = 0;
  unsigned h = 0;
  auto pixels = decodePng(tile_gen_->generateTile("_instances", 0, 0, 0), w, h);
  const int iw = static_cast<int>(w);
  const int ih = static_cast<int>(h);
  int nonzero = 0;
  int total = 0;
  int max_alpha = 0;
  for (int y = ih / 4; y < 3 * ih / 4; ++y) {
    for (int x = iw / 4; x < 3 * iw / 4; ++x) {
      ++total;
      const int a = pixels[(static_cast<size_t>(y) * iw + x) * 4 + 3];
      if (a > 0) {
        ++nonzero;
      }
      max_alpha = std::max(max_alpha, a);
    }
  }
  const double coverage = static_cast<double>(nonzero) / total;
  // ~6 px bumps on a ~16 px pitch fill ~14% of the area: discrete, with gaps.
  EXPECT_GT(coverage, 0.03) << "bumps were not drawn (empty interior)";
  EXPECT_LT(coverage, 0.5) << "interior was slabbed over the gaps (merged "
                              "sheet, not discrete bumps)";
  EXPECT_GT(max_alpha, 100)
      << "bumps are not drawn solid (expected discrete near-opaque marks)";
}

TEST_F(MoireArrayTest, BumpArrayBelowThresholdCulledUniformlyAcrossTileSeam)
{
  // The sub-resolution cull must apply uniformly across tile boundaries: a
  // below-threshold bump array is dropped in every tile, so neither the tile
  // interior nor the shared-seam neighborhood shows partial coverage.  Guards
  // against a boundary-only rendering artifact (e.g. a stray black/edge seam)
  // once the global edge-snap was removed in favor of the Qt-parity cull.
  odb::dbMaster* m = lib_->findMaster("INV_X1");
  ASSERT_NE(m, nullptr);
  m->setType(odb::dbMasterType::COVER_BUMP);

  buildArray(/*n=*/128);
  makeTileGen();
  unsigned w = 0;
  unsigned h = 0;
  // Two horizontally adjacent z=1 tiles sharing a boundary inside the array.
  auto left = decodePng(tile_gen_->generateTile("_instances", 1, 0, 0), w, h);
  auto right = decodePng(tile_gen_->generateTile("_instances", 1, 1, 0), w, h);
  const int iw = static_cast<int>(w);
  const int ih = static_cast<int>(h);

  // The _instances pass also draws the always-on gray die/core outline (Qt
  // drawChip parity).  That isn't array coverage, so exclude it: neutral
  // gray at any alpha (outline pixels can come back with partial coverage).
  auto is_array_pixel = [](const unsigned char* p) {
    if (p[3] == 0) {
      return false;
    }
    return !isOutlineGray(p);
  };

  auto coverage = [&](const std::vector<unsigned char>& px, int xa, int xb) {
    int nz = 0;
    int tot = 0;
    for (int y = 0; y < ih; ++y) {
      for (int x = xa; x < xb; ++x) {
        ++tot;
        if (is_array_pixel(&px[(static_cast<size_t>(y) * iw + x) * 4])) {
          ++nz;
        }
      }
    }
    return tot > 0 ? static_cast<double>(nz) / tot : 0.0;
  };

  // Interior coverage vs the seam neighborhood: a few columns on each side of
  // the shared edge.  Under the sub-resolution cull both must be empty — the
  // array is dropped consistently, with no partial coverage leaking at the
  // boundary.
  const double interior = coverage(left, iw / 4, 3 * iw / 4);
  int seam_nz = 0;
  int seam_tot = 0;
  for (int y = 0; y < ih; ++y) {
    for (int x = iw - 4; x < iw; ++x) {  // left tile, right edge
      ++seam_tot;
      if (is_array_pixel(&left[(static_cast<size_t>(y) * iw + x) * 4])) {
        ++seam_nz;
      }
    }
    for (int x = 0; x < 4; ++x) {  // right tile, left edge
      ++seam_tot;
      if (is_array_pixel(&right[(static_cast<size_t>(y) * iw + x) * 4])) {
        ++seam_nz;
      }
    }
  }
  const double seam = static_cast<double>(seam_nz) / seam_tot;
  EXPECT_EQ(interior, 0.0)
      << "sub-resolution bump array was not culled in the tile interior";
  EXPECT_EQ(seam, 0.0)
      << "partial coverage leaked at the tile seam (cull not uniform across "
         "adjacent tiles)";
}

TEST_F(TileGeneratorTest, HiDpiTileRendersAtDeviceResolution)
{
  placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();
  unsigned w = 0;
  unsigned h = 0;
  // dpr=2 → the tile is rendered at 256*2 physical pixels so it maps 1:1 onto
  // a HiDPI device grid (no browser resampling → no re-aliased moiré).
  auto png = tile_gen_->generateTile("_instances",
                                     0,
                                     0,
                                     0,
                                     /*vis=*/TileVisibility(),
                                     /*highlight_rects=*/{},
                                     /*highlight_polys=*/{},
                                     /*colored_rects=*/{},
                                     /*flight_lines=*/{},
                                     /*module_colors=*/nullptr,
                                     /*group_colors=*/nullptr,
                                     /*focus_net_ids=*/nullptr,
                                     /*route_guide_net_ids=*/nullptr,
                                     /*dpr=*/2.0);
  auto pixels = decodePng(png, w, h);
  EXPECT_EQ(w, 512u);
  EXPECT_EQ(h, 512u);
  EXPECT_TRUE(hasNonTransparentPixel(pixels));
}

// The `_clusters` layer colors each instance by the dbGroup it belongs to.
// This is how MPL's clustering (rtl_macro_placer -keep_clustering_data, which
// writes the cluster tree as nested dbGroups) becomes visible in the layout.
TEST_F(TileGeneratorTest, ClustersLayerColorsInstancesByGroup)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 10000, 10000);
  odb::dbGroup* group = odb::dbGroup::create(block_, "cluster_1");
  group->setType(odb::dbGroupType::VISUAL_DEBUG);
  group->addInst(inst);
  makeTileGen();

  std::map<uint32_t, Color> group_colors;
  group_colors[group->getId()] = Color{.r = 255, .g = 0, .b = 0, .a = 255};

  TileVisibility vis;
  vis.cluster_view = true;

  auto png = tile_gen_->generateTile("_clusters",
                                     0,
                                     0,
                                     0,
                                     vis,
                                     /*highlight_rects=*/{},
                                     /*highlight_polys=*/{},
                                     /*colored_rects=*/{},
                                     /*flight_lines=*/{},
                                     /*module_colors=*/nullptr,
                                     &group_colors);
  unsigned w = 0;
  unsigned h = 0;
  auto pixels = decodePng(png, w, h);
  ASSERT_EQ(w, 256u);

  bool found_red = false;
  for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
    if (pixels[i] == 255 && pixels[i + 1] == 0 && pixels[i + 2] == 0
        && pixels[i + 3] > 0) {
      found_red = true;
      break;
    }
  }
  EXPECT_TRUE(found_red) << "instance was not painted in its cluster color";
}

// Only the clusters named in the color map are painted — what lets the Clusters
// panel isolate one by narrowing the map to its subtree.
TEST_F(TileGeneratorTest, ClustersLayerPaintsOnlyTheGroupsInTheColorMap)
{
  odb::dbInst* red_inst = placeInst("BUF_X16", "buf1", 10000, 10000);
  odb::dbInst* other_inst = placeInst("BUF_X16", "buf2", 30000, 10000);
  odb::dbGroup* red_group = odb::dbGroup::create(block_, "cluster_1");
  red_group->setType(odb::dbGroupType::VISUAL_DEBUG);
  red_group->addInst(red_inst);
  odb::dbGroup* other_group = odb::dbGroup::create(block_, "cluster_2");
  other_group->setType(odb::dbGroupType::VISUAL_DEBUG);
  other_group->addInst(other_inst);
  makeTileGen();

  // Only cluster_1 is in the map — cluster_2 is the "isolated away" one.
  std::map<uint32_t, Color> group_colors;
  group_colors[red_group->getId()] = Color{.r = 255, .g = 0, .b = 0, .a = 255};

  TileVisibility vis;
  vis.cluster_view = true;

  auto png = tile_gen_->generateTile("_clusters",
                                     0,
                                     0,
                                     0,
                                     vis,
                                     /*highlight_rects=*/{},
                                     /*highlight_polys=*/{},
                                     /*colored_rects=*/{},
                                     /*flight_lines=*/{},
                                     /*module_colors=*/nullptr,
                                     &group_colors);
  unsigned w = 0;
  unsigned h = 0;
  auto pixels = decodePng(png, w, h);
  ASSERT_EQ(w, 256u);

  // Every painted pixel is cluster_1's red: nothing was drawn for the cluster
  // left out of the map.
  size_t painted = 0;
  for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
    if (pixels[i + 3] == 0) {
      continue;
    }
    ++painted;
    EXPECT_EQ(pixels[i], 255);
    EXPECT_EQ(pixels[i + 1], 0);
    EXPECT_EQ(pixels[i + 2], 0);
  }
  EXPECT_GT(painted, 0u) << "the cluster in the map was not painted at all";
}

// The overlay is switched by its visibility flag, not by mounting/unmounting
// the layer: with colors in hand but the flag off, the tile must come out
// empty.
TEST_F(TileGeneratorTest, ColorOverlaysAreGatedOnTheirVisibilityFlag)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 10000, 10000);
  odb::dbGroup* group = odb::dbGroup::create(block_, "cluster_1");
  group->setType(odb::dbGroupType::VISUAL_DEBUG);
  group->addInst(inst);
  makeTileGen();

  std::map<uint32_t, Color> group_colors;
  group_colors[group->getId()] = Color{.r = 255, .g = 0, .b = 0, .a = 255};
  std::map<uint32_t, Color> module_colors;
  odb::dbModule* module = inst->getModule();
  ASSERT_NE(module, nullptr);
  module_colors[module->getId()] = Color{.r = 0, .g = 0, .b = 255, .a = 255};

  const auto render = [&](const char* layer, const TileVisibility& vis) {
    auto png = tile_gen_->generateTile(layer,
                                       0,
                                       0,
                                       0,
                                       vis,
                                       /*highlight_rects=*/{},
                                       /*highlight_polys=*/{},
                                       /*colored_rects=*/{},
                                       /*flight_lines=*/{},
                                       &module_colors,
                                       &group_colors);
    unsigned w = 0;
    unsigned h = 0;
    return decodePng(png, w, h);
  };

  // Flags off (the default): both overlays draw nothing.
  EXPECT_FALSE(hasNonTransparentPixel(render("_clusters", {})));
  EXPECT_FALSE(hasNonTransparentPixel(render("_modules", {})));

  TileVisibility clusters_on;
  clusters_on.cluster_view = true;
  EXPECT_TRUE(hasNonTransparentPixel(render("_clusters", clusters_on)));
  // One flag must not switch on the other overlay.
  EXPECT_FALSE(hasNonTransparentPixel(render("_modules", clusters_on)));

  TileVisibility modules_on;
  modules_on.module_view = true;
  EXPECT_TRUE(hasNonTransparentPixel(render("_modules", modules_on)));
  EXPECT_FALSE(hasNonTransparentPixel(render("_clusters", modules_on)));
}

// Hiding a cell type in Display Controls hides its color as well: the overlay
// fills the instance itself, so a colored cell the user switched off would
// otherwise stay on screen with nothing under it.  Qt has the same behavior —
// drawModuleView() iterates the list already filtered by isInstanceVisible().
TEST_F(TileGeneratorTest, ColorOverlaysSkipHiddenInstances)
{
  odb::dbInst* inst = placeInst("BUF_X16", "buf1", 10000, 10000);
  odb::dbGroup* group = odb::dbGroup::create(block_, "cluster_1");
  group->setType(odb::dbGroupType::VISUAL_DEBUG);
  group->addInst(inst);
  makeTileGen();

  std::map<uint32_t, Color> group_colors;
  group_colors[group->getId()] = Color{.r = 255, .g = 0, .b = 0, .a = 255};
  std::map<uint32_t, Color> module_colors;
  odb::dbModule* module = inst->getModule();
  ASSERT_NE(module, nullptr);
  module_colors[module->getId()] = Color{.r = 0, .g = 0, .b = 255, .a = 255};

  const auto render = [&](const char* layer, const TileVisibility& vis) {
    auto png = tile_gen_->generateTile(layer,
                                       0,
                                       0,
                                       0,
                                       vis,
                                       /*highlight_rects=*/{},
                                       /*highlight_polys=*/{},
                                       /*colored_rects=*/{},
                                       /*flight_lines=*/{},
                                       &module_colors,
                                       &group_colors);
    unsigned w = 0;
    unsigned h = 0;
    return decodePng(png, w, h);
  };

  TileVisibility vis;
  vis.cluster_view = true;
  vis.module_view = true;
  ASSERT_TRUE(hasNonTransparentPixel(render("_clusters", vis)));
  ASSERT_TRUE(hasNonTransparentPixel(render("_modules", vis)));

  // buf1 is a stdcell: unticking Std Cells must empty both overlays.
  vis.stdcells = false;
  EXPECT_FALSE(hasNonTransparentPixel(render("_clusters", vis)))
      << "a hidden instance was still painted in its group color";
  EXPECT_FALSE(hasNonTransparentPixel(render("_modules", vis)))
      << "a hidden instance was still painted in its module color";

  // Per category, not "any flag off blanks the tile": another cell type's flag
  // leaves the stdcell painted.
  TileVisibility macros_off;
  macros_off.cluster_view = true;
  macros_off.macros = false;
  EXPECT_TRUE(hasNonTransparentPixel(render("_clusters", macros_off)));
}

// The map the tile path falls back to when a session has never sent one.
// Walking the hierarchy per tile would be absurd, so it is computed once and
// held until the design moves -- the same contract as the other design-derived
// overlay caches.
TEST_F(TileGeneratorTest, DefaultOwnerColorsAreCachedUntilTheDesignChanges)
{
  placeInst("BUF_X16", "buf1", 10000, 10000);
  odb::dbGroup* group = odb::dbGroup::create(block_, "cluster_1");
  group->setType(odb::dbGroupType::VISUAL_DEBUG);
  group->addInst(block_->findInst("buf1"));
  makeTileGen();

  const auto first = tile_gen_->defaultGroupColors();
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->count(group->getId()), 1u)
      << "the group the panel would color must be in the default map";
  EXPECT_EQ(tile_gen_->defaultGroupColors(), first)
      << "a second call must not rebuild the map";

  tile_gen_->eagerInit();
  EXPECT_NE(tile_gen_->defaultGroupColors(), first)
      << "a design reload must drop it";
}

// A group created after the map was first built has to reach it.  ODB fires no
// callback for a group edit unless dbGroup does (see dbBlockCallBackObj), and
// without one the cache would hand back a palette that does not mention the new
// cluster -- the overlay would leave it unpainted until a reload.
//
// Every instance is placed BEFORE the first read: placing one bumps
// Search::revision() through inDbInstPlacementStatusBefore, which would drop
// the cache for the wrong reason and hide the bug.
TEST_F(TileGeneratorTest, DefaultGroupColorsFollowAGroupCreatedLater)
{
  placeInst("BUF_X16", "buf1", 10000, 10000);
  placeInst("BUF_X16", "buf2", 30000, 30000);
  odb::dbGroup* first_group = odb::dbGroup::create(block_, "cluster_1");
  first_group->setType(odb::dbGroupType::VISUAL_DEBUG);
  first_group->addInst(block_->findInst("buf1"));
  makeTileGen();

  const auto before = tile_gen_->defaultGroupColors();
  ASSERT_NE(before, nullptr);
  ASSERT_EQ(before->count(first_group->getId()), 1u);

  odb::dbGroup* late = odb::dbGroup::create(block_, "cluster_2");
  late->setType(odb::dbGroupType::VISUAL_DEBUG);
  late->addInst(block_->findInst("buf2"));

  const auto after = tile_gen_->defaultGroupColors();
  ASSERT_NE(after, nullptr);
  EXPECT_NE(after, before) << "the group edit did not drop the cached map";
  EXPECT_EQ(after->count(late->getId()), 1u)
      << "the group created after the first build is missing from the map";
}

// The same for the module overlay: a module created after the first read has to
// reach the map.  Search overrides inDbInstDestroy and inDbPostMoveInst but not
// the module callbacks, so nothing told it the hierarchy grew.
TEST_F(TileGeneratorTest, DefaultModuleColorsFollowAModuleCreatedLater)
{
  placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();

  const auto before = tile_gen_->defaultModuleColors();
  ASSERT_NE(before, nullptr);

  odb::dbModule* late = odb::dbModule::create(block_, "late_module");
  ASSERT_NE(late, nullptr);

  EXPECT_NE(tile_gen_->defaultModuleColors(), before)
      << "the module edit did not drop the cached map";
}

// A group edit has to reach the clients, but `rtl_macro_placer
// -keep_clustering_data` adds every instance to a cluster one call at a time --
// 158k of them on ariane133.  Announcing each would clear the tile cache and
// broadcast that many times, so the latch (Search::overlay_owners_init) lets
// only the first edit after a palette was built through.
TEST_F(TileGeneratorTest, ABatchOfGroupEditsNotifiesOnce)
{
  for (int i = 0; i < 8; ++i) {
    placeInst("BUF_X16", ("buf" + std::to_string(i)).c_str(), 10000 * i, 10000);
  }
  odb::dbGroup* group = odb::dbGroup::create(block_, "cluster_1");
  group->setType(odb::dbGroupType::VISUAL_DEBUG);
  makeTileGen();

  // The overlay has to have been drawn for the edit to be worth announcing,
  // the same valid→invalid transition the instance index relies on.
  TileVisibility vis;
  vis.cluster_view = true;
  const auto colors = tile_gen_->defaultGroupColors();
  ASSERT_NE(colors, nullptr);
  tile_gen_->generateTile("_clusters",
                          0,
                          0,
                          0,
                          vis,
                          /*highlight_rects=*/{},
                          /*highlight_polys=*/{},
                          /*colored_rects=*/{},
                          /*flight_lines=*/{},
                          /*module_colors=*/nullptr,
                          colors.get());

  int refresh_calls = 0;
  tile_gen_->setDesignChangedCallback([&refresh_calls] { ++refresh_calls; });

  for (int i = 0; i < 8; ++i) {
    group->addInst(block_->findInst(("buf" + std::to_string(i)).c_str()));
  }

  EXPECT_EQ(refresh_calls, 1) << "a batch of group edits announced itself "
                              << refresh_calls << " times instead of once";
  // Every one of them still moved the revision, so the next read rebuilds.
  EXPECT_NE(tile_gen_->defaultGroupColors(), nullptr);
}

// Enabling the overlay before the Clusters/Hierarchy panel has pushed a color
// map must leave the tile empty.  Falling through to the generic instance
// drawing would stack a second copy of the instances layer over the design.
TEST_F(TileGeneratorTest, ColorOverlayLayersRenderEmptyWithoutColors)
{
  placeInst("BUF_X16", "buf1", 10000, 10000);
  makeTileGen();

  TileVisibility vis;
  vis.cluster_view = true;
  vis.module_view = true;
  for (const char* layer : {"_clusters", "_modules"}) {
    auto png = tile_gen_->generateTile(layer, 0, 0, 0, vis);
    unsigned w = 0;
    unsigned h = 0;
    auto pixels = decodePng(png, w, h);
    EXPECT_FALSE(hasNonTransparentPixel(pixels))
        << layer << " drew something without a color map";
  }
}

// An instance outside every colored group must stay transparent, otherwise the
// overlay would claim a cluster membership the database does not have.
TEST_F(TileGeneratorTest, ClustersLayerSkipsUngroupedInstances)
{
  placeInst("BUF_X16", "buf1", 10000, 10000);
  odb::dbGroup* group = odb::dbGroup::create(block_, "empty_cluster");
  group->setType(odb::dbGroupType::VISUAL_DEBUG);
  makeTileGen();

  std::map<uint32_t, Color> group_colors;
  group_colors[group->getId()] = Color{.r = 255, .g = 0, .b = 0, .a = 255};

  TileVisibility vis;
  vis.cluster_view = true;

  auto png = tile_gen_->generateTile("_clusters",
                                     0,
                                     0,
                                     0,
                                     vis,
                                     /*highlight_rects=*/{},
                                     /*highlight_polys=*/{},
                                     /*colored_rects=*/{},
                                     /*flight_lines=*/{},
                                     /*module_colors=*/nullptr,
                                     &group_colors);
  unsigned w = 0;
  unsigned h = 0;
  auto pixels = decodePng(png, w, h);
  EXPECT_FALSE(hasNonTransparentPixel(pixels));
}

TEST_F(TileGeneratorTest, TileCacheStoresEvictsAndPromotes)
{
  makeTileGen();
  constexpr size_t kCap = 512;  // mirrors TileGenerator::kTileCacheCap
  for (size_t i = 0; i < kCap + 10; ++i) {
    tile_gen_->tileCachePut("k" + std::to_string(i),
                            {
                                static_cast<unsigned char>(i & 0xff),
                                static_cast<unsigned char>((i >> 8) & 0xff),
                            },
                            tile_gen_->searchRevision());
  }
  EXPECT_EQ(tile_gen_->tileCacheSize(), kCap);

  std::vector<unsigned char> out;
  // The 10 oldest keys (k0..k9) were evicted.
  EXPECT_FALSE(tile_gen_->tileCacheGet("k0", out));
  EXPECT_FALSE(tile_gen_->tileCacheGet("k9", out));
  // A recent key still returns its exact bytes.
  ASSERT_TRUE(tile_gen_->tileCacheGet("k" + std::to_string(kCap + 9), out));
  EXPECT_EQ(out.size(), 2u);

  // Promotion (LRU): touch the oldest survivor (k10), then overflow by one.
  // k10 must survive because the touch made it most-recently-used; the next
  // oldest (k11) is evicted instead.
  ASSERT_TRUE(tile_gen_->tileCacheGet("k10", out));
  tile_gen_->tileCachePut("knew", {7}, tile_gen_->searchRevision());
  EXPECT_TRUE(tile_gen_->tileCacheGet("k10", out));
  EXPECT_FALSE(tile_gen_->tileCacheGet("k11", out));

  // Design reload clears the cache.
  tile_gen_->eagerInit();
  EXPECT_EQ(tile_gen_->tileCacheSize(), 0u);
}

// A tile drawn before an edit shows the design as it was, so it is not kept.
TEST_F(TileGeneratorTest, ATileRenderedBeforeAnEditIsNotCached)
{
  makeTileGen();
  const uint64_t rendered_at = tile_gen_->searchRevision();
  placeInst("BUF_X16", "late", 10000, 10000);

  tile_gen_->tileCachePut("before", {1}, rendered_at);
  EXPECT_EQ(tile_gen_->tileCacheSize(), 0u);
  tile_gen_->tileCachePut("after", {1}, tile_gen_->searchRevision());
  EXPECT_EQ(tile_gen_->tileCacheSize(), 1u);
}

// Heat-map value labels must render across tile boundaries.  A bin whose center
// falls on a tile seam previously had its number drawn only in the tile
// containing the center, clipping the digits on the other side (e.g. "29.89"
// showing as ".89").  See issue #10925.
TEST_F(TileGeneratorTest, HeatMapNumbersRenderAcrossTileBoundary)
{
  // Center column [30000,60000] is centered on the vertical seam (x=45000);
  // bottom row [0,30000] sits inside a single tile row (maps to tile y=1).
  ASSERT_NO_FATAL_FAILURE(buildSeamDesign(
      odb::Rect(kSeamDieSide / 3, 0, 2 * kSeamDieSide / 3, kSeamDieSide / 3)));

  const std::set<int> left = seamTextPixels(1, 0, 1, Axis::kColumn);
  const std::set<int> right = seamTextPixels(1, 1, 1, Axis::kColumn);

  // Regression check: the left tile (which does NOT contain the bin center)
  // must still render the leading digits.  Before the fix it drew nothing.
  ASSERT_FALSE(left.empty())
      << "left tile has no number pixels: leading digits were clipped";
  ASSERT_FALSE(right.empty()) << "right tile has no number pixels";

  // The left tile's text hugs its right edge and the right tile's hugs its left
  // edge -- together they form the full label across the seam.
  EXPECT_GE(*left.begin(), kTileSize / 2);
  EXPECT_LT(*right.rbegin(), kTileSize / 2);
}

// Same as above but for the horizontal seam: the fix clips the text box in y
// symmetrically with x, so a bin centered on a horizontal tile boundary must
// render its label in both vertically-adjacent tiles.
TEST_F(TileGeneratorTest, HeatMapNumbersRenderAcrossHorizontalTileBoundary)
{
  // Center row [30000,60000] is centered on the horizontal seam (y=45000);
  // left column [0,30000] sits inside a single tile column (tile x=0).
  ASSERT_NO_FATAL_FAILURE(buildSeamDesign(
      odb::Rect(0, kSeamDieSide / 3, kSeamDieSide / 3, 2 * kSeamDieSide / 3)));

  const std::set<int> top = seamTextPixels(1, 0, 0, Axis::kRow);
  const std::set<int> bottom = seamTextPixels(1, 0, 1, Axis::kRow);

  // Regression check: the bottom tile (whose DBU range excludes the bin center
  // at y=45000) must still render its half of the label.
  ASSERT_FALSE(bottom.empty())
      << "bottom tile has no number pixels: label was clipped at the seam";
  ASSERT_FALSE(top.empty()) << "top tile has no number pixels";

  // The top tile's text hugs its bottom edge and the bottom tile's hugs its top
  // edge -- together they form the full label across the seam.
  EXPECT_GE(*top.begin(), kTileSize / 2);
  EXPECT_LT(*bottom.rbegin(), kTileSize / 2);
}

TEST_F(TileGeneratorTest, InPlaceDesignEditInvalidatesTileCache)
{
  // A geometry edit that happens without a full reload (e.g. an instance moved
  // by placement) must drop the cached PNGs and notify clients — otherwise the
  // web viewer serves stale tiles.  This is maliberty's cache-invalidation
  // note.
  odb::dbInst* inst = placeInst("INV_X1", "i1", 10000, 10000);
  ASSERT_NE(inst, nullptr);
  makeTileGen();

  int refresh_calls = 0;
  tile_gen_->setDesignChangedCallback([&refresh_calls] { ++refresh_calls; });

  // Build the instance R-tree so the edit is a valid→invalid transition:
  // Search::invalidate debounces and only fires once the index exists.
  tile_gen_->generateTile("_instances", 0, 0, 0);

  tile_gen_->tileCachePut("dummy", {1, 2, 3}, tile_gen_->searchRevision());
  ASSERT_GT(tile_gen_->tileCacheSize(), 0u);

  // Move the placed instance: odb fires inDbPostMoveInst → Search::clearInsts →
  // invalidate → TileGenerator::onDesignChanged.
  inst->setLocation(20000, 20000);

  EXPECT_EQ(tile_gen_->tileCacheSize(), 0u)
      << "in-place design edit left stale PNGs in the tile cache";
  EXPECT_GE(refresh_calls, 1)
      << "design edit did not notify clients to re-request tiles";
}

TEST_F(TileGeneratorTest, DieAreaChangeInvalidatesTileCache)
{
  // A die-area resize moves the tile bounds (getBounds), so every cached PNG
  // (keyed by z/x/y) is stale afterwards.  It reaches Search only via
  // inDbBlockSetDieArea, whose setTopChip early-returns on the unchanged chip;
  // Search::notifyModified must still fire so the cache is dropped and clients
  // are told to re-request.  (Instance moves are covered separately; this
  // guards the geometry edits that don't map to a spatial index.)
  placeInst("INV_X1", "i1", 10000, 10000);
  makeTileGen();

  int refresh_calls = 0;
  tile_gen_->setDesignChangedCallback([&refresh_calls] { ++refresh_calls; });

  tile_gen_->tileCachePut("dummy", {1, 2, 3}, tile_gen_->searchRevision());
  ASSERT_GT(tile_gen_->tileCacheSize(), 0u);

  block_->setDieArea(odb::Rect(0, 0, 120000, 120000));

  EXPECT_EQ(tile_gen_->tileCacheSize(), 0u)
      << "die-area change left stale PNGs in the tile cache";
  EXPECT_GE(refresh_calls, 1)
      << "die-area change did not notify clients to re-request tiles";
}

TEST_F(TileGeneratorTest, EagerInitReindexDoesNotSpuriouslyNotify)
{
  // eagerInit() clears the cache itself and drives its own client refresh, so
  // its bulk reindex must NOT fire the design-changed callback again.
  placeInst("INV_X1", "i1", 10000, 10000);
  makeTileGen();
  tile_gen_->generateTile("_instances", 0, 0, 0);  // build the index once

  int refresh_calls = 0;
  tile_gen_->setDesignChangedCallback([&refresh_calls] { ++refresh_calls; });

  // Prove the callback is actually wired: a real design edit fires it.  Without
  // this, the test below could pass simply because the callback was never
  // installed.
  block_->setDieArea(odb::Rect(0, 0, 120000, 120000));
  ASSERT_GE(refresh_calls, 1);

  tile_gen_->tileCachePut("dummy", {1, 2, 3}, tile_gen_->searchRevision());
  refresh_calls = 0;
  tile_gen_->eagerInit();

  EXPECT_EQ(refresh_calls, 0)
      << "eagerInit reindex fired the design-changed callback";
  EXPECT_EQ(tile_gen_->tileCacheSize(), 0u)
      << "eagerInit did not clear the tile cache";
}

//------------------------------------------------------------------------------
// dbuPrecision / dbuToMicronString
//
// Both the inspector's property formatting (ScopedDbuFormat) and the WEB "tile"
// / "select" debug lines print DBU lengths in microns at this precision, so the
// contract is: never print two adjacent DBU as the same string.
//------------------------------------------------------------------------------

// One row per DATABASE MICRONS value a real PDK uses, plus the boundaries.
struct DbuScaleCase
{
  double dbu_per_micron;
  int precision;
  const char* one_dbu;  // 1 DBU rendered in microns
};

// 2000 (Nangate45) and 20000 are the rows that pin ceil() over round(): round()
// would give 3 and 4 here, which collapses 1 DBU onto 2 DBU.  1000 / 10000 /
// 100000 are the exact powers of ten, where a log10 that lands a hair high
// would ceil() to one digit too many.
constexpr DbuScaleCase kDbuScales[] = {
    {.dbu_per_micron = 1.0, .precision = 0, .one_dbu = "1"},
    {.dbu_per_micron = 100.0, .precision = 2, .one_dbu = "0.01"},
    {.dbu_per_micron = 200.0, .precision = 3, .one_dbu = "0.005"},
    // sky130, asap7, ihp-sg13g2
    {.dbu_per_micron = 1000.0, .precision = 3, .one_dbu = "0.001"},
    // Nangate45
    {.dbu_per_micron = 2000.0, .precision = 4, .one_dbu = "0.0005"},
    // not a divisor of 10^4 — nearest grid point
    {.dbu_per_micron = 4000.0, .precision = 4, .one_dbu = "0.0003"},
    {.dbu_per_micron = 10000.0, .precision = 4, .one_dbu = "0.0001"},
    {.dbu_per_micron = 20000.0, .precision = 5, .one_dbu = "0.00005"},
    {.dbu_per_micron = 100000.0, .precision = 5, .one_dbu = "0.00001"},
};

TEST(DbuFormatTest, PrecisionMatchesTheDatabaseScale)
{
  for (const auto& c : kDbuScales) {
    EXPECT_EQ(dbuPrecision(c.dbu_per_micron), c.precision)
        << "dbu_per_micron=" << c.dbu_per_micron;
    EXPECT_EQ(dbuToMicronString(1, c.dbu_per_micron), c.one_dbu)
        << "dbu_per_micron=" << c.dbu_per_micron;
  }
}

// The invariant the precision exists for: adjacent DBU must stay distinct.
// This is what round() breaks at 2000 DBU/um.
TEST(DbuFormatTest, AdjacentDbuNeverCollapseOntoTheSameString)
{
  for (const auto& c : kDbuScales) {
    for (int dbu = 0; dbu < 8; ++dbu) {
      EXPECT_NE(dbuToMicronString(dbu, c.dbu_per_micron),
                dbuToMicronString(dbu + 1, c.dbu_per_micron))
          << "dbu_per_micron=" << c.dbu_per_micron << " dbu=" << dbu;
    }
  }
}

// A power of ten must not pick up a spurious extra digit from log10 rounding.
TEST(DbuFormatTest, PowersOfTenGetExactlyTheirExponent)
{
  double scale = 1.0;
  for (int exponent = 0; exponent <= 9; ++exponent) {
    EXPECT_EQ(dbuPrecision(scale), exponent) << "1e" << exponent;
    scale *= 10.0;
  }
}

// Whole microns and typical coordinates come out without trailing noise.
TEST(DbuFormatTest, WholeAndFractionalMicronsRoundTrip)
{
  EXPECT_EQ(dbuToMicronString(1000, 1000.0), "1");
  EXPECT_EQ(dbuToMicronString(974400, 1000.0), "974.4");
  EXPECT_EQ(dbuToMicronString(-5760, 1000.0), "-5.76");
  EXPECT_EQ(dbuToMicronString(0, 1000.0), "0");
  // 2000 DBU/um: a half-DBU-per-milli scale still prints exactly.
  EXPECT_EQ(dbuToMicronString(2000, 2000.0), "1");
  EXPECT_EQ(dbuToMicronString(1, 2000.0), "0.0005");
  EXPECT_EQ(dbuToMicronString(3, 2000.0), "0.0015");
}

// Before any LEF is read the database reports no scale; callers get raw DBU
// rather than a division by zero.
TEST(DbuFormatTest, NoScaleFallsBackToRawDbu)
{
  EXPECT_EQ(dbuPrecision(0.0), 0);
  EXPECT_EQ(dbuToMicronString(12345, 0.0), "12345");
  EXPECT_EQ(dbuPrecision(-1.0), 0);
  EXPECT_EQ(dbuToMicronString(12345, -1.0), "12345");
}

// A boundary pixel drawn by both neighbors mixes two colors and widens the
// edge, so each edge is one band, one CSS pixel wide, drawn by a single bin.
TEST_F(TileGeneratorTest, HeatMapBinEdgesAreOneBandWide)
{
  // Every bin of the 3x3 grid carries the same value.
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide)));
  // Below 255 a second composite lands on a different colour than the first.
  heatmap_->setColorAlpha(150);

  for (const double dpr : {1.0, 2.0}) {
    SCOPED_TRACE(dpr);
    unsigned width = 0;
    unsigned height = 0;
    const std::vector<unsigned char> rgba = decodePng(
        tile_gen_->generateHeatMapTile(*heatmap_, 0, 0, 0, dpr), width, height);
    ASSERT_TRUE(hasNonTransparentPixel(rgba));

    const std::vector<Rgba> colors = opaqueColorsByCount(rgba);
    ASSERT_EQ(colors.size(), 2u) << "one fill color and one edge color";
    const Rgba& fill = colors[0];
    const Rgba& edge = colors[1];
    EXPECT_EQ(std::vector(edge.begin(), edge.begin() + 3),
              std::vector(fill.begin(), fill.begin() + 3));
    const int fill_a = fill[3];
    const auto over = [fill_a](const int below) {
      return fill_a
             + static_cast<int>(std::lround(below * (255 - fill_a) / 255.0));
    };
    EXPECT_EQ(static_cast<int>(edge[3]), over(over(fill_a)))
        << "the fill composited over itself twice, as Qt strokes both bins "
           "on the line they share";

    // The middle row and the middle column each cross the map's two outer
    // edges and the two boundaries between its bins.
    const int band = static_cast<int>(std::lround(dpr));
    EXPECT_EQ(colorRuns(middleRow(rgba, width, height), edge),
              std::vector<int>(4, band))
        << "middle row";
    EXPECT_EQ(colorRuns(middleColumn(rgba, width, height), edge),
              std::vector<int>(4, band))
        << "middle column";
  }
}

// A bin with no drawn neighbor is outlined on all four sides.
TEST_F(TileGeneratorTest, HeatMapOutlinesABinWithoutNeighbors)
{
  // Only the center bin of the 3x3 grid has a value.
  ASSERT_NO_FATAL_FAILURE(buildSeamDesign(odb::Rect(kSeamDieSide / 3,
                                                    kSeamDieSide / 3,
                                                    2 * kSeamDieSide / 3,
                                                    2 * kSeamDieSide / 3)));
  heatmap_->setColorAlpha(150);

  unsigned width = 0;
  unsigned height = 0;
  const std::vector<unsigned char> rgba = decodePng(
      tile_gen_->generateHeatMapTile(*heatmap_, 0, 0, 0), width, height);
  const std::vector<Rgba> colors = opaqueColorsByCount(rgba);
  ASSERT_EQ(colors.size(), 2u);
  const Rgba& edge = colors[1];

  const std::vector<int> row = colorRuns(middleRow(rgba, width, height), edge);
  const std::vector<int> column
      = colorRuns(middleColumn(rgba, width, height), edge);
  EXPECT_EQ(row, std::vector<int>({1, 1})) << "left and right sides";
  EXPECT_EQ(column, std::vector<int>({1, 1})) << "top and bottom sides";
}

// A boundary on a tile seam, or less than a pixel past it, is drawn once: the
// bin left of or below it sees its neighbor even though that bin starts
// outside the tile, so it does not close its edge in the tile's last column
// or row.
TEST_F(TileGeneratorTest, HeatMapEdgeNearATileSeamIsDrawnOnce)
{
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide)));
  heatmap_->setColorAlpha(150);
  for (const double dpr : {1.0, 2.0}) {
    // 22.5 um bins make a 2x2 grid whose middle boundaries are the z=1 tile
    // seams; the larger ones move them a fraction of a pixel past the seams,
    // and the smaller one splits a 2 px band between the two tiles.
    for (const double grid_um : {22.47, 22.5, 22.53, 22.56}) {
      heatmap_->setGridSizes(grid_um, grid_um);
      const int tile_px = static_cast<int>(std::lround(256 * dpr));
      // Rows run left to right across the vertical seam; columns run top to
      // bottom across the horizontal one, and tile y = 0 is the upper one.
      for (const bool across_columns : {true, false}) {
        SCOPED_TRACE(
            "dpr " + std::to_string(dpr) + ", grid " + std::to_string(grid_um)
            + (across_columns ? ", vertical seam" : ", horizontal seam"));
        std::vector<Rgba> line;
        Rgba edge{};
        for (const int i : {0, 1}) {
          const int x = across_columns ? i : 0;
          const int y = across_columns ? 0 : i;
          unsigned width = 0;
          unsigned height = 0;
          const std::vector<unsigned char> rgba = decodePng(
              tile_gen_->generateHeatMapTile(*heatmap_, 1, x, y, dpr, tile_px),
              width,
              height);
          const std::vector<Rgba> colors = opaqueColorsByCount(rgba);
          ASSERT_EQ(colors.size(), 2u);
          edge = colors[1];
          const std::vector<Rgba> half
              = across_columns ? middleRow(rgba, width, height)
                               : middleColumn(rgba, width, height);
          line.insert(line.end(), half.begin(), half.end());
        }
        // The map's two outer edges and the boundary near the seam.
        const int band = static_cast<int>(std::lround(dpr));
        EXPECT_EQ(colorRuns(line, edge), std::vector<int>(3, band));
      }
    }
  }
}

// A bin too narrow for edge bands draws none of its own, so the bin next to it
// closes the boundary they share.
TEST_F(TileGeneratorTest, HeatMapClosesAnEdgeAgainstASliverBin)
{
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide)));
  heatmap_->setColorAlpha(150);
  // Two 44600 DBU bins per axis leave a sliver at the die's high edges.
  heatmap_->setGridSizes(22.3, 22.3);
  constexpr int kTilePx = 256;
  const double sliver_px = (kSeamDieSide - 2 * 44600) * double{kTilePx}
                           / tile_gen_->getBounds().maxDXDY();
  ASSERT_LT(sliver_px, 4.0) << "the sliver must be narrower than four bands";

  unsigned width = 0;
  unsigned height = 0;
  const std::vector<unsigned char> rgba = decodePng(
      tile_gen_->generateHeatMapTile(*heatmap_, 0, 0, 0, /*dpr=*/1.0, kTilePx),
      width,
      height);
  const std::vector<Rgba> colors = opaqueColorsByCount(rgba);
  ASSERT_EQ(colors.size(), 2u);
  const std::vector<Rgba> row = middleRow(rgba, width, height);
  // The outer edge, the boundary between the full bins, and the one the
  // second bin closes against the sliver.
  EXPECT_EQ(colorRuns(row, colors[1]), std::vector<int>({1, 1, 1}));
  // The sliver after that last edge stays a fill.
  const auto last_edge = std::ranges::find(std::views::reverse(row), colors[1]);
  ASSERT_NE(last_edge, row.rbegin());
  EXPECT_EQ(*std::prev(last_edge), colors[0]);
}

// Bins too narrow for an edge band stay a plain fill, so a dense map does not
// turn into a lattice of edges.  Between three and four bands wide, a uniform
// grid's bins round to alternating pixel spans, and none of them may get one.
TEST_F(TileGeneratorTest, HeatMapDrawsNoEdgesOnSmallBins)
{
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide)));
  heatmap_->setColorAlpha(150);
  constexpr int kCssTilePx = 128;
  const double max_dxdy = tile_gen_->getBounds().maxDXDY();
  const int dbu_per_micron = block_->getDbUnitsPerMicron();
  // 1 um, and 3.75 CSS px, whose spans round to 3 or 4 px (7 or 8 at dpr 2).
  const double uneven_grid_um = 3.75 * max_dxdy / kCssTilePx / dbu_per_micron;
  ASSERT_GT(uneven_grid_um, heatmap_->getGridSizeMinimumValue());
  for (const double grid_um : {1.0, uneven_grid_um}) {
    heatmap_->setGridSizes(grid_um, grid_um);
    const int bin_dbu = static_cast<int>(grid_um * dbu_per_micron);
    for (const double dpr : {1.0, 2.0}) {
      SCOPED_TRACE("grid " + std::to_string(grid_um) + ", dpr "
                   + std::to_string(dpr));
      const int tile_px = static_cast<int>(std::lround(kCssTilePx * dpr));
      const int band = static_cast<int>(std::lround(dpr));
      const double bin_px = bin_dbu * static_cast<double>(tile_px) / max_dxdy;
      ASSERT_LT(bin_px, 4.0 * band)
          << "the bins must be narrower than four bands";

      unsigned width = 0;
      unsigned height = 0;
      const std::vector<unsigned char> rgba = decodePng(
          tile_gen_->generateHeatMapTile(*heatmap_, 0, 0, 0, dpr, tile_px),
          width,
          height);
      ASSERT_TRUE(hasNonTransparentPixel(rgba));
      EXPECT_EQ(opaqueColorsByCount(rgba).size(), 1u);
    }
  }
}

// A layer with nothing in the tile encodes to bytes that depend only on the
// tile's size, so every such tile is the same image and is served from one
// shared encoding.  Checked through two different empty layers: a cache keyed
// on anything but the size would hand back different bytes for them.
TEST_F(TileGeneratorTest, EmptyTilesShareOneTransparentEncoding)
{
  makeTileGen();

  const std::vector<unsigned char> metal1
      = tile_gen_->generateTile("metal1", 0, 0, 0);
  const std::vector<unsigned char> metal2
      = tile_gen_->generateTile("metal2", 0, 0, 0);
  EXPECT_EQ(metal1, metal2);

  unsigned width = 0;
  unsigned height = 0;
  const std::vector<unsigned char> rgba = decodePng(metal1, width, height);
  EXPECT_EQ(width, static_cast<unsigned>(kTileSize));
  EXPECT_EQ(height, static_cast<unsigned>(kTileSize));
  EXPECT_FALSE(hasNonTransparentPixel(rgba));
}

// Tiles are encoded from a palette when they hold few enough colours, which has
// to reproduce them exactly — a shifted or quantized colour would put the web
// viewer's layers out of step with the Qt GUI's.  The drawn pixels here must be
// the layer's own colour, unchanged.
TEST_F(TileGeneratorTest, IndexedEncodingPreservesTheLayerColour)
{
  placeInst("BUF_X16", "buf", 0, 0);
  makeTileGen();
  fitDieToContent();

  odb::dbTechLayer* metal1 = getDb()->getTech()->findLayer("metal1");
  ASSERT_NE(metal1, nullptr);
  const auto& colors = tile_gen_->getLayerColorMap(getDb()->getTech());
  const auto entry = colors.find(metal1);
  ASSERT_NE(entry, colors.end());
  const Color expected = entry->second;

  unsigned width = 0;
  unsigned height = 0;
  const std::vector<unsigned char> rgba
      = decodePng(tile_gen_->generateTile("metal1", 0, 0, 0), width, height);
  ASSERT_TRUE(hasNonTransparentPixel(rgba));

  std::set<std::array<unsigned char, 4>> colors_seen;
  for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
    if (rgba[i + 3] != 0) {
      colors_seen.insert({rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]});
    }
  }
  ASSERT_FALSE(colors_seen.empty());
  // The tile carries the die outline and the instance's pin shapes too, so
  // only require that the layer's own colour survives the round trip intact:
  // a palette that shifted or quantized it would leave this exact tuple absent.
  const std::array<unsigned char, 4> layer_color{
      expected.r,
      expected.g,
      expected.b,
      expected.a,
  };
  EXPECT_TRUE(colors_seen.contains(layer_color))
      << "the layer colour must reach the client unchanged";
}

// Off-grid coordinates are an empty tile, not an empty result.  Returning no
// bytes put a zero-length body behind a PNG frame on the wire, which a client
// can only fail to decode; every tile entry point owes its caller a decodable
// image for "nothing here".
TEST_F(TileGeneratorTest, OffGridHeatMapTileIsStillADecodablePng)
{
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(30000, 30000, 60000, 60000)));

  struct Coord
  {
    int z, x, y;
  };
  for (const Coord& c : {
           Coord{.z = 0, .x = -1, .y = 0},
           Coord{.z = 0, .x = 3, .y = 7},
           Coord{.z = 2, .x = 9999, .y = 0},
       }) {
    const std::vector<unsigned char> png
        = tile_gen_->generateHeatMapTile(*heatmap_, c.z, c.x, c.y);
    ASSERT_FALSE(png.empty()) << "z/x/y=" << c.z << "/" << c.x << "/" << c.y;

    unsigned width = 0;
    unsigned height = 0;
    const std::vector<unsigned char> rgba = decodePng(png, width, height);
    EXPECT_EQ(width, static_cast<unsigned>(kTileSize));
    EXPECT_EQ(height, static_cast<unsigned>(kTileSize));
    EXPECT_FALSE(hasNonTransparentPixel(rgba));
  }
}

// isBlankTilePng() has to recognize a blank image at whatever size the caller
// rendered it, not just at the tile size.  The static report leans on that: it
// filters blank layer tiles and blank timing-path overlays through the same
// call, and the overlays are rendered at twice the tile size.  The byte
// threshold this replaced was derived for a 256 px tile (a transparent one is
// exactly 102 bytes) and could not see a blank 512 px overlay, which is 125.
TEST_F(TileGeneratorTest, BlankIsRecognizedAtEveryRenderedSize)
{
  // Nothing placed, so metal1 has no geometry to draw; the die outline still
  // puts content on _instances.
  makeTileGen();

  // 1 and 2 give 256 px and 512 px -- the tile size the report filters at and
  // the overlay size it filters at, whose blank encodings are 102 and 125
  // bytes.  A single threshold cannot separate content from blank across both.
  for (const double dpr : {1.0, 2.0}) {
    const std::vector<unsigned char> blank
        = tile_gen_->generateTile("metal1",
                                  0,
                                  0,
                                  0,
                                  TileVisibility(),
                                  {},
                                  {},
                                  {},
                                  {},
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  dpr);
    ASSERT_FALSE(blank.empty()) << "dpr=" << dpr;
    unsigned width = 0;
    unsigned height = 0;
    const std::vector<unsigned char> rgba = decodePng(blank, width, height);
    ASSERT_FALSE(hasNonTransparentPixel(rgba)) << "dpr=" << dpr;
    EXPECT_TRUE(TileGenerator::isBlankTilePng(blank))
        << "a blank " << width << " px image must read as blank";

    const std::vector<unsigned char> drawn
        = tile_gen_->generateTile("_instances",
                                  0,
                                  0,
                                  0,
                                  TileVisibility(),
                                  {},
                                  {},
                                  {},
                                  {},
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  dpr);
    ASSERT_FALSE(drawn.empty()) << "dpr=" << dpr;
    EXPECT_FALSE(TileGenerator::isBlankTilePng(drawn))
        << "a " << width << " px image with the die outline on it is not blank";
  }

  // An encode that failed carries no bytes; that is not a blank image, and a
  // caller that treated it as one would swallow the failure.
  EXPECT_FALSE(TileGenerator::isBlankTilePng({}));
}

// A heat-map bin is converted to pixels whole, not clipped to the tile first --
// that is what keeps the bin lattice identical in every tile the bin crosses.
// So the bin's far edge in tile pixels grows with zoom without bound, and deep
// enough it passes what an int holds.  Casting that is undefined, and what it
// did in practice was wrap to a negative span and drop the bin: the map went
// blank exactly where it was most magnified.
TEST_F(TileGeneratorTest, DeepZoomKeepsABinLargerThanTheIntPixelRange)
{
  // Every bin populated, so whichever one the tile lands in is drawn.
  ASSERT_NO_FATAL_FAILURE(
      buildSeamDesign(odb::Rect(0, 0, kSeamDieSide, kSeamDieSide)));

  constexpr int kZoom = 27;
  const double num_tiles = std::pow(2, kZoom);
  const odb::Rect bounds = tile_gen_->getBounds();
  const double tile_dbu = bounds.maxDXDY() / num_tiles;

  // The tile over the die centre, which is interior to the bin grid -- the
  // corner tiles at this zoom sit in the pin-label margin, outside every bin.
  const int centre = kSeamDieSide / 2;
  const int tx = static_cast<int>((centre - bounds.xMin()) / tile_dbu);
  const int ty_up = static_cast<int>((centre - bounds.yMin()) / tile_dbu);
  const int ty = static_cast<int>(num_tiles) - 1 - ty_up;

  // The die centre is the centre of the middle bin of the 3x3 grid, so each of
  // that bin's edges is half a bin from the tile -- which is the distance the
  // conversion has to survive.  Assert the premise: without it, a zoom that
  // stopped short of the overflow would make this test pass for no reason.
  constexpr double kBinDbu = 30000.0;  // setGridSizes(15, 15) at 2000 dbu/um
  const double edge_px = (kBinDbu / 2) * kTileSize / tile_dbu;
  ASSERT_GT(edge_px, static_cast<double>(std::numeric_limits<int>::max()))
      << "the zoom is not deep enough to exercise the clamp";

  unsigned width = 0;
  unsigned height = 0;
  const std::vector<unsigned char> rgba = decodePng(
      tile_gen_->generateHeatMapTile(*heatmap_, kZoom, tx, ty), width, height);

  // The tile is a speck inside one bin, so the bin covers all of it.
  ASSERT_EQ(rgba.size(), static_cast<size_t>(kTileSize) * kTileSize * 4);
  for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
    ASSERT_NE(rgba[i + 3], 0)
        << "pixel " << i / 4 << " of a tile wholly inside a bin is unpainted";
  }
}

// The scale the tests above model is the one the fixture's tech actually has.
TEST_F(TileGeneratorTest, NangateScaleIsTheOneModelledAbove)
{
  EXPECT_EQ(getDb()->getDbuPerMicron(), 2000u);
  EXPECT_EQ(dbuPrecision(getDb()->getDbuPerMicron()), 4);
}

//------------------------------------------------------------------------------
// Debug-graphics overlay: the two halves of the web::Renderer API.  Qt calls
// drawLayer once per tech layer and drawObjects once after the layers; the web
// used to call only drawObjects, and once per layer tile at that.
//------------------------------------------------------------------------------

// Records which layer each debug-overlay invocation was for.  nullptr stands
// for the layer-independent drawObjects pass.
struct DebugOverlayRecorder
{
  std::vector<std::string> layer_calls;  // one entry per drawLayer pass
  int object_calls = 0;                  // drawObjects passes

  void install()
  {
    TileGenerator::setRendererHooks({
        .draw =
            [this](std::vector<unsigned char>&,
                   const TileFrame&,
                   bool,
                   odb::dbTechLayer* layer) {
              if (layer != nullptr) {
                layer_calls.emplace_back(layer->getName());
              } else {
                ++object_calls;
              }
            },
    });
  }

  static void clear() { TileGenerator::setRendererHooks({}); }
};

TEST_F(TileGeneratorTest, DebugOverlayPassesTheTileTechLayer)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  DebugOverlayRecorder recorder;
  recorder.install();

  TileVisibility vis;
  vis.debug_renderers = true;
  vis.debug_live = true;
  tile_gen_->generateTile("metal1", 0, 0, 0, vis);
  tile_gen_->generateTile("metal3", 0, 0, 0, vis);
  DebugOverlayRecorder::clear();

  // Each layer tile drives Renderer::drawLayer for its OWN layer, so a
  // renderer that draws per layer lands on the right tile.
  EXPECT_EQ(recorder.layer_calls,
            (std::vector<std::string>{"metal1", "metal3"}));
  EXPECT_EQ(recorder.object_calls, 0)
      << "the layer tiles must not carry the drawObjects pass";
}

TEST_F(TileGeneratorTest, DebugOverlayObjectsPassRunsOncePerTile)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  DebugOverlayRecorder recorder;
  recorder.install();

  TileVisibility vis;
  vis.debug_renderers = true;
  vis.debug_live = true;
  // What a client does for one tile: a tile per visible layer, plus one
  // overlay tile.  drawObjects used to run once per layer here.
  for (const char* layer : {"metal1", "metal2", "metal3", "metal4"}) {
    tile_gen_->generateTile(layer, 0, 0, 0, vis);
  }
  tile_gen_->generateOverlayTile(0,
                                 0,
                                 0,
                                 /*highlight_rects=*/{},
                                 /*highlight_polys=*/{},
                                 /*colored_rects=*/{},
                                 /*flight_lines=*/{},
                                 /*route_guide_net_ids=*/nullptr,
                                 /*has_visible_layers=*/false,
                                 /*visible_layers=*/{},
                                 /*dpr=*/1.0,
                                 /*tile_px=*/0,
                                 /*colored_polys=*/{},
                                 /*labels=*/{},
                                 /*debug_renderers=*/true,
                                 /*debug_live=*/true);
  DebugOverlayRecorder::clear();

  EXPECT_EQ(recorder.object_calls, 1)
      << "drawObjects belongs to the overlay tile, not to every layer";
  EXPECT_EQ(recorder.layer_calls.size(), 4u);
}

// The pseudo layers ("_instances", the grid overlays) have no tech layer, so
// they take no part in the per-layer pass -- otherwise a renderer would be
// asked to draw a layer that does not exist.
TEST_F(TileGeneratorTest, DebugOverlaySkipsPseudoLayers)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  DebugOverlayRecorder recorder;
  recorder.install();

  TileVisibility vis;
  vis.debug_renderers = true;
  vis.debug_live = true;
  tile_gen_->generateTile("_instances", 0, 0, 0, vis);
  tile_gen_->generateTile("_mfg_grid", 0, 0, 0, vis);
  DebugOverlayRecorder::clear();

  EXPECT_TRUE(recorder.layer_calls.empty());
  EXPECT_EQ(recorder.object_calls, 0);
}

// An overlay tile with no shapes at all still has to render: while a tool is
// paused mid-run the debug graphics are the only thing on it.
TEST_F(TileGeneratorTest, DebugOverlayDefeatsTheEmptyOverlayShortCircuit)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  DebugOverlayRecorder recorder;
  recorder.install();
  tile_gen_->generateOverlayTile(0,
                                 0,
                                 0,
                                 {},
                                 {},
                                 {},
                                 {},
                                 nullptr,
                                 false,
                                 {},
                                 1.0,
                                 0,
                                 {},
                                 {},
                                 /*debug_renderers=*/true,
                                 /*debug_live=*/true);
  EXPECT_EQ(recorder.object_calls, 1);

  // And with the toggle off the short-circuit still applies.
  recorder.object_calls = 0;
  tile_gen_->generateOverlayTile(0,
                                 0,
                                 0,
                                 {},
                                 {},
                                 {},
                                 {},
                                 nullptr,
                                 false,
                                 {},
                                 1.0,
                                 0,
                                 {},
                                 {},
                                 /*debug_renderers=*/false,
                                 /*debug_live=*/false);
  DebugOverlayRecorder::clear();
  EXPECT_EQ(recorder.object_calls, 0);
}

// WebServer::stop() clears the hooks from the Tcl thread while the io threads
// may still be serving a tile, so installing and calling must be serialized.
// This passes either way without a sanitizer; its job is to give TSan the
// interleaving to catch (configure a build with -DTSAN=ON to check).
TEST_F(TileGeneratorTest, RendererHooksSurviveConcurrentInstallAndCall)
{
  placeInst("BUF_X16", "buf1", 0, 0);
  makeTileGen();

  TileVisibility vis;
  vis.debug_renderers = true;
  vis.debug_live = true;

  constexpr int kIterations = 200;
  std::atomic<bool> stop{false};
  std::atomic<int> draws{0};

  std::thread installer([&] {
    for (int i = 0; i < kIterations && !stop.load(); ++i) {
      TileGenerator::setRendererHooks({
          .draw = [&draws](std::vector<unsigned char>&,
                           const TileFrame&,
                           bool,
                           odb::dbTechLayer*) { ++draws; },
      });
      TileGenerator::setRendererHooks({});
    }
  });

  for (int i = 0; i < kIterations; ++i) {
    tile_gen_->generateTile("metal1", 0, 0, 0, vis);
  }
  stop.store(true);
  installer.join();
  TileGenerator::setRendererHooks({});

  // The count is racy by nature — the point is that neither thread tore the
  // other's std::function out from under it.
  SUCCEED();
}

// ─── Layer extents ──────────────────────────────────────────────────────────
//
// The client skips every layer tile outside its layer's extent, so an extent
// that misses a shape blanks that shape for good -- until the next refresh.
// These pin down that it never does, including for shapes added after the
// extents were first read.

// One extent against one tile, as layer-extents.js tileOverlaps() does it.
static bool extentCoversTile(const boost::json::value& extent,
                             const int z,
                             const int x,
                             const int y)
{
  if (extent.is_null()) {
    return false;
  }
  const boost::json::array& e = extent.as_array();
  const double n = std::pow(2.0, z);
  const double margin = 1.0 / 16 / n;
  const double x0 = x / n - margin;
  const double y0 = y / n - margin;
  const double x1 = (x + 1) / n + margin;
  const double y1 = (y + 1) / n + margin;
  return e[0].to_number<double>() <= x1 && e[2].to_number<double>() >= x0
         && e[1].to_number<double>() <= y1 && e[3].to_number<double>() >= y0;
}

// The client's decision (layer-extents.js mayHaveContent) on the
// serializeLayerExtentsResponse wire form: the layer's ungated extent, or the
// extent of any source whose visibility flag is on.
static bool clientKeepsTile(const boost::json::object& resp,
                            const std::string& layer,
                            const TileVisibility& vis,
                            const int z,
                            const int x,
                            const int y)
{
  if (extentCoversTile(resp.at("layers").at(layer), z, x, y)) {
    return true;
  }
  const std::pair<const char*, bool> flags[] = {
      {"inst_pins", vis.inst_pins},
      {"blockages", vis.blockages},
      {"routing_obstructions", vis.routing_obstructions},
      {"fills", vis.fills},
  };
  const boost::json::object& gated = resp.at("gated").as_object();
  for (const auto& [flag, on] : flags) {
    const boost::json::object& layers = gated.at(flag).as_object();
    if (on && layers.contains(layer)
        && extentCoversTile(layers.at(layer), z, x, y)) {
      return true;
    }
  }
  return false;
}

class LayerExtentsTest : public TileGeneratorTest
{
 protected:
  odb::dbTechLayer* layer(const char* name)
  {
    odb::dbTechLayer* l = getDb()->getTech()->findLayer(name);
    EXPECT_NE(l, nullptr) << name;
    return l;
  }

  odb::dbSWire* powerWire()
  {
    odb::dbNet* pwr = odb::dbNet::create(block_, "VDD");
    pwr->setSigType(odb::dbSigType::POWER);
    return odb::dbSWire::create(pwr, odb::dbWireType::ROUTED);
  }

  // Every tile of `layers` at zoom `z` that draws anything under `vis` must be
  // one the client keeps, and at least one tile per layer must draw (or the
  // check says nothing).
  void expectExtentsKeepEveryDrawnTile(const std::vector<std::string>& layers,
                                       const int z,
                                       const TileVisibility& vis = {})
  {
    const boost::json::object resp = serializeLayerExtentsResponse(*tile_gen_);
    ASSERT_TRUE(resp.at("supported").as_bool());
    const int n = static_cast<int>(1u << static_cast<unsigned>(z));
    for (const std::string& name : layers) {
      ASSERT_TRUE(resp.at("layers").as_object().contains(name)) << name;
      int drawn = 0;
      for (int x = 0; x < n; ++x) {
        for (int y = 0; y < n; ++y) {
          const std::vector<unsigned char> png
              = tile_gen_->generateTile(name, z, x, y, vis);
          if (TileGenerator::isBlankTilePng(png)) {
            continue;
          }
          ++drawn;
          EXPECT_TRUE(clientKeepsTile(resp, name, vis, z, x, y))
              << name << " tile " << z << "/" << x << "/" << y
              << " draws, but its extents would have the client skip it";
        }
      }
      EXPECT_GT(drawn, 0) << name << " drew nothing; the check is vacuous";
    }
  }
};

TEST_F(LayerExtentsTest, EmptyLayerHasNoExtent)
{
  odb::dbSBox::create(powerWire(),
                      layer("metal3"),
                      10000,
                      20000,
                      60000,
                      22000,
                      odb::dbWireShapeType::STRIPE);
  makeTileGen();

  const auto extents = tile_gen_->layerExtents();
  ASSERT_TRUE(extents->supported);
  ASSERT_TRUE(extents->layers.contains("metal10"));
  const TileGenerator::LayerExtents::Extent& m10
      = extents->layers.at("metal10");
  EXPECT_FALSE(m10.shapes || m10.inst_pins || m10.blockages
               || m10.routing_obstructions || m10.fills);
  const auto& m3_shapes = extents->layers.at("metal3").shapes;
  ASSERT_TRUE(m3_shapes.has_value());
  EXPECT_EQ(*m3_shapes, odb::Rect(10000, 20000, 60000, 22000));
  // Pseudo layers are not tech layers and are never listed.
  EXPECT_FALSE(extents->layers.contains("_instances"));
}

TEST_F(LayerExtentsTest, InstanceShapesExtendTheirLayers)
{
  // Master pins and obstructions are drawn per instance, so every layer a
  // master has them on reaches wherever the instances are.
  odb::dbInst* inst = placeInst("BUF_X16", "buf", 30000, 40000);
  makeTileGen();

  // Only the master's geometry is on metal1, so the ungated extent stays
  // empty and the instance shows up under the flag that draws it.
  const auto extents = tile_gen_->layerExtents();
  const TileGenerator::LayerExtents::Extent& m1 = extents->layers.at("metal1");
  EXPECT_FALSE(m1.shapes.has_value());
  ASSERT_TRUE(m1.inst_pins.has_value());
  EXPECT_TRUE(m1.inst_pins->contains(inst->getBBox()->getBox()));
}

TEST_F(LayerExtentsTest, SpecialViaEnclosuresExtendTheAdjacentMetals)
{
  // A special via is indexed on its cut layer, but its enclosures are drawn on
  // metal1 and metal2 -- which have no other shapes here.
  odb::dbTechVia* via = getDb()->getTech()->findVia("via1_0");
  ASSERT_NE(via, nullptr);
  odb::dbSWire* swire = powerWire();
  odb::dbSBox::create(
      swire, layer("metal3"), 0, 0, 1000, 1000, odb::dbWireShapeType::STRIPE);
  ASSERT_NE(
      odb::dbSBox::create(swire, via, 500, 500, odb::dbWireShapeType::IOWIRE),
      nullptr);
  fitDieToContent();
  makeTileGen();

  const auto extents = tile_gen_->layerExtents();
  for (const char* name : {"via1", "metal1", "metal2"}) {
    const std::optional<odb::Rect>& shapes = extents->layers.at(name).shapes;
    ASSERT_TRUE(shapes.has_value()) << name;
    EXPECT_TRUE(shapes->intersects(odb::Point(500, 500))) << name;
  }
  expectExtentsKeepEveryDrawnTile({"via1", "metal1", "metal2"}, 2);
}

TEST_F(LayerExtentsTest, ExtentsKeepEveryDrawnTile)
{
  placeInst("BUF_X16", "buf_a", 10000, 10000);
  placeInst("BUF_X16", "buf_b", 70000, 60000);
  odb::dbSWire* swire = powerWire();
  odb::dbSBox::create(swire,
                      layer("metal4"),
                      20000,
                      5000,
                      21000,
                      90000,
                      odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(swire,
                      layer("metal5"),
                      5000,
                      80000,
                      95000,
                      81000,
                      odb::dbWireShapeType::STRIPE);
  makeTileGen();
  tile_gen_->eagerInit();

  expectExtentsKeepEveryDrawnTile({"metal1", "metal4", "metal5"}, 3);
}

TEST_F(LayerExtentsTest, ShapesAddedLaterAreCovered)
{
  placeInst("BUF_X16", "buf", 10000, 10000);
  makeTileGen();
  // Registers Search for db callbacks and builds the indices, as serving does.
  tile_gen_->eagerInit();

  const auto before = tile_gen_->layerExtents();
  EXPECT_FALSE(before->layers.at("metal7").shapes.has_value());
  EXPECT_FALSE(before->layers.at("metal8").shapes.has_value());
  EXPECT_FALSE(before->layers.at("metal9").shapes.has_value());

  // First edit: the indices were valid, so this one fires the refresh push.
  odb::dbSWire* swire = powerWire();
  odb::dbSBox::create(swire,
                      layer("metal7"),
                      60000,
                      60000,
                      90000,
                      62000,
                      odb::dbWireShapeType::STRIPE);
  const auto after_first = tile_gen_->layerExtents();
  const auto& m7_shapes = after_first->layers.at("metal7").shapes;
  ASSERT_TRUE(m7_shapes.has_value());
  EXPECT_EQ(*m7_shapes, odb::Rect(60000, 60000, 90000, 62000));

  // Two more edits with no read between them: the second finds the index
  // already invalid and fires no refresh of its own, but the next fetch must
  // still see both.
  odb::dbSBox::create(swire,
                      layer("metal8"),
                      5000,
                      70000,
                      8000,
                      95000,
                      odb::dbWireShapeType::STRIPE);
  odb::dbSBox::create(swire,
                      layer("metal9"),
                      40000,
                      5000,
                      45000,
                      8000,
                      odb::dbWireShapeType::STRIPE);
  const auto after_batch = tile_gen_->layerExtents();
  EXPECT_TRUE(after_batch->layers.at("metal8").shapes.has_value());
  EXPECT_TRUE(after_batch->layers.at("metal9").shapes.has_value());

  expectExtentsKeepEveryDrawnTile({"metal7", "metal8", "metal9"}, 3);
}

TEST_F(LayerExtentsTest, GatedSourcesCountOnlyWhileTheirFlagIsOn)
{
  // A routing obstruction is metal6's only shape: its tiles draw while
  // routing_obstructions is on and are empty, and skippable, while it is off.
  odb::dbObstruction::create(
      block_, layer("metal6"), 30000, 30000, 50000, 50000);
  // Keeps the bounds off the obstruction, so it is not the whole grid.
  odb::dbSBox::create(powerWire(),
                      layer("metal3"),
                      0,
                      0,
                      100000,
                      1000,
                      odb::dbWireShapeType::STRIPE);
  makeTileGen();

  const auto extents = tile_gen_->layerExtents();
  const TileGenerator::LayerExtents::Extent& m6 = extents->layers.at("metal6");
  EXPECT_FALSE(m6.shapes.has_value());
  ASSERT_TRUE(m6.routing_obstructions.has_value());
  EXPECT_EQ(*m6.routing_obstructions, odb::Rect(30000, 30000, 50000, 50000));

  TileVisibility on;
  expectExtentsKeepEveryDrawnTile({"metal6"}, 3, on);

  TileVisibility off;
  off.routing_obstructions = false;
  const boost::json::object resp = serializeLayerExtentsResponse(*tile_gen_);
  for (int x = 0; x < 8; ++x) {
    for (int y = 0; y < 8; ++y) {
      EXPECT_FALSE(clientKeepsTile(resp, "metal6", off, 3, x, y));
      EXPECT_TRUE(TileGenerator::isBlankTilePng(
          tile_gen_->generateTile("metal6", 3, x, y, off)));
    }
  }
}

TEST_F(LayerExtentsTest, ResponseIsOnTheTileGrid)
{
  odb::dbSBox::create(powerWire(),
                      layer("metal3"),
                      10000,
                      20000,
                      60000,
                      22000,
                      odb::dbWireShapeType::STRIPE);
  makeTileGen();

  const odb::Rect bounds = tile_gen_->getBounds();
  const double side = bounds.maxDXDY();
  const boost::json::object resp = serializeLayerExtentsResponse(*tile_gen_);
  ASSERT_TRUE(resp.at("supported").as_bool());
  const boost::json::object& layers = resp.at("layers").as_object();
  EXPECT_TRUE(layers.at("metal10").is_null());
  for (const char* flag :
       {"inst_pins", "blockages", "routing_obstructions", "fills"}) {
    ASSERT_TRUE(resp.at("gated").as_object().contains(flag)) << flag;
    EXPECT_FALSE(resp.at("gated").at(flag).as_object().contains("metal10"))
        << flag;
  }
  const boost::json::array& e = layers.at("metal3").as_array();
  ASSERT_EQ(e.size(), 4u);
  // x runs right from the grid's left edge; y runs DOWN from its top edge.
  EXPECT_DOUBLE_EQ(e[0].as_double(), (10000 - bounds.xMin()) / side);
  EXPECT_DOUBLE_EQ(e[1].as_double(), 1.0 - (22000 - bounds.yMin()) / side);
  EXPECT_DOUBLE_EQ(e[2].as_double(), (60000 - bounds.xMin()) / side);
  EXPECT_DOUBLE_EQ(e[3].as_double(), 1.0 - (20000 - bounds.yMin()) / side);
}

// `set_debug_level WEB tile_generator 1` dumps each tile to a file named after
// the client's layer.  A "../" in that name must not lead out of the private
// directory the dumps go to under $TMPDIR.  That directory is made once per
// $TMPDIR, so a repeat of this test finds it already there and clears the old
// dump first.
TEST_F(TileGeneratorTest, DebugTileDumpStaysInAPrivateDirectory)
{
  namespace fs = std::filesystem;
  const fs::path tmp = fs::path(::testing::TempDir()) / "tile_dumps";
  const std::string dump = "tile_.._escape_0_0_0.png";
  fs::create_directories(tmp);
  for (const fs::directory_entry& dir : fs::directory_iterator(tmp)) {
    fs::remove(dir.path() / dump);
  }

  // TMPDIR is the whole process's, so it goes back however the test ends; the
  // logger, and so the debug level, is this test's own.
  struct RestoreTmpdir
  {
    std::optional<std::string> value;
    ~RestoreTmpdir()
    {
      if (value.has_value()) {
        setenv("TMPDIR", value->c_str(), /*overwrite=*/1);
      } else {
        unsetenv("TMPDIR");
      }
    }
  };
  const char* const old_tmpdir = std::getenv("TMPDIR");
  const RestoreTmpdir restore{
      old_tmpdir != nullptr ? std::optional<std::string>(old_tmpdir)
                            : std::nullopt,
  };
  setenv("TMPDIR", tmp.c_str(), /*overwrite=*/1);
  getLogger()->setDebugLevel(utl::WEB, "tile_generator", 1);

  makeTileGen();
  tile_gen_->generateTile("../escape", 0, 0, 0, TileVisibility{});

  const std::vector<fs::path> entries{fs::directory_iterator(tmp),
                                      fs::directory_iterator()};
  ASSERT_EQ(entries.size(), 1u);
  const fs::path& dir = entries.front();
  EXPECT_TRUE(dir.filename().string().starts_with("openroad-tiles-")) << dir;
  EXPECT_EQ(fs::status(dir).permissions() & fs::perms::all,
            fs::perms::owner_all);
  EXPECT_TRUE(fs::exists(dir / dump)) << dir;
}

}  // namespace
}  // namespace web

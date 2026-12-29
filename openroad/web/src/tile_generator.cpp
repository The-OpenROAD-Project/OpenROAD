// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "tile_generator.h"

#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): for mkdtemp

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>  // NOLINT(build/c++20)
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "boost/json/array.hpp"
#include "color.h"
#include "db_sta/dbSta.hh"
#include "font_atlas.h"
#include "glyph_cache.h"
#include "group_report.h"
#include "hierarchy_report.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/dbShape.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "request_handler.h"
#include "search.h"
#include "third-party/lodepng/lodepng.h"
#include "timing_report.h"
#include "utl/Logger.h"
#include "utl/ThreadPool.h"
#include "utl/algorithms.h"
#include "web/core.h"
#include "web/heatMap.h"
#include "web_painter.h"

#ifdef HAVE_LIBDEFLATE
#include "libdeflate.h"
#endif

namespace web {

namespace {
// Process-wide renderer bridge installed by WebServer at serve() time.  Both
// halves may be empty, in which case the calls below are no-ops.  This
// indirection keeps web::Gui::get() out of tile_generator.cpp so that libweb.a
// has no undefined references to the full gui/SWIG library — test binaries can
// link libweb without pulling in ord::OpenRoad::openRoad.
TileGenerator::RendererHooks& rendererHooks()
{
  static TileGenerator::RendererHooks hooks;
  return hooks;
}

// Guards both the struct above and the calls through it.  The calls run tool
// code (drt, pdn, psm, gpl) that Qt only ever enters from its single
// RenderThread, while save_image renders tiles on a thread pool; and
// WebServer::stop() clears the hooks from the Tcl thread while the io threads
// may still be serving a tile, so a reader must hold this across the whole
// call, not just around it.
std::mutex& rendererHooksMutex()
{
  static std::mutex mutex;
  return mutex;
}
}  // namespace

int dbuPrecision(const double dbu_per_micron)
{
  if (dbu_per_micron <= 0) {
    return 0;
  }
  // The epsilon defends against a libm whose log10 returns a hair above an
  // exact integer for a power of ten (3.0000000000000004 for 1000), which would
  // ceil() to one digit too many.  It cannot round the result down: log10 of a
  // non-power-of-ten integer is never that close to an integer from above.
  // std::max guards a sub-unity scale, which dbDatabase cannot currently report
  // (getDbuPerMicron returns uint32_t and 0 is handled above).
  return std::max(
      0, static_cast<int>(std::ceil(std::log10(dbu_per_micron) - 1e-9)));
}

std::string dbuToMicronString(const int dbu, const double dbu_per_micron)
{
  if (dbu_per_micron <= 0) {
    return std::to_string(dbu);
  }
  return utl::to_numeric_string(dbu / dbu_per_micron,
                                dbuPrecision(dbu_per_micron));
}

bool spanFitsInt(const odb::Rect& rect)
{
  constexpr int64_t kMaxSpan = std::numeric_limits<int>::max();
  return int64_t{rect.xMax()} - rect.xMin() <= kMaxSpan
         && int64_t{rect.yMax()} - rect.yMin() <= kMaxSpan;
}

std::string fileSafeName(const std::string_view name)
{
  std::string safe(name);
  for (char& c : safe) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9') || c == '.' || c == '_'
                    || c == '-';
    if (!ok) {
      c = '_';
    }
  }
  return safe;
}

namespace {

// The pixel helpers below move Color as a 4-byte word.
static_assert(sizeof(Color) == 4 && std::is_trivially_copyable_v<Color>);

inline void copyRGBA(unsigned char* dst, const unsigned char* src)
{
  std::memcpy(dst, src, sizeof(uint32_t));
}

inline void copyRGBA(unsigned char* dst, const Color& src)
{
  std::memcpy(dst, &src, sizeof(uint32_t));
}

bool anyNonZero(std::span<const unsigned char> data)
{
  // OR-reduce 64-byte (cache-line) blocks eight u64 at a time; the compiler
  // vectorizes this where it can.
  while (data.size() >= 64) {
    std::array<uint64_t, 8> chunk;
    std::memcpy(chunk.data(), data.data(), 64);
    if ((chunk[0] | chunk[1] | chunk[2] | chunk[3] | chunk[4] | chunk[5]
         | chunk[6] | chunk[7])
        != 0) {
      return true;
    }
    data = data.subspan(64);
  }

  // Remaining 0-63 bytes.
  return std::any_of(
      data.begin(), data.end(), [](unsigned char b) { return b != 0; });
}

// The most colours a tile can hold and still be written as an indexed PNG.
constexpr size_t kMaxPaletteColors = 256;

// Largest side an image may have and still be considered for the indexed and
// blank-tile paths.  Both hold a byte per pixel or a whole encoded copy, which
// is cheap at tile sizes and not at save_image sizes -- and a full-design image
// has far more than kMaxPaletteColors anyway, so it would only pay for the
// scan.
constexpr unsigned kMaxIndexedDim = 4096;

// The indexed path packs a pixel's four bytes into one word and unpacks the
// word back through Color, so the two have to be those same four bytes.
static_assert(sizeof(Color) == 4);
static_assert(std::is_trivially_copyable_v<Color>);

// An image reduced to a palette and one byte per pixel.
struct IndexedImage
{
  std::vector<Color> palette;        // distinct colours, in first-seen order
  std::vector<unsigned char> index;  // one palette index per pixel
};

// Reduce `rgba` to `out`, or return false once it passes kMaxPaletteColors.
//
// A 1024-slot open-addressed table keyed by the packed RGBA word.  Tiles hold a
// handful of colours -- a layer draws its own colour at a few alpha levels --
// so the table stays far below half full, probes almost always hit on the first
// try, and nothing allocates beyond the two output vectors.
bool buildIndexedImage(const std::vector<unsigned char>& rgba,
                       const size_t pixels,
                       IndexedImage& out)
{
  constexpr size_t kSlots = 1024;  // power of two, >= 4 * kMaxPaletteColors
  std::array<uint32_t, kSlots> keys{};
  std::array<int, kSlots> slot_index;
  slot_index.fill(-1);

  out.palette.clear();
  // The palette is bounded by kMaxPaletteColors and the growth happens inside
  // the pixel loop, so take the one allocation up front.
  out.palette.reserve(kMaxPaletteColors);
  out.index.resize(pixels);
  for (size_t i = 0; i < pixels; ++i) {
    uint32_t word;
    std::memcpy(&word, &rgba[i * 4], sizeof(word));
    // Knuth multiplicative hash; the low bits of a colour word are a poor
    // bucket on their own (long runs share r, g and b and differ only in a).
    size_t slot = static_cast<size_t>(word * 2654435761u) & (kSlots - 1);
    while (true) {
      if (slot_index[slot] < 0) {
        if (out.palette.size() >= kMaxPaletteColors) {
          return false;
        }
        Color color;
        std::memcpy(&color, &word, sizeof(word));
        keys[slot] = word;
        slot_index[slot] = static_cast<int>(out.palette.size());
        out.palette.push_back(color);
        out.index[i] = static_cast<unsigned char>(slot_index[slot]);
        break;
      }
      if (keys[slot] == word) {
        out.index[i] = static_cast<unsigned char>(slot_index[slot]);
        break;
      }
      slot = (slot + 1) & (kSlots - 1);
    }
  }
  return true;
}

// PNG compression.  Encoding is a large share of the tile server's time, and
// nearly all of it is deflate: lodepng's built-in compressor is portable but
// slow.  When libdeflate is available it compresses instead, through lodepng's
// custom_zlib hook, so the output is still an ordinary PNG.  At level 6 it is
// several times faster than lodepng's compressor and its output is no larger.
#ifdef HAVE_LIBDEFLATE
constexpr int kDeflateLevel = 6;

unsigned deflateWithLibdeflate(unsigned char** out,
                               size_t* outsize,
                               const unsigned char* in,
                               const size_t insize,
                               const LodePNGCompressSettings* /*settings*/)
{
  // A compressor must not be shared between threads, and tiles are encoded in
  // parallel, so each thread keeps its own.
  struct Free
  {
    void operator()(libdeflate_compressor* c) const
    {
      libdeflate_free_compressor(c);
    }
  };
  thread_local std::unique_ptr<libdeflate_compressor, Free> compressor;
  if (!compressor) {
    compressor.reset(libdeflate_alloc_compressor(kDeflateLevel));
  }
  // 83 and 111 are lodepng's "memory allocation failed" and "custom zlib
  // failed" codes, so a failure reads the same as one of its own.
  if (!compressor) {
    return 83;
  }
  const size_t bound = libdeflate_zlib_compress_bound(compressor.get(), insize);
  // lodepng releases the buffer with its default allocator, free().
  *out = static_cast<unsigned char*>(std::malloc(bound));
  if (*out == nullptr) {
    return 83;
  }
  *outsize
      = libdeflate_zlib_compress(compressor.get(), in, insize, *out, bound);
  if (*outsize == 0) {
    std::free(*out);
    *out = nullptr;
    return 111;
  }
  return 0;
}
#endif

// Point `state` at the fastest available compressor.
void useFastDeflate(lodepng::State& state)
{
#ifdef HAVE_LIBDEFLATE
  state.encoder.zlibsettings.custom_zlib = deflateWithLibdeflate;
#else
  (void) state;
#endif
}

// PNG bytes for `indexed`, or empty if lodepng rejects it.
std::vector<unsigned char> encodeIndexedPng(const IndexedImage& indexed,
                                            const unsigned w,
                                            const unsigned h)
{
  lodepng::State state;
  state.info_raw.colortype = LCT_PALETTE;
  state.info_raw.bitdepth = 8;
  state.info_png.color.colortype = LCT_PALETTE;
  state.info_png.color.bitdepth = 8;
  // The palette below is exact, so leave lodepng's own colour profiling off --
  // it would re-scan the pixels to reach the same conclusion.
  state.encoder.auto_convert = 0;
  for (const Color& c : indexed.palette) {
    lodepng_palette_add(&state.info_png.color, c.r, c.g, c.b, c.a);
    lodepng_palette_add(&state.info_raw, c.r, c.g, c.b, c.a);
  }
  useFastDeflate(state);

  std::vector<unsigned char> png;
  if (lodepng::encode(png, indexed.index, w, h, state) != 0) {
    png.clear();
  }
  return png;
}

// The encoding of a fully transparent w x h image, which depends only on its
// dimensions.  Most tiles in a viewport are exactly that: every layer with no
// geometry where the user is looking returns one.  Entries are never erased and
// std::map keeps its nodes put, so the returned pointer stays valid after the
// lock is released.  Null when the size is not worth caching or lodepng
// fails.
std::mutex& blankPngMutex()
{
  static std::mutex mutex;
  return mutex;
}

std::map<std::pair<unsigned, unsigned>, std::vector<unsigned char>>&
blankPngCache()
{
  static std::map<std::pair<unsigned, unsigned>, std::vector<unsigned char>>
      cache;
  return cache;
}

const std::vector<unsigned char>* blankPng(const unsigned w, const unsigned h)
{
  if (w > kMaxIndexedDim || h > kMaxIndexedDim) {
    return nullptr;
  }
  const std::lock_guard<std::mutex> lock(blankPngMutex());
  auto& cache = blankPngCache();
  const std::pair<unsigned, unsigned> key{w, h};
  auto it = cache.find(key);
  if (it == cache.end()) {
    const std::vector<unsigned char> blank(static_cast<size_t>(w) * h * 4, 0);
    std::vector<unsigned char> png;
    lodepng::State state;
    useFastDeflate(state);
    if (lodepng::encode(png, blank, w, h, state) != 0) {
      return nullptr;
    }
    it = cache.emplace(key, std::move(png)).first;
  }
  return &it->second;
}

// True when `png` is one of the blank encodings handed out above.
//
// An exact test, not a heuristic: encodeImagePng() returns the one shared
// buffer for every fully transparent tile of a given size, so equality with a
// cached blank means the renderer drew nothing.  The cache holds one entry per
// tile size in play — a handful — so the scan is shorter than a size lookup
// would be, and it spares the caller having to know the tile's dimensions.
bool isBlankPng(const std::vector<unsigned char>& png)
{
  if (png.empty()) {
    return false;
  }
  const std::lock_guard<std::mutex> lock(blankPngMutex());
  for (const auto& [size, blank] : blankPngCache()) {
    if (png == blank) {
      return true;
    }
  }
  return false;
}

// Encode an RGBA image as PNG, picking the cheapest representation that
// reproduces it exactly.
//
// Filtering and deflate dominate the encode, and both scale with the bytes fed
// to them, so the win is in handing lodepng one byte per pixel instead of four.
// Tiles nearly always allow it: a layer with nothing in view is a single
// transparent colour, and a layer with something is its own colour at a few
// alpha levels.  Richer images -- heat maps, dense pin labels, save_image
// output -- fall through to RGBA, having paid only for a scan that stops at the
// 257th colour.
//
// `error`, when given, receives the lodepng code behind an empty result so the
// caller can report why the encode failed rather than only that it did.
std::vector<unsigned char> encodeImagePng(
    const std::vector<unsigned char>& rgba,
    const unsigned w,
    const unsigned h,
    unsigned* error = nullptr)
{
  if (error != nullptr) {
    *error = 0;
  }
  const size_t pixels = static_cast<size_t>(w) * h;
  const bool well_formed = pixels != 0 && rgba.size() == pixels * 4;

  if (well_formed && w <= kMaxIndexedDim && h <= kMaxIndexedDim) {
    IndexedImage indexed;
    if (buildIndexedImage(rgba, pixels, indexed)) {
      // A single all-zero colour is the blank tile: hand back the shared
      // encoding rather than deflating 256 KB of zeros again.
      if (indexed.palette.size() == 1) {
        const Color only = indexed.palette.front();
        if (only.r == 0 && only.g == 0 && only.b == 0 && only.a == 0) {
          if (const std::vector<unsigned char>* blank = blankPng(w, h)) {
            return *blank;
          }
        }
      }
      std::vector<unsigned char> png = encodeIndexedPng(indexed, w, h);
      if (!png.empty()) {
        return png;
      }
    }
  }

  // Whatever sent us here -- too many colours, an oversized image, a malformed
  // buffer, an indexed encode lodepng would not take -- RGBA is the encoding
  // that always applies, so its failure is the one worth reporting.
  std::vector<unsigned char> png;
  lodepng::State state;
  useFastDeflate(state);
  const unsigned rgba_error = lodepng::encode(png, rgba, w, h, state);
  if (rgba_error != 0) {
    png.clear();
    if (error != nullptr) {
      *error = rgba_error;
    }
  }
  return png;
}

// Fast division by 255 with proper rounding: (v + 128 + ((v + 128) >> 8)) >> 8
constexpr int div255(int v)
{
  return (v + 128 + ((v + 128) >> 8)) >> 8;
}

// Alpha-composite src onto dst (Porter-Duff "over") using pure fixed-point
// arithmetic.
inline void compositePixel(unsigned char* dst, const unsigned char* src)
{
  const uint32_t sa = src[3];
  if (sa == 0) {
    return;
  }

  const uint32_t da = dst[3];
  if (sa == 255 || da == 0) {
    copyRGBA(dst, src);
    return;
  }

  // Porter-Duff Over: out_a = sa + da * (255 - sa) / 255
  const uint32_t da_contrib = div255(da * (255 - sa));
  const uint32_t out_a = sa + da_contrib;  // >= sa >= 1, never 0

  // Blend weight: t = src_a / out_a in 16.16 fixed-point (single integer
  // division)
  const uint32_t t_fp = (sa << 16) / out_a;

  auto lerp_ch = [t_fp](uint32_t d, uint32_t s) -> unsigned char {
    int32_t diff = static_cast<int32_t>(s) - static_cast<int32_t>(d);
    // t_fp <= 1.0 so the result lies between d and s: no clamp needed.
    const int32_t res = static_cast<int32_t>(d)
                        + ((diff * static_cast<int32_t>(t_fp) + 0x8000) >> 16);
    return static_cast<unsigned char>(res);
  };

  dst[0] = lerp_ch(dst[0], src[0]);
  dst[1] = lerp_ch(dst[1], src[1]);
  dst[2] = lerp_ch(dst[2], src[2]);
  dst[3] = static_cast<unsigned char>(out_a);
}

inline void compositePixel(unsigned char* dst, const Color& src)
{
  unsigned char src_bytes[4];
  copyRGBA(src_bytes, src);
  compositePixel(dst, src_bytes);
}

// Fills a contiguous row of RGBA pixels with a solid color.
void fillSpan(std::span<unsigned char> dst, const Color& color)
{
  assert(dst.size() % sizeof(uint32_t) == 0);  // whole RGBA pixels only
  uint32_t c = 0;
  std::memcpy(&c, &color, sizeof(uint32_t));

  std::array<uint32_t, 16> block;
  block.fill(c);

  while (dst.size() >= 64) {
    std::memcpy(dst.data(), block.data(), 64);
    dst = dst.subspan(64);
  }

  // Trailing pixels (fewer than 16).
  while (dst.size() >= sizeof(uint32_t)) {
    std::memcpy(dst.data(), &c, sizeof(uint32_t));
    dst = dst.subspan(sizeof(uint32_t));
  }
}

// Coverage rasterization.
//
// Solid rects and small instances are drawn at the output resolution with each
// pixel weighted by the exact area the shape covers, instead of snapping edges
// outward to whole pixels.  Snapping makes a sub-pixel shape 1 or 2 px wide
// depending on where it falls, so a dense array (bumps, vias) near the pixel
// pitch drifts in and out of phase and shows a moiré beat.  Under coverage
// every shape deposits ink in proportion to its area wherever it lands.

// Alpha levels partial coverage is quantized to before encoding, so a tile's
// palette stays at (#colours x (levels - 1) + transparent) and the tile keeps
// the indexed PNG path.
constexpr int kCoverageAlphaLevels = 16;

// Instances narrower than this (buffer px) are drawn as a coverage-filled
// footprint; their outline would otherwise fill them anyway.
constexpr double kCoverageInstancePx = 3.0;

// Size (buffer px) a sub-pixel shape is grown to, about its centre, before its
// coverage is measured, so sub-pixel geometry stays visible.  Growing before
// measuring keeps the ink per shape independent of its position.
constexpr double kCoverageMinPx = 1.0;

// Dots (shapes smaller than kDotBlurPx in both axes: bumps, via cuts) have
// their footprint blurred; see blurredAxisCoverage.
constexpr double kDotBlurPx = 1.5;

// Ink gain for dots.  A shape smaller than kDotGainPx in both axes has its
// per-pixel coverage multiplied by kDotInkGain, capped at full.  Drawing close
// to true area makes resolved bumps look dim next to the snapped rendering
// users are used to; unlike growing the shape further, the gain keeps the
// footprint's size, so dense arrays brighten without merging, and the ink
// still does not depend on where the dot lands.
constexpr double kDotGainPx = 2.0;
constexpr double kDotInkGain = 3.0;

// Pixels drawn beyond each tile edge and cropped before encoding.  A coverage
// footprint reaches up to 1.5 px past its shape (the minimum-size growth plus
// the dot blur), so a shape just outside the tile must still be drawn for the
// tile's edge pixels to receive its ink; without the apron every tile seam
// shows as a darker line.
constexpr int kTileApronPx = 2;

// Record of the coverage writes into the tile being drawn, so that
// quantizeCoverageAlpha touches exactly the pixels coverage produced and snaps
// each against the alpha of the colour that produced it.  Matching a pixel's
// RGB against the colours drawn would not do: a track line reuses its layer's
// RGB at another alpha, and two colours can share an RGB.  A pixel is
// quantized only while it still holds the value its last coverage write left,
// so anything drawn over it later (tracks, text, hatch) keeps its own alpha.
// `generation` marks the entries written for the current tile, which avoids
// clearing the per-pixel arrays for every tile.  thread_local because tiles
// render in parallel.
struct CoverageLog
{
  const unsigned char* base = nullptr;  // buffer being logged; null when off
  size_t pixels = 0;
  uint32_t generation = 0;
  std::vector<uint32_t> written;    // generation that last wrote each pixel
  std::vector<uint32_t> value;      // RGBA the last coverage write left
  std::vector<unsigned char> full;  // alpha of its colour; 0 = mixed origin
  std::vector<uint32_t> touched;    // pixels written in this generation
};
thread_local CoverageLog coverage_log;

inline uint32_t packRGBA(const unsigned char* p)
{
  uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

// Start logging coverage writes into `buf`, the tile's drawing buffer.
void beginCoverageLog(const std::vector<unsigned char>& buf)
{
  CoverageLog& log = coverage_log;
  log.base = buf.data();
  log.pixels = buf.size() / 4;
  if (log.written.size() < log.pixels) {
    log.written.assign(log.pixels, 0);
    log.value.resize(log.pixels);
    log.full.resize(log.pixels);
    log.generation = 0;
  }
  ++log.generation;
  log.touched.clear();
}

void endCoverageLog()
{
  coverage_log.base = nullptr;
}

// Deposit `color` at fractional coverage `cov` (0..1] into one RGBA pixel.
// Same-colour deposits add alpha (saturating at the colour's own alpha), so a
// layer's RGB is never perturbed and its ink stays proportional to area.
inline void depositCoverage(unsigned char* dst,
                            const Color& color,
                            const double cov)
{
  const int add = static_cast<int>(std::lround(color.a * cov));
  if (add <= 0) {
    return;
  }
  const uint32_t before = packRGBA(dst);
  if (dst[3] == 0
      || (dst[0] == color.r && dst[1] == color.g && dst[2] == color.b)) {
    // The cap never lowers the pixel: a same-RGB colour with less alpha
    // must not undo what a stronger one deposited.
    const int cap = std::max<int>(color.a, dst[3]);
    dst[0] = color.r;
    dst[1] = color.g;
    dst[2] = color.b;
    dst[3] = static_cast<unsigned char>(std::min(cap, dst[3] + add));
  } else {
    // A different colour: the pixel keeps the RGB of whichever colour covers
    // more of it and the alphas add.  Compositing the two would mint a new
    // RGB for every (coverage, coverage) pair and push the tile off the
    // palette.
    if (add >= dst[3]) {
      dst[0] = color.r;
      dst[1] = color.g;
      dst[2] = color.b;
    }
    dst[3] = static_cast<unsigned char>(std::min<int>(255, dst[3] + add));
  }

  CoverageLog& log = coverage_log;
  if (log.base == nullptr) {
    return;
  }
  // Compared as integers: dst may point into a different buffer (a rotated
  // chiplet's), where relational pointer comparison is not defined.
  const auto addr = reinterpret_cast<uintptr_t>(dst);
  const auto base = reinterpret_cast<uintptr_t>(log.base);
  if (addr < base || addr >= base + log.pixels * 4) {
    return;
  }
  const size_t idx = (addr - base) / 4;
  const bool ours = dst[0] == color.r && dst[1] == color.g && dst[2] == color.b;
  if (log.written[idx] != log.generation) {
    // First coverage write this tile.  A pixel another path had already drawn
    // is of mixed origin (full = 0): quantizing it would alter that drawing.
    log.written[idx] = log.generation;
    log.touched.push_back(static_cast<uint32_t>(idx));
    log.full[idx] = before == 0 ? color.a : 0;
  } else if (before != log.value[idx]) {
    // Another path drew over the pixel since the last coverage write.
    log.full[idx] = 0;
  } else if (log.full[idx] != 0 && ours) {
    log.full[idx] = std::max(log.full[idx], color.a);
  }
  log.value[idx] = packRGBA(dst);
}

// Per-pixel coverage of [lo, hi) along one axis, convolved with [1,2,1]/4.
// `out[k]` is the value for pixel `first + k`.
//
// The kernel's response is exactly zero at the pixel Nyquist frequency, so an
// array of dots whose pitch is near 2 px -- the regime that aliases into a
// moiré beat -- flattens to its mean ink.  Spreading each dot over 3 px also
// makes coincident dots on stacked layers (a bump's pad on each metal)
// composite the same way at every phase; a dot that landed inside one pixel
// would otherwise show only the top layer's colour, and one that straddled
// pixels a mix.  Blurring each dot's footprint equals blurring the tile's
// alpha (both are linear) but touches only the pixels a dot reaches.
void blurredAxisCoverage(const double lo,
                         const double hi,
                         std::vector<double>& out,
                         int& first)
{
  const int i0 = static_cast<int>(std::floor(lo));
  const int i1 = static_cast<int>(std::ceil(hi));
  const int n = std::max(0, i1 - i0);
  out.assign(n + 2, 0.0);
  for (int k = 0; k < n; ++k) {
    const double c
        = std::min<double>(hi, i0 + k + 1) - std::max<double>(lo, i0 + k);
    out[k] += 0.25 * c;
    out[k + 1] += 0.5 * c;
    out[k + 2] += 0.25 * c;
  }
  first = i0 - 1;
}

// Fill the rect [x0,x1) x [y0,y1), given in fractional buffer pixels with Y
// counting up from the bottom, weighting each pixel by the area covered.
// Callers pass the shape's unclipped bounds: the dot and gain tests and the
// minimum-size growth must see its real size, not the sliver left where it
// crosses the tile edge.  Interior pixels are written like drawFilledRect's
// solid path; only the edge rows/columns carry fractional coverage.
void fillCoverageRect(std::vector<unsigned char>& buf,
                      double x0,
                      double y0,
                      double x1,
                      double y1,
                      const Color& color,
                      const int dim)
{
  const bool dot = x1 - x0 < kDotBlurPx && y1 - y0 < kDotBlurPx;
  const double gain
      = (x1 - x0 < kDotGainPx && y1 - y0 < kDotGainPx) ? kDotInkGain : 1.0;
  auto boosted = [gain](const double c) { return std::min(1.0, c * gain); };
  // Grow a sub-pixel shape about its centre before measuring its coverage, so
  // it deposits the same ink wherever it falls on the pixel grid.
  if (x1 - x0 < kCoverageMinPx) {
    const double c = 0.5 * (x0 + x1);
    x0 = c - 0.5 * kCoverageMinPx;
    x1 = c + 0.5 * kCoverageMinPx;
  }
  if (y1 - y0 < kCoverageMinPx) {
    const double c = 0.5 * (y0 + y1);
    y0 = c - 0.5 * kCoverageMinPx;
    y1 = c + 0.5 * kCoverageMinPx;
  }
  if (dot) {
    // The blurred footprint is the outer product of the two axes' coverage (a
    // box's area coverage is separable).  Clamping to the buffer plus 2 px
    // keeps the values exact for every in-buffer pixel, since the kernel
    // reaches 1 px out.
    thread_local std::vector<double> cx;
    thread_local std::vector<double> cy;
    int fx = 0;
    int fy = 0;
    blurredAxisCoverage(
        std::max(-2.0, x0), std::min<double>(dim + 2, x1), cx, fx);
    blurredAxisCoverage(
        std::max(-2.0, y0), std::min<double>(dim + 2, y1), cy, fy);
    const int ky0 = std::max(0, -fy);
    const int ky1 = std::min<int>(cy.size(), dim - fy);
    const int kx0 = std::max(0, -fx);
    const int kx1 = std::min<int>(cx.size(), dim - fx);
    for (int ky = ky0; ky < ky1; ++ky) {
      if (cy[ky] <= 0.0) {
        continue;
      }
      unsigned char* row
          = &buf[static_cast<size_t>(dim - 1 - (fy + ky)) * dim * 4];
      for (int kx = kx0; kx < kx1; ++kx) {
        const double c = cx[kx] * cy[ky];
        if (c > 0.0) {
          depositCoverage(
              &row[static_cast<size_t>(fx + kx) * 4], color, boosted(c));
        }
      }
    }
    return;
  }
  x0 = std::max(0.0, x0);
  y0 = std::max(0.0, y0);
  x1 = std::min<double>(dim, x1);
  y1 = std::min<double>(dim, y1);
  if (x0 >= x1 || y0 >= y1) {
    return;
  }
  const int ix0 = static_cast<int>(std::floor(x0));
  const int ix1 = std::min(dim, static_cast<int>(std::ceil(x1)));
  const int iy0 = static_cast<int>(std::floor(y0));
  const int iy1 = std::min(dim, static_cast<int>(std::ceil(y1)));
  auto col_cov = [&](const int ix) {
    return std::min<double>(x1, ix + 1) - std::max<double>(x0, ix);
  };
  constexpr double kFull = 0.999;
  for (int iy = iy0; iy < iy1; ++iy) {
    const double cy = std::min<double>(y1, iy + 1) - std::max<double>(y0, iy);
    unsigned char* row = &buf[static_cast<size_t>(dim - 1 - iy) * dim * 4];
    if (cy < kFull) {
      // Top/bottom edge row: every pixel is partial.
      for (int ix = ix0; ix < ix1; ++ix) {
        depositCoverage(&row[ix * 4], color, boosted(col_cov(ix) * cy));
      }
      continue;
    }
    // Only the first and last column can be partial; the run between them is
    // written with the same bytes drawFilledRect would write.
    int lo = ix0;
    int hi = ix1;
    if (lo < hi && col_cov(lo) < kFull) {
      depositCoverage(&row[lo * 4], color, boosted(col_cov(lo)));
      ++lo;
    }
    if (lo < hi && col_cov(hi - 1) < kFull) {
      depositCoverage(&row[(hi - 1) * 4], color, boosted(col_cov(hi - 1)));
      --hi;
    }
    if (hi > lo) {
      fillSpan({&row[lo * 4], static_cast<size_t>(hi - lo) * 4}, color);
    }
  }
}

// Fill `poly` weighting each pixel by the area it covers: four sub-scanlines
// per pixel row, each span with exact fractional ends.  Polygons smaller than
// kDotGainPx in both axes (octagonal bumps, say) are drawn as their bounding
// box through fillCoverageRect so they get the same dot treatment -- growth,
// blur and ink gain -- as rectangular ones.  Fully covered pixels are written
// with `color` as fillPolygon's unblended path does.
void fillCoveragePolygon(std::vector<unsigned char>& buf,
                         const odb::Polygon& poly,
                         const TileFrame& frame,
                         const Color& color,
                         const int dim)
{
  const auto& points = poly.getPoints();
  const int n = static_cast<int>(points.size());
  if (n < 3) {
    return;
  }
  thread_local std::vector<double> px;
  thread_local std::vector<double> py;
  px.resize(n);
  py.resize(n);
  for (int i = 0; i < n; ++i) {
    px[i] = frame.pxX(points[i].x());
    py[i] = frame.pxY(points[i].y());
  }
  const auto [min_x, max_x] = std::ranges::minmax(px);
  const auto [min_y, max_y] = std::ranges::minmax(py);
  if (max_x - min_x < kDotGainPx && max_y - min_y < kDotGainPx) {
    fillCoverageRect(buf, min_x, min_y, max_x, max_y, color, dim);
    return;
  }
  const int iy_min = std::max(0, static_cast<int>(std::floor(min_y)));
  const int iy_max = std::min(dim, static_cast<int>(std::ceil(max_y)));
  const int ix_lo = std::max(0, static_cast<int>(std::floor(min_x)));
  const int ix_hi = std::min(dim, static_cast<int>(std::ceil(max_x)));
  if (iy_min >= iy_max || ix_lo >= ix_hi) {
    return;
  }
  constexpr int kSubRows = 4;
  constexpr double kSubWeight = 1.0 / kSubRows;
  thread_local std::vector<double> acc;
  thread_local std::vector<double> xs;
  acc.assign(ix_hi - ix_lo, 0.0);
  for (int iy = iy_min; iy < iy_max; ++iy) {
    std::fill(acc.begin(), acc.end(), 0.0);
    for (int k = 0; k < kSubRows; ++k) {
      const double scan = iy + (k + 0.5) * kSubWeight;
      xs.clear();
      for (int i = 0, j = n - 1; i < n; j = i++) {
        if ((py[i] <= scan) == (py[j] <= scan)) {
          continue;
        }
        xs.push_back(px[i]
                     + (scan - py[i]) / (py[j] - py[i]) * (px[j] - px[i]));
      }
      std::ranges::sort(xs);
      for (size_t m = 0; m + 1 < xs.size(); m += 2) {
        const double xa = std::max<double>(xs[m], ix_lo);
        const double xb = std::min<double>(xs[m + 1], ix_hi);
        if (xa >= xb) {
          continue;
        }
        const int ia = static_cast<int>(std::floor(xa));
        const int ib = std::min(ix_hi, static_cast<int>(std::ceil(xb)));
        for (int ix = ia; ix < ib; ++ix) {
          const double c
              = std::min<double>(xb, ix + 1) - std::max<double>(xa, ix);
          acc[ix - ix_lo] += c * kSubWeight;
        }
      }
    }
    unsigned char* row = &buf[static_cast<size_t>(dim - 1 - iy) * dim * 4];
    for (int ix = ix_lo; ix < ix_hi; ++ix) {
      const double c = acc[ix - ix_lo];
      if (c >= 0.999) {
        copyRGBA(&row[static_cast<size_t>(ix) * 4], color);
      } else if (c > 0.0) {
        depositCoverage(&row[static_cast<size_t>(ix) * 4], color, c);
      }
    }
  }
}

// Snap every pixel the coverage fills produced (see CoverageLog) to one of
// `levels` steps of its colour's full alpha, see kCoverageAlphaLevels.  A
// pixel at exactly that alpha is fully covered and kept; one above it holds
// two colours' coverage and is snapped against 255.
void quantizeCoverageAlpha(std::vector<unsigned char>& buf, const int levels)
{
  const CoverageLog& log = coverage_log;
  if (levels < 2 || log.base != buf.data()) {
    return;
  }
  const double steps = levels - 1;
  for (const uint32_t idx : log.touched) {
    unsigned char* p = &buf[static_cast<size_t>(idx) * 4];
    int full = log.full[idx];
    const unsigned char a = p[3];
    if (full == 0 || a == 0 || a == full || packRGBA(p) != log.value[idx]) {
      continue;
    }
    if (a > full) {
      full = 255;
    }
    const double step = full / steps;
    const auto q = static_cast<int>(std::lround(std::lround(a / step) * step));
    p[3] = static_cast<unsigned char>(std::clamp(q, 0, 255));
    if (p[3] == 0) {
      p[0] = p[1] = p[2] = 0;
    }
  }
}

// Alpha-composites the top-left cols x rows of a dim x dim RGBA tile onto
// `dst` at (ox, oy), skipping transparent pixels; that part must fit in dst.
void compositeTile(std::span<const unsigned char> tile,
                   const int dim,
                   unsigned char* dst,
                   const size_t dst_stride_px,
                   const int ox,
                   const int oy,
                   const int cols,
                   const int rows)
{
  const size_t row_bytes = static_cast<size_t>(dim) * 4;
  const size_t used_bytes = static_cast<size_t>(cols) * 4;
  for (int py = 0; py < rows; ++py) {
    const unsigned char* srow = &tile[py * row_bytes];
    if (!anyNonZero({srow, used_bytes})) {
      continue;
    }
    unsigned char* drow = &dst[(static_cast<size_t>(oy + py) * dst_stride_px
                                + static_cast<size_t>(ox))
                               * 4];
    for (int px = 0; px < cols; ++px) {
      compositePixel(&drow[px * 4], &srow[px * 4]);
    }
  }
}

// A private directory for the tile dumps under $TMPDIR, made on first use and
// again when $TMPDIR changes or the last attempt failed; empty when it cannot
// be made, and then nothing is dumped.
std::string debugTileDir(utl::Logger* logger)
{
  static std::mutex mutex;
  static std::filesystem::path made_in;
  static std::string dir;
  std::error_code ec;
  const std::filesystem::path tmp = std::filesystem::temp_directory_path(ec);
  const std::scoped_lock lock(mutex);
  if (!ec && !dir.empty() && tmp == made_in) {
    return dir;
  }
  std::string path = (tmp / "openroad-tiles-XXXXXX").string();
  if (!ec && mkdtemp(path.data()) == nullptr) {
    ec.assign(errno, std::generic_category());
  }
  if (ec) {
    debugPrint(logger,
               utl::WEB,
               "tile_generator",
               1,
               "Cannot make a directory for the tile dumps: {}.",
               ec.message());
    return std::string();
  }
  debugPrint(
      logger, utl::WEB, "tile_generator", 1, "Tile dumps go to {}.", path);
  made_in = tmp;
  dir = path;
  return dir;
}

// Splits [0, n) into up to `threads` contiguous ranges and runs
// fn(begin, end) on each, on `pool` when given and on the calling thread
// otherwise.  The first exception thrown by a worker is rethrown after all
// chunks finish.
template <typename F>
void parallelRanges(utl::ThreadPool* pool,
                    const int threads,
                    const int n,
                    const F& fn)
{
  const int chunks = std::min(n, threads);
  if (pool == nullptr || chunks <= 1) {
    fn(0, n);
    return;
  }
  std::vector<utl::ThreadPoolFuture<void>> futures;
  futures.reserve(chunks);
  for (int t = 0; t < chunks; ++t) {
    const int begin = static_cast<int>((static_cast<int64_t>(t) * n) / chunks);
    const int end
        = static_cast<int>((static_cast<int64_t>(t + 1) * n) / chunks);
    futures.push_back(pool->submit([&fn, begin, end]() { fn(begin, end); }));
  }
  // Collect the first exception while still calling get() on every future to
  // join all chunks before returning or rethrowing. This prevents outstanding
  // tasks from invoking a destroyed stack lambda during stack unwinding.
  std::exception_ptr first_exception;
  for (auto& f : futures) {
    try {
      f.get();
    } catch (...) {
      if (first_exception == nullptr) {
        first_exception = std::current_exception();
      }
    }
  }
  if (first_exception != nullptr) {
    std::rethrow_exception(first_exception);
  }
}

// Largest side of a rendered image, to bound its memory.
constexpr int kMaxImageDim = 16384;

// `dbu` as an int, saturated: the pixel-aligned edges of an image as wide as
// an int can lie past one.
int saturatedDbu(const double dbu)
{
  return static_cast<int>(
      std::clamp(dbu,
                 static_cast<double>(std::numeric_limits<int>::min()),
                 static_cast<double>(std::numeric_limits<int>::max())));
}

constexpr float kPinMarkerSizeRatio = 0.02;
constexpr int kMinPinMarkerSize = 8;
constexpr int kMinPinNameSizePixels = 20;
constexpr int kPinLabelFontHeight = 14;  // pre-baked atlas size for pin labels
// About the height Qt's default application font draws at, for the text in
// a saved image's overlays.
constexpr int kImageFontPx = 20;
constexpr int kItermLabelFontHeight = 10;  // atlas size for ITerm pin labels
constexpr int kInstNameFontHeight = 12;    // atlas size for instance names
// The least an instance's longest side must measure on screen, in CSS px,
// before any label fits it: drawTextInBox needs two cell heights across the
// rounded-out box (up to 2 px larger); a cell is within a pixel of its font,
// a font within half a pixel of its CSS size times a dpr of at least 1, and
// one more pixel covers the tile size's rounding.
constexpr int kMinLabelCssPx
    = 2 * std::min(kItermLabelFontHeight, kInstNameFontHeight) - 6;
// Minimum on-screen feature size (output CSS px) below which geometry is CULLED
// at the search level instead of drawn.  Like the Qt GUI, the default view
// does not return what is too small to read; "Detailed view" lowers the limit
// and relies on the coverage rasterizer (see kCoverageAlphaLevels) to keep the
// sub-pixel geometry it re-admits free of moiré.
//
// The Qt GUI uses TWO limits (layoutViewer.cpp): shapeSizeLimit() =
// nominalViewableResolution = 5 px for shapes, but instanceSizeLimit() =
// fineViewableResolution = 1 px for instances (and 0 in module/detailed view).
// We deliberately apply this single 5 px limit to ALL searches, INCLUDING
// instances — i.e. more aggressively than Qt for instances — so dense bump
// arrays (which are kPhysBump instances) vanish at zoom-out; a 1 px instance
// limit would redraw them in the 1–5 px band and bring the moiré beat back.
// The `_modules` overview is the exception (passes 0, mirroring Qt's module
// view) so the module-colored map is not emptied at zoom-out.
//
// Note the cull is anisotropic, matching the Qt predicates: instances, rows and
// blockages are culled by HEIGHT (MinHeightPredicate, box.dy()); shapes/vias by
// the LARGER dimension (MinSizePredicate, box.maxDXDY()), so a long thin wire
// survives on its length.
constexpr double kMinViewablePx = 5.0;

// Placement-blockage hatch, worn by dbBlockage shapes and by every instance's
// own bbox+halo alike — Qt paints both in drawBlockages() with one brush,
// QBrush(Qt::darkGray, Qt::BDiagPattern), and darkGray is #808080 opaque.
constexpr Color kBlockageHash{.r = 128, .g = 128, .b = 128, .a = 255};

// Qt's BDiagPattern is an 8x8 device-pixel bitmap carrying one lit pixel per
// row, each row shifted one column: a 1 px line every 8 px along the axis.
// Authored in CSS px and scaled by px_per_css like every other size here, so
// the hatch keeps its physical size on a HiDPI display -- Qt's pattern is a
// device-space texture and halves instead.
constexpr int kBlockageHashPeriodCss = 8;
constexpr int kBlockageHashWidthCss = 1;

// DBU -> tile-pixel conversion shared by the drawing primitives, in double.
// Unclamped: an oblique segment must be converted through these and clipped
// by drawLine, because saturating x and y independently (as the int
// overloads below do) rotates the segment instead of shortening it.
inline double toPxXd(int dbu_x, const TileFrame& frame)
{
  return frame.pxX(dbu_x);
}

// Y is flipped: DBU grows up, pixel rows grow down.  `dim` is the side of the
// buffer being painted: tile_px for a plain tile, tile_px + 2 * kTileApronPx
// for renderTileBuffer's drawing buffer (pass bufferDim(image) there).
inline double toPxYd(int dbu_y, const TileFrame& frame, int dim)
{
  return dim - 1 - frame.pxY(dbu_y);
}

// Clamped int form, so a far-outside coordinate can't overflow the cast at
// extreme zoom.  Only safe for POINTS (dots, glyph anchors, circle/X centres)
// and for the corners of axis-aligned rects, where losing the exact off-tile
// coordinate cannot tilt anything; oblique segments must use toPxXd/toPxYd.
inline int toPxX(int dbu_x, const TileFrame& frame)
{
  return static_cast<int>(std::clamp(frame.pxX(dbu_x), -1.0e7, 1.0e7));
}

// Clamped int form; see toPxX for when it may be used.  Deliberately clamps the
// offset rather than delegating to toPxYd and clamping the flipped result — the
// two differ by `dim` once saturated.
inline int toPxY(int dbu_y, const TileFrame& frame, int dim)
{
  return dim - 1
         - static_cast<int>(std::clamp(frame.pxY(dbu_y), -1.0e7, 1.0e7));
}

// Width in buffer pixels of a line meant to read as ONE CSS pixel: the overlay
// hairlines (die/core/region outlines, grid dots and lines).  Authoring a
// literal 1 px reads a third as thick as everything else on a 3x display.  See
// penWidthCss for the 3 CSS px pen the web::Painter ops default to.
inline int hairlineCss(const TileFrame& frame)
{
  return std::max(1, static_cast<int>(std::lround(frame.px_per_css)));
}

}  // namespace

namespace {

// Every boolean TileVisibility field: its JSON key and the default an omitted
// key falls back to.
struct BoolField
{
  const char* key;
  bool TileVisibility::* field;
  bool default_val;
};

// clang-format off
// NOLINTBEGIN(modernize-use-designated-initializers)
const BoolField kBoolFields[] = {
  {"stdcells",           &TileVisibility::stdcells,           true},
  {"macros",             &TileVisibility::macros,             true},
  {"pad_input",          &TileVisibility::pad_input,          true},
  {"pad_output",         &TileVisibility::pad_output,         true},
  {"pad_inout",          &TileVisibility::pad_inout,          true},
  {"pad_power",          &TileVisibility::pad_power,          true},
  {"pad_spacer",         &TileVisibility::pad_spacer,         true},
  {"pad_areaio",         &TileVisibility::pad_areaio,         true},
  {"pad_other",          &TileVisibility::pad_other,          true},
  {"phys_fill",          &TileVisibility::phys_fill,          true},
  {"phys_endcap",        &TileVisibility::phys_endcap,        true},
  {"phys_welltap",       &TileVisibility::phys_welltap,       true},
  {"phys_tie",           &TileVisibility::phys_tie,           true},
  {"phys_antenna",       &TileVisibility::phys_antenna,       true},
  {"phys_cover",         &TileVisibility::phys_cover,         true},
  {"phys_bump",          &TileVisibility::phys_bump,          true},
  {"phys_other",         &TileVisibility::phys_other,         true},
  {"std_bufinv",         &TileVisibility::std_bufinv,         true},
  {"std_bufinv_timing",  &TileVisibility::std_bufinv_timing,  true},
  {"std_clock_bufinv",   &TileVisibility::std_clock_bufinv,   true},
  {"std_clock_gate",     &TileVisibility::std_clock_gate,     true},
  {"std_level_shift",    &TileVisibility::std_level_shift,    true},
  {"std_sequential",     &TileVisibility::std_sequential,     true},
  {"std_combinational",  &TileVisibility::std_combinational,  true},
  {"std_physical",       &TileVisibility::std_physical,       true},
  {"std_other",          &TileVisibility::std_other,          true},
  {"net_signal",         &TileVisibility::net_signal,         true},
  {"net_power",          &TileVisibility::net_power,          true},
  {"net_ground",         &TileVisibility::net_ground,         true},
  {"net_clock",          &TileVisibility::net_clock,          true},
  {"net_reset",          &TileVisibility::net_reset,          true},
  {"net_tieoff",         &TileVisibility::net_tieoff,         true},
  {"net_scan",           &TileVisibility::net_scan,           true},
  {"net_analog",         &TileVisibility::net_analog,         true},
  {"routing",            &TileVisibility::routing,            true},
  {"routing_segments",   &TileVisibility::routing_segments,   true},
  {"routing_vias",       &TileVisibility::routing_vias,       true},
  {"special_nets",       &TileVisibility::special_nets,       true},
  {"srouting_segments",  &TileVisibility::srouting_segments,  true},
  {"srouting_vias",      &TileVisibility::srouting_vias,      true},
  {"labels",             &TileVisibility::labels,             true},
  {"pins",               &TileVisibility::pins,               true},
  {"pin_markers",        &TileVisibility::pin_markers,        true},
  {"pin_names",          &TileVisibility::pin_names,          true},
  {"access_points",      &TileVisibility::access_points,      false},
  {"regions",            &TileVisibility::regions,            true},
  {"mfg_grid",           &TileVisibility::mfg_grid,           false},
  {"gcell_grid",         &TileVisibility::gcell_grid,         false},
  {"rudy",               &TileVisibility::rudy,               false},
  {"routing_congestion", &TileVisibility::routing_congestion, false},
  {"inst_names",         &TileVisibility::inst_names,         true},
  {"inst_pins",          &TileVisibility::inst_pins,          true},
  {"inst_pin_names",     &TileVisibility::inst_pin_names,     false},
  {"blockages",              &TileVisibility::blockages,              true},
  {"placement_blockages",    &TileVisibility::placement_blockages,    true},
  {"routing_obstructions",   &TileVisibility::routing_obstructions,   true},
  {"fills",                  &TileVisibility::fills,                  false},
  {"rows",                   &TileVisibility::rows,                   false},
  {"tracks_pref",            &TileVisibility::tracks_pref,            false},
  {"tracks_non_pref",        &TileVisibility::tracks_non_pref,        false},
  {"detailed",               &TileVisibility::detailed,               false},
  {"module_view",            &TileVisibility::module_view,            false},
  {"cluster_view",           &TileVisibility::cluster_view,           false},
  {"debug",                  &TileVisibility::debug,                  false},
  {"debug_renderers",        &TileVisibility::debug_renderers,        false},
  {"debug_live",             &TileVisibility::debug_live,             false},
};
// NOLINTEND(modernize-use-designated-initializers)
// clang-format on

}  // namespace

std::optional<bool> TileVisibility::flag(const std::string_view key) const
{
  for (const BoolField& f : kBoolFields) {
    if (key == f.key) {
      return this->*(f.field);
    }
  }
  return std::nullopt;
}

bool TileVisibility::isFlag(const std::string_view key)
{
  return std::ranges::any_of(
      kBoolFields, [key](const BoolField& f) { return key == f.key; });
}

bool TileVisibility::setFlag(const std::string_view key, const bool value)
{
  // As parseFromJson does with no keys of their own, the two follow stdcells.
  if (key == "stdcells") {
    std_physical = value;
    std_other = value;
  }
  for (const BoolField& f : kBoolFields) {
    if (key == f.key) {
      this->*f.field = value;
      return true;
    }
  }
  return false;
}

void TileVisibility::setFlags(const std::map<std::string, bool>& flags)
{
  // stdcells first, so std_physical or std_other given with it wins.
  if (const auto it = flags.find("stdcells"); it != flags.end()) {
    setFlag(it->first, it->second);
  }
  for (const auto& [key, value] : flags) {
    if (key != "stdcells") {
      setFlag(key, value);
    }
  }
}

void TileVisibility::parseFromJson(const boost::json::object& json)
{
  // A copy of *this, not a default: view_extent_dbu and hidden_here are not
  // in json.
  TileVisibility parsed = *this;
  parsed.assignFromJson(json);
  *this = std::move(parsed);
}

void TileVisibility::assignFromJson(const boost::json::object& json)
{
  // Visibility flags are nominally always sent by the web frontend, but
  // tests and the saveImage Tcl entry point can pass partial payloads;
  // fall back to the per-field default when a flag is omitted.
  for (const auto& f : kBoolFields) {
    this->*(f.field) = jsonOr<bool>(json, f.key, f.default_val);
  }
  std_physical = jsonOr<bool>(json, "std_physical", stdcells);
  std_other = jsonOr<bool>(json, "std_other", stdcells);

  // Bound the visibility-filter sizes so a malformed/oversized payload
  // can't make us allocate unbounded memory or thrash later contains()
  // checks.  Real designs never come close to this cap (a few dozen
  // layers and a handful of chiplets); the limit only kicks in on bad
  // input.
  constexpr size_t kMaxVisibilityEntries = 10000;

  visible_layers.clear();
  has_visible_layers = false;
  if (auto it = json.find("visible_layers"); it != json.end()) {
    has_visible_layers = true;
    const auto& arr = it->value().as_array();
    const size_t count = std::min(arr.size(), kMaxVisibilityEntries);
    for (size_t i = 0; i < count; ++i) {
      visible_layers.emplace(arr[i].as_string());
    }
  }

  visible_chiplets.clear();
  has_visible_chiplets = false;
  if (auto it = json.find("visible_chiplets"); it != json.end()) {
    has_visible_chiplets = true;
    const auto& arr = it->value().as_array();
    const size_t count = std::min(arr.size(), kMaxVisibilityEntries);
    for (size_t i = 0; i < count; ++i) {
      visible_chiplets.emplace(arr[i].as_string());
    }
  }

  chiplet = jsonOr<std::string>(json, "chiplet", "");
  renderer_host = jsonOr<bool>(json, "renderer_host", false);

  // { "<chiplet path>": ["<layer>", ...] }, bounded like the sets above.
  const auto parse_by_chiplet
      = [&json](const char* key,
                std::unordered_map<std::string, std::set<std::string>>& out) {
          out.clear();
          const auto it = json.find(key);
          if (it == json.end()) {
            return;
          }
          // Paths and names alike spend the budget.
          size_t budget = kMaxVisibilityEntries;
          for (const auto& [path, names] : it->value().as_object()) {
            if (budget == 0) {
              return;
            }
            --budget;
            std::set<std::string>& layers = out[std::string(path)];
            for (const auto& name : names.as_array()) {
              if (budget == 0) {
                return;
              }
              --budget;
              layers.emplace(name.as_string());
            }
          }
        };
  parse_by_chiplet("chiplet_hidden_layers", chiplet_hidden_layers);
  parse_by_chiplet("chiplet_nonselectable_layers",
                   chiplet_nonselectable_layers);

  // Per-layer fill pattern for the requested layer (int mirrors FillPattern /
  // web::Painter::Brush).  Defaults to solid; clamp unknown values so a bad
  // payload can't index outside the enum.
  const int64_t pattern
      = jsonOr<int64_t>(json, "pattern", static_cast<int>(FillPattern::kSolid));
  fill_pattern = (pattern >= static_cast<int>(FillPattern::kNone)
                  && pattern <= static_cast<int>(FillPattern::kDots))
                     ? static_cast<FillPattern>(pattern)
                     : FillPattern::kSolid;

  // ── Selectability peers ──
  // clang-format off
  // NOLINTBEGIN(modernize-use-designated-initializers)
  static const BoolField kSelectableFields[] = {
    {"s_stdcells",             &TileVisibility::stdcells_selectable,             true},
    {"s_macros",               &TileVisibility::macros_selectable,               true},
    {"s_pad_input",            &TileVisibility::pad_input_selectable,            true},
    {"s_pad_output",           &TileVisibility::pad_output_selectable,           true},
    {"s_pad_inout",            &TileVisibility::pad_inout_selectable,            true},
    {"s_pad_power",            &TileVisibility::pad_power_selectable,            true},
    {"s_pad_spacer",           &TileVisibility::pad_spacer_selectable,           true},
    {"s_pad_areaio",           &TileVisibility::pad_areaio_selectable,           true},
    {"s_pad_other",            &TileVisibility::pad_other_selectable,            true},
    {"s_phys_fill",            &TileVisibility::phys_fill_selectable,            true},
    {"s_phys_endcap",          &TileVisibility::phys_endcap_selectable,          true},
    {"s_phys_welltap",         &TileVisibility::phys_welltap_selectable,         true},
    {"s_phys_tie",             &TileVisibility::phys_tie_selectable,             true},
    {"s_phys_antenna",         &TileVisibility::phys_antenna_selectable,         true},
    {"s_phys_cover",           &TileVisibility::phys_cover_selectable,           true},
    {"s_phys_bump",            &TileVisibility::phys_bump_selectable,            true},
    {"s_phys_other",           &TileVisibility::phys_other_selectable,           true},
    {"s_std_bufinv",           &TileVisibility::std_bufinv_selectable,           true},
    {"s_std_bufinv_timing",    &TileVisibility::std_bufinv_timing_selectable,    true},
    {"s_std_clock_bufinv",     &TileVisibility::std_clock_bufinv_selectable,     true},
    {"s_std_clock_gate",       &TileVisibility::std_clock_gate_selectable,       true},
    {"s_std_level_shift",      &TileVisibility::std_level_shift_selectable,      true},
    {"s_std_sequential",       &TileVisibility::std_sequential_selectable,       true},
    {"s_std_combinational",    &TileVisibility::std_combinational_selectable,    true},
    {"s_net_signal",           &TileVisibility::net_signal_selectable,           true},
    {"s_net_power",            &TileVisibility::net_power_selectable,            true},
    {"s_net_ground",           &TileVisibility::net_ground_selectable,           true},
    {"s_net_clock",            &TileVisibility::net_clock_selectable,            true},
    {"s_net_reset",            &TileVisibility::net_reset_selectable,            true},
    {"s_net_tieoff",           &TileVisibility::net_tieoff_selectable,           true},
    {"s_net_scan",             &TileVisibility::net_scan_selectable,             true},
    {"s_net_analog",           &TileVisibility::net_analog_selectable,           true},
    {"s_pins",                 &TileVisibility::pins_selectable,                 true},
    {"s_inst_pins",            &TileVisibility::inst_pins_selectable,            true},
    {"s_placement_blockages",  &TileVisibility::placement_blockages_selectable,  true},
    {"s_routing_obstructions", &TileVisibility::routing_obstructions_selectable, true},
  };
  // NOLINTEND(modernize-use-designated-initializers)
  // clang-format on
  for (const auto& f : kSelectableFields) {
    this->*(f.field) = jsonOr<bool>(json, f.key, f.default_val);
  }
  std_physical_selectable
      = jsonOr<bool>(json, "s_std_physical", stdcells_selectable);
  std_other_selectable = jsonOr<bool>(json, "s_std_other", stdcells_selectable);

  selectable_layers.clear();
  has_selectable_layers = false;
  if (auto it = json.find("selectable_layers"); it != json.end()) {
    has_selectable_layers = true;
    const auto& arr = it->value().as_array();
    const size_t count = std::min(arr.size(), kMaxVisibilityEntries);
    for (size_t i = 0; i < count; ++i) {
      selectable_layers.emplace(arr[i].as_string());
    }
  }

  // Per-site flags are only consulted when rows are visible; skip the
  // full-object scan otherwise.
  sites.clear();
  site_selectable.clear();
  if (rows) {
    constexpr std::string_view kVisPrefix = "site_";
    constexpr std::string_view kSelPrefix = "s_site_";
    for (const auto& [key, value] : json) {
      const std::string_view k(key.data(), key.size());
      if (k.starts_with(kSelPrefix)) {
        site_selectable.emplace(std::string(k.substr(kSelPrefix.size())),
                                value.as_bool());
      } else if (k.starts_with(kVisPrefix)) {
        sites.emplace(std::string(k.substr(kVisPrefix.size())),
                      value.as_bool());
      }
    }
  }
}

bool TileVisibility::isChipletVisible(const std::string& path) const
{
  if (!has_visible_chiplets) {
    return true;
  }
  return visible_chiplets.contains(path);
}

bool TileVisibility::isLayerHiddenOn(const std::string& path,
                                     const std::string& layer) const
{
  const auto it = chiplet_hidden_layers.find(path);
  return it != chiplet_hidden_layers.end() && it->second.contains(layer);
}

bool TileVisibility::isLayerShown(const std::string& layer) const
{
  if (has_visible_layers && !visible_layers.contains(layer)) {
    return false;
  }
  return hidden_here == nullptr || !hidden_here->contains(layer);
}

bool TileVisibility::isLayerShown(odb::dbTechLayer* layer) const
{
  return (!has_visible_layers && hidden_here == nullptr)
         || isLayerShown(layer->getName());
}

bool TileVisibility::isSiteVisible(const std::string& site_name) const
{
  if (!rows) {
    return false;
  }
  auto it = sites.find(site_name);
  return it != sites.end() && it->second;
}

bool TileVisibility::isNetVisible(odb::dbNet* net) const
{
  if (net == nullptr) {
    return true;
  }
  switch (net->getSigType().getValue()) {
    case odb::dbSigType::SIGNAL:
      return net_signal;
    case odb::dbSigType::POWER:
      return net_power;
    case odb::dbSigType::GROUND:
      return net_ground;
    case odb::dbSigType::CLOCK:
      return net_clock;
    case odb::dbSigType::RESET:
      return net_reset;
    case odb::dbSigType::TIEOFF:
      return net_tieoff;
    case odb::dbSigType::SCAN:
      return net_scan;
    case odb::dbSigType::ANALOG:
      return net_analog;
  }
  return true;
}

bool TileVisibility::isNetSelectable(odb::dbNet* net) const
{
  if (net == nullptr) {
    return false;
  }
  switch (net->getSigType().getValue()) {
    case odb::dbSigType::SIGNAL:
      return net_signal_selectable;
    case odb::dbSigType::POWER:
      return net_power_selectable;
    case odb::dbSigType::GROUND:
      return net_ground_selectable;
    case odb::dbSigType::CLOCK:
      return net_clock_selectable;
    case odb::dbSigType::RESET:
      return net_reset_selectable;
    case odb::dbSigType::TIEOFF:
      return net_tieoff_selectable;
    case odb::dbSigType::SCAN:
      return net_scan_selectable;
    case odb::dbSigType::ANALOG:
      return net_analog_selectable;
  }
  return true;
}

InstCategory classifyInstance(odb::dbInst* inst, sta::dbSta* sta)
{
  odb::dbMaster* master = inst->getMaster();
  const odb::dbMasterType mtype = master->getType();

  if (sta) {
    using IT = sta::dbSta::InstType;
    switch (sta->getInstanceType(inst)) {
      case IT::BLOCK:
        return InstCategory::kMacros;
      case IT::PAD_INPUT:
        return InstCategory::kPadInput;
      case IT::PAD_OUTPUT:
        return InstCategory::kPadOutput;
      case IT::PAD_INOUT:
        return InstCategory::kPadInout;
      case IT::PAD_POWER:
        return InstCategory::kPadPower;
      case IT::PAD_SPACER:
        return InstCategory::kPadSpacer;
      case IT::PAD_AREAIO:
        return InstCategory::kPadAreaIO;
      case IT::PAD:
        return InstCategory::kPadOther;
      case IT::ENDCAP:
        return InstCategory::kPhysEndcap;
      case IT::FILL:
        return InstCategory::kPhysFill;
      case IT::TAPCELL:
        return InstCategory::kPhysWelltap;
      case IT::TIE:
        return InstCategory::kPhysTie;
      case IT::ANTENNA:
        return InstCategory::kPhysAntenna;
      case IT::COVER:
        return InstCategory::kPhysCover;
      case IT::BUMP:
        return InstCategory::kPhysBump;
      case IT::LEF_OTHER:
        return InstCategory::kPhysOther;
      case IT::STD_BUF:
      case IT::STD_INV:
        return InstCategory::kStdBufInv;
      case IT::STD_BUF_TIMING_REPAIR:
      case IT::STD_INV_TIMING_REPAIR:
        return InstCategory::kStdBufInvTiming;
      case IT::STD_BUF_CLK_TREE:
      case IT::STD_INV_CLK_TREE:
        return InstCategory::kStdClockBufInv;
      case IT::STD_CLOCK_GATE:
        return InstCategory::kStdClockGate;
      case IT::STD_LEVEL_SHIFT:
        return InstCategory::kStdLevelShift;
      case IT::STD_SEQUENTIAL:
        return InstCategory::kStdSequential;
      case IT::STD_COMBINATIONAL:
        return InstCategory::kStdCombinational;
      case IT::STD_PHYSICAL:
        return InstCategory::kStdPhysical;
      case IT::STD_OTHER:
        return InstCategory::kStdOther;
      case IT::STD_CELL:
      default:
        return InstCategory::kStdCells;
    }
  }

  // Fallback: dbMasterType-only classification (no Liberty)
  if (mtype.isBlock()) {
    return InstCategory::kMacros;
  }
  if (mtype.isPad()) {
    if (mtype == odb::dbMasterType::PAD_INPUT) {
      return InstCategory::kPadInput;
    }
    if (mtype == odb::dbMasterType::PAD_OUTPUT) {
      return InstCategory::kPadOutput;
    }
    if (mtype == odb::dbMasterType::PAD_INOUT) {
      return InstCategory::kPadInout;
    }
    if (mtype == odb::dbMasterType::PAD_POWER) {
      return InstCategory::kPadPower;
    }
    if (mtype == odb::dbMasterType::PAD_SPACER) {
      return InstCategory::kPadSpacer;
    }
    if (mtype == odb::dbMasterType::PAD_AREAIO) {
      return InstCategory::kPadAreaIO;
    }
    return InstCategory::kPadOther;
  }
  if (mtype.isEndCap()) {
    return InstCategory::kPhysEndcap;
  }
  if (master->isFiller()) {
    return InstCategory::kPhysFill;
  }
  if (mtype == odb::dbMasterType::CORE_WELLTAP) {
    return InstCategory::kPhysWelltap;
  }
  if (mtype == odb::dbMasterType::CORE_TIEHIGH
      || mtype == odb::dbMasterType::CORE_TIELOW) {
    return InstCategory::kPhysTie;
  }
  if (mtype == odb::dbMasterType::CORE_ANTENNACELL) {
    return InstCategory::kPhysAntenna;
  }
  if (mtype.isCover()) {
    if (mtype == odb::dbMasterType::COVER_BUMP) {
      return InstCategory::kPhysBump;
    }
    return InstCategory::kPhysCover;
  }
  if (mtype == odb::dbMasterType::CORE_SPACER
      || inst->getSourceType() == odb::dbSourceType::DIST) {
    return InstCategory::kPhysOther;
  }
  return InstCategory::kStdCells;
}

bool TileVisibility::isInstVisible(odb::dbInst* inst, sta::dbSta* sta) const
{
  return isCategoryVisible(classifyInstance(inst, sta));
}

bool TileVisibility::isCategoryVisible(InstCategory cat) const
{
  switch (cat) {
    case InstCategory::kStdCells:
      return stdcells;
    case InstCategory::kMacros:
      return macros;
    case InstCategory::kPadInput:
      return pad_input;
    case InstCategory::kPadOutput:
      return pad_output;
    case InstCategory::kPadInout:
      return pad_inout;
    case InstCategory::kPadPower:
      return pad_power;
    case InstCategory::kPadSpacer:
      return pad_spacer;
    case InstCategory::kPadAreaIO:
      return pad_areaio;
    case InstCategory::kPadOther:
      return pad_other;
    case InstCategory::kPhysEndcap:
      return phys_endcap;
    case InstCategory::kPhysFill:
      return phys_fill;
    case InstCategory::kPhysWelltap:
      return phys_welltap;
    case InstCategory::kPhysTie:
      return phys_tie;
    case InstCategory::kPhysAntenna:
      return phys_antenna;
    case InstCategory::kPhysCover:
      return phys_cover;
    case InstCategory::kPhysBump:
      return phys_bump;
    case InstCategory::kPhysOther:
      return phys_other;
    case InstCategory::kStdBufInv:
      return std_bufinv;
    case InstCategory::kStdBufInvTiming:
      return std_bufinv_timing;
    case InstCategory::kStdClockBufInv:
      return std_clock_bufinv;
    case InstCategory::kStdClockGate:
      return std_clock_gate;
    case InstCategory::kStdLevelShift:
      return std_level_shift;
    case InstCategory::kStdSequential:
      return std_sequential;
    case InstCategory::kStdCombinational:
      return std_combinational;
    case InstCategory::kStdPhysical:
      return std_physical;
    case InstCategory::kStdOther:
      return std_other;
  }
  return stdcells;
}

bool TileVisibility::isInstSelectable(odb::dbInst* inst, sta::dbSta* sta) const
{
  switch (classifyInstance(inst, sta)) {
    case InstCategory::kStdCells:
      return stdcells_selectable;
    case InstCategory::kMacros:
      return macros_selectable;
    case InstCategory::kPadInput:
      return pad_input_selectable;
    case InstCategory::kPadOutput:
      return pad_output_selectable;
    case InstCategory::kPadInout:
      return pad_inout_selectable;
    case InstCategory::kPadPower:
      return pad_power_selectable;
    case InstCategory::kPadSpacer:
      return pad_spacer_selectable;
    case InstCategory::kPadAreaIO:
      return pad_areaio_selectable;
    case InstCategory::kPadOther:
      return pad_other_selectable;
    case InstCategory::kPhysEndcap:
      return phys_endcap_selectable;
    case InstCategory::kPhysFill:
      return phys_fill_selectable;
    case InstCategory::kPhysWelltap:
      return phys_welltap_selectable;
    case InstCategory::kPhysTie:
      return phys_tie_selectable;
    case InstCategory::kPhysAntenna:
      return phys_antenna_selectable;
    case InstCategory::kPhysCover:
      return phys_cover_selectable;
    case InstCategory::kPhysBump:
      return phys_bump_selectable;
    case InstCategory::kPhysOther:
      return phys_other_selectable;
    case InstCategory::kStdBufInv:
      return std_bufinv_selectable;
    case InstCategory::kStdBufInvTiming:
      return std_bufinv_timing_selectable;
    case InstCategory::kStdClockBufInv:
      return std_clock_bufinv_selectable;
    case InstCategory::kStdClockGate:
      return std_clock_gate_selectable;
    case InstCategory::kStdLevelShift:
      return std_level_shift_selectable;
    case InstCategory::kStdSequential:
      return std_sequential_selectable;
    case InstCategory::kStdCombinational:
      return std_combinational_selectable;
    case InstCategory::kStdPhysical:
      return std_physical_selectable;
    case InstCategory::kStdOther:
      return std_other_selectable;
  }
  return stdcells_selectable;
}

bool TileVisibility::isSiteSelectable(const std::string& site_name) const
{
  auto it = site_selectable.find(site_name);
  // Default: selectable when not explicitly listed.
  return it == site_selectable.end() || it->second;
}

bool TileVisibility::isLayerSelectable(const std::string& layer_name) const
{
  // When the client doesn't transmit a list, treat all layers as selectable.
  return !has_selectable_layers || selectable_layers.contains(layer_name);
}

bool TileVisibility::isLayerSelectableOn(const std::string& path,
                                         const std::string& layer_name) const
{
  if (!isLayerSelectable(layer_name)) {
    return false;
  }
  const auto it = chiplet_nonselectable_layers.find(path);
  return it == chiplet_nonselectable_layers.end()
         || !it->second.contains(layer_name);
}

//////////////////////////////////////////////////

TileGenerator::TileGenerator(odb::dbDatabase* db,
                             sta::dbSta* sta,
                             utl::Logger* logger)
    : db_(db),
      sta_(sta),
      logger_(logger),
      search_(std::make_unique<Search>(logger, effectiveThreadCount()))
{
  odb::dbChip* chip = db_->getChip();
  if (chip) {
    search_->setTopChip(chip);
  }
  computePinLabelMargin();
  // Drop the PNG tile cache (and push a client refresh) whenever a design edit
  // invalidates a spatial index.  eagerInit() suppresses this while it
  // rebuilds.
  search_->setOnModified([this] { onDesignChanged(); });
}

TileGenerator::~TileGenerator() = default;

void TileGenerator::setThreadCount(const int num_threads)
{
  num_threads_ = num_threads;
  search_->setThreadCount(effectiveThreadCount());
}

int TileGenerator::effectiveThreadCount() const
{
  if (num_threads_ > 0) {
    return num_threads_;
  }
  return sta_ ? sta_->threadCount() : 1;
}

void TileGenerator::eagerInit()
{
  // Reindexing clears every spatial index, which would otherwise fire
  // onDesignChanged() many times (and risk a refresh push racing the socket
  // accept).  We already clear the tile cache and drive a refresh explicitly
  // here / in the session, so suppress the per-index callbacks for the
  // duration.  A scope guard restores the flag on every exit path, so a future
  // early return or exception can't leave invalidation permanently disabled.
  suppress_design_changed_.store(true);
  struct SuppressGuard
  {
    std::atomic_bool& flag;
    ~SuppressGuard() { flag.store(false); }
  } suppress_guard{suppress_design_changed_};

  // Invalidate the chiplet cache: setTopChip below may swap to a fresh
  // dbChip whose ChipletNode addresses (dbBlock*, dbChip*, etc.) differ
  // from the previous design's.
  {
    std::lock_guard lock(chiplets_mutex_);
    chiplets_cache_.clear();
    chiplets_cache_valid_ = false;
  }
  // Overlay caches are keyed by dbBlock*, which may be stale after a
  // design swap.
  clearOverlayCaches();

  odb::dbChip* chip = db_->getChip();
  if (chip) {
    search_->setTopChip(chip);
  }
  // Index every block reachable via dbChipInst, not just the top block,
  // so the recursive tile renderer can query searchInsts/searchBoxShapes
  // for any chiplet's master block.
  if (chip) {
    for (const ChipletNode& node : chiplets()) {
      if (node.block) {
        search_->eagerInit(node.block);
      }
    }
  }
  // The loaded hierarchy is the baseline noticeChipletEdits compares to.
  announced_chiplets_generation_ = chipletsGeneration();
  computePinLabelMargin();

  // A reload can replace the dbTech and reuse its memory address, which would
  // make stale entries in the cache compare equal to a freshly allocated tech.
  // Clearing here ties cache lifetime to design loading.
  {
    std::lock_guard lock(layer_colors_mutex_);
    layer_colors_by_tech_.clear();
  }
  // Same address-reuse hazard, for the dbMaster/dbVia keys: a reload's fresh
  // objects can land where the old ones were, so a revision bump alone would
  // not prove the keys still mean the same thing.  Dropped unconditionally
  // here, where a reload is known to be in progress.
  {
    std::lock_guard lock(geom_cache_mutex_);
    geom_cache_.reset();
  }
  // Tiles depend on the design geometry, so a reload invalidates every cached
  // PNG.  Clearing here ties cache lifetime to design loading.
  {
    std::lock_guard lock(tile_cache_mutex_);
    tile_cache_lru_.clear();
    tile_cache_index_.clear();
  }
  // suppress_guard restores suppress_design_changed_ to false on return.
}

void TileGenerator::setDesignChangedCallback(std::function<void()> cb)
{
  std::lock_guard lock(design_changed_cb_mutex_);
  design_changed_cb_ = std::move(cb);
}

void TileGenerator::onDesignChanged()
{
  // Suppressed during eagerInit()'s bulk reindex (see eagerInit).
  if (suppress_design_changed_.load()) {
    return;
  }

  // A design edit invalidated a spatial index, so every cached PNG may now be
  // stale.  Drop the whole cache; tiles re-render lazily on the next request.
  {
    std::lock_guard lock(tile_cache_mutex_);
    tile_cache_lru_.clear();
    tile_cache_index_.clear();
  }

  // The geometry cache is NOT dropped here.  This hook is debounced (see
  // below), so an edit arriving while an index is already invalid never
  // reaches it — geomCache() polls Search::revision() instead, which is not.
  // The overlay caches (access points, gcell grids) are derived from the design
  // in the same way and an empty entry is indistinguishable from "no data" —
  // caching the gcell grid before global_route created it would keep the
  // overlay blank until a page reload — so they poll the revision too.

  // Tell connected clients to re-request (mirrors Qt's fullRepaint).  The
  // Search-level debounce (invalidate() fires only on a valid→invalid
  // transition) keeps this from flooding during batch edits.
  std::function<void()> cb;
  {
    std::lock_guard lock(design_changed_cb_mutex_);
    cb = design_changed_cb_;
  }
  if (cb) {
    cb();
  }
}

bool TileGenerator::tileCacheGet(const std::string& key,
                                 std::vector<unsigned char>& out) const
{
  std::lock_guard lock(tile_cache_mutex_);
  const auto it = tile_cache_index_.find(key);
  if (it == tile_cache_index_.end()) {
    return false;
  }
  // Move the hit to the front (most-recently-used).
  tile_cache_lru_.splice(tile_cache_lru_.begin(), tile_cache_lru_, it->second);
  out = it->second->second;
  return true;
}

void TileGenerator::tileCachePut(std::string key,
                                 std::vector<unsigned char> png,
                                 const uint64_t rendered_at) const
{
  std::scoped_lock lock(tile_cache_mutex_);
  // An edit moves the revision before onDesignChanged() clears under this
  // lock, so either this sees it or that clear drops the entry.
  if (search_->revision() != rendered_at) {
    return;
  }
  const auto it = tile_cache_index_.find(key);
  if (it != tile_cache_index_.end()) {
    // Already present: refresh contents and promote to most-recent.
    it->second->second = std::move(png);
    tile_cache_lru_.splice(
        tile_cache_lru_.begin(), tile_cache_lru_, it->second);
    return;
  }
  tile_cache_lru_.emplace_front(key, std::move(png));
  tile_cache_index_[std::move(key)] = tile_cache_lru_.begin();
  if (tile_cache_lru_.size() > kTileCacheCap) {
    tile_cache_index_.erase(tile_cache_lru_.back().first);
    tile_cache_lru_.pop_back();
  }
}

size_t TileGenerator::tileCacheSize() const
{
  std::lock_guard lock(tile_cache_mutex_);
  return tile_cache_lru_.size();
}

namespace {

// Cheap-to-compute fingerprint of the current chiplet hierarchy: every
// dbChipInst reachable from `root`, folded in with its placement.  Covers the
// Tcl mutation patterns ODB doesn't notify about — create/destroy, and also
// setLoc/setOrient, which move or flip a chiplet without changing the count.
size_t hashChipInsts(odb::dbChip* root)
{
  if (!root) {
    return 0;
  }
  size_t hash = 0;
  std::vector<odb::dbChip*> stack{root};
  while (!stack.empty()) {
    odb::dbChip* curr = stack.back();
    stack.pop_back();
    for (odb::dbChipInst* inst : curr->getChipInsts()) {
      // getTransform() reads the stored origin and orientation directly;
      // getLoc() would derive them through the master chip's cuboid, which is
      // far more work for the same answer on a path this hot.
      const odb::dbTransform xfm = inst->getTransform();
      const odb::Point3D offset = xfm.getOffset3D();
      odb::hash_combine(hash, inst->getId());
      odb::hash_combine(hash, static_cast<size_t>(offset.x()));
      odb::hash_combine(hash, static_cast<size_t>(offset.y()));
      odb::hash_combine(hash, static_cast<size_t>(offset.z()));
      odb::hash_combine(hash, static_cast<size_t>(xfm.getOrient().getValue()));
      odb::hash_combine(hash, xfm.isMirrorZ() ? 1 : 0);
      if (odb::dbChip* master = inst->getMasterChip()) {
        stack.push_back(master);
      }
    }
  }
  return hash;
}

}  // namespace

const std::vector<ChipletNode>& TileGenerator::chiplets() const
{
  // ODB itself is not thread-safe, so callers serialize web requests
  // against design mutations.  The fingerprint check (root pointer +
  // chiplet placement hash) only needs to detect *sequential* Tcl mutations
  // — taking the lock before reading root/hash keeps the fingerprint
  // and the cached values consistent with each other.
  //
  // Lifetime contract: the returned reference is valid only as long as
  // eagerInit() does not run.  eagerInit() executes on design load /
  // reload, which is gated upstream against tile/select requests.  Hot-
  // path callers (renderTileBuffer, selectAt) MUST NOT trigger
  // eagerInit while iterating the returned vector.
  std::lock_guard lock(chiplets_mutex_);
  odb::dbChip* root = db_->getChip();
  const size_t inst_hash = hashChipInsts(root);
  const bool fingerprint_changed
      = chiplets_cache_root_ != root || chiplets_cache_inst_hash_ != inst_hash;
  if (!chiplets_cache_valid_ || fingerprint_changed) {
    // ODB builds the unfolded model at load and never refreshes it on edits
    // (#10228, closed as not planned).  Rebuilding it here is not an option:
    // this is a read path — reached from the save_image thread pool and from
    // handlers that do not hold tcl_eval_->mutex — and constructUnfoldedModel()
    // would free objects a concurrent check_3dblox is iterating.  An edited
    // hierarchy is walked instead, which mutates nothing and yields the same
    // nodes.  Only a design load (eagerInit, which clears the cache) brings a
    // fresh model, so "valid cache + changed fingerprint" is exactly "edited".
    const bool model_stale = chiplets_cache_valid_ && fingerprint_changed;
    chiplets_cache_ = collectChiplets(root, !model_stale);
    chiplets_cache_root_ = root;
    chiplets_cache_inst_hash_ = inst_hash;
    chiplets_cache_valid_ = true;
    ++chiplets_cache_generation_;
  }
  return chiplets_cache_;
}

std::vector<odb::dbBlock*> TileGenerator::blocks() const
{
  std::vector<odb::dbBlock*> out;
  std::unordered_set<odb::dbBlock*> seen;
  for (const ChipletNode& node : chiplets()) {
    if (node.block && seen.insert(node.block).second) {
      out.push_back(node.block);
    }
  }
  return out;
}

uint64_t TileGenerator::chipletsGeneration() const
{
  // Refresh first so the counter reflects the live hierarchy rather than
  // whatever the last chiplets() caller saw.
  chiplets();
  std::lock_guard lock(chiplets_mutex_);
  return chiplets_cache_generation_;
}

void TileGenerator::noticeChipletEdits()
{
  const uint64_t generation = chipletsGeneration();
  if (announced_chiplets_generation_.exchange(generation) != generation) {
    // Through Search, so the revision moves before the tile cache is cleared.
    search_->notifyModified();
  }
}

void TileGenerator::computePinLabelMargin()
{
  odb::dbBlock* block = getBlock();
  if (!block) {
    pin_label_margin_dbu_ = 0;
    return;
  }
  const int pin_size = getPinMaxSize();
  if (pin_size <= 0) {
    pin_label_margin_dbu_ = 0;
    return;
  }
  int max_text_px = 0;
  const auto pin_font = fontAtlasGetFont(kPinLabelFontHeight);
  for (odb::dbBTerm* term : block->getBTerms()) {
    const int w = pin_font.textWidth(term->getName());
    max_text_px = std::max(w, max_text_px);
  }
  const int label_px = kMinPinNameSizePixels + 3 + max_text_px;
  pin_label_margin_dbu_ = label_px * pin_size / kMinPinNameSizePixels;
}

// Overlays are recorded once over the whole image and rasterized in square
// tiles at its own scale, as Qt draws them in the layout's pass.
namespace {

// The DBU area `op` can paint with its pen, or nullopt for text, whose width
// is only known as it is drawn.
std::optional<odb::Rect> opBounds(const DrawOp& op, const double scale)
{
  odb::Rect box;
  const PenState* pen = nullptr;
  if (const auto* r = std::get_if<DrawRectOp>(&op)) {
    box = r->rect;
    pen = &r->pen;
  } else if (const auto* l = std::get_if<DrawLineOp>(&op)) {
    box = odb::Rect(l->p1, l->p2);
    pen = &l->pen;
  } else if (const auto* c = std::get_if<DrawCircleOp>(&op)) {
    box = odb::Rect(c->cx - c->r, c->cy - c->r, c->cx + c->r, c->cy + c->r);
    pen = &c->pen;
  } else if (const auto* x = std::get_if<DrawXOp>(&op)) {
    box = odb::Rect(
        x->cx - x->size, x->cy - x->size, x->cx + x->size, x->cy + x->size);
    pen = &x->pen;
  } else if (const auto* p = std::get_if<DrawPolygonOp>(&op)) {
    if (p->points.empty()) {
      return odb::Rect();
    }
    box.mergeInit();
    for (const odb::Point& point : p->points) {
      box.merge(point);
    }
    pen = &p->pen;
  } else {
    return std::nullopt;
  }
  // The pen's width, and a pixel each side for rounding.
  const double pen_px = pen->cosmetic ? std::max(1, pen->width)
                                      : std::max(1.0, pen->width * scale);
  const int margin = static_cast<int>(std::ceil((pen_px + 2) / scale));
  return odb::Rect(box.xMin() - margin,
                   box.yMin() - margin,
                   box.xMax() + margin,
                   box.yMax() + margin);
}

}  // namespace

void TileGenerator::drawImageOverlays(std::vector<unsigned char>& image,
                                      const int width,
                                      const int height,
                                      const double origin_x,
                                      const double top_y,
                                      const double scale,
                                      const ImageOverlays* overlays,
                                      const std::vector<TextLabel>& labels,
                                      utl::ThreadPool* pool,
                                      const int num_threads) const
{
  const odb::Rect bounds(saturatedDbu(std::floor(origin_x)),
                         saturatedDbu(std::floor(top_y - height / scale)),
                         saturatedDbu(std::ceil(origin_x + width / scale)),
                         saturatedDbu(std::ceil(top_y)));
  auto record = [&](const std::vector<ImagePass>& passes) {
    // Not culled below a pixel: Qt's cosmetic pen still marks a small object.
    WebPainter painter(bounds, scale, /*cull_subpixel=*/false);
    // Text a pass does not size itself comes out as Qt's default font does.
    painter.setFont(Painter::Font("sans-serif", kImageFontPx));
    for (const ImagePass& pass : passes) {
      painter.saveState();
      pass(painter);
      painter.restoreState();
    }
    return painter.takeOps();
  };
  std::vector<DrawOp> ops;
  std::vector<DrawOp> legend_ops;
  if (overlays != nullptr) {
    ops = record(overlays->passes);
    legend_ops = record(overlays->legends);
  }
  if (ops.empty() && labels.empty() && legend_ops.empty()) {
    return;
  }

  constexpr int kDim = kTileSizeInPixel;
  const int tiles_x = (width + kDim - 1) / kDim;
  const int tiles_y = (height + kDim - 1) / kDim;
  // The ops each tile can see, in drawing order.
  auto by_tile = [&](const std::vector<DrawOp>& list) {
    std::vector<std::vector<int>> tiles(static_cast<size_t>(tiles_x) * tiles_y);
    auto tile_of = [](const double px) {
      return static_cast<int>(std::floor(px / kDim));
    };
    for (int i = 0; std::cmp_less(i, list.size()); ++i) {
      int tx0 = 0;
      int tx1 = tiles_x - 1;
      int ty0 = 0;
      int ty1 = tiles_y - 1;
      if (const std::optional<odb::Rect> box = opBounds(list[i], scale)) {
        tx0 = std::max(tx0, tile_of((box->xMin() - origin_x) * scale));
        tx1 = std::min(tx1, tile_of((box->xMax() - origin_x) * scale));
        ty0 = std::max(ty0, tile_of((top_y - box->yMax()) * scale));
        ty1 = std::min(ty1, tile_of((top_y - box->yMin()) * scale));
      }
      for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
          tiles[(static_cast<size_t>(ty) * tiles_x) + tx].push_back(i);
        }
      }
    }
    return tiles;
  };
  const std::vector<std::vector<int>> ops_by_tile = by_tile(ops);
  const std::vector<std::vector<int>> legends_by_tile = by_tile(legend_ops);
  auto draw_tiles = [&](const int start, const int end) {
    std::vector<unsigned char> tile(4UL * kDim * kDim);
    for (int i = start; i < end; ++i) {
      if (ops_by_tile[i].empty() && legends_by_tile[i].empty()
          && labels.empty()) {
        continue;
      }
      const int ox = (i % tiles_x) * kDim;
      const int oy = (i / tiles_x) * kDim;
      std::ranges::fill(tile, 0);
      TileFrame frame;
      frame.origin_x = origin_x + ox / scale;
      frame.origin_y = top_y - (oy + kDim) / scale;
      frame.scale = scale;
      frame.cull
          = odb::Rect(saturatedDbu(std::floor(frame.origin_x)),
                      saturatedDbu(std::floor(frame.origin_y)),
                      saturatedDbu(std::ceil(frame.origin_x + kDim / scale)),
                      saturatedDbu(std::ceil(frame.origin_y + kDim / scale)));
      for (const int op : ops_by_tile[i]) {
        rasterizeWebPainterOp(tile, ops[op], frame, kDim);
      }
      drawTextLabels(tile, labels, frame);
      for (const int op : legends_by_tile[i]) {
        rasterizeWebPainterOp(tile, legend_ops[op], frame, kDim);
      }
      compositeTile(tile,
                    kDim,
                    image.data(),
                    width,
                    ox,
                    oy,
                    std::min(kDim, width - ox),
                    std::min(kDim, height - oy));
    }
  };
  parallelRanges(pool, num_threads, tiles_x * tiles_y, draw_tiles);
}

// RenderThread::setupIOPins: IO pin names only when the longest fits in the
// image's margin.  `scale` is image pixels per DBU, `tile_scale` the labels'.
bool TileGenerator::pinNamesFitImage(odb::dbBlock* block,
                                     const odb::Rect& area,
                                     const double scale,
                                     const double tile_scale) const
{
  const odb::Rect die = block->getDieArea();
  // In int64: an area up to INT_MAX wide can lie that far from the die.
  const int64_t margin = std::min({
      int64_t{die.xMin()} - area.xMin(),
      int64_t{area.xMax()} - die.xMax(),
      int64_t{die.yMin()} - area.yMin(),
      int64_t{area.yMax()} - die.yMax(),
  });
  const int view_dim = std::min(die.maxDXDY(), area.maxDXDY());
  const int marker = std::max(static_cast<int>(kPinMarkerSizeRatio * view_dim),
                              kMinPinMarkerSize);
  const double available_px = (margin - marker) * scale;
  if (available_px <= 0) {
    return false;
  }
  const auto font = fontAtlasGetFont(kPinLabelFontHeight);
  int widest = 0;
  for (odb::dbBTerm* bterm : block->getBTerms()) {
    widest = std::max(widest, font.textWidth(bterm->getName()));
  }
  return widest * scale / tile_scale <= available_px;
}

bool TileGenerator::shapesReady() const
{
  return search_->shapesReady();
}

/* static */
odb::Rect TileGenerator::toPixels(const TileFrame& frame, const odb::Rect& rect)
{
  return odb::Rect(std::floor(frame.pxX(rect.xMin())),
                   std::floor(frame.pxY(rect.yMin())),
                   std::ceil(frame.pxX(rect.xMax())),
                   std::ceil(frame.pxY(rect.yMax())));
}

// Default overlay pen width (3 CSS px) in this frame's pixels.  A fixed 3
// physical px is a third as thick, relative to everything else, on a 3x
// display.
static int penWidthCss(const TileFrame& frame)
{
  constexpr double kOverlayPenCssPx = 3.0;
  return std::max(
      1, static_cast<int>(std::lround(kOverlayPenCssPx * frame.px_per_css)));
}

// The tile origin in absolute (whole-design) pixel space, folded onto a
// `period`-pixel lattice.  Hatches and dot fills are phased off this so the
// pattern runs unbroken across a tile boundary, and they only ever use it
// modulo the period — so folding costs nothing and buys two things: the raw
// product overflows int at deep zoom (a DBU is worth thousands of pixels
// there), and the fold is non-negative, which keeps the phase right for a
// design whose bounds start left of the origin.
static int latticeAnchor(const double origin_dbu,
                         const double scale,
                         const int64_t period)
{
  const int64_t px = std::llround(origin_dbu * scale);
  return static_cast<int>(((px % period) + period) % period);
}

// Anchor for the FillPattern hatches.  kPatternLattice is a common multiple of
// every period in patternCovers(), so one fold serves them all.
static int patternAnchor(const double origin_dbu, const double scale)
{
  constexpr int64_t kPatternLattice = 24;
  return latticeAnchor(origin_dbu, scale, kPatternLattice);
}

// The device-pixel ratio range the renderer works in.  Mirrors quantizeDpr()
// in request_handler.cpp and tile-request.js, which already clamp whatever
// arrives over the wire; this restates the guarantee where the value is USED,
// so a caller reaching the generator by some other path cannot drive
// super_per_css toward zero.  Several derived quantities have no meaning at
// zero and some are outright unsafe: a zero font height, a zero hatch period,
// and latticeAnchor()'s modulo by that period.
static double effectiveDpr(const double dpr)
{
  if (!std::isfinite(dpr)) {
    return 1.0;
  }
  return std::clamp(dpr, 1.0, 3.0);
}

// The frame of tile (x, y) on the grid that divides `bounds` into steps of
// `tile_dbu_size`, drawn at `scale` pixels per DBU.  One definition shared by
// the layer, overlay and heat-map tile paths: the browser stacks those three on
// top of each other, so any disagreement here slides an overlay off the shapes
// it annotates.
static TileFrame tileFrame(const odb::Rect& bounds,
                           const int x,
                           const int y,
                           const double tile_dbu_size,
                           const double scale,
                           const double px_per_css = 1.0)
{
  TileFrame frame;
  frame.origin_x = bounds.xMin() + x * tile_dbu_size;
  frame.origin_y = bounds.yMin() + y * tile_dbu_size;
  frame.scale = scale;
  frame.px_per_css = px_per_css;
  // Query/clip window: the tile rounded OUTWARD to whole DBU, so a shape
  // reaching even fractionally into the tile is still found and drawn.
  frame.cull
      = odb::Rect(static_cast<int>(std::floor(frame.origin_x)),
                  static_cast<int>(std::floor(frame.origin_y)),
                  static_cast<int>(std::ceil(frame.origin_x + tile_dbu_size)),
                  static_cast<int>(std::ceil(frame.origin_y + tile_dbu_size)));
  return frame;
}

// Tiles are square; recover the side length from a packed RGBA buffer so the
// drawing primitives work at any resolution — 256 (dpr=1), 256*dpr, or a
// tile's drawing buffer with its apron.  Callers in a hot loop pass the
// precomputed dimension via the `dim` parameter to skip this.
static int bufferDim(const std::vector<unsigned char>& image)
{
  return static_cast<int>(std::lround(std::sqrt(image.size() / 4.0)));
}

void TileGenerator::setPixel(std::vector<unsigned char>& image,
                             const int x,
                             const int y,
                             const Color& c,
                             int dim) const
{
  if (dim < 0) {
    dim = bufferDim(image);
  }
  if (x < 0 || x >= dim || y < 0 || y >= dim) {
    return;
  }
  const int index = (y * dim + x) * 4;
  image[index + 0] = c.r;
  image[index + 1] = c.g;
  image[index + 2] = c.b;
  image[index + 3] = c.a;
}

namespace {

// FillPattern (color.h) is a web-local mirror of web::Painter::Brush so the
// tile server, the JS frontend and the Qt GUI all agree on the integer
// ordering the "pattern" request field carries.  Keep them locked together.
static_assert(static_cast<int>(FillPattern::kNone)
                      == static_cast<int>(web::Painter::Brush::kNone)
                  && static_cast<int>(FillPattern::kSolid)
                         == static_cast<int>(web::Painter::Brush::kSolid)
                  && static_cast<int>(FillPattern::kDiagonal)
                         == static_cast<int>(web::Painter::Brush::kDiagonal)
                  && static_cast<int>(FillPattern::kCross)
                         == static_cast<int>(web::Painter::Brush::kCross)
                  && static_cast<int>(FillPattern::kDots)
                         == static_cast<int>(web::Painter::Brush::kDots),
              "web::FillPattern must mirror web::Painter::Brush values");

// How the web layer tree groups a tech layer, mirroring the Qt GUI
// (displayControls.cpp).  Single source of truth shared by getLayers() (which
// includes everything except kSkip) and buildLayerHierarchy() (which routes
// each group to its own tree folder).
enum class LayerGroup
{
  kSkip,     // not shown in the web layer tree
  kRouting,  // routing/cut → main "Layers" group (backside split out there)
  kImplant,  // IMPLANT → "Implant" category
  kOther,    // MASTERSLICE/OVERLAP/other → "Other" category
};

LayerGroup classifyLayer(odb::dbTechLayer* layer)
{
  if (layer->getRoutingLevel() > 0
      || layer->getType() == odb::dbTechLayerType::CUT) {
    return LayerGroup::kRouting;
  }
  switch (layer->getType()) {
    case odb::dbTechLayerType::IMPLANT:
      return LayerGroup::kImplant;
    case odb::dbTechLayerType::MASTERSLICE:
    case odb::dbTechLayerType::OVERLAP:
    case odb::dbTechLayerType::NONE:
      return LayerGroup::kOther;
    default:
      return LayerGroup::kSkip;
  }
}

// Whether `pattern` paints the pixel at absolute coordinates (ax, ay).
// Coordinates are absolute (tile-local + tile origin) so adjacent tiles share
// one continuous lattice and the hatch never seams.  Same modulo-lattice trick
// the placement-blockage hash uses; periods chosen so layer fills read as a
// texture rather than solid.
// Non-negative remainder of v modulo a positive period.  One modulo plus a
// conditional (the remainder is only ever negative for negative v).
int wrapMod(const int v, const int period)
{
  const int r = v % period;
  return r < 0 ? r + period : r;
}

bool patternCovers(const FillPattern pattern, const int ax, const int ay)
{
  constexpr int kHatchPeriod = 8;  // pixels between hatch lines
  constexpr int kHatchWidth = 2;   // line thickness in pixels
  constexpr int kDotPeriod = 6;    // pixels between dots
  constexpr int kDotSize = 2;      // dot footprint in pixels
  switch (pattern) {
    case FillPattern::kNone:
      return false;
    case FillPattern::kSolid:
      return true;
    case FillPattern::kDiagonal:
      return wrapMod(ax + ay, kHatchPeriod) < kHatchWidth;
    case FillPattern::kCross:
      return wrapMod(ax, kHatchPeriod) < kHatchWidth
             || wrapMod(ay, kHatchPeriod) < kHatchWidth;
    case FillPattern::kDots:
      return wrapMod(ax, kDotPeriod) < kDotSize
             && wrapMod(ay, kDotPeriod) < kDotSize;
    case FillPattern::kDiagonalCross:
      // Qt's DiagCrossPattern: one-pixel lines in an 8x8 cell.
      return wrapMod(ax + ay, kHatchPeriod) == 0
             || wrapMod(ax - ay, kHatchPeriod) == 0;
  }
  return true;
}

// The fill a Painter brush asks for, as the Qt gui draws it.
FillPattern painterFill(const web::Painter::Brush style)
{
  if (style == web::Painter::Brush::kDiagonal) {
    return FillPattern::kDiagonalCross;
  }
  return static_cast<FillPattern>(style);
}

}  // namespace

void TileGenerator::fillPolygon(std::vector<unsigned char>& image,
                                const odb::Polygon& poly,
                                const TileFrame& frame,
                                const Color& color,
                                const bool blend,
                                const FillPattern pattern,
                                int dim) const
{
  // kNone paints nothing: skip all scanline setup and the pixel loop.
  if (pattern == FillPattern::kNone) {
    return;
  }
  // Tile origin in absolute pixel space, anchoring non-solid patterns.
  const int ox = patternAnchor(frame.origin_x, frame.scale);
  const int oy = patternAnchor(frame.origin_y, frame.scale);
  const auto& points = poly.getPoints();
  const int n = static_cast<int>(points.size());
  if (n < 3) {
    return;
  }
  if (dim < 0) {
    dim = bufferDim(image);
  }

  // Convert polygon points to pixel coordinates (floating point for precision).
  std::vector<double> px(n), py(n);
  for (int i = 0; i < n; ++i) {
    px[i] = frame.pxX(points[i].x());
    py[i] = frame.pxY(points[i].y());
  }

  // Compute pixel bounding box, clamped to tile.
  const double min_py = std::ranges::min(py);
  const double max_py = std::ranges::max(py);
  const int iy_min = std::max(0, static_cast<int>(min_py));
  const int iy_max = std::min(dim, static_cast<int>(std::ceil(max_py)));

  // Scanline fill: for each row, find edge intersections and fill between
  // pairs.
  std::vector<double> x_intercepts;
  for (int iy = iy_min; iy < iy_max; ++iy) {
    const double scanline = iy + 0.5;  // test at pixel center
    x_intercepts.clear();

    for (int i = 0, j = n - 1; i < n; j = i++) {
      // Skip degenerate (horizontal) edges and only process edges that
      // straddle the scanline.
      if ((py[i] <= scanline) == (py[j] <= scanline)) {
        continue;
      }
      const double x
          = px[i] + (scanline - py[i]) / (py[j] - py[i]) * (px[j] - px[i]);
      x_intercepts.push_back(x);
    }

    std::ranges::sort(x_intercepts);

    for (size_t k = 0; k + 1 < x_intercepts.size(); k += 2) {
      const int ix_min = std::max(0, static_cast<int>(x_intercepts[k]));
      const int ix_max
          = std::min(dim, static_cast<int>(std::ceil(x_intercepts[k + 1])));
      const int draw_y = dim - 1 - iy;
      for (int ix = ix_min; ix < ix_max; ++ix) {
        if (pattern != FillPattern::kSolid
            && !patternCovers(pattern, ix + ox, iy + oy)) {
          continue;
        }
        if (blend) {
          blendPixel(image, ix, draw_y, color, dim);
        } else {
          setPixel(image, ix, draw_y, color, dim);
        }
      }
    }
  }
}

odb::Rect TileGenerator::getFitBounds() const
{
  // Union of every reachable chiplet's die area AND, when it has any extent,
  // block bbox, in world coordinates.  This is what the client frames on, and
  // the rect Gui::saveImage frames.  It follows LayoutViewer::getBounds() in
  // the Qt GUI but for empty rects: that viewer starts from {0, 0, w, h} and
  // merges the bbox regardless, so its Fit always takes in the origin.
  //
  // The die area must be in the union: dbBlock::getBBox() covers the placed
  // SHAPES, not the die, so a design whose content sits in a corner of a much
  // larger die (one macro in an empty floorplan) would frame on the content
  // alone.
  odb::dbChip* root = getChip();
  if (!root) {
    return {};
  }
  odb::Rect bounds;
  bounds.mergeInit();
  for (const ChipletNode& node : chiplets()) {
    if (!node.block) {
      continue;
    }
    // A block with nothing in it reports an empty bbox at its origin.
    for (odb::Rect rect :
         {node.block->getBBox()->getBox(), node.block->getDieArea()}) {
      if (rect.area() > 0) {
        node.world_xfm.apply(rect);
        bounds.merge(rect);
      }
    }
  }
  // Nothing with an extent leaves bounds as mergeInit() made it.
  if (bounds.isInverted()) {
    return {};
  }
  return bounds;
}

odb::Rect TileGenerator::getBounds() const
{
  // getFitBounds() grown by the pin-label margin.  This rect georeferences the
  // tile grid, whose indices are clamped to it, so anything outside is never
  // rasterized at all and the die simply has no tiles (issue #11280) -- which
  // is why the labels that hang outward from the die edge need room here.
  //
  // Deliberately NOT the zoom-to-fit box: framing on the margin as well shrinks
  // the design in the viewport, and with the map resting on integer zoom levels
  // it can cost a whole level (issue #11338).  The client fits getFitBounds().
  odb::Rect bounds = getFitBounds();
  if (bounds == odb::Rect{} || pin_label_margin_dbu_ <= 0) {
    return bounds;
  }
  bounds.bloat(pin_label_margin_dbu_, bounds);
  return bounds;
}

int TileGenerator::getPinMaxSize() const
{
  odb::dbBlock* block = getBlock();
  if (!block) {
    return 0;
  }
  const odb::Rect die = block->getDieArea();
  const int die_max_dim = std::max(die.dx(), die.dy());
  return std::max(static_cast<int>(kPinMarkerSizeRatio * die_max_dim),
                  kMinPinMarkerSize);
}

std::vector<std::string> TileGenerator::getLayers() const
{
  // Collect the union of routing/cut layers from every tech reachable
  // through dbChipInst.  This makes layers exclusive to a chiplet's
  // tech show up in the web display-controls panel.  Names are
  // deduplicated; insertion order follows the layer enumeration order
  // of the first tech that contributes the layer.  The per-die rows come
  // from layer_hierarchy and paintOrderLayers(), not from this list.
  std::vector<std::string> layers;
  std::set<std::string> seen;
  odb::PtrSet<odb::dbTech> visited_techs;

  auto collectFromTech = [&](odb::dbTech* tech) {
    if (!tech || !visited_techs.insert(tech).second) {
      return;
    }
    for (odb::dbTechLayer* layer : tech->getLayers()) {
      // Include every layer the web tree shows (classifyLayer != kSkip) so the
      // flat list, layer_colors and the saveReport prerender cover the
      // Implant/Other categories too.
      if (classifyLayer(layer) == LayerGroup::kSkip) {
        continue;
      }
      const std::string name = layer->getName();
      if (seen.insert(name).second) {
        layers.push_back(name);
      }
    }
  };

  // Top-tech first so single-chip designs preserve the previous order.
  // In multi-tech (3DBlox) designs getTech() returns nullptr; the chiplets()
  // loop below contributes every layer through its own dbTech.
  collectFromTech(getTech());
  for (const ChipletNode& node : chiplets()) {
    if (node.chip) {
      collectFromTech(node.chip->getTech());
    }
    if (node.block) {
      for (odb::dbBlock* child : node.block->getChildren()) {
        collectFromTech(child->getTech());
      }
    }
  }
  return layers;
}

std::vector<PaintLayer> TileGenerator::paintOrderLayers() const
{
  // The same walk buildLayerSpec() does in display-controls.js, so a saved
  // image stacks the layers the way the screen does: child chiplets first,
  // then this die's own content — category folders and routing layers, both
  // reversed when the die is face-down.
  std::vector<PaintLayer> entries;

  struct NodeLayers
  {
    std::vector<std::string> routing;
    std::vector<std::string> backside;
    std::vector<std::string> implant;
    std::vector<std::string> other;
  };
  auto layersOf = [](const ChipletNode& node) {
    NodeLayers out;
    odb::dbTech* tech = node.chip ? node.chip->getTech() : nullptr;
    if (!tech) {
      return out;
    }
    for (odb::dbTechLayer* layer : tech->getLayers()) {
      switch (classifyLayer(layer)) {
        case LayerGroup::kRouting:
          (layer->isBackside() ? out.backside : out.routing)
              .push_back(layer->getName());
          break;
        case LayerGroup::kImplant:
          out.implant.push_back(layer->getName());
          break;
        case LayerGroup::kOther:
          out.other.push_back(layer->getName());
          break;
        case LayerGroup::kSkip:
          break;
      }
    }
    return out;
  };

  std::unordered_map<std::string, std::vector<const ChipletNode*>> children;
  const ChipletNode* root = nullptr;
  for (const ChipletNode& node : chiplets()) {
    if (node.parent_path.empty()) {
      root = &node;
    } else {
      children[node.parent_path].push_back(&node);
    }
  }
  if (!root) {
    return entries;
  }

  auto visit = [&](auto& self, const ChipletNode& node) -> void {
    if (const auto it = children.find(node.path); it != children.end()) {
      for (const ChipletNode* child : it->second) {
        self(self, *child);
      }
    }
    // Category folders (Backside/Implant/Other) first, then the routing
    // layers; a face-down die runs the whole stack the other way round.
    const NodeLayers layers = layersOf(node);
    const size_t first = entries.size();
    for (const auto* group :
         {&layers.backside, &layers.implant, &layers.other, &layers.routing}) {
      for (const std::string& name : *group) {
        entries.push_back({.layer = name, .chiplet = node.path});
      }
    }
    if (node.isFlipped()) {
      std::reverse(entries.begin() + static_cast<std::ptrdiff_t>(first),
                   entries.end());
    }
  };
  visit(visit, *root);
  return entries;
}

// Build per-layer colors that match web::DisplayControls::techInit.  The two
// must stay in sync so the GUI and web frontend show the same colors for the
// same design.  Walks every dbTechLayer in tech order (not just routing/cut)
// because the random fallback shares one PRNG and the iteration order is what
// determines which layer gets which random color.
static odb::PtrMap<odb::dbTechLayer, Color> buildLayerColorMap(
    odb::dbTech* tech)
{
  odb::PtrMap<odb::dbTechLayer, Color> colors;
  if (!tech) {
    return colors;
  }

  // From http://vrl.cs.brown.edu/color seeded with #00F, #F00, #0D0
  static constexpr std::array<Color, 14> kMetalColors = {{
      // NOLINTBEGIN(modernize-use-designated-initializers)
      {0, 0, 254, 180},
      {254, 0, 0, 180},
      {9, 221, 0, 180},
      {190, 244, 81, 180},
      {222, 33, 96, 180},  // Metal 5
      {32, 216, 253, 180},
      {253, 108, 160, 180},
      {117, 63, 194, 180},
      {128, 155, 49, 180},
      {234, 63, 252, 180},  // Metal 10
      {9, 96, 19, 180},
      {214, 120, 239, 180},
      {192, 222, 164, 180},
      {110, 68, 107, 180},  // Metal 14
                            // NOLINTEND(modernize-use-designated-initializers)
  }};
  static constexpr std::array<Color, 14> kCutColors = {{
      // NOLINTBEGIN(modernize-use-designated-initializers)
      {126, 126, 255, 180},
      {255, 126, 126, 180},
      {4, 110, 0, 180},
      {95, 122, 40, 180},
      {111, 17, 48, 180},  // Cut 5
      {16, 108, 126, 180},
      {126, 54, 80, 180},
      {58, 32, 97, 180},
      {225, 255, 136, 180},
      {117, 32, 126, 180},  // Cut 10
      {18, 192, 38, 180},
      {107, 60, 119, 180},
      {96, 111, 82, 180},
      {220, 136, 214, 180},  // Cut 14
                             // NOLINTEND(modernize-use-designated-initializers)
  }};

  std::mt19937 rng(1);
  auto random_color = [&rng]() {
    const int blue = 50 + rng() % 200;
    const int green = 50 + rng() % 200;
    const int red = 50 + rng() % 200;
    return Color{.r = static_cast<unsigned char>(red),
                 .g = static_cast<unsigned char>(green),
                 .b = static_cast<unsigned char>(blue),
                 .a = 180};
  };

  size_t metal = 0;
  size_t via = 0;
  for (odb::dbTechLayer* layer : tech->getLayers()) {
    Color c;
    if (layer->isBackside()) {
      c = random_color();
    } else {
      const odb::dbTechLayerType type = layer->getType();
      if (type == odb::dbTechLayerType::ROUTING) {
        c = (metal < kMetalColors.size()) ? kMetalColors[metal++]
                                          : random_color();
      } else if (type == odb::dbTechLayerType::CUT) {
        // GUI: a CUT layer that appears before any ROUTING layer gets a random
        // color so cuts don't claim the metal palette slots.
        c = (via < kCutColors.size() && metal != 0) ? kCutColors[via++]
                                                    : random_color();
      } else {
        c = random_color();
      }
    }
    colors[layer] = c;
  }
  return colors;
}

void TileGenerator::clearOverlayCaches() const
{
  {
    std::lock_guard lock(heatmap_mutex_);
    heatmaps_.clear();
  }
  std::lock_guard lock(overlay_cache_mutex_);
  dropOverlayCaches();
}

// Caller holds overlay_cache_mutex_.  All of these caches are derived from the
// same design state and are invalidated as a unit, so one recorded revision
// covers them.
void TileGenerator::dropOverlayCaches() const
{
  bpin_ap_cache_.clear();
  gcell_x_cache_.clear();
  gcell_y_cache_.clear();
  default_module_colors_ = nullptr;
  default_group_colors_ = nullptr;
}

// Caller holds overlay_cache_mutex_.  `rev` must have been read BEFORE the lock
// was taken, so an edit landing while a cache is being built leaves the
// recorded revision behind the live one and the next call rebuilds — the same
// ordering geomCache() relies on.
void TileGenerator::dropOverlayCachesIfStale(const uint64_t rev) const
{
  if (overlay_cache_revision_ != rev) {
    dropOverlayCaches();
    overlay_cache_revision_ = rev;
  }
}

TileGenerator::OwnerColorMap TileGenerator::defaultModuleColors() const
{
  odb::dbBlock* block = getBlock();
  if (block == nullptr) {
    return nullptr;
  }
  const uint64_t rev = search_->revision();
  std::scoped_lock lock(overlay_cache_mutex_);
  dropOverlayCachesIfStale(rev);
  if (!default_module_colors_) {
    HierarchyResult result = HierarchyReport(block, sta_).getReport();
    default_module_colors_ = std::make_shared<const std::map<uint32_t, Color>>(
        computeDefaultModuleColors(result));
    // A flat design's palette is keyed by name group, which the renderer only
    // resolves through this mapping.
    if (result.name_grouped) {
      search_->setInstGroups(block,
                             std::make_shared<const std::vector<uint32_t>>(
                                 std::move(result.inst_group)),
                             rev);
    }
  }
  return default_module_colors_;
}

TileGenerator::OwnerColorMap TileGenerator::defaultGroupColors() const
{
  odb::dbBlock* block = getBlock();
  if (block == nullptr) {
    return nullptr;
  }
  const uint64_t rev = search_->revision();
  std::scoped_lock lock(overlay_cache_mutex_);
  dropOverlayCachesIfStale(rev);
  if (!default_group_colors_) {
    default_group_colors_ = std::make_shared<const std::map<uint32_t, Color>>(
        computeDefaultGroupColors(GroupReport(block).getReport()));
  }
  return default_group_colors_;
}

TileGenerator::BpinApList TileGenerator::bpinAccessPoints(
    odb::dbBlock* block) const
{
  const uint64_t rev = search_->revision();
  std::scoped_lock lock(overlay_cache_mutex_);
  dropOverlayCachesIfStale(rev);
  auto [it, inserted] = bpin_ap_cache_.try_emplace(block);
  if (inserted) {
    auto aps = std::make_shared<std::vector<BpinAp>>();
    for (odb::dbBTerm* term : block->getBTerms()) {
      for (odb::dbBPin* pin : term->getBPins()) {
        for (odb::dbAccessPoint* ap : pin->getAccessPoints()) {
          if (ap) {
            aps->push_back({ap->getPoint(),
                            ap->getLayer(),
                            term->getNet(),
                            ap->hasAccess()});
          }
        }
      }
    }
    it->second = std::move(aps);
  }
  return it->second;
}

// Shared body of gcellGridX/Y.  `fill` copies one axis out of the block's grid;
// a pointer-to-member would be ambiguous, dbGCellGrid::getGridX/Y each having a
// second, reference-returning overload.
TileGenerator::GridList TileGenerator::gcellGrid(
    odb::PtrMap<odb::dbBlock, GridList>& cache,
    odb::dbBlock* block,
    const std::function<void(odb::dbGCellGrid*, std::vector<int>&)>& fill) const
{
  const uint64_t rev = search_->revision();
  std::scoped_lock lock(overlay_cache_mutex_);
  dropOverlayCachesIfStale(rev);
  auto [it, inserted] = cache.try_emplace(block);
  if (inserted) {
    auto grid_lines = std::make_shared<std::vector<int>>();
    if (odb::dbGCellGrid* grid = block->getGCellGrid()) {
      fill(grid, *grid_lines);  // sorted ascending by odb
    }
    it->second = std::move(grid_lines);
  }
  return it->second;
}

TileGenerator::GridList TileGenerator::gcellGridX(odb::dbBlock* block) const
{
  return gcellGrid(gcell_x_cache_, block, [](auto* grid, auto& out) {
    grid->getGridX(out);
  });
}

TileGenerator::GridList TileGenerator::gcellGridY(odb::dbBlock* block) const
{
  return gcellGrid(gcell_y_cache_, block, [](auto* grid, auto& out) {
    grid->getGridY(out);
  });
}

const odb::PtrMap<odb::dbTechLayer, Color>& TileGenerator::getLayerColorMap(
    odb::dbTech* req_tech) const
{
  std::lock_guard lock(layer_colors_mutex_);
  // In multi-tech databases db_->getTech() throws ODB-0432, so resolve the
  // single tech via getTechs() instead.  When no caller-supplied tech and
  // more than one is loaded, return an empty map: per-tech color lookups go
  // through the explicit-tech overload (see buildLayerHierarchy).
  odb::dbTech* tech = req_tech;
  if (!tech) {
    auto techs = db_->getTechs();
    if (techs.size() == 1) {
      tech = *techs.begin();
    }
  }
  auto [it, inserted] = layer_colors_by_tech_.try_emplace(tech);
  if (inserted) {
    it->second = buildLayerColorMap(tech);
  }
  return it->second;
}

std::shared_ptr<const TileGenerator::GeomCache> TileGenerator::buildGeomCache()
    const
{
  auto cache = std::make_shared<GeomCache>();

  // Master OBS and pin geometry, bucketed by the layer each box/polygon sits
  // on.  Collects exactly the sources the per-instance render pass draws, so a
  // (layer, master) pair absent from the map provably has nothing to draw.
  for (odb::dbLib* lib : db_->getLibs()) {
    for (odb::dbMaster* master : lib->getMasters()) {
      for (odb::dbPolygon* poly_obs : master->getPolygonObstructions()) {
        if (odb::dbTechLayer* lyr = poly_obs->getTechLayer()) {
          cache->master_geom[lyr][master].obs_polys.push_back(
              poly_obs->getPolygon());
        }
      }
      for (odb::dbBox* obs : master->getObstructions(false)) {
        if (odb::dbTechLayer* lyr = obs->getTechLayer()) {
          cache->master_geom[lyr][master].obs_boxes.push_back(obs->getBox());
        }
      }
      for (odb::dbMTerm* mterm : master->getMTerms()) {
        PinLabel label{.name = mterm->getName(), .bbox = {}, .boxes = {}};
        label.bbox.mergeInit();
        for (odb::dbMPin* mpin : mterm->getMPins()) {
          for (odb::dbPolygon* poly_geom : mpin->getPolygonGeometry()) {
            if (odb::dbTechLayer* lyr = poly_geom->getTechLayer()) {
              cache->master_geom[lyr][master].pin_polys.push_back(
                  poly_geom->getPolygon());
            }
          }
          for (odb::dbBox* geom : mpin->getGeometry(false)) {
            odb::dbTechLayer* lyr = geom->getTechLayer();
            if (!lyr) {
              continue;
            }
            cache->master_geom[lyr][master].pin_boxes.push_back(geom->getBox());
          }
          for (odb::dbBox* geom : mpin->getGeometry()) {
            if (odb::dbTechLayer* lyr = geom->getTechLayer()) {
              label.boxes.emplace_back(geom->getBox(), lyr);
              label.bbox.merge(geom->getBox());
            }
          }
        }
        if (!label.boxes.empty()) {
          cache->pin_labels[master].push_back(std::move(label));
        }
      }
    }
  }

  // Via masters.  dbSBox reports its master as either a dbTechVia (tech-wide)
  // or a dbVia (per block), so both are collected into one map keyed by the
  // common dbObject base.
  auto add_via_boxes = [&cache](odb::dbObject* via_master,
                                const odb::dbSet<odb::dbBox>& boxes) {
    for (odb::dbBox* box : boxes) {
      if (odb::dbTechLayer* lyr = box->getTechLayer()) {
        cache->via_boxes[lyr][via_master].push_back(box->getBox());
      }
    }
  };
  for (odb::dbTech* tech : db_->getTechs()) {
    for (odb::dbTechVia* via : tech->getVias()) {
      add_via_boxes(via, via->getBoxes());
    }
  }
  // One node per dbChipInst, so every instance of a shared master chip reports
  // the same block.  Visit each block once: appending a via's boxes again per
  // instance would leave duplicates for the render pass to redraw, once per
  // instance of the chiplet.
  std::unordered_set<odb::dbBlock*> seen_blocks;
  for (const ChipletNode& node : chiplets()) {
    if (!node.block || !seen_blocks.insert(node.block).second) {
      continue;
    }
    for (odb::dbVia* via : node.block->getVias()) {
      add_via_boxes(via, via->getBoxes());
    }
  }

  return cache;
}

std::shared_ptr<const TileGenerator::GeomCache> TileGenerator::geomCache() const
{
  // Read both keys before building so an edit landing mid-build leaves the
  // recorded values behind the live ones, and the next call rebuilds.
  const uint64_t rev = search_->revision();
  // Creating a dbChipInst fires no block callback, so it cannot move
  // Search::revision() — but it does make an already-populated block's vias
  // newly reachable, which is exactly what via_boxes is keyed off.  Every other
  // source of new geometry reaches revision() transitively: a dbVia or dbMaster
  // only becomes drawable once an sbox or instance references it, and those do
  // notify.  chipletsGeneration() closes that one gap.
  const uint64_t chiplet_generation = chipletsGeneration();
  std::lock_guard lock(geom_cache_mutex_);
  if (!geom_cache_ || geom_cache_revision_ != rev
      || geom_cache_chiplet_generation_ != chiplet_generation) {
    geom_cache_ = buildGeomCache();
    geom_cache_revision_ = rev;
    geom_cache_chiplet_generation_ = chiplet_generation;
  }
  return geom_cache_;
}

std::shared_ptr<const TileGenerator::LayerExtents>
TileGenerator::buildLayerExtents() const
{
  auto extents = std::make_shared<LayerExtents>();
  extents->bounds = getBounds();
  const std::vector<ChipletNode>& nodes = chiplets();
  // Several dies go in `chiplets`, outline included: the render pass draws
  // each die's outline on every layer only then.
  const bool multi_die = nodes.size() > 1;

  const std::shared_ptr<const GeomCache> geom = geomCache();

  auto merge
      = [](std::optional<odb::Rect>& acc, const std::optional<odb::Rect>& r) {
          if (!r) {
            return;
          }
          if (acc) {
            acc->merge(*r);
          } else {
            acc = r;
          }
        };

  // One block's layers in its own frame.
  auto local_layers = [&](odb::dbBlock* block, odb::dbTech* tech) {
    // The per-instance pass draws master pins and obstructions on any layer a
    // master has them on.  Every instance's bbox is a superset of where those
    // can land, and costs nothing to read from the rtree.
    const std::optional<odb::Rect> inst_bounds = search_->instBounds(block);
    std::map<std::string, LayerExtents::Extent> layers;
    for (odb::dbTechLayer* layer : tech->getLayers()) {
      LayerExtents::Extent extent;
      extent.shapes = search_->shapeBounds(block, layer);
      // Special-net via enclosures, which the render pass finds by searching
      // the cut layers directly above and below a routing layer.
      if (layer->getType() == odb::dbTechLayerType::ROUTING
          && geom->via_boxes.contains(layer)) {
        for (odb::dbTechLayer* cut :
             {layer->getLowerLayer(), layer->getUpperLayer()}) {
          if (cut && cut->getType() == odb::dbTechLayerType::CUT) {
            merge(extent.shapes, search_->snetViaBounds(block, cut));
          }
        }
      }
      if (const auto it = geom->master_geom.find(layer);
          it != geom->master_geom.end()) {
        bool has_pins = false;
        bool has_obs = false;
        for (const auto& [master, mg] : it->second) {
          has_pins |= !mg.pin_boxes.empty() || !mg.pin_polys.empty();
          has_obs |= !mg.obs_boxes.empty() || !mg.obs_polys.empty();
        }
        if (has_pins) {
          extent.inst_pins = inst_bounds;
        }
        if (has_obs) {
          extent.blockages = inst_bounds;
        }
      }
      extent.routing_obstructions = search_->obstructionBounds(block, layer);
      extent.fills = search_->fillBounds(block, layer);
      layers[layer->getName()] = extent;
    }
    return layers;
  };

  auto to_world = [](std::map<std::string, LayerExtents::Extent> layers,
                     const odb::dbTransform& xfm) {
    for (auto& [name, extent] : layers) {
      for (std::optional<odb::Rect>* r : {&extent.shapes,
                                          &extent.inst_pins,
                                          &extent.blockages,
                                          &extent.routing_obstructions,
                                          &extent.fills}) {
        if (*r) {
          xfm.apply(**r);
        }
      }
    }
    return layers;
  };

  // kInstLabelsLayer: instance boxes by size class, k = floor(log2) of the
  // longest side; each class then takes in every larger one.  A class's box
  // is a bbox, which a 90-degree transform maps to the bbox of the moved boxes.
  auto add_class =
      [](std::map<int, odb::Rect>& classes, const int k, const odb::Rect& box) {
        const auto [it, added] = classes.try_emplace(k, box);
        if (!added) {
          it->second.merge(box);
        }
      };
  auto local_classes = [&](odb::dbBlock* block) {
    std::map<int, odb::Rect> classes;
    for (odb::dbInst* inst : block->getInsts()) {
      const odb::Rect box = inst->getBBox()->getBox();
      const int side = std::max(box.dx(), box.dy());
      if (side <= 0) {
        continue;
      }
      add_class(classes, std::bit_width(static_cast<unsigned>(side)) - 1, box);
    }
    return classes;
  };

  // Dies that share a master block share its local extents and classes.
  struct LocalExtents
  {
    std::map<std::string, LayerExtents::Extent> layers;
    std::map<int, odb::Rect> classes;
  };
  odb::PtrMap<odb::dbBlock, LocalExtents> by_block;
  std::map<int, odb::Rect> by_class;  // world DBU
  for (const ChipletNode& node : nodes) {
    if (!node.block || !node.chip || !node.chip->getTech()) {
      continue;
    }
    odb::dbBlock* block = node.block;
    auto local = by_block.find(block);
    if (local == by_block.end()) {
      local = by_block
                  .emplace(block,
                           LocalExtents{.layers = local_layers(
                                            block, node.chip->getTech()),
                                        .classes = local_classes(block)})
                  .first;
    }
    extents->supported = true;
    if (multi_die) {
      LayerExtents::ChipletExtents& die = extents->chiplets[node.path];
      die.layers = to_world(local->second.layers, node.world_xfm);
      const odb::Polygon die_area = block->getDieAreaPolygon();
      const std::vector<odb::Point>& pts = die_area.getPoints();
      for (size_t i = 0; i < pts.size(); ++i) {
        const odb::Point& next = pts[(i + 1) % pts.size()];
        // A closed ring repeats its first point.
        if (pts[i] == next) {
          continue;
        }
        odb::Rect edge(pts[i], next);
        node.world_xfm.apply(edge);
        die.outline.push_back(edge);
      }
    } else {
      extents->layers = to_world(local->second.layers, node.world_xfm);
    }
    for (const auto& [k, local_box] : local->second.classes) {
      odb::Rect box = local_box;
      node.world_xfm.apply(box);
      add_class(by_class, k, box);
    }
  }
  if (!by_class.empty()) {
    LayerExtents::SizedExtent labels{.min_css_px = kMinLabelCssPx,
                                     .by_size = {}};
    std::optional<odb::Rect> larger;
    labels.by_size.emplace_back(by_class.rbegin()->first + 1, std::nullopt);
    for (int k = by_class.rbegin()->first; k >= by_class.begin()->first; --k) {
      if (const auto it = by_class.find(k); it != by_class.end()) {
        merge(larger, it->second);
      }
      labels.by_size.emplace_back(k, larger);
    }
    std::ranges::reverse(labels.by_size);
    extents->inst_labels = std::move(labels);
  }
  return extents;
}

std::shared_ptr<const TileGenerator::LayerExtents> TileGenerator::layerExtents()
    const
{
  // Keys read before building, as in geomCache(): an edit landing mid-build
  // leaves them behind the live values and the next call rebuilds.
  const uint64_t rev = search_->revision();
  const uint64_t chiplet_generation = chipletsGeneration();
  const odb::Rect bounds = getBounds();
  std::lock_guard lock(layer_extents_mutex_);
  if (!layer_extents_ || layer_extents_revision_ != rev
      || layer_extents_chiplet_generation_ != chiplet_generation
      || layer_extents_->bounds != bounds) {
    layer_extents_ = buildLayerExtents();
    layer_extents_revision_ = rev;
    layer_extents_chiplet_generation_ = chiplet_generation;
  }
  return layer_extents_;
}

namespace {

// The extent sources a visibility flag gates, by flag name: what layer_extents
// reports under "gated" and what the skip test checks.
using GatedExtent = std::pair<
    const char*,
    std::optional<odb::Rect> TileGenerator::LayerExtents::Extent::*>;
constexpr std::array<GatedExtent, 4> kGatedExtents{{
    {"inst_pins", &TileGenerator::LayerExtents::Extent::inst_pins},
    {"blockages", &TileGenerator::LayerExtents::Extent::blockages},
    {"routing_obstructions",
     &TileGenerator::LayerExtents::Extent::routing_obstructions},
    {"fills", &TileGenerator::LayerExtents::Extent::fills},
}};

}  // namespace

bool TileGenerator::rowMayDraw(const LayerExtents& extents,
                               const PaintLayer& entry,
                               const odb::Rect& tile,
                               const TileVisibility& vis)
{
  // Mirrors LayerExtents.mayHaveContent in layer-extents.js.
  if (!extents.supported || entry.chiplet.empty() || vis.tracks_pref
      || vis.tracks_non_pref || vis.debug || vis.debug_renderers) {
    return true;
  }
  const std::map<std::string, LayerExtents::Extent>* layers = &extents.layers;
  if (!extents.chiplets.empty()) {
    const auto die = extents.chiplets.find(entry.chiplet);
    if (die == extents.chiplets.end()) {
      return true;
    }
    if (std::ranges::any_of(die->second.outline, [&tile](const odb::Rect& e) {
          return e.intersects(tile);
        })) {
      return true;
    }
    layers = &die->second.layers;
  }
  const auto it = layers->find(entry.layer);
  if (it == layers->end()) {
    return true;
  }
  const LayerExtents::Extent& extent = it->second;
  const auto touches = [&tile](const std::optional<odb::Rect>& r) {
    return r && r->intersects(tile);
  };
  return touches(extent.shapes)
         || std::ranges::any_of(kGatedExtents, [&](const GatedExtent& gated) {
              return vis.flag(gated.first).value_or(true)
                     && touches(extent.*gated.second);
            });
}

odb::Rect TileGenerator::tileWorldRect(const odb::Rect& bounds,
                                       const int z,
                                       const int x,
                                       const int y)
{
  const double side
      = static_cast<double>(bounds.maxDXDY()) / (1 << std::max(0, z));
  odb::Rect rect = tileFrame(bounds, x, y, side, /*scale=*/1.0).cull;
  // 1/16 of a tile, as TILE_MARGIN in layer-extents.js.
  rect.bloat(static_cast<int>(std::ceil(side / 16)), rect);
  return rect;
}

std::vector<std::string> TileGenerator::getSites() const
{
  std::set<std::string> seen;
  std::vector<std::string> sites;
  odb::dbBlock* block = getBlock();
  if (!block) {
    return sites;
  }
  for (odb::dbRow* row : block->getRows()) {
    odb::dbSite* site = row->getSite();
    if (site && seen.insert(site->getName()).second) {
      sites.push_back(site->getName());
    }
  }
  return sites;
}

TileGenerator::SnapResult TileGenerator::snapAt(
    const int dbu_x,
    const int dbu_y,
    const int search_radius,
    const int point_snap_threshold,
    const bool horizontal,
    const bool vertical,
    const TileVisibility& vis,
    const std::set<std::string>& visible_layers) const
{
  odb::dbBlock* block = getBlock();
  if (!block) {
    return {};
  }
  auto sr = search_->searchNearestEdge(block,
                                       odb::Point(dbu_x, dbu_y),
                                       search_radius,
                                       point_snap_threshold,
                                       horizontal,
                                       vertical,
                                       vis,
                                       visible_layers);
  SnapResult result;
  result.edge = sr.edge;
  result.distance = sr.distance;
  result.found = sr.found;
  return result;
}

std::vector<SelectionResult> TileGenerator::selectFromRenderers(
    const odb::Rect& region,
    const TileVisibility& vis,
    const std::set<std::string>& visible_layers) const
{
  std::vector<SelectionResult> results;
  // Held across the whole walk: Qt issues the per-layer calls and the final
  // nullptr one as one sequence, and gpl::select mutates renderer state, so
  // two clients picking at once must not interleave.
  const std::lock_guard<std::mutex> lock(rendererHooksMutex());
  const auto& select = rendererHooks().select;
  if (!select) {
    return results;
  }

  // Reverse layer order, and only layers that are both visible and
  // selectable: LayoutViewer::selectAt walks `rev_layers` under exactly those
  // two conditions.  Names are deduplicated across techs the way getLayers()
  // merges them, so a layer name shared by two chiplet techs is offered once.
  std::set<std::string> asked;
  for (odb::dbTech* tech : db_->getTechs()) {
    // dbSet has no reverse iterator, so materialize and walk backwards.
    std::vector<odb::dbTechLayer*> layers;
    for (odb::dbTechLayer* layer : tech->getLayers()) {
      layers.push_back(layer);
    }
    for (odb::dbTechLayer* layer : std::ranges::reverse_view(layers)) {
      const std::string name = layer->getName();
      if (!asked.insert(name).second) {
        continue;
      }
      // An empty visible_layers set means the client sent no layer list, in
      // which case nothing is filtered (same reading as the searches below).
      if (!visible_layers.empty() && !visible_layers.contains(name)) {
        continue;
      }
      if (!vis.isLayerSelectable(name)) {
        continue;
      }
      select(layer, region, results);
    }
  }
  // The layer-independent pass, last: psm::DebugGui::select clears its
  // selection state here, so anything it collected per layer must already be
  // in `results`.
  select(nullptr, region, results);
  return results;
}

std::vector<SelectionResult> TileGenerator::selectAt(
    const int dbu_x,
    const int dbu_y,
    const int zoom,
    const TileVisibility& vis,
    const std::set<std::string>& visible_layers)
{
  std::vector<SelectionResult> results;
  odb::dbChip* root = getChip();
  if (!root) {
    return results;
  }
  // Compute a search margin of 2 pixels at the current zoom level.
  // This accounts for coordinate conversion rounding between the client's
  // Leaflet CRS.Simple coordinates and the server's DBU space.
  const int num_tiles = 1 << std::max(0, zoom);
  const int margin
      = std::max(1, getBounds().maxDXDY() / (kTileSizeInPixel * num_tiles) * 2);
  const double dbu_per_micron = db_->getDbuPerMicron();
  debugPrint(logger_,
             utl::WEB,
             "select",
             1,
             "selectAt um=({},{}) zoom={} margin_um={}",
             dbuToMicronString(dbu_x, dbu_per_micron),
             dbuToMicronString(dbu_y, dbu_per_micron),
             zoom,
             dbuToMicronString(margin, dbu_per_micron));

  odb::PtrSet<odb::dbNet> seen_nets;

  // Renderer::select, before the odb searches — the order Qt uses, so a
  // renderer's own object wins a click over whatever geometry lies under it.
  // Kept in its own vector because the sort at the end of this function
  // deliberately promotes instances, which would bury these.
  const odb::Rect click_region(
      dbu_x - margin, dbu_y - margin, dbu_x + margin, dbu_y + margin);
  std::vector<SelectionResult> renderer_results
      = selectFromRenderers(click_region, vis, visible_layers);

  // Iterate every chiplet so clicks inside a translated/rotated
  // dbChipInst land on the right object.  We map the world click into
  // the chiplet's local frame using the inverse of world_xfm so that
  // R90/R180/R270/mirrored chiplets work the same as R0 ones.
  for (const ChipletNode& node : chiplets()) {
    if (!vis.isChipletVisible(node.path)) {
      continue;
    }
    odb::dbBlock* block = node.block;
    if (!block || !node.chip) {
      continue;
    }
    odb::dbTech* tech = node.chip->getTech();
    if (!tech) {
      continue;
    }
    odb::dbTransform inv_xfm = node.world_xfm;
    inv_xfm.invert();
    odb::Point click_pt(dbu_x, dbu_y);
    inv_xfm.apply(click_pt);
    const int local_x = click_pt.x();
    const int local_y = click_pt.y();
    const int x_lo = local_x - margin;
    const int y_lo = local_y - margin;
    const int x_hi = local_x + margin;
    const int y_hi = local_y + margin;

    // Map a local-frame rect back to world coordinates for the result
    // bbox.  dbTransform::apply(Rect&) returns the axis-aligned
    // bounding box of the rotated rect, which is what the frontend
    // wants for zoom-to-bbox.
    auto toWorld = [&](odb::Rect r) {
      node.world_xfm.apply(r);
      return r;
    };

    // Search instances in this chiplet's block — require both visible
    // and selectable.
    for (odb::dbInst* inst :
         search_->searchInsts(block, x_lo, y_lo, x_hi, y_hi)) {
      const odb::Rect bbox = inst->getBBox()->getBox();
      if (bbox.intersects(click_pt) && vis.isInstVisible(inst, sta_)
          && vis.isInstSelectable(inst, sta_)) {
        std::string label = inst->getName();
        if (!node.path.empty() && node.inst != nullptr) {
          std::string prefixed = node.path;
          prefixed += '/';
          prefixed += label;
          label = std::move(prefixed);
        }
        results.push_back(
            {inst, label, "Inst", toWorld(bbox), node.world_xfm, true});
      }
    }

    // Search nets via routing shapes on each layer.
    for (odb::dbTechLayer* layer : tech->getLayers()) {
      if (layer->getRoutingLevel() <= 0
          && layer->getType() != odb::dbTechLayerType::CUT) {
        continue;
      }
      const std::string name = layer->getName();
      if (!visible_layers.empty() && !visible_layers.contains(name)) {
        continue;
      }
      if (vis.isLayerHiddenOn(node.path, name)
          || !vis.isLayerSelectableOn(node.path, name)) {
        continue;
      }

      // Regular routing shapes (wires, vias) and BTerm shapes.
      // Picks require both visible and selectable: routing segments/vias
      // have no dedicated selectable flag (Qt parity — clicks resolve
      // through the net), so the net's own selectability gates the
      // result.  BTerm picks gate on the dedicated `pins_selectable`
      // flag.
      if (vis.routing || vis.pins) {
        for (const auto& shape :
             search_->searchBoxShapes(block, layer, x_lo, y_lo, x_hi, y_hi)) {
          const auto type = std::get<1>(shape);
          if (type == Search::kBterm && (!vis.pins || !vis.pins_selectable)) {
            continue;
          }
          if (type == Search::kWire && !(vis.routing && vis.routing_segments)) {
            continue;
          }
          if (type == Search::kVia && !(vis.routing && vis.routing_vias)) {
            continue;
          }
          odb::dbNet* net = std::get<2>(shape);
          if (seen_nets.contains(net)) {
            continue;
          }
          const odb::Rect& box = std::get<0>(shape);
          if (box.intersects(click_pt) && vis.isNetVisible(net)
              && vis.isNetSelectable(net)) {
            seen_nets.insert(net);
            results.push_back({net,
                               net->getName(),
                               "Net",
                               toWorld(net->getTermBBox()),
                               node.world_xfm,
                               false});
          }
        }
      }

      // Special net vias
      if (vis.special_nets && vis.srouting_vias) {
        for (const auto& shape : search_->searchSNetViaShapes(
                 block, layer, x_lo, y_lo, x_hi, y_hi)) {
          odb::dbNet* net = std::get<1>(shape);
          if (seen_nets.contains(net)) {
            continue;
          }
          const odb::Rect box = std::get<0>(shape)->getBox();
          if (box.intersects(click_pt) && vis.isNetVisible(net)
              && vis.isNetSelectable(net)) {
            seen_nets.insert(net);
            results.push_back({net,
                               net->getName(),
                               "Net",
                               toWorld(net->getTermBBox()),
                               node.world_xfm,
                               false});
          }
        }
      }

      // Special net shapes (segments/straps)
      if (vis.special_nets && vis.srouting_segments) {
        for (const auto& shape :
             search_->searchSNetShapes(block, layer, x_lo, y_lo, x_hi, y_hi)) {
          odb::dbNet* net = std::get<2>(shape);
          if (seen_nets.contains(net)) {
            continue;
          }
          const odb::Rect box = std::get<0>(shape)->getBox();
          if (box.intersects(click_pt) && vis.isNetVisible(net)
              && vis.isNetSelectable(net)) {
            seen_nets.insert(net);
            results.push_back({net,
                               net->getName(),
                               "Net",
                               toWorld(net->getTermBBox()),
                               node.world_xfm,
                               false});
          }
        }
      }
    }
  }

  // Sort instances by area descending so larger instances (macros) come
  // first; nets keep their per-chiplet insertion order behind insts.
  std::ranges::stable_sort(results, [](const auto& a, const auto& b) {
    if (a.is_inst != b.is_inst) {
      return a.is_inst;
    }
    return a.bbox.area() > b.bbox.area();
  });

  // Renderer hits go in front of the sorted design objects, as in Qt.
  if (!renderer_results.empty()) {
    results.insert(results.begin(),
                   std::make_move_iterator(renderer_results.begin()),
                   std::make_move_iterator(renderer_results.end()));
  }

  debugPrint(
      logger_,
      utl::WEB,
      "select",
      1,
      "  selected={} (insts={}, nets={})",
      results.size(),
      std::ranges::count_if(results, [](const auto& r) { return r.is_inst; }),
      seen_nets.size());
  return results;
}

odb::dbBlock* TileGenerator::getBlock() const
{
  odb::dbChip* chip = db_->getChip();
  return chip ? chip->getBlock() : nullptr;
}

namespace {

// Recursive helper for collectChiplets.  Records the current chip,
// then recurses into each dbChipInst with the accumulated world
// transform.  See dbInst::getHierTransform() for the canonical
// concat order: child_local.concat(parent_world) yields the
// local-to-root transform.
void collectChipletsRec(odb::dbChip* chip,
                        odb::dbChipInst* inst,
                        const odb::dbTransform& parent_world_xfm,
                        const std::string& parent_path,
                        const int depth,
                        std::vector<ChipletNode>& out)
{
  if (!chip) {
    return;
  }
  ChipletNode node;
  node.chip = chip;
  node.block = chip->getBlock();
  node.inst = inst;
  node.depth = depth;
  node.parent_path = parent_path;
  if (inst != nullptr) {
    odb::dbTransform local = inst->getTransform();
    local.concat(parent_world_xfm);
    node.world_xfm = local;
    node.name = inst->getName();
    node.path = parent_path + odb::kChipletPathDelimiter + node.name;
    // The master's box pushed through the accumulated transform, which is
    // what dbUnfoldedChipInst::getCuboid() does — summing each level's local
    // getLoc().z() instead would skew under a mirrored ancestor, and the two
    // routes have to agree (see CollectChipletsAgreesWithTheUnfoldedModel).
    odb::Cuboid cuboid = chip->getCuboid();
    node.world_xfm.apply(cuboid);
    node.global_z = cuboid.lll().z();
  } else {
    node.world_xfm = parent_world_xfm;
    node.name = node.chip->getName();
    node.path = node.name;
    node.global_z = 0;
  }
  out.push_back(node);

  for (odb::dbChipInst* child : chip->getChipInsts()) {
    collectChipletsRec(child->getMasterChip(),
                       child,
                       node.world_xfm,
                       node.path,
                       depth + 1,
                       out);
  }
}

// Give every grouping node the z of the lowest die it contains.
//
// A node with no dbBlock — a ChipType::HIER wrapper — has no geometry to take a
// z from: such a chip declares no dimensions, so its own cuboid is degenerate.
// Deciding this per route let the unfolded and walked traversals disagree, and
// since global_z is the sort key, sibling wrappers could swap order the moment
// an edit switched routes.  One pass over the finished list, shared by both, is
// what keeps them equal by construction.  The root keeps z 0 so it stays first.
void foldGroupZ(std::vector<ChipletNode>& out)
{
  std::unordered_map<std::string_view, size_t> at;
  at.reserve(out.size());
  for (size_t i = 0; i < out.size(); ++i) {
    at.emplace(out[i].path, i);
  }

  std::vector<bool> seeded(out.size(), false);
  for (const ChipletNode& node : out) {
    if (node.block == nullptr) {
      continue;  // only a die with geometry seeds its ancestors
    }
    std::string_view parent = node.parent_path;
    while (!parent.empty()) {
      const auto it = at.find(parent);
      if (it == at.end()) {
        break;
      }
      ChipletNode& group = out[it->second];
      if (group.block == nullptr && group.inst != nullptr
          && (!seeded[it->second] || node.global_z < group.global_z)) {
        group.global_z = node.global_z;
        seeded[it->second] = true;
      }
      parent = group.parent_path;
    }
  }
}

}  // namespace

std::vector<ChipletNode> collectChiplets(odb::dbChip* root,
                                         const bool use_unfolded_model)
{
  std::vector<ChipletNode> out;
  if (!root) {
    return out;
  }

  odb::dbDatabase* db = root->getDb();
  odb::dbSet<odb::dbUnfoldedChipInst> unfolded = db->getUnfoldedChipInsts();
  if (!use_unfolded_model || unfolded.empty()) {
    // Single-chip designs, load paths that leave the unfolded model unbuilt,
    // and hierarchies edited since it was built.  Same composition the
    // builder performs, so the nodes match either way.
    collectChipletsRec(
        root, nullptr, odb::dbTransform{}, std::string{}, 0, out);
  } else {
    ChipletNode root_node;
    root_node.chip = root;
    root_node.block = root->getBlock();
    root_node.name = root_node.chip->getName();
    root_node.path = root_node.name;
    out.push_back(root_node);

    // Intermediate nodes are shared between leaves, so they are created once
    // and their index kept for the later leaves that pass through them.
    std::unordered_map<std::string, size_t> node_at;

    for (odb::dbUnfoldedChipInst* uf : unfolded) {
      const std::vector<odb::dbChipInst*> inst_path = uf->getChipInstPath();
      if (inst_path.empty()) {
        continue;
      }

      // HIER ancestors: absent from the unfolded model (they own no dbBlock,
      // so nothing draws them) but present in the UI trees as grouping nodes.
      // Their transform is the one thing here the unfolded model cannot
      // supply, so it is composed once per ancestor and then read back by
      // the later leaves that share it.
      odb::dbTransform ancestor_xfm;
      // Paths use odb::kChipletPathDelimiter and carry the top chip
      // ("top/soc_inst/leaf").  The string is the key of the per-chiplet
      // visibility filter and of the or_hidden_chiplets cookie.  It grows one
      // segment per level — descending a leaf costs one append per level
      // rather than rebuilding the whole prefix at each — and `parent_path`
      // is the value it held one level up.
      std::string node_path = root_node.path;
      std::string parent_path;
      for (size_t i = 0; i + 1 < inst_path.size(); ++i) {
        odb::dbChipInst* inst = inst_path[i];
        parent_path = node_path;
        node_path += odb::kChipletPathDelimiter;
        node_path += inst->getName();

        if (const auto at = node_at.find(node_path); at != node_at.end()) {
          ancestor_xfm = out[at->second].world_xfm;
          continue;
        }
        odb::dbTransform local = inst->getTransform();
        local.concat(ancestor_xfm);
        ancestor_xfm = local;

        ChipletNode node;
        node.inst = inst;
        node.chip = inst->getMasterChip();
        node.block = node.chip ? node.chip->getBlock() : nullptr;
        node.world_xfm = ancestor_xfm;
        node.depth = static_cast<int>(i) + 1;
        node.name = inst->getName();
        node.path = node_path;
        node.parent_path = parent_path;
        node_at[node_path] = out.size();
        out.push_back(std::move(node));
      }

      ChipletNode leaf;
      leaf.inst = inst_path.back();
      leaf.chip = leaf.inst->getMasterChip();
      leaf.block = leaf.chip ? leaf.chip->getBlock() : nullptr;
      // Composed by dbUnfoldedBuilder, mirror_z included.
      leaf.world_xfm = uf->getTransform();
      leaf.depth = static_cast<int>(inst_path.size());
      leaf.name = leaf.inst->getName();
      leaf.parent_path = std::move(node_path);
      leaf.path = leaf.parent_path;
      leaf.path += odb::kChipletPathDelimiter;
      leaf.path += leaf.name;
      // Already in world space, so a mirrored ancestor cannot skew it the way
      // summing each level's local getLoc().z() would.
      leaf.global_z = uf->getCuboid().lll().z();
      out.push_back(std::move(leaf));
    }
  }

  foldGroupZ(out);

  std::ranges::stable_sort(out, [](const ChipletNode& a, const ChipletNode& b) {
    if (a.global_z != b.global_z) {
      return a.global_z < b.global_z;
    }
    return a.depth < b.depth;
  });

  return out;
}

odb::dbChip* TileGenerator::getChip() const
{
  return db_->getChip();
}

odb::dbTech* TileGenerator::getTech() const
{
  // db_->getTech() throws ODB-0432 when more than one tech is loaded
  // (multi-chiplet 3DBlox designs).  The web GUI emits per-tech data via
  // layer_hierarchy, so callers that still want "the" tech only get one
  // when the database actually has a single tech; otherwise nullptr.
  auto techs = db_->getTechs();
  if (techs.size() == 1) {
    return *techs.begin();
  }
  return nullptr;
}

bool TileGenerator::isBlankTilePng(const std::vector<unsigned char>& png)
{
  return isBlankPng(png);
}

std::vector<unsigned char> TileGenerator::generateTile(
    const std::string& layer,
    const int z,
    const int x,
    int y,
    const TileVisibility& vis,
    const std::vector<odb::Rect>& highlight_rects,
    const std::vector<odb::Polygon>& highlight_polys,
    const std::vector<ColoredRect>& colored_rects,
    const std::vector<FlightLine>& flight_lines,
    const std::map<uint32_t, Color>* module_colors,
    const std::map<uint32_t, Color>* group_colors,
    const std::set<uint32_t>* focus_net_ids,
    const std::set<uint32_t>* route_guide_net_ids,
    const double dpr,
    const int tile_px) const
{
  auto image_buffer = renderTileBuffer(layer,
                                       z,
                                       x,
                                       y,
                                       vis,
                                       highlight_rects,
                                       highlight_polys,
                                       colored_rects,
                                       flight_lines,
                                       module_colors,
                                       group_colors,
                                       focus_net_ids,
                                       route_guide_net_ids,
                                       dpr,
                                       tile_px);

  // The buffer is square at the output resolution; recover its side rather
  // than assuming the requested one, which is 0 when the client did not name
  // it.
  const int rendered_px = bufferDim(image_buffer);
  unsigned encode_error = 0;
  std::vector<unsigned char> png_data
      = encodeImagePng(image_buffer, rendered_px, rendered_px, &encode_error);
  if (encode_error != 0) {
    logger_->report("PNG encoder error on tile {} {}/{}/{}: {}",
                    layer,
                    z,
                    x,
                    y,
                    lodepng_error_text(encode_error));
  }

  if (logger_->debugCheck(utl::WEB, "tile_generator", 1)) {
    const std::string dir = debugTileDir(logger_);
    if (!dir.empty()) {
      // The layer comes from the client: no '/' may reach the path.
      const std::string filename = dir + "/tile_" + fileSafeName(layer) + "_"
                                   + std::to_string(z) + "_" + std::to_string(x)
                                   + "_" + std::to_string(y) + ".png";
      lodepng::save_file(png_data, filename);
    }
  }

  return png_data;
}

std::vector<unsigned char> TileGenerator::generateOverlayTile(
    const int z,
    const int x,
    int y,
    const std::vector<odb::Rect>& highlight_rects,
    const std::vector<odb::Polygon>& highlight_polys,
    const std::vector<ColoredRect>& colored_rects,
    const std::vector<FlightLine>& flight_lines,
    const std::set<uint32_t>* route_guide_net_ids,
    const bool has_visible_layers,
    const std::set<std::string>& visible_layers,
    const double dpr,
    const int requested_tile_px,
    const std::vector<ColoredPolygon>& colored_polys,
    const std::vector<TextLabel>& labels,
    const bool debug_renderers,
    const bool debug_live) const
{
  // Same contract as renderTileBuffer: the client states the device-pixel
  // square it will display this tile in, because an overlay drawn at a
  // different size than the layer tiles beneath it is both blurry and
  // misregistered against them.  0 falls back to the historical 256*dpr.
  const double effective_dpr = effectiveDpr(dpr);
  const int dim
      = requested_tile_px > 0
            ? requested_tile_px
            : static_cast<int>(std::lround(kTileSizeInPixel * effective_dpr));
  std::vector<unsigned char> image(static_cast<size_t>(dim) * dim * 4,
                                   0);  // fully transparent

  if (!getChip()) {
    // No design — return blank transparent PNG.
    return encodeImagePng(image, dim, dim);
  }

  // Short-circuit: if there's nothing to draw, return a blank tile.  The
  // debug-renderer pass counts as something to draw even with no shapes:
  // it is the only thing on the tile while a tool is paused mid-run.
  if (!debug_renderers && highlight_rects.empty() && highlight_polys.empty()
      && colored_rects.empty() && colored_polys.empty() && flight_lines.empty()
      && labels.empty()
      && (!route_guide_net_ids || route_guide_net_ids->empty())) {
    return encodeImagePng(image, dim, dim);
  }

  // Compute tile bounding box in DBU (same math as renderTileBuffer).
  const double num_tiles_at_zoom = pow(2, z);
  y = num_tiles_at_zoom - 1 - y;  // flip Y
  const odb::Rect full_bounds = getBounds();
  if (full_bounds.maxDXDY() <= 0) {
    return encodeImagePng(image, dim, dim);
  }
  // Same exact grid as renderTileBuffer: the overlay is drawn on top of those
  // tiles, so a highlight has to land on the shape it highlights.
  const double tile_dbu_size = full_bounds.maxDXDY() / num_tiles_at_zoom;
  const TileFrame frame = tileFrame(
      full_bounds, x, y, tile_dbu_size, dim / tile_dbu_size, effective_dpr);

  // Draw highlight shapes onto transparent buffer.
  if (!highlight_rects.empty() || !highlight_polys.empty()) {
    drawHighlight(image, highlight_rects, highlight_polys, frame);
  }
  if (!colored_rects.empty()) {
    // Pass empty layer name so all colored rects are drawn regardless of
    // their per-layer tag (the overlay sits above all base layers).
    drawColoredHighlight(image, colored_rects, "", frame);
  }
  if (!colored_polys.empty()) {
    drawColoredPolygons(image, colored_polys, frame);
  }
  if (!flight_lines.empty()) {
    drawFlightLines(image, flight_lines, frame);
  }
  if (!labels.empty()) {
    drawTextLabels(image, labels, frame);
  }
  if (route_guide_net_ids && !route_guide_net_ids->empty()) {
    // Draw route guides only for visible tech layers.
    for (odb::dbTech* tech : db_->getTechs()) {
      const auto& colors = getLayerColorMap(tech);
      for (odb::dbTechLayer* layer : tech->getLayers()) {
        // Skip layers the user has hidden in Display Controls.
        // has_visible_layers=true with an empty set means all hidden.
        if (has_visible_layers && !visible_layers.contains(layer->getName())) {
          continue;
        }
        const auto it = colors.find(layer);
        if (it == colors.end()) {
          continue;
        }
        drawRouteGuides(
            image, *route_guide_net_ids, layer->getName(), it->second, frame);
      }
    }
  }
  // The layer-independent Renderer::drawObjects pass, drawn last so debug
  // graphics sit above the highlights.  Once per tile: the layer tiles below
  // only carry the per-layer drawLayer half, so nothing is composited twice.
  if (debug_renderers) {
    drawRendererOverlay(image, frame, debug_live, /*layer=*/nullptr);
  }

  return encodeImagePng(image, dim, dim);
}

namespace {

// This master's shapes on the layer whose cache slice is `by_master`, or null
// when it has none there (so the caller can skip it outright).
const TileGenerator::MasterLayerGeom* findMasterGeom(
    const TileGenerator::MasterGeomByLayer* by_master,
    odb::dbMaster* master)
{
  if (!by_master) {
    return nullptr;
  }
  const auto it = by_master->find(master);
  return it == by_master->end() ? nullptr : &it->second;
}

// The via-local boxes this sbox's via master contributes to the layer whose
// cache slice is `by_master`, or null when it contributes none.  Resolving the
// master costs one dbBox flag test plus a table lookup, instead of walking and
// layer-testing every box of the via for every sbox.
const std::vector<odb::Rect>* findViaBoxes(
    const TileGenerator::ViaBoxesByMaster* by_master,
    odb::dbSBox* sbox)
{
  if (!by_master) {
    return nullptr;
  }
  odb::dbObject* via_master = nullptr;
  if (odb::dbTechVia* tech_via = sbox->getTechVia()) {
    via_master = tech_via;
  } else if (odb::dbVia* block_via = sbox->getBlockVia()) {
    via_master = block_via;
  }
  if (!via_master) {
    return nullptr;
  }
  const auto it = by_master->find(via_master);
  return it == by_master->end() ? nullptr : &it->second;
}

}  // namespace

void TileGenerator::outlineRectInTile(std::vector<unsigned char>& image,
                                      const odb::Rect& r,
                                      const Color& c,
                                      const TileFrame& frame) const
{
  const odb::Rect& dbu_tile = frame.cull;
  const int xl = r.xMin();
  const int yl = r.yMin();
  const int xh = r.xMax();
  const int yh = r.yMax();
  const int64_t pixel_xl = static_cast<int64_t>(frame.pxX(xl));
  const int64_t pixel_yl = static_cast<int64_t>(frame.pxY(yl));
  const int64_t pixel_xh = static_cast<int64_t>(std::ceil(frame.pxX(xh)));
  const int64_t pixel_yh = static_cast<int64_t>(std::ceil(frame.pxY(yh)));

  // frame.scale is in buffer pixels per DBU, so the clamps must follow the
  // buffer the caller handed us.
  const int dim = bufferDim(image);
  const int loop_xl = std::clamp<int64_t>(pixel_xl, 0, dim);
  const int loop_yl = std::clamp<int64_t>(pixel_yl, 0, dim);
  const int loop_xh = std::clamp<int64_t>(pixel_xh, 0, dim);
  const int loop_yh = std::clamp<int64_t>(pixel_yh, 0, dim);

  const int draw_xl = std::clamp<int64_t>(pixel_xl, 0, dim - 1);
  const int draw_yl = std::clamp<int64_t>(pixel_yl, 0, dim - 1);
  const int draw_xh = std::clamp<int64_t>(pixel_xh, 0, dim - 1);
  const int draw_yh = std::clamp<int64_t>(pixel_yh, 0, dim - 1);

  // One CSS px thick; each band is drawn inward from the edge to keep the
  // rect's extent exact.
  const int t = hairlineCss(frame);
  if (dbu_tile.xMin() <= xl && xl <= dbu_tile.xMax()) {
    for (int iy = loop_yl; iy < loop_yh; ++iy) {
      for (int k = 0; k < t; ++k) {
        setPixel(image, draw_xl + k, dim - 1 - iy, c, dim);
      }
    }
  }
  if (dbu_tile.xMin() <= xh && xh <= dbu_tile.xMax()) {
    for (int iy = loop_yl; iy < loop_yh; ++iy) {
      for (int k = 0; k < t; ++k) {
        setPixel(image, draw_xh - k, dim - 1 - iy, c, dim);
      }
    }
  }
  if (dbu_tile.yMin() <= yl && yl <= dbu_tile.yMax()) {
    for (int ix = loop_xl; ix < loop_xh; ++ix) {
      for (int k = 0; k < t; ++k) {
        setPixel(image, ix, dim - 1 - draw_yl - k, c, dim);
      }
    }
  }
  if (dbu_tile.yMin() <= yh && yh <= dbu_tile.yMax()) {
    for (int ix = loop_xl; ix < loop_xh; ++ix) {
      for (int k = 0; k < t; ++k) {
        setPixel(image, ix, dim - 1 - draw_yh + k, c, dim);
      }
    }
  }
}

void TileGenerator::outlinePolygonInTile(std::vector<unsigned char>& image,
                                         const odb::Polygon& polygon,
                                         const Color& c,
                                         const TileFrame& frame) const
{
  const auto& points = polygon.getPoints();
  if (points.size() < 2) {
    return;
  }

  const odb::Rect& tile = frame.cull;
  const odb::Rect bounds = polygon.getEnclosingRect();
  const int dim = bufferDim(image);
  const int width = hairlineCss(frame);
  for (std::size_t i = 0; i < points.size(); ++i) {
    const odb::Point& p0 = points[i];
    const odb::Point& p1 = points[(i + 1) % points.size()];
    const int x_min = std::min(p0.x(), p1.x());
    const int x_max = std::max(p0.x(), p1.x());
    const int y_min = std::min(p0.y(), p1.y());
    const int y_max = std::max(p0.y(), p1.y());
    if (x_max < tile.xMin() || tile.xMax() < x_min || y_max < tile.yMin()
        || tile.yMax() < y_min) {
      continue;
    }

    double fx0 = toPxXd(p0.x(), frame);
    double fy0 = toPxYd(p0.y(), frame, dim);
    double fx1 = toPxXd(p1.x(), frame);
    double fy1 = toPxYd(p1.y(), frame, dim);
    // An axis-aligned edge is drawn on the pixel just inside the polygon:
    // floor(X) for a left/bottom edge, ceil(X) - 1 for a right/top one.
    // drawLine alone rounds to the nearest pixel, which puts a right or top
    // edge lying on the tile's far side one past the buffer -- and when the
    // polygon fills the tile pyramid (the die at the fit zoom) there is no
    // next tile to draw it, so the die lost its right and top edges.
    if (p0.x() == p1.x()) {
      const double ex = frame.pxX(p0.x());
      fx0 = fx1 = p0.x() == bounds.xMax() ? std::ceil(ex) - 1 : std::floor(ex);
    }
    if (p0.y() == p1.y()) {
      const double ey = frame.pxY(p0.y());
      const double row
          = p0.y() == bounds.yMax() ? std::ceil(ey) - 1 : std::floor(ey);
      fy0 = fy1 = dim - 1 - row;
    }
    drawLine(image, fx0, fy0, fx1, fy1, c, width, dim);
  }
}

/* static */
void TileGenerator::drawOrientationTag(std::vector<unsigned char>& image,
                                       odb::dbInst* inst,
                                       const TileFrame& frame,
                                       const int dim,
                                       const int stroke)
{
  odb::Rect master_box;
  inst->getMaster()->getPlacementBoundary(master_box);
  const int tag_width = std::min(master_box.dx() / 4, master_box.dy() / 8);
  if (tag_width <= 0) {
    return;
  }
  // Built in master space and pushed through the instance transform: that is
  // what moves the tag to the corner the orientation implies.
  odb::Point p1{master_box.xMin() + tag_width, master_box.yMin()};
  odb::Point p2{master_box.xMin(), master_box.yMin() + 2 * tag_width};
  const odb::dbTransform xfm = inst->getTransform();
  xfm.apply(p1);
  xfm.apply(p2);
  // Oblique segment, so it must go through the unclamped toPx*d (see drawLine).
  drawLine(image,
           toPxXd(p1.x(), frame),
           toPxYd(p1.y(), frame, dim),
           toPxXd(p2.x(), frame),
           toPxYd(p2.y(), frame, dim),
           kOutlineGray,
           stroke,
           dim);
}

/* static */
std::string TileGenerator::elideLeft(const std::string& name,
                                     const int full_w,
                                     const int avail,
                                     const GlyphCache::FontSize& font,
                                     int& text_w)
{
  // A running prefix width prices each candidate "..." + name.substr(skip) in
  // O(1): textWidth(suffix) = full_w - prefix_w - kern(name[skip-1],
  // name[skip]).
  text_w = full_w;
  if (full_w <= avail) {
    return name;
  }
  const int dots_w = getTextWidth("...", font);
  const size_t n = name.size();
  int prefix_w = 0;
  for (size_t skip = 1; skip < n; ++skip) {
    prefix_w += font.glyph(name[skip - 1]).advance;
    if (skip >= 2) {
      prefix_w += font.kern(name[skip - 2], name[skip - 1]);
    }
    const int suffix_w
        = full_w - prefix_w - font.kern(name[skip - 1], name[skip]);
    const int w = dots_w + font.kern('.', name[skip]) + suffix_w;
    if (w <= avail) {
      text_w = w;
      return "..." + name.substr(skip);
    }
  }
  if (dots_w <= avail) {
    text_w = dots_w;
    return "...";
  }
  text_w = 0;
  return "";
}

/* static */
bool TileGenerator::drawTextInBox(const TextSink& emit,
                                  const TileFrame& frame,
                                  const int dim,
                                  const odb::Rect& box,
                                  const std::string& text,
                                  const GlyphCache::FontSize& font,
                                  const int ring)
{
  // Rounded out to whole pixels in int64_t: the box is not clipped to the tile,
  // so at deep zoom it can run past int.
  const auto xl = static_cast<int64_t>(std::floor(frame.pxX(box.xMin())));
  const auto yl = static_cast<int64_t>(std::floor(frame.pxY(box.yMin())));
  const auto xh = static_cast<int64_t>(std::ceil(frame.pxX(box.xMax())));
  const auto yh = static_cast<int64_t>(std::ceil(frame.pxY(box.yMax())));
  const int64_t w = xh - xl;
  const int64_t h = yh - yl;

  // Qt's drawTextInBBox: turn the text when it overflows 85% of a tall box,
  // skip it when the font takes more than half the cross dimension, elide it to
  // 90% of the length.
  const int font_h = getTextHeight(font);
  const int full_w = getTextWidth(text, font);
  const bool rotate = h > w && full_w > w * 85 / 100;
  if (2 * font_h > (rotate ? w : h)) {
    return false;
  }
  int text_w = 0;
  const std::string label = elideLeft(
      text,
      full_w,
      static_cast<int>(std::min<int64_t>((rotate ? h : w) * 9 / 10,
                                         std::numeric_limits<int>::max())),
      font,
      text_w);
  if (label.empty()) {
    return true;
  }

  // Centred, the centre floored so tiles sharing a seam place it alike.
  const int64_t label_w = rotate ? font_h : text_w;
  const int64_t label_h = rotate ? text_w : font_h;
  const int64_t px
      = static_cast<int64_t>(std::floor((xl + xh) / 2.0)) - label_w / 2;
  const int64_t py = dim - 1 - static_cast<int64_t>(std::floor((yl + yh) / 2.0))
                     - label_h / 2;
  if (px + label_w + ring <= 0 || px - ring >= dim || py + label_h + ring <= 0
      || py - ring >= dim) {
    return true;
  }
  emit((int) px,
       (int) py,
       label,
       font,
       ring > 0 ? kOutlinedLabelYellow : kLabelYellow,
       rotate,
       ring);
  return true;
}

/* static */
void TileGenerator::drawInstanceName(const TextSink& emit,
                                     odb::dbInst* inst,
                                     const TileFrame& frame,
                                     const int dim,
                                     const GlyphCache::FontSize& inst_font)
{
  // Block and pad names get Qt's black outline (drawTextInBBox's `center`
  // case); the rest keep the plain label.
  odb::dbMaster* master = inst->getMaster();
  const int ring
      = master->isBlock() || master->isPad() ? hairlineCss(frame) : 0;
  drawTextInBox(emit,
                frame,
                dim,
                inst->getBBox()->getBox(),
                inst->getName(),
                inst_font,
                ring);
}

/* static */
void TileGenerator::drawItermLabels(const TextSink& emit,
                                    odb::dbInst* inst,
                                    const std::vector<PinLabel>& labels,
                                    const TileFrame& frame,
                                    const int dim,
                                    const GlyphCache::FontSize& font,
                                    const TileVisibility& vis)
{
  // Two font heights across, less the 2 px rounding out can add, is the least
  // a box needs to take a name.
  const double min_px = 2.0 * getTextHeight(font) - 2;
  // A label stays inside the box it lands on, rounded out by up to a pixel,
  // so a pin wholly off this tile has nothing to draw on it.
  odb::Rect reach;
  frame.cull.bloat(static_cast<int>(std::ceil(1.0 / frame.scale)), reach);
  const odb::dbTransform xfm = inst->getTransform();
  // A pin's name goes on its first box that takes it, chosen without looking
  // at the tile so every tile agrees on it.
  const auto label_pin = [&](const PinLabel& pin) {
    for (const auto& [src, layer] : pin.boxes) {
      if (std::max(src.dx(), src.dy()) * frame.scale < min_px) {
        continue;
      }
      if (!vis.isLayerShown(layer)) {
        continue;
      }
      odb::Rect box = src;
      xfm.apply(box);
      if (drawTextInBox(emit, frame, dim, box, pin.name, font, 0)) {
        return;
      }
    }
  };
  for (const PinLabel& pin : labels) {
    odb::Rect bbox = pin.bbox;
    xfm.apply(bbox);
    if (bbox.overlaps(reach)) {
      label_pin(pin);
    }
  }
}

// Special "_inst_labels" layer: instance and pin names, above every tech layer
// as Qt paints them after drawLayer.
void TileGenerator::drawInstLabelsLayer(std::vector<unsigned char>& image,
                                        odb::dbBlock* block,
                                        const TileFrame& frame,
                                        const TileVisibility& vis,
                                        const TextSink& emit) const
{
  const int dim = bufferDim(image);

  // Both fonts are a fixed CSS size, so one lookup serves the whole tile;
  // fontAtlasGetFont takes a global lock.
  const auto name_font = fontAtlasGetFont(
      static_cast<int>(std::lround(kInstNameFontHeight * frame.px_per_css)));
  const auto pin_font = fontAtlasGetFont(
      static_cast<int>(std::lround(kItermLabelFontHeight * frame.px_per_css)));
  const double name_px = 2.0 * getTextHeight(name_font) - 2;
  const double pin_px = 2.0 * getTextHeight(pin_font) - 2;

  // The instance pass's cull (DBU per CSS px is px_per_css / scale).  Names
  // alone also need two font heights of box, less the 2 px rounding out can
  // add, which the R-tree can check on the height.
  int min_height = vis.detailed
                       ? 0
                       : static_cast<int>(std::lround(
                             kMinViewablePx * frame.px_per_css / frame.scale));
  if (!vis.pinNamesShown()) {
    min_height = std::max(min_height, static_cast<int>(name_px / frame.scale));
  }
  // Neither kind of label fits an instance shorter than that at its longest
  // side.
  const double min_px
      = vis.inst_names
            ? (vis.pinNamesShown() ? std::min(name_px, pin_px) : name_px)
            : pin_px;

  const odb::Rect& tile = frame.cull;
  std::vector<odb::dbInst*> insts;
  for (odb::dbInst* inst : search_->searchInsts(block,
                                                tile.xMin(),
                                                tile.yMin(),
                                                tile.xMax(),
                                                tile.yMax(),
                                                min_height)) {
    // Sizes first: classifying an instance for isInstVisible costs more.
    const odb::Rect bbox = inst->getBBox()->getBox();
    if (tile.overlaps(bbox)
        && std::max(bbox.dx(), bbox.dy()) * frame.scale >= min_px
        && vis.isInstVisible(inst, sta_)) {
      insts.push_back(inst);
    }
  }

  // Names first, then pin names: drawInstanceNames before drawITermLabels.
  if (vis.inst_names) {
    for (odb::dbInst* inst : insts) {
      drawInstanceName(emit, inst, frame, dim, name_font);
    }
  }
  if (vis.pinNamesShown()) {
    const std::shared_ptr<const GeomCache> geom = geomCache();
    for (odb::dbInst* inst : insts) {
      if (const auto it = geom->pin_labels.find(inst->getMaster());
          it != geom->pin_labels.end()) {
        drawItermLabels(emit, inst, it->second, frame, dim, pin_font, vis);
      }
    }
  }
}

// Special "_access_points" layer: dbAccessPoint markers (X).  Mirrors GUI
// RenderThread::drawAccessPoints (renderThread.cpp:1484-1550).
void TileGenerator::drawAccessPointsLayer(std::vector<unsigned char>& image,
                                          odb::dbBlock* block,
                                          const TileFrame& frame,
                                          const TileVisibility& vis,
                                          const TextSink& /*emit*/) const
{
  const odb::Rect& dbu_tile = frame.cull;
  constexpr Color kApHasAccess{.r = 0, .g = 255, .b = 0, .a = 255};
  constexpr Color kApNoAccess{.r = 255, .g = 0, .b = 0, .a = 255};
  constexpr int kApSizeDbu = 100;             // match GUI shape_size
  constexpr int kApHalfDbu = kApSizeDbu / 2;  // marker reach past its centre
  const int dim = bufferDim(image);
  // LOD: skip when the 100-DBU marker would be sub-pixel (mirror GUI).  The
  // limit is in CSS pixels, so scale it by the buffer's px-per-CSS-px.
  if (kApSizeDbu * frame.scale < frame.px_per_css) {
    return;
  }
  const int half_px = static_cast<int>(kApSizeDbu * frame.scale / 2.0);
  const int stroke = hairlineCss(frame);

  // Cull against the tile grown by the marker's reach, not against the tile
  // itself: the X extends half a marker past its centre, so an access point
  // just outside this tile still paints arms into it.  Culling on the bare
  // centre made the neighbouring tile skip the marker entirely, which chopped
  // the X along every tile seam (PR #10806 review).  drawLine clips to the
  // buffer, so drawing a marker centred outside the tile is safe.
  odb::Rect ap_tile;
  dbu_tile.bloat(kApHalfDbu, ap_tile);

  // Draw one access point whose point is already in GLOBAL DBU.
  auto draw_ap = [&](const odb::Point& pt,
                     odb::dbTechLayer* ap_lyr,
                     const bool has_access) {
    if (!ap_tile.intersects(pt)) {
      return;  // viewport cull, inflated by the marker reach
    }
    if (ap_lyr && !vis.isLayerShown(ap_lyr)) {
      return;  // access point on a hidden layer
    }
    const int px = toPxX(pt.x(), frame);
    const int py = toPxY(pt.y(), frame, dim);
    const Color c = has_access ? kApHasAccess : kApNoAccess;
    drawLine(image,
             px - half_px,
             py - half_px,
             px + half_px,
             py + half_px,
             c,
             stroke);
    drawLine(image,
             px - half_px,
             py + half_px,
             px + half_px,
             py - half_px,
             c,
             stroke);
  };

  // (a) IO pins (BPins) — global coords, no transform.  The per-block
  // cache avoids rescanning every BTerm on every tile; holding the shared_ptr
  // keeps the list alive across a concurrent cache clear.
  const BpinApList bpin_aps = bpinAccessPoints(block);
  for (const BpinAp& ap : *bpin_aps) {
    if (!vis.isNetVisible(ap.net)) {
      continue;
    }
    draw_ap(ap.point, ap.layer, ap.has_access);
  }
  // (b) Instance pins (ITerms) — translate by instance origin only.
  //     Gate on inst_pins to mirror GUI areInstancePinsVisible().
  //     searchInsts gets the grown tile for the same seam reason as draw_ap.
  if (vis.inst_pins) {
    for (odb::dbInst* inst : search_->searchInsts(block,
                                                  ap_tile.xMin(),
                                                  ap_tile.yMin(),
                                                  ap_tile.xMax(),
                                                  ap_tile.yMax())) {
      int ox = 0;
      int oy = 0;
      inst->getLocation(ox, oy);
      const odb::dbTransform xform({ox, oy});  // translation only!
      for (odb::dbITerm* it : inst->getITerms()) {
        for (odb::dbAccessPoint* ap : it->getPrefAccessPoints()) {
          if (!ap) {
            continue;
          }
          odb::Point pt = ap->getPoint();
          xform.apply(pt);
          draw_ap(pt, ap->getLayer(), ap->hasAccess());
        }
      }
    }
  }
}

// Special "_regions" layer: dbRegion boundaries as semi-transparent
// filled rects with a 1px gray outline.  Mirrors GUI
// RenderThread::drawRegions (renderThread.cpp:1405-1426).
void TileGenerator::drawRegionsLayer(std::vector<unsigned char>& image,
                                     odb::dbBlock* block,
                                     const TileFrame& frame,
                                     const TileVisibility& /*vis*/,
                                     const TextSink& /*emit*/) const
{
  const odb::Rect& dbu_tile = frame.cull;
  // GUI defaults: fill = region_color_ (0x70,0x70,0x70,0x70), outline
  // pen = Qt::gray — same gray as the die outline (kOutlineGray).
  constexpr Color kRegionFill{.r = 0x70, .g = 0x70, .b = 0x70, .a = 0x70};
  for (odb::dbRegion* region : block->getRegions()) {
    for (odb::dbBox* box : region->getBoundaries()) {
      const odb::Rect r = box->getBox();
      if (r.area() <= 0 || !r.overlaps(dbu_tile)) {
        continue;
      }
      drawFilledRect(
          image, toPixels(frame, r.intersect(dbu_tile)), kRegionFill);
      // The outline is drawn by renderTileBuffer into the output buffer, with
      // the die and core frames.
    }
  }
}

// Special "_mfg_grid" layer: white dots at manufacturing-grid points.
// Mirrors GUI RenderThread::drawManufacturingGrid (renderThread.cpp:1359-1403).
void TileGenerator::drawMfgGridLayer(std::vector<unsigned char>& image,
                                     odb::dbBlock* block,
                                     const TileFrame& frame,
                                     const TileVisibility& vis,
                                     const TextSink& /*emit*/) const
{
  const odb::Rect& dbu_tile = frame.cull;
  odb::dbTech* tech = block->getTech();
  if (!tech || !tech->hasManufacturingGrid()) {
    return;
  }
  const int grid = tech->getManufacturingGrid();  // DBU
  if (grid <= 0) {
    return;
  }
  const int dim = bufferDim(image);
  // Adaptive decimation instead of the Qt behaviour of hiding the grid whenever
  // points would be closer than kMinViewablePx.  A manufacturing grid is far
  // finer than a die: nangate45's 10 DBU grid on a 9.3 mm die only clears a
  // 5 px spacing at z=15, so the Qt rule makes the overlay unreachable in
  // practice (PR #10806 review).  Here we keep the on-screen spacing at
  // kMinViewablePx by drawing every k-th grid line: k == 1 is the exact grid
  // once it is legible, and below that this is a SUBGRID (k*grid), not the
  // literal manufacturing grid.
  //
  // k depends only on scale/dim — never on the tile — so neighbouring tiles at
  // the same zoom agree on the same absolute lattice and the seams line up.
  //
  // "Detailed view" tightens the target spacing, so the lattice gets denser and
  // lands closer to the real grid (measured on bp_quad: coverage 24% -> 37%,
  // dot period 5 px -> 4).  It stops at 4 px rather than the 1 px the toggle
  // uses for shapes, for two reasons:
  //  - a grid tiles the plane, unlike sparse shapes, so a denser lattice of
  //    dots covers the whole tile and hides the design underneath.
  //  - the target can never reach 0, because this loop is O(points in tile) —
  //    the raw grid on a 9.3 mm die at zoom-out is ~10^11 points per tile.
  constexpr double kDetailedGridPx = 4.0;
  const double target_px = vis.detailed ? kDetailedGridPx : kMinViewablePx;
  const double dbu_per_css = frame.px_per_css / frame.scale;
  const int k = std::max(
      1, static_cast<int>(std::ceil(target_px * dbu_per_css / grid)));
  const int step = k * grid;
  constexpr Color kGridDot{.r = 255, .g = 255, .b = 255, .a = 255};
  const int dot = hairlineCss(frame);
  // Anchor on absolute multiples of `step` (seamless across tiles).  Integer
  // division truncates toward zero, so snap explicitly to handle negative
  // coordinates (tile bounds include the label margin, which can go
  // negative near the origin); the Qt version only handles positive ones.
  int first_x = dbu_tile.xMin() / step * step;
  if (first_x < dbu_tile.xMin()) {
    first_x += step;
  }
  int last_x = dbu_tile.xMax() / step * step;
  if (last_x > dbu_tile.xMax()) {
    last_x -= step;
  }
  int first_y = dbu_tile.yMin() / step * step;
  if (first_y < dbu_tile.yMin()) {
    first_y += step;
  }
  int last_y = dbu_tile.yMax() / step * step;
  if (last_y > dbu_tile.yMax()) {
    last_y -= step;
  }
  for (int gx = first_x; gx <= last_x; gx += step) {
    const int px = toPxX(gx, frame);
    for (int gy = first_y; gy <= last_y; gy += step) {
      const int py = toPxY(gy, frame, dim);
      // One dot per grid point, one CSS px wide.
      for (int dy = 0; dy < dot; ++dy) {
        for (int dx = 0; dx < dot; ++dx) {
          setPixel(image, px + dx, py + dy, kGridDot, dim);
        }
      }
    }
  }
}

// Special "_gcell_grid" layer: white grid lines at GCell boundaries.
// Mirrors GUI RenderThread::drawGCellGrid (renderThread.cpp:1304-1357).
void TileGenerator::drawGcellGridLayer(std::vector<unsigned char>& image,
                                       odb::dbBlock* block,
                                       const TileFrame& frame,
                                       const TileVisibility& /*vis*/,
                                       const TextSink& /*emit*/) const
{
  const odb::Rect& dbu_tile = frame.cull;
  odb::dbGCellGrid* grid = block->getGCellGrid();
  const odb::Rect die_area = block->getDieArea();
  if (!grid || !dbu_tile.intersects(die_area)) {
    return;
  }
  const odb::Rect draw_bounds = dbu_tile.intersect(die_area);
  constexpr Color kGridLine{.r = 255, .g = 255, .b = 255, .a = 255};
  const int dim = bufferDim(image);
  // Pixel range of draw_bounds inside this tile (Y flipped).
  const int pxl = toPxX(draw_bounds.xMin(), frame);
  const int pxh = toPxX(draw_bounds.xMax(), frame);
  const int pyl = toPxY(draw_bounds.yMin(), frame, dim);
  const int pyh = toPxY(draw_bounds.yMax(), frame, dim);

  const int stroke = hairlineCss(frame);
  auto draw_v = [&](const int x) {
    if (x < draw_bounds.xMin() || draw_bounds.xMax() < x) {
      return;
    }
    const int px = toPxX(x, frame);
    drawLine(image, px, pyl, px, pyh, kGridLine, stroke);
  };
  auto draw_h = [&](const int y) {
    if (y < draw_bounds.yMin() || draw_bounds.yMax() < y) {
      return;
    }
    const int py = toPxY(y, frame, dim);
    drawLine(image, pxl, py, pxh, py, kGridLine, stroke);
  };

  // Per-block cache + binary search: only visit the grid lines inside
  // this tile instead of copying/scanning the full vectors.  Holding the
  // shared_ptr keeps the vectors alive across a concurrent cache clear.
  const GridList x_grid = gcellGridX(block);
  const GridList y_grid = gcellGridY(block);
  for (auto itx = std::ranges::lower_bound(*x_grid, draw_bounds.xMin());
       itx != x_grid->end() && *itx <= draw_bounds.xMax();
       ++itx) {
    draw_v(*itx);
  }
  for (auto ity = std::ranges::lower_bound(*y_grid, draw_bounds.yMin());
       ity != y_grid->end() && *ity <= draw_bounds.yMax();
       ++ity) {
    draw_h(*ity);
  }

  // Close the mesh at the die boundary.  The grid lines are the gcell
  // START edges (e.g. gcd/ihp: last line at 172800 vs die 185960), so the
  // top/right edges have no line.  The Qt GUI looks closed because it
  // always draws the die outline separately (renderThread.cpp:1188-1191);
  // the web viewer only draws a die outline for multi-die designs, so
  // close the grid here.
  draw_v(die_area.xMin());
  draw_v(die_area.xMax());
  draw_h(die_area.yMin());
  draw_h(die_area.yMax());
}

void TileGenerator::drawRudyLayer(std::vector<unsigned char>& image,
                                  odb::dbBlock* /*block*/,
                                  const TileFrame& frame,
                                  const TileVisibility& /*vis*/,
                                  const TextSink& /*emit*/) const
{
  auto rudy = getHeatMapSource("RUDY");
  if (rudy) {
    drawHeatMap(image, *rudy, frame);
  }
}

void TileGenerator::drawRoutingCongestionLayer(
    std::vector<unsigned char>& image,
    odb::dbBlock* /*block*/,
    const TileFrame& frame,
    const TileVisibility& /*vis*/,
    const TextSink& /*emit*/) const
{
  auto routing = getHeatMapSource("Routing");
  if (routing) {
    drawHeatMap(image, *routing, frame);
  }
}

/* static */
std::vector<PaintLayer> TileGenerator::saveImageLayerOrder(
    const TileVisibility& vis,
    const std::vector<PaintLayer>& tech_layers)
{
  // Bottom to top, by the z order the client stacks the layers in on screen
  // (addPseudoLayer / the layer loop in display-controls.js): Leaflet paints
  // by zIndex, so a PNG composited in any other order is not the view the
  // user saw.  Compositing in registry order — every pseudo layer last — put
  // the manufacturing grid over the routing and the pin markers over the tech
  // layers.  These three mirror the client's non-pseudo values;
  // PseudoLayerDef::z_index carries the overlays'.
  //
  // `tech_layers` arrives already in the client's paint order — see
  // paintOrderLayers(), which is where a face-down die's reversal happens.
  // This function only interleaves the pseudo layers with it.
  constexpr int kInstancesZ = 0;
  constexpr int kPinsZ = 1;
  constexpr int kTechLayerZBase = 3;

  std::vector<std::pair<int, PaintLayer>> ordered;
  ordered.reserve(tech_layers.size() + 4 + pseudoLayerDefs().size());
  ordered.emplace_back(kInstancesZ,
                       PaintLayer{.layer = "_instances", .chiplet = ""});
  if (vis.pins) {
    ordered.emplace_back(kPinsZ, PaintLayer{.layer = "_pins", .chiplet = ""});
  }
  // One z for every row, which the stable sort keeps in order: however many
  // rows there are, they stay under the overlays, as the merged panes do.
  for (const PaintLayer& entry : tech_layers) {
    if (!vis.isLayerShown(entry.layer)
        || vis.isLayerHiddenOn(entry.chiplet, entry.layer)) {
      continue;
    }
    ordered.emplace_back(kTechLayerZBase, entry);
  }
  for (const PseudoLayerDef& def : pseudoLayerDefs()) {
    if (anyGroupOn(def.shown_by, vis)) {
      ordered.emplace_back(def.z_index,
                           PaintLayer{.layer = def.name, .chiplet = ""});
    }
  }
  // The "color by owner" overlays stack by the same rule; saveImage() drops the
  // ones whose color map comes out empty.  _modules goes under the routing,
  // like the client's zIndex 2; _clusters over it, so metal does not cover the
  // partition, but below the Misc overlays, which start at 1000.
  if (vis.module_view) {
    ordered.emplace_back(2, PaintLayer{.layer = "_modules", .chiplet = ""});
  }
  if (vis.cluster_view) {
    ordered.emplace_back(999, PaintLayer{.layer = "_clusters", .chiplet = ""});
  }
  std::ranges::stable_sort(ordered, {}, &std::pair<int, PaintLayer>::first);

  std::vector<PaintLayer> entries;
  entries.reserve(ordered.size());
  for (auto& [z, entry] : ordered) {
    entries.push_back(std::move(entry));
  }
  return entries;
}

const std::array<TileGenerator::PseudoLayerDef, 7>&
TileGenerator::pseudoLayerDefs()
{
  // z_index follows the GUI's paint order (renderThread.cpp:1201-1298), where
  // the manufacturing grid goes down before the routing layers, the instance
  // names right after them, and access points, regions and the gcell grid on
  // top.
  static const std::array<PseudoLayerDef, 7> defs = {{
      {.name = "_access_points",
       .shown_by = {{"access_points"}},
       .layers_by = {{}},
       .painter = &TileGenerator::drawAccessPointsLayer,
       .z_index = 1000},
      {.name = "_regions",
       .shown_by = {{"regions"}},
       .layers_by = {},
       .painter = &TileGenerator::drawRegionsLayer,
       .z_index = 1001,
       .present = &TileGenerator::hasRegions},
      {.name = "_mfg_grid",
       .shown_by = {{"mfg_grid"}},
       .layers_by = {},
       .painter = &TileGenerator::drawMfgGridLayer,
       .z_index = 2},
      {.name = "_gcell_grid",
       .shown_by = {{"gcell_grid"}},
       .layers_by = {},
       .painter = &TileGenerator::drawGcellGridLayer,
       .z_index = 1002},
      {.name = "_rudy",
       .shown_by = {{"rudy"}},
       .layers_by = {},
       .painter = &TileGenerator::drawRudyLayer,
       .z_index = 1003},
      {.name = "_routing_congestion",
       .shown_by = {{"routing_congestion"}},
       .layers_by = {},
       .painter = &TileGenerator::drawRoutingCongestionLayer,
       .z_index = 1004},
      {.name = kInstLabelsLayer,
       .shown_by = {{"inst_names"}, {"inst_pins", "inst_pin_names"}},
       .layers_by = {{"inst_pins", "inst_pin_names"}},
       .painter = &TileGenerator::drawInstLabelsLayer,
       .z_index = 999},
  }};
  return defs;
}

bool TileGenerator::anyGroupOn(
    const std::vector<std::vector<const char*>>& groups,
    const TileVisibility& vis)
{
  return std::ranges::any_of(groups, [&vis](const auto& group) {
    return std::ranges::all_of(group, [&vis](const char* key) {
      return vis.flag(key).value_or(false);
    });
  });
}

bool TileGenerator::readsLayerVisibility(const std::string& layer,
                                         const TileVisibility& vis)
{
  if (layer == "_pins") {
    return true;
  }
  const auto it = std::ranges::find_if(
      pseudoLayerDefs(),
      [&layer](const PseudoLayerDef& def) { return layer == def.name; });
  return it != pseudoLayerDefs().end() && anyGroupOn(it->layers_by, vis);
}

bool TileGenerator::hasRegions() const
{
  odb::dbBlock* block = getBlock();
  return block && !block->getRegions().empty();
}

uint64_t TileGenerator::searchRevision() const
{
  return search_->revision();
}

void TileGenerator::setInstGroups(
    odb::dbBlock* block,
    std::shared_ptr<const std::vector<uint32_t>> inst_groups,
    const uint64_t built_at_revision)
{
  search_->setInstGroups(block, std::move(inst_groups), built_at_revision);
}

namespace {

// A label a non-R0 chiplet wants drawn, held until its buffer has been
// composited into world space.  Coordinates are still in the chiplet's own
// pixel frame; flushDeferredLabels() maps them out.  See the emit_text
// lambda in renderTileBuffer().
struct DeferredLabel
{
  int px = 0;
  int py = 0;
  int text_w = 0;  // the emit site measured it to cull; do not measure twice
  std::string text;
  GlyphCache::FontSize font;
  Color color;
  bool rotated = false;
  int ring = 0;
};

}  // namespace

std::vector<unsigned char> TileGenerator::renderTileBuffer(
    const std::string& layer,
    const int z,
    const int x,
    int y,
    const TileVisibility& vis,
    const std::vector<odb::Rect>& highlight_rects,
    const std::vector<odb::Polygon>& highlight_polys,
    const std::vector<ColoredRect>& colored_rects,
    const std::vector<FlightLine>& flight_lines,
    const std::map<uint32_t, Color>* module_colors,
    const std::map<uint32_t, Color>* group_colors,
    const std::set<uint32_t>* focus_net_ids,
    const std::set<uint32_t>* route_guide_net_ids,
    const double dpr,
    const int requested_tile_px) const
{
  static_assert(sizeof(Color) == 4);

  // Here rather than where the default palette is built: a session that sends
  // its own colors never builds one, and would miss the push.  Only when the
  // layer actually paints: an overlay that is off has nothing to go stale.
  if ((layer == "_modules" && vis.module_view)
      || (layer == "_clusters" && vis.cluster_view)) {
    search_->noteOwnerColorsUsed();
  }
  // Clamped BEFORE tile_px is derived from it: a dpr below the supported range
  // rounds 256*dpr down to zero, and a zero-sided buffer then trips the clamps
  // in the drawing primitives.  The other three tile entry points already
  // derive their size from the clamped value.
  const double effective_dpr = effectiveDpr(dpr);
  // Output tile size in physical pixels: exactly what the client will display
  // the tile in, so the image maps 1:1 onto the device grid (no browser
  // resampling → no re-aliased moiré).  The client sends the count rather than
  // letting it be derived, because a tile's CSS box is only a whole number of
  // device pixels when tileSize*dpr is an integer — at a 1.6667 display scale
  // 256 CSS px is 426.67 device px, and the rounded 428 would be resampled.
  // 0 means an older client that sends only dpr; fall back to 256*dpr.
  const int tile_px
      = requested_tile_px > 0
            ? requested_tile_px
            : static_cast<int>(std::lround(kTileSizeInPixel * effective_dpr));
  // Side of the drawing buffer: the tile plus kTileApronPx on every side, which
  // is cropped off before the tile is returned.
  const int draw_px = tile_px + 2 * kTileApronPx;
  const int draw_buffer_size = draw_px * draw_px * 4;
  // Buffer pixels per CSS pixel.  Pixel-specified sizes (fonts, stroke
  // widths, label-visibility thresholds) are authored in CSS px and multiplied
  // by this, so they look identical across dpr.  Taken from dpr rather than
  // from tile_px/256: with a device-exact tile size those differ slightly, and
  // a CSS pixel is defined by the display, not by the tile's pixel count.
  const double px_per_css = effective_dpr;
  // The tile's CSS side length, which is 256 only while tile_px is 256*dpr.
  // Drives the sub-resolution cull below, whose threshold is authored in CSS
  // px.
  const double css_tile_px = tile_px / effective_dpr;
  // The OUTPUT (tile_px) buffer returned to the caller.  Every blank/early
  // return yields a transparent tile; the per-chiplet loop draws into
  // `draw_buffer` (allocated below), whose centre is cropped into this buffer
  // after the loop.
  std::vector<unsigned char> world_image_buffer(
      static_cast<size_t>(tile_px) * tile_px * 4, 0);

  // No design loaded at all — return a blank raw RGBA buffer.  The
  // caller (generateTile) will PNG-encode it before sending to the
  // browser.  IMPORTANT: this contract returns *raw pixels*, never PNG
  // bytes; an earlier version PNG-encoded here, which then caused
  // lodepng to error out ("image too small to contain all pixels")
  // when generateTile tried to encode the small PNG buffer as
  // 256×256 RGBA.  We test for getChip(), not getBlock(), because
  // 3DBX/multi-die designs create a HIER design top chiplet that
  // itself has no block — the actual geometry lives in dbChipInst
  // master chips, which the chiplet loop below traverses.
  if (!getChip()) {
    return world_image_buffer;
  }

  // Per-layer colors are resolved per chiplet below, using each chiplet's
  // own dbTech.  A single global getLayerColorMap() call returns an empty
  // map in multi-tech (3DBlox) designs, which would paint every layer in
  // the fallback gray.

  // Determine our tile's bounding box in dbu coordinates.
  const double num_tiles_at_zoom = pow(2, z);
  if (x >= 0 && y >= 0 && x < num_tiles_at_zoom && y < num_tiles_at_zoom) {
    y = num_tiles_at_zoom - 1 - y;  // flip
    const odb::Rect full_bounds = getBounds();
    // Guard against an empty/invalid design footprint.  Without this,
    // tile_dbu_size becomes 0 and `scale` blows up to infinity, which
    // either produces garbage pixels or silently no-ops the render.
    if (full_bounds.maxDXDY() <= 0) {
      return world_image_buffer;
    }
    const double tile_dbu_size = full_bounds.maxDXDY() / num_tiles_at_zoom;
    const double scale = static_cast<double>(tile_px) / tile_dbu_size;
    // The tile itself; the overlays drawn into the output buffer use it.
    const TileFrame tile_frame
        = tileFrame(full_bounds, x, y, tile_dbu_size, scale, px_per_css);
    // The drawing frame: the tile grown by the apron.
    TileFrame world_frame = tile_frame;
    if (kTileApronPx > 0) {
      const double apron_dbu = kTileApronPx / scale;
      const int apron_cull = static_cast<int>(std::ceil(apron_dbu));
      world_frame.origin_x -= apron_dbu;
      world_frame.origin_y -= apron_dbu;
      world_frame.cull = odb::Rect(tile_frame.cull.xMin() - apron_cull,
                                   tile_frame.cull.yMin() - apron_cull,
                                   tile_frame.cull.xMax() + apron_cull,
                                   tile_frame.cull.yMax() + apron_cull);
    }
    const double dbu_x_min_world = world_frame.origin_x;
    const double dbu_y_min_world = world_frame.origin_y;
    const odb::Rect& dbu_tile_world = world_frame.cull;
    // Sub-resolution cull limit (see kMinViewablePx), passed to every Search::*
    // call below.  kMinViewablePx output CSS px in DBU = kMinViewablePx *
    // (DBU per output CSS px), and DBU-per-output-CSS-px = tile_dbu_size /
    // kTileSizeInPixel.  Zoomed in far enough this rounds to 0, which the
    // Search predicates treat as "no cull" — intended: when features are
    // already large there is nothing sub-resolution to drop.
    const int size_limit_dbu = static_cast<int>(
        std::lround(kMinViewablePx * tile_dbu_size / css_tile_px));
    // "Detailed view" (vis.detailed) relaxes the sub-resolution cull so small
    // features stay visible at zoom-out, mirroring the Qt GUI's Misc/"Detailed
    // view": instances are not culled at all (limit 0, like
    // LayoutViewer::instanceSizeLimit() in detailed/module view) and shapes
    // fall back to a 1 px limit (like shapeSizeLimit()) instead of the default
    // kMinViewablePx (5 px).  Off by default, so the moiré fix's 5 px cull is
    // unchanged in the normal view; enabling it knowingly re-admits the dense
    // sub-pixel geometry (and its moiré) — the same trade-off as the Qt view.
    const int instance_size_limit_dbu = vis.detailed ? 0 : size_limit_dbu;
    const int shape_size_limit_dbu
        = vis.detailed
              ? static_cast<int>(std::lround(1.0 * tile_dbu_size / css_tile_px))
              : size_limit_dbu;
    // The geometry the tile request resolves to: which slice of the design it
    // covers and at what resolution.  `y` here is already flipped out of the
    // client's Leaflet convention, so it will not match the requested y.  The
    // micron window depends only on the design bounds and z; tile_px/draw_px
    // and the cull limits are the dpr-derived part.
    const double dbu_per_micron = db_->getDbuPerMicron();
    debugPrint(logger_,
               utl::WEB,
               "tile",
               2,
               "  tile frame: layer={} z={} x={} y_flipped={} "
               "um=({},{})-({},{}) tile_px={} draw_px={} inst_limit_um={} "
               "shape_limit_um={}",
               layer,
               z,
               x,
               y,
               dbuToMicronString(dbu_tile_world.xMin(), dbu_per_micron),
               dbuToMicronString(dbu_tile_world.yMin(), dbu_per_micron),
               dbuToMicronString(dbu_tile_world.xMax(), dbu_per_micron),
               dbuToMicronString(dbu_tile_world.yMax(), dbu_per_micron),
               tile_px,
               draw_px,
               dbuToMicronString(instance_size_limit_dbu, dbu_per_micron),
               dbuToMicronString(shape_size_limit_dbu, dbu_per_micron));

    // One snapshot for the whole tile: taken under a lock here, then read
    // lock-free by the per-chiplet loop below (see GeomCache).
    const std::shared_ptr<const GeomCache> geom_cache = geomCache();
    // Drawing buffer (RGBA, draw_px x draw_px: the tile plus its apron).  The
    // per-chiplet loop draws into this; its centre is cropped into
    // world_image_buffer after the loop, before the overlays are drawn.
    // thread_local so the large buffer is reused across the tiles a thread
    // renders without reallocating.
    static thread_local std::vector<unsigned char> draw_buffer;
    if (draw_buffer.size() != static_cast<size_t>(draw_buffer_size)) {
      draw_buffer.resize(draw_buffer_size);
    }
    std::memset(draw_buffer.data(), 0, draw_buffer_size);
    beginCoverageLog(draw_buffer);

    // Per-chiplet rendering loop.  Mirrors RenderThread::drawChips() in
    // the Qt GUI: walks dbChip → dbChipInst → masterChip and draws each
    // chiplet's block in its own frame, accumulating into the same tile
    // image.  The world tile rect is shifted into each chiplet's local
    // frame for translation-only transforms; non-R0 orientations log
    // and skip for v1 (followup work to support full transforms).
    const std::vector<ChipletNode>& chiplet_nodes = chiplets();
    // Multi-die designs draw the die outline on EVERY layer pass (chiplet
    // demarcation).  Single-die designs draw die+core outlines too (Qt
    // drawChip does it unconditionally), but only on the always-rendered
    // "_instances" pass — drawing on every pass put a gray frame on every
    // tech-layer tile and broke every "expect transparent" test.
    const bool draw_die_outline = chiplet_nodes.size() > 1;
    // Hairline strokes held back for the output-buffer pass below, in world
    // DBU; see the call sites.
    std::vector<odb::Polygon> crisp_outlines;
    auto collect_crisp_outline
        = [&crisp_outlines](const odb::Polygon& poly, const ChipletNode& node) {
            if (poly.getPoints().empty()) {
              return;
            }
            std::vector<odb::Point> pts = poly.getPoints();
            for (odb::Point& pt : pts) {
              node.world_xfm.apply(pt);
            }
            crisp_outlines.emplace_back(std::move(pts));
          };
    // "_instances" pass: instance borders only (no routing) + the always-on
    // die/core outlines.
    const bool instances_only = (layer == "_instances");
    // Held across chiplets so its capacity is reused rather than regrown per
    // chiplet; cleared at the top of each iteration.  Empty and untouched on
    // the R0 fast path.
    std::vector<DeferredLabel> deferred_labels;
    // The self-painting pseudo layer this tile is, if any (see
    // pseudoLayerDefs).
    const auto overlay_it = std::ranges::find_if(
        pseudoLayerDefs(),
        [&layer](const PseudoLayerDef& def) { return layer == def.name; });
    const PseudoLayerDef* overlay
        = overlay_it != pseudoLayerDefs().end() ? &*overlay_it : nullptr;
    // By name: "_modules" without module colors is still not a tech layer.
    const bool pseudo_name = layer == "_modules" || layer == "_clusters"
                             || layer == "_pins" || overlay != nullptr;
    // One copy per tile, pointed at each die's hidden names in turn; only the
    // passes that read layer names need it.
    std::optional<TileVisibility> die_vis_copy;
    if (readsLayerVisibility(layer, vis)
        && !vis.chiplet_hidden_layers.empty()) {
      die_vis_copy.emplace(vis);
    }
    // The die this tile is scoped to, once the loop reaches it.
    const ChipletNode* scoped_node = nullptr;
    for (const ChipletNode& node : chiplet_nodes) {
      // Two dies can share a layer name; a row's tile draws only its own die.
      if (!vis.chiplet.empty() && node.path != vis.chiplet) {
        continue;
      }
      if (!vis.isChipletVisible(node.path)) {
        continue;
      }
      if (die_vis_copy) {
        const auto hidden = vis.chiplet_hidden_layers.find(node.path);
        die_vis_copy->hidden_here = hidden != vis.chiplet_hidden_layers.end()
                                        ? &hidden->second
                                        : nullptr;
      }
      const TileVisibility& die_vis = die_vis_copy ? *die_vis_copy : vis;
      odb::dbBlock* block = node.block;
      if (!block || !node.chip) {
        continue;
      }
      if (!vis.chiplet.empty()) {
        scoped_node = &node;
      }
      odb::dbTech* tech = node.chip->getTech();
      if (!tech) {
        continue;
      }
      // Per-layer colors mirror web::DisplayControls so the GUI and web
      // frontend agree on which color belongs to which layer.  Resolved per
      // chiplet because each chiplet has its own dbTech in 3DBlox designs.
      const auto& layer_colors = getLayerColorMap(tech);

      // Translation-only fast path: the local tile is the world tile
      // shifted by -offset, and pixel coordinates land in the same place
      // because both shape coords and tile origin are in the same local
      // frame.  A non-R0 orientation instead renders the chiplet into a
      // buffer of its own and reverse-maps that buffer into world space
      // below, which places it exactly; what it costs is a nearest-neighbour
      // resample of the fills (the Lanczos decimate downstream hides most of
      // it) and labels, which are held back rather than resampled.
      std::vector<unsigned char> local_image_buffer;
      // We only branch on the 2D part of the orient.  3DBlox "MZ"
      // (mirror about Z) is stored as {orient_2d=R0, mirror_z_=true} in
      // dbOrientType3D / dbTransform; in the XY plane that's the
      // identity, so the R0 fast-path produces correct pixels for a
      // face-down chiplet too.  What a flip does change is the order the
      // layers stack towards the viewer, and that is paint order, not
      // pixels: the frontend reverses a flipped chiplet's draw list from
      // `flipped` in the layer hierarchy.
      const bool use_local
          = (node.world_xfm.getOrient() != odb::dbOrientType::R0);
      if (use_local) {
        local_image_buffer.resize(draw_buffer_size, 0);
      }
      // Alias the buffer the chiplet loop writes into.  In the R0
      // fast-path it's the world buffer (so writes land directly).  In
      // the slow-path it's a per-chiplet local buffer that the
      // reverse-mapping block at the end of this iteration composites
      // back onto world_image_buffer.
      auto& image_buffer = use_local ? local_image_buffer : draw_buffer;

      // Labels of a non-R0 chiplet are held back rather than drawn into the
      // local buffer: the reverse mapping that places that buffer would
      // rotate and mirror the glyphs with it, and an MX or MY chiplet would
      // read its pin and instance names backwards.  A label's *position*
      // belongs to the chiplet and has to travel; its glyphs do not.  So the
      // position is mapped to world space below and the text is drawn upright
      // into the world buffer after compositing.
      deferred_labels.clear();
      auto emit_text = [&](const int px,
                           const int py,
                           std::string_view text,
                           const GlyphCache::FontSize& font,
                           const Color& color,
                           const bool rotated,
                           const int ring) {
        if (!use_local) {
          drawLabelText(image_buffer, px, py, text, font, color, rotated, ring);
          return;
        }
        deferred_labels.push_back(DeferredLabel{
            .px = px,
            .py = py,
            .text_w = getTextWidth(text, font),
            .text = std::string(text),
            .font = font,
            .color = color,
            .rotated = rotated,
            .ring = ring,
        });
      };

      // This tile expressed in the chiplet's own frame.  A translation moves
      // the exact origin by exactly the offset; the query window moves with it.
      TileFrame frame = world_frame;
      if (use_local) {
        odb::dbTransform inv_xfm = node.world_xfm;
        inv_xfm.invert();
        inv_xfm.apply(frame.cull);
        // Every orientation is a multiple of 90° with an integer offset, so
        // the inverse maps the DBU grid onto itself and the window keeps its
        // size: the transformed corner is the local origin.  It is taken off
        // the already-rounded cull rather than off world_frame's exact
        // origin, which costs the same sub-DBU as the fast path.
        frame.origin_x = frame.cull.xMin();
        frame.origin_y = frame.cull.yMin();
      } else {
        const odb::Point xfm_off = node.world_xfm.getOffset();
        frame.origin_x -= xfm_off.x();
        frame.origin_y -= xfm_off.y();
        frame.cull = odb::Rect(dbu_tile_world.xMin() - xfm_off.x(),
                               dbu_tile_world.yMin() - xfm_off.y(),
                               dbu_tile_world.xMax() - xfm_off.x(),
                               dbu_tile_world.yMax() - xfm_off.y());
      }
      // Local aliases: `dbu_tile` clips and queries, the `dbu_*` corners place
      // pixels.  Keep them apart — rounding the latter is what opens a seam.
      const odb::Rect& dbu_tile = frame.cull;
      const double dbu_x_min = frame.origin_x;
      const double dbu_y_min = frame.origin_y;
      // The far corner of the drawing buffer, apron included: frame.origin_*
      // is already moved out by the apron, so adding only the tile's width
      // would stop kTileApronPx short of the tile's own far edge.
      const double dbu_x_max = frame.origin_x + draw_px / scale;
      const double dbu_y_max = frame.origin_y + draw_px / scale;

      // Per-layer fill pattern applied to this layer's own filled shapes:
      // routing segments, special-net shapes/vias and instance pins.  Instance
      // OBS stay solid (drawn with obs_color), matching the Qt GUI, which
      // brushes pins with the layer pattern but fills obstructions solid.
      // pat_ox/pat_oy anchor the pattern in absolute pixel space so the hatch
      // tiles seamlessly.
      const FillPattern layer_pattern = vis.fill_pattern;
      const int pat_ox = patternAnchor(dbu_x_min, scale);
      const int pat_oy = patternAnchor(dbu_y_min, scale);

      // Mirrors RenderThread::drawChip() in the Qt GUI: die outline on
      // every layer pass in multi-die designs (chiplet demarcation), and
      // on the _instances pass for all designs (Qt draws it always;
      // scoping to _instances keeps tech-layer tiles transparent).
      //
      // Collected in WORLD DBU and drawn into the output buffer, under the
      // layer content, after the loop: every chiplet's fills then cover the
      // frame the way Qt's drawChip order does.  Transforming the polygon is
      // also exact for a rotated chiplet, where the fills below fall back to
      // drawing as if R0.
      // Overlays leave the die frame to the layer passes, which draw it under
      // their own shapes.
      if ((draw_die_outline && !overlay) || instances_only) {
        collect_crisp_outline(block->getDieAreaPolygon(), node);
      }
      // Core area outline (Qt drawChip draws it right after the die).
      if (instances_only) {
        collect_crisp_outline(block->getCoreAreaPolygon(), node);
      }
      // Region boundaries: drawRegionsLayer fills them in the band-limited
      // pass and leaves their outline to the crisp one, for the same reason.
      if (layer == "_regions" && vis.regions) {
        for (odb::dbRegion* region : block->getRegions()) {
          for (odb::dbBox* box : region->getBoundaries()) {
            const odb::Rect r = box->getBox();
            // Same cull drawRegionsLayer applies to the fill: a floorplan can
            // carry hundreds of region boxes and only the ones on this tile
            // are worth building a polygon for.
            if (r.area() <= 0 || !r.overlaps(dbu_tile)) {
              continue;
            }
            collect_crisp_outline(odb::Polygon({{r.xMin(), r.yMin()},
                                                {r.xMax(), r.yMin()},
                                                {r.xMax(), r.yMax()},
                                                {r.xMin(), r.yMax()}}),
                                  node);
          }
        }
      }

      odb::dbTechLayer* tech_layer = tech->findLayer(layer.c_str());
      // This die's tech has no such layer, so the die has nothing on it.
      if (!tech_layer && !instances_only && !pseudo_name) {
        continue;
      }

      // This layer's slices of the geometry cache.  Null means no master (resp.
      // no via master) in the design has anything on this layer, so the
      // corresponding draw pass has nothing to do at all.
      const MasterGeomByLayer* layer_master_geom = nullptr;
      const ViaBoxesByMaster* layer_via_boxes = nullptr;
      if (tech_layer) {
        const auto mit = geom_cache->master_geom.find(tech_layer);
        if (mit != geom_cache->master_geom.end()) {
          layer_master_geom = &mit->second;
        }
        const auto vit = geom_cache->via_boxes.find(tech_layer);
        if (vit != geom_cache->via_boxes.end()) {
          layer_via_boxes = &vit->second;
        }
      }

      Color color{.r = 200, .g = 200, .b = 200, .a = 180};
      if (tech_layer) {
        const auto it = layer_colors.find(tech_layer);
        if (it != layer_colors.end()) {
          color = it->second;
        }
      }
      const Color obs_color = color.lighter();

      // Clip a shape's bbox to this tile and paint it.  Shared by every
      // per-layer shape below (routing wires/vias, special-net vias, master
      // obstructions, cell-pin boxes, pin-direction boxes, fills): they all do
      // overlaps -> intersect -> toPixels -> drawFilledRect.  pattern defaults
      // to solid; the shapes that honor the layer fill pattern (routing,
      // special-net, pins) pass layer_pattern, while OBS, fills and markers
      // stay solid by omitting it.
      auto draw_box_in_tile
          = [&](const odb::Rect& box,
                const Color& c,
                const FillPattern pattern = FillPattern::kSolid) {
              if (!box.overlaps(dbu_tile)) {
                return;
              }
              if (pattern == FillPattern::kSolid) {
                // Unclipped: fillCoverageRect needs the shape's real size and
                // clamps to the buffer itself.
                fillCoverageRect(image_buffer,
                                 frame.pxX(box.xMin()),
                                 frame.pxY(box.yMin()),
                                 frame.pxX(box.xMax()),
                                 frame.pxY(box.yMax()),
                                 c,
                                 draw_px);
                return;
              }
              // Passing the buffer side skips a sqrt+lround per shape.
              drawFilledRect(image_buffer,
                             toPixels(frame, box.intersect(dbu_tile)),
                             c,
                             pattern,
                             pat_ox,
                             pat_oy,
                             draw_px);
            };

      // Solid polygons go through coverage like draw_box_in_tile's rects;
      // patterned ones keep fillPolygon's pattern handling.
      auto fill_poly_in_tile = [&](const odb::Polygon& poly,
                                   const Color& c,
                                   const FillPattern pattern) {
        if (pattern == FillPattern::kSolid) {
          fillCoveragePolygon(image_buffer, poly, frame, c, draw_px);
        } else {
          fillPolygon(
              image_buffer, poly, frame, c, /*blend=*/false, pattern, draw_px);
        }
      };

      // The blockage hatch, shared by placement blockages, instance footprints
      // and routing obstructions so one design cannot show three spacings of
      // the same pattern.  Sized from Qt's BDiagPattern (see
      // kBlockageHashPeriodCss).  The period is anchored in absolute pixel
      // space so the hatch is seamless across tile boundaries.
      //
      // Routing obstructions ride along here; Qt draws those in the layer's
      // own colour darkened (drawObstructions), which this does not do.
      //
      // Lit where (x - y) is on the lattice, y counting UP: that is the "/"
      // Qt gets from Qt::BDiagPattern (drawBlockages).  Using (x + y) mirrors
      // the pattern to "\\" -- same texture, but not the one beside it.
      const int hash_period = std::max(
          2,
          static_cast<int>(std::lround(kBlockageHashPeriodCss * px_per_css)));
      const int hash_width = std::max(
          1, static_cast<int>(std::lround(kBlockageHashWidthCss * px_per_css)));
      const int hash_ox = latticeAnchor(dbu_x_min, scale, hash_period);
      const int hash_oy = latticeAnchor(dbu_y_min, scale, hash_period);
      // One CSS px in buffer pixels; invariant for the tile.
      const int stroke = hairlineCss(frame);
      // Walks only the lit pixels: from each row's starting phase, step to the
      // first lit column and stride by the period.  Visiting every pixel and
      // testing `(ix - iy) % period` instead costs a real idiv on 100% of the
      // area to light 10% of it -- affordable when this only ran over the rare
      // dbBlockage, not now that it runs over every instance footprint.
      auto hatch_box_in_tile = [&](const odb::Rect& box) {
        if (!box.overlaps(dbu_tile)) {
          return;
        }
        const odb::Rect draw = toPixels(frame, box.intersect(dbu_tile));
        const int x_lo = std::max(0, draw.xMin());
        const int x_hi = std::min(draw_px, draw.xMax());
        const int y_lo = std::max(0, draw.yMin());
        const int y_hi = std::min(draw_px, draw.yMax());
        for (int iy = y_lo; iy < y_hi; ++iy) {
          const int draw_y = draw_px - 1 - iy;
          // Phase of x_lo on this row, in [0, hash_period).
          int phase = (x_lo + hash_ox - iy - hash_oy) % hash_period;
          if (phase < 0) {
            phase += hash_period;
          }
          // Start of the band holding x_lo; if x_lo has already passed that
          // band, start at the next one.  Bands run [start, start + width).
          int start = x_lo - phase;
          if (phase >= hash_width) {
            start += hash_period;
          }
          for (; start < x_hi; start += hash_period) {
            const int band_end = std::min(x_hi, start + hash_width);
            for (int bx = std::max(start, x_lo); bx < band_end; ++bx) {
              blendPixel(image_buffer, bx, draw_y, kBlockageHash, draw_px);
            }
          }
        }
      };

      // Special "_modules" layer: draw filled module-colored rectangles
      const bool modules_layer = (layer == "_modules" && vis.module_view
                                  && module_colors && !module_colors->empty());
      if (modules_layer) {
        // A flat design has no dbModule tree to color by, so the hierarchy
        // report synthesizes groups from instance names and parks the
        // instance -> group mapping on Search, which drops it when an edit
        // makes it stale.  Null here means the ordinary dbModule path.
        // Fetched once per tile: the lookup inside the loop has to stay a
        // bounds check and an index.
        const std::shared_ptr<const std::vector<uint32_t>> inst_groups
            = search_->instGroups(block);

        // The module-colored overview shows every instance regardless of size
        // (mirrors Qt's instanceSizeLimit() == 0 in module view), so pass 0 —
        // no sub-resolution cull — instead of size_limit_dbu, which would empty
        // the map at zoom-out.
        for (odb::dbInst* inst : search_->searchInsts(block,
                                                      dbu_tile.xMin(),
                                                      dbu_tile.yMin(),
                                                      dbu_tile.xMax(),
                                                      dbu_tile.yMax(),
                                                      /*min_height=*/0)) {
          odb::Rect inst_bbox = inst->getBBox()->getBox();
          if (!dbu_tile.overlaps(inst_bbox)) {
            continue;
          }
          if (inst->getMaster()->isFiller()) {
            continue;
          }
          uint32_t color_key = 0;
          if (inst_groups) {
            const uint32_t inst_id = inst->getId();
            // An instance created since the mapping was built is off its end;
            // group 0 is the top level, which is where an ungrouped instance
            // belongs anyway.
            color_key
                = inst_id < inst_groups->size() ? (*inst_groups)[inst_id] : 0;
          } else {
            odb::dbModule* mod = inst->getModule();
            if (!mod) {
              continue;
            }
            color_key = mod->getId();
          }
          auto it = module_colors->find(color_key);
          if (it == module_colors->end()) {
            continue;
          }
          // A hidden cell type takes its color with it, like Qt's
          // drawModuleView.  After the lookup: classifyInstance inside
          // isInstVisible costs more than a map find.
          if (!vis.isInstVisible(inst, sta_)) {
            continue;
          }
          const Color& c = it->second;
          const int pxl = std::max(
              0, static_cast<int>((inst_bbox.xMin() - dbu_x_min) * scale));
          const int pyl = std::max(
              0, static_cast<int>((inst_bbox.yMin() - dbu_y_min) * scale));
          const int pxh = std::min(
              draw_px - 1,
              static_cast<int>(
                  std::ceil((inst_bbox.xMax() - dbu_x_min) * scale)));
          const int pyh = std::min(
              draw_px - 1,
              static_cast<int>(
                  std::ceil((inst_bbox.yMax() - dbu_y_min) * scale)));
          for (int iy = pyl; iy < pyh; ++iy) {
            for (int ix = pxl; ix < pxh; ++ix) {
              blendPixel(image_buffer, ix, draw_px - 1 - iy, c, draw_px);
            }
          }
        }
      }

      // Special "_clusters" layer: the same, keyed by the instance's dbGroup.
      // Its own block rather than a shared helper: the two differ only in the
      // key, and the loop is hot enough that the indirection would show.
      const bool clusters_layer = (layer == "_clusters" && vis.cluster_view
                                   && group_colors && !group_colors->empty());
      if (clusters_layer) {
        for (odb::dbInst* inst : search_->searchInsts(block,
                                                      dbu_tile.xMin(),
                                                      dbu_tile.yMin(),
                                                      dbu_tile.xMax(),
                                                      dbu_tile.yMax(),
                                                      /*min_height=*/0)) {
          // First: most instances of a partly clustered design have no group.
          odb::dbGroup* group = inst->getGroup();
          if (group == nullptr) {
            continue;
          }
          odb::Rect inst_bbox = inst->getBBox()->getBox();
          if (!dbu_tile.overlaps(inst_bbox)) {
            continue;
          }
          if (inst->getMaster()->isFiller()) {
            continue;
          }
          auto it = group_colors->find(group->getId());
          if (it == group_colors->end()) {
            continue;
          }
          // A hidden cell type takes its color with it, like Qt's
          // drawModuleView.  After the lookup: classifyInstance inside
          // isInstVisible costs more than a map find.
          if (!vis.isInstVisible(inst, sta_)) {
            continue;
          }
          const Color c = it->second;
          const int pxl = std::max(
              0, static_cast<int>((inst_bbox.xMin() - dbu_x_min) * scale));
          const int pyl = std::max(
              0, static_cast<int>((inst_bbox.yMin() - dbu_y_min) * scale));
          const int pxh = std::min(
              draw_px - 1,
              static_cast<int>(
                  std::ceil((inst_bbox.xMax() - dbu_x_min) * scale)));
          const int pyh = std::min(
              draw_px - 1,
              static_cast<int>(
                  std::ceil((inst_bbox.yMax() - dbu_y_min) * scale)));
          for (int iy = pyl; iy < pyh; ++iy) {
            for (int ix = pxl; ix < pxh; ++ix) {
              blendPixel(image_buffer, ix, draw_px - 1 - iy, c, draw_px);
            }
          }
        }
      }

      // Special "_pins" layer: draw IO pin direction markers
      const bool pins_layer = (layer == "_pins");
      if (pins_layer && vis.pins) {
        const odb::Rect die_area = block->getDieArea();
        // Match GUI: scale markers to min(die, viewport) so they shrink
        // when zoomed in (GUI renderThread.cpp:1598-1602).  The viewport is
        // one tile unless the caller named the view it is compositing --
        // see TileVisibility::view_extent_dbu.
        const int die_max_dim = std::max(die_area.dx(), die_area.dy());
        const int view_extent = vis.view_extent_dbu > 0
                                    ? vis.view_extent_dbu
                                    : static_cast<int>(tile_dbu_size);
        const int effective_dim = std::min(die_max_dim, view_extent);
        const int pin_max_size
            = std::max(static_cast<int>(kPinMarkerSizeRatio * effective_dim),
                       kMinPinMarkerSize);
        const int qw = pin_max_size / 4;  // quarter-width of marker

        // Show pin names when the full (die-relative) marker is large enough
        // in pixels.  pin_max_size shrinks with zoom, but the die-relative
        // size grows as scale increases, so names appear when zoomed in.
        const int die_pin_size
            = std::max(static_cast<int>(kPinMarkerSizeRatio * die_max_dim),
                       kMinPinMarkerSize);
        // Truncated in double: deep in a large die this passes an int.
        const bool draw_pin_names = (std::trunc(die_pin_size * scale)
                                     >= kMinPinNameSizePixels * px_per_css);
        // Fonts are sized in buffer pixels so labels come out the intended
        // CSS size on every display.
        const auto pin_label_font = fontAtlasGetFont(
            static_cast<int>(std::lround(kPinLabelFontHeight * px_per_css)));

        // Marker templates (same as GUI renderThread.cpp).
        // Defined for "top edge" orientation; rotated per actual edge.
        using Pts = std::vector<odb::Point>;
        const Pts in_marker{// arrow pointing into block
                            {qw, pin_max_size},
                            {0, 0},
                            {-qw, pin_max_size},
                            {qw, pin_max_size}};
        const Pts out_marker{// arrow pointing out of block
                             {0, pin_max_size},
                             {-qw, 0},
                             {qw, 0},
                             {0, pin_max_size}};
        const Pts bi_marker{// diamond
                            {0, 0},
                            {-qw, pin_max_size / 2},
                            {0, pin_max_size},
                            {qw, pin_max_size / 2},
                            {0, 0}};

        // Iterate per-box like the GUI (each dbBox gets its own marker).
        for (odb::dbBTerm* term : block->getBTerms()) {
          // Respect net-type visibility (Power, Ground, etc.).
          if (!vis.isNetVisible(term->getNet())) {
            continue;
          }
          for (odb::dbBPin* pin : term->getBPins()) {
            const odb::dbPlacementStatus status = pin->getPlacementStatus();
            if (status == odb::dbPlacementStatus::NONE
                || status == odb::dbPlacementStatus::UNPLACED) {
              continue;
            }

            for (odb::dbBox* box : pin->getBoxes()) {
              if (!box) {
                continue;
              }

              // Skip pins on hidden tech layers.
              odb::dbTechLayer* box_layer = box->getTechLayer();
              if (box_layer && !die_vis.isLayerShown(box_layer)) {
                continue;
              }

              const odb::Rect box_rect = box->getBox();

              // Layer color for this box.
              Color marker_color{.r = 200, .g = 200, .b = 200, .a = 220};
              odb::dbTechLayer* pin_layer = box->getTechLayer();
              if (pin_layer) {
                const auto it = layer_colors.find(pin_layer);
                if (it != layer_colors.end()) {
                  marker_color = it->second;
                  marker_color.a = 220;
                }
              }

              // Center and edge distances from this specific box.
              const odb::Point pin_center = box_rect.center();

              const int dist_to_left
                  = std::abs(box_rect.xMin() - die_area.xMin());
              const int dist_to_right
                  = std::abs(box_rect.xMax() - die_area.xMax());
              const int dist_to_top
                  = std::abs(box_rect.yMax() - die_area.yMax());
              const int dist_to_bot
                  = std::abs(box_rect.yMin() - die_area.yMin());
              const std::array<int, 4> dists{
                  dist_to_left, dist_to_right, dist_to_top, dist_to_bot};
              const int arg_min = static_cast<int>(std::distance(
                  dists.begin(), std::ranges::min_element(dists)));

              odb::dbTransform xfm(pin_center);
              if (arg_min == 0) {  // left
                xfm.setOrient(odb::dbOrientType::R90);
                if (dist_to_left == 0) {
                  xfm.setOffset({die_area.xMin(), pin_center.y()});
                }
              } else if (arg_min == 1) {  // right
                xfm.setOrient(odb::dbOrientType::R270);
                if (dist_to_right == 0) {
                  xfm.setOffset({die_area.xMax(), pin_center.y()});
                }
              } else if (arg_min == 2) {  // top
                // No rotation needed.
                if (dist_to_top == 0) {
                  xfm.setOffset({pin_center.x(), die_area.yMax()});
                }
              } else {  // bottom
                xfm.setOrient(odb::dbOrientType::MX);
                if (dist_to_bot == 0) {
                  xfm.setOffset({pin_center.x(), die_area.yMin()});
                }
              }

              // Select template based on IO direction.
              const Pts* tmpl = &bi_marker;
              const auto pin_dir = term->getIoType();
              if (pin_dir == odb::dbIoType::INPUT) {
                tmpl = &in_marker;
              } else if (pin_dir == odb::dbIoType::OUTPUT) {
                tmpl = &out_marker;
              }

              // Transform template to final marker polygon.
              std::vector<odb::Point> marker_pts;
              marker_pts.reserve(tmpl->size());
              for (const auto& pt : *tmpl) {
                odb::Point new_pt = pt;
                xfm.apply(new_pt);
                marker_pts.push_back(new_pt);
              }
              const odb::Polygon marker_poly(marker_pts);

              // Only draw if marker intersects this tile.  vis.pin_markers
              // gates the direction arrow alone: the BTerm's own shape below
              // belongs to vis.pins and the label to vis.pin_names, as in the
              // Qt display controls.
              const odb::Rect marker_bbox = marker_poly.getEnclosingRect();
              if (vis.pin_markers && marker_bbox.overlaps(dbu_tile)) {
                fill_poly_in_tile(
                    marker_poly, marker_color, FillPattern::kSolid);
              }

              // Draw the box rect itself (same as GUI painter.drawRect).
              draw_box_in_tile(box_rect, marker_color);

              // Draw pin name label when zoomed in enough.
              if (draw_pin_names && vis.pin_names) {
                const std::string name = term->getName();
                const odb::Point anchor_pt = xfm.getOffset();
                const int text_w = getTextWidth(name, pin_label_font);
                const int text_h = getTextHeight(pin_label_font);
                const int text_margin_px = 3;
                const bool rotated = (arg_min == 2 || arg_min == 3);

                // For rotated text, width/height swap.
                const int block_w = rotated ? text_h : text_w;
                const int block_h = rotated ? text_w : text_h;

                // Convert anchor to pixel coords.
                const int anchor_px = static_cast<int>(
                    (anchor_pt.x() - dbu_tile.xMin()) * scale);
                const int anchor_py_raw = static_cast<int>(
                    (anchor_pt.y() - dbu_tile.yMin()) * scale);
                const int anchor_py = draw_px - 1 - anchor_py_raw;

                // Position text outward (away from die center), matching the
                // GUI.
                const int marker_px = static_cast<int>(pin_max_size * scale);
                int px;
                int py;
                if (arg_min == 0) {  // left — text to the left (outward)
                  px = anchor_px - marker_px - text_margin_px - text_w;
                  py = anchor_py - text_h / 2;
                } else if (arg_min
                           == 1) {  // right — text to the right (outward)
                  px = anchor_px + marker_px + text_margin_px;
                  py = anchor_py - text_h / 2;
                } else if (arg_min
                           == 2) {  // top — rotated, above marker (outward)
                  px = anchor_px - block_w / 2;
                  py = anchor_py - marker_px - text_margin_px - block_h;
                } else {  // bottom — rotated, below marker (outward)
                  px = anchor_px - block_w / 2;
                  py = anchor_py + marker_px + text_margin_px;
                }

                if (px > -block_w && px < draw_px && py > -block_h
                    && py < draw_px) {
                  const Color text_color{.r = marker_color.r,
                                         .g = marker_color.g,
                                         .b = marker_color.b,
                                         .a = 255};
                  emit_text(
                      px, py, name, pin_label_font, text_color, rotated, 0);
                }
              }
            }
          }
        }
      }

      if (overlay && anyGroupOn(overlay->shown_by, vis)) {
        (this->*overlay->painter)(
            image_buffer, block, frame, die_vis, emit_text);
      }

      // On a tech-layer tile the per-instance pass paints only master
      // obstructions (vis.blockages) and cell-pin shapes (vis.inst_pins).  It
      // draws nothing when both are off, or when no master has geometry on this
      // layer at all (implant/marker layers, upper metals) — yet the query
      // still runs, and at zoom-out its box spans the design, so it walks every
      // instance and throws the result away.  Skip it in those cases.  The
      // _instances tile has no tech layer and always draws.
      const bool inst_pass_draws
          = instances_only
            || ((vis.blockages || vis.inst_pins) && layer_master_geom);

      // Pseudo layers ("_modules", "_clusters", "_pins" and the overlays
      // above) handle their own drawing; skip all other drawing (instances,
      // routing, etc.).  By name, not by `modules_layer`: an overlay whose
      // flag is off, or that has no colors, must draw nothing rather than
      // fall through to the instances pass.
      if (!pseudo_name) {
        // Draw instances.  instance_size_limit_dbu culls sub-resolution
        // instances at the RTree level (Qt-parity), so dense bump arrays vanish
        // at zoom-out — unless "Detailed view" is on, which sets the limit to
        // 0.  Their names and pin names are drawn on _inst_labels.
        const Search::InstRange insts
            = inst_pass_draws ? search_->searchInsts(block,
                                                     dbu_tile.xMin(),
                                                     dbu_tile.yMin(),
                                                     dbu_tile.xMax(),
                                                     dbu_tile.yMax(),
                                                     instance_size_limit_dbu)
                              : Search::InstRange{};
        for (odb::dbInst* inst : insts) {
          odb::Rect inst_bbox = inst->getBBox()->getBox();
          if (!dbu_tile.overlaps(inst_bbox)) {
            continue;
          }
          odb::dbMaster* master = inst->getMaster();

          if (!vis.isInstVisible(inst, sta_)) {
            continue;
          }
          const int xl = inst_bbox.xMin();
          const int yl = inst_bbox.yMin();
          const int xh = inst_bbox.xMax();
          const int yh = inst_bbox.yMax();

          const int64_t pixel_xl = (int64_t) ((xl - dbu_x_min) * scale);
          const int64_t pixel_yl = (int64_t) ((yl - dbu_y_min) * scale);
          const int64_t pixel_xh
              = (int64_t) std::ceil((xh - dbu_x_min) * scale);
          const int64_t pixel_yh
              = (int64_t) std::ceil((yh - dbu_y_min) * scale);

          const int loop_xl = std::clamp<int64_t>(pixel_xl, 0, draw_px);
          const int loop_yl = std::clamp<int64_t>(pixel_yl, 0, draw_px);
          const int loop_xh = std::clamp<int64_t>(pixel_xh, 0, draw_px);
          const int loop_yh = std::clamp<int64_t>(pixel_yh, 0, draw_px);

          const int draw_xl = std::clamp<int64_t>(pixel_xl, 0, draw_px - 1);
          const int draw_yl = std::clamp<int64_t>(pixel_yl, 0, draw_px - 1);
          const int draw_xh = std::clamp<int64_t>(pixel_xh, 0, draw_px - 1);
          const int draw_yh = std::clamp<int64_t>(pixel_yh, 0, draw_px - 1);

          // In the default view sub-resolution instances (incl. dense bump
          // arrays) were already culled by searchInsts(size_limit_dbu) above,
          // matching the Qt GUI.  "Detailed view" passes 0 and relies on the
          // coverage footprint below.

          // An instance too small for its outline to read as an outline is
          // drawn as its footprint under coverage, so a dense sub-pixel array
          // carries ink in proportion to its area instead of a
          // phase-dependent 1-2 px per instance.
          const double inst_w_px = (xh - xl) * scale;
          const double inst_h_px = (yh - yl) * scale;
          const bool coverage_inst
              = instances_only
                && std::min(inst_w_px, inst_h_px) < kCoverageInstancePx;
          if (coverage_inst) {
            // Unclipped, for the same reason as draw_box_in_tile.
            fillCoverageRect(image_buffer,
                             (xl - dbu_x_min) * scale,
                             (yl - dbu_y_min) * scale,
                             (xh - dbu_x_min) * scale,
                             (yh - dbu_y_min) * scale,
                             kOutlineGray,
                             draw_px);
          } else if (instances_only) {
            // Draw the rectangle border (instances-only layer)
            if (dbu_x_min <= xl && xl <= dbu_x_max) {
              for (int iy = loop_yl; iy < loop_yh; ++iy) {
                const int draw_y = (draw_px - 1 - iy);
                setPixel(image_buffer, draw_xl, draw_y, kOutlineGray);
              }
            }
            if (dbu_x_min <= xh && xh <= dbu_x_max) {
              for (int iy = loop_yl; iy < loop_yh; ++iy) {
                const int draw_y = (draw_px - 1 - iy);
                setPixel(image_buffer, draw_xh, draw_y, kOutlineGray);
              }
            }
            if (dbu_y_min <= yl && yl <= dbu_y_max) {
              const int draw_y = (draw_px - 1 - draw_yl);
              const int width = loop_xh - loop_xl;
              if (width > 0) {
                unsigned char* row
                    = &image_buffer[(draw_y * draw_px + loop_xl) * 4];
                fillSpan({row, static_cast<size_t>(width) * 4}, kOutlineGray);
              }
            }
            if (dbu_y_min <= yh && yh <= dbu_y_max) {
              const int draw_y = (draw_px - 1 - draw_yh);
              const int width = loop_xh - loop_xl;
              if (width > 0) {
                unsigned char* row
                    = &image_buffer[(draw_y * draw_px + loop_xl) * 4];
                fillSpan({row, static_cast<size_t>(width) * 4}, kOutlineGray);
              }
            }

            // Instances wear the blockage hatch too, over their own footprint
            // grown by the halo -- which is what makes a lone macro read as a
            // solid object rather than an empty frame.  Painted over the
            // border, as Qt does.
            if (vis.placement_blockages) {
              // Despite the name, getTransformedHalo() returns non-negative
              // MARGINS -- setHalo()'s left/bottom/right/top, oriented -- and
              // not a rect in world space, so they grow the bbox rather than
              // replace it.  Same arithmetic as RenderThread::drawBlockages.
              const odb::Rect halo = inst->getTransformedHalo();
              hatch_box_in_tile(odb::Rect{xl - halo.xMin(),
                                          yl - halo.yMin(),
                                          xh + halo.xMax(),
                                          yh + halo.yMax()});
            }

            // Qt gates the tag on the MASTER's height in DBU against
            // nominalViewableResolution(), which size_limit_dbu already is.
            if (master->getHeight() >= size_limit_dbu) {
              drawOrientationTag(image_buffer, inst, frame, draw_px, stroke);
            }
          } else if (const MasterLayerGeom* mg
                     = findMasterGeom(layer_master_geom, master)) {
            // Layer-specific obstructions and pins, read straight out of the
            // geometry cache: this master's shapes ON THIS LAYER, with no
            // getTechLayer() calls and no walk over geometry belonging to other
            // layers.  A master with nothing here was already skipped by
            // findMasterGeom returning null.
            const odb::dbTransform xfm = inst->getTransform();

            if (vis.blockages) {
              for (const odb::Polygon& src : mg->obs_polys) {
                odb::Polygon poly = src;
                xfm.apply(poly);
                fill_poly_in_tile(poly, obs_color, FillPattern::kSolid);
              }
              for (const odb::Rect& src : mg->obs_boxes) {
                odb::Rect box = src;
                xfm.apply(box);
                draw_box_in_tile(box, obs_color);
              }
            }

            if (vis.inst_pins) {
              for (const odb::Polygon& src : mg->pin_polys) {
                odb::Polygon poly = src;
                xfm.apply(poly);
                fill_poly_in_tile(poly, color, layer_pattern);
              }
              for (const odb::Rect& src : mg->pin_boxes) {
                odb::Rect box = src;
                xfm.apply(box);
                draw_box_in_tile(box, color, layer_pattern);
              }
            }
          }
        }

        // Draw routing shapes (wires, vias) and BTerm shapes on top of
        // instances
        if (!instances_only && tech_layer && (vis.routing || vis.pins)) {
          for (const auto& shape :
               search_->searchBoxShapes(block,
                                        tech_layer,
                                        dbu_tile.xMin(),
                                        dbu_tile.yMin(),
                                        dbu_tile.xMax(),
                                        dbu_tile.yMax(),
                                        shape_size_limit_dbu)) {
            const auto type = std::get<1>(shape);
            if (type == Search::kBterm && !vis.pins) {
              continue;
            }
            if (type == Search::kWire
                && !(vis.routing && vis.routing_segments)) {
              continue;
            }
            if (type == Search::kVia && !(vis.routing && vis.routing_vias)) {
              continue;
            }
            odb::dbNet* net = std::get<2>(shape);
            if (!vis.isNetVisible(net)) {
              continue;
            }
            // A pin with no net belongs to no focused net.
            if (focus_net_ids != nullptr
                && (net == nullptr || !focus_net_ids->contains(net->getId()))) {
              continue;
            }
            const odb::Rect& box = std::get<0>(shape);
            draw_box_in_tile(box, color, layer_pattern);
          }
        }

        // Draw special net shapes (power/ground straps) on top of instances
        if (!instances_only && tech_layer && vis.special_nets
            && vis.srouting_segments) {
          for (const auto& shape :
               search_->searchSNetShapes(block,
                                         tech_layer,
                                         dbu_tile.xMin(),
                                         dbu_tile.yMin(),
                                         dbu_tile.xMax(),
                                         dbu_tile.yMax(),
                                         shape_size_limit_dbu)) {
            odb::dbNet* snet = std::get<2>(shape);
            if (!vis.isNetVisible(snet)) {
              continue;
            }
            if (focus_net_ids != nullptr
                && !focus_net_ids->contains(snet->getId())) {
              continue;
            }
            const odb::Rect box = std::get<0>(shape)->getBox();
            if (!box.overlaps(dbu_tile)) {
              continue;
            }
            const odb::Polygon& poly = std::get<1>(shape);
            fill_poly_in_tile(poly, color, layer_pattern);
          }
        }

        // Draw special net vias — decompose into individual cut boxes
        // layer_via_boxes null ⇒ no via master in the design has a box on this
        // layer, so the search would return vias none of whose boxes could be
        // drawn.  Skip the query too, not just the inner loop.
        if (!instances_only && tech_layer && vis.special_nets
            && vis.srouting_vias && layer_via_boxes) {
          for (const auto& shape :
               search_->searchSNetViaShapes(block,
                                            tech_layer,
                                            dbu_tile.xMin(),
                                            dbu_tile.yMin(),
                                            dbu_tile.xMax(),
                                            dbu_tile.yMax(),
                                            shape_size_limit_dbu)) {
            odb::dbNet* via_net = std::get<1>(shape);
            if (!vis.isNetVisible(via_net)) {
              continue;
            }
            if (focus_net_ids != nullptr
                && !focus_net_ids->contains(via_net->getId())) {
              continue;
            }
            odb::dbSBox* sbox = std::get<0>(shape);
            const std::vector<odb::Rect>* via_boxes
                = findViaBoxes(layer_via_boxes, sbox);
            if (!via_boxes) {
              continue;
            }
            const odb::Point origin((sbox->xMin() + sbox->xMax()) / 2,
                                    (sbox->yMin() + sbox->yMax()) / 2);
            for (const odb::Rect& src : *via_boxes) {
              odb::Rect box = src;
              box.moveDelta(origin.x(), origin.y());
              draw_box_in_tile(box, color, layer_pattern);
            }
          }
        }

        // Draw via enclosures from adjacent cut layers onto this metal layer.
        // Vias are indexed by their cut layer in the search structure.  When
        // rendering a routing layer we look up the cut layers immediately above
        // and below, search for vias there, and draw only the enclosure boxes
        // that belong to the current routing layer.
        if (!instances_only && tech_layer && vis.special_nets
            && vis.srouting_vias && layer_via_boxes
            && tech_layer->getType() == odb::dbTechLayerType::ROUTING) {
          odb::dbTechLayer* adj_cuts[2]
              = {tech_layer->getLowerLayer(), tech_layer->getUpperLayer()};
          for (odb::dbTechLayer* cut_layer : adj_cuts) {
            if (!cut_layer
                || cut_layer->getType() != odb::dbTechLayerType::CUT) {
              continue;
            }
            for (const auto& shape :
                 search_->searchSNetViaShapes(block,
                                              cut_layer,
                                              dbu_tile.xMin(),
                                              dbu_tile.yMin(),
                                              dbu_tile.xMax(),
                                              dbu_tile.yMax(),
                                              shape_size_limit_dbu)) {
              odb::dbNet* via_net = std::get<1>(shape);
              if (!vis.isNetVisible(via_net)) {
                continue;
              }
              if (focus_net_ids != nullptr
                  && !focus_net_ids->contains(via_net->getId())) {
                continue;
              }
              odb::dbSBox* sbox = std::get<0>(shape);
              // Indexed by the layer being DRAWN (tech_layer, the routing
              // layer), not the cut layer being searched — these are the via's
              // enclosure boxes landing on this metal.
              const std::vector<odb::Rect>* via_boxes
                  = findViaBoxes(layer_via_boxes, sbox);
              if (!via_boxes) {
                continue;
              }
              const odb::Point origin((sbox->xMin() + sbox->xMax()) / 2,
                                      (sbox->yMin() + sbox->yMax()) / 2);
              for (const odb::Rect& src : *via_boxes) {
                odb::Rect box = src;
                box.moveDelta(origin.x(), origin.y());
                draw_box_in_tile(box, color, layer_pattern);
              }
            }
          }
        }

        // Draw placement blockages (dbBlockage) on the _instances layer; the
        // instance footprints above wear the same hatch.
        if (instances_only && vis.placement_blockages) {
          for (odb::dbBlockage* blk :
               search_->searchBlockages(block,
                                        dbu_tile.xMin(),
                                        dbu_tile.yMin(),
                                        dbu_tile.xMax(),
                                        dbu_tile.yMax(),
                                        shape_size_limit_dbu)) {
            hatch_box_in_tile(blk->getBBox()->getBox());
          }
        }

        // Draw routing obstructions (dbObstruction) on per-layer tiles.
        if (!instances_only && tech_layer && vis.routing_obstructions) {
          for (odb::dbObstruction* obs :
               search_->searchObstructions(block,
                                           tech_layer,
                                           dbu_tile.xMin(),
                                           dbu_tile.yMin(),
                                           dbu_tile.xMax(),
                                           dbu_tile.yMax(),
                                           shape_size_limit_dbu)) {
            hatch_box_in_tile(obs->getBBox()->getBox());
          }
        }

        // Draw metal fill (dbFill) on per-layer tiles, in the GUI's darker
        // variant of the layer color.
        if (!instances_only && tech_layer && vis.fills) {
          const Color fill_color = color.lighter(50);
          // Cull sub-pixel fills at low zoom, mirroring the GUI's shape_limit
          // (renderThread.cpp passes fineViewableResolution).  scale is
          // pixels/DBU, so 1/scale is the DBU span of one pixel; 0 at high
          // zoom leaves searchFills unfiltered.
          const int min_size = static_cast<int>(1.0 / scale);
          for (odb::dbFill* fill : search_->searchFills(block,
                                                        tech_layer,
                                                        dbu_tile.xMin(),
                                                        dbu_tile.yMin(),
                                                        dbu_tile.xMax(),
                                                        dbu_tile.yMax(),
                                                        min_size)) {
            odb::Rect box;
            fill->getRect(box);
            draw_box_in_tile(box, fill_color);
          }
        }

        // Draw rows (and individual sites when zoomed in) on _instances layer.
        if (instances_only && vis.rows) {
          const Color row_color{
              .r = 60, .g = 180, .b = 60, .a = 180};  // green outlines

          // outlineRectInTile, not a local pixel loop: a row spans the core, so
          // converting its rect whole and walking that span costs one iteration
          // per pixel of the row's full width on EVERY tile it crosses -- tens
          // of millions at deep zoom, nearly all of them rejected -- and feeds
          // unclamped doubles to odb::Rect's int constructor on the way.  It
          // also strokes hairlineCss rather than a single buffer pixel, so a
          // row keeps its CSS width on HiDPI displays.
          for (const auto& [row_rect, row] :
               search_->searchRows(block,
                                   dbu_tile.xMin(),
                                   dbu_tile.yMin(),
                                   dbu_tile.xMax(),
                                   dbu_tile.yMax(),
                                   shape_size_limit_dbu)) {
            if (!row_rect.overlaps(dbu_tile)) {
              continue;
            }
            odb::dbSite* site = row->getSite();
            if (site && !vis.isSiteVisible(site->getName())) {
              continue;
            }

            // Always draw the row outline.
            outlineRectInTile(image_buffer, row_rect, row_color, frame);

            // Draw individual sites when zoomed in enough (site >= 5px).
            // Matches GUI nominalViewableResolution threshold.
            if (site) {
              int site_w = site->getWidth();
              int site_h = site->getHeight();

              // Swap dimensions for rotated orientations.
              switch (row->getOrient().getValue()) {
                case odb::dbOrientType::R90:
                case odb::dbOrientType::R270:
                case odb::dbOrientType::MYR90:
                case odb::dbOrientType::MXR90:
                  std::swap(site_w, site_h);
                  break;
                default:
                  break;
              }

              const int site_w_px = static_cast<int>(site_w * scale);
              if (site_w_px >= 5 * px_per_css) {
                const odb::Point origin = row->getOrigin();
                const int spacing = row->getSpacing();
                const int count = row->getSiteCount();
                const bool horizontal
                    = (row->getDirection() == odb::dbRowDir::HORIZONTAL);

                // Sites are evenly spaced along one axis, so seek to the first
                // one the tile can see instead of walking all of them: a row
                // holds thousands, and this runs once per tile, at a zoom where
                // the tile spans a handful.  Qt walks the whole row, but does
                // it once per repaint rather than once per tile.
                const int64_t lo
                    = horizontal
                          ? (int64_t) dbu_tile.xMin() - origin.x() - site_w
                          : (int64_t) dbu_tile.yMin() - origin.y() - site_h;
                const int64_t hi = horizontal
                                       ? (int64_t) dbu_tile.xMax() - origin.x()
                                       : (int64_t) dbu_tile.yMax() - origin.y();
                int64_t i_begin = 0;
                int64_t i_end = count;
                if (spacing > 0) {
                  // Numerators are forced non-negative, so C++ truncation
                  // toward zero coincides with floor.
                  i_begin = std::min<int64_t>(
                      std::max<int64_t>(lo, 0) / spacing, count);
                  i_end
                      = hi < 0 ? 0 : std::min<int64_t>(hi / spacing + 1, count);
                } else {
                  // Every site sits on the origin; one rect covers them all.
                  i_end = std::min<int64_t>(1, count);
                }

                odb::Point pt = origin;
                if (horizontal) {
                  pt.addX(static_cast<int>(i_begin * spacing));
                } else {
                  pt.addY(static_cast<int>(i_begin * spacing));
                }
                for (int64_t i = i_begin; i < i_end; ++i) {
                  const odb::Rect site_rect(
                      pt.x(), pt.y(), pt.x() + site_w, pt.y() + site_h);
                  if (site_rect.overlaps(dbu_tile)) {
                    outlineRectInTile(
                        image_buffer, site_rect, row_color, frame);
                  }
                  if (horizontal) {
                    pt.addX(spacing);
                  } else {
                    pt.addY(spacing);
                  }
                }
              }
            }
          }
        }

        // Draw tracks on per-layer tiles
        if (!instances_only && tech_layer
            && (vis.tracks_pref || vis.tracks_non_pref)) {
          odb::dbTrackGrid* grid = block->findTrackGrid(tech_layer);
          debugPrint(logger_,
                     utl::WEB,
                     "tile",
                     1,
                     "tracks: layer={} grid={} pref={} non_pref={}",
                     layer,
                     grid != nullptr,
                     vis.tracks_pref,
                     vis.tracks_non_pref);
          // Clip the tracks to the die area, as the Qt GUI does
          // (RenderThread::drawTracks: draw_bounds = die.intersect(bounds)).
          // A track line drawn to the tile edge runs past the chip in any
          // design whose block bbox reaches beyond the die area — and the
          // viewport follows that bbox (see getBounds) — leaving tracks
          // floating outside the die.  Same shape as drawGCellGridLayer.
          const odb::Rect die_area = block->getDieArea();
          if (grid && dbu_tile.intersects(die_area)) {
            const odb::Rect draw_bounds = dbu_tile.intersect(die_area);
            // Span of the clipped region in buffer pixels (Y flipped).  Shared
            // by every track of this tile, so neighbouring tiles agree on where
            // the lines stop and the seams stay aligned.
            const int pxl = toPxX(draw_bounds.xMin(), frame);
            const int pxh = toPxX(draw_bounds.xMax(), frame);
            const int pyl = toPxY(draw_bounds.yMin(), frame, draw_px);
            const int pyh = toPxY(draw_bounds.yMax(), frame, draw_px);

            Color track_color = color;
            track_color.a = 150;
            const bool is_horizontal
                = tech_layer->getDirection() == odb::dbTechLayerDir::HORIZONTAL;
            // One buffer pixel, as before this clip existed: hairlineCss()
            // would read as a thickness change rather than the intended
            // geometry fix.  drawLine composites with blendPixel, so the
            // 150-alpha blend is unchanged too.
            constexpr int kTrackWidth = 1;

            // Walk only the lines inside `draw_bounds`, over odb's own
            // (memoized, sorted) grid vector.  dbTrackGrid offers a
            // const-ref accessor next to the out-parameter one, so neither
            // the copy nor the full scan is needed: metal1 of bp_quad has
            // 18 947 x-tracks, and the copy alone was ~178 KB per layer-tile.
            // drawGCellGridLayer keeps a cache of its own only because
            // dbGCellGrid lacks this accessor.
            const auto draw_clipped = [&](const std::vector<int>& lines,
                                          const int lo,
                                          const int hi,
                                          const auto& draw_one) {
              for (auto it = std::ranges::lower_bound(lines, lo);
                   it != lines.end() && *it <= hi;
                   ++it) {
                draw_one(*it);
              }
            };

            // X-direction tracks (vertical lines on screen)
            // Preferred for vertical layers, non-preferred for horizontal
            // layers
            if ((!is_horizontal && vis.tracks_pref)
                || (is_horizontal && vis.tracks_non_pref)) {
              const std::vector<int>& x_grid = grid->getGridX();
              debugPrint(logger_,
                         utl::WEB,
                         "tile",
                         1,
                         "  x_tracks: count={} tile=[{},{},{},{}]",
                         x_grid.size(),
                         dbu_tile.xMin(),
                         dbu_tile.yMin(),
                         dbu_tile.xMax(),
                         dbu_tile.yMax());
              draw_clipped(
                  x_grid, draw_bounds.xMin(), draw_bounds.xMax(), [&](int tx) {
                    const int px = toPxX(tx, frame);
                    drawLine(image_buffer,
                             px,
                             pyl,
                             px,
                             pyh,
                             track_color,
                             kTrackWidth);
                  });
            }

            // Y-direction tracks (horizontal lines on screen)
            // Preferred for horizontal layers, non-preferred for vertical
            // layers
            if ((is_horizontal && vis.tracks_pref)
                || (!is_horizontal && vis.tracks_non_pref)) {
              const std::vector<int>& y_grid = grid->getGridY();
              debugPrint(logger_,
                         utl::WEB,
                         "tile",
                         1,
                         "  y_tracks: count={}",
                         y_grid.size());
              draw_clipped(
                  y_grid, draw_bounds.yMin(), draw_bounds.yMax(), [&](int ty) {
                    const int py = toPxY(ty, frame, draw_px);
                    drawLine(image_buffer,
                             pxl,
                             py,
                             pxh,
                             py,
                             track_color,
                             kTrackWidth);
                  });
            }
          }
        }

      }  // end if (!pseudo_name)

      if (use_local && anyNonZero(local_image_buffer)) {
        // Slow-path compositing for chiplets with non-R0 orientations.
        // Forward-mapping (iterate the local buffer, write to world)
        // leaves gaps when the rotation is non-identity because some
        // world pixels never get a source.  We do reverse-mapping
        // instead: for each world destination pixel we map back into
        // the local frame, sample the local buffer if present, and
        // use blendPixel() to alpha-composite onto image_buffer.
        odb::dbTransform inv_xfm = node.world_xfm;
        inv_xfm.invert();
        for (int py_w = 0; py_w < draw_px; ++py_w) {
          for (int px_w = 0; px_w < draw_px; ++px_w) {
            // World pixel center → world DBU.
            odb::Point pt(std::lround(dbu_x_min_world + (px_w + 0.5) / scale),
                          std::lround(dbu_y_min_world
                                      + (draw_px - 1 - py_w + 0.5) / scale));
            // World DBU → local DBU.
            inv_xfm.apply(pt);
            // Local DBU → local pixel.
            const int px_l = std::floor((pt.x() - dbu_x_min) * scale);
            const int py_l
                = draw_px - 1 - std::floor((pt.y() - dbu_y_min) * scale);
            if (px_l < 0 || px_l >= draw_px || py_l < 0 || py_l >= draw_px) {
              continue;
            }
            const int src_idx = (py_l * draw_px + px_l) * 4;
            const unsigned char a_src = local_image_buffer[src_idx + 3];
            if (a_src == 0) {
              continue;
            }
            const Color src_color{
                .r = local_image_buffer[src_idx + 0],
                .g = local_image_buffer[src_idx + 1],
                .b = local_image_buffer[src_idx + 2],
                .a = a_src,
            };
            blendPixel(draw_buffer, px_w, py_w, src_color);
          }
        }
      }

      // Labels held back above, now drawn upright into the world buffer.
      // Only the anchor moves: the text block's centre is mapped through the
      // chiplet's transform and the block re-centred there, so a label stays
      // on the shape it names while staying readable.  A 90° rotation swaps
      // the block's width and height, and with them which of the two text
      // directions fits, so `rotated` flips with it.
      if (!deferred_labels.empty()) {
        const bool quarter_turn
            = node.world_xfm.getOrient().isRightAngleRotation();
        for (const DeferredLabel& label : deferred_labels) {
          const int text_w = label.text_w;
          const int text_h = getTextHeight(label.font);
          // Extent of the block as it was laid out in the local frame.
          const int block_w = label.rotated ? text_h : text_w;
          const int block_h = label.rotated ? text_w : text_h;

          // Local block centre (pixels) → local DBU → world DBU.
          odb::Point centre(
              std::lround(dbu_x_min + (label.px + block_w / 2.0) / scale),
              std::lround(dbu_y_min
                          + (draw_px - 1 - (label.py + block_h / 2.0))
                                / scale));
          node.world_xfm.apply(centre);

          // World DBU → world pixels, then back off to the block's corner.
          const bool rotated = label.rotated != quarter_turn;
          const int out_w = rotated ? text_h : text_w;
          const int out_h = rotated ? text_w : text_h;
          const int px_w
              = static_cast<int>(std::lround(world_frame.pxX(centre.x())))
                - out_w / 2;
          const int py_w
              = draw_px - 1
                - static_cast<int>(std::lround(world_frame.pxY(centre.y())))
                - out_h / 2;
          if (px_w <= -out_w - label.ring || px_w >= draw_px + label.ring
              || py_w <= -out_h - label.ring || py_w >= draw_px + label.ring) {
            continue;
          }
          drawLabelText(draw_buffer,
                        px_w,
                        py_w,
                        label.text,
                        label.font,
                        label.color,
                        rotated,
                        label.ring);
        }
      }
    }  // end per-chiplet for-loop

    // Overlays draw straight into the output buffer: the tile's own frame,
    // without the apron.
    const TileFrame& out_frame = tile_frame;

    // The die, core and region frames go down FIRST, at the resolution they
    // are meant to land on (see where they were collected), and the layer's
    // own geometry composites over them below.  That is Qt's order --
    // drawChip runs before the instances and the routing
    // (renderThread.cpp:1189-1200) -- so a macro or a strap on the die edge
    // covers the hairline instead of being crossed by it.
    for (const odb::Polygon& poly : crisp_outlines) {
      outlinePolygonInTile(world_image_buffer, poly, kOutlineGray, out_frame);
    }

    // Quantize the coverage alpha and crop the apron off onto that.  Empty
    // tiles (common while panning) skip both: anyNonZero early-exits on the
    // first drawn byte, so non-empty tiles pay almost nothing for the check.
    if (anyNonZero(draw_buffer)) {
      quantizeCoverageAlpha(draw_buffer, kCoverageAlphaLevels);
      std::vector<unsigned char> cropped(static_cast<size_t>(tile_px) * tile_px
                                         * 4);
      for (int row = 0; row < tile_px; ++row) {
        std::memcpy(
            &cropped[static_cast<size_t>(row) * tile_px * 4],
            &draw_buffer[(static_cast<size_t>(row + kTileApronPx) * draw_px
                          + kTileApronPx)
                         * 4],
            static_cast<size_t>(tile_px) * 4);
      }
      if (crisp_outlines.empty()) {
        world_image_buffer = std::move(cropped);
      } else {
        for (size_t i = 0; i + 3 < cropped.size(); i += 4) {
          compositePixel(&world_image_buffer[i], &cropped[i]);
        }
      }
    }
    endCoverageLog();

    // Overlays render once in world space, on top of all chiplets.
    // Their geometry (timing paths, DRC rects, flight lines) is already
    // expressed in world DBU and isn't tied to any single chiplet's
    // local frame.  A tile scoped to a die looks its layer up in that die's
    // tech, since two techs can share a name; an unscoped one takes the first
    // tech that has it.
    Color world_color{.r = 200, .g = 200, .b = 200, .a = 180};
    // Kept past the colour lookup: the debug-renderer overlay below hands it
    // to Renderer::drawLayer, which is per tech layer.  Null for the pseudo
    // layers ("_instances", "_modules", the grid overlays), which have no
    // tech layer and so take no part in that pass.
    odb::dbTechLayer* world_layer = nullptr;
    for (odb::dbTech* world_tech : db_->getTechs()) {
      if (!vis.chiplet.empty()
          && (!scoped_node || world_tech != scoped_node->chip->getTech())) {
        continue;
      }
      odb::dbTechLayer* world_tech_layer = world_tech->findLayer(layer.c_str());
      if (!world_tech_layer) {
        continue;
      }
      world_layer = world_tech_layer;
      const auto& world_layer_colors = getLayerColorMap(world_tech);
      const auto it = world_layer_colors.find(world_tech_layer);
      if (it != world_layer_colors.end()) {
        world_color = it->second;
      }
      break;
    }
    if (!highlight_rects.empty() || !highlight_polys.empty()) {
      drawHighlight(
          world_image_buffer, highlight_rects, highlight_polys, out_frame);
    }
    if (!colored_rects.empty()) {
      drawColoredHighlight(world_image_buffer, colored_rects, layer, out_frame);
    }
    if (!flight_lines.empty()) {
      drawFlightLines(world_image_buffer, flight_lines, out_frame);
    }
    if (route_guide_net_ids && !route_guide_net_ids->empty()
        && world_layer != nullptr) {
      drawRouteGuides(world_image_buffer,
                      *route_guide_net_ids,
                      layer,
                      world_color,
                      out_frame);
    }
    // Renderers know nothing of dies, so of the rows sharing a name only the
    // one the client picks as host carries their layer pass.
    const bool renderer_row = vis.chiplet.empty() || vis.renderer_host;
    if (vis.debug_renderers && world_layer != nullptr && renderer_row) {
      // The callback (installed by WebServer at startup) decides
      // whether to draw (honoring pause/live semantics) and handles
      // the web::Gui::get() access itself.  Keeping Gui:: references
      // out of tile_generator means test executables that link libweb
      // don't transitively need gui.a / ord.a.
      //
      // Per-layer only: this is the Renderer::drawLayer half.  The
      // layer-independent drawObjects pass runs once per tile, in
      // generateOverlayTile (and in renderImageBuffer for save_image),
      // rather than once per visible layer.
      drawRendererOverlay(
          world_image_buffer, out_frame, vis.debug_live, world_layer);
    }
  }

  if (vis.debug) {
    // effective_dpr, not tile_px/256: the client picks its own CSS tile size
    // (240 by default, and a fitted size when zoom-to-fit needs one), so the
    // buffer's side is that size times the ratio.  Inferring the scale from the
    // 256 constant would size the label by the tile choice instead of by the
    // display.
    drawDebugOverlay(world_image_buffer, z, x, y, effective_dpr);
  }

  return world_image_buffer;
}

std::shared_ptr<web::HeatMapDataSource> TileGenerator::getHeatMapSource(
    const std::string& name) const
{
  const std::lock_guard<std::mutex> lock(heatmap_mutex_);
  const auto it = heatmaps_.find(name);
  if (it != heatmaps_.end()) {
    return it->second;
  }
  const auto reg = web::findRegisteredHeatMapSource(name);
  if (!reg) {
    return nullptr;
  }
  auto ptr = reg->createInstance();
  if (ptr) {
    ptr->setChip(db_->getChip());
  }
  heatmaps_[name] = ptr;
  return ptr;
}

namespace {

// Clamp before the cast, for the reason toPxX() clamps: a bin is not clipped to
// the tile before it is converted (see heatMapBinSpan), so a bin far larger
// than the tile it crosses reaches a pixel edge past what an int holds, and
// casting that is undefined.  Anything this far outside the tile floors to the
// same empty-or-full span the exact value would.
constexpr double kMaxBinPx = 1.0e7;

int binPixelFloor(const double px)
{
  return static_cast<int>(std::floor(std::clamp(px, -kMaxBinPx, kMaxBinPx)));
}

// Half-open pixel span [lo, hi) of one heat-map bin along one axis, not yet
// clipped to the tile: an edge band has to be placed from the bin's real edge.
//
// Heat-map bins tile the plane edge to edge, so both edges round the same way
// and a boundary pixel belongs to exactly one of the two bins that meet on it.
// toPixels() rounds outward instead — right for a shape that must not lose a
// fractional edge, wrong here, because it hands the shared pixel to both
// neighbours and drawHeatMap composites it twice.  That painted a lattice of
// darker seams over every map, and blending pairs of ramp entries pushed a
// tile's colour count into the thousands when the ramp itself holds 256.
//
// Rounding is anchored on the bin grid rather than on the clipped rect, so the
// lattice is the same in every tile a bin crosses and the seam does not
// reappear at tile boundaries.  A bin narrower than a pixel still gets one, so
// zooming out drops no bins from the map; that is the one place the
// one-bin-per-pixel property above gives way, since a whole run of sub-pixel
// bins then shares a pixel and composites into it — but a map that dense reads
// as a wash of colour rather than as a lattice, which is what the property was
// protecting.
std::pair<int, int> heatMapBinSpan(const double px_lo, const double px_hi)
{
  const int lo = binPixelFloor(px_lo);
  int hi = binPixelFloor(px_hi);
  if (hi <= lo) {
    hi = lo + 1;
  }
  return {lo, hi};
}

// A bin's color composited over itself twice: Qt strokes every bin in its own
// translucent color, so a boundary gets both neighbors' strokes over a fill.
Color heatMapEdgeColor(const Color& fill)
{
  unsigned char px[4];
  copyRGBA(px, fill);
  compositePixel(px, fill);
  compositePixel(px, fill);
  return Color{.r = px[0], .g = px[1], .b = px[2], .a = px[3]};
}

// One heat-map bin in tile pixels, y up, from heatMapBinSpan.
struct BinPixels
{
  int x_lo;
  int x_hi;
  int y_lo;
  int y_hi;
};

BinPixels heatMapBinPixels(const odb::Rect& rect, const TileFrame& frame)
{
  const auto [x_lo, x_hi]
      = heatMapBinSpan(frame.pxX(rect.xMin()), frame.pxX(rect.xMax()));
  const auto [y_lo, y_hi]
      = heatMapBinSpan(frame.pxY(rect.yMin()), frame.pxY(rect.yMax()));
  return {.x_lo = x_lo, .x_hi = x_hi, .y_lo = y_lo, .y_hi = y_hi};
}

// Bins narrower than this many edge bands get no band, so a dense map, whose
// bins getVisibleMap merges down to a few pixels, stays a plain fill.
constexpr int kMinOutlinedBinBands = 4;

// Decided on the bin's size before rounding, which every bin of a uniform grid
// shares in every tile; its rounded pixel span alternates between two widths.
bool hasEdgeBands(const odb::Rect& rect, const TileFrame& frame, const int band)
{
  const double min_px = kMinOutlinedBinBands * band;
  return rect.dx() * frame.scale >= min_px && rect.dy() * frame.scale >= min_px;
}

// Fill `bin` with a `band`-pixel edge (none for 0) inside its low edges, and
// inside a high edge only when no neighbor beyond it draws that boundary.
void fillHeatMapBin(std::vector<unsigned char>& image,
                    const int dim,
                    const BinPixels& bin,
                    const Color& fill,
                    const int band,
                    const bool close_right,
                    const bool close_top)
{
  const Color edge = band > 0 ? heatMapEdgeColor(fill) : fill;
  for (int iy = std::max(0, bin.y_lo); iy < std::min(dim, bin.y_hi); ++iy) {
    const bool edge_row
        = iy < bin.y_lo + band || (close_top && iy >= bin.y_hi - band);
    unsigned char* row = &image[static_cast<size_t>(dim - 1 - iy) * dim * 4];
    for (int ix = std::max(0, bin.x_lo); ix < std::min(dim, bin.x_hi); ++ix) {
      const bool is_edge = edge_row || ix < bin.x_lo + band
                           || (close_right && ix >= bin.x_hi - band);
      compositePixel(&row[static_cast<size_t>(ix) * 4], is_edge ? edge : fill);
    }
  }
}

// The image's DBU rect reaching a band past its high edges: a bin whose
// high-edge band lands in the image has to see the neighbor just past it.
odb::Rect heatMapQueryRect(const TileFrame& frame,
                           const int dim,
                           const int band)
{
  const auto reach = [&](const double origin) {
    return static_cast<int>(std::ceil(origin + (dim + band) / frame.scale));
  };
  return {frame.cull.xMin(),
          frame.cull.yMin(),
          std::max(frame.cull.xMax(), reach(frame.origin_x)),
          std::max(frame.cull.yMax(), reach(frame.origin_y))};
}

// Lower-left corners of the bins that draw their own low-edge bands.
std::set<std::pair<int, int>> outlinedBinCorners(
    const std::vector<web::HeatMapDataSource::MapColor>& bins,
    const TileFrame& frame,
    const int band)
{
  std::set<std::pair<int, int>> corners;
  for (const auto& bin : bins) {
    if (hasEdgeBands(bin.rect, frame, band)) {
      corners.emplace(bin.rect.xMin(), bin.rect.yMin());
    }
  }
  return corners;
}
}  // namespace

void TileGenerator::drawHeatMap(std::vector<unsigned char>& image_buffer,
                                web::HeatMapDataSource& source,
                                const TileFrame& frame) const
{
  const odb::Rect& dbu_tile = frame.cull;
  const int dim = bufferDim(image_buffer);
  const double scale = frame.scale;
  constexpr double kTextRectMargin = 0.8;
  // Authored in CSS px, so it scales with the display like every other
  // pixel-specified size; a fixed 14 would shrink as the ratio rises.
  constexpr int kHeatmapFontHeightCss = 14;
  const int heatmap_font_px = std::max(
      1,
      static_cast<int>(std::lround(kHeatmapFontHeightCss * frame.px_per_css)));
  const auto heatmap_font = fontAtlasGetFont(heatmap_font_px);
  const int text_height = getTextHeight(heatmap_font);
  const Color text_color{.r = 255, .g = 255, .b = 255, .a = 255};
  const int band = hairlineCss(frame);

  const odb::Rect query_rect = heatMapQueryRect(frame, dim, band);
  // Requests and other tiles can rebuild the map or change its settings, so
  // the bins and their labels are read under the source's lock.
  std::vector<web::HeatMapDataSource::MapColor> visible;
  std::vector<std::string> labels;
  {
    const std::scoped_lock lock(source.useMutex());
    visible = source.getVisibleMap(query_rect, scale);
    if (source.getShowNumbers()) {
      for (size_t i = 0; i < visible.size(); ++i) {
        const auto& map_point = visible[i];
        if (map_point.has_value && map_point.rect.overlaps(dbu_tile)
            && text_height < kTextRectMargin * map_point.rect.dy() * scale) {
          labels.resize(visible.size());
          labels[i] = source.formatValue(map_point.value, false);
        }
      }
    }
  }

  const std::set<std::pair<int, int>> outlined_corners
      = outlinedBinCorners(visible, frame, band);

  for (size_t i = 0; i < visible.size(); ++i) {
    const auto& map_point = visible[i];
    const odb::Rect& rect = map_point.rect;
    if (!rect.overlaps(dbu_tile)) {
      continue;
    }
    const Color color{.r = static_cast<uint8_t>(map_point.color.r),
                      .g = static_cast<uint8_t>(map_point.color.g),
                      .b = static_cast<uint8_t>(map_point.color.b),
                      .a = static_cast<uint8_t>(map_point.color.a)};

    fillHeatMapBin(image_buffer,
                   dim,
                   heatMapBinPixels(rect, frame),
                   color,
                   hasEdgeBands(rect, frame, band) ? band : 0,
                   !outlined_corners.contains({rect.xMax(), rect.yMin()}),
                   !outlined_corners.contains({rect.xMin(), rect.yMax()}));

    // A bin without a label has no value or is too short for a line of text.
    if (labels.empty() || labels[i].empty()) {
      continue;
    }

    const std::string& text = labels[i];
    const int text_width = getTextWidth(text, heatmap_font);
    const double rect_width = map_point.rect.dx() * scale;
    if (text_width >= kTextRectMargin * rect_width) {
      continue;
    }

    const double center_x
        = 0.5 * (map_point.rect.xMin() + map_point.rect.xMax());
    const double center_y
        = 0.5 * (map_point.rect.yMin() + map_point.rect.yMax());

    const int pixel_x = std::lround(frame.pxX(center_x));
    const int pixel_y = dim - 1 - std::lround(frame.pxY(center_y));

    // The label is centered on the bin center and may straddle the boundary
    // between adjacent tiles.  Skipping when the center falls outside this tile
    // would drop the half of the text that spills into the neighbor (e.g.
    // "29.89" rendering as ".89").  Instead skip only when the whole text box
    // is off-tile; each tile draws its slice and drawText/blendPixel clip
    // per-pixel, so the slices join seamlessly across the seam.  Note the box
    // spans the half-open range [min, max), so max <= 0 is fully off-tile.
    const int text_px_min = pixel_x - text_width / 2;
    const int text_px_max = text_px_min + text_width;
    const int text_py_min = pixel_y - text_height / 2;
    const int text_py_max = text_py_min + text_height;

    if (text_px_max <= 0 || text_px_min >= dim || text_py_max <= 0
        || text_py_min >= dim) {
      continue;
    }

    drawText(
        image_buffer, text_px_min, text_py_min, text, heatmap_font, text_color);
  }
}

std::vector<unsigned char> TileGenerator::generateHeatMapTile(
    web::HeatMapDataSource& source,
    const int z,
    const int x,
    int y,
    const double dpr,
    const int requested_tile_px) const
{
  // Same contract as the layer and overlay tiles: the client states the
  // device-pixel square, so the heat map is as crisp as the layers under it
  // instead of being a 256 px image stretched over them.  0 falls back to the
  // historical 256*dpr.
  const double effective_dpr = effectiveDpr(dpr);
  const int dim
      = requested_tile_px > 0
            ? requested_tile_px
            : static_cast<int>(std::lround(kTileSizeInPixel * effective_dpr));
  std::vector<unsigned char> image_buffer(static_cast<size_t>(dim) * dim * 4,
                                          0);

  const double num_tiles_at_zoom = pow(2, z);
  if (x < 0 || y < 0 || x >= num_tiles_at_zoom || y >= num_tiles_at_zoom) {
    // Off the grid: an empty tile, not an empty result.  Returning no bytes at
    // all would put a zero-length body behind a PNG frame, which the client can
    // only fail to decode; the blank encoding is what every other tile entry
    // point hands back for "nothing here", and the handler turns it into an
    // empty response from there.
    return encodeImagePng(image_buffer, dim, dim);
  }

  y = num_tiles_at_zoom - 1 - y;
  const odb::Rect hm_bounds = getBounds();
  const double tile_dbu_size = hm_bounds.maxDXDY() / num_tiles_at_zoom;
  const double scale = dim / tile_dbu_size;
  // Same exact grid as the layer tiles this heat map is drawn over.
  const TileFrame frame
      = tileFrame(hm_bounds, x, y, tile_dbu_size, scale, effective_dpr);

  drawHeatMap(image_buffer, source, frame);

  unsigned encode_error = 0;
  std::vector<unsigned char> png_data
      = encodeImagePng(image_buffer, dim, dim, &encode_error);
  if (encode_error != 0) {
    logger_->report("PNG encoder error on a {} heat map tile: {}",
                    source.getName(),
                    lodepng_error_text(encode_error));
  }
  return png_data;
}

std::vector<unsigned char> TileGenerator::renderImageBuffer(
    const odb::Rect& region,
    const int width_px,
    const double dbu_per_pixel,
    const TileVisibility& vis,
    const Color& bg,
    int* out_width,
    int* out_height,
    const ImageOverlays* overlays) const
{
  odb::dbBlock* block = getBlock();
  if (!block) {
    logger_->error(utl::WEB, 20, "No design loaded.");
  }

  // Determine rendering region (DBU).
  odb::Rect area = region;
  // Compared, not subtracted: dx() of a span past INT_MAX overflows.
  if (area.xMin() == area.xMax() || area.yMin() == area.yMax()) {
    // The rect the viewer frames on -- die area unioned with the block bbox --
    // plus the 5% margin Gui::saveImage gives the Qt path, so a zero-area
    // request means the same rectangle in either renderer.  The margin follows
    // the SMALLER dimension, as Qt's does: taking the larger one instead put
    // the two images a percent apart on a non-square design.
    area = getFitBounds();
    if (area.dx() == 0 || area.dy() == 0) {
      area = block->getBBox()->getBox();
    }
    constexpr double kMargin = 0.05;
    area.bloat(static_cast<int>(std::min(area.dx(), area.dy()) * kMargin),
               area);
  }
  constexpr int64_t kMaxSpan = std::numeric_limits<int>::max();
  const int64_t span_x = int64_t{area.xMax()} - area.xMin();
  const int64_t span_y = int64_t{area.yMax()} - area.yMin();
  if (span_x <= 0 || span_y <= 0 || span_x > kMaxSpan || span_y > kMaxSpan) {
    logger_->error(utl::WEB, 21, "Invalid image dimensions.");
  }

  // Determine scale (pixels per DBU).
  double scale = 0;
  if (width_px > 0) {
    scale = static_cast<double>(width_px) / area.dx();
  } else if (dbu_per_pixel > 0) {
    scale = 1.0 / dbu_per_pixel;
  } else {
    // Default: 1024px wide.
    scale = 1024.0 / area.dx();
  }

  // Truncated like Qt's QRegion, with an epsilon so an exact -width keeps its
  // last pixel; in double, as a thin region at a high scale overflows an int.
  auto pixels = [](const double extent) { return std::floor(extent + 1e-6); };
  const double wanted_w = pixels(area.dx() * scale);
  const double wanted_h = pixels(area.dy() * scale);
  // A scale that underflowed to zero (-resolution Inf) frames nothing.
  if (wanted_w <= 0 || wanted_h <= 0) {
    logger_->error(
        utl::WEB, 125, "The requested resolution leaves the image no pixels.");
  }

  // Cap image size at 16k x 16k to prevent excessive memory usage.
  if (wanted_w > kMaxImageDim || wanted_h > kMaxImageDim) {
    logger_->warn(utl::WEB,
                  22,
                  "Image dimensions {:.0f}x{:.0f} exceed max {}; clamping.",
                  wanted_w,
                  wanted_h,
                  kMaxImageDim);
    scale = std::min(static_cast<double>(kMaxImageDim) / area.dx(),
                     static_cast<double>(kMaxImageDim) / area.dy());
  }

  // Clamping can leave a thin side under a pixel.
  const int final_w = std::max(1, static_cast<int>(pixels(area.dx() * scale)));
  const int final_h = std::max(1, static_cast<int>(pixels(area.dy() * scale)));
  if (out_width) {
    *out_width = final_w;
  }
  if (out_height) {
    *out_height = final_h;
  }

  // The tile grid is the maxDXDY square on bounds' lower-left corner.  The
  // area is clipped to it in int64: one far from the design passes an int.
  const odb::Rect bounds = getBounds();
  const int64_t x0 = std::max<int64_t>(int64_t{area.xMin()} - bounds.xMin(), 0);
  const int64_t y0 = std::max<int64_t>(int64_t{area.yMin()} - bounds.yMin(), 0);
  const int64_t x1 = std::min<int64_t>(int64_t{area.xMax()} - bounds.xMin(),
                                       bounds.maxDXDY());
  const int64_t y1 = std::min<int64_t>(int64_t{area.yMax()} - bounds.yMin(),
                                       bounds.maxDXDY());

  // Snapshot the user labels once (locks labels_mutex_ + copies) instead of
  // per tile — the set is identical for every tile in the image.  Skipped
  // when Labels is off, so a saved image can reproduce a view with them
  // hidden; Qt gates its own drawLabels the same way.
  const std::vector<TextLabel> labels
      = vis.labels ? labelsForDraw() : std::vector<TextLabel>{};

  // The square reaches past bounds on its shorter side, so the area is held
  // against bounds there.
  if (x0 >= x1 || y0 >= y1 || x0 >= bounds.dx() || y0 >= bounds.dy()) {
    // None of the design is in the area: only the background, as in Qt, and
    // whatever labels and overlays lie in it.
    logger_->warn(utl::WEB, 144, "The image area lies outside the design.");
    std::vector<unsigned char> blank(4UL * final_w * final_h);
    fillSpan(blank, bg);
    drawImageOverlays(blank,
                      final_w,
                      final_h,
                      area.xMin(),
                      area.yMax(),
                      scale,
                      overlays,
                      labels,
                      /*pool=*/nullptr,
                      /*num_threads=*/1);
    return blank;
  }

  // Compute zoom level that gives tile_scale close to our target scale.
  // tile_scale = kTileSizeInPixel / (maxDXDY / 2^z)
  // We want tile_scale >= scale, so z = ceil(log2(scale * maxDXDY / 256)),
  // kept to [0, kMaxTileZoom].
  const double max_dxdy = bounds.maxDXDY();
  const int z = std::clamp(static_cast<int>(std::ceil(
                               std::log2(scale * max_dxdy / kTileSizeInPixel))),
                           0,
                           kMaxTileZoom);
  const int num_tiles = static_cast<int>(std::pow(2, z));
  const double tile_dbu_size = max_dxdy / num_tiles;
  const double tile_scale = kTileSizeInPixel / tile_dbu_size;

  // Determine which tiles overlap our area.
  const int tx_min = static_cast<int>(x0 / tile_dbu_size);
  const int ty_min = static_cast<int>(y0 / tile_dbu_size);
  const int tx_max = std::min(num_tiles - 1,
                              static_cast<int>(std::ceil(x1 / tile_dbu_size)));
  const int ty_max = std::min(num_tiles - 1,
                              static_cast<int>(std::ceil(y1 / tile_dbu_size)));

  // Allocate output buffer (RGBA).
  const int total_tiles_x = tx_max - tx_min + 1;
  const int total_tiles_y = ty_max - ty_min + 1;
  const int total_tiles = total_tiles_x * total_tiles_y;
  const int tile_span_w = total_tiles_x * kTileSizeInPixel;
  const int tile_span_h = total_tiles_y * kTileSizeInPixel;
  std::vector<unsigned char> output(4UL * tile_span_w * tile_span_h, 0);

  // Every tile of level z lands in this one image, so the view the sizes
  // below should follow is the image, not a tile of it.  Without this the IO
  // pin markers come out 2^z too small (see view_extent_dbu).
  TileVisibility image_vis = vis;
  if (image_vis.view_extent_dbu <= 0) {
    image_vis.view_extent_dbu = area.maxDXDY();
  }
  if (image_vis.pin_names
      && !pinNamesFitImage(block, area, scale, tile_scale)) {
    image_vis.pin_names = false;
  }

  std::vector<PaintLayer> layers_to_render
      = saveImageLayerOrder(vis, paintOrderLayers());
  const std::shared_ptr<const LayerExtents> extents = layerExtents();

  // Owner coloring is opt-in, one display option per overlay
  // (`-display_option {module_view true}`, `{cluster_view true}`), and paints
  // the palette the panel starts from.
  OwnerColorMap module_colors;
  OwnerColorMap group_colors;
  // `defaults` stays a callable: building the palette walks the whole
  // hierarchy, and a flag that is off must not pay for it.
  auto color_overlay = [&](const bool on,
                           const char* flag,
                           const char* layer,
                           auto&& defaults) -> OwnerColorMap {
    if (!on) {
      return nullptr;
    }
    OwnerColorMap colors = defaults();
    if (!colors || colors->empty()) {
      // Nothing to color by: warn and drop the layer saveImageLayerOrder put
      // in for the flag, rather than compositing an empty pass over the image.
      logger_->warn(utl::WEB,
                    131,
                    "{} is on but the design has nothing to color it by.",
                    flag);
      std::erase_if(layers_to_render,
                    [layer](const PaintLayer& e) { return e.layer == layer; });
      return nullptr;
    }
    return colors;
  };
  module_colors
      = color_overlay(vis.module_view, "module_view", "_modules", [&] {
          return defaultModuleColors();
        });
  group_colors
      = color_overlay(vis.cluster_view, "cluster_view", "_clusters", [&] {
          return defaultGroupColors();
        });

  // Render each tile.  Each (tx, ty) tile maps to a disjoint rectangle of
  // `output`, so tiles render concurrently without locking.
  const int num_threads = effectiveThreadCount();
  std::unique_ptr<utl::ThreadPool> thread_pool;
  if (num_threads > 1 && total_tiles > 1) {
    thread_pool = std::make_unique<utl::ThreadPool>(num_threads);
  }

  auto render_tiles = [&](const int start_tile, const int end_tile) {
    // Re-scoped per entry, so each die's rows draw only that die.
    TileVisibility scoped_vis = image_vis;
    // Names whose renderer pass this tile has drawn: the first row of each
    // name hosts it, as on screen.
    std::set<std::string> hosted;
    for (int tile_idx = start_tile; tile_idx < end_tile; ++tile_idx) {
      const int tx = tx_min + (tile_idx % total_tiles_x);
      const int ty = ty_min + (tile_idx / total_tiles_x);
      const int out_ox = (tx - tx_min) * kTileSizeInPixel;
      // Y is flipped: ty is bottom-up, output is top-down.
      const int out_oy = (ty_max - ty) * kTileSizeInPixel;
      // Leaflet-style y coordinate (before the flip in renderTileBuffer).
      const int leaflet_y = num_tiles - 1 - ty;
      const odb::Rect tile_rect = tileWorldRect(bounds, z, tx, ty);
      hosted.clear();

      for (const PaintLayer& entry : layers_to_render) {
        if (!rowMayDraw(*extents, entry, tile_rect, scoped_vis)) {
          continue;
        }
        scoped_vis.chiplet = entry.chiplet;
        scoped_vis.renderer_host
            = !entry.chiplet.empty() && hosted.insert(entry.layer).second;
        const auto tile_buf = renderTileBuffer(entry.layer,
                                               z,
                                               tx,
                                               leaflet_y,
                                               scoped_vis,
                                               /*highlight_rects=*/{},
                                               /*highlight_polys=*/{},
                                               /*colored_rects=*/{},
                                               /*flight_lines=*/{},
                                               module_colors.get(),
                                               group_colors.get());
        compositeTile(tile_buf,
                      kTileSizeInPixel,
                      output.data(),
                      tile_span_w,
                      out_ox,
                      out_oy,
                      kTileSizeInPixel,
                      kTileSizeInPixel);
      }
    }
  };
  parallelRanges(thread_pool.get(), num_threads, total_tiles, render_tiles);

  // The layer-independent debug-renderer pass, once per tile — the layer loop
  // above only carried the per-layer drawLayer half.  This is what the
  // interactive view gets from generateOverlayTile.  Outside the parallel
  // section because the hook serializes anyway, so workers would only contend.
  if (vis.debug_renderers) {
    for (int tile_idx = 0; tile_idx < total_tiles; ++tile_idx) {
      const int tx = tx_min + (tile_idx % total_tiles_x);
      const int ty = ty_min + (tile_idx / total_tiles_x);
      const auto debug_buf
          = renderDebugRendererTile(z, tx, num_tiles - 1 - ty, vis.debug_live);
      if (!debug_buf.empty()) {
        compositeTile(debug_buf,
                      kTileSizeInPixel,
                      output.data(),
                      tile_span_w,
                      (tx - tx_min) * kTileSizeInPixel,
                      (ty_max - ty) * kTileSizeInPixel,
                      kTileSizeInPixel,
                      kTileSizeInPixel);
      }
    }
  }

  // Crop to the exact requested area.
  // The tile span covers a larger region; compute the pixel offset of the
  // area's origin within the tile span.
  // Floored, as the area can start outside the tiles; rows are counted from
  // the top, as the resample reads them.  Kept in double: an area much larger
  // than the design puts these offsets past an int.
  const double crop_x = std::floor((static_cast<double>(area.xMin())
                                    - bounds.xMin() - tx_min * tile_dbu_size)
                                   * tile_scale);
  const double crop_y = std::floor(tile_span_h
                                   - (static_cast<double>(area.yMax())
                                      - bounds.yMin() - ty_min * tile_dbu_size)
                                         * tile_scale);

  // The source span each output pixel covers.  z rounds up, so tile_scale is
  // in [scale, 2*scale) and that span is one or two samples per axis, and the
  // spans are contiguous -- map_end[fx] == map[fx + 1] -- so every sample
  // belongs to exactly one output pixel and nothing is drawn twice.  The
  // resample below folds the whole span together rather than reading a single
  // nearest sample of it, which dropped any feature the step stepped over: a
  // one-pixel die outline vanished from whole edges, and thin wires came and
  // went with the width asked for.
  // Where z is clamped this loosens: at 0 a span can hold more samples, and
  // at kMaxTileZoom neighboring pixels can share one.
  // A sample index off the tile span reads nothing, so clamping it before
  // the cast keeps the cast defined and reads the same samples.
  auto sample = [&](const double crop, const int i, const int span) {
    const double index = crop + std::trunc(i * tile_scale / scale);
    return static_cast<int>(std::clamp(index, -1.0, span + 1.0));
  };
  std::vector<int> map_x(final_w);
  std::vector<int> map_x_end(final_w);
  for (int fx = 0; fx < final_w; ++fx) {
    map_x[fx] = sample(crop_x, fx, tile_span_w);
    map_x_end[fx]
        = std::max(map_x[fx] + 1, sample(crop_x, fx + 1, tile_span_w));
  }
  std::vector<int> map_y(final_h);
  std::vector<int> map_y_end(final_h);
  for (int fy = 0; fy < final_h; ++fy) {
    map_y[fy] = sample(crop_y, fy, tile_span_h);
    map_y_end[fy]
        = std::max(map_y[fy] + 1, sample(crop_y, fy + 1, tile_span_h));
  }

  // Resample to exact requested dimensions (nearest-neighbor from tile_scale
  // to target scale) in parallel.  Start from the requested background color
  // and composite the (possibly semi-transparent) tiles on top, so the saved
  // image matches the viewer's background instead of coming out transparent.
  std::vector<unsigned char> final_buf(4UL * final_w * final_h);

  auto resample_rows = [&](const int start_y, const int end_y) {
    for (int fy = start_y; fy < end_y; ++fy) {
      unsigned char* dst_row
          = &final_buf[static_cast<size_t>(fy) * final_w * 4];
      const int sy_lo = std::max(map_y[fy], 0);
      const int sy_hi = std::min(map_y_end[fy], tile_span_h);
      if (sy_lo >= sy_hi) {
        fillSpan({dst_row, static_cast<size_t>(final_w * 4)}, bg);
        continue;
      }
      bool any_row = false;
      for (int sy = sy_lo; sy < sy_hi && !any_row; ++sy) {
        any_row
            = anyNonZero({&output[static_cast<size_t>(sy) * tile_span_w * 4],
                          static_cast<size_t>(tile_span_w * 4)});
      }
      if (!any_row) {
        fillSpan({dst_row, static_cast<size_t>(final_w * 4)}, bg);
        continue;
      }
      for (int fx = 0; fx < final_w; ++fx) {
        unsigned char* dp = &dst_row[fx * 4];
        copyRGBA(dp, bg);
        const int sx_lo = std::max(map_x[fx], 0);
        const int sx_hi = std::min(map_x_end[fx], tile_span_w);
        // Colour is the samples' coverage-weighted mean, so a block holding
        // two different shapes lands between them instead of on whichever the
        // scan reached first.  Alpha is the MAXIMUM rather than that mean: a
        // hairline covering one sample of the block has to come out as opaque
        // as it was drawn, which is the whole point of not picking a single
        // sample here.  Both reduce to the sample itself when the block holds
        // one, i.e. wherever the two scales agree.
        unsigned max_alpha = 0;
        unsigned weight = 0;
        unsigned acc_r = 0;
        unsigned acc_g = 0;
        unsigned acc_b = 0;
        for (int sy = sy_lo; sy < sy_hi; ++sy) {
          const unsigned char* src_row
              = &output[static_cast<size_t>(sy) * tile_span_w * 4];
          for (int sx = sx_lo; sx < sx_hi; ++sx) {
            const unsigned char* sp = &src_row[sx * 4];
            const unsigned alpha = sp[3];
            if (alpha == 0) {
              continue;
            }
            max_alpha = std::max(max_alpha, alpha);
            weight += alpha;
            acc_r += sp[0] * alpha;
            acc_g += sp[1] * alpha;
            acc_b += sp[2] * alpha;
          }
        }
        if (weight != 0) {
          const unsigned char merged[4]
              = {static_cast<unsigned char>(acc_r / weight),
                 static_cast<unsigned char>(acc_g / weight),
                 static_cast<unsigned char>(acc_b / weight),
                 static_cast<unsigned char>(max_alpha)};
          compositePixel(dp, merged);
        }
      }
    }
  };

  parallelRanges(thread_pool.get(), num_threads, final_h, resample_rows);

  // The image's top-left corner in DBU, from the same crop as the resample,
  // so what is drawn over it lines up with the pixels beneath.
  const double image_x0
      = bounds.xMin() + tx_min * tile_dbu_size + crop_x / tile_scale;
  const double image_top = bounds.yMin() + ty_min * tile_dbu_size
                           + (tile_span_h - crop_y) / tile_scale;
  drawImageOverlays(final_buf,
                    final_w,
                    final_h,
                    image_x0,
                    image_top,
                    scale,
                    overlays,
                    labels,
                    thread_pool.get(),
                    num_threads);

  return final_buf;
}

std::vector<unsigned char> TileGenerator::renderImagePng(
    const odb::Rect& region,
    const int width_px,
    const double dbu_per_pixel,
    const TileVisibility& vis,
    const Color& bg,
    int* out_width,
    int* out_height,
    const ImageOverlays* overlays) const
{
  int final_w = 0;
  int final_h = 0;
  const std::vector<unsigned char> final_buf = renderImageBuffer(
      region, width_px, dbu_per_pixel, vis, bg, &final_w, &final_h, overlays);

  // Encode to PNG.
  unsigned encode_error = 0;
  std::vector<unsigned char> png_data
      = encodeImagePng(final_buf, final_w, final_h, &encode_error);
  if (encode_error != 0) {
    logger_->error(
        utl::WEB, 23, "PNG encode error: {}", lodepng_error_text(encode_error));
  }
  if (out_width) {
    *out_width = final_w;
  }
  if (out_height) {
    *out_height = final_h;
  }
  return png_data;
}

void TileGenerator::saveImage(const std::string& filename,
                              const odb::Rect& region,
                              const int width_px,
                              const double dbu_per_pixel,
                              const TileVisibility& vis,
                              const Color& bg,
                              const ImageOverlays* overlays) const
{
  int final_w = 0;
  int final_h = 0;
  const std::vector<unsigned char> png_data = renderImagePng(
      region, width_px, dbu_per_pixel, vis, bg, &final_w, &final_h, overlays);
  const unsigned save_error = lodepng::save_file(png_data, filename);
  if (save_error != 0) {
    logger_->error(utl::WEB,
                   116,
                   "Cannot write image to {}: {}",
                   filename,
                   lodepng_error_text(save_error));
  }
  logger_->info(
      utl::WEB, 24, "Saved {}x{} image to {}", final_w, final_h, filename);
}

TileVisibility overlayOnlyVisibility()
{
  TileVisibility vis;
  vis.stdcells = false;
  vis.macros = false;
  vis.pad_input = false;
  vis.pad_output = false;
  vis.pad_inout = false;
  vis.pad_power = false;
  vis.pad_spacer = false;
  vis.pad_areaio = false;
  vis.pad_other = false;
  vis.phys_fill = false;
  vis.phys_endcap = false;
  vis.phys_welltap = false;
  vis.phys_tie = false;
  vis.phys_antenna = false;
  vis.phys_cover = false;
  vis.phys_bump = false;
  vis.phys_other = false;
  vis.std_bufinv = false;
  vis.std_bufinv_timing = false;
  vis.std_clock_bufinv = false;
  vis.std_clock_gate = false;
  vis.std_level_shift = false;
  vis.std_sequential = false;
  vis.std_combinational = false;
  vis.std_physical = false;
  vis.std_other = false;
  vis.routing = false;
  vis.routing_segments = false;
  vis.routing_vias = false;
  vis.special_nets = false;
  vis.srouting_segments = false;
  vis.srouting_vias = false;
  vis.pins = false;
  vis.pin_names = false;
  vis.inst_names = false;
  vis.inst_pins = false;
  vis.inst_pin_names = false;
  vis.blockages = false;
  vis.placement_blockages = false;
  vis.routing_obstructions = false;
  return vis;
}

std::vector<unsigned char> TileGenerator::renderOverlayPng(
    int width_px,
    const std::vector<ColoredRect>& rects,
    const std::vector<FlightLine>& lines) const
{
  if (rects.empty() && lines.empty()) {
    return {};
  }

  // Frame on getBounds() exactly: the viewer stretches this image over that
  // rect (serializeBoundsResponse -> the pathOverlay in main.js), so a
  // die-area frame or a cosmetic margin -- what saveImage uses -- lands the
  // overlay off the tiles.  It is also the rect the tile mosaic below is
  // built on, since renderTileBuffer georeferences on it.  getBounds() covers
  // 3DBlox too, where the top owns no block.
  const odb::Rect bounds = getBounds();
  if (bounds.dx() == 0 || bounds.dy() == 0) {
    return {};
  }

  if (width_px <= 0) {
    width_px = 1024;
  }
  const double max_dxdy = bounds.maxDXDY();
  // The viewer stretches the image over bounds, so the cap only costs
  // resolution.
  const double scale = std::min(static_cast<double>(width_px) / bounds.dx(),
                                kMaxImageDim / max_dxdy);
  const int final_w = std::min(
      kMaxImageDim, static_cast<int>(std::ceil(bounds.dx() * scale)));
  const int final_h = std::min(
      kMaxImageDim, static_cast<int>(std::ceil(bounds.dy() * scale)));
  if (final_w <= 0 || final_h <= 0) {
    return {};
  }

  const int z = std::max(0,
                         static_cast<int>(std::ceil(
                             std::log2(scale * max_dxdy / kTileSizeInPixel))));
  const int num_tiles = static_cast<int>(std::pow(2, z));
  const double tile_dbu_size = max_dxdy / num_tiles;
  const double tile_scale = kTileSizeInPixel / tile_dbu_size;

  // The tile grid is anchored on bounds' lower-left, so the frame starts at
  // tile (0,0) and only the upper bound needs computing.
  const int tx_max = std::min(
      num_tiles - 1, static_cast<int>(std::ceil(bounds.dx() / tile_dbu_size)));
  const int ty_max = std::min(
      num_tiles - 1, static_cast<int>(std::ceil(bounds.dy() / tile_dbu_size)));

  const int tile_span_w = (tx_max + 1) * kTileSizeInPixel;
  const int tile_span_h = (ty_max + 1) * kTileSizeInPixel;
  std::vector<unsigned char> output(4UL * tile_span_w * tile_span_h, 0);

  // Render on _instances layer with all visibility off so only overlays draw.
  const TileVisibility vis = overlayOnlyVisibility();

  for (int ty = 0; ty <= ty_max; ++ty) {
    for (int tx = 0; tx <= tx_max; ++tx) {
      const int out_ox = tx * kTileSizeInPixel;
      const int out_oy = (ty_max - ty) * kTileSizeInPixel;
      const int leaflet_y = num_tiles - 1 - ty;

      const auto tile_buf = renderTileBuffer(
          "_instances", z, tx, leaflet_y, vis, {}, {}, rects, lines);
      compositeTile(tile_buf,
                    kTileSizeInPixel,
                    output.data(),
                    tile_span_w,
                    out_ox,
                    out_oy,
                    kTileSizeInPixel,
                    kTileSizeInPixel);
    }
  }

  // Crop and resample.  The frame starts at the grid origin in x, but the tile
  // span is measured from the top, so y still needs the design's offset.
  const int crop_y = tile_span_h - static_cast<int>(bounds.dy() * tile_scale);

  std::vector<unsigned char> final_buf(4UL * final_w * final_h, 0);
  for (int fy = 0; fy < final_h; ++fy) {
    const int sy = crop_y + static_cast<int>(fy * tile_scale / scale);
    if (sy < 0 || sy >= tile_span_h) {
      continue;
    }
    const unsigned char* src_row
        = &output[static_cast<size_t>(sy) * tile_span_w * 4];
    unsigned char* dst_row = &final_buf[static_cast<size_t>(fy) * final_w * 4];
    for (int fx = 0; fx < final_w; ++fx) {
      const int sx = static_cast<int>(fx * tile_scale / scale);
      if (sx >= 0 && sx < tile_span_w) {
        copyRGBA(&dst_row[fx * 4], &src_row[sx * 4]);
      }
    }
  }

  return encodeImagePng(final_buf, final_w, final_h);
}

void TileGenerator::drawDebugOverlay(std::vector<unsigned char>& image,
                                     const int z,
                                     const int x,
                                     const int y,
                                     const double px_per_css) const
{
  const Color yellow{.r = 255, .g = 255, .b = 0, .a = 255};
  // The output buffer is tile_px on a side, NOT kTileSizeInPixel.  Recover the
  // real dimension: hardcoding 256 boxed the whole overlay into the top-left
  // 256x256 corner of a HiDPI tile, so the "tile" outline drew at 1/dpr of the
  // tile it was supposed to trace.
  const int dim = bufferDim(image);
  const int last = dim - 1;

  // Draw 1-pixel yellow border
  for (int i = 0; i < dim; ++i) {
    setPixel(image, i, 0, yellow, dim);
    setPixel(image, i, last, yellow, dim);
    setPixel(image, 0, i, yellow, dim);
    setPixel(image, last, i, yellow, dim);
  }

  // Build the label string "z=<zoom> <x>/<y>"
  const std::string label = "z=" + std::to_string(z) + " " + std::to_string(x)
                            + "/" + std::to_string(y);

  const int margin = static_cast<int>(std::lround(4 * px_per_css));
  // Floor at 10px, matching rasterizeWebPainterOps: a dpr < 0.5 (browser zoom
  // out) would otherwise round the height toward 0 and hand fontAtlasGetFont a
  // degenerate size.
  const int font_px
      = std::max(10, static_cast<int>(std::lround(20 * px_per_css)));
  drawText(image, margin, margin, label, fontAtlasGetFont(font_px), yellow);
}

Color toTileColor(const web::Painter::Color& c)
{
  return Color{
      .r = static_cast<unsigned char>(c.r),
      .g = static_cast<unsigned char>(c.g),
      .b = static_cast<unsigned char>(c.b),
      .a = static_cast<unsigned char>(c.a),
  };
}

/* static */
void TileGenerator::setRendererHooks(RendererHooks hooks)
{
  // Blocks until any in-flight hook call returns, which is what lets
  // WebServer::stop() clear the hooks before destroying the WebViewerHook
  // they capture.
  const std::lock_guard<std::mutex> lock(rendererHooksMutex());
  rendererHooks() = std::move(hooks);
}

void TileGenerator::drawRendererOverlay(std::vector<unsigned char>& image,
                                        const TileFrame& frame,
                                        const bool debug_live,
                                        odb::dbTechLayer* layer) const
{
  const std::lock_guard<std::mutex> lock(rendererHooksMutex());
  const auto& draw = rendererHooks().draw;
  if (!draw) {
    return;
  }
  draw(image, frame, debug_live, layer);
}

// Convert a PenState width to pixel width for rasterization.
// Cosmetic pens are always 1 screen pixel (matching Qt semantics).
static int penWidthPx(const PenState& pen, double scale)
{
  if (pen.cosmetic) {
    return std::max(1, pen.width);
  }
  return std::max(1, static_cast<int>(pen.width * scale));
}

// Rasterize a single WebPainter's recorded DrawOps into a pixel buffer.
// Exposed so that the WebServer-installed debug-overlay callback can
// reuse tile_generator's line / polygon / bitmap primitives.
void TileGenerator::rasterizeWebPainterOps(std::vector<unsigned char>& image,
                                           const std::vector<DrawOp>& ops,
                                           const TileFrame& frame) const
{
  // Buffer side length (tile_px = 256*dpr) — every Y flip below is relative
  // to it, not to a fixed 256.
  const int dim = bufferDim(image);
  for (const DrawOp& op : ops) {
    rasterizeWebPainterOp(image, op, frame, dim);
  }
}

void TileGenerator::rasterizeWebPainterOp(std::vector<unsigned char>& image,
                                          const DrawOp& op,
                                          const TileFrame& frame,
                                          const int dim) const
{
  const double scale = frame.scale;
  if (const auto* r = std::get_if<DrawRectOp>(&op)) {
    const odb::Rect px = toPixels(frame, r->rect);
    // Fill first (if the brush paints), outline on top.
    if (r->brush.style != web::Painter::Brush::kNone && r->brush.color.a > 0) {
      const Color fill = toTileColor(r->brush.color);
      const FillPattern pattern = painterFill(r->brush.style);
      const int ox = patternAnchor(frame.origin_x, scale);
      const int oy = patternAnchor(frame.origin_y, scale);
      // Clipped to the buffer: a rect much larger than the tile would
      // otherwise visit every one of its pixels.
      const int y_lo = std::max(px.yMin(), 0);
      const int y_hi = std::min(px.yMax(), dim);
      const int x_lo = std::max(px.xMin(), 0);
      const int x_hi = std::min(px.xMax(), dim);
      for (int iy = y_lo; iy < y_hi; ++iy) {
        for (int ix = x_lo; ix < x_hi; ++ix) {
          if (patternCovers(pattern, ix + ox, iy + oy)) {
            blendPixel(image, ix, dim - 1 - iy, fill, dim);
          }
        }
      }
    }
    if (r->pen.color.a > 0 && px.dx() >= 1 && px.dy() >= 1) {
      const Color pen = toTileColor(r->pen.color);
      const int w = penWidthPx(r->pen, scale);
      const int x0 = px.xMin();
      const int x1 = px.xMax() - 1;
      const int y0 = dim - 1 - px.yMin();
      const int y1 = dim - 1 - (px.yMax() - 1);
      drawLine(image, x0, y0, x1, y0, pen, w);
      drawLine(image, x1, y0, x1, y1, pen, w);
      drawLine(image, x1, y1, x0, y1, pen, w);
      drawLine(image, x0, y1, x0, y0, pen, w);
    }
  } else if (const auto* l = std::get_if<DrawLineOp>(&op)) {
    if (l->pen.color.a == 0) {
      return;
    }
    // Oblique segment: convert in double so drawLine's clip keeps the
    // slope (see toPxXd).
    drawLine(image,
             toPxXd(l->p1.x(), frame),
             toPxYd(l->p1.y(), frame, dim),
             toPxXd(l->p2.x(), frame),
             toPxYd(l->p2.y(), frame, dim),
             toTileColor(l->pen.color),
             penWidthPx(l->pen, scale));
  } else if (const auto* c = std::get_if<DrawCircleOp>(&op)) {
    // Simple midpoint circle (outline only).
    const int cx = toPxX(c->cx, frame);
    const int cy = toPxY(c->cy, frame, dim);
    const int pr = std::max(1, static_cast<int>(c->r * scale));
    if (c->pen.color.a == 0) {
      return;
    }
    const Color pen = toTileColor(c->pen.color);
    int dx = pr;
    int dy = 0;
    int err = 1 - dx;
    while (dx >= dy) {
      blendPixel(image, cx + dx, cy + dy, pen);
      blendPixel(image, cx + dy, cy + dx, pen);
      blendPixel(image, cx - dy, cy + dx, pen);
      blendPixel(image, cx - dx, cy + dy, pen);
      blendPixel(image, cx - dx, cy - dy, pen);
      blendPixel(image, cx - dy, cy - dx, pen);
      blendPixel(image, cx + dy, cy - dx, pen);
      blendPixel(image, cx + dx, cy - dy, pen);
      ++dy;
      if (err < 0) {
        err += 2 * dy + 1;
      } else {
        --dx;
        err += 2 * (dy - dx) + 1;
      }
    }
  } else if (const auto* xop = std::get_if<DrawXOp>(&op)) {
    if (xop->pen.color.a == 0) {
      return;
    }
    const int cx = toPxX(xop->cx, frame);
    const int cy = toPxY(xop->cy, frame, dim);
    const int half = std::max(1, static_cast<int>(xop->size * scale / 2));
    const Color pen = toTileColor(xop->pen.color);
    const int w = penWidthPx(xop->pen, scale);
    drawLine(image, cx - half, cy - half, cx + half, cy + half, pen, w);
    drawLine(image, cx - half, cy + half, cx + half, cy - half, pen, w);
  } else if (const auto* p = std::get_if<DrawPolygonOp>(&op)) {
    if (p->brush.style != web::Painter::Brush::kNone && p->brush.color.a > 0) {
      odb::Polygon poly;
      poly.setPoints(p->points);
      fillPolygon(image,
                  poly,
                  frame,
                  toTileColor(p->brush.color),
                  /*blend=*/true,
                  painterFill(p->brush.style));
    }
    if (p->pen.color.a > 0) {
      const Color pen = toTileColor(p->pen.color);
      const int w = penWidthPx(p->pen, scale);
      const int n = static_cast<int>(p->points.size());
      for (int i = 0; i < n; ++i) {
        const odb::Point& a = p->points[i];
        const odb::Point& b = p->points[(i + 1) % n];
        // Polygon edges are arbitrary segments — same reason as DrawLineOp.
        drawLine(image,
                 toPxXd(a.x(), frame),
                 toPxYd(a.y(), frame, dim),
                 toPxXd(b.x(), frame),
                 toPxYd(b.y(), frame, dim),
                 pen,
                 w);
      }
    }
  } else if (const auto* s = std::get_if<DrawStringOp>(&op)) {
    if (s->pen.color.a == 0 || s->text.empty()) {
      return;
    }
    const auto str_font = fontAtlasGetFont(std::max(10, s->font.size));
    const int tw = getTextWidth(s->text, str_font);
    const int th = getTextHeight(str_font);
    int ax = toPxX(s->x, frame);
    int ay = toPxY(s->y, frame, dim);
    // Adjust anchor: text renders with top-left at (ax, ay).
    switch (s->anchor) {
      case web::Painter::kBottomLeft:
        ay -= th;
        break;
      case web::Painter::kBottomRight:
        ax -= tw;
        ay -= th;
        break;
      case web::Painter::kTopLeft:
        break;
      case web::Painter::kTopRight:
        ax -= tw;
        break;
      case web::Painter::kCenter:
        ax -= tw / 2;
        ay -= th / 2;
        break;
      case web::Painter::kBottomCenter:
        ax -= tw / 2;
        ay -= th;
        break;
      case web::Painter::kTopCenter:
        ax -= tw / 2;
        break;
      case web::Painter::kLeftCenter:
        ay -= th / 2;
        break;
      case web::Painter::kRightCenter:
        ax -= tw;
        ay -= th / 2;
        break;
    }
    const Color pen = toTileColor(s->pen.color);
    if (s->rotate_90) {
      drawTextRotated(image, ax, ay, s->text, str_font, pen);
    } else {
      drawText(image, ax, ay, s->text, str_font, pen);
    }
  }
}

/* static */
int TileGenerator::getTextWidth(const std::string_view text,
                                const GlyphCache::FontSize& font)
{
  return font.textWidth(text);
}

/* static */
int TileGenerator::getTextHeight(const GlyphCache::FontSize& font)
{
  return font.cellHeight();
}

/* static */
void TileGenerator::drawText(std::vector<unsigned char>& image,
                             const int x,
                             const int y,
                             const std::string_view text,
                             const GlyphCache::FontSize& font,
                             const Color& color)
{
  int cursor_x = x;
  for (size_t i = 0; i < text.size(); ++i) {
    const auto gi = font.glyph(text[i]);
    if (gi.alpha != nullptr) {
      for (int row = 0; row < gi.bmp_height; ++row) {
        for (int col = 0; col < gi.bmp_width; ++col) {
          const unsigned char alpha_val = gi.alpha[row * gi.bmp_width + col];
          if (alpha_val == 0) {
            continue;
          }
          Color src = color;
          src.a = static_cast<unsigned char>(
              (static_cast<int>(color.a) * alpha_val) / 255);
          blendPixel(
              image, cursor_x + gi.x_offset + col, y + gi.y_offset + row, src);
        }
      }
    }
    cursor_x += gi.advance;
    if (i + 1 < text.size()) {
      cursor_x += font.kern(text[i], text[i + 1]);
    }
  }
}

/* static */
void TileGenerator::drawTextRotated(std::vector<unsigned char>& image,
                                    const int x,
                                    const int y,
                                    const std::string_view text,
                                    const GlyphCache::FontSize& font,
                                    const Color& color)
{
  // 90° CW rotation: characters stack downward (y increasing).
  const int ch_h = font.cellHeight();
  int cursor_y = y;
  for (size_t i = 0; i < text.size(); ++i) {
    const auto gi = font.glyph(text[i]);
    if (gi.alpha != nullptr) {
      for (int row = 0; row < gi.bmp_height; ++row) {
        for (int col = 0; col < gi.bmp_width; ++col) {
          const unsigned char alpha_val = gi.alpha[row * gi.bmp_width + col];
          if (alpha_val == 0) {
            continue;
          }
          Color src = color;
          src.a = static_cast<unsigned char>(
              (static_cast<int>(color.a) * alpha_val) / 255);
          // Rotate 90° CW: (x_off+col, y_off+row) → screen
          //   (x + (H-1-(y_off+row)), cursor_y + x_off+col)
          const int px = x + (ch_h - 1 - gi.y_offset - row);
          const int py = cursor_y + gi.x_offset + col;
          blendPixel(image, px, py, src);
        }
      }
    }
    cursor_y += gi.advance;
    if (i + 1 < text.size()) {
      cursor_y += font.kern(text[i], text[i + 1]);
    }
  }
}

/* static */
void TileGenerator::drawTextOutlined(std::vector<unsigned char>& image,
                                     const int x,
                                     const int y,
                                     const std::string_view text,
                                     const GlyphCache::FontSize& font,
                                     const Color& color,
                                     const Color& outline,
                                     const int radius,
                                     const bool rotated)
{
  // Walks the glyphs the way drawText does: x along the line, y down from
  // its top.
  const auto for_each_glyph = [&](const auto& visit) {
    int cursor = 0;
    for (size_t i = 0; i < text.size(); ++i) {
      const GlyphCache::GlyphInfo gi = font.glyph(text[i]);
      if (gi.alpha != nullptr) {
        visit(gi, cursor);
      }
      cursor += gi.advance;
      if (i + 1 < text.size()) {
        cursor += font.kern(text[i], text[i + 1]);
      }
    }
  };

  // Coverage of the whole string, padded by the radius so the ring fits.
  int lo_x = 0;
  int hi_x = font.textWidth(text);
  int lo_y = 0;
  int hi_y = font.cellHeight();
  for_each_glyph([&](const GlyphCache::GlyphInfo& gi, const int cursor) {
    lo_x = std::min(lo_x, cursor + gi.x_offset);
    hi_x = std::max(hi_x, cursor + gi.x_offset + gi.bmp_width);
    lo_y = std::min(lo_y, gi.y_offset);
    hi_y = std::max(hi_y, gi.y_offset + gi.bmp_height);
  });
  const int ox = radius - lo_x;
  const int oy = radius - lo_y;
  const int w = hi_x - lo_x + 2 * radius;
  const int h = hi_y - lo_y + 2 * radius;
  std::vector<unsigned char> cov(static_cast<size_t>(w) * h, 0);
  for_each_glyph([&](const GlyphCache::GlyphInfo& gi, const int cursor) {
    for (int row = 0; row < gi.bmp_height; ++row) {
      for (int col = 0; col < gi.bmp_width; ++col) {
        unsigned char& c = cov[static_cast<size_t>(oy + gi.y_offset + row) * w
                               + ox + cursor + gi.x_offset + col];
        c = std::max(c, gi.alpha[row * gi.bmp_width + col]);
      }
    }
  });

  // The ring is the coverage dilated by `radius`: a max filter along each axis.
  const auto dilate
      = [&](const std::vector<unsigned char>& src, const bool along_x) {
          std::vector<unsigned char> dst(src.size(), 0);
          const int len = along_x ? w : h;
          for (int my = 0; my < h; ++my) {
            for (int mx = 0; mx < w; ++mx) {
              const int at = along_x ? mx : my;
              unsigned char m = 0;
              for (int k = std::max(0, at - radius);
                   k <= std::min(len - 1, at + radius);
                   ++k) {
                m = std::max(m,
                             src[static_cast<size_t>(along_x ? my : k) * w
                                 + (along_x ? k : mx)]);
              }
              dst[static_cast<size_t>(my) * w + mx] = m;
            }
          }
          return dst;
        };
  const std::vector<unsigned char> ring = dilate(dilate(cov, true), false);

  const int dim = bufferDim(image);
  const int ch_h = font.cellHeight();
  for (int my = 0; my < h; ++my) {
    for (int mx = 0; mx < w; ++mx) {
      const unsigned char a = ring[static_cast<size_t>(my) * w + mx];
      if (a == 0) {
        continue;
      }
      const int tx = mx - ox;
      const int ty = my - oy;
      // drawTextRotated's 90° clockwise map.
      const int px = rotated ? x + (ch_h - 1 - ty) : x + tx;
      const int py = rotated ? y + tx : y + ty;
      Color c = outline;
      c.a = static_cast<unsigned char>((static_cast<int>(c.a) * a) / 255);
      blendPixel(image, px, py, c, dim);
    }
  }
  if (rotated) {
    drawTextRotated(image, x, y, text, font, color);
  } else {
    drawText(image, x, y, text, font, color);
  }
}

/* static */
void TileGenerator::drawLabelText(std::vector<unsigned char>& image,
                                  const int x,
                                  const int y,
                                  const std::string_view text,
                                  const GlyphCache::FontSize& font,
                                  const Color& color,
                                  const bool rotated,
                                  const int ring)
{
  if (ring > 0) {
    drawTextOutlined(
        image, x, y, text, font, color, kLabelOutline, ring, rotated);
  } else if (rotated) {
    drawTextRotated(image, x, y, text, font, color);
  } else {
    drawText(image, x, y, text, font, color);
  }
}

/* static */
void TileGenerator::blendPixel(std::vector<unsigned char>& image,
                               const int x,
                               const int y,
                               const Color& c,
                               int dim)
{
  if (dim < 0) {
    dim = bufferDim(image);
  }
  if (x < 0 || x >= dim || y < 0 || y >= dim) {
    return;
  }
  const int i = (y * dim + x) * 4;
  compositePixel(&image[i], c);
}

void TileGenerator::drawFilledRect(std::vector<unsigned char>& buffer,
                                   const odb::Rect& rect,
                                   const Color& color,
                                   const FillPattern pattern,
                                   const int ox,
                                   const int oy,
                                   int dim) const
{
  // kNone paints nothing: skip the pixel loop entirely.
  if (pattern == FillPattern::kNone) {
    return;
  }
  if (dim < 0) {
    dim = bufferDim(buffer);
  }
  const int x_start = std::max(0, rect.xMin());
  const int x_end = std::min(dim, rect.xMax());
  const int y_start = std::max(0, rect.yMin());
  const int y_end = std::min(dim, rect.yMax());
  if (x_start >= x_end || y_start >= y_end) {
    return;
  }

  if (pattern == FillPattern::kSolid) {
    const int width = x_end - x_start;
    const size_t span_bytes = static_cast<size_t>(width) * 4;
    for (int iy = y_start; iy < y_end; ++iy) {
      const int draw_y = dim - 1 - iy;
      unsigned char* row = &buffer[(draw_y * dim + x_start) * 4];
      fillSpan({row, span_bytes}, color);
    }
    return;
  }

  for (int iy = y_start; iy < y_end; ++iy) {
    const int draw_y = dim - 1 - iy;
    for (int ix = x_start; ix < x_end; ++ix) {
      if (!patternCovers(pattern, ix + ox, iy + oy)) {
        continue;
      }
      setPixel(buffer, ix, draw_y, color, dim);
    }
  }
}

void TileGenerator::drawHighlight(std::vector<unsigned char>& image,
                                  const std::vector<odb::Rect>& rects,
                                  const std::vector<odb::Polygon>& polys,
                                  const TileFrame& frame) const
{
  const odb::Rect& dbu_tile = frame.cull;
  const Color fill{.r = 255, .g = 255, .b = 0, .a = 30};
  const Color border{.r = 255, .g = 255, .b = 0, .a = 255};
  const int dim = bufferDim(image);

  for (const odb::Rect& rect : rects) {
    if (!dbu_tile.overlaps(rect)) {
      continue;
    }
    const odb::Rect overlap = rect.intersect(dbu_tile);
    const odb::Rect draw = toPixels(frame, overlap);

    // Semi-transparent yellow fill
    for (int iy = draw.yMin(); iy < draw.yMax(); ++iy) {
      for (int ix = draw.xMin(); ix < draw.xMax(); ++ix) {
        blendPixel(image, ix, dim - 1 - iy, fill, dim);
      }
    }

    // Solid yellow border (only where edge is within the tile)
    const odb::Rect full_draw = toPixels(frame, rect);
    if (full_draw.xMin() >= 0 && full_draw.xMin() < dim) {
      for (int iy = draw.yMin(); iy < draw.yMax(); ++iy) {
        setPixel(image, full_draw.xMin(), dim - 1 - iy, border, dim);
      }
    }
    if (full_draw.xMax() > 0 && full_draw.xMax() <= dim) {
      const int rx = full_draw.xMax() - 1;
      for (int iy = draw.yMin(); iy < draw.yMax(); ++iy) {
        setPixel(image, rx, dim - 1 - iy, border, dim);
      }
    }
    if (full_draw.yMin() >= 0 && full_draw.yMin() < dim) {
      for (int ix = draw.xMin(); ix < draw.xMax(); ++ix) {
        setPixel(image, ix, dim - 1 - full_draw.yMin(), border, dim);
      }
    }
    if (full_draw.yMax() > 0 && full_draw.yMax() <= dim) {
      const int ty = full_draw.yMax() - 1;
      for (int ix = draw.xMin(); ix < draw.xMax(); ++ix) {
        setPixel(image, ix, dim - 1 - ty, border, dim);
      }
    }
  }

  // Polygon highlights (octilinear shapes)
  for (const odb::Polygon& poly : polys) {
    const odb::Rect bbox = poly.getEnclosingRect();
    if (!dbu_tile.overlaps(bbox)) {
      continue;
    }

    // Semi-transparent yellow fill
    fillPolygon(image, poly, frame, fill, /*blend=*/true);

    // Solid yellow border — draw each edge.  Oblique by nature (these are the
    // octagons of octilinear SWires), so convert in double and let drawLine
    // clip: a vertex a whole die outside the tile overflows an int cast, and
    // saturating it per axis would tilt the edge.
    const auto& points = poly.getPoints();
    const int n = static_cast<int>(points.size());
    for (int i = 0; i < n - 1; ++i) {
      drawLine(image,
               toPxXd(points[i].x(), frame),
               toPxYd(points[i].y(), frame, dim),
               toPxXd(points[i + 1].x(), frame),
               toPxYd(points[i + 1].y(), frame, dim),
               border,
               penWidthCss(frame));
    }
  }
}

void TileGenerator::drawColoredPolygons(
    std::vector<unsigned char>& image,
    const std::vector<ColoredPolygon>& polys,
    const TileFrame& frame) const
{
  const odb::Rect& dbu_tile = frame.cull;
  const int dim = bufferDim(image);
  for (const ColoredPolygon& cp : polys) {
    const odb::Polygon& poly = cp.poly;
    if (!dbu_tile.overlaps(poly.getEnclosingRect())) {
      continue;
    }
    Color border = cp.color;
    border.a = 255;

    // Semi-transparent fill in the group's color.
    fillPolygon(image, poly, frame, cp.color, /*blend=*/true);

    // Solid outline in the group's color — draw each edge, wrapping the last
    // point back to the first so the outline is closed even if the point list
    // is open.  Octilinear by nature, so convert in double and let drawLine
    // clip (see drawHighlight): saturating each axis would tilt the edge.
    const auto& points = poly.getPoints();
    const int n = static_cast<int>(points.size());
    for (int i = 0; i < n; ++i) {
      const odb::Point& p0 = points[i];
      const odb::Point& p1 = points[(i + 1) % n];
      drawLine(image,
               toPxXd(p0.x(), frame),
               toPxYd(p0.y(), frame, dim),
               toPxXd(p1.x(), frame),
               toPxYd(p1.y(), frame, dim),
               border,
               penWidthCss(frame));
    }
  }
}

void TileGenerator::drawColoredHighlight(std::vector<unsigned char>& image,
                                         const std::vector<ColoredRect>& rects,
                                         const std::string& current_layer,
                                         const TileFrame& frame) const
{
  const odb::Rect& dbu_tile = frame.cull;
  const bool draw_all = current_layer.empty() || current_layer == "_instances";
  const int dim = bufferDim(image);
  for (const auto& cr : rects) {
    // Layer filtering: draw on _instances (overview), overlay (empty
    // current_layer), or matching layer.
    if (!draw_all && !cr.layer.empty() && cr.layer != current_layer) {
      continue;
    }
    if (!dbu_tile.overlaps(cr.rect)) {
      continue;
    }
    const odb::Rect overlap = cr.rect.intersect(dbu_tile);
    const odb::Rect draw = toPixels(frame, overlap);

    if (cr.filled) {
      // DRC marker style: semi-transparent filled rect with solid outline.
      // Matches the Qt GUI's DRCRenderer (white pen + white-alpha brush).

      // Fill interior
      const int pxl = std::max(0, draw.xMin());
      const int pyl = std::max(0, draw.yMin());
      const int pxh = std::min(dim - 1, draw.xMax());
      const int pyh = std::min(dim - 1, draw.yMax());
      for (int iy = pyl; iy <= pyh; ++iy) {
        for (int ix = pxl; ix <= pxh; ++ix) {
          blendPixel(image, ix, dim - 1 - iy, cr.color, dim);
        }
      }

      // Solid outline
      Color outline = cr.color;
      outline.a = 255;
      // Bottom edge
      for (int ix = pxl; ix <= pxh; ++ix) {
        blendPixel(image, ix, dim - 1 - pyl, outline, dim);
      }
      // Top edge
      for (int ix = pxl; ix <= pxh; ++ix) {
        blendPixel(image, ix, dim - 1 - pyh, outline, dim);
      }
      // Left edge
      for (int iy = pyl; iy <= pyh; ++iy) {
        blendPixel(image, pxl, dim - 1 - iy, outline, dim);
      }
      // Right edge
      for (int iy = pyl; iy <= pyh; ++iy) {
        blendPixel(image, pxh, dim - 1 - iy, outline, dim);
      }
    } else {
      // Timing path style: centerline through the shape.
      const int cx = (draw.xMin() + draw.xMax()) / 2;
      const int cy = (draw.yMin() + draw.yMax()) / 2;

      Color line_color = cr.color;
      line_color.a = 255;

      if (draw.dx() >= draw.dy()) {
        drawLine(image,
                 draw.xMin(),
                 dim - 1 - cy,
                 draw.xMax(),
                 dim - 1 - cy,
                 line_color);
      } else {
        drawLine(image,
                 cx,
                 dim - 1 - draw.yMin(),
                 cx,
                 dim - 1 - draw.yMax(),
                 line_color);
      }
    }
  }
}

/* static */
void TileGenerator::drawLine(std::vector<unsigned char>& image,
                             const double fx0,
                             const double fy0,
                             const double fx1,
                             const double fy1,
                             const Color& c,
                             const int width,
                             int dim)
{
  if (dim < 0) {
    dim = bufferDim(image);
  }
  // Brush extent either side of the traced pixel, as a half-open span so an
  // EVEN width covers `width` pixels rather than width-1: (width-1)/2 alone
  // rounds 2 down to a 1 px brush, which halved every hairlineCss() stroke.
  const int r_lo = (width - 1) / 2;
  const int r_hi = width / 2;
  int x0 = 0;
  int y0 = 0;
  int x1 = 0;
  int y1 = 0;

  // Liang-Barsky clip against the tile (with a margin for the brush
  // radius) BEFORE running Bresenham: callers may pass endpoints far
  // outside the tile (flywires, region edges at deep zoom) and an
  // unclipped line iterates one step per pixel of its full length.
  // The bound follows the buffer, like setPixel/drawFilledRect: buffers are
  // not always 256 px, and a hardcoded 256 would clip a larger one.
  //
  // Clipping (not saturating) is also what keeps the slope exact: the clip
  // moves both endpoints along the segment's own parameter t, so the
  // in-bounds result is collinear with the input no matter how far outside
  // the tile the endpoints started.
  {
    const double lo = -r_hi - 1.0;
    const double hi = dim + r_hi;
    const double dxf = fx1 - fx0;
    const double dyf = fy1 - fy0;
    double t0 = 0.0;
    double t1 = 1.0;
    auto clip = [&t0, &t1](double p, double q) {
      if (p == 0.0) {
        return q >= 0.0;  // parallel: inside iff q >= 0
      }
      const double t = q / p;
      if (p < 0) {
        if (t > t1) {
          return false;
        }
        t0 = std::max(t0, t);
      } else {
        if (t < t0) {
          return false;
        }
        t1 = std::min(t1, t);
      }
      return true;
    };
    if (!clip(-dxf, fx0 - lo) || !clip(dxf, hi - fx0) || !clip(-dyf, fy0 - lo)
        || !clip(dyf, hi - fy0)) {
      return;  // fully outside the tile
    }
    // Both ends now lie inside [lo, hi], so the casts cannot overflow.
    x1 = static_cast<int>(std::lround(fx0 + t1 * dxf));
    y1 = static_cast<int>(std::lround(fy0 + t1 * dyf));
    x0 = static_cast<int>(std::lround(fx0 + t0 * dxf));
    y0 = static_cast<int>(std::lround(fy0 + t0 * dyf));
  }

  // Bresenham's line algorithm
  int dx = std::abs(x1 - x0);
  int dy = std::abs(y1 - y0);
  int sx = x0 < x1 ? 1 : -1;
  int sy = y0 < y1 ? 1 : -1;
  int err = dx - dy;

  while (true) {
    if (r_lo == 0 && r_hi == 0) {
      blendPixel(image, x0, y0, c, dim);
    } else {
      for (int dy2 = -r_lo; dy2 <= r_hi; dy2++) {
        for (int dx2 = -r_lo; dx2 <= r_hi; dx2++) {
          blendPixel(image, x0 + dx2, y0 + dy2, c, dim);
        }
      }
    }

    if (x0 == x1 && y0 == y1) {
      break;
    }
    int e2 = 2 * err;
    if (e2 > -dy) {
      err -= dy;
      x0 += sx;
    }
    if (e2 < dx) {
      err += dx;
      y0 += sy;
    }
  }
}

void TileGenerator::drawFlightLines(std::vector<unsigned char>& image,
                                    const std::vector<FlightLine>& lines,
                                    const TileFrame& frame) const
{
  const int dim = bufferDim(image);
  for (const auto& fl : lines) {
    // Convert DBU to pixel coordinates in double and let drawLine clip:
    // flywires can be far longer than a tile, and the clamped int conversion
    // would tilt them once one axis saturated at extreme zoom.
    const double px0 = toPxXd(fl.p1.x(), frame);
    const double py0 = toPxYd(fl.p1.y(), frame, dim);
    const double px1 = toPxXd(fl.p2.x(), frame);
    const double py1 = toPxYd(fl.p2.y(), frame, dim);

    // Rough bounding-box check: skip if line can't cross this tile
    const double lx0 = std::min(px0, px1), lx1 = std::max(px0, px1);
    const double ly0 = std::min(py0, py1), ly1 = std::max(py0, py1);
    if (lx1 < 0 || lx0 >= dim || ly1 < 0 || ly0 >= dim) {
      continue;
    }

    Color c = fl.color;
    c.a = 220;
    drawLine(image, px0, py0, px1, py1, c, penWidthCss(frame));
  }
}

namespace {

// One anchor name and where it puts the text box relative to the anchor
// point, as an edge to pin per axis.  kMin is the low-coordinate edge in
// PIXEL space, so vertically it is the box's top (pixel rows grow downward
// while DBU grow up).
struct AnchorEntry
{
  enum Edge
  {
    kMin,
    kMid,
    kMax
  };
  const char* name;
  Edge h;
  Edge v;
};

// The one table behind anchorNames(), isValidAnchor() and the placement in
// drawTextLabels, so a name can never be accepted and then not drawn.  The
// spellings must match web::Painter::anchors(); the order is only that of the
// literal in painter.cpp and means nothing (anchors() is a std::map, so it
// iterates alphabetically).  The edges reproduce the switch over
// web::Painter::Anchor in drawPainterOps.
constexpr AnchorEntry kAnchors[] = {
    {"bottom left", AnchorEntry::kMin, AnchorEntry::kMax},
    {"bottom right", AnchorEntry::kMax, AnchorEntry::kMax},
    {"top left", AnchorEntry::kMin, AnchorEntry::kMin},
    {"top right", AnchorEntry::kMax, AnchorEntry::kMin},
    {"center", AnchorEntry::kMid, AnchorEntry::kMid},
    {"bottom center", AnchorEntry::kMid, AnchorEntry::kMax},
    {"top center", AnchorEntry::kMid, AnchorEntry::kMin},
    {"left center", AnchorEntry::kMin, AnchorEntry::kMid},
    {"right center", AnchorEntry::kMax, AnchorEntry::kMid},
};

// "center" is both the documented default and the unrecognized-name
// fallback; pin its slot so reordering kAnchors cannot quietly change either.
constexpr size_t kCenterAnchor = 4;
static_assert(std::string_view(kAnchors[kCenterAnchor].name) == "center");

// The entry for `anchor`, or the "center" entry when it names nothing.
const AnchorEntry& anchorEntry(const std::string& anchor)
{
  for (const AnchorEntry& a : kAnchors) {
    if (anchor == a.name) {
      return a;
    }
  }
  return kAnchors[kCenterAnchor];
}

}  // namespace

const std::vector<std::string>& anchorNames()
{
  static const std::vector<std::string> names = [] {
    std::vector<std::string> out;
    out.reserve(std::size(kAnchors));
    for (const AnchorEntry& a : kAnchors) {
      out.emplace_back(a.name);
    }
    return out;
  }();
  return names;
}

bool isValidAnchor(const std::string& anchor)
{
  return std::any_of(
      std::begin(kAnchors),
      std::end(kAnchors),
      [&anchor](const AnchorEntry& a) { return anchor == a.name; });
}

void TileGenerator::drawTextLabels(std::vector<unsigned char>& image,
                                   const std::vector<TextLabel>& labels,
                                   const TileFrame& frame) const
{
  const int dim = bufferDim(image);
  for (const auto& label : labels) {
    if (label.text.empty()) {
      continue;
    }
    // The label's size is authored in CSS px, so it scales with the display
    // like every other pixel-specified size; a fixed value would shrink as
    // the ratio rises.
    constexpr int kDefaultLabelFontHeightCss = 14;
    const int font_px = std::max(
        1,
        static_cast<int>(std::lround(
            (label.size > 0 ? label.size : kDefaultLabelFontHeightCss)
            * frame.px_per_css)));
    const GlyphCache::FontSize& font = fontAtlasGetFont(font_px);
    const int text_width = getTextWidth(label.text, font);
    const int text_height = getTextHeight(font);
    const int pixel_x = toPxX(label.pos.x(), frame);
    const int pixel_y = toPxY(label.pos.y(), frame, dim);

    // Position the text box relative to the anchor point.  An unrecognized
    // name centres, matching Painter::stringToAnchor's fallback; the API
    // layers reject one before it gets here, so this is only the last word.
    // The box may straddle a tile seam; skip only when it is fully off-tile so
    // each tile draws its slice (drawText clips per-pixel).
    const AnchorEntry& a = anchorEntry(label.anchor);
    int text_px_min = pixel_x - text_width / 2;
    if (a.h == AnchorEntry::kMin) {
      text_px_min = pixel_x;
    } else if (a.h == AnchorEntry::kMax) {
      text_px_min = pixel_x - text_width;
    }
    int text_py_min = pixel_y - text_height / 2;
    if (a.v == AnchorEntry::kMin) {
      text_py_min = pixel_y;
    } else if (a.v == AnchorEntry::kMax) {
      text_py_min = pixel_y - text_height;
    }

    if (text_px_min + text_width <= 0 || text_px_min >= dim
        || text_py_min + text_height <= 0 || text_py_min >= dim) {
      continue;
    }
    drawText(image, text_px_min, text_py_min, label.text, font, label.color);
  }
}

std::vector<unsigned char> TileGenerator::renderDebugRendererTile(
    const int z,
    const int x,
    int y,
    const bool debug_live) const
{
  // Composited into save_image, which works at the unscaled tile size.
  constexpr double effective_dpr = 1.0;
  constexpr int dim = kTileSizeInPixel;
  std::vector<unsigned char> image(static_cast<size_t>(dim) * dim * 4,
                                   0);  // transparent

  const double num_tiles_at_zoom = pow(2, z);
  y = num_tiles_at_zoom - 1 - y;  // flip Y
  const odb::Rect full_bounds = getBounds();
  if (full_bounds.maxDXDY() <= 0) {
    return {};
  }
  const double tile_dbu_size = full_bounds.maxDXDY() / num_tiles_at_zoom;
  const TileFrame frame = tileFrame(
      full_bounds, x, y, tile_dbu_size, dim / tile_dbu_size, effective_dpr);

  drawRendererOverlay(image, frame, debug_live, /*layer=*/nullptr);
  return image;
}

//------------------------------------------------------------------------------
// User text labels (2.12) — global design annotations
//------------------------------------------------------------------------------

namespace {
// A label's font height in CSS px, bounded on the way in.  0 keeps its meaning
// of "unspecified", which drawTextLabels() reads as its own default.
//
// Bounded because the size reaches GlyphCache, which rasterizes all 95
// printable ASCII glyphs at that height and holds the result for the life of
// the process: every other font height in the renderer is a constant scaled by
// the quantized device pixel ratio, so this is the one a caller can make
// arbitrarily large.  Applied where the label is stored rather than at either
// entry point, so the Tcl command and the websocket request are bounded by the
// same line and labelsJson() reports back the size that will actually be drawn.
// The ceiling is taller than a whole tile at the maximum ratio, well past any
// legible label.
int boundLabelSize(const int size)
{
  return std::clamp(size, 0, TileGenerator::kMaxLabelSize);
}
}  // namespace

std::string TileGenerator::addLabel(const odb::Point& pos,
                                    const std::string& text,
                                    const Color& color,
                                    const int size,
                                    const std::string& anchor,
                                    const std::string& name)
{
  std::lock_guard<std::mutex> lock(labels_mutex_);
  auto name_in_use = [this](const std::string& n) {
    for (const auto& l : labels_) {
      if (l.name == n) {
        return true;
      }
    }
    return false;
  };
  std::string label_name = name;
  if (label_name.empty()) {
    // Auto-generate; skip ids already taken by a user-named label.
    do {
      label_name = "label" + std::to_string(next_label_id_++);
    } while (name_in_use(label_name));
  } else if (name_in_use(label_name)) {
    // Reject a duplicate explicit name (mirrors the Qt GUI, which warns
    // GUI-44).
    return "";
  }
  labels_.push_back({pos,
                     text,
                     color,
                     boundLabelSize(size),
                     anchor.empty() ? "center" : anchor,
                     label_name});
  return label_name;
}

bool TileGenerator::deleteLabel(const std::string& name)
{
  std::lock_guard<std::mutex> lock(labels_mutex_);
  for (auto it = labels_.begin(); it != labels_.end(); ++it) {
    if (it->name == name) {
      labels_.erase(it);
      return true;
    }
  }
  return false;
}

bool TileGenerator::updateLabel(const std::string& name,
                                const odb::Point& pos,
                                const std::string& text,
                                const Color& color,
                                const int size,
                                const std::string& anchor)
{
  std::lock_guard<std::mutex> lock(labels_mutex_);
  for (auto& l : labels_) {
    if (l.name == name) {
      l.pos = pos;
      l.text = text;
      l.color = color;
      l.size = boundLabelSize(size);
      l.anchor = anchor.empty() ? "center" : anchor;
      return true;
    }
  }
  return false;
}

void TileGenerator::clearLabels()
{
  std::lock_guard<std::mutex> lock(labels_mutex_);
  labels_.clear();
}

std::vector<TextLabel> TileGenerator::labelsForDraw() const
{
  std::lock_guard<std::mutex> lock(labels_mutex_);
  std::vector<TextLabel> out;
  out.reserve(labels_.size());
  for (const auto& l : labels_) {
    out.push_back({l.pos, l.text, l.color, l.size, l.anchor});
  }
  return out;
}

boost::json::array TileGenerator::labelsJson() const
{
  std::lock_guard<std::mutex> lock(labels_mutex_);
  boost::json::array arr;
  arr.reserve(labels_.size());
  for (const auto& l : labels_) {
    boost::json::object o;
    o["name"] = l.name;
    o["x"] = l.pos.x();
    o["y"] = l.pos.y();
    o["text"] = l.text;
    o["size"] = l.size;
    o["anchor"] = l.anchor;
    boost::json::object c;
    c["r"] = static_cast<int>(l.color.r);
    c["g"] = static_cast<int>(l.color.g);
    c["b"] = static_cast<int>(l.color.b);
    c["a"] = static_cast<int>(l.color.a);
    o["color"] = std::move(c);
    arr.emplace_back(std::move(o));
  }
  return arr;
}

void TileGenerator::drawRouteGuides(std::vector<unsigned char>& image,
                                    const std::set<uint32_t>& net_ids,
                                    const std::string& layer,
                                    const Color& layer_color,
                                    const TileFrame& frame) const
{
  const odb::Rect& dbu_tile = frame.cull;
  odb::dbBlock* block = getBlock();
  if (!block) {
    return;
  }

  const Color fill{
      .r = layer_color.r, .g = layer_color.g, .b = layer_color.b, .a = 50};
  const Color border{
      .r = layer_color.r, .g = layer_color.g, .b = layer_color.b, .a = 180};
  const int dim = bufferDim(image);

  for (const uint32_t net_id : net_ids) {
    odb::dbNet* net = odb::dbNet::getValidNet(block, net_id);
    if (!net) {
      continue;
    }
    for (odb::dbGuide* guide : net->getGuides()) {
      if (guide->getLayer()->getName() != layer) {
        continue;
      }
      const odb::Rect box = guide->getBox();
      if (!dbu_tile.overlaps(box)) {
        continue;
      }
      const odb::Rect overlap = box.intersect(dbu_tile);
      const odb::Rect draw = toPixels(frame, overlap);

      // Semi-transparent fill
      for (int iy = draw.yMin(); iy < draw.yMax(); ++iy) {
        for (int ix = draw.xMin(); ix < draw.xMax(); ++ix) {
          blendPixel(image, ix, dim - 1 - iy, fill, dim);
        }
      }

      // Border (only where guide edge is within this tile)
      const odb::Rect full_draw = toPixels(frame, box);
      if (full_draw.xMin() >= 0 && full_draw.xMin() < dim) {
        for (int iy = draw.yMin(); iy < draw.yMax(); ++iy) {
          blendPixel(image, full_draw.xMin(), dim - 1 - iy, border, dim);
        }
      }
      if (full_draw.xMax() > 0 && full_draw.xMax() <= dim) {
        const int rx = full_draw.xMax() - 1;
        for (int iy = draw.yMin(); iy < draw.yMax(); ++iy) {
          blendPixel(image, rx, dim - 1 - iy, border, dim);
        }
      }
      if (full_draw.yMin() >= 0 && full_draw.yMin() < dim) {
        for (int ix = draw.xMin(); ix < draw.xMax(); ++ix) {
          blendPixel(image, ix, dim - 1 - full_draw.yMin(), border, dim);
        }
      }
      if (full_draw.yMax() > 0 && full_draw.yMax() <= dim) {
        const int ty = full_draw.yMax() - 1;
        for (int ix = draw.xMin(); ix < draw.xMax(); ++ix) {
          blendPixel(image, ix, dim - 1 - ty, border, dim);
        }
      }
    }
  }
}

//------------------------------------------------------------------------------
// Timing path highlight shape collection
//------------------------------------------------------------------------------

std::vector<std::pair<const ChipletNode*, const char*>> chipletPrefixMatches(
    const std::vector<ChipletNode>& chiplets,
    const std::string& name)
{
  const std::string_view name_view(name);
  std::vector<std::pair<const ChipletNode*, const char*>> matches;
  // Timing paths qualify a name with the chip-inst's name, and the layout's
  // selection with its full path from the root.  Names are tried first.
  for (const bool by_path : {false, true}) {
    for (const ChipletNode& node : chiplets) {
      // Only a chip-inst contributes a path component: the root node's name
      // is its block's, which never prefixes a name.
      if (node.inst == nullptr || !node.block) {
        continue;
      }
      const std::string& prefix = by_path ? node.path : node.name;
      if (name_view.size() <= prefix.size() || !name_view.starts_with(prefix)
          || name_view[prefix.size()] != odb::kChipletPathDelimiter) {
        continue;
      }
      matches.emplace_back(&node, name.c_str() + prefix.size() + 1);
    }
  }
  return matches;
}

std::tuple<odb::dbITerm*, odb::dbBTerm*, const ChipletNode*> resolvePin(
    const std::vector<ChipletNode>& chiplets,
    const std::string& pin_name)
{
  // Prefixed pass first.  Hierarchical instance names contain '/' too, so an
  // earlier chiplet can match the whole name and claim a pin that names a
  // later one.
  const auto matches = chipletPrefixMatches(chiplets, pin_name);
  for (const auto& [node, local] : matches) {
    if (odb::dbITerm* iterm = node->block->findITerm(local)) {
      return {iterm, nullptr, node};
    }
    if (odb::dbBTerm* bterm = node->block->findBTerm(local)) {
      return {nullptr, bterm, node};
    }
  }
  if (!matches.empty()) {
    // The prefix named a chiplet; do not let another one claim the pin.
    return {nullptr, nullptr, nullptr};
  }

  for (const ChipletNode& node : chiplets) {
    if (!node.block) {
      continue;
    }
    if (odb::dbITerm* iterm = node.block->findITerm(pin_name.c_str())) {
      return {iterm, nullptr, &node};
    }
    if (odb::dbBTerm* bterm = node.block->findBTerm(pin_name.c_str())) {
      return {nullptr, bterm, &node};
    }
    // Unprefixed: first match wins, so it is ambiguous between chiplets
    // holding same-named instances.
  }
  return {nullptr, nullptr, nullptr};
}

static odb::dbNet* getNetFromPin(odb::dbITerm* iterm, odb::dbBTerm* bterm)
{
  if (iterm) {
    return iterm->getNet();
  }
  if (bterm) {
    return bterm->getNet();
  }
  return nullptr;
}

// False when the pin has no location at all: a null terminal, or a bterm with
// no dbBPin (an unplaced port).
static bool getPinLocation(odb::dbITerm* iterm,
                           odb::dbBTerm* bterm,
                           odb::Point& out)
{
  if (iterm) {
    int x, y;
    if (iterm->getAvgXY(&x, &y)) {
      out = {x, y};
      return true;
    }
    // Fallback to instance center
    odb::Rect bbox = iterm->getInst()->getBBox()->getBox();
    out = {(bbox.xMin() + bbox.xMax()) / 2, (bbox.yMin() + bbox.yMax()) / 2};
    return true;
  }
  if (bterm) {
    for (odb::dbBPin* bpin : bterm->getBPins()) {
      odb::Rect r = bpin->getBBox();
      out = {(r.xMin() + r.xMax()) / 2, (r.yMin() + r.yMax()) / 2};
      return true;
    }
  }
  return false;
}

// Flight line between two pins, each transformed by its own chiplet.  Both ends
// must have a location: drawing from a pin that has none would put the line off
// at the die corner.
static void addFlightLine(odb::dbITerm* a_iterm,
                          odb::dbBTerm* a_bterm,
                          const odb::dbTransform& a_xfm,
                          odb::dbITerm* b_iterm,
                          odb::dbBTerm* b_bterm,
                          const odb::dbTransform& b_xfm,
                          const Color& color,
                          std::vector<FlightLine>& lines)
{
  odb::Point p1;
  odb::Point p2;
  if (!getPinLocation(a_iterm, a_bterm, p1)
      || !getPinLocation(b_iterm, b_bterm, p2)) {
    return;
  }
  a_xfm.apply(p1);
  b_xfm.apply(p2);
  lines.push_back({p1, p2, color});
}

void collectNetShapes(odb::dbNet* net,
                      odb::dbITerm* drv_iterm,
                      odb::dbBTerm* drv_bterm,
                      odb::dbITerm* snk_iterm,
                      odb::dbBTerm* snk_bterm,
                      const Color& color,
                      std::vector<ColoredRect>& rects,
                      std::vector<FlightLine>& lines,
                      const odb::dbTransform& xfm)
{
  odb::dbWire* wire = net->getWire();
  if (wire) {
    odb::dbWireShapeItr itr;
    odb::dbShape shape;
    for (itr.begin(wire); itr.next(shape);) {
      if (shape.isVia()) {
        std::vector<odb::dbShape> via_boxes;
        odb::dbShape::getViaBoxes(shape, via_boxes);
        for (const auto& vbox : via_boxes) {
          odb::dbTechLayer* layer = vbox.getTechLayer();
          odb::Rect r = vbox.getBox();
          xfm.apply(r);
          rects.push_back({r, color, layer ? layer->getName() : ""});
        }
      } else {
        odb::dbTechLayer* layer = shape.getTechLayer();
        odb::Rect r = shape.getBox();
        xfm.apply(r);
        rects.push_back({r, color, layer ? layer->getName() : ""});
      }
    }
  } else {
    // Unrouted: the net is one chiplet's, so both ends share its transform.
    addFlightLine(
        drv_iterm, drv_bterm, xfm, snk_iterm, snk_bterm, xfm, color, lines);
  }
}

void collectTimingPathShapes(const std::vector<ChipletNode>& chiplets,
                             const TimingPathSummary& path,
                             std::vector<ColoredRect>& rects,
                             std::vector<FlightLine>& lines)
{
  static const Color kLaunchClkColor{
      .r = 0, .g = 255, .b = 255, .a = 180};                            // Cyan
  static const Color kSignalColor{.r = 255, .g = 0, .b = 0, .a = 180};  // Red
  static const Color kCaptureClkColor{
      .r = 0, .g = 255, .b = 0, .a = 180};  // Green

  // Track nets already collected to avoid duplicates
  odb::PtrSet<odb::dbNet> seen_nets;
  // Same, for flight lines: the common clock is walked by both passes below.
  std::set<std::pair<const void*, const void*>> seen_pin_pairs;

  auto process_nodes = [&](const std::vector<TimingNode>& nodes,
                           const Color& clk_color,
                           const Color& data_color) {
    for (size_t i = 0; i + 1 < nodes.size(); i++) {
      auto [a_iterm, a_bterm, a_node] = resolvePin(chiplets, nodes[i].pin_name);
      auto [b_iterm, b_bterm, b_node]
          = resolvePin(chiplets, nodes[i + 1].pin_name);

      odb::dbNet* net_a = getNetFromPin(a_iterm, a_bterm);
      odb::dbNet* net_b = getNetFromPin(b_iterm, b_bterm);
      const bool same_net = net_a != nullptr && net_a == net_b;
      const Color& c = nodes[i].is_clock ? clk_color : data_color;

      if (same_net) {
        // A wire segment, drawn in the owning chiplet's frame.
        if (seen_nets.insert(net_a).second) {
          collectNetShapes(net_a,
                           a_iterm,
                           a_bterm,
                           b_iterm,
                           b_bterm,
                           c,
                           rects,
                           lines,
                           a_node->world_xfm);
        }
      } else if (a_node && b_node && a_node != b_node) {
        // Crosses chiplets: no net holds the connection, so draw it directly.
        // Within one chiplet a net-less pair is just a cell's own input to
        // output arc, which is not a connection to draw.
        const void* a_key = a_iterm ? static_cast<const void*>(a_iterm)
                                    : static_cast<const void*>(a_bterm);
        const void* b_key = b_iterm ? static_cast<const void*>(b_iterm)
                                    : static_cast<const void*>(b_bterm);
        const std::less<const void*> ptr_less;
        const auto key = ptr_less(a_key, b_key) ? std::pair(a_key, b_key)
                                                : std::pair(b_key, a_key);
        if (seen_pin_pairs.insert(key).second) {
          addFlightLine(a_iterm,
                        a_bterm,
                        a_node->world_xfm,
                        b_iterm,
                        b_bterm,
                        b_node->world_xfm,
                        c,
                        lines);
        }
      }
    }
  };

  // data_nodes: launch clock (is_clock=true) then signal portion
  process_nodes(path.data_nodes, kLaunchClkColor, kSignalColor);

  // capture_nodes: capture clock path
  process_nodes(path.capture_nodes, kCaptureClkColor, kCaptureClkColor);
}

void collectTimingStageShapes(const std::vector<ChipletNode>& chiplets,
                              const TimingPathSummary& path,
                              const std::string& pin_name,
                              const Color& color,
                              std::vector<ColoredRect>& rects,
                              std::vector<FlightLine>& lines)
{
  auto [iterm, bterm, node] = resolvePin(chiplets, pin_name);
  odb::dbNet* net = getNetFromPin(iterm, bterm);
  if (net == nullptr) {
    return;
  }

  // The stage is the pin's hop to its neighbor on the same net: the sink it
  // drives, or the driver it is driven by.  An unrouted net draws that hop as
  // a flight line, which needs both ends.
  odb::dbITerm* drv_iterm = iterm;
  odb::dbBTerm* drv_bterm = bterm;
  odb::dbITerm* snk_iterm = nullptr;
  odb::dbBTerm* snk_bterm = nullptr;
  auto find_pair = [&](const std::vector<TimingNode>& nodes) {
    for (size_t i = 0; i < nodes.size(); i++) {
      if (nodes[i].pin_name != pin_name) {
        continue;
      }
      if (i + 1 < nodes.size()) {
        auto [n_iterm, n_bterm, n_node]
            = resolvePin(chiplets, nodes[i + 1].pin_name);
        if (getNetFromPin(n_iterm, n_bterm) == net) {
          snk_iterm = n_iterm;
          snk_bterm = n_bterm;
          return true;
        }
      }
      if (i > 0) {
        auto [p_iterm, p_bterm, p_node]
            = resolvePin(chiplets, nodes[i - 1].pin_name);
        if (getNetFromPin(p_iterm, p_bterm) == net) {
          drv_iterm = p_iterm;
          drv_bterm = p_bterm;
          snk_iterm = iterm;
          snk_bterm = bterm;
          return true;
        }
      }
      // A pin appears at most once in a node list.
      return false;
    }
    return false;
  };
  if (!find_pair(path.data_nodes)) {
    find_pair(path.capture_nodes);
  }

  collectNetShapes(net,
                   drv_iterm,
                   drv_bterm,
                   snk_iterm,
                   snk_bterm,
                   color,
                   rects,
                   lines,
                   node->world_xfm);
}

namespace {

// Build the layer_hierarchy JSON by walking the ChipletNode tree produced
// by collectChipletsRec.  Reading identity (name, path) straight from
// ChipletNode keeps layer_hierarchy.path byte-identical to the parallel
// chipletData[*].path the frontend uses to key visibleChiplets — they
// share a single source of truth.
boost::json::object buildLayerHierarchy(
    const ChipletNode& node,
    const std::unordered_map<std::string, std::vector<const ChipletNode*>>&
        children_by_parent,
    const TileGenerator& gen)
{
  boost::json::object json_node;
  json_node["name"] = node.name;
  json_node["type"] = (node.inst == nullptr) ? "block" : "instance";
  json_node["path"] = node.path;
  // Face-down: the frontend paints this node's subtree back-to-front so the
  // stack reads the way it physically sits under the viewer.
  json_node["flipped"] = node.isFlipped();

  // Classify tech layers into the same groups the Qt GUI uses
  // (displayControls.cpp): routing/cut layers stay in the main "Layers"
  // group (with backside split into its own category), IMPLANT layers go
  // under "Implant", and every other tech-layer type (MASTERSLICE, OVERLAP,
  // …) goes under "Other".  Unlike the Qt GUI (where "Other" defaults
  // unchecked), the web starts every category visible.
  boost::json::array layers_arr;
  boost::json::array backside_layers_arr;
  boost::json::array implant_layers_arr;
  boost::json::array other_layers_arr;
  if (node.chip) {
    if (odb::dbTech* tech = node.chip->getTech()) {
      const auto& layer_colors = gen.getLayerColorMap(tech);
      for (odb::dbTechLayer* layer : tech->getLayers()) {
        const LayerGroup group = classifyLayer(layer);
        if (group == LayerGroup::kSkip) {
          continue;
        }
        boost::json::object layer_obj;
        layer_obj["name"] = layer->getName();
        Color c{.r = 200, .g = 200, .b = 200, .a = 180};
        auto it = layer_colors.find(layer);
        if (it != layer_colors.end()) {
          c = it->second;
        }
        layer_obj["color"] = boost::json::array{static_cast<int>(c.r),
                                                static_cast<int>(c.g),
                                                static_cast<int>(c.b)};
        switch (group) {
          case LayerGroup::kRouting:
            if (layer->isBackside()) {
              backside_layers_arr.emplace_back(std::move(layer_obj));
            } else {
              layers_arr.emplace_back(std::move(layer_obj));
            }
            break;
          case LayerGroup::kImplant:
            implant_layers_arr.emplace_back(std::move(layer_obj));
            break;
          case LayerGroup::kOther:
            other_layers_arr.emplace_back(std::move(layer_obj));
            break;
          case LayerGroup::kSkip:
            break;  // guarded above; kept for -Wswitch exhaustiveness
        }
      }
    }
  }
  json_node["layers"] = std::move(layers_arr);

  boost::json::array instances_arr;
  if (auto it = children_by_parent.find(node.path);
      it != children_by_parent.end()) {
    for (const ChipletNode* child : it->second) {
      instances_arr.emplace_back(
          buildLayerHierarchy(*child, children_by_parent, gen));
    }
  }
  // Emit category folders, mirroring the Backside node.  Each is a pure UI
  // grouping (no chiplet path) and is only added when it has layers.  A
  // category inherits its owning chiplet's `flipped`, the same way it
  // inherits ownerPath in the frontend: it holds that chiplet's layers, so
  // it has to be ordered with them.
  auto emit_category = [&instances_arr, flipped = node.isFlipped()](
                           const char* name, boost::json::array&& cat_layers) {
    if (cat_layers.empty()) {
      return;
    }
    boost::json::object cat_node;
    cat_node["name"] = name;
    cat_node["type"] = "category";
    cat_node["flipped"] = flipped;
    cat_node["layers"] = std::move(cat_layers);
    cat_node["instances"] = boost::json::array{};
    instances_arr.emplace_back(std::move(cat_node));
  };
  emit_category("Backside", std::move(backside_layers_arr));
  emit_category("Implant", std::move(implant_layers_arr));
  emit_category("Other", std::move(other_layers_arr));
  json_node["instances"] = std::move(instances_arr);

  return json_node;
}

}  // namespace

boost::json::object serializeTechResponse(const TileGenerator& gen)
{
  boost::json::object out;

  boost::json::array layers;
  for (const auto& name : gen.getLayers()) {
    layers.emplace_back(name);
  }
  out["layers"] = std::move(layers);

  // Flat layer_colors array aligned with out["layers"].  In multi-tech
  // (3DBlox) designs gen.getTech() is nullptr; resolve each name in the
  // first tech that defines it, mirroring how the world overlay above
  // looks up its color.  The main frontend prefers layer_hierarchy.color,
  // but this fallback keeps clients that consume the flat array correct.
  boost::json::array layer_color_arr;
  for (const auto& name : gen.getLayers()) {
    Color c{.r = 200, .g = 200, .b = 200, .a = 180};
    for (odb::dbTech* t : gen.getDb()->getTechs()) {
      odb::dbTechLayer* layer = t->findLayer(name.c_str());
      if (!layer) {
        continue;
      }
      const auto& cmap = gen.getLayerColorMap(t);
      auto it = cmap.find(layer);
      if (it != cmap.end()) {
        c = it->second;
      }
      break;
    }
    layer_color_arr.emplace_back(boost::json::array{
        static_cast<int>(c.r), static_cast<int>(c.g), static_cast<int>(c.b)});
  }
  out["layer_colors"] = std::move(layer_color_arr);

  // The 16 highlight-group colors, straight from the Qt GUI's palette so
  // the client swatches can never drift from what the overlay renders.
  boost::json::array highlight_colors;
  for (const auto& c : web::Painter::kHighlightColors) {
    highlight_colors.emplace_back(boost::json::array{c.r, c.g, c.b, c.a});
  }
  out["highlight_colors"] = std::move(highlight_colors);

  boost::json::array sites;
  for (const auto& name : gen.getSites()) {
    sites.emplace_back(name);
  }
  out["sites"] = std::move(sites);

  out["has_liberty"] = gen.hasSta();
  // The self-painting overlays this design can draw, from which the client
  // builds its panes: name, pane order and when each shows.
  const auto groups_json = [](const auto& groups) {
    boost::json::array arr;
    for (const auto& group : groups) {
      boost::json::array keys;
      for (const char* key : group) {
        keys.emplace_back(key);
      }
      arr.emplace_back(std::move(keys));
    }
    return arr;
  };
  boost::json::array overlays;
  for (const TileGenerator::PseudoLayerDef& def :
       TileGenerator::pseudoLayerDefs()) {
    if (def.present && !(gen.*def.present)()) {
      continue;
    }
    overlays.emplace_back(
        boost::json::object{{"name", def.name},
                            {"z_index", def.z_index},
                            {"shown_by", groups_json(def.shown_by)},
                            {"layers_by", groups_json(def.layers_by)}});
  }
  out["overlays"] = std::move(overlays);
  // For 3DBlox designs the top dbChip is HIER and has no dbBlock; the
  // chiplet list below is still emitted so the frontend can group layers
  // by chiplet.
  if (gen.getBlock()) {
    out["dbu_per_micron"] = gen.getBlock()->getDbUnitsPerMicron();
    out["block_name"] = gen.getBlock()->getName();
  } else {
    // HIER roots have no block, but their geometry uses database units.
    const auto dbu_per_micron = gen.getDb()->getDbuPerMicron();
    if (dbu_per_micron > 0) {
      out["dbu_per_micron"] = dbu_per_micron;
    }
    odb::dbChip* top_chip = gen.getChip();
    out["block_name"] = top_chip ? top_chip->getName() : "";
  }

  // Walk the ChipletNode vector once, accumulating both the hierarchical
  // index (children_by_parent) that buildLayerHierarchy consumes and the
  // flat array the frontend exposes as `chiplets`.  Both outputs read
  // identity (name, path) straight from collectChipletsRec, so
  // layer_hierarchy.path stays byte-identical to chiplets[*].path.
  std::unordered_map<std::string, std::vector<const ChipletNode*>>
      children_by_parent;
  const ChipletNode* root_node = nullptr;
  boost::json::array chiplets;
  for (const ChipletNode& n : gen.chiplets()) {
    if (n.parent_path.empty()) {
      root_node = &n;
    } else {
      children_by_parent[n.parent_path].push_back(&n);
    }

    boost::json::object entry;
    entry["path"] = n.path;
    entry["name"] = n.name;
    entry["depth"] = n.depth;
    if (n.parent_path.empty()) {
      entry["parent"] = nullptr;
    } else {
      entry["parent"] = n.parent_path;
    }
    if (n.chip && n.chip->getBlock()) {
      entry["master"] = n.chip->getBlock()->getName();
    } else {
      entry["master"] = "";
    }
    if (n.block) {
      odb::Rect b = n.block->getBBox()->getBox();
      boost::json::array local_bbox{b.xMin(), b.yMin(), b.xMax(), b.yMax()};
      entry["bbox_dbu_local"] = std::move(local_bbox);
      odb::Rect bw = b;
      n.world_xfm.apply(bw);
      boost::json::array world_bbox{bw.xMin(), bw.yMin(), bw.xMax(), bw.yMax()};
      entry["bbox_dbu_world"] = std::move(world_bbox);
    }
    const odb::Point off = n.world_xfm.getOffset();
    entry["world_origin_dbu"] = boost::json::array{off.x(), off.y()};
    entry["orient"] = n.orientString();
    entry["mirror_z"] = n.isFlipped();
    chiplets.emplace_back(std::move(entry));
  }
  if (root_node) {
    out["layer_hierarchy"]
        = buildLayerHierarchy(*root_node, children_by_parent, gen);
  }
  out["chiplets"] = std::move(chiplets);
  return out;
}

boost::json::array boundsArray(const odb::Rect& r)
{
  return boost::json::array{boost::json::array{r.yMin(), r.xMin()},
                            boost::json::array{r.yMax(), r.xMax()}};
}

boost::json::object serializeBoundsResponse(const TileGenerator& gen,
                                            bool shapes_ready)
{
  boost::json::object out;
  out["bounds"] = boundsArray(gen.getBounds());
  // The zoom-to-fit rect, which is the georeference rect WITHOUT the pin-label
  // margin.  Sent alongside rather than instead: the client needs both, one to
  // place tiles and one to frame the design.
  out["fit_bounds"] = boundsArray(gen.getFitBounds());
  out["shapes_ready"] = shapes_ready;
  out["pin_max_size"] = gen.getPinMaxSize();
  return out;
}

boost::json::object serializeLayerExtentsResponse(const TileGenerator& gen)
{
  const std::shared_ptr<const TileGenerator::LayerExtents> extents
      = gen.layerExtents();
  const odb::Rect& bounds = extents->bounds;
  const double side = bounds.maxDXDY();
  boost::json::object out;
  out["supported"] = extents->supported && side > 0;
  if (!out["supported"].as_bool()) {
    return out;
  }
  // Expressed on the tile grid rather than in DBU: [x0, y0, x1, y1] as
  // fractions of the zoom-0 tile, y running down as in the client's tile
  // coordinates.  Tile (z, x, y) then covers [x, x+1] x [y, y+1] / 2^z, so the
  // client tests it without knowing the design bounds.
  auto on_grid = [&](const odb::Rect& r) {
    return boost::json::array{(r.xMin() - bounds.xMin()) / side,
                              1.0 - (r.yMax() - bounds.yMin()) / side,
                              (r.xMax() - bounds.xMin()) / side,
                              1.0 - (r.yMin() - bounds.yMin()) / side};
  };
  // `layers` holds each layer's ungated extent (null: none); `gated` holds,
  // per visibility flag, the extents of the layers that source reaches.
  using Extent = TileGenerator::LayerExtents::Extent;
  // Fills `json`'s "layers" and "gated" from one set of layer extents.
  auto add_layers = [&](const std::map<std::string, Extent>& extent_by_layer,
                        boost::json::object& json) {
    boost::json::object layers;
    boost::json::object gated;
    for (const auto& [flag, member] : kGatedExtents) {
      gated[flag] = boost::json::object{};
    }
    for (const auto& [name, extent] : extent_by_layer) {
      if (extent.shapes) {
        layers[name] = on_grid(*extent.shapes);
      } else {
        layers[name] = nullptr;
      }
      for (const auto& [flag, member] : kGatedExtents) {
        if (const std::optional<odb::Rect>& r = extent.*member) {
          gated[flag].as_object()[name] = on_grid(*r);
        }
      }
    }
    json["gated"] = std::move(gated);
    json["layers"] = std::move(layers);
  };
  add_layers(extents->layers, out);
  // Multi-die: each die's own layers and the edges of its outline.
  if (!extents->chiplets.empty()) {
    boost::json::object chiplets;
    for (const auto& [path, die] : extents->chiplets) {
      boost::json::object entry;
      boost::json::array outline;
      for (const odb::Rect& edge : die.outline) {
        outline.emplace_back(on_grid(edge));
      }
      entry["outline"] = std::move(outline);
      add_layers(die.layers, entry);
      chiplets[path] = std::move(entry);
    }
    out["chiplets"] = std::move(chiplets);
  }
  // Layers whose content needs a large enough feature on screen: for each
  // size, as a fraction of the zoom-0 tile, where the features at least that
  // large are.
  if (extents->inst_labels) {
    boost::json::array by_size;
    for (const auto& [k, r] : extents->inst_labels->by_size) {
      by_size.emplace_back(boost::json::array{
          std::ldexp(1.0, k) / side,
          r ? boost::json::value(on_grid(*r)) : boost::json::value(nullptr)});
    }
    out["sized"] = boost::json::object{
        {kInstLabelsLayer,
         boost::json::object{{"min_css_px", extents->inst_labels->min_css_px},
                             {"by_size", std::move(by_size)}}}};
  }
  return out;
}

}  // namespace web

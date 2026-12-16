// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <unistd.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "boost/json/parse.hpp"
#include "boost/json/serialize.hpp"
#include "boost/json/value.hpp"
#include "gtest/gtest.h"
#include "hierarchy_report.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "report_html.h"
#include "tile_generator.h"
#include "timing_report.h"
#include "tst/nangate45_fixture.h"
#include "web/web.h"
#include "web_assets.h"

namespace web {
namespace {

// ─── Fixture ────────────────────────────────────────────────────────────────

class SaveReportTest : public tst::Nangate45Fixture
{
 protected:
  void SetUp() override
  {
    block_->setDieArea(odb::Rect(0, 0, 20000, 20000));
    // Place several instances to ensure non-empty tiles.
    for (int i = 0; i < 10; ++i) {
      placeInst("BUF_X16",
                ("buf" + std::to_string(i)).c_str(),
                2000 + i * 1500,
                2000 + i * 1500);
    }
  }

  void TearDown() override
  {
    for (const auto& path : output_files_) {
      std::filesystem::remove(path);
    }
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

  std::string tempHtml(const std::string& label)
  {
    std::string path
        = std::filesystem::temp_directory_path()
          / ("web_test_" + label + "_" + std::to_string(::getpid()) + ".html");
    output_files_.push_back(path);
    return path;
  }

  static std::string readFile(const std::string& path)
  {
    std::ifstream f(path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
  }

  // Generate a report (no STA — timing sections will be empty but valid).
  void generateReport(const std::string& path,
                      int max_setup = 0,
                      int max_hold = 0)
  {
    WebServer server(getDb(),
                     /*sta=*/nullptr,
                     getLogger(),
                     /*interp=*/nullptr);
    server.saveReport(path, max_setup, max_hold);
  }

  // Count occurrences of a substring in a string.
  static int countOccurrences(const std::string& haystack,
                              const std::string& needle)
  {
    int count = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
      ++count;
      pos += needle.size();
    }
    return count;
  }

  // Check if a string contains a substring.
  static bool contains(const std::string& haystack, const std::string& needle)
  {
    return haystack.find(needle) != std::string::npos;
  }

  // The licence comment's [begin, end) in a report, delimiters included; both
  // npos when there is none.
  static std::pair<size_t, size_t> licenceComment(const std::string& html)
  {
    const size_t begin = html.find("<!--");
    const size_t end = html.find("-->", begin);
    if (end == std::string::npos) {
      return {std::string::npos, std::string::npos};
    }
    return {begin, end + 3};
  }

  // The bundle's inline module, or "" when the report has none.
  static std::string moduleScript(const std::string& html)
  {
    const std::string open = "<script type=\"module\">";
    const size_t begin = html.find(open);
    if (begin == std::string::npos) {
      return {};
    }
    const size_t end = html.find("</script>", begin);
    if (end == std::string::npos) {
      return {};
    }
    return html.substr(begin + open.size(), end - begin - open.size());
  }

  std::vector<std::string> output_files_;
};

// ─── HTML Structure ─────────────────────────────────────────────────────────

TEST_F(SaveReportTest, GeneratesFile)
{
  const std::string path = tempHtml("generates");
  generateReport(path);
  ASSERT_TRUE(std::filesystem::exists(path));
  EXPECT_GT(std::filesystem::file_size(path), 0u);
}

TEST_F(SaveReportTest, ContainsRequiredHTMLElements)
{
  const std::string path = tempHtml("html_elements");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "<html>"));
  EXPECT_TRUE(contains(html, "<head>"));
  EXPECT_TRUE(contains(html, "<body>"));
  EXPECT_TRUE(contains(html, "</html>"));
  EXPECT_TRUE(contains(html, "id=\"gl-container\""));
  EXPECT_TRUE(contains(html, "id=\"menu-bar\""));
  EXPECT_TRUE(contains(html, "id=\"loading-overlay\""));
  // The golden-layout themes theme.js switches between, by id.
  EXPECT_TRUE(contains(html, "id=\"gl-theme-dark\""));
  EXPECT_TRUE(contains(html, "id=\"gl-theme-light\""));
  // leaflet's stylesheet, bundled into the report's own <style> block.
  EXPECT_TRUE(contains(html, ".leaflet-pane"));
}

// The report copies the served page's stylesheets, so the two cascades cannot
// drift apart.
TEST_F(SaveReportTest, UsesTheServedPagesStylesheets)
{
  const std::string path = tempHtml("page_styles");
  generateReport(path);
  const std::string html = readFile(path);

  const EmbeddedAsset* page = findEmbeddedAsset("/index.html");
  ASSERT_NE(page, nullptr);
  const std::string head = reportHead(assetText(*page));
  ASSERT_TRUE(contains(head, "<style id=\"gl-theme-dark\">"));
  EXPECT_TRUE(contains(html, head));
  // golden-layout's base sheet, which the viewer needs as much as leaflet's.
  EXPECT_TRUE(contains(html, ".lm_root"));
}

TEST_F(SaveReportTest, ContainsStaticCache)
{
  const std::string path = tempHtml("static_cache");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "window.__STATIC_CACHE__"));
}

// Inline as a module: golden-layout will not lay out a page still being parsed,
// and a classic <script> would run mid-parse and leave the report blank.
TEST_F(SaveReportTest, ContainsInlinedJS)
{
  const std::string path = tempHtml("inlined_js");
  generateReport(path);
  const std::string script = moduleScript(readFile(path));

  // Minifying renames identifiers but keeps strings and property names: the
  // cone-sync channel, the static cache lookup and two widgets' names.
  for (const char* marker :
       {"openroad-cone-sync", "fromCache", "TimingWidget", "ChartsWidget"}) {
    EXPECT_TRUE(contains(script, marker)) << marker;
  }
}

// The report carries the libraries' licences in a comment after the charset,
// which a browser only looks for in the first 1024 bytes.
TEST_F(SaveReportTest, CarriesTheThirdPartyLicenses)
{
  const std::string path = tempHtml("licenses");
  generateReport(path);
  const std::string html = readFile(path);

  const size_t charset = html.find("<meta charset=\"utf-8\">");
  ASSERT_NE(charset, std::string::npos);
  EXPECT_LT(charset, 1024u);
  const auto [begin, end] = licenceComment(html);
  ASSERT_NE(begin, std::string::npos);
  EXPECT_LT(charset, begin);
  const std::string comment = html.substr(begin, end - begin);
  for (const char* package :
       {"elkjs", "golden-layout", "leaflet", "netlistsvg", "three"}) {
    EXPECT_TRUE(contains(comment, package)) << package;
  }
  EXPECT_TRUE(contains(comment, "Eclipse Public License"));
}

// A saved report opens with no server and no network; bundle_test scans its
// script, and this checks what saveReport writes around it.
TEST_F(SaveReportTest, IsSelfContained)
{
  const std::string path = tempHtml("self_contained");
  generateReport(path);
  const std::string html = readFile(path);

  for (const char* cdn : {
           "unpkg.com",
           "cdn.jsdelivr.net",
           "esm.sh",
           "nturley.github.io",
           "neilturley.dev",
       }) {
    EXPECT_FALSE(contains(html, cdn)) << cdn;
  }
  EXPECT_FALSE(contains(html, "<script src="));
  EXPECT_FALSE(contains(html, "<link "));
  EXPECT_FALSE(contains(html, "@import"));
}

// The schematic and 3D panels need a live server, so the report bundle leaves
// their libraries out (see entry-report.js).
TEST_F(SaveReportTest, LeavesTheLivePanelsLibrariesOut)
{
  const std::string path = tempHtml("no_live_panels");
  generateReport(path);
  // The script alone: the licence comment names these libraries too.
  const std::string script = moduleScript(readFile(path));
  ASSERT_FALSE(script.empty());

  // Markers from the libraries themselves; the widgets' own code stays in.
  EXPECT_FALSE(contains(script, "org.eclipse.elk"));
  EXPECT_FALSE(contains(script, "onml"));
  EXPECT_FALSE(contains(script, "__THREE__"));
  EXPECT_FALSE(contains(script, "Three.js Authors"));
}

// Nothing inside a <script> the report writes may end it early.
TEST_F(SaveReportTest, ScriptsAreBalanced)
{
  const std::string path = tempHtml("balanced_scripts");
  generateReport(path);
  std::string html = readFile(path);
  // The licence comment quotes text, not markup.
  const auto [begin, end] = licenceComment(html);
  ASSERT_NE(begin, std::string::npos);
  html.erase(begin, end - begin);

  // The static cache and the report bundle.
  EXPECT_GE(countOccurrences(html, "<script"), 2);
  EXPECT_EQ(countOccurrences(html, "<script"),
            countOccurrences(html, "</script>"));
}

// ─── Report HTML Helpers ────────────────────────────────────────────────────

// What a saved report copies is exactly the marked block of the page.
TEST(ReportHtml, ReportHeadIsTheMarkedBlock)
{
  const std::string html
      = "<head><title>t</title><!-- saved-report:begin --><style>a{}</style>"
        "<!-- saved-report:end --><link rel=\"icon\" href=\"i.png\"></head>";
  EXPECT_EQ(reportHead(html), "<style>a{}</style>");
}

TEST(ReportHtml, ReportHeadNeedsBothMarkers)
{
  EXPECT_EQ(reportHead("<style>a{}</style></head>"), "");
  EXPECT_EQ(reportHead("<!-- saved-report:begin --><style></style>"), "");
  EXPECT_EQ(reportHead("<!-- saved-report:end --><!-- saved-report:begin -->"),
            "");
}

TEST(ReportHtml, ScriptSafeJsonEscapesEveryLessThan)
{
  const std::string json = R"({"name":"</script><!--x"})";
  const std::string safe = scriptSafeJson(json);
  EXPECT_EQ(safe, "{\"name\":\"\\u003c/script>\\u003c!--x\"}");
  EXPECT_EQ(boost::json::parse(safe), boost::json::parse(json));
}

TEST(ReportHtml, HtmlCommentSafeSplitsTheDelimiters)
{
  EXPECT_EQ(htmlCommentSafe("a-->b<!--c--!>d"), "a-- >b<! --c--! >d");
}

// ─── Cache JSON Responses ───────────────────────────────────────────────────

TEST_F(SaveReportTest, CachesValidTechResponse)
{
  const std::string path = tempHtml("tech");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "\"tech\":"));
  EXPECT_TRUE(contains(html, "\"layers\":"));
  EXPECT_TRUE(contains(html, "\"has_liberty\":"));
  EXPECT_TRUE(contains(html, "\"dbu_per_micron\":"));
}

TEST_F(SaveReportTest, CachesValidBoundsResponse)
{
  const std::string path = tempHtml("bounds");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "\"bounds\":"));
  EXPECT_TRUE(contains(html, "\"shapes_ready\":true"));
  EXPECT_TRUE(contains(html, "\"pin_max_size\":"));
}

TEST_F(SaveReportTest, CachesTimingReportJSON)
{
  const std::string path = tempHtml("timing");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "\"timing_report:setup\":"));
  EXPECT_TRUE(contains(html, "\"timing_report:hold\":"));
  // Both should have paths arrays (even if empty without STA).
  EXPECT_GE(countOccurrences(html, "\"paths\":"), 2);
}

TEST_F(SaveReportTest, CachesSlackHistogramJSON)
{
  const std::string path = tempHtml("histogram");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "\"slack_histogram:setup\":"));
  EXPECT_TRUE(contains(html, "\"slack_histogram:hold\":"));
}

TEST_F(SaveReportTest, CachesChartFiltersJSON)
{
  const std::string path = tempHtml("filters");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "\"chart_filters\":"));
  EXPECT_TRUE(contains(html, "\"path_groups\":"));
  EXPECT_TRUE(contains(html, "\"clocks\":"));
}

TEST_F(SaveReportTest, CachesHeatmapsEmpty)
{
  const std::string path = tempHtml("heatmaps");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "\"heatmaps\":"));
  // Should be an empty stub.
  EXPECT_TRUE(contains(html, "\"heatmaps\":[]"));
}

// ─── Tile Cache ─────────────────────────────────────────────────────────────

TEST_F(SaveReportTest, CachesTilesAtCorrectZoom)
{
  const std::string path = tempHtml("tile_zoom");
  generateReport(path);
  const std::string html = readFile(path);

  // Tiles should be at zoom 1 (the hardcoded default).
  EXPECT_TRUE(contains(html, "zoom: 1"));
  // At least some tile with /1/ zoom level should exist.
  EXPECT_TRUE(contains(html, "/1/"));
}

TEST_F(SaveReportTest, CachesTiles)
{
  const std::string path = tempHtml("tiles");
  generateReport(path);
  const std::string html = readFile(path);

  // At least some tiles should be cached.
  EXPECT_TRUE(contains(html, "tiles: {"));
  // At least one tile key with zoom 1 should exist.
  EXPECT_TRUE(contains(html, "/1/")) << "No tiles at zoom 1 found";
}

TEST_F(SaveReportTest, TilesAreValidBase64)
{
  const std::string path = tempHtml("tile_base64");
  generateReport(path);
  const std::string html = readFile(path);

  // Find any tile value: "layer/1/x/y":"base64..."
  const std::string marker = "/1/";
  auto pos = html.find(marker);
  ASSERT_NE(pos, std::string::npos) << "No tile entry found";
  // Skip to the value after the key.
  pos = html.find("\":\"", pos);
  ASSERT_NE(pos, std::string::npos);
  pos += 3;  // skip ":"
  // Check the base64 prefix: iVBOR is the b64 encoding of \x89PNG\r\n.
  EXPECT_EQ(html.substr(pos, 4), "iVBO") << "Tile doesn't look like base64 PNG";
}

// ─── Overlays ───────────────────────────────────────────────────────────────

TEST_F(SaveReportTest, OverlayArraysPresent)
{
  const std::string path = tempHtml("overlays");
  generateReport(path);
  const std::string html = readFile(path);

  EXPECT_TRUE(contains(html, "setup: ["));
  EXPECT_TRUE(contains(html, "hold: ["));
}

// ─── Shared Serialization ───────────────────────────────────────────────────

TEST_F(SaveReportTest, SerializeTimingPathsRoundTrip)
{
  TimingPathSummary p;
  p.start_clk = "clk1";
  p.end_clk = "clk2";
  p.slack = -0.5f;
  p.arrival = 1.0f;
  p.required = 1.5f;
  p.skew = 0.1f;
  p.path_delay = 0.9f;
  p.logic_depth = 3;
  p.fanout = 5;
  p.start_pin = "a/Z";
  p.end_pin = "b/D";

  TimingNode node;
  node.pin_name = "a/Z";
  node.fanout = 2;
  node.is_rising = true;
  node.is_clock = false;
  node.time = 0.5f;
  node.delay = 0.1f;
  node.slew = 0.02f;
  node.load = 0.01f;
  p.data_nodes.push_back(std::move(node));

  std::vector<TimingPathSummary> paths = {std::move(p)};
  const std::string json = boost::json::serialize(serializeTimingPaths(paths));

  EXPECT_TRUE(contains(json, "\"clk1\""));
  EXPECT_TRUE(contains(json, "\"clk2\""));
  EXPECT_TRUE(contains(json, "\"a/Z\""));
  EXPECT_TRUE(contains(json, "\"paths\":"));
  EXPECT_TRUE(contains(json, "\"data_nodes\":"));
  EXPECT_TRUE(contains(json, "\"capture_nodes\":"));
}

TEST_F(SaveReportTest, SerializeSlackHistogramRoundTrip)
{
  SlackHistogramResult h;
  h.bins.push_back(
      {.lower = -1.0f, .upper = 0.0f, .count = 10, .is_negative = true});
  h.bins.push_back(
      {.lower = 0.0f, .upper = 1.0f, .count = 20, .is_negative = false});
  h.unconstrained_count = 5;
  h.total_endpoints = 35;
  h.time_unit = "ns";
  h.clocks.push_back({.name = "core_clock", .period = 0.473f});

  const std::string json = boost::json::serialize(serializeSlackHistogram(h));

  EXPECT_TRUE(contains(json, "\"clocks\":"));
  EXPECT_TRUE(contains(json, "\"core_clock\""));
  EXPECT_TRUE(contains(json, "\"bins\":"));
  EXPECT_TRUE(contains(json, "\"unconstrained_count\":5"));
  EXPECT_TRUE(contains(json, "\"total_endpoints\":35"));
  EXPECT_TRUE(contains(json, "\"time_unit\":\"ns\""));
}

TEST_F(SaveReportTest, SerializeChartFiltersRoundTrip)
{
  ChartFilters f;
  f.path_groups.emplace_back("default");
  f.clocks.emplace_back("clk");

  const std::string json = boost::json::serialize(serializeChartFilters(f));

  EXPECT_TRUE(contains(json, "\"path_groups\":"));
  EXPECT_TRUE(contains(json, "\"default\""));
  EXPECT_TRUE(contains(json, "\"clocks\":"));
  EXPECT_TRUE(contains(json, "\"clk\""));
}

TEST_F(SaveReportTest, SerializeTechResponse)
{
  TileGenerator gen(getDb(), /*sta=*/nullptr, getLogger());
  const std::string json = boost::json::serialize(serializeTechResponse(gen));

  EXPECT_TRUE(contains(json, "\"layers\":"));
  EXPECT_TRUE(contains(json, "\"sites\":"));
  EXPECT_TRUE(contains(json, "\"has_liberty\":"));
  EXPECT_TRUE(contains(json, "\"dbu_per_micron\":"));
}

// Non-routing tech layers (Nangate45's MASTERSLICE poly/active and OVERLAP)
// are grouped into an "Other" category node in the layer hierarchy, mirroring
// the Qt GUI's displayControls grouping.
TEST_F(SaveReportTest, SerializeTechResponseGroupsOtherLayers)
{
  TileGenerator gen(getDb(), /*sta=*/nullptr, getLogger());
  const std::string json = boost::json::serialize(serializeTechResponse(gen));

  EXPECT_TRUE(contains(json, "\"layer_hierarchy\":"));
  EXPECT_TRUE(contains(json, "\"type\":\"category\""));
  EXPECT_TRUE(contains(json, "\"name\":\"Other\""));
}

TEST_F(SaveReportTest, SerializeBoundsShapesReady)
{
  TileGenerator gen(getDb(), /*sta=*/nullptr, getLogger());

  const std::string json_true
      = boost::json::serialize(serializeBoundsResponse(gen, true));
  EXPECT_TRUE(contains(json_true, "\"shapes_ready\":true"));

  const std::string json_false
      = boost::json::serialize(serializeBoundsResponse(gen, false));
  EXPECT_TRUE(contains(json_false, "\"shapes_ready\":false"));
}

// ─── Edge Cases ─────────────────────────────────────────────────────────────

TEST_F(SaveReportTest, ZeroPathsReport)
{
  const std::string path = tempHtml("zero_paths");
  generateReport(path, 0, 0);
  const std::string html = readFile(path);

  ASSERT_TRUE(std::filesystem::exists(path));
  EXPECT_TRUE(contains(html, "\"paths\":[]"));
}

// A 3DBlox top chip owns no dbBlock, so the report's fanout histogram has to
// pool the chiplets' nets rather than report on a single block.
TEST_F(SaveReportTest, FanoutHistogramPoolsEveryBlock)
{
  odb::dbNet::create(block_, "n1");
  odb::dbNet::create(block_, "n2");

  odb::dbChip* other
      = odb::dbChip::create(getDb(), getDb()->getTech(), "other");
  odb::dbBlock* other_block = odb::dbBlock::create(other, "other_top");
  odb::dbNet::create(other_block, "m1");

  const FanoutHistogramResult first = computeFanoutHistogram({block_});
  const FanoutHistogramResult second = computeFanoutHistogram({other_block});
  ASSERT_GT(first.total_nets, 0);
  ASSERT_GT(second.total_nets, 0);

  const FanoutHistogramResult pooled
      = computeFanoutHistogram({block_, other_block});
  EXPECT_EQ(pooled.total_nets, first.total_nets + second.total_nets);

  // Null entries are skipped, not counted as an empty block.
  const FanoutHistogramResult with_null
      = computeFanoutHistogram({block_, nullptr});
  EXPECT_EQ(with_null.total_nets, first.total_nets);
}

// ─── Effective owner colors ─────────────────────────────────────────────────
//
// The rule the saved report and the viewer must agree on: a collapsed node
// paints its whole subtree, and where collapsed nodes nest the highest one
// wins.  The viewer's copy lives in color-tree.js.

constexpr Color kRed{.r = 255, .g = 0, .b = 0, .a = 255};
constexpr Color kGreen{.r = 0, .g = 255, .b = 0, .a = 255};
constexpr Color kBlue{.r = 0, .g = 0, .b = 255, .a = 255};

bool sameColor(const Color& a, const Color& b)
{
  return a.r == b.r && a.g == b.g && a.b == b.b;
}

TEST(OwnerColors, NothingCollapsedKeepsOwnColors)
{
  // A ── B ── C, all expanded.
  const std::vector<OwnerColorNode> nodes = {
      {
          .parent = -1,
          .odb_id = 10,
          .color = kRed,
          .collapsed = false,
          .has_color = true,
      },
      {
          .parent = 0,
          .odb_id = 11,
          .color = kGreen,
          .collapsed = false,
          .has_color = true,
      },
      {
          .parent = 1,
          .odb_id = 12,
          .color = kBlue,
          .collapsed = false,
          .has_color = true,
      },
  };
  const auto colors = computeEffectiveOwnerColors(nodes);
  EXPECT_TRUE(sameColor(colors.at(10), kRed));
  EXPECT_TRUE(sameColor(colors.at(11), kGreen));
  EXPECT_TRUE(sameColor(colors.at(12), kBlue));
}

TEST(OwnerColors, HighestCollapsedAncestorWinsThroughExpandedNode)
{
  // The case a nearest-ancestor rule gets wrong, and the regression a previous
  // refactor of this helper actually shipped: B is expanded but sits inside a
  // collapsed A, so C must paint A's color, not B's.
  const std::vector<OwnerColorNode> nodes = {
      {
          .parent = -1,
          .odb_id = 10,
          .color = kRed,
          .collapsed = true,
          .has_color = true,
      },
      {
          .parent = 0,
          .odb_id = 11,
          .color = kGreen,
          .collapsed = false,
          .has_color = true,
      },
      {
          .parent = 1,
          .odb_id = 12,
          .color = kBlue,
          .collapsed = false,
          .has_color = true,
      },
  };
  const auto colors = computeEffectiveOwnerColors(nodes);
  EXPECT_TRUE(sameColor(colors.at(11), kRed));
  EXPECT_TRUE(sameColor(colors.at(12), kRed));
}

TEST(OwnerColors, CollapsedNodeWithoutColorDoesNotPaintItsSubtree)
{
  // The Hierarchy panel's structural rows ("Leaf instances", per-type folders)
  // have no color, and must not hand a default-constructed one down.
  const std::vector<OwnerColorNode> nodes = {
      {
          .parent = -1,
          .odb_id = 0,
          .color = Color(),
          .collapsed = true,
          .has_color = false,
      },
      {
          .parent = 0,
          .odb_id = 11,
          .color = kGreen,
          .collapsed = false,
          .has_color = true,
      },
  };
  const auto colors = computeEffectiveOwnerColors(nodes);
  EXPECT_EQ(colors.count(0), 0u);  // no entry for the colorless folder
  EXPECT_TRUE(sameColor(colors.at(11), kGreen));
}

}  // namespace
}  // namespace web

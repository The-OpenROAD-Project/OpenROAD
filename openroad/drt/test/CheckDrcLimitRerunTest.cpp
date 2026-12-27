// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "drt/TritonRoute.h"
#include "gc/StandaloneLimits.h"
#include "gtest/gtest.h"
#include "odb/db.h"
#include "openroad/dst/Distributed.h"
#include "tst/db_fixture.h"
#include "utl/ServiceRegistry.h"

namespace drt {
namespace {

std::string readFile(const std::string& path)
{
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

// check_drc on drc_test.def must give the report of drc_test.drcok whether
// the standalone path packs the routing, leaves part or all of it unpacked, or
// hits a limit at load time or in a tile and reruns the whole check with the
// existing FlexGC check.
class CheckDrcLimitRerunTest : public tst::DbFixture
{
 protected:
  void SetUp() override
  {
    load("_main/openroad/drt/test/Nangate45/Nangate45_tech.lef");
  }

  // Reads drc_test.def with the given technology LEF and the Nangate45
  // cells; golden_ is drc_test.drcok.
  void load(const std::string& tech_lef)
  {
    odb::dbLib* tech_lib = loadTechAndLibLef("ng45", "ng45_tech", tech_lef);
    ASSERT_NE(tech_lib, nullptr);
    odb::dbTech* tech = tech_lib->getTech();
    ASSERT_NE(
        loadLibLef(tech,
                   "ng45_stdcell",
                   "_main/openroad/drt/test/Nangate45/Nangate45_stdcell.lef"),
        nullptr);
    ASSERT_NE(readDef("_main/openroad/drt/test/drc_test.def"), nullptr);
    golden_ = readFile(getFilePath("_main/openroad/drt/test/drc_test.drcok"));
    ASSERT_FALSE(golden_.empty());
  }

  // Runs check_drc on the whole design and returns the report; the
  // statistics of the run are left in stats_. A friend of TritonRoute, so it
  // can pass limits.
  std::string check(const StandaloneLimits& limits, int threads = 1)
  {
    utl::ServiceRegistry registry(getLogger());
    dst::Distributed dist(getLogger());
    TritonRoute router(getDb(), getLogger(), &registry, &dist, nullptr);
    const std::string report = testing::TempDir() + "check_drc_limit_rerun.drc";
    stats_ = router.checkDRCWithLimits(
        report.c_str(), 0, 0, 0, 0, "DRC", threads, limits);
    return readFile(report);
  }

  // Tiles of the last check that checked layer name through the index.
  uint64_t indexedTiles(const std::string& name) const
  {
    const auto it = stats_.indexed_layer_tiles.find(name);
    return it == stats_.indexed_layer_tiles.end() ? 0 : it->second;
  }

  // The cut and routing layers of Nangate45_tech.lef.
  static std::vector<std::string> checkedLayers()
  {
    std::vector<std::string> names;
    for (int i = 1; i <= 10; ++i) {
      names.push_back("metal" + std::to_string(i));
      if (i < 10) {
        names.push_back("via" + std::to_string(i));
      }
    }
    return names;
  }

  static uint64_t total(const CheckDRCStats& stats)
  {
    return stats.packed_primitives + stats.unpacked_primitives;
  }

  std::string golden_;
  CheckDRCStats stats_;
};

namespace {

TEST_F(CheckDrcLimitRerunTest, default_limits)
{
  EXPECT_EQ(check(StandaloneLimits{}), golden_);
  EXPECT_EQ(stats_.rerun_limit, StandaloneLimit::kNone);
  EXPECT_GT(stats_.packed_primitives, 0u);
  // Every cut and routing layer is checked through the index in every
  // tile.
  EXPECT_GT(stats_.tiles, 0u);
  for (const auto& name : checkedLayers()) {
    EXPECT_EQ(indexedTiles(name), stats_.tiles) << name;
  }
}

TEST_F(CheckDrcLimitRerunTest, region_net_shapes_reruns_in_tile)
{
  StandaloneLimits limits;
  limits.region_net_shapes = 1;
  EXPECT_EQ(check(limits), golden_);
  EXPECT_EQ(stats_.rerun_limit, StandaloneLimit::kRegionNetShapes);
}

TEST_F(CheckDrcLimitRerunTest, region_nets_reruns_in_tile)
{
  StandaloneLimits limits;
  limits.region_net_ids = 1;
  EXPECT_EQ(check(limits), golden_);
  EXPECT_EQ(stats_.rerun_limit, StandaloneLimit::kRegionNets);
}

TEST_F(CheckDrcLimitRerunTest, template_shapes_reruns_at_load)
{
  StandaloneLimits limits;
  limits.template_shapes = 1;
  EXPECT_EQ(check(limits), golden_);
  EXPECT_EQ(stats_.rerun_limit, StandaloneLimit::kTemplateShapes);
}

TEST_F(CheckDrcLimitRerunTest, routing_shape_budget_leaves_all_routing_unpacked)
{
  check(StandaloneLimits{});
  const uint64_t routing = total(stats_);
  StandaloneLimits limits;
  limits.routing_shape_bytes = 1;
  EXPECT_EQ(check(limits), golden_);
  EXPECT_EQ(stats_.rerun_limit, StandaloneLimit::kNone);
  EXPECT_EQ(stats_.packed_primitives, 0u);
  EXPECT_EQ(stats_.unpacked_primitives, routing);
}

TEST_F(CheckDrcLimitRerunTest,
       routing_shape_budget_leaves_part_of_routing_unpacked)
{
  check(StandaloneLimits{});
  const uint64_t routing = total(stats_);
  StandaloneLimits limits;
  limits.routing_shape_bytes = stats_.packed_bytes / 2;
  EXPECT_EQ(check(limits), golden_);
  EXPECT_EQ(stats_.rerun_limit, StandaloneLimit::kNone);
  EXPECT_GT(stats_.packed_primitives, 0u);
  EXPECT_GT(stats_.unpacked_primitives, 0u);
  EXPECT_EQ(total(stats_), routing);
}

// Four threads, with part of the routing left unpacked, give the report of
// one thread.
TEST_F(CheckDrcLimitRerunTest, four_threads_with_part_of_routing_unpacked)
{
  check(StandaloneLimits{});
  StandaloneLimits limits;
  limits.routing_shape_bytes = stats_.packed_bytes / 2;
  EXPECT_EQ(check(limits, 4), golden_);
  EXPECT_EQ(stats_.rerun_limit, StandaloneLimit::kNone);
  EXPECT_GT(stats_.packed_primitives, 0u);
  EXPECT_GT(stats_.unpacked_primitives, 0u);
}

// The design above with a spacing table influence rule on metal2. The rule
// is checked from the layer's pins, so metal2 is left to the existing
// FlexGC check in every tile while every other layer is checked through
// the index. The report is the one official OpenROAD gives
// (check_drc_influence.drcok, also compared by check_drc_influence.tcl).
class CheckDrcInfluenceTest : public CheckDrcLimitRerunTest
{
 protected:
  void SetUp() override
  {
    std::string lef = readFile(
        getFilePath("_main/openroad/drt/test/Nangate45/Nangate45_tech.lef"));
    const auto end = lef.find("END metal2\n");
    ASSERT_NE(end, std::string::npos);
    lef.insert(end,
               "  SPACINGTABLE\n    INFLUENCE\n"
               "      WIDTH 0.07 WITHIN 0.15 SPACING 0.1 ;\n");
    const std::string path = testing::TempDir() + "check_drc_influence.lef";
    {
      std::ofstream out(path);
      out << lef;
    }
    load(path);
  }
};

TEST_F(CheckDrcInfluenceTest, metal2_left_to_existing_check)
{
  const std::string report = check(StandaloneLimits{});
  EXPECT_EQ(report,
            readFile(getFilePath(
                "_main/openroad/drt/test/check_drc_influence.drcok")));
  // The rule added markers.
  EXPECT_NE(report, golden_);
  EXPECT_EQ(stats_.rerun_limit, StandaloneLimit::kNone);
  EXPECT_GT(stats_.tiles, 0u);
  for (const auto& name : checkedLayers()) {
    EXPECT_EQ(indexedTiles(name), name == "metal2" ? 0 : stats_.tiles) << name;
  }
}

}  // namespace
}  // namespace drt

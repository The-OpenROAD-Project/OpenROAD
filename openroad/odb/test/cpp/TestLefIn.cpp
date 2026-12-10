// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <algorithm>
#include <fstream>
#include <string>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "odb/lefin.h"
#include "tst/db_fixture.h"
#include "utl/Logger.h"

namespace odb {
namespace {

class LefInRounding : public tst::DbFixture
{
 protected:
  // Writes a tech LEF with a single routing layer M1, whose remaining
  // statements are layer_body, reads it and returns the log output.
  std::string readTech(const int dbu, const std::string& layer_body)
  {
    const std::string path
        = testing::TempDir() + "/"
          + testing::UnitTest::GetInstance()->current_test_info()->name()
          + ".lef";
    std::ofstream lef(path);
    lef << "VERSION 5.8 ;\n"
        << "UNITS\n"
        << "  DATABASE MICRONS " << dbu << " ;\n"
        << "END UNITS\n"
        << "LAYER M1\n"
        << "  TYPE ROUTING ;\n"
        << "  DIRECTION HORIZONTAL ;\n"
        << "  PITCH 0.2 ;\n"
        << layer_body << "END M1\n"
        << "END LIBRARY\n";
    lef.close();

    lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
    logger_.redirectStringBegin();
    tech_ = reader.createTech("tech", path.c_str());
    return logger_.redirectStringEnd();
  }

  dbTechLayer* m1() const { return tech_->findLayer("M1"); }

  dbTech* tech_ = nullptr;
};

TEST_F(LefInRounding, OnGridValuesDoNotWarn)
{
  // 0.0125 is off the 1000 DBU grid as a distance, but exact as an area.
  const std::string log = readTech(1000,
                                   "  WIDTH 0.05 ;\n"
                                   "  SPACING 0.05 ;\n"
                                   "  AREA 0.0125 ;\n");

  EXPECT_EQ(logger_.getWarningCount(), 0);
  EXPECT_EQ(log.find("ODB-1220"), std::string::npos);
  EXPECT_EQ(m1()->getWidth(), 50);
}

TEST_F(LefInRounding, OffGridDistanceSuggestsFinerDbu)
{
  const std::string log = readTech(1000, "  WIDTH 0.0125 ;\n");

  EXPECT_EQ(logger_.getWarningCount(), 1);
  EXPECT_NE(log.find("[WARNING ODB-1220]"), std::string::npos);
  EXPECT_NE(
      log.find("rounded 1 conversions that are not on the 1000 DBU/micron "
               "grid (first: 0.0125 um -> 13 DBU near line"),
      std::string::npos)
      << log;
  EXPECT_NE(log.find("2000 DBU/micron would represent them exactly."),
            std::string::npos)
      << log;
  EXPECT_EQ(m1()->getWidth(), 13);
}

TEST_F(LefInRounding, OffGridAreaSuggestsFinerDbu)
{
  const std::string log = readTech(1000,
                                   "  WIDTH 0.05 ;\n"
                                   "  AREA 0.0021875 ;\n");

  EXPECT_EQ(logger_.getWarningCount(), 1);
  EXPECT_NE(
      log.find("rounded 1 conversions that are not on the 1000 DBU/micron "
               "grid (first: 0.0021875 um^2 -> 2188 DBU^2 near line"),
      std::string::npos)
      << log;
  EXPECT_NE(log.find("2000 DBU/micron would represent them exactly."),
            std::string::npos)
      << log;
}

TEST_F(LefInRounding, HintRepresentsEveryRoundedValue)
{
  // 0.05025 is exact at 4000, 8000 and 20000; 0.0501 at 10000 and 20000.
  // Neither value's own smallest exact grid works for the other.
  const std::string log = readTech(1000,
                                   "  WIDTH 0.05025 ;\n"
                                   "  OFFSET 0.0501 ;\n");

  EXPECT_EQ(logger_.getWarningCount(), 1);
  EXPECT_NE(
      log.find("rounded 2 conversions that are not on the 1000 DBU/micron "
               "grid (first: 0.05025 um -> 50 DBU near line"),
      std::string::npos)
      << log;
  EXPECT_NE(log.find("20000 DBU/micron would represent them exactly."),
            std::string::npos)
      << log;
}

TEST_F(LefInRounding, NoSupportedDbuRepresentsValue)
{
  const std::string log = readTech(1000, "  WIDTH 0.05001 ;\n");

  EXPECT_EQ(logger_.getWarningCount(), 1);
  EXPECT_NE(
      log.find("rounded 1 conversions that are not on the 1000 DBU/micron "
               "grid (first: 0.05001 um -> 50 DBU near line"),
      std::string::npos)
      << log;
  EXPECT_NE(log.find("No supported DBU/micron represents them exactly."),
            std::string::npos)
      << log;
}

TEST_F(LefInRounding, FreePdk45HasNoWarnings)
{
  const std::string path = getFilePath("_main/test/Nangate45/Nangate45.lef");
  lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
  logger_.redirectStringBegin();
  dbLib* lib = reader.createTechAndLib("ng45", "ng45", path.c_str());
  const std::string log = logger_.redirectStringEnd();

  ASSERT_NE(lib, nullptr);
  EXPECT_EQ(logger_.getWarningCount(), 0);
  EXPECT_EQ(log.find("WARNING"), std::string::npos);
}

TEST_F(LefInRounding, Lef58CutEnclosureParallelSetsParallelValid)
{
  const std::string path = testing::TempDir() + "/lef58_enc_parallel.lef";
  std::ofstream lef(path);
  lef << "VERSION 5.8 ;\n"
      << "UNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\n"
      << "PROPERTYDEFINITIONS\n"
      << "  LAYER LEF58_ENCLOSURE STRING ;\n"
      << "END PROPERTYDEFINITIONS\n"
      << "LAYER V1\n  TYPE CUT ;\n  WIDTH 0.05 ;\n"
      << "  PROPERTY LEF58_ENCLOSURE\n"
      << "    \"ENCLOSURE 0.02 0.04 PARALLEL 0.1 WITHIN 0.05 ;\" ;\n"
      << "END V1\nEND LIBRARY\n";
  lef.close();

  lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
  dbTech* tech = reader.createTech("tech", path.c_str());
  ASSERT_NE(tech, nullptr);
  EXPECT_EQ(logger_.getWarningCount(), 0);
  auto rules = tech->findLayer("V1")->getTechLayerCutEnclosureRules();
  ASSERT_EQ(rules.size(), 1);
  EXPECT_TRUE((*rules.begin())->isParallelValid());
}

TEST_F(LefInRounding, ThreeVertexObsPolygonImportedAndDecomposed)
{
  const std::string path = testing::TempDir() + "/three_vertex_obs.lef";
  std::ofstream lef(path);
  lef << "VERSION 5.8 ;\n"
      << "UNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\n"
      << "LAYER met1\n  TYPE ROUTING ;\n  DIRECTION HORIZONTAL ;\n"
      << "  PITCH 0.2 ;\n  WIDTH 0.1 ;\nEND met1\n"
      << "MACRO tri_obs\n"
      << "  CLASS BLOCK ;\n"
      << "  SIZE 10 BY 10 ;\n"
      << "  OBS\n"
      << "    LAYER met1 ;\n"
      << "      POLYGON 2 8 8 2 2 2 ;\n"
      << "  END\n"
      << "END tri_obs\n"
      << "END LIBRARY\n";
  lef.close();

  lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
  dbLib* lib = reader.createTechAndLib("tech", "lib", path.c_str());
  ASSERT_NE(lib, nullptr);

  dbMaster* master = lib->findMaster("tri_obs");
  ASSERT_NE(master, nullptr);
  ASSERT_EQ(master->getPolygonObstructions().size(), 1);
  dbPolygon* poly_obs = *master->getPolygonObstructions().begin();
  // Closed ring has 4 points for 3 vertices.
  EXPECT_EQ(poly_obs->getPolygon().getPoints().size(), 4);
  EXPECT_FALSE(poly_obs->getGeometry().empty());
  EXPECT_FALSE(master->getObstructions().empty());

  dbTechLayer* met1 = lib->getTech()->findLayer("met1");
  // Degenerate polygons (< 3 distinct vertices or zero area) are rejected.
  EXPECT_EQ(dbPolygon::create(master, met1, {Point(0, 0), Point(100, 0)}),
            nullptr);
  EXPECT_EQ(dbPolygon::create(
                master, met1, {Point(0, 0), Point(100, 0), Point(0, 0)}),
            nullptr);
  EXPECT_EQ(dbPolygon::create(
                master, met1, {Point(0, 0), Point(50, 0), Point(100, 0)}),
            nullptr);
}

TEST_F(LefInRounding, ThreeVertexPinAndObsUseInnerAndOuterDecomp)
{
  const std::string path = testing::TempDir() + "/three_vertex_pin_obs.lef";
  std::ofstream lef(path);
  lef << "VERSION 5.8 ;\n"
      << "UNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\n"
      << "LAYER met1\n  TYPE ROUTING ;\n  DIRECTION HORIZONTAL ;\n"
      << "  PITCH 0.28 ;\n  WIDTH 0.14 ;\nEND met1\n"
      << "MACRO tri_pin_obs\n"
      << "  CLASS BLOCK ;\n"
      << "  SIZE 20 BY 10 ;\n"
      << "  PIN P1\n"
      << "    DIRECTION INPUT ;\n"
      << "    USE SIGNAL ;\n"
      << "    PORT\n"
      << "      LAYER met1 ;\n"
      << "        POLYGON 2 8 8 2 2 2 ;\n"
      << "    END\n"
      << "  END P1\n"
      << "  OBS\n"
      << "    LAYER met1 ;\n"
      << "      POLYGON 12 8 18 2 12 2 ;\n"
      << "  END\n"
      << "END tri_pin_obs\n"
      << "END LIBRARY\n";
  lef.close();

  lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
  dbLib* lib = reader.createTechAndLib("tech", "lib", path.c_str());
  ASSERT_NE(lib, nullptr);

  dbMaster* master = lib->findMaster("tri_pin_obs");
  ASSERT_NE(master, nullptr);

  dbMTerm* p1 = master->findMTerm("P1");
  ASSERT_NE(p1, nullptr);
  ASSERT_EQ(p1->getMPins().size(), 1);
  dbMPin* mpin = *p1->getMPins().begin();
  ASSERT_EQ(mpin->getPolygonGeometry().size(), 1);
  ASSERT_FALSE(mpin->getGeometry().empty());
  for (dbBox* box : mpin->getGeometry()) {
    const Rect r = box->getBox();
    EXPECT_GE(r.xMin(), 2000);
    EXPECT_GE(r.yMin(), 2000);
    EXPECT_LE(r.xMax() + r.yMax(), 10000);
  }
  EXPECT_EQ(mpin->getBBox(), Rect(2000, 2000, 8000, 8000));

  ASSERT_FALSE(master->getObstructions().empty());
  const auto obs_covers = [&master](const Point& pt) {
    return std::ranges::any_of(master->getObstructions(), [&pt](dbBox* box) {
      return box->getBox().intersects(pt);
    });
  };
  EXPECT_TRUE(obs_covers(Point(12000, 2000)));
  EXPECT_TRUE(obs_covers(Point(18000, 2000)));
  EXPECT_TRUE(obs_covers(Point(12000, 8000)));
  EXPECT_TRUE(obs_covers(Point(13000, 3000)));
  for (dbBox* box : master->getObstructions()) {
    const Rect r = box->getBox();
    EXPECT_GE(r.xMin(), 12000);
    EXPECT_GE(r.yMin(), 2000);
    EXPECT_LE(r.xMax() + r.yMax() - 20000, 70);
  }

  dbTechLayer* met1 = lib->getTech()->findLayer("met1");
  dbMaster* sliver_master = dbMaster::create(lib, "sliver_master");
  ASSERT_NE(sliver_master, nullptr);
  dbMTerm* sliver_mterm
      = dbMTerm::create(sliver_master, "SLIVER", dbIoType::INPUT);
  ASSERT_NE(sliver_mterm, nullptr);
  dbMPin* sliver_mpin = dbMPin::create(sliver_mterm);
  ASSERT_NE(sliver_mpin, nullptr);
  dbPolygon* sliver_poly = dbPolygon::create(
      sliver_mpin, met1, {Point(0, 0), Point(1, 0), Point(0, 1)});
  ASSERT_NE(sliver_poly, nullptr);
  EXPECT_TRUE(sliver_mpin->getGeometry().empty());
  EXPECT_EQ(sliver_mpin->getBBox(), Rect(0, 0, 1, 1));

  // Verify iterating through a non-empty polygon followed by an empty sliver
  // polygon (prepended list order: second_poly -> sliver_poly -> 0).
  dbPolygon* second_poly = dbPolygon::create(
      sliver_mpin, met1, {Point(100, 100), Point(500, 100), Point(100, 500)});
  ASSERT_NE(second_poly, nullptr);
  EXPECT_GT(sliver_mpin->getGeometry().size(), 0);
  EXPECT_EQ(sliver_mpin->getBBox(), Rect(0, 0, 500, 500));
}

}  // namespace
}  // namespace odb

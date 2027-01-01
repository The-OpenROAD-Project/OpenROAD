// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <fstream>
#include <ios>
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

TEST_F(LefInRounding, ThreeVertexLefPolygonsPreserved)
{
  const std::string path = testing::TempDir() + "/three_vertex_only.lef";
  std::ofstream lef(path);
  lef << "VERSION 5.8 ;\n"
      << "UNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\n"
      << "LAYER met1\n  TYPE ROUTING ;\n  DIRECTION HORIZONTAL ;\n"
      << "  PITCH 0.28 ;\n  WIDTH 0.14 ;\nEND met1\n"
      << "MACRO tri_only\n"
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
      << "END tri_only\n"
      << "END LIBRARY\n";
  lef.close();

  lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
  dbLib* lib = reader.createTechAndLib("tech", "lib", path.c_str());
  ASSERT_NE(lib, nullptr);

  dbMaster* master = lib->findMaster("tri_only");
  ASSERT_NE(master, nullptr);
  ASSERT_EQ(master->getPolygonObstructions().size(), 1);
  dbPolygon* poly_obs = *master->getPolygonObstructions().begin();
  EXPECT_EQ(poly_obs->getPolygon().getPoints().size(), 4);
  EXPECT_TRUE(poly_obs->getGeometry().empty());
  EXPECT_TRUE(master->getObstructions().empty());

  dbMTerm* p1 = master->findMTerm("P1");
  ASSERT_NE(p1, nullptr);
  ASSERT_EQ(p1->getMPins().size(), 1);
  dbMPin* mpin = *p1->getMPins().begin();
  ASSERT_EQ(mpin->getPolygonGeometry().size(), 1);
  EXPECT_TRUE(mpin->getGeometry().empty());
  EXPECT_EQ(mpin->getBBox(), Rect(2000, 2000, 8000, 8000));

  dbTechLayer* met1 = lib->getTech()->findLayer("met1");
  dbMaster* mixed = dbMaster::create(lib, "mixed");
  ASSERT_NE(mixed, nullptr);

  // Degenerate polygons (< 3 distinct vertices or zero area) are rejected.
  EXPECT_EQ(dbPolygon::create(mixed, met1, {Point(0, 0), Point(100, 0)}),
            nullptr);
  EXPECT_EQ(
      dbPolygon::create(mixed, met1, {Point(0, 0), Point(100, 0), Point(0, 0)}),
      nullptr);
  EXPECT_EQ(dbPolygon::create(
                mixed, met1, {Point(0, 0), Point(50, 0), Point(100, 0)}),
            nullptr);

  // Leading and interior empty 3-vertex polygons must be skipped safely when
  // iterating decomposed boxes across dbMaster and dbMPin.
  ASSERT_NE(dbPolygon::create(
                mixed,
                met1,
                {Point(0, 0), Point(500, 0), Point(500, 500), Point(0, 500)}),
            nullptr);
  ASSERT_NE(dbPolygon::create(
                mixed, met1, {Point(0, 0), Point(100, 0), Point(0, 100)}),
            nullptr);
  ASSERT_NE(
      dbPolygon::create(
          mixed,
          met1,
          {Point(1000, 0), Point(1200, 0), Point(1200, 200), Point(1000, 200)}),
      nullptr);
  ASSERT_NE(
      dbPolygon::create(
          mixed, met1, {Point(2000, 0), Point(2100, 0), Point(2000, 100)}),
      nullptr);
  EXPECT_EQ(mixed->getObstructions().size(), 2);

  dbMTerm* mixed_mterm = dbMTerm::create(mixed, "M", dbIoType::INPUT);
  ASSERT_NE(mixed_mterm, nullptr);
  dbMPin* mixed_mpin = dbMPin::create(mixed_mterm);
  ASSERT_NE(mixed_mpin, nullptr);
  ASSERT_NE(dbPolygon::create(
                mixed_mpin,
                met1,
                {Point(0, 0), Point(500, 0), Point(500, 500), Point(0, 500)}),
            nullptr);
  ASSERT_NE(dbPolygon::create(
                mixed_mpin, met1, {Point(0, 0), Point(100, 0), Point(0, 100)}),
            nullptr);
  ASSERT_NE(
      dbPolygon::create(
          mixed_mpin,
          met1,
          {Point(1000, 0), Point(1200, 0), Point(1200, 200), Point(1000, 200)}),
      nullptr);
  ASSERT_NE(
      dbPolygon::create(
          mixed_mpin, met1, {Point(2000, 0), Point(2100, 0), Point(2000, 100)}),
      nullptr);
  EXPECT_EQ(mixed_mpin->getGeometry().size(), 2);
  EXPECT_EQ(mixed_mpin->getBBox(), Rect(0, 0, 2100, 500));
}

TEST_F(LefInRounding, ThreeVertexPinGetAvgXY)
{
  const std::string path = testing::TempDir() + "/three_vertex_pin.lef";
  std::ofstream lef(path);
  lef << "VERSION 5.8 ;\n"
      << "UNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\n"
      << "LAYER met1\n  TYPE ROUTING ;\n  DIRECTION HORIZONTAL ;\n"
      << "  PITCH 0.28 ;\n  WIDTH 0.14 ;\nEND met1\n"
      << "MACRO tri_pin\n"
      << "  CLASS BLOCK ;\n"
      << "  SIZE 10 BY 10 ;\n"
      << "  PIN P1\n"
      << "    DIRECTION INPUT ;\n"
      << "    USE SIGNAL ;\n"
      << "    PORT\n"
      << "      LAYER met1 ;\n"
      << "        POLYGON 2 8 8 2 2 2 ;\n"
      << "    END\n"
      << "  END P1\n"
      << "END tri_pin\n"
      << "END LIBRARY\n";
  lef.close();

  lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
  dbLib* lib = reader.createTechAndLib("tech", "lib", path.c_str());
  ASSERT_NE(lib, nullptr);

  dbMaster* master = lib->findMaster("tri_pin");
  ASSERT_NE(master, nullptr);
  dbChip* chip = dbChip::create(db_.get(), lib->getTech());
  ASSERT_NE(chip, nullptr);
  dbBlock* block = dbBlock::create(chip, "top");
  ASSERT_NE(block, nullptr);
  dbInst* inst = dbInst::create(block, master, "u0");
  ASSERT_NE(inst, nullptr);
  inst->setLocation(10000, 20000);
  inst->setPlacementStatus(dbPlacementStatus::PLACED);

  dbITerm* iterm = inst->findITerm("P1");
  ASSERT_NE(iterm, nullptr);
  EXPECT_EQ(iterm->getBBox(), Rect(12000, 22000, 18000, 28000));
  int x = 0;
  int y = 0;
  EXPECT_TRUE(iterm->getAvgXY(&x, &y));
  EXPECT_EQ(x, 15000);
  EXPECT_EQ(y, 25000);
  EXPECT_EQ(logger_.getWarningCount(), 0);

  inst->setOrient(dbOrientType::MY);
  inst->setLocation(10000, 20000);
  EXPECT_TRUE(iterm->getAvgXY(&x, &y));
  EXPECT_EQ(x, iterm->getBBox().xCenter());
  EXPECT_EQ(y, iterm->getBBox().yCenter());

  // Mixed rectilinear (decomposed) and 3-vertex (undecomposed) pin polygons:
  // decomposed rect center is (500, 500), triangle bbox center is (3000, 3000).
  dbTechLayer* met1 = lib->getTech()->findLayer("met1");
  dbMaster* mixed = dbMaster::create(lib, "mixed_pin");
  ASSERT_NE(mixed, nullptr);
  mixed->setWidth(4000);
  mixed->setHeight(4000);
  dbMTerm* pm = dbMTerm::create(mixed, "PM", dbIoType::INPUT);
  ASSERT_NE(pm, nullptr);
  dbMPin* mpin = dbMPin::create(pm);
  ASSERT_NE(mpin, nullptr);
  ASSERT_NE(
      dbPolygon::create(
          mpin,
          met1,
          {Point(0, 0), Point(1000, 0), Point(1000, 1000), Point(0, 1000)}),
      nullptr);
  ASSERT_NE(dbPolygon::create(
                mpin,
                met1,
                {Point(2000, 2000), Point(4000, 2000), Point(2000, 4000)}),
            nullptr);
  mixed->setFrozen();

  dbInst* mixed_inst = dbInst::create(block, mixed, "u1");
  ASSERT_NE(mixed_inst, nullptr);
  mixed_inst->setLocation(0, 0);
  mixed_inst->setPlacementStatus(dbPlacementStatus::PLACED);
  dbITerm* mixed_iterm = mixed_inst->findITerm("PM");
  ASSERT_NE(mixed_iterm, nullptr);
  EXPECT_TRUE(mixed_iterm->getAvgXY(&x, &y));
  EXPECT_EQ(x, 1750);
  EXPECT_EQ(y, 1750);
}

class LefInComment : public tst::DbFixture
{
};

// A 0xFF byte inside a comment is an ordinary character, not the end of the
// file: the statements after the comment are still read.
TEST_F(LefInComment, ByteFFDoesNotEndTheFile)
{
  const std::string path = testing::TempDir() + "/comment_ff.lef";
  std::ofstream lef(path, std::ios::binary);
  lef << "VERSION 5.8 ;\n"
      << "UNITS\n"
      << "  DATABASE MICRONS 1000 ;\n"
      << "END UNITS\n"
      << "# comment with a \xff byte\n"
      << "LAYER M1\n"
      << "  TYPE ROUTING ;\n"
      << "  DIRECTION HORIZONTAL ;\n"
      << "  PITCH 0.2 ;\n"
      << "  WIDTH 0.05 ;\n"
      << "END M1\n"
      << "END LIBRARY\n";
  lef.close();

  lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
  dbTech* tech = reader.createTech("tech", path.c_str());

  ASSERT_NE(tech, nullptr);
  EXPECT_NE(tech->findLayer("M1"), nullptr);
}

class LefInMacroSite : public tst::DbFixture
{
};

// A macro's SITE statement may give a site pattern after the site name, as in
// "SITE core 0 0 N ;". The macro still gets that site.
TEST_F(LefInMacroSite, SitePatternSetsSite)
{
  const std::string path = testing::TempDir() + "/macro_site_pattern.lef";
  std::ofstream lef(path);
  lef << "VERSION 5.8 ;\n"
      << "UNITS\n"
      << "  DATABASE MICRONS 1000 ;\n"
      << "END UNITS\n"
      << "SITE core\n"
      << "  CLASS CORE ;\n"
      << "  SIZE 0.054 BY 0.27 ;\n"
      << "END core\n"
      << "MACRO WITH_PATTERN\n"
      << "  CLASS CORE ;\n"
      << "  SIZE 0.216 BY 0.27 ;\n"
      << "  SITE core 0.0 0.0 N ;\n"
      << "END WITH_PATTERN\n"
      << "MACRO NO_SITE\n"
      << "  CLASS CORE ;\n"
      << "  SIZE 0.108 BY 0.27 ;\n"
      << "END NO_SITE\n"
      << "MACRO NAME_ONLY\n"
      << "  CLASS CORE ;\n"
      << "  SIZE 0.108 BY 0.27 ;\n"
      << "  SITE core ;\n"
      << "END NAME_ONLY\n"
      << "MACRO UNKNOWN_PATTERN\n"
      << "  CLASS CORE ;\n"
      << "  SIZE 0.108 BY 0.27 ;\n"
      << "  SITE missing 0.0 0.0 N ;\n"
      << "END UNKNOWN_PATTERN\n"
      << "END LIBRARY\n";
  lef.close();

  lefin reader(db_.get(), &logger_, /*ignore_non_routing_layers=*/false);
  logger_.redirectStringBegin();
  dbLib* lib = reader.createTechAndLib("tech", "lib", path.c_str());
  const std::string log = logger_.redirectStringEnd();

  ASSERT_NE(lib, nullptr);
  dbSite* core = lib->findSite("core");
  ASSERT_NE(core, nullptr);

  dbMaster* with_pattern = lib->findMaster("WITH_PATTERN");
  ASSERT_NE(with_pattern, nullptr);
  EXPECT_EQ(with_pattern->getSite(), core);

  // The pattern of the previous macro does not carry over.
  dbMaster* no_site = lib->findMaster("NO_SITE");
  ASSERT_NE(no_site, nullptr);
  EXPECT_EQ(no_site->getSite(), nullptr);

  dbMaster* name_only = lib->findMaster("NAME_ONLY");
  ASSERT_NE(name_only, nullptr);
  EXPECT_EQ(name_only->getSite(), core);

  dbMaster* unknown_pattern = lib->findMaster("UNKNOWN_PATTERN");
  ASSERT_NE(unknown_pattern, nullptr);
  EXPECT_EQ(unknown_pattern->getSite(), nullptr);
  EXPECT_NE(log.find("macro UNKNOWN_PATTERN references unknown site missing"),
            std::string::npos)
      << log;
}

}  // namespace
}  // namespace odb

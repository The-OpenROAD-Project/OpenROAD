#include <libgen.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/defin.h"
#include "odb/defout.h"
#include "odb/lefin.h"
#include "odb/lefout.h"
#include "tst/fixture.h"
#include "utl/Logger.h"

namespace odb {

using Fixture = tst::Fixture;

static const std::string prefix("_main/openroad/odb/test/");

TEST_F(Fixture, lef58_class)
{
  const char* libname = "gscl45nm.lef";
  loadTechAndLib("tech", libname, prefix + "data/gscl45nm.lef");

  odb::dbLib* dbLib = db_->findLib(libname);

  updateLib(dbLib, prefix + "data/lef58class_gscl45nm.lef");

  odb::dbMaster* endcap = db_->findMaster("ENDCAP_BOTTOMEDGE_NOT_A_REAL_CELL");
  EXPECT_TRUE(endcap);

  EXPECT_EQ(endcap->getType(), odb::dbMasterType::ENDCAP_LEF58_BOTTOMEDGE);
  EXPECT_EQ(endcap->getEdgeTypes().size(), 2);

  auto edge_type_itr = endcap->getEdgeTypes().begin();
  EXPECT_EQ((*edge_type_itr)->getEdgeDir(),
            odb::dbMasterEdgeType::EdgeDir::LEFT);
  EXPECT_EQ((*edge_type_itr)->getEdgeType(), "TYPE1");
  ++edge_type_itr;
  EXPECT_EQ((*edge_type_itr)->getEdgeDir(),
            odb::dbMasterEdgeType::EdgeDir::RIGHT);
  EXPECT_EQ((*edge_type_itr)->getEdgeType(), "TYPE2");
}

TEST_F(Fixture, test_default)
{
  const char* libname = "gscl45nm.lef";

  std::string path = prefix + "data/gscl45nm.lef";

  loadTechAndLib("tech", libname, path);

  std::filesystem::create_directory("results");
  path = "results/TestLef58PropertiesDbRW";

  std::ofstream write;
  write.exceptions(std::ifstream::failbit | std::ifstream::badbit
                   | std::ios::eofbit);
  write.open(path, std::ios::binary);

  db_->write(write);

  std::ifstream read;
  read.exceptions(std::ifstream::failbit | std::ifstream::badbit
                  | std::ios::eofbit);
  read.open(path, std::ios::binary);

  dbDatabase* db2 = dbDatabase::create();
  db2->setLogger(&logger_);
  db2->read(read);

  auto dbTech = db2->getTech();
  double distFactor = 2000;
  double areaFactor = 2000 * 2000;
  auto layer = dbTech->findLayer("metal1");
  EXPECT_EQ(layer->getLef58Type(), odb::dbTechLayer::LEF58_TYPE::MIMCAP);
  auto rules = layer->getTechLayerSpacingEolRules();
  EXPECT_EQ(rules.size(), 1);
  odb::dbTechLayerSpacingEolRule* rule
      = (odb::dbTechLayerSpacingEolRule*) *rules.begin();
  EXPECT_EQ(rule->getEolSpace(), 1.3 * distFactor);
  EXPECT_EQ(rule->getEolWidth(), 1.5 * distFactor);
  EXPECT_EQ(rule->isWithinValid(), 1);
  EXPECT_EQ(rule->getEolWithin(), 1.9 * distFactor);
  EXPECT_EQ(rule->isSameMaskValid(), 1);
  EXPECT_EQ(rule->isExceptExactWidthValid(), 1);
  EXPECT_EQ(rule->getExactWidth(), 0.5 * distFactor);
  EXPECT_EQ(rule->getOtherWidth(), 0.3 * distFactor);
  EXPECT_EQ(rule->isParallelEdgeValid(), 1);
  EXPECT_EQ(rule->getParSpace(), 0.2 * distFactor);
  EXPECT_EQ(rule->getParWithin(), 9.1 * distFactor);
  EXPECT_EQ(rule->isParPrlValid(), 1);
  EXPECT_EQ(rule->getParPrl(), 81 * distFactor);
  EXPECT_EQ(rule->isParMinLengthValid(), 1);
  EXPECT_EQ(rule->getParMinLength(), -0.1 * distFactor);
  EXPECT_EQ(rule->isTwoEdgesValid(), 1);
  EXPECT_EQ(rule->isToConcaveCornerValid(), 0);

  auto wrongDir_rules = layer->getTechLayerWrongDirSpacingRules();
  EXPECT_EQ(wrongDir_rules.size(), 1);
  odb::dbTechLayerWrongDirSpacingRule* wrongDir_rule
      = (odb::dbTechLayerWrongDirSpacingRule*) *wrongDir_rules.begin();
  EXPECT_EQ(wrongDir_rule->getWrongdirSpace(), 0.12 * distFactor);
  EXPECT_EQ(wrongDir_rule->isNoneolValid(), 1);
  EXPECT_EQ(wrongDir_rule->getNoneolWidth(), 0.15 * distFactor);
  EXPECT_EQ(wrongDir_rule->getPrlLength(), -0.05 * distFactor);
  EXPECT_EQ(wrongDir_rule->isLengthValid(), 1);
  EXPECT_EQ(wrongDir_rule->getLength(), 0.2 * distFactor);

  auto minStepRules = layer->getTechLayerMinStepRules();
  EXPECT_EQ(minStepRules.size(), 4);
  auto itr = minStepRules.begin();
  odb::dbTechLayerMinStepRule* step_rule = (odb::dbTechLayerMinStepRule*) *itr;
  EXPECT_EQ(step_rule->getMinStepLength(), 0.6 * distFactor);
  EXPECT_EQ(step_rule->getMaxEdges(), 1);
  EXPECT_TRUE(step_rule->isMinAdjLength1Valid());
  EXPECT_FALSE(step_rule->isMinAdjLength2Valid());
  EXPECT_EQ(step_rule->getMinAdjLength1(), 1.0 * distFactor);
  EXPECT_TRUE(step_rule->isConvexCorner());
  itr++;
  step_rule = (odb::dbTechLayerMinStepRule*) *itr;
  EXPECT_TRUE(step_rule->isMinAdjLength2Valid());
  EXPECT_EQ(step_rule->getMinAdjLength2(), 0.15 * distFactor);
  itr++;
  step_rule = (odb::dbTechLayerMinStepRule*) *itr;
  EXPECT_TRUE(step_rule->isMinBetweenLengthValid());
  EXPECT_TRUE(step_rule->isExceptSameCorners());
  EXPECT_EQ(step_rule->getMinBetweenLength(), 0.13 * distFactor);
  itr++;
  step_rule = (odb::dbTechLayerMinStepRule*) *itr;
  EXPECT_TRUE(step_rule->isNoBetweenEol());
  EXPECT_EQ(step_rule->getEolWidth(), 0.5 * distFactor);

  auto corner_rules = layer->getTechLayerCornerSpacingRules();
  EXPECT_EQ(corner_rules.size(), 1);
  odb::dbTechLayerCornerSpacingRule* corner_rule
      = (odb::dbTechLayerCornerSpacingRule*) *corner_rules.begin();
  EXPECT_EQ(corner_rule->getType(),
            odb::dbTechLayerCornerSpacingRule::CONVEXCORNER);
  EXPECT_TRUE(corner_rule->isExceptEol());
  EXPECT_TRUE(corner_rule->isCornerToCorner());
  EXPECT_EQ(corner_rule->getEolWidth(), 0.090 * distFactor);
  std::vector<std::pair<int, int>> spacing;
  std::vector<int> corner_width;
  corner_rule->getSpacingTable(spacing);
  corner_rule->getWidthTable(corner_width);
  EXPECT_EQ(spacing.size(), 1);
  EXPECT_EQ(spacing[0].first, 0.110 * distFactor);
  EXPECT_EQ(spacing[0].second, 0.110 * distFactor);
  EXPECT_EQ(corner_width[0], 0);

  auto spacingTables = layer->getTechLayerSpacingTablePrlRules();
  EXPECT_EQ(spacingTables.size(), 1);
  odb::dbTechLayerSpacingTablePrlRule* spacing_tbl_rule
      = (odb::dbTechLayerSpacingTablePrlRule*) *spacingTables.begin();
  EXPECT_TRUE(spacing_tbl_rule->isWrongDirection());
  EXPECT_FALSE(spacing_tbl_rule->isSameMask());
  EXPECT_TRUE(spacing_tbl_rule->isExceeptEol());
  EXPECT_EQ(spacing_tbl_rule->getEolWidth(), 0.090 * distFactor);
  std::vector<int> width;
  std::vector<int> length;
  std::vector<std::vector<int>> spacing_tbl;
  std::map<unsigned int, std::pair<int, int>> within;
  spacing_tbl_rule->getTable(width, length, spacing_tbl, within);
  EXPECT_EQ(width.size(), 2);
  EXPECT_EQ(length.size(), 2);
  EXPECT_EQ(spacing_tbl.size(), 2);
  EXPECT_EQ(within.size(), 1);
  EXPECT_EQ(spacing_tbl_rule->getSpacing(0, 0), 0.05 * distFactor);

  EXPECT_TRUE(layer->isRightWayOnGridOnly());
  EXPECT_TRUE(layer->isRightWayOnGridOnlyCheckMask());

  EXPECT_TRUE(layer->isRectOnly());
  EXPECT_TRUE(layer->isRectOnlyExceptNonCorePins());

  auto eolextrules = layer->getTechLayerEolExtensionRules();
  EXPECT_EQ(eolextrules.size(), 1);
  odb::dbTechLayerEolExtensionRule* eolextrule
      = (odb::dbTechLayerEolExtensionRule*) *eolextrules.begin();
  EXPECT_TRUE(eolextrule->isParallelOnly());
  EXPECT_EQ(eolextrule->getSpacing(), 0.1 * distFactor);
  std::vector<std::pair<int, int>> ext_tbl;
  eolextrule->getExtensionTable(ext_tbl);
  EXPECT_EQ(ext_tbl.size(), 1);
  EXPECT_EQ(ext_tbl[0].first, 0.11 * distFactor);
  EXPECT_EQ(ext_tbl[0].second, 0.14 * distFactor);

  auto keepoutRules = layer->getTechLayerEolKeepOutRules();
  EXPECT_EQ(keepoutRules.size(), 1);
  auto keepoutRule = (odb::dbTechLayerEolKeepOutRule*) *(keepoutRules.begin());
  EXPECT_EQ(keepoutRule->getEolWidth(), 0.2 * distFactor);
  EXPECT_EQ(keepoutRule->getBackwardExt(), 0.03 * distFactor);
  EXPECT_EQ(keepoutRule->getForwardExt(), 0.1 * distFactor);
  EXPECT_EQ(keepoutRule->getSideExt(), 0.05 * distFactor);
  EXPECT_TRUE(keepoutRule->isExceptWithin());
  EXPECT_EQ(keepoutRule->getWithinLow(), -0.01 * distFactor);
  EXPECT_EQ(keepoutRule->getWithinHigh(), 0.05 * distFactor);
  EXPECT_TRUE(keepoutRule->isClassValid());
  EXPECT_EQ(keepoutRule->getClassName(), "EOL_WIDE");

  auto widthTableRules = layer->getTechLayerWidthTableRules();
  EXPECT_EQ(widthTableRules.size(), 1);
  auto widthTableRule
      = (odb::dbTechLayerWidthTableRule*) *(widthTableRules.begin());
  EXPECT_TRUE(widthTableRule->isOrthogonal());
  EXPECT_TRUE(!widthTableRule->isWrongDirection());
  EXPECT_EQ(widthTableRule->getWidthTable().size(), 5);
  EXPECT_EQ(widthTableRule->getWidthTable().at(1), 0.2 * distFactor);

  auto minCutRules = layer->getTechLayerMinCutRules();
  EXPECT_EQ(minCutRules.size(), 1);
  auto minCutRule = (odb::dbTechLayerMinCutRule*) *(minCutRules.begin());
  EXPECT_TRUE(!minCutRule->isPerCutClass());
  EXPECT_TRUE(minCutRule->isFromAbove());
  EXPECT_TRUE(!minCutRule->isFromBelow());
  EXPECT_TRUE(!minCutRule->isLengthValid());
  EXPECT_TRUE(!minCutRule->isFullyEnclosed());
  EXPECT_TRUE(!minCutRule->isSameMetalOverlap());
  EXPECT_TRUE(minCutRule->isAreaValid());
  EXPECT_TRUE(!minCutRule->isAreaWithinDistValid());
  EXPECT_TRUE(minCutRule->isWithinCutDistValid());
  EXPECT_EQ(minCutRule->getNumCuts(), 2);
  EXPECT_EQ(minCutRule->getWithinCutDist(), 0.05 * distFactor);
  EXPECT_EQ(minCutRule->getWidth(), 0.09 * distFactor);
  EXPECT_EQ(minCutRule->getArea(), 2.0 * areaFactor);

  auto cutLayer = dbTech->findLayer("via1");

  auto cutRules = cutLayer->getTechLayerCutClassRules();
  EXPECT_EQ(cutRules.size(), 5);
  odb::dbTechLayerCutClassRule* cut_rule
      = (odb::dbTechLayerCutClassRule*) *cutRules.begin();
  EXPECT_EQ(std::string(cut_rule->getName()), "VA");
  EXPECT_EQ(cut_rule->getWidth(), 0.15 * distFactor);
  EXPECT_EQ(cutLayer->findTechLayerCutClassRule("VA"), cut_rule);

  auto cutSpacingRules = cutLayer->getTechLayerCutSpacingRules();
  EXPECT_EQ(cutSpacingRules.size(), 3);
  int i = 0;
  for (odb::dbTechLayerCutSpacingRule* subRule : cutSpacingRules) {
    if (i == 1) {
      EXPECT_EQ(subRule->getCutSpacing(), 0.3 * distFactor);
      EXPECT_EQ(subRule->getType(),
                odb::dbTechLayerCutSpacingRule::CutSpacingType::LAYER);
      EXPECT_TRUE(subRule->isSameMetal());
      EXPECT_TRUE(subRule->isStack());
      EXPECT_EQ(std::string(subRule->getSecondLayer()->getName()), "metal1");
    } else if (i == 2) {
      EXPECT_EQ(subRule->getCutSpacing(), 0.2 * distFactor);
      EXPECT_EQ(subRule->getType(),
                odb::dbTechLayerCutSpacingRule::CutSpacingType::ADJACENTCUTS);
      EXPECT_EQ(subRule->getAdjacentCuts(), 3);
      EXPECT_EQ(subRule->getTwoCuts(), 1);
    } else {
      EXPECT_EQ(subRule->getCutSpacing(), 0.12 * distFactor);
      EXPECT_EQ(subRule->getType(),
                odb::dbTechLayerCutSpacingRule::CutSpacingType::MAXXY);
    }
    i++;
  }

  auto orths = cutLayer->getTechLayerCutSpacingTableOrthRules();
  auto defs = cutLayer->getTechLayerCutSpacingTableDefRules();
  EXPECT_EQ(orths.size(), 1);
  EXPECT_EQ(defs.size(), 1);
  odb::dbTechLayerCutSpacingTableOrthRule* orth
      = (odb::dbTechLayerCutSpacingTableOrthRule*) *orths.begin();
  odb::dbTechLayerCutSpacingTableDefRule* def
      = (odb::dbTechLayerCutSpacingTableDefRule*) *defs.begin();
  std::vector<std::pair<int, int>> table;
  orth->getSpacingTable(table);
  EXPECT_EQ(table[0].first, 0.2 * distFactor);
  EXPECT_EQ(table[0].second, 0.15 * distFactor);
  EXPECT_EQ(table[1].first, 0.3 * distFactor);
  EXPECT_EQ(table[1].second, 0.25 * distFactor);

  EXPECT_EQ(def->getDefault(), 0.12 * distFactor);
  EXPECT_TRUE(def->isDefaultValid());
  EXPECT_TRUE(def->isSameMask());
  EXPECT_TRUE(def->isSameNet());
  EXPECT_TRUE(def->isLayerValid());
  EXPECT_TRUE(def->isNoStack());
  EXPECT_EQ(std::string(def->getSecondLayer()->getName()), "metal1");
  EXPECT_TRUE(!def->isSameMetal());
  EXPECT_TRUE(def->isPrlForAlignedCut());
  auto spacing1 = def->getSpacing("cls1", true, "cls3", false);
  auto spacing2 = def->getSpacing("cls1", false, "cls4", false);
  EXPECT_EQ(spacing1, 0.2 * distFactor);
  EXPECT_EQ(spacing2, 0.7 * distFactor);

  auto poly = dbTech->findLayer("poly");
  EXPECT_EQ(poly->getLef58Type(), odb::dbTechLayer::NWELL);

  auto encRules = cutLayer->getTechLayerCutEnclosureRules();
  EXPECT_EQ(encRules.size(), 1);
  odb::dbTechLayerCutEnclosureRule* encRule = *encRules.begin();
  EXPECT_EQ(encRule->getFirstOverhang(), 0.05 * distFactor);
  EXPECT_EQ(encRule->getSecondOverhang(), 0.05 * distFactor);
  EXPECT_TRUE(encRule->isWidthValid());
  EXPECT_TRUE(encRule->isIncludeAbutted());
  EXPECT_TRUE(encRule->isAbove());
  EXPECT_TRUE(encRule->isCutClassValid());
  EXPECT_STREQ(encRule->getCutClass()->getName(), "cls1");
  EXPECT_TRUE(!encRule->isBelow());
  EXPECT_EQ(encRule->getMinWidth(), 0.2 * distFactor);

  auto encTableRules = cutLayer->getTechLayerCutEnclosureTableDefRules();
  EXPECT_EQ(encTableRules.size(), 1);
  odb::dbTechLayerCutEnclosureTableDefRule* encTableRule
      = *encTableRules.begin();
  EXPECT_NE(encTableRule->getCutClass(), nullptr);
  EXPECT_STREQ(encTableRule->getCutClass()->getName(), "cls1");

  std::vector<odb::dbTechLayerCutEnclosureTableDefRule::DefaultRow> defaultRows;
  encTableRule->getDefaultRows(defaultRows);
  ASSERT_EQ(defaultRows.size(), 1);
  EXPECT_EQ(defaultRows[0].above_below, dbCutEnclosureAboveBelow::kBoth);
  EXPECT_EQ(defaultRows[0].overhang1, 0.02 * distFactor);
  EXPECT_EQ(defaultRows[0].overhang2, 0.02 * distFactor);
  EXPECT_EQ(defaultRows[0].overhang3, 0.03 * distFactor);
  EXPECT_EQ(defaultRows[0].overhang4, 0.03 * distFactor);

  std::vector<odb::dbTechLayerCutEnclosureTableDefRule::WidthRow> widthRows;
  encTableRule->getWidthRows(widthRows);
  ASSERT_EQ(widthRows.size(), 4);
  EXPECT_EQ(widthRows[0].width, 0.15 * distFactor);
  EXPECT_EQ(widthRows[0].above_below, dbCutEnclosureAboveBelow::kAbove);
  EXPECT_EQ(widthRows[0].overhang1, 0.01 * distFactor);
  EXPECT_EQ(widthRows[0].overhang2, 0.01 * distFactor);
  EXPECT_EQ(widthRows[0].overhang3, 0.02 * distFactor);
  EXPECT_EQ(widthRows[0].overhang4, 0.02 * distFactor);
  EXPECT_EQ(widthRows[1].width, 0.15 * distFactor);
  EXPECT_EQ(widthRows[1].above_below, dbCutEnclosureAboveBelow::kBelow);
  EXPECT_EQ(widthRows[1].overhang1, 0.015 * distFactor);
  EXPECT_EQ(widthRows[1].overhang2, 0.016 * distFactor);
  EXPECT_EQ(widthRows[1].overhang3, 0.017 * distFactor);
  EXPECT_EQ(widthRows[1].overhang4, 0.018 * distFactor);
  // widthRows[2]: the second overhang alternative for the same WIDTH 0.15
  // BELOW row. ABOVE/BELOW is independently optional per overhang group (not
  // inherited from the preceding group in the same WIDTH block), and this
  // group omits it, so it correctly parses as 0 (applies to both), not 2
  // (BELOW).
  EXPECT_EQ(widthRows[2].width, 0.15 * distFactor);
  EXPECT_EQ(widthRows[2].above_below, dbCutEnclosureAboveBelow::kBoth);
  EXPECT_EQ(widthRows[2].overhang1, 0.025 * distFactor);
  EXPECT_EQ(widthRows[2].overhang2, 0.03 * distFactor);
  EXPECT_EQ(widthRows[2].overhang3, 0);
  EXPECT_EQ(widthRows[2].overhang4, 0);
  // widthRows[3]: WIDTH 0.2 ABOVE ... LAYER metal1 OVERLAP 1 -- the trim-metal
  // clause is discarded, but the row's own overhang values still get stored
  // like any other row.
  EXPECT_EQ(widthRows[3].width, 0.2 * distFactor);
  EXPECT_EQ(widthRows[3].above_below, dbCutEnclosureAboveBelow::kAbove);
  EXPECT_EQ(widthRows[3].overhang1, 0.04 * distFactor);
  EXPECT_EQ(widthRows[3].overhang2, 0.04 * distFactor);
  EXPECT_EQ(widthRows[3].overhang3, 0.05 * distFactor);
  EXPECT_EQ(widthRows[3].overhang4, 0.05 * distFactor);

  auto aspRules = cutLayer->getTechLayerArraySpacingRules();
  EXPECT_EQ(aspRules.size(), 1);
  odb::dbTechLayerArraySpacingRule* aspRule = *aspRules.begin();
  EXPECT_TRUE(!aspRule->isLongArray());
  EXPECT_TRUE(aspRule->isParallelOverlap());
  EXPECT_TRUE(aspRule->isViaWidthValid());
  EXPECT_TRUE(!aspRule->isWithinValid());
  EXPECT_STREQ(aspRule->getCutClass()->getName(), "VA");
  auto array_spacing_map = aspRule->getCutsArraySpacing();
  EXPECT_EQ(array_spacing_map.size(), 1);
  EXPECT_EQ(array_spacing_map[3], 0.30 * distFactor);

  auto keepoutzoneRules = cutLayer->getTechLayerKeepOutZoneRules();
  EXPECT_EQ(keepoutzoneRules.size(), 1);
  odb::dbTechLayerKeepOutZoneRule* kozrule = *keepoutzoneRules.begin();
  EXPECT_TRUE(!kozrule->isExceptAlignedEnd());
  EXPECT_TRUE(kozrule->isExceptAlignedSide());
  EXPECT_EQ(kozrule->getFirstCutClass(), "cls1");
  EXPECT_EQ(kozrule->getSecondCutClass(), "cls2");
  EXPECT_EQ(kozrule->getAlignedSpacing(), 0);
  EXPECT_EQ(kozrule->getEndSideExtension(), 1.0 * distFactor);
  EXPECT_EQ(kozrule->getEndForwardExtension(), 2.0 * distFactor);
  EXPECT_EQ(kozrule->getSideSideExtension(), 0.1 * distFactor);
  EXPECT_EQ(kozrule->getSideForwardExtension(), 0.2 * distFactor);
  EXPECT_EQ(kozrule->getSpiralExtension(), 0.05 * distFactor);

  auto maxSpacingRules = cutLayer->getTechLayerMaxSpacingRules();
  EXPECT_EQ(maxSpacingRules.size(), 1);
  auto maxSpcRule
      = (odb::dbTechLayerMaxSpacingRule*) *(maxSpacingRules.begin());
  EXPECT_EQ(maxSpcRule->getMaxSpacing(), 2 * distFactor);
  EXPECT_TRUE(maxSpcRule->hasCutClass());
  EXPECT_EQ(maxSpcRule->getCutClass(), "VA");

  layer = dbTech->findLayer("contact");
  EXPECT_EQ(layer->getLef58Type(), odb::dbTechLayer::LEF58_TYPE::HIGHR);
  layer = dbTech->findLayer("metal2");
  EXPECT_EQ(layer->getLef58Type(), odb::dbTechLayer::LEF58_TYPE::TSVMETAL);

  auto viaMaps = dbTech->getMetalWidthViaMap();
  EXPECT_EQ(viaMaps.size(), 1);
  auto viaMap = (dbMetalWidthViaMap*) (*viaMaps.begin());
  EXPECT_EQ(viaMap->getCutLayer()->getName(), "via1");
  EXPECT_TRUE(!viaMap->isPgVia());
  EXPECT_TRUE(!viaMap->isViaCutClass());
  EXPECT_EQ(viaMap->getBelowLayerWidthLow(), viaMap->getBelowLayerWidthHigh());
  EXPECT_EQ(viaMap->getBelowLayerWidthHigh(), 0.5 * distFactor);
  EXPECT_EQ(viaMap->getAboveLayerWidthLow(), viaMap->getAboveLayerWidthHigh());
  EXPECT_EQ(viaMap->getAboveLayerWidthHigh(), 0.8 * distFactor);
  EXPECT_EQ(viaMap->getViaName(), "M2_M1_via");

  layer = dbTech->findLayer("metal2");
  // Check LEF57_MINSTEP
  auto minStepRules_57 = layer->getTechLayerMinStepRules();
  EXPECT_EQ(minStepRules_57.size(), 7);
  auto itr_57 = minStepRules_57.begin();
  odb::dbTechLayerMinStepRule* step_rule_57
      = (odb::dbTechLayerMinStepRule*) *itr_57;
  EXPECT_EQ(step_rule_57->getMinStepLength(), 0.6 * distFactor);
  EXPECT_EQ(step_rule_57->getMaxEdges(), 1);
  EXPECT_TRUE(step_rule_57->isMinAdjLength1Valid());
  EXPECT_FALSE(step_rule_57->isMinAdjLength2Valid());
  EXPECT_EQ(step_rule_57->getMinAdjLength1(), 1.0 * distFactor);
  EXPECT_TRUE(step_rule_57->isConvexCorner());
  itr_57++;
  step_rule_57 = (odb::dbTechLayerMinStepRule*) *itr_57;
  EXPECT_TRUE(step_rule_57->isMinAdjLength2Valid());
  EXPECT_EQ(step_rule_57->getMinAdjLength2(), 0.15 * distFactor);
  itr_57++;
  step_rule_57 = (odb::dbTechLayerMinStepRule*) *itr_57;
  EXPECT_TRUE(step_rule_57->isMinBetweenLengthValid());
  EXPECT_TRUE(step_rule_57->isExceptSameCorners());
  EXPECT_EQ(step_rule_57->getMinBetweenLength(), 0.13 * distFactor);
  itr_57++;
  step_rule_57 = (odb::dbTechLayerMinStepRule*) *itr_57;
  EXPECT_TRUE(step_rule_57->isNoBetweenEol());
  EXPECT_EQ(step_rule_57->getEolWidth(), 0.5 * distFactor);

  auto areaRules = layer->getTechLayerAreaRules();
  EXPECT_EQ(areaRules.size(), 6);
  int cnt = 0;
  for (odb::dbTechLayerAreaRule* subRule : areaRules) {
    if (cnt == 0) {
      EXPECT_EQ(subRule->getArea(), 0.044 * areaFactor);
      EXPECT_EQ(subRule->getMask(), 2);
    }
    if (cnt == 1) {
      EXPECT_EQ(subRule->getArea(), 0.34 * areaFactor);
      EXPECT_EQ(subRule->getRectWidth(), 0.12 * distFactor);
    }
    if (cnt == 2) {
      EXPECT_EQ(subRule->getArea(), 1.01 * areaFactor);
      EXPECT_EQ(subRule->getExceptMinWidth(), 0.09 * distFactor);
      EXPECT_EQ(subRule->getExceptMinSize().first, 0.1 * distFactor);
      EXPECT_EQ(subRule->getExceptMinSize().second, 0.3 * distFactor);
      EXPECT_EQ(subRule->getExceptStep().first, 0.01 * distFactor);
      EXPECT_EQ(subRule->getExceptStep().second, 0.02 * distFactor);
      EXPECT_EQ(subRule->getExceptEdgeLength(), 0.8 * distFactor);
    }
    if (cnt == 3) {
      EXPECT_EQ(subRule->getArea(), 0.101 * areaFactor);
      EXPECT_EQ(subRule->getTrimLayer()->getName(), "metal1");
      EXPECT_EQ(subRule->getOverlap(), 1);
    }
    if (cnt == 4) {
      EXPECT_EQ(subRule->getArea(), 2.34 * areaFactor);
      EXPECT_TRUE(subRule->isExceptRectangle());
    }
    if (cnt == 5) {
      EXPECT_EQ(subRule->getArea(), 0.78 * areaFactor);
      EXPECT_EQ(subRule->getExceptEdgeLengths().first, 0.3 * distFactor);
      EXPECT_EQ(subRule->getExceptEdgeLengths().second, 0.7 * distFactor);
    }
    cnt++;
  }

  layer = dbTech->findLayer("metal2");
  EXPECT_EQ(layer->getPitchX(), 0.36 * distFactor);
  EXPECT_EQ(layer->getPitchY(), 0.36 * distFactor);
  EXPECT_EQ(layer->getFirstLastPitch(), 0.45 * distFactor);

  // Check LEF57_Spacing
  auto cutLayer_57 = dbTech->findLayer("via2");
  auto cutSpacingRules_57 = cutLayer_57->getTechLayerCutSpacingRules();
  EXPECT_EQ(cutSpacingRules_57.size(), 3);
  int i_57 = 0;
  for (odb::dbTechLayerCutSpacingRule* subRule : cutSpacingRules_57) {
    if (i_57 == 1) {
      EXPECT_EQ(subRule->getCutSpacing(), 0.3 * distFactor);
      EXPECT_EQ(subRule->getType(),
                odb::dbTechLayerCutSpacingRule::CutSpacingType::LAYER);
      EXPECT_TRUE(subRule->isSameMetal());
      EXPECT_TRUE(subRule->isStack());
      EXPECT_EQ(std::string(subRule->getSecondLayer()->getName()), "metal2");
    } else if (i_57 == 2) {
      EXPECT_EQ(subRule->getCutSpacing(), 0.2 * distFactor);
      EXPECT_EQ(subRule->getType(),
                odb::dbTechLayerCutSpacingRule::CutSpacingType::ADJACENTCUTS);
      EXPECT_EQ(subRule->getAdjacentCuts(), 3);
      EXPECT_EQ(subRule->getTwoCuts(), 1);
    } else {
      EXPECT_EQ(subRule->getCutSpacing(), 0.12 * distFactor);
      EXPECT_EQ(subRule->getType(),
                odb::dbTechLayerCutSpacingRule::CutSpacingType::MAXXY);
    }
    i_57++;
  }

  // check LEF58_FORBIDDENSPACING
  layer = dbTech->findLayer("metal2");
  auto forbiddenSpacingRules = layer->getTechLayerForbiddenSpacingRules();
  EXPECT_EQ(forbiddenSpacingRules.size(), 1);
  int c = 0;
  for (odb::dbTechLayerForbiddenSpacingRule* subRule : forbiddenSpacingRules) {
    if (c == 0) {
      EXPECT_EQ(subRule->getForbiddenSpacing().first, 0.05 * distFactor);
      EXPECT_EQ(subRule->getForbiddenSpacing().second, 0.2 * distFactor);
      EXPECT_EQ(subRule->getWidth(), 0.05 * distFactor);
      EXPECT_EQ(subRule->getWithin(), 0.15 * distFactor);
      EXPECT_EQ(subRule->getPrl(), 0.015 * distFactor);
      EXPECT_EQ(subRule->getTwoEdges(), 0.06 * distFactor);
    }
    c++;
  }

  layer = dbTech->findLayer("metal3");
  forbiddenSpacingRules = layer->getTechLayerForbiddenSpacingRules();
  EXPECT_EQ(forbiddenSpacingRules.size(), 1);
  c = 0;
  for (odb::dbTechLayerForbiddenSpacingRule* subRule : forbiddenSpacingRules) {
    if (c == 0) {
      EXPECT_EQ(subRule->getForbiddenSpacing().first, 0.1 * distFactor);
      EXPECT_EQ(subRule->getForbiddenSpacing().second, 0.3 * distFactor);
      EXPECT_EQ(subRule->getWidth(), 0.5 * distFactor);
      EXPECT_EQ(subRule->getPrl(), 0.02 * distFactor);
      EXPECT_EQ(subRule->getTwoEdges(), 0.12 * distFactor);
    }
    c++;
  }
  // check LEF58_TWOWIRESFORBIDDENSPACING
  layer = dbTech->findLayer("metal2");
  auto TWforbiddenSpacingRules = layer->getTechLayerTwoWiresForbiddenSpcRules();
  EXPECT_EQ(TWforbiddenSpacingRules.size(), 2);
  c = 0;
  for (auto* subRule : TWforbiddenSpacingRules) {
    if (c == 0) {
      EXPECT_EQ(subRule->getMinSpacing(), 0.16 * distFactor);
      EXPECT_EQ(subRule->getMaxSpacing(), 0.2 * distFactor);
      EXPECT_EQ(subRule->getMinSpanLength(), 0.05 * distFactor);
      EXPECT_EQ(subRule->getMaxSpanLength(), 0.08 * distFactor);
      EXPECT_EQ(subRule->getPrl(), 0);
      EXPECT_TRUE(subRule->isMinExactSpanLength());
      EXPECT_TRUE(subRule->isMaxExactSpanLength());
    } else {
      EXPECT_EQ(subRule->getPrl(), -0.5 * distFactor);
      EXPECT_TRUE(!subRule->isMinExactSpanLength());
      EXPECT_TRUE(!subRule->isMaxExactSpanLength());
    }
    c++;
  }

  // LEF58_CELLEDGESPACINGTABLE
  auto cell_edge_spacing_tbl = dbTech->getCellEdgeSpacingTable();
  EXPECT_EQ(cell_edge_spacing_tbl.size(), 4);
  auto edge_spc_it = cell_edge_spacing_tbl.begin();
  auto edge_spc = *edge_spc_it;
  EXPECT_EQ(edge_spc->getFirstEdgeType(), "GROUP1");
  EXPECT_EQ(edge_spc->getSecondEdgeType(), "GROUP2");
  EXPECT_EQ(edge_spc->getSpacing(), 0.1 * 2000);
  EXPECT_TRUE(!edge_spc->isExact() && edge_spc->isExceptAbutted()
              && !edge_spc->isExceptNonFillerInBetween()
              && !edge_spc->isOptional() && !edge_spc->isSoft());
  edge_spc = *(++edge_spc_it);
  EXPECT_EQ(edge_spc->getFirstEdgeType(), "GROUP1");
  EXPECT_EQ(edge_spc->getSecondEdgeType(), "GROUP1");
  EXPECT_EQ(edge_spc->getSpacing(), 0.2 * 2000);
  EXPECT_TRUE(!edge_spc->isExact() && !edge_spc->isExceptAbutted()
              && !edge_spc->isExceptNonFillerInBetween()
              && edge_spc->isOptional() && !edge_spc->isSoft());
  edge_spc = *(++edge_spc_it);
  EXPECT_EQ(edge_spc->getFirstEdgeType(), "GROUP2");
  EXPECT_EQ(edge_spc->getSecondEdgeType(), "DEFAULT");
  EXPECT_EQ(edge_spc->getSpacing(), 0.3 * 2000);
  EXPECT_TRUE(edge_spc->isExact() && !edge_spc->isExceptAbutted()
              && !edge_spc->isExceptNonFillerInBetween()
              && !edge_spc->isOptional() && !edge_spc->isSoft());
  edge_spc = *(++edge_spc_it);
  EXPECT_EQ(edge_spc->getFirstEdgeType(), "GROUP2");
  EXPECT_EQ(edge_spc->getSecondEdgeType(), "GROUP2");
  EXPECT_EQ(edge_spc->getSpacing(), 0.4 * 2000);
  EXPECT_TRUE(!edge_spc->isExact() && !edge_spc->isExceptAbutted()
              && !edge_spc->isExceptNonFillerInBetween()
              && !edge_spc->isOptional() && !edge_spc->isSoft());

  // LEF57_ANTENNAGATEPLUSDIFF
  layer = dbTech->findLayer("via1");
  EXPECT_TRUE(layer->hasDefaultAntennaRule());
  EXPECT_EQ(layer->getDefaultAntennaRule()->getGatePlusDiffFactor(), 2.0);

  layer = dbTech->findLayer("metal2");
  EXPECT_TRUE(layer->hasDefaultAntennaRule());
  EXPECT_EQ(layer->getDefaultAntennaRule()->getGatePlusDiffFactor(), 4.0);

  // LEF58_VOLTAGESPACINGTABLE
  layer = dbTech->findLayer("metal2");
  auto voltage_spacing_table = layer->getTechLayerVoltageSpacings();
  EXPECT_EQ(voltage_spacing_table.size(), 2);
  auto voltage_spacing_itr = voltage_spacing_table.begin();
  auto voltage_spacing = *voltage_spacing_itr;
  EXPECT_FALSE(voltage_spacing->isTocutBelow());
  EXPECT_FALSE(voltage_spacing->isTocutAbove());
  auto voltage_table = voltage_spacing->getTable();
  EXPECT_EQ(voltage_table.size(), 5);
  EXPECT_EQ(voltage_table.at(1.2), 150);
  EXPECT_EQ(voltage_table.at(1.8), 150);
  EXPECT_EQ(voltage_table.at(2.5), 150);
  EXPECT_EQ(voltage_table.at(3.3), 300);
  EXPECT_EQ(voltage_table.at(5.0), 300);
  voltage_spacing = *(++voltage_spacing_itr);
  EXPECT_TRUE(voltage_spacing->isTocutBelow());
  EXPECT_TRUE(voltage_spacing->isTocutAbove());
  voltage_table = voltage_spacing->getTable();
  EXPECT_EQ(voltage_table.size(), 3);
  EXPECT_EQ(voltage_table.at(1.2), 150);
  EXPECT_EQ(voltage_table.at(3.3), 300);
  EXPECT_EQ(voltage_table.at(5.0), 600);

  layer = dbTech->findLayer("metal1");
  voltage_spacing_table = layer->getTechLayerVoltageSpacings();
  EXPECT_EQ(voltage_spacing_table.size(), 1);
  voltage_spacing_itr = voltage_spacing_table.begin();
  voltage_spacing = *voltage_spacing_itr;
  EXPECT_FALSE(voltage_spacing->isTocutBelow());
  EXPECT_FALSE(voltage_spacing->isTocutAbove());
  voltage_table = voltage_spacing->getTable();
  EXPECT_EQ(voltage_table.size(), 5);
  EXPECT_EQ(voltage_table.at(1.2), 130);
  EXPECT_EQ(voltage_table.at(1.8), 130);
  EXPECT_EQ(voltage_table.at(2.5), 130);
  EXPECT_EQ(voltage_table.at(3.3), 260);
  EXPECT_EQ(voltage_table.at(5.0), 520);

  layer = dbTech->findLayer("metal3");
  voltage_spacing_table = layer->getTechLayerVoltageSpacings();
  EXPECT_EQ(voltage_spacing_table.size(), 1);
  voltage_spacing_itr = voltage_spacing_table.begin();
  voltage_spacing = *voltage_spacing_itr;
  EXPECT_TRUE(voltage_spacing->isTocutBelow());
  EXPECT_FALSE(voltage_spacing->isTocutAbove());
  voltage_table = voltage_spacing->getTable();
  EXPECT_EQ(voltage_table.size(), 5);
  EXPECT_EQ(voltage_table.at(1.2), 140);
  EXPECT_EQ(voltage_table.at(1.8), 140);
  EXPECT_EQ(voltage_table.at(2.5), 140);
  EXPECT_EQ(voltage_table.at(3.3), 280);
  EXPECT_EQ(voltage_table.at(5.0), 420);

  // LEF58_MINWIDTH
  layer = dbTech->findLayer("metal3");
  EXPECT_EQ(layer->getMinWidth(), 140);
  EXPECT_EQ(layer->getWrongWayMinWidth(), 140);

  layer = dbTech->findLayer("metal4");
  EXPECT_EQ(layer->getMinWidth(), 280);
  EXPECT_EQ(layer->getWrongWayMinWidth(), 560);

  layer = dbTech->findLayer("metal5");
  EXPECT_EQ(layer->getMinWidth(), 280);
  EXPECT_EQ(layer->getWrongWayMinWidth(), 560);
}

TEST_F(Fixture, lef58_mustjoinallports)
{
  const char* libname = "gscl45nm.lef";
  loadTechAndLib("tech", libname, prefix + "data/gscl45nm.lef");

  odb::dbLib* dbLib = db_->findLib(libname);

  updateLib(dbLib, prefix + "data/lef58_mustjoinallports.lef");

  odb::dbMaster* master = db_->findMaster("my_cell");
  EXPECT_TRUE(master);
  odb::dbMTerm* mterm = master->findMTerm("A");
  EXPECT_TRUE(mterm);

  EXPECT_TRUE(mterm->isMustJoinAllPorts());
}

TEST_F(Fixture, TestLef58AntennaGatePlusDiff)
{
  const char* libname = "lef58_antennagateplusdiff.lef";
  loadTechAndLib(
      "tech", libname, prefix + "data/lef58_antennagateplusdiff.lef");

  dbTech* tech = db_->getTech();
  auto layer = tech->findLayer("metal1");
  EXPECT_TRUE(layer);

  auto rule1 = layer->getDefaultAntennaRule();
  EXPECT_TRUE(rule1);
  EXPECT_EQ(rule1->getGatePlusDiffFactor(), 0.5);

  auto rule2 = layer->getOxide2AntennaRule();
  EXPECT_TRUE(rule2);
  auto pwl = rule2->getGatePlusDiffPWL();
  EXPECT_EQ(pwl.indices.size(), 2);
  EXPECT_EQ(pwl.indices[0], 1.0);
  EXPECT_EQ(pwl.ratios[0], 2.0);
  EXPECT_EQ(pwl.indices[1], 3.0);
  EXPECT_EQ(pwl.ratios[1], 4.0);
}

// Regression test for issue #10668: a CELLEDGESPACINGTABLE EDGETYPE group name
// that is numeric or a single character (e.g. "1") must parse correctly and
// must not trigger ODB-0299 (parse mismatch).
TEST_F(Fixture, TestLef58CellEdgeSpacingNumericEdgeType)
{
  const char* libname = "lef58_celledgespacing_numeric.lef";
  loadTechAndLib(
      "tech", libname, prefix + "data/lef58_celledgespacing_numeric.lef");

  dbTech* tech = db_->getTech();
  auto cell_edge_spacing_tbl = tech->getCellEdgeSpacingTable();
  // All three entries must be parsed (numeric, mixed numeric/alpha, and alpha).
  EXPECT_EQ(cell_edge_spacing_tbl.size(), 3);

  auto it = cell_edge_spacing_tbl.begin();
  auto edge_spc = *it;
  EXPECT_EQ(edge_spc->getFirstEdgeType(), "1");
  EXPECT_EQ(edge_spc->getSecondEdgeType(), "1");
  EXPECT_EQ(edge_spc->getSpacing(), 0.4 * 1000);

  edge_spc = *(++it);
  EXPECT_EQ(edge_spc->getFirstEdgeType(), "1");
  EXPECT_EQ(edge_spc->getSecondEdgeType(), "G2");
  EXPECT_EQ(edge_spc->getSpacing(), 0.2 * 1000);

  // Alpha/multi-char group names (the pre-existing form) must still work.
  edge_spc = *(++it);
  EXPECT_EQ(edge_spc->getFirstEdgeType(), "G1");
  EXPECT_EQ(edge_spc->getSecondEdgeType(), "G1");
  EXPECT_EQ(edge_spc->getSpacing(), 0.1 * 1000);
}

// Regression test for LEF58_EDGETYPE on macros: an edge type name that is
// numeric (e.g. "2") must parse correctly and must not trigger ODB-0299
// (parse mismatch).
TEST_F(Fixture, TestLef58MacroNumericEdgeType)
{
  const char* libname = "lef58_macro_edgetype_numeric.lef";
  loadTechAndLib(
      "tech", libname, prefix + "data/lef58_macro_edgetype_numeric.lef");

  odb::dbMaster* master = db_->findMaster("CELL_NUMERIC_EDGE");
  ASSERT_NE(master, nullptr);
  ASSERT_EQ(master->getEdgeTypes().size(), 4);

  auto it = master->getEdgeTypes().begin();
  EXPECT_EQ((*it)->getEdgeDir(), odb::dbMasterEdgeType::EdgeDir::LEFT);
  EXPECT_EQ((*it)->getEdgeType(), "2");

  ++it;
  EXPECT_EQ((*it)->getEdgeDir(), odb::dbMasterEdgeType::EdgeDir::RIGHT);
  EXPECT_EQ((*it)->getEdgeType(), "2");

  // Alpha names and trailing options must still work after the numeric fix.
  ++it;
  EXPECT_EQ((*it)->getEdgeDir(), odb::dbMasterEdgeType::EdgeDir::TOP);
  EXPECT_EQ((*it)->getEdgeType(), "G2");
  EXPECT_EQ((*it)->getRangeBegin(), 500);
  EXPECT_EQ((*it)->getRangeEnd(), 1500);

  ++it;
  EXPECT_EQ((*it)->getEdgeDir(), odb::dbMasterEdgeType::EdgeDir::BOTTOM);
  EXPECT_EQ((*it)->getEdgeType(), "TYPE1");
}

// Regression test for issue #4252: LEF58_MINWIDTH with WRONGDIRECTION and
// trailing whitespace after the terminating semicolon must parse without
// warnings.
TEST_F(Fixture, TestLef58MinWidthWrongDirectionTrailingSpace)
{
  const char* libname = "lef58_minwidth_wrongdirection.lef";
  loadTechAndLib(
      "tech", libname, prefix + "data/lef58_minwidth_wrongdirection.lef");

  dbTech* tech = db_->getTech();
  auto layer = tech->findLayer("M4");
  ASSERT_NE(layer, nullptr);

  auto* str_prop = dbStringProperty::find(layer, "LEF58_MINWIDTH");
  ASSERT_NE(str_prop, nullptr);
  EXPECT_EQ(str_prop->getValue(), "\n    MINWIDTH 1.0 WRONGDIRECTION ; ");

  EXPECT_EQ(layer->getWrongWayMinWidth(), 1000);
  EXPECT_EQ(logger_.getWarningCount(), 0);
}

TEST_F(Fixture, TestLef58SpacingTablePrlMultipleStatements)
{
  const char* libname = "lef58_spacingtable_prl_multi.lef";
  loadTechAndLib(
      "tech", libname, prefix + "data/lef58_spacingtable_prl_multi.lef");

  dbTech* tech = db_->getTech();

  std::vector<int> width;
  std::vector<int> length;
  std::vector<std::vector<int>> spacing_tbl;
  std::map<unsigned int, std::pair<int, int>> within;

  // Both tables in a single property are kept.
  auto layer = tech->findLayer("M1");
  ASSERT_NE(layer, nullptr);
  auto rules = layer->getTechLayerSpacingTablePrlRules();
  ASSERT_EQ(rules.size(), 2);
  auto rule_itr = rules.begin();
  auto rule = *rule_itr;
  EXPECT_TRUE(rule->isSameMask());
  rule->getTable(width, length, spacing_tbl, within);
  EXPECT_EQ(width, std::vector<int>({0, 100}));
  EXPECT_EQ(length, std::vector<int>({-10, 0, 100}));
  EXPECT_EQ(spacing_tbl,
            std::vector<std::vector<int>>({{60, 70, 70}, {60, 70, 90}}));
  rule = *(++rule_itr);
  EXPECT_FALSE(rule->isSameMask());
  // getTable appends to its outputs.
  width.clear();
  length.clear();
  spacing_tbl.clear();
  within.clear();
  rule->getTable(width, length, spacing_tbl, within);
  EXPECT_EQ(width, std::vector<int>({0, 100}));
  EXPECT_EQ(length, std::vector<int>({0, 100}));
  EXPECT_EQ(spacing_tbl, std::vector<std::vector<int>>({{40, 40}, {40, 90}}));

  // A table with the wrong shape drops every table of that property.
  layer = tech->findLayer("M2");
  ASSERT_NE(layer, nullptr);
  EXPECT_EQ(layer->getTechLayerSpacingTablePrlRules().size(), 0);

  // So does a statement that does not parse.
  layer = tech->findLayer("M3");
  ASSERT_NE(layer, nullptr);
  EXPECT_EQ(layer->getTechLayerSpacingTablePrlRules().size(), 0);
  EXPECT_EQ(logger_.getWarningCount(), 2);
}

// Exercises dbTechLayerCutEnclosureTableDefRule directly through its C++ API
// (no LEF parsing involved). This class is not populated from LEF yet --
// storing parsed LEF58_ENCLOSURETABLE data into it is a separate follow-up
// change.
TEST_F(Fixture, TestEnclosureTableDefRuleApi)
{
  dbTech* tech = dbTech::create(db_.get(), "tech");
  dbTechLayer* layer = dbTechLayer::create(tech, "V1", dbTechLayerType::CUT);
  dbTechLayerCutClassRule* cutClass
      = dbTechLayerCutClassRule::create(layer, "cls1");

  dbTechLayerCutEnclosureTableDefRule* rule
      = dbTechLayerCutEnclosureTableDefRule::create(layer);
  EXPECT_EQ(rule->getCutClass(), nullptr);

  rule->setCutClass(cutClass);
  EXPECT_EQ(rule->getCutClass(), cutClass);

  rule->addDefaultRow({dbCutEnclosureAboveBelow::kBoth, 40, 40, 60, 60});
  rule->addWidthRow({300, dbCutEnclosureAboveBelow::kAbove, 20, 20, 40, 40});
  rule->addWidthRow({300, dbCutEnclosureAboveBelow::kBelow, 50, 60, 0, 0});

  std::vector<dbTechLayerCutEnclosureTableDefRule::DefaultRow> defaultRows;
  rule->getDefaultRows(defaultRows);
  ASSERT_EQ(defaultRows.size(), 1);
  EXPECT_EQ(defaultRows[0].above_below, dbCutEnclosureAboveBelow::kBoth);
  EXPECT_EQ(defaultRows[0].overhang1, 40);
  EXPECT_EQ(defaultRows[0].overhang2, 40);
  EXPECT_EQ(defaultRows[0].overhang3, 60);
  EXPECT_EQ(defaultRows[0].overhang4, 60);

  std::vector<dbTechLayerCutEnclosureTableDefRule::WidthRow> widthRows;
  rule->getWidthRows(widthRows);
  ASSERT_EQ(widthRows.size(), 2);
  EXPECT_EQ(widthRows[0].width, 300);
  EXPECT_EQ(widthRows[0].above_below, dbCutEnclosureAboveBelow::kAbove);
  EXPECT_EQ(widthRows[0].overhang1, 20);
  EXPECT_EQ(widthRows[0].overhang2, 20);
  EXPECT_EQ(widthRows[0].overhang3, 40);
  EXPECT_EQ(widthRows[0].overhang4, 40);
  EXPECT_EQ(widthRows[1].width, 300);
  EXPECT_EQ(widthRows[1].above_below, dbCutEnclosureAboveBelow::kBelow);
  EXPECT_EQ(widthRows[1].overhang1, 50);
  EXPECT_EQ(widthRows[1].overhang2, 60);
  EXPECT_EQ(widthRows[1].overhang3, 0);
  EXPECT_EQ(widthRows[1].overhang4, 0);

  auto rules = layer->getTechLayerCutEnclosureTableDefRules();
  EXPECT_EQ(rules.size(), 1);
  EXPECT_EQ(*rules.begin(), rule);

  // Round-trip through serialization: the custom stream operators for
  // DefaultRow/WidthRow are hand-written, not generated, so exercise them
  // directly rather than relying on in-memory checks alone.
  std::filesystem::create_directory("results");
  std::string rw_path = "results/TestEnclosureTableDefRuleApiRW";

  std::ofstream write;
  write.exceptions(std::ifstream::failbit | std::ifstream::badbit
                   | std::ios::eofbit);
  write.open(rw_path, std::ios::binary);
  db_->write(write);

  std::ifstream read;
  read.exceptions(std::ifstream::failbit | std::ifstream::badbit
                  | std::ios::eofbit);
  read.open(rw_path, std::ios::binary);

  dbDatabase* db2 = dbDatabase::create();
  db2->setLogger(&logger_);
  db2->read(read);

  dbTechLayer* layer2 = db2->getTech()->findLayer("V1");
  auto rules2 = layer2->getTechLayerCutEnclosureTableDefRules();
  ASSERT_EQ(rules2.size(), 1);
  dbTechLayerCutEnclosureTableDefRule* rule2 = *rules2.begin();
  EXPECT_STREQ(rule2->getCutClass()->getName(), "cls1");

  std::vector<dbTechLayerCutEnclosureTableDefRule::DefaultRow> defaultRows2;
  rule2->getDefaultRows(defaultRows2);
  ASSERT_EQ(defaultRows2.size(), 1);
  EXPECT_EQ(defaultRows2[0].above_below, dbCutEnclosureAboveBelow::kBoth);
  EXPECT_EQ(defaultRows2[0].overhang1, 40);
  EXPECT_EQ(defaultRows2[0].overhang2, 40);
  EXPECT_EQ(defaultRows2[0].overhang3, 60);
  EXPECT_EQ(defaultRows2[0].overhang4, 60);

  std::vector<dbTechLayerCutEnclosureTableDefRule::WidthRow> widthRows2;
  rule2->getWidthRows(widthRows2);
  ASSERT_EQ(widthRows2.size(), 2);
  EXPECT_EQ(widthRows2[0].width, 300);
  EXPECT_EQ(widthRows2[0].above_below, dbCutEnclosureAboveBelow::kAbove);
  EXPECT_EQ(widthRows2[0].overhang1, 20);
  EXPECT_EQ(widthRows2[0].overhang2, 20);
  EXPECT_EQ(widthRows2[0].overhang3, 40);
  EXPECT_EQ(widthRows2[0].overhang4, 40);
  EXPECT_EQ(widthRows2[1].width, 300);
  EXPECT_EQ(widthRows2[1].above_below, dbCutEnclosureAboveBelow::kBelow);
  EXPECT_EQ(widthRows2[1].overhang1, 50);
  EXPECT_EQ(widthRows2[1].overhang2, 60);
  EXPECT_EQ(widthRows2[1].overhang3, 0);
  EXPECT_EQ(widthRows2[1].overhang4, 0);

  dbTechLayerCutEnclosureTableDefRule::destroy(rule);
  EXPECT_EQ(layer->getTechLayerCutEnclosureTableDefRules().size(), 0);
}

TEST_F(Fixture, TestLef58VoltageSpacingMultipleStatements)
{
  const char* libname = "lef58_voltagespacing_multi.lef";
  loadTechAndLib(
      "tech", libname, prefix + "data/lef58_voltagespacing_multi.lef");

  dbTech* tech = db_->getTech();

  // Both statements in a single property are kept.
  auto layer = tech->findLayer("M1");
  ASSERT_NE(layer, nullptr);
  auto voltage_spacings = layer->getTechLayerVoltageSpacings();
  ASSERT_EQ(voltage_spacings.size(), 2);
  auto voltage_spacing_itr = voltage_spacings.begin();
  auto voltage_spacing = *voltage_spacing_itr;
  EXPECT_FALSE(voltage_spacing->isTocutAbove());
  EXPECT_FALSE(voltage_spacing->isTocutBelow());
  auto voltage_table = voltage_spacing->getTable();
  EXPECT_EQ(voltage_table.size(), 2);
  EXPECT_EQ(voltage_table.at(1.2), 75);
  EXPECT_EQ(voltage_table.at(3.3), 150);
  voltage_spacing = *(++voltage_spacing_itr);
  EXPECT_TRUE(voltage_spacing->isTocutAbove());
  EXPECT_FALSE(voltage_spacing->isTocutBelow());
  voltage_table = voltage_spacing->getTable();
  EXPECT_EQ(voltage_table.size(), 2);
  EXPECT_EQ(voltage_table.at(1.2), 80);
  EXPECT_EQ(voltage_table.at(5.0), 300);

  // A malformed statement drops every statement of that property.
  layer = tech->findLayer("M2");
  ASSERT_NE(layer, nullptr);
  EXPECT_EQ(layer->getTechLayerVoltageSpacings().size(), 0);
  EXPECT_EQ(logger_.getWarningCount(), 1);
}

TEST_F(Fixture, TestImplantMinWidthFromWidth)
{
  loadTechAndLib("tech",
                 "lef58_implant_rules.lef",
                 prefix + "data/lef58_implant_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbTechLayer* layer = db_->getTech()->findLayer("IMP1");
  ASSERT_NE(layer, nullptr);
  EXPECT_EQ(layer->getType(), dbTechLayerType::IMPLANT);
  EXPECT_EQ(layer->getWidth(), 3.5 * 1000);
  EXPECT_EQ(layer->getMinWidth(), 3.5 * 1000);
  EXPECT_EQ(layer->getSpacing(), 1.5 * 1000);
}

TEST_F(Fixture, TestLef58MinStepImplant)
{
  loadTechAndLib("tech",
                 "lef58_implant_rules.lef",
                 prefix + "data/lef58_implant_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbTechLayer* layer = db_->getTech()->findLayer("IMP1");
  ASSERT_NE(layer, nullptr);

  auto min_step_rules = layer->getTechLayerMinStepRules();
  ASSERT_EQ(min_step_rules.size(), 1);
  dbTechLayerMinStepRule* r = *min_step_rules.begin();
  EXPECT_EQ(r->getMinStepLength(), 4.8 * 1000);
  EXPECT_TRUE(r->isMinAdjLength1Valid());
  EXPECT_EQ(r->getMinAdjLength1(), 2.4 * 1000);
}

TEST_F(Fixture, TestLef58CornerSpacingImplant)
{
  loadTechAndLib("tech",
                 "lef58_implant_rules.lef",
                 prefix + "data/lef58_implant_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbTechLayer* layer = db_->getTech()->findLayer("IMP1");
  ASSERT_NE(layer, nullptr);

  auto corner_rules = layer->getTechLayerCornerSpacingRules();
  ASSERT_EQ(corner_rules.size(), 2);
  auto cs_it = corner_rules.begin();
  {
    dbTechLayerCornerSpacingRule* r = *cs_it++;
    EXPECT_TRUE(r->isAlignedOnly());
    EXPECT_TRUE(r->isCheckImplantGroupOnly());
    std::vector<std::pair<int, int>> spc;
    r->getSpacingTable(spc);
    ASSERT_EQ(spc.size(), 1);
    EXPECT_EQ(spc[0].first, 3.8 * 1000);
  }
  {
    dbTechLayerCornerSpacingRule* r = *cs_it++;
    EXPECT_TRUE(r->isAlignedOnly());
    EXPECT_FALSE(r->isCheckImplantGroupOnly());
    std::vector<std::pair<int, int>> spc;
    r->getSpacingTable(spc);
    ASSERT_EQ(spc.size(), 1);
    EXPECT_EQ(spc[0].first, 2.2 * 1000);
  }
}

TEST_F(Fixture, TestLef58MaxSpacingImplant)
{
  loadTechAndLib("tech",
                 "lef58_implant_rules.lef",
                 prefix + "data/lef58_implant_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbTechLayer* layer = db_->getTech()->findLayer("IMP1");
  ASSERT_NE(layer, nullptr);

  auto max_spc_rules = layer->getTechLayerMaxSpacingRules();
  ASSERT_EQ(max_spc_rules.size(), 1);
  dbTechLayerMaxSpacingRule* r = *max_spc_rules.begin();
  EXPECT_EQ(r->getMaxSpacing(), 9.5 * 1000);
  EXPECT_EQ(r->getWidth(), 4.2 * 1000);
  EXPECT_EQ(r->getLength(), 3.1 * 1000);
}

TEST_F(Fixture, TestLef58MinEnclosedAreaImplant)
{
  loadTechAndLib("tech",
                 "lef58_implant_rules.lef",
                 prefix + "data/lef58_implant_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbTechLayer* layer = db_->getTech()->findLayer("IMP1");
  ASSERT_NE(layer, nullptr);

  auto min_enc_rules = layer->getMinEncRules();
  ASSERT_EQ(min_enc_rules.size(), 2);
  auto me_it = min_enc_rules.begin();
  {
    dbTechMinEncRule* r = *me_it++;
    int64_t area = 0;
    EXPECT_TRUE(r->getEnclosure(area));
    EXPECT_EQ(area, 18.0 * 1000 * 1000);
    uint32_t width = 0;
    EXPECT_FALSE(r->getEnclosureWidth(width));
  }
  {
    dbTechMinEncRule* r = *me_it++;
    int64_t area = 0;
    EXPECT_TRUE(r->getEnclosure(area));
    EXPECT_EQ(area, 14.5 * 1000 * 1000);
    uint32_t width = 0;
    EXPECT_TRUE(r->getEnclosureWidth(width));
    EXPECT_EQ(width, 2.8 * 1000);
  }
}

TEST_F(Fixture, TestLef58ImplantWidth)
{
  loadTechAndLib("tech",
                 "lef58_implant_rules.lef",
                 prefix + "data/lef58_implant_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbTechLayer* layer = db_->getTech()->findLayer("IMP1");
  ASSERT_NE(layer, nullptr);

  auto width_rules = layer->getTechLayerImplantWidthRules();
  ASSERT_EQ(width_rules.size(), 5);
  auto w_it = width_rules.begin();
  {
    dbTechLayerImplantWidthRule* r = *w_it++;
    EXPECT_EQ(r->getMinWidth(), 3.6 * 1000);
    ASSERT_NE(r->getSecondLayer(), nullptr);
    EXPECT_EQ(r->getSecondLayer()->getName(), "IMP2");
    EXPECT_FALSE(r->isLayerAny());
    EXPECT_TRUE(r->isZeroPrl());
    EXPECT_EQ(r->getCheckImplantGroup(), "GRP1");
  }
  {
    dbTechLayerImplantWidthRule* r = *w_it++;
    EXPECT_EQ(r->getMinWidth(), 2.7 * 1000);
    std::vector<dbTechLayer*> within = r->getWithinLayers();
    ASSERT_EQ(within.size(), 1);
    ASSERT_NE(within[0], nullptr);
    EXPECT_EQ(within[0]->getName(), "SUB_A");
  }
  {
    dbTechLayerImplantWidthRule* r = *w_it++;
    EXPECT_EQ(r->getMinWidth(), 4.4 * 1000);
    EXPECT_EQ(r->getCellHeight(), 8.8 * 1000);
    ASSERT_NE(r->getSecondLayer(), nullptr);
    EXPECT_EQ(r->getSecondLayer()->getName(), "SUB_B");
    EXPECT_FALSE(r->isLayerAny());
  }
  {
    dbTechLayerImplantWidthRule* r = *w_it++;
    EXPECT_EQ(r->getMinWidth(), 1.9 * 1000);
    EXPECT_EQ(r->getSecondLayer(), nullptr);
    EXPECT_FALSE(r->isLayerAny());
    EXPECT_TRUE(r->isZeroPrl());
    EXPECT_EQ(r->getMaxWidth(), 7.2 * 1000);
    EXPECT_TRUE(r->isExceptCornerTouch());
    EXPECT_EQ(r->getLength(), 5.1 * 1000);
  }
  {
    dbTechLayerImplantWidthRule* r = *w_it++;
    EXPECT_EQ(r->getMinWidth(), 2.1 * 1000);
    EXPECT_EQ(r->getSecondLayer(), nullptr);
    EXPECT_TRUE(r->isLayerAny());
    EXPECT_FALSE(r->isZeroPrl());
    EXPECT_EQ(r->getMaxWidth(), 6.4 * 1000);
    EXPECT_FALSE(r->isExceptCornerTouch());
    EXPECT_EQ(r->getLength(), 4.3 * 1000);
  }
}

TEST_F(Fixture, TestLef58ImplantSpacing)
{
  loadTechAndLib("tech",
                 "lef58_implant_rules.lef",
                 prefix + "data/lef58_implant_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbTechLayer* layer = db_->getTech()->findLayer("IMP1");
  ASSERT_NE(layer, nullptr);

  auto spc_rules = layer->getTechLayerImplantSpacingRules();
  ASSERT_EQ(spc_rules.size(), 3);
  auto spc_it = spc_rules.begin();
  {
    dbTechLayerImplantSpacingRule* r = *spc_it++;
    EXPECT_EQ(r->getMinSpacing(), 1.2 * 1000);
    EXPECT_EQ(r->getSecondLayer(), nullptr);
    EXPECT_TRUE(r->isVertical());
    EXPECT_FALSE(r->isHorizontal());
    EXPECT_TRUE(r->isPrlValid());
    EXPECT_EQ(r->getPrl(), -0.8 * 1000);
    std::vector<dbTechLayer*> ilayers = r->getIntersectLayers();
    ASSERT_EQ(ilayers.size(), 2);
    ASSERT_NE(ilayers[0], nullptr);
    ASSERT_NE(ilayers[1], nullptr);
    EXPECT_EQ(ilayers[0]->getName(), "IMP2");
    EXPECT_EQ(ilayers[1]->getName(), "IMP3");
  }
  {
    dbTechLayerImplantSpacingRule* r = *spc_it++;
    EXPECT_EQ(r->getMinSpacing(), 2.3 * 1000);
    EXPECT_EQ(r->getSecondLayer(), nullptr);
    EXPECT_TRUE(r->isHorizontal());
    EXPECT_FALSE(r->isVertical());
    EXPECT_FALSE(r->isPrlValid());
    std::vector<dbTechLayer*> ilayers = r->getIntersectLayers();
    ASSERT_EQ(ilayers.size(), 2);
    ASSERT_NE(ilayers[0], nullptr);
    ASSERT_NE(ilayers[1], nullptr);
    EXPECT_EQ(ilayers[0]->getName(), "IMP2");
    EXPECT_EQ(ilayers[1]->getName(), "IMP3");
  }
  {
    dbTechLayerImplantSpacingRule* r = *spc_it++;
    EXPECT_EQ(r->getMinSpacing(), 3.4 * 1000);
    ASSERT_NE(r->getSecondLayer(), nullptr);
    EXPECT_EQ(r->getSecondLayer()->getName(), "IMP2");
    EXPECT_TRUE(r->isHorizontal());
    EXPECT_TRUE(r->isPrlValid());
    EXPECT_EQ(r->getPrl(), 0.7 * 1000);
    EXPECT_TRUE(r->isExceptAbutted());
    EXPECT_TRUE(r->isExceptCornerTouch());
    EXPECT_EQ(r->getLength(), 5.6 * 1000);
  }
}

TEST_F(Fixture, TestLef58CoreEdgeLength)
{
  loadTechAndLib("tech",
                 "lef58_implant_rules.lef",
                 prefix + "data/lef58_implant_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  dbTechLayer* layer = db_->getTech()->findLayer("IMP1");
  ASSERT_NE(layer, nullptr);

  auto core_edge_rules = layer->getTechLayerCoreEdgeLengthRules();
  ASSERT_EQ(core_edge_rules.size(), 4);
  auto ce_it = core_edge_rules.begin();
  {
    dbTechLayerCoreEdgeLengthRule* r = *ce_it++;
    EXPECT_EQ(r->getMinLength(), 4.5 * 1000);
    EXPECT_EQ(r->getMaxLength(), 0);
    std::vector<int> edge_lens;
    std::vector<int> adj_lens;
    std::vector<int> exacts;
    r->getExceptAdjacentEdgeLengths(edge_lens);
    r->getExceptAdjacentLengths(adj_lens);
    r->getExceptAdjacentExact(exacts);
    ASSERT_EQ(edge_lens.size(), 2);
    ASSERT_EQ(adj_lens.size(), 2);
    ASSERT_EQ(exacts.size(), 2);
    EXPECT_EQ(edge_lens[0], 3.2 * 1000);
    EXPECT_EQ(adj_lens[0], 1.8 * 1000);
    EXPECT_EQ(exacts[0], 1);
    EXPECT_EQ(edge_lens[1], 2.6 * 1000);
    EXPECT_EQ(adj_lens[1], 1.4 * 1000);
    EXPECT_EQ(exacts[1], 0);
  }
  {
    dbTechLayerCoreEdgeLengthRule* r = *ce_it++;
    EXPECT_EQ(r->getMinLength(), 5.5 * 1000);
    std::vector<dbTechLayer*> within = r->getWithinLayers();
    ASSERT_EQ(within.size(), 2);
    ASSERT_NE(within[0], nullptr);
    ASSERT_NE(within[1], nullptr);
    EXPECT_EQ(within[0]->getName(), "SUB_A");
    EXPECT_EQ(within[1]->getName(), "SUB_B");
  }
  {
    dbTechLayerCoreEdgeLengthRule* r = *ce_it++;
    EXPECT_EQ(r->getMinLength(), 6.5 * 1000);
    std::vector<dbTechLayer*> except_layers = r->getExceptLayers();
    ASSERT_EQ(except_layers.size(), 1);
    ASSERT_NE(except_layers[0], nullptr);
    EXPECT_EQ(except_layers[0]->getName(), "EX_LAYER");
  }
  {
    dbTechLayerCoreEdgeLengthRule* r = *ce_it++;
    EXPECT_EQ(r->getMinLength(), 2.5 * 1000);
    EXPECT_EQ(r->getMaxLength(), 45.0 * 1000);
  }
}

// Runs check on the database of lib as loaded, on a copy read back from an
// .odb file and on a copy read back from the LEF that lefout writes.
static void checkWithRoundTrips(dbLib* lib,
                                utl::Logger* logger,
                                const std::string& name,
                                const std::function<void(dbDatabase*)>& check)
{
  dbDatabase* db = lib->getDb();
  check(db);

  std::filesystem::create_directory("results");
  const std::string odb_path = "results/" + name + ".odb";
  {
    std::ofstream out(odb_path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    db->write(out);
  }
  {
    dbDatabase* db2 = dbDatabase::create();
    db2->setLogger(logger);
    std::ifstream in(odb_path, std::ios::binary);
    ASSERT_TRUE(in.is_open());
    db2->read(in);
    check(db2);
    dbDatabase::destroy(db2);
  }

  const std::string lef_path = "results/" + name + ".lef";
  {
    std::ofstream out(lef_path);
    ASSERT_TRUE(out.is_open());
    lefout writer(logger, out);
    writer.writeTechAndLib(lib);
  }
  {
    dbDatabase* db3 = dbDatabase::create();
    db3->setLogger(logger);
    lefin reader(db3, logger, false);
    ASSERT_NE(reader.createTechAndLib("tech", "roundtrip", lef_path.c_str()),
              nullptr);
    check(db3);
    dbDatabase::destroy(db3);
  }
}

TEST_F(Fixture, TestLef58ClassTapWallTapType)
{
  dbLib* lib = loadTechAndLib("tech",
                              "lef58_floorplan_rules.lef",
                              prefix + "data/lef58_floorplan_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  checkWithRoundTrips(
      lib, &logger_, "TestLef58ClassTapWallTapType", [](dbDatabase* db) {
        dbMaster* tap = db->findMaster("WELLTAP_NW");
        ASSERT_NE(tap, nullptr);
        EXPECT_EQ(tap->getType(), dbMasterType::CORE_WELLTAP);
        EXPECT_FALSE(tap->isTapWall());
        EXPECT_EQ(tap->getTapType(), "TAPTYPE_NW");

        dbMaster* wall = db->findMaster("WALL_FILL");
        ASSERT_NE(wall, nullptr);
        EXPECT_EQ(wall->getType(), dbMasterType::CORE_WELLTAP);
        EXPECT_TRUE(wall->isTapWall());
        EXPECT_TRUE(wall->getTapType().empty());

        dbMaster* endcap = db->findMaster("ENDCAP_BOTTOM_TAP");
        ASSERT_NE(endcap, nullptr);
        EXPECT_EQ(endcap->getType(), dbMasterType::ENDCAP_LEF58_BOTTOMEDGE);
        EXPECT_TRUE(endcap->isTapWall());
        EXPECT_EQ(endcap->getTapType(), "TAPTYPE_ENDCAP_BOTTOM");
      });

  // Malformed statements (including missing separator after TAPTYPE) leave
  // the master unchanged, and CRLF line endings do not pollute TAPTYPE.
  const std::string extra_lef = "results/TestLef58ClassExtra.lef";
  std::ofstream(extra_lef, std::ios::binary)
      << "VERSION 5.8 ;\r\n"
      << "PROPERTYDEFINITIONS\r\n"
      << "  MACRO LEF58_CLASS STRING ;\r\n"
      << "END PROPERTYDEFINITIONS\r\n"
      << "MACRO BAD_TAP\r\n"
      << "  CLASS CORE ;\r\n"
      << "  PROPERTY LEF58_CLASS \"CLASS CORE WELLTAP TAPWALL BOGUS ;\" ;\r\n"
      << "END BAD_TAP\r\n"
      << "MACRO BAD_TAP_CONCAT\r\n"
      << "  CLASS CORE ;\r\n"
      << "  PROPERTY LEF58_CLASS \"CLASS CORE WELLTAP TAPTYPEFOO ;\" ;\r\n"
      << "END BAD_TAP_CONCAT\r\n"
      << "MACRO CRLF_TAP\r\n"
      << "  CLASS CORE ;\r\n"
      << "  PROPERTY LEF58_CLASS \"CLASS CORE WELLTAP TAPTYPE TAP_CRLF\r\n;\" "
         ";\r\n"
      << "END CRLF_TAP\r\n"
      << "END LIBRARY\r\n";
  const int warns_before = logger_.getWarningCount();
  lefin reader(db_.get(), &logger_, false);
  EXPECT_TRUE(reader.updateLib(lib, extra_lef.c_str()));
  EXPECT_EQ(logger_.getWarningCount(), warns_before + 2);
  for (const char* name : {"BAD_TAP", "BAD_TAP_CONCAT"}) {
    dbMaster* bad = db_->findMaster(name);
    ASSERT_NE(bad, nullptr);
    EXPECT_EQ(bad->getType(), dbMasterType::CORE);
    EXPECT_FALSE(bad->isTapWall());
    EXPECT_TRUE(bad->getTapType().empty());
  }
  dbMaster* crlf = db_->findMaster("CRLF_TAP");
  ASSERT_NE(crlf, nullptr);
  EXPECT_EQ(crlf->getType(), dbMasterType::CORE_WELLTAP);
  EXPECT_EQ(crlf->getTapType(), "TAP_CRLF");
}

TEST_F(Fixture, TestLef58TapCenterOffset)
{
  dbLib* lib = loadTechAndLib("tech",
                              "lef58_floorplan_rules.lef",
                              prefix + "data/lef58_floorplan_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  checkWithRoundTrips(
      lib, &logger_, "TestLef58TapCenterOffset", [](dbDatabase* db) {
        dbMaster* tap = db->findMaster("WELLTAP_NW");
        ASSERT_NE(tap, nullptr);
        ASSERT_EQ(tap->getTapCenterOffsets().size(), 4);
        // {left, right} of half rows 1 to 4
        const std::pair<int, int> expected[]
            = {{-100, 200}, {50, 300}, {0, 150}, {-50, 20}};
        for (int half_row = 1; half_row <= 4; ++half_row) {
          dbMasterTapCenterOffset* offset = tap->findTapCenterOffset(half_row);
          ASSERT_NE(offset, nullptr);
          EXPECT_TRUE(offset->isLeftValid());
          EXPECT_TRUE(offset->isRightValid());
          EXPECT_EQ(offset->getLeftOffset(), expected[half_row - 1].first);
          EXPECT_EQ(offset->getRightOffset(), expected[half_row - 1].second);
        }

        dbMaster* wall = db->findMaster("WALL_FILL");
        ASSERT_NE(wall, nullptr);
        EXPECT_TRUE(wall->getTapCenterOffsets().empty());
      });

  // Duplicate side or a failing second sub-rule creates no offsets.
  const std::string bad_lef = "results/TestLef58TapCenterOffsetBad.lef";
  std::ofstream(bad_lef) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  MACRO LEF58_TAPCENTEROFFSET STRING ;
END PROPERTYDEFINITIONS
MACRO BAD_OFFSET
  CLASS CORE ;
  PROPERTY LEF58_TAPCENTEROFFSET
    "TAPCENTEROFFSET HALFROW 1 LEFT 0.01 HALFROW 1 LEFT 0.02 ;" ;
END BAD_OFFSET
MACRO BAD_OFFSET_MULTI
  CLASS CORE ;
  PROPERTY LEF58_TAPCENTEROFFSET
    "TAPCENTEROFFSET HALFROW 1 LEFT 0.01 ; TAPCENTEROFFSET HALFROW 0 LEFT 0.02 ;" ;
END BAD_OFFSET_MULTI
END LIBRARY
)";
  const int warns_before = logger_.getWarningCount();
  lefin reader(db_.get(), &logger_, false);
  EXPECT_TRUE(reader.updateLib(lib, bad_lef.c_str()));
  EXPECT_EQ(logger_.getWarningCount(), warns_before + 2);
  for (const char* name : {"BAD_OFFSET", "BAD_OFFSET_MULTI"}) {
    dbMaster* bad = db_->findMaster(name);
    ASSERT_NE(bad, nullptr);
    EXPECT_TRUE(bad->getTapCenterOffsets().empty());
  }
}

TEST_F(Fixture, TestLef58TapDistanceRule)
{
  dbLib* lib = loadTechAndLib("tech",
                              "lef58_floorplan_rules.lef",
                              prefix + "data/lef58_floorplan_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  checkWithRoundTrips(
      lib, &logger_, "TestLef58TapDistanceRule", [](dbDatabase* db) {
        dbTech* tech = db->getTech();
        ASSERT_EQ(tech->getTapDistanceRules().size(), 1);
        dbTechTapDistanceRule* rule = tech->findTapDistanceRule("TAP_RULE");
        ASSERT_NE(rule, nullptr);
        EXPECT_TRUE(rule->isDefaultDistanceValid());
        EXPECT_EQ(rule->getDefaultDistance(), 50000);

        dbTechLayer* layer_a = tech->findLayer("WELLDIST_A");
        dbTechLayer* layer_b = tech->findLayer("WELLDIST_B");
        ASSERT_NE(layer_a, nullptr);
        ASSERT_NE(layer_b, nullptr);
        const auto layer_dists = rule->getLayerDistances();
        ASSERT_EQ(layer_dists.size(), 2);
        EXPECT_EQ(layer_dists[0].first, layer_a);
        EXPECT_EQ(layer_dists[0].second, 5000);
        EXPECT_EQ(layer_dists[1].first, layer_b);
        EXPECT_EQ(layer_dists[1].second, 12500);

        // A layer without a LAYER clause gets the DEFAULT distance.
        int dist = 0;
        EXPECT_TRUE(rule->findLayerDistance(layer_b, dist));
        EXPECT_EQ(dist, 12500);
        EXPECT_TRUE(rule->findLayerDistance(tech->findLayer("M1"), dist));
        EXPECT_EQ(dist, 50000);
      });

  // Undefined layers and negative distances are rejected cleanly.
  const std::string bad_lef = "results/TestLef58TapDistanceRuleBad.lef";
  std::ofstream(bad_lef) << R"(VERSION 5.8 ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
PROPERTYDEFINITIONS
  LIBRARY LEF58_TAPDISTANCERULE STRING "
    TAPDISTANCERULE BAD_RULE DEFAULT 50 LAYER NO_SUCH_LAYER 5 ;
    TAPDISTANCERULE NEG_RULE DEFAULT -5 ;
  " ;
END PROPERTYDEFINITIONS
END LIBRARY
)";
  dbDatabase* bad_db = dbDatabase::create();
  bad_db->setLogger(&logger_);
  const int warns_before = logger_.getWarningCount();
  lefin reader(bad_db, &logger_, false);
  ASSERT_NE(reader.createTech("tech_bad", bad_lef.c_str()), nullptr);
  EXPECT_EQ(logger_.getWarningCount(), warns_before + 2);
  EXPECT_TRUE(bad_db->getTech()->getTapDistanceRules().empty());
  dbDatabase::destroy(bad_db);
}

TEST_F(Fixture, TestLef58TapDistance)
{
  dbLib* lib = loadTechAndLib("tech",
                              "lef58_floorplan_rules.lef",
                              prefix + "data/lef58_floorplan_rules.lef");
  EXPECT_EQ(logger_.getWarningCount(), 0);

  checkWithRoundTrips(
      lib, &logger_, "TestLef58TapDistance", [](dbDatabase* db) {
        dbTech* tech = db->getTech();
        ASSERT_EQ(tech->getTapDistances().size(), 2);

        dbTechTapDistance* tap = tech->findTapDistance("TAPTYPE_NW");
        ASSERT_NE(tap, nullptr);
        ASSERT_EQ(tap->getEntryCount(), 8);
        int idx = tap->findEntryIndex(1, dbTechTapDistance::LEFT);
        ASSERT_GE(idx, 0);
        EXPECT_TRUE(tap->isRule(idx));
        EXPECT_EQ(tap->getRuleName(idx), "TAP_RULE");
        EXPECT_EQ(tap->getTapDistanceRule(idx),
                  tech->findTapDistanceRule("TAP_RULE"));
        idx = tap->findEntryIndex(2, dbTechTapDistance::RIGHT);
        ASSERT_GE(idx, 0);
        EXPECT_FALSE(tap->isRule(idx));
        EXPECT_EQ(tap->getDistance(idx), 0);

        // The -1 and -2 keywords stay as they are; a distance is scaled to DBU.
        dbTechTapDistance* endcap
            = tech->findTapDistance("TAPTYPE_ENDCAP_BOTTOM");
        ASSERT_NE(endcap, nullptr);
        ASSERT_EQ(endcap->getEntryCount(), 8);
        idx = endcap->findEntryIndex(1, dbTechTapDistance::RIGHT);
        ASSERT_GE(idx, 0);
        EXPECT_EQ(endcap->getDistance(idx), dbTechTapDistance::kIsolated);
        idx = endcap->findEntryIndex(2, dbTechTapDistance::LEFT);
        ASSERT_GE(idx, 0);
        EXPECT_EQ(endcap->getDistance(idx), dbTechTapDistance::kBoundaryEnd);
        idx = endcap->findEntryIndex(4, dbTechTapDistance::RIGHT);
        ASSERT_GE(idx, 0);
        EXPECT_FALSE(endcap->isRule(idx));
        EXPECT_EQ(endcap->getDistance(idx), 12500);
      });

  // A second statement for a known TAPTYPE is ignored; a negative value other
  // than -1 and -2 is rejected with a warning.
  const std::string bad_lef = "results/TestLef58TapDistanceBad.lef";
  std::ofstream(bad_lef) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LIBRARY LEF58_TAPDISTANCE STRING "
    TAPDISTANCE HALFROW 1 LEFT -2 HALFROW 1 RIGHT 0 TAPTYPE TAPTYPE_NW ;
    TAPDISTANCE HALFROW 1 LEFT -3 HALFROW 1 RIGHT 0 TAPTYPE TAPTYPE_BAD ;
  " ;
END PROPERTYDEFINITIONS
END LIBRARY
)";
  const int warns_before = logger_.getWarningCount();
  lefin reader(db_.get(), &logger_, false);
  EXPECT_TRUE(reader.updateLib(lib, bad_lef.c_str()));
  EXPECT_EQ(logger_.getWarningCount(), warns_before + 1);
  dbTech* tech = db_->getTech();
  EXPECT_EQ(tech->getTapDistances().size(), 2);
  EXPECT_EQ(tech->findTapDistance("TAPTYPE_NW")->getEntryCount(), 8);
  EXPECT_EQ(tech->findTapDistance("TAPTYPE_BAD"), nullptr);
}

TEST_F(Fixture, TestLef58TapRulesBeforeUnits)
{
  const std::string lef_path = "results/TestLef58TapRulesBeforeUnits.lef";
  std::ofstream(lef_path) << R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  LAYER LEF58_TYPE STRING ;
  LIBRARY LEF58_TAPDISTANCERULE STRING "
    TAPDISTANCERULE TAP_RULE DEFAULT 50 LAYER WELLDIST_A 5 ;
  " ;
  LIBRARY LEF58_TAPDISTANCE STRING "
    TAPDISTANCE
      HALFROW 1 LEFT TAPDISTANCERULE TAP_RULE
      HALFROW 1 RIGHT 12.5
      TAPTYPE TAPTYPE_NW ;
  " ;
END PROPERTYDEFINITIONS
UNITS
  DATABASE MICRONS 2000 ;
END UNITS
LAYER WELLDIST_A
  TYPE MASTERSLICE ;
  PROPERTY LEF58_TYPE "TYPE WELLDISTANCE ;" ;
END WELLDIST_A
END LIBRARY
)";

  dbDatabase* db = dbDatabase::create();
  db->setLogger(&logger_);
  const int warns_before = logger_.getWarningCount();
  lefin reader(db, &logger_, false);
  dbTech* tech = reader.createTech("tech_2000", lef_path.c_str());
  ASSERT_NE(tech, nullptr);
  EXPECT_EQ(logger_.getWarningCount(), warns_before);
  EXPECT_EQ(tech->getDbUnitsPerMicron(), 2000);

  dbTechTapDistanceRule* rule = tech->findTapDistanceRule("TAP_RULE");
  ASSERT_NE(rule, nullptr);
  EXPECT_EQ(rule->getDefaultDistance(), 100000);
  int dist = 0;
  EXPECT_TRUE(rule->findLayerDistance(tech->findLayer("WELLDIST_A"), dist));
  EXPECT_EQ(dist, 10000);

  dbTechTapDistance* td = tech->findTapDistance("TAPTYPE_NW");
  ASSERT_NE(td, nullptr);
  const int idx = td->findEntryIndex(1, dbTechTapDistance::RIGHT);
  ASSERT_GE(idx, 0);
  EXPECT_FALSE(td->isRule(idx));
  EXPECT_EQ(td->getDistance(idx), 25000);
  dbDatabase::destroy(db);
}

}  // namespace odb

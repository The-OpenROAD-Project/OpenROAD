// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <string>

#include "boostParser.h"
#include "lefLayerPropParser.h"
#include "odb/db.h"
#include "odb/lefin.h"
#include "parserUtils.h"

namespace odb {

namespace {

bool parseSubRule(const std::string& s, dbTechLayer* layer, lefinReader* lefin)
{
  dbTechLayerBoundaryEolBlockageRule* rule
      = dbTechLayerBoundaryEolBlockageRule::create(layer);

  // PARALLEL, WITHIN and SPACING are one optional clause: all or none.
  qi::rule<std::string::const_iterator, space_type> RULE
      = (lit("BOUNDARYEOLBLOCKAGE") >> double_[dbdistSetter(
             &dbTechLayerBoundaryEolBlockageRule::setSize, rule, lefin)]
         >> lit("OFFSET") >> double_[dbdistSetter(
             &dbTechLayerBoundaryEolBlockageRule::setOffset, rule, lefin)]
         >> -(
             lit("PARALLEL") >> double_[([&](double v) {
               rule->setParallelValid(true);
               rule->setParLength(lefin->dbdist(v));
             })]
             >> lit("WITHIN") >> double_[dbdistSetter(
                 &dbTechLayerBoundaryEolBlockageRule::setParWithin,
                 rule,
                 lefin)]
             >> lit("SPACING") >> double_[dbdistSetter(
                 &dbTechLayerBoundaryEolBlockageRule::setSpacing, rule, lefin)])
         >> lit(";"));

  auto first = s.begin();
  auto last = s.end();
  const bool valid
      = qi::phrase_parse(first, last, RULE, space) && first == last
        && rule->getSize() >= 0 && rule->getOffset() >= 0
        && (!rule->isParallelValid()
            || (rule->getParLength() >= 0 && rule->getParWithin() >= 0
                && rule->getSpacing() >= 0));
  if (!valid) {
    dbTechLayerBoundaryEolBlockageRule::destroy(rule);
    return false;
  }
  return true;
}

}  // namespace

bool lefTechLayerBoundaryEolBlockageParser::parse(const std::string& s,
                                                  dbTechLayer* layer,
                                                  lefinReader* lefin)
{
  return parseAllRules(s, [&](const std::string& rule) {
    return parseSubRule(rule, layer, lefin);
  });
}

}  // namespace odb

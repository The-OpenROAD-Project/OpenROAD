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
  dbTechLayerBoundaryBlockageRule* rule
      = dbTechLayerBoundaryBlockageRule::create(layer);

  qi::rule<std::string::const_iterator, space_type> RULE
      = (lit("BOUNDARYBLOCKAGE") >> double_[dbdistSetter(
             &dbTechLayerBoundaryBlockageRule::setSize, rule, lefin)]
         >> lit(";"));

  auto first = s.begin();
  auto last = s.end();
  if (!qi::phrase_parse(first, last, RULE, space) || first != last
      || rule->getSize() < 0) {
    dbTechLayerBoundaryBlockageRule::destroy(rule);
    return false;
  }
  return true;
}

}  // namespace

bool lefTechLayerBoundaryBlockageParser::parse(const std::string& s,
                                               dbTechLayer* layer,
                                               lefinReader* lefin)
{
  return parseAllRules(s, [&](const std::string& rule) {
    return parseSubRule(rule, layer, lefin);
  });
}

}  // namespace odb

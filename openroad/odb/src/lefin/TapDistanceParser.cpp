// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "TapDistanceParser.h"

#include <cmath>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "boostParser.h"
#include "odb/db.h"
#include "odb/lefin.h"
#include "parserUtils.h"

namespace odb {

void TapDistanceParser::parse(const std::string& s)
{
  processRules(s, [this](const std::string& rule) {
    if (!parseSubRule(rule)) {
      lefin_->warning(
          299, "parse mismatch in property LEF58_TAPDISTANCE: \"{}\"", rule);
    }
  });
}

bool TapDistanceParser::parseSubRule(const std::string& s)
{
  struct HalfRowSpec
  {
    int half_row{0};
    dbTechTapDistance::Side side{dbTechTapDistance::LEFT};
    double val{0.0};
    std::string rule_name;
  };

  std::vector<HalfRowSpec> specs;
  HalfRowSpec cur;
  std::string tap_type;

  qi::rule<std::string::const_iterator, space_type> keyword
      = lexeme[(lit("HALFROW") | lit("LEFT") | lit("RIGHT")
                | lit("TAPDISTANCERULE") | lit("TAPTYPE"))
               >> !(char_ - space - ';')];

  qi::rule<std::string::const_iterator, std::string(), space_type> ident
      = lexeme[+(char_ - space - ';')] - keyword;

  qi::rule<std::string::const_iterator, space_type> SIDE
      = (lit("LEFT")[([&] { cur.side = dbTechTapDistance::LEFT; })]
         | lit("RIGHT")[([&] { cur.side = dbTechTapDistance::RIGHT; })]);

  qi::rule<std::string::const_iterator, space_type> VALUE
      = ((lit("TAPDISTANCERULE") >> ident[([&](const std::string& rname) {
            cur.val = 0.0;
            cur.rule_name = rname;
            specs.push_back(cur);
          })])
         | double_[([&](double v) {
             cur.val = v;
             cur.rule_name.clear();
             specs.push_back(cur);
           })]);

  qi::rule<std::string::const_iterator, space_type> CLAUSE
      = (lit("HALFROW") >> int_[([&](int hr) { cur.half_row = hr; })] >> SIDE
         >> VALUE);

  qi::rule<std::string::const_iterator, space_type> RULE
      = (lit("TAPDISTANCE") >> +CLAUSE >> lit("TAPTYPE")
         >> ident[([&](const std::string& tname) { tap_type = tname; })]
         >> lit(";"));

  auto first = s.begin();
  auto last = s.end();
  if (!qi::phrase_parse(first, last, RULE, space) || first != last) {
    return false;
  }

  std::set<std::pair<int, int>> seen;
  for (const HalfRowSpec& sp : specs) {
    if (sp.half_row <= 0
        || !seen.emplace(sp.half_row, static_cast<int>(sp.side)).second) {
      return false;
    }
    if (sp.rule_name.empty() && sp.val < 0.0
        && sp.val != static_cast<double>(dbTechTapDistance::kIsolated)
        && sp.val != static_cast<double>(dbTechTapDistance::kBoundaryEnd)) {
      return false;
    }
  }

  if (tech_->findTapDistance(tap_type) != nullptr) {
    return true;
  }

  dbTechTapDistance* td = dbTechTapDistance::create(tech_);
  td->setTapType(tap_type);
  for (const HalfRowSpec& sp : specs) {
    int dist_or_sentinel = 0;
    if (sp.rule_name.empty()) {
      dist_or_sentinel = (sp.val < 0.0) ? static_cast<int>(std::lround(sp.val))
                                        : lefin_->dbdist(sp.val);
    }
    td->addEntry(sp.half_row, sp.side, dist_or_sentinel, sp.rule_name);
  }

  return true;
}

}  // namespace odb

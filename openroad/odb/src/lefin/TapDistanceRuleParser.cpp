// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "TapDistanceRuleParser.h"

#include <set>
#include <string>
#include <utility>
#include <vector>

#include "boostParser.h"
#include "odb/db.h"
#include "odb/lefin.h"
#include "parserUtils.h"

namespace odb {

void TapDistanceRuleParser::parse(const std::string& s)
{
  processRules(s, [this](const std::string& rule) {
    if (!parseSubRule(rule)) {
      lefin_->warning(
          299,
          "parse mismatch in property LEF58_TAPDISTANCERULE: \"{}\"",
          rule);
    }
  });
}

bool TapDistanceRuleParser::parseSubRule(const std::string& s)
{
  std::string rule_name;
  bool has_default = false;
  bool duplicate_default = false;
  double default_val = 0.0;
  std::vector<std::pair<std::string, double>> layer_clauses;
  std::string cur_layer;

  qi::rule<std::string::const_iterator, space_type> keyword
      = lexeme[(lit("DEFAULT") | lit("LAYER")) >> !(char_ - space - ';')];

  qi::rule<std::string::const_iterator, std::string(), space_type> ident
      = lexeme[+(char_ - space - ';')] - keyword;

  qi::rule<std::string::const_iterator, space_type> OPTION
      = ((lit("DEFAULT") >> double_[([&](double v) {
            if (has_default) {
              duplicate_default = true;
            }
            has_default = true;
            default_val = v;
          })])
         | (lit("LAYER")
            >> ident[([&](const std::string& lname) { cur_layer = lname; })]
            >> double_[(
                [&](double v) { layer_clauses.emplace_back(cur_layer, v); })]));

  qi::rule<std::string::const_iterator, space_type> RULE
      = (lit("TAPDISTANCERULE")
         >> ident[([&](const std::string& n) { rule_name = n; })] >> +OPTION
         >> lit(";"));

  auto first = s.begin();
  auto last = s.end();
  if (!qi::phrase_parse(first, last, RULE, space) || first != last
      || duplicate_default || (has_default && default_val < 0.0)) {
    return false;
  }

  std::set<std::string> seen_layers;
  for (const auto& [lname, dist_um] : layer_clauses) {
    if (dist_um < 0.0 || !seen_layers.insert(lname).second) {
      return false;
    }
  }

  if (tech_->findTapDistanceRule(rule_name) != nullptr) {
    return true;
  }

  std::vector<std::pair<dbTechLayer*, double>> resolved_layers;
  resolved_layers.reserve(layer_clauses.size());
  for (const auto& [lname, dist_um] : layer_clauses) {
    dbTechLayer* ref_layer = tech_->findLayer(lname.c_str());
    if (ref_layer == nullptr) {
      lefin_->warning(571,
                      "dropping LEF58_TAPDISTANCERULE {} for referencing "
                      "undefined layer {}",
                      rule_name,
                      lname);
      return true;
    }
    resolved_layers.emplace_back(ref_layer, dist_um);
  }

  dbTechTapDistanceRule* rule = dbTechTapDistanceRule::create(tech_);
  rule->setRuleName(rule_name);
  if (has_default) {
    rule->setDefaultDistanceValid(true);
    rule->setDefaultDistance(lefin_->dbdist(default_val));
  }

  for (const auto& [ref_layer, dist_um] : resolved_layers) {
    rule->addLayerDistance(ref_layer, lefin_->dbdist(dist_um));
  }

  return true;
}

}  // namespace odb

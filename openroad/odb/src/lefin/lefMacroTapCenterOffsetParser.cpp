// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "boostParser.h"
#include "lefMacroPropParser.h"
#include "odb/db.h"
#include "odb/lefin.h"
#include "parserUtils.h"

namespace odb {

namespace {

struct HalfRowClause
{
  int half_row{0};
  bool is_right{false};
  double offset{0.0};
};

bool parseSubRule(const std::string& s, std::vector<HalfRowClause>& clauses)
{
  HalfRowClause cur;

  qi::rule<std::string::const_iterator, space_type> SIDE
      = (lit("LEFT")[([&] { cur.is_right = false; })]
         | lit("RIGHT")[([&] { cur.is_right = true; })]);

  qi::rule<std::string::const_iterator, space_type> CLAUSE
      = (lit("HALFROW") >> int_[([&](int hr) { cur.half_row = hr; })] >> SIDE
         >> double_[([&](double val) {
             cur.offset = val;
             clauses.push_back(cur);
           })]);

  qi::rule<std::string::const_iterator, space_type> RULE
      = (lit("TAPCENTEROFFSET") >> +CLAUSE >> lit(";"));

  auto first = s.begin();
  auto last = s.end();
  return qi::phrase_parse(first, last, RULE, space) && first == last;
}

}  // namespace

bool lefMacroTapCenterOffsetParser::parse(const std::string& s)
{
  std::vector<HalfRowClause> clauses;
  if (!parseAllRules(s, [&](const std::string& rule) {
        return parseSubRule(rule, clauses);
      })) {
    return false;
  }

  std::set<std::pair<int, bool>> seen_sides;
  for (const HalfRowClause& c : clauses) {
    if (c.half_row <= 0 || !seen_sides.emplace(c.half_row, c.is_right).second) {
      return false;
    }
  }

  std::map<int, dbMasterTapCenterOffset*> by_half_row;
  for (dbMasterTapCenterOffset* existing : master_->getTapCenterOffsets()) {
    by_half_row[existing->getHalfRow()] = existing;
  }

  for (const HalfRowClause& c : clauses) {
    dbMasterTapCenterOffset*& entry = by_half_row[c.half_row];
    if (entry == nullptr) {
      entry = dbMasterTapCenterOffset::create(master_);
      entry->setHalfRow(c.half_row);
    }
    const int dbu_offset = lefin_->dbdist(c.offset);
    if (c.is_right) {
      entry->setRightValid(true);
      entry->setRightOffset(dbu_offset);
    } else {
      entry->setLeftValid(true);
      entry->setLeftOffset(dbu_offset);
    }
  }

  return true;
}

}  // namespace odb

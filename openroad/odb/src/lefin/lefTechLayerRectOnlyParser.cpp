// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <string>

#include "boost/bind/bind.hpp"
#include "boostParser.h"
#include "lefLayerPropParser.h"
#include "odb/db.h"
#include "odb/lefin.h"

namespace odb::lefTechLayerRectOnly {

template <typename Iterator>
bool parse(Iterator first,
           Iterator last,
           odb::dbTechLayer* layer,
           odb::lefinReader* lefinReader)
{
  qi::rule<std::string::const_iterator, space_type> rectOnlyRule
      = (lit("RECTONLY")[boost::bind(
             &odb::dbTechLayer::setRectOnly, layer, true)]
         // Each keyword may appear at most once, in any order.
         >> -(lit("EXCEPTNONCOREPINS")[boost::bind(
                  &odb::dbTechLayer::setRectOnlyExceptNonCorePins, layer, true)]
              ^ lit("EXCEPTVIA")[boost::bind(
                  &odb::dbTechLayer::setRectOnlyExceptVia, layer, true)])
         >> lit(";"));

  bool valid = qi::phrase_parse(first, last, rectOnlyRule, space);

  return valid && first == last;
}
}  // namespace odb::lefTechLayerRectOnly

namespace odb {

bool lefTechLayerRectOnlyParser::parse(const std::string& s,
                                       dbTechLayer* layer,
                                       odb::lefinReader* l)
{
  return lefTechLayerRectOnly::parse(s.begin(), s.end(), layer, l);
}

}  // namespace odb

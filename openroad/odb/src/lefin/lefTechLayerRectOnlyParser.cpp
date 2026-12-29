// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <string>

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
  bool except_non_core_pins = false;
  bool except_via = false;
  qi::rule<std::string::const_iterator, space_type> rectOnlyRule
      = (lit("RECTONLY")
         // Each keyword may appear at most once, in any order.
         >> -(lit("EXCEPTNONCOREPINS")[([&] { except_non_core_pins = true; })]
              ^ lit("EXCEPTVIA")[([&] { except_via = true; })])
         >> lit(";"));

  const bool valid
      = qi::phrase_parse(first, last, rectOnlyRule, space) && first == last;
  // Change the layer only once the whole statement has parsed.
  if (valid) {
    layer->setRectOnly(true);
    layer->setRectOnlyExceptNonCorePins(except_non_core_pins);
    layer->setRectOnlyExceptVia(except_via);
  }
  return valid;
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

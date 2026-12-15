// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2022-2025, The OpenROAD Authors

#include <string>
#include <string_view>

#include "boost/bind/bind.hpp"
#include "boostParser.h"
#include "lefMacroPropParser.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/lefin.h"

namespace odb::lefMacroClassType {

/**
 * Convient function to encapsulate endcap types.
 *
 * @param make_lit
 * @param tap_opts
 * @return qi::rule<std::string_view::iterator, space_type>
 */
template <class T, class TapOpts>
static auto endcap(const T& make_lit, const TapOpts& tap_opts)
{
  return qi::copy(
      lit("ENDCAP")
      >> (make_lit("BOTTOMEDGE", odb::dbMasterType::ENDCAP_LEF58_BOTTOMEDGE)
          | make_lit("TOPEDGE", odb::dbMasterType::ENDCAP_LEF58_TOPEDGE)
          | make_lit("RIGHTEDGE", odb::dbMasterType::ENDCAP_LEF58_RIGHTEDGE)
          | make_lit("LEFTEDGE", odb::dbMasterType::ENDCAP_LEF58_LEFTEDGE)
          | make_lit("RIGHTBOTTOMEDGE",
                     odb::dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMEDGE)
          | make_lit("LEFTBOTTOMEDGE",
                     odb::dbMasterType::ENDCAP_LEF58_LEFTBOTTOMEDGE)
          | make_lit("RIGHTTOPEDGE",
                     odb::dbMasterType::ENDCAP_LEF58_RIGHTTOPEDGE)
          | make_lit("LEFTTOPEDGE", odb::dbMasterType::ENDCAP_LEF58_LEFTTOPEDGE)
          | make_lit("RIGHTBOTTOMCORNER",
                     odb::dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMCORNER)
          | make_lit("LEFTBOTTOMCORNER",
                     odb::dbMasterType::ENDCAP_LEF58_LEFTBOTTOMCORNER)
          | make_lit("RIGHTTOPCORNER",
                     odb::dbMasterType::ENDCAP_LEF58_RIGHTTOPCORNER)
          | make_lit("LEFTTOPCORNER",
                     odb::dbMasterType::ENDCAP_LEF58_LEFTTOPCORNER)
          | make_lit("PRE", odb::dbMasterType::ENDCAP_PRE)
          | make_lit("POST", odb::dbMasterType::ENDCAP_POST)
          | make_lit("TOPLEFT", odb::dbMasterType::ENDCAP_TOPLEFT)
          | make_lit("TOPRIGHT", odb::dbMasterType::ENDCAP_TOPRIGHT)
          | make_lit("BOTTOMLEFT", odb::dbMasterType::ENDCAP_BOTTOMLEFT)
          | make_lit("BOTTOMRIGHT", odb::dbMasterType::ENDCAP_BOTTOMRIGHT))
      >> tap_opts);
}

template <class T>
auto cover(const T& make_lit)
{
  return qi::copy(make_lit("COVER", odb::dbMasterType::COVER)
                  >> -(make_lit("BUMP", odb::dbMasterType::COVER_BUMP)));
}

template <class T>
auto ring(const T& make_lit)
{
  return qi::copy(make_lit("RING", odb::dbMasterType::RING));
}

template <class T>
auto block(const T& make_lit)
{
  return qi::copy(make_lit("BLOCK", odb::dbMasterType::BLOCK)
                  >> -(make_lit("BLACKBOX", odb::dbMasterType::BLOCK_BLACKBOX))
                  >> -(make_lit("SOFT", odb::dbMasterType::BLOCK_SOFT)));
}

template <class T, class TapOpts>
static auto core(const T& make_lit, const TapOpts& tap_opts)
{
  return qi::copy(
      make_lit("CORE", odb::dbMasterType::CORE)
      >> -(make_lit("FEEDTHRU", odb::dbMasterType::CORE_FEEDTHRU))
      >> -(make_lit("TIEHIGH", odb::dbMasterType::CORE_TIEHIGH))
      >> -(make_lit("TIELOW", odb::dbMasterType::CORE_TIELOW))
      >> -(make_lit("SPACER", odb::dbMasterType::CORE_SPACER))
      >> -(make_lit("ANTENNACELL", odb::dbMasterType::CORE_ANTENNACELL))
      >> -(make_lit("WELLTAP", odb::dbMasterType::CORE_WELLTAP) >> tap_opts));
}

template <class T>
auto pad(const T& make_lit)
{
  return qi::copy(make_lit("PAD", odb::dbMasterType::PAD)
                  >> -(make_lit("INPUT", odb::dbMasterType::PAD_INPUT))
                  >> -(make_lit("OUTPUT", odb::dbMasterType::PAD_OUTPUT))
                  >> -(make_lit("INOUT", odb::dbMasterType::PAD_INOUT))
                  >> -(make_lit("POWER", odb::dbMasterType::PAD_POWER))
                  >> -(make_lit("SPACER", odb::dbMasterType::PAD_SPACER))
                  >> -(make_lit("AREAIO", odb::dbMasterType::PAD_AREAIO)));
}

template <typename Iterator>
bool parse(Iterator first, Iterator last, odb::dbMaster* master)
{
  const odb::dbMasterType prev_type = master->getType();
  const bool prev_tap_wall = master->isTapWall();
  const std::string prev_tap_type = master->getTapType();
  master->setTapWall(false);
  master->setTapType("");

  // Create a quick lambda to automatically apply the type to the given master
  // instance.
  auto make_lit = [master](const char* name, odb::dbMasterType::Value type) {
    return qi::copy(
        lit(name)[boost::bind(&odb::dbMaster::setType, master, type)]);
  };

  auto tap_opts = qi::copy(
      -qi::lexeme[lit("TAPWALL") >> !(char_ - space - ';')]
                 [boost::bind(&odb::dbMaster::setTapWall, master, true)]
      >> -(qi::lexeme[lit("TAPTYPE") >> !(char_ - space - ';')]
           >> qi::as_string[qi::lexeme[+(char_ - space - ';')]][boost::bind(
               &odb::dbMaster::setTapType, master, _1)]));

  qi::rule<std::string_view::iterator, space_type> type_rule
      = (lit("CLASS")
         >> (endcap(make_lit, tap_opts) | cover(make_lit) | ring(make_lit)
             | block(make_lit) | core(make_lit, tap_opts) | pad(make_lit))
         >> lit(";"));

  bool valid = qi::phrase_parse(first, last, type_rule, space) && first == last;
  if (!valid) {
    master->setType(prev_type);
    master->setTapWall(prev_tap_wall);
    master->setTapType(prev_tap_type);
  }

  return valid;
}
}  // namespace odb::lefMacroClassType

namespace odb {

bool lefMacroClassTypeParser::parse(std::string_view s, dbMaster* master)
{
  return lefMacroClassType::parse(s.begin(), s.end(), master);
}

}  // namespace odb

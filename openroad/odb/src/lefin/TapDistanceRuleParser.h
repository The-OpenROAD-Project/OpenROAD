// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <string>
#include <vector>

#include "odb/db.h"
#include "odb/lefin.h"

namespace odb {

class TapDistanceRuleParser
{
 public:
  TapDistanceRuleParser(dbTech* tech,
                        lefinReader* lefin,
                        std::vector<lefinReader::PendingLayerRef>& pending_refs)
      : tech_(tech), lefin_(lefin), pending_refs_(pending_refs)
  {
  }

  void parse(const std::string& s);

 private:
  bool parseSubRule(const std::string& s);

  dbTech* tech_;
  lefinReader* lefin_;
  std::vector<lefinReader::PendingLayerRef>& pending_refs_;
};

}  // namespace odb

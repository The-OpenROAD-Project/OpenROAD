// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbTechSameNetRule.h"

#include <cassert>
#include <cstdint>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "dbTech.h"
#include "dbTechLayer.h"
#include "dbTechNonDefaultRule.h"
#include "odb/db.h"

namespace odb {

template class dbTable<_dbTechSameNetRule>;

bool _dbTechSameNetRule::operator==(const _dbTechSameNetRule& rhs) const
{
  if (flags_.stack != rhs.flags_.stack) {
    return false;
  }

  if (spacing_ != rhs.spacing_) {
    return false;
  }

  if (layer_1_ != rhs.layer_1_) {
    return false;
  }

  if (layer_2_ != rhs.layer_2_) {
    return false;
  }

  return true;
}

////////////////////////////////////////////////////////////////////
//
// dbTechSameNetRule - Methods
//
////////////////////////////////////////////////////////////////////

dbTechLayer* dbTechSameNetRule::getLayer1() const
{
  const _dbTechSameNetRule* rule = impl(this);
  _dbTech* tech = static_cast<_dbTech*>(rule->getOwner());
  return pub(tech->layer_tbl_->getPtr(rule->layer_1_));
}

dbTechLayer* dbTechSameNetRule::getLayer2() const
{
  const _dbTechSameNetRule* rule = impl(this);
  _dbTech* tech = static_cast<_dbTech*>(rule->getOwner());
  return pub(tech->layer_tbl_->getPtr(rule->layer_2_));
}

int dbTechSameNetRule::getSpacing() const
{
  const _dbTechSameNetRule* rule = impl(this);
  return rule->spacing_;
}

void dbTechSameNetRule::setSpacing(int spacing)
{
  _dbTechSameNetRule* rule = impl(this);
  rule->spacing_ = spacing;
}

void dbTechSameNetRule::setAllowStackedVias(bool value)
{
  _dbTechSameNetRule* rule = impl(this);

  if (value) {
    rule->flags_.stack = 1;
  } else {
    rule->flags_.stack = 0;
  }
}

bool dbTechSameNetRule::getAllowStackedVias() const
{
  const _dbTechSameNetRule* rule = impl(this);
  return rule->flags_.stack == 1;
}

dbTechSameNetRule* dbTechSameNetRule::create(dbTechLayer* layer1,
                                             dbTechLayer* layer2)
{
  _dbTechLayer* layer1_impl = impl(layer1);
  _dbTechLayer* layer2_impl = impl(layer2);
  dbTech* tech_ = static_cast<dbTech*>(layer1_impl->getOwner());
  _dbTech* tech = impl(tech_);
  assert(tech_ == static_cast<dbTech*>(layer2_impl->getOwner()));

  if (tech->samenet_rules_.empty()) {
    tech->samenet_matrix_.resize(tech->layer_cnt_, tech->layer_cnt_);

  } else if (tech_->findSameNetRule(layer1, layer2)) {
    return nullptr;
  }

  _dbTechSameNetRule* rule = tech->samenet_rule_tbl_->create();
  rule->layer_1_ = layer1_impl->getOID();
  rule->layer_2_ = layer2_impl->getOID();
  tech->samenet_matrix_(layer1_impl->number_, layer2_impl->number_)
      = rule->getOID();
  tech->samenet_matrix_(layer2_impl->number_, layer1_impl->number_)
      = rule->getOID();
  tech->samenet_rules_.push_back(rule->getOID());
  return pub(rule);
}

dbTechSameNetRule* dbTechSameNetRule::create(dbTechNonDefaultRule* rule,
                                             dbTechLayer* layer1,
                                             dbTechLayer* layer2)
{
  _dbTechNonDefaultRule* ndrule = impl(rule);
  _dbTechLayer* layer1_impl = impl(layer1);
  _dbTechLayer* layer2_impl = impl(layer2);
  dbTech* tech_ = static_cast<dbTech*>(layer1_impl->getOwner());
  _dbTech* tech = impl(tech_);
  assert(tech_ == static_cast<dbTech*>(layer2_impl->getOwner()));
  assert(tech_ == static_cast<dbTech*>(ndrule->getOwner()));

  if (ndrule->samenet_rules_.empty()) {
    ndrule->samenet_matrix_.resize(tech->layer_cnt_, tech->layer_cnt_);

  } else if (rule->findSameNetRule(layer1, layer2)) {
    return nullptr;
  }

  _dbTechSameNetRule* rule_impl = tech->samenet_rule_tbl_->create();
  rule_impl->layer_1_ = layer1_impl->getOID();
  rule_impl->layer_2_ = layer2_impl->getOID();
  ndrule->samenet_matrix_(layer1_impl->number_, layer2_impl->number_)
      = rule_impl->getOID();
  ndrule->samenet_matrix_(layer2_impl->number_, layer1_impl->number_)
      = rule_impl->getOID();
  ndrule->samenet_rules_.push_back(rule_impl->getOID());
  return pub(rule_impl);
}

dbTechSameNetRule* dbTechSameNetRule::getTechSameNetRule(dbTech* tech,
                                                         uint32_t oid)
{
  _dbTech* tech_impl = impl(tech);
  return pub(tech_impl->samenet_rule_tbl_->getPtr(oid));
}

void _dbTechSameNetRule::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

}  // namespace odb

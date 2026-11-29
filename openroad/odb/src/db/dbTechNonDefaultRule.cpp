// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbTechNonDefaultRule.h"

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "dbBlock.h"
#include "dbCommon.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "dbTech.h"
#include "dbTechLayer.h"
#include "dbTechLayerRule.h"
#include "dbTechSameNetRule.h"
#include "dbTechVia.h"
#include "odb/db.h"

namespace odb {

template class dbTable<_dbTechNonDefaultRule>;

_dbTechNonDefaultRule::_dbTechNonDefaultRule(_dbDatabase*,
                                             const _dbTechNonDefaultRule& r)
    : flags_(r.flags_),
      name_(nullptr),
      layer_rules_(r.layer_rules_),
      vias_(r.vias_),
      samenet_rules_(r.samenet_rules_),
      samenet_matrix_(r.samenet_matrix_),
      use_vias_(r.use_vias_),
      use_rules_(r.use_rules_),
      cut_layers_(r.cut_layers_),
      min_cuts_(r.min_cuts_)
{
  if (r.name_) {
    name_ = safe_strdup(r.name_);
  }
}

_dbTechNonDefaultRule::_dbTechNonDefaultRule(_dbDatabase*)
{
  flags_.spare_bits = 0;
  flags_.hard_spacing = 0;
  flags_.block_rule = 0;
  name_ = nullptr;
}

_dbTechNonDefaultRule::~_dbTechNonDefaultRule()
{
  if (name_) {
    free(reinterpret_cast<void*>(name_));
  }
}

dbOStream& operator<<(dbOStream& stream, const _dbTechNonDefaultRule& rule)
{
  const uint32_t* bit_field = reinterpret_cast<const uint32_t*>(&rule.flags_);
  stream << *bit_field;
  stream << rule.name_;
  stream << rule.layer_rules_;
  stream << rule.vias_;
  stream << rule.samenet_rules_;
  stream << rule.samenet_matrix_;
  stream << rule.use_vias_;
  stream << rule.use_rules_;
  stream << rule.cut_layers_;
  stream << rule.min_cuts_;
  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbTechNonDefaultRule& rule)
{
  uint32_t* bit_field = reinterpret_cast<uint32_t*>(&rule.flags_);
  stream >> *bit_field;
  stream >> rule.name_;
  stream >> rule.layer_rules_;
  stream >> rule.vias_;
  stream >> rule.samenet_rules_;
  stream >> rule.samenet_matrix_;
  stream >> rule.use_vias_;
  stream >> rule.use_rules_;
  stream >> rule.cut_layers_;
  stream >> rule.min_cuts_;

  return stream;
}

bool _dbTechNonDefaultRule::operator==(const _dbTechNonDefaultRule& rhs) const
{
  if (flags_.hard_spacing != rhs.flags_.hard_spacing) {
    return false;
  }

  if (flags_.block_rule != rhs.flags_.block_rule) {
    return false;
  }

  if (name_ && rhs.name_) {
    if (strcmp(name_, rhs.name_) != 0) {
      return false;
    }
  } else if (name_ || rhs.name_) {
    return false;
  }

  if (layer_rules_ != rhs.layer_rules_) {
    return false;
  }

  if (vias_ != rhs.vias_) {
    return false;
  }

  if (samenet_rules_ != rhs.samenet_rules_) {
    return false;
  }

  if (samenet_matrix_ != rhs.samenet_matrix_) {
    return false;
  }

  if (use_vias_ != rhs.use_vias_) {
    return false;
  }

  if (use_rules_ != rhs.use_rules_) {
    return false;
  }

  if (cut_layers_ != rhs.cut_layers_) {
    return false;
  }

  if (min_cuts_ != rhs.min_cuts_) {
    return false;
  }

  return true;
}

_dbTech* _dbTechNonDefaultRule::getTech() const
{
  if (flags_.block_rule == 0) {
    return static_cast<_dbTech*>(getOwner());
  }

  return getBlock()->getTech();
}

_dbBlock* _dbTechNonDefaultRule::getBlock() const
{
  assert(flags_.block_rule == 1);
  return static_cast<_dbBlock*>(getOwner());
}

void _dbTechNonDefaultRule::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["name"].add(name_);
  info.children["_layer_rules"].add(layer_rules_);
  info.children["_vias"].add(vias_);
  info.children["_samenet_rules"].add(samenet_rules_);
  info.children["_samenet_matrix"].add(samenet_matrix_);
  info.children["_use_vias"].add(use_vias_);
  info.children["_use_rules"].add(use_rules_);
  info.children["_cut_layers"].add(cut_layers_);
  info.children["_min_cuts"].add(min_cuts_);
}

bool _dbTechNonDefaultRule::operator<(const _dbTechNonDefaultRule& rhs) const
{
  return strcmp(name_, rhs.name_) < 0;
}

////////////////////////////////////////////////////////////////////
//
// dbTechNonDefaultRule - Methods
//
////////////////////////////////////////////////////////////////////

std::string dbTechNonDefaultRule::getName() const
{
  const _dbTechNonDefaultRule* rule = impl(this);
  return rule->name_;
}

const char* dbTechNonDefaultRule::getConstName() const
{
  const _dbTechNonDefaultRule* rule = impl(this);
  return rule->name_;
}

bool dbTechNonDefaultRule::isBlockRule() const
{
  const _dbTechNonDefaultRule* rule = impl(this);
  return rule->flags_.block_rule == 1;
}

dbTechLayerRule* dbTechNonDefaultRule::getLayerRule(dbTechLayer* layer) const
{
  const _dbTechNonDefaultRule* rule = impl(this);
  _dbTechLayer* layer_impl = impl(layer);
  dbId<_dbTechLayerRule> id = rule->layer_rules_[layer_impl->number_];

  if (id == 0) {
    return nullptr;
  }

  if (rule->flags_.block_rule == 0) {
    return pub(rule->getTech()->layer_rule_tbl_->getPtr(id));
  }
  return pub(rule->getBlock()->layer_rule_tbl_->getPtr(id));
}

void dbTechNonDefaultRule::getLayerRules(
    std::vector<dbTechLayerRule*>& layer_rules) const
{
  const _dbTechNonDefaultRule* rule = impl(this);

  layer_rules.clear();

  auto add_rules = [rule, &layer_rules](auto& tbl) {
    for (const auto& id : rule->layer_rules_) {
      if (id.isValid()) {
        layer_rules.push_back(pub(tbl->getPtr(id)));
      }
    }
  };

  if (rule->flags_.block_rule == 0) {
    add_rules(rule->getTech()->layer_rule_tbl_);
  } else {
    add_rules(rule->getBlock()->layer_rule_tbl_);
  }
}

void dbTechNonDefaultRule::getVias(std::vector<dbTechVia*>& vias) const
{
  const _dbTechNonDefaultRule* rule = impl(this);

  vias.clear();

  if (rule->flags_.block_rule == 1) {  // not supported on block rules
    return;
  }

  _dbTech* tech = rule->getTech();

  for (const auto& id : rule->vias_) {
    vias.push_back(pub(tech->via_tbl_->getPtr(id)));
  }
}

dbTechSameNetRule* dbTechNonDefaultRule::findSameNetRule(dbTechLayer* l1,
                                                         dbTechLayer* l2) const
{
  const _dbTechNonDefaultRule* ndrule = impl(this);

  if (ndrule->flags_.block_rule == 1) {  // not supported on block rules
    return nullptr;
  }

  _dbTech* tech = ndrule->getTech();
  _dbTechLayer* l1_impl = impl(l1);
  _dbTechLayer* l2_impl = impl(l2);
  dbId<_dbTechSameNetRule> rule
      = ndrule->samenet_matrix_(l1_impl->number_, l2_impl->number_);

  if (rule == 0) {
    return nullptr;
  }

  return pub(tech->samenet_rule_tbl_->getPtr(rule));
}

void dbTechNonDefaultRule::getSameNetRules(
    std::vector<dbTechSameNetRule*>& rules) const
{
  const _dbTechNonDefaultRule* ndrule = impl(this);

  rules.clear();

  if (ndrule->flags_.block_rule == 1) {  // not supported on block rules
    return;
  }

  _dbTech* tech = ndrule->getTech();

  for (const auto& id : ndrule->samenet_rules_) {
    rules.push_back(pub(tech->samenet_rule_tbl_->getPtr(id)));
  }
}

bool dbTechNonDefaultRule::getHardSpacing() const
{
  const _dbTechNonDefaultRule* rule = impl(this);
  return rule->flags_.hard_spacing == 1;
}

void dbTechNonDefaultRule::setHardSpacing(bool value)
{
  _dbTechNonDefaultRule* rule = impl(this);
  rule->flags_.hard_spacing = value;
}

void dbTechNonDefaultRule::addUseVia(dbTechVia* via)
{
  _dbTechNonDefaultRule* rule = impl(this);
  rule->use_vias_.push_back(via->getId());
}

void dbTechNonDefaultRule::getUseVias(std::vector<dbTechVia*>& vias) const
{
  const _dbTechNonDefaultRule* rule = impl(this);
  _dbTech* tech = rule->getTech();

  for (const auto& vid : rule->use_vias_) {
    dbTechVia* via = dbTechVia::getTechVia(pub(tech), vid);
    vias.push_back(via);
  }
}

void dbTechNonDefaultRule::addUseViaRule(dbTechViaGenerateRule* rule)
{
  _dbTechNonDefaultRule* rule_impl = impl(this);
  rule_impl->use_rules_.push_back(rule->getId());
}

void dbTechNonDefaultRule::getUseViaRules(
    std::vector<dbTechViaGenerateRule*>& rules) const
{
  const _dbTechNonDefaultRule* rule = impl(this);
  _dbTech* tech = rule->getTech();

  for (const auto& rid : rule->use_rules_) {
    dbTechViaGenerateRule* rule
        = dbTechViaGenerateRule::getTechViaGenerateRule(pub(tech), rid);
    rules.push_back(rule);
  }
}

void dbTechNonDefaultRule::setMinCuts(dbTechLayer* cut_layer, const int count)
{
  _dbTechNonDefaultRule* rule = impl(this);

  const uint32_t id = cut_layer->getId();
  uint32_t idx = 0;

  for (const auto& lid : rule->cut_layers_) {
    if (lid == id) {
      rule->min_cuts_[idx] = count;
      return;
    }
    ++idx;
  }

  rule->cut_layers_.push_back(id);
  rule->min_cuts_.push_back(count);
}

bool dbTechNonDefaultRule::getMinCuts(dbTechLayer* cut_layer, int& count) const
{
  const _dbTechNonDefaultRule* rule = impl(this);

  const uint32_t id = cut_layer->getId();
  uint32_t idx = 0;

  for (const auto& lid : rule->cut_layers_) {
    if (lid == id) {
      count = rule->min_cuts_[idx];
      return true;
    }
    ++idx;
  }

  return false;
}

dbTechNonDefaultRule* dbTechNonDefaultRule::create(dbTech* tech,
                                                   const char* name)
{
  if (tech->findNonDefaultRule(name)) {
    return nullptr;
  }

  _dbTech* tech_impl = impl(tech);
  _dbTechNonDefaultRule* rule = tech_impl->non_default_rule_tbl_->create();
  rule->name_ = safe_strdup(name);
  rule->layer_rules_.resize(tech_impl->layer_cnt_);

  int i;
  for (i = 0; i < tech_impl->layer_cnt_; ++i) {
    rule->layer_rules_.push_back(0);
  }

  return pub(rule);
}

dbTechNonDefaultRule* dbTechNonDefaultRule::create(dbBlock* block,
                                                   const char* name)
{
  if (block->findNonDefaultRule(name)) {
    return nullptr;
  }

  _dbBlock* block_impl = impl(block);
  _dbTech* tech = impl(block_impl->getDb()->getTech());
  _dbTechNonDefaultRule* rule = block_impl->non_default_rule_tbl_->create();

  rule->name_ = safe_strdup(name);
  rule->flags_.block_rule = 1;
  rule->layer_rules_.resize(tech->layer_cnt_);

  int i;
  for (i = 0; i < tech->layer_cnt_; ++i) {
    rule->layer_rules_.push_back(0);
  }

  return pub(rule);
}

dbTechNonDefaultRule* dbTechNonDefaultRule::getTechNonDefaultRule(dbTech* tech,
                                                                  uint32_t oid)
{
  _dbTech* tech_impl = impl(tech);
  return pub(tech_impl->non_default_rule_tbl_->getPtr(oid));
}

dbTechNonDefaultRule* dbTechNonDefaultRule::getTechNonDefaultRule(
    dbBlock* block,
    uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->non_default_rule_tbl_->getPtr(oid));
}

}  // namespace odb

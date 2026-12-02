// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbTechMinCutOrAreaRule.h"

#include <cassert>
#include <cstdint>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbTable.h"
#include "dbTech.h"
#include "dbTechLayer.h"
#include "odb/db.h"

namespace odb {

template class dbTable<_dbTechMinCutRule>;
template class dbTable<_dbTechMinEncRule>;

void _dbTechMinCutRule::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

void _dbTechMinEncRule::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

bool _dbTechMinCutRule::operator==(const _dbTechMinCutRule& rhs) const
{
  if (flags_.rule != rhs.flags_.rule) {
    return false;
  }

  if (flags_.cuts_length != rhs.flags_.cuts_length) {
    return false;
  }

  if (num_cuts_ != rhs.num_cuts_) {
    return false;
  }

  if (width_ != rhs.width_) {
    return false;
  }

  if (cut_distance_ != rhs.cut_distance_) {
    return false;
  }

  if (length_ != rhs.length_) {
    return false;
  }

  if (distance_ != rhs.distance_) {
    return false;
  }

  return true;
}

bool _dbTechMinEncRule::operator==(const _dbTechMinEncRule& rhs) const
{
  if (flags_.has_width != rhs.flags_.has_width) {
    return false;
  }

  if (area_ != rhs.area_) {
    return false;
  }

  if (width_ != rhs.width_) {
    return false;
  }

  return true;
}

////////////////////////////////////////////////////////////////////
//
// _dbTechMinCutRule - Methods
//
////////////////////////////////////////////////////////////////////

dbOStream& operator<<(dbOStream& stream, const _dbTechMinCutRule& rule)
{
  const uint32_t* bit_field = reinterpret_cast<const uint32_t*>(&rule.flags_);
  stream << *bit_field;
  stream << rule.num_cuts_;
  stream << rule.width_;
  stream << rule.cut_distance_;
  stream << rule.length_;
  stream << rule.distance_;
  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbTechMinCutRule& rule)
{
  uint32_t* bit_field = reinterpret_cast<uint32_t*>(&rule.flags_);
  stream >> *bit_field;
  stream >> rule.num_cuts_;
  stream >> rule.width_;
  stream >> rule.cut_distance_;
  stream >> rule.length_;
  stream >> rule.distance_;
  return stream;
}

////////////////////////////////////////////////////////////////////
//
// _dbTechMinEncRule - Methods
//
////////////////////////////////////////////////////////////////////

dbOStream& operator<<(dbOStream& stream, const _dbTechMinEncRule& rule)
{
  const uint32_t* bit_field = reinterpret_cast<const uint32_t*>(&rule.flags_);
  stream << *bit_field;
  stream << rule.area_;
  stream << rule.width_;
  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbTechMinEncRule& rule)
{
  uint32_t* bit_field = reinterpret_cast<uint32_t*>(&rule.flags_);
  stream >> *bit_field;
  if (rule.getDatabase()->isSchema(kSchemaStoreAreaAsInt64)) {
    stream >> rule.area_;
  } else {
    uint32_t area;
    stream >> area;
    rule.area_ = area;
  }
  stream >> rule.width_;
  return stream;
}

////////////////////////////////////////////////////////////////////
//
// dbTechMinCutRule - Methods
//
////////////////////////////////////////////////////////////////////

bool dbTechMinCutRule::getMinimumCuts(uint32_t& numcuts, uint32_t& width) const
{
  const _dbTechMinCutRule* _lsm = impl(this);

  if (_lsm->flags_.rule == _dbTechMinCutRule::kNone) {
    return false;
  }

  numcuts = _lsm->num_cuts_;
  width = _lsm->width_;
  return true;
}

void dbTechMinCutRule::setMinimumCuts(uint32_t numcuts,
                                      uint32_t width,
                                      bool above_only,
                                      bool below_only)
{
  _dbTechMinCutRule* _lsm = impl(this);

  _lsm->num_cuts_ = numcuts;
  _lsm->width_ = width;

  if (above_only && below_only) {  // For default encoding, rule applies from
                                   // both above and below
    above_only = false;
    below_only = false;
  }

  if (above_only) {
    _lsm->flags_.rule = _dbTechMinCutRule::kMinimumCutAbove;
  } else if (below_only) {
    _lsm->flags_.rule = _dbTechMinCutRule::kMinimumCutBelow;
  } else {
    _lsm->flags_.rule = _dbTechMinCutRule::kMinimumCut;
  }
}

bool dbTechMinCutRule::isAboveOnly() const
{
  const _dbTechMinCutRule* _lsm = impl(this);
  return (_lsm->flags_.rule == _dbTechMinCutRule::kMinimumCutAbove);
}

bool dbTechMinCutRule::isBelowOnly() const
{
  const _dbTechMinCutRule* _lsm = impl(this);
  return (_lsm->flags_.rule == _dbTechMinCutRule::kMinimumCutBelow);
}

bool dbTechMinCutRule::getLengthForCuts(uint32_t& length,
                                        uint32_t& distance) const
{
  const _dbTechMinCutRule* _lsm = impl(this);

  if ((_lsm->flags_.rule == _dbTechMinCutRule::kNone)
      || !_lsm->flags_.cuts_length) {
    return false;
  }

  length = _lsm->length_;
  distance = _lsm->distance_;
  return true;
}

bool dbTechMinCutRule::getCutDistance(uint32_t& cut_distance) const
{
  const _dbTechMinCutRule* _lsm = impl(this);
  if (_lsm->cut_distance_ < 0) {
    return false;
  }

  cut_distance = _lsm->cut_distance_;
  return true;
}

void dbTechMinCutRule::setCutDistance(uint32_t cut_distance)
{
  _dbTechMinCutRule* _lsm = impl(this);
  _lsm->cut_distance_ = cut_distance;
}

//
//  NOTE: Assumes that the rule type has already been set.
//
void dbTechMinCutRule::setLengthForCuts(uint32_t length, uint32_t distance)
{
  _dbTechMinCutRule* _lsm = impl(this);

  assert((_lsm->flags_.rule == _dbTechMinCutRule::kMinimumCut)
         || (_lsm->flags_.rule == _dbTechMinCutRule::kMinimumCutAbove)
         || (_lsm->flags_.rule == _dbTechMinCutRule::kMinimumCutBelow));

  _lsm->flags_.cuts_length = 1;
  _lsm->length_ = length;
  _lsm->distance_ = distance;
}

dbTechMinCutRule* dbTechMinCutRule::create(dbTechLayer* inly)
{
  _dbTechLayer* layer = impl(inly);
  _dbTechMinCutRule* newrule = layer->min_cut_rules_tbl_->create();
  return pub(newrule);
}

dbTechMinCutRule* dbTechMinCutRule::getMinCutRule(dbTechLayer* inly,
                                                  uint32_t dbid)
{
  _dbTechLayer* layer = impl(inly);
  return pub(layer->min_cut_rules_tbl_->getPtr(dbid));
}

////////////////////////////////////////////////////////////////////
//
// dbTechMinEncRule - Methods
//
////////////////////////////////////////////////////////////////////

bool dbTechMinEncRule::getEnclosure(int64_t& area) const
{
  const _dbTechMinEncRule* _lsm = impl(this);

  area = _lsm->area_;
  return true;
}

void dbTechMinEncRule::setEnclosure(int64_t area)
{
  _dbTechMinEncRule* _lsm = impl(this);

  _lsm->area_ = area;
}

bool dbTechMinEncRule::getEnclosureWidth(uint32_t& width) const
{
  const _dbTechMinEncRule* _lsm = impl(this);

  if (!_lsm->flags_.has_width) {
    return false;
  }

  width = _lsm->width_;
  return true;
}

void dbTechMinEncRule::setEnclosureWidth(uint32_t width)
{
  _dbTechMinEncRule* _lsm = impl(this);

  _lsm->flags_.has_width = 1;
  _lsm->width_ = width;
}

dbTechMinEncRule* dbTechMinEncRule::create(dbTechLayer* inly)
{
  _dbTechLayer* layer = impl(inly);
  _dbTechMinEncRule* newrule = layer->min_enc_rules_tbl_->create();
  return pub(newrule);
}

void dbTechMinEncRule::destroy(dbTechMinEncRule* rule)
{
  auto* r = reinterpret_cast<_dbTechMinEncRule*>(rule);
  auto* layer = reinterpret_cast<_dbTechLayer*>(r->getOwner());
  layer->min_enc_rules_tbl_->destroy(r);
}

dbTechMinEncRule* dbTechMinEncRule::getMinEncRule(dbTechLayer* inly,
                                                  uint32_t dbid)
{
  _dbTechLayer* layer = impl(inly);
  return pub(layer->min_enc_rules_tbl_->getPtr(dbid));
}

}  // namespace odb

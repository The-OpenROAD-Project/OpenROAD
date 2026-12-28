// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbMaster.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "dbBlock.h"
#include "dbBox.h"
#include "dbBoxItr.h"
#include "dbCommon.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbHashTable.h"
#include "dbHashTable.hpp"
#include "dbLib.h"
#include "dbMPin.h"
#include "dbMPinItr.h"
#include "dbMTerm.h"
#include "dbMasterEdgeType.h"
#include "dbMasterTapCenterOffset.h"
#include "dbPolygon.h"
#include "dbPolygonItr.h"
#include "dbSite.h"
#include "dbTable.h"
#include "dbTechLayerAntennaRule.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace odb {

class _dbInstHdr;

template class dbHashTable<_dbMTerm>;
template class dbTable<_dbMaster>;

bool _dbMaster::operator==(const _dbMaster& rhs) const
{
  if (flags_.frozen != rhs.flags_.frozen) {
    return false;
  }

  if (flags_.x_symmetry != rhs.flags_.x_symmetry) {
    return false;
  }

  if (flags_.y_symmetry != rhs.flags_.y_symmetry) {
    return false;
  }

  if (flags_.R90_symmetry != rhs.flags_.R90_symmetry) {
    return false;
  }

  if (flags_.type != rhs.flags_.type) {
    return false;
  }

  if (flags_.is_backside_bridge != rhs.flags_.is_backside_bridge) {
    return false;
  }

  if (flags_.is_tap_wall != rhs.flags_.is_tap_wall) {
    return false;
  }

  if (tap_type_ != rhs.tap_type_) {
    return false;
  }

  if (x_ != rhs.x_) {
    return false;
  }

  if (y_ != rhs.y_) {
    return false;
  }

  if (height_ != rhs.height_) {
    return false;
  }

  if (width_ != rhs.width_) {
    return false;
  }

  if (mterm_cnt_ != rhs.mterm_cnt_) {
    return false;
  }

  if (id_ != rhs.id_) {
    return false;
  }

  if (name_ && rhs.name_) {
    if (strcmp(name_, rhs.name_) != 0) {
      return false;
    }
  } else if (name_ || rhs.name_) {
    return false;
  }

  if (next_entry_ != rhs.next_entry_) {
    return false;
  }

  if (leq_ != rhs.leq_) {
    return false;
  }

  if (eeq_ != rhs.eeq_) {
    return false;
  }

  if (obstructions_ != rhs.obstructions_) {
    return false;
  }

  if (poly_obstructions_ != rhs.poly_obstructions_) {
    return false;
  }

  if (lib_for_site_ != rhs.lib_for_site_) {
    return false;
  }

  if (site_ != rhs.site_) {
    return false;
  }

  if (mterm_hash_ != rhs.mterm_hash_) {
    return false;
  }

  if (*mterm_tbl_ != *rhs.mterm_tbl_) {
    return false;
  }

  if (*mpin_tbl_ != *rhs.mpin_tbl_) {
    return false;
  }

  if (*box_tbl_ != *rhs.box_tbl_) {
    return false;
  }

  if (*poly_box_tbl_ != *rhs.poly_box_tbl_) {
    return false;
  }

  if (*antenna_pin_model_tbl_ != *rhs.antenna_pin_model_tbl_) {
    return false;
  }

  if (*edge_types_tbl_ != *rhs.edge_types_tbl_) {
    return false;
  }

  if (*tap_center_offsets_tbl_ != *rhs.tap_center_offsets_tbl_) {
    return false;
  }

  return true;
}

////////////////////////////////////////////////////////////////////
//
// _dbMaster - Methods
//
////////////////////////////////////////////////////////////////////
_dbMaster::_dbMaster(_dbDatabase* db)
{
  flags_.x_symmetry = 0;
  flags_.y_symmetry = 0;
  flags_.R90_symmetry = 0;
  flags_.type = dbMasterType::CORE;
  flags_.frozen = 0;
  flags_.mark = 0;
  flags_.special_power = 0;
  flags_.sequential = 0;
  flags_.is_backside_bridge = 0;
  flags_.is_tap_wall = 0;
  flags_.spare_bits_18 = 0;

  x_ = 0;
  y_ = 0;
  height_ = 0;
  width_ = 0;
  mterm_cnt_ = 0;
  id_ = 0;
  name_ = nullptr;

  mterm_tbl_ = new dbTable<_dbMTerm, 4>(
      db, this, &_dbMaster::getObjectTable, dbMTermObj);

  mpin_tbl_ = new dbTable<_dbMPin, 4>(
      db, this, &_dbMaster::getObjectTable, dbMPinObj);

  box_tbl_
      = new dbTable<_dbBox, 8>(db, this, &_dbMaster::getObjectTable, dbBoxObj);

  poly_box_tbl_ = new dbTable<_dbPolygon, 8>(
      db, this, &_dbMaster::getObjectTable, dbPolygonObj);

  antenna_pin_model_tbl_ = new dbTable<_dbTechAntennaPinModel, 8>(
      db, this, &_dbMaster::getObjectTable, dbTechAntennaPinModelObj);
  edge_types_tbl_ = new dbTable<_dbMasterEdgeType, 8>(
      db, this, &_dbMaster::getObjectTable, dbMasterEdgeTypeObj);
  tap_center_offsets_tbl_ = new dbTable<_dbMasterTapCenterOffset, 8>(
      db, this, &_dbMaster::getObjectTable, dbMasterTapCenterOffsetObj);

  box_itr_ = new dbBoxItr<8>(box_tbl_, poly_box_tbl_, true);

  pbox_itr_ = new dbPolygonItr(poly_box_tbl_);

  pbox_box_itr_ = new dbBoxItr<8>(box_tbl_, poly_box_tbl_, false);

  mpin_itr_ = new dbMPinItr(mpin_tbl_);

  mterm_hash_.setTable(mterm_tbl_);

  sta_cell_ = nullptr;
}

_dbMaster::~_dbMaster()
{
  delete mterm_tbl_;
  delete mpin_tbl_;
  delete box_tbl_;
  delete poly_box_tbl_;
  delete antenna_pin_model_tbl_;
  delete edge_types_tbl_;
  delete tap_center_offsets_tbl_;
  delete box_itr_;
  delete pbox_itr_;
  delete pbox_box_itr_;
  delete mpin_itr_;

  if (name_) {
    free(name_);
  }
}

dbOStream& operator<<(dbOStream& stream, const _dbMaster& master)
{
  static_assert(sizeof(master.flags_) == sizeof(uint32_t));
  const uint32_t* bit_field = reinterpret_cast<const uint32_t*>(&master.flags_);
  stream << *bit_field;
  stream << master.x_;
  stream << master.y_;
  stream << master.height_;
  stream << master.width_;
  stream << master.mterm_cnt_;
  stream << master.id_;
  stream << master.name_;
  stream << master.next_entry_;
  stream << master.leq_;
  stream << master.eeq_;
  stream << master.obstructions_;
  stream << master.poly_obstructions_;
  stream << master.lib_for_site_;
  stream << master.site_;
  stream << master.mterm_hash_;
  stream << *master.mterm_tbl_;
  stream << *master.mpin_tbl_;
  stream << *master.box_tbl_;
  stream << *master.poly_box_tbl_;
  stream << *master.antenna_pin_model_tbl_;
  stream << *master.edge_types_tbl_;
  stream << master.tap_type_;
  stream << *master.tap_center_offsets_tbl_;
  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbMaster& master)
{
  _dbDatabase* db = master.getImpl()->getDatabase();
  uint32_t* bit_field = reinterpret_cast<uint32_t*>(&master.flags_);
  stream >> *bit_field;
  stream >> master.x_;
  stream >> master.y_;
  stream >> master.height_;
  stream >> master.width_;
  stream >> master.mterm_cnt_;
  stream >> master.id_;
  stream >> master.name_;
  stream >> master.next_entry_;
  stream >> master.leq_;
  stream >> master.eeq_;
  stream >> master.obstructions_;
  if (db->isSchema(kSchemaPolygon)) {
    stream >> master.poly_obstructions_;
  }
  if (db->isSchema(kSchemaDbmasterLibForSite)) {
    stream >> master.lib_for_site_;
  } else {
    // The site was copied into the same dbLib previously
    master.lib_for_site_ = master.getOwner()->getId();
  }
  stream >> master.site_;
  stream >> master.mterm_hash_;
  stream >> *master.mterm_tbl_;
  stream >> *master.mpin_tbl_;
  if (!db->isSchema(kSchemaRmTarget)) {
    // obsolete table is always unpopulated so type/values unimportant
    dbTable<_dbMaster, 4> dummy(dbDatabaseObj);
    stream >> dummy;
  }
  stream >> *master.box_tbl_;
  if (db->isSchema(kSchemaPolygon)) {
    stream >> *master.poly_box_tbl_;
  }
  stream >> *master.antenna_pin_model_tbl_;
  if (db->isSchema(kSchemaMasterEdgeType)) {
    stream >> *master.edge_types_tbl_;
  }
  if (db->isSchema(kSchemaLef58FloorplanRules)) {
    stream >> master.tap_type_;
    stream >> *master.tap_center_offsets_tbl_;
  }
  return stream;
}

dbObjectTable* _dbMaster::getObjectTable(dbObjectType type)
{
  switch (type) {
    case dbMTermObj:
      return mterm_tbl_;
    case dbMPinObj:
      return mpin_tbl_;
    case dbBoxObj:
      return box_tbl_;
    case dbPolygonObj:
      return poly_box_tbl_;
    case dbTechAntennaPinModelObj:
      return antenna_pin_model_tbl_;
    case dbMasterEdgeTypeObj:
      return edge_types_tbl_;
    case dbMasterTapCenterOffsetObj:
      return tap_center_offsets_tbl_;
    default:
      break;  // DIMITRIS_COMP_WARN
  }

  return getTable()->getObjectTable(type);
}

////////////////////////////////////////////////////////////////////
//
// dbMaster - Methods
//
////////////////////////////////////////////////////////////////////

std::string dbMaster::getName() const
{
  const _dbMaster* master = impl(this);
  return master->name_;
}

const char* dbMaster::getConstName() const
{
  const _dbMaster* master = impl(this);
  return master->name_;
}

Point dbMaster::getOrigin() const
{
  const _dbMaster* master = impl(this);
  return {master->x_, master->y_};
}

void dbMaster::setOrigin(int x, int y)
{
  _dbMaster* master = impl(this);
  master->x_ = x;
  master->y_ = y;
}

void* dbMaster::staCell() const
{
  const _dbMaster* master = impl(this);
  return master->sta_cell_;
}

void dbMaster::staSetCell(void* cell)
{
  _dbMaster* master = impl(this);
  master->sta_cell_ = cell;
}

uint32_t dbMaster::getWidth() const
{
  const _dbMaster* master = impl(this);
  return master->width_;
}

void dbMaster::setWidth(uint32_t width)
{
  _dbMaster* master = impl(this);
  master->width_ = width;
}

uint32_t dbMaster::getHeight() const
{
  const _dbMaster* master = impl(this);
  return master->height_;
}

void dbMaster::setHeight(uint32_t height)
{
  _dbMaster* master = impl(this);
  master->height_ = height;
}

int64_t dbMaster::getArea() const
{
  return getWidth() * static_cast<int64_t>(getHeight());
}

dbMasterType dbMaster::getType() const
{
  const _dbMaster* master = impl(this);
  return dbMasterType(master->flags_.type);
}

void dbMaster::setType(dbMasterType type)
{
  _dbMaster* master = impl(this);
  master->flags_.type = type.getValue();
}

dbMaster* dbMaster::getLEQ() const
{
  const _dbMaster* master = impl(this);

  if (master->leq_ == 0) {
    return nullptr;
  }

  _dbLib* lib = static_cast<_dbLib*>(master->getOwner());
  return pub(lib->master_tbl_->getPtr(master->leq_));
}

void dbMaster::setLEQ(dbMaster* master)
{
  _dbMaster* master_impl = impl(this);
  master_impl->leq_ = master->getImpl()->getOID();
}

dbMaster* dbMaster::getEEQ() const
{
  const _dbMaster* master = impl(this);

  if (master->eeq_ == 0) {
    return nullptr;
  }

  _dbLib* lib = static_cast<_dbLib*>(master->getOwner());
  return pub(lib->master_tbl_->getPtr(master->eeq_));
}

void dbMaster::setEEQ(dbMaster* master)
{
  _dbMaster* master_impl = impl(this);
  master_impl->eeq_ = master->getImpl()->getOID();
}

dbSet<dbMTerm> dbMaster::getMTerms() const
{
  const _dbMaster* master = impl(this);
  return dbSet<dbMTerm>(master, master->mterm_tbl_);
}

dbSet<dbMasterEdgeType> dbMaster::getEdgeTypes() const
{
  const _dbMaster* master = impl(this);
  return dbSet<dbMasterEdgeType>(master, master->edge_types_tbl_);
}

dbSet<dbMasterTapCenterOffset> dbMaster::getTapCenterOffsets() const
{
  const _dbMaster* master = impl(this);
  return dbSet<dbMasterTapCenterOffset>(master,
                                        master->tap_center_offsets_tbl_);
}

dbMasterTapCenterOffset* dbMaster::findTapCenterOffset(int half_row) const
{
  for (dbMasterTapCenterOffset* off : getTapCenterOffsets()) {
    if (off->getHalfRow() == half_row) {
      return off;
    }
  }
  return nullptr;
}

void dbMaster::clearPinAccess(int pin_access_idx)
{
  for (auto mterm : getMTerms()) {
    for (auto pin : mterm->getMPins()) {
      pin->clearPinAccess(pin_access_idx);
    }
  }
}

dbMTerm* dbMaster::findMTerm(const char* name) const
{
  const _dbMaster* master = impl(this);
  return pub(master->mterm_hash_.find(name));
}

dbMTerm* dbMaster::findMTerm(dbBlock* block, const char* name) const
{
  dbMTerm* mterm = findMTerm(name);
  if (mterm) {
    return mterm;
  }
  char blk_left_bus_del, blk_right_bus_del;
  block->getBusDelimiters(blk_left_bus_del, blk_right_bus_del);

  char lib_left_bus_del, lib_right_bus_del;
  ;
  getLib()->getBusDelimiters(lib_left_bus_del, lib_right_bus_del);

  if (lib_left_bus_del == '\0' || lib_right_bus_del == '\0') {
    return mterm;
  }

  uint32_t ii = 0;
  std::string ttname(name);
  if (lib_left_bus_del != blk_left_bus_del
      || lib_right_bus_del != blk_right_bus_del) {
    while (name[ii] != '\0') {
      if (name[ii] == blk_left_bus_del) {
        ttname[ii] = lib_left_bus_del;
      } else if (name[ii] == blk_right_bus_del) {
        ttname[ii] = lib_right_bus_del;
      }
      ii++;
    }
    mterm = findMTerm(ttname.c_str());
  }
  return mterm;
}

dbLib* dbMaster::getLib() const
{
  return static_cast<dbLib*>(getImpl()->getOwner());
}

dbSet<dbBox> dbMaster::getObstructions(bool include_decomposed_polygons) const
{
  const _dbMaster* master = impl(this);
  if (include_decomposed_polygons) {
    return dbSet<dbBox>(master, master->box_itr_);
  }
  return dbSet<dbBox>(master, master->pbox_box_itr_);
}

dbSet<dbPolygon> dbMaster::getPolygonObstructions() const
{
  const _dbMaster* master = impl(this);
  return dbSet<dbPolygon>(master, master->pbox_itr_);
}

bool dbMaster::isFrozen() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.frozen != 0;
}

int dbMaster::getMTermCount() const
{
  const _dbMaster* master = impl(this);
  return master->mterm_cnt_;
}

void dbMaster::setSite(dbSite* site)
{
  _dbMaster* master = impl(this);
  master->lib_for_site_ = site->getLib()->getImpl()->getOID();
  master->site_ = site->getImpl()->getOID();
}

dbSite* dbMaster::getSite() const
{
  const _dbMaster* master = impl(this);

  if (master->site_ == 0) {
    return nullptr;
  }

  _dbDatabase* db = impl(getDb());
  _dbLib* lib = db->lib_tbl_->getPtr(master->lib_for_site_);

  return pub(lib->site_tbl_->getPtr(master->site_));
}

void dbMaster::setSymmetryX()
{
  _dbMaster* master = impl(this);
  master->flags_.x_symmetry = 1;
}

bool dbMaster::getSymmetryX() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.x_symmetry != 0;
}

void dbMaster::setSymmetryY()
{
  _dbMaster* master = impl(this);
  master->flags_.y_symmetry = 1;
}

bool dbMaster::getSymmetryY() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.y_symmetry != 0;
}

void dbMaster::setSymmetryR90()
{
  _dbMaster* master = impl(this);
  master->flags_.R90_symmetry = 1;
}

bool dbMaster::getSymmetryR90() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.R90_symmetry != 0;
}

void dbMaster::setFrozen()
{
  _dbMaster* master = impl(this);

  if (master->flags_.frozen == 1) {
    return;
  }

  master->flags_.frozen = 1;

  // set the order id on the mterm.
  // this id is used to index mterms on a inst-hdr
  int i = 0;
  for (dbMTerm* mterm : getMTerms()) {
    impl(mterm)->order_id_ = i++;
  }
}

void dbMaster::setSequential(bool v)
{
  _dbMaster* master = impl(this);
  master->flags_.sequential = v;
}

bool dbMaster::isSequential() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.sequential;
}
void dbMaster::setMark(uint32_t mark)
{
  _dbMaster* master = impl(this);
  master->flags_.mark = mark;
}

uint32_t dbMaster::isMarked() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.mark;
}

void dbMaster::setSpecialPower(bool v)
{
  _dbMaster* master = impl(this);
  master->flags_.special_power = v ? 1 : 0;
}

void dbMaster::setBacksideBridge(bool is_bridge)
{
  _dbMaster* master = impl(this);
  master->flags_.is_backside_bridge = is_bridge ? 1 : 0;
}

bool dbMaster::isBacksideBridge() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.is_backside_bridge == 1;
}

void dbMaster::setTapWall(bool is_tap_wall)
{
  _dbMaster* master = impl(this);
  master->flags_.is_tap_wall = is_tap_wall ? 1 : 0;
}

bool dbMaster::isTapWall() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.is_tap_wall == 1;
}

void dbMaster::setTapType(const std::string& tap_type)
{
  _dbMaster* master = impl(this);
  master->tap_type_ = tap_type;
}

const std::string& dbMaster::getTapType() const
{
  const _dbMaster* master = impl(this);
  return master->tap_type_;
}

bool dbMaster::isSpecialPower() const
{
  const _dbMaster* master = impl(this);
  return master->flags_.special_power == 1;
}

void dbMaster::getPlacementBoundary(Rect& r) const
{
  const _dbMaster* master = impl(this);
  r = Rect(0, 0, master->width_, master->height_);
  dbTransform t(Point(-master->x_, -master->y_));
  t.apply(r);
}

void dbMaster::transform(dbTransform& t)
{
  for (dbBox* box : getObstructions()) {
    t.apply(impl(box)->shape_.rect);
  }

  for (dbMTerm* mterm : getMTerms()) {
    for (dbMPin* mpin : mterm->getMPins()) {
      for (dbBox* box : mpin->getGeometry()) {
        t.apply(impl(box)->shape_.rect);
      }
    }
  }
}

int dbMaster::getMasterId() const
{
  const _dbMaster* master = impl(this);
  return master->id_;
}

dbMaster* dbMaster::create(dbLib* lib, const char* name)
{
  if (lib->findMaster(name)) {
    return nullptr;
  }

  _dbLib* lib_impl = impl(lib);
  _dbDatabase* db = lib_impl->getDatabase();
  _dbMaster* master = lib_impl->master_tbl_->create();
  master->name_ = safe_strdup(name);
  master->id_ = db->master_id_++;
  lib_impl->master_hash_.insert(master);
  return pub(master);
}

void dbMaster::destroy(dbMaster* master)
{
  auto db = master->getDb();
  _dbMaster* master_impl = impl(master);
  if (db->getChip() && db->getChip()->getBlock()) {
    _dbBlock* block = impl(db->getChip()->getBlock());
    _dbInstHdr* inst_hdr = block->inst_hdr_hash_.find(master_impl->id_);
    if (inst_hdr) {
      master->getImpl()->getLogger()->error(
          utl::ODB,
          431,
          "Can't delete master {} which still has instances",
          master->getName());
    }
  }

  _dbLib* lib = impl(master->getLib());
  lib->master_hash_.remove(master_impl);
  lib->master_tbl_->destroy(master_impl);
}

dbMaster* dbMaster::getMaster(dbLib* lib, uint32_t oid)
{
  _dbLib* lib_impl = impl(lib);
  return pub(lib_impl->master_tbl_->getPtr(oid));
}

bool dbMaster::isFiller() const
{
  const _dbMaster* master = impl(this);

  // A typed local, not the bitfield, so clang-tidy defers to -Wswitch.
  const dbMasterType::Value type = master->flags_.type;
  switch (type) {
    case dbMasterType::CORE_SPACER:
      return true;
    case dbMasterType::CORE:
    case dbMasterType::CORE_FEEDTHRU:
    case dbMasterType::CORE_TIEHIGH:
    case dbMasterType::CORE_TIELOW:
    case dbMasterType::CORE_WELLTAP:
    case dbMasterType::CORE_ANTENNACELL:
    case dbMasterType::BLOCK:
    case dbMasterType::BLOCK_BLACKBOX:
    case dbMasterType::BLOCK_SOFT:
    case dbMasterType::ENDCAP:
    case dbMasterType::ENDCAP_PRE:
    case dbMasterType::ENDCAP_POST:
    case dbMasterType::ENDCAP_TOPLEFT:
    case dbMasterType::ENDCAP_TOPRIGHT:
    case dbMasterType::ENDCAP_BOTTOMLEFT:
    case dbMasterType::ENDCAP_BOTTOMRIGHT:
    case dbMasterType::ENDCAP_LEF58_BOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_TOPEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTBOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTTOPEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTTOPEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMCORNER:
    case dbMasterType::ENDCAP_LEF58_LEFTBOTTOMCORNER:
    case dbMasterType::ENDCAP_LEF58_RIGHTTOPCORNER:
    case dbMasterType::ENDCAP_LEF58_LEFTTOPCORNER:
    case dbMasterType::COVER:
    case dbMasterType::COVER_BUMP:
    case dbMasterType::RING:
    case dbMasterType::PAD:
    case dbMasterType::PAD_AREAIO:
    case dbMasterType::PAD_INPUT:
    case dbMasterType::PAD_OUTPUT:
    case dbMasterType::PAD_INOUT:
    case dbMasterType::PAD_POWER:
    case dbMasterType::PAD_SPACER:
      return false;
  }
  // gcc warning
  return false;
}

bool dbMaster::isCoreAutoPlaceable() const
{
  // Use switch so if new types are added we get a compiler warning.
  switch (getType().getValue()) {
    case dbMasterType::CORE:
    case dbMasterType::CORE_FEEDTHRU:
    case dbMasterType::CORE_TIEHIGH:
    case dbMasterType::CORE_TIELOW:
    case dbMasterType::CORE_SPACER:
    case dbMasterType::CORE_WELLTAP:
    case dbMasterType::CORE_ANTENNACELL:
    case dbMasterType::BLOCK:
    case dbMasterType::BLOCK_BLACKBOX:
    case dbMasterType::BLOCK_SOFT:
    case dbMasterType::ENDCAP:
    case dbMasterType::ENDCAP_PRE:
    case dbMasterType::ENDCAP_POST:
    case dbMasterType::ENDCAP_LEF58_BOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_TOPEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTBOTTOMEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTTOPEDGE:
    case dbMasterType::ENDCAP_LEF58_LEFTTOPEDGE:
    case dbMasterType::ENDCAP_LEF58_RIGHTBOTTOMCORNER:
    case dbMasterType::ENDCAP_LEF58_LEFTBOTTOMCORNER:
    case dbMasterType::ENDCAP_LEF58_RIGHTTOPCORNER:
    case dbMasterType::ENDCAP_LEF58_LEFTTOPCORNER:
      return true;
      // These classes are completely ignored by the placer.
    case dbMasterType::ENDCAP_TOPLEFT:
    case dbMasterType::ENDCAP_TOPRIGHT:
    case dbMasterType::ENDCAP_BOTTOMLEFT:
    case dbMasterType::ENDCAP_BOTTOMRIGHT:
    case dbMasterType::COVER:
    case dbMasterType::COVER_BUMP:
    case dbMasterType::RING:
    case dbMasterType::PAD:
    case dbMasterType::PAD_AREAIO:
    case dbMasterType::PAD_INPUT:
    case dbMasterType::PAD_OUTPUT:
    case dbMasterType::PAD_INOUT:
    case dbMasterType::PAD_POWER:
    case dbMasterType::PAD_SPACER:
      return false;
  }
  // gcc warning
  return false;
}

void _dbMaster::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["name"].add(name_);
  info.children["mterm_hash"].add(mterm_hash_);
  mterm_tbl_->collectMemInfo(info.children["mterm"]);
  mpin_tbl_->collectMemInfo(info.children["mpin"]);
  box_tbl_->collectMemInfo(info.children["box"]);
  poly_box_tbl_->collectMemInfo(info.children["poly_box"]);
  antenna_pin_model_tbl_->collectMemInfo(info.children["antenna_pin_model"]);
  edge_types_tbl_->collectMemInfo(info.children["edge_types"]);
  tap_center_offsets_tbl_->collectMemInfo(info.children["tap_center_offsets"]);
  info.children["tap_type"].add(tap_type_);
}

}  // namespace odb

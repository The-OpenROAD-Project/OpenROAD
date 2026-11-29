// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbMTerm.h"

#include <string.h>  // NOLINT(modernize-deprecated-headers): for strdup()

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "dbCore.h"
#include "dbDatabase.h"
#include "dbHashTable.hpp"  // IWYU pragma: keep
#include "dbLib.h"
#include "dbMPinItr.h"  // IWYU pragma: keep
#include "dbMaster.h"
#include "dbTable.h"
#include "dbTechLayerAntennaRule.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "spdlog/fmt/ostr.h"  // IWYU pragma: keep

namespace odb {

template class dbTable<_dbMTerm>;

bool _dbMTerm::operator==(const _dbMTerm& rhs) const
{
  if (flags_.io_type != rhs.flags_.io_type) {
    return false;
  }

  if (flags_.sig_type != rhs.flags_.sig_type) {
    return false;
  }

  if (flags_.shape_type != rhs.flags_.shape_type) {
    return false;
  }

  if (flags_.must_join_all_ports != rhs.flags_.must_join_all_ports) {
    return false;
  }

  if (order_id_ != rhs.order_id_) {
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

  if (next_mterm_ != rhs.next_mterm_) {
    return false;
  }

  if (pins_ != rhs.pins_) {
    return false;
  }

  if (targets_ != rhs.targets_) {
    return false;
  }

  if (oxide1_ != rhs.oxide1_) {
    return false;
  }

  if (oxide2_ != rhs.oxide2_) {
    return false;
  }

  if (par_met_area_ != rhs.par_met_area_) {
    return false;
  }

  if (par_met_sidearea_ != rhs.par_met_sidearea_) {
    return false;
  }

  if (par_cut_area_ != rhs.par_cut_area_) {
    return false;
  }

  if (diffarea_ != rhs.diffarea_) {
    return false;
  }

  return true;
}

////////////////////////////////////////////////////////////////////
//
// _dbMTerm - Methods
//
////////////////////////////////////////////////////////////////////

_dbMTerm::~_dbMTerm()
{
  if (name_) {
    free(reinterpret_cast<void*>(name_));
  }

  for (auto elem : par_met_area_) {
    delete elem;
  }
  par_met_area_.clear();

  for (auto elem : par_met_sidearea_) {
    delete elem;
  }
  par_met_sidearea_.clear();

  for (auto elem : par_cut_area_) {
    delete elem;
  }
  par_cut_area_.clear();

  for (auto elem : diffarea_) {
    delete elem;
  }
  diffarea_.clear();
}

dbOStream& operator<<(dbOStream& stream, const _dbMTerm& mterm)
{
  const uint32_t* bit_field = reinterpret_cast<const uint32_t*>(&mterm.flags_);
  stream << *bit_field;
  stream << mterm.order_id_;
  stream << mterm.name_;
  stream << mterm.next_entry_;
  stream << mterm.next_mterm_;
  stream << mterm.pins_;
  stream << mterm.targets_;
  stream << mterm.oxide1_;
  stream << mterm.oxide2_;
  stream << mterm.par_met_area_;
  stream << mterm.par_met_sidearea_;
  stream << mterm.par_cut_area_;
  stream << mterm.diffarea_;
  return stream;
}

dbIStream& operator>>(dbIStream& stream, _dbMTerm& mterm)
{
  uint32_t* bit_field = reinterpret_cast<uint32_t*>(&mterm.flags_);
  stream >> *bit_field;
  if (!stream.getDatabase()->isSchema(kSchemaMustJoinAllPorts)) {
    mterm.flags_.must_join_all_ports = false;
  }
  stream >> mterm.order_id_;
  stream >> mterm.name_;
  stream >> mterm.next_entry_;
  stream >> mterm.next_mterm_;
  stream >> mterm.pins_;
  stream >> mterm.targets_;
  stream >> mterm.oxide1_;
  stream >> mterm.oxide2_;
  stream >> mterm.par_met_area_;
  stream >> mterm.par_met_sidearea_;
  stream >> mterm.par_cut_area_;
  stream >> mterm.diffarea_;
  return stream;
}

////////////////////////////////////////////////////////////////////
//
// dbMTerm - Methods
//
////////////////////////////////////////////////////////////////////

std::string dbMTerm::getName() const
{
  const _dbMTerm* mterm = impl(this);
  return mterm->name_;
}

char* dbMTerm::getName(dbInst* inst, char* ttname) const
{
  dbBlock* block = static_cast<dbBlock*>(inst->getImpl()->getOwner());
  dbMaster* master = inst->getMaster();
  return getName(block, master, ttname);
}

char* dbMTerm::getName(dbBlock* block, dbMaster* master, char* ttname) const
{
  char* mtname = const_cast<char*>(getConstName());
  char blk_left_bus_del, blk_right_bus_del, lib_left_bus_del, lib_right_bus_del;
  uint32_t ii = 0;
  block->getBusDelimiters(blk_left_bus_del, blk_right_bus_del);
  if (blk_left_bus_del == '\0' || blk_right_bus_del == '\0') {
    return mtname;
  }
  master->getLib()->getBusDelimiters(lib_left_bus_del, lib_right_bus_del);

  if (lib_left_bus_del != blk_left_bus_del
      || lib_right_bus_del != blk_right_bus_del) {
    while (mtname[ii] != '\0') {
      if (mtname[ii] == lib_left_bus_del) {
        ttname[ii] = blk_left_bus_del;
      } else if (mtname[ii] == lib_right_bus_del) {
        ttname[ii] = blk_right_bus_del;
      } else {
        ttname[ii] = mtname[ii];
      }
      ii++;
    }
    ttname[ii] = '\0';
    return ttname;
  }
  return mtname;
}

const char* dbMTerm::getConstName() const
{
  const _dbMTerm* mterm = impl(this);
  return mterm->name_;
}

dbSigType dbMTerm::getSigType() const
{
  const _dbMTerm* mterm = impl(this);
  return dbSigType(mterm->flags_.sig_type);
}

dbIoType dbMTerm::getIoType() const
{
  const _dbMTerm* mterm = impl(this);
  return dbIoType(mterm->flags_.io_type);
}

dbMTermShapeType dbMTerm::getShape() const
{
  const _dbMTerm* mterm = impl(this);
  return dbMTermShapeType(mterm->flags_.shape_type);
}

void dbMTerm::setMark(uint32_t v)
{
  _dbMTerm* mterm = impl(this);
  mterm->flags_.mark = v;
}
bool dbMTerm::isSetMark() const
{
  const _dbMTerm* mterm = impl(this);
  return mterm->flags_.mark > 0;
}

void dbMTerm::setMustJoinAllPorts(bool v)
{
  _dbMTerm* mterm = impl(this);
  mterm->flags_.must_join_all_ports = v;
}

bool dbMTerm::isMustJoinAllPorts() const
{
  const _dbMTerm* mterm = impl(this);
  return mterm->flags_.must_join_all_ports;
}

dbMaster* dbMTerm::getMaster() const
{
  return static_cast<dbMaster*>(getImpl()->getOwner());
}

dbSet<dbMPin> dbMTerm::getMPins() const
{
  const _dbMTerm* mterm = impl(this);
  _dbMaster* master = static_cast<_dbMaster*>(mterm->getOwner());
  return dbSet<dbMPin>(mterm, master->mpin_itr_);
}

Rect dbMTerm::getBBox() const
{
  Rect bbox;
  bbox.mergeInit();
  for (dbMPin* pin : getMPins()) {
    bbox.merge(pin->getBBox());
  }
  return bbox;
}

void* dbMTerm::staPort() const
{
  const _dbMTerm* mterm = impl(this);
  return mterm->sta_port_;
}

void dbMTerm::staSetPort(void* port)
{
  _dbMTerm* mterm = impl(this);
  mterm->sta_port_ = port;
}

int dbMTerm::getIndex() const
{
  const _dbMTerm* mterm = impl(this);
  return mterm->order_id_;
}

//
// Add entries for antenna info elements that are not model specific
//
void dbMTerm::addPartialMetalAreaEntry(double inval, dbTechLayer* refly)
{
  _dbMTerm* mterm = impl(this);
  _dbTechAntennaAreaElement::create(mterm->par_met_area_, inval, refly);
}

void dbMTerm::addPartialMetalSideAreaEntry(double inval, dbTechLayer* refly)
{
  _dbMTerm* mterm = impl(this);
  _dbTechAntennaAreaElement::create(mterm->par_met_sidearea_, inval, refly);
}

void dbMTerm::addPartialCutAreaEntry(double inval, dbTechLayer* refly)
{
  _dbMTerm* mterm = impl(this);
  _dbTechAntennaAreaElement::create(mterm->par_cut_area_, inval, refly);
}

void dbMTerm::addDiffAreaEntry(double inval, dbTechLayer* refly)
{
  _dbMTerm* mterm = impl(this);
  _dbTechAntennaAreaElement::create(mterm->diffarea_, inval, refly);
}

dbTechAntennaPinModel* dbMTerm::createDefaultAntennaModel()
{
  _dbMTerm* mterm = impl(this);
  _dbTechAntennaPinModel* m = impl(getDefaultAntennaModel());

  // Reinitialize the object to its default state...
  if (m != nullptr) {
    m->~_dbTechAntennaPinModel();
    new (m) _dbTechAntennaPinModel(mterm->getDatabase());
    m->mterm_ = getImpl()->getOID();
  } else {
    _dbMaster* master = static_cast<_dbMaster*>(mterm->getOwner());
    m = master->antenna_pin_model_tbl_->create();
    mterm->oxide1_ = m->getOID();
    m->mterm_ = getImpl()->getOID();
  }

  return pub(m);
}

dbTechAntennaPinModel* dbMTerm::createOxide2AntennaModel()
{
  _dbMTerm* mterm = impl(this);
  _dbTechAntennaPinModel* m = impl(getOxide2AntennaModel());

  // Reinitialize the object to its default state...
  if (m != nullptr) {
    m->~_dbTechAntennaPinModel();
    new (m) _dbTechAntennaPinModel(mterm->getDatabase());
    m->mterm_ = getImpl()->getOID();
  } else {
    _dbMaster* master = static_cast<_dbMaster*>(mterm->getOwner());
    m = master->antenna_pin_model_tbl_->create();
    mterm->oxide2_ = m->getOID();
    m->mterm_ = getImpl()->getOID();
  }

  return pub(m);
}

bool dbMTerm::hasDefaultAntennaModel() const
{
  const _dbMTerm* mterm = impl(this);
  return (mterm->oxide1_ != 0);
}

bool dbMTerm::hasOxide2AntennaModel() const
{
  const _dbMTerm* mterm = impl(this);
  return (mterm->oxide2_ != 0);
}

dbTechAntennaPinModel* dbMTerm::getDefaultAntennaModel() const
{
  const _dbMTerm* mterm = impl(this);

  if (mterm->oxide1_ == 0) {
    return nullptr;
  }

  _dbMaster* master = static_cast<_dbMaster*>(mterm->getOwner());
  return pub(master->antenna_pin_model_tbl_->getPtr(mterm->oxide1_));
}

dbTechAntennaPinModel* dbMTerm::getOxide2AntennaModel() const
{
  const _dbMTerm* mterm = impl(this);

  if (mterm->oxide2_ == 0) {
    return nullptr;
  }

  _dbMaster* master = static_cast<_dbMaster*>(mterm->getOwner());
  return pub(master->antenna_pin_model_tbl_->getPtr(mterm->oxide2_));
}

// Returns the impl-side tech that owns this mterm's master, or nullptr if
// the master is somehow not yet attached to a lib. Uses _dbLib::getTech
// (the lib-scoped accessor) instead of dbDatabase::getTech, which is not
// usable in multi-tech databases.
static _dbTech* getMTermTech(const _dbMTerm* mterm)
{
  _dbMaster* master = static_cast<_dbMaster*>(mterm->getOwner());
  if (master == nullptr) {
    return nullptr;
  }
  _dbLib* lib = static_cast<_dbLib*>(master->getOwner());
  return lib != nullptr ? lib->getTech() : nullptr;
}

void dbMTerm::getDiffArea(
    std::vector<std::pair<double, dbTechLayer*>>& data) const
{
  const _dbMTerm* mterm = impl(this);
  _dbTechAntennaPinModel::getAntennaValues(
      getMTermTech(mterm), mterm->diffarea_, data);
}

void dbMTerm::getPartialMetalArea(
    std::vector<std::pair<double, dbTechLayer*>>& data) const
{
  const _dbMTerm* mterm = impl(this);
  _dbTechAntennaPinModel::getAntennaValues(
      getMTermTech(mterm), mterm->par_met_area_, data);
}

void dbMTerm::getPartialMetalSideArea(
    std::vector<std::pair<double, dbTechLayer*>>& data) const
{
  const _dbMTerm* mterm = impl(this);
  _dbTechAntennaPinModel::getAntennaValues(
      getMTermTech(mterm), mterm->par_met_sidearea_, data);
}

void dbMTerm::getPartialCutArea(
    std::vector<std::pair<double, dbTechLayer*>>& data) const
{
  const _dbMTerm* mterm = impl(this);
  _dbTechAntennaPinModel::getAntennaValues(
      getMTermTech(mterm), mterm->par_cut_area_, data);
}

dbMTerm* dbMTerm::create(dbMaster* master,
                         const char* name,
                         dbIoType io_type,
                         dbSigType sig_type,
                         dbMTermShapeType shape_type)
{
  _dbMaster* master_impl = impl(master);

  if (master_impl->flags_.frozen || master_impl->mterm_hash_.hasMember(name)) {
    return nullptr;
  }

  _dbMTerm* mterm_impl = master_impl->mterm_tbl_->create();
  mterm_impl->name_ = strdup(name);
  mterm_impl->flags_.io_type = io_type.getValue();
  mterm_impl->flags_.shape_type = shape_type;
  master_impl->mterm_hash_.insert(mterm_impl);
  master_impl->mterm_cnt_++;

  dbMTerm* mterm = pub(mterm_impl);
  mterm->setSigType(sig_type);
  return mterm;
}

void dbMTerm::setSigType(dbSigType type)
{
  _dbMTerm* mterm = impl(this);
  mterm->flags_.sig_type = type.getValue();
  if (type == dbSigType::CLOCK) {
    getMaster()->setSequential(true);
  }
}

dbMTerm* dbMTerm::getMTerm(dbMaster* master, uint32_t oid)
{
  _dbMaster* master_impl = impl(master);
  return pub(master_impl->mterm_tbl_->getPtr(oid));
}

void _dbMTerm::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);

  info.children["name"].add(name_);

  // These fields have unusal pointer ownship semantics relative to
  // the rest of odb (not a table but a vector of owning pointers).
  // Should be just by value.
  info.children["_par_met_area"].add(par_met_area_);
  info.children["_par_met_area"].size
      += par_met_area_.size() * sizeof(_dbTechAntennaAreaElement);
  info.children["_par_met_sidearea"].add(par_met_sidearea_);
  info.children["_par_met_sidearea"].size
      += par_met_sidearea_.size() * sizeof(_dbTechAntennaAreaElement);
  info.children["_par_cut_area"].add(par_cut_area_);
  info.children["_par_cut_area"].size
      += par_cut_area_.size() * sizeof(_dbTechAntennaAreaElement);
  info.children["_diffarea"].add(diffarea_);
  info.children["_diffarea"].size
      += diffarea_.size() * sizeof(_dbTechAntennaAreaElement);
}

}  // namespace odb

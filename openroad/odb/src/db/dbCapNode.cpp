// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbCapNode.h"

#include <cassert>
#include <cstdint>
#include <utility>  // IWYU pragma: keep (std::cmp_less in asserts)
#include <vector>

#include "dbBlock.h"
#include "dbCCSeg.h"
#include "dbCCSegItr.h"
#include "dbCommon.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbJournal.h"
#include "dbNet.h"
#include "dbTable.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "utl/Logger.h"

namespace odb {

template class dbTable<_dbCapNode>;

bool _dbCapNode::operator==(const _dbCapNode& rhs) const
{
  if (flags_.name != rhs.flags_.name) {
    return false;
  }

  if (flags_.internal != rhs.flags_.internal) {
    return false;
  }

  if (flags_.iterm != rhs.flags_.iterm) {
    return false;
  }

  if (flags_.bterm != rhs.flags_.bterm) {
    return false;
  }

  if (flags_.branch != rhs.flags_.branch) {
    return false;
  }

  if (flags_.foreign != rhs.flags_.foreign) {
    return false;
  }

  if (flags_.childrenCnt != rhs.flags_.childrenCnt) {
    return false;
  }

  if (flags_.select != rhs.flags_.select) {
    return false;
  }

  if (node_num_ != rhs.node_num_) {
    return false;
  }

  if (net_ != rhs.net_) {
    return false;
  }

  if (next_ != rhs.next_) {
    return false;
  }

  if (cc_segs_ != rhs.cc_segs_) {
    return false;
  }

  return true;
}

////////////////////////////////////////////////////////////////////
//
// dbCapNode - Methods
//
////////////////////////////////////////////////////////////////////

bool dbCapNode::needAdjustCC(double ccThreshHold) const
{
  const uint32_t cornerCnt
      = (static_cast<dbBlock*>(getImpl()->getOwner()))->getCornerCount();
  for (dbCCSeg* cc : getCCSegs()) {
    for (uint32_t corner = 0; corner < cornerCnt; corner++) {
      uint32_t cid;
      if (cc->getTheOtherCapn(this, cid)->getNet()->getCcAdjustFactor() > 0) {
        continue;
      }
      if (cc->getCapacitance(corner) >= ccThreshHold) {
        return true;
      }
    }
  }
  return false;
}

bool dbCapNode::groundCC(float gndFactor)
{
  bool grounded = false;
  const uint32_t vicNetId = getNet()->getId();
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  const uint32_t cornerCnt = block->corners_per_block_;
  for (dbCCSeg* cc : getCCSegs()) {
    uint32_t cid;
    dbCapNode* agrNode = cc->getTheOtherCapn(this, cid);
    uint32_t agrNetId = agrNode->getNet()->getId();
    if (agrNetId < vicNetId) {
      continue;  //  avoid duplicate grounding
    }
    if (agrNetId == vicNetId) {
      getImpl()->getLogger()->warn(
          utl::ODB,
          24,
          "cc seg {} has both capNodes {} {} from the same net {} . "
          "ignored by groundCC .",
          cc->getId(),
          getId(),
          agrNode->getId(),
          agrNetId);
      continue;
    }
    grounded = true;
    for (uint32_t ii = 0; ii < cornerCnt; ii++) {
      const double deltaC = cc->getCapacitance(ii) * gndFactor;
      addCapacitance(deltaC, ii);
      agrNode->addCapacitance(deltaC, ii);
    }
  }
  return grounded;
}

void dbCapNode::adjustCC(uint32_t adjOrder,
                         float adjFactor,
                         std::vector<dbCCSeg*>& adjustedCC,
                         std::vector<dbNet*>& halonets)
{
  for (dbCCSeg* cc : getCCSegs()) {
    if (cc->isMarked()) {
      continue;
    }
    uint32_t cid;
    dbNet* agrNet = cc->getTheOtherCapn(this, cid)->getNet();
    if (agrNet->getCcAdjustFactor() > 0
        && agrNet->getCcAdjustOrder() < adjOrder) {
      continue;
    }
    adjustedCC.push_back(cc);
    cc->setMark(true);
    cc->adjustCapacitance(adjFactor);
    if (!agrNet->isMark_1ed()) {
      agrNet->setMark_1(true);
      halonets.push_back(agrNet);
    }
  }
}

void dbCapNode::adjustCapacitance(float factor, uint32_t corner)
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  assert(seg->flags_.foreign > 0);
  assert(corner < cornerCnt);
  float& value
      = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  float prev_value = value;
  value *= factor;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCapNode {}, adjustCapacitance {}, corner {}",
             seg->getId(),
             factor,
             corner);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCapNodeObj,
                            seg->getId(),
                            _dbCapNode::kCapacitance,
                            prev_value,
                            value,
                            static_cast<int>(corner));
  }
}

void dbCapNode::adjustCapacitance(float factor)
{
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  uint32_t corner;
  for (corner = 0; corner < cornerCnt; corner++) {
    adjustCapacitance(factor, corner);
  }
}

double dbCapNode::getCapacitance(uint32_t corner) const
{
  const _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  if (seg->flags_.foreign > 0) {
    assert(corner < cornerCnt);
    return (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  }
  return 0.0;
}

void dbCapNode::getGndCap(double* gndcap, double* totalcap) const
{
  const _dbCapNode* seg = impl(this);
  if (seg->flags_.foreign == 0) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  double gcap;
  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    gcap = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii];
    if (gndcap) {
      gndcap[ii] = gcap;
    }
    if (totalcap) {
      totalcap[ii] = gcap;
    }
  }
}

void dbCapNode::addGndCap(double* gndcap, double* totalcap)
{
  _dbCapNode* seg = impl(this);
  if (seg->flags_.foreign == 0) {
    return;
  }
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  double gcap;
  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    gcap = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii];
    if (gndcap) {
      gndcap[ii] += gcap;
    }
    if (totalcap) {
      totalcap[ii] += gcap;
    }
  }
}

void dbCapNode::accAllCcCap(double* totalcap, double miller_mult) const
{
  if (totalcap == nullptr || miller_mult == 0) {
    return;
  }
  for (dbCCSeg* cc : getCCSegs()) {
    cc->accAllCcCap(totalcap, miller_mult);
  }
}

void dbCapNode::getGndTotalCap(double* gndcap,
                               double* totalcap,
                               double miller_mult) const
{
  getGndCap(gndcap, totalcap);
  accAllCcCap(totalcap, miller_mult);
}

void dbCapNode::addGndTotalCap(double* gndcap,
                               double* totalcap,
                               double miller_mult)
{
  addGndCap(gndcap, totalcap);
  accAllCcCap(totalcap, miller_mult);
}

void dbCapNode::getCapTable(double* cap) const
{
  const _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    cap[ii] = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii];
  }
}

void dbCapNode::addCapnCapacitance(dbCapNode* other)
{
  _dbCapNode* seg = impl(this);
  _dbCapNode* oseg = impl(other);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  std::vector<double> prev_caps;
  for (uint32_t corner = 0; corner < cornerCnt; corner++) {
    float& value
        = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
    float& ovalue
        = (*block->c_val_tbl_)[((oseg->getOID() - 1) * cornerCnt) + 1 + corner];
    if (block->journal_) {
      prev_caps.push_back(value);
    }
    value += ovalue;
  }

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCapNode {}, other dbCapNode {}, addCapnCapacitance",
             seg->getId(),
             oseg->getId());

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCapNodeObj,
                            seg->getId(),
                            _dbCapNode::kAddCapnCapacitance,
                            oseg->getId(),
                            dbJournal::CornerValues{prev_caps});
  }
}

void dbCapNode::setCapacitance(double cap, int corner)
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  assert((corner >= 0) && std::cmp_less(corner, cornerCnt));
  float& value
      = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  float prev_value = value;
  value = static_cast<float>(cap);

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setCapacitance, corner {}, seg {}, prev: {}, new: {}",
             corner,
             seg->getId(),
             prev_value,
             value);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCapNodeObj,
                            seg->getId(),
                            _dbCapNode::kCapacitance,
                            prev_value,
                            value,
                            corner);
  }
}

void dbCapNode::addCapacitance(double cap, int corner)
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  assert((corner >= 0) && std::cmp_less(corner, cornerCnt));
  float& value
      = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  float prev_value = value;
  value += static_cast<float>(cap);

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: AddCapacitance, corner {}, seg {}, prev: {}, new: {}",
             corner,
             seg->getId(),
             prev_value,
             value);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCapNodeObj,
                            seg->getId(),
                            _dbCapNode::kCapacitance,
                            prev_value,
                            value,
                            corner);
  }
}

bool dbCapNode::isSelect() const
{
  const _dbCapNode* seg = impl(this);
  return seg->flags_.select > 0;
}
bool dbCapNode::isForeign() const
{
  const _dbCapNode* seg = impl(this);
  return seg->flags_.foreign > 0;
}
bool dbCapNode::isInternal() const
{
  const _dbCapNode* seg = impl(this);
  return seg->flags_.internal > 0;
}
bool dbCapNode::isTreeNode() const
{
  const _dbCapNode* seg = impl(this);
  uint32_t flags = seg->flags_.branch + seg->flags_.iterm + seg->flags_.bterm;
  return flags > 0;
}
bool dbCapNode::isBranch() const
{
  const _dbCapNode* seg = impl(this);
  return seg->flags_.branch > 0;
}
bool dbCapNode::isDangling() const
{
  return getChildrenCnt() <= 1 && !isTreeNode();
}

dbITerm* dbCapNode::getITerm(dbBlock* mblock) const
{
  const _dbCapNode* seg = impl(this);
  dbBlock* block = mblock ? mblock : static_cast<dbBlock*>(seg->getOwner());
  if (!seg->flags_.iterm) {
    return nullptr;
  }
  return dbITerm::getITerm(block, seg->node_num_);
}
dbBTerm* dbCapNode::getBTerm(dbBlock* mblock) const
{
  const _dbCapNode* seg = impl(this);
  dbBlock* block = mblock ? mblock : static_cast<dbBlock*>(seg->getOwner());
  if (!seg->flags_.bterm) {
    return nullptr;
  }
  return dbBTerm::getBTerm(block, seg->node_num_);
}
bool dbCapNode::isSourceTerm(dbBlock* mblock) const
{
  const _dbCapNode* seg = impl(this);
  dbBlock* block = mblock ? mblock : static_cast<dbBlock*>(seg->getOwner());
  dbIoType iotype;
  if (seg->flags_.iterm) {
    dbITerm* iterm = dbITerm::getITerm(block, seg->node_num_);
    iotype = iterm->getIoType();
    return iterm->getIoType() == dbIoType::OUTPUT;
  }
  if (seg->flags_.bterm) {
    dbBTerm* bterm = dbBTerm::getBTerm(block, seg->node_num_);
    iotype = bterm->getIoType();
    return bterm->getIoType() == dbIoType::INPUT;
  }
  return false;
}
bool dbCapNode::isInoutTerm(dbBlock* mblock) const
{
  const _dbCapNode* seg = impl(this);
  dbBlock* block = mblock ? mblock : static_cast<dbBlock*>(seg->getOwner());
  if (seg->flags_.iterm) {
    dbITerm* iterm = dbITerm::getITerm(block, seg->node_num_);
    return iterm->getIoType() == dbIoType::INOUT;
  }
  if (seg->flags_.bterm) {
    dbBTerm* bterm = dbBTerm::getBTerm(block, seg->node_num_);
    return bterm->getIoType() == dbIoType::INOUT;
  }
  return false;
}
bool dbCapNode::isITerm() const
{
  const _dbCapNode* seg = impl(this);
  return seg->flags_.iterm > 0;
}
bool dbCapNode::isName() const
{
  const _dbCapNode* seg = impl(this);
  return seg->flags_.name > 0;
}
bool dbCapNode::isBTerm() const
{
  const _dbCapNode* seg = impl(this);
  return seg->flags_.bterm > 0;
}

void dbCapNode::resetBTermFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.bterm = 0;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: resetBTermFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::resetITermFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.iterm = 0;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: resetITermFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::resetNameFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.name = 0;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: resetInternalFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::resetInternalFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.internal = 0;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: resetInternalFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::resetBranchFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.branch = 0;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: resetBranchFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::resetForeignFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.foreign = 0;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: resetForeignFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::setBTermFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.bterm = 1;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setBTermFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::setITermFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.iterm = 1;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setITermFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
uint32_t dbCapNode::incrChildrenCnt()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.childrenCnt++;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: incrChildrenCnt, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
  return seg->flags_.childrenCnt;
}
uint32_t dbCapNode::getChildrenCnt() const
{
  const _dbCapNode* seg = impl(this);
  return seg->flags_.childrenCnt;
}
void dbCapNode::setChildrenCnt(uint32_t cnt)
{
  _dbCapNode* seg = impl(this);
  seg->flags_.childrenCnt = cnt;
}
void dbCapNode::setBranchFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.branch = 1;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setBranchFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::setNameFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.name = 1;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setNameFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::setInternalFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.internal = 1;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setInternalFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::setForeignFlag()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.foreign = 1;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setForeignFlag, id: {}",
             getId());

  if (block->journal_) {
    block->journal_->updateField(
        this, _dbCapNode::kFlags, prev_flags, flagsToUInt(seg));
  }
}
void dbCapNode::setSelect(bool value)
{
  _dbCapNode* seg = impl(this);
  //_dbBlock * block = (_dbBlock *) getOwner();
  // uint32_t prev_flags = flagsToUInt(seg);
  seg->flags_.select = value ? 1 : 0;
}
void dbCapNode::setNode(uint32_t nodeid)
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_node = seg->node_num_;
  seg->node_num_ = nodeid;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setNode, id: {}, prev_node: {}, new node: {}",
             getId(),
             prev_node,
             nodeid);

  if (block->journal_) {
    block->journal_->updateField(this, _dbCapNode::kNodeNum, prev_node, nodeid);
  }
}
uint32_t dbCapNode::getNode() const
{
  const _dbCapNode* seg = impl(this);
  return seg->node_num_;
}

uint32_t dbCapNode::getShapeId() const
{
  const _dbCapNode* seg = impl(this);
  dbBlock* block = static_cast<dbBlock*>(seg->getOwner());
  if (seg->flags_.internal > 0) {
    return seg->node_num_;
  }
  if (seg->flags_.iterm > 0) {
    dbITerm* iterm = dbITerm::getITerm(block, seg->node_num_);
    if (!iterm->getNet() || !iterm->getNet()->getWire()) {
      return 0;
    }
    return iterm->getNet()->getWire()->getTermShapeJunctionId(iterm->getId());
  }
  dbBTerm* bterm = dbBTerm::getBTerm(block, seg->node_num_);
  if (!bterm->getNet() || !bterm->getNet()->getWire()) {
    return 0;
  }
  return bterm->getNet()->getWire()->getTermShapeJunctionId(-bterm->getId());
}

void dbCapNode::setSortIndex(uint32_t idx)
{
  _dbCapNode* seg = impl(this);
  //_dbBlock * block = (_dbBlock *) getOwner();
  seg->flags_.sort_index = idx;
}

uint32_t dbCapNode::getSortIndex() const
{
  const _dbCapNode* seg = impl(this);
  //_dbBlock * block = (_dbBlock *) getOwner();
  return seg->flags_.sort_index;
}

// void
// dbCapNode::setCoordY(int y)
//{
//    _dbCapNode * seg = (_dbCapNode *) this;
//    seg->_ycoord = y;
//}
//
// void
// dbCapNode::getCoordY(int & y)
//{
//    _dbCapNode * seg = (_dbCapNode *) this;
//    y = seg->_ycoord;
//}

bool dbCapNode::getTermCoords(int& x, int& y, dbBlock* mblock) const
{
  const _dbCapNode* seg = impl(this);
  dbBlock* block = mblock ? mblock : static_cast<dbBlock*>(seg->getOwner());
  if (seg->flags_.iterm > 0) {
    dbITerm* iterm = dbITerm::getITerm(block, seg->node_num_);
    return iterm->getAvgXY(&x, &y);
  }
  if (seg->flags_.bterm > 0) {
    dbBTerm* bterm = dbBTerm::getBTerm(block, seg->node_num_);
    return bterm->getFirstPinLocation(x, y);
  }
  return false;
}

dbSet<dbCCSeg> dbCapNode::getCCSegs() const
{
  const _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  return dbSet<dbCCSeg>(seg, block->cc_seg_itr_);
}

void dbCapNode::setNext(uint32_t nextid)
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_next = seg->next_;
  seg->next_ = nextid;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: capNode setNext, id: {}, prev_next: {}, new next: {}",
             getId(),
             prev_next,
             nextid);

  if (block->journal_) {
    block->journal_->updateField(this, _dbCapNode::kSetNext, prev_next, nextid);
  }
}
void dbCapNode::setNet(uint32_t netid)
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t prev_net = seg->net_;
  seg->net_ = netid;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: setNet, id: {}, prev_net: {}, new net: {}",
             getId(),
             prev_net,
             netid);

  if (block->journal_) {
    block->journal_->updateField(this, _dbCapNode::kSetNet, prev_net, netid);
  }
}
/*
 * This routine exposes the schema... Use an iterator!

dbCapNode *
dbCapNode::getNext(dbBlock *block_)
{
    _dbCapNode * seg = (_dbCapNode *) this;
    if (seg->_next==0)
        return nullptr;

    _dbBlock * block = (_dbBlock *) block_;
    return (dbCapNode *) block->_cap_node_tbl->getPtr( seg->_next );
}
*/

dbCapNode* dbCapNode::create(dbNet* net, uint32_t node, bool foreign)
{
  _dbNet* net_impl = impl(net);
  _dbBlock* block = static_cast<_dbBlock*>(net_impl->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  _dbCapNode* seg = block->cap_node_tbl_->create();

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCapNode::create, net id: {}, node: {}, foreign: {}",
             net_impl->getId(),
             node,
             foreign);

  if (block->journal_) {
    block->journal_->record(dbJournal::kCreateObject,
                            dbCapNodeObj,
                            net_impl->getId(),
                            node,
                            foreign);
  }

  seg->node_num_ = node;
  // seg->flags_._cnt = block->_num_corners;
  seg->flags_.select = 0;
  seg->flags_.sort_index = 0;

  if (foreign) {
    seg->flags_.foreign = 1;
    if (block->max_cap_node_id_ >= seg->getOID()) {
      for (uint32_t ii = 0; ii < cornerCnt; ii++) {
        (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii] = 0.0;
      }
    } else {
      block->max_cap_node_id_ = seg->getOID();
      [[maybe_unused]] uint32_t capIdx
          = block->c_val_tbl_->getIdx(cornerCnt, static_cast<float>(0.0));
      assert((seg->getOID() - 1) * cornerCnt + 1 == capIdx);
    }
  }
  seg->net_ = net_impl->getOID();
  seg->next_ = net_impl->cap_nodes_;
  net_impl->cap_nodes_ = seg->getOID();

  return pub(seg);
}
void dbCapNode::addToNet()
{
  _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  _dbNet* net = impl(dbNet::getNet(pub(block), seg->net_));

  seg->next_ = net->cap_nodes_;
  net->cap_nodes_ = seg->getOID();
}

void dbCapNode::destroy(dbCapNode* seg, bool destroyCC)
{
  _dbCapNode* seg_impl = impl(seg);
  _dbBlock* block = static_cast<_dbBlock*>(seg_impl->getOwner());
  _dbNet* net = impl(seg->getNet());

  for (uint32_t sid = seg_impl->cc_segs_; destroyCC && sid;
       sid = seg_impl->cc_segs_) {
    _dbCCSeg* s = block->cc_seg_tbl_->getPtr(sid);
    dbCCSeg::destroy(pub(s));
  }

  // unlink the cap-node from the net cap-node list
  dbId<_dbCapNode> c = net->cap_nodes_;
  _dbCapNode* p = nullptr;

  while (c != 0) {
    _dbCapNode* s = block->cap_node_tbl_->getPtr(c);

    if (s == seg_impl) {
      if (p == nullptr) {
        net->cap_nodes_ = s->next_;
      } else {
        p->next_ = s->next_;
      }
      break;
    }
    p = s;
    c = s->next_;
  }

  debugPrint(net->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCapNode::destroy, seg id: {}, net id: {}",
             seg_impl->getId(),
             net->getId());

  if (block->journal_) {
    block->journal_->record(
        dbJournal::kDeleteObject, dbCapNodeObj, seg_impl->getId());
  }

  dbProperty::destroyProperties(seg_impl);
  block->cap_node_tbl_->destroy(seg_impl);
}

dbSet<dbCapNode>::iterator dbCapNode::destroy(dbSet<dbCapNode>::iterator& itr)
{
  dbCapNode* bt = *itr;
  dbSet<dbCapNode>::iterator next = ++itr;
  destroy(bt);
  return next;
}
dbNet* dbCapNode::getNet() const
{
  const _dbCapNode* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  return dbNet::getNet(pub(block), seg->net_);
}

void dbCapNode::printCC() const
{
  const _dbCapNode* node = impl(this);
  dbBlock* block = static_cast<dbBlock*>(node->getOwner());
  uint32_t ccn = node->cc_segs_;
  if (ccn == 0) {
    return;
  }
  dbCCSeg* ccs = dbCCSeg::getCCSeg(block, ccn);
  getImpl()->getLogger()->info(utl::ODB, 25, "  capn {}", getId());
  ccs->printCapnCC(getId());
}

bool dbCapNode::checkCC() const
{
  const _dbCapNode* node = impl(this);
  dbBlock* block = static_cast<dbBlock*>(node->getOwner());
  uint32_t ccn = node->cc_segs_;
  if (ccn == 0) {
    return true;
  }
  dbCCSeg* ccs = dbCCSeg::getCCSeg(block, ccn);
  uint32_t rc = ccs->checkCapnCC(getId());
  return rc;
}

dbCapNode* dbCapNode::getCapNode(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->cap_node_tbl_->getPtr(oid));
}

void _dbCapNode::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

}  // namespace odb

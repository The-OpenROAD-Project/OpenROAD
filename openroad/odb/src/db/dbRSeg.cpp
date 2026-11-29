// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbRSeg.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include "dbBlock.h"
#include "dbCapNode.h"
#include "dbCore.h"
#include "dbDatabase.h"
#include "dbJournal.h"
#include "dbNet.h"
#include "dbTable.h"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbSet.h"
#include "odb/dbShape.h"
#include "utl/Logger.h"

namespace odb {

template class dbTable<_dbRSeg>;

bool _dbRSeg::operator==(const _dbRSeg& rhs) const
{
  if (flags_.path_dir != rhs.flags_.path_dir) {
    return false;
  }

  if (flags_.allocated_cap != rhs.flags_.allocated_cap) {
    return false;
  }

  if (source_ != rhs.source_) {
    return false;
  }

  if (target_ != rhs.target_) {
    return false;
  }

  if (xcoord_ != rhs.xcoord_) {
    return false;
  }

  if (ycoord_ != rhs.ycoord_) {
    return false;
  }

  if (next_ != rhs.next_) {
    return false;
  }

  return true;
}

////////////////////////////////////////////////////////////////////
//
// dbRSeg - Methods
//
////////////////////////////////////////////////////////////////////

double dbRSeg::getResistance(int corner) const
{
  const _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  assert((corner >= 0) && std::cmp_less(corner, cornerCnt));
  return (*block->r_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
}

void dbRSeg::getAllRes(double* res) const
{
  const _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    res[ii] = (*block->r_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii];
  }
}

void dbRSeg::addAllRes(double* res)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    res[ii] += (*block->r_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii];
  }
}

bool dbRSeg::updatedCap()
{
  _dbRSeg* seg = impl(this);
  return (seg->flags_.update_cap == 1);
}
bool dbRSeg::allocatedCap() const
{
  const _dbRSeg* seg = impl(this);
  return (seg->flags_.allocated_cap == 1);
}

bool dbRSeg::pathLowToHigh() const
{
  const _dbRSeg* seg = impl(this);
  return (seg->flags_.path_dir == 0);
}

void dbRSeg::addRSegCapacitance(dbRSeg* other)
{
  _dbRSeg* seg = impl(this);
  if (!seg->flags_.allocated_cap) {
    getTargetCapNode()->addCapnCapacitance(other->getTargetCapNode());
    return;
  }
  _dbRSeg* oseg = impl(other);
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
             "EDIT: dbRSeg {}, other dbRSeg {}, addRSegCapacitance",
             seg->getId(),
             oseg->getId());

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbRSegObj,
                            seg->getId(),
                            _dbRSeg::kAddRSegCapacitance,
                            oseg->getId(),
                            dbJournal::CornerValues{prev_caps});
  }
}

void dbRSeg::addRSegResistance(dbRSeg* other)
{
  _dbRSeg* seg = impl(this);
  _dbRSeg* oseg = impl(other);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  std::vector<double> prev_res;

  for (uint32_t corner = 0; corner < cornerCnt; corner++) {
    float& value
        = (*block->r_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
    float& ovalue
        = (*block->r_val_tbl_)[((oseg->getOID() - 1) * cornerCnt) + 1 + corner];
    if (block->journal_) {
      prev_res.push_back(value);
    }
    value += ovalue;
  }

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg {}, other dbRSeg {}, addRSegResistance",
             seg->getId(),
             oseg->getId());

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbRSegObj,
                            seg->getId(),
                            _dbRSeg::kAddRSegResistance,
                            oseg->getId(),
                            dbJournal::CornerValues{prev_res});
  }
}

void dbRSeg::setResistance(double res, int corner)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  assert((corner >= 0) && std::cmp_less(corner, cornerCnt));

  float& value
      = (*block->r_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  float prev_value = value;
  value = static_cast<float>(res);

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg {}, setResistance {}, corner {}",
             seg->getId(),
             res,
             corner);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbRSegObj,
                            seg->getId(),
                            _dbRSeg::kResistance,
                            prev_value,
                            value,
                            corner);
  }
}

void dbRSeg::adjustResistance(float factor, int corner)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  assert((corner >= 0) && std::cmp_less(corner, cornerCnt));

  float& value
      = (*block->r_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  float prev_value = value;
  value *= factor;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg {}, adjustResistance {}, corner {}",
             seg->getId(),
             factor,
             corner);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbRSegObj,
                            seg->getId(),
                            _dbRSeg::kResistance,
                            prev_value,
                            value,
                            corner);
  }
}

void dbRSeg::adjustResistance(float factor)
{
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  uint32_t corner;
  for (corner = 0; corner < cornerCnt; corner++) {
    adjustResistance(factor, corner);
  }
}

void dbRSeg::setCapacitance(double cap, int corner)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  if (!seg->flags_.allocated_cap) {
    fprintf(stdout, "WARNING: cap value storage is not allocated\n");
    return;
  }
  const bool prev_update_cap = seg->flags_.update_cap;
  seg->flags_.update_cap = 1;
  if (cap == 0.0) {
    seg->flags_.update_cap = 0;
  }

  assert((corner >= 0) && std::cmp_less(corner, cornerCnt));
  float& value
      = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  float prev_value = value;
  value = static_cast<float>(cap);

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg {}, setCapacitance {}, corner {}",
             seg->getId(),
             cap,
             corner);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbRSegObj,
                            seg->getId(),
                            _dbRSeg::kCapacitance,
                            prev_value,
                            value,
                            corner,
                            prev_update_cap,
                            static_cast<bool>(seg->flags_.update_cap));
  }
}

void dbRSeg::adjustSourceCapacitance(float factor, uint32_t corner)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());

  if (seg->flags_.allocated_cap != 0) {
    return;
  }
  dbCapNode* node = dbCapNode::getCapNode(pub(block), seg->source_);
  node->adjustCapacitance(factor, corner);
}

void dbRSeg::adjustCapacitance(float factor, uint32_t corner)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  if (seg->flags_.allocated_cap == 0) {
    _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
    dbCapNode* node = dbCapNode::getCapNode(pub(block), seg->target_);
    node->adjustCapacitance(factor, corner);
  } else {
    float& value
        = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
    float prev_value = value;
    value *= factor;

    debugPrint(getImpl()->getLogger(),
               utl::ODB,
               "DB_EDIT",
               2,
               "EDIT: dbRSeg {}, adjustCapacitance {}, corner {}",
               seg->getId(),
               value,
               corner);

    if (block->journal_) {
      block->journal_->record(dbJournal::kUpdateField,
                              dbRSegObj,
                              seg->getId(),
                              _dbRSeg::kCapacitance,
                              prev_value,
                              value,
                              static_cast<int>(corner),
                              static_cast<bool>(seg->flags_.update_cap),
                              static_cast<bool>(seg->flags_.update_cap));
    }
  }
}

void dbRSeg::adjustCapacitance(float factor)
{
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  uint32_t corner;
  for (corner = 0; corner < cornerCnt; corner++) {
    adjustCapacitance(factor, corner);
  }
}

double dbRSeg::getGroundCapacitance(int corner) const
{
  const _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  if (seg->flags_.allocated_cap == 0) {
    _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
    dbCapNode* node = dbCapNode::getCapNode(pub(block), seg->target_);
    return node->getCapacitance(corner);
  }
  assert((corner >= 0) && std::cmp_less(corner, cornerCnt));
  return (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
}

double dbRSeg::getTotalCapacitance(int corner) const
{
  return getCapacitance(corner, 1.0);
}

void dbRSeg::getGndCap(double* gndcap, double* totalcap) const
{
  const _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  double gcap;
  if (seg->flags_.allocated_cap == 0) {
    dbCapNode* node = dbCapNode::getCapNode(pub(block), seg->target_);
    node->getGndCap(gndcap, totalcap);
  } else {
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
}

void dbRSeg::addGndCap(double* gndcap, double* totalcap)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  double gcap;
  if (seg->flags_.allocated_cap == 0) {
    dbCapNode* node = dbCapNode::getCapNode(pub(block), seg->target_);
    node->addGndCap(gndcap, totalcap);
  } else {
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
}

dbCapNode* dbRSeg::getTargetCapNode() const
{
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  uint32_t target = getTargetNode();

  if (target == 0) {
    return nullptr;
  }

  _dbCapNode* n = block->cap_node_tbl_->getPtr(target);
  return pub(n);
}

dbCapNode* dbRSeg::getSourceCapNode() const
{
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  uint32_t source = getSourceNode();

  if (source == 0) {
    return nullptr;
  }

  _dbCapNode* n = block->cap_node_tbl_->getPtr(source);
  return pub(n);
}

double dbRSeg::getCapacitance(const int corner, const double miller_mult) const
{
  const double cap = getGroundCapacitance(corner);

  dbCapNode* targetCapNode = getTargetCapNode();

  if (targetCapNode == nullptr) {
    return cap;
  }

  double ccCap = 0.0;
  for (dbCCSeg* cc : targetCapNode->getCCSegs()) {
    ccCap += cc->getCapacitance(corner);
  }

  return cap + (miller_mult * ccCap);
}

void dbRSeg::getGndTotalCap(double* gndcap,
                            double* totalcap,
                            double miller_mult) const
{
  getGndCap(gndcap, totalcap);
  getTargetCapNode()->accAllCcCap(totalcap, miller_mult);
}

void dbRSeg::addGndTotalCap(double* gndcap,
                            double* totalcap,
                            double miller_mult)
{
  addGndCap(gndcap, totalcap);
  getTargetCapNode()->accAllCcCap(totalcap, miller_mult);
}

void dbRSeg::getCcSegs(std::vector<dbCCSeg*>& ccsegs) const
{
  ccsegs.clear();

  const uint32_t target = getTargetNode();

  for (dbCapNode* n : getNet()->getCapNodes()) {
    if (n->getNode() == target) {
      for (dbCCSeg* cc : n->getCCSegs()) {
        ccsegs.push_back(cc);
      }

      break;
    }
  }
}

void dbRSeg::printCcSegs() const
{
  std::vector<dbCCSeg*> ccsegs;
  getCcSegs(ccsegs);
  getImpl()->getLogger()->info(
      utl::ODB, 54, "CC segs of RSeg {}-{}", getSourceNode(), getTargetNode());
}

void dbRSeg::printCC() const
{
  getImpl()->getLogger()->info(utl::ODB, 56, "rseg {}", getId());
  getTargetCapNode()->printCC();
}

bool dbRSeg::checkCC() const
{
  return getTargetCapNode()->checkCC();
}

void dbRSeg::getCapTable(double* cap) const
{
  const _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  if (seg->flags_.allocated_cap == 0) {
    _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
    dbCapNode* node = dbCapNode::getCapNode(pub(block), seg->target_);
    node->getCapTable(cap);
  } else {
    for (uint32_t ii = 0; ii < cornerCnt; ii++) {
      cap[ii]
          = (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii];
    }
  }
}

uint32_t dbRSeg::getSourceNode() const
{
  const _dbRSeg* seg = impl(this);
  return seg->source_;
}

void dbRSeg::setNext(uint32_t next_id)
{
  _dbRSeg* seg = impl(this);
  seg->next_ = next_id;
}

void dbRSeg::setSourceNode(uint32_t nodeid)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg {}, setSourceNode {}",
             seg->getId(),
             nodeid);

  if (block->journal_) {
    block->journal_->updateField(this, _dbRSeg::kSource, seg->source_, nodeid);
  }

  seg->source_ = nodeid;
}

void dbRSeg::setTargetNode(uint32_t nodeid)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg {}, setTargetNode {}",
             seg->getId(),
             nodeid);

  if (block->journal_) {
    block->journal_->updateField(this, _dbRSeg::kTarget, seg->target_, nodeid);
  }

  seg->target_ = nodeid;
}

uint32_t dbRSeg::getTargetNode() const
{
  const _dbRSeg* seg = impl(this);
  return seg->target_;
}

uint32_t dbRSeg::getShapeId() const
{
  const _dbRSeg* seg = impl(this);
  dbBlock* block = static_cast<dbBlock*>(seg->getOwner());
  dbCapNode* node = dbCapNode::getCapNode(block, seg->target_);
  return node->getShapeId();
}

void dbRSeg::setCoords(int x, int y)
{
  _dbRSeg* seg = impl(this);
  const int prev_x = seg->xcoord_;
  const int prev_y = seg->ycoord_;
  seg->xcoord_ = x;
  seg->ycoord_ = y;
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg {}, setCoords {} {}",
             seg->getId(),
             x,
             y);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbRSegObj,
                            seg->getId(),
                            _dbRSeg::kCoordinates,
                            prev_x,
                            x,
                            prev_y,
                            y);
  }
}

void dbRSeg::getCoords(int& x, int& y) const
{
  const _dbRSeg* seg = impl(this);
  // dbBlock * block = (dbBlock *) getOwner();
  //    dbCapNode *node= dbCapNode::getCapNode(block, seg->_target);
  //    if (node->getTermCoords(x, y))
  //        return;
  x = seg->xcoord_;
  y = seg->ycoord_;
  // node->getCoordY(y);
}

uint32_t dbRSeg::getLengthWidth(uint32_t& w) const
{
  dbShape s;
  dbWire* wire = getNet()->getWire();
  wire->getShape(getShapeId(), s);

  w = std::min(s.getDX(), s.getDY());

  return std::max(s.getDX(), s.getDY());
}

dbNet* dbRSeg::getNet() const
{
  const _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  dbCapNode* node = dbCapNode::getCapNode(pub(block), seg->target_);
  return node->getNet();
}

void dbRSeg::updateShapeId(uint32_t nsid)
{
  _dbRSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  dbCapNode* node = dbCapNode::getCapNode(pub(block), seg->target_);
  if (node->isITerm() || node->isBTerm()) {
    return;
  }
  node->setNode(nsid);
}

dbRSeg* dbRSeg::create(dbNet* net,
                       int x,
                       int y,
                       uint32_t path_dir,
                       bool allocate_cap)
{
  _dbNet* net_impl = impl(net);
  _dbBlock* block = static_cast<_dbBlock*>(net_impl->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;

  debugPrint(net->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg create 2, net id {}, x: {}, y: {}, path_dir: {}, "
             "allocate_cap: {}",
             net_impl->getId(),
             x,
             y,
             path_dir,
             allocate_cap);

  if (block->journal_) {
    block->journal_->record(dbJournal::kCreateObject,
                            dbRSegObj,
                            net_impl->getId(),
                            x,
                            y,
                            path_dir,
                            allocate_cap);
  }

  _dbRSeg* seg = block->r_seg_tbl_->create();
  uint32_t valueMem = 0;

  if (block->max_rseg_id_ >= seg->getOID()) {
    valueMem = 1;
  } else {
    block->max_rseg_id_ = seg->getOID();
  }

  seg->xcoord_ = x;
  seg->ycoord_ = y;

  seg->flags_.path_dir = path_dir;
  // seg->flags_._cnt = block->_num_corners;

  if (valueMem) {
    for (uint32_t ii = 0; ii < cornerCnt; ii++) {
      (*block->r_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii] = 0.0;
    }
  } else {
    [[maybe_unused]] uint32_t resIdx
        = block->r_val_tbl_->getIdx(cornerCnt, static_cast<float>(0.0));
    assert((seg->getOID() - 1) * cornerCnt + 1 == resIdx);
  }

  // seg->_resIdx= block->_r_val_tbl->size();
  // int i;
  // for( i = 0; i < seg->flags_._cnt; ++i )
  //{
  // block->_r_val_tbl->push_back(0.0);
  //}

  if (allocate_cap) {
    seg->flags_.allocated_cap = 1;

    if (valueMem) {
      for (uint32_t ii = 0; ii < cornerCnt; ii++) {
        (*block->c_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii] = 0.0;
      }
    } else {
      [[maybe_unused]] const uint32_t capIdx
          = block->c_val_tbl_->getIdx(cornerCnt, static_cast<float>(0.0));
      assert((seg->getOID() - 1) * cornerCnt + 1 == capIdx);
    }

    // seg->_capIdx= block->_c_val_tbl->size();
    // for( i = 0; i < seg->flags_._cnt; ++i )
    //{
    // block->_c_val_tbl->push_back(0.0);
    //}
  }

  /* OPT-MEM
  //    seg->_res = (float *) safe_malloc(sizeof(float)*seg->flags_._cnt);
  //
  //    int i;
  //
  //    for( i = 0; i < seg->flags_._cnt; ++i )
  //    {
  //        seg->_res[i] = 0.0;
  //    }
  //
  //    seg->_cap= nullptr;
  //    if (allocate_cap)
  //    {
  //        seg->flags_._allocated_cap= 1;
  //        seg->_cap =
  //             (float *) safe_malloc( sizeof(float) * seg->flags_._cnt );
  //
  //        int i;
  //        for( i = 0; i < seg->flags_._cnt; ++i )
  //        {
  //            seg->_cap[i] = 0.0;
  //        }
  //    }
  */
  // seg->_net = net->getOID();
  seg->next_ = net_impl->r_segs_;
  net_impl->r_segs_ = seg->getOID();
  return pub(seg);
}
bool dbRSeg::addToNet()
{
  dbCapNode* cap_node = getTargetCapNode();
  if (cap_node == nullptr) {
    cap_node = getSourceCapNode();
    if (cap_node == nullptr) {
      getImpl()->getLogger()->warn(
          utl::ODB, 57, "Cannot find cap nodes for Rseg {}", this->getId());
      return false;
    }
  }

  _dbCapNode* seg = impl(cap_node);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  _dbNet* net = impl(dbNet::getNet(pub(block), seg->net_));

  _dbRSeg* rseg = impl(this);
  rseg->next_ = net->r_segs_;
  net->r_segs_ = rseg->getOID();

  return true;
}

void dbRSeg::destroy(dbRSeg* seg, dbNet* net)
{
  _dbRSeg* seg_impl = impl(seg);
  _dbNet* net_impl = impl(net);
  _dbBlock* block = static_cast<_dbBlock*>(seg_impl->getOwner());

  debugPrint(net->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg destroy seg {}, net {} ({})",
             seg_impl->getId(),
             net_impl->getId(),
             (block->journal_ ? block->journal_->size() : 0));

  if (block->journal_) {
    block->journal_->record(dbJournal::kDeleteObject,
                            dbRSegObj,
                            seg_impl->getId(),
                            net_impl->getId());
  }
  debugPrint(net->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg destroyed seg {}, net {} ({}) ({} {})",
             seg_impl->getId(),
             net_impl->getId(),
             (block->journal_ ? block->journal_->size() : 0),
             (void*) block,
             (void*) (block->journal_));

  dbId<_dbRSeg> c = net_impl->r_segs_;
  _dbRSeg* p = nullptr;

  while (c != 0) {
    _dbRSeg* s = block->r_seg_tbl_->getPtr(c);

    if (s == seg_impl) {
      if (p == nullptr) {
        net_impl->r_segs_ = s->next_;
      } else {
        p->next_ = s->next_;
      }
      break;
    }
    p = s;
    c = s->next_;
  }

  dbProperty::destroyProperties(seg_impl);
  block->r_seg_tbl_->destroy(seg_impl);
}

void dbRSeg::destroyS(dbRSeg* seg)
{
  _dbRSeg* seg_impl = impl(seg);
  _dbBlock* block = static_cast<_dbBlock*>(seg_impl->getOwner());

  debugPrint(seg->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbRSeg simple destroy seg {}",
             seg_impl->getId());

  if (block->journal_) {
    block->journal_->record(
        dbJournal::kDeleteObject, dbRSegObj, seg_impl->getId(), 0U);
  }
  dbProperty::destroyProperties(seg_impl);
  block->r_seg_tbl_->destroy(seg_impl);
}

void dbRSeg::destroy(dbRSeg* seg)
{
  dbRSeg::destroy(seg, seg->getNet());
}

dbSet<dbRSeg>::iterator dbRSeg::destroy(dbSet<dbRSeg>::iterator& itr)
{
  dbRSeg* bt = *itr;
  dbSet<dbRSeg>::iterator next = ++itr;
  destroy(bt);
  return next;
}

dbRSeg* dbRSeg::getRSeg(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->r_seg_tbl_->getPtr(oid));
}

void dbRSeg::mergeRCs(std::vector<dbRSeg*>& mrsegs)
{
  uint32_t rsegcnt = mrsegs.size();
  dbRSeg* finalRSeg = mrsegs[rsegcnt - 1];
  if (rsegcnt <= 1) {
    // finalRSeg->setNext(0);
    setNext(finalRSeg->getId());
    // finalRSeg->setSourceNode(getTargetNode());
    return;
  }
  std::vector<dbCCSeg*> mCcSegs;
  std::vector<dbCapNode*> otherCapns;
  mCcSegs.push_back(nullptr);
  otherCapns.push_back(nullptr);
  dbRSeg* rseg;
  dbCapNode* tgtCapNode;
  dbCapNode* ccCapNode;
  dbCapNode* finalCapNode = finalRSeg->getTargetCapNode();
  dbCCSeg *ccSeg, *tccSeg;
  int ii;
  uint32_t cid;
  for (ii = rsegcnt - 1; ii >= 0; ii--) {
    rseg = mrsegs[ii];
    tgtCapNode = rseg->getTargetCapNode();
    dbSet<dbCCSeg> ccSegs = tgtCapNode->getCCSegs();
    dbSet<dbCCSeg>::iterator ccitr;
    for (ccitr = ccSegs.begin(); ccitr != ccSegs.end();) {
      ccSeg = *ccitr;
      ccitr++;
      ccCapNode = ccSeg->getTheOtherCapn(tgtCapNode, cid);
      uint32_t ccidx = ccCapNode->getSortIndex();
      if (ccidx == 0) {
        if (tgtCapNode != finalCapNode) {  // plug to finalCapNode
          ccSeg->swapCapnode(tgtCapNode, finalCapNode);
        }
        mCcSegs.push_back(ccSeg);
        otherCapns.push_back(ccCapNode);
        ccCapNode->setSortIndex(mCcSegs.size() - 1);
        continue;
      }
      tccSeg = mCcSegs[ccidx];
      tccSeg->addCcCapacitance(ccSeg);
      // if (tgtCapNode != finalCapNode)
      // destroy ccSeg - unlink only ccCapNode
      // else
      // destroy ccSeg
      dbCCSeg::destroy(ccSeg);
    }
    if (tgtCapNode != finalCapNode) {
      finalRSeg->addRSegCapacitance(rseg);
      finalRSeg->addRSegResistance(rseg);
      // dbRSeg::destroy(rseg);
      // dbCapNode::destroy(tgtCapNode, false/*destroyCC*/);
    }
  }
  for (ii = 1; std::cmp_less(ii, otherCapns.size()); ii++) {
    otherCapns[ii]->setSortIndex(0);
  }
  // finalRSeg->setNext(0);
  setNext(finalRSeg->getId());
  finalRSeg->setSourceNode(mrsegs[0]->getSourceNode());
  for (ii = rsegcnt - 2; ii >= 0; ii--) {
    rseg = mrsegs[ii];
    tgtCapNode = rseg->getTargetCapNode();
    dbRSeg::destroy(rseg);
    dbCapNode::destroy(tgtCapNode, false /*destroyCC*/);
  }
}

void _dbRSeg::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

}  // namespace odb

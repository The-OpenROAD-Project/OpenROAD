// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "dbCCSeg.h"

#include <cassert>
#include <cstdint>
#include <optional>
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
#include "utl/Logger.h"

namespace odb {

template class dbTable<_dbCCSeg>;

bool _dbCCSeg::operator==(const _dbCCSeg& rhs) const
{
  if (flags_.spef_mark_1 != rhs.flags_.spef_mark_1) {
    return false;
  }

  if (flags_.mark != rhs.flags_.mark) {
    return false;
  }

  if (flags_.inFileCnt != rhs.flags_.inFileCnt) {
    return false;
  }

  if (cap_node_[0] != rhs.cap_node_[0]) {
    return false;
  }

  if (cap_node_[1] != rhs.cap_node_[1]) {
    return false;
  }

  if (next_[0] != rhs.next_[0]) {
    return false;
  }

  if (next_[1] != rhs.next_[1]) {
    return false;
  }

  return true;
}

////////////////////////////////////////////////////////////////////
//
// dbCCSeg - Methods
//
////////////////////////////////////////////////////////////////////

void dbCCSeg::adjustCapacitance(float factor, int corner)
{
  _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());

  float& value
      = (*block->cc_val_tbl_)[((seg->getOID() - 1) * block->corners_per_block_)
                              + 1 + corner];
  float prev_value = value;
  value *= factor;

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg {}, adjustCapacitance {}, corner {}",
             seg->getId(),
             factor,
             corner);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCCSegObj,
                            seg->getId(),
                            _dbCCSeg::kCapacitance,
                            prev_value,
                            value,
                            corner);
  }
}

void dbCCSeg::adjustCapacitance(float factor)
{
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  uint32_t corner;
  for (corner = 0; corner < block->corners_per_block_; corner++) {
    adjustCapacitance(factor, corner);
  }
}

double dbCCSeg::getCapacitance(int corner) const
{
  const _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  assert((corner >= 0) && ((uint32_t) corner < cornerCnt));
  return (*block->cc_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
}

void dbCCSeg::accAllCcCap(double* ttcap, double miller_mult) const
{
  const _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    ttcap[ii]
        += (*block->cc_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii]
           * miller_mult;
  }
}

void dbCCSeg::getAllCcCap(double* ttcap) const
{
  const _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    ttcap[ii]
        = (*block->cc_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii];
  }
}

void dbCCSeg::setAllCcCap(double* ttcap)
{
  _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  std::vector<double> prev_caps;
  if (block->journal_) {
    prev_caps.resize(cornerCnt);
    getAllCcCap(prev_caps.data());
  }
  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    (*block->cc_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii]
        = ttcap[ii];
  }
  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg::setAllCcCap, ccseg: {}, caps: {}",
             seg->getId(),
             ttcap[0]);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCCSegObj,
                            getId(),
                            _dbCCSeg::kSetAllCcCap,
                            dbJournal::CornerValues{prev_caps},
                            dbJournal::CornerValues{{ttcap, cornerCnt}});
  }
}

void dbCCSeg::setCapacitance(double cap, int corner)
{
  _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  assert((corner >= 0) && ((uint32_t) corner < cornerCnt));

  float& value
      = (*block->cc_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  float prev_value = value;
  value = static_cast<float>(cap);

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg {}, setCapacitance {}, corner {}",
             seg->getId(),
             value,
             corner);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCCSegObj,
                            seg->getId(),
                            _dbCCSeg::kCapacitance,
                            prev_value,
                            value,
                            corner);
  }
}

void dbCCSeg::addCapacitance(double cap, int corner)
{
  _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  uint32_t cornerCnt = block->corners_per_block_;
  assert((corner >= 0) && ((uint32_t) corner < cornerCnt));

  float& value
      = (*block->cc_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + corner];
  float prev_value = value;
  value += static_cast<float>(cap);

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg {}, addCapacitance {}, corner {}",
             seg->getId(),
             value,
             corner);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCCSegObj,
                            seg->getId(),
                            _dbCCSeg::kCapacitance,
                            prev_value,
                            value,
                            corner);
  }
}

void dbCCSeg::addCcCapacitance(dbCCSeg* other)
{
  _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  _dbCCSeg* oseg = impl(other);
  uint32_t cornerCnt = block->corners_per_block_;
  std::vector<double> prev_caps;
  if (block->journal_) {
    prev_caps.resize(cornerCnt);
    getAllCcCap(prev_caps.data());
  }

  for (uint32_t ii = 0; ii < cornerCnt; ii++) {
    float& value
        = (*block->cc_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii];
    float& ovalue
        = (*block->cc_val_tbl_)[((oseg->getOID() - 1) * cornerCnt) + 1 + ii];
    value += ovalue;
  }

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg {}, other dbCCSeg {}, addCcCapacitance",
             seg->getOID(),
             oseg->getOID());

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCCSegObj,
                            seg->getId(),
                            _dbCCSeg::kAddCcCapacitance,
                            oseg->getId(),
                            dbJournal::CornerValues{prev_caps});
  }
}

dbCapNode* dbCCSeg::getSourceCapNode() const
{
  const _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  _dbCapNode* n = block->cap_node_tbl_->getPtr(seg->cap_node_[0]);
  return pub(n);
}

dbCapNode* dbCCSeg::getTargetCapNode() const
{
  const _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  _dbCapNode* n = block->cap_node_tbl_->getPtr(seg->cap_node_[1]);
  return pub(n);
}

uint32_t dbCCSeg::getSourceNodeNum() const
{
  dbCapNode* n = getSourceCapNode();
  return n->getNode();
}

/*
void
dbCCSeg::setSourceNode( uint32_t source_node )
{
    _dbCCSeg * seg = (_dbCCSeg *) this;
    seg->_source_cap_node = source_node;
}
*/

uint32_t dbCCSeg::getTargetNodeNum() const
{
  dbCapNode* n = getTargetCapNode();
  return n->getNode();
}

/*
void
dbCCSeg::setTargetNode( uint32_t target_node )
{
    _dbCCSeg * seg = (_dbCCSeg *) this;
    seg->_target_cap_node = target_node;
}
*/

dbNet* dbCCSeg::getSourceNet() const
{
  dbCapNode* node = getSourceCapNode();
  return node->getNet();
}

dbNet* dbCCSeg::getTargetNet() const
{
  dbCapNode* node = getTargetCapNode();
  return node->getNet();
}

uint32_t dbCCSeg::getInfileCnt() const
{
  const _dbCCSeg* seg = impl(this);
  return seg->flags_.inFileCnt;
}

void dbCCSeg::incrInfileCnt()
{
  _dbCCSeg* seg = impl(this);
  seg->flags_.inFileCnt++;
}

bool dbCCSeg::isMarked() const
{
  const _dbCCSeg* seg = impl(this);
  return seg->flags_.mark == 1;
}

void dbCCSeg::setMark(bool value)
{
  _dbCCSeg* seg = impl(this);
  seg->flags_.mark = value ? 1 : 0;
}

void dbCCSeg::printCapnCC(uint32_t capn) const
{
  const _dbCCSeg* seg = impl(this);
  uint32_t sidx;
  if (capn == seg->cap_node_[0]) {
    sidx = 0;
  } else if (capn == seg->cap_node_[1]) {
    sidx = 1;
  } else {
    debugPrint(getImpl()->getLogger(),
               utl::ODB,
               "DB_EDIT",
               2,
               "ccSeg {} has capnd {} {}, not {} !",
               getId(),
               (uint32_t) seg->cap_node_[0],
               (uint32_t) seg->cap_node_[1],
               capn);
    return;
  }
  getImpl()->getLogger()->info(
      utl::ODB,
      21,
      "    ccSeg={} capn0={} next0={} capn1={} next1={}",
      getId(),
      static_cast<uint32_t>(seg->cap_node_[0]),
      static_cast<uint32_t>(seg->next_[0]),
      static_cast<uint32_t>(seg->cap_node_[1]),
      static_cast<uint32_t>(seg->next_[1]));
  if (seg->next_[sidx] == 0) {
    return;
  }
  dbBlock* block = static_cast<dbBlock*>(seg->getOwner());
  dbCCSeg* nseg = getCCSeg(block, seg->next_[sidx]);
  nseg->printCapnCC(capn);
}

bool dbCCSeg::checkCapnCC(uint32_t capn) const
{
  const _dbCCSeg* seg = impl(this);
  uint32_t sidx;
  if (capn == seg->cap_node_[0]) {
    sidx = 0;
  } else if (capn == seg->cap_node_[1]) {
    sidx = 1;
  } else {
    getImpl()->getLogger()->info(utl::ODB,
                                 22,
                                 "ccSeg {} has capnd {} {}, not {} !",
                                 getId(),
                                 static_cast<uint32_t>(seg->cap_node_[0]),
                                 static_cast<uint32_t>(seg->cap_node_[1]),
                                 capn);
    return false;
  }
  if (seg->next_[sidx] == 0) {
    return true;
  }
  dbBlock* block = static_cast<dbBlock*>(seg->getOwner());
  dbCCSeg* nseg = getCCSeg(block, seg->next_[sidx]);
  bool rc = nseg->checkCapnCC(capn);
  return rc;
}

/*
 * TODO: ????
dbCCSeg *
dbCCSeg::relinkTgtCC (dbNet *net_, dbCCSeg *pseg_, uint32_t src_cap_node,
uint32_t tgt_cap_node)
{
    _dbNet *tnet = (_dbNet *)net_;
    _dbCCSeg *pseg = (_dbCCSeg *)pseg_;
    if (pseg && src_cap_node==0 && tgt_cap_node==0)
    {
        tnet->_cc_tgt_segs = pseg->getOID();
        return nullptr;
    }
    dbTable<_dbCCSeg> *cct = ((_dbBlock *)tnet->getOwner())->_cc_seg_tbl;
    _dbCCSeg *seg;
    uint32_t psid = 0;
    uint32_t tsid;
    for (tsid = tnet->_cc_tgt_segs; tsid; tsid = seg->_next_target)
    {
        seg = cct->getPtr(tsid);
        if (seg->_source_cap_node == src_cap_node &&
            seg->_target_cap_node == tgt_cap_node)
            break;
        psid = tsid;
    }
    if (!tsid)
        return nullptr;
    if (psid)
        cct->getPtr(psid)->_next_target = seg->_next_target;
    else
        tnet->_cc_tgt_segs = seg->_next_target;
    seg->_next_target = 0;
    if (pseg)
        ((_dbCCSeg *)pseg)->_next_target = tsid;
    return (dbCCSeg *) seg;
}
*/

static _dbCCSeg* findParallelCCSeg(_dbBlock* block,
                                   _dbCapNode* src,
                                   _dbCapNode* tgt,
                                   bool reInsert)
{
  uint32_t src_id = src->getOID();
  uint32_t tgt_id = tgt->getOID();
  _dbCCSeg* pccs = nullptr;
  _dbCCSeg* ccs = nullptr;
  uint32_t seg;

  for (seg = tgt->cc_segs_; seg;) {
    ccs = block->cc_seg_tbl_->getPtr(seg);

    if (ccs->cap_node_[0] == tgt_id && ccs->cap_node_[1] == src_id) {
      break;
    }

    if (ccs->cap_node_[1] == tgt_id && ccs->cap_node_[0] == src_id) {
      break;
    }

    pccs = ccs;
    seg = ccs->next(tgt_id);
  }
  if (!seg) {
    return nullptr;
  }
  if (!pccs || !reInsert) {
    return ccs;
  }
  pccs->next_[pccs->idx(tgt_id)] = ccs->next(tgt_id);
  ccs->next_[ccs->idx(tgt_id)] = tgt->cc_segs_;
  tgt->cc_segs_ = ccs->getOID();
  return ccs;
}

dbCCSeg* dbCCSeg::findCC(dbCapNode* nodeA, dbCapNode* nodeB)
{
  _dbBlock* block = static_cast<_dbBlock*>(nodeA->getImpl()->getOwner());
  _dbCCSeg* seg = findParallelCCSeg(block, impl(nodeA), impl(nodeB), false);
  return pub(seg);
}

dbCCSeg* dbCCSeg::create(dbCapNode* nodeA, dbCapNode* nodeB, bool mergeParallel)
{
  _dbBlock* block = static_cast<_dbBlock*>(nodeA->getImpl()->getOwner());

  uint32_t srcNetId = nodeA->getNet()->getImpl()->getOID();
  uint32_t tgtNetId = nodeB->getNet()->getImpl()->getOID();

  _dbCapNode* src = impl(nodeA);
  _dbCapNode* tgt = impl(nodeB);
  if (srcNetId > tgtNetId) {
    src = impl(nodeB);
    tgt = impl(nodeA);
  }

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg::create, nodeA = {}, nodeB = {}, merge = {}",
             src->getOID(),
             tgt->getOID(),
             mergeParallel);

  if (block->journal_) {
    block->journal_->record(dbJournal::kCreateObject,
                            dbCCSegObj,
                            src->getOID(),
                            tgt->getOID(),
                            mergeParallel);
  }

  _dbCCSeg* seg;
  if (mergeParallel) {
    seg = findParallelCCSeg(block, src, tgt, true);
    if (seg) {
      return pub(seg);
    }
  }

  seg = block->cc_seg_tbl_->create();
  // seg->flags_._cnt = block->_num_corners;

  // set corner values
  uint32_t cornerCnt = block->corners_per_block_;
  if (block->max_cc_seg_id_ >= seg->getOID()) {
    for (uint32_t ii = 0; ii < cornerCnt; ii++) {
      (*block->cc_val_tbl_)[((seg->getOID() - 1) * cornerCnt) + 1 + ii] = 0.0;
    }
  } else {
    block->max_cc_seg_id_ = seg->getOID();
    [[maybe_unused]] uint32_t ccCapIdx
        = block->cc_val_tbl_->getIdx(cornerCnt, static_cast<float>(0.0));
    assert((seg->getOID() - 1) * cornerCnt + 1 == ccCapIdx);
  }

  seg->cap_node_[0] = src->getOID();
  seg->next_[0] = src->cc_segs_;
  src->cc_segs_ = seg->getOID();

  seg->cap_node_[1] = tgt->getOID();
  seg->next_[1] = tgt->cc_segs_;
  tgt->cc_segs_ = seg->getOID();
  return pub(seg);
}

// Removes s from node's list of cc segs.  Returns the id of the seg before s
// in the list (0 when s was first), or nullopt when s was not in the list.
static std::optional<uint32_t> unlink_cc_seg(_dbBlock* block,
                                             _dbCapNode* node,
                                             _dbCCSeg* s)
{
  dbId<_dbCapNode> cid = node->getOID();
  uint32_t prev = 0;
  uint32_t next = node->cc_segs_;
  uint32_t seg = s->getOID();

  while (next) {
    if (next == seg) {
      if (prev == 0) {
        node->cc_segs_ = s->next(cid);
      } else {
        _dbCCSeg* p = block->cc_seg_tbl_->getPtr(prev);
        p->next(cid) = s->next(cid);
      }

      return prev;
    }

    _dbCCSeg* ncc = block->cc_seg_tbl_->getPtr(next);
    prev = next;
    next = ncc->next(cid);
  }
  return std::nullopt;
}

void dbCCSeg::unLink_cc_seg(dbCapNode* capn)
{
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  const std::optional<uint32_t> prev
      = unlink_cc_seg(block, impl(capn), impl(this));
  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg::unLink, ccseg: {}, capNode: {}",
             getId(),
             capn->getId());

  // Nothing changed when the seg was not in the list.
  if (block->journal_ && prev) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCCSegObj,
                            getId(),
                            _dbCCSeg::kUnlinkCcSeg,
                            capn->getId(),
                            *prev);
  }
}

void dbCCSeg::Link_cc_seg(dbCapNode* capn, uint32_t cseq)
{
  _dbBlock* block = static_cast<_dbBlock*>(getImpl()->getOwner());
  _dbCapNode* tgt = impl(capn);
  const uint32_t prev_next = impl(this)->next_[cseq];
  impl(this)->next_[cseq] = tgt->cc_segs_;
  tgt->cc_segs_ = getId();

  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg::Link, ccseg: {}, capNode: {}, cseq: {}",
             getId(),
             capn->getId(),
             cseq);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCCSegObj,
                            getId(),
                            _dbCCSeg::kLinkCcSeg,
                            capn->getId(),
                            cseq,
                            prev_next);
  }
}

void dbCCSeg::disconnect(dbCCSeg* tcc_)
{
  _dbCCSeg* tcc = impl(tcc_);
  dbBlock* block = static_cast<dbBlock*>(tcc->getOwner());

  dbCapNode* src = dbCapNode::getCapNode(block, tcc->cap_node_[0]);
  dbCapNode* tgt = dbCapNode::getCapNode(block, tcc->cap_node_[1]);
  tcc_->unLink_cc_seg(src);
  tcc_->unLink_cc_seg(tgt);
}

void dbCCSeg::connect(dbCCSeg* tcc_)
{
  _dbCCSeg* tcc = impl(tcc_);
  dbBlock* block = static_cast<dbBlock*>(tcc->getOwner());

  dbCapNode* src = dbCapNode::getCapNode(block, tcc->cap_node_[0]);
  dbCapNode* tgt = dbCapNode::getCapNode(block, tcc->cap_node_[1]);
  tcc_->Link_cc_seg(src, 0);
  tcc_->Link_cc_seg(tgt, 1);
}
void dbCCSeg::destroy(dbCCSeg* seg)
{
  _dbCCSeg* seg_impl = impl(seg);
  _dbBlock* block = static_cast<_dbBlock*>(seg_impl->getOwner());

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg::destroy, seg id: {}",
             seg_impl->getId());

  if (block->journal_) {
    block->journal_->record(dbJournal::kDeleteObject,
                            dbCCSegObj,
                            seg_impl->getId(),
                            1U);  //  regular destroy
  }

  _dbCapNode* src = block->cap_node_tbl_->getPtr(seg_impl->cap_node_[0]);
  _dbCapNode* tgt = block->cap_node_tbl_->getPtr(seg_impl->cap_node_[1]);
  unlink_cc_seg(block, src, seg_impl);
  unlink_cc_seg(block, tgt, seg_impl);
  dbProperty::destroyProperties(seg_impl);
  block->cc_seg_tbl_->destroy(seg_impl);
}
void dbCCSeg::destroyS(dbCCSeg* seg)
{
  _dbCCSeg* seg_impl = impl(seg);
  _dbBlock* block = static_cast<_dbBlock*>(seg_impl->getOwner());

  debugPrint(block->getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg::destroy, seg id: {}",
             seg_impl->getId());

  if (block->journal_) {
    block->journal_->record(dbJournal::kDeleteObject,
                            dbCCSegObj,
                            seg_impl->getId(),
                            0U);  //  simple destroy
  }

  dbProperty::destroyProperties(seg_impl);
  block->cc_seg_tbl_->destroy(seg_impl);
}

dbSet<dbCCSeg>::iterator dbCCSeg::destroy(dbSet<dbCCSeg>::iterator& itr)
{
  dbCCSeg* bt = *itr;
  dbSet<dbCCSeg>::iterator next = ++itr;
  destroy(bt);
  return next;
}

void dbCCSeg::swapCapnode(dbCapNode* orig, dbCapNode* newn)
{
  _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  _dbCapNode* orig_impl = impl(orig);
  _dbCapNode* newn_impl = impl(newn);
  uint32_t oid = orig_impl->getOID();
  uint32_t nid = newn_impl->getOID();
  uint32_t sidx;
  if (oid == seg->cap_node_[0]) {
    sidx = 0;
  } else if (oid == seg->cap_node_[1]) {
    sidx = 1;
  } else {
    getImpl()->getLogger()->error(
        utl::ODB,
        23,
        "CCSeg {} does not have orig capNode {}. Can not swap.",
        seg->getOID(),
        oid);
  }
  const std::optional<uint32_t> orig_prev
      = unlink_cc_seg(block, orig_impl, seg);
  const uint32_t orig_next = seg->next_[sidx];
  seg->cap_node_[sidx] = nid;
  seg->next_[sidx] = newn_impl->cc_segs_;
  newn_impl->cc_segs_ = seg->getOID();
  debugPrint(getImpl()->getLogger(),
             utl::ODB,
             "DB_EDIT",
             2,
             "EDIT: dbCCSeg {}, origCapNode {}, newCapNode {}, swapCapnode",
             seg->getOID(),
             oid,
             nid);

  if (block->journal_) {
    block->journal_->record(dbJournal::kUpdateField,
                            dbCCSegObj,
                            seg->getId(),
                            _dbCCSeg::kSwapCapNode,
                            oid,
                            nid,
                            sidx,
                            orig_prev.has_value(),
                            orig_prev.value_or(0),
                            orig_next);
  }
}

dbCapNode* dbCCSeg::getTheOtherCapn(const dbCapNode* oneCap,
                                    uint32_t& cid) const
{
  const _dbCCSeg* seg = impl(this);
  _dbBlock* block = static_cast<_dbBlock*>(seg->getOwner());
  cid = impl(oneCap)->getOID() == seg->cap_node_[1] ? 0 : 1;
  _dbCapNode* n = block->cap_node_tbl_->getPtr(seg->cap_node_[cid]);
  return pub(n);
}

dbCCSeg* dbCCSeg::getCCSeg(dbBlock* block, uint32_t oid)
{
  _dbBlock* block_impl = impl(block);
  return pub(block_impl->cc_seg_tbl_->getPtr(oid));
}

void _dbCCSeg::collectMemInfo(MemInfo& info) const
{
  info.cnt++;
  info.size += sizeof(*this);
}

}  // namespace odb

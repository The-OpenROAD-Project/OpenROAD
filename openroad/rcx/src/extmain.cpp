// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <cstdint>

#include "odb/db.h"
#include "odb/dbSet.h"
#include "rcx/array1.h"
#include "rcx/extRCap.h"
#include "rcx/extSpef.h"
#include "rcx/ext_options.h"
#include "utl/Logger.h"

using odb::dbBlock;
using odb::dbCapNode;
using odb::dbCCSeg;
using odb::dbDatabase;
using odb::dbNet;
using odb::dbRSeg;
using odb::dbSet;
using odb::dbTech;
using odb::dbTechLayer;
using utl::RCX;

namespace rcx {
namespace {

bool getCapNodePoint(dbCapNode* node, int& x, int& y)
{
  if (node == nullptr) {
    return false;
  }
  if (node->isITerm() || node->isBTerm()) {
    return node->getTermCoords(x, y);
  }
  if (!node->isInternal()) {
    return false;
  }
  dbNet* net = node->getNet();
  odb::dbWire* wire = net != nullptr ? net->getWire() : nullptr;
  if (wire == nullptr) {
    return false;
  }
  const odb::Point pt = wire->getCoord(node->getNode());
  x = pt.x();
  y = pt.y();
  return true;
}

// True when two straight segments run in opposite directions.
bool oppositeDirections(dbCapNode* src1,
                        dbCapNode* trg1,
                        dbCapNode* src2,
                        dbCapNode* trg2)
{
  int x1s, y1s, x1t, y1t, x2s, y2s, x2t, y2t;
  if (!getCapNodePoint(src1, x1s, y1s) || !getCapNodePoint(trg1, x1t, y1t)
      || !getCapNodePoint(src2, x2s, y2s) || !getCapNodePoint(trg2, x2t, y2t)) {
    return false;
  }
  const bool h1 = y1s == y1t && x1s != x1t;
  const bool h2 = y2s == y2t && x2s != x2t;
  if (h1 && h2) {
    return (x1t > x1s) != (x2t > x2s);
  }
  const bool v1 = x1s == x1t && y1s != y1t;
  const bool v2 = x2s == x2t && y2s != y2t;
  if (v1 && v2) {
    return (y1t > y1s) != (y2t > y2s);
  }
  return false;
}

}  // namespace

void extMain::init(odb::dbDatabase* db, utl::Logger* logger)
{
  _db = db;
  _block = nullptr;
  _blockId = 0;
  logger_ = logger;
}

void extMain::setExtractionOptions(const ExtractOptions& options)
{
  _couplingFlag = options.cc_model;
  _coupleThreshold = options.coupling_threshold;
  _ccUp = options.cc_up;
  _ccContextDepth = options.context_depth;
  _mergeViaRes = !options.no_merge_via_res;
  _mergeResBound = options.max_res;
  _lef_res = options.lef_res;
  _lefRC = options.lef_rc;
  _dbgOption = options._dbg;
  target_nets_names_ = options.net;
}

void extMain::addDummyCorners(dbBlock* block, uint32_t cnt, utl::Logger* logger)
{
  extMain* tmiExt = (extMain*) block->getExtmi();
  if (tmiExt == nullptr) {
    logger->error(RCX, 252, "Ext object on dbBlock is nullptr!");
    return;
  }
  tmiExt->addDummyCorners(cnt);
}

void extMain::adjustRC(double resFactor, double ccFactor, double gndcFactor)
{
  if (!_block) {
    logger_->error(RCX, 4, "Design not loaded.");
  }
  double res_factor = resFactor / _resFactor;
  _resFactor = resFactor;
  _resModify = resFactor != 1.0;
  double cc_factor = ccFactor / _ccFactor;
  _ccFactor = ccFactor;
  _ccModify = ccFactor != 1.0;
  double gndc_factor = gndcFactor / _gndcFactor;
  _gndcFactor = gndcFactor;
  _gndcModify = gndcFactor != 1.0;
  _block->adjustRC(res_factor, cc_factor, gndc_factor);
}

uint32_t extMain::getMultiples(uint32_t cnt, uint32_t base)
{
  return ((cnt / base) + 1) * base;
}

void extMain::setupMapping(uint32_t itermCnt1)
{
  uint32_t itermCnt = 3 * _block->getNets().size();

  if (_btermTable) {
    return;
  }
  uint32_t btermCnt = 0;
  if (itermCnt == 0) {
    btermCnt = _block->getBTerms().size();
    btermCnt = getMultiples(btermCnt, 1024);

    itermCnt = _block->getITerms().size();
    itermCnt = getMultiples(itermCnt, 1024);
  }
  _btermTable = new Array1D<int>(btermCnt);
  _itermTable = new Array1D<int>(itermCnt);
  _nodeTable = new Array1D<int>(16000);
}

extMain::extMain()
{
  _modelTable = new Array1D<extRCModel*>(8);
}
extMain::~extMain()
{
  while (_modelTable->notEmpty()) {
    delete _modelTable->pop();
  }

  delete _modelTable;
  delete _btermTable;
  delete _itermTable;
  delete _nodeTable;
  delete[] _tmpResTable;
  delete[] _tmpSumResTable;
  removeDgContextArray();
  removeContextArray();
  cleanCornerTables();
}

void extMain::initDgContextArray()
{
  _dgContextDepth = 3;
  _dgContextPlanes = _dgContextDepth * 2 + 1;
  _dgContextArray = new Array1D<SEQ*>**[_dgContextPlanes];
  _dgContextBaseTrack = new uint32_t[_dgContextPlanes];
  _dgContextLowTrack = new int[_dgContextPlanes];
  _dgContextHiTrack = new int[_dgContextPlanes];
  _dgContextTrackBase = new int*[_dgContextPlanes];
  _dgContextTracks = _couplingFlag * 2 + 1;
  for (uint32_t jj = 0; jj < _dgContextPlanes; jj++) {
    _dgContextTrackBase[jj] = new int[1024];
    _dgContextArray[jj] = new Array1D<SEQ*>*[_dgContextTracks];
    for (uint32_t tt = 0; tt < _dgContextTracks; tt++) {
      _dgContextArray[jj][tt] = new Array1D<SEQ*>(1024);
    }
  }
}

void extMain::removeDgContextArray()
{
  if (!_dgContextArray) {
    return;
  }
  delete[] _dgContextBaseTrack;
  delete[] _dgContextLowTrack;
  delete[] _dgContextHiTrack;
  for (uint32_t jj = 0; jj < _dgContextPlanes; jj++) {
    delete[] _dgContextTrackBase[jj];
    for (uint32_t tt = 0; tt < _dgContextTracks; tt++) {
      delete _dgContextArray[jj][tt];
    }
    delete[] _dgContextArray[jj];
  }
  delete[] _dgContextTrackBase;
  delete[] _dgContextArray;
  _dgContextArray = nullptr;
}

void extMain::initContextArray()
{
  if (_ccContextArray) {
    return;
  }
  _ccContextPlanes = getExtLayerCnt(_tech);
  _ccContextArray = new Array1D<int>*[_ccContextPlanes + 1];
  _ccContextArray[0] = nullptr;
  uint32_t ii;
  for (ii = 1; ii <= _ccContextPlanes; ii++) {
    _ccContextArray[ii] = new Array1D<int>(1024);
  }
  _ccMergedContextArray = new Array1D<int>*[_ccContextPlanes + 1];
  _ccMergedContextArray[0] = nullptr;
  for (ii = 1; ii <= _ccContextPlanes; ii++) {
    _ccMergedContextArray[ii] = new Array1D<int>(1024);
  }
}

void extMain::removeContextArray()
{
  if (!_ccContextArray) {
    return;
  }

  for (uint32_t i = 0; i <= _ccContextPlanes; i++) {
    delete _ccContextArray[i];
    delete _ccMergedContextArray[i];
  }

  delete[] _ccContextArray;
  delete[] _ccMergedContextArray;

  _ccContextArray = nullptr;
}

uint32_t extMain::getExtLayerCnt(dbTech* tech)
{
  dbSet<dbTechLayer> layers = tech->getLayers();
  dbSet<dbTechLayer>::iterator itr;

  uint32_t n = 0;
  for (itr = layers.begin(); itr != layers.end(); ++itr) {
    dbTechLayer* layer = *itr;

    if (layer->getRoutingLevel() == 0) {
      continue;
    }

    n++;
  }
  return n;
}

extRCModel* extMain::getRCmodel(uint32_t n)
{
  if (_modelTable->getCnt() <= 0) {
    return nullptr;
  }

  return _modelTable->get(n);
}

uint32_t extMain::getResCapTable()
{
  _currentModel = getRCmodel(0);

  extMeasure m(logger_);
  m._underMet = 0;
  m._overMet = 0;

  uint32_t cnt = 0;
  for (dbTechLayer* layer : _tech->getLayers()) {
    if (layer->getRoutingLevel() == 0) {
      continue;
    }
    const uint32_t n = layer->getRoutingLevel();

    const uint32_t w = layer->getWidth();  // nm
    _minWidthTable[n] = w;

    m._width = w;
    m._met = n;

    uint32_t sp = layer->getSpacing();  // nm
    _minDistTable[n] = sp;
    if (sp == 0) {
      sp = layer->getPitch() - layer->getWidth();
      _minDistTable[n] = sp;
    }
    double resTable[20];
    for (uint32_t jj = 0; jj < _modelMap.getCnt(); jj++) {
      resTable[jj] = 0.0;
    }
    calcRes0(resTable, n, w, 1);
    for (uint32_t jj = 0; jj < _modelMap.getCnt(); jj++) {
      const uint32_t modelIndex = _modelMap.get(jj);
      extMetRCTable* rcModel = _currentModel->getMetRCTable(modelIndex);

      const double res = layer->getResistance();  // OHMS per square
      _resistanceTable[jj][n] = res;

      _capacitanceTable[jj][n] = 0.0;

      extDistRC* rc = rcModel->getOverFringeRC(&m);

      _capacitanceTable[jj][n] = _minCapTable[n][jj];

      if (rc != nullptr) {
        const double r1 = rc->getRes();
        _capacitanceTable[jj][n] = rc->getFringe();
        debugPrint(logger_,
                   RCX,
                   "extrules",
                   1,
                   "EXT_RES: R "
                   "Layer= {} met= {}   w= {} cc= {:g} fr= {:g} res= {:g} "
                   "model_res= {:g} new_model_res= {:g}",
                   layer->getConstName(),
                   n,
                   w,
                   rc->getCoupling(),
                   rc->getFringe(),
                   res,
                   r1,
                   resTable[jj]);
      }
      if (!_lef_res) {
        _resistanceTable[jj][n] = resTable[jj];
      } else {
        debugPrint(logger_,
                   RCX,
                   "extrules",
                   1,
                   "EXT_RES_LEF: R Layer= {} met= {}  lef_res= {:g}",
                   layer->getConstName(),
                   n,
                   res);
      }
    }
    cnt++;
  }
  return cnt;
}

bool extMain::checkLayerResistance()
{
  dbSet<dbTechLayer> layers = _tech->getLayers();
  dbSet<dbTechLayer>::iterator itr;

  uint32_t cnt = 0;
  for (itr = layers.begin(); itr != layers.end(); ++itr) {
    dbTechLayer* layer = *itr;

    if (layer->getRoutingLevel() == 0) {
      continue;
    }

    double res = layer->getResistance();  // OHMS per square

    if (res <= 0.0) {
      logger_->warn(RCX,
                    139,
                    "Missing Resistance value for layer {}",
                    layer->getConstName());
      cnt++;
    }
  }
  if (cnt > 0) {
    logger_->warn(RCX,
                  138,
                  "{} layers are missing resistance value; Check LEF file. "
                  "Extraction cannot proceed! Exiting",
                  cnt);
    return false;
  }
  return true;
}

double extMain::getLefResistance(const uint32_t level,
                                 const uint32_t width,
                                 const uint32_t len,
                                 const uint32_t model)
{
  double n = len;

  if (_lef_res) {
    n /= width;
  }

  return n * _resistanceTable[model][level];
}

double extMain::getResistance(const uint32_t level,
                              const uint32_t width,
                              const uint32_t len,
                              const uint32_t model)
{
  return getLefResistance(level, width, len, model);
}

void extMain::setBlockFromChip(odb::dbChip* chip)
{
  if (!chip) {
    logger_->error(RCX, 497, "No design is loaded.");
  }

  _tech = chip->getTech();
  _block = chip->getBlock();

  if (!_block) {
    logger_->error(RCX, 18, "Could not get the block from the chip.");
  }

  _blockId = _block->getId();
  _prevControl = _block->getExtControl();
  _block->setExtmi(this);

  if (_spef) {
    _spef = nullptr;
    _extracted = false;
  }

  _bufSpefCnt = 0;
  _origSpefFilePrefix = nullptr;
  _newSpefFilePrefix = nullptr;
}

double extMain::getLoCoupling()
{
  return _coupleThreshold;
}

double extMain::getFringe(const uint32_t met,
                          const uint32_t width,
                          const uint32_t modelIndex,
                          double& areaCap)
{
  areaCap = 0.0;
  if (_noModelRC || _lefRC) {
    return _capacitanceTable[0][met];
  }

  if (width == _minWidthTable[met]) {
    return _capacitanceTable[modelIndex][met];
  }
  extDistRC* rc = _metRCTable.get(modelIndex)->getOverFringeRC_last(met, width);

  if (rc == nullptr) {
    return 0.0;
  }
  return rc->getFringe();
}

void extMain::updateTotalCap(dbRSeg* rseg,
                             double frCap,
                             double ccCap,
                             double deltaFr,
                             uint32_t modelIndex)
{
  double cap = frCap + ccCap - deltaFr;

  double tot = rseg->getGroundCapacitance(modelIndex);
  tot += cap;

  rseg->setCapacitance(tot, modelIndex);
}

void extMain::updateTotalRes(dbRSeg* rseg1,
                             dbRSeg* rseg2,
                             extMeasure* m,
                             const double* delta,
                             uint32_t modelCnt)
{
  for (uint32_t modelIndex = 0; modelIndex < modelCnt; modelIndex++) {
    extDistRC* rc = m->_rc[modelIndex];

    double res = rc->res_ - delta[modelIndex];
    if (_resModify) {
      res *= _resFactor;
    }

    if (rseg1 != nullptr) {
      double tot = rseg1->getResistance(modelIndex);
      tot += res;

      rseg1->setResistance(tot, modelIndex);
    }
    if (rseg2 != nullptr) {
      double tot = rseg2->getResistance(modelIndex);
      tot += res;

      rseg2->setResistance(tot, modelIndex);
    }
  }
}

void extMain::updateTotalCap(dbRSeg* rseg,
                             extMeasure* m,
                             const double* deltaFr,
                             uint32_t modelCnt,
                             bool includeCoupling,
                             bool includeDiag)
{
  double tot, cap;
  int extDbIndex, sci, scDbIdx;
  for (uint32_t modelIndex = 0; modelIndex < modelCnt; modelIndex++) {
    extDistRC* rc = m->_rc[modelIndex];

    double frCap = rc->fringe_;

    double ccCap = 0.0;
    if (includeCoupling) {
      ccCap = rc->coupling_;
    }

    double diagCap = 0.0;
    if (includeDiag) {
      diagCap = rc->diag_;
    }

    cap = frCap + ccCap + diagCap - deltaFr[modelIndex];
    if (_gndcModify) {
      cap *= _gndcFactor;
    }

    extDbIndex = getProcessCornerDbIndex(modelIndex);
    tot = rseg->getGroundCapacitance(extDbIndex);
    tot += cap;

    rseg->setCapacitance(tot, extDbIndex);
    getScaledCornerDbIndex(modelIndex, sci, scDbIdx);
    if (sci == -1) {
      continue;
    }
    getScaledGndC(sci, cap);
    tot = rseg->getGroundCapacitance(scDbIdx);
    tot += cap;
    rseg->setCapacitance(tot, scDbIdx);
  }
}

void extMain::updateCCCap(dbRSeg* rseg1, dbRSeg* rseg2, double ccCap)
{
  addCouplingCaps(rseg1, rseg2, 0, ccCap);
}

CouplingCaps extMain::createCouplingCaps(dbRSeg* rseg1, dbRSeg* rseg2)
{
  CouplingCaps caps;
  if (rseg1 == nullptr || rseg2 == nullptr) {
    return caps;
  }

  dbCapNode* src1 = rseg1->getSourceCapNode();
  dbCapNode* trg1 = rseg1->getTargetCapNode();
  dbCapNode* src2 = rseg2->getSourceCapNode();
  dbCapNode* trg2 = rseg2->getTargetCapNode();
  if (trg1 == nullptr || trg2 == nullptr) {
    return caps;
  }

  // Same-net coupling (omitted by write_spef) and degenerate segments keep
  // the original single target-to-target coupling capacitance.
  if (rseg1->getNet() == rseg2->getNet() || src1 == nullptr || src2 == nullptr
      || src1 == trg1 || src2 == trg2) {
    caps.target = dbCCSeg::create(trg1, trg2, true);
    return caps;
  }

  dbCapNode* pair_src2 = src2;
  dbCapNode* pair_trg2 = trg2;
  if (oppositeDirections(src1, trg1, src2, trg2)) {
    pair_src2 = trg2;
    pair_trg2 = src2;
  }
  caps.source = dbCCSeg::create(src1, pair_src2, true);
  caps.target = dbCCSeg::create(trg1, pair_trg2, true);
  return caps;
}

double extMain::addCouplingCaps(const CouplingCaps& caps,
                                int corner,
                                double cap)
{
  if (caps.empty()) {
    return 0.0;
  }
  if (caps.source != nullptr) {
    caps.source->addCapacitance(cap / 2, corner);
    caps.target->addCapacitance(cap / 2, corner);
    return caps.source->getCapacitance(corner)
           + caps.target->getCapacitance(corner);
  }

  caps.target->addCapacitance(cap, corner);
  return caps.target->getCapacitance(corner);
}

double extMain::addCouplingCaps(dbRSeg* rseg1,
                                dbRSeg* rseg2,
                                int corner,
                                double cap)
{
  return addCouplingCaps(createCouplingCaps(rseg1, rseg2), corner, cap);
}

void extMain::ccReportProgress()
{
  uint32_t repChunk = 1000000;
  if ((_totSegCnt > 0) && (_totSegCnt % repChunk == 0)) {
    logger_->info(RCX,
                  140,
                  "Have processed {} total segments, {} signal segments, {} CC "
                  "caps, and stored {} CC caps",
                  _totSegCnt,
                  _totSignalSegCnt,
                  _totCCcnt,
                  _totBigCCcnt);
  }
}

void extMain::printNet(dbNet* net, uint32_t netId)
{
  if (netId == net->getId()) {
    net->printNetName(stdout);
  }
}

const CoupleOptions coupleOptionsNull{};

void extCompute1(CoupleOptions& options, void* computePtr)
{
  extMeasure* mmm = (extMeasure*) computePtr;
  if (options != coupleOptionsNull && options[0] < 0) {
    if (options[5] == 1) {
      mmm->initTargetSeq();
    } else {
      mmm->getDgOverlap(options);
    }
  } else if (options != coupleOptionsNull) {
    mmm->measureRC(options);
  } else {
    mmm->printDgContext();
  }
}

}  // namespace rcx

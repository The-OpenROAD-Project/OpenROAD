// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <vector>

#include "gseq.h"
#include "rcx/array1.h"
#include "rcx/extRCap.h"
#include "rcx/grids.h"
#include "rcx/util.h"

namespace rcx {

struct TrackCursor
{
  uint32_t marker = 0;
  Wire* wire = nullptr;
};

struct WirePtrSet
{
  std::vector<const Wire*> table;
  std::vector<uint32_t> used;
  uint32_t mask = 0;
  uint32_t count = 0;

  WirePtrSet() : table(512, nullptr), mask(511) { used.reserve(256); }

  void clear()
  {
    for (uint32_t idx : used) {
      table[idx] = nullptr;
    }
    used.clear();
    count = 0;
  }

  void grow()
  {
    std::vector<const Wire*> old_ptrs;
    old_ptrs.reserve(used.size());
    for (uint32_t idx : used) {
      old_ptrs.push_back(table[idx]);
    }
    table.assign(table.size() * 2, nullptr);
    mask = static_cast<uint32_t>(table.size() - 1);
    used.clear();
    count = 0;
    for (const Wire* p : old_ptrs) {
      insert(p);
    }
  }

  bool insert(const Wire* ptr)
  {
    if ((static_cast<size_t>(count) + 1) * 2 > table.size()) {
      grow();
    }
    uintptr_t h = reinterpret_cast<uintptr_t>(ptr) >> 4;
    h ^= h >> 16;
    uint32_t idx = static_cast<uint32_t>(h) & mask;
    while (table[idx] != nullptr) {
      if (table[idx] == ptr) {
        return false;
      }
      idx = (idx + 1) & mask;
    }
    table[idx] = ptr;
    used.push_back(idx);
    ++count;
    return true;
  }
};

struct CouplingWorkerState
{
  AthPool<Wire> wirePool{1024};
  AthPool<SEQ> dgSeqPool{1024};
  WirePtrSet seenWires;

  Array1D<SEQ*>*** dgContextArray = nullptr;
  uint32_t dgContextDepth = 0;
  uint32_t dgContextPlanes = 0;
  uint32_t dgContextTracks = 0;
  uint32_t dgContextBaseLvl = 0;
  int dgContextLowLvl = 0;
  int dgContextHiLvl = 0;
  uint32_t* dgContextBaseTrack = nullptr;
  int* dgContextLowTrack = nullptr;
  int* dgContextHiTrack = nullptr;
  int** dgContextTrackBase = nullptr;

  Array1D<int>** ccContextArray = nullptr;
  uint32_t ccContextPlanes = 0;

  CouplingWorkerState(uint32_t dgDepth,
                      uint32_t dgPlanes,
                      uint32_t dgTracks,
                      uint32_t ccPlanes)
      : dgContextDepth(dgDepth),
        dgContextPlanes(dgPlanes),
        dgContextTracks(dgTracks),
        ccContextPlanes(ccPlanes)
  {
    if (dgPlanes > 0 && dgTracks > 0) {
      dgContextArray = new Array1D<SEQ*>**[dgPlanes];
      dgContextBaseTrack = new uint32_t[dgPlanes]();
      dgContextLowTrack = new int[dgPlanes]();
      dgContextHiTrack = new int[dgPlanes]();
      dgContextTrackBase = new int*[dgPlanes];
      for (uint32_t p = 0; p < dgPlanes; ++p) {
        dgContextArray[p] = new Array1D<SEQ*>*[dgTracks];
        dgContextTrackBase[p] = new int[dgTracks]();
        for (uint32_t t = 0; t < dgTracks; ++t) {
          dgContextArray[p][t] = new Array1D<SEQ*>(16);
        }
      }
    }
    if (ccPlanes > 0) {
      ccContextArray = new Array1D<int>*[ccPlanes + 1];
      ccContextArray[0] = nullptr;
      for (uint32_t ii = 1; ii <= ccPlanes; ++ii) {
        ccContextArray[ii] = new Array1D<int>(1024);
      }
    }
  }

  ~CouplingWorkerState()
  {
    if (dgContextArray != nullptr) {
      for (uint32_t p = 0; p < dgContextPlanes; ++p) {
        for (uint32_t t = 0; t < dgContextTracks; ++t) {
          Array1D<SEQ*>* arr = dgContextArray[p][t];
          for (int ii = 0; ii < arr->getCnt(); ++ii) {
            dgSeqPool.free(arr->get(ii));
          }
          delete arr;
        }
        delete[] dgContextArray[p];
        delete[] dgContextTrackBase[p];
      }
      delete[] dgContextArray;
      delete[] dgContextTrackBase;
      delete[] dgContextBaseTrack;
      delete[] dgContextLowTrack;
      delete[] dgContextHiTrack;
    }
    if (ccContextArray != nullptr) {
      for (uint32_t ii = 1; ii <= ccContextPlanes; ++ii) {
        delete ccContextArray[ii];
      }
      delete[] ccContextArray;
    }
  }

  CouplingWorkerState(const CouplingWorkerState&) = delete;
  CouplingWorkerState& operator=(const CouplingWorkerState&) = delete;
};

uint32_t Track::trackContextOn(int orig,
                               int end,
                               int base,
                               int width,
                               uint32_t firstContextTrack,
                               Array1D<int>* context)
{
  Wire* swire = getTargetWire();
  if (!swire) {
    return 0;
  }
  while (swire && swire->_xy + swire->_len < base) {
    swire = nextTargetWire(0);  // context of both power/noPower
  }
  if (!swire || swire->_xy >= (base + width)
      || (!firstContextTrack && swire->_srcId)) {
    return 0;
  }
  int p1 = swire->_base > orig ? swire->_base : orig;
  int send = swire->_base + swire->_width;
  int p2 = send < end ? send : end;
  if (p2 <= p1) {
    return 0;
  }
  context->add(p1);
  context->add(p2);
  return p2 - p1;
}

void Grid::gridContextOn(int orig, int len, int base, int width)
{
  Array1D<int>* context = _gridtable->contextArray()[_level];
  context->resetCnt(0);
  context->add(orig);
  int end = orig + len;
  uint32_t lowTrack = getMinMaxTrackNum(orig);
  uint32_t hiTrack = getMinMaxTrackNum(orig + len);
  Track *track, *btrack;
  uint32_t jj;
  uint32_t firstContextTrack = 1;
  bool tohi = _gridtable->targetHighTracks() > 0;
  for (jj = lowTrack; jj <= hiTrack; jj++) {
    btrack = _trackTable[jj];
    if (btrack == nullptr) {
      continue;
    }
    track = nullptr;
    while ((track = btrack->getNextSubTrack(track, tohi))) {
      track->trackContextOn(orig, end, base, width, firstContextTrack, context);
      firstContextTrack = 0;
    }
  }
  context->add(end);
}

void Grid::contextsOn(int orig, int len, int base, int width)
{
  uint32_t sdepth = _gridtable->contextDepth();
  if (sdepth == 0) {
    return;
  }
  uint32_t ii = _dir ? 0 : 1;
  uint32_t jj;
  for (jj = 1; jj <= sdepth && (jj + _level) < _gridtable->getColCnt(); jj++) {
    _gridtable->getGrid(ii, jj + _level)->gridContextOn(orig, len, base, width);
  }
  for (jj = 1; jj <= sdepth && jj < _level; jj++) {
    _gridtable->getGrid(ii, _level - jj)->gridContextOn(orig, len, base, width);
  }
}

// Extraction Coupling Caps

uint32_t Track::findOverlap(Wire* origWire,
                            uint32_t ccThreshold,
                            Array1D<Wire*>* wTable,
                            Array1D<Wire*>* nwTable,
                            Grid* ccGrid,
                            Array1D<Wire*>* ccTable,
                            uint32_t met,
                            rcx::CoupleAndCompute coupleAndCompute,
                            void* compPtr)
{
  rcx::CoupleOptions coupleOptions{};

  AthPool<Wire>* wirePool = _grid->getWirePoolPtr();

  uint32_t NoPowerTarget = _grid->getGridTable()->noPowerTarget();
  bool srcMarked = origWire->getNet()->isMarked();
  uint32_t TargetHighMarkedNet = _grid->getGridTable()->targetHighMarkedNet();
  bool allNet = _grid->getGridTable()->allNet();
  bool needMarkedNetW2 = !allNet && TargetHighMarkedNet && !srcMarked;
  int TTTnoInNetCC = 0;
  int len1, len2, len3, rc;
  Wire* w2 = getTargetWire();
  bool targetHiTrack = _grid->getGridTable()->targetHighTracks() > 0;
  bool targetReversed = _grid->getGridTable()->targetTrackReversed();
  bool useDbSdb = _grid->getGridTable()->usingDbSdb();

  uint32_t last = wTable->getCnt();
  bool inThreshold, skipCCgen;
  bool notExtractedW2;
  int exid;
  for (uint32_t ii = 0; ii < last; ii++) {
    Wire* w1 = wTable->get(ii);

    if (w2 == nullptr) {
      nwTable->add(w1);
      continue;
    }

    while (true) {
      notExtractedW2 = useDbSdb && !w2->isPower() && !w2->isVia()
                       && w2->getNet()->getWire()
                       && (!w2->getNet()->getWire()->getProperty(
                               static_cast<int>(w2->_otherId), exid)
                           || exid == 0);
      len1 = 0;
      len2 = 0;
      len3 = 0;

      inThreshold = true;
      if ((targetHiTrack
           && w2->_base
                  >= w1->_base + static_cast<int>(w1->_width + ccThreshold))
          || (!targetHiTrack
              && w1->_base
                     >= w2->_base
                            + static_cast<int>(w2->_width + ccThreshold))) {
        inThreshold = false;
      }

      skipCCgen = _grid->getGridTable()->handleEmptyOnly()
                  || (needMarkedNetW2 && !w2->getNet()->isMarked());
      rc = w1->wireOverlap(w2, &len1, &len2, &len3);

      if (inThreshold && rc == 0) {
        if (len1 > 0) {
          // create empty wire and ADD on emptyTable!
          Wire* newEmptyWire = origWire->makeWire(wirePool, w1->_xy, len1);
          nwTable->add(newEmptyWire);
        }
        Wire* wtwo = w2->_srcId ? _grid->getWirePtr(w2->_srcId) : w2;
        // create cc and ADD on ccTable
        if (!notExtractedW2 && len2 > 0 && !skipCCgen
            && (!TTTnoInNetCC || wtwo->isPower() || origWire->isPower()
                || origWire->getNet() != wtwo->getNet())
            && (!targetReversed || wtwo->isPower()
                || !wtwo->getNet()->isMarked())) {
          if (coupleAndCompute == nullptr) {
            Wire* ovWire = origWire->makeCoupleWire(ccGrid->getWirePoolPtr(),
                                                    targetHiTrack,
                                                    wtwo,
                                                    w1->_xy + len1,
                                                    len2,
                                                    ccGrid->defaultWireType());

            if (ovWire == nullptr) {
              _grid->getGridTable()->incrCCshorts();
            } else {
              ccTable->add(ovWire);
              ccGrid->placeWire(ovWire);
              ovWire->_flags = ccGrid->defaultWireType();
            }
          } else {
            Wire* topwire = targetHiTrack ? wtwo : origWire;
            Wire* botwire = targetHiTrack ? origWire : wtwo;
            int dist = topwire->_base - (botwire->_base + botwire->_width);

            if (dist > 0) {
              _grid->contextsOn(
                  w1->_xy + len1, len2, botwire->_base + botwire->_width, dist);
              coupleOptions[0] = met;

              int bBoxId = (int) botwire->_boxId;
              if (useDbSdb) {
                bBoxId = botwire->getRsegId();
              }

              coupleOptions[1] = bBoxId;  // dbRSeg id for SRC segment

              if (botwire->_otherId == 0) {
                coupleOptions[1] = -bBoxId;  // POwer SBox Id
              }

              int tBoxId = (int) topwire->_boxId;

              if (useDbSdb) {
                tBoxId = topwire->getRsegId();
              }

              coupleOptions[2] = tBoxId;  // dbRSeg id for TARGET segment
              if (topwire->_otherId == 0) {
                coupleOptions[2] = -tBoxId;  // POwer SBox Id
              }

              coupleOptions[3] = len2;
              coupleOptions[4] = dist;
              coupleOptions[5] = w1->_xy + len1;
              coupleOptions[6] = botwire->_dir;

              coupleOptions[7] = botwire->_width;
              coupleOptions[8] = topwire->_width;
              coupleOptions[9] = botwire->_base;
              coupleOptions[11] = targetHiTrack ? 1 : 0;
              coupleOptions[18] = botwire->_track->getTrackNum();
              coupleAndCompute(coupleOptions, compPtr);
            }
          }
        }

        if (len3 > 0) {
          w1->setXY(w1->_xy + len1 + len2, len3);
          w2 = nextTargetWire(NoPowerTarget);
          if (!w2) {
            nwTable->add(w1);
            break;
          }
          continue;
        }
        wirePool->free(w1);
        break;
      }
      if (!inThreshold && rc == 0) {
        if (len3 > 0) {
          w2 = nextTargetWire(NoPowerTarget);
          if (!w2) {
            nwTable->add(w1);
            break;
          }
          continue;
        }
        nwTable->add(w1);
        break;
      }
      if (rc == 1) {
        w2 = nextTargetWire(NoPowerTarget);
        if (!w2) {
          nwTable->add(w1);
          break;
        }
        continue;
      }
      nwTable->add(w1);
      break;
    }
  }
  return nwTable->getCnt();
}

uint32_t Track::initTargetTracks(uint32_t srcTrack,
                                 uint32_t trackDist,
                                 bool tohi)
{
  uint32_t delt = 0;
  uint32_t trackFound = 0;
  bool noPowerTarget = _grid->getGridTable()->noPowerTarget() > 0;
  Track* tstrack = this;
  while (nextSubTrackInRange(tstrack, delt, trackDist, srcTrack, tohi)) {
    tstrack->initTargetWire(noPowerTarget);
    trackFound = 1;
  }
  return trackFound;
}

Track* Track::nextTrackInRange(uint32_t& delt,
                               uint32_t trackDist,
                               uint32_t srcTrack,
                               bool tohi)
{
  Track* ttrack = nullptr;
  uint32_t tgtTnum;
  while (ttrack == nullptr) {
    delt++;
    if (delt > trackDist || (!tohi && srcTrack < delt)) {
      return nullptr;
    }
    tgtTnum = tohi ? srcTrack + delt : srcTrack - delt;
    if (tgtTnum >= _grid->getTrackCnt()) {
      return nullptr;
    }
    ttrack = _grid->getTrackPtr(tgtTnum);
  }
  return ttrack;
}

int Track::nextSubTrackInRange(Track*& tstrack,
                               uint32_t& delt,
                               uint32_t trackDist,
                               uint32_t srcTrack,
                               bool tohi)
{
  tstrack = getNextSubTrack(tstrack, tohi);
  if (tstrack) {
    return 1;
  }
  Track* ttrack = nextTrackInRange(delt, trackDist, srcTrack, tohi);
  if (ttrack == nullptr) {
    return 0;
  }
  tstrack = tohi ? ttrack : ttrack->getLowTrack();
  return 1;
}

uint32_t Track::couplingCaps(Grid* ccGrid,
                             uint32_t srcTrack,
                             uint32_t trackDist,
                             uint32_t ccThreshold,
                             Array1D<uint32_t>* ccIdTable,
                             uint32_t met,
                             CoupleAndCompute coupleAndCompute,
                             void* compPtr,
                             bool ttttGetDgOverlap)
{
  Track* tstrack;
  bool tohi = _grid->getGridTable()->targetHighTracks() > 0;
  initTargetTracks(srcTrack, trackDist, tohi);

  uint32_t dir = _grid->getDir();
  rcx::CoupleOptions coupleOptions{};

  Array1D<Wire*> w1Table;
  Array1D<Wire*> w2Table;
  Array1D<Wire*>*wTable, *nwTable, *twTable;
  Array1D<Wire*> ccTable;

  bool useDbSdb = _grid->getGridTable()->usingDbSdb();
  int noPowerSource = _grid->getGridTable()->noPowerSource();
  uint32_t TargetHighMarkedNet = _grid->getGridTable()->targetHighMarkedNet();
  bool allNet = _grid->getGridTable()->allNet();
  AthPool<Wire>* wirePool = _grid->getWirePoolPtr();
  uint32_t wireCnt = 0;
  Wire* origWire = nullptr;
  uint32_t delt;
  int exid;

  if (ttttGetDgOverlap) {
    // to initTargetSeq
    coupleOptions[0] = -met;
    coupleOptions[5] = 1;
    coupleAndCompute(coupleOptions, compPtr);
  }
  int nexy, nelen;
  Wire* wire = nullptr;
  Wire* pwire = nullptr;
  Wire* nwire = getNextWire(wire);
  for (wire = nwire; wire; pwire = wire, wire = nwire) {
    nwire = getNextWire(wire);
    if (!wire->isPower() && nwire && nwire->isPower()
        && nwire->_xy < wire->_xy + wire->_len) {
      coupleOptions[19] = 0;  // bp
    }
    if (wire->isPower() && nwire && !nwire->isPower()
        && nwire->_xy < wire->_xy + wire->_len) {
      coupleOptions[19] = 0;  // bp
    }

    if (noPowerSource && wire->isPower()) {
      continue;
    }

    // when !TargetHighMarkedNet, need only marked source
    if (!allNet && !TargetHighMarkedNet && !wire->getNet()->isMarked()) {
      continue;
    }
    if (tohi
        && _grid->getMinMaxTrackNum(wire->_base + wire->_width)
               != static_cast<int>(srcTrack)) {
      continue;
    }
    if (!tohi && wire->_srcId > 0) {
      continue;
    }
    if (useDbSdb && !wire->isPower() && !wire->isVia()
        && wire->getNet()->getWire()
        && (!wire->getNet()->getWire()->getProperty(
                static_cast<int>(wire->_otherId), exid)
            || exid == 0)) {
      continue;
    }

    wireCnt++;

    w1Table.resetCnt();
    wTable = &w1Table;
    nwTable = &w2Table;
    nexy = wire->_xy;
    nelen = wire->_len;
    int delta = 0;
    if (pwire) {
      delta = pwire->_xy + pwire->_len - wire->_xy;
    }
    if (pwire && delta > 0
        && wire->_base + wire->_width < pwire->_base + pwire->_width) {
      nexy += delta;
      nelen -= delta;
    }
    if (nwire) {
      delta = wire->_xy + wire->_len - nwire->_xy;
    }
    if (nwire && delta > 0
        && wire->_base + wire->_width < nwire->_base + nwire->_width) {
      nelen -= delta;
    }
    if (nelen <= 0) {  // or nelen < wire->_width
      continue;
    }
    Wire* newEmptyWire = wire->makeWire(wirePool, nexy, nelen);
    wTable->add(newEmptyWire);

    delt = 0;
    tstrack = this;
    while (nextSubTrackInRange(tstrack, delt, trackDist, srcTrack, tohi)) {
      nwTable->resetCnt();

      origWire = wire->_srcId ? _grid->getWirePtr(wire->_srcId) : wire;
      tstrack->findOverlap(origWire,
                           ccThreshold,
                           wTable,
                           nwTable,
                           ccGrid,
                           &ccTable,
                           met,
                           coupleAndCompute,
                           compPtr);

      twTable = wTable;
      wTable = nwTable;
      nwTable = twTable;

      if (wTable->getCnt() == 0) {
        break;
      }
    }
    if (coupleAndCompute != nullptr) {
      bool visited = false;
      int wBoxId = 0;

      for (uint32_t kk = 0; kk < wTable->getCnt(); kk++) {
        Wire* empty = wTable->get(kk);

        coupleOptions[0] = met;

        wBoxId = (int) wire->_boxId;
        if (useDbSdb) {
          wBoxId = wire->getRsegId();
        }

        coupleOptions[1] = wBoxId;  // dbRSeg id
        if (wire->_otherId == 0) {
          coupleOptions[1] = -wBoxId;  // dbRSeg id
        }

        coupleOptions[2] = 0;  // dbRSeg id

        coupleOptions[3] = empty->_len;
        coupleOptions[4] = -1;
        coupleOptions[5] = empty->_xy;
        coupleOptions[6] = wire->_dir;

        coupleOptions[7] = wire->_width;
        coupleOptions[8] = 0;
        coupleOptions[9] = wire->_base;
        coupleOptions[10] = dir;

        coupleOptions[11] = tohi ? 1 : 0;

        bool ignore_visited = true;
        if (ignore_visited || (wire->_visited == 0 && wire->_srcWire == nullptr)
            || (wire->_srcWire != nullptr && wire->_srcWire->_visited == 0)) {
          if (wire->_srcWire != nullptr) {
            coupleOptions[20] = wire->_srcWire->_ouLen;
          } else {
            coupleOptions[20] = wire->_ouLen;
          }
          coupleAndCompute(coupleOptions, compPtr);
          visited = true;
          if (wire->_srcWire != nullptr) {
            wire->_srcWire->_ouLen = coupleOptions[20];
          } else {
            wire->_ouLen = coupleOptions[20];
          }
        }
        wirePool->free(empty);
      }
      if (visited) {
        wire->_visited = 1;
      }
    }
  }
  if (coupleAndCompute == nullptr) {
    for (uint32_t kk = 0; kk < ccTable.getCnt(); kk++) {
      Wire* v = ccTable.get(kk);
      ccIdTable->add(v->_id);
    }
  }
  return wireCnt;
}

void GridTable::setDefaultWireType(uint32_t v)
{
  for (uint32_t ii = 0; ii < _rowCnt; ii++) {
    for (uint32_t jj = 0; jj < _colCnt; jj++) {
      if (_gridTable[ii][jj] == nullptr) {
        continue;
      }

      _gridTable[ii][jj]->setDefaultWireType(v);
    }
  }
}

void Track::getTrackWires(std::vector<Wire*>& ctxwire)
{
  uint32_t midx;
  Wire* wire;
  Wire* srcwire;
  for (midx = 0; midx < _markerCnt; midx++) {
    wire = _marker[midx];
    while (wire) {
      srcwire = wire->_srcId ? _grid->getWirePtr(wire->_srcId) : wire;
      if (srcwire->_ext == 0) {
        srcwire->_ext = 1;
        ctxwire.push_back(srcwire);
      }
      wire = wire->_next;
    }
  }
}

class compareAthWire
{
 public:
  bool operator()(Wire* wire1, Wire* wire2)
  {
    if (wire1->getXY() != wire2->getXY()) {
      return wire1->getXY() < wire2->getXY();
    }
    if (wire1->getBase() != wire2->getBase()) {
      return wire1->getBase() < wire2->getBase();
    }
    if (wire1->getLen() != wire2->getLen()) {
      return wire1->getLen() < wire2->getLen();
    }
    if (wire1->getWidth() != wire2->getWidth()) {
      return wire1->getWidth() < wire2->getWidth();
    }
    return wire1->getRsegId() < wire2->getRsegId();
  }
};

// FIXME MATT
void Track::buildDgContext(Array1D<SEQ*>* dgContext,
                           std::vector<Wire*>& allWire)
{
  std::vector<Wire*> ctxwire;
  Track* track = nullptr;
  bool tohi = true;
  uint32_t tcnt = 0;
  while ((track = getNextSubTrack(track, tohi))) {
    tcnt++;
    track->getTrackWires(ctxwire);
  }
  uint32_t ctxsize = ctxwire.size();
  if (ctxsize == 0) {
    return;
  }
  if (tcnt > 1 && ctxsize > 1) {
    std::ranges::sort(ctxwire, compareAthWire());
  }
  uint32_t jj;
  Wire* nwire;
  uint32_t xidx = 0;
  uint32_t yidx = 1;
  uint32_t lidx, bidx;
  AthPool<SEQ>* seqPool = _grid->getGridTable()->seqPool();
  SEQ* seq;
  int rsegid;
  for (jj = 0; jj < ctxsize; jj++) {
    nwire = ctxwire[jj];
    allWire.push_back(nwire);
    seq = seqPool->alloc();
    lidx = _grid->getDir() == 1 ? xidx : yidx;
    bidx = _grid->getDir() == 1 ? yidx : xidx;
    seq->_ll[lidx] = nwire->_xy;
    seq->_ll[bidx] = nwire->_base;
    seq->_ur[lidx] = nwire->_xy + nwire->_len;
    seq->_ur[bidx] = nwire->_base + nwire->_width;
    if (nwire->isPower()) {
      seq->type = 0;
    } else if (nwire->isVia()) {
      seq->type = 0;
    } else {
      nwire->getNet()->getWire()->getProperty((int) nwire->_otherId, rsegid);
      seq->type = rsegid;
    }
    dgContext->add(seq);
  }
}

void Grid::buildDgContext(int gridn, int base)
{
  std::vector<Wire*> allCtxwire;

  uint32_t btrackN = getMinMaxTrackNum(base);
  uint32_t dgContextTrackRange = _gridtable->getCcFlag();
  int lowtrack
      = btrackN >= dgContextTrackRange ? -dgContextTrackRange : -btrackN;
  int hitrack = btrackN + dgContextTrackRange < _trackCnt
                    ? dgContextTrackRange
                    : _trackCnt - 1 - btrackN;
  _gridtable->dgContextBaseTrack()[gridn] = btrackN;
  _gridtable->dgContextLowTrack()[gridn] = lowtrack;
  _gridtable->dgContextHiTrack()[gridn] = hitrack;
  int tt;
  for (tt = lowtrack; tt <= hitrack; tt++) {
    Array1D<SEQ*>* dgContext
        = _gridtable->renewDgContext(gridn, dgContextTrackRange + tt);
    Track* ttrack = _trackTable[btrackN + tt];
    if (!ttrack) {
      continue;
    }
    _gridtable->dgContextTrackBase()[gridn][dgContextTrackRange + tt]
        = ttrack->getBase();
    ttrack->buildDgContext(dgContext, allCtxwire);
  }
  std::vector<Wire*>::size_type jj;
  for (jj = 0; jj < allCtxwire.size(); jj++) {
    allCtxwire[jj]->_ext = 0;
  }
}

Array1D<SEQ*>* GridTable::renewDgContext(uint32_t gridn, uint32_t trackn)
{
  Array1D<SEQ*>* dgContext = _dgContextArray[gridn][trackn];
  for (uint32_t ii = 0; ii < dgContext->getCnt(); ii++) {
    _seqPool->free(dgContext->get(ii));
  }
  dgContext->resetCnt(0);
  SEQ* seq = _seqPool->alloc();
  seq->_ll[0] = 0;
  seq->_ll[1] = 0;
  seq->_ur[0] = 0;
  seq->_ur[1] = 0;
  dgContext->add(seq);
  return dgContext;
}

void GridTable::buildDgContext(int base, uint32_t level, uint32_t dir)
{
  *_dgContextBaseLvl = level;
  *_dgContextLowLvl = (int) level - (int) *_dgContextDepth >= 1
                          ? -(int) *_dgContextDepth
                          : 1 - (int) level;
  *_dgContextHiLvl = (int) level + (int) *_dgContextDepth < (int) _colCnt
                         ? (int) *_dgContextDepth
                         : (int) _colCnt - 1 - (int) level;
  int jj;
  for (jj = *_dgContextLowLvl; jj <= *_dgContextHiLvl; jj++) {
    _gridTable[dir][level + jj]->buildDgContext(*_dgContextDepth + jj, base);
  }
  // for the glitich between def _layerCnt and extRule _layerCnt,
  // extmeasure may look up one extra layer
  int dgContextTrackRange = _ccFlag;
  int tt;
  for (jj = -(int) *_dgContextDepth; jj < *_dgContextLowLvl; jj++) {
    for (tt = -dgContextTrackRange; tt <= dgContextTrackRange; tt++) {
      renewDgContext(*_dgContextDepth + jj, dgContextTrackRange + tt);
    }
  }
  for (jj = *_dgContextHiLvl + 1; jj < (int) *_dgContextDepth; jj++) {
    for (tt = -dgContextTrackRange; tt <= dgContextTrackRange; tt++) {
      renewDgContext(*_dgContextDepth + jj, dgContextTrackRange + tt);
    }
  }
}

int Grid::couplingCaps(int hiXY,
                       uint32_t couplingDist,
                       uint32_t& wireCnt,
                       rcx::CoupleAndCompute coupleAndCompute,
                       void* compPtr,
                       int* limitArray,
                       bool ttttGetDgOverlap)
{
  uint32_t coupleTrackNum = couplingDist;  // EXT-OPTIMIZE
  uint32_t ccThreshold = coupleTrackNum * _pitch;
  uint32_t TargetHighMarkedNet = _gridtable->targetHighMarkedNet();
  bool allNet = _gridtable->allNet();

  uint32_t domainAdjust = allNet || !TargetHighMarkedNet ? 0 : couplingDist;

  initContextGrids();
  setSearchDomain(domainAdjust);

  limitArray[0] = _lastFreeTrack;
  limitArray[1] = _base + _lastFreeTrack * _pitch;

  limitArray[6] = _searchHiTrack;
  limitArray[7] = _base + _searchHiTrack * _pitch;

  limitArray[2] = _currentTrack;
  limitArray[3] = _base + _currentTrack * _pitch;

  for (uint32_t ii = _currentTrack; ii <= _searchHiTrack; ii++) {
    int baseXY = _base + _pitch * ii;  // TO_VERIFY for continuation of track
    int hiEnd = hiXY - (ccThreshold + _pitch);
    if (baseXY >= hiEnd) {
      _currentTrack = ii;

      limitArray[4] = ii;
      limitArray[5] = _base + ii * _pitch;

      return baseXY;
    }

    Track* btrack = _trackTable[ii];
    if (btrack == nullptr) {
      continue;
    }

    int base = btrack->getBase();
    _gridtable->buildDgContext(base, _level, _dir);
    if (!ttttGetDgOverlap) {
      CoupleOptions coupleOptionsNull{};
      coupleAndCompute(coupleOptionsNull, compPtr);  // try print dgContext
    }

    Track* track = nullptr;
    bool tohi = true;
    while ((track = btrack->getNextSubTrack(track, tohi))) {
      _gridtable->setHandleEmptyOnly(false);
      uint32_t cnt1 = track->couplingCaps(nullptr,
                                          ii,
                                          coupleTrackNum,
                                          ccThreshold,
                                          nullptr,
                                          _level,
                                          coupleAndCompute,
                                          compPtr,
                                          ttttGetDgOverlap);
      wireCnt += cnt1;
      if (allNet || TargetHighMarkedNet) {
        _gridtable->setHandleEmptyOnly(true);
      }
      _gridtable->reverseTargetTrack();
      cnt1 = track->couplingCaps(nullptr,
                                 ii,
                                 coupleTrackNum,
                                 ccThreshold,
                                 nullptr,
                                 _level,
                                 coupleAndCompute,
                                 compPtr,
                                 ttttGetDgOverlap);
      wireCnt += cnt1;
      _gridtable->reverseTargetTrack();
    }
  }
  limitArray[4] = _searchHiTrack;
  limitArray[5] = hiXY;
  return hiXY;
}

int Grid::dealloc(int hiXY)
{
  for (uint32_t ii = _lastFreeTrack; ii <= _searchHiTrack; ii++) {
    int baseXY = _base + _pitch * ii;  // TO_VERIFY for continuation of track
    if (baseXY >= hiXY) {
      _lastFreeTrack = ii;
      return baseXY;
    }

    Track* btrack = _trackTable[ii];
    if (btrack == nullptr) {
      continue;
    }

    Track* track = nullptr;
    bool tohi = true;
    while ((track = btrack->getNextSubTrack(track, tohi))) {
      track->dealloc(_wirePoolPtr);
      _trackPoolPtr->free(track);
    }
    _trackTable[ii] = nullptr;
  }
  _lastFreeTrack = _searchHiTrack;
  return hiXY;
}

int GridTable::dealloc(uint32_t dir, int hiXY)
{
  for (uint32_t jj = 1; jj < _colCnt; jj++) {
    Grid* netGrid = _gridTable[dir][jj];
    if (netGrid == nullptr) {
      continue;
    }

    netGrid->dealloc(hiXY);
  }
  return hiXY;
}

int Track::getBandWires(Array1D<Wire*>* bandWire)
{
  uint32_t midx;
  Wire* wire;
  Wire* srcwire;
  int cnt = 0;
  for (midx = 0; midx < _markerCnt; midx++) {
    wire = _marker[midx];
    while (wire) {
      srcwire = wire->_srcId ? _grid->getWirePtr(wire->_srcId) : wire;
      if (srcwire->_ext == 0) {
        srcwire->_ext = 1;
        bandWire->add(srcwire);
        cnt++;
      }
      wire = wire->_next;
    }
  }
  return cnt;
}

int Grid::getBandWires(int hiXY,
                       uint32_t couplingDist,
                       uint32_t& wireCnt,
                       Array1D<Wire*>* bandWire,
                       int* limitArray)
{
  uint32_t coupleTrackNum = couplingDist;  // EXT-OPTIMIZE
  uint32_t ccThreshold = coupleTrackNum * _pitch;
  uint32_t TargetHighMarkedNet = _gridtable->targetHighMarkedNet();
  bool allNet = _gridtable->allNet();

  uint32_t domainAdjust = allNet || !TargetHighMarkedNet ? 0 : couplingDist;

  setSearchDomain(domainAdjust);

  int hiEnd = hiXY - (ccThreshold + _pitch);
  int endTrack = getMinMaxTrackNum(hiEnd);
  _currentTrack = endTrack;
  if (_base + _pitch * endTrack < hiEnd) {
    _currentTrack++;
  }
  _currentTrack = std::min(_currentTrack, _searchHiTrack);
  int minExtracted = _base + _pitch * _currentTrack;
  int baseXY = minExtracted;
  if (_currentTrack == _searchHiTrack) {
    baseXY = hiXY;
  }

  int fullEndTrack = getMinMaxTrackNum(hiXY) + coupleTrackNum + 2;
  if (fullEndTrack >= _trackCnt) {
    fullEndTrack = _trackCnt - 1;
  }
  int jj;
  bool tohi = true;
  Track* ttrack;
  Track* strack;
  bandWire->resetCnt(0);

  limitArray[0] = _lastFreeTrack;
  limitArray[1] = _base + _lastFreeTrack * _pitch;
  limitArray[6] = fullEndTrack;
  limitArray[7] = _base + fullEndTrack * _pitch;

  limitArray[2] = _currentTrack;
  limitArray[3] = _base + _currentTrack * _pitch;

  for (jj = _lastFreeTrack; jj <= fullEndTrack; jj++) {
    ttrack = _trackTable[jj];
    strack = nullptr;
    while ((strack = ttrack->getNextSubTrack(strack, tohi))) {
      strack->getBandWires(bandWire);
    }
  }
  limitArray[4] = fullEndTrack;
  limitArray[5] = _base + fullEndTrack * _pitch;

  for (jj = 0; jj < bandWire->getCnt(); jj++) {
    bandWire->get(jj)->_ext = 0;
  }
  return baseXY;
}

int GridTable::couplingCaps(int hiXY,
                            uint32_t couplingDist,
                            uint32_t dir,
                            uint32_t& wireCnt,
                            rcx::CoupleAndCompute coupleAndCompute,
                            void* compPtr,
                            bool getBandWire,
                            int** limitArray)
{
  _ttttGetDgOverlap = true;
  setCCFlag(couplingDist);

  if (getBandWire) {
    if (_bandWire == nullptr) {
      _bandWire = new Array1D<Wire*>(4096);
    }
  } else {
    delete (_bandWire);
    _bandWire = nullptr;
  }
  int minExtracted = hiXY;
  for (uint32_t jj = 1; jj < _colCnt; jj++) {
    Grid* netGrid = _gridTable[dir][jj];
    if (netGrid == nullptr) {
      continue;
    }

    int lastExtracted1;
    if (getBandWire) {
      lastExtracted1 = netGrid->getBandWires(
          hiXY, couplingDist, wireCnt, _bandWire, limitArray[jj]);
    } else {
      lastExtracted1 = netGrid->couplingCaps(hiXY,
                                             couplingDist,
                                             wireCnt,
                                             coupleAndCompute,
                                             compPtr,
                                             limitArray[jj],
                                             _ttttGetDgOverlap);
    }

    minExtracted = std::min(minExtracted, lastExtracted1);
  }
  return minExtracted;
}

TrackCursor Track::initTargetCursor(int noPowerWire) const
{
  TrackCursor cursor;
  cursor.wire = nullptr;
  for (cursor.marker = 0; cursor.marker < _markerCnt; cursor.marker++) {
    if (_marker[cursor.marker] == nullptr) {
      continue;
    }
    cursor.wire = _marker[cursor.marker];
    while (cursor.wire && noPowerWire && cursor.wire->isPower()) {
      cursor.wire = cursor.wire->_next;
    }
    if (cursor.wire) {
      break;
    }
  }
  return cursor;
}

Wire* Track::nextTargetCursor(TrackCursor& cursor, int noPowerWire) const
{
  if (cursor.wire) {
    cursor.wire = cursor.wire->_next;
    while (cursor.wire && noPowerWire && cursor.wire->isPower()) {
      cursor.wire = cursor.wire->_next;
    }
    if (!cursor.wire) {
      cursor.marker++;
    }
  }
  if (cursor.wire) {
    return cursor.wire;
  }
  for (; cursor.marker < _markerCnt; cursor.marker++) {
    if (_marker[cursor.marker] == nullptr) {
      continue;
    }
    cursor.wire = _marker[cursor.marker];
    while (cursor.wire && noPowerWire && cursor.wire->isPower()) {
      cursor.wire = cursor.wire->_next;
    }
    if (cursor.wire) {
      break;
    }
  }
  return cursor.wire;
}

uint32_t Track::trackContextOnConst(int orig,
                                    int end,
                                    int base,
                                    int width,
                                    uint32_t firstContextTrack,
                                    Array1D<int>* context) const
{
  Wire* swire = nullptr;
  for (uint32_t m = 0; m < _markerCnt; ++m) {
    Wire* w = _marker[m];
    while (w != nullptr) {
      if (w->_xy + w->_len >= base) {
        swire = w;
        break;
      }
      w = w->_next;
    }
    if (swire != nullptr) {
      break;
    }
  }
  if (!swire || swire->_xy >= (base + width)
      || (!firstContextTrack && swire->_srcId)) {
    return 0;
  }
  int p1 = swire->_base > orig ? swire->_base : orig;
  int send = swire->_base + swire->_width;
  int p2 = send < end ? send : end;
  if (p2 <= p1) {
    return 0;
  }
  context->add(p1);
  context->add(p2);
  return p2 - p1;
}

void Grid::gridContextOnParallel(int orig,
                                 int len,
                                 int base,
                                 int width,
                                 bool tohi,
                                 Array1D<int>* context) const
{
  context->resetCnt(0);
  context->add(orig);
  int end = orig + len;
  uint32_t lowTrack = const_cast<Grid*>(this)->getMinMaxTrackNum(orig);
  uint32_t hiTrack = const_cast<Grid*>(this)->getMinMaxTrackNum(orig + len);
  uint32_t firstContextTrack = 1;
  for (uint32_t jj = lowTrack; jj <= hiTrack; jj++) {
    Track* btrack = _trackTable[jj];
    if (btrack == nullptr) {
      continue;
    }
    Track* track = nullptr;
    while ((track = btrack->getNextSubTrack(track, tohi))) {
      track->trackContextOnConst(
          orig, end, base, width, firstContextTrack, context);
      firstContextTrack = 0;
    }
  }
  context->add(end);
}

void Grid::contextsOnParallel(int orig,
                              int len,
                              int base,
                              int width,
                              bool tohi,
                              Array1D<int>** ccContextArray) const
{
  uint32_t sdepth = _gridtable->contextDepth();
  if (sdepth == 0) {
    return;
  }
  uint32_t ii = _dir ? 0 : 1;
  for (uint32_t jj = 1; jj <= sdepth && (jj + _level) < _gridtable->getColCnt();
       jj++) {
    Grid* g = _gridtable->getGrid(ii, jj + _level);
    if (g != nullptr) {
      g->gridContextOnParallel(
          orig, len, base, width, tohi, ccContextArray[jj + _level]);
    }
  }
  for (uint32_t jj = 1; jj <= sdepth && jj < _level; jj++) {
    Grid* g = _gridtable->getGrid(ii, _level - jj);
    if (g != nullptr) {
      g->gridContextOnParallel(
          orig, len, base, width, tohi, ccContextArray[_level - jj]);
    }
  }
}

void Track::getTrackWiresConst(std::vector<Wire*>& ctxwire,
                               WirePtrSet& seen) const
{
  for (uint32_t midx = 0; midx < _markerCnt; midx++) {
    Wire* wire = _marker[midx];
    while (wire) {
      Wire* srcwire = wire->_srcId ? _grid->getWirePtr(wire->_srcId) : wire;
      if (seen.insert(srcwire)) {
        ctxwire.push_back(srcwire);
      }
      wire = wire->_next;
    }
  }
}

void Track::buildDgContextParallel(Array1D<SEQ*>* dgContext,
                                   WirePtrSet& seen,
                                   AthPool<SEQ>* seqPool) const
{
  std::vector<Wire*> ctxwire;
  Track* track = nullptr;
  bool tohi = true;
  uint32_t tcnt = 0;
  while ((track = const_cast<Track*>(this)->getNextSubTrack(track, tohi))) {
    tcnt++;
    track->getTrackWiresConst(ctxwire, seen);
  }
  uint32_t ctxsize = ctxwire.size();
  if (ctxsize == 0) {
    return;
  }
  if (tcnt > 1 && ctxsize > 1) {
    std::ranges::sort(ctxwire, compareAthWire());
  }
  const uint32_t xidx = 0;
  const uint32_t yidx = 1;
  const uint32_t lidx = _grid->getDir() == 1 ? xidx : yidx;
  const uint32_t bidx = _grid->getDir() == 1 ? yidx : xidx;
  int rsegid;
  for (uint32_t jj = 0; jj < ctxsize; jj++) {
    Wire* nwire = ctxwire[jj];
    SEQ* seq = seqPool->alloc();
    seq->_ll[lidx] = nwire->_xy;
    seq->_ll[bidx] = nwire->_base;
    seq->_ur[lidx] = nwire->_xy + nwire->_len;
    seq->_ur[bidx] = nwire->_base + nwire->_width;
    if (nwire->isPower() || nwire->isVia()) {
      seq->type = 0;
    } else {
      nwire->getNet()->getWire()->getProperty(static_cast<int>(nwire->_otherId),
                                              rsegid);
      seq->type = rsegid;
    }
    dgContext->add(seq);
  }
}

Array1D<SEQ*>* GridTable::renewDgContextParallel(
    uint32_t gridn,
    uint32_t trackn,
    CouplingWorkerState& worker) const
{
  if (worker.dgContextArray == nullptr) {
    return nullptr;
  }
  Array1D<SEQ*>* dgContext = worker.dgContextArray[gridn][trackn];
  for (int ii = 0; ii < dgContext->getCnt(); ii++) {
    worker.dgSeqPool.free(dgContext->get(ii));
  }
  dgContext->resetCnt(0);
  SEQ* seq = worker.dgSeqPool.alloc();
  seq->_ll[0] = 0;
  seq->_ll[1] = 0;
  seq->_ur[0] = 0;
  seq->_ur[1] = 0;
  dgContext->add(seq);
  return dgContext;
}

void Grid::buildDgContextParallel(int gridn,
                                  int base,
                                  CouplingWorkerState& worker) const
{
  worker.seenWires.clear();
  if (worker.dgContextArray == nullptr) {
    return;
  }

  uint32_t btrackN = const_cast<Grid*>(this)->getMinMaxTrackNum(base);
  uint32_t dgContextTrackRange = _gridtable->getCcFlag();
  int lowtrack
      = btrackN >= dgContextTrackRange ? -dgContextTrackRange : -btrackN;
  int hitrack = btrackN + dgContextTrackRange < _trackCnt
                    ? dgContextTrackRange
                    : _trackCnt - 1 - btrackN;
  worker.dgContextBaseTrack[gridn] = btrackN;
  worker.dgContextLowTrack[gridn] = lowtrack;
  worker.dgContextHiTrack[gridn] = hitrack;
  for (int tt = lowtrack; tt <= hitrack; tt++) {
    Array1D<SEQ*>* dgContext = _gridtable->renewDgContextParallel(
        gridn, dgContextTrackRange + tt, worker);
    if (dgContext == nullptr) {
      continue;
    }
    Track* ttrack = _trackTable[btrackN + tt];
    if (!ttrack) {
      continue;
    }
    worker.dgContextTrackBase[gridn][dgContextTrackRange + tt]
        = ttrack->getBase();
    ttrack->buildDgContextParallel(
        dgContext, worker.seenWires, &worker.dgSeqPool);
  }
}

void GridTable::buildDgContextParallel(int base,
                                       uint32_t level,
                                       uint32_t dir,
                                       CouplingWorkerState& worker) const
{
  if (worker.dgContextArray == nullptr) {
    return;
  }
  const int depth = static_cast<int>(worker.dgContextDepth);
  const int lvl = static_cast<int>(level);
  const int col_cnt = static_cast<int>(_colCnt);
  worker.dgContextBaseLvl = level;
  worker.dgContextLowLvl = lvl - depth >= 1 ? -depth : 1 - lvl;
  worker.dgContextHiLvl = lvl + depth < col_cnt ? depth : col_cnt - 1 - lvl;
  for (int jj = worker.dgContextLowLvl; jj <= worker.dgContextHiLvl; jj++) {
    _gridTable[dir][level + jj]->buildDgContextParallel(
        depth + jj, base, worker);
  }
  const int dgContextTrackRange = static_cast<int>(_ccFlag);
  for (int jj = -depth; jj < worker.dgContextLowLvl; jj++) {
    for (int tt = -dgContextTrackRange; tt <= dgContextTrackRange; tt++) {
      renewDgContextParallel(depth + jj, dgContextTrackRange + tt, worker);
    }
  }
  for (int jj = worker.dgContextHiLvl + 1; jj < depth; jj++) {
    for (int tt = -dgContextTrackRange; tt <= dgContextTrackRange; tt++) {
      renewDgContextParallel(depth + jj, dgContextTrackRange + tt, worker);
    }
  }
}

uint32_t Track::findOverlapParallel(Wire* origWire,
                                    uint32_t ccThreshold,
                                    Array1D<Wire*>* wTable,
                                    Array1D<Wire*>* nwTable,
                                    uint32_t met,
                                    rcx::CoupleAndCompute coupleAndCompute,
                                    void* compPtr,
                                    TrackCursor& targetCursor,
                                    bool targetHiTrack,
                                    bool targetReversed,
                                    bool handleEmptyOnly,
                                    CouplingWorkerState& worker) const
{
  rcx::CoupleOptions coupleOptions{};

  AthPool<Wire>* wirePool = &worker.wirePool;

  uint32_t NoPowerTarget = _grid->getGridTable()->noPowerTarget();
  bool srcMarked = origWire->getNet()->isMarked();
  uint32_t TargetHighMarkedNet = _grid->getGridTable()->targetHighMarkedNet();
  bool allNet = _grid->getGridTable()->allNet();
  bool needMarkedNetW2 = !allNet && TargetHighMarkedNet && !srcMarked;
  int TTTnoInNetCC = 0;
  int len1, len2, len3, rc;
  Wire* w2 = targetCursor.wire;
  bool useDbSdb = _grid->getGridTable()->usingDbSdb();

  uint32_t last = wTable->getCnt();
  bool inThreshold, skipCCgen;
  bool notExtractedW2;
  int exid;
  for (uint32_t ii = 0; ii < last; ii++) {
    Wire* w1 = wTable->get(ii);

    if (w2 == nullptr) {
      nwTable->add(w1);
      continue;
    }

    while (true) {
      notExtractedW2 = useDbSdb && !w2->isPower() && !w2->isVia()
                       && w2->getNet()->getWire()
                       && (!w2->getNet()->getWire()->getProperty(
                               static_cast<int>(w2->_otherId), exid)
                           || exid == 0);
      len1 = 0;
      len2 = 0;
      len3 = 0;

      inThreshold = true;
      if ((targetHiTrack
           && w2->_base
                  >= w1->_base + static_cast<int>(w1->_width + ccThreshold))
          || (!targetHiTrack
              && w1->_base
                     >= w2->_base
                            + static_cast<int>(w2->_width + ccThreshold))) {
        inThreshold = false;
      }

      skipCCgen
          = handleEmptyOnly || (needMarkedNetW2 && !w2->getNet()->isMarked());
      rc = w1->wireOverlap(w2, &len1, &len2, &len3);

      if (inThreshold && rc == 0) {
        if (len1 > 0) {
          Wire* newEmptyWire = origWire->makeWire(wirePool, w1->_xy, len1);
          nwTable->add(newEmptyWire);
        }
        Wire* wtwo = w2->_srcId ? _grid->getWirePtr(w2->_srcId) : w2;
        if (!notExtractedW2 && len2 > 0 && !skipCCgen
            && (!TTTnoInNetCC || wtwo->isPower() || origWire->isPower()
                || origWire->getNet() != wtwo->getNet())
            && (!targetReversed || wtwo->isPower()
                || !wtwo->getNet()->isMarked())) {
          Wire* topwire = targetHiTrack ? wtwo : origWire;
          Wire* botwire = targetHiTrack ? origWire : wtwo;
          int dist = topwire->_base - (botwire->_base + botwire->_width);

          if (dist > 0) {
            _grid->contextsOnParallel(w1->_xy + len1,
                                      len2,
                                      botwire->_base + botwire->_width,
                                      dist,
                                      targetHiTrack,
                                      worker.ccContextArray);
            coupleOptions[0] = met;

            int bBoxId = static_cast<int>(botwire->_boxId);
            if (useDbSdb) {
              bBoxId = botwire->getRsegId();
            }

            coupleOptions[1] = bBoxId;
            if (botwire->_otherId == 0) {
              coupleOptions[1] = -bBoxId;
            }

            int tBoxId = static_cast<int>(topwire->_boxId);
            if (useDbSdb) {
              tBoxId = topwire->getRsegId();
            }

            coupleOptions[2] = tBoxId;
            if (topwire->_otherId == 0) {
              coupleOptions[2] = -tBoxId;
            }

            coupleOptions[3] = len2;
            coupleOptions[4] = dist;
            coupleOptions[5] = w1->_xy + len1;
            coupleOptions[6] = botwire->_dir;

            coupleOptions[7] = botwire->_width;
            coupleOptions[8] = topwire->_width;
            coupleOptions[9] = botwire->_base;
            coupleOptions[11] = targetHiTrack ? 1 : 0;
            coupleOptions[18] = botwire->_track->getTrackNum();
            coupleAndCompute(coupleOptions, compPtr);
          }
        }

        if (len3 > 0) {
          w1->setXY(w1->_xy + len1 + len2, len3);
          w2 = nextTargetCursor(targetCursor, NoPowerTarget);
          if (!w2) {
            nwTable->add(w1);
            break;
          }
          continue;
        }
        wirePool->free(w1);
        break;
      }
      if (!inThreshold && rc == 0) {
        if (len3 > 0) {
          w2 = nextTargetCursor(targetCursor, NoPowerTarget);
          if (!w2) {
            nwTable->add(w1);
            break;
          }
          continue;
        }
        nwTable->add(w1);
        break;
      }
      if (rc == 1) {
        w2 = nextTargetCursor(targetCursor, NoPowerTarget);
        if (!w2) {
          nwTable->add(w1);
          break;
        }
        continue;
      }
      nwTable->add(w1);
      break;
    }
  }
  return nwTable->getCnt();
}

uint32_t Track::couplingCapsParallel(uint32_t srcTrack,
                                     uint32_t trackDist,
                                     uint32_t ccThreshold,
                                     uint32_t met,
                                     CoupleAndCompute coupleAndCompute,
                                     void* compPtr,
                                     bool ttttGetDgOverlap,
                                     bool tohi,
                                     bool handleEmptyOnly,
                                     bool targetReversed,
                                     CouplingWorkerState& worker) const
{
  bool noPowerTarget = _grid->getGridTable()->noPowerTarget() > 0;
  std::vector<Track*> targetSubTracks;
  std::vector<TrackCursor> targetCursors;
  targetSubTracks.reserve(trackDist + 4);
  targetCursors.reserve(trackDist + 4);

  uint32_t delt = 0;
  Track* tstrack = const_cast<Track*>(this);
  while (const_cast<Track*>(this)->nextSubTrackInRange(
      tstrack, delt, trackDist, srcTrack, tohi)) {
    targetSubTracks.push_back(tstrack);
    targetCursors.push_back(tstrack->initTargetCursor(noPowerTarget));
  }

  uint32_t dir = _grid->getDir();
  rcx::CoupleOptions coupleOptions{};

  Array1D<Wire*> w1Table;
  Array1D<Wire*> w2Table;
  Array1D<Wire*>*wTable, *nwTable, *twTable;

  bool useDbSdb = _grid->getGridTable()->usingDbSdb();
  int noPowerSource = _grid->getGridTable()->noPowerSource();
  uint32_t TargetHighMarkedNet = _grid->getGridTable()->targetHighMarkedNet();
  bool allNet = _grid->getGridTable()->allNet();
  AthPool<Wire>* wirePool = &worker.wirePool;
  uint32_t wireCnt = 0;
  int exid;

  if (ttttGetDgOverlap) {
    coupleOptions[0] = -met;
    coupleOptions[5] = 1;
    coupleAndCompute(coupleOptions, compPtr);
  }
  int nexy, nelen;
  Wire* wire = nullptr;
  Wire* pwire = nullptr;
  Wire* nwire = const_cast<Track*>(this)->getNextWire(wire);
  for (wire = nwire; wire; pwire = wire, wire = nwire) {
    nwire = const_cast<Track*>(this)->getNextWire(wire);
    if (!wire->isPower() && nwire && nwire->isPower()
        && nwire->_xy < wire->_xy + wire->_len) {
      coupleOptions[19] = 0;
    }
    if (wire->isPower() && nwire && !nwire->isPower()
        && nwire->_xy < wire->_xy + wire->_len) {
      coupleOptions[19] = 0;
    }

    if (noPowerSource && wire->isPower()) {
      continue;
    }

    if (!allNet && !TargetHighMarkedNet && !wire->getNet()->isMarked()) {
      continue;
    }
    if (tohi
        && _grid->getMinMaxTrackNum(wire->_base + wire->_width)
               != static_cast<int>(srcTrack)) {
      continue;
    }
    if (!tohi && wire->_srcId > 0) {
      continue;
    }
    if (useDbSdb && !wire->isPower() && !wire->isVia()
        && wire->getNet()->getWire()
        && (!wire->getNet()->getWire()->getProperty(
                static_cast<int>(wire->_otherId), exid)
            || exid == 0)) {
      continue;
    }

    wireCnt++;

    w1Table.resetCnt();
    wTable = &w1Table;
    nwTable = &w2Table;
    nexy = wire->_xy;
    nelen = wire->_len;
    int delta = 0;
    if (pwire) {
      delta = pwire->_xy + pwire->_len - wire->_xy;
    }
    if (pwire && delta > 0
        && wire->_base + wire->_width < pwire->_base + pwire->_width) {
      nexy += delta;
      nelen -= delta;
    }
    if (nwire) {
      delta = wire->_xy + wire->_len - nwire->_xy;
    }
    if (nwire && delta > 0
        && wire->_base + wire->_width < nwire->_base + nwire->_width) {
      nelen -= delta;
    }
    if (nelen <= 0) {
      continue;
    }
    Wire* newEmptyWire = wire->makeWire(wirePool, nexy, nelen);
    wTable->add(newEmptyWire);

    Wire* origWire = wire->_srcId ? _grid->getWirePtr(wire->_srcId) : wire;
    for (size_t idx = 0; idx < targetSubTracks.size(); ++idx) {
      nwTable->resetCnt();

      targetSubTracks[idx]->findOverlapParallel(origWire,
                                                ccThreshold,
                                                wTable,
                                                nwTable,
                                                met,
                                                coupleAndCompute,
                                                compPtr,
                                                targetCursors[idx],
                                                tohi,
                                                targetReversed,
                                                handleEmptyOnly,
                                                worker);

      twTable = wTable;
      wTable = nwTable;
      nwTable = twTable;

      if (wTable->getCnt() == 0) {
        break;
      }
    }

    for (int kk = 0; kk < wTable->getCnt(); kk++) {
      Wire* empty = wTable->get(kk);

      coupleOptions[0] = met;

      int wBoxId = static_cast<int>(wire->_boxId);
      if (useDbSdb) {
        wBoxId = wire->getRsegId();
      }

      coupleOptions[1] = wBoxId;
      if (wire->_otherId == 0) {
        coupleOptions[1] = -wBoxId;
      }

      coupleOptions[2] = 0;

      coupleOptions[3] = empty->_len;
      coupleOptions[4] = -1;
      coupleOptions[5] = empty->_xy;
      coupleOptions[6] = wire->_dir;

      coupleOptions[7] = wire->_width;
      coupleOptions[8] = 0;
      coupleOptions[9] = wire->_base;
      coupleOptions[10] = dir;

      coupleOptions[11] = tohi ? 1 : 0;
      coupleOptions[20] = 0;

      coupleAndCompute(coupleOptions, compPtr);
      wirePool->free(empty);
    }
  }
  return wireCnt;
}

int Grid::prepareCouplingCapsRange(int hiXY,
                                   uint32_t couplingDist,
                                   int* limitArray,
                                   uint32_t& startTrack,
                                   uint32_t& endTrack)
{
  uint32_t coupleTrackNum = couplingDist;
  uint32_t ccThreshold = coupleTrackNum * _pitch;
  uint32_t TargetHighMarkedNet = _gridtable->targetHighMarkedNet();
  bool allNet = _gridtable->allNet();
  uint32_t domainAdjust = allNet || !TargetHighMarkedNet ? 0 : couplingDist;

  setSearchDomain(domainAdjust);

  limitArray[0] = _lastFreeTrack;
  limitArray[1] = _base + _lastFreeTrack * _pitch;

  limitArray[6] = _searchHiTrack;
  limitArray[7] = _base + _searchHiTrack * _pitch;

  limitArray[2] = _currentTrack;
  limitArray[3] = _base + _currentTrack * _pitch;

  startTrack = _currentTrack;
  int hiEnd = hiXY - (ccThreshold + _pitch);
  for (uint32_t ii = _currentTrack; ii <= _searchHiTrack; ii++) {
    int baseXY = _base + _pitch * ii;
    if (baseXY >= hiEnd) {
      _currentTrack = ii;
      endTrack = ii;
      limitArray[4] = ii;
      limitArray[5] = _base + ii * _pitch;
      return baseXY;
    }
  }
  endTrack = _searchHiTrack + 1;
  limitArray[4] = _searchHiTrack;
  limitArray[5] = hiXY;
  return hiXY;
}

int GridTable::couplingCapsParallel(int hiXY,
                                    uint32_t couplingDist,
                                    uint32_t dir,
                                    uint32_t& wireCnt,
                                    rcx::CoupleAndCompute coupleAndCompute,
                                    extMeasure* m,
                                    int** limitArray,
                                    int numThreads)
{
  _ttttGetDgOverlap = true;
  setCCFlag(couplingDist);
  delete _bandWire;
  _bandWire = nullptr;

  struct TrackTask
  {
    Grid* grid;
    uint32_t level;
    uint32_t trackIdx;
  };

  std::vector<TrackTask> tasks;
  int minExtracted = hiXY;

  for (uint32_t jj = 1; jj < _colCnt; jj++) {
    Grid* netGrid = _gridTable[dir][jj];
    if (netGrid == nullptr) {
      continue;
    }
    uint32_t startTrack = 0;
    uint32_t endTrack = 0;
    int lastExtracted1 = netGrid->prepareCouplingCapsRange(
        hiXY, couplingDist, limitArray[jj], startTrack, endTrack);
    minExtracted = std::min(minExtracted, lastExtracted1);

    for (uint32_t ii = startTrack; ii < endTrack; ii++) {
      if (netGrid->getTrackPtr(ii) != nullptr) {
        tasks.push_back({.grid = netGrid, .level = jj, .trackIdx = ii});
      }
    }
  }

  if (tasks.empty()) {
    return minExtracted;
  }

  const bool tohi1 = _ccTargetHighTracks > 0;
  const bool tohi2 = (_ccTargetHighTracks == 2 ? 0 : 2) > 0;
  const bool rev1 = _targetTrackReversed;
  const bool rev2 = !_targetTrackReversed;
  const bool handleEmpty2 = _allNet || (_ccTargetHighMarkedNet != 0);

  constexpr size_t kMinParallelTracks = 128;
  if (numThreads <= 1 || tasks.size() < kMinParallelTracks) {
    CouplingWorkerState worker(
        *_dgContextDepth, *_dgContextPlanes, *_dgContextTracks, _colCnt);
    extMeasure workerM(m->getLogger());
    workerM.initFromTemplate(*m);
    workerM._dgContextArray = worker.dgContextArray;
    workerM._dgContextDepth = &worker.dgContextDepth;
    workerM._dgContextPlanes = &worker.dgContextPlanes;
    workerM._dgContextTracks = &worker.dgContextTracks;
    workerM._dgContextBaseLvl = &worker.dgContextBaseLvl;
    workerM._dgContextLowLvl = &worker.dgContextLowLvl;
    workerM._dgContextHiLvl = &worker.dgContextHiLvl;
    workerM._dgContextBaseTrack = worker.dgContextBaseTrack;
    workerM._dgContextLowTrack = worker.dgContextLowTrack;
    workerM._dgContextHiTrack = worker.dgContextHiTrack;
    workerM._dgContextTrackBase = worker.dgContextTrackBase;
    workerM._ccContextArray = worker.ccContextArray;
    workerM._rcBuffer = nullptr;

    for (const TrackTask& task : tasks) {
      Track* btrack = task.grid->getTrackPtr(task.trackIdx);
      buildDgContextParallel(btrack->getBase(), task.level, dir, worker);
      uint32_t ccThreshold = couplingDist * task.grid->getPitch();
      Track* track = nullptr;
      while ((track = btrack->getNextSubTrack(track, true))) {
        wireCnt += track->couplingCapsParallel(task.trackIdx,
                                               couplingDist,
                                               ccThreshold,
                                               task.level,
                                               coupleAndCompute,
                                               &workerM,
                                               _ttttGetDgOverlap,
                                               tohi1,
                                               false,
                                               rev1,
                                               worker);
        wireCnt += track->couplingCapsParallel(task.trackIdx,
                                               couplingDist,
                                               ccThreshold,
                                               task.level,
                                               coupleAndCompute,
                                               &workerM,
                                               _ttttGetDgOverlap,
                                               tohi2,
                                               handleEmpty2,
                                               rev2,
                                               worker);
      }
    }
    m->_totCCcnt += workerM._totCCcnt;
    m->_totSmallCCcnt += workerM._totSmallCCcnt;
    m->_totBigCCcnt += workerM._totBigCCcnt;
    m->_totSignalSegCnt += workerM._totSignalSegCnt;
    m->_totSegCnt += workerM._totSegCnt;
    return minExtracted;
  }

  const size_t targetChunks = static_cast<size_t>(numThreads) * 8;
  const size_t chunkSize = std::max<size_t>(
      1, std::min<size_t>(8, (tasks.size() + targetChunks - 1) / targetChunks));
  const size_t numChunks = (tasks.size() + chunkSize - 1) / chunkSize;

  std::vector<RcUpdateBuffer> chunkBuffers(numChunks);
  std::vector<uint32_t> chunkWireCnt(numChunks, 0);
  std::vector<std::exception_ptr> chunkErrors(numChunks);

  uint32_t totCC = 0;
  uint32_t totSmallCC = 0;
  uint32_t totBigCC = 0;
  uint32_t totSigSeg = 0;
  uint32_t totSeg = 0;

#pragma omp parallel num_threads(numThreads) \
    reduction(+ : totCC, totSmallCC, totBigCC, totSigSeg, totSeg)
  {
    CouplingWorkerState worker(
        *_dgContextDepth, *_dgContextPlanes, *_dgContextTracks, _colCnt);
    extMeasure workerM(m->getLogger());
    workerM.initFromTemplate(*m);
    workerM._dgContextArray = worker.dgContextArray;
    workerM._dgContextDepth = &worker.dgContextDepth;
    workerM._dgContextPlanes = &worker.dgContextPlanes;
    workerM._dgContextTracks = &worker.dgContextTracks;
    workerM._dgContextBaseLvl = &worker.dgContextBaseLvl;
    workerM._dgContextLowLvl = &worker.dgContextLowLvl;
    workerM._dgContextHiLvl = &worker.dgContextHiLvl;
    workerM._dgContextBaseTrack = worker.dgContextBaseTrack;
    workerM._dgContextLowTrack = worker.dgContextLowTrack;
    workerM._dgContextHiTrack = worker.dgContextHiTrack;
    workerM._dgContextTrackBase = worker.dgContextTrackBase;
    workerM._ccContextArray = worker.ccContextArray;

#pragma omp for schedule(dynamic, 1)
    for (size_t chunkIdx = 0; chunkIdx < numChunks; ++chunkIdx) {
      try {
        const size_t begin = chunkIdx * chunkSize;
        const size_t end = std::min(begin + chunkSize, tasks.size());
        RcUpdateBuffer& buf = chunkBuffers[chunkIdx];
        buf.reserve((end - begin) * 32);
        workerM._rcBuffer = &buf;

        uint32_t localWireCnt = 0;
        for (size_t ti = begin; ti < end; ++ti) {
          const TrackTask& task = tasks[ti];
          Track* btrack = task.grid->getTrackPtr(task.trackIdx);
          buildDgContextParallel(btrack->getBase(), task.level, dir, worker);
          uint32_t ccThreshold = couplingDist * task.grid->getPitch();
          Track* track = nullptr;
          while ((track = btrack->getNextSubTrack(track, true))) {
            localWireCnt += track->couplingCapsParallel(task.trackIdx,
                                                        couplingDist,
                                                        ccThreshold,
                                                        task.level,
                                                        coupleAndCompute,
                                                        &workerM,
                                                        _ttttGetDgOverlap,
                                                        tohi1,
                                                        false,
                                                        rev1,
                                                        worker);
            localWireCnt += track->couplingCapsParallel(task.trackIdx,
                                                        couplingDist,
                                                        ccThreshold,
                                                        task.level,
                                                        coupleAndCompute,
                                                        &workerM,
                                                        _ttttGetDgOverlap,
                                                        tohi2,
                                                        handleEmpty2,
                                                        rev2,
                                                        worker);
          }
        }
        chunkWireCnt[chunkIdx] = localWireCnt;
      } catch (...) {
        chunkErrors[chunkIdx] = std::current_exception();
      }
    }

    totCC += workerM._totCCcnt;
    totSmallCC += workerM._totSmallCCcnt;
    totBigCC += workerM._totBigCCcnt;
    totSigSeg += workerM._totSignalSegCnt;
    totSeg += workerM._totSegCnt;
  }

  for (size_t chunkIdx = 0; chunkIdx < numChunks; ++chunkIdx) {
    if (chunkErrors[chunkIdx]) {
      std::rethrow_exception(chunkErrors[chunkIdx]);
    }
  }

  extMain* extMainPtr = m->_extMain;
  for (size_t chunkIdx = 0; chunkIdx < numChunks; ++chunkIdx) {
    wireCnt += chunkWireCnt[chunkIdx];
    extMainPtr->replayRcUpdates(chunkBuffers[chunkIdx]);
  }
  m->_totCCcnt += totCC;
  m->_totSmallCCcnt += totSmallCC;
  m->_totBigCCcnt += totBigCC;
  m->_totSignalSegCnt += totSigSeg;
  m->_totSegCnt += totSeg;

  return minExtracted;
}

int Grid::initCouplingCapLoops(uint32_t couplingDist,
                               rcx::CoupleAndCompute coupleAndCompute,
                               void* compPtr,
                               bool startSearchTrack,
                               int startXY)
{
  uint32_t TargetHighMarkedNet = _gridtable->targetHighMarkedNet();
  bool allNet = _gridtable->allNet();

  uint32_t domainAdjust = allNet || !TargetHighMarkedNet ? 0 : couplingDist;

  initContextGrids();
  setSearchDomain(domainAdjust);
  if (startSearchTrack) {
    _currentTrack = _searchLowTrack;
  } else {
    _currentTrack = (startXY - _base) / _pitch;
  }
  _lastFreeTrack = 0;

  return _base + _pitch * _searchHiTrack;
}

void GridTable::initCouplingCapLoops(uint32_t dir,
                                     uint32_t couplingDist,
                                     rcx::CoupleAndCompute coupleAndCompute,
                                     void* compPtr,
                                     int* startXY)
{
  _ttttGetDgOverlap = true;
  setCCFlag(couplingDist);

  for (uint32_t jj = 1; jj < _colCnt; jj++) {
    Grid* netGrid = _gridTable[dir][jj];
    if (netGrid == nullptr) {
      continue;
    }

    if (startXY == nullptr) {
      netGrid->initCouplingCapLoops(couplingDist, coupleAndCompute, compPtr);
    } else {
      netGrid->initCouplingCapLoops(
          couplingDist, coupleAndCompute, compPtr, false, startXY[jj]);
    }
  }
}

}  // namespace rcx

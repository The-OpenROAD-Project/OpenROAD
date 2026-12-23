// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <list>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "boost/icl/interval_set.hpp"
#include "db/obj/frAccess.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frFig.h"
#include "db/obj/frInst.h"
#include "db/obj/frTrackPattern.h"
#include "db/tech/frLayer.h"
#include "db/tech/frTechObject.h"
#include "db/tech/frViaDef.h"
#include "drt-global.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"

namespace odb {
class dbDatabase;
class dbTechNonDefaultRule;
class dbBlock;
class dbTech;
class dbSBox;
class dbTechLayer;
class dbWireDecoder;
}  // namespace odb
namespace utl {
class Logger;
}
namespace drt::io {
using viaRawPriorityTuple = std::tuple<bool,          // not default via
                                       frCoord,       // lowerWidth
                                       frCoord,       // upperWidth
                                       bool,          // not align upper
                                       frCoord,       // cutArea
                                       frCoord,       // upperArea
                                       frCoord,       // lowerArea
                                       bool,          // not align lower
                                       std::string>;  // via name

class Parser
{
 public:
  // constructors
  Parser(odb::dbDatabase* dbIn,
         frDesign* design,
         utl::Logger* loggerIn,
         RouterConfiguration* router_cfg);

  // others
  void readDesign(odb::dbDatabase*);
  void readTechAndLibs(odb::dbDatabase*);
  void postProcess();
  // Sets the margins of each layer around a worker's route box from the
  // layer's rules.
  void initSafeDists();
  frLayerNum getTopPinLayer();
  void initDefaultVias();
  /**
   * Initializes secondary viadefs.
   *
   * This function initializes 'frLayer::secondaryViaDefs_', which are needed to
   * replace lonely vias ('frLayer::defaultViaDef_') according to
   * LEF58_MAXSPACING constraints. Usage of 'frLayer::secondaryViaDefs_' is in
   * FlexDRWorker::route_queue_main(std::queue<RouteQueueEntry>& rerouteQueue)
   *
   */
  void initSecondaryVias();
  auto& getTrackOffsetMap() { return trackOffsetMap_; }
  std::vector<frTrackPattern*>& computePrefTrackPatterns()
  {
    return prefTrackPatterns_;
  }
  void updateDesign();
  frInst* setInst(odb::dbInst*);
  frNet* addNet(odb::dbNet* db_net);
  // Reads the non-default rules.
  void setNDRs(odb::dbDatabase* db);

 private:
  frDesign* getDesign() const;
  frBlock* getBlock() const;
  frTechObject* getTech() const;
  void setMasters(odb::dbDatabase*);
  void setTechVias(odb::dbTech*);
  void setTechViaRules(odb::dbTech*);
  void setDieArea(odb::dbBlock*);
  void setTracks(odb::dbBlock*);
  void setInsts(odb::dbBlock*);
  void setObstructions(odb::dbBlock*);
  void setBTerms(odb::dbBlock*);
  odb::Rect getViaBoxForTermAboveMaxLayer(odb::dbBTerm* term,
                                          frLayerNum& finalLayerNum);
  void setBTerms_addPinFig_helper(frBPin* pinIn,
                                  odb::Rect bbox,
                                  frLayerNum finalLayerNum);
  void setVias(odb::dbBlock*);
  void updateNetRouting(frNet*, odb::dbNet*);
  // Adds the patch at the decoder's RECT, which is placed from origin.
  void addPatchWire(frNet* net,
                    const odb::dbWireDecoder& decoder,
                    const odb::Point& origin);
  void setNets(odb::dbBlock*);
  void setMarkers(odb::dbBlock*);
  void setAccessPoints(odb::dbDatabase*);
  void getSBoxCoords(odb::dbSBox*,
                     frCoord&,
                     frCoord&,
                     frCoord&,
                     frCoord&,
                     frCoord&);
  void setLayers(odb::dbTech*);
  void addDefaultMasterSliceLayer();
  void addDefaultCutLayer();
  void addRoutingLayer(odb::dbTechLayer*);
  void addCutLayer(odb::dbTechLayer*);
  void addMasterSliceLayer(odb::dbTechLayer*);
  void setRoutingLayerProperties(odb::dbTechLayer* layer, frLayer* tmpLayer);
  void setCutLayerProperties(odb::dbTechLayer* layer, frLayer* tmpLayer);

  void createNDR(odb::dbTechNonDefaultRule* ndr);
  void convertLef58MinCutConstraints();
  void addCutClassMinimumcutConstraints(
      frLayer* layer,
      const odb::dbTechLayerMinCutRule* dbRule,
      frLayer* cutLayer,
      frMinimumcutConnectionEnum connection);

  // postProcess functions
  void checkFig(frPinFig* uFig,
                const frString& term_name,
                const odb::dbTransform& xform,
                bool& foundTracks,
                bool& foundCenterTracks,
                bool& hasPolys);
  void checkPins();
  void getViaRawPriority(const frViaDef* viaDef, viaRawPriorityTuple& priority);
  void initDefaultVias_GF14(const std::string& node);
  void initCutLayerWidth();
  void initConstraintLayerIdx();

  // instance analysis
  void instAnalysis();

  // misc
  void addFakeNets();

  odb::dbDatabase* db_;
  frDesign* design_;
  utl::Logger* logger_;
  RouterConfiguration* router_cfg_;
  // temporary variables
  int readLayerCnt_;
  odb::dbTechLayer* masterSliceLayer_;
  frOrderedIdMap<
      frMaster*,
      std::map<odb::dbOrientType,
               std::map<std::vector<frCoord>, frOrderedIdSet<frInst*>>>>
      trackOffsetMap_;
  std::vector<frTrackPattern*> prefTrackPatterns_;
};

class Writer
{
 public:
  // constructors
  Writer(frDesign* design, utl::Logger* loggerIn)
      : design_(design), logger_(loggerIn)
  {
  }
  // getters
  frTechObject* getTech() const;
  frDesign* getDesign() const;
  // others
  void updateDb(odb::dbDatabase* db,
                RouterConfiguration* router_cfg,
                bool pin_access = false,
                bool snapshot = false);
  void updateTrackAssignment(odb::dbBlock* block);

 private:
  void fillConnFigs(int verbose);
  void fillConnFigs_net(frNet* net);
  void updateDbConn(odb::dbBlock* block, odb::dbTech* db_tech, bool snapshot);
  void writeViaDefToODB(odb::dbBlock* block,
                        odb::dbTech* db_tech,
                        const frViaDef* via);
  void updateDbAccessPoints(odb::dbBlock* block, odb::dbTech* db_tech);
  void updateDbAccessPoint(odb::dbAccessPoint* db_ap,
                           frAccessPoint* ap,
                           odb::dbTech* db_tech,
                           odb::dbBlock* block);

  frDesign* design_;
  utl::Logger* logger_;
  std::map<frString, std::list<std::shared_ptr<frConnFig>>>
      connFigs_;  // all connFigs ready to def
  std::vector<frViaDef*> viaDefs_;
};

/**
 * This class handles BTerms above top routing layer. It creates a stack of vias
 * from the lowest pin shape down to the top routing layer so that the pin is
 * accessible to the router.
 */
class TopLayerBTermHandler
{
 public:
  TopLayerBTermHandler(frDesign* design,
                       odb::dbDatabase* db,
                       utl::Logger* logger,
                       RouterConfiguration* router_cfg)
      : design_(design), db_(db), logger_(logger), router_cfg_(router_cfg)
  {
  }
  void processBTermsAboveTopLayer(bool has_routing = false);

 private:
  void stackVias(odb::dbBTerm* bterm,
                 int top_layer_idx,
                 int bterm_bottom_layer_idx,
                 bool has_routing);
  int countNetBTermsAboveMaxLayer(odb::dbNet* net);
  bool netHasStackedVias(odb::dbNet* net);
  /**
   * @brief Finds the best track on the TOP_ROUTING_LAYER to be the via position
   *
   * @param pin_rect The BTerm pin rectange shape.
   * @returns The chosen via location for stacking the vias up to the
   * TOP_ROUTING_LAYER
   */
  odb::Point getBestViaPosition(odb::Rect pin_rect);
  frDesign* design_;
  odb::dbDatabase* db_;
  utl::Logger* logger_;
  RouterConfiguration* router_cfg_;
};
}  // namespace drt::io

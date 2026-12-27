// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "boost/graph/connected_components.hpp"
#include "boost/polygon/polygon.hpp"
#include "db/obj/frAccess.h"
#include "db/obj/frFig.h"
#include "db/obj/frVia.h"
#include "db/tech/frConstraint.h"
#include "drt-global.h"
#include "frBaseTypes.h"
#include "frProfileTask.h"
#include "io/io.h"
#include "odb/dbTransform.h"
#include "odb/dbTypes.h"
#include "utl/Logger.h"

using odb::dbTechLayerType;

namespace drt {

using Rectangle = boost::polygon::rectangle_data<int>;
namespace gtl = boost::polygon;

int io::Parser::getTopPinLayer()
{
  frLayerNum topPinLayer = 0;
  if (getBlock()) {
    for (const auto& bTerm : getBlock()->getTerms()) {
      if (bTerm->getNet() && !bTerm->getNet()->isSpecial()) {
        for (const auto& pin : bTerm->getPins()) {
          for (const auto& fig : pin->getFigs()) {
            topPinLayer = std::max(
                topPinLayer, static_cast<frShape*>(fig.get())->getLayerNum());
          }
        }
      }
    }
    for (const auto& inst : getBlock()->getInsts()) {
      for (const auto& iTerm : inst->getInstTerms()) {
        if (iTerm->getNet() && !iTerm->getNet()->isSpecial()) {
          for (const auto& pin : iTerm->getTerm()->getPins()) {
            for (const auto& fig : pin->getFigs()) {
              topPinLayer = std::max(
                  topPinLayer, static_cast<frShape*>(fig.get())->getLayerNum());
            }
          }
        }
      }
    }
  }
  return topPinLayer;
}

namespace {

frCoord crossTrackSpan(const frLayer* layer, const odb::Rect& box)
{
  const odb::dbTechLayerDir dir = layer->getDir();
  if (dir == odb::dbTechLayerDir::HORIZONTAL) {
    return box.dy();
  }
  if (dir == odb::dbTechLayerDir::VERTICAL) {
    return box.dx();
  }
  return box.minDXDY();
}

bool isCentered(const odb::Rect& box)
{
  return box.xMin() == -box.xMax() && box.yMin() == -box.yMax();
}

// A single-cut via enclosure on a routing layer is misaligned when its
// cross-track span exceeds both its along-track span and the layer's default
// routing width.
bool isEnclosureMisaligned(const frLayer* layer, const odb::Rect& box)
{
  const odb::dbTechLayerDir dir = layer->getDir();
  if (dir != odb::dbTechLayerDir::HORIZONTAL
      && dir != odb::dbTechLayerDir::VERTICAL) {
    return false;
  }
  const frCoord cross = crossTrackSpan(layer, box);
  const frCoord along
      = dir == odb::dbTechLayerDir::HORIZONTAL ? box.dx() : box.dy();
  return cross > along && std::cmp_greater(cross, layer->getWidth());
}

}  // namespace

void io::Parser::initDefaultVias()
{
  for (auto& uViaDef : getTech()->getVias()) {
    auto viaDef = uViaDef.get();
    getTech()->getLayer(viaDef->getCutLayerNum())->addViaDef(viaDef);
  }
  for (auto& userDefinedVia : getDesign()->getUserSelectedVias()) {
    if (getTech()->name2via_.find(userDefinedVia)
        == getTech()->name2via_.end()) {
      logger_->error(
          DRT, 608, "Could not find user defined via {}", userDefinedVia);
    }
    auto viaDef = getTech()->getVia(userDefinedVia);
    getTech()->getLayer(viaDef->getCutLayerNum())->setDefaultViaDef(viaDef);
  }
  // Check whether there are pins above top routing layer
  frLayerNum topPinLayer = getTopPinLayer();

  for (auto layerNum = getTech()->getBottomLayerNum();
       layerNum <= getTech()->getTopLayerNum();
       ++layerNum) {
    auto layer = getTech()->getLayer(layerNum);
    if (layer->getType() != dbTechLayerType::CUT) {
      continue;
    }
    if (layer->getDefaultViaDef() != nullptr) {
      continue;
    }
    // Check whether viaDefs set is empty
    const auto& viaDefs = layer->getViaDefs();
    if (!viaDefs.empty()) {
      std::map<int, std::map<viaRawPriorityTuple, const frViaDef*>>
          cuts2ViaDefs;
      for (auto& viaDef : viaDefs) {
        int cutNum = int(viaDef->getCutFigs().size());
        viaRawPriorityTuple priority;
        getViaRawPriority(viaDef, priority);
        cuts2ViaDefs[cutNum][priority] = viaDef;
      }
      auto iter_1cut = cuts2ViaDefs.find(1);
      if (iter_1cut != cuts2ViaDefs.end() && !iter_1cut->second.empty()) {
        const frViaDef* defaultSingleCutVia = iter_1cut->second.begin()->second;
        const frLayer* layer1
            = getTech()->getLayer(defaultSingleCutVia->getLayer1Num());
        const frLayer* layer2
            = getTech()->getLayer(defaultSingleCutVia->getLayer2Num());
        const frVia defVia(defaultSingleCutVia);
        const odb::Rect defBox1 = defVia.getLayer1BBox();
        const odb::Rect defBox2 = defVia.getLayer2BBox();
        const bool mis1 = isEnclosureMisaligned(layer1, defBox1);
        const bool mis2 = isEnclosureMisaligned(layer2, defBox2);
        if (layerNum <= router_cfg_->TOP_ROUTING_LAYER && (mis1 || mis2)) {
          const frCoord defCross1 = crossTrackSpan(layer1, defBox1);
          const frCoord defCross2 = crossTrackSpan(layer2, defBox2);
          const odb::Rect defCut = defVia.getCutBBox();
          const int defCutClass = defaultSingleCutVia->getCutClassIdx();
          const auto rank = [mis1](const frCoord c1, const frCoord c2) {
            return mis1 ? std::pair<frCoord, frCoord>(c1, c2)
                        : std::pair<frCoord, frCoord>(c2, c1);
          };
          std::pair<frCoord, frCoord> bestCross = rank(defCross1, defCross2);
          for (const auto& [priority, cand] : iter_1cut->second) {
            const frVia candVia(cand);
            const odb::Rect candCut = candVia.getCutBBox();
            const odb::Rect box1 = candVia.getLayer1BBox();
            const odb::Rect box2 = candVia.getLayer2BBox();
            if (!isCentered(candCut) || !isCentered(box1)
                || !isCentered(box2)) {
              continue;
            }
            const bool sameCut = cand->getCutClassIdx() == defCutClass
                                 && candCut.dx() == defCut.dx()
                                 && candCut.dy() == defCut.dy();
            if (!sameCut || isEnclosureMisaligned(layer1, box1)
                || isEnclosureMisaligned(layer2, box2)) {
              continue;
            }
            const frCoord cross1 = crossTrackSpan(layer1, box1);
            const frCoord cross2 = crossTrackSpan(layer2, box2);
            if (cross1 > defCross1 - (mis1 ? 1 : 0)
                || cross2 > defCross2 - (mis2 ? 1 : 0)) {
              continue;
            }
            const std::pair<frCoord, frCoord> candCross = rank(cross1, cross2);
            if (candCross < bestCross) {
              defaultSingleCutVia = cand;
              bestCross = candCross;
            }
          }
        }
        getTech()->getLayer(layerNum)->setDefaultViaDef(defaultSingleCutVia);
      } else if (layerNum > router_cfg_->TOP_ROUTING_LAYER) {
        // We may need vias here to stack up to bumps.  However there
        // may not be a single cut via.  Since we aren't routing, but
        // just stacking, we'll use the best via we can find.
        auto via_map = cuts2ViaDefs.begin()->second;
        getTech()->getLayer(layerNum)->setDefaultViaDef(
            via_map.begin()->second);
      } else if (layerNum >= router_cfg_->BOTTOM_ROUTING_LAYER) {
        logger_->error(DRT,
                       234,
                       "{} does not have single-cut via.",
                       getTech()->getLayer(layerNum)->getName());
      }
    } else {
      if (layerNum >= router_cfg_->BOTTOM_ROUTING_LAYER
          && (layerNum
              <= std::max(router_cfg_->TOP_ROUTING_LAYER, topPinLayer))) {
        logger_->error(DRT,
                       233,
                       "{} does not have any vias.",
                       getTech()->getLayer(layerNum)->getName());
      }
    }
    // generate via if default via enclosure is not along pref dir
    if (router_cfg_->ENABLE_VIA_GEN
        && layerNum <= router_cfg_->TOP_ROUTING_LAYER
        && layer->getDefaultViaDef() != nullptr) {
      auto techDefautlViaDef
          = getTech()->getLayer(layerNum)->getDefaultViaDef();
      frVia via(techDefautlViaDef);
      odb::Rect layer1Box = via.getLayer1BBox();
      odb::Rect layer2Box = via.getLayer2BBox();
      frLayerNum layer1Num = techDefautlViaDef->getLayer1Num();
      frLayerNum layer2Num = techDefautlViaDef->getLayer2Num();
      bool isLayer1Square = layer1Box.dx() == layer1Box.dy();
      bool isLayer2Square = layer2Box.dx() == layer2Box.dy();
      bool isLayer1EncHorz = layer1Box.dx() > layer1Box.dy();
      bool isLayer2EncHorz = layer2Box.dx() > layer2Box.dy();
      bool isLayer1Horz = (getTech()->getLayer(layer1Num)->getDir()
                           == odb::dbTechLayerDir::HORIZONTAL);
      bool isLayer2Horz = (getTech()->getLayer(layer2Num)->getDir()
                           == odb::dbTechLayerDir::HORIZONTAL);
      bool needViaGen = false;
      if ((!isLayer1Square && (isLayer1EncHorz != isLayer1Horz))
          || (!isLayer2Square && (isLayer2EncHorz != isLayer2Horz))) {
        needViaGen = true;
      }

      // generate new via def if needed
      if (needViaGen) {
        std::string viaDefName
            = getTech()
                  ->getLayer(techDefautlViaDef->getCutLayerNum())
                  ->getName();
        viaDefName += std::string("_FR");
        logger_->warn(DRT,
                      160,
                      "Warning: {} does not have viaDef aligned with layer "
                      "direction, generating new viaDef {}.",
                      getTech()->getLayer(layer1Num)->getName(),
                      viaDefName);
        // routing layer shape
        // rotate if needed
        if (isLayer1EncHorz != isLayer1Horz) {
          layer1Box.init(layer1Box.yMin(),
                         layer1Box.xMin(),
                         layer1Box.yMax(),
                         layer1Box.xMax());
        }
        if (isLayer2EncHorz != isLayer2Horz) {
          layer2Box.init(layer2Box.yMin(),
                         layer2Box.xMin(),
                         layer2Box.yMax(),
                         layer2Box.xMax());
        }

        std::unique_ptr<frShape> uBotFig = std::make_unique<frRect>();
        auto botFig = static_cast<frRect*>(uBotFig.get());
        std::unique_ptr<frShape> uTopFig = std::make_unique<frRect>();
        auto topFig = static_cast<frRect*>(uTopFig.get());

        botFig->setBBox(layer1Box);
        topFig->setBBox(layer2Box);
        botFig->setLayerNum(layer1Num);
        topFig->setLayerNum(layer2Num);

        // cut layer shape
        std::unique_ptr<frShape> uCutFig = std::make_unique<frRect>();
        auto cutFig = static_cast<frRect*>(uCutFig.get());
        odb::Rect cutBox = via.getCutBBox();
        cutFig->setBBox(cutBox);
        cutFig->setLayerNum(techDefautlViaDef->getCutLayerNum());

        // create via
        auto viaDef = std::make_unique<frViaDef>(viaDefName);
        viaDef->addLayer1Fig(std::move(uBotFig));
        viaDef->addLayer2Fig(std::move(uTopFig));
        viaDef->addCutFig(std::move(uCutFig));
        viaDef->setAddedByRouter(true);
        auto vdfPtr = getTech()->addVia(std::move(viaDef));
        if (vdfPtr == nullptr) {
          logger_->error(
              utl::DRT, 336, "Duplicated via definition for {}", viaDefName);
        }
        getTech()->getLayer(layerNum)->setDefaultViaDef(vdfPtr);
      }
    }
  }
}

namespace {
std::pair<frCoord, frCoord> getBloatingDist(frTechObject* tech,
                                            const frVia& via,
                                            bool above)
{
  auto cut_layer = tech->getLayer(via.getViaDef()->getCutLayerNum());
  auto enc_box = above ? via.getLayer2BBox() : via.getLayer1BBox();
  auto cut_box = via.getCutBBox();
  frCoord horz_overhang = 0;
  frCoord vert_overhang = 0;
  horz_overhang = std::min(enc_box.xMax() - cut_box.xMax(),
                           cut_box.xMin() - enc_box.xMin());
  vert_overhang = std::min(enc_box.yMax() - cut_box.yMax(),
                           cut_box.yMin() - enc_box.yMin());
  bool eol_is_horz = enc_box.dx() < enc_box.dy();
  for (auto con : cut_layer->getLef58EnclosureConstraints(
           via.getViaDef()->getCutClassIdx(), 0, above, true)) {
    if (!con->isEolOnly()) {
      break;
    }
    if ((eol_is_horz ? enc_box.dx() : enc_box.dy()) > con->getEolLength()) {
      continue;
    }
    std::pair<frCoord, frCoord> bloats;
    if (eol_is_horz) {
      bloats = {std::max(0, con->getFirstOverhang() - vert_overhang),
                std::max(0, con->getSecondOverhang() - horz_overhang)};
    } else {
      bloats = {std::max(0, con->getSecondOverhang() - vert_overhang),
                std::max(0, con->getFirstOverhang() - horz_overhang)};
    }
    return bloats;
  }
  return std::make_pair(0, 0);
}

}  // namespace

void io::Parser::initSecondaryVias()
{
  for (auto layerNum = getTech()->getBottomLayerNum();
       layerNum <= getTech()->getTopLayerNum();
       ++layerNum) {
    auto layer = getTech()->getLayer(layerNum);
    if (layer->getType() != dbTechLayerType::CUT) {
      continue;
    }
    const auto default_viadef = layer->getDefaultViaDef();
    const bool has_default_viadef = default_viadef != nullptr;
    const bool has_max_spacing_constraints
        = layer->hasLef58MaxSpacingConstraints();
    if (!has_default_viadef || !has_max_spacing_constraints) {
      continue;
    }
    const auto& viadefs = layer->getViaDefs();
    if (!viadefs.empty()) {
      std::map<int, std::map<viaRawPriorityTuple, const frViaDef*>>
          cuts_to_viadefs;
      for (auto& viadef : viadefs) {
        int cut_num = int(viadef->getCutFigs().size());
        viaRawPriorityTuple priority;
        getViaRawPriority(viadef, priority);
        cuts_to_viadefs[cut_num][priority] = viadef;
      }
      for (const auto& [cuts, viadefs] : cuts_to_viadefs) {
        for (const auto& [priority, viadef] : viadefs) {
          if (viadef->getCutClassIdx() == default_viadef->getCutClassIdx()) {
            continue;
          }
          frVia secondary_via(viadef);
          auto layer1_bloats = getBloatingDist(getTech(), secondary_via, false);
          auto layer2_bloats = getBloatingDist(getTech(), secondary_via, true);
          int dx = secondary_via.getCutBBox().xCenter();
          int dy = secondary_via.getCutBBox().yCenter();
          if (layer1_bloats != std::pair<int, int>(0, 0)
              || layer2_bloats != std::pair<int, int>(0, 0) || dx != 0
              || dy != 0) {
            std::string viadef_name = viadef->getName() + "_FR";
            std::unique_ptr<frShape> u_botfig = std::make_unique<frRect>();
            auto botfig = static_cast<frRect*>(u_botfig.get());
            std::unique_ptr<frShape> u_topfig = std::make_unique<frRect>();
            auto topfig = static_cast<frRect*>(u_topfig.get());
            odb::Rect layer1_box = secondary_via.getLayer1BBox();
            odb::Rect layer2_box = secondary_via.getLayer2BBox();
            layer1_box = layer1_box.bloat(layer1_bloats.first,
                                          odb::Orientation2D::Vertical);
            layer1_box = layer1_box.bloat(layer1_bloats.second,
                                          odb::Orientation2D::Horizontal);
            layer2_box = layer2_box.bloat(layer2_bloats.first,
                                          odb::Orientation2D::Vertical);
            layer2_box = layer2_box.bloat(layer2_bloats.second,
                                          odb::Orientation2D::Horizontal);
            layer1_box.moveDelta(-dx, -dy);
            layer2_box.moveDelta(-dx, -dy);
            frLayerNum layer1Num = viadef->getLayer1Num();
            frLayerNum layer2Num = viadef->getLayer2Num();
            botfig->setBBox(layer1_box);
            topfig->setBBox(layer2_box);
            botfig->setLayerNum(layer1Num);
            topfig->setLayerNum(layer2Num);
            // cut layer shape
            std::unique_ptr<frShape> u_cutfig = std::make_unique<frRect>();
            auto cutfig = static_cast<frRect*>(u_cutfig.get());
            odb::Rect cut_box = secondary_via.getCutBBox();
            cut_box.moveDelta(-dx, -dy);
            cutfig->setBBox(cut_box);
            cutfig->setLayerNum(viadef->getCutLayerNum());

            // create via
            auto new_viadef = std::make_unique<frViaDef>(viadef_name);
            new_viadef->addLayer1Fig(std::move(u_botfig));
            new_viadef->addLayer2Fig(std::move(u_topfig));
            new_viadef->addCutFig(std::move(u_cutfig));
            new_viadef->setAddedByRouter(true);
            auto vdf_ptr = getTech()->addVia(std::move(new_viadef));
            if (vdf_ptr != nullptr) {
              layer->addSecondaryViaDef(vdf_ptr);
            }
          } else {
            layer->addSecondaryViaDef(viadef);
          }
        }
      }
    }
  }
}

// initialize secondLayerNum for rules that apply, reset the samenet rule if
// corresponding diffnet rule does not exist
void io::Parser::initConstraintLayerIdx()
{
  for (auto layerNum = getTech()->getBottomLayerNum();
       layerNum <= getTech()->getTopLayerNum();
       ++layerNum) {
    auto layer = getTech()->getLayer(layerNum);
    // non-LEF58
    auto& interLayerCutSpacingConstraints
        = layer->getInterLayerCutSpacingConstraintRef(false);
    // diff-net
    if (interLayerCutSpacingConstraints.empty()) {
      interLayerCutSpacingConstraints.resize(getTech()->getTopLayerNum() + 1,
                                             nullptr);
    }
    for (auto& [secondLayerName, con] :
         layer->getInterLayerCutSpacingConstraintMap(false)) {
      auto secondLayer = getTech()->getLayer(secondLayerName);
      if (secondLayer == nullptr) {
        logger_->warn(
            DRT, 235, "Second layer {} does not exist.", secondLayerName);
        continue;
      }
      auto secondLayerNum = getTech()->getLayer(secondLayerName)->getLayerNum();
      con->setSecondLayerNum(secondLayerNum);
      logger_->info(DRT,
                    236,
                    "Updating diff-net cut spacing rule between {} and {}.",
                    getTech()->getLayer(layerNum)->getName(),
                    getTech()->getLayer(secondLayerNum)->getName());
      interLayerCutSpacingConstraints[secondLayerNum] = con;
    }
    // same-net
    auto& interLayerCutSpacingSamenetConstraints
        = layer->getInterLayerCutSpacingConstraintRef(true);
    if (interLayerCutSpacingSamenetConstraints.empty()) {
      interLayerCutSpacingSamenetConstraints.resize(
          getTech()->getTopLayerNum() + 1, nullptr);
    }
    for (auto& [secondLayerName, con] :
         layer->getInterLayerCutSpacingConstraintMap(true)) {
      auto secondLayer = getTech()->getLayer(secondLayerName);
      if (secondLayer == nullptr) {
        logger_->warn(
            DRT, 237, "Second layer {} does not exist.", secondLayerName);
        continue;
      }
      auto secondLayerNum = getTech()->getLayer(secondLayerName)->getLayerNum();
      con->setSecondLayerNum(secondLayerNum);
      logger_->info(DRT,
                    238,
                    "Updating same-net cut spacing rule between {} and {}.",
                    getTech()->getLayer(layerNum)->getName(),
                    getTech()->getLayer(secondLayerNum)->getName());
      interLayerCutSpacingSamenetConstraints[secondLayerNum] = con;
    }
    // reset same-net if diff-net does not exist
    for (int i = 0; i < (int) interLayerCutSpacingConstraints.size(); i++) {
      if (interLayerCutSpacingConstraints[i] == nullptr) {
        // std::cout << i << std::endl << std::flush;
        interLayerCutSpacingSamenetConstraints[i] = nullptr;
      } else {
        interLayerCutSpacingConstraints[i]->setSameNetConstraint(
            interLayerCutSpacingSamenetConstraints[i]);
      }
    }
    // LEF58
    // diff-net
    for (auto& con : layer->getLef58CutSpacingConstraints(false)) {
      if (con->hasSecondLayer()) {
        frLayer* layer
            = getDesign()->getTech()->getLayer(con->getSecondLayerName());
        if (layer) {
          frLayerNum secondLayerNum = layer->getLayerNum();
          con->setSecondLayerNum(secondLayerNum);
        } else {
          logger_->warn(DRT,
                        244,
                        "Second layer {} does not exist.",
                        con->getSecondLayerName());
        }
      }
    }
    // same-net
    for (auto& con : layer->getLef58CutSpacingConstraints(true)) {
      if (con->hasSecondLayer()) {
        frLayer* layer
            = getDesign()->getTech()->getLayer(con->getSecondLayerName());
        if (layer) {
          frLayerNum secondLayerNum = layer->getLayerNum();
          con->setSecondLayerNum(secondLayerNum);
        } else {
          logger_->warn(DRT,
                        251,
                        "Second layer {} does not exist.",
                        con->getSecondLayerName());
        }
      }
    }
  }
}

// initialize cut layer width for cut OBS DRC check if not specified in LEF
void io::Parser::initCutLayerWidth()
{
  for (auto layerNum = getTech()->getBottomLayerNum();
       layerNum <= getTech()->getTopLayerNum();
       ++layerNum) {
    if (getTech()->getLayer(layerNum)->getType() != dbTechLayerType::CUT) {
      continue;
    }
    auto layer = getTech()->getLayer(layerNum);
    // update cut layer width is not specified in LEF
    if (layer->getWidth() == 0) {
      // first check default via size, if it is square, use that size
      auto viaDef = layer->getDefaultViaDef();
      if (viaDef) {
        auto cutFig = viaDef->getCutFigs()[0].get();
        if (cutFig->typeId() != frcRect) {
          logger_->error(DRT, 239, "Non-rectangular shape in via definition.");
        }
        auto cutRect = static_cast<frRect*>(cutFig);
        auto viaWidth = cutRect->width();
        layer->setWidth(viaWidth);
      } else {
        if (layerNum >= router_cfg_->BOTTOM_ROUTING_LAYER
            && layerNum <= router_cfg_->TOP_ROUTING_LAYER) {
          logger_->error(DRT,
                         242,
                         "CUT layer {} does not have default via.",
                         layer->getName());
        }
      }
    } else {
      auto viaDef = layer->getDefaultViaDef();
      if (viaDef) {
        auto cutFig = viaDef->getCutFigs()[0].get();
        if (cutFig->typeId() != frcRect) {
          logger_->error(DRT, 243, "Non-rectangular shape in via definition.");
        }
      }
    }
  }
}

void io::Parser::getViaRawPriority(const frViaDef* viaDef,
                                   viaRawPriorityTuple& priority)
{
  bool isNotDefaultVia = !viaDef->getDefault();
  bool isNotUpperAlign = false;
  bool isNotLowerAlign = false;
  using PolygonSet = std::vector<boost::polygon::polygon_90_data<int>>;
  PolygonSet viaLayerPS1;

  using boost::polygon::operators::operator+=;
  for (auto& fig : viaDef->getLayer1Figs()) {
    odb::Rect bbox = fig->getBBox();
    Rectangle bboxRect(bbox.xMin(), bbox.yMin(), bbox.xMax(), bbox.yMax());
    viaLayerPS1 += bboxRect;
  }
  Rectangle layer1Rect;
  extents(layer1Rect, viaLayerPS1);
  bool isLayer1Horz
      = (xh(layer1Rect) - xl(layer1Rect)) > (yh(layer1Rect) - yl(layer1Rect));
  frCoord layer1Width = std::min((xh(layer1Rect) - xl(layer1Rect)),
                                 (yh(layer1Rect) - yl(layer1Rect)));
  isNotLowerAlign
      = (isLayer1Horz
         && (getTech()->getLayer(viaDef->getLayer1Num())->getDir()
             == odb::dbTechLayerDir::VERTICAL))
        || (!isLayer1Horz
            && (getTech()->getLayer(viaDef->getLayer1Num())->getDir()
                == odb::dbTechLayerDir::HORIZONTAL));

  PolygonSet viaLayerPS2;
  for (auto& fig : viaDef->getLayer2Figs()) {
    odb::Rect bbox = fig->getBBox();
    Rectangle bboxRect(bbox.xMin(), bbox.yMin(), bbox.xMax(), bbox.yMax());
    viaLayerPS2 += bboxRect;
  }
  Rectangle layer2Rect;
  extents(layer2Rect, viaLayerPS2);
  bool isLayer2Horz
      = (xh(layer2Rect) - xl(layer2Rect)) > (yh(layer2Rect) - yl(layer2Rect));
  frCoord layer2Width = std::min((xh(layer2Rect) - xl(layer2Rect)),
                                 (yh(layer2Rect) - yl(layer2Rect)));
  isNotUpperAlign
      = (isLayer2Horz
         && (getTech()->getLayer(viaDef->getLayer2Num())->getDir()
             == odb::dbTechLayerDir::VERTICAL))
        || (!isLayer2Horz
            && (getTech()->getLayer(viaDef->getLayer2Num())->getDir()
                == odb::dbTechLayerDir::HORIZONTAL));

  frCoord layer1Area = area(viaLayerPS1);
  frCoord layer2Area = area(viaLayerPS2);

  frCoord cutArea = 0;
  for (auto& fig : viaDef->getCutFigs()) {
    cutArea += fig->getBBox().area();
  }

  priority = std::make_tuple(isNotDefaultVia,
                             layer1Width,
                             layer2Width,
                             isNotUpperAlign,
                             cutArea,
                             layer2Area,
                             layer1Area,
                             isNotLowerAlign,
                             viaDef->getName());

  debugPrint(logger_,
             DRT,
             "via_selection",
             1,
             "via {} !default={} w1={} w2={} !align2={} area2={} area1={} "
             "!align1={}",
             viaDef->getName(),
             isNotDefaultVia,
             layer1Width,
             layer2Width,
             isNotUpperAlign,
             layer2Area,
             layer1Area,
             isNotLowerAlign);
}

// 13M_3Mx_2Cx_4Kx_2Hx_2Gx_LB
void io::Parser::initDefaultVias_GF14(const std::string& node)
{
  for (int layerNum = 1; layerNum < (int) getTech()->getLayers().size();
       layerNum += 2) {
    for (auto& uViaDef : getTech()->getVias()) {
      auto viaDef = uViaDef.get();
      if (viaDef->getCutLayerNum() == layerNum
          && node == "GF14_13M_3Mx_2Cx_4Kx_2Hx_2Gx_LB") {
        switch (layerNum) {
          case 3:  // VIA1
            if (viaDef->getName() == "V1_0_15_0_25_VH_Vx"
                || viaDef->getName() == "V1_VH_15_0_0_25_Vx") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 5:  // VIA2
            if (viaDef->getName() == "V2_0_25_0_25_HV_Vx"
                || viaDef->getName() == "V2_HV_0_25_25_0_Vx") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 7:  // VIA3
            if (viaDef->getName() == "J3_0_25_4_40_VH_Jy"
                || viaDef->getName() == "J3_VH_25_0_4_40_Jy") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 9:  // VIA4
            if (viaDef->getName() == "A4_0_50_0_50_HV_Ax"
                || viaDef->getName() == "A4_HV_0_50_50_0_Ax") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 11:  // VIA5
            if (viaDef->getName() == "CK_23_28_0_26_VH_CK"
                || viaDef->getName() == "CK_VH_28_23_0_26_CK") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 13:  // VIA6
            if (viaDef->getName() == "U1_0_26_0_26_HV_Ux"
                || viaDef->getName() == "U1_HV_0_26_26_0_Ux") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 15:  // VIA7
            if (viaDef->getName() == "U2_0_26_0_26_VH_Ux"
                || viaDef->getName() == "U2_VH_26_0_0_26_Ux") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 17:  // VIA8
            if (viaDef->getName() == "U3_0_26_0_26_HV_Ux"
                || viaDef->getName() == "U3_HV_0_26_26_0_Ux") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 19:  // VIA9
            if (viaDef->getName() == "KH_18_45_0_45_VH_KH"
                || viaDef->getName() == "KH_VH_45_18_0_45_KH") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 21:  // VIA10
            if (viaDef->getName() == "N1_0_45_0_45_HV_Nx"
                || viaDef->getName() == "N1_HV_0_45_45_0_Nx") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 23:  // VIA11
            if (viaDef->getName() == "HG_18_72_18_72_VH_HG"
                || viaDef->getName() == "HG_VH_72_18_18_72_HG") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 25:  // VIA12
            if (viaDef->getName() == "T1_18_72_18_72_HV_Tx"
                || viaDef->getName() == "T1_HV_18_72_72_18_Tx") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          case 27:  // VIA13
            if (viaDef->getName() == "VV_450_450_450_450_XX_VV"
                || viaDef->getName() == "VV_XX_450_450_450_450_VV") {
              getTech()->getLayer(layerNum)->setDefaultViaDef(viaDef);
            }
            break;
          default:;
        }
      }
    }
  }
}

void io::Parser::convertLef58MinCutConstraints()
{
  auto bottomLayerNum = getTech()->getBottomLayerNum();
  auto topLayerNum = getTech()->getTopLayerNum();
  for (auto lNum = bottomLayerNum; lNum <= topLayerNum; lNum++) {
    frLayer* layer = getTech()->getLayer(lNum);
    if (layer->getType() != dbTechLayerType::ROUTING) {
      continue;
    }
    if (!layer->hasLef58Minimumcut()) {
      continue;
    }
    for (auto con : layer->getLef58MinimumcutConstraints()) {
      auto dbRule = con->getODBRule();
      int num_cuts = dbRule->getNumCuts();
      if (dbRule->isPerCutClass()) {
        const frViaDef* viaDefBelow = nullptr;
        if (lNum > bottomLayerNum) {
          viaDefBelow = getTech()->getLayer(lNum - 1)->getDefaultViaDef();
        }
        const frViaDef* viaDefAbove = nullptr;
        if (lNum < topLayerNum) {
          viaDefAbove = getTech()->getLayer(lNum + 1)->getDefaultViaDef();
        }
        bool found = false;
        for (const auto& [cutclass, numcuts] : dbRule->getCutClassCutsMap()) {
          if (viaDefBelow && !dbRule->isFromAbove()
              && viaDefBelow->getCutClass()->getName() == cutclass) {
            found = true;
            num_cuts = numcuts;
            break;
          }
          if (viaDefAbove && !dbRule->isFromBelow()
              && viaDefAbove->getCutClass()->getName() == cutclass) {
            found = true;
            num_cuts = numcuts;
            break;
          }
        }
        if (!found) {
          continue;
        }
      }
      // Every via has at least one cut, so a single-cut rule can't be violated.
      if (num_cuts <= 1) {
        continue;
      }

      std::unique_ptr<frConstraint> uCon
          = std::make_unique<frMinimumcutConstraint>();
      auto rptr = static_cast<frMinimumcutConstraint*>(uCon.get());
      rptr->setNumCuts(num_cuts);
      if (dbRule->isLengthValid()) {
        rptr->setLength(dbRule->getLength(), dbRule->getLengthWithinDist());
      }
      rptr->setWidth(dbRule->getWidth());
      if (dbRule->isWithinCutDistValid()) {
        rptr->setWithin(dbRule->getWithinCutDist());
      }
      if (dbRule->isFromAbove()) {
        rptr->setConnection(frMinimumcutConnectionEnum::FROMABOVE);
      }
      if (dbRule->isFromBelow()) {
        rptr->setConnection(frMinimumcutConnectionEnum::FROMBELOW);
      }
      getTech()->addUConstraint(std::move(uCon));
      layer->addMinimumcutConstraint(rptr);
    }
  }
}

inline void getTrackLocs(bool isHorzTracks,
                         frLayer* layer,
                         frBlock* block,
                         frCoord low,
                         frCoord high,
                         std::set<frCoord>& trackLocs)
{
  for (auto& tp : block->getTrackPatterns(layer->getLayerNum())) {
    if (tp->isHorizontal() != isHorzTracks) {
      int trackNum = (low - tp->getStartCoord()) / (int) tp->getTrackSpacing();
      trackNum = std::max(trackNum, 0);
      if (trackNum * (int) tp->getTrackSpacing() + tp->getStartCoord() < low) {
        ++trackNum;
      }
      for (; trackNum < (int) tp->getNumTracks()
             && trackNum * (int) tp->getTrackSpacing() + tp->getStartCoord()
                    <= high;
           ++trackNum) {
        frCoord trackLoc
            = trackNum * tp->getTrackSpacing() + tp->getStartCoord();
        trackLocs.insert(trackLoc);
      }
    }
  }
}

void io::Parser::checkFig(frPinFig* uFig,
                          const frString& term_name,
                          const odb::dbTransform& xform,
                          bool& foundTracks,
                          bool& foundCenterTracks,
                          bool& hasPolys)
{
  int grid = getTech()->getManufacturingGrid();
  if (uFig->typeId() == frcRect) {
    frRect* shape = static_cast<frRect*>(uFig);
    odb::Rect box = shape->getBBox();
    xform.apply(box);
    if (box.xMin() % grid || box.yMin() % grid || box.xMax() % grid
        || box.yMax() % grid) {
      logger_->error(DRT,
                     416,
                     "Term {} contains offgrid pin shape. Pin shape {} is "
                     "not a multiple of the manufacturing grid {}.",
                     term_name,
                     box,
                     grid);
    }
    if (foundTracks && foundCenterTracks) {
      return;
    }
    auto layer = getTech()->getLayer(shape->getLayerNum());
    std::set<int> horzTracks, vertTracks;
    getTrackLocs(true, layer, getBlock(), box.yMin(), box.yMax(), horzTracks);
    getTrackLocs(false, layer, getBlock(), box.xMin(), box.xMax(), vertTracks);
    bool allowWrongWayRouting
        = (router_cfg_->USENONPREFTRACKS && !layer->isUnidirectional());
    if (allowWrongWayRouting) {
      foundTracks |= (!horzTracks.empty() || !vertTracks.empty());
      foundCenterTracks
          |= horzTracks.find(box.yCenter()) != horzTracks.end()
             || vertTracks.find(box.xCenter()) != vertTracks.end();
    } else {
      if (layer->getDir() == odb::dbTechLayerDir::HORIZONTAL) {
        foundTracks |= !horzTracks.empty();
        foundCenterTracks |= horzTracks.find(box.yCenter()) != horzTracks.end();
      } else {
        foundTracks |= !vertTracks.empty();
        foundCenterTracks |= vertTracks.find(box.xCenter()) != vertTracks.end();
      }
    }
    if (foundTracks && box.minDXDY() > layer->getMinWidth()) {
      foundCenterTracks = true;
    }
  } else if (uFig->typeId() == frcPolygon) {
    hasPolys = true;
    auto polygon = static_cast<frPolygon*>(uFig);
    std::vector<gtl::point_data<frCoord>> points;
    for (odb::Point pt : polygon->getPoints()) {
      xform.apply(pt);
      points.emplace_back(pt.x(), pt.y());
      if (pt.getX() % grid || pt.getY() % grid) {
        logger_->error(DRT,
                       417,
                       "Term {} contains offgrid pin shape. Polygon point "
                       "{} is not a multiple of the manufacturing grid {}.",
                       term_name,
                       pt,
                       grid);
      }
    }
    if (foundTracks) {
      return;
    }
    auto layer = getTech()->getLayer(polygon->getLayerNum());
    std::vector<gtl::rectangle_data<frCoord>> rects;
    gtl::polygon_90_data<frCoord> poly;
    poly.set(points.begin(), points.end());
    gtl::get_max_rectangles(rects, poly);
    for (const auto& rect : rects) {
      std::set<int> horzTracks, vertTracks;
      getTrackLocs(
          true, layer, getBlock(), gtl::yl(rect), gtl::yh(rect), horzTracks);
      getTrackLocs(
          false, layer, getBlock(), gtl::xl(rect), gtl::xh(rect), vertTracks);
      bool allowWrongWayRouting
          = (router_cfg_->USENONPREFTRACKS && !layer->isUnidirectional());
      if (allowWrongWayRouting) {
        foundTracks |= (!horzTracks.empty() || !vertTracks.empty());
      } else {
        if (layer->getDir() == odb::dbTechLayerDir::HORIZONTAL) {
          foundTracks |= !horzTracks.empty();
        } else {
          foundTracks |= !vertTracks.empty();
        }
      }
    }
  }
}

void io::Parser::checkPins()
{
  bool foundTracks = false;
  bool foundCenterTracks = false;
  bool hasPolys = false;
  // Check BTerms on grid
  for (const auto& bTerm : getBlock()->getTerms()) {
    if (!bTerm->hasNet() || bTerm->getNet()->isSpecial()) {
      continue;
    }
    foundTracks = false;
    foundCenterTracks = false;
    hasPolys = false;
    for (auto& pin : bTerm->getPins()) {
      for (auto& uFig : pin->getFigs()) {
        checkFig(uFig.get(),
                 bTerm->getName(),
                 odb::dbTransform(),
                 foundTracks,
                 foundCenterTracks,
                 hasPolys);
      }
    }
    if (!foundTracks) {
      logger_->warn(
          DRT, 421, "Term {} has no pins on routing grid", bTerm->getName());
    } else if (!foundCenterTracks && !hasPolys) {
      logger_->warn(DRT,
                    422,
                    "No routing tracks pass through the center of Term {}.",
                    bTerm->getName());
    }
  }

  for (const auto& inst : getBlock()->getInsts()) {
    if (!inst->getMaster()->getMasterType().isBlock()) {
      continue;
    }
    odb::dbTransform xform = inst->getDBTransform();
    for (auto& iTerm : inst->getInstTerms()) {
      if (!iTerm->hasNet() || iTerm->getNet()->isSpecial()) {
        continue;
      }
      foundTracks = false;
      foundCenterTracks = false;
      hasPolys = false;
      auto uTerm = iTerm->getTerm();
      for (auto& pin : uTerm->getPins()) {
        for (auto& uFig : pin->getFigs()) {
          checkFig(uFig.get(),
                   uTerm->getName(),
                   xform,
                   foundTracks,
                   foundCenterTracks,
                   hasPolys);
          if ((foundTracks && foundCenterTracks && uFig->typeId() == frcRect)
              || (foundTracks && uFig->typeId() == frcPolygon)) {
            continue;
          }
        }
      }
      if (!foundTracks) {
        logger_->warn(
            DRT, 418, "Term {} has no pins on routing grid", iTerm->getName());
      } else if (!foundCenterTracks && !hasPolys) {
        logger_->warn(DRT,
                      419,
                      "No routing tracks pass through the center of Term {}",
                      iTerm->getName());
      }
    }
  }
}

namespace {

// Keeps the largest distance seen and the name of the rule that set it.
struct Reach
{
  frCoord dist = 0;
  const char* rule = "none";
  void add(const frCoord d, const char* r)
  {
    if (d > dist) {
      dist = d;
      rule = r;
    }
  }
};

frCoord nonNeg(const frCoord v)
{
  return std::max(v, 0);
}

// The largest spacing in the layer's spacing rule, whatever the widths.
frCoord maxSpacing(frLayer* layer)
{
  frConstraint* con = layer->getMinSpacing();
  if (con == nullptr) {
    return 0;
  }
  switch (con->typeId()) {
    case frConstraintTypeEnum::frcSpacingConstraint:
      return static_cast<frSpacingConstraint*>(con)->getMinSpacing();
    case frConstraintTypeEnum::frcSpacingTablePrlConstraint: {
      frCoord spc = 0;
      auto tbl = static_cast<frSpacingTablePrlConstraint*>(con)->getLookupTbl();
      for (const auto& row : tbl.getValues()) {
        for (const frCoord v : row) {
          spc = std::max(spc, v);
        }
      }
      return spc;
    }
    case frConstraintTypeEnum::frcSpacingTableTwConstraint:
      return static_cast<frSpacingTableTwConstraint*>(con)->findMax();
    default:
      return 0;
  }
}

// The distance at which the metal rules of the layer, other than its spacing
// table, can relate two shapes. Where a check depends on a third shape, the
// distances along the chain are added.
Reach metalRuleReach(frLayer* layer)
{
  Reach reach;
  for (const auto con : layer->getSpacingRangeConstraints()) {
    reach.add(con->getMinSpacing(), "spacing range");
  }
  for (const auto con : layer->getEolSpacing()) {
    const frCoord out = con->getMinSpacing() + nonNeg(con->getParWithin());
    const frCoord side
        = con->getEolWithin() + con->getEolWidth() + nonNeg(con->getParSpace());
    reach.add(std::max(out, side), "end of line");
  }
  for (const auto con : layer->getLef58SpacingEndOfLineConstraints()) {
    frCoord space = con->getEolSpace();
    if (con->hasWrongDirSpacing()) {
      space = std::max(space, con->getWrongDirSpace());
    }
    frCoord within = 0;
    frCoord par_space = 0;
    frCoord behind = 0;
    if (con->hasWithinConstraint()) {
      const auto within_con = con->getWithinConstraint();
      within = std::max(within_con->getEolWithin(),
                        within_con->getWrongDirWithin());
      space = std::max(space, within_con->getEndPrlSpacing());
      if (within_con->hasEndToEndConstraint()) {
        const auto ete = within_con->getEndToEndConstraint();
        space = std::max(space, ete->getEndToEndSpace());
        if (ete->hasExtension()) {
          within = std::max(within, 2 * ete->getExtension());
        }
      }
      if (within_con->hasParallelEdgeConstraint()) {
        const auto par = within_con->getParallelEdgeConstraint();
        par_space = nonNeg(par->getParSpace());
        behind = nonNeg(par->getParWithin());
      }
      if (within_con->hasEncloseCutConstraint()) {
        const auto enc = within_con->getEncloseCutConstraint();
        behind = std::max(
            behind, enc->getEncloseDist() + nonNeg(enc->getCutToMetalSpace()));
      }
    }
    const frCoord out = space + behind;
    const frCoord side = within + con->getEolWidth() + par_space;
    reach.add(std::max(out, side), "LEF58 end of line");
  }
  for (const auto con : layer->getLef58SpacingWrongDirConstraints()) {
    reach.add(con->getODBRule()->getWrongdirSpace(), "wrong direction");
  }
  for (const auto con : layer->getLef58CornerSpacingConstraints()) {
    reach.add(con->findMax(), "corner spacing");
  }
  for (const auto con : layer->getLef58EolKeepOutConstraints()) {
    reach.add(
        std::max(
            {con->getForwardExt(), con->getBackwardExt(), con->getSideExt()}),
        "end of line keep out");
  }
  for (const auto con : layer->getLef58EolExtConstraints()) {
    reach.add(con->getMinSpacing() + 2 * con->getExtensionTable().findMax(),
              "end of line extension");
  }
  if (const auto con = layer->getWidthTblOrthCon()) {
    reach.add(std::max(con->getHorzSpc(), con->getVertSpc()),
              "width table orthogonal");
  }
  for (const auto con : layer->getTwoWiresForbiddenSpacingConstraints()) {
    reach.add(con->getODBRule()->getMaxSpacing(), "two wires forbidden");
  }
  // The rule checks a wire against one up to the maximum spacing away, and
  // needs a wire within the two-edges distance beyond the far side of it.
  for (const auto con : layer->getForbiddenSpacingConstraints()) {
    reach.add(con->getMaxSpc() + con->getODBRule()->getWidth()
                  + con->getTwoEdgesWithin(),
              "forbidden spacing");
  }
  if (layer->hasSpacingTableInfluence()) {
    // A wide wire's influence reaches "within" across to the orthogonal wires,
    // which then need "spacing" between them.
    for (const auto& [within, spacing] :
         layer->getSpacingTableInfluence()->getLookupTbl().getValues()) {
      reach.add(std::max(within, spacing), "spacing table influence");
    }
  }
  for (const auto con : layer->getMinimumcutConstraints()) {
    if (con->hasLength()) {
      reach.add(con->getDistance(), "minimum cut");
    }
  }
  return reach;
}

// The largest value in a cut spacing table.
frCoord maxCutTableSpacing(const frLef58CutSpacingTableConstraint* con)
{
  if (con == nullptr) {
    return 0;
  }
  const auto rule = con->getODBRule();
  const auto [first, second] = con->getDefaultSpacing();
  frCoord spc = std::max({first, second, rule->getDefault()});
  std::vector<std::vector<std::pair<int, int>>> table;
  std::map<std::string, uint32_t> rows;
  std::map<std::string, uint32_t> cols;
  rule->getSpacingTable(table, rows, cols);
  for (const auto& row : table) {
    for (const auto& [a, b] : row) {
      spc = std::max({spc, a, b});
    }
  }
  // The table's classes may carry a side suffix, as in "VA/SIDE".
  for (const auto* names : {&rows, &cols}) {
    for (const auto& [name, idx] : *names) {
      spc = std::max(
          spc, rule->getExactAlignedSpacing(name.substr(0, name.find('/'))));
    }
  }
  return spc;
}

// The distance at which the cut rules of the layer can relate two cuts. A
// rule that counts the cuts near the second cut adds that cut's size and the
// counting distance.
Reach cutRuleReach(frLayer* layer, const frCoord cut_size)
{
  Reach reach;
  for (const bool same_net : {false, true}) {
    for (const auto con : layer->getCutSpacing(same_net)) {
      const frCoord within
          = con->isAdjacentCuts() ? nonNeg(con->getCutWithin()) : 0;
      reach.add(std::max(con->getCutSpacing(), within)
                    + (within > 0 ? cut_size + within : 0),
                "cut spacing");
    }
    for (const auto con : layer->getLef58CutSpacingConstraints(same_net)) {
      const frCoord within = (con->hasAdjacentCuts() || con->hasTwoCuts())
                                 ? nonNeg(con->getCutWithin())
                                 : 0;
      reach.add(std::max(con->getCutSpacing(), within)
                    + (within > 0 ? cut_size + within : 0),
                "LEF58 cut spacing");
    }
    // Spacing to the cuts of another cut layer.
    for (const auto con : layer->getInterLayerCutSpacingConstraint(same_net)) {
      if (con != nullptr) {
        reach.add(con->getCutSpacing(), "inter-layer cut spacing");
      }
    }
  }
  for (const auto con : {
           layer->getLef58SameNetCutSpcTblConstraint(),
           layer->getLef58SameMetalCutSpcTblConstraint(),
           layer->getLef58DiffNetCutSpcTblConstraint(),
           layer->getLef58SameNetInterCutSpcTblConstraint(),
           layer->getLef58SameMetalInterCutSpcTblConstraint(),
           layer->getLef58DefaultInterCutSpcTblConstraint(),
       }) {
    reach.add(maxCutTableSpacing(con), "cut spacing table");
  }
  for (const auto con : layer->getKeepOutZoneConstraints()) {
    const auto rule = con->getODBRule();
    reach.add(std::max({
                  rule->getSideExtension(),
                  rule->getForwardExtension(),
                  rule->getEndSideExtension(),
                  rule->getEndForwardExtension(),
                  rule->getSideSideExtension(),
                  rule->getSideForwardExtension(),
              }),
              "keep out zone");
  }
  if (const auto con = layer->getOrthSpacingTableConstraint()) {
    for (const auto& [within, spacing] : con->getSpacingTable()) {
      reach.add(within + cut_size + spacing, "orthogonal spacing table");
    }
  }
  return reach;
}

// The via definitions the router can place or find in place: the default and
// secondary vias of each cut layer, the vias of the non-default rules, every
// via that pin access chose for an access point, and every via already on a
// regular net. Special net vias are fixed, so they are left out.
std::set<const frViaDef*> routedViaDefs(frTechObject* tech,
                                        const frDesign* design)
{
  std::set<const frViaDef*> via_defs;
  for (const auto& layer : tech->getLayers()) {
    if (layer->getDefaultViaDef() != nullptr) {
      via_defs.insert(layer->getDefaultViaDef());
    }
    const auto& secondary = layer->getSecondaryViaDefs();
    via_defs.insert(secondary.begin(), secondary.end());
  }
  const int num_z = tech->getLayers().size() / 2 + 1;
  for (const auto& ndr : tech->getNondefaultRules()) {
    for (int z = 0; z < num_z; z++) {
      if (const frViaDef* via_def = ndr->getPrefVia(z)) {
        via_defs.insert(via_def);
      }
    }
  }
  const auto add_pin = [&via_defs](const frPin* pin) {
    for (int i = 0; i < pin->getNumPinAccess(); i++) {
      for (const auto& ap : pin->getPinAccess(i)->getAccessPoints()) {
        for (const auto& cut_via_defs : ap->getAllViaDefs()) {
          via_defs.insert(cut_via_defs.begin(), cut_via_defs.end());
        }
      }
    }
  };
  for (const auto& master : design->getMasters()) {
    for (const auto& term : master->getTerms()) {
      for (const auto& pin : term->getPins()) {
        add_pin(pin.get());
      }
    }
  }
  for (const auto& term : design->getTopBlock()->getTerms()) {
    for (const auto& pin : term->getPins()) {
      add_pin(pin.get());
    }
  }
  for (const auto& net : design->getTopBlock()->getNets()) {
    for (const auto& via : net->getVias()) {
      via_defs.insert(via->getViaDef());
    }
  }
  return via_defs;
}

// For each layer, the farthest that a shape of these vias reaches from the
// via origin.
std::vector<frCoord> viaOverhangs(const std::set<const frViaDef*>& via_defs,
                                  const int num_layers)
{
  std::vector<frCoord> overhang(num_layers, 0);
  const auto add = [&overhang](const frLayerNum layer_num, const auto& figs) {
    for (const auto& fig : figs) {
      const odb::Rect box = fig->getBBox();
      overhang[layer_num] = std::max({
          overhang[layer_num],
          -box.xMin(),
          box.xMax(),
          -box.yMin(),
          box.yMax(),
      });
    }
  };
  for (const frViaDef* via_def : via_defs) {
    add(via_def->getLayer1Num(), via_def->getLayer1Figs());
    add(via_def->getCutLayerNum(), via_def->getCutFigs());
    add(via_def->getLayer2Num(), via_def->getLayer2Figs());
  }
  return overhang;
}

// The length of the longest shape of the layer's minimum width that the
// minimum area rules can flag. A checker patch extends a shape by up to this
// much, and a shape this short must fit in one worker's DRC box to be checked.
frCoord minAreaLength(frLayer* layer)
{
  int64_t min_area = 0;
  if (const auto con = layer->getAreaConstraint()) {
    min_area = con->getMinArea();
  }
  for (const auto con : layer->getLef58AreaConstraints()) {
    min_area = std::max(min_area, con->getODBRule()->getArea());
  }
  for (const auto con : layer->getLef58AreaConstraintsRectWidth()) {
    min_area = std::max(min_area, con->getODBRule()->getArea());
  }
  const int64_t min_width = std::max<frCoord>(layer->getMinWidth(), 1);
  return static_cast<frCoord>((min_area + min_width - 1) / min_width);
}

// Ensures that each layer is loaded as far out as the rules of the layers next
// to it reach into it. A cut spacing rule can name the cut layer below or
// above; end-of-line and minimum cut rules look at the cuts below and above a
// wire; aligned cut spacing looks at the metal above a cut.
void addNeighborReach(frTechObject* tech, std::vector<int>& ext_dist)
{
  const std::vector<int> own_ext_dist = ext_dist;
  const int num_layers = ext_dist.size();
  for (const auto& layer : tech->getLayers()) {
    const auto type = layer->getType();
    if (type != dbTechLayerType::ROUTING && type != dbTechLayerType::CUT) {
      continue;
    }
    const frLayerNum lnum = layer->getLayerNum();
    for (const frLayerNum other : {lnum - 2, lnum - 1, lnum + 1, lnum + 2}) {
      if (other < 0 || other >= num_layers) {
        continue;
      }
      const auto other_type = tech->getLayer(other)->getType();
      const bool adjacent = other == lnum - 1 || other == lnum + 1;
      if ((adjacent
           && (other_type == dbTechLayerType::ROUTING
               || other_type == dbTechLayerType::CUT))
          || (type == dbTechLayerType::CUT
              && other_type == dbTechLayerType::CUT)) {
        ext_dist[lnum] = std::max(ext_dist[lnum], own_ext_dist[other]);
      }
    }
  }
}

}  // namespace

void io::Parser::initSafeDists()
{
  frTechObject* tech = getTech();
  const int num_layers = tech->getLayers().size();
  std::vector<int> ext_dist(num_layers, 0);
  std::vector<int> drc_dist(num_layers, 0);
  std::vector<Reach> reaches(num_layers);
  const std::vector<frCoord> via_overhang
      = viaOverhangs(routedViaDefs(tech, getDesign()), num_layers);
  for (const auto& layer : tech->getLayers()) {
    const frLayerNum lnum = layer->getLayerNum();
    // How far a routed shape of this layer can lie outside the route box of
    // the worker that made it.
    frCoord overhang = via_overhang[lnum];
    Reach reach;
    if (layer->getType() == dbTechLayerType::ROUTING) {
      const int z = lnum / 2 - 1;
      reach = metalRuleReach(layer.get());
      reach.add(maxSpacing(layer.get()), "spacing");
      // Non-default rules apply to the shapes the workers route, which stop
      // at TOP_ROUTING_LAYER. The via stack to a pin above it uses the default
      // rule. Layers below BOTTOM_ROUTING_LAYER count because pin access
      // places vias there.
      const bool has_ndr = z >= 0 && lnum <= router_cfg_->TOP_ROUTING_LAYER;
      if (has_ndr) {
        reach.add(tech->getMaxNondefaultSpacing(z), "non-default rule");
        overhang = std::max(overhang, tech->getMaxNondefaultWidth(z) / 2);
        for (const auto& ndr : tech->getNondefaultRules()) {
          overhang = std::max(overhang, ndr->getWireExtension(z));
        }
      }
      if (const auto step = layer->getMinStepConstraint()) {
        overhang = std::max(overhang, step->getMinStepLength());
      }
      overhang = std::max({
          overhang,
          static_cast<frCoord>(layer->getWidth() / 2),
          minAreaLength(layer.get()),
      });
    } else if (layer->getType() == dbTechLayerType::CUT) {
      reach = cutRuleReach(layer.get(), 2 * overhang);
    }
    drc_dist[lnum] = overhang;
    ext_dist[lnum] = overhang + reach.dist;
    reaches[lnum] = reach;
  }
  addNeighborReach(tech, ext_dist);
  for (const auto& layer : tech->getLayers()) {
    const frLayerNum lnum = layer->getLayerNum();
    debugPrint(logger_,
               DRT,
               "safe_dist",
               1,
               "layer {}: DRC margin {} ext margin {} (reach {} from {})",
               layer->getName(),
               drc_dist[lnum],
               ext_dist[lnum],
               reaches[lnum].dist,
               reaches[lnum].rule);
  }
  router_cfg_->MTSAFEDIST = *std::ranges::max_element(ext_dist);
  router_cfg_->DRCSAFEDIST = *std::ranges::max_element(drc_dist);
  router_cfg_->LAYER_MTSAFEDIST = std::move(ext_dist);
  router_cfg_->LAYER_DRCSAFEDIST = std::move(drc_dist);
}

void io::Parser::postProcess()
{
  checkPins();
  initDefaultVias();
  if (router_cfg_->DBPROCESSNODE == "GF14_13M_3Mx_2Cx_4Kx_2Hx_2Gx_LB") {
    initDefaultVias_GF14(router_cfg_->DBPROCESSNODE);
  }
  initCutLayerWidth();
  initConstraintLayerIdx();
  getTech()->printDefaultVias(logger_, router_cfg_);
  instAnalysis();
  convertLef58MinCutConstraints();
  // init region query
  logger_->info(DRT, 168, "Init region query.");
  getDesign()->getRegionQuery()->init();
  getDesign()->getRegionQuery()->print();
  getDesign()->getRegionQuery()->initDRObj();  // second init from FlexDR.cpp
  initSafeDists();
}

}  // namespace drt

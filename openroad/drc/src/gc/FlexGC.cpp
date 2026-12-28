// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "gc/FlexGC.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "db/drObj/drNet.h"
#include "db/drObj/drShape.h"
#include "db/gcObj/gcNet.h"
#include "db/gcObj/gcPin.h"
#include "db/gcObj/gcShape.h"
#include "db/obj/frBlockObject.h"
#include "db/obj/frMarker.h"
#include "db/tech/frTechObject.h"
#include "drcBaseTypes.h"
#include "drt-global.h"
#include "frDesign.h"
#include "gc/FlexGC_impl.h"
#include "gc/GCOptions.h"
#include "odb/geom.h"
#include "utl/Logger.h"

namespace drc {

namespace {

std::vector<std::string> getMarkerSourceKey(const frMarker* marker)
{
  std::vector<std::string> keys;
  keys.reserve(marker->getSrcs().size());
  for (auto* src : marker->getSrcs()) {
    if (src == nullptr) {
      keys.emplace_back();
      continue;
    }
    switch (src->typeId()) {
      case frcNet:
        keys.push_back(static_cast<frNet*>(src)->getName());
        break;
      case frcInstTerm: {
        auto* inst_term = static_cast<frInstTerm*>(src);
        keys.push_back(inst_term->getInst()->getName() + "/"
                       + inst_term->getTerm()->getName());
        break;
      }
      case frcBTerm:
        keys.push_back(static_cast<frBTerm*>(src)->getName());
        break;
      case frcInstBlockage:
        keys.push_back(static_cast<frInstBlockage*>(src)->getInst()->getName());
        break;
      case frcInst:
        keys.push_back(static_cast<frInst*>(src)->getName());
        break;
      default:
        keys.push_back(std::to_string(static_cast<int>(src->typeId())) + ":"
                       + std::to_string(src->getId()));
        break;
    }
  }
  return keys;
}

}  // namespace

FlexGCWorker::FlexGCWorker(frTechObject* techIn,
                           utl::Logger* logger,
                           GCOptions options,
                           const GCRouteContext* route_ctx)
    : impl_(std::make_unique<Impl>(techIn,
                                   logger,
                                   std::move(options),
                                   route_ctx,
                                   this))
{
}

FlexGCWorker::~FlexGCWorker() = default;

FlexGCWorker::Impl::Impl()
    : Impl(nullptr, nullptr, GCOptions(), nullptr, nullptr)
{
}

FlexGCWorker::Impl::Impl(frTechObject* techIn,
                         utl::Logger* logger,
                         GCOptions options,
                         const GCRouteContext* route_ctx,
                         FlexGCWorker* gcWorkerIn)
    : tech_(techIn),
      logger_(logger),
      options_(std::move(options)),
      route_ctx_(route_ctx),
      rq_(gcWorkerIn),
      printMarker_(false),
      targetNet_(nullptr),
      targetDRNet_(nullptr),
      minLayerNum_(std::numeric_limits<frLayerNum>::min()),
      maxLayerNum_(std::numeric_limits<frLayerNum>::max()),
      ignoreDB_(false),
      ignoreMinArea_(false),
      ignoreRectMinStep_(false),
      ignoreLongSideEOL_(false),
      ignoreCornerSpacing_(false),
      surgicalFixEnabled_(false)
{
}

int GCOptions::getExtDist(const int layer_num) const
{
  return layer_ext_dists.empty() ? ext_dist : layer_ext_dists.at(layer_num);
}

int GCOptions::getDrcDist(const int layer_num) const
{
  return layer_drc_dists.empty() ? drc_dist : layer_drc_dists.at(layer_num);
}

void FlexGCWorker::Impl::addMarker(std::unique_ptr<frMarker> in)
{
  odb::Rect bbox = in->getBBox();
  auto layerNum = in->getLayerNum();
  auto con = in->getConstraint();
  if (mapMarkers_.find({bbox, layerNum, con, in->getSrcs()})
      != mapMarkers_.end()) {
    return;
  }
  mapMarkers_[{bbox, layerNum, con, in->getSrcs()}] = in.get();
  markers_.push_back(std::move(in));
}

void FlexGCWorker::Impl::normalizeMarkerOrder()
{
  auto same_run = [](const frMarker* lhs, const frMarker* rhs) {
    const auto lhs_bbox = lhs->getBBox();
    const auto rhs_bbox = rhs->getBBox();
    const auto lhs_constraint_id
        = lhs->getConstraint() == nullptr ? -1 : lhs->getConstraint()->getId();
    const auto rhs_constraint_id
        = rhs->getConstraint() == nullptr ? -1 : rhs->getConstraint()->getId();
    return lhs->getLayerNum() == rhs->getLayerNum()
           && lhs_constraint_id == rhs_constraint_id
           && lhs_bbox.xMin() == rhs_bbox.xMin()
           && lhs_bbox.xMax() == rhs_bbox.xMax()
           && getMarkerSourceKey(lhs) == getMarkerSourceKey(rhs);
  };

  auto less_in_run = [](const std::unique_ptr<frMarker>& lhs,
                        const std::unique_ptr<frMarker>& rhs) {
    const auto lhs_bbox = lhs->getBBox();
    const auto rhs_bbox = rhs->getBBox();
    if (lhs_bbox.yMin() != rhs_bbox.yMin()) {
      return lhs_bbox.yMin() < rhs_bbox.yMin();
    }
    if (lhs_bbox.yMax() != rhs_bbox.yMax()) {
      return lhs_bbox.yMax() > rhs_bbox.yMax();
    }
    return lhs_bbox.area() > rhs_bbox.area();
  };

  auto begin = markers_.begin();
  while (begin != markers_.end()) {
    auto end = std::next(begin);
    while (end != markers_.end() && same_run(begin->get(), end->get())) {
      ++end;
    }
    if (std::distance(begin, end) > 1) {
      std::stable_sort(begin, end, less_in_run);
    }
    begin = end;
  }
}

void FlexGCWorker::addPAObj(frConnFig* obj, frBlockObject* owner)
{
  impl_->addPAObj(obj, owner);
}

void FlexGCWorker::init(const frDesign* design)
{
  impl_->init(design);
}

int FlexGCWorker::main()
{
  return impl_->main();
}

void FlexGCWorker::checkMinStep(gcPin* pin)
{
  impl_->checkMetalShape_minStep(pin);
}

void FlexGCWorker::checkLef58MinStep(gcPin* pin)
{
  if (pin == nullptr || pin->getPolygon() == nullptr
      || pin->getNet() == nullptr) {
    return;
  }
  gcNet* net = pin->getNet();
  const frLayerNum layerNum = pin->getPolygon()->getLayerNum();
  if (pin->getPolygonCorners().empty()) {
    if (layerNum < 0
        || std::cmp_greater_equal(layerNum, net->getPolygons(true).size())) {
      return;
    }
    std::map<frLayerNum, std::unordered_set<odb::Point>> fixed_corner_cache;
    impl_->initNet_pins_polygonCorners_helper(net, pin, fixed_corner_cache);
  }
  impl_->checkMetalShape_lef58MinStep(pin);
}

void FlexGCWorker::updateGCWorker()
{
  impl_->updateGCWorker();
}

void FlexGCWorker::initPA0(const frDesign* design)
{
  impl_->initPA0(design);
}

void FlexGCWorker::initPA1()
{
  impl_->initPA1();
}

void FlexGCWorker::setExtBox(const odb::Rect& in)
{
  impl_->extBox_ = in;
}

void FlexGCWorker::setDrcBox(const odb::Rect& in)
{
  impl_->drcBox_ = in;
}

void FlexGCWorker::setRouteBox(const odb::Rect& in)
{
  impl_->route_box_ = in;
  in.bloat(impl_->options_.ext_dist, impl_->extBox_);
  in.bloat(impl_->options_.drc_dist, impl_->drcBox_);
}

odb::Rect FlexGCWorker::getDrcBox(const frLayerNum layer_num) const
{
  return impl_->getDrcBox(layer_num);
}

odb::Rect FlexGCWorker::Impl::getExtBox(const frLayerNum layer_num) const
{
  if (!route_box_) {
    return extBox_;
  }
  odb::Rect box;
  route_box_->bloat(options_.getExtDist(layer_num), box);
  return box;
}

odb::Rect FlexGCWorker::Impl::getDrcBox(const frLayerNum layer_num) const
{
  if (!route_box_) {
    return drcBox_;
  }
  odb::Rect box;
  route_box_->bloat(options_.getDrcDist(layer_num), box);
  return box;
}

odb::Rect FlexGCWorker::Impl::getExtBox(const frViaDef* via_def) const
{
  if (!route_box_) {
    return extBox_;
  }
  const int dist = std::max({
      options_.getExtDist(via_def->getLayer1Num()),
      options_.getExtDist(via_def->getCutLayerNum()),
      options_.getExtDist(via_def->getLayer2Num()),
  });
  odb::Rect box;
  route_box_->bloat(dist, box);
  return box;
}

const std::vector<std::unique_ptr<frMarker>>& FlexGCWorker::getMarkers() const
{
  return impl_->markers_;
}

const std::vector<std::unique_ptr<drPatchWire>>& FlexGCWorker::getPWires() const
{
  return impl_->pwires_;
}

void FlexGCWorker::clearPWires()
{
  impl_->pwires_.clear();
}

bool FlexGCWorker::setTargetNet(frBlockObject* in)
{
  auto& owner2nets = impl_->owner2nets_;
  if (owner2nets.find(in) != owner2nets.end()) {
    impl_->targetNet_ = owner2nets[in];
    return true;
  }
  return false;
}

bool FlexGCWorker::setTargetNet(drNet* in)
{
  bool found = setTargetNet(in->getFrNet());
  if (found) {
    impl_->targetDRNet_ = in;
  }
  return found;
}

gcNet* FlexGCWorker::getTargetNet()
{
  return impl_->targetNet_;
}
void FlexGCWorker::setEnableSurgicalFix(bool in)
{
  impl_->surgicalFixEnabled_ = in;
}

void FlexGCWorker::resetTargetNet()
{
  impl_->targetNet_ = nullptr;
  impl_->targetDRNet_ = nullptr;
}

void FlexGCWorker::addTargetObj(frBlockObject* in)
{
  impl_->targetObjs_.insert(in);
}

void FlexGCWorker::setTargetObjs(const std::set<frBlockObject*>& targetObjs)
{
  impl_->targetObjs_ = targetObjs;
}

void FlexGCWorker::setIgnoreDB()
{
  impl_->ignoreDB_ = true;
}

void FlexGCWorker::setIgnoreMinArea()
{
  impl_->ignoreMinArea_ = true;
}

void FlexGCWorker::setIgnoreRectMinStep()
{
  impl_->ignoreRectMinStep_ = true;
}

void FlexGCWorker::setIgnoreCornerSpacing()
{
  impl_->ignoreCornerSpacing_ = true;
}

void FlexGCWorker::setIgnoreLongSideEOL()
{
  impl_->ignoreLongSideEOL_ = true;
}

std::vector<std::unique_ptr<gcNet>>& FlexGCWorker::getNets()
{
  return impl_->getNets();
}

gcNet* FlexGCWorker::getNet(frNet* net)
{
  return impl_->getNet(net);
}

}  // namespace drc

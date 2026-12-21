// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "dr/DRWorkerGCContext.h"

#include <memory>
#include <vector>

#include "db/drObj/drFig.h"
#include "db/drObj/drNet.h"
#include "db/obj/frNet.h"
#include "dr/FlexDR.h"
#include "frBaseTypes.h"
#include "frDesign.h"
#include "odb/geom.h"

namespace drt {

const frDesign* DRWorkerGCContext::getDesign() const
{
  return worker_->getDesign();
}

const odb::Rect& DRWorkerGCContext::getRouteBox() const
{
  return worker_->getRouteBox();
}

RipUpMode DRWorkerGCContext::getRipupMode() const
{
  return worker_->getRipupMode();
}

const std::vector<std::unique_ptr<drNet>>& DRWorkerGCContext::getNets() const
{
  return worker_->getNets();
}

const std::vector<drNet*>* DRWorkerGCContext::getDRNets(frNet* net) const
{
  return worker_->getDRNets(net);
}

void DRWorkerGCContext::queryRouteObjs(const odb::Rect& box,
                                       const frLayerNum layer_num,
                                       std::vector<drConnFig*>& result) const
{
  worker_->getWorkerRegionQuery().query(box, layer_num, result);
}

}  // namespace drt

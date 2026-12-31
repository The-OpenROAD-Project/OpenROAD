// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <vector>

#include "frBaseTypes.h"
#include "gc/GCRouteContext.h"
#include "odb/geom.h"

namespace drt {
class FlexDRWorker;

// Gives the checker access to a FlexDRWorker. A separate adapter keeps the
// boost-serialized FlexDRWorker free of virtual functions.
class DRWorkerGCContext : public drc::GCRouteContext
{
 public:
  explicit DRWorkerGCContext(FlexDRWorker* worker) : worker_(worker) {}
  const frDesign* getDesign() const override;
  const odb::Rect& getRouteBox() const override;
  RipUpMode getRipupMode() const override;
  const std::vector<std::unique_ptr<drNet>>& getNets() const override;
  const std::vector<drNet*>* getDRNets(frNet* net) const override;
  void queryRouteObjs(const odb::Rect& box,
                      frLayerNum layer_num,
                      std::vector<drConnFig*>& result) const override;

 private:
  FlexDRWorker* const worker_;
};

}  // namespace drt

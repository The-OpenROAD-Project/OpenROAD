// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <memory>
#include <vector>

#include "frBaseTypes.h"
#include "odb/geom.h"

namespace drt {
class drConnFig;
class drNet;
class frDesign;
class frNet;

// What the checker needs from a detailed-routing worker for incremental
// checking and patching. Null when checking outside detailed routing.
class GCRouteContext
{
 public:
  virtual ~GCRouteContext() = default;
  virtual const frDesign* getDesign() const = 0;
  virtual const odb::Rect& getRouteBox() const = 0;
  virtual RipUpMode getRipupMode() const = 0;
  virtual const std::vector<std::unique_ptr<drNet>>& getNets() const = 0;
  virtual const std::vector<drNet*>* getDRNets(frNet* net) const = 0;
  virtual void queryRouteObjs(const odb::Rect& box,
                              frLayerNum layer_num,
                              std::vector<drConnFig*>& result) const = 0;
};

}  // namespace drt

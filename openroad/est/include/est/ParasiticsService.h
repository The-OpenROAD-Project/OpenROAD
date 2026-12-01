// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <utility>
#include <vector>

#include "grt/GRoute.h"

namespace odb {
class dbNet;
class dbTechLayer;
}  // namespace odb

namespace est {

// Service interface published by the parasitics estimator. Consumers
// look it up through utl::ServiceRegistry and do not depend on the
// concrete est::EstimateParasitics type.
class ParasiticsService
{
 public:
  virtual ~ParasiticsService() = default;

  // Clear all existing parasitics and re-estimate them from the
  // current global routing state (partial routes). With threads > 1 the
  // nets are estimated in parallel; the result is identical to one
  // thread. Only a caller that knows nothing else reads or writes
  // parasitics or delays meanwhile may pass threads > 1.
  virtual void estimateAllGlobalRouteParasitics(int threads = 1) = 0;

  // Re-estimate one net's parasitics from the given route; no-op if empty.
  virtual void updateGlobalRouteParasitics(odb::dbNet* net, grt::GRoute& route)
      = 0;

  // Re-estimate each (net, route) pair's parasitics, skipping empty routes.
  // Each net may appear at most once: with threads > 1 the nets are
  // estimated in parallel, and two entries for one net would write its
  // parasitics at the same time. The parasitics are identical to one
  // thread. Same caller rule as estimateAllGlobalRouteParasitics.
  virtual void updateGlobalRouteParasitics(
      const std::vector<std::pair<odb::dbNet*, grt::GRoute*>>& routes,
      int threads) = 0;

  // Resistance (ohm/m) and capacitance (F/m) of a routing layer, or the
  // per-cut resistance (ohm) of a cut layer: the largest over scenes of the
  // values global route parasitics use, falling back to the LEF. Zero when
  // neither sets them.
  virtual void layerRC(odb::dbTechLayer* layer, double& res, double& cap) const
      = 0;
};

}  // namespace est

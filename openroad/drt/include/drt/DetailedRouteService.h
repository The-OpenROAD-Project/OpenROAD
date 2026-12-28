// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

namespace drt {

// Service interface published by the detailed router. Consumers look
// it up through utl::ServiceRegistry and do not depend on the concrete
// drt::TritonRoute type.
class DetailedRouteService
{
 public:
  virtual ~DetailedRouteService() = default;

  // True once detailed_route has run in this session, so its parameters
  // can be reused by rerouteIncremental.
  virtual bool canReroute() const = 0;

  // Run detailed routing again on num_threads threads with the parameters
  // of the last detailed_route call. As when that command runs again, a
  // parameter it left unset keeps its current value. The rerun is local
  // even if that call was distributed, and computes pin access if pin
  // access has not run in this session. The existing routing is the
  // starting point, and nets that only have guides are routed.
  // Requires canReroute().
  virtual void rerouteIncremental(int num_threads) = 0;
};

}  // namespace drt

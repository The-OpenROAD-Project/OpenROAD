// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "legacy/move/LegacyRerouteGenerator.hh"

#include <memory>
#include <vector>

#include "db_sta/dbSta.hh"
#include "engine/OptimizerTypes.hh"
#include "est/EstimateParasitics.h"
#include "grt/GlobalRouter.h"
#include "legacy/move/LegacyRerouteCandidate.hh"
#include "move/MoveGenerator.hh"
#include "odb/db.h"
#include "rsz/Resizer.hh"
#include "sta/Network.hh"
#include "utl/Logger.h"

namespace rsz {

using utl::RSZ;

namespace {

}  // namespace

LegacyRerouteGenerator::LegacyRerouteGenerator(const GeneratorContext& context)
    : MoveGenerator(context)
{
}

bool LegacyRerouteGenerator::isApplicable(const Target& target) const
{
  return MoveGenerator::isApplicable(target)
         && resizer_.globalRouter() != nullptr
         && resizer_.estimateParasitics()->getParasiticsSrc()
                == est::ParasiticsSrc::kGlobalRouting;
}

std::vector<std::unique_ptr<MoveCandidate>> LegacyRerouteGenerator::generate(
    const Target& target)
{
  std::vector<std::unique_ptr<MoveCandidate>> candidates;
  if (!isApplicable(target)) {
    return candidates;
  }

  sta::Pin* driver_pin = target.resolvedPin(resizer_);
  sta::Instance* driver_inst = target.inst(resizer_);
  if (driver_pin == nullptr) {
    debugPrint(resizer_.logger(),
               RSZ,
               "reroute_move",
               2,
               "REJECT RerouteMove: No driver pin");
    return candidates;
  }

  if (resizer_.dontTouch(driver_inst)) {
    debugPrint(resizer_.logger(),
               RSZ,
               "reroute_move",
               2,
               "REJECT RerouteMove {}: {} is \"don't touch\"",
               resizer_.network()->pathName(driver_pin),
               resizer_.network()->pathName(driver_inst));
    return candidates;
  }

  sta::Net* net = resizer_.network()->net(driver_pin);
  if (net == nullptr) {
    debugPrint(resizer_.logger(),
               RSZ,
               "reroute_move",
               2,
               "REJECT RerouteMove {}: No net found for driver pin",
               resizer_.network()->pathName(driver_pin));
    return candidates;
  }

  odb::dbNet* db_net = resizer_.dbNetwork()->flatNet(net);
  if (db_net == nullptr) {
    debugPrint(resizer_.logger(),
               RSZ,
               "reroute_move",
               2,
               "REJECT RerouteMove {}: No db net found",
               resizer_.network()->pathName(driver_pin));
    return candidates;
  }

  if (db_net->isSpecial()) {
    debugPrint(resizer_.logger(),
               RSZ,
               "reroute_move",
               2,
               "REJECT RerouteMove {}: Net is special",
               resizer_.network()->pathName(driver_pin));
    return candidates;
  }

  grt::GlobalRouter* global_router = resizer_.globalRouter();
  if (global_router->isNetResAware(db_net)) {
    debugPrint(resizer_.logger(),
               RSZ,
               "reroute_move",
               2,
               "REJECT RerouteMove {}: Net is already resistance-aware routed",
               resizer_.network()->pathName(driver_pin));
    return candidates;
  }

  const float resistance = global_router->getFRNetResistance(db_net);
  const float estimated_resistance
      = global_router->getFRNetResistanceOnMinResistanceLayer(db_net);
  float reduction_ratio = 0.0f;
  if (resistance > 0.0f) {
    reduction_ratio = (resistance - estimated_resistance) / resistance;
  }
  if (reduction_ratio < resizer_.getRerouteResistanceReduction()) {
    debugPrint(resizer_.logger(),
               RSZ,
               "reroute_move",
               2,
               "REJECT RerouteMove {}: Expected resistance reduction {:.1f}% "
               "below threshold {:.1f}% ({} -> {} estimated)",
               resizer_.network()->pathName(driver_pin),
               100.0f * reduction_ratio,
               100.0f * resizer_.getRerouteResistanceReduction(),
               resistance,
               estimated_resistance);
    return candidates;
  }

  candidates.push_back(
      std::make_unique<LegacyRerouteCandidate>(resizer_,
                                               target,
                                               driver_pin,
                                               driver_inst,
                                               db_net,
                                               resistance,
                                               estimated_resistance));
  return candidates;
}

}  // namespace rsz

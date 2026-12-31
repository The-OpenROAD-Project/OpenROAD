// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#include "odb/normalizeWireConnectivity.h"

#include <cstddef>
#include <exception>
#include <vector>

#include "odb/db.h"
#include "wireNormalizer.h"

namespace odb {

void normalizeWireConnectivity(utl::Logger* logger,
                               dbBlock* block,
                               const int num_threads)
{
  std::vector<dbNet*> nets;
  for (dbNet* net : block->getNets()) {
    if (net->getSigType().isSupply()) {
      continue;
    }

    dbWire* wire = net->getWire();
    if (wire && !wire->hasNormalizedConnectivity()) {
      nets.push_back(net);
    }
  }

  if (nets.empty()) {
    return;
  }

  constexpr std::size_t kMinParallelNets = 512;
  if (num_threads <= 1 || nets.size() < kMinParallelNets) {
    WireNormalizer wire_normalizer(logger);
    for (dbNet* net : nets) {
      wire_normalizer.setNet(net);
      wire_normalizer.normalizeWireConnectivity();
    }
    return;
  }

  std::vector<EncodedWireResult> results(nets.size());
  std::vector<std::exception_ptr> errors(nets.size());

#pragma omp parallel num_threads(num_threads)
  {
    WireNormalizer wire_normalizer(logger);

#pragma omp for schedule(dynamic, 16)
    for (std::size_t i = 0; i < nets.size(); ++i) {
      try {
        wire_normalizer.setNet(nets[i]);
        wire_normalizer.prepareWireConnectivity(results[i]);
      } catch (...) {
        errors[i] = std::current_exception();
      }
    }
  }

  // Commit in exact net order to preserve deterministic ODB state.
  for (std::size_t i = 0; i < nets.size(); ++i) {
    if (errors[i]) {
      std::rethrow_exception(errors[i]);
    }
    WireNormalizer::commitWireConnectivity(nets[i], results[i]);
  }
}

}  // namespace odb

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <limits>
#include <vector>

#include "drt_compat.h"
#include "frBaseTypes.h"

namespace drc {

// Settings of the DRC engine. A worker copies them when it is constructed, so
// later changes by the caller don't affect it.
struct GCOptions
{
  // Margins around a worker's route box: the context it loads (ext box) and
  // the markers it owns (DRC box). These are the largest over the layers.
  int ext_dist = 2000;
  int drc_dist = 500;
  // The same margins for each layer, by layer number. When empty, every layer
  // uses the two values above.
  std::vector<int> layer_ext_dists;
  std::vector<int> layer_drc_dists;

  int top_routing_layer = std::numeric_limits<int>::max();
  // NDR nets may taper to the default width near pins.
  bool auto_taper_ndr_nets = true;
  // Look up spacing to an obstruction as if it had the layer's default width.
  bool use_min_spacing_obs = true;
  // Cut layer on which fixed supply vias are also checked against each other.
  frLayerNum repair_pdn_layer_num = -1;
  // Cut layer on which the LEF58 cut spacing table and keep-out zone checks
  // skip fixed supply vias.
  frLayerNum ignore_pdn_layer_num = -1;

  int getExtDist(int layer_num) const;
  int getDrcDist(int layer_num) const;
};

}  // namespace drc

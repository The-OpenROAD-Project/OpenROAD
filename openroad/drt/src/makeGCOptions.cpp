// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "makeGCOptions.h"

#include "drt-global.h"
#include "gc/GCOptions.h"

namespace drt {

drc::GCOptions makeGCOptions(const RouterConfiguration& router_cfg)
{
  return {
      .ext_dist = router_cfg.MTSAFEDIST,
      .drc_dist = router_cfg.DRCSAFEDIST,
      .layer_ext_dists = router_cfg.LAYER_MTSAFEDIST,
      .layer_drc_dists = router_cfg.LAYER_DRCSAFEDIST,
      .top_routing_layer = router_cfg.TOP_ROUTING_LAYER,
      .auto_taper_ndr_nets = router_cfg.AUTO_TAPER_NDR_NETS,
      .use_min_spacing_obs = router_cfg.USEMINSPACING_OBS,
      .repair_pdn_layer_num = router_cfg.REPAIR_PDN_LAYER_NUM,
      .ignore_pdn_layer_num = router_cfg.GC_IGNORE_PDN_LAYER_NUM,
      .skipped_types = {},
      .skip_rect_min_step = false,
      .skip_long_side_eol = false,
  };
}

}  // namespace drt

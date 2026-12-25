// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include "drt-global.h"
#include "gc/GCOptions.h"

namespace drt {

// The DRC engine settings that match the router configuration as it is now.
GCOptions makeGCOptions(const RouterConfiguration& router_cfg);

}  // namespace drt

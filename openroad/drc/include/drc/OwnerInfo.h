// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

namespace drt {
class frNonDefaultRule;
}  // namespace drt

namespace drc {

// What the checks need to know about the owner of a net's shapes: a net, an
// instance or block terminal, an instance, or a blockage.
struct OwnerInfo
{
  // An instance, an instance blockage, or a blockage.
  bool is_blockage = false;
  // The LEF OBS DESIGNRULEWIDTH and SPACING of an obstruction box. Only a box
  // with one of them gets a net of its own, so the values are exact; -1 for
  // every other owner.
  int design_rule_width = -1;
  int min_spacing = -1;
  // A supply net, or a supply instance or block terminal.
  bool is_supply = false;
  // A net that is a supply net, or a special net.
  bool is_supply_net = false;
  bool is_special_net = false;
  // The net's nondefault rule, or null.
  // TODO: temporary. PR 12 of the DRC separation replaces it with drc's own
  // rule data.
  const drt::frNonDefaultRule* ndr = nullptr;
};

}  // namespace drc

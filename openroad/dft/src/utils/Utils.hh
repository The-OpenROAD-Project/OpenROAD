// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "db_sta/dbSta.hh"
#include "odb/db.h"
#include "odb/dbObject.h"
#include "odb/dbTypes.h"
#include "odb/geom.h"
#include "sta/Clock.hh"
#include "sta/Liberty.hh"
#include "utl/Logger.h"

namespace dft::utils {

// Replace the old_instance cell with a new master. The connections of the old
// cell will be preserved by using the given port mapping from
// <old_port_name, new_port_name>. Returns the new instance and deletes the old
// one. The name of the new instance is going to be the same as the old one.
// User/SAIF/VCD activity of the old pins is copied to the mapped new pins.
// The scan enable and scan in of the new cell, which the old cell lacks, are
// tied to their functional-mode values until scan stitching connects them.
odb::dbInst* ReplaceCell(
    sta::dbSta* sta,
    odb::dbBlock* top_block,
    odb::dbInst* old_instance,
    odb::dbMaster* new_master,
    const std::unordered_map<std::string, std::string>& port_mapping);

// Removes the scan tie nets made by ReplaceCell that no longer have any
// loads, which happens once scan stitching has connected every scan pin.
void RemoveUnusedTieNets(odb::dbBlock* block);

// Returns true if the given instance cell's is a sequential cell, false
// otherwise
bool IsSequentialCell(sta::dbNetwork* db_network, odb::dbInst* instance);

// Returns a vector of dbITerm for every clock that there is in the instance.
// For black boxes or CTLs (Core Test Language), we can have more than one clock
std::vector<odb::dbITerm*> GetClockPin(odb::dbInst* inst);

// Returns a sta::Clock of the given iterm
std::optional<sta::Clock*> GetClock(sta::dbSta* sta, odb::dbITerm* iterm);

// Checks if the given LibertyCell is really a Scan Cell with a Scan In and a
// Scan Enable
bool IsScanCell(const sta::dbNetwork* db_network,
                const sta::LibertyCell* liberty_cell);

// Returns the average location of iterm's pin shapes, or inst's origin when
// iterm is null or has no shapes.
odb::Point GetITermLocation(odb::dbITerm* iterm, odb::dbInst* inst);

// In a design with hierarchy, adds the connection of driver to load to the
// hierarchical netlist: the modules between the two pins get the ports that
// the connection needs. The two pins are already on net. A design without
// hierarchy is left as it is.
void ConnectInHierarchy(odb::dbNet* net,
                        odb::dbObject* driver,
                        odb::dbObject* load);

// Convenience method to create a new port. The port, and the net when one is
// created, get sig_type.
odb::dbBTerm* CreateNewPort(odb::dbBlock* block,
                            const std::string& port_name,
                            utl::Logger* logger,
                            odb::dbNet* net = nullptr,
                            odb::dbSigType sig_type = odb::dbSigType::SCAN);

}  // namespace dft::utils

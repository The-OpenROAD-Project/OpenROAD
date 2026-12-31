// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <string>
#include <vector>

namespace utl {
class Logger;
}  // namespace utl

namespace syn {

class Graph;
class Instance;

// True if bitblast(..., blast_arith=true) must lower this instance type.
// Bitwise gates and boundary/state instances are already in their final form.
bool needsLowering(const Instance* inst);

// True if exportToOdb can represent this instance type.  The export preflight
// uses this to reject unsupported nodes before it destroys an existing block.
bool isExportable(const Instance* inst);

// Instances that should have been lowered before mapping/export.
std::vector<const Instance*> findUnlowered(const Graph& graph);

// Instances that exportToOdb cannot represent.
std::vector<const Instance*> findUnexportable(const Graph& graph);

// Format an instance list for a user-facing diagnostic.
std::string formatInstanceList(const Graph& graph,
                               const std::vector<const Instance*>& instances);

// Check that no operation is left that should have been bitblasted.
// Reports an error and returns false when one remains.
bool checkFullyLowered(const Graph& graph, utl::Logger* logger);

// Check that every remaining instance can be exported to ODB.  Must run before
// exportToOdb modifies the database.
bool preflightExport(const Graph& graph, utl::Logger* logger);

}  // namespace syn

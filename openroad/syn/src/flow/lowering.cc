// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "flow/lowering.h"

#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "syn/ir/Graph.h"
#include "syn/ir/Instance.h"
#include "syn/ir/NetTableEntry.h"
#include "utl/Logger.h"

namespace syn {

bool needsLowering(const Instance* inst)
{
  switch (inst->entryType()) {
    // Bitwise gates are the result of bitblasting; they map directly.
    case EntryType::kBufferFine:
    case EntryType::kNotFine:
    case EntryType::kAndFine:
    case EntryType::kOrFine:
    case EntryType::kAndnotFine:
    case EntryType::kBufferWide:
    case EntryType::kNotWide:
    case EntryType::kAndWide:
    case EntryType::kOrWide:
    case EntryType::kAndnotWide:
    // Boundaries and stateful cells survive the flow.
    case EntryType::kTieHigh:
    case EntryType::kTieLow:
    case EntryType::kTieX:
    case EntryType::kDff:
    case EntryType::kLoopBreaker:
    case EntryType::kInput:
    case EntryType::kDangling:
    case EntryType::kOutput:
    case EntryType::kName:
    case EntryType::kTarget:
    case EntryType::kOther:
      return false;

    // Everything that bitblast turns into AIG gates.
    case EntryType::kXorFine:
    case EntryType::kMuxFine:
    case EntryType::kAdcFine:
    case EntryType::kXorWide:
    case EntryType::kMuxWide:
    case EntryType::kAdcWide:
    case EntryType::kEq:
    case EntryType::kULt:
    case EntryType::kSLt:
    case EntryType::kShl:
    case EntryType::kUShr:
    case EntryType::kSShr:
    case EntryType::kXShr:
    case EntryType::kMul:
    case EntryType::kUDiv:
    case EntryType::kUMod:
    case EntryType::kSDivTrunc:
    case EntryType::kSDivFloor:
    case EntryType::kSModTrunc:
    case EntryType::kSModFloor:
      return true;

    // Pseudo-entries never reach findUnlowered().
    case EntryType::kVoid:
    case EntryType::kPlaceholder:
      return false;
  }
  return false;
}

bool isExportable(const Instance* inst)
{
  switch (inst->entryType()) {
    case EntryType::kTieHigh:
    case EntryType::kTieLow:
    case EntryType::kTieX:
    case EntryType::kNotFine:
    case EntryType::kNotWide:
    case EntryType::kLoopBreaker:
    case EntryType::kInput:
    case EntryType::kOutput:
    case EntryType::kName:
    case EntryType::kTarget:
      return true;

    // exportToOdb has no representation for these.  Buffer instances are
    // normally forwarded away by normalize(); Dangling is intentionally left
    // undriven but export cannot create a net for it either.
    case EntryType::kBufferFine:
    case EntryType::kBufferWide:
    case EntryType::kAndFine:
    case EntryType::kOrFine:
    case EntryType::kAndnotFine:
    case EntryType::kAndWide:
    case EntryType::kOrWide:
    case EntryType::kAndnotWide:
    case EntryType::kXorFine:
    case EntryType::kXorWide:
    case EntryType::kMuxFine:
    case EntryType::kMuxWide:
    case EntryType::kAdcFine:
    case EntryType::kAdcWide:
    case EntryType::kEq:
    case EntryType::kULt:
    case EntryType::kSLt:
    case EntryType::kShl:
    case EntryType::kUShr:
    case EntryType::kSShr:
    case EntryType::kXShr:
    case EntryType::kMul:
    case EntryType::kUDiv:
    case EntryType::kUMod:
    case EntryType::kSDivTrunc:
    case EntryType::kSDivFloor:
    case EntryType::kSModTrunc:
    case EntryType::kSModFloor:
    case EntryType::kDff:
    case EntryType::kDangling:
    case EntryType::kOther:
      return false;

    case EntryType::kVoid:
    case EntryType::kPlaceholder:
      return false;
  }
  return false;
}

std::vector<const Instance*> findUnlowered(const Graph& graph)
{
  std::vector<const Instance*> result;
  graph.forEachInstance([&](const Instance* inst) {
    if (needsLowering(inst)) {
      result.push_back(inst);
    }
  });
  return result;
}

std::vector<const Instance*> findUnexportable(const Graph& graph)
{
  std::vector<const Instance*> result;
  graph.forEachInstance([&](const Instance* inst) {
    if (!isExportable(inst)) {
      result.push_back(inst);
    }
  });
  return result;
}

std::string formatInstanceList(const Graph& graph,
                               const std::vector<const Instance*>& instances)
{
  (void) graph;
  std::map<std::string, int> counts;
  for (const Instance* inst : instances) {
    counts[cellKeyword(inst->entryType())]++;
  }

  std::ostringstream os;
  bool first = true;
  for (const auto& [type, count] : counts) {
    if (!first) {
      os << ", ";
    }
    first = false;
    os << type << " x" << count;
  }
  return os.str();
}

bool checkFullyLowered(const Graph& graph, utl::Logger* logger)
{
  std::vector<const Instance*> unlowered = findUnlowered(graph);
  if (unlowered.empty()) {
    return true;
  }

  logger->error(utl::SYN,
                113,
                "Synthesis left unsupported operations after bitblast: {};"
                " lowering is required before mapping",
                formatInstanceList(graph, unlowered));
  return false;
}

bool preflightExport(const Graph& graph, utl::Logger* logger)
{
  std::vector<const Instance*> unexportable = findUnexportable(graph);
  if (unexportable.empty()) {
    return true;
  }

  logger->error(utl::SYN,
                114,
                "Export to ODB: graph still contains instances that cannot be"
                " exported: {}",
                formatInstanceList(graph, unexportable));
  return false;
}

}  // namespace syn

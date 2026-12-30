// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#include "ShannonCellIndex.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "db_sta/dbNetwork.hh"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "rsz/Resizer.hh"
#include "sta/FuncExpr.hh"
#include "sta/Liberty.hh"
#include "sta/NetworkClass.hh"
#include "sta/PortDirection.hh"

namespace rsz {

namespace {

// Truth-table masks for variables x0..x4 (bit r = value of x_i at row r).
constexpr std::array<uint32_t, kMaxShannonConeGateInputs> kVarMasks = {
    0xAAAAAAAAu,  // x0
    0xCCCCCCCCu,  // x1
    0xF0F0F0F0u,  // x2
    0xFF00FF00u,  // x3
    0xFFFF0000u,  // x4
};

// Canonical (lexicographically smallest) 3-input truth tables and canonical
// port positions for MUX2 and MUX2I:
// - MUX2  f = x2 ? x0 : x1 -> rows (x2,x1,x0) 0..7 = 0,0,1,1,0,1,0,1 = 0x00AC
//   so canon ports are [data1=0, data0=1, sel=2].
// - MUX2I f = !(x0 ? x2 : x1) -> rows 0..7 = 1,1,0,1,1,0,0,0 = 0x001B
//   so canon ports are [sel=0, data0=1, data1=2].
constexpr uint16_t kCanonMux2Tt = 0x00ACu;
constexpr uint16_t kCanonMux2iTt = 0x001Bu;

odb::dbMaster* combinationalCoreMaster(Resizer& resizer, sta::LibertyCell* cell)
{
  if (!resizer.isCombinational(cell) || cell->isIsolationCell()
      || cell->isLevelShifter() || cell->isMemory() || cell->alwaysOn()) {
    return nullptr;
  }
  odb::dbMaster* master = resizer.dbNetwork()->staToDb(cell);
  return (master != nullptr && master->getType() == odb::dbMasterType::CORE)
             ? master
             : nullptr;
}

std::optional<ShannonCellInfo> extractCellInfo(const sta::dbNetwork* network,
                                               sta::LibertyCell* cell)
{
  ShannonCellInfo info;
  sta::LibertyCellPortIterator port_iter(cell);
  while (port_iter.hasNext()) {
    sta::LibertyPort* port = port_iter.next();
    if (port->isPwrGnd()) {
      continue;
    }
    if (port->hasMembers() || network->staToDb(port) == nullptr) {
      return std::nullopt;
    }
    const sta::PortDirection* dir = port->direction();
    if (dir->isInput()) {
      if (info.num_inputs >= kMaxShannonConeGateInputs) {
        return std::nullopt;
      }
      info.input_ports[info.num_inputs++] = port;
    } else if (dir->isOutput()) {
      if (info.out_port != nullptr || port->tristateEnable() != nullptr
          || port->function() == nullptr) {
        return std::nullopt;
      }
      info.out_port = port;
    } else {
      return std::nullopt;
    }
  }
  if (info.out_port == nullptr || info.num_inputs < 1) {
    return std::nullopt;
  }
  const auto truth_table = ShannonCellIndex::evaluatePortFunction(
      info.out_port, std::span(info.input_ports).first(info.num_inputs));
  const uint32_t mask = ShannonCellIndex::fullMask(info.num_inputs);
  if (!truth_table.has_value() || *truth_table == 0u || *truth_table == mask) {
    return std::nullopt;
  }
  info.drive_resistance = info.out_port->driveResistance();
  info.truth_table = *truth_table;
  return info;
}

}  // namespace

const ShannonCellIndex::FuncCell* ShannonCellIndex::selectFuncVariant(
    const std::vector<FuncCell>& variants,
    const float target_drive_res,
    const bool prefer_smallest_area)
{
  if (prefer_smallest_area) {
    return &*std::ranges::min_element(variants, {}, [](const FuncCell& c) {
      return std::tuple(
          c.cell->area(), c.drive_resistance, std::string_view(c.cell->name()));
    });
  }
  if (target_drive_res > 0.0f) {
    return &*std::ranges::min_element(variants, {}, [&](const FuncCell& c) {
      return std::tuple(std::abs(c.drive_resistance - target_drive_res),
                        std::string_view(c.cell->name()));
    });
  }
  return &variants[variants.size() / 2];
}

uint32_t ShannonCellIndex::fullMask(const int num_inputs)
{
  if (num_inputs <= 0) {
    return 1u;
  }
  if (num_inputs >= kMaxShannonConeGateInputs) {
    return 0xFFFFFFFFu;
  }
  return (1u << (1u << static_cast<unsigned>(num_inputs))) - 1u;
}

uint32_t ShannonCellIndex::variableMask(const int var_index,
                                        const int num_inputs)
{
  if (var_index < 0 || var_index >= kMaxShannonConeGateInputs) {
    return 0u;
  }
  return kVarMasks[var_index] & fullMask(num_inputs);
}

bool ShannonCellIndex::evaluateFuncExpr(
    const sta::FuncExpr* expr,
    const std::span<const std::pair<const sta::LibertyPort*, uint32_t>>
        port_masks,
    const uint32_t full_mask,
    uint32_t& result)
{
  if (expr == nullptr) {
    return false;
  }
  using Op = sta::FuncExpr::Op;
  switch (expr->op()) {
    case Op::zero:
      result = 0u;
      return true;
    case Op::one:
      result = full_mask;
      return true;
    case Op::port:
      for (const auto& [port, mask] : port_masks) {
        if (port == expr->port()) {
          result = mask & full_mask;
          return true;
        }
      }
      return false;
    case Op::not_: {
      uint32_t lhs = 0;
      if (!evaluateFuncExpr(expr->left(), port_masks, full_mask, lhs)) {
        return false;
      }
      result = (~lhs) & full_mask;
      return true;
    }
    case Op::and_:
    case Op::or_:
    case Op::xor_: {
      uint32_t lhs = 0;
      uint32_t rhs = 0;
      if (!evaluateFuncExpr(expr->left(), port_masks, full_mask, lhs)
          || !evaluateFuncExpr(expr->right(), port_masks, full_mask, rhs)) {
        return false;
      }
      if (expr->op() == Op::and_) {
        result = lhs & rhs;
      } else if (expr->op() == Op::or_) {
        result = lhs | rhs;
      } else {
        result = lhs ^ rhs;
      }
      return true;
    }
  }
  return false;
}

std::optional<uint32_t> ShannonCellIndex::evaluatePortFunction(
    const sta::LibertyPort* out_port,
    const std::span<sta::LibertyPort* const> input_ports)
{
  const int num_inputs = static_cast<int>(input_ports.size());
  if (out_port == nullptr || num_inputs < 1
      || num_inputs > kMaxShannonConeGateInputs) {
    return std::nullopt;
  }
  const uint32_t mask = fullMask(num_inputs);
  std::array<std::pair<const sta::LibertyPort*, uint32_t>,
             kMaxShannonConeGateInputs>
      port_masks{};
  for (int i = 0; i < num_inputs; ++i) {
    port_masks[i] = {input_ports[i], kVarMasks[i]};
  }
  uint32_t truth_table = 0;
  if (!evaluateFuncExpr(out_port->function(),
                        std::span(port_masks).first(num_inputs),
                        mask,
                        truth_table)) {
    return std::nullopt;
  }
  return truth_table;
}

uint16_t ShannonCellIndex::canonicalizeTruthTable(
    const int num_inputs,
    const uint16_t truth_table,
    std::array<uint8_t, kMaxIndexedTruthTableInputs>& canon_to_orig)
{
  std::array<uint8_t, kMaxIndexedTruthTableInputs> perm = {0, 1, 2, 3};
  canon_to_orig = perm;
  if (num_inputs < 1 || num_inputs > kMaxIndexedTruthTableInputs) {
    return 0u;
  }
  const uint32_t mask = fullMask(num_inputs);
  const uint32_t orig_tt = static_cast<uint32_t>(truth_table) & mask;
  if (num_inputs == 1 || orig_tt == 0u || orig_tt == mask) {
    return static_cast<uint16_t>(orig_tt);
  }

  const uint32_t num_rows = 1u << static_cast<unsigned>(num_inputs);
  uint32_t best_tt = orig_tt;
  while (std::next_permutation(perm.begin(), perm.begin() + num_inputs)) {
    uint32_t permuted_tt = 0;
    for (uint32_t new_row = 0; new_row < num_rows; ++new_row) {
      uint32_t orig_row = 0;
      for (int j = 0; j < num_inputs; ++j) {
        if (((new_row >> static_cast<unsigned>(j)) & 1u) != 0u) {
          orig_row |= (1u << perm[j]);
        }
      }
      if (((orig_tt >> orig_row) & 1u) != 0u) {
        permuted_tt |= (1u << new_row);
      }
    }
    if (permuted_tt < best_tt) {
      best_tt = permuted_tt;
      canon_to_orig = perm;
    }
  }
  return static_cast<uint16_t>(best_tt);
}

void ShannonCellIndex::clear()
{
  built_ = false;
  built_block_ = nullptr;
  built_row_count_ = 0;
  built_first_row_site_ = nullptr;
  mux_cells_.clear();
  inv_mux_cells_.clear();
  func_cells_.clear();
  cell_info_.clear();
}

const ShannonCellInfo* ShannonCellIndex::findCellInfo(
    const sta::LibertyCell* cell) const
{
  const auto it = cell_info_.find(cell);
  return it != cell_info_.end() ? &it->second : nullptr;
}

void ShannonCellIndex::ensureBuilt(Resizer& resizer)
{
  sta::dbNetwork* network = resizer.dbNetwork();
  odb::dbBlock* block = network->block();
  const size_t row_count = block != nullptr ? block->getRows().size() : 0;
  const odb::dbSite* first_row_site
      = row_count > 0 ? (*block->getRows().begin())->getSite() : nullptr;
  if (built_ && built_block_ == block && built_row_count_ == row_count
      && built_first_row_site_ == first_row_site) {
    return;
  }

  clear();
  built_ = true;
  built_block_ = block;
  built_row_count_ = row_count;
  built_first_row_site_ = first_row_site;

  absl::flat_hash_set<const odb::dbSite*> row_sites;
  if (block != nullptr) {
    for (odb::dbRow* row : block->getRows()) {
      if (odb::dbSite* site = row->getSite();
          site != nullptr && site->getClass() != odb::dbSiteClass::PAD) {
        row_sites.insert(site);
      }
    }
  }

  // Track first-seen cell names in libertyLibraryIterator() order to match
  // Network::findLibertyCell() / Resizer::isLinkCell() in O(1) per cell.
  absl::flat_hash_set<std::string_view> seen_cell_names;
  std::unique_ptr<sta::LibertyLibraryIterator> lib_iter(
      network->libertyLibraryIterator());
  while (lib_iter->hasNext()) {
    sta::LibertyCellIterator cell_iter(lib_iter->next());
    while (cell_iter.hasNext()) {
      sta::LibertyCell* cell = cell_iter.next();
      if (!seen_cell_names.insert(cell->name()).second) {
        continue;
      }
      odb::dbMaster* master = combinationalCoreMaster(resizer, cell);
      if (master == nullptr) {
        continue;
      }
      const bool incompatible_site
          = !row_sites.empty() && !row_sites.contains(master->getSite());
      indexCell(resizer, cell, incompatible_site);
    }
  }

  const auto mux_key = [this](const ShannonMuxCell& mux) {
    return std::tuple(cell_info_.at(mux.cell).drive_resistance,
                      mux.cell->area(),
                      mux.sel_port->capacitance(),
                      std::string_view(mux.cell->name()));
  };
  for (auto* mux_list : {&mux_cells_, &inv_mux_cells_}) {
    std::ranges::sort(*mux_list, {}, mux_key);
  }
  const auto func_key = [](const FuncCell& func_cell) {
    return std::tuple(func_cell.drive_resistance,
                      func_cell.cell->area(),
                      std::string_view(func_cell.cell->name()));
  };
  for (auto& [key, variants] : func_cells_) {
    std::ranges::sort(variants, {}, func_key);
  }
}

void ShannonCellIndex::indexCell(Resizer& resizer,
                                 sta::LibertyCell* cell,
                                 const bool incompatible_site)
{
  auto info = extractCellInfo(resizer.dbNetwork(), cell);
  if (!info.has_value()) {
    return;
  }
  info->dont_use = resizer.dontUse(cell)
                   || resizer.getBufferUse(cell) == BufferUse::CLOCK
                   || incompatible_site;

  // Record cell_info_ even for dont_use/clock/incompatible-site/5-input cells
  // so existing cones containing them can still be extracted and replaced by
  // legal cells.
  cell_info_[cell] = *info;
  if (info->dont_use || info->num_inputs > kMaxIndexedTruthTableInputs) {
    return;
  }

  std::array<uint8_t, kMaxIndexedTruthTableInputs> canon_to_cell_idx{};
  const uint16_t canon_tt
      = canonicalizeTruthTable(info->num_inputs,
                               static_cast<uint16_t>(info->truth_table),
                               canon_to_cell_idx);

  FuncCell entry{
      .cell = cell,
      .out_port = info->out_port,
      .drive_resistance = info->drive_resistance,
  };
  for (int j = 0; j < info->num_inputs; ++j) {
    entry.canon_input_ports[j] = info->input_ports[canon_to_cell_idx[j]];
  }
  func_cells_[makeKey(info->num_inputs, canon_tt)].push_back(entry);

  if (info->num_inputs == 3
      && (canon_tt == kCanonMux2Tt || canon_tt == kCanonMux2iTt)) {
    const bool inverted = (canon_tt == kCanonMux2iTt);
    // MUX2 canon ports: [data1=0, data0=1, sel=2];
    // MUX2I canon ports: [sel=0, data0=1, data1=2].
    (inverted ? inv_mux_cells_ : mux_cells_)
        .push_back({
            .cell = cell,
            .data0_port = entry.canon_input_ports[1],
            .data1_port = entry.canon_input_ports[inverted ? 2 : 0],
            .sel_port = entry.canon_input_ports[inverted ? 0 : 2],
            .out_port = info->out_port,
        });
  }
}

std::optional<ShannonCellMatch> ShannonCellIndex::findCell(
    const int num_inputs,
    const uint16_t truth_table,
    const float target_drive_res,
    const bool prefer_smallest_area) const
{
  if (num_inputs < 1 || num_inputs > kMaxIndexedTruthTableInputs) {
    return std::nullopt;
  }

  std::array<uint8_t, kMaxIndexedTruthTableInputs> query_canon_to_orig{};
  const uint16_t canon_tt
      = canonicalizeTruthTable(num_inputs, truth_table, query_canon_to_orig);
  const auto it = func_cells_.find(makeKey(num_inputs, canon_tt));
  if (it == func_cells_.end()) {
    return std::nullopt;
  }

  const FuncCell* chosen
      = selectFuncVariant(it->second, target_drive_res, prefer_smallest_area);
  ShannonCellMatch match;
  match.cell = chosen->cell;
  match.out_port = chosen->out_port;
  match.num_inputs = num_inputs;
  for (int j = 0; j < num_inputs; ++j) {
    match.input_ports[query_canon_to_orig[j]] = chosen->canon_input_ports[j];
  }
  return match;
}

}  // namespace rsz

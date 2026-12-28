// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026-2026, The OpenROAD Authors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"

namespace odb {
class dbBlock;
class dbSite;
}  // namespace odb

namespace sta {
class FuncExpr;
class LibertyCell;
class LibertyPort;
}  // namespace sta

namespace rsz {

class Resizer;

// Maximum inputs for indexed canonical truth tables (1..4 inputs fit in
// uint16_t; 4! = 24 permutations).
inline constexpr int kMaxIndexedTruthTableInputs = 4;
// Maximum inputs for extracted cone gates (5-input cells like AO221/AOI221
// fit in uint32_t and collapse to <= 4 inputs once cofactored on the late net).
inline constexpr int kMaxShannonConeGateInputs = 5;

// Precomputed Liberty metadata for an eligible 1..5-input combinational cell,
// used for O(1) cone-extraction checks on the main thread.
struct ShannonCellInfo
{
  sta::LibertyPort* out_port{nullptr};
  std::array<sta::LibertyPort*, kMaxShannonConeGateInputs> input_ports{};
  int num_inputs{0};
  bool dont_use{false};
  float drive_resistance{0.0f};
  uint32_t truth_table{0};
};

// Precomputed Liberty metadata for a 2-to-1 MUX cell (inverting or not).
struct ShannonMuxCell
{
  sta::LibertyCell* cell{nullptr};
  sta::LibertyPort* data0_port{nullptr};
  sta::LibertyPort* data1_port{nullptr};
  sta::LibertyPort* sel_port{nullptr};
  sta::LibertyPort* out_port{nullptr};
};

// Lookup result pairing a matched cell with its query-order input ports.
struct ShannonCellMatch
{
  sta::LibertyCell* cell{nullptr};
  sta::LibertyPort* out_port{nullptr};
  std::array<sta::LibertyPort*, kMaxIndexedTruthTableInputs> input_ports{};
  int num_inputs{0};
};

// Immutable library index of 2-to-1 MUX cells and 1..4-input combinational
// cells keyed by canonical truth table. Built lazily on the main thread and
// safe for concurrent worker-thread reads.
class ShannonCellIndex
{
 public:
  void ensureBuilt(Resizer& resizer);
  void clear();
  bool isBuilt() const { return built_; }

  const std::vector<ShannonMuxCell>& muxCells() const { return mux_cells_; }
  const std::vector<ShannonMuxCell>& invMuxCells() const
  {
    return inv_mux_cells_;
  }

  // O(1) lookup of precomputed port/truth-table metadata for an eligible
  // 1..5-input combinational link cell (or nullptr if ineligible).
  const ShannonCellInfo* findCellInfo(const sta::LibertyCell* cell) const;

  // Finds a usable cell implementing `truth_table` over `num_inputs` (1..4)
  // inputs. When `prefer_smallest_area` is true, selects the smallest-area
  // variant (breaking ties by lower drive resistance); otherwise prefers drive
  // resistance close to `target_drive_res` (or median variant when <= 0).
  std::optional<ShannonCellMatch> findCell(int num_inputs,
                                           uint16_t truth_table,
                                           float target_drive_res = 0.0f,
                                           bool prefer_smallest_area
                                           = false) const;

  // Evaluates `expr` over 2^num_inputs rows in one bitwise pass.
  static bool evaluateFuncExpr(
      const sta::FuncExpr* expr,
      std::span<const std::pair<const sta::LibertyPort*, uint32_t>> port_masks,
      uint32_t full_mask,
      uint32_t& result);

  // Evaluates `out_port->function()` over `input_ports` (1..5 inputs) and
  // returns its truth table, or std::nullopt if unsupported.
  static std::optional<uint32_t> evaluatePortFunction(
      const sta::LibertyPort* out_port,
      std::span<sta::LibertyPort* const> input_ports);

  // Computes the canonical (lexicographically smallest) truth table under all
  // input permutations, along with the permutation `canon_to_orig[j]`.
  static uint16_t canonicalizeTruthTable(
      int num_inputs,
      uint16_t truth_table,
      std::array<uint8_t, kMaxIndexedTruthTableInputs>& canon_to_orig);

  // Truth-table bit masks: bit r corresponds to input assignment r, where
  // variable i is bit i of r.
  static uint32_t fullMask(int num_inputs);
  static uint32_t variableMask(int var_index, int num_inputs);

 private:
  // One usable combinational cell stored with its input ports pre-permuted
  // into canonical truth-table order.
  struct FuncCell
  {
    sta::LibertyCell* cell{nullptr};
    sta::LibertyPort* out_port{nullptr};
    std::array<sta::LibertyPort*, kMaxIndexedTruthTableInputs>
        canon_input_ports{};
    float drive_resistance{0.0f};
  };

  static const FuncCell* selectFuncVariant(
      const std::vector<FuncCell>& variants,
      float target_drive_res,
      bool prefer_smallest_area);

  void indexCell(Resizer& resizer,
                 sta::LibertyCell* cell,
                 bool incompatible_site);

  static uint32_t makeKey(int num_inputs, uint16_t canon_tt)
  {
    return (static_cast<uint32_t>(num_inputs) << 16)
           | static_cast<uint32_t>(canon_tt);
  }

  bool built_{false};
  const odb::dbBlock* built_block_{nullptr};
  size_t built_row_count_{0};
  const odb::dbSite* built_first_row_site_{nullptr};
  std::vector<ShannonMuxCell> mux_cells_;
  std::vector<ShannonMuxCell> inv_mux_cells_;
  absl::flat_hash_map<uint32_t, std::vector<FuncCell>> func_cells_;
  absl::flat_hash_map<const sta::LibertyCell*, ShannonCellInfo> cell_info_;
};

}  // namespace rsz

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Hierarchical naming utilities for L-IR paths, bus subscripts, and inferred
// register instance names.
//
// Uses OpenSTA/ODB's internal namespace (matching sta::verilogToSta() and
// odb::dbBlock::getBaseName()), not raw Verilog/SPEF/SDF syntax. Path segments
// are joined by kHierSeparator ('/'). Within each local identifier, '/', '\',
// '[', and ']' are escaped with kNameEscape ('\') so literal brackets stay
// distinct from unescaped trailing bus subscripts (e.g. "u0/q[3]"). This holds
// for all names, port names included. Importers strip input syntax delimiters
// (e.g. Verilog's leading '\' and trailing space) and escape each logical
// identifier once; hierarchy flattening joins escaped paths with '/'; external
// writers convert to target syntax on output.

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "syn/lir/BitRange.h"

namespace syn::lir {

inline constexpr char kHierSeparator = '/';
inline constexpr char kNameEscape = '\\';
inline constexpr std::string_view kDefaultRegNameTemplate = "%s_reg%s";

// Escapes kHierSeparator ('/'), kNameEscape ('\'), '[', and ']' in a single
// local identifier `name` (not an already-joined hierarchical path).
std::string escapeName(std::string_view name);
// Undoes escapeName(). Needed only to look up names in a source that does not
// escape them (LEF pins, RTL symbols).
std::string unescapeName(std::string_view name);
// Appends escapeName(name) to `path`.
void appendEscapedName(std::string& path, std::string_view name);
// Splits `path` on unescaped '/' and unescapes each segment (including
// appended bus subscripts like `[0]`). An empty path has no segments; a
// trailing escape is kept literally.
std::vector<std::string> splitPath(std::string_view path);
// Returns the leaf segment after the last unescaped kHierSeparator, or `path`
// if there is no unescaped separator (still escaped).
std::string_view leafName(std::string_view path);
// Returns the offset of a trailing unescaped bus subscript `[[-]<digits>]`
// after a non-empty base name, or nullopt if none is present. The index must
// fit in a signed 32-bit integer with no leading zeros (other than `"0"`) and
// no `"-0"`.
std::optional<size_t> findValidTrailingBusBracket(std::string_view name);
// Formats an inferred register instance name by applying `reg_template` to the
// leaf base of `q_name`, preserving parent paths and trailing bus subscripts.
// Up to two "%s" placeholders map to (leaf base, trailing subscripts); a
// template with no "%s" is inserted between base and subscripts. Literal
// template segments are escaped via appendEscapedName(). When a 1-bit declared
// `range` is provided, appends `[range->bitIndex(0)]` after any existing
// trailing subscripts (matching ODB export and piecewise naming).
std::string formatRegInstName(std::string_view q_name,
                              std::string_view reg_template
                              = kDefaultRegNameTemplate,
                              std::optional<BitRange> range = std::nullopt);

}  // namespace syn::lir

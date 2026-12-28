// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Value types for L-IR bidirectional and tri-state nets, module ports, and
// child instance pin attachments (Op::kTriNet / Op::kTriDrive).

#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "syn/lir/BitRange.h"
#include "syn/lir/Ids.h"

namespace syn::lir {

// Resolution kind of a multi-driver or bidirectional net (Op::kTriNet).
enum class TriNetKind : uint8_t
{
  kTri,   // wire/tri: agreeing drivers win, 0 vs 1 is x, undriven floats (z)
  kTri0,  // tri0 / pulldown: resistive 0 when all drivers are off
  kTri1,  // tri1 / pullup: resistive 1 when all drivers are off
  kWand,  // wand / triand: wired-AND of active drivers (0 dominates 1)
  kWor,   // wor / trior: wired-OR of active drivers (1 dominates 0)
};

constexpr std::string_view triNetKindName(TriNetKind kind)
{
  switch (kind) {
    case TriNetKind::kTri:
      return "tri";
    case TriNetKind::kTri0:
      return "tri0";
    case TriNetKind::kTri1:
      return "tri1";
    case TriNetKind::kWand:
      return "wand";
    case TriNetKind::kWor:
      return "wor";
  }
  return "?";
}

// The kind of the net that results when a child is inlined and a TriPin joins
// two kTriNets. kTri takes the other kind; two different other kinds give
// std::nullopt. checkWellFormed() does not compare the kinds of a TriPin and
// its port.
constexpr std::optional<TriNetKind> mergeTriNetKind(TriNetKind a, TriNetKind b)
{
  if (a == TriNetKind::kTri) {
    return b;
  }
  if (b == TriNetKind::kTri || a == b) {
    return a;
  }
  return std::nullopt;
}

// Direction of a bidirectional or tristate port/pin on a module or cell.
enum class TriPortDir : uint8_t
{
  kInout,           // bidirectional port/pin (SV inout; Liberty inout)
  kTristateOutput,  // output-only tristate port/pin (Liberty three_state)
};

// A bidirectional or tristate module port backed by an Op::kTriNet object.
struct TriPort
{
  ObjId net;                            // live Op::kTriNet ObjId
  NameId name;                          // port name
  TriPortDir dir = TriPortDir::kInout;  // kInout or kTristateOutput
  std::optional<BitRange> range;        // declared RTL bit range, if explicit

  bool operator==(const TriPort&) const = default;
};
static_assert(sizeof(TriPort) == 2 * sizeof(ObjIndex) + 16,
              "TriPort must stay 24 bytes (32 with 64-bit object ids)");

// Connection between an Op::kInst child's TriPort (`pin`) and a live
// Op::kTriNet in the parent module. Stored in Module::triPins() sorted by
// (owner, pin, pin_lsb).
struct TriPin
{
  ObjId owner;          // strictly Op::kInst
  ObjId net;            // live Op::kTriNet ObjId in this module
  int32_t pin = 0;      // index into child.triPorts()
  int32_t net_lsb = 0;  // starting bit on `net`
  int32_t pin_lsb = 0;  // starting bit on child's TriPort `pin`
  int32_t width = 0;    // slice width (> 0)

  bool operator==(const TriPin&) const = default;
};
static_assert(sizeof(TriPin) == 2 * sizeof(ObjIndex) + 16,
              "TriPin must stay 24 bytes (32 with 64-bit object ids)");

// Canonical sort order of Module::triPins(): by (owner, pin, pin_lsb).
inline bool triPinLess(const TriPin& a, const TriPin& b)
{
  if (a.owner != b.owner) {
    return a.owner.value() < b.owner.value();
  }
  if (a.pin != b.pin) {
    return a.pin < b.pin;
  }
  return a.pin_lsb < b.pin_lsb;
}

}  // namespace syn::lir

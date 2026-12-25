// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Per-object optimization restrictions (instance and net attributes).
// Enforced by Editor, validated by checkWellFormed(), and preserved across
// ModuleBuilder and compaction; passes should query the permission predicates.

#pragma once

#include <cstdint>
#include <type_traits>

#include "syn/utils/Checksum.h"

namespace syn::lir {

// Which optimizations may cross the ports of an instance, from least to most
// restrictive.
enum class BoundaryOpt : uint8_t
{
  // Every boundary optimization is allowed (the default).
  kFull = 0,
  // Only constants may cross the ports, so the instance may be specialized
  // for constant inputs. No port removal or merging, no inverter pushing, no
  // logic or register moves across.
  kConstOnly = 1,
  // Nothing crosses and the ports stay as they are (e.g. UPF elements).
  kNone = 2,
};

// Orthogonal per-object restriction flags:
//   - Instance attributes (valid only on isInstanceOp(op)): dontTouch,
//     sizeOnly, isConstrained, keepHierarchy/boundaryOpt (kInst only).
//   - Net attributes: keepValue/frozen/frozenLocked when
//     Module::driverCarriesNetProtection holds (width > 0; kBuf cannot be
//     frozenLocked) or relayed onto a kLoopOut from its kLoopIn's driver;
//     pinsFrozen on live non-kFan readers of frozenLocked drivers.
//
// Passes should query the edit-permission predicates (canRemove, canResize,
// ...) rather than raw attribute bits.
class ObjAttributes
{
 public:
  constexpr ObjAttributes() = default;

  // Instance attributes (valid only on isInstanceOp(op)).
  // Never removed, replaced, rewired, renamed or resized.
  constexpr bool dontTouch() const { return dont_touch_; }
  // Explicit sizing lock: only the library cell or register class may change,
  // within its family of equivalent cells. Enforces the same Editor rules as
  // isConstrained().
  constexpr bool sizeOnly() const { return size_only_; }
  // Timing-constrained instance: same Editor permissions as sizeOnly()
  // (resizing allowed; instance name and fanins fixed); kept separate for
  // constraint provenance. Does not anchor its output-0 net name.
  constexpr bool isConstrained() const { return constrained_; }
  // kInst only: the instance is never inlined (may still be rewired or
  // removed). Any non-kFull boundaryOpt() implies keepHierarchy().
  constexpr bool keepHierarchy() const { return keep_hierarchy_; }
  // kInst only: which optimizations may cross the instance's ports.
  constexpr BoundaryOpt boundaryOpt() const { return boundary_opt_; }

  // Net attributes.
  // Net value must stay: never removed or replaced, and its readers keep it
  // as driver. Its fanin cone may change, and it may gain readers.
  constexpr bool keepValue() const { return keep_value_; }
  // Do-not-touch net: never removed, replaced, or renamed, and readers do not
  // disconnect. Unlocked during RTL lowering (`canAddReader()` is true); locked
  // per net by Editor::lockFrozenNets() (see frozenLocked() / pinsFrozen()).
  constexpr bool frozen() const { return frozen_; }
  // Per-net fanout-membership lock (implies `frozen()`, invalid on Op::kBuf):
  // `canAddReader()` becomes false and live non-kFan readers carry
  // `pinsFrozen()` (set by Editor::lockFrozenNets() or gate-level import).
  constexpr bool frozenLocked() const { return frozen_locked_; }
  // Reader-side witness: true iff this live non-kFan object reads at least one
  // `frozenLocked()` driver. Folded into `canRemove()` so passes skip locked
  // readers automatically; non-frozen fanins may still rewire.
  constexpr bool pinsFrozen() const { return pins_frozen_; }

  // Setters return *this, so attributes chain:
  //   ObjAttributes().setSizeOnly().setConstrained()
  constexpr ObjAttributes& setDontTouch(bool on = true);
  constexpr ObjAttributes& setSizeOnly(bool on = true);
  constexpr ObjAttributes& setConstrained(bool on = true);
  // On: keeps any boundary restriction. Off: makes the instance inlinable and
  // resets boundaryOpt() to kFull.
  constexpr ObjAttributes& setKeepHierarchy(bool on = true);
  // Any non-kFull level also sets keepHierarchy(); kFull lowers a restricted
  // instance to kept (leaving keepHierarchy() unchanged).
  constexpr ObjAttributes& setBoundaryOpt(BoundaryOpt level);
  constexpr ObjAttributes& setKeepValue(bool on = true);
  // On: marks the net frozen (leaving frozenLocked() unchanged). Off: clears
  // both frozen() and frozenLocked().
  constexpr ObjAttributes& setFrozen(bool on = true);
  // On: locks fanout membership and also sets frozen(). Off: unlocks the net
  // while leaving frozen() unchanged.
  constexpr ObjAttributes& setFrozenLocked(bool on = true);
  constexpr ObjAttributes& setPinsFrozen(bool on = true);

  // Category queries and projections.
  constexpr bool hasInstanceAttrs() const;
  // True if keepValue() or frozen() (including frozenLocked()) is set.
  constexpr bool hasNetProtection() const;
  constexpr bool hasNetAttrs() const;
  constexpr ObjAttributes instanceAttrs() const;
  // Projection keeping only driver-side net protection bits (keepValue(),
  // frozen(), frozenLocked()); drops instance attrs and reader-side
  // pinsFrozen().
  constexpr ObjAttributes netProtectionAttrs() const;
  constexpr ObjAttributes netAttrs() const;
  constexpr bool any() const { return hasInstanceAttrs() || hasNetAttrs(); }

  // Edit permission predicates.
  // May be removed or replaced.
  constexpr bool canRemove() const;
  // Readers may move to another driver; checks driver net protection only
  // (never driver instance dontTouch()).
  constexpr bool canMoveReadersOff() const;
  // New readers may connect to this driver (false when frozenLocked()).
  constexpr bool canAddReader() const { return !frozen_locked_; }
  // Fanins (and data other than the library cell or register class) may change.
  // Non-frozen fanins may rewire even with pinsFrozen(); frozen slots stay
  // connected.
  constexpr bool canRestructure() const;
  // Library cell (kCell) or register class (kRegOut) may change.
  constexpr bool canResize() const { return !dont_touch_; }
  // True if keepValue() or frozen() anchors the net (never instance-only
  // isConstrained()).
  constexpr bool netAnchored() const;
  // Instance name may change.
  constexpr bool canRenameInst() const { return canRestructure(); }
  // Net name may change.
  constexpr bool canRenameNet() const { return !netAnchored(); }

  // Adds the attributes of `other` (the stricter boundary level wins).
  constexpr ObjAttributes& operator|=(const ObjAttributes& other);
  constexpr bool operator==(const ObjAttributes&) const = default;

  // Deterministic checksum of the attributes (0 if none are set).
  constexpr uint64_t checksum() const;

 private:
  // Byte 0: boolean flags (all 8 bits used; frozen_locked_ implies frozen_).
  bool dont_touch_ : 1 = false;
  bool size_only_ : 1 = false;
  bool constrained_ : 1 = false;
  bool keep_hierarchy_ : 1 = false;
  bool keep_value_ : 1 = false;
  bool frozen_ : 1 = false;
  bool frozen_locked_ : 1 = false;
  bool pins_frozen_ : 1 = false;
  // Byte 1: boundary optimization level (kFull unless keep_hierarchy_ is true)
  // and reserved bits (always 0).
  BoundaryOpt boundary_opt_ : 2 = BoundaryOpt::kFull;
  uint8_t reserved_ : 6 = 0;
};

static_assert(sizeof(ObjAttributes) == 2, "ObjAttributes must stay two bytes");
static_assert(std::is_trivially_copyable_v<ObjAttributes>);

// True when a kLoopOut/kLoopIn pair's attributes are valid for `driver`, the
// attributes of the net that drives the pair, found by looking through other
// loop pairs: `loop_out` carries only net protection subsumed by `driver` with
// matching frozenLocked(), and `loop_in` carries pinsFrozen() iff `driver` is
// frozenLocked() (and no other attributes).
constexpr bool isValidLoopPairAttrs(ObjAttributes loop_out,
                                    ObjAttributes loop_in,
                                    ObjAttributes driver);

// Inline definitions.

constexpr ObjAttributes& ObjAttributes::setDontTouch(bool on)
{
  dont_touch_ = on;
  return *this;
}

constexpr ObjAttributes& ObjAttributes::setSizeOnly(bool on)
{
  size_only_ = on;
  return *this;
}

constexpr ObjAttributes& ObjAttributes::setConstrained(bool on)
{
  constrained_ = on;
  return *this;
}

constexpr ObjAttributes& ObjAttributes::setKeepHierarchy(bool on)
{
  keep_hierarchy_ = on;
  if (!on) {
    boundary_opt_ = BoundaryOpt::kFull;
  }
  return *this;
}

constexpr ObjAttributes& ObjAttributes::setBoundaryOpt(BoundaryOpt level)
{
  boundary_opt_ = level;
  if (level != BoundaryOpt::kFull) {
    keep_hierarchy_ = true;
  }
  return *this;
}

constexpr ObjAttributes& ObjAttributes::setKeepValue(bool on)
{
  keep_value_ = on;
  return *this;
}

constexpr ObjAttributes& ObjAttributes::setFrozen(bool on)
{
  frozen_ = on;
  if (!on) {
    frozen_locked_ = false;
  }
  return *this;
}

constexpr ObjAttributes& ObjAttributes::setFrozenLocked(bool on)
{
  frozen_locked_ = on;
  if (on) {
    frozen_ = true;
  }
  return *this;
}

constexpr ObjAttributes& ObjAttributes::setPinsFrozen(bool on)
{
  pins_frozen_ = on;
  return *this;
}

constexpr bool ObjAttributes::hasInstanceAttrs() const
{
  return dont_touch_ || size_only_ || constrained_ || keep_hierarchy_;
}

constexpr bool ObjAttributes::hasNetProtection() const
{
  return keep_value_ || frozen_;
}

constexpr bool ObjAttributes::hasNetAttrs() const
{
  return hasNetProtection() || pins_frozen_;
}

constexpr ObjAttributes ObjAttributes::instanceAttrs() const
{
  ObjAttributes out;
  out.dont_touch_ = dont_touch_;
  out.size_only_ = size_only_;
  out.constrained_ = constrained_;
  out.keep_hierarchy_ = keep_hierarchy_;
  out.boundary_opt_ = boundary_opt_;
  return out;
}

constexpr ObjAttributes ObjAttributes::netProtectionAttrs() const
{
  ObjAttributes out;
  out.keep_value_ = keep_value_;
  out.frozen_ = frozen_;
  out.frozen_locked_ = frozen_locked_;
  return out;
}

constexpr ObjAttributes ObjAttributes::netAttrs() const
{
  ObjAttributes out;
  out.keep_value_ = keep_value_;
  out.frozen_ = frozen_;
  out.frozen_locked_ = frozen_locked_;
  out.pins_frozen_ = pins_frozen_;
  return out;
}

constexpr bool ObjAttributes::canRemove() const
{
  return canRestructure() && !hasNetAttrs();
}

constexpr bool ObjAttributes::canMoveReadersOff() const
{
  return !hasNetProtection();
}

constexpr bool ObjAttributes::canRestructure() const
{
  return !dont_touch_ && !size_only_ && !constrained_;
}

constexpr bool ObjAttributes::netAnchored() const
{
  return hasNetProtection();
}

constexpr ObjAttributes& ObjAttributes::operator|=(const ObjAttributes& other)
{
  dont_touch_ = dont_touch_ || other.dont_touch_;
  size_only_ = size_only_ || other.size_only_;
  constrained_ = constrained_ || other.constrained_;
  keep_hierarchy_ = keep_hierarchy_ || other.keep_hierarchy_;
  boundary_opt_ = boundary_opt_ > other.boundary_opt_ ? boundary_opt_
                                                      : other.boundary_opt_;
  keep_value_ = keep_value_ || other.keep_value_;
  frozen_ = frozen_ || other.frozen_;
  frozen_locked_ = frozen_locked_ || other.frozen_locked_;
  pins_frozen_ = pins_frozen_ || other.pins_frozen_;
  return *this;
}

constexpr uint64_t ObjAttributes::checksum() const
{
  if (!any()) {
    return 0;
  }
  const uint64_t bits
      = (dont_touch_ ? 1ULL << 0u : 0ULL) | (size_only_ ? 1ULL << 1u : 0ULL)
        | (constrained_ ? 1ULL << 2u : 0ULL) | (keep_value_ ? 1ULL << 3u : 0ULL)
        | (keep_hierarchy_ ? 1ULL << 4u : 0ULL)
        | (static_cast<uint64_t>(boundary_opt_) << 5u)
        | (frozen_ ? 1ULL << 7u : 0ULL) | (frozen_locked_ ? 1ULL << 8u : 0ULL)
        | (pins_frozen_ ? 1ULL << 9u : 0ULL);
  return checksumCombine(kChecksumSeed, bits);
}

constexpr bool isValidLoopPairAttrs(ObjAttributes loop_out,
                                    ObjAttributes loop_in,
                                    ObjAttributes driver)
{
  if (loop_out != loop_out.netProtectionAttrs()
      || loop_out.frozenLocked() != driver.frozenLocked()
      || (loop_out.frozen() && !driver.frozen())
      || (loop_out.keepValue() && !driver.hasNetProtection())) {
    return false;
  }
  const ObjAttributes expected_in = driver.frozenLocked()
                                        ? ObjAttributes().setPinsFrozen()
                                        : ObjAttributes();
  return loop_in == expected_in;
}

}  // namespace syn::lir

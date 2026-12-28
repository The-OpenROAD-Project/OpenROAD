// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// L-IR object operations, stored by name in .lir (the enum order is free;
// kNumOps stays last). The set is canonical: importers lower sugar (Xnor,
// Nand/Nor/Xnor reductions, Ne, Gt, Ge, Le, logical ops, unary plus, Bwmux).
//  - Control fanins come first: Mux = [sel, when_one, when_zero]. Concat,
//    packed alternatives and truth tables are LSB-first.
//  - Signedness is encoded in the op itself (kZext/kSext, kLshr/kAshr,
//    kUlt/kSlt, kUdiv/kSdiv, kUmod/kSmod, kUmul/kSmul, kUpow/kSpow).
//  - Operands of bitwise, Add/Sub/Neg, Udiv/Sdiv/Umod/Smod and the muxes have
//    the result width (extension is an explicit kZext/kSext); Umul/Smul and
//    Upow/Spow operands keep their native widths and produce the low W bits
//    (W = object width, mod 2^W) of the exact unsigned/two's-complement
//    result; Eq/Ult/Slt operands have equal widths and a 1-bit result. Shift
//    amounts are unsigned.
//  - x holds both unknowns and RTL output don't-cares ('x); input wildcards
//    (casez, casex, ==?) lower to masked comparisons at import. Passes treat
//    each x bit as an independent unknown by default and refine x only when
//    opted in (never for kUndriven). The gate generators give the x results
//    below a fixed value.
//  - kInst has width 0 and every output is a kFan; kCell and kRegOut are
//    output 0 (Q) themselves, other outputs kFans. A kFan's fanin 0 is its
//    owner (fanOwner()); its data is the child port, cell pin or
//    RegOutput it carries (fanOutput()).
//  - State pairs (kRegOut/kRegIn, kLoopOut/kLoopIn) link through stateIn()
//    and stateOut(), not fanins; the input halves are never read.

#pragma once

#include <cstdint>
#include <string_view>

namespace syn::lir {

// Unless noted below, width is the result bit-width (> 0) and data is 0.
enum class Op : uint8_t
{
  // Structure.
  kPi,         // module input; 0 fanins, data = port index
  kPo,         // module output; fanin[0] = driver, data = port index
  kConst,      // 3-state constant (0, 1, x); 0 fanins, inline or pooled ConstId
  kUndriven,   // unconnected net; 0 fanins, opaque (never refined)
  kBuf,        // opaque net anchor (keep_value/frozen); fanin[0] = driver
  kSlice,      // bit slice fanin[0][lsb +: width]; data = lsb
  kConcat,     // LSB-first concatenation (>= 2 fanins); width = sum of fanins
  kReplicate,  // repeats fanin[0] count times; data = count (> 0)
  kZext,       // zero-extension of fanin[0]; width > width(fanin[0])
  kSext,       // sign-extension of fanin[0]; width > width(fanin[0])
  kInst,       // child module instance; width = 0, fanins = child PIs,
               // data = ModId
  kFan,        // secondary output of an owner; fanin[0] = owner,
               // data = port index, cell pin, or RegOutput

  // State. Each state element is an (Out, In) pair; Out has 0 fanins,
  // breaking cycles.
  kRegOut,  // register output (Q); data = RegClassId
  kRegIn,   // register input (sink); fanins in RegPinType or cell pin order,
            // data = kRegOut
  // Stateless wire cut breaking a combinational cycle (inserted by
  // ModuleBuilder).
  kLoopOut,  // loop output; 0 fanins
  kLoopIn,   // loop input (sink); fanin[0] = driver (same width),
             // data = kLoopOut
  // Reserved for memories (not implemented).
  kMemOut,
  kMemIn,
  kMemRead,
  kMemWrite,

  // Bitwise (all fanins have the result width; kAnd/kOr/kXor take >= 2).
  kNot,
  kAnd,
  kOr,
  kXor,

  // Selection.
  kMux,  // 2-to-1 mux; fanins = [sel(1), when_one, when_zero]
  // Priority/one-hot mux; fanins = [sel(n), alts(n*width), default(width)].
  // All-0 select gives default; multi-hot gives x (gate generators: OR of
  // selected alternatives).
  kPmux,
  kBmux,  // binary mux; fanins = [sel(s), alts((1<<s)*width)]
  // Demultiplexer; fanins = [sel(s), a], width = width(a) << s,
  // slot i = (sel == i) ? a : 0.
  kDemux,

  // Arithmetic. Fanins have the result width except kUmul/kSmul and
  // kUpow/kSpow, which keep native operand widths and return the low `width`
  // bits (mod 2^width).
  kNeg,   // two's-complement negation
  kAdd,   // addition
  kSub,   // subtraction
  kUmul,  // unsigned multiplication
  kSmul,  // signed multiplication
  // Truncating division; divide by 0 gives x (gate generators: all ones).
  kUdiv,  // unsigned division
  kSdiv,  // signed division
  // Modulo (sign of dividend); modulo by 0 gives x (gate generators: dividend).
  kUmod,  // unsigned modulo
  kSmod,  // signed modulo
  // Power base ** exp (fanins = [base, exp]). exp == 0 gives 1; for kSpow,
  // exp < 0 gives 0 for |base| > 1, 1 for base 1, +-1 by exp parity for
  // base -1, and x for base 0 (gate generators: 0).
  kUpow,  // unsigned power
  kSpow,  // signed power

  // Comparison (equal-width operands, width = 1).
  kEq,   // equality (a == b)
  kUlt,  // unsigned less-than (a < b)
  kSlt,  // signed less-than (a < b)

  // Shifts (fanins = [a, amount], width = width(a); amount is unsigned).
  kShl,   // left shift (zero fill)
  kLshr,  // logical right shift (zero fill)
  kAshr,  // arithmetic right shift (sign-bit fill)
  // Right shift with x fill (variable part-select); any x in amount gives
  // all x (gate generators: 0 fill).
  kShiftx,

  // Reductions (1 fanin, width = 1).
  kReduceAnd,
  kReduceOr,
  kReduceXor,

  // Mapped (width = 1, all fanins 1-bit).
  kLut,   // lookup table; fanin[0] = I0, data = truth-table ConstId
  kCell,  // Mapped cell (output 0 on owner); data = LibCellId

  // Tri-state.
  kTriNet,    // multi-driver/bidirectional net (source); 0 fanins,
              // data = TriNetKind
  kTriDrive,  // conditional driver (sink); fanins = [en, d] (same width),
              // data = target kTriNet

  kNumOps,  // must stay last
};

inline constexpr int kNumOps = static_cast<int>(Op::kNumOps);

// Returns the lower-case name used by the .lir format ("and", "reg_out",
// ...), or "?" for out-of-range values.
std::string_view opName(Op op);

// State halves: the output starts a value and the input ends it, which cuts
// combinational paths. A loop pair is a state pair but holds no value: use
// isStorageOut() for flopped values and loopPairDriver() (Traversal.h) to read
// through a loop pair.
constexpr bool isStateOut(Op op)
{
  return op == Op::kRegOut || op == Op::kLoopOut || op == Op::kMemOut;
}

constexpr bool isStateIn(Op op)
{
  return op == Op::kRegIn || op == Op::kLoopIn || op == Op::kMemIn;
}

// State outputs whose value is stored: registers and memories.
constexpr bool isStorageOut(Op op)
{
  return op == Op::kRegOut || op == Op::kMemOut;
}

constexpr bool isLoopPair(Op op)
{
  return op == Op::kLoopOut || op == Op::kLoopIn;
}

// Ops that only move bits: every result bit is a bit of a fanin or a
// constant 0 (kZext). Excludes opaque Op::kBuf. See Wiring.h.
constexpr bool isWiring(Op op)
{
  return op == Op::kSlice || op == Op::kConcat || op == Op::kReplicate
         || op == Op::kZext || op == Op::kSext;
}

// Instance ops eligible for instance names and instance attributes.
constexpr bool isInstanceOp(Op op)
{
  return op == Op::kInst || op == Op::kCell || op == Op::kRegOut
         || op == Op::kLut;
}

// Ops whose driver can carry net protection (keep_value / frozen) directly:
// surviving structural drivers (kPi, kTriNet, kRegOut, kCell, kFan) and
// Op::kBuf anchors. Excludes combinational/wiring ops, constants, kLut, and
// kLoopOut (which only relays its driver's protection). For Op::kFan, call
// Module::driverCarriesNetProtection(ObjId) to exclude generic register
// QN/scan-out fans.
constexpr bool driverCarriesNetProtection(Op op)
{
  return op == Op::kPi || op == Op::kTriNet || op == Op::kRegOut
         || op == Op::kCell || op == Op::kFan || op == Op::kBuf;
}

// Kinds whose enum value is reserved but which no code may create yet.
constexpr bool isReserved(Op op)
{
  return op == Op::kMemOut || op == Op::kMemIn || op == Op::kMemRead
         || op == Op::kMemWrite;
}

// Ops that only read values. Nothing can read them.
constexpr bool isSink(Op op)
{
  return op == Op::kPo || op == Op::kTriDrive || isStateIn(op);
}

// Ops whose net an alias (merge or plain Op::kBuf bypass) may name. Ports and
// tri-state nets keep their own names; instances, constants, undriven values,
// loop pairs, sinks, reserved ops, and kRegOut return false (callers that
// intentionally preserve register identity, such as kRegOut -> kRegOut merges
// or plain kBuf bypasses, handle Op::kRegOut explicitly).
constexpr bool aliasMayNameNet(Op to_op)
{
  switch (to_op) {
    case Op::kPi:
    case Op::kPo:
    case Op::kInst:
    case Op::kConst:
    case Op::kUndriven:
    case Op::kRegOut:
    case Op::kLoopOut:
    case Op::kTriNet:
    case Op::kTriDrive:
      return false;
    default:
      return static_cast<int>(to_op) < kNumOps && !isStateIn(to_op)
             && !isReserved(to_op);
  }
}

// Signedness argument for value-resizing utilities and signed/unsigned helpers.
enum class Signedness : uint8_t
{
  kUnsigned,
  kSigned,
};

// Ops with signed / arithmetic semantics (sign-extending or two's complement).
constexpr bool isSignedOp(Op op)
{
  return op == Op::kSext || op == Op::kSlt || op == Op::kSdiv || op == Op::kSmod
         || op == Op::kSmul || op == Op::kAshr || op == Op::kSpow;
}

constexpr Signedness signednessOf(Op op)
{
  return isSignedOp(op) ? Signedness::kSigned : Signedness::kUnsigned;
}

}  // namespace syn::lir

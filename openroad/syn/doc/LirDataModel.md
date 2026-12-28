# L-IR Data Model

**L-IR** (`namespace syn::lir`, under `openroad/syn/src/lir/`) is OpenROAD's word-level, hierarchical intermediate representation for synthesis.

This document describes the **data model**: how designs and modules are stored in memory, the semantics of objects, constants, registers, hierarchy, and tri-state nets, the construction and editing APIs, the concurrency model, and the invariants enforced by the structural verifier. Synthesis passes, frontends, and external engine bridges are documented separately.

---

## Table of Contents

1. [Design Goals and Scope](#1-design-goals-and-scope)
2. [Architecture Overview](#2-architecture-overview)
3. [Handles, Scale, and Determinism](#3-handles-scale-and-determinism)
4. [Design and Concurrency Model](#4-design-and-concurrency-model)
5. [Module Storage and Object Layout](#5-module-storage-and-object-layout)
6. [Operations, Constants, and Wiring](#6-operations-constants-and-wiring)
7. [Registers and Library Cell Binding](#7-registers-and-library-cell-binding)
8. [Hierarchy, Multi-Output Objects, and Operator Modules](#8-hierarchy-multi-output-objects-and-operator-modules)
9. [Tri-State and Bidirectional Nets](#9-tri-state-and-bidirectional-nets)
10. [Naming, Provenance, Attributes, and Constraints](#10-naming-provenance-attributes-and-constraints)
11. [Building, Editing, Querying, and Verifying Modules](#11-building-editing-querying-and-verifying-modules)
12. [Key Design Trade-Offs](#12-key-design-trade-offs)

---

## 1. Design Goals and Scope

L-IR is designed to serve as a single synthesis IR inside OpenROAD rather than translating between separate representations for word-level RTL, generic gates, and mapped standard cells:

1. **Word-level and hierarchical.** Multi-bit operators retain their widths and semantics until lowered; module hierarchy survives until a pass explicitly flattens or ungroups it.
2. **Unified from elaboration to mapped netlist.** Word-level operators, generic registers with arbitrary control pins, black-box instances, and mapped library cells coexist in the same `Module`.
3. **Compact and cache-friendly at multi-million-object scale.** Hot graph data lives in contiguous flat vectors with a fixed 16-byte object record and zero per-object heap allocations; cold metadata pays zero bytes when unused.
4. **Module-level parallelism with deterministic outputs.** Independent threads can read and edit distinct modules concurrently with lock-free reads of design-wide pools, while producing identical results regardless of thread scheduling.
5. **First-class incremental editing and verification.** In-place edits preserve object IDs, enforce constraint/attribute guards, and are checked for preservation of data model invariants (`checkWellFormed`).
6. **Tight OpenROAD integration.** Mapped cells and registers bind directly to OpenSTA `sta::LibertyCell` objects, hierarchical naming matches OpenSTA's defaults, and mapped netlists export cleanly to OpenDB.

**Out of scope for the core data model (`openroad/syn/src/lir/`):**
* `openroad/syn/src/lir/` has no dependency on `odb` or optimization passes (`openroad/syn/src/opt/`).
* Timing constraints and arrival/required times stay in OpenSTA (`sta::Sdc`); L-IR stores only the structural attributes and naming metadata that passes must respect.
* Memory operations (`kMemOut`, `kMemIn`, `kMemRead`, `kMemWrite`) have reserved `Op` enumerators; full memory semantics are deferred.
* Placement and parasitic data are not stored in the core object records.

---

## 2. Architecture Overview

A `Design` owns a table of `Module` instances and four design-wide pools (`NameInterner`, `ConstPool`, `OperatorPool`, `LibCellTable`). Each `Module` is a flat array of **objects** (`ObjRecord`), backed by a contiguous fanin arena, a per-module `RegClassPool`, and sparse/adaptive side tables for cold metadata.

```mermaid
flowchart TB
  subgraph Design["Design (syn::lir::Design)"]
    direction LR
    Pools["Design-Wide Pools<br/>(TableMode: kReadOnly / kExclusiveWrite / kConcurrentWrite)<br/>• NameInterner (NameId)<br/>• ConstPool (ConstId)<br/>• OperatorPool (OpSpecId + impl cache)<br/>• LibCellTable (LibCellId)"]
    ModTable["Module Table (ModId → unique_ptr&lt;Module&gt;)"]
  end

  ModTable --> Module

  subgraph Module["Module (one owner thread at a time)"]
    direction TB
    Hot["Hot Graph Data<br/>• objs_: vector&lt;ObjRecord&gt; (16 B / object)<br/>• fanins_: vector&lt;ObjId&gt; (4 B / slot arena)<br/>• inputs_ / outputs_ (port order)"]
    RegPool["Per-Module Pool<br/>• reg_classes_: RegClassPool (RegClassId)"]
    Cold["Cold / Adaptive Side Tables (0 B when unused)<br/>• net_names_, inst_names_, obj_locs_ (SparseDenseMap)<br/>• bit_ranges_, obj_attrs_ (flat_hash_map)<br/>• tri_ports_, tri_pins_ (vector)"]
  end
```

### Fundamental Concepts

* **Object = value (no separate net or pin objects).** Every value-producing object's `ObjId` *is* the net it drives. Single-driver nets have exactly one driver object; multi-driver and bidirectional nets are represented structurally via `Op::kTriNet` and `Op::kTriDrive`.
* **Derived fanouts.** `Module` stores fanins for each node. Fanout lists are derived data maintained by either `Editor` or `FanoutIndex` depending on use case.
* **Topological order is the fast path.** Every module tracks `isOrdered()` (every fanin has a smaller `ObjId` than its reader), allowing passes to sweep the object array linearly with no stack or traversal order array.
* **Cycle-free combinational graph.** Every combinational cycle is cut either by a register pair (`kRegOut` / `kRegIn`) or by a stateless loop-breaker pair (`kLoopOut` / `kLoopIn`).
* **Two mutation paths.** `ModuleBuilder` constructs or rebuilds a module from scratch in topological order; `Editor` modifies an existing module in place.

### Header Map (`openroad/syn/src/lir/`)

| Header | Role |
| :--- | :--- |
| `Ids.h` | Typed ID handles (`ObjId`, `ModId`, `NameId`, `ConstId`, `RegClassId`, `LibCellId`, `OpSpecId`) and `TableMode`. |
| `Design.h` | Top-level `Design`, module table, pool ownership, `top()`, frozen-module propagation, RAII mode scopes. |
| `Module.h` | `ObjRecord`, `ObjFlags`, `ModuleAttributes`, `IdRemap`, and read-only `Module` accessors. |
| `Op.h` | Canonical 53-entry `Op` enum, `Signedness`, and op classification predicates. |
| `ConstView.h`, `ConstPool.h` | 3-state (`0`/`1`/`x`) constants and hash-consed `ConstPool`. |
| `RegPinTypes.h`, `RegClassPool.h` | Generic register roles (`RegPinType`, `RegOutput`), `RegFlags`, `RegInit`, `RegClass`, and per-module `RegClassPool`. |
| `LibCellTable.h` | Design-wide `LibCellTable` and `LibCellInfo` mapping library cells to `LibCellKind` and pin lists. |
| `OperatorSpec.h`, `OperatorPool.h` | `OpSpec`, `DatapathTerm`, `OperatorKey`, `OperatorImpl`, and operator implementation cache. |
| `TriTypes.h` | `TriNetKind`, `TriPortDir`, `TriPort`, and `TriPin` for bidirectional and tri-state nets. |
| `NameInterner.h`, `HierarchicalNames.h`, `NetNamePriority.h` | String interning, OpenSTA-compatible path escaping, register naming templates, and alias resolution precedence. |
| `BitRange.h`, `SourceLoc.h`, `ObjAttributes.h` | Declared RTL bit ranges, file/line provenance, and per-object attributes (e.g., `dont_touch`, `size_only`, `keep_hierarchy`). |
| `ModuleBuilder.h`, `Editor.h`, `ModuleEditObserver.h` | Construction, in-place incremental/bulk editing, and edit correspondence callbacks. |
| `FanoutIndex.h`, `Wiring.h`, `Traversal.h`, `WellFormed.h` | Read-only CSR fanout index, bit provenance (`WiringIndex`), topological/hierarchy traversals, and structural verifier. |

---

## 3. Handles, Scale, and Determinism

All references in L-IR are dense integer indices wrapped in strongly typed `Id` handles (`Ids.h`). A default-constructed handle holds `kInvalidValue` (all ones).

```cpp
inline constexpr int kObjIdBits = LIR_OBJ_ID_BITS;  // 32 (default) or 64
using ObjIndex = std::conditional_t<kObjIdBits == 64, uint64_t, uint32_t>;

template <typename Tag, typename T = uint32_t, bool Ordered = false>
class Id
{
 public:
  static constexpr T kInvalidValue = std::numeric_limits<T>::max();
  constexpr Id() = default;
  constexpr explicit Id(T value);

  constexpr T value() const requires Ordered;         // ObjId, ModId
  constexpr T rawIndex() const requires (!Ordered);   // pool internals only
  constexpr bool isValid() const;

  friend constexpr bool operator==(const Id&, const Id&) = default;
  friend constexpr auto operator<=>(const Id&, const Id&)
    requires Ordered = default;
};

using ObjId      = Id<ObjTag, ObjIndex, /*Ordered=*/true>;  // module-local
using ModId      = Id<ModTag, uint32_t, /*Ordered=*/true>;  // design-local
using NameId     = Id<NameTag>;      // design-wide interned string
using ConstId    = Id<ConstTag>;     // design-wide 3-state constant / LUT table
using RegClassId = Id<RegClassTag>;  // module-local register class
using LibCellId  = Id<LibCellTag>;   // design-wide library cell
using OpSpecId   = Id<OpSpecTag>;    // design-wide operator spec
```

### Scale (32-bit Default, Optional 64-bit)

* `ObjId` is **module-local**, so 32-bit IDs support up to 2³² − 1 objects and fanin slots *per module* (`ModuleBuilder` reserves the top bit for placeholders, capping a single built module at 2³¹ − 1 objects). Larger designs scale naturally through hierarchy.
* Building with `-DLIR_OBJ_ID_BITS=64` widens `ObjIndex` to `uint64_t` (growing `ObjRecord` from 16 to 24 bytes and fanin slots from 4 to 8 bytes).
* Exceeding capacity returns `absl::ResourceExhaustedError` cleanly rather than overflowing.

### Compile-Time Determinism

When multiple threads intern entries into shared pools concurrently, pool ID assignment order depends on thread scheduling. To guarantee deterministic synthesis outputs:

* **Unordered pool IDs** (`NameId`, `ConstId`, `RegClassId`, `LibCellId`, `OpSpecId`) omit `operator<=>` and `value()` at compile time, preventing accidental sorting or tie-breaking by numeric pool ID.
* Passes that affect output order iterate by `ObjId` or port index (never over hash-map iteration order).
* `Design::checksum()` and `Module::checksum()` resolve every pool handle to its underlying content, making checksums invariant to pool insertion order.

---

## 4. Design and Concurrency Model

`Design` (`Design.h`) owns the module table (`std::vector<std::unique_ptr<Module>>`, keeping `Module&` references stable for the lifetime of the design) and the four design-wide pools.

```cpp
enum class TableMode : uint8_t { kReadOnly, kExclusiveWrite, kConcurrentWrite };

class Design
{
 public:
  // Module lifecycle.
  absl::StatusOr<ModId> addModule(Module&& module);
  absl::Status replaceModule(ModId id, Module&& module);  // preserves ModId & address
  absl::StatusOr<ModId> copyModule(ModId src, NameId name);
  absl::Status removeModule(ModId id);                    // ModId stays reserved
  Module& module(ModId id);
  ModId findModule(NameId name) const;
  ModId findModule(std::string_view name) const;
  int numModules() const;

  // Top module & hierarchy-wide attributes.
  absl::Status setTop(ModId id);
  void clearTop();
  absl::StatusOr<ModId> top() const;
  absl::Status setModuleAttributes(ModId id, const ModuleAttributes& attrs);
  absl::Status markFrozenModules();

  // Operator implementation cache.
  absl::Status setOperatorImpl(ModId id, const OperatorKey& key);
  absl::Status clearOperatorImpl(ModId id);
  ModId findOperatorModule(const OperatorKey& key) const;

  // Design-wide pools.
  NameInterner& names();
  ConstPool& consts();
  OperatorPool& operators();
  LibCellTable& cells();

  // RAII mode scopes (nestable; switch only while no workers are running).
  class ExclusiveWriteScope;          // modules + pools: single-threaded, no locks
  class ConcurrentWriteScope;         // modules + pools: multi-threaded, per-table mutex
  class ReadOnlyScope;                // modules + pools: lock-free parallel reads
  class ModulesExclusiveWriteScope;   // modules only
  class ModulesReadOnlyScope;
  class PoolsExclusiveWriteScope;     // pools only (modules stay read-only)
  class PoolsConcurrentWriteScope;    // pools locked; module table lock-free
  class PoolsReadOnlyScope;
};
```

### Concurrency Rules

* **Three table modes (`TableMode`).**
  * `kReadOnly` *(default)*: Tables cannot grow; all reads and lookups are completely lock-free. Interning an already-present string or constant succeeds as a read; attempting to insert a new entry returns an invalid ID or `FailedPreconditionError`.
  * `kExclusiveWrite`: A single thread may grow tables with zero mutex overhead (used during elaboration, serial hierarchy phases, and post-join batch interning).
  * `kConcurrentWrite`: Multiple worker threads may insert entries concurrently; every access to a `kConcurrentWrite` table acquires that table's mutex, and non-inserting `find*()` methods are disallowed (asserted) to prevent TOCTOU races.
* **Module ownership.** Individual `Module` objects carry no internal mutex. Any number of threads may read a module concurrently (without mutating it), or one thread at a time may claim and mutate a module exclusively while other threads work on other modules.
* **Mode switching.** RAII `*Scope` guards switch table modes between parallel phases while no worker threads are active. A typical parallel pass runs under `ReadOnlyScope` (or `PoolsConcurrentWriteScope` when workers need to intern constants/names), claiming modules from an atomic index and leaving cross-module operations (adding/removing modules, specialization) to serial `ExclusiveWriteScope` phases.

---

## 5. Module Storage and Object Layout

Every object in a `Module` (`Module.h`) occupies one fixed-size `ObjRecord` in `objs_`:

```cpp
struct ObjFlags  // 1 byte (static_assert'ed)
{
  bool dead : 1;          // tombstone; reclaimed by Editor::compact()
  bool inline_const : 1;  // kConst <= 32 bits stored in data / fanin_begin
  bool has_attr : 1;      // presence bit for obj_attrs_
  bool has_loc : 1;       // presence bit for obj_locs_
  bool reserved0 : 1;     // must be false
  bool reserved1 : 1;     // must be false
  bool mark1 : 1;         // exclusive-owner scratch mark (must be cleared)
  bool mark2 : 1;         // exclusive-owner scratch mark (must be cleared)
};

struct ObjRecord  // 16 bytes with 32-bit ObjIndex; 24 bytes with 64-bit ObjIndex
{
  Op op;                 // 8-bit op enum
  ObjFlags flags;        // 1-byte flags
  uint16_t fanin_count;  // 0xFFFF = escape header in fanin arena
  int32_t width;         // bit width; 0 only for kInst
  ObjIndex fanin_begin;  // fanin arena offset, inline const x_mask, or stateIn() link
  ObjIndex data;         // op-specific payload (port index, ConstId, inline const bits,
                         // slice lsb, replicate count, ModId, LibCellId, RegClassId,
                         // fan output index, stateOut() link, TriNetKind, or target kTriNet)
};
```

### Layout Design Points

* **Array-of-structs hot table.** Passes almost always inspect `op`, `flags`, `width`, and `fanins` of the same object together, so packing them into a single 16-byte record keeps per-object access within one cache line.
* **Contiguous fanin arena (`fanins_`).** All fanin lists live in one `std::vector<ObjId>`. Objects with ≥ 65,535 fanins set `fanin_count = kFaninCountEscape` (`0xFFFF`) and store the true count at `fanins_[fanin_begin]`, followed by the fanins. Replacing an object's fanins with a longer list appends to the arena and leaves a hole that `Editor::compact()` reclaims.
* **Tombstones instead of mid-vector erase.** Removing an object sets `flags.dead = true`; all `ObjId`s remain valid until `Editor::compact()` reclaims dead slots, reorders topologically, and returns an `IdRemap` (`old_id -> new_id`).
* **Cold and adaptive side tables.**
  * Port names live in `input_names_` / `output_names_` (indexed by port).
  * Non-port net names (`net_names_`), explicit instance names (`inst_names_`), and object source locations (`obj_locs_`, guarded by `has_loc`) use `SparseDenseMap`, which starts sparse and switches to a dense vector at break-even inside `finish()` / `compact()`.
  * Object attributes (`obj_attrs_`, guarded by `has_attr`), declared bit ranges (`bit_ranges_`), `tri_ports_`, and `tri_pins_` remain empty (0 B/object) when unused.
* **Revision counter (`revision()`).** Incremented on every structural mutation so derived analyses (`FanoutIndex`, `WiringIndex`, operator pristine checks) can detect staleness in O(1).
* **Module attributes (`ModuleAttributes`).** Per-module flags: `blackbox`, `keep_hierarchy`, `dont_touch`, and `frozen_by_parent` (derived by `Design::markFrozenModules()` for any module instantiated under a `dont_touch` instance or frozen parent; `isFrozen()` checks `dont_touch || frozen_by_parent`).

### Topological Order and Loop-Breaker Pairs

Most synthesis algorithms (constant propagation, structural hashing, simulation, levelization, arrival/required time propagation, technology mapping) operate on DAGs in topological order:

* **`Module::isOrdered()`.** When true, every fanin of object `i` has an ID strictly less than `i` (state pair links in `fanin_begin`/`data` are not fanins). Passes can then iterate `for (ObjId id : m.objects())` sequentially with zero traversal overhead. `ModuleBuilder::finish()` sets `isOrdered()` when all fanins stay in order; if resolved placeholders leave any out-of-order fanin (ID ≥ its reader's ID), it calls `cutCombinationalLoops()` and leaves `isOrdered()` false. `Editor::compact()` establishes `isOrdered()` for acyclic modules. An in-place edit that introduces a fanin with ID ≥ its reader's clears it, and `topologicalOrder(m)` / `acyclicTopologicalOrder(m)` (`Traversal.h`) compute a valid order on demand.
* **Loop-breaker pairs (`kLoopOut` / `kLoopIn`).** Every real sequential feedback path is already cut by `kRegOut`. Remaining cycles in a hierarchical module come either from intentional combinational loops or from apparent handshake cycles across opaque `kInst` boundaries (because an `Inst` has no stored port-dependency summary and reads all inputs before any of its `kFan` outputs). `ModuleBuilder::finish()` deterministically cuts every remaining combinational cycle with a stateless `kLoopOut`/`kLoopIn` pair:
  * Intra-module passes treat `kLoopOut` as a source and `kLoopIn` as a sink with no special cycle handling.
  * Value-propagating passes that look through loop pairs step one hop with `m.loopInputDriver(loop_out)` (`Module.h`) or follow chains with `loopPairDriver(m, id)` (`Traversal.h`).
  * Flattening dissolves loop pairs via `Editor::dissolveLoopPair()` once child logic is inlined, exposing any genuine combinational loop as an error.

---

## 6. Operations, Constants, and Wiring

### Canonical Op Set (`Op.h`)

`Op` is an 8-bit enum with 53 entries (49 active + 4 reserved for memories). Importers lower derived syntax sugar (`~^`, `!=`, `>`, `>=`, `<=`, logical `&&`/`||`/`!`, unary `+`, bitwise muxes, constant-exponent `**`) into canonical primitives so every pass handles one normalized form per function:

| Group | Ops | Key Conventions |
| :--- | :--- | :--- |
| **Structure** | `kPi`, `kPo`, `kConst`, `kUndriven`, `kBuf`, `kSlice`, `kConcat`, `kReplicate`, `kZext`, `kSext`, `kInst`, `kFan` | `kInst` has width 0; `kBuf` is an opaque net anchor (not wiring); `kUndriven` is opaque (never refined); `kConcat` is LSB-first; `kSlice` extracts `fanin[0][data +: width]`; `kZext`/`kSext` strictly widen `fanin[0]` (`width > width(fanin[0])`) with zero or sign-bit fill. |
| **State** | `kRegOut`, `kRegIn`, `kLoopOut`, `kLoopIn` *(reserved: `kMemOut`, `kMemIn`, `kMemRead`, `kMemWrite`)* | `(Out, In)` pairs linked via `stateIn()` / `stateOut()`, never via fanins. `In` halves are sinks (never read as values). |
| **Bitwise & Selection** | `kNot`, `kAnd`, `kOr`, `kXor`, `kMux`, `kPmux`, `kBmux`, `kDemux` | Control fanins come first: `kMux [sel(1), when_one, when_zero]`; `kPmux [one_hot_sel(n), alts(n*W), default(W)]`; `kBmux [sel(s), alts((1<<s)*W)]`; `kDemux [sel(s), a(W)]`. Packed alternatives are LSB-first. |
| **Arithmetic** | `kNeg`, `kAdd`, `kSub`, `kUmul`, `kSmul`, `kUdiv`, `kSdiv`, `kUmod`, `kSmod`, `kUpow`, `kSpow` | `kNeg`/`kAdd`/`kSub`/`kUdiv`/`kSdiv`/`kUmod`/`kSmod` operands match result width (extend explicitly with `kZext`/`kSext`). `kUmul`/`kSmul` and `kUpow`/`kSpow` keep native operand widths and store an explicit result width `W > 0`, returning the low `W` bits (`mod 2^W`) of the exact unsigned or two's-complement result (truncating or zero-/sign-extending as needed). |
| **Comparison** | `kEq`, `kUlt`, `kSlt` | Operands have equal widths; 1-bit result. |
| **Shifts** | `kShl`, `kLshr`, `kAshr`, `kShiftx` | `[a, amount]` with unsigned shift amount; `kLshr` fills with 0, `kAshr` fills with `a[W-1]`, and `kShiftx` pads out-of-range bits with `x`. |
| **Reductions** | `kReduceAnd`, `kReduceOr`, `kReduceXor` | 1-bit result. |
| **Mapped** | `kLut`, `kCell` | `kLut` is 1-bit with `data = ConstId` (LSB-first truth table of 2^k bits); `kCell` has `data = LibCellId` (output 0 on owner, outputs ≥ 1 as `kFan`s). |
| **Tri-state** | `kTriNet`, `kTriDrive` | `kTriNet` has 0 fanins (`data = TriNetKind`); `kTriDrive [en(W), d(W)]` is a sink (`data = target kTriNet`). |

**Signedness (`isSignedOp(op)`):** Signedness is encoded directly in the op enum (`kZext`/`kSext`, `kLshr`/`kAshr`, `kUlt`/`kSlt`, `kUdiv`/`kSdiv`, `kUmod`/`kSmod`, `kUmul`/`kSmul`, `kUpow`/`kSpow`) rather than in `ObjFlags`. `isSignedOp(op)` identifies the 7 signed/arithmetic ops.

**Unknowns (`x`) and don't-cares:** L-IR uses `x` for both unknown values and RTL output don't-cares (input wildcards like `casez`/`==?` lower to masked comparisons at import). By default, passes treat every `x` bit as an independent unknown and refine `x` only when explicitly opted in (and never for `kUndriven`).

### 3-State Constants (`ConstView.h`, `ConstPool.h`)

Constants are 3-state (`LogicValue`: `kZero = 0`, `kOne = 1`, `kX = 2`), stored as two normalized bit planes `(bits, x_mask)` where `0 = (0, 0)`, `1 = (1, 0)`, and `x = (0, 1)` (`(1, 1)` is normalized to `x`; unused high bits are 0). High-impedance `z` is never a constant value—it is represented structurally by `kTriNet`/`kTriDrive`.

* **Inline constants (≤ 32 bits):** Stored directly inside `ObjRecord` (`flags.inline_const = true`, `bits` in `data`, `x_mask` in `fanin_begin`). No pool lookup or write scope is needed.
* **Pooled constants (> 32 bits and `kLut` truth tables):** Stored in the design-wide hash-consed `ConstPool` in stable 32 KiB chunks. Equal constants share the same `ConstId`.
* Callers always read constants via `Module::constValue(id, design.consts())`, which returns a uniform `ConstView`.

### Wiring Normal Form and `WiringIndex` (`Wiring.h`)

The five pure wiring ops (`isWiring(op)`: `kSlice`, `kConcat`, `kReplicate`, `kZext`, `kSext`, excluding opaque `kBuf`) only permute, slice, replicate, or extend bits. Importers and rewriting passes construct wiring in a shallow normal form so every bit resolves to a non-wiring driver in at most three hops:

* `base` = a non-wiring object, or `kSlice(non-wiring)`
* `piece` = a `base`, a zero `kConst`, `kReplicate(base)`, `kZext(base)`, or `kSext(base)`
* `root` = a `piece`, or `kConcat(pieces...)`

Because subsequent in-place edits may break this normal form, it is a construction convention rather than a `checkWellFormed` invariant. `WiringIndex` (`Wiring.h`) flattens arbitrary wiring graphs for a module into contiguous `WireSegment` (`{ObjId src, int32_t lsb, int32_t width, int32_t repeat}`) lists, resolving any bit to its underlying `BitRef {ObjId obj, int32_t bit}` in one step.

---

## 7. Registers and Library Cell Binding

A register is represented as a **`(kRegOut, kRegIn)` pair** throughout the entire flow, from elaboration through technology mapping to export:

* `kRegOut` carries output 0 (state `Q` in generic mode; cell output 0 in mapped mode), has **0 fanins**, stores its link to `kRegIn` in `fanin_begin` (accessed via `Module::stateIn(out)`), and stores its `RegClassId` in `data`.
* `kRegIn` collects all input pins as fanins and stores its `kRegOut` in `data` (accessed via `Module::stateOut(in)`).
* Both Q→D and D→Q lookups are O(1), combinational walkers see `kRegOut` as a source and `kRegIn` as a sink with zero special-casing, and register identity, names, and attributes stay anchored to the same pair across mapping.

### Per-Module `RegClassPool` (`RegClassPool.h`)

Register classes are interned **per module** (`Module::regClasses()`), so parallel per-module sequential passes (mapping, remapping, phase inversion, register banking) never contend on a shared pool. `RegClass` operates in two modes:

```cpp
enum class RegPinType : uint8_t  // generic input roles, in fanin order
{
  kData, kClock,                 // kClock: rising edge (flop) or active-high gate (latch)
  kEnable,                       // internal feedback mux: next = EN ? D : Q
  kSyncReset, kSyncSet, kSyncResetValue,
  kAsyncReset, kAsyncSet, kAsyncResetValue,
  kAsyncLoad, kAsyncData,
  kScanEnable, kScanIn,
};

enum class RegOutput : uint8_t { kQ, kQN, kScanOut };  // kQ is the kRegOut itself

struct RegFlags  // 1 byte
{
  bool latch : 1 = false;             // level-sensitive latch vs. edge-triggered flop
  bool sync_over_enable : 1 = false;  // sync reset/set act even when EN == 0
  bool set_over_reset : 1 = false;    // set wins over reset when both are active
  uint8_t reserved : 5 = 0;
};

class RegClass
{
 public:
  enum class Mode : uint8_t { kGeneric, kMapped };
  static RegClass generic(RegFlags flags, RegPinMask pins, RegInit init = {});
  static RegClass mapped(LibCellId cell);
  ...
};
```

#### Generic Mode
* **Normalized polarities:** Every control pin is active-high; flip-flops sample on the rising clock edge, and latches are transparent when `kClock == 1`. Inverted controls are explicit `kNot` fanins that the sequential mapper absorbs into active-low / negative-edge cell pins.
* **Fanin order:** `kRegIn` has one fanin per bit set in `RegClass::pins()`, ordered strictly by `RegPinType`.
* **Cycle semantics (`RegPinTypes.h`):** Let `D` = `kData`, `G` = latch `kClock`, `EN` = `kEnable` (`1` when absent), `SRST`/`SSET`/`SRVAL` = `kSyncReset`/`kSyncSet`/`kSyncResetValue`, `ARST`/`ASET`/`ARVAL` = `kAsyncReset`/`kAsyncSet`/`kAsyncResetValue`, `ALOAD`/`AD` = `kAsyncLoad`/`kAsyncData`, and `SE`/`SI` = `kScanEnable`/`kScanIn` (absent controls other than `EN` default to `0`; `SRVAL`/`ARVAL` default to all-0). With `S_k` as the stored state at the start of cycle `k` and `Q_k` as `kQ`:
  ```text
  g(x)  = EN ? x : Q_k
  s(x)  = set_over_reset ? (SSET ? ~0 : (SRST ? SRVAL : x))
                         : (SRST ? SRVAL : (SSET ? ~0 : x))
  rs(x) = set_over_reset ? (ASET ? ~0 : (ARST ? ARVAL : x))
                         : (ARST ? ARVAL : (ASET ? ~0 : x))
  next  = SE ? SI : (sync_over_enable ? s(g(D)) : g(s(D)))
  A(v)  = rs(ALOAD ? AD : v)
  flip-flop:  Q_k = A(S_k);                  S_{k+1} = A(next)
  latch:      Q_k = A(G ? D : S_k);          S_{k+1} = Q_k
  ```
* **Reset normal form** (enforced by `checkWellFormed`): `kSyncReset` and `kAsyncReset` load all-0 unless a `kSyncResetValue` or `kAsyncResetValue` (`kConst`) fanin is present, while `kSyncSet` and `kAsyncSet` load all-1. A reset-value fanin is allowed only on multi-bit registers with mixed reset bits (neither all-0 nor all-1), so registers with different reset constants share a single `RegClass`.
* **Initial state (`RegInit`):** Per-bit `0`/`1`/`x` (`all x` = none), stored inline for widths ≤ 32 bits and via `ConstId` in `ConstPool` when wider.

#### Mapped Mode and `LibCellTable` (`LibCellTable.h`)
Technology mapping preserves the `(kRegOut, kRegIn)` pair, switches `RegClass` to `Mode::kMapped(LibCellId)`, and drops `RegInit` (ASIC flops power up unknown).

* **Positional cell pins:** `kRegIn` holds one 1-bit fanin per cell input bit pin in Liberty declaration order (buses expanded LSB-first; power/ground and internal pins excluded; unused pins explicitly tied to constants). `kRegOut` carries cell output 0, and every additional output pin is a 1-bit `kFan` (kept even if unread). Multi-bit flop cells follow the same 1-bit-per-pin layout, with bank size recorded in `LibCellInfo` *(mapped multi-bit flop lowering is planned)*.
* **Design-wide `LibCellTable` (`Design::cells()`):** Built from OpenSTA `sta::LibertyCell*` entries (which must outlive the `Design`) and read lock-free during parallel mapping. Each cell is classified once into `LibCellKind`:
  * `kCombinational` → `Op::kCell` (stateless, every output is a known function of inputs).
  * `kClockGate` → `Op::kCell` (integrated clock gate; in cycle semantics `GCLK = CLK & enable` or `CLK | !enable`; marked clock-network so combinational restructuring leaves it alone).
  * `kRegister` → mapped `(kRegOut, kRegIn)` pair (flip-flop or latch whose outputs depend only on internal state). `LibCellInfo::isModeledRegister()` distinguishes standard modeled cells from exotic sequential cells (e.g., retention, dual-edge, JK), which remain valid mapped registers that sequential optimization passes skip safely.
  * `kBlackBox` → `Op::kInst` of a black-box module (cells with bidirectional or `three_state` pins such as pads/`TBUF`/`TINV`, outputless cells like fillers/antennas, hard macros, memories, cells with unknown output functions, or stateful cells whose outputs depend directly on inputs).

| Example Cell | Cell Pins (in order) | L-IR Representation |
| :--- | :--- | :--- |
| Flip-flop with `Q`, `Q_N`, `RESET_B`, `SET_B` | `CLK, D, Q, Q_N, RESET_B, SET_B` | `kRegIn [CLK, D, RESET_B, SET_B]`; `kRegOut` = `Q`; `kFan(1)` = `Q_N` |
| Scan flip-flop | `CLK, D, Q, RESET_B, SCD, SCE` | `kRegIn [CLK, D, RESET_B, SCD, SCE]`; `SCE` tied to `0` before scan stitching |
| Inverted-only flop (`QN = !Q`) | `QN, CLK, D` | `kRegIn [CLK, D]`; `kRegOut` = `QN` |
| Level-sensitive latch | `D, GATE, Q` | `kRegIn [D, GATE]`; `kRegOut` = `Q` |
| Integrated clock gate (ICG) | `CLK, GATE, GCLK` | Combinational `kCell [CLK, GATE]` |
| Tri-state buffer (`TBUF`) | `A, OE, Y (three_state)` | Black-box `kInst [A, OE]` + `TriPin` for `Y` |

---

## 8. Hierarchy, Multi-Output Objects, and Operator Modules

### Instances, Black Boxes, and `kFan`

Because every object has a single output value, multi-output entities expose secondary outputs as regular `Op::kFan` objects whose sole fanin (`fanin[0]`) is the owner and whose `data` is the output index (`fanOutput()`):

| Owner Op | Owner's Own Output | `kFan` `data` Meaning | `kFan` Presence Rule |
| :--- | :--- | :--- | :--- |
| `kInst` | None (`width == 0`, never read directly) | Child module's output port index | On demand (at most one per output; unread outputs may omit `kFan`) |
| `kCell` | Cell output 0 | Cell output pin index (≥ 1) | **Strict 1-to-1:** one `kFan` per output ≥ 1, kept even if unread |
| `kRegOut` (generic) | `RegOutput::kQ` | `RegOutput::kQN` or `kScanOut` | On demand (optional; at most one per output) |
| `kRegOut` (mapped) | Cell output 0 | Cell output pin index (≥ 1) | **Strict 1-to-1:** one `kFan` per output ≥ 1, kept even if unread |

* **Logical unit rule:** An owner and its `kFan`s are managed as one logical object. Passes obtain fans through `Editor::getOrAddFan(owner, output, width)` rather than calling `add(Op::kFan, ...)`. Replacing or removing an owner moves or removes all of its `kFan`s together; unread cell pin `kFan`s cannot be removed individually, ensuring positional ODB export and SDC pin lookup always resolve.
* **Black boxes:** A black box is simply a `Module` with `ModuleAttributes::blackbox = true` (containing only ports and optional `triPorts()`). Parameterized black-box specializations use deterministic `<def>_<NAME><value>` naming. There is no separate `kBox` op.
* **Single-output word ops:** Word-level operations never produce multiple outputs; carry-out is the MSB of a widened `kAdd` (`kZext`/`kSext` + `kAdd` + `kSlice`), and quotient/remainder are separate `kUdiv`/`kSdiv` and `kUmod`/`kSmod` objects. Sharing hardware between them is handled by operator implementation rather than complicating the core record layout.

### Operator Implementation Modules (`OperatorSpec.h`, `OperatorPool.h`)

Lowering a word-level operator (such as a multiplier or adder) can emit gates inline or wrap them in a reusable operator module instantiated via `kInst`. Each implementation module carries an optional `OperatorImpl` record (`Module::operatorImpl()`):

```cpp
enum class OpSpecKind : uint8_t { kSingleOp, kDatapath };

struct OpOperand
{
  int width = 0;
  bool is_signed = false;                 // kDatapath extension signedness
  ConstId constant = ConstId::invalid();  // valid => specialized constant, not a port
};

struct DatapathTerm
{
  static constexpr int16_t kNone = -1;
  int16_t a = kNone;
  int16_t b = kNone;       // kNone => linear term operands[a]
  int16_t en = kNone;      // kNone => unconditional; else 1-bit unsigned port
  bool negate = false;     // subtract this term from S
  bool invert_en = false;  // gate on !operands[en] (requires en != kNone)
  int32_t shift = 0;       // non-negative power-of-2 weight (2^shift)
};

struct OpSpec  // interned in OperatorPool -> OpSpecId
{
  OpSpecKind kind = OpSpecKind::kSingleOp;
  Op op = Op::kAdd;                       // kDatapath: kAdd, kSlt, or kEq
  int result_width = 0;
  std::vector<OpOperand> operands;
  std::vector<DatapathTerm> terms;        // kDatapath only
  int32_t result_lsb = 0;                 // kDatapath + kAdd only
  int32_t mod_width = 0;                  // kDatapath + kEq only (0 = exact)
};

struct OperatorKey  // cache key in OperatorPool
{
  OpSpecId spec;
  uint16_t arch = 0;                      // family architecture enum
  int16_t generator_version = 0;
  uint32_t arch_params = 0;
};

struct OperatorImpl
{
  OperatorKey key;
  int64_t generated_revision = 0;         // pristine while module.revision() matches && !modified
  bool modified = false;                  // set on copies of edited implementations
};
```

For `OpSpecKind::kDatapath`, the terms define the exact (unbounded) integer sum:

```text
S = sum_i (-1)^negate_i * e_i * 2^shift_i * A_i * B_i
```

where `A_i = operands[a_i]` and `B_i = operands[b_i]` (or `1` when
`b_i == kNone`) are extended to exact integers per `OpOperand::is_signed`, and
`e_i` is `1` when `en == kNone`, `operands[en]` when `!invert_en`, or
`!operands[en]` when `invert_en` (supporting 2-way mutually exclusive terms
sharing one select port). Output port 0 is determined by `op`:

* **`Op::kAdd`:** bits `[result_lsb + result_width - 1 : result_lsb]` of exact
  two's-complement `S` (`floor(S / 2^result_lsb) mod 2^result_width`). Carrying
  `result_lsb` preserves `OperatorImpl` across cross-boundary dead-lower-bit
  pruning while the datapath remains grouped through timing regeneration.
* **`Op::kSlt`:** 1-bit `(S < 0)` on exact untruncated `S`.
* **`Op::kEq`:** 1-bit `(S == 0)` when `mod_width == 0`, or 1-bit
  `(S mod 2^mod_width) == 0` when `mod_width > 0` (enabling wrapping
  `(a * b + c) == d` to lower to a CPA-free carry-save zero-sum detector).

**`checkOpSpec()` invariants:**

* `result_width > 0`, `result_lsb >= 0`, `mod_width >= 0`;
  `1 <= operands.size() <= INT16_MAX`, every operand has `width > 0`, and at
  least one operand is a port.
* `kSingleOp` requires `terms.empty()`, `result_lsb == 0`, and `mod_width == 0`.
* `kDatapath` requires `op` in `{kAdd, kSlt, kEq}`, non-empty `terms`, and every
  operand referenced by at least one term (as `a`, `b`, or `en`).
* Per-op output/modulus bounds: `kAdd` requires `mod_width == 0` and
  `result_lsb <= INT32_MAX - result_width`; `kEq` requires `result_width == 1`
  and `result_lsb == 0`; `kSlt` requires `result_width == 1`, `result_lsb == 0`,
  and `mod_width == 0`.
* Per-term bounds: `a` (and `b` when `!= kNone`) must be in range; `shift >= 0`,
  with dead shifted terms rejected (`shift < result_lsb + result_width` for
  `kAdd`, `shift < mod_width` for `kEq` with `mod_width > 0`; any `shift >= 0`
  is valid for `kSlt` and exact `kEq`); `en == kNone` requires `!invert_en`;
  `en != kNone` must refer to a 1-bit unsigned port operand (constants are
  rejected).

`Design::findOperatorModule(key)` returns a cached module only while `isPristineOperator()` holds, guaranteeing that context-specific edits to one module never silently affect other callers. Swapping an instance's architecture (e.g., for timing-driven synthesis) is an O(1) `Editor::setInstModule()` call.

---

## 9. Tri-State and Bidirectional Nets

Tri-state buses and bidirectional `inout` ports are modeled structurally (`TriTypes.h`) so high-impedance `z` never enters the 3-state combinational constant domain (`0`/`1`/`x`):

* **`Op::kTriNet`:** A resolved multi-driver or bidirectional net (`0` fanins, width `W`, `data = TriNetKind`). Acts as a value source (like `kPi`) and participates in all standard per-object side tables (`net_names_`, `bit_ranges_`, `obj_attrs_`, `obj_locs_`). Reading a `kTriNet` yields its 3-state resolved value (`z` reads as `x`).
* **`Op::kTriDrive [en(W), d(W)]`:** A conditional driver targeting a `kTriNet` (`data = target kTriNet ObjId`; sink, never read as a fanin). Bit `i` drives `d[i]` when `en[i] == 1`, floats when `en[i] == 0`, and drives `x` when `en[i] == x`. Unconditional strong drivers set `en` to all 1s.
* **`TriPort` and `TriPin`:** Module-boundary `inout` (`TriPortDir::kInout`) and tri-state output (`TriPortDir::kTristateOutput`) ports live in `Module::triPorts()`, each backed by a live `kTriNet`. Child instance attachments live in `Module::triPins()` (strictly on `Op::kInst`, canonically sorted by `(owner, pin, pin_lsb)`). Modules without tri-state or `inout` nets keep both vectors empty (0 B/object).

```cpp
enum class TriNetKind : uint8_t { kTri, kTri0, kTri1, kWand, kWor };
enum class TriPortDir : uint8_t { kInout, kTristateOutput };

struct TriPort  // 24 bytes (32 with 64-bit ObjIndex)
{
  ObjId net;                            // live Op::kTriNet
  NameId name;                          // unique across inputs, outputs, tri_ports
  TriPortDir dir = TriPortDir::kInout;
  std::optional<BitRange> range;        // declared RTL bit range, if explicit
};

struct TriPin   // 24 bytes (32 with 64-bit ObjIndex)
{
  ObjId owner;          // strictly Op::kInst
  ObjId net;            // live Op::kTriNet in parent module
  int32_t pin = 0;      // index into child.triPorts()
  int32_t net_lsb = 0;  // starting bit on parent net
  int32_t pin_lsb = 0;  // starting bit on child TriPort
  int32_t width = 0;    // slice width (> 0)
};
```

This separation cleanly supports two synthesis regimes:
1. **Purely internal generic tri-states** (no `TriPort`, no `TriPin`, no protection attributes) can be resolved into plain combinational logic according to `TriNetKind` (or optionally preserved for physical mapping).
2. **Boundary and physical tri-states** (`inout` / `three_state` ports, pads, `TBUF`/`TINV` instances, ganged drivers) survive hierarchy inlining (unifying child `TriPort`s with parent `TriPin` `kTriNet`s), bit-blasting, combinational optimization cut points (`kTriNet` reads as cut inputs, `(en, d)` drives as cut outputs), technology mapping, and ODB export (`dbBTerm::INOUT` / `OUTPUT`).

---

## 10. Naming, Provenance, Attributes, and Constraints

### Names, Bit Ranges, and Source Locations

* **`NameInterner` (`NameInterner.h`):** Design-wide string pool mapping unique strings to dense `NameId`s. Strings are stored once in immutable chunks; hierarchical names are constructed efficiently via `internPrefixed(prefix, leaf)`.
* **Typed name channels (`Module.h`):** Net names (`netName()`, valid on width > 0 objects; port objects delegate to port tables) and explicit instance names (`instName()`, valid on `isInstanceOp(op)`: `kInst`, `kCell`, `kRegOut`, `kLut`) are stored in separate adaptive `SparseDenseMap`s.
  * To save memory, inferred registers omit explicit instance names and derive them at export from their `Q` net name via `formatRegInstName()` and `Design::regNameTemplate()` (default `"%s_reg%s"`). Whenever an edit would change the `Q` net name or bit range of a register without an explicit instance name, `Editor::setNetName()` stores the name derived from the pre-edit net identity in `instName()`, keeping equivalence key points stable.
  * When aliases collapse onto one driver (e.g., placeholder resolution or net legalization), `NetNamePriority.h` selects the winner deterministically by: named over unnamed → constraint rank (`frozen > keep_value > normal`) → alias hop depth → user over generated name → `SourceLoc` → alphabetical name → deterministic ordinal tie-breaker.
* **Hierarchical naming (`HierarchicalNames.h`):** Object names are paths relative to their module using `'/'` as the hierarchy separator and `'\\'` to escape `'/'`, `'\\'`, `'['`, and `']'` inside local identifiers. Bus subscripts (`q[3]`) are appended after escaping. These conventions match OpenSTA's defaults so flattened paths (`u1/u0/r0`) work directly with SDC and ODB without translation. This holds for every name, port names included. Two libraries differ: Liberty pins keep the name OpenSTA gives them, which escapes only brackets, and LEF pins are usually not escaped (look them up with `unescapeName()`).
* **Declared bit ranges (`BitRange.h`):** Sparse 8-byte `[left:right]` records supporting both descending (`[8:1]`) and ascending (`[0:7]`) RTL vectors. Regardless of HDL indexing, bit `0` in L-IR is always the LSB (`right()`), and bit `width - 1` is the MSB (`left()`).
* **Source locations (`SourceLoc.h`):** Sparse 8-byte `{NameId file, int line}` records behind `ObjFlags::has_loc` (plus module-level `Module::sourceLoc()`).
* **Edit observer (`ModuleEditObserver.h`):** Optional callback interface attached to `ModuleBuilder` / `Editor` receiving `onRename`, `onAliasDropped`, `onReplace`, `onRemove`, `onUngroup`, and `onRemap` notifications (useful for equivalence-checking guide logs and incremental tracking).

### Object Attributes and SDC/ODB Restrictions (`ObjAttributes.h`)

Timing constraints (clocks, I/O delays, loads, exceptions, derates, multi-mode analysis) remain in OpenSTA (`sta::Sdc`). L-IR stores only the structural optimization restrictions that passes must obey, packed into a 2-byte `ObjAttributes` value inside a sparse hash map behind `ObjFlags::has_attr`:

```cpp
enum class BoundaryOpt : uint8_t { kFull = 0, kConstOnly = 1, kNone = 2 };

class ObjAttributes  // 2 bytes (static_assert'ed)
{
 public:
  // Instance attributes (valid only on isInstanceOp(op)).
  constexpr bool dontTouch() const;      // never removed, rewired, renamed, or resized
  constexpr bool sizeOnly() const;       // only resizing within an equivalent family
  constexpr bool isConstrained() const;  // timing-constrained instance (same rules as sizeOnly)
  constexpr bool keepHierarchy() const;  // kInst only: never inlined
  constexpr BoundaryOpt boundaryOpt() const;  // kInst only: kFull / kConstOnly / kNone

  // Net attributes.
  constexpr bool keepValue() const;      // driver kept, its readers stay on it; may gain readers
  constexpr bool frozen() const;         // do-not-touch net (unlocked during RTL lowering)
  constexpr bool frozenLocked() const;   // per-net fanout-membership lock (implies frozen)
  constexpr bool pinsFrozen() const;     // reader witness: reads >= 1 frozenLocked driver

  // Permission predicates (preferred query interface for passes).
  constexpr bool canRemove() const;
  constexpr bool canMoveReadersOff() const;
  constexpr bool canAddReader() const;   // false when frozenLocked()
  constexpr bool canRestructure() const;
  constexpr bool canResize() const;      // !dontTouch()
  constexpr bool canRenameInst() const;
  constexpr bool canRenameNet() const;
};
```

Key constraint invariants:
* **Never iterated directly:** `obj_attrs_` exposes no iterator (hash order varies across processes); passes needing attributed objects scan in `ObjId` order checking `has_attr`.
* **Enforced by `Editor`:** Any edit violating an attribute (removing/replacing/rewiring/renaming protected objects, moving readers off a protected net, adding readers to a `frozenLocked()` net) is refused without mutating the module, putting `Editor` into a sticky `FailedPreconditionError` state. Passes can dry-run checks via `canReplace()`, `canTransferFanouts()`, and `canSetFanin()`.
* **Exact ODB net-membership locking (`frozenLocked` / `pinsFrozen`):** During early RTL lowering, `frozen` nets allow new readers so optimizations can still proceed. Calling `Editor::lockFrozenNets()` locks fanout membership (`frozen_locked` on drivers, `pins_frozen` on readers) to match ODB's do-not-touch net semantics exactly.
* **Net anchors (`Op::kBuf`):** When a protected net does not cover a surviving structural driver's full fanout (or lives on a combinational expression), it is anchored on an opaque `Op::kBuf` (`driverCarriesNetProtection(op)`). Post-mapping net legalization resolves `kBuf` anchors into buffers or direct drivers so mapped netlists contain zero `kBuf`s.
* **Hierarchy boundary levels (`BoundaryOpt`):** Orthogonal to `keepHierarchy()`: `kFull` allows cross-boundary optimization, `kConstOnly` permits only constant propagation/specialization across ports, and `kNone` freezes ports completely (e.g., for power-domain isolation boundaries).

---

## 11. Building, Editing, Querying, and Verifying Modules

### Constructing and Rebuilding: `ModuleBuilder` (`ModuleBuilder.h`)

`ModuleBuilder` constructs a new module (`ModuleBuilder(name)`) or rebuilds an existing module (`ModuleBuilder(src)`) by appending objects in topological order:

* **Placeholders (`addPlaceholder` / `drivePlaceholder`):** Handle forward references (whole-word or piecewise bit-slice bindings); `finish()` resolves chains, synthesizes piecewise `kConcat`s, bypasses plain unattributed `kBuf`s, and computes `isOrdered()` (cutting any combinational cycles with loop pairs and leaving `isOrdered()` false when resolved placeholders leave any out-of-order fanin).
* **Sticky errors:** Any invalid build call records the first error and is reported by `finish()` (returning `absl::StatusOr<Module>`) or `install(design, id)` (replacing a module in place and returning `absl::StatusOr<IdRemap>`).

```cpp
// Example: building a 4-bit counter module.
Design design;
Design::ExclusiveWriteScope write(design);

ModuleBuilder b(design.names().intern("counter"));
const RegClassId dff = b.regClasses().intern(RegClass::generic(
    {}, regPinBit(RegPinType::kData) | regPinBit(RegPinType::kClock)));

const ObjId clk = b.addPi(design.names().intern("clk"), 1);
const ObjId q = b.addRegisterOut(4, dff);
const ObjId next = b.add(Op::kAdd, 4, {q, b.addConst(4, 1)});
b.addRegisterIn(q, {next, clk});  // fanins in RegPinType order
b.addPo(design.names().intern("q"), q);

absl::StatusOr<Module> mod = std::move(b).finish();
absl::StatusOr<ModId> top = design.addModule(std::move(*mod));
```

### In-Place Editing: `Editor` (`Editor.h`)

`Editor` mutates one `Module` exclusively in place, supporting two edit modes:

* **`EditMode::kIncremental` *(default)*:** `replace()` rewrites all readers immediately, and fanout queries (`hasFanouts`, `numFanouts`, `fanouts`, `forEachFanout`) lazily build doubly linked fanout lists threaded through the fanin arena (zero per-fanout heap allocations) and maintain them in O(1) per edit. Supports all operations including `getOrAddFan()`, `transferFanouts()`, and `remove()`.
* **`EditMode::kBulk`:** Designed for single-pass topological rewrites (such as structural hashing or constant propagation). `replace()` records a deferred redirect (`resolve()` follows pending redirects) and marks non-PI `from` dead without maintaining fanout lists; redirects are applied in one linear pass on `applyRedirects()`, `lockFrozenNets()`, `sweep()`, `compact()`, `commit()`, or `~Editor()`. Until then, a replaced id passed as a fanin (including a `kPi`, which stays live) means its replacement; call `applyRedirects()` before using the original `kPi` again. Fanout queries, `getOrAddFan()`, `transferFanouts()`, and `remove()` are disallowed in `kBulk`.

Other core `Editor` operations:
* `sweep()` removes unreachable dead logic while keeping `kPi`, `kPo`, `kInst`, protected objects, readers of `frozen_locked` nets, `TriPort`/`TriPin`/`kTriDrive` roots, and mapped cell pin `kFan`s.
* `compact()` reclaims dead object slots and fanin arena holes, reorders the module topologically (`isOrdered() == true` if it is acyclic), migrates side tables, and returns `IdRemap`.
* `commit(design)` flushes redirects and runs `checkWellFormed()` when `DesignOptions::check_well_formed` is enabled.
* Errors (such as attribute violations, undriven loop-pair cycles, read-only pool insertions, or resource exhaustion; see `Editor.h`) leave the module unchanged and enter a sticky error state (`ok()`, `status()`); `reserve()` and `setInstModule()` return `absl::Status` directly without entering the sticky state.

### Editing Rules

Shared rules enforced by `Editor` and `ModuleBuilder` and verified per module by `checkWellFormed()`:

1. **Net:** Every object that produces a value owns a net, except `kLoopOut`, which shares the net of its `kLoopIn`'s driver. `kBuf`, `kFan`, and `kTriNet` own their own.
2. **Kept net (`keep_value`, `frozen`):** Never removed; surviving readers still read the same net after the edit.
3. **Locked net (`frozen_locked`):** Also keeps all its readers and gains no new one.
4. **Locked instance (`dont_touch`, `size_only`, `constrained`):** Never removed or replaced. Its fanins, `TriPin`s, data, and instance name cannot be edited.
   * `size_only` and `constrained` still allow resizing: a new library cell for a `kCell`, or a new register class for a `kRegOut`.
   * An instance without a name can still get its first one.
   * For a register, the rule covers both halves: an attribute on the `kRegOut` also locks its `kRegIn`.
   * Replacing the driver of a pin is an edit of the driver, so it can still move the pin to another net. Only `dont_touch` forbids that (next rule).
5. **`dont_touch` pins:** The pins of a `dont_touch` instance also stay on their nets when another object is edited. They can only move by a *takeover*: `replace(from, to)` in `kIncremental`, where `to` is a brand-new net that takes the place of `from`. A loop pair is on the net of its driver, so a pin can always move between the two.
   * `to` was added by this `Editor` (after its last `compact()`, if any) and has no reader, no net name, and no net protection.
   * `from` is not a `kPi` or `kLoopOut`, because the net that drives them stays.
   * `to` is not an object that shares or forwards another net: a port, `kConst`, `kUndriven`, `kLoopOut`, `kTriNet`, a wiring op (`kSlice`, `kConcat`, `kReplicate`, `kZext`, `kSext`), or a `kFan` of an older object.
6. **No undriven loop-pair cycle:** No `Editor` edit may make a `kLoopOut` feed itself through loop pairs alone, with or without attributes. (`ModuleBuilder::addLoopIn()` still accepts one; logic loops are allowed when cut by loop pairs and otherwise checked by `checkWellFormed()`.)
7. **Name and range:** A net's name and bit range are one value and are set together.
   * A protected net keeps its name and range. If it has no name yet, it can still get its first one.
   * An unprotected net can be renamed, including an input or output port.
   * The name of a `kLoopOut` is only an alias of its net. Without attributes of its own, a `kLoopOut` can be renamed even if its driver is protected: the net keeps the name of the driver.
8. **Aliases:** An alias is another way to reach an existing net: a placeholder, a plain `kBuf`, a loop pair, or an object replaced by another one.
   * An alias can give its name to a net that has no name and no protection. It never renames a net and never names a `kTriNet`. In `Editor`, only a `kRegOut` can give its name to a `kRegOut`.
   * If several aliases offer a name in `ModuleBuilder`, the closest one wins, plain `kBuf`s included, then the best one (`NetNamePriority.h`). After that, a register that is still unnamed takes the name of a bus bit that it drives.
   * A placeholder can also name the constant, `kUndriven`, or `kLoopOut` that drives it.
   * A protected placeholder declares a net. If it has a name and its driver has one too, it gets a net of its own on a new `kBuf`, even if both names are equal.
   * A protected placeholder that is driven in pieces declares one net per piece. Each piece takes its part of the name, such as `bus[0]`.
   * Declare a protected net once: name and protect either the object or one placeholder. A second declaration makes a second net with the same name, which `checkWellFormed()` rejects.
   * Example: a protected placeholder `a` is driven by a register. If the register has no name and no other reader, it becomes net `a`. If it is named `b`, `a` is a separate net on a new `kBuf`.
9. **Register instance name:** A locked register keeps its instance name, explicit or derived.
10. **Buffers and uniqueness:** Every live `kBuf` must carry protection before `commit()` (an edit may add a plain `kBuf` if it protects it before `commit()`). A `kBuf` cannot carry `frozen_locked`. Net names of protected nets are unique, also bit by bit after bit blasting. Explicit instance names are unique. Derived register instance names are not checked, because legal RTL can have an instance `q_reg` next to a register `q`. Code that writes a netlist must resolve such a clash, and explicit names win.
11. **Unchecked attributes:** `Editor::setObjAttributes()` is unchecked (callers grant or lift protection; `checkWellFormed()` verifies placement).

### Read-Only Queries

* **`FanoutIndex` (`FanoutIndex.h`):** Compact CSR read-only fanout table (`4 B / object + 4 B / fanin`) for non-mutating passes and concurrent module readers; validates staleness against `Module::revision()` via `isCurrent()`.
* **`WiringIndex` (`Wiring.h`):** Flattens arbitrary wiring chains to single-step `WireSegment` / `BitRef` lookups.
* **`Traversal.h`:** `topologicalOrder()`, `acyclicTopologicalOrder()`, `loopPairDriver()`, `bottomUpModuleOrder()`, and `acyclicBottomUpModuleOrder()`.

### Structural Validation: `checkWellFormed` (`WellFormed.h`)

`checkWellFormed(design, module)` and `checkWellFormed(design)` are the single source of truth for IR invariants (invoked automatically on `ModuleBuilder::install()` and `Editor::commit()` when `DesignOptions::check_well_formed` is set). They verify:

1. **Records & flags:** Known non-reserved ops; live fanins; sinks (`kPo`, state inputs, `kInst`, `kTriDrive`) never read as values; only `kInst` has width 0; `inline_const` iff `kConst` with width ≤ 32; `has_attr`/`has_loc` match side tables; reserved (`reserved0`/`reserved1`) and scratch mark bits are clear.
2. **Ports & names:** Valid, unique interned names across `inputs()`, `outputs()`, and `triPorts()`; port indices match list positions; unique net names of protected nets and unique explicit instance names; bit ranges match the width of their net.
3. **Op arity & widths:** Exact per-op fanin counts, width rules, slice bounds, shift/mux dimensions, and normalized 3-state constant bit planes.
4. **Multi-output & registers:** Bidirectional state-pair links, `RegClass` pin counts, mandatory `kData` and `kClock`, generic reset normal form, mapped cell pin counts, valid `kFan` owners/indices/widths, and 1-to-1 cell pin `kFan`s.
5. **Attributes & tri-states:** Consistent `ObjAttributes` placement, `frozenLocked`/`pinsFrozen` witness matching, valid loop-pair attributes (the rules of `isValidLoopPairAttrs()`, checked independently), live `TriPort` nets, sorted/disjoint/in-bounds `TriPin`s on live `kInst`s, and matching `kTriDrive` widths.
6. **Hierarchy & acyclicity:** Live child `ModId`s with matching port widths, acyclic instance hierarchy, consistent `frozen_by_parent` and `top()`, and no uncut combinational cycles (or strict `ObjId` ordering when `isOrdered()` is claimed).

---

## 12. Key Design Trade-Offs

| Area | Decision in L-IR | Rationale / Trade-Offs |
| :--- | :--- | :--- |
| **Hot object layout** | Fixed 16-byte `ObjRecord` (AoS) + contiguous fanin arena | Keeps op, flags, width, and fanin span on one cache line with zero per-object heap allocations; avoids pointer-chasing and expensive teardown. |
| **Nets** | Driver `ObjId` is the net (+ `kTriNet` for multi-driver/`inout`) | Avoids doubling object counts with explicit net objects that every pass must step through; multi-driver buses remain first-class without polluting single-driver logic. |
| **Op payloads** | 32-bit `data` + typed pools (`ConstPool`, `RegClassPool`, `LibCellTable`, `OperatorPool`) | Keeps `ObjRecord` at 16 bytes while providing deduplication, stable storage, and type safety without untyped leak-prone arenas. |
| **Canonical op set** | 53 canonical ops (importers lower sugar) | Keeps every optimization pass small, encodes signedness directly in the op, and gives structural hashing a single canonical shape per function. |
| **3-state constants + structural tri-state** | `(bits, x_mask)` constants; `z` modeled via `kTriNet`/`kTriDrive` | Keeps `z` out of combinational rewrites while preserving full SystemVerilog/Liberty tri-state and `inout` semantics. |
| **Registers** | `(kRegOut, kRegIn)` pair + per-module `RegClassPool` | Cuts combinational cycles structurally, gives O(1) Q↔D navigation, avoids combinatorial flop-op explosion, and enables lock-free per-module sequential passes. |
| **Multi-output objects** | Owner carries output 0; secondary outputs are `kFan` records | Preserves fixed 16-byte records and uniform single-value `ObjId` references across all passes. |
| **Fanouts** | Not stored on `Module`; derived on demand (`Editor` / `FanoutIndex`) | Zero memory and maintenance overhead for passes that only read fanins; O(1) incremental updates when needed. |
| **Attributes & names** | Sparse/adaptive side tables behind 1-bit presence flags | Unnamed, unconstrained internal objects pay 0 bytes in cold tables; deterministic scans iterate by `ObjId` rather than hash order. |
| **Hierarchy separator** | `'/'` with `'\\'` escape | Matches OpenSTA and ODB conventions directly, avoiding path translation during SDC lookup and export. |

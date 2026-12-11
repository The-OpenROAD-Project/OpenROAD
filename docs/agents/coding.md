# OpenROAD Coding Patterns

## Style Rules

### General C++ Guidelines
- Follow the Google C++ Style Guide.
- Use modern C++20 style and features.
- Always use braces for `if`/`else`/`for`/`while` bodies, even single
  statements.
- In code you write or modify, apply `const` wherever possible: local
  variables, member functions, `const T&`/`const T*` parameters, and
  by-value parameters in function definitions (not in declarations).
- Data members may be `const` when the type doesn't need to be copy- or
  move-assignable.
- Don't return by `const` value; it prevents moves.
- Use C++ casts, not C-style casts.
- When a new cross-module dependency would otherwise add a dependency
  on another module's implementation library (or a cycle), depend on
  the interface and look up the provider in `utl::ServiceRegistry`
  instead of having an instance passed in: `find<I>()` returns null
  when no provider is registered, `require<I>()` errors. See
  `openroad/utl/include/utl/ServiceRegistry.h` for conventions.

### Comments and Prose
- Keep existing comments unless they're clearly outdated or wrong.
- Add a brief one-line comment above non-obvious logic, workarounds,
  or complex blocks. Don't comment self-explanatory code.
- Comments describe current behavior; history and rationale for a
  change go in the commit message or PR.
  - Exception: keep the reason when the code would otherwise look
    wrong or removable (a non-obvious gotcha, the bug that forced
    this design). State it as a current constraint ("X must precede Y
    because …"), not as a narrative.
- Write in English, using American spelling (e.g., "color", "behavior").
- Use the Oxford comma.

### Functions
- Keep new functions under ~100 lines, and don't push an existing
  function past that. Don't split already-long functions as a side
  effect of a small change. Unit tests are exempt.
- Define non-trivial member functions out of line in the `.cpp`, so
  the class reads as an outline. A function's comment goes on its
  declaration.
  - A template used outside its class goes after the class in the
    header; a private member template goes in the cpp file if only called from there.
  - A function may be defined in the header to be inlined only when
    profiling shows the benefit.

### Debugging
- Trace bugs upstream: when a bug appears in output (e.g., Verilog),
  fix it where the data is created (e.g., `buffer_ports`,
  `remove_buffers`), not where it is serialized (e.g., `VerilogWriter`).

### Null Safety
- Don't add null checks for pointers that can't be null. Prefer
  references when null isn't a valid value (ODB objects are passed by
  pointer by convention).

## Common Coding Mistakes

### OpenROAD Message ID Duplicate Checker
`etc/find_messages.py` uses regex to match **literal numeric IDs** in
`logger->xxx(MODULE, NNNN, ...)` calls and flags any (MODULE, ID) pair
that appears more than once. Give each new message its own ID. Only when
one message is deliberately emitted from several call sites, define the ID
once as a named constant (the checker only counts literal IDs):
```cpp
constexpr int kMsgIdBufferInserted = 1234;
logger_->info(RSZ, kMsgIdBufferInserted, "...");
```

### OpenSTA Fork-only API
`openroad/sta` is the OpenROAD fork of OpenSTA, and OpenROAD must also
build against stock upstream OpenSTA (`parallaxsw/OpenSTA`). The fork
marks API that upstream lacks with `// OpenROAD fork:` on its
declaration (`grep -rn 'OpenROAD fork:' openroad/sta/include`) and
defines `STA_OPENROAD_FORK` for every dependent. Wrap each call to
fork-only API in `#ifdef STA_OPENROAD_FORK`. When stock OpenSTA can
give the same results, add an `#else` branch that does so, or omit it
when there is nothing to do (no corner Sdcs, for example). When it
cannot, and the user asked for the feature, the `#else` branch calls
`logger_->error(...)` saying it needs the OpenROAD fork of OpenSTA:
```cpp
#ifdef STA_OPENROAD_FORK
  sta->forkOnlyFunction(...);
#else
  // Stock OpenSTA path.
#endif
```
SWIG `%include`s of fork-only `.i` files take the same guard (see
`openroad/dbSta/src/dbSta.i`). Use the existing macro; don't add
per-feature macros.

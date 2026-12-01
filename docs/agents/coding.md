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

## Options Structs

A command with more than a few settings takes them as an options struct
declared once in C++ (`utl/Validate.h`). The struct's default member
initializers are the defaults; a static `schema()` names each field once with
its help, constraints and message id. That one declaration gives the Tcl
`-options` dict and the Tcl switches (`utl/OptionsArgs.h`: one per field, `-timing.nets_percentage` for
`timing.nets_percentage`, a flag for a bool, `-no_<field>` for a bool that is on by default, `-group.no_<field>` inside a group), the Python class (kwargs, dicts, attributes), the validation
(same message from C++, Python and Tcl), the `help` synopsis,
`describe_options`, `report_options` and the README table
(`describe_options -markdown`). See `gpl::PlaceOptions`
(`openroad/gpl/include/gpl/Replace.h`, schemas in `openroad/gpl/src/replace.cpp`),
`rsz::RepairDesignOptions` and `grt::GlobalRouteOptions`.

- **Adding an option**: one struct member with its default, one
  `.field("name", &S::name, <id>, "help", constraints...)` line (no id or
  constraints for a plain bool), and the README table regenerated. The Tcl
  switch, its help and the Python attribute follow; no `.i`, `.tcl` or
  Python change.
- **Embedding a sub-tool's options**: a member of the sub-tool's struct and a
  `.group("name", &S::member, "help")` line; the struct's initializer can
  override the sub-tool's defaults (`grt::GlobalRouteOptions g{.allow_congestion
  = true}`). Its fields become switches of the outer command
  (`-timing.repair_design.slew_margin`).
- **Converting a command**: struct + `schema()`; the C++ entry point takes
  the struct and calls `utl::validate(options, logger)`; the module init
  registers `utl::OptionsRegistry::get().add("command", S::schema(),
  aliases)` before its Tcl is evaluated, where `aliases` maps each old switch
  that differs from a generated name onto its dotted path; the Tcl proc keeps
  only the switches about how the command runs
  (`sta::parse_key_args ... keys {...} flags {...} 0`) and passes the rest of
  `$args` to a `%inline` function that calls `optionsFromArgs<S>(interp,
  args, "command")` (`openroad/options.i`); its `define_cmd_args` appends
  `[utl::options_synopsis_cmd command]`; the `-py.i` gets
  `%options_struct(ns::S, S)` (`openroad/options-py.i`).
- Names are snake_case, booleans are phrased positively, units are SI in
  C++ (tag a field `utl::Distance{}` etc. for the Tcl user-unit conversion),
  and a value that is "unset" is `std::optional`.
- Range checks belong in the schema, not in the Tcl proc or the algorithm;
  `utl::Validator` stays for one-off checks inside algorithms.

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

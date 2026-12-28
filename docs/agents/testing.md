# OpenROAD Testing Guide

OpenROAD has two types of tests: **integration tests** (Tcl) and **unit tests** (C++).

> For **where** new tests should live (the C++-first test pyramid) and **how** to
> handle DB/STA dependencies, see `testing-strategy.md`. This guide covers the
> mechanics of writing and registering a test.

## CAUTION -- Register Tests in Bazel

**Every new test MUST be registered in Bazel. A test missing from `BUILD` does not run in CI.**

| Registration File         | Block/Macro            |
| ------------------------- | ---------------------- |
| `openroad/<module>/test/BUILD` | `regression_test(...)` |

See "Adding a Tool, Source File or Test in Bazel" in `docs/contrib/DeveloperGuide.md` for the `BUILD` patterns.

## Integration Tests

Integration tests are Tcl scripts located at `openroad/<module>/test` or `openroad/<module>/test/tcl`.

### Running Integration Tests

Each name in a test list of `openroad/<module>/test/BUILD` becomes a Bazel target `<name>-tcl_test`.
A Python test becomes `<name>-py_test`.

```bash
bazelisk test --test_output=errors //openroad/rsz/test:buffer_ports1-tcl_test   # one test
bazelisk test --test_output=errors //openroad/rsz/test/...                      # all rsz tests
bazelisk query 'filter("repair.*hier", //openroad/rsz/test:all)'                # find tests by regex
```

In a module test directory with a `regression` link, use `./regression -R` to run tests whose labels match a regex.
You can also run the link by path from the repository root.

```bash
cd openroad/rsz/test
./regression -R 'repair.*hier' --test_output=errors
```

The script queries the test targets below `//openroad/<module>/...` whose label matches the regex, then runs them in one `bazelisk test` call.
Put `-R` and its regex before the Bazel test arguments.
It passes all other arguments to `bazelisk test`.
Without `-R`, it runs all tests of the module.
It fails when no test matches.
It does not select tests tagged `manual`; run them by label with `bazelisk test`.
It skips targets that are not compatible with the platform, for example GPU-only tests.
The regex cannot contain both `"` and `'`.
`--test_filter` selects gtest cases in a C++ test only.

### Creating a New Integration Test

Best practice reference: `openroad/rsz/test/repair_tie12_hier.tcl`

#### Issue Reproduction Tests

For issue reproductions, keep the test case minimal and focused on the failing tool behavior. When floorplanning or placement is not part of the bug, encode the small problem design directly in DEF and use `read_def` after loading the necessary LEF and Liberty files instead of running floorplanning or global placement. This keeps the test simpler and more stable across unrelated OpenROAD behavior changes. Use floorplanning or placement steps when those stages are part of the behavior under test.

#### Checklist

1. **Header comment**: First line must explain the test purpose
   ```tcl
   # [Brief description of the test]
   ```

2. **Set test name**: Used for output file generation
   ```tcl
   set test_name <integration_test_name>
   ```

3. **Output naming with `make_result_file`**: Use for temporary output files
   ```tcl
   set verilog_filename "${test_name}.v"
   set out_verilog [make_result_file $verilog_filename]
   write_verilog $out_verilog
   ```

4. **Verification with `diff_file`**: Compare against golden files
   ```tcl
   diff_file ${test_name}.vok $out_verilog
   ```

5. **Generate `<test_name>.ok` file**: Create golden test log by executing the script, redirecting stdout, and removing the openroad banner at the top.

6. **Registration**: add `<test_name>` to the module's compulsory list (`COMPULSORY_TESTS` or `TESTS`) in `openroad/<module>/test/BUILD`. Another list (`PASSFAIL_TESTS`, `PY_TESTS`) also runs by default when the module's `ALL_TESTS` includes it, or its `test/BUILD` registers it, without a `manual` tag, so check the module's `test/BUILD`. Names tagged `manual` do not run in CI by default. Copy `data` and `tags` from a neighboring entry, so `<test_name>.ok` and the inputs are in the runfiles

### Test Framework Flags
- `-no_splash -no_init -exit`

### Golden File Notes
- `.ok` = log golden file (full stdout), `.vok` = verilog golden file
- **`diff_file` reports only the first difference** -- when regenerating golden files, regenerate the entire output file rather than relying on incremental diffs.

## Unit Tests

Unit tests are C++ files located at `openroad/<module>/test/cpp`.

### Test Registration
- Bazel: `openroad/<module>/test/BUILD` or `openroad/<module>/test/cpp/BUILD`
  - Run with `bazelisk test //openroad/<module>/test:<name>` or `//openroad/<module>/test/cpp:<name>`, where `<name>` is the `cc_test` name.

## Python Unit Tests

Python binding tests can be plain `unittest` modules run as Bazel `py_test`
targets on the hermetic interpreter, one test method per behavior. The
example is `python/openroad/openroad_test.py`:

```starlark
load("@rules_python//python:defs.bzl", "py_test")

py_test(
    name = "openroad_test",
    size = "small",
    srcs = ["openroad_test.py"],
    deps = ["//python/openroad:openroadpy"],
)
```

`//python/openroad:openroadpy` provides `import openroad` and the per-tool
modules (`import odb`, `import ant`, ...) from `python/modules`, the same
names the wheel installs. Each tool module
has only its own API; all of them load from one library,
`_openroad.so`, so they share one copy of the C++ state. Keep each `Tech`
alive while its `Design` or the module-level functions (`set_thread_count`,
...) are in use.

### The openroad wheel

`bazelisk build //python/openroad:openroad_wheel` builds an abi3 wheel.
Use `pip install` to install it in a compatible CPython virtual environment.
For the minimum Python version and target platform, see `python_requires` and `platform` in `python/openroad/BUILD`.
`PYTHON_STABLE_API_DEFINE` in `bazel/python_wrap_cc.bzl` sets `Py_LIMITED_API` for the C++ bindings.
`//python/openroad:wheel_test` checks that it imports in a fresh interpreter
without the Bazel runfiles.

## Failures in Only One Build Mode

Bazel builds `-c opt` by default, locally and in CI. To reproduce a
failure that shows only in a Debug build, use `bazelisk test -c dbg ...`.
`--config=release` only adds `--stamp` and implies `opt`; it is not
a Debug/Release switch.

When a test passes in one mode and fails in the other, check for:
- **Uninitialized memory**: neither mode initializes it, but at `-O0`
  reads often happen to see zeros, so the bug hides in Debug. This
  includes floats that read as zero in Debug and garbage or subnormal
  values in `opt`. Look for members missing a default initializer.
- **Memory errors** (out-of-bounds access, use-after-free) can also
  behave differently by mode. Run `bazelisk test --config=asan ...`;
  ASan does not detect uninitialized reads.
- **nullptr through custom hashers**: e.g., passing a null `Pin*` to
  `PinIdHash` can crash.

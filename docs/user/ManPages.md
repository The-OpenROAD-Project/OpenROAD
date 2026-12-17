# Man pages

OpenROAD includes a `man` Tcl command that displays manual pages for the OpenROAD CLI, module Tcl commands, and logger messages inside an interactive OpenROAD session.

## Manual page levels

The `man` command searches three manual levels:

- Level 1 (`cat1`): Top-level `openroad` CLI command (for example, `man openroad`).
- Level 2 (`cat2`): Individual module Tcl commands (for example, `man clock_tree_synthesis`).
- Level 3 (`cat3`): Info, warning, and error messages by ID (for example, `man CTS-0001`).

## Syntax

```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets are required.
```

```tcl
man
    name
    [-manpath manpath]
    [-no_pager]
```

## Options

| Switch Name | Description |
| ----- | ----- |
| `name` | Name of the command or message ID to query. The type is `string`. Required. |
| `-manpath` | Path to the directory that contains the `cat1`, `cat2`, and `cat3` folders (for example, `/path/to/OpenROAD/bazel-bin/docs/cat` for Bazel builds or `/path/to/OpenROAD/docs/cat` for Make builds). Use an absolute path or `$env(HOME)`; Tcl 9 does not expand `~`. The type is `string`. The default is `<prefix>/share/openroad/man/cat` for an installed binary, or `bazel-bin/docs/cat` under `bazelisk run`. If the given path does not contain `cat1`, `man` falls back to the default path. |
| `-no_pager` | Print the entire manual page at once without interactive paging. By default, CLI sessions display 40 lines at a time and GUI sessions disable paging automatically. |

## Examples

Query the CLI manual page, a module Tcl command, or a logger message ID:

```tcl
man openroad
man clock_tree_synthesis
man CTS-0001
```

Point `man` at a local Bazel build of the generated `cat` pages without interactive paging (use `/path/to/OpenROAD/docs/cat` for Make builds):

```tcl
man openroad -manpath /path/to/OpenROAD/bazel-bin/docs/cat -no_pager
```

## Building and installing man pages

Build the man pages with Bazel:

```shell
bazelisk build //docs:man_pages
```

`//:install` builds and installs the generated man pages with OpenROAD.
See [Building OpenROAD](Build.md) for installation details and [docs/README.md](https://github.com/The-OpenROAD-Project/OpenROAD/blob/master/docs/README.md) for the full Bazel and Make documentation build instructions.

For the full `utl` module reference, see [Utilities](https://openroad.readthedocs.io/en/latest/main/openroad/utl/README.html).
For the documentation parser and man-page test suite, see [Man pages Test Framework](../src/test/README.md).

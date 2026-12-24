# OpenDB

The OpenDB (`odb`) module in OpenROAD is a design database to support tools for physical
chip design. It was originally developed by Athena Design Systems.
Nefelus, Inc. acquired the rights to the code and open-sourced it with BSD-3 license
in 2019 to support the DARPA OpenROAD project.

The original OpenDB data model was based on version 5.6 of the LEF (library) and DEF (design) formats.
OpenDB also has a binary format that saves and loads designs much faster than LEF and DEF.

The Si2 parser releases are listed in `src/lef/README.md` and `src/def/README.md`.
OpenDB supports a subset of the syntax these parsers accept.
For example, the DEF parser accepts `MASK` on routing blockages, but the OpenDB reader reports it as unsupported.

The DEF writer defaults to version 5.8.
The LEF writer uses version 5.8 for abstract LEF and the technology's LEF version for library LEF.

OpenDB uses the C++ standard set by `--cxxopt` (`-std=`) in the repository's `.bazelrc`.
Its iterators follow the C++ standard library conventions.
The classes are designed to be fast enough to base an application on without
having to copy them into application-specific structures.

## Commands

```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets `-param2 param2` are required.
```

## Directory structure

```
include/odb/db.h - public header for all database classes
src/db - private/internal database representations
src/lefin - LEF reader
src/lefout - LEF writer
src/defin - DEF reader
src/defout - DEF writer
```

## Database API

We are still working on documenting the APIs.  We have over 1,800 objects
and functions that we are still documenting (for Tcl and Python).
**Contributions are very welcome in this effort**. Find starting points below.

## Python

The Python API ships as the `openroad` wheel; see
[Python API](../../docs/user/Bazel.md#python-api-the-openroad-wheel). After
installing it, list the exposed classes with:
```
import openroad
import odb
print(', '.join(dir(openroad)))
print(', '.join(dir(odb)))
```

## C++

All public database classes are defined in `db.h`. These class definitions
provide all functions for examining and modifying the database objects. The
database is an object itself, so multiple database objects can exist
simultaneously (no global state).

`dbTypes.h` defines types returned by database class member functions.

All database objects are in the `odb` namespace.

-   `dbChip`
-   `dbBlock`
-   `dbTech`
-   `dbLib`

All database objects have a 32bit object identifier accessed with the
`dbObject::getOID` base class member function that returns a `uint32_t`. This
identifier is preserved across save/restores of the database so it should
be used to reference database object by data structures instead of pointers
if the reference lifetime is across database save/restores. OIDs allow the
database to have exactly the same layout across save/restores.

The database distance units are **nanometers** and use the type `uint32_t`.

### Create Physical Cluster

Description TBC.

```tcl
create_physical_cluster cluster_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `cluster_name` | Name of cluster. |


### Create Child Physical Clusters

Description TBC.

```tcl
create_child_physical_clusters 
    [-top_module]
or 
create_child_physical_clusters 
    [-modinst path] 
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `top_module` | TBC. |
| `-modinst` | TBC. |

### Create NDR

Description TBC.

```tcl
create_ndr
    -name name
    [-spacing val]
    [-width val]
    [-via val]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-name` | TBC. |
| `-spacing` | TBC. |
| `-width` | TBC. |
| `-via` | TBC. |

### Set NDR Layer Rule

This command sets a non-default rule (NDR) for a specific routing layer.

<!-- checker: skip -->
```tcl
set_ndr_layer_rule
    tech
    ndr
    layerName
    input
    isSpacing
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `tech` | Technology database object. |
| `ndr` | NDR database object to apply the rule to. |
| `layerName` | Name of the routing layer. |
| `input` | Spacing or width value (absolute in microns, or multiplier using `*N` syntax). |
| `isSpacing` | Boolean — `1` to set spacing, `0` to set width. |

### Set NDR Rules

This command sets non-default rules for spacing or width across all or a range of routing layers.

<!-- checker: skip -->
```tcl
set_ndr_rules
    tech
    ndr
    values
    isSpacing
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `tech` | Technology database object. |
| `ndr` | NDR database object to apply the rules to. |
| `values` | Single value (applied to all layers) or a list of `{layer value}` pairs. |
| `isSpacing` | Boolean — `1` to set spacing, `0` to set width. |

### Set Routing Auto-Taper

This command controls the detailed router's auto-taper behavior on a per-net basis. By default the detailed router tapers non-default-rule (NDR, i.e. wide) nets down to minimum width near pin connections so that they fit the pin access geometry. For some nets (for example wide analog/pad traces) this
tapering is undesirable and the net must keep its full NDR width all the way to the pin. The setting is stored on `dbNet` and honored by the detailed
router. It only affects nets that have an NDR assigned.

```tcl
set_routing_auto_taper
    (-net name | -all_clocks)
    (-enable | -disable)
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-net` | Name of the net to mark. Mutually exclusive with `-all_clocks`. |
| `-all_clocks` | Apply to all clock nets. Mutually exclusive with `-net`. |
| `-disable` | Disable auto-taper for the selected net(s), keeping the full NDR width all the way to the pin. |
| `-enable` | Enable auto-taper for the selected net(s), restoring the default behavior. Exactly one of `-enable` or `-disable` must be given. |

### Create Voltage Domain

Description TBC.

```tcl
create_voltage_domain
    domain_name
    -area {llx lly urx ury}
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-domain_name` | TBC. |
| `-area` | TBC. |

### Delete Physical Cluster

Description TBC.

```tcl
delete_physical_cluster cluster_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `cluster_name` | TBC. |

### Delete Voltage Domain

Description TBC.

```tcl
delete_voltage_domain domain_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `domain_name` | TBC. |

### Assign Power Net

Description TBC.

```tcl
assign_power_net 
    -domain domain_name
    -net snet_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-domain_name` | TBC. |
| `-net` | TBC. |

### Assign Ground Net

Description TBC.

```tcl
assign_ground_net
    -domain domain_name
    -net snet_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-domain_name` | TBC. |
| `-net` | TBC. |

### Add to Physical Cluster

Description TBC.

```tcl
add_to_physical_cluster
    [-modinst path]
    cluster_name
or 
add_to_physical_cluster
    [-inst inst_name]
    cluster_name
or
add_to_physical_cluster
    [-physical_cluster cluster_name]
    cluster_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-modinst` | TBC. |
| `-inst` | TBC. |
| `-physical_cluster` | TBC. |
| `cluster_name` | TBC. |

### Remove From Physical Cluster

Description TBC.

```tcl
remove_from_physical_cluster
    [-parent_module module_name]
    [-modinst modinst_name]
    cluster_name
or
remove_from_physical_cluster
    [-inst inst_name]
    cluster_name
or
remove_from_physical_cluster
    [-physical_cluster cluster_name]
    cluster_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-parent_module` | TBC. |
| `-modinst` | TBC. |
| `-inst` | TBC. |
| `-physical_cluster` | TBC. |
| `-cluster_name` | TBC. |

### Report Physical Clusters

Description TBC.

```tcl
report_physical_clusters
```

### Report Voltage Domains

Description TBC.

```tcl
report_voltage_domains
```

### Report Group

Description TBC.

```tcl
report_group group
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `group` | TBC. |

### Write Guides

This command writes global routing guides, which can be used as input 
for global routing.

Example: `write_guides route.guide`.

```tcl
write_guides file_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `file_name` | Guide file name. |

### Write Macro Placement

This command writes macro placement.

```tcl
write_macro_placement file_name
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `file_name` | Macro placement file name. |

### Design Is Routed

This command checks if the design is completely routed.

```tcl
design_is_routed [-verbose]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `verbose` | Flag that allow the command to show all the nets that are not routed. |


### Create Blockage

This command provides a unified interface for creating placement blockages. The command supports hard, soft, and partial blockages with flexible configuration options.

```tcl
create_blockage 
    -region {x1 y1 x2 y2}
    [-inst instance] 
    [-max_density density] 
    [-soft]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `region` | (required) Blockage coordinates in microns. For example, {0 0 10 10} |
| `inst`   | (optional): Associate blockage with a specific instance.  |
| `max_density`   | (optional): Maximum density for partial blockages (0-100).  |
| `soft`   | (optional): Create a soft blockage only blocked during initial placement.  |


### Create Routing Obstruction

This command provides a unified interface for creating routing blockages.

```tcl
create_obstruction
    -region {x1 y1 x2 y2}
    -layer layer
    [-inst instance]
    [-slot]
    [-fill]
    [-except_pg]
    [-min_spacing space]
    [-effective_width width]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `region` | (required) Obstruction coordinates in microns. For example, {0 0 10 10} |
| `layer`| (required) Layer to apply the obstruction on. |
| `inst` | (optional): Associate obstruction with a specific instance.  |
| `slot` | (optional): Mark as a slot obstruction.
| `fill` | (optional): Mark as a fill obstruction.
| `min_spacing` | (optional): Add a minimum spacing to the obstruction.  |
| `effective_width` | (optional): Add an effective width to the obstruction.  |


### Set Halo

This command provides a unified interface for setting halos for instances. Supports hard and soft halos.

```tcl
set_halo
    -halo size|{width height}|{left bottom right top}
    [-instance instance]
    [-apply_to_all_macros]
    [-soft]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `halo` | (required) Halo values for each side. Left and bottom are used for right and top if the latter are omitted. |
| `instance` | (optional): Instance associated with the halo. This or `apply_to_all_macros` is required.  |
| `apply_to_all_macros` | (optional): Apply to all macros in the design. This or `instance` is required. |
| `soft` | (optional): Mark the halo as soft, hard otherwise.


### Report 3DIC Summary

Prints a structural summary of a 3DIC (3DBlox) design loaded via `read_3dbx`:
the chiplet, top-level chip-net, 3D bond-region and bump-pad counts, plus each
chip instance and the chiplet master it references. Useful as a post-read
sanity check before cross-chiplet timing. Takes no arguments.

```tcl
report_3dic_summary
```


## Example scripts

After building successfully with `bazelisk build //:openroad`, run the
OpenROAD shell from the repository root using `bazel-bin/openroad/openroad`.
An example usage:

```
set db [odb::dbDatabase_create]
set lib [odb::read_lef $db ./openroad/odb/test/data/gscl45nm.lef]
```

You can find examples on using the API from Tcl under `test/tcl/` directory.

For a Tcl shell with only the odb module loaded, build the standalone `odbtcl` binary with `bazelisk build //openroad/odb/src/swig:odbtcl`.
Run it as `bazel-bin/openroad/odb/src/swig/odbtcl [script.tcl]`.
The test `bazelisk test //openroad/odb/test:odbtcl_test` runs some of the `test/tcl/` scripts with this binary.

The full set of the Tcl commands exposed is defined by the SWIG interface files
`openroad/odb/src/swig/common/odb.i` and `openroad/odb/src/swig/tcl/*.i`.

### All pin placed

This command checks if the IO pins of the design have a placement status of `PLACED`, `LOCKED`, `FIRM`, or `COVER`. Return `1` if true, and `0` if false.

```tcl
all_pins_placed
```

### Add 3DBlox Alignment Marker Rule

This command registers a 3DBlox alignment marker rule between two cell masters. The 3DBlox checker uses these rules to verify that paired alignment marker instances on bonded chiplets are co-located and (optionally) match a relative orientation constraint.

```tcl
add_3dblox_alignment_marker_rule
    [-lib_a lib_a]
    -master_a master_a
    [-lib_b lib_b]
    -master_b master_b
    [-tolerance tolerance_um]
    [-relative_orientations relative_orientations]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-lib_a` | Optional library to scope `-master_a` lookup. Required only when the master name is ambiguous across libraries. |
| `-master_a` | Cell master used as side A of the alignment pair. |
| `-lib_b` | Optional library to scope `-master_b` lookup. |
| `-master_b` | Cell master used as side B of the alignment pair. |
| `-tolerance` | Maximum allowed center-to-center misalignment in microns. Must be positive. Defaults to 0 (exact alignment required). |
| `-relative_orientations` | Optional Tcl list of allowed orientations of master_b relative to master_a (e.g. `{R0 MY}`). When omitted, orientations are not constrained. |

## Regression tests

There are a set of regression tests in `./test`. For more information, refer to this [section](../../README.md#regression-tests). 

Simply run the following command:

```shell
bazelisk test //openroad/odb/...
```

## Database Internals

The internal description included here is paraphrased from Lukas van Ginneken
by James Cherry.

The database separates the implementation from the interface, and as a result,
each class becomes two classes, a public one and a private one. For instance,
`dbInst` has the public API functions, while class `_dbInst` has the private
data fields.

The objects are allocated in dynamically resizable tables, the implementation
of which is in `dbTable.hpp`. Each table consists of a number of pages,
each containing 128 objects. The table contains the body of the `struct`,
not a set of pointers. This eliminates most of the pointer overhead while
iteration is accomplished by stepping through the table. Thus, grouping these
objects does not require a doubly-linked list and saves 16 bytes per object
(at the cost of some table overhead). Each object has an id, which is the
index into the table. The lowest 7 bits are the index in the page, while
the higher bits are the page number. Object id's are persistent when saving
and reading the data model to disk, even as pointer addresses may change.

Everything in the data model can be stored on disk and restored from disk
exactly the way it was. An extensive set of equality tests and diff functions
make it possible to check for even the smallest deviation. The capability
to save an exact copy of the state of the system makes it possible to create
a checkpoint. This is a necessary capability for debugging complex systems.

The code follows the definition of LEF and DEF closely and reflects many of
the idiosyncrasies of LEF and DEF. The code defines many types of objects
to reflect LEF and DEF constructs although it sometimes uses different
terminology, for instance, the object to represent a library cell is called
`dbMaster` while the LEF keyword is MACRO.

The data model supports the EEQ and LEQ keywords (i.e., electrically equivalent
and logically equivalent Masters), which could be useful for sizing. However,
it does not support any logic function representation. In general, there is
very limited support for synthesis-specific information: no way to represent
busses, no way to represent logic function, very limited understanding of
signal flow, limited support of timing information, and no support for high
level synthesis or test insertion.

The db represents routing as in DEF, representing a trace from point to point
with a given width. The layout for a net is stored in a class named `dbWire`
and it requires a special `dbWireDecoder` (which works like an iterator)
to unpack the data and another `dbWireEncoder` to pack it. The data model
does not support a region query and objects that are in the same layer are
scattered about the data model and are of different classes.

This means that whatever tool is using the layout information will have to
build its own data structures that are suitable to the layout operations
of that tool. For instance, the router, the extractor, and the DRC engine
would each have to build their unique data structures. This encourages
batch mode operation (route the whole chip, extract the whole chip, run
DRC on the whole chip).

## Limitations

## LICENSE

BSD 3-Clause License. See [LICENSE](../../LICENSE) file.

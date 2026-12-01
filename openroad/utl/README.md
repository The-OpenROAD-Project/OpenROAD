# Utilities

The utility module contains the `man` command.

## Commands

```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets `-param2 param2` are required.
```

### Prometheus Metrics

OpenROAD includes a metrics endpoint server that can track internal tool metrics over time.

![page](../../docs/images/grafana.png)

To use this feature you need to do the following start the prometheus and grafana collectors

[Detailed instructions](../../etc/monitoring/README.md):
```shell
$ cd etc/monitoring
$ docker compose up -d
```

This will start a grafana endpoint ready to collect from the OpenROAD application you would
like to track. By default it's looking for an http server running on port 8080 on your localhost.

To start the metrics endpoint in OpenROAD, run:
```tcl
utl::startPrometheusEndpoint 8080
```

This is all configurable in the docker compose file, and you should be able to access grafana by going to
http://localhost:3000 username: admin, password: grafana. Go to the dashboard tab and click service,
then OpenROAD to see the pre-made dashboard.

## Man installation

The `man` command can be installed optionally as part of the OpenROAD
binary. For more instructions, please refer to [here](manREADME.md).

### Man

The `man` command in OpenROAD is similar in functionality to Unix
(and Unix-like operating systems such as Linux) . It is used to 
display the manual pages for various applications, tools and error 
messages. These manual pages provide detailed information about how
to use a particular command or function, along with its syntax and options.

This can be used for a range of commands in different levels as follows:
- Level 1: Top-level openroad command (e.g. `man openroad`)
- Level 2: Individual module commands (e.g. `man clock_tree_synthesis`)
- Level 3: Info, error, warning messages (e.g. `man CTS-0001`)

```tcl
man
    name
    [-manpath manpath]
    [-no_pager]
```

#### Options

| Switch Name | Description | 
| ----- | ----- |
| `name` | Name of the command/message to query. |
| `-manpath` | Include optional path to man pages (e.g. ~/OpenROAD/docs/cat). |
| `-no_pager` | This flag determines whether you wish to see all of the man output at once. Default value is `False`, which shows a buffered output. |

## Example scripts

You may run various commands or message IDs for man pages.
```
man openroad
man clock_tree_synthesis
man CTS-0005
```

### Options Structs

Commands whose settings are an options struct (`global_placement`,
`repair_design`, `global_route`) take `-options dict`, the whole struct as a
nested Tcl dict (dotted keys work too), and one switch per field of the
struct; a switch after `-options` overrides the dict.
The switch is the field's dotted path: a key with a value
for a number, string or list, a flag for a bool (`-no_<field>` for a bool that is on by default, `-group.no_<field>` inside a group). Fields of an embedded sub-tool struct are switches
too, so `global_placement -timing.repair_design.slew_margin 5` reaches the
`repair_design` run inside the placer. Older switch names remain accepted as
aliases. The same struct, with the same names, defaults and checks, is the
Python class the command's module exports (e.g. `gpl.PlaceOptions`).

<!-- checker: skip -->
```tcl
global_placement -density 0.72 -timing.enabled -timing.nets_percentage 15 \
  -timing.repair_design.slew_margin 5
global_placement -options {density 0.72 timing {enabled true nets_percentage 15}}
set opts [default_options global_placement]
dict set opts timing.nets_percentage 15
global_placement -options $opts -density 0.72
global_placement -density 0.72 -timing_driven -timing_driven_nets_percentage 15 ;# aliases
```

The commands below work on any registered options struct.

### describe_options

Lists every switch of a command with its type, default, limits and
description.  `-markdown` prints the table used in the README.

```tcl
describe_options command [-markdown]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `command` | A command with an options struct, e.g. `global_placement`. |
| `-markdown` | Print the options table in Markdown. |

### default_options

Returns the default options of a command as a dict, to be edited with
`dict set` and passed back with `-options`.

```tcl
default_options command
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `command` | A command with an options struct. |

### report_options

Shows the values a command runs with for the given switches: every option,
with a `*` on the values that differ from the defaults.

<!-- checker: skip -->
```tcl
report_options command [switches...]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `command` | A command with an options struct. |
| `switches...` | The command's switches to resolve; none for the defaults. |

### tee

Redirect a commands output to a file and standard out.

```tcl
tee (-file filename | -variable name)
    [-append]
    [-quiet]
    command
```

#### Options

| Switch Name | Description | 
| ----- | ----- |
| `-file filename` | File to redirect output into. |
| `-variable name` | Direct output into a variable. |
| `-append` | Append to file. |
| `-quiet` | Do not send output to standard out. |
| `command` | Command to execute. |

## Example scripts

```
tee -file output.rpt { report_design_area }
tee -quiet -file output.rpt { report_floating_nets }
```

## Regression tests

There are a set of regression tests in `./test`. For more information, refer to this [section](../../README.md#regression-tests). 

For information regarding the Man page test framework, refer to this
[link](../../docs/src/test/README.md).

You should also be aware of the [README](../../docs/contrib/ReadmeFormat.md) and [Tcl](../../docs/contrib/TclFormat.md) format enforced to ensure
accurate parsing of man pages. 

Simply run the following command:

```shell
bazelisk test //openroad/utl/...
```

## Limitations

## References

## Authors

MAN command is written by Jack Luar with guidance from members of the OpenROAD team,
including: Cho Moon, Matt Liberty. 

## License

BSD 3-Clause License. See [LICENSE](../../LICENSE) file.

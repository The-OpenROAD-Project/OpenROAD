# Utilities

The utility module (`utl`) provides Prometheus metrics export (`utl::startPrometheusEndpoint`), interactive manual pages (`man`), and output redirection (`tee`).

## Commands

```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets `-param2 param2` are required.
```

### Prometheus Metrics

OpenROAD includes a metrics endpoint server that can track internal tool metrics over time.

![Grafana dashboard](../../docs/images/grafana.png)

To use this feature, start the Prometheus and Grafana collectors as described in the [monitoring instructions](../../etc/monitoring/README.md):

```shell
cd etc/monitoring
docker compose up -d
```

This starts a Grafana endpoint configured to scrape an HTTP server on `localhost:8080`.
The configuration is controlled by the Docker Compose file.
Open `http://localhost:3000` (username `admin`, password `grafana`), go to the Dashboards tab, and select `service` and then `OpenROAD` to view the pre-made dashboard.

To start the metrics endpoint in OpenROAD, run:

```tcl
utl::startPrometheusEndpoint port
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `port` | TCP port for the Prometheus HTTP metrics endpoint (for example, `8080`). The type is `int`. Required. |

### Man

The `man` command in OpenROAD displays manual pages for the OpenROAD CLI, module commands, and logger messages.
Each manual page documents a command or message ID along with its syntax and options.

The `man` command searches three manual levels:

- Level 1: Top-level `openroad` command (for example, `man openroad`)
- Level 2: Individual module commands (for example, `man clock_tree_synthesis`)
- Level 3: Info, warning, and error messages (for example, `man CTS-0001`)

```tcl
man
    name
    [-manpath manpath]
    [-no_pager]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `name` | Name of the command or message ID to query. The type is `string`. Required. |
| `-manpath` | Path to the directory that contains the `cat1`, `cat2`, and `cat3` folders (for example, `~/OpenROAD/docs/cat`). The type is `string`. The default is the installed OpenROAD docs `cat` directory. |
| `-no_pager` | Print the entire manual page at once without interactive paging. By default, CLI sessions display 40 lines at a time and GUI sessions disable paging automatically. |

### tee

Redirect a command's output to a file or Tcl variable and standard output.

```tcl
tee (-file filename | -variable name)
    [-append]
    [-quiet]
    command
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-file filename` | File path to write command output to. The type is `string`. One of `-file` or `-variable` is required. |
| `-variable name` | Tcl variable name to store command output in. The type is `string`. One of `-file` or `-variable` is required. |
| `-append` | Append output to the target file or variable instead of overwriting it. |
| `-quiet` | Do not send output to standard output. |
| `command` | Tcl command block to execute. Required. |

## Example scripts

Start the Prometheus metrics endpoint:

```
utl::startPrometheusEndpoint 8080
```

Query CLI, command, and message manual pages:

```
man openroad
man clock_tree_synthesis
man CTS-0005
```

Redirect command output with `tee`:

```
tee -file output.rpt { report_design_area }
tee -quiet -file output.rpt { report_floating_nets }
```

## Man installation

Man pages are built and installed separately from the OpenROAD binary with `bazelisk build //docs:man_pages` and `//:install`.
For full build instructions, see [docs/README.md](https://github.com/The-OpenROAD-Project/OpenROAD/blob/master/docs/README.md) or [manREADME.md](manREADME.md).

## Regression tests

There are a set of regression tests in `./test`.
For more information, refer to this [section](../../README.md#regression-tests).

For information regarding the Man page test framework, refer to this [link](../../docs/src/test/README.md).

You should also be aware of the [README](../../docs/contrib/ReadmeFormat.md) and [Tcl](../../docs/contrib/TclFormat.md) format enforced to ensure accurate parsing of man pages.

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

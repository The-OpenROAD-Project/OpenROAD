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

This starts Prometheus configured in `etc/monitoring/prometheus/prometheus.yml` to scrape `host.docker.internal:8080`, with Grafana using Prometheus as its data source.
Open Grafana at `http://localhost:3000` (username `admin`, password `grafana`), go to the Dashboards tab, and select `Services` and then `OpenROAD` to view the pre-made dashboard.

Start the metrics endpoint in OpenROAD with the following syntax (for example, `utl::startPrometheusEndpoint 8080`):

```tcl
utl::startPrometheusEndpoint port
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `port` | TCP port for the Prometheus HTTP metrics endpoint (for example, `8080`). The type is `int` in the range `[0-65535]`; `0` lets the OS choose an ephemeral port. Required. |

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
| `-manpath` | Path to the directory that contains the `cat1`, `cat2`, and `cat3` folders (for example, `/path/to/OpenROAD/bazel-bin/docs/cat` for Bazel builds or `/path/to/OpenROAD/docs/cat` for Make builds). Use an absolute path or `$env(HOME)`; Tcl 9 does not expand `~`. The type is `string`. The default is `PREFIX/share/openroad/man/cat` for an installed binary, or `bazel-bin/docs/cat` under `bazelisk run`. If the given path does not contain `cat1`, `man` falls back to the default path. |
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
| `-file` | File path to write command output to. The type is `string`. One of `-file` or `-variable` is required. |
| `-variable` | Tcl variable name to store command output in. The type is `string`. One of `-file` or `-variable` is required. |
| `-append` | Append output to the target file or variable instead of overwriting it. |
| `-quiet` | Do not send output to standard output. |
| `command` | Tcl command block to execute. The type is `string`. Required. |

## Example scripts

Start the Prometheus metrics endpoint:

```tcl
utl::startPrometheusEndpoint 8080
```

Query CLI, command, and message manual pages:

```tcl
man openroad
man clock_tree_synthesis
man CTS-0001
```

Redirect command output with `tee`:

```tcl
tee -file output.rpt { report_design_area }
tee -append -quiet -file output.rpt { report_floating_nets }
tee -variable area_rpt { report_design_area }
```

## Man installation

Build man pages standalone with `bazelisk build //docs:man_pages`, or build and install them with OpenROAD using `bazelisk run //:install`.
See the [Man pages guide](https://openroad.readthedocs.io/en/latest/user/ManPages.html) for usage examples and [docs/README.md](https://github.com/The-OpenROAD-Project/OpenROAD/blob/master/docs/README.md) for the full Bazel and Make documentation build instructions.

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

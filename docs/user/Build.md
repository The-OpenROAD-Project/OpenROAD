# Installing OpenROAD

OpenROAD is built with [Bazel](Bazel.md).
Install the [prerequisites](#prerequisites), then build and install with GUI support:

``` shell
bazelisk run --//:platform=gui //:install
```

See [Bazel](Bazel.md) for testing, profiling and build configurations.

```{note}
The CMake build was removed on Nov. 1, 2026.
Bazel is the only supported build system.
```

## Clone Repository

The first step is to download the repository:

``` shell
git clone --recursive https://github.com/The-OpenROAD-Project/OpenROAD.git
cd OpenROAD
```

OpenROAD git submodules (cloned by the `--recursive` flag) are located in `openroad/`.

```{note}
There are several methods for obtaining OpenROAD (in order of recommendation):
prebuilt binaries, Docker, and building from source with Bazel.
```

## Build and install with Bazel

### Prerequisites

Install `bazelisk` and the system libraries that the Bazel build needs.
Bazel is the default build system of `DependencyInstaller.sh`:

``` shell
sudo ./etc/DependencyInstaller.sh
```

Add `-no-gui` to skip the GUI-only libraries when you build the CLI-only binary.
Add `-bazel-dev` to install the Bazel developer tools, such as `buildifier`.

```{note}
`DependencyInstaller.sh` installs `bazelisk` to `/usr/local/bin` by default.
To put it in `~/.local/bin`, split the steps:

    sudo ./etc/DependencyInstaller.sh -base
    ./etc/DependencyInstaller.sh -common -local
```

On macOS, do not use `sudo`.
`./etc/DependencyInstaller.sh` installs `bazelisk` with Homebrew.
Install the Xcode command line tools first with `xcode-select --install`.

You can also install [bazelisk](https://bazel.build/install/bazelisk) yourself.
`bazelisk` reads the `.bazelversion` file and downloads the matching Bazel.

### Build and install with the GUI

Build OpenROAD with GUI support and install into `../install/OpenROAD/bin`:

    bazelisk run --//:platform=gui //:install

To install to a custom location, e.g. `/tmp/myinstall`:

    bazelisk run --//:platform=gui //:install -- /tmp/myinstall

To produce an `openroad.tar` file with the install files:

    bazelisk build --//:platform=gui //:tarfile

The tarfile is located at `bazel-bin/packaging/openroad.tar`.

The install process installs the binary `openroad` and the runfile directory
`openroad.runfiles`, which contains runtime data needed by the binary.
It also installs the man pages into `share/openroad/man`.

### Build the CLI-only binary

The default platform is `cli`, which does not build the GUI.
Install the prerequisites with `-no-gui`, then run:

    bazelisk run --//:platform=cli //:install

To only build the binary, without installing it:

    bazelisk build :openroad

The binary is `bazel-bin/openroad/openroad`.
For a GUI build, add `--//:platform=gui` to the command.

### Build options

Pass these options to `bazelisk build` or `bazelisk run`.

| Option                         | Purpose                                      |
|--------------------------------|----------------------------------------------|
| `-c opt`                       | Optimized build. This is the default.        |
| `-c dbg`                       | Debug build.                                 |
| `--cxxopt=<flag>`              | Additional compiler flags.                   |
| `--config=release`             | Stamp the OpenSTA commit and man page dates. |
| `--jobs=<N>`                   | Limit the number of parallel build jobs.     |
| `//:install -- <dir>`          | Install into `<dir>`.                        |

Bazel downloads its own toolchain and libraries, so you do not need to point it to the Tcl or `zlib` libraries.

The installed `openroad` reports the `git describe --dirty` version:

    bazelisk run --//:platform=gui //:install

### Using `etc/Build.sh`

`./etc/Build.sh` is a wrapper that builds and installs with Bazel.
It always builds with `--config=release`.
Run `./etc/Build.sh -help` for all options.

| `Build.sh` flag              | Bazel option                              |
|------------------------------|-------------------------------------------|
| (default)                    | `--//:platform=gui`                       |
| `-no-gui`                    | `--//:platform=cli`                       |
| `-gpu`                       | `--config=gpu`                            |
| `-threads=<N>`               | `--jobs=<N>`                              |
| `-prefix=<DIR>`              | `//:install -- <DIR>`                     |
| `-local`                     | `//:install -- ~/.local`                  |

``` shell
./etc/Build.sh -no-gui -prefix=/tmp/myinstall
```

Every `./etc/Build.sh` run writes `build/openroad_build.log`.
Attach it when you file an issue in the "Relevant log output" section of the
[issue forms](https://github.com/The-OpenROAD-Project/OpenROAD-flow-scripts/issues/new/choose).
A direct `bazelisk` run does not write a log file.

The other flags in the `-help` output configure the legacy build and have no effect here.
The exceptions are `-clean` and `-dir`, which only remove and name the `build/` directory that holds the log.

### Man pages

Build the man pages with:

    bazelisk build //docs:man_pages

`//:install` installs them as well.

### Link time optimization (LTO)

The default build is `-c opt`, which enables optimization without LTO.
`--config=opt` adds ThinLTO, and `--config=release` includes `--config=opt`.
See [Bazel](Bazel.md#lto) for details.

### Build with Address Sanitizer

Run the tests with the `asan` config:

    bazelisk test --config=asan --test_tag_filters=-py openroad/...

Address Sanitizer adds instrumentation for detecting memory errors.
OpenROAD runs slower and uses more RAM with it.
See [Bazel](Bazel.md) for details.

### System wide OpenROAD install

```{warning}
Only use the following instructions if you know what you are doing.
```

Install into `/usr/local`:

``` shell
bazelisk run --//:platform=gui //:install -- /usr/local
```

or:

``` shell
./etc/Build.sh -prefix=/usr/local
```

The install script writes below the given directory, so your user must be able to write to it.
The `DESTDIR` variable has no Bazel equivalent.

## Build with Prebuilt Binaries

Prebuilt Linux x86_64 binaries of OpenROAD are published on [GitHub Releases](https://github.com/The-OpenROAD-Project/OpenROAD/releases) as daily `master` releases and quarterly tagged releases.
Each release includes a `.deb` package, an `.rpm` package, a `.tar.gz` archive, and a `SHA256SUMS` file.
For daily releases, the `.deb` and `.tar.gz` filenames keep hyphens in the version (for example, `openroad_26Q4-4713-gc17e13f496_amd64.deb`), while the `.rpm` filename uses a dot between the commit count and `g<sha>` (for example, `openroad-26Q4-4713.gc17e13f496.x86_64.rpm`).
Quarterly `.rpm` packages append `-1` as the release number (for example, `openroad-26Q4-1.x86_64.rpm`).

### Install with one command

This command shows a menu that asks where to install the newest OpenROAD release:

```shell
curl -fsSL https://packages.openroad.tools/install.sh | bash
```

- Choice 1 (default) installs the package for all users, in `/usr`.
  It uses `sudo`, and the package manager installs the system libraries that OpenROAD needs.
  On Rocky Linux 8, it installs `epel-release` if no enabled repository provides `xcb-util-cursor`.
  On RHEL 8, enable EPEL 8 (or a mirror that provides `xcb-util-cursor`) before you run the script.
  It works on the systems in the "Prebuilt Binaries" column of [Supported Operating Systems](../index.md#supported-operating-systems).
- Choice 2 installs only for you, in `~/.local`, without `sudo`.
  It works on Linux x86_64 with glibc 2.28 or later.
  If system libraries are missing, the script lists them and stops before the download.
  On the supported systems, it also shows the command that installs them.
  If `~/.local/bin` is not already on `PATH` (for example, in a fresh Debian or Ubuntu shell), add `export PATH="$HOME/.local/bin:$PATH"` to `~/.bashrc` or `~/.profile` and run it in the current shell or open a new terminal.

To select choice 2 without the menu, run:

```shell
curl -fsSL https://packages.openroad.tools/install.sh | bash -s user
```

Add options after `bash -s user` or `bash -s --`:

| Option | Effect |
| --- | --- |
| `--version <tag>` | Install a specific release, for example `26Q4-4713-gc17e13f496` or `27Q1`. |
| `--yes` | Ask nothing, for example in CI. Without `user`, install for all users. |
| `--dry-run` | Check prerequisites, print the commands, and install nothing. |

To upgrade later, run your chosen install command again.

In a container or a CI job, download the script first so that a failed download stops with an error.
Minimal Debian and Ubuntu containers need `curl` and `ca-certificates` installed first.
These commands install the newest release for all users:

```shell
curl -fsSL https://packages.openroad.tools/install.sh -o install.sh
bash install.sh --yes
```

### Install a downloaded package

Place `SHA256SUMS` and the downloaded package in the same directory, then verify the checksum before installing (`--ignore-missing` lets you verify a single package):

```shell
sha256sum -c --ignore-missing SHA256SUMS
```

To check that the OpenROAD repository built a package, use [GitHub CLI](https://cli.github.com) `gh` 2.49 or later (older distribution packages, such as `gh` 2.46, lack the `attestation` command) and authenticate with `gh auth login` or `GH_TOKEN`.
Releases published before attestation support was added have no attestation.

```shell
gh attestation verify openroad_<version>_amd64.deb -R The-OpenROAD-Project/OpenROAD
```

On Debian 12 and 13, and Ubuntu 22.04, 24.04, and 26.04, install the `.deb` package:

```shell
sudo apt-get update
sudo apt-get install ./openroad_<version>_amd64.deb
```

On RHEL and Rocky Linux 8, 9, and 10, install the `.rpm` package.
On RHEL or Rocky Linux 8, enable EPEL first so `xcb-util-cursor` is available (on Rocky Linux 8: `sudo dnf install -y epel-release`):

```shell
sudo dnf install ./openroad-<rpm-version>.x86_64.rpm
```

On other Linux x86_64 systems, you can install from the `.tar.gz` archive into `~/.local` without `sudo`.
Even CLI commands such as `openroad -version` require the 22 runtime X11/XCB, D-Bus, Fontconfig, and xkbcommon shared libraries on the host.
Install the minimal runtime packages for your distribution first.

On Debian and Ubuntu:

```shell
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  libx11-xcb1 libx11-6 libsm6 libice6 \
  libxcb-cursor0 libxcb-icccm4 libxcb1 libxcb-image0 \
  libxcb-keysyms1 libxcb-randr0 libxcb-render0 libxcb-render-util0 \
  libxcb-shape0 libxcb-shm0 libxcb-sync1 libxcb-util1 \
  libxcb-xfixes0 libxcb-xkb1 libdbus-1-3 libfontconfig1 \
  libxkbcommon0 libxkbcommon-x11-0
```

On RHEL and Rocky Linux 8, 9, and 10 (enable EPEL first on RHEL or Rocky Linux 8, for example `sudo dnf install -y epel-release` on Rocky Linux 8):

```shell
sudo dnf install -y \
  libX11-xcb libX11 libSM libICE \
  xcb-util-cursor xcb-util-wm libxcb xcb-util-image \
  xcb-util-keysyms xcb-util-renderutil xcb-util \
  dbus-libs fontconfig libxkbcommon libxkbcommon-x11
```

Then extract the `.tar.gz` archive into `~/.local` and add `$HOME/.local/bin` to `PATH`:

```shell
mkdir -p ~/.local
tar --no-overwrite-dir --strip-components=1 -xzf openroad-<version>-linux-x86_64.tar.gz -C ~/.local
export PATH="$HOME/.local/bin:$PATH"
```

Add `export PATH="$HOME/.local/bin:$PATH"` to `~/.bashrc` or `~/.profile` to make `openroad` available in new shells without `sudo`.

### Check the installation

If you installed in `~/.local`, make sure `$HOME/.local/bin` is on `PATH` first (run `export PATH="$HOME/.local/bin:$PATH"`, or add it to `~/.bashrc` and open a new terminal):

```shell
openroad -version
```

To run the GUI without a display (for example in a container or over SSH), use Qt's offscreen platform plugin with no extra packages.
Pass a script file (or `/dev/null` for a quick check) because `-exit` only exits after sourcing a script:

```shell
QT_QPA_PLATFORM=offscreen openroad -gui -no_init -exit /dev/null
```

If you need a virtual X display instead, install the display wrapper for your OS (replace `/dev/null` with your `script.tcl`):

- On Debian and Ubuntu, install `xvfb` and `xauth`, then run `xvfb-run -a openroad -gui -no_init -exit /dev/null`.
- On RHEL and Rocky Linux 8 and 9, install `xorg-x11-server-Xvfb` and `xorg-x11-xauth`, then run `xvfb-run -a openroad -gui -no_init -exit /dev/null`.
- On RHEL and Rocky Linux 10, install `xwayland-run` and `xorg-x11-server-Xwayland`, then run `xwfb-run -- openroad -gui -no_init -exit /dev/null`.

```{note}
Older releases are on the
[Precision Innovations GitHub releases page](https://github.com/Precision-Innovations/OpenROAD/releases).
```

## Build with Docker

### Prerequisites

- Install [Docker](https://docs.docker.com/engine/install) on your machine.
- Allocate enough CPU cores and memory to the Docker Virtual Machine (VM) for your design size.
  See the [Docker resource constraints guide](https://docs.docker.com/engine/containers/resource_constraints/) for setting CPU cores and memory limits.

### Installation

Use a Docker image of a [supported OS](../index.md#supported-operating-systems) and install OpenROAD in it with the prebuilt binaries.
Start a clean `ubuntu:26.04` container in interactive mode:

```shell
docker run -it ubuntu:26.04
```

Inside the container (running as `root`, so `sudo` is not needed), install the newest release:

```shell
apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends curl ca-certificates
curl -fsSL https://packages.openroad.tools/install.sh -o install.sh
bash install.sh --yes
openroad -version
```

Rocky Linux images already include `curl` and CA certificates, so skip the two `apt-get` lines on Rocky Linux.
Add `--version <tag>` (for example, `bash install.sh --version 26Q4-4713-gc17e13f496 --yes`) to pin a specific release.

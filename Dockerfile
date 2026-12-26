################################################################################
#                        Install dependencies for dev                          #
################################################################################

# https://github.com/moby/moby/issues/38379#issuecomment-448445652
ARG fromImage=ubuntu:26.04
ARG devImage=dev

FROM $fromImage AS dev

ENV DEBIAN_FRONTEND=noninteractive
ENV TZ=America/Los_Angeles
ENV LANG=C.UTF-8
ENV LC_ALL=C.UTF-8

ARG INSTALLER_ARGS=""

COPY etc/DependencyInstaller.sh /tmp/.
RUN <<EOF
set -e
/tmp/DependencyInstaller.sh -ci -base
# Installs bazelisk plus the libxml2 and X11/xcb runtime libraries the Bazel
# build needs, which on Ubuntu 26.04 include the libxml2.so.2 compatibility
# symlink without which the prebuilt LLVM lld cannot load.
/tmp/DependencyInstaller.sh -bazel $INSTALLER_ARGS
if command -v apt-get >/dev/null 2>&1; then
    rm -rf /var/lib/apt/lists/*
fi
rm -f /tmp/DependencyInstaller.sh
EOF

################################################################################
#                Dev image plus the host compiler for Coverity                 #
################################################################################

FROM $devImage AS coverity

# cov-emit cannot parse the headers of the hermetic clang and libc++, so
# etc/CodeCoverage.sh records the compile commands of this clang 18 instead
# (COVERITY_CC). Only the Coverity job builds this target.
RUN <<EOF
set -e
apt-get update
apt-get install -y --no-install-recommends clang-18 libc++-18-dev libc++abi-18-dev
rm -rf /var/lib/apt/lists/*
EOF

################################################################################
#                         Build OpenROAD from source                           #
################################################################################

FROM $devImage AS builder

ARG numThreads=NotSet
# Release builds pass the published version, for example
# --build-arg orVersion=2026-09-10. The build context has no .git directory,
# so the Bazel stamp cannot find the version by itself.
ARG orVersion=""
# Extra flags forwarded to etc/Build.sh, for example --build-arg orBuildArgs=-no-lto.
ARG orBuildArgs=""

RUN <<EOF
set -e
groupadd user --gid 9000
useradd --create-home --uid 9000 -g user --skel /etc/skel --shell /bin/bash user
# The build step mounts caches below this directory. Create it here so
# BuildKit does not create it as root:root and leave the mounts unwritable.
install -d -o 9000 -g 9000 /home/user/.cache
EOF

COPY --chmod=0755 --chown=root:root etc/bazel-cache-cred-helper /usr/local/bin/bazel-cache-cred-helper

USER user
WORKDIR /OpenROAD
COPY --chown=user:user . .
# Keep Bazel's build cache and logs out of the published builder image.
# `--target builder` is a published stage, so whatever this step leaves behind
# ships: etc/Build.sh also writes build/openroad_build.log, removed below.
#
# Only the disk, repository and Bazelisk caches persist between builds. Bazel's
# output base stays on the container's own layer and is deleted at the end of
# this step, so the server log it holds, which repeats the options of every
# command, cannot reach a later build of any revision. BuildKit discards that
# layer if the step fails, so the log does not survive a failure either.
#
# Callers may pass `--secret id=bazelrc,src=<file>` to inject a temporary
# user.bazelrc (loaded via `try-import %workspace%/user.bazelrc` in .bazelrc)
# for remote execution or a remote cache, without baking endpoints into image
# layers; omitting `--secret` is a no-op.
#
# Callers reaching a private cache or executor that requires authentication or
# a custom TLS CA may also pass:
#   * `--secret id=bazel-cache-auth,src=<file>` together with
#     `--credential_helper=<host>=/usr/local/bin/bazel-cache-cred-helper` in
#     user.bazelrc. Always include `<host>=` so Bazel never sends the token to
#     other endpoints. The helper reads `/run/secrets/bazel-cache-auth` and
#     returns `{}` when the secret is absent or empty.
#   * `--secret id=bazel-cache-ca,src=<file>` together with
#     `--tls_certificate=/run/secrets/bazel-cache-ca` in user.bazelrc.
#     `--tls_certificate` replaces default trust roots for every `grpcs://`
#     endpoint, so also override or clear `--experimental_remote_downloader`,
#     or include public roots in the bundle.
#
# Keep `user.bazelrc` free of credentials: do not put a token in an option
# value, and do not set `--announce_rc`, which prints the options of every rc
# file to this build's output.
#
#   * `src` must be the repository-root `user.bazelrc` (which .dockerignore
#     excludes) or a file outside the build context; always keep secret files
#     for `bazel-cache-auth` and `bazel-cache-ca` outside the build context.
#     `COPY . .` above runs before this step, so any other in-context file is
#     copied into this published stage first.
#   * Remote-execution callers must also replace .bazelrc's default
#     `--remote_cache` and `--experimental_remote_downloader` (the public
#     read-only Buildbarn endpoints) with the executor's own endpoints, or
#     clear them with `--remote_cache=` and
#     `--experimental_remote_downloader=`. Bazel rejects an HTTP cache next
#     to `--remote_executor`, so use a gRPC `--remote_cache`.
#   * etc/Build.sh passes `--jobs=${numThreads}` on the command line, which
#     overrides `--jobs` in user.bazelrc. Pass `--build-arg numThreads=<N>` to
#     raise fan-out for remote execution.
#   * BuildKit keeps secret contents out of this step's cache key, so adding,
#     changing or removing `--secret` on its own can reuse a warm layer and
#     silently skip the requested configuration. Change a build argument that
#     this step reads, such as `numThreads`, or pass
#     `--no-cache-filter builder`.
RUN --mount=type=cache,target=/home/user/.cache/bazel-disk-cache,uid=9000,gid=9000 \
    --mount=type=cache,target=/home/user/.cache/bazel-repository-cache,uid=9000,gid=9000 \
    --mount=type=cache,target=/home/user/.cache/bazelisk,uid=9000,gid=9000 \
    --mount=type=secret,id=bazelrc,target=/OpenROAD/user.bazelrc,uid=9000,gid=9000,mode=0400,required=false \
    --mount=type=secret,id=bazel-cache-auth,target=/run/secrets/bazel-cache-auth,uid=9000,gid=9000,mode=0400,required=false \
    --mount=type=secret,id=bazel-cache-ca,target=/run/secrets/bazel-cache-ca,mode=0444,required=false \
    <<'EOF'
set -e
# Disable pathname expansion while splitting orBuildArgs into Build.sh flags.
# Place orBuildArgs before fixed Docker paths so -prefix and -dir always win.
set -f
# shellcheck disable=SC2086
OPENROAD_VERSION="$orVersion" \
    bash ./etc/Build.sh $orBuildArgs \
        -prefix=/OpenROAD/install -threads="$numThreads" -dir=/OpenROAD/build
set +f
test -x /OpenROAD/install/bin/openroad
# Stop the server before removing the output base that holds its log.
bazelisk shutdown 2>/dev/null || bazel shutdown 2>/dev/null || true
rm -f bazel-OpenROAD bazel-bin bazel-out bazel-testlogs
# Bazel leaves the directories of its output tree read-only, and rm needs the
# write bit on a directory to unlink what it holds, so restore it first.
chmod -R u+w /home/user/.cache/bazel 2>/dev/null || true
rm -rf /OpenROAD/build /home/user/.cache/bazel
EOF

COPY --chmod=775 --chown=user:user etc/docker-entrypoint.sh /usr/local/bin/.

################################################################################
#                                 Final Image                                  #
################################################################################

FROM $devImage AS final

COPY --chown=root:root --from=builder /OpenROAD/install/ /usr/
ENV OPENROAD_EXE=/usr/bin/openroad

RUN <<EOF
set -e
groupadd user --gid 9000
useradd --create-home --uid 9000 -g user --skel /etc/skel --shell /bin/bash user
EOF

USER user
WORKDIR /home/user

ENTRYPOINT [ "openroad" ]

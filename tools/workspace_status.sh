#!/usr/bin/env bash
# Outputs key-value pairs consumed by Bazel workspace stamping.
# Keys prefixed with STABLE_ cause downstream rebuilds when their value changes.
# Bazel runs this on every build, with or without --stamp.

# OPENROAD_VERSION sets the version explicitly. Use it when the tree has no
# git metadata, for example in a Docker build, because .dockerignore keeps
# .git out of the build context.
if [[ -n "${OPENROAD_VERSION:-}" ]]; then
  GIT_VERSION="${OPENROAD_VERSION}"
elif git_prefix=$(git rev-parse --show-prefix 2>/dev/null) && [[ -z "$git_prefix" ]]; then
  # --dirty marks a build of uncommitted changes.
  GIT_VERSION=$(git describe --tags --match '[0-9][0-9]Q[0-9]' --always --dirty \
    2>/dev/null || echo "unknown")
else
  GIT_VERSION=unknown
fi
echo "STABLE_GIT_VERSION ${GIT_VERSION}"

# Committer time of HEAD as a Unix timestamp, the SOURCE_DATE_EPOCH format.
# //docs:man_pages stamps it into each page's footer date.
GIT_COMMIT_TIME=$(git log -1 --format=%ct 2>/dev/null || echo "")
echo "STABLE_GIT_COMMIT_TIME ${GIT_COMMIT_TIME}"

# The OpenSTA commit that MODULE.bazel pins.
STA_GIT_SHA1=$(sed -n 's/^ *strip_prefix = "OpenSTA-\([0-9a-f]*\)",$/\1/p' MODULE.bazel)
STA_GIT_SHA1=${STA_GIT_SHA1:-unknown}
echo "STABLE_STA_GIT_SHA1 ${STA_GIT_SHA1}"

#!/usr/bin/env bash
# Bazel workspace status script (STABLE_* keys invalidate downstream targets when changed).

# OPENROAD_VERSION overrides git describe when .git is absent (e.g. Docker builds via .dockerignore).
if [[ -n "${OPENROAD_VERSION:-}" ]]; then
  GIT_VERSION="${OPENROAD_VERSION}"
elif git_prefix=$(git rev-parse --show-prefix 2>/dev/null) && [[ -z "$git_prefix" ]]; then
  GIT_VERSION=$(git describe --tags --match '[0-9][0-9]Q[0-9]' --always --dirty \
    2>/dev/null || echo "unknown")
else
  GIT_VERSION=unknown
fi
echo "STABLE_GIT_VERSION ${GIT_VERSION}"

# Unix timestamp (SOURCE_DATE_EPOCH format) used by //docs:man_pages footer dates.
GIT_COMMIT_TIME=$(git log -1 --format=%ct 2>/dev/null || echo "")
echo "STABLE_GIT_COMMIT_TIME ${GIT_COMMIT_TIME}"

STA_GIT_SHA1=$(git -C openroad/sta rev-parse HEAD 2>/dev/null || echo "unknown")
echo "STABLE_STA_GIT_SHA1 ${STA_GIT_SHA1}"

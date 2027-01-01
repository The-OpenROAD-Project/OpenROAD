#!/usr/bin/env bash
# Map container user to HOST_UID/HOST_GID so mounted-volume files match host ownership.
set -e

if [ -n "${HOST_UID}" ] && [ -n "${HOST_GID}" ]; then
    USER_NAME="claude-user"
    USER_HOME="/home/${USER_NAME}"

    if ! getent group "${HOST_GID}" > /dev/null 2>&1; then
        groupadd --gid "${HOST_GID}" "${USER_NAME}"
    fi
    GROUP_NAME=$(getent group "${HOST_GID}" | cut -d: -f1)

    if ! getent passwd "${HOST_UID}" > /dev/null 2>&1; then
        mkdir -p "${USER_HOME}"
        useradd \
            --uid "${HOST_UID}" \
            --gid "${HOST_GID}" \
            --groups sudo \
            --no-create-home \
            --home-dir "${USER_HOME}" \
            --shell /bin/bash \
            "${USER_NAME}"
    else
        USER_NAME=$(getent passwd "${HOST_UID}" | cut -d: -f1)
        USER_HOME=$(getent passwd "${HOST_UID}" | cut -d: -f6)
    fi

    echo "${USER_NAME} ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/claude-user
    chmod 0440 /etc/sudoers.d/claude-user

    export HOME="${USER_HOME}"
    chown "${HOST_UID}:${HOST_GID}" "${USER_HOME}"
    touch "${USER_HOME}/.hushlogin"

    exec setpriv \
        --reuid "${HOST_UID}" \
        --regid "${HOST_GID}" \
        --init-groups \
        -- "$@"
else
    exec "$@"
fi

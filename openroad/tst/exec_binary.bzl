# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Builds an external test helper binary in the exec configuration."""

def _exec_binary_impl(ctx):
    default_info = ctx.attr.src[DefaultInfo]
    return [
        DefaultInfo(
            files = default_info.files,
            runfiles = ctx.runfiles(
                transitive_files = default_info.files,
            ).merge(default_info.default_runfiles),
        ),
    ]

exec_binary = rule(
    implementation = _exec_binary_impl,
    doc = "Forwards a binary built in the exec configuration so target sanitizers and instrumentation do not apply to it.",
    attrs = {
        "src": attr.label(
            doc = "Binary target to build in the exec configuration.",
            cfg = "exec",
            executable = True,
            mandatory = True,
        ),
    },
)

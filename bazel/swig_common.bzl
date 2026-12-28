# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025-2025, The OpenROAD Authors

"""Shared helpers for SWIG wrapping rules (tcl_wrap_cc, python_wrap_cc).

The two languages use distinct providers (TclSwigInfo vs PythonSwigInfo) so
that a python_wrap_cc target cannot be silently passed as a dep of
tcl_wrap_cc. The depset-building logic, however, is provider-agnostic and
lives here.
"""

def get_local_includes(ctx):
    """Returns the target's swig_includes as paths from the execroot.

    swig_includes are relative to the target's package. In an external
    repository the repository root is added as well, so that a .i file
    can %import another by its path from the repository root, as it can
    when this is the main repository, whose root is the execroot. The
    includes go into the provider, so dependents get them too.

    Args:
      ctx: the rule context of a tcl_wrap_cc or python_wrap_cc target.

    Returns:
      A list of include directories, relative to the execroot.
    """
    include_root_directory = ""
    if ctx.label.workspace_root:
        include_root_directory = ctx.label.workspace_root + "/"
    if ctx.label.package:
        include_root_directory += ctx.label.package + "/"
    includes = [include_root_directory + include for include in ctx.attr.swig_includes]
    if ctx.label.workspace_root:
        includes.append(ctx.label.workspace_root)
    return includes

def get_transitive_srcs(provider, srcs, deps):
    return depset(
        srcs,
        transitive = [dep[provider].transitive_srcs for dep in deps],
    )

def get_transitive_includes(provider, local_includes, deps):
    return depset(
        local_includes,
        transitive = [dep[provider].includes for dep in deps],
    )

def get_transitive_options(provider, options, deps):
    return depset(
        options,
        transitive = [dep[provider].swig_options for dep in deps],
    )

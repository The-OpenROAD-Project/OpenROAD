# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025-2025, The OpenROAD Authors

import os as _os
import sys as _sys

import _openroad_loader  # noqa: F401  (must precede any wrapper import)

# Under Bazel, SWIG wrappers live under openroad/ separately from this package.
__path__ = list(__path__) + [
    _os.path.join(_p, "openroad")
    for _p in _sys.path
    if _os.path.isdir(_os.path.join(_p, "openroad"))
    and _os.path.join(_p, "openroad") not in __path__
]

# Load ord_py and tool modules lazily so importing one tool does not pull in all others.
_loaded = False
_public = []


def _load():
    global _loaded
    if _loaded:
        return
    # Set before importing to prevent re-entrant lookups.
    _loaded = True
    try:
        _import_all()
    except BaseException:
        _loaded = False
        raise


def _import_all():
    import importlib

    import ord_py

    public = getattr(ord_py, "__all__", None)
    if public is None:
        public = [name for name in vars(ord_py) if not name.startswith("_")]
    globals().update({name: getattr(ord_py, name) for name in public})
    _public.extend(public)

    # Import tool modules so Design getters return typed wrappers instead of bare SWIG pointers;
    # import_module avoids shadowing openroad.<tool> subpackages.
    for tool in _openroad_loader._TOOLS:
        importlib.import_module(tool)


def __getattr__(name):
    if name == "__all__":
        _load()
        return list(_public)
    # Skip dunders and tool submodules (resolved via __path__) to preserve lazy loading.
    if not name.startswith("__") and name not in _openroad_loader._TOOLS:
        _load()
        if name in globals():
            return globals()[name]
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


def __dir__():
    _load()
    return sorted(globals())

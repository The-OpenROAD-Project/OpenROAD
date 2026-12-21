# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Unit tests for //bazel/gpu:system_gpu.bzl cycle-safe symlinking."""

load("@bazel_skylib//lib:unittest.bzl", "asserts", "unittest")
load(":system_gpu.bzl", "symlink_dir_without_cycles")

def _fake_rctx():
    symlinks = []

    def _symlink(src, dest):
        symlinks.append((src.label, dest))

    return struct(symlink = _symlink), symlinks

def _fake_file(path):
    return struct(
        basename = path.rsplit("/", 1)[-1],
        exists = True,
        is_dir = False,
        label = path,
    )

def _fake_broken(path):
    return struct(
        basename = path.rsplit("/", 1)[-1],
        exists = False,
        is_dir = False,
        label = path,
    )

def _fake_dir(path, realpath, children):
    def _readdir(watch = "auto"):
        if watch != "no":
            fail("expected readdir(watch = \"no\"), got watch = %r" % watch)
        return children

    return struct(
        basename = path.rsplit("/", 1)[-1],
        exists = True,
        is_dir = True,
        label = path,
        readdir = _readdir,
        realpath = realpath,
    )

def _cycle_free_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    root = _fake_dir("/cuda/include", "/cuda/include", [
        _fake_file("/cuda/include/cuda.h"),
        _fake_dir("/cuda/include/crt", "/cuda/include/crt", [
            _fake_file("/cuda/include/crt/host_defines.h"),
        ]),
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(env, [("/cuda/include", "include")], symlinks)
    return unittest.end(env)

def _direct_self_cycle_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    children = []
    root = _fake_dir("/cuda/include", "/cuda/include", children)
    children.extend([
        _fake_file("/cuda/include/cuda.h"),
        _fake_dir("/cuda/include/cub", "/cuda/include/cub", [
            _fake_file("/cuda/include/cub/cub.cuh"),
        ]),
        _fake_dir("/cuda/include/cccl", "/cuda/include", children),
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(
        env,
        [
            ("/cuda/include/cuda.h", "include/cuda.h"),
            ("/cuda/include/cub", "include/cub"),
        ],
        symlinks,
    )
    return unittest.end(env)

def _symlink_join_layout_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    # Nix symlinkJoin: merged/include/cccl -> /nix/store/cccl/include/cccl -> .
    cccl_children = []
    cccl_children.extend([
        _fake_dir("/nix/store/merged/include/cccl/cuda", "/nix/store/cccl/include/cuda", [
            _fake_file("/nix/store/merged/include/cccl/cuda/std.h"),
        ]),
        _fake_dir("/nix/store/merged/include/cccl/cub", "/nix/store/cccl/include/cub", [
            _fake_file("/nix/store/merged/include/cccl/cub/cub.cuh"),
        ]),
        _fake_dir("/nix/store/merged/include/cccl/cccl", "/nix/store/cccl/include", cccl_children),
    ])
    root = _fake_dir("/nix/store/merged/include", "/nix/store/merged/include", [
        _fake_file("/nix/store/merged/include/cuda.h"),
        _fake_dir("/nix/store/merged/include/crt", "/nix/store/cudart/include/crt", [
            _fake_file("/nix/store/merged/include/crt/host_defines.h"),
        ]),
        _fake_dir("/nix/store/merged/include/cccl", "/nix/store/cccl/include", cccl_children),
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(
        env,
        [
            ("/nix/store/merged/include/cuda.h", "include/cuda.h"),
            ("/nix/store/merged/include/crt", "include/crt"),
            ("/nix/store/merged/include/cccl/cuda", "include/cccl/cuda"),
            ("/nix/store/merged/include/cccl/cub", "include/cccl/cub"),
        ],
        symlinks,
    )
    return unittest.end(env)

def _nested_nvvm_cycle_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    nvvm_inc_children = []
    nvvm_inc_children.extend([
        _fake_file("/cuda/nvvm/include/nvvm.h"),
        _fake_dir("/cuda/nvvm/include/cccl", "/cuda/nvvm/include", nvvm_inc_children),
    ])
    root = _fake_dir("/cuda/nvvm", "/cuda/nvvm", [
        _fake_dir("/cuda/nvvm/include", "/cuda/nvvm/include", nvvm_inc_children),
        _fake_dir("/cuda/nvvm/libdevice", "/cuda/nvvm/libdevice", [
            _fake_file("/cuda/nvvm/libdevice/libdevice.10.bc"),
        ]),
    ])
    symlink_dir_without_cycles(rctx, root, "nvvm")

    asserts.equals(
        env,
        [
            ("/cuda/nvvm/libdevice", "nvvm/libdevice"),
            ("/cuda/nvvm/include/nvvm.h", "nvvm/include/nvvm.h"),
        ],
        symlinks,
    )
    return unittest.end(env)

def _nested_parent_cycle_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    root_children = []
    sub_children = [
        _fake_file("/cuda/include/sub/a.h"),
        _fake_dir("/cuda/include/sub/up", "/cuda/include", root_children),
    ]
    root = _fake_dir("/cuda/include", "/cuda/include", root_children)
    root_children.extend([
        _fake_file("/cuda/include/cuda.h"),
        _fake_dir("/cuda/include/sub", "/cuda/include/sub", sub_children),
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(
        env,
        [
            ("/cuda/include/cuda.h", "include/cuda.h"),
            ("/cuda/include/sub/a.h", "include/sub/a.h"),
        ],
        symlinks,
    )
    return unittest.end(env)

def _mutual_cycle_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    a_children = []
    b_children = []
    a_children.extend([
        _fake_file("/cuda/include/a/x.h"),
        _fake_dir("/cuda/include/a/to_b", "/cuda/include/b", b_children),
    ])
    b_children.extend([
        _fake_file("/cuda/include/b/y.h"),
        _fake_dir("/cuda/include/b/to_a", "/cuda/include/a", a_children),
    ])
    root = _fake_dir("/cuda/include", "/cuda/include", [
        _fake_dir("/cuda/include/a", "/cuda/include/a", a_children),
        _fake_dir("/cuda/include/b", "/cuda/include/b", b_children),
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(
        env,
        [
            ("/cuda/include/a/x.h", "include/a/x.h"),
            ("/cuda/include/b/y.h", "include/b/y.h"),
            ("/cuda/include/b/y.h", "include/a/to_b/y.h"),
            ("/cuda/include/a/x.h", "include/b/to_a/x.h"),
        ],
        symlinks,
    )
    return unittest.end(env)

def _diamond_non_cyclic_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    shared_children = [_fake_file("/shared/common.h")]
    root = _fake_dir("/cuda/include", "/cuda/include", [
        _fake_dir("/cuda/include/d1", "/shared", shared_children),
        _fake_dir("/cuda/include/d2", "/shared", shared_children),
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(env, [("/cuda/include", "include")], symlinks)
    return unittest.end(env)

def _ancestor_root_cycle_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    def _must_not_readdir(watch = "auto"):
        fail("should not descend into ancestor '/' (watch = %r)" % watch)

    slash = struct(
        basename = "root_link",
        exists = True,
        is_dir = True,
        label = "/cuda/include/root_link",
        readdir = _must_not_readdir,
        realpath = "/",
    )
    root = _fake_dir("/cuda/include", "/cuda/include", [
        _fake_file("/cuda/include/cuda.h"),
        slash,
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(env, [("/cuda/include/cuda.h", "include/cuda.h")], symlinks)
    return unittest.end(env)

def _broken_symlink_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    root = _fake_dir("/cuda/include", "/cuda/include", [
        _fake_file("/cuda/include/cuda.h"),
        _fake_broken("/cuda/include/eloop_link"),
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(env, [("/cuda/include/cuda.h", "include/cuda.h")], symlinks)
    return unittest.end(env)

def _only_cycle_subdir_test_impl(ctx):
    env = unittest.begin(ctx)
    rctx, symlinks = _fake_rctx()

    only_loop_children = []
    only_loop_children.append(
        _fake_dir("/cuda/include/only_loop/self", "/cuda/include/only_loop", only_loop_children),
    )
    root = _fake_dir("/cuda/include", "/cuda/include", [
        _fake_file("/cuda/include/cuda.h"),
        _fake_dir("/cuda/include/only_loop", "/cuda/include/only_loop", only_loop_children),
    ])
    symlink_dir_without_cycles(rctx, root, "include")

    asserts.equals(env, [("/cuda/include/cuda.h", "include/cuda.h")], symlinks)
    return unittest.end(env)

_cycle_free_test = unittest.make(_cycle_free_test_impl)
_direct_self_cycle_test = unittest.make(_direct_self_cycle_test_impl)
_symlink_join_layout_test = unittest.make(_symlink_join_layout_test_impl)
_nested_nvvm_cycle_test = unittest.make(_nested_nvvm_cycle_test_impl)
_nested_parent_cycle_test = unittest.make(_nested_parent_cycle_test_impl)
_mutual_cycle_test = unittest.make(_mutual_cycle_test_impl)
_diamond_non_cyclic_test = unittest.make(_diamond_non_cyclic_test_impl)
_ancestor_root_cycle_test = unittest.make(_ancestor_root_cycle_test_impl)
_broken_symlink_test = unittest.make(_broken_symlink_test_impl)
_only_cycle_subdir_test = unittest.make(_only_cycle_subdir_test_impl)

def system_gpu_test_suite(name):
    """Instantiates unit tests for system_gpu.bzl.

    Args:
        name: Name of the generated test_suite target.
    """
    unittest.suite(
        name,
        _cycle_free_test,
        _direct_self_cycle_test,
        _symlink_join_layout_test,
        _nested_nvvm_cycle_test,
        _nested_parent_cycle_test,
        _mutual_cycle_test,
        _diamond_non_cyclic_test,
        _ancestor_root_cycle_test,
        _broken_symlink_test,
        _only_cycle_subdir_test,
    )

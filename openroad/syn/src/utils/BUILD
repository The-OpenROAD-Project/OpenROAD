# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

# General-purpose utilities and data structures shared across syn packages.

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//test:regression.bzl", "message_srcs")

package(
    default_visibility = ["//openroad/syn:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "utils",
    srcs = ["Checksum.cc"],
    hdrs = [
        "Checksum.h",
        "SparseDenseMap.h",
    ],
    include_prefix = "syn/utils",
    strip_include_prefix = "//openroad/syn/src/utils",
    deps = [
        "@abseil-cpp//absl/container:flat_hash_map",
    ],
)

message_srcs(
    visibility = ["//openroad/syn:__pkg__"],
)

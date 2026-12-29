# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026-2026, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "pinGeometry",
    srcs = ["pinGeometry.cpp"],
    hdrs = ["//openroad/odb:include/odb/pinGeometry.h"],
    includes = ["../../include"],
    deps = ["//openroad/odb/src/db"],
)

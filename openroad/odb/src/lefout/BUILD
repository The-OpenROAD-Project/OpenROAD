# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026-2026, Precision Innovations Inc.

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//test:regression.bzl", "message_srcs")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "lefout",
    srcs = glob([
        "*.cpp",
        "*.h",
    ]),
    hdrs = ["//openroad/odb:include/odb/lefout.h"],
    includes = [
        "../../include",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.polygon",
        "@fmt",
        "@spdlog",
    ],
)

message_srcs(
    visibility = ["//openroad/odb:__pkg__"],
)

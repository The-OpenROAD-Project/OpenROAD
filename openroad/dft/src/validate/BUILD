# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//test:regression.bzl", "message_srcs")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "validate",
    srcs = [
        "ScanValidate.cpp",
        "ScanValidateTypes.cpp",
        "StaticPropagator.cpp",
    ],
    hdrs = [
        "ScanValidate.hh",
        "ScanValidateTypes.hh",
        "StaticPropagator.hh",
    ],
    includes = [
        ".",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dft/src/clock_domain",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
    ],
)

message_srcs(
    visibility = ["//openroad/dft:__pkg__"],
)

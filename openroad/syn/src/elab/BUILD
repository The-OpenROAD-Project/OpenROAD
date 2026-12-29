# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//test:regression.bzl", "message_srcs")

package(features = ["layering_check"])

# Shared sv-elab frontend (@sv-elab//:common_srcs) and this backend mutually
# include each other's headers, so they must compile in one target.
cc_library(
    name = "elab",
    srcs = [
        "backend_builder.cc",
        "blackboxes.cc",
        "driver.cc",
        "error.cc",
        "ir.cc",
        "@sv-elab//:common_srcs",
    ],
    hdrs = [
        "backend_builder.h",
        "blackboxes.h",
        "driver.h",
        "ir.h",
    ],
    defines = [
        "SLANG_MUX_LOWERING",
        "SLANG_NO_YOSYS",
    ],
    features = ["-layering_check"],  # fixed after sv-lang bcr 12.1.0.bcr.1
    includes = ["."],
    visibility = [
        "//openroad/syn:__pkg__",
        "//openroad/syn/test:__pkg__",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/sta:opensta_lib",
        "//openroad/syn/src/ir",
        "//openroad/utl",
        "@fmt",
        "@sv-elab//:frontend_hdrs",
        "@sv-elab//:hashlib",
        "@sv-elab//:slang",
        "@sv-elab//:version_hdrs",
    ],
    alwayslink = True,
)

message_srcs(
    visibility = ["//openroad/syn:__pkg__"],
)

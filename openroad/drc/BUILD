# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//test:regression.bzl", "message_srcs")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "owner_info",
    hdrs = ["include/drc/OwnerInfo.h"],
    includes = ["include"],
    visibility = ["//openroad/drt:__subpackages__"],
)

# The kinds of design rule. drt's markers store them, so this target depends
# on nothing else in drc or drt.
cc_library(
    name = "rule_type",
    srcs = ["src/RuleType.cpp"],
    hdrs = ["include/drc/RuleType.h"],
    includes = ["include"],
    visibility = ["//openroad/drt:__subpackages__"],
)

# Which checks the DRC engine runs.
cc_library(
    name = "check_filter",
    hdrs = ["include/drc/CheckFilter.h"],
    includes = ["include"],
    visibility = ["//openroad/drt:__subpackages__"],
    deps = [":rule_type"],
)

# FlexGC engine on drt's fr* DB; must not depend on routing/PA/TA/RP.
cc_library(
    name = "engine",
    srcs = [
        "src/gc/FlexGC.cpp",
        "src/gc/FlexGC_cut.cpp",
        "src/gc/FlexGC_eol.cpp",
        "src/gc/FlexGC_impl.h",
        "src/gc/FlexGC_inf.cpp",
        "src/gc/FlexGC_init.cpp",
        "src/gc/FlexGC_main.cpp",
        "src/gc/FlexGC_metspc.cpp",
        "src/gc/FlexGC_rq.cpp",
    ],
    hdrs = [
        "src/db/gcObj/gcBlockObject.h",
        "src/db/gcObj/gcFig.h",
        "src/db/gcObj/gcNet.h",
        "src/db/gcObj/gcPin.h",
        "src/db/gcObj/gcShape.h",
        "src/drcBaseTypes.h",
        "src/drt_compat.h",
        "src/gc/FlexGC.h",
        "src/gc/GCOptions.h",
        "src/gc/GCRouteContext.h",
    ],
    includes = ["src"],
    visibility = ["//openroad/drt:__subpackages__"],
    deps = [
        ":check_filter",
        ":owner_info",
        ":rule_type",
        "//openroad/drt:base_types",
        "//openroad/drt:db",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
        "@boost.polygon",
    ],
)

cc_library(
    name = "check",
    srcs = ["src/gc/DRCCheck.cpp"],
    hdrs = ["src/gc/DRCCheck.h"],
    copts = ["-fopenmp"],
    includes = ["src"],
    visibility = ["//openroad/drt:__subpackages__"],
    deps = [
        ":engine",
        ":rule_type",
        "//openroad/drt:base_types",
        "//openroad/drt:db",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
        "@openmp",
    ],
)

# Logs under DRT tool ID; drt's messages.txt owns its messages.
message_srcs(visibility = ["//openroad/drt:__pkg__"])

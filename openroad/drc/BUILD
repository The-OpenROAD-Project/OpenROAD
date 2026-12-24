# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//test:regression.bzl", "message_srcs")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

# The DRC engine (FlexGC). It works on drt's fr* database and must not
# depend on detailed routing, pin access, track assignment, or rule prep.
cc_library(
    name = "engine",
    srcs = [
        "src/gc/DrcGeometryIndex.cpp",
        "src/gc/DrcTileSession.cpp",
        "src/gc/EolEdgeQuery.cpp",
        "src/gc/FlexGC.cpp",
        "src/gc/FlexGC_cut.cpp",
        "src/gc/FlexGC_eol.cpp",
        "src/gc/FlexGC_impl.h",
        "src/gc/FlexGC_inf.cpp",
        "src/gc/FlexGC_init.cpp",
        "src/gc/FlexGC_main.cpp",
        "src/gc/FlexGC_metspc.cpp",
        "src/gc/FlexGC_rq.cpp",
        "src/gc/NetGeometryBatch.cpp",
    ],
    hdrs = [
        "src/db/gcObj/gcBlockObject.h",
        "src/db/gcObj/gcFig.h",
        "src/db/gcObj/gcNet.h",
        "src/db/gcObj/gcPin.h",
        "src/db/gcObj/gcShape.h",
        "src/gc/DrcGeometryIndex.h",
        "src/gc/DrcNetShapes.h",
        "src/gc/DrcTileSession.h",
        "src/gc/EolEdgeQuery.h",
        "src/gc/FlexGC.h",
        "src/gc/GCRouteContext.h",
        "src/gc/GeometryRing.h",
        "src/gc/MetalQueryTask.h",
        "src/gc/MetalSpacingFilter.h",
        "src/gc/NetGeometryBatch.h",
    ],
    includes = ["src"],
    visibility = ["//openroad/drt:__subpackages__"],
    deps = [
        "//openroad/drt:base_types",
        "//openroad/drt:db",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
        "@boost.polygon",
    ],
)

# Full-design DRC built on the engine: tiles the design into GC workers,
# collects their markers, and reports them to odb and to a file.
cc_library(
    name = "check",
    srcs = ["src/gc/DRCCheck.cpp"],
    hdrs = ["src/gc/DRCCheck.h"],
    copts = ["-fopenmp"],
    includes = ["src"],
    visibility = ["//openroad/drt:__subpackages__"],
    deps = [
        ":engine",
        "//openroad/drt:base_types",
        "//openroad/drt:db",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
        "@openmp",
    ],
)

# The engine logs under the DRT tool ID, so drt's messages.txt lists its
# messages.
message_srcs(visibility = ["//openroad/drt:__pkg__"])

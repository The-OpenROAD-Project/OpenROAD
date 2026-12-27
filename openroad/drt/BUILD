# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//bazel:python_wrap_cc.bzl", "python_wrap_cc", "python_wrap_library")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

# Abstract service interfaces published through utl::ServiceRegistry.
# Consumers depend only on these targets, not on //openroad/drt, which keeps
# them free of the full drt implementation surface.
cc_library(
    name = "pin_access_service",
    hdrs = ["include/drt/PinAccessService.h"],
    includes = ["include"],
)

cc_library(
    name = "detailed_route_service",
    hdrs = ["include/drt/DetailedRouteService.h"],
    includes = ["include"],
)

cc_library(
    name = "base_types",
    srcs = ["src/frBaseTypes.cpp"],
    hdrs = [
        "src/dr/FlexMazeTypes.h",
        "src/dr/WatermarkCost.h",
        "src/frBaseTypes.h",
    ],
    includes = ["src"],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
        "@boost.serialization",
    ],
)

# The fr* routing database, shared by drt and drc.
cc_library(
    name = "db",
    srcs = [
        "src/db/drObj/drAccessPattern.cpp",
        "src/db/drObj/drNet.cpp",
        "src/db/drObj/drPin.cpp",
        "src/db/drObj/drShape.cpp",
        "src/db/drObj/drVia.cpp",
        "src/db/infra/KDTree.cpp",
        "src/db/infra/frTime.cpp",
        "src/db/obj/frAccess.cpp",
        "src/db/obj/frInst.cpp",
        "src/db/obj/frInstTerm.cpp",
        "src/db/obj/frMarker.cpp",
        "src/db/obj/frNet.cpp",
        "src/db/obj/frShape.cpp",
        "src/db/obj/frVia.cpp",
        "src/db/taObj/taShape.cpp",
        "src/db/tech/frConstraint.cc",
        "src/db/tech/frLayer.cc",
        "src/distributed/drUpdate.cpp",
        "src/distributed/frArchive.cpp",
        "src/distributed/paUpdate.cpp",
        "src/frRegionQuery.cpp",
        "src/gc/DrcDesignSource.cpp",
        "src/gc/FixedShapeSource.cpp",
        "src/gc/PerLayerBuild.cpp",
        "src/global.cpp",
    ],
    hdrs = [
        "src/db/drObj/drAccessPattern.h",
        "src/db/drObj/drBlockObject.h",
        "src/db/drObj/drFig.h",
        "src/db/drObj/drMarker.h",
        "src/db/drObj/drNet.h",
        "src/db/drObj/drPin.h",
        "src/db/drObj/drRef.h",
        "src/db/drObj/drShape.h",
        "src/db/drObj/drVia.h",
        "src/db/infra/KDTree.hpp",
        "src/db/infra/frBox.h",
        "src/db/infra/frSegStyle.h",
        "src/db/infra/frTime.h",
        "src/db/obj/frAccess.h",
        "src/db/obj/frBPin.h",
        "src/db/obj/frBTerm.h",
        "src/db/obj/frBlock.h",
        "src/db/obj/frBlockObject.h",
        "src/db/obj/frBlockage.h",
        "src/db/obj/frBoundary.h",
        "src/db/obj/frFig.h",
        "src/db/obj/frGCellPattern.h",
        "src/db/obj/frGuide.h",
        "src/db/obj/frInst.h",
        "src/db/obj/frInstBlockage.h",
        "src/db/obj/frInstTerm.h",
        "src/db/obj/frMPin.h",
        "src/db/obj/frMTerm.h",
        "src/db/obj/frMarker.h",
        "src/db/obj/frMaster.h",
        "src/db/obj/frNet.h",
        "src/db/obj/frPin.h",
        "src/db/obj/frRef.h",
        "src/db/obj/frShape.h",
        "src/db/obj/frTerm.h",
        "src/db/obj/frTrackPattern.h",
        "src/db/obj/frVia.h",
        "src/db/taObj/taBlockObject.h",
        "src/db/taObj/taFig.h",
        "src/db/taObj/taPin.h",
        "src/db/taObj/taShape.h",
        "src/db/taObj/taVia.h",
        "src/db/tech/frConstraint.h",
        "src/db/tech/frLayer.h",
        "src/db/tech/frLookupTbl.h",
        "src/db/tech/frTechObject.h",
        "src/db/tech/frViaDef.h",
        "src/db/tech/frViaRuleGenerate.h",
        "src/distributed/drUpdate.h",
        "src/distributed/frArchive.h",
        "src/distributed/paUpdate.h",
        "src/drt-global.h",
        "src/frDesign.h",
        "src/frProfileTask.h",
        "src/frRTree.h",
        "src/frRegionQuery.h",
        "src/gc/DrcDesignSource.h",
        "src/gc/FixedShapeIndex.h",
        "src/gc/FixedShapeSource.h",
        "src/gc/FixedShapeSourceBuilder.h",
        "src/gc/PackedRectIndex.h",
        "src/gc/PerLayerBuild.h",
        "src/gc/StandaloneLimits.h",
        "src/serialization.h",
    ],
    copts = ["-fopenmp"],
    includes = ["src"],
    visibility = [
        "//openroad/drc:__subpackages__",
        "//openroad/drt:__subpackages__",
    ],
    deps = [
        ":base_types",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
        "@boost.io",
        "@boost.polygon",
        "@boost.serialization",
        "@openmp",
    ],
)

cc_library(
    name = "drt_impl",
    srcs = [
        "src/DesignCallBack.cpp",
        "src/DesignCallBack.h",
        "src/TritonRoute.cpp",
        "src/distributed/PinAccessJobDescription.h",
        "src/distributed/RoutingCallBack.h",
        "src/distributed/RoutingJobDescription.h",
        "src/dr/DRWorkerGCContext.cpp",
        "src/dr/FlexDR.cpp",
        "src/dr/FlexDRFlow.cpp",
        "src/dr/FlexDR_conn.cpp",
        "src/dr/FlexDR_conn.h",
        "src/dr/FlexDR_end.cpp",
        "src/dr/FlexDR_init.cpp",
        "src/dr/FlexDR_maze.cpp",
        "src/dr/FlexDR_rq.cpp",
        "src/dr/FlexGridGraph.cpp",
        "src/dr/FlexGridGraph_maze.cpp",
        "src/io/GuideProcessor.cpp",
        "src/io/GuideProcessor.h",
        "src/io/io.cpp",
        "src/io/io_parser_helper.cpp",
        "src/io/io_pin.cpp",
        "src/pa/FlexPA.cpp",
        "src/pa/FlexPA_acc_pattern.cpp",
        "src/pa/FlexPA_acc_point.cpp",
        "src/pa/FlexPA_init.cpp",
        "src/pa/FlexPA_row_pattern.cpp",
        "src/pa/FlexPA_unique.cpp",
        "src/rp/FlexRP.cpp",
        "src/rp/FlexRP.h",
        "src/rp/FlexRP_init.cpp",
        "src/rp/FlexRP_prep.cpp",
        "src/ta/FlexTA.cpp",
        "src/ta/FlexTA_assign.cpp",
        "src/ta/FlexTA_end.cpp",
        "src/ta/FlexTA_init.cpp",
        "src/ta/FlexTA_rq.cpp",
    ],
    hdrs = [
        "include/drt/TritonRoute.h",
        "src/AbstractGraphicsFactory.h",
        "src/dr/AbstractDRGraphics.h",
        "src/dr/DRWorkerGCContext.h",
        "src/dr/FlexDR.h",
        "src/dr/FlexGridGraph.h",
        "src/dr/FlexWavefront.h",
        "src/io/io.h",
        "src/pa/AbstractPAGraphics.h",
        "src/pa/FlexPA.h",
        "src/pa/FlexPA_unique.h",
        "src/ta/AbstractTAGraphics.h",
        "src/ta/FlexTA.h",
    ],
    copts = [
        "-fopenmp",
    ],
    includes = [
        "include",
        "src",
    ],
    visibility = [
        "//openroad/drt:__subpackages__",
    ],
    deps = [
        ":base_types",
        ":db",
        ":detailed_route_service",
        ":pin_access_service",
        "//openroad/drc:check",
        "//openroad/drc:engine",
        "//openroad/dst",
        "//openroad/odb/src/db",
        "//openroad/odb/src/pinGeometry",
        "//openroad/stt",
        "//openroad/utl",
        "@abseil-cpp//absl/synchronization",
        "@boost.asio",
        "@boost.bind",
        "@boost.container",
        "@boost.geometry",
        "@boost.graph",
        "@boost.icl",
        "@boost.io",
        "@boost.polygon",
        "@boost.serialization",
        "@openmp",
    ],
)

cc_library(
    name = "drt",
    hdrs = [
        "include/drt/TritonRoute.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":detailed_route_service",
        ":drt_impl",
        ":pin_access_service",
        "//openroad/odb/src/db",
        "@abseil-cpp//absl/synchronization",
        "@boost.asio",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/GraphicsFactory.cpp",
        "src/GraphicsFactory.h",
        "src/MakeTritonRoute.cpp",
        "src/dr/FlexDR_graphics.cpp",
        "src/dr/FlexDR_graphics.h",
        "src/pa/FlexPA_graphics.cpp",
        "src/pa/FlexPA_graphics.h",
        "src/ta/FlexTA_graphics.cpp",
        "src/ta/FlexTA_graphics.h",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/drt/MakeTritonRoute.h",
    ],
    copts = [
        "-Wno-missing-braces",  # from TCL swigging
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        ":base_types",
        ":db",
        ":drt_impl",
        "//:ord",
        "//openroad/drc:engine",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web:core",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/TritonRoute.tcl",
    ],
    char_array_name = "drt_tcl_inits",
    namespace = "drt",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/TritonRoute.i",
        "//:error_swig",
    ],
    module = "drt",
    namespace_prefix = "drt",
    root_swig_src = "src/TritonRoute.i",
    swig_includes = [
        "src",
    ],
    deps = [
        "//openroad/odb:swig",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/drt/TritonRoute.h",
        "src/TritonRoute-py.i",
        "//:error_swig-py",
    ],
    module = "drt_py",
    root_swig_src = "src/TritonRoute-py.i",
    swig_includes = [
        "include",
    ],
    deps = [
        "//openroad/odb:swig-py",
    ],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/TritonRoute.tcl",
    ],
    visibility = ["//openroad/drt/test:__pkg__"],
)

messages_txt(
    extra_srcs = ["//openroad/drc:message_srcs"],
    visibility = [
        "//docs:__pkg__",
        "//openroad/drt/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":drt"],
)

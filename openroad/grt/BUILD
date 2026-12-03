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

cc_library(
    name = "abstract-fastroute",
    hdrs = [
        "src/fastroute/include/AbstractFastRouteRenderer.h",
        "src/fastroute/include/DataType.h",
    ],
    includes = ["src/fastroute/include"],
    visibility = ["//visibility:private"],
    deps = [
        "//openroad/stt",
        "//openroad/utl",
    ],
)

cc_library(
    name = "abstract-cugr",
    hdrs = [
        "src/cugr/include/AbstractCugrRenderer.h",
    ],
    includes = ["src/cugr/include"],
    visibility = ["//visibility:private"],
    deps = [
        ":groute",
        "//openroad/odb/src/db",
    ],
)

cc_library(
    name = "groute",
    hdrs = ["include/grt/GRoute.h"],
    includes = [
        "include",
    ],
    deps = ["//openroad/odb/src/db"],
)

cc_library(
    name = "route_pt",
    hdrs = ["include/grt/RoutePt.h"],
    includes = [
        "include",
    ],
)

cc_library(
    name = "pin_geometry",
    srcs = ["src/PinGeometry.cpp"],
    hdrs = ["src/PinGeometry.h"],
    includes = ["src"],
    visibility = ["//visibility:private"],
    deps = ["//openroad/odb/src/db"],
)

cc_library(
    name = "fastroute",
    srcs = [
        "src/fastroute/src/FastRoute.cpp",
        "src/fastroute/src/RSMT.cpp",
        "src/fastroute/src/RipUp.cpp",
        "src/fastroute/src/graph2d.cpp",
        "src/fastroute/src/maze.cpp",
        "src/fastroute/src/maze3D.cpp",
        "src/fastroute/src/route.cpp",
        "src/fastroute/src/utility.cpp",
    ],
    hdrs = [
        "src/fastroute/include/FastRoute.h",
        "src/fastroute/include/Graph2D.h",
        "src/fastroute/include/Overflow.h",
    ],
    copts = [
        "-fopenmp",
    ],
    includes = [
        "include",
        "src/fastroute/include",
    ],
    deps = [
        ":abstract-fastroute",
        ":groute",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/est:parasitics_service",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/utl",
        "@boost.container_hash",
        "@boost.icl",
        "@boost.multi_array",
    ],
)

cc_library(
    name = "cugr",
    srcs = [
        "src/cugr/src/CUGR.cpp",
        "src/cugr/src/Design.cpp",
        "src/cugr/src/Design.h",
        "src/cugr/src/GRNet.cpp",
        "src/cugr/src/GRNet.h",
        "src/cugr/src/GRTree.cpp",
        "src/cugr/src/GRTree.h",
        "src/cugr/src/GeoTypes.cpp",
        "src/cugr/src/GeoTypes.h",
        "src/cugr/src/GridGraph.cpp",
        "src/cugr/src/GridGraph.h",
        "src/cugr/src/Layers.cpp",
        "src/cugr/src/Layers.h",
        "src/cugr/src/MazeRoute.cpp",
        "src/cugr/src/MazeRoute.h",
        "src/cugr/src/Netlist.cpp",
        "src/cugr/src/Netlist.h",
        "src/cugr/src/PatternRoute.cpp",
        "src/cugr/src/PatternRoute.h",
        "src/cugr/src/geo.h",
        "src/cugr/src/robin_hood.h",
    ],
    hdrs = [
        "src/cugr/include/CUGR.h",
    ],
    includes = [
        "include",
        "src",
        "src/cugr/include",
        "src/cugr/src",
    ],
    deps = [
        ":abstract-cugr",
        ":groute",
        ":pin_geometry",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/est:parasitics_service",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/utl",
    ],
)

cc_library(
    name = "grt_impl",
    srcs = [
        "src/GlobalRouteOptions.cpp",
        "src/GlobalRouter.cpp",
        "src/Grid.cpp",
        "src/Grid.h",
        "src/Net.cpp",
        "src/Pin.cpp",
        "src/RepairAntennas.cpp",
        "src/RepairAntennas.h",
        "src/RoutingCongestion.cpp",
        "src/RoutingTracks.h",
        "src/Rudy.cpp",
    ],
    hdrs = [
        "include/grt/GlobalRouteOptions.h",
        "include/grt/GlobalRouter.h",
        "include/grt/PinGridLocation.h",
        "include/grt/RoutingCongestion.h",
        "include/grt/Rudy.h",
        "src/AbstractGrouteRenderer.h",
        "src/AbstractRoutingCongestionDataSource.h",
        "src/Net.h",
        "src/Pin.h",
    ],
    copts = [
        "-fopenmp",
    ],
    includes = [
        "include",
        "src",
    ],
    visibility = [
        "//openroad/grt:__subpackages__",
    ],
    deps = [
        ":abstract-fastroute",
        ":cugr",
        ":fastroute",
        ":groute",
        ":pin_geometry",
        ":route_pt",
        "//openroad/ant",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dpl",
        "//openroad/drt:pin_access_service",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/utl",
        "@boost.geometry",
        "@boost.graph",
        "@boost.icl",
        "@boost.iterator",
        "@boost.polygon",
        "@openmp",
    ],
)

cc_library(
    name = "grt",
    hdrs = [
        "include/grt/GlobalRouteOptions.h",
        "include/grt/GlobalRouter.h",
        "include/grt/PinGridLocation.h",
        "include/grt/RoutingCongestion.h",
        "include/grt/Rudy.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":groute",
        ":grt_impl",
        ":route_pt",
        "//openroad/odb/src/db",
        "//openroad/utl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/GrouteRenderer.cpp",
        "src/GrouteRenderer.h",
        "src/MakeGlobalRouter.cpp",
        "src/cugr/src/CugrRenderer.cpp",
        "src/fastroute/src/FastRouteRenderer.cpp",
        "src/heatMap.cpp",
        "src/heatMap.h",
        "src/heatMapRudy.cpp",
        "src/heatMapRudy.h",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/grt/MakeGlobalRouter.h",
        "src/cugr/include/CugrRenderer.h",
        "src/fastroute/include/FastRouteRenderer.h",
    ],
    copts = [
        "-Wno-missing-braces",  # from TCL swigging
        "-fopenmp",
    ],
    includes = [
        "include",
        "src",
        "src/cugr/include",
        "src/fastroute/include",
    ],
    deps = [
        ":abstract-cugr",
        ":abstract-fastroute",
        ":cugr",
        ":fastroute",
        ":groute",
        ":grt_impl",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/utl",
        "//openroad/web:core",
        "@boost.json",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/GlobalRouter.tcl",
    ],
    char_array_name = "grt_tcl_inits",
    namespace = "grt",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/GlobalRouter.i",
        "//:error_swig",
        "//:options_swig",
    ],
    module = "grt",
    namespace_prefix = "grt",
    root_swig_src = "src/GlobalRouter.i",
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
        "include/grt/GlobalRouteOptions.h",
        "include/grt/GlobalRouter.h",
        "src/GlobalRouter-py.i",
        "//:error_swig-py",
        "//:options_swig-py",
    ],
    module = "grt_py",
    root_swig_src = "src/GlobalRouter-py.i",
    swig_includes = [
        "include",
        "src",
    ],
    visibility = ["//:__subpackages__"],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/GlobalRouter.tcl",
    ],
    visibility = ["//openroad/grt/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/grt/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [
        ":grt",
        "//openroad/utl",
        "@boost.json",
    ],
)

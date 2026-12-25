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
    name = "dpl_impl",
    srcs = [
        "src/CheckPlacement.cpp",
        "src/DecapPlacement.cpp",
        "src/FillerPlacement.cpp",
        "src/LegalSiteFinder.cpp",
        "src/NegotiationLegalizer.cpp",
        "src/NegotiationLegalizerPass.cpp",
        "src/Opendp.cpp",
        "src/OptMirror.cpp",
        "src/Optdp.cpp",
        "src/PinAccessRepair.cpp",
        "src/Place.cpp",
        "src/PlacementDRC.cpp",
        "src/dbToOpendp.cpp",
        "src/infrastructure/DecapObjects.h",
        "src/infrastructure/Grid.cpp",
        "src/infrastructure/Objects.cpp",
        "src/infrastructure/Padding.cpp",
        "src/infrastructure/architecture.cxx",
        "src/infrastructure/detailed_segment.h",
        "src/infrastructure/network.cxx",
        "src/legalize_shift.cxx",
        "src/legalize_shift.h",
        "src/objective/detailed_abu.cxx",
        "src/objective/detailed_abu.h",
        "src/objective/detailed_displacement.cxx",
        "src/objective/detailed_displacement.h",
        "src/objective/detailed_hpwl.cxx",
        "src/objective/detailed_hpwl.h",
        "src/objective/detailed_objective.h",
        "src/optimization/detailed.cxx",
        "src/optimization/detailed.h",
        "src/optimization/detailed_generator.h",
        "src/optimization/detailed_global.cxx",
        "src/optimization/detailed_global.h",
        "src/optimization/detailed_global_legacy.cxx",
        "src/optimization/detailed_global_legacy.h",
        "src/optimization/detailed_manager.cxx",
        "src/optimization/detailed_mis.cxx",
        "src/optimization/detailed_mis.h",
        "src/optimization/detailed_orient.cxx",
        "src/optimization/detailed_orient.h",
        "src/optimization/detailed_random.cxx",
        "src/optimization/detailed_random.h",
        "src/optimization/detailed_reorder.cxx",
        "src/optimization/detailed_reorder.h",
        "src/optimization/detailed_vertical.cxx",
        "src/optimization/detailed_vertical.h",
        "src/util/color.cxx",
        "src/util/color.h",
        "src/util/journal.cxx",
        "src/util/symmetry.h",
        "src/util/utility.cxx",
    ],
    hdrs = [
        "include/dpl/Opendp.h",
        "include/dpl/OptMirror.h",
        "src/LegalSiteFinder.h",
        "src/NegotiationLegalizer.h",
        "src/PlacementDRC.h",
        "src/graphics/DplObserver.h",
        "src/infrastructure/Coordinates.h",
        "src/infrastructure/Grid.h",
        "src/infrastructure/Objects.h",
        "src/infrastructure/Padding.h",
        "src/infrastructure/architecture.h",
        "src/infrastructure/network.h",
        "src/optimization/detailed_manager.h",
        "src/util/journal.h",
        "src/util/utility.h",
    ],
    copts = [
        "-fopenmp",
    ],
    includes = [
        "include",
        "src",
    ],
    visibility = [
        "//openroad/dpl:__subpackages__",
    ],
    deps = [
        "//openroad/drt:pin_access_service",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.container_hash",
        "@boost.format",
        "@boost.geometry",
        "@boost.icl",
        "@boost.polygon",
        "@boost.random",
        "@boost.tokenizer",
        "@boost.utility",
        "@coin-or-lemon//:lemon",
        "@fmt",
        "@openmp",
    ],
)

cc_library(
    name = "dpl",
    hdrs = [
        "include/dpl/Opendp.h",
        "include/dpl/OptMirror.h",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":dpl_impl",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@boost.geometry",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakeOpendp.cpp",
        "src/graphics/Graphics.cpp",
        "src/graphics/Graphics.h",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/dpl/MakeOpendp.h",
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        ":dpl_impl",
        "//:ord",
        "//openroad/drt:pin_access_service",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web:core",
        "@boost.icl",
        "@boost.polygon",
        "@boost.utility",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/Opendp.tcl",
    ],
    char_array_name = "dpl_tcl_inits",
    namespace = "dpl",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/Opendp.i",
        "//:error_swig",
    ],
    module = "dpl",
    namespace_prefix = "dpl",
    root_swig_src = "src/Opendp.i",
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
        "include/dpl/Opendp.h",
        "src/Opendp-py.i",
        "//:error_swig-py",
    ],
    module = "dpl_py",
    root_swig_src = "src/Opendp-py.i",
    swig_includes = [
        "include",
        "src",
    ],
    deps = [
        "//openroad/odb:swig-py",
    ],
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/Opendp.tcl",
    ],
    visibility = ["//openroad/dpl/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/dpl/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":dpl"],
)

# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@rules_cc//cc:cc_binary.bzl", "cc_binary")
load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_python//python:defs.bzl", "py_binary")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//bazel/gpu:copts.bzl", "CUDA_COPTS")
load("//bazel/gpu:defs.bzl", "GPU_ONLY")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

cc_library(
    name = "lambertw_delay_calc",
    srcs = ["src/DmpCeffLambertWDelayCalc.cc"],
    hdrs = ["src/DmpCeffLambertWDelayCalc.hh"],
    # OpenSTA keeps dcalc/DmpCeff.hh private to its own target.
    features = ["-layering_check"],
    deps = [
        "//openroad/sta:opensta_lib",
        "@boost.math",
    ],
)

cc_library(
    name = "dbSta",
    srcs = [
        "src/dbSta.cc",
    ],
    hdrs = [
        "include/db_sta/DelayFmt.hh",
        "include/db_sta/dbSta.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":dbNetwork",
        ":dbSdcNetwork",
        ":lambertw_delay_calc",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "@boost.json",
        "@spdlog",
        "@tcl_lang//:tcl",
    ],
)

cc_library(
    name = "nldm_table_utils",
    srcs = [
        "src/levelized_timer/NldmTableUtils.cc",
    ],
    hdrs = [
        "include/db_sta/NldmTableUtils.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        "//openroad/sta:opensta_lib",
    ],
)

cc_library(
    name = "nldm_graph_builder",
    srcs = [
        "src/levelized_timer/NldmGraphBuilder.cc",
    ],
    hdrs = [
        "src/levelized_timer/NldmTemplateTable.hh",
    ],
    includes = [
        "src/levelized_timer",
    ],
    visibility = ["//openroad/dbSta:__subpackages__"],
    deps = [
        ":dbSta",
        ":nldm_table_utils",
        "//openroad/sta:opensta_lib",
    ],
)

cc_library(
    name = "levelized_nldm_timer_cpu",
    srcs = [
        "src/levelized_timer/KokkosNldmKernels.hh",
        "src/levelized_timer/LevelizedNldmTimer.cc",
    ],
    hdrs = [
        "include/db_sta/LevelizedNldmTimer.hh",
    ],
    copts = [
        "-fopenmp",
    ],
    # Kokkos headers have no Bazel module maps.
    features = [
        "-layering_check",
        "-parse_headers",
    ],
    includes = [
        "include",
        "src/levelized_timer",
    ],
    tags = ["manual"],
    target_compatible_with = select({
        "//:gpu_cuda": ["@platforms//:incompatible"],
        "//conditions:default": [],
    }),
    visibility = ["//openroad/dbSta:__subpackages__"],
    deps = [
        ":nldm_graph_builder",
        "//openroad/sta:opensta_lib",
        "@kokkos",
        "@openmp",
    ],
)

cc_library(
    name = "levelized_nldm_timer_gpu",
    srcs = [
        "src/levelized_timer/KokkosNldmKernels.hh",
        "src/levelized_timer/LevelizedNldmTimer.cc",
    ],
    hdrs = [
        "include/db_sta/LevelizedNldmTimer.hh",
    ],
    additional_compiler_inputs = [
        "//bazel/gpu:cuda_placement_new.h",
        "@cuda_local//:compiler_inputs",
    ],
    copts = CUDA_COPTS,
    # Kokkos/CUDA headers have no module maps, and clang's CUDA mode does
    # not support header parsing/modules.
    features = [
        "-layering_check",
        "-parse_headers",
    ],
    includes = [
        "include",
        "src/levelized_timer",
    ],
    local_defines = ["ENABLE_GPU"],
    tags = ["manual"],
    target_compatible_with = GPU_ONLY,
    visibility = ["//openroad/dbSta:__subpackages__"],
    deps = [
        ":nldm_graph_builder",
        "//openroad/sta:opensta_lib",
        "@kokkos",
        "@openmp",
    ],
)

alias(
    name = "levelized_nldm_timer",
    actual = select({
        "//:gpu_cuda": ":levelized_nldm_timer_gpu",
        "//conditions:default": ":levelized_nldm_timer_cpu",
    }),
)

cc_library(
    name = "dbReadVerilog",
    srcs = [
        "src/dbReadVerilog.cc",
    ],
    hdrs = [
        "include/db_sta/dbReadVerilog.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":dbNetwork",
        ":dbSta",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
    ],
)

cc_library(
    name = "SpefWriter",
    srcs = [
        "src/SpefWriter.cc",
    ],
    hdrs = [
        "include/db_sta/SpefWriter.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":dbNetwork",
        ":dbSta",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
    ],
)

cc_library(
    name = "dbSdcNetwork",
    srcs = [
        "src/dbSdcNetwork.cc",
    ],
    hdrs = [
        "src/dbSdcNetwork.hh",
    ],
    includes = [
        "src",
    ],
    visibility = ["//openroad/dbSta/test:__pkg__"],
    deps = [
        "//openroad/sta:opensta_lib",
        "@spdlog",
    ],
)

cc_library(
    name = "IpChecker",
    srcs = [
        "src/IpChecker.cc",
    ],
    hdrs = [
        "include/db_sta/IpChecker.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":dbNetwork",
        ":dbSta",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
    ],
)

cc_library(
    name = "dbNetwork",
    srcs = [
        "src/dbEditHierarchy.cc",
        "src/dbEditHierarchy.hh",
        "src/dbNetwork.cc",
    ],
    hdrs = [
        "include/db_sta/dbNetwork.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/MakeDbSta.cc",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/db_sta/MakeDbSta.hh",
    ],
    copts = [
        "-Wno-missing-braces",  # from TCL swigging
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        ":IpChecker",
        ":dbNetwork",
        ":dbSta",
        "//:ord",
        "//openroad/odb/src/db",
        "//openroad/sta:config",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "@boost.json",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    # Encode sta:tcl_scripts before dbSta.tcl, as dbSta.tcl will
    # override sta_error and sta_warn.
    srcs = ["//openroad/sta:tcl_scripts"] + [
        "src/dbReadVerilog.tcl",
        "src/dbSta.tcl",
    ],
    char_array_name = "dbSta_tcl_inits",
    namespace = "sta",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/dbSta.i",
        "//:error_swig",
        "//openroad/sta:sta_swig_files",
    ],
    module = "dbSta",
    namespace_prefix = "sta",
    root_swig_src = "src/dbSta.i",
    swig_includes = [
        "../../openroad/sta",
        "src",
    ],
    deps = [
        "//openroad/odb:swig",
        # The OpenSTA submodule declares its own swig options (the fork's
        # STA_OPENROAD_FORK define; stock OpenSTA would declare none).
        "//openroad/sta:sta_swig_defs",
    ],
)

messages_txt(
    visibility = ["//docs:__pkg__"],
)

cc_binary(
    name = "ceff_training_data_generator",
    srcs = ["src/ceff_training_data_generator.cc"],
    data = [
        "//openroad/dbSta/test:synthetic_linear.lib",
    ],
    # OpenSTA keeps dcalc/DmpCeff.hh private to its own target.
    features = ["-layering_check"],
    deps = [
        "//openroad/sta:opensta_lib",
    ],
)

py_binary(
    name = "fit_pade",
    srcs = ["src/fit_pade.py"],
    tags = ["manual"],
    deps = [
        "@openroad-pip//numpy",
        "@openroad-pip//pandas",
        "@openroad-pip//scipy",
    ],
)

# Build the generator in target config (srcs, not tools) so manual offline
# regeneration reuses target opensta_lib with target flags instead of compiling
# OpenSTA in exec.
genrule(
    name = "generate_training_data",
    srcs = [
        ":ceff_training_data_generator",
        "//openroad/dbSta/test:synthetic_linear.lib",
    ],
    outs = ["dmp_training_data.csv"],
    cmd = "$(location :ceff_training_data_generator) $(location //openroad/dbSta/test:synthetic_linear.lib) > $@",
    tags = ["manual"],
)

genrule(
    name = "generate_pade_coefficients",
    srcs = [":dmp_training_data.csv"],
    outs = ["PadeCoefficients.h"],
    cmd = "$(location :fit_pade) --csv_path=$< --output=$@",
    tags = ["manual"],
    tools = [":fit_pade"],
)

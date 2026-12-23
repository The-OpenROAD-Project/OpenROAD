load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("@rules_python//python:defs.bzl", "py_library", "py_test")
load("//bazel:man_tcl_checker.bzl", "man_tcl_check_test")
load("//bazel:readme_msgs_checker.bzl", "readme_msgs_check_test")
load("//bazel/gpu:copts.bzl", "CUDA_COPTS")
load("//bazel/gpu:defs.bzl", "GPU_ENV_OFF", "GPU_ONLY")
load("//bazel/kokkos:defs.bzl", "kokkos_backend_tests")
load("//test:regression.bzl", "doc_check_test", "regression_test")

package(features = ["layering_check"])

PASSFAIL_TESTS = [
    "cluster_flops01",
    "congestion_inflation_default",
    "custom_net_weights",
    "options01",
    "timing_options01",
    "place_ios_rd",
    "place_ios_td",
    "thread_count01",
]

# GPU-only PASSFAIL regressions, pinned to the GPU code path (ENABLE_GPU=1).
GPU_TESTS = [
    "region01_gpu",
    "region01_gpu_asym",
]

# ENABLE_GPU=0 on a --config=gpu build with CUDA hidden. Each <name>-gpu-off.tcl
# must stop with GPL-0339 (a GPU build needs a CUDA device even with
# ENABLE_GPU=0) rather than a raw Kokkos/CUDA error. Maps each test to the
# Tcl scripts it sources, which :test_resources excludes.
GPU_OFF_TESTS = {
    "gcd": [],
    "mbff_clock_power_on": [],
}

py_library(
    name = "helpers",
    srcs = ["helpers.py"],
    imports = ["."],
    deps = [
        "//python/openroad:openroadpy",
    ],
)

filegroup(
    name = "asap7pdk",
    srcs = glob([
        "asap7/*.lib.gz",
        "asap7/*.lib",
        "asap7/*.lef",
        "asap7/*.tcl",
    ]),
)

filegroup(
    name = "test_resources",
    # overly broad glob, could be refined later, but
    # symlinks are cheap and OpenROAD binary changes, the common
    # use case is that all tests have to be re-run.
    srcs = glob(
        ["**/*"],
        exclude = [
            test + "." + ext
            for test in PASSFAIL_TESTS + GPU_TESTS + [
                t + "-gpu-off"
                for t in GPU_OFF_TESTS
            ] + ["omp_thread_limit01"]
            for ext in [
                "tcl",
                "py",
            ]
        ],
    ),
)

[regression_test(
    name = test_name,
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
) for test_name in PASSFAIL_TESTS]

[regression_test(
    name = test_name + "-gpu-off",
    data = [":test_resources"] + sourced_scripts,
    env = {
        "CUDA_VISIBLE_DEVICES": "",
        "ENABLE_GPU": "0",
    },
    expected_exit_code = 1,
    target_compatible_with = GPU_ONLY,
) for test_name, sourced_scripts in GPU_OFF_TESTS.items()]

# OpenMP capped below the requested placement thread count: the script asks
# for two threads, OMP_THREAD_LIMIT allows one. Keeps the GPU_ENV_OFF pin.
regression_test(
    name = "omp_thread_limit01",
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
    env = GPU_ENV_OFF | {"OMP_THREAD_LIMIT": "1"},
)

# Re-run Kokkos-heavy regressions with the non-default host backends
# (--//bazel/kokkos:backend=serial|threads). The default build only covers
# openmp. Results must be bit-identical across backends, so the same golden
# files are used. Covers Nesterov placement and its determinism across thread
# counts (nesterov_place_test, place_result_test, timing_driven_test, and
# thread_count01) and MBFF clustering (mbff_test and cluster_flops01). The
# Threads pool size is fixed by the first placement in a process, so
# nesterov_place_test's thread-count check runs single-threaded there;
# thread_count01 starts a fresh process with eight.
kokkos_backend_tests(
    tags = ["kokkos_backend"],
    tests = [
        ":mbff_test",
        ":nesterov_place_test",
        ":place_result_test",
        ":timing_driven_test",
    ] + [
        ":" + test_name + "-tcl_test"
        for test_name in [
            "cluster_flops01",
            "thread_count01",
        ]
    ],
)

# ENABLE_GPU=1 overrides the GPU_ENV_OFF default that regression_test()
# applies to every other test here.
[regression_test(
    name = test_name,
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
    env = {"ENABLE_GPU": "1"},
    tags = ["gpu"],
    target_compatible_with = GPU_ONLY,
) for test_name in GPU_TESTS]

PY_TESTS = [
    "python_bindings",
]

[
    py_test(
        name = test_name,
        srcs = [test_name + ".py"],
        data = [
            ":test_resources",
        ],
        env = GPU_ENV_OFF,
        tags = ["py"],
        deps = [
            ":helpers",
            "//python/openroad:openroadpy",
        ],
    )
    for test_name in PY_TESTS
]

cc_test(
    name = "gpl_fft_unittest",
    srcs = ["fft_test.cc"],
    env = GPU_ENV_OFF,
    linkstatic = True,  # TODO: remove once deps define all symbols
    deps = [
        "//openroad/gpl:gpl_impl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "fftsg_test",
    srcs = ["fftsg_test.cc"],
    linkstatic = True,  # TODO: remove once deps define all symbols
    deps = [
        "//openroad/gpl:gpl_impl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

# GPU FFT backend unit test (plain C++ TU; the GPU code arrives through
# //openroad/gpl's :gpl_kokkos dependency under --config=gpu).
cc_test(
    name = "fft_gpu_test",
    srcs = ["fft_gpu_test.cc"],
    env = {"ENABLE_GPU": "1"},
    linkstatic = True,
    tags = ["gpu"],
    target_compatible_with = GPU_ONLY,
    deps = [
        "//openroad/gpl:gpl_impl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

# GPU wirelength-kernel correctness test. Includes Kokkos-laden headers
# directly, so the TU itself is compiled as CUDA.
cc_test(
    name = "wl_gpu_test",
    srcs = ["wl_gpu_test.cc"],
    additional_compiler_inputs = [
        "//bazel/gpu:cuda_placement_new.h",
        "@cuda_local//:compiler_inputs",
    ],
    copts = CUDA_COPTS,
    env = {"ENABLE_GPU": "1"},
    features = [
        "-layering_check",
        "-parse_headers",
    ],
    linkstatic = True,
    tags = ["gpu"],
    target_compatible_with = GPU_ONLY,
    deps = [
        "//openroad/gpl:gpl_kokkos",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "place_ios_test",
    srcs = ["place_ios_test.cc"],
    data = [
        "gcd.def",
        "nangate45.lef",
        "//test:nangate45_data",
    ],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl:gpl_impl",
        "//openroad/ifp",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/ppl",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "mbff_test",
    srcs = ["mbff_test.cpp"],
    data = [
        "2BitTrayH2/asap7sc7p5t_DFFHQNV2X.lef",
        "2BitTrayH2/asap7sc7p5t_DFFHQNV2X_LVT_TT_nldm_FAKE.lib",
        "4BitTrayH2W2/asap7sc7p5t_DFFHQNH2V2X.lef",
        "4BitTrayH2W2/asap7sc7p5t_DFFHQNH2V2X_LVT_TT_nldm_FAKE.lib",
        "4BitTrayH4/asap7sc7p5t_DFFHQNV4X.lef",
        "4BitTrayH4/asap7sc7p5t_DFFHQNV4X_LVT_TT_nldm_FAKE.lib",
        "SingleBit/asap7sc7p5t_28_L_1x_220121a.lef",
        "SingleBit/asap7sc7p5t_SEQ_LVT_TT_nldm_220123.lib",
        "asap7/asap7_tech_1x_201209.lef",
        "library/test/test0.lef",
        "library/test/test0.lib",
        "mbff_hier.v",
        "mbff_orig_name.v",
    ],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/ant",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dbSta:dbReadVerilog",
        "//openroad/dpl",
        "//openroad/est",
        "//openroad/gpl:gpl_impl",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/rsz",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/tst",
        "//openroad/tst:loaded_design",
        "//openroad/utl",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "routability_driven_test",
    srcs = ["routability_driven_test.cpp"],
    data = ["gcd.def"],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/tst:db_fixture",
        "//openroad/tst:integrated_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "timing_driven_test",
    srcs = ["timing_driven_test.cpp"],
    data = ["simple01-td.def"],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/est",
        "//openroad/gpl",
        "//openroad/gpl:gpl_impl",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:integrated_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "power_base_test",
    srcs = ["power_base_test.cpp"],
    data = [
        "library/nangate45/NangateOpenCellLibrary_typical.lib",
        "nangate45.lef",
        "simple01-td.def",
    ],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/ant",
        "//openroad/cts",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dpl",
        "//openroad/est",
        "//openroad/gpl:gpl_impl",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/rsz",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "placer_base_test",
    srcs = ["placer_base_test.cpp"],
    env = GPU_ENV_OFF,
    deps = [
        ":gpl_design_builder",
        "//openroad/gpl:gpl_impl",
        "//openroad/odb/src/db",
        "//openroad/tst:db_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "route_base_test",
    srcs = ["route_base_test.cpp"],
    data = ["wide_core.def"],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/est",
        "//openroad/gpl:gpl_impl",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/rsz",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:integrated_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "timing_base_test",
    srcs = ["timing_base_test.cpp"],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl:gpl_impl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "estimate_target_density_test",
    srcs = ["estimate_target_density_test.cpp"],
    deps = [
        "//openroad/gpl:gpl_impl",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "congestion_buffers_test",
    srcs = [
        "congestion_buffers_test.cpp",
        "congestion_buffers_timing_test.cpp",
    ],
    data = [
        "gcd.def",
        "simple01-td.def",
    ],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/est",
        "//openroad/gpl:gpl_impl",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/rsz",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:integrated_fixture",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

# How global placement's Nesterov descent ends.
cc_test(
    name = "end_of_descent_test",
    srcs = ["end_of_descent_test.cpp"],
    data = [
        "gcd.def",
        "nangate45.lef",
    ],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl:gpl_impl",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/odb/src/lefin",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "bin_grid_test",
    srcs = ["bin_grid_test.cpp"],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl:gpl_impl",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "overflow_test",
    srcs = ["overflow_test.cpp"],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl:gpl_impl",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "nesterov_place_fixture",
    testonly = True,
    srcs = ["nesterov_place_fixture.cpp"],
    hdrs = ["nesterov_place_fixture.h"],
    deps = [
        "//openroad/gpl",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/tst",
        "@googletest//:gtest",
    ],
)

cc_test(
    name = "nesterov_place_test",
    srcs = ["nesterov_place_test.cpp"],
    data = [
        "asap7/asap7_tech_1x_201209.lef",
        "asap7/asap7sc7p5t_28_R_1x_220121a.lef",
        "blockages.def",
        "density_below_utilization.def",
        "gcd.def",
        "inset_core.def",
        "moved_ios.def",
        "nangate45.lef",
        "nets_without_gradient.def",
        "one_cell_huge_die.def",
        "one_movable_cell.def",
        "single_cell_high_penalty.def",
        "single_cell_small_core.def",
        "sky130hd.lef",
        "tall_core.def",
        "wide_core.def",
        "//test:nangate45_data",
    ],
    env = GPU_ENV_OFF,
    deps = [
        ":nesterov_place_fixture",
        "//openroad/gpl",
        "//openroad/odb/src/db",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

# Manual: under 2 minutes on 8 threads over 4 shards.
cc_test(
    name = "large_design_test",
    size = "enormous",
    srcs = ["large_design_test.cpp"],
    data = [
        "RocketTile_macro.lef",
        "bp_be_top_macro.lef",
        "bp_fe_top_macro.lef",
        "large01.def",
        "large02.def",
        "macro01.def",
        "macro02.def",
        "macro03.def",
        "medium01.def",
        "medium02.def",
        "medium03.def",
        "medium04.def",
        "medium05.def",
        "medium06.def",
        "medium07.def",
        "nangate45.lef",
        "swerv_wrapper_macro.lef",
        "//test:nangate45_data",
    ],
    env = GPU_ENV_OFF,
    shard_count = 4,
    tags = [
        "cpu:8",
        "manual",
    ],
    deps = [
        ":nesterov_place_fixture",
        "//openroad/gpl",
        "//openroad/odb/src/db",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "place_result_test",
    srcs = ["place_result_test.cpp"],
    data = [
        "gcd.def",
        "nangate45.lef",
        "//test:nangate45_data",
    ],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/tst",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "wirelength_gradient_test",
    srcs = ["wirelength_gradient_test.cpp"],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl:gpl_impl",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "wirelength_preconditioner_test",
    srcs = ["wirelength_preconditioner_test.cpp"],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl:gpl_impl",
        "//openroad/odb/src/db",
        "//openroad/tst:db_fixture",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

man_tcl_check_test(
    name = "gpl_man_tcl_check",
    module = "gpl",
)

readme_msgs_check_test(
    name = "gpl_readme_msgs_check",
    data = [
        "//openroad/gpl:doc_files",
        "//openroad/gpl:messages_txt",
    ],
    visibility = ["//visibility:public"],
)

doc_check_test(
    name = "gpl_messages_txt_check",
    check_log = False,
    data = ["//openroad/gpl:messages_txt"],
)

cc_library(
    name = "gpl_design_builder",
    testonly = True,
    srcs = ["gpl_design_builder.cpp"],
    hdrs = ["gpl_design_builder.h"],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:physical_builder",
    ],
)

cc_test(
    name = "known_answer_test",
    srcs = ["known_answer_test.cpp"],
    env = GPU_ENV_OFF,
    deps = [
        ":gpl_design_builder",
        "//openroad/gpl",
        "//openroad/odb/src/db",
        "//openroad/ppl",
        "//openroad/tst",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "metamorphic_test",
    srcs = ["metamorphic_test.cpp"],
    data = [
        "gcd.def",
        "nangate45.lef",
    ],
    env = GPU_ENV_OFF,
    deps = [
        "//openroad/gpl",
        "//openroad/odb/src/db",
        "//openroad/odb/src/defin",
        "//openroad/odb/src/lefin",
        "//openroad/tst",
        "//openroad/utl",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

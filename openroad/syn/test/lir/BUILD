# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

# L-IR core tests; helpers/ holds the helpers all L-IR tests share.

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")

package(
    default_visibility = ["//openroad/syn:__subpackages__"],
    features = ["layering_check"],
)

cc_test(
    name = "bit_range_test",
    srcs = ["TestBitRange.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "tri_types_test",
    srcs = ["TestTriTypes.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "hierarchical_names_test",
    srcs = ["TestHierarchicalNames.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "ids_test",
    srcs = ["TestIds.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "op_test",
    srcs = ["TestOp.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "reg_pin_types_test",
    srcs = ["TestRegPinTypes.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "name_interner_test",
    srcs = ["TestNameInterner.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

# The pools' multi-threaded tests; run them with --config=tsan.
cc_test(
    name = "pool_concurrency_test",
    srcs = ["TestPoolConcurrency.cc"],
    tags = ["tsan"],
    deps = [
        ":test_liberty",
        "//openroad/sta:opensta_lib",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "const_pool_test",
    srcs = ["TestConstPool.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

# Core L-IR test utilities: kCheckWellFormed, addModuleOrFail, and
# ModuleCapacity.
cc_library(
    name = "lir_test_utils",
    testonly = True,
    srcs = ["helpers/LirTestUtils.cc"],
    hdrs = ["helpers/LirTestUtils.h"],
    includes = ["."],
    deps = [
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status:statusor",
        "@googletest//:gtest",
    ],
)

# A small Liberty library whose cells the tests build by hand.
cc_library(
    name = "test_liberty",
    testonly = True,
    srcs = ["helpers/TestLiberty.cc"],
    hdrs = ["helpers/TestLiberty.h"],
    includes = ["."],
    deps = ["//openroad/sta:opensta_lib"],
)

cc_test(
    name = "net_name_priority_test",
    srcs = ["TestNetNamePriority.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "module_builder_test",
    srcs = ["TestModuleBuilder.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "reg_class_pool_test",
    srcs = ["TestRegClassPool.cc"],
    deps = [
        "//openroad/syn/src/lir",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "lib_cell_table_test",
    srcs = ["TestLibCellTable.cc"],
    deps = [
        ":test_liberty",
        "//openroad/sta:opensta_lib",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "design_test",
    srcs = ["TestDesign.cc"],
    tags = ["tsan"],
    deps = [
        ":lir_test_utils",
        ":test_liberty",
        "//openroad/sta:opensta_lib",
        "//openroad/syn/src/lir",
        "//openroad/utl",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "fanout_index_test",
    srcs = ["TestFanoutIndex.cc"],
    deps = [
        ":lir_test_utils",
        ":test_liberty",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "obj_attributes_test",
    srcs = ["TestObjAttributes.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "source_loc_test",
    srcs = ["TestSourceLoc.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "editor_test",
    srcs = ["TestEditor.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "compaction_test",
    srcs = ["TestCompact.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "editor_fuzz_test",
    size = "medium",
    srcs = ["TestEditorFuzz.cc"],
    tags = ["tsan"],
    deps = [
        ":lir_test_utils",
        ":test_liberty",
        "//openroad/sta:opensta_lib",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "tri_state_edits_test",
    srcs = ["TestTriStateEdits.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

# Fixtures shared by well_formed_test and well_formed_edits_test.
cc_library(
    name = "well_formed_fixtures",
    testonly = True,
    hdrs = ["helpers/WellFormedFixtures.h"],
    includes = ["."],
    deps = [
        ":lir_test_utils",
        ":test_liberty",
        "//openroad/sta:opensta_lib",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
    ],
)

cc_test(
    name = "well_formed_test",
    srcs = ["TestWellFormed.cc"],
    deps = [
        ":lir_test_utils",
        ":test_liberty",
        ":well_formed_fixtures",
        "//openroad/sta:opensta_lib",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

# checkWellFormed on modules broken by Editor edits.
cc_test(
    name = "well_formed_edits_test",
    srcs = ["TestWellFormedEdits.cc"],
    deps = [
        ":lir_test_utils",
        ":well_formed_fixtures",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "loop_pairs_test",
    srcs = ["TestLoopPairs.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "traversal_test",
    srcs = ["TestTraversal.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "operator_pool_test",
    srcs = ["TestOperatorPool.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "wiring_test",
    srcs = ["TestWiring.cc"],
    deps = [
        ":lir_test_utils",
        "//openroad/syn/src/lir",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

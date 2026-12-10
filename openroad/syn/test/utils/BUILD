# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

# Unit tests for general-purpose syn data structures.

load("@rules_cc//cc:cc_test.bzl", "cc_test")

package(
    default_visibility = ["//openroad/syn:__subpackages__"],
    features = ["layering_check"],
)

cc_test(
    name = "checksum_test",
    srcs = ["TestChecksum.cc"],
    deps = [
        "//openroad/syn/src/utils",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "sparse_dense_map_test",
    srcs = ["TestSparseDenseMap.cc"],
    deps = [
        "//openroad/syn/src/utils",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

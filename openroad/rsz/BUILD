# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("//bazel:python_wrap_cc.bzl", "python_wrap_cc", "python_wrap_library")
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
    name = "primal_dual_graph",
    hdrs = [
        "src/policy/global/PrimalDualGraph.hh",
    ],
    includes = [
        "src",
    ],
    visibility = ["//openroad/rsz:__subpackages__"],
)

cc_library(
    name = "primal_dual_graph_builder",
    srcs = [
        "src/policy/global/PrimalDualGraphBuilder.cc",
    ],
    hdrs = [
        "src/policy/global/PrimalDualGraphBuilder.hh",
    ],
    includes = [
        "src",
    ],
    visibility = ["//openroad/rsz:__subpackages__"],
    deps = [
        ":primal_dual_graph",
        ":rsz",
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dbSta:nldm_table_utils",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
    ],
)

cc_library(
    name = "primal_dual_solver_cpu",
    srcs = [
        "src/policy/global/KokkosPrimalDualKernels.hh",
        "src/policy/global/PrimalDualSolver.cc",
    ],
    hdrs = [
        "src/policy/global/PrimalDualSolver.hh",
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
        "src",
    ],
    tags = ["manual"],
    target_compatible_with = select({
        "//:gpu_cuda": ["@platforms//:incompatible"],
        "//conditions:default": [],
    }),
    visibility = ["//openroad/rsz:__subpackages__"],
    deps = [
        ":primal_dual_graph",
        "@kokkos",
        "@openmp",
    ],
)

cc_library(
    name = "primal_dual_solver_gpu",
    srcs = [
        "src/policy/global/KokkosPrimalDualKernels.hh",
        "src/policy/global/PrimalDualSolver.cc",
    ],
    hdrs = [
        "src/policy/global/PrimalDualSolver.hh",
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
        "src",
    ],
    local_defines = ["ENABLE_GPU"],
    tags = ["manual"],
    target_compatible_with = GPU_ONLY,
    visibility = ["//openroad/rsz:__subpackages__"],
    deps = [
        ":primal_dual_graph",
        "@kokkos",
        "@openmp",
    ],
)

alias(
    name = "primal_dual_solver",
    actual = select({
        "//:gpu_cuda": ":primal_dual_solver_gpu",
        "//conditions:default": ":primal_dual_solver_cpu",
    }),
    visibility = ["//openroad/rsz:__subpackages__"],
)

cc_library(
    name = "rsz_impl",
    srcs = [
        "src/BalanceRowUsage.cc",
        "src/BufferedNet.cc",
        "src/ConcreteSwapArithModules.cc",
        "src/ConcreteSwapArithModules.hh",
        "src/OdbCallBack.cc",
        "src/PlacementDensityGrid.cc",
        "src/PreChecks.cc",
        "src/Rebuffer.cc",
        "src/Resizer.cc",
        "src/SkewBudget.cc",
        "src/SwapArithModules.hh",
        "src/engine/MoveCommitter.cc",
        "src/engine/MoveTracker.cc",
        "src/engine/OptimizationPolicy.cc",
        "src/engine/OptimizationPolicyConfig.cc",
        "src/engine/Optimizer.cc",
        "src/engine/Optimizer.hh",
        "src/engine/OptimizerTypes.cc",
        "src/engine/PathGroupFilter.cc",
        "src/engine/ProgressReporter.cc",
        "src/engine/TargetCollector.cc",
        "src/engine/profile/RepairSetupAnalysisReport.cc",
        "src/engine/profile/RepairSetupAnalysisReport.hh",
        "src/engine/profile/RepairSetupAnalysisTarget.cc",
        "src/engine/profile/RepairSetupMoveSampler.cc",
        "src/engine/profile/RepairSetupMoveSnapshot.cc",
        "src/engine/profile/RepairSetupProfiler.cc",
        "src/engine/profile/TimingEstimatorReporter.cc",
        "src/engine/profile/TimingEstimatorReporter.hh",
        "src/estimator/PowerEstimator.cc",
        "src/estimator/SequentialTimingEstimator.cc",
        "src/estimator/TimingEstimator.cc",
        "src/estimator/TimingEstimatorBufferTree.cc",
        "src/estimator/TimingEstimatorInternal.hh",
        "src/legacy/move/LegacyBufferCandidate.cc",
        "src/legacy/move/LegacyBufferGenerator.cc",
        "src/legacy/move/LegacyBufferToInvertersCandidate.cc",
        "src/legacy/move/LegacyBufferToInvertersCandidate.hh",
        "src/legacy/move/LegacyBufferToInvertersGenerator.cc",
        "src/legacy/move/LegacyBufferToInvertersGenerator.hh",
        "src/legacy/move/LegacyCloneCandidate.cc",
        "src/legacy/move/LegacyCloneCandidate.hh",
        "src/legacy/move/LegacyCloneGenerator.cc",
        "src/legacy/move/LegacyCloneGenerator.hh",
        "src/legacy/move/LegacyRerouteCandidate.cc",
        "src/legacy/move/LegacyRerouteCandidate.hh",
        "src/legacy/move/LegacyRerouteGenerator.cc",
        "src/legacy/move/LegacyRerouteGenerator.hh",
        "src/legacy/move/LegacySizeDownFanoutCandidate.cc",
        "src/legacy/move/LegacySizeDownFanoutCandidate.hh",
        "src/legacy/move/LegacySizeDownFanoutGenerator.cc",
        "src/legacy/move/LegacySizeDownFanoutGenerator.hh",
        "src/legacy/move/LegacySizeUpCandidate.cc",
        "src/legacy/move/LegacySizeUpGenerator.cc",
        "src/legacy/move/LegacySizeUpMatchCandidate.cc",
        "src/legacy/move/LegacySizeUpMatchCandidate.hh",
        "src/legacy/move/LegacySizeUpMatchGenerator.cc",
        "src/legacy/move/LegacySizeUpMatchGenerator.hh",
        "src/legacy/move/LegacySplitLoadCandidate.cc",
        "src/legacy/move/LegacySplitLoadCandidate.hh",
        "src/legacy/move/LegacySplitLoadGenerator.cc",
        "src/legacy/move/LegacySplitLoadGenerator.hh",
        "src/legacy/move/LegacySwapPinsCandidate.cc",
        "src/legacy/move/LegacySwapPinsCandidate.hh",
        "src/legacy/move/LegacySwapPinsGenerator.cc",
        "src/legacy/move/LegacySwapPinsGenerator.hh",
        "src/legacy/move/LegacyUnbufferCandidate.cc",
        "src/legacy/move/LegacyUnbufferCandidate.hh",
        "src/legacy/move/LegacyUnbufferGenerator.cc",
        "src/legacy/move/LegacyUnbufferGenerator.hh",
        "src/legacy/move/LegacyVtSwapCandidate.cc",
        "src/legacy/move/LegacyVtSwapCandidate.hh",
        "src/legacy/move/LegacyVtSwapGenerator.cc",
        "src/legacy/policy/RecoverPower.cc",
        "src/legacy/policy/RecoverPower.hh",
        "src/legacy/policy/RepairDesign.cc",
        "src/legacy/policy/RepairHold.cc",
        "src/legacy/policy/SetupCritVtSwapPolicy.cc",
        "src/legacy/policy/SetupCritVtSwapPolicy.hh",
        "src/legacy/policy/SetupDirectionalPolicy.cc",
        "src/legacy/policy/SetupDirectionalPolicy.hh",
        "src/legacy/policy/SetupLastGaspPolicy.cc",
        "src/legacy/policy/SetupLastGaspPolicy.hh",
        "src/legacy/policy/SetupLegacyBase.cc",
        "src/legacy/policy/SetupLegacyPolicy.cc",
        "src/legacy/policy/SetupReroutePolicy.cc",
        "src/legacy/policy/SetupReroutePolicy.hh",
        "src/legacy/policy/SetupTnsPolicy.cc",
        "src/legacy/policy/SetupTnsPolicy.hh",
        "src/legacy/policy/SetupWnsPolicy.cc",
        "src/legacy/policy/SetupWnsPolicy.hh",
        "src/move/CellSwap.cc",
        "src/move/MoveCandidate.cc",
        "src/move/MoveGenerator.cc",
        "src/move/RebufferCandidate.cc",
        "src/move/RebufferGenerator.cc",
        "src/move/RebufferPlannerPool.cc",
        "src/move/SizeDownFanoutCandidate.cc",
        "src/move/SizeDownFanoutGenerator.cc",
        "src/move/SplitLoadCandidate.cc",
        "src/move/SplitLoadGenerator.cc",
        "src/move/SwapPinsCandidate.cc",
        "src/move/SwapPinsEquivalence.cc",
        "src/move/SwapPinsEquivalence.hh",
        "src/move/SwapPinsGenerator.cc",
        "src/move/UnbufferCandidate.cc",
        "src/move/UnbufferGenerator.cc",
        "src/policy/batch/BatchPolicy.cc",
        "src/policy/batch/BatchSelector.cc",
        "src/policy/batch/BatchState.cc",
        "src/policy/batch/BottleneckAnalysis.cc",
        "src/policy/global/DualMultipliers.cc",
        "src/policy/global/GlobalSizingPolicy.cc",
        "src/policy/global/GlobalSizingPolicy.hh",
        "src/policy/global/LrState.cc",
        "src/policy/global/LrSubproblem.cc",
        "src/policy/global/ObjectivePower.cc",
        "src/policy/global/SweepEngine.cc",
        "src/policy/global/Termination.cc",
        "src/policy/power/PowerPolicy.cc",
        "src/policy/power/PowerPolicy.hh",
        "src/policy/power/PowerScorer.cc",
        "src/policy/power/PowerScorer.hh",
        "src/policy/power/VtBudget.cc",
        "src/policy/power/VtBudget.hh",
        "src/policy/setup/SetupPolicy.cc",
        "src/policy/setup/SetupScorer.cc",
    ],
    hdrs = [
        "include/rsz/OdbCallBack.hh",
        "include/rsz/PlacementDensityGrid.hh",
        "include/rsz/Resizer.hh",
        "src/BalanceRowUsage.hh",
        "src/BufferedNet.hh",
        "src/PreChecks.hh",
        "src/Rebuffer.hh",
        "src/ResizerObserver.hh",
        "src/SkewBudget.hh",
        "src/engine/MoveCommitter.hh",
        "src/engine/MoveTracker.hh",
        "src/engine/OptimizationContext.hh",
        "src/engine/OptimizationPolicy.hh",
        "src/engine/OptimizationPolicyConfig.hh",
        "src/engine/OptimizerTypes.hh",
        "src/engine/PathGroupFilter.hh",
        "src/engine/ProgressReporter.hh",
        "src/engine/TargetCollector.hh",
        "src/engine/profile/RepairSetupAnalysisTarget.hh",
        "src/engine/profile/RepairSetupMoveSampler.hh",
        "src/engine/profile/RepairSetupMoveSnapshot.hh",
        "src/engine/profile/RepairSetupProfiler.hh",
        "src/estimator/PowerEstimator.hh",
        "src/estimator/SequentialTimingEstimator.hh",
        "src/estimator/TimingEstimator.hh",
        "src/legacy/move/LegacyBufferCandidate.hh",
        "src/legacy/move/LegacyBufferGenerator.hh",
        "src/legacy/move/LegacySizeUpCandidate.hh",
        "src/legacy/move/LegacySizeUpGenerator.hh",
        "src/legacy/move/LegacyVtSwapGenerator.hh",
        "src/legacy/policy/RepairDesign.hh",
        "src/legacy/policy/RepairHold.hh",
        "src/legacy/policy/SetupLegacyBase.hh",
        "src/legacy/policy/SetupLegacyPolicy.hh",
        "src/move/CellSwap.hh",
        "src/move/MoveCandidate.hh",
        "src/move/MoveGenerator.hh",
        "src/move/MoveScorer.hh",
        "src/move/RebufferCandidate.hh",
        "src/move/RebufferGenerator.hh",
        "src/move/RebufferPlannerPool.hh",
        "src/move/SizeDownFanoutCandidate.hh",
        "src/move/SizeDownFanoutGenerator.hh",
        "src/move/SplitLoadCandidate.hh",
        "src/move/SplitLoadGenerator.hh",
        "src/move/SwapPinsCandidate.hh",
        "src/move/SwapPinsGenerator.hh",
        "src/move/UnbufferCandidate.hh",
        "src/move/UnbufferGenerator.hh",
        "src/policy/batch/BatchPolicy.hh",
        "src/policy/batch/BatchSelector.hh",
        "src/policy/batch/BatchState.hh",
        "src/policy/batch/BottleneckAnalysis.hh",
        "src/policy/global/DualMultipliers.hh",
        "src/policy/global/LrState.hh",
        "src/policy/global/LrSubproblem.hh",
        "src/policy/global/ObjectivePower.hh",
        "src/policy/global/SweepEngine.hh",
        "src/policy/global/Termination.hh",
        "src/policy/setup/SetupPolicy.hh",
        "src/policy/setup/SetupScorer.hh",
    ],
    includes = [
        "include",
        "src",
    ],
    linkopts = ["-pthread"],
    visibility = [
        "//openroad/rsz:__subpackages__",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:SpefWriter",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dpl",
        "//openroad/est",
        "//openroad/grt",
        "//openroad/grt:groute",
        "//openroad/grt:route_pt",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/utl",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@boost.container",
        "@boost.container_hash",
        "@boost.polygon",
        "@fmt",
        "@or-tools//ortools/linear_solver",
        "@or-tools//ortools/linear_solver:linear_solver_base",
        "@spdlog",
    ],
)

cc_library(
    name = "rsz",
    hdrs = [
        "include/rsz/OdbCallBack.hh",
        "include/rsz/PlacementDensityGrid.hh",
        "include/rsz/Resizer.hh",
    ],
    includes = [
        "include",
    ],
    deps = [
        ":rsz_impl",
        "//openroad/dbSta",
        "//openroad/dbSta:SpefWriter",
        "//openroad/dbSta:dbNetwork",
        "//openroad/dpl",
        "//openroad/est",
        "//openroad/grt",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/stt",
        "//openroad/utl",
    ],
)

cc_library(
    name = "ui",
    srcs = [
        "src/Graphics.cc",
        "src/Graphics.hh",
        "src/MakeResizer.cc",
        ":swig",
        ":tcl",
    ],
    hdrs = [
        "include/rsz/MakeResizer.hh",
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        ":rsz_impl",
        "//:ord",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/utl",
        "//openroad/web:core",
        "@spdlog",
        "@tcl_lang//:tcl",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/Resizer.tcl",
    ],
    char_array_name = "rsz_tcl_inits",
    namespace = "rsz",
)

tcl_wrap_cc(
    name = "swig",
    srcs = [
        "src/Resizer.i",
        "//:error_swig",
        "//openroad/sta:sta_swig_files",
    ],
    module = "rsz",
    namespace_prefix = "rsz",
    root_swig_src = "src/Resizer.i",
    swig_includes = [
        "../sta",
        "src",
    ],
)

python_wrap_cc(
    name = "swig-py",
    srcs = [
        "include/rsz/Resizer.hh",
        "src/Resizer-py.i",
        "//:error_swig-py",
    ],
    module = "rsz_py",
    root_swig_src = "src/Resizer-py.i",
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
        "src/Resizer.tcl",
    ],
    visibility = ["//openroad/rsz/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/rsz/test:__pkg__",
    ],
)

python_wrap_library(
    name = "py_wrap",
    includes = ["src"],
    deps = [":rsz"],
)

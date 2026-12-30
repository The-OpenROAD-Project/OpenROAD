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
        "src/policy/PrimalDualGraph.hh",
    ],
    includes = [
        "src/policy",
    ],
    visibility = ["//openroad/rsz:__subpackages__"],
)

cc_library(
    name = "primal_dual_graph_builder",
    srcs = [
        "src/policy/PrimalDualGraphBuilder.cc",
    ],
    hdrs = [
        "src/policy/PrimalDualGraphBuilder.hh",
    ],
    includes = [
        "src/policy",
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
        "src/policy/KokkosPrimalDualKernels.hh",
        "src/policy/PrimalDualSolver.cc",
    ],
    hdrs = [
        "src/policy/PrimalDualSolver.hh",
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
        "src/policy",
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
        "src/policy/KokkosPrimalDualKernels.hh",
        "src/policy/PrimalDualSolver.cc",
    ],
    hdrs = [
        "src/policy/PrimalDualSolver.hh",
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
        "src/policy",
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
        "src/DelayEstimator.cc",
        "src/DelayEstimatorBufferTree.cc",
        "src/DelayEstimatorInternal.hh",
        "src/DelayEstimatorReporter.cc",
        "src/DelayEstimatorReporter.hh",
        "src/MoveCommitter.cc",
        "src/MoveTracker.cc",
        "src/OdbCallBack.cc",
        "src/OptimizationPolicyConfig.cc",
        "src/Optimizer.cc",
        "src/Optimizer.hh",
        "src/OptimizerTypes.cc",
        "src/PathGroupFilter.cc",
        "src/PathGroupFilter.hh",
        "src/PlacementDensityGrid.cc",
        "src/PreChecks.cc",
        "src/Rebuffer.cc",
        "src/RecoverPower.cc",
        "src/RecoverPower.hh",
        "src/RepairDesign.cc",
        "src/RepairHold.cc",
        "src/RepairSetupAnalysisReport.cc",
        "src/RepairSetupAnalysisReport.hh",
        "src/RepairSetupAnalysisTarget.cc",
        "src/RepairSetupMoveSampler.cc",
        "src/RepairSetupMoveSnapshot.cc",
        "src/RepairSetupProfiler.cc",
        "src/RepairTargetCollector.cc",
        "src/Resizer.cc",
        "src/ResizerObserver.hh",
        "src/SequentialTimingEstimator.cc",
        "src/ShannonCellIndex.cc",
        "src/ShannonConeApplier.cc",
        "src/ShannonConeExtractor.cc",
        "src/ShannonConePlanner.cc",
        "src/SkewBudget.cc",
        "src/SkewBudget.hh",
        "src/SwapArithModules.hh",
        "src/SwapPinsEquivalence.cc",
        "src/SwapPinsEquivalence.hh",
        "src/lr/DualMultipliers.cc",
        "src/lr/LrState.cc",
        "src/lr/LrSubproblem.cc",
        "src/lr/ObjectivePower.cc",
        "src/lr/SweepEngine.cc",
        "src/lr/Termination.cc",
        "src/move/BufferCandidate.cc",
        "src/move/BufferGenerator.cc",
        "src/move/BufferToInvertersCandidate.cc",
        "src/move/BufferToInvertersCandidate.hh",
        "src/move/BufferToInvertersGenerator.cc",
        "src/move/BufferToInvertersGenerator.hh",
        "src/move/CloneCandidate.cc",
        "src/move/CloneCandidate.hh",
        "src/move/CloneGenerator.cc",
        "src/move/CloneGenerator.hh",
        "src/move/MoveCandidate.cc",
        "src/move/MoveGenerator.cc",
        "src/move/PowerModel.cc",
        "src/move/PowerSwapCandidate.cc",
        "src/move/PowerSwapCandidate.hh",
        "src/move/PowerVtSwapGenerator.cc",
        "src/move/PowerVtSwapGenerator.hh",
        "src/move/RebufferMtCandidate.cc",
        "src/move/RebufferMtGenerator.cc",
        "src/move/RebufferPlannerPool.cc",
        "src/move/RebufferPlannerPool.hh",
        "src/move/RerouteCandidate.cc",
        "src/move/RerouteCandidate.hh",
        "src/move/RerouteGenerator.cc",
        "src/move/RerouteGenerator.hh",
        "src/move/ShannonMuxCandidate.cc",
        "src/move/ShannonMuxGenerator.cc",
        "src/move/ShannonMuxMtGenerator.cc",
        "src/move/SizeDownFanoutCandidate.cc",
        "src/move/SizeDownFanoutCandidate.hh",
        "src/move/SizeDownFanoutGenerator.cc",
        "src/move/SizeDownFanoutGenerator.hh",
        "src/move/SizeDownFanoutMtCandidate.cc",
        "src/move/SizeDownFanoutMtGenerator.cc",
        "src/move/SizeUpCandidate.cc",
        "src/move/SizeUpGenerator.cc",
        "src/move/SizeUpMatchCandidate.cc",
        "src/move/SizeUpMatchCandidate.hh",
        "src/move/SizeUpMatchGenerator.cc",
        "src/move/SizeUpMatchGenerator.hh",
        "src/move/SizeUpMtCandidate.cc",
        "src/move/SizeUpMtGenerator.cc",
        "src/move/SplitLoadCandidate.cc",
        "src/move/SplitLoadCandidate.hh",
        "src/move/SplitLoadGenerator.cc",
        "src/move/SplitLoadGenerator.hh",
        "src/move/SplitLoadMtCandidate.cc",
        "src/move/SplitLoadMtGenerator.cc",
        "src/move/SwapPinsCandidate.cc",
        "src/move/SwapPinsCandidate.hh",
        "src/move/SwapPinsGenerator.cc",
        "src/move/SwapPinsGenerator.hh",
        "src/move/SwapPinsMtCandidate.cc",
        "src/move/SwapPinsMtGenerator.cc",
        "src/move/UnbufferCandidate.cc",
        "src/move/UnbufferCandidate.hh",
        "src/move/UnbufferGenerator.cc",
        "src/move/UnbufferGenerator.hh",
        "src/move/UnbufferMtCandidate.cc",
        "src/move/UnbufferMtGenerator.cc",
        "src/move/VtBudget.cc",
        "src/move/VtBudget.hh",
        "src/move/VtSwapCandidate.cc",
        "src/move/VtSwapCandidate.hh",
        "src/move/VtSwapGenerator.cc",
        "src/move/VtSwapMtCandidate.cc",
        "src/move/VtSwapMtGenerator.cc",
        "src/move/VtSwapMtGenerator.hh",
        "src/policy/BatchSelector.cc",
        "src/policy/BottleneckAnalysis.cc",
        "src/policy/GlobalSizingPolicy.cc",
        "src/policy/GlobalSizingPolicy.hh",
        "src/policy/OptimizationPolicy.cc",
        "src/policy/ParallelEvalPolicy.cc",
        "src/policy/ParallelEvalState.cc",
        "src/policy/PowerParallelEvalPolicy.cc",
        "src/policy/PowerParallelEvalPolicy.hh",
        "src/policy/ProgressReporter.cc",
        "src/policy/SetupCritVtSwapPolicy.cc",
        "src/policy/SetupCritVtSwapPolicy.hh",
        "src/policy/SetupDirectionalPolicy.cc",
        "src/policy/SetupDirectionalPolicy.hh",
        "src/policy/SetupLastGaspPolicy.cc",
        "src/policy/SetupLastGaspPolicy.hh",
        "src/policy/SetupLegacyBase.cc",
        "src/policy/SetupLegacyPolicy.cc",
        "src/policy/SetupParallelEvalPolicy.cc",
        "src/policy/SetupReroutePolicy.cc",
        "src/policy/SetupReroutePolicy.hh",
        "src/policy/SetupTnsPolicy.cc",
        "src/policy/SetupTnsPolicy.hh",
        "src/policy/SetupWnsPolicy.cc",
        "src/policy/SetupWnsPolicy.hh",
    ],
    hdrs = [
        "include/rsz/OdbCallBack.hh",
        "include/rsz/PlacementDensityGrid.hh",
        "include/rsz/Resizer.hh",
        "src/BalanceRowUsage.hh",
        "src/BufferedNet.hh",
        "src/DelayEstimator.hh",
        "src/MoveCommitter.hh",
        "src/MoveTracker.hh",
        "src/OptimizationPolicyConfig.hh",
        "src/OptimizerTypes.hh",
        "src/PreChecks.hh",
        "src/Rebuffer.hh",
        "src/RepairDesign.hh",
        "src/RepairHold.hh",
        "src/RepairSetupAnalysisTarget.hh",
        "src/RepairSetupContext.hh",
        "src/RepairSetupMoveSampler.hh",
        "src/RepairSetupMoveSnapshot.hh",
        "src/RepairSetupProfiler.hh",
        "src/RepairTargetCollector.hh",
        "src/ResizerObserver.hh",
        "src/SequentialTimingEstimator.hh",
        "src/ShannonCellIndex.hh",
        "src/ShannonConePlanner.hh",
        "src/lr/DualMultipliers.hh",
        "src/lr/LrState.hh",
        "src/lr/LrSubproblem.hh",
        "src/lr/ObjectivePower.hh",
        "src/lr/SweepEngine.hh",
        "src/lr/Termination.hh",
        "src/move/BufferCandidate.hh",
        "src/move/BufferGenerator.hh",
        "src/move/MoveCandidate.hh",
        "src/move/MoveGenerator.hh",
        "src/move/PowerModel.hh",
        "src/move/RebufferMtCandidate.hh",
        "src/move/RebufferMtGenerator.hh",
        "src/move/ShannonMuxCandidate.hh",
        "src/move/ShannonMuxGenerator.hh",
        "src/move/ShannonMuxMtGenerator.hh",
        "src/move/SizeDownFanoutMtCandidate.hh",
        "src/move/SizeDownFanoutMtGenerator.hh",
        "src/move/SizeUpCandidate.hh",
        "src/move/SizeUpGenerator.hh",
        "src/move/SizeUpMtCandidate.hh",
        "src/move/SizeUpMtGenerator.hh",
        "src/move/SplitLoadMtCandidate.hh",
        "src/move/SplitLoadMtGenerator.hh",
        "src/move/SwapPinsMtCandidate.hh",
        "src/move/SwapPinsMtGenerator.hh",
        "src/move/UnbufferMtCandidate.hh",
        "src/move/UnbufferMtGenerator.hh",
        "src/move/VtSwapGenerator.hh",
        "src/move/VtSwapMtCandidate.hh",
        "src/policy/BatchSelector.hh",
        "src/policy/BottleneckAnalysis.hh",
        "src/policy/OptimizationPolicy.hh",
        "src/policy/ParallelEvalPolicy.hh",
        "src/policy/ParallelEvalState.hh",
        "src/policy/ProgressReporter.hh",
        "src/policy/SetupLegacyBase.hh",
        "src/policy/SetupLegacyPolicy.hh",
        "src/policy/SetupParallelEvalPolicy.hh",
    ],
    includes = [
        "include",
        "src",
        "src/lr",
        "src/move",
        "src/policy",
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
        "@abseil-cpp//absl/container:flat_hash_set",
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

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
        "src/engine/BatchEngine.cc",
        "src/engine/BatchSelector.cc",
        "src/engine/BatchState.cc",
        "src/engine/BottleneckAnalysis.cc",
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
        "src/engine/profile/DelayModelReporter.cc",
        "src/engine/profile/DelayModelReporter.hh",
        "src/engine/profile/RepairSetupAnalysisReport.cc",
        "src/engine/profile/RepairSetupAnalysisReport.hh",
        "src/engine/profile/RepairSetupAnalysisTarget.cc",
        "src/engine/profile/RepairSetupMoveSampler.cc",
        "src/engine/profile/RepairSetupMoveSnapshot.cc",
        "src/engine/profile/RepairSetupProfiler.cc",
        "src/lr/DualMultipliers.cc",
        "src/lr/LrState.cc",
        "src/lr/LrSubproblem.cc",
        "src/lr/ObjectivePower.cc",
        "src/lr/SweepEngine.cc",
        "src/lr/Termination.cc",
        "src/model/DelayModel.cc",
        "src/model/DelayModelBufferTree.cc",
        "src/model/DelayModelInternal.hh",
        "src/model/PowerModel.cc",
        "src/model/SequentialModel.cc",
        "src/model/TimingContract.cc",
        "src/model/VtBudget.cc",
        "src/model/VtBudget.hh",
        "src/move/CellSwap.cc",
        "src/move/HoldBufferCandidate.cc",
        "src/move/HoldBufferGenerator.cc",
        "src/move/MoveCandidate.cc",
        "src/move/MoveGenerator.cc",
        "src/move/RebufferCandidate.cc",
        "src/move/RebufferGenerator.cc",
        "src/move/RebufferPlannerPool.cc",
        "src/move/SizeDownFanoutCandidate.cc",
        "src/move/SizeDownFanoutCandidate.hh",
        "src/move/SizeDownFanoutGenerator.cc",
        "src/move/SizeDownFanoutGenerator.hh",
        "src/move/SplitLoadCandidate.cc",
        "src/move/SplitLoadGenerator.cc",
        "src/move/SwapPinsCandidate.cc",
        "src/move/SwapPinsEquivalence.cc",
        "src/move/SwapPinsEquivalence.hh",
        "src/move/SwapPinsGenerator.cc",
        "src/move/SwapPinsGenerator.hh",
        "src/move/UnbufferCandidate.cc",
        "src/move/UnbufferGenerator.cc",
        "src/move/legacy/BufferCandidate.cc",
        "src/move/legacy/BufferGenerator.cc",
        "src/move/legacy/BufferToInvertersCandidate.cc",
        "src/move/legacy/BufferToInvertersCandidate.hh",
        "src/move/legacy/BufferToInvertersGenerator.cc",
        "src/move/legacy/BufferToInvertersGenerator.hh",
        "src/move/legacy/CloneCandidate.cc",
        "src/move/legacy/CloneCandidate.hh",
        "src/move/legacy/CloneGenerator.cc",
        "src/move/legacy/CloneGenerator.hh",
        "src/move/legacy/RerouteCandidate.cc",
        "src/move/legacy/RerouteCandidate.hh",
        "src/move/legacy/RerouteGenerator.cc",
        "src/move/legacy/RerouteGenerator.hh",
        "src/move/legacy/SizeDownFanoutCandidate.cc",
        "src/move/legacy/SizeDownFanoutCandidate.hh",
        "src/move/legacy/SizeDownFanoutGenerator.cc",
        "src/move/legacy/SizeDownFanoutGenerator.hh",
        "src/move/legacy/SizeUpCandidate.cc",
        "src/move/legacy/SizeUpGenerator.cc",
        "src/move/legacy/SizeUpMatchCandidate.cc",
        "src/move/legacy/SizeUpMatchCandidate.hh",
        "src/move/legacy/SizeUpMatchGenerator.cc",
        "src/move/legacy/SizeUpMatchGenerator.hh",
        "src/move/legacy/SplitLoadCandidate.cc",
        "src/move/legacy/SplitLoadCandidate.hh",
        "src/move/legacy/SplitLoadGenerator.cc",
        "src/move/legacy/SplitLoadGenerator.hh",
        "src/move/legacy/SwapPinsCandidate.cc",
        "src/move/legacy/SwapPinsCandidate.hh",
        "src/move/legacy/SwapPinsGenerator.cc",
        "src/move/legacy/SwapPinsGenerator.hh",
        "src/move/legacy/UnbufferCandidate.cc",
        "src/move/legacy/UnbufferCandidate.hh",
        "src/move/legacy/UnbufferGenerator.cc",
        "src/move/legacy/UnbufferGenerator.hh",
        "src/move/legacy/VtSwapCandidate.cc",
        "src/move/legacy/VtSwapCandidate.hh",
        "src/move/legacy/VtSwapGenerator.cc",
        "src/policy/global/GlobalSizingPolicy.cc",
        "src/policy/global/GlobalSizingPolicy.hh",
        "src/policy/hold/HoldPathGroupScope.cc",
        "src/policy/hold/HoldPolicy.cc",
        "src/policy/hold/HoldScorer.cc",
        "src/policy/hold/HoldSetupGuard.cc",
        "src/policy/hold/HoldSlowdownStrategy.cc",
        "src/policy/legacy/RecoverPower.cc",
        "src/policy/legacy/RecoverPower.hh",
        "src/policy/legacy/RepairDesign.cc",
        "src/policy/legacy/RepairHold.cc",
        "src/policy/legacy/SetupCritVtSwapPolicy.cc",
        "src/policy/legacy/SetupCritVtSwapPolicy.hh",
        "src/policy/legacy/SetupDirectionalPolicy.cc",
        "src/policy/legacy/SetupDirectionalPolicy.hh",
        "src/policy/legacy/SetupLastGaspPolicy.cc",
        "src/policy/legacy/SetupLastGaspPolicy.hh",
        "src/policy/legacy/SetupLegacyBase.cc",
        "src/policy/legacy/SetupLegacyPolicy.cc",
        "src/policy/legacy/SetupReroutePolicy.cc",
        "src/policy/legacy/SetupReroutePolicy.hh",
        "src/policy/legacy/SetupTnsPolicy.cc",
        "src/policy/legacy/SetupTnsPolicy.hh",
        "src/policy/legacy/SetupWnsPolicy.cc",
        "src/policy/legacy/SetupWnsPolicy.hh",
        "src/policy/power/PowerPolicy.cc",
        "src/policy/power/PowerPolicy.hh",
        "src/policy/power/PowerScorer.cc",
        "src/policy/power/PowerScorer.hh",
        "src/policy/setup/SetupPolicy.cc",
        "src/policy/setup/SetupScorer.cc",
    ],
    hdrs = [
        "include/rsz/OdbCallBack.hh",
        "include/rsz/PlacementDensityGrid.hh",
        "include/rsz/Resizer.hh",
        "src/BufferedNet.hh",
        "src/PreChecks.hh",
        "src/Rebuffer.hh",
        "src/ResizerObserver.hh",
        "src/SkewBudget.hh",
        "src/engine/BatchEngine.hh",
        "src/engine/BatchSelector.hh",
        "src/engine/BatchState.hh",
        "src/engine/BottleneckAnalysis.hh",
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
        "src/lr/DualMultipliers.hh",
        "src/lr/LrState.hh",
        "src/lr/LrSubproblem.hh",
        "src/lr/ObjectivePower.hh",
        "src/lr/SweepEngine.hh",
        "src/lr/Termination.hh",
        "src/model/DelayModel.hh",
        "src/model/PowerModel.hh",
        "src/model/SequentialModel.hh",
        "src/model/TimingContract.hh",
        "src/move/CellSwap.hh",
        "src/move/HoldBufferCandidate.hh",
        "src/move/HoldBufferGenerator.hh",
        "src/move/MoveCandidate.hh",
        "src/move/MoveGenerator.hh",
        "src/move/MoveScorer.hh",
        "src/move/RebufferCandidate.hh",
        "src/move/RebufferGenerator.hh",
        "src/move/RebufferPlannerPool.hh",
        "src/move/SplitLoadCandidate.hh",
        "src/move/SplitLoadGenerator.hh",
        "src/move/SwapPinsCandidate.hh",
        "src/move/UnbufferCandidate.hh",
        "src/move/UnbufferGenerator.hh",
        "src/move/legacy/BufferCandidate.hh",
        "src/move/legacy/BufferGenerator.hh",
        "src/move/legacy/SizeUpCandidate.hh",
        "src/move/legacy/SizeUpGenerator.hh",
        "src/move/legacy/VtSwapGenerator.hh",
        "src/policy/hold/HoldPathGroupScope.hh",
        "src/policy/hold/HoldPolicy.hh",
        "src/policy/hold/HoldScorer.hh",
        "src/policy/hold/HoldSetupGuard.hh",
        "src/policy/hold/HoldSlowdownStrategy.hh",
        "src/policy/legacy/RepairDesign.hh",
        "src/policy/legacy/RepairHold.hh",
        "src/policy/legacy/SetupLegacyBase.hh",
        "src/policy/legacy/SetupLegacyPolicy.hh",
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
        "@boost.multi_array",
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

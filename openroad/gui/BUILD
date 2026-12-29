# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2025, The OpenROAD Authors

load("@bazel_skylib//rules:expand_template.bzl", "expand_template")
load("@qt-bazel//:build_defs.bzl", "qt6_library", "qt6_resource_library")
load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_pkg//pkg:mappings.bzl", "pkg_files")
load("//bazel:tcl_encode_or.bzl", "tcl_encode")
load("//bazel:tcl_wrap_cc.bzl", "tcl_wrap_cc")
load("//test:regression.bzl", "messages_txt")

package(
    default_visibility = ["//:__subpackages__"],
    features = ["layering_check"],
)

# Qt-free stub GUI target; Qt builds link :gui_qt instead.
cc_library(
    name = "gui",
    srcs = [
        "src/makeGui.cpp",
        ":gui_swig",
        ":tcl",
    ],
    hdrs = [
        "include/gui/MakeGui.h",
        "include/gui/gui.h",
    ],
    includes = [
        "include",
        "src",
    ],
    deps = [
        "//:ord",
        "//openroad/dbSta",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web:core",
        "@tcl_lang//:tcl",
    ],
)

# For display-less environments, replace :gui_qt with :gui_qt_headless in the root BUILD.bazel.
QT_GUI_PLATFORMS = {
    "headless": "_headless",
    "native": "",
}

[
    qt6_library(
        name = "gui_qt" + suffix,
        srcs = glob(
            include = [
                "src/*.cpp",
            ],
            # Replaced by gui.cpp in Qt builds.
            exclude = [
                "src/makeGui.cpp",
            ],
        ) + [
            ":gui_swig",
            ":tcl",
        ],
        hdrs = [
            "include/gui/MakeGui.h",
            "include/gui/gui.h",
        ],
        defines = select({
            "@platforms//os:linux": ["STATIC_QPA_PLUGIN_XCB=1"],
            "//conditions:default": [],
        }),
        includes = [
            "include",
            "src",
            "ui",
        ],
        moc_hdrs = glob(["src/*.h"]),
        qt_gui_platform = platform,
        uic_srcs = glob(["ui/*.ui"]) if platform == "native" else [],
        deps = [
            ":qt_resources",
            "//:ord",
            "//openroad/dbSta",
            "//openroad/dbSta:dbNetwork",
            "//openroad/odb/src/db",
            "//openroad/odb/src/defout",
            "//openroad/sta:opensta_lib",
            "//openroad/utl",
            "//openroad/web:core",
            "@abseil-cpp//absl/synchronization",
            "@boost.algorithm",
            "@boost.geometry",
            "@boost.multi_array",
            "@spdlog",
            "@tcl_lang//:tcl",
        ] + ([":uic_lib"] if platform == "headless" else []),
    )
    for platform, suffix in QT_GUI_PLATFORMS.items()
]

# Workaround: qt6_library supports only one uic_srcs target per package.
cc_library(
    name = "uic_lib",
    hdrs = [
        ":ui/ui_findDlg.h",
        ":ui/ui_gotoDlg.h",
        ":ui/ui_highlightGroupDlg.h",
        ":ui/ui_selectedWidget.h",
    ],
    includes = [
        "ui",
    ],
    deps = [
        "@qt-bazel//qt_source:core",
        "@qt-bazel//qt_source:widgets",
    ],
)

qt6_resource_library(
    name = "qt_resources",
    data_srcs = glob([
        "resources/**/*.png",
    ]),
    external_init_name = "resource",
    qrc_srcs = [
        "resources/resource.qrc",
    ],
)

tcl_wrap_cc(
    name = "gui_swig",
    srcs = [
        "src/gui.i",
        "//:error_swig",
    ],
    module = "gui",
    namespace_prefix = "gui",
    root_swig_src = "src/gui.i",
    runtime_header = "src/tclSwig.h",
    swig_includes = [
        "src",
    ],
)

tcl_encode(
    name = "tcl",
    srcs = [
        "src/gui.tcl",
    ],
    char_array_name = "gui_tcl_inits",
    namespace = "gui",
)

filegroup(
    name = "doc_files",
    srcs = [
        "README.md",
        "src/gui.tcl",
    ],
    visibility = ["//openroad/gui/test:__pkg__"],
)

messages_txt(
    visibility = [
        "//docs:__pkg__",
        "//openroad/gui/test:__pkg__",
    ],
)

# @OPENROAD_PREFIX@ is substituted at install time by //bazel:install.sh.
expand_template(
    name = "desktop_entry",
    out = "openroad.desktop",
    substitutions = {
        "${OPENROAD_SHARE_GUI_DIR}": "@OPENROAD_PREFIX@/share/openroad/gui",
    },
    template = "resources/openroad.desktop.in",
)

pkg_files(
    name = "desktop_files",
    srcs = [
        "resources/icon.png",
        ":openroad.desktop",
    ],
    renames = {
        ":openroad.desktop": "share/applications/openroad.desktop",
        "resources/icon.png": "share/openroad/gui/icon.png",
    },
    visibility = ["//packaging:__pkg__"],
)

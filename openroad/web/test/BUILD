load("@aspect_rules_js//js:defs.bzl", "js_library", "js_test")
load("@npm//:defs.bzl", "npm_link_all_packages")
load("@npm_web//openroad/web:eslint/package_json.bzl", eslint_bin = "bin")

# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2022-2026, The OpenROAD Authors
load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("@rules_python//python:defs.bzl", "py_test")
load("//test:regression.bzl", "regression_test")
load("//tools/lint:linters.bzl", "eslint_test")

package(features = ["layering_check"])

npm_link_all_packages(name = "node_modules")

TESTS = [
    "display_option_keys",
    "save_image_cluster_view",
    "save_images_web",
]

filegroup(
    name = "test_resources",
    # overly broad glob, could be refined later, but
    # symlinks are cheap and OpenROAD binary changes, the common
    # use case is that all tests have to be re-run.
    srcs = glob(
        ["**/*"],
        exclude = [
            test + "." + ext
            for test in TESTS
            for ext in [
                "tcl",
                "py",
            ]
        ],
    ),
)

[regression_test(
    name = test_name,
    # Passfail, like the CMake registration: the log carries absolute paths
    # and image sizes, so there is no golden file to diff it against.
    check_log = False,
    check_passfail = True,
    data = [":test_resources"],
) for test_name in TESTS]

JS_FILES = ["//openroad/web:js_files"]

DOM_TEST_DATA = [
    "js/setup-dom.js",
    ":node_modules/jsdom",
    "//openroad/web:node_modules/lit",
] + JS_FILES

py_test(
    name = "npm_lock_test",
    srcs = ["npm_lock_test.py"],
    data = [
        "package.json",
        "pnpm-lock.yaml",
        "pnpm-workspace.yaml",
        "//openroad/web:package.json",
        "//openroad/web:pnpm-lock.yaml",
        "//openroad/web:pnpm-workspace.yaml",
    ],
    deps = ["@openroad-pip//pyyaml"],
)

py_test(
    name = "bundle_test",
    srcs = ["bundle_test.py"],
    data = JS_FILES + [
        "//openroad/web:bundle/THIRD_PARTY_LICENSES.txt",
        "//openroad/web:bundle/app.min.js",
        "//openroad/web:bundle/index.html",
        "//openroad/web:bundle/report.min.js",
    ],
)

# The ESLint run by //tools/lint:linters.bzl%eslint.  Declared here, not in
# //openroad/web, so the dev-only lint repos stay out of //:openroad's packages.
eslint_bin.eslint_binary(
    name = "eslint",
    visibility = ["//visibility:public"],
)

js_library(
    name = "js_tests",
    srcs = glob(["js/*.js"]),
)

eslint_test(
    name = "eslint_test",
    srcs = [
        ":js_tests",
        "//openroad/web:app_js",
    ],
)

test_suite(
    name = "cpp_tests",
    tests = [
        ":browser_launcher_test",
        ":descriptors_test",
        ":field_solver_handler_test",
        ":gif_test",
        ":gui_dispatch_test",
        ":heat_map_test",
        ":interconnect3d_test",
        ":request_handler_test",
        ":save_display_controls_test",
        ":save_image_test",
        ":script_view_test",
        ":search_test",
        ":session_lifetime_test",
        ":tile_generator_test",
        ":web_assets_test",
    ],
)

js_test(
    name = "coordinates_test",
    data = JS_FILES,
    entry_point = "js/test-coordinates.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "table_columns_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-table-columns.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "display_state_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-display-state.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "schematic_widget_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-schematic-widget.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "schematic_names_test",
    data = DOM_TEST_DATA + [
        "//openroad/web:node_modules/netlistsvg",
        "//openroad/web:src/openroad_skin.svg",
    ],
    entry_point = "js/test-schematic-names.js",
    no_copy_to_bin = JS_FILES + ["//openroad/web:src/openroad_skin.svg"],
)

js_test(
    name = "schematic_pins_test",
    data = [
        "//openroad/web:esbuild.config.mjs",
        "//openroad/web:node_modules/netlistsvg",
        "//openroad/web:src/openroad_skin.svg",
    ],
    entry_point = "js/test-schematic-pins.js",
    no_copy_to_bin = [
        "//openroad/web:esbuild.config.mjs",
        "//openroad/web:src/openroad_skin.svg",
    ],
)

js_test(
    name = "three_subset_test",
    data = JS_FILES + ["//openroad/web:node_modules/three"],
    entry_point = "js/test-three-subset.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "vis_tree_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-vis-tree.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "hierarchy_browser_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-hierarchy-browser.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "context_menu_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-context-menu.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "zoom_gesture_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-zoom-gesture.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "search_nav_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-search-nav.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "capture_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-capture.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "ide_layout_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-ide-layout.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "websocket_manager_test",
    data = JS_FILES,
    entry_point = "js/test-websocket-manager.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "websocket_tile_layer_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-websocket-tile-layer.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "color_tree_test",
    data = JS_FILES,
    entry_point = "js/test-color-tree.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "checkbox_tree_model_test",
    data = JS_FILES,
    entry_point = "js/test-checkbox-tree-model.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "display_controls_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-display-controls.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "clusters_widget_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-clusters-widget.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "hierarchy_panel_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-hierarchy-panel.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "ui_utils_test",
    data = JS_FILES,
    entry_point = "js/test-ui-utils.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "clock_tree_widget_test",
    data = JS_FILES,
    entry_point = "js/test-clock-tree-widget.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "charts_widget_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-charts-widget.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "timing_widget_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-timing-widget.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "timing_cone_widget_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-timing-cone.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "inspector_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-inspector.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "ruler_test",
    data = JS_FILES,
    entry_point = "js/test-ruler.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "label_manager_test",
    data = JS_FILES,
    entry_point = "js/test-label-manager.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "tcl_completer_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-tcl-completer.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "drc_widget_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-drc-widget.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "selection_browser_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-selection-browser.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "menu_bar_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-menu-bar.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "toolbar_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-toolbar.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "options_dialogs_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-options-dialogs.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "image_export_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-image-export.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "edit_dialogs_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-edit-dialogs.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "status_indicator_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-status-indicator.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "merged_tile_layer_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-merged-tile-layer.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "tile_merge_test",
    data = JS_FILES,
    entry_point = "js/test-tile-merge.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "layer_extents_test",
    data = JS_FILES,
    entry_point = "js/test-layer-extents.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "dpr_test",
    data = JS_FILES,
    entry_point = "js/test-dpr.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "device_pixels_test",
    data = JS_FILES,
    entry_point = "js/test-device-pixels.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "theme_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-theme.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "title_test",
    data = JS_FILES,
    entry_point = "js/test-title.js",
    no_copy_to_bin = JS_FILES,
)

js_test(
    name = "field_solver_widget_test",
    data = DOM_TEST_DATA,
    entry_point = "js/test-field-solver-widget.js",
    no_copy_to_bin = JS_FILES,
)

cc_test(
    name = "clock_tree_report_test",
    srcs = ["cpp/TestClockTreeReport.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:core",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "descriptors_test",
    srcs = ["cpp/TestDescriptors.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:db_fixture",
        "//openroad/tst:nangate45_fixture",
        "//openroad/tst:physical_builder",
        "//openroad/web",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "hierarchy_report_test",
    srcs = ["cpp/TestHierarchyReport.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:color",
        "//openroad/web:core",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "gif_test",
    srcs = ["cpp/TestGif.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "interconnect3d_test",
    srcs = ["cpp/Test3DInterconnects.cpp"],
    data = ["//test:nangate45_data"],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

js_test(
    name = "interconnect3d_js_test",
    data = DOM_TEST_DATA + ["//openroad/web:node_modules/three"],
    entry_point = "js/test-interconnect3d.js",
    no_copy_to_bin = JS_FILES,
)

cc_test(
    name = "heat_map_test",
    srcs = ["cpp/TestHeatMap.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:nangate45_fixture",
        "//openroad/utl",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "field_solver_handler_test",
    srcs = ["cpp/TestFieldSolverHandler.cpp"],
    data = [
        "//openroad/fsv/test:GT2.itf",
        "//openroad/fsv/test:sky130.itf",
    ],
    deps = [
        "//openroad/fsv:field_solver",
        "//openroad/odb/src/db",
        "//openroad/utl",
        "//openroad/web",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "web_assets_test",
    srcs = ["cpp/TestWebAssets.cpp"],
    deps = [
        "//openroad/web",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "request_handler_test",
    srcs = ["cpp/TestRequestHandler.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:db_fixture",
        "//openroad/tst:nangate45_fixture",
        "//openroad/utl",
        "//openroad/web",
        "//openroad/web:color",
        "//openroad/web:core",
        "@boost.asio",
        "@boost.beast",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "session_lifetime_test",
    srcs = ["cpp/TestSessionLifetime.cpp"],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:physical_builder",
        "//openroad/utl",
        "//openroad/web",
        "@boost.asio",
        "@boost.beast",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "tile_generator_test",
    srcs = ["cpp/TestTileGenerator.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/tst:physical_builder",
        "//openroad/utl",
        "//openroad/web",
        "//openroad/web:color",
        "//openroad/web:core",
        "//third-party/lodepng",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
        "@spdlog",
    ],
)

cc_test(
    name = "search_test",
    srcs = ["cpp/TestSearch.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/utl",
        "//openroad/web",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
        "@spdlog",
    ],
)

cc_test(
    name = "save_image_test",
    srcs = ["cpp/TestSaveImage.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:color",
        "//openroad/web:core",
        "//third-party/lodepng",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "gui_dispatch_test",
    srcs = ["cpp/TestGuiDispatch.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "script_view_test",
    srcs = ["cpp/TestScriptView.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "snap_test",
    srcs = ["cpp/TestSnap.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:core",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "timing_cone_test",
    srcs = ["cpp/TestTimingCone.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:db_fixture",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:color",
        "//openroad/web:core",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "timing_report_test",
    srcs = ["cpp/TestTimingReport.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:db_fixture",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "charts_test",
    srcs = ["cpp/TestCharts.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/dbSta",
        "//openroad/dbSta:dbNetwork",
        "//openroad/odb/src/db",
        "//openroad/sta:opensta_lib",
        "//openroad/tst:db_fixture",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "labels_test",
    srcs = ["cpp/TestLabels.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:color",
        "//openroad/web:core",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "browser_launcher_test",
    srcs = ["cpp/TestBrowserLauncher.cpp"],
    deps = [
        "//openroad/web:browser_launcher",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "glyph_cache_test",
    srcs = ["cpp/TestGlyphCache.cpp"],
    deps = [
        "//openroad/web",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "debug_graphics_test",
    srcs = ["cpp/TestDebugGraphics.cpp"],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/web",
        "//openroad/web:core",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "save_report_test",
    srcs = ["cpp/TestSaveReport.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:core",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "save_display_controls_test",
    srcs = ["cpp/TestSaveDisplayControls.cpp"],
    data = [
        "//test:nangate45_data",
    ],
    deps = [
        "//openroad/odb/src/db",
        "//openroad/tst:nangate45_fixture",
        "//openroad/web",
        "//openroad/web:core",
        "@boost.json",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

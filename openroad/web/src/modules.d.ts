// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// What esbuild resolves and tsc cannot: the skin, through esbuild.config.mjs's
// compact-svg plugin, and netlistsvg, which ships no types.

declare module '*.svg' {
    const text: string;
    export default text;
}

declare module 'netlistsvg';

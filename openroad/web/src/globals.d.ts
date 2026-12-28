// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// The globals leaflet-global.js and vendor-globals.js set.

import type * as Leaflet from 'leaflet';
import type * as Netlistsvg from 'netlistsvg';
import type * as ThreeSubset from './three-subset.js';

declare global {
    const L: typeof Leaflet;
    // var, so that globalThis and window have them as properties too.
    // Undefined in a saved report, which does not load vendor-globals.js.
    var THREE: typeof ThreeSubset | undefined;
    var netlistsvg: typeof Netlistsvg | undefined;
    var openroadSkin: string | undefined;

    interface Window {
        __lastSchematic: unknown;
    }
}

export {};

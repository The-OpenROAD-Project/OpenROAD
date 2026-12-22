// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

import { describe, it, beforeEach } from 'node:test';
import assert from 'node:assert/strict';
import { dom, waitForMicrotasks } from './setup-dom.js';

const {
    anyGroupOn, chipletLayerExceptions, layerRangeSet, nonSolidPatterns,
    populateDisplayControls,
} = await import('../../src/display-controls.js');
const { beginSelection } = await import('../../src/ui-utils.js');

// 10 layers: Metal1, Via1, Metal2, Via2, ... Metal5, Via5
const COUNT = 10;

describe('layerRangeSet', () => {
    it('show only selected (center only)', () => {
        const s = layerRangeSet(3, 0, 0, COUNT);
        assert.deepEqual(s, new Set([3]));
    });

    it('range ±1 in the middle', () => {
        const s = layerRangeSet(4, 1, 1, COUNT);
        assert.deepEqual(s, new Set([3, 4, 5]));
    });

    it('range ±2 in the middle', () => {
        const s = layerRangeSet(5, 2, 2, COUNT);
        assert.deepEqual(s, new Set([3, 4, 5, 6, 7]));
    });

    it('range down only (lower=1, upper=0)', () => {
        const s = layerRangeSet(4, 1, 0, COUNT);
        assert.deepEqual(s, new Set([3, 4]));
    });

    it('range up only (lower=0, upper=1)', () => {
        const s = layerRangeSet(4, 0, 1, COUNT);
        assert.deepEqual(s, new Set([4, 5]));
    });

    it('clamps at lower bound', () => {
        const s = layerRangeSet(0, 2, 2, COUNT);
        assert.deepEqual(s, new Set([0, 1, 2]));
    });

    it('clamps at upper bound', () => {
        const s = layerRangeSet(9, 2, 2, COUNT);
        assert.deepEqual(s, new Set([7, 8, 9]));
    });

    it('single layer total', () => {
        const s = layerRangeSet(0, 1, 1, 1);
        assert.deepEqual(s, new Set([0]));
    });

    it('range down at first layer returns only first', () => {
        const s = layerRangeSet(0, 1, 0, COUNT);
        assert.deepEqual(s, new Set([0]));
    });

    it('range up at last layer returns only last', () => {
        const s = layerRangeSet(9, 0, 1, COUNT);
        assert.deepEqual(s, new Set([9]));
    });
});

describe('nonSolidPatterns', () => {
    it('drops solid (value 1) entries and keeps the rest', () => {
        const out = nonSolidPatterns(
            { metal1: 1, metal2: 2, metal3: 0, metal4: 4 });
        assert.deepEqual(out, { metal2: 2, metal3: 0, metal4: 4 });
    });

    it('returns an empty object when everything is solid', () => {
        assert.deepEqual(nonSolidPatterns({ a: 1, b: 1 }), {});
    });

    it('tolerates null/undefined input', () => {
        assert.deepEqual(nonSolidPatterns(null), {});
        assert.deepEqual(nonSolidPatterns(undefined), {});
    });
});

// The overlays' `shown_by` / `layers_by`, as the server's anyGroupOn reads
// them.
describe('anyGroupOn', () => {
    const LABELS = [['inst_names'], ['inst_pins', 'inst_pin_names']];

    it('is on when every key of one group is', () => {
        assert.ok(anyGroupOn(LABELS, { inst_names: true }));
        assert.ok(anyGroupOn(LABELS, { inst_pins: true, inst_pin_names: true }));
    });

    it('is off when no group is complete', () => {
        assert.ok(!anyGroupOn(LABELS, { inst_pins: false, inst_pin_names: true }));
        assert.ok(!anyGroupOn(LABELS, {}), 'a missing key is off');
    });

    it('takes an empty group as always on and no groups as never', () => {
        assert.ok(anyGroupOn([[]], {}));
        assert.ok(!anyGroupOn([], { inst_names: true }));
        assert.ok(!anyGroupOn(undefined, {}));
    });
});

// Clicking a layer's name selects it and shows its properties in the
// Inspector, mirroring the Qt GUI's DisplayControls row selection.  The
// invariant that goes with it: a click anywhere in the row that is not on a
// checkbox must never change visibility — only the checkbox column toggles.
describe('layer row selection', () => {
    let app, requests, inspected, focused, techData;

    // Minimal stand-ins: the tree only ever calls addTo/removeLayer and
    // refreshTiles on these.
    class FakeTileLayer {
        constructor(wm, name, opts) {
            this.name = name;
            this.options = opts || {};
        }
        addTo() { return this; }
        refreshTiles() { this.refreshes = (this.refreshes || 0) + 1; }
    }
    class FakeHeatMapLayer {
        constructor() {}
    }

    beforeEach(() => {
        requests = [];
        inspected = [];
        focused = [];
        window.sessionStorage.clear();
        app = {
            displayControlsEl: document.createElement('div'),
            allLayers: [],
            visibleLayers: new Set(),
            visibleLayerNames: new Set(),
            selectableLayers: new Set(),
            layerPatterns: {},
            visibleChiplets: null,
            hasLiberty: false,
            showDbu: false,
            map: { hasLayer: () => false, removeLayer() {} },
            websocketManager: {
                request(msg) {
                    requests.push(msg);
                    return Promise.resolve({ type: 'Layer', name: msg.layer });
                },
            },
            updateInspector: (data) => inspected.push(data),
            focusComponent: (name) => focused.push(name),
            refreshOverlay: () => {},
        };
        techData = {
            layers: ['metal1', 'metal2', 'nimplant'],
            sites: [],
            chiplets: [{ path: 'top', name: 'top', parent: null, depth: 0 }],
            layer_hierarchy: {
                name: 'top',
                type: 'block',
                path: 'top',
                layers: [
                    { name: 'metal1', color: [1, 2, 3] },
                    { name: 'metal2', color: [4, 5, 6] },
                ],
                instances: [{
                    name: 'Implant',
                    type: 'category',
                    layers: [{ name: 'nimplant', color: [7, 8, 9] }],
                    instances: [],
                }],
            },
        };
    });

    function render() {
        populateDisplayControls(app, {}, {}, FakeTileLayer, techData,
                                () => {}, FakeHeatMapLayer);
        return app.displayControlsEl;
    }

    // Layer rows are the leaves carrying a color swatch, which distinguishes
    // them from the VisTree rows rendered into the same panel.
    function layerRow(container, name) {
        const rows = container.querySelectorAll('.vis-leaf-selectable');
        return Array.from(rows).find(
            r => r.querySelector('.vis-name').textContent === name);
    }

    const click = (el) => el.dispatchEvent(
        new dom.window.MouseEvent('click', { bubbles: true, cancelable: true }));

    // Let the request promise's .then chain run.
    const flush = () => new Promise(r => setTimeout(r, 0));

    it('sends select_layer with the layer name and owning chiplet', async () => {
        const container = render();
        const row = layerRow(container, 'metal2');
        assert.ok(row, 'metal2 row should render');
        click(row.querySelector('.vis-name'));
        await flush();

        assert.equal(requests.length, 1);
        assert.equal(requests[0].type, 'select_layer');
        assert.equal(requests[0].layer, 'metal2');
        assert.equal(requests[0].chiplet, 'top');
    });

    // Category folders (Implant/Other/Backside) have no chiplet path of their
    // own; their layers belong to the enclosing chiplet's tech.
    it('layers under a category inherit the parent chiplet path', async () => {
        const container = render();
        click(layerRow(container, 'nimplant').querySelector('.vis-name'));
        await flush();

        assert.equal(requests[0].layer, 'nimplant');
        assert.equal(requests[0].chiplet, 'top');
    });

    it('clicking the name does not toggle visibility', async () => {
        const container = render();
        const row = layerRow(container, 'metal1');
        const cb = row.querySelector('input.vis-cb');
        assert.equal(cb.checked, true);

        click(row.querySelector('.vis-name'));
        await flush();

        assert.equal(cb.checked, true, 'name click must not toggle the box');
        assert.ok(app.visibleLayerNames.has('metal1'));
    });

    // The row used to be a <label> wrapping the visibility checkbox, so a
    // click that missed the 13px box — the swatch, the indent spacer, the
    // row's padding — flipped the layer.
    it('is not a label, so nothing in the row implicitly toggles', () => {
        const container = render();
        assert.equal(layerRow(container, 'metal1').tagName, 'DIV');
    });

    it('clicking the row or the indent spacer does not toggle visibility',
       async () => {
           const container = render();
           const row = layerRow(container, 'metal1');
           const cb = row.querySelector('input.vis-cb');

           click(row);
           click(row.querySelector('.vis-arrow'));
           await flush();

           assert.equal(cb.checked, true);
           assert.ok(app.visibleLayerNames.has('metal1'));
       });

    it('clicking the color swatch selects rather than toggling', async () => {
        const container = render();
        const row = layerRow(container, 'metal1');
        const cb = row.querySelector('input.vis-cb');

        click(row.querySelector('.layer-color'));
        await flush();

        assert.equal(cb.checked, true);
        assert.equal(requests.length, 1);
        assert.equal(requests[0].layer, 'metal1');
    });

    // Overlays as the tech response lists them.
    const OVERLAYS = [
        { name: '_access_points', z_index: 1000,
          shown_by: [['access_points']], layers_by: [[]] },
        { name: '_gcell_grid', z_index: 1002,
          shown_by: [['gcell_grid']], layers_by: [] },
        { name: '_inst_labels', z_index: 999,
          shown_by: [['inst_names'], ['inst_pins', 'inst_pin_names']],
          layers_by: [['inst_pins', 'inst_pin_names']] },
    ];

    it('builds a pane per listed overlay at its pane order', () => {
        techData.overlays = OVERLAYS;
        populateDisplayControls(app, {}, {}, FakeTileLayer, techData,
                                () => {}, FakeHeatMapLayer);
        assert.deepEqual(
            app.overlayLayers.map(({ def, layer }) =>
                [def.name, layer.name, layer.options.zIndex]),
            [['_access_points', '_access_points', 1000],
             ['_gcell_grid', '_gcell_grid', 1002],
             ['_inst_labels', '_inst_labels', 999]]);
    });

    // A layer toggle refreshes the overlays that draw by the visible layers
    // under the current visibility, and only those: always the access points,
    // the names only while pin names are shown, never the gcell grid.
    for (const [pinNames, want] of [
        [false, { _access_points: 1, _gcell_grid: 0, _inst_labels: 0 }],
        [true, { _access_points: 1, _gcell_grid: 0, _inst_labels: 1 }],
    ]) {
        it(`a layer toggle refreshes ${JSON.stringify(want)} `
           + `with pin names ${pinNames ? 'on' : 'off'}`, () => {
            techData.overlays = OVERLAYS;
            populateDisplayControls(
                app,
                { inst_names: true, inst_pins: true, inst_pin_names: pinNames,
                  access_points: true, gcell_grid: true },
                {}, FakeTileLayer, techData, () => {}, FakeHeatMapLayer);
            const overlays = app.overlayLayers.map(({ layer }) => layer);
            app.map.hasLayer = (layer) => overlays.includes(layer);
            const before = new Map(
                overlays.map((layer) => [layer, layer.refreshes || 0]));
            const cb = layerRow(app.displayControlsEl, 'metal1')
                .querySelector('input.vis-cb');
            cb.checked = false;
            cb.dispatchEvent(new dom.window.Event('change'));
            const got = Object.fromEntries(overlays.map((layer) =>
                [layer.name, (layer.refreshes || 0) - before.get(layer)]));
            assert.deepEqual(got, want);
        });
    }

    it('clicking the visibility checkbox still toggles', () => {
        const container = render();
        const cb = layerRow(container, 'metal1').querySelector('input.vis-cb');
        cb.checked = false;
        cb.dispatchEvent(new dom.window.Event('change'));
        assert.equal(app.visibleLayerNames.has('metal1'), false);
        assert.equal(requests.length, 0, 'toggling must not select');
    });

    it('marks the clicked row and moves the mark on the next click',
       async () => {
           const container = render();
           const m1 = layerRow(container, 'metal1');
           const m2 = layerRow(container, 'metal2');

           click(m1.querySelector('.vis-name'));
           await flush();
           assert.ok(m1.classList.contains('vis-row-selected'));

           click(m2.querySelector('.vis-name'));
           await flush();
           assert.equal(m1.classList.contains('vis-row-selected'), false);
           assert.ok(m2.classList.contains('vis-row-selected'));
       });

    it('feeds the response to the inspector and focuses it', async () => {
        const container = render();
        click(layerRow(container, 'metal1').querySelector('.vis-name'));
        await flush();

        assert.equal(inspected.length, 1);
        assert.equal(inspected[0].name, 'metal1');
        assert.deepEqual(focused, ['Inspector']);
    });

    // Saved reports have no backend to answer select_layer, so their rows are
    // not selectable: the name is inert and the checkbox does the toggling,
    // exactly as on a live row.
    it('static mode leaves rows unselectable', () => {
        app.websocketManager.isStaticMode = true;
        const container = render();
        assert.equal(
            container.querySelectorAll('.vis-leaf-selectable').length, 0);
    });

    it('static mode still toggles visibility from the checkbox', () => {
        app.websocketManager.isStaticMode = true;
        const container = render();
        const rows = container.querySelectorAll('.vis-leaf');
        const row = Array.from(rows).find(
            r => r.querySelector('.vis-name')?.textContent === 'metal1');
        assert.ok(row, 'metal1 row should render in static mode');

        const cb = row.querySelector('input.vis-cb');
        cb.checked = false;
        cb.dispatchEvent(new dom.window.Event('change'));
        assert.equal(app.visibleLayerNames.has('metal1'), false);

        // The name is inert without a backend: no request, no toggle.
        click(row.querySelector('.vis-name'));
        assert.equal(requests.length, 0);
        assert.equal(cb.checked, false);
    });

    // The layer row is one of several panels that can own the selection.  When
    // another one takes over — a canvas click, Inspector navigation, the
    // fanout chart — the row would otherwise keep claiming a selection the
    // server no longer holds.
    it('drops the highlight when another panel takes the selection',
       async () => {
           const container = render();
           const row = layerRow(container, 'metal1');

           click(row.querySelector('.vis-name'));
           await flush();
           assert.ok(row.classList.contains('vis-row-selected'));

           beginSelection(app);
           assert.equal(row.classList.contains('vis-row-selected'), false);
       });

    // The server answers on a thread pool, so a layer request issued before a
    // canvas click can still land after it.  Matching only against the row
    // would accept it; the shared token rejects it.
    it('a response superseded by another panel is dropped', async () => {
        const pending = [];
        app.websocketManager.request = (msg) => {
            requests.push(msg);
            return new Promise(resolve => pending.push(
                () => resolve({ type: 'Layer', name: msg.layer })));
        };

        const container = render();
        click(layerRow(container, 'metal1').querySelector('.vis-name'));

        // Another panel selects something while metal1 is still in flight.
        beginSelection(app);
        pending[0]();
        await flush();

        assert.deepEqual(inspected, []);
        assert.deepEqual(focused, []);
    });

    // Clicking through several layers leaves one request in flight per click.
    // They can land in any order, so the response has to be matched against
    // the row that is still selected before it touches the Inspector.
    it('a stale response does not overwrite a newer selection', async () => {
        const pending = [];
        app.websocketManager.request = (msg) => {
            requests.push(msg);
            return new Promise(resolve => pending.push(
                () => resolve({ type: 'Layer', name: msg.layer })));
        };

        const container = render();
        click(layerRow(container, 'metal1').querySelector('.vis-name'));
        click(layerRow(container, 'metal2').querySelector('.vis-name'));
        assert.equal(pending.length, 2);

        // metal2 (the live selection) answers first, metal1 straggles in.
        pending[1]();
        pending[0]();
        await flush();

        assert.equal(inspected.length, 1);
        assert.equal(inspected[0].name, 'metal2');
    });

    it('a failed request drops the selection highlight', async () => {
        app.websocketManager.request = () => Promise.reject(new Error('boom'));
        const container = render();
        const row = layerRow(container, 'metal1');

        const realError = console.error;
        console.error = () => {};
        try {
            click(row.querySelector('.vis-name'));
            await flush();
        } finally {
            console.error = realError;
        }

        assert.equal(row.classList.contains('vis-row-selected'), false);
    });

    // A failure for a row the user already clicked past must not clear the
    // highlight the newer click put somewhere else.
    it('a failure for a superseded row leaves the newer highlight',
       async () => {
           const pending = [];
           app.websocketManager.request = (msg) => {
               requests.push(msg);
               return new Promise((resolve, reject) => pending.push({
                   ok: () => resolve({ type: 'Layer', name: msg.layer }),
                   fail: () => reject(new Error('boom')),
               }));
           };

           const container = render();
           const m1 = layerRow(container, 'metal1');
           const m2 = layerRow(container, 'metal2');
           click(m1.querySelector('.vis-name'));
           click(m2.querySelector('.vis-name'));

           const realError = console.error;
           console.error = () => {};
           try {
               pending[1].ok();
               pending[0].fail();
               await flush();
           } finally {
               console.error = realError;
           }

           assert.ok(m2.classList.contains('vis-row-selected'));
           assert.equal(m1.classList.contains('vis-row-selected'), false);
       });
});

// The color-by-owner overlays (`_modules`, `_clusters`) and the pin-marker layer
// are mounted once and stay mounted: their visibility rides in the tile payload
// and the renderer decides whether to draw.  Mounting/unmounting them instead
// would make the map's layer set a second record of the flag, free to drift.
describe('overlay layer toggles', () => {
    let app, visibility, mapOps, redraws, techData;

    class FakeTileLayer {
        constructor(wm, name, opts) {
            this.name = name;
            this.options = opts || {};
        }
        addTo() { mapOps.push('add:' + this.name); return this; }
        setZIndex(z) { this.options.zIndex = z; return this; }
        refreshTiles() { mapOps.push('refresh:' + this.name); }
    }
    class FakeHeatMapLayer {
        constructor() {}
    }

    beforeEach(() => {
        mapOps = [];
        redraws = 0;
        visibility = {};
        window.sessionStorage.clear();
        app = {
            displayControlsEl: document.createElement('div'),
            allLayers: [],
            visibleLayers: new Set(),
            visibleLayerNames: new Set(),
            selectableLayers: new Set(),
            layerPatterns: {},
            visibleChiplets: null,
            hasLiberty: false,
            showDbu: false,
            map: {
                hasLayer: () => true,
                removeLayer(layer) { mapOps.push('remove:' + layer.name); },
            },
            websocketManager: { request: () => Promise.resolve({}) },
            updateInspector() {},
            focusComponent() {},
            refreshOverlay() {},
        };
        techData = {
            layers: ['metal1'],
            sites: [],
            chiplets: [{ path: 'top', name: 'top', parent: null, depth: 0 }],
            overlays: [
                { name: '_access_points', z_index: 1000,
                  shown_by: [['access_points']], layers_by: [] },
                { name: '_mfg_grid', z_index: 2,
                  shown_by: [['mfg_grid']], layers_by: [] },
                { name: '_gcell_grid', z_index: 1002,
                  shown_by: [['gcell_grid']], layers_by: [] },
                { name: '_inst_labels', z_index: 1003,
                  shown_by: [['inst_names'], ['inst_pins', 'inst_pin_names']],
                  layers_by: [] },
            ],
            layer_hierarchy: {
                name: 'top',
                type: 'block',
                path: 'top',
                layers: [{ name: 'metal1', color: [1, 2, 3] }],
                instances: [],
            },
        };
        populateDisplayControls(app, visibility, {}, FakeTileLayer, techData,
                                () => { redraws++; }, FakeHeatMapLayer);
    });

    // Toggling goes through the checkbox the user actually clicks, found by the
    // name attribute VisTree gives it.
    function toggle(key, groupLabel) {
        const id = groupLabel ? groupLabel + '/' + key : key;
        const cb = app.displayControlsEl.querySelector(
            `input.vis-cb[name="vis:${id}"]`);
        assert.ok(cb, 'checkbox for ' + id);
        cb.checked = !cb.checked;
        cb.dispatchEvent(new dom.window.Event('change', { bubbles: true }));
        return cb;
    }

    it('mounts the overlay layers once, up front', () => {
        assert.ok(mapOps.includes('add:_modules'));
        assert.ok(mapOps.includes('add:_clusters'));
        assert.ok(mapOps.includes('add:_pins'));
        assert.ok(mapOps.includes('add:_instances'));
        // One mount each, not one per toggle.
        assert.equal(mapOps.filter(op => op === 'add:_clusters').length, 1);
    });

    // A switchable pseudo layer needs a gate: without one it would request tiles
    // forever, and gated on a flag that does not exist it would go blank.  The
    // client-mounted ones carry a flag name; those the server lists carry its
    // `shown_by` verbatim.
    it('gates every switchable pseudo layer instead of unmounting it', () => {
        const expected = {
            _pins: 'pins',
            _modules: 'module_view',
            _clusters: 'cluster_view',
        };
        for (const [name, gate] of Object.entries(expected)) {
            const layer = app.allLayers.find(l => l.name === name);
            assert.ok(layer, name + ' is created');
            assert.ok(mapOps.includes('add:' + name), name + ' is mounted');
            assert.equal(layer.options.gate, gate, name + ' gate');
            assert.ok(gate in visibility, gate + ' is a real visibility flag');
        }
        for (const def of techData.overlays) {
            const layer = app.allLayers.find(l => l.name === def.name);
            assert.ok(layer, def.name + ' is created');
            assert.ok(mapOps.includes('add:' + def.name),
                      def.name + ' is mounted');
            assert.deepEqual(layer.options.gate, def.shown_by,
                             def.name + ' gate');
            for (const key of def.shown_by.flat()) {
                assert.ok(key in visibility,
                          key + ' is a real visibility flag');
            }
        }
        // The instance layer has no toggle, so it carries no gate.
        const instances = app.allLayers.find(l => l.name === '_instances');
        assert.equal(instances.options.gate, null);
    });

    // techData.layers is deduplicated by name, but there is one routing pane per
    // (chiplet, layer): counting the overlay's z-index off the list would bury it
    // inside the routing stack on a multi-die design.
    it('stacks the cluster overlay above every routing pane of a multi-die '
       + 'design', () => {
        // Four names shared by two dies: the deduplicated count (4) is well
        // under the pane count (8), which is what the old formula got wrong.
        const names = ['metal1', 'metal2', 'metal3', 'metal4'];
        const dieLayers = names.map((name, i) => ({ name, color: [i, i, i] }));
        const die = (name) => ({
            name, type: 'block', path: 'top/' + name,
            layers: dieLayers, instances: [],
        });
        populateDisplayControls(app, visibility, {}, FakeTileLayer, {
            layers: names,
            sites: [],
            chiplets: [{ path: 'top', name: 'top', parent: null, depth: 0 }],
            layer_hierarchy: {
                name: 'top', type: 'block', path: 'top', layers: [],
                instances: [die('die0'), die('die1')],
            },
        }, () => {}, FakeHeatMapLayer);

        const routing = app.allLayers.filter(l => !l.name.startsWith('_'));
        assert.equal(routing.length, 8);
        const topRouting = Math.max(...routing.map(l => l.options.zIndex));
        assert.ok(app.clustersLayer.options.zIndex > topRouting,
                  `cluster overlay at ${app.clustersLayer.options.zIndex} must `
                  + `sit above the routing panes (top ${topRouting})`);
    });

    it('keeps working over repeated hierarchy-view toggles', () => {
        for (let i = 0; i < 4; i++) {
            mapOps = [];
            const before = visibility.ui_hierarchy_view;
            toggle('ui_hierarchy_view');
            assert.equal(visibility.ui_hierarchy_view, !before,
                         'flag flips on toggle ' + i);
            assert.equal(redraws, i + 1, 'redraw requested on toggle ' + i);
            // The regression: no layer may be mounted or unmounted here.
            assert.deepEqual(
                mapOps.filter(op => op.startsWith('add:')
                                    || op.startsWith('remove:')),
                [], 'toggle must not touch the map layer set');
        }
        assert.equal(visibility.ui_hierarchy_view, false);
    });

    // One checkbox for two overlays, and which one it turns on depends on the
    // Hierarchy tab's source.  This panel derives the flags, tells the tab to
    // load what it is about to paint, and asks it to redo its status line --
    // but must NOT repaint: redrawAllLayers runs right after and covers both
    // overlay layers, and this callback fires for every checkbox in the tree,
    // so repainting here would cancel and re-issue a screen of overlay tiles
    // on each unrelated click.
    it('derives the flags for the tab\'s source without repainting', () => {
        const calls = [];
        app.hierarchyPanel = {
            activeView: () => 'clusters',
            syncOverlay: () => calls.push('syncOverlay'),
            ensureActiveLoaded: () => calls.push('ensureActiveLoaded'),
            refreshActiveStatus: () => calls.push('refreshActiveStatus'),
        };

        toggle('ui_hierarchy_view');
        assert.equal(visibility.cluster_view, true);
        assert.equal(visibility.module_view, false,
                     'the other source must not paint at the same time');
        // Ticking the box is what asks for the tree: without the load the
        // server has no colors and the checkbox would be on over a layout
        // with nothing painted (review of #11122).
        assert.deepEqual(calls, ['ensureActiveLoaded', 'refreshActiveStatus'],
                         'the load and the status line, not a repaint');

        toggle('ui_hierarchy_view');
        assert.equal(visibility.cluster_view, false);
        assert.equal(visibility.module_view, false);
    });

    // A saved layout can come back without the Hierarchy tab; the checkbox
    // still has to reach the flags, or the overlay could never be turned on.
    it('derives the flags itself when there is no panel', () => {
        assert.equal(app.hierarchyPanel, undefined);

        toggle('ui_hierarchy_view');
        assert.equal(visibility.module_view, true,
                     'falls back to the remembered source');
        assert.equal(visibility.cluster_view, false);

        toggle('ui_hierarchy_view');
        assert.equal(visibility.module_view, false);
        assert.equal(visibility.cluster_view, false);
    });
});

describe('routing layer opacity', () => {
    // Layer transparency is baked into the tile pixels: the server paints
    // layer shapes at the palette alpha of 180/255, the same alpha the Qt GUI
    // brush carries (displayControls.cpp).  A pane opacity below 1 would apply
    // that transparency a second time — 0.7 * 180/255 = 0.49 instead of 0.71 —
    // and the browser would render the layout ~30% darker than the Qt GUI.
    // Pinned on both paths because the legacy panes and the merged draw list
    // set the value independently.
    let created, mergedItems, app, techData;

    class RecordingTileLayer {
        constructor(wm, name, opts) {
            created.push({ name, opts: opts || {} });
            this.name = name;
            this.options = opts || {};
        }
        addTo() { return this; }
        refreshTiles() {}
    }
    class RecordingMergedLayer {
        constructor(wm, items, opts) {
            mergedItems.push(...items);
            this.options = opts || {};
        }
        addTo() { return this; }
        refreshTiles() {}
        setItems() {}
    }

    beforeEach(() => {
        created = [];
        mergedItems = [];
        window.sessionStorage.clear();
        app = {
            displayControlsEl: document.createElement('div'),
            allLayers: [],
            visibleLayers: new Set(),
            visibleLayerNames: new Set(),
            selectableLayers: new Set(),
            layerPatterns: {},
            visibleChiplets: null,
            hasLiberty: false,
            showDbu: false,
            map: {
                hasLayer: () => false,
                removeLayer() {},
                getContainer: () => document.createElement('div'),
                on() {},
            },
            websocketManager: { request: () => Promise.resolve({}) },
            updateInspector: () => {},
            focusComponent: () => {},
            refreshOverlay: () => {},
        };
        techData = {
            layers: ['metal1', 'metal2'],
            sites: [],
            chiplets: [{ path: 'top', name: 'top', parent: null, depth: 0 }],
            layer_hierarchy: {
                name: 'top',
                type: 'block',
                path: 'top',
                layers: [
                    { name: 'metal1', color: [1, 2, 3] },
                    { name: 'metal2', color: [4, 5, 6] },
                ],
                instances: [],
            },
        };
    });

    const render = () => populateDisplayControls(
        app, {}, {}, RecordingTileLayer, techData, () => {}, class {});

    it('creates legacy per-layer panes fully opaque', () => {
        render();
        const routing = created.filter(l => l.name.startsWith('metal'));
        assert.ok(routing.length >= 2, 'metal layers should get panes');
        for (const layer of routing) {
            assert.equal(layer.opts.opacity, 1, layer.name);
        }
    });

    it('gives merged draw items an opacity of 1', () => {
        app.mergeTiles = true;
        app.MergedTileLayer = RecordingMergedLayer;
        render();
        const routing = mergedItems.filter(i => i.layer.startsWith('metal'));
        assert.ok(routing.length >= 2, 'metal layers should reach the merge');
        for (const item of routing) {
            assert.equal(item.opacity, 1, item.layer);
        }
    });
});

// ─── Per-renderer display controls ──────────────────────────────────────────
// The rows Qt's DisplayControls builds from Renderer::getDisplayControls().
// Server state, so the panel fetches them and posts changes back.

describe('renderer display controls', () => {
    const wait = () => new Promise((r) => setTimeout(r, 0));

    class FakeTileLayer {
        constructor() {}
        addTo() { return this; }
        redraw() {}
        setZIndex() { return this; }
        setOpacity() { return this; }
        on() { return this; }
        remove() {}
    }
    class FakeHeatMapLayer {
        constructor() {}
    }

    const CONTROLS = [
        { group: 'Detailed Router', name: 'Maze search',
          path: 'Detailed Router/Maze search', visible: true,
          exclusivity: [] },
        { group: 'Detailed Router', name: 'Graph edges',
          path: 'Detailed Router/Graph edges', visible: false,
          exclusivity: [] },
        { group: 'PDN', name: 'Vias', path: 'PDN/Vias', visible: true,
          exclusivity: [] },
        { group: '', name: 'Loose', path: 'Loose', visible: false,
          exclusivity: [] },
    ];

    function makeApp(controls) {
        const requests = [];
        const app = {
            displayControlsEl: document.createElement('div'),
            allLayers: [],
            visibleLayers: new Set(),
            visibleLayerNames: new Set(),
            selectableLayers: new Set(),
            layerPatterns: {},
            visibleChiplets: null,
            hasLiberty: false,
            showDbu: false,
            map: { hasLayer: () => false, removeLayer() {} },
            websocketManager: {
                request(msg) {
                    requests.push(msg);
                    if (msg.type === 'renderer_controls') {
                        return Promise.resolve({ controls });
                    }
                    return Promise.resolve({});
                },
            },
            updateInspector() {},
            focusComponent() {},
            refreshOverlay() {},
        };
        return { app, requests };
    }

    const techData = {
        layers: ['metal1'],
        sites: [],
        chiplets: [{ path: 'top', name: 'top', parent: null, depth: 0 }],
        layer_hierarchy: {
            name: 'top', type: 'block', path: 'top',
            layers: [{ name: 'metal1', color: [1, 2, 3] }],
            instances: [],
        },
    };

    function render(app, visibility) {
        populateDisplayControls(app, visibility, {}, FakeTileLayer, techData,
                                () => {}, FakeHeatMapLayer);
        return app.displayControlsEl.querySelector('.renderer-controls');
    }

    // Groups only carry a name; a leaf carries the control's own name.
    function leafNames(container) {
        return Array.from(container.querySelectorAll('.vis-leaf'))
            .map(r => r.querySelector('.vis-name').textContent);
    }

    it('is not fetched while the Renderers overlay is off', async () => {
        const { app, requests } = makeApp(CONTROLS);
        const el = render(app, { debug_renderers: false });
        await wait();
        assert.equal(
            requests.filter(r => r.type === 'renderer_controls').length, 0,
            'no request for a list that is empty by construction');
        assert.equal(el.children.length, 0);
    });

    it('renders a group per renderer group, merging shared names',
       async () => {
        const { app } = makeApp(CONTROLS);
        const el = render(app, { debug_renderers: true });
        await wait();

        const groupNames = Array.from(el.querySelectorAll('.vis-group-header'))
            .map(h => h.querySelector('.vis-name').textContent);
        assert.deepEqual(groupNames, ['Detailed Router', 'PDN']);
        // Both Detailed Router controls land under the one group.
        const routerGroup = el.querySelectorAll('.vis-group')[0];
        assert.deepEqual(leafNames(routerGroup),
                         ['Maze search', 'Graph edges']);
        // A control with no group name sits at the top level.
        assert.ok(leafNames(el).includes('Loose'));
    });

    // The rows sit in the same panel as the layer rows and the VisTree
    // leaves, which both prepend a hidden 14px triangle to the name column.
    // Without it these names hang left of every other leaf name.
    it('gives its rows the same anatomy as the panel\'s other leaves',
       async () => {
        const { app } = makeApp(CONTROLS);
        const el = render(app, { debug_renderers: true });
        await wait();

        const leaves = [...el.querySelectorAll('.vis-leaf')];
        assert.ok(leaves.length > 0);
        for (const row of leaves) {
            const first = row.firstElementChild;
            assert.equal(first.className, 'vis-arrow',
                         'leaf must start with the name-column spacer');
            assert.equal(first.style.visibility, 'hidden');
        }
    });

    it('reflects each control\'s server-side visibility', async () => {
        const { app } = makeApp(CONTROLS);
        const el = render(app, { debug_renderers: true });
        await wait();

        const byName = {};
        for (const row of el.querySelectorAll('.vis-leaf')) {
            byName[row.querySelector('.vis-name').textContent]
                = row.querySelector('.vis-cb').checked;
        }
        assert.deepEqual(byName, {
            'Maze search': true, 'Graph edges': false,
            'Vias': true, 'Loose': false,
        });
    });

    it('posts set_renderer_control with the path the server gave', async () => {
        const { app, requests } = makeApp(CONTROLS);
        const el = render(app, { debug_renderers: true });
        await wait();

        const row = Array.from(el.querySelectorAll('.vis-leaf')).find(
            r => r.querySelector('.vis-name').textContent === 'Graph edges');
        const cb = row.querySelector('.vis-cb');
        cb.checked = true;
        cb.dispatchEvent(new dom.window.Event('change', { bubbles: true }));
        await wait();

        const set = requests.find(r => r.type === 'set_renderer_control');
        assert.deepEqual(set, { type: 'set_renderer_control',
                                path: 'Detailed Router/Graph edges',
                                value: true });
    });

    // The server broadcasts renderer_controls_changed to every session,
    // including the sender, and main.js re-reads and redraws from that — so
    // the click itself must not also re-read, or every toggle costs three
    // round trips and two full-layer redraws.
    it('does not re-read locally after a change', async () => {
        const { app, requests } = makeApp(CONTROLS);
        const el = render(app, { debug_renderers: true });
        await wait();
        const before = requests.filter(
            r => r.type === 'renderer_controls').length;

        const cb = el.querySelector('.vis-leaf .vis-cb');
        cb.dispatchEvent(new dom.window.Event('change', { bubbles: true }));
        await wait();
        await wait();

        assert.equal(
            requests.filter(r => r.type === 'renderer_controls').length,
            before, 'the push is the single trigger for the re-read');
        assert.equal(
            requests.filter(r => r.type === 'set_renderer_control').length, 1);
    });

    // Qt's parent row drives its children; ticking it must move the ones that
    // are off, and only those.
    it('the group checkbox applies to every child that differs', async () => {
        const { app, requests } = makeApp(CONTROLS);
        const el = render(app, { debug_renderers: true });
        await wait();

        const routerHeader = el.querySelector('.vis-group-header');
        const groupCb = routerHeader.querySelector('.vis-cb');
        assert.equal(groupCb.checked, false, 'mixed children');
        assert.equal(groupCb.indeterminate, true);

        groupCb.checked = true;
        groupCb.dispatchEvent(new dom.window.Event('change',
                                                   { bubbles: true }));
        await wait();

        const sets = requests.filter(r => r.type === 'set_renderer_control');
        assert.deepEqual(sets, [{ type: 'set_renderer_control',
                                  path: 'Detailed Router/Graph edges',
                                  value: true }]);
        // And no local re-read: the broadcast drives it.
        assert.equal(
            requests.filter(r => r.type === 'renderer_controls').length, 1,
            'only the initial fetch');
    });

    // refreshRendererControls owns the "overlay is on" rule, so switching it
    // off clears the rows instead of leaving a stale list behind.
    it('clears itself when the Renderers overlay goes off', async () => {
        const { app } = makeApp(CONTROLS);
        const visibility = { debug_renderers: true };
        const el = render(app, visibility);
        await wait();
        assert.ok(el.querySelectorAll('.vis-leaf').length > 0);

        visibility.debug_renderers = false;
        await app.refreshRendererControls();
        assert.equal(el.children.length, 0);
    });

    it('renders nothing when no renderer is registered', async () => {
        const { app } = makeApp([]);
        const el = render(app, { debug_renderers: true });
        await wait();
        assert.equal(el.children.length, 0);
    });

    // The server leaves the HeatMapRenderer controls out of the list, so the
    // panel has exactly one "Heat Maps" group — the settings one below.
    it('shows no Heat Maps group of its own', async () => {
        const { app } = makeApp([
            { group: 'Heat Maps', name: 'Pin Density',
              path: 'Heat Maps/Pin Density', visible: false, exclusivity: [''] },
        ]);
        const el = render(app, { debug_renderers: true });
        await wait();
        // Nothing is filtered client-side; this documents that a payload
        // carrying one would still render, so the filtering has to stay on the
        // server where every client sees the same list.
        assert.equal(el.querySelectorAll('.vis-group').length, 1);

        // What the server actually sends: no heat-map rows at all.
        const { app: app2 } = makeApp(
            CONTROLS.filter(c => c.group !== 'Heat Maps'));
        const el2 = render(app2, { debug_renderers: true });
        await wait();
        const groups = Array.from(el2.querySelectorAll('.vis-group-header'))
            .map(h => h.querySelector('.vis-name').textContent);
        assert.equal(groups.includes('Heat Maps'), false);
    });

    // The panel ends with the Background row, so every group — the heat map
    // settings included — sits above it.
    it('puts the heat map settings above the Background row', async () => {
        const { app } = makeApp([]);
        populateDisplayControls(app, { debug_renderers: true }, {},
                               FakeTileLayer, techData, () => {},
                               FakeHeatMapLayer);
        await wait();

        const children = Array.from(app.displayControlsEl.children);
        const heatIdx = children.findIndex(
            c => c.classList.contains('heatmap-controls'));
        const bgIdx = children.findIndex(
            c => c.classList.contains('bg-color-row'));
        assert.ok(heatIdx >= 0, 'heat map group present');
        assert.ok(bgIdx >= 0, 'background row present');
        assert.ok(heatIdx < bgIdx,
                  'heat maps must come before the Background footer');
        assert.equal(bgIdx, children.length - 1,
                     'Background closes the panel');
    });

    const HEATMAPS = {
        active: 'RUDY',
        heatmaps: [
            { name: 'Pin', title: 'Pin Density' },
            {
                name: 'RUDY', title: 'Estimated Congestion (RUDY)',
                display_min: 0, display_max: 100, display_range_increment: 1,
                draw_below_min: true, draw_above_max: true,
                log_scale: false, reverse_log: false,
                can_adjust_grid: true, grid_x: 10, grid_y: 10, alpha: 150,
                show_legend: false, supports_numbers: true,
                show_numbers: false,
                options: [
                    { type: 'bool', name: 'Flag', label: 'Flag', value: true },
                    { type: 'choice', name: 'Mode', label: 'Mode',
                      value: 'a', choices: ['a', 'b'] },
                ],
                selection_filter_label: 'Only consider nets in selection',
                use_selected_only: false,
            },
        ],
    };

    function renderHeatMaps() {
        const { app, requests } = makeApp([]);
        render(app, {});
        app.renderHeatMapControls(HEATMAPS);
        return { app, requests };
    }

    // Heat maps are rows like every other one in the panel: the name on the
    // left and the checkbox in the Visible column, not a radio on the left.
    it('lays the heat maps out as leaf rows', () => {
        const { app } = renderHeatMaps();
        const rows = [...app.displayControlsEl.querySelectorAll(
            '.heatmap-list > .vis-leaf')];
        assert.deepEqual(
            rows.map(r => r.querySelector('.vis-name').textContent),
            ['Pin Density', 'Estimated Congestion (RUDY)']);
        for (const row of rows) {
            const [arrow, name, cb, sel] = row.children;
            assert.equal(row.children.length, 4);
            assert.ok(arrow.classList.contains('vis-arrow'));
            assert.ok(name.classList.contains('vis-name'));
            assert.equal(cb.type, 'checkbox');
            assert.ok(cb.classList.contains('vis-cb'));
            assert.ok(sel.classList.contains('vis-sel-cb'));
        }
        assert.deepEqual(rows.map(r => r.querySelector('.vis-cb').checked),
                         [false, true]);
        assert.equal(
            app.displayControlsEl.querySelector('input[type="radio"]'), null,
            'no radios, and so no "Off" row');
    });

    // Exclusive, as in Qt: ticking one activates it, unticking the active
    // one turns heat maps off.
    it('activates a ticked heat map and clears an unticked one', () => {
        const { app, requests } = renderHeatMaps();
        const [pin, rudy] = app.displayControlsEl.querySelectorAll(
            '.heatmap-list .vis-cb');
        pin.checked = true;
        pin.dispatchEvent(new dom.window.Event('change'));
        rudy.checked = false;
        rudy.dispatchEvent(new dom.window.Event('change'));
        assert.deepEqual(
            requests.filter(m => m.type === 'set_active_heatmap'),
            [{ type: 'set_active_heatmap', name: 'Pin' },
             { type: 'set_active_heatmap', name: '' }]);
    });

    it('unticks the others at once and goes back on a failed request',
       async () => {
        const { app } = renderHeatMaps();
        app.heatMapData = HEATMAPS;
        let fail;
        app.websocketManager.request =
            () => new Promise((_, reject) => { fail = reject; });
        const ticked = () => [...app.displayControlsEl.querySelectorAll(
            '.heatmap-list .vis-cb')].map(cb => cb.checked);

        const [pin] = app.displayControlsEl.querySelectorAll(
            '.heatmap-list .vis-cb');
        pin.checked = true;
        pin.dispatchEvent(new dom.window.Event('change'));
        assert.deepEqual(ticked(), [true, false], 'while the request is out');

        const consoleError = console.error;
        console.error = () => {};
        try {
            fail(new Error('busy'));
            await waitForMicrotasks();
        } finally {
            console.error = consoleError;
        }
        assert.deepEqual(ticked(), [false, true], 'the server\'s state');
    });

    // Every setting reads the same way: label on the left, control on the
    // right, a checkbox in the Visible column.
    it('puts each setting\'s label before its control', () => {
        const { app } = renderHeatMaps();
        const rows = [...app.displayControlsEl.querySelectorAll(
            '.heatmap-setting')];
        assert.ok(rows.length > 0);
        for (const row of rows) {
            const [label, control, sel] = row.children;
            assert.ok(label.classList.contains('heatmap-setting-label'),
                      row.textContent);
            assert.ok(['INPUT', 'SELECT'].includes(control.tagName),
                      row.textContent);
            assert.ok(sel.classList.contains('vis-sel-cb'), row.textContent);
            if (control.type === 'checkbox') {
                assert.ok(control.classList.contains('vis-cb'),
                          row.textContent);
            }
        }
        assert.ok(rows.some(r => r.firstChild.textContent
                                 === 'Only consider nets in selection'));
    });
});

// Issue #11329: a chiplet can sit face-down in the stack (3DBlox "MZ").  Its
// layers then reach the viewer in reverse — the backside on top, M1 above
// Mtop — so the draw order of everything under that chiplet has to turn over
// with it.  The backend marks such a node `flipped` in layer_hierarchy.
describe('flipped chiplet layer order', () => {
    let app;

    class FakeTileLayer {
        constructor(wm, name, opts) {
            this.name = name;
            this.options = opts || {};
        }
        addTo() { return this; }
        refreshTiles() {}
    }
    class FakeHeatMapLayer {
        constructor() {}
    }

    beforeEach(() => {
        window.sessionStorage.clear();
        app = {
            displayControlsEl: document.createElement('div'),
            allLayers: [],
            visibleLayers: new Set(),
            visibleLayerNames: new Set(),
            selectableLayers: new Set(),
            layerPatterns: {},
            visibleChiplets: null,
            hasLiberty: false,
            showDbu: false,
            map: { hasLayer: () => false, removeLayer() {} },
            websocketManager: { request: () => Promise.resolve({}) },
            updateInspector() {},
            focusComponent() {},
            refreshOverlay() {},
        };
    });

    // One die holding two routing layers plus a Backside folder, as the
    // backend emits it.  `flipped` is what the test varies.
    function techDataWith(flipped) {
        return {
            layers: ['metal1', 'metal2', 'bs1'],
            sites: [],
            chiplets: [
                { path: 'top', name: 'top', parent: null, depth: 0 },
                { path: 'top/die0', name: 'die0', parent: 'top', depth: 1 },
            ],
            layer_hierarchy: {
                name: 'top', type: 'block', path: 'top', flipped: false,
                layers: [],
                instances: [{
                    name: 'die0', type: 'instance', path: 'top/die0',
                    flipped,
                    layers: [
                        { name: 'metal1', color: [1, 2, 3] },
                        { name: 'metal2', color: [4, 5, 6] },
                    ],
                    instances: [{
                        name: 'Backside', type: 'category', flipped,
                        layers: [{ name: 'bs1', color: [7, 8, 9] }],
                        instances: [],
                    }],
                }],
            },
        };
    }

    // The draw order: app.allLayers in the order the panes were created, which
    // is also the order their z-indices ascend.
    function drawOrder(flipped) {
        populateDisplayControls(app, {}, {}, FakeTileLayer,
                                techDataWith(flipped), () => {},
                                FakeHeatMapLayer);
        return app.allLayers
            .filter(l => ['metal1', 'metal2', 'bs1'].includes(l.name))
            .map(l => l.name);
    }

    it('paints an upright chiplet backside-first, then M1 up to Mtop', () => {
        assert.deepEqual(drawOrder(false), ['bs1', 'metal1', 'metal2']);
    });

    it('reverses the whole stack of a face-down chiplet', () => {
        // Mtop first (it is now furthest from the viewer) and the backside
        // last, which puts it on top where a flipped die actually shows it.
        assert.deepEqual(drawOrder(true), ['metal2', 'metal1', 'bs1']);
    });

    it('keeps z-indices ascending in draw order either way', () => {
        for (const flipped of [false, true]) {
            app.allLayers = [];
            populateDisplayControls(app, {}, {}, FakeTileLayer,
                                    techDataWith(flipped), () => {},
                                    FakeHeatMapLayer);
            const z = app.allLayers
                .filter(l => ['metal1', 'metal2', 'bs1'].includes(l.name))
                .map(l => l.options.zIndex);
            assert.deepEqual(z, [...z].sort((a, b) => a - b),
                             `z-indices out of order (flipped=${flipped})`);
            assert.equal(new Set(z).size, z.length,
                         `duplicate z-index (flipped=${flipped})`);
        }
    });

    // A flipped HIER wrapper holding two dies. The backend already emits
    // child chiplets ordered by WORLD z — collectChiplets sorts on global_z,
    // which has the mirror applied — so the wrapper's own flip must not
    // reorder them again. Reversing here too would paint the lower die on
    // top of the upper one.
    it('does not reorder child chiplets of a flipped wrapper', () => {
        const techData = {
            layers: ['m'],
            sites: [],
            chiplets: [
                { path: 'top', name: 'top', parent: null, depth: 0 },
                { path: 'top/w', name: 'w', parent: 'top', depth: 1 },
            ],
            layer_hierarchy: {
                name: 'top', type: 'block', path: 'top', flipped: false,
                layers: [],
                instances: [{
                    // The wrapper is face-down and owns no layers of its own.
                    name: 'w', type: 'instance', path: 'top/w', flipped: true,
                    layers: [],
                    instances: [
                        // Emitted lower-world-z first, as the backend sorts.
                        { name: 'lower', type: 'instance', path: 'top/w/lower',
                          flipped: true,
                          layers: [{ name: 'lo', color: [1, 2, 3] }],
                          instances: [] },
                        { name: 'upper', type: 'instance', path: 'top/w/upper',
                          flipped: true,
                          layers: [{ name: 'up', color: [4, 5, 6] }],
                          instances: [] },
                    ],
                }],
            },
        };
        populateDisplayControls(app, {}, {}, FakeTileLayer, techData,
                                () => {}, FakeHeatMapLayer);
        const order = app.allLayers
            .filter(l => ['lo', 'up'].includes(l.name))
            .sort((a, b) => a.options.zIndex - b.options.zIndex)
            .map(l => l.name);
        assert.deepEqual(order, ['lo', 'up'],
                         'the lower die must still be painted first');
    });

    // The palette slot is a fallback color index. It follows the tech's own
    // layer order, so turning a die over must not recolor it.
    it('does not recolor a chiplet when its draw order reverses', () => {
        const colorIndexByName = (flipped) => {
            app.allLayers = [];
            app.displayControlsEl = document.createElement('div');
            populateDisplayControls(app, {}, {}, FakeTileLayer,
                                    techDataWith(flipped), () => {},
                                    FakeHeatMapLayer);
            const out = {};
            for (const row of
                     app.displayControlsEl.querySelectorAll('.vis-leaf')) {
                const name = row.querySelector('.vis-name');
                const swatch = row.querySelector('.layer-color');
                if (name && swatch) {
                    out[name.textContent] = swatch.style.backgroundColor;
                }
            }
            return out;
        };
        assert.deepEqual(colorIndexByName(true), colorIndexByName(false));
    });
});

describe('chipletLayerExceptions', () => {
    it('lists only rows off on one die while another die shows the name',
       () => {
           const rows = [
               { path: 'top/die0', name: 'metal1', on: false },
               { path: 'top/die1', name: 'metal1', on: true },
               { path: 'top/die0', name: 'metal2', on: true },
               // No die: an older backend's row.
               { path: undefined, name: 'metal2', on: false },
               // No die shows metal3, so the name union already hides it.
               { path: 'top/die0', name: 'metal3', on: false },
               { path: 'top/die1', name: 'metal3', on: false },
           ];
           assert.deepEqual(
               chipletLayerExceptions(rows, new Set(['metal1', 'metal2'])),
               { 'top/die0': ['metal1'] });
       });
});

// Issue #11886: two dies on one tech list the same layer names.  Each die's row
// has to draw, hide, stack, pick and take a fill pattern on its own.
describe('dies sharing a layer name', () => {
    let app, created, mergedItems;

    class FakeTileLayer {
        constructor(wm, name, opts) {
            this.name = name;
            this.options = opts || {};
            created.push(this);
        }
        addTo() {
            this.onMap = true;
            return this;
        }
        refreshTiles() { this.refreshes = (this.refreshes || 0) + 1; }
    }
    class RecordingMergedLayer {
        constructor(wm, items, opts) {
            mergedItems.push(...items);
            this.options = opts || {};
        }
        addTo() { return this; }
        refreshTiles() {}
        setItems() {}
    }
    class FakeHeatMapLayer {
        constructor() {}
    }

    beforeEach(() => {
        created = [];
        mergedItems = [];
        window.sessionStorage.clear();
        app = {
            displayControlsEl: document.createElement('div'),
            allLayers: [],
            visibleLayers: new Set(),
            visibleLayerNames: new Set(),
            selectableLayers: new Set(),
            layerPatterns: {},
            visibleChiplets: null,
            hasLiberty: false,
            showDbu: false,
            map: {
                hasLayer: () => false,
                removeLayer(layer) { layer.onMap = false; },
                getContainer: () => document.createElement('div'),
                on() {},
            },
            websocketManager: { request: () => Promise.resolve({}) },
            updateInspector() {},
            focusComponent() {},
            refreshOverlay() {},
            syncDisplayState() {},
        };
    });

    // die0 upright and die1 face-down, both with metal1 and metal2.  With
    // `backside`, die0 also holds a Backside folder, painted first.
    function techData({ backside = false } = {}) {
        const die = (name, flipped, instances = []) => ({
            name, type: 'instance', path: `top/${name}`, flipped,
            layers: [
                { name: 'metal1', color: [1, 2, 3] },
                { name: 'metal2', color: [4, 5, 6] },
            ],
            instances,
        });
        const folder = {
            name: 'Backside', type: 'category', flipped: false,
            layers: [{ name: 'bs1', color: [7, 8, 9] }],
            instances: [],
        };
        return {
            layers: ['metal1', 'metal2', ...(backside ? ['bs1'] : [])],
            sites: [],
            chiplets: [
                { path: 'top', name: 'top', parent: null, depth: 0 },
                { path: 'top/die0', name: 'die0', parent: 'top', depth: 1 },
                { path: 'top/die1', name: 'die1', parent: 'top', depth: 1 },
            ],
            layer_hierarchy: {
                name: 'top', type: 'block', path: 'top', flipped: false,
                layers: [],
                instances: [die('die0', false, backside ? [folder] : []),
                            die('die1', true)],
            },
        };
    }

    const render = (visibility = {}, opts = {}) => populateDisplayControls(
        app, visibility, {}, FakeTileLayer, techData(opts), () => {},
        FakeHeatMapLayer);
    const rowId = (die, name) => `layers_parent/${die}/${name}`;
    // Pseudo-layer panes have no row.
    const pane = (die, name) => created.find(
        l => l.options.row && l.options.row.rowId === rowId(die, name));
    const rowEl = (die, name) =>
        app.layerModel.get(rowId(die, name)).cb.parentElement;

    // Opens a row's context menu and clicks the item ending in `label`.
    function clickMenu(die, name, label) {
        rowEl(die, name).dispatchEvent(new dom.window.MouseEvent(
            'contextmenu', { bubbles: true, cancelable: true }));
        const menus = document.querySelectorAll('.context-menu');
        Array.from(
            menus[menus.length - 1].querySelectorAll('.context-menu-item'))
            .find(el => el.textContent.endsWith(label))
            .click();
    }

    it('binds each pane to its own die, in that die\'s order', () => {
        render();
        const panes = created.filter(l => l.name.startsWith('metal'));
        assert.deepEqual(
            panes.map(l => [l.options.row.chiplet, l.name]),
            [['top/die0', 'metal1'], ['top/die0', 'metal2'],
             ['top/die1', 'metal2'], ['top/die1', 'metal1']]);
        const z = panes.map(l => l.options.zIndex);
        assert.deepEqual(z, [...z].sort((a, b) => a - b));
    });

    it('binds each merged draw item to its own die', () => {
        app.mergeTiles = true;
        app.MergedTileLayer = RecordingMergedLayer;
        render();
        assert.deepEqual(
            mergedItems.map(i => [i.chiplet, i.layer, i.rowId]),
            [['top/die0', 'metal1', rowId('die0', 'metal1')],
             ['top/die0', 'metal2', rowId('die0', 'metal2')],
             ['top/die1', 'metal2', rowId('die1', 'metal2')],
             ['top/die1', 'metal1', rowId('die1', 'metal1')]]);
    });

    it('hides one die\'s row and keeps the other die\'s', () => {
        render();
        app.layerModel.check(rowId('die0', 'metal1'), false);
        assert.equal(pane('die0', 'metal1').onMap, false);
        assert.equal(pane('die1', 'metal1').onMap, true);
        assert.ok(app.visibleLayerNames.has('metal1'),
                  'the name union still holds metal1 for die1');
        assert.deepEqual(app.chipletHiddenLayers, { 'top/die0': ['metal1'] });

        app.layerModel.check(rowId('die1', 'metal1'), false);
        assert.ok(!app.visibleLayerNames.has('metal1'));
        assert.deepEqual(app.chipletHiddenLayers, {},
                         'a name no die shows needs no exception');
    });

    it('restores a die\'s hidden row from the session', () => {
        window.sessionStorage.setItem(
            'or_hidden_layers', JSON.stringify([rowId('die0', 'metal1')]));
        render();
        assert.deepEqual(app.chipletHiddenLayers, { 'top/die0': ['metal1'] });
    });

    it('makes a row unselectable on its own die only', () => {
        render();
        const sel = rowEl('die0', 'metal1').querySelector('.vis-sel-cb');
        sel.checked = false;
        sel.dispatchEvent(new dom.window.Event('change'));
        assert.ok(app.selectableLayers.has('metal1'));
        assert.deepEqual(app.chipletNonselectableLayers,
                         { 'top/die0': ['metal1'] });
        assert.deepEqual(
            JSON.parse(window.sessionStorage.getItem('or_nonselectable_layers')),
            [rowId('die0', 'metal1')]);
    });

    it('reads unselectable layers saved by name as every row of it', () => {
        window.sessionStorage.setItem('or_nonselectable_layers', '["metal1"]');
        render();
        assert.ok(!app.selectableLayers.has('metal1'));
        for (const die of ['die0', 'die1']) {
            assert.equal(
                rowEl(die, 'metal1').querySelector('.vis-sel-cb').checked,
                false, die);
        }
    });

    it('sets a fill pattern on one die\'s row only', () => {
        render();
        clickMenu('die0', 'metal1', 'Fill: Diagonal');
        assert.deepEqual(app.layerPatterns, { [rowId('die0', 'metal1')]: 2 });
        assert.equal(pane('die0', 'metal1').refreshes, 1);
        assert.equal(pane('die1', 'metal1').refreshes, undefined);
    });

    it('moves fill patterns saved by name onto every row of it', () => {
        window.sessionStorage.setItem('or_layer_patterns', '{"metal1":2}');
        render();
        const want = {
            [rowId('die0', 'metal1')]: 2,
            [rowId('die1', 'metal1')]: 2,
        };
        assert.deepEqual(app.layerPatterns, want);
        assert.deepEqual(
            JSON.parse(window.sessionStorage.getItem('or_layer_patterns')),
            want);
    });

    // Renderers know nothing of dies, so their per-layer pass rides on one
    // row per name, the first shown in paint order.
    it('hosts the renderers\' layer pass on one row per name', () => {
        render({ debug_renderers: true });
        const host = (die, name) => pane(die, name).options.row.rendererHost;
        assert.equal(host('die0', 'metal1'), true);
        assert.equal(host('die1', 'metal1'), false);

        app.layerModel.check(rowId('die0', 'metal1'), false);
        assert.equal(host('die1', 'metal1'), true,
                     'hiding the host must hand the pass on, not drop it');
        assert.equal(pane('die1', 'metal1').refreshes, 1,
                     'the new host repaints with the pass');

        app.layerModel.check(rowId('die0', 'metal1'), true);
        assert.equal(host('die0', 'metal1'), true);
        assert.equal(host('die1', 'metal1'), false);
        assert.equal(pane('die1', 'metal1').refreshes, 2,
                     'the old host repaints without it');
    });

    // The layer menu picks neighbours in the tech, within the clicked row's die
    // or category folder, as Qt's getLowerLayer/getUpperLayer do: a flip
    // changes the paint order, not which layer is below.  Paint order with the
    // Backside folder: die0 bs1, metal1, metal2, then die1 metal2, metal1.
    const ROWS = ['die0/Backside/bs1', 'die0/metal1', 'die0/metal2',
                  'die1/metal2', 'die1/metal1'];

    function pick(die, name, label) {
        clickMenu(die, name, label);
        return ROWS.filter(
            r => app.layerModel.get(`layers_parent/${r}`).checked);
    }

    it('"Show only this layer" shows the row clicked', () => {
        render({}, { backside: true });
        assert.deepEqual(pick('die0', 'metal1', 'Show only this layer'),
                         ['die0/metal1']);
        assert.deepEqual(pick('die1', 'metal1', 'Show only this layer'),
                         ['die1/metal1']);
    });

    it('ranges follow the tech within the die', () => {
        render({}, { backside: true });
        assert.deepEqual(pick('die0', 'metal2', 'Show layer range ↕'),
                         ['die0/metal1', 'die0/metal2']);
        // die1 is flipped: metal1 is still the layer below metal2.
        assert.deepEqual(pick('die1', 'metal2', 'Show layer range ↓'),
                         ['die1/metal2', 'die1/metal1']);
        // The Backside folder is not metal1's neighbour.
        assert.deepEqual(pick('die0', 'metal1', 'Show layer range ↑'),
                         ['die0/metal1', 'die0/metal2']);
    });
});

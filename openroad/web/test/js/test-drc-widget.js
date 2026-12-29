// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

import { waitForMicrotasks } from './setup-dom.js';
import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import { DrcWidget } from '../../out/drc-widget.js';

// Mock app with a fake WebSocket manager.
function createMockApp(responses = {}) {
    return {
        websocketManager: {
            readyPromise: Promise.resolve(),
            request(msg) {
                const type = msg.type;
                if (responses[type]) {
                    return Promise.resolve(responses[type](msg));
                }
                return Promise.resolve({});
            },
        },
        designScale: 1,
        designMaxDXDY: 100000,
        designOriginX: 0,
        designOriginY: 0,
        getDbuPerMicron() { return 1000; },
        map: {
            fitBounds() {},
            getContainer() { return document.createElement('div'); },
        },
        focusComponent() {},
    };
}

// A mock app that also records every request it answers.
function createRecordingApp(responses = {}) {
    const app = createMockApp(responses);
    const answer = app.websocketManager.request;
    const requests = [];
    app.websocketManager.request = (msg) => {
        requests.push(msg);
        return answer(msg);
    };
    return { app, requests };
}

function drcMarker(id, bbox, visible = false) {
    return { id, index: 1, name: 'Short', visited: false, visible,
             waived: false, bbox };
}

// Marker ids restart in each category, so the markers of "A" and "B" share
// id 1.
function sameIdTree(visibleA = false, visibleB = false) {
    return {
        name: 'DRC',
        total_count: 2,
        subcategories: [
            { name: 'A', count: 1,
              markers: [drcMarker(1, [0, 0, 100, 100], visibleA)] },
            { name: 'B', count: 1,
              markers: [drcMarker(1, [1000, 0, 1100, 100], visibleB)] },
        ],
    };
}

function markerRequests(requests) {
    return requests.filter(r => r.type === 'drc_markers')
        .map(r => [r.category, !!r.reset_visibility]);
}

// Holds every drc_markers answer in `pending` until the test settles it.
function createDeferredApp(categories) {
    const pending = [];
    const recording = createRecordingApp({
        drc_categories: () => ({ categories }),
        drc_markers: () =>
            new Promise((resolve, reject) => pending.push({ resolve, reject })),
    });
    return { ...recording, pending };
}

function oneSubcategoryTree(name) {
    return {
        name, total_count: 1,
        subcategories: [{ name: `${name}-sub`, count: 1,
                          markers: [drcMarker(1, [0, 0, 100, 100])] }],
    };
}

function choose(widget, value) {
    const select = widget.element.querySelector('.drc-category-select');
    select.value = value;
    select.dispatchEvent(new window.Event('change'));
}

describe('DrcWidget', () => {
    describe('construction', () => {
        it('creates the expected DOM structure', () => {
            const app = createMockApp({
                drc_categories: () => ({ categories: [] }),
            });
            const widget = new DrcWidget(app, () => {});

            assert.ok(widget.element);
            assert.ok(widget.element.classList.contains('drc-widget'));

            // Should have toolbar with select and buttons
            const toolbar = widget.element.querySelector('.drc-toolbar');
            assert.ok(toolbar, 'toolbar exists');

            const select = toolbar.querySelector('.drc-category-select');
            assert.ok(select, 'category select exists');

            const buttons = toolbar.querySelectorAll('.or-btn');
            assert.ok(buttons.length >= 1, 'load button exists');

            // Should have info bar
            const infoBar = widget.element.querySelector('.drc-info-bar');
            assert.ok(infoBar, 'info bar exists');

            // Should have tree container
            const tree = widget.element.querySelector('.drc-tree-container');
            assert.ok(tree, 'tree container exists');
        });
    });

    describe('category loading', () => {
        it('populates the category dropdown from server response', async () => {
            const app = createMockApp({
                drc_categories: () => ({
                    categories: [
                        { name: 'DRC', count: 5 },
                        { name: 'LVS', count: 2 },
                    ],
                }),
            });
            const widget = new DrcWidget(app, () => {});

            // Wait for async load
            await new Promise(r => setTimeout(r, 50));

            const select = widget.element.querySelector('.drc-category-select');
            const options = select.querySelectorAll('option');
            // Should have (none) + DRC + LVS = 3 options
            assert.equal(options.length, 3);
            assert.equal(options[0].value, '');
            assert.equal(options[1].value, 'DRC');
            assert.equal(options[2].value, 'LVS');
        });
    });

    describe('marker tree rendering', () => {
        it('renders subcategories and markers', async () => {
            let markerRequest = null;
            const app = createMockApp({
                drc_categories: () => ({
                    categories: [{ name: 'DRC', count: 2 }],
                }),
                drc_markers: (msg) => {
                    markerRequest = msg;
                    return {
                        name: 'DRC',
                        total_count: 2,
                        subcategories: [{
                            name: 'MinSpacing',
                            count: 2,
                            markers: [
                                { id: 1, index: 1, name: 'MinSpacing violation',
                                  visited: false, visible: true, waived: false,
                                  bbox: [0, 0, 100, 100], layer: 'metal1' },
                                { id: 2, index: 2, name: 'MinSpacing violation',
                                  visited: true, visible: true, waived: false,
                                  bbox: [200, 0, 300, 100], layer: 'metal2' },
                            ],
                        }],
                    };
                },
            });
            const widget = new DrcWidget(app, () => {});

            // Wait for categories to load
            await new Promise(r => setTimeout(r, 50));

            // Manually trigger category selection
            widget.selectCategory('DRC');

            // Wait for markers to load
            await new Promise(r => setTimeout(r, 50));

            assert.ok(markerRequest, 'marker request was made');
            assert.equal(markerRequest.category, 'DRC');

            // Check tree structure
            const tree = widget.element.querySelector('.drc-tree');
            assert.ok(tree, 'tree rendered');

            const categoryHeaders = tree.querySelectorAll('.drc-category-label');
            assert.ok(categoryHeaders.length >= 1);
            assert.equal(categoryHeaders[0].textContent, 'MinSpacing');

            // Info bar should show count
            const infoBar = widget.element.querySelector('.drc-info-bar');
            assert.ok(infoBar.textContent.includes('2'));
        });

        it('renders markers directly on the selected category', async () => {
            const app = createMockApp({
                drc_categories: () => ({
                    categories: [{ name: 'DRC', count: 1 }],
                }),
                drc_markers: () => ({
                    name: 'DRC',
                    total_count: 1,
                    markers: [
                        { id: 1, index: 1, name: 'Top-level violation',
                          visited: false, visible: true, waived: false,
                          bbox: [0, 0, 100, 100], layer: 'metal1' },
                    ],
                }),
            });
            const widget = new DrcWidget(app, () => {});
            await new Promise(r => setTimeout(r, 50));
            widget.selectCategory('DRC');
            await new Promise(r => setTimeout(r, 50));

            const labels = widget.element.querySelectorAll('.drc-category-label');
            assert.equal(labels[0].textContent, 'DRC');
            labels[0].closest('.drc-tree-header').click();

            const markerRows = widget.element.querySelectorAll('.drc-marker-row');
            assert.equal(markerRows.length, 1);
            assert.equal(
                markerRows[0].querySelector('.drc-marker-name').textContent,
                'Top-level violation');
        });

        it('marks unvisited markers as bold', async () => {
            const app = createMockApp({
                drc_categories: () => ({
                    categories: [{ name: 'DRC', count: 1 }],
                }),
                drc_markers: () => ({
                    name: 'DRC',
                    total_count: 1,
                    subcategories: [{
                        name: 'Short',
                        count: 1,
                        markers: [
                            { id: 1, index: 1, name: 'Short violation',
                              visited: false, visible: true, waived: false,
                              bbox: [0, 0, 100, 100] },
                        ],
                    }],
                }),
            });
            const widget = new DrcWidget(app, () => {});
            await new Promise(r => setTimeout(r, 50));
            widget.selectCategory('DRC');
            await new Promise(r => setTimeout(r, 50));

            // Expand the category node to see markers
            const headers = widget.element.querySelectorAll('.drc-tree-header');
            if (headers.length > 0) {
                headers[0].click();
            }

            const markerRows = widget.element.querySelectorAll('.drc-marker-row');
            assert.ok(markerRows.length >= 1, 'at least one marker row');
            assert.ok(markerRows[0].classList.contains('drc-unvisited'),
                'unvisited marker has bold class');
        });
    });

    describe('category visibility', () => {
        // check_power_grid builds PSM/<net>/<check>, so "Unconnected shape"
        // appears under every net and only the full path identifies one.
        it('sends the full category path when toggling a subcategory', async () => {
            let visibilityRequest = null;
            const app = createMockApp({
                drc_categories: () => ({ categories: [{ name: 'PSM', count: 1 }] }),
                drc_markers: () => ({
                    name: 'PSM',
                    total_count: 1,
                    subcategories: [{
                        name: 'VDD',
                        count: 1,
                        subcategories: [{
                            name: 'Unconnected shape',
                            count: 1,
                            markers: [
                                { id: 1, index: 1, name: 'Unconnected shape',
                                  visited: false, visible: false, waived: false,
                                  bbox: [0, 0, 100, 100], layer: 'met4' },
                            ],
                        }],
                    }],
                }),
                drc_update_category_visibility: (msg) => {
                    visibilityRequest = msg;
                    return { ok: 1 };
                },
            });
            const widget = new DrcWidget(app, () => {});
            await new Promise(r => setTimeout(r, 50));
            widget.selectCategory('PSM');
            await new Promise(r => setTimeout(r, 50));

            const labels = [...widget.element.querySelectorAll('.drc-category-label')];
            const leaf = labels.find(l => l.textContent === 'Unconnected shape');
            assert.ok(leaf, 'leaf category rendered');

            const checkbox = leaf.closest('.drc-tree-header')
                .querySelector('.drc-visibility-check');
            checkbox.checked = true;
            checkbox.dispatchEvent(new window.Event('change'));
            await new Promise(r => setTimeout(r, 50));

            assert.ok(visibilityRequest, 'visibility request was made');
            assert.deepEqual(visibilityRequest.path,
                             ['PSM', 'VDD', 'Unconnected shape']);
            assert.equal(visibilityRequest.visible, true);
        });

        it('sends the root path for markers directly on the category', async () => {
            let visibilityRequest = null;
            const app = createMockApp({
                drc_categories: () => ({ categories: [{ name: 'DRC', count: 1 }] }),
                drc_markers: () => ({
                    name: 'DRC',
                    total_count: 1,
                    markers: [
                        { id: 1, index: 1, name: 'Top-level violation',
                          visited: false, visible: false, waived: false,
                          bbox: [0, 0, 100, 100] },
                    ],
                }),
                drc_update_category_visibility: (msg) => {
                    visibilityRequest = msg;
                    return { ok: 1 };
                },
            });
            const widget = new DrcWidget(app, () => {});
            await new Promise(r => setTimeout(r, 50));
            widget.selectCategory('DRC');
            await new Promise(r => setTimeout(r, 50));

            const checkbox = widget.element
                .querySelector('.drc-tree-header .drc-visibility-check');
            checkbox.checked = true;
            checkbox.dispatchEvent(new window.Event('change'));
            await new Promise(r => setTimeout(r, 50));

            assert.ok(visibilityRequest, 'visibility request was made');
            assert.deepEqual(visibilityRequest.path, ['DRC']);
        });

        it('limits the direct-markers node to the markers on the category', async () => {
            const { app, requests } = createRecordingApp({
                drc_categories: () => ({ categories: [{ name: 'DRC', count: 2 }] }),
                drc_markers: () => ({
                    name: 'DRC',
                    total_count: 2,
                    markers: [drcMarker(1, [0, 0, 100, 100])],
                    subcategories: [{ name: 'A', count: 1,
                                      markers: [drcMarker(1, [200, 0, 300, 100])] }],
                }),
                drc_update_category_visibility: () => ({ ok: 1 }),
            });
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();

            const check = (index) => widget.element
                .querySelectorAll('.drc-tree-header .drc-visibility-check')[index];
            for (const index of [0, 1]) {
                check(index).checked = true;
                check(index).dispatchEvent(new window.Event('change'));
                await waitForMicrotasks();
            }

            const toggles = requests
                .filter(r => r.type === 'drc_update_category_visibility')
                .map(r => [r.path, !!r.direct_only]);
            assert.deepEqual(toggles, [[['DRC'], true], [['DRC', 'A'], false]]);
        });
    });

    describe('selectCategory', () => {
        it('updates the dropdown and loads markers', async () => {
            let loadedCategory = null;
            const app = createMockApp({
                drc_categories: () => ({
                    categories: [{ name: 'DRC', count: 3 }],
                }),
                drc_markers: (msg) => {
                    loadedCategory = msg.category;
                    return {
                        name: 'DRC', total_count: 0,
                        subcategories: [],
                    };
                },
            });
            const widget = new DrcWidget(app, () => {});
            await new Promise(r => setTimeout(r, 50));

            widget.selectCategory('DRC');
            await new Promise(r => setTimeout(r, 50));

            assert.equal(loadedCategory, 'DRC');
        });
    });

    describe('load dialog', () => {
        it('names the server in its title', async () => {
            const app = createMockApp({
                drc_categories: () => ({ categories: [] }),
                list_dir: () => ({ path: '/work', entries: [], host: 'farm-42' }),
            });
            const widget = new DrcWidget(app, () => {});
            widget.element.querySelector('.drc-toolbar .or-btn').click();
            await waitForMicrotasks();

            const overlay = document.querySelector('.modal-overlay');
            assert.equal(overlay.querySelector('h3').textContent,
                         'Load DRC Report (on farm-42)');
            overlay.querySelector('.cancel').click();
        });

        it('joins names to the root without a double slash', async () => {
            const { app, requests } = createRecordingApp({
                drc_categories: () => ({ categories: [] }),
                list_dir: (msg) => ({
                    path: msg.path || '/',
                    entries: [{ name: 'dir', is_dir: true },
                              { name: 'a.rpt', is_dir: false }],
                }),
            });
            const widget = new DrcWidget(app, () => {});
            widget.element.querySelector('.drc-toolbar .or-btn').click();
            await waitForMicrotasks();

            const overlay = document.querySelector('.modal-overlay');
            try {
                const [dirRow, fileRow] = overlay.querySelectorAll('.fb-entry');
                fileRow.click();
                assert.equal(overlay.querySelector('.fb-path-input').value,
                             '/a.rpt');
                dirRow.click();
                await waitForMicrotasks();
                assert.equal(
                    requests.filter(r => r.type === 'list_dir').at(-1).path,
                    '/dir');
            } finally {
                overlay.querySelector('.cancel').click();
            }
        });

        it('starts the loaded report with its markers hidden', async () => {
            let categories = [];
            const { app, requests } = createRecordingApp({
                drc_categories: () => ({ categories }),
                list_dir: () => ({
                    path: '/work', entries: [{ name: 'a.rpt', is_dir: false }],
                }),
                drc_load_report: () => {
                    categories = [{ name: 'DRC', count: 1 }];
                    return { ok: 1, category: 'DRC', count: 1 };
                },
                drc_markers: () => sameIdTree(),
            });
            const widget = new DrcWidget(app, () => {});
            widget.element.querySelector('.drc-toolbar .or-btn').click();
            await waitForMicrotasks();
            const overlay = [...document.querySelectorAll('.modal-overlay')].at(-1);
            overlay.querySelector('.fb-entry')
                .dispatchEvent(new window.Event('dblclick'));
            await waitForMicrotasks();
            await waitForMicrotasks();

            assert.ok(!overlay.isConnected, 'the dialog closed on load');
            assert.deepEqual(markerRequests(requests), [['DRC', true]]);
        });
    });

    describe('marker visibility on reload', () => {
        it('starts markers hidden only when the user picks a category', async () => {
            const { app, requests } = createRecordingApp({
                drc_categories: () => ({ categories: [{ name: 'DRC', count: 2 },
                                                      { name: 'LVS', count: 2 }] }),
                drc_markers: () => sameIdTree(),
            });
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();

            choose(widget, 'LVS');
            await waitForMicrotasks();
            widget.selectCategory('DRC');
            await waitForMicrotasks();
            // A Tcl command or a drcUpdated push.
            widget.refresh();
            await waitForMicrotasks();

            assert.deepEqual(markerRequests(requests), [
                ['DRC', false],  // auto-selected on startup
                ['LVS', true],
                ['DRC', true],
                ['DRC', false],
            ]);
        });
    });

    describe('no category', () => {
        it('tells the server and clears the 3D view on (none)', async () => {
            let cleared = 0;
            const { app, requests } = createRecordingApp({
                drc_categories: () => ({ categories: [{ name: 'DRC', count: 2 }] }),
                drc_markers: () => sameIdTree(true, true),
            });
            app.threeDViewerWidget = {
                highlightDRC() {},
                clearHighlightDRC() { cleared++; },
            };
            let overlayRefreshes = 0;
            const widget = new DrcWidget(app, () => {}, () => { overlayRefreshes++; });
            await waitForMicrotasks();
            const refreshesWithDRC = overlayRefreshes;

            choose(widget, '');
            await waitForMicrotasks();

            assert.deepEqual(markerRequests(requests).at(-1), ['', false]);
            assert.equal(widget.element.querySelectorAll('.drc-marker-row').length, 0);
            assert.ok(overlayRefreshes > refreshesWithDRC, 'overlay redrawn');
            assert.equal(cleared, 1);
        });

        it('drops a category that a command removed', async () => {
            let categories = [{ name: 'DRC', count: 2 }];
            const { app, requests } = createRecordingApp({
                drc_categories: () => ({ categories }),
                drc_markers: () => sameIdTree(),
            });
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();

            categories = [];
            widget.refresh();
            await waitForMicrotasks();

            assert.deepEqual(markerRequests(requests), [['DRC', false], ['', false]]);
            assert.equal(widget.element.querySelectorAll('.drc-marker-row').length, 0);
        });

        it('asks for no markers when there never was a category', async () => {
            const { app, requests } = createRecordingApp({
                drc_categories: () => ({ categories: [] }),
            });
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();
            widget.refresh();
            await waitForMicrotasks();

            assert.deepEqual(markerRequests(requests), []);
        });

        it('stays on (none) when a command reloads the categories', async () => {
            const { app, requests } = createRecordingApp({
                drc_categories: () => ({ categories: [{ name: 'DRC', count: 2 }] }),
                drc_markers: () => sameIdTree(true, true),
            });
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();
            choose(widget, '');
            await waitForMicrotasks();

            widget.refresh();
            await waitForMicrotasks();

            assert.equal(widget.element.querySelector('.drc-category-select').value, '');
            assert.deepEqual(markerRequests(requests), [['DRC', false], ['', false]]);
            assert.equal(widget.element.querySelectorAll('.drc-marker-row').length, 0);
        });

        it('sends (none) again when the server refused it', async () => {
            const { app, requests, pending } = createDeferredApp(
                [{ name: 'DRC', count: 2 }]);
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();
            pending.shift().resolve(sameIdTree());
            await waitForMicrotasks();

            choose(widget, '');
            await waitForMicrotasks();
            pending.shift().reject(new Error('busy'));
            await waitForMicrotasks();
            widget.refresh();
            await waitForMicrotasks();

            assert.deepEqual(markerRequests(requests),
                             [['DRC', false], ['', false], ['', false]]);
        });

        it('sends (none) when a command removes the category it is loading', async () => {
            const categories = [{ name: 'DRC', count: 2 }];
            const { app, requests, pending } = createDeferredApp(categories);
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();

            categories.length = 0;
            widget.refresh();
            await waitForMicrotasks();
            pending.shift().resolve({ error: 'Category not found: DRC' });
            await waitForMicrotasks();

            assert.deepEqual(markerRequests(requests), [['DRC', false], ['', false]]);
            assert.equal(widget.element.querySelector('.drc-loading'), null);
        });

        it('sends (none) when a command removes the category waiting to load', async () => {
            const categories = [{ name: 'DRC', count: 2 }];
            const { app, requests, pending } = createDeferredApp(categories);
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();
            pending.shift().resolve(sameIdTree());
            await waitForMicrotasks();
            // Leaves a (none) in flight after the server has confirmed one.
            choose(widget, '');
            choose(widget, 'DRC');
            choose(widget, '');
            await waitForMicrotasks();
            pending.shift().resolve({ subcategories: [] });
            await waitForMicrotasks();

            choose(widget, 'DRC');
            categories.length = 0;
            widget.refresh();
            await waitForMicrotasks();
            pending.shift().resolve({ subcategories: [] });
            await waitForMicrotasks();

            assert.deepEqual(markerRequests(requests),
                             [['DRC', false], ['', false], ['', false], ['', false]]);
            assert.equal(widget.element.querySelector('.drc-loading'), null);
        });
    });

    // The server runs a session's requests in parallel, so a later request
    // could finish first.
    describe('marker requests in flight', () => {
        it('sends the next one only after the server answers', async () => {
            const { app, requests, pending } = createDeferredApp(
                [{ name: 'DRC', count: 2 }]);
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();
            pending.shift().resolve(sameIdTree());
            await waitForMicrotasks();

            choose(widget, '');
            choose(widget, 'DRC');
            await waitForMicrotasks();
            assert.deepEqual(markerRequests(requests), [['DRC', false], ['', false]]);

            pending.shift().resolve({ subcategories: [] });
            await waitForMicrotasks();
            assert.deepEqual(markerRequests(requests),
                             [['DRC', false], ['', false], ['DRC', true]]);
            pending.shift().resolve(sameIdTree());
            await waitForMicrotasks();
            assert.equal(widget.element.querySelectorAll('.drc-marker-row').length, 2);
        });

        it('skips the choices the user made while waiting', async () => {
            const { app, requests, pending } = createDeferredApp(
                [{ name: 'A', count: 1 }, { name: 'B', count: 1 },
                 { name: 'C', count: 1 }]);
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();

            choose(widget, 'B');
            choose(widget, 'C');
            await waitForMicrotasks();
            pending.shift().resolve(oneSubcategoryTree('A'));
            await waitForMicrotasks();
            pending.shift().resolve(oneSubcategoryTree('C'));
            await waitForMicrotasks();

            assert.deepEqual(markerRequests(requests), [['A', false], ['C', true]]);
            const labels = [...widget.element.querySelectorAll('.drc-category-label')]
                .map(l => l.textContent);
            assert.deepEqual(labels, ['C-sub']);
        });
    });

    describe('markers that share an id', () => {
        async function openSameIdTree(responses) {
            const recording = createRecordingApp({
                drc_categories: () => ({ categories: [{ name: 'DRC', count: 2 }] }),
                drc_markers: () => sameIdTree(),
                ...responses,
            });
            const widget = new DrcWidget(recording.app, () => {});
            await waitForMicrotasks();
            const rows = widget.element.querySelectorAll('.drc-marker-row');
            assert.equal(rows.length, 2);
            return { ...recording, widget, rowA: rows[0], rowB: rows[1] };
        }

        it('highlights the marker of the category it was clicked in', async () => {
            const { requests, rowA, rowB } = await openSameIdTree({
                drc_highlight: () => ({ ok: 1, bbox: [1000, 0, 1100, 100] }),
            });
            rowB.click();
            await waitForMicrotasks();

            const highlight = requests.find(r => r.type === 'drc_highlight');
            assert.deepEqual(highlight.path, ['DRC', 'B']);
            assert.equal(highlight.marker_id, 1);
            assert.ok(rowA.classList.contains('drc-unvisited'));
            assert.ok(!rowB.classList.contains('drc-unvisited'));
        });

        it('toggles the marker of the category it was checked in', async () => {
            const { requests, rowB } = await openSameIdTree({
                drc_update_marker: () => ({ ok: 1 }),
            });
            const checkbox = rowB.querySelector('.drc-visibility-check');
            checkbox.checked = true;
            checkbox.dispatchEvent(new window.Event('change'));
            await waitForMicrotasks();

            const update = requests.find(r => r.type === 'drc_update_marker');
            assert.deepEqual(update.path, ['DRC', 'B']);
            assert.equal(update.marker_id, 1);
        });

        it('picks the marker the 3D view hands back', async () => {
            let violations = [];
            const recording = createRecordingApp({
                drc_categories: () => ({ categories: [{ name: 'DRC', count: 2 }] }),
                drc_markers: () => sameIdTree(false, true),
                drc_highlight: () => ({ ok: 0 }),
            });
            recording.app.threeDViewerWidget = {
                highlightDRC(v) { violations = v; },
                clearHighlightDRC() { violations = []; },
            };
            const widget = new DrcWidget(recording.app, () => {});
            await waitForMicrotasks();

            assert.equal(violations.length, 1);
            widget.highlightMarkerByKey(violations[0].key, true);
            await waitForMicrotasks();

            const highlight = recording.requests.find(r => r.type === 'drc_highlight');
            assert.deepEqual(highlight.path, ['DRC', 'B']);
            assert.equal(highlight.open_inspector, true);
        });

        it('restores each marker when a category toggle fails', async () => {
            const { app } = createRecordingApp({
                drc_categories: () => ({ categories: [{ name: 'DRC', count: 2 }] }),
                drc_markers: () => ({
                    name: 'DRC',
                    total_count: 2,
                    subcategories: [{
                        name: 'P', count: 2,
                        subcategories: sameIdTree(true, false).subcategories,
                    }],
                }),
                drc_update_category_visibility: () =>
                    Promise.reject(new Error('refused')),
            });
            const widget = new DrcWidget(app, () => {});
            await waitForMicrotasks();

            const parent = [...widget.element.querySelectorAll('.drc-category-label')]
                .find(l => l.textContent === 'P').closest('.drc-tree-header')
                .querySelector('.drc-visibility-check');
            parent.checked = true;
            parent.dispatchEvent(new window.Event('change'));
            await waitForMicrotasks();

            const checks = [...widget.element.querySelectorAll(
                '.drc-marker-row .drc-visibility-check')].map(c => c.checked);
            assert.deepEqual(checks, [true, false]);
        });
    });
});

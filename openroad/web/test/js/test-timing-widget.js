// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

import './setup-dom.js';
import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import {
    TimingWidget, detailRows, fmtTime, reportChecksFromStartToEnd,
} from '../../src/timing-widget.js';
import { beginSelection } from '../../src/ui-utils.js';

// jsdom does not implement scrollIntoView; stub it so _selectPathRow runs.
if (!window.HTMLElement.prototype.scrollIntoView) {
    window.HTMLElement.prototype.scrollIntoView = function () {};
}

// Build an app stub that records every websocketManager.request call and
// lets each test control the response per message type.
function createMockApp(responses = {}) {
    const requests = [];
    return {
        requests,
        websocketManager: {
            request(msg) {
                requests.push(msg);
                const handler = responses[msg.type];
                const value = handler ? handler(msg) : {};
                return Promise.resolve(value);
            },
        },
    };
}

function deferred() {
    let resolve;
    const promise = new Promise((resolvePromise) => {
        resolve = resolvePromise;
    });
    return { promise, resolve };
}

function makePath(slack, endPin, extra = {}) {
    return {
        start_clk: 'clk', end_clk: 'clk',
        slack, arrival: 0, required: 0, skew: 0,
        path_delay: 0, logic_depth: 0, fanout: 1,
        start_pin: 'start', end_pin: endPin,
        data_nodes: [], capture_nodes: [],
        ...extra,
    };
}

describe('TimingWidget._selectPathRow', () => {
    it('sends timing_highlight with the row index when paths are unfiltered', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [
            makePath(-0.1, 'a'),
            makePath(0.0, 'b'),
            makePath(0.1, 'c'),
        ]);

        // Clear requests from showPaths' _clearTimingHighlight.
        app.requests.length = 0;

        widget._selectPathRow(1);

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.ok(highlight, 'timing_highlight was requested');
        assert.equal(highlight.path_index, 1);
        assert.equal(highlight.is_setup, true);
        assert.equal(highlight.start_pin, 'start');
        assert.equal(highlight.end_pin, 'b');
    });

    it('sends the row\'s clocks, which tell paths with the same pins apart', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        // A register two clocks capture has a path per clock, same pins.
        widget.showPaths('setup', [
            makePath(-0.2, 'q', { end_clk: 'clk_a' }),
            makePath(-0.1, 'q', { end_clk: 'clk_b' }),
        ]);

        for (const [row, clock] of [[0, 'clk_a'], [1, 'clk_b']]) {
            app.requests.length = 0;
            widget._selectPathRow(row);
            const highlight = app.requests.find(r => r.type === 'timing_highlight');
            assert.equal(highlight.end_pin, 'q');
            assert.equal(highlight.start_clk, 'clk');
            assert.equal(highlight.end_clk, clock);
        }
    });

    it('sends timing_highlight with _originalIndex when paths were filtered', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        // Filtered result — table row 0 maps to original overlay index 2.
        widget.showPaths('setup', [
            { ...makePath(0.0, 'b'), _originalIndex: 2 },
            { ...makePath(0.05, 'c'), _originalIndex: 4 },
        ]);

        app.requests.length = 0;

        widget._selectPathRow(0);
        let highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.path_index, 2);

        app.requests.length = 0;
        widget._selectPathRow(1);
        highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.path_index, 4);
    });

    it('uses hold side flag when current tab is hold', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('hold', [
            { ...makePath(0.1, 'h0'), _originalIndex: 3 },
        ]);

        app.requests.length = 0;
        widget._selectPathRow(0);

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.path_index, 3);
        assert.equal(highlight.is_setup, false);
    });

    it('sends the query the list was fetched with', () => {
        // A histogram bar's drill-down: the server indexes this list, not
        // the unfiltered report.
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        const query = {
            max_paths: 50, slack_min: -20, slack_max: -10,
            path_groups: ['reg2reg'], clock_name: 'clk_b',
        };
        widget.showPaths('setup', [makePath(-15, 'a'), makePath(-12, 'b')],
            query);

        app.requests.length = 0;
        widget._selectPathRow(1);

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.path_index, 1);
        assert.equal(highlight.max_paths, 50);
        assert.equal(highlight.slack_min, -20);
        assert.equal(highlight.slack_max, -10);
        assert.deepEqual(highlight.path_groups, ['reg2reg']);
        assert.equal(highlight.clock_name, 'clk_b');
    });

    it('sends the main report\'s query after update()', async () => {
        const app = createMockApp({
            timing_report: () => ({ paths: [makePath(0.0, 'a')] }),
        });
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(-15, 'a')],
            { max_paths: 50, slack_min: -20, slack_max: -10 });
        await widget.update();

        app.requests.length = 0;
        widget._selectPathRow(0);

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.max_paths, 100);
        assert.equal('slack_min' in highlight, false);
        assert.equal('slack_max' in highlight, false);
    });

    it('ignores out-of-range indices without sending a request', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'a')]);

        app.requests.length = 0;
        widget._selectPathRow(-1);
        widget._selectPathRow(5);

        assert.equal(
            app.requests.filter(r => r.type === 'timing_highlight').length, 0);
    });
});

describe('TimingWidget path table sorting', () => {
    function endPins(widget) {
        const rows = widget._pathTable.querySelectorAll('tbody tr');
        return Array.from(rows, r => r.cells[r.cells.length - 1].textContent);
    }

    function headerByLabel(widget, label) {
        const headers = widget._pathTable.querySelectorAll('thead th');
        return Array.from(headers).find(th => th.textContent.startsWith(label));
    }

    it('sorts by slack ascending by default', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [
            makePath(0.1, 'c'),
            makePath(-0.1, 'a'),
            makePath(0.0, 'b'),
        ]);

        assert.deepEqual(endPins(widget), ['a', 'b', 'c']);
        assert.ok(headerByLabel(widget, 'Slack').textContent.includes('▲'));
    });

    it('clicking a header sorts by that column and toggles order', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [
            makePath(0.0, 'b', { fanout: 2 }),
            makePath(0.1, 'c', { fanout: 1 }),
            makePath(0.2, 'a', { fanout: 3 }),
        ]);

        headerByLabel(widget, 'Fanout').click();
        assert.deepEqual(endPins(widget), ['c', 'b', 'a']);
        assert.ok(headerByLabel(widget, 'Fanout').textContent.includes('▲'));

        headerByLabel(widget, 'Fanout').click();
        assert.deepEqual(endPins(widget), ['a', 'b', 'c']);
        assert.ok(headerByLabel(widget, 'Fanout').textContent.includes('▼'));
    });

    it('sorts string columns lexicographically', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [
            makePath(0.0, 'z'),
            makePath(0.1, 'm'),
            makePath(0.2, 'a'),
        ]);

        headerByLabel(widget, 'End').click();
        assert.deepEqual(endPins(widget), ['a', 'm', 'z']);
    });

    it('does not reorder cached static report paths when sorting', async () => {
        // In static mode the timing_report response is a shared cached
        // object; sorting must not disturb its server-side path order,
        // which overlay indices are keyed on.
        const cachedSetup = {
            paths: [makePath(0.2, 'c'), makePath(-0.1, 'a'), makePath(0.0, 'b')],
        };
        const cachedHold = { paths: [makePath(0.3, 'z'), makePath(0.1, 'y')] };
        const app = createMockApp({
            timing_report: (msg) => msg.is_setup ? cachedSetup : cachedHold,
        });
        const widget = new TimingWidget(app, () => {});
        await widget.update();

        // The widget shows sorted order...
        assert.deepEqual(endPins(widget), ['a', 'b', 'c']);
        // ...but the cached arrays keep their original order.
        assert.deepEqual(cachedSetup.paths.map(p => p.end_pin), ['c', 'a', 'b']);
        assert.deepEqual(cachedHold.paths.map(p => p.end_pin), ['z', 'y']);
    });

    it('does not reorder the array passed to showPaths', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        const paths = [makePath(0.2, 'c'), makePath(-0.1, 'a')];
        widget.showPaths('setup', paths);

        assert.deepEqual(endPins(widget), ['a', 'c']);
        assert.deepEqual(paths.map(p => p.end_pin), ['c', 'a']);
    });

    it('keeps timing_highlight indices correct after sorting', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        // Server order: c(0), b(1), a(2). Default slack sort shows a, b, c.
        widget.showPaths('setup', [
            makePath(0.2, 'c'),
            makePath(0.1, 'b'),
            makePath(0.0, 'a'),
        ]);

        app.requests.length = 0;
        widget._selectPathRow(0);  // row 0 is 'a', server index 2

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.path_index, 2);
    });

    it('clears the selection when the sort changes', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'a'), makePath(0.1, 'b')]);
        widget._selectPathRow(1);

        headerByLabel(widget, 'End').click();

        assert.equal(widget._selectedPathIndex, -1);
        assert.equal(widget._pathTable.querySelectorAll('tbody tr.selected').length, 0);
    });

    it('keeps the column resize grips after a sort re-render', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'a'), makePath(0.1, 'b')]);

        // Every column gets a resize grip, the last one included.
        const gripCount = () =>
            widget._pathTable.querySelectorAll('thead .col-resize-grip').length;
        assert.equal(gripCount(), TimingWidget.PATH_COLS.length);

        headerByLabel(widget, 'Fanout').click();
        assert.equal(gripCount(), TimingWidget.PATH_COLS.length);
    });

    it('does not change the sort when a column resize drag ends', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        // The drag suppressor listens on document, so the widget must be
        // attached for events to propagate to it.
        document.body.appendChild(widget.element);
        widget.showPaths('setup', [
            makePath(-0.1, 'a'),
            makePath(0.0, 'b'),
        ]);

        // Simulate a resize drag on the Slack header's grip: mousedown on
        // the grip, mouseup, then the browser-generated click on the th.
        const slackTh = headerByLabel(widget, 'Slack');
        const grip = slackTh.querySelector('.col-resize-grip');
        const mouse = (type, target) => target.dispatchEvent(
            new window.MouseEvent(type, { bubbles: true, clientX: 0 }));
        mouse('mousedown', grip);
        mouse('mouseup', slackTh);
        mouse('click', slackTh);

        // Sort must still be slack ascending.
        assert.ok(headerByLabel(widget, 'Slack').textContent.includes('▲'));
        assert.deepEqual(endPins(widget), ['a', 'b']);

        // The click suppressor is one-shot: a regular click still sorts.
        headerByLabel(widget, 'Slack').click();
        assert.ok(headerByLabel(widget, 'Slack').textContent.includes('▼'));

        widget.element.remove();
    });

    it('shows tooltips on the Skew, Logic Delay and Logic Depth headers', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'a')]);

        const tip = widget._headerTooltip;
        const hover = (label) => headerByLabel(widget, label).dispatchEvent(
            new window.MouseEvent('mousemove',
                                  { bubbles: true, clientX: 5, clientY: 5 }));

        for (const [label, text] of [['Skew', 'arrival times'],
                                     ['Logic Delay', 'Path delay'],
                                     ['Logic Depth', 'Path instances']]) {
            hover(label);
            assert.equal(tip.style.display, 'block', label + ' tooltip shown');
            assert.ok(tip.textContent.includes(text), label + ' tooltip text');
            headerByLabel(widget, label).dispatchEvent(
                new window.MouseEvent('mouseleave'));
            assert.equal(tip.style.display, 'none', label + ' tooltip hidden');
        }

        // Columns without a tooltip don't show one.
        hover('Clock');
        assert.equal(tip.style.display, 'none');

        // A re-render (e.g. sorting) hides a visible tooltip.
        hover('Skew');
        assert.equal(tip.style.display, 'block');
        headerByLabel(widget, 'Skew').click();
        assert.equal(tip.style.display, 'none');
    });

    it('keeps the header tooltip inside the viewport', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'a')]);

        // Hover near the right viewport edge; the tooltip must be clamped.
        headerByLabel(widget, 'Skew').dispatchEvent(new window.MouseEvent(
            'mousemove',
            { bubbles: true, clientX: window.innerWidth - 1, clientY: 5 }));

        const tip = widget._headerTooltip;
        assert.equal(tip.style.display, 'block');
        assert.ok(parseFloat(tip.style.left) + tip.offsetWidth
                      <= window.innerWidth,
                  'tooltip fits in the viewport');
    });

    it('does not show a header tooltip while a mouse button is held', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'a')]);

        const tip = widget._headerTooltip;
        const move = (buttons) => headerByLabel(widget, 'Skew').dispatchEvent(
            new window.MouseEvent('mousemove',
                                  { bubbles: true, clientX: 5, buttons }));

        // Moving over the header mid-drag (e.g. a column resize) hides any
        // visible tooltip instead of showing one.
        move(0);
        assert.equal(tip.style.display, 'block');
        move(1);
        assert.equal(tip.style.display, 'none');
        move(1);
        assert.equal(tip.style.display, 'none');
    });
});

describe('TimingWidget cone target', () => {
    // As the server sends them: a port has no instance, and a 3DBlox chiplet's
    // names carry its chip-inst prefix.
    const nodes = [
        { pin: 'in1', inst: '' },
        { pin: '_12_/A', inst: '_12_' },
        { pin: '_12_/Z', inst: '_12_' },
        { pin: 'chip/in2', inst: '' },
        { pin: 'chip/_13_/A', inst: 'chip/_13_' },
    ];

    // One setup path, selected, so its detail table lists `nodes`.
    function makeWidget(app) {
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(-0.1, '_12_/Z', { data_nodes: nodes })]);
        widget._selectPathRow(0);
        return widget;
    }

    // Presses Cone with "Sync schematic" ticked.
    async function applyCone(widget, app) {
        const synced = [];
        const onSync = (e) => synced.push(e.detail.inst_name);
        document.addEventListener('openroad-cone-sync', onSync);
        try {
            app.requests.length = 0;
            widget._coneSyncSchematic.checked = true;
            await widget._applyCone();
        } finally {
            document.removeEventListener('openroad-cone-sync', onSync);
        }
        return { cone: app.requests.find(r => r.type === 'timing_cone'), synced };
    }

    it('targets the pin of the picked path row and syncs its instance', async () => {
        const app = createMockApp();
        const widget = makeWidget(app);
        widget._selectDetailRow(2);
        const { cone, synced } = await applyCone(widget, app);
        assert.equal(cone.pin_name, '_12_/Z');
        assert.equal(cone.inst_name, '_12_');
        assert.deepEqual(synced, ['_12_']);
    });

    it('targets an instance selected after the row instead', async () => {
        const app = createMockApp();
        const widget = makeWidget(app);
        widget._selectDetailRow(2);
        beginSelection(app);
        app.selectedInstanceName = 'u9';
        const { cone, synced } = await applyCone(widget, app);
        assert.equal(cone.pin_name, undefined);
        assert.equal(cone.inst_name, 'u9');
        assert.deepEqual(synced, ['u9']);
    });

    it('targets the instance when it is selected again after the row', async () => {
        const app = createMockApp();
        app.selectedInstanceName = 'u9';
        const widget = makeWidget(app);
        widget._selectDetailRow(2);
        // Same name as before the row: only the selection token tells them apart.
        beginSelection(app);
        const { cone } = await applyCone(widget, app);
        assert.equal(cone.pin_name, undefined);
        assert.equal(cone.inst_name, 'u9');
    });

    it('cones a port row without syncing the schematic', async () => {
        const app = createMockApp();
        const widget = makeWidget(app);
        widget._selectDetailRow(0);
        const { cone, synced } = await applyCone(widget, app);
        assert.equal(cone.pin_name, 'in1');
        assert.equal(cone.inst_name, '');
        assert.deepEqual(synced, []);
    });

    it('cones a chiplet port without syncing the schematic', async () => {
        const app = createMockApp();
        const widget = makeWidget(app);
        widget._selectDetailRow(3);
        const { cone, synced } = await applyCone(widget, app);
        assert.equal(cone.pin_name, 'chip/in2');
        assert.equal(cone.inst_name, '');
        assert.deepEqual(synced, []);
    });

    it('syncs a chiplet pin\'s prefixed instance', async () => {
        const app = createMockApp();
        const widget = makeWidget(app);
        widget._selectDetailRow(4);
        const { cone, synced } = await applyCone(widget, app);
        assert.equal(cone.pin_name, 'chip/_13_/A');
        assert.deepEqual(synced, ['chip/_13_']);
    });

    it('asks for a target when there is none', async () => {
        const app = createMockApp();
        const widget = makeWidget(app);
        const { cone, synced } = await applyCone(widget, app);
        assert.equal(cone, undefined);
        assert.deepEqual(synced, []);
        assert.equal(widget._coneStatus.textContent, 'select an instance or a path pin first');
    });
});

describe('TimingWidget detail table columns', () => {
    const node = (pin) => ({
        pin, fanout: 1, rise: true, time: 0, delay: 0, slew: 0, load: 0,
    });
    const pinWidth = (widget) =>
        widget._detailTable.querySelector('thead th').style.width;

    it('keeps the pin column width from one path to the next', () => {
        const widget = new TimingWidget(createMockApp(), () => {});
        // two paths whose longest pin names are both 20 characters
        widget.showPaths('setup', [
            makePath(0.0, 'a', { data_nodes: [node('core/u_alu/add_reg/D')] }),
            makePath(0.1, 'b', { data_nodes: [node('core/u_alu/sub_reg/Q')] }),
        ]);

        widget._detailTable.style.fontSize = '10px';

        // 20 characters at 0.6 em of 10 px, plus 24 px of padding and grip
        widget._selectPathRow(0);
        assert.equal(pinWidth(widget), '144px');
        widget._selectPathRow(1);
        assert.equal(pinWidth(widget), '144px');
    });

    it('does not narrow the pin column for a shorter path', () => {
        const widget = new TimingWidget(createMockApp(), () => {});
        widget.showPaths('setup', [
            makePath(0.0, 'a', { data_nodes: [node('core/u_alu/add_reg/D')] }),
            makePath(0.1, 'b', { data_nodes: [node('x/D')] }),
        ]);
        widget._detailTable.style.fontSize = '10px';
        widget._selectPathRow(0);
        assert.equal(pinWidth(widget), '144px');
        widget._selectPathRow(1);
        assert.equal(pinWidth(widget), '144px');
        // a new report measures afresh
        widget.showPaths('setup', [
            makePath(0.1, 'b', { data_nodes: [node('x/D')] }),
        ]);
        widget._detailTable.style.fontSize = '10px';
        widget._selectPathRow(0);
        assert.notEqual(pinWidth(widget), '144px');
    });

    it('keeps a dragged pin column from one path to the next', () => {
        const widget = new TimingWidget(createMockApp(), () => {});
        widget.showPaths('setup', [
            makePath(0.0, 'a', { data_nodes: [node('core/u_alu/add_reg/D')] }),
            makePath(0.1, 'b', { data_nodes: [node('x/D')] }),
        ]);
        widget._selectPathRow(0);
        const grip = widget._detailTable.querySelector('thead th .col-resize-grip');
        // a drag starts from the measured width
        const width = parseFloat(widget._detailTable.querySelector('thead th').style.width) + 300 + 'px';
        grip.dispatchEvent(new window.MouseEvent('mousedown', { clientX: 0, bubbles: true }));
        document.dispatchEvent(new window.MouseEvent('mousemove', { clientX: 300 }));
        document.dispatchEvent(new window.MouseEvent('mouseup', {}));
        assert.equal(pinWidth(widget), width);
        widget._selectPathRow(1);
        assert.equal(pinWidth(widget), width);
    });
});

describe('TimingWidget unconstrained paths', () => {
    it('sends the checkbox state, and refetches when it is toggled', async () => {
        const app = createMockApp({ timing_report: () => ({ paths: [] }) });
        const widget = new TimingWidget(app, () => {});

        await widget.update();
        assert.deepEqual(
            app.requests.filter(r => r.type === 'timing_report')
                        .map(r => r.unconstrained), [false, false]);

        app.requests.length = 0;
        widget._unconstrainedBox.checked = true;
        widget._unconstrainedBox.dispatchEvent(
            new window.Event('change', { bubbles: true }));

        assert.ok(app.requests.some(
            r => r.type === 'timing_report' && r.unconstrained === true));
    });

    it('carries the loaded report flag on timing_highlight', async () => {
        const app = createMockApp({
            timing_report: (msg) => ({
                paths: msg.is_setup ? [makePath(0.0, 'a'), makePath(0.1, 'b')] : [],
            }),
        });
        const widget = new TimingWidget(app, () => {});
        widget._unconstrainedBox.checked = true;
        await widget.update();
        app.requests.length = 0;

        widget._selectPathRow(1);

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.unconstrained, true);
    });

    it('carries the loaded report flag on detail-row highlights too', async () => {
        const path = makePath(0.0, 'a', {
            data_nodes: [{ pin: 'u1/A', inst: 'u1', clk: false }],
        });
        const app = createMockApp({
            timing_report: (msg) => ({ paths: msg.is_setup ? [path] : [] }),
        });
        const widget = new TimingWidget(app, () => {});
        widget._unconstrainedBox.checked = true;
        await widget.update();
        widget._selectPathRow(0);
        app.requests.length = 0;

        widget._selectDetailRow(0);

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.unconstrained, true);
        assert.equal(highlight.pin_name, 'u1/A');
        assert.equal(highlight.end_clk, 'clk');
    });

    it('uses the displayed report options while a refetch is pending', async () => {
        const pending = [];
        const app = createMockApp({
            timing_report: () => {
                const request = deferred();
                pending.push(request);
                return request.promise;
            },
        });
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'old')]);
        widget._unconstrainedBox.checked = true;

        const update = widget.update();
        app.requests.length = 0;
        widget._selectPathRow(0);

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.unconstrained, false);
        pending.forEach(request => request.resolve({ paths: [] }));
        await update;
    });

    it('keeps the displayed report options after a refetch fails', async () => {
        const app = createMockApp({
            timing_report: () => Promise.reject(new Error('failed')),
        });
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'old')]);
        widget._unconstrainedBox.checked = true;

        assert.equal(await widget.update(), false);
        app.requests.length = 0;
        widget._selectPathRow(0);

        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.unconstrained, false);
    });

    it('does not let an older report response replace a newer one', async () => {
        const reports = [];
        const app = createMockApp({
            timing_report: (msg) => {
                const request = deferred();
                reports.push({ msg, request });
                return request.promise;
            },
        });
        const widget = new TimingWidget(app, () => {});

        widget._unconstrainedBox.checked = true;
        const older = widget.update();
        widget._unconstrainedBox.checked = false;
        const newer = widget.update();

        for (const report of reports.filter(r => !r.msg.unconstrained)) {
            report.request.resolve({
                paths: report.msg.is_setup ? [makePath(0.0, 'newer')] : [],
            });
        }
        assert.equal(await newer, true);
        for (const report of reports.filter(r => r.msg.unconstrained)) {
            report.request.resolve({
                paths: report.msg.is_setup ? [makePath(0.0, 'older')] : [],
            });
        }
        assert.equal(await older, false);

        const endPin = widget._pathTable.querySelector('tbody tr')
            .cells[TimingWidget.PATH_COLS.length - 1].textContent;
        assert.equal(endPin, 'newer');
        app.requests.length = 0;
        widget._selectPathRow(0);
        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.unconstrained, false);
        assert.equal(widget._updateBtn.disabled, false);
        assert.equal(widget._updateBtn.textContent, 'Update');
    });

    it('keeps histogram paths when an earlier Update finishes later', async () => {
        const pending = [];
        const app = createMockApp({
            timing_report: () => {
                const request = deferred();
                pending.push(request);
                return request.promise;
            },
        });
        const widget = new TimingWidget(app, () => {});
        widget._unconstrainedBox.checked = true;
        const update = widget.update();
        assert.equal(widget._updateBtn.disabled, true);

        widget.showPaths('setup', [makePath(0.0, 'histogram')]);
        assert.equal(widget._updateBtn.disabled, false);
        assert.equal(widget._updateBtn.textContent, 'Update');
        pending.forEach(request => request.resolve({
            paths: [makePath(0.0, 'stale-update')],
        }));
        assert.equal(await update, false);

        assert.equal(widget._setupPaths[0].end_pin, 'histogram');
        app.requests.length = 0;
        widget._selectPathRow(0);
        const highlight = app.requests.find(r => r.type === 'timing_highlight');
        assert.equal(highlight.unconstrained, false);
    });

    it('scales slack bars by finite slacks and shows infinite ones as ∞', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        // An unconstrained path has an infinite slack and required time.
        widget.showPaths('setup', [
            makePath(Infinity, 'u', { required: Infinity }),
            makePath(0.25, 'b'),
            makePath(-0.5, 'a'),
        ]);

        const col = key => TimingWidget.PATH_COLS.findIndex(c => c.key === key);
        const rows = Array.from(widget._pathTable.querySelectorAll('tbody tr'));
        const slackCells = rows.map(row => row.cells[col('slack')]);
        assert.deepEqual(
            slackCells.map(td => td.style.getPropertyValue('--slack-frac')),
            ['1', '0.5', '']);
        assert.equal(slackCells[2].classList.contains('slack-cell'), false);
        assert.equal(slackCells[2].textContent, '∞');
        assert.equal(rows[2].cells[col('required')].textContent, '∞');
    });
});

describe('fmtTime', () => {
    it('formats times to four places and infinities as ∞', () => {
        assert.equal(fmtTime(0.5), '0.5000');
        assert.equal(fmtTime(-0.125), '-0.1250');
        assert.equal(fmtTime(Infinity), '∞');
        assert.equal(fmtTime(-Infinity), '-∞');
        assert.equal(fmtTime(null), '');
        assert.equal(fmtTime(undefined), '');
    });
});

describe('TimingWidget schematic hand-off', () => {
    function appWithSchematic() {
        const app = createMockApp();
        app.schematicPaths = [];
        app.schematicNodes = [];
        app.schematicWidget = {
            showTimingPath(path, nodes) {
                app.schematicPaths.push(path);
                app.schematicNodes.push(nodes);
            },
        };
        return app;
    }

    it('clears the schematic overlay when the selection is cleared', () => {
        const app = appWithSchematic();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'a')]);
        widget._selectPathRow(0);
        app.schematicPaths.length = 0;

        // Switching tabs drops the selection and clears the highlight.
        widget._holdTab.dispatchEvent(new window.Event('click'));

        assert.deepEqual(app.schematicPaths, [null]);
    });

    it('sends the sorted row, not the pre-sort row, to the schematic', () => {
        const app = appWithSchematic();
        const widget = new TimingWidget(app, () => {});
        // Default sort is slack ascending, so this reorders to b, a.
        widget.showPaths('setup', [makePath(0.5, 'a'), makePath(-0.5, 'b')]);
        app.schematicPaths.length = 0;

        widget._selectPathRow(0);

        assert.equal(app.schematicPaths[0].end_pin, 'b');
    });

    function pathWithBothLegs() {
        return makePath(-0.1, 'a', {
            data_nodes: [{ pin: 'u1/A', inst: 'u1', clk: false }],
            capture_nodes: [{ pin: 'cap1/A', inst: 'cap1', clk: true }],
        });
    }

    it('sends the displayed node list, following the detail tab', () => {
        const app = appWithSchematic();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [pathWithBothLegs()]);
        app.schematicNodes.length = 0;

        widget._selectPathRow(0);
        assert.equal(app.schematicNodes[0][0].inst, 'u1');

        app.schematicNodes.length = 0;
        widget._captureTab.dispatchEvent(new window.Event('click'));
        assert.equal(app.schematicNodes.length, 1);
        assert.equal(app.schematicNodes[0][0].inst, 'cap1');
    });

    it('does not push to the schematic on a tab switch with no path selected', () => {
        const app = appWithSchematic();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [pathWithBothLegs()]);
        app.schematicPaths.length = 0;

        widget._captureTab.dispatchEvent(new window.Event('click'));

        assert.deepEqual(app.schematicPaths, []);
    });

    it('works when no schematic panel exists', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        widget.showPaths('setup', [makePath(0.0, 'a')]);

        assert.doesNotThrow(() => widget._selectPathRow(0));
    });
});

// A launch path through a two-buffer clock tree: source, two buffers, the
// register's clock pin, then data.
function clockedNodes() {
    const n = (pin, clk, time) => ({ pin, clk, time, fanout: 1, rise: true,
                                     delay: 0, slew: 0, load: 0 });
    return [n('clock', true, 0), n('cb1/Y', true, 40), n('cb2/Y', true, 90),
            n('r1/CLK', true, 100), n('r1/QN', false, 160),
            n('u1/Y', false, 200), n('r2/D', false, 210)];
}

describe('detailRows (Expand clock)', () => {
    it('collapses the clock network to one row, as Qt does', () => {
        const rows = detailRows(clockedNodes(), false);
        assert.deepEqual(rows.map((r) => [r.node, r.summary]), [
            [0, false], [3, true], [4, false], [5, false], [6, false]]);
    });

    it('lists every clock node when expanded', () => {
        assert.equal(detailRows(clockedNodes(), true).length, 7);
    });

    it('has nothing to collapse without a clock network', () => {
        const nodes = clockedNodes().slice(3);  // ideal clock: pin, then data
        assert.equal(detailRows(nodes, false).length, 4);
        assert.equal(detailRows([], false).length, 0);
    });
});

describe('TimingWidget Expand clock', () => {
    it('shows the clock network delay row, and every clock pin when checked', () => {
        const app = createMockApp();
        const widget = new TimingWidget(app, () => {});
        document.body.appendChild(widget.element);
        widget.showPaths('setup', [makePath(-0.1, 'r2/D',
                                            { data_nodes: clockedNodes() })]);
        widget._selectPathRow(0);
        const pins = () => Array.from(
            widget._detailTable.querySelectorAll('tbody tr'),
            (tr) => tr.firstChild.textContent);
        assert.deepEqual(pins(), ['clock', 'clock network delay',
                                  'r1/QN', 'u1/Y', 'r2/D']);
        // the summary row's time is the arrival at the register's clock pin,
        // and with the source at 0 its delay (the insertion) is the same
        const summary = widget._detailTable.querySelectorAll('tbody tr')[1];
        const summaryTime = summary.children[3].textContent;
        assert.equal(summary.children[4].textContent, summaryTime);

        // clicking the summary highlights the register's clock pin
        app.requests.length = 0;
        widget._selectDetailRow(1);
        const hl = app.requests.find((r) => r.type === 'timing_highlight');
        assert.equal(hl.pin_name, 'r1/CLK');

        widget._expandClockBox.checked = true;
        widget._expandClockBox.dispatchEvent(new window.Event('change'));
        assert.equal(pins().length, 7);
        assert.equal(pins()[3], 'r1/CLK');
        const clkRow = widget._detailTable.querySelectorAll('tbody tr')[3];
        assert.equal(clkRow.children[3].textContent, summaryTime);
    });
});

// Qt's "From Start to End" path command, with the hold side asking for the
// min path, which report_checks would otherwise report as setup.
describe('reportChecksFromStartToEnd', () => {
    const path = { start_pin: 'ff1/Q', end_pin: 'ff2/D' };

    it('writes the Qt command for a setup path', () => {
        assert.equal(reportChecksFromStartToEnd(path),
                     'report_checks -from "ff1/Q" -to "ff2/D"');
    });

    it('asks for the min path on the hold side', () => {
        assert.equal(reportChecksFromStartToEnd(path, { hold: true }),
                     'report_checks -from "ff1/Q" -to "ff2/D" -path_delay min');
    });

    // Without it report_checks finds no path for an unconstrained one.
    it('asks for unconstrained paths when the table lists them', () => {
        assert.equal(
            reportChecksFromStartToEnd(path,
                                       { hold: true, unconstrained: true }),
            'report_checks -from "ff1/Q" -to "ff2/D" -path_delay min'
                + ' -unconstrained');
    });

    it('quotes names Tcl would substitute', () => {
        assert.equal(
            reportChecksFromStartToEnd(
                { start_pin: 'r[0]/Q', end_pin: 'out$1' }),
            'report_checks -from "r\\[0\\]/Q" -to "out\\$1"');
    });
});

describe('TimingWidget path context menu', () => {
    function setup(tab, reportOptions = {}) {
        const app = createMockApp();
        const menus = [];
        const calls = [];
        app.contextMenu = {
            showItems(items, x, y) { menus.push({ items, x, y }); },
        };
        app.focusComponent = (type, opts) => calls.push(['focus', type, opts]);
        app.setTclCommand = (text) => calls.push(['set', text]);
        const widget = new TimingWidget(app, () => {});
        const show = () => widget.showPaths(
            tab, [makePath(-0.1, 'ff2/D', { start_pin: 'ff1/Q' })],
            reportOptions);
        const row = () => widget._pathTable.querySelector('tbody tr');
        return { app, widget, show, row, menus, calls };
    }

    function rightClick(row) {
        const e = new window.MouseEvent('contextmenu', {
            bubbles: true, cancelable: true, clientX: 11, clientY: 22,
        });
        row.dispatchEvent(e);
        return e;
    }

    it('writes From Start to End into the Tcl console', () => {
        const { widget, show, row, menus, calls } = setup('setup');
        show();
        const e = rightClick(row());
        assert.ok(e.defaultPrevented, 'the browser menu stays closed');
        assert.equal(menus.length, 1);
        assert.deepEqual(menus[0].items.map(i => i.label),
                         ['From Start to End']);
        assert.deepEqual([menus[0].x, menus[0].y], [11, 22]);

        menus[0].items[0].action();
        assert.deepEqual(calls, [
            ['focus', 'TclConsole', { reveal: true }],
            ['set', 'report_checks -from "ff1/Q" -to "ff2/D"'],
        ]);
        assert.equal(widget._selectedPathIndex, -1,
                     'a right-click leaves the selection alone');
    });

    it('asks for the min path from the hold tab', () => {
        const { show, row, menus, calls } = setup('hold');
        show();
        rightClick(row());
        menus[0].items[0].action();
        assert.deepEqual(calls[1], [
            'set', 'report_checks -from "ff1/Q" -to "ff2/D" -path_delay min',
        ]);
    });

    it('asks for unconstrained paths when the table was made with them',
       () => {
        const { show, row, menus, calls } =
            setup('setup', { unconstrained: true });
        show();
        rightClick(row());
        menus[0].items[0].action();
        assert.deepEqual(calls[1], [
            'set', 'report_checks -from "ff1/Q" -to "ff2/D" -unconstrained',
        ]);
    });

    // A saved report has no Tcl console to write into.
    it('has no menu in a saved report', () => {
        const { app, show, row, menus } = setup('setup');
        app.websocketManager.isStaticMode = true;
        show();
        const e = rightClick(row());
        assert.equal(menus.length, 0);
        assert.equal(e.defaultPrevented, false);
    });
});

// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

import { waitForMicrotasks } from './setup-dom.js';
import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import { EventEmitter } from '../../out/grid-layout.js';
import { TimingWidget } from '../../out/timing-widget.js';
import {
    ChartsWidget,
    computeHistogramLayout, hitTestColumn, buildChartCsv, slackAxisTitle,
    kLeftMargin, kRightMargin, kTopMargin, kBottomMargin,
} from '../../out/charts-widget.js';

function installCanvasStubs() {
    window.HTMLCanvasElement.prototype.getContext = function () {
        return {
            clearRect() {},
            fillRect() {},
            strokeRect() {},
            beginPath() {},
            moveTo() {},
            lineTo() {},
            stroke() {},
            fillText(_text, x, y) {
                assert.ok(Number.isFinite(x), 'x coordinate must be finite');
                assert.ok(Number.isFinite(y), 'y coordinate must be finite');
            },
            save() {},
            restore() {},
            translate() {},
            rotate() {},
            setTransform() {},
            fillStyle: '',
            strokeStyle: '',
            lineWidth: 1,
            font: '',
            textAlign: '',
            textBaseline: '',
        };
    };
}

function createWidgetApp(responses = {}) {
    const requests = [];
    const shown = [];
    return {
        requests,
        websocketManager: {
            readyPromise: Promise.resolve(),
            request(msg) {
                requests.push(msg);
                if (responses[msg.type]) {
                    return Promise.resolve(responses[msg.type]);
                }
                if (msg.type === 'timing_report') {
                    return Promise.resolve({ paths: [] });
                }
                return Promise.resolve({});
            },
        },
        focusComponent() {},
        // Each showPaths call the drill-down made.
        shown,
        timingWidget: {
            showPaths(tab, paths, query) {
                shown.push({ tab, paths, query });
            },
        },
    };
}

function createWidget(responses) {
    installCanvasStubs();
    const app = createWidgetApp(responses);
    const widget = new ChartsWidget(app, () => {});
    document.body.appendChild(widget.element);
    widget.element.getBoundingClientRect = () => ({
        left: 0, top: 0, width: 320, height: 240, right: 320, bottom: 240,
    });
    widget._canvas.getBoundingClientRect = () => ({
        left: 0, top: 0, width: 320, height: 240, right: 320, bottom: 240,
    });
    return { app, widget };
}

describe('ChartsWidget timing drilldown', () => {
    it('uses constrained highlights after an unconstrained Update without changing the other side',
        async () => {
            const path = {
                start_clk: 'clk', end_clk: 'clk',
                slack: 0, arrival: 0, required: 0, skew: 0,
                path_delay: 0, logic_depth: 0, fanout: 1,
                start_pin: 'start', end_pin: 'u1/A',
                data_nodes: [{ pin: 'u1/A', inst: 'u1', clk: false }],
                capture_nodes: [],
            };
            const { app, widget } = createWidget({
                timing_report: { paths: [path] },
            });
            const timing = new TimingWidget(app, () => {});
            app.timingWidget = timing;
            timing._unconstrainedBox.checked = true;
            await timing.update();
            await widget._fetchHistogram();
            widget._bars = [{
                x: 0, y: 0, width: 160, height: 120,
                count: 1, lower: 0, upper: 1,
            }];
            widget._chartArea = { left: 0, right: 200, top: 0, bottom: 200 };

            await widget._handleClick({ clientX: 10, clientY: 10 });
            const report = app.requests.filter(r => r.type === 'timing_report').at(-1);
            assert.deepEqual(report, {
                type: 'timing_report', is_setup: true,
                max_paths: 50, slack_min: 0, slack_max: 1, unconstrained: false,
            });
            app.requests.length = 0;
            timing._selectPathRow(0);
            timing._selectDetailRow(0);

            const highlights = app.requests.filter(r => r.type === 'timing_highlight');
            assert.equal(highlights.length, 2);
            const expected = {
                type: 'timing_highlight', path_index: 0, is_setup: true,
                max_paths: 50, slack_min: 0, slack_max: 1, unconstrained: false,
                start_pin: 'start', end_pin: 'u1/A',
                start_clk: 'clk', end_clk: 'clk',
            };
            assert.deepEqual(highlights[0], expected);
            assert.deepEqual(highlights[1], { ...expected, pin_name: 'u1/A' });
            assert.equal(timing._unconstrainedBox.checked, true);

            // The hold list still comes from the unconstrained Update.
            timing._holdTab.dispatchEvent(new window.Event('click'));
            app.requests.length = 0;
            timing._selectPathRow(0);
            timing._selectDetailRow(0);
            for (const request of app.requests.filter(r => r.type === 'timing_highlight')) {
                assert.equal(request.unconstrained, true);
                assert.equal(request.is_setup, false);
                assert.equal(request.max_paths, 100);
                assert.equal(request.slack_min, undefined);
                assert.equal(request.slack_max, undefined);
            }
        });

    it('keeps the requested report side when the chart tab changes during drilldown',
        async () => {
            let resolve;
            const response = new Promise(resolvePromise => { resolve = resolvePromise; });
            const { app, widget } = createWidget({ timing_report: response });
            await widget._fetchHistogram();
            widget._hitTestBar = () => ({ count: 1, lower: -1, upper: 0 });
            const click = widget._handleClick({ clientX: 10, clientY: 10 });
            widget._currentTab = 'hold';
            const paths = [{ slack: -0.5 }];
            resolve({ paths });
            await click;

            assert.deepEqual(app.shown, [{
                tab: 'setup', paths,
                query: { max_paths: 50, slack_min: -1, slack_max: 0, unconstrained: false },
            }]);
        });
});

describe('computeHistogramLayout', () => {
    it('returns empty bars for null data', () => {
        const result = computeHistogramLayout(null, 500, 400);
        assert.equal(result.bars.length, 0);
    });

    it('returns empty bars for empty bins', () => {
        const result = computeHistogramLayout({ bins: [] }, 500, 400);
        assert.equal(result.bars.length, 0);
    });

    it('returns empty bars for undefined bins', () => {
        const result = computeHistogramLayout({}, 500, 400);
        assert.equal(result.bars.length, 0);
    });

    it('computes correct bar count for single bin', () => {
        const result = computeHistogramLayout({
            bins: [{ lower: 0, upper: 0.1, count: 10, negative: false }],
            time_unit: 'ns',
        }, 500, 400);
        assert.equal(result.bars.length, 1);
        assert.equal(result.bars[0].count, 10);
        assert.ok(result.bars[0].height > 0);
        assert.equal(result.bars[0].negative, false);
    });

    it('preserves negative flag from bins', () => {
        const result = computeHistogramLayout({
            bins: [
                { lower: -0.2, upper: -0.1, count: 5, negative: true },
                { lower: -0.1, upper: 0.0, count: 8, negative: true },
                { lower: 0.0, upper: 0.1, count: 20, negative: false },
            ],
            time_unit: 'ns',
        }, 500, 400);
        assert.equal(result.bars.length, 3);
        assert.ok(result.bars[0].negative);
        assert.ok(result.bars[1].negative);
        assert.ok(!result.bars[2].negative);
    });

    it('scales bar heights proportional to count', () => {
        const result = computeHistogramLayout({
            bins: [
                { lower: 0, upper: 0.1, count: 100, negative: false },
                { lower: 0.1, upper: 0.2, count: 50, negative: false },
            ],
            time_unit: 'ns',
        }, 500, 400);
        assert.ok(result.bars[0].height > result.bars[1].height);
    });

    it('positions bars within chart area', () => {
        const w = 500, h = 400;
        const result = computeHistogramLayout({
            bins: [
                { lower: 0, upper: 0.1, count: 10, negative: false },
                { lower: 0.1, upper: 0.2, count: 20, negative: false },
            ],
            time_unit: 'ns',
        }, w, h);

        for (const bar of result.bars) {
            assert.ok(bar.x >= kLeftMargin, 'bar starts after left margin');
            assert.ok(bar.x + bar.width <= w - kRightMargin + 1,
                       'bar ends before right margin');
            assert.ok(bar.y >= kTopMargin, 'bar top after top margin');
            assert.ok(bar.y + bar.height <= h - kBottomMargin + 1,
                       'bar bottom before bottom margin');
        }
    });

    it('provides chart area bounds', () => {
        const result = computeHistogramLayout({
            bins: [{ lower: 0, upper: 0.1, count: 5, negative: false }],
            time_unit: 'ns',
        }, 500, 400);
        assert.ok(result.chartArea);
        assert.equal(result.chartArea.left, kLeftMargin);
        assert.equal(result.chartArea.right, 500 - kRightMargin);
        assert.equal(result.chartArea.top, kTopMargin);
        assert.equal(result.chartArea.bottom, 400 - kBottomMargin);
    });

    it('handles all-zero counts', () => {
        const result = computeHistogramLayout({
            bins: [
                { lower: 0, upper: 0.1, count: 0, negative: false },
                { lower: 0.1, upper: 0.2, count: 0, negative: false },
            ],
            time_unit: 'ns',
        }, 500, 400);
        assert.equal(result.bars.length, 2);
        for (const bar of result.bars) {
            assert.equal(bar.height, 0);
        }
    });

    it('returns empty for tiny canvas', () => {
        const result = computeHistogramLayout({
            bins: [{ lower: 0, upper: 0.1, count: 5, negative: false }],
        }, 50, 50);
        assert.equal(result.bars.length, 0);
    });

    it('provides yTicks for small counts', () => {
        const result = computeHistogramLayout({
            bins: [{ lower: 0, upper: 0.1, count: 7, negative: false }],
            time_unit: 'ns',
        }, 500, 400);
        assert.ok(result.yTicks.length > 0);
        assert.equal(result.yTicks[0], 0);
        assert.ok(result.yMax >= 7);
    });

    it('provides yTicks for large counts', () => {
        const result = computeHistogramLayout({
            bins: [{ lower: 0, upper: 0.1, count: 350, negative: false }],
            time_unit: 'ns',
        }, 500, 400);
        assert.ok(result.yMax >= 350);
        assert.ok(result.yTicks.length >= 2);
    });
});

describe('hitTestColumn', () => {
    // Build a two-bar layout: one tall bar, one very short bar.
    const layout = computeHistogramLayout({
        bins: [
            { lower: -0.1, upper: 0.0, count: 100, negative: true },
            { lower: 0.0, upper: 0.1, count: 2, negative: false },
        ],
        time_unit: 'ns',
    }, 500, 400);
    const { bars, chartArea } = layout;
    // Sanity: the second bar is much shorter than the first.
    assert.ok(bars[1].height < bars[0].height / 5);

    it('hits a bar by clicking within its rendered area', () => {
        const cx = bars[0].x + bars[0].width / 2;
        const cy = bars[0].y + bars[0].height / 2;
        assert.equal(hitTestColumn(bars, chartArea, cx, cy), bars[0]);
    });

    it('hits a short bar by clicking above it in the same column', () => {
        // Click in the middle of the column, well above the tiny bar.
        const cx = bars[1].x + bars[1].width / 2;
        const cy = chartArea.top + 5;  // near the top of the chart
        assert.equal(hitTestColumn(bars, chartArea, cx, cy), bars[1]);
    });

    it('returns null when clicking outside the chart area vertically', () => {
        const cx = bars[0].x + bars[0].width / 2;
        assert.equal(hitTestColumn(bars, chartArea, cx, chartArea.top - 1), null);
        assert.equal(hitTestColumn(bars, chartArea, cx, chartArea.bottom + 1), null);
    });

    it('returns null when clicking between bars (gap region)', () => {
        // The gap is between bar 0's right edge and bar 1's left edge.
        const cx = bars[0].x + bars[0].width + 1;  // in the gap
        const cy = (chartArea.top + chartArea.bottom) / 2;
        // Only null if the point is truly outside both bars' x ranges.
        const hit = hitTestColumn(bars, chartArea, cx, cy);
        if (cx < bars[1].x) {
            assert.equal(hit, null);
        }
    });

    it('returns null for null bars or chartArea', () => {
        assert.equal(hitTestColumn(null, chartArea, 100, 200), null);
        assert.equal(hitTestColumn(bars, null, 100, 200), null);
    });

    it('returns null when clicking left of all bars', () => {
        const cy = (chartArea.top + chartArea.bottom) / 2;
        assert.equal(hitTestColumn(bars, chartArea, bars[0].x - 5, cy), null);
    });
});

describe('ChartsWidget debug charts', () => {
    const gplChart = {
        name: 'GPL',
        x_label: 'iter',
        y_labels: ['hpwl'],
        points: [{ x: 5, ys: [42] }],
    };

    it('ignores histogram hover and click handlers while a debug chart is active', async () => {
        const { app, widget } = createWidget();
        widget._histogramData = {
            bins: [{ lower: 0, upper: 1, count: 7, negative: false }],
            time_unit: 'ns',
        };
        widget._bars = [{
            x: 0, y: 0, width: 160, height: 120, count: 7, lower: 0, upper: 1,
        }];
        widget._chartArea = { left: 0, right: 200, top: 0, bottom: 200 };
        widget._hoveredBar = widget._bars[0];
        widget._tooltip.style.display = 'block';

        widget.setDebugCharts([gplChart]);
        // Engine charts are on-demand: they populate the dropdown but do not
        // hijack the view.  Explicitly activate the generic chart.
        widget._activeDebugChart = 0;
        widget._render = () => {
            throw new Error('histogram render should not run in debug mode');
        };

        widget._handleHover({ clientX: 10, clientY: 10 });
        assert.equal(widget._hoveredBar, null);
        assert.equal(widget._tooltip.style.display, 'none');

        await widget._handleClick({ clientX: 10, clientY: 10 });
        assert.equal(
            app.requests.filter((req) => req.type === 'timing_report').length,
            0);
    });

    it('renders a single-point debug chart without NaN axis coordinates', () => {
        const { widget } = createWidget();
        widget.setDebugCharts([gplChart]);
        widget._activeDebugChart = 0;
        widget._syncView();  // fillText stub asserts finite coordinates
    });

    it('lists engine charts in the type dropdown', () => {
        const { widget } = createWidget();
        widget.setDebugCharts([gplChart]);
        const values = Array.from(widget._chartSelect.options, (o) => o.value);
        assert.ok(values.includes('gen:0'), 'generic chart is selectable');
        assert.ok(values.includes('setup'), 'built-in charts remain');
    });

    it('fetches engine charts on update (not only during debug pause)',
        async () => {
            const { app, widget } = createWidget({
                slack_histogram: { bins: [], time_unit: 'ns' },
                debug_charts: { charts: [gplChart] },
            });
            await widget.update();
            assert.equal(
                app.requests.filter((r) => r.type === 'debug_charts').length,
                1);
            assert.equal(widget._debugCharts.length, 1);
        });
});

describe('ChartsWidget slack bar drill-down', () => {
    const bar = {
        x: 0, y: 0, width: 160, height: 120, count: 7, lower: -20, upper: -10,
    };

    // Draws the histogram with the selects' filters, then puts `bar` up.
    async function showBar(widget) {
        await widget._fetchHistogram();
        widget._bars = [bar];
        widget._chartArea = { left: 0, right: 200, top: 0, bottom: 200 };
    }

    function populate(widget) {
        widget._populatePathGroups(['in2reg', 'reg2out', 'reg2reg']);
        widget._populateClocks(['clk_a', 'clk_b']);
    }

    function timingReports(app) {
        return app.requests.filter((r) => r.type === 'timing_report');
    }

    it('hands the timing widget the query its list was fetched with',
        async () => {
            const { app, widget } = createWidget();
            populate(widget);
            widget._clockSelect.value = 'clk_b';
            await showBar(widget);
            await widget._handleClick({ clientX: 50, clientY: 50 });
            const [shown] = app.shown;
            assert.equal(shown.tab, 'setup');
            assert.deepEqual(shown.query, {
                max_paths: 50, slack_min: -20, slack_max: -10,
                unconstrained: false, clock_name: 'clk_b',
                clock_mode: 'capture',
            });
        });

    it('asks for every path group and clock when none is selected',
        async () => {
            const { app, widget } = createWidget();
            populate(widget);
            await showBar(widget);
            await widget._handleClick({ clientX: 50, clientY: 50 });
            const [req] = timingReports(app);
            assert.equal(req.slack_min, -20);
            assert.equal(req.slack_max, -10);
            assert.equal('path_groups' in req, false);
            assert.equal('clock_name' in req, false);
        });

    it('keeps the histogram\'s path groups and clock', async () => {
        const { app, widget } = createWidget();
        populate(widget);
        for (const opt of widget._pathGroupSelect.options) {
            opt.selected = opt.value !== 'reg2out';
        }
        widget._clockSelect.value = 'clk_b';
        widget._clockModeSelect.value = 'launch';
        await showBar(widget);
        await widget._handleClick({ clientX: 50, clientY: 50 });
        const [req] = timingReports(app);
        assert.deepEqual(req.path_groups, ['in2reg', 'reg2reg']);
        assert.equal(req.clock_name, 'clk_b');
        assert.equal(req.clock_mode, 'launch');
        assert.equal(req.slack_min, -20);
        assert.equal(req.slack_max, -10);
    });

    it('keeps the drawn histogram\'s filters when the selects changed since',
        async () => {
            // A click before the refetch the change started returns, or
            // after it failed and the old bars stayed up.
            const { app, widget } = createWidget();
            populate(widget);
            widget._clockSelect.value = 'clk_b';
            await showBar(widget);
            widget._clockSelect.value = 'clk_a';
            widget._clockModeSelect.value = 'launch';
            for (const opt of widget._pathGroupSelect.options) {
                opt.selected = opt.value === 'reg2reg';
            }
            await widget._handleClick({ clientX: 50, clientY: 50 });
            const [req] = timingReports(app);
            assert.equal(req.clock_name, 'clk_b');
            assert.equal(req.clock_mode, 'capture');
            assert.equal('path_groups' in req, false);
        });

    // Slack histogram replies wait for `pending[i](data)`; the rest resolve.
    function holdHistogramReplies(app) {
        const pending = [];
        app.websocketManager.request = (msg) => {
            app.requests.push(msg);
            if (msg.type === 'slack_histogram') {
                return new Promise((resolve) => pending.push(resolve));
            }
            return Promise.resolve({ paths: [] });
        };
        return pending;
    }

    it('drills down into the drawn bars\' tab while another tab loads',
        async () => {
            const { app, widget } = createWidget();
            populate(widget);
            await showBar(widget);
            const pending = holdHistogramReplies(app);
            widget._currentTab = 'hold';
            const hold = widget._fetchHistogram();
            await widget._handleClick({ clientX: 50, clientY: 50 });
            const [req] = timingReports(app);
            assert.equal(req.is_setup, true);
            assert.equal(app.shown[0].tab, 'setup');
            pending[0]({ bins: [], time_unit: 'ns' });
            await hold;
        });

    it('keeps the latest request\'s histogram when replies cross',
        async () => {
            const { app, widget } = createWidget();
            populate(widget);
            const pending = holdHistogramReplies(app);
            widget._clockSelect.value = 'clk_a';
            const first = widget._fetchHistogram();
            widget._clockSelect.value = 'clk_b';
            const second = widget._fetchHistogram();
            const latest = { bins: [], time_unit: 'ns' };
            pending[1](latest);
            await second;
            pending[0]({ bins: [], time_unit: 'ns' });
            await first;
            assert.equal(widget._histogramData, latest);
            assert.deepEqual(widget._drawnHistogram,
                { tab: 'setup',
                  filters: { clock_name: 'clk_b', clock_mode: 'capture' } });
        });
});

describe('ChartsWidget net length', () => {
    const netLenResponse = {
        bins: [
            { lower: 0, upper: 5, count: 4 },
            { lower: 5, upper: 10, count: 9 },
        ],
        total_nets: 13,
        length_unit: 'µm',
    };

    it('requests net_length_histogram on the netlength type', async () => {
        const { app, widget } = createWidget({
            net_length_histogram: netLenResponse,
        });
        widget._selectTab('netlength');
        await widget.update();
        assert.ok(app.requests.some((r) => r.type === 'net_length_histogram'));
        assert.match(widget._statusLabel.textContent, /13 nets/);
    });

    it('double-click selects the nets in the bin', async () => {
        const { app, widget } = createWidget({
            net_length_histogram: netLenResponse,
        });
        app.showDbu = true;
        widget._selectTab('netlength');
        await widget.update();
        widget._bars = [{
            x: 0, y: 0, width: 160, height: 120, count: 9, lower: 5, upper: 10,
        }];
        widget._chartArea = { left: 0, right: 200, top: 0, bottom: 200 };
        await widget._handleDblClick({ clientX: 50, clientY: 50 });
        const sel = app.requests.find(
            (r) => r.type === 'select_net_length_bin');
        assert.ok(sel, 'select_net_length_bin is requested');
        assert.equal(sel.lower, 5);
        assert.equal(sel.upper, 10);
        assert.equal(sel.use_dbu, true);
    });
});

describe('buildChartCsv', () => {
    it('serializes a histogram with stacked series', () => {
        const csv = buildChartCsv('histogram', {
            bins: [{ lower: 0, upper: 1, count: 3 },
                   { lower: 1, upper: 2, count: 5 }],
            series: [{ name: 'grpA', counts: [1, 2] },
                     { name: 'grpB', counts: [2, 3] }],
        });
        const lines = csv.split('\n');
        assert.equal(lines[0], 'lower,upper,count,grpA,grpB');
        assert.equal(lines[1], '0,1,3,1,2');
        assert.equal(lines[2], '1,2,5,2,3');
    });

    it('serializes a line chart', () => {
        const csv = buildChartCsv('generic', {
            name: 'GPL', x_label: 'iter', y_labels: ['hpwl', 'ovf'],
            points: [{ x: 0, ys: [10, 1] }, { x: 1, ys: [8, 0.5] }],
        });
        const lines = csv.split('\n');
        assert.equal(lines[0], 'x,hpwl,ovf');
        assert.equal(lines[1], '0,10,1');
        assert.equal(lines[2], '1,8,0.5');
    });
});

describe('ChartsWidget fanout tab', () => {
    const fanoutResponse = {
        bins: [
            { lower: 0, upper: 1, count: 3 },
            { lower: 1, upper: 2, count: 12 },
            { lower: 2, upper: 3, count: 5 },
        ],
        total_nets: 20,
    };

    it('requests fanout_histogram with no slack filters', async () => {
        const { app, widget } = createWidget({
            fanout_histogram: fanoutResponse,
        });
        widget._selectTab('fanout');
        await widget.update();
        const fanoutReqs = app.requests.filter(
            (r) => r.type === 'fanout_histogram');
        assert.equal(fanoutReqs.length >= 1, true,
            'fanout_histogram is requested');
        // Filters should not be fetched on fanout tab.
        assert.equal(
            app.requests.filter((r) => r.type === 'chart_filters').length, 0);
        // Slack histogram should not be requested while on fanout tab.
        assert.equal(
            app.requests.filter((r) => r.type === 'slack_histogram').length, 0);
    });

    it('reports net count in the status label', async () => {
        const { widget } = createWidget({ fanout_histogram: fanoutResponse });
        widget._selectTab('fanout');
        await widget.update();
        assert.match(widget._statusLabel.textContent, /20 nets/);
    });

    it('does not invoke timing drilldown when a fanout bar is clicked',
        async () => {
            const { app, widget } = createWidget({
                fanout_histogram: fanoutResponse,
            });
            widget._selectTab('fanout');
            await widget.update();
            // Force a bar to exist and be hit.
            widget._bars = [{
                x: 0, y: 0, width: 160, height: 120,
                count: 12, lower: 1, upper: 2,
            }];
            widget._chartArea = { left: 0, right: 200, top: 0, bottom: 200 };
            await widget._handleClick({ clientX: 50, clientY: 50 });
            assert.equal(
                app.requests.filter((r) => r.type === 'timing_report').length,
                0);
        });

    it('forwards the Show DBU flag when selecting a fanout bin',
        async () => {
            const { app, widget } = createWidget({
                fanout_histogram: fanoutResponse,
            });
            app.showDbu = true;
            widget._selectTab('fanout');
            await widget.update();
            widget._bars = [{
                x: 0, y: 0, width: 160, height: 120,
                count: 12, lower: 1, upper: 2,
            }];
            widget._chartArea = { left: 0, right: 200, top: 0, bottom: 200 };
            await widget._handleDblClick({ clientX: 50, clientY: 50 });
            const sel = app.requests.find(
                (r) => r.type === 'select_fanout_bin');
            assert.ok(sel, 'select_fanout_bin is requested');
            assert.equal(sel.use_dbu, true);
        });

    it('discards a histogram response after the tab changes', async () => {
        // A request whose resolution we control, so we can switch tabs while
        // it is still in flight.
        let resolveReq;
        const requests = [];
        const app = {
            requests,
            websocketManager: {
                request(msg) {
                    requests.push(msg);
                    return new Promise((resolve) => { resolveReq = resolve; });
                },
            },
            focusComponent() {},
        };
        installCanvasStubs();
        const widget = new ChartsWidget(app, () => {});
        document.body.appendChild(widget.element);

        widget._currentTab = 'fanout';
        const pending = widget._fetchHistogram();
        // User switches back to Setup before the fanout response arrives.
        widget._currentTab = 'setup';
        resolveReq(fanoutResponse);
        await pending;

        // The stale fanout payload must not be adopted as the active data,
        // nor reported in the (now Setup) status label.
        assert.notEqual(widget._histogramData, fanoutResponse);
        assert.doesNotMatch(widget._statusLabel.textContent, /20 nets/);
    });
});

describe('ChartsWidget slack clock mode', () => {
    const responses = {
        chart_filters: { path_groups: ['a', 'b'], clocks: ['clk'] },
        slack_histogram: {
            bins: [{ lower: 0, upper: 1, count: 1, negative: false }],
            total_endpoints: 1,
            unconstrained_count: 0,
            time_unit: 'ns',
        },
    };
    const lastSlackRequest = (app) => app.requests
        .filter((r) => r.type === 'slack_histogram').at(-1);

    it('enables launch/capture only with a clock selected', async () => {
        const { widget } = createWidget(responses);
        await widget.update();
        assert.equal(widget._clockModeSelect.disabled, true);

        widget._clockSelect.value = 'clk';
        widget._clockSelect.dispatchEvent(new Event('change'));
        assert.equal(widget._clockModeSelect.disabled, false);
    });

    it('sends clock_mode with the selected clock', async () => {
        const { app, widget } = createWidget(responses);
        await widget.update();
        widget._clockSelect.value = 'clk';
        widget._clockModeSelect.value = 'launch';
        await widget._fetchHistogram();
        const req = lastSlackRequest(app);
        assert.equal(req.clock_name, 'clk');
        assert.equal(req.clock_mode, 'launch');
    });

    it('refetches with the mode the mode select changes to', async () => {
        const { app, widget } = createWidget(responses);
        await widget.update();
        widget._clockSelect.value = 'clk';
        widget._clockSelect.dispatchEvent(new Event('change'));
        widget._clockModeSelect.value = 'launch';
        widget._clockModeSelect.dispatchEvent(new Event('change'));
        const req = lastSlackRequest(app);
        assert.equal(req.clock_name, 'clk');
        assert.equal(req.clock_mode, 'launch');
    });

    it('disables the mode when a refresh drops the selected clock',
        async () => {
            const { widget } = createWidget(responses);
            await widget.update();
            widget._clockSelect.value = 'clk';
            widget._clockSelect.dispatchEvent(new Event('change'));

            widget._populateClocks(['clk', 'other']);
            assert.equal(widget._clockModeSelect.disabled, false);

            widget._populateClocks(['other']);
            assert.equal(widget._clockSelect.value, '');
            assert.equal(widget._clockModeSelect.disabled, true);
        });

    it('sends no clock filter when no clock is selected', async () => {
        const { app, widget } = createWidget(responses);
        await widget.update();
        const req = lastSlackRequest(app);
        assert.equal('clock_name' in req, false);
        assert.equal('clock_mode' in req, false);
    });
});

describe('ChartsWidget slack tooltip', () => {
    function hoverBar(histogramData) {
        const { widget } = createWidget();
        widget._histogramData = histogramData;
        widget._bars = [{
            x: 0, y: 0, width: 160, height: 120, count: 4, lower: 0, upper: 1,
        }];
        widget._chartArea = { left: 0, right: 200, top: 0, bottom: 200 };
        widget._render = () => {};
        widget._handleHover({ clientX: 10, clientY: 10 });
        return widget._tooltip.textContent;
    }

    it('breaks a stacked bar down by path group', () => {
        const text = hoverBar({
            bins: [{ lower: 0, upper: 1, count: 4, negative: false }],
            series: [{ name: 'a', counts: [3] }, { name: 'b', counts: [1] }],
            time_unit: 'ns',
        });
        assert.match(text, /Endpoints: 4/);
        assert.match(text, /a: 3 \(75\.0 %\)/);
        assert.match(text, /b: 1 \(25\.0 %\)/);
    });

    it('names an unnamed group like the legend does', () => {
        const text = hoverBar({
            bins: [{ lower: 0, upper: 1, count: 4, negative: false }],
            series: [{ name: '', counts: [3] }, { name: 'b', counts: [1] }],
            time_unit: 'ns',
        });
        assert.match(text, /group 0: 3 \(75\.0 %\)/);
    });

    it('has no breakdown without stacked series', () => {
        const text = hoverBar({
            bins: [{ lower: 0, upper: 1, count: 4, negative: false }],
            time_unit: 'ns',
        });
        assert.match(text, /Endpoints: 4\nSlack:/);
    });
});

describe('slackAxisTitle', () => {
    it('is the unit alone without clocks', () => {
        assert.deepEqual(slackAxisTitle('ps', []), ['Slack [ps]']);
        assert.deepEqual(slackAxisTitle('ps', undefined), ['Slack [ps]']);
    });

    it('names each clock with its period, as Qt does', () => {
        assert.deepEqual(
            slackAxisTitle('ps', [{ name: 'clock', period: 473 }]),
            ['Slack [ps], Clocks: clock 473']);
        assert.deepEqual(
            slackAxisTitle('ns', [{ name: 'clk', period: 0.47312 }]),
            ['Slack [ns], Clocks: clk 0.473']);
    });

    it('wraps two clocks on the first line, three after', () => {
        const clocks = ['a', 'b', 'c', 'd', 'e'].map(
            (name, i) => ({ name, period: 100 * (i + 1) }));
        assert.deepEqual(slackAxisTitle('ps', clocks), [
            'Slack [ps], Clocks: a 100, b 200',
            'c 300, d 400, e 500',
        ]);
    });

    it('says how many clocks it leaves out past the last line', () => {
        const clocks = Array.from({ length: 9 },
            (_, i) => ({ name: `c${i}`, period: 1000 }));
        const lines = slackAxisTitle('ps', clocks);
        assert.equal(lines.length, 2);
        assert.equal(lines[0], 'Slack [ps], Clocks: c0 1000, c1 1000');
        assert.equal(lines[1], '… and 7 more clocks');
    });
});

// The tab loads the selected chart the first time it is on screen, the way
// the Hierarchy tab and Qt's browser do, instead of waiting for Update.
describe('ChartsWidget loads on first show', () => {
    function createShownWidget(app) {
        installCanvasStubs();
        const container = Object.assign(new EventEmitter(), {
            element: document.createElement('div'),
        });
        const widget = new ChartsWidget(app, () => {}, container);
        return { container, widget };
    }

    const count = (app, type) =>
        app.requests.filter(m => m.type === type).length;

    it('loads the selected chart once', async () => {
        const app = createWidgetApp({
            slack_histogram: { bins: [], total_endpoints: 0 },
        });
        const { container } = createShownWidget(app);
        assert.equal(count(app, 'slack_histogram'), 0, 'not before a show');

        container.fire('show');
        await waitForMicrotasks();
        assert.equal(count(app, 'chart_filters'), 1);
        assert.equal(count(app, 'slack_histogram'), 1);

        // The layout fires 'show' again whenever the tab is re-activated.
        container.fire('show');
        await waitForMicrotasks();
        assert.equal(count(app, 'slack_histogram'), 1);
    });

    // A busy server (a startup script still running) answers with an error;
    // the next show tries again rather than leaving the chart empty.
    it('retries on the next show after a failed load', async () => {
        const app = createWidgetApp();
        let fail = true;
        const request = app.websocketManager.request;
        app.websocketManager.request = (msg) => {
            if (fail && msg.type === 'slack_histogram') {
                app.requests.push(msg);
                return Promise.reject(new Error('busy'));
            }
            return request(msg);
        };
        const { container } = createShownWidget(app);

        container.fire('show');
        await waitForMicrotasks();
        assert.equal(count(app, 'slack_histogram'), 1);

        fail = false;
        container.fire('show');
        await waitForMicrotasks();
        assert.equal(count(app, 'slack_histogram'), 2);

        container.fire('show');
        await waitForMicrotasks();
        assert.equal(count(app, 'slack_histogram'), 2, 'loaded now');
    });

    it('says it is loading, then that there is no data', async () => {
        const app = createWidgetApp();
        let reply;
        const request = app.websocketManager.request;
        app.websocketManager.request = (msg) => (msg.type === 'slack_histogram'
            ? new Promise(r => { reply = r; })
            : request(msg));
        const { container, widget } = createShownWidget(app);
        const drawn = [];
        widget._ctx.fillText = (text) => drawn.push(text);

        container.fire('show');
        await waitForMicrotasks();
        assert.equal(drawn.at(-1), 'Loading histogram...');

        reply({ bins: [], total_endpoints: 0 });
        await waitForMicrotasks();
        assert.equal(drawn.at(-1), 'No histogram data available');
    });

    // A chart picked while the show's load is out starts a second load; the
    // first one ending must not hand the button back, or ask for Update.
    it('keeps loading until the last update ends', async () => {
        const app = createWidgetApp();
        const replies = {};
        const request = app.websocketManager.request;
        app.websocketManager.request = (msg) => (msg.type.endsWith('_histogram')
            ? new Promise(r => { replies[msg.type] = r; })
            : request(msg));
        const { container, widget } = createShownWidget(app);
        const drawn = [];
        widget._ctx.fillText = (text) => drawn.push(text);

        container.fire('show');
        await waitForMicrotasks();
        widget._chartSelect.value = 'fanout';
        widget._chartSelect.dispatchEvent(new window.Event('change'));
        await waitForMicrotasks();

        replies.slack_histogram({ bins: [], total_endpoints: 0 });
        await waitForMicrotasks();
        assert.equal(widget._updateBtn.disabled, true);
        assert.equal(drawn.at(-1), 'Loading histogram...');

        replies.fanout_histogram({ bins: [], total_nets: 0 });
        await waitForMicrotasks();
        assert.equal(widget._updateBtn.disabled, false);
        assert.equal(drawn.at(-1), 'No histogram data available');
    });

    // The show's load is still waiting for the slack filters when another
    // chart is picked: it stops there rather than ask for that chart again.
    it('asks once for a chart picked during the filters', async () => {
        const app = createWidgetApp();
        let filters;
        const request = app.websocketManager.request;
        app.websocketManager.request = (msg) => {
            if (msg.type !== 'chart_filters') {
                return request(msg);
            }
            return new Promise(r => { filters = r; });
        };
        const { container, widget } = createShownWidget(app);

        container.fire('show');
        await waitForMicrotasks();
        widget._chartSelect.value = 'fanout';
        widget._chartSelect.dispatchEvent(new window.Event('change'));
        await waitForMicrotasks();
        assert.equal(count(app, 'fanout_histogram'), 1);

        filters({ path_groups: [], clocks: [] });
        await waitForMicrotasks();
        assert.equal(count(app, 'fanout_histogram'), 1);
        assert.equal(count(app, 'slack_histogram'), 0);
    });

    // A report's Charts tab can be the one shown at start: the show and the
    // up-front static load are one load.
    it('loads once in static mode when shown at start', async () => {
        const app = createWidgetApp();
        app.websocketManager.isStaticMode = true;
        const { container } = createShownWidget(app);
        container.fire('show');
        await waitForMicrotasks();
        assert.equal(count(app, 'slack_histogram'), 1);
    });

    it('waits for the socket before loading', async () => {
        const app = createWidgetApp();
        let open;
        app.websocketManager.readyPromise = new Promise(r => { open = r; });
        const { container } = createShownWidget(app);

        container.fire('show');
        await waitForMicrotasks();
        assert.equal(app.requests.length, 0, 'nothing before the socket');

        open();
        await waitForMicrotasks();
        assert.equal(count(app, 'slack_histogram'), 1);
    });

    it('loads nothing without a container to show it', async () => {
        const { app } = createWidget();
        await waitForMicrotasks();
        assert.equal(app.requests.length, 0);
    });
});

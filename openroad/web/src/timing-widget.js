// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors
// @ts-nocheck

// Timing report widget — path summary + detail tables.

import {
    ColumnWidths, isStaticMode, makeResizableHeaders, tclQuote, withBusyCursor,
} from './ui-utils.js';

// Qt's "From Start to End" command, plus the flags report_checks needs to find
// the same path: `-path_delay min` for hold, `-unconstrained` when the table
// lists unconstrained paths.
export function reportChecksFromStartToEnd(
    path, { hold = false, unconstrained = false } = {}) {
    return `report_checks -from ${tclQuote(path.start_pin)}`
        + ` -to ${tclQuote(path.end_pin)}`
        + (hold ? ' -path_delay min' : '')
        + (unconstrained ? ' -unconstrained' : '');
}

// The rows a path's detail table shows, as the Qt GUI's "Expand clock"
// setting does.  Collapsed (the default), the clock network -- every clock
// node after the source, up to the register's clock pin -- is one "clock
// network delay" row: its time the arrival at the clock pin, its delay the
// network's insertion.  Each row is { node, summary }: `node` the index of
// the path node it stands for (for the summary, the clock pin, which a click
// highlights).
export function detailRows(nodes, expandClock) {
    let clkEnd = -1;
    while (clkEnd + 1 < nodes.length && nodes[clkEnd + 1].clk) clkEnd++;
    const all = nodes.map((_, i) => ({ node: i, summary: false }));
    if (expandClock || clkEnd < 1) return all;
    return [all[0], { node: clkEnd, summary: true }, ...all.slice(clkEnd + 1)];
}

// The report options of a plain Update; a histogram drill-down narrows them.
const kDefaultReportOptions = { max_paths: 100, unconstrained: false };

export class TimingWidget {
    constructor(app, redrawAllLayers, refreshOverlay) {
        this._app = app;
        this._redrawAllLayers = redrawAllLayers;
        this._refreshOverlay = refreshOverlay || redrawAllLayers;

        this._currentTab = 'setup';
        this._setupPaths = [];
        this._holdPaths = [];
        this._pathColumns = new ColumnWidths();
        this._detailColumns = new ColumnWidths();
        this._selectedPathIndex = -1;
        this._detailTab = 'data';
        this._selectedDetailIndex = -1;
        // app.selectionToken when a path row was last picked (_coneTarget).
        this._rowSelectionToken = null;
        // Default to sorting by slack, matching the Qt GUI.
        this._sortCol = 'slack';
        this._sortAscending = true;
        // Options that produced the path indices currently shown in the table.
        // These deliberately change only when a complete report is committed.
        this._reportOptions = {
            setup: { ...kDefaultReportOptions },
            hold: { ...kDefaultReportOptions },
        };
        this._updateGeneration = 0;

        this._build();
    }

    _build() {
        const el = document.createElement('div');
        el.className = 'timing-widget';

        // --- Toolbar ---
        const toolbar = document.createElement('div');
        toolbar.className = 'timing-toolbar';

        this._updateBtn = document.createElement('button');
        this._updateBtn.className = 'or-btn';
        this._updateBtn.textContent = 'Update';
        if (isStaticMode(this._app)) {
            this._updateBtn.style.display = 'none';
        }

        this._pathCountLabel = document.createElement('span');
        this._pathCountLabel.className = 'timing-path-count';

        // Mirrors the Qt timing dialog for designs without SDC constraints.
        this._unconstrainedBox = document.createElement('input');
        this._unconstrainedBox.type = 'checkbox';
        const unconstrainedLabel = document.createElement('label');
        unconstrainedLabel.className = 'timing-unconstrained';
        unconstrainedLabel.title =
            'Include paths that have no timing constraint.\n' +
            'Designs without an SDC report no paths otherwise.';
        unconstrainedLabel.appendChild(this._unconstrainedBox);
        unconstrainedLabel.appendChild(
            document.createTextNode('Unconstrained'));
        if (isStaticMode(this._app)) {
            // Static reports cannot re-query timing data.
            unconstrainedLabel.style.display = 'none';
        }

        // Qt's "Expand clock": off, each path's clock network is one row.
        this._expandClock = false;
        const expandLabel = document.createElement('label');
        expandLabel.className = 'timing-expand-clock';
        this._expandClockBox = document.createElement('input');
        this._expandClockBox.type = 'checkbox';
        this._expandClockBox.addEventListener('change', () => {
            this._expandClock = this._expandClockBox.checked;
            this._renderDetailTable();
        });
        expandLabel.appendChild(this._expandClockBox);
        expandLabel.appendChild(document.createTextNode(' Expand clock'));

        toolbar.appendChild(this._updateBtn);
        toolbar.appendChild(unconstrainedLabel);
        toolbar.appendChild(expandLabel);
        toolbar.appendChild(this._pathCountLabel);
        el.appendChild(toolbar);

        // --- Timing cone panel (fanin/fanout overlay on the layout) ---
        el.appendChild(this._buildConePanel());

        // --- Setup/Hold Tab Bar ---
        const tabBar = document.createElement('div');
        tabBar.className = 'timing-tab-bar';

        this._setupTab = this._makeTab('Setup', true);
        this._holdTab = this._makeTab('Hold', false);
        tabBar.appendChild(this._setupTab);
        tabBar.appendChild(this._holdTab);
        el.appendChild(tabBar);

        // --- Path listing table ---
        this._pathTableContainer = document.createElement('div');
        this._pathTableContainer.className = 'timing-path-table-container';
        this._pathTable = document.createElement('table');
        this._pathTable.className = 'timing-table';
        this._pathTableContainer.appendChild(this._pathTable);
        el.appendChild(this._pathTableContainer);

        // --- Detail Tab Bar ---
        const detailTabBar = document.createElement('div');
        detailTabBar.className = 'timing-tab-bar';
        this._dataTab = this._makeTab('Data Path', true);
        this._captureTab = this._makeTab('Capture Path', false);
        detailTabBar.appendChild(this._dataTab);
        detailTabBar.appendChild(this._captureTab);
        el.appendChild(detailTabBar);

        // --- Detail table ---
        this._detailTableContainer = document.createElement('div');
        this._detailTableContainer.className = 'timing-detail-table-container';
        this._detailTable = document.createElement('table');
        this._detailTable.className = 'timing-table';
        this._detailTableContainer.appendChild(this._detailTable);
        el.appendChild(this._detailTableContainer);

        // Column-header tooltip (custom div, like the charts/clock-tree
        // tooltips, rather than the easy-to-miss native title tooltip).
        this._headerTooltip = document.createElement('div');
        this._headerTooltip.className = 'or-tooltip or-tooltip-fixed';
        el.appendChild(this._headerTooltip);

        this.element = el;

        this._bindEvents();

        if (isStaticMode(this._app)) {
            setTimeout(() => this.update(), 0);
        }
    }

    _makeTab(label, active) {
        const btn = document.createElement('button');
        btn.className = 'timing-tab' + (active ? ' active' : '');
        btn.textContent = label;
        return btn;
    }

    _bindEvents() {
        // Tab switching
        this._setupTab.addEventListener('click', () => {
            this._currentTab = 'setup';
            this._setupTab.classList.add('active');
            this._holdTab.classList.remove('active');
            this._selectedPathIndex = -1;
            this._renderPathTable();
            this._renderDetailTable();
            this._clearTimingHighlight();
        });
        this._holdTab.addEventListener('click', () => {
            this._currentTab = 'hold';
            this._holdTab.classList.add('active');
            this._setupTab.classList.remove('active');
            this._selectedPathIndex = -1;
            this._renderPathTable();
            this._renderDetailTable();
            this._clearTimingHighlight();
        });
        this._dataTab.addEventListener('click', () => {
            this._detailTab = 'data';
            this._dataTab.classList.add('active');
            this._captureTab.classList.remove('active');
            this._renderDetailTable();
            this._refreshSchematicForDetailTab();
        });
        this._captureTab.addEventListener('click', () => {
            this._detailTab = 'capture';
            this._captureTab.classList.add('active');
            this._dataTab.classList.remove('active');
            this._renderDetailTable();
            this._refreshSchematicForDetailTab();
        });

        // Fetch paths
        this._updateBtn.addEventListener('click', () => this.update());
        this._unconstrainedBox.addEventListener('change', () => this.update());

        // Keyboard navigation — path table
        this._pathTableContainer.setAttribute('tabindex', '0');
        this._pathTableContainer.style.outline = 'none';
        this._pathTableContainer.addEventListener('keydown', (e) => {
            if (e.key === 'ArrowDown') {
                e.preventDefault();
                const rows = this._pathTable.querySelectorAll('tbody tr');
                if (this._selectedPathIndex < rows.length - 1) {
                    this._selectPathRow(this._selectedPathIndex + 1);
                }
            } else if (e.key === 'ArrowUp') {
                e.preventDefault();
                if (this._selectedPathIndex > 0) {
                    this._selectPathRow(this._selectedPathIndex - 1);
                }
            }
        });

        // Keyboard navigation — detail table
        this._detailTableContainer.setAttribute('tabindex', '0');
        this._detailTableContainer.style.outline = 'none';
        this._detailTableContainer.addEventListener('keydown', (e) => {
            if (e.key === 'ArrowDown') {
                e.preventDefault();
                const rows = this._detailTable.querySelectorAll('tbody tr');
                if (this._selectedDetailIndex < rows.length - 1) {
                    this._selectDetailRow(this._selectedDetailIndex + 1);
                }
            } else if (e.key === 'ArrowUp') {
                e.preventDefault();
                if (this._selectedDetailIndex > 0) {
                    this._selectDetailRow(this._selectedDetailIndex - 1);
                }
            }
        });
    }

    // Build the timing-cone control panel.  Web-GUI additions over the Qt
    // GUI: an interactive per-direction depth limit, a slack↔depth color
    // toggle, and (via main.js) schematic cross-highlight.
    _buildConePanel() {
        const panel = document.createElement('div');
        panel.className = 'timing-cone-panel';

        const title = document.createElement('span');
        title.className = 'timing-cone-title';
        title.textContent = 'Timing cone:';
        panel.appendChild(title);

        const mkCheckbox = (id, text, checked = false) => {
            const input = document.createElement('input');
            input.type = 'checkbox';
            input.id = id;
            input.checked = checked;
            const lbl = document.createElement('label');
            lbl.htmlFor = id;
            lbl.textContent = text;
            return { input, lbl };
        };

        const fanin = mkCheckbox('cone-fanin', 'Fanin', true);
        const fanout = mkCheckbox('cone-fanout', 'Fanout', true);
        this._coneFanin = fanin.input;
        this._coneFanout = fanout.input;
        panel.append(fanin.input, fanin.lbl, fanout.input, fanout.lbl);

        // Depth limits (0 = unlimited, matching the Qt GUI's behaviour).
        const mkDepth = (label) => {
            const lbl = document.createElement('label');
            lbl.className = 'timing-cone-depth-label';
            lbl.textContent = label;
            const input = document.createElement('input');
            input.type = 'number';
            input.min = '0';
            input.value = '0';
            input.className = 'timing-cone-depth';
            input.title = '0 = unlimited';
            lbl.appendChild(input);
            return { lbl, input };
        };
        const fi = mkDepth('in≤');
        const fo = mkDepth('out≤');
        this._coneFaninDepth = fi.input;
        this._coneFanoutDepth = fo.input;
        panel.append(fi.lbl, fo.lbl);

        // Color mode: slack (Qt parity) or logic depth (Web-only).
        this._coneColorMode = document.createElement('select');
        this._coneColorMode.className = 'timing-cone-colormode';
        for (const [val, text] of [['slack', 'by slack'], ['depth', 'by depth']]) {
            const opt = document.createElement('option');
            opt.value = val;
            opt.textContent = text;
            this._coneColorMode.appendChild(opt);
        }
        panel.appendChild(this._coneColorMode);

        // Sync the schematic cone view for the same target (Web-only).
        const sync = mkCheckbox('cone-sync-schematic', 'Sync schematic');
        this._coneSyncSchematic = sync.input;
        panel.append(sync.input, sync.lbl);

        this._coneApplyBtn = document.createElement('button');
        this._coneApplyBtn.className = 'or-btn';
        this._coneApplyBtn.textContent = 'Cone';
        this._coneApplyBtn.title = 'Show the timing cone for the selected path pin or instance';
        this._coneClearBtn = document.createElement('button');
        this._coneClearBtn.className = 'or-btn';
        this._coneClearBtn.textContent = 'Clear';
        panel.append(this._coneApplyBtn, this._coneClearBtn);

        this._coneStatus = document.createElement('span');
        this._coneStatus.className = 'timing-cone-status';
        panel.appendChild(this._coneStatus);

        this._coneApplyBtn.addEventListener('click', () => this._applyCone());
        this._coneClearBtn.addEventListener('click', () => this._clearCone());

        return panel;
    }

    // The cone target: the pin of the path row picked last, unless any selection
    // (layout, Inspector, Charts…) came after it; else the selected instance.
    // The backend prefers pin_name and falls back to inst_name.
    _coneTarget() {
        const row = this._detailRows?.[this._selectedDetailIndex];
        const node = row && this._detailNodes[row.node];
        const inst = this._app.selectedInstanceName || '';
        if (node?.pin && this._app.selectionToken === this._rowSelectionToken) {
            // A port's inst is empty; its name alone can't tell (3DBlox
            // prefixes a chiplet port with its chip-inst).
            return { pin: node.pin, inst: node.inst || '' };
        }
        return { pin: '', inst };
    }

    async _applyCone() {
        const fanin = this._coneFanin.checked;
        const fanout = this._coneFanout.checked;
        if (!fanin && !fanout) {
            this._coneStatus.textContent = 'select fanin and/or fanout';
            return;
        }
        const { pin, inst } = this._coneTarget();
        if (!pin && !inst) {
            this._coneStatus.textContent = 'select an instance or a path pin first';
            return;
        }
        const req = {
            type: 'timing_cone',
            fanin,
            fanout,
            fanin_depth: Math.max(0, parseInt(this._coneFaninDepth.value, 10) || 0),
            fanout_depth: Math.max(0, parseInt(this._coneFanoutDepth.value, 10) || 0),
            color_mode: this._coneColorMode.value,
            inst_name: inst,
        };
        if (pin) req.pin_name = pin;
        this._coneApplyBtn.disabled = true;
        this._coneStatus.textContent = 'computing…';
        try {
            const res = await this._app.websocketManager.request(req);
            this._refreshOverlay();
            this._renderConeStatus(res);
            if (this._coneSyncSchematic.checked && inst) {
                // Web-only: mirror the cone in the schematic SVG view.
                // Carry the direction flags too: the schematic has no notion
                // of a disabled direction, so without them an unchecked
                // Fanin/Fanout still expands there.  Depths keep this
                // widget's "0 = unlimited" meaning; syncCone translates.
                document.dispatchEvent(new CustomEvent('openroad-cone-sync', {
                    detail: {
                        inst_name: inst,
                        fanin: req.fanin,
                        fanout: req.fanout,
                        fanin_depth: req.fanin_depth,
                        fanout_depth: req.fanout_depth,
                    },
                }));
            }
        } catch (e) {
            this._coneStatus.textContent = 'cone error: ' + (e.message || e);
        }
        this._coneApplyBtn.disabled = false;
    }

    _renderConeStatus(res) {
        if (!res) {
            this._coneStatus.textContent = '';
            return;
        }
        const n = res.node_count || 0;
        if (n === 0) {
            this._coneStatus.textContent = 'empty cone';
            return;
        }
        let txt = n + ' pins';
        if (res.color_mode === 'depth') {
            txt += `, depth ±${res.max_depth}`;
        } else if (res.constrained) {
            const unit = res.time_unit || '';
            txt += `, slack ${fmtTime(res.min_slack)}…${fmtTime(res.max_slack)}${unit}`;
        } else {
            txt += ', unconstrained';
        }
        this._coneStatus.textContent = txt;
    }

    _clearCone() {
        this._app.websocketManager.request({ type: 'timing_cone', clear: true })
            .then(() => this._refreshOverlay());
        this._coneStatus.textContent = '';
    }

    showPaths(tab, paths, reportOptions = {}) {
        // Histogram drill-down supplies constrained paths and replaces only
        // one side. Keep the other side's report options with its path list.
        ++this._updateGeneration;
        this._updateBtn.disabled = false;
        this._updateBtn.textContent = 'Update';
        this._reportOptions[tab] = { ...kDefaultReportOptions, ...reportOptions };
        this._currentTab = tab;
        // Copy so sorting never reorders the caller's array.
        if (tab === 'setup') {
            this._setupPaths = [...paths];
            this._setupTab.classList.add('active');
            this._holdTab.classList.remove('active');
        } else {
            this._holdPaths = [...paths];
            this._holdTab.classList.add('active');
            this._setupTab.classList.remove('active');
        }
        this._applySort();
        this._resetColumnWidths();
        this._selectedPathIndex = -1;
        this._pathCountLabel.textContent = paths.length + ' paths';
        this._renderPathTable();
        this._renderDetailTable();
        this._clearTimingHighlight();
    }

    // New paths: both tables measure their columns afresh.
    _resetColumnWidths() {
        this._pathColumns.reset();
        this._detailColumns.reset();
    }

    async update() {
        const generation = ++this._updateGeneration;
        this._updateBtn.disabled = true;
        this._updateBtn.textContent = 'Loading...';
        const reportOptions = {
            ...kDefaultReportOptions,
            unconstrained: this._unconstrainedBox.checked,
        };
        try {
            const [setupData, holdData] = await withBusyCursor(
                () => Promise.all([
                    this._app.websocketManager.request({ type: 'timing_report', is_setup: true, ...reportOptions }),
                    this._app.websocketManager.request({ type: 'timing_report', is_setup: false, ...reportOptions }),
                ]));
            if (generation !== this._updateGeneration) {
                return false;
            }
            // Copy the arrays: in static mode the response is a shared
            // cached object whose path order must keep matching the
            // server-side overlay indices, so it must not be sorted.
            this._setupPaths = [...(setupData.paths || [])];
            this._holdPaths = [...(holdData.paths || [])];
            this._reportOptions = {
                setup: { ...reportOptions },
                hold: { ...reportOptions },
            };
            this._applySort();
            this._resetColumnWidths();
            this._selectedPathIndex = -1;
            this._renderPathTable();
            this._renderDetailTable();
            this._clearTimingHighlight();
            return true;
        } catch (e) {
            if (generation === this._updateGeneration) {
                console.error('Timing fetch failed:', e);
            }
            return false;
        } finally {
            if (generation === this._updateGeneration) {
                this._updateBtn.disabled = false;
                this._updateBtn.textContent = 'Update';
            }
        }
    }

    // Sort both path lists by the current sort column/order. Paths are
    // tagged with their server-side index first so timing_highlight
    // requests keep mapping to the right path after reordering.
    _applySort() {
        for (const paths of [this._setupPaths, this._holdPaths]) {
            paths.forEach((p, i) => {
                if (p._originalIndex === undefined) p._originalIndex = i;
            });
            const dir = this._sortAscending ? 1 : -1;
            const key = this._sortCol;
            paths.sort((a, b) => {
                const va = a[key];
                const vb = b[key];
                const cmp = (typeof va === 'number' && typeof vb === 'number') ?
                    va - vb :
                    String(va).localeCompare(String(vb));
                return dir * cmp;
            });
        }
    }

    _showHeaderTooltip(e, text) {
        if (e.buttons !== 0) {
            // Mid-drag (e.g. a column resize); don't show a tooltip.
            this._hideHeaderTooltip();
            return;
        }
        const tip = this._headerTooltip;
        tip.textContent = text;
        tip.style.display = 'block';
        // position: fixed — viewport coordinates, offset from the cursor
        // and clamped so the tooltip stays inside the viewport.
        const left = Math.min(e.clientX + 12,
                              window.innerWidth - tip.offsetWidth - 8);
        tip.style.left = Math.max(0, left) + 'px';
        tip.style.top = (e.clientY + 14) + 'px';
    }

    _hideHeaderTooltip() {
        this._headerTooltip.style.display = 'none';
    }

    _sortBy(key) {
        if (this._sortCol === key) {
            this._sortAscending = !this._sortAscending;
        } else {
            this._sortCol = key;
            this._sortAscending = true;
        }
        this._applySort();
        this._selectedPathIndex = -1;
        this._renderPathTable();
        this._renderDetailTable();
        this._clearTimingHighlight();
    }

    _clearTimingHighlight() {
        this._showPathOnSchematic(null);
        this._app.websocketManager.request({ type: 'timing_highlight', path_index: -1 })
            .then(() => this._refreshOverlay());
    }

    // Keep the schematic aligned with the detail table's visible path leg.
    _showPathOnSchematic(path) {
        const schematic = this._app.schematicWidget;
        if (schematic) {
            const nodes = path
                ? (this._detailTab === 'data' ? path.data_nodes : path.capture_nodes)
                : [];
            schematic.showTimingPath(path || null, nodes);
        }
    }

    // Follow detail-tab switches between data and capture paths.
    _refreshSchematicForDetailTab() {
        const paths = this._currentTab === 'setup' ? this._setupPaths : this._holdPaths;
        const path = paths[this._selectedPathIndex];
        if (path) {
            this._showPathOnSchematic(path);
        }
    }

    _selectPathRow(idx) {
        const rows = this._pathTable.querySelectorAll('tbody tr');
        if (idx < 0 || idx >= rows.length) return;
        this._selectedPathIndex = idx;
        for (const row of rows) row.classList.remove('selected');
        rows[idx].classList.add('selected');
        rows[idx].scrollIntoView({ block: 'nearest' });
        this._pathTableContainer.focus();
        this._renderDetailTable();
        const paths = this._currentTab === 'setup' ? this._setupPaths : this._holdPaths;
        this._showPathOnSchematic(paths[idx]);
        this._app.websocketManager.request(this._highlightRequest(paths[idx], idx))
            .then(() => this._refreshOverlay())
            .catch(err => console.error('timing_highlight error:', err));
    }

    // A timing_highlight request for the path at `idx` in the current table.
    // The server reruns the report with the table's options and matches the
    // path by pins and clocks (a register two clocks capture has a path per
    // clock with the same pins); static mode still uses path_index.
    _highlightRequest(path, idx, extra = {}) {
        return {
            type: 'timing_highlight',
            // Use _originalIndex when paths were filtered (e.g. by histogram
            // column click in static mode) so the overlay lookup matches.
            path_index: path?._originalIndex ?? idx,
            is_setup: this._currentTab === 'setup',
            ...this._reportOptions[this._currentTab],
            start_pin: path?.start_pin ?? '',
            end_pin: path?.end_pin ?? '',
            start_clk: path?.start_clk ?? '',
            end_clk: path?.end_clk ?? '',
            ...extra,
        };
    }

    _renderPathTable() {
        // The hovered header may be replaced by the re-render, in which
        // case its mouseleave never fires; hide the tooltip explicitly.
        this._hideHeaderTooltip();

        const paths = this._currentTab === 'setup' ? this._setupPaths : this._holdPaths;
        this._pathCountLabel.textContent = paths.length + ' paths';

        this._pathTable.innerHTML = '';

        const thead = document.createElement('thead');
        const hr = document.createElement('tr');
        for (const col of TimingWidget.PATH_COLS) {
            const th = document.createElement('th');
            th.classList.add('sortable');
            if (col.num) th.classList.add('num');
            th.textContent = col.label +
                (col.key === this._sortCol ? (this._sortAscending ? ' ▲' : ' ▼') : '');
            if (col.tooltip) {
                th.addEventListener('mousemove',
                    (e) => this._showHeaderTooltip(e, col.tooltip));
                th.addEventListener('mouseleave',
                    () => this._hideHeaderTooltip());
            }
            th.addEventListener('click', () => this._sortBy(col.key));
            hr.appendChild(th);
        }
        thead.appendChild(hr);
        this._pathTable.appendChild(thead);

        const tbody = document.createElement('tbody');
        // Scale for the slack bars: the largest magnitude in the table, so a
        // bar reads as "how bad relative to the worst path shown".  Guard the
        // zero case so a table of exactly-zero slacks does not divide by it,
        // and skip the infinite slack of an unconstrained path, which would
        // shrink every finite bar to nothing.
        const worstSlack = paths.reduce((m, p) => {
            const slack = Number(p.slack);
            return Number.isFinite(slack) ? Math.max(m, Math.abs(slack)) : m;
        }, 0);
        const live = !isStaticMode(this._app);
        paths.forEach((p, idx) => {
            const tr = document.createElement('tr');
            if (idx === this._selectedPathIndex) tr.classList.add('selected');
            for (const col of TimingWidget.PATH_COLS) {
                const td = document.createElement('td');
                const v = p[col.key];
                td.textContent = col.time ? fmtTime(v) : v;
                if (col.num) td.classList.add('num');
                if (col.key === 'slack') {
                    const slack = Number(p.slack);
                    if (slack < 0) td.classList.add('slack-negative');
                    if (Number.isFinite(slack) && worstSlack > 0) {
                        td.classList.add('slack-cell',
                                         slack < 0 ? 'slack-under' : 'slack-over');
                        td.style.setProperty(
                            '--slack-frac',
                            String(Math.abs(slack) / worstSlack));
                    }
                }
                tr.appendChild(td);
            }
            tr.style.cursor = 'pointer';
            tr.addEventListener('click', () => this._selectPathRow(idx));
            if (live) {
                tr.addEventListener('contextmenu',
                                    (e) => this._showPathMenu(e, p));
            }
            tbody.appendChild(tr);
        });

        if (paths.length === 0) {
            const tr = document.createElement('tr');
            const td = document.createElement('td');
            td.colSpan = TimingWidget.PATH_COLS.length;
            td.style.textAlign = 'center';
            td.style.color = 'var(--fg-secondary)';
            td.textContent = isStaticMode(this._app) ?
                'No timing data available' :
                'Click "Update" to load timing paths';
            tr.appendChild(td);
            tbody.appendChild(tr);
        }

        this._pathTable.appendChild(tbody);

        makeResizableHeaders(this._pathTable, this._pathColumns);
    }

    // Qt's path commands menu.  The command goes into the Tcl console for the
    // user to run; the right-click leaves the selection alone, as in Qt.
    _showPathMenu(e, path) {
        e.preventDefault();
        const command = reportChecksFromStartToEnd(path, {
            hold: this._currentTab === 'hold',
            unconstrained: !!this._reportOptions[this._currentTab].unconstrained,
        });
        this._app.contextMenu.showItems([{
            label: 'From Start to End',
            action: () => {
                this._app.focusComponent('TclConsole', { reveal: true });
                this._app.setTclCommand?.(command);
            },
        }], e.clientX, e.clientY);
    }

    _selectDetailRow(idx) {
        const rows = this._detailTable.querySelectorAll('tbody tr');
        if (idx < 0 || idx >= rows.length) return;
        this._selectedDetailIndex = idx;
        for (const row of rows) {
            row.classList.remove('timing-selected-row');
        }
        rows[idx].classList.add('timing-selected-row');
        rows[idx].scrollIntoView({ block: 'nearest' });
        this._detailTableContainer.focus();
        this._rowSelectionToken = this._app.selectionToken;

        const paths = this._currentTab === 'setup' ? this._setupPaths : this._holdPaths;
        const path = paths[this._selectedPathIndex];
        const node = this._detailNodes[this._detailRows[idx].node];
        this._app.websocketManager.request(this._highlightRequest(
            path, this._selectedPathIndex, { pin_name: node.pin }))
            .then(() => this._refreshOverlay());
    }

    // The nodes the detail table shows: the selected path's data or capture side.
    get _detailNodes() {
        const paths = this._currentTab === 'setup' ? this._setupPaths : this._holdPaths;
        const path = paths[this._selectedPathIndex];
        if (!path) return [];
        return (this._detailTab === 'data' ? path.data_nodes : path.capture_nodes) || [];
    }

    _renderDetailTable() {
        this._detailTable.innerHTML = '';
        this._selectedDetailIndex = -1;
        const paths = this._currentTab === 'setup' ? this._setupPaths : this._holdPaths;
        if (this._selectedPathIndex < 0 || this._selectedPathIndex >= paths.length) return;

        const nodes = this._detailNodes;

        const thead = document.createElement('thead');
        const hr = document.createElement('tr');
        for (const col of TimingWidget.DETAIL_COLS) {
            const th = document.createElement('th');
            if (TimingWidget.DETAIL_NUM_COLS.has(col)) th.classList.add('num');
            th.textContent = col;
            hr.appendChild(th);
        }
        thead.appendChild(hr);
        this._detailTable.appendChild(thead);

        const tbody = document.createElement('tbody');
        this._detailRows = detailRows(nodes, this._expandClock);
        this._detailRows.forEach((row, idx) => {
            const n = nodes[row.node];
            const tr = document.createElement('tr');
            if (n.clk) tr.classList.add('timing-clock-row');
            const vals = row.summary ? [
                'clock network delay', '', '',
                fmtTime(n.time),
                fmtTime(n.time - nodes[0].time),
                '', '',
            ] : [
                n.pin,
                n.fanout,
                n.rise ? '↑' : '↓',
                fmtTime(n.time),
                fmtTime(n.delay),
                fmtTime(n.slew),
                fmtTime(n.load),
            ];
            vals.forEach((v, col) => {
                const td = document.createElement('td');
                if (TimingWidget.DETAIL_NUM_COLS.has(TimingWidget.DETAIL_COLS[col])) {
                    td.classList.add('num');
                }
                td.textContent = v;
                tr.appendChild(td);
            });
            tr.style.cursor = 'pointer';
            tr.addEventListener('click', () => this._selectDetailRow(idx));
            tbody.appendChild(tr);
        });
        this._detailTable.appendChild(tbody);

        makeResizableHeaders(this._detailTable, this._detailColumns);
    }

}

export function fmtTime(v) {
    if (v === undefined || v === null) return '';
    // Unconstrained paths report an infinite slack and required time.
    if (v === Infinity) return '∞';
    if (v === -Infinity) return '-∞';
    return typeof v === 'number' ? v.toFixed(4) : String(v);
}

// Path table columns: label, path field to display/sort by, time formatting,
// and header tooltip (tooltips match the Qt GUI's TimingPathsModel).
// `time` formats the value through fmtTime; `num` is the display hint -- a
// numeric column is right-aligned with tabular figures so a column of values
// lines up on the decimal point.  Every time column is numeric; the counts are
// too, and the clock and pin names are not.
TimingWidget.PATH_COLS = [
    { label: 'Clock', key: 'end_clk' },
    { label: 'Required', key: 'required', time: true, num: true },
    { label: 'Arrival', key: 'arrival', time: true, num: true },
    { label: 'Slack', key: 'slack', time: true, num: true },
    { label: 'Skew', key: 'skew', time: true, num: true,
      tooltip: 'The difference in arrival times between\n' +
               'source and destination clock pins of a macro/register,\n' +
               'adjusted for CRPR and subtracting a clock period.\n' +
               'Setup and hold times account for internal clock delays.' },
    { label: 'Logic Delay', key: 'path_delay', time: true, num: true,
      tooltip: 'Path delay from instances (excluding buffers and consecutive '
               + 'inverter pairs)' },
    { label: 'Logic Depth', key: 'logic_depth', num: true,
      tooltip: 'Path instances (excluding buffers and consecutive inverter '
               + 'pairs)' },
    { label: 'Fanout', key: 'fanout', num: true },
    { label: 'Start', key: 'start_pin' },
    { label: 'End', key: 'end_pin' },
];
TimingWidget.DETAIL_COLS = ['Pin', 'Fanout', 'R/F', 'Time', 'Delay', 'Slew', 'Load'];
// Which of the above hold numbers (see PATH_COLS' `num`).
TimingWidget.DETAIL_NUM_COLS
    = new Set(['Fanout', 'Time', 'Delay', 'Slew', 'Load']);

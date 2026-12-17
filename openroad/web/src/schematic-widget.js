// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors
// @ts-nocheck

// NetlistsVG renders a Yosys-compatible JSON netlist into an SVG.

import { fmtTime } from './timing-widget.js';
import { beginSelection, escapeMarkup, isCurrentSelection, isStaticMode }
    from './ui-utils.js';
import {
    downloadBlob,
    svgToString,
    rasterizeSvg,
    downloadUrl,
    copyPngToClipboard,
} from './image-export.js';

const kIdleStatus = 'Select an instance in the layout to view its schematic.';

// Back keeps at most this many earlier schematics.
const kMaxSchematicHistory = 50;

// Namespace of netlistsvg's s:* skin attributes.
const NETLISTSVG_NS = 'https://github.com/nturley/netlistsvg';

// Every SVG shape element, as a selector.
const SVG_SHAPES = 'path,rect,circle,ellipse,line,polyline,polygon';

// Marks elements restyled for the timing path, so a redraw can restore them
// without disturbing the selection highlight.
const TIMING_OVERLAY_CLASS = 'schematic-timing-node';

// Exact timing-path colors used by the layout overlay.
const TIMING_NODE_STYLE = {
    launch: { color: '#00ffff', label: 'launch' },
    data: { color: '#ff0000', label: 'data' },
    capture: { color: '#00ff00', label: 'capture' },
};
const TIMING_STYLE_PROPS = ['stroke', 'fill'];

// Net junction dots, retagged at render time so the theme can color them.
const NET_DOT_CLASS = 'schematic-net-dot';

function svgEl(tag, attrs) {
    const el = document.createElementNS('http://www.w3.org/2000/svg', tag);
    for (const [k, v] of Object.entries(attrs)) {
        el.setAttribute(k, v);
    }
    return el;
}

// Normalize an SVG bbox ({x, y, width, height}) into a rect that also carries
// its far edges, which is what the label placement and padding math reads.
function boundsFromBBox(bbox) {
    return {
        x: bbox.x,
        y: bbox.y,
        right: bbox.x + bbox.width,
        bottom: bbox.y + bbox.height,
        width: bbox.width,
        height: bbox.height,
    };
}

// Grow a DOMRect-like rect by `padding` on every side.
function expandRect(rect, padding) {
    return {
        left: rect.left - padding,
        right: rect.right + padding,
        top: rect.top - padding,
        bottom: rect.bottom + padding,
        width: rect.width + padding * 2,
        height: rect.height + padding * 2,
    };
}

function cellCountStatus(count) {
    return `${count} cell${count !== 1 ? 's' : ''}`;
}

export class SchematicWidget {
    constructor(container, appState) {
        this.container = container;
        this.appState = appState;

        this.element = document.createElement('div');
        this.element.className = 'schematic-widget';
        this.element.style.cssText = 'width:100%; height:100%; display:flex; flex-direction:column; background:var(--bg-panel); color:var(--fg-primary); overflow:hidden;';

        // ── Controls bar ────────────────────────────────────────────────────
        this.controls = document.createElement('div');
        this.controls.style.cssText =
            'padding:4px 8px; background:var(--bg-header); border-bottom:1px solid var(--border);' +
            'flex-shrink:0; display:flex; align-items:center; gap:8px; flex-wrap:wrap;';
        this.controls.innerHTML =
            '<label style="font-size:var(--fs-12);">Fanin</label>' +
            '<input id="schematic-fanin-depth"  type="number" value="1" min="0" max="10" style="width:40px;">' +
            '<label style="font-size:var(--fs-12);">Fanout</label>' +
            '<input id="schematic-fanout-depth" type="number" value="1" min="0" max="10" style="width:40px;">' +
            '<button class="or-btn or-btn-sm" id="schematic-refresh">Refresh</button>' +
            '<button class="or-btn or-btn-sm" id="schematic-back" title="Go back to previous schematic" disabled>Back</button>' +
            '<button class="or-btn or-btn-sm" id="schematic-fit">Fit</button>' +
            '<button class="or-btn or-btn-sm" id="schematic-zoom-in"  title="Zoom in">+</button>'  +
            '<button class="or-btn or-btn-sm" id="schematic-zoom-out" title="Zoom out">−</button>' +
            '<button class="or-btn or-btn-sm" id="schematic-select" title="Select mode" style="min-width:64px">Select</button>' +
            '<button class="or-btn or-btn-sm" id="schematic-zoom-to" title="Zoom to selected cell" disabled>Zoom To</button>' +
            '<button class="or-btn or-btn-sm" id="schematic-save-svg" title="Save schematic as SVG (vector)">SVG</button>' +
            '<button class="or-btn or-btn-sm" id="schematic-save-png" title="Save schematic as PNG (2x)">PNG</button>' +
            '<button class="or-btn or-btn-sm" id="schematic-copy" title="Copy schematic image to clipboard">Copy</button>' +
            '<span id="schematic-status" style="color:var(--fg-muted); flex:1;"></span>' +
            // Only meaningful while a timing path is drawn.
            '<span id="schematic-timing-legend" class="schematic-timing-legend" hidden></span>';
        this.element.appendChild(this.controls);

        // ── SVG viewport (overflow hidden; pan/zoom via CSS transform) ──────
        this.svgContainer = document.createElement('div');
        this.svgContainer.className = 'schematic-svg-container';
        this.svgContainer.style.cssText =
            'flex:1; overflow:hidden; position:relative; cursor:grab; background:var(--bg-main);';
        this.element.appendChild(this.svgContainer);

        this.container.element.appendChild(this.element);

        // Button listeners
        this.controls.querySelector('#schematic-refresh').addEventListener('click', () => this._onRefresh());
        this.controls.querySelector('#schematic-back').addEventListener('click', () => this._goBackSchematic());
        this.controls.querySelector('#schematic-fit').addEventListener('click', () => this.fitView());
        this.controls.querySelector('#schematic-zoom-in').addEventListener('click', () => this._zoomStep(1.5));
        this.controls.querySelector('#schematic-zoom-out').addEventListener('click', () => this._zoomStep(1 / 1.5));
        this.controls.querySelector('#schematic-select').addEventListener('click', () => this._toggleSelectMode());
        this.controls.querySelector('#schematic-zoom-to').addEventListener('click', () => this._zoomToSelected());
        this.controls.querySelector('#schematic-save-svg').addEventListener('click', () => this._exportSvg());
        this.controls.querySelector('#schematic-save-png').addEventListener('click', () => this._exportPng());
        this.controls.querySelector('#schematic-copy').addEventListener('click', () => this._copyImage());

        this.appState.schematicWidget = this;

        this.netlistsvg = null;
        this.skin = null;
        this._svgEl = null;
        // Store the server netlist so double-click expansion can merge from it.
        this._currentNetlist = null;
        this._renderGeneration = 0;

        // Pan/zoom state
        this._scale = 1;
        this._panX = 0;
        this._panY = 0;

        // Select mode state
        this._selectMode = false;
        this._selectedCell = null;
        this._schematicHistory = [];
        this._backInFlight = false;

        // Timing path pushed in by the TimingWidget; re-applied after every
        // render, since renderNetlist replaces the whole SVG. _timingNodes is
        // the detail-table list on display (data path or capture path).
        this._timingPath = null;
        this._timingNodes = [];
        // Path loads, refresh, Back and double-click expansion each take the
        // next request id, so the newest of them wins. _timingLoadId is the
        // path load still in flight: the only one a timing-panel clear has to
        // cancel.
        this._timingRequestId = 0;
        this._timingLoadId = null;
        this._timingSchematicActive = false;
        // The path and leg the schematic on screen was drawn for. Selecting
        // them again (clicking the row again, say) only restores the colors.
        this._shownPath = null;
        this._timingLegend = this._buildTimingLegend();

        // A hidden panel can neither show a schematic nor measure one: every
        // box reads as zero there. So while hidden, only the newest load is
        // kept, and the passes that measure a rendered SVG wait; both run on
        // 'show'. The layout manager starts a panel hidden and fires 'show'
        // when its tab opens; a container without those events is always on
        // screen.
        this._displayed = typeof container.on !== 'function';
        this._deferredLoad = null;
        this._pendingLayout = null;
        if (!this._displayed) {
            container.on('show', () => this._onShow());
            container.on('hide', () => { this._displayed = false; });
        }

        // Map from SVG element id → ODB instance name.
        // netlistsvg prefixes instance names (e.g. "load2" → id="cell_load2"),
        // so we build this after each render to resolve the real name.
        this._svgIdToInstName = new Map();

        this._setupPanZoom();
        this.initNetlistSVG();
    }

    // ── Pan / zoom ───────────────────────────────────────────────────────────

    _setupPanZoom() {
        const c = this.svgContainer;
        let dragging = false, startX, startY, startPanX, startPanY;

        c.addEventListener('wheel', (e) => {
            if (!this._svgEl) return;
            e.preventDefault();
            const factor = e.deltaY < 0 ? 1.2 : 1 / 1.2;
            const rect = c.getBoundingClientRect();
            const mx = e.clientX - rect.left;
            const my = e.clientY - rect.top;
            this._panX = mx + (this._panX - mx) * factor;
            this._panY = my + (this._panY - my) * factor;
            this._scale *= factor;
            this._applyTransform();
        }, { passive: false });

        c.addEventListener('mousedown', (e) => {
            if (!this._svgEl || e.button !== 0) return;
            // The second click on a cell expands from it; later clicks of
            // the same burst do nothing.  Off a cell, they select or pan.
            if (e.detail >= 2 && this._cellHitFromTarget(e.target)) {
                if (e.detail === 2) {
                    this._handleCellDoubleClick(e);
                }
                return;
            }
            if (this._selectMode) {
                // In select mode a click selects a cell; pan is suppressed.
                this._handleSelectClick(e);
                return;
            }
            dragging = true;
            startX = e.clientX; startY = e.clientY;
            startPanX = this._panX; startPanY = this._panY;
            c.style.cursor = 'grabbing';
            e.preventDefault();
        });

        window.addEventListener('mousemove', (e) => {
            if (!dragging) return;
            this._panX = startPanX + (e.clientX - startX);
            this._panY = startPanY + (e.clientY - startY);
            this._applyTransform();
        });

        window.addEventListener('mouseup', () => {
            if (dragging) {
                dragging = false;
                c.style.cursor = this._selectMode ? 'default' : 'grab';
            }
        });
    }

    _zoomStep(factor) {
        if (!this._svgEl) return;
        const cRect = this.svgContainer.getBoundingClientRect();
        const cx = cRect.width / 2;
        const cy = cRect.height / 2;
        this._panX = cx + (this._panX - cx) * factor;
        this._panY = cy + (this._panY - cy) * factor;
        this._scale *= factor;
        this._applyTransform();
    }

    _setBackButtonEnabled() {
        this.controls.querySelector('#schematic-back').disabled
            = this._schematicHistory.length === 0;
    }

    _clearSchematicHistory() {
        this._schematicHistory = [];
        this._setBackButtonEnabled();
    }

    _currentSchematicSnapshot() {
        if (!this._currentNetlist) {
            return null;
        }

        // A committed netlist is never modified (a merge copies the maps it
        // adds to), so the snapshot can share it.
        return {
            netlist: this._currentNetlist,
            selectedInstanceName: this.appState.selectedInstanceName || null,
            // The instance Refresh redraws while this view is shown.
            instName: this._instName,
        };
    }

    _pushSchematicHistory(snapshot) {
        if (!snapshot?.netlist) {
            return;
        }

        this._schematicHistory.push(snapshot);
        if (this._schematicHistory.length > kMaxSchematicHistory) {
            this._schematicHistory.shift();
        }
        this._setBackButtonEnabled();
    }

    _goBackSchematic() {
        // A second Back mid-render could reorder history; ignore it.
        if (this._backInFlight) {
            return Promise.resolve(false);
        }
        // The entry stays in the history until its view renders, so a Back
        // that fails or is superseded by a newer load loses nothing.
        const snapshot = this._schematicHistory.at(-1);
        if (!snapshot) {
            this.setStatus('No previous schematic.');
            return Promise.resolve(false);
        }
        this._backInFlight = true;

        this.showTimingPath(null);
        const requestId = ++this._timingRequestId;
        const previousSelectedInstanceName
            = this.appState.selectedInstanceName || null;
        this.appState.selectedInstanceName = snapshot.selectedInstanceName;
        return Promise.resolve(this.renderNetlist(
            snapshot.netlist,
            () => requestId === this._timingRequestId))
            .then((didRender) => {
                if (requestId !== this._timingRequestId) return false;
                if (didRender === false) {
                    if (this.appState.selectedInstanceName
                        === snapshot.selectedInstanceName) {
                        this.appState.selectedInstanceName
                            = previousSelectedInstanceName;
                    }
                    return false;
                }

                const index = this._schematicHistory.lastIndexOf(snapshot);
                if (index >= 0) {
                    this._schematicHistory.splice(index, 1);
                }
                this._setBackButtonEnabled();
                this._leaveTimingSchematic();
                this._instName = snapshot.instName;
                if (!snapshot.selectedInstanceName) {
                    return true;
                }

                return this._fetchInspect(snapshot.selectedInstanceName)
                    .then(() => true);
            })
            .finally(() => { this._backInFlight = false; });
    }

    _toggleSelectMode() {
        this._selectMode = !this._selectMode;
        const btn = this.controls.querySelector('#schematic-select');
        if (this._selectMode) {
            btn.style.background = 'var(--accent)';
            btn.style.color = 'var(--fg-white)';
            this.svgContainer.style.cursor = 'default';
        } else {
            btn.style.background = '';
            btn.style.color = '';
            this.svgContainer.style.cursor = 'grab';
            this._clearCellHighlight();
        }
    }

    // A click can land on any part of a cell (a skin shape, a label or the
    // hit target), all inside the group netlistsvg ids "cell_<instance>".
    _cellHitFromTarget(target) {
        const group = target?.closest?.('g[id^="cell_"]');
        const name = group && this._svgIdToInstName.get(group.id);
        return name ? { name, group } : null;
    }

    _highlightCellGroup(cellGroup) {
        this._clearCellHighlight();
        if (!cellGroup) {
            return false;
        }

        try {
            const bb = cellGroup.getBBox();
            const pad = 3;
            const highlight = svgEl('rect', {
                x: bb.x - pad,
                y: bb.y - pad,
                width: bb.width + pad * 2,
                height: bb.height + pad * 2,
                fill: 'none',
                stroke: '#e05a00',
                'stroke-width': '1.5',
                rx: '3',
                id: '_schematic_highlight',
            });
            cellGroup.appendChild(highlight);
            this._selectedCell = cellGroup;
            this.controls.querySelector('#schematic-zoom-to').disabled = false;
            return true;
        } catch (_) {
            // getBBox can fail on hidden elements.
            return false;
        }
    }

    // ── Timing path styling ──────────────────────────────────────────────────

    // Show a timing path on the schematic. `path` is a TimingPathSummary from
    // the server's timing_report; `nodes` is the node list actually on display
    // in the timing panel's detail table (data path or capture path), which
    // defaults to the data path. Passing null clears the styling.
    //
    // The path drives what is drawn: the schematic is rebuilt from exactly the
    // instances the detail table lists, then colored in place.
    // Driven by TimingWidget row selection and detail-tab switching.
    showTimingPath(path, nodes) {
        const nextPath = path || null;
        const nextNodes = nextPath ? (nodes || nextPath.data_nodes || []) : [];
        this._timingPath = nextPath;
        this._timingNodes = nextNodes;
        if (!this._timingPath) {
            // Cancel a path load still in flight, but not a cone or Back
            // load: a sort, Setup/Hold switch or Update clears the path
            // without replacing the view.
            if (this._timingLoadId === this._timingRequestId) {
                ++this._timingRequestId;
            }
            if (this._deferredLoad === 'path') {
                this._deferredLoad = null;
            }
            this._applyTimingPath();
            const cells = this._topModule(this._currentNetlist)?.cells;
            if (cells) {
                this.setStatus(cellCountStatus(Object.keys(cells).length));
            } else {
                this.setStatus(this._unreadyStatus() ?? kIdleStatus);
            }
            return Promise.resolve(false);
        }
        if (this._shownPath?.path === nextPath
            && this._shownPath.nodes === nextNodes) {
            // Already drawn: restore the colors and keep the view rather than
            // laying it out again. Anything still loading is now out of date.
            ++this._timingRequestId;
            this._deferredLoad = null;
            this._applyTimingPath();
            return Promise.resolve(true);
        }
        if (!this._displayed) {
            return this._deferLoad('path');
        }
        return this._loadPathSchematic(++this._timingRequestId);
    }

    // The detail table shows the path's capture leg rather than its data leg.
    get _timingIsCapturePath() {
        return this._timingPath !== null
            && this._timingNodes === this._timingPath.capture_nodes;
    }

    // While hidden, keep only the newest load for 'show', superseding any
    // load still in flight.
    _deferLoad(load) {
        ++this._timingRequestId;
        this._deferredLoad = load;
        return Promise.resolve(false);
    }

    _onShow() {
        this._displayed = true;
        this._runPendingLayout();
        const load = this._deferredLoad;
        this._deferredLoad = null;
        if (load === 'path') {
            this._loadPathSchematic(++this._timingRequestId);
        } else if (load === 'refresh') {
            this._onRefresh();
        }
    }

    // Fetch and render a schematic containing only this path's instances.
    // Show an explicit empty state when there is nothing to draw; if the
    // server is unavailable, fall back to styling the current schematic.
    async _loadPathSchematic(requestId) {
        const previousSnapshot = this._timingSchematicActive
            ? null : this._currentSchematicSnapshot();
        const order = this._timingPathInstances(this._timingNodes);
        const wm = this.appState.websocketManager;
        // Without netlistsvg (a saved report) the panel keeps saying it has
        // no schematic rather than showing an empty state.
        if (order.length === 0 && this._netlistsvgReady) {
            this._showTimingEmptyState(this._timingEmptyStateMessage());
            this._enterTimingSchematic(previousSnapshot);
            return false;
        }
        if (!wm || !this._netlistsvgReady) {
            this._clearTimingEmptyState();
            this._applyTimingPath();
            return false;
        }

        this.setStatus(`Loading schematic for ${order.length} path cells…`);
        this._timingLoadId = requestId;
        try {
            const netlist = await wm.request({
                type: 'schematic_path',
                inst_names: order.map(e => e.inst),
            });
            if (requestId !== this._timingRequestId) return false;
            const cells = this._topModule(netlist)?.cells;
            if (!cells || Object.keys(cells).length === 0) {
                this._showTimingEmptyState(
                    'No schematic cells found for this timing path.');
                this._enterTimingSchematic(previousSnapshot);
                return false;
            }
            // renderNetlist re-applies timing styling once the SVG exists.
            const didRender = await this.renderNetlist(
                netlist, () => requestId === this._timingRequestId);
            if (requestId !== this._timingRequestId) return false;
            if (didRender) {
                this._enterTimingSchematic(previousSnapshot);
                this._shownPath = {
                    path: this._timingPath,
                    nodes: this._timingNodes,
                };
            }
            return didRender;
        } catch (err) {
            if (requestId !== this._timingRequestId) return false;
            console.error('schematic_path failed:', err);
            // Still style whatever happens to be on screen.
            this._clearTimingEmptyState();
            this._applyTimingPath();
            this.setStatus(`Path schematic error: ${err}`);
            return false;
        } finally {
            if (this._timingLoadId === requestId) this._timingLoadId = null;
        }
    }

    _enterTimingSchematic(previousSnapshot) {
        if (!this._timingSchematicActive) {
            // Preserve the pre-path view once while browsing rows and tabs.
            this._pushSchematicHistory(previousSnapshot);
            this._timingSchematicActive = true;
        }
    }

    // A refresh, Back or expansion drew over the path schematic, so the next
    // path selection saves the new view as its pre-path view. Clearing the
    // timing path does not count: the path schematic stays on screen.
    _leaveTimingSchematic() {
        this._timingSchematicActive = false;
    }

    _timingEmptyStateMessage() {
        return this._timingIsCapturePath
            ? 'No capture path for this output endpoint.'
            : 'No schematic cells to display for this timing path.';
    }

    // Keep the last SVG available for restoration, but do not present it as
    // the selected path while there is no timing geometry to display.
    _showTimingEmptyState(message, invalidateRender = true) {
        this._shownPath = null;
        if (invalidateRender) {
            // Supersede any netlistsvg layout that started before this state.
            this._renderGeneration++;
        }
        if (this._svgEl) {
            this._clearTimingStyles();
            this._svgEl.setAttribute('aria-hidden', 'true');
        }
        this.svgContainer.classList.add('schematic-empty');
        let emptyState = this.svgContainer.querySelector(
            '.schematic-empty-state');
        if (!emptyState) {
            emptyState = document.createElement('div');
            emptyState.className = 'schematic-empty-state';
            emptyState.setAttribute('role', 'status');
            this.svgContainer.appendChild(emptyState);
        }
        emptyState.textContent = message;
        this._timingLegend.hidden = true;
        this.setStatus(message);
    }

    _clearTimingEmptyState() {
        this.svgContainer.querySelector('.schematic-empty-state')?.remove();
        this.svgContainer.classList.remove('schematic-empty');
        this._svgEl?.removeAttribute('aria-hidden');
    }

    // Collapse the path's pin nodes to instances, keeping first-seen order.
    // `inst` is supplied by the server; block ports have none and are skipped.
    _timingPathInstances(nodes) {
        const order = [];
        const indexOf = new Map();
        for (const n of nodes) {
            const inst = n && n.inst;
            if (!inst) {
                continue;
            }
            if (!indexOf.has(inst)) {
                indexOf.set(inst, order.length);
                order.push({ inst, isClock: !!n.clk });
            } else if (!n.clk) {
                // A cell touched by both the clock and data legs of the path
                // reads as a data cell.
                order[indexOf.get(inst)].isClock = false;
            }
        }
        return order;
    }

    _applyTimingPath() {
        const path = this._timingPath;
        if (!path) {
            if (this._svgEl) {
                this._clearTimingStyles();
            }
            this._clearTimingEmptyState();
            this._timingLegend.hidden = true;
            return;
        }
        if (!this._svgEl) {
            this._timingLegend.hidden = true;
            return;
        }
        this._clearTimingStyles();

        const order = this._timingPathInstances(this._timingNodes);
        if (order.length === 0) {
            // A render that deliberately refreshed the hidden backing SVG may
            // still finish its deferred fit; it is not stale.
            this._showTimingEmptyState(this._timingEmptyStateMessage(), false);
            return;
        }
        this._clearTimingEmptyState();

        let shown = 0;
        order.forEach((entry) => {
            const group = this._cellGroupForInstance(entry.inst);
            if (group && this._styleTimingCell(group, entry)) {
                shown++;
            }
        });
        const wiresShown = this._styleTimingWires();

        this._timingLegend.hidden = shown === 0 && wiresShown === 0;

        const slack = `slack ${fmtTime(path.slack)}`;
        if (shown === 0) {
            this.setStatus(
                `Timing path (${slack}): none of its ${order.length} cells are `
                + 'in this schematic — refresh from a cell on the path.');
        } else {
            this.setStatus(
                `Timing path (${slack}): ${shown} of ${order.length} cells `
                + 'highlighted.');
        }
    }

    // The key is constant, so it is built once and only toggled thereafter.
    _buildTimingLegend() {
        const legend = this.controls.querySelector('#schematic-timing-legend');
        for (const style of Object.values(TIMING_NODE_STYLE)) {
            const item = document.createElement('span');
            item.className = 'schematic-timing-legend-item';
            const swatch = svgEl('svg',
                { width: 14, height: 10, 'aria-hidden': 'true' });
            swatch.appendChild(svgEl('line', {
                x1: 1, y1: 5, x2: 13, y2: 5,
                stroke: style.color, 'stroke-width': 2,
                'stroke-linecap': 'round',
            }));
            item.append(swatch, style.label);
            legend.appendChild(item);
        }
        return legend;
    }

    // Styling is applied to existing netlistsvg shapes, so save inline styles
    // before overriding them and restore exactly those values on clear.
    _clearTimingStyles() {
        for (const el of this._svgEl.querySelectorAll(`.${TIMING_OVERLAY_CLASS}`)) {
            for (const prop of TIMING_STYLE_PROPS) {
                const attr = `data-openroad-timing-${prop}`;
                const value = el.getAttribute(attr);
                if (value) el.style.setProperty(prop, value);
                else el.style.removeProperty(prop);
                el.removeAttribute(attr);
            }
            el.classList.remove(TIMING_OVERLAY_CLASS);
        }
    }

    _styleTimingElement(el, style, fill = null) {
        if (!el.classList.contains(TIMING_OVERLAY_CLASS)) {
            for (const prop of TIMING_STYLE_PROPS) {
                el.setAttribute(
                    `data-openroad-timing-${prop}`,
                    el.style.getPropertyValue(prop));
            }
            el.classList.add(TIMING_OVERLAY_CLASS);
        }
        el.style.setProperty('stroke', style.color);
        if (fill !== null) {
            el.style.setProperty('fill', fill);
        }
    }

    _isTimingShape(el) {
        return el.matches(SVG_SHAPES)
            && el.id !== '_schematic_highlight'
            && !el.hasAttribute('data-openroad-hit-target');
    }

    // A capture path draws in one color; a data path splits into its launch
    // (clock) and data legs.
    _timingStyle(isClock) {
        if (this._timingIsCapturePath) return TIMING_NODE_STYLE.capture;
        return isClock ? TIMING_NODE_STYLE.launch : TIMING_NODE_STYLE.data;
    }

    // Skin symbols mark body shapes with the cell id class; generic boxes may
    // only have useful descendants, so fall back to geometric children.
    _styleTimingCell(cellGroup, entry) {
        let shapes = Array.from(cellGroup.querySelectorAll(
            `.${CSS.escape('cell_' + entry.inst)}`))
            .filter(el => this._isTimingShape(el));
        if (shapes.length === 0) {
            shapes = Array.from(cellGroup.querySelectorAll(SVG_SHAPES))
                .filter(el => this._isTimingShape(el));
        }
        const style = this._timingStyle(entry.isClock);
        shapes.forEach(el => this._styleTimingElement(el, style));
        return shapes.length > 0;
    }

    _localPinName(node) {
        if (!node || typeof node.pin !== 'string') return null;
        if (node.inst && node.pin.startsWith(`${node.inst}/`)) {
            return node.pin.slice(node.inst.length + 1);
        }
        const slash = node.pin.lastIndexOf('/');
        return slash >= 0 ? node.pin.slice(slash + 1) : node.pin;
    }

    _nodeBit(top, node) {
        if (!top || !node) return null;
        let bits = null;
        if (node.inst) {
            const cell = top.cells && top.cells[node.inst];
            const pin = this._localPinName(node);
            bits = cell && cell.connections && cell.connections[pin];
        } else {
            const port = top.ports && top.ports[node.pin];
            bits = port && port.bits;
        }
        return Array.isArray(bits) && bits.length === 1 && Number.isInteger(bits[0])
            ? bits[0]
            : null;
    }

    // Reconstruct the rendered net class from schematic JSON bits instead of
    // adding a backend request just for wire coloring.
    _timingNetStyles() {
        const top = this._topModule(this._currentNetlist);
        const styles = new Map();
        for (let i = 0; i + 1 < this._timingNodes.length; i++) {
            const bit = this._nodeBit(top, this._timingNodes[i]);
            if (bit !== null && bit === this._nodeBit(top, this._timingNodes[i + 1])) {
                styles.set(bit, this._timingStyle(this._timingNodes[i].clk));
            }
        }
        return styles;
    }

    _styleTimingWires() {
        let shown = 0;
        for (const [bit, style] of this._timingNetStyles()) {
            for (const el of this._svgEl.querySelectorAll(
                `.${CSS.escape('net_' + bit)}`)) {
                const tag = el.tagName && el.tagName.toLowerCase();
                if (tag === 'line' || tag === 'path' || tag === 'polyline') {
                    this._styleTimingElement(el, style);
                    shown++;
                } else if (tag === 'circle') {
                    this._styleTimingElement(el, style, style.color);
                    shown++;
                }
            }
        }
        return shown;
    }

    _handleSelectClick(e) {
        if (!this._svgEl) return;

        // Resolve a clicked cell group or skin child shape to an ODB instance.
        const hit = this._cellHitFromTarget(e.target);
        if (!hit) {
            this._clearCellHighlight();
            return;
        }

        this._highlightCellGroup(hit.group);
        this.setStatus(`Selected: ${hit.name}`);
        this._fetchInspect(hit.name);
    }

    _handleCellDoubleClick(e) {
        if (!this._svgEl) {
            return false;
        }

        const hit = this._cellHitFromTarget(e.target);
        if (!hit) {
            return false;
        }

        e.preventDefault();
        e.stopPropagation();
        // Save the current view so Back can restore it after expansion.
        const previousSnapshot = this._currentSchematicSnapshot();
        this._highlightCellGroup(hit.group);
        // The selection moves only once the expanded view is on screen, so a
        // failed or superseded expansion leaves it with the view shown.
        return this._expandFromInstance(hit.name, previousSnapshot)
            .then((expanded) => {
                if (expanded) {
                    this.appState.selectedInstanceName = hit.name;
                    // In select mode the first click already inspected it.
                    if (!this._selectMode) {
                        this._fetchInspect(hit.name);
                    }
                }
                return expanded;
            });
    }

    // Back waits for the restored inspector selection.
    _fetchInspect(instName) {
        const wm = this.appState.websocketManager;
        if (!wm) return Promise.resolve(false);
        console.log('[Schematic] inspect:', instName);
        // Replaces the server-side selection, so it takes ownership from any
        // other panel's in-flight selection (see ui-utils.js).
        const token = beginSelection(this.appState);
        return wm.request({
            type: 'schematic_inspect',
            inst_name: instName,
            use_dbu: this.appState.showDbu,
        })
            .then(data => {
                if (!isCurrentSelection(this.appState, token)) return false;
                if (this.appState.updateInspector) {
                    this.appState.updateInspector(data);
                }
                if (this.appState.focusComponent) {
                    this.appState.focusComponent('Inspector');
                }
                // Refresh overlay tiles to show instance highlight
                if (this.appState.refreshOverlay) {
                    this.appState.refreshOverlay();
                } else if (this.appState.redrawAllLayers) {
                    this.appState.redrawAllLayers();
                }
                return true;
            })
            .catch(err => {
                console.error('schematic_inspect failed:', err);
                this.setStatus(`Inspect error: ${err}`);
                return false;
            });
    }

    _clearCellHighlight() {
        if (this._svgEl) {
            const old = this._svgEl.querySelector('#_schematic_highlight');
            if (old) old.remove();
        }
        this._selectedCell = null;
        this.controls.querySelector('#schematic-zoom-to').disabled = true;
    }

    _zoomToSelected() {
        if (!this._selectedCell || !this._svgEl) return;
        const cRect = this.svgContainer.getBoundingClientRect();
        const cellRect = this._selectedCell.getBoundingClientRect();

        // Convert the cell's screen-space rect back to SVG coordinate space
        // by inverting the current translate(panX, panY) scale(scale) transform.
        const svgX = (cellRect.left - cRect.left - this._panX) / this._scale;
        const svgY = (cellRect.top  - cRect.top  - this._panY) / this._scale;
        const svgW = cellRect.width  / this._scale;
        const svgH = cellRect.height / this._scale;

        // Choose scale so the cell occupies 90 % of the smaller viewport dimension.
        const newScale = Math.min(cRect.width / svgW, cRect.height / svgH) * 0.9;

        // Center the cell in the viewport.
        this._scale = newScale;
        this._panX  = cRect.width  / 2 - (svgX + svgW / 2) * newScale;
        this._panY  = cRect.height / 2 - (svgY + svgH / 2) * newScale;
        this._applyTransform();
    }

    _applyTransform() {
        if (!this._svgEl) return;
        this._svgEl.style.transform =
            `translate(${this._panX}px, ${this._panY}px) scale(${this._scale})`;
        this._svgEl.style.transformOrigin = '0 0';
    }

    fitView() {
        if (!this._svgEl) return;
        const cRect = this.svgContainer.getBoundingClientRect();
        if (cRect.width === 0 || cRect.height === 0) return; // panel not visible yet
        // Prefer viewBox dimensions; fall back to rendered size
        const vb = this._svgEl.viewBox && this._svgEl.viewBox.baseVal;
        const svgW = (vb && vb.width)  || this._svgEl.clientWidth  || 1;
        const svgH = (vb && vb.height) || this._svgEl.clientHeight || 1;
        this._scale = Math.min(cRect.width / svgW, cRect.height / svgH) * 0.95;
        this._panX = (cRect.width  - svgW * this._scale) / 2;
        this._panY = (cRect.height - svgH * this._scale) / 2;
        this._applyTransform();
    }

    // ── NetlistSVG init ──────────────────────────────────────────────────────

    initNetlistSVG() {
        // Both come from vendor-globals.js, which a saved report goes without.
        this.netlistsvg = globalThis.netlistsvg;
        // OpenROAD's skin, as the raw XML render() hands to onml.p(); see
        // canonicalizeForSkin for how cell types are mapped onto it.
        this.skin = globalThis.openroadSkin;
        this._netlistsvgReady = Boolean(this.netlistsvg && this.skin);
        if (this._netlistsvgReady) {
            console.log('NetlistSVG ready.');
        }
        this.setStatus(this._unreadyStatus() ?? kIdleStatus);
    }

    _unreadyStatus() {
        if (this._netlistsvgReady) {
            return null;
        }
        return isStaticMode(this.appState)
            ? 'The schematic is not available in saved reports.'
            : 'Init error: netlistsvg or its skin is missing from the page.';
    }

    // Web-only: mirror the layout timing cone here when the timing widget asks
    // to sync (see TimingWidget._applyCone).  Matches the schematic depth
    // inputs to the cone request and re-renders for the same target.  Called
    // from a single 'openroad-cone-sync' listener registered in main.js — kept
    // out of the constructor so listeners don't accumulate across designs.
    syncCone(detail = {}) {
        const faninEl = this.controls.querySelector('#schematic-fanin-depth');
        const fanoutEl = this.controls.querySelector('#schematic-fanout-depth');
        // The two views read a depth differently: the timing cone treats 0 as
        // unlimited and can have a direction switched off entirely, while
        // handleSchematicCone expands while d < depth, so 0 means "no
        // expansion".  Copying the number across verbatim turns the default
        // full cone into a target-only schematic.  Translate instead: a
        // disabled direction is 0, and unlimited becomes this control's
        // maximum — the server caps the cone at kMaxConeInsts regardless.
        const apply = (el, enabled, depth) => {
            if (!el) return;
            const max = parseInt(el.max, 10) || 10;
            if (enabled === false) {
                el.value = 0;
            } else if (depth !== undefined) {
                el.value = depth > 0 ? Math.min(depth, max) : max;
            }
        };
        apply(faninEl, detail.fanin, detail.fanin_depth);
        apply(fanoutEl, detail.fanout, detail.fanout_depth);
        // The cone's instance, which a path pin picks without selecting it.
        this.refresh(detail.inst_name);
        // Applying with "sync schematic" asks to see it, past a maximized pane.
        if (this.appState.focusComponent) {
            this.appState.focusComponent('SchematicWidget', { reveal: true });
        }
    }

    // ── Refresh ──────────────────────────────────────────────────────────────

    // Redraws the instance last asked for, including one a timing cone picked
    // without selecting it.
    _onRefresh() {
        return this.refresh(this._instName);
    }

    // Resolve to whether a schematic was drawn so callers can sequence updates.
    async refresh(instName = this.appState.selectedInstanceName) {
        this._instName = instName;
        if (!this._netlistsvgReady) {
            this.setStatus(this._unreadyStatus());
            return false;
        }

        if (!instName) {
            this.setStatus(kIdleStatus);
            return false;
        }

        const wm = this.appState.websocketManager;
        if (!wm) {
            this.setStatus('Waiting for server connection…');
            return false;
        }
        if (!this._displayed) {
            return this._deferLoad('refresh');
        }

        this.showTimingPath(null);
        const requestId = ++this._timingRequestId;
        const isCurrent = () => requestId === this._timingRequestId;
        this.setStatus(`Loading schematic for ${instName}…`);
        try {
            const data = await this._fetchCone(wm, instName, isCurrent);
            if (!data
                || await this.renderNetlist(data, isCurrent) === false
                || !isCurrent()) {
                return false;
            }
            // A fresh refresh replaces the expansion history.
            this._clearSchematicHistory();
            this._leaveTimingSchematic();
            return true;
        } catch (err) {
            if (isCurrent()) this.setStatus(`Error: ${err}`);
            return false;
        }
    }

    // Request the cone around `instName` at the panel's depths, shared by
    // refresh and double-click expansion. Resolves to null once `isCurrent`
    // fails, and to null with a status when the cone is empty.
    async _fetchCone(wm, instName, isCurrent) {
        const depth = (input) => {
            const value = parseInt(this.controls.querySelector(input).value, 10);
            return isNaN(value) ? 1 : value;
        };
        const request = {
            type: 'schematic_cone',
            inst_name: instName,
            fanin_depth: depth('#schematic-fanin-depth'),
            fanout_depth: depth('#schematic-fanout-depth'),
        };
        await wm.readyPromise;
        const data = await wm.request(request);
        if (!isCurrent()) {
            return null;
        }
        const cells = this._topModule(data)?.cells;
        if (!cells || Object.keys(cells).length === 0) {
            this.setStatus('No cells found for selected instance.');
            return null;
        }
        return data;
    }

    async _expandFromInstance(instName, previousSnapshot = null) {
        if (!instName) {
            return false;
        }

        if (!this._netlistsvgReady) {
            this.setStatus(this._unreadyStatus());
            return false;
        }

        const wm = this.appState.websocketManager;
        if (!wm) {
            this.setStatus('Waiting for server connection…');
            return false;
        }

        this.setStatus(`Expanding schematic from ${instName}…`);
        // The newest view load wins, as for path loads, refresh and Back; the
        // cone is also dropped if another render replaces its expansion base.
        const requestId = ++this._timingRequestId;
        const base = this._currentNetlist;
        const isCurrent = () => requestId === this._timingRequestId
            && this._currentNetlist === base;
        try {
            const data = await this._fetchCone(wm, instName, isCurrent);
            if (!data) {
                return false;
            }
            const netlist = base ? this._mergeSchematicNetlists(base, data) : data;
            if (await this.renderNetlist(netlist, isCurrent) === false) {
                return false;
            }
            // Record Back history only after expansion renders.
            this._pushSchematicHistory(previousSnapshot);
            this._leaveTimingSchematic();
            this._instName = instName;
            return true;
        } catch (err) {
            if (isCurrent()) this.setStatus(`Error: ${err}`);
            return false;
        }
    }

    _cloneJson(value) {
        return JSON.parse(JSON.stringify(value));
    }

    _topModule(netlist) {
        return netlist && netlist.modules && netlist.modules.top
            ? netlist.modules.top
            : null;
    }

    _ensureSchematicTopFields(top) {
        top.attributes = top.attributes || {};
        top.ports = top.ports || {};
        top.cells = top.cells || {};
        top.netnames = top.netnames || {};
    }

    _collectSchematicBits(top, bits) {
        const addBits = (values) => {
            if (!Array.isArray(values)) return;
            values.forEach((bit) => {
                if (Number.isInteger(bit)) bits.add(bit);
            });
        };

        Object.values(top.netnames || {}).forEach((net) => addBits(net.bits));
        Object.values(top.ports || {}).forEach((port) => addBits(port.bits));
        Object.values(top.cells || {}).forEach((cell) => {
            Object.values(cell.connections || {}).forEach(addBits);
        });
    }

    _remapSchematicBits(value, bitRemap) {
        if (Array.isArray(value)) {
            return value.map((item) => this._remapSchematicBits(item, bitRemap));
        }
        if (value && typeof value === 'object') {
            const remapped = {};
            for (const [key, item] of Object.entries(value)) {
                remapped[key] = this._remapSchematicBits(item, bitRemap);
            }
            return remapped;
        }
        if (Number.isInteger(value) && bitRemap.has(value)) {
            return bitRemap.get(value);
        }
        return value;
    }

    // Double-click expansion returns a separate cone. Merge it into the displayed
    // netlist while remapping numeric bits so new local nets cannot collide with
    // bits already used by the current schematic.
    _mergeSchematicNetlists(baseNetlist, addedNetlist) {
        const baseTop = this._topModule(baseNetlist);
        const addedTop = this._topModule(addedNetlist);
        if (!baseTop) {
            return this._cloneJson(addedNetlist);
        }
        if (!addedTop) {
            return this._cloneJson(baseNetlist);
        }

        // A committed netlist is never modified, so the merge shares the base's
        // cells, ports and nets, and copies only the maps it adds to.
        const mergedTop = {
            ...baseTop,
            ports: { ...baseTop.ports },
            cells: { ...baseTop.cells },
            netnames: { ...baseTop.netnames },
        };
        this._ensureSchematicTopFields(mergedTop);
        const merged = {
            ...baseNetlist,
            modules: { ...baseNetlist.modules, top: mergedTop },
        };

        const added = this._cloneJson(addedNetlist);
        const addedCloneTop = this._topModule(added);
        this._ensureSchematicTopFields(addedCloneTop);
        const addedBits = new Set();
        this._collectSchematicBits(addedCloneTop, addedBits);

        const usedBits = new Set();
        this._collectSchematicBits(mergedTop, usedBits);
        let nextBit = 1;
        for (const bit of usedBits) {
            nextBit = Math.max(nextBit, bit);
        }
        const allocateBit = () => {
            nextBit += 1;
            while (usedBits.has(nextBit)) {
                nextBit += 1;
            }
            usedBits.add(nextBit);
            return nextBit;
        };

        const bitRemap = new Map();
        for (const [netName, addedNet] of Object.entries(addedCloneTop.netnames)) {
            const netBits = Array.isArray(addedNet.bits) ? addedNet.bits : [];
            let mergedBits = null;
            if (Object.prototype.hasOwnProperty.call(mergedTop.netnames, netName)
                && Array.isArray(mergedTop.netnames[netName].bits)) {
                // Same net name means the added cone touches an existing wire.
                mergedBits = mergedTop.netnames[netName].bits;
            } else {
                // addedCloneTop is already a deep clone, so its nets can be
                // rebased and adopted into the merge result directly.
                mergedBits = netBits.map((bit) =>
                    Number.isInteger(bit) && bit > 1 ? allocateBit() : bit);
                addedNet.bits = mergedBits;
                mergedTop.netnames[netName] = addedNet;
            }

            netBits.forEach((bit, index) => {
                if (Number.isInteger(bit)
                    && bit > 1
                    && index < mergedBits.length) {
                    bitRemap.set(bit, mergedBits[index]);
                }
            });
        }

        // Anonymous dangling bits also need rebasing to avoid false connections.
        for (const bit of addedBits) {
            if (bit > 1 && !bitRemap.has(bit)) {
                bitRemap.set(bit, allocateBit());
            }
        }

        for (const [portName, port] of Object.entries(addedCloneTop.ports)) {
            if (Object.prototype.hasOwnProperty.call(mergedTop.ports, portName)) {
                continue;
            }
            if (Array.isArray(port.bits)) {
                port.bits = this._remapSchematicBits(port.bits, bitRemap);
            }
            mergedTop.ports[portName] = port;
        }

        for (const [cellName, cell] of Object.entries(addedCloneTop.cells)) {
            if (Object.prototype.hasOwnProperty.call(mergedTop.cells, cellName)) {
                continue;
            }
            if (cell.connections) {
                cell.connections = this._remapSchematicBits(
                    cell.connections,
                    bitRemap);
            }
            mergedTop.cells[cellName] = cell;
        }

        return merged;
    }

    setStatus(msg) {
        this.controls.querySelector('#schematic-status').textContent = msg;
    }

    // ── Image export ───────────────────────────────────────────────────────────

    _exportSvg() {
        if (!this._svgEl) { this.setStatus('No schematic to export.'); return; }
        const svg = svgToString(this._svgEl);
        downloadBlob(new Blob([svg], { type: 'image/svg+xml;charset=utf-8' }),
                     'schematic.svg');
    }

    async _exportPng() {
        if (!this._svgEl) { this.setStatus('No schematic to export.'); return; }
        try {
            const url = await rasterizeSvg(this._svgEl, 2);
            downloadUrl(url, 'schematic.png');
        } catch (e) {
            this.setStatus('PNG export failed.');
        }
    }

    async _copyImage() {
        if (!this._svgEl) { this.setStatus('No schematic to export.'); return; }
        try {
            const url = await rasterizeSvg(this._svgEl, 2);
            const ok = await copyPngToClipboard(url);
            this.setStatus(ok ? 'Schematic copied to clipboard.'
                              : 'Clipboard not available.');
        } catch (e) {
            this.setStatus('Copy failed.');
        }
    }

    // ── Render ───────────────────────────────────────────────────────────────

    _cellGroupForInstance(instName) {
        if (!this._svgEl || !instName) {
            return null;
        }

        // netlistsvg emits each cell group as "cell_<instance>".
        return this._svgEl.querySelector(`#${CSS.escape('cell_' + instName)}`);
    }

    _addCellHitTarget(group, bbox) {
        if (!bbox
            || bbox.width <= 0
            || bbox.height <= 0
            || !Number.isFinite(bbox.x)
            || !Number.isFinite(bbox.y)) {
            return;
        }

        // A group measured again after its panel showed may already have one.
        if (group.querySelector(':scope > [data-openroad-hit-target]')) {
            return;
        }

        // Capture clicks inside open gate shapes without scanning coordinates.
        group.insertBefore(svgEl('rect', {
            x: bbox.x,
            y: bbox.y,
            width: bbox.width,
            height: bbox.height,
            fill: 'transparent',
            stroke: 'none',
            'pointer-events': 'all',
            'data-openroad-hit-target': 'cell',
        }), group.firstChild);
    }

    _registerSvgCellHitTargets(instNames) {
        const records = [];
        for (const instName of instNames) {
            const group = this._cellGroupForInstance(instName);
            if (!group) continue;

            this._svgIdToInstName.set(group.id, instName);
            records.push({ group });
        }

        // Exclude labels from every body measurement in one layout pass.
        // Insert targets only after measuring all groups to avoid alternating
        // DOM writes and geometry reads for each cell before the first paint.
        const labels = records.flatMap(({ group }) =>
            Array.from(group.querySelectorAll('text')));
        this._measureHidden(labels, () => {
            for (const record of records) {
                try {
                    record.bbox = record.group.getBBox();
                } catch (_) {
                    // Hidden or otherwise unmeasurable groups have no target.
                }
            }
        });
        for (const { group, bbox } of records) {
            this._addCellHitTarget(group, bbox);
        }
    }

    async renderNetlist(yosysJson, isCurrent = null) {
        const generation = ++this._renderGeneration;
        const isLatestRender = () => generation === this._renderGeneration;
        const callerIsCurrent = () => !isCurrent || isCurrent();
        try {
            this.setStatus('Rendering…');

            // Rewrite recognized logic gates to skin types so netlistsvg can
            // place and route the upstream symbols natively.
            const renderJson = canonicalizeForSkin(yosysJson);

            // netlistsvg.render() is Promise-based in v1.x (async ELK layout),
            // but older versions used a callback: render(skin, json, done).
            // Support both so the widget works with either bundle.
            let svgString;
            const markupJson = escapeNetlistMarkup(renderJson);
            const result = this.netlistsvg.render(this.skin, markupJson);
            if (result && typeof result.then === 'function') {
                // Promise-based (v1.x)
                svgString = await result;
            } else {
                // Callback-based (older); wrap in a Promise
                svgString = await new Promise((resolve, reject) => {
                    this.netlistsvg.render(this.skin, markupJson, (err, svg) => {
                        if (err) reject(err); else resolve(svg);
                    });
                });
            }

            if (typeof svgString !== 'string' || !svgString.includes('<svg')) {
                throw new Error('render() did not return a valid SVG string');
            }
            // Drop renders superseded while netlistsvg was running.
            if (!isLatestRender() || !callerIsCurrent()) return false;

            // Commit the netlist only after its SVG is ready.
            this._currentNetlist = yosysJson;
            // A path load records its path again once this returns.
            this._shownPath = null;
            if (typeof window !== 'undefined') window.__lastSchematic = yosysJson;

            // Inject SVG into the viewport
            this._selectedCell = null;
            this.controls.querySelector('#schematic-zoom-to').disabled = true;
            this._svgIdToInstName.clear();
            this.svgContainer.innerHTML = svgString;
            this._svgEl = this.svgContainer.querySelector('svg');
            this._scopeSkinStyles();
            // Only create the label elements here. Placing them needs real
            // text metrics, which the browser has not computed yet, so the
            // layout/padding pass runs from the rAF pair below instead.
            this._ensureOpenRoadSymbolLabels(renderJson);

            // Build SVG-id → ODB instance-name map.
            // netlistsvg renders each cell with id="cell_<instName>", so we
            // check each known instance name against that pattern.
            const instNames = Object.keys(this._topModule(yosysJson)?.cells || {});
            this._registerSvgCellHitTargets(instNames);
            this._tagNetJunctionDots();
            if (this._svgEl) {
                // Remove any CSS size constraints — transform-based zoom handles sizing
                this._svgEl.style.maxWidth = '';
                this._svgEl.style.height = '';
                this._svgEl.style.display = 'block';
            }

            // Reset to identity, then fit once the browser has fully painted
            // the SVG. Two rAFs are used: the first lets the DOM update, the
            // second lets the layout engine commit real text dimensions. A
            // hidden panel measures nothing, so there the passes wait for
            // 'show', hit targets included.
            this._scale = 1;
            this._panX = 0;
            this._panY = 0;
            this._pendingLayout = {
                instNames,
                hitTargets: !this._displayed,
            };
            requestAnimationFrame(() => {
                if (!isLatestRender()) return;
                requestAnimationFrame(() => {
                    if (!isLatestRender()) return;
                    this._runPendingLayout();
                });
            });

            this.setStatus(cellCountStatus(instNames.length));
            // The new SVG has none of the previous overlay; re-draw it so a
            // cone expansion keeps the path visible. Sets its own status
            // message when a path is active.
            this._applyTimingPath();
            return true;
        } catch (err) {
            if (isLatestRender() && callerIsCurrent()) {
                console.error('NetlistSVG render failed:', err);
                this.setStatus(`Render error: ${err.message || err}`);
            }
            return false;
        }
    }

    // The passes that measure the rendered SVG: label placement, viewBox
    // padding and fit, plus the hit targets a hidden panel could not size.
    _runPendingLayout() {
        const pending = this._pendingLayout;
        if (!pending || !this._displayed) return;
        this._pendingLayout = null;
        if (pending.hitTargets) {
            this._registerSvgCellHitTargets(pending.instNames);
        }
        this._layoutInstanceLabels(pending.instNames);
        this._padSvgToContent();
        this.fitView();
    }

    _svgSkinAttribute(el, attrName) {
        // Browser SVG parsers may expose netlistsvg's `s:*` attributes either way.
        return el.getAttribute(`s:${attrName}`)
            || el.getAttributeNS(NETLISTSVG_NS, attrName);
    }

    _isInstanceLabel(label) {
        return label.getAttribute('data-openroad-label') === 'instance'
            || this._svgSkinAttribute(label, 'attribute') === 'ref';
    }

    // Hide `elements`, run `measure`, then restore each element's original
    // `display`. Measuring a symbol has to exclude the labels that get moved
    // around it, or the body bounds would chase the label being placed.
    _measureHidden(elements, measure) {
        const restore = [];
        for (const el of elements) {
            restore.push([el, el.getAttribute('display')]);
            el.setAttribute('display', 'none');
        }

        try {
            return measure();
        } finally {
            for (const [el, display] of restore) {
                if (display === null) el.removeAttribute('display');
                else el.setAttribute('display', display);
            }
        }
    }

    // netlistsvg writes net junction dots with an inline fill:#000, which no
    // stylesheet can re-point. Move it onto a class so the theme owns the
    // color, and leave the skin's hollow inversion bubbles alone. The fill
    // stays as a presentation attribute, which any stylesheet rule overrides
    // on the page; an export has no page CSS and would draw the dots hollow.
    _tagNetJunctionDots() {
        if (!this._svgEl) return;
        for (const dot of this._svgEl.querySelectorAll('circle[style]')) {
            const fill = dot.style.getPropertyValue('fill');
            if (!fill) continue;
            dot.style.removeProperty('fill');
            dot.setAttribute('fill', fill);
            dot.classList.add(NET_DOT_CLASS);
        }
    }

    // Label a gate symbol's pins with the design's pin names; netlistsvg only
    // labels generic boxes. The skin's pin markers are the group's children
    // and carry their own s:x/s:y, so placement needs no measuring. As
    // upstream, inputs sit left of the marker and outputs right of it.
    _addPortLabels(group, cell) {
        const markers = new Map();
        for (const el of group.children) {
            if (el.tagName === 'g') {
                markers.set(this._svgSkinAttribute(el, 'pid'), el);
            }
        }
        const dirs = cell.port_directions || {};
        for (const [pid, name] of Object.entries(cell.port_labels)) {
            const marker = markers.get(pid);
            if (!marker) continue;
            const x = parseFloat(this._svgSkinAttribute(marker, 'x'));
            const y = parseFloat(this._svgSkinAttribute(marker, 'y'));
            if (!Number.isFinite(x) || !Number.isFinite(y)) continue;

            const isInput = dirs[pid] === 'input';
            const anchor = isInput ? 'end' : 'start';
            const label = svgEl('text', {
                x: x + (isInput ? -3 : 4),
                y: y - 4,
                'text-anchor': anchor,
                'data-openroad-port': pid,
            });
            // Half the skin's 10px text keeps pin names proportionate to the
            // small gate symbols. Inline, since the skin's text rule beats a
            // presentation attribute.
            label.style.fontSize = '5px';
            label.style.textAnchor = anchor;
            label.style.pointerEvents = 'none';
            label.textContent = name || pid;
            group.appendChild(label);
        }
    }

    // Label each gate symbol with its instance name and its pins' real names.
    _ensureOpenRoadSymbolLabels(netlist) {
        if (!this._svgEl) return;

        const cells = this._topModule(netlist)?.cells || {};
        for (const [instName, cell] of Object.entries(cells)) {
            if (!cell.port_labels) continue;
            const displayName = (cell.attributes && cell.attributes.ref) || instName;
            const group = this._cellGroupForInstance(instName);
            if (!group) continue;

            let label = this._instanceLabelForGroup(group);
            if (!label) {
                const symbolWidth = parseFloat(this._svgSkinAttribute(group, 'width'));
                label = svgEl('text', {
                    x: Number.isFinite(symbolWidth) ? symbolWidth / 2 : 15,
                    y: -4,
                });
                label.setAttributeNS(NETLISTSVG_NS, 's:attribute', 'ref');
            }

            this._addPortLabels(group, cell);
            this._setInstanceLabelText(label, displayName);
            label.setAttribute('class', 'nodelabel');
            label.setAttribute('data-openroad-label', 'instance');
            label.setAttribute('pointer-events', 'none');
            group.appendChild(label);
        }
    }

    _instanceLabelLines(name) {
        const text = String(name);
        const maxLineChars = 22;
        if (text.length <= maxLineChars) return [text];

        const lines = [];
        let remaining = text;
        while (remaining.length > maxLineChars) {
            let breakAt = -1;
            for (let i = maxLineChars; i >= 12; --i) {
                if ('.$_/]'.includes(remaining[i])) {
                    breakAt = i + 1;
                    break;
                }
            }
            if (breakAt === -1) breakAt = maxLineChars;
            lines.push(remaining.slice(0, breakAt));
            remaining = remaining.slice(breakAt);
        }
        if (remaining.length > 0) lines.push(remaining);
        return lines;
    }

    _setInstanceLabelText(label, name) {
        label.textContent = '';
        for (const line of this._instanceLabelLines(name)) {
            const tspan = svgEl('tspan', {});
            tspan.textContent = line;
            label.appendChild(tspan);
        }
    }

    _instanceLabelForGroup(group) {
        for (const text of group.querySelectorAll('text')) {
            if (this._isInstanceLabel(text)) {
                return text;
            }
        }
        return null;
    }

    _setLabelPosition(label, placement) {
        label.setAttribute('x', String(placement.x));
        label.setAttribute('y', String(placement.y));
        label.style.textAnchor = placement.anchor;
        const tspans = label.querySelectorAll('tspan');
        tspans.forEach((tspan, index) => {
            tspan.setAttribute('x', String(placement.x));
            tspan.setAttribute('dy', index === 0 ? '0' : '1.1em');
        });
    }

    _expandedScreenRect(el, padding = 2) {
        return expandRect(el.getBoundingClientRect(), padding);
    }

    // Both rects come from expandRect, so they always carry finite edges; an
    // unmeasurable element still yields NaN, which scores as no overlap.
    _rectOverlapArea(a, b) {
        const width = Math.max(0, Math.min(a.right, b.right) - Math.max(a.left, b.left));
        const height = Math.max(0, Math.min(a.bottom, b.bottom) - Math.max(a.top, b.top));
        return Number.isFinite(width) && Number.isFinite(height) ? width * height : 0;
    }

    // An OpenROAD label has a tspan per line; netlistsvg's own has one line.
    _labelLineCount(label) {
        return Math.max(label.querySelectorAll('tspan').length, 1);
    }

    _labelPlacementCandidates(bodyBounds, label) {
        const centerX = bodyBounds.x + bodyBounds.width / 2;
        const centerY = bodyBounds.y + bodyBounds.height / 2;
        const lineHeight = 11;
        const labelOffset = (this._labelLineCount(label) - 1) * lineHeight;
        const topGap = 14;
        return [
            { x: centerX, y: bodyBounds.y - topGap - labelOffset, anchor: 'middle', preference: 0 },
            { x: centerX, y: bodyBounds.y + bodyBounds.height + 14, anchor: 'middle', preference: 12 },
            {
                x: bodyBounds.x + bodyBounds.width + 10,
                y: centerY + 4 - labelOffset / 2,
                anchor: 'start',
                preference: 24,
            },
            {
                x: bodyBounds.x - 10,
                y: centerY + 4 - labelOffset / 2,
                anchor: 'end',
                preference: 24,
            },
            { x: centerX, y: centerY + 4 - labelOffset / 2, anchor: 'middle', preference: 80 },
        ];
    }

    _wireObstacleRects(cellGroups) {
        if (!this._svgEl) return [];
        // Rescanning every cell per wire is O(wires × cells); walking up from
        // the wire against a Set is O(tree depth) instead.
        const cellSet = new Set(cellGroups);
        const insideCell = (element) => {
            for (let el = element; el && el !== this._svgEl;
                 el = el.parentElement) {
                if (cellSet.has(el)) return true;
            }
            return false;
        };

        return Array.from(this._svgEl.querySelectorAll('path,line,polyline'))
            .filter((element) => !insideCell(element))
            .map((element) => element.getBoundingClientRect())
            .filter((rect) => rect.width > 0 || rect.height > 0)
            .map((rect) => expandRect(rect, 5));
    }

    // NetlistSVG uses fixed skin label locations; reposition instance labels
    // after layout so names stay readable near ports, wires, and other text.
    _layoutInstanceLabels(instNames) {
        if (!this._svgEl) return;

        const records = [];
        for (const instName of instNames) {
            const group = this._cellGroupForInstance(instName);
            if (!group) continue;
            const label = this._instanceLabelForGroup(group);
            if (label) records.push({ group, label });
        }
        if (records.length === 0) return;

        const cellGroups = records.map(({ group }) => group);
        const movableLabels = new Set(records.map(({ label }) => label));
        const bodyBounds = new Map();
        let wireRects;
        let occupiedRects;
        // Hide all movable labels before measuring, then restore them together
        // so body measurements do not alternate DOM writes and layout reads.
        this._measureHidden(movableLabels, () => {
            wireRects = this._wireObstacleRects(cellGroups);
            // Treat existing text, wires, and cell bodies as label obstacles.
            occupiedRects = Array.from(this._svgEl.querySelectorAll('text'))
                .filter((text) => !movableLabels.has(text))
                .map((text) => this._expandedScreenRect(text, 2))
                .filter((rect) => rect.width > 0 && rect.height > 0);
            for (const record of records) {
                try {
                    const rect = this._expandedScreenRect(record.group, 5);
                    if (rect.width > 0 && rect.height > 0) occupiedRects.push(rect);
                } catch (_) {
                    // Ignore groups that cannot be measured yet.
                }
                try {
                    bodyBounds.set(record, record.group.getBBox());
                } catch (_) {
                    // Skip label placement for groups without measurable bounds.
                }
            }
        });

        // Pre-measure each group once. Calling getBoundingClientRect() from
        // inside the comparator would force a synchronous layout on every
        // comparison (O(N log N) reflows during the sort).
        const groupRects = new Map(
            records.map((r) => [r, r.group.getBoundingClientRect()]));
        records.sort((a, b) => {
            const rectA = groupRects.get(a);
            const rectB = groupRects.get(b);
            return rectA.top - rectB.top || rectA.left - rectB.left;
        });

        for (const record of records) {
            const bounds = bodyBounds.get(record);
            record.placements = bounds
                ? this._labelPlacementCandidates(bounds, record.label)
                    .map((candidate) => ({ candidate }))
                : [];
        }

        // Measure each placement option in a batch to preserve SVG text metrics
        // and transforms without alternating writes and reads for every label.
        const placementCount = Math.max(...records.map((record) => record.placements.length));
        for (let index = 0; index < placementCount; index += 1) {
            for (const record of records) {
                const placement = record.placements[index];
                if (placement) this._setLabelPosition(record.label, placement.candidate);
            }
            for (const record of records) {
                const placement = record.placements[index];
                if (placement) placement.rect = this._expandedScreenRect(record.label, 3);
            }
        }

        for (const record of records) {
            let best = null;
            for (const { candidate, rect } of record.placements) {
                const wireOverlap = wireRects.reduce(
                    (sum, wire) => sum + this._rectOverlapArea(rect, wire),
                    0);
                const overlap = occupiedRects.reduce(
                    (sum, occupied) => sum + this._rectOverlapArea(rect, occupied),
                    0);
                // Prefer avoiding wires first, then labels/cell bodies; placement
                // preference only breaks ties between similarly clear positions.
                const score = wireOverlap * 1000 + overlap * 100 + candidate.preference;
                if (!best || score < best.score) best = { candidate, score, rect };
                if (wireOverlap === 0 && overlap === 0 && score === candidate.preference) {
                    break;
                }
            }

            if (best) {
                this._setLabelPosition(record.label, best.candidate);
                occupiedRects.push(expandRect(best.rect, 1));
            }
        }
    }

    _unionSvgRect(bounds, rect) {
        if (!rect
            || !Number.isFinite(rect.x)
            || !Number.isFinite(rect.y)
            || !Number.isFinite(rect.right)
            || !Number.isFinite(rect.bottom)
            || rect.right <= rect.x
            || rect.bottom <= rect.y) {
            return bounds;
        }

        if (!bounds) return { ...rect };
        bounds.x = Math.min(bounds.x, rect.x);
        bounds.y = Math.min(bounds.y, rect.y);
        bounds.right = Math.max(bounds.right, rect.right);
        bounds.bottom = Math.max(bounds.bottom, rect.bottom);
        return bounds;
    }

    _rectToSvgRect(rect, transform) {
        if (!this._svgEl
            || !transform
            || !rect
            || !Number.isFinite(rect.x)
            || !Number.isFinite(rect.y)
            || !Number.isFinite(rect.width)
            || !Number.isFinite(rect.height)
            || rect.width <= 0
            || rect.height <= 0) {
            return null;
        }

        try {
            const point = this._svgEl.createSVGPoint();
            const corners = [
                [rect.x, rect.y],
                [rect.x + rect.width, rect.y],
                [rect.x + rect.width, rect.y + rect.height],
                [rect.x, rect.y + rect.height],
            ].map(([x, y]) => {
                point.x = x;
                point.y = y;
                return point.matrixTransform(transform);
            });
            const xs = corners.map((corner) => corner.x);
            const ys = corners.map((corner) => corner.y);
            return {
                x: Math.min(...xs),
                y: Math.min(...ys),
                right: Math.max(...xs),
                bottom: Math.max(...ys),
            };
        } catch (_) {
            return null;
        }
    }

    _localRectToSvgRect(element, rect) {
        const svgCtm = this._svgEl && this._svgEl.getCTM();
        const elementCtm = element.getCTM && element.getCTM();
        if (!svgCtm || !elementCtm) return null;

        try {
            return this._rectToSvgRect(rect, svgCtm.inverse().multiply(elementCtm));
        } catch (_) {
            return null;
        }
    }

    _openRoadLabelBounds() {
        if (!this._svgEl) return null;

        let bounds = null;
        for (const label of this._svgEl.querySelectorAll('text[data-openroad-label="instance"]')) {
            const tspans = Array.from(label.querySelectorAll('tspan'));
            const lines = tspans.length > 0
                ? tspans.map((tspan) => tspan.textContent || '')
                : [label.textContent || ''];
            const fontSize = parseFloat(label.style.fontSize || label.getAttribute('font-size') || '10') || 10;
            const lineHeight = fontSize * 1.25;
            const charWidth = fontSize * 0.75;
            const maxChars = lines.reduce((max, line) => Math.max(max, line.length), 1);
            const textWidth = maxChars * charWidth;
            const lineCount = Math.max(lines.length, 1);
            const x = parseFloat(label.getAttribute('x') || '0');
            const y = parseFloat(label.getAttribute('y') || '0');
            const anchor = label.style.textAnchor
                || label.getAttribute('text-anchor')
                || 'start';
            const left = anchor === 'middle'
                ? x - textWidth / 2
                : (anchor === 'end' ? x - textWidth : x);
            const padding = fontSize * 1.25;
            const rect = {
                x: left - padding,
                y: y - fontSize * 1.35 - padding,
                width: textWidth + padding * 2,
                height: fontSize * 1.7 + (lineCount - 1) * lineHeight + padding * 2,
            };
            bounds = this._unionSvgRect(bounds, this._localRectToSvgRect(label, rect));
        }
        return bounds;
    }

    _svgContentElements() {
        if (!this._svgEl) return [];

        return Array.from(this._svgEl.querySelectorAll(
            `g[id^="cell_"],text,${SVG_SHAPES}`))
            .filter((element) => {
                const cellGroup = element.closest('g[id^="cell_"]');
                return !cellGroup || cellGroup === element;
            });
    }

    // Every element's screen box maps back to SVG space through the same
    // screen transform, so it is inverted once.
    _svgContentBoundsFromScreen() {
        const ctm = this._svgEl && this._svgEl.getScreenCTM();
        if (!ctm) return null;
        let toSvg;
        try {
            toSvg = ctm.inverse();
        } catch (_) {
            return null;
        }

        let bounds = null;
        for (const element of this._svgContentElements()) {
            const screenRect = element.getBoundingClientRect();
            bounds = this._unionSvgRect(bounds, this._rectToSvgRect({
                x: screenRect.left,
                y: screenRect.top,
                width: screenRect.width,
                height: screenRect.height,
            }, toSvg));
        }
        return bounds;
    }

    // Repositioned labels may extend outside NetlistSVG's original viewBox, so
    // recompute content bounds after label layout before fitting the schematic.
    _padSvgToContent() {
        if (!this._svgEl) return;

        try {
            // The root bbox is already the union of every child's bbox in SVG
            // space. The other two passes are not redundant with it: the screen
            // pass picks up stroke width and real text metrics that getBBox
            // omits, and the label pass estimates extents analytically for
            // labels the browser has not laid out yet.
            let bounds = this._unionSvgRect(
                null, boundsFromBBox(this._svgEl.getBBox()));
            bounds = this._unionSvgRect(bounds, this._openRoadLabelBounds());
            bounds = this._unionSvgRect(bounds, this._svgContentBoundsFromScreen());
            if (!bounds) return;

            const padding = 32;
            const x = Math.floor(bounds.x - padding);
            const y = Math.floor(bounds.y - padding);
            const width = Math.ceil(bounds.right - bounds.x + padding * 2);
            const height = Math.ceil(bounds.bottom - bounds.y + padding * 2);

            this._svgEl.setAttribute('viewBox', `${x} ${y} ${width} ${height}`);
            this._svgEl.setAttribute('width', String(width));
            this._svgEl.setAttribute('height', String(height));
            this._svgEl.setAttribute('overflow', 'visible');
            this._svgEl.style.overflow = 'visible';
        } catch (_) {
            // Measurement can fail if the SVG has not been attached or rendered yet.
        }
    }

    // netlistsvg's skin embeds a <style> with unscoped element selectors
    // (e.g. `svg { fill:none; stroke:#000 }`, `text { fill:#000 }`). A <style>
    // inside an inline SVG is NOT scoped to that SVG -- once injected into the
    // page its rules apply document-wide, clobbering the fill/stroke of every
    // other inline-SVG icon in the app (the inspector/ruler buttons rendered as
    // black, unfilled outlines). Prefix each rule with the widget's container
    // class so the skin only styles this schematic.
    _scopeSkinStyles() {
        if (!this._svgEl) return;
        const scope = '.schematic-widget';
        // Recurse so selectors nested inside @media/@supports blocks (which
        // expose .cssRules but no .selectorText) are scoped too.
        const scopeRules = (rules) => {
            for (const rule of rules) {
                if (rule.selectorText) {
                    rule.selectorText = scopeCssSelector(rule.selectorText, scope);
                } else if (rule.cssRules) {
                    scopeRules(rule.cssRules);
                }
            }
        };
        for (const styleEl of this._svgEl.querySelectorAll('style')) {
            const sheet = styleEl.sheet;
            if (!sheet) continue;
            try {
                scopeRules(sheet.cssRules);
            } catch (e) {
                continue;  // Should not happen for same-origin inline styles.
            }
        }
    }
}

// Prefix every comma-separated selector in `selectorText` with `scope` so the
// rule only matches descendants of the scope container. Idempotent: a selector
// already carrying the scope is left untouched, so a re-render never nests the
// prefix. "Already scoped" means it begins with `scope` and the next character
// is not part of an identifier -- so `.scope`, `.scope svg`, `.scope>svg` and
// `.scope.active` are kept, while a different class like `.scope-foo` is still
// scoped.
export function scopeCssSelector(selectorText, scope) {
    return selectorText
        .split(',')
        .map((sel) => {
            const trimmed = sel.trim();
            if (!trimmed) return '';
            const after = trimmed.charAt(scope.length);
            const alreadyScoped = trimmed.startsWith(scope)
                && (after === '' || !/[\w-]/.test(after));
            return alreadyScoped ? trimmed : `${scope} ${trimmed}`;
        })
        .filter(Boolean)
        .join(', ');
}

// ── Skin canonicalization ──────────────────────────────────────────────────
//
// The server tags recognized combinational and register cells with `gate_kind`.
// Rewrite them to the custom skin's types and port ids before rendering.

// gate_kind -> skin symbol type (a Yosys primitive alias the skin recognizes).
const SKIN_SIMPLE_TYPE = {
    and: '$_AND_', nand: '$_NAND_', or: '$_OR_', nor: '$_NOR_',
    xor: '$_XOR_', xnor: '$_XNOR_', not: '$_NOT_', buf: '$_BUF_',
};

// Compound gate types the skin actually draws.  Unsupported arities are left as
// labelled generic boxes (which keep the design's real pin names).
const SKIN_COMPOUND_TYPES = new Set([
    'aoi21', 'aoi22', 'aoi211', 'aoi221', 'aoi222', 'aoi33',
    'oai21', 'oai22', 'oai211', 'oai221', 'oai222', 'oai33',
]);

// Wider (>2-input) basic gates the skin draws, named kind+arity.  2-input gates
// use the Yosys primitive aliases in SKIN_SIMPLE_TYPE instead.
const SKIN_MULTI_TYPES = new Set([
    'and3', 'and4', 'or3', 'or4', 'nand3', 'nand4', 'nor3', 'nor4',
]);

const SKIN_REGISTER_TYPE = new Map([
    ['dff', '$_DFF_'],
    ['dffr', '$dffr'],
    ['dffs', '$dffs'],
]);
const PID_LETTERS = ['A', 'B', 'C', 'D', 'E', 'F'];

// Rewrite one cell to a custom-skin gate symbol when it carries a recognized
// `gate_kind`: set its `type` to the canonical symbol name and remap its
// `connections`/`port_directions` keys to the symbol's port ids.  Pins not part
// of the gate (power/ground) are dropped.  Cells that aren't recognized — or
// whose computed type has no symbol — are returned unchanged so they render as
// a labelled generic box with their real pin names.
export function canonicalizeCell(cell) {
    const kind = cell && cell.gate_kind;
    if (!kind) return cell;

    const dirs = cell.port_directions || {};
    let outPin = null;
    const inPins = [];
    for (const [pin, dir] of Object.entries(dirs)) {
        if (dir === 'output' && outPin === null) outPin = pin;
        else if (dir === 'input') inPins.push(pin);
    }

    let type;
    const pidOf = {};  // real pin name -> symbol port id

    if (SKIN_REGISTER_TYPE.has(kind)) {
        const gatePorts = cell.gate_ports;
        if (!gatePorts || typeof gatePorts !== 'object'
            || Array.isArray(gatePorts) || Object.keys(gatePorts).length === 0) {
            return cell;
        }
        // Registers use explicit skin aliases; plain dff/dffr/dffs can render
        // as generic boxes in some netlistsvg paths.
        type = SKIN_REGISTER_TYPE.get(kind);
        for (const [symbolPort, realPort] of Object.entries(gatePorts)) {
            if (typeof realPort !== 'string' || realPort.length === 0) return cell;
            // The server names the clock CK; the skin's clock pin is C.
            pidOf[realPort] = symbolPort === 'CK' ? 'C' : symbolPort;
        }
    } else if (kind === 'aoi' || kind === 'oai') {
        const terms = Array.isArray(cell.gate_terms) ? cell.gate_terms : [];
        if (!terms.length) return cell;
        const sizes = terms.map((t) => t.length);
        type = kind + sizes.slice().sort((a, b) => b - a).join('');
        if (!SKIN_COMPOUND_TYPES.has(type)) return cell;
        // Assign input pids term-by-term, smallest term first (so a 1-pin
        // literal term gets 'A'); matches the symbol's port layout.
        const ordered = terms.map((t) => t.slice())
            .sort((a, b) => a.length - b.length);
        let i = 0;
        for (const term of ordered) {
            for (const pin of term) {
                pidOf[pin] = PID_LETTERS[i] || ('I' + i);
                i++;
            }
        }
    } else {
        const n = inPins.length;
        if (kind === 'not' || kind === 'buf') {
            type = SKIN_SIMPLE_TYPE[kind];          // 1-input
        } else if (n <= 2) {
            type = SKIN_SIMPLE_TYPE[kind];          // 2-input Yosys primitive
        } else {
            type = kind + n;                        // wider gate, e.g. nand3
            if (!SKIN_MULTI_TYPES.has(type)) return cell;
        }
        if (!type) return cell;
        inPins.forEach((pin, idx) => { pidOf[pin] = PID_LETTERS[idx] || ('I' + idx); });
    }
    // Register Q/QN aliases are already explicit; other gates use Y.
    if (outPin !== null && !pidOf[outPin]) pidOf[outPin] = 'Y';

    const conns = cell.connections || {};
    const newConns = {};
    const newDirs = {};
    for (const [pin, bits] of Object.entries(conns)) {
        if (pidOf[pin]) newConns[pidOf[pin]] = bits;
    }
    for (const [pin, dir] of Object.entries(dirs)) {
        if (pidOf[pin]) newDirs[pidOf[pin]] = dir;
    }
    // Keep the real pin name for each symbol port id so the viewer can label
    // the symbol with the design's pin names (netlistsvg ignores this field).
    const portLabels = {};
    for (const [pin, pid] of Object.entries(pidOf)) portLabels[pid] = pin;
    return {
        ...cell, type,
        connections: newConns, port_directions: newDirs,
        port_labels: portLabels,
    };
}

// Return a copy of the netlist with every key and string escaped for markup.
// netlistsvg writes names into the SVG's attributes and text unescaped; the
// browser decodes them back, so ids and labels still carry the real names.
function escapeNetlistMarkup(value) {
    if (typeof value === 'string') return escapeMarkup(value);
    if (Array.isArray(value)) return value.map(escapeNetlistMarkup);
    if (value && typeof value === 'object') {
        return Object.fromEntries(Object.entries(value).map(
            ([key, item]) => [escapeMarkup(key), escapeNetlistMarkup(item)]));
    }
    return value;
}

// Return a copy of the netlist with recognized logic gates rewritten to the
// custom skin's gate symbols.  Cell keys (instance names) are preserved so
// selection/inspect keep working.
export function canonicalizeForSkin(json) {
    const top = json && json.modules && json.modules.top;
    if (!top || !top.cells) return json;
    const cells = {};
    for (const [name, cell] of Object.entries(top.cells)) {
        cells[name] = canonicalizeCell(cell);
    }
    return { ...json, modules: { ...json.modules, top: { ...top, cells } } };
}

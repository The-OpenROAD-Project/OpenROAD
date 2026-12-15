// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Right-button drag gestures on the layout, after KLayout's: a drag downward
// zooms to the box it draws, up-left zooms out, and up-right fits the design.

// Drag length, in CSS px, past which a right press is a gesture, not a click.
const kGestureThresholdPx = 10;
// Drag length per extra zoom-out level.
const kZoomOutStepPx = 100;

const kLabelOffsetPx = 12;
const kViewportMarginPx = 4;

// What releasing at (dx, dy) from the press would do, in screen coordinates
// (y down): {mode: 'none' | 'box' | 'zoomOut' | 'fit', levels}.
export function classifyZoomGesture(dx, dy, maxZoomOutLevels = Infinity) {
    const length = Math.hypot(dx, dy);
    if (length < kGestureThresholdPx) {
        return { mode: 'none', levels: 0 };
    }
    // A flat box drawn slightly upward is still a box, but no steeper than 45°.
    if (dy > -Math.min(kGestureThresholdPx, Math.abs(dx))) {
        return { mode: 'box', levels: 0 };
    }
    // A drag close to straight up zooms out, but 45° up-right already fits.
    if (dx >= Math.min(kGestureThresholdPx, -dy)) {
        return { mode: 'fit', levels: 0 };
    }
    const wanted = 1 + Math.floor(length / kZoomOutStepPx);
    const levels = Math.max(0, Math.min(wanted, Math.floor(maxZoomOutLevels)));
    return { mode: 'zoomOut', levels };
}

export function zoomGestureLabel({ mode, levels }) {
    if (mode === 'fit') {
        return 'Fit';
    }
    if (mode !== 'zoomOut') {
        return '';
    }
    return levels > 0 ? `Zoom out ×${2 ** levels}` : 'Zoom out (min)';
}

// Below the cursor, on the side facing the drag's start, kept in the viewport.
export function placeZoomGestureLabel({ x, y, mode, width, height, viewW, viewH }) {
    const left = mode === 'fit'
        ? x - kLabelOffsetPx - width : x + kLabelOffsetPx;
    const top = y + kLabelOffsetPx;
    const clamp = (v, max) =>
        Math.max(kViewportMarginPx, Math.min(v, max - kViewportMarginPx));
    return { left: clamp(left, viewW - width), top: clamp(top, viewH - height) };
}

// Installs the gestures on a Leaflet map; returns a function that removes them.
// `onClick(e, latlng)` gets a right click without a drag over the map.
export function installZoomGesture(map, { onFit, onClick }) {
    const container = map.getContainer();
    const abort = new AbortController();
    const { signal } = abort;
    let ready = false;         // the map has a view to convert points with
    let start = null;          // client coords of the press; null when closed
    let last = null;           // latest move once the press became a drag
    let pressedOnMap = false;  // right press on the map, menu event not seen
    let menuOwed = false;      // released, with the menu event still to come
    let band = null;
    let label = null;
    let labelSize = null;      // measured only when the label's text changes

    const markReady = () => {
        ready = true;
    };
    map.whenReady(markReady);

    // Converted on release, so the result matches what is on screen even if
    // the wheel zoomed the map during the drag.
    const latLngAt = (x, y) =>
        map.mouseEventToLatLng({ clientX: x, clientY: y });
    const overMap = (e) => {
        const rect = container.getBoundingClientRect();
        return e.clientX >= rect.left && e.clientX <= rect.right
            && e.clientY >= rect.top && e.clientY <= rect.bottom;
    };
    const classify = (e) => classifyZoomGesture(
        e.clientX - start.x, e.clientY - start.y,
        map.getZoom() - map.getMinZoom());
    const overlay = (className) => {
        const el = document.createElement('div');
        el.className = className;
        document.body.appendChild(el);
        return el;
    };
    const setShown = (el, shown) => {
        if (el) {
            el.style.display = shown ? '' : 'none';
        }
    };

    function render(e, g) {
        const text = zoomGestureLabel(g);
        if (g.mode === 'box') {
            if (!band) {
                band = overlay('rubber-band');
            }
            band.style.left = Math.min(start.x, e.clientX) + 'px';
            band.style.top = Math.min(start.y, e.clientY) + 'px';
            band.style.width = Math.abs(e.clientX - start.x) + 'px';
            band.style.height = Math.abs(e.clientY - start.y) + 'px';
        }
        setShown(band, g.mode === 'box');
        setShown(label, text !== '');
        if (text) {
            if (!label) {
                label = overlay('zoom-gesture-label');
            }
            if (label.textContent !== text) {
                label.textContent = text;
                labelSize = label.getBoundingClientRect();
            }
            const { width, height } = labelSize;
            const { left, top } = placeZoomGestureLabel({
                x: e.clientX, y: e.clientY, mode: g.mode, width, height,
                viewW: window.innerWidth, viewH: window.innerHeight,
            });
            label.style.left = left + 'px';
            label.style.top = top + 'px';
        }
    }

    function end() {
        if (!start) {
            return;
        }
        band?.remove();
        label?.remove();
        band = null;
        label = null;
        start = null;
        last = null;
        map.dragging.enable();
    }

    function release(e, g, from) {
        if (g.mode === 'box') {
            const p1 = latLngAt(from.x, from.y);
            const p2 = latLngAt(e.clientX, e.clientY);
            map.fitBounds([
                [Math.min(p1.lat, p2.lat), Math.min(p1.lng, p2.lng)],
                [Math.max(p1.lat, p2.lat), Math.max(p1.lng, p2.lng)],
            ]);
        } else if (g.mode === 'zoomOut' && g.levels > 0) {
            map.setZoomAround(latLngAt(from.x, from.y), map.getZoom() - g.levels);
        } else if (g.mode === 'fit') {
            onFit();
        }
    }

    // The zoom-out levels left depend on the zoom, which the wheel can change
    // while the pointer stays still.
    const rerender = () => {
        if (last) {
            render(last, classify(last));
        }
    };
    map.on('zoomend', rerender);

    // On Windows the menu event follows the release, on whatever element is
    // under the cursor by then, so a gesture ending off the map needs this.
    window.addEventListener('contextmenu', (e) => {
        if (start || menuOwed) {
            e.preventDefault();
            e.stopPropagation();
        }
        // Linux and macOS send it on the press, so the release owes none.
        pressedOnMap = false;
        menuOwed = false;
    }, { capture: true, signal });

    // A menu event no gesture claimed: Ctrl+click on macOS, or the menu key.
    container.addEventListener('contextmenu', (e) => {
        e.preventDefault();
        if (ready && overMap(e)) {
            onClick(e, latLngAt(e.clientX, e.clientY));
        }
    }, { signal });

    // After any press or key the owed menu event is not coming (a release off
    // the window), and the menu key's own event must get through.
    window.addEventListener('mousedown', (e) => {
        menuOwed = false;
        if (e.button === 2) {
            end();
            pressedOnMap = false;
        }
    }, { capture: true, signal });

    container.addEventListener('mousedown', (e) => {
        if (e.button !== 2 || !ready) {
            return;
        }
        pressedOnMap = true;
        start = { x: e.clientX, y: e.clientY };
        map.dragging.disable();
    }, { signal });

    // Captured: a page handler that stops them must not hang the gesture.
    window.addEventListener('mousemove', (e) => {
        if (!start) {
            return;
        }
        const g = classify(e);
        // A press stays a click until it first moves past the threshold.
        if (!last && g.mode === 'none') {
            return;
        }
        last = e;
        render(e, g);
    }, { capture: true, signal });

    window.addEventListener('mouseup', (e) => {
        if (e.button !== 2) {
            return;
        }
        if (pressedOnMap) {
            pressedOnMap = false;
            menuOwed = true;
        }
        if (!start) {
            return;
        }
        const g = classify(e);
        const dragged = last !== null || g.mode !== 'none';
        const from = start;
        end();
        if (dragged) {
            release(e, g, from);
        } else if (overMap(e)) {
            onClick(e, latLngAt(e.clientX, e.clientY));
        }
    }, { capture: true, signal });

    window.addEventListener('keydown', (e) => {
        menuOwed = false;
        if (start && e.key === 'Escape') {
            e.preventDefault();
            e.stopPropagation();
            end();
        }
    }, { capture: true, signal });

    window.addEventListener('blur', end, { signal });

    return () => {
        end();
        abort.abort();
        map.off('zoomend', rerender);
        map.off('load', markReady);
    };
}

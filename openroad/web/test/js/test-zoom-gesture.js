// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import { dom, waitForMicrotasks } from './setup-dom.js';
import { classifyZoomGesture, installZoomGesture, placeZoomGestureLabel,
         zoomGestureLabel } from '../../src/zoom-gesture.js';

describe('classifyZoomGesture', () => {
    const mode = (dx, dy) => classifyZoomGesture(dx, dy).mode;

    it('needs 10 px of travel in any direction', () => {
        assert.equal(mode(2, -2), 'none');
        assert.equal(mode(9, 0), 'none');
        assert.equal(mode(0, -9), 'none');
        assert.equal(mode(7, 7), 'none');
        assert.equal(mode(10, 0), 'box');
        assert.equal(mode(0, -10), 'zoomOut');
        assert.equal(mode(-8, -8), 'zoomOut');
    });

    it('draws a box on either downward quadrant', () => {
        assert.equal(mode(40, 30), 'box');
        assert.equal(mode(-40, 30), 'box');
    });

    // A wide box ending a few pixels above its start must not zoom out.
    it('keeps a flat drag a box', () => {
        assert.equal(mode(-120, -3), 'box');
        assert.equal(mode(-120, -9), 'box');
        assert.equal(mode(-120, -10), 'zoomOut');
        assert.equal(mode(120, -9), 'box');
    });

    // A short diagonal drag must not zoom into a box a few pixels wide.
    it('never takes a 45° upward drag for a box', () => {
        assert.equal(mode(-8, -8), 'zoomOut');
        assert.equal(mode(8, -8), 'fit');
        assert.equal(mode(-9, -5), 'box');
        assert.equal(mode(9, -5), 'box');
        assert.equal(mode(5, -9), 'zoomOut');
    });

    it('fits up-right and zooms out up-left', () => {
        assert.equal(mode(30, -30), 'fit');
        assert.equal(mode(10, -120), 'fit');
        assert.equal(mode(-30, -30), 'zoomOut');
    });

    it('zooms out on a drag close to straight up', () => {
        assert.equal(mode(0, -30), 'zoomOut');
        assert.equal(mode(9, -120), 'zoomOut');
    });

    it('zooms out one more level per 100 px of drag', () => {
        assert.equal(classifyZoomGesture(-30, -30).levels, 1);
        assert.equal(classifyZoomGesture(-120, -90).levels, 2);
        assert.equal(classifyZoomGesture(-150, -150).levels, 3);
    });

    it('never zooms out past the levels left', () => {
        assert.equal(classifyZoomGesture(-300, -300, 2).levels, 2);
        assert.equal(classifyZoomGesture(-300, -300, 2.5).levels, 2);
        assert.equal(classifyZoomGesture(-300, -300, 0).levels, 0);
        assert.equal(classifyZoomGesture(-300, -300, -1).levels, 0);
    });
});

describe('zoomGestureLabel', () => {
    it('names the action a release would take', () => {
        assert.equal(zoomGestureLabel({ mode: 'fit', levels: 0 }), 'Fit');
        assert.equal(zoomGestureLabel({ mode: 'zoomOut', levels: 1 }),
                     'Zoom out ×2');
        assert.equal(zoomGestureLabel({ mode: 'zoomOut', levels: 3 }),
                     'Zoom out ×8');
        assert.equal(zoomGestureLabel({ mode: 'zoomOut', levels: 0 }),
                     'Zoom out (min)');
        assert.equal(zoomGestureLabel({ mode: 'box', levels: 0 }), '');
        assert.equal(zoomGestureLabel({ mode: 'none', levels: 0 }), '');
    });
});

describe('placeZoomGestureLabel', () => {
    const place = (x, y, mode) => placeZoomGestureLabel({
        x, y, mode, width: 90, height: 20, viewW: 1600, viewH: 1000 });

    it('sits below the cursor, on the side facing the start', () => {
        assert.deepEqual(place(500, 400, 'zoomOut'), { left: 512, top: 412 });
        assert.deepEqual(place(500, 400, 'fit'), { left: 398, top: 412 });
    });

    it('stays inside the viewport', () => {
        assert.equal(place(1590, 400, 'zoomOut').left, 1506);
        assert.equal(place(20, 400, 'fit').left, 4);
        assert.equal(place(500, 995, 'zoomOut').top, 976);
    });
});

// ─── installZoomGesture ─────────────────────────────────────────────────────

// A stand-in for the Leaflet map.  mouseEventToLatLng gives container pixels
// (lat = y, lng = x), and throws like Leaflet's until the map has a view.
function makeMap({ zoom = 5, minZoom = 0, left = 0, top = 0,
                   loaded = true } = {}) {
    const container = document.createElement('div');
    document.body.appendChild(container);
    const width = 800;
    const height = 600;
    container.getBoundingClientRect = () => ({
        left, top, width, height, right: left + width, bottom: top + height,
    });
    const calls = { fitBounds: [], zoomAround: [], dragging: [] };
    const handlers = {};
    const listeners = (type) => (handlers[type] ?? []).length;
    const fire = (type) => (handlers[type] ?? []).slice().forEach((fn) => fn());
    let hasView = loaded;
    const map = {
        getContainer: () => container,
        getZoom: () => zoom,
        getMinZoom: () => minZoom,
        dragging: {
            disable: () => calls.dragging.push('off'),
            enable: () => calls.dragging.push('on'),
        },
        mouseEventToLatLng: ({ clientX, clientY }) => {
            if (!hasView) {
                throw new Error('Set map center and zoom first.');
            }
            return { lat: clientY - top, lng: clientX - left };
        },
        fitBounds: (bounds) => calls.fitBounds.push(bounds),
        setZoomAround: (latlng, z) => calls.zoomAround.push([latlng, z]),
        on: (type, fn) => {
            (handlers[type] ??= []).push(fn);
        },
        off: (type, fn) => {
            handlers[type] = (handlers[type] ?? []).filter((h) => h !== fn);
        },
        whenReady: (fn) => (hasView ? fn() : map.on('load', fn)),
    };
    const load = () => {
        hasView = true;
        fire('load');
    };
    const setZoom = (z) => {
        zoom = z;
    };
    return { map, container, calls, listeners, fire, load, setZoom };
}

function install(t, opts) {
    const m = makeMap(opts);
    const fits = [];
    const clicks = [];
    const dispose = installZoomGesture(m.map, {
        onFit: () => fits.push(true),
        onClick: (e, latlng) => clicks.push(latlng),
    });
    t.after(() => {
        dispose();
        m.container.remove();
    });
    return { ...m, fits, clicks, dispose };
}

// An element off the map, such as a Display Controls row.
function addPanel(t) {
    const panel = document.createElement('div');
    document.body.appendChild(panel);
    t.after(() => panel.remove());
    return panel;
}

function mouse(target, type, x, y, button = 2) {
    const e = new dom.window.MouseEvent(type, {
        button, clientX: x, clientY: y, bubbles: true, cancelable: true });
    target.dispatchEvent(e);
    return e;
}

const contextMenu = (target, x = 0, y = 0) =>
    mouse(target, 'contextmenu', x, y);

function pressKey(key) {
    const e = new dom.window.KeyboardEvent('keydown', {
        key, bubbles: true, cancelable: true });
    document.body.dispatchEvent(e);
    return e;
}

const band = () => document.querySelector('.rubber-band');
const label = () => document.querySelector('.zoom-gesture-label');
const shown = (el) => !!el && el.style.display !== 'none';

// A right drag from (x0, y0) to (x1, y1): press on the map, move and release
// anywhere.
function drag(container, [x0, y0], [x1, y1], { release = true } = {}) {
    mouse(container, 'mousedown', x0, y0);
    mouse(document.body, 'mousemove', x1, y1);
    if (release) {
        mouse(document.body, 'mouseup', x1, y1);
    }
}

describe('installZoomGesture', () => {
    it('zooms to the box a downward drag draws', (t) => {
        const { container, calls } = install(t);
        drag(container, [100, 100], [300, 250], { release: false });
        assert.ok(shown(band()));
        assert.equal(label(), null);
        assert.equal(band().style.left, '100px');
        assert.equal(band().style.top, '100px');
        assert.equal(band().style.width, '200px');
        assert.equal(band().style.height, '150px');
        mouse(document.body, 'mouseup', 300, 250);
        assert.deepEqual(calls.fitBounds, [[[100, 100], [250, 300]]]);
        assert.equal(band(), null);
        assert.deepEqual(calls.dragging, ['off', 'on']);
    });

    it('normalizes a box drawn down-left', (t) => {
        const { container, calls } = install(t);
        drag(container, [300, 100], [100, 250]);
        assert.deepEqual(calls.fitBounds, [[[100, 100], [250, 300]]]);
    });

    it('zooms out around the press, a level per 100 px', (t) => {
        const { container, calls } = install(t);
        drag(container, [400, 300], [280, 210], { release: false });
        assert.ok(shown(label()));
        assert.equal(label().textContent, 'Zoom out ×4');
        assert.equal(band(), null);
        mouse(document.body, 'mouseup', 280, 210);
        assert.deepEqual(calls.zoomAround, [[{ lat: 300, lng: 400 }, 3]]);
        assert.equal(label(), null);
        assert.deepEqual(calls.fitBounds, []);
    });

    it('fits on an up-right drag', (t) => {
        const { container, calls, fits } = install(t);
        drag(container, [400, 300], [450, 250], { release: false });
        assert.equal(label().textContent, 'Fit');
        mouse(document.body, 'mouseup', 450, 250);
        assert.equal(fits.length, 1);
        assert.deepEqual(calls.fitBounds, []);
        assert.deepEqual(calls.zoomAround, []);
    });

    it('shows and applies only the zoom out left', (t) => {
        const atMin = install(t, { zoom: 0 });
        drag(atMin.container, [400, 300], [100, 100], { release: false });
        assert.equal(label().textContent, 'Zoom out (min)');
        mouse(document.body, 'mouseup', 100, 100);
        assert.deepEqual(atMin.calls.zoomAround, []);
        atMin.dispose();

        const oneLeft = install(t, { zoom: 1 });
        drag(oneLeft.container, [400, 300], [100, 0], { release: false });
        assert.equal(label().textContent, 'Zoom out ×2');
        mouse(document.body, 'mouseup', 100, 0);
        assert.deepEqual(oneLeft.calls.zoomAround, [[{ lat: 300, lng: 400 }, 0]]);
    });

    it('activates on a near-vertical or near-flat drag', (t) => {
        const { container, calls, fits } = install(t);
        drag(container, [400, 300], [403, 180], { release: false });
        assert.equal(label().textContent, 'Zoom out ×4');
        mouse(document.body, 'mouseup', 403, 180);
        assert.deepEqual(calls.zoomAround, [[{ lat: 300, lng: 400 }, 3]]);

        drag(container, [400, 300], [412, 180]);
        assert.equal(fits.length, 1);

        drag(container, [400, 300], [280, 297]);
        assert.deepEqual(calls.fitBounds, [[[297, 280], [300, 400]]]);
    });

    it('reads a short 45° flick as a zoom out or a fit', (t) => {
        const { container, calls, fits } = install(t);
        mouse(container, 'mousedown', 400, 300);
        mouse(document.body, 'mousemove', 392, 292);
        assert.equal(band(), null);
        assert.equal(label().textContent, 'Zoom out ×2');
        mouse(document.body, 'mouseup', 392, 292);
        assert.deepEqual(calls.zoomAround, [[{ lat: 300, lng: 400 }, 4]]);

        drag(container, [400, 300], [408, 292]);
        assert.equal(fits.length, 1);
        assert.deepEqual(calls.fitBounds, []);
    });

    it('acts on the release point even with no move before it', (t) => {
        const { container, calls } = install(t);
        mouse(container, 'mousedown', 400, 300);
        mouse(document.body, 'mouseup', 280, 210);
        assert.deepEqual(calls.zoomAround, [[{ lat: 300, lng: 400 }, 3]]);
    });

    it('follows the mode within one drag', (t) => {
        const { container, calls, fits } = install(t);
        mouse(container, 'mousedown', 400, 300);
        mouse(document.body, 'mousemove', 500, 400);
        assert.ok(shown(band()));
        assert.equal(label(), null);

        mouse(document.body, 'mousemove', 450, 250);
        assert.ok(!shown(band()));
        assert.ok(shown(label()));
        assert.equal(label().textContent, 'Fit');
        assert.equal(label().style.left, '438px');

        mouse(document.body, 'mousemove', 350, 250);
        assert.equal(label().textContent, 'Zoom out ×2');
        assert.equal(label().style.left, '362px');

        mouse(document.body, 'mousemove', 500, 400);
        assert.ok(shown(band()));
        assert.ok(!shown(label()));

        mouse(document.body, 'mousemove', 401, 301);
        assert.ok(!shown(band()));
        assert.ok(!shown(label()));
        assert.equal(document.querySelectorAll('.rubber-band').length, 1);
        assert.equal(document.querySelectorAll('.zoom-gesture-label').length, 1);

        // Back at the start: the release does nothing.
        mouse(document.body, 'mouseup', 401, 301);
        assert.deepEqual(calls.fitBounds, []);
        assert.deepEqual(calls.zoomAround, []);
        assert.equal(fits.length, 0);
        assert.equal(band(), null);
        assert.equal(label(), null);
    });

    it('measures the label only when its text changes', (t) => {
        // The map container keeps its own stub; this one sizes the label.
        const measured = [];
        t.mock.method(dom.window.Element.prototype, 'getBoundingClientRect',
            function () {
                measured.push(this.textContent);
                return { width: 10 * this.textContent.length, height: 20 };
            });
        const { container, fits } = install(t);

        mouse(container, 'mousedown', 400, 300);
        mouse(document.body, 'mousemove', 450, 250);
        assert.deepEqual(measured, ['Fit']);
        assert.equal(label().style.left, '408px');
        mouse(document.body, 'mousemove', 460, 240);
        assert.deepEqual(measured, ['Fit']);
        assert.equal(label().style.left, '418px');
        mouse(document.body, 'mousemove', 350, 250);
        mouse(document.body, 'mousemove', 450, 250);
        assert.deepEqual(measured, ['Fit', 'Zoom out ×2', 'Fit']);
        mouse(document.body, 'mouseup', 450, 250);
        assert.equal(fits.length, 1);

        // A new gesture's label starts empty, so the same text is set again.
        drag(container, [400, 300], [450, 250], { release: false });
        assert.equal(label().textContent, 'Fit');
        assert.equal(label().style.left, '408px');
        assert.equal(measured.length, 4);
    });

    it('treats a right press without a drag as a click on the map', (t) => {
        const { container, calls, clicks } = install(t);
        mouse(container, 'mousedown', 200, 150);
        mouse(document.body, 'mousemove', 203, 153);
        mouse(document.body, 'mouseup', 203, 153);
        assert.deepEqual(clicks, [{ lat: 153, lng: 203 }]);
        assert.deepEqual(calls.fitBounds, []);

        // Released just past the map's right edge: no click.
        mouse(container, 'mousedown', 799, 300);
        mouse(document.body, 'mouseup', 802, 300);
        assert.equal(clicks.length, 1);
    });

    it('treats a small tremor as a click', (t) => {
        const { container, calls, clicks } = install(t);
        for (const [x, y] of [[406, 301], [402, 292]]) {
            mouse(container, 'mousedown', 400, 300);
            mouse(document.body, 'mousemove', x, y);
            assert.equal(band(), null);
            assert.equal(label(), null);
            mouse(document.body, 'mouseup', x, y);
        }
        assert.deepEqual(clicks, [{ lat: 301, lng: 406 }, { lat: 292, lng: 402 }]);
        assert.deepEqual(calls.fitBounds, []);
        assert.deepEqual(calls.zoomAround, []);
    });

    it('measures from the map, not the page', (t) => {
        const { container, calls, clicks } = install(t, { left: 100, top: 50 });
        mouse(container, 'mousedown', 300, 250);
        mouse(document.body, 'mouseup', 300, 250);
        assert.deepEqual(clicks, [{ lat: 200, lng: 200 }]);

        drag(container, [200, 150], [400, 350]);
        assert.deepEqual(calls.fitBounds, [[[100, 100], [300, 300]]]);
    });

    it('waits for the map to have a view', (t) => {
        // jsdom reports a listener's exception here instead of throwing it.
        const errors = [];
        const onError = (e) => {
            errors.push(e.message);
            e.preventDefault();
        };
        window.addEventListener('error', onError);
        t.after(() => window.removeEventListener('error', onError));

        const m = install(t, { loaded: false });
        drag(m.container, [100, 100], [300, 250]);
        drag(m.container, [400, 300], [280, 210]);
        mouse(m.container, 'mousedown', 200, 150);
        mouse(m.container, 'mouseup', 200, 150);
        assert.ok(contextMenu(m.container, 200, 150).defaultPrevented);
        assert.deepEqual(errors, []);
        assert.deepEqual(m.clicks, []);
        assert.deepEqual(m.calls, { fitBounds: [], zoomAround: [], dragging: [] });
        assert.equal(band(), null);
        assert.equal(label(), null);

        m.load();
        drag(m.container, [100, 100], [300, 250]);
        assert.equal(m.calls.fitBounds.length, 1);
    });

    it('updates the label when the zoom changes under a still pointer', (t) => {
        const m = install(t, { zoom: 1 });
        m.fire('zoomend');
        assert.equal(label(), null);

        drag(m.container, [400, 300], [200, 150], { release: false });
        assert.equal(label().textContent, 'Zoom out ×2');
        m.setZoom(4);
        m.fire('zoomend');
        assert.equal(label().textContent, 'Zoom out ×8');
        mouse(document.body, 'mouseup', 200, 150);
        assert.deepEqual(m.calls.zoomAround, [[{ lat: 300, lng: 400 }, 1]]);
    });

    it('cancels on Escape, ahead of the page shortcuts', (t) => {
        const { container, calls } = install(t);
        const seen = [];
        const spy = (e) => seen.push(e.key);
        document.addEventListener('keydown', spy, true);
        t.after(() => document.removeEventListener('keydown', spy, true));

        drag(container, [100, 100], [300, 250], { release: false });
        const e = pressKey('Escape');
        assert.ok(e.defaultPrevented);
        assert.deepEqual(seen, []);
        assert.equal(band(), null);
        assert.deepEqual(calls.dragging, ['off', 'on']);
        mouse(document.body, 'mouseup', 300, 250);
        assert.deepEqual(calls.fitBounds, []);

        // With no gesture open, Escape is left to the page.
        const idle = pressKey('Escape');
        assert.ok(!idle.defaultPrevented);
        assert.deepEqual(seen, ['Escape']);
    });

    it('cancels when the window loses focus', (t) => {
        const { container, calls } = install(t);
        window.dispatchEvent(new dom.window.Event('blur'));
        assert.deepEqual(calls.dragging, []);

        drag(container, [100, 100], [300, 250], { release: false });
        window.dispatchEvent(new dom.window.Event('blur'));
        assert.equal(band(), null);
        assert.deepEqual(calls.dragging, ['off', 'on']);
        mouse(document.body, 'mouseup', 300, 250);
        assert.deepEqual(calls.fitBounds, []);
    });

    it('ignores the other buttons', (t) => {
        const { container, calls } = install(t);
        mouse(container, 'mousedown', 100, 100, 0);
        assert.deepEqual(calls.dragging, []);

        drag(container, [100, 100], [300, 250], { release: false });
        mouse(document.body, 'mouseup', 300, 250, 0);
        assert.ok(shown(band()));
        assert.deepEqual(calls.fitBounds, []);
        mouse(document.body, 'mouseup', 300, 250);
        assert.equal(calls.fitBounds.length, 1);
    });

    it('starts over on a second press', (t) => {
        const { container, calls } = install(t);
        drag(container, [100, 100], [300, 250], { release: false });
        mouse(container, 'mousedown', 500, 500);
        assert.equal(band(), null);
        assert.deepEqual(calls.dragging, ['off', 'on', 'off']);
        mouse(document.body, 'mouseup', 500, 500);
        assert.deepEqual(calls.fitBounds, []);
    });

    it('carries on even when the page stops the mouse events', (t) => {
        const { container, calls } = install(t);
        const panel = addPanel(t);
        panel.addEventListener('mousemove', (e) => e.stopPropagation());
        panel.addEventListener('mouseup', (e) => e.stopPropagation());
        mouse(container, 'mousedown', 100, 100);
        mouse(panel, 'mousemove', 300, 250);
        assert.ok(shown(band()));
        mouse(panel, 'mouseup', 300, 250);
        assert.equal(calls.fitBounds.length, 1);
        assert.equal(band(), null);
    });

    it('drops a gesture whose release was lost at the next right press', (t) => {
        const { container, calls } = install(t);
        const panel = addPanel(t);
        drag(container, [100, 100], [300, 250], { release: false });
        mouse(panel, 'mousedown', 10, 10);
        assert.equal(band(), null);
        assert.deepEqual(calls.dragging, ['off', 'on']);
        assert.ok(!contextMenu(panel).defaultPrevented);
        mouse(panel, 'mouseup', 10, 10);
        assert.deepEqual(calls.fitBounds, []);
    });

    // Ctrl+click on macOS, or the menu key with the map focused.
    it('opens the menu for a menu event no gesture claimed', (t) => {
        const { container, clicks } = install(t);
        assert.ok(contextMenu(container, 200, 150).defaultPrevented);
        assert.deepEqual(clicks, [{ lat: 150, lng: 200 }]);

        assert.ok(contextMenu(container, 900, 150).defaultPrevented);
        assert.equal(clicks.length, 1);
    });

    it('opens one menu per right click on every platform', (t) => {
        const { container, clicks } = install(t);
        // Linux and macOS: the menu event comes with the press.
        mouse(container, 'mousedown', 200, 150);
        assert.ok(contextMenu(container, 200, 150).defaultPrevented);
        mouse(container, 'mouseup', 200, 150);
        assert.equal(clicks.length, 1);

        // Windows: it follows the release.
        mouse(container, 'mousedown', 200, 150);
        mouse(container, 'mouseup', 200, 150);
        assert.ok(contextMenu(container, 200, 150).defaultPrevented);
        assert.equal(clicks.length, 2);

        // Ctrl+click on macOS: a left press, then the menu event.
        mouse(container, 'mousedown', 200, 150, 0);
        contextMenu(container, 200, 150);
        mouse(container, 'mouseup', 200, 150, 0);
        assert.equal(clicks.length, 3);
    });

    it('owes no menu event once the press had it', (t) => {
        const { container } = install(t);
        const panel = addPanel(t);
        mouse(container, 'mousedown', 200, 150);
        contextMenu(container, 200, 150);
        mouse(container, 'mouseup', 200, 150);
        // The menu key, say, on another element.
        assert.ok(!contextMenu(panel).defaultPrevented);
    });

    // On Windows the menu event follows the release, on the element under the
    // cursor, which a gesture may have left the map for.
    it('swallows the menu event that follows its release', async (t) => {
        const { container } = install(t);
        const panel = addPanel(t);
        const menus = [];
        panel.addEventListener('contextmenu', () => menus.push('panel'));
        const gestureOffMap = () => {
            mouse(container, 'mousedown', 400, 300);
            mouse(document.body, 'mousemove', 350, 250);
        };

        gestureOffMap();
        mouse(panel, 'mouseup', 350, 250);
        assert.ok(contextMenu(panel).defaultPrevented);
        assert.deepEqual(menus, []);
        // Only that one.
        assert.ok(!contextMenu(panel).defaultPrevented);
        assert.deepEqual(menus, ['panel']);

        // Even when it comes a task later, as Firefox may send it.
        gestureOffMap();
        mouse(panel, 'mouseup', 350, 250);
        await waitForMicrotasks();
        assert.ok(contextMenu(panel).defaultPrevented);

        // A gesture canceled by Escape still owns its release.
        gestureOffMap();
        pressKey('Escape');
        mouse(panel, 'mouseup', 350, 250);
        assert.ok(contextMenu(panel).defaultPrevented);

        // A right click elsewhere keeps its menu.
        mouse(panel, 'mousedown', 10, 10);
        mouse(panel, 'mouseup', 10, 10);
        assert.ok(!contextMenu(panel).defaultPrevented);
        assert.deepEqual(menus, ['panel', 'panel']);

        // So does one after a press on the map whose release never came.
        mouse(container, 'mousedown', 400, 300);
        window.dispatchEvent(new dom.window.Event('blur'));
        mouse(panel, 'mousedown', 10, 10);
        mouse(panel, 'mouseup', 10, 10);
        assert.ok(!contextMenu(panel).defaultPrevented);

        // And one after a release whose menu event never came, as does the
        // menu key or a left press (Ctrl+click on macOS).
        const releaseOwingMenu = () => {
            mouse(container, 'mousedown', 400, 300);
            mouse(document.body, 'mouseup', 400, 300);
        };
        releaseOwingMenu();
        mouse(panel, 'mousedown', 10, 10);
        mouse(panel, 'mouseup', 10, 10);
        assert.ok(!contextMenu(panel).defaultPrevented);

        releaseOwingMenu();
        pressKey('ContextMenu');
        assert.ok(!contextMenu(panel).defaultPrevented);

        releaseOwingMenu();
        mouse(panel, 'mousedown', 10, 10, 0);
        assert.ok(!contextMenu(panel).defaultPrevented);
    });

    it('removes itself', (t) => {
        const m = install(t);
        m.dispose();
        drag(m.container, [100, 100], [300, 250]);
        assert.deepEqual(m.calls.dragging, []);
        assert.deepEqual(m.calls.fitBounds, []);
        assert.equal(band(), null);
        assert.ok(!contextMenu(m.container).defaultPrevented);
        assert.equal(m.listeners('zoomend'), 0);

        const unloaded = install(t, { loaded: false });
        assert.equal(unloaded.listeners('load'), 1);
        unloaded.dispose();
        assert.equal(unloaded.listeners('load'), 0);
    });
});

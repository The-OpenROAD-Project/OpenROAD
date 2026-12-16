// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

import { waitForMicrotasks } from './setup-dom.js';
import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import {
    canonicalShortcut,
    createMenuBar,
    eventShortcut,
} from '../../src/menu-bar.js';

const kDir = '/work/proj[0]';
const kFile = 'chip $x;y.odb';
const kQuotedPath = String.raw`"/work/proj\[0\]/chip \$x;y.odb"`;

// Opens File > `label` with `listing` as the list_dir reply and returns the
// requests the dialog sends.  Open DB is enabled only without a design, Save
// DB only with one.
async function openFileDialog(label, listing) {
    document.body.innerHTML = '<div id="menu-bar"></div>';
    const requests = [];
    const app = {
        designScale: label === 'Save DB' ? 1 : null,
        websocketManager: {
            request(msg) {
                requests.push(msg);
                if (msg.type === 'list_dir') {
                    return Promise.resolve(listing);
                }
                // An error keeps the dialog open and skips the page reload.
                return Promise.resolve({ result: 'cannot read db', is_error: true });
            },
        },
        focusComponent() {},
    };
    createMenuBar(app);
    rowByLabel(openMenu('File'), label).click();
    await waitForMicrotasks();
    return requests;
}

// Picks `file` in `dir` from File > `label`, presses OK, and returns the
// tcl_eval command.
async function fileDialogCommand(label, dir, file) {
    const requests = await openFileDialog(label, {
        path: dir,
        entries: [{ name: file, is_dir: false, size: 10 }],
    });
    document.querySelector('.fb-entry').click();
    document.querySelector('.modal-buttons .ok').click();
    await waitForMicrotasks();
    return requests.find(req => req.type === 'tcl_eval').cmd;
}

describe('MenuBar', () => {
    it('quotes the path Open DB passes to Tcl', async () => {
        assert.equal(await fileDialogCommand('Open DB', kDir, kFile),
                     `read_db ${kQuotedPath}`);
    });

    it('quotes the path Save DB passes to Tcl', async () => {
        assert.equal(await fileDialogCommand('Save DB', kDir, kFile),
                     `write_db ${kQuotedPath}`);
    });

    it('keeps the file dialog open when tcl_eval returns is_error', async () => {
        assert.equal(await fileDialogCommand('Open DB', '/work', 'bad.odb'),
                     'read_db "/work/bad.odb"');
        assert.ok(document.querySelector('.modal-overlay'),
                  'dialog remains open after Tcl error');
        const error = document.querySelector('.modal-error');
        assert.equal(error.style.display, '');
        assert.equal(error.textContent, 'cannot read db');
        const ok = document.querySelector('.modal-buttons .ok');
        assert.equal(ok.disabled, false);
        assert.equal(ok.textContent, 'Open');
    });

    it('keeps a typed relative path from reading as an option', async () => {
        const requests = await openFileDialog('Open DB', { path: '/work', entries: [] });
        const input = document.querySelector('.fb-path-input');
        input.value = '-final.odb';
        input.dispatchEvent(new Event('input'));
        document.querySelector('.modal-buttons .ok').click();
        await waitForMicrotasks();
        assert.equal(requests.find(req => req.type === 'tcl_eval').cmd,
                     'read_db "./-final.odb"');
    });

    it('joins a file to the root without a double slash', async () => {
        assert.equal(await fileDialogCommand('Open DB', '/', 'a.odb'),
                     'read_db "/a.odb"');
    });

    it('starts Save DB at the root with a single slash', async () => {
        await openFileDialog('Save DB', { path: '/', entries: [] });
        assert.equal(document.querySelector('.fb-path-input').value, '/');
    });

    it('names the server in the file dialog title', async () => {
        await openFileDialog('Save DB', { path: '/work', entries: [], host: 'farm-42' });
        assert.equal(document.querySelector('.file-browser-dialog h3').textContent,
                     'Save DB (on farm-42)');
    });

    it('keeps the file dialog title when the server sends no host', async () => {
        await openFileDialog('Open DB', { path: '/work', entries: [] });
        assert.equal(document.querySelector('.file-browser-dialog h3').textContent,
                     'Open DB');
    });

    it('renders Tcl-registered custom items with a hierarchical path', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        const requests = [];
        const app = {
            designScale: 1,
            websocketManager: {
                request(msg) {
                    requests.push(msg);
                    return Promise.resolve({ result: '', is_error: false });
                },
            },
            focusComponent() {},
            customMenu: [
                // New top-level menu (default "Custom Scripts").
                { key: 'action0', path: 'Custom Scripts', text: 'Hello',
                  script: 'puts hi', shortcut: '', echo: false },
                // Nested submenu under a brand-new top-level "Flow".
                { key: 'action1', path: 'Flow/Place', text: 'Global Place',
                  script: 'global_placement', shortcut: '', echo: false },
            ],
        };

        createMenuBar(app);

        const labels = [...document.querySelectorAll('.menu-label')]
            .map(el => el.firstChild.textContent);
        assert.ok(labels.includes('Custom Scripts'), 'default top menu created');
        assert.ok(labels.includes('Flow'), 'path top-level menu created');

        // The Flow menu should contain a submenu "Place" with the leaf item.
        const flowLabel = [...document.querySelectorAll('.menu-label')]
            .find(el => el.firstChild.textContent === 'Flow');
        const submenu = flowLabel.querySelector('.submenu-item');
        assert.ok(submenu, 'submenu row created for nested path');
        const leaf = submenu.querySelector('.menu-dropdown.submenu .menu-item');
        assert.ok(leaf.textContent.includes('Global Place'));

        // Clicking the leaf runs its script through tcl_eval.
        leaf.click();
        const evalReq = requests.find(r => r.type === 'tcl_eval');
        assert.equal(evalReq.cmd, 'global_placement');
    });

    it('rebuildMenuBar re-renders after the custom registry changes', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        const app = {
            designScale: 1,
            websocketManager: { request: () => Promise.resolve({}) },
            focusComponent() {},
            customMenu: [],
        };
        createMenuBar(app);
        let labels = [...document.querySelectorAll('.menu-label')]
            .map(el => el.firstChild.textContent);
        assert.equal(labels.includes('Custom Scripts'), false);

        app.customMenu = [
            { key: 'a', path: 'Custom Scripts', text: 'X', script: 'x',
              shortcut: '', echo: false },
        ];
        app.rebuildMenuBar();
        labels = [...document.querySelectorAll('.menu-label')]
            .map(el => el.firstChild.textContent);
        assert.ok(labels.includes('Custom Scripts'), 'menu appears after rebuild');
    });

    // One item per tab, like every other entry in Windows.  The Hierarchy tab
    // once had two ("Verilog Modules" and "Instance Groups"), which duplicated
    // the Source dropdown the tab carries in its own toolbar.
    it('gives the Hierarchy tab a single Windows entry that only focuses it',
       () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        const focused = [];
        const selected = [];
        const app = {
            designScale: 1,
            websocketManager: { request: () => Promise.resolve({}) },
            focusComponent(type) { focused.push(type); },
            hierarchyPanel: { selectView(name) { selected.push(name); } },
        };
        createMenuBar(app);

        const windowsLabel = [...document.querySelectorAll('.menu-label')]
            .find(el => el.firstChild.textContent === 'Windows');
        const items = [...windowsLabel.querySelectorAll('.menu-item')]
            .filter(el => el.textContent.startsWith('Hierarchy'));
        assert.deepEqual(items.map(el => el.textContent), ['Hierarchy']);

        items[0].click();
        assert.deepEqual(focused, ['Browser']);
        // The source stays where the user left it: the menu focuses the tab
        // and does not reach into the panel to reset its view.
        assert.deepEqual(selected, []);
    });

    it('binds a custom item\'s -shortcut to the key', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        const requests = [];
        const app = {
            designScale: 1,
            websocketManager: {
                request(msg) { requests.push(msg); return Promise.resolve({}); },
            },
            focusComponent() {},
            customMenu: [
                { key: 'a', path: '', text: 'Slack', script: 'report_worst_slack',
                  shortcut: 'Ctrl+Shift+H', echo: false },
            ],
        };
        createMenuBar(app);

        document.dispatchEvent(new window.KeyboardEvent('keydown', {
            key: 'H', ctrlKey: true, shiftKey: true, bubbles: true,
        }));
        assert.deepEqual(requests.map(r => r.cmd), ['report_worst_slack']);

        // A near miss (wrong modifier set) must not fire.
        document.dispatchEvent(new window.KeyboardEvent('keydown', {
            key: 'H', ctrlKey: true, bubbles: true,
        }));
        assert.equal(requests.length, 1);
    });

    it('a custom shortcut overrides a built-in key rather than firing both',
       () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        const requests = [];
        let builtinRan = false;
        const app = {
            designScale: 1,
            websocketManager: {
                request(msg) { requests.push(msg); return Promise.resolve({}); },
            },
            focusComponent() {},
            customMenu: [
                { key: 'a', path: '', text: 'Mine', script: 'puts mine',
                  shortcut: 'T', echo: false },
            ],
        };
        // createMenuBar registers first, as it does in main.js, so a later
        // capture listener stands in for main.js's built-in chain.
        createMenuBar(app);
        document.addEventListener('keydown', () => { builtinRan = true; }, true);

        document.dispatchEvent(new window.KeyboardEvent('keydown', {
            key: 't', bubbles: true,
        }));
        assert.deepEqual(requests.map(r => r.cmd), ['puts mine']);
        assert.equal(builtinRan, false, 'built-in handler was not also run');
    });

    it('ignores shortcuts while typing in a field', () => {
        document.body.innerHTML
            = '<div id="menu-bar"></div><input id="f"><textarea id="t"></textarea>';
        const requests = [];
        const app = {
            designScale: 1,
            websocketManager: {
                request(msg) { requests.push(msg); return Promise.resolve({}); },
            },
            focusComponent() {},
            customMenu: [
                { key: 'a', path: '', text: 'X', script: 'x', shortcut: 'K',
                  echo: false },
            ],
        };
        createMenuBar(app);

        for (const id of ['f', 't']) {
            document.getElementById(id).dispatchEvent(
                new window.KeyboardEvent('keydown', { key: 'k', bubbles: true }));
        }
        assert.equal(requests.length, 0);
    });

    // setup-dom.js hands every test in this file the same jsdom document, and
    // each createMenuBar leaves its own capture listener on it.  So each
    // shortcut test claims a chord of its own; sharing one would let an
    // earlier test's listener answer first and swallow the keystroke.
    it('a rebuild drops the shortcut of an item that went away', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        const requests = [];
        const app = {
            designScale: 1,
            websocketManager: {
                request(msg) { requests.push(msg); return Promise.resolve({}); },
            },
            focusComponent() {},
            customMenu: [
                { key: 'a', path: '', text: 'X', script: 'x', shortcut: 'J',
                  echo: false },
            ],
        };
        createMenuBar(app);
        document.dispatchEvent(new window.KeyboardEvent('keydown',
                                                        { key: 'j', bubbles: true }));
        assert.equal(requests.length, 1);

        app.customMenu = [];
        app.rebuildMenuBar();
        document.dispatchEvent(new window.KeyboardEvent('keydown',
                                                        { key: 'j', bubbles: true }));
        assert.equal(requests.length, 1, 'removed item no longer bound');
    });

    it('canonicalShortcut normalizes and rejects unbindable specs', () => {
        assert.equal(canonicalShortcut('Ctrl+H'), 'ctrl+h');
        // Modifier order in the spec does not matter; the canonical one is fixed.
        assert.equal(canonicalShortcut('shift+CTRL+k'), 'ctrl+shift+k');
        assert.equal(canonicalShortcut(' Cmd + S '), 'meta+s');
        assert.equal(canonicalShortcut('F'), 'f');
        assert.equal(canonicalShortcut('Escape'), 'escape');
        // Nothing left to bind, or a modifier we do not know: refuse, rather
        // than bind a chord the author did not ask for.
        assert.equal(canonicalShortcut(''), null);
        assert.equal(canonicalShortcut('Ctrl+'), null);
        assert.equal(canonicalShortcut('Ctrl+Shift'), null);
        assert.equal(canonicalShortcut('Hyper+K'), null);
        assert.equal(canonicalShortcut(undefined), null);
    });

    it('eventShortcut matches canonicalShortcut for the same chord', () => {
        const e = new window.KeyboardEvent('keydown',
                                           { key: 'K', ctrlKey: true, shiftKey: true });
        assert.equal(eventShortcut(e), canonicalShortcut('Ctrl+Shift+K'));
    });
});

// The Find dialog is the web counterpart of `select -type ... -name ...
// -highlight`; `Group` is what makes highlighting a whole MPL cluster one
// request instead of one per instance (issue #7959).
function optionsApp(overrides = {}) {
    return {
        designScale: 1,
        showDbu: false,
        rulerStyle: 'euclidian',
        wheelZoom: true,
        polyDecomp: false,
        calls: [],
        toggleShowDbu() { this.calls.push('showDbu'); },
        toggleRulerStyle() { this.calls.push('rulerStyle'); },
        toggleWheelZoom() { this.calls.push('wheelZoom'); },
        togglePolyDecomp() { this.calls.push('polyDecomp'); },
        showArrowStepDialog() { this.calls.push('arrowStep'); },
        showAppFontDialog() { this.calls.push('font'); },
        focusComponent() {},
        ...overrides,
    };
}

// Open a top-level menu by its label and return its rows.
function openMenu(label) {
    const target = [...document.querySelectorAll('.menu-label')]
        .find(el => el.textContent.startsWith(label));
    target.click();
    return [...target.querySelectorAll('.menu-item')];
}

// A row's own label, not its descendants': a submenu row's textContent
// includes every child row's text, so matching on that would return the
// "Heat maps" row for a query about one of the sources inside it.
function rowLabel(row) {
    for (const child of row.children) {
        if (child.tagName !== 'SPAN') continue;
        if (child.classList.contains('menu-check')
            || child.classList.contains('shortcut')
            || child.classList.contains('submenu-arrow')) {
            continue;
        }
        return child.textContent;
    }
    return '';
}

function rowByLabel(rows, label) {
    return rows.find(r => rowLabel(r).includes(label));
}

describe('Options menu', () => {
    it('collects Qt\'s Options entries in one menu', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        createMenuBar(optionsApp());
        // The menu name is the label's own text node; its textContent would
        // also carry the whole dropdown.
        const labels = [...document.querySelectorAll('.menu-label')]
            .map(el => el.firstChild.textContent);
        assert.ok(labels.includes('Options'), 'Options menu created');

        const rows = openMenu('Options').map(r => r.textContent);
        for (const entry of ['Show DBU', 'Make euclidian rulers',
                             'Mouse wheel mapped to zoom by default',
                             'Arrow keys scroll step', 'Application font',
                             'Show polygon decomposition']) {
            assert.ok(rows.some(r => r.includes(entry)), `${entry} present`);
        }
    });

    // They used to live under View and Tools; Qt keeps them in Options and
    // duplicating them would let the two copies disagree.
    it('moves Show DBU out of View and euclidian rulers out of Tools', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        createMenuBar(optionsApp());
        assert.equal(rowByLabel(openMenu('View'), 'Show DBU'), undefined);
        assert.equal(rowByLabel(openMenu('Tools'), 'euclidian'), undefined);
    });

    it('routes each row to its handler', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        const app = optionsApp();
        createMenuBar(app);
        const rows = openMenu('Options');
        rowByLabel(rows, 'Show DBU').click();
        openMenu('Options');
        rowByLabel(openMenu('Options'), 'Make euclidian rulers').click();
        rowByLabel(openMenu('Options'), 'Mouse wheel').click();
        rowByLabel(openMenu('Options'), 'Arrow keys').click();
        rowByLabel(openMenu('Options'), 'Application font').click();
        rowByLabel(openMenu('Options'), 'polygon decomposition').click();
        assert.deepEqual(app.calls, ['showDbu', 'rulerStyle', 'wheelZoom',
                                     'arrowStep', 'font', 'polyDecomp']);
    });

    it('ticks the toggles that are on', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        createMenuBar(optionsApp({ showDbu: true, wheelZoom: false }));
        const rows = openMenu('Options');
        const tick = (label) =>
            rowByLabel(rows, label).querySelector('.menu-check').textContent;
        assert.equal(tick('Show DBU'), '✓');
        assert.equal(tick('Mouse wheel'), '');
        // rulerStyle defaults to euclidian, so this one is ticked.
        assert.equal(tick('Make euclidian rulers'), '✓');
    });

    it('disables polygon decomposition until a design is loaded', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        createMenuBar(optionsApp({ designScale: null }));
        const row = rowByLabel(openMenu('Options'), 'polygon decomposition');
        assert.ok(row.classList.contains('disabled'));
    });
});

describe('Windows menu', () => {
    it('reveals the window it opens, even behind a maximized pane', () => {
        document.body.innerHTML = '<div id="menu-bar"></div>';
        const focused = [];
        createMenuBar(optionsApp({
            focusComponent(...args) { focused.push(args); },
        }));

        rowByLabel(openMenu('Windows'), 'Charts').click();
        // Closable, so the menu must be able to bring it back.
        rowByLabel(openMenu('Windows'), 'Schematic').click();
        rowByLabel(openMenu('Help'), 'Keyboard Shortcuts').click();

        assert.deepEqual(focused, [
            ['ChartsWidget', { reveal: true }],
            ['SchematicWidget', { reveal: true }],
            ['HelpWidget', { reveal: true }],
        ]);
    });
});

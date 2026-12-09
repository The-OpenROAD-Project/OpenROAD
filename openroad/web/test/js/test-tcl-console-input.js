// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

import { describe, it, beforeEach } from 'node:test';
import assert from 'node:assert/strict';
import { dom } from './setup-dom.js';

const { fitInputHeight, setupTclInput } =
    await import('../../src/tcl-console-input.js');

// jsdom does no layout: give an element fixed layout sizes.
function setSizes(elem, sizes) {
    for (const [name, value] of Object.entries(sizes)) {
        Object.defineProperty(elem, name, { value, configurable: true });
    }
}

function makeKeyEvent(key, opts = {}) {
    return new dom.window.KeyboardEvent('keydown', {
        key,
        bubbles: true,
        cancelable: true,
        ...opts,
    });
}

describe('fitInputHeight', () => {
    let consoleEl, input;

    beforeEach(() => {
        document.body.innerHTML = '';
        consoleEl = document.createElement('div');
        input = document.createElement('textarea');
        consoleEl.appendChild(input);
        document.body.appendChild(consoleEl);
        // One row is 30 px; the pane is 220 px tall.
        setSizes(consoleEl, { clientHeight: 220 });
        setSizes(input, { offsetHeight: 30 });
    });

    it('fits the content', () => {
        input.value = 'a\nb\nc';
        setSizes(input, { scrollHeight: 66 });
        fitInputHeight(consoleEl, input);
        assert.equal(input.style.height, '66px');
    });

    it('leaves room for output in the pane', () => {
        input.value = 'twelve lines';
        setSizes(input, { scrollHeight: 242 });
        fitInputHeight(consoleEl, input);
        assert.equal(input.style.height, '160px');  // 220 - 60
    });

    it('scrolls to a caret at the end of a capped input', () => {
        input.value = 'twelve lines';
        input.setSelectionRange(12, 12);
        setSizes(input, { scrollHeight: 242 });
        Object.defineProperty(input, 'scrollTop',
                              { value: 0, writable: true });
        fitInputHeight(consoleEl, input);
        assert.equal(input.scrollTop, 242);
    });

    it('scrolls to the top for a caret on the first line', () => {
        input.value = 'line1\nline2\nline3';
        input.setSelectionRange(5, 5);  // end of line1, as after Up
        setSizes(input, { scrollHeight: 242 });
        Object.defineProperty(input, 'scrollTop',
                              { value: 100, writable: true });
        fitInputHeight(consoleEl, input);
        assert.equal(input.scrollTop, 0);
    });

    it('keeps the scroll position for a caret on a middle line', () => {
        input.value = 'line1\nline2\nline3';
        input.setSelectionRange(8, 8);  // on line2
        setSizes(input, { scrollHeight: 242 });
        Object.defineProperty(input, 'scrollTop',
                              { value: 40, writable: true });
        fitInputHeight(consoleEl, input);
        assert.equal(input.scrollTop, 40);
    });

    it('keeps output at its bottom when the input grows', () => {
        const output = document.createElement('div');
        output.className = 'tcl-output';
        consoleEl.insertBefore(output, input);
        // 500 px of output in a 162 px view, scrolled to its bottom.
        setSizes(output, { scrollHeight: 500, clientHeight: 162 });
        Object.defineProperty(output, 'scrollTop',
                              { value: 338, writable: true });
        input.value = 'a\nb\nc\nd\ne\nf';
        setSizes(input, { scrollHeight: 121 });
        fitInputHeight(consoleEl, input);
        assert.equal(output.scrollTop, 500);
    });

    it('leaves output scrolled up when the user scrolled it', () => {
        const output = document.createElement('div');
        output.className = 'tcl-output';
        consoleEl.insertBefore(output, input);
        setSizes(output, { scrollHeight: 500, clientHeight: 162 });
        Object.defineProperty(output, 'scrollTop',
                              { value: 100, writable: true });
        input.value = 'a\nb\nc\nd\ne\nf';
        setSizes(input, { scrollHeight: 121 });
        fitInputHeight(consoleEl, input);
        assert.equal(output.scrollTop, 100);
    });

    it('never caps below one row in a short pane', () => {
        input.value = 'a\nb';
        setSizes(consoleEl, { clientHeight: 50 });
        setSizes(input, { scrollHeight: 48 });
        fitInputHeight(consoleEl, input);
        assert.equal(input.style.height, '30px');
    });

    it('drops the fitted height when empty', () => {
        input.style.height = '66px';
        input.value = '';
        // A wrapped placeholder must not size the empty input.
        setSizes(input, { scrollHeight: 48 });
        fitInputHeight(consoleEl, input);
        assert.equal(input.style.height, '');
    });
});

describe('setupTclInput', () => {
    let consoleEl, input, ran, completer, fit;

    beforeEach(() => {
        document.body.innerHTML = '';
        consoleEl = document.createElement('div');
        input = document.createElement('textarea');
        consoleEl.appendChild(input);
        document.body.appendChild(consoleEl);
        setSizes(consoleEl, { clientHeight: 220 });
        setSizes(input, { offsetHeight: 30, scrollHeight: 30 });
        ran = [];
        const ws = { request: () => Promise.resolve({ completions: [] }) };
        ({ completer, fit } =
            setupTclInput(consoleEl, input, ws, cmd => ran.push(cmd)));
    });

    it('runs the trimmed input on Enter and clears it', () => {
        input.value = '  puts a\nputs b  ';
        const e = makeKeyEvent('Enter');
        input.dispatchEvent(e);
        assert.deepEqual(ran, ['puts a\nputs b']);
        assert.ok(e.defaultPrevented);
        assert.equal(input.value, '');
        assert.equal(completer._history[0], 'puts a\nputs b');
    });

    it('leaves Shift+Enter to the textarea', () => {
        input.value = 'puts a';
        const e = makeKeyEvent('Enter', { shiftKey: true });
        input.dispatchEvent(e);
        assert.deepEqual(ran, []);
        assert.equal(e.defaultPrevented, false);
        assert.equal(input.value, 'puts a');
    });

    it('clears a blank input on Enter without running it', () => {
        input.value = '  \n\n ';
        input.style.height = '66px';
        input.dispatchEvent(makeKeyEvent('Enter'));
        assert.deepEqual(ran, []);
        assert.deepEqual(completer._history, []);
        assert.equal(input.value, '');
        assert.equal(input.style.height, '');
    });

    it('refits after history recall', () => {
        completer.addToHistory('a\nb\nc');
        input.value = '';
        setSizes(input, { scrollHeight: 66 });
        input.dispatchEvent(makeKeyEvent('ArrowUp'));
        assert.equal(input.value, 'a\nb\nc');
        assert.equal(input.style.height, '66px');
    });

    it('returns a fit for line-height changes, such as the app font', () => {
        input.value = 'a\nb';
        input.dispatchEvent(new dom.window.Event('input'));
        // A larger font: same text, taller rows, and no input event.
        setSizes(input, { scrollHeight: 60 });
        fit();
        assert.equal(input.style.height, '60px');
    });

    it('refits after typing', () => {
        input.value = 'a\nb';
        setSizes(input, { scrollHeight: 48 });
        input.dispatchEvent(new dom.window.Event('input'));
        assert.equal(input.style.height, '48px');
    });
});

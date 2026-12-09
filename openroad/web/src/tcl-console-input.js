// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Input line of the Tcl console: a textarea so pasted scripts keep their
// newlines.  Enter runs the whole input and Shift+Enter adds a line.

import { TclCompleter } from './tcl-completer.js';

// Console height kept free for output when the input grows.
const kOutputRoomPx = 60;

// Sets the input's height to fit its content.  It stops growing where the
// console pane would no longer have room for some output (or at the CSS
// max-height, if lower), then scrolls.
export function fitInputHeight(consoleEl, input) {
    // Empty: fall back to rows="1"; fitting to the placeholder would grow
    // the input when the placeholder wraps in a narrow console.
    if (!input.value) {
        input.style.height = '';
        return;
    }
    // Resizing loses the scroll position, which can hide the caret: after
    // a paste longer than the cap, or on line 1 of a recalled entry.
    const caret = input.selectionEnd;
    const caretAtEnd = caret === input.value.length;
    const caretOnFirstLine = !input.value.substring(0, caret).includes('\n');
    const scrollTop = input.scrollTop;
    const output = consoleEl.querySelector('.tcl-output');
    // tclAppend keeps the output at its bottom; keep it there as the input grows.
    const pinned = output
        && output.scrollHeight - output.clientHeight - output.scrollTop < 2;
    input.style.height = 'auto';
    // At 'auto' the input is one row tall: never cap below that.
    const max = Math.max(input.offsetHeight,
                         consoleEl.clientHeight - kOutputRoomPx);
    input.style.height = `${Math.min(input.scrollHeight, max)}px`;
    if (caretAtEnd) {
        input.scrollTop = input.scrollHeight;
    } else if (caretOnFirstLine) {
        input.scrollTop = 0;
    } else {
        input.scrollTop = scrollTop;
    }
    if (pinned) {
        output.scrollTop = output.scrollHeight;
    }
}

// Wires up the console's input and its completer.  runCommand(cmd) is
// called with the trimmed input on Enter.  Returns { completer, fit };
// call fit() after anything else that changes the input's line height.
export function setupTclInput(consoleEl, input, websocketManager, runCommand) {
    const fit = () => fitInputHeight(consoleEl, input);
    const completer = new TclCompleter(input, websocketManager, fit);
    input.addEventListener('input', fit);
    // Refit when the pane resizes: a width change rewraps long lines, and
    // a height change moves the cap.
    new ResizeObserver(fit).observe(consoleEl);

    input.addEventListener('keydown', (e) => {
        // Let completer handle first (Tab, arrow keys, Enter-when-popup-visible)
        if (completer.handleKeyDown(e)) {
            return;
        }
        // Shift+Enter falls through: the textarea inserts the newline.
        if (e.key === 'Enter' && !e.shiftKey) {
            e.preventDefault();
            const cmd = input.value.trim();
            if (!cmd) {
                input.value = '';
                fit();
                return;
            }
            completer.addToHistory(cmd);
            input.value = '';
            fit();
            runCommand(cmd);
        }
    });
    return { completer, fit };
}

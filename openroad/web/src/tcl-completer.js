// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// Tcl command completion for the web console.
// Provides tab-completion for commands, arguments (-flags), and variables ($).

const kBoundaryChars = ' \t\n\r[]{}';
const kMinPrefixLength = 2;
const kDebounceMs = 100;
const kMaxVisible = 15;

export class TclCompleter {
    // onValueChange is called after the completer itself changes the
    // input's text, which fires no 'input' event.
    constructor(inputEl, websocketManager, onValueChange = () => {}) {
        this._input = inputEl;
        this._ws = websocketManager;
        this._onValueChange = onValueChange;
        this._popup = null;
        this._items = [];
        this._selectedIndex = -1;
        this._replaceStart = 0;
        this._replaceEnd = 0;
        this._debounceTimer = null;
        this._commandCache = null;
        this._history = [];
        this._historyIndex = -1;
        this._historyStash = '';

        this._createPopup();
        this._onInputBound = this._onInput.bind(this);
        this._onBlurBound = this._onBlur.bind(this);
        this._input.addEventListener('input', this._onInputBound);
        this._input.addEventListener('blur', this._onBlurBound);
    }

    _createPopup() {
        this._popup = document.createElement('div');
        this._popup.className = 'tcl-complete-popup';
        this._popup.style.display = 'none';
        // Insert into the input row so absolute positioning works
        this._input.parentElement.appendChild(this._popup);
    }

    // Returns true if the key was consumed by the completer.
    handleKeyDown(e) {
        const popupVisible = this._popup.style.display !== 'none';

        if (e.key === 'Tab') {
            e.preventDefault();
            if (popupVisible) {
                this._tabAccept();
            } else {
                this._tabComplete(
                    this._input.value,
                    this._input.selectionStart
                );
            }
            return true;
        }

        if (e.key === 'Escape') {
            if (popupVisible) {
                this._hidePopup();
                return true;
            }
            return false;
        }

        if (e.key === 'ArrowDown') {
            if (popupVisible) {
                e.preventDefault();
                this._selectItem(this._selectedIndex + 1);
                return true;
            }
            // History: forward, only from the last line of a multi-line input
            if (this._historyIndex >= 0 && this._canBrowseHistory(e)
                && this._caretOnLastLine()) {
                e.preventDefault();
                this._historyIndex--;
                this._setValue(this._historyIndex < 0
                    ? this._historyStash
                    : this._history[this._historyIndex]);
                return true;
            }
            return false;
        }

        if (e.key === 'ArrowUp') {
            if (popupVisible) {
                e.preventDefault();
                this._selectItem(this._selectedIndex - 1);
                return true;
            }
            // History: backward, only from the first line of a multi-line input
            if (this._historyIndex < this._history.length - 1
                && this._canBrowseHistory(e)
                && this._caretOnFirstLine()) {
                e.preventDefault();
                if (this._historyIndex < 0) {
                    this._historyStash = this._input.value;
                }
                this._historyIndex++;
                const entry = this._history[this._historyIndex];
                // Caret at the end of the entry's first line, so the next Up
                // goes on to older entries even after a multi-line one.
                const firstLineEnd = entry.indexOf('\n');
                // The fit keeps the scroll position, which belongs to the
                // previous text: start the recalled entry at its top.
                this._input.scrollTop = 0;
                this._setValue(entry,
                               firstLineEnd < 0 ? entry.length : firstLineEnd);
                return true;
            }
            return false;
        }

        if (e.key === 'Enter') {
            // Shift+Enter is a newline in the input: it neither accepts a
            // completion nor ends history browsing.
            if (e.shiftKey) {
                this._hidePopup();
                return false;
            }
            if (popupVisible) {
                e.preventDefault();
                this._acceptCompletion();
                return true;
            }
            this._historyIndex = -1;
            return false;
        }

        return false;
    }

    // Up/Down with a modifier (e.g. Shift to extend a selection) or with
    // text selected act on the text, never on history.
    _canBrowseHistory(e) {
        const plain = !e.shiftKey && !e.altKey && !e.ctrlKey && !e.metaKey;
        return plain && this._input.selectionStart === this._input.selectionEnd;
    }

    // Arrow keys move between lines inside a multi-line input; history is
    // only browsed from its first (Up) or last (Down) line.  Lines are split
    // at '\n' only: on a first line that wraps, Up from its second visual
    // row already recalls history.
    _caretOnFirstLine() {
        const v = this._input.value;
        return !v.substring(0, this._input.selectionStart).includes('\n');
    }

    _caretOnLastLine() {
        const v = this._input.value;
        return !v.substring(this._input.selectionEnd).includes('\n');
    }

    // Sets the text and the caret (default: the end), then reports the
    // change; the caret is placed first so the callback sees it.
    _setValue(value, caret = value.length) {
        this._input.value = value;
        this._input.setSelectionRange(caret, caret);
        this._onValueChange();
    }

    addToHistory(cmd) {
        if (cmd && (this._history.length === 0 || this._history[0] !== cmd)) {
            this._history.unshift(cmd);
        }
        this._historyIndex = -1;
    }

    _onInput() {
        clearTimeout(this._debounceTimer);
        this._debounceTimer = setTimeout(() => {
            const line = this._input.value;
            const cursor = this._input.selectionStart;
            const start = this._commandStart(line, cursor);
            const prefix = this._extractPrefix(line.substring(start), cursor - start);

            const shouldTrigger =
                prefix.length >= kMinPrefixLength ||
                (prefix.length >= 1 && (prefix[0] === '$' || prefix[0] === '-'));

            if (shouldTrigger) {
                this._requestCompletions(line, cursor);
            } else {
                this._hidePopup();
            }
        }, kDebounceMs);
    }

    _onBlur() {
        // Small delay so click on popup item fires first
        setTimeout(() => this._hidePopup(), 150);
    }

    _extractPrefix(line, cursorPos) {
        let pos = cursorPos - 1;
        while (pos >= 0 && kBoundaryChars.indexOf(line[pos]) === -1) {
            pos--;
        }
        return line.substring(pos + 1, cursorPos);
    }

    // Start of the Tcl command the cursor is in: Tcl starts a new command
    // after an unescaped newline or ';'.  Quotes and braces are not
    // tracked, so a ';' inside them also counts.
    _commandStart(line, cursorPos) {
        for (let i = cursorPos - 1; i >= 0; i--) {
            if (line[i] === '\n' || line[i] === ';') {
                let slashes = 0;
                for (let j = i - 1; j >= 0 && line[j] === '\\'; j--) {
                    slashes++;
                }
                if (slashes % 2 === 0) {
                    return i + 1;
                }
            }
        }
        return 0;
    }

    // Fetch candidates either from the client-side command cache (when at
    // command position) or from the server, then hand them to `cb`.
    _fetchCompletions(line, cursorPos, cb) {
        // Complete only the current command, so an earlier line's command
        // isn't taken for this one's; shift the result back to full-input
        // positions.
        const start = this._commandStart(line, cursorPos);
        if (start > 0) {
            this._fetchCompletions(
                line.substring(start), cursorPos - start,
                (items, rs, re) => cb(items, rs + start, re + start));
            return;
        }

        const prefix = this._extractPrefix(line, cursorPos);
        const isVariable = prefix.length > 0 && prefix[0] === '$';
        const isArgument = prefix.length > 0 && prefix[0] === '-';
        const isCommand = !isVariable && !isArgument;
        const wordStart = cursorPos - prefix.length;

        // The cache only covers command-position completion.  At argument
        // positions the server returns files; anything past the first word
        // in the current bracketed segment must round-trip.
        const head = line.substring(0, wordStart);
        const atCommandPosition = /^[\s\[]*$/.test(head);

        if (isCommand && atCommandPosition && this._commandCache) {
            const lp = prefix.toLowerCase();
            const filtered = this._commandCache.filter(
                c => c.toLowerCase().startsWith(lp)
            );
            cb(filtered, wordStart, cursorPos);
            return;
        }

        this._ws.request({
            type: 'tcl_complete',
            line: line,
            cursor_pos: cursorPos,
        }).then(data => {
            if (data.mode === 'commands' && !this._commandCache && prefix === '') {
                this._commandCache = data.completions;
            }
            if (data.mode === 'commands' && !this._commandCache) {
                this._ws.request({
                    type: 'tcl_complete',
                    line: '',
                    cursor_pos: 0,
                }).then(fullData => {
                    if (fullData.mode === 'commands') {
                        this._commandCache = fullData.completions;
                    }
                }).catch(() => {});
            }
            cb(data.completions, data.replace_start, data.replace_end);
        }).catch(() => cb([], 0, 0));
    }

    // Auto-show path (debounced keystroke): just populate the popup.
    _requestCompletions(line, cursorPos) {
        this._fetchCompletions(line, cursorPos, (completions, rs, re) => {
            this._showPopup(completions, rs, re);
        });
    }

    // TAB with the popup already open: act on _items.  Readline-style:
    // unique candidate → insert, multiple with extra common prefix →
    // advance, otherwise leave the popup as the visible candidate list.
    _tabAccept() {
        if (this._items.length === 0) {
            this._hidePopup();
            return;
        }
        if (this._items.length === 1) {
            this._selectedIndex = 0;
            this._acceptCompletion();
            return;
        }
        this._advanceToCommonPrefix();
        // No-op if no further advance: the popup is the user's list.
    }

    // TAB with no popup yet: fetch, then do the same TAB logic.
    _tabComplete(line, cursorPos) {
        this._fetchCompletions(line, cursorPos, (completions, rs, re) => {
            if (!completions || completions.length === 0) {
                this._hidePopup();
                return;
            }
            if (completions.length === 1) {
                this._items = completions;
                this._replaceStart = rs;
                this._replaceEnd = re;
                this._selectedIndex = 0;
                this._acceptCompletion();
                return;
            }
            // Stash items + range so _advanceToCommonPrefix has what it
            // needs, then show the popup (whether or not the buffer
            // advanced — both behaviors leave the user with a visible
            // candidate list).
            this._items = completions;
            this._replaceStart = rs;
            this._replaceEnd = re;
            this._advanceToCommonPrefix();
            this._showPopup(completions, this._replaceStart, this._replaceEnd);
        });
    }

    // Compute the longest common prefix of _items; if it extends the
    // current word at the cursor, splice it into the input and update
    // _replaceEnd.  Returns true if the buffer actually advanced.
    _advanceToCommonPrefix() {
        if (this._items.length < 2) return false;
        let common = this._items[0];
        for (let i = 1; i < this._items.length && common.length > 0; i++) {
            const other = this._items[i];
            let j = 0;
            while (j < common.length
                   && j < other.length
                   && common[j] === other[j]) {
                j++;
            }
            common = common.substring(0, j);
        }
        const cur = this._input.value.substring(
            this._replaceStart, this._replaceEnd);
        if (common.length <= cur.length) return false;

        const before = this._input.value.substring(0, this._replaceStart);
        const after = this._input.value.substring(this._replaceEnd);
        const newCursor = this._replaceStart + common.length;
        this._setValue(before + common + after, newCursor);
        this._replaceEnd = newCursor;
        return true;
    }

    _showPopup(completions, replaceStart, replaceEnd) {
        if (!completions || completions.length === 0) {
            this._hidePopup();
            return;
        }

        // If only one match and it equals the prefix exactly, hide
        const prefix = this._input.value.substring(replaceStart, replaceEnd);
        if (completions.length === 1 && completions[0] === prefix) {
            this._hidePopup();
            return;
        }

        this._items = completions;
        this._replaceStart = replaceStart;
        this._replaceEnd = replaceEnd;

        this._popup.innerHTML = '';
        const shown = completions.slice(0, kMaxVisible);
        shown.forEach((text, i) => {
            const item = document.createElement('div');
            item.className = 'tcl-complete-item';
            item.textContent = text;
            item.addEventListener('mousedown', (e) => {
                e.preventDefault(); // prevent blur
                this._selectedIndex = i;
                this._acceptCompletion();
            });
            this._popup.appendChild(item);
        });
        if (completions.length > kMaxVisible) {
            const more = document.createElement('div');
            more.className = 'tcl-complete-more';
            more.textContent = `... ${completions.length - kMaxVisible} more`;
            this._popup.appendChild(more);
        }

        this._selectedIndex = 0;
        this._highlightSelected();
        // The pane clips the popup: fit it in the console above the input row.
        const row = this._input.parentElement;
        const room = row.getBoundingClientRect().top
            - row.parentElement.getBoundingClientRect().top;
        this._popup.style.maxHeight = `${Math.min(200, room)}px`;
        this._popup.style.display = 'block';
    }

    _hidePopup() {
        this._popup.style.display = 'none';
        this._items = [];
        this._selectedIndex = -1;
    }

    _selectItem(index) {
        if (this._items.length === 0) return;
        const maxIndex = Math.min(this._items.length, kMaxVisible) - 1;
        this._selectedIndex = Math.max(0, Math.min(index, maxIndex));
        this._highlightSelected();
    }

    _highlightSelected() {
        const children = this._popup.querySelectorAll('.tcl-complete-item');
        children.forEach((el, i) => {
            el.classList.toggle('selected', i === this._selectedIndex);
        });
        if (children[this._selectedIndex] && children[this._selectedIndex].scrollIntoView) {
            children[this._selectedIndex].scrollIntoView({ block: 'nearest' });
        }
    }

    _acceptCompletion() {
        if (this._selectedIndex < 0 || this._selectedIndex >= this._items.length) {
            this._hidePopup();
            return;
        }

        const completion = this._items[this._selectedIndex];
        const before = this._input.value.substring(0, this._replaceStart);
        const after = this._input.value.substring(this._replaceEnd);
        // Append a trailing space (readline convention) unless the
        // candidate already ends in '/' (a directory — the user will
        // keep descending) or '::' (a Tcl namespace path — same), or
        // the buffer already has whitespace after.
        const needsSpace = !completion.endsWith('/')
            && !completion.endsWith('::')
            && (after.length === 0 || after[0] !== ' ');
        const trail = needsSpace ? ' ' : '';
        const newCursor = this._replaceStart + completion.length + trail.length;
        this._setValue(before + completion + trail + after, newCursor);
        this._input.focus();
        this._hidePopup();
    }
}

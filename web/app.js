// DuckDB Web UI - plain JavaScript, no build step. MIT licensed.
'use strict';

(() => {
  // ---------------------------------------------------------------------------
  // Helpers
  // ---------------------------------------------------------------------------
  const $ = (sel) => document.querySelector(sel);
  const CLIENT_ID = Math.random().toString(36).slice(2, 12);
  const PAGE_SIZE = 200;

  function h(tag, attrs, ...children) {
    const el = document.createElement(tag);
    if (attrs) {
      for (const [k, v] of Object.entries(attrs)) {
        if (v === undefined || v === null || v === false) continue;
        if (k === 'class') el.className = v;
        else if (k === 'text') el.textContent = v;
        else if (k.startsWith('on')) el.addEventListener(k.slice(2), v);
        else if (k === 'style' && typeof v === 'object') Object.assign(el.style, v);
        else el.setAttribute(k, v === true ? '' : v);
      }
    }
    for (const child of children.flat()) {
      if (child === undefined || child === null || child === false) continue;
      el.append(child instanceof Node ? child : document.createTextNode(String(child)));
    }
    return el;
  }

  async function api(method, path, body) {
    const opts = { method, headers: {} };
    if (body !== undefined) {
      if (body instanceof Blob || body instanceof ArrayBuffer) {
        opts.body = body;
        opts.headers['Content-Type'] = 'application/octet-stream';
      } else {
        opts.body = JSON.stringify(body);
        opts.headers['Content-Type'] = 'application/json';
      }
    }
    const res = await fetch(path, opts);
    const text = await res.text();
    let data = {};
    try { data = text ? JSON.parse(text) : {}; } catch (e) { data = { error: text }; }
    if (!res.ok) throw new Error(data.error || `HTTP ${res.status}`);
    return data;
  }

  function children(...items) {
    return items.flat().filter((x) => x !== null && x !== undefined && x !== false);
  }

  function debounce(fn, ms) {
    let t;
    return (...args) => { clearTimeout(t); t = setTimeout(() => fn(...args), ms); };
  }

  function formatMs(ms) {
    if (ms < 1000) return `${ms.toFixed(ms < 10 ? 1 : 0)} ms`;
    if (ms < 60000) return `${(ms / 1000).toFixed(2)} s`;
    return `${Math.floor(ms / 60000)} m ${Math.round((ms % 60000) / 1000)} s`;
  }

  function formatCount(n) {
    return Number(n).toLocaleString();
  }

  function quoteIdent(name) {
    return /^[a-z_][a-z0-9_]*$/.test(name) && !SQL_KEYWORDS.has(name.toUpperCase()) ? name : `"${name.replace(/"/g, '""')}"`;
  }

  function qualified(db, schema, table) {
    const parts = [];
    if (db && db !== state.catalog?.current_database) parts.push(quoteIdent(db));
    if (schema && (parts.length || schema !== 'main')) parts.push(quoteIdent(schema));
    parts.push(quoteIdent(table));
    return parts.join('.');
  }

  function isNumericType(type) {
    return /^(TINYINT|SMALLINT|INTEGER|BIGINT|HUGEINT|UTINYINT|USMALLINT|UINTEGER|UBIGINT|UHUGEINT|FLOAT|DOUBLE|REAL|DECIMAL|BIGNUM|VARINT)/i.test(type);
  }

  function toast(title, detail, kind) {
    const el = h('div', { class: `toast ${kind || ''}` }, h('div', { text: title }), detail ? h('div', { class: 'detail', text: detail }) : null);
    $('#toasts').append(el);
    setTimeout(() => el.remove(), kind === 'error' ? 8000 : 4500);
  }

  // ---------------------------------------------------------------------------
  // SQL highlighting
  // ---------------------------------------------------------------------------
  const SQL_KEYWORDS = new Set(`ALL ALTER ANALYZE AND ANTI ANY ARRAY AS ASC ASOF ATTACH BEGIN BETWEEN BY CALL CASE CAST CHECK
    CHECKPOINT COLLATE COLUMN COLUMNS COMMIT CONSTRAINT COPY CREATE CROSS CTE CUBE CURRENT DATABASE DEFAULT DELETE DESC
    DESCRIBE DETACH DISTINCT DROP ELSE END EXCEPT EXCLUDE EXISTS EXPLAIN EXPORT EXTENSION FALSE FILTER FIRST FOLLOWING FOR
    FOREIGN FORMAT FROM FULL FUNCTION GLOB GRANT GROUP GROUPING HAVING IF ILIKE IMPORT IN INDEX INNER INSERT INSTALL INTERSECT
    INTERVAL INTO IS JOIN KEY LAST LATERAL LEFT LIKE LIMIT LOAD MACRO MATERIALIZED NATURAL NOT NULL NULLS OFFSET ON OR ORDER
    OUTER OVER PARTITION PIVOT POSITIONAL PRAGMA PRECEDING PRIMARY QUALIFY RANGE RECURSIVE REFERENCES RENAME REPLACE RETURNING
    RIGHT ROLLBACK ROLLUP ROW ROWS SAMPLE SCHEMA SECRET SELECT SEMI SEQUENCE SET SETTINGS SHOW SIMILAR SOME SUMMARIZE TABLE
    TEMP TEMPORARY THEN TO TRANSACTION TRUE TYPE UNBOUNDED UNION UNIQUE UNNEST UNPIVOT UPDATE USE USING VACUUM VALUES VIEW
    WHEN WHERE WINDOW WITH WITHIN BIGINT BOOLEAN DATE DECIMAL DOUBLE FLOAT HUGEINT INTEGER JSON LIST MAP STRUCT TIME TIMESTAMP
    UUID VARCHAR BLOB TEXT REAL SMALLINT TINYINT`.split(/\s+/).filter(Boolean));

  const TOKEN_RE = /(--[^\n]*|\/\*[\s\S]*?(?:\*\/|$))|('(?:[^']|'')*'?)|("(?:[^"]|"")*"?)|(\b\d+(?:\.\d+)?(?:e[+-]?\d+)?\b)|([A-Za-z_][A-Za-z0-9_]*)(?=\s*\()|([A-Za-z_][A-Za-z0-9_]*)/gi;

  function escapeHtml(s) {
    return s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
  }

  function highlight(sql) {
    let out = '';
    let last = 0;
    TOKEN_RE.lastIndex = 0;
    let m;
    while ((m = TOKEN_RE.exec(sql))) {
      out += escapeHtml(sql.slice(last, m.index));
      const text = escapeHtml(m[0]);
      if (m[1]) out += `<span class="tok-com">${text}</span>`;
      else if (m[2]) out += `<span class="tok-str">${text}</span>`;
      else if (m[3]) out += text;
      else if (m[4]) out += `<span class="tok-num">${text}</span>`;
      else if (m[5]) out += SQL_KEYWORDS.has(m[5].toUpperCase()) ? `<span class="tok-kw">${text}</span>` : `<span class="tok-fn">${text}</span>`;
      else if (m[6] && SQL_KEYWORDS.has(m[6].toUpperCase())) out += `<span class="tok-kw">${text}</span>`;
      else out += text;
      last = TOKEN_RE.lastIndex;
    }
    out += escapeHtml(sql.slice(last));
    // a trailing newline needs content to keep the overlay as tall as the textarea
    return out + '\n';
  }

  // ---------------------------------------------------------------------------
  // State
  // ---------------------------------------------------------------------------
  const state = {
    notebooks: [],
    notebook: null,      // { id, name, cells: [{id, sql}] }
    results: {},         // cell id -> result state (from the server)
    cellViews: new Map(),// cell id -> view
    catalog: null,
    selectedCell: null,
    detailsTable: null,
    info: null,
  };

  // ---------------------------------------------------------------------------
  // Live events
  // ---------------------------------------------------------------------------
  let eventSource = null;
  function connectEvents() {
    eventSource = new EventSource('/api/events');
    eventSource.addEventListener('hello', () => {
      $('#live').classList.add('on');
      $('#live').title = 'Live: changes from MCP clients and other tabs appear immediately';
      // resynchronise after (re)connecting
      refreshNotebookList();
      if (state.notebook) loadNotebook(state.notebook.id, { keepScroll: true });
      refreshCatalog();
    });
    eventSource.onerror = () => {
      $('#live').classList.remove('on');
      $('#live').title = 'Disconnected - reconnecting...';
    };
    const on = (type, fn) => eventSource.addEventListener(type, (e) => {
      try { fn(JSON.parse(e.data)); } catch (err) { console.error(type, err); }
    });
    on('notebooks', (d) => renderNotebookList(d.notebooks));
    on('notebook', (d) => onNotebookEvent(d));
    on('cell_state', (d) => onCellState(d));
    on('cell_progress', (d) => onCellProgress(d));
    on('catalog_changed', () => refreshCatalogDebounced());
    on('focus', (d) => onFocus(d));
    on('activity', (d) => {
      if (d.source === 'mcp') toast(`MCP: ${d.action.replace(/_/g, ' ')}`, d.detail);
    });
  }

  // ---------------------------------------------------------------------------
  // Notebooks
  // ---------------------------------------------------------------------------
  async function refreshNotebookList() {
    const data = await api('GET', '/api/notebooks');
    renderNotebookList(data.notebooks);
  }

  function renderNotebookList(notebooks) {
    state.notebooks = notebooks;
    const list = $('#notebook-list');
    list.replaceChildren(...notebooks.map((nb) => h('li', {
      class: state.notebook && nb.id === state.notebook.id ? 'active' : '',
      title: `${nb.cell_count} cells`,
      onclick: () => openNotebook(nb.id),
      ondblclick: (e) => { e.stopPropagation(); renameNotebookPrompt(nb); },
    }, h('span', { class: 'name', text: nb.name }),
    h('button', { class: 'btn ghost small', title: 'Rename', onclick: (e) => { e.stopPropagation(); renameNotebookPrompt(nb); } }, '✎'),
    h('button', { class: 'btn ghost small', title: 'Delete', onclick: (e) => { e.stopPropagation(); deleteNotebook(nb); } }, '✕'))));
    if (state.notebook && !notebooks.some((nb) => nb.id === state.notebook.id)) {
      // the open notebook was deleted elsewhere
      if (notebooks.length) openNotebook(notebooks[0].id);
      else createNotebook();
    }
  }

  async function renameNotebookPrompt(nb) {
    const name = prompt('Rename notebook', nb.name);
    if (name && name !== nb.name) await api('PATCH', `/api/notebooks/${nb.id}`, { name, client: CLIENT_ID });
  }

  async function deleteNotebook(nb) {
    if (!confirm(`Delete notebook "${nb.name}"?`)) return;
    await api('DELETE', `/api/notebooks/${nb.id}`);
  }

  async function createNotebook() {
    const n = state.notebooks.length + 1;
    const data = await api('POST', '/api/notebooks', { name: `Notebook ${n}` });
    await openNotebook(data.notebook.id);
    const first = state.notebook.cells[0];
    if (first) state.cellViews.get(first.id)?.focus();
  }

  async function openNotebook(id) {
    if (location.hash !== `#/notebook/${id}`) history.replaceState(null, '', `#/notebook/${id}`);
    await loadNotebook(id);
  }

  async function loadNotebook(id, opts = {}) {
    let data;
    try {
      data = await api('GET', `/api/notebooks/${id}`);
    } catch (e) {
      if (state.notebooks.length) return openNotebook(state.notebooks[0].id);
      return;
    }
    const switching = !state.notebook || state.notebook.id !== id;
    state.notebook = data.notebook;
    if (switching) {
      state.results = {};
      state.cellViews.forEach((v) => v.root.remove());
      state.cellViews.clear();
      api('POST', '/api/focus', { notebook_id: id }).catch(() => {});
    }
    Object.assign(state.results, data.results);
    $('#notebook-title').value = state.notebook.name;
    document.title = `${state.notebook.name} - DuckDB Web`;
    renderCells(opts.keepScroll ? '' : CLIENT_ID);
    for (const [cellId, result] of Object.entries(data.results)) {
      state.cellViews.get(cellId)?.setResult(result);
    }
    renderNotebookList(state.notebooks);
  }

  function onNotebookEvent(d) {
    const nb = d.notebook;
    const entry = state.notebooks.find((n) => n.id === nb.id);
    if (entry) { entry.name = nb.name; entry.cell_count = nb.cells.length; }
    if (!state.notebook || nb.id !== state.notebook.id) {
      renderNotebookList(state.notebooks);
      return;
    }
    state.notebook = nb;
    if (document.activeElement !== $('#notebook-title')) $('#notebook-title').value = nb.name;
    renderCells(d.origin);
  }

  // Reconciles the cell views with state.notebook.cells, keeping existing editors
  function renderCells(origin) {
    const container = $('#cells');
    const cells = state.notebook.cells;
    const seen = new Set();
    let previous = null;
    cells.forEach((cell, index) => {
      seen.add(cell.id);
      let view = state.cellViews.get(cell.id);
      if (!view) {
        view = new CellView(cell);
        state.cellViews.set(cell.id, view);
        const result = state.results[cell.id];
        if (result) view.setResult(result);
      } else if (origin !== CLIENT_ID) {
        view.setSqlFromServer(cell.sql);
      }
      view.cell = cell;
      view.setIndex(index);
      const expected = previous ? previous.root.nextSibling : container.firstChild;
      if (expected !== view.root) {
        if (previous) previous.root.after(view.root);
        else container.prepend(view.root);
      }
      previous = view;
    });
    for (const [id, view] of state.cellViews) {
      if (!seen.has(id)) { view.root.remove(); state.cellViews.delete(id); }
    }
    if (!cells.length) {
      container.replaceChildren(h('div', { class: 'empty-state', text: 'This notebook is empty. Add a cell to get started.' }));
    } else {
      container.querySelector('.empty-state')?.remove();
    }
  }

  async function addCell(position, sql = '', focus = true) {
    const data = await api('POST', `/api/notebooks/${state.notebook.id}/cells`, { sql, position, client: CLIENT_ID });
    state.notebook = data.notebook;
    renderCells(CLIENT_ID);
    const view = state.cellViews.get(data.cell_id);
    if (view && focus) { view.focus(); view.root.scrollIntoView({ block: 'nearest', behavior: 'smooth' }); }
    return data.cell_id;
  }

  async function runCell(cellId) {
    const view = state.cellViews.get(cellId);
    if (view) await view.flush();
    await api('POST', `/api/notebooks/${state.notebook.id}/cells/${cellId}/run`);
  }

  async function runAll() {
    for (const cell of state.notebook.cells) {
      const view = state.cellViews.get(cell.id);
      if (view) await view.flush();
    }
    // runs sequentially on the server (one connection per notebook), stop at the first failure
    for (const cell of [...state.notebook.cells]) {
      if (!cell.sql.trim()) continue;
      const done = waitForRun(cell.id);
      try {
        await api('POST', `/api/notebooks/${state.notebook.id}/cells/${cell.id}/run`);
      } catch (e) {
        runWaiters.delete(cell.id);
        toast('Could not run the cell', e.message, 'error');
        break;
      }
      const result = await done;
      if (result.status !== 'success') break;
    }
  }

  const runWaiters = new Map();
  function waitForRun(cellId) {
    return new Promise((resolve) => runWaiters.set(cellId, resolve));
  }

  function onCellState(result) {
    if (!state.notebook || result.notebook_id !== state.notebook.id) return;
    state.results[result.cell_id] = result;
    state.cellViews.get(result.cell_id)?.setResult(result);
    if (['success', 'error', 'cancelled'].includes(result.status)) {
      const waiter = runWaiters.get(result.cell_id);
      if (waiter) { runWaiters.delete(result.cell_id); waiter(result); }
    }
  }

  function onCellProgress(p) {
    if (!state.notebook || p.notebook_id !== state.notebook.id) return;
    state.cellViews.get(p.cell_id)?.setProgress(p.progress, p.elapsed_ms);
  }

  async function onFocus(d) {
    if (!$('#follow-mcp').checked) return;
    if (!state.notebook || state.notebook.id !== d.notebook_id) {
      await refreshNotebookList();
      await openNotebook(d.notebook_id);
    }
    if (d.cell_id) {
      const view = state.cellViews.get(d.cell_id);
      if (view) {
        view.root.scrollIntoView({ block: 'center', behavior: 'smooth' });
        view.root.classList.remove('flash');
        void view.root.offsetWidth;
        view.root.classList.add('flash');
      }
    }
  }

  // ---------------------------------------------------------------------------
  // Cell view
  // ---------------------------------------------------------------------------
  class CellView {
    constructor(cell) {
      this.cell = cell;
      this.pendingSave = null;
      this.lastSaved = cell.sql;
      this.result = null;
      this.tab = 'table';
      this.sort = null;

      this.indexEl = h('span', { class: 'index' });
      this.statusEl = h('span', { class: 'status' });
      this.progressEl = h('div', { class: 'progress', hidden: true }, h('div'));
      this.textarea = h('textarea', { spellcheck: 'false', autocapitalize: 'off', autocomplete: 'off', placeholder: 'SELECT ...' });
      this.pre = h('pre', { 'aria-hidden': 'true' });
      this.editor = h('div', { class: 'editor' }, this.pre, this.textarea);
      this.resultEl = h('div', { class: 'result', hidden: true });

      const toolbar = h('div', { class: 'cell-toolbar' },
        h('button', { class: 'btn ghost small run', title: 'Run (Ctrl+Enter)', onclick: () => runCell(this.cell.id) }, '▶'),
        this.indexEl,
        this.statusEl,
        h('span', { class: 'spacer' }),
        h('button', { class: 'btn ghost small', title: 'Format SQL', onclick: () => this.format() }, '{ }'),
        h('button', { class: 'btn ghost small', title: 'Move up', onclick: () => this.move(-1) }, '↑'),
        h('button', { class: 'btn ghost small', title: 'Move down', onclick: () => this.move(1) }, '↓'),
        h('button', { class: 'btn ghost small', title: 'Add cell below', onclick: () => addCell(this.position() + 1) }, '+'),
        h('button', { class: 'btn ghost small', title: 'Delete cell', onclick: () => this.remove() }, '✕'));
      this.root = h('div', { class: 'cell', 'data-cell': cell.id }, toolbar, this.progressEl, this.editor, this.resultEl);
      this.root.addEventListener('mousedown', () => selectCell(this));

      this.textarea.value = cell.sql;
      this.textarea.addEventListener('input', () => this.onInput());
      this.textarea.addEventListener('keydown', (e) => this.onKeyDown(e));
      this.textarea.addEventListener('focus', () => selectCell(this));
      this.textarea.addEventListener('blur', () => { this.flush(); setTimeout(() => hideCompletion(this), 150); });
      this.renderEditor();
    }

    position() { return state.notebook.cells.findIndex((c) => c.id === this.cell.id); }
    focus() { this.textarea.focus(); }
    setIndex(i) { this.indexEl.textContent = `[${i + 1}]`; }

    renderEditor() {
      this.pre.innerHTML = highlight(this.textarea.value);
    }

    onInput() {
      this.renderEditor();
      clearTimeout(this.pendingSave);
      this.pendingSave = setTimeout(() => this.flush(), 400);
      completionOnInput(this);
    }

    async flush() {
      clearTimeout(this.pendingSave);
      this.pendingSave = null;
      const sql = this.textarea.value;
      if (sql === this.lastSaved) return;
      this.lastSaved = sql;
      this.cell.sql = sql;
      try {
        await api('PATCH', `/api/notebooks/${state.notebook.id}/cells/${this.cell.id}`, { sql, client: CLIENT_ID });
      } catch (e) {
        toast('Could not save the cell', e.message, 'error');
      }
    }

    setSqlFromServer(sql) {
      if (sql === this.textarea.value) { this.lastSaved = sql; return; }
      // keep local typing that has not been saved yet
      if (document.activeElement === this.textarea && this.pendingSave) return;
      const { selectionStart, selectionEnd } = this.textarea;
      this.textarea.value = sql;
      this.lastSaved = sql;
      if (document.activeElement === this.textarea) {
        this.textarea.setSelectionRange(Math.min(selectionStart, sql.length), Math.min(selectionEnd, sql.length));
      }
      this.renderEditor();
    }

    onKeyDown(e) {
      if (completionKeyDown(this, e)) return;
      const mod = e.ctrlKey || e.metaKey;
      if (e.key === 'Enter' && mod) {
        e.preventDefault();
        runCell(this.cell.id);
      } else if (e.key === 'Enter' && e.shiftKey) {
        e.preventDefault();
        runCell(this.cell.id);
        const next = state.notebook.cells[this.position() + 1];
        if (next) state.cellViews.get(next.id)?.focus();
        else addCell(this.position() + 1);
      } else if (e.key === 'Tab' && !e.shiftKey) {
        e.preventDefault();
        this.insertText('    ');
      } else if (e.key === '/' && mod) {
        e.preventDefault();
        this.toggleComment();
      } else if (e.key === ' ' && e.ctrlKey) {
        e.preventDefault();
        triggerCompletion(this, true);
      } else if (e.key === 'Escape') {
        this.textarea.blur();
      }
    }

    insertText(text) {
      const ta = this.textarea;
      ta.setRangeText(text, ta.selectionStart, ta.selectionEnd, 'end');
      this.onInput();
    }

    toggleComment() {
      const ta = this.textarea;
      const value = ta.value;
      const start = value.lastIndexOf('\n', ta.selectionStart - 1) + 1;
      let end = value.indexOf('\n', ta.selectionEnd);
      if (end < 0) end = value.length;
      const lines = value.slice(start, end).split('\n');
      const commented = lines.every((l) => /^\s*--/.test(l) || !l.trim());
      const updated = lines.map((l) => (commented ? l.replace(/^(\s*)-- ?/, '$1') : `-- ${l}`)).join('\n');
      ta.setRangeText(updated, start, end, 'select');
      this.onInput();
    }

    async format() {
      const sql = this.textarea.value;
      if (!sql.trim()) return;
      try {
        const data = await api('POST', '/api/format', { sql });
        this.textarea.value = data.sql;
        this.onInput();
      } catch (e) {
        toast('Could not format the SQL', e.message, 'error');
      }
    }

    async move(delta) {
      const pos = this.position() + delta;
      if (pos < 0 || pos >= state.notebook.cells.length) return;
      await api('POST', `/api/notebooks/${state.notebook.id}/cells/${this.cell.id}/move`, { position: pos, client: CLIENT_ID });
    }

    async remove() {
      if (this.textarea.value.trim() && !confirm('Delete this cell?')) return;
      await api('DELETE', `/api/notebooks/${state.notebook.id}/cells/${this.cell.id}?client=${CLIENT_ID}`);
    }

    setProgress(progress, elapsed) {
      const bar = this.progressEl;
      bar.hidden = false;
      if (progress >= 0) {
        bar.classList.remove('indeterminate');
        bar.firstChild.style.width = `${Math.min(100, progress)}%`;
      } else {
        bar.classList.add('indeterminate');
      }
      this.statusEl.className = 'status';
      this.statusEl.replaceChildren(h('span', { text: `Running… ${formatMs(elapsed)}${progress >= 0 ? ` (${progress.toFixed(0)}%)` : ''}` }));
    }

    setResult(result) {
      const isNewRun = !this.result || this.result.run_id !== result.run_id || this.result.status !== result.status;
      this.result = result;
      const running = result.status === 'running' || result.status === 'queued';
      this.progressEl.hidden = !running;
      if (running) {
        this.progressEl.classList.add('indeterminate');
        this.statusEl.className = 'status';
        this.statusEl.replaceChildren(...children(h('span', { text: result.status === 'queued' ? 'Queued…' : 'Running…' }),
          result.source === 'mcp' ? h('span', { class: 'badge', text: 'MCP' }) : null));
        return;
      }
      const badge = result.source === 'mcp' ? h('span', { class: 'badge', title: 'Run by an MCP client', text: 'MCP' }) : null;
      if (result.status === 'success') {
        this.statusEl.className = 'status ok';
        const rows = result.columns.length ? `${formatCount(result.row_count)} row${result.row_count === 1 ? '' : 's'}` : result.statement_type;
        this.statusEl.replaceChildren(...children(h('span', { text: `✓ ${rows}` }), h('span', { text: formatMs(result.elapsed_ms) }), badge));
      } else if (result.status === 'error' || result.status === 'cancelled') {
        this.statusEl.className = 'status error';
        this.statusEl.replaceChildren(...children(h('span', { text: result.status === 'cancelled' ? 'Cancelled' : `✗ ${result.error_type || 'Error'}` }),
          h('span', { text: formatMs(result.elapsed_ms) }), badge));
      }
      if (isNewRun) this.renderResult();
    }

    renderResult() {
      const result = this.result;
      const el = this.resultEl;
      if (!result || result.status === 'idle') { el.hidden = true; return; }
      el.hidden = false;
      if (result.status === 'error' || result.status === 'cancelled') {
        el.replaceChildren(h('div', { class: 'error-box', text: result.error }));
        return;
      }
      if (!result.columns.length) {
        el.replaceChildren(h('div', { class: 'result-bar', text: `${result.statement_type} completed` }));
        return;
      }
      this.sort = null;
      const tabs = h('div', { class: 'tabs' },
        h('button', { class: `tab ${this.tab === 'table' ? 'active' : ''}`, onclick: () => { this.tab = 'table'; this.renderResult(); } }, 'Table'),
        h('button', { class: `tab ${this.tab === 'columns' ? 'active' : ''}`, onclick: () => { this.tab = 'columns'; this.renderResult(); } }, 'Columns'));
      const plural = (n, word) => `${formatCount(n)} ${word}${n === 1 ? '' : 's'}`;
      const info = result.truncated
        ? `${plural(result.row_count, 'row')} (${formatCount(result.stored_rows)} kept) \u00B7 ${plural(result.columns.length, 'column')}`
        : `${plural(result.row_count, 'row')} \u00B7 ${plural(result.columns.length, 'column')}`;
      const base = `/api/notebooks/${result.notebook_id}/cells/${result.cell_id}`;
      const bar = h('div', { class: 'result-bar' }, tabs, h('span', { text: info }), h('span', { class: 'spacer' }),
        h('button', { class: 'btn ghost small', title: 'Copy as TSV (pastes into spreadsheets)', onclick: () => copyResult(base, 'tsv') }, 'Copy'),
        h('a', { class: 'btn ghost small', href: `${base}/export?format=csv`, download: 'result.csv', title: 'Download CSV' }, 'CSV'),
        h('button', { class: 'btn ghost small', title: 'Hide result', onclick: () => { el.hidden = true; } }, '―'));
      const body = h('div');
      el.replaceChildren(bar, body);
      if (this.tab === 'table') {
        renderGrid(body, result.columns, (offset, limit) => api('GET', `${base}/result?offset=${offset}&limit=${limit}`), result.stored_rows);
      } else {
        body.replaceChildren(h('div', { class: 'loading', text: 'Computing column statistics…' }));
        api('GET', `${base}/summary`).then((summary) => renderColumnExplorer(body, summary))
          .catch((e) => body.replaceChildren(h('div', { class: 'error-box', text: e.message })));
      }
    }
  }

  async function copyResult(base, format) {
    try {
      const res = await fetch(`${base}/export?format=${format}`);
      const text = await res.text();
      await navigator.clipboard.writeText(text);
      toast('Copied the result to the clipboard');
    } catch (e) {
      toast('Copy failed', e.message, 'error');
    }
  }

  function selectCell(view) {
    if (state.selectedCell === view) return;
    state.selectedCell?.root.classList.remove('selected');
    state.selectedCell = view;
    view.root.classList.add('selected');
  }

  // ---------------------------------------------------------------------------
  // Result grid (pages are loaded while scrolling)
  // ---------------------------------------------------------------------------
  function renderGrid(container, columns, fetchPage, totalRows, initialRows) {
    const numeric = columns.map((c) => isNumericType(c.type));
    let rows = initialRows ? [...initialRows] : [];
    let loading = false;
    let sort = null;
    const tbody = h('tbody');
    const more = h('div', { class: 'grid-more' });
    const head = h('tr', null, h('th', { class: 'rownum', text: '#' }), columns.map((c, i) => h('th', {
      title: `${c.name} (${c.type}) - click to sort the loaded rows`,
      onclick: () => {
        sort = sort && sort.col === i ? (sort.dir === 1 ? { col: i, dir: -1 } : null) : { col: i, dir: 1 };
        head.querySelectorAll('.sort').forEach((s) => s.remove());
        if (sort) head.children[i + 1].firstChild.after(h('span', { class: 'sort', text: sort.dir === 1 ? '▲' : '▼' }));
        redraw();
      },
    }, h('span', { text: c.name }), h('span', { class: 'ctype', text: c.type }))));
    const table = h('table', { class: 'grid' }, h('thead', null, head), tbody);
    const wrap = h('div', { class: 'grid-wrap' }, table, more);
    container.replaceChildren(wrap);

    function cellNode(value, col) {
      if (value === null) return h('td', { class: 'null', text: 'NULL' });
      const text = typeof value === 'string' ? value : String(value);
      return h('td', { class: numeric[col] ? 'num' : '', title: text.length > 60 ? text : null, text: text.length > 1000 ? `${text.slice(0, 1000)}…` : text });
    }

    function appendRows(from) {
      const frag = document.createDocumentFragment();
      for (let i = from; i < rows.length; i++) {
        const row = rows[i];
        frag.append(h('tr', null, h('td', { class: 'rownum', text: row.__index + 1 }), row.map((v, c) => cellNode(v, c))));
      }
      tbody.append(frag);
    }

    function compare(a, b, col) {
      const x = a[col]; const y = b[col];
      if (x === y) return 0;
      if (x === null) return 1;
      if (y === null) return -1;
      if (numeric[col]) return Number(x) - Number(y);
      return String(x) < String(y) ? -1 : 1;
    }

    function redraw() {
      const sorted = sort ? [...rows].sort((a, b) => sort.dir * compare(a, b, sort.col)) : rows;
      tbody.replaceChildren();
      const keep = rows;
      rows = sorted;
      appendRows(0);
      rows = keep;
      updateMore();
    }

    function updateMore() {
      more.textContent = rows.length < totalRows ? `${formatCount(rows.length)} of ${formatCount(totalRows)} rows loaded — scroll for more` : '';
      more.hidden = !more.textContent;
    }

    async function loadMore() {
      if (loading || rows.length >= totalRows) return;
      loading = true;
      try {
        const page = await fetchPage(rows.length, PAGE_SIZE);
        const from = rows.length;
        page.rows.forEach((r, i) => { r.__index = from + i; rows.push(r); });
        if (sort) redraw(); else { appendRows(from); updateMore(); }
      } catch (e) {
        more.textContent = e.message;
      } finally {
        loading = false;
      }
      if (wrap.scrollHeight <= wrap.clientHeight + 40) loadMore();
    }

    tbody.addEventListener('click', (e) => {
      const td = e.target.closest('td');
      if (!td || td.classList.contains('rownum')) return;
      tbody.querySelectorAll('td.selected').forEach((x) => x.classList.remove('selected'));
      td.classList.add('selected');
    });
    tbody.addEventListener('dblclick', (e) => {
      const td = e.target.closest('td');
      if (!td) return;
      navigator.clipboard?.writeText(td.title || td.textContent).then(() => toast('Copied the value'));
    });
    wrap.addEventListener('scroll', () => {
      if (wrap.scrollTop + wrap.clientHeight > wrap.scrollHeight - 200) loadMore();
    });
    if (rows.length) {
      rows.forEach((r, i) => { r.__index = i; });
      appendRows(0);
      updateMore();
    } else {
      loadMore();
    }
  }

  // ---------------------------------------------------------------------------
  // Column explorer
  // ---------------------------------------------------------------------------
  function histogramSvg(bins) {
    const max = Math.max(...bins.map((b) => b.count), 1);
    const w = 100 / bins.length;
    const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
    svg.setAttribute('viewBox', '0 0 100 60');
    svg.setAttribute('preserveAspectRatio', 'none');
    svg.classList.add('hist');
    bins.forEach((b, i) => {
      const height = (b.count / max) * 58;
      const rect = document.createElementNS('http://www.w3.org/2000/svg', 'rect');
      rect.setAttribute('x', i * w + 0.3);
      rect.setAttribute('width', Math.max(w - 0.6, 0.4));
      rect.setAttribute('y', 60 - height);
      rect.setAttribute('height', Math.max(height, b.count ? 1 : 0));
      const title = document.createElementNS('http://www.w3.org/2000/svg', 'title');
      title.textContent = b.lo === b.hi ? `${b.lo}: ${formatCount(b.count)}` : `${b.lo} – ${b.hi}: ${formatCount(b.count)}`;
      rect.append(title);
      svg.append(rect);
    });
    return svg;
  }

  function renderColumnExplorer(container, summary) {
    const cards = summary.columns.map((c) => {
      const nullPct = c.count ? (100 * c.nulls) / c.count : 0;
      const stats = h('div', { class: 'stats' },
        h('span', { text: 'Distinct' }), h('span', { text: `${c.distinct_overflow ? '>' : ''}${formatCount(c.distinct)}` }),
        h('span', { text: 'Nulls' }), h('span', { text: `${formatCount(c.nulls)} (${nullPct.toFixed(1)}%)` }),
        c.min !== undefined ? [h('span', { text: 'Min' }), h('span', { text: c.min, title: c.min })] : null,
        c.max !== undefined ? [h('span', { text: 'Max' }), h('span', { text: c.max, title: c.max })] : null,
        c.mean !== undefined ? [h('span', { text: 'Mean' }), h('span', { text: Number(c.mean).toPrecision(6) })] : null);
      let chart = null;
      if (c.histogram && c.histogram.length) {
        chart = histogramSvg(c.histogram);
      } else if (c.top && c.top.length) {
        const max = Math.max(...c.top.map((t) => t.count), 1);
        chart = h('div', { class: 'top-values' }, c.top.map((t) => h('div', { class: 'row', title: `${t.value}: ${t.count}` },
          h('div', { class: 'fill', style: { width: `${(100 * t.count) / max}%` } }),
          h('span', { class: 'v', text: t.value }), h('span', { class: 'c', text: formatCount(t.count) }))));
      }
      return h('div', { class: 'col-card' },
        h('h4', null, h('span', { text: c.name }), h('span', { class: 'ctype', text: c.type })),
        h('div', { class: 'nullbar', title: `${nullPct.toFixed(1)}% NULL` }, h('div', { style: { width: `${nullPct}%` } })),
        stats, chart);
    });
    const note = summary.complete ? null : h('div', { class: 'grid-more', text: `Statistics over the first ${formatCount(summary.row_count)} rows` });
    container.replaceChildren(...children(h('div', { class: 'columns-view' }, cards), note));
  }

  // ---------------------------------------------------------------------------
  // Catalog
  // ---------------------------------------------------------------------------
  async function refreshCatalog() {
    try {
      state.catalog = await api('GET', '/api/catalog');
      renderCatalog();
      if (state.detailsTable) {
        const t = state.detailsTable;
        const exists = state.catalog.databases.some((d) => d.name === t.database && d.schemas.some((s) => s.name === t.schema && s.tables.some((x) => x.name === t.table)));
        if (!exists) closeDetails();
      }
    } catch (e) {
      $('#catalog').replaceChildren(h('div', { class: 'error-box', text: e.message }));
    }
  }
  const refreshCatalogDebounced = debounce(refreshCatalog, 250);

  const openNodes = new Set();
  function treeNode(key, summary, children, defaultOpen) {
    const details = h('details', null, summary, h('div', { class: 'children' }, children));
    details.open = openNodes.has(key) || (defaultOpen && !openNodes.has(`closed:${key}`));
    details.addEventListener('toggle', () => {
      if (details.open) { openNodes.add(key); openNodes.delete(`closed:${key}`); } else { openNodes.delete(key); openNodes.add(`closed:${key}`); }
    });
    return details;
  }

  function renderCatalog() {
    const filter = $('#catalog-filter').value.trim().toLowerCase();
    const catalog = state.catalog;
    if (!catalog) return;
    const dbNodes = catalog.databases.map((db) => {
      const schemaNodes = db.schemas.map((schema) => {
        const tables = schema.tables.filter((t) => !filter || t.name.toLowerCase().includes(filter) || t.columns.some((c) => c.name.toLowerCase().includes(filter)));
        if (filter && !tables.length) return null;
        const tableNodes = tables.map((t) => {
          const key = `${db.name}.${schema.name}.${t.name}`;
          const summary = h('summary', { title: t.comment || key },
            h('span', { class: 'kind', text: t.kind === 'view' ? 'V' : 'T' }),
            h('span', { class: 'label table-name', text: t.name }),
            t.estimated_rows !== undefined ? h('span', { class: 'count', text: formatCount(t.estimated_rows) }) : null,
            h('span', { class: 'actions' },
              h('button', { class: 'btn ghost small', title: 'Summarize', onclick: (e) => { e.preventDefault(); showTable(db.name, schema.name, t.name); } }, 'ℹ'),
              h('button', { class: 'btn ghost small', title: 'Query in a new cell', onclick: (e) => { e.preventDefault(); queryTable(db.name, schema.name, t.name); } }, '▶')));
          const cols = t.columns.map((c) => h('div', { class: 'leaf', title: `${c.name} ${c.type}${c.nullable ? '' : ' NOT NULL'}` },
            h('span', { class: 'label', text: c.name }), h('span', { class: 'type', text: c.type })));
          return treeNode(key, summary, cols, false);
        });
        const label = h('summary', null, h('span', { class: 'label', text: schema.name }), h('span', { class: 'count', text: schema.tables.length }));
        return treeNode(`${db.name}.${schema.name}`, label, tableNodes.length ? tableNodes : h('div', { class: 'empty', text: 'No tables' }), true);
      }).filter(Boolean);
      if (filter && !schemaNodes.length) return null;
      const label = h('summary', { title: db.path || 'in-memory' },
        h('span', { class: 'label table-name', text: db.name }),
        db.name === catalog.current_database ? h('span', { class: 'kind', text: 'current' }) : null,
        db.readonly ? h('span', { class: 'kind', text: 'read only' }) : null,
        h('span', { class: 'count', text: db.path ? db.path.split(/[\\/]/).pop() : 'memory' }),
        db.name !== catalog.current_database ? h('span', { class: 'actions' },
          h('button', { class: 'btn ghost small', title: 'Detach', onclick: (e) => { e.preventDefault(); addCell(undefined, `DETACH ${quoteIdent(db.name)};`).then(runCell); } }, '⏏')) : null);
      return treeNode(db.name, label, schemaNodes, true);
    }).filter(Boolean);
    $('#catalog').replaceChildren(...(dbNodes.length ? dbNodes : [h('div', { class: 'empty', text: filter ? 'No matches' : 'No databases' })]));
  }

  async function queryTable(db, schema, table) {
    const cellId = await addCell(undefined, `FROM ${qualified(db, schema, table)}\nLIMIT 1000;`);
    runCell(cellId);
  }

  function closeDetails() {
    $('#details').hidden = true;
    state.detailsTable = null;
  }

  async function showTable(db, schema, table) {
    state.detailsTable = { database: db, schema, table };
    const panel = $('#details');
    panel.hidden = false;
    $('#details-title').textContent = qualified(db, schema, table);
    const body = $('#details-body');
    body.replaceChildren(h('div', { class: 'loading', text: 'Summarizing…' }));
    try {
      const data = await api('GET', `/api/table?database=${encodeURIComponent(db)}&schema=${encodeURIComponent(schema)}&table=${encodeURIComponent(table)}`);
      if (!state.detailsTable || state.detailsTable.table !== table) return;
      const summaryCols = data.summary.columns.map((c) => c.name);
      const idx = (name) => summaryCols.indexOf(name);
      const rows = data.summary.rows.map((r) => {
        const nullPct = parseFloat(r[idx('null_percentage')]) || 0;
        return h('tr', null,
          h('td', { title: r[idx('column_name')], text: r[idx('column_name')] }),
          h('td', { class: 'type', title: r[idx('column_type')], text: r[idx('column_type')] }),
          h('td', { title: r[idx('min')] ?? '', text: r[idx('min')] ?? 'NULL' }),
          h('td', { title: r[idx('max')] ?? '', text: r[idx('max')] ?? 'NULL' }),
          h('td', { text: r[idx('approx_unique')] ?? '' }),
          h('td', null, `${nullPct.toFixed(1)}%`, h('div', { class: 'nullbar' }, h('div', { style: { width: `${nullPct}%` } }))));
      });
      const previewWrap = h('div');
      body.replaceChildren(
        h('div', { class: 'details-section' }, h('h5', { text: 'Rows' }), h('div', { class: 'big-number', text: formatCount(data.row_count) })),
        h('div', { class: 'details-section' }, h('h5', { text: 'Columns' }),
          h('table', { class: 'summary-table' },
            h('thead', null, h('tr', null, ['Column', 'Type', 'Min', 'Max', 'Distinct', 'Null'].map((t) => h('th', { text: t })))),
            h('tbody', null, rows))),
        h('div', { class: 'details-section' }, h('h5', { text: 'Preview' }), previewWrap));
      renderGrid(previewWrap, data.preview.columns, null, data.preview.rows.length, data.preview.rows);
    } catch (e) {
      body.replaceChildren(h('div', { class: 'error-box', text: e.message }));
    }
  }

  // ---------------------------------------------------------------------------
  // Autocomplete
  // ---------------------------------------------------------------------------
  const completion = { view: null, items: [], active: 0, start: 0, available: true, seq: 0 };

  function catalogWords() {
    const words = new Set();
    for (const db of state.catalog?.databases || []) {
      words.add(db.name);
      for (const s of db.schemas) {
        words.add(s.name);
        for (const t of s.tables) {
          words.add(t.name);
          t.columns.forEach((c) => words.add(c.name));
        }
      }
    }
    return words;
  }

  const completionOnInput = debounce((view) => triggerCompletion(view, false), 120);

  async function triggerCompletion(view, explicit) {
    const ta = view.textarea;
    if (document.activeElement !== ta) return;
    const cursor = ta.selectionStart;
    const before = ta.value.slice(0, cursor);
    const word = /[A-Za-z0-9_."]*$/.exec(before)[0];
    if (!explicit && (word.length < 2 || /^\d/.test(word))) { hideCompletion(); return; }
    const seq = ++completion.seq;
    let items = [];
    let start = cursor - word.replace(/^.*\./, '').length;
    if (completion.available) {
      try {
        const data = await api('POST', '/api/autocomplete', { sql: before });
        completion.available = data.available;
        if (data.available && data.suggestions.length) {
          start = data.suggestions[0].start;
          items = data.suggestions.map((s) => s.text);
        }
      } catch (e) { completion.available = false; }
    }
    if (!completion.available) {
      const prefix = word.replace(/^.*\./, '').replace(/"/g, '').toLowerCase();
      const pool = [...catalogWords(), ...[...SQL_KEYWORDS].map((k) => k)];
      items = pool.filter((w) => w.toLowerCase().startsWith(prefix) && w.toLowerCase() !== prefix).slice(0, 50);
    }
    if (seq !== completion.seq || document.activeElement !== ta || ta.selectionStart !== cursor) return;
    completion.explicit = explicit;
    const typed = ta.value.slice(start, cursor);
    items = items.filter((s) => s !== typed);
    if (!items.length) { hideCompletion(); return; }
    showCompletion(view, items, start);
  }

  function caretCoordinates(ta, pos) {
    const style = getComputedStyle(ta);
    const rect = ta.getBoundingClientRect();
    const mirror = h('div', { style: {
      position: 'fixed', visibility: 'hidden', whiteSpace: 'pre-wrap', overflowWrap: 'anywhere', boxSizing: 'border-box',
      font: style.font, lineHeight: style.lineHeight, padding: style.padding, tabSize: style.tabSize,
      left: `${rect.left}px`, top: `${rect.top}px`, width: `${rect.width}px`,
    } });
    mirror.textContent = ta.value.slice(0, pos);
    const marker = h('span', { text: '\u200b' });
    mirror.append(marker);
    document.body.append(mirror);
    const m = marker.getBoundingClientRect();
    mirror.remove();
    return { left: m.left, top: m.bottom };
  }

  function showCompletion(view, items, start) {
    completion.view = view;
    completion.items = items.slice(0, 100);
    completion.active = 0;
    completion.start = start;
    const box = $('#completion');
    box.replaceChildren(...completion.items.map((item, i) => h('div', {
      class: i === 0 ? 'active' : '',
      onmousedown: (e) => { e.preventDefault(); completion.active = i; acceptCompletion(); },
    }, item)));
    const pos = caretCoordinates(view.textarea, view.textarea.selectionStart);
    box.style.left = `${Math.min(pos.left, window.innerWidth - 260)}px`;
    box.hidden = false;
    const lineHeight = parseFloat(getComputedStyle(view.textarea).lineHeight) || 20;
    if (pos.top + box.offsetHeight + 4 > window.innerHeight) {
      // not enough room below the caret: open upwards
      box.style.top = `${Math.max(0, pos.top - lineHeight - box.offsetHeight - 2)}px`;
    } else {
      box.style.top = `${pos.top + 2}px`;
    }
  }

  function hideCompletion(view) {
    if (view && completion.view !== view) return;
    $('#completion').hidden = true;
    completion.view = null;
  }

  function acceptCompletion() {
    const view = completion.view;
    if (!view) return;
    const ta = view.textarea;
    const text = completion.items[completion.active];
    ta.setRangeText(text, completion.start, ta.selectionStart, 'end');
    hideCompletion();
    view.renderEditor();
    clearTimeout(view.pendingSave);
    view.pendingSave = setTimeout(() => view.flush(), 400);
  }

  function completionKeyDown(view, e) {
    if ($('#completion').hidden || completion.view !== view) return false;
    const box = $('#completion');
    if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
      e.preventDefault();
      box.children[completion.active]?.classList.remove('active');
      completion.active = (completion.active + (e.key === 'ArrowDown' ? 1 : -1) + completion.items.length) % completion.items.length;
      box.children[completion.active]?.classList.add('active');
      box.children[completion.active]?.scrollIntoView({ block: 'nearest' });
      return true;
    }
    // Enter only accepts suggestions that were asked for (Ctrl+Space), so typing newlines stays natural
    if ((e.key === 'Tab' || (e.key === 'Enter' && completion.explicit)) && !e.ctrlKey && !e.metaKey && !e.shiftKey) {
      e.preventDefault();
      acceptCompletion();
      return true;
    }
    if (e.key === 'Escape') {
      e.preventDefault();
      hideCompletion();
      return true;
    }
    return false;
  }

  // ---------------------------------------------------------------------------
  // File upload (drag & drop)
  // ---------------------------------------------------------------------------
  function tableNameFor(fileName) {
    let name = fileName.replace(/\.(csv|tsv|txt|parquet|json|jsonl|ndjson|xlsx)(\.gz|\.zst)?$/i, '').replace(/[^A-Za-z0-9_]/g, '_').toLowerCase();
    if (!/^[a-z_]/.test(name)) name = `t_${name}`;
    return name || 'uploaded';
  }

  async function uploadFiles(files) {
    for (const file of files) {
      try {
        toast(`Uploading ${file.name}…`);
        const data = await api('POST', `/api/upload?filename=${encodeURIComponent(file.name)}`, file);
        const path = data.path.replace(/'/g, "''");
        const cellId = await addCell(undefined, `CREATE OR REPLACE TABLE ${quoteIdent(tableNameFor(file.name))} AS\nFROM '${path}';`);
        await runCell(cellId);
      } catch (e) {
        toast(`Could not load ${file.name}`, e.message, 'error');
      }
    }
  }

  function setupDrop() {
    let depth = 0;
    const overlay = $('#drop-overlay');
    window.addEventListener('dragenter', (e) => {
      if (![...e.dataTransfer.types].includes('Files')) return;
      depth++;
      overlay.hidden = false;
    });
    window.addEventListener('dragleave', () => { depth = Math.max(0, depth - 1); if (!depth) overlay.hidden = true; });
    window.addEventListener('dragover', (e) => { if ([...e.dataTransfer.types].includes('Files')) e.preventDefault(); });
    window.addEventListener('drop', (e) => {
      if (!e.dataTransfer.files.length) return;
      e.preventDefault();
      depth = 0;
      overlay.hidden = true;
      uploadFiles([...e.dataTransfer.files]);
    });
    $('#file-input').addEventListener('change', (e) => { uploadFiles([...e.target.files]); e.target.value = ''; });
  }

  // ---------------------------------------------------------------------------
  // Chrome
  // ---------------------------------------------------------------------------
  function setupTheme() {
    const saved = localStorage.getItem('duckdb-web-theme');
    const dark = saved ? saved === 'dark' : window.matchMedia('(prefers-color-scheme: dark)').matches;
    document.documentElement.dataset.theme = dark ? 'dark' : 'light';
    $('#theme').addEventListener('click', () => {
      const next = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
      document.documentElement.dataset.theme = next;
      localStorage.setItem('duckdb-web-theme', next);
    });
  }

  function setupResizer() {
    const resizer = $('#sidebar-resizer');
    const sidebar = $('#sidebar');
    const saved = localStorage.getItem('duckdb-web-sidebar');
    if (saved) sidebar.style.width = `${saved}px`;
    resizer.addEventListener('mousedown', (e) => {
      e.preventDefault();
      resizer.classList.add('active');
      const move = (ev) => { sidebar.style.width = `${Math.max(180, Math.min(600, ev.clientX))}px`; };
      const up = () => {
        resizer.classList.remove('active');
        localStorage.setItem('duckdb-web-sidebar', parseInt(sidebar.style.width, 10));
        window.removeEventListener('mousemove', move);
        window.removeEventListener('mouseup', up);
      };
      window.addEventListener('mousemove', move);
      window.addEventListener('mouseup', up);
    });
  }

  function setupMcpDialog() {
    $('#mcp-info').addEventListener('click', () => {
      const endpoint = `${location.origin}/mcp`;
      $('#mcp-endpoint').textContent = endpoint;
      $('#mcp-claude').textContent = `claude mcp add --transport http duckdb ${endpoint}`;
      $('#mcp-json').textContent = JSON.stringify({ mcpServers: { duckdb: { type: 'http', url: endpoint } } }, null, 2);
      $('#mcp-dialog').showModal();
    });
  }

  function setupChrome() {
    $('#new-notebook').addEventListener('click', createNotebook);
    $('#add-cell').addEventListener('click', () => addCell(undefined));
    $('#run-all').addEventListener('click', runAll);
    $('#cancel').addEventListener('click', () => state.notebook && api('POST', `/api/notebooks/${state.notebook.id}/cancel`));
    $('#refresh-catalog').addEventListener('click', refreshCatalog);
    $('#catalog-filter').addEventListener('input', debounce(renderCatalog, 100));
    $('#details-close').addEventListener('click', closeDetails);
    $('#details-query').addEventListener('click', () => {
      const t = state.detailsTable;
      if (t) queryTable(t.database, t.schema, t.table);
    });
    $('#attach').addEventListener('click', async () => {
      const path = prompt('Path or URL of the database to attach (DuckDB, SQLite, ...)', 'my_database.duckdb');
      if (!path) return;
      const alias = tableNameFor(path.split(/[\\/]/).pop().replace(/\.(duckdb|db|ddb|sqlite)$/i, ''));
      const cellId = await addCell(undefined, `ATTACH '${path.replace(/'/g, "''")}' AS ${quoteIdent(alias)};`);
      runCell(cellId);
    });
    const title = $('#notebook-title');
    const saveTitle = () => {
      if (state.notebook && title.value.trim() && title.value !== state.notebook.name) {
        api('PATCH', `/api/notebooks/${state.notebook.id}`, { name: title.value.trim(), client: CLIENT_ID });
      }
    };
    title.addEventListener('change', saveTitle);
    title.addEventListener('keydown', (e) => { if (e.key === 'Enter') title.blur(); });
    window.addEventListener('hashchange', () => {
      const m = /^#\/notebook\/([\w-]+)/.exec(location.hash);
      if (m && (!state.notebook || state.notebook.id !== m[1])) openNotebook(m[1]);
    });
    document.addEventListener('keydown', (e) => {
      if (e.key === 'Escape' && !$('#details').hidden && !e.target.closest('textarea')) closeDetails();
    });
    window.addEventListener('beforeunload', () => {
      state.cellViews.forEach((v) => v.flush());
    });
    const follow = localStorage.getItem('duckdb-web-follow');
    if (follow !== null) $('#follow-mcp').checked = follow === '1';
    $('#follow-mcp').addEventListener('change', (e) => localStorage.setItem('duckdb-web-follow', e.target.checked ? '1' : '0'));
  }

  async function init() {
    setupTheme();
    setupChrome();
    setupResizer();
    setupMcpDialog();
    setupDrop();
    state.info = await api('GET', '/api/info').catch(() => null);
    await refreshNotebookList();
    const m = /^#\/notebook\/([\w-]+)/.exec(location.hash);
    const initial = m && state.notebooks.some((n) => n.id === m[1]) ? m[1] : state.notebooks[0]?.id;
    if (initial) await openNotebook(initial);
    else await createNotebook();
    refreshCatalog();
    connectEvents();
  }

  init().catch((e) => toast('Could not start the web UI', e.message, 'error'));
})();

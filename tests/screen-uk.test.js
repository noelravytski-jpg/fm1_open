// Checks the Ukrainian LCD build: tools/screen_uk.json -> app/screen_uk.c.
// Run: node --test tests/screen-uk.test.js
'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { execFileSync } = require('child_process');
const { render, glyphOrder, LATIN_TWINS } = require('../tools/gen-screen-uk.js');

const root = path.join(__dirname, '..');
const read = name => fs.readFileSync(path.join(root, name), 'utf8');
const entries = JSON.parse(read('tools/screen_uk.json'));
const screen = read('app/screen.c');
const order = glyphOrder();

// Everything the LCD can draw: digits, A-Z, space, the punctuation table of
// screen.c, the Latin-twin capitals and the own glyphs of text_uk.h.
const drawable = new Set(' 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ' + Object.keys(LATIN_TWINS).join('') + order);
for (const m of screen.slice(screen.indexOf('punctuation[][6]')).split('};')[0].matchAll(/\{(\d+),/g))
  drawable.add(String.fromCharCode(Number(m[1])));

// Panel names stay in Latin, as printed on the FM-1 case.
const PANEL = ['PRESETS', 'SELECT', 'ALGO', 'EDIT', 'HOME', 'SAVE', 'SEQ', 'ARP', 'GLO', 'PLAY', 'REC',
  'K1', 'K2', 'K3', 'K4', 'LFO', 'ENV', 'BPM', 'MIDI', 'DX7', 'BLE', 'USB'];
const words = s => new Set(s.match(/[A-Z0-9]+/g) || []);

test('app/screen_uk.c is generated from app/screen.c and tools/screen_uk.json', () => {
  assert.equal(read('app/screen_uk.c'), render(entries));
});

test('each English text is unique and is a literal in screen.c', () => {
  assert.equal(new Set(entries.map(e => e.en)).size, entries.length);
  for (const e of entries) assert.ok(screen.includes(JSON.stringify(e.en)), `not in screen.c: ${e.en}`);
});

test('Ukrainian fits the room on the LCD', () => {
  for (const e of entries) {
    assert.ok(e.max >= e.en.length, `max below English length: ${e.en}`);
    assert.ok([...e.uk].length <= e.max, `${[...e.uk].length} > ${e.max}: ${e.uk}`);
  }
});

test('every character can be drawn by the LCD font', () => {
  assert.equal(order.length, 21);
  for (const e of entries) for (const ch of e.uk) assert.ok(drawable.has(ch), `cannot draw "${ch}" in: ${e.uk}`);
});

test('numbers, spaces at the ends and panel names are kept', () => {
  for (const e of entries) {
    assert.deepEqual(e.uk.match(/\d+/g) || [], e.en.match(/\d+/g) || [], e.en);
    assert.equal(e.uk.match(/^\s*/)[0], e.en.match(/^\s*/)[0], e.en);
    assert.equal(e.uk.match(/\s*$/)[0], e.en.match(/\s*$/)[0], e.en);
    // `plain` lists words used in their ordinary sense here, not as a panel name.
    for (const name of PANEL)
      if (words(e.en).has(name) && !(e.plain || []).includes(name))
        assert.ok(words(e.uk).has(name), `${name} lost in: ${e.uk}`);
  }
});

test('no Russian letters', () => {
  for (const e of entries) assert.doesNotMatch(e.uk, /[ЫЭЁЪыэёъ]/, e.uk);
});

test('the browser simulator decodes the same letters', () => {
  assert.match(read('sdk/Simulator.js'), new RegExp(`const UK_LETTERS='${order}';`));
});

test('the Ukrainian screen source compiles and its glyphs are sound', t => {
  const cc = process.env.CC || 'cc';
  const flags = ['-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-array-parameter',
    '-DFM1_HOST_TEST', '-DFM1_OPEN_WEB', '-DFM1_LANG_UK=1', '-D_CRT_SECURE_NO_WARNINGS',
    ...['web/engine', 'web/synth', 'third_party/synth', 'sdk/include', 'app/synth', 'app'].flatMap(d => ['-I', path.join(root, d)])];
  const out = path.join(os.tmpdir(), 'fm1_screen_text_test' + (process.platform === 'win32' ? '.exe' : ''));
  try {
    execFileSync(cc, [...flags, '-fsyntax-only', path.join(root, 'app/screen_uk.c')], { stdio: 'pipe' });
    execFileSync(cc, [...flags, path.join(root, 'tests/screen_text_test.c'), '-o', out], { stdio: 'pipe' });
  } catch (error) {
    if (error.code === 'ENOENT') return t.skip(`no C compiler (${cc})`);
    throw new Error(String(error.stderr || error));
  }
  assert.match(execFileSync(out, { encoding: 'utf8' }), /^ok 21 glyphs/);
});

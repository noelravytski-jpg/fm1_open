// Checks the Ukrainian LCD texts (tools/screen_uk.json -> app/screen_uk.inc).
// Run: node --test tests/screen-uk.test.js
'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const path = require('path');
const { execFileSync } = require('child_process');
const { render } = require('../tools/gen-screen-uk.js');

const root = path.join(__dirname, '..');
const entries = JSON.parse(fs.readFileSync(path.join(root, 'tools/screen_uk.json'), 'utf8'));
const screen = fs.readFileSync(path.join(root, 'app/screen.c'), 'utf8');
const header = fs.readFileSync(path.join(root, 'app/text_uk.h'), 'utf8');

// Everything the LCD font can draw: digits, A-Z, space, the punctuation table
// in screen.c and the Ukrainian capitals in text_uk.h (lowercase draws as caps).
const drawable = new Set(' 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ');
for (const m of screen.slice(screen.indexOf('punctuation[][6]')).split('};')[0].matchAll(/\{(\d+),/g))
  drawable.add(String.fromCharCode(Number(m[1])));
for (const m of header.matchAll(/\{0x(04[0-9A-F]{2}),/g)) drawable.add(String.fromCharCode(parseInt(m[1], 16)));

// Panel names stay in Latin, as printed on the FM-1 case.
const PANEL = ['PRESETS', 'SELECT', 'ALGO', 'EDIT', 'HOME', 'SAVE', 'SEQ', 'ARP', 'GLO', 'PLAY', 'REC',
  'K1', 'K2', 'K3', 'K4', 'LFO', 'ENV', 'BPM', 'MIDI', 'DX7', 'BLE', 'USB'];
const words = s => new Set(s.match(/[A-Z0-9]+/g) || []);

test('app/screen_uk.inc is generated from tools/screen_uk.json', () => {
  assert.equal(fs.readFileSync(path.join(root, 'app/screen_uk.inc'), 'utf8'), render(entries));
});

test('each English text is unique and still on the screen', () => {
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
  for (const e of entries)
    for (const ch of e.uk) assert.ok(drawable.has(ch.toUpperCase()), `cannot draw "${ch}" in: ${e.uk}`);
});

test('numbers, spaces at the ends and panel names are kept', () => {
  for (const e of entries) {
    assert.deepEqual(e.uk.match(/\d+/g) || [], e.en.match(/\d+/g) || [], e.en);
    assert.equal(e.uk.match(/^\s*/)[0], e.en.match(/^\s*/)[0], e.en);
    assert.equal(e.uk.match(/\s*$/)[0], e.en.match(/\s*$/)[0], e.en);
    const uk = words(e.uk);
    // `plain` lists words used in their ordinary sense here, not as a panel name.
    for (const name of PANEL)
      if (words(e.en).has(name) && !(e.plain || []).includes(name)) assert.ok(uk.has(name), `${name} lost in: ${e.uk}`);
  }
});

test('no Russian letters', () => {
  for (const e of entries) assert.doesNotMatch(e.uk, /[ЫЭЁЪыэёъ]/, e.uk);
});

test('C lookup and font decoding work (tests/screen_text_test.c)', t => {
  const cc = process.env.CC || 'cc';
  const out = path.join(require('os').tmpdir(), 'fm1_screen_text_test' + (process.platform === 'win32' ? '.exe' : ''));
  try {
    execFileSync(cc, ['-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-DFM1_LANG_UK=1',
      '-I', path.join(root, 'app'), path.join(root, 'tests/screen_text_test.c'), '-o', out], { stdio: 'pipe' });
  } catch (error) {
    if (error.code === 'ENOENT') return t.skip(`no C compiler (${cc})`);
    throw new Error(String(error.stderr || error));
  }
  assert.match(execFileSync(out, { encoding: 'utf8' }), /^ok \d+ phrases/);
});

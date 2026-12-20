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

// The Ukrainian screen draws small letters in 7-pixel cells (app/screen.c,
// CELL_W), so a line from x = 8 holds 32 of them; longer texts are cut at the edge.
const LINE = 32;
test('Ukrainian fits the room on the LCD', () => {
  for (const e of entries) {
    // max may be below the English length: wider letters leave less room. Whether the
    // text really fits in pixels is checked below ('no text runs into the next item').
    assert.ok(e.max >= 1, `max missing: ${e.en}`);
    assert.ok(e.max <= LINE, `max above one line of ${LINE}: ${e.en}`);
    assert.ok([...e.uk].length <= e.max, `${[...e.uk].length} > ${e.max}: ${e.uk}`);
  }
});

// Kept English texts count too: at 7-pixel cells, anything over 33 letters
// from x = 8 runs past the right edge. The name alphabet is data, not a line.
test('every text of the Ukrainian screen fits one line', () => {
  const uk = read('app/screen_uk.c');
  for (const [, body] of uk.matchAll(/"((?:[^"\\\n]|\\.)*)"/g)) {
    const n = body.replace(/\\[0-7]{3}|\\./g, 'x').length;
    if (/[A-Za-z]/.test(body) && !body.includes('ABCDEFGHIJKLMNOPQRSTUVWXYZ'))
      assert.ok(n <= LINE + 1, `${n} letters: ${body}`);
  }
});

// Draw calls of app/screen_uk.c with a constant x: text(), number() and paint_fill().
// The uk cell is 7 px wide and its last column is blank, so a 1-px overlap is harmless;
// 2 px or more cut the next letter (audit 17.12.2026, «OP1» read as «OF1»).
const UK = read('app/screen_uk.c');
const ukConstants = () => {
  const block = UK.slice(UK.indexOf('#if FM1_LANG_UK\nenum { CELL_W'), UK.indexOf('#else', UK.indexOf('enum { CELL_W')));
  const c = {};
  for (const [, k, v] of block.matchAll(/\b([A-Z_]+) = (\d+)/g)) c[k] = Number(v);
  return c;
};
const callArgs = (src, at) => {
  const out = []; let depth = 0, cur = '', str = false;
  for (let i = at; i < src.length; i++) {
    const ch = src[i];
    if (str) { cur += ch; if (ch === '\\') cur += src[++i]; else if (ch === '"') str = false; continue; }
    if (ch === '"') { str = true; cur += ch; continue; }
    if (ch === '(') { if (++depth === 1) continue; }
    else if (ch === ')') { if (--depth === 0) { out.push(cur.trim()); return out; } }
    if (ch === ',' && depth === 1) { out.push(cur.trim()); cur = ''; continue; }
    cur += ch;
  }
  return out;
};
const letterCount = body => body.replace(/\\[0-7]{1,3}|\\./g, 'x').length;
function drawCalls(src = UK, c = ukConstants()) {
  const value = e => {
    // Loop indexes i and p only repeat a group of items at a fixed pitch: check the first one.
    const t = e.replace(/\b[ip]\b/g, '0').replace(/\b[A-Z_][A-Z0-9_]*\b/g, m => (m in c ? c[m] : '@'));
    return /^[\d\s+\-*()]+$/.test(t) ? Function(`return (${t})`)() : null;
  };
  const calls = [];
  for (const m of src.matchAll(/\b(text|number|paint_fill)\(/g)) {
    const a = callArgs(src, m.index + m[1].length), x = value(a[0]);
    if (x === null) continue;
    const line = src.slice(0, m.index).split('\n').length;
    if (m[1] === 'paint_fill') {
      const y = value(a[1]), h = value(a[3]), w = value(a[2]);
      if (y !== null && h !== null && w !== null) calls.push({ line, kind: 'fill', x, y: a[1], top: y, bottom: y + h, end: x + w });
      continue;
    }
    const lits = [...a[2].matchAll(/"((?:[^"\\\n]|\\.)*)"/g)].map(l => letterCount(l[1]));
    const n = m[1] === 'number' ? Number(a[3]) : lits.length ? Math.max(...lits) : null;
    const scale = Number(m[1] === 'number' ? a[4] : a[3]);
    const w = scale === 1 ? c.CELL_W : 6 * scale, h = scale === 1 ? c.CELL_H : 7 * scale;
    const top = value(a[1]);
    calls.push({ line, kind: m[1], x, y: a[1], top, bottom: top === null ? null : top + h, n, end: n === null ? null : x + n * w, what: a[2].slice(0, 30) });
  }
  return calls;
}
// Pairs that are never drawn together: the alternative branches of one if/else.
const ALTERNATIVES = [/^"\\206AMIH/, /^effects_page == 2/, /^status->state == FM1_BLE_SCAN/];
function overlaps(calls) {
  const found = [];
  for (const a of calls) {
    if (a.kind === 'fill' || a.end === null || ALTERNATIVES.some(r => r.test(a.what))) continue;
    for (const b of calls) {
      if (b === a || b.x <= a.x || Math.abs(b.line - a.line) > 8) continue;
      const sameRow = b.kind === 'fill' ? a.top !== null && b.line > a.line && a.top < b.bottom && b.top < a.bottom : b.y === a.y;
      if (sameRow && a.end - b.x > 1) found.push(`line ${a.line}: ${a.what} ends at ${a.end}, line ${b.line} starts at ${b.x}`);
    }
  }
  return found;
}

test('no text of the Ukrainian screen runs into the next item', () => {
  assert.deepEqual(overlaps(drawCalls()), []);
});

test('fixture: the overlap check catches a 2-px overlap and a box drawn over text', () => {
  const c = { CELL_W: 7, CELL_H: 8 };
  assert.deepEqual(overlaps(drawCalls('text(13, 56, "OP", 1, A, B);\nnumber(26, 56, i, 1, 1, A, B);\n', c)), []);
  assert.equal(overlaps(drawCalls('text(13, 56, "OP", 1, A, B);\nnumber(25, 56, i, 1, 1, A, B);\n', c)).length, 1);
  assert.equal(overlaps(drawCalls('text(149, 7, "ABCDEF", 1, A, B);\npaint_fill(181, 7, 51, 16, C);\n', c)).length, 1);
});

// Names whose x or text is not a constant: the room is checked by hand here.
test('track names and the project name fit before the next item', () => {
  const c = ukConstants();
  // HOME track row: name and role at x = 29, step cells from x = 80.
  const row = UK.slice(UK.indexOf('chip_names[] = {'), UK.indexOf('unsigned x = 80 + i * 8;'));
  const names = [...row.matchAll(/"((?:[^"\\\n]|\\.)*)"/g)].map(l => l[1]);
  names.push(UK.match(/#define PSG_NOISE "([^"]*)"/)[1]);
  for (const name of names) assert.ok(29 + letterCount(name) * c.CELL_W - 80 <= 1, `track row: ${name}`);
  // HOME title: a 12-letter project name at x = 8, one letter of space, the version
  // (our own number, УКР-1, in uk; Noel 20.12.2026), space again, then PAGE/STEP.
  assert.match(UK, /text\(HOME_RELEASE_X, 35, HOME_RELEASE, 1, DIM, BACK\);/);
  const own = UK.match(/#define HOME_RELEASE "([^"]*)" FM1_UK_BUILD\n/);
  assert.ok(own, 'HOME title no longer shows the number of the Ukrainian firmware');
  const build = read('app/version.h').match(/^#define FM1_UK_BUILD "([1-9]\d*)"$/m)[1];
  const version = { length: letterCount(own[1]) + build.length };
  const page = Number(UK.match(/text\((\d+) \+ 2 \* \(CELL_W - 6\), 35, step_follow \? /)[1]) + 2 * (c.CELL_W - 6);
  assert.ok(8 + 13 * c.CELL_W <= c.HOME_RELEASE_X, `project name runs into the version at ${c.HOME_RELEASE_X}`);
  assert.ok(c.HOME_RELEASE_X + (version.length + 1) * c.CELL_W <= page, `version runs into PAGE at ${page}`);
  // FX page: a delay of up to 4 digits (2040 ms) at x = 164, then "MS" and "%".
  for (const m of UK.matchAll(/text\(190 \+ 4 \* \(CELL_W - 6\), 91 \+ i \* 22, "(MS|%)"/g)) assert.ok(m, m[1]);
  assert.equal([...UK.matchAll(/text\(190 \+ 4 \* \(CELL_W - 6\), 91 \+ i \* 22,/g)].length, 2, 'FX units moved');
  assert.ok(164 + 4 * c.CELL_W - (190 + 4 * (c.CELL_W - 6)) <= 1, 'FX value runs into MS');
});

// text() refuses a line that would end below the screen; the uk letter is 8 rows high.
test('the bottom-edge guard of text() uses the real letter height', () => {
  assert.match(UK, /\(scale == 1 \? \(unsigned\)CELL_H : 7U \* scale\) > FM1_SCREEN_HEIGHT - y\) return;/);
});

// A text copied with strcpy/strcat must fit the char buffer it is copied into.
test('texts copied into a char buffer fit the buffer', () => {
  for (const m of UK.matchAll(/\b(strcpy|strcat)\((\w+)(?: \+ \w+)?, /g)) {
    const a = callArgs(UK, m.index + m[1].length);
    const before = UK.slice(0, m.index);
    const decl = [...before.matchAll(new RegExp(`char ${m[2]}\\[(\\d+)\\]`, 'g'))].pop();
    if (!decl) continue;
    for (const [, body] of a[1].matchAll(/"((?:[^"\\\n]|\\.)*)"/g))
      assert.ok(letterCount(body) < Number(decl[1]), `${m[1]}(${m[2]}[${decl[1]}], "${body}")`);
  }
});

test('the Ukrainian screen draws small letters a little larger, the English one does not', () => {
  const uk = screen.slice(screen.indexOf('#if FM1_LANG_UK\nenum { CELL_W'), screen.indexOf('#endif', screen.indexOf('enum { CELL_W')));
  assert.match(uk, /CELL_W = 7, CELL_H = 8, LINE_W = 232/);
  assert.match(uk, /#else\nenum \{ CELL_W = 6, CELL_H = 7, LINE_W = 224 \};/);
  // No clear next to small text keeps the old 7-pixel height.
  assert.doesNotMatch(screen, /paint_fill\([^;]*, 7, BACK\)/);
});

test('every character can be drawn by the LCD font', () => {
  assert.equal(order.length, 21);
  for (const e of entries) for (const ch of e.uk) assert.ok(drawable.has(ch), `cannot draw "${ch}" in: ${e.uk}`);
});

test('numbers, spaces at the ends and panel names are kept', () => {
  for (const e of entries) {
    // Knob names K1-K4 are panel names, not numbers of the text.
    const digits = s => s.replace(/\bK[1-4]\b/g, '').match(/\d+/g) || [];
    assert.deepEqual(digits(e.uk), digits(e.en), e.en);
    assert.equal(e.uk.match(/^\s*/)[0], e.en.match(/^\s*/)[0], e.en);
    // A trailing space only pads to the room; a text that fills the room may drop it.
    if ([...e.uk].length < e.max) assert.equal(e.uk.match(/\s*$/)[0], e.en.match(/\s*$/)[0], e.en);
    // `plain` lists words used in their ordinary sense here, not as a panel name.
    for (const name of PANEL)
      if (words(e.en).has(name) && !(e.plain || []).includes(name))
        assert.ok(words(e.uk).has(name) || (name === 'ALGO' && words(e.uk).has('ALGORITHM')), `${name} lost in: ${e.uk}`);
  }
});

// tone_parameter() finds the 808 envelope knobs by the engine's English names,
// so translating these literals would leave the ENV page of DRUM 808 blank.
test('the 808 ENV lookup names stay English in the Ukrainian screen', () => {
  for (const name of ['Decay', 'Attack', 'Tone', 'Tune'])
    assert.ok(!entries.some(e => e.en === name), `${name} must not be translated`);
  assert.match(read('app/screen_uk.c'), /"Decay" : col == 1 \? "Attack" : col == 2 \? "Tone" : "Tune"/);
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

// Failure paths of the generator, on small inline fixtures instead of the real files.
const { encode } = require('../tools/gen-screen-uk.js');
const HEADER = 'static const uint8_t uk_glyphs[][5] = {\n    {0, 0, 0, 0, 0}, /* Б */\n    {0, 0, 0, 0, 0}, /* Г */\n};\n';
const SCREEN = '/* screen */\n#if !FM1_LANG_UK\nstatic const char *a = "SAVE";\nstatic const char *b = "NOTES";\n#endif\n';
const tiny = glyphOrder(HEADER);

test('fixture: the glyph table is read in order and a good entry renders', () => {
  assert.equal(tiny, 'БГ');
  assert.equal(encode('БАГ', tiny), '"\\200A\\201"');
  const out = render([{ en: 'SAVE', uk: 'БАГ', max: 4 }], SCREEN, tiny);
  assert.match(out, /#if FM1_LANG_UK\n/);
  assert.match(out, /a = "\\200A\\201";/);
});

test('a letter the font cannot draw is refused, naming the letter', () => {
  assert.throws(() => encode('ДІМ', tiny), /cannot encode "Д" in: ДІМ/);
  assert.throws(() => render([{ en: 'SAVE', uk: 'ЖАБ', max: 4 }], SCREEN, tiny), /cannot encode "Ж"/);
});

test('an English text that is no longer in screen.c is refused', () => {
  assert.throws(() => render([{ en: 'STORE', uk: 'БАГ', max: 5 }], SCREEN, tiny), /not in app\/screen\.c: STORE/);
  // Part of a literal is not the literal.
  assert.throws(() => render([{ en: 'NOTE', uk: 'БАГ', max: 4 }], SCREEN, tiny), /not in app\/screen\.c: NOTE/);
});

test('the guard line must be there exactly once', () => {
  const entry = [{ en: 'SAVE', uk: 'БАГ', max: 4 }];
  assert.throws(() => render(entry, SCREEN.replace('#if !FM1_LANG_UK\n', '#if 1\n'), tiny), /guard line not found once/);
  assert.throws(() => render(entry, SCREEN + '#if !FM1_LANG_UK\n#endif\n', tiny), /guard line not found once/);
});

test('a Ukrainian text longer than max is refused', () => {
  assert.throws(() => render([{ en: 'SAVE', uk: 'БАГБАГ', max: 4 }], SCREEN, tiny), /6 > 4: БАГБАГ/);
  assert.throws(() => render([{ en: 'SAVE', uk: 'БАГ' }], SCREEN, tiny), /3 > undefined: БАГ/);
});

// Hard rule: one byte per letter, never UTF-8. A UTF-8 Cyrillic letter is 2 bytes
// (card «UTF-8: будова байтів», 05 Petzold Code, p. 224–227), so a raw UTF-8 string would
// overflow the LCD byte buffers and the 153 free bytes of flash.
const literals = src => [...src.matchAll(/"((?:[^"\\\n]|\\.)*)"/g)].map(m => m[1]);
// Bytes a C string literal body puts in the binary (without the closing NUL).
const cBytes = body => {
  let n = 0;
  for (let i = 0; i < body.length; ) {
    if (body[i] !== '\\') { n += Buffer.byteLength(body[i]); i += 1; continue; }
    const rest = body.slice(i + 1);
    const esc = rest.match(/^[0-7]{1,3}/) || rest.match(/^x[0-9a-fA-F]+/) || [rest[0]];
    n += 1; i += 1 + esc[0].length;
  }
  return n;
};
const utf8Literals = src => literals(src).filter(body => /[^\x00-\x7f]/.test(body));

test('no string literal in app/screen_uk.c holds raw UTF-8 (multi-byte) letters', () => {
  assert.deepEqual(utf8Literals(read('app/screen_uk.c')), []);
});

test('each Ukrainian text is exactly one byte per letter', () => {
  for (const e of entries) {
    const literal = encode(e.uk, order);
    assert.equal(cBytes(literal.slice(1, -1)), [...e.uk].length, `${e.uk} -> ${literal}`);
  }
});

test('fixture: the one-byte checks catch raw UTF-8 and count escapes as one byte', () => {
  assert.deepEqual(utf8Literals('a = "\\200A\\201"; b = "БАГ"; /* Ж */'), ['БАГ']);
  assert.equal(cBytes('\\200A\\201'), 3);
  assert.equal(cBytes('БАГ'), 6);
  assert.equal(cBytes('\\"\\\\x\\x41'), 4);
});

// Hints: the control bright, what it does dim (Noel, 20.12.2026).
const { encodeHint } = require('../tools/gen-screen-uk.js');
test('controls of a hint are marked with lower-case bytes, one byte per letter', () => {
  assert.equal(encodeHint('SAVE БАГ', ['SAVE'], tiny), '"save \\200A\\201"');
  assert.equal(encodeHint('+SAVE КАБ', ['SAVE', 'КАБ'], tiny), '"+save ka\\200"');
  assert.throws(() => encodeHint('SAVE БАГ', ['HOME'], tiny), /control "HOME" is not in/);
  assert.throws(() => encodeHint('БАГ SAVE', ['БАГ'], tiny), /starts with an own glyph/);
  for (const e of entries.filter(e => e.keys))
    assert.equal(cBytes(encodeHint(e.uk, e.keys, order).slice(1, -1)), [...e.uk].length, e.uk);
});

test('every marked hint is drawn in a hint color, never in a plain one', () => {
  // Marked bytes in a call with another color would show no difference.
  for (const e of entries.filter(e => e.keys)) {
    const at = UK.indexOf(encodeHint(e.uk, e.keys, order));
    assert.ok(at > 0, e.uk);
    const end = UK.indexOf(';', at), statement = UK.slice(UK.lastIndexOf(';', at), end);
    assert.ok(/HINT/.test(statement) || /const char \*hint = /.test(statement), `no hint color: ${e.uk}`);
  }
  assert.match(UK, /text\(6, 231, hint, 1, HINT, BACK\);/);
});

test('text() draws the control bright and the rest dim, in every paint band', t => {
  const cc = process.env.CC || 'cc', dir = fs.mkdtempSync(path.join(os.tmpdir(), 'fm1_hint_'));
  const from = UK.indexOf('#include <string.h>'), end = UK.indexOf('\n}\n', UK.indexOf('static void text(')) + 3;
  const source = `#include <stdio.h>\n#include "instrument.h"\n${UK.slice(from, end)}
int main(void) {
  static const char hint[] = ${encodeHint('КЛАВ ГРА  +SAVE ЩЕ', ['КЛАВ', 'SAVE'], order)};
  static const char want[] = "1111 000  01111 00";
  int bad = 0;
  for (unsigned left = 0; left < 2; ++left) { /* the second pass starts at an own glyph, whose color comes from a skipped letter */
    paint_rendering = 1; paint_top = 0; paint_x = left * CELL_W; paint_end = 240;
    memset(paint_pixels, 0, sizeof paint_pixels);
    text(0, 0, hint, 1, HINT, BACK);
    for (unsigned i = left; want[i]; ++i) {
      unsigned bright = 0, dim = 0, stride = paint_end - paint_x;
      for (unsigned y = 0; y < CELL_H; ++y) for (unsigned x = i * CELL_W; x < (i + 1) * CELL_W; ++x) {
        uint16_t p = paint_pixels[y * stride + x - paint_x];
        bright += p == TEXT; dim += p == HINT;
      }
      if ((want[i] == '1' && (!bright || dim)) || (want[i] == '0' && (!dim || bright)) || (want[i] == ' ' && (dim || bright))) { printf("letter %u pass %u\\n", i, left); ++bad; }
    }
  }
  if (!bad) puts("ok hint colors");
  return bad != 0;
}
`;
  const file = path.join(dir, 'hint.c'), out = path.join(dir, 'hint.exe');
  fs.writeFileSync(file, source);
  try {
    execFileSync(cc, ['-std=c11', '-O1', '-w', '-DFM1_HOST_TEST', '-DFM1_OPEN_WEB', '-DFM1_LANG_UK=1', '-D_CRT_SECURE_NO_WARNINGS',
      ...['web/engine', 'web/synth', 'third_party/synth', 'sdk/include', 'app/synth', 'app'].flatMap(d => ['-I', path.join(root, d)]),
      file, '-o', out], { stdio: 'pipe' });
  } catch (error) {
    if (error.code === 'ENOENT') return t.skip(`no C compiler (${cc})`);
    throw new Error(String(error.stderr || error));
  }
  assert.match(execFileSync(out, { encoding: 'utf8' }), /^ok hint colors/);
});

// Short shared draw entries of the Ukrainian build (Noel, 20.12.2026): same pixels, less flash.
test('the short draw entries paint exactly what the full functions paint', t => {
  const cc = process.env.CC || 'cc', dir = fs.mkdtempSync(path.join(os.tmpdir(), 'fm1_draw_'));
  const from = UK.indexOf('#include <string.h>');
  const numberMacro = UK.indexOf('#define number('), end = UK.indexOf('#endif', numberMacro) + 7;
  assert.ok(numberMacro > 0, 'number macro missing');
  const source = `#include <stdio.h>\n#include "instrument.h"\n${UK.slice(from, end)}
static uint16_t first[sizeof paint_pixels / sizeof paint_pixels[0]];
static int failures;
static void start(void) {
  paint_rendering = 1; paint_top = 0; paint_x = 0; paint_end = 240;
  for (unsigned i = 0; i < sizeof first / sizeof first[0]; ++i) paint_pixels[i] = 0x1234;
}
#define SAME(name, by_macro, full) do { \\
    start(); by_macro; memcpy(first, paint_pixels, sizeof first); start(); \\
    if (!memcmp(first, paint_pixels, sizeof first)) { puts(name " painted nothing"); ++failures; } \\
    full; if (memcmp(first, paint_pixels, sizeof first)) { puts(name " differs"); ++failures; } \\
  } while (0)
int main(void) {
  volatile uint16_t other = PANEL, back = BACK; volatile unsigned two = 2, one = 1;
  SAME("small text", text(13, 1, "save 7", 1, HINT, BACK), (text)(13, 1, "save 7", one, HINT, back));
  SAME("large text", text(13, 1, "A7", 2, TEXT, BACK), (text)(13, 1, "A7", two, TEXT, back));
  SAME("text on a panel", text(13, 1, "A7", 1, TEXT, PANEL), (text)(13, 1, "A7", one, TEXT, other));
  SAME("small number", number(9, 2, 42, 3, 1, GREEN, BACK), (number)(9, 2, 42, 3, one, GREEN, back));
  SAME("large number", number(9, 2, 42, 3, 2, GREEN, BACK), (number)(9, 2, 42, 3, two, GREEN, back));
  SAME("clear", paint_fill(5, 1, 31, 4, BACK), (paint_fill)(5, 1, 31, 4, back));
  SAME("fill", paint_fill(5, 1, 31, 4, PANEL), (paint_fill)(5, 1, 31, 4, other));
  if (!failures) puts("ok draw entries");
  return failures != 0;
}
`;
  const file = path.join(dir, 'draw.c'), out = path.join(dir, 'draw.exe');
  fs.writeFileSync(file, source);
  try {
    execFileSync(cc, ['-std=c11', '-O1', '-w', '-DFM1_HOST_TEST', '-DFM1_OPEN_WEB', '-DFM1_LANG_UK=1', '-D_CRT_SECURE_NO_WARNINGS',
      ...['web/engine', 'web/synth', 'third_party/synth', 'sdk/include', 'app/synth', 'app'].flatMap(d => ['-I', path.join(root, d)]),
      file, '-o', out], { stdio: 'pipe' });
  } catch (error) {
    if (error.code === 'ENOENT') return t.skip(`no C compiler (${cc})`);
    throw new Error(String(error.stderr || error));
  }
  assert.match(execFileSync(out, { encoding: 'utf8' }), /^ok draw entries/);
});

// An unnamed project reads «БЕЗ НАЗВИ»; a name somebody gave stays as it is (Noel, 20.12.2026).
test('only the untouched default project name is translated', t => {
  const cc = process.env.CC || 'cc', dir = fs.mkdtempSync(path.join(os.tmpdir(), 'fm1_name_'));
  const from = UK.indexOf('static const char *shown_name('), end = UK.indexOf('\n}\n', from) + 3;
  assert.ok(from > 0, 'shown_name missing');
  const file = path.join(dir, 'name.c'), out = path.join(dir, 'name.exe');
  fs.writeFileSync(file, `#include <stdio.h>\n#include <string.h>\n${UK.slice(from, end)}
int main(void) {
  const char *const own[] = {"SNTITLED    ", "UNTITLED 2  ", "TEST FLASH C", "            "};
  for (unsigned i = 0; i < 4; ++i) if (shown_name(own[i]) != own[i]) return 1;
  for (const char *s = shown_name("UNTITLED    "); *s; ++s) printf("%02x", (unsigned char)*s);
  return 0;
}
`);
  try {
    execFileSync(cc, ['-std=c11', '-w', file, '-o', out], { stdio: 'pipe' });
  } catch (error) {
    if (error.code === 'ENOENT') return t.skip(`no C compiler (${cc})`);
    throw new Error(String(error.stderr || error));
  }
  const shown = Buffer.from(execFileSync(out, { encoding: 'utf8' }), 'hex').toString('latin1');
  assert.notEqual(shown, 'UNTITLED');
  assert.equal(shown.length, 'БЕЗ НАЗВИ'.length);
  for (const call of ['shown_name(project_name), 1', 'shown_name(project_stored), 1', 'shown_name(project_stored), 2'])
    assert.ok(UK.includes(call), `${call} is not drawn through shown_name`);
});

// ЧЕКАЮ is one letter longer than WAIT: the next word must wipe all of it (Noel, 20.12.2026).
test('the clock word in the header fits the area that is cleared for it', () => {
  const clear = UK.match(/paint_fill\(45, 15, 32 \+ 3 \* \(CELL_W - 6\), CELL_H, BACK\)/);
  assert.ok(clear, 'clear area of the clock word not found');
  const cell = Number(UK.match(/enum \{ CELL_W = (\d+), CELL_H = \d+, LINE_W = 232 \}/)[1]);
  const entries = JSON.parse(fs.readFileSync(path.join(root, 'tools/screen_uk.json'), 'utf8'));
  for (const en of ['WAIT', 'LOST']) {
    const { uk } = entries.find(e => e.en === en);
    assert.ok([...uk].length * cell <= 32 + 3 * (cell - 6), `${uk} is wider than the cleared area`);
  }
});

// Names of the prebuilt engines, as their open sources spell them (Noel, 20.12.2026).
test('every engine knob name has a Ukrainian label that fits under the knob', t => {
  const cc = process.env.CC || 'cc', dir = fs.mkdtempSync(path.join(os.tmpdir(), 'fm1_knob_'));
  const sources = ['third_party/synth/bass303.c', 'third_party/synth/drum808.c', 'third_party/synth/pluck.c', 'web/synth/psg.c', 'web/synth/sampledrum.c']
    .map(read).join('\n');
  const melodic = ['third_party/synth/bass303.c', 'third_party/synth/pluck.c', 'web/synth/psg.c'].map(read).join('\n');
  const names = [...new Set([...sources.matchAll(/(?:\{|\bP\()"([A-Za-z ]+)",\s*\d/g)].map(m => m[1]))];
  for (const name of ['Cutoff', 'Variation', 'Vel LPF', 'Snappy', 'DECAY', 'Decay', 'NOISE', 'Pan', 'Choke'])
    assert.ok(names.includes(name), `${name} not found in the engine sources`);
  const from = UK.indexOf('static const char *shown_parameter('), end = UK.indexOf('\n}\n', from) + 3;
  assert.ok(from > 0, 'shown_parameter missing');
  const file = path.join(dir, 'knob.c'), out = path.join(dir, 'knob.exe');
  fs.writeFileSync(file, `#include <stdio.h>\n${UK.slice(from, end)}
int main(void) {
  static const char *const names[] = {${names.map(n => JSON.stringify(n)).join(', ')}, "Xyz", "Dec", ""};
  for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
    const char *s = shown_parameter(names[i]);
    printf("%d ", s != names[i]);
    for (; *s; ++s) printf("%02x", (unsigned char)*s);
    puts("");
  }
  return 0;
}
`);
  try {
    execFileSync(cc, ['-std=c11', '-w', file, '-o', out], { stdio: 'pipe' });
  } catch (error) {
    if (error.code === 'ENOENT') return t.skip(`no C compiler (${cc})`);
    throw new Error(String(error.stderr || error));
  }
  const lines = execFileSync(out, { encoding: 'utf8' }).split(/\r?\n/);
  names.forEach((name, i) => {
    const [translated, hex] = lines[i].split(' ');
    assert.equal(translated, '1', `${name} stays English`);
    // The 303, PSG and Pluck pages also print the name at x = 8 and its value at x = 56.
    const room = melodic.includes(`"${name}"`) ? 6 : 7;
    assert.ok(hex.length >= 4 && hex.length <= 2 * room, `${name}: ${hex.length / 2} letters`);
  });
  for (let i = names.length; i < names.length + 3; ++i) assert.ok(lines[i].startsWith('0 '), 'an unknown name was changed');
});

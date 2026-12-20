// Time to repaint the whole LCD, measured on the real band code with a
// modelled SPI transfer and 10 ms control pass (tests/screen_paint_test.c).
// Run: node --test tests/screen-paint.test.js
'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const path = require('path');
const { needsCompiler, include, program } = require('./host-c.js');

const root = path.join(__dirname, '..');

function between(source, from, to) {
  const a = source.indexOf(from), b = source.indexOf(to, a);
  assert.ok(a >= 0 && b > a, `not found in the screen source: ${a < 0 ? from : to}`);
  return source.slice(a, b);
}

function build(file, uk, change = s => s) {
  const source = change(fs.readFileSync(path.join(root, file), 'utf8').replace(/\r\n/g, '\n'));
  const code = between(source, '/* What differs', 'enum {\n    BACK') +
    between(source, '/* Compose the final pixels', '#if FM1_LANG_UK\n/* Most calls draw small') +
    between(source, 'static void paint_flush(void)', 'static int release_keys_except');
  const run = program(path.join(root, 'tests/screen_paint_test.c'),
    ['-O1', ...(uk ? ['-DFM1_LANG_UK=1'] : []), ...include(['sdk/include'])], { 'paint_under_test.inc': code });
  return (khz, drawUs) => {
    return Object.fromEntries([...run(khz, drawUs).matchAll(/(\w+)=([\d.]+)/g)].map(m => [m[1], Number(m[2])]));
  };
}

// 12 MHz is the LCD clock at 360 MHz, 10.67 MHz at the 320 MHz of the V16 boot
// area. Drawing time on the device is not measured: try a wide range.
const cases = [12000, 10667].flatMap(khz => [200, 1000, 2000, 3000].map(us => [khz, us]));

test('the Ukrainian screen repaints in 10 passes, about 100 ms', needsCompiler, () => {
  const run = build('app/screen_uk.c', true), factory = build('app/screen.c', false);
  for (const [khz, us] of cases) {
    const r = run(khz, us), old = factory(khz, us), seen = `${khz} kHz, ${us} us: ${JSON.stringify({ r, old })}`;
    if (process.env.PAINT_TABLE) console.log(seen);
    assert.equal(r.rows, 24);
    // 240 x 24 pixels of 16 bits. Ten passes are possible only while drawing
    // and sending a band fit one 10.04 ms pass. Beyond that the gain shrinks,
    // but a repaint is never slower than the factory one.
    if (us / 1000 + 92160 / khz < 10.04) {
      assert.equal(r.passes, 10, seen);
      assert.ok(r.ms < 0.7 * old.ms, seen);
    }
    assert.ok(r.ms < old.ms, seen);
    assert.ok(r.longest_pass_ms <= 3.1 + us / 1000, `the control task is held too long: ${seen}`);
  }
});

test('the English screen keeps the factory 15 passes, about 150 ms', needsCompiler, () => {
  const r = build('app/screen.c', false)(12000, 1000);
  assert.equal(r.rows, 16);
  assert.equal(r.passes, 15);
  assert.ok(r.ms > 140, JSON.stringify(r));
});

test('without the short wait a late band loses a whole pass', needsCompiler, () => {
  const run = build('app/screen_uk.c', true, s => {
    const cut = s.replace('!visited && fm1_millis() - started < 3U', '0');
    assert.notEqual(cut, s);
    return cut;
  });
  assert.ok(run(10667, 2000).passes > 10);
});

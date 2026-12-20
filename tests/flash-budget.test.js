// Checks tools/flash-budget.js on a snippet of the real uk link map from CI
// (run 49412916504) and on a copy of the limit lines of sdk/Package.cs, so a
// future SDK update changes the budget numbers in CI, not these tests.
// Run: node --test tests/flash-budget.test.js
'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { spawnSync } = require('child_process');
const { parseSections, imageBytes, parseLimit, budget } = require('../tools/flash-budget.js');

const root = path.join(__dirname, '..');
const mapPath = path.join(__dirname, 'fixtures/sdk-uk.map.txt');
const map = fs.readFileSync(mapPath, 'utf8');
const packagePath = path.join(__dirname, 'fixtures/Package-limit.cs.txt');
const packageCs = fs.readFileSync(packagePath, 'utf8');

test('reads output sections, including a wrapped long name', () => {
  const s = parseSections(map);
  assert.equal(s['.text'], 0x5b020);
  assert.equal(s['.data'], 0);
  assert.equal(s['.ram0_data'], 0x13c48);
  assert.equal(s['.cache_ram_data'], 0x20);
});

test('CRLF map (as the Windows linker writes it) gives the same sections', () => {
  assert.deepEqual(parseSections(map.replace(/\n/g, '\r\n')), parseSections(map));
});

test('uk image size matches the CI build: 453 768 bytes', () => {
  assert.equal(imageBytes(parseSections(map)), 453768);
});

test('a missing image section is an error, not zero', () => {
  const s = parseSections(map);
  delete s['.cache_ram_data'];
  assert.throws(() => imageBytes(s), /\.cache_ram_data/);
});

test('limit from the Package.cs formula: 453 921 bytes', () => {
  assert.equal(parseLimit(packageCs), 453921);
});

test('the real sdk/Package.cs still has a readable limit', () => {
  const limit = parseLimit(fs.readFileSync(path.join(root, 'sdk/Package.cs'), 'utf8'));
  assert.ok(Number.isInteger(limit) && limit > 0);
});

test('a changed limit formula in Package.cs is an error', () => {
  const changed = packageCs.replace('-383-64', '-383-128');
  assert.throws(() => parseLimit(changed), /no longer checks/);
});

test('a changed constant changes the limit', () => {
  assert.equal(parseLimit(packageCs.replace('MinimumVm = 32768', 'MinimumVm = 36864')), 453921 - 4096);
});

test('budget: free bytes and threshold', () => {
  assert.deepEqual(budget(453768, 453921, 64), { used: 453768, limit: 453921, free: 153, minFree: 64, ok: true });
  assert.equal(budget(453768, 453921, 154).ok, false);
  assert.equal(budget(453921, 453921, 0).ok, true);
});

function run(extra) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'flash-budget-'));
  const summary = path.join(dir, 'summary.md');
  const r = spawnSync(process.execPath,
    [path.join(root, 'tools/flash-budget.js'), mapPath, packagePath, '--lang', 'uk', ...extra],
    { encoding: 'utf8', env: { ...process.env, GITHUB_STEP_SUMMARY: summary } });
  return { ...r, summary: fs.existsSync(summary) ? fs.readFileSync(summary, 'utf8') : '', dir };
}

test('command line: writes the job summary and passes with 153 free', () => {
  const r = run([]);
  assert.equal(r.status, 0, r.stderr);
  assert.match(r.summary, /Flash budget \(uk\)/);
  assert.match(r.summary, /\| 453 768 \| 453 921 \| 153 \| 64 \| ok \|/);
});

test('command line: fails when free bytes drop below the minimum', () => {
  const r = run(['--min-free', '200']);
  assert.equal(r.status, 1);
  assert.match(r.stderr, /153 bytes free, minimum 200/);
  assert.match(r.summary, /too full/);
});

test('command line: fails when firmware-report.json disagrees with the map', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'flash-budget-'));
  const report = path.join(dir, 'firmware-report.json');
  fs.writeFileSync(report, JSON.stringify({ passed: true, app_image_bytes: 453736 }));
  const r = run(['--report', report]);
  assert.equal(r.status, 1);
  assert.match(r.stderr, /453768 bytes, firmware-report.json 453736/);
});

test('command line: an empty, negative or missing --min-free is refused, not taken as 0', () => {
  for (const extra of [['--min-free', ''], ['--min-free', '-5'], ['--min-free', '6x'], ['--min-free']]) {
    const r = run(extra);
    assert.equal(r.status, 1, extra.join(' '));
    assert.match(r.stderr, /Usage/, extra.join(' '));
  }
});

test('command line: a missing map file fails', () => {
  const r = spawnSync(process.execPath,
    [path.join(root, 'tools/flash-budget.js'), path.join(os.tmpdir(), 'no-such.map'), packagePath],
    { encoding: 'utf8' });
  assert.equal(r.status, 1);
});

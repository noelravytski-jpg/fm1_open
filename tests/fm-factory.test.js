// The factory DX7 bank must decode to the same 16 384 bytes in both builds: the
// Ukrainian one stores it denser to free flash, the sounds stay as M-VAVE made them.
// Run: node --test tests/fm-factory.test.js
'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const crypto = require('crypto');
const { execFileSync } = require('child_process');

const root = path.join(__dirname, '..');
const cc = process.env.CC || 'cc';
let haveCompiler = true;
try { execFileSync(cc, ['--version'], { stdio: 'pipe' }); } catch { haveCompiler = false; }
const options = { skip: haveCompiler ? false : `no C compiler (${cc})` };
// SHA-256 of the bank inside M-VAVE's own V15 package; also in tools/Generate-Factory-DX7.mjs.
const V15_BANK = 'ecad0b8620f9d784d46c8da1e3c5de02c40214649ed8dec218026431046aad25';

function decode(uk) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'fm1-bank-'));
  const exe = path.join(dir, 'bank' + (process.platform === 'win32' ? '.exe' : ''));
  const out = path.join(dir, 'bank.bin');
  execFileSync(cc, ['-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-D_CRT_SECURE_NO_WARNINGS', '-DFM1_HOST_TEST',
    ...(process.platform === 'win32' ? [] : ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']),
    ...(uk ? ['-DFM1_LANG_UK=1'] : []), '-I', path.join(root, 'app/synth'), '-I', path.join(root, 'sdk/include'),
    path.join(root, 'tests/fm_factory_test.c'), '-o', exe], { stdio: 'pipe' });
  execFileSync(exe, [out], { stdio: 'pipe' });
  return fs.readFileSync(out);
}
const sha = b => crypto.createHash('sha256').update(b).digest('hex');
const packedBytes = file => fs.readFileSync(path.join(root, file), 'utf8')
  .split('{')[1].split('}')[0].match(/\d+/g).length;

for (const uk of [false, true]) {
  test(`the ${uk ? 'Ukrainian' : 'English'} build decodes the original V15 bank`, options, () => {
    const bank = decode(uk);
    assert.equal(bank.length, 16384);
    assert.equal(sha(bank), V15_BANK);
  });
}

test('both encoded banks are what the generator writes', () => {
  execFileSync(process.execPath, [path.join(root, 'tools/Generate-Factory-DX7.mjs'), '--check'], { stdio: 'pipe' });
});

test('the Ukrainian bank is at least 3 000 bytes smaller', () => {
  assert.ok(packedBytes('app/fm_factory.inc') - packedBytes('app/fm_factory_uk.inc') >= 3000);
});

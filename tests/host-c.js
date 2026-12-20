// Runs C code of the firmware on the computer. The compiler is $CC, or cc.
'use strict';
const fs = require('fs');
const os = require('os');
const path = require('path');
const { execFileSync, spawnSync } = require('child_process');

const root = path.join(__dirname, '..');
const cc = process.env.CC || 'cc';
// Pass as the options of a test that needs the compiler.
const needsCompiler = { skip: spawnSync(cc, ['--version']).error ? `no C compiler (${cc})` : false };

const include = dirs => dirs.flatMap(dir => ['-I', path.join(root, dir)]);
const APP_FLAGS = ['-DFM1_HOST_TEST', '-DFM1_OPEN_WEB', '-DFM1_LANG_UK=1',
  ...include(['web/engine', 'web/synth', 'third_party/synth', 'sdk/include', 'app/synth', 'app'])];

function compile(args) {
  const { status, error, stderr } = spawnSync(cc, ['-std=c11', '-D_CRT_SECURE_NO_WARNINGS', ...args], { encoding: 'utf8' });
  if (error || status) throw new Error(stderr || String(error || status));
}

// files: { name: text } written to a new folder, which is also searched for includes.
// Returns run(...args), which gives what the program printed.
function program(main, flags = [], files = {}) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'fm1-'));
  process.on('exit', () => fs.rmSync(dir, { recursive: true, force: true }));
  for (const [name, text] of Object.entries(files)) fs.writeFileSync(path.join(dir, name), text);
  const exe = path.join(dir, process.platform === 'win32' ? 'test.exe' : 'test');
  compile([...flags, '-I', dir, path.resolve(dir, main), '-o', exe]);
  return (...args) => execFileSync(exe, args.map(String), { encoding: 'utf8' });
}

const runSource = (source, flags = []) => program('test.c', ['-O1', '-w', ...flags], { 'test.c': source })();

module.exports = { needsCompiler, include, APP_FLAGS, compile, program, runSource };

// Checks the build settings that decide which firmware comes out: the screen language
// flags in sdk/Build.ps1 and tools/Build-Web.ps1, and the GitHub build steps.
// PowerShell does not run on the Mac, so these read the files; CI runs the builds.
// Run: node --test tests/build-config.test.js
'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const path = require('path');

const root = path.join(__dirname, '..');
const read = name => fs.readFileSync(path.join(root, name), 'utf8');
const oneLine = s => s.replace(/\s+/g, ' ');
const GUARD = "if ($env:FM1_LANG -and $env:FM1_LANG -cnotin @('uk','en')) { throw";

test('the firmware build compiles the Ukrainian screen only for FM1_LANG=uk and refuses other values', () => {
  const ps = oneLine(read('sdk/Build.ps1'));
  assert.ok(ps.includes(GUARD), 'FM1_LANG=UK or a typo would build the English screen without a word');
  assert.ok(ps.includes("$language = if ($env:FM1_LANG -ceq 'uk') { 'uk' } else { 'en' }"));
  assert.ok(ps.includes("if ($language -ceq 'uk') { $flags += '-DFM1_LANG_UK=1' }"));
  assert.ok(ps.indexOf(GUARD) < ps.indexOf('$language = if'), 'the check must come before the choice');
});

// screen.c and screen_uk.c are the same unit in two languages: they must get the same options.
test('screen_uk.c gets the same compiler options as screen.c', () => {
  const ps = read('sdk/Build.ps1');
  const lists = [...ps.matchAll(/if \(\$source -in @\(([^)]*)\)\)/g)].map(m => m[1]);
  const withScreen = lists.filter(l => l.includes("'app/screen.c'"));
  assert.ok(withScreen.length >= 3, 'the -fno-lto, -Oz and -fno-inline-functions lists were not found');
  for (const l of withScreen) assert.ok(l.includes("'app/screen_uk.c'"), `screen_uk.c missing in: ${l}`);
  assert.equal(lists.filter(l => l.includes("'app/screen_uk.c'")).length, withScreen.length);
  assert.match(oneLine(ps), /app\/screen\.c','app\/screen_uk\.c','app\/transfer\.c','app\/midi_router\.c'\)\) \{ \$options \+= '-fno-lto' \}/);
});

test('the simulator build uses the same language rule', () => {
  const ps = oneLine(read('tools/Build-Web.ps1'));
  assert.ok(ps.includes(GUARD));
  assert.ok(ps.includes("$inputs['lang'] = $(if ($env:FM1_LANG -ceq 'uk') { 'uk' } else { 'en' })"));
  assert.ok(ps.includes("if ($inputs['lang'] -ceq 'uk') { $options += '-DFM1_LANG_UK=1' }"));
});

const workflow = read('.github/workflows/windows-build.yml');

test('GitHub builds exactly the two languages the build scripts accept', () => {
  assert.match(workflow, /\n\s+lang: \[uk, en\]\n/);
  assert.match(workflow, /FM1_LANG: \$\{\{ matrix\.lang \}\}/);
});

// The default Windows shell checks only the last command of a run block.
test('every GitHub step runs one command, and every test file is run', () => {
  const steps = workflow.split(/\n\s+- (?=name:|uses:)/);
  for (const step of steps.filter(s => /\n\s+run: \|/.test(s) && !/shell: (pwsh|cmd)/.test(s))) {
    const body = step.split(/run: \|\n/)[1].split('\n').filter(l => l.trim() && !l.trim().startsWith('#'));
    assert.equal(body.length, 1, `several commands in one default-shell step:\n${step}`);
  }
  assert.match(workflow, /run: node tools\/gen-screen-uk\.js --check\n/);
  const run = workflow.match(/run: (node --test [^\n]*)/)[1];
  for (const file of fs.readdirSync(path.join(root, 'tests')).filter(f => f.endsWith('.test.js')))
    assert.ok(run.includes(`tests/${file}`), `${file} is not run on GitHub`);
});

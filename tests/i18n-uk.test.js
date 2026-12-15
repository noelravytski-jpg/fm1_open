// Checks the Ukrainian translation of the FM1 Workbench (sdk/I18n.js).
// Run: node --test tests/i18n-uk.test.js
'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
require('../sdk/I18n.js');

const I = globalThis.FM1I18n;
const english = [...new Set(Object.values(I.messages))];

// Tokens that must survive translation unchanged: panel labels, formats, names.
const TOKEN = /\b(?:[A-Z][A-Z0-9]+|K[1-4]|V1[3-5]|FM1|FM-1(?:_015)?|DX7|SysEx|\.syx|\.fm1s|\d+(?:[.,]\d+)?)\b/g;
const tokens = text => (text.match(TOKEN) || []).map(t => t.replace(',', '.')).sort();

test('every English message has a Ukrainian translation', () => {
  const missing = english.filter(en => !Object.hasOwn(I.uk, en));
  assert.deepEqual(missing, []);
});

test('no stale Ukrainian entries without an English source', () => {
  const known = new Set(english);
  assert.deepEqual(Object.keys(I.uk).filter(en => !known.has(en)), []);
});

test('leading and trailing spaces are kept, so glued fragments still read', () => {
  const edge = s => [s.match(/^\s*/)[0], s.match(/\s*$/)[0]];
  for (const en of english) assert.deepEqual(edge(I.uk[en]), edge(en), en);
});

// Every label and number of the English text must appear in the translation at
// least as often; a translation may repeat one ("MIDI input and MIDI output").
test('numbers, panel labels and file names are not changed or lost', () => {
  for (const en of english) {
    const left = tokens(I.uk[en]);
    for (const token of tokens(en)) {
      const at = left.indexOf(token);
      assert.notEqual(at, -1, `${token} missing in: ${I.uk[en]}`);
      left.splice(at, 1);
    }
  }
});

test('no Russian letters', () => {
  for (const en of english) assert.doesNotMatch(I.uk[en], /[ыэёъЫЭЁЪ]/, en);
  for (const f of I.patternsUk) assert.doesNotMatch(f.toString(), /[ыэёъЫЭЁЪ]/);
});

test('every number pattern has a Ukrainian formatter', () => {
  assert.equal(I.patternsUk.length, I.patterns.length);
  assert.equal(I.t('轨道 3', 'uk'), 'Доріжка 3');
  assert.equal(I.t('找到 2 / 10 章', 'uk'), 'Знайдено 2 з 10 розділів');
  assert.equal(I.t('轨道 2 · 16 步 · 下轮 32 步 · 静音', 'uk'), 'Доріжка 2 · 16 кроків · наступний цикл: 32 кроки · без звуку');
  assert.equal(I.t('设备操作失败：7', 'uk'), 'Операція на пристрої не вдалася: 7');
});

// Boundaries of the Ukrainian plural rule (card «Аналіз граничних значень», 06 Brookshear, p. 421).
test('a counted noun takes the Ukrainian form for its number', () => {
  const forms = { 0: 'розділів', 1: 'розділ', 2: 'розділи', 4: 'розділи', 5: 'розділів',
    11: 'розділів', 14: 'розділів', 21: 'розділ', 22: 'розділи' };
  for (const [n, word] of Object.entries(forms)) assert.equal(I.t(`共 ${n} 章`, 'uk'), `${n} ${word}`);
  assert.equal(I.t('轨道 1 · 1 步 · 下轮 22 步', 'uk'), 'Доріжка 1 · 1 крок · наступний цикл: 22 кроки');
  assert.equal(I.t('已校验 21 个音色，请选择音色与目标 DX7 轨道。', 'uk'), 'Перевірено 21 звук. Виберіть звук і доріжку DX7, куди його покласти.');
  assert.equal(I.t('找到 1 / 21 章', 'uk'), 'Знайдено 1 з 21 розділу');
  assert.equal(I.t('找到 0 / 14 章', 'uk'), 'Знайдено 0 з 14 розділів');
});

// Terms chosen by Noel, 15.12.2026: "send" is «посил», "Workbench" is Майстерня
// without quotes, and the M-VAVE build name stays Latin "Official Open".
test('glossary terms are spelled one way', () => {
  for (const en of english) {
    const ua = I.uk[en];
    assert.doesNotMatch(ua, /«Майстерн/, en);
    if (/\bOfficial Open\b/.test(en)) assert.match(ua, /Official Open/, en);
    if (/\bsends?\b/i.test(en) && /reverb|delay|effect|FX|K1/.test(en)) assert.match(ua, /[Пп]осил/, en);
  }
});

// A glued " кроків" / " розділів" fragment cannot agree with its number
// ("1 кроків"); counted steps and chapters go only through the templates above.
test('no bare plural fragments for steps and chapters', () => {
  for (const zh of [' 步', ' 章']) assert.equal(Object.hasOwn(I.messages, zh), false, zh);
  for (const en of [' steps', ' chapters']) assert.equal(Object.hasOwn(I.uk, en), false, en);
});

// V14 gave 16 KiB of the sample bank to the DX7 library: 19.55 s / 436 KiB, not
// the V12 figure 20.45 s / 456 KiB that the original dictionary still carried.
test('sample capacity is only the V14 figure', () => {
  const all = [...Object.entries(I.messages), ...Object.entries(I.uk)].flat().join('\n');
  assert.doesNotMatch(all, /20[.,]45|456 KiB/);
  assert.match(I.t('8 槽共享约 19.55 秒，可自由分配。项目与采样分别备份。', 'uk'), /19,55 с/);
});

test('Ukrainian decimals use a comma and keep their digits', () => {
  assert.match(I.t('音频 0.5 秒，已重采样到 32 kHz。调整起止时间，试听后替换选中槽位。', 'uk'), /^Аудіо: 0,5 с,/);
  assert.match(I.t('当前槽最多可放 19.55 秒；写入会自动导入当前选段。', 'uk'), /^У цю комірку вміститься до 19,55 с\./);
  assert.equal(I.t('3 · 空槽 · 0.60 秒', 'uk'), '3 · Порожня комірка · 0,60 с');
  assert.equal(I.t('已用 12.0 / 436.0 KiB；余 19.55 秒（按 SEA5 估算）。', 'uk'), 'Зайнято 12,0 / 436,0 KiB; лишилося 19,55 с (оцінка для SEA5).');
  assert.equal(I.t('123.4 KiB', 'uk'), '123,4 KiB');
  assert.equal(I.t('3 · 空槽 · 5 秒', 'uk'), '3 · Порожня комірка · 5 с');
  for (const en of english) assert.doesNotMatch(I.uk[en], /\d\.\d/, en);
});

test('other languages are unchanged', () => {
  assert.match(I.t('音频 0.5 秒，已重采样到 32 kHz。调整起止时间，试听后替换选中槽位。', 'en'), /^Audio: 0\.5 seconds,/);
  assert.equal(I.t('共 3 章', 'en'), '3 chapters');
  assert.equal(I.t('123.4 KiB', 'en'), '123.4 KiB');
  assert.equal(I.t('123.4 KiB', 'zh-CN'), '123.4 KiB');
  const [zh, en] = Object.entries(I.messages)[0];
  assert.equal(I.t(zh, 'zh-CN'), zh);
  assert.equal(I.t(zh, 'en'), en);
  assert.equal(I.t('轨道 3', 'en'), 'Track 3');
  assert.equal(I.t(zh, 'uk'), I.uk[en]);
});

test('an unknown language falls back to English', () => {
  I.setLanguage('xx');
  assert.equal(I.language, 'en');
  I.setLanguage('uk');
  assert.equal(I.language, 'uk');
  I.setLanguage('en');
});

// sdk/Build.ps1 refuses to build when an SDK file differs from its SHA-256 in
// sdk/manifest.json, so a translation change must update the pinned hash too.
test('sdk/manifest.json pins the current bytes of every SDK file', () => {
  const fs = require('node:fs');
  const path = require('node:path');
  const crypto = require('node:crypto');
  const root = path.join(__dirname, '..');
  const { files } = JSON.parse(fs.readFileSync(path.join(root, 'sdk/manifest.json'), 'utf8'));
  for (const [file, pinned] of Object.entries(files)) {
    const actual = crypto.createHash('sha256').update(fs.readFileSync(path.join(root, file))).digest('hex');
    assert.equal(actual, pinned, `update sdk/manifest.json for ${file}`);
  }
});

// The Ukrainian manual names a screen label in English and then, in brackets,
// as the Ukrainian firmware draws it: "SYNC / LOOP (СИНХ / ЦИКЛ)". Every such
// Ukrainian name must be a real screen text from tools/screen_uk.json, so the
// manual never points at a label the device does not show.
test('Ukrainian screen names in the manual are real Ukrainian screen texts', () => {
  const fs = require('node:fs');
  const path = require('node:path');
  const root = path.join(__dirname, '..');
  const page = fs.readFileSync(path.join(root, 'sdk/Update.html.in'), 'utf8');
  const start = page.indexOf('<section id="tab-manual"');
  const manual = page.slice(start, page.indexOf('</section>', start));
  const parts = [...new Set(manual.split(/<[^>]+>/).map(s => s.trim()).filter(s => /[一-鿿]/.test(s)))];
  const screen = JSON.parse(fs.readFileSync(path.join(root, 'tools/screen_uk.json'), 'utf8')).map(e => e.uk);
  const names = [];
  for (const zh of parts) {
    const uk = I.uk[I.messages[zh]] || '';
    for (const [, inside] of uk.matchAll(/\(([^()]*)\)/g))
      for (const run of inside.match(/[А-ЯІЇЄҐ][А-ЯІЇЄҐA-Z0-9'. ]*/g) || [])
        for (const piece of run.split('/').map(s => s.trim()).filter(Boolean)) names.push(piece);
  }
  assert.ok(names.length >= 30, `only ${names.length} Ukrainian screen names in the manual`);
  assert.deepEqual(names.filter(n => !screen.some(s => s.includes(n))), []);
});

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
  assert.equal(I.t('找到 2 / 10 章', 'uk'), 'Знайдено розділів: 2 з 10');
  assert.equal(I.t('轨道 2 · 16 步 · 下轮 32 步 · 静音', 'uk'), 'Доріжка 2 · кроків: 16 · наступний цикл: 32 · без звуку');
  assert.equal(I.t('设备操作失败：7', 'uk'), 'Операція на пристрої не вдалася: 7');
});

test('other languages are unchanged', () => {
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

#!/usr/bin/env node
// Flash budget: how many bytes of the FM1 application image are used and how
// many are left, measured on every build so a growing translation or a new
// M-VAVE SDK cannot silently eat the margin. The limit is not written here: it
// is read from sdk/Package.cs, the packager that refuses a too-large image.
//
// Usage: node tools/flash-budget.js <sdk.map> <Package.cs> [--lang uk] [--min-free 64]
//        [--report firmware-report.json]
// Appends a Markdown table to $GITHUB_STEP_SUMMARY when it is set.
'use strict';
const fs = require('fs');

// Sections Build.ps1 and Package-Firmware copy into the application image.
const IMAGE_SECTIONS = ['.text', '.data', '.ram0_data', '.cache_ram_data'];
// Formula of the application limit in Package.Create (sdk/Package.cs).
const LIMIT_FORMULA = 'FlashLimit-UserSize-BtSize-MinimumVm-Area-AppData-383-64';

/** Top-level output sections of a GNU ld map: { '.text': 372768, ... }.
 *  Handles the form where a long name pushes address and size to the next line. */
function parseSections(mapText) {
  const lines = mapText.split(/\r?\n/);
  const sections = {};
  for (let i = 0; i < lines.length; i++) {
    const name = /^(\.[A-Za-z0-9_.]+)(.*)$/.exec(lines[i]);
    if (!name) continue;
    let rest = name[2];
    if (!rest.trim() && i + 1 < lines.length) rest = lines[i + 1];
    const m = /^\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s*$/.exec(rest);
    if (m) sections[name[1]] = parseInt(m[2], 16);
  }
  return sections;
}

/** Bytes of the application image: sum of IMAGE_SECTIONS; throws if one is missing. */
function imageBytes(sections) {
  let total = 0;
  for (const name of IMAGE_SECTIONS) {
    if (!(name in sections)) throw new Error(`Section ${name} not found in link map`);
    total += sections[name];
  }
  return total;
}

/** Largest application Package.Create accepts, computed from its own constants. */
function parseLimit(packageCs) {
  const source = packageCs.replace(/\s+/g, '');
  if (!source.includes(`app.Length>${LIMIT_FORMULA}`)) {
    throw new Error(`sdk/Package.cs no longer checks app.Length>${LIMIT_FORMULA}; update tools/flash-budget.js`);
  }
  const constants = {};
  for (const decl of packageCs.matchAll(/\bconst\s+int\s+([^;]+);/g)) {
    for (const part of decl[1].split(',')) {
      const m = /^\s*(\w+)\s*=\s*(0x[0-9a-fA-F]+|\d+)\s*$/.exec(part);
      if (m) constants[m[1]] = Number(m[2]);
    }
  }
  return LIMIT_FORMULA.split('-').reduce((sum, term, i) => {
    const value = /^\d+$/.test(term) ? Number(term) : constants[term];
    if (!Number.isInteger(value)) throw new Error(`Constant ${term} not found in sdk/Package.cs`);
    return i === 0 ? value : sum - value;
  }, 0);
}

/** Used, limit and free bytes, and whether free is at least minFree. */
function budget(used, limit, minFree) {
  const free = limit - used;
  return { used, limit, free, minFree, ok: free >= minFree };
}

function summaryMarkdown(lang, b) {
  const n = (x) => x.toLocaleString('en-US').replace(/,/g, ' ');
  return [
    `### Flash budget (${lang})`,
    '',
    '| used | limit | free | minimum free | result |',
    '|---:|---:|---:|---:|:---|',
    `| ${n(b.used)} | ${n(b.limit)} | ${n(b.free)} | ${n(b.minFree)} | ${b.ok ? 'ok' : '**too full**'} |`,
    '',
  ].join('\n');
}

function main(argv) {
  const args = { lang: process.env.FM1_LANG || '?', minFree: 64 };
  const files = [];
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === '--lang') args.lang = argv[++i];
    // Digits only: Number('') is 0, so an empty value would let any image pass.
    else if (argv[i] === '--min-free') args.minFree = /^\d+$/.test(argv[++i] ?? '') ? Number(argv[i]) : NaN;
    else if (argv[i] === '--report') args.report = argv[++i];
    else files.push(argv[i]);
  }
  if (files.length !== 2 || !Number.isInteger(args.minFree)) {
    throw new Error('Usage: flash-budget.js <sdk.map> <Package.cs> [--lang uk] [--min-free 64] [--report file]');
  }
  const used = imageBytes(parseSections(fs.readFileSync(files[0], 'utf8')));
  const result = budget(used, parseLimit(fs.readFileSync(files[1], 'utf8')), args.minFree);
  if (args.report && fs.existsSync(args.report)) {
    const report = JSON.parse(fs.readFileSync(args.report, 'utf8').replace(/^\uFEFF/, ''));
    if (report.passed && report.app_image_bytes !== used) {
      throw new Error(`Link map gives ${used} bytes, firmware-report.json ${report.app_image_bytes}`);
    }
  }
  const text = summaryMarkdown(args.lang, result);
  console.log(text);
  if (process.env.GITHUB_STEP_SUMMARY) fs.appendFileSync(process.env.GITHUB_STEP_SUMMARY, text + '\n');
  if (!result.ok) {
    console.error(`::error::Flash budget (${args.lang}): ${result.free} bytes free, minimum ${result.minFree}`);
    return 1;
  }
  return 0;
}

module.exports = { parseSections, imageBytes, parseLimit, budget, summaryMarkdown, IMAGE_SECTIONS };

if (require.main === module) {
  try { process.exitCode = main(process.argv.slice(2)); }
  catch (e) { console.error(`::error::${e.message}`); process.exitCode = 1; }
}

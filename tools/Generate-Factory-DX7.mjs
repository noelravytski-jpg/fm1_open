// SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
// Reproduce the immutable V15 VMEM bank. No network or device access.
import fs from 'node:fs';
import crypto from 'node:crypto';
import assert from 'node:assert/strict';
import '../sdk/WebUpdate.js';
const sha=b=>crypto.createHash('sha256').update(b).digest('hex');
const pkg=fs.readFileSync(new URL('../sdk/firmware/FM-1_015.fwsc',import.meta.url));
assert.equal(sha(pkg),'db1642b2b6fa5c2cccb11ffd13878068bb28601678d3644049f99dc40e7edb8a');
const raw=FM1Web.inspectPackage(new Uint8Array(pkg),true).factory;
assert.equal(sha(raw),'ecad0b8620f9d784d46c8da1e3c5de02c40214649ed8dec218026431046aad25');
// VMEM literals are seven-bit. A high bit denotes a 3..130-byte match,
// followed by a one/two-byte base-128 backward distance. No heap is needed.
const packed=[];
for(let i=0;i<raw.length;){
 let length=2,distance=0;
 for(let j=0;j<i;j++){
  let n=0;while(n<130&&i+n<raw.length&&raw[j+n]===raw[i+n])n++;
  if(n>length){length=n;distance=i-j;}
 }
 if(distance){packed.push(128+length-3,(distance&127)|(distance>=128?128:0));if(distance>=128)packed.push(distance>>7);i+=length;}
 else{assert(raw[i]<128);packed.push(raw[i++]);}
}
const decoded=[];
for(let i=0;i<packed.length;){const token=packed[i++];if(token<128)decoded.push(token);else{
 const n=token-128+3,lo=packed[i++],distance=(lo&127)|(lo>=128?packed[i++]<<7:0);
 assert(distance>0&&distance<=decoded.length);
 for(let k=0;k<n;k++)decoded.push(decoded[decoded.length-distance]);
}}
assert.deepEqual(Buffer.from(decoded),Buffer.from(raw));
const lines=[];for(let i=0;i<packed.length;i+=24)lines.push('    '+packed.slice(i,i+24).join(',')+',');
const content='/* SPDX-License-Identifier: Apache-2.0\n'+
 ' * M-VAVE original V15 factory DX7 bank; lossless encoding, 2026-10-19.\n'+
 ' * Regenerate: node tools/Generate-Factory-DX7.mjs\n'+
 ' * VMEM SHA-256: '+sha(raw)+'\n'+
 ' * Source and license: THIRD_PARTY.md (FM-1_015.fwsc). */\n'+
 'static const uint8_t factory_packed[] = {\n'+lines.join('\n')+'\n};\n';
// The Ukrainian build stores the same bank denser: a binary range coder as in
// LZMA, with adaptive 11-bit probabilities for each voice field (17 shared by the
// six operators, 26 global). app/fm_factory.c decodes it.
function rangeEncode(bytes) {
  const FIELDS = 43, HALF = 1024, BYTE = 0x100, TOP = 0x1000000, CARRY = 0x100000000;
  const probability = new Uint16Array(FIELDS * 128).fill(HALF);
  const out = [];
  let low = 0, range = CARRY - 1, cache = 0, pending = 0, first = true;

  // A byte of 0xff may still change by a carry, so it waits in `pending`.
  const shiftLow = () => {
    if (low < 0xff000000 || low >= CARRY) {
      const carry = low >= CARRY ? 1 : 0;
      if (!first) out.push((cache + carry) & 255);
      for (; pending; --pending) out.push((255 + carry) & 255);
      first = false;
      cache = Math.floor(low / TOP) & 255;
    } else ++pending;
    low = (low % TOP) * BYTE;
  };

  bytes.forEach((value, i) => {
    const field = i % 128, tree = (field < 102 ? field % 17 : field - 85) * 128;
    for (let node = 1, shift = 6; shift >= 0; --shift) {
      const bit = (value >> shift) & 1, p = probability[tree + node], bound = (range >>> 11) * p;
      if (bit) {
        low += bound;
        range -= bound;
        probability[tree + node] = p - (p >> 3);
      } else {
        range = bound;
        probability[tree + node] = p + ((2 * HALF - p) >> 3);
      }
      while (range < TOP) {
        range *= BYTE;
        shiftLow();
      }
      node = node * 2 + bit;
    }
  });
  for (let i = 0; i < 5; ++i) shiftLow();
  return out;
}
const dense=rangeEncode(raw),denseLines=[];
for(let i=0;i<dense.length;i+=24)denseLines.push('    '+dense.slice(i,i+24).join(',')+',');
const denseContent=content.slice(0,content.indexOf(' * Regenerate:'))+
 ' * Denser range-coded form for the Ukrainian build, 2026-12-20.\n'+
 content.slice(content.indexOf(' * Regenerate:'),content.indexOf('static const'))+
 'static const uint8_t factory_packed[] = {\n'+denseLines.join('\n')+'\n};\n';
for(const [name,text] of [['fm_factory.inc',content],['fm_factory_uk.inc',denseContent]]){
 const target=new URL('../app/'+name,import.meta.url);
 if(process.argv.includes('--check'))assert.equal(fs.readFileSync(target,'utf8').replace(/\r\n/g,'\n'),text);
 else if(!fs.existsSync(target)||fs.readFileSync(target,'utf8')!==text)fs.writeFileSync(target,text);
}
console.log(`V15 factory bank verified: 128 voices, ${raw.length} VMEM bytes, ${packed.length} encoded bytes, ${dense.length} in the Ukrainian build.`);

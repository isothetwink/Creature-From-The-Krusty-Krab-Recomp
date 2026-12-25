// Compare JAL destinations to registered dispatch slots independently of the translator.
const fs = require('node:fs');
process.chdir(__dirname);
const elf = fs.readFileSync('Game/SLUS_213.91');
const u = i => elf.readUInt32LE(i);
const sh = u(32), stride = elf.readUInt16LE(46);
const str = u(sh + stride * elf.readUInt16LE(50) + 16);
let text;
for (let i=0; i<elf.readUInt16LE(48); i++) {
  const h = sh + stride*i, n = str + u(h);
  if (elf.toString('ascii',n,elf.indexOf(0,n)) === '.text') text = h;
}
if (!text) throw Error('Missing .text');
const table = fs.readFileSync('Generated/register_functions.cpp','utf8');
const base = Number(table.match(/TableBase = (0x[\da-f]+)/i)[1]);
const slots = new Set();
for (const m of table.matchAll(/g_ps2RecompiledFunctionTable\[(\d+)\] = sub_/g)) slots.add(base + 4*Number(m[1]));
const targets = new Set();
let calls = 0;
for (let i=0; i<u(text+20); i+=4) {
  const word = u(u(text+16)+i);
  if ((word>>>26) !== 3) continue;
  calls++;
  targets.add(((u(text+12)+i+4)&0xf0000000)|((word&0x03ffffff)<<2));
}
const hex = n => '0x'+n.toString(16).padStart(8,'0');
const missing = [...targets].filter(n=>!slots.has(n)).map(hex);
const hints = Array.from(fs.readFileSync('Creature.toml','utf8').matchAll(/"0x([0-9a-f]+)"/gi), m=>parseInt(m[1],16));
const missingHints = hints.filter(addr=>!slots.has(addr)).map(hex);
console.log(JSON.stringify({entry:hex(u(24)), entryRegistered:slots.has(u(24)), slots:slots.size, jalWords:calls, distinctTargets:targets.size, missing, explicitEntries:hints.map(hex), missingHints},null,2));
if (missing.length || missingHints.length || !slots.has(u(24))) process.exitCode=1;

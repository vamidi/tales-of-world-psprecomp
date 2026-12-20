import { PpssppClient } from 'file:///C:/PPSSPP-MCP-v0.2.0/node_modules/mcp-ppsspp/dist/ppsspp.js';

const pp = new PpssppClient({ host: '127.0.0.1', port: 52814 });
await pp.start();
const r32 = async (a) => (await pp.call('memory.read_u32', { address: a })).value >>> 0;
const r8 = async (a) => (await pp.call('memory.read_u8', { address: a })).value >>> 0;
const obj1 = await r32(0x08D42228);
const sentinel = await r32(obj1 + 60);
console.log('obj1', obj1.toString(16), 'sentinel', sentinel.toString(16));
let node = await r32(sentinel);
let i = 0;
while (node !== 0 && node !== sentinel && i < 20) {
  const val = await r32(node + 8);
  const vt = await r32(val);
  const vis = await r32(val + 48);
  const flag = vis ? await r8(vis + 4) : -1;
  const next = await r32(node);
  console.log(`node[${i}]`, node.toString(16), 'val', val.toString(16), 'vt', vt.toString(16), 'vis', vis.toString(16), 'flag8', flag, 'next', next.toString(16));
  // dump element first 32 dwords
  let words = [];
  for (let k = 0; k < 24; k++) words.push((await r32(val + k * 4)).toString(16));
  console.log('   words:', words.join(' '));
  node = next;
  i++;
}
console.log('total', i);
process.exit(0);

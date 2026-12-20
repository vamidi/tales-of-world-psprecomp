import { PpssppClient } from 'file:///C:/PPSSPP-MCP-v0.2.0/node_modules/mcp-ppsspp/dist/ppsspp.js';
const pp = new PpssppClient({ host: '127.0.0.1', port: 52814 });
await pp.start();
const r = await pp.call('cpu.getAllRegs', {});
for (const c of r.categories || []) {
  if (c.name === 'GPR') {
    const g = {};
    c.registerNames.forEach((n, i) => { g[n] = c.uintValues[i]; });
    console.log('pc', g.pc.toString(16), 'ra', g.ra.toString(16), 'sp', g.sp.toString(16), 'a0', g.a0.toString(16), 'a1', g.a1.toString(16));
  }
}
process.exit(0);

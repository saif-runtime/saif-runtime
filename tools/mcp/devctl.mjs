// Fallback CLI for the dev control socket when the saif-dev MCP tools are not loaded in the session:
//   node tools/mcp/devctl.mjs <cmd> ['<json args>']      e.g. status | key '{"key":"Return","hold_ms":200}' | screenshot '{"path":"/tmp/a.png","max_width":600}'
// Socket: $SAIF_DEV_SOCKET or /tmp/saif-dev.sock (game started with `--dev`, or `--dev-socket=PATH`). Commands: see src/devserver.cpp.
import net from 'node:net';
const [cmd, argj] = process.argv.slice(2);
const s = net.createConnection(process.env.SAIF_DEV_SOCKET || '/tmp/saif-dev.sock'); let b = '';
s.on('connect', () => s.write(JSON.stringify({ id: 1, cmd, ...(argj ? JSON.parse(argj) : {}) }) + '\n'));
s.on('data', d => { b += d; if (b.includes('\n')) { console.log(b.trim().slice(0, 1500)); s.end(); } });
s.on('error', e => { console.log('ERR', e.message); });

#!/usr/bin/env node
// MCP (stdio) server for developing saif-core. It owns a private copy of build/saif-core, starts it with a visible window and the
// dev control socket (--dev-socket, src/devserver.cpp), and exposes launch/log/screenshot/input/inspection tools.
// Zero dependencies; Node >= 18. Registered in /.mcp.json.
import { spawn } from 'node:child_process';
import net from 'node:net';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const WORK = `/tmp/saif-mcp-${process.pid}`;
const SOCK = `${WORK}/dev.sock`;
const BIN_COPY = `${WORK}/gta-dev-bin`;   // never matches `pkill saif-core`, so the user's own game is untouched
const RUNTIME_LOG = path.join(os.homedir(), 'Library/Application Support/saif/logs/saif-runtime-log.txt');
const DEFAULT_GAME_DIR = process.env.SAIF_GAME_DIR || path.join(os.homedir(), 'gtasa');

let child = null, exitInfo = null, conn = null, buf = '', nextId = 1, shotN = 0;
const pending = new Map();

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const alive = () => child && child.exitCode === null && child.signalCode === null;

function logTail(n = 40) {
  try { return fs.readFileSync(RUNTIME_LOG, 'utf8').split('\n').slice(-n).join('\n'); } catch { return '(no runtime log)'; }
}

function connect() {
  return new Promise((resolve, reject) => {
    const s = net.createConnection(SOCK);
    s.once('connect', () => resolve(s));
    s.once('error', reject);
  });
}

function attach(s) {
  conn = s; buf = '';
  s.on('data', (d) => {
    buf += d.toString('utf8');
    let i;
    while ((i = buf.indexOf('\n')) >= 0) {
      const line = buf.slice(0, i); buf = buf.slice(i + 1);
      let msg; try { msg = JSON.parse(line); } catch { continue; }
      const p = pending.get(msg.id);
      if (p) { pending.delete(msg.id); p.resolve(msg); }
    }
  });
  s.on('close', () => { conn = null; for (const p of pending.values()) p.reject(new Error('connection to the game closed')); pending.clear(); });
  s.on('error', () => {});
}

async function call(cmd, args = {}, timeoutMs = 20000) {
  if (!alive()) throw new Error(notRunningMsg());
  if (!conn) throw new Error('game is running but its control socket is not connected yet');
  const id = nextId++;
  const p = new Promise((resolve, reject) => {
    pending.set(id, { resolve, reject });
    setTimeout(() => { if (pending.delete(id)) reject(new Error(`no reply to '${cmd}' within ${timeoutMs} ms`)); }, timeoutMs);
  });
  conn.write(JSON.stringify({ id, cmd, ...args }) + '\n');
  const r = await p;
  if (!r.ok) throw new Error(r.error || 'command failed');
  return r;
}

function notRunningMsg() {
  if (exitInfo) return `game is not running (exited: ${exitInfo}). Last log lines:\n${logTail(30)}`;
  return 'game is not running; call game_start first';
}

async function gameStart({ game_dir, env = {}, args = [], samp = false, restart = false, rebuild_copy = true }) {
  if (alive()) {
    if (!restart) throw new Error('game already running (pass restart:true to replace it)');
    await gameStop();
  }
  fs.mkdirSync(WORK, { recursive: true });
  const src = path.join(ROOT, 'build/saif-core');
  if (!fs.existsSync(src)) throw new Error(`${src} not found; build first: ninja -C build saif-core`);
  if (rebuild_copy || !fs.existsSync(BIN_COPY)) fs.copyFileSync(src, BIN_COPY);
  fs.chmodSync(BIN_COPY, 0o755);
  try { fs.unlinkSync(SOCK); } catch {}
  const childEnv = { ...process.env, ...Object.fromEntries(Object.entries(env).map(([k, v]) => [k, String(v)])) };
  delete childEnv.GTA_HIDDEN;   // the window must stay visible
  if (samp) childEnv.GTA_SAMP = childEnv.GTA_SAMP || '1';
  exitInfo = null;
  child = spawn(BIN_COPY, [game_dir || DEFAULT_GAME_DIR, `--dev-socket=${SOCK}`, ...args], { env: childEnv, stdio: 'ignore' });
  const me = child;
  me.on('exit', (code, sig) => { if (child === me) exitInfo = sig ? `signal ${sig}` : `code ${code}`; });
  const t0 = Date.now();
  while (Date.now() - t0 < 30000) {
    if (!alive()) throw new Error(`game exited during start-up (${exitInfo}). Last log lines:\n${logTail(30)}`);
    if (fs.existsSync(SOCK)) { try { attach(await connect()); return { pid: me.pid, socket: SOCK, binary: BIN_COPY }; } catch {} }
    await sleep(100);
  }
  throw new Error('control socket did not appear within 30 s');
}

async function gameStop() {
  if (!child) return 'not running';
  const me = child;
  if (alive()) {
    me.kill('SIGTERM');
    const t0 = Date.now();
    while (alive() && Date.now() - t0 < 5000) await sleep(100);
    if (alive()) { me.kill('SIGKILL'); await sleep(200); }
  }
  if (conn) conn.destroy();
  return `stopped (${exitInfo ?? 'unknown'})`;
}

// ---- tools ----------------------------------------------------------------------------------------------------------------
const j = (o) => JSON.stringify(o, null, 1);
const text = (t) => ({ content: [{ type: 'text', text: t }] });
const num = { type: 'number' };

const TOOLS = [
  { name: 'game_start', description: 'Start a fresh private copy of build/saif-core (rebuild it first with ninja) with a VISIBLE window and the dev control socket. env = extra environment variables, e.g. {"GTA_JIT_STATS":"1"}. samp:true sets GTA_SAMP=1.',
    inputSchema: { type: 'object', properties: { game_dir: { type: 'string' }, env: { type: 'object', additionalProperties: { type: 'string' } }, args: { type: 'array', items: { type: 'string' } }, samp: { type: 'boolean' }, restart: { type: 'boolean', description: 'stop a running game first' } } },
    run: async (a) => text(j(await gameStart(a))) },
  { name: 'game_stop', description: 'Stop the game this server started (SIGTERM, then SIGKILL). Never touches other saif-core processes.', inputSchema: { type: 'object', properties: {} }, run: async () => text(await gameStop()) },
  { name: 'game_status', description: 'Process state plus game state: uptime, frame count, fps, paused, gGameState, thread count, SA-MP net state, newest log seq. Works (with reduced info) even if the guest is hung.',
    inputSchema: { type: 'object', properties: {} },
    run: async () => { if (!alive()) return text(notRunningMsg()); return text(j({ pid: child.pid, ...(await call('status', {}, 5000)) })); } },
  { name: 'logs', description: 'Game log lines ("seq| text"). n = last N matching lines (default 50), filter = case-insensitive regex, since = only lines with seq greater than this (use next_seq from a previous call to read only new output). Works after the game exited too.',
    inputSchema: { type: 'object', properties: { n: num, filter: { type: 'string' }, since: num } },
    run: async (a) => {
      if (!alive()) return text(notRunningMsg());
      const r = await call('logs', a); return text(`${r.lines}\n[next_seq=${r.next_seq} matched=${r.matched}]`);
    } },
  { name: 'wait_for_log', description: 'Block until a log line matches the regex (case-insensitive) or timeout_ms (default 30000, max 300000). since defaults to 0 = also match lines already logged; pass next_seq to wait only for new lines. Replaces sleep-polling.',
    inputSchema: { type: 'object', properties: { pattern: { type: 'string' }, since: num, timeout_ms: num }, required: ['pattern'] },
    run: async (a) => { const t = Math.min(a.timeout_ms ?? 30000, 300000); const r = await call('wait_log', { ...a, timeout_ms: t }, t + 5000); return text(r.matched ? `matched seq ${r.seq}: ${r.line}\n[next_seq=${r.next_seq}]` : `no match within ${t} ms [next_seq=${r.next_seq}]${alive() ? '' : '\n' + notRunningMsg()}`); } },
  { name: 'screenshot', description: 'Capture the game backbuffer (the rendered frame, not the desktop) as an image. max_width defaults to 960. While paused it returns the frame captured at the pause. Fails if no frame is being presented (movies, loading).',
    inputSchema: { type: 'object', properties: { max_width: num } },
    run: async (a) => {
      const p = `${WORK}/shot-${shotN++ % 8}.png`;
      const r = await call('screenshot', { path: p, max_width: a.max_width ?? 960 });
      const data = fs.readFileSync(p).toString('base64');
      return { content: [{ type: 'image', data, mimeType: 'image/png' }, { type: 'text', text: j(r) }] };
    } },
  { name: 'input', description: 'Inject input exactly like real events. type=key {key, action: press|down|up (default press), hold_ms}: key names are SDL names ("A", "Return", "Space", "Escape", "Left Shift", "Up", "F1"; aliases enter/esc/shift/ctrl/alt). type=text {text}: WM_CHAR typing (SA-MP chat). type=click {x,y,button=1,hold_ms}: menu cursor click in GAME pixels (default 640x480 space of the current resolution). type=mouse_move {x,y}. type=mouse_button {button, action}. type=mouse_look {dx,dy}: raw relative motion for gameplay camera. Returns immediately; follow with wait_frames.',
    inputSchema: { type: 'object', properties: { type: { type: 'string', enum: ['key', 'text', 'click', 'mouse_move', 'mouse_button', 'mouse_look', 'wheel'] }, key: { type: 'string' }, action: { type: 'string' }, hold_ms: num, text: { type: 'string' }, x: num, y: num, dx: num, dy: num, button: num }, required: ['type'] },
    run: async (a) => { const { type, ...rest } = a; await call(type, rest); return text('ok'); } },
  { name: 'wait_frames', description: 'Block until the game has presented N more frames (or timeout_ms, default 30000). Frame-accurate alternative to sleeping.', inputSchema: { type: 'object', properties: { n: num, timeout_ms: num }, required: ['n'] },
    run: async (a) => text(j(await call('wait_frames', a, (a.timeout_ms ?? 30000) + 5000))) },
  { name: 'pause', description: 'Freeze the game at the next frame boundary (window stays responsive; memory/registers/screenshot stay inspectable). Note host-clock time keeps running, so a long pause makes the game see one big time step on resume.', inputSchema: { type: 'object', properties: {} }, run: async () => text(j(await call('pause'))) },
  { name: 'resume', description: 'Resume a paused game.', inputSchema: { type: 'object', properties: {} }, run: async () => text(j(await call('resume'))) },
  { name: 'step_frames', description: 'Resume, run exactly N frames (default 1), pause again.', inputSchema: { type: 'object', properties: { frames: num, timeout_ms: num } }, run: async (a) => text(j(await call('step', a, (a.timeout_ms ?? 60000) + 5000))) },
  { name: 'read_memory', description: 'Read guest memory (address as number or "0x..." string, len <= 65536). words:true also returns little-endian u32 words. Unmapped ranges return an error instead of crashing.',
    inputSchema: { type: 'object', properties: { addr: { type: ['number', 'string'] }, len: num, words: { type: 'boolean' } }, required: ['addr'] }, run: async (a) => text(j(await call('read_mem', a))) },
  { name: 'write_memory', description: 'Write guest memory from a hex string; the JIT translation cache for that range is invalidated.',
    inputSchema: { type: 'object', properties: { addr: { type: ['number', 'string'] }, hex: { type: 'string' } }, required: ['addr', 'hex'] }, run: async (a) => text(j(await call('write_mem', a))) },
  { name: 'registers', description: 'Guest thread register state (eax..edi, eip) and the top of each stack. thread = one thread id, stack = number of stack dwords (default 8). Most meaningful while paused.',
    inputSchema: { type: 'object', properties: { thread: num, stack: num } }, run: async (a) => text(j(await call('regs', a))) },
  { name: 'disassemble', description: 'Disassemble live guest memory (x86-32) at addr; shows what the SA-MP client / patches currently have in memory.', inputSchema: { type: 'object', properties: { addr: { type: ['number', 'string'] }, count: num }, required: ['addr'] },
    run: async (a) => text((await call('disasm', a)).text) },
  { name: 'perf', description: 'fps, avg/max frame time over the last second, JIT counters (blocks, translated insns, fallbacks, flushes), the most-interpreted (Unicorn fallback) instructions, and the busiest Win32/D3D API handlers.', inputSchema: { type: 'object', properties: {} },
    run: async () => text(j(await call('perf'))) },
  { name: 'set_api_trace', description: 'Toggle logging of every API call (--trace) at runtime. Very verbose; read it with logs(filter=...).', inputSchema: { type: 'object', properties: { on: { type: 'boolean' } }, required: ['on'] },
    run: async (a) => text(j(await call('set_trace', { on: String(a.on) }))) },
];

// ---- JSON-RPC over stdio -----------------------------------------------------------------------------------------------------
const send = (m) => process.stdout.write(JSON.stringify(m) + '\n');

async function handle(msg) {
  const { id, method, params } = msg;
  if (id === undefined) return;   // notification
  try {
    if (method === 'initialize') return send({ jsonrpc: '2.0', id, result: { protocolVersion: params?.protocolVersion || '2024-11-05', capabilities: { tools: {} }, serverInfo: { name: 'saif-dev', version: '1.0.0' } } });
    if (method === 'ping') return send({ jsonrpc: '2.0', id, result: {} });
    if (method === 'tools/list') return send({ jsonrpc: '2.0', id, result: { tools: TOOLS.map(({ name, description, inputSchema }) => ({ name, description, inputSchema })) } });
    if (method === 'tools/call') {
      const tool = TOOLS.find((t) => t.name === params?.name);
      if (!tool) return send({ jsonrpc: '2.0', id, error: { code: -32602, message: `unknown tool ${params?.name}` } });
      try { return send({ jsonrpc: '2.0', id, result: await tool.run(params.arguments || {}) }); }
      catch (e) { return send({ jsonrpc: '2.0', id, result: { isError: true, content: [{ type: 'text', text: String(e.message || e) }] } }); }
    }
    send({ jsonrpc: '2.0', id, error: { code: -32601, message: `method not found: ${method}` } });
  } catch (e) { send({ jsonrpc: '2.0', id, error: { code: -32603, message: String(e) } }); }
}

let inbuf = '';
process.stdin.on('data', (d) => {
  inbuf += d.toString('utf8');
  let i;
  while ((i = inbuf.indexOf('\n')) >= 0) {
    const line = inbuf.slice(0, i).trim(); inbuf = inbuf.slice(i + 1);
    if (line) { try { handle(JSON.parse(line)); } catch {} }
  }
});
const shutdown = async () => { await gameStop(); try { fs.rmSync(WORK, { recursive: true, force: true }); } catch {} process.exit(0); };
process.stdin.on('end', shutdown);
process.on('SIGTERM', shutdown);
process.on('SIGINT', shutdown);

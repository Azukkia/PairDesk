// Entry point of the "input helper" utility process (forked by
// src/main/input-service.js): injects the remote mouse and keyboard and
// tracks the cursor shape, independently of the main process. See
// input-core.js for why.

import { createInjector } from '../input/index.js';
import { createCursorTracker } from '../cursor.js';
import { pngDataUrl } from './png.js';
import { createInputCore } from './input-core.js';

const parent = process.parentPort;
const log = (level, msg) => parent.postMessage({ type: 'log', level, msg: String(msg) });
const logger = { info: (m) => log('info', m), warn: (m) => log('warn', m), error: (m) => log('error', m) };

process.on('uncaughtException', (err) => log('error', `[input-helper] ${err.stack || err.message}`));
process.on('unhandledRejection', (err) => log('error', `[input-helper] ${err?.stack || err}`));

const injector = await createInjector(logger);
let guard = null;
if (process.platform === 'win32' && injector.available) {
  try {
    const real = (await import('../input/win32-guard.js')).createWin32Guard({ log: logger });
    // Through the service's agent nothing is blocked.
    guard = { check: () => (injector.viaAgent ? null : real.check()) };
  } catch (err) {
    log('warn', `[input] privilege guard unavailable: ${err.message}`);
  }
}

const core = createInputCore({
  injector,
  guard,
  log,
  toMain: (msg) => parent.postMessage(msg),
  // 30 polls a second: the viewer draws the cursor where it is reported (see input-core.js).
  // --no-cursor-shape: restarted after a crash on macOS (see input-service.js).
  createTracker: process.argv.includes('--no-cursor-shape')
    ? null
    : () => createCursorTracker({ log: logger, encodePng: pngDataUrl, scale: () => core.scale, intervalMs: 33 }),
});

// Windows: the PairDesk service's agent, given by the main process while
// an incoming session may control this computer (see win32.js).
let agentConn = null;
async function useAgent(agent) {
  if (!injector.setAgent) return;
  if (agentConn && !agentConn.closed && agent && agentConn.pipe === agent.pipe) return;
  agentConn?.close();
  agentConn = null;
  injector.setAgent(null);
  if (!agent) return;
  try {
    const { connectAgent } = await import('../system/agent-client.js');
    const conn = await connectAgent(agent);
    conn.pipe = agent.pipe;
    agentConn = conn;
    injector.setAgent(conn, { sas: () => parent.postMessage({ type: 'sas' }) });
    conn.onClose(() => {
      if (agentConn !== conn) return;
      agentConn = null;
      injector.setAgent(null);
      log('warn', '[input] PairDesk service agent closed: direct input');
    });
    log('info', '[input] through the PairDesk service (administrator windows and secure desktop)');
  } catch (err) {
    log('warn', `[input] PairDesk service agent unavailable: ${err.message}`);
  }
}

parent.on('message', (e) => {
  if (e.data?.type === 'agent') {
    useAgent(e.data.agent);
    return;
  }
  core.handleMain(e.data, e.ports);
});
parent.postMessage({ type: 'ready', available: injector.available, reason: injector.reason || null, platform: process.platform });

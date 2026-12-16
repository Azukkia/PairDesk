// Main-process side of the input helper (src/main/helper/input-helper.js): a
// utility process that injects the remote mouse and keyboard. The host window
// talks to it directly through a MessagePort, so a modal loop on the main
// thread (window dragged, tray menu, native dialog) can no longer freeze the
// remote mouse. The main process only sends the session state (who may
// control, which display) and restarts the helper if it dies.

import path from 'node:path';
import { EventEmitter } from 'node:events';
import { utilityProcess, MessageChannelMain, screen } from 'electron';

export class InputService extends EventEmitter {
  constructor({ appPath, log, systemService = null }) {
    super();
    this.systemService = systemService; // Windows: the PairDesk service (src/main/system)
    this.entry = path.join(appPath, 'src', 'main', 'helper', 'input-helper.js');
    this.log = log;
    this.child = null;
    this.available = false;
    this.reason = 'starting';
    this.blocked = null;
    this.session = null; // last state sent, replayed after a restart
    this.renderer = null; // { webContents, id } of the host window
    this.queries = new Map();
    this.nextRid = 1;
    this.stopping = false;
    this.restarts = 0;
    this.readyPromise = null;
    // macOS: if the helper dies, it restarts without cursor shape tracking
    // (AppKit calls through koffi, cursor-darwin.js) so that remote control
    // keeps working whatever went wrong there.
    this.noCursorShape = false;
  }

  /** Starts the helper; resolves once it reported whether injection works. */
  start() {
    this.stopping = false;
    this.readyPromise = new Promise((resolve) => {
      const args = this.noCursorShape ? ['--no-cursor-shape'] : [];
      const child = utilityProcess.fork(this.entry, args, { serviceName: 'PairDesk Input', stdio: 'pipe' });
      this.child = child;
      const timer = setTimeout(() => {
        this.reason = 'timeout';
        resolve();
      }, 10_000);
      child.stdout?.on('data', (d) => this.log.info(`[input-helper] ${String(d).trim()}`));
      child.stderr?.on('data', (d) => this.log.warn(`[input-helper] ${String(d).trim()}`));
      child.on('message', (msg) => {
        if (msg?.type === 'ready') {
          clearTimeout(timer);
          this.available = Boolean(msg.available);
          this.reason = msg.reason || null;
          this.log.info(`[input] helper ready (${this.available ? 'remote control available' : `unavailable: ${this.reason}`})`);
          // After a restart: restore the session and the host window link.
          if (this.session) this.#postSession();
          if (this.renderer && !this.renderer.webContents.isDestroyed()) this.attachRenderer(this.renderer.webContents, this.renderer.id);
          resolve();
          this.emit('ready');
          return;
        }
        this.#onMessage(msg);
      });
      child.on('exit', (code) => {
        clearTimeout(timer);
        resolve();
        if (this.child !== child) return;
        this.child = null;
        for (const q of this.queries.values()) q.resolve(null);
        this.queries.clear();
        if (this.stopping) return;
        this.log.warn(`[input] helper exited (${code}), restarting`);
        if (process.platform === 'darwin' && !this.noCursorShape) {
          this.noCursorShape = true;
          this.log.warn('[input] the helper restarts without cursor shape tracking');
        }
        const delay = Math.min(10_000, 500 * 2 ** Math.min(this.restarts++, 5));
        setTimeout(() => {
          if (!this.stopping) this.start();
        }, delay);
      });
    });
    return this.readyPromise;
  }

  ready() {
    return this.readyPromise || this.start();
  }

  /** No restart from now on (the app is quitting); the helper may still finish its work. */
  beginShutdown() {
    this.stopping = true;
  }

  stop() {
    this.stopping = true;
    this.child?.kill();
    this.child = null;
  }

  #post(msg, transfer) {
    if (!this.child) return false;
    try {
      this.child.postMessage(msg, transfer);
      return true;
    } catch (err) {
      this.log.warn(`[input] post to helper failed: ${err.message}`);
      return false;
    }
  }

  #postSession() {
    const { swapKeys, ...session } = this.session;
    this.#post({ type: 'session', ...session });
    this.#post({ type: 'keys', id: session.id, swap: swapKeys });
    // While remote control is allowed, input goes through the PairDesk
    // service's agent when it is installed (administrator windows, secure desktop).
    if (!session.control) this.#post({ type: 'agent', agent: null });
    else if (this.systemService) {
      const id = session.id;
      this.systemService.agent().then((agent) => {
        if (agent && this.session?.id === id && this.session.control) this.#post({ type: 'agent', agent });
      }, () => {});
    }
  }

  #onMessage(msg) {
    switch (msg?.type) {
      case 'log': {
        const level = ['info', 'warn', 'error'].includes(msg.level) ? msg.level : 'info';
        this.log[level](msg.msg);
        break;
      }
      case 'reply': {
        const q = this.queries.get(msg.rid);
        if (q) {
          this.queries.delete(msg.rid);
          clearTimeout(q.timer);
          q.resolve(msg.value);
        }
        break;
      }
      case 'sas':
        // Ctrl+Alt+Del from the controller (only the service can send it).
        this.systemService?.sas();
        break;
      case 'state':
        this.blocked = msg.blocked || null;
        this.emit('blocked', this.blocked);
        break;
      default:
        break;
    }
  }

  /**
   * Incoming session state. `id` null ends it (the helper releases every
   * pressed key and button). `control`: input may be injected now.
   * `rect`: physical bounds of the shared display (points on macOS); `scale`:
   * its scale factor. `swapKeys`: Ctrl and Cmd change places (shortcuts.js).
   */
  setSession(state) {
    if (!state?.id) {
      this.session = null;
      this.renderer = null;
      this.#post({ type: 'session', id: null });
      this.#post({ type: 'agent', agent: null });
      return;
    }
    this.session = { id: state.id, control: Boolean(state.control), rect: state.rect, scale: state.scale || 1, swapKeys: Boolean(state.swapKeys) };
    this.#postSession();
  }

  /** Links the host window of session `id` to the helper with a new port. */
  attachRenderer(webContents, id) {
    this.renderer = { webContents, id };
    if (!this.child || !this.session || this.session.id !== id || webContents.isDestroyed()) return;
    const { port1, port2 } = new MessageChannelMain();
    if (!this.#post({ type: 'port', id }, [port1])) return;
    webContents.postMessage('input:port', null, [port2]);
  }

  /** Fallback path (host window without a port yet). */
  inject(id, events) {
    this.#post({ type: 'input', id, events });
  }

  releaseAll() {
    this.#post({ type: 'release' });
  }

  #request(msg, timeoutMs = 3000) {
    if (!this.child) return Promise.resolve(null);
    const rid = this.nextRid++;
    return new Promise((resolve) => {
      const timer = setTimeout(() => {
        this.queries.delete(rid);
        resolve(null);
      }, timeoutMs);
      this.queries.set(rid, { resolve, timer });
      this.#post({ ...msg, rid });
    });
  }

  #query(what) {
    return this.#request({ type: 'query', what });
  }

  /** Replays a drag from `from` to `to` (physical pixels); see drops.js. */
  drag({ from, to }) {
    return this.#request({ type: 'drag', from, to }, 15_000);
  }

  /** The native drag started: the helper may carry it to the target. */
  dragStarted() {
    this.#post({ type: 'drag-started' });
  }

  /** Where the cursor is, in physical pixels (end-to-end tests). */
  async cursorPos() {
    const p = (await this.#query('cursor-pos')) || { x: 0, y: 0 };
    if (process.platform !== 'darwin') return p;
    // macOS works in points.
    const scale = screen.getDisplayNearestPoint({ x: Math.round(p.x), y: Math.round(p.y) }).scaleFactor || 1;
    return { x: Math.round(p.x * scale), y: Math.round(p.y * scale) };
  }

  cursorDebug() {
    return this.#query('cursor-debug');
  }
}

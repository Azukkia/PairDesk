// Client of the PairDesk service's agent (native/service/service.cpp): a
// SYSTEM process in the user's session that captures the screen and injects
// input on whatever desktop is shown, secure desktop included, and into
// windows run as administrator. Used by the capture and input helper
// processes on Windows; see the protocol at the top of service.cpp.

import net from 'node:net';

export const AGENT_INPUT = 1;
export const AGENT_OPEN = 2;
export const AGENT_NEXT = 3;
export const AGENT_CLOSE = 4;
export const AGENT_DESKTOP = 5;

/**
 * Connects to the agent `{ pipe, key }` (given by the service to the main
 * process). Resolves { send(type, payload), request(type, payload) →
 * Promise<Buffer>, close(), closed, onClose(cb) }.
 */
export function connectAgent({ pipe, key }, { timeoutMs = 3000 } = {}) {
  return new Promise((resolve, reject) => {
    const socket = net.connect(pipe);
    // Received bytes as a list of chunks (a picture is megabytes: it is
    // joined once, not at every chunk).
    const chunks = [];
    let total = 0;
    const take = (n) => {
      const out = Buffer.allocUnsafe(n);
      let off = 0;
      while (off < n) {
        const c = chunks[0];
        const k = Math.min(c.length, n - off);
        c.copy(out, off, 0, k);
        off += k;
        if (k === c.length) chunks.shift();
        else chunks[0] = c.subarray(k);
      }
      total -= n;
      return out;
    };
    const peek = (n) => (chunks[0].length >= n ? chunks[0].subarray(0, n) : Buffer.concat(chunks).subarray(0, n));
    let ready = false;
    const pending = []; // resolvers of requests, in order
    const closeListeners = new Set();
    const timer = setTimeout(() => fail(new Error('agent timeout')), timeoutMs);
    const api = {
      closed: false,
      send(type, payload = Buffer.alloc(0)) {
        if (api.closed) return false;
        const header = Buffer.alloc(8);
        header.writeUInt32LE(type, 0);
        header.writeUInt32LE(payload.length, 4);
        socket.write(header);
        if (payload.length) socket.write(payload);
        return true;
      },
      request(type, payload) {
        if (api.closed) return Promise.reject(new Error('agent closed'));
        return new Promise((res, rej) => {
          pending.push({ res, rej });
          api.send(type, payload);
        });
      },
      close() {
        socket.destroy();
      },
      onClose(cb) {
        closeListeners.add(cb);
      },
    };
    function fail(err) {
      clearTimeout(timer);
      socket.destroy();
      if (!ready) reject(err);
    }
    socket.on('connect', () => socket.write(Buffer.from(String(key), 'ascii')));
    socket.on('data', (chunk) => {
      chunks.push(chunk);
      total += chunk.length;
      if (!ready) {
        if (take(1)[0] !== 1) {
          fail(new Error('agent refused the key'));
          return;
        }
        ready = true;
        clearTimeout(timer);
        resolve(api);
      }
      while (total >= 8) {
        const len = peek(8).readUInt32LE(4);
        if (total < 8 + len) break;
        take(8);
        pending.shift()?.res(take(len));
      }
    });
    socket.on('error', (err) => fail(err));
    socket.on('close', () => {
      api.closed = true;
      clearTimeout(timer);
      if (!ready) reject(new Error('agent closed'));
      for (const p of pending.splice(0)) p.rej(new Error('agent closed'));
      for (const cb of closeListeners) cb();
    });
  });
}

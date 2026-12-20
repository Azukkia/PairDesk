// The PairDesk service on Windows (native/service): lets the remote control
// reach windows run as administrator and the secure desktop (UAC prompts,
// lock screen, Ctrl+Alt+Del), like other remote desktop tools do with a
// SYSTEM service. Optional: without it, PairDesk works as an ordinary
// application. Installed by the setup program "for all users", or from the
// settings (administrator confirmation).

import fs from 'node:fs';
import net from 'node:net';
import path from 'node:path';
import { execFile } from 'node:child_process';

const SERVICE_PIPE = '\\\\.\\pipe\\PairDeskService';

function underProgramFiles(file) {
  const pf = process.env.ProgramW6432 || process.env.ProgramFiles;
  return Boolean(pf) && path.resolve(file).toLowerCase().startsWith(`${path.resolve(pf).toLowerCase()}\\`);
}
// Version of native/service/service.cpp (PDS_VERSION) bundled with this app.
export const BUNDLED_SERVICE_VERSION = '2';

/** One command on the service pipe; resolves its answer line ("ok …" / "err …") or null. */
function ask(command, timeoutMs = 8000) {
  return new Promise((resolve) => {
    const socket = net.connect(SERVICE_PIPE);
    let data = '';
    const done = (value) => {
      clearTimeout(timer);
      socket.destroy();
      resolve(value);
    };
    const timer = setTimeout(() => done(null), timeoutMs);
    socket.on('connect', () => socket.write(`${command}\n`));
    socket.on('data', (d) => {
      data += d;
      if (data.includes('\n')) done(data.split('\n')[0].trim());
    });
    socket.on('error', () => done(null));
    socket.on('close', () => done(data.trim() || null));
  });
}

export class SystemService {
  constructor({ appPath, resourcesPath, packaged, log }) {
    this.exe = process.env.PAIRDESK_SERVICE_EXE
      || (packaged
        ? path.join(resourcesPath, 'service', 'PairDeskService.exe')
        : path.join(appPath, 'native', 'bin', 'win32-x64', 'PairDeskService.exe'));
    this.log = log;
    this.agentPromise = null;
  }

  get supported() {
    return process.platform === 'win32' && fs.existsSync(this.exe);
  }

  /** { supported, installed, version, current } for the settings. */
  async status() {
    if (process.platform !== 'win32') return { supported: false, installed: false };
    const answer = await ask('ping', 2000);
    const version = answer?.startsWith('ok ') ? answer.slice(3) : null;
    return {
      supported: this.supported,
      installed: Boolean(version),
      version,
      current: version === BUNDLED_SERVICE_VERSION,
      // Access before logon runs this PairDesk.exe as SYSTEM: Program Files only.
      perMachine: underProgramFiles(process.execPath),
    };
  }

  // ── Access before Windows logon (see native/service/service.cpp) ──

  /** Gives the service this PairDesk's identity and settings; resolves { ok, error }. */
  async hostConfig(config) {
    const answer = await ask(`system-host-config ${JSON.stringify(config)}`);
    return answer === 'ok' ? { ok: true } : { ok: false, error: answer?.replace(/^err /, '') || 'no service' };
  }

  async hostOff() {
    return (await ask('system-host-off')) === 'ok';
  }

  /** The user's PairDesk is running: 'go' (go online), 'wait' (the system host serves a session) or null (no service). */
  async userOnline() {
    const answer = await ask('user-online', 4000);
    return answer === 'ok go' ? 'go' : answer === 'ok wait' ? 'wait' : null;
  }

  userOffline() {
    return ask('user-offline', 2000);
  }

  /** From the system host: whether somebody is connected to it. */
  hostBusy(busy) {
    return ask(`host-busy ${busy ? 1 : 0}`, 3000);
  }

  /**
   * The agent of this session { pipe, key }, started by the service if
   * needed; null without the service (or when it refuses this PairDesk).
   */
  agent() {
    if (process.platform !== 'win32') return Promise.resolve(null);
    this.agentPromise ??= ask('agent').then((answer) => {
      this.agentPromise = null;
      const m = /^ok (\S+) ([0-9a-f]{64})$/.exec(answer || '');
      if (!m) {
        if (answer) this.log.info(`[service] no agent: ${answer}`);
        return null;
      }
      return { pipe: m[1], key: m[2] };
    });
    return this.agentPromise;
  }

  /** Ctrl+Alt+Del (only the service can send it). */
  async sas() {
    const answer = await ask('sas');
    if (answer !== 'ok') this.log.warn(`[service] Ctrl+Alt+Del: ${answer || 'no service'}`);
    return answer === 'ok';
  }

  /**
   * Installs (or updates) the service, allowing this PairDesk.exe to use it.
   * Windows asks for an administrator's confirmation. Resolves { ok, error }.
   */
  install() {
    return this.#elevated(['--install', '--client', process.execPath]);
  }

  uninstall() {
    return this.#elevated(['--uninstall']);
  }

  #elevated(args) {
    if (!this.supported) return Promise.resolve({ ok: false, error: 'unsupported' });
    const quote = (s) => `'${String(s).replace(/'/g, "''")}'`;
    const script = `$p = Start-Process -FilePath ${quote(this.exe)} -ArgumentList ${args.map((a) => quote(a.includes(' ') ? `"${a}"` : a)).join(',')} -Verb RunAs -WindowStyle Hidden -PassThru -Wait; exit $p.ExitCode`;
    return new Promise((resolve) => {
      execFile('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', script], { windowsHide: true }, (err) => {
        // Refused in the UAC prompt: Start-Process throws (exit code 1).
        const code = err ? err.code : 0;
        this.log.info(`[service] ${args[0]}: exit code ${code}`);
        resolve(code === 0 ? { ok: true } : { ok: false, error: code === 1 ? 'cancelled' : `code ${code}` });
      });
    });
  }
}

// PairDesk system service (Windows).
//
// An ordinary application cannot reach what Windows protects: windows of
// programs run as administrator ignore its input (UIPI), and the secure
// desktop (UAC prompts, lock screen, Ctrl+Alt+Del) can be neither seen nor
// controlled. Like other remote desktop tools, PairDesk uses a service
// running as LocalSystem for that:
//
//   PairDeskService.exe --service   the service ("PairDesk"). It listens on
//       \\.\pipe\PairDeskService for the PairDesk application (only the
//       PairDesk.exe registered at install time is accepted) and, on
//       request, starts an agent in the caller's session.
//   PairDeskService.exe --agent     the agent, a SYSTEM process in the user's
//       session, started by the service only. It follows the input desktop
//       (normal or secure), captures the screen (Desktop Duplication,
//       native/capture) and injects mouse and keyboard input for the
//       PairDesk helper processes, on \\.\pipe\PairDeskAgent-<session>.
//       Clients must first send the random key the service gave the
//       application. It exits when unused for a minute.
//   PairDeskService.exe --install [--client <PairDesk.exe>]   (administrator)
//       copies itself to %ProgramFiles%\PairDesk Service, registers and starts
//       the service, allows that PairDesk.exe to use it, and lets services
//       generate Ctrl+Alt+Del (SoftwareSASGeneration policy) if not set.
//   PairDeskService.exe --uninstall                            (administrator)
//
// Service pipe protocol (text lines): "ping" → "ok <version>",
// "agent" → "ok <pipe name> <key>", "sas" → "ok" (Ctrl+Alt+Del); else "err <reason>".
//
// Access before Windows logon (like TeamViewer): "system-host-config <json>"
// (from a PairDesk.exe installed in Program Files only) stores the identity
// and personal password of that PairDesk (ProgramData\PairDesk\system-host,
// SYSTEM and administrators only). Whenever the user's own PairDesk is not
// running (Windows just started, nobody logged on, logged off...), the
// service then runs a hidden PairDesk as SYSTEM in the console session
// ("system host", --pairdesk-system-host), reachable with that ID and
// password. The user's PairDesk sends "user-online" every few seconds: the
// answer is "ok go" once the system host stopped (immediately when nobody is
// connected to it), "ok wait" while it serves a session (it reports this
// with "host-busy 1/0"). "system-host-off" removes the configuration.
// Agent pipe protocol: the client sends the 64-character key, the agent
// answers one byte (1). Then messages [u32 type][u32 length][payload],
// answers with the same header:
//   1 input   payload: INPUT structures for SendInput (no answer)
//   2 open    payload: i32 left, top, width, height, halve → i32 ok, i32 width, i32 height, error text
//   3 next    payload: i32 timeout (ms) → i32 result (1 picture, 0 nothing new, -1 error), then the
//             BGRA picture (result 1) or the error text (result -1)
//   4 close   the capture (no answer)
//   5 desktop → name of the input desktop (UTF-8), e.g. "Default", "Winlogon"

#define PDC_AGENT
#include "../capture/capture.cpp"

#include <bcrypt.h>
#include <wtsapi32.h>
#include <sddl.h>

#include <atomic>
#include <cstdarg>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define PDS_VERSION "2"

namespace {

const wchar_t *kServiceName = L"PairDesk";
const wchar_t *kServicePipe = L"\\\\.\\pipe\\PairDeskService";
const wchar_t *kRegKey = L"SOFTWARE\\PairDesk\\Service";
const wchar_t *kClientsKey = L"SOFTWARE\\PairDesk\\Service\\Clients";
const wchar_t *kPolicyKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
// SYSTEM full access, interactive users read/write (they still have to be
// the registered PairDesk.exe, or know the agent's key).
const wchar_t *kPipeSddl = L"D:P(A;;GA;;;SY)(A;;GRGW;;;IU)";

// ───────────────────────────── small helpers ─────────────────────────────

std::wstring ExePath() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
  return std::wstring(buf, n);
}

std::wstring DirOf(const std::wstring &path) {
  size_t i = path.find_last_of(L"\\/");
  return i == std::wstring::npos ? L"." : path.substr(0, i);
}

std::wstring FullPath(const std::wstring &path) {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetFullPathNameW(path.c_str(), ARRAYSIZE(buf), buf, nullptr);
  return n && n < ARRAYSIZE(buf) ? std::wstring(buf, n) : path;
}

std::mutex logMutex;
void Log(const char *fmt, ...) {
  wchar_t dir[MAX_PATH];
  if (!GetEnvironmentVariableW(L"ProgramData", dir, MAX_PATH)) return;
  std::wstring folder = std::wstring(dir) + L"\\PairDesk";
  CreateDirectoryW(folder.c_str(), nullptr);
  std::wstring file = folder + L"\\service.log";
  char line[1024];
  SYSTEMTIME t;
  GetLocalTime(&t);
  int n = snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d:%02d [%lu] ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                   t.wSecond, GetCurrentProcessId());
  va_list ap;
  va_start(ap, fmt);
  n += vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
  va_end(ap);
  if (n > static_cast<int>(sizeof(line)) - 2) n = sizeof(line) - 2;
  line[n++] = '\r';
  line[n++] = '\n';
  std::lock_guard<std::mutex> lock(logMutex);
  HANDLE h = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  LARGE_INTEGER size;
  if (GetFileSizeEx(h, &size) && size.QuadPart > 1024 * 1024) {
    CloseHandle(h);
    h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
  }
  DWORD written;
  WriteFile(h, line, n, &written, nullptr);
  CloseHandle(h);
}

bool ReadAll(HANDLE h, void *buf, DWORD len) {
  auto *p = static_cast<uint8_t *>(buf);
  while (len) {
    DWORD got = 0;
    if (!ReadFile(h, p, len, &got, nullptr) || !got) return false;
    p += got;
    len -= got;
  }
  return true;
}

bool WriteAll(HANDLE h, const void *buf, DWORD len) {
  auto *p = static_cast<const uint8_t *>(buf);
  while (len) {
    DWORD put = 0;
    if (!WriteFile(h, p, len, &put, nullptr) || !put) return false;
    p += put;
    len -= put;
  }
  return true;
}

bool WriteText(HANDLE h, const std::string &s) { return WriteAll(h, s.data(), static_cast<DWORD>(s.size())); }

std::string Narrow(const std::wstring &w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
  return s;
}

std::string RandomKey() {
  uint8_t bytes[32];
  BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  static const char *hex = "0123456789abcdef";
  std::string s;
  for (uint8_t b : bytes) {
    s += hex[b >> 4];
    s += hex[b & 15];
  }
  return s;
}

bool SameText(const std::string &a, const std::string &b) {
  if (a.size() != b.size()) return false;
  unsigned diff = 0;
  for (size_t i = 0; i < a.size(); i++) diff |= static_cast<unsigned>(a[i] ^ b[i]);
  return diff == 0;
}

HANDLE CreatePipeInstance(const wchar_t *name, DWORD bufferSize) {
  SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, FALSE};
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kPipeSddl, SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr)) {
    return INVALID_HANDLE_VALUE;
  }
  HANDLE pipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                 PIPE_UNLIMITED_INSTANCES, bufferSize, bufferSize, 0, &sa);
  LocalFree(sa.lpSecurityDescriptor);
  return pipe;
}

bool EnablePrivilege(const wchar_t *name) {
  HANDLE token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
  TOKEN_PRIVILEGES tp = {};
  tp.PrivilegeCount = 1;
  tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  bool ok = LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid) &&
            AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
  CloseHandle(token);
  return ok;
}

// ───────────────────────────── agent ─────────────────────────────

std::atomic<int> agentClients{0};
std::atomic<ULONGLONG> agentIdleSince{0};

std::wstring DesktopName(HDESK desk) {
  wchar_t name[256] = {};
  DWORD needed = 0;
  GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name) - sizeof(wchar_t), &needed);
  return name;
}

}  // namespace

// Moves the calling thread to the input desktop (normal or secure) when it
// changed. Called before each capture (re)start and each injection.
void pdcSyncDesktop() {
  thread_local std::wstring current;
  HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
  if (!desk) return;
  std::wstring name = DesktopName(desk);
  if (name == current) {
    CloseDesktop(desk);
    return;
  }
  if (SetThreadDesktop(desk)) {
    Log("[agent] thread %lu on desktop %s", GetCurrentThreadId(), Narrow(name).c_str());
    current = name;  // the thread keeps using it: not closed
  } else {
    CloseDesktop(desk);
  }
}

namespace {

void AgentClient(HANDLE pipe, std::string key) {
  agentClients++;
  char given[64];
  uint8_t ok = 1;
  if (!ReadAll(pipe, given, sizeof(given)) || !SameText(std::string(given, sizeof(given)), key) || !WriteAll(pipe, &ok, 1)) {
    Log("[agent] client refused (wrong key)");
  } else {
    void *cap = nullptr;
    std::vector<uint8_t> frame;
    std::vector<uint8_t> payload;
    char err[256];
    for (;;) {
      uint32_t header[2];
      if (!ReadAll(pipe, header, sizeof(header))) break;
      uint32_t type = header[0], len = header[1];
      if (len > 16 * 1024 * 1024) break;
      payload.resize(len);
      if (len && !ReadAll(pipe, payload.data(), len)) break;
      auto reply = [&](const void *data, uint32_t n, const void *more = nullptr, uint32_t moreLen = 0) {
        uint32_t h[2] = {type, n + moreLen};
        return WriteAll(pipe, h, sizeof(h)) && (!n || WriteAll(pipe, data, n)) && (!moreLen || WriteAll(pipe, more, moreLen));
      };
      if (type == 1) {
        UINT count = len / sizeof(INPUT);
        if (count && count <= 1000 && len % sizeof(INPUT) == 0) {
          pdcSyncDesktop();
          SendInput(count, reinterpret_cast<INPUT *>(payload.data()), sizeof(INPUT));
        }
      } else if (type == 2 && len >= 20) {
        int32_t a[5];
        memcpy(a, payload.data(), sizeof(a));
        if (cap) pdcClose(cap);
        err[0] = 0;
        cap = pdcOpen(a[0], a[1], a[2], a[3], a[4], err, sizeof(err));
        int32_t out[3] = {cap ? 1 : 0, cap ? pdcWidth(cap) : 0, cap ? pdcHeight(cap) : 0};
        if (cap) frame.resize(static_cast<size_t>(out[1]) * out[2] * 4);
        Log("[agent] capture %dx%d at (%d, %d): %s", a[2], a[3], a[0], a[1], cap ? "ok" : err);
        if (!reply(out, sizeof(out), err, cap ? 0 : static_cast<uint32_t>(strlen(err)))) break;
      } else if (type == 3 && len >= 4) {
        int32_t timeout;
        memcpy(&timeout, payload.data(), 4);
        int32_t res = -1;
        err[0] = 0;
        if (cap) res = pdcNext(cap, timeout, frame.data(), static_cast<int>(frame.size()), err, sizeof(err));
        else snprintf(err, sizeof(err), "no capture open");
        bool sent = res == 1   ? reply(&res, 4, frame.data(), static_cast<uint32_t>(frame.size()))
                    : res == 0 ? reply(&res, 4)
                               : reply(&res, 4, err, static_cast<uint32_t>(strlen(err)));
        if (!sent) break;
      } else if (type == 4) {
        if (cap) pdcClose(cap);
        cap = nullptr;
      } else if (type == 5) {
        HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        std::string name = desk ? Narrow(DesktopName(desk)) : "";
        if (desk) CloseDesktop(desk);
        if (!reply(name.data(), static_cast<uint32_t>(name.size()))) break;
      }
    }
    if (cap) pdcClose(cap);
  }
  FlushFileBuffers(pipe);
  DisconnectNamedPipe(pipe);
  CloseHandle(pipe);
  if (--agentClients == 0) agentIdleSince = GetTickCount64();
}

int RunAgent() {
  // The key comes from the service, on standard input.
  char key[65] = {};
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
  if (!ReadAll(in, key, 64)) return 2;
  DWORD session = 0;
  ProcessIdToSessionId(GetCurrentProcessId(), &session);
  wchar_t name[64];
  swprintf(name, ARRAYSIZE(name), L"\\\\.\\pipe\\PairDeskAgent-%lu", session);
  Log("[agent] started in session %lu", session);
  agentIdleSince = GetTickCount64();
  std::thread([] {
    // Leaves when nobody used it for a minute (the service starts it again).
    for (;;) {
      Sleep(5000);
      if (agentClients == 0 && GetTickCount64() - agentIdleSince > 60000) {
        Log("[agent] idle: exiting");
        ExitProcess(0);
      }
    }
  }).detach();
  for (;;) {
    HANDLE pipe = CreatePipeInstance(name, 1024 * 1024);
    if (pipe == INVALID_HANDLE_VALUE) {
      Log("[agent] CreateNamedPipe failed (%lu)", GetLastError());
      return 1;
    }
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      continue;
    }
    std::thread(AgentClient, pipe, std::string(key, 64)).detach();
  }
}

// ───────────────────────────── service ─────────────────────────────

SERVICE_STATUS_HANDLE statusHandle = nullptr;
SERVICE_STATUS status = {SERVICE_WIN32_OWN_PROCESS, SERVICE_START_PENDING, 0, NO_ERROR, 0, 0, 3000};
HANDLE stopEvent = nullptr;
std::atomic<bool> stopping{false};
HANDLE agentJob = nullptr;

struct Agent {
  HANDLE process = nullptr;
  std::string key;
};
std::map<DWORD, Agent> agents;  // by session
std::mutex agentsMutex;

void SetState(DWORD state) {
  status.dwCurrentState = state;
  status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
  SetServiceStatus(statusHandle, &status);
}

// The PairDesk.exe files allowed to use the service (registered by --install).
bool ClientAllowed(const std::wstring &image) {
  HKEY key;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kClientsKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
  bool allowed = false;
  for (DWORD i = 0;; i++) {
    wchar_t name[MAX_PATH * 2];
    DWORD len = ARRAYSIZE(name);
    if (RegEnumValueW(key, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
    if (_wcsicmp(FullPath(name).c_str(), image.c_str()) == 0) {
      allowed = true;
      break;
    }
  }
  RegCloseKey(key);
  return allowed;
}

// A primary SYSTEM token for a process started in `session`.
HANDLE SystemToken(DWORD session, std::string &error) {
  EnablePrivilege(SE_TCB_NAME);
  EnablePrivilege(SE_ASSIGNPRIMARYTOKEN_NAME);
  EnablePrivilege(SE_INCREASE_QUOTA_NAME);
  HANDLE own = nullptr, token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &own) ||
      !DuplicateTokenEx(own, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary, &token)) {
    error = "token";
    if (own) CloseHandle(own);
    return nullptr;
  }
  CloseHandle(own);
  if (!SetTokenInformation(token, TokenSessionId, &session, sizeof(session))) {
    error = "session " + std::to_string(GetLastError());
    CloseHandle(token);
    return nullptr;
  }
  return token;
}

bool StartAgent(DWORD session, Agent &agent, std::string &error) {
  HANDLE token = SystemToken(session, error);
  if (!token) return false;
  SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
  HANDLE readEnd, writeEnd;
  if (!CreatePipe(&readEnd, &writeEnd, &sa, 0)) {
    CloseHandle(token);
    error = "pipe";
    return false;
  }
  SetHandleInformation(writeEnd, HANDLE_FLAG_INHERIT, 0);
  std::wstring exe = ExePath();
  std::wstring cmd = L"\"" + exe + L"\" --agent";
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  wchar_t desktop[] = L"winsta0\\default";
  si.lpDesktop = desktop;
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = readEnd;
  PROCESS_INFORMATION pi = {};
  BOOL ok = CreateProcessAsUserW(token, exe.c_str(), &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                 DirOf(exe).c_str(), &si, &pi);
  DWORD lastError = GetLastError();
  CloseHandle(readEnd);
  CloseHandle(token);
  if (!ok) {
    CloseHandle(writeEnd);
    error = "CreateProcessAsUser " + std::to_string(lastError);
    return false;
  }
  if (agentJob) AssignProcessToJobObject(agentJob, pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  agent.key = RandomKey();
  WriteAll(writeEnd, agent.key.data(), 64);
  CloseHandle(writeEnd);
  agent.process = pi.hProcess;
  // Ready once its pipe exists.
  wchar_t name[64];
  swprintf(name, ARRAYSIZE(name), L"\\\\.\\pipe\\PairDeskAgent-%lu", session);
  for (int i = 0; i < 50; i++) {
    if (WaitNamedPipeW(name, 100) || GetLastError() == ERROR_SEM_TIMEOUT) return true;
    if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
    Sleep(100);
  }
  error = "agent did not start";
  return false;
}

// ───────────────────────────── system host ─────────────────────────────

std::mutex hostMutex;
HANDLE hostProcess = nullptr;
HANDLE hostJob = nullptr;  // the whole PairDesk process tree
DWORD hostSession = 0;
std::atomic<bool> hostBusy{false};
std::atomic<ULONGLONG> userSeenAt{0};
ULONGLONG serviceStartedAt = 0;

std::wstring SystemHostDir() {
  wchar_t dir[MAX_PATH];
  if (!GetEnvironmentVariableW(L"ProgramData", dir, MAX_PATH)) return L"";
  return std::wstring(dir) + L"\\PairDesk\\system-host";
}

bool HostRunning() { return hostProcess && WaitForSingleObject(hostProcess, 0) == WAIT_TIMEOUT; }

void StopHost(const char *why) {
  if (!hostProcess) return;
  if (HostRunning()) Log("[service] system host stopped (%s)", why);
  if (hostJob) {
    TerminateJobObject(hostJob, 0);
    CloseHandle(hostJob);
    hostJob = nullptr;
  }
  TerminateProcess(hostProcess, 0);
  CloseHandle(hostProcess);
  hostProcess = nullptr;
  hostBusy = false;
}

// The PairDesk.exe to run as the system host (recorded with the configuration).
std::wstring HostExe() {
  HKEY key;
  wchar_t buf[MAX_PATH * 2] = {};
  DWORD size = sizeof(buf) - sizeof(wchar_t);
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kRegKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return L"";
  LONG r = RegQueryValueExW(key, L"SystemHostExe", nullptr, nullptr, reinterpret_cast<BYTE *>(buf), &size);
  RegCloseKey(key);
  return r == ERROR_SUCCESS ? std::wstring(buf) : L"";
}

void StartHost(DWORD session) {
  std::wstring exe = HostExe();
  std::wstring dir = SystemHostDir();
  if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return;
  std::string error;
  HANDLE token = SystemToken(session, error);
  if (!token) {
    Log("[service] system host: %s", error.c_str());
    return;
  }
  std::wstring cmd = L"\"" + exe + L"\" --pairdesk-system-host --hidden --no-sandbox \"--pairdesk-profile=" + dir + L"\\profile\"";
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  wchar_t desktop[] = L"winsta0\\default";
  si.lpDesktop = desktop;
  PROCESS_INFORMATION pi = {};
  BOOL ok = CreateProcessAsUserW(token, exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP, nullptr,
                                 DirOf(exe).c_str(), &si, &pi);
  DWORD lastError = GetLastError();
  CloseHandle(token);
  if (!ok) {
    Log("[service] system host: CreateProcessAsUser failed (%lu)", lastError);
    return;
  }
  hostJob = CreateJobObjectW(nullptr, nullptr);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(hostJob, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
  AssignProcessToJobObject(hostJob, pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);
  hostProcess = pi.hProcess;
  hostSession = session;
  hostBusy = false;
  Log("[service] system host started in session %lu", session);
}

// Every few seconds: the system host runs while the user's PairDesk does not.
void HostMonitor() {
  while (!stopping) {
    Sleep(3000);
    std::lock_guard<std::mutex> lock(hostMutex);
    bool configured = !HostExe().empty() && GetFileAttributesW((SystemHostDir() + L"\\config.json").c_str()) != INVALID_FILE_ATTRIBUTES;
    ULONGLONG now = GetTickCount64();
    // Right after Windows started, the user's PairDesk gets some time first.
    bool userAway = now - userSeenAt > 25000 && now - serviceStartedAt > 30000;
    DWORD console = WTSGetActiveConsoleSessionId();
    if (!configured) {
      StopHost("not configured");
    } else if (HostRunning()) {
      if (!hostBusy && console != 0xFFFFFFFF && console != hostSession) StopHost("console session changed");
    } else if (userAway && console != 0xFFFFFFFF) {
      StartHost(console);
    }
  }
}

bool UnderProgramFiles(const std::wstring &path) {
  wchar_t pf[MAX_PATH];
  if (!GetEnvironmentVariableW(L"ProgramW6432", pf, MAX_PATH) && !GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) return false;
  std::wstring prefix = FullPath(pf) + L"\\";
  return path.size() > prefix.size() && _wcsnicmp(path.c_str(), prefix.c_str(), prefix.size()) == 0;
}

std::string SaveHostConfig(const std::string &json, const std::wstring &client) {
  // The service runs this PairDesk.exe as SYSTEM: only from Program Files,
  // which only administrators can change.
  if (!UnderProgramFiles(client)) return "err install PairDesk for all users (Program Files) first";
  if (json.size() < 2 || json.size() > 16384 || json[0] != '{') return "err bad configuration";
  std::wstring dir = SystemHostDir();
  SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, FALSE};
  // SYSTEM and administrators only: it holds the password (derived).
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr)) {
    return "err security";
  }
  std::wstring parent = DirOf(dir);
  CreateDirectoryW(parent.c_str(), nullptr);
  if (!CreateDirectoryW(dir.c_str(), &sa)) SetFileSecurityW(dir.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sa.lpSecurityDescriptor);
  HANDLE f = CreateFileW((dir + L"\\config.json").c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, 0, nullptr);
  LocalFree(sa.lpSecurityDescriptor);
  if (f == INVALID_HANDLE_VALUE) return "err cannot write the configuration";
  bool ok = WriteAll(f, json.data(), static_cast<DWORD>(json.size()));
  CloseHandle(f);
  HKEY key;
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
    RegSetValueExW(key, L"SystemHostExe", 0, REG_SZ, reinterpret_cast<const BYTE *>(client.c_str()), static_cast<DWORD>((client.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
  }
  return ok ? "ok" : "err cannot write the configuration";
}

void RemoveHostConfig() {
  std::wstring dir = SystemHostDir();
  DeleteFileW((dir + L"\\config.json").c_str());
  HKEY key;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kRegKey, 0, KEY_WRITE, &key) == ERROR_SUCCESS) {
    RegDeleteValueW(key, L"SystemHostExe");
    RegCloseKey(key);
  }
}

void ServiceClient(HANDLE pipe) {
  ULONG pid = 0;
  DWORD session = 0;
  std::wstring image;
  if (GetNamedPipeClientProcessId(pipe, &pid) && ProcessIdToSessionId(pid, &session)) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process) {
      wchar_t buf[MAX_PATH * 2];
      DWORD len = ARRAYSIZE(buf);
      if (QueryFullProcessImageNameW(process, 0, buf, &len)) image = FullPath(std::wstring(buf, len));
      CloseHandle(process);
    }
  }
  std::string command;
  char chunk[4096];
  for (;;) {
    DWORD got = 0;
    if (!ReadFile(pipe, chunk, sizeof(chunk), &got, nullptr) || !got) break;
    command.append(chunk, got);
    if (command.find('\n') != std::string::npos || command.size() > 32768) break;
  }
  if (command.find('\n') != std::string::npos) command.resize(command.find('\n'));
  while (!command.empty() && command.back() == '\r') command.pop_back();
  std::string verb = command.substr(0, command.find(' '));
  std::string arg = command.size() > verb.size() ? command.substr(verb.size() + 1) : "";
  std::string answer;
  if (verb == "ping") {
    answer = "ok " PDS_VERSION;
  } else if (image.empty() || !ClientAllowed(image)) {
    Log("[service] refused %s from %s", verb.c_str(), Narrow(image).c_str());
    answer = "err not allowed";
  } else if (verb == "agent") {
    std::lock_guard<std::mutex> lock(agentsMutex);
    Agent &agent = agents[session];
    std::string error;
    if (agent.process && WaitForSingleObject(agent.process, 0) == WAIT_TIMEOUT) {
      answer = "ok";
    } else {
      if (agent.process) CloseHandle(agent.process);
      agent = Agent();
      answer = StartAgent(session, agent, error) ? "ok" : "err " + error;
      Log("[service] agent for session %lu: %s", session, answer.c_str());
    }
    if (answer == "ok") answer += " \\\\.\\pipe\\PairDeskAgent-" + std::to_string(session) + " " + agent.key;
  } else if (verb == "sas") {
    // Ctrl+Alt+Del, which no injected key press can produce.
    typedef VOID(WINAPI * SendSasFn)(BOOL);
    HMODULE sas = LoadLibraryW(L"sas.dll");
    auto fn = sas ? reinterpret_cast<SendSasFn>(GetProcAddress(sas, "SendSAS")) : nullptr;
    if (fn) fn(FALSE);
    answer = fn ? "ok" : "err no SendSAS";
    Log("[service] Ctrl+Alt+Del: %s", answer.c_str());
  } else if (verb == "system-host-config") {
    std::lock_guard<std::mutex> lock(hostMutex);
    answer = SaveHostConfig(arg, image);
    Log("[service] access before logon enabled: %s", answer.c_str());
  } else if (verb == "system-host-off") {
    std::lock_guard<std::mutex> lock(hostMutex);
    RemoveHostConfig();
    StopHost("turned off");
    answer = "ok";
    Log("[service] access before logon turned off");
  } else if (verb == "user-online") {
    std::lock_guard<std::mutex> lock(hostMutex);
    userSeenAt = GetTickCount64();
    if (HostRunning() && hostBusy) {
      answer = "ok wait";
    } else {
      StopHost("the user's PairDesk is running");
      answer = "ok go";
    }
  } else if (verb == "user-offline") {
    userSeenAt = 0;
    answer = "ok";
  } else if (verb == "host-busy") {
    hostBusy = arg == "1";
    answer = "ok";
  } else {
    answer = "err unknown command";
  }
  WriteText(pipe, answer + "\n");
  FlushFileBuffers(pipe);
  DisconnectNamedPipe(pipe);
  CloseHandle(pipe);
}

void ServiceLoop() {
  while (!stopping) {
    HANDLE pipe = CreatePipeInstance(kServicePipe, 4096);
    if (pipe == INVALID_HANDLE_VALUE) {
      Log("[service] CreateNamedPipe failed (%lu)", GetLastError());
      Sleep(1000);
      continue;
    }
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      continue;
    }
    if (stopping) {
      CloseHandle(pipe);
      break;
    }
    std::thread(ServiceClient, pipe).detach();
  }
}

DWORD WINAPI ControlHandler(DWORD control, DWORD, void *, void *) {
  if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
    SetState(SERVICE_STOP_PENDING);
    SetEvent(stopEvent);
  }
  return NO_ERROR;
}

void WINAPI ServiceMain(DWORD, wchar_t **) {
  statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ControlHandler, nullptr);
  if (!statusHandle) return;
  stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  // Agents end with the service.
  agentJob = CreateJobObjectW(nullptr, nullptr);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(agentJob, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
  SetState(SERVICE_RUNNING);
  Log("[service] running (version " PDS_VERSION ")");
  serviceStartedAt = GetTickCount64();
  std::thread loop(ServiceLoop);
  std::thread monitor(HostMonitor);
  WaitForSingleObject(stopEvent, INFINITE);
  stopping = true;
  monitor.join();
  {
    std::lock_guard<std::mutex> lock(hostMutex);
    StopHost("service stopped");
  }
  // Unblocks ConnectNamedPipe.
  HANDLE wake = CreateFileW(kServicePipe, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  if (wake != INVALID_HANDLE_VALUE) CloseHandle(wake);
  loop.join();
  CloseHandle(agentJob);
  Log("[service] stopped");
  SetState(SERVICE_STOPPED);
}

// ───────────────────────────── install ─────────────────────────────

bool StopAndDelete(SC_HANDLE scm) {
  SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
  if (!svc) return GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST;
  SERVICE_STATUS st;
  ControlService(svc, SERVICE_CONTROL_STOP, &st);
  for (int i = 0; i < 100 && QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED; i++) Sleep(100);
  bool ok = DeleteService(svc) || GetLastError() == ERROR_SERVICE_MARKED_FOR_DELETE;
  CloseServiceHandle(svc);
  // The service must be really gone before it is created again.
  for (int i = 0; i < 50; i++) {
    SC_HANDLE again = OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS);
    if (!again) break;
    CloseServiceHandle(again);
    Sleep(100);
  }
  return ok;
}

int Install(const std::wstring &client) {
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (!scm) {
    fprintf(stderr, "administrator rights needed\n");
    return 5;
  }
  StopAndDelete(scm);
  // The service runs from Program Files (only administrators can change it).
  wchar_t pf[MAX_PATH];
  if (!GetEnvironmentVariableW(L"ProgramW6432", pf, MAX_PATH) && !GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) return 3;
  std::wstring dir = std::wstring(pf) + L"\\PairDesk Service";
  std::wstring target = dir + L"\\PairDeskService.exe";
  CreateDirectoryW(dir.c_str(), nullptr);
  if (_wcsicmp(FullPath(ExePath()).c_str(), FullPath(target).c_str()) != 0 && !CopyFileW(ExePath().c_str(), target.c_str(), FALSE)) {
    fprintf(stderr, "copy failed (%lu)\n", GetLastError());
    CloseServiceHandle(scm);
    return 4;
  }
  std::wstring bin = L"\"" + target + L"\" --service";
  SC_HANDLE svc = CreateServiceW(scm, kServiceName, L"PairDesk Service", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                                 SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
  if (!svc) {
    fprintf(stderr, "CreateService failed (%lu)\n", GetLastError());
    CloseServiceHandle(scm);
    return 6;
  }
  wchar_t desc[] = L"Lets PairDesk control windows run as administrator and the secure desktop (UAC prompts, lock screen) during a remote session.";
  SERVICE_DESCRIPTIONW sd = {desc};
  ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &sd);
  SC_ACTION actions[3] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 30000}};
  SERVICE_FAILURE_ACTIONSW fa = {86400, nullptr, nullptr, 3, actions};
  ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
  HKEY key;
  if (!client.empty() && RegCreateKeyExW(HKEY_LOCAL_MACHINE, kClientsKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
    DWORD one = 1;
    std::wstring path = FullPath(client);
    RegSetValueExW(key, path.c_str(), 0, REG_DWORD, reinterpret_cast<BYTE *>(&one), sizeof(one));
    RegCloseKey(key);
  }
  // Ctrl+Alt+Del from a service (SendSAS) needs this policy; set only if
  // nobody did, and remembered so that --uninstall restores it.
  if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kPolicyKey, 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
    DWORD value = 0, size = sizeof(value);
    if (RegQueryValueExW(key, L"SoftwareSASGeneration", nullptr, nullptr, reinterpret_cast<BYTE *>(&value), &size) != ERROR_SUCCESS || value == 0) {
      DWORD services = 1;
      RegSetValueExW(key, L"SoftwareSASGeneration", 0, REG_DWORD, reinterpret_cast<BYTE *>(&services), sizeof(services));
      HKEY own;
      if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &own, nullptr) == ERROR_SUCCESS) {
        DWORD one = 1;
        RegSetValueExW(own, L"SasPolicySet", 0, REG_DWORD, reinterpret_cast<BYTE *>(&one), sizeof(one));
        RegCloseKey(own);
      }
    }
    RegCloseKey(key);
  }
  bool started = StartServiceW(svc, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
  CloseServiceHandle(svc);
  CloseServiceHandle(scm);
  printf("PairDesk Service installed%s\n", started ? " and started" : " (not started)");
  return started ? 0 : 7;
}

int Uninstall() {
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (!scm) {
    fprintf(stderr, "administrator rights needed\n");
    return 5;
  }
  bool ok = StopAndDelete(scm);
  CloseServiceHandle(scm);
  HKEY key;
  DWORD set = 0, size = sizeof(set);
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kRegKey, 0, KEY_READ, &key) == ERROR_SUCCESS) {
    RegQueryValueExW(key, L"SasPolicySet", nullptr, nullptr, reinterpret_cast<BYTE *>(&set), &size);
    RegCloseKey(key);
  }
  if (set && RegOpenKeyExW(HKEY_LOCAL_MACHINE, kPolicyKey, 0, KEY_WRITE, &key) == ERROR_SUCCESS) {
    RegDeleteValueW(key, L"SoftwareSASGeneration");
    RegCloseKey(key);
  }
  RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\PairDesk\\Service");
  RemoveHostConfig();
  // The copy in Program Files goes once the process is gone.
  wchar_t pf[MAX_PATH];
  if (GetEnvironmentVariableW(L"ProgramW6432", pf, MAX_PATH) || GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) {
    std::wstring dir = std::wstring(pf) + L"\\PairDesk Service";
    std::wstring target = dir + L"\\PairDeskService.exe";
    if (_wcsicmp(FullPath(ExePath()).c_str(), FullPath(target).c_str()) == 0) {
      MoveFileExW(target.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    } else {
      for (int i = 0; i < 20 && !DeleteFileW(target.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND; i++) Sleep(250);
      RemoveDirectoryW(dir.c_str());
    }
  }
  printf("PairDesk Service %s\n", ok ? "removed" : "could not be removed");
  return ok ? 0 : 8;
}

}  // namespace

int wmain(int argc, wchar_t **argv) {
  std::wstring mode = argc > 1 ? argv[1] : L"";
  if (mode == L"--service") {
    wchar_t name[] = L"PairDesk";
    SERVICE_TABLE_ENTRYW table[] = {{name, ServiceMain}, {nullptr, nullptr}};
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
  }
  if (mode == L"--agent") return RunAgent();
  if (mode == L"--install") {
    std::wstring client;
    for (int i = 2; i + 1 < argc; i++)
      if (std::wstring(argv[i]) == L"--client") client = argv[i + 1];
    return Install(client);
  }
  if (mode == L"--uninstall") return Uninstall();
  if (mode == L"--version") {
    printf("%s\n", PDS_VERSION);
    return 0;
  }
  fprintf(stderr, "usage: PairDeskService.exe --install [--client <PairDesk.exe>] | --uninstall | --version\n");
  return 2;
}

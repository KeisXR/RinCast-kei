// RinCast Helper: an optional Windows service that lets the headset control windows that
// run as administrator (Task Manager, installers) and, later, the secure desktop.
//
// RinCast Streamer runs as the desktop user without elevation, so Windows keeps its
// SendInput away from elevated windows (UIPI) and from the secure desktop. The service runs
// as LocalSystem and starts an agent, also as SYSTEM, in the console session. The agent
// follows whichever desktop has the input and injects there what the streamer sends it over
// a named pipe (pc/common/helper_protocol.h).
//
//   RinCast Helper.exe --install     registers and starts the service (needs administrator)
//   RinCast Helper.exe --uninstall   stops and removes it (needs administrator)
//   RinCast Helper.exe --service     the service; Windows starts it
//   RinCast Helper.exe --agent       started by the service in the console session
//
// Exit codes of --install and --uninstall: 0 done, 5 not elevated, 3 not in Program Files,
// anything else is the Win32 error that stopped it.

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <atomic>
#include <cstdarg>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

#include "helper_protocol.h"

namespace fs = std::filesystem;
using namespace rc::helper;

namespace {

constexpr int kExitNotElevated = 5;
constexpr int kExitNotProtectedFolder = 3;

void Log(const wchar_t* fmt, ...) {
    wchar_t buf[512];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, args);
    va_end(args);
    std::wstring line = L"[RinCast Helper] ";
    line += buf;
    line += L"\n";
    OutputDebugStringW(line.c_str());
}

fs::path SelfPath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

// The path Windows resolves a file to, through junctions and links, without "\\?\".
std::wstring FinalPath(const fs::path& path) {
    HANDLE f = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    std::wstring out(1024, L'\0');
    const DWORD n = GetFinalPathNameByHandleW(f, out.data(), DWORD(out.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(f);
    if (n == 0 || n >= out.size()) return {};
    out.resize(n);
    if (out.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\\\" + out.substr(8);
    if (out.rfind(L"\\\\?\\", 0) == 0) return out.substr(4);
    return out;
}

// Whether two paths are the same file on disk.
bool SameFile(const fs::path& a, const fs::path& b) {
    auto id = [](const fs::path& p, BY_HANDLE_FILE_INFORMATION& info) {
        HANDLE f = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return false;
        const bool ok = GetFileInformationByHandle(f, &info) != FALSE;
        CloseHandle(f);
        return ok;
    };
    BY_HANDLE_FILE_INFORMATION x{}, y{};
    return id(a, x) && id(b, y) && x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
           x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
}

bool IsElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e{};
    DWORD size = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &size) != FALSE;
    CloseHandle(token);
    return ok && e.TokenIsElevated;
}

bool EnablePrivilege(const wchar_t* name) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(token);
    return ok;
}

// ---- install / uninstall ----------------------------------------------------------------

// A service runs its file as SYSTEM, so the file has to be somewhere only administrators
// can change: Program Files. Anywhere else, whoever can write there would own the PC.
bool InProgramFiles(const std::wstring& finalPath) {
    PWSTR pf = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &pf))) return false;
    std::wstring root = FinalPath(pf);
    CoTaskMemFree(pf);
    if (root.empty()) return false;
    if (root.back() != L'\\') root += L'\\';
    return finalPath.size() > root.size() && _wcsnicmp(finalPath.c_str(), root.c_str(), root.size()) == 0;
}

bool WaitForState(SC_HANDLE svc, DWORD state, DWORD timeoutMs) {
    const ULONGLONG until = GetTickCount64() + timeoutMs;
    SERVICE_STATUS s{};
    while (QueryServiceStatus(svc, &s)) {
        if (s.dwCurrentState == state) return true;
        if (GetTickCount64() > until) return false;
        Sleep(200);
    }
    return false;
}

void StopService(SC_HANDLE svc) {
    SERVICE_STATUS s{};
    if (QueryServiceStatus(svc, &s) && s.dwCurrentState == SERVICE_STOPPED) return;
    ControlService(svc, SERVICE_CONTROL_STOP, &s);
    WaitForState(svc, SERVICE_STOPPED, 15'000);
}

int Install(bool anyLocation) {
    if (!IsElevated()) return kExitNotElevated;
    const std::wstring exe = FinalPath(SelfPath());
    if (exe.empty()) return int(GetLastError());
    if (!anyLocation && !InProgramFiles(exe)) {
        Log(L"%s is not in Program Files; not installing the service", exe.c_str());
        return kExitNotProtectedFolder;
    }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (!scm) return int(GetLastError());
    const std::wstring command = L"\"" + exe + L"\" --service";
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS);
    if (svc) {
        StopService(svc);  // it may run an older file from another folder
        if (!ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                  command.c_str(), nullptr, nullptr, nullptr, L"LocalSystem", L"", kServiceDisplayName)) {
            const int err = int(GetLastError());
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return err;
        }
    } else {
        svc = CreateServiceW(scm, kServiceName, kServiceDisplayName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, command.c_str(), nullptr, nullptr, nullptr,
                             nullptr /* LocalSystem */, nullptr);
        if (!svc) {
            const int err = int(GetLastError());
            CloseServiceHandle(scm);
            return err;
        }
    }
    std::wstring description =
        L"Lets RinCast headsets control apps that run as administrator. Remove it in RinCast Streamer under Headsets.";
    SERVICE_DESCRIPTIONW desc{description.data()};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
    SC_ACTION actions[3] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW failure{};
    failure.dwResetPeriod = 24 * 60 * 60;
    failure.cActions = 3;
    failure.lpsaActions = actions;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &failure);

    int result = 0;
    if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
        result = int(GetLastError());
    else if (!WaitForState(svc, SERVICE_RUNNING, 15'000))
        result = ERROR_SERVICE_REQUEST_TIMEOUT;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return result;
}

int Uninstall() {
    if (!IsElevated()) return kExitNotElevated;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return int(GetLastError());
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    int result = 0;
    if (svc) {
        StopService(svc);
        if (!DeleteService(svc) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE) result = int(GetLastError());
        CloseServiceHandle(svc);
    } else if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST) {
        result = int(GetLastError());
    }
    CloseServiceHandle(scm);
    return result;
}

// ---- service ------------------------------------------------------------------------------

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stopEvent = nullptr;
HANDLE g_wakeEvent = nullptr;
std::atomic<bool> g_restartAgent{false};

void ReportStatus(DWORD state) {
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwControlsAccepted =
        state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE : 0;
    g_status.dwWin32ExitCode = NO_ERROR;
    g_status.dwWaitHint = state == SERVICE_RUNNING || state == SERVICE_STOPPED ? 0 : 10'000;
    SetServiceStatus(g_statusHandle, &g_status);
}

DWORD WINAPI ServiceHandler(DWORD control, DWORD type, LPVOID /*data*/, LPVOID /*context*/) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            ReportStatus(SERVICE_STOP_PENDING);
            SetEvent(g_stopEvent);
            return NO_ERROR;
        case SERVICE_CONTROL_SESSIONCHANGE:
            // A sign-in or sign-out keeps the session but changes its user, whom the agent's
            // pipe lets in: start the agent again. Otherwise the console may have moved.
            if (type == WTS_SESSION_LOGON || type == WTS_SESSION_LOGOFF) g_restartAgent = true;
            SetEvent(g_wakeEvent);
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}

// Starts this program as the agent: SYSTEM, but in the given session, on its interactive
// window station. The job closes it when the service goes away.
HANDLE StartAgent(DWORD session, HANDLE job) {
    HANDLE self = nullptr, token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &self)) return nullptr;
    const BOOL dup = DuplicateTokenEx(self, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &token);
    CloseHandle(self);
    if (!dup) return nullptr;
    if (!SetTokenInformation(token, TokenSessionId, &session, sizeof(session))) {
        Log(L"SetTokenInformation(TokenSessionId) failed: %lu", GetLastError());
        CloseHandle(token);
        return nullptr;
    }
    const fs::path exe = SelfPath();
    std::wstring cmd = L"\"" + exe.wstring() + L"\" --agent";
    std::wstring desktop = L"winsta0\\default";
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = desktop.data();
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessAsUserW(token, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                         CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, exe.parent_path().c_str(), &si, &pi);
    CloseHandle(token);
    if (!ok) {
        Log(L"Starting the agent in session %lu failed: %lu", session, GetLastError());
        return nullptr;
    }
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    Log(L"Agent started in session %lu (pid %lu)", session, pi.dwProcessId);
    return pi.hProcess;
}

void StopAgent(HANDLE& agent) {
    if (!agent) return;
    TerminateProcess(agent, 0);
    WaitForSingleObject(agent, 5000);
    CloseHandle(agent);
    agent = nullptr;
}

// Keeps one agent running in whichever session has the console.
void SuperviseAgent() {
    EnablePrivilege(SE_TCB_NAME);
    EnablePrivilege(SE_ASSIGNPRIMARYTOKEN_NAME);
    EnablePrivilege(SE_INCREASE_QUOTA_NAME);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

    HANDLE agent = nullptr;
    DWORD agentSession = 0xFFFFFFFF;
    ULONGLONG lastStart = 0;
    for (;;) {
        const DWORD session = WTSGetActiveConsoleSessionId();
        const bool restart = g_restartAgent.exchange(false);
        if (agent && (restart || session != agentSession || WaitForSingleObject(agent, 0) == WAIT_OBJECT_0)) {
            StopAgent(agent);
            if (restart) lastStart = 0;  // straight away, not after the crash back-off
        }
        const ULONGLONG now = GetTickCount64();
        if (!agent && session != 0xFFFFFFFF && now - lastStart >= 2000) {
            lastStart = now;
            agent = StartAgent(session, job);
            agentSession = session;
        }
        HANDLE waits[3] = {g_stopEvent, g_wakeEvent, agent};
        const DWORD r = WaitForMultipleObjects(agent ? 3 : 2, waits, FALSE, 2000);
        if (r == WAIT_OBJECT_0) break;
    }
    StopAgent(agent);
    CloseHandle(job);
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceHandler, nullptr);
    if (!g_statusHandle) return;
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ReportStatus(SERVICE_RUNNING);
    SuperviseAgent();
    ReportStatus(SERVICE_STOPPED);
}

int RunService() {
    wchar_t name[] = L"RinCastHelper";
    SERVICE_TABLE_ENTRYW table[] = {{name, ServiceMain}, {nullptr, nullptr}};
    return StartServiceCtrlDispatcherW(table) ? 0 : int(GetLastError());
}

// ---- agent --------------------------------------------------------------------------------

HDESK g_desktop = nullptr;  // the desktop this thread was moved to, if any

std::wstring DesktopName(HDESK d) {
    wchar_t name[256] = {};
    DWORD needed = 0;
    if (!GetUserObjectInformationW(d, UOI_NAME, name, sizeof(name), &needed)) return {};
    return name;
}

// Input goes to the desktop that has it: "Default" normally, "Winlogon" while a UAC prompt,
// Ctrl+Alt+Del or the lock screen shows. SendInput only reaches the thread's own desktop.
void FollowInputDesktop() {
    HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!input) return;
    const std::wstring want = DesktopName(input);
    if (!want.empty() && _wcsicmp(want.c_str(), DesktopName(GetThreadDesktop(GetCurrentThreadId())).c_str()) != 0 &&
        SetThreadDesktop(input)) {
        Log(L"Input desktop is now %s", want.c_str());
        if (g_desktop) CloseDesktop(g_desktop);
        g_desktop = input;
        return;
    }
    CloseDesktop(input);
}

// The signed-in user of a session, as a string SID; empty at the sign-in screen.
std::wstring SessionUserSid(DWORD session) {
    HANDLE token = nullptr;
    if (!WTSQueryUserToken(session, &token)) return {};
    std::wstring out;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> buf(size);
    if (size && GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &s)) {
            out = s;
            LocalFree(s);
        }
    }
    CloseHandle(token);
    return out;
}

// Owned by SYSTEM (the streamer checks that before it sends anything). SYSTEM has full
// access; the session's user may only open it for writing: not create more instances.
HANDLE CreatePipe(const std::wstring& name, DWORD session) {
    std::wstring sddl = L"O:SYG:SYD:P(A;;GA;;;SY)";
    const std::wstring user = SessionUserSid(session);
    // FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE
    if (!user.empty()) sddl += L"(A;;0x120082;;;" + user + L")";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
        return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    // FIRST_PIPE_INSTANCE: if anyone else made a pipe with this name first, fail instead of
    // joining it.
    HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0,
                                   kPipeBufferBytes, 0, &sa);
    LocalFree(sd);
    return pipe;
}

// Only RinCast Streamer from the helper's own folder, in this session, may send input.
bool ClientAllowed(HANDLE pipe, DWORD session, const fs::path& streamer) {
    ULONG pid = 0, clientSession = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || !GetNamedPipeClientSessionId(pipe, &clientSession)) return false;
    if (clientSession != session) {
        Log(L"Refused a client from session %lu", clientSession);
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    std::wstring image(1024, L'\0');
    DWORD len = DWORD(image.size());
    const BOOL ok = QueryFullProcessImageNameW(process, 0, image.data(), &len);
    CloseHandle(process);
    if (!ok) return false;
    image.resize(len);
    if (!SameFile(image, streamer)) {
        Log(L"Refused a client that isn't RinCast Streamer: %s", image.c_str());
        return false;
    }
    return true;
}

bool ValidInputs(const INPUT* inputs, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i)
        if (inputs[i].type != INPUT_MOUSE && inputs[i].type != INPUT_KEYBOARD) return false;
    return true;
}

void Serve(HANDLE pipe) {
    std::vector<BYTE> buf(kPipeBufferBytes);
    for (;;) {
        DWORD n = 0;
        if (!ReadFile(pipe, buf.data(), DWORD(buf.size()), &n, nullptr)) {
            if (GetLastError() != ERROR_MORE_DATA) return;
            // Bigger than any valid message: read the rest of it and drop it.
            while (!ReadFile(pipe, buf.data(), DWORD(buf.size()), &n, nullptr))
                if (GetLastError() != ERROR_MORE_DATA) return;
            continue;
        }
        if (n < sizeof(HelperInputHeader)) continue;
        HelperInputHeader h{};
        memcpy(&h, buf.data(), sizeof(h));
        if (h.magic != kMagic || h.version != kVersion || h.count == 0 || h.count > kMaxInputs ||
            n != sizeof(h) + size_t(h.count) * sizeof(INPUT))
            continue;
        std::vector<INPUT> inputs(h.count);
        memcpy(inputs.data(), buf.data() + sizeof(h), h.count * sizeof(INPUT));
        if (!ValidInputs(inputs.data(), h.count)) continue;
        FollowInputDesktop();
        SendInput(h.count, inputs.data(), sizeof(INPUT));
    }
}

int RunAgent() {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const std::wstring name = PipeName(session);
    const fs::path streamer = SelfPath().parent_path() / kStreamerExeName;
    Log(L"Agent listening on %s", name.c_str());
    for (;;) {
        HANDLE pipe = CreatePipe(name, session);
        if (pipe == INVALID_HANDLE_VALUE) {
            Log(L"CreateNamedPipe failed: %lu", GetLastError());
            Sleep(2000);
            continue;
        }
        const BOOL connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (connected && ClientAllowed(pipe, session, streamer)) {
            Log(L"RinCast Streamer connected");
            Serve(pipe);
            Log(L"RinCast Streamer disconnected");
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
}

bool HasArg(int argc, wchar_t** argv, const wchar_t* arg) {
    for (int i = 1; i < argc; ++i)
        if (_wcsicmp(argv[i], arg) == 0) return true;
    return false;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int code = ERROR_INVALID_PARAMETER;
    if (HasArg(argc, argv, L"--service"))
        code = RunService();
    else if (HasArg(argc, argv, L"--agent"))
        code = RunAgent();
    else if (HasArg(argc, argv, L"--install"))
        code = Install(HasArg(argc, argv, L"--any-location"));  // --any-location: development builds only
    else if (HasArg(argc, argv, L"--uninstall"))
        code = Uninstall();
    LocalFree(argv);
    return code;
}

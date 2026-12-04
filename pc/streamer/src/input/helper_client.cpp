#include "helper_client.h"

#include <aclapi.h>

#include <mutex>
#include <vector>

#include "../util.h"
#include "rc/platform.h"
#include "helper_protocol.h"

namespace rcs::helper {

namespace {

std::mutex g_mutex;
HANDLE g_pipe = INVALID_HANDLE_VALUE;
HANDLE g_writeDone = nullptr;
ULONGLONG g_nextAttempt = 0;
constexpr ULONGLONG kRetryMs = 2000;
constexpr DWORD kWriteTimeoutMs = 250;

void CloseLocked() {
    if (g_pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
        RC_LOGI("RinCast Helper disconnected; injecting input directly");
    }
    g_nextAttempt = GetTickCount64() + kRetryMs;
}

// Anyone can create a pipe with this name, so only a pipe that SYSTEM owns is the helper:
// input sent to an impostor could carry what is typed into a UAC prompt.
bool OwnedBySystem(HANDLE pipe) {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &sd) !=
        ERROR_SUCCESS)
        return false;
    const bool system = owner && IsWellKnownSid(owner, WinLocalSystemSid);
    LocalFree(sd);
    return system;
}

bool ConnectLocked() {
    if (g_pipe != INVALID_HANDLE_VALUE) return true;
    if (GetTickCount64() < g_nextAttempt) return false;
    g_nextAttempt = GetTickCount64() + kRetryMs;
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    // Not GENERIC_WRITE: that includes creating pipe instances, which the helper doesn't grant.
    HANDLE pipe = CreateFileW(rc::helper::PipeName(session).c_str(), FILE_WRITE_DATA | READ_CONTROL | SYNCHRONIZE, 0,
                              nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                              nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return false;
    ULONG serverSession = 0;
    if (!OwnedBySystem(pipe) || !GetNamedPipeServerSessionId(pipe, &serverSession) || serverSession != session) {
        RC_LOGW("Ignoring a RinCast Helper pipe that isn't owned by SYSTEM in this session");
        CloseHandle(pipe);
        return false;
    }
    if (!g_writeDone) g_writeDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_pipe = pipe;
    RC_LOGI("RinCast Helper connected; input reaches administrator windows");
    return true;
}

bool WriteLocked(const void* data, DWORD size) {
    OVERLAPPED ov{};
    ResetEvent(g_writeDone);
    ov.hEvent = g_writeDone;
    DWORD written = 0;
    if (!WriteFile(g_pipe, data, size, nullptr, &ov)) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        // A stuck helper must not stall the headset's session thread.
        if (WaitForSingleObject(g_writeDone, kWriteTimeoutMs) != WAIT_OBJECT_0) {
            CancelIoEx(g_pipe, &ov);
            GetOverlappedResult(g_pipe, &ov, &written, TRUE);
            return false;
        }
    }
    return GetOverlappedResult(g_pipe, &ov, &written, FALSE) && written == size;
}

}  // namespace

bool SendInputs(const INPUT* inputs, uint32_t count) {
    if (count == 0) return true;
    if (count > rc::helper::kMaxInputs) return false;
    std::lock_guard lock(g_mutex);
    if (!ConnectLocked()) return false;
    std::vector<BYTE> msg(sizeof(rc::helper::HelperInputHeader) + size_t(count) * sizeof(INPUT));
    const rc::helper::HelperInputHeader h{rc::helper::kMagic, rc::helper::kVersion, count, 0};
    memcpy(msg.data(), &h, sizeof(h));
    memcpy(msg.data() + sizeof(h), inputs, size_t(count) * sizeof(INPUT));
    if (WriteLocked(msg.data(), DWORD(msg.size()))) return true;
    CloseLocked();
    return false;
}

std::filesystem::path HelperExe() { return ExePath().parent_path() / rc::helper::kExeName; }

Status Query() {
    Status s;
    std::error_code ec;
    s.available = std::filesystem::exists(HelperExe(), ec);
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE svc = OpenServiceW(scm, rc::helper::kServiceName, SERVICE_QUERY_STATUS)) {
            s.installed = true;
            SERVICE_STATUS st{};
            s.running = QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_RUNNING;
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    std::lock_guard lock(g_mutex);
    s.connected = g_pipe != INVALID_HANDLE_VALUE;
    return s;
}

}  // namespace rcs::helper

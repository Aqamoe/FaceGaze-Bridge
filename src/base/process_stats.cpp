#include "base/process_stats.hpp"

#include "base/clock.hpp"

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif

namespace fgb {
namespace {
#ifdef _WIN32
std::uint64_t filetime_ns(const FILETIME& time) noexcept {
    ULARGE_INTEGER value;
    value.LowPart  = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    return value.QuadPart * 100ULL; // FILETIME 单位 100 ns
}
#endif
} // namespace

ProcessStats ProcessSampler::sample() noexcept {
    ProcessStats stats;
#ifdef _WIN32
    const HANDLE process = ::GetCurrentProcess();

    PROCESS_MEMORY_COUNTERS memory{};
    if (::GetProcessMemoryInfo(process, &memory, sizeof(memory)) != FALSE) {
        stats.working_set_mb = static_cast<double>(memory.WorkingSetSize) / (1024.0 * 1024.0);
    }
    DWORD handles = 0;
    if (::GetProcessHandleCount(process, &handles) != FALSE) {
        stats.handles = handles;
    }

    FILETIME creation{}, exit{}, kernel{}, user{};
    if (::GetProcessTimes(process, &creation, &exit, &kernel, &user) != FALSE) {
        const std::uint64_t cpu_ns = filetime_ns(kernel) + filetime_ns(user);
        const std::uint64_t wall_ns = clock::now_ns();
        if (has_previous_ && wall_ns > last_wall_ns_) {
            const double cpu_delta  = static_cast<double>(cpu_ns - last_cpu_ns_);
            const double wall_delta = static_cast<double>(wall_ns - last_wall_ns_);
            stats.cpu_percent       = 100.0 * cpu_delta / wall_delta;
            if (stats.cpu_percent < 0.0) {
                stats.cpu_percent = 0.0;
            }
        }
        last_cpu_ns_  = cpu_ns;
        last_wall_ns_ = wall_ns;
        has_previous_ = true;
    }
#endif
    return stats;
}

bool process_running(const wchar_t* exe_name) noexcept {
#ifdef _WIN32
    if (exe_name == nullptr || exe_name[0] == L'\0') {
        return false;
    }
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found   = false;
    if (::Process32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (::_wcsicmp(entry.szExeFile, exe_name) == 0) {
                found = true;
                break;
            }
        } while (::Process32NextW(snapshot, &entry) != FALSE);
    }
    ::CloseHandle(snapshot);
    return found;
#else
    (void)exe_name;
    return false;
#endif
}

std::string process_identity(const wchar_t* exe_name) noexcept {
#ifdef _WIN32
    if (exe_name == nullptr || exe_name[0] == L'\0') {
        return {};
    }
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return {};
    }
    PROCESSENTRY32W entry{};
    entry.dwSize  = sizeof(entry);
    DWORD pid     = 0;
    if (::Process32FirstW(snapshot, &entry) != FALSE) {
        do {
            if (::_wcsicmp(entry.szExeFile, exe_name) == 0) {
                pid = entry.th32ProcessID;
                break;
            }
        } while (::Process32NextW(snapshot, &entry) != FALSE);
    }
    ::CloseHandle(snapshot);
    if (pid == 0) {
        return {};
    }
    std::string identity = std::to_string(pid);
    // 启动时间只有拿到进程句柄才能问；权限不够时至少还有 PID，
    // 调用方按“会话变了就重做”处理，宁可多导一次也不要永远不导。
    const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process != nullptr) {
        FILETIME creation{}, exit{}, kernel{}, user{};
        if (::GetProcessTimes(process, &creation, &exit, &kernel, &user) != FALSE) {
            identity += ":" + std::to_string(filetime_ns(creation));
        }
        ::CloseHandle(process);
    }
    return identity;
#else
    (void)exe_name;
    return {};
#endif
}

} // namespace fgb

#include "base/process_stats.hpp"

#include "base/clock.hpp"

#include <cwctype>
#include <mutex>
#include <unordered_map>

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

bool token_is_elevated(HANDLE token, bool& elevated) noexcept {
    TOKEN_ELEVATION info{};
    DWORD size = 0;
    if (::GetTokenInformation(token, TokenElevation, &info, sizeof(info), &size) == FALSE) {
        return false;
    }
    elevated = info.TokenIsElevated != 0;
    return true;
}

bool target_requires_higher_privilege(HANDLE target_process) noexcept {
    HANDLE target_token = nullptr;
    if (::OpenProcessToken(target_process, TOKEN_QUERY, &target_token) == FALSE) {
        return ::GetLastError() == ERROR_ACCESS_DENIED;
    }
    bool target_elevated = false;
    const bool got_target = token_is_elevated(target_token, target_elevated);
    ::CloseHandle(target_token);
    if (!got_target || !target_elevated) {
        return false;
    }

    HANDLE self_token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &self_token) == FALSE) {
        return false;
    }
    bool self_elevated = false;
    const bool got_self = token_is_elevated(self_token, self_elevated);
    ::CloseHandle(self_token);
    return got_self && !self_elevated;
}

constexpr std::uint64_t kProbeCacheTtlNs = 180'000'000ULL; // 180 ms：小于 200 ms 轮询周期，合并多模块重复快照

struct CachedProbe {
    std::uint64_t sampled_ns = 0;
    ProcessProbe probe{};
};

std::wstring lower_wide(const wchar_t* text) {
    std::wstring out;
    if (text == nullptr) {
        return out;
    }
    for (const wchar_t* p = text; *p != L'\0'; ++p) {
        out.push_back(static_cast<wchar_t>(std::towlower(*p)));
    }
    return out;
}

ProcessProbe probe_process_uncached(const wchar_t* exe_name) noexcept {
    ProcessProbe result;
    if (exe_name == nullptr || exe_name[0] == L'\0') {
        return result;
    }
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return result;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD pid    = 0;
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
        return result;
    }

    result.running  = true;
    result.pid      = static_cast<std::uint32_t>(pid);
    result.identity = std::to_string(pid);

    // 启动时间与权限只有拿到进程句柄才能问；跨权限被拒时绝不能硬连 OpenVR，
    // 否则在 Windows 上会直接触发 ACCESS_DENIED 并干扰 vrserver.exe 客户端状态。
    const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr) {
        result.access_denied = (::GetLastError() == ERROR_ACCESS_DENIED);
        return result;
    }

    result.access_denied = target_requires_higher_privilege(process);

    FILETIME creation{}, exit{}, kernel{}, user{};
    if (::GetProcessTimes(process, &creation, &exit, &kernel, &user) != FALSE) {
        const std::uint64_t created_ns = filetime_ns(creation);
        result.identity += ":" + std::to_string(created_ns);

        FILETIME now{};
        ::GetSystemTimeAsFileTime(&now);
        const std::uint64_t now_ns = filetime_ns(now);
        if (now_ns > created_ns) {
            result.age_ms = (now_ns - created_ns) / 1'000'000ULL;
        }
    }
    ::CloseHandle(process);
    return result;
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
    return probe_process(exe_name).running;
}

std::string process_identity(const wchar_t* exe_name) noexcept {
    return probe_process(exe_name).identity;
}

ProcessProbe probe_process(const wchar_t* exe_name) noexcept {
    ProcessProbe result;
#ifdef _WIN32
    if (exe_name == nullptr || exe_name[0] == L'\0') {
        return result;
    }
    try {
        static std::mutex cache_mutex;
        static std::unordered_map<std::wstring, CachedProbe> cache;

        const std::wstring key   = lower_wide(exe_name);
        const std::uint64_t now  = clock::now_ns();
        {
            std::lock_guard<std::mutex> lock(cache_mutex);
            const auto it = cache.find(key);
            if (it != cache.end() && now >= it->second.sampled_ns &&
                (now - it->second.sampled_ns) < kProbeCacheTtlNs) {
                ProcessProbe cached = it->second.probe;
                if (cached.running) {
                    cached.age_ms += (now - it->second.sampled_ns) / 1'000'000ULL;
                }
                return cached;
            }
        }

        result = probe_process_uncached(exe_name);
        {
            std::lock_guard<std::mutex> lock(cache_mutex);
            cache[key] = CachedProbe{clock::now_ns(), result};
        }
    } catch (...) {
        result = probe_process_uncached(exe_name);
    }
#else
    (void)exe_name;
#endif
    return result;
}

} // namespace fgb

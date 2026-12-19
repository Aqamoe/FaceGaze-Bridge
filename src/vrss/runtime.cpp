#include "vrss/runtime.hpp"

#include "base/json_value.hpp"
#include "base/log.hpp"
#include "base/paths.hpp"
#include "base/process_stats.hpp"
#include "openvr/client_runtime.hpp"
#include "openvr/steamvr.hpp"
#include "openvr/steamvr_watch.hpp"
#include "vrss/identity.hpp"
#include "vrss/paths.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <winreg.h>
#endif

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "openvr/openvr.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace fgb::vrss {
namespace {

#ifdef _WIN32

std::wstring to_wide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::wstring quote(const std::wstring& value) {
    return L"\"" + value + L"\"";
}

// 进程存在性判定只有一份（base/process_stats）：SteamVR 退出检测也用它，
// 两份实现迟早对"按名字还是按路径"给出不同答案。
using fgb::process_identity;
using fgb::process_running;

// 几何文件的"会话戳"：记录这份几何是在哪一轮 SteamVR 会话里导出的。
// 同一轮会话内头显不会变，命中戳就直接复用文件，不再起导出器（VR_Init 很贵）。
std::filesystem::path session_stamp_path(const std::filesystem::path& geometry) {
    std::filesystem::path stamp = geometry;
    stamp += ".session";
    return stamp;
}

bool token_is_admin() {
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
    PSID sid                            = nullptr;
    BOOL member                         = FALSE;
    if (!AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &sid)) {
        return false;
    }
    const BOOL ok = CheckTokenMembership(nullptr, sid, &member);
    FreeSid(sid);
    return ok && member;
}

bool run_capture(const std::filesystem::path& exe, const std::string& arguments, int timeout_ms,
                 int& exit_code, std::string& output) {
    exit_code = -1;
    output.clear();
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE read_pipe = nullptr, write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &security, 0)) {
        output = "无法创建进程输出管道";
        return false;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW startup{};
    startup.cb         = sizeof(startup);
    startup.dwFlags    = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_pipe;
    startup.hStdError  = write_pipe;

    PROCESS_INFORMATION process{};
    std::wstring command = quote(exe.wstring());
    if (!arguments.empty()) {
        command += L" " + to_wide(arguments);
    }
    const std::wstring directory = exe.parent_path().wstring();
    const BOOL created = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                       CREATE_NO_WINDOW, nullptr, directory.c_str(), &startup,
                                       &process);
    CloseHandle(write_pipe);
    if (!created) {
        CloseHandle(read_pipe);
        output = "无法启动 " + fgb::paths::to_utf8(exe.filename()) + "（错误码 " +
                 std::to_string(GetLastError()) + "）";
        return false;
    }

    const DWORD waited = WaitForSingleObject(process.hProcess, static_cast<DWORD>(timeout_ms));
    if (waited == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, 1);
        output += "\n（进程超时，已终止）";
    }
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    exit_code = static_cast<int>(code);

    char buffer[4096];
    DWORD available = 0;
    while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
        DWORD read = 0;
        const DWORD want = std::min<DWORD>(available, sizeof(buffer));
        if (!ReadFile(read_pipe, buffer, want, &read, nullptr) || read == 0) {
            break;
        }
        output.append(buffer, read);
    }
    CloseHandle(read_pipe);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return waited != WAIT_TIMEOUT;
}

std::string field_value(const std::string& text, const std::string& key) {
    const std::string prefix = key + "=";
    std::size_t at           = 0;
    while (at < text.size()) {
        const std::size_t end = text.find('\n', at);
        const std::string_view line{text.data() + at,
                                    (end == std::string::npos ? text.size() : end) - at};
        if (line.rfind(prefix, 0) == 0) {
            std::string value{line.substr(prefix.size())};
            if (!value.empty() && value.back() == '\r') {
                value.pop_back();
            }
            return value;
        }
        if (end == std::string::npos) {
            break;
        }
        at = end + 1;
    }
    return {};
}

bool contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(file)), {});
}

double mtime_age_seconds(const std::filesystem::path& path) {
    std::error_code error;
    const auto stamp = std::filesystem::last_write_time(path, error);
    if (error) {
        return -1.0;
    }
    const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::filesystem::file_time_type::clock::now() - stamp);
    return static_cast<double>(age.count()) / 1000.0;
}

// provider 的错误原文是英文的、面向开发者的；页面必须给可操作的中文原因。
// 只映射会影响"用户下一步做什么"的几条，其余原样返回（诊断包里仍有英文原文）。
std::string friendly_provider_error(std::string text) {
    if (text.empty()) {
        return text;
    }
    const auto has = [&text](const char* needle) { return text.find(needle) != std::string::npos; };
    if (has("Another generic VRSS provider")) {
        return "另一个通用 VRSS 提供程序（common_vrss_provider.exe）正在运行；请先结束它再启动注视路径";
    }
    if (has("Another Tuner provider owns")) {
        return "这个头显路由已被另一个 VRSS 提供程序占用（常见是上一轮的提权进程没退）；"
               "请在任务管理器结束 fgb-vrss-provider.exe 后重试";
    }
    if (has("existing provider event is inaccessible")) {
        return "上一轮的 VRSS 事件无法访问（权限残留）；请重启本软件，必要时重启系统后再试";
    }
    if (has("existing provider bridge")) {
        return "上一轮的 VRSS 桥仍存在且未允许热重连；请先正常关闭 VRChat，再启动注视路径";
    }
    if (has("retains the previous connection")) {
        return "NVIDIA 拒绝热重连：VRChat 仍持有上一轮连接。"
               "请先正常关闭 VRChat，启动注视路径，再重新打开 VRChat";
    }
    return text;
}

std::string contract_key(const std::filesystem::path& path) {
    const std::string body = read_text(path);
    const std::string api  = field_value(body, "api_sha256");
    const std::string umd  = field_value(body, "umd_sha256");
    if (api.size() < 12 || umd.size() < 12) {
        return {};
    }
    return api.substr(0, 12) + "-" + umd.substr(0, 12);
}

struct AreaResult {
    bool ok      = false;
    bool found   = false;
    float percent = 0.0f;
    std::string error;
};

AreaResult read_area_result() {
    AreaResult result;
    const std::string body = read_text(run_dir() / "vrss-area.txt");
    if (body.empty()) {
        result.error = "没有收到 NVIDIA profile 写入结果";
        return result;
    }
    result.ok      = field_value(body, "ok") == "1";
    result.found   = field_value(body, "found") == "1";
    result.error   = field_value(body, "error");
    const std::string area = field_value(body, "area");
    if (!area.empty()) {
        result.percent = static_cast<float>(std::atof(area.c_str()));
    }
    if (!result.ok && result.error.empty()) {
        result.error = "NVIDIA profile 写入失败";
    }
    return result;
}

struct CandidateIdentity {
    std::uint32_t vendor      = 0;
    std::uint32_t product     = 0;
    std::uint64_t fingerprint = 0;
    bool valid                = false;
};

// 与 third_party/vrss/provider/hmd_candidate_identity.h 保持同一份 FNV-1a 算法，
// 避免再起外部导出器子进程，又能得到完全一致的串流头显指纹。
CandidateIdentity derive_candidate_identity(const std::string& tracking_system,
                                            const std::string& serial) noexcept {
    if (tracking_system.empty() || serial.empty()) {
        return {};
    }
    std::uint64_t hash = 14695981039346656037ull;
    const auto add     = [&hash](unsigned char value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    for (unsigned char value : tracking_system) {
        add(value);
    }
    add(0);
    for (unsigned char value : serial) {
        add(value);
    }
    const std::uint16_t folded =
        static_cast<std::uint16_t>(hash ^ (hash >> 16) ^ (hash >> 32) ^ (hash >> 48));
    return {kSessionVendor, static_cast<std::uint32_t>(folded ? folded : 1), hash, true};
}

std::string read_hmd_string(vr::IVRSystem* vr_system, vr::ETrackedDeviceProperty prop) {
    std::array<char, 512> value{};
    vr::ETrackedPropertyError err = vr::TrackedProp_Success;
    const std::uint32_t len = vr_system->GetStringTrackedDeviceProperty(
        vr::k_unTrackedDeviceIndex_Hmd, prop, value.data(),
        static_cast<std::uint32_t>(value.size()), &err);
    if (err != vr::TrackedProp_Success || len < 2 || len > value.size() || value[len - 1] != '\0') {
        return {};
    }
    return std::string{value.data(), len - 1};
}

bool write_file_atomic(const std::filesystem::path& target, const std::string& content,
                       std::string& error) {
    std::filesystem::path tmp = target;
    tmp += ".tmp";
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file) {
            error = "无法写入临时文件：" + fgb::paths::to_utf8(tmp);
            return false;
        }
        file.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!file.good()) {
            error = "写入临时文件失败：" + fgb::paths::to_utf8(tmp);
            return false;
        }
    }
    if (::MoveFileExW(tmp.c_str(), target.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        error = "替换目标文件失败（错误码 " + std::to_string(::GetLastError()) + "）";
        return false;
    }
    return true;
}

#endif // _WIN32

} // namespace

std::filesystem::path Runtime::provider_exe() { return runtime_dir() / "fgb-vrss-provider.exe"; }

std::filesystem::path Runtime::exporter_exe() { return runtime_dir() / "fgb-export-geometry.exe"; }

bool Runtime::exporter_installed(std::string& error) const {
    error.clear();
#ifdef _WIN32
    if (steamvr::find_runtime_dir().empty()) {
        error = "未找到 SteamVR 运行库（请确认 SteamVR 已安装）";
        return false;
    }
    return true;
#else
    error = "VRSS 仅支持 Windows";
    return false;
#endif
}

bool Runtime::installed(std::string& error) const {
    error.clear();
    if (!std::filesystem::is_regular_file(provider_exe())) {
        error = "缺少 " + fgb::paths::to_utf8(provider_exe());
        return false;
    }
    return true;
}

bool Runtime::export_geometry(HmdGeometry& out, std::string& error) {
    return export_geometry_to(run_dir() / "geometry.txt", out, error, true, false);
}

bool Runtime::export_geometry_to(const std::filesystem::path& target, HmdGeometry& out,
                                 std::string& error, bool persistent_identity,
                                 bool require_warmup) {
#ifdef _WIN32
    error.clear();
    if (target.empty()) {
        error = "几何导出目标为空";
        return false;
    }

    const ProcessProbe vr_probe = probe_process(L"vrserver.exe");
    const steamvr::ServerConnectGate gate = steamvr::evaluate_server_gate(
        vr_probe.running, vr_probe.access_denied, vr_probe.age_ms,
        require_warmup ? steamvr::kSteamVrWarmupMs : 0);
    if (gate == steamvr::ServerConnectGate::NotRunning) {
        // 关键：SteamVR 没运行时不能调用 VR_Init——它会尝试拉起 SteamVR 并长时间阻塞。
        error = "SteamVR 未运行，请先启动 SteamVR 并连接头显";
        return false;
    }
    if (gate == steamvr::ServerConnectGate::AccessDenied) {
        error = "无法访问 vrserver.exe（权限不足：SteamVR 可能以管理员权限运行，请统一权限后再试）";
        return false;
    }
    if (gate == steamvr::ServerConnectGate::WarmingUp) {
        error = "SteamVR 正在启动初始化，等待就绪";
        return false;
    }

    if (target.has_parent_path()) {
        std::error_code dir_ec;
        std::filesystem::create_directories(target.parent_path(), dir_ec);
    }

    // 同一轮 SteamVR 会话内头显、IPD 都不会变：上次已经导过就直接读文件，
    // 复用主进程共享的 OpenVR 租约而不是另起 fgb-export-geometry.exe 子进程。
    const std::string session         = vr_probe.identity;
    const std::filesystem::path stamp = session_stamp_path(target);
    if (!session.empty() && read_text(stamp) == session) {
        std::string parse_error;
        if (load_geometry(target, out, parse_error)) {
            return true;
        }
    }

    const std::filesystem::path openvr_runtime = steamvr::find_runtime_dir();
    if (openvr_runtime.empty()) {
        error = "未找到 SteamVR 运行库（请确认 SteamVR 已安装）";
        return false;
    }

    steamvr::ClientLease lease;
    int init_error = 0;
    std::string init_detail;
    if (!steamvr::ClientRuntime::shared().acquire(
            steamvr::dll_path_for(openvr_runtime), vr::VRApplication_Background, lease,
            init_error, init_detail)) {
        error = init_detail.empty()
                    ? "OpenVR 几何导出失败（请确认 SteamVR 已启动并连接头显）"
                    : ("OpenVR 几何导出失败：" + init_detail);
        return false;
    }

    std::string serialized;
    {
        auto api = lease.lock_api();
        if (!api) {
            error = "OpenVR 运行时锁定失败";
            return false;
        }

        int iface_error = 0;
        auto* vr_system = static_cast<vr::IVRSystem*>(
            api.get_interface(vr::IVRSystem_Version, iface_error));
        if (vr_system == nullptr || iface_error != vr::VRInitError_None) {
            error = iface_error != vr::VRInitError_None
                        ? ("获取 IVRSystem 失败：" + api.format_error(iface_error))
                        : "IVRSystem 不可用";
            return false;
        }

        if (!vr_system->IsTrackedDeviceConnected(vr::k_unTrackedDeviceIndex_Hmd)) {
            error = "SteamVR 已运行，但头显尚未连接或未就绪";
            return false;
        }

        vr::ETrackedPropertyError prop_err_a = vr::TrackedProp_Success;
        vr::ETrackedPropertyError prop_err_b = vr::TrackedProp_Success;
        const std::int32_t edid_vid = vr_system->GetInt32TrackedDeviceProperty(
            vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_EdidVendorID_Int32, &prop_err_a);
        const std::int32_t edid_pid = vr_system->GetInt32TrackedDeviceProperty(
            vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_EdidProductID_Int32, &prop_err_b);
        const bool actual_valid = prop_err_a == vr::TrackedProp_Success &&
                                  prop_err_b == vr::TrackedProp_Success &&
                                  edid_vid > 0 && edid_pid > 0 &&
                                  edid_vid <= 65535 && edid_pid <= 65535;

        const CandidateIdentity candidate = derive_candidate_identity(
            read_hmd_string(vr_system, vr::Prop_TrackingSystemName_String),
            read_hmd_string(vr_system, vr::Prop_SerialNumber_String));

        std::uint32_t vid = 0;
        std::uint32_t pid = 0;
        std::string source;
        if (actual_valid) {
            vid    = static_cast<std::uint32_t>(edid_vid);
            pid    = static_cast<std::uint32_t>(edid_pid);
            source = "openvr-edid";
        } else if (candidate.valid) {
            // 没有 EDID 的头显（PICO/串流）：VRSS 需要固定会话键给环境变量路由，
            // 注视标定则保留按序列号派生的身份（persistent_identity=false）。
            if (persistent_identity) {
                vid    = kSessionVendor;
                pid    = kSessionProduct;
                source = "tuner-session";
            } else {
                vid    = candidate.vendor;
                pid    = candidate.product;
                source = "candidate-auto";
            }
        } else {
            error = "头显尚未提供 EDID 或稳定序列号（请确认头显已唤醒）";
            return false;
        }

        std::ostringstream text;
        text << std::setprecision(10);
        text << "format=1\n"
             << "vendor=" << vid << "\n"
             << "product=" << pid << "\n"
             << "identitySource=" << source << "\n";
        if (candidate.valid) {
            text << "identityFingerprint=" << std::hex << std::setw(16) << std::setfill('0')
                 << candidate.fingerprint << std::dec << "\n";
        }
        if (actual_valid) {
            text << "actualVendor=" << edid_vid << "\n"
                 << "actualProduct=" << edid_pid << "\n";
        }
        for (int eye = 0; eye < 2; ++eye) {
            float l = 0.0f;
            float r = 0.0f;
            float t = 0.0f;
            float d = 0.0f;
            vr_system->GetProjectionRaw(static_cast<vr::EVREye>(eye), &l, &r, &t, &d);
            const vr::HmdMatrix34_t pose =
                vr_system->GetEyeToHeadTransform(static_cast<vr::EVREye>(eye));
            text << "projection" << eye << "=" << l << "," << r << "," << t << "," << d << "\n";
            text << "eyeToHead" << eye << "=";
            for (int row = 0; row < 3; ++row) {
                for (int col = 0; col < 3; ++col) {
                    text << ((row || col) ? "," : "") << pose.m[row][col];
                }
            }
            text << "\n";
            text << "eyeTranslation" << eye << "=" << pose.m[0][3] << "," << pose.m[1][3] << ","
                 << pose.m[2][3] << "\n";
        }
        serialized = text.str();
    }
    lease.reset();

    HmdGeometry parsed;
    std::string parse_error;
    if (!parse_geometry(serialized, parsed, parse_error) || !parsed.valid()) {
        error = parse_error.empty() ? "头显投影与眼位参数尚未就绪" : parse_error;
        return false;
    }

    if (!write_file_atomic(target, serialized, error)) {
        return false;
    }
    if (!session.empty()) {
        std::string stamp_error;
        (void)write_file_atomic(stamp, session, stamp_error);
    }
    out = std::move(parsed);
    FGB_INFO("vrss", "已通过共享 OpenVR 运行时读取头显几何：%u:%u（%s）", out.vendor, out.product,
             out.identity_source.c_str());
    return true;
#else
    (void)target;
    (void)out;
    (void)persistent_identity;
    (void)require_warmup;
    error = "VRSS 仅支持 Windows";
    return false;
#endif
}

bool Runtime::check_driver(DriverInfo& out, std::string& error) {
#ifdef _WIN32
    out = DriverInfo{};
    error.clear();
    contract_.clear();
    if (!installed(error)) {
        out.message = error;
        return false;
    }

    auto check_with = [&](const std::string& arguments, int& code, std::string& output) {
        return run_capture(provider_exe(), arguments, 20000, code, output);
    };

    int code = 0;
    std::string output;
    if (!check_with("--driver-check-only 1", code, output)) {
        out.message = output;
        error      = output;
        return false;
    }
    out.nvidia = contains(output, "nvapi64Sha256=") || contains(output, "driverTarget=");
    if (code == 0 && contains(output, "DRIVER_CHECK_PASS")) {
        out.supported = true;
        out.contract  = "audited";
        out.version   = field_value(output, "driverTarget");
        out.message   = "内建白名单通过";
        return true;
    }

    // 复用已缓存的实验合同：只认当前镜像哈希匹配的那些。
    std::error_code ignored;
    if (std::filesystem::is_directory(contracts_dir(), ignored)) {
        for (const auto& entry : std::filesystem::directory_iterator(contracts_dir(), ignored)) {
            if (!entry.is_regular_file() || entry.path().extension() != ".txt") {
                continue;
            }
            int cached_code = 0;
            std::string cached_output;
            const std::string cached_path = fgb::paths::to_utf8(entry.path());
            const std::string arguments =
                "--driver-check-only 1 --experimental-contract \"" + cached_path + "\"";
            if (check_with(arguments, cached_code, cached_output) && cached_code == 0 &&
                contains(cached_output, "DRIVER_CHECK_PASS")) {
                contract_      = cached_path;
                out.supported  = true;
                out.experimental = true;
                out.contract   = "experimental";
                out.version    = field_value(cached_output, "driverTarget");
                out.message    = "复用已探测合同：" + fgb::paths::to_utf8(entry.path().filename());
                return true;
            }
        }
    }

    // 自动只读探测：只读 vtable 地址，不调用任何私有注册/提交方法。
    std::error_code fs_ec;
    std::filesystem::create_directories(contracts_dir(), fs_ec);
    const std::filesystem::path candidate =
        contracts_dir() / ("candidate-" + std::to_string(GetCurrentProcessId()) + ".txt");
    std::filesystem::remove(candidate, fs_ec);
    const std::string audit_arguments =
        "--driver-audit 1 --contract-out \"" + fgb::paths::to_utf8(candidate) + "\"";
    int audit_code = 0;
    std::string audit_output;
    if (!run_capture(provider_exe(), audit_arguments, 30000, audit_code, audit_output) ||
        audit_code != 0 || !std::filesystem::is_regular_file(candidate)) {
        out.nvidia  = contains(audit_output, "nvapi64Sha256=");
        out.message = audit_output.empty() ? "驱动探测失败（可能没有 NVIDIA GPU）" : audit_output;
        error       = out.message;
        return false;
    }

    const std::string key = contract_key(candidate);
    if (key.empty()) {
        std::filesystem::remove(candidate);
        out.message = "驱动探测输出不完整";
        error       = out.message;
        return false;
    }
    const std::filesystem::path stored = contracts_dir() / (key + ".txt");
    std::filesystem::remove(stored);
    std::filesystem::rename(candidate, stored, ignored);

    int verify_code = 0;
    std::string verify_output;
    const std::string verify_arguments =
        "--driver-check-only 1 --experimental-contract \"" + stored.string() + "\"";
    if (!run_capture(provider_exe(), verify_arguments, 20000, verify_code, verify_output) ||
        verify_code != 0 || !contains(verify_output, "DRIVER_CHECK_PASS")) {
        std::filesystem::remove(stored, ignored);
        out.message = verify_output.empty() ? "实验合同二次校验失败" : verify_output;
        error       = out.message;
        return false;
    }

    contract_        = stored.string();
    out.nvidia       = true;
    out.supported    = true;
    out.experimental = true;
    out.contract     = "experimental";
    out.version      = field_value(audit_output, "driverVersion");
    out.message      = "只读探测通过；需真机看四方向才能确认渲染生效";
    return true;
#else
    out.message = "VRSS 仅支持 Windows";
    error       = out.message;
    return false;
#endif
}

bool Runtime::start_provider(int port, const std::string& contract, float area_percent,
                             std::string& error) {
#ifdef _WIN32
    error.clear();
    if (!installed(error)) {
        return false;
    }
    if (port < 1 || port > 65535) {
        error = "VRSS 端口不合法";
        return false;
    }
    std::error_code fs_ec;
    std::filesystem::create_directories(run_dir(), fs_ec);
    std::filesystem::create_directories(data_dir(), fs_ec);
    const std::filesystem::path calibration = data_dir() / "calibration.txt";
    if (!std::filesystem::is_regular_file(calibration, fs_ec)) {
        const std::filesystem::path template_file = runtime_dir() / "calibration.txt";
        if (std::filesystem::is_regular_file(template_file, fs_ec)) {
            std::filesystem::copy_file(template_file, calibration,
                                       std::filesystem::copy_options::overwrite_existing, fs_ec);
        } else {
            std::ofstream(calibration) << "left_deg=0\nright_deg=0\nx_gain=1\ny_gain=1\n";
        }
    }
    const std::filesystem::path geometry = run_dir() / "geometry.txt";
    if (!std::filesystem::is_regular_file(geometry)) {
        error = "缺少几何文件，请先执行 HMD 检测";
        return false;
    }
    std::error_code ignored;
    std::filesystem::remove(run_dir() / "status.json", ignored);
    std::filesystem::remove(run_dir() / "error.txt", ignored);
    std::filesystem::remove(run_dir() / "stop.request", ignored);
    write_lease();

    std::string arguments = "--geometry \"" + fgb::paths::to_utf8(geometry) + "\"" +
                            " --config \"" + fgb::paths::to_utf8(calibration) + "\"" +
                            " --output \"" + fgb::paths::to_utf8(run_dir()) + "\"" +
                            " --source udp --port " + std::to_string(port) +
                            " --allow-reconnect 1 --seconds 86400" +
                            " --lease \"" + fgb::paths::to_utf8(data_dir() / "lease.txt") + "\" --csv 0" +
                            " --vrss-area " + std::to_string(area_percent);
    if (!contract.empty()) {
        arguments += " --experimental-contract \"" + contract + "\"";
    }

    // lpFile / lpDirectory 指向的宽字符串必须在调用期间一直存活。以前写成
    // provider_exe().wstring().c_str()：临时字符串在语句结束就析构，ShellExecuteExW
    // 拿到的是悬垂指针 —— 表现是 Windows 自己弹"找不到文件"（文件名还是空的），
    // 而不是我们的错误文案。
    const std::wstring provider_path = provider_exe().wstring();
    const std::wstring working_dir   = runtime_dir().wstring();
    const std::wstring wide_args     = to_wide(arguments);
    if (!std::filesystem::is_regular_file(provider_exe())) {
        error = "找不到 " + fgb::paths::to_utf8(provider_exe()) + "（VRSS 组件未安装或被杀软隔离）";
        return false;
    }

    SHELLEXECUTEINFOW info{};
    info.cbSize      = sizeof(info);
    // FLAG_NO_UI：失败时不要弹系统的错误框，让原因回到页面上，别再出现"文件名是空的"。
    info.fMask       = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    info.lpVerb      = L"runas";
    info.lpFile      = provider_path.c_str();
    info.lpParameters = wide_args.c_str();
    info.lpDirectory  = working_dir.c_str();
    info.nShow        = SW_HIDE;
    if (!ShellExecuteExW(&info)) {
        const DWORD code = GetLastError();
        error = code == ERROR_CANCELLED
                    ? "需要管理员权限（UAC 已取消）"
                    : "启动 provider 失败（错误码 " + std::to_string(code) + "，路径 " +
                          fgb::paths::to_utf8(provider_exe()) + "）";
        return false;
    }
    if (info.hProcess) {
        CloseHandle(info.hProcess);
    }

    // 等 provider 写出 status.json；启动失败时它会写 error.txt。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        if (std::filesystem::is_regular_file(run_dir() / "status.json")) {
            return true;
        }
        if (std::filesystem::is_regular_file(run_dir() / "error.txt")) {
            error = last_error_text();
            return false;
        }
        if (!process_running(L"fgb-vrss-provider.exe")) {
            error = last_error_text();
            if (error.empty()) {
                error = "provider 启动后立即退出";
            }
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    error = "provider 启动超时（8 秒内没有写出状态）";
    return false;
#else
    error = "VRSS 仅支持 Windows";
    return false;
#endif
}

bool Runtime::stop_provider(std::string& error) {
#ifdef _WIN32
    error.clear();
    std::error_code fs_ec;
    std::filesystem::create_directories(run_dir(), fs_ec);
    std::ofstream(run_dir() / "stop.request") << "stop";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!provider_alive()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    error = "provider 仍在运行；它已被提权，请在任务管理器中结束 fgb-vrss-provider.exe";
    return false;
#else
    error = "VRSS 仅支持 Windows";
    return false;
#endif
}

bool Runtime::set_area(float percent, std::string& error) {
#ifdef _WIN32
    error.clear();
    if (!installed(error)) {
        return false;
    }
    if (percent < 1.0f || percent > 50.0f) {
        error = "VRSS 抗锯齿范围必须在 1..50%";
        return false;
    }
    std::error_code ignored;
    std::filesystem::create_directories(run_dir(), ignored);
    std::filesystem::remove(run_dir() / "vrss-area.txt", ignored);
    const std::string arguments =
        "--set-vrss-area " + std::to_string(percent) + " --output \"" +
        fgb::paths::to_utf8(run_dir()) + "\"";

    // 同 start_provider：路径字符串必须活到 ShellExecuteExW 返回之后。
    const std::wstring provider_path = provider_exe().wstring();
    const std::wstring working_dir   = runtime_dir().wstring();
    const std::wstring wide_args     = to_wide(arguments);

    SHELLEXECUTEINFOW info{};
    info.cbSize      = sizeof(info);
    info.fMask       = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    info.lpVerb      = L"runas";
    info.lpFile      = provider_path.c_str();
    info.lpParameters = wide_args.c_str();
    info.lpDirectory  = working_dir.c_str();
    info.nShow        = SW_HIDE;
    if (!ShellExecuteExW(&info)) {
        const DWORD code = GetLastError();
        error = code == ERROR_CANCELLED
                    ? "需要管理员权限（UAC 已取消）"
                    : "无法启动 VRSS 设置助手（错误码 " + std::to_string(code) + "，路径 " +
                          fgb::paths::to_utf8(provider_exe()) + "）";
        return false;
    }
    if (info.hProcess == nullptr) {
        error = "VRSS 设置助手没有返回进程句柄";
        return false;
    }
    const DWORD waited = WaitForSingleObject(info.hProcess, 12000);
    DWORD exit_code = 0;
    GetExitCodeProcess(info.hProcess, &exit_code);
    CloseHandle(info.hProcess);
    if (waited == WAIT_TIMEOUT) {
        error = "写入 NVIDIA profile 超时";
        return false;
    }
    const AreaResult result = read_area_result();
    if (!result.ok) {
        error = result.error.empty() ? "写入 NVIDIA profile 失败（退出码 " +
                                           std::to_string(exit_code) + "）"
                                     : result.error;
        return false;
    }
    return true;
#else
    (void)percent;
    error = "VRSS 仅支持 Windows";
    return false;
#endif
}

bool Runtime::read_area_record(float& percent, bool& found) const {
    percent = 0.0f;
    found   = false;
#ifdef _WIN32
    const AreaResult result = read_area_result();
    if (!result.ok) {
        return false;
    }
    percent = result.percent;
    found   = result.found;
    return true;
#else
    return false;
#endif
}

bool Runtime::get_area(float& percent, bool& found, std::string& error) {
#ifdef _WIN32
    error.clear();
    percent = 0.0f;
    found   = false;
    if (!installed(error)) {
        return false;
    }
    std::error_code ignored;
    std::filesystem::create_directories(run_dir(), ignored);
    std::filesystem::remove(run_dir() / "vrss-area.txt", ignored);
    int code = 0;
    std::string output;
    const std::string arguments =
        "--get-vrss-area 1 --output \"" + fgb::paths::to_utf8(run_dir()) + "\"";
    if (!run_capture(provider_exe(), arguments, 10000, code, output) || code != 0) {
        error = output.empty() ? "读取 NVIDIA profile 失败" : output;
        return false;
    }
    const AreaResult result = read_area_result();
    if (!result.ok) {
        error = result.error.empty() ? "读取 NVIDIA profile 失败" : result.error;
        return false;
    }
    percent = result.percent;
    found   = result.found;
    return true;
#else
    (void)percent;
    (void)found;
    error = "VRSS 仅支持 Windows";
    return false;
#endif
}

bool Runtime::provider_alive() const {
#ifdef _WIN32
    ProviderStatus status;
    if (read_status(status) && status.pid != 0) {
        HANDLE process =
            OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(status.pid));
        if (process) {
            DWORD code = 0;
            const bool alive = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
            CloseHandle(process);
            return alive;
        }
    }
    return process_running(L"fgb-vrss-provider.exe");
#else
    return false;
#endif
}

bool Runtime::read_status(ProviderStatus& out) const {
    out = ProviderStatus{};
#ifdef _WIN32
    const std::filesystem::path path = run_dir() / "status.json";
    const std::string body           = read_text(path);
    if (body.empty()) {
        out.running = process_running(L"fgb-vrss-provider.exe");
        return false;
    }
    json::Value root;
    std::string error;
    if (!json::parse(body, root, error) || !root.is_object()) {
        out.running = process_running(L"fgb-vrss-provider.exe");
        return false;
    }
    out.running           = process_running(L"fgb-vrss-provider.exe");
    out.pid               = static_cast<int>(root.number_at("pid"));
    out.registered        = root.bool_at("registered");
    out.fresh             = root.bool_at("fresh");
    out.consumer_count    = static_cast<int>(root.number_at("consumerCount"));
    out.sent              = static_cast<std::uint64_t>(root.number_at("sent"));
    out.submit_failures   = static_cast<std::uint64_t>(root.number_at("submitFailures"));
    out.delivery_state    = root.string_at("deliveryState");
    out.input_route       = root.string_at("inputRoute");
    out.age_seconds       = mtime_age_seconds(path);
    out.last_error        = last_error_text();
    return true;
#else
    return false;
#endif
}

std::string Runtime::last_error_text() const {
    const std::string body = read_text(run_dir() / "error.txt");
    if (body.empty()) {
        return {};
    }
    const std::size_t newline = body.find('\n');
    return friendly_provider_error(newline == std::string::npos ? body : body.substr(newline + 1));
}

void Runtime::write_lease() const {
#ifdef _WIN32
    std::error_code fs_ec;
    std::filesystem::create_directories(data_dir(), fs_ec);
    std::ofstream(data_dir() / "lease.txt") << GetTickCount64();
#endif
}

#ifdef _WIN32
namespace {

std::wstring steam_install_path() {
    wchar_t buffer[1024]{};
    DWORD size = sizeof(buffer);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ,
                     nullptr, buffer, &size) == ERROR_SUCCESS) {
        return buffer;
    }
    size = sizeof(buffer);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath",
                     RRF_RT_REG_SZ, nullptr, buffer, &size) == ERROR_SUCCESS) {
        return buffer;
    }
    return {};
}

std::vector<std::filesystem::path> steam_library_paths() {
    std::vector<std::filesystem::path> paths;
    const std::wstring steam = steam_install_path();
    if (steam.empty()) {
        return paths;
    }
    paths.emplace_back(steam);
    std::ifstream file(std::filesystem::path(steam) / "steamapps" / "libraryfolders.vdf",
                       std::ios::binary);
    if (!file) {
        return paths;
    }
    std::string text((std::istreambuf_iterator<char>(file)), {});
    std::size_t at = 0;
    while ((at = text.find("\"path\"", at)) != std::string::npos) {
        at += 6;
        const std::size_t first = text.find('"', at);
        if (first == std::string::npos) {
            break;
        }
        const std::size_t last = text.find('"', first + 1);
        if (last == std::string::npos) {
            break;
        }
        const std::string value = text.substr(first + 1, last - first - 1);
        std::string unescaped;
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (value[i] == '\\' && i + 1 < value.size() && value[i + 1] == '\\') {
                unescaped.push_back('\\');
                ++i;
            } else {
                unescaped.push_back(value[i]);
            }
        }
        paths.push_back(fgb::paths::from_utf8(unescaped));
        at = last + 1;
    }
    return paths;
}

std::filesystem::path find_vrchat_launcher() {
    for (const auto& root : steam_library_paths()) {
        const auto candidate =
            root / "steamapps" / "common" / "VRChat" / "start_protected_game.exe";
        if (std::filesystem::is_regular_file(candidate)) {
            return candidate;
        }
    }
    for (const wchar_t* root : {L"C:\\Program Files (x86)\\Steam", L"C:\\Program Files\\Steam"}) {
        const auto candidate = std::filesystem::path(root) / "steamapps" / "common" / "VRChat" /
                               "start_protected_game.exe";
        if (std::filesystem::is_regular_file(candidate)) {
            return candidate;
        }
    }
    return {};
}

bool set_env_temp(const wchar_t* name, const std::wstring& value, std::wstring& old,
                  bool& had_old) {
    wchar_t buffer[1024]{};
    const DWORD length = GetEnvironmentVariableW(name, buffer, 1024);
    had_old = length > 0 && length < 1024;
    old     = had_old ? std::wstring(buffer) : std::wstring{};
    return SetEnvironmentVariableW(name, value.c_str()) != FALSE;
}

void restore_env(const wchar_t* name, const std::wstring& old, bool had_old) {
    SetEnvironmentVariableW(name, had_old ? old.c_str() : nullptr);
}

} // namespace
#endif

bool Runtime::steamvr_running() const {
#ifdef _WIN32
    return process_running(L"vrserver.exe");
#else
    return false;
#endif
}

std::string Runtime::steamvr_session() const {
#ifdef _WIN32
    return process_identity(L"vrserver.exe");
#else
    return {};
#endif
}


bool Runtime::vrchat_running() const {
#ifdef _WIN32
    return process_running(L"VRChat.exe") || process_running(L"start_protected_game.exe");
#else
    return false;
#endif
}

bool Runtime::admin_enabled() const {
#ifdef _WIN32
    return token_is_admin();
#else
    return false;
#endif
}

bool Runtime::port_available(int port) const {
#ifdef _WIN32
    if (port < 1 || port > 65535) {
        return false;
    }
    SOCKET socket_handle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket_handle == INVALID_SOCKET) {
        return false;
    }
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_port        = htons(static_cast<u_short>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const BOOL exclusive    = TRUE;
    setsockopt(socket_handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
               reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    const bool ok = bind(socket_handle, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    closesocket(socket_handle);
    return ok;
#else
    (void)port;
    return true;
#endif
}

bool Runtime::launch_vrchat(std::string& error) const {
#ifdef _WIN32
    error.clear();
    HmdGeometry geometry;
    std::string parse_error;
    const bool have_geometry = load_geometry(run_dir() / "geometry.txt", geometry, parse_error);
    // 无 EDID 的串流头显（PICO 等）在 provider 里用的是 candidate 身份；
    // 正常 Steam 启动看到的 HMD 身份不同，NVIDIA 不会把游戏和 provider 关联起来。
    // 必须把同一个身份通过 TEST_VENDOR_ID / TEST_PRODUCT_ID 传给受保护启动器。
    const bool needs_identity_injection =
        have_geometry && !geometry.identity_source.empty() &&
        geometry.identity_source != "openvr-edid";
    if (!needs_identity_injection) {
        const HINSTANCE result = ShellExecuteW(nullptr, L"open", L"steam://rungameid/438100",
                                               nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(result) <= 32) {
            error = "无法通过 Steam 启动 VRChat（请确认 Steam 已安装并登录）";
            return false;
        }
        return true;
    }

    const std::filesystem::path launcher = find_vrchat_launcher();
    if (launcher.empty()) {
        error = "找不到 VRChat 的 start_protected_game.exe；请确认 Steam 库中已安装 VRChat";
        return false;
    }
    wchar_t vendor_text[32]{};
    wchar_t product_text[32]{};
    std::swprintf(vendor_text, 32, L"0x%X", geometry.vendor);
    std::swprintf(product_text, 32, L"0x%X", geometry.product);
    std::wstring old_vendor, old_product;
    bool had_vendor = false, had_product = false;
    const bool vendor_ok = set_env_temp(L"TEST_VENDOR_ID", vendor_text, old_vendor, had_vendor);
    const bool product_ok =
        set_env_temp(L"TEST_PRODUCT_ID", product_text, old_product, had_product);
    if (!vendor_ok || !product_ok) {
        restore_env(L"TEST_VENDOR_ID", old_vendor, had_vendor);
        restore_env(L"TEST_PRODUCT_ID", old_product, had_product);
        error = "无法设置 VRChat 的 HMD 身份环境变量";
        return false;
    }

    const std::wstring command = L"\"" + launcher.wstring() + L"\" --profile=0";
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(0);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const std::wstring directory = launcher.parent_path().wstring();
    const BOOL created =
        CreateProcessW(launcher.c_str(), mutable_command.data(), nullptr, nullptr, FALSE, 0,
                       nullptr, directory.c_str(), &startup, &process);
    restore_env(L"TEST_VENDOR_ID", old_vendor, had_vendor);
    restore_env(L"TEST_PRODUCT_ID", old_product, had_product);
    if (!created) {
        error = "启动 VRChat 失败（错误码 " + std::to_string(GetLastError()) + "）";
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
#else
    error = "VRSS 仅支持 Windows";
    return false;
#endif
}

} // namespace fgb::vrss

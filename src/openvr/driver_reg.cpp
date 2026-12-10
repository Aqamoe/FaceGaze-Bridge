#include "openvr/driver_reg.hpp"

#include "base/log.hpp"
#include "base/paths.hpp"
#include "openvr/steamvr.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iterator>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "openvr/openvr.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace fgb::steamvr {
namespace {

constexpr char kTag[] = "openvr-driver";

void skip_space(std::string_view text, std::size_t& pos) noexcept {
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
}

bool parse_json_string(std::string_view text, std::size_t& pos, std::string& out) {
    if (pos >= text.size() || text[pos] != '"') {
        return false;
    }
    ++pos;
    out.clear();
    while (pos < text.size()) {
        const char c = text[pos++];
        if (c == '"') {
            return true;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (pos >= text.size()) {
            return false;
        }
        const char esc = text[pos++];
        switch (esc) {
        case '"':
        case '\\':
        case '/':
            out.push_back(esc);
            break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
            if (pos + 4 > text.size()) {
                return false;
            }
            unsigned code = 0;
            for (int i = 0; i < 4; ++i) {
                const char digit = text[pos++];
                code <<= 4;
                if (digit >= '0' && digit <= '9') {
                    code |= static_cast<unsigned>(digit - '0');
                } else if (digit >= 'a' && digit <= 'f') {
                    code |= static_cast<unsigned>(digit - 'a' + 10);
                } else if (digit >= 'A' && digit <= 'F') {
                    code |= static_cast<unsigned>(digit - 'A' + 10);
                } else {
                    return false;
                }
            }
            if (code < 0x80) {
                out.push_back(static_cast<char>(code));
            } else if (code < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            }
            break;
        }
        default:
            return false;
        }
    }
    return false;
}

std::string normalize_dir_key(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '/') {
            c = '\\';
        }
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    while (out.size() > 1 && out.back() == '\\') {
        // 保留类似 "C:\" 的盘符根斜杠
        if (out.size() == 3 && out[1] == ':') {
            break;
        }
        out.pop_back();
    }
    return out;
}

std::filesystem::path openvrpaths_file() {
#ifdef _WIN32
    wchar_t buffer[MAX_PATH * 4]{};
    const DWORD len = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buffer,
                                                static_cast<DWORD>(std::size(buffer)));
    if (len == 0 || len >= std::size(buffer)) {
        return {};
    }
    return std::filesystem::path{buffer} / "openvr" / "openvrpaths.vrpath";
#else
    return {};
#endif
}

std::vector<std::string> read_external_drivers() {
    const auto file = openvrpaths_file();
    if (file.empty()) {
        return {};
    }
    std::ifstream input{file, std::ios::binary};
    if (!input) {
        return {};
    }
    const std::string text{std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>()};
    return parse_external_drivers(text);
}

#ifdef _WIN32
bool run_vrpathreg(const std::filesystem::path& vrpathreg, const std::wstring& args,
                   std::string& error) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read_pipe  = nullptr;
    HANDLE write_pipe = nullptr;
    if (!::CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        error = "创建管道失败";
        return false;
    }
    ::SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb         = sizeof(si);
    si.dwFlags    = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput  = ::GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = write_pipe;
    si.hStdError  = write_pipe;

    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + vrpathreg.wstring() + L"\" " + args;
    const std::wstring cwd = vrpathreg.parent_path().wstring();
    const BOOL ok = ::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi);
    ::CloseHandle(write_pipe);
    if (!ok) {
        ::CloseHandle(read_pipe);
        error = "无法启动 vrpathreg.exe（错误码 " + std::to_string(::GetLastError()) + "）";
        return false;
    }

    const DWORD waited = ::WaitForSingleObject(pi.hProcess, 5000);
    if (waited == WAIT_TIMEOUT) {
        ::TerminateProcess(pi.hProcess, 1);
    }
    DWORD exit_code = 1;
    ::GetExitCodeProcess(pi.hProcess, &exit_code);
    std::string output;
    char buf[1024];
    DWORD avail = 0;
    while (::PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
        DWORD got = 0;
        if (!::ReadFile(read_pipe, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr) ||
            got == 0) {
            break;
        }
        output.append(buf, got);
    }
    ::CloseHandle(read_pipe);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);

    if (waited == WAIT_TIMEOUT) {
        error = "vrpathreg.exe 执行超时";
        return false;
    }
    if (exit_code != 0) {
        error = "vrpathreg.exe 失败（退出码 " + std::to_string(exit_code) + "）";
        if (!output.empty()) {
            error += "：" + output;
        }
        return false;
    }
    return true;
}
#endif

} // namespace

std::vector<std::string> parse_external_drivers(std::string_view text) {
    std::vector<std::string> drivers;
    std::size_t pos = text.find("\"external_drivers\"");
    if (pos == std::string_view::npos) {
        return drivers;
    }
    pos = text.find(':', pos);
    if (pos == std::string_view::npos) {
        return drivers;
    }
    ++pos;
    skip_space(text, pos);
    if (pos >= text.size() || text[pos] != '[') {
        return drivers;
    }
    ++pos;
    for (;;) {
        skip_space(text, pos);
        if (pos >= text.size() || text[pos] == ']') {
            break;
        }
        if (text[pos] == ',') {
            ++pos;
            continue;
        }
        std::string value;
        if (!parse_json_string(text, pos, value)) {
            break;
        }
        if (!value.empty()) {
            drivers.push_back(std::move(value));
        }
    }
    return drivers;
}

bool is_driver_path_listed(const std::vector<std::string>& paths,
                           const std::filesystem::path& driver_dir) {
    const std::string expected = normalize_dir_key(fgb::paths::to_utf8(driver_dir));
    if (expected.empty()) {
        return false;
    }
    return std::any_of(paths.begin(), paths.end(), [&expected](const std::string& entry) {
        return normalize_dir_key(entry) == expected;
    });
}

bool is_fgb_eye_driver_entry(std::string_view entry) {
    const std::string norm = normalize_dir_key(entry);
    constexpr std::string_view kSuffix = "\\runtime\\openvr-driver";
    if (norm.size() >= kSuffix.size() &&
        norm.compare(norm.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        return true;
    }
    std::error_code ec;
    const auto dll = fgb::paths::from_utf8(entry) / "bin" / "win64" / "driver_fgb_eye.dll";
    return std::filesystem::exists(dll, ec);
}

std::filesystem::path eye_driver_dir(const std::filesystem::path& exe_dir) {
    return exe_dir / "runtime" / "openvr-driver";
}

std::filesystem::path vrpathreg_exe_for(const std::filesystem::path& runtime_dir) {
    return runtime_dir / "bin" / "win64" / "vrpathreg.exe";
}

bool eye_driver_registered(const std::filesystem::path& driver_dir) {
    if (driver_dir.empty()) {
        return false;
    }
    return is_driver_path_listed(read_external_drivers(), driver_dir);
}

bool register_eye_driver(const std::filesystem::path& driver_dir, std::string& error) {
    error.clear();
#ifdef _WIN32
    if (driver_dir.empty()) {
        error = "驱动目录为空";
        return false;
    }
    std::error_code ec;
    const auto dll = driver_dir / "bin" / "win64" / "driver_fgb_eye.dll";
    if (!std::filesystem::exists(dll, ec) ||
        !std::filesystem::exists(driver_dir / "driver.vrdrivermanifest", ec)) {
        error = "缺少 SteamVR 眼追驱动文件：" + fgb::paths::to_utf8(dll);
        return false;
    }

    const auto runtime = find_runtime_dir();
    if (runtime.empty()) {
        error = "未找到 SteamVR 运行库";
        return false;
    }
    const auto vrpathreg = vrpathreg_exe_for(runtime);
    if (!std::filesystem::exists(vrpathreg, ec)) {
        error = "未找到 vrpathreg.exe：" + fgb::paths::to_utf8(vrpathreg);
        return false;
    }

    // 清理旧安装目录留下的同名驱动记录，避免 SteamVR 加载旧版或双份驱动。
    const std::string expected = normalize_dir_key(fgb::paths::to_utf8(driver_dir));
    for (const std::string& entry : read_external_drivers()) {
        if (is_fgb_eye_driver_entry(entry) && normalize_dir_key(entry) != expected) {
            std::string drop_err;
            const std::wstring old_wide = fgb::paths::from_utf8(entry).wstring();
            if (run_vrpathreg(vrpathreg, L"removedriver \"" + old_wide + L"\"", drop_err)) {
                FGB_INFO(kTag, "已清理旧目录的 SteamVR 眼追驱动：%s", entry.c_str());
            }
        }
    }

    if (eye_driver_registered(driver_dir)) {
        return true;
    }
    if (!run_vrpathreg(vrpathreg, L"adddriver \"" + driver_dir.wstring() + L"\"", error)) {
        return false;
    }
    if (!eye_driver_registered(driver_dir)) {
        error = "vrpathreg 已返回成功，但 openvrpaths.vrpath 中未见驱动条目";
        return false;
    }
    FGB_INFO(kTag, "已注册 SteamVR 眼追驱动（重启 SteamVR 后生效）：%s",
             fgb::paths::to_utf8(driver_dir).c_str());
    return true;
#else
    (void)driver_dir;
    error = "当前平台不支持 SteamVR 驱动注册";
    return false;
#endif
}

bool unregister_eye_driver(const std::filesystem::path& driver_dir, std::string& error) {
    error.clear();
#ifdef _WIN32
    const auto runtime = find_runtime_dir();
    if (runtime.empty()) {
        error = "未找到 SteamVR 运行库";
        return false;
    }
    const auto vrpathreg = vrpathreg_exe_for(runtime);
    std::error_code ec;
    if (!std::filesystem::exists(vrpathreg, ec)) {
        error = "未找到 vrpathreg.exe";
        return false;
    }

    const std::string expected = normalize_dir_key(fgb::paths::to_utf8(driver_dir));
    for (const std::string& entry : read_external_drivers()) {
        if (normalize_dir_key(entry) == expected || is_fgb_eye_driver_entry(entry)) {
            if (!run_vrpathreg(vrpathreg,
                               L"removedriver \"" + fgb::paths::from_utf8(entry).wstring() + L"\"",
                               error)) {
                return false;
            }
        }
    }
    FGB_INFO(kTag, "已移除 SteamVR 眼追驱动注册");
    return true;
#else
    (void)driver_dir;
    error = "当前平台不支持 SteamVR 驱动注册";
    return false;
#endif
}

struct ClientGazeSession::Impl {
#ifdef _WIN32
    using InitFn      = std::uint32_t(VR_CALLTYPE*)(vr::EVRInitError*, vr::EVRApplicationType,
                                                    const char*);
    using ShutdownFn  = void(VR_CALLTYPE*)();
    using InterfaceFn = void*(VR_CALLTYPE*)(const char*, vr::EVRInitError*);

    HMODULE module         = nullptr;
    InitFn init            = nullptr;
    ShutdownFn shutdown    = nullptr;
    InterfaceFn interface  = nullptr;
    vr::IVRSystem* system  = nullptr;
    bool initialized       = false;
    bool projection_loaded = false;
    float tangent[2][4]{};
    float rotation[2][9]{};
#endif
};

ClientGazeSession::ClientGazeSession() : impl_(new Impl{}) {}

ClientGazeSession::~ClientGazeSession() {
    close();
    delete impl_;
    impl_ = nullptr;
}

void ClientGazeSession::close() noexcept {
#ifdef _WIN32
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->initialized && impl_->shutdown != nullptr) {
        impl_->shutdown();
    }
    impl_->initialized       = false;
    impl_->system            = nullptr;
    impl_->projection_loaded = false;
    if (impl_->module != nullptr) {
        ::FreeLibrary(impl_->module);
        impl_->module    = nullptr;
        impl_->init      = nullptr;
        impl_->shutdown  = nullptr;
        impl_->interface = nullptr;
    }
#endif
}

bool ClientGazeSession::poll(ClientGazeProbe& out) noexcept {
    out = ClientGazeProbe{};
#ifdef _WIN32
    if (impl_ == nullptr) {
        return false;
    }
    if (impl_->module == nullptr) {
        const auto runtime = find_runtime_dir();
        if (runtime.empty()) {
            return false;
        }
        const auto dll = dll_path_for(runtime);
        impl_->module  = ::LoadLibraryW(dll.wstring().c_str());
        if (impl_->module == nullptr) {
            return false;
        }
        impl_->init = reinterpret_cast<Impl::InitFn>(
            ::GetProcAddress(impl_->module, "VR_InitInternal2"));
        impl_->shutdown = reinterpret_cast<Impl::ShutdownFn>(
            ::GetProcAddress(impl_->module, "VR_ShutdownInternal"));
        impl_->interface = reinterpret_cast<Impl::InterfaceFn>(
            ::GetProcAddress(impl_->module, "VR_GetGenericInterface"));
        if (impl_->init == nullptr || impl_->shutdown == nullptr || impl_->interface == nullptr) {
            close();
            return false;
        }
    }

    if (!impl_->initialized) {
        vr::EVRInitError err = vr::VRInitError_None;
        impl_->init(&err, vr::VRApplication_Background, nullptr);
        if (err != vr::VRInitError_None) {
            return false;
        }
        impl_->initialized = true;
    }

    if (impl_->system == nullptr) {
        vr::EVRInitError err = vr::VRInitError_None;
        impl_->system = static_cast<vr::IVRSystem*>(
            impl_->interface(vr::IVRSystem_Version, &err));
        if (impl_->system == nullptr || err != vr::VRInitError_None) {
            close();
            return false;
        }
    }

    vr::VREvent_t ev{};
    while (impl_->system->PollNextEvent(&ev, sizeof(ev))) {
        if (ev.eventType == vr::VREvent_Quit) {
            impl_->system->AcknowledgeQuit_Exiting();
            close();
            return false;
        }
    }

    out.steamvr_ready = true;
    if (!impl_->system->IsTrackedDeviceConnected(vr::k_unTrackedDeviceIndex_Hmd)) {
        impl_->projection_loaded = false;
        return true;
    }

    vr::ETrackedPropertyError prop_err = vr::TrackedProp_Success;
    const bool supports_xr = impl_->system->GetBoolTrackedDeviceProperty(
        vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_SupportsXrEyeGazeInteraction_Bool, &prop_err);
    out.supports_xr_gaze = (prop_err == vr::TrackedProp_Success && supports_xr);

    vr::HmdVector2_t left{};
    vr::HmdVector2_t right{};
    if (impl_->system->GetEyeTrackedFoveationCenter(&left, &right)) {
        out.foveation_active = true;
    }

    if (!impl_->projection_loaded) {
        bool ok = true;
        for (int i = 0; i < 2; ++i) {
            float l = 0.0f, r = 0.0f, t = 0.0f, b = 0.0f;
            impl_->system->GetProjectionRaw(static_cast<vr::EVREye>(i), &l, &r, &t, &b);
            if (!std::isfinite(l) || !std::isfinite(r) || !std::isfinite(t) || !std::isfinite(b) ||
                !(l < 0.0f && r > 0.0f && t < 0.0f && b > 0.0f)) {
                ok = false;
                break;
            }
            impl_->tangent[i][0] = l;
            impl_->tangent[i][1] = r;
            impl_->tangent[i][2] = t;
            impl_->tangent[i][3] = b;
            const vr::HmdMatrix34_t pose =
                impl_->system->GetEyeToHeadTransform(static_cast<vr::EVREye>(i));
            for (int row = 0; row < 3; ++row) {
                for (int col = 0; col < 3; ++col) {
                    impl_->rotation[i][row * 3 + col] = pose.m[row][col];
                }
            }
        }
        impl_->projection_loaded = ok;
    }
    if (impl_->projection_loaded) {
        out.has_projection = true;
        for (int i = 0; i < 2; ++i) {
            for (int k = 0; k < 4; ++k) {
                out.tangent[i][k] = impl_->tangent[i][k];
            }
            for (int k = 0; k < 9; ++k) {
                out.rotation[i][k] = impl_->rotation[i][k];
            }
        }
    }
    return true;
#else
    return false;
#endif
}

} // namespace fgb::steamvr

// IpcServer 内部拆分单元共用的无状态辅助函数（不对外暴露）。
#pragma once

#include "base/log.hpp"
#include "base/paths.hpp"
#include "params/catalog.hpp"
#include "vrss/workflow.hpp"
#include "vrcft/module_registry.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <string_view>

namespace fgb::web::detail {

inline constexpr char kTag[] = "ipc";

inline const char* level_name(log::Level level) noexcept {
    switch (level) {
    case log::Level::trace:
        return "trace";
    case log::Level::debug:
        return "debug";
    case log::Level::info:
        return "info";
    case log::Level::warn:
        return "warn";
    case log::Level::error:
        return "error";
    default:
        return "off";
    }
}

inline const char* vrss_step_id(vrss::StepId id) noexcept {
    switch (id) {
    case vrss::StepId::Env: return "env";
    case vrss::StepId::Driver: return "driver";
    case vrss::StepId::DriverAudit: return "driver_audit";
    case vrss::StepId::Admin: return "admin";
    case vrss::StepId::Provider: return "provider";
    case vrss::StepId::Vrchat: return "vrchat";
    case vrss::StepId::Verify: return "verify";
    }
    return "env";
}

inline const char* vrss_step_state(vrss::StepState state) noexcept {
    switch (state) {
    case vrss::StepState::Pending: return "pending";
    case vrss::StepState::Running: return "running";
    case vrss::StepState::Pass: return "pass";
    case vrss::StepState::Fail: return "fail";
    case vrss::StepState::Blocked: return "blocked";
    case vrss::StepState::Skipped: return "skipped";
    }
    return "pending";
}

inline std::string instance_missing_error(const vrcft::ModuleRegistry* registry,
                                          const std::string& name) {
    if (registry != nullptr) {
        const auto& instances = registry->instances();
        if (std::any_of(instances.begin(), instances.end(),
                        [&name](const vrcft::ModuleInstance& instance) {
                            return instance.name == name;
                        })) {
            return "实例「" + name + "」尚未加载（新增实例需重启引擎后生效）";
        }
    }
    return "未知实例：" + name;
}

inline bool percent_decode(std::string_view text, std::string& out) {
    out.clear();
    out.reserve(text.size());
    const auto hex = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'a' && ch <= 'f') {
            return ch - 'a' + 10;
        }
        if (ch >= 'A' && ch <= 'F') {
            return ch - 'A' + 10;
        }
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            out.push_back(text[i]);
            continue;
        }
        if (i + 2 >= text.size()) {
            return false;
        }
        const int high = hex(text[i + 1]);
        const int low  = hex(text[i + 2]);
        if (high < 0 || low < 0) {
            return false;
        }
        out.push_back(static_cast<char>((high << 4) | low));
        i += 2;
    }
    return true;
}

inline std::string_view mime_type(std::string_view extension) noexcept {
    if (extension == ".html" || extension == ".htm") {
        return "text/html; charset=utf-8";
    }
    if (extension == ".js" || extension == ".mjs") {
        return "text/javascript; charset=utf-8";
    }
    if (extension == ".css") {
        return "text/css; charset=utf-8";
    }
    if (extension == ".json") {
        return "application/json; charset=utf-8";
    }
    if (extension == ".svg") {
        return "image/svg+xml";
    }
    if (extension == ".png") {
        return "image/png";
    }
    if (extension == ".jpg" || extension == ".jpeg") {
        return "image/jpeg";
    }
    if (extension == ".webp") {
        return "image/webp";
    }
    if (extension == ".woff2") {
        return "font/woff2";
    }
    if (extension == ".ico") {
        return "image/x-icon";
    }
    if (extension == ".fgbface") {
        return "application/octet-stream";
    }
    return {};
}

inline bool is_v2_group(const params::Group& group) noexcept {
    return group.name_prefix.rfind("v2/", 0) == 0;
}

inline bool mode_allows(const std::string& params_mode, bool v2) noexcept {
    if (params_mode == "both") {
        return true;
    }
    return v2 ? params_mode != "v1" : params_mode == "v1";
}

inline bool is_native_face_param(std::size_t group_index, std::string_view name) noexcept {
    if (group_index == 0) {
        return true;
    }
    if (group_index != 1) {
        return false;
    }
    return name == "EyeX" || name == "EyeY" || name == "EyeLeftX" || name == "EyeLeftY" ||
           name == "EyeRightX" || name == "EyeRightY" || name == "EyeOpenLeft" ||
           name == "EyeOpenRight" || name == "EyeClosedLeft" || name == "EyeClosedRight" ||
           name == "PupilDilation" || name == "PupilDiameterLeft" ||
           name == "PupilDiameterRight" || name == "PupilDiameter";
}

inline std::string wide_to_utf8(const wchar_t* text) {
    return text == nullptr ? std::string{} : fgb::paths::narrow(text);
}

inline std::string path_to_utf8(const std::filesystem::path& path) {
    return fgb::paths::to_utf8(path);
}

inline std::string calibration_export_name(const std::string& profile_name) {
    if (!profile_name.empty()) {
        return profile_name + ".ini";
    }
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "calibration-%04d%02d%02d-%02d%02d.ini",
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour,
                  local.tm_min);
    return buffer;
}

} // namespace fgb::web::detail

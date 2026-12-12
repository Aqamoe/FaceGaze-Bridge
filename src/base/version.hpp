// 软件版本信息（由构建系统从 Git Tag 推导，见 cmake/ResolveVersion.cmake）。
#pragma once

namespace fgb::version {

// 核心语义版本号（不含预发布后缀和构建元数据，例如 "1.4.4"）。
const char* core() noexcept;

// 语义版本号（含预发布后缀，不含 +build 元数据，例如 "1.4.4" 或 "1.5.0-rc.1"）。
// 供预发布比较、更新检查与版本显示区分开发态时使用。
const char* semver() noexcept;

// 完整版本标识（含 Git 构建元数据，例如 "1.4.4"、"1.4.4+2.g715b2a2"）。
// 供 CLI version、界面展示、日志、崩溃转储与诊断包使用。
const char* full() noexcept;

} // namespace fgb::version

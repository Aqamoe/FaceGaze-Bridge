// 更新检查：读 GitHub Releases 的 latest，解析出可下载的资产。
//
// 产品策略（[ADR-0036](../../docs/adr/0036-auto-update.md)）：只对安装器装的副本
// 做"静默下载 + 用户确认后安装"；绿色版/开发版只提示。这里只负责"读"与"挑哪个文件"，
// 不下载、不执行——下载与校验在 update_manager。
//
// 按 SemVer 2.0.0 比较版本（忽略 +build 元数据，预发布版本低于同数字正式版）。
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fgb::update {

inline constexpr const char* kDefaultUpdateUrl =
    "https://api.github.com/repos/Aqamoe/FaceGaze-Bridge/releases/latest";
// GitHub 的 releases/latest 永远不含 prerelease；启用 Beta 通道时改查列表并按 SemVer 选最高版本。
inline constexpr const char* kDefaultReleasesUrl =
    "https://api.github.com/repos/Aqamoe/FaceGaze-Bridge/releases?per_page=20";

constexpr const char* default_update_url(bool include_beta) noexcept {
    return include_beta ? kDefaultReleasesUrl : kDefaultUpdateUrl;
}

// 发布页上的一项资产。digest 只有较新的上传才有（形如 "sha256:…"），
// 老资产为空——这正是"没有校验和就不自动安装"那条规则的来源。
struct ReleaseAsset {
    std::string name;
    std::string url; // browser_download_url
    std::string digest;
    std::uint64_t size = 0;
};

struct ReleaseInfo {
    std::string tag;   // v0.2.0
    std::string name;  // 发布标题
    std::string url;   // html_url
    std::string notes; // body（可能为空）
    bool prerelease = false;
    std::vector<ReleaseAsset> assets;
};

// -1 / 0 / 1；忽略前导 v、空白和 +build 元数据，按 SemVer 2.0.0 比较预发布后缀
int compare_versions(std::string_view a, std::string_view b) noexcept;

// 按 SemVer 2.0.0 判断版本号是否带预发布后缀（如 1.5.0-beta.1）；忽略 +build 元数据
bool is_prerelease_version(std::string_view version) noexcept;

// 解析 GitHub release JSON（单个对象或 releases 列表）；至少需要 tag_name。url 缺失时返回空串。
// 跳过 draft；include_prerelease=false 时跳过 prerelease，列表里按 SemVer 选最高版本。
bool parse_release_json(std::string_view body, ReleaseInfo& out,
                        bool include_prerelease = false) noexcept;

// 严格校验是否为本机回环 HTTP 测试地址（拒绝 http://127.0.0.1.evil.com/ 之类伪造域名）
bool is_loopback_url(std::string_view url) noexcept;

// 校验更新 API / 校验和 / 安装包下载 URL：仅信任 HTTPS + 官方 GitHub 资产域名；
// allow_loopback 为 true 时额外放行本机回环 HTTP 地址（供自动化探针联调）。
bool is_trusted_update_url(std::string_view url, bool allow_loopback) noexcept;

// 校验发布资产文件名不包含路径分隔符、驱动器冒号、NUL 或 ".."（防路径穿越）。
bool is_safe_asset_name(std::string_view name) noexcept;

// GET + 解析。网络失败时 error 给可显示原因（含 HTTP 状态）。
bool check_latest(std::string_view api_url, ReleaseInfo& out, std::string& error,
                  bool include_prerelease = false);

// 安装包资产：名字形如 FaceGazeBridge-Setup-<version>.exe。优先与 tag 版本完全对应的
// 那个；都没有时取第一个 Setup-*.exe（打包脚本改过命名也还能用）。找不到返回 nullptr。
const ReleaseAsset* find_installer_asset(const ReleaseInfo& info) noexcept;

// SHA256SUMS.txt 资产（release.ps1 生成），找不到返回 nullptr
const ReleaseAsset* find_sums_asset(const ReleaseInfo& info) noexcept;

// 从 "sha256:abcd…" 里取出 "abcd…"；不是 sha256 就返回空串
std::string digest_hex(std::string_view digest) noexcept;

// 从 SHA256SUMS.txt 的文本里取某个文件的 sha256。
// 行格式：<64 位十六进制><空格><空格或 *><文件名>；只认第一段是哈希的行。
bool checksum_for(std::string_view sums, std::string_view filename, std::string& out) noexcept;

} // namespace fgb::update

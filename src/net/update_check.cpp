#include "net/update_check.hpp"

#include "base/json.hpp"
#include "base/json_value.hpp"
#include "net/http_client.hpp"

#include <cctype>
#include <cstdlib>

namespace fgb::update {
namespace {

std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return text;
}

std::string_view next_component(std::string_view& text) noexcept {
    const std::size_t dot = text.find('.');
    std::string_view part = dot == std::string_view::npos ? text : text.substr(0, dot);
    text = dot == std::string_view::npos ? std::string_view{} : text.substr(dot + 1);
    return part;
}

std::string_view strip_build_metadata(std::string_view text) noexcept {
    const std::size_t plus = text.find('+');
    return plus == std::string_view::npos ? text : text.substr(0, plus);
}

void split_prerelease(std::string_view text, std::string_view& core,
                      std::string_view& prerelease) noexcept {
    const std::size_t dash = text.find('-');
    if (dash == std::string_view::npos) {
        core       = text;
        prerelease = {};
        return;
    }
    core       = text.substr(0, dash);
    prerelease = text.substr(dash + 1);
}

bool is_digits(std::string_view text) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

int compare_numeric_strings(std::string_view a, std::string_view b) noexcept {
    while (!a.empty() && a.front() == '0') {
        a.remove_prefix(1);
    }
    while (!b.empty() && b.front() == '0') {
        b.remove_prefix(1);
    }
    if (a.size() != b.size()) {
        return a.size() < b.size() ? -1 : 1;
    }
    if (a == b) {
        return 0;
    }
    return a < b ? -1 : 1;
}

int compare_prerelease(std::string_view a, std::string_view b) noexcept {
    if (a.empty() && b.empty()) {
        return 0;
    }
    if (a.empty()) {
        return 1;
    }
    if (b.empty()) {
        return -1;
    }
    while (!a.empty() || !b.empty()) {
        if (a.empty()) {
            return -1;
        }
        if (b.empty()) {
            return 1;
        }
        const std::string_view part_a = next_component(a);
        const std::string_view part_b = next_component(b);
        const bool num_a              = is_digits(part_a);
        const bool num_b              = is_digits(part_b);
        if (num_a && num_b) {
            const int cmp = compare_numeric_strings(part_a, part_b);
            if (cmp != 0) {
                return cmp;
            }
        } else if (num_a != num_b) {
            return num_a ? -1 : 1;
        } else if (part_a != part_b) {
            return part_a < part_b ? -1 : 1;
        }
    }
    return 0;
}

unsigned long numeric_component(std::string_view part) noexcept {
    unsigned long value = 0;
    for (const char c : part) {
        if (c < '0' || c > '9') {
            break;
        }
        value = value * 10 + static_cast<unsigned long>(c - '0');
    }
    return value;
}

bool equals_ci(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool ends_with_ci(std::string_view text, std::string_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    const std::size_t offset = text.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        const auto left  = static_cast<unsigned char>(text[offset + i]);
        const auto right = static_cast<unsigned char>(suffix[i]);
        if (std::tolower(left) != std::tolower(right)) {
            return false;
        }
    }
    return true;
}

bool parse_release_object(const json::Value& item, ReleaseInfo& out, bool& is_draft) noexcept {
    out      = ReleaseInfo{};
    is_draft = false;
    if (!item.is_object()) {
        return false;
    }
    out.tag = item.string_at("tag_name");
    if (out.tag.empty()) {
        return false;
    }
    is_draft       = item.bool_at("draft", false);
    out.name       = item.string_at("name");
    out.url        = item.string_at("html_url");
    out.notes      = item.string_at("body");
    // 同时认 GitHub 的 prerelease 标记与 SemVer 预发布后缀：
    // 这样哪怕发布时漏勾 prerelease，也不会把 vX.Y.Z-beta.1 误推送给正式版用户。
    out.prerelease = item.bool_at("prerelease", false) || is_prerelease_version(out.tag);

    if (const json::Value* assets = item.find("assets");
        assets != nullptr && assets->is_array()) {
        out.assets.reserve(assets->array.size());
        for (const json::Value& entry : assets->array) {
            if (!entry.is_object()) {
                continue;
            }
            ReleaseAsset asset;
            asset.name        = entry.string_at("name");
            asset.url         = entry.string_at("browser_download_url");
            asset.digest      = entry.string_at("digest");
            const double size = entry.number_at("size", 0.0);
            asset.size        = size > 0.0 ? static_cast<std::uint64_t>(size) : 0U;
            // 名称或地址缺一个就没法下，直接跳过而不是留半条记录
            if (asset.name.empty() || asset.url.empty()) {
                continue;
            }
            out.assets.push_back(std::move(asset));
        }
    }
    return true;
}

} // namespace

bool is_prerelease_version(std::string_view version) noexcept {
    version = trim(version);
    if (!version.empty() && (version.front() == 'v' || version.front() == 'V')) {
        version.remove_prefix(1);
    }
    version = strip_build_metadata(version);
    std::string_view core;
    std::string_view prerelease;
    split_prerelease(version, core, prerelease);
    return !prerelease.empty();
}

int compare_versions(std::string_view a, std::string_view b) noexcept {
    a = trim(a);
    b = trim(b);
    if (!a.empty() && (a.front() == 'v' || a.front() == 'V')) {
        a.remove_prefix(1);
    }
    if (!b.empty() && (b.front() == 'v' || b.front() == 'V')) {
        b.remove_prefix(1);
    }
    a = strip_build_metadata(a);
    b = strip_build_metadata(b);

    std::string_view core_a;
    std::string_view pre_a;
    std::string_view core_b;
    std::string_view pre_b;
    split_prerelease(a, core_a, pre_a);
    split_prerelease(b, core_b, pre_b);

    for (int i = 0; i < 8; ++i) {
        const bool a_empty = core_a.empty();
        const bool b_empty = core_b.empty();
        if (a_empty && b_empty) {
            break;
        }
        const unsigned long left  = a_empty ? 0UL : numeric_component(next_component(core_a));
        const unsigned long right = b_empty ? 0UL : numeric_component(next_component(core_b));
        if (left != right) {
            return left < right ? -1 : 1;
        }
    }
    return compare_prerelease(pre_a, pre_b);
}

bool parse_release_json(std::string_view body, ReleaseInfo& out,
                        bool include_prerelease) noexcept {
    out = ReleaseInfo{};
    if (body.empty()) {
        return false;
    }
    // 以前用"一层标量"读，assets[] 读不到；现在唯一需要深结构的地方是资产列表与 releases 列表，
    // 用 base/json_value 那棵树，避免再写一套专用解析器。
    json::Value root;
    std::string error;
    if (!json::parse(body, root, error)) {
        return false;
    }
    if (root.is_object()) {
        ReleaseInfo candidate;
        bool is_draft = false;
        if (!parse_release_object(root, candidate, is_draft) || is_draft) {
            return false;
        }
        if (!include_prerelease && candidate.prerelease) {
            return false;
        }
        out = std::move(candidate);
        return true;
    }
    if (root.is_array()) {
        bool found = false;
        ReleaseInfo best;
        // GitHub /releases 按发布时间倒序，不一定等于版本号最高（例如发完 1.5.0-beta.1 后
        // 给旧线补了 1.4.5）；按 SemVer 挑最高版本才能保证既不回退也不漏正式版。
        for (const json::Value& item : root.array) {
            ReleaseInfo candidate;
            bool is_draft = false;
            if (!parse_release_object(item, candidate, is_draft) || is_draft) {
                continue;
            }
            if (!include_prerelease && candidate.prerelease) {
                continue;
            }
            if (!found || compare_versions(candidate.tag, best.tag) > 0) {
                best  = std::move(candidate);
                found = true;
            }
        }
        if (!found) {
            return false;
        }
        out = std::move(best);
        return true;
    }
    return false;
}

namespace {

bool starts_with_ci(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        const char a = (text[i] >= 'A' && text[i] <= 'Z') ? static_cast<char>(text[i] - 'A' + 'a') : text[i];
        const char b = (prefix[i] >= 'A' && prefix[i] <= 'Z') ? static_cast<char>(prefix[i] - 'A' + 'a') : prefix[i];
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool match_authority_host(std::string_view rest, std::string_view host) noexcept {
    if (!starts_with_ci(rest, host)) {
        return false;
    }
    if (rest.size() == host.size()) {
        return true;
    }
    const char next = rest[host.size()];
    return next == '/' || next == ':' || next == '?';
}

} // namespace

bool is_loopback_url(std::string_view url) noexcept {
    constexpr std::string_view kHttp = "http://";
    if (!starts_with_ci(url, kHttp)) {
        return false;
    }
    const std::string_view rest = url.substr(kHttp.size());
    return match_authority_host(rest, "127.0.0.1") || match_authority_host(rest, "localhost");
}

bool is_trusted_update_url(std::string_view url, bool allow_loopback) noexcept {
    if (allow_loopback && is_loopback_url(url)) {
        return true;
    }
    constexpr std::string_view kHttps = "https://";
    if (!starts_with_ci(url, kHttps)) {
        return false;
    }
    const std::string_view rest = url.substr(kHttps.size());
    return match_authority_host(rest, "api.github.com") ||
           match_authority_host(rest, "github.com") ||
           match_authority_host(rest, "objects.githubusercontent.com") ||
           match_authority_host(rest, "release-assets.githubusercontent.com") ||
           match_authority_host(rest, "github-releases.githubusercontent.com");
}

bool is_safe_asset_name(std::string_view name) noexcept {
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    for (const char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '\0') {
            return false;
        }
    }
    return name.find("..") == std::string_view::npos;
}

bool check_latest(std::string_view api_url, ReleaseInfo& out, std::string& error,
                  bool include_prerelease) {
    out = ReleaseInfo{};
    error.clear();
    if (api_url.empty()) {
        error = "更新地址为空";
        return false;
    }
    if (!is_trusted_update_url(api_url, true)) {
        error = "更新地址不在受信任范围内";
        return false;
    }
    std::string body;
    // 本机地址（探针）收紧超时并绕过代理；公网地址按系统代理（ADR-0039）
    const bool local = is_loopback_url(api_url);
    if (!net::http_get(std::string{api_url}, body, error, net::kDefaultTextLimit,
                       local ? 1500 : 0)) {
        return false;
    }
    if (!parse_release_json(body, out, include_prerelease)) {
        error = "发布信息解析失败";
        return false;
    }
    return true;
}

const ReleaseAsset* find_installer_asset(const ReleaseInfo& info) noexcept {
    std::string_view version = trim(info.tag);
    if (!version.empty() && (version.front() == 'v' || version.front() == 'V')) {
        version.remove_prefix(1);
    }
    const std::string preferred = "FaceGazeBridge-Setup-" + std::string{version} + ".exe";

    const ReleaseAsset* fallback = nullptr;
    for (const ReleaseAsset& asset : info.assets) {
        if (!is_safe_asset_name(asset.name)) {
            continue;
        }
        if (!ends_with_ci(asset.name, ".exe")) {
            continue;
        }
        if (asset.name.rfind("FaceGazeBridge-Setup-", 0) != 0) {
            continue;
        }
        if (asset.name == preferred) {
            return &asset;
        }
        if (fallback == nullptr) {
            fallback = &asset;
        }
    }
    return fallback;
}

const ReleaseAsset* find_sums_asset(const ReleaseInfo& info) noexcept {
    for (const ReleaseAsset& asset : info.assets) {
        if (equals_ci(asset.name, "SHA256SUMS.txt")) {
            return &asset;
        }
    }
    return nullptr;
}

std::string digest_hex(std::string_view digest) noexcept {
    const std::string_view prefix = "sha256:";
    if (digest.size() <= prefix.size()) {
        return {};
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(digest[i])) != prefix[i]) {
            return {};
        }
    }
    std::string hex;
    hex.reserve(digest.size() - prefix.size());
    for (std::size_t i = prefix.size(); i < digest.size(); ++i) {
        const auto c = static_cast<unsigned char>(digest[i]);
        if (std::isxdigit(c) == 0) {
            return {};
        }
        hex.push_back(static_cast<char>(std::tolower(c)));
    }
    return hex;
}

bool checksum_for(std::string_view sums, std::string_view filename, std::string& out) noexcept {
    out.clear();
    if (sums.empty() || filename.empty()) {
        return false;
    }
    std::size_t pos = 0;
    while (pos <= sums.size()) {
        const std::size_t end = sums.find('\n', pos);
        const std::string_view line =
            end == std::string_view::npos ? sums.substr(pos) : sums.substr(pos, end - pos);
        pos = end == std::string_view::npos ? sums.size() + 1 : end + 1;

        const std::string_view trimmed = trim(line);
        const std::size_t split        = trimmed.find_first_of(" \t");
        if (split == std::string_view::npos) {
            continue;
        }
        const std::string_view hash = trimmed.substr(0, split);
        if (hash.size() != 64) {
            continue;
        }
        bool hex_only = true;
        for (const char c : hash) {
            if (std::isxdigit(static_cast<unsigned char>(c)) == 0) {
                hex_only = false;
                break;
            }
        }
        if (!hex_only) {
            continue;
        }
        // 星号标记二进制模式（sha256sum -b），文件名部分可能带前导空格或 '*'
        std::string_view name = trim(trimmed.substr(split));
        if (!name.empty() && name.front() == '*') {
            name.remove_prefix(1);
            name = trim(name);
        }
        if (name != filename) {
            continue;
        }
        out.assign(hash.data(), hash.size());
        for (char& c : out) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return true;
    }
    return false;
}

} // namespace fgb::update

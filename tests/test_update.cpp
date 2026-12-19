// 更新检查与更新策略的纯逻辑（不联网）：版本比较、release JSON、资产选择、
// 校验和解析、节流时间、update.ini 读写。
#include "net/update_check.hpp"
#include "net/update_manager.hpp"

#include "test_framework.hpp"

#include <cstdio>
#include <filesystem>
#include <string>

using namespace fgb;

namespace {

const char* kReleaseJson = R"({
  "tag_name": "v1.0.5",
  "name": "FaceGaze Bridge 1.0.5",
  "html_url": "https://github.com/Aqamoe/FaceGaze-Bridge/releases/tag/v1.0.5",
  "body": "fix stuff",
  "assets": [
    {"name": "FaceGazeBridge-SDK-1.0.5.zip", "size": 4096,
     "browser_download_url": "https://example.invalid/sdk.zip"},
    {"name": "FaceGazeBridge-Setup-1.0.5.exe", "size": 157286400,
     "digest": "sha256:0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef",
     "browser_download_url": "https://example.invalid/setup.exe"},
    {"name": "SHA256SUMS.txt", "size": 128,
     "browser_download_url": "https://example.invalid/SHA256SUMS.txt"}
  ]
})";

} // namespace

FGB_TEST(update_compare_versions) {
    FGB_CHECK(update::compare_versions("0.1.0", "0.1.0") == 0);
    FGB_CHECK(update::compare_versions("v0.1.0", "0.1.0") == 0);
    FGB_CHECK(update::compare_versions("0.1.1", "0.1.0") > 0);
    FGB_CHECK(update::compare_versions("0.2", "0.1.9") > 0);
    FGB_CHECK(update::compare_versions("1.0.0", "0.9.9") > 0);
    FGB_CHECK(update::compare_versions("0.1.0-rc1", "0.1.0") < 0);
    FGB_CHECK(update::compare_versions("0.1.0", "0.1.0-rc1") > 0);
    FGB_CHECK(update::compare_versions("1.0.0-alpha", "1.0.0-alpha.1") < 0);
    FGB_CHECK(update::compare_versions("1.0.0-alpha.1", "1.0.0-alpha.beta") < 0);
    FGB_CHECK(update::compare_versions("1.0.0-beta.2", "1.0.0-beta.11") < 0);
    FGB_CHECK(update::compare_versions("1.0.0-beta.11", "1.0.0-rc.1") < 0);
    FGB_CHECK(update::compare_versions("1.0.0-rc.1", "1.0.0") < 0);
    FGB_CHECK(update::compare_versions("1.4.4+5.g715b2a2", "1.4.4") == 0);
    FGB_CHECK(update::compare_versions("1.4.4+5.g715b2a2.dirty", "1.4.4") == 0);
    FGB_CHECK(update::compare_versions("1.5.0-rc.1+2.gabcdef0", "1.5.0") < 0);
    FGB_CHECK(update::compare_versions("  v0.10.0  ", "0.9.0") > 0);
}

FGB_TEST(update_parse_release_json) {
    const std::string body = R"({
      "tag_name": "v0.2.0",
      "name": "FaceGaze Bridge 0.2.0",
      "html_url": "https://github.com/Aqamoe/FaceGaze-Bridge/releases/tag/v0.2.0",
      "body": "notes\nwith lines",
      "assets": [{"name": "FaceGazeBridge.zip", "size": 123}]
    })";
    update::ReleaseInfo info;
    FGB_CHECK(update::parse_release_json(body, info));
    FGB_CHECK(info.tag == "v0.2.0");
    FGB_CHECK(info.name == "FaceGaze Bridge 0.2.0");
    FGB_CHECK(info.url.find("releases/tag/v0.2.0") != std::string::npos);
    FGB_CHECK(info.notes.find("notes") != std::string::npos);

    FGB_CHECK(!update::parse_release_json("", info));
    FGB_CHECK(!update::parse_release_json(R"({"message":"Not Found"})", info));
}

FGB_TEST(update_parse_assets_and_pick_installer) {
    update::ReleaseInfo info;
    FGB_CHECK(update::parse_release_json(kReleaseJson, info));
    FGB_CHECK(info.assets.size() == 3);

    const update::ReleaseAsset* setup = update::find_installer_asset(info);
    FGB_CHECK(setup != nullptr);
    if (setup != nullptr) {
        FGB_CHECK(setup->name == "FaceGazeBridge-Setup-1.0.5.exe");
        FGB_CHECK(setup->size == 157286400ULL);
        FGB_CHECK(setup->url == "https://example.invalid/setup.exe");
        // digest 统一小写，后面要和 sha256_file 的输出直接比
        FGB_CHECK(update::digest_hex(setup->digest) ==
                  "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    }

    const update::ReleaseAsset* sums = update::find_sums_asset(info);
    FGB_CHECK(sums != nullptr);
    if (sums != nullptr) {
        FGB_CHECK(sums->name == "SHA256SUMS.txt");
    }

    // 没有 Setup 资产：不能自动下载（否则会下到 SDK 包并当成安装器执行）
    update::ReleaseInfo sdk_only;
    FGB_CHECK(update::parse_release_json(R"({"tag_name":"v1.0.5","assets":[
        {"name":"FaceGazeBridge-SDK-1.0.5.zip","browser_download_url":"https://example.invalid/x"}
    ]})", sdk_only));
    FGB_CHECK(update::find_installer_asset(sdk_only) == nullptr);
    FGB_CHECK(update::find_sums_asset(sdk_only) == nullptr);
}

FGB_TEST(update_digest_hex_rejects_other_algorithms) {
    FGB_CHECK(update::digest_hex("sha256:ABC123") == "abc123"); // 统一小写
    FGB_CHECK(update::digest_hex("md5:abc").empty());
    FGB_CHECK(update::digest_hex("").empty());
    FGB_CHECK(update::digest_hex("sha256:").empty());
    FGB_CHECK(update::digest_hex("sha256:zz").empty());
}

FGB_TEST(update_checksum_for_sums_file) {
    const std::string sums =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa  FaceGazeBridge-Setup-1.0.5.exe\n"
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb *vrcft-runtime.zip\n";
    std::string hex;
    FGB_CHECK(update::checksum_for(sums, "FaceGazeBridge-Setup-1.0.5.exe", hex));
    FGB_CHECK(hex == std::string(64, 'a'));
    // 星号（sha256sum -b）与前后空白都要能认
    FGB_CHECK(update::checksum_for(sums, "vrcft-runtime.zip", hex));
    FGB_CHECK(hex == std::string(64, 'b'));
    FGB_CHECK(!update::checksum_for(sums, "nope.exe", hex));
    FGB_CHECK(!update::checksum_for("", "x", hex));
}

FGB_TEST(update_next_check_time_throttles) {
    const std::int64_t now = 1'000'000;
    // 成功：24 小时 + 抖动（抖动上限 4 小时）
    FGB_CHECK(update::next_check_time(now, true, 0) == now + 24 * 3600);
    FGB_CHECK(update::next_check_time(now, true, 3600) == now + 25 * 3600);
    FGB_CHECK(update::next_check_time(now, true, 99'999) == now + 28 * 3600);
    // 失败：退避 6 小时，抖动不参与
    FGB_CHECK(update::next_check_time(now, false, 3600) == now + 6 * 3600);
}

FGB_TEST(update_preferences_roundtrip) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "fgb-test-update-prefs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path path = dir / "update.ini";
    std::filesystem::remove(path, ec);

    update::Preferences saved;
    saved.next_check_at   = 1'700'000'000;
    saved.skipped_version = "1.0.5";
    saved.auto_check      = false;
    saved.include_beta    = true;
    saved.staged_version  = "1.0.6";
    saved.staged_path     = "C:\\Users\\x\\AppData\\Local\\FaceGazeBridge\\updates\\setup.exe";
    saved.staged_sha256   = std::string(64, 'c');
    saved.staged_size     = 157286400;
    FGB_CHECK(update::save_preferences(path, saved));

    update::Preferences loaded;
    FGB_CHECK(update::load_preferences(path, loaded));
    FGB_CHECK(loaded.next_check_at == saved.next_check_at);
    FGB_CHECK(loaded.skipped_version == "1.0.5");
    FGB_CHECK(loaded.auto_check == false);
    FGB_CHECK(loaded.include_beta == true);
    FGB_CHECK(loaded.staged_version == "1.0.6");
    FGB_CHECK(loaded.staged_path == saved.staged_path);
    FGB_CHECK(loaded.staged_sha256 == saved.staged_sha256);
    FGB_CHECK(loaded.staged_size == saved.staged_size);

    // 文件不存在时不该抛出，也不该给出半截默认值
    update::Preferences missing;
    FGB_CHECK(!update::load_preferences(dir / "nope.ini", missing));
    FGB_CHECK(missing.next_check_at == 0);
    FGB_CHECK(missing.auto_check == true);    // 默认开着自动检查
    FGB_CHECK(missing.include_beta == false); // 默认关闭 Beta 检查

    std::filesystem::remove_all(dir, ec);
}

FGB_TEST(update_next_check_after_upgrade) {
    update::Preferences prefs;
    prefs.next_check_at   = 1'800'000'000;
    prefs.checked_version = "1.0.4";
    // 版本变了：节流作废，启动就查
    FGB_CHECK(update::next_check_after_upgrade(prefs, "1.0.5") == 0);
    // 同版本：沿用原来的窗口
    prefs.checked_version = "1.0.5";
    FGB_CHECK(update::next_check_after_upgrade(prefs, "1.0.5") == prefs.next_check_at);
    // 老文件里没有 checked_version：当作没查过
    prefs.checked_version.clear();
    FGB_CHECK(update::next_check_after_upgrade(prefs, "1.0.5") == 0);
}

// 1.0.5 实测踩到的坑：安装器不动 update.ini，装完新版本后那条 staged 记录还在，
// 界面就一直显示"已下载，可以安装"。构造时必须把它判成过期并清掉。
FGB_TEST(update_installed_staged_is_dropped) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "fgb-test-update-installed";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    const std::filesystem::path setup = dir / "FaceGazeBridge-Setup-1.0.5.exe";
    {
        std::FILE* file = std::fopen(setup.string().c_str(), "wb");
        FGB_CHECK(file != nullptr);
        if (file != nullptr) {
            std::fputs("dummy", file);
            std::fclose(file);
        }
    }

    update::Preferences prefs;
    prefs.next_check_at   = 1'800'000'000; // 旧版本写下的 24h 窗口
    prefs.checked_version = "1.0.4";
    prefs.staged_version  = "1.0.5";
    prefs.staged_path     = setup.string();
    prefs.staged_sha256   = std::string(64, 'd');
    prefs.staged_size     = 5;
    FGB_CHECK(update::save_preferences(dir / "update.ini", prefs));

    {
        update::Manager manager(dir, dir, "1.0.5");
        const update::Snapshot snap = manager.snapshot();
        FGB_CHECK(snap.stage == update::Stage::idle);
        FGB_CHECK(!snap.staged.valid);
        FGB_CHECK(snap.latest.empty()); // 不再拿 staged 版本冒充"最新版本"
    }

    // 安装包与记录都该没了，否则下次启动又会恢复
    FGB_CHECK(!std::filesystem::exists(setup));
    update::Preferences reloaded;
    FGB_CHECK(update::load_preferences(dir / "update.ini", reloaded));
    FGB_CHECK(reloaded.staged_version.empty());
    FGB_CHECK(reloaded.staged_path.empty());
    FGB_CHECK(reloaded.next_check_at == 0); // 跨版本 → 立刻能查

    std::filesystem::remove_all(dir, ec);
}

// 反过来：比当前版本新的包必须留着，用户"下载完关程序、第二天再装"是正常路径
FGB_TEST(update_newer_staged_is_kept) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "fgb-test-update-staged-newer";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    const std::filesystem::path setup = dir / "FaceGazeBridge-Setup-1.0.6.exe";
    {
        std::FILE* file = std::fopen(setup.string().c_str(), "wb");
        FGB_CHECK(file != nullptr);
        if (file != nullptr) {
            std::fputs("dummy", file);
            std::fclose(file);
        }
    }

    update::Preferences prefs;
    prefs.checked_version = "1.0.5";
    prefs.staged_version  = "1.0.6";
    prefs.staged_path     = setup.string();
    prefs.staged_sha256   = std::string(64, 'e');
    prefs.staged_size     = 5;
    FGB_CHECK(update::save_preferences(dir / "update.ini", prefs));

    {
        update::Manager manager(dir, dir, "1.0.5");
        const update::Snapshot snap = manager.snapshot();
        FGB_CHECK(snap.stage == update::Stage::ready);
        FGB_CHECK(snap.staged.valid);
        FGB_CHECK(snap.staged.version == "1.0.6");
        FGB_CHECK(snap.available);
    }
    FGB_CHECK(std::filesystem::exists(setup));

    std::filesystem::remove_all(dir, ec);
}

FGB_TEST(update_is_prerelease_version_and_default_url) {
    FGB_CHECK(!update::is_prerelease_version("1.4.4"));
    FGB_CHECK(!update::is_prerelease_version("v1.4.4"));
    FGB_CHECK(!update::is_prerelease_version("1.4.4+5.g715b2a2"));
    FGB_CHECK(!update::is_prerelease_version("1.4.4+5.g715b2a2.dirty"));
    FGB_CHECK(!update::is_prerelease_version(""));
    FGB_CHECK(update::is_prerelease_version("1.5.0-beta.1"));
    FGB_CHECK(update::is_prerelease_version("v1.5.0-rc.1+2.gabcdef0"));
    FGB_CHECK(update::is_prerelease_version("  v2.0.0-alpha  "));

    FGB_CHECK(std::string_view{update::default_update_url(false)} == update::kDefaultUpdateUrl);
    FGB_CHECK(std::string_view{update::default_update_url(true)} == update::kDefaultReleasesUrl);
}

FGB_TEST(update_parse_releases_list_beta_filter) {
    const std::string releases = R"([
      {"tag_name": "v1.6.0-beta.1", "name": "Draft", "draft": true, "prerelease": true,
       "html_url": "https://example.invalid/draft"},
      {"tag_name": "v1.4.5", "name": "Hotfix 1.4.5", "draft": false, "prerelease": false,
       "html_url": "https://example.invalid/1.4.5"},
      {"tag_name": "v1.5.0-beta.2", "name": "Beta 2", "draft": false, "prerelease": true,
       "html_url": "https://example.invalid/1.5.0-beta.2"},
      {"tag_name": "v1.5.0-beta.1", "name": "Beta 1", "draft": false, "prerelease": true,
       "html_url": "https://example.invalid/1.5.0-beta.1"}
    ])";

    // 默认关 Beta：只认正式版，跳过 draft 与 prerelease
    update::ReleaseInfo stable;
    FGB_CHECK(update::parse_release_json(releases, stable, false));
    FGB_CHECK(stable.tag == "v1.4.5");
    FGB_CHECK(!stable.prerelease);

    // 开 Beta：哪怕 1.4.5 排在数组更靠前，也按 SemVer 选最高的 1.5.0-beta.2（仍跳过 draft）
    update::ReleaseInfo beta;
    FGB_CHECK(update::parse_release_json(releases, beta, true));
    FGB_CHECK(beta.tag == "v1.5.0-beta.2");
    FGB_CHECK(beta.prerelease);

    // 同主版本正式版比 Beta 新：开着 Beta 也要优先升到正式版
    const std::string stable_wins = R"([
      {"tag_name": "v1.5.0-beta.2", "prerelease": true},
      {"tag_name": "v1.5.0", "prerelease": false}
    ])";
    update::ReleaseInfo picked;
    FGB_CHECK(update::parse_release_json(stable_wins, picked, true));
    FGB_CHECK(picked.tag == "v1.5.0");
    FGB_CHECK(!picked.prerelease);

    // 只有预发布版时：关 Beta 应拒绝，开 Beta 应选中
    const std::string beta_only = R"([{"tag_name": "v1.5.0-beta.1", "prerelease": true}])";
    FGB_CHECK(!update::parse_release_json(beta_only, picked, false));
    FGB_CHECK(update::parse_release_json(beta_only, picked, true));
    FGB_CHECK(picked.tag == "v1.5.0-beta.1");
    FGB_CHECK(picked.prerelease);

    // 单个对象但带 prerelease/预发布后缀：关 Beta 拒绝，开 Beta 接受
    const std::string single_beta = R"({"tag_name": "v1.5.0-beta.1"})";
    FGB_CHECK(!update::parse_release_json(single_beta, picked, false));
    FGB_CHECK(update::parse_release_json(single_beta, picked, true));
    FGB_CHECK(picked.prerelease);
}

FGB_TEST(update_manager_beta_toggle_and_drop_staged) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "fgb-test-update-beta-toggle";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    // 1. 默认关闭，切换开启应落盘并清空旧节流窗口
    {
        update::Preferences init;
        init.checked_version = "1.4.4";
        init.next_check_at   = 1'900'000'000;
        FGB_CHECK(update::save_preferences(dir / "update.ini", init));

        update::Manager manager(dir, dir, "1.4.4");
        FGB_CHECK(!manager.snapshot().include_beta);

        std::string error;
        FGB_CHECK(manager.set_include_beta(true, error));
        FGB_CHECK(error.empty());
        FGB_CHECK(manager.snapshot().include_beta);
    }
    {
        update::Preferences reloaded;
        FGB_CHECK(update::load_preferences(dir / "update.ini", reloaded));
        FGB_CHECK(reloaded.include_beta == true);
        FGB_CHECK(reloaded.next_check_at == 0);
    }

    // 2. 开启状态下暂存了一个 Beta 安装包；关闭 Beta 开关时应立即清掉暂存与文件
    const std::filesystem::path beta_setup = dir / "FaceGazeBridge-Setup-1.5.0-beta.1.exe";
    {
        std::FILE* file = std::fopen(beta_setup.string().c_str(), "wb");
        FGB_CHECK(file != nullptr);
        if (file != nullptr) {
            std::fputs("beta!", file);
            std::fclose(file);
        }
    }
    {
        update::Preferences prefs;
        prefs.checked_version = "1.4.4";
        prefs.include_beta    = true;
        prefs.staged_version  = "1.5.0-beta.1";
        prefs.staged_path     = beta_setup.string();
        prefs.staged_sha256   = std::string(64, 'f');
        prefs.staged_size     = 5;
        FGB_CHECK(update::save_preferences(dir / "update.ini", prefs));

        update::Manager manager(dir, dir, "1.4.4");
        const update::Snapshot before = manager.snapshot();
        FGB_CHECK(before.include_beta);
        FGB_CHECK(before.stage == update::Stage::ready);
        FGB_CHECK(before.prerelease);
        FGB_CHECK(before.staged.version == "1.5.0-beta.1");

        std::string error;
        FGB_CHECK(manager.set_include_beta(false, error));
        const update::Snapshot after = manager.snapshot();
        FGB_CHECK(!after.include_beta);
        FGB_CHECK(after.stage == update::Stage::idle);
        FGB_CHECK(!after.available);
        FGB_CHECK(!after.prerelease);
        FGB_CHECK(!after.staged.valid);
        FGB_CHECK(after.latest.empty());
    }
    FGB_CHECK(!std::filesystem::exists(beta_setup));

    // 3. 若 update.ini 里关着 Beta 但残留了 Beta 暂存包，启动构造时也要清掉
    {
        std::FILE* file = std::fopen(beta_setup.string().c_str(), "wb");
        FGB_CHECK(file != nullptr);
        if (file != nullptr) {
            std::fputs("beta!", file);
            std::fclose(file);
        }
        update::Preferences prefs;
        prefs.checked_version = "1.4.4";
        prefs.include_beta    = false;
        prefs.staged_version  = "1.5.0-beta.1";
        prefs.staged_path     = beta_setup.string();
        prefs.staged_sha256   = std::string(64, 'f');
        prefs.staged_size     = 5;
        FGB_CHECK(update::save_preferences(dir / "update.ini", prefs));

        update::Manager manager(dir, dir, "1.4.4");
        const update::Snapshot snap = manager.snapshot();
        FGB_CHECK(!snap.include_beta);
        FGB_CHECK(snap.stage == update::Stage::idle);
        FGB_CHECK(!snap.staged.valid);
    }
    FGB_CHECK(!std::filesystem::exists(beta_setup));

    std::filesystem::remove_all(dir, ec);
}

FGB_TEST(update_security_urls_assets_and_tampered_install) {
    // 1. 回环与受信任域名白名单不得被前缀伪造绕过
    FGB_CHECK(update::is_loopback_url("http://127.0.0.1:8791/release"));
    FGB_CHECK(update::is_loopback_url("http://localhost:8080/releases"));
    FGB_CHECK(!update::is_loopback_url("http://127.0.0.1.evil.com/release"));
    FGB_CHECK(!update::is_loopback_url("http://localhost.evil.com/release"));
    FGB_CHECK(!update::is_loopback_url("https://127.0.0.1:8791/release"));

    FGB_CHECK(update::is_trusted_update_url(
        "https://api.github.com/repos/Aqamoe/FaceGaze-Bridge/releases/latest", false));
    FGB_CHECK(update::is_trusted_update_url(
        "https://objects.githubusercontent.com/some/asset", false));
    FGB_CHECK(!update::is_trusted_update_url("https://github.com.evil.com/a.exe", false));
    FGB_CHECK(!update::is_trusted_update_url("http://github.com/a.exe", false));
    FGB_CHECK(!update::is_trusted_update_url("http://127.0.0.1:8791/a.exe", false));
    FGB_CHECK(update::is_trusted_update_url("http://127.0.0.1:8791/a.exe", true));

    // 2. 资产文件名拒绝路径穿越
    FGB_CHECK(update::is_safe_asset_name("FaceGazeBridge-Setup-1.5.0.exe"));
    FGB_CHECK(!update::is_safe_asset_name("FaceGazeBridge-Setup-..\\evil.exe"));
    FGB_CHECK(!update::is_safe_asset_name("FaceGazeBridge-Setup-1/evil.exe"));
    FGB_CHECK(!update::is_safe_asset_name("FaceGazeBridge-Setup-C:evil.exe"));

    update::ReleaseInfo info;
    info.tag = "v1.5.0";
    info.assets.push_back({"FaceGazeBridge-Setup-..\\evil.exe", "https://github.com/x.exe", "", 1});
    FGB_CHECK(update::find_installer_asset(info) == nullptr);

    // 3. start_install 启动前必须复验 SHA-256（同大小被篡改必须拒绝并清除）
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "fgb-test-update-tamper";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    const std::filesystem::path setup = dir / "FaceGazeBridge-Setup-9.9.9.exe";
    {
        std::FILE* file = std::fopen(setup.string().c_str(), "wb");
        FGB_CHECK(file != nullptr);
        if (file != nullptr) {
            std::fputs("hello", file);
            std::fclose(file);
        }
    }
    {
        update::Preferences prefs;
        prefs.checked_version = "1.4.6";
        prefs.staged_version  = "9.9.9";
        prefs.staged_path     = setup.string();
        prefs.staged_sha256   = std::string(64, 'a'); // 与 "hello" 的真实哈希不符
        prefs.staged_size     = 5;
        FGB_CHECK(update::save_preferences(dir / "update.ini", prefs));

        update::Manager manager(dir, dir, "1.4.6", true);
        std::string error;
        FGB_CHECK(!manager.start_install(error));
        FGB_CHECK(!error.empty());
        FGB_CHECK(!manager.snapshot().staged.valid);
    }

    // 4. 已跳过的暂存版本重启后不得恢复成 Stage::ready
    {
        std::FILE* file = std::fopen(setup.string().c_str(), "wb");
        FGB_CHECK(file != nullptr);
        if (file != nullptr) {
            std::fputs("hello", file);
            std::fclose(file);
        }
        update::Preferences prefs;
        prefs.checked_version = "1.4.6";
        prefs.skipped_version = "9.9.9";
        prefs.staged_version  = "9.9.9";
        prefs.staged_path     = setup.string();
        prefs.staged_sha256   = std::string(64, 'a');
        prefs.staged_size     = 5;
        FGB_CHECK(update::save_preferences(dir / "update.ini", prefs));

        update::Manager manager(dir, dir, "1.4.6", true);
        FGB_CHECK(manager.snapshot().stage == update::Stage::available);
        FGB_CHECK(manager.snapshot().skipped);
    }

    std::filesystem::remove_all(dir, ec);
}

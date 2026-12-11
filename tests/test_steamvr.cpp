#include "base/process_stats.hpp"
#include "openvr/client_runtime.hpp"
#include "openvr/steamvr.hpp"
#include "openvr/steamvr_watch.hpp"

#include "test_framework.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>

using namespace fgb::steamvr;

FGB_TEST(steamvr_parse_openvrpaths_array) {
    const std::string text = R"({
  "config": [ "C:\\Program Files (x86)\\Steam\\config" ],
  "external_drivers": null,
  "jsonid": "vrpathreg",
  "runtime": [ "C:\\Program Files (x86)\\Steam\\steamapps\\common\\SteamVR" ],
  "version": 1
})";
    std::string runtime;
    FGB_CHECK(parse_openvrpaths_runtime(text, runtime));
    FGB_CHECK(runtime == R"(C:\Program Files (x86)\Steam\steamapps\common\SteamVR)");
}

FGB_TEST(steamvr_parse_openvrpaths_tolerates_order_and_string) {
    std::string runtime;
    FGB_CHECK(parse_openvrpaths_runtime(R"({"runtime":"D:/SteamVR"})", runtime));
    FGB_CHECK(runtime == "D:/SteamVR");

    FGB_CHECK(parse_openvrpaths_runtime(R"({"runtime":[]})", runtime) == false);
    FGB_CHECK(parse_openvrpaths_runtime(R"({"nope":"D:/SteamVR"})", runtime) == false);
    FGB_CHECK(parse_openvrpaths_runtime("", runtime) == false);
}

FGB_TEST(steamvr_parse_manifest_paths_from_steam_config) {
    const std::string text = R"({
   "manifest_paths" : [
      "C:\\Program Files (x86)\\Steam\\config\\steamapps.vrmanifest",
      "D:\\code\\FaceGaze-Bridge\\dist\\app.vrmanifest",
      "C:\\Users\\GYSS\\AppData\\Local\\Programs\\FaceGazeBridge\\app.vrmanifest"
   ]
})";
    const auto paths = parse_manifest_paths(text);
    FGB_CHECK(paths.size() == 3);
    FGB_CHECK(paths[1] == R"(D:\code\FaceGaze-Bridge\dist\app.vrmanifest)");
    FGB_CHECK(paths[2] == R"(C:\Users\GYSS\AppData\Local\Programs\FaceGazeBridge\app.vrmanifest)");
    FGB_CHECK(parse_manifest_paths(R"({"applications": []})").empty());
    FGB_CHECK(parse_manifest_paths("").empty());
}

FGB_TEST(steamvr_manifest_json_has_required_fields) {
    const std::string json = build_manifest_json("FaceGaze Bridge.exe", "--tray", kAppKey);
    FGB_CHECK(json.find("\"app_key\": \"com.facegazebridge.desktop\"") != std::string::npos);
    FGB_CHECK(json.find("\"binary_path_windows\": \"FaceGaze Bridge.exe\"") != std::string::npos);
    FGB_CHECK(json.find("\"arguments\": \"--tray\"") != std::string::npos);
    FGB_CHECK(json.find("\"is_dashboard_overlay\": true") != std::string::npos);
    FGB_CHECK(json.find("\"source\": \"builtin\"") != std::string::npos);
}

FGB_TEST(steamvr_paths_match_packaging_layout) {
    const std::filesystem::path dir = "C:/apps/FaceGazeBridge";
    FGB_CHECK(manifest_path_for(dir) == dir / "app.vrmanifest");
    FGB_CHECK(dll_path_for("C:/SteamVR") ==
              std::filesystem::path{"C:/SteamVR/bin/win64/openvr_api.dll"});
}

FGB_TEST(steamvr_classify_init_errors) {
    FGB_CHECK(classify_init_error(0) == State::Off);
    FGB_CHECK(classify_init_error(100) == State::NotInstalled); // InstallationNotFound
    FGB_CHECK(classify_init_error(108) == State::NotRunning);   // HmdNotFound
    FGB_CHECK(classify_init_error(121) == State::NotRunning);   // NoServerForBackgroundApp
    FGB_CHECK(classify_init_error(9999) == State::Error);
    FGB_CHECK(std::string{state_name(State::NotInstalled)} == "not_installed");
    FGB_CHECK(std::string{state_name(State::NotRunning)} == "not_running");
    FGB_CHECK(std::string{state_name(State::On)} == "on");
}

// 没打开开关时，SteamVR 退出多少次都不该有动作
FGB_TEST(steamvr_exit_watch_stays_quiet_when_disabled) {
    ExitWatch watch;
    std::uint64_t now = 1000;
    for (int i = 0; i < 20; ++i, now += 1000) {
        FGB_CHECK(!watch.observe(false, false, now));
    }
}

// 用户先开 FGB、SteamVR 后起来：没看见过 vrserver 就不能判"它退出了"
FGB_TEST(steamvr_exit_watch_needs_a_sighting) {
    ExitWatch watch;
    FGB_CHECK(!watch.observe(true, false, 0));
    FGB_CHECK(!watch.saw_steamvr());
    FGB_CHECK(!watch.observe(true, false, 60000));
    FGB_CHECK(!watch.saw_steamvr());

    FGB_CHECK(!watch.observe(true, true, 61000));
    FGB_CHECK(watch.saw_steamvr());
}

// 默认无去抖时，看见过 SteamVR 后一旦消失应立即触发退出，只报一次
FGB_TEST(steamvr_exit_watch_exits_immediately_by_default) {
    ExitWatch watch;
    FGB_CHECK(!watch.observe(true, true, 0));
    FGB_CHECK(watch.observe(true, false, 100));
    FGB_CHECK(!watch.observe(true, false, 200));

    watch.reset();
    FGB_CHECK(!watch.saw_steamvr());
    FGB_CHECK(!watch.observe(true, false, 300));
}

// 显式指定去抖窗口时，消失到超时才算退出，中途回来（vrserver 自己重启）就重新计时
FGB_TEST(steamvr_exit_watch_debounces_vrserver_restart) {
    constexpr std::uint64_t kDebounceMs = 5000;
    ExitWatch watch{kDebounceMs};
    FGB_CHECK(!watch.observe(true, true, 0));

    // 消失 3 秒后又回来：仍在去抖窗口内，不算退出
    FGB_CHECK(!watch.observe(true, false, 1000));
    FGB_CHECK(!watch.observe(true, false, 3000));
    FGB_CHECK(!watch.observe(true, true, 4000));

    // 再消失，必须从这一刻重新数满 kDebounceMs
    FGB_CHECK(!watch.observe(true, false, 5000));
    FGB_CHECK(!watch.observe(true, false, 5000 + kDebounceMs - 1));
    FGB_CHECK(watch.observe(true, false, 5000 + kDebounceMs));
    // 只报一次：引擎没退成也不会每拍都报
    FGB_CHECK(!watch.observe(true, false, 5000 + kDebounceMs + 5000));

    watch.reset();
    FGB_CHECK(!watch.saw_steamvr());
    FGB_CHECK(!watch.observe(true, false, 100000)); // 复位后要重新看见过
}

// 开关中途关掉再打开：不能沿用上次的倒计时（否则一开就立刻退出）
FGB_TEST(steamvr_exit_watch_disable_clears_countdown) {
    constexpr std::uint64_t kDebounceMs = 5000;
    ExitWatch watch{kDebounceMs};
    FGB_CHECK(!watch.observe(true, true, 0));
    FGB_CHECK(!watch.observe(true, false, 1000));
    FGB_CHECK(!watch.observe(false, false, 2000));
    FGB_CHECK(!watch.observe(true, false, 3000));
    FGB_CHECK(!watch.observe(true, false, 3000 + kDebounceMs));
}

// 休眠恢复后 now_ms 可能跳变。跳变要重新计时，不能当成"消失很久了"直接退出
FGB_TEST(steamvr_exit_watch_handles_clock_jump_backwards) {
    constexpr std::uint64_t kDebounceMs = 5000;
    ExitWatch watch{kDebounceMs};
    FGB_CHECK(!watch.observe(true, true, 100000));
    FGB_CHECK(!watch.observe(true, false, 101000));
    FGB_CHECK(!watch.observe(true, false, 500));                     // 时间倒退
    FGB_CHECK(!watch.observe(true, false, 500 + kDebounceMs - 1));   // 重新计时中
    FGB_CHECK(watch.observe(true, false, 500 + kDebounceMs));
}

namespace {

struct FakeRuntimeState {
    int loads      = 0;
    int unloads    = 0;
    int inits      = 0;
    int shutdowns  = 0;
    int next_error = 0;
    bool active    = false;
    int sentinel   = 42;
};

FakeRuntimeState g_fake_rt;

void* fake_load(const std::filesystem::path&, std::string&) {
    ++g_fake_rt.loads;
    return &g_fake_rt;
}

void fake_unload(void*) noexcept {
    ++g_fake_rt.unloads;
}

std::uint32_t fake_init(void*, int, int& out_error) {
    ++g_fake_rt.inits;
    out_error = g_fake_rt.next_error;
    if (out_error == 0) {
        g_fake_rt.active = true;
        return 1;
    }
    return 0;
}

void fake_shutdown(void*) noexcept {
    ++g_fake_rt.shutdowns;
    g_fake_rt.active = false;
}

void* fake_interface(void*, const char*, int& out_error) {
    if (!g_fake_rt.active) {
        out_error = 101;
        return nullptr;
    }
    out_error = 0;
    return &g_fake_rt.sentinel;
}

const char* fake_symbol(void*, int error) {
    return error == 121 ? "VRInitError_Init_NoServerForBackgroundApp" : nullptr;
}

const char* fake_describe(void*, int error) {
    return error == 121 ? "No server for background app" : "Unknown error";
}

ClientRuntimeOps make_fake_ops() {
    g_fake_rt = FakeRuntimeState{};
    ClientRuntimeOps ops;
    ops.load      = &fake_load;
    ops.unload    = &fake_unload;
    ops.init      = &fake_init;
    ops.shutdown  = &fake_shutdown;
    ops.interface = &fake_interface;
    ops.symbol    = &fake_symbol;
    ops.describe  = &fake_describe;
    return ops;
}

} // namespace

FGB_TEST(steamvr_client_runtime_refcounts_and_keeps_session_alive) {
    ClientRuntime runtime{make_fake_ops()};

    ClientLease gaze_lease;
    int err = -1;
    std::string detail;
    FGB_CHECK(runtime.acquire("openvr_api.dll", 3, gaze_lease, err, detail));
    FGB_CHECK(err == 0);
    FGB_CHECK(gaze_lease.valid());
    FGB_CHECK(runtime.refcount() == 1);
    FGB_CHECK(runtime.generation() == 1);
    FGB_CHECK(g_fake_rt.loads == 1);
    FGB_CHECK(g_fake_rt.inits == 1);
    FGB_CHECK(g_fake_rt.active);

    // 模拟设置页调用 steamvr::Manager::probe() 获取并释放临时租约
    {
        ClientLease settings_lease;
        FGB_CHECK(runtime.acquire("openvr_api.dll", 3, settings_lease, err, detail));
        FGB_CHECK(settings_lease.valid());
        FGB_CHECK(settings_lease.generation() == gaze_lease.generation());
        FGB_CHECK(runtime.refcount() == 2);
        FGB_CHECK(g_fake_rt.loads == 1);
        FGB_CHECK(g_fake_rt.inits == 1);

        auto lock = settings_lease.lock_api();
        FGB_CHECK(static_cast<bool>(lock));
        int iface_err = -1;
        FGB_CHECK(lock.get_interface("IVRApplications_007", iface_err) == &g_fake_rt.sentinel);
        FGB_CHECK(iface_err == 0);
    }

    // 临时租约销毁后绝不能调用 VR_ShutdownInternal，持续持有的注视租约必须仍然有效
    FGB_CHECK(runtime.refcount() == 1);
    FGB_CHECK(g_fake_rt.shutdowns == 0);
    FGB_CHECK(g_fake_rt.unloads == 0);
    FGB_CHECK(g_fake_rt.active);
    {
        auto lock = gaze_lease.lock_api();
        FGB_CHECK(static_cast<bool>(lock));
        int iface_err = -1;
        FGB_CHECK(lock.get_interface("IVRSystem_022", iface_err) == &g_fake_rt.sentinel);
        FGB_CHECK(iface_err == 0);
    }

    // 最后一个租约释放后才真正执行 Shutdown + FreeLibrary
    gaze_lease.reset();
    FGB_CHECK(runtime.refcount() == 0);
    FGB_CHECK(g_fake_rt.shutdowns == 1);
    FGB_CHECK(g_fake_rt.unloads == 1);
    FGB_CHECK(!g_fake_rt.active);

    // 再次申请应重新加载并递增 generation
    ClientLease next_lease;
    FGB_CHECK(runtime.acquire("openvr_api.dll", 3, next_lease, err, detail));
    FGB_CHECK(next_lease.generation() == 2);
    FGB_CHECK(g_fake_rt.loads == 2);
    FGB_CHECK(g_fake_rt.inits == 2);
}

FGB_TEST(steamvr_client_runtime_init_failure_does_not_leak_ref) {
    ClientRuntime runtime{make_fake_ops()};
    g_fake_rt.next_error = 121;

    ClientLease lease;
    int err = 0;
    std::string detail;
    FGB_CHECK(!runtime.acquire("openvr_api.dll", 3, lease, err, detail));
    FGB_CHECK(!lease.valid());
    FGB_CHECK(err == 121);
    FGB_CHECK(detail == "VRInitError_Init_NoServerForBackgroundApp");
    FGB_CHECK(runtime.refcount() == 0);
    FGB_CHECK(g_fake_rt.loads == 1);
    FGB_CHECK(g_fake_rt.unloads == 1);
    FGB_CHECK(g_fake_rt.shutdowns == 0);
}

FGB_TEST(steamvr_client_runtime_concurrent_settings_probes_keep_gaze_alive) {
    ClientRuntime runtime{make_fake_ops()};
    ClientLease gaze_lease;
    int err = 0;
    std::string detail;
    FGB_CHECK(runtime.acquire("openvr_api.dll", 3, gaze_lease, err, detail));

    std::atomic<int> failures{0};
    std::thread probe_worker([&] {
        for (int i = 0; i < 64; ++i) {
            ClientLease temp;
            int p_err = 0;
            std::string p_detail;
            if (!runtime.acquire("openvr_api.dll", 3, temp, p_err, p_detail)) {
                failures.fetch_add(1);
                continue;
            }
            auto lock = temp.lock_api();
            int i_err = -1;
            if (!lock || lock.get_interface("IVRApplications_007", i_err) == nullptr ||
                i_err != 0) {
                failures.fetch_add(1);
            }
        }
    });

    for (int i = 0; i < 64; ++i) {
        auto lock = gaze_lease.lock_api();
        int i_err = -1;
        if (!lock || lock.get_interface("IVRSystem_022", i_err) == nullptr || i_err != 0) {
            failures.fetch_add(1);
        }
    }
    probe_worker.join();

    FGB_CHECK(failures.load() == 0);
    FGB_CHECK(g_fake_rt.shutdowns == 0);
    FGB_CHECK(runtime.refcount() == 1);
}

FGB_TEST(steamvr_server_connect_gate_blocks_warmup_and_access_denied) {
    FGB_CHECK(evaluate_server_gate(false, false, 999999) == ServerConnectGate::NotRunning);
    FGB_CHECK(evaluate_server_gate(false, true, 999999) == ServerConnectGate::NotRunning);
    FGB_CHECK(evaluate_server_gate(true, true, 999999) == ServerConnectGate::AccessDenied);
    FGB_CHECK(evaluate_server_gate(true, true, 0) == ServerConnectGate::AccessDenied);
    FGB_CHECK(evaluate_server_gate(true, false, 0) == ServerConnectGate::WarmingUp);
    FGB_CHECK(evaluate_server_gate(true, false, kSteamVrWarmupMs - 1) ==
              ServerConnectGate::WarmingUp);
    FGB_CHECK(evaluate_server_gate(true, false, kSteamVrWarmupMs) == ServerConnectGate::Ready);
    FGB_CHECK(evaluate_server_gate(true, false, 0, 0) == ServerConnectGate::Ready);
}

FGB_TEST(steamvr_probe_process_reports_absent_and_self_identity) {
    const fgb::ProcessProbe absent = fgb::probe_process(L"fgb_nonexistent_vrserver_12345.exe");
    FGB_CHECK(!absent.running);
    FGB_CHECK(!absent.access_denied);
    FGB_CHECK(absent.pid == 0);
    FGB_CHECK(absent.identity.empty());

    const fgb::ProcessProbe self = fgb::probe_process(L"fgb-tests.exe");
    FGB_CHECK(self.running);
    FGB_CHECK(!self.access_denied);
    FGB_CHECK(self.pid != 0);
    FGB_CHECK(self.identity.find(':') != std::string::npos);
}

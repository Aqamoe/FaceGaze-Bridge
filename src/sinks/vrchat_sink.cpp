#include "sinks/vrchat_sink.hpp"

#include "base/log.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace fgb {
namespace {

constexpr char kTag[] = "vrchat";

constexpr char kAddrNativePitchYaw[] = "/tracking/eye/LeftRightPitchYaw";

// avatar_source 用稳定 token 存，界面再翻译；日志里给中文。
const char* source_label(std::string_view token) noexcept {
    if (token == "oscquery") {
        return "OSCQuery";
    }
    if (token == "config") {
        return "配置文件";
    }
    if (token == "local") {
        return "本地配置";
    }
    if (token == "heuristic") {
        return "本地配置（启发式）";
    }
    if (token == "prefix") {
        return "固定前缀";
    }
    return "未知";
}
constexpr char kAddrNativeClosed[]   = "/tracking/eye/EyesClosedAmount";

// 一条参数消息的经验长度：地址 + 对齐 + 类型标签 + 参数 + bundle 长度前缀
constexpr std::size_t kEstimatedMessageSize = 72;
// 面捕 blob：地址(20) + 标签(4) + 长度(4) + 102 字节负载 + 对齐 + bundle 前缀，留足余量
constexpr std::size_t kFaceMessageSize = 160;

bool wants_group(ParamsMode mode, std::size_t group_index) noexcept {
    const bool is_v1 = group_index >= 2; // 0=v2 基础, 1=v2 派生, 2=v1
    switch (mode) {
    case ParamsMode::v2:
        return !is_v1;
    case ParamsMode::v1:
        return is_v1;
    case ParamsMode::both:
        return true;
    }
    return true;
}

} // namespace

const char* to_string(EyeOutputMode mode) noexcept {
    switch (mode) {
    case EyeOutputMode::parameters:
        return "parameters";
    case EyeOutputMode::native:
        return "native";
    case EyeOutputMode::both:
        return "both";
    }
    return "parameters";
}

bool parse_eye_output_mode(std::string_view text, EyeOutputMode& out) noexcept {
    if (text == "parameters") {
        out = EyeOutputMode::parameters;
        return true;
    }
    if (text == "native") {
        out = EyeOutputMode::native;
        return true;
    }
    if (text == "both") {
        out = EyeOutputMode::both;
        return true;
    }
    return false;
}

const char* to_string(ParamsMode mode) noexcept {
    switch (mode) {
    case ParamsMode::v2:
        return "v2";
    case ParamsMode::v1:
        return "v1";
    case ParamsMode::both:
        return "both";
    }
    return "v2";
}

bool parse_params_mode(std::string_view text, ParamsMode& out) noexcept {
    if (text == "v2") {
        out = ParamsMode::v2;
        return true;
    }
    if (text == "v1" || text == "legacy") {
        out = ParamsMode::v1;
        return true;
    }
    if (text == "both") {
        out = ParamsMode::both;
        return true;
    }
    return false;
}

const char* to_string(FaceOutputMode mode) noexcept {
    switch (mode) {
    case FaceOutputMode::auto_:
        return "auto";
    case FaceOutputMode::native:
        return "native";
    case FaceOutputMode::parameters:
        return "parameters";
    }
    return "auto";
}

bool parse_face_output_mode(std::string_view text, FaceOutputMode& out) noexcept {
    if (text == "auto") {
        out = FaceOutputMode::auto_;
        return true;
    }
    if (text == "native") {
        out = FaceOutputMode::native;
        return true;
    }
    if (text == "parameters" || text == "params") {
        out = FaceOutputMode::parameters;
        return true;
    }
    return false;
}

const char* to_string(EyeAngleSource source) noexcept {
    return source == EyeAngleSource::gaze ? "gaze" : "eyes";
}

bool parse_eye_angle_source(std::string_view text, EyeAngleSource& out) noexcept {
    if (text == "gaze") {
        out = EyeAngleSource::gaze;
        return true;
    }
    if (text == "eyes") {
        out = EyeAngleSource::eyes;
        return true;
    }
    return false;
}

const char* to_string(EyeEndpointsMode mode) noexcept {
    switch (mode) {
    case EyeEndpointsMode::auto_:
        return "auto";
    case EyeEndpointsMode::always:
        return "on";
    case EyeEndpointsMode::never:
        return "off";
    }
    return "auto";
}

bool parse_eye_endpoints_mode(std::string_view text, EyeEndpointsMode& out) noexcept {
    if (text == "auto") {
        out = EyeEndpointsMode::auto_;
        return true;
    }
    if (text == "on" || text == "always" || text == "true" || text == "1") {
        out = EyeEndpointsMode::always;
        return true;
    }
    if (text == "off" || text == "never" || text == "false" || text == "0") {
        out = EyeEndpointsMode::never;
        return true;
    }
    return false;
}

const char* to_string(OutputScope scope) noexcept {
    switch (scope) {
    case OutputScope::all:
        return "all";
    case OutputScope::upper_face:
        return "upper_face";
    case OutputScope::eyes_only:
        return "eyes_only";
    case OutputScope::lower_face:
        return "lower_face";
    }
    return "all";
}

bool parse_output_scope(std::string_view text, OutputScope& out) noexcept {
    if (text == "all") {
        out = OutputScope::all;
        return true;
    }
    if (text == "upper_face") {
        out = OutputScope::upper_face;
        return true;
    }
    if (text == "eyes_only") {
        out = OutputScope::eyes_only;
        return true;
    }
    if (text == "lower_face") {
        out = OutputScope::lower_face;
        return true;
    }
    return false;
}

bool scope_allows_region(OutputScope scope, params::ParamRegion region) noexcept {
    switch (scope) {
    case OutputScope::all:
        return true;
    case OutputScope::upper_face:
        return region == params::ParamRegion::Eye || region == params::ParamRegion::Brow;
    case OutputScope::eyes_only:
        return region == params::ParamRegion::Eye;
    case OutputScope::lower_face:
        return region == params::ParamRegion::LowerFace;
    }
    return true;
}

bool scope_allows_eyes(OutputScope scope) noexcept {
    return scope != OutputScope::lower_face;
}

VrchatSink::VrchatSink(VrchatSinkConfig config)
    : config_(std::move(config)),
      enabled_(config_.enabled),
      output_scope_(config_.output_scope) {
    reset_dedup();
}

VrchatSink::~VrchatSink() { stop(); }

void VrchatSink::set_enabled(bool enabled) noexcept {
    const bool previous = enabled_.exchange(enabled, std::memory_order_relaxed);
    if (previous == enabled) {
        return;
    }
    // 关掉只停发送：watcher 与地址解析还要继续，否则换头像后参数页会一直是旧数据
    FGB_INFO(kTag, enabled ? "OSC 输出已恢复" : "OSC 输出已关闭（头像参数发现继续）");
}

void VrchatSink::set_output_scope(OutputScope scope) noexcept {
    const OutputScope previous = output_scope_.exchange(scope, std::memory_order_relaxed);
    if (previous == scope) {
        return;
    }
    scope_reset_dedup_.store(true, std::memory_order_release);
    FGB_INFO(kTag, "OSC 输出区域已切换：%s → %s", to_string(previous), to_string(scope));
    if (scope != OutputScope::all && config_.face_mode == FaceOutputMode::native) {
        FGB_WARN(kTag, "分区域输出不支持 102 字节原生面捕 %s，已改用 avatar 参数",
                 kAddrNativeFace);
    }
}

void VrchatSink::map_target_groups() {
    // 目标列表与 catalog 同序，按参数逐个对齐即可，不需要额外查找
    target_group_.assign(router_.targets().size(), 0);
    target_region_.assign(router_.targets().size(), params::ParamRegion::LowerFace);
    std::size_t slot             = 0;
    const auto groups            = params::groups();
    const auto& targets          = router_.targets();
    for (std::size_t g = 0; g < groups.size(); ++g) {
        for (const params::ParamEntry& entry : groups[g].entries) {
            while (slot < targets.size() && targets[slot].entry == &entry) {
                target_group_[slot]  = static_cast<std::uint8_t>(g);
                target_region_[slot] = entry.region;
                ++slot;
            }
        }
    }
}

void VrchatSink::reset_dedup() noexcept {
    last_values_.assign(router_.targets().size(), 0.0f);
    sent_.assign(router_.targets().size(), 0);
    for (float& v : last_native_pitch_yaw_) {
        v = 0.0f;
    }
    last_native_closed_ = 0.0f;
    native_sent_        = false;
    last_face_bytes_.fill(0);
    face_native_sent_   = false;
    throttle_.reset();
    last_heartbeat_ns_  = 0;
}

bool VrchatSink::wants_face_native() const noexcept {
    // 102 字节原生面捕 blob 不支持局部更新，分区域输出时必须回退到 avatar 参数
    if (output_scope_.load(std::memory_order_relaxed) != OutputScope::all) {
        return false;
    }
    switch (config_.face_mode) {
    case FaceOutputMode::native:
        return true;
    case FaceOutputMode::parameters:
        return false;
    case FaceOutputMode::auto_:
        return avatar_face_native_;
    }
    return false;
}

void VrchatSink::bind_avatar_locked(const params::AvatarConfig& config, std::string_view source) {
    const bool was_native_face = wants_face_native();

    router_.bind(config);
    avatar_name_   = config.name;
    avatar_id_     = config.id;
    avatar_source_ = source;
    bound_via_oscquery_.store(source == "oscquery");

    avatar_face_native_       = config.full_face_tracking;
    avatar_face_native_known_ = config.full_face_tracking_known;
    face_native_sent_         = false;

    if (config.full_face_tracking &&
        output_scope_.load(std::memory_order_relaxed) != OutputScope::all &&
        !partial_scope_native_skip_logged_) {
        partial_scope_native_skip_logged_ = true;
        FGB_INFO(kTag,
                 "头像「%s」启用了原生面捕，但当前为分区域输出（%s）："
                 "已禁用 102 字节 %s 并改走 avatar 参数",
                 config.name.c_str(), to_string(output_scope_.load(std::memory_order_relaxed)),
                 kAddrNativeFace);
    }

    // 只在通道真的换了的时候说话：换头像很频繁，每条都刷屏没意义
    const bool now_native_face = wants_face_native();
    if (now_native_face != was_native_face) {
        if (now_native_face) {
            FGB_INFO(kTag, "头像「%s」启用了原生面捕：表情改走 %s（%zu 字节 blob）",
                     config.name.c_str(), kAddrNativeFace, kNativeFaceBytes);
        } else {
            FGB_INFO(kTag, "头像「%s」没有启用原生面捕：表情改走 avatar 参数",
                     config.name.c_str());
        }
    }
}

void VrchatSink::use_fallback() {
    const bool was_native_face = wants_face_native();
    router_.use_fallback(config_.fallback_prefix);
    avatar_name_.clear();
    avatar_id_.clear();
    avatar_source_            = "prefix";
    avatar_face_native_       = false;
    avatar_face_native_known_ = false;
    face_native_sent_         = false;
    if (was_native_face && config_.face_mode == FaceOutputMode::auto_) {
        FGB_INFO(kTag, "没有头像参数表，无法确认原生面捕：表情回退到 avatar 参数（固定前缀）");
    }
}

void VrchatSink::resolve_addresses() {
    using Clock = std::chrono::steady_clock;

    if (!config_.discover_avatar && config_.avatar_config.empty()) {
        std::unique_lock lock(router_mutex_);
        use_fallback();
        return;
    }

    // 1. 显式指定的配置文件优先
    if (!config_.avatar_config.empty()) {
        params::AvatarConfig cfg;
        if (params::load_avatar_file(config_.avatar_config, cfg)) {
            std::unique_lock lock(router_mutex_);
            bind_avatar_locked(cfg, "config");
            return;
        }
        FGB_WARN(kTag, "无法解析指定的头像配置 %s，改用自动发现", config_.avatar_config.c_str());
    }

    // 2. OSCQuery：mDNS 找到 VRChat 的动态 HTTP 端口，树里直接带当前头像与参数
    if (config_.use_oscquery) {
        std::string base = params::normalize_oscquery_base_url(config_.oscquery_url);
        std::string fallback_loopback;
        std::string error;
        if (base.empty()) {
            params::OscQueryEndpoint endpoint;
            if (params::discover_oscquery_endpoint(endpoint, error, config_.oscquery_timeout_ms)) {
                base              = endpoint.base_url();
                fallback_loopback = endpoint.loopback_base_url();
            } else {
                next_discovery_ = Clock::now() + std::chrono::seconds(3);
            }
        }
        if (!base.empty()) {
            // 端点留着：头像可能只是还没加载完，watcher 每 2 s 直接重试 HTTP，
            // 不用重新走一遍 mDNS；端点真的失效时 watcher 会清掉它。
            oscquery_base_url_          = base;
            oscquery_full_ft_supported_ = true;
            params::AvatarConfig cfg;
            const int timeout = std::max(config_.oscquery_timeout_ms, 1500);
            bool fetched      = params::fetch_oscquery_avatar(base, cfg, error, timeout);
            if (!fetched && !fallback_loopback.empty() && fallback_loopback != base) {
                if (params::fetch_oscquery_avatar(fallback_loopback, cfg, error, timeout)) {
                    oscquery_base_url_ = fallback_loopback;
                    fetched            = true;
                }
            }
            if (fetched) {
                next_discovery_              = {};
                last_oscquery_full_ft_known_ = cfg.full_face_tracking_known;
                last_oscquery_full_ft_       = cfg.full_face_tracking;
                oscquery_full_ft_supported_  = cfg.full_face_tracking_known;
                std::unique_lock lock(router_mutex_);
                bind_avatar_locked(cfg, "oscquery");
                FGB_INFO(kTag, "OSCQuery 已绑定头像「%s」：%zu 个参数 / %zu 条 OSC 目标（%s）",
                         cfg.name.c_str(), router_.param_count(), router_.targets().size(),
                         oscquery_base_url_.c_str());
                return;
            }
            FGB_INFO(kTag, "OSCQuery 端点可用但拉取参数表失败（%s），先用本地配置",
                     error.c_str());
        }
    }

    // 3. 从 VRChat 日志读出当前穿着的头像 ID，精确定位
    //
    // 这里不能靠"最近修改的文件"：加载头像不更新 config.json 的 mtime，
    // 实测那份配置停在半个月前。日志里的 `Saving Avatar Data:` 才是当下的事实。
    const std::string root       = params::default_osc_root();
    const std::string current_id = params::current_avatar_id();
    params::AvatarConfig current;
    if (!current_id.empty() && params::load_avatar_by_id(root, current_id, current)) {
        std::unique_lock lock(router_mutex_);
        bind_avatar_locked(current, "local");
        if (router_.matched() == 0) {
            FGB_WARN(kTag, "当前头像「%s」没有任何面捕参数——表情不会动是正常的，"
                           "需要给这个模型加 FT 参数（或用支持面捕的模型）",
                     current.name.c_str());
        }
        return;
    }
    FGB_INFO(kTag, "未能从 VRChat 日志确认当前头像（%s），改用启发式挑选",
             current_id.empty() ? "日志里没有 Saving Avatar Data" : current_id.c_str());

    // 4. 兜底：在最近改动的若干配置里挑最像面捕头像的那份
    const params::AvatarPick pick = params::pick_avatar(root);

    if (pick.valid && pick.v2_param_count >= 8) {
        std::unique_lock lock(router_mutex_);
        bind_avatar_locked(pick.config, "heuristic");
        return;
    }

    FGB_WARN(kTag, "没找到带面捕参数的头像配置（%s，最近 %zu 份里最多只有 %zu 个 v2 参数），"
                   "回退到固定前缀 %s——如果表情不动，多半是这个前缀和头像里的参数名不一致",
             root.c_str(), static_cast<std::size_t>(8), pick.v2_param_count,
             config_.fallback_prefix.c_str());
    std::unique_lock lock(router_mutex_);
    use_fallback();
}

bool VrchatSink::start() {
    if (!socket_.open_sender()) {
        FGB_ERROR(kTag, "无法创建 UDP socket");
        return false;
    }
    resolve_addresses();
    {
        std::unique_lock lock(router_mutex_);
        map_target_groups();
        reset_dedup();
        last_seen_avatar_id_ = avatar_id_;
    }
    started_ = true;
    if (config_.discover_avatar && config_.avatar_poll_ms > 0) {
        start_watcher();
    }
    const OutputScope scope = output_scope_.load(std::memory_order_relaxed);
    FGB_INFO(kTag, "输出到 %s:%u，眼追模式 %s，参数集 %s，表情通道 %s，输出区域 %s",
             config_.host.c_str(), static_cast<unsigned>(config_.port),
             to_string(config_.eye_mode), to_string(config_.params_mode),
             to_string(config_.face_mode), to_string(scope));
    if (scope != OutputScope::all && config_.face_mode == FaceOutputMode::native) {
        FGB_WARN(kTag, "分区域输出（%s）不支持 102 字节原生面捕 %s，已改用 avatar 参数",
                 to_string(scope), kAddrNativeFace);
    }
    return true;
}

void VrchatSink::stop() noexcept {
    started_ = false;
    watcher_stop_.store(true);
    watcher_wake_.notify_all();
    if (watcher_.joinable()) {
        watcher_.join();
    }
    watcher_stop_.store(false);
    reload_requested_.store(false);
    socket_.close();
}

void VrchatSink::reload_avatar() {
    // 实际重绑发生在引擎线程：控制线程直接改 router_ 会和 120 Hz 的 submit 抢数据
    reload_requested_.store(true);
    watcher_wake_.notify_all();
}

void VrchatSink::start_watcher() {
    watcher_stop_.store(false);
    watcher_ = std::thread([this] { watch_avatars(); });
}

void VrchatSink::watch_avatars() {
    std::unique_lock lock(watcher_mutex_);
    while (!watcher_stop_.load(std::memory_order_acquire)) {
        watcher_wake_.wait_for(lock, std::chrono::milliseconds(config_.avatar_poll_ms), [this] {
            return watcher_stop_.load() || reload_requested_.load();
        });
        if (watcher_stop_.load()) {
            break;
        }
        const bool force = reload_requested_.exchange(false);
        lock.unlock();
        poll_avatar_once(force);
        lock.lock();
    }
}

void VrchatSink::poll_avatar_once(bool force) {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();

    if (config_.use_oscquery) {
        if (oscquery_base_url_.empty()) {
            if (!config_.oscquery_url.empty()) {
                oscquery_base_url_          = params::normalize_oscquery_base_url(config_.oscquery_url);
                oscquery_full_ft_supported_ = true;
            } else if (force || now >= next_discovery_) {
                params::OscQueryEndpoint endpoint;
                std::string error;
                if (params::discover_oscquery_endpoint(endpoint, error, config_.oscquery_timeout_ms)) {
                    oscquery_base_url_          = endpoint.base_url();
                    oscquery_full_ft_supported_ = true;
                    // 若 A 记录给出非回环地址导致探测失败，下一跳还会自动切回 127.0.0.1
                    std::string probe_id;
                    const std::string loopback = endpoint.loopback_base_url();
                    if (loopback != oscquery_base_url_ &&
                        !params::fetch_oscquery_avatar_change(oscquery_base_url_, probe_id, error,
                                                              config_.oscquery_timeout_ms) &&
                        params::fetch_oscquery_avatar_change(loopback, probe_id, error,
                                                             config_.oscquery_timeout_ms)) {
                        oscquery_base_url_ = loopback;
                    }
                    next_discovery_ = {};
                } else {
                    next_discovery_ = now + std::chrono::seconds(3);
                }
            }
        }

        if (!oscquery_base_url_.empty()) {
            std::string id;
            std::string error;
            if (params::fetch_oscquery_avatar_change(oscquery_base_url_, id, error,
                                                     config_.oscquery_timeout_ms)) {
                // 同一个头像 ID 通常不用重拉整棵树；但：
                // 1) 当前绑的是本地 JSON（OSCQuery 刚恢复）时要升级来源；
                // 2) 头像切换瞬间 / Build & Test 同 ID 重载时，avatarfullfacetracking 可能晚于
                //    /avatar/change 才就绪或翻转，所以 auto 模式下需继续盯一眼该布尔节点。
                bool full_ft_changed = false;
                if (!force && bound_via_oscquery_.load() && !id.empty() &&
                    id == last_seen_avatar_id_) {
                    if (config_.face_mode == FaceOutputMode::auto_ && oscquery_full_ft_supported_) {
                        bool full_ft = false;
                        std::string ft_error;
                        if (params::fetch_oscquery_full_face_tracking(
                                oscquery_base_url_, full_ft, ft_error,
                                config_.oscquery_timeout_ms)) {
                            full_ft_changed =
                                !last_oscquery_full_ft_known_ || full_ft != last_oscquery_full_ft_;
                        } else if (ft_error.find("HTTP 404") != std::string::npos) {
                            oscquery_full_ft_supported_ = false;
                        }
                    }
                    if (!full_ft_changed) {
                        return;
                    }
                }

                params::AvatarConfig cfg;
                const int timeout = std::max(config_.oscquery_timeout_ms, 1500);
                if (params::fetch_oscquery_avatar(oscquery_base_url_, cfg, error, timeout)) {
                    if (cfg.id.empty()) {
                        cfg.id = id;
                    }
                    last_oscquery_full_ft_known_ = cfg.full_face_tracking_known;
                    last_oscquery_full_ft_       = cfg.full_face_tracking;
                    oscquery_full_ft_supported_  = cfg.full_face_tracking_known;
                    const std::string previous = last_seen_avatar_id_;
                    last_seen_avatar_id_       = cfg.id;
                    if (!previous.empty() && previous != cfg.id) {
                        FGB_INFO(kTag, "头像已切换：%s → %s（OSCQuery）", previous.c_str(),
                                 cfg.id.c_str());
                    }
                    publish_avatar(std::move(cfg), "oscquery");
                    return;
                }

                // 树拉不到时退回本地配置（Build & Test 头像有时没有本地 JSON）
                params::AvatarConfig local;
                if (!id.empty() && params::load_avatar_by_id(params::default_osc_root(), id, local)) {
                    last_seen_avatar_id_         = id;
                    last_oscquery_full_ft_known_ = false;
                    last_oscquery_full_ft_       = false;
                    publish_avatar(std::move(local), "local");
                    return;
                }

                if (config_.oscquery_url.empty()) {
                    oscquery_base_url_.clear();
                    oscquery_full_ft_supported_ = true;
                    next_discovery_             = now + std::chrono::seconds(2);
                }
            } else if (config_.oscquery_url.empty()) {
                // VRChat 重启后 OSCQuery 端口会变，清掉端点让下一轮重新 mDNS
                oscquery_base_url_.clear();
                oscquery_full_ft_supported_ = true;
                next_discovery_             = now + std::chrono::seconds(2);
            }
        }
    }

    poll_avatar_from_log(force);
}

void VrchatSink::poll_avatar_from_log(bool force) {
    const std::string id = params::current_avatar_id();
    if (id.empty() || (!force && id == last_seen_avatar_id_)) {
        return;
    }
    params::AvatarConfig cfg;
    if (!params::load_avatar_by_id(params::default_osc_root(), id, cfg)) {
        return;
    }
    last_seen_avatar_id_ = id;
    publish_avatar(std::move(cfg), "local");
}

void VrchatSink::publish_avatar(params::AvatarConfig config, std::string source) {
    {
        std::lock_guard lock(pending_mutex_);
        pending_.config = std::move(config);
        pending_.source = std::move(source);
    }
    pending_seq_.fetch_add(1, std::memory_order_release);
}

void VrchatSink::apply_pending_avatar() {
    if (pending_seq_.load(std::memory_order_acquire) == applied_seq_) {
        return;
    }

    PendingAvatar pending;
    std::uint64_t seq = 0;
    {
        std::lock_guard lock(pending_mutex_);
        pending = pending_;
        seq     = pending_seq_.load(std::memory_order_relaxed);
    }
    std::unique_lock lock(router_mutex_);
    bind_avatar_locked(pending.config, pending.source);
    map_target_groups();
    reset_dedup();
    applied_seq_ = seq;
    FGB_INFO(kTag, "头像参数已更新（%s）：「%s」%zu 个参数 / %zu 条 OSC 目标",
             source_label(pending.source), pending.config.name.c_str(), router_.param_count(),
             router_.targets().size());
}

RouterStatus VrchatSink::status() const {
    std::shared_lock lock(router_mutex_);
    RouterStatus status;
    status.bound        = router_.bound_to_avatar();
    status.matched      = router_.matched();
    status.param_count  = router_.param_count();
    status.target_count = router_.targets().size();
    status.binary_count = router_.binary_param_count();
    status.avatar_name  = avatar_name_;
    status.avatar_id    = avatar_id_;
    status.avatar_source = avatar_source_;
    status.face_native       = wants_face_native();
    status.face_native_known = avatar_face_native_known_;
    status.output_scope      = output_scope_.load(std::memory_order_relaxed);
    // 眼动遥测：这些是"引擎线程这一帧实际做了什么"，不是配置
    status.eye_blob            = eye_blob_on_.load(std::memory_order_relaxed);
    status.eye_params          = eye_params_on_.load(std::memory_order_relaxed);
    status.eye_endpoints       = eye_endpoints_on_.load(std::memory_order_relaxed);
    status.eye_gaze_channel    = eye_gaze_channel_.load(std::memory_order_relaxed);
    status.eye_angles_from_gaze = eye_angles_from_gaze_.load(std::memory_order_relaxed);
    return status;
}

std::vector<std::uint8_t> VrchatSink::bound_flags() const {
    std::shared_lock lock(router_mutex_);
    std::vector<std::uint8_t> out(router_.total(), 0);
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = router_.bound(i) ? 1 : 0;
    }
    return out;
}

std::vector<std::string> VrchatSink::bound_addresses() const {
    std::shared_lock lock(router_mutex_);
    std::vector<std::string> out(router_.total());
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = std::string{router_.address(i)};
    }
    return out;
}

void VrchatSink::flush(osc::BundleWriter& writer) noexcept {
    if (writer.empty()) {
        return;
    }
    const auto data = writer.data();
    if (socket_.send_to(data, config_.host, config_.port)) {
        ++stats_.messages;
        stats_.bytes += data.size();
    } else {
        ++stats_.errors;
    }
    writer.reset();
    writer.begin_bundle();
}

void VrchatSink::emit_value(osc::BundleWriter& writer, std::size_t slot, std::string_view address,
                            params::ParamKind kind, float value, bool force) noexcept {
    if (address.empty() || slot >= sent_.size()) {
        ++stats_.suppressed;
        return;
    }
    if (!std::isfinite(value)) {
        return;
    }

    const bool changed = kind == params::ParamKind::Bool
                             ? (sent_[slot] == 0) || ((value >= 0.5f) != (last_values_[slot] >= 0.5f))
                             : (sent_[slot] == 0) ||
                                   std::fabs(value - last_values_[slot]) >= config_.shape_epsilon;
    if (!force && !changed) {
        ++stats_.suppressed;
        return;
    }

    if (writer.size() + kEstimatedMessageSize > config_.max_datagram) {
        flush(writer);
    }

    const bool ok = kind == params::ParamKind::Bool
                        ? writer.write_bool(address, value >= 0.5f)
                        : [&]() {
                              const float one[1] = {value};
                              return writer.write_floats(address, one);
                          }();
    if (ok) {
        last_values_[slot] = value;
        sent_[slot]        = 1;
    }
}

namespace {

// /tracking/eye/* 原生眼追通道已经接管的眼动方向与眼睑开合参数；
// EyeOutputMode::native 模式下跳过它们，但仍继续发送嘴/眉/颊/舌等表情参数。
bool is_native_covered_eye_param(std::string_view name) noexcept {
    static constexpr std::string_view kCovered[] = {
        "EyeX",          "EyeY",           "EyeLeftX",       "EyeLeftY",
        "EyeRightX",     "EyeRightY",      "EyeOpen",        "EyeOpenLeft",
        "EyeOpenRight",  "EyeClosed",      "EyeClosedLeft",  "EyeClosedRight",
        "EyeLid",        "EyeLidLeft",     "EyeLidRight",    "EyesX",
        "EyesY",         "LeftEyeX",       "LeftEyeY",       "RightEyeX",
        "RightEyeY",     "LeftEyeLid",     "RightEyeLid",    "CombinedEyeLid",
    };
    for (const std::string_view item : kCovered) {
        if (name == item) {
            return true;
        }
    }
    return false;
}

} // namespace

void VrchatSink::emit_params(osc::BundleWriter& writer, const params::EvalContext& ctx,
                             bool force, bool skip_eye_params, OutputScope scope) noexcept {
    const auto& targets = router_.targets();
    const params::ParamEntry* cached  = nullptr;
    float value                       = 0.0f;

    for (std::size_t slot = 0; slot < targets.size(); ++slot) {
        const params::OutputTarget& target = targets[slot];
        if (target.entry == nullptr || slot >= target_group_.size() ||
            slot >= target_region_.size() ||
            !wants_group(config_.params_mode, target_group_[slot]) ||
            !scope_allows_region(scope, target_region_[slot])) {
            continue;
        }
        if (skip_eye_params && is_native_covered_eye_param(target.entry->name)) {
            continue;
        }
        // 目标按参数聚在一起，同一个参数的多条目标只算一次
        if (target.entry != cached) {
            value  = target.entry->eval(ctx);
            cached = target.entry;
        }

        using Kind = params::OutputTarget::Kind;
        switch (target.kind) {
        case Kind::Float:
        case Kind::Bool:
            emit_value(writer, slot, target.address,
                       target.kind == Kind::Bool ? params::ParamKind::Bool
                                                 : params::ParamKind::Float,
                       value, force);
            break;
        case Kind::Negative:
            emit_value(writer, slot, target.address, params::ParamKind::Bool,
                       value < 0.0f ? 1.0f : 0.0f, force);
            break;
        case Kind::BinaryBit: {
            const bool bit = params::binary_bit(value, target.shift, target.bit_count,
                                                target.has_negative);
            emit_value(writer, slot, target.address, params::ParamKind::Bool, bit ? 1.0f : 0.0f,
                       force);
            break;
        }
        }
    }
}

void VrchatSink::emit_eye_native(osc::BundleWriter& writer, const FaceFrame& frame,
                                 const GazeState* gaze, bool force) noexcept {
    // 角度口径与 v1/v2 参数、原生 blob 共用 eye_look_angles_deg（ADR-0042 P1.6）。
    // VRChat 约定：pitch 正值 = 向下。我们内部正值 = 向上，这里取负。
    const Vec2 look_l = eye_look_angles_deg(frame, gaze, false);
    const Vec2 look_r = eye_look_angles_deg(frame, gaze, true);
    const float vals[4] = {
        -look_l.x,
        look_l.y,
        -look_r.x,
        look_r.y,
    };
    const float closed = clamp01(0.5f * ((1.0f - frame.eyes.left.openness) +
                                         (1.0f - frame.eyes.right.openness)));

    bool changed = !native_sent_ || force;
    for (std::size_t i = 0; i < 4; ++i) {
        if (std::fabs(vals[i] - last_native_pitch_yaw_[i]) > config_.gaze_epsilon) {
            changed = true;
        }
    }
    if (std::fabs(closed - last_native_closed_) > config_.gaze_epsilon) {
        changed = true;
    }
    if (!changed) {
        ++stats_.suppressed;
        return;
    }

    if (writer.size() + kEstimatedMessageSize * 2 > config_.max_datagram) {
        flush(writer);
    }
    if (writer.write_floats(kAddrNativePitchYaw, vals)) {
        const float one[1] = {closed};
        if (writer.write_floats(kAddrNativeClosed, one)) {
            for (std::size_t i = 0; i < 4; ++i) {
                last_native_pitch_yaw_[i] = vals[i];
            }
            last_native_closed_ = closed;
            native_sent_        = true;
        }
    }
}

void VrchatSink::emit_face_native(osc::BundleWriter& writer, const FaceFrame& frame,
                                  const GazeState* gaze, bool force) noexcept {
    std::array<std::uint8_t, kNativeFaceBytes> payload{};
    build_native_face_payload(frame, gaze, config_.eye_full_scale_deg, payload);

    // 内容没变就省一包；唯一不能省的是心跳——追踪侧停发是否会让 VRChat 回落到
    // 默认表情没有官方说明，1 Hz 的心跳让这个问题不存在。
    if (!force && face_native_sent_ && payload == last_face_bytes_) {
        ++stats_.suppressed;
        return;
    }

    if (writer.size() + kFaceMessageSize > config_.max_datagram) {
        flush(writer);
    }

    // blob 的负载是纯字节数组，长度必须严格 102：VRChat 对长度不符的消息整条丢弃
    const std::span<const std::byte> bytes{
        reinterpret_cast<const std::byte*>(payload.data()), payload.size()};
    if (!writer.begin_message(kAddrNativeFace, ",b") || !writer.add_blob(bytes) ||
        !writer.end_message()) {
        ++stats_.errors;
        return;
    }

    last_face_bytes_  = payload;
    face_native_sent_ = true;
}

void VrchatSink::submit(const FaceFrame& frame, const GazeState& gaze, std::uint64_t now_ns) {
    if (!started_) {
        return;
    }
    // 头像切换/手动重读在引擎线程落地，控制面只发布"待应用"的配置
    apply_pending_avatar();
    std::shared_lock avatar_lock(router_mutex_);

    // 输出区域热切换后清空去重缓存：被重新开启的区域下一帧立即发送，
    // 被关闭的区域直接停发且不补写 0（避免抹掉另一软件的输出）。
    if (scope_reset_dedup_.exchange(false, std::memory_order_acq_rel)) {
        reset_dedup();
    }

    // 关掉 OSC 输出时仍然走上面的头像重绑；这里直接返回，不计节流也不累计发送统计
    if (!enabled_.load(std::memory_order_relaxed)) {
        // 界面上"眼动通道"要跟着变空，否则关掉之后还显示着上次的组合
        eye_blob_on_.store(false, std::memory_order_relaxed);
        eye_params_on_.store(false, std::memory_order_relaxed);
        eye_endpoints_on_.store(false, std::memory_order_relaxed);
        eye_angles_from_gaze_.store(false, std::memory_order_relaxed);
        eye_gaze_channel_.store(false, std::memory_order_relaxed);
        return;
    }

    if (!throttle_.due(now_ns, config_.min_interval_ns)) {
        return;
    }

    const bool heartbeat =
        last_heartbeat_ns_ == 0 || (now_ns - last_heartbeat_ns_) >= config_.heartbeat_ns;

    std::byte buffer[kScratchSize];
    osc::BundleWriter writer{buffer};
    if (!writer.begin_bundle()) {
        ++stats_.errors;
        return;
    }

    const OutputScope scope = output_scope_.load(std::memory_order_relaxed);
    const bool allow_eyes   = scope_allows_eyes(scope);

    // 原生面捕头像上没有 FT/v2 参数，发出去只会打在空地址上；
    // 反过来老模型上没有原生面捕系统，blob 会被整条忽略。所以两条通道互斥。
    // 分区域输出时 wants_face_native() 必然为 false，不会发送整包 blob。
    const bool face_native = wants_face_native();

    const bool want_eye_params =
        allow_eyes && !face_native && (config_.eye_mode == EyeOutputMode::parameters ||
                                       config_.eye_mode == EyeOutputMode::both);
    const bool want_params = !face_native;
    // 眼动端点要不要发。blob 的前 14 字节就是眼动，再发一份 /tracking/eye/* 等于
    // 同一份数据喂两条通道（VRChat 文档：眼动地址一次只能一个），参考实现 VRCFT
    // 也只发 blob。两条一起驱动会把眼球顶到极限，表现是「眼动只有 0/1」。
    // 仅下半脸模式下无论 eye_endpoints 如何配置都不发眼动端点。
    bool want_native_eye = false;
    if (allow_eyes) {
        switch (config_.eye_endpoints) {
        case EyeEndpointsMode::always:
            want_native_eye = true;
            break;
        case EyeEndpointsMode::never:
            want_native_eye = false;
            break;
        case EyeEndpointsMode::auto_:
            want_native_eye = !face_native && (config_.eye_mode == EyeOutputMode::native ||
                                               config_.eye_mode == EyeOutputMode::both);
            if (face_native && !eye_endpoints_skip_logged_) {
                // 只记一次：这不是错误，是「blob 已经把眼动带走了」的设计决定
                eye_endpoints_skip_logged_ = true;
                FGB_INFO(kTag, "原生面捕 blob 已带眼动，跳过 /tracking/eye/*（眼骨旋转头像"
                               "可在多份输出设置里把 eye_endpoints 设为 on 恢复）");
            }
            break;
        }
    }

    // 眼动角度取自哪条通道。nullptr = 只用眼睛通道（输出设置里选 eyes）；
    // 非空也只是"允许用规范角度"，本帧没有独立注视通道或正在眨眼保持时照样回退。
    const GazeState* look_gaze = config_.eye_angles == EyeAngleSource::gaze ? &gaze : nullptr;

    // 遥测：界面要能回答"眼动现在是什么在驱动"，只看配置答不了（blob 会顶掉端点，
    // gaze 也可能本帧回退）。这里记的是这一帧真正的选择。
    const bool eye_emitted = face_native || want_eye_params || want_native_eye;
    eye_blob_on_.store(face_native, std::memory_order_relaxed);
    eye_params_on_.store(!face_native && want_eye_params, std::memory_order_relaxed);
    eye_endpoints_on_.store(want_native_eye, std::memory_order_relaxed);
    eye_gaze_channel_.store(frame.has_channel(channel::kGaze), std::memory_order_relaxed);
    eye_angles_from_gaze_.store(
        eye_emitted && (eye_look_uses_gaze(frame, look_gaze, false) ||
                        eye_look_uses_gaze(frame, look_gaze, true)),
        std::memory_order_relaxed);

    if (face_native) {
        emit_face_native(writer, frame, look_gaze, heartbeat);
    } else if (want_params) {
        const params::EvalContext ctx{frame, config_.eye_full_scale_deg, look_gaze};
        emit_params(writer, ctx, heartbeat, /*skip_eye_params=*/!want_eye_params, scope);
    }

    if (want_native_eye) {
        emit_eye_native(writer, frame, look_gaze, heartbeat);
    }

    flush(writer);

    if (heartbeat) {
        last_heartbeat_ns_ = now_ns;
    }
}

} // namespace fgb

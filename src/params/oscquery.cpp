#include "params/oscquery.hpp"

#include "base/json_value.hpp"
#include "base/log.hpp"
#include "net/http_client.hpp"
#include "net/mdns.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

namespace fgb::params {
namespace {

constexpr char kTag[]          = "oscquery";
constexpr char kService[]      = "_oscjson._tcp.local";
constexpr char kParamRoot[]    = "/avatar/parameters/";
constexpr std::size_t kMaxBody = 4u * 1024u * 1024u;

std::string lower_ascii(std::string_view text) {
    std::string out{text};
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

bool number_to_int(double number, int& out) noexcept {
    if (!std::isfinite(number)) {
        return false;
    }
    const double truncated = std::trunc(number);
    if (truncated != number) {
        return false;
    }
    if (number < static_cast<double>(std::numeric_limits<int>::min()) ||
        number > static_cast<double>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(number);
    return true;
}

// OSCQuery 节点只用到 FULL_PATH / TYPE / ACCESS / VALUE / CONTENTS；
// 其余字段一律跳过，避免被 VRChat 以后加字段搞崩。
struct Node {
    std::string full_path;
    std::string type;
    std::string value_string;
    // 布尔节点的 VALUE 是裸 true/false（或 `[true]`），不是字符串——原生面捕标记就走这条；
    // 少数实现会给 [1]/[0] 或省略 VALUE 靠 TYPE:"T"/"F" 表达。
    bool value_bool     = false;
    bool has_bool_value = false;
    int value_int       = 0;
    bool has_int_value  = false;
    int access          = 0;
    bool has_access     = false;
    std::vector<Node> children;
};

void capture_scalar_value(const json::Value& value, Node& node) {
    if (value.is_string()) {
        node.value_string = value.string;
    } else if (value.is_bool()) {
        node.value_bool     = value.boolean;
        node.has_bool_value = true;
    } else if (value.is_number()) {
        int as_int = 0;
        if (number_to_int(value.number, as_int)) {
            node.value_int     = as_int;
            node.has_int_value = true;
        }
    }
}

bool value_to_node(const json::Value& value, Node& node, std::string& error, int depth = 0) {
    if (depth > 64) {
        error = "JSON 嵌套过深";
        return false;
    }
    if (!value.is_object()) {
        error = "期望 JSON 对象";
        return false;
    }
    for (const auto& [key, entry] : value.object) {
        if (key == "FULL_PATH") {
            if (!entry.is_string()) {
                error = "FULL_PATH 期望字符串";
                return false;
            }
            node.full_path = entry.string;
        } else if (key == "TYPE") {
            if (!entry.is_string()) {
                error = "TYPE 期望字符串";
                return false;
            }
            node.type = entry.string;
        } else if (key == "ACCESS") {
            if (!entry.is_number() || !number_to_int(entry.number, node.access)) {
                error = "ACCESS 期望有效整数";
                return false;
            }
            node.has_access = true;
        } else if (key == "VALUE") {
            node.has_bool_value = false;
            node.has_int_value  = false;
            node.value_string.clear();
            if (entry.is_array()) {
                if (!entry.array.empty()) {
                    capture_scalar_value(entry.array.front(), node);
                }
            } else {
                capture_scalar_value(entry, node);
            }
        } else if (key == "CONTENTS" && entry.is_object()) {
            node.children.reserve(entry.object.size());
            for (const auto& [child_key, child_val] : entry.object) {
                (void)child_key;
                Node child;
                if (!value_to_node(child_val, child, error, depth + 1)) {
                    return false;
                }
                node.children.push_back(std::move(child));
            }
        }
    }
    return true;
}

bool parse_node(std::string_view text, Node& root, std::string& error) {
    json::Value parsed;
    if (!json::parse(text, parsed, error)) {
        return false;
    }
    return value_to_node(parsed, root, error, 0);
}

const Node* find_node(const Node& node, std::string_view path) {
    if (node.full_path == path) {
        return &node;
    }
    for (const Node& child : node.children) {
        if (const Node* found = find_node(child, path)) {
            return found;
        }
    }
    return nullptr;
}

const Node* find_node_ci(const Node& node, std::string_view lower_path) {
    if (lower_ascii(node.full_path) == lower_path) {
        return &node;
    }
    for (const Node& child : node.children) {
        if (const Node* found = find_node_ci(child, lower_path)) {
            return found;
        }
    }
    return nullptr;
}

bool eval_bool_node(const Node& node) {
    if (node.has_bool_value) {
        return node.value_bool;
    }
    if (node.has_int_value) {
        return node.value_int != 0;
    }
    if (!node.value_string.empty()) {
        const std::string lower = lower_ascii(node.value_string);
        return lower == "true" || lower == "1" || lower == "t";
    }
    // 部分 OSCQuery 实现对空 VALUE 的 T/F 节点靠 TYPE 表示布尔值
    return node.type == "T";
}

void collect_params(const Node& node, std::vector<AvatarParam>& out) {
    for (const Node& child : node.children) {
        const bool writable = !child.has_access || (child.access & 2) != 0;
        const bool has_address =
            child.full_path.size() > sizeof(kParamRoot) - 1 &&
            child.full_path.compare(0, sizeof(kParamRoot) - 1, kParamRoot) == 0;
        if (has_address && writable) {
            if (child.type == "f") {
                out.push_back({child.full_path, ParamKind::Float});
            } else if (child.type == "T" || child.type == "F") {
                out.push_back({child.full_path, ParamKind::Bool});
            }
        }
        collect_params(child, out);
    }
}

bool is_vrchat_instance(std::string_view instance) {
    const std::string lowered = lower_ascii(instance);
    return lowered.rfind("vrchat", 0) == 0;
}

} // namespace

std::string OscQueryEndpoint::base_url() const {
    const std::string host = address.empty() ? "127.0.0.1" : address;
    return "http://" + host + ":" + std::to_string(port) + "/";
}

std::string OscQueryEndpoint::loopback_base_url() const {
    return "http://127.0.0.1:" + std::to_string(port) + "/";
}

bool discover_oscquery_endpoint(OscQueryEndpoint& out, std::string& error, int timeout_ms) {
    std::vector<net::MdnsService> services;
    if (!net::mdns_discover(kService, services, timeout_ms, "vrchat")) {
        error = "mDNS 上没有找到 _oscjson._tcp 服务（VRChat 未运行或 OSC 未启用）";
        return false;
    }

    const net::MdnsService* best = nullptr;
    for (const net::MdnsService& service : services) {
        if (service.port == 0 || !is_vrchat_instance(service.instance)) {
            continue;
        }
        if (best == nullptr) {
            best = &service;
        }
    }
    if (best == nullptr) {
        error = "找到 _oscjson._tcp，但没有 VRChat 实例";
        for (const net::MdnsService& service : services) {
            error += "（";
            error += service.instance;
            error += "）";
        }
        return false;
    }

    out.instance = best->instance;
    out.address  = best->address.empty() ? "127.0.0.1" : best->address;
    out.port     = best->port;
    return true;
}

bool parse_oscquery_tree(std::string_view json, AvatarConfig& out, std::string& error) {
    out = AvatarConfig{};
    error.clear();

    Node root;
    if (!parse_node(json, root, error)) {
        if (error.empty()) {
            error = "OSCQuery JSON 解析失败";
        }
        return false;
    }

    if (const Node* avatar = find_node(root, "/avatar")) {
        for (const Node& child : avatar->children) {
            if (child.full_path == "/avatar/id" || child.full_path == "/avatar/change") {
                if (!child.value_string.empty()) {
                    out.id = child.value_string;
                }
            } else if (child.full_path == "/avatar/name") {
                if (!child.value_string.empty()) {
                    out.name = child.value_string;
                }
            } else if (lower_ascii(child.full_path) == "/avatar/avatarfullfacetracking") {
                // 有没有节点 = 这个 VRChat 版本认不认原生面捕；节点值 = 当前头像开没开
                out.full_face_tracking_known = true;
                out.full_face_tracking       = eval_bool_node(child);
            }
        }
    }
    if (!out.full_face_tracking_known) {
        if (const Node* ft = find_node_ci(root, "/avatar/avatarfullfacetracking")) {
            out.full_face_tracking_known = true;
            out.full_face_tracking       = eval_bool_node(*ft);
        }
    }

    const Node* params = find_node(root, "/avatar/parameters");
    if (params == nullptr) {
        error = "OSCQuery 树里没有 /avatar/parameters（头像可能还没加载）";
        return false;
    }
    // 参数为空也是有效结果：这个头像就是没有可写的 float/bool，绑成空表比回退到
    // 固定前缀更诚实——后者会把参数发到并不存在的地址上。
    collect_params(*params, out.params);
    return true;
}

bool parse_oscquery_avatar_change(std::string_view json, std::string& id) {
    id.clear();
    Node root;
    std::string ignored_error;
    if (!parse_node(json, root, ignored_error)) {
        return false;
    }
    const Node* change = find_node(root, "/avatar/change");
    if (change == nullptr || change->value_string.empty()) {
        return false;
    }
    id = change->value_string;
    return true;
}

bool parse_oscquery_full_face_tracking(std::string_view json, bool& enabled) {
    enabled = false;
    Node root;
    std::string ignored_error;
    if (!parse_node(json, root, ignored_error)) {
        return false;
    }
    const Node* node = find_node_ci(root, "/avatar/avatarfullfacetracking");
    if (node == nullptr) {
        return false;
    }
    enabled = eval_bool_node(*node);
    return true;
}

std::string normalize_oscquery_base_url(std::string_view url) {
    if (url.empty()) {
        return {};
    }
    std::string base{url};
    if (base.rfind("http://", 0) != 0 && base.rfind("https://", 0) != 0) {
        base.insert(0, "http://");
    }
    if (base.back() != '/') {
        base.push_back('/');
    }
    return base;
}

bool fetch_oscquery_avatar(const std::string& base_url, AvatarConfig& out, std::string& error,
                           int timeout_ms) {
    if (base_url.empty()) {
        error = "OSCQuery 端点无效";
        return false;
    }
    std::string body;
    if (!net::http_get(base_url, body, error, kMaxBody, timeout_ms)) {
        return false;
    }
    if (!parse_oscquery_tree(body, out, error)) {
        return false;
    }
    out.path = base_url; // 日志里能看出参数表来自哪个端点
    return true;
}

bool fetch_oscquery_avatar_change(const std::string& base_url, std::string& id,
                                  std::string& error, int timeout_ms) {
    if (base_url.empty()) {
        error = "OSCQuery 端点无效";
        return false;
    }
    std::string body;
    if (!net::http_get(base_url + "avatar/change", body, error, 64u * 1024u, timeout_ms)) {
        return false;
    }
    if (!parse_oscquery_avatar_change(body, id)) {
        error = "OSCQuery /avatar/change 没有返回头像 ID";
        return false;
    }
    return true;
}

bool fetch_oscquery_full_face_tracking(const std::string& base_url, bool& enabled,
                                       std::string& error, int timeout_ms) {
    if (base_url.empty()) {
        error = "OSCQuery 端点无效";
        return false;
    }
    std::string body;
    if (!net::http_get(base_url + "avatar/avatarfullfacetracking", body, error, 64u * 1024u,
                       timeout_ms)) {
        return false;
    }
    if (!parse_oscquery_full_face_tracking(body, enabled)) {
        error = "OSCQuery /avatar/avatarfullfacetracking 没有返回有效布尔值";
        return false;
    }
    return true;
}

} // namespace fgb::params

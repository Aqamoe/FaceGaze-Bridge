// WebSocket 编解码的单测。
//
// 这一层的价值全在"逐字节对不对"：握手摘要错一个字节，Chromium 就会静默断开，
// 现场只看到"页面一直重连"。所以这里有 RFC 的原文向量，也有构造出来的帧。
#include "net/ws_codec.hpp"
#include "net/ws_server.hpp"

#include "test_framework.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string hex(std::string_view bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const char c : bytes) {
        const auto value = static_cast<unsigned char>(c);
        out.push_back(kDigits[value >> 4]);
        out.push_back(kDigits[value & 0x0F]);
    }
    return out;
}

// 客户端帧必须掩码，这里按 RFC 的样子拼一个
std::string masked_frame(std::uint8_t opcode, bool fin, std::string_view payload,
                         const std::vector<unsigned char>& mask) {
    std::string frame;
    frame.push_back(static_cast<char>((fin ? 0x80 : 0x00) | opcode));
    const std::size_t size = payload.size();
    if (size < 126) {
        frame.push_back(static_cast<char>(0x80 | size));
    } else {
        frame.push_back(static_cast<char>(0x80 | 126));
        frame.push_back(static_cast<char>((size >> 8) & 0xFF));
        frame.push_back(static_cast<char>(size & 0xFF));
    }
    for (std::size_t i = 0; i < 4; ++i) {
        frame.push_back(static_cast<char>(mask[i]));
    }
    for (std::size_t i = 0; i < payload.size(); ++i) {
        frame.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^
                                          mask[i % 4]));
    }
    return frame;
}

} // namespace

FGB_TEST(ws_sha1_known_vectors) {
    FGB_CHECK(hex(fgb::net::ws::sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d");
    FGB_CHECK(hex(fgb::net::ws::sha1("")) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    // 跨过 56 字节边界，走两轮分组
    FGB_CHECK(hex(fgb::net::ws::sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
              "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
}

FGB_TEST(ws_base64_known_vectors) {
    FGB_CHECK(fgb::net::ws::base64("") == "");
    FGB_CHECK(fgb::net::ws::base64("f") == "Zg==");
    FGB_CHECK(fgb::net::ws::base64("fo") == "Zm8=");
    FGB_CHECK(fgb::net::ws::base64("foo") == "Zm9v");
    FGB_CHECK(fgb::net::ws::base64("foob") == "Zm9vYg==");
}

FGB_TEST(ws_base64_decode_roundtrip_and_rejects_bad) {
    std::string decoded;
    for (const std::string_view sample : {"", "f", "fo", "foo", "foob"}) {
        const std::string enc = fgb::net::ws::base64(sample);
        FGB_CHECK(fgb::net::ws::base64_decode(enc, decoded));
        FGB_CHECK(decoded == sample);
    }

    std::string binary;
    binary.reserve(256);
    for (int i = 0; i < 256; ++i) {
        binary.push_back(static_cast<char>(static_cast<unsigned char>(i)));
    }
    const std::string enc_bin = fgb::net::ws::base64(binary);
    FGB_CHECK(fgb::net::ws::base64_decode(enc_bin, decoded));
    FGB_CHECK(decoded == binary);

    // 允许空白字符（换行/空格）
    FGB_CHECK(fgb::net::ws::base64_decode("Zm 9v\r\nYg==", decoded));
    FGB_CHECK(decoded == "foob");

    // 拒绝非法字符和 '=' 后的尾随数据
    FGB_CHECK(!fgb::net::ws::base64_decode("!!!", decoded));
    FGB_CHECK(!fgb::net::ws::base64_decode("Zg==A", decoded));
}

FGB_TEST(ws_accept_key_rfc_example) {
    // RFC 6455 §1.3 的示例
    FGB_CHECK(fgb::net::ws::accept_key("dGhlIHNhbXBsZSBub25jZQ==") ==
              "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

FGB_TEST(ws_parse_masked_text_frame) {
    const std::string raw = masked_frame(fgb::net::ws::kOpText, true, "hello", {1, 2, 3, 4});

    fgb::net::ws::Frame frame;
    std::string error;
    FGB_CHECK(fgb::net::ws::parse_frame(raw, frame, error) == fgb::net::ws::ParseResult::ok);
    FGB_CHECK(frame.fin);
    FGB_CHECK(frame.opcode == fgb::net::ws::kOpText);
    FGB_CHECK(frame.payload == "hello");
    FGB_CHECK(frame.consumed == raw.size());
}

FGB_TEST(ws_parse_incomplete_frame) {
    const std::string raw = masked_frame(fgb::net::ws::kOpText, true, "hello", {9, 9, 9, 9});

    fgb::net::ws::Frame frame;
    std::string error;
    // 少一个字节就得说"还不够"，不能当成错误把连接踢掉
    FGB_CHECK(fgb::net::ws::parse_frame(raw.substr(0, raw.size() - 1), frame, error) ==
              fgb::net::ws::ParseResult::incomplete);
    FGB_CHECK(fgb::net::ws::parse_frame("", frame, error) ==
              fgb::net::ws::ParseResult::incomplete);
}

FGB_TEST(ws_parse_extended_length_frame) {
    // 200 字节 → 必须走 126 扩展长度分支
    const std::string payload(200, 'x');
    const std::string raw = masked_frame(fgb::net::ws::kOpText, true, payload, {7, 6, 5, 4});

    fgb::net::ws::Frame frame;
    std::string error;
    FGB_CHECK(fgb::net::ws::parse_frame(raw, frame, error) == fgb::net::ws::ParseResult::ok);
    FGB_CHECK(frame.payload == payload);
}

FGB_TEST(ws_append_frame_roundtrip) {
    std::string frame;
    fgb::net::ws::append_frame(frame, fgb::net::ws::kOpText, "hi");

    FGB_CHECK(static_cast<unsigned char>(frame[0]) == 0x81); // FIN + text
    FGB_CHECK(static_cast<unsigned char>(frame[1]) == 2);    // 服务端不掩码
    FGB_CHECK(frame.substr(2) == "hi");

    // 长 payload 走 126
    std::string big;
    fgb::net::ws::append_frame(big, fgb::net::ws::kOpText, std::string(300, 'y'));
    FGB_CHECK(static_cast<unsigned char>(big[1]) == 126);
    FGB_CHECK(big.size() == 300 + 4);
}

FGB_TEST(ws_parse_rejects_oversized_frame) {
    std::string frame;
    frame.push_back(static_cast<char>(0x81));
    frame.push_back(static_cast<char>(0x80 | 127));
    // 8 字节长度，故意写成 8 MB
    const std::uint64_t length = 8u * 1024u * 1024u;
    for (int i = 7; i >= 0; --i) {
        frame.push_back(static_cast<char>((length >> (i * 8)) & 0xFF));
    }
    frame.append(4, '\0'); // 掩码键
    frame.append(64, 'z');

    fgb::net::ws::Frame parsed;
    std::string error;
    FGB_CHECK(fgb::net::ws::parse_frame(frame, parsed, error) == fgb::net::ws::ParseResult::error);
    FGB_CHECK(!error.empty());
}

FGB_TEST(ws_parse_http_upgrade_head) {
    const std::string raw =
        "GET /ws HTTP/1.1\r\n"
        "Host: 127.0.0.1:8787\r\n"
        "Upgrade: WebSocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";

    fgb::net::ws::HttpHead head;
    FGB_CHECK(fgb::net::ws::parse_http_head(raw, head) == fgb::net::ws::HttpParse::ok);
    FGB_CHECK(head.method == "GET");
    FGB_CHECK(head.path == "/ws");
    FGB_CHECK(head.upgrade == "websocket"); // 大小写归一化，Upgrade 头各家写法不一
    FGB_CHECK(head.ws_key == "dGhlIHNhbXBsZSBub25jZQ==");
    FGB_CHECK(head.head_bytes == raw.size());
}

FGB_TEST(ws_parse_http_incomplete_and_garbage) {
    fgb::net::ws::HttpHead head;
    FGB_CHECK(fgb::net::ws::parse_http_head("GET / HTTP/1.1\r\nHost: x\r\n", head) ==
              fgb::net::ws::HttpParse::incomplete);
    FGB_CHECK(fgb::net::ws::parse_http_head("GET\r\n\r\n", head) ==
              fgb::net::ws::HttpParse::error);
    FGB_CHECK(fgb::net::ws::parse_http_head(std::string(20000, 'a'), head) ==
              fgb::net::ws::HttpParse::error);
}

FGB_TEST(ws_http_response_has_content_length) {
    const std::string response = fgb::net::ws::http_response(200, "application/json", "{\"ok\":true}");
    FGB_CHECK(response.rfind("HTTP/1.1 200 OK\r\n", 0) == 0);
    FGB_CHECK(response.find("Content-Length: 11\r\n") != std::string::npos);
    FGB_CHECK(response.find("\r\n\r\n{\"ok\":true}") != std::string::npos);
}

#ifdef _WIN32
namespace {

SOCKET connect_loopback(std::uint16_t port) {
    SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::closesocket(sock);
        return INVALID_SOCKET;
    }
    return sock;
}

bool send_all_sock(SOCKET sock, std::string_view data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const int n = ::send(sock, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

FGB_TEST(ws_server_http_does_not_duplicate_response_after_close_after_send) {
    fgb::net::WsServer server;
    std::string error;
    FGB_CHECK(server.listen(0, error));
    int http_hits = 0;
    const std::string big_body(512 * 1024, 'x');
    server.on_http = [&](const fgb::net::ws::HttpHead& head, std::string& body,
                         std::string& content_type) {
        if (head.path == "/big") {
            ++http_hits;
            content_type = "application/octet-stream";
            body         = big_body;
            return true;
        }
        return false;
    };

    SOCKET client = connect_loopback(server.port());
    FGB_CHECK(client != INVALID_SOCKET);
    // 故意在同一连接里连续发两份 HTTP 请求：首份进入 close_after_send 后不得再被重复解析。
    const std::string req = "GET /big HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                            "GET /big HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    FGB_CHECK(send_all_sock(client, req));

    // 先不急着读空 socket，让服务器多次 poll 覆盖背压 + close_after_send 状态
    for (int i = 0; i < 6; ++i) {
        server.poll(5);
    }
    u_long nb = 1;
    ::ioctlsocket(client, FIONBIO, &nb);
    std::string received;
    char buf[16384];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        server.poll(5);
        const int n = ::recv(client, buf, sizeof(buf), 0);
        if (n > 0) {
            received.append(buf, static_cast<std::size_t>(n));
        } else if (n == 0) {
            break;
        }
    }
    ::closesocket(client);
    server.close();

    FGB_CHECK(http_hits == 1);
    FGB_CHECK(received.size() > big_body.size());
    FGB_CHECK(received.size() < big_body.size() * 2);
}

FGB_TEST(ws_server_enforces_fragment_state_machine) {
    fgb::net::WsServer server;
    std::string error;
    FGB_CHECK(server.listen(0, error));

    std::vector<std::string> texts;
    server.on_text = [&](fgb::net::WsServer::ConnId, std::string_view text) {
        texts.emplace_back(text);
    };

    const auto upgrade = [&](SOCKET sock) {
        const std::string hs =
            "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        FGB_CHECK(send_all_sock(sock, hs));
        for (int i = 0; i < 10 && server.ready_count() == 0; ++i) {
            server.poll(10);
        }
        char resp[512];
        ::recv(sock, resp, sizeof(resp), 0);
    };

    // 1. 孤立的 kOpContinuation 必须断开连接
    {
        SOCKET c1 = connect_loopback(server.port());
        FGB_CHECK(c1 != INVALID_SOCKET);
        upgrade(c1);
        FGB_CHECK(server.ready_count() == 1);
        const std::string bad =
            masked_frame(fgb::net::ws::kOpContinuation, true, "orphan", {1, 2, 3, 4});
        FGB_CHECK(send_all_sock(c1, bad));
        for (int i = 0; i < 10 && server.ready_count() > 0; ++i) {
            server.poll(10);
        }
        FGB_CHECK(server.ready_count() == 0);
        ::closesocket(c1);
    }

    // 2. 空首片（fin=false, payload=""）后紧跟新的 kOpText 必须断开连接
    {
        SOCKET c2 = connect_loopback(server.port());
        FGB_CHECK(c2 != INVALID_SOCKET);
        upgrade(c2);
        FGB_CHECK(server.ready_count() == 1);
        const std::string empty_first =
            masked_frame(fgb::net::ws::kOpText, false, "", {5, 6, 7, 8});
        const std::string bad_second =
            masked_frame(fgb::net::ws::kOpText, true, "nested", {5, 6, 7, 8});
        FGB_CHECK(send_all_sock(c2, empty_first + bad_second));
        for (int i = 0; i < 10 && server.ready_count() > 0; ++i) {
            server.poll(10);
        }
        FGB_CHECK(server.ready_count() == 0);
        ::closesocket(c2);
    }

    // 3. 空首片 + 正常续传帧应合并送达
    {
        SOCKET c3 = connect_loopback(server.port());
        FGB_CHECK(c3 != INVALID_SOCKET);
        upgrade(c3);
        const std::string empty_first =
            masked_frame(fgb::net::ws::kOpText, false, "", {9, 8, 7, 6});
        const std::string cont =
            masked_frame(fgb::net::ws::kOpContinuation, true, "ok", {9, 8, 7, 6});
        FGB_CHECK(send_all_sock(c3, empty_first + cont));
        for (int i = 0; i < 10 && texts.empty(); ++i) {
            server.poll(10);
        }
        FGB_CHECK(texts.size() == 1 && texts[0] == "ok");
        ::closesocket(c3);
    }

    server.close();
}

FGB_TEST(ws_server_enforces_same_origin_and_host) {
    fgb::net::WsServer server;
    server.set_require_same_origin(true);
    std::string error;
    FGB_CHECK(server.listen(0, error));

    const std::uint16_t port = server.port();
    const auto send_hs = [&](const std::string& req) {
        SOCKET sock = connect_loopback(port);
        FGB_CHECK(sock != INVALID_SOCKET);
        FGB_CHECK(send_all_sock(sock, req));
        std::string resp;
        char buf[512];
        for (int i = 0; i < 20; ++i) {
            server.poll(10);
            u_long nb = 1;
            ::ioctlsocket(sock, FIONBIO, &nb);
            const int n = ::recv(sock, buf, sizeof(buf), 0);
            if (n > 0) {
                resp.append(buf, static_cast<std::size_t>(n));
                if (resp.find("\r\n\r\n") != std::string::npos) {
                    break;
                }
            }
        }
        ::closesocket(sock);
        server.poll(0);
        return resp;
    };

    // 1. 跨站 Origin 必须 403 拒绝
    const std::string evil_origin =
        "GET /ws HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
        "\r\nOrigin: https://evil.example\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    FGB_CHECK(send_hs(evil_origin).rfind("HTTP/1.1 403", 0) == 0);
    FGB_CHECK(server.ready_count() == 0);

    // 2. 非回环 Host（DNS rebinding）必须 403 拒绝
    const std::string evil_host =
        "GET /healthz HTTP/1.1\r\nHost: attacker.example:" + std::to_string(port) + "\r\n\r\n";
    FGB_CHECK(send_hs(evil_host).rfind("HTTP/1.1 403", 0) == 0);

    // 3. 同源 Origin 与空 Origin 允许升级
    const std::string ok_origin =
        "GET /ws HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
        "\r\nOrigin: http://127.0.0.1:" + std::to_string(port) +
        "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    FGB_CHECK(send_hs(ok_origin).rfind("HTTP/1.1 101", 0) == 0);

    const std::string empty_origin =
        "GET /ws HTTP/1.1\r\nHost: localhost:" + std::to_string(port) +
        "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    FGB_CHECK(send_hs(empty_origin).rfind("HTTP/1.1 101", 0) == 0);

    server.close();
}

FGB_TEST(ws_server_sweeps_dead_client_when_idle) {
    fgb::net::WsServer server;
    std::string error;
    FGB_CHECK(server.listen(0, error));

    int closes = 0;
    server.on_close = [&](fgb::net::WsServer::ConnId) { ++closes; };

    SOCKET client = connect_loopback(server.port());
    FGB_CHECK(client != INVALID_SOCKET);
    const std::string hs =
        "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    FGB_CHECK(send_all_sock(client, hs));
    for (int i = 0; i < 10 && server.ready_count() == 0; ++i) {
        server.poll(10);
    }
    FGB_CHECK(server.ready_count() == 1);

    // RST 断开后连续发送以触发 send_text/broadcast 标 dead；随后空闲 poll(0) 也必须立即 sweep
    LINGER lg{1, 0};
    ::setsockopt(client, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&lg), sizeof(lg));
    ::closesocket(client);
    for (int i = 0; i < 8 && server.ready_count() > 0; ++i) {
        server.broadcast("ping");
        server.poll(5);
    }
    FGB_CHECK(server.ready_count() == 0);
    FGB_CHECK(closes == 1);
    server.close();
}
#endif

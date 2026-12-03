"""引擎退出后的界面自救验收（ADR-0051）。

三件事必须真的成立，光看代码不算：

1. 引擎崩了，外壳自己把它拉回来，页面靠 WS 重连恢复，用户什么都不用做；
2. 连续崩溃到上限后外壳停手，页面顶上出现提示条，「重新启动引擎」真的能拉起；
3. 「暂停追踪」只断输出，引擎还活着（/api/status 说 paused，进程没走），恢复是瞬时的。

用法：
    python tools/probe_engine_recovery.py --browser   # 只验页面（headless Edge，不依赖 WebView2）
    python tools/probe_engine_recovery.py             # 连外壳一起验（需要 WebView2 能加载页面）
    python tools/probe_engine_recovery.py --exe "build/windows-vs2022/bin/Debug/FaceGaze Bridge.exe"

只依赖标准库。外壳参数里的 --source/--calibration/--outputs-config 会被转给引擎，
所以探针不会碰用户默认的 calibration.ini / outputs.ini。
"""
import argparse
import base64
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

CDP_PORT = 9223
ENGINE_PORT = 8790


def log(text):
    print(text, flush=True)


def wait_for(predicate, timeout, interval=0.2):
    deadline = time.time() + timeout
    while time.time() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(interval)
    return None


def http_json(port, path, timeout=3):
    with urllib.request.urlopen(f"http://127.0.0.1:{port}{path}", timeout=timeout) as response:
        return json.loads(response.read())


def engine_health():
    try:
        return http_json(ENGINE_PORT, "/healthz")
    except OSError:
        return None


def engine_pid():
    """按监听端口找引擎进程：机器上可能还有别的 fgb-cli，认端口最稳。"""
    try:
        # 不能 text=True：中文系统的 netstat 输出是 GBK，按 UTF-8 解会直接抛异常
        raw = subprocess.run(["netstat", "-ano"], capture_output=True).stdout
    except OSError:
        return None
    out = raw.decode("mbcs", errors="replace")
    needle = f"127.0.0.1:{ENGINE_PORT}"
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 5 and parts[1].startswith(needle) and parts[3].upper() == "LISTENING":
            try:
                return int(parts[4])
            except ValueError:
                return None
    return None


def kill_engine():
    pid = engine_pid()
    if pid is None:
        return False
    subprocess.run(["taskkill", "/F", "/PID", str(pid)], capture_output=True)
    return True


# ---------- CDP（与 probe_ui.py 同一套裸帧实现，只保留 evaluate） ----------

def handshake(sock, host, path):
    key = base64.b64encode(os.urandom(16)).decode()
    request = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: {host}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    )
    sock.sendall(request.encode())
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            raise RuntimeError("握手失败")
        data += chunk
    head, rest = data.split(b"\r\n\r\n", 1)
    if not head.startswith(b"HTTP/1.1 101"):
        raise RuntimeError(f"握手失败：{head[:120]!r}")
    return rest


def decode(buffer):
    if len(buffer) < 2:
        return None
    opcode = buffer[0] & 0x0F
    masked = buffer[1] & 0x80
    length = buffer[1] & 0x7F
    offset = 2
    if length == 126:
        if len(buffer) < 4:
            return None
        length = struct.unpack(">H", buffer[2:4])[0]
        offset = 4
    elif length == 127:
        if len(buffer) < 10:
            return None
        length = struct.unpack(">Q", buffer[2:10])[0]
        offset = 10
    mask = b""
    if masked:
        if len(buffer) < offset + 4:
            return None
        mask = buffer[offset:offset + 4]
        offset += 4
    if len(buffer) < offset + length:
        return None
    payload = bytearray(buffer[offset:offset + length])
    if masked:
        for i in range(len(payload)):
            payload[i] ^= mask[i % 4]
    return opcode, bytes(payload), offset + length


def send_text(sock, text):
    data = text.encode()
    header = bytes([0x81])
    size = len(data)
    if size < 126:
        header += bytes([0x80 | size])
    elif size <= 0xFFFF:
        header += bytes([0x80 | 126]) + struct.pack(">H", size)
    else:
        header += bytes([0x80 | 127]) + struct.pack(">Q", size)
    mask = os.urandom(4)
    header += mask
    sock.sendall(header + bytes(byte ^ mask[i % 4] for i, byte in enumerate(data)))


class Cdp:
    def __init__(self, url):
        _, rest = url.split("://", 1)
        host_port, path = rest.split("/", 1)
        host, port = host_port.split(":")
        self.sock = socket.create_connection((host, int(port)), timeout=5)
        self.buffer = handshake(self.sock, host_port, "/" + path)
        self.next_id = 0

    def evaluate(self, expression, timeout=8.0):
        self.next_id += 1
        request_id = self.next_id
        send_text(self.sock, json.dumps({
            "id": request_id,
            "method": "Runtime.evaluate",
            "params": {"expression": expression, "returnByValue": True, "awaitPromise": True},
        }))
        deadline = time.time() + timeout
        while time.time() < deadline:
            self.sock.settimeout(0.3)
            try:
                chunk = self.sock.recv(65536)
                if not chunk:
                    raise RuntimeError("CDP 连接关闭")
                self.buffer += chunk
            except socket.timeout:
                continue
            while True:
                frame = decode(self.buffer)
                if frame is None:
                    break
                _, payload, consumed = frame
                self.buffer = self.buffer[consumed:]
                message = json.loads(payload)
                if message.get("id") != request_id:
                    continue
                if "error" in message:
                    raise RuntimeError(f"CDP 错误：{message['error']}")
                result = message["result"]
                if result.get("exceptionDetails"):
                    raise RuntimeError(f"页面异常：{result['exceptionDetails']}")
                return result.get("result", {}).get("value")
        raise RuntimeError("CDP 评估超时")


def find_page():
    deadline = time.time() + 30
    while time.time() < deadline:
        try:
            for item in http_json(CDP_PORT, "/json/list"):
                if item.get("type") == "page" and f"127.0.0.1:{ENGINE_PORT}" in item.get("url", ""):
                    return item
        except OSError:
            pass
        time.sleep(0.5)
    return None


# 页面元素可能还没解析完（或拿到的是旧文档），全部走可选链，别让探针自己崩在 null 上
STATE_JS = (
    "JSON.stringify({"
    "connected: typeof state !== 'undefined' ? state.connected : null,"
    "paused: typeof state !== 'undefined' ? state.paused : null,"
    "bar: document.getElementById('engine-bar')?.hidden === false,"
    "restart_hidden: document.getElementById('eb-restart')?.hidden ?? true,"
    "hint_hidden: document.getElementById('eb-hint')?.hidden ?? true,"
    "pause_text: document.getElementById('s-pause')?.textContent ?? '',"
    "link: document.getElementById('link-text')?.textContent ?? ''"
    "})"
)


def page_state(cdp):
    return json.loads(cdp.evaluate(STATE_JS))


def find_edge():
    for candidate in (
        os.environ.get("FGB_EDGE"),
        r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
        r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
    ):
        if candidate and os.path.exists(candidate):
            return candidate
    return None


def browser_mode(options):
    """页面侧验收（不含外壳）：用 headless Edge 打开面板。

    本机 WebView2 的渲染进程会偶发崩溃（CDP 目标 URL 为空、导航 CONNECTION_ABORTED），
    这条路不依赖它，能验证"失联提示条 / 暂停按钮"这些纯页面行为。
    代价是浏览器里没有 chrome.webview，所以「重新启动引擎」按钮按设计是隐藏的。
    """
    edge = find_edge()
    if edge is None:
        log("FAIL 找不到 Edge；用 --edge 指到 msedge.exe")
        return 1
    cli = os.path.join(os.path.dirname(options.exe), "fgb-cli.exe")
    if not os.path.exists(cli):
        log(f"FAIL 找不到 {cli}")
        return 1

    tmp = tempfile.mkdtemp(prefix="fgb-panel-")
    failures = []
    engine = None
    browser = None
    try:
        def start_engine():
            return subprocess.Popen([
                cli, "run", "--source", "vmc", "--panel", str(ENGINE_PORT), "--no-update-check",
                "--calibration", os.path.join(tmp, "calibration.ini"),
                "--outputs-config", os.path.join(tmp, "outputs.ini"),
            ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        engine = start_engine()
        if not wait_for(engine_health, 20):
            log("FAIL 引擎没起来")
            return 1

        browser = subprocess.Popen([
            edge, "--headless=new", f"--remote-debugging-port={CDP_PORT}",
            f"--user-data-dir={os.path.join(tmp, 'edge')}", "--no-first-run", "--disable-gpu",
            f"http://127.0.0.1:{ENGINE_PORT}/index.html",
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        def page_target():
            try:
                for item in http_json(CDP_PORT, "/json/list"):
                    if item.get("type") == "page" and "index.html" in item.get("url", ""):
                        return item
            except OSError:
                pass
            return None

        target = wait_for(page_target, 30)
        if target is None:
            log("FAIL 没找到页面目标")
            return 1
        cdp = Cdp(target["webSocketDebuggerUrl"])

        state = wait_for(lambda: (lambda s: s if s["connected"] else None)(page_state(cdp)), 20)
        if not state:
            failures.append("页面没连上引擎")
        else:
            log(f"PASS 页面连上引擎，失联条隐藏={not state['bar']}")
            if state["bar"]:
                failures.append("正常连接时失联条不该出现")
            if state["pause_text"] != "暂停追踪":
                failures.append(f"初始按钮文案是 {state['pause_text']}")

        subprocess.run(["taskkill", "/F", "/PID", str(engine.pid)], capture_output=True)
        engine.wait(timeout=10)
        down = wait_for(lambda: (lambda s: s if s["bar"] else None)(page_state(cdp)), 20)
        if not down:
            failures.append("引擎退出后没有出现失联提示条")
        else:
            log(f"PASS 失联条出现；浏览器模式隐藏重启按钮={down['restart_hidden']}")
            if not down["restart_hidden"]:
                failures.append("浏览器模式下「重新启动引擎」按钮应隐藏")
            if down["hint_hidden"]:
                failures.append("浏览器模式下应显示'请自行启动'的提示")

        engine = start_engine()
        if not wait_for(lambda: (lambda s: s if (s["connected"] and not s["bar"]) else None)(
                page_state(cdp)), 30):
            failures.append("引擎回来后页面没有自动重连")
        else:
            log("PASS 引擎回来后页面自动重连且提示条收起")

        cdp.evaluate("document.getElementById('s-pause').click()")
        paused = wait_for(lambda: (lambda s: s if s["paused"] else None)(page_state(cdp)), 10)
        if not paused:
            failures.append("点「暂停追踪」后状态没变成暂停")
        else:
            log(f"PASS 暂停生效（按钮文案：{paused['pause_text']}）")
            if not http_json(ENGINE_PORT, "/api/status").get("paused"):
                failures.append("/api/status 里 paused 没置位")
            if engine.pid is None or engine.poll() is not None:
                failures.append("暂停把引擎进程弄没了")

        time.sleep(1.0)
        cdp.evaluate("document.getElementById('s-pause').click()")
        if not wait_for(lambda: (lambda s: s if not s["paused"] else None)(page_state(cdp)), 10):
            failures.append("点「继续追踪」后状态没恢复")
        else:
            log("PASS 恢复追踪")
    finally:
        if engine is not None and engine.poll() is None:
            subprocess.run(["taskkill", "/F", "/PID", str(engine.pid)], capture_output=True)
        if browser is not None and browser.poll() is None:
            subprocess.run(["taskkill", "/F", "/PID", str(browser.pid)], capture_output=True)
        shutil.rmtree(tmp, ignore_errors=True)

    if failures:
        for item in failures:
            log(f"FAIL {item}")
        return 1
    log("页面侧全部通过")
    return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", default=os.path.join(
        ROOT, "build", "windows-vs2022", "bin", "Debug", "FaceGaze Bridge.exe"))
    parser.add_argument("--browser", action="store_true",
                        help="只跑页面侧（headless Edge），不依赖 WebView2")
    options = parser.parse_args()

    if not os.path.exists(options.exe):
        log(f"FAIL 找不到 {options.exe}")
        return 1
    if options.browser:
        return browser_mode(options)
    if engine_pid() is not None:
        log(f"FAIL 端口 {ENGINE_PORT} 上已经有引擎在跑，先关掉它")
        return 1

    tmp = tempfile.mkdtemp(prefix="fgb-recovery-")
    failures = []
    shell = None
    cdp = None
    try:
        shell = subprocess.Popen([
            options.exe,
            "--port", str(ENGINE_PORT),
            "--debug-port", str(CDP_PORT),
            "--user-data", os.path.join(tmp, "webview"),
            "--source", "vmc",
            "--no-update-check",
            "--calibration", os.path.join(tmp, "calibration.ini"),
            "--outputs-config", os.path.join(tmp, "outputs.ini"),
        ])

        target = find_page()
        if target is None:
            log("FAIL 没找到 WebView2 页面目标")
            return 1
        cdp = Cdp(target["webSocketDebuggerUrl"])

        state = wait_for(lambda: (lambda s: s if s["connected"] else None)(page_state(cdp)), 30)
        if not state:
            log(f"FAIL 页面没连上引擎：{page_state(cdp)}")
            return 1
        log(f"PASS 页面已连上引擎（{state['link']}）")
        if state["bar"]:
            failures.append("正常连接时失联提示条不该出现")

        # ---- 1. 崩溃自动拉起 ----
        first_pid = engine_pid()
        kill_engine()
        back = wait_for(lambda: engine_pid() not in (None, first_pid), 15)
        if not back:
            failures.append("引擎崩溃后外壳没有自动拉起")
        else:
            log("PASS 引擎崩溃后外壳自动拉起")
        recovered = wait_for(lambda: page_state(cdp)["connected"], 20)
        if not recovered:
            failures.append("自动拉起后页面没有重连")
        else:
            log("PASS 自动拉起后页面自行重连")
            if page_state(cdp)["bar"]:
                failures.append("重连后失联提示条没收起")

        # ---- 2. 连续崩溃 → 停手 → 页面按钮拉起 ----
        # 退避是 1s/2s/4s，每次拉起后立刻再杀，把 60 秒窗口内的 3 次配额用光
        for index in range(4):
            pid = wait_for(engine_pid, 20)
            if pid is None:
                break
            kill_engine()
            log(f"  第 {index + 1} 次杀掉引擎（pid {pid}）")
            time.sleep(0.4)
        stopped = wait_for(lambda: engine_pid() is None, 15)
        if not stopped:
            failures.append("超过重试上限后外壳仍在无限重启")
        else:
            log("PASS 连续崩溃到上限后停止自动重启")
        bar = wait_for(lambda: page_state(cdp)["bar"], 15)
        if not bar:
            failures.append("引擎停手后页面没有出现失联提示条")
        elif page_state(cdp)["restart_hidden"]:
            failures.append("WebView2 里「重新启动引擎」按钮不该隐藏")
        else:
            log("PASS 失联提示条出现且带「重新启动引擎」按钮")

        cdp.evaluate("document.getElementById('eb-restart').click()")
        manual = wait_for(engine_pid, 20)
        if not manual:
            failures.append("点「重新启动引擎」后引擎没起来")
        else:
            log("PASS 页面按钮成功拉起引擎")
        if not wait_for(lambda: not page_state(cdp)["bar"], 20):
            failures.append("手动拉起后提示条没收起")
        else:
            log("PASS 手动拉起后提示条收起")

        # ---- 3. 暂停只断输出，引擎要活着 ----
        if not wait_for(lambda: page_state(cdp)["connected"], 20):
            log("FAIL 暂停检查前页面没能重新连上")
            failures.append("暂停检查前页面没连上")
        cdp.evaluate("document.getElementById('s-pause').click()")
        paused = wait_for(lambda: (lambda s: s if s["paused"] else None)(page_state(cdp)), 10)
        if not paused:
            failures.append("点「暂停追踪」后状态没变成暂停")
        else:
            log(f"PASS 暂停生效（按钮文案：{paused['pause_text']}）")
            status = http_json(ENGINE_PORT, "/api/status")
            if not status.get("paused"):
                failures.append("/api/status 里 paused 没置位")
            if engine_pid() is None:
                failures.append("暂停把引擎进程弄没了——暂停不该停进程")
            log("PASS 暂停期间引擎仍在运行且 /api/status 报告 paused")

        # 按钮发出命令后禁用 600 ms 防连点，等它解禁再点第二次
        time.sleep(1.0)
        cdp.evaluate("document.getElementById('s-pause').click()")
        resumed = wait_for(lambda: (lambda s: s if not s["paused"] else None)(page_state(cdp)), 10)
        if not resumed:
            failures.append("点「继续追踪」后状态没恢复")
        else:
            log(f"PASS 恢复追踪（按钮文案：{resumed['pause_text']}）")
    finally:
        if cdp is not None:
            try:
                cdp.sock.close()
            except OSError:
                pass
        if shell is not None:
            kill_engine()
            subprocess.run(["taskkill", "/F", "/PID", str(shell.pid)], capture_output=True)
            time.sleep(0.6)
        shutil.rmtree(tmp, ignore_errors=True)

    if failures:
        for item in failures:
            log(f"FAIL {item}")
        return 1
    log("全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())

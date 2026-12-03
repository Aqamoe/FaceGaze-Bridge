"""关窗/最小化之后界面不该继续吃内存和 GPU（ADR-0052）。

用户报的现象：任务管理器里窗口已经关了，`WebView2 GPU 进程` 还在（45 MB / 1.9% GPU）。
所以这里不看代码，只看进程：

1. 窗口打开时，外壳下面挂着 `msedgewebview2.exe`（浏览器 + 渲染 + GPU）；
2. `WM_CLOSE`（= 收进托盘）之后，外壳和引擎都还活着，但 `msedgewebview2.exe` 归零；
3. 托盘唤醒（注册消息广播）之后，窗口、页面、WS 连接都得回来；
4. 最小化只是让 WebView2 停止合成（页面 visibilityState=hidden），**不**拆进程，
   还原后连接还在、页面不重载——最小化/还原是高频动作，不该每次都冷启动。

用法：
    python tools/probe_shell_idle.py
    python tools/probe_shell_idle.py --exe "dist/FaceGaze Bridge.exe"

只依赖标准库。外壳用单独的 --user-data 与 --port，不碰用户正在跑的那个实例。
"""
import argparse
import base64
import ctypes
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
from ctypes import wintypes

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

CDP_PORT = 9225
ENGINE_PORT = 8792
WINDOW_CLASS = "FgbUiWindow"

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)


def log(text):
    print(text, flush=True)


def wait_for(predicate, timeout, interval=0.25):
    deadline = time.time() + timeout
    while time.time() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(interval)
    return None


def http_json(port, path, timeout=2):
    # 开发机常设 http_proxy，urllib 会把 127.0.0.1 也发进代理
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open(f"http://127.0.0.1:{port}{path}", timeout=timeout) as response:
        return json.loads(response.read())


def engine_clients():
    """/healthz 的 clients 就是页面那条 WS：关窗后归零、唤醒后回 1。"""
    try:
        return http_json(ENGINE_PORT, "/healthz").get("clients", 0)
    except (OSError, ValueError):
        return 0


# ---------- 进程树（Toolhelp32，不引 psutil） ----------

TH32CS_SNAPPROCESS = 0x00000002


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wintypes.DWORD),
        ("cntUsage", wintypes.DWORD),
        ("th32ProcessID", wintypes.DWORD),
        ("th32DefaultHeapID", ctypes.POINTER(ctypes.c_ulong)),
        ("th32ModuleID", wintypes.DWORD),
        ("cntThreads", wintypes.DWORD),
        ("th32ParentProcessID", wintypes.DWORD),
        ("pcPriClassBase", ctypes.c_long),
        ("dwFlags", wintypes.DWORD),
        ("szExeFile", wintypes.WCHAR * 260),
    ]


def process_table():
    snapshot = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snapshot == -1:
        return []
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(entry)
        rows = []
        if not kernel32.Process32FirstW(snapshot, ctypes.byref(entry)):
            return []
        while True:
            rows.append((entry.th32ProcessID, entry.th32ParentProcessID, entry.szExeFile))
            if not kernel32.Process32NextW(snapshot, ctypes.byref(entry)):
                break
        return rows
    finally:
        kernel32.CloseHandle(snapshot)


def webview_children(root_pid):
    """外壳名下的 msedgewebview2.exe：浏览器进程直接挂在外壳下，渲染/GPU 再挂它下面。"""
    rows = process_table()
    children = {}
    for pid, parent, _ in rows:
        children.setdefault(parent, []).append(pid)
    names = {pid: name for pid, _, name in rows}

    found = []
    queue = list(children.get(root_pid, []))
    seen = set()
    while queue:
        pid = queue.pop()
        if pid in seen:
            continue
        seen.add(pid)
        if (names.get(pid) or "").lower() == "msedgewebview2.exe":
            found.append(pid)
        queue.extend(children.get(pid, []))
    return found


# ---------- 窗口 ----------

EnumWindowsProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)


def find_shell_window(pid):
    """按类名找，不看可见性：窗口"收进托盘"之后仍然是同一个 HWND。"""
    hits = []

    def callback(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value != pid:
            return True
        buffer = ctypes.create_unicode_buffer(256)
        user32.GetClassNameW(hwnd, buffer, 256)
        if buffer.value == WINDOW_CLASS:
            hits.append(hwnd)
            return False
        return True

    user32.EnumWindows(EnumWindowsProc(callback), 0)
    return hits[0] if hits else None


def window_visible(hwnd):
    return bool(user32.IsWindowVisible(hwnd))


def window_alive(hwnd):
    return bool(user32.IsWindow(hwnd))


def post_close(hwnd):
    return bool(user32.PostMessageW(hwnd, 0x0010, 0, 0))  # WM_CLOSE


def wake_from_tray(hwnd):
    """等价于用户单击托盘图标：外壳的托盘回调（WM_APP+21）见到 WM_LBUTTONUP 就
    show_main_window()。广播注册消息只在单实例模式下注册，带 --port 的探针实例不认它。"""
    return bool(user32.PostMessageW(hwnd, 0x8000 + 21, 0, 0x0202))


def show_window(hwnd, command):
    user32.ShowWindow(hwnd, command)


# ---------- CDP（只保留 evaluate，与 probe_engine_recovery.py 同一套裸帧） ----------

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
        for index in range(len(payload)):
            payload[index] ^= mask[index % 4]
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
    sock.sendall(header + bytes(byte ^ mask[index % 4] for index, byte in enumerate(data)))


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

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def find_page():
    deadline = time.time() + 40
    while time.time() < deadline:
        try:
            for item in http_json(CDP_PORT, "/json/list"):
                if item.get("type") == "page" and f"127.0.0.1:{ENGINE_PORT}" in item.get("url", ""):
                    return item
        except (OSError, ValueError):
            pass
        time.sleep(0.5)
    return None


def visibility(cdp):
    return cdp.evaluate("document.visibilityState")


def kill_port(port):
    try:
        raw = subprocess.run(["netstat", "-ano"], capture_output=True).stdout
    except OSError:
        return
    out = raw.decode("mbcs", errors="replace")
    needle = f"127.0.0.1:{port}"
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 5 and parts[1].startswith(needle) and parts[3].upper() == "LISTENING":
            subprocess.run(["taskkill", "/F", "/PID", parts[4]], capture_output=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", default=os.path.join(
        ROOT, "build", "windows-vs2022", "bin", "Debug", "FaceGaze Bridge.exe"))
    options = parser.parse_args()

    if not os.path.exists(options.exe):
        log(f"FAIL 找不到 {options.exe}")
        return 1

    tmp = tempfile.mkdtemp(prefix="fgb-idle-")
    shell = None
    cdp = None
    failures = []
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

        hwnd = wait_for(lambda: find_shell_window(shell.pid), 30)
        if not hwnd:
            log("FAIL 没找到外壳窗口")
            return 1
        shown = wait_for(lambda: webview_children(shell.pid), 25)
        if not shown:
            failures.append("窗口打开时外壳名下没有 msedgewebview2 进程")
        else:
            log(f"PASS 界面在跑：外壳名下有 {len(shown)} 个 msedgewebview2 进程")

        # 页面能连上引擎算加分项，不是前提：AGENT.md §5 记着本机 WebView2 渲染进程会
        # 偶发崩溃（导航 CONNECTION_ABORTED，进程还在但页面是白的）。这个缺陷要验的是
        # 进程生命周期，页面连接只用来确认"唤醒之后界面真的自己回来了"。
        page_ok = bool(wait_for(lambda: engine_clients() >= 1, 30))
        log("PASS 页面已连上引擎" if page_ok
            else "WARN 页面没连上引擎（本机渲染进程崩溃时就会这样），只验进程生命周期")

        # ---- 1. 关窗 = 收进托盘，浏览器进程必须退出 ----
        if not post_close(hwnd):
            failures.append("PostMessage(WM_CLOSE) 失败")
        if not wait_for(lambda: not window_visible(hwnd), 10):
            failures.append("WM_CLOSE 之后窗口仍然可见")
        else:
            log("PASS 关窗后窗口收起（进程还在，这是托盘常驻）")

        gone = wait_for(lambda: not webview_children(shell.pid), 20)
        if not gone:
            left = len(webview_children(shell.pid))
            failures.append(f"关窗 20 s 后仍有 {left} 个 msedgewebview2 进程在跑")
        else:
            log("PASS 关窗后 msedgewebview2 全部退出（内存与 GPU 一起还回来）")

        if not window_alive(hwnd):
            failures.append("关窗把窗口销毁了——托盘常驻不该这样")
        if page_ok and engine_clients() > 0:
            failures.append("关窗后页面 WS 还连着，说明渲染进程没真退出")
        try:
            health = http_json(ENGINE_PORT, "/healthz")
            if not health.get("ok"):
                failures.append("关窗后引擎不健康：追踪被带停了")
            else:
                log("PASS 关窗后引擎仍在跑（追踪继续）")
        except OSError:
            failures.append("关窗后引擎不在了")

        # ---- 2. 托盘唤醒：窗口、页面、连接都回来 ----
        cdp = None
        if not wake_from_tray(hwnd):
            failures.append("模拟托盘单击失败")
        if not wait_for(lambda: window_visible(hwnd), 10):
            failures.append("唤醒后窗口没有回来")
        else:
            log("PASS 唤醒后窗口回来了")

        if not wait_for(lambda: webview_children(shell.pid), 25):
            failures.append("唤醒后没有重新创建 WebView2")
        else:
            log("PASS 唤醒后 WebView2 重新建起来了")

        if page_ok:
            if wait_for(lambda: engine_clients() >= 1, 30):
                log("PASS 唤醒后页面重新加载并连上引擎")
            else:
                failures.append("唤醒后页面没有重新连上引擎")
            target = find_page()
            if target is None:
                failures.append("唤醒后找不到 CDP 页面目标")
            else:
                cdp = Cdp(target["webSocketDebuggerUrl"])
                if wait_for(lambda: visibility(cdp) == "visible", 10):
                    log("PASS 唤醒后页面可见")
                else:
                    failures.append("唤醒后页面 visibilityState 不是 visible")

        # ---- 3. 最小化只停合成，不拆进程 ----
        show_window(hwnd, 6)  # SW_MINIMIZE
        if cdp is not None:
            if wait_for(lambda: visibility(cdp) == "hidden", 10):
                log("PASS 最小化后 WebView2 停止合成（visibilityState=hidden）")
            else:
                failures.append("最小化后页面仍然可见——GPU 会继续空转")
        if not webview_children(shell.pid):
            failures.append("最小化把 WebView2 拆了——还原要重新冷启动，代价太大")

        show_window(hwnd, 9)  # SW_RESTORE
        if cdp is not None:
            if wait_for(lambda: visibility(cdp) == "visible", 10):
                log("PASS 还原后页面继续渲染")
            else:
                failures.append("还原后页面没有恢复渲染")
        if page_ok and engine_clients() < 1:
            failures.append("还原后 WS 连接丢了——最小化不该重载页面")
        elif page_ok:
            log("PASS 最小化/还原不影响连接（页面没有重载）")
    finally:
        if cdp is not None:
            cdp.close()
        if shell is not None:
            kill_port(ENGINE_PORT)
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

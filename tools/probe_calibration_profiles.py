"""命名校准存档的 IPC 探针。

自己拉起一个临时引擎（VMC 输入、临时 calibration.ini 与存档目录），通过 WebSocket 走一遍：
先在默认存档里调一条形状并保存（写的是默认存档自己的槽位）→ 新建默认参数存档（形状全透传，
默认存档的调校必须原样留着，切回来还在）→ 重名新建被拒 → 改一条形状后保存到该存档 → 恢复默认 →
应用存档（写回 calibration.ini）→ /api/calibration 回读 → 新建当前参数副本 → 非法名被拒 →
删掉"正在编辑的那份"（必须切回默认存档，不能继续跑已删存档的参数）→ 删掉其它存档（当前校准不变）→
列表与目录都清空；中间还走一遍导出（显式 path）→ 恢复默认 → 导入 →
非校准文件与不存在的文件被拒。

不需要硬件，也不碰用户的默认 calibration.ini 与存档目录。

用法：
    python tools/probe_calibration_profiles.py
    python tools/probe_calibration_profiles.py --cli build/windows-vs2022/bin/Debug/fgb-cli.exe
"""
import argparse
import base64
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

NAME = "探针 存档"
COPY_NAME = "探针 副本"


def free_tcp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def free_udp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def http_json(port, path):
    with urllib.request.urlopen(f"http://127.0.0.1:{port}{path}", timeout=2) as resp:
        return json.loads(resp.read().decode("utf-8"))


def recv_exact(sock, count):
    data = b""
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise ConnectionError("WS 连接被关闭")
        data += chunk
    return data


def recv_frame(sock):
    first, second = recv_exact(sock, 2)
    opcode = first & 0x0F
    length = second & 0x7F
    masked = bool(second & 0x80)
    if length == 126:
        (length,) = struct.unpack(">H", recv_exact(sock, 2))
    elif length == 127:
        (length,) = struct.unpack(">Q", recv_exact(sock, 8))
    mask = recv_exact(sock, 4) if masked else b""
    payload = recv_exact(sock, length)
    if masked:
        payload = bytes(payload[i] ^ mask[i % 4] for i in range(length))
    return opcode, payload


def connect_ws(port):
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    key = base64.b64encode(os.urandom(16)).decode()
    sock.sendall(
        (f"GET /ws HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
         "Upgrade: websocket\r\nConnection: Upgrade\r\n"
         f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    head = b""
    while b"\r\n\r\n" not in head:
        head += sock.recv(4096)
    if not head.startswith(b"HTTP/1.1 101"):
        raise RuntimeError(f"WS Upgrade 失败：{head[:80]!r}")
    sock.settimeout(0.2)
    return sock


def send_json(sock, payload):
    data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    mask = os.urandom(4)
    header = bytearray([0x81])
    if len(data) < 126:
        header.append(0x80 | len(data))
    else:
        header.append(0x80 | 126)
        header += struct.pack(">H", len(data))
    header += mask
    sock.sendall(bytes(header) + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))


def wait_for(sock, predicate, seconds, label):
    deadline = time.time() + seconds
    seen = []
    while time.time() < deadline:
        try:
            opcode, payload = recv_frame(sock)
        except socket.timeout:
            continue
        if opcode != 0x1:
            continue
        message = json.loads(payload)
        seen.append(message.get("type"))
        if predicate(message):
            return message, seen
    return None, seen


def wait_ack(sock, command, seconds=3.0):
    return wait_for(
        sock,
        lambda m: m.get("type") == "ack" and m.get("command") == command,
        seconds, f"{command} ack")


def jaw_shape(profile):
    return next((s for s in profile.get("shapes", []) if s.get("name") == "JawOpen"), None)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli",
                        default=os.path.join("build", "windows-vs2022", "bin", "Debug",
                                             "fgb-cli.exe"))
    args = parser.parse_args()
    if not os.path.isfile(args.cli):
        print(f"FAIL 找不到引擎：{args.cli}")
        return 1

    panel_port = free_tcp_port()
    vmc_port = free_udp_port()
    vrchat_port = free_udp_port()
    tmpdir = tempfile.mkdtemp(prefix="fgb-calib-archive-probe-")
    calibration_path = os.path.join(tmpdir, "calibration.ini")
    # 「默认存档」自己的文件（ADR-0054）：与启动镜像同目录、同主名加 -default
    default_slot = os.path.join(tmpdir, "calibration-default.ini")
    profiles_dir = os.path.join(tmpdir, "profiles")

    proc = subprocess.Popen([
        args.cli, "run", "--source", "vmc", "--vmc-port", str(vmc_port),
        "--vrchat", f"127.0.0.1:{vrchat_port}",
        "--panel", str(panel_port),
        "--no-avatar-discovery", "--no-oscquery", "--no-saved-outputs",
        "--calibration", calibration_path,
        "--calibration-profiles", profiles_dir,
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    sock = None
    ok = True
    try:
        deadline = time.time() + 15
        while time.time() < deadline:
            try:
                http_json(panel_port, "/healthz")
                break
            except Exception:  # noqa: BLE001
                if proc.poll() is not None:
                    raise RuntimeError("引擎启动失败")
                time.sleep(0.1)
        else:
            raise RuntimeError("等待控制面超时")

        sock = connect_ws(panel_port)
        initial, _ = wait_for(sock, lambda m: m.get("type") == "calibration_profiles", 3.0,
                              "初始存档列表")
        if initial is None:
            print("FAIL 连接后没有收到 calibration_profiles")
            return 1
        print(f"初始存档：{initial.get('profiles')} dir={initial.get('dir')!r}")
        if initial.get("selected"):
            print(f"FAIL 初始选中项应为空（还没选过存档）：{initial.get('selected')!r}")
            return 1
        if not (initial.get("default_path") or "").endswith("calibration-default.ini"):
            print(f"FAIL 清单里没给出默认存档自己的文件：{initial.get('default_path')!r}")
            return 1

        # 先在「默认存档」里调一套（lo/hi 故意与后面命名存档的值不同，回读时分得清是谁），
        # 不带 profile 的保存写的就是默认存档，它必须落进自己的槽位（ADR-0054）
        send_json(sock, {"type": "set_calibration_shape", "name": "JawOpen",
                         "lo": 0.20, "hi": 0.90, "active": True})
        ack, _ = wait_ack(sock, "set_calibration_shape")
        if not ack or not ack.get("ok"):
            print(f"FAIL 设置默认存档的形状失败：{ack}")
            return 1
        send_json(sock, {"type": "save_calibration"})
        ack, _ = wait_ack(sock, "save_calibration")
        if not ack or not ack.get("ok"):
            print(f"FAIL 保存默认存档失败：{ack}")
            return 1
        if not os.path.isfile(default_slot):
            print(f"FAIL 保存默认存档没有写它自己的文件：{default_slot}")
            return 1
        print(f"默认存档已保存 → {ack.get('message')}")

        # 「新建：默认参数」= 与恢复默认同一份透传档案，且创建后立刻生效
        send_json(sock, {"type": "create_calibration_profile", "name": NAME,
                         "source": "default"})
        ack, _ = wait_ack(sock, "create_calibration_profile")
        if not ack or not ack.get("ok"):
            print(f"FAIL 新建默认参数存档失败：{ack}")
            return 1
        created = http_json(panel_port, "/api/calibration")
        if any(shape.get("active") for shape in created.get("shapes", [])):
            print("FAIL 新建默认存档后仍有形状处于校准状态")
            return 1
        listed, _ = wait_for(
            sock,
            lambda m: m.get("type") == "calibration_profiles" and NAME in m.get("profiles", []),
            3.0, "新建后的列表")
        if listed is None:
            print("FAIL 新建后列表里没有新存档")
            return 1
        print(f"新建默认 → {listed.get('profiles')}，形状全部透传")
        # 新建即选中：服务端要把这一份记成保存目标，界面重启后才停在这里
        if listed.get("selected") != NAME:
            print(f"FAIL 新建后选中项没有跟过去：{listed.get('selected')!r}")
            return 1

        # 新建存档不能动默认存档：切回默认存档必须拿回刚才那套（0.20/0.90），
        # 而不是新建时那份全透传，也不是别的存档
        send_json(sock, {"type": "reload_calibration"})
        ack, _ = wait_ack(sock, "reload_calibration")
        if not ack or not ack.get("ok"):
            print(f"FAIL 切回默认存档失败：{ack}")
            return 1
        back = jaw_shape(http_json(panel_port, "/api/calibration"))
        print(f"切回默认存档 → JawOpen: {back}")
        if back is None or not back.get("active"):
            print(f"FAIL 新建存档之后默认存档的调校丢了：{back}")
            return 1
        if abs(back["lo"] - 0.20) > 1e-3 or abs(back["hi"] - 0.90) > 1e-3:
            print(f"FAIL 切回默认存档拿到的不是它自己那套：{back}")
            return 1
        # 启动镜像必须跟着变成同一套：引擎下次启动读的是 calibration.ini，
        # 镜像不跟过去的话"重启后还是默认存档"就是假的
        with open(calibration_path, "rb") as mirror, open(default_slot, "rb") as slot_file:
            if mirror.read() != slot_file.read():
                print("FAIL 切回默认存档后启动镜像与默认存档的内容不一致")
                return 1

        # ---- 自动保存（ADR-0055）----
        # 页面在"离开校准页 / 切换存档 / 关窗"时会发这个；引擎退出前还会自己兜底一次。
        # ① 没有改动时不该写盘（切页很频繁，白白刷新时间戳、搅乱 .bak 都不划算）
        slot_mtime = os.stat(default_slot).st_mtime_ns
        bak_path = default_slot + ".bak"
        bak_mtime = os.stat(bak_path).st_mtime_ns if os.path.isfile(bak_path) else None
        send_json(sock, {"type": "autosave_calibration", "profile": ""})
        ack, _ = wait_ack(sock, "autosave_calibration")
        if not ack or not ack.get("ok"):
            print(f"FAIL 自动保存失败：{ack}")
            return 1
        if os.stat(default_slot).st_mtime_ns != slot_mtime:
            print("FAIL 没有改动时自动保存也写了盘")
            return 1

        # ② 有改动：写到"选中的那一份"（这里是默认存档槽），但不轮转 .bak
        send_json(sock, {"type": "set_calibration_shape", "name": "JawOpen",
                         "lo": 0.22, "hi": 0.92, "active": True})
        wait_ack(sock, "set_calibration_shape")
        send_json(sock, {"type": "autosave_calibration", "profile": ""})
        ack, _ = wait_ack(sock, "autosave_calibration")
        if not ack or not ack.get("ok"):
            print(f"FAIL 自动保存改动失败：{ack}")
            return 1
        with open(default_slot, encoding="utf-8") as slot_file:
            slot_text = slot_file.read()
        if "JawOpen = 0.2200 0.9200" not in slot_text:
            print(f"FAIL 自动保存没有写进默认存档：\n{slot_text[:400]}")
            return 1
        if bak_mtime is not None and os.stat(bak_path).st_mtime_ns != bak_mtime:
            print("FAIL 自动保存轮转了 .bak（手动保存的后悔药被冲掉了）")
            return 1
        print("自动保存 → 默认存档已更新，.bak 未动")

        # ③ 选中的存档已经不存在时必须失败，不能"顺手把它建回来"
        send_json(sock, {"type": "set_calibration_shape", "name": "JawOpen",
                         "lo": 0.23, "hi": 0.93, "active": True})
        wait_ack(sock, "set_calibration_shape")
        ghost = "不存在的存档"
        send_json(sock, {"type": "autosave_calibration", "profile": ghost})
        ack, _ = wait_ack(sock, "autosave_calibration")
        if ack is None or ack.get("ok"):
            print(f"FAIL 自动保存到不存在的存档没有被拒绝：{ack}")
            return 1
        ghost_files = [f for f in os.listdir(profiles_dir)
                       if f.startswith(ghost)] if os.path.isdir(profiles_dir) else []
        if ghost_files:
            print(f"FAIL 自动保存凭空造出了存档文件：{ghost_files}")
            return 1
        print(f"自动保存到不存在的存档被拒绝：{ack.get('error')}")
        # 把这一条改动清掉，后面的用例从确定状态开始
        send_json(sock, {"type": "autosave_calibration", "profile": ""})
        wait_ack(sock, "autosave_calibration")

        # 重名新建必须拒绝：否则一次手滑就把旧存档抹了
        send_json(sock, {"type": "create_calibration_profile", "name": NAME,
                         "source": "default"})
        ack, _ = wait_ack(sock, "create_calibration_profile")
        if ack is None or ack.get("ok"):
            print(f"FAIL 重名新建没有被拒绝：{ack}")
            return 1
        print(f"重名新建被拒绝：{ack.get('error')}")

        # 造一套非默认校准，然后「保存」直接写回选中的存档（正常保存就是一个存档）
        send_json(sock, {"type": "set_calibration_shape", "name": "JawOpen",
                         "lo": 0.12, "hi": 0.78, "active": True})
        ack, _ = wait_ack(sock, "set_calibration_shape")
        if not ack or not ack.get("ok"):
            print(f"FAIL 设置形状失败：{ack}")
            return 1

        send_json(sock, {"type": "save_calibration", "profile": NAME})
        ack, _ = wait_ack(sock, "save_calibration")
        if not ack or not ack.get("ok"):
            print(f"FAIL 保存到存档失败：{ack}")
            return 1
        if not os.path.isfile(calibration_path):
            print("FAIL 保存到存档时没有同时写 calibration.ini")
            return 1
        print(f"保存到存档 → {ack.get('message')}")

        # 恢复默认后再应用：必须真的把存档内容写回 calibration.ini 并热加载
        send_json(sock, {"type": "reset_calibration"})
        ack, _ = wait_ack(sock, "reset_calibration")
        if not ack or not ack.get("ok"):
            print(f"FAIL 恢复默认失败：{ack}")
            return 1
        reset_profile = http_json(panel_port, "/api/calibration")
        if jaw_shape(reset_profile) is None or jaw_shape(reset_profile).get("active"):
            print(f"FAIL 恢复默认后 JawOpen 仍在校准：{jaw_shape(reset_profile)}")
            return 1

        send_json(sock, {"type": "apply_calibration_profile", "name": NAME})
        ack, _ = wait_ack(sock, "apply_calibration_profile")
        if not ack or not ack.get("ok"):
            print(f"FAIL 应用存档失败：{ack}")
            return 1
        shape = jaw_shape(http_json(panel_port, "/api/calibration"))
        print(f"应用 → JawOpen: {shape}")
        if shape is None or not shape.get("active"):
            print("FAIL 应用存档后 /api/calibration 里 JawOpen 没有启用")
            return 1
        if abs(shape["lo"] - 0.12) > 1e-3 or abs(shape["hi"] - 0.78) > 1e-3:
            print(f"FAIL 应用后 lo/hi 与存档不一致：{shape}")
            return 1
        # 选中的存档要能被服务端记住：界面重开时下拉停在这一项，而不是弹回默认存档
        picked, _ = wait_for(
            sock,
            lambda m: m.get("type") == "calibration_profiles" and m.get("selected") == NAME,
            3.0, "应用后记住选中")
        if picked is None:
            print("FAIL 应用存档后服务端没有把选中项推回来")
            return 1
        print(f"选中 → {picked.get('selected')!r}")
        print(f"回读 → {calibration_path}")

        # 「新建：当前参数」= 把现在这套复制一份，应用后数值应当一致
        send_json(sock, {"type": "create_calibration_profile", "name": COPY_NAME,
                         "source": "current"})
        ack, _ = wait_ack(sock, "create_calibration_profile")
        if not ack or not ack.get("ok"):
            print(f"FAIL 复制当前参数新建失败：{ack}")
            return 1
        both, _ = wait_for(
            sock,
            lambda m: m.get("type") == "calibration_profiles"
            and NAME in m.get("profiles", []) and COPY_NAME in m.get("profiles", []),
            3.0, "复制后的列表")
        if both is None:
            print("FAIL 复制后列表里没有两份存档")
            return 1
        print(f"新建副本 → {both.get('profiles')}")

        send_json(sock, {"type": "reset_calibration"})
        wait_ack(sock, "reset_calibration")
        send_json(sock, {"type": "apply_calibration_profile", "name": COPY_NAME})
        ack, _ = wait_ack(sock, "apply_calibration_profile")
        copy_shape = jaw_shape(http_json(panel_port, "/api/calibration"))
        if not ack or not ack.get("ok") or copy_shape is None or not copy_shape.get("active"):
            print(f"FAIL 副本应用后没有恢复校准：{ack} {copy_shape}")
            return 1
        if abs(copy_shape["lo"] - 0.12) > 1e-3 or abs(copy_shape["hi"] - 0.78) > 1e-3:
            print(f"FAIL 副本内容与复制时不一致：{copy_shape}")
            return 1

        # ---- 导入 / 导出（ADR-0050）----
        # 显式给 path 就不弹系统对话框：探针不能点对话框，走这条同步路径
        export_path = os.path.join(tmpdir, "exported.ini")
        send_json(sock, {"type": "export_calibration", "path": export_path,
                         "profile": COPY_NAME})
        ack, _ = wait_ack(sock, "export_calibration")
        if not ack or not ack.get("ok") or not os.path.isfile(export_path):
            print(f"FAIL 导出校准失败：{ack}")
            return 1
        with open(export_path, encoding="utf-8") as exported:
            text = exported.read()
        if "JawOpen" not in text or f"name = {COPY_NAME}" not in text:
            print(f"FAIL 导出文件内容不对：{text[:200]!r}")
            return 1
        print(f"导出 → {ack.get('message')}")

        # 恢复默认后导入：文件里那套必须真的回到内存与 calibration.ini
        send_json(sock, {"type": "reset_calibration"})
        wait_ack(sock, "reset_calibration")
        send_json(sock, {"type": "import_calibration", "path": export_path})
        ack, _ = wait_ack(sock, "import_calibration")
        if not ack or not ack.get("ok"):
            print(f"FAIL 导入校准失败：{ack}")
            return 1
        imported = jaw_shape(http_json(panel_port, "/api/calibration"))
        if imported is None or not imported.get("active"):
            print(f"FAIL 导入后 JawOpen 没有启用：{imported}")
            return 1
        if abs(imported["lo"] - 0.12) > 1e-3 or abs(imported["hi"] - 0.78) > 1e-3:
            print(f"FAIL 导入后 lo/hi 与文件不一致：{imported}")
            return 1
        print(f"导入 → JawOpen: {imported}")

        # 不是校准档案的文件必须拒绝：清空校准比报错难查得多
        foreign_path = os.path.join(tmpdir, "not-a-profile.ini")
        with open(foreign_path, "w", encoding="utf-8") as foreign:
            foreign.write("[outputs]\nport = 9000\n")
        send_json(sock, {"type": "import_calibration", "path": foreign_path})
        ack, _ = wait_ack(sock, "import_calibration")
        if ack is None or ack.get("ok"):
            print(f"FAIL 非校准文件没有被拒绝：{ack}")
            return 1
        print(f"非校准文件被拒绝：{ack.get('error')}")

        send_json(sock, {"type": "import_calibration",
                         "path": os.path.join(tmpdir, "missing.ini")})
        ack, _ = wait_ack(sock, "import_calibration")
        if ack is None or ack.get("ok"):
            print(f"FAIL 不存在的文件没有被拒绝：{ack}")
            return 1

        # 非法名称必须拒绝（路径分隔符不能进文件名）
        send_json(sock, {"type": "create_calibration_profile", "name": "a/b",
                         "source": "default"})
        ack, _ = wait_ack(sock, "create_calibration_profile")
        if ack is None or ack.get("ok"):
            print(f"FAIL 非法存档名没有被拒绝：{ack}")
            return 1
        print(f"非法名称被拒绝：{ack.get('error')}")

        # 删掉"正在编辑的那一份"：下拉回到默认存档，内存也必须回到默认存档那套，
        # 否则界面写着默认存档、跑的还是已删存档的参数；再按保存就把已删存档的内容
        # 写进默认存档槽（ADR-0054 §6）。
        # 先把默认存档改成一组独有的值（0.30/0.85），才分得清现在跑的是谁。
        send_json(sock, {"type": "set_calibration_shape", "name": "JawOpen",
                         "lo": 0.30, "hi": 0.85, "active": True})
        wait_ack(sock, "set_calibration_shape")
        send_json(sock, {"type": "save_calibration"})
        ack, _ = wait_ack(sock, "save_calibration")
        if not ack or not ack.get("ok"):
            print(f"FAIL 保存默认存档失败：{ack}")
            return 1
        send_json(sock, {"type": "apply_calibration_profile", "name": NAME})
        ack, _ = wait_ack(sock, "apply_calibration_profile")
        if not ack or not ack.get("ok"):
            print(f"FAIL 切到存档失败：{ack}")
            return 1
        before_delete = jaw_shape(http_json(panel_port, "/api/calibration"))
        if before_delete is None or abs(before_delete["lo"] - 0.12) > 1e-3:
            print(f"FAIL 删除前应跑着存档自己那套：{before_delete}")
            return 1

        send_json(sock, {"type": "delete_calibration_profile", "name": NAME})
        ack, _ = wait_ack(sock, "delete_calibration_profile")
        if not ack or not ack.get("ok"):
            print(f"FAIL 删除正在编辑的存档失败：{ack}")
            return 1
        print(f"删除正在编辑的存档 → {ack.get('message')}")
        after_delete = jaw_shape(http_json(panel_port, "/api/calibration"))
        print(f"删除后 → JawOpen: {after_delete}")
        if after_delete is None or not after_delete.get("active"):
            print(f"FAIL 删除选中的存档后没有回到默认存档：{after_delete}")
            return 1
        if abs(after_delete["lo"] - 0.30) > 1e-3 or abs(after_delete["hi"] - 0.85) > 1e-3:
            print(f"FAIL 删除选中的存档后参数还是已删存档那套：{after_delete}")
            return 1
        gone, _ = wait_for(
            sock,
            lambda m: m.get("type") == "calibration_profiles"
            and NAME not in m.get("profiles", []),
            3.0, "删除选中存档后的列表")
        if gone is None or gone.get("selected"):
            print(f"FAIL 删除后选中项没有回到默认存档：{gone and gone.get('selected')!r}")
            return 1
        # 启动镜像也得跟着回到默认存档那套，不然重启后又变回已删存档
        with open(calibration_path, "rb") as mirror, open(default_slot, "rb") as slot_file:
            if mirror.read() != slot_file.read():
                print("FAIL 删除选中的存档后启动镜像没有回到默认存档")
                return 1

        # 剩下那份（不是当前编辑的）删掉：只是列表少一项，当前校准不该被换掉
        send_json(sock, {"type": "delete_calibration_profile", "name": COPY_NAME})
        ack, _ = wait_ack(sock, "delete_calibration_profile")
        if not ack or not ack.get("ok"):
            print(f"FAIL 删除副本失败：{ack}")
            return 1
        gone, _ = wait_for(
            sock,
            lambda m: m.get("type") == "calibration_profiles"
            and COPY_NAME not in m.get("profiles", []),
            3.0, "删除副本后的列表")
        if gone is None:
            print(f"FAIL 删除后列表里仍有副本：{gone}")
            return 1
        kept = jaw_shape(http_json(panel_port, "/api/calibration"))
        if kept is None or abs(kept["lo"] - 0.30) > 1e-3:
            print(f"FAIL 删掉别的存档时当前校准被换掉了：{kept}")
            return 1
        print(f"删除 → {gone.get('profiles')}")

        # 记住的那份被删掉后，选中项必须回到「默认存档」：重启不能停在不存在的名字上
        if gone.get("selected"):
            print(f"FAIL 存档删光后选中项没有回到默认：{gone.get('selected')!r}")
            return 1

        remaining = [f for f in os.listdir(profiles_dir) if f.endswith(".ini")] \
            if os.path.isdir(profiles_dir) else []
        if remaining:
            print(f"FAIL 存档目录仍有残留：{remaining}")
            return 1

        # ---- 退出兜底（ADR-0055）----
        # 关窗会释放 WebView2，页面那条自动保存不一定来得及发：引擎退出前必须自己存一次，
        # 否则"改了滑杆直接关软件"就白改了。
        send_json(sock, {"type": "set_calibration_shape", "name": "JawOpen",
                         "lo": 0.42, "hi": 0.66, "active": True})
        ack, _ = wait_ack(sock, "set_calibration_shape")
        if not ack or not ack.get("ok"):
            print(f"FAIL 退出前的改动没设上：{ack}")
            return 1
        send_json(sock, {"type": "quit"})
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            print("FAIL 引擎收到 quit 后没有退出")
            return 1
        with open(default_slot, encoding="utf-8") as slot_file:
            slot_text = slot_file.read()
        if "JawOpen = 0.4200 0.6600" not in slot_text:
            print(f"FAIL 退出时没有把未落盘的校准存下来：\n{slot_text[:400]}")
            return 1
        print("退出兜底 → 未落盘的校准已写回默认存档")
    except Exception as exc:  # noqa: BLE001
        print(f"FAIL {exc}")
        ok = False
    finally:
        if sock is not None:
            sock.close()
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()

    print("OK" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

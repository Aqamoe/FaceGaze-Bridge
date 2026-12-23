"""从已安装的 VRCFT 提取一份可独立运行的模块宿主运行时。

为什么需要：A 层（VRCFT 模块兼容）执行的是 VRCFaceTracking.ModuleProcess.exe，
它旁边需要 Core/SDK 和 .NET 运行时。只把模块 DLL 复制到 FGB 的模块仓还不够——
VRCFT 被卸载后，宿主就没了。这个脚本把 ModuleProcess 的依赖闭包（按
VRCFaceTracking.ModuleProcess.deps.json 解析）复制到发布包的 runtime/vrcft。

用法（在 dist 生成之后跑）：
    python tools/build_vrcft_runtime.py --dest dist/runtime/vrcft

默认从 Steam 的两个常见安装位置找 VRCFT，也可以 --source 指定。
"""

import argparse
import json
import os
import shutil
import sys
from datetime import datetime
from pathlib import Path

DEFAULT_CANDIDATES = [
    Path(r"C:\Program Files (x86)\Steam\steamapps\common\VRCFaceTracking"),
    Path(r"C:\Program Files\Steam\steamapps\common\VRCFaceTracking"),
]

DEFAULT_DOTNET_ROOTS = [
    Path(r"C:\Program Files\dotnet"),
]

# 这些即使 deps.json 没列出来也必须带：宿主启动器与运行时引导
ALWAYS = [
    "VRCFaceTracking.ModuleProcess.exe",
    "VRCFaceTracking.ModuleProcess.deps.json",
    "VRCFaceTracking.ModuleProcess.runtimeconfig.json",
    "VRCFaceTracking.Core.dll",
    "VRCFaceTracking.Core.deps.json",
    "VRCFaceTracking.Core.dll.config",
    "VRCFaceTracking.SDK.dll",
    "VRCFaceTracking.SDK.deps.json",
    "hostfxr.dll",
    "hostpolicy.dll",
    "coreclr.dll",
    "clrjit.dll",
    "System.Private.CoreLib.dll",
]


def find_source(explicit: str | None) -> Path:
    if explicit:
        path = Path(explicit)
        if (path / "VRCFaceTracking.ModuleProcess.exe").exists():
            return path
        raise SystemExit(f"指定目录里没有 VRCFaceTracking.ModuleProcess.exe：{path}")
    for candidate in DEFAULT_CANDIDATES:
        if (candidate / "VRCFaceTracking.ModuleProcess.exe").exists():
            return candidate
    raise SystemExit("没找到 VRCFT 安装目录，用 --source 指定（或先装一份 VRCFT）")


def dependency_files(root: Path) -> set[str]:
    deps_path = root / "VRCFaceTracking.ModuleProcess.deps.json"
    deps = json.loads(deps_path.read_text(encoding="utf-8-sig"))
    targets = deps.get("targets", {})
    target = None
    for name in targets:
        if "win-x64" in name:
            target = targets[name]
            break
    if target is None and targets:
        target = next(iter(targets.values()))

    names: set[str] = set()
    for info in (target or {}).values():
        for items in info.values():
            if not isinstance(items, dict):
                continue
            for rel in items:
                # 自包含发布的文件都被拍平到应用根目录，deps 里的 lib/netX/Name.dll
                # 实际对应 root/Name.dll
                names.add(os.path.basename(rel.replace("/", os.sep)))
    return names


def copy_file(src: Path, dest: Path) -> int:
    if not src.is_file():
        return 0
    shutil.copy2(src, dest / src.name)
    return src.stat().st_size


def parse_version_tuple(text: str) -> tuple[int, ...]:
    parts: list[int] = []
    for part in text.split("-")[0].split("."):
        if not part.isdigit():
            break
        parts.append(int(part))
    return tuple(parts)


def find_dotnet_root(explicit: str | None) -> Path | None:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    env_root = os.environ.get("DOTNET_ROOT")
    if env_root:
        candidates.append(Path(env_root))
    which_dotnet = shutil.which("dotnet")
    if which_dotnet:
        candidates.append(Path(which_dotnet).resolve().parent)
    candidates.extend(DEFAULT_DOTNET_ROOTS)

    for candidate in candidates:
        if (candidate / "host" / "fxr").is_dir() and (candidate / "shared").is_dir():
            return candidate
    return None


def pick_runtime_version(versions_dir: Path, requested: str) -> tuple[str, Path] | None:
    req = parse_version_tuple(requested)
    if not req or not versions_dir.is_dir():
        return None
    matches: list[tuple[tuple[int, ...], str, Path]] = []
    for child in versions_dir.iterdir():
        if not child.is_dir():
            continue
        ver = parse_version_tuple(child.name)
        if not ver or ver[0] != req[0] or ver < req:
            continue
        matches.append((ver, child.name, child))
    if not matches:
        return None
    matches.sort(key=lambda item: item[0], reverse=True)
    _, name, path = matches[0]
    return name, path


def bundle_dotnet_runtime(root: Path, dest: Path, explicit_dotnet_root: str | None) -> tuple[int, int, str | None]:
    """当源 VRCFT 为框架依赖发布（如 6.0.0）时，补齐 .NET 运行时并改写为自包含配置。"""
    rc_path = root / "VRCFaceTracking.ModuleProcess.runtimeconfig.json"
    if not rc_path.is_file():
        return 0, 0, None

    rc = json.loads(rc_path.read_text(encoding="utf-8-sig"))
    opts = rc.get("runtimeOptions", {})
    if opts.get("includedFrameworks"):
        return 0, 0, None

    frameworks: list[dict] = []
    if isinstance(opts.get("frameworks"), list):
        frameworks.extend(opts["frameworks"])
    elif isinstance(opts.get("framework"), dict):
        frameworks.append(opts["framework"])

    if not frameworks or (dest / "coreclr.dll").is_file():
        return 0, 0, None

    dotnet_root = find_dotnet_root(explicit_dotnet_root)
    if dotnet_root is None:
        raise SystemExit(
            "源 VRCFT 是框架依赖发布，缺少 .NET 运行时文件；未找到本机 dotnet 目录，请用 --dotnet-root 指定"
        )

    copied = 0
    total = 0
    included: list[dict] = []
    fxr_version: str | None = None
    skip_names = {".version"}

    for fw in frameworks:
        name = fw.get("name")
        version = fw.get("version")
        if not name or not version:
            continue
        picked = pick_runtime_version(dotnet_root / "shared" / name, version)
        if picked is None:
            raise SystemExit(f"在 {dotnet_root} 中找不到匹配的 {name} {version}")
        matched_ver, fw_dir = picked
        if fxr_version is None:
            fxr_version = matched_ver
        for entry in sorted(fw_dir.iterdir()):
            if not entry.is_file():
                continue
            if (
                entry.name in skip_names
                or entry.name.endswith(".deps.json")
                or entry.name.endswith(".runtimeconfig.json")
            ):
                continue
            if (dest / entry.name).exists():
                continue
            size = copy_file(entry, dest)
            copied += 1
            total += size
        included.append({"name": name, "version": matched_ver})

    if not included:
        return 0, 0, None

    if not (dest / "hostfxr.dll").is_file() and fxr_version is not None:
        fxr_picked = pick_runtime_version(dotnet_root / "host" / "fxr", fxr_version)
        if fxr_picked is None:
            raise SystemExit(f"在 {dotnet_root}\\host\\fxr 中找不到匹配的 hostfxr {fxr_version}")
        _, fxr_dir = fxr_picked
        size = copy_file(fxr_dir / "hostfxr.dll", dest)
        if size == 0:
            raise SystemExit(f"在 {fxr_dir} 中找不到 hostfxr.dll")
        copied += 1
        total += size

    opts.pop("framework", None)
    opts.pop("frameworks", None)
    opts["includedFrameworks"] = included
    (dest / "VRCFaceTracking.ModuleProcess.runtimeconfig.json").write_text(
        json.dumps(rc, indent=2) + "\n", encoding="utf-8"
    )

    # 自包含模式下 hostpolicy 依赖 deps.json 里的 runtimepack 条目来定位 coreclr 与 BCL
    app_deps_path = root / "VRCFaceTracking.ModuleProcess.deps.json"
    if app_deps_path.is_file():
        app_deps = json.loads(app_deps_path.read_text(encoding="utf-8-sig"))
        target_name = app_deps.get("runtimeTarget", {}).get("name", "")
        app_targets = app_deps.setdefault("targets", {})
        app_target = app_targets.get(target_name)
        if isinstance(app_target, dict):
            app_entry = next(
                (v for k, v in app_target.items() if k.startswith("VRCFaceTracking.ModuleProcess/")),
                None,
            )
            app_libs = app_deps.setdefault("libraries", {})
            for fw in included:
                fw_name = fw["name"]
                fw_ver = fw["version"]
                fw_deps_path = dotnet_root / "shared" / fw_name / fw_ver / f"{fw_name}.deps.json"
                if not fw_deps_path.is_file():
                    continue
                fw_deps = json.loads(fw_deps_path.read_text(encoding="utf-8-sig"))
                fw_target = fw_deps.get("targets", {}).get(target_name, {})
                for lib_key, lib_info in fw_target.items():
                    if not isinstance(lib_info, dict):
                        continue
                    pack_name, _, pack_ver = lib_key.partition("/")
                    rp_name = f"runtimepack.{pack_name}"
                    rp_key = f"{rp_name}/{pack_ver}"
                    app_target[rp_key] = lib_info
                    app_libs[rp_key] = {"type": "runtimepack", "serviceable": False, "sha512": ""}
                    if isinstance(app_entry, dict):
                        app_entry.setdefault("dependencies", {})[rp_name] = pack_ver
            (dest / "VRCFaceTracking.ModuleProcess.deps.json").write_text(
                json.dumps(app_deps, indent=2) + "\n", encoding="utf-8"
            )

    summary = ", ".join(f"{fw['name']} {fw['version']}" for fw in included)
    return copied, total, summary


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", help="VRCFT 安装目录")
    parser.add_argument("--dest", default="dist/runtime/vrcft", help="输出目录")
    parser.add_argument("--dotnet-root", help="可选：框架依赖版 VRCFT 补齐运行时用的 dotnet 根目录")
    args = parser.parse_args()

    root = find_source(args.source)
    dest = Path(args.dest).resolve()
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True, exist_ok=True)

    wanted = set(ALWAYS) | dependency_files(root)
    copied = 0
    total = 0
    for name in sorted(wanted):
        size = copy_file(root / name, dest)
        if size:
            copied += 1
            total += size

    net_copied, net_total, net_summary = bundle_dotnet_runtime(root, dest, args.dotnet_root)
    copied += net_copied
    total += net_total

    if not (dest / "VRCFaceTracking.ModuleProcess.exe").exists():
        raise SystemExit("复制结果里缺少 ModuleProcess.exe，检查源目录")
    for required in ("hostfxr.dll", "hostpolicy.dll", "coreclr.dll", "clrjit.dll", "System.Private.CoreLib.dll"):
        if not (dest / required).is_file():
            raise SystemExit(f"复制结果里缺少 .NET 运行时关键文件 {required}，运行时无法独立启动")

    # 许可证与来源说明：VRCFT 是 Apache-2.0，再分发二进制要保留声明。
    # Steam 安装目录里通常没有 LICENSE 文件，此时用本仓库的 Apache-2.0 全文，
    # 并单独写一份 VRCFaceTracking 的来源说明。
    license_copied = False
    for name in ("LICENSE", "LICENSE.txt", "LICENSE.md"):
        if (root / name).exists():
            copy_file(root / name, dest)
            license_copied = True
            break
    if not license_copied:
        repo_license = Path(__file__).resolve().parent.parent / "LICENSE"
        if repo_license.exists():
            shutil.copy2(repo_license, dest / "LICENSE")

    now = datetime.now().strftime("%Y-%m-%d %H:%M")
    notice = "\n".join(
        [
            "VRCFaceTracking (Apache-2.0)",
            "https://github.com/benaclejames/VRCFaceTracking",
            "",
            "本目录中的 VRCFaceTracking.ModuleProcess.exe、VRCFaceTracking.Core.dll、",
            "VRCFaceTracking.SDK.dll 及其 .NET 依赖来自上述项目。",
            "FaceGaze Bridge 仅按 ModuleProcess.deps.json 的依赖闭包复制文件，",
            "未修改这些二进制的内容。",
            "",
        ]
    )
    (dest / "NOTICE-VRCFaceTracking.txt").write_text(notice, encoding="utf-8")

    readme_lines = [
        "FaceGaze Bridge 内置的 VRCFT 模块宿主运行时",
        "================================================",
        "",
        f"提取自：{root}",
        f"提取时间：{now}",
        f"文件数：{copied}",
    ]
    if net_summary:
        readme_lines.append(f"补齐 .NET 运行时：{net_summary}")
    readme_lines.extend(
        [
            "",
            "来源项目：https://github.com/benaclejames/VRCFaceTracking",
            "许可证：Apache-2.0（见 LICENSE 与 NOTICE-VRCFaceTracking.txt）",
            "",
            "这是“精简”文件集：按 ModuleProcess.deps.json 解析出的依赖闭包，",
            "不含 VRCFT 的界面与内置推理。",
            "个别模块如果提示缺少程序集，把对应 DLL 从 VRCFT 安装目录补进来即可。",
            "",
        ]
    )
    (dest / "README-FGB.txt").write_text("\n".join(readme_lines), encoding="utf-8")

    print(f"运行时已生成：{dest}")
    print(f"  {copied} 个文件，{total / 1048576:.1f} MB")
    return 0


if __name__ == "__main__":
    sys.exit(main())

"""从矢量源生成 FaceGaze Bridge 全套图标资源。

输入：
    packaging/logo.svg        32–256px 标准版（G2 原构图微光精修）
    packaging/logo_small.svg  16/20/24px 小尺寸清晰强化版

输出：
    ui/logo.png               256×256 高分透明 PNG（界面侧栏 / README）
    packaging/icon.ico        9 档 PNG-in-ICO（16/20/24/32/40/48/64/128/256）

说明：
    Windows 上 Edge headless 对极小窗口（<128px）会裁切 SVG，因此统一按 512×512 透明渲染
    两份母图，再用 Pillow LANCZOS 下采样到各档位，确保每层完整无裁切且抗锯齿锐利。

依赖：Windows 自带 Microsoft Edge（headless）+ Pillow（开发期脚本，不影响运行时零依赖）。
"""
import io
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

from PIL import Image

ROOT = pathlib.Path(__file__).resolve().parent.parent
SVG_MAIN = ROOT / "packaging" / "logo.svg"
SVG_SMALL = ROOT / "packaging" / "logo_small.svg"
OUT_PNG = ROOT / "ui" / "logo.png"
OUT_ICO = ROOT / "packaging" / "icon.ico"

MASTER_SIZE = 512
SMALL_SIZES = (16, 20, 24)
MAIN_SIZES = (32, 40, 48, 64, 128, 256)
ALL_SIZES = SMALL_SIZES + MAIN_SIZES

EDGE_CANDIDATES = (
    r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
    r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
)


def find_edge() -> str:
    for candidate in EDGE_CANDIDATES:
        if os.path.exists(candidate):
            return candidate
    raise SystemExit("未找到 Microsoft Edge（msedge.exe）")


def render_master(edge: str, svg_path: pathlib.Path, tmp_dir: pathlib.Path) -> Image.Image:
    svg_text = svg_path.read_text(encoding="utf-8")
    html_path = tmp_dir / f"{svg_path.stem}.html"
    png_path = tmp_dir / f"{svg_path.stem}.png"
    html = (
        "<!doctype html><html><head><meta charset='utf-8'><style>"
        f"html,body{{margin:0;padding:0;width:{MASTER_SIZE}px;height:{MASTER_SIZE}px;"
        "overflow:hidden;background:transparent!important;}}"
        f"svg{{display:block;width:{MASTER_SIZE}px;height:{MASTER_SIZE}px;}}"
        f"</style></head><body>{svg_text}</body></html>"
    )
    html_path.write_text(html, encoding="utf-8")
    cmd = [
        edge,
        "--headless=new",
        "--disable-gpu",
        "--no-first-run",
        "--hide-scrollbars",
        "--force-device-scale-factor=1",
        "--default-background-color=00000000",
        f"--window-size={MASTER_SIZE},{MASTER_SIZE}",
        f"--screenshot={png_path}",
        html_path.as_uri(),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0 or not png_path.exists():
        raise RuntimeError(f"渲染 {svg_path.name} 失败 (rc={res.returncode}): {res.stderr}")
    im = Image.open(png_path).convert("RGBA")
    if im.size != (MASTER_SIZE, MASTER_SIZE):
        raise RuntimeError(f"母图尺寸不符：期望 {MASTER_SIZE}，实际 {im.size}")
    return im


def validate_layer(im: Image.Image, size: int, tag: str, max_corner_alpha: int = 0) -> None:
    if im.size != (size, size):
        raise RuntimeError(f"{tag} {size}px 尺寸不符：{im.size}")
    corners = [
        im.getpixel((0, 0))[3],
        im.getpixel((size - 1, 0))[3],
        im.getpixel((0, size - 1))[3],
        im.getpixel((size - 1, size - 1))[3],
    ]
    if any(a > max_corner_alpha for a in corners):
        raise RuntimeError(f"{tag} {size}px 四角不透明：{corners}")
    bbox = im.getbbox()
    if bbox is None or bbox[0] > 2 or bbox[1] > 2 or bbox[2] < size - 2 or bbox[3] < size - 2:
        raise RuntimeError(f"{tag} {size}px 图形内容异常或被裁切：bbox={bbox}")
    center_alpha = im.getpixel((size // 2, size // 2))[3]
    if center_alpha != 255:
        raise RuntimeError(f"{tag} {size}px 中心像素非不透明：alpha={center_alpha}")


def encode_png(im: Image.Image) -> bytes:
    buf = io.BytesIO()
    im.save(buf, format="PNG", optimize=True)
    return buf.getvalue()


def pack_ico(layers: list[tuple[int, bytes]]) -> bytes:
    """按 Windows PNG-in-ICO 格式打包多档 32-bit 透明图标。"""
    header = struct.pack("<HHH", 0, 1, len(layers))
    directory = bytearray()
    payload = bytearray()
    offset = 6 + 16 * len(layers)
    for size, data in layers:
        dim = 0 if size >= 256 else size
        directory.extend(struct.pack("<BBBBHHII", dim, dim, 0, 0, 1, 32, len(data), offset))
        payload.extend(data)
        offset += len(data)
    return header + bytes(directory) + bytes(payload)


def main() -> int:
    edge = find_edge()
    with tempfile.TemporaryDirectory(prefix="fgb-icons-") as tmp:
        tmp_dir = pathlib.Path(tmp)
        master_main = render_master(edge, SVG_MAIN, tmp_dir)
        master_small = render_master(edge, SVG_SMALL, tmp_dir)
        validate_layer(master_main, MASTER_SIZE, "master-main")
        validate_layer(master_small, MASTER_SIZE, "master-small")

    layers: list[tuple[int, bytes]] = []
    for size in ALL_SIZES:
        is_small = size in SMALL_SIZES
        source = master_small if is_small else master_main
        tag = "small" if is_small else "main"
        resized = source.resize((size, size), Image.Resampling.LANCZOS)
        # LANCZOS 下采样在圆角外侧可能产生极微弱振铃（alpha<=8），母图仍严格要求为 0
        validate_layer(resized, size, tag, max_corner_alpha=8)
        data = encode_png(resized)
        layers.append((size, data))
        print(f"  layer {size:3d}×{size:<3d} ({tag:5s}): {len(data):6d} bytes, bbox={resized.getbbox()}")

    png_256 = dict(layers)[256]
    OUT_PNG.write_bytes(png_256)
    ico_bytes = pack_ico(layers)
    OUT_ICO.write_bytes(ico_bytes)
    print(f"Wrote {OUT_PNG.relative_to(ROOT)} ({len(png_256)} bytes, 256×256)")
    print(f"Wrote {OUT_ICO.relative_to(ROOT)} ({len(ico_bytes)} bytes, {len(layers)} layers)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

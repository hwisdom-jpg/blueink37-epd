#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
epd_ssh_push.py — 通过 SSH 协议向 3.7blueink 墨水屏推送画面

依赖：
    pip3 install paramiko pillow numpy

工作原理：
    1. 把任意图片转换/抖动成 720x480、4bpp、六色的裸帧（172800 字节）
    2. 通过 SSH 连接到设备，执行远端命令 `epd-push`（或 `epd-push-raw`）
    3. 把裸帧写进 SSH channel 的 stdin，设备端收到后写显存并刷新

用法示例：
    # 推送一张图片（自动转换成 4bpp 六色帧）
    python3 epd_ssh_push.py push --host 192.168.1.50 --image photo.jpg

    # 使用 mDNS 名和自定义账号
    python3 epd_ssh_push.py push --host epd.local --user epd --password epd \\
        --image photo.png --method hybrid --preset photo --cell 2

    # 只写显存不刷新（连续调图时用）
    python3 epd_ssh_push.py push --host epd.local --image photo.png --no-refresh

    # 查看设备状态 / 清屏
    python3 epd_ssh_push.py status --host epd.local
    python3 epd_ssh_push.py clear  --host epd.local --color white

    # 只导出裸帧，不推送（然后可以用标准 ssh 命令手动推）
    python3 epd_ssh_push.py export --image photo.jpg -o frame.bin
    ssh epd@192.168.1.50 epd-push < frame.bin

裸帧格式（与固件一致）：
    720x480 像素，4bpp，每字节两个像素，高 4 位=左像素，低 4 位=右像素。
    720 行 x 240 字节/行 = 172800 字节，行优先。
    色码：黑 0x0 白 0x1 黄 0x2 红 0x3 蓝 0x5 绿 0x6（0x4/0x7 非法）。
"""

from __future__ import annotations

import argparse
import getpass
import os
import sys
import time
from pathlib import Path

try:
    import paramiko
except ImportError:
    paramiko = None

try:
    from PIL import Image
except ImportError:
    Image = None

try:
    import numpy as np
except ImportError:
    np = None


# ── 面板常量 ──────────────────────────────────────────────
EPD_W = 720
EPD_H = 480
EPD_FRAME_BYTES = EPD_W * EPD_H // 2   # 172800
EPD_ROW_BYTES = EPD_W // 2             # 360

# 4bpp 色码（与 epd_jd7601.h 一致）
CODE_BLACK, CODE_WHITE, CODE_YELLOW = 0x0, 0x1, 0x2
CODE_RED, CODE_BLUE, CODE_GREEN = 0x3, 0x5, 0x6

# 六色参考 RGB（E Ink Spectra 6 / JD7601 屏幕）
PALETTE_RGB = [
    (0, 0, 0),        # 0 黑
    (255, 255, 255),  # 1 白
    (238, 205, 60),   # 2 黄
    (196, 26, 40),    # 3 红
    (40, 80, 175),    # 5 蓝
    (42, 140, 85),    # 6 绿
]
PALETTE_CODES = [CODE_BLACK, CODE_WHITE, CODE_YELLOW,
                 CODE_RED, CODE_BLUE, CODE_GREEN]
PALETTE_NAMES = ["black", "white", "yellow", "red", "blue", "green"]

COLOR_BY_NAME = {
    "black": CODE_BLACK, "white": CODE_WHITE, "yellow": CODE_YELLOW,
    "red": CODE_RED, "blue": CODE_BLUE, "green": CODE_GREEN,
}

# 图片预处理预设（对齐 eink-dither convert.py，blur 略调大以压低六色抖动颗粒）
#  - photo：通用照片（默认）   - landscape：风景彩度更高 / 更多柔化
PRESETS = {
    "photo":     {"saturate": 1.25, "contrast": 1.08, "lift": 0.12, "blur": 2.0},
    "portrait":  {"saturate": 1.10, "contrast": 1.04, "lift": 0.18, "blur": 1.5},
    "landscape": {"saturate": 1.45, "contrast": 1.06, "lift": 0.10, "blur": 1.5},
    "flat":      {"saturate": 1.00, "contrast": 1.00, "lift": 0.00, "blur": 0.0},
    "text":      {"saturate": 1.00, "contrast": 1.15, "lift": 0.00, "blur": 0.0},
}


# ── 图片 → 裸帧 ────────────────────────────────────────────

def _nearest_palette_index(rgb):
    """RGB 三元色 → 调色板索引（欧氏距离，simple fallback）。"""
    r, g, b = rgb
    best, best_d = 0, 1 << 60
    for i, (pr, pg, pb) in enumerate(PALETTE_RGB):
        d = (r - pr) ** 2 + (g - pg) ** 2 + (b - pb) ** 2
        if d < best_d:
            best_d, best = d, i
    return best


def _quantize_simple(img, cell: int = 1):
    """不依赖 numpy 的最近色量化。cell>1 时按色块取平均后再量化。"""
    if cell > 1:
        w = (img.width + cell - 1) // cell
        h = (img.height + cell - 1) // cell
        small = img.resize((w, h), Image.Resampling.BOX)
        idx = [[_nearest_palette_index(small.getpixel((x, y)))
                for x in range(w)] for y in range(h)]
        return [[idx[y // cell][x // cell] for x in range(img.width)]
                for y in range(img.height)]
    return [[_nearest_palette_index(img.getpixel((x, y)))
             for x in range(img.width)] for y in range(img.height)]


def _quantize_eink_dither(img, method: str, preset: str, cell: int,
                          clean: int, noise: float, strength: float,
                          saturate, contrast, lift, blur):
    """复用工作区 eink-dither 库的 OKLab + 抖动算法（若可用）。

    注意 eink_dither.convert() 的 size 参数会产生正方形输出，
    这里传入的 img 已裁成 720x480，所以必须 square=False、size=None。
    cell>1 时先降采样量化，再最近邻放大，得到"色块尺度"效果。
    """
    import os as _os
    sys.path.insert(0, _os.path.join(_os.path.dirname(_os.path.abspath(__file__)), "eink_dither"))
    import eink_dither as ed

    # 预设先提供默认值，命令行显式参数可覆盖
    pre = dict(PRESETS.get(preset, {}))
    if saturate is not None:
        pre["saturate"] = saturate
    if contrast is not None:
        pre["contrast"] = contrast
    if lift is not None:
        pre["lift"] = lift
    if blur is not None:
        pre["blur"] = blur

    cell = max(1, int(cell))
    if cell > 1:
        w = max(8, EPD_W // cell)
        h = max(8, EPD_H // cell)
        work_img = img.resize((w, h), Image.Resampling.LANCZOS)
        out, info = ed.convert(
            work_img, palette="spectra6", method=method, size=None,
            square=False, pre=pre or None, clean=clean,
            noise=noise, strength=strength,
        )
        out = np.asarray(
            Image.fromarray(out).resize((EPD_W, EPD_H), Image.Resampling.NEAREST)
        )
    else:
        out, info = ed.convert(
            img, palette="spectra6", method=method, size=None,
            square=False, pre=pre or None, clean=clean,
            noise=noise, strength=strength,
        )
    if out.shape[:2] != (EPD_H, EPD_W):
        raise ValueError(f"eink-dither 输出尺寸错误: {out.shape[:2]}")
    # out 是 (H,W,3) uint8 的数组，颜色为调色板 RGB
    rgb = np.asarray(out).reshape(-1, 3)
    pal = np.array(PALETTE_RGB, dtype=np.int32)
    # (N,1,3) vs (1,6,3) -> (N,6) 距离
    # 注意：必须用 int32，int16 平方会溢出（255^2=65025 > 32767）
    dist = ((rgb[:, None, :].astype(np.int32) - pal[None, :, :]) ** 2).sum(axis=2)
    idx = dist.argmin(axis=1).reshape(EPD_H, EPD_W)
    return idx, info


def image_to_frame(path: str, *, method: str = "hybrid", preset: str = "photo",
                   cell: int = 2, clean: int = 1, noise: float = 0.09,
                   strength: float = 0.65, saturate=None, contrast=None,
                   lift=None, blur=None, rotate: int = 0,
                   use_dither: bool = True, verbose: bool = True) -> bytes:
    """把图片转成 172800 字节的 4bpp 裸帧。"""
    if Image is None:
        raise RuntimeError("需要 Pillow：pip3 install pillow")

    img = Image.open(path).convert("RGB")
    if rotate:
        img = img.rotate(rotate, expand=True)

    # 先按目标比例缩放并居中裁切（保持画面不拉伸）
    src_ratio = img.width / img.height
    dst_ratio = EPD_W / EPD_H
    if src_ratio > dst_ratio:
        new_h = EPD_H
        new_w = int(EPD_H * src_ratio)
    else:
        new_w = EPD_W
        new_h = int(EPD_W / src_ratio)
    img = img.resize((max(new_w, EPD_W), max(new_h, EPD_H)),
                     Image.Resampling.LANCZOS)
    left = (img.width - EPD_W) // 2
    top = (img.height - EPD_H) // 2
    img = img.crop((left, top, left + EPD_W, top + EPD_H))

    info = None
    if use_dither and np is not None:
        try:
            idx, info = _quantize_eink_dither(
                img, method, preset, cell, clean, noise, strength,
                saturate, contrast, lift, blur,
            )
        except Exception as e:
            if verbose:
                print(f"[W] eink-dither 不可用（{e}），退回最近色量化", file=sys.stderr)
            idx = _quantize_simple(img, cell)
    else:
        idx = _quantize_simple(img, cell)

    # 打包：每字节两个像素，高 4 位=左像素
    frame = bytearray(EPD_FRAME_BYTES)
    pal_codes = PALETTE_CODES
    for y in range(EPD_H):
        row = idx[y]
        out_off = y * EPD_ROW_BYTES
        for x in range(EPD_W // 2):
            hi = pal_codes[row[2 * x]]
            lo = pal_codes[row[2 * x + 1]]
            frame[out_off + x] = (hi << 4) | lo

    if verbose:
        colors = {}
        for i, name in enumerate(PALETTE_NAMES):
            cnt = sum(1 for row in idx for v in row if v == i)
            colors[name] = round(100.0 * cnt / (EPD_W * EPD_H), 1)
        print(f"[I] 已生成帧：{EPD_W}x{EPD_H}, {EPD_FRAME_BYTES} 字节")
        print("[I] 颜色占比：" + "  ".join(f"{k} {v}%" for k, v in colors.items()))
        if info:
            print(f"[I] 抖动算法：{method}，preset：{preset}，cell：{cell}")

    return bytes(frame)


# ── SSH 客户端 ─────────────────────────────────────────────

def _ssh_connect(host: str, port: int, user: str, password: str | None,
                 key: str | None, timeout: int):
    if paramiko is None:
        raise RuntimeError("需要 paramiko：pip3 install paramiko")
    client = paramiko.SSHClient()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    # 注意：不要启用 ssh-agent / 自动找私钥。paramiko 在切换认证方法时会重发
    # SSH_MSG_SERVICE_REQUEST，而 wolfSSH 1.4.20 在已接受 usrauth 服务后
    # 不再处理重复的 service request，会卡住直到超时。
    # 直接用 password（或显式 key）登一次即可。
    kwargs = dict(hostname=host, port=port, username=user,
                  timeout=timeout, allow_agent=False, look_for_keys=False)
    if password:
        kwargs["password"] = password
    if key:
        kwargs["key_filename"] = key
    client.connect(**kwargs)
    return client


def _read_all(channel):
    out = bytearray()
    while True:
        if channel.recv_ready():
            chunk = channel.recv(4096)
            if not chunk:
                break
            out += chunk
        if channel.exit_status_ready() and not channel.recv_ready():
            break
        time.sleep(0.02)
    return bytes(out)


def ssh_exec_stream(host: str, port: int, user: str, password: str | None,
                    key: str | None, command: str, payload: bytes | None,
                    timeout: int = 15, verbose: bool = True):
    """通过 SSH 执行命令，可选把 payload 流式写到 stdin。"""
    client = _ssh_connect(host, port, user, password, key, timeout)
    try:
        transport = client.get_transport()
        channel = transport.open_session()
        channel.settimeout(120)  # 刷屏可能要 20-40 秒
        channel.exec_command(command)

        if payload:
            off = 0
            while off < len(payload):
                n = channel.send(payload[off:off + 4096])
                if n <= 0:
                    break
                off += n
            channel.shutdown_write()

        stdout = _read_all(channel)
        stderr = bytearray()
        while channel.recv_stderr_ready():
            stderr += channel.recv_stderr(4096)
        status = channel.recv_exit_status()
        channel.close()

        if verbose:
            if stdout:
                print(stdout.decode("utf-8", "replace"), end="")
            if stderr:
                print("[设备 stderr] " + stderr.decode("utf-8", "replace"),
                      file=sys.stderr, end="")
        return status, bytes(stdout), bytes(stderr)
    finally:
        client.close()


# ── CLI 子命令 ─────────────────────────────────────────────

def cmd_push(args):
    frame = image_to_frame(
        args.image, method=args.method, preset=args.preset, cell=args.cell,
        clean=args.clean, noise=args.noise, strength=args.strength,
        saturate=args.saturate, contrast=args.contrast,
        lift=args.lift, blur=args.blur, rotate=args.rotate,
        use_dither=not args.no_dither,
    )
    if args.output:
        Path(args.output).write_bytes(frame)
        print(f"[I] 裸帧已保存到 {args.output}")

    password = args.password
    if password is None and not args.key:
        password = getpass.getpass("SSH 密码: ")

    cmd = "epd-push-raw" if args.no_refresh else "epd-push"
    if args.dry_run:
        print(f"[I] dry-run：将执行 `{cmd}`，发送 {len(frame)} 字节")
        return 0

    print(f"[I] 通过 SSH 连接 {args.user}@{args.host}:{args.port} ...")
    t0 = time.time()
    status, _, _ = ssh_exec_stream(
        args.host, args.port, args.user, password, args.key,
        cmd, frame, timeout=args.timeout,
    )
    elapsed = time.time() - t0
    if status == 0:
        print(f"[I] 推送完成，用时 {elapsed:.1f}s")
    else:
        print(f"[E] 设备返回退出码 {status}", file=sys.stderr)
    return status


def cmd_export(args):
    frame = image_to_frame(
        args.image, method=args.method, preset=args.preset, cell=args.cell,
        clean=args.clean, noise=args.noise, strength=args.strength,
        rotate=args.rotate, use_dither=not args.no_dither,
    )
    Path(args.output).write_bytes(frame)
    print(f"[I] 已导出 {args.output}（{len(frame)} 字节）")
    host = args.host or "<device-ip>"
    print(f"[I] 可用标准 ssh 推送：ssh {args.user}@{host} epd-push < {args.output}")
    return 0


def cmd_status(args):
    password = args.password
    if password is None and not args.key:
        password = getpass.getpass("SSH 密码: ")
    status, _, _ = ssh_exec_stream(
        args.host, args.port, args.user, password, args.key,
        "epd-status", None, timeout=args.timeout,
    )
    return status


def cmd_clear(args):
    password = args.password
    if password is None and not args.key:
        password = getpass.getpass("SSH 密码: ")
    status, _, _ = ssh_exec_stream(
        args.host, args.port, args.user, password, args.key,
        f"epd-clear {args.color}", None, timeout=args.timeout,
    )
    return status


def cmd_raw(args):
    """直接推送已有裸帧文件。"""
    data = Path(args.frame).read_bytes()
    if len(data) != EPD_FRAME_BYTES:
        print(f"[E] 帧大小错误：{len(data)}，应为 {EPD_FRAME_BYTES}", file=sys.stderr)
        return 2
    password = args.password
    if password is None and not args.key:
        password = getpass.getpass("SSH 密码: ")
    cmd = "epd-push-raw" if args.no_refresh else "epd-push"
    status, _, _ = ssh_exec_stream(
        args.host, args.port, args.user, password, args.key,
        cmd, data, timeout=args.timeout,
    )
    return status


def add_ssh_args(p, required=True):
    p.add_argument("--host", required=required, default=None,
                   help="设备 IP 或 mDNS 名（如 epd.local）")
    p.add_argument("--port", type=int, default=22)
    p.add_argument("--user", default="epd")
    p.add_argument("--password", default=os.environ.get("EPD_SSH_PASSWORD"))
    p.add_argument("--key", default=None, help="SSH 私钥路径（可选）")
    p.add_argument("--timeout", type=int, default=15, help="连接超时秒数")


def add_image_args(p):
    p.add_argument("--method", default="hybrid",
                   choices=["none", "floyd", "atkinson", "bluenoise", "hybrid"])
    p.add_argument("--preset", default="photo",
                   choices=["photo", "portrait", "landscape", "flat", "text"])
    p.add_argument("--cell", type=int, default=2,
                   help="色块尺度：2=默认（更干净）；1=逐像素（细节多但更花）")
    p.add_argument("--clean", type=int, default=1)
    p.add_argument("--noise", type=float, default=0.09)
    p.add_argument("--strength", type=float, default=0.65)
    p.add_argument("--saturate", type=float)
    p.add_argument("--contrast", type=float)
    p.add_argument("--lift", type=float)
    p.add_argument("--blur", type=float)
    p.add_argument("--rotate", type=int, default=0, choices=[0, 90, 180, 270])
    p.add_argument("--no-dither", action="store_true", help="用简单最近色代替抖动")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("push", help="转换图片并通过 SSH 推送")
    p.add_argument("--image", required=True)
    p.add_argument("--no-refresh", action="store_true", help="只写显存不刷新")
    p.add_argument("-o", "--output", help="同时保存裸帧到本地")
    p.add_argument("--dry-run", action="store_true")
    add_image_args(p)
    add_ssh_args(p)
    p.set_defaults(func=cmd_push)

    p = sub.add_parser("export", help="只导出裸帧，不推送")
    p.add_argument("--image", required=True)
    p.add_argument("-o", "--output", required=True)
    add_image_args(p)
    add_ssh_args(p, required=False)
    p.set_defaults(func=cmd_export)

    p = sub.add_parser("status", help="查询设备状态")
    add_ssh_args(p)
    p.set_defaults(func=cmd_status)

    p = sub.add_parser("clear", help="清屏")
    p.add_argument("--color", default="white", choices=list(COLOR_BY_NAME))
    add_ssh_args(p)
    p.set_defaults(func=cmd_clear)

    p = sub.add_parser("raw", help="推送已有裸帧文件")
    p.add_argument("--frame", required=True)
    p.add_argument("--no-refresh", action="store_true")
    add_ssh_args(p)
    p.set_defaults(func=cmd_raw)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())

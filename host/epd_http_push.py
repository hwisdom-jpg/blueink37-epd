#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
epd_http_push.py — 通过 WiFi/HTTP 向 3.7blueink 墨水屏推送画面

不需要 SSH：设备上的 HTTP 服务提供 /api/push 接口，本脚本负责
把图片转成 720x480 六色 4bpp 裸帧（172800 字节）并 POST 过去。

依赖：pip3 install pillow numpy  （图片转换）；无其它依赖（标准库 urllib）

用法：
    # 推送一张图片
    python3 epd_http_push.py push --host 192.168.31.229 --image photo.jpg

    # 查看设备状态
    python3 epd_http_push.py status --host 192.168.31.229

    # 只写显存不刷新
    python3 epd_http_push.py push --host 192.168.31.229 --image photo.png --no-refresh

    # 直接 POST 已有的 172800 字节裸帧
    python3 epd_http_push.py raw --host 192.168.31.229 --frame frame.bin

接口：
    GET  http://<ip>/              网页推图界面（浏览器可直接用）
    GET  http://<ip>/api/status    设备状态 JSON
    POST http://<ip>/api/push      body = 172800 字节 4bpp 帧
                                    ?refresh=false 或 X-Refresh: false 只写显存
"""
from __future__ import annotations

import argparse
import json
import sys
import time
import urllib.request
from pathlib import Path

from epd_ssh_push import (
    EPD_FRAME_BYTES,
    add_image_args,
    image_to_frame,
)


def _base(host: str, port: int) -> str:
    if host.startswith("http://") or host.startswith("https://"):
        return host.rstrip("/")
    if port == 80:
        return f"http://{host}"
    return f"http://{host}:{port}"


def http_get(host: str, port: int, path: str, timeout: int = 15) -> bytes:
    url = _base(host, port) + path
    with urllib.request.urlopen(url, timeout=timeout) as r:
        return r.read()


def http_post_frame(host: str, port: int, frame: bytes,
                    refresh: bool = True, timeout: int = 300) -> bytes:
    path = "/api/push" if refresh else "/api/push?refresh=false"
    url = _base(host, port) + path
    req = urllib.request.Request(
        url, data=frame, method="POST",
        headers={"Content-Type": "application/octet-stream"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read()


# ── CLI ───────────────────────────────────────────────────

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

    print(f"[I] POST http://{args.host}/api/push ({len(frame)} 字节, "
          f"refresh={not args.no_refresh}) ...")
    t0 = time.time()
    try:
        body = http_post_frame(args.host, args.port, frame,
                               refresh=not args.no_refresh, timeout=args.timeout)
    except Exception as e:
        print(f"[E] HTTP 请求失败: {e}", file=sys.stderr)
        print("[E] 确认设备在同一 WiFi 且 IP 正确（串口日志会打印 IP）；"
              "信号弱时重试几次。", file=sys.stderr)
        return 1
    print(body.decode("utf-8", "replace"))
    print(f"[I] 完成，耗时 {time.time() - t0:.1f}s")
    return 0


def cmd_status(args):
    try:
        body = http_get(args.host, args.port, "/api/status", timeout=args.timeout)
    except Exception as e:
        print(f"[E] HTTP 请求失败: {e}", file=sys.stderr)
        return 1
    try:
        print(json.dumps(json.loads(body), ensure_ascii=False, indent=2))
    except Exception:
        print(body.decode("utf-8", "replace"))
    return 0


def cmd_raw(args):
    data = Path(args.frame).read_bytes()
    if len(data) != EPD_FRAME_BYTES:
        print(f"[E] 帧大小错误: {len(data)}，应为 {EPD_FRAME_BYTES}", file=sys.stderr)
        return 2
    body = http_post_frame(args.host, args.port, data,
                           refresh=not args.no_refresh, timeout=args.timeout)
    print(body.decode("utf-8", "replace"))
    return 0


def cmd_ota(args):
    path = Path(args.bin)
    data = path.read_bytes()
    if len(data) < 0x100 or data[0] != 0xE9:
        print("[W] 文件开头不是 0xE9（ESP32 app 镜像魔数）——确认这是编译产物 .bin",
              file=sys.stderr)
    url = _base(args.host, args.port) + "/api/ota"
    print(f"[I] 上传固件 {path.name} ({len(data)} 字节) -> {url} ...")
    t0 = time.time()
    req = urllib.request.Request(
        url, data=data, method="POST",
        headers={"Content-Type": "application/octet-stream"})
    try:
        with urllib.request.urlopen(req, timeout=args.timeout) as r:
            print(r.read().decode("utf-8", "replace"))
    except Exception as e:
        print(f"[E] OTA 上传失败: {e}", file=sys.stderr)
        return 1
    print(f"[I] 上传完成，用时 {time.time()-t0:.1f}s；"
          f"设备正在重启（约 30-60 秒后重新连上 WiFi）")
    return 0


def cmd_ota_info(args):
    try:
        body = http_get(args.host, args.port, "/api/ota/info", timeout=args.timeout)
    except Exception as e:
        print(f"[E] HTTP 请求失败: {e}", file=sys.stderr)
        return 1
    print(body.decode("utf-8", "replace"))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("push", help="转换图片并 HTTP 推送")
    p.add_argument("--host", required=True, help="设备 IP（如 192.168.31.229）")
    p.add_argument("--port", type=int, default=80)
    p.add_argument("--image", required=True)
    p.add_argument("--no-refresh", action="store_true", help="只写显存不刷新")
    p.add_argument("-o", "--output", help="同时保存裸帧到本地")
    p.add_argument("--timeout", type=int, default=300,
                   help="HTTP 超时秒数（弱信号 WiFi 传输 172KB 可能较慢）")
    add_image_args(p)
    p.set_defaults(func=cmd_push)

    p = sub.add_parser("status", help="查询设备状态")
    p.add_argument("--host", required=True)
    p.add_argument("--port", type=int, default=80)
    p.add_argument("--timeout", type=int, default=15)
    p.set_defaults(func=cmd_status)

    p = sub.add_parser("raw", help="POST 已有裸帧文件")
    p.add_argument("--host", required=True)
    p.add_argument("--port", type=int, default=80)
    p.add_argument("--frame", required=True)
    p.add_argument("--no-refresh", action="store_true")
    p.add_argument("--timeout", type=int, default=300)
    p.set_defaults(func=cmd_raw)

    p = sub.add_parser("ota", help="上传 .bin 固件进行 WiFi OTA 升级")
    p.add_argument("--host", required=True)
    p.add_argument("--port", type=int, default=80)
    p.add_argument("--bin", required=True,
                   help="编译产物，如 ../firmware/build/epd_ssh_push.bin")
    p.add_argument("--timeout", type=int, default=600)
    p.set_defaults(func=cmd_ota)

    p = sub.add_parser("ota-info", help="查看 OTA 槽/版本信息")
    p.add_argument("--host", required=True)
    p.add_argument("--port", type=int, default=80)
    p.add_argument("--timeout", type=int, default=15)
    p.set_defaults(func=cmd_ota_info)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())

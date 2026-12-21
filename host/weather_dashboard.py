#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
weather_dashboard.py — 每日天气看板（Blu-Eink 3.7" 六色墨水屏，720×480）

流程：open-meteo 拉当前天气/3 天预报 → 用六色（黑/白/黄/红/蓝/绿）渲染看板
      → 720×480 4bpp 帧 → HTTP POST /api/push 推到设备。

设备在自动 light sleep 里也会被这个 HTTP 请求唤醒（见固件电源管理）。

用法：
    python3 weather_dashboard.py                    # 拉大同天气并推送
    python3 weather_dashboard.py --no-push --out preview.png   # 只渲染预览
    python3 weather_dashboard.py --lat 40.09361 --lon 113.29139 --city 大同
    python3 weather_dashboard.py --host 192.168.31.229

计划任务：见 docs/WEATHER.md（launchd 每天 08:00 运行）。
"""
from __future__ import annotations

import argparse
import datetime
import json
import math
import sys
import time
import urllib.parse
import urllib.request
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont, ImageFilter

# ── 面板常量 ─────────────────────────────────────────────
W, H = 720, 480
WHITE = (255, 255, 255)
BLACK = (0, 0, 0)
YELLOW = (238, 205, 60)
RED = (196, 26, 40)
BLUE = (40, 80, 175)
GREEN = (42, 140, 85)

CODE_OF_RGB = {
    BLACK: 0x0, WHITE: 0x1, YELLOW: 0x2,
    RED: 0x3, BLUE: 0x5, GREEN: 0x6,
}

DEFAULT_LAT = 40.09361
DEFAULT_LON = 113.29139
DEFAULT_CITY = "大同"

FONT_PATH = "/System/Library/Fonts/Hiragino Sans GB.ttc"
WEEKDAY = ["周一", "周二", "周三", "周四", "周五", "周六", "周日"]

# WMO weather code → (中文, 图标类型)
WMO = {
    0: ("晴", "sun"), 1: ("晴间多云", "partly"), 2: ("多云", "partly"),
    3: ("阴", "cloud"), 45: ("雾", "fog"), 48: ("雾凇", "fog"),
    51: ("毛毛雨", "rain"), 53: ("小雨", "rain"), 55: ("中雨", "rain"),
    56: ("冻雨", "rain"), 57: ("冻雨", "rain"),
    61: ("小雨", "rain"), 63: ("中雨", "rain"), 65: ("大雨", "rain"),
    66: ("冻雨", "rain"), 67: ("冻雨", "rain"),
    71: ("小雪", "snow"), 73: ("中雪", "snow"), 75: ("大雪", "snow"),
    77: ("雪粒", "snow"),
    80: ("阵雨", "rain"), 81: ("阵雨", "rain"), 82: ("强阵雨", "rain"),
    85: ("阵雪", "snow"), 86: ("阵雪", "snow"),
    95: ("雷阵雨", "thunder"), 96: ("雷暴冰雹", "thunder"), 99: ("雷暴冰雹", "thunder"),
}


def wmo_info(code):
    return WMO.get(int(code), ("天气", "cloud"))


# ── 文字（阈值化，只用调色板颜色，无抗锯齿灰） ───────────

_FONT_CACHE = {}


def font(size, weight="W3"):
    key = (size, weight)
    if key not in _FONT_CACHE:
        _FONT_CACHE[key] = ImageFont.truetype(
            FONT_PATH, size, index=2 if weight == "W6" else 0)
    return _FONT_CACHE[key]


def paste_text(img, xy, text, size, color, weight="W3", anchor="lt"):
    """把文字以 1-bit 方式（阈值化）贴到 img 上，anchor: l/m/r + t/m/b。"""
    if not text:
        return (xy[0], xy[1], 0, 0)
    f = font(size, weight)
    bbox = f.getbbox(text)
    w = max(1, bbox[2] - bbox[0])
    h = max(1, bbox[3] - bbox[1])
    mask = Image.new("L", (w + 2, h + 2), 0)
    ImageDraw.Draw(mask).text((1 - bbox[0], 1 - bbox[1]), text, font=f, fill=255)
    mask = mask.point(lambda v: 255 if v >= 96 else 0)
    x, y = xy
    if anchor[0] == "m":
        x -= w // 2
    elif anchor[0] == "r":
        x -= w
    if anchor[1] == "m":
        y -= h // 2
    elif anchor[1] == "b":
        y -= h
    img.paste(color, (int(x), int(y)), mask)
    return (int(x), int(y), w, h)


# ── 天气图标（全部用调色板颜色 + mask） ──────────────────

def _blob_mask(size, circles, rect=None):
    """用圆和矩形拼出一个形状的 L mask。circles: [(cx,cy,r), ...] 单位像素。"""
    m = Image.new("L", (size, size), 0)
    d = ImageDraw.Draw(m)
    for cx, cy, r in circles:
        d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=255)
    if rect:
        d.rectangle(rect, fill=255)
    return m


def draw_icon(img, kind, cx, cy, s):
    """在 (cx,cy) 画一个尺寸约 s 的六色天气图标。"""
    d = ImageDraw.Draw(img)

    if kind == "sun":
        r = s * 0.30
        for k in range(8):
            a = k * math.pi / 4
            x1 = cx + math.cos(a) * (r + s * 0.07)
            y1 = cy + math.sin(a) * (r + s * 0.07)
            x2 = cx + math.cos(a) * (r + s * 0.18)
            y2 = cy + math.sin(a) * (r + s * 0.18)
            d.line([x1, y1, x2, y2], fill=YELLOW, width=max(3, s // 22))
        d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=YELLOW)
        d.ellipse([cx - r * 0.55, cy - r * 0.55, cx + r * 0.55, cy + r * 0.55],
                  outline=WHITE, width=max(2, s // 45))
        return

    # 云（黑描边 + 白填充）
    if kind == "partly":
        sr = s * 0.17
        sx, sy = cx + s * 0.22, cy - s * 0.22
        for k in range(8):
            a = k * math.pi / 4
            d.line([sx + math.cos(a) * sr, sy + math.sin(a) * sr,
                    sx + math.cos(a) * (sr + s * 0.07), sy + math.sin(a) * (sr + s * 0.07)],
                   fill=YELLOW, width=max(2, s // 30))
        d.ellipse([sx - sr, sy - sr, sx + sr, sy + sr], fill=YELLOW)

    # 云形 mask（在 s*2 的画布上画）
    sz = int(s * 2.2)
    ox = oy = sz // 2 - int(s * 0.5)
    cs = [
        (ox + int(s * 0.30), oy + int(s * 0.58), int(s * 0.25)),
        (ox + int(s * 0.55), oy + int(s * 0.42), int(s * 0.30)),
        (ox + int(s * 0.80), oy + int(s * 0.55), int(s * 0.22)),
    ]
    rect = [ox + int(s * 0.18), oy + int(s * 0.50),
            ox + int(s * 0.95), oy + int(s * 0.78)]
    m = _blob_mask(sz, cs, rect)
    # 黑描边：膨胀 mask（用 mask paste，不盖掉后面的太阳）
    scale = max(2, s // 20) | 1
    outline = m.filter(ImageFilter.MaxFilter(scale))
    px = int(cx - sz / 2)
    py = int(cy - sz / 2)
    img.paste(BLACK, (px, py), outline)
    img.paste(WHITE, (px, py), m)

    if kind in ("rain", "snow", "thunder", "fog"):
        base_y = cy + s * 0.18
        if kind == "rain":
            for k in range(3):
                x = cx + (k - 1) * s * 0.22
                d.line([x, base_y, x - s * 0.06, base_y + s * 0.22],
                       fill=BLUE, width=max(3, s // 18))
        elif kind == "snow":
            for k in range(3):
                x = cx + (k - 1) * s * 0.22
                y = base_y + s * 0.1
                r = s * 0.07
                d.line([x - r, y, x + r, y], fill=BLUE, width=2)
                d.line([x, y - r, x, y + r], fill=BLUE, width=2)
                d.line([x - r * 0.7, y - r * 0.7, x + r * 0.7, y + r * 0.7], fill=BLUE, width=2)
                d.line([x - r * 0.7, y + r * 0.7, x + r * 0.7, y - r * 0.7], fill=BLUE, width=2)
        elif kind == "fog":
            for k in range(2):
                y = base_y + k * s * 0.13
                d.line([cx - s * 0.28, y, cx + s * 0.28, y], fill=BLUE, width=max(2, s // 25))
        elif kind == "thunder":
            pts = [(cx + s * 0.06, base_y), (cx - s * 0.1, base_y + s * 0.2),
                   (cx + s * 0.06, base_y + s * 0.2), (cx - s * 0.05, base_y + s * 0.42)]
            d.polygon(pts, fill=YELLOW)


# ── 天气数据 ─────────────────────────────────────────────

def fetch_weather(lat=DEFAULT_LAT, lon=DEFAULT_LON, timeout=25):
    q = urllib.parse.urlencode({
        "latitude": lat, "longitude": lon,
        "current": "temperature_2m,relative_humidity_2m,apparent_temperature,"
                   "weather_code,wind_speed_10m,is_day",
        "daily": "weather_code,temperature_2m_max,temperature_2m_min,"
                 "sunrise,sunset,precipitation_probability_max",
        "timezone": "Asia/Shanghai", "forecast_days": 3,
    })
    url = "https://api.open-meteo.com/v1/forecast?" + q
    with urllib.request.urlopen(url, timeout=timeout) as r:
        return json.loads(r.read())


def _round_temp(v):
    return int(round(float(v)))


def fmt_t(v):
    t = _round_temp(v)
    return ("-%d°" % -t) if t < 0 else ("%d°" % t)


# ── 渲染看板 ─────────────────────────────────────────────

def render_dashboard(wx, city=DEFAULT_CITY):
    """wx: open-meteo JSON → 720x480 六色 PIL Image。"""
    img = Image.new("RGB", (W, H), WHITE)
    d = ImageDraw.Draw(img)

    cur = wx["current"]
    daily = wx["daily"]
    dates = daily["time"]

    today = datetime.date.fromisoformat(dates[0])
    date_cn = "%d月%d日 %s" % (today.month, today.day, WEEKDAY[today.weekday()])

    cur_code = cur.get("weather_code", 0)
    cur_txt, cur_icon = wmo_info(cur_code)
    cur_t = cur.get("temperature_2m", 0)
    feels = cur.get("apparent_temperature", cur_t)
    hum = cur.get("relative_humidity_2m", 0)
    wind = cur.get("wind_speed_10m", 0)

    hi = daily["temperature_2m_max"][0]
    lo = daily["temperature_2m_min"][0]
    sunrise = daily.get("sunrise", [""])[0][11:16]
    sunset = daily.get("sunset", [""])[0][11:16]
    precip = daily.get("precipitation_probability_max", [0])[0]

    # ── 顶栏：黑底白字 ──
    d.rectangle([0, 0, W, 54], fill=BLACK)
    paste_text(img, (22, 27), city, 32, WHITE, "W6", "lm")
    paste_text(img, (104, 27), "天气", 20, WHITE, "W3", "lm")
    paste_text(img, (W - 20, 27), date_cn, 26, WHITE, "W3", "rm")

    # ── 主区：大温度 + 当前天气 + 图标 ──
    temp_color = BLUE if cur_t < 0 else (RED if cur_t >= 30 else BLACK)
    paste_text(img, (20, 62), fmt_t(cur_t), 140, temp_color, "W6", "lt")

    paste_text(img, (410, 72), cur_txt, 44, BLACK, "W6", "lt")
    paste_text(img, (412, 130), "体感 %s" % fmt_t(feels), 26, BLACK, "W3", "lt")
    draw_icon(img, cur_icon, 620, 128, 96)

    # 高低温
    paste_text(img, (24, 226), "最高", 24, BLACK, "W3", "lm")
    paste_text(img, (76, 224), fmt_t(hi), 38, RED, "W6", "lm")
    paste_text(img, (176, 226), "最低", 24, BLACK, "W3", "lm")
    paste_text(img, (228, 224), fmt_t(lo), 38, BLUE, "W6", "lm")

    # 湿度/风/降水
    paste_text(img, (420, 230), "湿度 %d%%   风 %.0f km/h" %
               (hum, wind), 22, BLACK, "W3", "lm")

    # 分隔线
    d.line([0, 280, W, 280], fill=BLACK, width=2)

    # ── 3 天预报（三栏） ──
    col_w = W // 3
    for i in range(min(3, len(dates))):
        x0 = i * col_w
        if i:
            d.line([x0, 290, x0, 438], fill=BLACK, width=2)
        dd = datetime.date.fromisoformat(dates[i])
        label = ("今天" if i == 0 else ("明天" if i == 1 else "后天"))
        paste_text(img, (x0 + 16, 296), "%s %s" % (label, WEEKDAY[dd.weekday()]),
                   24, BLACK, "W6", "lt")
        code = daily["weather_code"][i]
        txt, icon = wmo_info(code)
        draw_icon(img, icon, x0 + 54, 390, 62)
        paste_text(img, (x0 + 106, 342), txt, 26, BLACK, "W3", "lt")
        hi_i = _round_temp(daily["temperature_2m_max"][i])
        lo_i = _round_temp(daily["temperature_2m_min"][i])
        paste_text(img, (x0 + 106, 384), "%d°/%d°" % (hi_i, lo_i), 24,
                   BLACK, "W6", "lt")
        p_i = daily.get("precipitation_probability_max", [0, 0, 0])[i]
        paste_text(img, (x0 + 106, 418), "降水 %d%%" % p_i, 18, BLUE, "W3", "lt")

    # ── 底栏 ──
    d.line([0, 440, W, 440], fill=BLACK, width=2)
    paste_text(img, (16, 460), "日出 %s   日落 %s   降水 %d%%" %
               (sunrise, sunset, precip), 19, BLACK, "W3", "lm")
    paste_text(img, (W - 16, 460), "open-meteo · %s 更新" %
               datetime.datetime.now().strftime("%H:%M"), 16, BLACK, "W3", "rm")

    return img


# ── 帧打包 ───────────────────────────────────────────────

def img_to_frame(img):
    """720x480 六色图像 → 172800 字节 4bpp 帧（行优先，高 4 位=左像素）。"""
    if img.size != (W, H):
        raise ValueError("size must be 720x480")
    rgb = img.convert("RGB")
    px = rgb.load()
    frame = bytearray(W * H // 2)
    for y in range(H):
        base = y * (W // 2)
        for x in range(W // 2):
            a = CODE_OF_RGB.get(px[2 * x, y], 0)
            b = CODE_OF_RGB.get(px[2 * x + 1, y], 0)
            frame[base + x] = (a << 4) | b
    return bytes(frame)


# ── 设备地址 & 推送 ─────────────────────────────────────

def _status(host, timeout=4):
    """返回设备的 /api/status JSON；必须像设备才接受（别把路由器 401 当设备）。"""
    try:
        with urllib.request.urlopen("http://%s/api/status" % host, timeout=timeout) as r:
            d = json.loads(r.read())
        if isinstance(d, dict) and d.get("success") and "frame_bytes" in d:
            return d
    except Exception:
        pass
    return None


def resolve_host(host):
    """host 可用就用；否则试 epd.local / 扫网段找 /api/status。"""
    cand = [host] if host else []
    cand.append("epd.local")
    for h in cand:
        if _status(h):
            return h
    # 扫 192.168.31.0/24
    import concurrent.futures
    def probe(ip):
        return ip if _status(ip, timeout=2) else None
    ips = ["192.168.31.%d" % i for i in range(1, 255)]
    with concurrent.futures.ThreadPoolExecutor(max_workers=100) as ex:
        for r in ex.map(probe, ips):
            if r:
                return r
    return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lat", type=float, default=DEFAULT_LAT)
    ap.add_argument("--lon", type=float, default=DEFAULT_LON)
    ap.add_argument("--city", default=DEFAULT_CITY)
    ap.add_argument("--host", default="192.168.31.229")
    ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--out", default=None, help="保存预览 PNG 的路径")
    ap.add_argument("--no-push", action="store_true")
    ap.add_argument("--timeout", type=int, default=30)
    args = ap.parse_args(argv)

    wx = None
    for attempt in range(3):
        try:
            wx = fetch_weather(args.lat, args.lon)
            break
        except Exception as e:
            print("[W] fetch_weather 失败 (%d/3): %s" % (attempt + 1, e), file=sys.stderr)
            time.sleep(2)
    if wx is None:
        print("[E] 天气数据获取失败", file=sys.stderr)
        return 1
    img = render_dashboard(wx, args.city)
    if args.out:
        img.save(args.out)
        print("[I] preview saved:", args.out)

    frame = img_to_frame(img)
    print("[I] frame bytes:", len(frame))
    if args.no_push:
        return 0

    host = resolve_host(args.host)
    if not host:
        print("[E] 找不到设备（试过 %s / epd.local / 网段扫描）" % args.host,
              file=sys.stderr)
        return 1
    print("[I] device:", host)
    from epd_http_push import http_post_frame
    body = http_post_frame(host, args.port, frame, refresh=True, timeout=args.timeout)
    print("[I] push response:", body.decode("utf-8", "replace"))
    return 0


if __name__ == "__main__":
    sys.exit(main())

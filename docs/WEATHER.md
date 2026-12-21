# 天气看板（每天 08:00 自动推送）

`host/weather_dashboard.py`：open-meteo 拉天气 → 720×480 六色看板 → HTTP `/api/push` → 墨水屏。

- 地点：**山西大同** (40.09361, 113.29139)
- 数据：open-meteo 当前温度/体感/湿度/风/天气码 + 3 天高低温/天气码/降水概率/日出日落
- WMO 天气码映射中文 + 图标（晴/多云/阴/雨/雪/雾/雷阵雨）
- 排版：黑色顶栏（大同 + 日期）、大温度（负温蓝色）、当前天气 + 图标、最高/最低、
  湿度/风、3 天预报三栏、底部日出日落/降水/更新时间
- 所有文字阈值化为调色板颜色（无抗锯齿灰），直接打包 720×480 4bpp 帧
- 带设备发现：先试 `--host`，再试 `epd.local`，最后扫 192.168.31.0/24 找 `/api/status`

![weather preview](weather-preview.png)

## 手动运行

```bash
cd host
.venv/bin/python weather_dashboard.py            # 拉天气并推送
.venv/bin/python weather_dashboard.py --no-push --out p.png   # 只渲染预览
.venv/bin/python weather_dashboard.py --lat 40.09361 --lon 113.29139 --city 大同
```

## 每天 08:00 自动：macOS LaunchAgent

`~/Library/LaunchAgents/com.hwisdom.epd.weather.plist`（已安装）：

- ProgramArguments: `host/.venv/bin/python host/weather_dashboard.py --host 192.168.31.229 --timeout 120`
- StartCalendarInterval: Hour 8, Minute 0
- 日志: `host/weather.log` / `host/weather.err.log`
- 安装/重载:
  ```bash
  launchctl bootout gui/$(id -u)/com.hwisdom.epd.weather 2>/dev/null
  launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/com.hwisdom.epd.weather.plist
  ```
- 立即测试: `launchctl kickstart -k gui/$(id -u)/com.hwisdom.epd.weather`
- 查看状态: `launchctl print gui/$(id -u)/com.hwisdom.epd.weather | grep -E 'state|Hour'`

注意：
- Mac 在 8:00 睡着的话，launchd 的 StartCalendarInterval 会在唤醒后补跑。
- 设备平时在自动 light sleep，HTTP 请求会把它唤醒（见 README 电源管理）。
- 设备 IP 若变化：脚本会 fallback 到 `epd.local` 或扫网段。
- 实测一次 kickstart 运行成功：`device: epd.local` → `{"success":true,...}`。

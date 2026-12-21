# Blu-Eink 画面推送方案（WiFi / HTTP）

在 **ESP32-S3FH4R2**（4MB Flash + 2MB PSRAM）的 3.7 寸六色墨水屏设备上，
通过 **WiFi / HTTP** 把图像推送到屏幕显示（默认方式）。

> 之前也实现过 SSH 推图（wolfSSH），因兼容性/弱信号问题**默认已关闭**；
> 源码保留，`main.c` 里 `#define ENABLE_SSH 0`，改 1 重新编译即可恢复。

> 硬件信息来源：`../ESP32S3_3.7blueink_固件驱动逆向分析.md`、`../firmware_strings.txt`、
> `../Blu-Eink_硬件资料汇总.md`；整理见 [HARDWARE.md](HARDWARE.md)。

## 效果（WiFi / HTTP，默认方式）

```bash
# 1. 图片经 WiFi 推送（自动转换成 720x480 六色 4bpp 帧，POST /api/push）
python3 host/epd_http_push.py push --host 192.168.31.229 --image photo.jpg

# 2. 查询设备状态
python3 host/epd_http_push.py status --host 192.168.31.229

# 3. 浏览器打开设备网页也能推图（设备内置 index.html）
open http://192.168.31.229/
```

HTTP 接口：

| 接口 | 说明 |
|---|---|
| `GET /` | 网页推图界面（浏览器直接用） |
| `GET /api/status` | 设备状态 JSON（mode/ip/分辨率/PSRAM/uptime） |
| `POST /api/push` | body = 172800 字节 4bpp 帧；`?refresh=false` 或 `X-Refresh: false` 只写显存 |
| `POST /api/wifi` | 配网 body `ssid=...&pass=...`，保存后重启 |
| `GET /ota` | 网页固件升级页（浏览器选 .bin 上传） |
| `POST /api/ota` | body = 完整 .bin 固件镜像（WiFi OTA 升级） |
| `GET /api/ota/info` | 当前 OTA 槽 / 下一槽 / 版本 JSON |

SSH 推图（默认关闭）：`main.c` 里 `#define ENABLE_SSH 0`。改 1 重新编译可恢复，
默认凭据 `epd`/`epd`，端口 22，命令 `epd-push` / `epd-push-raw` / `epd-status` /
`epd-clear` / `epd-help`。

> 为什么默认不开 SSH：wolfSSH 1.4.20 有两个坑——paramiko 会在切换认证方法时
> 重发 SSH_MSG_SERVICE_REQUEST 把会话卡死（要 password-only）；
> 小窗口(DEFAULT_WINDOW_SZ=2000)下 stream_read 的窗口更新会死锁（要 512 字节分块读）。
> 弱信号 WiFi 下，原生 HTTP 推图更简单直接，且已经验证可用。

## 六色抖动 / 图像质量

`epd_ssh_push.py` 的 `--preset` 现在**真正生效**了（之前只打印名字），并调好了默认值：

| 参数 | 默认 | 说明 |
|---|---|---|
| `--method` | hybrid | 蓝噪声 + Atkinson 误差扩散 |
| `--preset` | photo | photo/portrait/landscape/flat/text，每个带 saturate/contrast/lift/blur |
| `--cell` | **2** | 色块尺度：2=更干净（推荐）；1=细节多但更花 |
| photo 的 blur | **2.0** | 柔化过密纹理，减少六色颗粒 |

实测这张羊群照：原默认（cell1 无预设）抖动很碎；改为 cell2 + photo 预设(blur2.0) 后
大片区域变干净、羊群仍可辨认。想更锐一点可以 `--cell 1` 或 `--blur 0.6`。

## OTA 升级进度页（黑白）

OTA 上传时屏幕前台显示黑白进度页：**固件升级 → 百分比大字 → 进度条 → 已接收字节 → 阶段提示**
（接收 0/25/50/75/100% → 校验 → 完成/失败）。

注意：电子纸整屏刷新一次约 29 秒，所以进度更新是「一帧一帧」的，一次 OTA 约 6-7 分钟。
预览见 [docs/ota-progress-preview.png](docs/ota-progress-preview.png)。

## 天气看板（每天 08:00 自动推送）

- `host/weather_dashboard.py`：open-meteo → 720×480 六色天气看板 → HTTP 推送
- 地点 山西大同；黑色顶栏+大温度+当前天气/图标+3 天预报+日出日落
- macOS LaunchAgent `com.hwisdom.epd.weather` 每天 08:00 运行（见 [docs/WEATHER.md](docs/WEATHER.md)）
- 预览：[docs/weather-preview.png](docs/weather-preview.png)

## 电源管理（自动 light sleep + WiFi 唤醒）

- `CONFIG_PM_ENABLE=y` + `CONFIG_FREERTOS_USE_TICKLESS_IDLE=y` + `esp_pm_configure(max=160,min=80,light_sleep_enable=true)`
- WiFi 用 `WIFI_PS_MIN_MODEM`：空闲时 CPU 自动进 light sleep，WiFi 保持关联；
  收到 WiFi 包（HTTP 请求）时由 WiFi MAC 唤醒 CPU → 处理请求 → 再睡回去。
- 实测：空闲 20s 后 ping 延迟 6–228ms，curl 0.29s；再空闲 15s 后 curl 0.23s。
- ⚠️ light sleep 时 USB-Serial/JTAG 会从系统消失（正常）；打开串口时 DTR/RTS
  可能复位设备。需要串口日志时先让设备保持活动（比如发请求）或重新插拔。
- 连接重试：断线自动重连（`esp_wifi_connect()`）；首次连接失败最多重试 5 次
  （`STA_TIMEOUT_MS=30000`）；落到 AP 配网模式且有凭据时，若 2 分钟无客户端
  连入 AP，会自动重启重试 STA。

## WiFi 固件升级（OTA）

分区表是双 OTA（`otadata` + `ota_0` + `ota_1`，各 1.875MB）。升级流程全 WiFi，不用接电脑。

```bash
# 1. 改代码后编译新固件
cd firmware && source env.sh && idf.py build

# 2. 通过 HTTP 上传（设备自动写入另一个 OTA 槽并重启）
cd ../host
.venv/bin/python epd_http_push.py ota --host 192.168.31.229 \
    --bin ../firmware/build/epd_ssh_push.bin

# 3. 查看运行槽与版本（升级前后对比）
.venv/bin/python epd_http_push.py ota-info --host 192.168.31.229
```

或者浏览器打开 `http://<设备IP>/ota` → 选 `.bin` → 上传并升级。

- 上传后设备会 `esp_ota_end` 校验，通过才 `esp_ota_set_boot_partition` 切换槽并重启
- 重启后约 30 秒开机自检 + 连 WiFi，之后 `/api/ota/info` 的 `running_partition` 会变成另一个槽
- 已实测：`ota_0 → ota_1 → ota_0` 往返两次；并 OTA 推送过 v1.1.0（`app_version` 变化）
- **第一次**从旧（单应用分区）固件切到双 OTA 分区表必须 USB 烧录一次（分区表变了）
- 升级期间不要断电；当前没有做回滚确认（`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` 未开）

## 目录结构

```
epd-ssh-push/
├── HARDWARE.md                 从逆向资料提取的硬件信息
├── README.md                   本文件
├── firmware/                   ESP-IDF 5.x 固件工程
│   ├── main/
│   │   ├── main.c              应用入口
│   │   ├── board_config.h      引脚定义（13/12/11/10/9/8）
│   │   ├── epd_jd7601.c/h      JD7601 六色屏驱动
│   │   ├── frame_buffer.c/h    PSRAM 帧缓冲（HTTP 与 SSH 共用）
│   │   ├── ssh_server.c/h      wolfSSH 服务端 + 认证 + exec 通道
│   │   ├── ssh_commands.c/h    epd-push/status/clear 命令
│   │   ├── ssh_hostkey.h       演示主机密钥（ECC P-256）
│   │   └── net_server.c/h      WiFi 配网 + HTTP 推图（兼容原有网页）
│   ├── idf_component.yml       wolfSSH/wolfSSL + mdns 依赖（在 main/ 下）
│   ├── partitions.csv          单应用大分区表（给 wolfSSH 留空间）
│   └── sdkconfig.defaults      PSRAM / WiFi / wolfSSH 配置
├── host/
│   ├── epd_http_push.py        图片转换 + HTTP(WiFi) 推送客户端（默认）
│   ├── epd_ssh_push.py         图片转换 + SSH 推送客户端（可选）
│   └── requirements.txt
└── docs/
    ├── BUILD.md                编译/烧录/密钥替换/凭据修改
    └── PROTOCOL.md             SSH 通道与裸帧格式
```

## 技术方案

- **SSH 服务端**：wolfSSH 1.4.20（ESP-IDF 托管组件 `wolfssl/wolfssh`），
  官方 ESP32 例程同款方案。密码认证 + exec 通道，二进制安全。
- **主机密钥**：ECDSA P-256（匹配 ESP32-S3 上 wolfSSL 托管组件的默认配置）。
  内置的是**公开演示密钥**，正式使用必须替换，见 [docs/BUILD.md](docs/BUILD.md)。
- **图像传输**：SSH exec channel 的 stdin 承载 172800 字节裸帧；
  设备端流式写入 PSRAM 帧缓冲，校验后驱动 JD7601 刷新（20–40 秒）。
- **HTTP 兼容**：保留原有网页推图 `/api/push` 和配网门户，SSH 与 HTTP 共用同一帧缓冲和锁。
- **PSRAM 必需**：172800 字节帧缓冲 + wolfSSH 缓冲，内部 SRAM 不够。

## 关键硬件事实（来自逆向）

| 项目 | 值 |
|---|---|
| MCU | ESP32-S3FH4R2，双核 240MHz，4MB QIO Flash，2MB QSPI PSRAM |
| 屏幕 | HINK-T037A05 / GDEH037E01，3.7″ 六色，720×480，4bpp |
| EPD 引脚 | MOSI=13, SCLK=12, CS=11, DC=10, RST=9, BUSY=8（**低=忙**） |
| 外挂 Flash | W25Q（GPIO 14–17），与启动 Flash 独立 |
| 单帧 | 720 行 × 240 字节 = 172,800 字节，行优先，高 4 位=左像素 |
| 六色码 | 黑 0 白 1 黄 2 红 3 蓝 5 绿 6（0x4/0x7 非法） |
| 驱动 | JD7601，刷完必须发 `0x02` POF 掉电 |

## 构建

本机环境已装好（ESP-IDF v5.3.2 + xtensa 工具链 + Python 3.12 venv）。一键激活：

```bash
cd firmware
source env.sh
idf.py build
idf.py -p /dev/cu.usbmodemXXX flash monitor
```

已实测编译成功：`build/epd_ssh_push.bin` 约 1.1 MB（0x112ac0），
app 分区 0x3f0000 还剩 73%。

详细步骤（含环境安装踩坑记录）见 [docs/BUILD.md](docs/BUILD.md)。

## 已知限制

- 暂只支持一个 SSH 客户端同时连接（设备内存/刷新互斥的取舍）。
- 主机密钥是内置的演示密钥，任何拿到固件的人都能伪造设备 —— 正式部署前请替换。
- 六色刷新很慢（20–40 秒），SSH 命令会等待刷新完成才返回退出码。
- 未启用 SFTP/SCP；画面推送通过 exec 通道 stdin 完成（`ssh ... epd-push < frame.bin`）。
- 分区表改为单应用（无 OTA），为 wolfSSH 留足 Flash；如需 OTA 请自行调整 `partitions.csv`。

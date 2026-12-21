# 编译、烧录与安全配置

## 0. 本机环境（已装好，2026-12-20）

| 组件 | 位置 |
|---|---|
| ESP-IDF v5.3.2 | `/Users/hwisdom/esp/esp-idf`（子模块已初始化） |
| 交叉编译工具链 | `~/.espressif/tools`（xtensa-esp-elf 13.2.0 等） |
| Python 虚拟环境 | `~/.espressif/python_env/idf5.3_py3.12_env`（**必须用 3.12**） |
| 主机侧 venv | `epd-ssh-push/host/.venv`（paramiko/Pillow/numpy） |

一键激活：

```bash
cd epd-ssh-push/firmware
source env.sh          # 设置 IDF_PATH / IDF_PYTHON_ENV_PATH 并 source export.sh
idf.py build
```

> **为什么必须用 Python 3.12 环境**：本机系统自带的 Python 3.9.6 的
> `importlib.metadata` 不会把 `ruamel.yaml` 规范化为 `ruamel_yaml` 去查找，
> 导致 ESP-IDF 依赖检查报 “Package was not found ... ruamel.yaml”。
> 我们用 Homebrew 的 Python 3.12 另建了 `idf5.3_py3.12_env`，
> 并在 `env.sh` 里设置 `IDF_PYTHON_ENV_PATH` 指向它。

已实测编译成功：`epd_ssh_push.bin` = 0x112ac0 字节（~1.1 MB），
分区 0x3f0000 还剩 73%。

## 1. 环境

- ESP-IDF **5.x**（工程在 v5.3.2 上规划；wolfSSH 组件声明 IDF ≥ 4.1）
- Python 3.8+，主机侧 `pip3 install -r host/requirements.txt`

```bash
. $IDF_PATH/export.sh
idf.py --version
```

## 2. 编译与烧录

```bash
cd epd-ssh-push/firmware
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodemXXX flash monitor
```

首次烧录必须插 USB；之后可继续用 HTTP OTA 页面（如果保留了 OTA 分区）或 `esptool.py`。

若 IDF 组件管理器不能联网下载依赖，可先手动拉取：

```bash
# 组件会在首次 build 时自动下载到 managed_components/
# 也可预先放置：
mkdir -p managed_components
# 从 https://components.espressif.com/components/wolfssl/wolfssh 下载 1.4.20
# 从 https://components.espressif.com/components/wolfssl/wolfssl 下载 5.8.2
```

## 3. ⚠️ 必须修改：SSH 凭据

编辑 `firmware/main/main.c`：

```c
#define EPD_SSH_USER     "epd"       // 改成你的用户名
#define EPD_SSH_PASSWORD "epd"       // 改成强密码
#define EPD_SSH_PORT     22
```

重新编译烧录。默认凭据仅用于演示，**任何能连上设备的人都能登录**。

## 4. ⚠️ 必须修改：主机密钥

`firmware/main/ssh_hostkey.h` 里内置的是**公开的演示 ECC 私钥**，任何拿到固件的人
都能伪造这台设备（中间人攻击）。正式部署请替换为自己的密钥：

```bash
# 生成 ECDSA P-256 私钥
openssl ecparam -name prime256v1 -genkey -noout -out my_key.pem
# 转成 DER
openssl ec -in my_key.pem -outform DER -out my_key.der
# 查看字节
xxd -i my_key.der
```

把 `xxd -i` 输出的字节数组粘贴到 `ssh_hostkey.h`，替换 `EPD_SSH_HOST_KEY[]`，
并保持 `EPD_SSH_HOST_KEY_LEN` 为 `sizeof(EPD_SSH_HOST_KEY)`。

> 为什么用 ECC 而不是 RSA：ESP32-S3 上 wolfSSL 托管组件默认启用 ECC、关闭 RSA
> （`WOLFSSH_NO_RSA`），所以主机密钥用 ECDSA P-256 最省事。若必须要 RSA，
> 需要自定义 `user_settings.h`（设置 `MY_USE_RSA=1`）并覆盖托管组件配置，较复杂。

## 5. WiFi 配置

- 首次启动：若 `board_config.h` 的 `WIFI_SSID` 仍是占位符，设备会进入 AP 配网模式
  （热点名 `EPD-Setup-XXXX`），浏览器打开 `http://192.168.4.1/` 填写账号密码。
- 也可以直接改 `board_config.h` 的 `WIFI_SSID` / `WIFI_PASS` 后编译烧录。
- 配网信息存在 NVS，重启后自动连接。

## 6. 验证

烧录后打开串口监视器（115200），应看到：

```
I (xxx) main: === epd-ssh-push v1.0 ===
I (xxx) epd: ... WiFi connected / AP mode ...
I (xxx) sshd: SSH server listening on port 22
I (xxx) main: 启动完成。SSH: ssh epd@<device-ip> epd-help
```

从电脑测试：

```bash
ssh epd@<device-ip> epd-help       # 输入密码
ssh epd@<device-ip> epd-status
```

推送一张图片：

```bash
pip3 install -r host/requirements.txt
python3 host/epd_ssh_push.py push --host <device-ip> --image photo.jpg
```

## 7. 分区表说明

`partitions.csv` 使用**单应用大分区**（factory @ 0x10000，大小 0x3F0000 ≈ 3.94MB），
为 wolfSSH + wolfSSL + index.html 留足空间。代价是没有 OTA 双分区。

如需恢复双 OTA，可改用原工程的分区表，但要确认 wolfSSH 编译产物能塞进
1.875MB 的 app 分区（可能需要在 `user_settings.h` 关闭 SFTP/SCP/agent/fwd）。

## 8. 常见问题

- **`wolfSSH_accept failed` / 客户端连不上**：确认 `CONFIG_ESP_ENABLE_WOLFSSH=y`
  在 `sdkconfig.defaults` 中；确认组件下载成功（`managed_components/` 下有
  `wolfssl__wolfssh` 和 `wolfssl__wolfssl`）。
- **`psram` 分配失败**：确认 `sdkconfig` 里 `CONFIG_SPIRAM=y`、`CONFIG_SPIRAM_MODE_QUAD=y`，
  且板子是 2MB Quad PSRAM 版本。
- **刷屏失败/花屏**：检查 BUSY 极性（本工程按低=忙）、`board_config.h` 引脚、
  刷完是否发了 POF；首次点屏建议用逻辑分析仪抓 SPI。
- **主机密钥警告**：paramiko 首次连接会提示 unknown host，确认是你自己的设备后接受即可；
  也可用 `ssh-keyscan` 预置 known_hosts。

## 9. 环境安装踩坑记录（2026-12-20 实测）

从零安装 ESP-IDF 环境时先后遇到的问题与解法，重装时照做即可：

1. **下载慢 / GitHub 被拒**：本机系统代理在 `127.0.0.1:7890`，但 Python 的
   urllib / pip **不读 macOS 系统代理**，必须显式导出环境变量：
   ```bash
   export http_proxy=http://127.0.0.1:7890
   export https_proxy=http://127.0.0.1:7890
   export all_proxy=socks5://127.0.0.1:7890
   ```
   工具链下载可加 `export IDF_GITHUB_ASSETS=dl.espressif.com/github_assets`
   走 Espressif 镜像（实测 335 KB/s vs 直连 73 KB/s）。
2. **工具链安装**：`~/esp/esp-idf/tools/idf_tools.py install`（需写入 `~/.espressif`，
   注意文件权限/沙箱）。
3. **Python 环境**：系统 Python 3.9.6 的 `importlib.metadata` 查不到
   `ruamel.yaml`（`PackageNotFoundError`）。改用 Homebrew Python 3.12 重建：
   `/opt/homebrew/bin/python3.12 tools/idf_tools.py install-python-env`
   生成 `~/.espressif/python_env/idf5.3_py3.12_env`，
   并设置 `IDF_PYTHON_ENV_PATH` 指向它。
4. **git 子模块未初始化**（该 ESP-IDF 克隆的 submodule URL 都指向 gitee，需认证）：
   ```bash
   git config --global url."https://github.com/".insteadOf "https://gitee.com/"
   cd /Users/hwisdom/esp/esp-idf
   # 走代理 + 浅克隆；github 可能间歇性 TLS 失败，写重试循环：
   for i in $(seq 1 12); do
     git submodule update --init --depth 1 --jobs 4 && break; sleep 3
   done
   ```
5. **`Failed to resolve component 'mdns'`**：IDF 5.3 的 mdns 是托管组件，
   `idf_component.yml` 加上 `espressif/mdns: "^1.16.1"`。
6. **`Failed to resolve component 'esp_mac'`**：`esp_mac.h` 在 `esp_hw_support` 里，
   `REQUIRES` 改成 `esp_hw_support`。
7. **`wolfssl/options.h: No such file or directory`**：托管 wolfSSL 没有 options.h，
   在顶层 `CMakeLists.txt` 的 `project()` 之前加
   `set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DWOLFSSL_USER_SETTINGS")`。
8. **wolfSSH 1.4.20 API 与 master 不同**：
   - 无 `wolfSSH_ConstantCompare` → 自己写常量时间比较
   - 无 `wolfSSH_ChannelGetSessionCommandSz` → `strlen(ChannelGetSessionCommand())`
   - `wolfSSH_get_error()` 返回 int → 用 `%d` + `wolfSSH_get_error_name()`
   - 无 `wolfSSH_stream_send_eof()` → 用 `wolfSSH_stream_exit(ssh, code)`
9. **失败后 `build/` 目录会让 `idf.py set-target` 的 fullclean 拒绝执行**：
   手动 `rm -rf build` 后重来。

主机侧依赖（已装好在 `host/.venv`）：
```bash
cd epd-ssh-push/host
.venv/bin/python epd_ssh_push.py export --image test.png -o frame.bin --no-dither
```

## 10. 2026-12-21 更新：默认改用 HTTP 推图，SSH 关闭

- `main.c` 顶部 `#define ENABLE_SSH 0`：默认不启动 SSH 服务端（源码保留，改 1 可恢复）。
- 默认走 HTTP：`POST http://<ip>/api/push`（body=172800 字节 4bpp 帧）或浏览器 `http://<ip>/`。
- 主机工具：`host/epd_http_push.py push|status|raw`，已实测：
  - `/api/status` 返回成功（mode=sta, ip=192.168.31.229, frame_bytes=172800）
  - `POST /api/push` 返回 `{"success":true,...}`，串口确认 `刷新完成，用时 28940 ms`
- **WiFi 信号弱**：实测路由器的设备 BSSID RSSI 在 -83 ~ -89 dBm，会出现 ping 100% 丢包、
  时通时不通；HTTP TCP 也慢（曾 57.7s 才传完 172.8KB，有时 0.6s）。串口无 disconnect 日志，
  不是掉线重连问题，也没有启用休眠（`CONFIG_PM_ENABLE` 未开、`esp_wifi_set_ps(WIFI_PS_NONE)`
  已关 WiFi 省电）。**建议把设备挪近路由器**再试，弱信号是当前最大不稳定因素。
- 已开启的稳定性修复：`esp_wifi_set_ps(WIFI_PS_NONE)`（关 modem sleep）、
  断线自动 `esp_wifi_connect()` 重连、`s_ever_connected` 区分首次连接失败与掉线。
- 若以后恢复 SSH：需注意 paramiko 要 password-only（allow_agent=False,
  look_for_keys=False），且 `ssh_read_adapter` 的 512 字节分块读不能去掉
  （wolfSSH 1.4.20 stream_read 的窗口更新 bug）。

## 11. 2026-12-21：WiFi OTA 固件升级

- 分区表改成双 OTA：nvs 0x9000/20K、otadata 0xE000/8K、ota_0 0x10000/1.875M、ota_1 0x1F0000/1.875M。
  （**第一次必须 USB 烧录**新的分区表 + ota_data_initial.bin，之后就可以全 WiFi 升级了。）
- 新增 `main/ota_server.c/h`：
  - `GET  /ota`            网页固件升级页
  - `POST /api/ota`        body=完整 .bin（esp_ota_begin/write/end → set_boot_partition → 重启）
  - `GET  /api/ota/info`   running_partition / next_update / app_version 等 JSON
  - `/api/status` 增加 `ota_running`；推图与 OTA 互斥（OTA 期间 /api/push 返回 503）
- 主机工具 `host/epd_http_push.py` 新增 `ota` / `ota-info` 子命令。
- 首页 index.html 头部加了「固件升级 (OTA) →」链接。
- 版本设为 `PROJECT_VER 1.1.0`（CMakeLists），`/api/ota/info` 显示 app_version。
- 实测：
  1. USB 烧录新分区表 → ota_0 启动 → /api/ota/info: running ota_0, next ota_1
  2. POST /api/ota 947168 字节 → success → 重启 → running ota_1, next ota_0
  3. 再 OTA → 回 ota_0；OTA 后 HTTP 推图正常
  4. 用 OTA 推送 v1.1.0 → running ota_1, app_version "1.1.0"

## 12. 2026-12-21：自动 light sleep + WiFi 唤醒 + 连接重试

- sdkconfig.defaults 新增：CONFIG_PM_ENABLE、CONFIG_FREERTOS_USE_TICKLESS_IDLE、
  CONFIG_PM_SLP_IRAM_OPT、CONFIG_PM_RTOS_IDLE_OPT、CONFIG_ESP_WIFI_SLP_IRAM_OPT、
  CONFIG_FREERTOS_HZ=1000。
- main.c 结尾 esp_pm_configure(max 160 / min 80 / light_sleep_enable=true)；
  net_server.c 把 esp_wifi_set_ps 从 WIFI_PS_NONE 改回 WIFI_PS_MIN_MODEM（必须）。
- 注意：改 sdkconfig.defaults 后要删掉 firmware/sdkconfig 让它重新生成。
- 连接重试：STA_TIMEOUT_MS 15000→30000；DISCONNECTED 事件不再首次失败就放弃，
  最多重试 5 次；AP 配网模式下有凭据且 2 分钟无客户端连接时 esp_restart() 重试。
- 实测：路由器重启后复位设备 → rssi -79 → 拿到 IP → "Light sleep: ENABLED" →
  空闲 20s 后 ping 6–228ms、curl 200/0.29s；再空闲 15s → curl 0.23s。
- light sleep 时 USB-Serial/JTAG 会消失（正常现象，IDF 文档亦有说明）。
- ⚠️ 有一次连接后连续 3 次 8s 超时（首次唤醒较慢），之后恢复正常；uptime 持续增长。

## 13. 2026-12-21：v1.1.2 — 默认关闭开机六色条自检

- main.c: `#define EPD_BOOT_SELFTEST 0`（默认；改 1 恢复自检）。
  原因：e-ink 断电保持画面，开机自检会把天气看板盖掉。
- 通过 HTTP OTA 升到 v1.1.2（965,968 字节，ota_1）成功；重启后 2 秒连上。
- 这样拔掉 USB 后即使重启，屏幕仍保持上次的看板图像。

## 14. 2026-12-21：v1.1.3 — OTA 黑白进度页

- 新增 `ota_progress.c/h` + `ota_font.h`（由 `host/gen_ota_font.py` 从 Hiragino 生成的 1-bit 字模）：
  在 720×480 帧缓冲上用黑/白（色码 0/1）画进度页：
  顶栏「固件升级」、阶段文字、130px 大字百分比、进度条、已接收字节、提示。
- `ota_server.c` 的 `ota_upload_post()` 接入：
  - 开始 → RECV 0%
  - 接收中每 25% → RECV n%（每次整屏刷新 ~29s，所以 OTA 变慢）
  - 收完 → VERIFY 100%（esp_ota_end 校验）
  - set_boot_partition 成功 → DONE 100%
  - 失败 → FAIL「升级失败」
- 注意：因为进度刷新很慢，一次 OTA 从 ~30s 变成 ~400s（第二轮实测 412s，7 次刷新 + 传输）。
  如果觉得太慢可以只保留 0% / 校验 / 完成 三帧。
- 实测：v1.1.2 → v1.1.3 第一次 OTA（旧固件无进度页，30.6s）；
  然后 v1.1.3 → v1.1.3 第二次 OTA（进度页生效，412.2s）成功；
  重启后 app_version 1.1.3；随后重推天气看板恢复正常。
- 预览：docs/ota-progress-preview.png

## 15. 2026-12-21：v1.1.4 — 反推原厂 Fast mono，OTA 进度页快刷 29s → 0.5s

- 用户指出：黑白画面不该用六色刷新逻辑（29s）。原厂固件有 "Fast mono timing:
  full panel, 120 Hz, 40 MHz SPI (known-good path)" 字符串。
- 反推（xtensa-esp32s3-elf-objdump）得到快速单色 LUT 设置序列：
  `cmd 0x00 data 0x0F 0xA9` → `cmd 0x20` + 799 字节 LUT（原厂 0x3c10cc3a）
  → `cmd 0x30 data 0x07`；之后照常 0x10 写帧 + 0x04/0x12/0x02 触发。
- 实测：`/api/mono_test` → `display_ms: 527`（六色 29000ms），快 55 倍。
- `epd_jd7601.c` 新增 `epd_fast_mono_enter()` / `epd_restore_six_color()`
  （硬件复位 + 0xE9 0x01 重新从 OTP 载入六色 LUT）。LUT 在 `fast_mono_lut.h`。
- `ota_server.c`: OTA 开始后先 `epd_fast_mono_enter()`；进度阈值 25%→5%
  （每帧 0.5s）；失败时 `epd_restore_six_color()`。成功后重启自然恢复六色。
- 实测 OTA：412s → 35.3s（v1.1.4 自更新）；随后 18.2s。
- 仍保留 `/api/mono_test` 诊断接口（测试完会 restore six color）。
- 修 weather_dashboard 的 resolve_host：以前会把路由器 192.168.31.1 的
  `/api/status` 401 JSON 当成设备；现校验 success && frame_bytes。
  fetch_weather 加 3 次重试（open-meteo 偶发 SSL EOF）。

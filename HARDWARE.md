# 3.7blueink 硬件信息提取

> 来源：`ESP32S3_3.7blueink_固件驱动逆向分析.md`、`firmware_strings.txt`、
> `Blu-Eink_硬件资料汇总.md`、`blu-eink/` 原理图/规格书/自研固件。
> 提取时间：2026-12-20。

## 1. 主控与整机

| 项目 | 值 | 来源 |
|---|---|---|
| MCU | **ESP32-S3FH4R2**（chip_id=9，双核 Xtensa LX7 240 MHz） | 镜像头 `0x000C`；`firmware_strings.txt:704`（FQBN `CPUFreq=240`） |
| 片内 Flash | **4 MB，QIO** | `firmware_strings.txt:704`（`FlashMode=qio,FlashSize=4M`） |
| 片内 PSRAM | **2 MB QSPI（Quad）** | 硬件汇总 §1/§2；`firmware_strings.txt:704`（`PSRAM=enabled`） |
| 无线 | 2.4 GHz Wi‑Fi (802.11b/g/n) + BLE 5.0 | 固件字符串 `Wi-Fi frame server`、`BLE` NUS |
| 屏幕 | **HINK‑T037A05 / EPD037A02 / GDEH037E01**，3.7″ 六色，480×720，234 PPI | `firmware_strings.txt:183`（`GDEH037E01`） |
| 驱动 IC | **JD7601**（工程名兼容 IST7163 路径） | `firmware_strings.txt:300`（`JD7601 raw 4bpp initialization`） |
| 外挂 Flash | **W25Q 系列 SPI NOR**（硬件 BOM 为 W25Q64 8 MB；固件可识别 W25Q256JV 32 MB） | `firmware_strings.txt:200`、`1190c` |
| 电池 | 480 mAh Li‑Po，TP4056 充电（约 200 mA），DW01A+8205A 保护 | 硬件汇总 §2/§6 |
| 按键 | BOOT=GPIO0（唤醒/短按/双击/长按），RESET=CHIP_PU | `firmware_strings.txt:66`、硬件汇总 §3 |
| 充电指示 | 红=充电，绿=满充 | 硬件汇总 §2 |
| 接口 | USB Type‑C（USB‑CDC + 烧录，115200 串口 CLI） | `firmware_strings.txt:127`（`Serial screen test commands (115200 baud)`） |

## 2. 引脚映射（权威）

来自 `引脚定义.docx`、原理图，并与固件字符串 `0x118A5 / 0x118DB / 0x1190C` 交叉验证：

| 外设 | 信号 | GPIO | 备注 |
|---|---|---|---|
| EPD（4 线 SPI，只写） | MOSI/SDA | **13** | 屏幕 SPI 数据 |
| | SCLK/SCL | **12** | 原厂 Fast mono 路径 40 MHz，自研 10 MHz |
| | CS | **11** | 片选，低有效 |
| | DC | **10** | H=数据，L=命令 |
| | RST | **9** | 复位，低有效 |
| | BUSY | **8** | **低电平=忙**（固件 `EPD waiting for BUSY release` + 原厂例程双证） |
| 外挂 W25Q（独立 SPI） | MOSI | **15** | |
| | MISO | **16** | |
| | CS | **17** | |
| | SCLK | **14** | |
| 电池检测 | ADC | **GPIO4** | R1=100k（上臂）、R2=200k（下臂）、串联 10k，分压比 2/3 |
| BOOT/WAKE | 输入 | **GPIO0** | strapping 脚：开机按住进下载模式 |
| RESET | — | CHIP_PU | 硬件复位键 |

⚠️ 不要使用 `blu-eink/pin_map.h`（废弃映射）和 `引脚对应表_原厂原理图.png`（RPi 转接板映射）。

## 3. 屏幕电气与时序

| 项目 | 值 |
|---|---|
| 分辨率 | 480×720，4bpp，单帧 **172,800 字节**（720 行 × 240 字节/行，行优先，高 4 位=左像素） |
| 色码（4bpp，每字节两像素） | 黑 `0x0`→`0x00`、白 `0x1`→`0x11`、黄 `0x2`→`0x22`、红 `0x3`→`0x33`、蓝 `0x5`→`0x55`、绿 `0x6`→`0x66`；`0x4`/`0x7` 非法 |
| 供电 | VDD 2.4–3.6 V（typ 3.0 V）；VGH≈+20 V、VGL≈−20 V 由板上升压产生 |
| 升压元件 | L2=47 µH、Q1=SI1304BDL、D1–D3=MBR0530、R6=2.2 Ω、R5=10 kΩ，GDR 控制、RESE 采样 |
| 复位序列 | `LOW 20ms → HIGH 10ms` 两轮，之后等 BUSY |
| 基本命令 | `0xE9` INIT(0x01)、`0x10` 写显存(172800B)、`0x04` PON、`0x12` DRF(0x00) 刷新、`0x02` POF(0x00) 掉电、`0x07` DSLP(0xA5) |
| 关键约束 | **刷完必须发 `0x02` POF**，否则 VGH/VGL 高压常挂伤屏；刷新 20–40 s；工作 0–50 °C |

原厂/固件刷新模式：Fast mono（40 MHz SPI，120 Hz，最稳）、ColorFast 两阶段、ColorQual 三阶段（6‑bit 索引，需 PSRAM）、native six‑color（JD7601 内部波形）。

## 4. 原厂固件通信与分区

| 项目 | 值 |
|---|---|
| BLE | Nordic UART Service：`6E400001/2/3-B5A3-F393-E0A9-E50E24DCCA9E`；设备名 `3.7blueink`；握手 ACK `AC 2F CA xx`；BLE OTA |
| Wi‑Fi | STA + 配网门户，SSID `3-7blueink`，POST `/save` 存 NVS；TCP 图传服务 `Wi-Fi frame server ready: ip:port`，帧头 magic/length/checksum；按需启动 |
| 串口 CLI | 115200 baud：`test/bars`、六色纯色、`status`、`version`、`flashinfo`、`cancel`、`help` |
| NVS 键 | `wifi_ssid`、`wifi_pass`、`ble_name`、`btn_short`、`btn_double`、`btn_long`、`sleep_mode`、`sleep_idle_s` |
| 分区表（原厂） | nvs 0x9000/20K、otadata 0xE000/8K、app0 0x10000/0x1B0000、app1 0x1C0000/0x1B0000、spiffs 0x370000/512K、coredump 0x3F0000/64K |
| 自研分区表 | nvs 0x9000/20K、otadata 0xE000/8K、app0 0x10000/0x1E0000、app1 0x1F0000/0x1E0000、spiffs 0x3D0000/192K |

## 5. SSH 开发所需的关键结论

1. **必须有 PSRAM**：172800 字节帧缓冲 + wolfSSH/协议栈缓冲，内部 SRAM 不够。
2. **显示接口已明确**：4 线 SPI（GPIO 13/12/11/10/9/8），BUSY 低=忙，刷完 POF。
3. **网络已具备**：Wi‑Fi STA/AP 自研固件已实现，SSH 只需在 lwIP 上监听 22 端口。
4. **图传格式已定义**：4bpp 行优先 172,800 字节，主机侧负责把图片量化/抖动成六色码。
5. **CPU/内存余量**：240 MHz 双核 + 2 MB PSRAM，足以跑轻量 SSH（ wolfSSH 或 mbedTLS 自实现）与 AES/SHA 加密。
6. **4 MB Flash 紧张**：app 分区 1.875 MB，加 SSH 库需控制体积（关闭 SFTP/大特性，复用现有 HTTP OTA）。

## 6. 实测修正：数据布局是 720 宽 × 480 高（不是 480×720）

2026-12-21 实测：按 480×720（240 字节/行 × 720 行）推送一张转 90° 的照片，
屏幕显示成“横着的 3 张”。按 720 宽 × 480 高（360 字节/行 × 480 行，行优先）
重新推送则显示正常。

- 规格书写的是 `Display Resolution 480(H)×720(V)`，但**控制器实际扫描布局**
  是 720(宽) × 480(高) 的横向帧：每行 360 字节，共 480 行 = 172800 字节。
- 4bpp，行优先，高 4 位=左像素；色码不变（0黑 1白 2黄 3红 5蓝 6绿）。
- 固件 `epd_jd7601.h` 的 `EPD_W=720, EPD_H=480` 及主机端 / index.html 均已按此修正。

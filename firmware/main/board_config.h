/*
 * board_config.h — 接线与 WiFi 配置
 *
 * ★ 引脚来源（本次按用户提供的《引脚定义.docx》确认，这是权威依据）：
 *
 *   static const int PIN_EPD_MOSI = 13;
 *   static const int PIN_EPD_SCLK = 12;
 *   static const int PIN_EPD_CS   = 11;
 *   static const int PIN_EPD_DC   = 10;
 *   static const int PIN_EPD_RST  = 9;
 *   static const int PIN_EPD_BUSY = 8;
 *
 *   另外板上还有：
 *   static const int PIN_WAKE_BUTTON = 0;
 *   static const int PIN_BATTERY_ADC = 4;
 *   static const int PIN_FLASH_SCLK  = 14;
 *   static const int PIN_FLASH_MOSI  = 15;
 *   static const int PIN_FLASH_MISO  = 16;
 *   static const int PIN_FLASH_CS    = 17;
 *
 * ── 修正记录 ────────────────────────────────────────────
 * 上一版我用的是 1/4/5/2/47/0，来源是屏幕模组原厂的「适配树莓派5」
 * 转接板原理图。那是原厂自己的演示转接板，不是这块 Blu-Eink 的布线，
 * 照那份烧录屏幕不会动。以用户提供的引脚定义为准。
 *
 * ── 两个已确认的技术点（不再有疑问）───────────────────────
 *
 * 1. 4 线 SPI，不是 3 线 9bit。
 *    原厂 3D7_E6_480x720_7601.c 用独立的 nDC 引脚区分命令/数据：
 *    SPI4W_WRITECOM 拉低 DC，SPI4W_WRITEDATA 拉高 DC。
 *    （此前 BS0 高电平的疑问由此解决：这块板按 4 线模式设计，DC 有效。）
 *
 * 2. BUSY 低电平 = 忙。
 *    原厂例程 READBUSY()：`if((P1IN & 0x04)==0x04) break;`
 *    即高电平才跳出等待，低电平一直等。
 *    屏规格书 HINK-T037A02-A0 第 7 页也写 "L: Driver is Busy"。
 *    两处独立印证，所以 EPD_BUSY_ACTIVE_HIGH 保持 0。
 *
 * ── 硬件风险提示 ─────────────────────────────────────────
 * · GPIO0 是 ESP32-S3 的 strapping 引脚。它在这里是唤醒按键，
 *   如果按键在开机瞬间被按住，芯片会进下载模式而不启动。
 *   正常使用没影响，但"开机没反应"时先确认没压住这个键。
 * · GPIO4 接电池 ADC，注意分压比，直接接电池会超 ADC 量程且可能损坏引脚。
 * · 外挂 W25Q64 占 14/15/16/17，本固件不使用它，但别让别的功能抢这几根。
 */
#ifndef BOARD_CONFIG_H
#define BOARD_CONFIG_H

/* ── 屏幕引脚（以《引脚定义.docx》为准）───────────────────── */
#define EPD_PIN_MOSI   13
#define EPD_PIN_SCK    12
#define EPD_PIN_CS     11
#define EPD_PIN_DC     10
#define EPD_PIN_RST     9
#define EPD_PIN_BUSY    8

/* 板上其它外设，本固件暂不使用，仅作记录避免将来冲突 */
#define PIN_WAKE_BUTTON   0
#define PIN_BATTERY_ADC   4
#define PIN_FLASH_SCLK   14
#define PIN_FLASH_MOSI   15
#define PIN_FLASH_MISO   16
#define PIN_FLASH_CS     17

#define EPD_SPI_HOST        SPI2_HOST
#define EPD_SPI_CLOCK_HZ    (10 * 1000 * 1000)   /* 10 MHz */

/* BUSY 极性：低电平=忙（原厂例程 + 规格书两处印证）。
   若初始化后等待全部"瞬间通过"、屏不刷，才需要考虑改成 1，
   但按现有资料这里不应该改。 */
#define EPD_BUSY_ACTIVE_HIGH   0

/* ── WiFi ─────────────────────────────────────────────────
   改成你家路由器的。ESP32-S3 只支持 2.4G，别填 5G 的 SSID。
   留成 "你的WiFi名字" 会跳过 STA 直接进 AP 配网模式。 */
#define WIFI_SSID   "你的WiFi名字"
#define WIFI_PASS   "你的WiFi密码"

#endif /* BOARD_CONFIG_H */

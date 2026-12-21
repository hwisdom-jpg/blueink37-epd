/*
 * epd_jd7601.h — 3.7 寸 E6 六色电子纸（JD7601）驱动
 *
 * 屏：兴泰盈科 HINK-T037A05 系列 / EPD037A02，480×720，六色
 *    黑 白 黄 红 蓝 绿
 * 接口：4 线 SPI（SCK / MOSI / CS / DC）+ RST + BUSY
 * 显存：4bit/pixel，单帧 480*720/2 = 172800 字节
 *
 * 时序与初始化命令移植自兴泰盈科官方开源例程
 *   osptek/display-epd-3.7inch-480x720  (CC BY 4.0)
 *   examples/esp32s3-jd7601-spi-bringup/main/screen_driver/screen_driver.c
 * 位序与调色板对照 examples/raspberry-pi-5_jd7601-spi-720x480（Python 版）。
 *
 * 色码（4bit）：
 *   0x0 黑  0x1 白  0x2 黄  0x3 红  0x5 蓝  0x6 绿
 *   0x4 / 0x7 未定义，不要用
 */
#ifndef EPD_JD7601_H
#define EPD_JD7601_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 面板规格 ───────────────────────────────────────────── */
#define EPD_W            720
#define EPD_H            480
/* 4bit/pixel：两个像素挤一个字节，高位像素在左 */
#define EPD_FRAME_BYTES  ((EPD_W) * (EPD_H) / 2)   /* 172800 */
#define EPD_ROW_BYTES    ((EPD_W) / 2)             /* 360 */

/*
 * ── 数据布局（实测确认）──────────────────────────────────
 *
 * 面板实测扫描方向是 **720(宽) × 480(高) 横向**，每行 360 字节
 * （720 像素 × 4bpp），共 480 行 → 172800 字节。
 *
 * 之前按 480×720（240 字节/行 × 720 行）推送会显示成“横着的 3 张”，
 * 说明真实布局是 720 宽 x 480 高、行优先：
 *
 *     fb[y * 360 + x]  =  第 y 行、第 x 个字节 (x = 0..359)
 *     该字节高 4 位 = 该行第 (2x)   个像素（左）
 *     该字节低 4 位 = 该行第 (2x+1) 个像素（右）
 *
 * 页面/主机端打包必须与此一致。
 */

#define EPD_TOTAL_BYTES  (EPD_ROW_BYTES * EPD_H)

/* 编译期校验：两个算法必须相等，防止改宽高时漏改 */
_Static_assert(EPD_TOTAL_BYTES == EPD_FRAME_BYTES,
               "帧大小自洽性检查失败：EPD_ROW_BYTES*EPD_H 应等于 EPD_FRAME_BYTES");

/* ── 六色色码 ─────────────────────────────────────────────
 * 取自原厂 3D7_E6_480x720_7601.c（每字节两像素，4bit/像素）：
 *   黑 0x00  白 0x11  黄 0x22  红 0x33  蓝 0x55  绿 0x66
 * 注意 0x44 被跳过 —— 六个色值不是 0..7 顺序排列。
 * 写错这个表，屏上就是花屏。 */
#define EPD_BLACK   0x0
#define EPD_WHITE   0x1
#define EPD_YELLOW  0x2
#define EPD_RED     0x3
#define EPD_BLUE    0x5
#define EPD_GREEN   0x6

/* 合法色码检查：0x4 和 0x7 未定义，不允许写进显存 */
#define EPD_COLOR_IS_VALID(c) \
    ((c) == EPD_BLACK  || (c) == EPD_WHITE || (c) == EPD_YELLOW || \
     (c) == EPD_RED    || (c) == EPD_BLUE  || (c) == EPD_GREEN)

/* 驱动配置。全部由调用方填，不写死引脚。 */
typedef struct {
    int pin_sck;
    int pin_mosi;
    int pin_cs;
    int pin_dc;
    int pin_rst;
    int pin_busy;
    int spi_host;          /* SPI2_HOST / SPI3_HOST */
    int spi_clock_hz;      /* 10 MHz 起，跑不稳降到 8 MHz */
    bool busy_active_high; /* BUSY 高电平=忙。默认 low=忙 */
} epd_config_t;

/*
 * 初始化：配置 GPIO/SPI、硬复位、发 INIT 命令。
 * 成功后屏处于已上电待写状态吗？不是 —— 这里只做复位和初始化，
 * 上电(0x04)由 epd_display() 内部完成，避免久挂高压。
 */
esp_err_t epd_init(const epd_config_t *cfg);

/*
 * 推一帧并刷新。
 *   fb 必须是 EPD_FRAME_BYTES 字节的 4bpp 缓冲，布局：
 *     行优先（480 宽 × 720 高），每行 240 字节，
 *     每字节 = (左像素色码 << 4) | (右像素色码)
 *   这个函数内部会：0x10 写显存 → 0x04 上电 → 0x12 刷新 → 0x02 掉电。
 *   timeout_ms 给整条流程的超时预算，建议 60000。
 */
esp_err_t epd_display(const uint8_t *fb, size_t len, uint32_t timeout_ms);

/*
 * 分段写入 + 单独触发刷新。
 * 用于内存不够一次性凑齐 172800 字节的场合：
 *   epd_begin_write() → 多次 epd_write_chunk() → epd_end_write_and_refresh()
 * 三者的总字节数必须正好 EPD_FRAME_BYTES。
 */
esp_err_t epd_begin_write(void);
esp_err_t epd_write_chunk(const uint8_t *data, size_t len);
esp_err_t epd_end_write_and_refresh(uint32_t timeout_ms);

/* 整屏填一个色码，主要用于点屏自检 */
esp_err_t epd_fill(uint8_t color_code, uint32_t timeout_ms);

/* 重启后画面会丢，深睡前确保已经刷新过 */
esp_err_t epd_sleep(void);

/* 进入原厂 Fast mono 黑白快刷模式（LUT 覆盖，需重启恢复六色） */
esp_err_t epd_fast_mono_enter(void);

/* 硬件复位 + 0xE9 0x01，恢复原厂六色 LUT */
esp_err_t epd_restore_six_color(void);

#ifdef __cplusplus
}
#endif

#endif /* EPD_JD7601_H */

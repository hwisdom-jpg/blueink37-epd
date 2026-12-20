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
#define EPD_W            480
#define EPD_H            720
/* 4bit/pixel：两个像素挤一个字节，高位像素在左 */
#define EPD_FRAME_BYTES  ((EPD_W) * (EPD_H) / 2)   /* 172800 */
#define EPD_ROW_BYTES    ((EPD_W) / 2)             /* 240 */

/*
 * ── 数据发送顺序（对齐原厂 3D7_E6_480x720_7601.c）────────────
 *
 * 原厂例程的循环：外层 col < 720，内层 row < 240，
 * 总共 720 × 240 = 172800 字节，与一帧完全相等。
 *
 * 展开这层关系：
 *   · 720 = 栅极线(gate)条数，也就是面板的垂直方向行数 EPD_H
 *   · 240 = 一条栅极线上 480 个像素打包后的字节数 EPD_ROW_BYTES
 *
 * 所以数据是 **行优先**：先送第 0 行 240 字节，再第 1 行 240 字节，
 * 一直到第 719 行。不存在列优先或转置。
 *
 * 驱动层实现上，0x10 之后是一整条连续 SPI 流，
 * 没有逐行设窗口，所以「顺序」完全由帧缓冲布局决定：
 *
 *     fb[y * 240 + x]  =  第 y 行、第 x 个字节
 *     该字节高 4 位 = 该行第 (2x)   个像素
 *     该字节低 4 位 = 该行第 (2x+1) 个像素
 *
 * 页面的打包函数 pack4bpp() 必须与这个布局完全一致，否则画面会错行。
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

#ifdef __cplusplus
}
#endif

#endif /* EPD_JD7601_H */

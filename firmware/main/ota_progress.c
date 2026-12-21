/*
 * ota_progress.c — OTA 黑白进度页
 *
 * 版式（720x480，只用 黑 0x0 / 白 0x1）：
 *   ┌───────────────────────────────────────┐
 *   │ 固件升级                              │ 黑色顶栏
 *   │ 正在接收固件                          │
 *   │            47%                        │ 130px 大字
 *   │  [█████████░░░░░░░░░░░░░░]            │ 进度条
 *   │ 已接收 450,000 / 965,968 字节         │
 *   │ 请勿断电，完成后自动重启              │
 *   └───────────────────────────────────────┘
 *
 * 调用 ota_progress_show() 会阻塞 ~29 秒（六色面板整屏刷新时间）。
 */
#include "ota_progress.h"
#include "ota_font.h"
#include "epd_jd7601.h"
#include "frame_buffer.h"

#include <string.h>
#include <stdio.h>
#include <stdint.h>

#include "esp_log.h"

static const char *TAG = "ota_prog";

#define BAR_X 60
#define BAR_Y 268
#define BAR_W 600
#define BAR_H 40

/* ── 像素/矩形 ─────────────────────────────────────────── */

static inline void put_px(uint8_t *fb, int x, int y, uint8_t code)
{
    if (x < 0 || x >= EPD_W || y < 0 || y >= EPD_H) return;
    uint8_t *b = fb + (size_t)y * EPD_ROW_BYTES + (x >> 1);
    if (x & 1) *b = (uint8_t)((*b & 0xF0) | (code & 0x0F));
    else       *b = (uint8_t)((*b & 0x0F) | ((code & 0x0F) << 4));
}

static void fill_rect(uint8_t *fb, int x0, int y0, int x1, int y1, uint8_t code)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= EPD_W) x1 = EPD_W - 1;
    if (y1 >= EPD_H) y1 = EPD_H - 1;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) put_px(fb, x, y, code);
}

/* ── 文字 ──────────────────────────────────────────────── */

static uint32_t utf8_next(const char **pp)
{
    const unsigned char *s = (const unsigned char *)*pp;
    uint32_t cp;
    int n;
    if (s[0] < 0x80) { cp = s[0]; n = 1; }
    else if ((s[0] >> 5) == 0x06) { cp = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); n = 2; }
    else if ((s[0] >> 4) == 0x0E) { cp = ((uint32_t)(s[0] & 0x0F) << 12) |
                                              ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F); n = 3; }
    else { cp = '?'; n = 1; }
    *pp += n;
    return cp;
}

static const ota_glyph_t *find_glyph(const ota_font_t *f, uint32_t cp)
{
    for (int i = 0; i < f->count; i++)
        if (f->glyphs[i].cp == cp) return &f->glyphs[i];
    return NULL;
}

static int text_width(const ota_font_t *f, const char *text)
{
    int w = 0;
    const char *p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        const ota_glyph_t *g = find_glyph(f, cp);
        w += g ? g->w : (f->line_h / 2);
    }
    return w;
}

static void draw_glyph(uint8_t *fb, int x, int y, const ota_glyph_t *g, uint8_t code)
{
    for (int row = 0; row < g->h; row++) {
        const uint8_t *bits = g->bits + ((size_t)row * g->w) / 8;
        int bit_off = (int)(((size_t)row * g->w) % 8);
        for (int col = 0; col < g->w; col++) {
            int idx = bit_off + col;
            if (bits[idx >> 3] & (1 << (7 - (idx & 7))))
                put_px(fb, x + col, y + row, code);
        }
    }
}

static int draw_text(uint8_t *fb, int x, int y, const ota_font_t *f,
                     const char *text, uint8_t code)
{
    int cx = x;
    const char *p = text;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        const ota_glyph_t *g = find_glyph(f, cp);
        if (!g) { cx += f->line_h / 2; continue; }
        draw_glyph(fb, cx, y, g, code);
        cx += g->w;
    }
    return cx;
}

static void draw_text_centered(uint8_t *fb, int y, const ota_font_t *f,
                               const char *text, uint8_t code)
{
    int w = text_width(f, text);
    int x = (EPD_W - w) / 2;
    if (x < 0) x = 0;
    draw_text(fb, x, y, f, text, code);
}

/* ── 进度页 ───────────────────────────────────────────── */

esp_err_t ota_progress_show(ota_progress_phase_t phase, int pct,
                            uint32_t received, uint32_t total)
{
    uint8_t *fb = fb_get();
    if (!fb) return ESP_ERR_INVALID_STATE;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    if (!fb_lock(0)) return ESP_ERR_TIMEOUT;

    memset(fb, 0x11, EPD_FRAME_BYTES);   /* 全白 */

    /* 顶栏 */
    fill_rect(fb, 0, 0, EPD_W - 1, 56, EPD_BLACK);
    draw_text(fb, 24, 4, &OTA_FONT_TITLE, "固件升级", EPD_WHITE);

    const char *label = "正在接收固件";
    const char *hint = "请勿断电，完成后自动重启";
    char big[16];
    char detail[128];

    switch (phase) {
    case OTA_PROGRESS_RECV:
        label = "正在接收固件";
        hint = "请勿断电，完成后自动重启";
        snprintf(big, sizeof(big), "%d%%", pct);
        snprintf(detail, sizeof(detail), "已接收 %u / %u 字节",
                 (unsigned)received, (unsigned)total);
        break;
    case OTA_PROGRESS_VERIFY:
        label = "正在校验固件";
        hint = "请稍候，请勿断电";
        snprintf(big, sizeof(big), "100%%");
        snprintf(detail, sizeof(detail), "写入完成，校验固件完整性");
        break;
    case OTA_PROGRESS_DONE:
        label = "升级完成，正在重启";
        hint = "请稍候";
        snprintf(big, sizeof(big), "100%%");
        snprintf(detail, sizeof(detail), "升级成功，设备即将重启");
        break;
    default:
        label = "升级失败";
        hint = "请重试 OTA 上传";
        snprintf(big, sizeof(big), "!");
        snprintf(detail, sizeof(detail), "固件写入或校验失败，请重新上传");
        break;
    }

    /* 阶段文字 */
    draw_text(fb, 40, 76, &OTA_FONT_LABEL, label, EPD_BLACK);

    /* 超大百分比 */
    draw_text_centered(fb, 116, &OTA_FONT_BIG, big, EPD_BLACK);

    /* 进度条 */
    fill_rect(fb, BAR_X, BAR_Y, BAR_X + BAR_W - 1, BAR_Y + BAR_H - 1, EPD_BLACK);
    fill_rect(fb, BAR_X + 4, BAR_Y + 4, BAR_X + BAR_W - 5, BAR_Y + BAR_H - 5, EPD_WHITE);
    int inner_w = BAR_W - 8;
    int fill = inner_w * pct / 100;
    if (fill > 0)
        fill_rect(fb, BAR_X + 4, BAR_Y + 4, BAR_X + 4 + fill - 1,
                  BAR_Y + BAR_H - 5, EPD_BLACK);

    /* 字节明细 / 提示 */
    draw_text(fb, 60, 322, &OTA_FONT_SMALL, detail, EPD_BLACK);
    draw_text_centered(fb, 390, &OTA_FONT_LABEL, hint, EPD_BLACK);

    fb_unlock();

    ESP_LOGI(TAG, "progress page: phase=%d pct=%d (%u/%u)", (int)phase, pct,
             (unsigned)received, (unsigned)total);

    /* 全屏刷新（阻塞 ~29s） */
    bool ok = fb_refresh_sync(90000);
    return ok ? ESP_OK : ESP_FAIL;
}

/*
 * ssh_commands.c — SSH exec 命令实现
 */
#include "ssh_commands.h"
#include "frame_buffer.h"
#include "epd_jd7601.h"
#include "board_config.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>

static const char *TAG = "ssh_cmd";

/* ── 命令匹配辅助 ───────────────────────────────────────── */

static bool eq(const char *cmd, size_t len, const char *lit)
{
    size_t n = strlen(lit);
    return len == n && memcmp(cmd, lit, n) == 0;
}

static bool starts(const char *cmd, size_t len, const char *lit)
{
    size_t n = strlen(lit);
    return len >= n && memcmp(cmd, lit, n) == 0;
}

bool ssh_cmd_is_supported(const char *cmd, size_t len)
{
    return eq(cmd, len, "epd-push") ||
           eq(cmd, len, "epd-push-raw") ||
           eq(cmd, len, "epd-status") ||
           eq(cmd, len, "epd-clear") ||
           starts(cmd, len, "epd-clear ") ||
           eq(cmd, len, "epd-help") ||
           eq(cmd, len, "help") ||
           eq(cmd, len, "display") ||
           eq(cmd, len, "push");
}

/* ── 命令实现 ───────────────────────────────────────────── */

static int cmd_push(ssh_read_fn read_fn, ssh_write_fn write_fn, void *ctx,
                    bool do_refresh)
{
    uint8_t *fb = fb_get();
    if (!fb) {
        write_fn(ctx, "ERROR: frame buffer not initialized (PSRAM?)\n");
        return 1;
    }

    /* 等待前一次刷新完成 */
    int wait = 0;
    while (fb_is_busy() && wait++ < 3000) vTaskDelay(pdMS_TO_TICKS(10));
    if (fb_is_busy()) {
        write_fn(ctx, "ERROR: display busy\n");
        return 2;
    }

    if (!fb_lock(5000)) {
        write_fn(ctx, "ERROR: could not lock frame buffer\n");
        return 3;
    }

    /* 流式接收 172800 字节，读到 PSRAM 帧缓冲 */
    size_t off = 0;
    int last_report = 0;
    while (off < EPD_FRAME_BYTES) {
        int n = read_fn(ctx, fb + off, EPD_FRAME_BYTES - off);
        if (n <= 0) {
            ESP_LOGE(TAG, "stdin 提前结束: off=%u", (unsigned)off);
            break;
        }
        off += (size_t)n;
        int pct = (int)(off * 100 / EPD_FRAME_BYTES);
        if (pct >= last_report + 25) {
            last_report = pct;
            ESP_LOGI(TAG, "SSH 收帧 %d%%", pct);
        }
    }

    if (off != EPD_FRAME_BYTES) {
        fb_unlock();
        char msg[96];
        snprintf(msg, sizeof(msg), "ERROR: incomplete frame: got %u, expected %d\n",
                 (unsigned)off, EPD_FRAME_BYTES);
        write_fn(ctx, msg);
        return 4;
    }

    /* 校验色码合法性（可选，发现非法像素直接拒绝，避免花屏） */
    size_t bad = 0;
    for (size_t i = 0; i < EPD_FRAME_BYTES; i++) {
        uint8_t hi = fb[i] >> 4, lo = fb[i] & 0x0F;
        if (!EPD_COLOR_IS_VALID(hi) || !EPD_COLOR_IS_VALID(lo)) bad++;
    }
    if (bad > EPD_FRAME_BYTES / 100) {
        fb_unlock();
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "ERROR: invalid color codes in %u bytes (check your image converter)\n",
                 (unsigned)bad);
        write_fn(ctx, msg);
        return 5;
    }

    bool ok;
    if (do_refresh) {
        write_fn(ctx, "OK: frame received, refreshing display (takes 20-40s)...\n");
        fb_unlock();
        ok = fb_refresh_sync(90000);
    } else {
        /* 只写显存：把 s_fb 内容再发一遍给屏（不触发 DRF 刷新） */
        ok = (epd_begin_write() == ESP_OK) &&
             (epd_write_chunk(fb, EPD_FRAME_BYTES) == ESP_OK);
        fb_unlock();
    }

    if (ok) {
        write_fn(ctx, "OK: done\n");
        return 0;
    }
    write_fn(ctx, "ERROR: EPD write/refresh failed\n");
    return 6;
}

static int cmd_status(ssh_write_fn write_fn, void *ctx)
{
    uint32_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    char buf[512];
    snprintf(buf, sizeof(buf),
             "device: 3.7blueink (ESP32-S3)\n"
             "display: %dx%d, 4bpp, %d bytes/frame\n"
             "colors: black=0 white=1 yellow=2 red=3 blue=5 green=6\n"
             "psram_free: %u bytes\n"
             "frame_buffer: %s\n"
             "uptime_s: %u\n"
             "fw: epd-ssh-push v1.0\n",
             EPD_W, EPD_H, EPD_FRAME_BYTES,
             (unsigned)free_psram,
             fb_get() ? "ok" : "MISSING",
             (unsigned)(xTaskGetTickCount() * portTICK_PERIOD_MS / 1000));
    write_fn(ctx, buf);
    return 0;
}

static int cmd_clear(const char *cmd, size_t len,
                     ssh_write_fn write_fn, void *ctx)
{
    uint8_t color = EPD_WHITE;
    if (len > strlen("epd-clear ")) {
        const char *name = cmd + strlen("epd-clear ");
        size_t nlen = len - strlen("epd-clear ");
        if (nlen == 5 && memcmp(name, "black", 5) == 0) color = EPD_BLACK;
        else if (nlen == 6 && memcmp(name, "yellow", 6) == 0) color = EPD_YELLOW;
        else if (nlen == 3 && memcmp(name, "red", 3) == 0) color = EPD_RED;
        else if (nlen == 4 && memcmp(name, "blue", 4) == 0) color = EPD_BLUE;
        else if (nlen == 5 && memcmp(name, "green", 5) == 0) color = EPD_GREEN;
        else if (nlen == 5 && memcmp(name, "white", 5) == 0) color = EPD_WHITE;
        else {
            write_fn(ctx, "ERROR: unknown color\n");
            return 1;
        }
    }
    write_fn(ctx, "Clearing display (20-40s)...\n");
    bool ok = fb_fill_and_refresh(color, 90000);
    write_fn(ctx, ok ? "OK: cleared\n" : "ERROR: clear failed\n");
    return ok ? 0 : 1;
}

static int cmd_help(ssh_write_fn write_fn, void *ctx)
{
    write_fn(ctx,
        "Blu-Eink SSH commands:\n"
        "  epd-push             receive 172800-byte 4bpp frame from stdin and refresh\n"
        "  epd-push-raw         receive frame, write to SRAM only (no refresh)\n"
        "  epd-status           show device status\n"
        "  epd-clear [color]    clear screen (white/black/red/yellow/blue/green)\n"
        "  epd-help             this help\n"
        "\n"
        "Example: ssh epd@DEVICE epd-push < frame.bin\n");
    return 0;
}

int ssh_cmd_exec(const char *cmd, size_t cmd_len,
                 ssh_read_fn read_fn, ssh_write_fn write_fn, void *ctx)
{
    ESP_LOGI(TAG, "exec command: '%.*s'", (int)cmd_len, cmd);

    if (eq(cmd, cmd_len, "epd-push") || eq(cmd, cmd_len, "display") ||
        eq(cmd, cmd_len, "push")) {
        return cmd_push(read_fn, write_fn, ctx, true);
    }
    if (eq(cmd, cmd_len, "epd-push-raw")) {
        return cmd_push(read_fn, write_fn, ctx, false);
    }
    if (eq(cmd, cmd_len, "epd-status")) {
        return cmd_status(write_fn, ctx);
    }
    if (eq(cmd, cmd_len, "epd-clear") || starts(cmd, cmd_len, "epd-clear ")) {
        return cmd_clear(cmd, cmd_len, write_fn, ctx);
    }
    if (eq(cmd, cmd_len, "epd-help") || eq(cmd, cmd_len, "help")) {
        return cmd_help(write_fn, ctx);
    }

    char msg[128];
    snprintf(msg, sizeof(msg), "Unknown command: %.*s\nTry 'epd-help'.\n",
             (int)cmd_len, cmd);
    write_fn(ctx, msg);
    return 127;
}

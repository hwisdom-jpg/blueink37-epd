/*
 * main.c — Blu-Eink 3.7" 六色墨水屏 · SSH 推图固件
 *
 * 启动流程：
 *   1. NVS 初始化（WiFi 账号）
 *   2. EPD 初始化（JD7601，GPIO 13/12/11/10/9/8）
 *   3. PSRAM 帧缓冲初始化
 *   4. WiFi STA/AP + HTTP 服务（兼容原有网页推图）
 *   5. SSH 服务端（端口 22，用户名/密码 epd/epd）
 *
 * 推送方式（任选其一）：
 *   ssh epd@DEVICE epd-push < frame.bin
 *   python3 host/epd_ssh_push.py push --host DEVICE --image photo.jpg
 *   HTTP POST /api/push（原有网页）
 */

/* SSH 服务端默认关闭：改用 WiFi/HTTP 推图 (/api/push + 网页)。
 * 若要恢复 SSH：改回 1 重新编译（依赖 wolfssh/wolfssl 仍在 idf_component.yml）。 */
#ifndef ENABLE_SSH
#define ENABLE_SSH 0
#endif

#include "board_config.h"
#include "epd_jd7601.h"
#include "frame_buffer.h"
#include "net_server.h"
#if ENABLE_SSH
#include "ssh_server.h"
#endif

#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include <driver/spi_master.h>
#include <string.h>
#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <fcntl.h>
#include <esp_pm.h>

static const char *TAG = "main";

/* 开机是否刷六色条自检。0 = 跳过：e-ink 断电保持上一帧（天气看板），
 * 重启后不会把看板盖掉。首次调试点屏时改回 1。 */
#ifndef EPD_BOOT_SELFTEST
#define EPD_BOOT_SELFTEST 0
#endif



#define FW_VERSION "epd-ssh-push v1.0"

/* SSH 默认凭据 —— 生产环境请改这里！ */
#ifndef EPD_SSH_USER
#define EPD_SSH_USER "epd"
#endif
#ifndef EPD_SSH_PASSWORD
#define EPD_SSH_PASSWORD "epd"
#endif
#ifndef EPD_SSH_PORT
#define EPD_SSH_PORT 22
#endif

#if EPD_BOOT_SELFTEST
static void draw_color_bars(void)
{
    uint8_t *fb = fb_get();
    if (!fb) return;

    static const uint8_t bars[6] = {
        EPD_BLACK, EPD_WHITE, EPD_YELLOW, EPD_RED, EPD_BLUE, EPD_GREEN
    };
    const int bar_px = EPD_W / 6;
    const int bar_bytes = bar_px / 2;

    for (int y = 0; y < EPD_H; y++) {
        uint8_t *row = fb + (size_t)y * EPD_ROW_BYTES;
        for (int b = 0; b < 6; b++) {
            uint8_t packed = (uint8_t)((bars[b] << 4) | bars[b]);
            memset(row + (size_t)b * bar_bytes, packed, bar_bytes);
        }
    }

    ESP_LOGI(TAG, "开机自检：刷六色条（20-40 秒）");
    if (!fb_refresh_sync(90000)) {
        ESP_LOGE(TAG, "自检刷新失败 —— 检查接线/BUSY 极性/供电");
    }
}
#endif

void app_main(void)
{
    ESP_LOGI(TAG, "=== %s ===", FW_VERSION);

    /* 1. NVS */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* 2. 帧缓冲（必须在开机自检 / 显示之前初始化） */
    if (!fb_init()) {
        ESP_LOGE(TAG, "帧缓冲初始化失败，SSH/HTTP 推图不可用");
        return;
    }

    /* 3. 屏幕 */
    epd_config_t epd_cfg = {
        .pin_sck = EPD_PIN_SCK,
        .pin_mosi = EPD_PIN_MOSI,
        .pin_cs = EPD_PIN_CS,
        .pin_dc = EPD_PIN_DC,
        .pin_rst = EPD_PIN_RST,
        .pin_busy = EPD_PIN_BUSY,
        .spi_host = SPI2_HOST,
        .spi_clock_hz = EPD_SPI_CLOCK_HZ,
        .busy_active_high = EPD_BUSY_ACTIVE_HIGH,
    };
    if (epd_init(&epd_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "EPD 初始化失败（网络仍会启动）");
    }
#if EPD_BOOT_SELFTEST
    else {
        draw_color_bars();
    }
#endif

    /* 4. WiFi + HTTP（复用现有实现） */
    err = net_start(WIFI_SSID, WIFI_PASS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "网络启动失败: %s", esp_err_to_name(err));
    }

#if ENABLE_SSH
    /* 5. SSH 服务端（默认关闭） */
    ssh_server_config_t ssh_cfg = {
        .port = EPD_SSH_PORT,
        .user = EPD_SSH_USER,
        .password = EPD_SSH_PASSWORD,
    };
    if (!ssh_server_start(&ssh_cfg)) {
        ESP_LOGE(TAG, "SSH 服务端启动失败");
    }
#endif

    ESP_LOGI(TAG, "启动完成。HTTP 推图: http://<device-ip>/ 或 POST /api/push");

#if CONFIG_PM_ENABLE
    /* 自动 light sleep：空闲时 CPU 睡，WiFi 保持关联；
     * 收到 WiFi 请求（HTTP）时由 WiFi MAC 唤醒，处理完自动再睡。 */
    esp_pm_config_t pm_config = {
        .max_freq_mhz = 160,
        .min_freq_mhz = 80,
        .light_sleep_enable = true,
    };
    esp_err_t pm_err = esp_pm_configure(&pm_config);
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure 失败: %s", esp_err_to_name(pm_err));
    } else {
        ESP_LOGI(TAG, "自动 light sleep 已启用（WiFi 唤醒）");
    }
#endif
}

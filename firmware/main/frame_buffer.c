/*
 * frame_buffer.c — PSRAM 帧缓冲管理
 */
#include "frame_buffer.h"
#include "epd_jd7601.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <string.h>

static const char *TAG = "fb";

static uint8_t *s_fb = NULL;
static SemaphoreHandle_t s_lock = NULL;
static volatile bool s_busy = false;

bool fb_init(void)
{
    if (s_fb && s_lock) return true;

    s_fb = (uint8_t *)heap_caps_malloc(EPD_FRAME_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_fb) {
        ESP_LOGE(TAG, "PSRAM 分配 %d 字节失败。请确认 PSRAM 已启用（Quad/40MHz）",
                 EPD_FRAME_BYTES);
        return false;
    }
    memset(s_fb, 0x11, EPD_FRAME_BYTES);   /* 全白 */

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        heap_caps_free(s_fb);
        s_fb = NULL;
        return false;
    }
    ESP_LOGI(TAG, "PSRAM 帧缓冲就绪: %d 字节 @ %p", EPD_FRAME_BYTES, s_fb);
    return true;
}

uint8_t *fb_get(void) { return s_fb; }

bool fb_lock(uint32_t timeout_ms)
{
    TickType_t ticks = timeout_ms == 0 ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_lock, ticks) == pdTRUE;
}

void fb_unlock(void) { xSemaphoreGive(s_lock); }

bool fb_is_busy(void) { return s_busy; }

static bool refresh_locked(uint32_t timeout_ms)
{
    if (!s_fb) return false;
    s_busy = true;
    /* 注意：epd_display 返回 esp_err_t（ESP_OK==0），不能直接当 bool 用 */
    bool ok = (epd_display(s_fb, EPD_FRAME_BYTES, timeout_ms) == ESP_OK);
    s_busy = false;
    if (!ok) ESP_LOGE(TAG, "EPD 刷新失败");
    return ok;
}

/* 后台刷新任务（HTTP 用，避免阻塞请求线程） */
static void refresh_task(void *arg)
{
    uint32_t timeout = (uint32_t)(uintptr_t)arg;
    if (fb_lock(1000)) {
        refresh_locked(timeout);
        fb_unlock();
    } else {
        ESP_LOGW(TAG, "刷新任务拿锁超时，丢弃本次刷新");
    }
    vTaskDelete(NULL);
}

bool fb_refresh_async(void)
{
    if (!s_fb || s_busy) return false;
    s_busy = true;
    BaseType_t r = xTaskCreate(refresh_task, "fb_refresh", 4096,
                               (void *)(uintptr_t)90000, 5, NULL);
    if (r != pdPASS) {
        s_busy = false;
        return false;
    }
    return true;
}

bool fb_refresh_sync(uint32_t timeout_ms)
{
    if (!s_fb) return false;
    if (!fb_lock(0)) return false;
    bool ok = refresh_locked(timeout_ms);
    fb_unlock();
    return ok;
}

bool fb_fill_and_refresh(uint8_t color_code, uint32_t timeout_ms)
{
    if (!s_fb) return false;
    if (!fb_lock(0)) return false;
    uint8_t packed = (uint8_t)((color_code << 4) | color_code);
    memset(s_fb, packed, EPD_FRAME_BYTES);
    bool ok = refresh_locked(timeout_ms);
    fb_unlock();
    return ok;
}

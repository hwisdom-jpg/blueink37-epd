/*
 * ota_server.c — WiFi HTTP 固件升级 (OTA)
 *
 * 流程：
 *   1. 浏览器/主机上传 .bin 固件到 POST /api/ota
 *   2. 流式写入 inactive OTA 分区（esp_ota_begin/write/end）
 *   3. esp_ota_end 校验镜像 → esp_ota_set_boot_partition 切换启动槽 → 重启
 *   4. 重启后 bootloader 启动新槽；若新固件正常即完成升级
 *
 * 分区表必须是双 OTA（otadata + ota_0 + ota_1），见 partitions.csv。
 */
#include "ota_server.h"
#include "frame_buffer.h"
#include "ota_progress.h"
#include "epd_jd7601.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ota";

static volatile bool s_ota_busy = false;

bool ota_in_progress(void) { return s_ota_busy; }

/* ── 上传页面 ───────────────────────────────────────────── */

static const char OTA_PAGE[] =
    "<!doctype html><html lang='zh'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Blu-Eink 固件升级</title>"
    "<style>body{font-family:system-ui;margin:24px;max-width:640px}"
    "button{padding:10px 18px;font-size:16px}"
    "pre{background:#f3f3f3;padding:12px;white-space:pre-wrap}</style></head>"
    "<body><h2>Blu-Eink · WiFi 固件升级</h2>"
    "<p>当前运行槽：<b id='run'>...</b></p>"
    "<p>选择编译好的 .bin 固件，上传后设备会校验并切换到另一个 OTA 槽重启。</p>"
    "<input type='file' id='f' accept='.bin'>"
    "<button onclick='up()'>上传并升级</button>"
    "<pre id='log'></pre>"
    "<script>"
    "fetch('/api/ota/info').then(r=>r.json()).then(j=>{"
    "document.getElementById('run').textContent=j.running_partition+' ('+j.project+' '+j.app_version+') → next: '+j.next_update;});"
    "async function up(){"
    "var file=document.getElementById('f').files[0];"
    "var log=document.getElementById('log');"
    "if(!file){log.textContent='请选择 .bin 固件文件';return;}"
    "log.textContent='上传中 '+file.name+' ('+file.size+' 字节) ...';"
    "try{"
    "var r=await fetch('/api/ota',{method:'POST',headers:{'Content-Type':'application/octet-stream'},body:file});"
    "var t=await r.text(); log.textContent+='\\n'+t;"
    "if(r.ok){log.textContent+='\\n升级成功，设备重启中（约 30-60 秒后重新连上 WiFi）...';}"
    "}catch(e){log.textContent+='\\n上传失败: '+e;}"
    "}"
    "</script></body></html>";

static esp_err_t ota_page_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, OTA_PAGE, HTTPD_RESP_USE_STRLEN);
}

/* ── 信息 ───────────────────────────────────────────────── */

static esp_err_t ota_info_get(httpd_req_t *req)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    const esp_app_desc_t *desc = esp_app_get_description();

    char buf[600];
    int n = snprintf(buf, sizeof(buf),
        "{\"running_partition\":\"%s\",\"next_update\":\"%s\","
        "\"partition_size\":%u,\"project\":\"%s\",\"app_version\":\"%s\","
        "\"compiled\":\"%s %s\",\"ota_in_progress\":%s}",
        run ? run->label : "?", next ? next->label : "?",
        next ? (unsigned)next->size : 0u,
        desc ? desc->project_name : "?", desc ? desc->version : "?",
        desc ? desc->date : "?", desc ? desc->time : "?",
        s_ota_busy ? "true" : "false");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

/* ── 上传并写入 ─────────────────────────────────────────── */

static esp_err_t ota_send_err(httpd_req_t *req, const char *status,
                              const char *msg_json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, msg_json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t ota_upload_post(httpd_req_t *req)
{
    ESP_LOGI(TAG, "OTA upload: content_len=%d", (int)req->content_len);

    if (req->content_len <= 0) {
        return ota_send_err(req, "400 Bad Request",
                            "{\"success\":false,\"error\":\"missing Content-Length\"}");
    }
    if (s_ota_busy) {
        return ota_send_err(req, "503 Service Unavailable",
                            "{\"success\":false,\"error\":\"ota already in progress\"}");
    }
    if (fb_is_busy()) {
        return ota_send_err(req, "503 Service Unavailable",
                            "{\"success\":false,\"error\":\"display busy, retry later\"}");
    }

    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (!update) {
        return ota_send_err(req, "500 Internal Server Error",
                            "{\"success\":false,\"error\":\"no OTA partition (partition table?)\"}");
    }
    if ((size_t)req->content_len > update->size) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "{\"success\":false,\"error\":\"image too large\",\"size\":%d,\"partition\":%u}",
                 (int)req->content_len, (unsigned)update->size);
        return ota_send_err(req, "400 Bad Request", msg);
    }

    s_ota_busy = true;

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(update, OTA_SIZE_UNKNOWN, &handle);
    if (err != ESP_OK) {
        s_ota_busy = false;
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return ota_send_err(req, "500 Internal Server Error",
                            "{\"success\":false,\"error\":\"esp_ota_begin failed\"}");
    }

    /* 进 fast mono：黑白快刷 LUT，一帧 ~0.5s（六色要 29s） */
    esp_err_t mono_err = epd_fast_mono_enter();
    ESP_LOGI(TAG, "OTA fast mono: %s", esp_err_to_name(mono_err));

    /* 黑白进度页：0% —— 开始接收 */
    ota_progress_show(OTA_PROGRESS_RECV, 0, 0, (uint32_t)req->content_len);

    char *buf = (char *)malloc(4096);
    if (!buf) {
        esp_ota_abort(handle);
        s_ota_busy = false;
        ota_progress_show(OTA_PROGRESS_FAIL, 0, 0, 0);
        return ota_send_err(req, "500 Internal Server Error",
                            "{\"success\":false,\"error\":\"out of memory\"}");
    }

    size_t remaining = (size_t)req->content_len;
    size_t total = 0;
    int last_pct = 0;
    int shown_pct = 0;

    while (remaining > 0) {
        size_t want = remaining < 4096 ? remaining : 4096;
        int r = httpd_req_recv(req, buf, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            ESP_LOGE(TAG, "OTA recv failed at %u/%u (r=%d)",
                     (unsigned)total, (unsigned)req->content_len, r);
            err = ESP_FAIL;
            break;
        }
        err = esp_ota_write(handle, buf, (size_t)r);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            break;
        }
        total += (size_t)r;
        remaining -= (size_t)r;

        int pct = (int)(total * 100 / (size_t)req->content_len);
        if (pct >= last_pct + 20) {
            last_pct = pct;
            ESP_LOGI(TAG, "OTA %d%% (%u bytes)", pct, (unsigned)total);
        }
        /* 黑白进度页：fast mono 每帧 ~0.5s，每 5% 刷一次 */
        if (pct >= shown_pct + 5) {
            shown_pct = pct;
            ota_progress_show(OTA_PROGRESS_RECV, pct, (uint32_t)total,
                              (uint32_t)req->content_len);
        }
    }

    free(buf);

    if (err == ESP_OK) {
        /* 黑白进度页：写入完成，正在校验 */
        ota_progress_show(OTA_PROGRESS_VERIFY, 100, (uint32_t)total,
                          (uint32_t)req->content_len);
        err = esp_ota_end(handle);   /* 校验镜像 */
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        }
    } else {
        esp_ota_abort(handle);
    }

    if (err != ESP_OK) {
        s_ota_busy = false;
        ota_progress_show(OTA_PROGRESS_FAIL, 0, (uint32_t)total,
                          (uint32_t)req->content_len);
        epd_restore_six_color();
        return ota_send_err(req, "500 Internal Server Error",
                            "{\"success\":false,\"error\":\"OTA write/verify failed\"}");
    }

    err = esp_ota_set_boot_partition(update);
    if (err != ESP_OK) {
        s_ota_busy = false;
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        ota_progress_show(OTA_PROGRESS_FAIL, 0, (uint32_t)total,
                          (uint32_t)req->content_len);
        epd_restore_six_color();
        return ota_send_err(req, "500 Internal Server Error",
                            "{\"success\":false,\"error\":\"set boot partition failed\"}");
    }

    /* 黑白进度页：升级完成，正在重启 */
    ota_progress_show(OTA_PROGRESS_DONE, 100, (uint32_t)total,
                      (uint32_t)req->content_len);

    ESP_LOGI(TAG, "OTA success: %u bytes written to %s, boot partition set, rebooting",
             (unsigned)total, update->label);

    char msg[160];
    snprintf(msg, sizeof(msg),
             "{\"success\":true,\"bytes\":%u,\"partition\":\"%s\","
             "\"message\":\"verified, boot partition set, rebooting\"}",
             (unsigned)total, update->label);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);

    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
    return ESP_OK;
}

/* ── 注册 ───────────────────────────────────────────────── */

esp_err_t ota_http_register(httpd_handle_t server)
{
    static const httpd_uri_t uris[] = {
        { .uri = "/ota",          .method = HTTP_GET,  .handler = ota_page_get  },
        { .uri = "/api/ota",      .method = HTTP_POST, .handler = ota_upload_post },
        { .uri = "/api/ota/info", .method = HTTP_GET,  .handler = ota_info_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", uris[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(TAG, "OTA routes registered (/ota, /api/ota, /api/ota/info)");
    return ESP_OK;
}

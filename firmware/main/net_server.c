/*
 * net_server.c — WiFi 配网 + HTTP 推图服务
 *
 * 两种运行模式：
 *   STA 模式：连家里路由器，浏览器访问设备 IP 推图
 *   AP  模式：连不上路由器时自己开热点 EPD-Setup-XXXX，
 *             浏览器打开 192.168.4.1 配网并推图
 *
 * 配网流程（不需要重新编译固件换 WiFi）：
 *   1. 开机读 NVS 里的 WiFi 账号
 *   2. 有账号 -> 尝试 STA 连接，超时 15 秒
 *   3. 失败或没账号 -> 起 AP 热点，页面出现配网表单
 *   4. 用户在网页填 WiFi -> POST /api/wifi 存 NVS -> 重启生效
 *
 * 帧缓冲 172800 字节放 PSRAM（ESP32-S3FH4R2 有 2MB Quad PSRAM）。
 * 内部 SRAM 只有 512KB，开完 WiFi 协议栈后装不下整帧，必须走 PSRAM。
 */
#include "net_server.h"
#include "epd_jd7601.h"
#include "frame_buffer.h"
#include "ota_server.h"
#include "esp_ota_ops.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "mdns.h"

static const char *TAG = "net";

#define NVS_NS        "epd_cfg"
#define KEY_SSID      "ssid"
#define KEY_PASS      "pass"
#define AP_SSID_PREFIX "EPD-Setup-"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAILED_BIT    BIT1
#define STA_TIMEOUT_MS     30000

/* 帧缓冲与锁改由 frame_buffer.c 统一管理（HTTP 与 SSH 共用） */
static EventGroupHandle_t s_wifi_evt = NULL;
static bool s_ap_mode = false;
static volatile bool s_ever_connected = false;
static volatile int s_connect_attempts = 0;

/* 外部提供：页面本体（CMake 的 EMBED_FILES 转成符号） */
extern const uint8_t index_html_start[] __asm__("_binary_index_html_start");
extern const uint8_t index_html_end[]   __asm__("_binary_index_html_end");

/* ── 刷新任务 ───────────────────────────────────────────── */

typedef struct {
    bool do_refresh;
} refresh_req_t;

static void refresh_task(void *arg)
{
    refresh_req_t *req = (refresh_req_t *)arg;
    bool do_refresh = req->do_refresh;
    free(req);

    if (!fb_lock(1000)) {
        ESP_LOGW(TAG, "刷新已被占用，丢弃本次");
        vTaskDelete(NULL);
        return;
    }

    uint8_t *s_fb = fb_get();
    esp_err_t err;
    if (do_refresh) {
        err = epd_display(s_fb, EPD_FRAME_BYTES, 90000);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "刷新失败: %s", esp_err_to_name(err));
        }
    } else {
        err = epd_begin_write();
        if (err == ESP_OK) err = epd_write_chunk(s_fb, EPD_FRAME_BYTES);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "写显存失败: %s", esp_err_to_name(err));
        }
    }

    fb_unlock();
    vTaskDelete(NULL);
}

/* ── CORS ───────────────────────────────────────────────── */
/* 页面可能从本地 file:// 打开跨域推图，必须给这些头。
   Chrome 的 Private Network Access 也要单独应答，否则直接拦。 */
static void add_cors(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
}

static esp_err_t options_handler(httpd_req_t *req)
{
    add_cors(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/* ── 推图 ───────────────────────────────────────────────── */

static esp_err_t push_handler(httpd_req_t *req)
{
    add_cors(req);

    if (ota_in_progress()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req,
            "{\"success\":false,\"error\":\"ota in progress\"}",
            HTTPD_RESP_USE_STRLEN);
    }

    uint8_t *s_fb = fb_get();

    bool do_refresh = true;
    if (strstr(req->uri, "refresh=false") != NULL) {
        do_refresh = false;
    } else {
        char hdr[16];
        if (httpd_req_get_hdr_value_str(req, "X-Refresh", hdr, sizeof(hdr)) == ESP_OK) {
            if (strcmp(hdr, "false") == 0) do_refresh = false;
        }
    }

    /* 长度必须正好一帧，多一个字节少一个字节都不收 */
    if (req->content_len != EPD_FRAME_BYTES) {
        char msg[128];
        int n = snprintf(msg, sizeof(msg),
                         "{\"success\":false,\"error\":\"length\","
                         "\"expected\":%d,\"got\":%d}",
                         EPD_FRAME_BYTES, (int)req->content_len);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, msg, n);
    }

    if (!s_fb) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, "{\"success\":false,\"error\":\"no framebuffer\"}",
                               HTTPD_RESP_USE_STRLEN);
    }

    /* 流式接收：边收边写进帧缓冲，不额外开第二份 172KB 临时内存 */
    size_t got = 0;
    while (got < EPD_FRAME_BYTES) {
        int r = httpd_req_recv(req, (char *)(s_fb + got), EPD_FRAME_BYTES - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            ESP_LOGE(TAG, "接收中断，已收 %u 字节", (unsigned)got);
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_send(req,
                "{\"success\":false,\"error\":\"recv aborted\"}", HTTPD_RESP_USE_STRLEN);
        }
        got += r;
    }

    ESP_LOGI(TAG, "收到整帧 %u 字节，refresh=%d", (unsigned)got, (int)do_refresh);

    refresh_req_t *rq = malloc(sizeof(refresh_req_t));
    if (!rq) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "{\"success\":false,\"error\":\"oom\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    rq->do_refresh = do_refresh;

    if (xTaskCreate(refresh_task, "epd_refresh", 4096, rq, 5, NULL) != pdPASS) {
        free(rq);
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "{\"success\":false,\"error\":\"task\"}",
                               HTTPD_RESP_USE_STRLEN);
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req,
        do_refresh
          ? "{\"success\":true,\"status\":\"ok\",\"message\":\"已接收，正在刷新\"}"
          : "{\"success\":true,\"status\":\"ok\",\"message\":\"已写入显存，未刷新\"}",
        HTTPD_RESP_USE_STRLEN);
}

/* ── 状态 ───────────────────────────────────────────────── */

static esp_err_t status_handler(httpd_req_t *req)
{
    add_cors(req);

    char ip[16] = "-";
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey(
        s_ap_mode ? "WIFI_AP_DEF" : "WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(netif, &info) == ESP_OK) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
        }
    }

    const esp_partition_t *ota_run = esp_ota_get_running_partition();
    char buf[520];
    int n = snprintf(buf, sizeof(buf),
        "{\"success\":true,\"mode\":\"%s\",\"ip\":\"%s\","
        "\"width\":%d,\"height\":%d,\"frame_bytes\":%d,\"bpp\":4,"
        "\"colors\":{\"black\":0,\"white\":1,\"yellow\":2,\"red\":3,"
        "\"blue\":5,\"green\":6},"
        "\"free_psram\":%u,\"uptime_s\":%u,\"ota_running\":\"%s\"}",
        s_ap_mode ? "ap" : "sta", ip,
        EPD_W, EPD_H, EPD_FRAME_BYTES,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        (unsigned)(xTaskGetTickCount() * portTICK_PERIOD_MS / 1000),
        ota_run ? ota_run->label : "?");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t index_handler(httpd_req_t *req)
{
    add_cors(req);
    size_t len = index_html_end - index_html_start;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, (const char *)index_html_start, len);
}

/* ── 配网：保存 WiFi 并重启 ─────────────────────────────── */

/* 极简 URL 解码，只处理 %XX 和 + 。
   够用即可 —— 这段只用于解析用户填的 SSID/密码。 */
static void url_decode(char *s)
{
    char *o = s;
    for (char *i = s; *i; i++) {
        if (*i == '+') {
            *o++ = ' ';
        } else if (*i == '%' && isxdigit((unsigned char)i[1]) &&
                   isxdigit((unsigned char)i[2])) {
            char hex[3] = { i[1], i[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            *o++ = *i;
        }
    }
    *o = '\0';
}

/* 从 "ssid=xxx&pass=yyy" 里取某个字段，返回是否找到 */
static bool form_field(const char *body, const char *key, char *out, size_t out_len)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *end = strchr(v, '&');
            size_t vlen = end ? (size_t)(end - v) : strlen(v);
            if (vlen >= out_len) vlen = out_len - 1;
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            url_decode(out);
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static esp_err_t save_wifi_creds(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, KEY_SSID, ssid);
    if (err == ESP_OK) err = nvs_set_str(h, KEY_PASS, pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static esp_err_t load_wifi_creds(char *ssid, size_t slen, char *pass, size_t plen)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return err;

    size_t need = slen;
    err = nvs_get_str(h, KEY_SSID, ssid, &need);
    if (err == ESP_OK) {
        need = plen;
        err = nvs_get_str(h, KEY_PASS, pass, &need);
    }
    nvs_close(h);
    return err;
}

static esp_err_t wifi_handler(httpd_req_t *req)
{
    add_cors(req);

    char body[256] = {0};
    int total = 0;
    while (total < (int)sizeof(body) - 1) {
        int r = httpd_req_recv(req, body + total, sizeof(body) - 1 - total);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) break;
        total += r;
    }
    body[total] = '\0';

    char ssid[33] = {0}, pass[65] = {0};
    if (!form_field(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req,
            "{\"success\":false,\"error\":\"缺少 ssid\"}", HTTPD_RESP_USE_STRLEN);
    }
    form_field(body, "pass", pass, sizeof(pass));

    ESP_LOGI(TAG, "保存 WiFi: ssid=%s", ssid);
    esp_err_t err = save_wifi_creds(ssid, pass);

    httpd_resp_set_type(req, "application/json");
    if (err != ESP_OK) {
        char msg[96];
        int n = snprintf(msg, sizeof(msg),
            "{\"success\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, msg, n);
    }

    httpd_resp_send(req,
        "{\"success\":true,\"message\":\"已保存，设备正在重启并连接\"}",
        HTTPD_RESP_USE_STRLEN);

    /* 留点时间让响应发出去，然后重启进 STA 模式 */
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

/* ── WiFi 事件 ──────────────────────────────────────────── */

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "WiFi 断开 reason=%d", d ? d->reason : -1);
        if (s_ever_connected) {
            /* 连上过之后掉线：自动重连 */
            esp_wifi_connect();
        } else if (++s_connect_attempts < 6) {
            /* 首次连接失败：自动重试（最多 5 次），不要一次失败就放弃 */
            ESP_LOGW(TAG, "连接失败 (第 %d 次)，重试...", s_connect_attempts);
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_wifi_evt, WIFI_FAILED_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_ever_connected = true;
        s_connect_attempts = 0;
        ESP_LOGI(TAG, "拿到 IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        xEventGroupSetBits(s_wifi_evt, WIFI_CONNECTED_BIT);
    }
}

/* 临时测试：Fast mono 黑白快刷（用原厂反推的 LUT 序列）。 */
static esp_err_t mono_test_handler(httpd_req_t *req)
{
    uint8_t *fb = fb_get();
    if (!fb) return httpd_resp_send_500(req);

    if (!fb_lock(0)) return httpd_resp_send_500(req);
    memset(fb, 0x11, EPD_FRAME_BYTES);            /* 白底 */
    for (int y = 150; y < 330; y++)               /* 黑块 */
        for (int x = 80; x < 640; x++) {
            uint8_t *pr = fb + (size_t)y * EPD_ROW_BYTES + (x >> 1);
            *pr = (x & 1) ? (uint8_t)(*pr & 0xF0) : (uint8_t)(*pr & 0x0F);
        }
    fb_unlock();

    uint32_t t0 = esp_log_timestamp();
    esp_err_t e = epd_fast_mono_enter();
    uint32_t t1 = esp_log_timestamp();
    bool ok = false;
    if (e == ESP_OK) ok = (epd_display(fb, EPD_FRAME_BYTES, 90000) == ESP_OK);
    uint32_t t2 = esp_log_timestamp();
    epd_restore_six_color();   /* 测试完恢复六色 LUT，别把设备留在 mono 模式 */

    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"enter_ms\":%u,\"display_ms\":%u,\"enter_err\":%d,\"ok\":%s}",
             (unsigned)(t1 - t0), (unsigned)(t2 - t1), (int)e, ok ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

/* ── 启动 ───────────────────────────────────────────────── */

static esp_err_t start_http(void)
{
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.stack_size = 8192;
    hcfg.lru_purge_enable = true;
    hcfg.max_uri_handlers = 12;
    hcfg.recv_wait_timeout = 30;   /* 172KB 在弱网下要传一阵 */
    hcfg.send_wait_timeout = 30;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &hcfg);
    if (err != ESP_OK) return err;

    static const httpd_uri_t uris[] = {
        { .uri = "/",           .method = HTTP_GET,     .handler = index_handler  },
        { .uri = "/api/status", .method = HTTP_GET,     .handler = status_handler },
        { .uri = "/api/push",   .method = HTTP_POST,    .handler = push_handler   },
        { .uri = "/api/mono_test", .method = HTTP_POST, .handler = mono_test_handler },
        { .uri = "/api/wifi",   .method = HTTP_POST,    .handler = wifi_handler   },
        { .uri = "/api/*",      .method = HTTP_OPTIONS, .handler = options_handler },
    };
    for (size_t i = 0; i < sizeof(uris)/sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
    ota_http_register(server);
    ESP_LOGI(TAG, "HTTP 服务已启动");
    return ESP_OK;
}

/* 尝试 STA 连接。成功返回 true。 */
static bool start_sta(const char *ssid, const char *pass)
{
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&wcfg) != ESP_OK) return false;

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL);

    wifi_config_t sta = { 0 };
    strncpy((char *)sta.sta.ssid, ssid, sizeof(sta.sta.ssid) - 1);
    strncpy((char *)sta.sta.password, pass, sizeof(sta.sta.password) - 1);
    sta.sta.threshold.authmode = strlen(pass) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    s_connect_attempts = 0;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    esp_wifi_start();
    /* WiFi modem sleep：配合 CONFIG_PM_ENABLE 的自动 light sleep，
     * 空闲时休眠、有 WiFi 包时由 WiFi MAC 唤醒（见 main.c esp_pm_configure） */
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    ESP_LOGI(TAG, "正在连接 WiFi: %s", ssid);
    EventBits_t bits = xEventGroupWaitBits(s_wifi_evt,
        WIFI_CONNECTED_BIT | WIFI_FAILED_BIT, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(STA_TIMEOUT_MS));

    if (bits & WIFI_CONNECTED_BIT) return true;

    ESP_LOGW(TAG, "连接失败，转入配网模式");
    esp_wifi_stop();
    esp_wifi_deinit();
    return false;
}

/* 起 AP 热点供配网 */
static esp_err_t start_ap(void)
{
    esp_netif_create_default_wifi_ap();

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);

    char ap_ssid[33];
    snprintf(ap_ssid, sizeof(ap_ssid), AP_SSID_PREFIX "%02X%02X", mac[4], mac[5]);

    wifi_config_t ap = { 0 };
    strncpy((char *)ap.ap.ssid, ap_ssid, sizeof(ap.ap.ssid) - 1);
    ap.ap.ssid_len = strlen(ap_ssid);
    ap.ap.channel = 1;
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_OPEN;   /* 配对热点不设密码，靠物理距离保护 */
    strcpy((char *)ap.ap.password, "");

    esp_wifi_set_mode(WIFI_MODE_AP);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) return err;

    err = esp_wifi_start();
    if (err != ESP_OK) return err;

    s_ap_mode = true;
    ESP_LOGW(TAG, "========================================");
    ESP_LOGW(TAG, "配网模式已开启");
    ESP_LOGW(TAG, "  1. 手机/电脑连接 WiFi: %s", ap_ssid);
    ESP_LOGW(TAG, "  2. 浏览器打开 http://192.168.4.1/");
    ESP_LOGW(TAG, "  3. 填家里 WiFi 的账号密码，保存后设备自动重启");
    ESP_LOGW(TAG, "========================================");
    return ESP_OK;
}

/* AP 配网模式下的自动重试：有凭据却落到 AP 模式时，
 * 若 2 分钟没有客户端连到 AP（没人在配网），就重启重试 STA 连接。 */
static void ap_retry_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(120000));
        wifi_sta_list_t list;
        memset(&list, 0, sizeof(list));
        if (esp_wifi_ap_get_sta_list(&list) == ESP_OK && list.num == 0) {
            ESP_LOGW(TAG, "AP 模式无人配网 2 分钟，重启重试 STA 连接");
            esp_restart();
        }
    }
}

esp_err_t net_start(const char *default_ssid, const char *default_pass)
{
    /* 帧缓冲由 frame_buffer.c 统一分配（HTTP 与 SSH 共用） */
    if (!fb_init()) return ESP_ERR_NO_MEM;
    s_wifi_evt = xEventGroupCreate();
    if (!s_wifi_evt) return ESP_ERR_NO_MEM;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* 优先用 NVS 里存过的账号，没有就用编译时的默认值 */
    char ssid[33] = {0}, pass[65] = {0};
    bool have_creds = (load_wifi_creds(ssid, sizeof(ssid), pass, sizeof(pass)) == ESP_OK
                       && ssid[0] != '\0');

    if (!have_creds && default_ssid && default_ssid[0] &&
        strcmp(default_ssid, "你的WiFi名字") != 0) {
        strncpy(ssid, default_ssid, sizeof(ssid) - 1);
        strncpy(pass, default_pass, sizeof(pass) - 1);
        have_creds = true;
    }

    bool sta_ok = false;
    if (have_creds) {
        sta_ok = start_sta(ssid, pass);
    } else {
        ESP_LOGW(TAG, "没有可用的 WiFi 账号，直接进配网模式");
    }

    esp_err_t err;
    if (sta_ok) {
        /* mDNS 让用户用 epd.local 访问，省得每次找 IP */
        if (mdns_init() == ESP_OK) {
            mdns_hostname_set("epd");
            mdns_instance_name_set("E-Paper Display");
            ESP_LOGI(TAG, "mDNS 已启动: http://epd.local/");
        }
        err = start_http();
    } else {
        /* STA 失败：清掉失败位，重新以 AP 模式起 WiFi */
        xEventGroupClearBits(s_wifi_evt, WIFI_FAILED_BIT | WIFI_CONNECTED_BIT);
        wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
        if (esp_wifi_init(&wcfg) != ESP_OK) return ESP_FAIL;
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
        err = start_ap();
        if (err == ESP_OK) err = start_http();
        if (err == ESP_OK && have_creds) {
            xTaskCreate(ap_retry_task, "ap_retry", 3072, NULL, 3, NULL);
        }
    }

    return err;
}

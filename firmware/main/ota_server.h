/*
 * ota_server.h — WiFi HTTP 固件升级 (OTA)
 *
 * 路由：
 *   GET  /ota            浏览器的固件上传页
 *   POST /api/ota        body = 完整 .bin 固件镜像（Content-Length 需给出）
 *   GET  /api/ota/info   当前运行槽 / 下一写入槽 / 版本信息 JSON
 */
#ifndef OTA_SERVER_H
#define OTA_SERVER_H

#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 注册 OTA 的 HTTP 路由。在 start_http() 里调用。 */
esp_err_t ota_http_register(httpd_handle_t server);

/** OTA 写入过程中为 true（此时应拒绝推图/刷屏）。 */
bool ota_in_progress(void);

#ifdef __cplusplus
}
#endif

#endif /* OTA_SERVER_H */

/*
 * 网络接收服务 —— 把浏览器推来的 4bpp 帧收进内存并刷到屏上
 *
 * 设计要点（ESP32-S3 + PSRAM 才这么干）：
 *   - 172800 字节的整帧缓冲必须在 PSRAM 里，内部 SRAM 装不下还要给 WiFi 协议栈留地方
 *   - HTTP 接收用流式：一边收一边往帧缓冲里写，不额外开一块临时缓冲
 *   - 刷新要几十秒，放在独立任务里，HTTP 先回 202，避免浏览器超时
 *   - 同一时刻只允许一帧在刷，用互斥锁挡掉并发
 *
 * 接口：
 *   POST /api/push    body = 172800 字节 4bpp
 *                     ?refresh=false 只写显存不刷
 *   GET  /api/status  返回设备状态 JSON
 *   GET  /            返回页面（embed 的 index.html）
 */
#include "esp_err.h"
#include "esp_log.h"

esp_err_t net_start(const char *ssid, const char *password);

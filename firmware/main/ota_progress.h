/*
 * ota_progress.h — OTA 升级时的黑白进度页
 *
 * 用 1-bit 字模在 720x480 帧缓冲上画纯黑白（B/W 色码 0/1）进度页：
 *   固件升级 | 大字百分比 | 进度条 | 已接收字节 | 阶段提示
 * 每次刷新 ~29 秒（电子纸六色全刷）。
 */
#ifndef OTA_PROGRESS_H
#define OTA_PROGRESS_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_PROGRESS_RECV = 0,   /* 接收固件 */
    OTA_PROGRESS_VERIFY,     /* 写入完成，校验中 */
    OTA_PROGRESS_DONE,       /* 升级完成，重启中 */
    OTA_PROGRESS_FAIL,       /* 失败 */
} ota_progress_phase_t;

/** 画进度页并刷新（阻塞，约 29 秒）。pct: 0..100 */
esp_err_t ota_progress_show(ota_progress_phase_t phase, int pct,
                            uint32_t received, uint32_t total);

#ifdef __cplusplus
}
#endif

#endif /* OTA_PROGRESS_H */

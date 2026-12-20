/*
 * frame_buffer.h — PSRAM 帧缓冲（HTTP 与 SSH 共用）
 *
 * 单帧 172,800 字节必须放 PSRAM（内部 SRAM 不够）。
 * 同时提供互斥锁，避免 SSH 刷屏和 HTTP 刷屏互相打断。
 */
#ifndef FRAME_BUFFER_H
#define FRAME_BUFFER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 分配 PSRAM 帧缓冲（幂等）。返回 true=成功。 */
bool fb_init(void);

/** 获取帧缓冲指针（EPD_FRAME_BYTES 字节）。未初始化返回 NULL。 */
uint8_t *fb_get(void);

/** 加锁（刷屏前调用）。timeout_ms=0 表示无限等待。 */
bool fb_lock(uint32_t timeout_ms);

/** 解锁 */
void fb_unlock(void);

/** 查询是否正在刷新 */
bool fb_is_busy(void);

/**
 * 用当前帧缓冲刷新屏幕（后台任务执行，立即返回）。
 * 返回 true 表示已排入刷新任务。
 */
bool fb_refresh_async(void);

/**
 * 同步刷新（阻塞直到刷完，SSH 命令用这个，方便回退出码）。
 */
bool fb_refresh_sync(uint32_t timeout_ms);

/** 整屏填一个颜色并刷新（同步） */
bool fb_fill_and_refresh(uint8_t color_code, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* FRAME_BUFFER_H */

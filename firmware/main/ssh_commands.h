/*
 * ssh_commands.h — SSH exec 命令处理器
 *
 * 支持的命令：
 *   epd-push [--refresh|--no-refresh]  从 stdin 接收 172800 字节裸帧并刷新
 *   epd-push-raw                       只写显存不刷新
 *   epd-status                         输出设备状态（文本）
 *   epd-clear <color>                  清屏
 *   epd-help                           帮助
 */
#ifndef SSH_COMMANDS_H
#define SSH_COMMANDS_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 判断命令字符串是否是本模块支持的命令 */
bool ssh_cmd_is_supported(const char *cmd, size_t len);

/**
 * 执行命令。
 * read_fn  从 SSH stdin 读取数据（可阻塞），返回实际读到的字节数
 * write_fn 向 SSH stdout 写数据
 * 返回进程退出码（0=成功）
 */
typedef int (*ssh_read_fn)(void *ctx, unsigned char *buf, size_t len);
typedef int (*ssh_write_fn)(void *ctx, const char *text);

int ssh_cmd_exec(const char *cmd, size_t cmd_len,
                 ssh_read_fn read_fn, ssh_write_fn write_fn, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* SSH_COMMANDS_H */

/*
 * ssh_server.h — 运行在 ESP32-S3 上的轻量 SSH v2 服务端
 *
 * 设计目标：让用户可以通过标准 SSH 客户端向墨水屏推送画面：
 *
 *   ssh epd@192.168.1.50 epd-push < frame.bin
 *   scp frame.bin epd@192.168.1.50:/epd
 *
 * 实现范围（SSH-2.0 子集，覆盖 paramiko / OpenSSH 客户端）：
 *   - 传输层：二进制包协议、AES-128-CBC、HMAC-SHA1、序列号
 *   - 密钥交换：diffie-hellman-group14-sha1（2048-bit MODP）
 *   - 主机密钥：ssh-rsa（RSA-2048，首次启动生成并存 NVS）
 *   - 认证：password（用户名/密码可配置，默认 epd/epd）
 *   - 连接层：session channel、exec 请求、stdin 数据流、stdout 回传
 *
 * 不依赖任何第三方 SSH 库，只用 ESP-IDF 自带的 mbedTLS + lwIP sockets。
 */
#ifndef SSH_SERVER_H
#define SSH_SERVER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t port;              /* 监听端口，默认 22 */
    const char *user;           /* 登录用户名，默认 "epd" */
    const char *password;       /* 登录密码，默认 "epd" */
} ssh_server_config_t;

/**
 * 启动 SSH 服务端（后台 FreeRTOS 任务）。
 * 返回 true 表示任务创建成功（不代表端口已绑定成功）。
 */
bool ssh_server_start(const ssh_server_config_t *cfg);

/** 停止服务端（关闭监听 socket 并删除任务）。 */
void ssh_server_stop(void);

/** 查询当前是否有客户端连接（用于状态显示）。 */
bool ssh_server_client_connected(void);

#ifdef __cplusplus
}
#endif

#endif /* SSH_SERVER_H */

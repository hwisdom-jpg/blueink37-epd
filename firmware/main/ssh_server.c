/*
 * ssh_server.c — 基于 wolfSSH 的 ESP32-S3 SSH 服务端
 *
 * 提供 `ssh user@device <command> < image.bin` 能力：
 *   - 密码认证
 *   - exec 通道（epd-push / epd-status / epd-clear / epd-help）
 *   - stdin 二进制流 → PSRAM 帧缓冲 → JD7601 刷新
 *
 * 参考：wolfSSH 官方 ESP32 示例 wolfssh-examples/Espressif/ESP32/ESP32-SSH-Server
 */
#include "ssh_server.h"
#include "ssh_commands.h"
#include "ssh_hostkey.h"
#include "frame_buffer.h"
#include "board_config.h"

#include <wolfssh/ssh.h>
#include <wolfssl/version.h>

#include <esp_log.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "sshd";

#define SSH_BACKLOG        2
#define SSH_TASK_STACK     (16 * 1024)
#define SSH_SESSION_STACK  (20 * 1024)
#define SSH_BANNER "Blu-Eink 3.7 SSH display server. Authorized access only.\r\n"

/* ── 配置 ───────────────────────────────────────────────── */
static ssh_server_config_t s_cfg = {
    .port = 22,
    .user = "epd",
    .password = "epd",
};

static WOLFSSH_CTX *s_ctx = NULL;
static int s_listen_fd = -1;
static TaskHandle_t s_server_task = NULL;
static volatile bool s_running = false;
static volatile int s_clients = 0;

/* ── 认证 ───────────────────────────────────────────────── */

typedef struct {
    const char *user;
    const char *password;
} auth_ctx_t;

static auth_ctx_t s_auth = { "epd", "epd" };

/* 常量时间比较（wolfSSH 1.4.20 没有导出 wolfSSH_ConstantCompare） */
static int ct_compare(const void *a, const void *b, size_t n)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    unsigned char diff = 0;
    for (size_t i = 0; i < n; i++) diff |= (unsigned char)(pa[i] ^ pb[i]);
    return diff;
}

static int ws_user_auth(byte authType, WS_UserAuthData *authData, void *ctx)
{
    auth_ctx_t *ac = (auth_ctx_t *)ctx;

    if (authType != WOLFSSH_USERAUTH_PASSWORD) {
        return WOLFSSH_USERAUTH_FAILURE;
    }
    if (!ac || !authData) return WOLFSSH_USERAUTH_FAILURE;

    if (authData->usernameSz != strlen(ac->user) ||
        ct_compare(authData->username, ac->user, authData->usernameSz) != 0) {
        return WOLFSSH_USERAUTH_INVALID_USER;
    }

    const char *pw = (const char *)authData->sf.password.password;
    word32 pwSz = authData->sf.password.passwordSz;
    if (pwSz != strlen(ac->password) ||
        ct_compare(pw, ac->password, pwSz) != 0) {
        return WOLFSSH_USERAUTH_INVALID_PASSWORD;
    }

    ESP_LOGI(TAG, "user '%s' authenticated", ac->user);
    return WOLFSSH_USERAUTH_SUCCESS;
}

/* ── exec 回调 ──────────────────────────────────────────── */

typedef struct {
    char command[128];
    size_t command_len;
} session_ctx_t;

static int ws_exec_cb(WOLFSSH_CHANNEL *channel, void *ctx)
{
    session_ctx_t *sc = (session_ctx_t *)ctx;
    const char *cmd = wolfSSH_ChannelGetSessionCommand(channel);
    /* wolfSSH 1.4.20 只提供 C 字符串，没有长度 getter */
    size_t cmdSz = cmd ? strlen(cmd) : 0;

    if (cmd && cmdSz > 0 && sc) {
        if (cmdSz > sizeof(sc->command) - 1) cmdSz = sizeof(sc->command) - 1;
        memcpy(sc->command, cmd, cmdSz);
        sc->command[cmdSz] = '\0';
        sc->command_len = cmdSz;
        ESP_LOGI(TAG, "exec request: '%.*s'", (int)cmdSz, cmd);
    }

    /* 旧式 ChannelReq 回调：返回 0 (WS_SUCCESS) 表示接受 */
    return WS_SUCCESS;
}

/* ── SSH 读写适配 ───────────────────────────────────────── */

static int ssh_read_adapter(void *ctx, unsigned char *buf, size_t len)
{
    WOLFSSH *ssh = (WOLFSSH *)ctx;

    /* wolfSSH 1.4.20 的 wolfSSH_stream_read() 在 idx += n 之前调用
     * _UpdateChannelWindow()：一次把整个窗口(2000B)读空时 bytesToAdd 算成 0，
     * 窗口不更新 → 客户端卡在 send_window → 死锁。
     * 限制单次读取大小(<窗口)，让后续读能算出正确的 bytesToAdd 并恢复窗口。 */
    if (len > 512) len = 512;

    int n;
    do {
        n = wolfSSH_stream_read(ssh, (byte *)buf, (word32)len);
        if (n == WS_WANT_READ || n == WS_WANT_WRITE) {
            /* 驱动接收侧，把窗口调整 / 待发数据刷出去，避免客户端窗口卡死 */
            wolfSSH_worker(ssh, NULL);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (n <= 0) {
            wolfSSH_worker(ssh, NULL);   /* 刷出窗口更新，处理 EOF/close */
        }
        break;
    } while (1);

    if (n < 0) {
        ESP_LOGD(TAG, "stream_read error %d", n);
        return 0;  /* EOF */
    }
    return n;
}

static int ssh_write_adapter(void *ctx, const char *text)
{
    WOLFSSH *ssh = (WOLFSSH *)ctx;
    size_t len = strlen(text);
    size_t off = 0;
    while (off < len) {
        int n = wolfSSH_stream_send(ssh, (byte *)text + off, (word32)(len - off));
        if (n == WS_WANT_WRITE || n == WS_WANT_READ || n == WS_REKEYING) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (n <= 0) {
            ESP_LOGW(TAG, "stream_send failed %d", n);
            return -1;
        }
        off += (size_t)n;
    }
    return (int)len;
}

/* ── 会话处理 ───────────────────────────────────────────── */

static void ssh_session_task(void *arg)
{
    int fd = (int)(intptr_t)arg;
    WOLFSSH *ssh = NULL;
    session_ctx_t sctx;
    int exit_code = 0;   /* 必须在 goto cleanup 之前初始化 */
    memset(&sctx, 0, sizeof(sctx));

    ssh = wolfSSH_new(s_ctx);
    if (!ssh) {
        ESP_LOGE(TAG, "wolfSSH_new failed");
        close(fd);
        s_clients--;
        vTaskDelete(NULL);
        return;
    }

    wolfSSH_SetUserAuthCtx(ssh, &s_auth);
    wolfSSH_SetChannelReqCtx(ssh, &sctx);
    wolfSSH_set_fd(ssh, fd);

    /* 握手（阻塞 socket 下通常一次成功；处理 WANT_* 重试） */
    int ret;
    int tries = 0;
    do {
        ret = wolfSSH_accept(ssh);
        if (ret == WS_WANT_READ || ret == WS_WANT_WRITE) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        break;
    } while (++tries < 3000);

    if (ret != WS_SUCCESS) {
        ESP_LOGE(TAG, "wolfSSH_accept failed: %d (%s)", ret,
                 wolfSSH_get_error_name(ssh));
        goto cleanup;
    }

    ESP_LOGI(TAG, "SSH session established");

    /* 给客户端一点时间把 exec 请求发过来（通常已随 accept 处理） */
    if (sctx.command_len == 0) {
        for (int i = 0; i < 100 && sctx.command_len == 0; i++) {
            wolfSSH_worker(ssh, NULL);
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    if (sctx.command_len == 0) {
        ssh_write_adapter(ssh, "No command given. Try 'epd-help'.\r\n");
        exit_code = 1;
    } else {
        exit_code = ssh_cmd_exec(sctx.command, sctx.command_len,
                                 ssh_read_adapter, ssh_write_adapter, ssh);
    }

    /* 发送 exit-status + EOF + close（一次完成） */
    wolfSSH_stream_exit(ssh, exit_code);
    vTaskDelay(pdMS_TO_TICKS(50));

cleanup:
    wolfSSH_free(ssh);
    close(fd);
    s_clients--;
    ESP_LOGI(TAG, "SSH session closed (exit=%d)", exit_code);
    vTaskDelete(NULL);
}

/* ── 监听任务 ───────────────────────────────────────────── */

static void ssh_server_task(void *arg)
{
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(s_cfg.port);

    s_listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_listen_fd < 0) {
        ESP_LOGE(TAG, "socket failed");
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(s_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(s_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind port %u failed (errno=%d)", s_cfg.port, errno);
        close(s_listen_fd);
        s_listen_fd = -1;
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    listen(s_listen_fd, SSH_BACKLOG);
    ESP_LOGI(TAG, "SSH server listening on port %u", s_cfg.port);

    while (s_running) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int cfd = accept(s_listen_fd, (struct sockaddr *)&caddr, &clen);
        if (cfd < 0) {
            if (!s_running) break;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        ESP_LOGI(TAG, "client %s:%d connected", inet_ntoa(caddr.sin_addr),
                 ntohs(caddr.sin_port));

        if (s_clients >= 1) {
            ESP_LOGW(TAG, "only one client supported; closing new connection");
            close(cfd);
            continue;
        }
        s_clients++;

        TaskHandle_t th;
        if (xTaskCreate(ssh_session_task, "ssh_sess", SSH_SESSION_STACK,
                        (void *)(intptr_t)cfd, 5, &th) != pdPASS) {
            ESP_LOGE(TAG, "failed to create session task");
            close(cfd);
            s_clients--;
        }
    }

    if (s_listen_fd >= 0) {
        close(s_listen_fd);
        s_listen_fd = -1;
    }
    vTaskDelete(NULL);
}

/* ── 公共 API ───────────────────────────────────────────── */

bool ssh_server_start(const ssh_server_config_t *cfg)
{
    if (cfg) s_cfg = *cfg;

    s_auth.user = s_cfg.user;
    s_auth.password = s_cfg.password;

    if (wolfSSH_Init() != WS_SUCCESS) {
        ESP_LOGE(TAG, "wolfSSH_Init failed");
        return false;
    }

    wolfSSH_Debugging_ON();   /* 调试期打开，定位认证卡住问题 */

    s_ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL);
    if (!s_ctx) {
        ESP_LOGE(TAG, "wolfSSH_CTX_new failed");
        return false;
    }

    int ret = wolfSSH_CTX_UsePrivateKey_buffer(
        s_ctx, (const byte *)EPD_SSH_HOST_KEY, EPD_SSH_HOST_KEY_LEN,
        WOLFSSH_FORMAT_ASN1);
    if (ret != WS_SUCCESS) {
        ESP_LOGE(TAG, "load host key failed: %d", ret);
        return false;
    }

    wolfSSH_SetUserAuth(s_ctx, ws_user_auth);
    wolfSSH_CTX_SetBanner(s_ctx, SSH_BANNER);
    wolfSSH_CTX_SetChannelReqExecCb(s_ctx, ws_exec_cb);

    s_running = true;
    if (xTaskCreate(ssh_server_task, "sshd", SSH_TASK_STACK, NULL, 5,
                    &s_server_task) != pdPASS) {
        ESP_LOGE(TAG, "failed to create ssh server task");
        s_running = false;
        return false;
    }

    ESP_LOGI(TAG, "SSH server started (user=%s, port=%u)", s_cfg.user, s_cfg.port);
    return true;
}

void ssh_server_stop(void)
{
    s_running = false;
    if (s_listen_fd >= 0) {
        close(s_listen_fd);
        s_listen_fd = -1;
    }
    if (s_ctx) {
        wolfSSH_CTX_free(s_ctx);
        s_ctx = NULL;
    }
    wolfSSH_Cleanup();
}

bool ssh_server_client_connected(void) { return s_clients > 0; }

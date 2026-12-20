# SSH 画面推送协议

## 1. 传输层

- 标准 SSH-2.0，服务端监听 TCP **22** 端口。
- 认证方式：password（用户名/密码见 `main.c`）。
- 主机密钥：ECDSA P-256（`ecdsa-sha2-nistp256`）。
- 通道类型：session channel，使用 **exec 请求**（不是 shell、不是 SFTP）。
- 数据方向：
  - 客户端 → 服务端：exec 命令字符串 + **stdin 二进制帧数据**
  - 服务端 → 客户端：stdout 文本状态信息 + exit status

## 2. 支持的 exec 命令

| 命令 | stdin | stdout | 说明 |
|---|---|---|---|
| `epd-push` | 172800 字节裸帧 | 进度/结果文本 | 收帧 → 校验 → PSRAM → 刷新 |
| `epd-push-raw` | 172800 字节裸帧 | 结果文本 | 只写显存，不触发刷新 |
| `epd-status` | 无 | 状态文本 | 分辨率、PSRAM、帧缓冲、版本 |
| `epd-clear [color]` | 无 | 结果文本 | 整屏填色并刷新 |
| `epd-help` / `help` | 无 | 帮助文本 | 命令列表 |

别名：`display`、`push` 等价于 `epd-push`。

## 3. 裸帧格式（关键）

与固件 `epd_jd7601.h` 和原厂 JD7601 驱动完全一致：

- 分辨率：**480 × 720**
- 色深：**4 bpp**，每字节两个像素
- 单帧大小：**172,800 字节** = 720 行 × 240 字节/行
- 布局：**行优先**，`fb[y * 240 + x]` 是第 y 行第 x 字节
- 像素顺序：字节**高 4 位 = 左像素**，低 4 位 = 右像素

### 六色码（每字节两像素）

| 颜色 | 4-bit 码 | 打包字节 |
|---|---|---|
| 黑 | 0x0 | 0x00 |
| 白 | 0x1 | 0x11 |
| 黄 | 0x2 | 0x22 |
| 红 | 0x3 | 0x33 |
| 蓝 | 0x5 | 0x55 |
| 绿 | 0x6 | 0x66 |

⚠️ `0x4` 和 `0x7` 非法。固件会校验，非法像素超过 1% 会拒绝刷新并返回错误。

## 4. 推送流程

1. 客户端把图片缩放/裁切到 480×720，量化/抖动成六色，打包成 172800 字节裸帧。
2. 客户端 `ssh user@host epd-push`，把裸帧写入 SSH channel 的 stdin。
3. 服务端 exec 回调记录命令，`wolfSSH_accept()` 完成会话。
4. `ssh_cmd_exec()` 流式读 stdin 到 PSRAM 帧缓冲，累计必须正好 172800 字节。
5. 校验色码，调用 `epd_display()` 经 4 线 SPI（GPIO 13/12/11/10/9/8）送显存并刷新。
6. 刷新完成（20–40 秒）后，服务端回 stdout 并发送 exit status。

## 5. 命令示例

```bash
# 用 Python 客户端（自动转换图片）
python3 host/epd_ssh_push.py push --host 192.168.1.50 --image photo.jpg

# 用标准 ssh 命令（frame.bin 是 172800 字节裸帧）
ssh epd@192.168.1.50 epd-push < frame.bin

# 只写显存不刷（连续调图）
ssh epd@192.168.1.50 epd-push-raw < frame.bin

# 清屏
ssh epd@192.168.1.50 epd-clear white

# 状态
ssh epd@192.168.1.50 epd-status
```

## 6. 与 HTTP 推送的关系

原有 HTTP `POST /api/push` 仍然可用，且和 SSH 共用同一个 PSRAM 帧缓冲与互斥锁，
所以两条路径不会互相踩踏：同一时刻只有一帧在刷，后到的请求会等待/拒绝。

- HTTP：`?refresh=false` 或 `X-Refresh: false` → 只写显存
- SSH：`epd-push-raw` → 只写显存

## 7. 为什么用 exec 通道而不是 SCP/SFTP

- SCP/SFTP 需要文件系统或自定义回调，而这块板子没有文件系统（外挂 W25Q 存照片，
  但本方案不依赖它）。
- exec 通道的 stdin 是二进制安全的，重定向 `< frame.bin` 最直接。
- wolfSSH 的 exec 回调 API 稳定（`wolfSSH_CTX_SetChannelReqExecCb`），
  实现量小、内存占用低。

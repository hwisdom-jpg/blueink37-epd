/*
 * epd_jd7601.c — JD7601 六色电子纸驱动实现
 *
 * 命令集（来自兴泰盈科官方例程，命令码与原厂一致）：
 *   0xE9 1 byte  INIT       复位后必须先发，参数 0x01
 *   0x10 n bytes 写显存
 *   0x04 -       PON        上电升压，等 BUSY
 *   0x12 1 byte  DRF        刷新，参数 0x00，等 BUSY（六色很慢）
 *   0x02 1 byte  POF        掉电，等 BUSY
 *   0x07 1 byte  DSLP       深睡，参数 0xA5
 */
#include "epd_jd7601.h"
#include "fast_mono_lut.h"

#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"

static const char *TAG = "jd7601";

#define SPI_CHUNK_BYTES 4096

typedef struct {
    spi_device_handle_t spi;
    int pin_dc;
    int pin_rst;
    int pin_busy;
    bool busy_active_high;
    bool inited;
    size_t written;
} epd_ctx_t;

static epd_ctx_t s_ctx = {
    .spi = NULL,
    .pin_dc = -1,
    .pin_rst = -1,
    .pin_busy = -1,
    .busy_active_high = false,
    .inited = false,
    .written = 0,
};

/* ── 底层收发 ───────────────────────────────────────────── */

static esp_err_t spi_tx(const uint8_t *data, size_t len)
{
    if (!s_ctx.spi || !data || len == 0) return ESP_ERR_INVALID_ARG;

    while (len > 0) {
        size_t n = len > SPI_CHUNK_BYTES ? SPI_CHUNK_BYTES : len;
        spi_transaction_t t = {
            .length = n * 8,
            .tx_buffer = (const void *)data,
        };
        esp_err_t err = spi_device_polling_transmit(s_ctx.spi, &t);
        if (err != ESP_OK) return err;
        data += n;
        len -= n;
    }
    return ESP_OK;
}

static esp_err_t write_cmd(uint8_t cmd)
{
    gpio_set_level(s_ctx.pin_dc, 0);   /* DC 低 = 命令 */
    return spi_tx(&cmd, 1);
}

static esp_err_t write_data(const uint8_t *data, size_t len)
{
    gpio_set_level(s_ctx.pin_dc, 1);   /* DC 高 = 数据 */
    return spi_tx(data, len);
}

static esp_err_t write_data_byte(uint8_t b)
{
    return write_data(&b, 1);
}

/* ── BUSY 等待 ──────────────────────────────────────────── */

static bool busy_is_active(void)
{
    int lv = gpio_get_level(s_ctx.pin_busy);
    return s_ctx.busy_active_high ? (lv != 0) : (lv == 0);
}

static esp_err_t wait_busy(uint32_t timeout_ms)
{
    uint32_t t0 = esp_log_timestamp();

    /* 先稳定 10ms，避免刚发完命令引脚还没翻转就判定为空闲。
       这一步能挡掉一类很隐蔽的 bug：BUSY 悬空被上拉成高电平，
       在"低电平忙"的配置下会让所有等待函数瞬间返回成功。 */
    vTaskDelay(pdMS_TO_TICKS(10));

    while (busy_is_active()) {
        if (esp_log_timestamp() - t0 > timeout_ms) {
            ESP_LOGE(TAG, "BUSY 超时 %ums，当前电平=%d",
                     (unsigned)timeout_ms, gpio_get_level(s_ctx.pin_busy));
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

/* ── 复位与初始化 ───────────────────────────────────────── */

/* JD7601 的复位是两轮低-高，不是单脉冲。照官方实现来。 */
static esp_err_t do_reset(uint32_t timeout_ms)
{
    gpio_set_level(s_ctx.pin_rst, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(s_ctx.pin_rst, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(s_ctx.pin_rst, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(s_ctx.pin_rst, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    return wait_busy(timeout_ms);
}

static esp_err_t init_jd7601(void)
{
    esp_err_t err = write_cmd(0xE9);
    if (err != ESP_OK) return err;
    return write_data_byte(0x01);
}

/* ── 公开接口 ───────────────────────────────────────────── */

esp_err_t epd_init(const epd_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    if (s_ctx.inited) return ESP_OK;

    s_ctx.pin_dc = cfg->pin_dc;
    s_ctx.pin_rst = cfg->pin_rst;
    s_ctx.pin_busy = cfg->pin_busy;
    s_ctx.busy_active_high = cfg->busy_active_high;

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << cfg->pin_dc) | (1ULL << cfg->pin_rst),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&out_cfg);
    if (err != ESP_OK) return err;

    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << cfg->pin_busy),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&in_cfg);
    if (err != ESP_OK) return err;

    gpio_set_level(cfg->pin_rst, 1);
    gpio_set_level(cfg->pin_dc, 1);

    spi_bus_config_t buscfg = {
        .mosi_io_num = cfg->pin_mosi,
        .miso_io_num = -1,
        .sclk_io_num = cfg->pin_sck,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = SPI_CHUNK_BYTES,
    };
    err = spi_bus_initialize(cfg->spi_host, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = cfg->spi_clock_hz,
        .mode = 0,
        .spics_io_num = cfg->pin_cs,
        .queue_size = 4,
        .flags = SPI_DEVICE_NO_DUMMY,
    };
    err = spi_bus_add_device(cfg->spi_host, &devcfg, &s_ctx.spi);
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG, "引脚 SCK=%d MOSI=%d CS=%d DC=%d RST=%d BUSY=%d  %d MHz",
             cfg->pin_sck, cfg->pin_mosi, cfg->pin_cs,
             cfg->pin_dc, cfg->pin_rst, cfg->pin_busy,
             cfg->spi_clock_hz / 1000000);

    err = do_reset(10000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "复位后 BUSY 一直忙，检查排线和供电");
        return err;
    }

    /* 握手自检：复位完成、wait_busy 返回后，BUSY 必须处于空闲电平。
       如果此刻仍读到忙，说明极性配反或 BUSY 线有问题 —— 早报比后面刷花屏强。 */
    if (busy_is_active()) {
        ESP_LOGW(TAG, "复位后 BUSY 仍为忙（电平=%d），极性可能配反",
                 gpio_get_level(cfg->pin_busy));
    }

    err = init_jd7601();
    if (err != ESP_OK) return err;

    s_ctx.inited = true;
    s_ctx.written = 0;
    ESP_LOGI(TAG, "JD7601 就绪 %dx%d，单帧 %d 字节", EPD_W, EPD_H, EPD_FRAME_BYTES);
    return ESP_OK;
}

esp_err_t epd_begin_write(void)
{
    if (!s_ctx.inited) return ESP_ERR_INVALID_STATE;
    esp_err_t err = write_cmd(0x10);
    if (err != ESP_OK) return err;
    err = wait_busy(5000);
    if (err != ESP_OK) return err;
    s_ctx.written = 0;
    return ESP_OK;
}

esp_err_t epd_write_chunk(const uint8_t *data, size_t len)
{
    if (!s_ctx.inited) return ESP_ERR_INVALID_STATE;
    if (!data || len == 0) return ESP_ERR_INVALID_ARG;
    if (s_ctx.written + len > EPD_FRAME_BYTES) {
        ESP_LOGE(TAG, "写入越界：已 %u + 本次 %u > 帧 %d",
                 (unsigned)s_ctx.written, (unsigned)len, EPD_FRAME_BYTES);
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t err = write_data(data, len);
    if (err == ESP_OK) s_ctx.written += len;
    return err;
}

esp_err_t epd_end_write_and_refresh(uint32_t timeout_ms)
{
    if (!s_ctx.inited) return ESP_ERR_INVALID_STATE;
    if (s_ctx.written != EPD_FRAME_BYTES) {
        ESP_LOGE(TAG, "帧不完整：已写 %u，应为 %d",
                 (unsigned)s_ctx.written, EPD_FRAME_BYTES);
        return ESP_ERR_INVALID_SIZE;
    }

    uint32_t t_start = esp_log_timestamp();
    esp_err_t err;

    /* 0x04 PON */
    err = write_cmd(0x04);
    if (err != ESP_OK) return err;
    err = wait_busy(10000);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(10));

    /* 0x12 DRF */
    err = write_cmd(0x12);
    if (err != ESP_OK) return err;
    err = write_data_byte(0x00);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(10));

    uint32_t elapsed = esp_log_timestamp() - t_start;
    uint32_t remain = (elapsed >= timeout_ms) ? 1000 : (timeout_ms - elapsed);
    err = wait_busy(remain);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "刷新超时，画面可能不完整");
        /* 超时也必须掉电：高压一直挂在面板上会损伤屏幕 */
        write_cmd(0x02);
        write_data_byte(0x00);
        wait_busy(5000);
        return err;
    }

    /* 0x02 POF —— 刷完必须掉电 */
    err = write_cmd(0x02);
    if (err != ESP_OK) return err;
    err = write_data_byte(0x00);
    if (err != ESP_OK) return err;
    err = wait_busy(5000);

    ESP_LOGI(TAG, "刷新完成，用时 %u ms", (unsigned)(esp_log_timestamp() - t_start));
    s_ctx.written = 0;
    return err;
}

esp_err_t epd_display(const uint8_t *fb, size_t len, uint32_t timeout_ms)
{
    if (!fb || len != EPD_FRAME_BYTES) {
        ESP_LOGE(TAG, "帧长度错：给 %u，应为 %d", (unsigned)len, EPD_FRAME_BYTES);
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = epd_begin_write();
    if (err != ESP_OK) return err;

    /*
     * 逐行发送，而不是一次性把 172800 字节丢进 SPI。
     *
     * 两者发出去的字节流完全相同（行优先，每行 240 字节），
     * 但逐行有几个好处：
     *   · 可以在发之前逐行校验色码，发现非法码立刻报错并定位到行号，
     *     而不是等整屏刷出来才发现花了
     *   · SPI DMA 单次事务只有 240 字节，对驱动队列压力小
     *   · 调试时能打日志看进度
     *
     * 这个顺序与原厂 3D7_E6_480x720_7601.c 的
     * `for(col=0; col<720; col++) for(row=0; row<240; row++)` 等价。
     */
    const int rows = EPD_H;          /* 720 条栅极线 */
    for (int y = 0; y < rows; y++) {
        const uint8_t *row = fb + (size_t)y * EPD_ROW_BYTES;

        /* 色码校验：0x4 / 0x7 是非法值，出现就是打包端出错 */
        for (int x = 0; x < EPD_ROW_BYTES; x++) {
            uint8_t hi = (row[x] >> 4) & 0x0F;
            uint8_t lo = row[x] & 0x0F;
            if (!EPD_COLOR_IS_VALID(hi) || !EPD_COLOR_IS_VALID(lo)) {
                ESP_LOGE(TAG, "非法色码：第 %d 行 第 %d 字节 = 0x%02X "
                              "(hi=0x%X lo=0x%X)。合法值只有 0/1/2/3/5/6",
                         y, x, row[x], hi, lo);
                return ESP_ERR_INVALID_ARG;
            }
        }

        err = epd_write_chunk(row, EPD_ROW_BYTES);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "第 %d 行写入失败", y);
            return err;
        }
    }

    return epd_end_write_and_refresh(timeout_ms);
}

esp_err_t epd_fill(uint8_t color_code, uint32_t timeout_ms)
{
    /* 只接受六色范围内的码，0x4 和 0x7 未定义 */
    if (!EPD_COLOR_IS_VALID(color_code)) {
        ESP_LOGE(TAG, "非法色码 0x%X（合法：0/1/2/3/5/6）", color_code);
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.inited) return ESP_ERR_INVALID_STATE;

    /* 4bit 色码复制成整字节：0x3 -> 0x33，0x5 -> 0x55 */
    uint8_t packed = (uint8_t)((color_code << 4) | (color_code & 0x0F));

    esp_err_t err = epd_begin_write();
    if (err != ESP_OK) return err;

    uint8_t *chunk = malloc(SPI_CHUNK_BYTES);
    if (!chunk) return ESP_ERR_NO_MEM;
    memset(chunk, packed, SPI_CHUNK_BYTES);

    size_t left = EPD_FRAME_BYTES;
    while (left > 0 && err == ESP_OK) {
        size_t n = left > SPI_CHUNK_BYTES ? SPI_CHUNK_BYTES : left;
        err = write_data(chunk, n);
        if (err == ESP_OK) {
            s_ctx.written += n;
            left -= n;
        }
    }
    free(chunk);

    if (err != ESP_OK) return err;
    return epd_end_write_and_refresh(timeout_ms);
}

/* 进入原厂 Fast mono（黑白快速刷新）模式。
 * 反推自原厂固件的设置序列（0x42005b74）：
 *   cmd 0x00 data 0x0F 0xA9
 *   cmd 0x20 data 799 字节 LUT
 *   cmd 0x30 data 0x07
 * 之后照常 0x10 写帧 + 0x04/0x12/0x02 就走单色快刷波形（原厂 120Hz@40MHz）。
 * 会覆盖六色 LUT，测试完需重初始化/重启才能回到六色。 */
/* 退出 fast mono：硬件复位 + 0xE9 0x01，从 OTP 重新加载原厂六色 LUT。 */
esp_err_t epd_restore_six_color(void)
{
    if (!s_ctx.inited) return ESP_ERR_INVALID_STATE;
    esp_err_t err = do_reset(10000);
    if (err != ESP_OK) return err;
    err = init_jd7601();
    if (err == ESP_OK) s_ctx.written = 0;
    ESP_LOGI(TAG, "已恢复六色 LUT (%s)", err == ESP_OK ? "OK" : "失败");
    return err;
}

esp_err_t epd_fast_mono_enter(void)
{
    if (!s_ctx.inited) return ESP_ERR_INVALID_STATE;
    esp_err_t err = write_cmd(0x00);
    if (err == ESP_OK) err = write_data_byte(0x0F);
    if (err == ESP_OK) err = write_data_byte(0xA9);
    if (err == ESP_OK) err = write_cmd(0x20);
    if (err == ESP_OK) err = write_data(EPD_FAST_MONO_LUT, sizeof(EPD_FAST_MONO_LUT));
    if (err == ESP_OK) err = write_cmd(0x30);
    if (err == ESP_OK) err = write_data_byte(0x07);
    ESP_LOGI(TAG, "fast mono 设置 %s", err == ESP_OK ? "OK" : "失败");
    return err;
}

esp_err_t epd_sleep(void)
{
    if (!s_ctx.inited) return ESP_ERR_INVALID_STATE;
    esp_err_t err = write_cmd(0x07);
    if (err != ESP_OK) return err;
    err = write_data_byte(0xA5);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(200));
    s_ctx.inited = false;
    ESP_LOGI(TAG, "进入深睡");
    return ESP_OK;
}

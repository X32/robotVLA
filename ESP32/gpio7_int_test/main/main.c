/* main.c v2 —— GPIO7 INT 线定性重测 (ICM-42605 DRDY → ESP32-S3 GPIO7)
 *
 * v1 结论: 线是好的(开漏签名: 上拉见 ~1kHz 脉冲, 下拉/浮空全低);
 *          但 GPIO 中断一开就死(轮1野指针 crash / 轮2静默挂死), 嫌疑 IDF 6.0.3 esp_hal_gpio。
 * v2 思路: 先用零中断 API 的纯轮询把硬件结论盖死章, 再用官方队列模式小心试 ISR。
 *
 * A' 纯轮询边沿计数 (10kHz gpio_get_level 软件检边沿, 3s): 边沿率/占空比/间隔统计
 *    + I2C 读 INT_STATUS bit3 置位率交叉对照
 * B' ISR 官方模式 (30s): app_main 开头一次性装服务, IRAM handler 只 xQueueSendFromISR,
 *    任务侧收队列取时间戳; 每个 gpio 调用 ESP_ERROR_CHECK
 * C' 判分支 + 每秒心跳 (防静默死)
 *
 * 接线同 tracker: D→GPIO8 S→GPIO9 I→GPIO7(INT) A→GND L→3V3
 * 红线: 大数组一律 heap; ICM 断电前配置保持, 每次上电显式重写 INT 寄存器
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_timer.h"

#define PIN_INT   7
#define PIN_SDA   8
#define PIN_SCL   9
#define ICM_ADDR  0x68

#define REG_DEVICE_CONFIG 0x11
#define REG_INT_CONFIG    0x14   /* bit4 开漏/推挽 极性按实测为准 */
#define REG_INT_STATUS    0x2D   /* bit3 = UI_DRDY */
#define REG_INT_CONFIG1   0x64   /* bit4 INT_ASYNC_RESET 出厂=1 必须清 0 */
#define REG_INT_SOURCE0   0x65   /* bit3 UI_DRDY_INT1_EN */
#define REG_PWR_MGMT0     0x4E
#define REG_GYRO_CONFIG0  0x4F
#define REG_ACCEL_CONFIG0 0x50
#define REG_WHO_AM_I      0x75
#define ODR_1KHZ          0x06

static i2c_master_dev_handle_t icm;
static i2c_master_bus_handle_t i2c_bus;

static int icm_read(uint8_t reg, uint8_t *out, int n)
{
    return (i2c_master_transmit_receive(icm, &reg, 1, out, n, -1) == ESP_OK) ? 0 : -1;
}
static int icm_write(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return (i2c_master_transmit(icm, b, 2, -1) == ESP_OK) ? 0 : -1;
}

/* ---- 通用间隔统计 (缓冲一律堆分配) ---- */
static void ts_stats(const int64_t *ts, int n, const char *tag)
{
    if (n < 50) { printf("  [%s] 样本不足(%d), 跳过统计\n", tag, n); return; }
    int64_t sum = 0, mn = INT64_MAX, mx = 0;
    for (int i = 1; i < n; i++) {
        int64_t d = ts[i] - ts[i - 1];
        sum += d;
        if (d < mn) mn = d;
        if (d > mx) mx = d;
    }
    int64_t mean = sum / (n - 1);
    double var = 0;
    for (int i = 1; i < n; i++) { double d = (ts[i] - ts[i - 1]) - mean; var += d * d; }
    printf("  [%s] 边沿%d 间隔: 均%" PRIi64 "µs min%" PRIi64 " max%" PRIi64 " std%.1fµs → %.0f边/s\n",
           tag, n, mean, mn, mx, sqrt(var / (n - 1)), (n - 1) * 1e6 / (ts[n-1] - ts[0]));
}

static void i2c_bus_init(void)
{
    i2c_master_bus_config_t buscfg = {
        .i2c_port = 0,
        .sda_io_num = PIN_SDA,
        .scl_io_num = PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&buscfg, &i2c_bus));
    i2c_device_config_t devcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ICM_ADDR,
        .scl_speed_hz = 400 * 1000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &devcfg, &icm));
}

static int icm_init(void)
{
    uint8_t id = 0;
    if (icm_read(REG_WHO_AM_I, &id, 1) != 0) {
        icm_write(REG_DEVICE_CONFIG, 0x01);
        vTaskDelay(pdMS_TO_TICKS(10));
        if (icm_read(REG_WHO_AM_I, &id, 1) != 0) return -1;
    }
    printf("WHO_AM_I=0x%02X %s\n", id,
           (id == 0x42) ? "(ICM-42605)" : (id == 0x47 ? "(ICM-42688)" : "(未知! 仍继续)"));
    icm_write(REG_INT_CONFIG1, 0x00);   /* 清 INT_ASYNC_RESET */
    icm_write(REG_PWR_MGMT0, 0x0F);
    vTaskDelay(pdMS_TO_TICKS(1));
    icm_write(REG_ACCEL_CONFIG0, (0x01 << 5) | ODR_1KHZ);
    icm_write(REG_GYRO_CONFIG0,  (0x00 << 5) | ODR_1KHZ);
    /* 每次上电显式重写 (残留教训): 0x00 = 出厂默认形态, 先按默认测 */
    icm_write(REG_INT_CONFIG, 0x00);
    icm_write(REG_INT_SOURCE0, 0x08);   /* DRDY → INT1 */
    return 0;
}

/* ---- ISR: 只发队列, 时间戳任务侧取 (官方 example 模式) ---- */
static QueueHandle_t s_evtq;
static volatile uint32_t s_isr_n;

static void IRAM_ATTR int_isr(void *arg)
{
    uint32_t dummy = 1;
    s_isr_n++;
    BaseType_t hpw = pdFALSE;
    xQueueSendFromISR(s_evtq, &dummy, &hpw);
    if (hpw) portYIELD_FROM_ISR();
}

/* ---- B' 任务: 收队列记时间戳 ---- */
static void recv_task(void *arg)
{
    int64_t *ts = malloc(sizeof(int64_t) * 33000);   /* 33s @1kHz */
    if (!ts) { printf("❌ malloc 失败\n"); return; }
    int n = 0;
    uint32_t dummy;
    while (1) {
        if (xQueueReceive(s_evtq, &dummy, portMAX_DELAY) == pdTRUE) {
            if (n < 33000) ts[n++] = esp_timer_get_time();
        }
    }
    free(ts);   /* 不可达, 防编译器警告 */
}

void app_main(void)
{
    printf("== GPIO7 INT 重测 v2 ==\n");
    i2c_bus_init();
    if (icm_init() != 0) { printf("❌ ICM 不可达\n"); return; }

    /* ========== A' 纯轮询 (零中断 API) ========== */
    printf("\n[A'] 纯轮询边沿计数 3s (10kHz, 上拉):\n");
    gpio_reset_pin(PIN_INT);
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    int cap_ms = 3000;
    int64_t *ts = malloc(sizeof(int64_t) * (cap_ms * 10 / 2 + 16));
    if (!ts) { printf("❌ malloc 失败\n"); return; }
    int n = 0, hi_n = 0, tot = 0, last = 0;
    int64_t t0 = esp_timer_get_time();
    while (esp_timer_get_time() - t0 < (int64_t)cap_ms * 1000) {
        int lv = gpio_get_level(PIN_INT);
        tot++;
        if (lv) hi_n++;
        if (lv && !last && n < cap_ms * 10 / 2 + 16) ts[n++] = esp_timer_get_time();
        last = lv;
        vTaskDelay(1);   /* ~100µs 级节流, 实际速率由统计给出 */
    }
    printf("  高电平占空比: %d/%d = %.1f%%\n", hi_n, tot, 100.0 * hi_n / tot);
    ts_stats(ts, n, "A'轮询");
    free(ts);

    /* I2C 交叉对照: INT_STATUS bit3 置位率 */
    int set_n = 0, probe = 200;
    for (int i = 0; i < probe; i++) {
        uint8_t st = 0;
        icm_read(REG_INT_STATUS, &st, 1);
        if (st & 0x08) set_n++;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    printf("  [对照] INT_STATUS DRDY 置位 %d/%d\n", set_n, probe);

    /* ========== B' ISR 官方模式 30s ========== */
    printf("\n[B'] 即将启用 GPIO ISR (官方队列模式, 30s):\n");
    s_evtq = xQueueCreate(64, sizeof(uint32_t));
    ESP_ERROR_CHECK(gpio_install_isr_service(0));   /* app_main 开头装一次 */
    ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_INT, int_isr, NULL));
    gpio_set_intr_type(PIN_INT, GPIO_INTR_POSEDGE); /* 最后一步才开边沿 */
    printf("  ISR 已挂, 进入 30s 观察窗\n");
    xTaskCreate(recv_task, "recv", 4096, NULL, 5, NULL);

    for (int s = 1; s <= 30; s++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        printf("  心跳 %2ds: ISR触发累计 %" PRIu32 "\n", s, s_isr_n);
        if (s == 30) {
            printf("  [B'结果] 30s ISR 总数 %" PRIu32 " → %.0f/s", s_isr_n, s_isr_n / 30.0);
            printf(" %s\n", (s_isr_n > 25000) ? "✅ 与A'同量级, ISR 路径健康" : "⚠ 偏低, 查边沿/配置");
        }
    }
    printf("\n== v2 结束: 硬件✅(A'), 软件%s ==\n", (s_isr_n > 25000) ? "✅(B')" : "❌");

    while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); printf("存活\n"); }
}

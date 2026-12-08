/* main.c —— ESP32-S3 + ICM-42688 四阶段全量程序
 * 阶段1 WHO_AM_I 探针 / 阶段2 初始化+14B突发读 / 阶段3 INT 数据就绪 / 阶段4 WiFi UDP→cube_view
 * 文档: ../ESP32接入ICM42688方案.md (接线/寄存器值来源/逐段讲解/排错速查)
 * 想单独跑某个阶段: 注掉 app_main 里对应初始化行即可
 * 只改三处再烧: WIFI_SSID / WIFI_PASS / PC_IP
 */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <arpa/inet.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_err.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"

#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

/* ============ 引脚 (ESP32-S3, 文档 §1.2; 全部避开 strapping/flash/PSRAM 禁区) ============ */
#define PIN_SCK   12
#define PIN_MOSI  11
#define PIN_MISO  13
#define PIN_CS    10
#define PIN_INT   GPIO_NUM_4

/* ============ ICM-42688 bank0 寄存器 (文档 §2, TDK手册+PX4+finani 三方核实) ============ */
#define REG_DEVICE_CONFIG 0x11   /* 写 0x01 = 软复位 */
#define REG_INT_CONFIG    0x14   /* INT1 极性/驱动/脉冲 */
#define REG_TEMP_DATA1    0x1D   /* 14B 突发读起点: temp(2)+accel(6)+gyro(6), 全大端 */
#define REG_PWR_MGMT0     0x4E   /* bits[3:2] 陀螺模式 / [1:0] 加计模式 */
#define REG_GYRO_CONFIG0  0x4F   /* ⚠ 0x4F=Gyro / 0x50=Accel, 别抄网上 0x51 */
#define REG_ACCEL_CONFIG0 0x50
#define REG_INT_CONFIG1   0x64   /* ⚠ bit4 INT_ASYNC_RESET 出厂=1 必须清 0 */
#define REG_INT_SOURCE0   0x65   /* 写 0x08 = DRDY 路由到 INT1 */
#define REG_WHO_AM_I      0x75

#define WHOAMI_ICM42688 0x47     /* ⚠ 0x49 是 ICM-42686, 不是 42688 */

#define ODR_1KHZ     0x06        /* bits[3:0]: 0x01=32k 0x02=16k 0x03=8k 0x06=1k */
#define ACCEL_FS_8G  0x01        /* bits[7:5]: ±8g → 4096 LSB/g (与 cube_view 常量同款) */
#define GYRO_FS_2000 0x00        /* bits[7:5]: ±2000dps → 16.4 LSB/dps (同款) */

/* ============ WiFi/UDP 目标 (阶段4; 烧录前必改) ============ */
#define WIFI_SSID "你的WiFi名"
#define WIFI_PASS "你的WiFi密码"
#define PC_IP     "192.168.4.12" /* cube_view 所在 PC (与树莓派同网段) */
#define PC_PORT   7778           /* 先验收可临时改 7779 配 imu_cotrol/udp_check_server.py */

/* ---- IMU2 原始包: 与 imu_cotrol/attitude.c:137-145 逐字节一致, cube_view 零改动识别 ---- */
#define IMU_RAW_MAGIC 0x32554D49u /* "IMU2" */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    uint64_t t_us;                /* 相对首包 µs; esp_timer 单调钟, 无树莓派那次的 NTP 跳变坑 */
    int16_t  v[7];                /* ax ay az temp gx gy gz 原始计数 */
} imu_raw_pkt_t;                  /* 30B, 小端直发 (ESP32 与 x86/ARM 同小端) */
_Static_assert(sizeof(imu_raw_pkt_t) == 30, "imu_raw_pkt_t 必须 30 字节");

typedef struct {
    int16_t temp, ax, ay, az, gx, gy, gz;
} icm_sample_t;

/* ============ SPI (文档 §3.1) ============ */
static spi_device_handle_t spi;

/* 读寄存器: 经静态对齐缓冲中转, 避免 DMA 非法缓冲(栈缓冲不一定能 DMA) */
static uint8_t spi_rx[16] __attribute__((aligned(4)));
static int icm_read(uint8_t reg, uint8_t *out, int n)
{
    if (n < 1 || n > (int)sizeof(spi_rx)) return -1;
    spi_transaction_ext_t t;
    memset(&t, 0, sizeof(t));
    t.base.flags     = SPI_TRANS_VARIABLE_CMD;
    t.base.cmd       = (uint8_t)(0x80u | reg);  /* MSB=1 = 读 */
    t.cmd_bits       = 8;
    t.base.rxlength  = (size_t)n * 8;
    t.base.rx_buffer = spi_rx;
    if (spi_device_transmit(spi, &t.base) != ESP_OK) return -1;
    memcpy(out, spi_rx, n);
    return 0;
}

/* 写寄存器: MSB=0 */
static int icm_write(uint8_t reg, uint8_t val)
{
    static uint8_t tx[2];
    tx[0] = reg;
    tx[1] = val;
    spi_transaction_t t = { .length = 16, .tx_buffer = tx };
    return (spi_device_transmit(spi, &t) == ESP_OK) ? 0 : -1;
}

static void spi_init(void)
{
    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI, .miso_io_num = PIN_MISO, .sclk_io_num = PIN_SCK,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 8 * 1000 * 1000,   /* 起步 8MHz 稳; 手册允许 24MHz */
        .mode           = 0,                 /* CPOL=0/CPHA=0 (42688 兼容 mode3) */
        .spics_io_num   = PIN_CS,
        .queue_size     = 4,
        .flags          = SPI_DEVICE_HALFDUPLEX,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev, &spi));
}

/* ============ 初始化序列 + 14B 突发读 (文档 §3.2/§3.3) ============ */
static int icm_init(void)
{
    icm_write(REG_DEVICE_CONFIG, 0x01);  /* 软复位, 全寄存器回默认 */
    vTaskDelay(pdMS_TO_TICKS(10));       /* 手册 ≥1ms, 取 10ms 稳 */

    uint8_t id = 0;
    if (icm_read(REG_WHO_AM_I, &id, 1) != 0 || id != WHOAMI_ICM42688) return -1;

    icm_write(REG_INT_CONFIG1, 0x00);    /* ⚠ 清 bit4 INT_ASYNC_RESET, 否则 INT 脚行为异常 */
    icm_write(REG_PWR_MGMT0, 0x0F);      /* 加计+陀螺 双低噪声(LN); ⚠ 写后 200µs 内别碰其它寄存器 */
    vTaskDelay(pdMS_TO_TICKS(1));
    icm_write(REG_ACCEL_CONFIG0, (ACCEL_FS_8G  << 5) | ODR_1KHZ);  /* ±8g @1kHz */
    icm_write(REG_GYRO_CONFIG0,  (GYRO_FS_2000 << 5) | ODR_1KHZ);  /* ±2000dps @1kHz */

    icm_write(REG_INT_CONFIG, 0x06);     /* INT1: 脉冲+推挽+高有效 (⚠ 默认低有效!) */
    icm_write(REG_INT_SOURCE0, 0x08);    /* UI 数据就绪(DRDY) → INT1 */
    return 0;
}

/* 14 字节突发读: 全大端 int16, 拼装手法与 imu_cotrol/attitude.c mpu_read_imu() 逐行同款 */
static uint8_t burst[14] __attribute__((aligned(4)));
static void icm_read_sample(icm_sample_t *s)
{
    icm_read(REG_TEMP_DATA1, burst, 14);
    s->temp = (int16_t)((burst[0]  << 8) | burst[1]);
    s->ax   = (int16_t)((burst[2]  << 8) | burst[3]);
    s->ay   = (int16_t)((burst[4]  << 8) | burst[5]);
    s->az   = (int16_t)((burst[6]  << 8) | burst[7]);
    s->gx   = (int16_t)((burst[8]  << 8) | burst[9]);
    s->gy   = (int16_t)((burst[10] << 8) | burst[11]);
    s->gz   = (int16_t)((burst[12] << 8) | burst[13]);
}

/* ============ INT → 队列 → 采样任务 (文档 §3.3) ============ */
static QueueHandle_t drdy_queue;

static void IRAM_ATTR drdy_isr(void *arg)    /* ISR 里只投队列: 不干活不打印不读芯片 */
{
    int evt = 1;
    BaseType_t woken = pdFALSE;
    xQueueSendFromISR(drdy_queue, &evt, &woken);
    portYIELD_FROM_ISR(woken);
}

static void int_init(void)
{
    drdy_queue = xQueueCreate(64, sizeof(int));
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_INT,
        .mode = GPIO_MODE_INPUT,
        .intr_type = GPIO_INTR_POSEDGE,      /* INT1 已配成高有效脉冲 → 上升沿 */
    };
    gpio_config(&io);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(PIN_INT, drdy_isr, NULL);
}

/* ============ WiFi + UDP (文档 §3.4) ============ */
static volatile bool s_got_ip;
static int udp_fd = -1;
static struct sockaddr_in dst_addr;
static uint32_t pkt_seq;
static int64_t  t0_us;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();                  /* 掉线自动重连 */
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        printf("✅ WiFi 已连, IP=" IPSTR "\n", IP2STR(&e->ip_info.ip));
        s_got_ip = true;
    }
}

static void wifi_init(void)
{
    esp_err_t ret = nvs_flash_init();        /* 首次烧录常报 NO_FREE_PAGES → 擦重来 */
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event, NULL, NULL));
    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid,     WIFI_SSID, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, WIFI_PASS, sizeof(wc.sta.password) - 1);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());       /* 连接在 STA_START 事件里发起 */
}

static void udp_open(void)                   /* lwIP BSD socket ≈ attitude.c 同款 API */
{
    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    dst_addr.sin_family      = AF_INET;
    dst_addr.sin_port        = htons(PC_PORT);
    dst_addr.sin_addr.s_addr = inet_addr(PC_IP);
    t0_us = 0;
}

/* 发送前零处理(不校准不滤波不重映射) — 与 attitude.c raw 模式同语义, 解算在 PC 端 */
static void udp_send_sample(const icm_sample_t *s)
{
    if (!s_got_ip || udp_fd < 0) return;
    int64_t now = esp_timer_get_time();
    if (t0_us == 0) t0_us = now;             /* 首包对零 */
    imu_raw_pkt_t p = { .magic = IMU_RAW_MAGIC, .seq = pkt_seq++,
                        .t_us = (uint64_t)(now - t0_us) };
    p.v[0] = s->ax;  p.v[1] = s->ay;  p.v[2] = s->az;
    p.v[3] = s->temp;  /* ⚠ 42688 温度换算 /132.48+25 (6050 是 /340+36.53); cube_view 解算不用 v[3] */
    p.v[4] = s->gx;  p.v[5] = s->gy;  p.v[6] = s->gz;
    sendto(udp_fd, &p, sizeof(p), 0, (struct sockaddr *)&dst_addr, sizeof(dst_addr));
}

/* ============ 采样任务: INT 每响一次读一帧发一帧, 钉核1 (WiFi 协议栈在核0) ============ */
static void sample_task(void *arg)
{
    int evt;
    while (1) {
        xQueueReceive(drdy_queue, &evt, portMAX_DELAY);
        icm_sample_t s;
        icm_read_sample(&s);
        udp_send_sample(&s);
        if ((pkt_seq % 2000) == 0)
            printf("已发 %u 包 (~1kHz×30B=30KB/s)\n", pkt_seq);
    }
}

void app_main(void)
{
    printf("== ICM-42688 → ESP32-S3 → WiFi UDP(IMU2) ==\n");
    spi_init();
    if (icm_init() != 0) {
        printf("❌ 初始化失败: WHO_AM_I 不对/接线问题, 见文档 §5 排错速查\n");
        return;
    }
    printf("✅ ICM-42688 就绪: ±8g/±2000dps @1kHz, INT 已路由\n");
    int_init();
    wifi_init();
    udp_open();
    xTaskCreatePinnedToCore(sample_task, "sample", 4096, NULL, 5, NULL, 1);
}

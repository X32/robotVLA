/* main.c —— ESP32-S3 + ICM-42688 四阶段全量程序【I2C 模式版】
 * 阶段1 WHO_AM_I 探针 / 阶段2 初始化+14B突发读 / 阶段3 INT 数据就绪 / 阶段4 WiFi UDP→cube_view
 * 文档: ../ESP32接入ICM42688方案.md (接线/寄存器值来源/逐段讲解/排错速查)
 * SPI 版留档在同目录 main_spi.c; I2C↔SPI 只差总线初始化+icm_read/icm_write 三个函数
 * 只改三处再烧: WIFI_SSID / WIFI_PASS / (PC_IP 默认已是 192.168.4.12)
 * STREAM_QUAT 宏切换数据流(下方定义): 1=板端四元数积分→IMU1 角度包(44B/200Hz)
 *   0=原始流 IMU2(30B/~961样本/s 直通, cube_view 本机解算) —— 10-31 验收终态保留
 *
 * 接线(ZY-ICM42688-P, 文档 §1.3):
 *   V→3V3  G→GND  D→GPIO8(SDA)  S→GPIO9(SCL)
 *   I→GPIO4(INT)  A→GND(地址=0x68)  L→3V3(⚠ 必须! 低=进SPI逻辑,I2C就哑)  O→悬空
 */
#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
#include <arpa/inet.h>

#include <float.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_err.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "soc/gpio_struct.h"   /* 直接读 GPIO.in / GPIO.in1 全脚寄存器 */

#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

/* ============ 引脚/地址 (文档 §1.3) ============ */
#define PIN_SDA   8
#define PIN_SCL   9
#define PIN_INT   GPIO_NUM_7    /* 实测: G4孔(丝印)=GPIO11 但该脚有板载2.7kHz干扰, 已弃用;
                                  * INT 线现挪到 GPIO7 孔 (2026-10-31) */
#define ICM_ADDR  0x68              /* A→GND; 接高=0x69 */

/* ============ ICM-42688 bank0 寄存器 (文档 §2, TDK手册+PX4+finani 三方核实) ============ */
#define REG_DEVICE_CONFIG 0x11   /* 写 0x01 = 软复位 */
#define REG_INT_CONFIG    0x14   /* INT1 极性/驱动/脉冲 */
#define REG_TEMP_DATA1    0x1D   /* 14B 突发读起点: temp(2)+accel(6)+gyro(6), 全大端 */
#define REG_PWR_MGMT0     0x4E   /* bits[3:2] 陀螺模式 / [1:0] 加计模式 */
#define REG_GYRO_CONFIG0  0x4F   /* ⚠ 0x4F=Gyro / 0x50=Accel, 别抄网上 0x51 */
#define REG_ACCEL_CONFIG0 0x50
#define REG_INT_CONFIG1   0x64   /* ⚠ bit4 INT_ASYNC_RESET 出厂=1 必须清 0 */
#define REG_INT_SOURCE0   0x65   /* 写 0x08 = DRDY 路由到 INT1 */
#define REG_INT_STATUS    0x2D   /* 读它=清锁存中断 (latched 模式的"归零键") */
#define REG_WHO_AM_I      0x75

#define WHOAMI_ICM42688 0x47     /* ⚠ 0x49 是 ICM-42686, 不是 42688 */
#define WHOAMI_ICM42605 0x42     /* 同门兄弟, 寄存器兼容; 实测本模块报的就是 0x42 */

#define ODR_1KHZ     0x06        /* bits[3:0]: 0x01=32k 0x02=16k 0x03=8k 0x06=1k */
#define ACCEL_FS_8G  0x01        /* bits[7:5]: ±8g → 4096 LSB/g (与 cube_view 常量同款) */
#define GYRO_FS_2000 0x00        /* bits[7:5]: ±2000dps → 16.4 LSB/dps (同款) */

/* ============ WiFi/UDP 目标 (阶段4; 烧录前必改) ============ */
#define WIFI_SSID "YOUR_WIFI_SSID"
#define WIFI_PASS "YOUR_WIFI_PASS"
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

/* ---- 流模式总开关 ----
 * 1 = 板端 Mahony 四元数积分, 发 IMU1 角度包(带宽 30→3KB/s, cube_view 免校准直接显示)
 * 0 = 原始 IMU2 流(调试/对照用, 一个宏切回) */
#define STREAM_QUAT 1

/* ---- IMU1 角度包: 与 cube_view.c struct imu_pkt 逐字节一致(44B) ----
 * 内容为标准 ZYX 欧拉角 deg —— 与 attitude.c phi/the/psi 同参数化
 * (由 cube_view cal_finish 起步角公式互逆核实, 见下方解算节注释) */
#define IMU_PKT_MAGIC 0x31554D49u /* "IMU1" */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    uint64_t t_us;
    float    roll, pitch, yaw;    /* deg, 标准 ZYX */
    float    gx, gy, gz;          /* dps, 已扣零偏 */
    float    temp_c;
} imu_pkt_t;                      /* 44B 小端直发 (ESP32 与 x86/ARM 同小端) */
_Static_assert(sizeof(imu_pkt_t) == 44, "imu_pkt_t 必须 44 字节");

typedef struct {
    int16_t temp, ax, ay, az, gx, gy, gz;
} icm_sample_t;

/* ============ I2C (文档 §3.5; i2c_master = v6 唯一保留的 I2C API, legacy i2c.h 已删) ============ */
static i2c_master_dev_handle_t icm;
static i2c_master_bus_handle_t i2c_bus;

static void i2c_bus_init(void)
{
    i2c_master_bus_config_t buscfg = {
        .i2c_port  = 0,
        .sda_io_num = PIN_SDA,
        .scl_io_num = PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   /* 模块一般自带 2.2k 上拉, 内部上拉兜底 */
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&buscfg, &i2c_bus));

    i2c_device_config_t devcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = ICM_ADDR,
        .scl_speed_hz    = 400 * 1000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &devcfg, &icm));
}

/* 总线扫描: init 失败时用, 看 IC 到底应答在哪个地址 (无应答=接线/供电/CS 模式问题) */
static void i2c_scan(i2c_master_bus_handle_t bus)
{
    printf("I2C 扫描 0x08~0x77: ");
    int found = 0;
    for (int a = 0x08; a <= 0x77; a++)
        if (i2c_master_probe(bus, a, -1) == ESP_OK) {
            printf("0x%02X ", a);
            found++;
        }
    printf(found ? "\n" : "→ 全无应答 (查 4 根线/供电/L 脚)\n");
}

/* ============ 诊断 (init 失败时用): 模块供电/线路探测 + 接线矩阵探针 ============ */
/* 裸线电平: 上/下拉全关读一次, 再开下拉读一次
 * 真被上拉顶住的线 = 1/1; 悬空线 = 1/0 或 0/0 (下拉一开就塌); 被拉死 = 0/0 */
static void raw_line_probe(void)
{
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << PIN_SDA) | (1ULL << PIN_SCL) | (1ULL << PIN_INT),
        .mode = GPIO_MODE_INPUT,
    };
    gpio_config(&in);
    vTaskDelay(pdMS_TO_TICKS(5));
    int raw[3] = { gpio_get_level(PIN_SDA), gpio_get_level(PIN_SCL), gpio_get_level(PIN_INT) };

    gpio_config_t pd = in;
    pd.pull_down_en = true;
    gpio_config(&pd);
    vTaskDelay(pdMS_TO_TICKS(5));
    int pdv[3] = { gpio_get_level(PIN_SDA), gpio_get_level(PIN_SCL), gpio_get_level(PIN_INT) };

    gpio_config_t pu = in;
    pu.pull_up_en = true;
    gpio_config(&pu);
    vTaskDelay(pdMS_TO_TICKS(5));
    int puv[3] = { gpio_get_level(PIN_SDA), gpio_get_level(PIN_SCL), gpio_get_level(PIN_INT) };

    printf("裸线电平(裸/下拉/上拉): SDA=%d/%d/%d SCL=%d/%d/%d INT=%d/%d/%d\n",
           raw[0], pdv[0], puv[0], raw[1], pdv[1], puv[1], raw[2], pdv[2], puv[2]);
    printf("  判读: 上拉轮读1=线悬空(没通); 读0=真被拉死(对地短路/芯片死锁拉住)\n");
}

/* 矩阵探针: 0x68/0x69 × {正常线序, SDA/SCL 对调} × {400k, 100k}
 * 返回 1 = 某配置有应答 (按打印的配置改); 0 = 全灭 → CS 模式锁存/供电问题 */
static int i2c_matrix_diag(void)
{
    static const struct { int sda, scl, khz; } cfgs[] = {
        { PIN_SDA, PIN_SCL, 400 }, { PIN_SDA, PIN_SCL, 100 },
        { PIN_SCL, PIN_SDA, 400 }, { PIN_SCL, PIN_SDA, 100 },
    };
    for (unsigned i = 0; i < sizeof(cfgs) / sizeof(cfgs[0]); i++) {
        i2c_master_bus_config_t bc = {
            .i2c_port  = 0,
            .sda_io_num = cfgs[i].sda,
            .scl_io_num = cfgs[i].scl,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        i2c_master_bus_handle_t b;
        if (i2c_new_master_bus(&bc, &b) != ESP_OK) continue;
        int hit = 0;
        for (int a = 0x68; a <= 0x69; a++) {
            if (i2c_master_probe(b, a, -1) == ESP_OK) {
                printf("🎯 有应答! SDA=GPIO%d SCL=GPIO%d %dkHz 地址=0x%02X\n",
                       cfgs[i].sda, cfgs[i].scl, cfgs[i].khz, a);
                hit = 1;
                /* 稳定性量化: 单次 ACK 可能是浮空 CS 的抽风, 统计才算数 */
                int ack = 0, rd_ok = 0;
                uint8_t id = 0;
                for (int t = 0; t < 20; t++)
                    if (i2c_master_probe(b, a, -1) == ESP_OK) ack++;
                i2c_device_config_t dc = {
                    .dev_addr_length = I2C_ADDR_BIT_LEN_7,
                    .device_address  = a,
                    .scl_speed_hz    = cfgs[i].khz * 1000,
                };
                i2c_master_dev_handle_t d;
                i2c_master_bus_add_device(b, &dc, &d);
                for (int t = 0; t < 10; t++) {
                    uint8_t reg = REG_WHO_AM_I;
                    if (i2c_master_transmit_receive(d, &reg, 1, &id, 1, -1) == ESP_OK) rd_ok++;
                }
                printf("   稳定性: 地址ACK %d/20, WHO_AM_I完整读 %d/10 (末次id=0x%02X)\n",
                       ack, rd_ok, id);
                i2c_master_bus_rm_device(d);
            }
        }
        i2c_del_master_bus(b);
        if (hit) return 1;
    }
    printf("矩阵探针 4 配置全灭 → 优先怀疑 CS(L脚) 未在上电时为高 / 模块供电\n");
    return 0;
}

/* 读寄存器: 写寄存器地址 + 重复起始 + 连读 n 字节 */
static int icm_read(uint8_t reg, uint8_t *out, int n)
{
    return (i2c_master_transmit_receive(icm, &reg, 1, out, n, -1) == ESP_OK) ? 0 : -1;
}

static int icm_write(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return (i2c_master_transmit(icm, b, 2, -1) == ESP_OK) ? 0 : -1;
}

/* ============ 初始化序列 + 14B 突发读 (文档 §3.2/§3.3) ============ */
static int icm_init(void)
{
    /* 先裸探 WHO_AM_I(不复位): 上电即默认态, 无需复位。
     * ⚠ 实测教训: CS(L) 浮空时软复位会按 CS 重新锁存接口模式 → 芯片从 I2C 消失 */
    uint8_t id = 0;
    if (icm_read(REG_WHO_AM_I, &id, 1) != 0) {
        icm_write(REG_DEVICE_CONFIG, 0x01);  /* 软复位兜底, 全寄存器回默认 */
        vTaskDelay(pdMS_TO_TICKS(10));       /* 手册 ≥1ms, 取 10ms 稳 */
        if (icm_read(REG_WHO_AM_I, &id, 1) != 0) return -1;
    }
    if (id == WHOAMI_ICM42688) {
        printf("芯片: ICM-42688 (WHO_AM_I=0x47)\n");
    } else if (id == WHOAMI_ICM42605) {
        printf("⚠ 芯片报 0x42 = ICM-42605 家族 (非 42688/0x47); 寄存器同族兼容, 照常跑\n");
    } else {
        printf("❌ 未知芯片 WHO_AM_I=0x%02X (0x47=42688 / 0x42=42605)\n", id);
        return -1;
    }

    icm_write(REG_INT_CONFIG1, 0x00);    /* ⚠ 清 bit4 INT_ASYNC_RESET, 否则 INT 脚行为异常 */
    icm_write(REG_PWR_MGMT0, 0x0F);      /* 加计+陀螺 双低噪声(LN); ⚠ 写后 200µs 内别碰其它寄存器 */
    vTaskDelay(pdMS_TO_TICKS(1));
    icm_write(REG_ACCEL_CONFIG0, (ACCEL_FS_8G  << 5) | ODR_1KHZ);  /* ±8g @1kHz */
    icm_write(REG_GYRO_CONFIG0,  (GYRO_FS_2000 << 5) | ODR_1KHZ);  /* ±2000dps @1kHz */

    icm_write(REG_INT_CONFIG, 0x0C);     /* INT1: 锁存+推挽+高有效 (bit3锁存: 杜邦线振铃
                                          * 会在2µs脉冲上打出假边沿(实测1脉冲2.6~10个边沿),
                                          * 锁存期间线保持高, 假边沿无从触发; 读0x2D清锁存) */
    icm_write(REG_INT_SOURCE0, 0x08);    /* UI 数据就绪(DRDY) → INT1 */
    return 0;
}

/* 14 字节突发读: 全大端 int16, 拼装手法与 imu_cotrol/attitude.c mpu_read_imu() 逐行同款 */
static uint8_t burst[14];
static void icm_read_sample(icm_sample_t *s)
{
    if (icm_read(REG_TEMP_DATA1, burst, 14) != 0) return;  /* 偶发总线错误丢这一帧即可 */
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
static volatile uint32_t s_isr_cnt;          /* ISR 触发计数 (测真实 DRDY 频率) */

static void IRAM_ATTR drdy_isr(void *arg)    /* ISR 里只投队列: 不干活不打印不读芯片 */
{
    s_isr_cnt++;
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

/* INT 信号全脚扫描: 不知道 I 线插在哪个 GPIO 时用。
 * 阶段1: 全排针脚 300ms 高速 OR 累积(直接读寄存器, µs 脉冲也漏不掉)
 * 阶段2: 对见高的脚数跳变 —— DRDY@1kHz 会狂跳, 静高脚(I2C上拉/strapping)不跳 */
static void int_pin_scan(void)
{
    uint64_t mask = 0;
    for (int p = 0; p <= 48; p++) {
        /* 避开: flash/PSRAM 26-37, UART控制台 43/44, USB 19/20, 已配好的 4/8/9 */
        if ((p >= 19 && p <= 20) || (p >= 26 && p <= 37) ||
            p == 43 || p == 44 || p == PIN_INT || p == PIN_SDA || p == PIN_SCL)
            continue;
        mask |= 1ULL << p;
    }
    gpio_config_t io = { .pin_bit_mask = mask, .mode = GPIO_MODE_INPUT };
    gpio_config(&io);

    uint32_t a0 = 0, a1 = 0;
    int64_t t_end = esp_timer_get_time() + 300 * 1000;
    while (esp_timer_get_time() < t_end) {
        a0 |= GPIO.in;
        a1 |= GPIO.in1.val;
    }

    printf("全脚扫描(300ms 见过高电平的脚):");
    int cand[20], nc = 0;
    for (int p = 0; p <= 48 && nc < 20; p++) {
        int hi = (p < 32) ? ((a0 >> p) & 1) : ((a1 >> (p - 32)) & 1);
        if (hi) {
            printf(" GPIO%d", p);
            cand[nc++] = p;
        }
    }
    printf("\n");

    /* 阶段2: 逐脚数电平跳变, >10 次/100ms 的就是脉冲源 */
    for (int i = 0; i < nc; i++) {
        int p = cand[i];
        #define PIN_RD(p) (((p) < 32) ? ((GPIO.in >> (p)) & 1) \
                                      : ((GPIO.in1.val >> ((p) - 32)) & 1))
        int prev = PIN_RD(p), tr = 0;
        int64_t te = esp_timer_get_time() + 100 * 1000;
        while (esp_timer_get_time() < te) {
            int cur = PIN_RD(p);
            if (cur != prev) { tr++; prev = cur; }
        }
        if (tr > 10)
            printf("🎯 GPIO%d 跳变 %d 次/100ms ≈ %dHz → INT 信号实际在这根脚上!\n",
                   p, tr, tr * 10);
    }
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
    /* ⚠ STA 默认省电模式会让射频间歇休眠, sendto 每包等唤醒 → 1kHz 流被拖到 ~600pps。
     * 流式发送必须关省电 (实测教训, 见 rate_check 三口径测速) */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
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

/* ============ 板端姿态解算 (STREAM_QUAT=1): Mahony 互补滤波 3DOF(无磁力计) ============
 * 语义与 cube_view/attitude.c 全对齐: 世界 Z 天顶(平放 az=+1g), 机体 X红Y绿Z蓝,
 * 输出标准 ZYX 欧拉 —— 即 cube_view cal_finish 起步角公式 (phi=atan2(ay,az),
 * theta=atan2(-ax,√)) 所属的参数化, IMU1 路径直接显示零适配。
 * 同款三件套: 静止校准(零偏+起步角+运动重采)、运动门控(模长迟滞+角速度门)、
 * dt 保护(超窗跳积分不跳输出)。代价: yaw 无磁力计参照会慢漂(~1°/min 量级)。 */
#define Q_KP       2.0f
#define Q_KI       0.01f
#define Q_I_MAX    0.15f             /* rad/s 积分钳位 */
#define Q_GATE_ON  0.08f             /* |‖a‖-1|<0.08g 且 |w|<150dps 才信加速度 */
#define Q_GATE_OFF 0.15f             /* 迟滞关门阈值 (cube_view GATE_* 同款) */
#define Q_GATE_W   150.0f
#define Q_OUT_DIV  5                 /* 1kHz 融合 ÷5 = 200Hz 输出 */
#define QUAT_CAL_N 1500              /* 静止窗样本数 ≈1.5s (cube_view CAL_N 同值) */

static float q_w = 1.0f, q_x, q_y, q_z;          /* body→world, 校准后起步 */
static float q_ix, q_iy, q_iz;                   /* 加计误差积分(Ki 路径, 已钳位) */
static float gbias[3];                           /* dps, 校准所得零偏 */
static int   q_gate_on = 1;
static uint32_t q_outdiv;
static int64_t  s_prev_sample_us;

/* 一步融合: a 单位 g, w 单位 dps(未扣零偏), dt_us=距上个新样本的微秒 */
static void quat_step(float ax, float ay, float az,
                      float wx, float wy, float wz, int64_t dt_us)
{
    wx -= gbias[0]; wy -= gbias[1]; wz -= gbias[2];
    if (dt_us < 100 || dt_us > 10000) return;    /* 异常时间窗: 只跳积分不跳输出 */
    float dt = dt_us * 1e-6f;
    /* 运动门控: 挥动/震动时只信陀螺, 双门限+迟滞 (GATE_G/HYST/W 同款) */
    float am = sqrtf(ax*ax + ay*ay + az*az);
    float wm = sqrtf(wx*wx + wy*wy + wz*wz);
    float ad = fabsf(am - 1.0f);
    if (!q_gate_on && ad < Q_GATE_ON && wm < Q_GATE_W) q_gate_on = 1;
    else if (q_gate_on && (ad > Q_GATE_OFF || wm > Q_GATE_W)) q_gate_on = 0;
    float gx = wx * 0.017453293f, gy = wy * 0.017453293f, gz = wz * 0.017453293f;
    if (q_gate_on && am > 1e-4f) {
        float inv = 1.0f / am;
        ax *= inv; ay *= inv; az *= inv;
        /* 预测重力方向 v = R^T·ẑ (体坐标), 误差 = a×v (标准 Mahony 无磁力计形式) */
        float vx = 2*(q_x*q_z - q_w*q_y);
        float vy = 2*(q_w*q_x + q_y*q_z);
        float vz = q_w*q_w - q_x*q_x - q_y*q_y + q_z*q_z;
        float ex = ay*vz - az*vy;
        float ey = az*vx - ax*vz;
        float ez = ax*vy - ay*vx;
        q_ix += Q_KI*ex*dt; q_iy += Q_KI*ey*dt; q_iz += Q_KI*ez*dt;
        if (q_ix >  Q_I_MAX) q_ix =  Q_I_MAX; else if (q_ix < -Q_I_MAX) q_ix = -Q_I_MAX;
        if (q_iy >  Q_I_MAX) q_iy =  Q_I_MAX; else if (q_iy < -Q_I_MAX) q_iy = -Q_I_MAX;
        if (q_iz >  Q_I_MAX) q_iz =  Q_I_MAX; else if (q_iz < -Q_I_MAX) q_iz = -Q_I_MAX;
        gx += Q_KP*ex + q_ix; gy += Q_KP*ey + q_iy; gz += Q_KP*ez + q_iz;
    }
    /* q̇ = ½·q⊗(0,ω): 一阶欧拉 + 归一化 */
    float h = 0.5f * dt, ow = q_w, ox = q_x, oy = q_y, oz = q_z, ninv;
    q_w += h*(-ox*gx - oy*gy - oz*gz);
    q_x += h*( ow*gx + oy*gz - oz*gy);
    q_y += h*( ow*gy - ox*gz + oz*gx);
    q_z += h*( ow*gz + ox*gy - oy*gx);
    ninv = 1.0f / sqrtf(q_w*q_w + q_x*q_x + q_y*q_y + q_z*q_z);
    q_w *= ninv; q_x *= ninv; q_y *= ninv; q_z *= ninv;
}

/* 标准 ZYX 提取 (与 attitude.c phi/the/psi 同参数化) */
static void quat_euler(float *roll, float *pitch, float *yaw)
{
    float sr = 2*(q_w*q_x + q_y*q_z), cr = 1 - 2*(q_x*q_x + q_y*q_y);
    float sp = 2*(q_w*q_y - q_z*q_x);
    float sy = 2*(q_w*q_z + q_x*q_y), cy = 1 - 2*(q_y*q_y + q_z*q_z);
    if (sp > 1.0f) sp = 1.0f; else if (sp < -1.0f) sp = -1.0f;
    *roll  = atan2f(sr, cr) * 57.29578f;
    *pitch = asinf(sp)      * 57.29578f;
    *yaw   = atan2f(sy, cy) * 57.29578f;
}

/* 上电静止校准: 陀螺零偏 + 重力起步角(ψ=0)。语义同 cube_view 校准窗(含运动重采) */
static void quat_bias_calibrate(void)
{
    for (int t = 1; ; t++) {
        printf("姿态校准[%d]: 保持板子静止 ~1.6s ...\n", t);
        float wsum[3] = {0}, asum[3] = {0}, amin[3], amax[3];
        float wmin = 1e9f, wmax = -1e9f;
        uint8_t prev[14];
        int n = 0;
        for (int k = 0; k < 3; k++) { amin[k] = FLT_MAX; amax[k] = -FLT_MAX; }
        icm_read(REG_TEMP_DATA1, prev, 14);
        int64_t t_dead = esp_timer_get_time() + 4000 * 1000;   /* 单窗 4s 兜底 */
        while (n < QUAT_CAL_N && esp_timer_get_time() < t_dead) {
            if (icm_read(REG_TEMP_DATA1, burst, 14) != 0) continue;
            if (memcmp(burst, prev, 14) == 0) continue;
            memcpy(prev, burst, 14);
            float w[3] = { (int16_t)((burst[8] <<8)|burst[9] ) / 16.4f,
                           (int16_t)((burst[10]<<8)|burst[11]) / 16.4f,
                           (int16_t)((burst[12]<<8)|burst[13]) / 16.4f };
            float a[3] = { (int16_t)((burst[2] <<8)|burst[3] ) / 4096.0f,
                           (int16_t)((burst[4] <<8)|burst[5] ) / 4096.0f,
                           (int16_t)((burst[6] <<8)|burst[7] ) / 4096.0f };
            float wn = sqrtf(w[0]*w[0] + w[1]*w[1] + w[2]*w[2]);
            if (wn < wmin) wmin = wn;
            if (wn > wmax) wmax = wn;
            for (int k = 0; k < 3; k++) {
                wsum[k] += w[k]; asum[k] += a[k];
                if (a[k] < amin[k]) amin[k] = a[k];
                if (a[k] > amax[k]) amax[k] = a[k];
            }
            if (n < 6)   /* 诊断: 前 6 个接受帧的原始字节 */
                printf("  帧%d: %02X%02X %02X%02X %02X%02X %02X%02X %02X%02X %02X%02X %02X%02X\n",
                       n, burst[0],burst[1],burst[2],burst[3],burst[4],burst[5],
                       burst[6],burst[7],burst[8],burst[9],burst[10],burst[11],
                       burst[12],burst[13]);
            n++;
        }
        if (n < QUAT_CAL_N) {
            printf("❌ 校准超时(样本 %d/%d), 跳过校准直接运行\n", n, QUAT_CAL_N);
            return;
        }
        int still = (wmax - wmin) < 5.0f;
        for (int k = 0; k < 3; k++)
            if (amax[k] - amin[k] >= 0.10f) still = 0;
        if (still) {
            for (int k = 0; k < 3; k++) gbias[k] = wsum[k] / n;
            float am[3] = { asum[0]/n, asum[1]/n, asum[2]/n };
            float r0 = atan2f(am[1], am[2]);                    /* cube_view 同公式 */
            float t0 = atan2f(-am[0], sqrtf(am[1]*am[1] + am[2]*am[2]));
            float sr = sinf(r0*0.5f), cr = cosf(r0*0.5f);
            float sp2 = sinf(t0*0.5f), cp = cosf(t0*0.5f);
            q_w = cp*cr; q_x = cp*sr; q_y = cr*sp2; q_z = -sp2*sr;   /* ZYX, ψ=0 */
            q_ix = q_iy = q_iz = 0;
            printf("✅ 校准完成: 零偏(%.2f,%.2f,%.2f)dps 起步角 roll=%.1f° pitch=%.1f°\n",
                   gbias[0], gbias[1], gbias[2], r0*57.29578f, t0*57.29578f);
            return;
        }
        printf("校准窗检测到运动: Δw=%.2fdps Δa=(%.3f,%.3f,%.3f)g 均值a=(%.3f,%.3f,%.3f), 重采\n",
               wmax - wmin, amax[0]-amin[0], amax[1]-amin[1], amax[2]-amin[2],
               asum[0]/n, asum[1]/n, asum[2]/n);
        if (t >= 10) {
            printf("⚠ 连续 10 窗有运动, 跳过校准直接运行(零偏未校, 精度受限)\n");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/* ============ 生产者/消费者 (2026-10-31 定案架构) ============
 * 这颗 WHO_AM_I=0x42 的 INT1 唤不醒: 16种 INT_CONFIG×INT_SOURCE0 组合全静默,
 * 弃中断。改"轮询+变化检测": 数据每 1/ODR=1ms 才更新, 连读比对即无漏检
 * (实测 200/200 全检出)。sendto 从采样路径剥离, WiFi 卡顿由环形缓冲吸收。 */
#define RING_N 256                            /* 256 深 ≈ 吸收 256ms WiFi 卡顿 */
#define RING_M (RING_N - 1)
#if STREAM_QUAT
typedef imu_pkt_t ring_pkt_t;      /* 环里装姿态包 44B */
#else
typedef imu_raw_pkt_t ring_pkt_t;  /* 环里装原始包 30B (10-31 终态) */
#endif
static ring_pkt_t ring[RING_N];
static volatile uint32_t ring_head, ring_tail;
static volatile uint32_t s_polls, s_drops, s_sends;

static volatile uint32_t s_i2c_fails;
static void sample_task(void *arg)    /* 生产者: 钉核1, 只读I2C→比对→时间戳→入环 */
{
    uint8_t prev[14];
    while (!s_got_ip) vTaskDelay(pdMS_TO_TICKS(5));
    icm_read(REG_TEMP_DATA1, prev, 14);
    t0_us = 0;
    uint32_t p0 = 0, f0 = 0, h0 = 0;
    int64_t w0 = esp_timer_get_time();
    while (1) {
        s_polls++;
        if (esp_timer_get_time() - w0 >= 2 * 1000 * 1000) {   /* 2s 窗口自报状态 */
#if STREAM_QUAT
            printf("生产者: 轮询%.0fHz 融合输出%.0fHz I2C失败%" PRIu32 "\n",
#else
            printf("生产者: 轮询%.0fHz 检出%.0fHz I2C失败%" PRIu32 "\n",
#endif
                   (double)(s_polls - p0) * 1e6 / (esp_timer_get_time() - w0),
                   (double)(pkt_seq - h0) * 1e6 / (esp_timer_get_time() - w0),
                   s_i2c_fails - f0);
            p0 = s_polls; h0 = pkt_seq; f0 = s_i2c_fails;
            w0 = esp_timer_get_time();
        }
        if (icm_read(REG_TEMP_DATA1, burst, 14) != 0) { s_i2c_fails++; continue; }
        if (memcmp(burst, prev, 14) == 0) continue;  /* 数据未更新: 不是新样本 */
        memcpy(prev, burst, 14);
        int64_t now = esp_timer_get_time();
        if (t0_us == 0) t0_us = now;                /* 首包对零 */
#if STREAM_QUAT
        {   /* 每个新样本跑 1kHz 融合; 每 5 个样本出 1 个 IMU1 姿态包(200Hz) */
            float axv = (int16_t)((burst[2] <<8)|burst[3] ) / 4096.0f;
            float ayv = (int16_t)((burst[4] <<8)|burst[5] ) / 4096.0f;
            float azv = (int16_t)((burst[6] <<8)|burst[7] ) / 4096.0f;
            float wxv = (int16_t)((burst[8] <<8)|burst[9] ) / 16.4f;
            float wyv = (int16_t)((burst[10]<<8)|burst[11]) / 16.4f;
            float wzv = (int16_t)((burst[12]<<8)|burst[13]) / 16.4f;
            int64_t dt = s_prev_sample_us ? now - s_prev_sample_us : 1000;
            s_prev_sample_us = now;
            quat_step(axv, ayv, azv, wxv, wyv, wzv, dt);
            if (++q_outdiv >= Q_OUT_DIV) {
                q_outdiv = 0;
                ring_pkt_t *p = &ring[ring_head];
                p->magic = IMU_PKT_MAGIC;
                p->seq   = pkt_seq++;
                p->t_us  = (uint64_t)(now - t0_us);
                {   /* packed 成员不能取址: 先算局部再赋值 */
                    float fr, fp, fy;
                    quat_euler(&fr, &fp, &fy);
                    p->roll = fr; p->pitch = fp; p->yaw = fy;
                }
                p->gx = wxv - gbias[0]; p->gy = wyv - gbias[1]; p->gz = wzv - gbias[2];
                p->temp_c = (int16_t)((burst[0]<<8)|burst[1]) / 132.48f + 25.0f;
                ring_head = (ring_head + 1) & RING_M;
                if (ring_head == ring_tail) {           /* 环满: 丢最旧, seq 跳变可见 */
                    ring_tail = (ring_tail + 1) & RING_M;
                    s_drops++;
                }
            }
        }
#else
        {
        imu_raw_pkt_t *p = &ring[ring_head];
        p->magic = IMU_RAW_MAGIC;
        p->seq   = pkt_seq++;
        p->t_us  = (uint64_t)(now - t0_us);
        p->v[0] = (int16_t)((burst[2]  << 8) | burst[3]);   /* ax */
        p->v[1] = (int16_t)((burst[4]  << 8) | burst[5]);   /* ay */
        p->v[2] = (int16_t)((burst[6]  << 8) | burst[7]);   /* az */
        p->v[3] = (int16_t)((burst[0]  << 8) | burst[1]);   /* temp (/132.48+25) */
        p->v[4] = (int16_t)((burst[8]  << 8) | burst[9]);   /* gx */
        p->v[5] = (int16_t)((burst[10] << 8) | burst[11]);  /* gy */
        p->v[6] = (int16_t)((burst[12] << 8) | burst[13]);  /* gz */
        ring_head = (ring_head + 1) & RING_M;
        if (ring_head == ring_tail) {               /* 环满: 丢最旧, seq 跳变 PC 端可见 */
            ring_tail = (ring_tail + 1) & RING_M;
            s_drops++;
        }
        }
#endif
    }
}

static void tx_task(void *arg)         /* 消费者: 攒批发送。
        * 实测 WiFi 小包吞吐墙≈700pps(单包 sendto ~1.4ms, 钉核/lwIP亲和都绕不开,
        * 是无线侧物理限制), 批量后报文率远离墙; 凑不满到期也强制发 */
#if STREAM_QUAT
#define BATCH_N 4                      /* 4×44B=176B/报文, 200Hz→~50报文/s */
#define BATCH_TIMEOUT_US 25000
#else
#define BATCH_N 16                     /* 16×30B=480B/报文, ~1kHz→~103报文/s */
#define BATCH_TIMEOUT_US 8000
#endif
{
    uint8_t buf[BATCH_N * sizeof(ring_pkt_t)];
    int n = 0;
    int64_t t_first = 0;
    uint32_t polls0 = 0, drops0 = 0, sends0 = 0, dg0 = 0, dg = 0;
    int64_t win_t0 = esp_timer_get_time();
    while (1) {
        if (ring_tail != ring_head && n < BATCH_N) {       /* 有货且批未满: 攒批 */
            if (n == 0) t_first = esp_timer_get_time();
            memcpy(&buf[n * sizeof(ring_pkt_t)], &ring[ring_tail],
                   sizeof(ring_pkt_t));
            ring_tail = (ring_tail + 1) & RING_M;
            n++;
            s_sends++;
        } else if (n > 0 && (n == BATCH_N ||
                    esp_timer_get_time() - t_first >= BATCH_TIMEOUT_US)) {
            sendto(udp_fd, buf, n * (int)sizeof(ring_pkt_t), 0,
                   (struct sockaddr *)&dst_addr, sizeof(dst_addr));
            dg++;
            n = 0;
        } else {                                            /* 无货且无半批: 等待 */
            vTaskDelay(pdMS_TO_TICKS(1));
        }
        if (s_sends - sends0 >= 2000) {
            int64_t win_us = esp_timer_get_time() - win_t0;
            printf("发送 %.0fHz | 报文 %.0f/s | 轮询 %.0fHz | 环溢出丢样 %" PRIu32 "\n",
                   (double)(s_sends - sends0) * 1e6 / win_us,
                   (double)(dg - dg0) * 1e6 / win_us,
                   (double)(s_polls - polls0) * 1e6 / win_us, s_drops - drops0);
            sends0 = s_sends; polls0 = s_polls; drops0 = s_drops; dg0 = dg;
            win_t0 = esp_timer_get_time();
        }
    }
}

void app_main(void)
{
#if STREAM_QUAT
    printf("== ICM-42688 → ESP32-S3(I2C) → WiFi UDP(IMU1 板端四元数姿态) ==\n");
#else
    printf("== ICM-42688 → ESP32-S3(I2C) → WiFi UDP(IMU2 原始流) ==\n");
#endif
    i2c_bus_init();
    if (icm_init() != 0) {
        printf("❌ 初始化失败: 无应答→查 L(CS) 是否接 3V3; WHO_AM_I 不对→见文档 §5\n");
        i2c_scan(i2c_bus);                   /* 诊断: 芯片应答在哪个地址 / 全无应答 */
        return;
    }
    printf("✅ 就绪: ±8g/±2000dps @1kHz, 轮询+变化检测模式 (INT1 不可用已弃)\n");
    {   /* ODR 自检: 数据每 1/ODR 才更新, 连读比对数变化 → 真实输出率 */
        uint8_t prev[14], cur[14];
        int changes = 0, reads = 0, fails = 0;
        icm_read(REG_TEMP_DATA1, prev, 14);
        int64_t t0 = esp_timer_get_time();
        while (esp_timer_get_time() - t0 < 200 * 1000) {
            if (icm_read(REG_TEMP_DATA1, cur, 14) != 0) { fails++; continue; }
            reads++;
            if (memcmp(cur, prev, 14) != 0) { changes++; memcpy(prev, cur, 14); }
        }
        printf("ODR 自检: %d Hz (变化%d/200ms, 读%d次, 失败%d)\n",
               changes * 5, changes, reads, fails);
    }
#if STREAM_QUAT
    quat_bias_calibrate();   /* 板端解算: 上电静止校准(移动中自动重采, 最多10窗) */
#endif
    wifi_init();
    udp_open();
    xTaskCreatePinnedToCore(sample_task, "sample", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(tx_task,     "tx",     4096, NULL, 4, NULL, 1);
}

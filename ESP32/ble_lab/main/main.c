/* main.c —— ESP32-S3(NimBLE) ↔ 香橙派(RTL8852BE/BlueZ) BLE 协议实验
 * 文档: ../ESP32S3与香橙派BLE协议实验方案.md (阶段目标/原理/验收指纹/排错)
 * API 以本机 ESP-IDF v6.0.3 源码 examples/bluetooth/nimble/bleprph 为准 (2026-11-01 核实)
 *
 * 阶段切换: 改下面 BLE_LAB_STAGE 一个宏, idf.py build flash 即换实验
 *   1 = GAP 广播   (香橙派扫描看到我, 改 ADV_MS 做"广播间隔 vs 被发现延迟"实验)
 *   2 = GAP 扫描   (反向: 我扫周围; 香橙派 bluetoothctl advertise on 做被扫方)
 *   3 = GATT 服务  (echo 特征 + 1Hz 计数 notify: bluetoothctl 交互 + btmon 解 ATT)
 *   4 = 吞吐实验   (满速 notify 流: 香橙派 tools/ble_rx.py 测吞吐/包间隔;
 *                   改 CONN_ITVL_UNITS 做连接参数-吞吐曲线)
 *   5 = IMU 流     (复用 icm42688_stream 的 I2C 轮询采样, 30B IMU2 包走 notify;
 *                   香橙派 tools/ble2udp_bridge.py 收了转 UDP → PC cube_view 零改动)
 *
 * S3 只有 BLE 5.0 无经典蓝牙; 全程不用 WiFi → 天线共存问题天然规避
 */
#include <stdio.h>
#include <inttypes.h>
#include <stdbool.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "host/ble_gap.h"
#include "host/util/util.h"          /* ble_hs_util_ensure_addr / ble_hs_id_infer_auto */
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define BLE_LAB_STAGE 5

#define DEVICE_NAME "x32-imu-handle"   /* 2026-11-04 起: 配合 ble_dongle 接收器区分角色
                                        * (香橙派侧旧工具 ble_rx/ble2udp/ble_watch 若再用需同步改 DEV_NAME) */

/* ---- 阶段1: 广播间隔 (单位 ms; 协议单位 0.625ms, 换算在代码里) ---- */
#ifndef ADV_MS
#define ADV_MS 100               /* 实验 A: 依次改 20 / 100 / 1000 烧录对比被发现延迟 */
#endif

/* ---- 阶段3/4/5: 自定义服务/特征 UUID (128bit)
 * 串显形: 11223344-5566-7788-99AA-BBCCDDEE00XX  (XX=01 服务/02 echo/03 流)
 * ⚠ 实测教训(2026-11-01, 香橙派 dump GATT 确认): BLE_UUID128_INIT 的 val[] 是
 * 【串显的逆序】(val[0]=串显最右字节, 即小端)——按串显从左到右直读写就反了 ---- */
#define SVC_UUID        0x01
#define CHR_ECHO_UUID   0x02
#define CHR_STREAM_UUID 0x03
#define UUID128_INIT_XX(xx) \
    BLE_UUID128_INIT(xx, 0x00, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA, 0x99, \
                           0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11)

/* ---- 阶段4: 连接参数与吞吐 ---- */
#define CONN_ITVL_UNITS 12       /* 连接间隔, 单位 1.25ms; 12=15ms。实验: 6/12/24/40 */
#define THROUGHPUT_PAYLOAD 244   /* MTU247 时单条 notify 最大载荷 (247-3) */
#define PHY_2M_EN         1      /* LE 2M PHY 实验开关: 1=连接后请求 2M 空口 */

/* ---- 阶段5: IMU (接线/寄存器/坑全部继承 icm42688_stream, 见其文档) ---- */
#define PIN_SDA   8
#define PIN_SCL   9
#define ICM_ADDR  0x68
#define REG_TEMP_DATA1   0x1D    /* 14B 突发读起点: temp+accel+gyro, 全大端 */
#define REG_PWR_MGMT0    0x4E
#define REG_GYRO_CONFIG0 0x4F
#define REG_ACCEL_CONFIG0 0x50
#define REG_INT_CONFIG1  0x64    /* bit4 出厂=1 必须清 0 */
#define REG_WHO_AM_I     0x75
#define ODR_1KHZ     0x06
#define ACCEL_FS_8G  0x01
#define GYRO_FS_2000 0x00
#define BATCH_N     8           /* 批量版: 每条 notify 装的样本数, 8×30=240B≤244B载荷
                                 * (突破 128条/s 天花板 → ~1000样本/s, 见下方消费者 v2) */

/* ===================== 通用状态 ===================== */
void ble_store_config_init(void);              /* NimBLE store 模块, 手动原型同 bleprph 例程 */
static int gap_event(struct ble_gap_event *event, void *arg);

static uint8_t own_addr_type;
static int conn_handle = BLE_HS_CONN_HANDLE_NONE;   /* 单连接假设(实验足够) */
static uint16_t echo_val_handle, stream_val_handle;
/* 对端是否已写 CCCD 订阅 notify。NimBLE 的 ble_gatts_notify_custom() 不检查订阅,
 * 连接一建立就推流会: ①违反 ATT 语义 ②把 GATT 服务发现/ATT 响应挤到超时
 * (2026-11-01 关日志提速后实测, 见 BLE 文档 §4.1) */
static volatile bool stream_subscribed;

/* ===================== GATT: 服务表 (阶段3/4/5) ===================== */
#define MAYBE_UNUSED __attribute__((unused))

static const ble_uuid128_t svc_uuid   MAYBE_UNUSED = UUID128_INIT_XX(SVC_UUID);
static const ble_uuid128_t echo_uuid  MAYBE_UNUSED = UUID128_INIT_XX(CHR_ECHO_UUID);
static const ble_uuid128_t str_uuid   MAYBE_UNUSED = UUID128_INIT_XX(CHR_STREAM_UUID);

static uint8_t echo_buf[128] MAYBE_UNUSED;   /* 阶段3: 写啥存啥, 读原样吐回 */
static uint16_t echo_len MAYBE_UNUSED;

static int chr_access(uint16_t conn, uint16_t attr,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        if (attr == echo_val_handle)
            return os_mbuf_append(ctxt->om, echo_buf, echo_len) == 0
                   ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        return 0;                       /* 流特征: 读返回空 */

    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        if (attr == echo_val_handle) {
            echo_len = OS_MBUF_PKTLEN(ctxt->om);
            if (echo_len > sizeof(echo_buf)) echo_len = sizeof(echo_buf);
            ble_hs_mbuf_to_flat(ctxt->om, echo_buf, echo_len, NULL);
            printf("[GATT] echo 写入 %u 字节\n", echo_len);
        }
        return 0;
    default:
        return 0;
    }
}

static const struct ble_gatt_svc_def gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &echo_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE,
                .val_handle = &echo_val_handle,
            },
            {
                .uuid = &str_uuid.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &stream_val_handle,
            },
            { 0 },
        },
    },
    { 0 },
};

static void MAYBE_UNUSED gatt_init(void)
{
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(gatt_svcs);
    assert(rc == 0);
    rc = ble_gatts_add_svcs(gatt_svcs);
    assert(rc == 0);
}

/* ===================== notify 推送小工具 (阶段3/4/5 共用) ===================== */
/* 返回 0=已推; BLE_HS_ENOTCONN=没连接; BLE_HS_EREJECT=对端未订阅(CCC 未写) */
static int MAYBE_UNUSED notify_send(const void *data, uint16_t len)
{
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE)
        return BLE_HS_ENOTCONN;
    if (!stream_subscribed)             /* 未订阅不发: 不占 mbuf、不挤 ATT 事务 */
        return BLE_HS_EREJECT;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (om == NULL)
        return BLE_HS_ENOMEM;
    int rc = ble_gatts_notify_custom(conn_handle, stream_val_handle, om);
    if (rc != 0)
        os_mbuf_free_chain(om);         /* 失败时自己释放, 防 mbuf 泄漏 */
    return rc;
}

/* ===================== 阶段1/3/4/5: 广播 ===================== */
static void start_advertising(void)
{
    struct ble_hs_adv_fields f = { 0 };
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;   /* BLE-only 可发现 */
    f.name = (const uint8_t *)DEVICE_NAME;
    f.name_len = strlen(DEVICE_NAME);
    f.name_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&f);
    assert(rc == 0);

    struct ble_gap_adv_params p = { 0 };
    p.conn_mode = BLE_GAP_CONN_MODE_UND;      /* 可连接非定向广播 */
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
#if BLE_LAB_STAGE >= 3
    p.itvl_min = 32;                          /* 已建服务后尽快可连 (20ms) */
    p.itvl_max = 32;
#else
    p.itvl_min = (ADV_MS * 1000) / 625;       /* 广播间隔实验变量 (协议单位 0.625ms) */
    p.itvl_max = (ADV_MS * 1000) / 625;
    printf("[ADV] 广播中 \"%s\" @ %d ms 间隔\n", DEVICE_NAME, ADV_MS);
#endif
    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &p,
                           gap_event, NULL);
    assert(rc == 0);
}

/* ===================== GAP 事件总入口 ===================== */
static int gap_event(struct ble_gap_event *event, void *arg)
{
    struct ble_gap_conn_desc desc;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            conn_handle = event->connect.conn_handle;
            stream_subscribed = false;
            ble_gap_conn_find(conn_handle, &desc);
            printf("[GAP] 已连接 conn=%d 对端=%02X:%02X:%02X:%02X:%02X:%02X "
                   "间隔=%.2fms\n", conn_handle,
                   desc.peer_id_addr.val[5], desc.peer_id_addr.val[4],
                   desc.peer_id_addr.val[3], desc.peer_id_addr.val[2],
                   desc.peer_id_addr.val[1], desc.peer_id_addr.val[0],
                   desc.conn_itvl * 1.25f);
#if BLE_LAB_STAGE >= 4
            {   /* 连接参数请求: 把间隔压到 CONN_ITVL_UNITS (实验变量) */
                struct ble_gap_upd_params u = {
                    .itvl_min = CONN_ITVL_UNITS,
                    .itvl_max = CONN_ITVL_UNITS,
                    .latency = 0,
                    .supervision_timeout = 400,   /* 4s, 单位 10ms */
                };
                ble_gap_update_params(conn_handle, &u);
            }
#endif
#if PHY_2M_EN
            {   /* LE 2M PHY: 请求空口速率翻倍(1M→2M)。
                 * 2026-11-01 裁决: 旧 128条/s "天花板"其实是 UART INFO 日志限速;
                 * 关日志后同场 A/B 为 1M 318-327 包/s vs 2M 566-579 包/s (x1.77),
                 * 两种 PHY 均受连接事件内空口时长约束。详见文档阶段 4 */
                int prc = ble_gap_set_prefered_le_phy(conn_handle,
                                                      BLE_GAP_LE_PHY_2M_MASK,
                                                      BLE_GAP_LE_PHY_2M_MASK, 0);
                printf("[PHY] 已请求 2M PHY: rc=%d\n", prc);
            }
#endif
        } else {
            printf("[GAP] 连接失败 status=%d, 重新广播\n", event->connect.status);
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        printf("[GAP] 断开 reason=%d, 重新广播\n", event->disconnect.reason);
        conn_handle = BLE_HS_CONN_HANDLE_NONE;
        stream_subscribed = false;
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == stream_val_handle) {
            stream_subscribed = event->subscribe.cur_notify;
            printf("[GATT] 对端订阅流特征: %s\n", stream_subscribed ? "开" : "关");
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        printf("[ATT] MTU 协商完成: %d 字节 (对端)\n", event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
        printf("[PHY] 协商完成: status=%d tx=%s rx=%s\n",
               event->phy_updated.status,
               event->phy_updated.tx_phy == 2 ? "2M" :
               event->phy_updated.tx_phy == 3 ? "CODED" : "1M",
               event->phy_updated.rx_phy == 2 ? "2M" :
               event->phy_updated.rx_phy == 3 ? "CODED" : "1M");
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE:
        if (!event->conn_update.status) {
            ble_gap_conn_find(event->conn_update.conn_handle, &desc);
            printf("[GAP] 连接参数已更新: 间隔=%.2fms\n", desc.conn_itvl * 1.25f);
        }
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE_REQ:         /* 对端请求改参数: 返回 0 = 接受 */
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:          /* legacy 永续广播不会到这, 保险 */
        start_advertising();
        return 0;

    /* ---------- 阶段2: 扫描事件 ---------- */
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields fl;             /* 原始报文需手动解析成字段 */
        if (ble_hs_adv_parse_fields(&fl, event->disc.data,
                                    event->disc.length_data) != 0)
            return 0;
        printf("[SCAN] %02X:%02X:%02X:%02X:%02X:%02X type=%d RSSI=%d",
               event->disc.addr.val[5], event->disc.addr.val[4],
               event->disc.addr.val[3], event->disc.addr.val[2],
               event->disc.addr.val[1], event->disc.addr.val[0],
               event->disc.addr.type, event->disc.rssi);
        if (fl.name_len > 0) {
            printf(" 名字=\"%.*s\"", fl.name_len, (char *)fl.name);
            /* 名字里含 "orange" (不区分大小写) = 香橙派在广播 */
            for (int i = 0; fl.name && (int)fl.name_len - i >= 6; i++)
                if (strncasecmp((const char *)fl.name + i, "orange", 6) == 0) {
                    printf("  ← 🎯 香橙派在广播!");
                    break;
                }
        }
        printf("\n");
        return 0;
    }

    case BLE_GAP_EVENT_DISC_COMPLETE:
        printf("[SCAN] 扫描结束 reason=%d\n", event->disc_complete.reason);
        return 0;

    default:
        return 0;
    }
}

/* ===================== 阶段2: 启动扫描 ===================== */
static void MAYBE_UNUSED start_scanning(void)
{
    struct ble_gap_disc_params p = { 0 };
    p.passive = 0;                 /* 主动扫描: 发 SCAN_REQ 要扫描响应(带名字) */
    p.filter_duplicates = 1;       /* 同地址只报一次, 输出干净 */
    int rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &p, gap_event, NULL);
    assert(rc == 0);
    printf("[SCAN] 主动扫描中... (Ctrl+] 退出 monitor; 香橙派侧先"
           " bluetoothctl advertise on)\n");
}

/* ===================== 主机同步回调: 栈就绪后开工 ===================== */
static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);            /* 自动选地址来源 */
    assert(rc == 0);
    rc = ble_hs_id_infer_auto(0, &own_addr_type);
    assert(rc == 0);

    uint8_t addr[6] = { 0 };
    ble_hs_id_copy_addr(own_addr_type, addr, NULL);
    printf("[SYNC] BLE 栈就绪, 本机地址 %02X:%02X:%02X:%02X:%02X:%02X (type=%d)\n",
           addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], own_addr_type);

#if   BLE_LAB_STAGE == 2
    start_scanning();
#else   /* 1/3/4/5 都要广播 (3+ 是可连接广播+GATT) */
    start_advertising();
#endif

#if BLE_LAB_STAGE >= 3
    /* 周期任务统一在这里起 */
#endif
}

static void on_reset(int reason)
{
    printf("[BLE] 主机栈复位 reason=%d\n", reason);
}

/* ===================== 阶段3: 1Hz 计数 notify 任务 ===================== */
#if BLE_LAB_STAGE == 3
static void notify_counter_task(void *arg)
{
    uint32_t cnt = 0;
    while (1) {
        int rc = notify_send(&cnt, sizeof(cnt));
        if (rc == 0) cnt++;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif

/* ===================== 阶段4: 满速吞吐任务 ===================== */
#if BLE_LAB_STAGE == 4
static void throughput_task(void *arg)
{
    static uint8_t pkt[THROUGHPUT_PAYLOAD];
    uint32_t seq = 0, win_cnt = 0, win_fail = 0;
    int64_t win_t0 = esp_timer_get_time();

    while (1) {
        if (conn_handle == BLE_HS_CONN_HANDLE_NONE || !stream_subscribed) {
            vTaskDelay(pdMS_TO_TICKS(20));          /* 等连接/等对端订阅 CCCD */
            continue;
        }
        uint32_t next_seq = seq + 1;                /* 仅成功入队才提交序号: 接收端 gaps 才等于真空口丢包 */
        memcpy(pkt, &next_seq, 4);                  /* 头 4B 序号, 香橙派侧算丢包/间隔 */
        int64_t t = esp_timer_get_time();
        memcpy(pkt + 4, &t, 8);                     /* +8B 时间戳 */
        int rc = notify_send(pkt, sizeof(pkt));
        if (rc == 0) {
            seq = next_seq;
            win_cnt++;
            taskYIELD();                            /* 已入队: 让 host 任务尽快发/腾 mbuf */
        } else {
            win_fail++;
            vTaskDelay(pdMS_TO_TICKS(1));           /* mbuf 满: 睡 1ms, 空转会饿死 IDLE0 触发看门狗 */
        }

        if (seq % 500 == 0) {
            int64_t now = esp_timer_get_time();
            if (now - win_t0 > 1000000) {
                printf("[TP] 发送 %.0f 包/s = %.1f KB/s (失败 %" PRIu32 ", MTU 见上方协商值)\n",
                       (double)win_cnt * 1e6 / (now - win_t0),
                       (double)win_cnt * THROUGHPUT_PAYLOAD / 1024.0 * 1e6 / (now - win_t0),
                       win_fail);
                win_cnt = win_fail = 0;
                win_t0 = now;
            }
        }
    }
}
#endif

/* ===================== 阶段5: IMU 采样(轮询+变化检测) + BLE 发送 =====================
 * 采样侧逐行继承 icm42688_stream/main/main.c (2026-10-31 定案架构):
 * INT1 在这颗 0x42 芯片上不可用 → 轮询+14B 连读比对; 环形缓冲解耦采样与发送 */
#if BLE_LAB_STAGE == 5
#include "driver/i2c_master.h"

#define IMU_RAW_MAGIC 0x32554D49u   /* "IMU2", 与 attitude.c 同款 30B 包 */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    uint64_t t_us;
    int16_t  v[7];
} imu_raw_pkt_t;
_Static_assert(sizeof(imu_raw_pkt_t) == 30, "imu_raw_pkt_t 必须 30 字节");

static i2c_master_dev_handle_t icm;
static int icm_read(uint8_t reg, uint8_t *out, int n)
{
    return i2c_master_transmit_receive(icm, &reg, 1, out, n, -1) == ESP_OK ? 0 : -1;
}
static int icm_write(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return i2c_master_transmit(icm, b, 2, -1) == ESP_OK ? 0 : -1;
}
static int imu_init(void)
{
    i2c_master_bus_config_t buscfg = {
        .i2c_port = 0, .sda_io_num = PIN_SDA, .scl_io_num = PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    ESP_ERROR_CHECK(i2c_new_master_bus(&buscfg, &bus));
    i2c_device_config_t devcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ICM_ADDR, .scl_speed_hz = 400 * 1000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &devcfg, &icm));

    uint8_t id = 0;
    if (icm_read(REG_WHO_AM_I, &id, 1) != 0) return -1;
    printf("[IMU] WHO_AM_I=0x%02X (0x47=42688 / 0x42=42605 同族兼容)\n", id);
    if (id != 0x47 && id != 0x42) return -1;

    icm_write(REG_INT_CONFIG1, 0x00);
    icm_write(REG_PWR_MGMT0, 0x0F);          /* 双 LN; 写后 200µs 内别碰别的 */
    vTaskDelay(pdMS_TO_TICKS(1));
    icm_write(REG_ACCEL_CONFIG0, (ACCEL_FS_8G  << 5) | ODR_1KHZ);
    icm_write(REG_GYRO_CONFIG0,  (GYRO_FS_2000 << 5) | ODR_1KHZ);
    return 0;
}

#define RING_N 256
#define RING_M (RING_N - 1)
static imu_raw_pkt_t ring[RING_N];
static volatile uint32_t ring_head, ring_tail, pkt_seq;

static void imu_sample_task(void *arg)   /* 生产者: 轮询+变化检测, 钉核1 */
{
    uint8_t prev[14], cur[14];
    icm_read(REG_TEMP_DATA1, prev, 14);
    int64_t t0 = 0;
    while (1) {
        if (icm_read(REG_TEMP_DATA1, cur, 14) != 0) continue;
        if (memcmp(cur, prev, 14) == 0) continue;     /* 数据未更新 */
        memcpy(prev, cur, 14);
        int64_t now = esp_timer_get_time();
        if (t0 == 0) t0 = now;
        imu_raw_pkt_t *p = &ring[ring_head];
        p->magic = IMU_RAW_MAGIC;
        p->seq   = pkt_seq++;
        p->t_us  = (uint64_t)(now - t0);
        /* 突发读序 temp,ax,ay,az,gx,gy,gz → 包序 ax,ay,az,temp,gx,gy,gz (attitude.c 同款) */
        p->v[0] = (int16_t)((cur[2]  << 8) | cur[3]);
        p->v[1] = (int16_t)((cur[4]  << 8) | cur[5]);
        p->v[2] = (int16_t)((cur[6]  << 8) | cur[7]);
        p->v[3] = (int16_t)((cur[0]  << 8) | cur[1]);
        p->v[4] = (int16_t)((cur[8]  << 8) | cur[9]);
        p->v[5] = (int16_t)((cur[10] << 8) | cur[11]);
        p->v[6] = (int16_t)((cur[12] << 8) | cur[13]);
        ring_head = (ring_head + 1) & RING_M;
        if (ring_head == ring_tail)                   /* 环满丢最旧, seq 跳变对端可见 */
            ring_tail = (ring_tail + 1) & RING_M;
    }
}

/* 消费者 v2(批量版): 每条 notify 装 BATCH_N 个样本。
 * 2026-11-01 修正: 旧"128条/s 天花板 / 30.5KB/s"实为 UART INFO 日志限速;
 * 关日志后的链路能力: 1M ≈77KB/s, 2M ≈136KB/s。本任务 8×30B @~125条/s=30KB/s
 * 由"满批且距上次≥7ms"策略定节奏(非链路极限), 链路余量充足。
 * 与 WiFi 路线批 UDP 报文(BATCH_N=16)同一思想 */
static void ble_imu_task(void *arg)
{
    static imu_raw_pkt_t batch[BATCH_N];
    const int64_t min_gap_us = 7000;     /* 条间隔≥7ms, 贴着 7.8ms 链路节奏 */
    const int64_t flush_us  = 12000;     /* 未满批也发的保活上限 */
    int64_t last_us = 0;
    uint32_t sent = 0, sent0 = 0, ntf = 0, ntf0 = 0;
    int64_t win_t0 = esp_timer_get_time();

    while (1) {
        int64_t now = esp_timer_get_time();

        /* 丢陈旧保新鲜: 积压>16(2批)就跳到最新16 ——"丢旧不丢新" */
        uint32_t backlog = (ring_head - ring_tail) & RING_M;
        if (backlog > 2 * BATCH_N)
            ring_tail = (ring_head - 2 * BATCH_N) & RING_M;

        int n = (ring_head - ring_tail) & RING_M;
        if (n > BATCH_N) n = BATCH_N;
        /* 发送时机: 满批且间隔够 / 或攒了 flush_us 还不满批(尾包保活) */
        int do_send = conn_handle != BLE_HS_CONN_HANDLE_NONE &&
                      n > 0 && now - last_us >= min_gap_us &&
                      (n == BATCH_N || now - last_us >= flush_us);
        if (do_send) {
            for (int i = 0; i < n; i++) {
                batch[i] = ring[ring_tail];
                ring_tail = (ring_tail + 1) & RING_M;
            }
            if (notify_send(batch, n * (int)sizeof(imu_raw_pkt_t)) == 0) {
                sent += n; ntf++;
                last_us = now;
            } else {
                vTaskDelay(pdMS_TO_TICKS(5));    /* 发不出去: 缓口气(数据已弃,等新批) */
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(1));
        }

        if (sent - sent0 >= 1000) {              /* ~1s 窗口自报 */
            printf("[IMU-BLE] 样本 %.0f Hz | notify %.0f 条/s | seq=%" PRIu32
                   " | 环积压=%" PRIu32 "\n",
                   (double)(sent - sent0) * 1e6 / (esp_timer_get_time() - win_t0),
                   (double)(ntf - ntf0) * 1e6 / (esp_timer_get_time() - win_t0),
                   pkt_seq, (ring_head - ring_tail) & RING_M);
            sent0 = sent; ntf0 = ntf;
            win_t0 = esp_timer_get_time();
        }
    }
}
#endif /* STAGE 5 */

/* ===================== app_main ===================== */
static void host_task(void *param)
{
    nimble_port_run();                   /* 只在 nimble_port_stop() 后返回 */
    nimble_port_freertos_deinit();
}

void app_main(void)
{
    printf("== BLE Lab 阶段 %d (NimBLE, IDF v6.0.3) ==\n", BLE_LAB_STAGE);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.reset_cb  = on_reset;
    ble_hs_cfg.sync_cb   = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_att_set_preferred_mtu(247);      /* 告诉对端我们能到 247 (需对端主动请求) */

#if BLE_LAB_STAGE >= 3
    gatt_init();
#endif
    ble_svc_gap_device_name_set(DEVICE_NAME);
    ble_store_config_init();

#if BLE_LAB_STAGE == 5
    if (imu_init() != 0) {
        printf("❌ IMU 初始化失败 (接线/诊断见 icm42688_stream 文档 §5)\n");
        return;
    }
    xTaskCreatePinnedToCore(imu_sample_task, "imu", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(ble_imu_task,   "ble", 4096, NULL, 4, NULL, 0);
#elif BLE_LAB_STAGE == 4
    xTaskCreatePinnedToCore(throughput_task, "tp", 4096, NULL, 4, NULL, 0);
#elif BLE_LAB_STAGE == 3
    xTaskCreate(notify_counter_task, "cnt", 3072, NULL, 4, NULL);
#endif

    nimble_port_freertos_init(host_task);
}

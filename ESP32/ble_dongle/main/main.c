/* main.c —— ble_dongle: ESP32-S3 NimBLE central IMU 流接收器 (2026-11-04)
 * 链路: 原板(ble_lab STAGE=5, 广播名 x32-imu-handle) --BLE notify--> 本板
 *       → UART0(921600, 纯二进制) → PC serial2udp_bridge.py → cube_view(UDP 7778)
 * 方案: ../双板BLE链路IMU透传方案_2026-11-04.md
 *
 * DONGLE_DEBUG=1 调试版: printf 里程碑 + 5s 统计, 只验证 扫描/连接/订阅/notify速率
 * DONGLE_DEBUG=0 正式版: 静默, NOTIFY_RX→StreamBuffer(32KB)→uart_tx 任务二进制透传
 *
 * 关键坑位(全部实锤, 详见方案文档表格):
 *  - blecent 本体不调 ble_gattc_exchange_mtu → 不显式调就永远 MTU23, 240B notify 收不到
 *  - 此版 NimBLE 无 ble_gattc_subscribe, CCCD 只能 ble_gattc_write_flat({1,0}) 手写
 *  - NOTIFY_RX 的 om 在回调返回后即被 host free → 必须 os_mbuf_copydata 回调内同步拷
 *  - BLE_UUID128_INIT 的 val[] 是串显逆序(小端), 照搬 ble_lab 的 UUID128_INIT_XX
 *  - BLE_GAP_EVENT_CONN_UPDATE_REQ 必须 return 0, 否则原板的 15ms 间隔请求被拒
 */
#include <stdio.h>
#include <inttypes.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"

#include "esp_err.h"
#include "nvs_flash.h"
#include "driver/uart.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gatt.h"
#include "host/util/util.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "esp_central.h"        /* peer_* 服务发现 (拷自 IDF blecent common) */

/* ============ 调试开关: 验证完扫描/连接/订阅/速率后改 0 重烧正式版 ============
 * 2026-11-04 调试版已全过: 命中名/连接/MTU247/2M PHY/CCCD(attr=19)/996.8样本/s/坏0 */
#define DONGLE_DEBUG 0

#if DONGLE_DEBUG
#define DBG(...) printf(__VA_ARGS__)
#else
#define DBG(...) do {} while (0)
#endif

/* ============ 对端与协议常量 (与 ble_lab STAGE=5 一致) ============ */
#define PEER_NAME     "x32-imu-handle"   /* 原板广播名 (2026-11-04 起改名) */

/* 串显 11223344-5566-7788-99AA-BBCCDDEE00XX; val[0]=串显最右字节(小端) */
#define UUID128_INIT_XX(xx) \
    BLE_UUID128_INIT(xx, 0x00, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA, 0x99, \
                           0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11)
static const ble_uuid128_t uuid_svc    = UUID128_INIT_XX(0x01);  /* 服务 ...0001 */
static const ble_uuid128_t uuid_stream = UUID128_INIT_XX(0x03);  /* 流特征 ...0003 NOTIFY */

#define IMU_MAGIC     0x32554D49u       /* "IMU2" 小端 */
#define IMU_SAMPLE    30                /* 单样本字节数 */

/* ============ 状态 ============ */
static uint8_t own_addr_type;
static uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
static bool stream_subscribed;                    /* CCCD 写成功后置位 */
static uint16_t stream_attr_handle;               /* 流特征 val_handle (notify 过滤) */

static StreamBufferHandle_t sb;                   /* NOTIFY_RX → uart_tx */
static uint32_t s_notify_ok, s_notify_bad, s_samples, s_sb_drops;

/* NOTIFY_RX 回调在 NimBLE host 任务里, 单线程调用, 静态缓冲安全 */
static uint8_t notify_buf[512];

static int gap_event(struct ble_gap_event *event, void *arg);
static void start_scan(void);
static int on_subscribed(uint16_t ch, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg);

void ble_store_config_init(void);   /* nimble host 的 store 组件, 无公共头 */

/* ============ GATT: 发现完成 → 找流特征 CCCD → 订阅 ============ */
static void on_disc_complete(const struct peer *peer, int status, void *arg)
{
    if (status != 0) {
        DBG("[GATT] 服务发现失败 status=%d, 断开重扫\n", status);
        ble_gap_terminate(peer->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    const struct peer_chr *chr = peer_chr_find_uuid(peer, &uuid_svc.u, &uuid_stream.u);
    if (chr == NULL) {
        DBG("[GATT] 对端缺流特征 ...0003, 断开\n");
        ble_gap_terminate(peer->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    stream_attr_handle = chr->chr.val_handle;

    const struct peer_dsc *dsc = peer_dsc_find_uuid(peer, &uuid_svc.u, &uuid_stream.u,
                                    BLE_UUID16_DECLARE(BLE_GATT_DSC_CLT_CFG_UUID16));
    if (dsc == NULL) {
        DBG("[GATT] 流特征缺 CCCD, 断开\n");
        ble_gap_terminate(peer->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    uint8_t v[2] = { 1, 0 };      /* notify 使能 */
    int rc = ble_gattc_write_flat(peer->conn_handle, dsc->dsc.handle, v, 2,
                                  on_subscribed, NULL);
    if (rc != 0) {
        DBG("[GATT] CCCD 写发起失败 rc=%d, 断开\n", rc);
        ble_gap_terminate(peer->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

static int on_subscribed(uint16_t ch, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    if (error->status == 0) {
        stream_subscribed = true;
        DBG("[GATT] CCCD 订阅成功 (attr=%d), IMU 流开始透传\n", attr->handle);
    } else {
        DBG("[GATT] 订阅失败 status=%d, 断开\n", error->status);
        ble_gap_terminate(ch, BLE_ERR_REM_USER_CONN_TERM);
    }
    return 0;
}

/* ============ NOTIFY_RX: 校验 → StreamBuffer (回调内同步拷贝!) ============ */
static void handle_notify(struct ble_gap_event *event)
{
    struct os_mbuf *om = event->notify_rx.om;
    int len = OS_MBUF_PKTLEN(om);

    /* 防御过滤: 只收流特征的 notification (订阅前 attr_handle=0 直接挡) */
    if (stream_attr_handle == 0 || event->notify_rx.indication ||
        event->notify_rx.attr_handle != stream_attr_handle)
        return;

    if (len <= 0 || len > (int)sizeof(notify_buf) || len % IMU_SAMPLE != 0) {
        s_notify_bad++;
        return;
    }
    os_mbuf_copydata(om, 0, len, notify_buf);
    for (int off = 0; off < len; off += IMU_SAMPLE) {
        uint32_t m;
        memcpy(&m, notify_buf + off, 4);
        if (m != IMU_MAGIC) { s_notify_bad++; return; }
    }
    s_notify_ok++;
    s_samples += len / IMU_SAMPLE;

#if !DONGLE_DEBUG
    /* 正式版: 入 StreamBuffer。timeout=0 永不阻塞 host 任务; 满则丢整包
     * (PC 端按 seq 跳变对账, 与原板"丢旧不丢新"哲学一致) */
    if (xStreamBufferSend(sb, notify_buf, len, 0) != len)
        s_sb_drops++;
#endif
}

/* ============ GAP 事件总入口 ============ */
static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields fl;
        if (ble_hs_adv_parse_fields(&fl, event->disc.data,
                                    event->disc.length_data) != 0)
            return 0;
        /* 只认: 可连接广播 + 完整名精确匹配 (名字在 adv 包本体, 被动扫即可收到) */
        if (event->disc.event_type != BLE_HCI_ADV_RPT_EVTYPE_ADV_IND &&
            event->disc.event_type != BLE_HCI_ADV_RPT_EVTYPE_DIR_IND)
            return 0;
        if (fl.name_len != strlen(PEER_NAME) ||
            memcmp(fl.name, PEER_NAME, fl.name_len) != 0)
            return 0;

        DBG("[SCAN] 命中 %s RSSI=%d, 停扫发起连接\n", PEER_NAME, event->disc.rssi);
        if (ble_gap_disc_cancel() == 0) {
            int rc = ble_gap_connect(own_addr_type, &event->disc.addr, 30000,
                                     NULL, gap_event, NULL);
            if (rc != 0) {
                DBG("[GAP] 连接发起失败 rc=%d, 重扫\n", rc);
                start_scan();
            }
        }
        return 0;
    }

    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            conn_handle = event->connect.conn_handle;
            stream_subscribed = false;
            stream_attr_handle = 0;
            struct ble_gap_conn_desc d;
            ble_gap_conn_find(conn_handle, &d);
            DBG("[GAP] 已连接 conn=%d 对端=%02X:%02X:%02X:%02X:%02X:%02X 间隔=%.2fms\n",
                conn_handle,
                d.peer_id_addr.val[5], d.peer_id_addr.val[4], d.peer_id_addr.val[3],
                d.peer_id_addr.val[2], d.peer_id_addr.val[1], d.peer_id_addr.val[0],
                d.conn_itvl * 1.25f);

            int rc = peer_add(conn_handle);
            if (rc != 0) {
                DBG("[GAP] peer_add 失败 rc=%d, 断开\n", rc);
                ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                return 0;
            }
            /* ⚠ blecent 本体不做 MTU 交换, 不调就永远 23 → 240B notify 收不到 */
            ble_gattc_exchange_mtu(conn_handle, NULL, NULL);
            /* 连接参数: central 主动请求 15ms (对端 50ms 默认下批量节奏会退化到
             * ~567样本/s; 原板自己的 update 请求实测没落地, 不依赖它) */
            {
                struct ble_gap_upd_params u = {
                    .itvl_min = 12, .itvl_max = 12,   /* 单位1.25ms, 12=15ms */
                    .latency = 0,
                    .supervision_timeout = 400,       /* 4s (单位10ms) */
                };
                ble_gap_update_params(conn_handle, &u);
            }
            /* 2M PHY: 失败协商回 1M 可接受 (1M 能力 77KB/s 仍 2.5× 需求) */
            ble_gap_set_prefered_le_phy(conn_handle, BLE_GAP_LE_PHY_2M_MASK,
                                        BLE_GAP_LE_PHY_2M_MASK, 0);
            rc = peer_disc_all(conn_handle, on_disc_complete, NULL);
            if (rc != 0) {
                DBG("[GATT] 服务发现发起失败 rc=%d, 断开\n", rc);
                ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
        } else {
            DBG("[GAP] 连接失败 status=%d, 重扫\n", event->connect.status);
            start_scan();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        peer_delete(event->disconnect.conn.conn_handle);   /* 防 mempool 泄漏 */
        conn_handle = BLE_HS_CONN_HANDLE_NONE;
        stream_subscribed = false;
        stream_attr_handle = 0;
        DBG("[GAP] 断开 reason=%d, 重扫\n", event->disconnect.reason);
        start_scan();
        return 0;

    case BLE_GAP_EVENT_DISC_COMPLETE:      /* BLE_HS_FOREVER 下基本不会到, 保险 */
        start_scan();
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX:
        handle_notify(event);
        return 0;

    case BLE_GAP_EVENT_MTU:
        DBG("[ATT] MTU=%d (need 247)\n", event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
        DBG("[PHY] status=%d tx=%s rx=%s\n",
            event->phy_updated.status,
            event->phy_updated.tx_phy == 2 ? "2M" :
            event->phy_updated.tx_phy == 3 ? "CODED" : "1M",
            event->phy_updated.rx_phy == 2 ? "2M" :
            event->phy_updated.rx_phy == 3 ? "CODED" : "1M");
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE:        /* 原板会把间隔请求到 15ms */
        if (!event->conn_update.status) {
            struct ble_gap_conn_desc d;
            ble_gap_conn_find(event->conn_update.conn_handle, &d);
            DBG("[GAP] 连接参数已更新: 间隔=%.2fms\n", d.conn_itvl * 1.25f);
        }
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE_REQ:    /* 返回 0 = 接受原板的参数请求 */
        return 0;

    default:
        return 0;
    }
}

/* ============ 扫描 ============ */
static void start_scan(void)
{
    struct ble_gap_disc_params p = { 0 };
    p.passive = 1;              /* 名字在 adv 包本体, 无需 SCAN_REQ */
    p.filter_duplicates = 1;
    int rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &p, gap_event, NULL);
    assert(rc == 0);
    DBG("[SCAN] 被动扫描中, 找 \"%s\"...\n", PEER_NAME);
}

/* ============ NimBLE 栈回调 ============ */
static void on_reset(int reason)
{
    DBG("[BLE] 栈复位 reason=%d\n", reason);
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    assert(rc == 0);
    rc = ble_hs_id_infer_auto(0, &own_addr_type);
    assert(rc == 0);
    start_scan();
}

static void host_task(void *param)
{
    nimble_port_run();               /* nimble_port_stop() 才返回 */
    nimble_port_freertos_deinit();
}

/* ============ 正式版: uart_tx 任务 (StreamBuffer → UART0 二进制) ============ */
#if !DONGLE_DEBUG
static void uart_tx_task(void *arg)
{
    uint8_t buf[512];
    for (;;) {
        size_t n = xStreamBufferReceive(sb, buf, sizeof(buf), portMAX_DELAY);
        if (n > 0)
            uart_write_bytes(UART_NUM_0, buf, n);
    }
}
#else
/* 调试版: 5s 统计行 (验证 notify/s 与样本/s) */
static void stats_task(void *arg)
{
    uint32_t last_ok = 0, last_sp = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        uint32_t ok = s_notify_ok, sp = s_samples;
        DBG("[STAT] notify +%" PRIu32 " (%" PRIu32 "总) 样本 +%" PRIu32 " (%" PRIu32
            "总) 坏=%" PRIu32 " 订阅=%d\n",
            ok - last_ok, ok, sp - last_sp, sp, s_notify_bad, stream_subscribed);
        last_ok = ok; last_sp = sp;
    }
}
#endif

/* ============ 总装 ============ */
void app_main(void)
{
    /* NVS: PHY 校准数据依赖 */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(nimble_port_init());

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    int rc;
#if MYNEWT_VAL(BLE_INCL_SVC_DISCOVERY) || MYNEWT_VAL(BLE_GATT_CACHING_INCLUDE_SERVICES)
    rc = peer_init(MYNEWT_VAL(BLE_MAX_CONNECTIONS), 64, 64, 64, 64);
#else
    rc = peer_init(MYNEWT_VAL(BLE_MAX_CONNECTIONS), 64, 64, 64);
#endif
    assert(rc == 0);

#if CONFIG_BT_NIMBLE_GAP_SERVICE
    rc = ble_svc_gap_device_name_set("x32-ble-dongle");
    assert(rc == 0);
#endif

    ble_store_config_init();

#if !DONGLE_DEBUG
    /* 正式版: UART0 交驱动做纯二进制通路 (rx 缓冲最小化, 数据只出不进) */
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 2048, 0, NULL, 0));
    sb = xStreamBufferCreate(32 * 1024, 1);      /* ≈133条notify, 吸收>1s串口停顿 */
    assert(sb != NULL);
    xTaskCreatePinnedToCore(uart_tx_task, "uart_tx", 4096, NULL, 4, NULL, 1);
#else
    xTaskCreatePinnedToCore(stats_task, "stats", 4096, NULL, 3, NULL, 1);
#endif

    nimble_port_freertos_init(host_task);
    DBG("[BOOT] ble_dongle %s版启动\n", DONGLE_DEBUG ? "调试" : "正式");
}

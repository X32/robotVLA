/* main.c —— LakeVR tracker 模式传感器 (ESP32-S3 + ICM-42605 + WebSocket)
 *
 * 协议: ESP32工作区/IMU_PROTOCOL.md (LakeVR IMU/姿态传输协议 v1)
 *   ws://<PC>:8765/ios  →  hello(mode=tracker) → tracker_ready
 *   → 60Hz pose {"q":[x,y,z,w]} = 相机坐标(Y-up,-Z forward)相对 recenter 的 q_delta
 *   ← recenter (重置参考) / pong
 *
 * 姿态链: ICM DRDY 硬中断(GPIO7 POSEDGE, 2026-12-03 gpio7_int_test v2 验证 996/s) →
 *   队列唤醒采样 → Mahony 四元数(世界 Z-up) →
 *   q_cam = Rx(-90°)·q_dev·Rz(-90°) (与 iOS 参考实现同一变换, 协议 §4.1) →
 *   q_delta = q_cam · q_ref⁻¹ (recenter 时 q_ref 置空, 下帧重取=恒等, PC 视角不跳)
 *
 * 接线(ZY-ICM42688-P): V→3V3 G→GND D→GPIO8(SDA) S→GPIO9(SCL)
 *   I→GPIO7(INT,本程序不用) A→GND L→3V3(⚠必须,低=SPI模式I2C哑) O→悬空
 * 只改: WIFI_SSID / WIFI_PASS / HELPER_URI
 */
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
#include <float.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"

#include "nvs_flash.h"
#include "nvs.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_websocket_client.h"

/* ============ 引脚/地址 (同 icm42688_stream 已验证接法) ============ */
#define PIN_SDA   8
#define PIN_SCL   9
#define PIN_INT   7                /* I→GPIO7: DRDY 硬中断 (v2 重测: 上拉+POSEDGE=996/s) */
#define ICM_ADDR  0x68              /* A→GND; 接高=0x69 */

#define REG_DEVICE_CONFIG 0x11
#define REG_INT_CONFIG    0x14   /* 0x00=出厂形态: 推挽脉冲, 实测平时高/1kHz拉低脉冲 */
#define REG_INT_SOURCE0   0x65   /* bit3 UI_DRDY_INT1_EN */
#define REG_INT_CONFIG1   0x64   /* ⚠ bit4 INT_ASYNC_RESET 出厂=1 必须清 0 */
#define REG_PWR_MGMT0     0x4E
#define REG_GYRO_CONFIG0  0x4F   /* ⚠ 0x4F=Gyro / 0x50=Accel, 别抄网上 0x51 */
#define REG_ACCEL_CONFIG0 0x50
#define REG_TEMP_DATA1    0x1D   /* 14B 突发读起点: temp(2)+accel(6)+gyro(6), 大端 */
#define REG_WHO_AM_I      0x75

#define WHOAMI_ICM42688 0x47
#define WHOAMI_ICM42605 0x42     /* 本模块实测 0x42, 同族兼容 */

#define ODR_1KHZ     0x06
#define ACCEL_FS_8G  0x01        /* ±8g → 4096 LSB/g */
#define GYRO_FS_2000 0x00        /* ±2000dps → 16.4 LSB/dps */

/* ============ WiFi + helper 目标 (烧录前必改) ============ */
#define WIFI_SSID "YOUR_WIFI_SSID"
#define WIFI_PASS "YOUR_WIFI_PASS"
/* 直连真 helper; 调试期可切回校正代理 ws://192.168.4.12:8765/ios (tools/ws_cal_proxy.py, 已退役) */
#define HELPER_URI "ws://192.168.4.12:8765/ios"

/* ============ I2C ============ */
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
        .flags.enable_internal_pullup = true,   /* 模块自带 2.2k 上拉, 内部上拉兜底 */
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&buscfg, &i2c_bus));
    i2c_device_config_t devcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = ICM_ADDR,
        .scl_speed_hz    = 400 * 1000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &devcfg, &icm));
}

/* 总线扫描: init 失败时用 (全无应答=接线/供电/L 脚问题) */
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

/* ============ 芯片初始化 (10-31 验证序列) ============ */
static uint8_t burst[14];   /* 14B 突发读缓冲 (校准/采样共用) */

static int icm_read(uint8_t reg, uint8_t *out, int n)
{
    return (i2c_master_transmit_receive(icm, &reg, 1, out, n, -1) == ESP_OK) ? 0 : -1;
}

static int icm_write(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return (i2c_master_transmit(icm, b, 2, -1) == ESP_OK) ? 0 : -1;
}

static int icm_init(void)
{
    /* 先裸探 WHO_AM_I(不复位); CS(L) 浮空时软复位会按 CS 锁存错接口模式 → 芯片消失 */
    uint8_t id = 0;
    if (icm_read(REG_WHO_AM_I, &id, 1) != 0) {
        icm_write(REG_DEVICE_CONFIG, 0x01);
        vTaskDelay(pdMS_TO_TICKS(10));
        if (icm_read(REG_WHO_AM_I, &id, 1) != 0) return -1;
    }
    if (id == WHOAMI_ICM42688) {
        printf("芯片: ICM-42688 (WHO_AM_I=0x47)\n");
    } else if (id == WHOAMI_ICM42605) {
        printf("⚠ 芯片报 0x42 = ICM-42605 家族; 寄存器同族兼容, 照常跑\n");
    } else {
        printf("❌ 未知芯片 WHO_AM_I=0x%02X\n", id);
        return -1;
    }
    icm_write(REG_INT_CONFIG1, 0x00);    /* 清 INT_ASYNC_RESET */
    icm_write(REG_PWR_MGMT0, 0x0F);      /* 加计+陀螺 双低噪声; 写后 200µs 别碰其它寄存器 */
    vTaskDelay(pdMS_TO_TICKS(1));
    icm_write(REG_ACCEL_CONFIG0, (ACCEL_FS_8G  << 5) | ODR_1KHZ);
    icm_write(REG_GYRO_CONFIG0,  (GYRO_FS_2000 << 5) | ODR_1KHZ);
    /* DRDY → INT1 (GPIO7): 显式重写防断电残留; 信号形态见 gpio7_int_test v2 */
    icm_write(REG_INT_CONFIG,  0x00);
    icm_write(REG_INT_SOURCE0, 0x08);
    return 0;
}

/* ============ WiFi (同 icm42688_stream 已验证流程) ============ */
static volatile bool s_got_ip;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        printf("✅ WiFi 已连, IP=" IPSTR "\n", IP2STR(&e->ip_info.ip));
        s_got_ip = true;
    }
}

static void wifi_init(void)
{
    esp_err_t ret = nvs_flash_init();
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
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));  /* 流式发送必须关省电(实测坑) */
    ESP_ERROR_CHECK(esp_wifi_start());
}

/* ============ Mahony 3DOF (无磁力计, 与 icm42688_stream 同款) ============
 * 世界 Z-up(平放 az=+1g); yaw 无磁力计参照会慢漂(~1°/min 量级)。
 * 门控+坏帧防护: 2026-11-29 曾误判"加计坏帧", 真凶是校准窗 min/max 以 0
 * 初始化(斜放全正轴值→Δa≡轴均值)。帧级防御保留(纯保险, 未见真实坏帧)。 */
#define Q_KP       2.0f
#define Q_KI       0.01f
#define Q_I_MAX    0.15f             /* rad/s 积分钳位 */
#define Q_GATE_ON  0.08f             /* |‖a‖-1|<0.08g 且 |w|<150dps 才信加速度 */
#define Q_GATE_OFF 0.15f
#define Q_GATE_W   150.0f
#define QUAT_CAL_N 1500              /* 静止窗 ≈1.5s */

static float q_w = 1.0f, q_x, q_y, q_z;          /* body→world (世界 Z-up) */
static float q_ix, q_iy, q_iz;
static float gbias[3];                           /* dps, 校准所得 */
static int   q_gate_on = 1;
static volatile uint32_t s_bad_frames;           /* 坏帧计数(诊断用) */

static void quat_step(float ax, float ay, float az,
                      float wx, float wy, float wz, int64_t dt_us)
{
    wx -= gbias[0]; wy -= gbias[1]; wz -= gbias[2];
    float wm0 = sqrtf(wx*wx + wy*wy + wz*wz);
    if (wm0 > 300.0f) { s_bad_frames++; return; }        /* 物理上不可能的角速度=坏帧 */
    if (dt_us < 100 || dt_us > 10000) return;            /* 异常时间窗: 跳积分 */
    /* 运行期静止检测刷新零偏(温漂): 连续1s真静止 → 融合10%均值 (τ≈10s) */
    {
        static int still_n = 0;
        static float still_sum[3];
        float am = sqrtf(ax*ax + ay*ay + az*az);
        if (fabsf(am - 1.0f) < 0.03f && wm0 < 2.0f) {
            still_sum[0]+=wx; still_sum[1]+=wy; still_sum[2]+=wz;
            if (++still_n >= 1000) {
                for (int k = 0; k < 3; k++) gbias[k] += 0.1f * still_sum[k] / still_n;
                still_n = 0;
                still_sum[0]=still_sum[1]=still_sum[2]=0;
            }
        } else {
            still_n = 0;
            still_sum[0]=still_sum[1]=still_sum[2]=0;
        }
    }
    float dt = dt_us * 1e-6f;
    float am = sqrtf(ax*ax + ay*ay + az*az);
    float wm = wm0;
    float ad = fabsf(am - 1.0f);
    if (!q_gate_on && ad < Q_GATE_ON && wm < Q_GATE_W) q_gate_on = 1;
    else if (q_gate_on && (ad > Q_GATE_OFF || wm > Q_GATE_W)) q_gate_on = 0;
    float gx = wx * 0.017453293f, gy = wy * 0.017453293f, gz = wz * 0.017453293f;
    if (q_gate_on && am > 1e-4f) {
        float inv = 1.0f / am;
        ax *= inv; ay *= inv; az *= inv;
        /* 预测重力方向 v = R^T·ẑ, 误差 = a×v (标准 Mahony 无磁力计形式) */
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

/* 上电静止校准: 陀螺零偏 + 重力起步角(ψ=0)。坏加计帧显式剔除(教训见上) */
static void quat_bias_calibrate(void)
{
    for (int t = 1; ; t++) {
        printf("姿态校准[%d]: 保持板子静止 ~1.6s ...\n", t);
        float wsum[3] = {0}, asum[3] = {0}, amin[3], amax[3];
        float wmin = 1e9f, wmax = -1e9f;
        uint8_t prev[14];
        int n = 0, bad = 0;
        for (int k = 0; k < 3; k++) { amin[k] = FLT_MAX; amax[k] = -FLT_MAX; }
        icm_read(REG_TEMP_DATA1, prev, 14);
        int64_t t_dead = esp_timer_get_time() + 5000 * 1000;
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
            float am = sqrtf(a[0]*a[0] + a[1]*a[1] + a[2]*a[2]);
            if (fabsf(am - 1.0f) > 0.15f || wn > 200.0f) {   /* 坏帧剔除 */
                bad++; s_bad_frames++;
                continue;
            }
            if (wn < wmin) wmin = wn;
            if (wn > wmax) wmax = wn;
            for (int k = 0; k < 3; k++) {
                wsum[k] += w[k]; asum[k] += a[k];
                if (a[k] < amin[k]) amin[k] = a[k];
                if (a[k] > amax[k]) amax[k] = a[k];
            }
            n++;
        }
        if (n < QUAT_CAL_N) {
            printf("❌ 校准超时(好样本 %d/%d 坏帧%d), 跳过校准直接运行\n", n, QUAT_CAL_N, bad);
            return;
        }
        int still = (wmax - wmin) < 5.0f;
        for (int k = 0; k < 3; k++)
            if (amax[k] - amin[k] >= 0.10f) still = 0;
        if (still) {
            for (int k = 0; k < 3; k++) gbias[k] = wsum[k] / n;
            float am[3] = { asum[0]/n, asum[1]/n, asum[2]/n };
            float r0 = atan2f(am[1], am[2]);                 /* cube_view 同公式 */
            float t0 = atan2f(-am[0], sqrtf(am[1]*am[1] + am[2]*am[2]));
            float sr = sinf(r0*0.5f), cr = cosf(r0*0.5f);
            float sp2 = sinf(t0*0.5f), cp = cosf(t0*0.5f);
            q_w = cp*cr; q_x = cp*sr; q_y = cr*sp2; q_z = -sp2*sr;   /* ZYX, ψ=0 */
            q_ix = q_iy = q_iz = 0;
            printf("✅ 校准完成: 零偏(%.2f,%.2f,%.2f)dps 起步角(%.1f°,%.1f°) 坏帧%d\n",
                   gbias[0], gbias[1], gbias[2], r0*57.29578f, t0*57.29578f, bad);
            return;
        }
        printf("校准窗检测到运动: Δw=%.2fdps Δa=(%.3f,%.3f,%.3f)g 坏帧%d, 重采\n",
               wmax - wmin, amax[0]-amin[0], amax[1]-amin[1], amax[2]-amin[2], bad);
        if (t >= 10) {
            printf("⚠ 连续 10 窗有运动, 跳过校准直接运行(零偏未校, 精度受限)\n");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/* ============ LakeVR tracker 协议 (IMU_PROTOCOL.md) ============ */
/* 四元数 [x,y,z,w] 序(与协议 JSON 一致) */
static void qmul(const float a[4], const float b[4], float out[4])
{
    float ax=a[0],ay=a[1],az=a[2],aw=a[3];
    float bx=b[0],by=b[1],bz=b[2],bw=b[3];
    out[0] = aw*bx + ax*bw + ay*bz - az*by;
    out[1] = aw*by - ax*bz + ay*bw + az*bx;
    out[2] = aw*bz + ax*by - ay*bx + az*bw;
    out[3] = aw*bw - ax*bx - ay*by - az*bz;
}
static void qconj(float q[4]) { q[0]=-q[0]; q[1]=-q[1]; q[2]=-q[2]; }
static void qnorm(float q[4])
{
    float n = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    if (n > 1e-9f) { q[0]/=n; q[1]/=n; q[2]/=n; q[3]/=n; }
    else { q[0]=q[1]=q[2]=0; q[3]=1; }
}
static const float Q_RX[4] = { -0.70710678f, 0, 0,  0.70710678f }; /* Rx(-90°) */
static const float Q_RZ[4] = { 0, 0, -0.70710678f, 0.70710678f };  /* Rz(-90°) */
/* ============ 安装标定 q_mount (两姿态重力法, 存 NVS, 装机后一次) ============
 * WS 下发 {"type":"cal_mount","step":1|2|0}: 1=水平正放(标准戴姿)静止2s 采 g1;
 * 2=低头90°面朝下静止2s 采 g2 → ŷ=-‖g1‖, ẑ=g2正交化, x̂=ŷ×ẑ → R=[x̂ ŷ ẑ] → q_mount;
 * 0=清除。运行期 q_head = q_dev ⊗ q_mount 再走协议转换(轴符号在传感器端修, 协议§4.1) */
#define MOUNT_MODE 0            /* 0=自动(NVS标定优先,无则纯协议转换) 2=直发原始四元数(调试) */
/* VR 端约定修正(2026-11-30 代理热调定案, 多遍复测):
 * dq' = Ry(-90°) ⊗ dq ⊗ Ry(+90°) = 共轭组预设 conj x→-z,y→+y,z→+x,
 * ⚠必须作用在最终 q_delta 上(参考捕获之后)——同一个三明治加在 cam 上不等价 */
#define VR_FIX 1
static const float Q_VR_A[4] __attribute__((unused)) = { 0, -0.70710678f, 0, 0.70710678f }; /* Ry(-90°) */
static const float Q_VR_B[4] __attribute__((unused)) = { 0,  0.70710678f, 0, 0.70710678f }; /* Ry(+90°)  */
/* 旧机制(设备帧两侧共轭 VR_FIX_DIR)作用点错误(须在最终delta上), 已删 */
static float s_mount_q[4] = { 0, 0, 0, 1 };
static volatile bool s_mount_valid;
static volatile int8_t s_cal_req;         /* ws事件任务写: 0=无 1/2=采集 9=清除 */

/* 采样→姿态 快照 (1kHz 写 / 60Hz 读, 临界区保护撕裂) */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static float s_snap[4];                 /* [x,y,z,w] */
static bool  s_snap_valid;
static volatile bool s_ws_up;           /* WS 连接状态(事件任务写) */
static volatile bool s_recenter_req;    /* 收到 recenter (事件任务写) */
static volatile uint32_t s_pose_cnt, s_pose_drops, s_conn_cnt, s_recv_cnt;

static esp_websocket_client_handle_t s_ws;

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *e = (esp_websocket_event_data_t *)data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_ws_up = true;
        s_conn_cnt++;
        printf("🔗 WS 已连接(#%" PRIu32 ") → 发送 hello(tracker)\n", s_conn_cnt);
        /* 重连/首连都重发 hello; 参考姿态也复位(重连后首帧 delta=恒等, PC 不跳) */
        {
            const char *hello =
                "{\"type\":\"hello\",\"version\":1,\"device\":\"esp32-imu\",\"mode\":\"tracker\"}";
            esp_websocket_client_send_text(s_ws, hello, strlen(hello), pdMS_TO_TICKS(1000));
        }
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
        s_ws_up = false;
        printf("🔌 WS 断开, 自动重连中...\n");
        break;
    case WEBSOCKET_EVENT_DATA:
        /* 只看收到的文本帧(op=0x01); e->data_len 可能是分片, 关键字都在帧头 */
        if (e->op_code == 0x01 && e->data_ptr && e->data_len > 0) {
            char tmp[128];
            int n = e->data_len < (int)sizeof(tmp) - 1 ? e->data_len : (int)sizeof(tmp) - 1;
            memcpy(tmp, e->data_ptr, n);
            tmp[n] = 0;
            if (strstr(tmp, "\"recenter\"")) {
                s_recenter_req = true;
                s_recv_cnt++;
                printf("↺ 收到 recenter (#%" PRIu32 ")\n", s_recv_cnt);
            } else if (strstr(tmp, "cal_mount")) {
                int step = 0;
                char *sp = strstr(tmp, "step");
                if (sp) {
                    char *c = strchr(sp, ':');
                    if (c) step = atoi(c + 1);
                }
                s_cal_req = (step == 0) ? 9 : (int8_t)step;
                printf("🛠 收到 cal_mount step=%d (%s)\n", step,
                       step == 1 ? "水平正放静止2s" :
                       step == 2 ? "低头90°面朝下静止2s" : "清除标定");
            } else if (strstr(tmp, "tracker_ready")) {
                printf("✅ tracker_ready, 开始 60Hz pose\n");
            }
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        s_ws_up = false;
        break;
    default:
        break;
    }
}

static void ws_init(void)
{
    esp_websocket_client_config_t cfg = {
        .uri = HELPER_URI,
        .buffer_size = 1024,
        .reconnect_timeout_ms = 2000,
        .network_timeout_ms = 5000,
    };
    s_ws = esp_websocket_client_init(&cfg);
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    esp_websocket_client_start(s_ws);
}

/* ============ 安装标定实现 (两姿态重力法) ============ */
static float cal_g1[3];                       /* 姿态①重力均值(chip系) */
static float cal_sum[3], cal_amin[3], cal_amax[3];
static float cal_wmn = 1e9f, cal_wmx = -1e9f;
static int cal_n = 0, cal_step = 0;
static int64_t cal_t0 = 0;
static float cal_gmean[3];

static void cal_reply(const char *json)
{
    /* 控制回执不能丢(区别于 pose 的 latest-wins): 阻塞500ms×3次重试 */
    if (!s_ws_up || !s_ws) return;
    for (int i = 0; i < 3; i++) {
        if (esp_websocket_client_send_text(s_ws, json, strlen(json),
                                           pdMS_TO_TICKS(500)) > 0)
            return;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

/* 3x3 旋转矩阵(列=头部轴在芯片系表达) → 四元数 [x,y,z,w], Shepperd 法 */
static void mat2quat(const float R[3][3], float q[4])
{
    float tr = R[0][0] + R[1][1] + R[2][2], S;
    if (tr > 0) {
        S = sqrtf(tr + 1.0f) * 2;
        q[3] = 0.25f * S;
        q[0] = (R[2][1] - R[1][2]) / S;
        q[1] = (R[0][2] - R[2][0]) / S;
        q[2] = (R[1][0] - R[0][1]) / S;
    } else if (R[0][0] > R[1][1] && R[0][0] > R[2][2]) {
        S = sqrtf(1.0f + R[0][0] - R[1][1] - R[2][2]) * 2;
        q[3] = (R[2][1] - R[1][2]) / S;
        q[0] = 0.25f * S;
        q[1] = (R[0][1] + R[1][0]) / S;
        q[2] = (R[0][2] + R[2][0]) / S;
    } else if (R[1][1] > R[2][2]) {
        S = sqrtf(1.0f + R[1][1] - R[0][0] - R[2][2]) * 2;
        q[3] = (R[0][2] - R[2][0]) / S;
        q[0] = (R[0][1] + R[1][0]) / S;
        q[1] = 0.25f * S;
        q[2] = (R[1][2] + R[2][1]) / S;
    } else {
        S = sqrtf(1.0f + R[2][2] - R[0][0] - R[1][1]) * 2;
        q[3] = (R[1][0] - R[0][1]) / S;
        q[0] = (R[0][2] + R[2][0]) / S;
        q[1] = (R[1][2] + R[2][1]) / S;
        q[2] = 0.25f * S;
    }
    qnorm(q);
}

static void mount_load(void)
{
    nvs_handle_t h;
    if (nvs_open("imucal", NVS_READONLY, &h) != ESP_OK) return;
    float q[4];
    size_t len = sizeof(q);
    if (nvs_get_blob(h, "qmount", q, &len) == ESP_OK && len == sizeof(q)) {
        float n = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
        if (n > 0.9f && n < 1.1f) {
            taskENTER_CRITICAL(&s_mux);
            s_mount_q[0]=q[0]/n; s_mount_q[1]=q[1]/n; s_mount_q[2]=q[2]/n; s_mount_q[3]=q[3]/n;
            taskEXIT_CRITICAL(&s_mux);
            s_mount_valid = true;
            printf("🧭 已加载安装标定 q_mount=[%.3f,%.3f,%.3f,%.3f]\n",
                   s_mount_q[0], s_mount_q[1], s_mount_q[2], s_mount_q[3]);
        }
    }
    nvs_close(h);
}

static void mount_compute(const float g1[3], const float g2[3])
{
    float y[3] = { -g1[0], -g1[1], -g1[2] };          /* ŷ(头项) = -重力 */
    float ny = sqrtf(y[0]*y[0] + y[1]*y[1] + y[2]*y[2]);
    if (ny < 0.5f) goto bad;
    y[0]/=ny; y[1]/=ny; y[2]/=ny;
    float z[3] = { g2[0], g2[1], g2[2] };             /* ẑ(头前) = g2 去掉ŷ分量 */
    float d = z[0]*y[0] + z[1]*y[1] + z[2]*y[2];
    z[0]-=d*y[0]; z[1]-=d*y[1]; z[2]-=d*y[2];
    float nz = sqrtf(z[0]*z[0] + z[1]*z[1] + z[2]*z[2]);
    if (nz < 0.3f) goto bad;                          /* 两姿态太接近(没低头~90°) */
    z[0]/=nz; z[1]/=nz; z[2]/=nz;
    float x[3] = { y[1]*z[2]-y[2]*z[1], y[2]*z[0]-y[0]*z[2], y[0]*z[1]-y[1]*z[0] };
    float R[3][3] = { {x[0],y[0],z[0]}, {x[1],y[1],z[1]}, {x[2],y[2],z[2]} };
    float q[4];
    mat2quat(R, q);
    taskENTER_CRITICAL(&s_mux);
    memcpy(s_mount_q, q, sizeof(q));
    taskEXIT_CRITICAL(&s_mux);
    s_mount_valid = true;
    {
        nvs_handle_t h;
        if (nvs_open("imucal", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_blob(h, "qmount", q, sizeof(q));
            nvs_commit(h);
            nvs_close(h);
        }
    }
    char buf[128];
    snprintf(buf, sizeof(buf),
             "{\"type\":\"cal_result\",\"q_mount\":[%.4f,%.4f,%.4f,%.4f]}",
             q[0], q[1], q[2], q[3]);
    cal_reply(buf);
    printf("🧭 安装标定完成 q_mount=[%.3f,%.3f,%.3f,%.3f] (已存NVS, 立即生效)\n",
           q[0], q[1], q[2], q[3]);
    return;
bad:
    cal_reply("{\"type\":\"cal_nack\",\"step\":2,\"reason\":\"two poses too close\"}");
    printf("❌ 标定失败: 两个姿态太接近(姿态②需低头~90°面朝下)\n");
}

static void mount_erase(void)
{
    nvs_handle_t h;
    if (nvs_open("imucal", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "qmount");
        nvs_commit(h);
        nvs_close(h);
    }
    taskENTER_CRITICAL(&s_mux);
    s_mount_q[0]=0; s_mount_q[1]=0; s_mount_q[2]=0; s_mount_q[3]=1;
    taskEXIT_CRITICAL(&s_mux);
    s_mount_valid = false;
    cal_reply("{\"type\":\"cal_cleared\"}");
    printf("🗑 安装标定已清除, 回到纯协议转换\n");
}

/* 采样任务每新帧调用: 采集窗口 + 静止判定 + 完成时算 q_mount */
static void cal_feed(float ax, float ay, float az, float wx, float wy, float wz)
{
    if (s_cal_req) {
        int8_t r = s_cal_req;
        s_cal_req = 0;
        if (r == 9) { mount_erase(); return; }
        cal_step = r; cal_n = 0;
        for (int k = 0; k < 3; k++) { cal_sum[k]=0; cal_amin[k]=FLT_MAX; cal_amax[k]=-FLT_MAX; }
        cal_wmn = 1e9f; cal_wmx = -1e9f;
        cal_t0 = esp_timer_get_time();
        printf("🛠 标定采集开始(姿态%d): 保持静止 ~1.5s\n", r);
    }
    if (!cal_step) return;
    float a[3] = { ax, ay, az };
    float am = sqrtf(ax*ax + ay*ay + az*az);
    float wn = sqrtf(wx*wx + wy*wy + wz*wz);
    if (fabsf(am - 1.0f) > 0.15f) return;             /* 坏帧剔除 */
    if (wn < cal_wmn) cal_wmn = wn;
    if (wn > cal_wmx) cal_wmx = wn;
    for (int k = 0; k < 3; k++) {
        float v = (k==0)?ax:(k==1)?ay:az;
        cal_sum[k] += v;
        if (v < cal_amin[k]) cal_amin[k] = v;
        if (v > cal_amax[k]) cal_amax[k] = v;
    }
    cal_n++;
    int64_t now = esp_timer_get_time();
    if (cal_n < QUAT_CAL_N && now - cal_t0 < 8000*1000) return;
    int step_done = cal_step;
    cal_step = 0;
    if (cal_n < QUAT_CAL_N) {
        cal_reply("{\"type\":\"cal_nack\",\"reason\":\"timeout(moving?)\"}");
        printf("❌ 标定采集超时(好样本%d/%d), 请保持静止后重试\n", cal_n, QUAT_CAL_N);
        return;
    }
    int still = (cal_wmx - cal_wmn) < 5.0f;
    for (int k = 0; k < 3; k++)
        if (cal_amax[k] - cal_amin[k] >= 0.10f) still = 0;
    if (!still) {
        cal_reply("{\"type\":\"cal_nack\",\"reason\":\"motion detected\"}");
        printf("❌ 标定窗检测到运动: Δw=%.2fdps Δa=(%.3f,%.3f,%.3f)g, 请保持静止重试\n",
               cal_wmx-cal_wmn, cal_amax[0]-cal_amin[0], cal_amax[1]-cal_amin[1],
               cal_amax[2]-cal_amin[2]);
        return;
    }
    for (int k = 0; k < 3; k++) cal_gmean[k] = cal_sum[k] / cal_n;
    if (step_done == 1) {
        memcpy(cal_g1, cal_gmean, sizeof(cal_g1));
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "{\"type\":\"cal_ack\",\"step\":1,\"g\":[%.4f,%.4f,%.4f]}",
                 cal_gmean[0], cal_gmean[1], cal_gmean[2]);
        cal_reply(buf);
        printf("✅ 姿态①完成 g1=(%.3f,%.3f,%.3f)g → 请低头~90°面朝下再做姿态②\n",
               cal_gmean[0], cal_gmean[1], cal_gmean[2]);
    } else {
        printf("姿态② g2=(%.3f,%.3f,%.3f)g, 计算安装旋转...\n",
               cal_gmean[0], cal_gmean[1], cal_gmean[2]);
        mount_compute(cal_g1, cal_gmean);
    }
}

/* 60Hz pose 发送任务: 最新姿态优先, 发送阻塞/失败即丢弃(协议 §3.1) */
static void pose_task(void *arg)
{
    float ref[4] = {0, 0, 0, 1};
    bool  have_ref = false;
    TickType_t next = xTaskGetTickCount();
    char buf[112];
    uint32_t win0 = 0;
    int64_t t0 = esp_timer_get_time();
    while (1) {
        vTaskDelayUntil(&next, pdMS_TO_TICKS(16));   /* ~62.5Hz (60Hz 推荐) */
        if (!s_ws_up || !s_snap_valid) continue;
        if (s_recenter_req) { s_recenter_req = false; have_ref = false; }
        float dev[4];
        taskENTER_CRITICAL(&s_mux);
        dev[0] = s_snap[0]; dev[1] = s_snap[1]; dev[2] = s_snap[2]; dev[3] = s_snap[3];
        taskEXIT_CRITICAL(&s_mux);
        /* q_cam = Rx(-90°) ⊗ (q_dev ⊗ q_mount) ⊗ Rz(-90°)
         * q_mount = 安装标定(NVS), 无标定时=恒等 → 纯协议转换 (协议 §4.1) */
        float mq[4], t1[4], t2[4], cam[4];
        taskENTER_CRITICAL(&s_mux);
        mq[0]=s_mount_q[0]; mq[1]=s_mount_q[1]; mq[2]=s_mount_q[2]; mq[3]=s_mount_q[3];
        taskEXIT_CRITICAL(&s_mux);
#if MOUNT_MODE == 2
        memcpy(cam, dev, sizeof(cam)); /* 调试: 直发板端原始四元数 */
#else
        qmul(dev, mq, t1);
        qmul(Q_RX, t1, t2);
        qmul(t2, Q_RZ, cam);
#endif
        if (!have_ref) { memcpy(ref, cam, sizeof(ref)); have_ref = true; }
        float rc[4] = { ref[0], ref[1], ref[2], ref[3] };
        qconj(rc);
        float dq[4];
        qmul(cam, rc, dq);
        qnorm(dq);
#if VR_FIX
        qmul(Q_VR_A, dq, t1);          /* dq' = A ⊗ dq ⊗ A⁻¹ (最终delta上, 代理定案) */
        qmul(t1, Q_VR_B, dq);
#endif
        int n = snprintf(buf, sizeof(buf),
                         "{\"type\":\"pose\",\"q\":[%.6f,%.6f,%.6f,%.6f]}",
                         dq[0], dq[1], dq[2], dq[3]);
        if (esp_websocket_client_send_text(s_ws, buf, n, 0) > 0)
            s_pose_cnt++;
        else
            s_pose_drops++;
        /* 5s 自报状态 */
        if (s_pose_cnt - win0 >= 300) {
            int64_t us = esp_timer_get_time() - t0;
            printf("发送 %" PRIu32 "Hz | 丢%" PRIu32 " | 重连%" PRIu32 " | WS=%s\n",
                   (uint32_t)((double)(s_pose_cnt - win0) * 1e6 / us),
                   s_pose_drops, s_conn_cnt - 1, s_ws_up ? "在线" : "断开");
            win0 = s_pose_cnt;
            t0 = esp_timer_get_time();
        }
    }
}

/* ============ 采样任务 (DRDY 硬中断+队列驱动, 12-03 由轮询升级) ============ */
/* 架构: GPIO7 POSEDGE → IRAM ISR 只发队列 → 本任务收队列读 I2C → 姿态。
 * v2 重测教训: ISR 里只许 xQueueSendFromISR, 别碰 timer/大数组 (v1 因此两连死)。
 * 变化检测(memcmp)降级为 sanity: INT 到来而数据未变计重复帧, 正常应≈0。 */
static QueueHandle_t s_drdy_q;
static volatile uint32_t s_isr_n;
static volatile uint32_t s_dup_frames;
static volatile uint32_t s_i2c_fails;

static void IRAM_ATTR drdy_isr(void *arg)
{
    uint32_t evt = 1;
    s_isr_n++;
    BaseType_t hpw = pdFALSE;
    xQueueSendFromISR(s_drdy_q, &evt, &hpw);
    if (hpw) portYIELD_FROM_ISR();
}

static void drdy_int_init(void)
{
    gpio_reset_pin(PIN_INT);
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,    /* 开漏线无上拉读恒零 (旧板"不好用"真相) */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    s_drdy_q = xQueueCreate(64, sizeof(uint32_t));
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_INT, drdy_isr, NULL));
    gpio_set_intr_type(PIN_INT, GPIO_INTR_POSEDGE);   /* 最后一步才开边沿 (v1 教训) */
}

static void sample_task(void *arg)
{
    uint8_t prev[14];
    int64_t prev_t = 0;
    uint32_t i0 = 0, f0 = 0, d0 = 0;
    int64_t w0 = esp_timer_get_time();
    uint32_t evt;
    while (!s_got_ip) vTaskDelay(pdMS_TO_TICKS(5));
    xQueueReset(s_drdy_q);                     /* 排空等 IP 期间的陈旧事件 */
    icm_read(REG_TEMP_DATA1, prev, 14);
    while (1) {
        if (xQueueReceive(s_drdy_q, &evt, pdMS_TO_TICKS(500)) != pdTRUE) {
            printf("⚠ 500ms 无 DRDY 中断 (INT线/IMU异常?)\n");
            continue;
        }
        if (esp_timer_get_time() - w0 >= 2000 * 1000) {
            printf("采样: INT %.0fHz I2C失败%" PRIu32 " 重复帧%" PRIu32 " 坏帧%" PRIu32 "\n",
                   (double)(s_isr_n - i0) * 1e6 / (esp_timer_get_time() - w0),
                   s_i2c_fails - f0, s_dup_frames - d0, s_bad_frames);
            i0 = s_isr_n; f0 = s_i2c_fails; d0 = s_dup_frames;
            w0 = esp_timer_get_time();
        }
        if (icm_read(REG_TEMP_DATA1, burst, 14) != 0) { s_i2c_fails++; continue; }
        if (memcmp(burst, prev, 14) == 0) { s_dup_frames++; continue; }  /* sanity */
        memcpy(prev, burst, 14);
        int64_t now = esp_timer_get_time();
        int64_t dt = prev_t ? now - prev_t : 1000;
        prev_t = now;
        float axv = (int16_t)((burst[2] <<8)|burst[3] ) / 4096.0f;
        float ayv = (int16_t)((burst[4] <<8)|burst[5] ) / 4096.0f;
        float azv = (int16_t)((burst[6] <<8)|burst[7] ) / 4096.0f;
        float wxv = (int16_t)((burst[8] <<8)|burst[9] ) / 16.4f;
        float wyv = (int16_t)((burst[10]<<8)|burst[11]) / 16.4f;
        float wzv = (int16_t)((burst[12]<<8)|burst[13]) / 16.4f;
        cal_feed(axv, ayv, azv, wxv, wyv, wzv);
        quat_step(axv, ayv, azv, wxv, wyv, wzv, dt);
        taskENTER_CRITICAL(&s_mux);
        s_snap[0] = q_x; s_snap[1] = q_y; s_snap[2] = q_z; s_snap[3] = q_w;
        s_snap_valid = true;
        taskEXIT_CRITICAL(&s_mux);
    }
}

/* ============ main ============ */
void app_main(void)
{
    printf("== ICM-42605 → Mahony 3DOF → WebSocket LakeVR tracker (%s) ==\n", HELPER_URI);
    i2c_bus_init();
    if (icm_init() != 0) {
        printf("❌ IMU 初始化失败: 查 L(CS) 是否接 3V3\n");
        i2c_scan(i2c_bus);
        return;
    }
    quat_bias_calibrate();
    drdy_int_init();      /* DRDY 硬中断 (校准仍直读, 中断事件等 IP 后排空) */
    wifi_init();          /* 内含 nvs_flash_init */
    mount_load();         /* 安装标定(NVS), 有则 pose 路径自动应用 */
    while (!s_got_ip) vTaskDelay(pdMS_TO_TICKS(10));
    ws_init();
    xTaskCreatePinnedToCore(sample_task, "sample", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(pose_task,   "pose",   4096, NULL, 4, NULL, 1);
}

/*
 * cube_view.c —— 本机 OpenGL 立方体姿态查看器
 *
 * 支持两种 UDP 包(按 magic 自动识别), 默认监听 :7778:
 *   IMU1(0x31554D49): 角度包, attitude.c --udp 发的融合角, 直接显示
 *                     (也支持批量报文 N×44B: ESP32 板端解算 4包/报文, 2026-11-29)
 *   IMU2(0x32554D49): 原始数据包, attitude.c --raw-udp 每采样即发(~2.3kHz),
 *                     本机完成: 静止校准(零偏/模长/安装检测) + 互补滤波解算
 *
 * 编译(本机): make cube_view
 * 用法: ./cube_view [端口] [mount或校准文件]
 * ./cube_view 7778 accel_cal.txt
 *   mount: zp|zm|xp|xm|yp|ym (缺省 auto 自动检测)
 *   校准文件: accel_calib(树莓派)六面校准产物, 任意 3x3 方向矩阵,
 *             覆盖 mount 预设 —— 姿态与手上的传感器方向一致
 *   树莓派原始模式: ./attitude --raw-udp 192.168.4.12:7778 -r 0
 *   树莓派角度模式: ./attitude --udp    192.168.4.12:7778 -r 0
 *
 * 按键: ESC 退出 | 方向键/Q,E 无数据时手动转 | R 重置
 * 原始模式下启动需板子静止 ~1.5s 完成校准(窗口标题有提示)。
 * 环境变量 CUBE_ALPHA 可改互补系数(默认 0.98)。
 *
 * 坐标约定(与 attitude.c 规范系一致): 机体 X=红 Y=绿 Z=蓝(重力+Z朝上)。
 * 解算世界系是 Z 天顶; OpenGL 场景是 Y 天顶(屏幕上方)——渲染前先施加
 * 预旋转 Rx(-90°) 对齐两个世界系, 再按 ZYX 欧拉(yaw→pitch→roll)施姿:
 * v' = Rx(-90°)·Rz·Ry·Rx·v。静止平放时: 蓝Z面朝上, 红X朝右, 绿Y指向屏幕里(前)。
 * 解算内核(校准/重映射/门限/欧拉速率/融合)移植自 attitude.c。
 * 
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <GLFW/glfw3.h>

/* ==================== 遥测包(与 attitude.c 一致) ==================== */

#define IMU_PKT_MAGIC     0x31554D49u   /* "IMU1" 角度包 44B */
struct imu_pkt {
    uint32_t magic;
    uint32_t seq;
    uint64_t t_us;
    float    roll, pitch, yaw;        /* deg */
    float    gx, gy, gz;              /* dps */
    float    temp_c;
} __attribute__((packed));

#define IMU_RAW_MAGIC     0x32554D49u   /* "IMU2" 原始包 30B */
struct imu_raw_pkt {
    uint32_t magic;
    uint32_t seq;
    uint64_t t_us;
    int16_t  v[7];                    /* ax ay az temp gx gy gz 原始计数 */
} __attribute__((packed));

/* ==================== 解算常数(与 attitude.c 一致) ==================== */

/* 与 attitude.c 发送端配置一致: ±8g / ±2000dps(改一处必须两处同改) */
#define ACCEL_LSB_PER_G   4096.0
#define GYRO_LSB_PER_DPS  16.4
#define DT_MIN_US   100
#define DT_MAX_US   10000
#define DT_GAP_US   10500
#define PITCH_CLAMP 85.0
#define PITCH_GATE_OFF 80.0
#define GATE_G      0.08
#define GATE_HYST   0.15
#define GATE_W      150.0
#define CAL_N       1500             /* 校准窗口样本数(~0.65s@2.3kHz) */

struct mount_preset {
    const char *name;
    const char *desc;
    int r[3][3];
};
static const struct mount_preset MOUNTS[] = {
    { "zp", "芯片+Z朝上",           {{ 1, 0, 0}, { 0, 1, 0}, { 0, 0, 1}} },
    { "zm", "芯片-Z朝上(反面朝上)", {{ 1, 0, 0}, { 0,-1, 0}, { 0, 0,-1}} },
    { "xp", "芯片+X朝上",           {{ 0, 0,-1}, { 0, 1, 0}, { 1, 0, 0}} },
    { "xm", "芯片-X朝上",           {{ 0, 0, 1}, { 0, 1, 0}, {-1, 0, 0}} },
    { "yp", "芯片+Y朝上",           {{ 1, 0, 0}, { 0, 0,-1}, { 0, 1, 0}} },
    { "ym", "芯片-Y朝上",           {{ 1, 0, 0}, { 0, 0, 1}, { 0,-1, 0}} },
};
#define N_MOUNTS (int)(sizeof(MOUNTS) / sizeof(MOUNTS[0]))

/* ==================== 全局状态 ==================== */

enum phase { PH_WAIT, PH_CAL, PH_LIVE };

static struct {
    int      phase;             /* PH_WAIT/CAL/LIVE */
    int      raw_mode;          /* 收到过 IMU2 包 */
    double   roll, pitch, yaw;  /* 当前姿态 deg(来自包或本机解算) */
    double   t_last_pkt;
    long     pkt_cnt, pps, pps_win_cnt;
    double   pps_win_t0;
    uint32_t last_seq;
    long     lost;

    /* ---- 原始模式: 流式校准 ---- */
    int      cal_try;           /* 第几个校准窗口 */
    int      cal_n;             /* 窗口内已收样本 */
    double   amin[3], amax[3], wmin, wmax;
    double   asum[3], wsum[3];
    int      mount_idx;         /* -1 未定 */

    /* ---- 原始模式: 滤波状态(解算在本机) ---- */
    double   bias[3], a0;
    double   eff_R[3][3];       /* 实际生效的重映射矩阵(预设或校准文件) */
    const struct mount_preset *mount;   /* 预设来源时非NULL */
    double   phi_f, the_f, psi_f;
    int      gate_on;
    int      have_prev_t;
    uint64_t prev_t_us;
    char     cal_info[128];     /* 校准结果一行字 */
    char     frame_desc[64];    /* 坐标系来源描述 */
} g;

/* 校准文件(accel_calib 产物)加载: R 3x3 + bias */
static double g_cal_R[3][3];
static double g_cal_bias[3];
static int    g_have_cal = 0;

static int load_cal_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256];
    int got_R = 0, got_b = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#')
            continue;
        if (sscanf(line, "R %lf %lf %lf %lf %lf %lf %lf %lf %lf",
                   &g_cal_R[0][0], &g_cal_R[0][1], &g_cal_R[0][2],
                   &g_cal_R[1][0], &g_cal_R[1][1], &g_cal_R[1][2],
                   &g_cal_R[2][0], &g_cal_R[2][1], &g_cal_R[2][2]) == 9)
            got_R = 1;
        else if (sscanf(line, "bias_g %lf %lf %lf",
                        &g_cal_bias[0], &g_cal_bias[1], &g_cal_bias[2]) == 3)
            got_b = 1;
    }
    fclose(f);
    if (!got_R)
        return -1;
    if (!got_b)
        g_cal_bias[0] = g_cal_bias[1] = g_cal_bias[2] = 0.0;
    g_have_cal = 1;
    return 0;
}

static double g_alpha = 0.98;
static double m_roll, m_pitch, m_yaw;   /* 手动角度(无数据时) */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ==================== 解算内核(移植自 attitude.c) ==================== */

static double wrap180(double a)
{
    a = fmod(a + 180.0, 360.0);
    if (a < 0)
        a += 360.0;
    return a - 180.0;
}

static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* 重映射: r 为 mount 预设(int 矩阵)或校准文件(任意 double 矩阵) */
static void remap_d(const double r[3][3], const double in[3], double out[3])
{
    for (int i = 0; i < 3; i++)
        out[i] = r[i][0] * in[0] + r[i][1] * in[1] + r[i][2] * in[2];
}

static void euler_rates(double phi, double theta, double p, double q, double r,
                        double *phid, double *thetad, double *psid)
{
    double s = q * sin(phi * M_PI / 180.0) + r * cos(phi * M_PI / 180.0);
    double t = tan(theta * M_PI / 180.0);
    double c = cos(theta * M_PI / 180.0);
    *phid   = p + s * t;
    *thetad = q * cos(phi * M_PI / 180.0) - r * sin(phi * M_PI / 180.0);
    *psid   = s / c;
}

/* 校准窗口收满且静止 → 算零偏/a0/mount, 进入 LIVE; 否则重开窗口 */
static void cal_finish(void)
{
    double am[3], wm[3];
    for (int k = 0; k < 3; k++) {
        am[k] = g.asum[k] / g.cal_n;
        wm[k] = g.wsum[k] / g.cal_n;
    }
    /* mount: 校准文件 > 参数指定 > 主轴+符号自动检测 */
    if (g_have_cal) {
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 3; k++)
                g.eff_R[i][k] = g_cal_R[i][k];
        snprintf(g.frame_desc, sizeof(g.frame_desc), "校准文件");
    } else {
        if (g.mount_idx < 0) {
            int axis = 0;
            double m0 = fabs(am[0]);
            if (fabs(am[1]) > m0) { axis = 1; m0 = fabs(am[1]); }
            if (fabs(am[2]) > m0) { axis = 2; m0 = fabs(am[2]); }
            double others[2];
            int j = 0;
            for (int k = 0; k < 3; k++)
                if (k != axis)
                    others[j++] = fabs(am[k]);
            double m1 = others[0] > others[1] ? others[0] : others[1];
            if (m1 / m0 > 0.5) {
                /* 斜装>26.6°: 无法定向, 拒绝并重开窗口 */
                printf("校准: 主轴不明确(次大/最大=%.2f) 请放平或用参数指定 mount\n",
                       m1 / m0);
                g.cal_try++;
                g.cal_n = 0;
                return;
            }
            g.mount_idx = (axis == 2) ? 0 : (axis == 0) ? 2 : 4;
            g.mount_idx += (am[axis] < 0 ? 1 : 0);
        }
        g.mount = &MOUNTS[g.mount_idx];
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 3; k++)
                g.eff_R[i][k] = g.mount->r[i][k];
        snprintf(g.frame_desc, sizeof(g.frame_desc), "mount=%s", g.mount->name);
    }
    double amc[3], wmc[3];
    remap_d(g.eff_R, am, amc);
    remap_d(g.eff_R, wm, wmc);
    for (int k = 0; k < 3; k++)
        g.bias[k] = wmc[k];
    g.a0 = sqrt(amc[0] * amc[0] + amc[1] * amc[1] + amc[2] * amc[2]);

    /* 滤波状态从当前 acc 角起步 */
    g.phi_f = atan2(amc[1], amc[2]) * 180.0 / M_PI;
    g.the_f = atan2(-amc[0],
                    sqrt(amc[1] * amc[1] + amc[2] * amc[2])) * 180.0 / M_PI;
    g.psi_f = 0.0;
    g.gate_on = 1;
    g.have_prev_t = 0;

    snprintf(g.cal_info, sizeof(g.cal_info),
             "%s 零偏(%.1f,%.1f,%.1f)dps a0=%.3fg",
             g.frame_desc, g.bias[0], g.bias[1], g.bias[2], g.a0);
    printf("校准完成: %s | %s\n", g.frame_desc, g.cal_info);
    g.phase = PH_LIVE;
}

/* 原始包逐个喂入: 校准期累积, LIVE 期跑互补滤波 */
static void feed_raw(const struct imu_raw_pkt *p)
{
    double a[3] = { p->v[0] / ACCEL_LSB_PER_G, p->v[1] / ACCEL_LSB_PER_G,
                    p->v[2] / ACCEL_LSB_PER_G };
    double w[3] = { p->v[4] / GYRO_LSB_PER_DPS, p->v[5] / GYRO_LSB_PER_DPS,
                    p->v[6] / GYRO_LSB_PER_DPS };
    /* 校准文件的加计零偏先扣除(对校准窗与滤波统一生效) */
    if (g_have_cal)
        for (int k = 0; k < 3; k++)
            a[k] -= g_cal_bias[k];

    if (g.phase != PH_LIVE) {
        /* ---- 校准累积窗口 ---- */
        if (g.cal_n == 0) {
            for (int k = 0; k < 3; k++) {
                g.amin[k] = g.amax[k] = a[k];
                g.asum[k] = 0.0;
                g.wsum[k] = 0.0;
            }
            g.wmin = g.wmax = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
        }
        double wn = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
        for (int k = 0; k < 3; k++) {
            if (a[k] < g.amin[k]) g.amin[k] = a[k];
            if (a[k] > g.amax[k]) g.amax[k] = a[k];
            g.asum[k] += a[k];
            g.wsum[k] += w[k];
        }
        if (wn < g.wmin) g.wmin = wn;
        if (wn > g.wmax) g.wmax = wn;
        g.cal_n++;

        if (g.cal_n >= CAL_N) {
            int still = (g.wmax - g.wmin) < 5.0;
            for (int k = 0; k < 3; k++)
                if (g.amax[k] - g.amin[k] >= 0.10)
                    still = 0;
            if (still) {
                cal_finish();
            } else {
                printf("校准窗口检测到运动, 重采 (第 %d 次)\n", ++g.cal_try);
                g.cal_n = 0;
            }
        }
        return;
    }

    /* ---- LIVE: 互补滤波(与 attitude.c 同次序), 重映射用 eff_R ---- */
    double ac[3], wc[3];
    remap_d(g.eff_R, a, ac);
    remap_d(g.eff_R, w, wc);
    double phi_a = atan2(ac[1], ac[2]) * 180.0 / M_PI;
    double the_a = atan2(-ac[0],
                         sqrt(ac[1] * ac[1] + ac[2] * ac[2])) * 180.0 / M_PI;
    double wb[3] = { wc[0] - g.bias[0], wc[1] - g.bias[1],
                     wc[2] - g.bias[2] };
    double wn = sqrt(wb[0] * wb[0] + wb[1] * wb[1] + wb[2] * wb[2]);
    double an = sqrt(ac[0] * ac[0] + ac[1] * ac[1] + ac[2] * ac[2]);

    double adev = fabs(an - g.a0);
    if (g.gate_on) {
        if (adev > GATE_HYST) g.gate_on = 0;
    } else {
        if (adev < GATE_G) g.gate_on = 1;
    }
    if (GATE_W > 0 && wn > GATE_W)
        g.gate_on = 0;
    if (fabs(g.the_f) > PITCH_GATE_OFF)
        g.gate_on = 0;

    if (!g.have_prev_t) {
        g.have_prev_t = 1;
        g.prev_t_us = p->t_us;
        return;    /* 滤波状态已在 cal_finish 以 acc 角起步 */
    }
    uint64_t raw_dt = p->t_us - g.prev_t_us;
    g.prev_t_us = p->t_us;
    if (raw_dt > DT_GAP_US || raw_dt == 0)
        return;    /* 断续/重复样本: 跳过积分 */

    double dts = clampd((double)raw_dt, DT_MIN_US, DT_MAX_US) * 1e-6;

    double pd, td, sd;
    euler_rates(g.phi_f, g.the_f, wb[0], wb[1], wb[2], &pd, &td, &sd);
    double phi_int = g.phi_f + pd * dts;
    double the_int = g.the_f + td * dts;
    if (g.gate_on) {
        double pa = phi_int + wrap180(phi_a - phi_int);
        g.phi_f = g_alpha * phi_int + (1.0 - g_alpha) * pa;
        double ta = the_int + wrap180(the_a - the_int);
        g.the_f = g_alpha * the_int + (1.0 - g_alpha) * ta;
    } else {
        g.phi_f = phi_int;
        g.the_f = the_int;
    }
    g.phi_f = wrap180(g.phi_f);
    g.the_f = clampd(g.the_f, -PITCH_CLAMP, PITCH_CLAMP);
    g.psi_f = wrap180(g.psi_f + sd * dts);

    g.roll = g.phi_f;
    g.pitch = g.the_f;
    g.yaw = g.psi_f;
}

/* ==================== UDP 接收 ==================== */

static int udp_listen(int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    int rcvbuf = 4 * 1024 * 1024;   /* 2.3kHz 突发余量 */
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        perror("bind");
        close(fd);
        return -1;
    }
    int nb = 1;
    ioctl(fd, FIONBIO, &nb);
    return fd;
}

static void udp_poll(int fd)
{
    int got = 0;
    for (;;) {
        uint8_t buf[512];   /* ESP32 批量发送: 一个报文最多 8×30B, 拆开逐包处理 */
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(fd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&src, &slen);
        if (n < 0)
            break;
        got = 1;
        if (n >= (ssize_t)sizeof(struct imu_raw_pkt) &&
            n % (ssize_t)sizeof(struct imu_raw_pkt) == 0 &&
            ((struct imu_raw_pkt *)buf)->magic == IMU_RAW_MAGIC) {
            /* 批量报文循环: 单包=1次, 批8=8次, 全部按序喂解算 */
            for (ssize_t off = 0; off + (ssize_t)sizeof(struct imu_raw_pkt) <= n;
                 off += (ssize_t)sizeof(struct imu_raw_pkt)) {
            const struct imu_raw_pkt *p = (const struct imu_raw_pkt *)(buf + off);
            if (!g.raw_mode) {
                g.raw_mode = 1;
                g.phase = PH_CAL;
                g.cal_n = 0;
                g.cal_try = 0;
                printf("识别原始数据流(IMU2): 本机解算模式, 请保持板子静止~1.5s\n");
            }
            if (g.raw_mode && g.last_seq != 0 &&
                p->seq > g.last_seq)
                g.lost += (long)(p->seq - g.last_seq - 1);
            else if (g.raw_mode && p->seq < g.last_seq)
                g.lost = 0;                     /* 发送端重启 */
            if (g.raw_mode)
                g.last_seq = p->seq;
            feed_raw(p);
            }
        } else if (n >= (ssize_t)sizeof(struct imu_pkt) &&
                   n % (ssize_t)sizeof(struct imu_pkt) == 0 &&
                   ((struct imu_pkt *)buf)->magic == IMU_PKT_MAGIC) {
            /* 批量报文循环(ESP32 板端解算批4发送): 单包 44B 也认, 向后兼容 */
            for (ssize_t off = 0; off + (ssize_t)sizeof(struct imu_pkt) <= n;
                 off += (ssize_t)sizeof(struct imu_pkt)) {
            const struct imu_pkt *p = (const struct imu_pkt *)(buf + off);
            if (g.raw_mode) {
                printf("切换为角度包(IMU1)模式\n");
                g.raw_mode = 0;
            }
            if (g.last_seq != 0 && p->seq > g.last_seq)
                g.lost += (long)(p->seq - g.last_seq - 1);
            else if (p->seq < g.last_seq)
                g.lost = 0;
            g.last_seq = p->seq;
            g.roll = p->roll;
            g.pitch = p->pitch;
            g.yaw = p->yaw;
            g.phase = PH_LIVE;
            }
        }
        g.pkt_cnt++;
        g.pps_win_cnt++;
    }
    if (got)
        g.t_last_pkt = now_s();
    double t = now_s();
    if (t - g.pps_win_t0 >= 1.0) {
        g.pps = g.pps_win_cnt;
        g.pps_win_cnt = 0;
        g.pps_win_t0 = t;
    }
}

/* ==================== 绘制 ==================== */

static void draw_axes(float len)
{
    glBegin(GL_LINES);
    glColor3f(1, 0.2f, 0.2f);
    glVertex3f(0, 0, 0); glVertex3f(len, 0, 0);
    glColor3f(0.2f, 1, 0.2f);
    glVertex3f(0, 0, 0); glVertex3f(0, len, 0);
    glColor3f(0.3f, 0.5f, 1);
    glVertex3f(0, 0, 0); glVertex3f(0, 0, len);
    glEnd();
}

static void draw_grid(void)
{
    glColor3f(0.35f, 0.35f, 0.35f);
    glBegin(GL_LINES);
    for (float i = -4; i <= 4.01f; i += 1.0f) {
        glVertex3f(i, -2.2f, -4); glVertex3f(i, -2.2f, 4);
        glVertex3f(-4, -2.2f, i);  glVertex3f(4, -2.2f, i);
    }
    glEnd();
}

static void draw_cube(float s)
{
    glBegin(GL_QUADS);
    glColor3f(0.85f, 0.20f, 0.20f);                 /* +X */
    glVertex3f(s, -s, -s); glVertex3f(s, s, -s);
    glVertex3f(s, s, s);    glVertex3f(s, -s, s);
    glColor3f(0.55f, 0.10f, 0.45f);                 /* -X */
    glVertex3f(-s, -s, s); glVertex3f(-s, s, s);
    glVertex3f(-s, s, -s); glVertex3f(-s, -s, -s);
    glColor3f(0.20f, 0.80f, 0.25f);                 /* +Y */
    glVertex3f(-s, s, -s); glVertex3f(-s, s, s);
    glVertex3f(s, s, s);    glVertex3f(s, s, -s);
    glColor3f(0.85f, 0.75f, 0.15f);                 /* -Y */
    glVertex3f(-s, -s, s); glVertex3f(-s, -s, -s);
    glVertex3f(s, -s, -s); glVertex3f(s, -s, s);
    glColor3f(0.20f, 0.40f, 0.90f);                 /* +Z */
    glVertex3f(-s, -s, s); glVertex3f(s, -s, s);
    glVertex3f(s, s, s);    glVertex3f(-s, s, s);
    glColor3f(0.15f, 0.75f, 0.80f);                 /* -Z */
    glVertex3f(s, -s, -s); glVertex3f(-s, -s, -s);
    glVertex3f(-s, s, -s); glVertex3f(s, s, -s);
    glEnd();

    glColor3f(0.05f, 0.05f, 0.05f);
    glLineWidth(2.0f);
    glBegin(GL_LINES);
    static const float c[8][3] = {
        {-1,-1,-1},{1,-1,-1},{1,1,-1},{-1,1,-1},
        {-1,-1, 1},{1,-1, 1},{1,1, 1},{-1,1, 1},
    };
    static const int e[12][2] = {
        {0,1},{1,2},{2,3},{3,0},{4,5},{5,6},{6,7},{7,4},{0,4},{1,5},{2,6},{3,7},
    };
    for (int k = 0; k < 12; k++) {
        glVertex3f(s * c[e[k][0]][0], s * c[e[k][0]][1], s * c[e[k][0]][2]);
        glVertex3f(s * c[e[k][1]][0], s * c[e[k][1]][1], s * c[e[k][1]][2]);
    }
    glEnd();
    glLineWidth(1.0f);
}

static void draw_world_triad(void)
{
    /* 世界参考系(姿态解算约定 Z 天顶): 同样预转 -90°@X, 蓝Z朝上 */
    glPushMatrix();
    glTranslatef(-2.6f, -1.6f, 0);
    glRotatef(-90.0f, 1, 0, 0);
    glScalef(0.55f, 0.55f, 0.55f);
    draw_axes(1.0f);
    glPopMatrix();
}

/* ==================== 按键 ==================== */

static void on_key(GLFWwindow *w, int key, int scancode, int action, int mods)
{
    (void)scancode; (void)mods;
    if (action != GLFW_PRESS && action != GLFW_REPEAT)
        return;
    double step = 4.0;
    switch (key) {
    case GLFW_KEY_ESCAPE: glfwSetWindowShouldClose(w, 1); break;
    case GLFW_KEY_R: m_roll = m_pitch = m_yaw = 0; break;
    case GLFW_KEY_LEFT:  m_yaw += step; break;
    case GLFW_KEY_RIGHT: m_yaw -= step; break;
    case GLFW_KEY_UP:    m_pitch += step; break;
    case GLFW_KEY_DOWN:  m_pitch -= step; break;
    case GLFW_KEY_Q:     m_roll += step; break;
    case GLFW_KEY_E:     m_roll -= step; break;
    default: break;
    }
}

/* ==================== 主流程 ==================== */

static void set_perspective(int w, int h)
{
    float aspect = h > 0 ? (float)w / (float)h : 1.0f;
    float f = 1.0f / tanf(45.0f * 0.5f * 3.14159265f / 180.0f);
    float m[16] = { 0 };
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (100.0f + 0.1f) / (0.1f - 100.0f);
    m[11] = -1.0f;
    m[14] = 2.0f * 100.0f * 0.1f / (0.1f - 100.0f);
    glLoadMatrixf(m);
}

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : 7778;
    g.mount_idx = -1;
    if (argc > 2) {
        for (int i = 0; i < N_MOUNTS; i++)
            if (strcmp(argv[2], MOUNTS[i].name) == 0)
                g.mount_idx = i;
        if (g.mount_idx < 0) {
            /* 非预设名 → 当作 accel_calib 产出的校准文件 */
            if (load_cal_file(argv[2]) < 0) {
                fprintf(stderr,
                    "参数 '%s' 既不是 mount(zp|zm|xp|xm|yp|ym) 也不是可解析的校准文件\n",
                    argv[2]);
                return 1;
            }
            printf("已加载方向校准: %s (任意 3x3 矩阵, 覆盖 mount 预设)\n",
                   argv[2]);
        }
    }
    const char *ea = getenv("CUBE_ALPHA");
    if (ea)
        g_alpha = clampd(atof(ea), 0.5, 0.9995);

    if (!glfwInit()) {
        fprintf(stderr, "glfwInit 失败\n");
        return 1;
    }
    GLFWwindow *win = glfwCreateWindow(960, 720,
                                       "IMU cube — 等待数据…", NULL, NULL);
    if (!win) {
        fprintf(stderr, "创建窗口失败(检查 DISPLAY)\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(win);
    glfwSwapInterval(1);
    glfwSetKeyCallback(win, on_key);

    int fd = udp_listen(port);
    if (fd < 0)
        return 1;
    printf("监听 UDP :%d (自动识别 IMU1 角度包 / IMU2 原始包本机解算)\n", port);

    glEnable(GL_DEPTH_TEST);
    glClearColor(0.08f, 0.09f, 0.12f, 1);

    double t_title = 0;
    while (!glfwWindowShouldClose(win)) {
        udp_poll(fd);

        int w, h;
        glfwGetFramebufferSize(win, &w, &h);
        glViewport(0, 0, w, h);

        glMatrixMode(GL_PROJECTION);
        set_perspective(w, h);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glTranslatef(0, 0, -7.0f);

        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        draw_grid();
        draw_world_triad();

        int live = g.phase == PH_LIVE && (now_s() - g.t_last_pkt) < 0.5;
        double roll = live ? g.roll : m_roll;
        double pitch = live ? g.pitch : m_pitch;
        double yaw = live ? g.yaw : m_yaw;

        glPushMatrix();
        /* 世界系对齐: 解算是 Z 天顶约定(重力+Z, X右, Y前), 而 OpenGL 场景
         * 是 Y 天顶显示(屏幕上方=Y) —— 先绕X转-90°把机体 +Z 抬到屏幕上方、
         * +Y 指向屏幕里(前), 再施加 ZYX 姿态: v' = Rx(-90°)·Rz·Ry·Rx·v。
         * 少了这一步, 平放的模块(+Z朝上)会被画成 +Y 朝上, 整体差 90°。 */
        glRotatef(-90.0f, 1, 0, 0);
        glRotatef((float)yaw, 0, 0, 1);
        glRotatef((float)pitch, 0, 1, 0);
        glRotatef((float)roll, 1, 0, 0);
        draw_cube(1.1f);
        draw_axes(1.9f);
        glPopMatrix();

        double t = now_s();
        if (t - t_title > 0.25) {
            t_title = t;
            char title[192];
            if (live) {
                snprintf(title, sizeof(title),
                         "%s | R%+7.2f P%+7.2f Y%+7.2f | %ld pps | 丢包 %ld",
                         g.raw_mode ? "RAW→本机解算 LIVE" : "角度包 LIVE",
                         roll, pitch, yaw, g.pps, g.lost);
            } else if (g.phase == PH_CAL) {
                snprintf(title, sizeof(title),
                         "RAW→本机解算 校准中 %d/%d 样本(第%d窗)…请保持静止",
                         g.cal_n, CAL_N, g.cal_try + 1);
            } else if (g.pkt_cnt > 0) {
                snprintf(title, sizeof(title),
                         "断流(最后 %.1fs 前) | 方向键/Q/E 手动 | R 复位",
                         now_s() - g.t_last_pkt);
            } else {
                snprintf(title, sizeof(title),
                         "等待 UDP :%d … | 方向键/Q/E 手动 | R 复位", port);
            }
            glfwSetWindowTitle(win, title);
        }

        glfwSwapBuffers(win);
        glfwPollEvents();
    }

    printf("退出: 共 %ld 包, 丢包 %ld\n", g.pkt_cnt, g.lost);
    if (g.cal_info[0])
        printf("校准: %s\n", g.cal_info);
    close(fd);
    glfwDestroyWindow(win);
    glfwTerminate();
    return 0;
}

/*
 * attitude.c —— 树莓派 MPU-6050 (GY-521) 姿态解算与记录程序
 *
 * 两种工作模式:
 *  1) 姿态模式(默认): 板端校准 + 互补滤波输出 roll/pitch（+仅供参考的
 *     积分 yaw），可同时记录 CSV 供 analyze_attitude.py 离线分析，或按
 *     --udp 节流发送融合角(IMU1 包)给本机 cube_view
 *  2) 原始数据泵模式(--raw-udp): 不校准不滤波, 每个采样即发原始计数
 *     (IMU2 包, ~2.3kHz)，解算全部由接收端(本机 cube_view)完成
 *
 * 设计要点（与 README"姿态输出与评测"章节对应）:
 *  - 完整 ZYX 欧拉角速率运动学（不用简化积分: yaw+倾斜时简化漏项可达 ~28dps）
 *  - acc 修正门限锚定"校准期实测静态模长 a0"（本芯片有 ~8% 增益偏差，
 *    写死 |‖a‖-1g|<0.1g 会永不开启），带滞回 + 角速度/俯仰强制关
 *  - 融合前 ±180° 回绕，翻转测试不炸
 *  - 循环 ≥1kHz（芯片 1kHz 刷新: >1kHz 重复样本无害, <1kHz 丢样本有害），
 *    控制台打印按 -r 节流，CSV 全缓冲
 *  - CSV 三路角度并存（acc/gyro-only/fused）+ 头注释常数 → 支持离线 α 回放
 *
 * 编译: make attitude
 * 用法示例:
 *   ./attitude                          # 控制台 5Hz 打印姿态
 *   ./attitude -l test.csv -r 0         # 静默记录 CSV（循环最快，测试用）
 *   ./attitude --alpha 0.95 -l a95.csv  # 换互补系数
 *   ./attitude --mount zm               # 跳过自动检测，手动指定安装姿态
 *   ./attitude --raw-udp 192.168.4.12:7778   # 原始数据泵→本机解算(5Hz心跳打印)
 *   ./attitude --raw-udp 192.168.4.12:7778 -r 0   # 同上但完全静默(-r=打印Hz,0=闭嘴)
 *   ./attitude --udp 192.168.4.12:7778       # 融合角遥测→本机显示
 *
 * 注意: 同一 I2C 总线同一从机只能跑一个本程序实例（含 accel_calib），
 * 并发会互踩芯片寄存器指针（WHO_AM_I 读出乱值）甚至触发 Remote I/O error。
 *
 * I2C 访问辅助函数复制自 mpu6050.c（后者是含 main 的独立程序，不抽公共库）。
 *
 * 接线: VCC->Pin1(3.3V)  GND->Pin6  SDA->Pin3  SCL->Pin5, AD0 悬空(0x68)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <poll.h>
#include <getopt.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>

/* ==================== 总线与设备 ==================== */

#define I2C_BUS_DEFAULT "/dev/i2c-1"
#define MPU_ADDR        0x68    /* AD0 接 GND/悬空=0x68, 接 VCC=0x69 */

/* ==================== MPU-6050 寄存器（位域说明详见 mpu6050.c） ==================== */

#define REG_PWR_MGMT_1   0x6B
#define REG_PWR_MGMT_2   0x6C   /* 六轴传感器使能开关(按轴 DIS 位) */
#define REG_SMPLRT_DIV   0x19
#define REG_CONFIG       0x1A
#define REG_GYRO_CONFIG  0x1B
#define REG_ACCEL_CONFIG 0x1C
#define REG_ACCEL_XOUT_H 0x3B
#define REG_WHO_AM_I     0x75

/* 固定量程 ±8g / ±2000dps（VR 手柄: 挥臂 2~4g、快甩 ~1000dps 不削顶）。
 * 换量程务必与 mpu_open 的 GYRO_CONFIG/ACCEL_CONFIG 及 cube_view.c 同步改 */
#define ACCEL_LSB_PER_G   4096.0
#define GYRO_LSB_PER_DPS  16.4

#define DEG(x) ((x) * (180.0 / M_PI))
#define RAD(x) ((x) * (M_PI / 180.0))

/* ==================== 安装姿态预设 ====================
 * 规范系 = R · 原始机体系，规范系约定: 静止时重力读数在 +Z（+1g 向上）。
 * 6 个矩阵均为行列式 = +1 的真旋转（保手性）——只翻一个轴是镜像，是错的。
 *   zp: X=x  Y=y  Z=z   (恒等)
 *   zm: X=x  Y=-y Z=-z  (绕X转180°)
 *   xp: X=-z Y=y  Z=x   (绕Y转-90°)
 *   xm: X=z  Y=y  Z=-x  (绕Y转+90°)
 *   yp: X=x  Y=-z Z=y   (绕X转+90°)
 *   ym: X=x  Y=z  Z=-y  (绕X转-90°)
 */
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

/* 主轴+符号 → MOUNTS 下标: zp,zm=0,1  xp,xm=2,3  yp,ym=4,5
 * axis: 校准均值加速度的模最大轴(0=x,1=y,2=z); mean_axis: 该轴均值(定符号) */
static int mount_index(int axis, double mean_axis)
{
    int base = (axis == 2) ? 0 : (axis == 0) ? 2 : 4;
    return base + (mean_axis < 0 ? 1 : 0);
}

/* ==================== dt 处理 ====================
 * 原始间隔 clamp 到 [100,10000]µs 参与积分; 原始间隔 >10500µs 视为断续
 * (I2C 毛刺/调度停顿)，该样本跳过陀螺积分仅记录。CSV 记原始间隔，
 * 回放端按同样规则处理，保证 C/Python 逐位一致。 */
#define DT_MIN_US   100
#define DT_MAX_US   10000
#define DT_GAP_US   10500
#define DT_HIST_SZ  (DT_MAX_US + 1)   /* 直方图按 µs 分桶, 退出算中位/p99 */

#define PITCH_CLAMP 85.0              /* pitch 积分 clamp, 避开万向节锁 */
#define PITCH_GATE_OFF 80.0           /* |pitch|>此值强制关 acc 修正 */

/* ==================== UDP 遥测包 ====================
 * --udp IP:PORT 时按 --udp-rate 节流发送(默认100Hz)。
 * 固定小端打包(两端均为 x86-64/ARM 小端机), 魔数供接收端版本判别。 */
#define IMU_PKT_MAGIC 0x31554D49u     /* "IMU1" */
struct imu_pkt {
    uint32_t magic;
    uint32_t seq;
    uint64_t t_us;                    /* 相对启动 µs */
    float    roll, pitch, yaw;        /* 融合角 deg */
    float    gx, gy, gz;              /* 规范系去零偏角速度 dps */
    float    temp_c;
} __attribute__((packed));            /* 44 字节 */

/* --raw-udp 模式: 原始数据泵——不校准不滤波, 每个采样即发(无节流),
 * 解算全部由接收端(本机 cube_view)完成。发 int16 原始计数, 无换算损失。 */
#define IMU_RAW_MAGIC 0x32554D49u     /* "IMU2" */
struct imu_raw_pkt {
    uint32_t magic;
    uint32_t seq;
    uint64_t t_us;                    /* 相对启动 µs */
    int16_t  v[7];                    /* ax ay az temp gx gy gz 原始计数 */
} __attribute__((packed));            /* 30 字节 */

/* ==================== 底层 I2C 访问（复制自 mpu6050.c） ==================== */

/* 写单个寄存器: 一次事务发 [寄存器地址, 数据] 2 字节（详见 mpu6050.c） */
static int mpu_write_reg(int fd, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    if (write(fd, buf, 2) != 2) {
        fprintf(stderr, "写寄存器 0x%02X 失败: %s\n", reg, strerror(errno));
        return -1;
    }
    return 0;
}

/* 从 reg 连读 n 字节: 先 1 字节事务设寄存器指针, 再突发读（详见 mpu6050.c） */
static int mpu_read(int fd, uint8_t reg, uint8_t *buf, size_t n)
{
    if (write(fd, &reg, 1) != 1) {
        fprintf(stderr, "设寄存器 0x%02X 指针失败: %s\n", reg, strerror(errno));
        return -1;
    }
    if (read(fd, buf, n) != (ssize_t)n) {
        fprintf(stderr, "读寄存器 0x%02X 失败: %s\n", reg, strerror(errno));
        return -1;
    }
    return 0;
}

/* 连读 14 字节: ax ay az temp gx gy gz（大端补码，手动拼不依赖主机字节序） */
static int mpu_read_imu(int fd, int16_t v[7])
{
    uint8_t buf[14];
    if (mpu_read(fd, REG_ACCEL_XOUT_H, buf, sizeof(buf)) < 0)
        return -1;
    for (int i = 0; i < 7; i++)
        v[i] = (int16_t)((buf[2 * i] << 8) | buf[2 * i + 1]);
    return 0;
}

/* ==================== 时间与信号 ==================== */

/* 单调时钟 µs（不受 NTP 对时跳变影响）: 循环节拍/dt/遥测时间戳共用 */
static int64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static volatile sig_atomic_t g_running = 1;
/* SIGINT/SIGTERM 共用: 只置退出标志, 主循环正常收尾——
 * 保证 CSV/统计优雅落盘, timeout(1) 杀进程也不丢数据 */
static void on_sigint(int sig) { (void)sig; g_running = 0; }

/* ==================== 数学辅助 ==================== */

/* 回绕到 (-180,180]: 融合前对齐 acc 角与积分角防跨角灾难; 角度积分后防溢出 */
static double wrap180(double a)
{
    a = fmod(a + 180.0, 360.0);
    if (a < 0)
        a += 360.0;
    return a - 180.0;
}

/* 数值限幅: pitch 积分 clamp 到 ±85° 防万向节锁(tanθ 发散) */
static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* 规范系 = R · v: 把原始机体系向量(加计 g / 陀螺 dps)旋转到规范系
 * (重力+Z)。加计与陀螺必须用同一 R——刚体只有一个旋转 */
static void remap(const int r[3][3], const double in[3], double out[3])
{
    for (int i = 0; i < 3; i++)
        out[i] = r[i][0] * in[0] + r[i][1] * in[1] + r[i][2] * in[2];
}

/*
 * ZYX 欧拉角速率（角度制）: 由机体角速度 (p,q,r) 与当前 (phi,theta)
 * 求欧拉角变化率。完整版——简化直接积分在 yaw+倾斜时漏项可达 ~28dps。
 * phi/theta 的表达式不依赖 yaw，故 yaw 积分漂移不会污染 roll/pitch。
 */
static void euler_rates(double phi, double theta, double p, double q, double r,
                        double *phid, double *thetad, double *psid)
{
    double s = q * sin(RAD(phi)) + r * cos(RAD(phi));
    double t = tan(RAD(theta));
    double c = cos(RAD(theta));
    *phid   = p + s * t;
    *thetad = q * cos(RAD(phi)) - r * sin(RAD(phi));
    *psid   = s / c;
}

/* ==================== 启动校准 ====================
 * 采 cal_n 个样本:
 *   1) 静止判定: 各加计轴峰峰值 <0.1g 且 ‖ω‖ 峰峰值 <5dps，失败重采(至多3次)
 *   2) mount 检测: 平均加速度主轴 argmax|·| + 符号; 次大/最大 >0.5
 *      (斜装>26.6°) → 警告并 exit 2 提示 --mount
 *   3) 规范系下估陀螺零偏 b 与静态模长 a0（零偏温漂 ~0.01-0.05dps/°C，
 *      每次运行必校）。线性变换下"均值的映射=映射的均值"，先检 mount
 *      再对均值做重映射即可。
 */
struct calib {
    int    mount_idx;
    double bias[3];      /* 规范系 dps */
    double a0;           /* 静态模长 g（门限锚点，规避 8% 增益偏差） */
    double amean_raw[3]; /* 检测用原始均值 g */
};

/* 打开 I2C 总线并完成 MPU-6050 初始化(序列沿用 mpu6050.c):
 * open→I2C_SLAVE→WHO_AM_I 探测→唤醒/量程/DLPF 寄存器序列。
 * 成功返回 fd; 失败返回 -1(已打印原因并关闭 fd)。 */
static int mpu_open(const char *bus)
{
    int fd = open(bus, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "打开 %s 失败: %s\n", bus, strerror(errno));
        return -1;
    }
    if (ioctl(fd, I2C_SLAVE, MPU_ADDR) < 0) {
        perror("I2C_SLAVE");
        close(fd);
        return -1;
    }
    uint8_t who = 0;
    if (mpu_read(fd, REG_WHO_AM_I, &who, 1) < 0) {
        fprintf(stderr, "错误: 0x%02X 无应答，检查接线\n", MPU_ADDR);
        close(fd);
        return -1;
    }
    if (who != 0x68)
        printf("警告: WHO_AM_I=0x%02X（MPU-6050 应为 0x68），继续\n", who);

    mpu_write_reg(fd, REG_PWR_MGMT_1, 0x01);   /* 唤醒 + PLL 时钟 */
    /* 必须显式开全轴: 官方 inv 驱动 stop/解绑断电时置 0x6C=0x3F(六轴全禁用),
     * 残留到下次用户态接管 → 读数冻死(陀螺全0/加计停格/仅温度活)。
     * 2026-10-28 实测踩坑, 见 docs/官方inv-mpu6050驱动使用指南.md §6。 */
    mpu_write_reg(fd, REG_PWR_MGMT_2, 0x00);
    usleep(100000);
    mpu_write_reg(fd, REG_SMPLRT_DIV, 0x00);   /* 不分频: 1kHz 采样 */
    mpu_write_reg(fd, REG_CONFIG, 0x01);       /* DLPF=1: 188Hz 低通(延迟1.9ms, 低延迟优先) */
    mpu_write_reg(fd, REG_GYRO_CONFIG, 0x18);  /* ±2000dps: 快甩不削顶 */
    mpu_write_reg(fd, REG_ACCEL_CONFIG, 0x10); /* ±8g: 挥臂 2~4g 留余量 */
    return fd;
}

/* 启动校准: 采 cal_n 个静止样本解出 mount/零偏/a0, 填入 *cal。
 * fd: I2C 描述符; cal_n: 窗口样本数(~1ms/个); mount_manual: -1=自动检测,
 * >=0=手动指定的预设下标(斜放也能校准, 跳过歧义检测)。
 * 返回 0 成功; -1 通信错误或 3 次窗口均有运动。
 * 流程: 静止判定(失败重采)→mount(手动/主轴检测, 歧义 exit 2)→规范系零偏与 a0 */
static int do_calibrate(int fd, int cal_n, int mount_manual, struct calib *cal)
{
    for (int attempt = 1; attempt <= 3; attempt++) {
        printf("校准中: 采 %d 样本，请保持静止 (第 %d/3 次)...\n", cal_n, attempt);
        double amin[3] = { 1e9, 1e9, 1e9 }, amax[3] = { -1e9, -1e9, -1e9 };
        double wmin = 1e9, wmax = -1e9;
        double asum[3] = { 0, 0, 0 }, wsum[3] = { 0, 0, 0 };

        for (int i = 0; i < cal_n; i++) {
            int16_t v[7];
            if (mpu_read_imu(fd, v) < 0)
                return -1;
            double a[3] = { v[0] / ACCEL_LSB_PER_G, v[1] / ACCEL_LSB_PER_G,
                            v[2] / ACCEL_LSB_PER_G };
            double w[3] = { v[4] / GYRO_LSB_PER_DPS, v[5] / GYRO_LSB_PER_DPS,
                            v[6] / GYRO_LSB_PER_DPS };
            double wn = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
            for (int k = 0; k < 3; k++) {
                if (a[k] < amin[k]) amin[k] = a[k];
                if (a[k] > amax[k]) amax[k] = a[k];
                asum[k] += a[k];
                wsum[k] += w[k];
            }
            if (wn < wmin) wmin = wn;
            if (wn > wmax) wmax = wn;
            usleep(1000);   /* ~1kHz 校准采样 */
        }

        int still = (wmax - wmin) < 5.0;
        for (int k = 0; k < 3; k++)
            if (amax[k] - amin[k] >= 0.10)
                still = 0;
        if (!still) {
            fprintf(stderr, "校准窗口检测到运动，重采...\n");
            continue;
        }

        double am[3];
        for (int k = 0; k < 3; k++)
            am[k] = asum[k] / cal_n;
        memcpy(cal->amean_raw, am, sizeof(am));

        /* mount: 手动指定时跳过检测（斜放也能校准）；自动时主轴+符号检测 */
        if (mount_manual >= 0) {
            cal->mount_idx = mount_manual;
        } else {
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
                fprintf(stderr,
                    "错误: 安装主轴不明确 (次大/最大=%.2f, 斜装>26.6°)，"
                    "请用 --mount 手动指定\n", m1 / m0);
                exit(2);
            }
            cal->mount_idx = mount_index(axis, am[axis]);
        }

        /* 规范系零偏与 a0 */
        double wm[3] = { wsum[0] / cal_n, wsum[1] / cal_n, wsum[2] / cal_n };
        double amc[3], wmc[3];
        remap(MOUNTS[cal->mount_idx].r, am, amc);
        remap(MOUNTS[cal->mount_idx].r, wm, wmc);
        memcpy(cal->bias, wmc, sizeof(wmc));
        cal->a0 = sqrt(amc[0] * amc[0] + amc[1] * amc[1] + amc[2] * amc[2]);

        if (fabs(cal->a0 - 1.0) > 0.12)
            fprintf(stderr,
                "警告: 静态模长 a0=%.3fg 偏离 1g 超过 12%%（门限仍锚定 a0，不影响运行）\n",
                cal->a0);
        return 0;
    }
    fprintf(stderr, "错误: 3 次校准均检测到运动，请将模块静止后重试\n");
    return -1;
}

/* ==================== 主流程 ==================== */

/* 打印命令行帮助(-h) */
static void usage(const char *prog)
{
    fprintf(stderr,
        "用法: %s [-b 总线] [-r 打印Hz] [-n 次数] [-l CSV] [长选项]\n"
        "  -b BUS        I2C 设备          (默认 %s)\n"
        "  -r HZ         控制台打印频率    (默认 5; 0=静默, 循环最快)\n"
        "  -n N          读 N 次退出       (默认 0=无限, Ctrl-C 优雅退出)\n"
        "  -l FILE.csv   CSV 日志路径      (缺省不记录; 运行中按回车递增 marker 列)\n"
        "  --alpha A     互补系数          (默认 0.98; τ=α·dt/(1−α))\n"
        "  --mount M     auto|zp|zm|xp|xm|yp|ym (默认 auto)\n"
        "  --cal N       校准样本数        (默认 1000, 约 1s)\n"
        "  --no-cal      跳过校准(需配 --mount 与 --bias, 仅调试)\n"
        "  --bias BX,BY,BZ  手动陀螺零偏 dps\n"
        "  --gate G      acc 开门偏差 g    (默认 0.08, 相对实测静态模长)\n"
        "  --gate-hyst H acc 关门偏差 g    (默认 0.15, 滞回)\n"
        "  --gate-w W    角速度关门 dps    (默认 150; 0=禁用)\n"
        "  --udp IP:PORT UDP 遥测发送目标  (如 192.168.4.12:7778; 缺省不发)\n"
        "  --udp-rate H  发送节流 Hz       (默认 100)\n"
        "  --raw-udp IP:PORT 原始数据泵: 不校准不滤波, 每采样即发(~2.3kHz),\n"
        "                  解算由接收端完成(本机 cube_view 自动识别 IMU2 包)\n",
        prog, I2C_BUS_DEFAULT);
}

/* ==================== 启动子流程(参数解析/校准/CSV/UDP) ==================== */

/* 运行配置(命令行解析产物) */
struct cfg {
    const char *bus;
    double print_hz;        /* 控制台打印频率; 0=静默 */
    long   n_samples;       /* 0=无限 */
    const char *csv_path;   /* NULL=不记录 */
    double alpha;           /* 互补系数 */
    int    mount_idx;       /* -1=auto */
    int    cal_n;           /* 校准样本数 */
    int    no_cal;
    double bias[3];         /* 手动零偏 dps */
    double gate_g;          /* acc 门限开门偏差 g */
    double gate_hyst;       /* acc 门限关门偏差 g（滞回） */
    double gate_w;          /* 角速度强制关门 dps; 0=禁用 */
    char   udp_addr[96];    /* 空=不发; "IP:PORT" */
    double udp_rate;        /* 发送节流 Hz */
    int    raw_udp;         /* 1=原始数据泵模式(每采样即发, 不滤波) */
};

/* 解析命令行到 *cfg。
 * 返回 -1 继续; 否则为 main 应退出的码(-h=0, 参数错误=1)。 */
static int parse_args(int argc, char *argv[], struct cfg *cfg)
{
    static const struct option longopts[] = {
        { "alpha",     required_argument, NULL, 'A' },
        { "mount",     required_argument, NULL, 'M' },
        { "cal",       required_argument, NULL, 'C' },
        { "no-cal",    no_argument,       NULL, 'N' },
        { "bias",      required_argument, NULL, 'B' },
        { "gate",      required_argument, NULL, 'G' },
        { "gate-hyst", required_argument, NULL, 'H' },
        { "gate-w",    required_argument, NULL, 'W' },
        { "udp",       required_argument, NULL, 'U' },
        { "udp-rate",  required_argument, NULL, 'R' },
        { "raw-udp",   required_argument, NULL, 'Z' },
        { NULL, 0, NULL, 0 },
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "b:r:n:l:h", longopts, NULL)) != -1) {
        switch (opt) {
        case 'b': cfg->bus = optarg; break;
        case 'r': cfg->print_hz = atof(optarg); break;
        case 'n': cfg->n_samples = atol(optarg); break;
        case 'l': cfg->csv_path = optarg; break;
        case 'A': cfg->alpha = atof(optarg); break;
        case 'M':
            cfg->mount_idx = -2;
            for (int i = 0; i < N_MOUNTS; i++)
                if (strcmp(optarg, MOUNTS[i].name) == 0)
                    cfg->mount_idx = i;
            if (cfg->mount_idx == -2) {
                fprintf(stderr, "错误: 未知 mount '%s' (可选 zp|zm|xp|xm|yp|ym)\n", optarg);
                return 1;
            }
            break;
        case 'C': cfg->cal_n = atoi(optarg); break;
        case 'N': cfg->no_cal = 1; break;
        case 'B':
            if (sscanf(optarg, "%lf,%lf,%lf", &cfg->bias[0], &cfg->bias[1],
                       &cfg->bias[2]) != 3) {
                fprintf(stderr, "错误: --bias 格式应为 BX,BY,BZ\n");
                return 1;
            }
            break;
        case 'G': cfg->gate_g = atof(optarg); break;
        case 'H': cfg->gate_hyst = atof(optarg); break;
        case 'W': cfg->gate_w = atof(optarg); break;
        case 'U': {
            int port = 0;
            char host[80] = "";
            if (sscanf(optarg, "%79[^:]:%d", host, &port) != 2 || port <= 0) {
                fprintf(stderr, "错误: --udp 格式应为 IP:PORT (如 192.168.4.12:7778)\n");
                return 1;
            }
            snprintf(cfg->udp_addr, sizeof(cfg->udp_addr), "%s:%d", host, port);
            break;
        }
        case 'R': cfg->udp_rate = atof(optarg); break;
        case 'Z': {
            int port = 0;
            char host[80] = "";
            if (sscanf(optarg, "%79[^:]:%d", host, &port) != 2 || port <= 0) {
                fprintf(stderr, "错误: --raw-udp 格式应为 IP:PORT\n");
                return 1;
            }
            snprintf(cfg->udp_addr, sizeof(cfg->udp_addr), "%s:%d", host, port);
            cfg->raw_udp = 1;
            break;
        }
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 1;
        }
    }
    if (cfg->alpha <= 0 || cfg->alpha >= 1 || cfg->print_hz < 0 || cfg->cal_n < 10 ||
        (cfg->no_cal && cfg->mount_idx < 0)) {
        usage(argv[0]);
        return 1;
    }
    return -1;
}

/* 校准准备(三选一): 原始泵模式填中性默认(解算在接收端);
 * --no-cal 用手动 mount+零偏; 否则静态采样自动校准。
 * 成功后打印校准结果与互补滤波参数。返回 0 成功; -1 校准失败。 */
static int calib_prepare(int fd, const struct cfg *cfg, struct calib *cal)
{
    if (cfg->raw_udp) {
        cal->mount_idx = 0;
        cal->bias[0] = cal->bias[1] = cal->bias[2] = 0.0;
        cal->a0 = 1.0;
        memset(cal->amean_raw, 0, sizeof(cal->amean_raw));
        printf("原始数据泵模式: 不校准/不滤波, 每采样发送(30字节/包, ~2.3kHz)\n");
    } else if (cfg->no_cal) {
        cal->mount_idx = cfg->mount_idx;
        memcpy(cal->bias, cfg->bias, sizeof(cal->bias));
        cal->a0 = 1.0;
        memset(cal->amean_raw, 0, sizeof(cal->amean_raw));
        printf("跳过校准: mount=%s 零偏=%.2f,%.2f,%.2f a0=1.000(默认)\n",
               MOUNTS[cal->mount_idx].name, cal->bias[0], cal->bias[1], cal->bias[2]);
    } else if (do_calibrate(fd, cfg->cal_n, cfg->mount_idx, cal) < 0) {
        return -1;
    }

    if (!cfg->raw_udp) {
        printf("校准完成: mount=%s (%s)  原始均值 a=(%.2f,%.2f,%.2f)g\n",
               MOUNTS[cal->mount_idx].name, MOUNTS[cal->mount_idx].desc,
               cal->amean_raw[0], cal->amean_raw[1], cal->amean_raw[2]);
        printf("零偏 b=(%.2f,%.2f,%.2f)dps  静态模长 a0=%.3fg\n",
               cal->bias[0], cal->bias[1], cal->bias[2], cal->a0);
        printf("互补滤波: alpha=%.3f  τ(名义 1ms)=%.1f ms  (实测中位 dt 的 τ 见退出统计)\n",
               cfg->alpha, cfg->alpha / (1.0 - cfg->alpha));
    }
    return 0;
}

/* 打开 CSV 并写表头(1MB 全缓冲, 退出时落盘)。
 * 未配置路径或原始泵模式(列 schema 为姿态专用): *out=NULL, 返回 0;
 * 打开失败: 返回 -1(已打印, 调用方应退出)。 */
static int csv_open(const struct cfg *cfg, const struct calib *cal, FILE **out)
{
    *out = NULL;
    if (!cfg->csv_path)
        return 0;
    if (cfg->raw_udp) {
        printf("提示: --raw-udp 模式不支持 -l CSV 记录\n");
        return 0;
    }
    FILE *f = fopen(cfg->csv_path, "w");
    if (!f) {
        fprintf(stderr, "打开 %s 失败: %s\n", cfg->csv_path, strerror(errno));
        return -1;
    }
    setvbuf(f, NULL, _IOFBF, 1 << 20);   /* 1MB 全缓冲, 退出时 fflush */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(f,
        "# attitude v1  start_epoch=%ld  mount=%s  alpha=%.3f  tau_ms=%.1f\n"
        "# gyro_bias_dps=%.3f,%.3f,%.3f  acc_norm_static_g=%.3f"
        "  gate_g=%.3f  gate_hyst_g=%.3f  gate_w_dps=%.1f\n"
        "# dt_us 为实测原始间隔(未clamp); 列: i,t_us,dt_us,"
        "ax_g,ay_g,az_g(规范系,未去零偏),gx_dps,gy_dps,gz_dps(规范系,未去零偏),"
        "temp_c,roll_acc,pitch_acc,roll_g,pitch_g,yaw_g,roll_f,pitch_f,yaw_f,"
        "gate,marker; 首行 dt_us=0 为初始化样本\n",
        ts.tv_sec, MOUNTS[cal->mount_idx].name, cfg->alpha,
        cfg->alpha / (1.0 - cfg->alpha), cal->bias[0], cal->bias[1], cal->bias[2],
        cal->a0, cfg->gate_g, cfg->gate_hyst, cfg->gate_w);
    *out = f;
    return 0;
}

/* CSV 落盘并关闭(未启用则跳过) */
static void csv_close(FILE *csv, const char *path)
{
    if (!csv)
        return;
    fflush(csv);
    fclose(csv);
    printf("CSV 已落盘: %s\n", path);
}

/* 打开 UDP 发送 socket 并解析目标地址到 *dst。
 * 返回: fd(>=0) 就绪; -1 未配置地址(正常, 不发送); -2 出错(已打印, 调用方应退出)。 */
static int udp_open(const char *addr, struct sockaddr_in *dst)
{
    if (!addr || !addr[0])
        return -1;
    char host[64];
    int port;
    sscanf(addr, "%63[^:]:%d", host, &port);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("UDP socket");
        return -2;
    }
    dst->sin_family = AF_INET;
    dst->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &dst->sin_addr) != 1) {
        fprintf(stderr, "错误: UDP 地址 '%s' 无效\n", host);
        close(fd);
        return -2;
    }
    return fd;
}

/* 发一包遥测; fd<0 静默跳过。返回 1 已发 / 0 未发, 供调用方累计 udp_cnt */
static int udp_send(int fd, const struct sockaddr_in *dst,
                    const void *buf, size_t len)
{
    if (fd < 0)
        return 0;
    return sendto(fd, buf, len, 0, (const struct sockaddr *)dst, sizeof(*dst)) >= 0;
}

/* 非阻塞探 stdin: 有输入则 (*marker)++ 供人工分段; EOF/读错后置 *en=0 停止探测 */
static void marker_poll(int *en, int *marker)
{
    if (!*en)
        return;
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
    if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN)) {
        char tmp[64];
        ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
        if (n <= 0)
            *en = 0;
        else
            (*marker)++;
    }
}

/* dt 直方图(按 µs 分桶)累计出中位/p99: 反映循环抖动与调度质量 */
static void dt_quantiles(const uint32_t hist[DT_HIST_SZ], long total,
                         int64_t *med, int64_t *p99)
{
    *med = *p99 = 0;
    uint64_t acc = 0;
    for (int i = 0; i < DT_HIST_SZ; i++) {
        acc += hist[i];
        if (*med == 0 && acc >= (uint64_t)(total / 2))
            *med = i;
        if (acc >= (uint64_t)(total * 99 / 100)) { *p99 = i; break; }
    }
}

/* 主流程: 解析参数→芯片初始化→[校准]→[CSV/UDP 准备]→主循环→退出统计。
 * 主循环姿态模式每样本流水线(次序不可乱, 与 cube_view/回放端逐位一致):
 *   读14B→工程单位→规范系重映射→acc角→去零偏→门限判定(滞回+强制关)
 *   →dt(clamp/gap)→欧拉速率积分(gyro-only与fused各一份)→融合(±180°回绕)
 *   →marker→CSV→节流打印→UDP节流发送
 * 原始泵模式在读完 14B 后直接组包发送, 不进上述流水线。 */
int main(int argc, char *argv[])
{
    struct cfg cfg = {
        .bus = I2C_BUS_DEFAULT, .print_hz = 5.0, .n_samples = 0,
        .csv_path = NULL, .alpha = 0.98, .mount_idx = -1, .cal_n = 1000,
        .no_cal = 0, .bias = { 0, 0, 0 },
        .gate_g = 0.08, .gate_hyst = 0.15, .gate_w = 150.0,
        .udp_addr = "", .udp_rate = 100.0, .raw_udp = 0,
    };
    setvbuf(stdout, NULL, _IOLBF, 0);   /* 行缓冲: 管道下 stdout/stderr 不错序 */
    int rc = parse_args(argc, argv, &cfg);
    if (rc >= 0)
        return rc;

    /* ---- 打开总线与芯片初始化（序列沿用 mpu6050.c） ---- */
    int fd = mpu_open(cfg.bus);
    if (fd < 0)
        return 1;

    /* ---- 校准（原始数据泵模式跳过: 解算在接收端） ---- */
    struct calib cal;
    if (calib_prepare(fd, &cfg, &cal) < 0)
        return 1;
    const int (*R)[3] = MOUNTS[cal.mount_idx].r;

    /* ---- 打开 CSV（原始模式不支持: 列schema为姿态专用） ---- */
    FILE *csv;
    if (csv_open(&cfg, &cal, &csv) < 0)
        return 1;

    /* ---- UDP 遥测 socket ---- */
    struct sockaddr_in udp_dst = { 0 };
    int udp_fd = udp_open(cfg.udp_addr, &udp_dst);
    if (udp_fd == -2)
        return 1;
    if (udp_fd >= 0)
        printf("UDP %s: → %s %s\n", cfg.raw_udp ? "原始流" : "遥测",
               cfg.udp_addr,
               cfg.raw_udp ? "(30字节/包, 每采样即发)"
                           : "(44字节/包)");

    /* ---- 主循环状态 ----
     * *_g: gyro-only 积分角(对照通道, 静态σ最小但漂移无界)
     * *_f: 融合角(主输出); t0/t_prev/dt_last: 时序; dt_hist: 抖动直方图 */
    double phi_g = 0, the_g = 0, psi_g = 0;    /* gyro-only 积分 */
    double phi_f = 0, the_f = 0, psi_f = 0;    /* 融合 */
    int gate_on = 1;
    int marker = 0, marker_en = 1;             /* 回车递增 marker; stdin EOF 后禁用 */
    int64_t t_prev = 0, t0 = 0, dt_last = 0;
    long cnt = 0, csv_rows = 0, gate_cnt = 0, clamp_cnt = 0, gap_cnt = 0;
    long udp_cnt = 0;
    int64_t t_send = 0;
    const int64_t send_iv = udp_fd >= 0
        ? (int64_t)(1e6 / cfg.udp_rate) : -1;
    uint32_t udp_seq = 0;
    static uint32_t dt_hist[DT_HIST_SZ];
    int64_t next_print = 0;
    const int64_t print_iv = cfg.print_hz > 0
        ? (int64_t)(1e6 / cfg.print_hz) : -1;

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);   /* timeout(1) 默认发 SIGTERM, 同样优雅落盘 */
    if (cfg.print_hz > 0)
        printf("roll_f   pitch_f  yaw_f    | roll_a  pitch_a | roll_g  pitch_g "
               "| gate |a|   T(C)\n");

    while (g_running) {
        int64_t t = now_us();

        int16_t v[7];
        if (mpu_read_imu(fd, v) < 0)
            break;

        /* ---- 原始数据泵模式: 每采样即发, 不解算 ---- */
        if (cfg.raw_udp) {
            if (cnt == 0)
                t0 = t_prev = t;
            struct imu_raw_pkt rp = { 0 };
            rp.magic = IMU_RAW_MAGIC;
            rp.seq = udp_seq++;
            rp.t_us = (uint64_t)(t - t0);
            for (int k = 0; k < 7; k++)
                rp.v[k] = v[k];
            udp_cnt += udp_send(udp_fd, &udp_dst, &rp, sizeof(rp));
            if (print_iv > 0 && t - t0 >= next_print) {
                next_print += print_iv;
                double an2 = sqrt(pow(v[0] / ACCEL_LSB_PER_G, 2) +
                                  pow(v[1] / ACCEL_LSB_PER_G, 2) +
                                  pow(v[2] / ACCEL_LSB_PER_G, 2));
                printf("raw ax=%+6.3f ay=%+6.3f az=%+6.3fg | "
                       "gx=%+7.2f gy=%+7.2f gz=%+7.2fdps | |a|=%5.2f T=%5.1f\n",
                       v[0] / ACCEL_LSB_PER_G, v[1] / ACCEL_LSB_PER_G,
                       v[2] / ACCEL_LSB_PER_G,
                       v[4] / GYRO_LSB_PER_DPS, v[5] / GYRO_LSB_PER_DPS,
                       v[6] / GYRO_LSB_PER_DPS,
                       an2, v[3] / 340.0 + 36.53);
                fflush(stdout);
            }
            cnt++;
            if (cfg.n_samples > 0 && cnt >= cfg.n_samples)
                break;
            continue;
        }

        /* 工程单位 + 规范系重映射 */
        double a_raw[3] = { v[0] / ACCEL_LSB_PER_G, v[1] / ACCEL_LSB_PER_G,
                            v[2] / ACCEL_LSB_PER_G };
        double w_raw[3] = { v[4] / GYRO_LSB_PER_DPS, v[5] / GYRO_LSB_PER_DPS,
                            v[6] / GYRO_LSB_PER_DPS };
        double a[3], w[3];
        remap(R, a_raw, a);
        remap(R, w_raw, w);
        double temp = v[3] / 340.0 + 36.53;

        /* acc 角（重力 +Z 约定下的 ZYX 欧拉; 8% 共模增益在 atan2 中抵消） */
        double phi_a = DEG(atan2(a[1], a[2]));
        double the_a = DEG(atan2(-a[0], sqrt(a[1] * a[1] + a[2] * a[2])));

        /* 去零偏 */
        double wb[3] = { w[0] - cal.bias[0], w[1] - cal.bias[1],
                         w[2] - cal.bias[2] };
        double wn = sqrt(wb[0] * wb[0] + wb[1] * wb[1] + wb[2] * wb[2]);
        double an = sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);

        /* 门限: 滞回 + 角速度/俯仰强制关（锚定 a0 规避增益偏差） */
        double adev = fabs(an - cal.a0);
        if (gate_on) {
            if (adev > cfg.gate_hyst) gate_on = 0;
        } else {
            if (adev < cfg.gate_g) gate_on = 1;
        }
        if (cfg.gate_w > 0 && wn > cfg.gate_w)
            gate_on = 0;
        if (fabs(the_f) > PITCH_GATE_OFF)
            gate_on = 0;

        if (cnt == 0) {
            /* 首样本: 初始化状态，不积分 */
            t0 = t_prev = t;
            dt_last = 0;
            phi_g = phi_f = phi_a;
            the_g = the_f = the_a;
            psi_g = psi_f = 0.0;
        } else {
            int64_t raw_dt = t - t_prev;
            t_prev = t;
            dt_last = raw_dt;
            int is_gap = raw_dt > DT_GAP_US;
            int64_t dt = raw_dt;
            if (dt < DT_MIN_US) { dt = DT_MIN_US; clamp_cnt++; }
            if (dt > DT_MAX_US) { dt = DT_MAX_US; clamp_cnt++; }
            dt_hist[dt]++;   /* dt 已 clamp, 桶界内 */
            double dts = dt * 1e-6;

            if (!is_gap) {
                /* gyro-only 积分（完整欧拉运动学） */
                double pd, td, sd;
                euler_rates(phi_g, the_g, wb[0], wb[1], wb[2], &pd, &td, &sd);
                phi_g = wrap180(phi_g + pd * dts);
                the_g = clampd(the_g + td * dts, -PITCH_CLAMP, PITCH_CLAMP);
                psi_g = wrap180(psi_g + sd * dts);

                /* 融合支路 */
                euler_rates(phi_f, the_f, wb[0], wb[1], wb[2], &pd, &td, &sd);
                double phi_int = phi_f + pd * dts;
                double the_int = the_f + td * dts;
                if (gate_on) {
                    /* ±180° 回绕后再线性混合, 防跨角灾难 */
                    double pa = phi_int + wrap180(phi_a - phi_int);
                    phi_f = cfg.alpha * phi_int + (1.0 - cfg.alpha) * pa;
                    double ta = the_int + wrap180(the_a - the_int);
                    the_f = cfg.alpha * the_int + (1.0 - cfg.alpha) * ta;
                } else {
                    phi_f = phi_int;
                    the_f = the_int;
                }
                phi_f = wrap180(phi_f);
                the_f = clampd(the_f, -PITCH_CLAMP, PITCH_CLAMP);
                psi_f = wrap180(psi_f + sd * dts);
                gate_cnt += gate_on;
            } else {
                gap_cnt++;   /* 断续: 跳过积分, 角度保持, 仅记录 */
            }
        }

        /* marker: 非阻塞探 stdin, 有输入则递增（供人工分段, 不影响节拍） */
        marker_poll(&marker_en, &marker);

        /* CSV 行（角度/加计/陀螺均为本样本最新值; dt_us 为原始间隔） */
        if (csv) {
            fprintf(csv,
                "%ld,%lld,%lld,%.5f,%.5f,%.5f,%.3f,%.3f,%.3f,%.2f,"
                "%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%d,%d\n",
                cnt, (long long)(t - t0), (long long)dt_last,
                a[0], a[1], a[2], w[0], w[1], w[2], temp,
                phi_a, the_a, phi_g, the_g, psi_g, phi_f, the_f, psi_f,
                gate_on, marker);
            csv_rows++;
        }

        /* 控制台节流打印（打缓存值, 不影响循环速率） */
        if (print_iv > 0 && t - t0 >= next_print) {
            next_print += print_iv;
            printf("%+8.3f %+8.3f %+8.3f | %+7.2f %+7.2f | %+7.2f %+7.2f | "
                   "%d %5.2f %5.1f\n",
                   phi_f, the_f, psi_f, phi_a, the_a, phi_g, the_g,
                   gate_on, an, temp);
            fflush(stdout);
        }

        /* UDP 遥测节流发送（融合角 + 去零偏角速度, 规范系） */
        if (send_iv > 0 && t - t0 >= t_send) {
            t_send += send_iv;
            struct imu_pkt p = {
                .magic = IMU_PKT_MAGIC, .seq = udp_seq++,
                .t_us = (uint64_t)(t - t0),
                .roll = (float)phi_f, .pitch = (float)the_f,
                .yaw = (float)psi_f,
                .gx = (float)wb[0], .gy = (float)wb[1], .gz = (float)wb[2],
                .temp_c = (float)temp,
            };
            udp_cnt += udp_send(udp_fd, &udp_dst, &p, sizeof(p));
        }

        cnt++;
        if (cfg.n_samples > 0 && cnt >= cfg.n_samples)
            break;
    }

    /* ---- 退出统计 ----
     * dt 直方图(按 µs 分桶)累计出中位/p99: 反映循环抖动与调度质量;
     * gate 开启占比反映运动剧烈程度; τ 用实测中位 dt 算, 对照延迟测试 */
    double elapsed = (now_us() - t0) / 1e6;
    long total = cnt > 1 ? cnt - 1 : 1;
    int64_t med = 0, p99 = 0;
    dt_quantiles(dt_hist, total, &med, &p99);
    printf("\n共 %ld 次 / %.2fs, 实际 %.0f Hz | dt 中位=%lldµs p99=%lldµs | "
           "clamp %ld 次, gap %ld 次 | gate 开启 %.1f%% | CSV %ld 行"
           "%s%ld 包\n",
           cnt, elapsed, cnt > 1 ? (cnt - 1) / elapsed : 0.0,
           (long long)med, (long long)p99, clamp_cnt, gap_cnt,
           cnt > 1 ? 100.0 * gate_cnt / total : 0.0, csv_rows,
           udp_fd >= 0 ? " | UDP " : "", udp_cnt);
    if (med > 0)
        printf("τ(实测中位 dt) = %.1f ms\n",
               cfg.alpha / (1.0 - cfg.alpha) * med / 1000.0);

    csv_close(csv, cfg.csv_path);
    close(fd);
    if (udp_fd >= 0)
        close(udp_fd);
    return 0;
}

/*
 * mpu6050.c —— 树莓派 MPU-6050 (GY-521) I2C 读取程序（C 版）
 *
 * 与 mpu6050.py 功能一致，但无解释器开销，轮询频率能逼近总线极限
 * （100kHz 总线约 600Hz，400kHz 提速后实测 2313Hz）。
 *
 * 编译: make            （或 gcc -O2 -Wall -o mpu6050 mpu6050.c）
 * 用法:
 *   ./mpu6050                                # 默认 ±2g/±250dps, 5Hz 打印
 *   ./mpu6050 -r 200                         # 200Hz 打印
 *   ./mpu6050 -r 500 -n 2000                 # 高频跑 2000 次，看实测速率
 *   ./mpu6050 -a 8 -g 500 -c                 # 换量程 + 启动静置校准陀螺零偏
 *
 * 选项:
 *   -b BUS   I2C 总线设备   (默认 /dev/i2c-1)
 *   -a G     加计满量程      (2|4|8|16, 默认 2)
 *   -g DPS   陀螺满量程      (250|500|1000|2000, 默认 250)
 *   -r HZ    打印频率        (默认 5; 高于轮询能力时尽力跑, 退出时报实测频率)
 *   -c       启动时静置 2s 校准陀螺零偏（推荐做姿态前使用）
 *   -n N     读 N 次后退出   (默认 0 = 无限循环, Ctrl-C 退出并打印统计)
 *
 * 接线: VCC->Pin1(3.3V)  GND->Pin6  SDA->Pin3  SCL->Pin5, AD0 悬空(0x68)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>

/* ==================== 总线与设备 ==================== */

#define I2C_BUS_DEFAULT "/dev/i2c-1"
#define MPU_ADDR        0x68    /* AD0 接 GND/悬空=0x68, 接 VCC=0x69 */

/* ==================== MPU-6050 寄存器 ==================== */

/* 电源管理 (0x6B): bit7 软复位; bit6 SLEEP(上电默认休眠,不唤醒读数全0);
 *                  bit2:0 CLKSEL: 0=内部8MHz RC, 1=PLL(陀螺X轴参考,推荐) */
#define REG_PWR_MGMT_1   0x6B

/* 采样分频 (0x19): 采样率 = 陀螺输出率/(1+DIV);
 *                  陀螺输出率: DLPF关 8kHz / DLPF开 1kHz */
#define REG_SMPLRT_DIV   0x19

/* 配置 (0x1A): bit2:0 DLPF_CFG 低通档位
 *   0/7: 不滤波, 陀螺 8kHz(噪声大, 仅测速用)
 *   1~6: 带宽 188/98/42/20/10/5 Hz, 输出率固定 1kHz; 3=44Hz 常用
 *   加速度计低通与之联动 (DLPF=3 时加计带宽同为 44Hz) */
#define REG_CONFIG       0x1A

/* 陀螺量程 (0x1B): bit4:3 FS_SEL: 00=±250 01=±500 10=±1000 11=±2000 dps */
#define REG_GYRO_CONFIG  0x1B

/* 加计量程 (0x1C): bit4:3 AFS_SEL: 00=±2g 01=±4g 10=±8g 11=±16g */
#define REG_ACCEL_CONFIG 0x1C

/* 数据块起点 (0x3B): 从此连读 14 字节 = acc xyz + temp + gyro xyz,
 * 16 位补码、大端; 一次突发读保证 9 个量来自同一采样时刻 */
#define REG_ACCEL_XOUT_H 0x3B

/* 芯片 ID (0x75): 只读, 正品 MPU-6050 = 0x68 (换芯克隆板可能返回 0x70 等) */
#define REG_WHO_AM_I     0x75

/* ==================== 量程换算表 ==================== */

struct fs_entry {
    int    range;    /* 满量程数值 */
    uint8_t reg_val; /* 写入 CONFIG 寄存器 bit4:3 的值 */
    double lsb;      /* 灵敏度: 原始计数/物理单位 */
};

/* 加计: ±2g 时 16384 LSB 对应 1g 重力 */
static const struct fs_entry ACCEL_FS[] = {
    {  2, 0x00, 16384.0}, {  4, 0x08, 8192.0},
    {  8, 0x10, 4096.0},  { 16, 0x18, 2048.0},
};
/* 陀螺: ±250dps 时 131 LSB 对应 1 deg/s */
static const struct fs_entry GYRO_FS[] = {
    { 250, 0x00, 131.0}, { 500, 0x08, 65.5},
    {1000, 0x10, 32.8},  {2000, 0x18, 16.4},
};
#define N_ACCEL_FS (sizeof(ACCEL_FS) / sizeof(ACCEL_FS[0]))
#define N_GYRO_FS  (sizeof(GYRO_FS) / sizeof(GYRO_FS[0]))

static const struct fs_entry *fs_lookup(const struct fs_entry *tbl, size_t n, int range)
{
    for (size_t i = 0; i < n; i++)
        if (tbl[i].range == range)
            return &tbl[i];
    return NULL;
}

/* ==================== 底层 I2C 访问 ==================== */

/* 写单个寄存器: 一次事务 2 字节 [寄存器地址, 数据],
 * 芯片收到第 1 字节设定内部指针, 第 2 字节写入该地址 */
static int mpu_write_reg(int fd, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    if (write(fd, buf, 2) != 2) {
        fprintf(stderr, "写寄存器 0x%02X 失败: %s\n", reg, strerror(errno));
        return -1;
    }
    return 0;
}

/* 从 reg 连读 n 个寄存器: 先 1 字节事务设指针, 再 n 字节突发读;
 * 两事务间芯片内指针保持, 每次都能定位到同一位置 */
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

/* 连读 14 字节完整快照: ax ay az temp gx gy gz (原始 LSB 计数)
 * I2C 数据是大端, 手动拼 16 位再转补码, 不依赖主机字节序 */
static int mpu_read_imu(int fd, int16_t v[7])
{
    uint8_t buf[14];
    if (mpu_read(fd, REG_ACCEL_XOUT_H, buf, sizeof(buf)) < 0)
        return -1;
    for (int i = 0; i < 7; i++)
        v[i] = (int16_t)((buf[2 * i] << 8) | buf[2 * i + 1]);
    return 0;
}

/* ==================== 时间工具 ==================== */

/* 单调时钟当前秒数（不受 NTP 对时跳变影响） */
static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* 睡 sec 秒（sec<=0 直接返回）；主循环用它扣掉耗时后睡剩余时间 */
static void sleep_s(double sec)
{
    if (sec <= 0)
        return;
    struct timespec ts = {
        .tv_sec = (time_t)sec,
        .tv_nsec = (long)((sec - (time_t)sec) * 1e9),
    };
    nanosleep(&ts, NULL);
}

/* Ctrl-C 置位退出标志, 让主循环正常收尾并打印统计 */
static volatile sig_atomic_t g_running = 1;
static void on_sigint(int sig) { (void)sig; g_running = 0; }

/* ==================== 主流程 ==================== */

static void usage(const char *prog)
{
    fprintf(stderr,
        "用法: %s [-b 总线] [-a 加计量程] [-g 陀螺量程] [-r 打印Hz] [-c] [-n 次数]\n"
        "  -b BUS   I2C 设备      (默认 %s)\n"
        "  -a G     加计满量程    (2|4|8|16, 默认 2)\n"
        "  -g DPS   陀螺满量程    (250|500|1000|2000, 默认 250)\n"
        "  -r HZ    打印频率      (默认 5)\n"
        "  -c       启动静置 2s 校准陀螺零偏\n"
        "  -n N     读 N 次退出   (默认无限, Ctrl-C 退出)\n",
        prog, I2C_BUS_DEFAULT);
}

int main(int argc, char *argv[])
{
    const char *bus = I2C_BUS_DEFAULT;
    int accel_g = 2, gyro_dps = 250, calib = 0;
    long n_samples = 0;      /* 0 = 无限 */
    double rate = 5.0;
    int opt;

    while ((opt = getopt(argc, argv, "b:a:g:r:n:ch")) != -1) {
        switch (opt) {
        case 'b': bus = optarg; break;
        case 'a': accel_g = atoi(optarg); break;
        case 'g': gyro_dps = atoi(optarg); break;
        case 'r': rate = atof(optarg); break;
        case 'n': n_samples = atol(optarg); break;
        case 'c': calib = 1; break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 1;
        }
    }

    const struct fs_entry *afs = fs_lookup(ACCEL_FS, N_ACCEL_FS, accel_g);
    const struct fs_entry *gfs = fs_lookup(GYRO_FS, N_GYRO_FS, gyro_dps);
    if (!afs || !gfs || rate <= 0) {
        usage(argv[0]);
        return 1;
    }

    /* 打开总线并绑定从机地址 */
    int fd = open(bus, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "打开 %s 失败: %s\n", bus, strerror(errno));
        return 1;
    }
    if (ioctl(fd, I2C_SLAVE, MPU_ADDR) < 0) {
        perror("I2C_SLAVE");
        return 1;
    }

    /* 探测设备: 读 WHO_AM_I, 无应答时 read 返回 -1(内核 -EREMOTEIO) */
    uint8_t who = 0;
    if (mpu_read(fd, REG_WHO_AM_I, &who, 1) < 0) {
        fprintf(stderr, "错误: 0x%02X 无应答，检查接线\n", MPU_ADDR);
        return 1;
    }
    if (who != 0x68)
        printf("警告: WHO_AM_I=0x%02X（MPU-6050 应为 0x68），继续\n", who);

    /* 上电初始化: 唤醒 -> 分频 -> 滤波 -> 量程 */
    mpu_write_reg(fd, REG_PWR_MGMT_1, 0x01);   /* 退出休眠 + PLL 时钟 */
    sleep_s(0.1);                              /* 等振荡器/PLL 稳定 */
    mpu_write_reg(fd, REG_SMPLRT_DIV, 0x00);   /* 不分频: 1kHz 内部采样 */
    mpu_write_reg(fd, REG_CONFIG, 0x03);       /* DLPF=3: 44Hz 低通 */
    mpu_write_reg(fd, REG_GYRO_CONFIG, gfs->reg_val);
    mpu_write_reg(fd, REG_ACCEL_CONFIG, afs->reg_val);

    /* 陀螺零偏校准: 静置取 200 次平均(单位 LSB), 之后每次读数先减掉 */
    double gx_off = 0, gy_off = 0, gz_off = 0;
    if (calib) {
        printf("陀螺零偏校准中，请保持模块静止 (2s) ...\n");
        long sx = 0, sy = 0, sz = 0;
        for (int i = 0; i < 200; i++) {
            int16_t v[7];
            mpu_read_imu(fd, v);
            sx += v[4]; sy += v[5]; sz += v[6];
            sleep_s(0.01);
        }
        gx_off = sx / 200.0; gy_off = sy / 200.0; gz_off = sz / 200.0;
        printf("陀螺零偏: gx=%.1f gy=%.1f gz=%.1f LSB\n", gx_off, gy_off, gz_off);
    }

    printf("量程: 加速度±%dg  陀螺±%ddps  打印%gHz  (Ctrl-C 退出)\n",
           accel_g, gyro_dps, rate);
    printf("ax(g)    ay(g)    az(g)   | gx(dps)  gy(dps)  gz(dps)  | T(C)\n");

    signal(SIGINT, on_sigint);

    long cnt = 0;
    double t0 = now_s();
    const double interval = 1.0 / rate;   /* 目标打印周期 */

    while (g_running) {
        double t_loop = now_s();
        int16_t v[7];
        if (mpu_read_imu(fd, v) < 0)
            break;

        /* 温度换算(datasheet): T(C) = TEMP_OUT/340 + 36.53 */
        double temp = v[3] / 340.0 + 36.53;
        printf("%+7.3f %+7.3f %+7.3f | %+8.2f %+8.2f %+8.2f | %6.2f\n",
               v[0] / afs->lsb, v[1] / afs->lsb, v[2] / afs->lsb,
               (v[4] - gx_off) / gfs->lsb, (v[5] - gy_off) / gfs->lsb,
               (v[6] - gz_off) / gfs->lsb, temp);

        cnt++;
        if (n_samples > 0 && cnt >= n_samples)
            break;
        /* 定节拍: 扣掉本轮耗时(含 printf), 睡剩余时间 */
        sleep_s(interval - (now_s() - t_loop));
    }

    /* 退出统计: 打印实际轮询频率, 便于和 bench_i2c_rate.py 的上限对照 */
    double elapsed = now_s() - t0;
    printf("\n共 %ld 次 / %.2fs, 实际 %.0f Hz\n", cnt, elapsed,
           elapsed > 0 ? cnt / elapsed : 0.0);

    close(fd);
    return 0;
}

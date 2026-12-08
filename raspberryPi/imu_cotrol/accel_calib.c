/*
 * accel_calib.c —— MPU-6050 加速度计方向校准（重力六面法）
 *
 * 解决的问题: mount 预设只有 6 个 90° 整档; 实际安装可能带任意旋转,
 * 渲染方块的姿态对不上手。本程序让用户按提示摆姿态, 从各姿态的
 * 重力读数反解出 **任意 3x3 旋转矩阵**(芯片系→用户机体系), 并测出
 * 每轴增益/零偏/非正交度。
 *
 * 原理:
 *   静止时加计读数 = 重力反方向(即"天顶"单位向量)在芯片系的投影。
 *   当用户机体 +X 朝上时, 读数 a_X 就是"用户X轴"在芯片系的方向向量;
 *   三个姿态(X朝上/Y朝上/Z朝上)给出用户三轴 → 正交化后得到旋转矩阵
 *   R(行为 v̂x,v̂y,v̂z): a_用户系 = R·a_芯片系 —— 与 mount 预设同构,
 *   但不限于 90° 档位。再配合三个反面姿态得零偏与增益:
 *     b = (a上+a下)/2,  gain = ‖a上−a下‖/2 (理想 1.000g)
 *   正交化用 Gram-Schmidt(v1 定, v2 去除 v1 分量, v3 去除两者分量),
 *   非正交偏差角单列报告。
 *
 * 用法(树莓派, 交互):
 *   ./accel_calib                # 六面校准 → 写 accel_cal.txt
 *   ./accel_calib --live         # 校准后实时验证(重力单位向量/roll/pitch)
 *   ./accel_calib --file cal.txt --live   # 只验证已有校准文件
 *   ./accel_calib --selftest     # 合成数据自检(不碰硬件)
 *
 * 输出 accel_cal.txt 被 cube_view.c 使用:
 *   ./cube_view 7778 accel_cal.txt   (第二个参数存在即作为校准文件)
 *
 * 注意: 重力只能定"哪边朝上"(2 自由度), 用户系内的 yaw 由你摆
 * "X朝上/Y朝上"两个姿态时自己定义——想让哪边是"前", 就把那边的轴
 * 朝上摆。陀螺轴不对齐无法用重力校准(需转台), 本程序不涉及。
 * I2C 访问辅助复制自 mpu6050.c。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>

#define I2C_BUS_DEFAULT "/dev/i2c-1"
#define MPU_ADDR        0x68

#define REG_PWR_MGMT_1   0x6B
#define REG_SMPLRT_DIV   0x19
#define REG_CONFIG       0x1A
#define REG_GYRO_CONFIG  0x1B
#define REG_ACCEL_CONFIG 0x1C
#define REG_ACCEL_XOUT_H 0x3B

#define ACCEL_LSB_PER_G  16384.0
#define SAMPLES_PER_POSE 1500     /* 每姿态 ~1.5s @1kHz */

static int mpu_write_reg(int fd, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return write(fd, buf, 2) == 2 ? 0 : -1;
}

static int mpu_read_accel(int fd, double a[3])
{
    uint8_t buf[6];
    if (write(fd, &(uint8_t){ REG_ACCEL_XOUT_H }, 1) != 1)
        return -1;
    if (read(fd, buf, 6) != 6)
        return -1;
    for (int i = 0; i < 3; i++) {
        int16_t v = (int16_t)((buf[2 * i] << 8) | buf[2 * i + 1]);
        a[i] = v / ACCEL_LSB_PER_G;
    }
    return 0;
}

/* ==================== 校准数据结构 ==================== */

struct cal {
    double R[3][3];      /* 芯片系→用户系: a_user = R·a_chip */
    double bias[3];      /* 芯片系零偏 g */
    double gain[3];      /* 用户系每轴增益 g(理想1.000) */
    double ortho_err[3]; /* 非正交偏差角 deg: xy,yz,zx */
    double resid_deg;    /* 各姿态残差最大值 deg */
    int    n_poses;      /* 实际完成姿态数 */
    char   date[32];
};

/* ==================== 交互采样 ==================== */

/* 采 SAMPLES_PER_POSE 个样本取均值; 静止检查: 各轴峰峰值<0.08g。
 * 返回 0 成功, 1 检测到运动(重试), -1 通信错误 */
static int sample_pose(int fd, double mean[3])
{
    double mn[3] = { 1e9, 1e9, 1e9 }, mx[3] = { -1e9, -1e9, -1e9 };
    double sum[3] = { 0, 0, 0 };
    for (int i = 0; i < SAMPLES_PER_POSE; i++) {
        double a[3];
        if (mpu_read_accel(fd, a) < 0)
            return -1;
        for (int k = 0; k < 3; k++) {
            if (a[k] < mn[k]) mn[k] = a[k];
            if (a[k] > mx[k]) mx[k] = a[k];
            sum[k] += a[k];
        }
        usleep(1000);
    }
    for (int k = 0; k < 3; k++)
        if (mx[k] - mn[k] >= 0.08)
            return 1;
    for (int k = 0; k < 3; k++)
        mean[k] = sum[k] / SAMPLES_PER_POSE;
    return 0;
}

/* 提示并采一个姿态; optional=1 时允许输 s 跳过; 返回 1已采 0跳过 -1错误 */
static int do_pose(int fd, const char *prompt, int optional, double mean[3])
{
    char line[32];
    for (;;) {
        printf("%s", prompt);
        if (optional)
            printf(" [回车=采样, s=跳过]");
        printf(" … ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin))
            return -1;
        if (optional && line[0] == 's')
            return 0;
        printf("  采样中(1.5s) 保持静止…\n");
        int rc = sample_pose(fd, mean);
        if (rc < 0) {
            fprintf(stderr, "  I2C 错误\n");
            return -1;
        }
        if (rc == 1) {
            printf("  检测到运动, 重试(先回车再放手)\n");
            continue;
        }
        printf("  完成: a=(%+.4f,%+.4f,%+.4f)g |a|=%.4f\n",
               mean[0], mean[1], mean[2],
               sqrt(mean[0] * mean[0] + mean[1] * mean[1] +
                    mean[2] * mean[2]));
        return 1;
    }
}

/* ==================== 数学 ==================== */

static void norm3(double v[3])
{
    double n = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (n < 1e-9)
        return;
    for (int k = 0; k < 3; k++)
        v[k] /= n;
}

static double dot3(const double a[3], const double b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Gram-Schmidt 正交化: v1 不动, v2 去除 v1 分量, v3 去除前两者 */
static void ortho3(double v1[3], double v2[3], double v3[3])
{
    double d;
    d = dot3(v2, v1);
    for (int k = 0; k < 3; k++)
        v2[k] -= d * v1[k];
    norm3(v2);
    d = dot3(v3, v1);
    for (int k = 0; k < 3; k++)
        v3[k] -= d * v1[k];
    d = dot3(v3, v2);
    for (int k = 0; k < 3; k++)
        v3[k] -= d * v2[k];
    norm3(v3);
}

/* 由六/三姿态解算校准。poses[i]=第i姿态均值, i: 0=X上 1=Y上 2=Z上
 * 3=X下 4=Y下 5=Z下 (下三面可缺, has[i]=0)
 * 顺序很重要: 零偏从上/下配对先解(不依赖方向), 再去零偏求方向向量,
 * 否则 ~0.03g 零偏会把方向污染 ~1° */
static void solve(struct cal *c, double poses[6][3], const int has[6])
{
    /* 1) 零偏/增益: b=(a上+a下)/2, gain=‖a上−a下‖/2 */
    for (int i = 0; i < 3; i++) {
        if (has[i] && has[i + 3]) {
            double d[3];
            for (int k = 0; k < 3; k++)
                d[k] = poses[i][k] - poses[i + 3][k];
            /* 零偏按芯片轴: 上/下均值的中点(三对应一致, 后者覆盖前者) */
            for (int k = 0; k < 3; k++)
                c->bias[k] = 0.5 * (poses[i][k] + poses[i + 3][k]);
            c->gain[i] = 0.5 * sqrt(dot3(d, d));
        }
    }
    if (!has[3] || !has[4] || !has[5]) {
        for (int k = 0; k < 3; k++)
            c->bias[k] = 0.0;
        for (int i = 0; i < 3; i++)
            c->gain[i] = sqrt(dot3(poses[i], poses[i]));
        printf("提示: 未做全六面, 零偏置0(方向可能带~1°误差)、增益按单面模长估计\n");
    }

    /* 2) 方向向量 = 去零偏后的三个"轴朝上"读数 */
    double v1[3], v2[3], v3[3];
    for (int k = 0; k < 3; k++) {
        v1[k] = poses[0][k] - c->bias[k];
        v2[k] = poses[1][k] - c->bias[k];
        v3[k] = poses[2][k] - c->bias[k];
    }
    /* 非正交偏差角(原始向量夹角与90°之差) */
    double ang_xy = acos(clampd(dot3(v1, v2), -1, 1)) * 180.0 / M_PI;
    double ang_yz = acos(clampd(dot3(v2, v3), -1, 1)) * 180.0 / M_PI;
    double ang_zx = acos(clampd(dot3(v3, v1), -1, 1)) * 180.0 / M_PI;
    c->ortho_err[0] = ang_xy - 90.0;
    c->ortho_err[1] = ang_yz - 90.0;
    c->ortho_err[2] = ang_zx - 90.0;

    /* 正交化 → R 的行 = 用户轴在芯片系的方向 */
    norm3(v1);
    ortho3(v1, v2, v3);
    /* 校验手性: 若 v1×v2 与 v3 反向(左手系), 翻 v3 —— 摆姿态时
     * X上/Y上/Z上天然构成右手系, 一般不会触发 */
    double cross[3] = {
        v1[1] * v2[2] - v1[2] * v2[1],
        v1[2] * v2[0] - v1[0] * v2[2],
        v1[0] * v2[1] - v1[1] * v2[0],
    };
    if (dot3(cross, v3) < 0)
        for (int k = 0; k < 3; k++)
            v3[k] = -v3[k];
    for (int k = 0; k < 3; k++) {
        c->R[0][k] = v1[k];
        c->R[1][k] = v2[k];
        c->R[2][k] = v3[k];
    }

    /* 3) 残差: 各姿态去零偏→R→应得 ±e_i, 偏差角 */
    c->resid_deg = 0;
    for (int i = 0; i < 6; i++) {
        if (!has[i])
            continue;
        double u[3];
        for (int k = 0; k < 3; k++)
            u[k] = poses[i][k] - c->bias[k];
        double e[3] = { 0, 0, 0 };
        e[i % 3] = (i < 3) ? 1.0 : -1.0;
        double cn[3];
        for (int r = 0; r < 3; r++)
            cn[r] = c->R[r][0] * u[0] + c->R[r][1] * u[1] + c->R[r][2] * u[2];
        norm3(cn);
        double errd = acos(clampd(dot3(cn, e), -1, 1)) * 180.0 / M_PI;
        if (errd > c->resid_deg)
            c->resid_deg = errd;
    }
}

static void report(const struct cal *c)
{
    printf("\n===== 校准结果 =====\n");
    printf("旋转矩阵 R (芯片系→用户系, a_user = R·a_chip):\n");
    for (int i = 0; i < 3; i++)
        printf("  %10.6f %10.6f %10.6f\n",
               c->R[i][0], c->R[i][1], c->R[i][2]);
    printf("零偏 b = (%+.4f, %+.4f, %+.4f) g\n",
           c->bias[0], c->bias[1], c->bias[2]);
    printf("增益 g = (%.4f, %.4f, %.4f)  (理想 1.000; 偏差即每轴灵敏度误差)\n",
           c->gain[0], c->gain[1], c->gain[2]);
    printf("非正交偏差: xy %+.2f°  yz %+.2f°  zx %+.2f°  (芯片轴向加工误差)\n",
           c->ortho_err[0], c->ortho_err[1], c->ortho_err[2]);
    printf("各姿态重力方向残差(最大): %.2f°  (<1.5° 为摆放合格)\n",
           c->resid_deg);
}

static int save_cal(const char *path, const struct cal *c)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "# accel_cal v1  date=%s  poses=%d\n", c->date, c->n_poses);
    fprintf(f, "R %.7f %.7f %.7f  %.7f %.7f %.7f  %.7f %.7f %.7f\n",
            c->R[0][0], c->R[0][1], c->R[0][2],
            c->R[1][0], c->R[1][1], c->R[1][2],
            c->R[2][0], c->R[2][1], c->R[2][2]);
    fprintf(f, "bias_g %.6f %.6f %.6f\n",
            c->bias[0], c->bias[1], c->bias[2]);
    fprintf(f, "gain_g %.6f %.6f %.6f\n",
            c->gain[0], c->gain[1], c->gain[2]);
    fclose(f);
    printf("已保存: %s\n", path);
    return 0;
}

static int load_cal(const char *path, struct cal *c)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#')
            continue;
        if (sscanf(line, "R %lf %lf %lf %lf %lf %lf %lf %lf %lf",
                   &c->R[0][0], &c->R[0][1], &c->R[0][2],
                   &c->R[1][0], &c->R[1][1], &c->R[1][2],
                   &c->R[2][0], &c->R[2][1], &c->R[2][2]) == 9)
            continue;
        if (sscanf(line, "bias_g %lf %lf %lf",
                   &c->bias[0], &c->bias[1], &c->bias[2]) == 3)
            continue;
        sscanf(line, "gain_g %lf %lf %lf",
               &c->gain[0], &c->gain[1], &c->gain[2]);
    }
    fclose(f);
    return 0;
}

/* ==================== 实时验证 ==================== */

static void live_verify(int fd, const struct cal *c)
{
    printf("实时验证: 倾斜板子看方向是否跟手 (Ctrl-C 退出)\n");
    printf("重力单位向量(用户系)      roll     pitch   | a |(应≈1)\n");
    while (1) {
        double a[3], u[3];
        if (mpu_read_accel(fd, a) < 0)
            break;
        for (int k = 0; k < 3; k++)
            a[k] -= c->bias[k];
        for (int r = 0; r < 3; r++)
            u[r] = c->R[r][0] * a[0] + c->R[r][1] * a[1] + c->R[r][2] * a[2];
        double n = sqrt(dot3(u, u));
        double roll = atan2(u[1], u[2]) * 180.0 / M_PI;
        double pitch = atan2(-u[0],
                        sqrt(u[1] * u[1] + u[2] * u[2])) * 180.0 / M_PI;
        printf("  (%+.3f,%+.3f,%+.3f)  %+8.2f°  %+8.2f°  %.4f\r",
               u[0] / n, u[1] / n, u[2] / n, roll, pitch, n);
        fflush(stdout);
        usleep(100000);
    }
    printf("\n");
}

/* ==================== 自检 ==================== */

static int selftest(void)
{
    /* 已知真值: 绕Z 30° + 绕X 10° 的旋转 + 零偏 + 每轴增益 */
    double cz = cos(30 * M_PI / 180), sz = sin(30 * M_PI / 180);
    double cx = cos(10 * M_PI / 180), sx = sin(10 * M_PI / 180);
    double Rt[3][3] = {             /* 真值 R (芯片→用户) */
        { cz, -sz, 0 },
        { sz * cx, cz * cx, -sx },
        { sz * sx, cz * sx, cx },
    };
    double b[3] = { 0.02, -0.03, 0.01 };
    double g[3] = { 1.04, 0.98, 1.10 };
    /* 生成六面观测: 用户系 ±e_i → 乘对角增益 → 芯片系(Rt 的逆=Rtᵀ) → 加零偏 */
    double poses[6][3];
    int has[6] = { 1, 1, 1, 1, 1, 1 };
    for (int i = 0; i < 6; i++) {
        double e[3] = { 0, 0, 0 };
        e[i % 3] = (i < 3) ? 1.0 : -1.0;
        for (int k = 0; k < 3; k++)
            e[k] *= g[k];                       /* 用户系增益 */
        for (int k = 0; k < 3; k++)             /* 用户→芯片: Rᵀ·e */
            poses[i][k] = Rt[0][k] * e[0] + Rt[1][k] * e[1] +
                          Rt[2][k] * e[2] + b[k];
    }
    struct cal c = { 0 };
    solve(&c, poses, has);
    /* 断言: c.R·(用户i轴在芯片系的真值方向) = e_i。
     * 用户i轴在芯片系方向 = Rtᵀ·e_i = Rt 的第 i 行(作为列向量) */
    int fail = 0;
    double worst = 0;
    for (int i = 0; i < 3; i++) {
        double v[3] = { 0, 0, 0 };
        for (int r = 0; r < 3; r++)
            for (int k = 0; k < 3; k++)
                v[r] += c.R[r][k] * Rt[i][k];   /* c.R · Rt_row_i */
        for (int r = 0; r < 3; r++)
            if (fabs(v[r] - (r == i ? 1.0 : 0.0)) > worst)
                worst = fabs(v[r] - (r == i ? 1.0 : 0.0));
    }
    double ang = asin(worst < 1 ? worst : 1) * 180.0 / M_PI;
    if (ang > 0.1) {
        printf("[selftest] 旋转恢复误差 %.3f° > 0.1°\n", ang);
        fail = 1;
    }
    for (int k = 0; k < 3; k++) {
        if (fabs(c.bias[k] - b[k]) > 0.005) {
            printf("[selftest] bias[%d] 恢复误差 %+.4f\n", k, c.bias[k] - b[k]);
            fail = 1;
        }
        if (fabs(c.gain[k] / g[k] - 1.0) > 0.01) {
            printf("[selftest] gain[%d] 恢复误差 %.3f%%\n",
                   k, 100 * (c.gain[k] / g[k] - 1.0));
            fail = 1;
        }
    }
    if (c.resid_deg > 0.1) {
        printf("[selftest] 残差 %.3f° > 0.1°\n", c.resid_deg);
        fail = 1;
    }
    if (!fail)
        printf("[selftest] 通过: 旋转恢复<0.1°, 零偏/增益/残差全达标\n");
    return fail;
}

/* ==================== 主流程 ==================== */

int main(int argc, char **argv)
{
    const char *file = "accel_cal.txt";
    int live = 0, self = 0, from_file = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--live")) live = 1;
        else if (!strcmp(argv[i], "--selftest")) self = 1;
        else if (!strcmp(argv[i], "--file") && i + 1 < argc) {
            file = argv[++i];
            from_file = 1;
        } else {
            fprintf(stderr, "用法: %s [--live] [--file cal.txt] [--selftest]\n",
                    argv[0]);
            return 1;
        }
    }
    if (self)
        return selftest();

    int fd = open(I2C_BUS_DEFAULT, O_RDWR);
    if (fd < 0 || ioctl(fd, I2C_SLAVE, MPU_ADDR) < 0) {
        perror("打开 I2C");
        return 1;
    }
    mpu_write_reg(fd, REG_PWR_MGMT_1, 0x01);
    usleep(100000);
    mpu_write_reg(fd, REG_SMPLRT_DIV, 0x00);
    mpu_write_reg(fd, REG_CONFIG, 0x03);
    mpu_write_reg(fd, REG_ACCEL_CONFIG, 0x00);

    struct cal c = { 0 };
    if (from_file) {
        if (load_cal(file, &c) < 0) {
            fprintf(stderr, "读取 %s 失败\n", file);
            return 1;
        }
        printf("已加载 %s\n", file);
        report(&c);
        if (live)
            live_verify(fd, &c);
        return 0;
    }

    printf("加速度计六面校准 —— 请按提示摆放板子(每个姿态回车后保持静止)\n");
    printf("定义你的机体坐标系: 想让哪条边是 X/Y, 就把那条边的轴朝上摆\n\n");

    double poses[6][3];
    int has[6] = { 0, 0, 0, 0, 0, 0 };
    static const char *names[6] = {
        "姿态1/6: 用户X轴朝上(板子右侧抬起90°)",
        "姿态2/6: 用户Y轴朝上(板子后侧抬起90°)",
        "姿态3/6: 用户Z轴朝上(正常平放, 元件面朝上)",
        "姿态4/6: 用户X轴朝下", "姿态5/6: 用户Y轴朝下", "姿态6/6: 用户Z轴朝下",
    };
    for (int i = 0; i < 6; i++) {
        char prompt[128];
        snprintf(prompt, sizeof(prompt), "%s", names[i]);
        int rc = do_pose(fd, prompt, i >= 3, poses[i]);
        if (rc < 0)
            return 1;
        has[i] = rc;
    }
    c.n_poses = has[0] + has[1] + has[2] + has[3] + has[4] + has[5];
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(c.date, sizeof(c.date), "%Y-%m-%d %H:%M", &tmv);

    solve(&c, poses, has);
    report(&c);
    save_cal(file, &c);

    printf("\n接下来: 本机 ./cube_view 7778 %s  即用此校准渲染\n", file);
    if (live)
        live_verify(fd, &c);
    close(fd);
    return 0;
}

# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## 项目与双机环境

树莓派 4B + MPU-6050 (GY-521) IMU 工具集。**双机工作流**：

- **开发机（本机，x86）**：编辑代码、编译/运行 `cube_view`（OpenGL 查看器，需 GLFW 桌面）、跑 Python 分析
- **开发板（x32@192.168.4.18，aarch64，Ubuntu glibc 2.31）**：编译并运行所有碰 I2C 的程序（`/dev/i2c-1`，地址 0x68，用户 x32 在 i2c 组免 sudo）；板上部署目录 `/home/x32/Desktop/workplace/imu_cotrol`

- **ESP32-S3 子工程（PC 端专属）**：`kernal_linux/ESP32/`（本目录的**同级**）——ICM-42688 接入方案文档 + 可直接 `idf.py` 构建的 `icm42688_stream` 工程（WiFi UDP 发 IMU2 包直通 cube_view）；PC 上编辑/编译/烧录（CH340=`/dev/ttyUSB0`，用户在 dialout 组免 sudo），不涉及树莓派

本目录**不是 git 仓库**，无提交历史可查。

## 构建与同步

```bash
./sync_build.sh              # 默认远程编译: md5 对比→上传修改的源文件→板上 make
./sync_build.sh attitude     # 只编指定目标
./sync_build.sh -f           # 强制上传列表内全部文件
./sync_build.sh -c           # 交叉模式: 本机 aarch64-linux-gnu-gcc -static → 只传二进制
```

- 远程模式最稳（板子自己的 gcc，无 glibc 版本问题），日常用这个
- 交叉模式**必须 `-static`**：本机工具链 sysroot glibc ≥2.34 > 板上 2.31，动态链接会报 `GLIBC_2.34 not found`。工具链可用 `CROSS_CC`/`CROSS_CFLAGS` 环境变量覆盖
- `make`（在板上）编 mpu6050 / attitude / accel_calib；`make cube_view` 只在本机有效（无 glfw3 时 Makefile 会打印跳过）
- 无 lint/单测框架。**改代码后的回归检查**：
  ```bash
  python3 analyze_attitude.py --selftest   # 姿态回放合成数据回归
  ./accel_calib --selftest                 # 校准算法合成数据回归
  ```

## 架构

每个 C 程序都是**单文件自包含**，各自独立完成 open 总线 → 配芯片 → 读数，无共享库：

| 程序 | 运行位置 | 角色 |
|------|---------|------|
| `mpu6050.c` | 板 | 最简读数程序（±2g/±250dps，自洽） |
| `attitude.c` | 板 | 核心：互补滤波姿态解算 + CSV 记录 + UDP 遥测/原始泵 |
| `accel_calib.c` | 板 | 加计六面校准 → 任意 3×3 方向矩阵（accel_cal.txt） |
| `cube_view.c` | 本机 | UDP 接收 + 可选本机解算 + 3D 渲染 |
| `analyze_attitude.py` | 本机 | CSV 离线分析（延迟/精度指标、α 回放）；回放与 C 端逐步一致 |
| `bench_i2c_rate.py` | 板 | I2C 轮询速率基准（测完自动恢复项目配置） |
| `iio_udp_bridge.c` | 板 | IIO 数据流 → IMU2 UDP → 本机 cube_view（阻塞读 /dev/iio:device0，内核时间戳；帧布局/字节序**启动时从 scan_elements 自动识别**，官方 inv（大端）与自写 mpu6050_lab（小端）通吃） |
| `udp_check_server.py` | 板 | 板内回环验收（桥发 127.0.0.1，验数据指纹/时间戳间隔/丢包），驱动数据链排障用 |
| `kernel_lab/mpu_lab.sh` | 板 | 自写驱动七合一运维：load/unload/restart/status/attach/**install（量产化）**/uninstall，收摊顺序与板端接口怪癖内置 |

### attitude.c 数据流水线（顺序关键，勿乱动）

读 14 字节突发（ACCEL_XOUT_H=0x3B，同一采样快照，大端 int16）→ mount 重映射到规范系 → 加计角 + gate（加速度模长门限带滞回）→ 陀螺完整 ZYX 运动学积分 → 融合前 ±180° 回绕 → 互补滤波 → CSV/打印/UDP。main() 已拆分：`mpu_open`（总线+芯片初始化）、`parse_args`、`calib_prepare`、`csv_open/close`、`udp_open/send`、`marker_poll` 等，但流水线循环体内的顺序不能改。

### 两种 UDP 遥测（cube_view 按 magic 自动识别，监听 :7778）

- `--udp IP:PORT`：44B 融合角包（magic 0x31554D49，100Hz 节流），板端校准+滤波
- `--raw-udp IP:PORT`：30B 原始包（magic 0x32554D49，每采样即发 ~2.2kHz），**解算在本机 cube_view 做**（板端 zero 状态，推荐调试用）
- 包头统一 `magic/seq/t_us`（小端）：seq 计丢包，t_us 供接收端算 dt

## ⚠️ 量程常量三处同步纪律

attitude.c 当前为 VR 手柄配置 ±8g / ±2000dps（`ACCEL_LSB_PER_G 4096.0` / `GYRO_LSB_PER_DPS 16.4`）。**换量程必须同步改三处**，否则数据全错且编译不报错：

1. `attitude.c`：`mpu_open()` 的 GYRO_CONFIG/ACCEL_CONFIG 写值 + 顶部换算常量
2. `cube_view.c`：顶部换算常量
3. `bench_i2c_rate.py`：末尾"恢复项目配置"块

`mpu6050.c` 和 `accel_calib.c` 自带 ±2g/16384 配置自洽，不受影响。完整寄存器含义与选型理由见 `docs/从I2C到姿态数据全链路.md`（§3.8 参数选型总表）。

## 板上操作注意

- **同一 I2C 总线同一从机只能跑一个主程序**：并发 attitude 会互踩寄存器指针（症状：WHO_AM_I 读出乱跳）。排查 `pgrep -x attitude`
- **官方 IIO 驱动（dtoverlay=imu6050-inv，2026-10-27 起）与 i2c-dev 用户态互斥**：绑定期间 i2cdetect 0x68 显示 UU、attitude.c 不可用。量程对齐 cube_view 需设 `in_accel_scale=0.002392`、`in_anglvel_scale=0.001064724`（重启后回默认，需重设）；回滚注释 usercfg.txt 的 dtoverlay 行。开流/排错速查见 `docs/MPU6050官方IIO驱动接通报告_2026-10-27.md` §7
- attitude 启动校准需静止 ~1.5s；斜装 >26.6° 自动检测拒绝并 exit 2，用 `--mount zm|zp|xp|xm|yp|ym` 手动指定（当前安装 zm）
- 本机芯片是廉价克隆：零偏偏大（gx≈-3.5dps）、合加速度增益偏差 ~4-8%，做姿态前必须走校准
- I2C 总线速率改配置在 `/boot/firmware/usercfg.txt`（`dtparam=i2c_arm_baudrate=400000`，已生效，重启才生效）；**别改 `/boot/config.txt`**，本机该文件是固件不读的无效残留
- yaw 仅陀螺积分无磁力计，漂移 ~4°/min 是正常现象，不是 bug

## 文档

- `docs/官方inv-mpu6050驱动使用指南.md`：官方驱动**操作手册**（安装/一键启动/读数据三方式/切换回滚/排错速查）
- `docs/从I2C到姿态数据全链路.md`：I2C 打开→寄存器初始化（逐寄存器详解+VR 选型理由）→读数据→UDP 全链路
- `docs/设备树与内核驱动实验指南.md`：DTS→hello 模块→自写 IIO 驱动教学线（含 DTB/overlay 原理详解）
- `docs/自写IIO驱动实验报告_2026-10-29.md`：自写驱动实验总结（8 坑复盘、60240B 账本、教学版 vs 主线对比）
- `docs/IIO驱动量产化与时间戳排障报告_2026-10-30.md`：时间戳恒零 bug（poll_chained 不调 primary）、回环排障方法学、量产三级台阶（depmod/udev/systemd）原理详解
- `../ESP32/ESP32接入ICM42688方案.md`：ESP32-S3 + ICM-42688 接入方案（接线与 6050 对照、寄存器三方核实地图、ESP-IDF 四阶段完整程序、WiFi UDP 直通 cube_view；WHO_AM_I=0x47 验货判据）
- `docs/MPU6050官方IIO驱动接通报告_2026-10-27.md`：官方驱动接通实战记录（四坑复盘）
- `docs/姿态评测交付记录_2026-10-24.md`：评测交付留档（P0-P5 测试规程在 README）
- `README.md`：硬件接线、各程序完整用法、实测数据

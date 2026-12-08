# imu_cotrol —— 树莓派 4B + MPU-6050 (GY-521) 工具集

## 硬件环境

- 主机: Raspberry Pi 4B，Ubuntu（kernel 5.4.0-1129-raspi），主机名 `x32-desktop`
- IMU: GY-521 模块（MPU-6050 芯片），I2C-1 总线，地址 **0x68**（AD0 悬空）
- 设备节点: `/dev/i2c-1`，属主 `root:i2c 660`，用户 `x32` 已在 `i2c` 组，**免 sudo 可读写**

## 接线（40-pin）

| GY-521 | 树莓派 | 说明 |
|--------|--------|------|
| VCC | Pin 1 (3.3V) | 推荐 3.3V；接 5V 会把 SDA/SCL 上拉到 5V，超树莓派耐压 |
| GND | Pin 6 (GND)  | |
| SDA | Pin 3 (GPIO2) | 板上已有 1.8kΩ 上拉 |
| SCL | Pin 5 (GPIO3) | 同上 |
| AD0 | 悬空 | 悬空/接地 = 0x68，接 VCC = 0x69 |
| XDA/XCL/INT | 不接 | 辅助 I2C / 中断，暂未使用 |

## 文件

| 文件 | 用途 |
|------|------|
| `mpu6050.py` | 持续读取加速度/陀螺/温度，零依赖 |
| `mpu6050.c` + `Makefile` | C 版读取程序，同功能，高频轮询能逼近总线极限 |
| `bench_i2c_rate.py` | I2C 轮询速率基准测试，零依赖 |
| `attitude.c` | 姿态解算与 CSV 记录（互补滤波，见下文专章） |
| `analyze_attitude.py` | 姿态 CSV 离线分析：延迟/精度指标 + α 回放 + 画图 |
| `cube_view.c` | 本机 OpenGL 立方体实时查看器（配 attitude --udp，见下文） |
| `accel_calib.c` | 加速度计重力六面校准（任意 3×3 方向矩阵+零偏/增益，见下文） |
| `iio_udp_bridge.c` | 内核 IIO 驱动数据流 → IMU2 UDP 桥接（配官方 inv-mpu6050 驱动，见下文"内核驱动通路"） |
| `start_iio.sh` | 上一键开流+启动桥接（含 stop 子命令），见"内核驱动通路" |

两个 Python 脚本都直接用 `fcntl.ioctl(fd, I2C_SLAVE, addr)` + `os.read/os.write`
访问总线，**不需要** `python3-smbus` / `smbus2`；C 版只用内核头文件
`<linux/i2c-dev.h>`，同样无第三方依赖。

## 用法

```bash
# 数据读取（默认 ±2g / ±250dps / 打印 5Hz）
python3 mpu6050.py

ACCEL_RANGE=8 GYRO_RANGE=500 python3 mpu6050.py   # 换量程
RATE=50 python3 mpu6050.py                        # 打印 50Hz
CALIB=1 python3 mpu6050.py                        # 启动静置 2s 校准陀螺零偏（推荐）

# 速率基准测试（每项 2 秒）
python3 bench_i2c_rate.py
DURATION=5 python3 bench_i2c_rate.py

# C 版本（在树莓派上编译运行，详见下文"C 版详细用法"）
make && ./mpu6050 -r 500 -n 2000

# 姿态输出与评测（详见下文"姿态输出与评测"）
make attitude && ./attitude -l test.csv -r 0        # 记录
python3 analyze_attitude.py test.csv --step --plot out.png   # 分析
```

---

## C 版详细用法（mpu6050.c）

与 `mpu6050.py` 功能一致，但无解释器开销，轮询频率能逼近总线极限。
只用内核头文件 `<linux/i2c-dev.h>`，无任何第三方依赖。

### 编译

```bash
make        # 等价于 gcc -O2 -Wall -Wextra -o mpu6050 mpu6050.c
./mpu6050
```

### 全部选项

| 选项 | 说明 | 默认值 |
|------|------|--------|
| `-b BUS` | I2C 总线设备 | `/dev/i2c-1` |
| `-a G` | 加计满量程：2 / 4 / 8 / 16 | 2 |
| `-g DPS` | 陀螺满量程：250 / 500 / 1000 / 2000 | 250 |
| `-r HZ` | 打印频率；设得高于轮询上限时尽力跑，退出时报实测值 | 5 |
| `-c` | 启动时静置 2s 校准陀螺零偏（做姿态前推荐） | 关 |
| `-n N` | 读 N 次后正常退出并打印统计 | 0 = 无限，Ctrl-C 退出 |
| `-h` | 打印帮助 | |

### 常用示例

```bash
./mpu6050                        # 默认 ±2g / ±250dps, 5Hz 打印
./mpu6050 -r 50                  # 50Hz 打印
./mpu6050 -r 500 -n 2000         # 目标 500Hz 跑 2000 次（测本机实际轮询能力）
./mpu6050 -c -a 8 -g 500         # 校准零偏 + 换 ±8g / ±500dps 量程
./mpu6050 -b /dev/i2c-0          # 指定其他总线
```

### 输出格式与退出统计

```
ax(g)    ay(g)    az(g)   | gx(dps)  gy(dps)  gz(dps)  | T(C)
 -0.566  +0.033  -0.888 |    -3.52    +0.58    -1.66 |  27.60
 ...
共 1500 次 / 3.10s, 实际 484 Hz     ← Ctrl-C 或 -n 计满后打印
```

- 加速度单位 g（±2g 档下 1g = 16384 LSB），角速度单位 deg/s，先扣零偏再换算
- 陀螺零偏未校准（没加 `-c`）时 gx≈-3.5 dps 属正常，见"传感器实测数据快照"
- 退出统计的实际频率可与 `bench_i2c_rate.py` 的轮询上限对照

实测：总线 400kHz 下 `-r 1000 -n 3000`（输出丢弃）跑出 **~897Hz**；纯轮询上限
2313Hz 见下文基准测试。（历史数据：100kHz 总线时代 `-r 500` 只能跑到 484Hz。）

注意：`RATE` 只控制**打印**频率，芯片内部采样率由 `SMPLRT_DIV` 决定（脚本默认
DLPF=3 + DIV=0 → 1kHz，总线提速到 400kHz 后轮询能力足以覆盖）。打印再快也只是重复数据。

---

## I2C 轮询速率基准测试说明

### 方法

1. **解除芯片侧限制**：唤醒芯片（PWR_MGMT_1=0x01）、关 DLPF（CONFIG=0，陀螺寄存器
   刷新率升到 8kHz）、SMPLRT_DIV=0。此时芯片不会成为瓶颈。
2. **忙循环计时**：在固定时长内死循环「写寄存器指针 → 连读 n 字节」，计数得到轮询
   频率上限。测三种帧长：1B / 6B（陀螺）/ 14B（acc+temp+gyro 完整快照）。
3. **换算总线占用**：一次事务 ≈ `9×(n+3)+2` bit（地址+寄存器号+重复起始+数据，各带
   ACK），实测频率 × 位宽 = 实际总线流量。
4. **恢复默认配置**：测完写回 DLPF=3、SMPLRT_DIV=0（1kHz 采样），避免影响后续数据脚本。

### 实测结果（2026-10-24）

| 帧长 | 100kHz 总线（默认） | 400kHz 总线（提速后） |
|------|-------------------|---------------------|
| 1 字节 (WHO_AM_I) | 2224 Hz（84 kbit/s） | 7291 Hz（277 kbit/s） |
| 6 字节 (陀螺 xyz) | 921 Hz（76 kbit/s） | 3982 Hz（331 kbit/s） |
| 14 字节 (完整快照) | **617 Hz**（96 kbit/s，总线打满） | **2313 Hz**（359 kbit/s） |

### 解读

- **100kHz 时 14 字节帧占用 96 kbit/s ≈ 总线打满**——瓶颈就是 I2C 总线速度，
  不是芯片，也不是 Python。
- **提到 400kHz 后瓶颈仍是总线**：14 字节帧理论极限 400k÷155bit≈2580Hz，
  实测 2313Hz 达到 90%；单字节帧只跑到理论值的 69%，帧越小主机固定开销
  （syscall + 驱动 + Python）占比越大。
- 轮询 1kHz 实测（含逐次打印开销）：**C 版 897Hz**（3000 次输出丢弃计耗时）、
  **Python 版 851Hz**（3 秒计数）——想纯跑满 1kHz 就少打印（每 N 次打 1 条或重定向）。
- 芯片侧的上限（datasheet）：陀螺寄存器 8kHz（关 DLPF）/ 1kHz（开 DLPF）；
  **加速度计固定 1kHz**。acc+gyro 组合数据的实际上限就是 **1kHz**，总线提速后
  轮询能力已稳稳覆盖。

### 想跑满 1kHz：提高总线速率（本机实际步骤）

本机 I2C 由 `/boot/firmware/syscfg.txt` 的 `dtparam=i2c_arm=on` 启用；用户改动
统一放 `/boot/firmware/usercfg.txt`（`config.txt` 会 include 它且排在 syscfg
之后，同名参数以它为准）。bcm2835 的 I2C 时钟是驱动 probe 时从设备树读入的，
**没有运行时开关，必须重启生效**：

```bash
echo 'dtparam=i2c_arm_baudrate=400000' | sudo tee -a /boot/firmware/usercfg.txt
sudo reboot
# 重启后验证:
python3 bench_i2c_rate.py    # 14字节帧应从 ~600Hz 升到 ~1.5-2kHz
```

⚠️ 注意：根目录下的 `/boot/config.txt`（19 字节小文件）不在 vfat 启动分区内，
固件不读它，是无效的残留文件——网上教程常让人改 `/boot/config.txt`，在本机
这是错的，别改错位置。

已生效（2026-10-24 实测）：14 字节帧 617 → **2313Hz**，轮询 1kHz 达成。配套地，
各脚本默认采样分频从 DIV=4（200Hz）改为 DIV=0（1kHz），与总线能力匹配，
否则 1kHz 轮询读到的 4/5 都是重复帧。详见上表。

### 注意事项

- **应用中别关 DLPF**。基准测试关 DLPF 只是为了解除芯片侧限制；实际使用请保持
  CONFIG=3（44Hz 低通），否则高频振动噪声会混叠进数据，姿态解算反而变差。
- 若采样率高于轮询频率会读到重复帧；若要"数据就绪才读"的驱动方式，需接 INT 引脚
  并启用 FIFO（FIFO 仅 1024 字节，1kHz×14B 下 ~73ms 不读就溢出，必须中断驱动）。
- MPU-6050 **没有 SPI 接口**，只有 I2C，速率天花板就由总线决定。
- 廉价 GY-521 克隆芯片常见：WHO_AM_I 可能不返回 0x68、零偏偏大（本机实测静止
  gx≈-3.5 dps）、合加速度增益偏差 ~8%。做姿态前务必 `CALIB=1` 校准零偏。

### 传感器实测数据快照（静止平放，2026-10-24）

```
ax=-0.320g  ay=-0.081g  az=-1.028g   (合加速度 ≈1.08g，重力在 -Z)
gx=-3.55 gy=+0.63 gz=-1.71 dps      (未校准零偏)
温度上电自热: 25.8°C → 26.4°C 缓升，正常
```

重力落在 -Z 说明模块当前放置方向 Z 轴朝下（或芯片丝印方向与预期不同），做姿态
解算时注意轴向定义。

---

## 姿态输出与评测（attitude.c + analyze_attitude.py）

> 交付状态、实测数字与开发问题留档见
> `docs/姿态评测交付记录_2026-10-24.md`。

互补滤波输出 roll/pitch（yaw 无磁力计不可观，仅陀螺积分供参考），CSV 记录
三路角度（acc / gyro-only / 融合）供离线分析"反应速度与准确性"。

### 原理与实现要点

- **完整 ZYX 欧拉角速率运动学**：简化积分在 yaw+倾斜时漏项可达 ~28dps
  （φ̇/θ̇ 不依赖 ψ，yaw 漂移不会污染 roll/pitch）
- **acc 修正门限锚定校准期实测静态模长 a₀**（本芯片 ~4-8% 增益偏差会让
  写死的 1g 门限永不开启），带滞回（0.08g 开 / 0.15g 关）+ ‖ω‖>150dps、
  |pitch|>80° 强制关
- **融合前 ±180° 回绕**：`φa' = φ_int + wrap180(φa − φ_int)`，跨 ±180° 不炸
- **启动校准**（1000 样本 ≈1s，须静止）：静止判定→安装姿态自动检测
  （加速度主轴；斜装 >26.6° 拒绝并提示 `--mount zp|zm|xp|xm|yp|ym` 手动指定，
  当前安装为 zm）→规范系零偏 b 与 a₀。6 个预设均为 det=+1 真旋转
- **循环 ≥1kHz**：芯片 1kHz 刷新，>1kHz 轮询重复样本无害（dt 真实）、
  <1kHz 丢样本有害。实测静默 `-r 0` 达 **1946Hz**（dt 中位 439µs）
- τ = α·dt/(1−α) 是速度/精度的旋钮：α=0.98@439µs → τ≈21.5ms

### attitude.c 用法

```bash
make attitude
./attitude                          # 控制台 5Hz 打印 roll/pitch/yaw
./attitude --mount zm -l test.csv -r 0     # 静默记录（测试用，循环最快）
./attitude --alpha 0.95 -l a95.csv         # 换互补系数
# 长选项: --mount --alpha --cal --no-cal --bias --gate --gate-hyst --gate-w
# 运行中按回车 → CSV marker 列 +1（人工分段用）；Ctrl-C/timeout 优雅落盘
```

### CSV 格式（20 列 + '#' 头注释）

头注释含运行配置（mount/α/零偏/a₀/门限）——离线回放的"单一事实来源"：
```
# attitude v1  start_epoch=...  mount=zm  alpha=0.980  tau_ms=49.0
# gyro_bias_dps=-3.56,-0.62,1.70  acc_norm_static_g=1.042  gate_g=0.080 ...
```
列: `i, t_us, dt_us, ax_g,ay_g,az_g(规范系,未去零偏), gx_dps,gy_dps,gz_dps(规范系,
未去零偏), temp_c, roll_acc,pitch_acc, roll_g,pitch_g,yaw_g, roll_f,pitch_f,yaw_f,
gate, marker`。dt_us 为**原始**间隔（回放端自行 clamp，保证 C/Python 逐位一致）。
体积 ~12MB/min。

### analyze_attitude.py 用法

```bash
python3 analyze_attitude.py test.csv                 # 质量门 + 末尾5s静态σ
python3 analyze_attitude.py test.csv --static 2,7    # 指定静态窗
python3 analyze_attitude.py test.csv --step --ref 0,30,0   # 阶跃指标+手机真值对照
python3 analyze_attitude.py test.csv --drift         # 漂移(°/min)
python3 analyze_attitude.py test.csv --sweep 0.9,0.95,0.98,0.99 --plot s.png
python3 analyze_attitude.py --selftest               # 合成数据回归(改代码后必跑)
```

指标定义：
- **Δt50 = t50(通道) − t50(gyro-only)**（同事件差分）：核心延迟指标。
  绝对 t50 含人手动作时长只作参考；差分把动作波形差异消掉一阶
- 事件检测：‖ω‖>30dps 持续 3 样本为起始；终值取运动结束后 0.2-0.6s 窗中位
- α 扫描是**同一份记录离线回放不同 α**（动作波形不可复现，重跑不可比）；
  回放与 C 逐步一致（实测最大差 <0.003°，门槛 0.01°）

### 测试规程（P0-P5）

| # | 动作 | 测什么 | 判据模板 |
|---|------|--------|---------|
| P0 | 每份 CSV 先过质量门 | 采集质量 | dt p99<2ms、≥900Hz |
| P1 | 手机水平仪 App 真值（翻转 180° 两次平均消手机自身零偏）；0/15/30/45° 每角 3 次放置×5s | **静态精度** | bias≤±1°，重复 σ≤0.3° |
| P2 | 手持快速抬起-保持 ×10（每段之间静止 ≥1s 供事件分割） | **差分延迟**/过冲/整定 | Δt50 中位+IQR |
| P3 | 水平静止→绕竖直轴转 90°→静止（保持水平！） | 运动学正确性 | φ,θ 全程 <±1°（简化积分会漂数度，这是杀手测试） |
| P4 | 桌面轻敲 / 拿起放下 | gate 行为 | 线加速度期 gate=0，融合角不被拽走 >2° |
| P5 | α 扫描（离线回放） | 速度-精度权衡 | σ vs Δt50 曲线对照 τ 理论 |

操作模板（P2 为例）：
```bash
./attitude --mount zm -l p2.csv -r 0 </dev/null &   # 静默记录
# …做 10 次"快速抬起保持"，每次间隔静止 1-2s…
kill -INT %1                                        # 优雅落盘
python3 analyze_attitude.py p2.csv --step --plot p2.png --json p2.json
```

### 本机已验证（2026-10-24）

- 静默 1946Hz（dt 中位 439µs / p99 956µs），质量门通过
- 静态 σ：acc 角 0.10°、gyro-only 0.005°、融合 0.04-0.045°（介于两者，符合理论）
- 回放一致性 <0.003°（门槛 0.01°），selftest 通过
- mount 自动检测对斜放 >26.6° 正确拒绝（exit 2 提示 --mount）

### 已知限制

- yaw 仅陀螺积分，分钟级漂移不可避免（无磁力计）
- 绝对延迟含 DLPF 44Hz 相位滞后 ≈4.9ms（差分指标已基本消除；需要更低可临时
  DLPF=1 对照）
- 寄存器轮询采样（要求循环 ≥1kHz）；FIFO/INT 驱动为后续改进
- 工作域 |pitch| ≤ 85°（万向节锁防护）

---

## 实时姿态可视化（attitude 或 iio_udp_bridge UDP → cube_view OpenGL）

cube_view 是接收端，支持三种数据源（都按 magic **自动识别**，默认监听 UDP :7778）：

```
模式A(推荐) 原始数据泵 + 本机解算:
  树莓派 attitude --raw-udp ──UDP 每采样即发 30B×2.2kHz──┐
                                                        ├─▶ 本机 cube_view
  树莓派 iio_udp_bridge ──UDP 30B×500Hz(内核中断驱动)──┘   静止校准(零偏/a0/mount)
   (两种泵协议完全相同, cube_view 零区分)                  + 互补滤波 + 渲染

模式B 角度遥测:
  树莓派 attitude --udp ──UDP 100Hz 44B 融合角──▶ 本机 cube_view 直接显示
   (板端校准+滤波)
```

### 启动

```bash
# 本机（192.168.4.12，需 GLFW 桌面）:
make cube_view && ./cube_view [端口] [mount]   # mount: auto(默认)|zp|zm|...
#   CUBE_ALPHA=0.95 ./cube_view 可改互补系数

# 树莓派（192.168.4.18）——模式A:
./attitude --raw-udp 192.168.4.12:7778
#   模式B: ./attitude --udp 192.168.4.12:7778 (可同时 -l x.csv)
#   ⚠️ -r 是控制台打印频率: 不带=每秒5行心跳; -r 0=完全静默(压测用,
#      运行中一个字不打≠卡死, 退出时才打统计行)
```

模式A 启动时板子静止 ~1.5s 完成本机校准（标题有进度提示；检测到运动会重采）。
按键：ESC 退出 | 方向键/Q,E 无数据时手动转 | R 复位。
窗口标题：`RAW→本机解算 LIVE | R P Y | pps | 丢包`。

### 方向校准（渲染跟手的关键）

mount 预设只有 6 个 90° 整档；安装带任意旋转时方块对不上手。用重力六面法
反解**任意 3×3 方向矩阵**（树莓派上交互执行）：

```bash
# 树莓派: 按提示摆 6 个姿态(前3个必做定义坐标系, 后3个可选测零偏/增益)
cd ~/Desktop/workplace/imu_cotrol && ./accel_calib
#   姿态1: 你想要的"X轴"朝上 ← 想让哪条边是右/前, 就把那条边抬朝上
#   姿态2: 你想要的"Y轴"朝上; 姿态3: 正常拿法元件面朝上(Z)
#   姿态4-6: 反面(可选, 建议做, 顺带测出每轴增益/零偏/非正交度)
./accel_calib --live       # 校准后实时验证: 倾斜板子看重力向量跟不跟手
# 把生成的 accel_cal.txt 拷到本机, 替换 mount 参数:
scp x32@192.168.4.18:~/Desktop/workplace/imu_cotrol/accel_cal.txt .
./cube_view 7778 accel_cal.txt
```

原理：静止时加计读数=天顶在芯片系的投影；"用户X朝上"姿态的读数即用户X轴
在芯片系的方向向量，三个姿态 Gram-Schmidt 正交化 → 旋转矩阵（先解零偏再求
方向，否则 ~0.03g 零偏污染方向 ~1°）。报告含：每轴增益（本机芯片实测
z≈1.10、xy≈1.04，克隆芯片常态）、零偏、非正交角、各姿态残差（<1.5° 摆放
合格）。`--selftest` 合成数据回归（改代码后必跑）。
注意：重力只能定"哪边朝上"，用户系内的 yaw 由姿态1/2 的摆法自己定义；
陀螺轴不对齐重力法测不了（需转台）。

### 遥测包格式（小端，两端一致）

| | IMU1 角度包 44B | IMU2 原始包 30B |
|---|---|---|
| 0 | u32 magic 0x31554D49 | u32 magic 0x32554D49 |
| 4 | u32 seq | u32 seq |
| 8 | u64 t_us | u64 t_us |
| 16 | f32×3 roll/pitch/yaw deg | i16×7 ax ay az temp gx gy gz 原始计数 |
| 28 | f32×3 gx/gy/gz dps | — |
| 40 | f32 temp_c | — |

seq 递增计丢包（seq 变小=发送端重启，重新统计）。

### 实测（2026-10-24）

- 模式A：2245 pps 稳定、丢包 0；**本机解算 vs Pi 端 attitude 独立解算交叉
  比对：R/P 差 <0.1°**（同一算法两种实现的移植验证）
- 模式B：100pps、11503 包 0 丢包
- 带宽：模式A ≈ 30B×2250/s ≈ 67 KB/s（0.5 Mbit/s），局域网无压力
- yaw 漂移 ~4°/min（无磁力计正常现象）：画面表现为方块绕竖直轴缓慢自转

### 注意

- **同一 I2C 总线同一从机只能跑一个主程序**：两个 attitude 并发会互踩芯片
  寄存器指针——症状是 WHO_AM_I 读出 0x00/0xCC 乱跳而数据读仍正常，
  且互相拉低速率（各分一半总线）。排查：`pgrep -x attitude`
- 模式A 下解算全在本机：Pi 端 zero 状态、重启泵无需重新校准（本机滤波状态
  保持，仅 seq 重置）；但本机 cube_view 重启才需要板子重新静止校准
- cube_view 仅本机编译（需 glfw3）；树莓派上 `make cube_view` 会提示跳过

---

## 内核驱动通路（官方 inv-mpu6050 + iio_udp_bridge → cube_view）

数据泵换成**内核官方驱动**：芯片 INT 硬件中断 → inv-mpu6050 驱动 → kfifo →
`/dev/iio:device0` 阻塞读。对比模式A的 `attitude --raw-udp`（用户态 I2C 盲轮询 +
用户态时间戳），dt 来自**内核时间戳**、CPU 零轮询；姿态解算/渲染仍全在本机
cube_view，UDP 协议不变。完整接通过程与踩坑实录见
`docs/MPU6050官方IIO驱动接通报告_2026-10-27.md`。

### 前置（一次性，已完成的可跳过）

```bash
# ① 设备树 overlay 声明器件(带 interrupts, 本内核 5.4 的驱动 probe 强制要求)
#    板上 kernel_lab/imu6050-inv.dts 已编好, 装配三步:
sudo cp ~/Desktop/workplace/imu_cotrol/kernel_lab/imu6050-inv.dtbo /boot/firmware/overlays/
grep -q imu6050-inv /boot/firmware/usercfg.txt || \
    echo 'dtoverlay=imu6050-inv' | sudo tee -a /boot/firmware/usercfg.txt
sudo reboot     # overlay 仅开机拼入, 必须重启

# ② INT 接线: GY-521 INT → 树莓派 Pin 7 (GPIO4)
#    (overlay 里 interrupts=<4 2>; 不接线 probe 也能过, 但没有数据流)

# 重启后确认: dmesg | grep -i mpu 无报错; ls /sys/bus/iio/devices/ 有 iio:device0
```

### 启动（每次开机后）

**为什么每次都要配置**：驱动 probe 每次开机把芯片重置成默认值（±2g/±250dps/50Hz），
sysfs 配置无持久化——"谁用谁配"是内核驱动模型的刻意设计（attitude.c 每次启动
也要 mpu_open() 重写五个寄存器，两者对称）。所以打包成一条命令：

```bash
# ── 板上: 一键(配置 IIO + 跑桥接) ──
sudo ~/Desktop/workplace/imu_cotrol/start_iio.sh                # 缺省发 192.168.4.12:7778
#   指定目标: sudo ./start_iio.sh 192.168.4.12 7779
#   停止:     sudo ./start_iio.sh stop   (杀桥接+关 buffer, 切 attitude 实验前用)

# ── 本机: 接收+解算+渲染(与模式A完全一样) ──
make cube_view && ./cube_view 7778            # 板子静止 ~1.5s 完成校准
#   方向校准/accel_cal.txt 用法见上节"方向校准", 两种泵通用
```

**脚本展开做的那些事（手敲版，调试时用）**：

```bash
cd /sys/bus/iio/devices/iio:device0
echo 0.002392    | sudo tee in_accel_scale     # → ±8g   (必须对齐 cube_view.c 常量 4096 LSB/g)
echo 0.001064724 | sudo tee in_anglvel_scale   # → ±2000dps (对齐 16.4 LSB/dps)
echo 500         | sudo tee sampling_frequency # 采样率上限 500Hz(驱动离散档)
for e in scan_elements/*_en; do echo 1 | sudo tee $e; done   # 开 6 通道+时间戳
echo 1 | sudo tee buffer/enable                 # 总闸: 开了它中断才跳、数据才流

sudo ~/Desktop/workplace/imu_cotrol/iio_udp_bridge              # 缺省发 192.168.4.12:7778
#   等价写法: iio_udp_bridge 192.168.4.12:7778 / iio_udp_bridge 192.168.4.12 7778
#   第二个位置参数可指定设备: iio_udp_bridge 192.168.4.12:7778 /dev/iio:device0
```

判断"活着"三件套：

| 看哪 | 正常 |
|---|---|
| `grep inv_mpu /proc/interrupts`（隔 2s 两次） | 计数每秒 +500（不涨=buffer 没开/INT 断了） |
| 桥接输出 | 每 200 包一行进度（500Hz 下 0.4s 一行） |
| cube_view 标题 | `RAW→本机解算 LIVE \| ~500 pps \| 丢包 0` |

### 注意

- **量程设置重启后回默认**（±2g/±250dps/50Hz），每次开机要重设上面三行 scale/frequency；
  漏设的症状是 cube_view 校准永远"检测到运动"（静止重力被算成 4g）
- **与 attitude.c 等用户态程序互斥**：驱动绑定 0x68 后 i2cdetect 显示 UU、
  attitude 打不开器件。回用户态通路：
  ```bash
  sudo sed -i '/imu6050-inv/s/^/#/' /boot/firmware/usercfg.txt && sudo reboot
  ```
- IIO buffer 的 s16 通道是**芯片原生大端**（时间戳才是小端）——自己写解析程序
  时按大端解，或直接看 `scan_elements/*_type` 的声明（`be:s16/16>>0`）
- 实测（2026-10-27）：499 pps、丢包 0、acc 模长 0.919g（克隆芯片 -8% 增益正常）

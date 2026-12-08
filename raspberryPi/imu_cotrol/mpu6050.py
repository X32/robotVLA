#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
MPU-6050 (GY-521) 读取脚本 —— 零依赖
直接通过 ioctl 访问 /dev/i2c-1，不需要 python3-smbus / smbus2。

接线: VCC->Pin1(3.3V)  GND->Pin6  SDA->Pin3  SCL->Pin5, AD0 悬空(地址 0x68)

用法:
    python3 mpu6050.py                  # 默认 ±2g / ±250dps, 5Hz 持续打印
    sudo python3 mpu6050.py             # /dev/i2c-1 无权限时
    ACCEL_RANGE=8 GYRO_RANGE=500 python3 mpu6050.py   # 换量程
    RATE=50 python3 mpu6050.py          # 50Hz 打印
    CALIB=1 python3 mpu6050.py          # 启动时静置 2s 校准陀螺零偏

注意: RATE 只控制打印频率；芯片内部采样率由 init() 里的 SMPLRT_DIV 决定
（默认 1kHz，总线提速 400kHz 后）。打印得再快也只会读到重复数据，轮询上限可用
bench_i2c_rate.py 实测（本机 100kHz 总线约 600Hz）。
"""
import fcntl
import os
import struct
import time

# ==================== 总线与设备 ====================

# I2C 总线设备节点。树莓派 40-pin 排针的 SDA1(Pin3)/SCL1(Pin5) 对应 i2c-1。
# 本机权限 root:i2c 660，用户 x32 在 i2c 组内，免 sudo 可读写
I2C_BUS = "/dev/i2c-1"

# MPU-6050 的 7 位 I2C 从机地址。
# AD0 引脚接 GND 或悬空 = 0x68；接 VCC = 0x69（两块板可挂在同一总线）
MPU_ADDR = 0x68

# ioctl 命令号（linux/i2c-dev.h）：绑定后续事务的目标从机地址。
# 打开总线后调用一次即可，之后该 fd 的所有 read/write 自动以该地址发事务
I2C_SLAVE = 0x0703

# ==================== MPU-6050 寄存器定义 ====================

# 电源管理寄存器 (0x6B)
#   bit7 DEVICE_RESET: 写 1 软复位
#   bit6 SLEEP:        1=休眠（芯片上电默认休眠！不唤醒读数全为 0）
#   bit5 CYCLE:        1=循环采样模式（低功耗）
#   bit2:0 CLKSEL:     时钟源: 0=内部 8MHz RC 振荡器; 1=PLL(陀螺 X 轴参考)
#                      PLL 精度更高，datasheet 推荐非休眠状态使用
#   init() 写 0x01 = 退出休眠 + 选 PLL 时钟
PWR_MGMT_1   = 0x6B

# 采样率分频寄存器 (0x19)，8 位
#   内部采样率 = 陀螺输出率 / (1 + SMPLRT_DIV)
#   陀螺输出率: DLPF 关(CONFIG=0/7)时 8kHz; DLPF 开(CONFIG=1~6)时 1kHz
#   init() 写 0: 不分频, DLPF 开启时 1kHz 内部采样（总线提速 400kHz 后的默认）
SMPLRT_DIV   = 0x19

# 配置寄存器 (0x1A)
#   bit2:0 DLPF_CFG 数字低通滤波器:
#     0/7: 不滤波，陀螺输出 8kHz（噪声大，仅测速时用）
#     1~6: 陀螺带宽 188/98/42/20/10/5 Hz，输出率固定 1kHz
#     3:   带宽 44Hz、延时约 5ms —— 人体运动/姿态解算的常用折中
#   加速度计低通与 DLPF_CFG 联动（DLPF=3 时加计带宽同为 44Hz）
CONFIG       = 0x1A

# 陀螺仪满量程配置 (0x1B)
#   bit4:3 FS_SEL: 00=±250 dps, 01=±500, 10=±1000, 11=±2000
#   量程越大能测的角速度越大，但分辨率越粗
GYRO_CONFIG  = 0x1B

# 加速度计满量程配置 (0x1C)
#   bit4:3 AFS_SEL: 00=±2g, 01=±4g, 10=±8g, 11=±16g
#   静态姿态测量用 ±2g 分辨率最好；冲击/振动场合再加大量程
ACCEL_CONFIG = 0x1C

# 加速度计 X 轴高字节 (0x3B)，14 字节连续数据块的起始:
#   [ax_H ax_L ay_H ay_L az_H az_L temp_H temp_L gx_H gx_L gy_H gy_L gz_H gz_L]
#   16 位二进制补码、大端序。寄存器指针读后自动 +1，
#   一次突发读即可拿到"同一时刻"的完整快照（分次读会产生时间错位）
ACCEL_XOUT_H = 0x3B

# 芯片 ID 寄存器 (0x75)，只读。正品 MPU-6050 返回 0x68；
# 换芯克隆板（MPU-6500/9250 等）可能返回 0x70/0x98，寄存器兼容可照常用
WHO_AM_I     = 0x75

# ==================== 量程换算表 ====================

# 量程(g): (FS_SEL 寄存器值, 灵敏度 LSB/g)
# 例: ±2g 时原始读数 16384 对应 1g（重力）
ACCEL_FS = {
    2:  (0x00, 16384.0),
    4:  (0x08,  8192.0),
    8:  (0x10,  4096.0),
    16: (0x18,  2048.0),
}

# 量程(deg/s): (FS_SEL 寄存器值, 灵敏度 LSB/(deg/s))
GYRO_FS = {
    250:  (0x00, 131.0),
    500:  (0x08,  65.5),
    1000: (0x10,  32.8),
    2000: (0x18,  16.4),
}


class MPU6050:
    """MPU-6050 最小驱动: 寄存器读写 + 14 字节快照读取"""

    def __init__(self, bus=I2C_BUS, addr=MPU_ADDR):
        # O_RDWR: 读数据、写配置寄存器都需要写权限
        self.fd = os.open(bus, os.O_RDWR)
        # 绑定从机地址，此后所有 read/write 自动以该地址发 I2C 事务
        fcntl.ioctl(self.fd, I2C_SLAVE, addr)

    def write_reg(self, reg, val):
        """写单个寄存器。

        一次事务发 2 字节 [寄存器地址, 数据]:
        芯片收到第 1 字节把内部指针指到 reg，第 2 字节写入该地址。
        """
        os.write(self.fd, bytes([reg, val]))

    def read_reg(self, reg, n):
        """从 reg 开始连读 n 个寄存器。

        第一次 os.write 是 1 字节事务，只设寄存器指针；
        第二次 os.read 是 n 字节突发读，从当前指针连续读 n 个。
        两事务之间芯片内指针保持不变，所以每次都能定位到同一位置。
        """
        os.write(self.fd, bytes([reg]))  # 设定寄存器指针
        return os.read(self.fd, n)

    def read_imu(self):
        """连读 14 字节: accel(x,y,z) + temp + gyro(x,y,z)。

        struct.unpack(">7h", ...): 大端序(>)、7 个有符号 16 位短整数(h)，
        顺序为 ax ay az temp gx gy gz。
        一次突发读保证 9 个量来自同一采样时刻——
        若分开读加速度和陀螺，高速运动下两段数据会存在时间错位。
        返回的是原始 LSB 计数，需除以灵敏度换算物理单位。
        """
        d = self.read_reg(ACCEL_XOUT_H, 14)
        return struct.unpack(">7h", d)  # ax ay az t gx gy gz

    def init(self, accel_g=2, gyro_dps=250, dlpf=3, rate_div=0):
        """上电初始化。上电默认休眠，必须先唤醒否则读数全为 0。

        accel_g / gyro_dps: 满量程（查 ACCEL_FS/GYRO_FS 表）
        dlpf:               DLPF_CFG 档位（默认 3 = 44Hz 低通）
        rate_div:           SMPLRT_DIV 分频值
        """
        self.write_reg(PWR_MGMT_1, 0x01)   # 唤醒，时钟源选陀螺 X 轴 PLL
        time.sleep(0.1)                    # 等待振荡器/PLL 稳定
        self.write_reg(SMPLRT_DIV, rate_div)  # DLPF 开时采样率 = 1kHz/(1+div)
        self.write_reg(CONFIG, dlpf)          # 数字低通档位
        self.write_reg(GYRO_CONFIG, GYRO_FS[gyro_dps][0])   # 陀螺量程
        self.write_reg(ACCEL_CONFIG, ACCEL_FS[accel_g][0])  # 加计量程


def main():
    # ---- 运行参数全部可用环境变量覆盖，不用改代码 ----
    accel_g = int(os.environ.get("ACCEL_RANGE", "2"))    # 加计满量程 g
    gyro_dps = int(os.environ.get("GYRO_RANGE", "250"))  # 陀螺满量程 dps
    rate = float(os.environ.get("RATE", "5"))            # 打印频率 Hz
    calib = os.environ.get("CALIB", "0") == "1"          # 是否校准陀螺零偏

    mpu = MPU6050()

    # ---- 验证芯片身份 ----
    who = mpu.read_reg(WHO_AM_I, 1)[0]
    if who != 0x68:
        print(f"警告: WHO_AM_I=0x{who:02X}（MPU-6050 应为 0x68，克隆芯片可能返回其他值），继续运行")

    mpu.init(accel_g, gyro_dps)

    # ---- 陀螺零偏校准（可选）----
    # MEMS 陀螺静止时输出不为 0（本机实测 gx≈-3.5 dps），做姿态积分前必须扣除。
    # 方法: 静置时连采 200 次(~2s)取平均作为零偏，之后每次读数先减掉它。
    # 注意: 校准期间模块不能动，否则零偏算错。
    gx_off = gy_off = gz_off = 0.0
    if calib:
        print("陀螺零偏校准中，请保持模块静止 (2s) ...")
        n = sx = sy = sz = 0
        for _ in range(200):
            _, _, _, _, gx, gy, gz = mpu.read_imu()
            sx += gx
            sy += gy
            sz += gz
            n += 1
            time.sleep(0.01)
        gx_off, gy_off, gz_off = sx / n, sy / n, sz / n  # 单位: LSB
        print(f"陀螺零偏: gx={gx_off:.1f} gy={gy_off:.1f} gz={gz_off:.1f} LSB")

    # ---- 主循环 ----
    afs = ACCEL_FS[accel_g][1]   # 灵敏度 LSB/g
    gfs = GYRO_FS[gyro_dps][1]   # 灵敏度 LSB/(deg/s)
    print(f"量程: 加速度±{accel_g}g  陀螺±{gyro_dps}dps  打印{rate}Hz  (Ctrl-C 退出)")
    print("ax(g)    ay(g)    az(g)   | gx(dps)  gy(dps)  gz(dps)  | T(C)")
    try:
        while True:
            t0 = time.monotonic()
            ax, ay, az, tr, gx, gy, gz = mpu.read_imu()
            # 温度换算（datasheet 公式）: 温度(C) = TEMP_OUT/340 + 36.53
            temp = tr / 340.0 + 36.53
            # 原始 LSB 除以灵敏度得物理单位；陀螺先减零偏(LSB)再换算
            print(f"{ax/afs:+7.3f} {ay/afs:+7.3f} {az/afs:+7.3f} | "
                  f"{(gx-gx_off)/gfs:+8.2f} {(gy-gy_off)/gfs:+8.2f} {(gz-gz_off)/gfs:+8.2f} | "
                  f"{temp:6.2f}", flush=True)
            # 按 RATE 定节拍: 扣掉本轮耗时，睡剩余时间
            dt = 1.0 / rate - (time.monotonic() - t0)
            if dt > 0:
                time.sleep(dt)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()

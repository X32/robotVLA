#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
MPU-6050 I2C 轮询速率基准测试 —— 零依赖（不需要 smbus/smbus2）

原理:
  1. 把芯片配置到"不受限"状态: 唤醒 + 关 DLPF + SMPLRT_DIV=0
     此时陀螺寄存器 8kHz 刷新（加计固定 1kHz），芯片侧不会成为瓶颈，
     测出来的就是 本机 I2C 总线 + 主机开销 的轮询上限。
  2. 忙循环连读寄存器 DURATION 秒并计数，得到每秒轮询次数。
  3. 分别测三种帧长: 1字节(寄存器) / 6字节(陀螺) / 14字节(acc+temp+gyro)。
  4. 测完恢复 mpu6050.py 的默认配置 (DLPF=3, SMPLRT_DIV=0)。

用法:
    python3 bench_i2c_rate.py              # 每项默认测 2 秒
    DURATION=5 python3 bench_i2c_rate.py   # 延长单次测试时间
"""
import fcntl
import os
import time

# ==================== 总线与设备 ====================

# I2C 总线设备节点。树莓派 40-pin 排针的 SDA1(Pin3)/SCL1(Pin5) 对应 i2c-1。
# 本机权限 root:i2c 660，用户 x32 在 i2c 组内，免 sudo 可读写
I2C_BUS = "/dev/i2c-1"

# MPU-6050 的 7 位 I2C 从机地址。
# AD0 引脚接 GND 或悬空 = 0x68；接 VCC = 0x69（i2cdetect 扫到的就是它）
MPU_ADDR = 0x68

# ioctl 命令号（见内核头文件 linux/i2c-dev.h）：绑定后续事务的目标从机地址。
# 打开总线后调用一次 fcntl.ioctl(fd, I2C_SLAVE, MPU_ADDR) 即可，
# 之后对该 fd 的所有 os.read/os.write 都自动以该地址发起 I2C 事务
I2C_SLAVE = 0x0703

# ==================== MPU-6050 寄存器定义 ====================

# 电源管理寄存器 (0x6B)
#   bit7 DEVICE_RESET: 写 1 软复位（所有寄存器回默认）
#   bit6 SLEEP:        1=休眠（上电默认就是休眠，不唤醒读数全为 0）
#   bit5 CYCLE:        1=循环模式（低功耗周期唤醒采样）
#   bit2:0 CLKSEL:     时钟源。0=内部 8MHz RC 振荡器；1=PLL，以陀螺 X 轴为参考
#                      （PLL 精度更高、抗抖动更好，datasheet 推荐非休眠时使用）
#   本脚本写 0x01 = 退出休眠 + 选 PLL 时钟
PWR_MGMT_1   = 0x6B

# 采样率分频寄存器 (0x19)，8 位
#   内部采样率 = 陀螺输出率 / (1 + SMPLRT_DIV)
#   陀螺输出率由 DLPF 决定（见 CONFIG）: 关 DLPF 时 8kHz，开 DLPF 时 1kHz
#   本脚本写 0x00 = 不分频，采样率取该模式下最大值
SMPLRT_DIV   = 0x19

# 配置寄存器 (0x1A)
#   bit2:0 DLPF_CFG 数字低通滤波器配置:
#     0 或 7: 陀螺不滤波，寄存器刷新率 8kHz（基准测试用它解除芯片侧限制）
#     1~6:    陀螺输出率固定降为 1kHz，带宽依次 188/98/42/20/10/5 Hz
#     3:      带宽 44Hz、延时约 5ms —— 日常姿态应用推荐值（测完恢复用）
#   注意: 加速度计的低通与 DLPF_CFG 联动（见 datasheet 寄存器描述），
#   DLPF_CFG=3 时加计带宽同样为 44Hz
CONFIG       = 0x1A

# 陀螺仪满量程配置 (0x1B)
#   bit4:3 FS_SEL: 00=±250 dps, 01=±500, 10=±1000, 11=±2000
#   灵敏度对应 131/65.5/32.8/16.4 LSB per deg/s
#   本脚本写 0x00 = ±250dps（测速与量程无关，取默认即可）
GYRO_CONFIG  = 0x1B

# 加速度计满量程配置 (0x1C)
#   bit4:3 AFS_SEL: 00=±2g, 01=±4g, 10=±8g, 11=±16g
#   灵敏度对应 16384/8192/4096/2048 LSB per g
#   本脚本写 0x00 = ±2g
ACCEL_CONFIG = 0x1C

# 加速度计 X 轴高字节 (0x3B)，也是 14 字节连续块的起始：
#   [ax_H ax_L ay_H ay_L az_H az_L temp_H temp_L gx_H gx_L gy_H gy_L gz_H gz_L]
#   全部为 16 位二进制补码、大端序（高字节在前）；寄存器指针读后自动 +1，
#   所以一次事务就能拿到"同一时刻"的加速度+温度+角速度快照
ACCEL_XOUT_H = 0x3B

# 陀螺仪 X 轴高字节 (0x43)，从这里连读 6 字节 = gx/gy/gz
GYRO_XOUT_H  = 0x43

# 芯片 ID 寄存器 (0x75)，只读。正品 MPU-6050 返回 0x68；
# 部分换芯克隆板（MPU-6500/9250 等）可能返回 0x70/0x98 等，但寄存器兼容可照常读
WHO_AM_I     = 0x75

# ==================== 测试项定义 ====================
# 每项: (打印说明, 起始寄存器, 帧长字节数)
#
# 一次"设指针+突发读"事务的总线位宽 ≈ 9*(n+3)+2 bit:
#   START + 7bit地址+W +ACK (9bit) + 8bit寄存器号 +ACK (9bit)
#   + 重复START + 7bit地址+R +ACK (9bit) + n×(8bit数据+ACK) + STOP
# 由此可反推理论极限: 100kHz 总线下 14 字节帧 ≈ 100k/155 ≈ 645Hz
TESTS = [
    ("单字节 (WHO_AM_I)",        WHO_AM_I,     1),
    ("6字节 (陀螺 xyz)",         GYRO_XOUT_H,  6),
    ("14字节 (acc+temp+gyro)",  ACCEL_XOUT_H, 14),
]

# 每个测试项的持续秒数，可通过环境变量覆盖: DURATION=5 python3 bench_i2c_rate.py
DURATION = float(os.environ.get("DURATION", "2"))


def write_reg(fd, reg, val):
    """写单个寄存器。

    一次事务发 2 字节 [寄存器地址, 数据]：
    芯片收到第 1 字节后把内部寄存器指针指到 reg，第 2 字节写入该地址。
    """
    os.write(fd, bytes([reg, val]))


def bench(fd, reg, n, duration):
    """忙循环轮询测速，返回 (轮询频率Hz, 总次数, 实际耗时秒)。

    每轮包含两次独立 I2C 事务:
      os.write(payload)  -- 1 字节事务: 把芯片内寄存器指针指到 reg
      os.read(fd, n)     -- 突发读: 从当前指针连续读 n 个寄存器
    （两事务间指针保持，所以读到的永远是 reg 开始的 n 个寄存器）

    计时用 time.monotonic()（单调时钟，不受 NTP 对时跳变影响）。
    循环内没有任何 sleep —— 测的是"主机最快能问多快"，
    即轮询上限：真实应用中轮询频率只要 ≥ 芯片采样率就不会丢帧/重帧。
    """
    payload = bytes([reg])
    cnt = 0
    t0 = time.monotonic()
    while time.monotonic() - t0 < duration:
        os.write(fd, payload)
        os.read(fd, n)
        cnt += 1
    dt = time.monotonic() - t0
    return cnt / dt, cnt, dt


def main():
    # O_RDWR: 读数据、写配置寄存器都需要读写权限
    fd = os.open(I2C_BUS, os.O_RDWR)
    # 绑定从机地址 0x68，此后所有 read/write 自动以该地址发事务
    fcntl.ioctl(fd, I2C_SLAVE, MPU_ADDR)

    # --- 探测设备在线 ---
    # 设指针到 WHO_AM_I 再读 1 字节；总线上无从机应答时内核驱动返回
    # -EREMOTEIO，Python 侧表现为 OSError
    who = None
    try:
        os.write(fd, bytes([WHO_AM_I]))
        who = os.read(fd, 1)[0]
    except OSError:
        pass
    if who is None:
        raise SystemExit(f"错误: 0x{MPU_ADDR:02X} 无应答，检查接线")
    if who != 0x68:
        print(f"警告: WHO_AM_I=0x{who:02X}（MPU-6050 应为 0x68），继续")

    # --- 配置芯片到"不受限"状态 ---
    # 目的: 让芯片寄存器刷新速度(8kHz)远高于总线轮询能力(~600Hz)，
    # 保证测出的是总线/主机瓶颈，而不是芯片瓶颈
    write_reg(fd, PWR_MGMT_1, 0x01)   # 退出休眠 + 时钟选陀螺 X 轴 PLL
    time.sleep(0.05)                  # 等振荡器/PLL 稳定
    write_reg(fd, CONFIG, 0x00)       # 关 DLPF -> 陀螺寄存器 8kHz 刷新
    write_reg(fd, SMPLRT_DIV, 0x00)   # 不分频 -> 采样率最大
    write_reg(fd, GYRO_CONFIG, 0x00)  # 量程 ±250dps（测速与量程无关）
    write_reg(fd, ACCEL_CONFIG, 0x00) # 量程 ±2g

    print(f"I2C: {I2C_BUS}  设备: 0x{MPU_ADDR:02X}  每项测试 {DURATION}s\n")
    print(f"{'帧长':<24} {'轮询上限':>10} {'吞吐':>12} {'单次事务':>10}")
    for label, reg, n in TESTS:
        hz, cnt, dt = bench(fd, reg, n, DURATION)
        # 瓶颈判读: 折算总线占用(实测频率×理论位宽)接近总线速率
        # → 总线瓶颈；远低于总线速率 → 主机开销(syscall/驱动/Python)瓶颈
        bits = 9 * (n + 3) + 2           # 理论事务位宽
        kbps = hz * bits / 1000.0        # 折算总线流量 kbit/s
        us = dt / cnt * 1e6              # 平均单次事务耗时(含主机开销)
        print(f"{label:<24} {hz:>8.0f}Hz {hz*n/1024:>8.1f}KiB/s {us:>8.1f}us  (≈{kbps:.0f} kbit/s 总线占用)")

    # --- 恢复 attitude.c(mpu_open) 使用的项目配置 ---
    # 不恢复的话芯片会留在"关滤波 8kHz"状态，应用数据会充满高频噪声
    write_reg(fd, CONFIG, 0x01)       # DLPF=1: 188Hz 低通
    write_reg(fd, SMPLRT_DIV, 0x00)   # 不分频 = 1kHz 内部采样
    write_reg(fd, GYRO_CONFIG, 0x18)  # ±2000dps
    write_reg(fd, ACCEL_CONFIG, 0x10) # ±8g
    print("\n已恢复项目配置 (DLPF=1, SMPLRT_DIV=0, ±2000dps, ±8g)")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
iio_udp_bridge.py —— 把 IIO 数据流桥接成 IMU2 UDP 包，喂给本机 cube_view
（模式A：本机解算 + 渲染）。与 iio_udp_bridge.c 等价。

架构:
  MPU-6050 --触发器(INT 硬件或 hrtimer)--> 内核驱动 --kfifo--> /dev/iio:device0
      --本脚本--> UDP IMU2 30B 包 --> 本机 cube_view 校准/互补滤波/3D 渲染

帧布局不写死: 启动时从 /sys/bus/iio/devices/<dev>/scan_elements 读出各使能
通道的字节序/存储槽/scan_index，自动拼帧——官方 inv-mpu6050(大端无 temp)与
自写 mpu6050_lab(小端含 temp)通吃。实测踩坑: 官方驱动全按小端解会把静止
加计解成 ~6g 的乱码。

用法（板上, 读 /dev/iio 需 root）:
    sudo python3 iio_udp_bridge.py [PC_IP [端口] [设备]]   # 默认 192.168.4.12:7778

前置（一次性, 见 设备树与内核驱动实验指南.md §4.5）:
    cd /sys/bus/iio/devices/iio:device0
    echo mpu6050-lab-dev0 | sudo tee trigger/current_trigger
    scan_elements/*_en 各写 1; echo 1 | sudo tee buffer/enable
    echo monotonic | sudo tee current_timestamp_clock   # 时间戳用单调钟
    ⚠️ buffer 开着没人读会攒 512 帧旧账, 跑桥前先关/开一次 buffer 清干净
"""
import os
import re
import socket
import struct
import sys

HOST = "192.168.4.12"
PORT = 7778
DEV = "/dev/iio:device0"

MAGIC_IMU2 = 0x32554D49
PKT = struct.Struct("<IIQ7h")   # magic seq t_us + i16×7 ax ay az temp gx gy gz

# 通道名 → IMU2 包 v[] 下标; 缺席通道(如官方驱动的 temp)填 0
SLOT = {"in_accel_x": 0, "in_accel_y": 1, "in_accel_z": 2, "in_temp": 3,
        "in_anglvel_x": 4, "in_anglvel_y": 5, "in_anglvel_z": 6}


def discover(dev):
    """读 sysfs scan_elements, 返回 (通道列表, 时间戳通道, 帧字节数)"""
    se = f"/sys/bus/iio/devices/{os.path.basename(dev)}/scan_elements"
    chs = []
    for fn in os.listdir(se):
        if not fn.endswith("_type"):
            continue
        name = fn[:-5]
        if not int(open(f"{se}/{name}_en").read()):
            continue                                    # 没开的不占帧位
        t = open(f"{se}/{name}_type").read().strip()    # "be:s16/16>>0"
        m = re.search(r"/(\d+)>>(\d+)", t)
        chs.append(dict(name=name,
                        idx=int(open(f"{se}/{name}_index").read()),
                        be=t.startswith("be:"),
                        stor=int(m.group(1)), shift=int(m.group(2))))
    if not chs:
        sys.exit(f"错误: {se} 里没有已使能通道, 先把 *_en 写 1")
    chs.sort(key=lambda c: c["idx"])
    off = 0
    ts = None
    for c in chs:                       # IIO 排位: 每通道按自身槽宽对齐
        align = c["stor"] // 8
        off = (off + align - 1) & ~(align - 1)
        c["off"] = off
        off += align
        if c["name"] == "in_timestamp":
            ts = c
    if ts is None:
        sys.exit("错误: 时间戳通道未使能(in_timestamp_en), 桥接需要它")
    return chs, ts, off


def parse(chs, ts, buf):
    v = [0] * 7
    for c in chs:
        if c["name"] == "in_timestamp":
            continue
        slot = SLOT.get(c["name"])
        if slot is None:
            continue
        raw = int.from_bytes(buf[c["off"]:c["off"] + c["stor"] // 8],
                             "big" if c["be"] else "little") >> c["shift"]
        raw &= 0xFFFF
        v[slot] = raw - 0x10000 if raw >= 0x8000 else raw   # s16 补码
    ts_ns = int.from_bytes(buf[ts["off"]:ts["off"] + 8],
                           "big" if ts["be"] else "little") >> ts["shift"]
    return v, ts_ns


def main():
    host = sys.argv[1] if len(sys.argv) > 1 else HOST
    port = int(sys.argv[2]) if len(sys.argv) > 2 else PORT
    dev = sys.argv[3] if len(sys.argv) > 3 else DEV
    chs, ts, stride = discover(dev)
    desc = " | ".join(f"{c['name']}@{c['off']}" for c in chs)
    print(f"== IIO→UDP 桥接: {dev} → {host}:{port} (Ctrl-C 停止)")
    print(f"   帧布局(自动识别): stride={stride}B | {desc}")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    seq = 0
    t0_ns = None
    sent = 0
    with open(dev, "rb") as f:
        while True:
            chunk = f.read(stride * 64)      # 阻塞读; 一次最多取 64 帧
            for off in range(0, len(chunk) - stride + 1, stride):
                v, ts_ns = parse(chs, ts, chunk[off:off + stride])
                if t0_ns is None:
                    t0_ns = ts_ns            # 首样本时刻 = t_us 零点
                sock.sendto(PKT.pack(MAGIC_IMU2, seq, (ts_ns - t0_ns) // 1000,
                                     *v), (host, port))
                seq = (seq + 1) & 0xFFFFFFFF
                sent += 1
                if sent % 500 == 0:
                    print(f"  已发 {sent} 包")


if __name__ == "__main__":
    main()

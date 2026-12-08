#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
udp_check_server.py —— 板上回环验收: 收 iio_udp_bridge 发的 IMU2 包并验数据。

用法(板上, 两个终端):
    终端1: python3 udp_check_server.py            # 无需 sudo
    终端2: sudo ./iio_udp_bridge 127.0.0.1:7779   # 发给板子自己

首包到达后收 10 秒自动出报告(或 Ctrl-C 提前):
    包数/坏包/seq 连续性/速率; 每通道 min/max;
    az 是否 ≈ ±4096(±8g 量程 1g); 陀螺是否小幅; temp 是否非零;
    相邻包 t_us 间隔 min/max(应 ≈ 1000µs @1kHz)。
"""
import socket
import struct
import sys
import time
import signal

PORT = 7778
MAGIC = 0x32554D49
PKT = struct.Struct("<IIQ7h")   # magic seq t_us + ax ay az T gx gy gz
DUR = 10.0                      # 首包后采集秒数

NAME = ["ax", "ay", "az(1g≈4096)", "T(≈-500..+500)", "gx", "gy", "gz(dps小)"]

run = True
signal.signal(signal.SIGINT, lambda *a: globals().__setitem__("run", False))

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("0.0.0.0", PORT))
s.settimeout(0.5)
print("== 板上回环验收: 监听 UDP :%d, 等桥接数据(Ctrl-C 提前结束)" % PORT)

n = bad = gaps = 0
last_seq = None
first = []
vmin = [1 << 30] * 7
vmax = [-(1 << 30)] * 7
vsum = [0] * 7
t_last = None
dt_min = dt_max = None
t_start = None

while run:
    if t_start and time.time() - t_start > DUR:
        break
    try:
        data, addr = s.recvfrom(64)
    except socket.timeout:
        continue
    if len(data) != 30:
        bad += 1
        continue
    magic, seq, t_us, *v = PKT.unpack(data)
    if magic != MAGIC:
        bad += 1
        continue
    n += 1
    if last_seq is not None and seq != (last_seq + 1) & 0xFFFFFFFF:
        gaps += 1
    last_seq = seq
    for i in range(7):
        vmin[i] = min(vmin[i], v[i])
        vmax[i] = max(vmax[i], v[i])
        vsum[i] += v[i]
    if t_last is not None:
        dt = t_us - t_last
        dt_min = dt if dt_min is None else min(dt_min, dt)
        dt_max = dt if dt_max is None else max(dt_max, dt)
    t_last = t_us
    if t_start is None:
        t_start = time.time()
    if len(first) < 3:
        first.append((seq, t_us, v))

elapsed = time.time() - t_start if t_start else 0
print()
if n == 0:
    print("!! 没收到任何合法 IMU2 包 — 桥/网络/端口有问题")
    sys.exit(1)

print("== 收包 %d, 坏包 %d, seq 跳变 %d 处, 速率 %.0f pps"
      % (n, bad, gaps, n / elapsed if elapsed else 0))
print("== 首 3 包(seq, t_us, ax ay az T gx gy gz):")
for seq, t_us, v in first:
    print("   seq=%-6u t=%-10uus  %s" % (seq, t_us, " ".join("%6d" % x for x in v)))
print("== 每通道统计(静止期望: az≈±4096 其余加速度≈0, 陀螺≈零偏小幅, T 非零):")
for i in range(7):
    print("   %-14s min=%7d max=%7d 均值=%9.1f" % (NAME[i], vmin[i], vmax[i], vsum[i] / n))
if dt_min is not None:
    print("== 相邻包 t_us 间隔: min=%dµs max=%dµs (1kHz 期望 ≈1000µs)"
          % (dt_min, dt_max))
print("== 判定: " + ("链路正常" if bad == 0 and gaps == 0 else "有异常, 看上面数字"))

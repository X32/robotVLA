#!/usr/bin/env python3
"""serial2udp_bridge.py —— ble_dongle UART0(921600, 纯二进制 IMU2 字节流) → UDP → cube_view

链路: 原板(BLE IMU手柄) → 新板 ble_dongle(central, UART0透传) → /dev/ttyACM0 → 本脚本
      → UDP 127.0.0.1:7778 → cube_view (按 N×30B IMU2 帧解析, 零改动)

用法:
    python3 serial2udp_bridge.py [--dry] [--port /dev/ttyACM0] [--baud 921600]
                                 [--udp 127.0.0.1:7778]
    --dry  只统计不转发 (验收口径来源)

设计要点:
  - 串口是字节流, notify 边界已丢: 按 30B 帧逐个提取(魔数校验), 每攒 8 帧发一个
    UDP 报文(240B, 与 BLE notify 载荷同形, cube_view 批量解析友好)
  - 逐字节滑窗重同步: 帧头魔数不对就丢1字节继续找——复位期 bootloader 文本、
    误码, 都靠这个兜底, 最坏一帧(~10ms)恢复
  - 单读者纪律: 本脚本独占串口; 跑它的时候别开 idf.py monitor 占同一个口
  - seq 判丢口径: 相邻帧 seq 差应为 1; 差>1 = 途中丢样(StreamBuffer 满丢包/
    BLE 丢包都从这里对账)。断连重连后 seq 跳变属正常, 单独计一类。
"""
import argparse
import socket
import struct
import sys
import time

import serial

MAGIC = 0x32554D49          # "IMU2" 小端
SAMPLE = 30                 # 单样本字节数
BATCH = 8                   # 每攒8帧发一个UDP报文 (240B, 同notify载荷)


class Stats:
    def __init__(self):
        self.t0 = time.monotonic()
        self.win_t = self.t0
        self.frames = 0          # 累计完整帧
        self.dgrams = 0          # 累计UDP报文
        self.gaps = 0            # seq跳变累计丢样数
        self.gap_events = 0      # 跳变次数
        self.bad_bytes = 0       # 重同步丢弃的字节数
        self.restarts = 0        # 对端重启(seq归零)次数
        self.win_frames = 0
        self.last_seq = None

    def feed_seq(self, seq):
        if self.last_seq is not None:
            d = (seq - self.last_seq) & 0xFFFFFFFF
            if d > 0x80000000:   # 回绕 = 对端重启 seq 归零, 不是丢样
                self.restarts += 1
            elif d > 1:          # d==0 同帧/d==1 正常; 小跳=真丢样
                self.gaps += d - 1
                self.gap_events += 1
        self.last_seq = seq

    def report(self, force=False):
        now = time.monotonic()
        if not force and now - self.win_t < 5.0:
            return
        el = now - self.win_t
        rate = self.win_frames / el if el > 0 else 0.0
        total_el = now - self.t0
        print(f"[{total_el:7.1f}s] 帧 {rate:7.1f}/s (总{self.frames}) 报文{self.dgrams} "
              f"seq丢样{self.gaps}({self.gap_events}次) 重启{self.restarts} 丢字节{self.bad_bytes}",
              file=sys.stderr, flush=True)
        self.win_t = now
        self.win_frames = 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=921600)
    ap.add_argument("--udp", default="127.0.0.1:7778")
    ap.add_argument("--dry", action="store_true", help="只统计不转发")
    args = ap.parse_args()

    dst_ip, dst_port = args.udp.rsplit(":", 1)
    dst = (dst_ip, int(dst_port))
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    st = Stats()
    buf = bytearray()
    out = bytearray()          # UDP 报文攒批

    while True:
        try:
            ser = serial.Serial(args.port, args.baud, timeout=0.1)
            # CH9102 的 DTR/RTS 接 EN/BOOT: 开口默认电平会复位板子(实测丢7s数据),
            # 立即拉平避免——但 open 瞬间的脉冲已不可避免, seq 跳一次属正常
            ser.dtr = False
            ser.rts = False
        except serial.SerialException as e:
            print(f"串口打不开({e}), 2s 后重试", file=sys.stderr, flush=True)
            time.sleep(2)
            continue
        print(f"已开 {args.port} @ {args.baud}, {'统计模式' if args.dry else f'转发→{dst}'}",
              file=sys.stderr, flush=True)
        try:
            while True:
                chunk = ser.read(4096)
                if chunk:
                    buf += chunk
                # 逐帧提取: 帧头不对丢1字节(重同步), 对则取30B
                while len(buf) >= SAMPLE:
                    (m,) = struct.unpack_from("<I", buf, 0)
                    if m != MAGIC:
                        buf.pop(0)                # 慢但只在失步时走; O(n) find 优化留给需要时
                        st.bad_bytes += 1
                        continue
                    (seq,) = struct.unpack_from("<I", buf, 4)
                    st.feed_seq(seq)
                    st.frames += 1
                    st.win_frames += 1
                    out += buf[:SAMPLE]
                    del buf[:SAMPLE]
                    if len(out) >= BATCH * SAMPLE:
                        # 逐帧发: udp_check_server 只认 30B 报文; 回环 1000pps 无压力,
                        # cube_view 单帧/批量两种都能解(原 WiFi 路线早期就是单帧)
                        if not args.dry:
                            for k in range(BATCH):
                                o = k * SAMPLE
                                sock.sendto(bytes(out[o:o + SAMPLE]), dst)
                        st.dgrams += 1
                        out.clear()
                st.report()
        except serial.SerialException as e:
            print(f"串口断({e}), 重开", file=sys.stderr, flush=True)
            time.sleep(1)


if __name__ == "__main__":
    main()

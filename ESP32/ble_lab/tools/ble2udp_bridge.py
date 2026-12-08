#!/usr/bin/env python3
"""ble2udp_bridge.py —— 阶段5: 香橙派当 BLE→UDP 网关, PC cube_view 零改动

数据链: ICM-42688 → ESP32-S3(BLE notify, 30B IMU2 包) → 香橙派(本脚本)
        → UDP → PC cube_view (识别逻辑与 WiFi UDP 路线完全一致)

用法(香橙派上):
    sudo python3 ble2udp_bridge.py --udp 192.168.4.12:7778 [--timeout 60]
依赖: pip3 install bleak    (需要 MTU≥33, bleak 连接时自动协商)
文档: ../ESP32S3与香橙派BLE协议实验方案.md §5
"""
import argparse
import asyncio
import socket
import struct
import time

DEV_NAME   = "x32-ble-lab"
CHR_STREAM = "11223344-5566-7788-99aa-bbccddee0003"
IMU_MAGIC  = 0x32554D49     # "IMU2"


class Stats:
    def __init__(self):
        self.n = 0
        self.bad = 0
        self.seq_gaps = 0
        self.last_seq = None
        self.t0 = time.monotonic()
        self.win_n = 0

    def feed(self, seq):
        self.n += 1
        self.win_n += 1
        if self.last_seq is not None and seq != (self.last_seq + 1) & 0xFFFFFFFF:
            self.seq_gaps += 1
        self.last_seq = seq


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--udp", default="192.168.4.12:7778",
                    help="PC 端 cube_view 的 ip:port")
    ap.add_argument("--timeout", type=float, default=0,
                    help="运行秒数 (0=直到 Ctrl-C)")
    args = ap.parse_args()
    ip, port = args.udp.rsplit(":", 1)
    sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dst = (ip, int(port))

    from bleak import BleakScanner, BleakClient

    print(f"[bridge] 搜索 {DEV_NAME} ...")
    dev = await BleakScanner.find_device_by_filter(
        lambda d, ad: d.name and DEV_NAME in d.name, timeout=10.0)
    if dev is None:
        raise SystemExit("!! 没扫到实验板 (阶段5固件? IMU初始化失败会不广播?)")

    st = Stats()

    def on_notify(_h, data: bytearray):
        """批量版: 每条 notify 装多个 30B 帧(≤8), 原样整条转发成一个 UDP 报文
        (cube_view 本就按 N×30 解析多包报文, WiFi 路线 16×30 同款)"""
        if len(data) % 30 != 0:
            st.bad += 1
            return
        for off in range(0, len(data), 30):
            if struct.unpack_from("<I", data, off)[0] != IMU_MAGIC:
                st.bad += 1
                continue
            st.feed(struct.unpack_from("<I", data, off + 4)[0])
        sk.sendto(bytes(data), dst)

    async with BleakClient(dev) as cli:
        print(f"[bridge] 已连接 {dev.address}, MTU={cli.mtu_size}, "
              f"转发 → {dst} (每条notify原样转发)")
        await cli.start_notify(CHR_STREAM, on_notify)
        t0 = time.monotonic()
        try:
            while args.timeout == 0 or time.monotonic() - t0 < args.timeout:
                await asyncio.sleep(2)
                el = time.monotonic() - t0
                print(f"  [{el:6.1f}s] 收 {st.n / el:6.1f} Hz | 坏包 {st.bad} | "
                      f"seq 跳变 {st.seq_gaps}")
        except KeyboardInterrupt:
            pass
        await cli.stop_notify(CHR_STREAM)

    print(f"[总结] {st.n} 包, seq 跳变 {st.seq_gaps}, 坏包 {st.bad}")
    print("[对照] WiFi UDP 路线 961pps (icm42688_stream 实测) vs 本 BLE 路线 "
          f"{st.n / max(time.monotonic() - t0, .1):.0f} Hz")


if __name__ == "__main__":
    asyncio.run(main())

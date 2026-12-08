#!/usr/bin/env python3
"""ble_watch.py —— 香橙派侧 BLE 收包实时打印(阶段5 数据流观察工具)

用法(香橙派上):
    /root/ble-venv/bin/python3 ble_watch.py                  # 连 x32-ble-lab, 每10包打印1行 + 每2s统计
    /root/ble-venv/bin/python3 ble_watch.py --every 1        # 每包都打印 (一百多包/s, 很刷屏)
    /root/ble-venv/bin/python3 ble_watch.py --every 0        # 关闭逐包, 只看统计行和丢包警告
    /root/ble-venv/bin/python3 ble_watch.py --raw --every 3  # 每包打印整包 hex (调试用)
    /root/ble-venv/bin/python3 ble_watch.py -d 30            # 跑30s自动结束(默认 Ctrl+C 结束)

自动识别两种包布局:
  A. "IMU2" 开头: 每条notify = N×30B 样本, 每样本 = magic(4LE)+seq(4LE)+t_us(8LE)+7×int16大端(14)
     丢包检测用 最后一个样本的seq (即IMU采样计数, 1kHz下每notify推进N)
  B. 流seq 开头 (阶段4吞吐固件): 前4字节LE u32 为流seq, 每notify推进1
打印内容: seq / 与上包间隔ms / 首样本三轴(ax ay az | gx gy gz 原始计数) / seq断流警告
依赖: pip3 install bleak (已装于 /root/ble-venv)
"""
import argparse
import asyncio
import struct
import sys
import time
from datetime import datetime

DEV_NAME   = "x32-ble-lab"
CHR_STREAM = "11223344-5566-7788-99aa-bbccddee0003"
SAMPLE_SZ  = 30          # imu_raw_pkt_t: 4+4+8+7*2 = 30B
MAGIC_IMU2 = b"IMU2"     # 0x32554D49 小端 = 49 4D 55 32


def decode_first_sample(data: bytearray):
    """解出包内第0个样本的三轴加计/陀螺原始计数 (int16 大端, 偏移16起)."""
    if len(data) < SAMPLE_SZ:
        return None
    ax, ay, az = struct.unpack(">hhh", data[16:22])
    gx, gy, gz = struct.unpack(">hhh", data[24:30])
    return ax, ay, az, gx, gy, gz


async def watch(args):
    from bleak import BleakScanner, BleakClient

    print(f"[find] 搜索 {DEV_NAME} (5s)...")
    dev = await BleakScanner.find_device_by_filter(
        lambda d, ad: d.name and DEV_NAME in d.name, timeout=5.0)
    if dev is None:
        sys.exit(f"!! 没扫到 {DEV_NAME} — ESP32 上电了吗? 是否在广播?")
    print(f"[find] {dev.address}")

    st = {"n": 0, "samples": 0, "bytes": 0, "lost": 0, "last_seq": None,
          "last_t": None, "t0": None, "gaps": [], "stats_next": 2.0,
          "mode": None, "n_per": 0, "prev_n_per": 0,
          "in_run": False, "run_gap": 0}

    def on_notify(_h, data: bytearray):
        now = time.monotonic()
        if st["t0"] is None:
            st["t0"] = now
            print(f"[rx] 首包到达, {len(data)}B/包, 包内 {len(data)//SAMPLE_SZ} 样本")
            st["mode"] = "imu2" if bytes(data[:4]) == MAGIC_IMU2 else "winseq"
            print(f"[rx] 布局自动识别: {st['mode']} "
                  f"({'IMU2魔数开头, 用样本seq检测丢包' if st['mode']=='imu2' else '前4B=流seq'})")
        # ---- seq / 丢包 ----
        if st["mode"] == "imu2":
            k = (len(data) // SAMPLE_SZ) - 1
            seq = struct.unpack_from("<I", data, k * SAMPLE_SZ + 4)[0]  # 末样本seq
            st["n_per"] = len(data) // SAMPLE_SZ
        else:
            seq = struct.unpack("<I", bytes(data[:4]))[0]
            st["n_per"] = 1
        if st["last_seq"] is not None and st["n"] >= 2:   # 跳过订阅首包(可能是半批)
            expected = st["prev_n_per"]                    # 相邻包末样本seq应推进前包样本数
            diff = (seq - st["last_seq"]) & 0xFFFFFFFF
            if diff == 0:
                print(f"  ⚠️ seq重复 {seq} (对端可能重发/复位)")
            elif diff <= 100000:
                missing = diff - expected
                if missing > 0:
                    st["lost"] += missing
                    st["run_gap"] = missing
                    if not st["in_run"]:           # 丢包段开始才打印, 避免刷屏
                        st["in_run"] = True
                        print(f"  ⚠️ 丢 {missing} 样本 ({st['last_seq']} → {seq}, "
                              f"应推进{expected})")
                else:
                    if st["in_run"]:
                        st["in_run"] = False
                        print(f"  ✅ seq恢复连续 @{seq}")
            else:
                print(f"  ⚠️ seq异常跳变 {st['last_seq']} → {seq}, 重新对齐")
        st["prev_n_per"] = st["n_per"]
        st["last_seq"] = seq
        # ---- 统计 ----
        dt = (now - st["last_t"]) * 1e3 if st["last_t"] is not None else 0
        if st["last_t"] is not None and len(st["gaps"]) < 100000:
            st["gaps"].append(dt)
        st["last_t"] = now
        st["n"] += 1
        st["samples"] += st["n_per"]
        st["bytes"] += len(data)
        # ---- 逐包打印 ----
        if args.every and (st["n"] - 1) % args.every == 0:
            if args.raw:
                print(f"[{datetime.now():%H:%M:%S.%f}] #{seq:<8} dt={dt:5.1f}ms "
                      f"{bytes(data).hex(' ')}")
            else:
                s = decode_first_sample(data)
                if s:
                    ax, ay, az, gx, gy, gz = s
                    print(f"[{datetime.now():%H:%M:%S.%f}] #{seq:<8} dt={dt:5.1f}ms "
                          f"{st['n_per']}样本 ax={ax:>6} ay={ay:>6} az={az:>6} "
                          f"| gx={gx:>6} gy={gy:>6} gz={gz:>6}")
        # ---- 每2s统计行 ----
        el = now - st["t0"]
        if el >= st["stats_next"]:
            st["stats_next"] += 2.0
            run = f" (丢包中: 每包少{st['run_gap']})" if st["in_run"] else ""
            print(f"  [统计 {el:5.1f}s] {st['n']/el:6.0f} 包/s  "
                  f"{st['samples']/el:6.0f} 样本/s  "
                  f"{st['bytes']/el/1024:5.1f} KB/s  丢失 {st['lost']}{run}")

    async with BleakClient(dev) as cli:
        print(f"[conn] 已连接 (bleak上报MTU={cli.mtu_size}, 以实际收包长度为准), "
              f"订阅 ...0003")
        await cli.start_notify(CHR_STREAM, on_notify)
        print(f"[rx] 开始收包 {'(限时%ds)' % args.duration if args.duration else '(Ctrl+C 结束)'}")
        try:
            if args.duration:
                while True:
                    await asyncio.sleep(0.2)
                    if st["t0"] and time.monotonic() - st["t0"] >= args.duration:
                        break
            else:
                while True:
                    await asyncio.sleep(3600)
        except (KeyboardInterrupt, asyncio.CancelledError):
            pass
        end_t = time.monotonic()          # 在收尾动作(stop_notify/断连)前定格, 统计才准
        try:
            await cli.stop_notify(CHR_STREAM)
        except Exception:
            pass

    el = end_t - st["t0"] if st["t0"] else 0
    g = sorted(st["gaps"]) or [0]
    print(f"\n[总结] {st['n']} 包 / {el:.1f}s = {st['n']/el if el else 0:.0f} 包/s | "
          f"{st['samples']} 样本 = {st['samples']/el if el else 0:.0f} 样本/s (IMU采样率) | "
          f"{st['bytes']/1024:.0f} KB, 丢失 {st['lost']}")
    print(f"[包间隔 ms] min={g[0]:.2f} 中位={g[len(g)//2]:.2f} "
          f"p95={g[int(len(g)*0.95)]:.2f} max={g[-1]:.2f}")


def main():
    ap = argparse.ArgumentParser(description="BLE 收包实时打印 (阶段5观察工具)")
    ap.add_argument("-d", "--duration", type=int, default=0, help="限时秒数(0=直到Ctrl+C)")
    ap.add_argument("--every", type=int, default=10,
                    help="每N包打印1行(1=全打, 0=只看统计)")
    ap.add_argument("--raw", action="store_true", help="打印整包hex而非解码值")
    asyncio.run(watch(ap.parse_args()))


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\n[中断] 已退出")

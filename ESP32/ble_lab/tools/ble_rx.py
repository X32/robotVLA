#!/usr/bin/env python3
"""ble_rx.py —— 香橙派侧 BLE 实验客户端(阶段1/3/4)

用法(香橙派上, 需要 root):
    sudo python3 ble_rx.py scan [-t 10]              # 阶段1/2: 扫描, 报"开机→首次看到 x32-ble-lab"延迟
    sudo python3 ble_rx.py echo [--msg hello]        # 阶段3: 写 echo 特征再读回
    sudo python3 ble_rx.py tp [-d 20]                # 阶段4: 订阅 notify 测吞吐/包间隔/丢包

依赖: pip3 install bleak    (BlueZ>=5.43; 本板 5.82 实测在位)
文档: ../ESP32S3与香橙派BLE协议实验方案.md §3/§4
"""
import argparse
import asyncio
import struct
import sys
import time

DEV_NAME  = "x32-ble-lab"
SVC_UUID  = "11223344-5566-7788-99aa-bbccddee0001"
CHR_ECHO  = "11223344-5566-7788-99aa-bbccddee0002"
CHR_STREAM = "11223344-5566-7788-99aa-bbccddee0003"


async def mode_scan(args):
    """阶段1实验: ADV 间隔 vs 被发现延迟。ESP32 侧烧不同 ADV_MS, 各跑一次对比输出。"""
    from bleak import BleakScanner

    t0 = time.monotonic()
    first_seen = {}

    def cb(device, adv):
        if device.name and first_seen.get(device.address) is None:
            first_seen[device.address] = (time.monotonic() - t0, device.name, adv.rssi)

    scanner = BleakScanner(detection_callback=cb)
    print(f"[scan] 开始扫描 {args.time}s ...")
    async with scanner:
        await asyncio.sleep(args.time)

    hits = sorted(first_seen.values())
    for dt, name, rssi in hits:
        mark = "  ← 🎯 实验板!" if DEV_NAME in (name or "") else ""
        print(f"  {dt:6.2f}s  {name!r:32}  RSSI={rssi}{mark}")
    target = [h for h in hits if DEV_NAME in (h[1] or "")]
    if target:
        print(f"\n[结论] {DEV_NAME} 首次被发现耗时 {target[0][0]:.2f}s "
              f"(= 若干个广播间隔的统计平均, 换 ADV_MS 再跑对比)")
    else:
        print("\n[未找到] 检查 ESP32 是否在阶段1固件/广播中 (ADV interval 过长也会拖慢首现)")


async def find_device():
    from bleak import BleakScanner
    print(f"[find] 搜索 {DEV_NAME} (5s)...")
    dev = await BleakScanner.find_device_by_filter(
        lambda d, ad: d.name and DEV_NAME in d.name, timeout=5.0)
    if dev is None:
        sys.exit("!! 没扫到实验板 (阶段≥3 固件? 广播中?)")
    print(f"[find] {dev.address} ({dev.name})")
    return dev


async def mode_echo(args):
    """阶段3实验: 写→读 echo 特征; 同时手动订阅 notify 看 1Hz 计数。"""
    from bleak import BleakClient

    dev = await find_device()
    async with BleakClient(dev) as cli:
        print(f"[conn] 已连接, MTU 协商后 notify 上限 = {cli.mtu_size - 3}B")

        msg = args.msg.encode()
        await cli.write_gatt_char(CHR_ECHO, msg, response=True)
        print(f"[echo] 已写 {len(msg)}B: {args.msg!r}")
        data = await cli.read_gatt_char(CHR_ECHO)
        print(f"[echo] 读回 {len(data)}B: {data.decode(errors='replace')!r}")
        print(f"[echo] {'✅ 一致' if data == msg else '❌ 不一致!'}")

        cnt = {"n": 0}

        def on_notify(_h, data: bytearray):
            cnt["n"] += 1
            v = struct.unpack("<I", bytes(data))[0]
            print(f"[notify] 计数={v}  (第 {cnt['n']} 条)")

        await cli.start_notify(CHR_STREAM, on_notify)
        print("[notify] 已订阅 10s, 等 1Hz 计数包 ...")
        await asyncio.sleep(10)
        await cli.stop_notify(CHR_STREAM)
        print(f"[notify] 共 {cnt['n']} 条 (期望≈10)")


async def mode_tp(args):
    """阶段4实验: 订阅满速 notify 流, 测吞吐/包间隔分布/seq 丢包。"""
    from bleak import BleakClient

    dev = await find_device()
    st = {"n": 0, "bytes": 0, "last": None, "gaps": [], "last_seq": None,
          "lost": 0, "t0": None}

    def on_notify(_h, data: bytearray):
        now = time.monotonic()
        if st["t0"] is None:
            st["t0"] = now
        if st["last"] is not None:
            st["gaps"].append(now - st["last"])
        st["last"] = now
        st["n"] += 1
        st["bytes"] += len(data)
        seq = struct.unpack("<I", bytes(data[:4]))[0]
        if st["last_seq"] is not None and seq != (st["last_seq"] + 1) & 0xFFFFFFFF:
            st["lost"] += (seq - st["last_seq"] - 1) & 0xFFFFFFFF
        st["last_seq"] = seq

    async with BleakClient(dev) as cli:
        print(f"[conn] 已连接, MTU={cli.mtu_size}, 载荷上限={cli.mtu_size - 3}B")
        await cli.start_notify(CHR_STREAM, on_notify)
        print(f"[tp] 订阅满速流 {args.duration}s ...")
        for i in range(args.duration // 2):
            await asyncio.sleep(2)
            el = time.monotonic() - st["t0"]
            print(f"  [{el:5.1f}s] {st['n'] / el:7.0f} 包/s = "
                  f"{st['bytes'] / el / 1024:6.1f} KB/s  丢失 {st['lost']}")
        await cli.stop_notify(CHR_STREAM)

    g = sorted(st["gaps"]) if st["gaps"] else [0]
    print(f"\n[总结] 共 {st['n']} 包, 丢失 {st['lost']}")
    print(f"[包间隔 ms] min={g[0]*1e3:.2f} 中位={g[len(g)//2]*1e3:.2f} "
          f"p95={g[int(len(g)*0.95)]*1e3:.2f} max={g[-1]*1e3:.2f}")
    print("[判读] 中位≈连接间隔(每事件1包); 改 ESP32 CONN_ITVL_UNITS 再跑, 画间隔-吞吐曲线")


def main():
    ap = argparse.ArgumentParser(description="香橙派侧 BLE 实验客户端")
    ap.add_argument("mode", choices=["scan", "echo", "tp"])
    ap.add_argument("-t", "--time", type=int, default=10, help="scan 时长 s")
    ap.add_argument("-d", "--duration", type=int, default=20, help="tp 时长 s")
    ap.add_argument("--msg", default="hello-ble-lab", help="echo 内容")
    args = ap.parse_args()
    asyncio.run({"scan": mode_scan, "echo": mode_echo, "tp": mode_tp}[args.mode](args))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""串口监听/打印小工具 —— Orange Pi 5 Plus 调试口取证用。

用法:
    python3 serial_capture.py                    # 默认 /dev/ttyUSB0 @1500000
    python3 serial_capture.py -p /dev/ttyUSB1 -b 115200 -o some.log

特性:
  - 配置 8N1 raw,关回显
  - 每行前缀收到时刻(相对秒 + 墙钟),方便对时间线
  - 同时落盘日志(含所有原始字节,二进制乱码原样记录)
  - Ctrl+C 干净退出并打印统计
"""
import argparse
import sys
import time

import serial  # pyserial


def main() -> int:
    ap = argparse.ArgumentParser(description="USB-TTL 串口监听打印")
    ap.add_argument("-p", "--port", default="/dev/ttyUSB0")
    ap.add_argument("-b", "--baud", type=int, default=1500000)
    ap.add_argument("-o", "--log", default="/tmp/serial_capture.log")
    args = ap.parse_args()

    try:
        ser = serial.Serial(
            port=args.port,
            baudrate=args.baud,
            bytesize=serial.EIGHTBITS,
            parity=serial.PARITY_NONE,
            stopbits=serial.STOPBITS_ONE,
            xonxoff=False,
            rtscts=False,
            timeout=1,  # read 超时,保证能周期性 flush
        )
    except serial.SerialException as e:
        print(f"[!] 打开 {args.port} 失败: {e}", file=sys.stderr)
        return 1

    ser.reset_input_buffer()
    print(f"[*] 监听 {args.port} @ {args.baud} 8N1, 日志 → {args.log}")
    print(f"[*] 等待数据... (现在可以给板子上电/重启了) Ctrl+C 结束")

    t0 = time.monotonic()
    buf = bytearray()
    nbytes = 0
    log = open(args.log, "ab", buffering=0)

    def emit(line: bytes):
        """带时间戳打印一行"""
        ts = time.monotonic() - t0
        wall = time.strftime("%H:%M:%S")
        try:
            text = line.decode("utf-8", errors="replace").rstrip("\r\n")
            print(f"[{ts:8.2f}s {wall}] {text}")
        except Exception:
            print(f"[{ts:8.2f}s {wall}] <{line.hex()}>")

    try:
        while True:
            chunk = ser.read(4096)
            if not chunk:
                # 读超时:把攒着的半行吐出来
                if buf:
                    emit(bytes(buf))
                    buf.clear()
                continue
            nbytes += len(chunk)
            log.write(chunk)
            buf.extend(chunk)
            # 按行切割打印(兼容 \n / \r\n / 纯 \r)
            while True:
                idx = next((i for i, c in enumerate(buf) if c in (10, 13)), None)
                if idx is None:
                    break
                if idx > 0:
                    emit(bytes(buf[:idx]))
                buf = buf[idx + 1:]
    except KeyboardInterrupt:
        print(f"\n[*] 结束。共收到 {nbytes} 字节,耗时 {time.monotonic()-t0:.1f}s")
        print(f"[*] 完整日志: {args.log}")
    finally:
        log.close()
        ser.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())

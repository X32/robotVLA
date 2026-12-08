#!/usr/bin/env bash
# start_iio.sh —— 官方 inv-mpu6050 驱动一键开流 + 启动 UDP 桥接
#
# 背景: 驱动 probe 每次开机都把芯片重置成默认值(±2g/±250dps/50Hz),
#       sysfs 配置无持久化 —— "谁用谁配"是内核驱动的刻意设计。
#       本脚本把 8 行配置 + 启动桥接打包成一条命令。
#
# 用法:
#   sudo ./start_iio.sh [桥接参数...]   # 配置 IIO 并跑桥接(缺省发 192.168.4.12:7778)
#                                       #   例: sudo ./start_iio.sh 192.168.4.12 7779
#   sudo ./start_iio.sh stop            # 停桥接 + 关 buffer(切回 attitude.c 实验前用)
#
# 前置(一次性, 见 README"内核驱动通路"): overlay 装好 + INT 接 Pin7 + 已重启
set -euo pipefail

D=/sys/bus/iio/devices/iio:device0
# 从脚本自身位置推桥接路径 —— 不能用 $HOME: sudo 下它是 /root
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BRIDGE="$SCRIPT_DIR/iio_udp_bridge"

if [ "${1:-}" = "stop" ]; then
    sudo pkill -x iio_udp_bridge 2>/dev/null || true
    echo 0 | sudo tee "$D/buffer/enable" >/dev/null
    echo "== 已停: 桥接退出, buffer 关闭"
    echo "   (0x68 仍被驱动占用, i2cdetect 显示 UU 属正常;"
    echo "    要彻底回用户态: 注释 usercfg.txt 的 dtoverlay=imu6050-inv 行并重启)"
    exit 0
fi

[ -d "$D" ] || { echo "错误: $D 不存在 — 驱动没加载? 检查 usercfg 的 dtoverlay=imu6050-inv 与重启"; exit 1; }
[ -x "$BRIDGE" ] || { echo "错误: 找不到 $BRIDGE (板上先 make, 或本机 ./sync_build.sh)"; exit 1; }

echo "== 配置 IIO (量程/采样率/通道/总闸) =="
# 先清场(幂等): buffer 使能时改 scale 会被拒 EBUSY; 旧桥接也一并清掉
sudo pkill -x iio_udp_bridge 2>/dev/null || true
echo 0 | sudo tee "$D/buffer/enable" >/dev/null 2>&1 || true
echo 0.002392    | sudo tee "$D/in_accel_scale"     # → ±8g     (对齐 cube_view.c 4096 LSB/g)
echo 0.001064724 | sudo tee "$D/in_anglvel_scale"   # → ±2000dps (16.4 LSB/dps)
echo 500         | sudo tee "$D/sampling_frequency" # 驱动档位上限 500Hz
for e in "$D"/scan_elements/*_en; do echo 1 | sudo tee "$e" >/dev/null; done
echo 1 | sudo tee "$D/buffer/enable" >/dev/null     # 总闸: 不开它中断不跳

echo "== 启动桥接 (Ctrl-C 停止) =="
exec sudo "$BRIDGE" "$@"

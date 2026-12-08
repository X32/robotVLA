#!/usr/bin/env bash
# mpu_lab.sh —— mpu6050_lab 驱动一键装载/卸载(正确收摊顺序已内置, 板上用 sudo 跑)
#
# 用法:
#   sudo ./mpu_lab.sh load               # INT 硬件触发(默认; DT 声明中断+接线时)
#   sudo ./mpu_lab.sh load hrtimer 1000  # hrtimer 软件触发(免接线), 频率 Hz
#   sudo ./mpu_lab.sh unload             # 关 buffer → 摘触发 → rmmod(顺序内置)
#   sudo ./mpu_lab.sh restart            # 换 .ko 后用这个 = unload + load
#   sudo ./mpu_lab.sh status             # 驱动/触发/buffer/中断计数一览
#   sudo ./mpu_lab.sh install            # 量产化: ko 进 /lib/modules + 开机服务
#   sudo ./mpu_lab.sh uninstall          # 退回手动模式
#
# 约定: 脚本与 mpu6050_lab.ko 同目录(kernel_lab/); 改完 .c 先 make 再 restart
# install 原理: depmod 后 udev 开机靠 DT 暗号(modalias)自动 modprobe+probe,
#   systemd 服务只负责挂触发+开 buffer; 内核升级(vermagic 变)需重编+重装

set -u
cd "$(dirname "$0")"
KO=mpu6050_lab.ko
DEV=/sys/bus/iio/devices/iio:device0

die() { echo "!! $*" >&2; exit 1; }
iio_ready() { [ -d "$DEV/scan_elements" ]; }

detach_trigger() {          # 收摊前两步, 顺序反了 rmmod 报 in use
    iio_ready || return 0
    echo 0  > "$DEV/buffer/enable"          2>/dev/null || true
    echo "" > "$DEV/trigger/current_trigger" 2>/dev/null || true
}

do_unload() {
    detach_trigger
    if lsmod | grep -q "^mpu6050_lab "; then
        rmmod mpu6050_lab || die "rmmod 失败(有进程开着设备? pgrep -af 'iio_udp|attitude')"
    else
        echo "  驱动本来就没装"
    fi
    [ -d /sys/kernel/config/iio/triggers/hrtimer/imutrig ] && \
        rmdir /sys/kernel/config/iio/triggers/hrtimer/imutrig 2>/dev/null
    echo "== 已卸载: i2cdetect 0x68 应回 68, attitude 可用"
}

do_load() {
    local mode="${1:-int}" freq="${2:-1000}" trig
    modprobe industrialio-triggered-buffer 2>/dev/null || true   # 依赖先上车
    [ -f "$KO" ] || die "找不到 $KO(先在 kernel_lab/ make)"
    lsmod | grep -q "^mpu6050_lab " && do_unload
    insmod "$KO" || die "insmod 失败: $(dmesg | tail -1)"
    sleep 0.3
    iio_ready || die "$DEV 没出现, probe 失败: $(dmesg | tail -1)"

    if [ "$mode" = hrtimer ]; then
        modprobe iio-trig-hrtimer 2>/dev/null || true
        mkdir -p /sys/kernel/config/iio/triggers/hrtimer/imutrig 2>/dev/null || true
        local ht
        ht=$(grep -l imutrig /sys/bus/iio/devices/trigger*/name 2>/dev/null | head -1)
        [ -n "$ht" ] || die "hrtimer 触发器创建失败"
        # 本板内核: 频率属性在 sysfs 触发器设备上, 不在 configfs(空目录是正常的)
        echo "$freq" > "$(dirname "$ht")/sampling_frequency" || die "频率写入失败"
        trig=imutrig
    else
        trig=mpu6050-lab-dev0
    fi
    # 挂触发源; INT 触发器不在(没声明中断/没接线)则回落 hrtimer
    if ! echo "$trig" > "$DEV/trigger/current_trigger" 2>/dev/null; then
        [ "$mode" = hrtimer ] && die "触发源挂不上: $trig"
        echo "  INT 触发器不在(DT 没声明中断?), 回落 hrtimer"
        exec "$0" load hrtimer "$freq"
    fi
    for e in "$DEV"/scan_elements/*_en; do echo 1 > "$e"; done
    echo 512 > "$DEV/buffer/length"
    echo monotonic > "$DEV/current_timestamp_clock" 2>/dev/null || true  # 防 NTP 跳变
    echo 1   > "$DEV/buffer/enable"
    echo "== 装载完成: 触发源=$trig$([ "$mode" = hrtimer ] && echo " @${freq}Hz"), buffer 已开"
    dmesg | grep mpu6050 | tail -2
}

do_status() {
    if lsmod | grep -q "^mpu6050_lab "; then echo "驱动: 已装载"; else echo "驱动: 未装载"; fi
    if iio_ready; then
        echo "设备: $DEV ($(cat "$DEV/name" 2>/dev/null))"
        echo "触发: $(cat "$DEV/trigger/current_trigger" 2>/dev/null || echo 无)  buffer: $(cat "$DEV/buffer/enable" 2>/dev/null)"
    fi
    grep mpu /proc/interrupts 2>/dev/null | sed 's/^/中断: /' || echo "中断: (无)"
}

do_attach() {   # 等设备出现 → 挂触发 + 开 buffer(不 insmod; 开机服务用)
    local i trig=mpu6050-lab-dev0 ht
    for i in $(seq 1 50); do iio_ready && break; sleep 0.2; done
    iio_ready || die "等 10s 仍无 $DEV(模块没自动加载? depmod 过没?)"
    if ! echo "$trig" > "$DEV/trigger/current_trigger" 2>/dev/null; then
        modprobe iio-trig-hrtimer 2>/dev/null || true
        mkdir -p /sys/kernel/config/iio/triggers/hrtimer/imutrig 2>/dev/null || true
        ht=$(grep -l imutrig /sys/bus/iio/devices/trigger*/name 2>/dev/null | head -1)
        [ -n "$ht" ] || die "INT 触发器不在且 hrtimer 创建失败"
        echo 1000 > "$(dirname "$ht")/sampling_frequency" || true
        trig=imutrig
        echo "$trig" > "$DEV/trigger/current_trigger" || die "触发源挂不上"
    fi
    for e in "$DEV"/scan_elements/*_en; do echo 1 > "$e"; done
    echo 512 > "$DEV/buffer/length"
    echo monotonic > "$DEV/current_timestamp_clock" 2>/dev/null || true
    echo 1 > "$DEV/buffer/enable"
    echo "== attach 完成: 触发源=$trig, buffer 已开"
}

do_install() {  # 量产化: 模块上户口 + 开机自动配置服务
    local kdir="/lib/modules/$(uname -r)/kernel/drivers/iio/imu"
    [ -f "$KO" ] || die "先 make 出 $KO"
    detach_trigger
    lsmod | grep -q "^mpu6050_lab " && rmmod mpu6050_lab
    mkdir -p "$kdir"
    cp "$KO" "$kdir/" || die "拷贝失败"
    depmod -a
    cat > /etc/systemd/system/mpu6050-lab.service <<EOF
[Unit]
Description=MPU6050 lab IIO trigger/buffer setup
After=multi-user.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=$PWD/mpu_lab.sh attach

[Install]
WantedBy=multi-user.target
EOF
    systemctl daemon-reload
    systemctl enable mpu6050-lab.service
    echo "== 已安装:"
    echo "   ① ko → $kdir (depmod 已跑; udev 开机靠 DT 暗号自动加载, 依赖自动解)"
    echo "   ② mpu6050-lab.service 已 enable (开机挂触发+开 buffer)"
    echo "   验证: sudo reboot 后 sudo $0 status 应全绿"
}

do_uninstall() {
    systemctl disable --now mpu6050-lab.service 2>/dev/null || true
    rm -f /etc/systemd/system/mpu6050-lab.service
    detach_trigger
    rmmod mpu6050_lab 2>/dev/null || true
    rm -f "/lib/modules/$(uname -r)/kernel/drivers/iio/imu/$KO"
    depmod -a
    echo "== 已退回手动模式(load/unload/restart 照常可用)"
}

case "${1:-}" in
    load)      shift; do_load "$@" ;;
    unload)    do_unload ;;
    restart)   do_unload; shift; do_load "$@" ;;
    status)    do_status ;;
    attach)    do_attach ;;
    install)   do_install ;;
    uninstall) do_uninstall ;;
    *)         sed -n '3,12p' "$0"; exit 1 ;;
esac

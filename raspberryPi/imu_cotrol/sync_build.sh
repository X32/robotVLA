#!/usr/bin/env bash
# sync_build.sh —— 同步/编译 imu_cotrol 到开发板(两种模式)
#
# 用法:
#   ./sync_build.sh              # 远程编译模式: md5 对比→上传修改的源文件→板上 make
#   ./sync_build.sh attitude     # 同上, 板上只编指定目标(可多个: ... attitude accel_calib)
#   ./sync_build.sh -f           # 强制上传列表内全部源文件(不看校验和)
#   ./sync_build.sh -c           # 交叉模式: 本机 aarch64 静态编译→只传二进制(不传源码)
#   ./sync_build.sh -c attitude  # 交叉模式只编指定目标
#
# 说明:
#   - 远程编译模式(默认): 用板子自己的 gcc, 无 glibc 版本问题, 最稳
#   - 交叉模式: 本机 aarch64-linux-gnu-gcc -static 出全静态二进制, 免上传源码、
#     板上零依赖; 静态链接是为规避板上 glibc(2.31) 旧于本机工具链 sysroot(2.34+)
#   - 交叉工具链可用环境变量覆盖: CROSS_CC / CROSS_CFLAGS
#   - cube_view.c 只在本机(GLFW)编译, 两种模式都不涉及
set -euo pipefail

REMOTE="${REMOTE:-x32@192.168.4.18}"
REMOTE_DIR="${REMOTE_DIR:-/home/x32/Desktop/workplace/imu_cotrol}"

LOCAL_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SSH="ssh -o ConnectTimeout=5 ${REMOTE}"
SCP="scp -o ConnectTimeout=5"

# 远程编译模式参与上传的源文件; 交叉模式的 目标→源文件 映射见 build_target()
FILES=(attitude.c accel_calib.c mpu6050.c iio_udp_bridge.c Makefile)

# 交叉工具链(静态链接规避板上 glibc 版本问题)
CROSS_CC="${CROSS_CC:-aarch64-linux-gnu-gcc}"
CROSS_CFLAGS="${CROSS_CFLAGS:--O2 -Wall -Wextra -static}"

force=0
cross=0
targets=(all)
args=()
for a in "$@"; do
    case "$a" in
        -f) force=1 ;;
        -c) cross=1 ;;
        *)  args+=("$a") ;;
    esac
done
[ ${#args[@]} -gt 0 ] && targets=("${args[@]}")

echo "==> 本地: ${LOCAL_DIR}"
echo "==> 远端: ${REMOTE}:${REMOTE_DIR}"
${SSH} "mkdir -p ${REMOTE_DIR}"

if [ "$cross" -eq 1 ]; then
    # ==================== 交叉模式: 本机编译 → 只传二进制 ====================
    command -v "${CROSS_CC}" >/dev/null || {
        echo "错误: 找不到 ${CROSS_CC} (sudo apt install gcc-aarch64-linux-gnu)"
        exit 1;
    }
    build_target() {
        local t=$1 src libs
        case "$t" in
            mpu6050)         src=mpu6050.c;         libs=""    ;;
            attitude)        src=attitude.c;        libs="-lm" ;;
            accel_calib)     src=accel_calib.c;     libs="-lm" ;;
            iio_udp_bridge)  src=iio_udp_bridge.c;  libs=""    ;;
            *) echo "错误: 交叉模式不支持目标 '$t' (可选 mpu6050|attitude|accel_calib)"
               exit 1 ;;
        esac
        echo "==> 交叉编译 $t: ${CROSS_CC} ${CROSS_CFLAGS}"
        "${CROSS_CC}" ${CROSS_CFLAGS} -o "${OUT_DIR}/$t" "${LOCAL_DIR}/${src}" ${libs}
    }
    OUT_DIR="${LOCAL_DIR}/build-arm"
    mkdir -p "${OUT_DIR}"
    [ "${targets[0]}" = "all" ] && targets=(mpu6050 attitude accel_calib)
    for t in "${targets[@]}"; do
        build_target "$t"
    done
    echo "==> 上传二进制: ${targets[*]}"
    ${SCP} "${targets[@]/#/${OUT_DIR}/}" "${REMOTE}:${REMOTE_DIR}/"
    ${SSH} "chmod +x ${targets[@]/#/${REMOTE_DIR}/}"
    echo "==> 完成(静态二进制, 板上无需重新编译)"
    exit 0
fi

# ==================== 远程编译模式(默认): 传源文件 → 板上 make ====================

# ---- 检测修改: 本地 vs 远端 md5 ----
changed=()
if [ "$force" -eq 1 ]; then
    changed=("${FILES[@]}")
else
    remote_sums="$(${SSH} "cd ${REMOTE_DIR} && md5sum ${FILES[*]} 2>/dev/null" || true)"
    for f in "${FILES[@]}"; do
        [ -f "${LOCAL_DIR}/${f}" ] || { echo "跳过: 本地无 ${f}"; continue; }
        lsum="$(md5sum "${LOCAL_DIR}/${f}" | awk '{print $1}')"
        rsum="$(awk -v f="$f" '$2==f{print $1}' <<<"$remote_sums")"
        if [ "$lsum" != "$rsum" ]; then
            changed+=("$f")
        fi
    done
fi

# ---- 上传 ----
if [ ${#changed[@]} -eq 0 ]; then
    echo "==> 无修改, 跳过上传"
else
    echo "==> 上传 ${#changed[@]} 个修改文件: ${changed[*]}"
    ${SCP} "${changed[@]/#/${LOCAL_DIR}/}" "${REMOTE}:${REMOTE_DIR}/"
fi

# ---- 远程编译 ----
echo "==> 远程编译: make -C ${REMOTE_DIR} ${targets[*]}"
${SSH} "make -C ${REMOTE_DIR} ${targets[*]}"

echo "==> 完成"

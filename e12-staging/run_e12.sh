#!/usr/bin/env bash
# E1.2 四组对照 + cyclictest 交叉验证（板上运行）
# 用法: bash run_e12.sh [每组秒数]     冒烟 30 / 正式 300
#   组1 默认调度（ondemand，A55/A76 混跑）
#   组2 governor performance（不绑核）
#   组3 绑 A76 + performance
#   组4 绑 A76 + SCHED_FIFO 80 + mlockall
# 交叉验证: cyclictest 基线（默认）+ 同组4配置（方案原文 -m -p 80 -i 1000）
set -u
DIR=${E12DIR:-/mnt/nvme/e12}   # E12DIR=/mnt/nvme/e12-rt1 可切 RT 内核轮次，防覆盖 cut2 数据
SECS=${1:-300}
BIG=4-7   # cpu4-7 = A76 2.4GHz（实测 cpuinfo_max_freq=2400000；cpu0-3 A55 1.8G）
BIN=/mnt/nvme/e12/jitter_meter
GOV=/sys/devices/system/cpu/cpu%d/cpufreq/scaling_governor
mkdir -p "$DIR"

setgov() { local g=$1 c; for c in 0 1 2 3 4 5 6 7; do echo "$g" > "$(printf "$GOV" "$c")"; done; }
govnow() { cat "$(printf "$GOV" 4)"; }

echo "== E1.2 start $(date '+%F %T') governor=$(govnow) SECS=$SECS =="

echo "===== g1_default (${SECS}s, ondemand 混跑) ====="
"$BIN" -d "$SECS" -c "$DIR/g1_default.csv" | tee "$DIR/g1_default.txt"

echo "===== g2_perf (${SECS}s, governor=performance) ====="
setgov performance
"$BIN" -d "$SECS" -c "$DIR/g2_perf.csv" | tee "$DIR/g2_perf.txt"

echo "===== g3_bind (${SECS}s, 绑 A76 + performance) ====="
taskset -c $BIG "$BIN" -d "$SECS" -c "$DIR/g3_bind.csv" | tee "$DIR/g3_bind.txt"

echo "===== g4_bind_rt (${SECS}s, 绑 A76 + FIFO80 + mlockall) ====="
taskset -c $BIG chrt -f 80 "$BIN" -d "$SECS" -m -c "$DIR/g4_bind_rt.csv" | tee "$DIR/g4_bind_rt.txt"

setgov ondemand   # 用完恢复，别把板子挂在 performance 发热

echo "===== cyclictest 基线（默认调度 + ondemand） ====="
# 注意：板上 cyclictest 1.50 的 -h 接数字（直方图 μs 上限），--histfile= 才接文件
cyclictest -p 60 -i 1000 -D "$SECS" -h 1000 --histfile "$DIR/ct_g1.hist" 2>&1 | tee "$DIR/ct_g1.txt"

echo "===== cyclictest 同组4配置（绑核 + FIFO80 + mlock + performance） ====="
setgov performance
taskset -c $BIG chrt -f 80 cyclictest -m -p 80 -i 1000 -D "$SECS" -h 1000 --histfile "$DIR/ct_g4.hist" 2>&1 | tee "$DIR/ct_g4.txt"
setgov ondemand

echo "== E1.2 done $(date '+%F %T') governor=$(govnow) =="
echo "===== 汇总 ====="
tail -n +1 "$DIR"/g1_default.txt "$DIR"/g2_perf.txt "$DIR"/g3_bind.txt \
  "$DIR"/g4_bind_rt.txt "$DIR"/ct_g1.txt "$DIR"/ct_g4.txt

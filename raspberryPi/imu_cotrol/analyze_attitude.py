#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
analyze_attitude.py —— attitude.c CSV 离线分析: 反应速度与准确性指标

输入为 attitude.c 产生的 CSV(含 '#' 头注释运行配置 + 20 列数据)。

模式(可组合):
  (无模式)          日志质量门 + 末尾 5s 静态指标 + 事件摘要
  --static T0,T1    指定静态窗(秒): 各通道 σ/极差
  --step            事件检测: 每事件指标 + 三通道差分延迟 Δt50 + 汇总(中位/IQR)
  --ref A1,A2,...   配 --step: 每事件参考终角(deg, 手机水平仪读数), 报 bias
  --drift           静态角速度残差 + gyro-only 漂移斜率(°/min) + yaw 漂移
  --sweep A1,...    离线回放互补滤波(头注释常数+原始列+实测dt), 每 α 重算指标
  --plot OUT.png    三联图(全时序/最大事件放大/α 权衡或角速度), Agg 后端
  --json OUT        机器可读汇总
  --selftest        合成数据自检(不依赖硬件), 退出码非 0 即失败

方法学(与 README 对应):
  - 延迟核心指标为通道间差分 Δt50 = t50(fused) − t50(gyro-only):
    绝对 t50 含人手动作时长, 只能并列参考
  - α 扫描是"同一份记录回放不同 α", 不是重跑动作(动作波形不可复现)
  - 回放与 attitude.c 逐步一致(含 wrap/clamp/gate 次序), 录制 α 回放
    与 CSV 记录列的差应 < 0.01°, 否则先修一致再扫

用法示例:
  python3 analyze_attitude.py test.csv
  python3 analyze_attitude.py test.csv --step --ref 0,30,0 --plot out.png --json out.json
  python3 analyze_attitude.py test.csv --sweep 0.9,0.95,0.98,0.99 --plot sweep.png
  python3 analyze_attitude.py --selftest
"""
import argparse
import json
import math
import sys

import numpy as np

# 常数: 与 attitude.c 一致
DT_MIN_US = 100
DT_MAX_US = 10000
DT_GAP_US = 10500
PITCH_CLAMP = 85.0
PITCH_GATE_OFF = 80.0

# CSV 列下标
COL = dict(i=0, t=1, dt=2, ax=3, ay=4, az=5, gx=6, gy=7, gz=8, temp=9,
           roll_acc=10, pitch_acc=11, roll_g=12, pitch_g=13, yaw_g=14,
           roll_f=15, pitch_f=16, yaw_f=17, gate=18, marker=19)
NCOLS = 20


# ==================== CSV 解析 ====================

class Log:
    """一份 attitude CSV: 头注释配置 + 数据数组(numpy)"""

    def __init__(self, path):
        self.cfg = {}
        rows = []
        with open(path) as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                if line.startswith('#'):
                    self._parse_header(line.lstrip('#').strip())
                    continue
                parts = line.split(',')
                if len(parts) >= NCOLS:
                    rows.append([float(x) for x in parts[:NCOLS]])
        if not rows:
            raise ValueError(f"{path}: 无数据行")
        self.d = np.array(rows)
        self.t = self.d[:, COL['t']] / 1e6          # 秒
        self.dt = self.d[:, COL['dt']]              # µs(原始)
        self.gyro = self.d[:, [COL['gx'], COL['gy'], COL['gz']]]
        self.acc = self.d[:, [COL['ax'], COL['ay'], COL['az']]]
        self.bias = np.array(self.cfg.get('gyro_bias', (0, 0, 0)))
        self.wn = np.linalg.norm(self.gyro - self.bias, axis=1)  # dps
        self.an = np.linalg.norm(self.acc, axis=1)               # g
        self.duration = self.t[-1] - self.t[0]

    def _parse_header(self, s):
        """'attitude v1  start_epoch=...  mount=zm ...' → 键值对"""
        import re
        # gyro_bias_dps 是逗号组, 先单独提取(通用切分会拆散它)
        m = re.search(r'gyro_bias_dps=([-0-9.eE+,]+)', s)
        if m:
            self.cfg['gyro_bias'] = tuple(
                float(x) for x in m.group(1).split(','))
        for tok in s.replace(',', ' ').split():
            if '=' in tok:
                k, v = tok.split('=', 1)
                if k == 'gyro_bias_dps':
                    continue            # 已单独处理
                elif k in ('start_epoch',):
                    self.cfg[k] = int(v)
                elif k in ('alpha', 'tau_ms', 'acc_norm_static_g', 'gate_g',
                           'gate_hyst_g', 'gate_w_dps'):
                    self.cfg[k] = float(v)
                else:
                    self.cfg[k] = v

    def col(self, name):
        return self.d[:, COL[name]]


# ==================== 质量门 ====================

def quality_gate(log):
    """P0: dt p99<2ms、平均频率≥900Hz、无 NaN。返回 (通过, 摘要dict)"""
    dt_ms = log.dt[1:] / 1000.0
    med = float(np.median(dt_ms))
    p99 = float(np.percentile(dt_ms, 99))
    rate = (len(log.t) - 1) / log.duration if log.duration > 0 else 0.0
    nan = int(np.isnan(log.d).any(axis=1).sum())
    ok = p99 < 2.0 and rate >= 900 and nan == 0
    info = dict(rate_hz=round(rate, 1), dt_med_ms=round(med, 3),
                dt_p99_ms=round(p99, 3), nan_rows=nan, samples=len(log.t),
                duration_s=round(log.duration, 2), passed=bool(ok))
    print(f"[质量门 {'通过' if ok else '未通过'}] 频率 {rate:.0f}Hz  "
          f"dt 中位 {med:.3f}ms  p99 {p99:.3f}ms  NaN行 {nan}  "
          f"共 {len(log.t)} 样本 / {log.duration:.1f}s")
    if not ok:
        print("  提示: 频率不足或 dt 抖动大 → 用 -r 0 静默模式重测; NaN → 检查接线")
    return ok, info


# ==================== 静态指标 ====================

CHANS = [('roll_acc', 'roll·acc'), ('pitch_acc', 'pitch·acc'),
         ('roll_g', 'roll·gyro'), ('pitch_g', 'pitch·gyro'),
         ('roll_f', 'roll·融合'), ('pitch_f', 'pitch·融合')]


def static_stats(log, t0, t1):
    """[t0,t1] 秒窗口内各通道 σ / 极差 / 均值"""
    m = (log.t >= t0) & (log.t <= t1)
    if m.sum() < 100:
        print(f"[静态] 窗口 [{t0},{t1}] 样本不足({int(m.sum())})")
        return {}
    print(f"[静态] 窗口 [{t0:.2f},{t1:.2f}]s, n={int(m.sum())}")
    print(f"  {'通道':<12} {'均值°':>9} {'σ°':>8} {'极差°':>8}")
    out = {}
    for key, label in CHANS:
        c = log.col(key)[m]
        mean, sd = float(np.mean(c)), float(np.std(c))
        rng = float(np.max(c) - np.min(c))
        out[key] = dict(mean=round(mean, 3), sigma=round(sd, 4),
                        range=round(rng, 3))
        print(f"  {label:<12} {mean:>+9.3f} {sd:>8.4f} {rng:>8.3f}")
    return out


# ==================== 事件检测与阶跃指标 ====================

def find_events(log, still_dps=10.0, still_s=0.5, move_dps=30.0,
                persist=3, merge_gap_s=0.2):
    """按 ‖ω‖ 分割事件。
    返回事件列表: 每项 dict(i0,i1, t0,t_end, 前置静段是否≥0.3s)
    - 静段: wn<still_dps 持续≥still_s
    - t0: 事件内首个 wn>move_dps 且其后 persist 个样本仍>move_dps
    - t_end: 事件内最后一个 wn>move_dps 的时刻
    """
    t, wn = log.t, log.wn
    moving = wn > still_dps
    # moving 游程; 间隔 <merge_gap_s 的合并为一个事件
    runs = []
    i = 0
    n = len(moving)
    while i < n:
        if moving[i]:
            j = i
            while j + 1 < n and moving[j + 1]:
                j += 1
            runs.append([i, j])
            i = j + 1
        else:
            i += 1
    # 合并近邻游程
    merged = []
    for r in runs:
        if merged and t[r[0]] - t[merged[-1][1]] < merge_gap_s:
            merged[-1][1] = r[1]
        else:
            merged.append(r)

    events = []
    for (a, b) in merged:
        seg = slice(a, b + 1)
        # t0: 30dps 且 persist 持续
        idx0 = None
        for k in range(a, b + 1 - persist):
            if wn[k] > move_dps and all(wn[k + m] > move_dps for m in range(1, persist + 1)):
                idx0 = k
                break
        if idx0 is None:
            continue
        # t_end: 事件内最后一个 >move_dps 的下标
        above = np.where(wn[a:b + 1] > move_dps)[0]
        idx_end = a + int(above[-1])
        # 前置静段 ≥0.3s: 从 t0 向前数连续静止时长
        pre_ok = False
        k = idx0 - 1
        tquiet_start = t[idx0]
        while k >= 0 and wn[k] < still_dps:
            tquiet_start = t[k]
            k -= 1
        pre_ok = (t[idx0] - tquiet_start) >= 0.3
        events.append(dict(i0=idx0, i1=idx_end, t0=float(t[idx0]),
                           t_end=float(t[idx_end]), pre_ok=bool(pre_ok)))
    return events


def crossing_time(t, y, t_start, target):
    """t_start 之后 y 首次穿越 target 的时刻(相邻样本线性插值, 亚样本精度)"""
    for k in range(len(t) - 1):
        if t[k] < t_start:
            continue
        y0, y1 = y[k], y[k + 1]
        if (y0 - target) * (y1 - target) <= 0 and y0 != y1:
            frac = (target - y0) / (y1 - y0)
            return float(t[k] + frac * (t[k + 1] - t[k]))
    return None


def step_metrics(log, ev, ch_prefix):
    """单事件单轴(roll/pitch)指标。ch_prefix: 'roll'/'pitch'
    通道: acc=*_acc, gyro=*_g, fused=*_f; 返回 dict 或 None(无效事件)"""
    t = log.t
    i0, i1 = ev['i0'], ev['i1']
    chans = {name: log.col(f"{ch_prefix}_{suf}")
             for name, suf in (('acc', 'acc'), ('gyro', 'g'), ('fused', 'f'))}

    # 初值: t0 前 [0.3, 0.02]s 中位; 终值: t_end 后 [0.2, 0.6]s 中位
    m_init = (t >= ev['t0'] - 0.3) & (t <= ev['t0'] - 0.02)
    m_fin = (t >= ev['t_end'] + 0.2) & (t <= ev['t_end'] + 0.6)
    if m_init.sum() < 10 or m_fin.sum() < 10:
        return None
    res = dict(t0=ev['t0'], t_end=ev['t_end'], pre_ok=ev['pre_ok'], axis=ch_prefix)
    finals = {}
    for name, y in chans.items():
        init = float(np.median(y[m_init]))
        fin = float(np.median(y[m_fin]))
        fin_std = float(np.std(y[m_fin]))
        dtheta = fin - init
        res[f'{name}_init'] = init
        res[f'{name}_final'] = fin
        res[f'{name}_dtheta'] = dtheta
        finals[name] = (init, fin, dtheta, fin_std)
    if finals['fused'][3] > 0.5:
        res['clean'] = False   # 终值窗不平整(还在动), 列出但不入汇总
    else:
        res['clean'] = True
    return res


def event_table(log, events, refs=None):
    """全部事件的阶跃指标表 + 汇总(中位/IQR)。返回 (rows, 汇总dict)"""
    rows = []
    for ev in events:
        # 主轴: |Δθ_f| 大者
        rf = step_metrics(log, ev, 'roll')
        pf = step_metrics(log, ev, 'pitch')
        if rf is None or pf is None:
            continue
        pick = rf if abs(rf['fused_dtheta']) >= abs(pf['fused_dtheta']) else pf
        t = log.t
        ch = {name: log.col(f"{pick['axis']}_{suf}")
              for name, suf in (('acc', 'acc'), ('gyro', 'g'), ('fused', 'f'))}
        init = pick['gyro_init']
        dth = pick['gyro_dtheta']
        if abs(dth) < 2.0:      # 主轴净变化 <2° 的事件没有分析意义
            continue
        direction = 1.0 if dth > 0 else -1.0
        t10 = t50 = t90 = None
        y = ch['gyro']
        target = init + direction * abs(dth) * 0.1
        t10 = crossing_time(t, y, pick['t0'], target)
        t50 = crossing_time(t, y, pick['t0'], init + direction * abs(dth) * 0.5)
        t90 = crossing_time(t, y, pick['t0'], init + direction * abs(dth) * 0.9)
        pick['t10'], pick['t50'], pick['t90'] = t10, t50, t90
        # 各通道 t50 与差分 Δt50
        for name, y2 in ch.items():
            i2 = pick[f'{name}_init']
            d2 = pick[f'{name}_dtheta']
            if abs(d2) < 0.5:
                pick[f'{name}_t50'] = None
                continue
            dr = 1.0 if d2 > 0 else -1.0
            pick[f'{name}_t50'] = crossing_time(
                t, y2, pick['t0'], i2 + dr * abs(d2) * 0.5)
        # 过冲与整定(±1°), 用融合通道
        yf = ch['fused']
        fin_f = pick['fused_final']
        m_ev = (t >= pick['t0']) & (t <= pick['t_end'] + 1.0)
        if m_ev.sum() > 5 and abs(pick['fused_dtheta']) > 0.5:
            seg = yf[m_ev]
            peak = float(np.max(seg)) if dth > 0 else float(np.min(seg))
            pick['overshoot'] = max(0.0, direction * (peak - fin_f) / abs(dth))
        else:
            pick['overshoot'] = None
        m_set = (t >= pick['t_end']) & (t <= pick['t_end'] + 1.5)
        ts = t[m_set]
        ys = np.abs(yf[m_set] - fin_f)
        outside = np.where(ys > 1.0)[0]
        if len(outside) == 0:
            pick['settle_s'] = 0.0
        elif outside[-1] + 1 < len(ts):
            pick['settle_s'] = float(ts[outside[-1] + 1] - pick['t_end'])
        else:
            pick['settle_s'] = None   # 窗口结束仍未整定
        rows.append(pick)

    if not rows:
        print("[事件] 未检出可分析事件(需要净角度变化 ≥2°)")
        return [], {}

    print(f"[事件] 共 {len(rows)} 个 (×: 前置静段不足 或 终值不平整, 不入汇总)")
    print(f"  {'#':>2} {'轴':<5} {'Δθ_f°':>7} {'t50_abs':>8} {'Δt50_acc':>9} "
          f"{'Δt50_fused':>10} {'过冲%':>6} {'整定s':>6} {'净Δθ°':>7} ok")
    clean = []
    for k, r in enumerate(rows):
        dt_acc = (r['acc_t50'] - r['t50']) * 1000 if r.get('acc_t50') else None
        dt_fus = (r['fused_t50'] - r['t50']) * 1000 if r.get('fused_t50') else None
        ok = r['clean'] and r['pre_ok']
        if ok:
            clean.append(r)
        print(f"  {k:>2} {r['axis']:<5} {r['fused_dtheta']:>+7.2f} "
              f"{(r['t50'] - r['t0']) * 1000:>7.1f}m "
              f"{dt_acc if dt_acc is not None else float('nan'):>8.1f}m "
              f"{dt_fus if dt_fus is not None else float('nan'):>9.1f}m "
              f"{(r['overshoot'] or 0) * 100:>6.1f} "
              f"{r['settle_s'] if r['settle_s'] is not None else -1:>6.2f} "
              f"{r['gyro_dtheta']:>+7.2f} {'✓' if ok else '×'}")

    summ = {}
    if clean:
        def med_iqr(vals):
            v = [x for x in vals if x is not None and not math.isnan(x)]
            if not v:
                return None
            v.sort()
            n = len(v)
            med = v[n // 2] if n % 2 else (v[n // 2 - 1] + v[n // 2]) / 2
            q1 = v[max(0, (n - 1) // 4)]
            q3 = v[min(n - 1, 3 * (n - 1) // 4)]
            return med, q3 - q1

        for key in ('dt50_acc', 'dt50_fused', 'overshoot', 'settle'):
            vals = []
            for r in clean:
                if key == 'dt50_acc' and r.get('acc_t50'):
                    vals.append((r['acc_t50'] - r['t50']) * 1000)
                elif key == 'dt50_fused' and r.get('fused_t50'):
                    vals.append((r['fused_t50'] - r['t50']) * 1000)
                elif key == 'overshoot' and r.get('overshoot') is not None:
                    vals.append(r['overshoot'] * 100)
                elif key == 'settle' and r.get('settle_s') is not None:
                    vals.append(r['settle_s'])
            m = med_iqr(vals)
            summ[key] = m
        if summ.get('dt50_fused'):
            med, iqr = summ['dt50_fused']
            print(f"[汇总] Δt50(融合−陀螺) 中位 {med:.1f}ms  IQR {iqr:.1f}ms  "
                  f"(n={len(clean)}, 这就是滤波器的附加延迟)")
        if summ.get('overshoot'):
            med, iqr = summ['overshoot']
            print(f"[汇总] 过冲 中位 {med:.1f}%  IQR {iqr:.1f}%")
        if summ.get('settle'):
            med, iqr = summ['settle']
            print(f"[汇总] ±1° 整定时间 中位 {med:.2f}s  IQR {iqr:.2f}s")

    # 参考角 bias (--ref)
    if refs:
        print(f"[参考] 手机水平仪对照 (按事件顺序对 {min(len(refs), len(rows))} 个事件):")
        for k, ref in enumerate(refs[:len(rows)]):
            r = rows[k]
            bias = r['fused_final'] - ref
            print(f"  事件{k}: 融合终角 {r['fused_final']:+.2f}°  参考 {ref:+.2f}°  "
                  f"bias {bias:+.2f}°")
        biases = [rows[k]['fused_final'] - ref
                  for k, ref in enumerate(refs[:len(rows)])]
        if biases:
            print(f"  bias 均值 {np.mean(biases):+.2f}°  σ {np.std(biases):.2f}°")
    return rows, summ


# ==================== 漂移 ====================

def drift_stats(log):
    """静态角速度残差 + gyro-only/fused 角度漂移"""
    resid = log.wn  # 已去零偏; 静止时应≈0
    print(f"[漂移] 角速度残差(全程) 均值 {np.mean(resid):+.3f}dps  "
          f"σ {np.std(resid):.3f}dps")
    t = log.t
    span = t[-1] - t[0]
    if span < 10:
        print("  (记录<10s, 斜率意义有限)")
    for key, label in (('roll_g', 'roll·gyro'), ('pitch_g', 'pitch·gyro'),
                       ('yaw_g', 'yaw·gyro'), ('roll_f', 'roll·融合'),
                       ('pitch_f', 'pitch·融合'), ('yaw_f', 'yaw·融合')):
        y = log.col(key)
        slope = np.polyfit(t, y, 1)[0] * 60.0   # °/min
        print(f"  {label:<12} 斜率 {slope:+.3f}°/min  "
              f"首尾差 {y[-1] - y[0]:+.3f}°")


# ==================== α 离线回放 ====================
# 与 attitude.c 主循环逐步一致(重映射/零偏已在数据列与头注释中):
#   门限状态机(滞回+强制关) → 完整欧拉速率 → 积分(clamp/wrap) → 融合(wrap)

def wrap180(a):
    return (a + 180.0) % 360.0 - 180.0


def replay(log, alpha):
    """回放互补滤波, 返回 dict(roll_g,pitch_g,yaw_g,roll_f,pitch_f,yaw_f 数组)"""
    t = log.t
    n = len(t)
    roll_a = log.col('roll_acc')
    pitch_a = log.col('pitch_acc')
    bias = log.bias
    gate_g = log.cfg.get('gate_g', 0.08)
    gate_hyst = log.cfg.get('gate_hyst_g', 0.15)
    gate_w = log.cfg.get('gate_w_dps', 150.0)
    a0 = log.cfg.get('acc_norm_static_g', 1.0)

    out = {k: np.zeros(n) for k in ('roll_g', 'pitch_g', 'yaw_g',
                                    'roll_f', 'pitch_f', 'yaw_f')}
    gate_arr = np.zeros(n, dtype=int)

    # 初始化与 C 一致: gyro-only 与 fused 都从首样本 acc 角起步
    phi_g, the_g, psi_g = roll_a[0], pitch_a[0], 0.0
    phi_f, the_f, psi_f = roll_a[0], pitch_a[0], 0.0
    gate_on = 1
    out['roll_g'][0], out['pitch_g'][0] = phi_g, the_g
    out['roll_f'][0], out['pitch_f'][0] = phi_f, the_f

    for k in range(1, n):
        w = log.gyro[k] - bias
        wn = math.sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2])
        adev = abs(log.an[k] - a0)
        if gate_on:
            if adev > gate_hyst:
                gate_on = 0
        else:
            if adev < gate_g:
                gate_on = 1
        if gate_w > 0 and wn > gate_w:
            gate_on = 0
        if abs(the_f) > PITCH_GATE_OFF:
            gate_on = 0
        gate_arr[k] = gate_on

        raw_dt = log.dt[k]
        if raw_dt > DT_GAP_US:
            # 断续: 角度保持
            for kk in ('roll_g', 'pitch_g', 'yaw_g', 'roll_f', 'pitch_f', 'yaw_f'):
                out[kk][k] = out[kk][k - 1]
            continue
        dt = min(max(raw_dt, DT_MIN_US), DT_MAX_US) * 1e-6

        def rates(phi, the):
            s = w[1] * math.sin(math.radians(phi)) + \
                w[2] * math.cos(math.radians(phi))
            tt = math.tan(math.radians(the))
            c = math.cos(math.radians(the))
            return (w[0] + s * tt,
                    w[1] * math.cos(math.radians(phi)) -
                    w[2] * math.sin(math.radians(phi)),
                    s / c)

        pd, td, sd = rates(phi_g, the_g)
        phi_g = wrap180(phi_g + pd * dt)
        the_g = max(-PITCH_CLAMP, min(PITCH_CLAMP, the_g + td * dt))
        psi_g = wrap180(psi_g + sd * dt)

        pd, td, sd = rates(phi_f, the_f)
        phi_int = phi_f + pd * dt
        the_int = the_f + td * dt
        if gate_on:
            pa = phi_int + wrap180(roll_a[k] - phi_int)
            phi_f = alpha * phi_int + (1.0 - alpha) * pa
            ta = the_int + wrap180(pitch_a[k] - the_int)
            the_f = alpha * the_int + (1.0 - alpha) * ta
        else:
            phi_f = phi_int
            the_f = the_int
        phi_f = wrap180(phi_f)
        the_f = max(-PITCH_CLAMP, min(PITCH_CLAMP, the_f))
        psi_f = wrap180(psi_f + sd * dt)

        out['roll_g'][k], out['pitch_g'][k], out['yaw_g'][k] = phi_g, the_g, psi_g
        out['roll_f'][k], out['pitch_f'][k], out['yaw_f'][k] = phi_f, the_f, psi_f
    out['gate'] = gate_arr
    return out


def consistency_check(log, verbose=True):
    """录制 α 回放与 CSV 记录列的最大差; <0.01° 才可信 α 扫描"""
    alpha = log.cfg.get('alpha')
    if alpha is None:
        print("[一致性] 头注释缺 alpha, 跳过")
        return None
    rep = replay(log, alpha)
    diffs = {}
    for k in ('roll_f', 'pitch_f', 'roll_g', 'pitch_g'):
        diffs[k] = float(np.max(np.abs(rep[k] - log.col(k))))
    worst = max(diffs.values())
    if verbose:
        print(f"[一致性] 录制α={alpha} 回放 vs CSV 记录列 最大角度差:")
        for k, v in diffs.items():
            print(f"  {k:<8} {v:.5f}°")
        print(f"  → {'可信(全部<0.01°)' if worst < 0.01 else '不可信! 需先修一致再扫'}")
    return worst


def sweep_alphas(log, alphas, events):
    """每个 α 回放 → 静态σ + 事件Δt50。返回 {alpha: {sigma, dt50_med}}"""
    # 静态窗: 末尾 3s
    t0 = max(0.0, log.t[-1] - 3.0)
    m = log.t >= t0
    results = {}
    print(f"[α扫描] 静态窗=末尾3s, 事件数={len(events)}")
    print(f"  {'α':>6} {'τ@中位dt':>9} {'rollσ°':>8} {'pitchσ°':>8} "
          f"{'Δt50中位ms':>10}")
    for alpha in alphas:
        rep = replay(log, alpha)
        s_r = float(np.std(rep['roll_f'][m]))
        s_p = float(np.std(rep['pitch_f'][m]))
        # 事件 Δt50: 用回放的 fused/gyro 通道重算
        dt50s = []
        for ev in events:
            rf = rep['roll_f']
            pf = rep['pitch_f']
            m_init = (log.t >= ev['t0'] - 0.3) & (log.t <= ev['t0'] - 0.02)
            m_fin = (log.t >= ev['t_end'] + 0.2) & (log.t <= ev['t_end'] + 0.6)
            if m_init.sum() < 10 or m_fin.sum() < 10:
                continue
            dr = float(np.median(rf[m_fin]) - np.median(rf[m_init]))
            dp = float(np.median(pf[m_fin]) - np.median(pf[m_init]))
            axis_f, axis_g = (('roll_f', 'roll_g') if abs(dr) >= abs(dp)
                              else ('pitch_f', 'pitch_g'))
            yf = rep[axis_f]
            yg = rep[axis_g]
            i_f = float(np.median(yf[m_init]))
            d_f = float(np.median(yf[m_fin]) - i_f)
            i_g = float(np.median(yg[m_init]))
            d_g = float(np.median(yg[m_fin]) - i_g)
            if abs(d_g) < 2.0 or abs(d_f) < 0.5:
                continue
            t50f = crossing_time(log.t, yf, ev['t0'],
                                 i_f + (1 if d_f > 0 else -1) * abs(d_f) * 0.5)
            t50g = crossing_time(log.t, yg, ev['t0'],
                                 i_g + (1 if d_g > 0 else -1) * abs(d_g) * 0.5)
            if t50f and t50g:
                dt50s.append((t50f - t50g) * 1000)
        med_dt = float(np.median(log.dt[1:])) / 1000.0
        tau = alpha / (1 - alpha) * med_dt
        med = float(np.median(dt50s)) if dt50s else float('nan')
        results[alpha] = dict(sigma_roll=round(s_r, 4), sigma_pitch=round(s_p, 4),
                              dt50_med_ms=round(med, 1), tau_ms=round(tau, 1))
        print(f"  {alpha:>6.3f} {tau:>8.1f}m {s_r:>8.4f} {s_p:>8.4f} {med:>10.1f}")
    return results


# ==================== 画图(兼容 matplotlib 3.1) ====================

def make_plot(log, rows, sweep_res, out_png):
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt

    fig, axes = plt.subplots(3, 1, figsize=(12, 10))
    t = log.t

    ax = axes[0]
    ax.plot(t, log.col('roll_f'), label='roll fused', lw=0.8)
    ax.plot(t, log.col('pitch_f'), label='pitch fused', lw=0.8)
    ax.plot(t, log.col('roll_acc'), '.', ms=0.3, alpha=0.3, label='roll acc')
    ax.set_xlabel('t (s)')
    ax.set_ylabel('angle (deg)')
    ax.set_title('attitude (fused vs acc)')
    ax.legend(loc='upper right', fontsize=8)

    ax = axes[1]
    if rows:
        r = max(rows, key=lambda r: abs(r.get('gyro_dtheta') or 0))
        m = (t >= r['t0'] - 0.5) & (t <= r['t_end'] + 1.0)
        p = r['axis']
        ax.plot(t[m], log.col(f'{p}_g')[m], label=f'{p} gyro-only', lw=1.0)
        ax.plot(t[m], log.col(f'{p}_f')[m], label=f'{p} fused', lw=1.2)
        ax.plot(t[m], log.col(f'{p}_acc')[m], '.', ms=1.5, alpha=0.5,
                label=f'{p} acc')
        ax.axvline(r['t0'], color='r', ls='--', lw=0.8, label='motion start')
        ax.set_xlabel('t (s)')
        ax.set_ylabel('angle (deg)')
        ax.set_title(f"largest event zoom (Δθ={r['gyro_dtheta']:.1f}°)")
        ax.legend(loc='best', fontsize=8)
    else:
        ax.text(0.5, 0.5, 'no events', ha='center', va='center')

    ax = axes[2]
    if sweep_res:
        alphas = sorted(sweep_res)
        sig = [sweep_res[a]['sigma_roll'] for a in alphas]
        dly = [sweep_res[a]['dt50_med_ms'] for a in alphas]
        ax.plot(dly, sig, 'o-')
        for a, x, y in zip(alphas, dly, sig):
            ax.annotate(f'α={a}', (x, y), fontsize=8)
        ax.set_xlabel('Δt50 median (ms)  → 反应速度')
        ax.set_ylabel('static σ (deg)  → 平滑/精度')
        ax.set_title('speed-accuracy tradeoff')
    else:
        ax.plot(t, log.wn, lw=0.6)
        ax.set_xlabel('t (s)')
        ax.set_ylabel('|ω| (dps)')
        ax.set_title('angular rate (event detection)')

    fig.tight_layout()
    fig.savefig(out_png, dpi=120)
    print(f"[图] 已保存 {out_png}")


# ==================== selftest ====================

def selftest():
    """合成数据自检: 事件检测/穿越时刻/σ/回放一致性。退出码非0即失败"""
    rng = np.random.RandomState(42)
    fs = 1000.0
    n = 10 * int(fs)
    t = np.arange(n) / fs
    # 轨迹: 0-3s 静止0° → 150ms 线性斜坡到30° → 保持到 6.5s → 150ms 回0 → 静止
    th = np.zeros(n)
    ramp0, ramp1, ramp2 = 3.0, 3.15, 6.5
    m = t < ramp0
    th[m] = 0.0
    m = (t >= ramp0) & (t < ramp1)
    th[m] = 30.0 * (t[m] - ramp0) / (ramp1 - ramp0)
    m = (t >= ramp1) & (t < ramp2)
    th[m] = 30.0
    m = (t >= ramp2) & (t < ramp2 + 0.15)
    th[m] = 30.0 * (1 - (t[m] - ramp2) / 0.15)
    m = t >= ramp2 + 0.15
    th[m] = 0.0

    dth = np.gradient(th) * fs                   # deg/s
    noise_g = 0.3                                # dps σ
    noise_a = 0.002                              # 加计噪声
    gx = dth + rng.randn(n) * noise_g

    # 组装成 Log 形状(俯仰平面运动: 规范系 ax=-sinθ, ay=噪, az=cosθ)
    d = np.zeros((n, NCOLS))
    d[:, COL['t']] = np.arange(n) * (1e6 / fs)
    d[:, COL['dt']] = np.concatenate(([0], np.ones(n - 1) * (1e6 / fs)))
    ax_ = -np.sin(np.radians(th)) + rng.randn(n) * noise_a
    ay_ = rng.randn(n) * noise_a
    az_ = np.cos(np.radians(th)) + rng.randn(n) * noise_a
    d[:, COL['ax']] = ax_
    d[:, COL['ay']] = ay_
    d[:, COL['az']] = az_
    d[:, COL['gy']] = gx
    d[:, COL['roll_acc']] = np.degrees(np.arctan2(ay_, az_))
    d[:, COL['pitch_acc']] = np.degrees(
        np.arctan2(-ax_, np.sqrt(ay_**2 + az_**2)))

    log = Log.__new__(Log)
    log.d = d
    log.t = d[:, COL['t']] / 1e6
    log.dt = d[:, COL['dt']]
    log.gyro = d[:, [COL['gx'], COL['gy'], COL['gz']]]
    log.acc = d[:, [COL['ax'], COL['ay'], COL['az']]]
    log.cfg = dict(alpha=0.98, gyro_bias=(0, 0, 0), acc_norm_static_g=1.0,
                   gate_g=0.08, gate_hyst_g=0.15, gate_w_dps=150.0)
    log.bias = np.zeros(3)
    log.wn = np.linalg.norm(log.gyro - log.bias, axis=1)
    log.an = np.linalg.norm(log.acc, axis=1)
    log.duration = log.t[-1] - log.t[0]

    fails = []

    # 1) 事件检测: 应检出 2 个(上升/下降), t0 接近 ramp0 与 ramp2
    evs = find_events(log)
    if len(evs) != 2:
        fails.append(f"事件数 {len(evs)} != 2")
    else:
        if abs(evs[0]['t0'] - ramp0) > 0.01:
            fails.append(f"事件1 t0 偏差 {evs[0]['t0'] - ramp0:.4f}s > 10ms")
        if abs(evs[1]['t0'] - ramp2) > 0.01:
            fails.append(f"事件2 t0 偏差 {evs[1]['t0'] - ramp2:.4f}s > 10ms")

    # 2) 穿越时刻: 真值 t50 = ramp0 + 0.075
    y = th
    tc = crossing_time(log.t, y, ramp0, 15.0)
    if tc is None or abs(tc - (ramp0 + 0.075)) > 0.002:
        fails.append(f"t50 恢复误差 {tc} vs {ramp0 + 0.075}")

    # 3) 回放一致性(selftest 内部: 直接验证回放对理想输入收敛到真值)
    rep = replay(log, 0.98)
    err_final = abs(rep['pitch_f'][int(n * 0.95)] - th[int(n * 0.95)])
    # 终态 0°, 融合稳态误差 ~ τ·零偏(此处零偏=0) → 应很小
    if err_final > 0.05:
        fails.append(f"回放终态误差 {err_final:.3f}° > 0.05°")
    # 平台段(4-6s)融合应跟踪 30°
    mplat = (log.t > 4.5) & (log.t < 6.0)
    err_plat = float(np.max(np.abs(rep['pitch_f'][mplat] - th[mplat])))
    if err_plat > 0.2:
        fails.append(f"平台跟踪误差 {err_plat:.3f}° > 0.2°")
    # 回放 gyro-only 在平台应≈30°(噪声积分漂移受限: 3.5s×噪声σ0.3/√3… 宽松2°)
    err_g = abs(float(np.mean(rep['pitch_g'][mplat])) - 30.0)
    if err_g > 2.0:
        fails.append(f"gyro积分平台偏差 {err_g:.3f}° > 2°")

    # 4) 静态σ: 注入的加计噪声 → roll_acc σ 可复现量级(≈noise_a 弧度→度)
    m0 = log.t < 2.0
    sig = float(np.std(d[m0, COL['roll_acc']]))
    expect = noise_a * 180 / np.pi         # ≈0.11°
    if not (0.3 * expect < sig < 3 * expect):
        fails.append(f"静态σ {sig:.4f}° 偏离预期 {expect:.4f}° 量级")

    if fails:
        print("[selftest] 失败:")
        for f in fails:
            print("  ✗", f)
        return 1
    print("[selftest] 全部通过 (事件检测/穿越时刻/回放跟踪/静态σ)")
    return 0


# ==================== 主入口 ====================

def main():
    ap = argparse.ArgumentParser(
        description='attitude.c CSV 离线分析: 反应速度与准确性')
    ap.add_argument('csv', nargs='?', help='attitude CSV 路径')
    ap.add_argument('--static', help='静态窗 T0,T1 (秒)')
    ap.add_argument('--step', action='store_true', help='事件阶跃指标')
    ap.add_argument('--ref', help='每事件参考终角 deg, 逗号分隔(配 --step)')
    ap.add_argument('--drift', action='store_true', help='漂移分析')
    ap.add_argument('--sweep', help='α 扫描列表, 逗号分隔(离线回放)')
    ap.add_argument('--plot', help='输出图 PNG 路径')
    ap.add_argument('--json', dest='json_out', help='输出 JSON 汇总')
    ap.add_argument('--selftest', action='store_true', help='合成数据自检')
    args = ap.parse_args()

    if args.selftest:
        sys.exit(selftest())
    if not args.csv:
        ap.error('需要 CSV 路径或 --selftest')

    log = Log(args.csv)
    print(f"文件: {args.csv}  {len(log.t)} 样本 / {log.duration:.1f}s  "
          f"mount={log.cfg.get('mount')} α={log.cfg.get('alpha')}")

    summary = {}
    ok, qinfo = quality_gate(log)
    summary['quality'] = qinfo

    events = find_events(log) if args.step or args.sweep or args.plot else []
    print(f"[事件] 检出 {len(events)} 段运动") if events else None

    if args.static:
        t0, t1 = (float(x) for x in args.static.split(','))
        summary['static'] = static_stats(log, t0, t1)
    elif not (args.step or args.sweep or args.drift):
        # 默认: 末尾 5s 静态
        t0 = max(0.0, log.t[-1] - 5.0)
        summary['static'] = static_stats(log, t0, log.t[-1])

    rows = []
    if args.step:
        refs = [float(x) for x in args.ref.split(',')] if args.ref else None
        rows, summ = event_table(log, events, refs)
        summary['step'] = summ

    if args.drift:
        drift_stats(log)

    if args.sweep:
        consistency_check(log)
        alphas = [float(x) for x in args.sweep.split(',')]
        summary['sweep'] = sweep_alphas(log, alphas, events)
    elif args.step or args.plot:
        consistency_check(log)

    if args.plot:
        sweep_res = summary.get('sweep')
        make_plot(log, rows, sweep_res, args.plot)

    if args.json_out:
        with open(args.json_out, 'w') as f:
            json.dump(summary, f, ensure_ascii=False, indent=1, default=str)
        print(f"[JSON] 已保存 {args.json_out}")


if __name__ == '__main__':
    main()

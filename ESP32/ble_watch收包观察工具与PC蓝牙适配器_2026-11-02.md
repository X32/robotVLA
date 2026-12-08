# BLE 收包观察工具与 PC 蓝牙适配器记录（2026-11-02 晚）

> 上下文：LE 2M PHY 结论已定（《LE2M_PHY实验报告_2026-11-01.md》），本篇记录两件后续：
> ① PC 侧 USB 蓝牙接收器的排查与稳定性结论；② 为"肉眼看到收包"新写的
> `ble_watch.py` 工具（含 3 个踩坑实录）。固件零改动。

## 0. 结论先行

| 事项 | 结论 |
| --- | --- |
| PC 蓝牙接收器 | Edimax 7392:b611（Realtek，**BT 4.0**）→ 原 USB 口闪断，**换口后稳定**；无 LE 2M PHY，只能跑 1M 实验 |
| 新工具 | `ble_watch.py`：逐包实时打印 + 丢包检测 + 布局自动识别，已部署香橙派并实测通过 |
| ESP32 固件 | 实测确认就是零丢失生产版（125 包/s、996 样本/s、丢失 0），**未动固件** |
| 数据链路 | PC 扫描可发现 `x32-ble-lab`；香橙派连接→订阅→收包全链路 10s 复测无丢失 |

---

## 1. PC USB 蓝牙接收器（Edimax）

### 1.1 识别

| 项 | 值 |
| --- | --- |
| USB ID | `7392:b611`，Realtek（RTL8821 组合卡，SerialNumber 00e04c000001） |
| 蓝牙版本 | **HCI 4.0 / LMP 4.0**（Subversion 0x8821）→ **BLE 有，LE 2M PHY 无** |
| 驱动/栈 | `btusb` + BlueZ 5.64 |
| 控制器 | `hci0` = `08:BE:AC:14:0C:23`，UP RUNNING |

### 1.2 闪断现象与根因处理

原口 `usb 1-5` 上 3 分钟内掉 4 次（设备号 6→7→14→15→16→18），内核日志：

```
usb 1-5: USB disconnect, device number 15
Bluetooth: hci0: Opcode 0x0c03 failed: -19      # HCI Reset 报 ENODEV
usb usb1-port5: Cannot enable. Maybe the USB cable is bad?
```

`0x0c03` = HCI Reset，`-19` = ENODEV——USB 链路层断开，不是蓝牙协议问题。
**换到主板后置另一口（`usb 1-10`）后**：16 分钟零断连 + 10 分钟后台
`journalctl -k -f` 监视零事件；旧口 1-5 插鼠标工作正常，排除口本身损坏。

### 1.3 功能验证（20 秒 LE 扫描）

```
发现 12 台设备（含 x32-ble-lab / midea / 小米电视…）
hci0 RX events: 1622 → 3646 (+2024)   # 控制器真实在收 ADV 报文
```

注：首次 8 秒扫描 0 结果是扫描启动慢+窗口短，非故障。

### 1.4 对实验的用途边界

- ✅ 可当 PC 侧第二个 BLE central：扫描/GATT/1M PHY 吞吐对照
- ❌ 不能做 2M PHY A/B：2M 是 BLE 5 特性，LMP 4.0 不支持；ESP32 请求 2M
  会被协商回 1M。**2M 结论仍以香橙派（RTL8852BE）数据为准**

---

## 2. ble_watch.py —— 香橙派收包实时打印工具

### 2.1 背景

`ble_rx.py tp` 模式只有每 2 秒的统计行，看不到单包；想"肉眼看到收蓝牙报"
需要逐包打印 + 丢包告警。三脚本已保存两处：

- 香橙派：`/mnt/nvme/workplace/linuxkernal/`（与 bt8852.dts/.dtbo 同目录）
- 本地：`ble_lab/tools/`（同步副本）

### 2.2 用法（香橙派上）

```bash
cd /mnt/nvme/workplace/linuxkernal
# ⚠ bleak 装在 venv 里, 系统 python3 没有它
/root/ble-venv/bin/python3 ble_watch.py                  # 默认: 每10包1行 + 每2s统计
/root/ble-venv/bin/python3 ble_watch.py --every 1        # 每包都打(125行/s 刷屏)
/root/ble-venv/bin/python3 ble_watch.py --every 0        # 只看统计行与丢包警告
/root/ble-venv/bin/python3 ble_watch.py --raw            # 整包hex(调试布局)
/root/ble-venv/bin/python3 ble_watch.py -d 30            # 限时30s自动结束
```

Ctrl+C 随时结束并输出总结。注意：**多进程同读一个 tty 会瓜分字节流**——
观察 ESP32 串口时保持单读者（pkill 旧 cat，`fuser /dev/ttyUSB0` 核查）。

### 2.3 实测输出（10 秒验证）

```
[22:02:55.481442] #19784550 dt= 14.9ms 8样本 ax= 29696 ay=-27406 az= -9737 | gx= -2305 gy= -3841 gz=-22785
  [统计   8.0s]    125 包/s     996 样本/s   29.2 KB/s  丢失 0

[总结] 1251 包 / 10.0s = 125 包/s | 10005 样本 = 996 样本/s (IMU采样率) | 293 KB, 丢失 0
[包间隔 ms] min=2.20 中位=10.10 p95=14.78 max=44.78
```

- 包间隔 2.2ms / 10.1ms 交替 = 连接事件（15ms）内连发 2-3 条 notify 的形态，
  与 11-01 报告 §6 的空口时序分析一致
- "样本/s" 才是 IMU 真实采样率（996-997Hz）；"包/s" 只是 notify 速率

### 2.4 设计要点（换固件版本也兼容）

1. **布局自动识别**：首包前 4 字节 == `IMU2`(0x32554D49 小端) → 阶段5 布局
   （N×30B 样本，每样本 magic(4LE)+seq(4LE)+t_us(8LE)+7×int16 大端）；
   否则按阶段4 流 seq 布局。
2. **判丢用"末样本 seq 推进量"**（imu2 模式）：相邻两包末样本 seq 应推进
   *前包样本数*（8），差值超出才是真丢。首包可能是半批（订阅瞬间在途批，
   实测 5 样本），从第 3 包起才计丢。
3. **丢包段去重**：连续丢包只在开始打一行 ⚠️、恢复打一行 ✅，累计量进统计行，
   避免 125 行/s 刷屏。
4. **统计时长定格**：`end_t` 在 `stop_notify()` 之前取——bleak 收尾要 1-2s，
   不定格总结时长会被虚增（实测 10s 跑成 13.9s）。
5. bleak 显示 `MTU=23` 是 `_acquire_mtu()` 前的默认值（会有 UserWarning），
   真实协商以实际收包长度为准（实测 240B → MTU≥243）。

### 2.5 开发过程踩坑实录（3 个）

| # | 现象 | 根因 | 修正 |
| --- | --- | --- | --- |
| 1 | `--every 1` 一行都不打 | `n % 1 == 1` 永假 | 改 `(n-1) % N == 0` |
| 2 | 首测报"每包丢 4294967295" | 按阶段4 布局把 **IMU2 魔数当 seq**（恒定值，差值 -1 回绕成 4G） | 布局自动识别（§2.4-1） |
| 3 | 稳态仍报"每包丢 7" | imu2 布局按 `+1` 期望 seq，但相邻包末样本 seq 推进量 = 包内样本数(8)，5 样本半批首包又误导了一轮 | stride 判丢 + 跳过首包（§2.4-2） |

教训：**判丢逻辑必须匹配发送端的 seq 推进语义**——阶段4 是"每 notify +1"，
阶段5 是"每 notify +批量"；拿到恒定 seq 先想到魔数/头部字段，不要急着当丢包。

---

## 3. 环境备忘（本次新增确认）

| 项 | 值 |
| --- | --- |
| 香橙派 ssh | `root@192.168.4.55` 免密直连（~/.ssh/config 已配 User root） |
| 香橙派 bleak | **只在 `/root/ble-venv`**（python3.13）；系统 `/usr/bin/python3` 无 bleak |
| 香橙派 hci0 | `C0:4B:24:F9:A0:A7` UP RUNNING（11-03 复测仍 UP；btmgmt phy 全掩码设置重启后会丢，用 2M 前需重设） |
| PC 端 ESP32 串口 | CH340 在位（/dev/ttyUSB0），烧录可用 |
| PC 端扫描 ESP32 | 可见 `x32-ble-lab D8:85:AC:D3:C6:7E` |

## 4. 命令速查

```bash
# --- 香橙派: 收包观察 ---
ssh root@192.168.4.55
cd /mnt/nvme/workplace/linuxkernal && /root/ble-venv/bin/python3 ble_watch.py

# --- PC: 蓝牙狗健康监控 ---
watch -n1 'hciconfig -a | head -4'                    # 状态/错误计数
journalctl -k -f | grep -iE 'usb 1-10|hci0|btusb'     # 闪断监视
timeout 20 python3 - <<'EOF'                          # 20s LE 扫描功能测试(驱动bluetoothctl)
import subprocess, time
p = subprocess.Popen(['bluetoothctl'], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
p.stdin.write('scan on\n'); p.stdin.flush(); time.sleep(20)
p.stdin.write('scan off\nquit\n'); p.stdin.flush()
out, _ = p.communicate(timeout=15)
print(sum(1 for l in out.splitlines() if 'NEW' in l and 'Device' in l), "台设备")
EOF
```

---

*关联文档：《LE2M_PHY实验报告_2026-11-01.md》（PHY 结论与 §9 复现命令）、
《ESP32S3与香橙派BLE协议实验方案.md》（五阶段实验主文档）、
《ESP32S3_BLE_IMU面试表达文案.md》（面试表达）*

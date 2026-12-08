# ESP32-S3 与香橙派 BLE 蓝牙协议实验方案

> 目标：ESP32-S3（NimBLE）↔ 香橙派 5 Plus（RTL8852BE / BlueZ 5.82，2026-11-01
> 已点亮 hci0）双板 BLE 协议实验。**先裸协议、后 IMU 数据流**，每个阶段都用
> `btmon` 抓真实报文对着协议栈分层"对号入座"——协议实验的核心教学法。
>
> 交付物（2026-11-01 落盘，IDF v6.0.3 板上编译零警告通过）：
>
> - 工程 `ble_lab/`：五阶段单文件演进（`main/main.c` 顶部 `BLE_LAB_STAGE` 宏切换）
> - 香橙派工具 `ble_lab/tools/ble_rx.py`（scan/echo/吞吐三模式）+
>   `ble2udp_bridge.py`（BLE→UDP 网关，阶段 5 用）+
>   `ble_watch.py`（收包逐行实时打印，2026-11-02 增，用法见
>   《ble_watch收包观察工具与PC蓝牙适配器_2026-11-02.md》）
>
> 硬件事实先行：**ESP32-S3 只有 BLE 5.0，无经典蓝牙（BR/EDR）**——本实验天然
> 全程 BLE；香橙派侧 hci0 已 UP（附录见《香橙派裁剪指南》§8 点亮实录）。
> 全程不用 WiFi → 报告 §7 记的"WiFi/BLE 共用天线共存"问题天然规避。

## 0. 结论先行：这组实验做什么、为什么值得做

| 阶段 | 名称         | ESP32 侧       | 香橙派侧                     | 学到的协议层   |
| ---- | ------------ | -------------- | ---------------------------- | -------------- |
| 0    | 双端就绪     | （无代码）     | hci0/btmon 冒烟              | HCI            |
| 1    | 广播被扫     | STAGE=1 广播   | scan + btmon 解报文          | GAP/ADV        |
| 2    | 反向扫描     | STAGE=2 扫描   | advertise on 当被扫方        | GAP/扫描       |
| 3    | GATT echo    | STAGE=3 服务端 | bluetoothctl 读写订阅        | ATT/GATT       |
| 4    | 吞吐调参     | STAGE=4 满速流 | ble_rx.py 测吞吐             | 连接参数/L2CAP |
| 5    | IMU over BLE | STAGE=5 数据流 | ble2udp_bridge.py→cube_view | 全栈实战       |
| 6    | （进阶留白） | 配对加密/调优  | —                           | SMP            |

与既有资产的接续：阶段 5 把 `icm42688_stream`（WiFi UDP 路线，961pps）的
采样架构原样搬到 BLE 路线，终点还是 PC `cube_view`——**同一条数据、两条
传输路径、一份对照数据**，这就是 IMU 项目的"BLE 篇"。

## 1. 原理铺垫：BLE 协议栈分层（btmon 报文对号表）

```
┌─────────────────────────────────────────────────────────────┐
│ GAP      广播/扫描/连接建立        ← 阶段1/2 在这层做实验     │
│ GATT     服务/特征/描述符的抽象     ← 阶段3 的"菜单"          │
│ ATT      属性表的读写/订阅协议      ← 阶段3 btmon 逐包看这层  │
│ L2CAP    逻辑通道复用/分段          ← 阶段4 吞吐的物理约束    │
│ HCI      主机↔控制器接口           ← btmon 看到的就是这层    │
│ Controller 射频/链路层(连接间隔)    ← 阶段4 CONN_ITVL 调这里  │
└─────────────────────────────────────────────────────────────┘
```

**三个关键概念**（实验中反复出现）：

1. **广播（ADV）**：没连接时设备在 37/38/39 三个信道轮播小报文（≤31B），
   谁都能听。"多久播一次"（ADV interval）决定被发现延迟和功耗——阶段 1
   实验 A 就是量化这个。
2. **连接（Connection）**：主设备（香橙派）发起，之后双方按"连接间隔"
   （conn interval，7.5ms~4s）定时醒来交换数据。**间隔是吞吐与功耗的
   总开关**——阶段 4 画它的曲线。
3. **notify**：服务端主动推、客户端写 CCCD 订阅。比 indicate 快（不等确认），
   是传感器流的标配——阶段 3/4/5 的数据通道。

**视角边界（诚实声明）**：btmon 抓的是 **HCI 层**（主机↔控制器之间的对话），
不是空口无线电波。看协议流程足够；要看空口原始比特需要专用 sniffer 硬件，
本实验不做。

## 2. 环境与工程结构

```
香橙派(已有)                    PC                          ESP32-S3
hci0 点亮(指南§8)    build/flash: idf.py(USB)        ble_lab 工程
bluez 5.82 + btmon   cube_view(收 UDP)               /dev/ttyUSB0 (CH340)
pip3 install bleak   source .../esp-idf-v6.0.3/export.sh
```

```bash
# 香橙派一次性(⚠ Debian 13 PEP 668 禁止 pip 直装系统环境, 2026-11-01 实测):
apt install -y python3-full
python3 -m venv /root/ble-venv && /root/ble-venv/bin/pip install bleak
# 之后脚本都用: sudo /root/ble-venv/bin/python tools/ble_rx.py ...
# (实验专用板图省事也可 pip3 install --break-system-packages bleak)
# PC 一次性(烧录用):
source ~/Desktop/software/esp32/esp-idf-v6.0.3/export.sh
cd .../ESP32/ble_lab && idf.py set-target esp32s3   # 已做过, build/ 在
```

工程结构（阶段切换只动一个宏）：

```
ble_lab/
├── CMakeLists.txt / sdkconfig.defaults   # NimBLE + ATT_PREFERRED_MTU=256
│                                         # + NIMBLE_LOG_LEVEL_WARNING(测速必关) + FREERTOS_HZ=1000
├── main/main.c                           # BLE_LAB_STAGE 1~5
└── tools/{ble_rx.py, ble2udp_bridge.py, ble_watch.py}  # 香橙派侧(观察/实验/网关)
```

`main.c` 顶部的实验变量：

| 宏                     | 默认 | 作用                                       | 哪个阶段调                   |
| ---------------------- | ---- | ------------------------------------------ | ---------------------------- |
| `BLE_LAB_STAGE`      | 5    | 阶段开关（1~5；当前默认=最新完成阶段 5）   | 每阶段                       |
| `ADV_MS`             | 100  | 广播间隔 ms                                | 1（实验 A：20/100/1000）     |
| `CONN_ITVL_UNITS`    | 12   | 连接间隔（×1.25ms）                       | 4（曲线：6/12/24/40）        |
| `THROUGHPUT_PAYLOAD` | 244  | 单包载荷                                   | 4                            |
| `PHY_2M_EN`          | 1    | 连接后请求 LE 2M PHY                       | 4（香橙派需先 btmgmt 选 2M） |
| `BATCH_N`            | 8    | 每条 notify 装的样本数（8×30=240B≤244B） | 5（批量版核心）              |

自定义服务（阶段 3+ 注册，UUID 串显形 `11223344-5566-7788-99AA-BBCCDDEE00XX`；
⚠ `BLE_UUID128_INIT` 的字节序是**小端**=串显逆序，教程抄串显字节序必错）：

```
服务 ...0001
 ├─ 特征 ...0002  READ|WRITE   ← echo: 写啥读啥 (阶段3)
 └─ 特征 ...0003  NOTIFY       ← 流通道 (阶段3计数/4吞吐/5 IMU 30B包)
```

## 3. 六阶段实验步骤（每阶段：ESP32 烧录 → 香橙派操作 → 验收指纹）

### 阶段 0：双端就绪（不写代码）

```bash
# 香橙派:
hciconfig hci0 up && hciconfig hci0 | head -2      # UP RUNNING
bluetoothctl --version                              # 5.82
sudo btmon &                                        # 挂上监听
sudo hciconfig hci0 lescan                          # 扫 3 秒 Ctrl-C
# PC: ble_lab 目录 idf.py build                     # 阶段1已默认编译通过
```

**✅ 指纹**：btmon 窗口里出现 `LE Set Scan Enable` 命令和一串
`LE Advertising Report` 事件——这就是 HCI 层的"扫描"长什么样。

### 阶段 1：ESP32 广播 → 香橙派扫描（GAP）

```bash
# PC: 烧录阶段1 (默认) + 看串口
idf.py -p /dev/ttyUSB0 flash monitor
#   串口期望: [SYNC] BLE 栈就绪, 本机地址 xx:...  →  [ADV] 广播中 "x32-ble-lab" @ 100 ms

# 香橙派:
sudo bluetoothctl scan on        # 等 5s, list 里应出现 x32-ble-lab
sudo bluetoothctl scan off
```

**实验 A（广播间隔 vs 被发现延迟）**：PC 上改 `ADV_MS` 为 20/100/1000
分别烧录，香橙派每次 `sudo python3 tools/ble_rx.py scan -t 15`，脚本自动
报"扫描开始→首次看到"耗时。三次对比填表：

| ADV_MS | 理论首现期望 | 实测首现 (s) |
| ------ | ------------ | ------------ |
| 20     | ≈0.02~0.1   |              |
| 100    | ≈0.1~0.5    |              |
| 1000   | ≈0.5~2      |              |

**btmon 对号**：ADV 报文 = `LE Advertising Report` 事件里一串 AD
structure：`02 01 06`（长度2/类型Flags/BLE-only+可发现）+ 完整本地名
（`0x0A` + ASCII）。在 btmon 输出里找到自己设备的这两段。

**✅ 指纹**：scan 列表出现 x32-ble-lab；实验 A 三行数据入表。

### 阶段 2：反向——ESP32 扫描（bt_scan 的原使命）

```bash
# 香橙派: 让自己可被扫(BlueZ 的 LE 广播)
sudo bluetoothctl advertise on        # 广播名默认是主机名 orangepi5-plus

# PC: 改 BLE_LAB_STAGE 2 → 烧录
idf.py -p /dev/ttyUSB0 flash monitor
#   串口期望: 一串 [SCAN] ... RSSI=-xx 名字="..."
#   其中一行带 ← 🎯 香橙派在广播!
```

**看什么**：RSSI 是负

的 dBm，越接近 0 信号越强（板间距 1m 典型 -50~-70）；
主动扫描（`passive=0`）会发 SCAN_REQ 索要扫描响应——名字在响应里。

**✅ 指纹**：ESP32 串口看到香橙派的广播行。

### 阶段 3：GATT 连接 + echo（ATT/GATT，核心阶段）

```bash
# PC: BLE_LAB_STAGE 3 → 烧录
# 香橙派(交互式, 学 bluetoothctl 的 gatt 菜单):
sudo btmon &                                   # 另一个窗口挂好
sudo bluetoothctl
[bluetooth]# scan on
[bluetooth]# scan off
[bluetooth]# connect <x32-ble-lab 的 MAC>     # ESP32 串口同步打印 [GAP] 已连接
[NEW] Primary Service  11223344-...-0001
[NEW] Characteristic  11223344-...-0002       (read/write)
[NEW] Characteristic  11223344-...-0003       (notify)
[bluetooth]# menu gatt
[bluetooth]# select-attribute 11223344-5566-7788-99aa-bbccddee0002
[bluetooth]# write "hello"                    # ESP32 串口: [GATT] echo 写入 5 字节
[bluetooth]# read                             # 读回 hello
[bluetooth]# select-attribute ...0003
[bluetooth]# notify on                        # 订阅! 每秒一条 4B 计数
... 30 30 30 30 30 ... (notify 数据)
[bluetooth]# notify off
[bluetooth]# back, disconnect
```

**btmon 对号（本阶段精华，逐包看 ATT）**：

| btmon 里看到的                                | 协议动作                        | 对应操作       |
| --------------------------------------------- | ------------------------------- | -------------- |
| `Exchange MTU Request/Response`             | MTU 协商（247）                 | connect 时自动 |
| `Read By Group Type Request`(0x1800/0x1801) | 发现全部主要服务                | connect 后自动 |
| `Read By Type Request`(0x2a00 等)           | 发现特征/读 GAP 名字            | 自动           |
| `Write Request`(handle=echo)                | 写 echo 特征                    | write "hello"  |
| `Read Request`                              | 读回                            | read           |
| `Write Request`(CCC handle 0x??, 01 00)     | **订阅 notify = 写 CCCD** | notify on      |
| `Handle Value Notification`                 | 服务端推送                      | 之后每秒一条   |

一键版（代替手工 bluetoothctl）：`sudo python3 tools/ble_rx.py echo`
（写→读→比对→订阅 10s 数包）。

**✅ 指纹**：echo 读回与写入一致；订阅后 10s 收到 ≈10 条计数；btmon 表
7 行逐一对上。

### 阶段 4：连接参数与吞吐（协议性能）

> 详细实验记录、根因分析与低延迟保留方案见
> [`LE2M_PHY实验报告_2026-11-01.md`](LE2M_PHY实验报告_2026-11-01.md)。

```bash
# PC: BLE_LAB_STAGE 4 → 烧录 (连接后请求 conn interval=15ms; 对端订阅后满速 notify)
# 香橙派:
sudo python3 tools/ble_rx.py tp -d 20
#   [conn] 已连接, MTU=247, 载荷上限=244B
#   [ 2.0s]  ~320 包/s = ~77 KB/s (1M)  /  ~570 包/s = ~136 KB/s (2M)  丢失 0
#   [总结] 包间隔 min/中位/p95/max ms

# 曲线实验: CONN_ITVL_UNITS 依次 6 / 12 / 24 / 40 (7.5/15/30/50ms)
# 每档重烧 ESP32 + 重跑 tp 填表
```

**⚠️ 2026-11-01 重大修正：先关日志再测速。** 初版测到的「≈128 包/s =
30.5 KB/s 天花板」是 **UART 日志限速**，不是 BLE 能力：NimBLE 默认 INFO 级别
对每条 notify 打两行日志（`GATT procedure initiated: notify` + `att_handle=18`），
115200 波特率同步输出 ≈8ms/条，把发送任务卡成 8ms/包 ≈125 包/s。证据链：
串口时间戳恒为 8ms/周期（≈两行日志的 UART 时间）；`sdkconfig.defaults` 置
`CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING=y` 后同一固件 1M PHY 从 122 → ~320 包/s
（2.5×）。**旧「1 包/连接事件」结论随之作废**（旧四档表整体是日志节拍，
其中「间隔请求是协商不是命令」的机理仍成立）。

两处固件配套修正（缺一个都测不准/测不稳）：

1. **订阅门控**：NimBLE 的 `ble_gatts_notify_custom()` **不检查 CCCD**。连接一建立
   就满速推流会把 GATT 服务发现挤到超时（bleak 实测 30s TimeoutError）。改为在
   `BLE_GAP_EVENT_SUBSCRIBE` 里跟踪 `attr_handle == stream_val_handle`，`cur_notify`
   为真才发；连接/断开时复位。
2. **失败退让 + 序号语义**：mbuf 满时 `notify_send()` 返回非 0，发送循环空转会
   饿死 IDLE0 触发 task watchdog；改为失败分支 `vTaskDelay(1ms)`。序号只在
   **成功入队**时才提交，接收端 seq 跳变才等于真实空口丢包（而非发送侧主动丢弃）。

同场 A/B（2026-11-01，同一固件、15.00ms 连接间隔、MTU247、244B/notify）：

| PHY | 实测 包/s | KB/s         | 每 15ms 事件包数 | seq 丢失 | 协商证据（ESP32 串口）                   |
| --- | --------- | ------------ | ---------------- | -------- | ---------------------------------------- |
| 1M  | 318–327  | 75.8–77.8   | ≈4.8            | 0        | `[PHY] 协商完成: status=0 tx=1M rx=1M` |
| 2M  | 566–579  | 135.0–137.9 | ≈8.6            | 0        | `[PHY] 协商完成: status=0 tx=2M rx=2M` |

**LE 2M PHY 裁决**：**2M 有效，吞吐 ×1.77**。两种 PHY 都受「连接事件内可用空口
时间」约束——估算 1M 4.8 包×≈2.47ms/包≈11.9ms、2M 8.6 包×≈1.43ms/包≈12.3ms，
均吃满 15ms 事件中的 ~12ms。即：**瓶颈不是「每事件 1 包」的调度限制，而是空口
容量/事件时长限制**；2M 按物理预期接近翻倍（1.77× 而非 2× 的差值来自每包固定
开销与调度间隙）。

蓝端开启 2M（每次重启都要重设，运行时配置不持久）：

```bash
# 必须给全量 bitmask：BR/EDR 全部 slot + LE1M + LE2M。
# 只给 LE2MTX LE2MRX（或 LE-only 全量）会报 status 0x0d Invalid Parameters
sudo btmgmt phy BR1M1SLOT BR1M3SLOT BR1M5SLOT EDR2M1SLOT EDR2M3SLOT EDR2M5SLOT \
                EDR3M1SLOT EDR3M3SLOT EDR3M5SLOT LE1MTX LE1MRX LE2MTX LE2MRX
sudo btmgmt phy | tail -1     # Selected phys 必须含 LE2MTX LE2MRX
```

ESP32 侧 `PHY_2M_EN=1` 在连接事件里调 `ble_gap_set_prefered_le_phy(2M,2M)`；
最终 PHY 是双方偏好的交集，结果由 `BLE_GAP_EVENT_PHY_UPDATE_COMPLETE` 报告。

**对 IMU 流的定档含义（修正版）**：1kHz×30B=30KB/s 在 1M 下只占 ~77KB/s 的 40%、
2M 下占 ~136KB/s 的 22%——**余量充足**；阶段 5 批量版 ~125 条/s 的节奏由固件
「满批且 ≥7ms」策略决定，不是链路极限（链路可到 ~320 条/s @1M、~570 条/s @2M）。
旧结论「1kHz 贴顶不可行」作废；250Hz 默认档仅作为保守起步值保留。

**✅ 指纹**：1M/2M 同场两行数据 + 串口 `tx=1M/2M` 协商行；"包间隔中位 ≈ 连接
间隔/每事件包数"规律亲眼确认。

### 阶段 5：IMU over BLE + 两路对照（收编 icm42688_stream）

```bash
# PC: BLE_LAB_STAGE 5 → 烧录 (批量版: 每条 notify 装 8 个 30B 样本)
#   串口期望: [IMU] WHO_AM_I=0x42 (42605 同族) ...
#             之后 [IMU-BLE] 样本 ~1000 Hz | notify ~125 条/s

# 香橙派: BLE 收 → UDP 转 PC (IMU 硬件接线不变, WiFi 那套不用)
sudo python3 tools/ble2udp_bridge.py --udp <PC_IP>:7778

# PC: 老朋友验收
./cube_view 7778          # 方块跟手 = 全链通!
```

**版本演进（2026-11-01 当天两版实测）**：

- v1 单包版（1 notify = 1 样本）：~98Hz 交付，1kHz 采样被环形缓冲 10:1 降采样
  （丢旧保新）。当时归因于「128 条/s 天花板」；**修正后**：其中相当部分是
  UART 日志 8ms/条限速（关日志后单包链路可达 ~320 条/s @1M）
- **v2 批量版（当前）**：每条 notify 装 8 个样本（8×30=240B ≤ 244B 载荷），
  ~125 条/s × 8 = **~1008 Hz 交付，零坏包零跳变**——与 WiFi 路线批 UDP
  报文（BATCH_N=16）同一思想：**链路瓶颈是"条数"就攒"批量"**。注意这里的
  ~125 条/s 是固件「满批且距上次 ≥7ms」的主动节奏（8 样本@1kHz≈8ms），
  **不是链路极限**——关日志后链路可承载 ~320 条/s（1M）/ ~570 条/s（2M），
  余量 2.5–4.5×

数据链对照（同一颗 IMU、同一个 30B IMU2 包、同一个 cube_view，2026-11-01 实测）：

|           | WiFi UDP 路线  | BLE 路线（批量版）            |
| --------- | -------------- | ----------------------------- |
| 传输      | ESP32→AP→PC  | ESP32→BLE→香橙派→UDP→PC   |
| 实测速率  | 961 pps        | **~1008 pps**           |
| 丢失/跳变 | 4%（有意接受） | **0**                   |
| 延迟      | ~ms 级         | 批填充 ~8ms + 连接间隔 + 转发 |
| 功耗      | WiFi 射频大    | BLE 低功耗架构                |
| 拓扑      | 依赖 AP        | 点对点，无需路由              |

**✅ 指纹**：cube_view 方块跟手；ble2udp_bridge 的 seq 跳变=0；对照表两列填完。
（2026-11-01 全部达成，含 cube_view 终验）

## 4. 验证清单（总表）

| #  | 项           | 成功标志                             | 阶段 |
| -- | ------------ | ------------------------------------ | ---- |
| 1  | hci0 + btmon | ADV_REPORT 可见                      | 0    |
| 2  | 被扫到       | scan 列表有 x32-ble-lab              | 1    |
| 3  | ADV 间隔实验 | 三档首现延迟单调                     | 1    |
| 4  | 反向扫描     | 串口见 🎯 行                         | 2    |
| 5  | echo         | 写读一致（ble_rx.py echo ✅）        | 3    |
| 6  | notify 订阅  | 10s≈10 条                           | 3    |
| 7  | btmon ATT 表 | 7 行对上                             | 3    |
| 8  | 吞吐对照     | 1M/2M 同场数据 + 协商指纹            | 4    |
| 9  | IMU over BLE | cube_view 跟手                       | 5    |
| 10 | seq 连续     | 跳变 0 或已记录                      | 5    |
| 11 | LE 2M PHY    | 串口 `tx=2M rx=2M`；吞吐 ≈1.7×1M | 4    |

## 5. 排错速查

| 症状                                                                                                           | 原因                                                                                                                                                      | 处置                                                                            |
| -------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------- |
| 香橙派扫不到                                                                                                   | ADV_MS 太长 / 阶段≥3 但 IMU 初始化失败不广播（阶段5）/ 距离                                                                                              | 缩短间隔；看 ESP32 串口卡在哪行                                                 |
| ESP32 扫不到香橙派                                                                                             | 香橙派没 `advertise on`；名字非主机名                                                                                                                   | bluetoothctl 里 `set-alias` 后再 advertise on                                 |
| connect 被拒                                                                                                   | 阶段1 固件广播不可连接？不——阶段1也是可连接广播；真凶常是 BlueZ 缓存了旧 GATT                                                                           | bluetoothctl `remove <MAC>` 重连                                              |
| notify 收不到                                                                                                  | 没写 CCC（notify on 没执行）/ MTU 未协商                                                                                                                  | 严格按阶段3命令序列                                                             |
| 吞吐卡在 ~122–128 包/s                                                                                        | **NimBLE INFO 日志**：每条 notify 两行日志经 115200 串口同步输出 ≈8ms/条（2026-11-01 实锤）                                                        | `CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING=y` 重烧后再测                             |
| `btmgmt phy` 设 2M 报 `Invalid Parameters (0x0d)`                                                          | 参数列表必须是**全量 bitmask**；LE-only 列表不被接受                                                                                                | 用 §阶段4 的 14 项全量命令                                                     |
| 连接后 bleak 服务发现 TimeoutError                                                                             | 固件连接即满速 notify（NimBLE `notify_custom` 不查 CCCD），挤死 ATT 事务                                                                                | 订阅门控：`BLE_GAP_EVENT_SUBSCRIBE` 后才发流                                  |
| 满速测试触发 `task_wdt`（IDLE0）                                                                             | mbuf 满时发送循环空转                                                                                                                                     | 失败分支 `vTaskDelay(1ms)`；序号仅成功入队才提交                              |
| 2M 会话后蓝牙栈呆死（`br-connection-canceled`，2026-11-01 一次）                                             | 旧固件 + 2M 会话后 controller/BlueZ 卡死，`systemctl restart bluetooth` 无效                                                                            | 冷启动恢复；新固件多轮 2M 复测未再出现，复发按此处置                            |
| 吞吐远低于预期                                                                                                 | 连接间隔太大 / MTU 停在 23 / 香橙派侧 Python 慢                                                                                                           | 确认 btmon 里 MTU=247；CONN_ITVL=6 试                                           |
| 连接频繁断开                                                                                                   | supervision timeout 太紧 / 信号弱                                                                                                                         | 站近点；代码里 timeout=4s 已留足                                                |
| bleak 报 dbus 权限                                                                                             | 非 root 跑脚本                                                                                                                                            | sudo                                                                            |
| 阶段5 WHO_AM_I 失败                                                                                            | IMU 接线/L 脚（继承 icm42688 全部坑）                                                                                                                     | 见《ESP32接入ICM42688方案.md》§5                                               |
| `scan on/off` 报 `InProgress`/`Failed`                                                                   | 残留 bluetoothctl 会话把 BlueZ 发现状态卡死（2026-11-01 实测）                                                                                            | `sudo systemctl restart bluetooth` 一招治愈                                   |
| 连接正常但特征找不到                                                                                           | **UUID 字节序/抄写错**：`BLE_UUID128_INIT` 的 val[] 是串显**逆序**（小端），且串显尾段是 `ddee0002` 不是 `ddeeff02`（当日实锤的笔误案） | 香橙派上 dump 真实 UUID 比对（`BleakClient.services` 遍历打印），再核脚本常量 |
| pip 装 bleak 报 externally-managed                                                                             | Debian 13 PEP 668                                                                                                                                         | venv 路线见 §2 环境节                                                          |
| 烧录报 port busy                                                                                               | PC 上还开着 idf.py monitor 占着 /dev/ttyUSB0                                                                                                              | 退 monitor（Ctrl+]）或 `kill` 掉再烧                                          |
| 烧录"成功"但设备消失，串口见 `invalid segment length 0xffffffff` / `Factory app partition is not bootable` | 连续快速烧录偶发闪存镜像损坏（2026-11-01 两次实锤）                                                                                                       | 原样重烧一次即好；**烧完必验 boot 串口**再跑测试                          |

## 6. 下一步路线

- 阶段 6（留白）：SMP 配对加密（Just Works）、广播调制深化（adv 数据改写）、
  NimBLE 主从一体 / 多连接
- VR 手柄线（报告 §7 的规划）：第二块 ESP32-S3 + ESP-NOW 的 2-4ms 路线
  与本 BLE 路线的实测对照——数据链三选一就有账可依
- 树莓派 IIO 线收尾：FIFO 突发读大手术（产品化 #1）

## 7. 参考

- 蓝牙核心规范（GAP/ATT/GATT/L2CAP 各卷）：bluetooth.com/specifications
- BlueZ：btmon/bluetoothctl 手册；NimBLE 主机文档（IDF 内
  `components/bt/host/nimble/nimble/nimble/host/include/` 头文件注释）
- IDF 例程（本工程 API 的出处，v6.0.3 实测为准）：
  `examples/bluetooth/nimble/{bleprph, blecent, throughput_app}/`
- 既有资产：《ESP32接入ICM42688方案.md》（阶段5 采样侧的全部出处）、
  《香橙派5Plus系统裁剪移植实验指南.md》§8（hci0 点亮实录）

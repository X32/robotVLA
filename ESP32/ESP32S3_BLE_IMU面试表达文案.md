# ESP32-S3 BLE IMU 项目面试表达文案

- 适用场景：嵌入式软件 / BLE 协议 / IoT / Linux 驱动岗位面试
- 配套材料：`LE2M_PHY实验报告_2026-11-01.md`（原始数据与原理）、
  `ESP32S3与香橙派BLE协议实验方案.md`（实验设计）
- 使用原则：**先结论、再数字、后原理**；每个技术点都能被追问三层

---

## 1. 三档开场（按面试时间选一档）

### 30 秒版（自我介绍里带过）

> 我做过一个 ESP32-S3 到香橙派的 BLE IMU 数据链路：IMU 1kHz 采样，通过 BLE
> GATT notify 批量传到香橙派，再转 UDP 给 PC 做可视化。端到端稳定在每秒 1000
> 个样本，连续跑 20 分钟零丢包。中间做过 LE 2M PHY 的 A/B 实验，吞吐从
> 77 KB/s 提到 136 KB/s，也定位过一个很隐蔽的吞吐瓶颈——其实是串口日志造成的。

### 1 分钟版（项目介绍）

> 这个项目的目标是把 1kHz 的 IMU 数据低功耗、无损地送到上位机。链路是
> ESP32-S3 → BLE → 香橙派 5 Plus → UDP → PC。
>
> 我在 ESP32 上用 NimBLE 做 GATT Server，自定义服务和 notify 特征，MTU 协商到
> 247；采样端用 I2C 轮询加变化检测，1kHz ODR，环形缓冲解耦采样和发送；发送端
> 把 8 个 30 字节的样本打成一个 notify，240 字节一包，正好不超过 244 字节的 ATT
> 载荷上限。香橙派上用 BlueZ/bleak 写了个 BLE→UDP 网关，PC 端可视化不用改。
>
> 结果端到端 1000 样本/s、零丢包。性能上做了两件事：一是发现并排除了 UART
> 日志造成的假天花板，1M PHY 从 122 包/s 提到 320 包/s；二是做了 LE 2M PHY
> 对照，吞吐到 136 KB/s，是 1M 的 1.77 倍。

### 3 分钟版（深挖项目时）

按这个顺序讲，面试官容易跟：

1. **背景与目标**：1kHz IMU，低功耗、点对点、零丢包；选 BLE 而不是 WiFi 的
   原因是功耗和拓扑，同时把 WiFi UDP 留作对照。
2. **架构**：采样（I2C + ODR 1kHz + 环形缓冲）→ 打包（8×30B）→ BLE GATT
   notify（MTU 247）→ 香橙派网关（bleak）→ UDP → cube_view。
3. **关键设计**：批量打包把 1kHz 样本流压成 ~125 notify/s；序号只在成功入队时
   提交，接收端 seq 跳变严格等于空口丢包；订阅门控保证服务发现不被灌流挤死。
4. **性能实验**：同场 A/B，1M vs 2M；1M 318–327 包/s（77 KB/s），2M 566–579
   包/s（136 KB/s），×1.77；瓶颈是连接事件内空口时长，不是“每事件 1 包”。
5. **问题定位**：最有意思的是“假天花板”——NimBLE INFO 日志每条 notify 两行，
   115200 串口同步输出约 8ms，把发送限速在 122 包/s；关日志后 2.5 倍提升。
6. **结果与边界**：20 分钟零丢包；延迟约 10–20ms；单连接、未做配对加密；
   2M 配置运行时生效、重启需重设。

---

## 2. 项目全景（白板可画的文字版）

```
ICM-42688/42605
   │ I2C 400kHz, ODR 1kHz, 14B 连读 + 变化检测
   ▼
ESP32-S3: imu_sample_task（核1） → 256 槽环形缓冲 → ble_imu_task（核0）
   │                                    │ 8×30B/notify, ≥7ms 间隔
   │                                    ▼
   │                              NimBLE GATT Server
   │                              MTU 247 / 244B 载荷 / notify
   ▼
BLE 链路（1M / 2M PHY, 15ms 连接间隔）
   ▼
香橙派 5 Plus (RK3588): BlueZ 5.82 + bleak → BLE→UDP 网关
   ▼
PC: cube_view（UDP 7778，零改动复用 WiFi 路线的解析）
```

一句话记住：**采样在核 1，发送在核 0，中间用环形缓冲解耦；链路层用批量换条数，
用序号记账保证零丢包。**

---

## 3. 关键技术点（每个都能展开讲）

### 3.1 BLE 协议栈与 GATT 服务设计

**一句话**：GAP 负责广播/连接，GATT 负责数据模型，ATT 负责读写/通知，L2CAP
负责分段，HCI 是主机与控制器的边界。

**展开**：

- 自定义 128-bit UUID 服务，两个特征：echo（READ|WRITE）用于交互验证，
  stream（NOTIFY）用于数据流。
- `ble_gatts_count_cfg` + `ble_gatts_add_svcs` 注册服务；`ble_gatts_notify_custom`
  发送通知。
- 香橙派侧用 `bluetoothctl`/`btmon` 看 HCI 层，用 `BleakClient.services` dump
  真实 UUID，避免大小端抄错。

**可追问**：128-bit UUID 的字节序？——`BLE_UUID128_INIT` 的 `val[]` 是**小端**，
和串显字符串是反的，抄错就会“特征找不到”。

### 3.2 MTU、DLE 与单包预算

**一句话**：MTU 247 是这条链路的“单包预算”，决定了 244 字节的 ATT 载荷上限。

**展开**：

- ATT 默认 MTU 23，只能装 20 字节；连接后做 MTU Exchange，双方取较小值。
- 247 − 3 字节 ATT 通知头 = 244 字节载荷。
- 244 + 4 字节 L2CAP 头 = 251 字节 LL payload，正好是 DLE（Data Length
  Extension）的上限，所以一条 notify 恰好一个 LL 包，不分片。
- 批量包 8×30B = 240B ≤ 244B，留 4 字节余量。

**可追问**：为什么不把 MTU 拉到 512？——BLE 的 LL payload 上限是 251（DLE），
更大的 ATT 载荷会被 L2CAP/LL 分片，吞吐反而下降；247 是“一个 LL 包装下”的
最大实用值。

### 3.3 notify 与 CCCD：NimBLE 不检查订阅的坑

**一句话**：notify 能不能发，协议上取决于对端有没有写 CCCD；但 NimBLE 的
`ble_gatts_notify_custom()` 自己不检查，必须应用层跟踪。

**展开**：

- 客户端订阅 = 写 Characteristics Configuration Descriptor（CCCD）。
- NimBLE 通过 `BLE_GAP_EVENT_SUBSCRIBE` 事件告诉应用 `attr_handle` 和
  `cur_notify`。
- 我的固件在连接建立后只允许 `stream_subscribed == true` 时发送；连接/断开时
  复位。
- 不这么做的后果：连接一建立就满速灌流，TX 队列长期占满，客户端的 GATT 服务
  发现（Read By Type）排不上，30 秒超时——我实测踩过。

**可追问**：notify 有重传吗？——BLE 链路层有 ARQ/重传，但 ATT 层 notify 没有
应用层确认；队列满时 NimBLE 返回 `ENOMEM`，应用必须自己计数和退让。

### 3.4 连接事件与吞吐模型（1M vs 2M 的核心）

**一句话**：BLE 的数据只在连接事件里交换，吞吐 = 每事件包数 × 事件频率，
每事件包数由“空口时间 ÷ 单包周期”决定。

**展开**：

- 连接间隔 15ms（12 × 1.25ms），实测事件内约 12ms 可用于数据。
- 244B 的 notify 单包周期：1M ≈ 2.47ms（含前导、接入地址、LL 头、CRC、
  T_IFS、ACK），2M ≈ 1.43ms。
- 所以 1M 每事件约 4.8 包、2M 约 8.6 包；对应 322 包/s 和 570 包/s。
- 结论：瓶颈是**空口容量/事件时长**，不是“每事件只能发 1 包”。

**可追问**：为什么 2M 不是正好 2 倍？——2M 只把数据段速率翻倍，前导/接入地址/
LL 头/CRC/IFS/ACK 这些固定开销不变，单包周期只从 2.47ms 降到 1.43ms（1.73×），
加上事件时长量化，实测 1.77×。

### 3.5 LE 2M PHY 协商与 BlueZ 的全量 bitmask

**一句话**：最终 PHY 是双方偏好的交集；ESP32 请求 2M，香橙派这边必须在
`btmgmt phy` 里选中 2M，否则协商回 1M。

**展开**：

- 控制器报告支持的 PHY；BlueZ 的 `Selected phys` 是本地偏好。
- ESP32 在连接事件里调 `ble_gap_set_prefered_le_phy(2M, 2M)`。
- 结果由 `BLE_GAP_EVENT_PHY_UPDATE_COMPLETE` 报告（status、tx_phy、rx_phy）。
- 香橙派上只给 `LE2MTX LE2MRX` 会报 `0x0d Invalid Parameters`；必须给全量
  bitmask（所有 BR/EDR slot + LE1M + LE2M）。
- 这个选择是运行时的，重启后恢复 1M。

**可追问**：怎么确认真的跑在 2M？——ESP32 串口打印
`[PHY] 协商完成: status=0 tx=2M rx=2M`，同时吞吐从 77 KB/s 跳到 136 KB/s。

### 3.6 批量打包与序号记账（零丢包的关键）

**一句话**：用“批量”把包数降下来，用“序号只在成功入队时提交”把丢包账算准。

**展开**：

- 1kHz 采样、8 样本/notify → ~125 notify/s，240B/包，数据率 30KB/s。
- 序号 `seq` 写在 30B 包头；接收端检查连续性。
- 关键修正：旧代码先 `seq++` 再发送，mbuf 满导致的主动丢弃也消耗序号，接收端
  把“发送侧丢弃”误算成“空口丢包”；改成成功入队才提交序号后，seq 跳变严格
  等于真实丢包。
- 实测 1M/2M 两组 A/B 均零跳变；阶段 5 连续 20 分钟零跳变。

**可追问**：环形缓冲满了怎么办？——策略是“丢旧保新”：积压超过 2 批就跳到
最新 16 个样本，保证延迟不膨胀；代价是可能丢样本，但 seq 会让接收端看见。

### 3.7 1kHz 采样架构：I2C + 环形缓冲 + FreeRTOS

**一句话**：采样和发送解耦，采样任务钉核 1、发送任务钉核 0，中间用 256 槽
环形缓冲。

**展开**：

- ICM-42688/42605：WHO_AM_I 0x47/0x42；I2C 400kHz；配置 ACCEL/GYRO ODR 1kHz。
- 采样方式：14 字节连读（temp + accel + gyro），`memcmp` 变化检测，只有新数据
  才产包——避免重复样本。
- 30B 包：magic `"IMU2"`、seq、`t_us`、7 个 int16（ax/ay/az/temp/gx/gy/gz）。
- FreeRTOS tick 必须设 1000Hz：默认 100Hz 时 `pdMS_TO_TICKS(2)=0`，
  `vTaskDelay` 退化成只让出，任务自旋饿死 IDLE0，触发 task watchdog——实测踩过。

**可追问**：为什么不中断采样？——这颗芯片 INT1 在当前接线下不可用，所以用
轮询+变化检测；轮询频率高于 ODR，保证不丢新样本。

### 3.8 性能定位方法论：四本账与日志伪影

**一句话**：BLE 性能问题必须同时看四本账——发送侧成功数、接收侧包数、seq 跳变、
串口日志量；少一本就可能把主机侧伪影当成协议上限。

**展开**：

- 假天花板案例：吞吐卡在 122 包/s，但发送侧和接收侧数字一致，说明没有空口丢包；
  串口时间戳显示 notify 周期恒为 8ms，两行 NimBLE INFO 日志在 115200 下正好
  8ms——根因是同步日志阻塞，不是 BLE。
- 处理：`CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING=y`，关闭 per-notify 日志；1M 立刻
  从 122 提到 320 包/s。
- 另一个坑：mbuf 满时发送循环空转，8 万次/s 的无用尝试触发看门狗；改成失败
  `vTaskDelay(1ms)`。

**可追问**：怎么证明不是 HCI/UART 传输瓶颈？——2M 下有效数据 136KB/s，HCI/UART
和 Python 接收端都远未饱和；日志关闭后同一硬件吞吐翻倍，变量只有日志。

### 3.9 BLE→UDP 网关与端到端验证

**一句话**：香橙派做协议转换，PC 可视化零改动复用，这样能快速验证端到端质量。

**展开**：

- bleak 连接、订阅 stream 特征；每条 notify 原样装进一个 UDP 数据报发给 PC。
- 网关逐帧校验 `len % 30 == 0` 和 magic，统计样本率、坏包、seq 跳变。
- PC 的 cube_view 本来就支持 N×30 的多包报文（WiFi 路线 16×30），所以 BLE 的
  8×30 直接兼容。
- 结果：桥接端 ~1000 样本/s，坏包 0，seq 跳变 0；cube_view 方块跟手。

**可追问**：为什么不让 PC 直接连 BLE？——PC 没有 BLE 适配器/驱动链，香橙派已经
点好蓝牙，同时它也是现成的网关；另外把 BLE 协议栈留在 Linux 侧便于用 btmon
观察 HCI。

### 3.10 香橙派 RTL8852BE 蓝牙点亮（加分项）

**一句话**：通过设备树 overlay 把板载 RTL8852BE 的 UART 蓝牙点亮成 hci0。

**展开**：

- 蓝牙挂在 `&uart6`（不是 uart9——DTB label 容易误判），serdev 子节点用
  `hci_h5` 驱动 + `btrtl` 加载 `rtl8852bu_fw.bin`。
- 三个坑：
  1. vendor 的 `wireless-bluetooth` 节点先占了 BT_REG_ON（GPIO0_21），h5 probe
     报 `-EBUSY`；overlay 里把该节点 disable。
  2. hci_h5 的 match 表没有 rtl8852bs，借用 `realtek,rtl8822cs-bt`，btrtl 按
     chip ID 识别并加载正确固件。
  3. 需要 `enable-gpios` / `device-wake-gpios` / `host-wake-gpios` 三个 GPIO。
- 结果：hci0 UP RUNNING，BlueZ/btmon/bleak 全链路可用。

**可追问**：为什么用 overlay 不改 DTB？——保留原厂 DTB，方便回滚；overlay 通过
`armbianEnv.txt` 的 `user_overlays` 加载，出问题删掉即可。

---

## 4. 关键数字备忘（面试直接引用）

| 项 | 数值 |
|---|---|
| 采样率 / 端到端样本率 | 1kHz / ~1000 样本/s（997–1003） |
| notify 率（阶段 5） | ~125 条/s（8 样本/条） |
| 单包载荷 / MTU | 240B（8×30B）/ 247 |
| 连接间隔 | 15.00ms |
| 1M PHY 吞吐 | 318–327 包/s，75.8–77.8 KB/s |
| 2M PHY 吞吐 | 566–579 包/s，135.0–137.9 KB/s |
| 2M/1M 比值 | ×1.77 |
| 每连接事件包数 | 1M ≈4.8，2M ≈8.6 |
| 单包空口周期（244B） | 1M ≈2.47ms，2M ≈1.43ms |
| 旧“假天花板” | 122–128 包/s ≈30.5 KB/s（UART 日志 8ms/条） |
| 零丢包时长 | 连续 ~20 分钟（1185s）无 seq 跳变 |
| 延迟估算 | 典型 10–20ms，最坏 30–40ms |
| WiFi UDP 对照 | 961pps，4% 丢包 |

---

## 5. 高频追问 Q&A（建议背熟前 8 条）

**Q1：为什么选 BLE，不直接用 WiFi？**
> 目标是低功耗、点对点、无需路由。WiFi UDP 能做到 961pps，但有 4% 丢包、
> 功耗高、依赖 AP；BLE 架构更省电，而且这个项目本身要验证 BLE 协议能力。
> 两条路线我都跑过，属于有意对照，不是二选一。

**Q2：1kHz 数据怎么保证不丢？**
> 三层：采样端环形缓冲解耦；发送端只在成功入队时提交序号，mbuf 满就退让重试；
> 接收端按 seq 检查连续性。最终 20 分钟零跳变。

**Q3：notify 丢了怎么办？BLE 有重传吗？**
> 链路层有 ARQ，但 ATT notify 没有应用层确认；主机队列满时 NimBLE 返回
> `ENOMEM`。我的处理是统计失败、1ms 退让、序号只在成功时提交，这样既不静默
> 丢数据，也不会空转。

**Q4：为什么每包装 8 个样本，不装 16 个？**
> 8×30=240B，刚好不超过 244B；16 个会分片或需要更大 MTU。8 个在 1kHz 下形成
> ~8ms 的凑批延迟，是吞吐和延迟的折中。装更多会让单包延迟变大。

**Q5：连接间隔为什么是 15ms？**
> 固件请求 12 个 1.25ms 单位，实测协商为 15ms。这个间隔下每事件能装 4.8 包
> （1M）/ 8.6 包（2M），足够承载 125 notify/s，同时延迟可控。间隔再小，每事件
> 包数上限会下降；再大，延迟会变差。

**Q6：2M PHY 为什么只提升 1.77 倍？**
> 2M 只让数据段速率翻倍，前导、接入地址、LL 头、CRC、IFS、ACK 这些固定开销
> 不变；单包周期从 2.47ms 降到 1.43ms，理论 1.73 倍，加上事件时长量化，实测
> 1.77 倍。

**Q7：怎么发现“日志限速”这个问题的？**
> 三个证据：接收端稳定 122 包/s；串口时间戳显示 notify 周期恒为 8ms；两行
> NimBLE INFO 日志在 115200 下正好约 8ms。关掉 INFO 日志后同一固件立刻到
> 320 包/s，变量只有日志，结论就闭环了。

**Q8：这个项目最难的点是什么？**
> 不是写 GATT，而是“相信哪本账”。BLE 链路上同时有发送队列、空口、主机调度，
> 很容易把主机侧问题误判成协议上限。后来我固定看四本账：发送成功数、接收包数、
> seq 跳变、日志量，才把假天花板和真瓶颈分开。

**Q9：为什么用 FreeRTOS 双任务？**
> 采样是硬时序（1kHz），发送受 BLE 调度影响；两个任务钉在不同核上，中间用
> 环形缓冲解耦，采样不会被 BLE 的抖动拖慢。tick 设 1kHz 是为了让毫秒级延迟
> 有实际效果。

**Q10：MTU 247 是怎么来的？**
> ATT 默认 23；连接后做 MTU Exchange，双方取较小值。247 减去 3 字节通知头是
> 244 字节载荷；加上 L2CAP 4 字节正好 251，是 DLE 的上限，这样一条 notify
> 不会被分片。

**Q11：如果要做 1kHz 的“实时体感”，你怎么改？**
> 现在数据是 1kHz，但成批到达，延迟 10–20ms。可以缩短连接间隔到 7.5ms、减小
> 批大小并同步调小最小发送间隔、或者用时间戳做批量补偿；再激进就是 WiFi UDP。
> 这些我评估过但没实施，因为当前可视化场景对 20ms 不敏感。

**Q12：香橙派蓝牙是怎么点亮的？**
> 设备树 overlay：`&uart6` 下加 serdev 蓝牙节点，`hci_h5` + `btrtl`；同时
> disable vendor 的 `wireless-bluetooth` 节点解决 GPIO 占用，compatible 借用
> rtl8822cs 让 btrtl 按 chip ID 加载 8852 的固件。三个坑分别对应 DTB label、
> GPIO 所有权、驱动 match 表。

**Q13：这个方案的边界/不足？**
> 单连接、未做配对加密、2M 是运行时配置重启丢失、延迟 10–20ms、只做了 20 分钟
> 稳定性观察；更高可靠性需要补配对、长稳测试和多连接调度。

**Q14：怎么验证端到端确实没丢？**
> 两端对账：ESP32 串口每秒打印成功发送数，香橙派网关逐帧解析并统计样本率、
> 坏包、seq 跳变；两本账一致且 seq 连续，就说明端到端没丢。cube_view 方块
> 跟手是最终的体感验收。

---

## 6. 一个完整的问题定位故事（STAR，面试官最爱听）

**S（情境）**：1kHz IMU 数据走 BLE，理论上链路能到 100+ KB/s，但实测无论怎么
调连接间隔，吞吐都卡在 122–128 包/s、30.5 KB/s。

**T（任务）**：判断这是 BLE 的真实上限，还是主机侧/配置问题。

**A（行动）**：

1. 先对账：发送侧成功数和接收侧包数都是 ~122/s，说明不是空口丢包。
2. 看时间戳：串口里每条 notify 的周期恒为 8ms。
3. 算字节：两行 NimBLE INFO 日志约 90–100 字节，115200 波特率、10bit/字节，
   正好 ≈8ms。
4. 做对照：只改 `CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING=y`，重烧后 1M PHY 立刻到
   318–327 包/s（2.5×）。

**R（结果）**：确认“天花板”是同步串口日志伪影；随后把 LE 2M PHY 的 A/B 做实，
吞吐到 136 KB/s（×1.77），并顺带修掉 CCCD 订阅门控、mbuf 空转看门狗、seq
记账三个问题。

**收获一句话**：性能问题先分清“谁的账”，再谈优化；控制台 I/O 也是被测系统的一部分。

---

## 7. 表达技巧与边界（避免被问穿）

- **先给结果再给过程**：先说 1000 样本/s、零丢包、2M ×1.77，再解释怎么做到。
- **数字要能自洽**：125 notify/s × 8 = 1000 样本/s；240B × 125 = 30KB/s；
  570 包/s × 244B ≈ 136KB/s。被追问时现场能算。
- **不要把“1kHz 采样”说成“1kHz 连续到达”**：数据是 1kHz，但 8 个一批到达，
  延迟 10–20ms。
- **不要再说“BLE 每事件只能发 1 包”**：实测 1M 4.8 包/事件、2M 8.6 包/事件。
- **不要夸大 2M**：说 ×1.77，不说翻倍。
- **主动交代边界**：单连接、未加密、2M 不持久、20 分钟观察；这比被问出来
  更加分。
- **准备一支笔**：这个项目最适合画“采样→环形缓冲→批量→连接事件→网关”的
  链路图，边画边讲比背稿自然。

---

## 8. 一页速查卡（面试前 5 分钟看）

```
一句话：1kHz IMU → BLE 批量 notify → 香橙派网关 → UDP → PC
        ~1000 样本/s，20 分钟零丢包

三个设计：
  批量 8×30B/notify（240B ≤ 244B），~125 条/s
  序号只在成功入队时提交（seq 跳变=真丢包）
  订阅门控（CCCD 后才发流）

三个坑：
  NimBLE INFO 日志 @115200 = 8ms/条 → 假天花板 122 包/s
  notify_custom 不查 CCCD → 灌流挤死服务发现
  mbuf 满空转 → IDLE0 饿死触发看门狗

两个数字：
  1M: 318–327 包/s = 77 KB/s（4.8 包/事件）
  2M: 566–579 包/s = 136 KB/s（8.6 包/事件），×1.77

一个方法论：
  四本账 = 发送成功数 + 接收包数 + seq 跳变 + 日志量
```

---

## 附录 A：缩写与名词表

> 按类别整理。标注“（补充）”的为文档中未直接出现、但面试可能追问的相关概念。

### A.1 蓝牙协议与概念

| 缩写/名词 | 全称 | 解释 |
|---|---|---|
| **BLE** | Bluetooth Low Energy | 低功耗蓝牙。ESP32-S3 只支持 BLE，无经典蓝牙 |
| **LE** | Low Energy | BLE 的正式前缀，如 LE 1M/2M PHY |
| **GAP** | Generic Access Profile | 管广播、扫描、连接、角色（谁能连谁） |
| **GATT** | Generic Attribute Profile | 管数据模型：服务、特征、描述符 |
| **ATT** | Attribute Protocol | 属性的读/写/通知操作协议，按 handle 寻址 |
| **L2CAP** | Logical Link Control and Adaptation Protocol | 逻辑链路控制与适配，负责复用和分段 |
| **HCI** | Host Controller Interface | 主机（Linux/ESP32 协议栈）与控制器（射频芯片）之间的接口 |
| **LL** | Link Layer | 链路层：广播、连接事件、加密、ARQ 重传 |
| **PHY** | Physical Layer | 物理层。LE 1M/2M 指 1/2 Msym/s 的调制速率（GFSK，1 bit/符号 → 1/2 Mbps） |
| **1M PHY / 2M PHY** | — | BLE 5 的两种速率；2M 是本文档 A/B 实验的自变量 |
| **BR/EDR** | Basic Rate / Enhanced Data Rate | 经典蓝牙。`btmgmt` 的全量 bitmask 里会列出这些 slot，虽然本项目只用 LE |
| **PDU** | Protocol Data Unit | 协议数据单元；LL PDU 就是链路层的一个包 |
| **MTU** | Maximum Transmission Unit | 这里指 ATT MTU，默认 23，本项目中协商到 **247** |
| **DLE** | Data Length Extension | BLE 4.2 特性，把 LL payload 上限从 27 扩到 **251 字节** |
| **CCCD** | Client Characteristic Configuration Descriptor | 客户端特征配置描述符（UUID 0x2902）；写 1 开 notify、写 2 开 indicate |
| **UUID** | Universally Unique Identifier | 服务/特征的唯一标识；本项目用自定义 128-bit UUID |
| **notify** | Notification | 服务器主动推送，无应用层确认（本项目的数据通道） |
| **indication** | Indication | 需要客户端确认的推送（补充概念，本项目未用） |
| **service / characteristic / descriptor** | — | 服务是特征的集合；特征是数据+属性；描述符描述特征（CCCD 就是描述符） |
| **handle** | — | ATT 属性的 16 位句柄，读写/通知都按它寻址 |
| **connection event** | — | 主从双方按连接间隔周期性醒来交换数据的时间窗；**BLE 的数据只能在这里发** |
| **connection interval** | — | 两次连接事件起点的间隔，单位 1.25ms；本项目 **15ms** |
| **T_IFS** | Inter Frame Space | 帧间间隔，固定 **150µs**；算空口时间要用 |
| **ARQ** | Automatic Repeat Request | 链路层自动重传机制（补充概念） |
| **ACK** | Acknowledgement | 确认包；本项目算空口周期时按空包 ~80µs 计 |
| **CRC** | Cyclic Redundancy Check | 循环冗余校验，LL 包尾 3 字节 |
| **preamble / access address** | — | 前导码（1M 1B、2M 2B）与接入地址（4B），每个包固定开销 |
| **central / peripheral** | — | 主机/从机角色（补充概念）；本项目 ESP32 是 peripheral，香橙派是 central |
| **pairing / bonding / encryption** | — | 配对/绑定/加密；文档边界里说的“未做配对加密”指这些 |

### A.2 链路性能与包结构

| 名词 | 解释 |
|---|---|
| **ATT 载荷** | notify 里真正装数据的部分；MTU 247 − 3 字节通知头 = **244B** |
| **L2CAP 头** | 4 字节（长度 2 + CID 2）；244 + 4 = 251B，正好是 DLE 上限 |
| **LL payload** | 链路层载荷；本项目 251B，所以一条 notify = 一个 LL 包，不分片 |
| **单包空口周期** | 一个 244B 包从发到收完（含前导/AA/头/CRC/IFS/ACK）的时间：1M ≈2.47ms，2M ≈1.43ms |
| **每事件包数** | 一个连接事件能塞下的包数：1M ≈4.8，2M ≈8.6 |
| **空口 / 空口时长** | 无线链路（over-the-air）；“连接事件内空口时长”指一个事件里真正用于发数据的时间（实测约 12ms/15ms） |
| **吞吐 / KB/s** | 每秒成功送达的载荷字节数；1M 77 KB/s、2M 136 KB/s |
| **pps** | packets per second，包/秒（报告里用；面试文档用“包/s”） |
| **凑批** | 攒够 N 个样本再发（本项目 N=8） |
| **批量打包** | 8 个 30B 样本装进一条 240B notify |
| **订阅门控** | 只有对端写了 CCCD、`stream_subscribed=true` 才发流 |
| **seq 跳变** | 接收端序号不连续；修正记账后它才等于真实空口丢包 |
| **零丢包** | 本项目中指 seq 无跳变、样本连续 |

### A.3 IMU 与固件侧

| 缩写/名词 | 全称/含义 | 解释 |
|---|---|---|
| **IMU** | Inertial Measurement Unit | 惯性测量单元：加速度计+陀螺仪（本项目还读温度） |
| **ICM-42688 / 42605** | — | TDK InvenSense 六轴 IMU 型号；`WHO_AM_I` 分别为 0x47 / 0x42 |
| **WHO_AM_I** | — | 芯片身份寄存器，读它确认传感器型号 |
| **ODR** | Output Data Rate | 传感器输出数据率；本项目配置 **1kHz** |
| **I2C** | Inter-Integrated Circuit | 两线串行总线（SDA/SCL）；本项目 400kHz |
| **14B 连读** | — | 一次读温度 2B + 加速度 6B + 陀螺仪 6B |
| **变化检测** | — | `memcmp` 比较 14B，数据没变就不产样本，避免重复包 |
| **环形缓冲** | Ring Buffer | 生产者/消费者之间的固定大小循环队列（本项目 256 槽） |
| **丢旧保新** | — | 缓冲积压超限时丢最旧、保留最新，控制延迟 |
| **30B 包** | — | magic(4)+seq(4)+t_us(8)+7×int16(14)=30 字节 |
| **magic** | — | 包头固定魔数 `"IMU2"`（0x32554D49），用于识别/校验 |
| **seq** | Sequence Number | 样本序号，接收端靠它算丢包 |
| **t_us** | — | 微秒级时间戳（`esp_timer_get_time()`） |
| **int16** | — | 16 位有符号整数，IMU 的 7 个通道各占 2 字节 |
| **FreeRTOS** | — | ESP32 上运行的实时操作系统 |
| **tick** | — | 系统节拍；`CONFIG_FREERTOS_HZ=1000` 时 1 tick = 1ms |
| **pdMS_TO_TICKS** | — | FreeRTOS 宏，把毫秒换算成 tick；100Hz 时 2ms 会算成 0 tick（踩过的坑） |
| **task watchdog** | — | 任务看门狗；任务/IDLE 长时间不喂狗会打印 backtrace |
| **IDLE0** | — | CPU0 的空闲任务；发送循环空转会把它饿死 |
| **核 0 / 核 1** | — | ESP32-S3 双核；采样任务钉核 1、发送任务钉核 0 |
| **NimBLE** | Apache NimBLE | ESP-IDF 内置的开源 BLE 主机协议栈 |
| **ESP-IDF** | Espressif IoT Development Framework | 乐鑫 ESP32 官方 SDK（本项目 v6.0.3） |
| **ESP32-S3** | — | 乐鑫 MCU，BLE 5.0，无经典蓝牙 |
| **mbuf** | Memory Buffer | NimBLE 的包缓冲单元（os_mbuf 链）；队列满时分配失败 |
| **ENOMEM** | Error No Memory | 内存/缓冲不足；`notify_send()` 满队列时返回它 |
| **TX / RX** | Transmit / Receive | 发送/接收 |

### A.4 Linux / BlueZ / 香橙派侧

| 缩写/名词 | 全称/含义 | 解释 |
|---|---|---|
| **RK3588** | — | 瑞芯微 8 核 SoC，香橙派 5 Plus 的主控 |
| **BlueZ** | — | Linux 官方蓝牙协议栈（用户态） |
| **hci0** | — | Linux 里的第 0 个 HCI 设备（本项目的板载蓝牙） |
| **btmon** | — | BlueZ 的 HCI 抓包/监控工具 |
| **bluetoothctl** | — | BlueZ 交互式命令行（扫描/连接/GATT 操作） |
| **btmgmt** | — | BlueZ 管理接口命令行；本项目用它设置 PHY |
| **bleak** | — | Python 的跨平台 BLE 库（跑在香橙派上） |
| **BLE→UDP 网关** | — | 把 BLE notify 转成 UDP 数据报的桥接程序（`ble2udp_bridge.py`） |
| **UDP** | User Datagram Protocol | 无连接数据报协议；cube_view 监听 7778 |
| **WiFi** | — | 无线局域网；本项目作为对照路线（961pps、4% 丢包） |
| **cube_view** | — | PC 端 3D 可视化程序，接收 N×30B 报文 |
| **RTL8852BE** | — | Realtek Wi-Fi 6 + BT 5.2 组合芯片（PCIe WiFi + UART 蓝牙） |
| **DTB** | Device Tree Blob | 设备树二进制，描述板级硬件 |
| **设备树 overlay** | — | 不改原 DTB，追加/覆盖节点的补丁（本项目用它加蓝牙节点） |
| **serdev** | Serial Device Bus | Linux 串行设备总线，把 UART 上的设备挂到驱动 |
| **hci_h5** | HCI 3-wire (H5) | 三线 HCI 传输驱动，RTL8852BE 的蓝牙走它 |
| **btrtl** | — | Realtek 蓝牙驱动，负责识别芯片并加载固件 |
| **firmware** | — | 固件（本项目加载 `rtl8852bu_fw.bin`） |
| **GPIO** | General-Purpose Input/Output | 通用 IO 引脚（如 BT_REG_ON = GPIO0_21） |
| **EBUSY** | Error Busy | 设备忙（-16）；本项目指 GPIO 已被 `wireless-bluetooth` 节点占用 |
| **compatible** | — | 设备树里的驱动匹配字符串（本项目借用 `realtek,rtl8822cs-bt`） |
| **chip ID** | — | 芯片标识；btrtl 按它选择正确固件 |
| **0x0d Invalid Parameters** | — | BlueZ mgmt 状态码，表示参数非法（只给 LE 项设 2M 时出现） |

### A.5 配置宏、日志与错误

| 名词 | 解释 |
|---|---|
| **INFO / WARNING** | 日志级别；NimBLE INFO 会对每条 notify 打两行，是“假天花板”的元凶 |
| **CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING** | ESP-IDF 配置宏，把 NimBLE 日志降到 WARNING，测速前必设 |
| **CONFIG_FREERTOS_HZ** | FreeRTOS tick 频率；本项目设 1000 |
| **115200** | 串口波特率，每秒 115200 位；8N1 下约 11.5KB/s |
| **同步输出** | 阻塞式写串口；日志没写完，任务就继续不了 |
| **0x47 / 0x42** | IMU `WHO_AM_I` 的十六进制返回值（42688 / 42605） |
| **0x2902** | CCCD 的标准 16-bit UUID |
| **0x32554D49** | "IMU2" 的十六进制魔数 |

### A.6 实验方法与面试名词

| 名词 | 解释 |
|---|---|
| **A/B 实验** | 控制变量对照：同一固件、同一条件，只切换 PHY |
| **假天花板** | 由测量/主机侧因素造成的虚假上限（本项目是 UART 日志限速） |
| **四本账** | 发送成功数、接收包数、seq 跳变、日志量——BLE 性能定位方法论 |
| **STAR** | Situation / Task / Action / Result，面试答题框架 |
| **kHz / ms / µs** | 千赫兹（1000 次/秒）/ 毫秒 / 微秒 |
| **×1.77** | 2M 与 1M 的实测吞吐比值（不是理论 2×） |

### A.7 最容易混淆的 6 组概念

1. **MTU vs LL payload vs DLE**：MTU 是 ATT 层上限（247）；LL payload 是链路层上限（251，由 DLE 扩展）；两者靠 4B L2CAP 头衔接。
2. **notify vs indication**：notify 不需要客户端确认（本项目用）；indication 需要确认，速率更低。
3. **connection interval vs connection event**：interval 是事件之间的周期（15ms）；event 是每次醒来交换数据的时间窗（约 12ms 可用）。
4. **包/s vs 样本/s vs notify/s**：1M 322 包/s（每包 244B）；阶段 5 的 125 notify/s（每条 8 样本）；端到端 1000 样本/s。
5. **1M/2M PHY vs WiFi**：PHY 是 BLE 的物理层速率（1/2 Mbps）；WiFi 是另一套协议栈（本项目仅作对照）。
6. **HCI vs HCI UART/H5**：HCI 是主机与控制器之间的逻辑接口；hci_h5 是它在 UART 上的三线传输实现。

---

## 附录 B：关键配置说明——CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING

> 面试延伸点：为什么改一个日志级别，BLE 吞吐能翻 2.5 倍？

### B.1 它是什么

ESP-IDF 中 **NimBLE 主机协议栈的日志级别**选项。选中 `WARNING` 表示只输出
Warning 及以上级别，NimBLE 内部的 INFO/DEBUG 日志全部关闭（编译期裁剪）。

### B.2 级别与数值映射（注意数值是反的）

| Kconfig 选项 | `CONFIG_BT_NIMBLE_LOG_LEVEL` 数值 | 效果 |
|---|---|---|
| `..._DEBUG` | 0 | Debug/Info/Warn/Error 全开（最啰嗦） |
| `..._INFO`（默认） | 1 | 保留 Info 及以上 |
| **`..._WARNING`** | **2** | **只保留 Warn/Error/Critical** |
| `..._ERROR` | 3 | 只保留 Error/Critical |
| `..._NONE` | 4 | 全关 |

实现方式：NimBLE 用 `MYNEWT_VAL(BLE_HS_LOG_LVL)` 在**编译期**做宏裁剪，
级别不够的日志直接变成 `IGNORE(...)`，不是运行时过滤——所以关掉后也没有
日志格式化的 CPU 开销。

### B.3 在本项目中的作用（实测）

NimBLE 默认 INFO，每次 GATT 通知会打两行 INFO：

```
I (2521358) NimBLE: GATT procedure initiated: notify;
I (2521361) NimBLE: att_handle=18
```

ESP-IDF 默认日志是同步即时输出，115200 串口下这两行约 90–100 字节 ≈ **8ms**。
发送任务被日志阻塞，吞吐被压在 ~125 包/s——这就是“假天花板”。

设为 `WARNING` 后：

- 两行 INFO 被编译掉，不再阻塞发送；
- 同一固件 1M PHY 从 **122 包/s 提升到 ~320 包/s（2.5×）**；
- 2M PHY 的 A/B 实验才测出 **566–579 包/s、135–138 KB/s** 的真实能力。

### B.4 与 CONFIG_LOG_DEFAULT_LEVEL 的区别

- `CONFIG_BT_NIMBLE_LOG_LEVEL_*`：只管 NimBLE 协议栈内部日志；
- `CONFIG_LOG_DEFAULT_LEVEL_*`：管整个 ESP_LOG 框架的默认级别；
- 两者取更严格的那个（Kconfig 帮助明确写了 NimBLE verbosity 不能超过
  Default log verbosity）。本项目 default 是 INFO，所以 WARNING 生效。

应用自己的 `printf` 统计（`[TP]`、`[IMU-BLE]`）不走 NimBLE 日志，不受影响。

### B.5 代价与切换

- **代价**：看不到 NimBLE 的 INFO 级过程日志（连接、ATT 事务细节）；WARN/ERROR
  仍然保留，真正的报错还在。
- **调试协议时**可临时改回 INFO（配合 `btmon` 看 HCI）；**测吞吐时必须 WARNING**。
- 修改位置：
  - 持久化：`sdkconfig.defaults` 中
    `CONFIG_BT_NIMBLE_LOG_LEVEL_WARNING=y`，重新生成 sdkconfig；
  - 交互式：`idf.py menuconfig` → Component config → Bluetooth → NimBLE
    Options → NimBLE Host log verbosity。

### B.6 一句话面试说法

> 这不是简单“关日志”，而是关掉协议栈内部的高频 INFO 日志。它们经 115200 串口
> 同步输出，每条 notify 阻塞约 8ms，把 BLE 吞吐伪装成 122 包/s 的上限；关掉后
> 实测 2.5 倍提升，说明原来的瓶颈是测量伪影，不是协议能力。

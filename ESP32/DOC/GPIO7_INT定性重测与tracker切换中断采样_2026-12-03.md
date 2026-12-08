# GPIO7 INT 定性重测 + tracker 切换中断采样（2026-12-03）

> 背景：imu_ws_tracker 想把 1.3kHz I2C 轮询采样换成 ICM-42605 DRDY 硬中断；旧板有"GPIO7 不好用"的印象，先定性再动主线。

## 一、重测结论（gpio7_int_test v2，串口日志在案）

| 项 | 结果 |
|---|---|
| 硬件线 | ✅ 内部上拉 + POSEDGE 下 **996 中断/s**（精确 1kHz DRDY），30s 零异常 |
| 信号形态 | 平时高电平（占空比 ~90%）、1kHz 窄拉低脉冲；浮空/下拉时读数恒零 |
| IDF 6.0.3 `esp_hal_gpio` | ✅ 无罪。v1 的死因是自家固件：① 边沿已在流时先开中断后挂 handler（野指针 crash）；② ISR 里干重活/每相位装卸服务（静默挂死）。**官方队列模式（ISR 只 xQueueSendFromISR）完全健康** |

**"旧板 GPIO7 不好用"真相**：INT 线浮空/下拉时恒零——没配上拉就读，看起来像引脚坏。线一直是好的。

## 二、tracker 升级（main.c）

- 采样链：GPIO7 POSEDGE → IRAM ISR（只发队列）→ sample_task 收队列读 14B 突发 → Mahony。
- memcmp 变化检测降级为 sanity（重复帧计数）；500ms 无中断打警告。
- dt 取相邻**新帧**间隔（跟随真实数据节奏），比轮询时代的估算更准。

## 三、回归数据（ws_debug_server 对接）

| 指标 | 轮询版 (12-03 早) | **INT 版** |
|---|---|---|
| 采样触发 | 轮询 ~1.3kHz（忙等烧 CPU） | **INT 996Hz（阻塞等队列，CPU 让出）** |
| I2C 失败 | 0 | 0-3 / 2s（同量级，无害） |
| 姿态发送 | 62Hz / 丢 0-1 | **62Hz / 丢 0** |
| 归一化异常 / recenter | 0 / ✅ | **0 / ✅** |
| WS 重连 | 0 | 0 |

## 四、遗留观察（无害，记录在案）

- **重复帧 ~345/2s（≈17%）**：INT 到但 14B 数据与上帧逐位相同——静止时陀螺/加计噪声低于 1 LSB 量化的正常表现，跳过不影响姿态（dt 只在真新帧间累计）。若动起来后重复帧仍高才需复查。
- `vTaskDelay(1)` 陷阱：默认 tick 100Hz 下实际延时 10ms，"微秒级轮询"别用它。
- INT_SOURCE0 断电前有残留（ICM 不断电配置保持），固件已改为每次上电显式重写 INT_CONFIG/INT_SOURCE0。

## 五、复现

```bash
# 定性测试: ESP32/gpio7_int_test (显式 cd!)
cd /mnt/nvme01/workplace/kernal_linux/ESP32/gpio7_int_test && source /home/x32/Desktop/software/esp32/esp-idf-v6.0.3/export.sh && idf.py -p /dev/ttyACM0 build flash
# tracker 回归: 同法烧 imu_ws_tracker; PC 端 python3 tools/ws_debug_server.py, UDP 8766 发 'r' 测 recenter
```

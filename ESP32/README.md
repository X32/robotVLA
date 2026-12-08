# ESP32 工作区 README

## `idf.py -p /dev/ttyUSB0 flash monitor` 命令详解

ESP-IDF 开发的**日常主力三连**——一次跑完"编译 → 烧录 → 看输出"：

```bash
cd /mnt/nvme01/workplace/kernal_linux/ESP32/ble_lab   # 进入项目根目录
idf.py -p /dev/ttyUSB0 flash monitor
```

| 片段 | 作用 |
|---|---|
| `cd .../ble_lab` | `idf.py` 必须在**项目根目录**（有 `CMakeLists.txt` 的那层）执行，它靠相对路径找 `main/`、`build/` |
| `idf.py` | ESP-IDF 的总指挥工具（编译/烧录/串口监视/擦除全归它管） |
| `-p /dev/ttyUSB0` | 指定串口设备（板载 CH340 显示为 ttyUSB0；插拔后若变 ttyUSB1，用 `ls /dev/ttyUSB*` 查） |
| `flash` | **先自动编译（没编译过或有改动时），再通过串口把固件写进 flash** |
| `monitor` | 烧完立刻打开**串口监视器**（115200bps），实时显示板子上所有 `printf` |

**效果**：固件烧好、板子复位重启、终端滚动日志——按 **`Ctrl+]`** 退出监视器（`Ctrl+C` 不行）。

### 三个实用细节

1. **前置条件**：新终端必须先激活环境，否则 shell 里没有 `idf.py`：
   ```bash
   source /home/x32/Desktop/software/esp32/esp-idf-v6.0.3/export.sh
   ```
2. **监视器兼任复位键**：monitor 启动时通过 RTS/DTR 让板子复位一次，总能从头看到启动日志。运行中手动复位：`Ctrl+T` `Ctrl+R`；全部快捷键：`Ctrl+T` `Ctrl+H`。
3. **阶段切换免单独编译**：改完源码（如 `ble_lab` 的 `BLE_LAB_STAGE` 宏）直接重跑这条命令，`flash` 自动增量重编译。首次编译（带 NimBLE 蓝牙栈）很慢，之后都是秒级增量。

### 常用变体

| 命令 | 用途 |
|---|---|
| `idf.py build` | 只编译不烧录 |
| `idf.py flash monitor` | 编译+烧录+监视（同上三连） |
| `idf.py -p /dev/ttyUSB0 erase-flash` | 整片擦除（NVS 里的配对信息/键值也清掉，救砖用） |
| `idf.py menuconfig` | 图形化改配置（写入 `sdkconfig`） |
| `idf.py monitor` | 只看输出不烧录 |

## 目录导览

| 位置 | 内容 |
|---|---|
| `ESP32接入ICM42688方案.md` | ICM42688 接线/寄存器/方案设计 |
| `ESP-IDF与FreeRTOS开发讲解.md` | 开发框架教学（FreeRTOS 生命周期/任务模型） |
| `ESP32S3与香橙派BLE协议实验方案.md` | ble_lab 五阶段 BLE 实验设计 |
| `双板BLE链路IMU透传方案_2026-11-04.md` | 原板→新板 BLE→串口→PC 加密狗链路（ble_dongle）方案 |
| `双板BLE链路实验报告_2026-11-04.md` | 上述链路当日验收报告（996/s·零丢样·断连自愈）+ 下一步改进计划 |
| `LE2M_PHY实验报告_2026-11-01.md` | LE 2M PHY A/B 实测：×1.77、旧"天花板"是日志假象 |
| `ble_watch收包观察工具与PC蓝牙适配器_2026-11-02.md` | 收包打印工具用法/踩坑 + PC 蓝牙狗排查 |
| `icm42688_stream/` | IMU 1kHz 数据流主工程（终态 961pps，内含实验报告） |
| `ble_lab/` | BLE 协议实验工程（对端：香橙派 RTL8852BE/BlueZ） |
| `board_check/` | 新板到货自检程序（身份/RAM/PSRAM/flash 写入/温度/心跳） |
| `pin_mapper/` | 非标板丝印↔GPIO 映射探测工具 |
| `bt_scan/` | BLE 扫描探针（早期半成品，被 ble_lab 阶段2 覆盖） |

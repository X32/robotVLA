# ESP-IDF 与 FreeRTOS 应用开发讲解

**日期**：2026-11-01
**适用项目**：`ESP32/icm42688_stream`（ESP32-S3 + ESP-IDF v6.0.3）
**本机实证来源**：`/home/x32/Desktop/software/esp32/esp-idf-v6.0.3/components/freertos/`（内核版本 10.5，见 §1）与项目 `sdkconfig`

---

## 一、ESP-IDF 里的 FreeRTOS：官方深度移植版

ESP-IDF 不是"裸装"原版 FreeRTOS，而是乐鑫深度移植扩展过的版本。安装目录下实测结构：

```
components/freertos/
├── FreeRTOS-Kernel        ← 原版内核
├── FreeRTOS-Kernel-SMP    ← 乐鑫加的双核对称调度版
├── esp_additions/  port_*.c  app_startup.c   ← 乐鑫移植层
└── sdkconfig.rename
```

内核版本 **10.5**（`FreeRTOS-Kernel/include/freertos/task.h`：`tskKERNEL_VERSION_MAJOR 10 / MINOR 5`）。

### 原版 vs ESP-IDF 版的关键差异

| 扩展点 | 原版 FreeRTOS | ESP-IDF 版 |
|---|---|---|
| 核数 | 单核调度 | **双核 SMP**（S3 两个核都能跑任务） |
| 任务放置 | 无核概念 | `xTaskCreatePinnedToCore(..., core)` 钉核/浮动 |
| 启动方式 | 自己写 `main()` 里启动调度器 | IDF 全包，直接调你的 `app_main()` |
| 外设集成 | 无 | WiFi/BT/lwIP/驱动全作为"任务形态"融进调度器 |

> ⚠ 项目 `sdkconfig` 里的 `# CONFIG_FREERTOS_SMP is not set` 是历史残留行——v6 已砍掉单核内核，**SMP 是唯一选项**。

## 二、应用程序长什么样：以 main.c 为标本

FreeRTOS 应用 = **一坨任务（task）**。每个任务 = 一个普通 C 函数 + 独立栈 + 优先级 + 核亲和：

```c
void app_main(void)              /* main.c:508 附近, 整个系统的"总装车间" */
{
    i2c_bus_init();              /* 1. 硬件初始化——此时调度器已在跑 */
    icm_init();
    wifi_init();
    udp_open();
    xTaskCreatePinnedToCore(sample_task, "sample", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(tx_task,     "tx",     4096, NULL, 4, NULL, 1);
}                                /* 2. 创建完直接 return —— 但系统不会退出! */

static void sample_task(void *arg)   /* 3. 任务 = 死循环函数 */
{
    while (!s_got_ip) vTaskDelay(pdMS_TO_TICKS(5));   /* 阻塞等, 让出 CPU */
    while (1) { /* 读I2C → 时间戳 → 入环形缓冲 */ }
}
```

### 三条铁律

1. **任务函数必须死循环**——`return` 等于这个任务自杀消失；
2. **要等就阻塞**（`vTaskDelay`/等队列/驱动阻塞读），别死转——低优先级任务空转会饿死 IDLE 任务触发看门狗重启；
3. **`app_main` 返回 ≠ 程序结束**——和 PC 上写 C 完全不同（见 §三）。

## 三、完整生命周期：从上电到永远

### ① 启动链（IDF 全自动，代码从最后一环进场）

```
上电/复位
 → ROM bootloader（一级，固化在芯片硅片里，选启动介质）
 → 二级 bootloader（从 flash 分区表找 app 分区，加载固件镜像）
 → 启动代码（app_startup.c：清 .bss、建堆、装中断向量）
 → 创建第一个任务：main task → 启动调度器
 → main task 执行 app_main() ←—————— 你的代码从这进场
      ├─ 各种 init
      ├─ xTaskCreatePinnedToCore 造出 worker 任务们
      └─ return → main task 自删除（系统继续跑）
 → 调度器永动：两个核各自挑"优先级最高的就绪任务"执行
```

### ② 单个任务的状态机

```
                 xTaskCreatePinnedToCore
                          │
                          ▼
                     ┌─ Ready ─┐  ←─ 更高优先级任务抢走 / 延时到期 / 阻塞条件解除
                     │  就绪   │
                     └────┬────┘
              被调度器选中 │ (本核上优先级最高的就绪任务)
                          ▼
                     ┌─ Running ─┐── vTaskDelay()/等队列/I2C阻塞读 ──┐
                     │  运行中   │◀──────────────────────────────────┘
                     └────┬──────┘              Blocked 阻塞
                          │ 任务函数 return 或 vTaskDelete()
                          ▼
                      Deleted 销毁（栈和 TCB 回收回堆）
```

### ③ 调度规则（解释本项目所有"玄学"的钥匙）

- **抢占式**：优先级高的就绪任务一就绪立刻抢走 CPU——WiFi 栈任务（优先级 23）能把 sample_task（5）按下去，这就是"WiFi 发射拖慢 I2C ~1ms"的微观机制（详见 `icm42688_stream/实验报告_2026-10-31.md` §3.5）；
- 同优先级按时间片轮转（tick 驱动）；
- **两个核独立调度**：worker 全钉 core1、lwIP 钉 core1、WiFi 内部任务留 core0 = 手动切分两张调度表；
- 核上没活干就跑 IDLE 任务（优先级 0）——IDLE 饿死 = 看门狗报警。

## 四、本项目里两个真实的生命周期细节

### 1. tick 粒度陷阱（sdkconfig 实测 `CONFIG_FREERTOS_HZ=100`）

tick = 10ms，`pdMS_TO_TICKS(5)` = 5×100/1000 = **0 tick**（整数除法截断）。后果：

- `vTaskDelay(pdMS_TO_TICKS(5))` 实际是 `vTaskDelay(0)` = **只让出、不阻塞**——等 IP 的循环其实是高速空转（无害但没睡成）；
- 所以批 8ms 到期判断用 `esp_timer_get_time()`（µs 级硬件定时器）而非 vTaskDelay——tick 粒度撑不住毫秒级节奏。

**1kHz 级应用两条路**：`CONFIG_FREERTOS_HZ` 调到 1000，或像本项目绕开 tick 用 esp_timer。

### 2. 任务间通信：手搓无锁环形缓冲

FreeRTOS 标配 Queue/Semaphore/EventGroup/StreamBuffer（跨核安全）。本项目的 `ring[256]` + volatile head/tail 是**单生产者单消费者（SPSC）无锁队列**——只在"一生产者一消费者"这个特例下免锁成立。**将来加第二个生产者（如按键任务）必须换真 Queue 或加临界区。**

## 五、动手写新应用的最小配方

```c
void app_main(void)
{
    /* 初始化区: 驱动、WiFi、NVS... 直接顺序调用 */
    xTaskCreatePinnedToCore(my_task, "my", 4096, NULL, 5, NULL, 1);
    /* 不用 while(1) 挂在这 —— 直接 return, 任务们自己会跑 */
}

static void my_task(void *arg)
{
    for (;;) {
        do_something();
        vTaskDelay(pdMS_TO_TICKS(10));   /* 或等事件通知, 永不空转 */
    }
    /* vTaskDelete(NULL);  ← 若真要退出任务, 显式调这个, 别裸 return */
}
```

`bt_scan`（扫描循环 + 打印）、第二块板的 ESP-NOW 接收器（recv 任务 + 解析任务）都是这个骨架的变体。

## 附：本机环境速查

| 项 | 值 |
|---|---|
| IDF 路径 | `/home/x32/Desktop/software/esp32/esp-idf-v6.0.3` |
| FreeRTOS 内核 | 10.5（SMP 专配，v6 无单核选项） |
| tick 频率 | `CONFIG_FREERTOS_HZ=100`（10ms/tick，毫秒级定时需 esp_timer） |
| 任务名长度上限 | 16（`CONFIG_FREERTOS_MAX_TASK_NAME_LEN`） |
| 栈溢出检测 | CANARY 方式已开 |
| IDLE 栈 | 1536B |
| 新终端编译前 | 先 `source $IDF_PATH/export.sh` 激活环境 |

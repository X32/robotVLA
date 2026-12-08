/* pin_mapper —— 非标板排针 ↔ GPIO 对应关系探测器【ESP32-S3】
 *
 * 用法(两步):
 *  1) 烧录后先看串口"三态扫描"表:
 *       1/1/1 = 接 3V3 或有上拉   ← 电源脚, 后面点触时避开!
 *       0/0/1 = 悬空(普通 GPIO 排针的常态)
 *       0/0/0 = 接地或被拉低
 *  2) 交互探笔: 杜邦线从 GND 排针引出(建议串 1kΩ 电阻防误触电源),
 *     点触任意排针孔, 串口立刻打印该孔的 GPIO 编号。
 *     配合板上丝印逐一记录, 即得完整映射表。
 *
 * 安全边界: 只把排针设为输入(带上拉), 从不驱动输出, 不碰
 * 26-37(flash/PSRAM) 和 43/44(UART 控制台)。
 */
#include <stdio.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_timer.h"

static const int PINS[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
    19, 20, 21, 38, 39, 40, 41, 42, 45, 46, 47, 48
};
#define NPINS ((int)(sizeof(PINS) / sizeof(PINS[0])))

static void cfg_all(int up, int dn)
{
    uint64_t m = 0;
    for (int i = 0; i < NPINS; i++) m |= 1ULL << PINS[i];
    gpio_config_t io = { .pin_bit_mask = m, .mode = GPIO_MODE_INPUT,
                         .pull_up_en = up, .pull_down_en = dn };
    gpio_config(&io);
}

static void snap(int out[NPINS])
{
    for (int i = 0; i < NPINS; i++) out[i] = gpio_get_level(PINS[i]);
}

void app_main(void)
{
    printf("== ESP32-S3 引脚映射器 ==\n");

    /* ---- 第 1 步: 三态扫描 ---- */
    int a[NPINS], b[NPINS], c[NPINS];
    cfg_all(0, 0); vTaskDelay(pdMS_TO_TICKS(10)); snap(a);  /* 裸读 */
    cfg_all(0, 1); vTaskDelay(pdMS_TO_TICKS(10)); snap(b);  /* 下拉 */
    cfg_all(1, 0); vTaskDelay(pdMS_TO_TICKS(10)); snap(c);  /* 上拉 */

    printf("三态扫描 (裸/下拉/上拉):\n");
    for (int i = 0; i < NPINS; i++) {
        const char *tag = (a[i] && b[i] && c[i]) ? "→ 接3V3/上拉 [点触避开!]" :
                          (!a[i] && !b[i] && !c[i]) ? "→ 接地/被拉低" :
                          "→ 悬空(可探测)";
        printf("  GPIO%-3d %d/%d/%d %s\n", PINS[i], a[i], b[i], c[i], tag);
    }
    printf("探笔模式: GND 线(串1kΩ)点触排针, 串口即报 GPIO 号, Ctrl 记录丝印\n");

    /* ---- 第 2 步: GND 探笔 (上拉保持, 下降沿=被点触, ≥20ms 去抖) ---- */
    int prev[NPINS];
    snap(prev);
    int64_t t_low[NPINS] = { 0 };   /* >0: 低电平起始时刻; -1: 常低; 0: 高 */
    int latched[NPINS];             /* 低电平已持续≥20ms, 已打印"被点触" */
    uint32_t blips[NPINS];          /* 短毛刺计数(悬空脚天线效应, 不触发报告) */
    for (int i = 0; i < NPINS; i++) latched[i] = 0;
    int const_reported = 0;
    int64_t t_boot = esp_timer_get_time();

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5));
        int cur[NPINS];
        snap(cur);

        for (int i = 0; i < NPINS; i++) {
            int64_t now = esp_timer_get_time();
            if (!cur[i]) {                          /* 当前是低 */
                if (prev[i] && t_low[i] >= 0)
                    t_low[i] = now;                 /* ↘ 新下降沿 */
                if (t_low[i] > 0 && !latched[i] &&
                    now - t_low[i] >= 20 * 1000) {  /* 低持续≥20ms = 真点触 */
                    latched[i] = 1;
                    printf("↘↘ GPIO%d 被点触 ← 现在的孔就是 GPIO%d\n",
                           PINS[i], PINS[i]);
                }
            } else {                                /* 当前是高 */
                if (!prev[i]) {
                    if (latched[i]) {               /* 真点触后松开 */
                        int64_t ms = (now - t_low[i]) / 1000;
                        printf("   ↗ GPIO%d 松开 (持续 %" PRId64 " ms)\n",
                               PINS[i], ms);
                    } else if (t_low[i] > 0) {
                        blips[i]++;                 /* <20ms 毛刺: 吞掉 */
                        if (blips[i] == 50)
                            printf("   (GPIO%d 有 %" PRIu32 " 次短毛刺, 悬空/干扰, 已忽略)\n",
                                   PINS[i], blips[i]);
                    }
                    t_low[i] = 0;
                    latched[i] = 0;
                }
            }
            prev[i] = cur[i];
        }

        /* 开机 1s 后一次性报告"开局即低"的脚 (本身接地/被占用的) */
        if (!const_reported &&
            esp_timer_get_time() - t_boot > 1000 * 1000) {
            const_reported = 1;
            for (int i = 0; i < NPINS; i++)
                if (!cur[i]) t_low[i] = -1;   /* 标记: 非点触, 常低 */
        }
    }
}

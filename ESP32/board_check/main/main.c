/* main.c —— 新 ESP32-S3 开发板到货自检 (2026-11-04)
 * 测什么: 芯片身份 / RAM 打样 / PSRAM(8MB Octal) 打样 / flash 写入(NVS 开机计数) / 温度传感器
 * 好的判据: 末尾汇总表全 ✓ + 心跳每秒一行且 free heap 稳定不缩
 * 看输出: idf.py -p /dev/ttyACM0 monitor
 */
#include <stdio.h>
#include <inttypes.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/temperature_sensor.h"

/* ---- 复位原因 -> 可读名 (常见几类) ---- */
static const char *rst_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:  return "上电";
    case ESP_RST_SW:       return "软复位(esptool/自重启)";
    case ESP_RST_PANIC:    return "异常崩溃";
    case ESP_RST_BROWNOUT: return "欠压(供电不稳!)";
    case ESP_RST_INT_WDT:  return "中断看门狗";
    case ESP_RST_TASK_WDT: return "任务看门狗";
    case ESP_RST_WDT:      return "其他看门狗";
    default:               return "其他";
    }
}

/* ---- 内存打样测试: 填 0xA5 再逐字节回读 ---- */
static bool mem_pattern_test(void *p, size_t n)
{
    if (p == NULL) return false;
    memset(p, 0xA5, n);
    const uint8_t *q = p;
    for (size_t i = 0; i < n; i++)
        if (q[i] != 0xA5) return false;
    return true;
}

static void test_psram(bool *ok, uint32_t *size_mb)
{
    *size_mb = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / (1024 * 1024);
    if (*size_mb == 0) { *ok = false; return; }
    /* 实际申请 2MB 打样, 证明可写可读不是纸面数字 */
    size_t probe = 2 * 1024 * 1024;
    uint8_t *p = heap_caps_malloc(probe, MALLOC_CAP_SPIRAM);
    *ok = mem_pattern_test(p, probe);
    free(p);
}

/* ---- NVS 开机计数: 上电成功一次 +1, 证明 flash 真的能写 ---- */
static int32_t nvs_boot_count(bool *ok)
{
    int32_t boots = 0;
    nvs_handle_t h;
    *ok = false;
    if (nvs_open("bcheck", NVS_READWRITE, &h) != ESP_OK) return -1;
    nvs_get_i32(h, "boots", &boots);          /* 首次不存在 -> 保持 0 */
    boots++;
    if (nvs_set_i32(h, "boots", boots) != ESP_OK || nvs_commit(h) != ESP_OK) {
        nvs_close(h); return -1;
    }
    int32_t back = 0;
    if (nvs_get_i32(h, "boots", &back) == ESP_OK && back == boots) *ok = true;
    nvs_close(h);
    return boots;
}

void app_main(void)
{
    /* ========== 1. 芯片身份 ========== */
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    uint32_t flash_mb = 0;
    esp_flash_get_size(NULL, &flash_mb);
    flash_mb /= 1024 * 1024;
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    printf("\n===== board_check @ %s =====\n", esp_get_idf_version());
    printf("芯片: %s rev v%" PRIu32 ".%" PRIu32 ", %" PRIu32 " 核\n",
           ci.model == CHIP_ESP32S3 ? "ESP32-S3" : "?",
           (uint32_t)(ci.revision / 100), (uint32_t)(ci.revision % 100),
           (uint32_t)ci.cores);
    printf("无线: WiFi%s BLE%s (S3 无经典蓝牙, BLE 是正确检测位)\n",
           ci.features & CHIP_FEATURE_WIFI_BGN ? "✓" : "✗",
           ci.features & CHIP_FEATURE_BLE ? "✓" : "✗");
    printf("flash: %" PRIu32 " MB | MAC: %02X:%02X:%02X:%02X:%02X:%02X\n", flash_mb,
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("本次复位: %s\n", rst_name(esp_reset_reason()));

    /* ========== 2. NVS 初始化 + flash 写入测试 ========== */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);
    bool nvs_ok = false;
    int32_t boots = nvs_boot_count(&nvs_ok);

    /* ========== 3. 内部 RAM 打样 ========== */
    bool ram_ok = mem_pattern_test(malloc(64 * 1024), 64 * 1024);

    /* ========== 4. PSRAM (板载 8MB Octal) ========== */
    bool ps_ok = false; uint32_t ps_mb = 0;
    test_psram(&ps_ok, &ps_mb);

    /* ========== 5. 内部温度传感器 ========== */
    float temp_c = -999;
    bool ts_ok = false;
    temperature_sensor_handle_t ts = NULL;
    temperature_sensor_config_t ts_cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&ts_cfg, &ts) == ESP_OK &&
        temperature_sensor_enable(ts) == ESP_OK &&
        temperature_sensor_get_celsius(ts, &temp_c) == ESP_OK)
        ts_ok = true;

    /* ========== 汇总 ========== */
    printf("\n----- 自检汇总 -----\n");
    printf("内部 RAM   64KB 打样   : %s\n", ram_ok ? "✓" : "✗ 坏块!");
    printf("PSRAM      %" PRIu32 "MB 打样    : %s\n", ps_mb, ps_ok ? "✓" : "✗ (查 SPIRAM 配置/焊点)");
    printf("flash 写入 NVS 开机计数 : %s (第 %" PRIi32 " 次开机)\n", nvs_ok ? "✓" : "✗ 写不进去!", boots);
    printf("温度传感器              : %s (%.1f °C)\n", ts_ok ? "✓" : "✗", temp_c);
    printf("自由堆    %" PRIu32 " B | PSRAM 余 %" PRIu32 " B\n",
           (uint32_t)esp_get_free_heap_size(),
           (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    printf("--------------------\n");

    /* ========== 心跳: 每秒一行, 观察 free heap 是否稳定(不缩=没泄漏) ========== */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        temperature_sensor_get_celsius(ts, &temp_c);
        printf("[%5" PRIu32 " s] 心跳 | 堆 %" PRIu32 " B | 最少剩 %" PRIu32 " B | PSRAM %" PRIu32 " B | %.1f °C | 任务数 %" PRIu32 "\n",
               (uint32_t)(esp_timer_get_time() / 1000000),
               (uint32_t)esp_get_free_heap_size(),
               (uint32_t)esp_get_minimum_free_heap_size(),
               (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
               temp_c, (uint32_t)uxTaskGetNumberOfTasks());
    }
}

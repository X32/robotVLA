# ESP32-S3(NimBLE) ↔ 香橙派 BLE 蓝牙协议实验工程
# 用法/原理/阶段说明见 ../ESP32S3与香橙派BLE协议实验方案.md
# 六阶段在 main/main.c 顶部改 BLE_LAB_STAGE 一个宏切换
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ble_lab)

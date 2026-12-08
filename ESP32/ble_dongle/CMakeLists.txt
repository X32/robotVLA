# ble_dongle —— BLE central 接收器: 订阅原板(x32-imu-handle)的 IMU notify 流,
# 经 UART0(921600, 纯二进制) → PC serial2udp_bridge.py → cube_view
# 方案: ../双板BLE链路IMU透传方案_2026-11-04.md; 骨架源自 IDF v6 examples/nimble/blecent
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ble_dongle)

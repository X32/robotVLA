# ESP32-S3 + ICM-42688 → WiFi UDP(IMU2) 直通 cube_view
# 用法见 ../ESP32接入ICM42688方案.md §3.0
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(icm42688_stream)

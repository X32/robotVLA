# pin_mapper —— 非标板 排针↔GPIO 对应关系探测 (独立小工具, 不依赖主线固件)
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(pin_mapper)

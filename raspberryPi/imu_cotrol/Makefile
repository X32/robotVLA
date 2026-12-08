# MPU-6050 工具编译脚本（在树莓派上执行 make 即可）
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra

all: mpu6050 attitude accel_calib iio_udp_bridge

mpu6050: mpu6050.c
	$(CC) $(CFLAGS) -o $@ $<

# attitude 用到 math.h 的 atan2/sin/cos/tan，需链 libm
attitude: attitude.c
	$(CC) $(CFLAGS) -o $@ $< -lm

# 加速度计六面校准(树莓派, 交互)
accel_calib: accel_calib.c
	$(CC) $(CFLAGS) -o $@ $< -lm

# IIO 驱动数据流→IMU2 UDP 桥接(配官方 inv-mpu6050 驱动 + 本机 cube_view)
iio_udp_bridge: iio_udp_bridge.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f mpu6050 attitude accel_calib cube_view

# cube_view 只在本机(有 GLFW 桌面)编译, 不进 all; 树莓派上无 glfw3 会提示跳过
cube_view: cube_view.c
	@pkg-config --exists glfw3 && \
	  $(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --cflags --libs glfw3) -lGL -lm || \
	  echo "跳过 cube_view: 本机无 glfw3 (仅本机桌面需要)"

.PHONY: all clean

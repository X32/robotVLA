1,测试IMU的输出是否准确，查看姿态
2,写I2C驱动
2.1设备树：修改 DTS 使能一路 I2C 控制器节点 → 挂 IMU → 验证 i2cdetect 探测到器件
2.2 驱动：写一个字符设备驱动 hello 模块 → 再写 IMU 的 IIO 子系统驱动（读 WHO_AM_I、触发采样、用户态 sysfs 读取）
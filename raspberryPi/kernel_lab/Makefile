# 内核模块编译: 让内核构建系统(kbuild)接管
# -C .../build  进入内核头文件树(有完整的 Kbuild 规则和 Module.symvers)
# M=$(PWD)      告诉 kbuild "我的模块源码在这个目录"
obj-m += hello_dev.o
obj-m += mpu6050_lab.o

all:
	$(MAKE) -C /lib/modules/$(shell uname -r)/build M=$(PWD) modules

clean:
	$(MAKE) -C /lib/modules/$(shell uname -r)/build M=$(PWD) clean

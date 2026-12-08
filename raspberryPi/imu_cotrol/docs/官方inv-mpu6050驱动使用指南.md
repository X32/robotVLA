# 官方 inv-mpu6050 驱动使用指南

> 定位：**操作手册**——怎么装、怎么用、怎么切回来。
> 为什么要这么做的原理与踩坑故事不在这里，见文末"文档地图"：
> 原理教学 → `设备树与内核驱动实验指南.md`；接通过程与排错复盘 →
> `MPU6050官方IIO驱动接通报告_2026-10-27.md`。
>
> 环境：树莓派 4B（192.168.4.18，内核 5.4.0-1129-raspi）+ GY-521（0x68，
> i2c-1 总线）+ INT→Pin7(GPIO4)。以下路径/参数均为本板实测值。

---

## 1. 一图看懂这条通路

```
MPU-6050 ──INT 引脚(硬件中断)──▶ GPIO4
                                   │
        内核官方驱动 inv-mpu6050(开机 probe 一次, 之后全自动)
                                   │  每次采样读芯片 → 24B 样本(含内核时间戳)
                                   ▼
        IIO kfifo ──▶ /dev/iio:device0(阻塞读, 没数据不耗 CPU)
                                   │
        iio_udp_bridge(板上用户态)──▶ 30B IMU2 UDP 包
                                   │
        本机 cube_view: 校准+互补滤波+3D 渲染(与 attitude 泵完全同一套)
```

与用户态通路（attitude.c 自己轮询 I2C）的本质区别：**采集由内核中断驱动**，
时间戳来自内核，CPU 零轮询；代价是芯片被驱动独占（attitude.c 不能同时跑）。

---

## 2. 一次性安装（已装好的机器跳到 §3 自检）

### 2.1 硬件：INT 接线

GY-521 的 **INT** → 树莓派 **Pin 7 (GPIO4)**。不接线驱动也能加载（sysfs 单点
读可用），但**没有数据流**——流式采集全靠这个中断。

**这根线是干嘛的（大白话版）**：INT 就是芯片的"门铃"。MPU-6050 每 2ms
（500Hz）采完一个新样本，就把 INT 拉低一下，相当于"叮咚——新鲜数据好了，
来拿"。接了这根线，内核平时可以睡觉，门铃一响才起来干活：

```
芯片采完样本 → INT 响铃 → 内核惊醒 → 一次读走 14 字节 → 记时间戳 → 存进缓冲
→ 唤醒等数据的程序 → 发 UDP → cube_view 画面动一下
```

`grep inv_mpu /proc/interrupts` 看到的每秒 +500，数的就是门铃响的次数。

**不接会怎样**：

* `cat in_accel_x_raw` 这种"现问现答"的单点读**照常能用**（不需要知道数据
  何时更新，随时去寄存器里读就行）
* 但**流式读直接瘫痪**：驱动只在开启 buffer 后才让芯片响铃，线没接 = 铃响
  了没人听见 = `/dev/iio:device0` 永远没数据，读它的程序永远干等

**为什么非要门铃、不能靠高频去问**：问就得一直问（attitude.c 那条用户态通路
就是每秒问 1946 次就为了逮住 1kHz 的更新瞬间），费 CPU、时间戳有抖动、还可能
重复读旧值。门铃是芯片亲口通知，**响一声 = 恰好一个新样本**，时刻精确、
一个不丢、一个不重——流式采集的时序质量全靠它。

### 2.2 软件：设备树 overlay（声明"0x68 有个 IMU"）驱动打补丁

```bash
# 源码在板上 ~/Desktop/workplace/imu_cotrol/kernel_lab/imu6050-inv.dts
# 关键三行: compatible 必须官方暗号; interrupts 本内核(5.4)强制要求
#   compatible = "invensense,mpu6050";
#   interrupt-parent = <&gpio>;
#   interrupts = <4 2>;          /* GPIO4, 下降沿 */

cd ~/Desktop/workplace/imu_cotrol/kernel_lab
dtc -@ -I dts -O dtb -o imu6050-inv.dtbo imu6050-inv.dts   # ① 编译(零输出=0警告)
sudo cp imu6050-inv.dtbo /boot/firmware/overlays/          # ② 入库
grep -q imu6050-inv /boot/firmware/usercfg.txt || \
    echo 'dtoverlay=imu6050-inv' | sudo tee -a /boot/firmware/usercfg.txt  # ③ 点名
sudo reboot                                                # ④ 生效(overlay 仅开机拼入)
```

注意：官方驱动**不能**用 `new_device` 免重启方式加载——本内核 probe 强制要
中断号，而 `new_device` 传不了 IRQ（会报 `Could not find IRQ 0` → probe 失败
→ 地址残留 EBUSY）。必须走 overlay。

**这段说人话**：`new_device` 是给内核递**手写便条**——"0x68 处有个芯片，叫
mpu6050"，免重启很诱人，但便条只有"名字+地址"两个栏位。这版官方驱动的规矩是
"**没告诉我门铃（INT）接在哪个脚上，我不接活**"，而门铃信息（interrupts=<4 2>）
只能写在正式档案（设备树）里——便条上没有这个栏位，想写也写不下。于是：
便条递进去 → 驱动一看信息不全 → 退货（IRQ 0 报错）。EBUSY 则是因为内核收
便条时**先登记占座、后叫驱动验收**：驱动拒了，座位还锁着，第二张便条自然
"该地址已有主"。`delete_device` 就是撕掉便条退座。overlay 之所以行，是它
作为正式档案三样齐全（暗号/地址/门铃），开机一次验收通过。

**usercfg.txt 是个啥（说人话）**：它是树莓派的**固件配置文件**（boot 分区配置），
通称叫 config.txt 机制——Ubuntu 把它拆成 config.txt(系统默认) + usercfg.txt(用户追加，
被 include 进去)，升级系统不踩手写内容。启动链里 GPU 固件最先醒，开机读一次、
按单拼树、然后把拼好的设备树连同内核一起交给 CPU——内核入住后这张单子就退休了，
下次重启才再看。所以改它**当前永不生效、重启才生效**。类比：不是 Windows 注册表
（那是 OS 运行时大账本），更像 BIOS/UEFI 设置 + bcdedit——"操作系统存在之前由
引导程序读的配置"；同族兄弟有 x86 的 GRUB 配置、Armbian 的 armbianEnv.txt。
项目规矩：改 usercfg.txt，别碰 /boot/config.txt（本板那份固件不读，无效残留）。

### 2.3 装完自检

```bash
dmesg | grep -iE 'mpu|inv-'     # 只有 "mounting matrix / dummy regulator" 两条无害提示 = OK
ls /sys/bus/iio/devices/        # iio:device0 + trigger0 存在
i2cdetect -y 1                  # 0x68 显示 UU = 内核已认领(成功标志)
```

**这三条各查什么（说人话）**——驱动活了是四个环节连出来的（固件拼树 → 内核
注册 0x68 → 驱动 probe 干活 → 产出 IIO 设备），三条命令各管一段，谁挂了
当场定位：

1. **dmesg = 听驱动的报到陈述**。probe 干得顺不顺，它自己在内核日志里说了
   算。两条"无害提示"翻译一下：`mounting matrix not found`＝"没给我芯片
   安装角度矩阵，用恒等矩阵"（给焊歪的芯片做软件补偿用的，我们的方向问题
   交给 cube_view 校准）；`dummy regulator`＝"没写电源管理信息，用占位"
   （GY-521 常供电，用不上）。出现 `Could not find IRQ 0` / `probe failed`
   才是硬伤。
2. **ls iio:devices = 验成果物**。probe 的可见产出就是 `iio:device0` +
   `trigger0`，后面一切读数操作（sysfs / 流式 / start_iio.sh）全挂在这棵
   目录树下。日志说成功不算数，房子真建出来才算。
3. **i2cdetect = 查占座**。`UU`＝设备树声明生效、内核认领了 0x68（§2.2 里
   "座位登记"的验收）。若还是 `68`，说明 overlay 根本没拼进去（名字/路径
   错），问题在设备树不在驱动，回 §2.2 查。

像验收房子：①问施工队（日志）②看房子建没建（产物）③查房产证（登记）。
三关全过，故障才允许往使用层（buffer/桥接/cube_view）找。

---

## 3. 每次开机使用（一键）

```bash
# 板上: 配置 IIO + 启动桥接(一条命令)
sudo ~/Desktop/workplace/imu_cotrol/start_iio.sh                 # 缺省发 192.168.4.12:7778
sudo ~/Desktop/workplace/imu_cotrol/start_iio.sh 192.168.4.12 7779   # 指定目标
sudo ~/Desktop/workplace/imu_cotrol/start_iio.sh stop            # 停桥接+关流

# 本机: 接收+解算+渲染
cd ~/Desktop/nvme01/workplace/kernal_linux/raspberryPi/imu_cotrol
make cube_view && ./cube_view 7778      # 板子静止 ~1.5s 完成校准, 然后转板子看跟手
```

**为什么每次开机都要跑 start_iio.sh**：

设置芯片初始化参数 ，比如量程，加速度角速度量程

驱动 probe 每次开机把芯片重置回默认
（±2g/±250dps/50Hz），sysfs 配置无持久化——内核驱动模型刻意要求"谁用谁配"
（attitude.c 每次启动也要 mpu_open() 重写一遍寄存器，完全对称）。脚本开头
自会清场（关旧 buffer、杀旧桥接），重复跑安全。

健康检查三件套（任何一环断了先看这里）：

| 看哪                                            | 正常值                                               |
| ----------------------------------------------- | ---------------------------------------------------- |
| `grep inv_mpu /proc/interrupts`（隔 2s 两次） | 计数每秒 +500；**不涨 = buffer 没开或 INT 断** |
| 桥接输出                                        | 每 200 包一行（500Hz 下约 0.4s 一行）                |
| cube_view 标题                                  | `RAW→本机解算 LIVE \| ~500 pps \| 丢包 0`           |

---

## 4. 读数据的三种方式

### 4.1 sysfs 单点读（调试用；buffer 开着时会被拒 EBUSY，先 stop）

```bash
cd /sys/bus/iio/devices/iio:device0
cat in_accel_z_raw                 # 原始计数(当前量程下)
python3 -c "print($(cat in_accel_z_raw)*$(cat in_accel_scale))"    # → m/s²
python3 -c "print(($(cat in_temp_raw))/340+36.53)"                 # → °C
```

### 4.2 字符设备流式读（原始样本）

```bash
sudo timeout 2 cat /dev/iio:device0 | xxd | head -3
# 每样本 24 字节: 6×s16(ax ay az gx gy gz) + 4 垫 + s64 时间戳(ns)
# ⚠️ 6 个 s16 是【大端】(芯片原生序, 见 scan_elements/*_type: be:s16/16>>0),
#    时间戳才是主机小端 —— 自己写解析必须按这个来
```

### 4.3 UDP→cube_view（日常用，§3 的一键流程）

`iio_udp_bridge` 把 24B 样本转成项目通用 30B IMU2 包，cube_view 按模式A
（本机解算）接收。方向校准（accel_cal.txt）与 attitude 泵通用。

---

## 5. 常用配置速查（都通过 sysfs，不碰寄存器）

| 想做什么    | 命令（在 /sys/bus/iio/devices/iio:device0 下，均需 sudo）                                             |
| ----------- | ----------------------------------------------------------------------------------------------------- |
| 改加计量程  | `echo 0.002392 \| tee in_accel_scale` ← ±8g；档位见 `in_accel_scale_available`                   |
| 改陀螺量程  | `echo 0.001064724 \| tee in_anglvel_scale` ← ±2000dps                                              |
| 改采样率    | `echo 500 \| tee sampling_frequency`（老 ABI：设备级属性，无 per-channel 名；档位见 `_available`） |
| 开/关数据流 | `echo 1/0 \| tee buffer/enable`（总闸；关了中断停、读流阻塞）                                        |
| 选扫描通道  | `echo 1 \| tee scan_elements/in_accel_x_en` 等                                                       |
| 看样本布局  | `cat scan_elements/in_accel_x_type`（含字节序声明）                                                 |

**量程与 cube_view.c 的绑定关系**：cube_view 按 4096 LSB/g(±8g)、16.4
LSB/dps(±2000dps) 换算。scale 不设成上面两个值就用 cube_view 的话，静止
重力会被算成 ~4g，校准永远"检测到运动"。这就是项目"量程同步纪律"的内核版
——现在是四处：attitude.c / cube_view.c / bench_i2c_rate.py / 驱动 sysfs。

---

## 6. 与用户态通路（attitude.c）切换

两者**互斥**（0x68 只能有一个主人）：

| 想用哪条                                               | 操作                                                                                                                                                                        |
| ------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 内核驱动（本指南）                                     | overlay 挂着（usercfg 有 dtoverlay 行），`sudo ./start_iio.sh`                                                                                                            |
| 临时让位跑 attitude（**秒切，2026-10-28 实测**） | `sudo ./start_iio.sh stop` → `echo 1-0068 \| sudo tee /sys/bus/i2c/drivers/inv-mpu6050-i2c/unbind` → 直接跑 attitude（注意 i2cdetect 仍显示 UU，以 attitude 能跑为准） |
| 切回内核驱动（秒切）                                   | `echo 1-0068 \| sudo tee /sys/bus/i2c/drivers/inv-mpu6050-i2c/bind` → `sudo ./start_iio.sh`                                                                             |
| 彻底回用户态（重启生效）                               | `sudo sed -i '/imu6050-inv/s/^/#/' /boot/firmware/usercfg.txt && sudo reboot`（i2cdetect 回到 68）                                                                        |
| 再切回驱动                                             | 取消注释那行 + 重启，再 §3                                                                                                                                                 |

**热卸载标准流程（免重启；"物业下班/上班"）**：

```bash
# 切用户态（让位）:
sudo ./start_iio.sh stop                                              # ① 关桥接+关 buffer
echo 1-0068 | sudo tee /sys/bus/i2c/drivers/inv-mpu6050-i2c/unbind    # ② 驱动下班（0x68 户口还在，只是没人管）
./attitude --raw-udp 192.168.4.12:7778                                # ③ 用户态程序直接跑（i2cdetect 仍 UU 属预期）
# 切回驱动:
echo 1-0068 | sudo tee /sys/bus/i2c/drivers/inv-mpu6050-i2c/bind      # ④ 驱动回来（重新 probe，iio:device0 重现）
sudo ./start_iio.sh                                                   # ⑤ 重新配置+开流
```

**热卸载的隐藏代价：数据冻死事故（2026-10-28 实测）**：unbind 时官方驱动的电源管理
把芯片断电省电——`PWR_MGMT_2(0x6C)` 被置 `0x3F`（六轴全禁用）。用户态程序若只做常规
初始化（唤醒/量程/DLPF，不碰 0x6C），读数会**冻死**：加计停在最后一个真实倾角、陀螺全 0、
唯独温度还在动（温度通道没有使能开关——这是判断"芯片活着但轴被关"的指纹）。
已修：`attitude.c` 的 `mpu_open()` 唤醒后显式写 `0x6C=0x00`（修复依据：手动
`i2cset -y 1 0x68 0x6C 0x00` 后数据立即恢复，2026-10-28 实测）。其他自写用户态程序
接管前同样要先 `i2cset -y 1 0x68 0x6C 0x00`。自检指纹：`i2cget -y 1 0x68 0x6C`，
`0x3F`=轴全关、`0x00`=正常。

**冻死说人话**：芯片里 6 个传感器（3 加计 + 3 陀螺）各自带独立电源开关（0x6C 的
6 个位），温度计没有开关。物业（驱动）下班时按规程省电，把 6 个开关全拨"关"——
工位停转，但"白板"（寄存器）上还留着断电前的旧数，I2C 前台照常应答，所以读
不报错、只是数永远不变；温度计没开关还跟着总电走——"只有温度在动"就是破案
指纹（全冻=芯片真死/线断，只有温度动=六轴被关）。冷启动从没这毛病（出厂 6 个
开关全开），只有"驱动待过→拉闸→用户态后进"的热卸载顺序才踩得到。修法一行：
进门先把 6 个开关全拧开（0x6C=0x00），attitude.c 已内置。

**回归自检（一键复现→自愈，改完程序/驱动后随时可跑）**：

```bash
cd ~/Desktop/workplace/imu_cotrol
echo 1-0068 | sudo tee /sys/bus/i2c/drivers/inv-mpu6050-i2c/unbind   # 驱动下班
i2cset -y 1 0x68 0x6C 0x3F                                           # 故意复现冻死（六轴全禁）
timeout 3 ./attitude --raw-udp 192.168.4.12:7778                     # 数据正常变化 = 自愈生效（修复 OK）
echo 1-0068 | sudo tee /sys/bus/i2c/drivers/inv-mpu6050-i2c/bind     # 切回驱动；iio:device0 重现 = bind 路径验证
```

**为什么 delete_device 切不回去（说人话；2026-10-28 实测踩坑）**：曾经文档里写过的 `echo 0x68 \| sudo tee /sys/bus/i2c/devices/i2c-1/delete_device` 免重启让位方案是**错的**。报 `No such file or directory` 有歧义：文件其实存在（板上 `--w------- delete_device`），tee 打出的是**写操作**的返回值。内核的规矩是"只删自己登记过的"：`new_device` 手写便条挂上的客人记在 userspace_clients 名单里，删=撕便条；overlay 是开机前写进正式档案的住户，不在名单上 → 内核翻名单查无此客 → 返回 ENOENT。这是刻意的保护：**用户态无权拆固件/设备树声明的硬件**（源码注释 drivers/i2c/i2c-core-base.c："This guarantees that we don't delete devices instantiated by other means"）。所以**热拆"住户"只有注释 dtoverlay 行 + 重启一条路**。但让路不一定要拆房——
住户(设备树登记的 0x68)和物业(驱动)是两回事：`unbind` 能让物业随时下班
（2026-10-28 实测：unbind 后 iio:device0 消失、WHO_AM_I 直读 0x68、attitude
照常跑），`bind` 随时请回来，即上表的秒切方案。`delete_device` 的合法用途
只剩一个：清理 `new_device` 实验残留（§7 第 2 行）。
顺带排除了另一条免重启路（2026-10-28 实测）：`sudo dtoverlay -d /boot/firmware/overlays -r imu6050-inv`
报 `Overlay 'imu6050-inv' is not loaded`——运行时工具只管自己挂的 overlay，
固件开机拼进去的它看不见（`dtoverlay -l` 恒为 No overlays loaded）。

---

sudo sed -i 's/^dtoverlay=imu6050-inv/#dtoverlay=imu6050-inv/' /boot/firmware/usercfg.txt
  sudo reboot
  # 重启自检:
  i2cdetect -y 1          # 0x68 显示 68（不再是 UU）= 芯片自由身
  ls /sys/bus/iio/devices/ # 空 = 正常

  只是注释不是删除——.dtbo 留在库里，想回官方驱动取消注释+重启就回来，不用有“回不去”的包袱。

  然后按《设备树与内核驱动实验指南》章节顺序

  ┌───────┬────────────────────────────────────┬───────────────────────────────────────────────────────────┬───────────┐
  │  章   │                实验                │                      产出 / 成功标志                      │   投入    │
  ├───────┼────────────────────────────────────┼───────────────────────────────────────────────────────────┼───────────┤
  │ 第 2  │ 自造 compatible x32,mpu6050-lab 的 │ i2cdetect 显示 UU（自己占座，暂无驱动认领）+              │ ~30min    │
  │ 章    │  overlay                           │ /proc/device-tree 有节点                                  │           │
  ├───────┼────────────────────────────────────┼───────────────────────────────────────────────────────────┼───────────┤
  │ 第 3  │ hello 字符设备模块                 │ insmod → cat /dev/hello 出字 → rmmod，dmesg 三条日志      │ ~30min    │
  │ 章    │                                    │                                                           │ 热身      │
  ├───────┼────────────────────────────────────┼───────────────────────────────────────────────────────────┼───────────┤
  │ 第 4  │ 正戏：自写 mpu6050_lab IIO 驱动    │ WHO_AM_I=0x68 打印 + cat in_accel_z_raw 稳定 + hrtimer    │ 主体      │
  │ 章    │                                    │ 触发流式                                                  │           │
  ├───────┼────────────────────────────────────┼───────────────────────────────────────────────────────────┼───────────┤
  │ 第 5  │ 对照验收                           │ 和官方驱动 sysfs 逐项对比（§5.1 有差异清单）              │ 收尾      │
  │ 章    │                                    │                                                           │           │
  └───────┴────────────────────────────────────┴───────────────────────────────────────────────────────────┴───────────┘

  第 3 章 hello 看着“跟 IMU 无关”，别跳——insmod/vermagic/file_operations 的手感全在它身上，第 4
  章出问题时你就知道这套肌肉记忆多值钱。

  指南写完之后，世界多了三张牌（你的优势）

  1. INT 已经接了——第 4 章当年按“线没接”设计的 hrtimer 触发，你跑通后可以加进阶：自己 request_irq 接真门铃，把
     /proc/interrupts 的每秒 +500 变成自己驱动挣来的
  2. PWR_MGMT_2 教训带进 probe——你自己的驱动 probe 里也显式写 0x6C=0x00 开全轴，官方驱动拉闸事故的镜像防御
  3. 桥接白嫖——扫描元素声明成 be:s16/16>>0×6、开同样 6 个通道，样本布局就和官方驱动一致（24B），板上 iio_udp_bridge
     零改动直接喂你的驱动 → cube_view 照常渲染


## 7. 排错速查（错误信息 → 根因 → 处理）

| 症状                                                             | 根因                                                                                                       | 处理                                                                                          |
| ---------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------- |
| `new_device` 后 `Could not find IRQ 0`，probe -22            | 本内核驱动强制中断，new_device 传不了                                                                      | 删残留(`delete_device`)，走 overlay（§2.2）                                                |
| `new_device` 报 `Device or resource busy`                    | 上次失败的 client 残留总线                                                                                 | `echo 0x68 \| sudo tee .../i2c-1/delete_device`                                              |
| start_iio.sh 改 scale 报 `Device or resource busy`             | buffer 还开着（上次没 stop）                                                                               | 新版脚本自会清场；手动：`echo 0 \| sudo tee buffer/enable`                                   |
| dmesg 偶发 `failed to ack interrupt`（本板实测 10h/35 条）     | 门铃线偶发假边沿：GPIO 捕捉到下降沿，驱动对质 INT_STATUS 发现芯片"没喊"——接触微抖/干扰毛刺               | 数据流正常即无害（本板假响占比~百万分之二）；若每秒数条+计数异常，重插 INT 线/剪短/远离电源线 |
| `delete_device` 报 `No such file or directory`（文件明明在） | 只删 new_device 挂的 client（名单制）；overlay 挂的不在名单 → 写操作返回 ENOENT，"查无此客"非"查无此文件" | 正常保护机制；回用户态走 §6 注释 dtoverlay 行 + 重启                                         |
| 用户态读数冻死（陀螺全 0、加计停格、温度正常）                   | 官方驱动断电残留：PWR_MGMT_2(0x6C)=0x3F 六轴全禁（温度无开关所以还动）                                     | 新 attitude.c 已自愈；其他程序接管前 `i2cset -y 1 0x68 0x6C 0x00`                           |
| `buffer/enable` 写 1 报 `Invalid argument`                   | 一个扫描通道都没开                                                                                         | 先开 `scan_elements/*_en`                                                                   |
| 桥接"卡死"无输出                                                 | buffer 没开 → 中断停 → read 永久阻塞                                                                     | 查总闸：`cat buffer/enable`；查中断计数                                                     |
| `cat /dev/iio:device0` Permission denied                       | 设备节点 root-only                                                                                         | 加 sudo                                                                                       |
| 流数据数值离谱(acc~6g)                                           | 按小端解析了大端样本                                                                                       | 按大端解 6×s16（§4.2）                                                                      |
| cube_view 校准永远"检测到运动"                                   | accel scale 没设 ±8g（静止重力算成 4g）                                                                   | 重跑 start_iio.sh（它已含清场+配置）                                                          |
| `start_iio.sh` 报找不到桥接                                    | 旧版脚本用 $HOME（sudo 下=/root）                                                                          | 已修为 SCRIPT_DIR 推导；更新板上脚本                                                          |

---

## 8. 文档地图（要原理/故事去哪找）

| 文档                                         | 讲什么                                                                             |
| -------------------------------------------- | ---------------------------------------------------------------------------------- |
| 本指南                                       | 操作手册：装、用、切、排错                                                         |
| `MPU6050官方IIO驱动接通报告_2026-10-27.md` | 全程实战记录：两条路线尝试、四坑复盘（IRQ/总闸/量程/字节序）、最终验证数据         |
| `设备树与内核驱动实验指南.md`              | 原理教学：DTB/overlay/驱动匹配/probe/字符设备/自写 IIO 驱动（第 4 章可自己写一个） |
| `从I2C到姿态数据全链路.md`                 | 芯片寄存器逐位详解（驱动在 probe 里帮你做的那五次写寄存器，写的是什么、为什么）    |

# 香橙派 5 Plus（RK3588）系统裁剪移植实验指南

> **📌 执行进度（2026-11-05 收盘）**
>
> | 节 | 内容 | 状态 |
> |---|---|---|
> | 阶段〇 | 侦察与备份 | ✅（11-03 完，PC 归档在 `/mnt/nvme01/rk3588_backup_1103/`）|
> | 2.1~2.4 | 基线编译/安装/共存 | ✅（5.10.160-mykrn，11-04/05）|
> | 2.4.5 | 6.18 基线加餐 | ✅（11-05，6.18.49-mykrn 全量上线，三外设+HDMI 全回）|
> | **2.6** | **localmodconfig 裁剪** | ✅ 裁完：`=m` 742→24、`=y` 1920→1824、版本 `-mykrn-cut1` |
> | **2.6 编译** | cut1 内核 | ✅ 21:41 完工零 Error，`modules_install` 完成（新目录 25 个 .ko） |
> | **2.7** | **换件+量化验收** | ✅ 11-06 换件成功，功能 100% 保持（见下方验收实测）|
> | **2.5** | **menuconfig 手工裁 + NPU 点亮（cut2）** | ✅ 11-06 下午：8 开关手工裁 + Docker 网络包 + rocket 三核点亮（实战坑见 §2.5 指针）|
>
> **cut1 验收实测（2026-11-06）**：`uname -r`=6.18.49-mykrn-cut1；23 模块全加载
> 零缺失；有线 .62 + WiFi .55 双在线；NVMe 挂载；HDMI 双口 bound（无屏=disconnected
> 属正常）；dmesg 零真爆点；启动 **5.565s(kernel) + 1m31.5s(userspace) = 1m37.1s**，
> 与未裁剪基线（1m36.7s）持平——**裁掉的都是本来就不加载的，省的是磁盘不是时间**：
> /lib/modules 336M→27M（−92%）、.ko 731→25、Image 恒 39M（=m 不占 Image）。
> 内存 used 474Mi（官方基线 406Mi，同量级）。PC 归档 `boot-cut1-20261106/`
> （Image md5 82cbb069…、config md5 f343b60b…）。回滚三档不变
> （§2.4 / PC 归档 / 整卡 dd）。NPU 决策：本轮关闭，下轮再议（见 §2.4.5）。
>
> **cut2 验收实测（2026-11-06 下午）**：`uname -r`=6.18.49-mykrn-cut2；**NPU 硬指标达成**
> ——`/dev/accel/accel0` 出现，rocket 三核（fdab/fdac/fdad0000）同版本 probe 成功
> （主线 rocket 路线；RKNN 量产路线仍待独立侦察）；lsmod 26（23 老 + rocket 等新面孔）；
> 双网卡 .62/.55、NVMe、iptables-legacy 通道（Docker 武装完毕）全在；dmesg 零真爆点；
> **启动 5.160s(kernel) + 1m31.7s = 1m36.8s**（kernel −0.4s；userspace 持平 = graphical
> 空转，无头化预期代价）；**Image 39M→34M（−5MB，−13%，三轮来第一次动到 Image 本体）**；
> `.ko` 25→34（NPU 三件 + 蓝牙 + USB 串口 ×4 + Docker 网络 =m 家族）；`=y` 1822→1639。
> SoC 31.5°C（风扇在岗）。HDMI 全家本轮退役（想接屏：`DRM_ROCKCHIP=y` 一轮重编即回）。
> PC 归档 `boot-cut2-20261106/`（Image md5 a50cd7cd…、config 2aad2e82…、defconfig c41b43ec…）。
> 回滚锚：`cd /boot && cp -a Image.618c.bak Image && sync && reboot`（cut1 锚，其模块目录未动）。
>
> **轨道⓪ 服务裁剪验收（2026-11-06 晚）**：1m36.8s 真凶落网——`serial-getty@ttyFIQ0`
> （vendor 2024-11-20 残留，等一个主线内核上不存在的设备，90s 超时 = userspace 大头的 91%）；
> 先关 6 个桌面服务**提速为 0**（blame 是并行噪音，不在关键链）。三刀生效：disable ttyFIQ0
> getty ＋ 6 桌面服务 ＋ `bootlogo=false`（splash 是 bootlogo 注入的；plymouth-quit-wait 为
> static 单元，disable 空操作）。**总账 1m36.8s→21.5s（kernel 5.109 + userspace 16.392，4.5×）**，
> 零卸包全可逆；内存 used 474Mi→247Mi。教学点：**blame ≠ 关键链，critical-chain 才是判官**。
> 剩余大头：plymouth-quit-wait 6.1s（可 mask）、NM 3.2s / ssh 2.6s / bluetooth 2.4s（真功能，留）。
> **下一步**：阶段② BusyBox rootfs；NPU 用户态（Mesa rocket 实验级生态）或 RKNN vendor
> 路线（librknnrt）→ 独立专项侦察。

> 目标硬件：Orange Pi 5 Plus（RK3588，4×Cortex-A76 + 4×Cortex-A55，16GB RAM）
> 板子地址：`ssh root@192.168.4.55`（WiFi 在用；串口调试口 1500000 8N1）
> 本指南 2026-11-01 落盘；板上事实均当日实测，外部事实标注核实日期
>
> **三板斧渐进路线**（每阶段独立可验收、可回滚，翻车随时退回上一站）：
>
> ```
> 阶段①            阶段②                阶段③
> 内核裁剪    →     最小根文件系统   →    Buildroot 整机镜像
> (换心脏)         (告别 Debian)        (量产形态,一条龙)
> 换内核不换系统    换根不换内核/U-Boot   U-Boot+内核+rootfs 全自己编
> ```
>
> 姊妹篇：`DOC/linuxKernal_cut.md`（树莓派 4B 内核裁剪指南）。裁剪三件套
> （Kconfig/.config/Kbuild）的原理讲解那边已写透，本指南只做速回顾不重复展开；
> 两板差异（启动链、/boot 文件系统、交叉 vs 原生编译）本身就是最好的教学素材，
> 见 §0.1 对照表。

---

## 0. 原理铺垫

### 0.1 两板对照：换了东家，规矩全变

| | 树莓派 4B（姊妹篇） | 香橙派 5 Plus（本篇） |
|---|---|---|
| SoC | BCM2711（A72×4） | RK3588（A76×4 + A55×4） |
| 谁先跑 | **GPU 固件**先启动再拉内核 | **BootROM → TPL/SPL → ATF → U-Boot** 标准四级链 |
| 启动配置 | `config.txt` + `cmdline.txt` | `armbianEnv.txt` + `boot.scr`（U-Boot 脚本） |
| /boot 分区 | FAT32（Windows 都能读） | **ext4，就在根分区里**（单分区布局） |
| 换内核动作 | 改 config.txt 的 kernel= 行 | 改 `/boot/Image` 软链接指向（见 §0.3） |
| 编译路线 | 被迫 PC 交叉编译（4 核 A72 + SD 卡太慢） | **板上原生编译完全可行**（见 §0.4） |
| 设备树 | overlay 由 GPU 固件拼接 | overlay 由 **U-Boot** 用 fdt 命令拼接 |
| 救命绳 | 串口 GPIO14/15 | **TTL 调试口 3 针**（RTC 座与 Type-C 供电口旁边），1500000 8N1 |

一句话总纲：**树莓派把引导逻辑藏进 GPU 固件（不透明但省心），RK3588 走的是
ARM 世界公开的标准启动链（每一级都能看、能改、能换）**——这正是"移植"实验
在 RK3588 上更有学习价值的原因。

### 0.2 RK3588 启动链详解（本指南的地基，后面所有阶段都往这张图上对号）

> 完整展开版（每级"干什么/原理/本板实证/弄坏会怎样"+ 损坏等级总表）见同目录
> `RK3588启动链逐级详解.md`；本节只留速览图。

```
上电
 │
 ▼ ①BootROM（芯片出厂焊死在 SoC 里，改不了）
 │   只会一件事：从 SD/eMMC/SPI 的第 64 扇区(32K 偏移)读"idblock"
 │   ——所以任何 RK3588 系统镜像的 U-Boot 都焊死在 32K 这个位置
 ▼ ②TPL + SPL（U-Boot 的前半段，裸机程序）
 │   TPL: DDR 内存初始化——RK3588 这块用的是瑞芯微闭源 blob(rkbin)
 │   SPL: 接着初始化其它基础硬件，然后去找下一级
 ▼ ③BL31 / ATF（ARM Trusted Firmware，江湖代号"固件保安"）
 │   常驻 EL3 特权级，内核起来后还活着，负责安全世界切换/休眠唤醒
 ▼ ④U-Boot proper（引导员）
 │   在 SD 分区里找剧本: 先试 extlinux/extlinux.conf(菜单式),
 │   Armbian 布局则是 boot.scr(剧本式,见 §0.3)
 ▼ ⑤内核 Image + 设备树 dtb + 内存盘 uInitrd
 │   U-Boot 把三件套摆进内存,喊一声 booti,内核接管
 ▼ ⑥内核起来,按 rootdev= 挂根分区,起 systemd(或我们阶段②的 /init)
```

**为什么阶段①②坚决不动 U-Boot**：①~④ 这四级里藏着闭源 blob 和安全固件，
弄坏了板子变砖（救砖要 MaskROM 模式 + 短接，麻烦）。阶段①②只动第 ⑤ 级
（内核）和第 ⑥ 级（根文件系统），BootROM~U-Boot 原封不动——**SD 卡里
Armbian 的 U-Boot 永远在，最坏情况拔卡插 PC 就能改回来**。到阶段③用
Buildroot 在**另一张卡**上出整机镜像，才第一次亲手编排全链。

### 0.3 Armbian 的 /boot 结构与内核选择机制（板上实测解读）

本板 /boot 实况（2026-11-01）：

```
/boot
├── boot.cmd                ← 剧本源码(给人看的)
├── boot.scr                ← 剧本二进制(U-Boot 实际执行的,boot.cmd 编译产物)
├── armbianEnv.txt          ← 剧本的"用户设置页"——实验时改的就是它
├── Image        -> vmlinuz-6.1.115-vendor-rk35xx   ← 软链接!主角由它指定
├── uInitrd      -> uInitrd-6.1.115-vendor-rk35xx   ← 软链接!
├── vmlinuz-6.1.115-vendor-rk35xx   (46.5MB,版本化保留)
├── uInitrd-6.1.115-vendor-rk35xx
├── config-6.1.115-vendor-rk35xx    (构建时的 .config 存档)
├── System.map-6.1.115-vendor-rk35xx
├── initrd.img-6.1.115-vendor-rk35xx
└── dtb -> dtb-6.1.115-vendor-rk35xx
    └── rockchip/rk3588-orangepi-5-plus.dtb   (armbianEnv 的 fdtfile 指的就是它)
```

读 `boot.cmd` 源码（关键逻辑摘要，全文件在板上 `cat /boot/boot.cmd`）：

```bash
# 1. 读设置页进 U-Boot 环境变量(rootdev/console/verbosity/fdtfile/overlays...)
load ${devtype} ${devnum}:${distro_bootpart} ${load_addr} ${prefix}armbianEnv.txt
env import -t ${load_addr} ${filesize}

# 2. 拼内核命令行(注意 root= 就来自 armbianEnv.txt 的 rootdev!)
setenv bootargs "root=${rootdev} rootwait rootfstype=${rootfstype} \
    ${consoleargs} loglevel=${verbosity} ubootpart=${partuuid} ${extraargs} ..."

# 3. 三件套上桌——注意加载的是"不带版本号"的 Image / uInitrd
load ... ${ramdisk_addr_r} ${prefix}uInitrd
load ... ${kernel_addr_r} ${prefix}Image
load ... ${fdt_addr_r} ${prefix}dtb/${fdtfile}

# 4. 拼设备树 overlay(树莓派里这活是 GPU 固件干的,这里是 U-Boot 的 fdt 命令)
for overlay_file in ${overlays}; do ... fdt apply ${load_addr} ... done

# 5. 起跳
booti ${kernel_addr_r} ${ramdisk_addr_r} ${fdt_addr_r}
```

由此得出本指南最常用的三个操作原语：

| 想干什么 | 改哪里 | 回滚 |
|---|---|---|
| **换内核** | `/boot/Image`、`/boot/uInitrd` 软链接指向新版本化文件 | 软链接指回旧文件 |
| **换根文件系统**（阶段②） | `armbianEnv.txt` 的 `rootdev=UUID=...` | 改回原 UUID（原值：`0e0c462e-ab0e-4034-bd35-c09f42aebdd9`） |
| **加设备树 overlay** | `armbianEnv.txt` 的 `overlays=` 行 | 删掉该行 |

⚠️ 改了 `boot.cmd` 源码必须重编译成 boot.scr 才生效（本实验不需要改它）：
`mkimage -C none -A arm -T script -d /boot/boot.cmd /boot/boot.scr`

**和树莓派 config.txt 的本质区别**：那边是"固件读配置文件"；这边是
"U-Boot 执行一段类 shell 脚本"——boot.cmd 里可以写 if/for/echo，逻辑任意
复杂，这既是灵活也是坑（拼错一个 fdt 命令就起不来）。

### 0.4 裁剪三件套速回顾（详细版见姊妹篇 §0.2）

- `Kconfig` 声明配置项 → `make menuconfig` 看到的菜单
- `.config` 是你的选择结果：**y=编进镜像 / m=编译成.ko 模块 / n=不编译**
- `Makefile/Kbuild` 按 .config 决定哪些 .c 参与编译

判断口诀照旧：**根文件系统所在介质的驱动必须 y；要开发调试的驱动用 m；
确认没有的硬件 n 掉**。本板"根介质"是 SD 卡 + ext4（实测
`CONFIG_EXT4_FS=y`、`CONFIG_MMC_BLOCK=y` 都是 y，放心）。

### 0.5 板上原生编译的账（为什么这块板不用交叉编译）

| 资源 | 树莓派 4B | 香橙派 5 Plus |
|---|---|---|
| CPU | 4×A72 @1.5GHz | 4×A76 + 4×A55（A76 单核性能约为 A72 的 2 倍+） |
| 内存 | 2~8G | **16G**（-j8 敞开用，无 OOM 之忧） |
| 编译盘 | SD 卡（慢且写损） | **NVMe SSD 119G**（快，不伤 SD） |
| 板上工具链 | 无 | gcc 14.2 + make + dtc + mkimage + update-initramfs 全齐 |

附带一个冷知识：板上连 `aarch64-linux-gnu-gcc` 都有（Debian 的交叉包名，
在 aarch64 主机上其实就是原生编译器的别名）——说明 Armbian 自己也是在这类
机器上编出来的。`/proc/version` 实测当前内核就是 Armbian 用 gcc 14.2 编的，
**我们自编内核与官方内核同工具链同版本，排除工具链变量**。

编译目录定 `/mnt/nvme/kernel-build/`，磁盘预算 ~30G（源码 3G + 中间产物 5G+
+ ccache 可选）。全程 `ssh root@192.168.4.55` 操作，免去姊妹篇里"PC 交叉编译
+ rsync 同步"那一整章的复杂度。

---

## 1. 阶段〇：侦察与备份（必做，不可跳）

原理：裁剪是"做减法"，做减法前必须知道"现状是什么、官方认为需要什么"——
这两份答案卷存档后，后面每一步都有得对照。备份则是所有回滚方案的终极保险。

```bash
# ==== 基线四件套（存到 NVMe，别放 SD）====
mkdir -p /mnt/nvme/baseline-20261101 && cd /mnt/nvme/baseline-20261101

# ① 内核配置答案卷（本板 IKCONFIG 已开,实测 CONFIG_IKCONFIG=y）
zcat /proc/config.gz > baseline-config.txt
grep -cE '^CONFIG.*(=y|=m)' baseline-config.txt   # 实测 4742 项开启

# ② 模块答案卷（实测仅 28 个模块——这是后面 localmodconfig 的黄金输入）
lsmod > baseline-lsmod.txt

# ③ 启动时间基线（实测: kernel 3.505s + userspace 5.765s = 9.271s）
systemd-analyze > baseline-boottime.txt
systemd-analyze critical-chain >> baseline-boottime.txt 2>/dev/null

# ④ 软件包清单（实测 525 个包,阶段②"告别 Debian"后回看此数会有成就感）
dpkg --get-selections > baseline-packages.txt

# ==== 终极备份: SD 整卡镜像到 NVMe（约 60G,含 BootROM 能读的 U-Boot 区）====
# 原理: dd 从 0 扇区抄整卡,连分区表带 idblock 全在里面;砖了也能整卡写回
lsblk                          # 确认 SD 是 /dev/mmcblk1(实测),别抄错盘!
dd if=/dev/mmcblk1 of=/mnt/nvme/sd-backup-20261101.img bs=64M status=progress
# 校验(可选但强烈建议): 从备份读回 MD5 和在卡上算的比对
md5sum /mnt/nvme/sd-backup-20261101.img

# ==== 关键参数抄底（回滚时要用,写进笔记）====
cat /boot/armbianEnv.txt | tee armbianEnv-snapshot.txt
#   rootdev=UUID=0e0c462e-ab0e-4034-bd35-c09f42aebdd9   ← 原根,阶段②回滚值
#   fdtfile=rockchip/rk3588-orangepi-5-plus.dtb
#   overlay_prefix=rockchip-rk3588
blkid | tee blkid-snapshot.txt
```

> ✅ **Checkpoint 0**：baseline 四件套落盘 + SD 整卡镜像 md5 校验通过 +
> armbianEnv.txt 快照存档。没做这步，后面任何一步都不要开始。

---

## 2. 阶段①：内核裁剪（在 Armbian 上换自己编的内核）

思路（姊妹篇 §2 思想的迁移）：第一次**不裁任何东西**，用"板上正在跑的配置"
原样编一遍跑通全链路，确认构建→安装→启动→回滚四环节无恙；然后再做减法。
出问题时就能二分：是流程坏了还是裁坏了。

### 2.1 装编译依赖（一次性）

```bash
apt update
apt install -y git bc bison flex libssl-dev libncurses-dev \
    build-essential kmod cpio rsync ccache
ccache -M 10G    # 反复"改配置→重编"的体验分水岭,见姊妹篇 §1.4
# ⚠️ 装完≠生效: 裸 make 不会自动走 ccache,须在编译前激活(见 §2.3)
```

各包用途排错对照表见姊妹篇 §1.1（bison/flex 漏装时报错最难懂，先记住）。

### 2.2 源码获取

本板内核 `6.1.115-vendor-rk35xx` 出自 **Armbian 维护的 Rockchip vendor 内核
fork**：`github.com/armbian/linux-rockchip`（2026-11-01 核实分支表）：

| 分支 | 最后更新 | 说明 |
|---|---|---|
| rk-6.1-rkr7.2 | 2026-10 | 6.1 系最新（滚动安全更新） |
| **rk-6.1-rkr5.1** | 2026-09 | **与本板 6.1.115（2026-07-15 构建）同家族，实验首选** |
| rk-6.1-rkr6.1 | 2026-03 | 同系较早快照 |
| rk-6.12-rkr1 | 2026-10 | 6.12 系 vendor（进阶再碰） |

⚠️ **"-vendor-rk35xx" 后缀不来自源码树也不来自 .config**（实测
`/proc/config.gz` 里 `CONFIG_LOCALVERSION=""`），它是 Armbian 构建系统
`make LOCALVERSION=-vendor-rk35xx` 传进去的。我们自己编时设一个自己的
后缀（下节），uname -r 天然区分、模块目录天然隔离。

```bash
cd /mnt/nvme/kernel-build
# 浅克隆(约 300MB,10 分钟内);要 git log 溯源就去掉 --depth=1(全量 3.5G+)
git clone --depth=1 -b rk-6.1-rkr5.1 https://github.com/armbian/linux-rockchip.git linux
cd linux
git log --oneline -1 | tee ../source-commit.txt   # 记进笔记,复现的锚点
head -5 Makefile   # 确认 VERSION/PATCHLEVEL/SUBLEVEL;比 6.1.115 新也没关系,
                   # 同家族的安全更新,配置才是能不能启动的决定因素
# GitHub 慢/断时: gitee/gitcode 搜镜像或 git 走代理(姊妹篇 §1.3 方式三)
```

> 为什么不用 apt 装 linux-source：板上 apt 源里只有 Debian 主线内核源码包
> （6.12/6.16/6.17），**vendor 内核源码不在 apt 里**，git 是正路。

### 2.3 基线编译：用 `/proc/config.gz` 当 .config（不是 defconfig！）

```bash
cd /mnt/nvme/kernel-build/linux

# 核心: 拿"板上正在跑的配置"当起点——它被证明能在本板启动
zcat /proc/config.gz > .config

# 做减法前先做"版本号隔离": 后续 uname -r 显示 6.1.115-mykrn(或分支当时的子版本)
scripts/config --set-str LOCALVERSION "-mykrn"
# scripts/config 是内核自带的 .config 命令行编辑器,比 menuconfig 快
# (等价于 menuconfig 里 General setup -> Local version 填 -mykrn)

# 激活 ccache(装了不等于生效!): PATH 前置后 make 调用的 gcc 实为 ccache 包装器
export PATH=/usr/lib/ccache:$PATH
# (等价写法: make CC="ccache gcc" -j$(nproc) ...,二选一)
ccache -s    # 开编前记下零缓存基线,编完再看命中率

make -j$(nproc) Image modules dtbs    # 原生编译,不用 ARCH/CROSS_COMPILE
# 预期: -j8 下全量首次约 40~80 分钟(ccache 冷缓存);NVMe 上无 IO 瓶颈
# 之后每轮裁剪重编: 增量机制 + ccache 命中,几分钟级
# 验证 ccache 真在工作: ccache -s 看 cache hit rate(为 0% 就是没激活)
# 产物:
#   arch/arm64/boot/Image                        ← 内核本体(对照 /boot/Image 名字由来)
#   arch/arm64/boot/dts/rockchip/rk3588-orangepi-5-plus.dtb
#   *.ko 遍布各子目录(4742 项配置编出来的模块,安装步骤统一归置)
```

**为什么不用 defconfig**：vendor 内核树里的 rockchip defconfig 是"芯片原厂
评估板"的模板，和 Armbian 实际交付的配置差得远（实测 Armbian 配置 4742 项
开启）。用 `/proc/config.gz` 起步 = 拿"已在本板验证能启动"的答案卷，第一次
基线编译的启动风险降到最低。

#### 三步逐命令详解（每步在干什么、为什么必须）

**① `zcat /proc/config.gz > .config` —— 拿"正在跑的配置"当答案卷**

- `/proc/config.gz` 是什么：编译内核时若开了 `CONFIG_IKCONFIG=y`（本板实测
  已开），构建系统会把**完整 .config 打包塞进内核镜像**，运行时从 /proc
  暴露出来。"现在跑的这个内核用什么配置编的"——答案躺在板子自己身上，
  不用猜、不用找。
- `.config` 是什么：内核构建系统的"选择结果"清单，每行一个
  `CONFIG_XXX=y/m/n`。Kbuild 按它决定每个源文件是编进内核镜像、编成 .ko
  模块、还是干脆不编。
- 为什么用它起步：`/proc/config.gz` 是**已被证明能在本板启动**的配置——
  第一次编译就把启动风险降到最低（defconfig 差得远的原因见上）。

**② `scripts/config --set-str LOCALVERSION "-mykrn"` —— 版本号隔离**

- `scripts/config` 是内核源码树自带的 **.config 命令行编辑器**——一行命令
  改配置项，不用开 menuconfig 手点菜单。
- `LOCALVERSION` 是本地版本后缀，拼在版本号末尾：编译出的内核
  `uname -r` 显示 `5.10.160-mykrn`（现用官方卡）/ `6.1.115-mykrn`
  （Armbian 卡），而不是和官方一模一样的名字。
- **为什么必须隔离**：
  1. 内核模块装到 `/lib/modules/<uname -r>/` 下——版本不同目录就不同，
     **自编内核的模块和官方内核的模块永不互相污染**（万一裁坏了模块找不到，
     官方内核的照常工作）；
  2. `/boot` 里两套内核并排共存，切换/回滚一目了然；
  3. 重启验收指纹：uname 带 `-mykrn` = 跑的是我的，不带 = 还是官方的。

**③ `make -j8 Image modules dtbs` —— 真正开工，三个产物**

| 目标 | 产物 | 对应 /boot 里的什么 |
|---|---|---|
| `Image` | arm64 内核本体（未压缩镜像） | `/boot/Image`——boot.scr 加载的主角 |
| `modules` | 所有 `=m` 配置的 .ko 模块（散在各源码子目录） | §2.4① `modules_install` 统一归置到 `/lib/modules/$KVER/` |
| `dtbs` | 设备树二进制（dts → dtb，"硬件说明书"） | §2.4② 摆进 `/boot/dtb-$KVER/` |

- `-j8`：8 路并行编译，正好吃满 RK3588 4×A76+4×A55 的 8 核（`nproc` 实测 8）。
- **为什么 40~80 分钟**：3600~4800 项配置（Armbian 卡 4742 项 / 现用官方卡
  实测 3631 项）对应几千个 .c 文件，全量首编没有任何缓存可吃，这是整个实验
  **最慢的一次**。之后每轮裁剪重编，靠增量机制 + ccache（§2.1 装的就是为
  这一步之后准备），只要几分钟。

**这条流水线在实验里的位置**——先证明流程通，再做减法：

```
基线编译(本节)         →  安装(§2.4)             →  重启验收(Checkpoint 1a)  →  正式裁剪(§2.5/2.6)
什么都不裁,原样编一遍     模块上户口+三件套摆/boot    uname 带-mykrn?外设全活?     menuconfig做减法
证明"构建链路"本身是通的   摆文件不覆盖官方的          SSH/WiFi/SD/NVMe 全活?     (有ccache,每轮几分钟)
```

精髓：**先证明流程通，再做减法**。基线跑不通 = 编译/安装流程的问题；基线
通了、裁剪后挂了，才确定是"裁错了东西"——出了事能二分定位。

### 2.4 安装与多内核共存（软链接切换术）

> ⚠️ 本节是 Armbian 假设版（软链接术）。现用卡（Orange Pi 官方系统，/boot 为
> FAT32、Image/uInitrd 是实体文件）的**实际执行版**见同目录
> `阶段①安装执行方案_5.10.160-mykrn上机.md`——软链接术已全部改写为备份+替换术。

原理：§0.3 已讲——boot.scr 只认 `/boot/Image` 和 `/boot/uInitrd` 这两个
**不带版本号的名字**，而它们是软链接。所以安装新内核 = 摆好版本化文件 +
改软链接，旧内核文件原封不动躺着，回滚 = 软链接指回去。

```bash
KVER=$(make kernelversion)-mykrn     # 例如 6.1.115-mykrn,以实际输出为准

# ① 模块上户口(4742 项配置编出的模块,几万个文件,装到独立版本目录)
make modules_install
#   → /lib/modules/$KVER/  与官方 6.1.115-vendor-rk35xx 目录完全隔离
#   (这就是 LOCALVERSION 隔离的价值: 两个内核的模块永不互相污染)

# ② 内核三件套摆进 /boot(全部版本化命名,不覆盖任何官方文件)
cp arch/arm64/boot/Image                    /boot/vmlinuz-$KVER
cp System.map                               /boot/System.map-$KVER
cp .config                                  /boot/config-$KVER
cp arch/arm64/boot/dts/rockchip/rk3588-orangepi-5-plus.dtb /tmp/opi5p.dtb
mkdir -p /boot/dtb-$KVER/rockchip
cp /tmp/opi5p.dtb /boot/dtb-$KVER/rockchip/
# 说明: dtb 目录官方有整套(/boot/dtb -> dtb-6.1.115-vendor-rk35xx),
# 实验只需保证 armbianEnv 指向的 fdtfile 存在——两个方案:
#   方案 A(最稳): fdtfile 不动,继续用官方 dtb(内核兼容它,DT 是"硬件说明书",
#                与内核版本无需一一对应——本项目树莓派实验已验证此观点)
#   方案 B(学完整): /boot/dtb 软链接指向 dtb-$KVER(把官方整套 dtb 也拷过去)
# 基线阶段选 A,少一个变量

# ③ 生成 initramfs + u-boot 内存盘
update-initramfs -c -k $KVER
#   Armbian 的 update-initramfs 会同时产出 uInitrd-$KVER(mkimage 打包的
#   U-Boot 格式内存盘)——板上 /usr/bin/mkimage 实测在位

# ④ 切换主角(唯一有"风险"的两条命令,回滚也是改它们)
cd /boot
ln -sf vmlinuz-$KVER Image
ln -sf uInitrd-$KVER uInitrd
ls -la /boot/Image /boot/uInitrd    # 确认指向,顺手把旧指向抄进笔记

# ⑤ 重启验收
reboot
# 重连后:
uname -r          # 期望 6.1.115-mykrn(以实际 KVER 为准)
lsmod | head      # 模块正常加载(依赖 /lib/modules/$KVER)
systemd-analyze   # 对照基线 9.271s
```

**回滚**（新内核起不来或不对劲时）：

1. **能进系统**：`cd /boot && ln -sf vmlinuz-6.1.115-vendor-rk35xx Image &&
   ln -sf uInitrd-6.1.115-vendor-rk35xx uInitrd && reboot`
2. **起不来**：拔 SD 卡插 Linux PC（单分区 ext4，直接可写！这是本板布局的
   隐藏福利，树莓派那边要动 FAT 分区）：
   ```bash
   # PC 上(假设 SD 挂载在 /media/x32/rootfs):
   cd /media/x32/rootfs/boot
   ln -sf vmlinuz-6.1.115-vendor-rk35xx Image
   ln -sf uInitrd-6.1.115-vendor-rk35xx uInitrd
   ```
3. **终极手段**：阶段〇的整卡镜像 dd 写回。

> ✅ **Checkpoint 1a**：`uname -r` 显示 -mykrn 后缀；SSH/WiFi/SD/NVMe 全部
> 正常（WiFi 是当前唯一的入网通道，见 §2.5 必保留清单）；dmesg 无新增错误。
> **至此"构建→安装→启动→回滚"四环节全通，可以放心做减法了。**

### 2.4.5 加餐实录：基线换血 5.10 → 6.18.49（2026-11-05，计划外但极有价值）

原剧本是同版本基线编译，实操中直接把基线升级到了主线化换血树
`orange-pi-6.18-rk35xx`（6.18.49-mykrn），一天内翻车三次、改判两次、串口破案终结。
**§2.5/§2.6 裁剪实验从此跑在新基线上**。完整取证链见：

- 《6.18内核升级实验报告_2026-11-05.md》——口语化版：每个坑的 现象→原理→修法
- 《6.18内核首启失败复盘与修复_2026-11-05.md》——法医版：时间戳证据链 + 方法论 9 条

**给 §2.5/§2.6 带来的三个变化**（裁剪时必须知道）：

1. **必保留红线清单更新**（用血泪换的，裁剪时一个都不能碰）：
   PMIC 六件（MFD_RK8XX 系/REGULATOR_RK808/PINCTRL_RK805/CHARGER_RK817/
   PHY_ROCKCHIP_NANENG_COMBO_PHY）、`PCIE_ROCKCHIP_DW_HOST`、`R8169`、
   `ROCKCHIP_DW_HDMI_QP`、rtw89 家族。
   ⚠️ **NPU 当前未启用**（6.18 基线里 `DRM_ACCEL` 从未打开，主线 rocket 驱动
   `DRM_ACCEL_ROCKET` 不可达；硬件节点 `fdab0000.npu` 等为无驱动黑户；vendor
   RKNPU2 模块不在主线树）。要用时两条路：开 `DRM_ACCEL`+`DRM_ACCEL_ROCKET`
   配 Mesa rocket（实验级）；或树外编 rknpu.ko 配 RKNN SDK（成熟）。2026-11-05
   裁剪决策：下一轮再议。
2. **裁剪空间剧变**：6.18 基线装了 **731 个 .ko**（5.10 时代仅 28 个），localmodconfig
   的输入仍是 `lsmod`（当前加载清单，很小），可裁空间远超原剧本预期。
3. **方法学资产**：单变量换件、锚点体系、串口取证（`orangepi/tools/serial_capture.py`）、
   "按类扫雷"对账法——全部实战验证过，裁剪每轮照用。

另：升级中已把旧答案卷的三类雷全部修掉，当前板上 `.config` =
`orangepi/downloads/rk3588-current-6.18-mykrn.config`（修复版答案卷，含三补丁）。

### 2.5 正式裁剪：menuconfig 分区清单（RK3588 特化版）

> **✅ 2026-11-06 cut2 实战收官（验收全绿，Image 39M→34M）**。本节以下为纸面计划，
> **实际执行以 runbook 为准**：`阶段①§2.5执行方案_cut2手工裁剪+NPU点亮.md`。三个实战坑实录：
> ① vendor 陷阱——OrangePi 树把 BSP 面板 `panel-simple-dsi.o` 挂在主线 `DRM_PANEL_SIMPLE`
> 的 Makefile 行上，不裁它 = vmlinux 链接 `undefined reference to mipi_dsi_*`；
> ② 6.18 新增 iptables-legacy 总闸 `NETFILTER_XTABLES_LEGACY`（Debian 是 legacy 后端必须开，
> 不开则 NAT 全链被 olddefconfig 静默丢弃）；③ 红线清单曾有幽灵符号名 `8250_DW`/`PWM_FAN`
> ——真名 `SERIAL_8250_DW`（=y）/`SENSORS_PWM_FAN`（=m）一直在岗。红线更新：HDMI 全家退役、
> `DRM_ACCEL/DRM_ACCEL_ROCKET`（NPU）火线入列。

```bash
cd /mnt/nvme/kernel-build/linux
make menuconfig    # 操作速查: 方向键移动/Enter 进入/Y|M|N/反斜杠或/搜索/Esc Esc 返回
```

菜单逐区走法与通用判断口诀见姊妹篇 §3.2，这里只讲**本板特化**的部分。

**先看本板硬件实情（2026-11-01 实测 lsmod/PCI 树）——它和直觉很不一样**：

| 硬件 | 实测驱动 | 意外之处 |
|---|---|---|
| WiFi（RTL8852BE） | rtw89_8852be | ⚠️ **走 PCI 总线**（10EC:B852），且是**当前唯一的 SSH 通道**——裁掉 = 失联！ |
| 双 2.5G 网口（RTL8125） | r8169 | 也是 **PCI 设备**，不是 SoC 内置 GMAC（dwmac 未用） |
| NVMe SSD | nvme + pcie-rockchip | PCIe 控制器驱动必须保留，编译盘就在这 |
| GPU（Mali-G610） | panfrost | 无头实验可裁（见下） |
| 风扇 | pwm_fan | 裁了风扇不转，长编译会热——**保留** |
| 电源键 | rk805_pwrkey / adc_keys | RK808/RK805 PMIC 一族，电源管理链路，保留 |
| SD 卡 | dw_mmc-rockchip（builtin） | 根介质，必须 y（实测 MMC_BLOCK=y） |
| 串口 ttyS2 | 8250_dw（builtin） | 救命绳，保留 |

**必保留清单（menuconfig 里挨个搜）**：

```
PCI_NVME 8250_DW MMC_DW_ROCKCHIP MMC_BLOCK EXT4_FS(=y!) DEVTMPFS(=y)
PHY_ROCKCHIP_SNPS_PCIE3   # RK3588 PCIe3 PHY(NVMe 就挂在 combo phy 上)
RTW89 / RTW89_8852BE      # WiFi——SSH 生命线! 连带 CFG80211 MAC80211
R8169                     # 双 2.5G 网口(阶段②要靠它配网)
PWM_FAN MFD_RK808 ROCKCHIP_CPUINFO
SERIAL_8250_SERIAL_CORE_CONSOLE  # 串口 console
```

**大头裁剪区（本板实测安全可裁）**：

- **冷门网络协议栈**：Bluetooth 全家 / NFC / CAN / 6LOWPAN / ATM / DECnet /
  TIPC / RXRPC_DNS（保留 INET、INET6 可议——ssh 只需 v4，激进裁法 v6 也裁）
  ⚠️ 更新：板载蓝牙已于 2026-11-01 点亮（附录 §8），**要保蓝牙时此处不能裁**，
  需留 `BT_RTL` / `BT_HCIUART` / `SERIAL_DEV_BUS` / `RFKILL`，清单见 §8.6
- **冷门文件系统**：XFS / F2FS / JFS / NFS / CIFS / UDF / squashfs 可议
  （initramfs 工具会用到部分，保守起见留 squashfs）；**btrfs 实测在 lsmod 里
  有**（Armbian 的日志/hooks 拉起来的），实验系统根本不是 btrfs——可裁
- **无用外设家族**：MediaStack（DVB/模拟电视）、Infiniband、各类 touchscreen /
  panel / 背光、IIO 传感器全家（本阶段不接 IMU）、Staging 大半
- **GPU/显示（有条件裁）**：无头（headless）实验可裁 panfrost + rockchip DRM
  全家；但接 HDMI 桌面用就要留。**本实验走 SSH，裁**——省内存且缩小攻击面。
  注意连带 firmware（linux-firmware 包是 rootfs 侧的事，内核侧是 DRM 驱动）
- **声音**：无音频需求整树裁掉（SND 全家）
- **虚拟化/容器**：不跑 docker/K8s 就裁 KVM、VHOST、container 相关 cgroup
  之外的（armbianEnv 里 docker_optimizations 相关的 cgroup 参数保留 cgroup 支持）
- **NPU（RKNN）**：vendor 内核的 NPU 驱动(rga/rknn)不用就裁——它依赖 uio
  （实测 lsmod 有 uio_pdrv_genirq，多半就是它拉的）

### 2.6 数据驱动裁剪法：localmodconfig

28 个模块的 lsmod 是黄金输入（本板比树莓派干净得多——Armbian 最小安装）：

```bash
cd /mnt/nvme/kernel-build/linux
make localmodconfig LSMOD=/mnt/nvme/baseline-20261101/baseline-lsmod.txt
# 原理: 脚本把"当前没加载的模块"全部改 n,正加载的保留 m
# 坑(姊妹篇 §3.3 同款): 未加载 ≠ 永远不用! localmodconfig 之后必进
# menuconfig 补回"偶尔要用"的:
#   - USB 串口(ch341/ftdi_sio/cp210x)——接调试外设用
#   - USB 存储栈(uas/usb-storage)——U 盘拷文件
#   - 文件系统: vfat(UEFI/优盘), squashfs(initramfs 工具链)
#   - 可加载模块支持本身(CONFIG_MODULES)别被裁没
make savedefconfig    # 裁剪成果浓缩成精简 defconfig,永久保存换版本迁移用
cp defconfig ../mykrn-minimal.defconfig
```

### 2.7 编译、安装、量化验收

流程与 §2.3~2.4 完全相同（重编 → modules_install → cp 三件套 →
update-initramfs → 改软链接 → reboot）。量化账本（前后各记一次）：

```bash
ls -lh arch/arm64/boot/Image                        # 基线对照: 官方 vmlinuz 46.5MB
find . -name '*.ko' | wc -l                         # 模块数
du -sh /lib/modules/$(make kernelversion)-mykrn/    # 模块总体积
systemd-analyze                                    # 基线对照: 9.271s(kernel 3.505s)
free -m                                            # 内存占用对照
diff <(grep -E '^CONFIG' /mnt/nvme/baseline-20261101/baseline-config.txt) \
     <(grep -E '^CONFIG' .config) | grep '<' | wc -l   # 裁掉的配置项数
```

> ✅ **Checkpoint 1b**：裁剪内核下 SSH/WiFi/SD/NVMe/风扇全正常，dmesg 无新增
> err，账本四数字（镜像/模块数/模块体积/启动时间）已记入附录模板。

### 2.8 常见翻车速查（按启动链定位）

| 症状 | 真相 | 修复 |
|---|---|---|
| kernel panic: VFS unable to mount root fs | 根介质驱动被裁或成 m（ext4 / dw_mmc / PCIe 若 root 在 NVMe） | 对应项设 y 重编 |
| 重启后失联（SSH 不通） | **rtw89 WiFi 被裁**（最高频事故——它是唯一入网通道） | 拔 SD 插 PC 改软链接回滚；修复后给有线口接根网线做第二通道 |
| 起来但 lsmod 空、modprobe 报 format 错 | 模块没装或 KVER 不一致（版本目录与 uname -r 对不上） | 重跑 modules_install，核对 `uname -r` 与 /lib/modules 目录名 |
| 风扇狂转或不动 | pwm_fan / PWM 裁掉了 | 保留 PWM_FAN |
| 串口乱码 | 波特率不对 | 本板专用 1500000 8N1（不是常见的 115200） |
| 改了配置行为没变 | 忘了 modules_install，或软链接没切 | 按 §2.4 ④ 重走；`ls -la /boot/Image` 核对指向 |

---

## 3. 阶段②：最小根文件系统（BusyBox，告别 Debian）

阶段①结束时：内核是我们的，但 rootfs 还是 525 个包的 Debian。本阶段换掉它——
用一个静态编译的 BusyBox 当全部用户态，理解"内核起来之后世界从哪开始"。

### 3.1 原理：一个能启动的 rootfs 最少要什么

内核挂载根分区后干的最后一件大事：找第一个用户态程序并 exec 它——
默认依次试 `/sbin/init`、`/etc/init`、`/bin/init`、`/bin/sh`（都找不到就
panic）。所以 rootfs 的最小构成是：

```
/ (任意块设备上的 ext4)
├── init 或 sbin/init      ← 第一个程序(BusyBox 一个就够,它内含 init+sh+300+命令)
├── devtmpfs 挂载点 /dev    ← 实测 CONFIG_DEVTMPFS_MOUNT=y: 内核会自动挂,
│                              且自动创建 /dev/console —— 连 /dev 都不用手建
├── proc / sys             ← 内核的显微镜(有它 ps/mount 才有数据)
├── etc/
│   ├── inittab            ← init 的剧本(::sysinit 跑 rcS, ::respawn 起控制台)
│   └── init.d/rcS         ← 开机脚本(mount -a 等)
└── bin sbin usr/bin ...   ← BusyBox 的符号链接群(sh ls mount ip ...)
```

**静态 vs 动态链接**：BusyBox 选 `CONFIG_STATIC=y` 静态编译，把 libc 直接打
进二进制——rootfs 不用拷 `/lib/aarch64-linux-gnu/libc.so.6` 等一串库，
也免去 ld.so 路径问题。体积大一两 MB，实验价值上完胜。

### 3.2 编译 BusyBox（板上原生）

```bash
cd /mnt/nvme/kernel-build
apt install -y libncurses-dev   # menuconfig 用
wget https://busybox.net/downloads/busybox-1.37.0.tar.bz2   # 版本以 busybox.net 首页为准
tar xf busybox-1.37.0.tar.bz2 && cd busybox-1.37.0
make defconfig
make menuconfig
    # Settings -> Build static binary (no shared libs)  ← 勾上(CONFIG_STATIC)
    # 其余全默认(BusyBox 默认配置就很全,ls/ip/vi/mount 都有)
make -j$(nproc)
./busybox ls        # 本地冒烟: 直接能跑
ldd busybox         # 期望输出 "not a dynamic executable" = 静态确认
```

### 3.3 搭目录树

```bash
ROOT=/mnt/nvme/busybox-root
mkdir -p $ROOT/{bin,sbin,etc/init.d,proc,sys,dev,root,tmp,mnt}
make CONFIG_PREFIX=$ROOT install
#   → $ROOT/bin/ 下 300+ 命令符号链接全指 busybox

cat > $ROOT/etc/inittab <<'EOF'
# 格式: <id>:<runlevel>:<action>:<process>
::sysinit:/etc/init.d/rcS
::respawn:/bin/sh            # 控制台直接给 shell(串口/默认 console)
::ctrlaltdel:/sbin/reboot
::shutdown:/bin/umount -a -r
EOF

cat > $ROOT/etc/init.d/rcS <<'EOF'
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null   # 内核已自动挂,失败不碍事
mount -o remount,rw /
hostname busybox-lab
echo "=== rcS done, welcome to minimal root ==="
EOF
chmod +x $ROOT/etc/init.d/rcS

cat > $ROOT/etc/fstab <<'EOF'
proc    /proc   proc    defaults 0 0
sysfs   /sys    sysfs   defaults 0 0
EOF
# 注: fstab 供 mount -a 用;rcS 里已手挂,双保险不冲突

# 冒烟(在 Armbian 里用 chroot 试跑,不动真启动):
chroot $ROOT /bin/sh -c "ls / && echo chroot-ok"
```

### 3.4 试验根切换术（Armbian 的隐藏福利）

原理回看 §0.3：`boot.cmd` 把 `root=${rootdev}` 拼进内核命令行，而 rootdev
写在**人畜无害的 armbianEnv.txt** 里。所以：**U-Boot 不动、SD 上的 Armbian
内核不动，只改一行 rootdev，就能把任意块设备立为根**——这是选 Armbian 做
底座做本实验的核心红利。

试验根放哪：推荐 **U 盘**（零风险，不碰现有盘）。进阶选项：NVMe 尾部缩容
分新区（`resize2fs` 在线缩不了，得 umount 后离线缩，操作多一步、有数据
风险，做之前先把 NVMe 重要数据腾走）。

```bash
# ==== 以 U 盘为例(假设 /dev/sda,插上后 lsblk 确认!)====
mkfs.ext4 -L busyroot /dev/sda1
mount /dev/sda1 /mnt && \
    cp -a /mnt/nvme/busybox-root/. /mnt/ && umount /mnt

BLKID=$(blkid -s UUID -o value /dev/sda1)
echo $BLKID | tee /mnt/nvme/baseline-20261101/busyroot-uuid.txt   # 抄底

# 备好回滚帖(先写好再改,防止新根里没有 vi):
cp /boot/armbianEnv.txt /boot/armbianEnv.txt.bak-$(date +%m%d)

# 切根(就这一行是"手术"):
sed -i "s/^rootdev=.*/rootdev=UUID=$BLKID/" /boot/armbianEnv.txt
cat /boot/armbianEnv.txt    # 亲眼确认 rootdev 已变
reboot
```

⚠️ **一个前提要核对**：试验根若在 U 盘，内核命令行已有 `rootwait`（实测在），
等 USB 设备就绪再挂根，没问题。若用 NVMe 分区同理。

**回滚**（三条路，层层递进）：

1. 新根能进 shell：`mount /dev/mmcblk1p1 /mnt &&
   sed -i 's/^rootdev=.*/rootdev=UUID=0e0c462e-ab0e-4034-bd35-c09f42aebdd9/' /mnt/boot/armbianEnv.txt && reboot`
   （原 UUID 在阶段〇抄底里；BusyBox 的 sed/vi/mount 都有，够用）
2. 新根起不来：拔 SD 插 PC 改 armbianEnv.txt（或直接用备份文件覆盖）
3. 串口线（1500000）+ U-Boot 交互：开机倒计时期间按键打断 autoboot，手动
   `setenv rootdev UUID=0e0c...; boot` 救场——剧本的所有变量都能现场改

### 3.5 验收

```bash
# 串口或接显示器键盘进入 shell 后:
uname -a          # 自编内核 -mykrn + 手搭根,双自制
cat /proc/mounts  # proc/sys/devtmpfs 全挂上
ps                # 全系统就 init + sh + ps 三四个进程
free -m           # 对照 Armbian 基线 406Mi used——预计 <20Mi
# 手动配网(如果阶段①保留了 r8169,插根网线):
ip link set eth0 up && ip addr add 192.168.4.60/24 dev eth0 && ip route add default via 192.168.4.1
# 想要 ssh: BusyBox 自带 telnetd 最省事(inittab 加 ::respawn:/usr/sbin/telnetd -l /bin/sh)
```

> ✅ **Checkpoint 2**：自制内核 + BusyBox 根，开机数秒进 shell；`free -m`
> 内存占用记录在案；**并能在一分钟内切回 Armbian**（§3.4 回滚路径 1 或 2
> 亲手演练一遍再继续）。

---

## 4. 阶段③：Buildroot 整机镜像（量产形态）

### 4.1 原理：从手工作坊到流水线

前两阶段手工走通了链条的每环（这是不可跳的学习价值），但每次出成品都要
人工重复几十步。Buildroot 把"工具链→U-Boot→ATF→内核→BusyBox/包→镜像打包"
整条链自动化：**一条 `make orangepi_5_plus_defconfig && make` 出一张可直接
dd 的 sdcard.img**。它的配置体系与内核 Kconfig 同宗（同样是 menuconfig），
概念可以全部平移。

为什么这一步回到 **PC 交叉编译**是标准姿势：Buildroot 从零构建整套系统，
大量 host 工具按"x86 开发机"假设设计；它自带全自动交叉工具链构建（连
gcc 都是它编的），这正是"发布镜像可复现"的工业要求。板上原生跑 Buildroot
理论可行但非坦途，不折腾。

### 4.2 官方板级支持盘点（2026-11-01 核实 Buildroot master）

好消息：**Buildroot 主线已有 orangepi_5_plus_defconfig**（`configs/` 目录），
配套 `board/orangepi/orangepi-5-plus/` 完整板级目录。官方配置的拼图：

| 部件 | 官方选型 | 对应 §0.2 启动链哪一级 |
|---|---|---|
| U-Boot | **v2024.10**，board defconfig = `orangepi-5-plus-rk3588` | ④引导员 |
| ATF | v2.12，platform=rk3588，产物 bl31.elf | ③固件保安 |
| **rkbin**（DDR blob） | `rk35/rk3588_ddr_lp4_2112MHz_lp5_2400MHz_v1.18.bin` | ②TPL：内存初始化的家传秘方（瑞芯微闭源） |
| 内核 | **主线 6.12.4**，DTS 用内核树内 `rockchip/rk3588-orangepi-5-plus` | ⑤ |
| rootfs | ext4 512M，BusyBox 系 | ⑥ |
| 引导方式 | **extlinux.conf**（不是 Armbian 的 boot.scr） | ④的剧本换成菜单 |
| 固件包 | linux-firmware 的 RTL8169 网卡固件 + Mali CSF(panthor) GPU 固件 | 用户态补丁 |
| 串口 | getty 在 **ttyS2**（与 Armbian 同款救命绳） | — |

镜像布局（`genimage.cfg` 实文）：GPT 分区表；**u-boot-rockchip.bin 放 32K
偏移且不占分区表项**（正是 §0.2 讲的 BootROM 第 64 扇区铁律！）；16M 处
64K 的 uboot-env 分区；随后 rootfs。

`extlinux.conf` 全文（U-Boot 的"菜单式剧本"，与 boot.scr 的"脚本式剧本"
对照着看）：

```
label OrangePi 5 Plus Linux
  kernel /boot/Image
  devicetreedir /boot
  append root=PARTLABEL=rootfs earlycon rootwait panic=10
```

主线内核的现实（官方 readme 原话转述）：6.12.x 已覆盖基础外设（网络/USB/
PCIe/eMMC/I2C/SPI/PWM/音频），**GPU 显示/多媒体编解码/摄像头仍在路上**——
和 vendor 内核的全功能是互补关系。这正好呼应本项目一贯的对照学习法：
vendor=功能全，mainline=架构纯。

### 4.3 跑通官方配置（PC 上）

```bash
# PC (x86_64 Linux) 上:
sudo apt install -y build-essential git cpio unzip rsync bc libncurses-dev
git clone --depth=1 https://gitlab.buildroot.net/buildroot/buildroot.git
cd buildroot
make orangepi_5_plus_defconfig
make -j$(nproc)        # 首次约 30~60 分钟;此后改包重编只做增量

# 产物: output/images/sdcard.img
# 烧到【备用 SD 卡】(原卡不动!):
lsblk                                    # 认准备用卡设备名,别写错
sudo dd if=output/images/sdcard.img of=/dev/sdX status=progress && sync
# 板子换插这张卡上电;串口 1500000 8N1(TTL 3 针在 RTC 座与 Type-C 供电口旁)
```

> ✅ **Checkpoint 3a**：官方 Buildroot 镜像在本板从串口进到 shell。
> **BootROM→TPL→ATF→U-Boot→内核→BusyBox 六级全是"这张卡上我们编的"**——
> 与阶段①②"借用 Armbian 的前四级"对照，这才叫完整闭环。

### 4.4 移植个性化：收编前两阶段的成果（真正的"移植"动作）

官方配置是"泛用最小"，把前两阶段的手艺收编进来才是移植：

```bash
make menuconfig     # Buildroot 的 menuconfig,概念同内核
```

| 前两阶段的成果 | 在 Buildroot 里收编 | 配置路径 |
|---|---|---|
| 阶段①裁剪 defconfig（`mykrn-minimal.defconfig`） | 替换官方"arch 默认配置+fragment"方案 | Kernel -> Custom config file（或继续用 config fragment 文件，`BR2_LINUX_KERNEL_CONFIG_FRAGMENT_FILES`） |
| 阶段②的 rcS/inittab/目录树定制 | overlay 目录整树覆盖 | `BR2_ROOTFS_OVERLAY="../br-overlay/"`（etc/inittab、etc/init.d/rcS 放进去） |
| 需要 WiFi（官方配置只有有线） | 选 rtw89 + 固件 | Kernel config 加 `RTW89_8852BE=m` + `BR2_PACKAGE_LINUX_FIRMWARE_RTW88`（Buildroot 2024.10+ 里有 rtw89 固件包，核实日期 2026-11-01，以你的 Buildroot 版本 menuconfig 搜 "rtw" 为准） |
| 主线内核换 vendor 内核 | 换源与版本 | `BR2_LINUX_KERNEL_CUSTOM_GIT`（armbian/linux-rockchip rk-6.1-rkr5.1）+ 自带 DT——⚠️ vendor DTS 在内核树里的路径与主线不同，此路工作量不小，作为毕业课题 |

外部 overlay 的最小结构（Buildroot 推荐"不弄脏源码树"的方式）：

```
br-overlay/
└── etc/
    ├── inittab
    └── init.d/rcS
```

### 4.5 终验

三张卡（或三个启动位置）对照开机到 shell 的时间与内存，填进 §5 总账本。
U-Boot 里按任意键打断 autoboot 可以看/改 extlinux 菜单——救场姿势与
Armbian 的 boot.scr 一致，只是"剧本"换成了"菜单"。

> ✅ **Checkpoint 3b**：个性化 sdcard.img 启动，含自裁剪内核 + 自制 rootfs
> 定制，三阶段成果归一。

---

## 5. 总验收账本（三阶段量化对比）

| 指标 | 基线 Armbian | 阶段① 裁剪内核 | 阶段② +BusyBox 根 | 阶段③ Buildroot 整机 |
|---|---|---|---|---|
| 内核来源 | Armbian 官方 | 自编 -mykrn（cut2） | 同① | 自编（Buildroot 线） |
| rootfs | Debian 525 包 | Debian 525 包 | BusyBox（~5MB） | Buildroot 根 |
| vmlinuz 大小 | 46.5MB | **34M**（cut2 实砍 −5MB；cut1 前两轮恒 39M——=m 不占 Image，cut2 手工裁 =y 才动本体） | — | |
| 模块数 / 体积 | 28 个（lsmod）/ 官方目录 | lsmod cut1 23→cut2 **26**（+rocket NPU）；.ko 731→25→**34**（NPU 三件+蓝牙+USB 串口+Docker 网络）；目录 336M→27M | ~0 | |
| 开机到 shell | 9.271s（kernel 3.505 + user 5.765） | 1m37.1s（cut1）→ cut2 1m36.8s（kernel 5.160，−0.4s）→ **轨道⓪ 三刀后 21.5s（kernel 5.109 + userspace 16.392，4.5×）**——真凶=`serial-getty@ttyFIQ0` 90s 超时（vendor 残留）＋桌面服务全是并行噪音；阶段② BusyBox 目标 <15s | | |
| NPU | 无（vendor 驱动未加载） | **✅ cut2 点亮：/dev/accel/accel0 + rocket 三核 probe**（主线路线；RKNN 量产另案） | — | |
| 内存 used | 406Mi | 474Mi → 轨道⓪后 **247Mi**（服务裁剪副产品） | 目标 <20Mi | |
| U-Boot/ATF | Armbian 借用 | 借用 | 借用 | **自制** |

（空白处实验时填——这就是实验报告的核心数据。2026-11-06 已回填阶段①列至 cut2 终态；cut1 前值见执行进度横幅。）

## 6. 排错速查（按启动链分层定位）

串口（TTL 3 针，1500000 8N1）是最后的救命绳：屏幕黑≠死了，串口看得见一切。

| 卡在哪层 | 症状 | 判读 |
|---|---|---|
| ①BootROM | 换卡也不亮、串口全无输出 | 卡的 32K 偏移处没有合法 idblock（dd 没写对盘/镜像坏） |
| ②TPL/SPL | 串口有 RK3588 DDR 初始化几行就停 | DDR blob 与板不符（别人的镜像）；Buildroot 官方配置已配对 |
| ③ATF | `NOTICE:  BL31:` 后停 | bl31 问题，罕见；重做 Buildroot |
| ④U-Boot | 停在 `Hit any key to stop autoboot` 或 `no valid device tree` | 剧本/菜单找不到：extlinux.conf、boot.scr、dtb 路径错 |
| ⑤内核 | `Starting kernel...` 后无输出 | 内核或 dtb 坏：Image 格式（要 arm64 裸 Image 不是 zImage）、dtb 不匹配、console= 参数没给 ttyS2 |
| ⑥挂根 | panic: VFS unable to mount root | rootdev/PARTLABEL 不对，或根介质驱动不在内核里（见 §2.8） |
| systemd 起 | 卡 "A start job is running" | Debian 系问题（fsck/网络等待）；阶段②③无 systemd 不适用 |

---

## 7. 参考与进阶

- 姊妹篇：`../../DOC/linuxKernal_cut.md`（树莓派 4B 内核裁剪，Kconfig 原理详解）
- Armbian vendor 内核源：https://github.com/armbian/linux-rockchip（分支表见 §2.2）
- Buildroot Orange Pi 5 Plus 官方板级目录：`configs/orangepi_5_plus_defconfig`
  + `board/orangepi/orangepi-5-plus/`（2026-11-01 核实在 master）
- 主线 U-Boot defconfig：`orangepi-5-plus-rk3588`（v2024.01 起支持）
- RK3588 主线硬件使能状态跟踪（Collabora）：
  https://gitlab.collabora.com/hardware-enablement/rockchip-3588/notes-for-rockchip-3588/
- U-Boot Rockchip 板文档：https://docs.u-boot.org/en/latest/board/rockchip/rockchip.html

进阶方向（完成三阶段后）：
- 主线内核 + vendor 内核在同一 Buildroot 里双内核对照（呼应本项目树莓派
  "官方 vs 自写驱动"的对照学习法）
- 把树莓派项目的 MPU-6050 IIO 驱动（`raspberryPi/kernel_lab/mpu6050_lab.c`）
  移植到这块板（RK3588 I2C 控制器换 dw_mci 家族——DT overlay 机制两边通用）
- Yocto（另一条量产路线，更重但更工业）；KGDB/ftrace 调试（姊妹篇 §5）
- 启动时间极限挑战：initcall_debug 逐项排查（姊妹篇 §5 同款方法）

## 8. 实战附录：点亮板载蓝牙（RTL8852BE-UART，2026-11-01 全程实录）

> 这是裁剪三板斧之外的一次实战加餐，也是**树莓派项目 DT overlay 手艺在新板的
> 第一次复用**——overlay 编译、`__symbols__` 跨树引用、改一行配置回滚，手法
> 完全同源；差别只在"拼接人"从树莓派 GPU 固件换成了 U-Boot 的 `fdt apply`
> （§0.3 读 boot.cmd 时已见过 `user_overlays` 的拼接代码路径）。
> 源码落盘：`../overlay/bt8852.dts`（板上成品在 `/boot/overlay-user/bt8852.dtbo`）。

### 8.1 背景：硬件有，软件断在哪

板上 M.2 E-key 二合一模块 RTL8852BE：WiFi 部分在 PCI 上正常跑（就是 SSH 通道），
蓝牙部分按 Rockchip 设计接在 `serial@feb90000`。排查时的三处断点：

| 检查项 | 现象 | 含义 |
|---|---|---|
| `/sys/class/bluetooth` | 空 | 无 HCI 控制器 |
| `serial@feb90000` | `status = "disabled"` | BT 的 UART 门没开 |
| `wireless-bluetooth` 节点 | `status = "okay"` 但只是 vendor `bluetooth-platdata` | 是 rfkill-bt 的电源管理户口，**不是** HCI 数据通道 |

固件惊喜：`/lib/firmware/rtl_bt/rtl8852bs_fw.bin`、`rtl8852bu_fw.bin` 等
装 WiFi 固件时已连带躺好。内核侧 `CONFIG_BT_HCIUART=m`（含 H5 协议 + RTL
支持）、`btrtl` 都在。**所以全部缺口只在设备树 + 用户态（bluez 没装）。**

### 8.2 选型：四条路里的 A

| | A overlay+serdev ✅ | B overlay+用户态attach | C 改源码 DTB | D USB dongle |
|---|---|---|---|---|
| 原理 | overlay 挂 bluetooth 子节点，内核 hci_h5 全自动（probe→btrtl 取固件→hci0） | overlay 只开 UART，用户态 hciattach 喂固件 | 直接改 vendor dts 源码重编 dtbs | 另买适配器，btusb 免配置 |
| 额外工具 | 无 | hciattach/rtk_hciattach | 需内核源码树 | 无 |
| 回滚 | 删 `user_overlays=` 一行 | 同左 + 停服务 | 重装旧 DTB | 拔掉 |

选 A 的理由：动作最少、零工具编译、回滚最干净。唯一赌点 = compatible
匹配串（见 §8.5 子弹三，赌了但赢了——靠借壳）。

### 8.3 操作流水（可复现）

```bash
# ① 编译 overlay（板上 dtc 自带；不用 #include 头文件,极性用裸数字 0=高有效）
#    源码见 ../overlay/bt8852.dts, 全文含注释
scp overlay/bt8852.dts root@192.168.4.55:/root/
ssh root@192.168.4.55
dtc -@ -I dts -O dtb -o bt8852.dtbo /root/bt8852.dts

# ② 摆进 Armbian 用户 overlay 位（boot.cmd 的 user_overlays 拼接路径）
mkdir -p /boot/overlay-user
cp bt8852.dtbo /boot/overlay-user/

# ③ 开关（armbianEnv.txt 加一行）
cp /boot/armbianEnv.txt /boot/armbianEnv.txt.bak-bt$(date +%m%d)   # 回滚备份
echo "user_overlays=bt8852" >> /boot/armbianEnv.txt

# ④ 用户态
apt install -y bluez rfkill

# ⑤ 重启验证
reboot
hcitool dev                    # 期望: hci0 + MAC 地址
hciconfig hci0 up && hciconfig hci0
rfkill list                    # hci0 不被 block
手机开"可被发现" → hcitool scan   # 能扫到手机 = 射频链路终验
```

### 8.4 成功指纹（板上实测 dmesg 时间线）

```
[20.34] Bluetooth: hci0: RTL: examining ... lmp_subver=8852     ← 芯片自报家门
[20.34] Bluetooth: hci0: RTL: rom_version status=0 version=1
[20.34] Bluetooth: hci0: RTL: loading rtl_bt/rtl8852bu_fw.bin    ← btrtl 按 IC 挑的固件
[20.38] Bluetooth: hci0: RTL: download fw command failed (-71)   ← 首次抖动
[20.90] (自动重试一遍)
[21.28] Bluetooth: hci0: RTL: fw version 0xdbc6b20f              ← 成功
$ hcitool dev → hci0  C0:4B:24:F9:A0:A7
$ hciconfig hci0 → UP RUNNING, RX/TX events 348/348
```

### 8.5 排障实录：三颗子弹（这次加餐的真正价值）

**子弹一：DTB 标签错位（想当然必翻车）**
`serial@feb90000`（蓝牙所在）在设备树里的 dts 标签是 **`&uart6`**，而标签
`uart9` 指向的是调试口 `febc0000`（ttyS2）。pinctrl 组的命名也错位：
feb90000 用的是 `uart6m1_xfer` 组。**写 overlay 前必须用 `__symbols__`
核对"标签 → 路径"映射**，别信名字直觉：

```bash
dtc -I dtb -O dts /boot/dtb-*/rockchip/rk3588-orangepi-5-plus.dtb | \
    grep -E "uart[0-9]+ = |uart6m1" | grep '"'    # 看 __symbols__ 段
```

**子弹二：GPIO 所有权冲突 → `probe failed with error -16`（EBUSY）**
第一版 overlay 只 enable uart6，probe 报 -16。dmesg 里早有伏笔：
`[BT_RFKILL]: bluetooth_platdata_parse_dt: get property: BT,reset_gpio = 21`
——vendor 的 rfkill-bt 驱动（吃 `wireless-bluetooth` 节点）**先抢注了**
GPIO0_21，而 hci_h5 的 `enable-gpios` 要的是同一个脚。修法：overlay 里
把 `&{/wireless-bluetooth}` 一并 `disabled`，GPIO 所有权完整让给 h5。
（教训：**同一个 GPIO 两个驱动抢，设备树里所有"声称拥有它"的节点都要摆平**。）

**子弹三：compatible 借壳**
vendor 6.1 内核 `hci_h5` 的 of 匹配表（拉源码 `drivers/bluetooth/hci_h5.c`
核实）只有 `realtek,rtl8822cs-bt` / `realtek,rtl8723bs-bt`，没有 8852 系。
但 `btrtl.c` 的 IC 表认识 8852 芯片 ID（`lmp_subver=8852` 实测），固件按
芯片自报 ID 挑选而非按 compatible——所以借 `rtl8822cs-bt` 的壳能走通
（它的 device_data 不带 `H5_INFO_WAKEUP_DISABLE`，比借 8723bs 的壳合适）。
配套发现：首次固件下载 -71（EPROTO，UART 时序抖动）**驱动会自动重试**，
第二次成功——看到 -71 先别慌，等一秒看有没有重试。

### 8.6 对裁剪实验的反馈

§2.5 的"Bluetooth 全家可裁"在点亮后要修正为：**要保蓝牙，裁剪时必须留
`BT_RTL`、`BT_HCIUART`（含 H5/RTL 协议）、`SERIAL_DEV_BUS`、`RFKILL`**
（`RFKILL_RK` 可裁——我们已经把它的节点 disable 了）。方法 C（改 vendor
源码 DTB）可与阶段①内核编译合流：在源码树里把 uart6+bluetooth 子节点
直接改好，`make dtbs` 随内核一起装，从此不依赖 overlay。

### 8.7 回滚

```bash
sed -i '/^user_overlays=/d' /boot/armbianEnv.txt   # 或用备份覆盖
reboot                                              # 回到无蓝牙状态,零残留
```

## 附：实验记录模板

| 项目 | 基线 Armbian | 阶段① | 阶段② | 阶段③ |
|---|---|---|---|---|
| 内核版本（uname -r） | 6.1.115-vendor-rk35xx | | | |
| Image 大小 | 46.5MB | | — | |
| 模块数量 / 总体积 | | | | |
| 开机到 shell | 9.271s | | | |
| 内存 used | 406Mi | | | |
| rootfs 体积 | 3.1G(占用) | | | |
| 裁掉的配置项数 | — | | — | |
| 可用功能清单 | | | | |
| 备注（源码 commit / 翻车记录） | | | | |

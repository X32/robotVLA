# 树莓派 4B 内核裁剪实验流程（附原理与实战技巧）

> 目标硬件：Raspberry Pi 4B（BCM2711，Cortex-A72 × 4，arm64）
> 适合读者：有 Linux 应用开发经验，熟悉基本命令行操作
> 建议周期：2~3 个半天
> 姊妹篇：`../orangepi/docs/香橙派5Plus系统裁剪移植实验指南.md`（RK3588 板：
> 标准四级启动链、板上原生编译、BusyBox 最小根、Buildroot 整机镜像三板斧）

---

## 0. 实验总览与原理铺垫

### 0.1 内核裁剪到底在裁什么

Linux 内核是**宏内核**（monolithic kernel）：进程调度、内存管理、文件系统、驱动、网络协议栈全部编进一个大镜像。内核源码支持几十种架构、上千种硬件，但你的板子只会用到其中一小部分。裁剪就是通过**配置系统**把用不到的部分排除在编译之外，得到：

- 更小的内核镜像（`kernel8.img`）与更少的模块 → 启动更快、内存占用更小
- 更小的攻击面（未编译的驱动没有漏洞可利用）
- 编译时间大幅缩短，迭代驱动开发更快

### 0.2 内核配置系统三件套（理解这个，menuconfig 就不再是玄学）

| 文件                      | 作用                                                                                        |
| ------------------------- | ------------------------------------------------------------------------------------------- |
| `Kconfig`               | 声明配置项：名字、类型、依赖关系、帮助文本。`make menuconfig` 看到的菜单就来自它          |
| `.config`               | 你最终的选择结果（`CONFIG_XXX=y/m/n`）。**y=编进镜像，m=编译为可加载模块(.ko)，n=不编译** |
| `Makefile` / `Kbuild` | 读取 `.config` 决定哪些 .c 参与编译、编成 builtin 还是 module                             |

所以"裁剪"本质上就是改 `.config`。而 `y` 和 `m` 的取舍是核心权衡：

- **y（builtin）**：开机即生效，但增大镜像、占用常驻内存；启动早期就要用的东西（根文件系统驱动）必须 y
- **m（module）**：按需 `modprobe` 加载/卸载，节省内存、方便驱动开发热更新，但启动时不能依赖它

**实用判断口诀**：根文件系统所在介质的驱动、早期启动必需项 → y；不常用或要开发调试的驱动 → m；确认没有的硬件 → n。

### 0.3 树莓派内核的特殊性

树莓派用的是 **Raspberry Pi 官方 fork 的内核**（repo: `raspberrypi/linux`），与主线内核有差异：大量 VideoCore/GPIO/外设驱动、`config.txt` + `cmdline.txt` 的启动方式（不是标准 U-Boot/GRUB）、以及**设备树（Device Tree）** 描述硬件。bcm2711 的官方 defconfig 是 `bcm2711_defconfig`（64 位）。

**设备树（DTB/DT Overlay）需要单独理解**：内核里"驱动"只描述怎么操作某类硬件，"这块板上到底接了什么硬件、接在哪个地址、哪个引脚"由设备树描述。你裁掉驱动没用，硬件照样在 DT 里声明；反之，设备树里声明了外设、内核没编对应驱动，启动时也用不了。后面驱动实验会用到 overlay 机制。

---

## 1. 实验环境准备（两条路线）

### 路线 A：在 PC 上交叉编译（强烈推荐）

**原理**：树莓派 4B 本身 4 核 Cortex-A72，本地编译一次完整内核要 1 小时以上且发热降频；PC 上用交叉工具链（在 x86 上生成 arm64 代码）+ ccache，全量编译约 10~20 分钟，裁剪后更快。裁剪实验要反复"改配置→编译→烧写→测试"，编译速度决定实验体验。

在 x86_64 的 Linux 主机（或 WSL2 / VM）上操作。下面分四步：装依赖 → 装工具链 → 拿源码 → （编译选项见第 2 节详解）。

#### 1.1 安装编译依赖

```bash
sudo apt update
sudo apt install git bc bison flex libssl-dev libncurses-dev \
     build-essential kmod cpio python3 rsync
```

各包的作用（出错时按此对照缺什么）：

| 包                   | 作用                                                                                                                                                     |
| -------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `bison` / `flex` | 生成 Kconfig 解析器和设备树编译器（dtc）用的语法分析器。**漏装时报错最难懂**：`bison: command not found` 或 "Shipping generated parser" 相关错误 |
| `bc`               | 内核时间戳版本号生成脚本用                                                                                                                               |
| `libssl-dev`       | 模块签名、部分加密相关代码编译需要。漏装报 `fatal error: openssl/opensslv.h`                                                                           |
| `libncurses-dev`   | menuconfig 的图形界面库。漏装报 `Unable to find the ncurses libraries`                                                                                 |
| `build-essential`  | 本机 gcc/make/binutils（配置阶段和 dtc 等主机工具要用本机编译器编译）                                                                                    |
| `kmod`             | 提供 depmod 等模块管理工具（modules_install 阶段用）                                                                                                     |
| `cpio`             | 生成 initramfs（可选用）                                                                                                                                 |
| `rsync`            | 同步模块/内核到树莓派                                                                                                                                    |

#### 1.2 安装交叉工具链（三种选择）

先讲原理：**交叉编译器的命名是"目标三元组"（target triplet）**——`aarch64-linux-gnu-gcc` 拆开就是 `aarch64`(CPU 架构)-`linux`(内核 ABI)-`gnu`(C 库 glibc)。内核编译只需要它的 `binutils`（as/ld）和 gcc，**不用链接目标机 glibc**（内核自带一切，连 libc 都不用），所以交叉工具链选型比应用开发宽松得多。

**选择一：Ubuntu/Debian 官方源（推荐，最简单）**

```bash
sudo apt install gcc-aarch64-linux-gnu
aarch64-linux-gnu-gcc --version    # 确认安装成功，记住版本号，后面排错要用
```

- 优点：一条命令，版本随发行版维护。
- 适配 arm64 内核编译完全没问题（内核对 gcc 版本要求很宽，一般 gcc ≥ 8 即可）。

**选择二：Bootlin 预编译工具链（版本可控，排错干净）**

地址：https://toolchains.bootlin.com/ → 选 aarch64 (64-bit) + glibc + stable，下载解压即用：

```bash
mkdir -p ~/x-tools && cd ~/x-tools
tar xf aarch64--glibc--stable-*.tar.xz
# 用法就是把 CROSS_COMPILE 指向它的 bin/ 前缀（注意结尾的 - 不能少）：
export CROSS_COMPILE=$HOME/x-tools/aarch64--glibc--stable-*/bin/aarch64-buildroot-linux-gnu-
```

- 优点：版本固定可复现；官方文档报问题时好对齐。
- 场景：怀疑发行版 gcc 版本太新/太旧引起编译报错时，换它做对照实验。

**选择三：树莓派官方 tools 仓库（了解即可，不推荐新实验用）**

`github.com/raspberrypi/tools` 里的 `crosscompile-aarch64/bin/`。树莓派官方文档已改为推荐发行版工具链或 Bootlin，此仓库已归档、gcc 版本偏旧，仅当遇到历史教程引用时知道它是什么。

> **技巧**：实验中把 `aarch64-linux-gnu-gcc --version` 的输出记进笔记。以后遇到诡异的编译/链接错误，第一件事就是核对工具链版本是否被人动过（`which aarch64-linux-gnu-gcc` 查实际调用的是哪个路径）。

#### 1.3 获取树莓派 4B 内核源码（三种方式）

**先搞清楚从哪来、有哪些分支**。树莓派内核源码仓库：https://github.com/raspberrypi/linux

- 它是**主线内核的 fork**，由树莓派工程师维护，包含 BCM27xx 全家（Pi 1~5）的驱动补丁。树莓派 OS 出厂内核就编自这里。
- 分支命名规律 `rpi-<版本>.y`，如 `rpi-6.6.y`、`rpi-6.12.y`（LTS 系，维护期长，**实验首选**）；`master` 是开发中的前沿分支（不建议）；偶有 `rpi-6.12.y-rt`（实时补丁版，玩实时性才用）。
- **怎么确认哪个分支是当前默认**：仓库首页默认显示的分支、或 Releases 页标注 "Latest" 的 tag，就是官方当前随 OS 发布的版本。**省心做法**：直接看树莓派官方文档 https://www.raspberrypi.com/documentation/computers/linux_kernel.html 的 BUILD 例子，用的是哪个分支就抄哪个。
- **版本对应小提示**：分支选和你板上 `uname -r` 同代（比如板上 6.12.x 就用 rpi-6.12.y），实验对照最干净；跨代也没关系，defconfig 都会保证能启动。

**方式一：git 克隆（推荐，能溯源）**

```bash
mkdir -p ~/work && cd ~/work
# 完整克隆（约 3.5GB+，历史全，可 git log/blame，磁盘够就用它）
git clone -b rpi-6.12.y https://github.com/raspberrypi/linux.git

# 或浅克隆（约 300MB，10 分钟内拉完，日常实验足够；
# 代价是没有历史，不能 git log 追溯）
git clone --depth=1 -b rpi-6.12.y https://github.com/raspberrypi/linux.git

cd linux
git log --oneline -1    # 记下当前 commit，写进实验笔记（复现的关键）
```

**方式二：下载 tarball（不想要 git 时）**

GitHub 任意分支可下压缩包：仓库页 Code → Download ZIP，或直接拼 URL：

```bash
wget https://github.com/raspberrypi/linux/archive/refs/heads/rpi-6.12.y.tar.gz
tar xf rpi-6.12.y.tar.gz && cd linux-rpi-6.12.y
```

**方式三：国内网络加速（GitHub 慢/断时）**

- 换镜像协议：用 gitee/gitcode 等同步镜像站搜索 `raspberrypi linux`（注意核对同步时间和分支是否完整，优先官方渠道）；
- 或给 git 走代理：`git config --global http.proxy http://127.0.0.1:7890`（端口换成你自己的）；
- 浅克隆 + 断点续传：`--depth=1` 失败重试代价小；GitHub 也支持 `git clone --filter=blob:none`（部分克隆，按需下载 blob，介于两者之间）。

**磁盘空间预算**：源码本体 2~3GB；`make` 过程产生的 .o 等中间产物再加 3~5GB；ccache 缓存 2~5GB。**预留 15GB 以上**比较从容。WSL2 用户注意默认虚拟磁盘在 C 盘，可在 `~/.wslconfig` 里限制大小或把源码放其他盘挂载点。

#### 1.4 可选加速：ccache

裁剪实验反复"改配置→重编"，但配置只影响"哪些文件参与编译"，不改"每个文件怎么编"——ccache 按预处理后的源码做哈希缓存，命中时直接吐出 .o，**重编译从 15 分钟降到 1~3 分钟**，是裁剪实验的体验分水岭：

```bash
sudo apt install ccache
ccache -M 10G                       # 缓存上限给足（默认才 5G）
export CCACHE_DIR=~/.ccache         # 建议写进 ~/.bashrc
# 用法：把 ccache 作为前缀插到交叉编译器前面（结尾的 - 保留在编译器名上）
make ARCH=arm64 CROSS_COMPILE="ccache aarch64-linux-gnu-" -j$(nproc) Image modules dtbs
# 验证命中率：重编一次后执行 ccache -s，看 hit rate
```

> **易错点**：`CROSS_COMPILE="ccache aarch64-linux-gnu-"` 必须整体加引号——它是一个含空格的前缀，不加引号会被 shell 拆成两个变量赋值。

### 路线 B：在树莓派上本地编译（备选，只需一块板子时用）

```bash
sudo apt install git bc bison flex libssl-dev libncurses-dev kmod
git clone --depth=1 -b rpi-6.12.y https://github.com/raspberrypi/linux.git
cd linux
```

**原理注意**：本地编译不需要 `CROSS_COMPILE`，`make` 会自动用本机 gcc。但务必用 5V/3A 电源并加散热，编译期间可用 `vcgencmd measure_temp` 监控温度（超过 80℃ 会降频变慢）。建议挂一块 USB 硬盘或大容量 SD 做编译目录，减少 SD 卡损耗。

### 树莓派侧准备（两路线都需要）

```bash
# 记录当前内核版本，实验全程要和它对照
uname -r          # 例如 6.12.30-v8+

# 记录当前实际加载了哪些模块 —— 这是裁剪的黄金依据！
lsmod | tee ~/baseline-lsmod.txt

# 记录当前内核配置（如果 /proc/config.gz 存在，说明官方内核开了 IKCONFIG）
zcat /proc/config.gz > ~/baseline-config.txt

# 备份！SD 卡插到 PC 上用 Win32DiskImager/dd 备份整个卡，
# 或者至少备份 /boot 分区和 /lib/modules
```

> **技巧**：`lsmod` 输出 + `zcat /proc/config.gz` 是"官方认为这块板需要什么"的答案卷，裁剪前先存档，之后每一步都和它对照。

---

## 2. 第一次全量基线编译（先跑通流程，再谈裁剪）

**原理**：裁剪实验最大的坑不是配置，而是"构建→安装→启动"链路本身。所以第一次**不裁任何东西**，用官方 defconfig 完整走一遍，确认你能在出问题时回滚。基线跑通后再裁，出问题就能二分定位是"流程坏了"还是"裁坏了"。

```bash
# 以下命令在 PC 交叉编译路线下执行；本地编译去掉 ARCH 和 CROSS_COMPILE

# 1. 生成树莓派 4B 64位 的默认配置
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- bcm2711_defconfig
# 原理：defconfig 是内核自带的"该架构推荐配置模板"，
# 会被拷贝为 .config。这是官方维护的、保证能启动的基线。
# bcm2711_defconfig 对应 Pi 4B/Pi 400/CM4（64位）。
# 对照表：Pi 3B 用 bcm2711_defconfig 的兄弟 bcm2837_defconfig（32位 arm），
#         Pi 5 是 bcm2712_defconfig。32 位系统才需要 arm + bcm2709_defconfig。

# 2.（推荐）给内核起个专属版本后缀，和官方内核区分开
# 两种做法二选一：
#   a) 直接在编译命令上带参数（每次 make 都要带）：
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) \
     LOCALVERSION=-mykrn Image modules dtbs
#   b) 写进配置里（推荐，menuconfig 中 General setup -> Local version
#      填 -mykrn，对应 .config 的 CONFIG_LOCALVERSION，只需设一次）
# 原理：最终版本号 = 顶层 Makefile 的版本(如 6.12.30)
#        + LOCALVERSION 变量 + CONFIG_LOCALVERSION。
# 设了 -mykrn 后 uname -r 显示 6.12.30-mykrn，
# 模块会装到 /lib/modules/6.12.30-mykrn/，与官方内核的模块目录天然隔离——
# 这就是"多内核共存、互不污染"的机制基础。

# 3. 编译
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image modules dtbs

# 产物说明：
#   arch/arm64/boot/Image        ← 内核镜像本体（未压缩 ELF 之后的裸镜像）
#   *.ko 遍布各子目录            ← 可加载模块（还没收集，安装步骤统一归置）
#   arch/arm64/boot/dts/broadcom/bcm2711-rpi-4-b.dtb  ← 本板设备树
```

#### 编译命令逐参数详解

```bash
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image modules dtbs
     └─①    └─②                        └─③          └─④  └─⑤    └─⑥
```

| 参数                                   | 含义与原理                                                                                                                                                                                                       |
| -------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| ①`ARCH=arm64`                       | 目标架构。Kbuild 顶层据此选择 `arch/arm64/` 下的体系代码、对应的 defconfig 路径、编译 flags（如 `-mgeneral-regs-only`）。**不设它默认按本机 x86 编**，交叉编译时报一堆架构不匹配错误的第一嫌疑人       |
| ②`CROSS_COMPILE=aarch64-linux-gnu-` | 工具链前缀。Kbuild 在调用 gcc/ld/objcopy 时自动拼成 `aarch64-linux-gnu-gcc` 等。**结尾的 `- 是语法的一部分**，漏掉会去找 `aarch64-linux-gnu-gcc `变成`aarch64-linux-gnu-gccgcc` 之类的怪名。本地编译时不设 |
| ③`-j$(nproc)`                       | 并行编译。nproc = CPU 逻辑核数；内存充足可给到 1.5 倍。内存不够时 OOM killer 杀掉编译进程是常见现象（尤其 WSL2 默认内存减半），届时降 -j 或给 WSL 加内存                                                         |
| ④`Image`                            | 目标之一：arm64 的标准内核镜像（arch/arm64/boot/Image）。树莓派固件直接加载它。注意 arm64**没有** zImage 目标（zImage 是 32 位 arm 的自解压格式）；`Image.gz` 是其压缩版，树莓派同样支持                 |
| ⑤`modules`                          | 编译所有配置为 m 的部件为 .ko                                                                                                                                                                                    |
| ⑥`dtbs`                             | 编译设备树源码（.dts → .dtb）。**初学者最常漏的目标**：忘了它，启动日志卡在 "Waiting for root device" 或直接没输出——因为内核加载的 DTB 和你新内核期望的不匹配                                           |

**其他常用 make 目标速查**（进阶备用）：

| 目标                   | 作用                                                                                                              |
| ---------------------- | ----------------------------------------------------------------------------------------------------------------- |
| `make clean`         | 删中间产物，保留 .config                                                                                          |
| `make mrproper`      | 连 .config 一起删（彻底重来，**会丢你的裁剪配置，先备份 .config**）                                         |
| `make O=../build`    | 树外构建：中间产物全部输出到指定目录，源码树保持干净。多套配置并存（如"裁剪版/调试版"）时非常好用                 |
| `make bindeb-pkg`    | 打成可 dpkg -i 安装的 .deb 包，模块自动装进 /lib/modules，卸载方便                                                |
| `make savedefconfig` | 把当前 .config 压缩成精简 defconfig——你的裁剪成果可以浓缩成一个几百行文件永久保存，换内核版本迁移时 diff 它即可 |

```

### 安装到树莓派（方式一：网络同步，推荐）

PC 和树莓派在同一局域网：

```bash
# 先在树莓派上查 IP：ip addr，设为变量方便复用
export PI=192.168.x.x

# 1. 安装模块（把所有 .ko 按 /lib/modules/<版本>/... 结构收集并拷到树莓派）
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
     INSTALL_MOD_PATH=./out modules_install
rsync -av --rsync-path="sudo rsync" out/lib/modules/ pi@$PI:/lib/modules/
# 说明：/lib/modules 与 /boot/firmware 属 root，普通 scp/rsync 会权限拒绝。
# 树莓派上 pi 用户默认可免密 sudo，所以用 --rsync-path="sudo rsync" 提权；
# 或先 rsync 到 pi 用户目录再 sudo mv。

# 2. 安装内核与 DTB（树莓派 /boot 分区，FAT32）
scp arch/arm64/boot/Image pi@$PI:/tmp/ && ssh pi@$PI "sudo cp /tmp/Image /boot/firmware/kernel8.img"
scp arch/arm64/boot/dts/broadcom/bcm2711-rpi-4-b.dtb pi@$PI:/tmp/ && ssh pi@$PI "sudo cp /tmp/bcm2711-rpi-4-b.dtb /boot/firmware/"
# 注意：较新的 Raspberry Pi OS 中 /boot 变成了 /boot/firmware，
# 旧版本直接是 /boot，以你板上实际情况为准（ls /boot 看一眼）。

# 3. 在树莓派上声明新内核（可选但建议）：
#    编辑 /boot/firmware/config.txt，确保有这行（通常已有）：
#    [all]
#    kernel=kernel8.img
#    arm_64bit=1
```

### 安装到树莓派（方式二：拔卡拷贝）

SD 卡插 PC：`/boot/firmware` 分区直接拷 `Image→kernel8.img`、dtb；根文件系统分区把 `out/lib/modules/` 拷进去。模块是 ext4 分区，Linux PC 直接挂载可写，Windows 下需要 ext4 驱动，故推荐 rsync 方式。

### 验证与回滚

```bash
# 树莓派上重启
sudo reboot
uname -r   # 版本号变了说明新内核已生效

# 出问题黑屏/起不来 → 回滚：
# 拔卡插 PC，把 kernel8.img 换回官方备份的旧文件即可。
# 更稳的做法见下方"多内核共存"技巧。
```

> **关键技巧——多内核共存，避免反复拔卡**：
>
> 1. 第一次成功启动官方系统后，先把官方内核另存一份：
>    `sudo cp /boot/firmware/kernel8.img /boot/firmware/kernel8.img.orig`
>    并把 `/lib/modules/<官方版本>` 整个目录备份到 U 盘。
> 2. 以后实验内核装到**新文件名**，如 `kernel-my.img`，在 `/boot/firmware/config.txt` 里用 `kernel=kernel-my.img` 切换。
> 3. 裁坏了？把 config.txt 里的 kernel 行改回去，重启即恢复。SD 卡永远不用拔。
> 4. 更进一步：cmdline.txt 临时加 `init=/bin/sh` 可以在 init 卡死时进裸 shell 抢救。

> **检查点（Checkpoint 1）**：基线内核启动成功、`uname -r` 显示你的版本号、`dmesg | tail` 无大量异常。做到这里，构建链路已完全打通。

---

## 3. 正式裁剪：菜单逐区分析

### 3.1 进入配置界面

```bash
# 从基线 .config 开始（上一步 bcm2711_defconfig 生成的）
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- menuconfig
```

**menuconfig 操作速查**：方向键移动；`Enter` 进入子菜单；`Y` 编入内核、`M` 编成模块、`N` 关闭；`/` 搜索任意配置项（**最重要的快捷键**，能查依赖关系）；`Esc Esc` 返回；双击 `Esc` 保存退出（会写回 `.config`）。

**原理**：按 `/` 搜索后能看到 `Depends on: XXX`，即该选项被哪些条件控制。配置项之间存在依赖图，父项关掉后子项自动隐藏——这就是为什么有时找不到某个选项：不是没有，是依赖没满足。
保存方式：连按 `Esc` 退出时弹出 "Do you wish to save?"，回车选 `< Yes >` 写回 `.config`。

### 3.2 核心裁剪清单（按菜单顺序）

以下按 menuconfig 的顶级菜单给出裁剪建议，**每条都附判断方法**——裁剪的原则不是"网上清单抄一遍"，而是"用 3.3 节的运行时数据说话"。

**① General setup**

- `Kernel .config support (IKCONFIG)` → **建议 y**：把配置编进内核，之后 `zcat /proc/config.gz` 随时验证"这个内核到底是哪个配置编的"。实验环境必备。
- 关闭 `Initial RAM filesystem (initramfs)` 相关（若你没用 initramfs）。
- `SLAB allocator` 等保持默认，新手不要动内存分配器。

**② Loadable module support**

- 保持 `Module unloading` 打开：驱热开发需要 `rmmod`。

**③ File systems**（重点裁剪区）

- 保留：`ext4`（根文件系统，**必须 y 而非 m**！根文件系统驱动若是模块，内核起来后找不到根分区直接 kernel panic——除非用 initramfs 先加载）。
- 保留：`vfat` + `NLS codepage 437/ISO 8859-1`（/boot 分区是 FAT32）。
- 裁掉：XFS、Btrfs、F2FS、NFS/CIFS、JFS、ReiserFS 等用不到的。用 `mount` 和 `cat /proc/filesystems` 确认板上实际用了什么。

**④ Device Drivers**

- `Graphics support`：树莓派 4B 的显示走 VC4/KMS 驱动（`DRM_V3D`、`DRM_VC4`），裁掉就没有图形桌面，做无头（headless）实验可裁；要用桌面则保留。**原理**：RPi 4B 的 GPU 是 VideoCore VI，由 v3d 驱动管 3D，vc4 管显示管线。
- `Sound card support`：没接声卡需求可整项关掉。
- 网卡：板载以太网走 GENET 驱动（BCM2711 芯片内部集成的以太网 MAC，挂在内部总线，不是 USB——树莓派 3 才是 USB 网卡方案）。保留 GENET（`BGMAC`/`GENET` 相关项）和 USB 主机栈（`xhci` + VL805 固件加载），裁掉 `USB_NET_*` 下用不到的 USB 网卡型号。
- `Bluetooth`：不用蓝牙可整项关。板载 WiFi 芯片是 Broadcom/Cypress CYW43455，驱动为 `brcmfmac`（brcm80211 家族），依赖 `CFG80211`/`MAC80211`——要用 WiFi 则这几个都要保留。
- `Android`、`Staging drivers`、各类不用的 `IIO`/`Industrial I/O` 传感器：按需裁。
- **注意保留**：`USB support`（USB 存储/HID/串口免不了用）、`TTY`/`Serial`（调试生命线）、`I2C`/`SPI`/`GPIO`（后面驱动实验和接传感器要用）、`MMC/SD`（SD 卡就是根介质，**必须 y**！）。

**⑤ Networking support**

- 保留核心 TCP/IP（`INET`）、`WIRELESS`（如需 WiFi）。
- 可裁：`Bluetooth`、`NFC`、`CAN`、`6LOWPAN`、`IEEE 802.15.4`、`ATM`、`DECnet` 等冷门协议栈。
- **原理**：协议栈多数编进内核（builtin），不常用协议裁掉能省不少内核内存。

**⑥ Kernel hacking**

- `Kernel debugging`、`KGDB`、`KASAN` 等调试设施默认 defconfig 多为关；做驱动开发建议开 `DEBUG_INFO`（配 gdb 调试用）。裁剪阶段先不动这块。

### 3.3 数据驱动裁剪法（比清单更重要）

菜单里逐项翻效率低，有两个自动化工具：

**方法一：`localmodconfig` —— 按 lsmod 裁剪（激进但精准）**

```bash
# 在树莓派上：zcat /proc/config.gz > current.config; lsmod > current.lsmod
# 把两个文件拷到 PC 内核源码目录，然后：
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
     localmodconfig \
     KCONFIG_CONFIG=current.config LSMOD=current.lsmod
```

**原理**：脚本读取 lsmod 列表，把"当前没加载的模块"全部改成 n，正在用的模块改 m/保留。快、狠，但**有坑**：未加载 ≠ 永远不用（比如 USB 转 TTL 串口的 `usbserial`，你没插线时 lsmod 里没有，裁掉后一插就不识别）。所以 localmodconfig 之后要再进 menuconfig 把"偶尔要用"的项补回来，特别是 USB serial、文件系统、文件系统自动挂载（`AUTOFS`、`UDF` 光盘）等。

**方法二：`localyesconfig`**：同上，但把正在用的模块全部改成 y（编进内核）。适合追求"无模块极简系统"的场景。

**量化验证裁剪效果**（编译前后各记录一次）：

```bash
ls -lh arch/arm64/boot/Image                # 内核镜像大小
find . -name '*.ko' | wc -l                 # 模块数量
du -sh out/lib/modules/<版本>/              # 模块总体积
```

把基线 vs 裁剪后的三个数字记进实验笔记——这就是你实验报告的核心数据。典型结果：bcm2711_defconfig 编出的模块约两三千个，激进裁剪后可降到几十个，镜像缩小 30%~50%。

### 3.4 裁剪后编译、安装、验证

流程与第 2 节完全相同（menuconfig 保存后重新 `make -j$(nproc)` → modules_install → scp）。验证清单：

```bash
# 树莓派上：
uname -r                                     # 新版本生效
cat /proc/filesystems                        # 确认 ext4/vfat 还在
ls /lib/modules/                             # 模块目录只有你装的新版本
ip addr && ping -c2 网关                       # 网络可用
sudo dmesg -l err,warn | head -50            # 看有无驱动缺失导致的新报错
# 接上你实际要用的外设（U盘、串口线等）逐一验证
```

> **检查点（Checkpoint 2）**：裁剪内核下，网络/SSH、SD 卡、USB 存储、串口全部正常，dmesg 无新增错误。

> **常见翻车与原因（原理级）**：
>
> - **kernel panic: VFS: unable to mount root fs** → 根文件系统驱动（ext4/SD 卡 MMC）被裁掉或设成了 m。设为 y 重编。
> - **启动到一半黑屏不动、串口也无输出** → 内核太早就挂了。串口线接 GPIO14/15（TXD/RXD），`earlycon=pl011,0xfe201000 console=ttyAMA0,115200` 抓早期 printk。**注意树莓派 4B 默认把 GPIO14/15 分配给 mini-UART（ttyS0），PL011（ttyAMA0）让给了蓝牙**：要么在 config.txt 加 `dtoverlay=disable-bt` 把 PL011 还给串口，要么用 `console=ttyS0,115200`（mini-UART 波特率会随 CPU 频率漂移，还需加 `core_freq=250` 或直接用 disable-bt 方案，后者更稳）。
> - **USB 全部失效** → `dwc2`/`xhci`/`CONFIG_USB` 树被裁。树莓派 4B 的 USB 走 xHCI（VL805），配合 firmware 加载。
> - **改了配置但行为没变** → 忘了重新 modules_install；或 `m` 态模块在 initramfs 里的旧副本抢先加载。`lsmod` + `modinfo <模块名>` 查证模块实际来自哪个路径。

---

## 4. 衔接驱动开发：从裁剪到写代码

裁剪练熟后，驱动开发是在同一套源码树上自然的下一步。以下是最小可行路径。

### 4.1 Hello World 模块（验证开发环境）

**原理**：`.ko` 是标准 ELF relocatable 文件，`insmod` 时内核的模块加载器把它重定位进内核地址空间并执行其 `init` 函数——所以模块代码运行在**内核态**，一个野指针就能 panic 整机。这解释了为什么内核开发要反复重启、为什么裁剪阶段练出的快速换内核能力在这里价值巨大。

```c
// hello.c
#include <linux/module.h>
#include <linux/init.h>

MODULE_LICENSE("GPL");              // 不声明 GPL，加载时会污染内核(tainted)，且不能用 GPL-only 导出符号
MODULE_AUTHOR("you");

static char *whom = "world";
module_param(whom, charp, 0644);    // 参数可在 insmod 时传入，/sys/module/<名>/parameters/ 可见
MODULE_PARM_DESC(whom, "Who to greet");

static int __init hello_init(void)
{
    pr_info("hello: hello, %s\n", whom);   // pr_info 走 printk，用 dmesg 看
    return 0;                               // 返回非0则加载失败
}

static void __exit hello_exit(void)
{
    pr_info("hello: goodbye\n");
}

module_init(hello_init);
module_exit(hello_exit);
```

```makefile
# Makefile —— 注意 Kbuild 的特殊写法，obj-m 表示"编成模块"
# 交叉编译给 arm64 的板子用：
KERNELDIR ?= $(HOME)/work/linux
PWD  := $(shell pwd)

obj-m := hello.o            # 目标模块由哪些对象组成：hello.ko <- hello.o

all:
	$(MAKE) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -C $(KERNELDIR) M=$(PWD) modules

clean:
	$(MAKE) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -C $(KERNELDIR) M=$(PWD) clean
```

**原理要点**：`-C $(KERNELDIR) M=$(PWD)` 是精髓——make 先切到内核源码树借用完整的 Kbuild 体系（`Module.symvers` 符号版本、编译 flags、链接规则），再回你的目录只编译你写的文件。**模块必须用与你板上运行的内核完全一致的源码树编译**（版本号、config 一致），否则符号 CRC 校验失败报 "Invalid module format"——这是初学者第一大坑。

```bash
# 传到板子上测试
scp hello.ko pi@$PI:~
ssh pi@$PI
sudo insmod hello.ko whom=kernel        # 带参数加载
dmesg | tail -3                          # 看到 hello: hello, kernel
lsmod | head                             # 模块在列
rmmod hello                              # 卸载（正在被使用会拒绝）
dmesg | tail -1                          # goodbye
```

### 4.2 驱动开发三条正路（下一步往哪走）

1. **字符设备驱动**：`alloc_chrdev_region` + `cdev_init` + `file_operations` + `class_create/device_create`，在用户态用 `open/read/write` 操作——把应用开发经验平移过来的桥梁。练手项目：GPIO LED 的 `/dev/myled`。
2. **设备树 + platform driver**：写一个 `of_match_table` 匹配 DT 节点的 platform 驱动。**这是树莓派的标准姿势**：不写死地址，硬件描述放 DT overlay。
   ```dts
   // /boot/firmware/overlays/myled.dts 示意：声明一个 LED 接在 GPIO17
   /dts-v1/;
   /plugin/;
   / {
       compatible = "brcm,bcm2711";
       fragment@0 {
           target = <&gpio>;
           __overlay__ {
               myled: myled {
                   compatible = "mycompany,myled";   // 驱动用这个名字匹配
                   gpios = <&gpio 17 0>;             // 接在 GPIO17，低电平点亮
               };
           };
       };
   };
   ```

   板上 `dtc -@ -I dts -O dtb` 编译成 overlay，config.txt 加 `dtoverlay=myled`，重启后驱动自动 probe。改硬件配置不用重编内核——这正是 DT 存在的意义。
3. **现有子系统的 client 驱动**：LED 子系统（`leds-gpio`）、GPIO 消费者接口、IIO 传感器、input 子系统。**现实忠告**：90% 的"写驱动"需求其实已被子系统框架覆盖，正确姿势是学框架接口而不是从 0 裸写 chrdev。

### 4.3 驱动开发日常技巧包

- **printk 调试**：`pr_info`/`pr_err` + `dmesg -w`（实时跟踪，相当于内核态 tail -f）。日志级别控制：`console_loglevel` 用 `echo 8 > /proc/sys/kernel/printk` 放开。
- **速查符号**：`/proc/kallsyms` 查内核符号地址；`Module.symvers` 查你树的导出符号。
- **快速迭代**：改 .c → `make`（有 ccache 时几秒）→ `scp` → `rmmod; insmod`。用一行脚本固化：
  `make && scp hello.ko pi@$PI:~ && ssh pi@$PI "sudo rmmod hello 2>/dev/null; sudo insmod hello.ko; dmesg | tail -5"`
- **panic 后的现场**：裁剪/驱动实验留着 `CONFIG_MAGIC_SYSRQ=y`，Alt+PrintScreen+b 可紧急重启；串口线上 panic 栈是黄金信息。
- **学官方样例**：源码树 `samples/` 与 `Documentation/driver-api/` 里有大量可编译的示例和权威文档，比网上教程可信。

---

## 5. 进阶方向（完成上述实验后）

- **最小系统挑战**：`localyesconfig` + 关闭模块支持（`CONFIG_MODULES=n`），做一个全 builtin 的极简内核，理解"内核 + 一个 busybox init"能小到什么程度。
- **启动链路分析**：`initcall_debug` 参数打印每个初始化函数耗时，量化裁剪对启动时间的收益（`dmesg | grep initcall | sort -t: -k2 -n`）。
- **KGDB / ftrace**：双机串口调试内核，或用 ftrace 观察函数调用流（`/sys/kernel/debug/tracing/`）。
- **上游化**：把你的驱动按 `Documentation/process/submitting-patches.rst` 规范整理，练习真正的内核社区提交流程。

---

## 附：实验过程记录模板

| 项目                            | 基线 | 裁剪后 | 备注                                         |
| ------------------------------- | ---- | ------ | -------------------------------------------- |
| 内核版本                        |      |        |                                              |
| Image 大小                      |      |        |                                              |
| 模块数量                        |      |        |                                              |
| 模块总体积                      |      |        |                                              |
| 启动时间（`systemd-analyze`） |      |        |                                              |
| 可用功能（网/USB/显示…）       |      |        |                                              |
| 裁掉的配置项列表                | —   |        | 从 `diff baseline-config.txt .config` 提取 |

# RKNN 移植 runbook：vendor rknpu 0.9.8 → 主线 6.18.49-mykrn-cut2

> **立项：2026-11-08，用户拍板。** 依据：`docs/RKNN路线侦察报告_2026-11-06.md`（结论：可行、低风险、2-5 人日）。
> **流程骨架总结**：`docs/RKNN移植流程总结_P0-P5实战版_2026-11-10.md`（做完回头看的可复现路线）。
> **模式**：AI 出方案/写补丁/审输出，你手动执行，每个停步点贴输出复核后进下一阶段。
> **策略**：方案 A（out-of-tree 模块，QNAP rknpu-mainline 为底）+ **先 non-IOMMU 最小可用**
> （1-2 人日见 "Initialized rknpu 0.9.8"），IOMMU 多进程（cookie 布局风险项）做第二里程碑。

## 执行看板

| 阶段 | 内容 | 状态 |
|---|---|---|
| P0 | 板端环境核验（Debian 根）→ **停步 PR-A** | ✅ 关闭（双确认全绿：AI 探测 + 你板上自跑同结果） |
| P1 | 材料集齐 → **停步 PR-B** | ✅ 关闭（2026-11-09 四件 git clone 全中，AI 就地核验，详见 §P1 补记） |
| P2 | 源码适配 + 编译出 rknpu.ko | ✅ 关闭（2026-11-09：审计零补丁直接编译过，九项 API 板上头文件全绿；rknpu.ko 884KB aarch64） |
| P3 | DT overlay 编写 + 部署 → **停步 PR-C（上板切换前）** | ✅ 关闭（2026-11-09 双 overlay 实机应用成功；部署当日触发 SCMI rate_set SError 事故已定位绕过，见补记） |
| P4 | 板端冒烟（版本三重验证）→ **停步 PR-D** | ✅ 关闭（2026-11-09 三重验证 + 开机持久化全绿；时钟策略定 npu_rate=0 走 PVTPLL 750MHz） |
| P5 | librknnrt 端到端推理冒烟 | ✅ 关闭（2026-11-09 `driver version: 0.9.7` + mobilenet_v1 454FPS；途中发现并修复 overlay 电源域引用格式事故，见 P5 补记） |
| P6 | （二里程碑）IOMMU 多进程 | ☐ |

## 0. 全局决策备忘

- **驱动钉死 0.9.8**（20240828，最新版，向下兼容 0.9.6+ 用户态）；用户态 toolkit2/librknnrt 同 2.x 线成对取（先例 w568w 实测 2.3.2）。
- **rocket=y 内建不动，rknpu=m 模块**；切换只动 DT overlay（`user_overlays=rknpu` 一行），不重编内核。
- **硬件互斥纪律**：overlay 生效时 rocket 三核节点被 disable；二者不可同时绑定（同 MMIO/中断/时钟/电源域）。
- **PVTPLL 坑前置规避**（QNAP commit 经验）：NPU 频率固定 500MHz，且仅在电源域上电后设置。
- **本机网络注意**：git clone / raw.githubusercontent 在 AI 侧不可达，材料走你浏览器下载。

## P0 — 板端环境核验（先切回 Debian 根，用互切手册"切向二"）

板上执行（Debian 根）：

```bash
cd /mnt/nvme/kernel-build/linux-orangepi-orange-pi-6.18-rk35xx
grep -E '^CONFIG_(ROCKCHIP_IOMMU|DRM|DRM_RENDER|MODULE_SIG|MODVERSIONS|OF_OVERLAY|DMA_CMA)=' .config
ls Module.symvers include/generated/utsrelease.h   # 外部模块构建三前提
grep -rn 'CONFIG_LOCALVERSION=' include/config/auto.conf   # 确认 = "-mykrn-cut2"
ls scripts/dtc/dtc && scripts/dtc/dtc --version    # overlay 编译工具
cat /proc/cmdline | grep -o 'cma=[0-9]*[GM]'       # non-IOMMU 吃 CMA，确认大池在
```

**停步 PR-A**：输出贴 AI。期望：`ROCKCHIP_IOMMU=y`、`DRM=y`、`OF_OVERLAY=y`、`DMA_CMA=y`、
`MODULE_SIG` 未开或未强制；utsrelease = `6.18.49-mykrn-cut2`。任何红灯当场议。

## P1 — 材料集齐（PC 浏览器下载，4 件）

| # | 材料 | 来源 | 落点 |
|---|---|---|---|
| 1 | QNAP rknpu-mainline（底座，6.1→7.1 delta 全修） | `github.com/QNAP-android-internal/rknpu-mainline` → Code → Download ZIP | PC `~/Downloads/` |
| 2 | vendor 0.9.8 原版快照（对照基准，36KB） | `github.com/airockchip/rknn-llm` 树内 **`rknpu-driver/`** 目录 → `rknpu_driver_0.9.8_20241009.tar.bz2`（直链：`github.com/airockchip/rknn-llm/blob/main/rknpu-driver/rknpu_driver_0.9.8_20241009.tar.bz2` → 页面右上 Download raw file） | 同上 |
| 3 | w568w overlay 模板（`dts/rk3566-rknpu-overlay.dts`） | `github.com/w568w/rknpu-module` → 该文件 Raw 页另存 | 同上 |
| 4 | librknnrt aarch64（P5 才用，可晚点拿） | `github.com/airockchip/rknn-toolkit2` releases，2.x 线最新 | 同上 |

搬到板上（Debian 根）：

```bash
mkdir -p /mnt/nvme/kernel-build/rknpu-port && cd /mnt/nvme/kernel-build/rknpu-port
# scp 或 U 盘中转三件: QNAP-zip / tar.bz2 / overlay-dts
unzip rknpu-mainline-main.zip && tar xjf rknpu_driver_0.9.8_20241009.tar.bz2
ls rknpu-mainline-main/ rknpu_driver_0.9.8_20241009/
```

**停步 PR-B**：`ls` 输出 + QNAP `README.md` 前 60 行贴 AI（核对 compat 层与 commit 清单完整）。

> ✅ **PR-B 补记（2026-11-09 关闭）**：材料以 git clone 落在 PC `/mnt/nvme01/workplace/rknn_linux/`，
> AI 就地核验四件全中：① QNAP HEAD `5a72678` = 侦察钉的 PVTPLL 修复 commit，6 commits
> `4353dd4→5a72678` 与侦察完全吻合（含 `b1cff29` non-iommu 40-bit 高内存、`d7f2bc8` 7.2 多域切换）；
> ② vendor tarball 36,877B / 25 文件 / 宏级验证 `0.9.8 + 20240828`；③ w568w overlay 模板在位
> （non-IOMMU 版，`user_overlays` 部署法与我们 boot.cmd 同款）；④ rknn-toolkit2 **V2.5.0**
> （比 w568w 先例 2.3.2 新），`librknnrt.so` aarch64 8.2MB 在位。
> ⚠️ **重要更正：QNAP 底座版本宏 = 0.9.7 / 20240424，非 0.9.8**。不影响里程碑：官方 0.9.7→0.9.8
> 差量 = 单 commit `736d89f`（多进程 IOMMU domain 切换，touch 6 文件全 IOMMU 相关），non-IOMMU
> 里程碑整段不参与；librknnrt 2.5.0 只要求驱动 ≥0.9.6（0.8.2 才挨警告）→ 0.9.7 过线；
> 且 QNAP 已自带多进程替代实现（`0ff494e` cookie 布局 + `d7f2bc8` 多域切换），P6 直接用 QNAP 版，
> 无需再套官方 patch。**P4 冒烟期望相应改为 `Initialized rknpu 0.9.7 20240424`**。

## P2 — 源码适配 + 编译（AI 主笔改代码，你执行编译）

1. AI 逐 commit 核对 QNAP 树 vs 0.9.8 原版 vs 6.18 内核 API（你贴关键文件，AI 出 diff）；
   重点：`iommu_dma_cookie` 相关代码在 non-IOMMU 里程碑里**整段不编译**（`RKNPU_IOMMU` 关），
   风险项直接绕开；
2. BSP 头脱钩按 QNAP `include/rknpu_compat.h` 照抄（stub rockchip_opp/monitor/ipa/dma-heap，
   `nvmem_cell_read_u8` 恒 -ENOENT）；
3. Makefile 指向板上内核树：

```bash
cd /mnt/nvme/kernel-build/rknpu-port/rknpu-mainline-main
make -C /mnt/nvme/kernel-build/linux-orangepi-orange-pi-6.18-rk35xx M=$PWD modules
file rknpu.ko   # 期望: ELF 64-bit ... aarch64 ... (与 busybox 时代 readelf 教训一致，以 readelf -h 为准)
```

## P3 — DT overlay（AI 起草 → 停步 PR-C 上板前审）

- 形态：`/overlay-user/rknpu.dtbo`（boot.cmd:56 已验证此通道），env 加一行 `user_overlays=rknpu`；
- 内容骨架（non-IOMMU 版）：disable `npu@fdab0000/fdac0000/fdad0000` 三核 + 编造 vendor
  `rknpu@fdab0000` 父节点（reg/中断 110-112/三电源域/时钟 assigned **500MHz**/**无 iommus phandle**）；
- 引用形式以 base dtb 是否带 `__symbols__` 定（P0 顺带 `fdtdump` 查），带符号用 `&label`，不带用 `target-path`；
- 编译：板上 `scripts/dtc/dtc -@ -I dts -O dtb`（内核树自带 dtc）。
**停步 PR-C（最高风险门）**：overlay dts 全文 + `dtc` 编译输出贴 AI，点头后才落 `/boot/overlay-user/`
+ 改 env。回滚 = 删 `user_overlays=rknpu` 一行。

> 🟡 **P3 补记（2026-11-09，PR-C 待批）**：boot dtb 带 `__symbols__` 但三个 NPU 叶子电源域
> （层级 `pd_npu=8 ⊃ NPUTOP=9 ⊃ NPU1=10/NPU2=11`）无标签无 phandle，libfdt 不给 fixup 目标
> 分配 phandle → 采用**双 overlay**：`rk3588-rknpu-syms.dtbo` 先行（target-path 往三个叶子注入
> phandle=0x1/2/3，apply 时 libfdt +delta954 落成 0x3bb/3bc/3bd，并把 pd_npu_top/pd_npu1/pd_npu2
> 写进 `/__symbols__`）；`rk3588-rknpu.dtbo` 随后（六 disable + vdd always-on + 编造 vendor
> rknpu@fdab0000，`&label` 引用经 fixup 解析）。踩坑三件：① 叶子真路径是三层嵌套（@10/@11
> 在 @9 之下，首版少写一层，fdtoverlay 报 NOTFOUND，已修）；② PC 上 `fdtoverlay` 工具按
> totalsize 原样打包、零余量，任何树增长报 NOSPACE —— 纯工具缺陷，真机 boot.cmd:47 有
> `fdt resize 65536` 打头，不受影响；③ 错误码 -3 是 NOSPACE 不是 NOTFOUND。干跑验证
> （探针模拟 U-Boot resize 后顺序应用两 overlay）五项全绿：rknpu 节点完整且
> `power-domains=<0x3bb 0x3bc 0x3bd>`、三叶子 phandle 精确对应、符号表三条路径正确、
> rocket 三核+三 MMU disabled、vdd_npu_s0 always-on。源文件：PC
> `/mnt/nvme01/workplace/rknn_linux/rk3588-rknpu-{syms,}overlay.dts`，编译产物板上
> `/tmp/*.dtbo`。部署内容见 PR-C 清单（user_overlays=rknpu-syms rknpu + modprobe.d）。
>
> ✅ **PR-C 部署 + SError 事故 + 恢复（2026-11-09 同日）**：部署全量执行（rknpu.ko
> modules_install 进 updates/ + dtbo 落 /boot/overlay-user/ + user_overlays 两行 +
> modules-load.d 装填）。首次 reboot 触发 **SCMI rate_set SError panic 事故**：call trace
> `rknpu_power_on → clk_set_rate → scmi_clock_rate_set → smc_send_message → SError`，
> 两次复现逐帧一致 —— **本板 ATF（Focal 时代）不支持 NPU SCMI 时钟的 CLOCK_RATE_SET**，
> modules-load.d 开机自动加载后 `npu_rate=500000000` 直接引爆。串口同时证实双 overlay 在
> U-Boot 应用成功无报错（boot1 一次未应用属孤立彩票，后续未复现）。恢复：PC 侧拔卡删
> `/etc/modules-load.d/rknpu.conf` + `/etc/modprobe.d/rknpu.conf` 两引信 → 回插开机正常。
> **结论：本板 SCMI 时钟 ENABLE 安全（实测），RATE_SET 禁用。**

> ✅ **PR-D 补记（2026-11-09 关闭）**：时钟策略定型**路线 A**：`npu_rate=0`（驱动
> `rknpu_drv.c:997` 的 `if (npu_rate && ...)` 整段跳过 rate_set），频率吃 bootloader 遗留
> **750MHz**（clk_summary 实测 scmi_clk_npu 750MHz），PVTPLL 硬件自管电压；路线 B（clks[0]
> 换 CRU CLK_NPU 钉 500MHz）不再需要。三重验证：`Initialized rknpu 0.9.7 ... on minor 0` +
> `using non-iommu mode`（原话）+ `card0`/`renderD128` + debugfs `RKNPU driver: v0.9.7`；
> 手动 modprobe 与开机自动加载（5.28s）各验一轮全绿。手动加载轮出现过
> `deferred probe timeout, ignoring dependency` ×3（开机加载轮未复现，归非致命告警档）。
> 固化状态：user_overlays=rknpu-syms rknpu 保留、modules-load.d 装填 `rknpu`、modprobe.d
> 仅 `npu_rate=0` + 中文注释防手痒。**下一站 P5（librknnrt 2.5.0 端到端）。**

## P4 — 板端冒烟 → **停步 PR-D**

```bash
# 重启（overlay 生效）后：
dmesg | grep -iE 'rknpu|rocket'          # 期望: Initialized rknpu 0.9.7 20240424（QNAP 底座,见 PR-B 补记）
cat /sys/kernel/debug/rknpu/version      # 期望: RKNPU driver: v0.9.7
lsmod | grep rknpu; ls /dev/dri/         # render node 出现
dmesg | grep -i 'non-iommu\|using non'   # non-IOMMU 形态确认
```
非致命告警（"can't request region / debugfs already present" 类）可忽略，先例同款。

## P5 — 用户态端到端

librknnrt 2.x 解包上板 → RKNN-Toolkit2（PC）转官方 demo 模型 → 板端推理日志自证
`rknpu driver version: 0.9.7`（ioctl 版本码 907，≥0.9.6 过线）且**无** "recommend to upgrade the driver"。

> ✅ **P5 补记（2026-11-09 关闭，含电源域引用格式事故全解；完整版见
> `RKNN移植实验报告_双事故全记录_2026-11-09.md` 第二部分）**：
> 素材集 PC `/mnt/nvme01/workplace/rknn_linux/p5-staging/`（librknnrt 2.5.0 aarch64 +
> 三个 API 头 + rknn_benchmark 源码 + cnpy/ + stb/ + RK3588 版 mobilenet_v1.rknn），
> 板上部署 `/mnt/nvme/rknn-p5/`（持久，勿再放 /tmp——tmpfs 重启即清）。
> 编译：`g++ -O2 -I. rknn_benchmark.cpp cnpy/cnpy.cpp -lz -lpthread -L. -lrknnrt -Wl,-rpath,/mnt/nvme/rknn-p5`。
> **事故**：benchmark 首跑 segfault（EXIT 139 零输出），dmesg 三次同款 oops：
> `Internal error: synchronous external abort 0x9600010, pc: rknpu_get_hw_version+0x10 [rknpu]`，
> 调用链 `__rknpu_action_ioctl → drm_ioctl` —— 用户态首个 GET_HW_VERSION ioctl 读 MMIO 总线中止。
> **排查链**：① ioctl 宏 `RKNPU_IOCTL` 本有 power_get/put 包裹，非裸读；②
> `pm_genpd_summary` 见 npu/nputop/npu1/npu2 四域全 off-0 且**零挂接消费者**、
> `genpd:` 虚拟设备计数 0 —— probe 的三次 `dev_pm_domain_attach_by_name` 全部无产出；
> ③ rmmod+modprobe 复现，dmesg 现形 **`deferred probe timeout, ignoring dependency` ×3**
> （恰三域）——依赖解析失败，内核超时放弃后 probe 裸奔；④ `pm-domains.c:1104` 实锤：
> rockchip 电源域 provider 是 **onecell 注册在 power-controller 根节点**（xlate 按 args[0]
> 查域表），**叶子节点 power-domain@9/10/11 不是 provider**；`rk3588-base.dtsi` 全部 consumer
> 正确写法为 `<&power RK3588_PD_XXX>`（controller phandle + 域 ID 一个 cell）。
> **根因**：P3 overlay 写了叶子 phandle 直引 `<&pd_npu_top>`（0 cell）→ of_genpd 永远
> -EPROBE_DEFER → 驱动 `if (!IS_ERR(virt_dev))` 静默置 NULL → `power_on` 跳过全部域
> resume → NPU 掉电态读 MMIO → synchronous external abort。vendor 0.9.8 原版同款代码
> （已 diff 证实），BSP 内核域常供电才从未暴露——主线 genpd 域真会掉电，首次咬人。
> probe 自身不读 MMIO（state_init 为 NULL），故 probe"成功"直到用户态首读才引爆。
> **修复（零驱动补丁，纯 DT）**：overlay `power-domains = <&power RK3588_PD_NPUTOP>,
> <&power RK3588_PD_NPU1>, <&power RK3588_PD_NPU2>`（include `dt-bindings/power/rk3588-power.h`，
> NPUTOP=9/NPU1=10/NPU2=11）；**`rknpu-syms.dtbo` 整体退役**（叶子注 phandle 无必要），
> `user_overlays=rknpu` 单行。重启后判据全中：deferred 消失、`genpd:` 计数 3、
> 三域挂上 `genpd:N/fdab0000.rknpu`（空闲 off-0 属正常，3s 延时关电）。
> **成果**：`rknn_api/rknnrt version: 2.5.0 …, driver version: 0.9.7`，无 upgrade 警告，
> mobilenet_v1 224×224 INT8 平均 **2.20ms / 453.97 FPS**（随机输入，Top5 无意义属预期），
> DMA 6.8MB 走 CMA 池，non-IOMMU 路线端到端闭环。编译时三条 dtc Warning
> （addr_size 默认值/interrupt-parent 继承）为无害告警，与旧版同款。

## P6 — （二里程碑）IOMMU 多进程

`iommu_dma_cookie` 布局逐字段核对（QNAP `0ff494ed` 方法）→ overlay 补 iommus phandle →
多进程并发压测。**只有需要多进程共享 NPU 时才做**，单进程量产不阻塞。

## 回滚矩阵

1. overlay 级：删 `user_overlays=rknpu` 行 reboot → rocket 三核复活（秒级，主回滚）；
2. 模块级：`rmmod rknpu`（不重启即回 rocket，若未抢占）；
3. 内核级：不动——全程零内核重编（方案 A 核心优势）；
4. 终极：PC 备份三件套（staging-1108 / 11-03 镜像 / boot-cut2 归档）。

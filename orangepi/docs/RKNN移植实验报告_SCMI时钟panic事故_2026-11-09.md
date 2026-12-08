# 实验报告：RKNN 移植 PR-C 部署触发 SCMI 时钟 SError panic

> **日期**：2026-11-09
> **平台**：Orange Pi 5 Plus（RK3588），Debian root，主线内核 `6.18.49-mykrn-cut2`
> **关联**：`RKNN移植runbook_2026-11-08.md` P3/P4 补记（本报告为完整版）
> **结论先行**：本板 ATF（Focal 时代老固件）不支持 NPU SCMI 时钟的 CLOCK_RATE_SET；
> 驱动参数 `npu_rate` 触发该路径即 SError panic。**解法 = `npu_rate=0` 彻底绕行**，
> 频率吃 bootloader 遗留 750MHz，PVTPLL 硬件自管。SCMI 时钟 ENABLE 路径实测安全。

## 1. 背景

P0-P2 完成后：vendor rknpu 0.9.7（QNAP rknpu-mainline 底座）以 out-of-tree 方式编译
出 `rknpu.ko`（884KB aarch64，零补丁）。P3 双 overlay（`rknpu-syms.dtbo` 预注入电源域
phandle + `rknpu.dtbo` 编造 vendor rknpu@fdab0000 节点、disable rocket 三核三 MMU、
vdd_npu_s0 always-on）经板上 fdtoverlay 等价干跑五项验尸全绿，PR-C 批准部署。

部署动作（全部成功）：
`rknpu.ko` → `/lib/modules/6.18.49-mykrn-cut2/updates/`（modules_install + DEPMOD）；
两 dtbo → `/boot/overlay-user/`；`orangepiEnv.txt` 加 `user_overlays=rknpu-syms rknpu`；
`/etc/modprobe.d/rknpu.conf` 写 `options rknpu npu_rate=500000000`（**事故引信，当时按
runbook PVTPLL 纪律钉 500MHz**）；`/etc/modules-load.d/rknpu.conf` 装填 `rknpu`（源码
无 MODULE_DEVICE_TABLE，udev 不自动加载，必须显式装填）。

## 2. 现象

重启后两种互斥结局，随机出现：

**结局一（boot1，幸运）**：系统正常启动。但 live devicetree 里没有 `rknpu@fdab0000`
（`/sys/firmware/devicetree/base/` 下确认不存在），rknpu 模块未加载，主线 rocket
照常加载绑定（基线 dtb 形态）—— U-Boot 那一轮没有应用 user overlay。

**结局二（boot2 起，灾难）**：systemd `Load Kernel Modules` 阶段（PID systemd-modules，
开机 5.5~7.7s）内核 panic，串口完整捕获：

```
[    5.548083] SError Interrupt on CPU6, code 0x00000000be000411 -- SError
[    5.548106] pc : smc_send_message+0x150/0x160
[    5.548162] Kernel panic - not syncing: Asynchronous SError Interrupt
[    5.548232] Call trace:
[    5.548237]  smc_send_message+0x150/0x160 (P)
[    5.548243]  do_xfer+0xc4/0x460
[    5.548247]  scmi_clock_rate_set+0xc4/0x248
[    5.548254]  scmi_clk_set_rate+0x2c/0x40
[    5.548259]  clk_change_rate+0xdc/0x410
[    5.548267]  clk_set_rate+0x3c/0xb0
[    5.548279]  rknpu_power_on+0x1c0/0x398 [rknpu]
[    5.548285]  rknpu_probe+0x538/0x840 [rknpu]
```

两次 panic trace 逐帧一致。panic 默认挂死不自动重启，断电再上电后 U-Boot 又会
成功应用 overlay → 自动加载模块 → 再次 panic → **死循环**。

## 3. 排查经过（证据链按时间序）

1. **boot1 误判排除**：最初以为 overlay 没生效是 U-Boot 通道故障。排查 boot.scr
   二进制（strings 确认 user_overlays 循环在）、env 导入机制（cma=3G 同渠道生效）、
   overlay-user 路径与文件 —— 全部正常，排除了配置面问题。
2. **串口捕获 boot3**：U-Boot 段显示两个 dtbo **应用成功无报错**
   （`Applying user provided DT overlay rknpu-syms.dtbo` / `rknpu.dtbo` 各一行，
   无 "Error applying DT overlays, restoring original DT"）→ 接着又是同一 trace 的
   panic。**推论翻转：overlay 链路是通的，雷在驱动加载之后的 probe 路径里。**
3. **trace 定位**：`rknpu_power_on → clk_set_rate → scmi_clock_rate_set →
   smc_send_message → SError`。`clk_set_rate` 的唯一来源 = modprobe.d 里的
   `npu_rate=500000000`。
4. **源码求证（PC 侧）**：`rknpu_drv.c:997`：

   ```c
   if (npu_rate && rknpu_dev->num_clks > 0) {
       int rr = clk_set_rate(rknpu_dev->clks[0].clk, npu_rate);
   ```

   **`npu_rate=0` 时整段跳过 clk_set_rate** —— 逃生门是驱动自带的。
5. **风险评估**：panic 只在"模块被加载 且 overlay 已应用"时发生。拆除
   modules-load.d/modprobe.d 两个文件后，任何开机形态都不可能再 panic
   （模块不加载；即使手动加载也不走 rate_set）。
6. **恢复执行**：板子 panic 循环无法进系统 → **SD 卡拔出插 PC**（ext4 root 分区
   UUID `0ab5955b-...` 与 cmdline rootdev 逐字吻合，零误判风险）→ 删除
   `/etc/modules-load.d/rknpu.conf` 与 `/etc/modprobe.d/rknpu.conf` → 回插开机正常。
7. **受控验证**：板子复活后手动 `modprobe rknpu`（npu_rate 缺省 0）→ **成功**：
   `Initialized rknpu 0.9.7`、`using non-iommu mode`、`card0`+`renderD128`、
   debugfs `RKNPU driver: v0.9.7`，零 panic。**同时证明 SCMI 时钟 ENABLE 路径
   在本板 ATF 上安全 —— 雷只有 RATE_SET 一颗。**
8. **持久化**：重新装填 `modules-load.d`（内容 `rknpu`）+ `modprobe.d`（仅
   `npu_rate=0` + 中文注释防手痒）→ 重启 → 开机 5.28s 自动加载全绿，连手动加载轮
   出现过的 `deferred probe timeout, ignoring dependency` ×3 都未复现。

## 4. 根因与原理

### 4.1 SCMI 时钟架构

RK3588 上 GPU/NPU/DDR 这类时钟被划归**固件管辖**：主 CPU 不直接写时钟寄存器，
而是发 `SMC` 指令（Secure Monitor Call，CPU 切入 EL3）请 ATF/TrustZone 固件里的
SCMI handler 代为操作。内核侧对应驱动是 `scmi-clk`，时钟树里的节点名如
`scmi_clk_npu`。`clk_summary` 实测佐证"bootloader 定频、ATF 托管、内核只读"：

```
scmi_clk_npu     750000000   （bootloader 遗留值，boot 时 enable 计数 0）
scmi_clk_gpu     198000000
scmi_clk_ddr    2112000000
```

### 4.2 老 ATF 的能力缺口

这块板子的 ATF 是 Focal 时代（2020 前后）镜像固件。它的 SCMI 时钟处理只实现了
当年 BSP 驱动用得到的子集：**CLOCK_ENABLE 等基础操作在，CLOCK_RATE_SET 对 NPU
时钟缺失**。内核发 RATE_SET 请求 → 固件接不住 → 系统总线报异步错误（SError，
`code 0xbe000411`）→ arm64 内核把 SError 视为机器检查级致命错误 → panic。

**为什么主线 rocket 驱动从未触发**：rocket 全程只 `clk_prepare_enable`（使能），
从不 set_rate —— RATE_SET 请求从未发出，缺口从未被踩到。移植 vendor 驱动后，
`npu_rate` 参数第一次让这条路径有了调用者。

**本质**：主线内核 + out-of-tree vendor 驱动要求固件提供超出老 ATF 实现的能力；
固件不可升级（SPI 烧录、无替代来源），解法只能是改走固件能力范围内的路径。

### 4.3 PVTPLL：为什么 750MHz 不设也行

PVTPLL（Process-Voltage-Temperature PLL）是硬件闭环：硅片根据自身工艺角、电压、
温度自动锁定实际频率，软件只需 enable 无需精确设频。vendor QNAP 补丁 `5a72678`
的设计前提（"频率固定 + 电源域上电后才动时钟"）与之一致。bootloader 遗留的
750MHz 高于原计划 500MHz，且 PVTPLL 自管电压 —— **实测可行，路线 B
（clks[0] 换 CRU CLK_NPU 钉 500MHz）无需启用**。

### 4.4 死循环放大器：modules-load.d

本次事故能成环，靠的是 `modules-load.d` 开机自动加载：probe 路径任何致命错误
（SError / panic）都会在每次开机重演，且发生在 systemd 早期，ssh 尚不可达，
唯一恢复通道是物理接触（拔卡）或串口 U-Boot 手动引导。
**教训：给 out-of-tree 新驱动装开机自动加载前，先手动 modprobe 验证一遍。**

## 5. 最终固化状态

| 项 | 状态 |
|---|---|
| `user_overlays=rknpu-syms rknpu` | 保留（U-Boot 应用已连续多 boot 成功） |
| `/etc/modules-load.d/rknpu.conf` | `rknpu`（开机自动加载，实测安全） |
| `/etc/modprobe.d/rknpu.conf` | `options rknpu npu_rate=0` + 中文注释说明雷区 |
| NPU 运行形态 | 750MHz（bootloader 遗留）+ PVTPLL 自管 + non-IOMMU + CMA 3G |
| 驱动版本 | `Initialized rknpu 0.9.7`，debugfs `v0.9.7` |

## 6. 规则沉淀（对这块板子长期有效）

1. **本板 SCMI 时钟：ENABLE 可以，RATE_SET 禁用**。任何驱动/用户态代码不得对
   `scmi_clk_*` 发起频率设置。
2. **给新 out-of-tree 驱动装 modules-load.d 前，必须先手动 modprobe 冒烟**。
3. **root 在 SD 卡上 = 永远有兜底恢复通道**：拔卡上 PC 按 UUID 认盘改文件。
4. **串口是 U-Boot/pre-kernel 状态的唯一观测窗**：断电循环前先抓串口。
5. U-Boot 的 overlay 应用存在一次孤立的非确定性失败（boot1），原因未深究，
   已无危害面（模块加载有引信开关兜底）。

## 7. 时间线摘要

| 时刻 | 事件 |
|---|---|
| 部署日 18:00 | PR-C 五步部署完成（含 npu_rate=500000000 引信） |
| boot1 | 正常启动但 overlay 未应用（孤立彩票），rocket 在位 |
| boot2 | 首次 panic（5.5s），串口捕获完整 trace |
| 排查 | boot.scr/env/路径三面排除 → 串口证实 overlay 应用成功 → trace 定位 npu_rate |
| 恢复 | SD 卡上 PC，UUID 认盘，删两引信文件，回插 |
| 验证 | 手动 modprobe 全绿（ENABLE 路径安全实锤）→ 重装填（npu_rate=0）→ 重启持久化全绿（5.28s） |

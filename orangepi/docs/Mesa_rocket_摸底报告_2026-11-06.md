# Mesa rocket 摸底报告（2026-11-06）

**问题：主线 Mesa rocket 用户态到底能让 RK3588 NPU 干多少活？**

> 侦察方式：纯线上资料核实 + 板上只读检查（未对板子做任何写操作）。
> 板子现状（已确认）：自制主线内核 6.18.49-mykrn-cut2，rocket 内核驱动已点亮，/dev/accel/accel0 三核 probe 成功。
> 板上用户态（只读 SSH 核验）：`/etc/debian_version` = bullseye/sid 混合态，Mesa 为 21.2.6（Ubuntu focal 残留），无 teflon、无 rocket。

---

## 一、Upstream 状态

### 1.1 进主线的确切版本与时间

- **代码 merge 进 Mesa main：2025-07-28**（Tomeu Vizoso 博客官宣 "Rockchip NPU driver is in mainline"）。
- **随 Mesa 25.3.0 首次发布（2025-11-14）**。之前"25.1/25.2 时代进入主线"的说法**不成立**：25.2 在 merge 时已过 branchpoint，首发版本是 25.3.0。
- 25.3.0 release notes 的 Changes 列表中 Tomeu Vizoso 共 29 个 commit，关键三条：
  - `rocket: Initial commit of a driver for Rockchip's NPU`（Gallium accel 驱动本体）
  - `pipe-loader: Load the rocket accel driver`（经 /dev/accel/* 自动发现加载）
  - `teflon: Link to the rocket driver`（TFLite delegate 后端接线）
- 同一 25.3 周期还有两条重要配套：
  - `teflon: Query drivers on what operations they support`（ml_operation_supported 回调，驱动逐算子上报支持情况，不支持的算子明确回退 CPU）
  - teflon/etnaviv 侧新增 9 个算子：Reshape、非融合 ReLU、Absolute、Logistic、Subtract、Transpose、MaxPool、StridedSlice、ResizeNearestNeighbor（其中部分 rocket 是否同步跟进需以驱动实际 ml_operation_supported 为准）
  - `ethos: Initial commit of a driver for the Arm Ethos-U65 NPU`——Tomeu 的 NPU 驱动化路线在持续扩展，说明这是长期投入而非一次性实验

### 1.2 活跃度（2025-2026）

- Mesa 当前稳定系列为 **26.2.x**（docs 侧栏最新 26.2.5），26.1.x 亦在维护。
- rocket 代码 2025 年内由 Tomeu 持续维护（其博客系列 update 1-6 全程记录）。
- 逐 commit 活跃度未能直接核验（gitlab.freedesktop.org 有反爬；GitHub mesa/mesa 镜像的 contents API 对 rocket 路径返回 404、commits 计数为 0，镜像数据不可信）。改用**发行版打包时间线**作证：Debian tracker 显示 2026-08 仍在正常打包 26.2.1-4，说明项目整体健康、rocket 作为组成部分被发行版持续接收。
- 同周期 Mesa 文档新增 "ExecuTorch backend" 用户主题——teflon 有了 ExecuTorch 后端，喂模型的入口在拓宽。

### 1.3 内核侧（板上已就位，此处仅列约束）

主线 rocket KMD 随 Linux 6.18 首发并入。关键 UAPI/实现约束（影响用户态能力上限）：
- 仅 4 个 ioctl：建 buffer、提交 job、两个 cache 维护；UAPI v1.0。
- 每 open file 独立 IOMMU domain；buffer 为 shmem GEM。
- **与 CPU 不 cache-coherent**（靠显式 cache 维护 ioctl）。
- **不支持 dma-buf import**（无法接 camera/codec 零拷贝管线）。
- 隐式同步（reservation object），无 syncobj/fence fd。
- 内核不解析命令流（命令流完全由用户态驱动生成）。
- job 超时 500ms，超时后 reset；**reset 不可靠是已知问题**（IOMMU 可能回不来、输出全白，未解决）。

---

## 二、运行时栈

### 2.1 组件关系

```
TFLite 模型 (.tflite, INT8 量化)
   │  TFLite 外部 delegate 机制
   ▼
libteflon.so  (src/gallium/targets/teflon/)  ← Mesa 自带 TFLite delegate 实现
   │  前端: src/gallium/frontends/teflon/ (图切分/编译/调度)
   ▼
Gallium rocket 驱动 (src/gallium/drivers/rocket/)  ← pipe-loader 经 /dev/accel/* 发现
   │  用户态生成命令流 + 张量布局
   ▼
/dev/accel/accel0  (主线 rocket KMD, 板上已点亮)
```

### 2.2 官方构建/运行方式（docs.mesa3d.org/teflon.html）

```bash
meson setup build -Dgallium-drivers=etnaviv,rocket -Dvulkan-drivers= -Dteflon=true
pip install tflite-runtime==2.13.0
TEFLON_DEBUG=verbose python3 classification.py \
  -m mobilenet_v1_1_224_quant.tflite \
  -e build/src/gallium/targets/teflon/libteflon.so
```

`TEFLON_DEBUG=verbose` 会逐算子打印 supported/unsupported——**这是评估任意模型能不能吃上 NPU 的第一工具**。

### 2.3 喂模型的几条路

| 路径 | 状态 | 说明 |
|------|------|------|
| TFLite delegate（libteflon.so） | 主路径，25.3 起官方支持 | 任何 TFLite INT8 模型可直接挂 delegate 试跑 |
| ExecuTorch backend | 25.3 周期新增 | PyTorch 生态入口，文档已立用户主题 |
| llama.cpp / whisper.cpp 社区 fork | 社区自建，可用 | 直接对 rocket KMD 写用户态；见 reddit r/RockchipNPU 两帖（RK3588/Turing RK1 实测）；注意 fork 一次只用 3 核中的 1 核，且默认 8 线程 CPU 反而拖性能 |
| tinygrad fork（liej6799 ops_rockchip.py） | 社区自建 | 绕过 Mesa，直连 UAPI |
| rpardini Docker 镜像 | 现成测试环境 | ghcr.io/rpardini/mesa-teflon-etnaviv-rocket-docker（Bookworm 基底，约 1.2GB），打包 mesa+teflon+tflite+模型，`docker run --privileged` 即测 |

### 2.4 性能锚点（社区实测，均为单核 @200MHz）

- MobileNetV1 INT8：约 18ms/帧；91 ips @200MHz、242.8 ips @1GHz（DVFS 全开差距 2.6 倍，但主线钉死 200MHz，见下）
- MobileNetV2：约 21ms/帧
- SSDLite-MobileDet 检测：约 48ms/帧（约 30fps 级检测 demo）

---

## 三、算子覆盖与限制

### 3.1 rocket 后端实际支持的算子

以 `ml_operation_supported` 上报 + rpardini Docker 仓库逐算子测试笔记为准：

| 算子 | 状态 | 备注 |
|------|------|------|
| CONV | 支持 | **仅 per-tensor 量化；无 dilation** |
| DWCONV（depthwise） | 支持 | 测试笔记确认 v1 变体：in 7/u8, 35/u8, 34/i32 → out 33/u8 |
| ADD | 支持 | **仅限融合进前一个 conv**（bias/残差融合），非独立算子 |
| ReLU | 支持 | 融合形式；非融合 ReLU teflon 层 25.3 起有，rocket 是否承接需实测 |
| 其他一切 | 回退 CPU | AVGPOOL、SOFTMAX、RESHAPE、全连接、LSTM、Attention 等均不在 rocket 支持集 |

rpardini MobileNetV1 实跑输出（31 算子）印证切分行为：27 个 CONV/DWCONV + RESHAPE 走加速器，AVGPOOL 与 SOFTMAX 标 unsupported 回退 CPU——最终 NPU 跑的是"27 算子子图"，首尾仍过 CPU。

### 3.2 限制清单（决定能力上限）

1. **量化形态单一**：仅 u8 per-tensor INT8。per-channel、INT4、FP16、BF16 全不支持——vendor RKNN 全都支持。
2. **无 dilation** 的 CONV：空洞卷积模型（部分分割网络）直接断。
3. **SiLU（YOLOv8 主力激活）未实现**，且从硬件接口看大概率无法加速——YOLOv8 上 NPU 只能吃到 conv 骨架。
4. **Inception 类多分支结构约 79% 算子回退 CPU**——分支多、算子杂的模型收益趋零。
5. **硬件接口是高级张量算子接口**（非通用指令流），**没有任何 Transformer/Attention 路径**；MatMul、Softmax、LayerNorm 全靠 CPU。
6. **单 job 单核**：一次提交只能占一个 NPU 核，单模型无法拆到三核并行（vendor RKNN 的 core_mask 能三核合跑）。
7. **无 dma-buf import**：相机/视频帧必须 CPU memcpy 进 NPU buffer，零拷贝管线不存在。
8. **编译慢**：MobileNetV1 子图编译实测约 17 秒（rpardini 日志），冷启动成本高，适合常驻进程不适合频繁换图。
9. **200MHz 钉死**：主线无 devfreq，>200MHz 切 power domain 会卡死 panic。性能天花板即上表单核 200MHz 数据。
10. **超时 reset 不可靠**：job 超时后 IOMMU 可能无法恢复、输出全白——生产稳定性存疑。

---

## 四、板上部署路径（OrangePi 5 Plus 现状推演）

### 4.1 现状

- 内核侧：**已完成**（6.18.49 + rocket KMD + accel0 三核）——主线栈里最难的一步已经过了。
- 用户态：板上 Mesa 21.2.6（focal 残留），**没有 teflon 前端**（teflon 2022 年才进 Mesa），离 25.3+ 差 4 年以上，升级不可行，只能并行装新 Mesa。

### 4.2 三条可行路径（按省事程度排序）

**路径 A：Debian trixie-backports 直装（最省事，待验依赖）**

- trixie-backports 有 **mesa 26.1.6-1~bpo13+1**，二进制包 **mesa-teflon-delegate** 有 arm64 预编译（包 1028.7 kB，装后约 10.9 MB）。
- 依赖门槛：`libc6 >= 2.38`、`libdrm2 >= 2.4.124-1`、libexpat1、libzstd1、zlib1g。
- 板子是 bullseye/sid 混合态，glibc/libdrm 是否满足 2.38/2.4.124 **需上板只读核验**（`ldd --version`、`dpkg -l libdrm2`）。满足则 apt 一条路到位；不满足则走 B 或 C。

**路径 B：rpardini Docker 镜像（绕开基线过旧，最快见效）**

- `docker run -it --privileged ghcr.io/rpardini/mesa-teflon-etnaviv-rocket-docker:latest`
- Bookworm 基底自备全依赖，宿主机只需有 /dev/accel/accel0 与 docker；privileged 换取设备访问。
- 适合先验证"板子能不能跑通"，再决定要不要做路径 A/C 的正式集成。

**路径 C：源码自编（可控性最好）**

- 上板装 meson/ninja/LLVM + tflite-runtime 2.13.0，按 2.2 官方命令编 rocket+teflon。
- 编译在板上做（aarch64 自举）最直接；产物就一个 libteflon.so，部署面小。

### 4.3 验证动作（均为只读/用户态，不碰内核）

1. `ls /dev/accel/accel0`（已确认存在）
2. 路径 B 起 Docker，跑 classification.py + `TEFLON_DEBUG=verbose` 看逐算子 supported
3. 拿目标模型跑 verbose，统计回退比例，再决定投入

---

## 五、能跑什么 / 不能跑什么

### 5.1 零 vendor blob 能跑（主线内核 + 主线 Mesa，理论+实测均成立）

| 类别 | 具体形态 | 预期表现 |
|------|----------|----------|
| 量化 CNN 分类 | MobileNetV1/V2 系 INT8 per-tensor | 18-21ms/帧，约 50 ips 级 |
| 轻量检测 | SSDLite-MobileDet | 约 48ms/帧，约 20-30fps |
| conv 骨架为主、分支少的自定义 TFLite INT8 模型 | 用 verbose 逐算子确认回退率低 | 收益取决于回退率 |
| whisper.cpp / llama.cpp 社区 fork | 单核、部分算子 CPU | 实验性可用，速度一般（CPU 线程分担大头） |
| ExecuTorch 模型 | 走新 backend | 同算子限制 |

### 5.2 不能跑 / 必须走 vendor RKNN + BSP 内核

| 类别 | 原因 |
|------|------|
| LLM / Transformer 推理 | 无 Attention/MatMul/Softmax 路径；rknn-llm 是 vendor 独占 |
| FP16/BF16/INT4/per-channel 量化模型 | rocket 仅 u8 per-tensor |
| 三核合跑单模型 | 无 core_mask 等价物，单 job 单核 |
| YOLOv8 全模型上 NPU | SiLU 无法加速，只吃到 conv 骨架 |
| Inception/多分支模型 | 约 79% 回退 CPU，收益趋零 |
| 相机零拷贝管线 | 无 dma-buf import |
| 高吞吐产线（>30fps 检测、>100fps 分类） | 200MHz 钉死 + 单核 + 编译慢 |
| 需要可靠超时恢复的生产场景 | reset 不可靠问题未解决 |

---

## 六、结论："实验级"定位是否成立、真实价值在哪

**"实验级"定位成立，且是 2026 年时点仍然成立的准确描述。** 证据链：算子面只有 CONV/DWCONV+融合 ADD/ReLU，其余全回退 CPU；量化形态仅 u8 per-tensor；NPU 钉死 200MHz 无 DVFS；单 job 单核；无 dma-buf import；超时 reset 不可靠；LLM 完全无路径。这些不是"差最后一个 feature"，是接口形态级的限制——rocket 硬件接口暴露的是高级张量算子，天生到不了 vendor RKNN 的覆盖面。

**但它不是玩具，真实价值有四块：**

1. **主线基线的从零到一**：全球 ARM 圈子里这是第一个"主线内核 + 主线 Mesa、零 vendor blob"的 NPU 可用路径，Tomeu 的投入是长期的（ethos U65 驱动同周期进了主线），方向有持续性。
2. **TFLite 生态直通**：任何 INT8 TFLite CNN 模型挂 delegate 即可试跑，`TEFLON_DEBUG=verbose` 逐算子可见——对量化 MobileNet/SSDLite 级模型，这是一条能真实出帧的路（18-48ms/帧，约 30fps 检测能力）。
3. **部署成本已降到 apt/docker 级**：Debian trixie-backports 有 arm64 预编译 mesa-teflon-delegate；rpardini Docker 镜像开箱即测。板子内核侧已点亮，剩余工作只在用户态，验证成本一晚以内。
4. **对这块板的现实意义**：它是"主线纯净度"的加分项和轻量分类/检测场景的可用选项，不是 vendor RKNN 的替代品。LLM、三核吞吐、FP16、YOLOv8 全模型、产线可靠性——这些仍然必须 BSP 内核 + RKNN。若目标本来就是主线内核（本板正是），rocket 让"NPU 在主线系统里至少能干活"从不可能变成可行。

**一句话**：rocket = 主线栈的 NPU 存在性证明 + 量化 CNN 的可用慢速通道 + TFLite 生态直通口；想要 vendor 级性能与覆盖，vendor RKNN 仍是唯一解。

---

## Sources

- [Tomeu Vizoso: Rockchip NPU driver is in mainline (2025-07-28)](https://blog.tomeuvizoso.net/2025/07/rockchip-npu-update-6-we-are-in-mainline.html)
- [Mesa 25.3.0 Release Notes（rocket 首发版本铁证，Tomeu 29 commits 清单）](https://docs.mesa3d.org/relnotes/25.3.0.html)
- [Mesa Teflon 官方文档（构建/运行/verbose 用法）](https://docs.mesa3d.org/teflon.html)
- [Debian mesa 打包 tracker（26.2.1-4 于 2026-08 打包，活跃度佐证）](https://tracker.debian.org/pkg/mesa)
- [Debian trixie-backports: mesa-teflon-delegate arm64 预编译包](https://packages.debian.org/trixie-backports/mesa-teflon-delegate)
- [rpardini/mesa-teflon-etnaviv-rocket-docker（Docker 环境 + MobileNetV1 逐算子 supported/unsupported 实跑日志）](https://github.com/rpardini/mesa-teflon-etnaviv-rocket-docker)
- [r/RockchipNPU: llama.cpp + whisper.cpp 主线栈讨论（4 个开源项目跑在 rocket KMD 上）](https://www.reddit.com/r/RockchipNPU/comments/1upignz/llamacpp_and_whispercpp_on_the_rk3588_npu)
- [r/RockchipNPU: Running llama.cpp, whisper.cpp and more on Mainline（Turing RK1 实测）](https://www.reddit.com/r/RockchipNPU/comments/1x0rvay/running_llamacpp_whispercpp_and_more_on_mainline)
- [techveda.live: Mainline NPU driver for RK3588（can/cannot 清单与量化数据）](https://www.techveda.live/2026/08/19/mainline-npu-driver-rk3588)

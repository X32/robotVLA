# LakeVR IMU / 姿态传输协议

- 版本：1（2026-11-29）
- 适用：LakeVR 手机 tracker 模式、手机串流模式，以及替换 iPhone IMU 的
  自定义传感器/Android/ESP32/另一台手机
- 相关实现：
  - helper：`tools/ios_vr/server.py`
  - Godot 追踪端：`scripts/phone_tracker_manager.gd`
  - Godot 串流端：`scripts/phone_vr_manager.gd`
  - iOS 参考实现：`vrProView/MotionController.swift`、`VRModel.swift`
  - 启动脚本：`run_phone_vr.sh`

## 1. 拓扑

```text
自定义 IMU / iPhone
        │  ws://<Mac-IP>:8765/ios      JSON：hello / pose / recenter
        ▼
Python helper（server.py，Mac）
        │  ws://127.0.0.1:8765/engine  JSON：phone_state / pose / recenter
        ▼
Godot PC（PhoneTrackerManager 或 PhoneVRManager）
```

- **tracker 模式**（推荐给自定义传感器）：手机/传感器只发姿态；PC 自己渲染到
  本机/外接屏，不传视频。
- **stream 模式**：手机/传感器额外接收 WebRTC 视频；自定义传感器通常不需要，
  但协议仍兼容。
- 一个 helper 同时只接受一个 `/ios` 手机连接；新连接会替换旧连接。

## 2. 连接与握手

### 2.1 建立 WebSocket

```text
ws://<Mac 局域网 IP>:8765/ios
```

可选 token（helper 以 `--token <token>` 启动时）：

```text
ws://<Mac IP>:8765/ios?token=<token>
```

连接成功后，客户端必须发送 `hello`。**自定义传感器只做追踪时必须带
`"mode":"tracker"`**；不带 mode 会被 helper 当作 stream，helper 会创建
WebRTC 并发送 offer。

```json
{"type":"hello","version":1,"device":"my-imu","mode":"tracker"}
```

helper 在 tracker 模式下回复：

```json
{"type":"tracker_ready","message":"Tracker mode"}
```

然后即可按 60Hz 发送 `pose`。tracker 模式不会发送 offer，也不会要求
answer/ICE；不要发送摄像头/音频。

### 2.2 断开与重连

- 手机/传感器断开：helper 向 `/engine` 发
  `phone_state {connected:false, mode:"tracker"}`；PC 保持最后姿态，等待重连。
- PC/engine 断开：helper 会关闭手机端 WS（“Mac left phone mode”）；传感器应
  重连，重新发 `hello`。
- 重连前不需要清除 PC 相机；PC 的 tracker 模式会继续保留当前视角。

## 3. 消息一览

### 3.1 手机/传感器 → helper（`/ios`）

| type         | 必需字段                                   | 说明                                                  |
| ------------ | ------------------------------------------ | ----------------------------------------------------- |
| `hello`    | `version`, `device`, 可选 `mode`     | 必须在连接后首先发送；tracker 必须 `mode:"tracker"` |
| `pose`     | `q:[x,y,z,w]`, 可选 `t`                | 姿态四元数；`t` 为 epoch 毫秒；PC 当前不依赖 `t`  |
| `recenter` | —                                         | 请求 PC 以当前朝向为新基准，并重置本地参考            |
| `answer`   | `sdp`,`sdpType`                        | 仅 stream 模式，回应 WebRTC offer                     |
| `ice`      | `candidate`,`sdpMid`,`sdpMLineIndex` | 仅 stream 模式                                        |
| `bye`      | —                                         | 主动断开                                              |
| `ping`     | —                                         | helper 回 `pong`                                    |

`pose` 示例：

```json
{"type":"pose","q":[0.0,0.0174,0.0,0.99985],"t":1732950000123}
```

- `q` 必须是归一化四元数，顺序 `[x,y,z,w]`。
- 先发 `x,y,z,w` 中的小数；不要发字符串。
- 60Hz（每 16.7ms 一条）是推荐值；60Hz 屏不需要超过 60–90Hz。
- 发送端应保证“最新姿态优先”；如果 WS 发送慢，丢弃旧样本，不要排队。

### 3.2 helper → 手机/传感器（`/ios`）

| type              | 字段                                       | 说明                                       |
| ----------------- | ------------------------------------------ | ------------------------------------------ |
| `tracker_ready` | `message`                                | tracker 模式握手完成                       |
| `offer`         | `sdp`,`sdpType`                        | 仅 stream 模式                             |
| `ice`           | `candidate`,`sdpMid`,`sdpMLineIndex` | 仅 stream 模式                             |
| `recenter`      | —                                         | PC 请求手机重置参考（对应 PC 的 `R` 键） |
| `error`         | `message`                                | 错误；可能需要重连                         |
| `pong`          | —                                         | 回应 ping                                  |

`status` 为保留类型（当前 helper 不主动发送）；自定义客户端忽略未知类型即可。

自定义传感器在 tracker 模式只需处理 `recenter`：把当前绝对姿态重新记为
参考；不要重启传感器。

### 3.3 helper → PC（`/engine`）

| type            | 字段                                | 说明                                        |
| --------------- | ----------------------------------- | ------------------------------------------- |
| `phone_state` | `connected:bool`, `mode:"tracker" | "stream"`                                   |
| `pose`        | `q:[x,y,z,w]`, `t`              | helper 原样转发手机/传感器的 pose           |
| `recenter`    | —                                  | 转发手机的 recenter（helper 也用于通知 PC） |

`error` 为保留类型；PC 端可以忽略未知类型。

PC 的 `PhoneTrackerManager` 会打印：

```text
PHONE_TRACKER phone_connected=true
PHONE_TRACKER_STATS pose_hz=61.5 phone=true ws_open=true
```

### 3.4 PC → helper（`/engine`）

| type         | 说明                                       |
| ------------ | ------------------------------------------ |
| 二进制 JPEG  | 仅 stream 模式，Godot 发给 helper 的视频帧 |
| `recenter` | 请求手机重置参考                           |
| `shutdown` | 结束手机会话                               |
| `ping`     | helper 回 `pong`                         |

## 4. 姿态四元数约定（重要）

PC 的相机应用逻辑在 `scripts/island_view_camera.gd`：

```gdscript
var next_basis := (Basis(qDelta) * _remote_base_basis).orthonormalized()
```

即：

- `qDelta` 是**相对最近一次 recenter 的世界旋转**；
- PC 用 `qDelta` 左乘进入模式时的基准相机朝向；
- `qDelta = identity` 表示保持进入时的视角；
- 只旋转，没有位置/6DoF；位置仍由 PC 键盘移动。

### 4.1 iOS 参考实现

iOS 的 CoreMotion 姿态是 Z-up 设备坐标；参考实现：

```text
q_camera = R_x(-90°) * q_device * R_z(-90°)   # Z-up -> Y-up，并处理 landscapeRight
q_delta  = q_camera * q_reference^-1           # recenter 时记录 q_reference
```

发送的 `q` 就是 `q_delta`。raw gyro 积分采用同样的变换；Tracker 面板的
`X/Y/Z` 符号开关用于修正轴方向（当前默认 `X+ Y− Z+`，pitch/roll 可单独翻转）。

### 4.2 自定义传感器的替换方式

两种都可以：

1. **直接发送相对四元数**：传感器自己维护 `q_reference`，每次 recenter 时
   更新；发送 `q_delta`。这是最小改动的方式。
2. **发送绝对姿态**：在桥接进程里用与 iOS 相同的
   `R_x(-90°) * q_device * R_z(-90°)` 转成相机姿态，再乘
   `q_reference^-1` 后发送。

验收运动：

- 左右转头：PC 视角左右旋转；
- 抬头/低头：PC 视角上下旋转，方向与真机一致；
- 左右歪头：地平线 roll 方向与真机一致；
- 按 Recenter（或发送 `recenter`）后，当前视角作为零位，不应跳变。

如果某个轴方向相反，在传感器/桥接的坐标转换里修正轴符号，不要改 PC 的
`apply_remote_quaternion`；PC 对所有传感器使用同一套约定。

## 5. 传感器替换最小客户端

以下 Python 示例只演示协议；`read_imu_camera_quaternion()` 需要替换成你的
传感器读取代码（应是非阻塞/独立线程，避免 60Hz 循环被阻塞）。

```python
import asyncio
import json
import time
import websockets

def qmul(a, b):
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return [
        aw*bx + ax*bw + ay*bz - az*by,
        aw*by - ax*bz + ay*bw + az*bx,
        aw*bz + ax*by - ay*bx + az*bw,
        aw*bw - ax*bx - ay*by - az*bz,
    ]

def qconj(q):
    return [-q[0], -q[1], -q[2], q[3]]

def qnorm(q):
    n = (q[0]**2 + q[1]**2 + q[2]**2 + q[3]**2) ** 0.5
    return [v / n for v in q] if n > 1e-9 else [0, 0, 0, 1]

async def main():
    uri = "ws://192.168.4.30:8765/ios"
    async with websockets.connect(uri) as ws:
        await ws.send(json.dumps({
            "type": "hello", "version": 1,
            "device": "my-imu", "mode": "tracker",
        }))

        reference = None  # [x,y,z,w]，相机坐标

        async def receiver():
            nonlocal reference
            async for raw in ws:
                msg = json.loads(raw)
                if msg.get("type") == "recenter":
                    reference = None  # 下一帧重新设参考

        recv_task = asyncio.create_task(receiver())
        try:
            while True:
                q_abs = qnorm(read_imu_camera_quaternion())
                if reference is None:
                    reference = q_abs
                q_delta = qnorm(qmul(q_abs, qconj(reference)))
                await ws.send(json.dumps({
                    "type": "pose",
                    "q": q_delta,
                    "t": int(time.time() * 1000),
                }))
                await asyncio.sleep(1 / 60)
        finally:
            recv_task.cancel()

# asyncio.run(main())
```

注意：

- `read_imu_camera_quaternion()` 返回**相机坐标**（Y-up，-Z forward）的
  绝对姿态；如果你的传感器是 Z-up 或 Euler，先按第 4 节转换。
- 发送的是 `q_delta`，不是绝对姿态；recenter 时把 `reference` 置空即可。
- 请使用 `websockets` 等支持 WebSocket 的库；不要用 HTTP 轮询。
- 发送循环要保持 60Hz；WebSocket 发送慢时丢弃旧姿态，不要积压。
- helper 关闭连接后要自动重连，并重新发送 `hello`。

## 6. 追踪模式与串流模式的差异

| 项目       | tracker                                          | stream                                |
| ---------- | ------------------------------------------------ | ------------------------------------- |
| hello.mode | `"tracker"`                                    | 省略或 `"stream"`                   |
| WebRTC     | 不建立                                           | helper 发 offer，手机回 answer/ICE    |
| 视频       | 无                                               | H.264/VP8                             |
| JSON pose  | 有                                               | 有                                    |
| `/stats` | `phone_mode:"tracker"`, `engine_frames:0`    | `phone_mode:"stream"`               |
| PC 端      | `PhoneTrackerManager`（单目/保留 SBS，外接屏） | `PhoneVRManager`（强制 SBS + 推流） |

自定义传感器做 tracker 时绝对不要发 `mode:"stream"`，否则 helper 会等待
WebRTC answer，虽然 pose 仍会转发，但会多一个无用的会话。

## 7. 调试与验收

```bash
# helper 状态
curl -s http://127.0.0.1:8765/stats

# 预期（tracker + 自定义传感器）
# {"phone_connected":true,"phone_mode":"tracker","tracker":true,
#  "engine_frames":0,"phone_ws":true,"engine_ws":true,...}
```

PC 端：

```bash
./run_phone_vr.sh --tracker
```

日志应出现：

```text
PHONE_TRACKER phone_connected=true
PHONE_TRACKER_STATS pose_hz=60.x phone=true ws_open=true
```

- 频率验收：60Hz 屏约 60Hz；当前 iPhone X + raw gyro 实测约 61.5Hz。
- 方向验收：左右/上下/歪头分别检查；必要时在传感器坐标转换中翻转轴。
- 断线验收：断开传感器 → PC 保持最后视角；重连 → pose 恢复。
- 不要用 `DEMO_SHOT`；它不进入实时输入模式。

## 8. 限制与安全

- 仅支持 3DoF 旋转；没有位置/6DoF、镜头畸变、音频、手柄。
- `q` 是相对四元数；如果传感器输出绝对姿态，必须自行计算 recenter 参考。
- 当前只为局域网设计：无 TLS、无账号系统；可加 helper `--token`，但客户端
  当前需要自己把 token 拼到 `/ios?token=...`。不要暴露到公网。
- 一个 helper 只服务一个手机/传感器；新连接会替换旧连接。
- 频率不是越高越好：显示上限 60Hz 时 60–90Hz 足够；更高频率只会增加
  PC/网络负担。

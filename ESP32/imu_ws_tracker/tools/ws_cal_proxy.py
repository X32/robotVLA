#!/usr/bin/env python3
"""ws_cal_proxy.py —— LakeVR 校正代理: 传感器 → [实时校正] → 真 helper

在 VR 里热调姿态映射, 不用反复改固件重烧:
    传感器 ──ws──→ 本代理(:8765/ios) ──q'=A⊗q⊗B──→ 真 helper(--helper)
                      │
                      └─ 网页控制台 http://<本机>:8777/ : 72 种预设(24旋转×
                         共轭/左乘/右乘)实时切换, 实时欧拉角(校正前后)、Hz。

用法:
    python3 ws_cal_proxy.py [--helper ws://192.168.4.30:8765/ios]

⚠ 端口 8765 与调试服务器互斥: 跑代理时先停 ws_debug_server.py。
固件 HELPER_URI 指向本机( ws://<本机IP>:8765/ios ), VR_FIX_DIR=9。
找到正确预设后, 把控制台显示的 A/B 折回固件常量, 撤掉代理直连。
"""
import asyncio, itertools, json, math, sys, threading
import websockets

HELPER = "ws://192.168.4.30:8765/ios"
PORT_SENSOR = 8765      # 传感器接入
PORT_HTTP   = 8777      # 控制台页面
PORT_CTRL   = 8778      # 控制台 WS


# ---------------- 四元数/旋转工具 [x,y,z,w] ----------------
def qmul(a, b):
    ax, ay, az, aw = a; bx, by, bz, bw = b
    return (aw*bx + ax*bw + ay*bz - az*by,
            aw*by - ax*bz + ay*bw + az*bx,
            aw*bz + ax*by - ay*bx + az*bw,
            aw*bw - ax*bx - ay*by - az*bz)


def qconj(q): return (-q[0], -q[1], -q[2], q[3])


def mat2quat(M):
    tr = M[0][0] + M[1][1] + M[2][2]
    if tr > 0:
        S = math.sqrt(tr + 1) * 2
        q = [(M[2][1]-M[1][2])/S, (M[0][2]-M[2][0])/S, (M[1][0]-M[0][1])/S, 0.25*S]
    elif M[0][0] > M[1][1] and M[0][0] > M[2][2]:
        S = math.sqrt(1 + M[0][0] - M[1][1] - M[2][2]) * 2
        q = [0.25*S, (M[0][1]+M[1][0])/S, (M[0][2]+M[2][0])/S, (M[2][1]-M[1][2])/S]
    elif M[1][1] > M[2][2]:
        S = math.sqrt(1 + M[1][1] - M[0][0] - M[2][2]) * 2
        q = [(M[0][1]+M[1][0])/S, 0.25*S, (M[1][2]+M[2][1])/S, (M[0][2]-M[2][0])/S]
    else:
        S = math.sqrt(1 + M[2][2] - M[0][0] - M[1][1]) * 2
        q = [(M[0][2]+M[2][0])/S, (M[1][2]+M[2][1])/S, 0.25*S, (M[1][0]-M[0][1])/S]
    n = math.sqrt(sum(v*v for v in q))
    return tuple(v/n for v in q)


def qeuler(q):
    x, y, z, w = q
    sp = max(-1.0, min(1.0, 2*(w*y - z*x)))
    return (math.degrees(math.atan2(2*(w*x+y*z), 1-2*(x*x+y*y))),
            math.degrees(math.asin(sp)),
            math.degrees(math.atan2(2*(w*z+x*y), 1-2*(y*y+z*z))))


def det3(M):
    return (M[0][0]*(M[1][1]*M[2][2]-M[1][2]*M[2][1])
          - M[0][1]*(M[1][0]*M[2][2]-M[1][2]*M[2][0])
          + M[0][2]*(M[1][0]*M[2][1]-M[1][1]*M[2][0]))


AXIS = "xyz"


def mat_name(M):
    """x→+y, y→+z, z→+x 风格命名"""
    parts = []
    for i in range(3):
        for j in range(3):
            if M[i][j]:
                parts.append(f"{AXIS[i]}→{'+' if M[i][j] > 0 else '-'}{AXIS[j]}")
    return ",".join(parts)


# 24 个轴对齐旋转 → 预设: 共轭/左乘/右乘
ROTATIONS = []
for perm in itertools.permutations(range(3)):
    for signs in itertools.product((1, -1), repeat=3):
        M = [[0]*3 for _ in range(3)]
        for i, p in enumerate(perm):
            M[i][p] = signs[i]
        if det3(M) == 1:
            ROTATIONS.append((mat_name(M), mat2quat(M)))

# Y 轴旋转排前面(偏航已对, 优先试), 180°优先级高
def _ykey(item):
    name = item[0]
    yinv = "y→-y" in name
    yfixed = "y→+y" in name
    return (0 if yfixed or yinv else 1, name.count("-"))
ROTATIONS.sort(key=_ykey)

QI = (0.0, 0.0, 0.0, 1.0)
PRESETS = [{"id": 0, "grp": "原始", "name": "不校正 (raw)", "A": QI, "B": QI}]
for name, q in ROTATIONS:
    PRESETS.append({"grp": "共轭", "name": f"conj {name}", "A": q, "B": qconj(q)})
for name, q in ROTATIONS:
    PRESETS.append({"grp": "左乘", "name": f"L {name}", "A": q, "B": QI})
for name, q in ROTATIONS:
    PRESETS.append({"grp": "右乘", "name": f"R {name}", "A": QI, "B": q})
# 逆+左乘族: q' = A ⊗ q⁻¹ —— 治 helper 侧镜像型轴映射(det=-1), 普通旋转修不掉
for name, q in ROTATIONS:
    PRESETS.append({"grp": "逆+左乘(镜像修正)", "name": f"inv L {name}",
                    "inv": True, "A": q, "B": QI})
for i, p in enumerate(PRESETS):
    p["id"] = i
    p.setdefault("inv", False)


# ---------------- 代理状态 ----------------
cur = {"A": QI, "B": QI, "inv": False, "name": "不校正 (raw)", "id": 0}
sensor_ws = None     # 传感器连接
helper_ws = None     # 上游 helper 连接
sensor_hello = None  # 传感器的 hello 原文(上游重连后重放, helper 要求首条=hello)
ctrl_clients = set()
stats = {"n": 0, "t": 0.0, "eul": (0, 0, 0), "eul_fix": (0, 0, 0), "drop": 0}


async def ctrl_broadcast(msg):
    if not ctrl_clients:
        return
    data = json.dumps(msg)
    for c in list(ctrl_clients):
        try:
            await c.send(data)
        except Exception:
            ctrl_clients.discard(c)


async def relay_helper_to_sensor(hws):
    """helper → 传感器: 原样转发 (tracker_ready / recenter / ...); 断开触发重连"""
    global helper_ws
    try:
        async for raw in hws:
            sw = sensor_ws
            if sw:
                try:
                    await sw.send(raw)
                except Exception:
                    pass
                if '"recenter"' in raw:
                    print("↺ recenter 已透传给传感器")
    except Exception:
        pass
    finally:
        if helper_ws is hws:
            helper_ws = None
        try:
            await hws.close()
        except Exception:
            pass
        print("🔌 上游 helper 断开, 由守护任务 1s 后重连")


async def upstream_keeper():
    """上游守护: 传感器在线而 helper 掉线时, 每 1s 重连, 成功后重放 hello"""
    global helper_ws
    while True:
        await asyncio.sleep(1)
        if sensor_ws is None:
            if helper_ws is not None:      # 传感器走了, 上游一并收掉等回来
                try:
                    await helper_ws.close()
                except Exception:
                    pass
                helper_ws = None
            continue
        if helper_ws is None:
            try:
                # ping_interval=None: websockets 默认 20s ping + 等 pong, helper 不回 pong
                # 会周期性 keepalive 断线(表象="上游总是断开"), 关掉客户端 ping
                hws = await websockets.connect(HELPER, open_timeout=5,
                                               ping_interval=None, ping_timeout=None)
            except Exception as e:
                print(f"⏳ 连不上 helper({e}), 1s 后重试")
                continue
            helper_ws = hws
            if sensor_hello:               # helper 新连接必须先收 hello
                try:
                    await hws.send(sensor_hello)
                except Exception:
                    pass
            asyncio.ensure_future(relay_helper_to_sensor(hws))
            print(f"🔗 上游已连(或重连) {HELPER}, hello 已重放")


async def sensor_handler(ws):
    """传感器侧: 收 pose 施加校正转发; helper 掉线时丢弃并等守护任务重连"""
    global sensor_ws, sensor_hello
    sensor_ws = ws
    sensor_hello = None
    peer = getattr(ws, "remote_address", ("?", "?"))
    print(f"📱 传感器接入 {peer}, 上游 {HELPER} 由守护任务连接")
    last_t = 0.0
    try:
        async for raw in ws:
            if '"hello"' in raw:
                sensor_hello = raw
            t0 = asyncio.get_event_loop().time()
            is_pose = '"pose"' in raw
            if is_pose:
                try:
                    m = json.loads(raw)
                    q = tuple(float(v) for v in m["q"])
                    qf = qmul(qmul(cur["A"], qconj(q) if cur["inv"] else q), cur["B"])
                    stats["eul"] = qeuler(q)
                    stats["eul_fix"] = qeuler(qf)
                    stats["n"] += 1
                    dt = t0 - last_t
                    if last_t and dt >= 5.0:
                        hz = stats["n"] / dt
                        stats["n"] = 0; last_t = t0
                        await ctrl_broadcast({"hz": round(hz, 1),
                                              "eul": [round(v, 1) for v in stats["eul"]],
                                              "eul_fix": [round(v, 1) for v in stats["eul_fix"]],
                                              "preset": cur["name"],
                                              "up": helper_ws is not None})
                    elif not last_t:
                        last_t = t0
                    m["q"] = list(qf)
                    raw = json.dumps(m)
                except Exception:
                    pass
            hws = helper_ws
            if hws:
                try:
                    await hws.send(raw)
                except Exception:
                    stats["drop"] += 1      # 刚断的瞬间, 守护任务马上会重连
            elif is_pose:
                stats["drop"] += 1
                if t0 - last_t >= 5.0:     # 无上游时控制台照常喂欧拉
                    await ctrl_broadcast({"eul": [round(v, 1) for v in stats["eul"]],
                                          "eul_fix": [round(v, 1) for v in stats["eul_fix"]],
                                          "preset": cur["name"], "up": False})
                    last_t = t0
    except websockets.ConnectionClosed:
        pass
    finally:
        print("❎ 传感器断开, 等待重连(板子 2s 自动回)")
        sensor_ws = None


async def ctrl_handler(ws):
    ctrl_clients.add(ws)
    try:
        await ws.send(json.dumps({"preset": cur["name"],
                                  "presets": [{"id": p["id"], "grp": p["grp"], "name": p["name"]}
                                              for p in PRESETS]}))
        async for raw in ws:
            try:
                m = json.loads(raw)
            except Exception:
                continue
            pid = m.get("preset_id")
            if pid is None:
                continue
            for p in PRESETS:
                if p["id"] == pid:
                    cur.update(A=p["A"], B=p["B"], inv=p["inv"], name=p["name"], id=p["id"])
                    print(f"🎛 校正切换 → {p['name']}  inv={p['inv']} "
                          f"A={[round(v,3) for v in p['A']]} B={[round(v,3) for v in p['B']]}")
                    await ctrl_broadcast({"preset": cur["name"]})
                    break
    except websockets.ConnectionClosed:
        pass
    finally:
        ctrl_clients.discard(ws)


# ---------------- 控制台页面 ----------------
HTML = """<!DOCTYPE html>
<html lang="zh">
<head>
<meta charset="utf-8">
<title>VR 校正代理控制台</title>
<style>
  body { margin:0; background:#101418; color:#e6e6e6;
         font:14px/1.5 system-ui,sans-serif; padding:16px; }
  h2 { margin:0 0 10px; font-size:16px; }
  #cur { color:#7fd08a; font-size:15px; margin:8px 0; }
  select { width:420px; max-width:90vw; padding:6px; background:#2a2f36;
           color:#eee; border:1px solid #444; border-radius:6px; }
  button { padding:6px 16px; background:#2a2f36; color:#eee;
           border:1px solid #444; border-radius:6px; cursor:pointer; }
  .quick button { margin:2px 4px 2px 0; }
  #stat { margin-top:10px; color:#9ab; font-family:monospace; }
</style>
</head>
<body>
<h2>🎛 VR 校正代理 — 戴好头显后逐个试, 动作全对为止</h2>
<div class="quick">
  快捷: <button onclick="set(0)">raw</button>
  <button onclick="find('conj','y→-y')">conj Ry180</button>
  <button onclick="find('共轭','y→-y')">conj Ry180*</button>
  <button onclick="find('共轭','x→z,y→-x')">conj 交换XY</button>
</div>
<div id="cur">当前: 加载中…</div>
<select id="sel" size="12" onchange="set(this.value)"></select>
<div id="stat">等待 pose…</div>
<script>
"use strict";
let ws;
function connect() {
  ws = new WebSocket("ws://" + location.hostname + ":8778");
  ws.onopen = () => document.getElementById("cur").textContent = "已连控制台";
  ws.onclose = () => { setTimeout(connect, 1000); };
  ws.onmessage = (ev) => {
    const m = JSON.parse(ev.data);
    if (m.presets) {
      const sel = document.getElementById("sel");
      let grp = "";
      for (const p of m.presets) {
        if (p.grp !== grp) { grp = p.grp;
          const og = document.createElement("optgroup");
          og.label = grp === "原始" ? "原始" : grp + " (q' = A ⊗ q ⊗ B)";
          og.id = "og-" + grp; sel.appendChild(og); }
        const o = document.createElement("option");
        o.value = p.id; o.textContent = p.name;
        document.getElementById("og-" + grp).appendChild(o);
      }
    }
    if (m.preset) document.getElementById("cur").textContent = "当前: " + m.preset;
    if (m.eul !== undefined)
      document.getElementById("stat").textContent =
        "原始欧拉 " + m.eul.map(v=>v.toFixed(0)).join(",") + "°  →  校正后 " +
        (m.eul_fix||[]).map(v=>v.toFixed(0)).join(",") + "°" +
        (m.hz ? "   " + m.hz + "Hz" : "");
  };
}
function set(id) { if (ws && ws.readyState === 1) ws.send(JSON.stringify({preset_id: +id})); }
function find(grp, namePart) {
  for (const o of document.querySelectorAll("#sel option"))
    if (o.textContent.includes(namePart)) { o.selected = true; set(o.value); return; }
}
connect();
</script>
</body>
</html>
"""


def _http_serve(port, html_bytes):
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a): pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(html_bytes)))
            self.end_headers()
            self.wfile.write(html_bytes)

    try:
        ThreadingHTTPServer(("0.0.0.0", port), H).serve_forever()
    except OSError as e:
        print(f"⚠ 控制台端口 {port} 被占: {e}")


async def main(helper):
    global HELPER
    HELPER = helper
    threading.Thread(target=_http_serve, args=(PORT_HTTP, HTML.encode("utf-8")),
                     daemon=True).start()
    asyncio.ensure_future(upstream_keeper())
    async with websockets.serve(sensor_handler, "0.0.0.0", PORT_SENSOR), \
               websockets.serve(ctrl_handler, "0.0.0.0", PORT_CTRL):
        print(f"校正代理: 传感器 → ws://0.0.0.0:{PORT_SENSOR}/ios → 校正 → {HELPER}")
        print(f"🎛 控制台: http://localhost:{PORT_HTTP}/  (VR 里戴着头显切预设)")
        await asyncio.Future()


if __name__ == "__main__":
    if "--helper" in sys.argv:
        HELPER = sys.argv[sys.argv.index("--helper") + 1]
    try:
        asyncio.run(main(HELPER))
    except KeyboardInterrupt:
        pass

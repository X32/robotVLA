#!/usr/bin/env python3
"""ws_debug_server.py —— LakeVR tracker 协议调试 helper (IMU_PROTOCOL.md §2/§3)

/ios 端点最小实现: hello 握手、pose 统计(Hz/归一化校验/欧拉打印)、recenter 注入、
ping/pong; 附带浏览器 3D 立方体姿态可视化 (Canvas 软件渲染, 无外部依赖)。

用法:
    python3 ws_debug_server.py [--port 8765]

端口 (P=--port, 默认 8765):
    P   ws://…:8765/ios   传感器连接 (hello/pose/recenter/ping)
    P+1 UDP :8766         控制副通道: 'r'=注入 recenter, 'q'=退出
    P+2 HTTP :8767        可视化页面: 浏览器打开 http://<PC_IP>:8767/
    P+3 WS   :8768        浏览器推流 (收 {"q":[…]}) / 点按钮发 "recenter"
"""
import asyncio, json, math, os, socket, sys, threading, time
import websockets

POSE_WIN = 5.0      # 统计窗口 s
PRINT_EVERY = 2.0   # 姿态打印间隔 s


def qmul(a, b):
    ax, ay, az, aw = a; bx, by, bz, bw = b
    return (aw*bx + ax*bw + ay*bz - az*by,
            aw*by - ax*bz + ay*bw + az*bx,
            aw*bz + ax*by - ay*bx + az*bw,
            aw*bw - ax*bx - ay*by - az*bz)


def qeuler(q):  # ZYX deg, [x,y,z,w]
    x, y, z, w = q
    sp = max(-1.0, min(1.0, 2*(w*y - z*x)))
    return (math.degrees(math.atan2(2*(w*x + y*z), 1 - 2*(x*x + y*y))),
            math.degrees(math.asin(sp)),
            math.degrees(math.atan2(2*(w*z + x*y), 1 - 2*(y*y + z*z))))


class Session:
    def __init__(self, ws, path, peer):
        self.ws = ws; self.path = path; self.peer = peer; self.device = "?"
        self.pose_n = 0; self.win_t = time.monotonic(); self.win_n = 0
        self.q_abs = (0, 0, 0, 1)   # 相对 recenter 的姿态(相机系)
        self.recn = 0; self.bad_norm = 0
        self.pr_t = time.monotonic()

    def feed(self, q):
        # §3.2: q_delta = q_camera * q_ref⁻¹, PC 直接用(参考系在 recenter 时重置)。
        # 服务端 ref=identity → q_abs 就是 q_delta 本身, 不做逐帧累积!
        self.q_abs = q
        n = math.sqrt(sum(v*v for v in q))
        if abs(n - 1) > 0.02:
            self.bad_norm += 1


s = None  # 当前会话(新连接替换旧连接)
view_clients = set()   # 浏览器推流客户端


async def send_recenter():
    if s:
        s.recn += 1
        s.q_abs = (0, 0, 0, 1)
        await s.ws.send(json.dumps({"type": "recenter"}))
        print(f"↺ 已发 recenter #{s.recn}")


class Ctrl(asyncio.DatagramProtocol):   # UDP 副通道, 不占 /ios
    def connection_made(self, transport):
        self.tr = transport

    def datagram_received(self, data, addr):
        c = data.decode(errors="replace").strip().lower()
        if c == "r" and s:
            asyncio.ensure_future(send_recenter())
        elif c == "q":
            os._exit(0)


async def _safe_send(ws, payload):
    try:
        await ws.send(payload)
    except Exception:
        pass


def push_pose(q):
    """把最新 q 转发给所有浏览器 (62Hz 小消息, 逐个 fire-and-forget)"""
    if not view_clients:
        return
    payload = json.dumps({"q": list(q)})
    for c in list(view_clients):
        asyncio.get_running_loop().create_task(_safe_send(c, payload))


async def view_handler(ws):
    view_clients.add(ws)
    try:
        async for raw in ws:          # 浏览器: "recenter" 或 {"cal":step}
            if raw == "recenter":
                await send_recenter()
                continue
            try:
                m = json.loads(raw)
            except Exception:
                continue
            if isinstance(m, dict) and "cal" in m and s:
                step = int(m["cal"])
                await s.ws.send(json.dumps({"type": "cal_mount", "step": step}))
                print(f"🛠 → 转发 cal_mount step={step} 给传感器")
    except websockets.ConnectionClosed:
        pass
    finally:
        view_clients.discard(ws)


async def handler(ws):
    global s
    path = getattr(getattr(ws, "request", None), "path", "/ios")
    peer = getattr(ws, "remote_address", ("?", "?"))
    try:
        hello_raw = await asyncio.wait_for(ws.recv(), timeout=10)
    except Exception as e:
        print(f"⏳ 连接 {peer} 未在 10s 内发 hello({e}), 关闭")
        await ws.close(); return
    try:
        hello = json.loads(hello_raw)
    except Exception:
        await ws.close(); return
    if hello.get("type") != "hello":
        await ws.send(json.dumps({"type": "error", "message": "first message must be hello"}))
        await ws.close(); return
    s = Session(ws, path, peer)
    s.device = hello.get("device", "?")
    print(f"📱 hello: device={s.device} version={hello.get('version')} "
          f"mode={hello.get('mode')} path={path} 来自 {peer}")
    if hello.get("mode") != "tracker":
        print("⚠ mode≠tracker: 真 helper 会走 stream/WebRTC; 调试服务器照常回 tracker_ready")
    await ws.send(json.dumps({"type": "tracker_ready", "message": "Tracker mode"}))
    try:
        async for raw in ws:
            try:
                msg = json.loads(raw)
            except Exception:
                continue
            t = msg.get("type")
            if t == "pose":
                q = msg.get("q")
                if not isinstance(q, list) or len(q) != 4:
                    s.bad_norm += 1; continue
                s.feed(tuple(float(v) for v in q))
                s.pose_n += 1; s.win_n += 1
                push_pose(s.q_abs)
                now = time.monotonic()
                if now - s.win_t >= POSE_WIN:
                    print(f"📊 pose {s.win_n/(now-s.win_t):5.1f}Hz (总{s.pose_n}) "
                          f"归一化异常{s.bad_norm} recenter{s.recn}")
                    s.win_t = now; s.win_n = 0
                if now - s.pr_t >= PRINT_EVERY:
                    r, p, y = qeuler(s.q_abs)
                    print(f"   绝对姿态(相机系欧拉): roll={r:7.1f}° pitch={p:7.1f}° yaw={y:7.1f}°")
                    s.pr_t = now
            elif t == "ping":
                await ws.send(json.dumps({"type": "pong"}))
            elif t in ("cal_ack", "cal_result", "cal_nack", "cal_cleared"):
                print(f"🛠 板端回执: {raw[:140]}")
                fwd = json.dumps({"cal": msg})
                for c in list(view_clients):
                    asyncio.get_running_loop().create_task(_safe_send(c, fwd))
            elif t == "recenter":
                s.recn += 1; s.q_abs = (0, 0, 0, 1)
                print(f"↺ 传感器主动 recenter #{s.recn}")
            elif t == "bye":
                print("👋 bye"); break
            # 其它类型忽略 (协议 §3.1)
    except websockets.ConnectionClosed as e:
        print(f"🔌 断开({e})")
    finally:
        if s is not None and s.ws is ws:
            print("❎ 会话结束, 等待新连接(新连接替换旧连接)")
            s = None


# ---------------- 可视化页面 (HTTP + Canvas 软件渲染立方体) ----------------

VIEW_HTML = """<!DOCTYPE html>
<html lang="zh">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>IMU 姿态可视化</title>
<style>
  body { margin:0; background:#101418; color:#e6e6e6; font:14px/1.4 system-ui,sans-serif;
         height:100vh; display:flex; flex-direction:column; }
  #bar { padding:10px 14px; display:flex; gap:12px 18px; align-items:center; flex-wrap:wrap; }
  #dot { width:10px; height:10px; border-radius:50%; background:#555; }
  canvas { flex:1; display:block; }
  button { padding:6px 16px; font-size:14px; background:#2a2f36; color:#eee;
           border:1px solid #444; border-radius:6px; cursor:pointer; }
  button:hover { background:#3a4048; }
</style>
</head>
<body>
<div id="bar">
  <div id="dot"></div><span id="stat">连接中…</span>
  <span id="hz">– Hz</span>
  <span id="eul">–</span>
  <span style="flex:1"></span>
  <button onclick="cal(1)">🛠 标定① 水平静止</button>
  <button onclick="cal(2)">🛠 标定② 低头90°静止</button>
  <button onclick="cal(0)">🗑 清除标定</button>
  <button onclick="recenter()">↺ Recenter</button>
  <span id="calstat"></span>
</div>
<canvas id="cv"></canvas>
<script>
"use strict";
const cv = document.getElementById("cv"), ctx = cv.getContext("2d");
let q = [0,0,0,1], lastT = -1e9, hz = 0, cnt = 0, cntT = 0;

/* ---- WS: 页面端口 P+2, 推流 WS 在 P+3 (= 页面端口+1) ---- */
let ws;
function setStat(t, c) {
  document.getElementById("stat").textContent = t;
  document.getElementById("dot").style.background = c;
}
function connect() {
  const p = parseInt(location.port || "80");
  ws = new WebSocket("ws://" + location.hostname + ":" + (p + 1));
  ws.onopen  = () => setStat("已连接", "#46a758");
  ws.onclose = () => { setStat("断开,1s后重连", "#e5484d"); setTimeout(connect, 1000); };
  ws.onmessage = (ev) => {
    const m = JSON.parse(ev.data);
    if (m.cal) {
      const c = m.cal, t = c.type || "?";
      setCal(t === "cal_result" ? "✅ q_mount=[" + c.q_mount.map(v=>v.toFixed(3)).join(",") + "] (已存NVS)"
           : t === "cal_ack"    ? "✅ 姿态①完成 → 摆姿态②"
           : t === "cal_cleared"? "🗑 已清除"
           : "❌ " + (c.reason || t));
      return;
    }
    if (!m.q || m.q.length !== 4) return;
    q = m.q;
    const now = performance.now();
    cnt++;
    if (now - cntT >= 1000) {
      hz = cnt * 1000 / (now - cntT); cnt = 0; cntT = now;
      document.getElementById("hz").textContent = hz.toFixed(1) + " Hz";
    }
    lastT = now;
  };
}
function recenter() { if (ws && ws.readyState === 1) ws.send("recenter"); }
function setCal(t) { document.getElementById("calstat").textContent = t; }
function cal(step) {
  if (ws && ws.readyState === 1) {
    ws.send(JSON.stringify({cal: step}));
    setCal(step ? "⏳ 标定中…保持静止 ~1.5s" : "⏳ 清除中…");
  }
}

/* ---- 四元数 [x,y,z,w] → 3x3 旋转矩阵 ---- */
function q2m(q) {
  const [x,y,z,w] = q;
  return [
    [1-2*(y*y+z*z), 2*(x*y-z*w),   2*(x*z+y*w)],
    [2*(x*y+z*w),   1-2*(x*x+z*z), 2*(y*z-x*w)],
    [2*(x*z-y*w),   2*(y*z+x*w),   1-2*(x*x+y*y)]
  ];
}
function mulM(R, v) {
  return [R[0][0]*v[0]+R[0][1]*v[1]+R[0][2]*v[2],
          R[1][0]*v[0]+R[1][1]*v[1]+R[1][2]*v[2],
          R[2][0]*v[0]+R[2][1]*v[1]+R[2][2]*v[2]];
}
function euler(q) {
  const [x,y,z,w] = q;
  const sp = Math.max(-1, Math.min(1, 2*(w*y - z*x)));
  return [Math.atan2(2*(w*x+y*z), 1-2*(x*x+y*y)),
          Math.asin(sp),
          Math.atan2(2*(w*z+x*y), 1-2*(y*y+z*z))].map(r => r*180/Math.PI);
}

/* ---- 几何: 立方体顶点/面/坐标轴 ----
   索引 = 4*i_sx + 2*i_sy + i_sz, i = (坐标+1)/2 */
const V = [[-1,-1,-1],[-1,-1,1],[-1,1,-1],[-1,1,1],
           [ 1,-1,-1],[ 1,-1,1],[ 1,1,-1],[ 1,1,1]];
const F = [
  { vi:[4,6,7,5], n:[ 1,0,0], c:[229,72,77]  },   // +X 红
  { vi:[0,2,3,1], n:[-1,0,0], c:[143,43,47]  },   // -X 暗红
  { vi:[2,3,7,6], n:[0, 1,0], c:[70,167,88]  },   // +Y 绿
  { vi:[0,1,5,4], n:[0,-1,0], c:[43,106,58]  },   // -Y 暗绿
  { vi:[1,7,5,3], n:[0,0, 1], c:[62,143,221] },   // +Z 蓝
  { vi:[0,4,6,2], n:[0,0,-1], c:[43,90,143]  }    // -Z 暗蓝
];
const AX = [["X", 1.9, 0, 0, "#ff5b60"],
            ["Y", 0, 1.9, 0, "#5dd06e"],
            ["Z", 0, 0, 1.9, "#6cb0f0"]];
const CAM = 4.2;

function render() {
  requestAnimationFrame(render);
  const now = performance.now();
  if (now - lastT > 800) setStat("无数据", "#d08700");

  const w = cv.clientWidth, h = cv.clientHeight;
  if (cv.width !== w*devicePixelRatio || cv.height !== h*devicePixelRatio) {
    cv.width = w*devicePixelRatio; cv.height = h*devicePixelRatio;
  }
  ctx.setTransform(devicePixelRatio, 0, 0, devicePixelRatio, 0, 0);
  ctx.fillStyle = "#101418"; ctx.fillRect(0, 0, w, h);

  const scale = Math.min(w, h) * 0.30, cx = w/2, cy = h/2;
  const R = q2m(q);
  function proj(v) {
    const zc = CAM - v[2];
    const s = scale * CAM / zc;
    return [cx + v[0]*s, cy - v[1]*s, zc];
  }

  /* 地面网格 (静态, 最底层) */
  ctx.strokeStyle = "rgba(255,255,255,0.07)"; ctx.lineWidth = 1;
  for (let g = -3; g <= 3; g++) {
    const a = proj([-3,-2,g]), b = proj([3,-2,g]), c = proj([g,-2,-3]), d = proj([g,-2,3]);
    ctx.beginPath(); ctx.moveTo(a[0],a[1]); ctx.lineTo(b[0],b[1]);
    ctx.moveTo(c[0],c[1]); ctx.lineTo(d[0],d[1]); ctx.stroke();
  }

  /* 画素: 6 面 + 3 轴, 按深度从远到近 (painter) */
  const items = [];
  for (const f of F) {
    const pts = f.vi.map(i => proj(mulM(R, V[i])));
    const depth = (pts[0][2]+pts[1][2]+pts[2][2]+pts[3][2]) / 4;
    const n = mulM(R, f.n);
    const light = Math.max(0, n[0]*0.3 + n[1]*0.8 + n[2]*0.5);
    const b = 0.55 + 0.45*light;
    items.push({ depth, draw: () => {
      ctx.beginPath(); ctx.moveTo(pts[0][0], pts[0][1]);
      for (let i = 1; i < 4; i++) ctx.lineTo(pts[i][0], pts[i][1]);
      ctx.closePath();
      ctx.fillStyle = "rgb(" + f.c.map(v => Math.round(v*b)).join(",") + ")";
      ctx.fill();
      ctx.strokeStyle = "rgba(0,0,0,0.35)"; ctx.lineWidth = 1.5; ctx.stroke();
    }});
  }
  for (const [lab, dx, dy, dz, col] of AX) {
    const a = proj([0,0,0]), b = proj([dx,dy,dz]);
    items.push({ depth: (a[2]+b[2])/2 + 0.001, draw: () => {
      ctx.strokeStyle = col; ctx.lineWidth = 3;
      ctx.beginPath(); ctx.moveTo(a[0],a[1]); ctx.lineTo(b[0],b[1]); ctx.stroke();
      ctx.fillStyle = col; ctx.font = "bold 15px system-ui";
      ctx.fillText(lab, b[0]+5, b[1]+5);
    }});
  }
  items.sort((p, r) => r.depth - p.depth);
  for (const it of items) it.draw();

  const [r, p, y] = euler(q);
  document.getElementById("eul").textContent =
    "roll " + r.toFixed(1) + "\\u00b0  pitch " + p.toFixed(1) + "\\u00b0  yaw " + y.toFixed(1) + "\\u00b0";
}
render();
connect();
</script>
</body>
</html>
"""


def _http_serve(port, html_bytes):
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(html_bytes)))
            self.end_headers()
            self.wfile.write(html_bytes)

    try:
        ThreadingHTTPServer(("0.0.0.0", port), H).serve_forever()
    except OSError as e:
        print(f"⚠ 可视化页面端口 {port} 被占: {e} (WS 调试不受影响)")


def start_view_page(port):
    threading.Thread(target=_http_serve, args=(port, VIEW_HTML.encode("utf-8")),
                     daemon=True).start()


def local_ip():
    try:
        sck = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sck.connect(("192.168.4.1", 53))    # 不实际发包, 只取路由源地址
        ip = sck.getsockname()[0]
        sck.close()
        return ip
    except Exception:
        return "127.0.0.1"


async def main(port):
    loop = asyncio.get_running_loop()
    await loop.create_datagram_endpoint(Ctrl, local_addr=("127.0.0.1", port + 1))
    start_view_page(port + 2)
    async with websockets.serve(view_handler, "0.0.0.0", port + 3), \
               websockets.serve(handler, "0.0.0.0", port):
        ip = local_ip()
        print(f"调试 helper 监听 ws://0.0.0.0:{port}/ios | recenter 注入: UDP {port+1} 发 'r' | 退出: 发 'q'")
        print(f"🧊 可视化: 浏览器打开 http://{ip}:{port+2}/  (本机 http://localhost:{port+2}/)")
        await asyncio.Future()


if __name__ == "__main__":
    port = 8765
    if "--port" in sys.argv:
        port = int(sys.argv[sys.argv.index("--port") + 1])
    try:
        asyncio.run(main(port))
    except KeyboardInterrupt:
        pass

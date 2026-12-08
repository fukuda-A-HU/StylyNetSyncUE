#!/usr/bin/env python3
"""E2E of the UE 5.8 STYLY NetSync plugin: real UE clients + the official STYLY server + the official Python client.

Run on Windows (see README.md):

    uv run --no-project --with styly-netsync-server==0.17.5 --with psutil python Tests\\UE\\run_ue_e2e.py

What it does
  1. starts the official server (uvx styly-netsync-server@0.17.5) on non-default ports;
  2. starts two headless UE clients (A, B) with the scripted test runner (Source/StylyNetSyncSample/NetSyncTestRunner.cpp)
     plus one offline UE client, and joins the official Python client to the same room;
  3. checks (a)-(h) of the scenario list below from the UE logs ("NSTEST event=..." lines) and the Python client;
  4. terminates everything and verifies that no child process / listening port is left.

The UE clients never get a server address: they must find the server through the discovery port (auto discovery).
All motion patterns are functions of the UTC unix time (Source/StylyNetSyncSample/NetSyncTestPattern.h), so this script
evaluates the same formulas without any synchronization channel.
"""
import argparse
import bisect
import json
import math
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
import traceback
import uuid
from datetime import datetime

from styly_netsync.client import net_sync_manager
from styly_netsync.types import client_transform_data, transform_data

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
UPROJECT = os.path.join(ROOT, "StylyNetSyncSample.uproject")

CONTROL, TRANSFORM, PUB, DISCOVERY, REST = 29555, 29557, 29556, 29999, 29800
RUN_ID = uuid.uuid4().hex[:6]
ROOM = "ue_e2e_%s" % RUN_ID

FLOOR_BIT = 64
FLOOR_ID_TEXT = "0x1234ABCD"
FLOOR_VAR = "@system:movingFloor"
OBJECT_ID = 0x00ABCDEF

# Quantisation of the wire format: int24 @ 0.01 m absolute + int16 @ 0.005 m relative => about 1.1 cm; rotation 1 deg.
POS_TOL_CM = 3.0
FLOOR_POS_TOL_CM = 4.0
YAW_TOL_DEG = 2.0

# --------------------------------------------------------------------------------------------
# Results
# --------------------------------------------------------------------------------------------
RESULTS = []  # (group, ok, text)
GROUP = ["?"]
NOTES = []


def check(cond, text):
    RESULTS.append((GROUP[0], bool(cond), text))
    print(("  PASS  " if cond else "  FAIL  ") + text, flush=True)
    return bool(cond)


def note(text):
    NOTES.append((GROUP[0], text))
    print("  NOTE  " + text, flush=True)


def group(name):
    GROUP[0] = name
    print("\n== %s" % name, flush=True)


# --------------------------------------------------------------------------------------------
# Time / pattern (must mirror NetSyncTestPattern.h)
# --------------------------------------------------------------------------------------------
PATTERN_PERIOD = 8.0
FLOOR_PERIOD = 12.0
FLOOR_YAW_PERIOD = 16.0


def phase(t, period):
    return 2.0 * math.pi * math.fmod(t, period) / period


def head_rel(t):
    """Head relative to the pawn root (UE cm / deg)."""
    p = phase(t, PATTERN_PERIOD)
    return (200.0 + 50.0 * math.sin(p), 0.0, 160.0), 60.0 * math.cos(p)


def object_pos(t, owner):
    return (300.0, 100.0 * owner, 100.0 + 30.0 * math.sin(phase(t, PATTERN_PERIOD)))


def wrap180(a):
    return (a + 180.0) % 360.0 - 180.0


def unity_quat_yaw(q):
    x, y, z, w = q
    n = math.sqrt(x * x + y * y + z * z + w * w) or 1.0
    x, y, z, w = x / n, y / n, z / n, w / n
    return math.degrees(math.atan2(2.0 * (w * y + z * x), 1.0 - 2.0 * (y * y + z * z)))


def unity_to_ue(pos):
    """Wire (Unity) metres (x right, y up, z forward) -> UE centimetres (X forward, Y right, Z up)."""
    return (pos[2] * 100.0, pos[0] * 100.0, pos[1] * 100.0)


def dist(a, b):
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))


def hexs(text):
    return text.encode("utf-8").hex() if text else "-"


def unhex(token):
    return "" if token == "-" else bytes.fromhex(token).decode("utf-8")


# --------------------------------------------------------------------------------------------
# Process management (Windows)
# --------------------------------------------------------------------------------------------
PROCS = []  # (name, Popen)


def kill_tree(pid):
    subprocess.run(["taskkill", "/F", "/T", "/PID", str(pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def cleanup_all():
    for _, p in list(PROCS):
        if p.poll() is None:
            kill_tree(p.pid)


def spawn(name, args, **kw):
    p = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=kw.pop("stdout", subprocess.DEVNULL),
                         stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NEW_PROCESS_GROUP, **kw)
    PROCS.append((name, p))
    return p


def graceful_close(p, timeout=30.0):
    """WM_CLOSE (taskkill without /F); falls back to killing the tree."""
    if p.poll() is not None:
        return "already-exited(%s)" % p.returncode
    subprocess.run(["taskkill", "/PID", str(p.pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        p.wait(timeout)
        return "closed(%s)" % p.returncode
    except subprocess.TimeoutExpired:
        kill_tree(p.pid)
        try:
            p.wait(10)
        except subprocess.TimeoutExpired:
            pass
        return "killed-after-timeout"


def tcp_open(port):
    try:
        socket.create_connection(("127.0.0.1", port), 0.3).close()
        return True
    except OSError:
        return False


def udp_in_use(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.bind(("0.0.0.0", port))
        return False
    except OSError:
        return True
    finally:
        s.close()


# --------------------------------------------------------------------------------------------
# UE log reader
# --------------------------------------------------------------------------------------------
class UELog:
    def __init__(self, name, path):
        self.name = name
        self.path = path
        self.events = []
        self._pos = 0
        self._buf = b""

    def poll(self):
        try:
            with open(self.path, "rb") as f:
                f.seek(self._pos)
                data = f.read()
        except OSError:
            return
        if not data:
            return
        self._pos += len(data)
        self._buf += data
        *lines, self._buf = self._buf.split(b"\n")
        for raw in lines:
            line = raw.decode("utf-8", errors="replace").rstrip("\r")
            i = line.find("NSTEST event=")
            if i < 0:
                continue
            tokens = line[i + len("NSTEST "):].split()
            kv = {}
            for tok in tokens:
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    kv[k] = v
            ev = {"event": kv.pop("event", "?"), "kv": kv, "line": line}
            ev["t"] = float(kv["t"]) if "t" in kv else None
            self.events.append(ev)

    def find(self, name, pred=None):
        self.poll()
        return [e for e in self.events if e["event"] == name and (pred is None or pred(e))]

    def wait(self, name, pred=None, timeout=60.0, proc=None):
        end = time.time() + timeout
        while time.time() < end:
            r = self.find(name, pred)
            if r:
                return r[0]
            if proc is not None and proc.poll() is not None:
                self.poll()
                r = self.find(name, pred)
                return r[0] if r else None
            time.sleep(0.2)
        return None

    def raw_lines(self, needle):
        try:
            with open(self.path, "rb") as f:
                return [l.decode("utf-8", errors="replace") for l in f.read().split(b"\n") if needle.encode() in l]
        except OSError:
            return []


def vec(text):
    return tuple(float(x) for x in text.split(","))


class Traj:
    """Time series of float tuples with linear interpolation (yaw entries are unwrapped by the caller)."""

    def __init__(self):
        self.t = []
        self.v = []

    def add(self, t, v):
        if self.t and t <= self.t[-1]:
            return
        self.t.append(t)
        self.v.append(v)

    def at(self, t):
        if not self.t or t < self.t[0] or t > self.t[-1]:
            return None
        i = bisect.bisect_right(self.t, t)
        if i >= len(self.t):
            return self.v[-1]
        t0, t1 = self.t[i - 1], self.t[i]
        a = (t - t0) / (t1 - t0) if t1 > t0 else 0.0
        return tuple(p + (q - p) * a for p, q in zip(self.v[i - 1], self.v[i]))


def unwrap_yaw_series(values):
    out, prev = [], None
    for y in values:
        if prev is not None:
            y = prev + wrap180(y - prev)
        out.append(y)
        prev = y
    return out


# --------------------------------------------------------------------------------------------
# Official Python client wrapper (as in Tests/Standalone/e2e/run_e2e.py)
# --------------------------------------------------------------------------------------------
def td(pos, rot=(0.0, 0.0, 0.0, 1.0)):
    return transform_data(pos_x=pos[0], pos_y=pos[1], pos_z=pos[2], rot_x=rot[0], rot_y=rot[1], rot_z=rot[2], rot_w=rot[3])


class Py:
    def __init__(self, room):
        self.room = room
        self.m = net_sync_manager(server="tcp://127.0.0.1", dealer_port=CONTROL, transform_port=TRANSFORM, sub_port=PUB,
                                  room=room, auto_dispatch=True)
        self.rpcs, self.gvars, self.cvars, self.connected, self.disconnected = [], [], [], [], []
        self.lock = threading.Lock()
        self.m.on_rpc_received.add_listener(lambda s, f, a: self._rec(self.rpcs, (time.time(), s, f, list(a))))
        self.m.on_global_variable_changed.add_listener(lambda n, o, v: self._rec(self.gvars, (time.time(), n, o, v)))
        self.m.on_client_variable_changed.add_listener(lambda c, n, o, v: self._rec(self.cvars, (time.time(), c, n, o, v)))
        self.m.on_avatar_connected.add_listener(lambda c: self._rec(self.connected, (time.time(), c)))
        self.m.on_client_disconnected.add_listener(lambda c: self._rec(self.disconnected, (time.time(), c)))
        self.running = False
        self.pose = None
        self.seq = 0
        self.watch = {}  # clientNo -> [(t_first_seen, flags, head_pos, head_rot)]
        self.last_seq = {}

    def _rec(self, lst, item):
        with self.lock:
            lst.append(item)

    def snap(self, lst):
        with self.lock:
            return list(lst)

    def start(self, head_pos, head_rot):
        self.m.start()
        self.running = True
        self.pose = client_transform_data(device_id=self.m.device_id, flags=2 | 4, pose_seq=1, physical=td((0, 0, 0)),
                                          head=td(head_pos, head_rot), right_hand=td((0, 0, 0)), left_hand=td((0, 0, 0)), virtuals=[])
        threading.Thread(target=self._send_loop, daemon=True).start()
        threading.Thread(target=self._watch_loop, daemon=True).start()

    def _send_loop(self):
        while self.running:
            self.seq = (self.seq + 1) & 0xFFFF
            self.pose.pose_seq = self.seq
            try:
                self.m.send_transform(self.pose)
            except Exception:
                pass
            time.sleep(0.1)

    def _watch_loop(self):
        """Polls the pose of every watched client every 10 ms and records when a new pose (pose_seq) was first seen."""
        while self.running:
            for cno in list(self.watch.keys()):
                try:
                    c = self.m.get_client_transform_data(cno)
                except Exception:
                    c = None
                if c is None or not c.head:
                    continue
                key = (c.pose_seq, c.flags)
                if self.last_seq.get(cno) == key:
                    continue
                self.last_seq[cno] = key
                h = c.head
                with self.lock:
                    self.watch[cno].append((time.time(), c.flags, (h.pos_x, h.pos_y, h.pos_z), (h.rot_x, h.rot_y, h.rot_z, h.rot_w)))
            time.sleep(0.01)

    def watch_client(self, cno):
        with self.lock:
            self.watch.setdefault(cno, [])

    def samples(self, cno):
        with self.lock:
            return list(self.watch.get(cno, []))

    def stop(self):
        self.running = False
        try:
            self.m.stop()
        except Exception:
            pass


def wait_until(pred, timeout=10.0, interval=0.05):
    end = time.time() + timeout
    while time.time() < end:
        try:
            v = pred()
        except Exception:
            v = None
        if v:
            return v
        time.sleep(interval)
    return None


# --------------------------------------------------------------------------------------------
# Matching helper: which time tau (within [t - max_lag, t + lead]) makes predict(tau) match the observation?
# --------------------------------------------------------------------------------------------
def best_match(t_obs, pos_obs, yaw_obs, predict, max_lag, lead=0.03, step=0.01, extra=None):
    best = None
    tau = t_obs - max_lag
    while tau <= t_obs + lead:
        p = predict(tau) if extra is None else predict(tau, extra)
        if p is not None:
            pos, yaw = p
            perr = dist(pos, pos_obs)
            yerr = abs(wrap180(yaw - yaw_obs))
            cost = perr + 0.5 * yerr
            if best is None or cost < best[0]:
                best = (cost, perr, yerr, t_obs - tau)
        tau += step
    return best


def evaluate(samples, predict, max_lag, pos_tol, yaw_tol=YAW_TOL_DEG):
    """samples: [(t_obs, pos_ue, yaw_ue[, extra])]; with extra, predict(tau, extra) is called. Returns error statistics."""
    n = ok = 0
    perrs, yerrs, lags = [], [], []
    for s in samples:
        t, pos, yaw = s[:3]
        b = best_match(t, pos, yaw, predict, max_lag, extra=s[3] if len(s) > 3 else None)
        if b is None:
            continue
        n += 1
        perrs.append(b[1])
        yerrs.append(b[2])
        lags.append(b[3])
        if b[1] <= pos_tol and b[2] <= yaw_tol:
            ok += 1
    perrs.sort()
    lags.sort()
    return {"n": n, "ok": ok, "max_pos": max(perrs) if perrs else None, "med_pos": perrs[len(perrs) // 2] if perrs else None,
            "max_yaw": max(yerrs) if yerrs else None, "lag_min": lags[0] if lags else None, "lag_max": lags[-1] if lags else None}


def fmt_eval(r):
    if not r["n"]:
        return "no samples"
    return "%d/%d samples within tolerance (pos err median %.2f cm / max %.2f cm, yaw err max %.2f deg, data age %.2f..%.2f s)" % (
        r["ok"], r["n"], r["med_pos"], r["max_pos"], r["max_yaw"], r["lag_min"], r["lag_max"])


def pass_rate(r, min_n, rate=0.9):
    return r["n"] >= min_n and r["ok"] >= rate * r["n"]


# --------------------------------------------------------------------------------------------
# UE launch
# --------------------------------------------------------------------------------------------
def ue_args(editor, name, log_path, extra):
    return [editor, UPROJECT, "/Engine/Maps/Entry", "-game", "-nullrhi", "-nosound", "-unattended", "-windowed", "-log",
            "-FORCELOGFLUSH", "-abslog=" + log_path, "-ResX=640", "-ResY=360", "-NetSyncAutoTest=" + name,
            "-NetSyncDeviceId=ue-e2e-%s-%s" % (RUN_ID, name)] + extra


def server_command(uvx, server_version):
    return [uvx, "--exclude-newer", "5 days", "--exclude-newer-package", "styly-netsync-server=2999-12-31",
            "styly-netsync-server@" + server_version,
            "--control-port", str(CONTROL), "--transform-port", str(TRANSFORM), "--pub-port", str(PUB),
            "--server-discovery-port", str(DISCOVERY), "--rest-api-port", str(REST)]


# --------------------------------------------------------------------------------------------
# Main scenario
# --------------------------------------------------------------------------------------------
# After an owner change the copy of the object must show the new owner's pose within CONVERGE_MAX_S and must not
# move backwards (away from the new owner's pose) by more than REWIND_MAX_CM. Values: see tests/UE/README.md.
CONVERGE_MAX_S = 0.8
REWIND_MAX_CM = 2.0
OBJ_MATCH_LAG_S = 1.0


def object_transition(copy_log, copy_name, copy_client_no, ev):
    """One ownership change seen by a non-owner copy: time until the object matches the new owner's pattern
    (and stays matched for 1 s) and the largest backwards step along that pattern (cm). None if not applicable."""
    new_owner = int(ev["kv"]["new"])
    prev_owner = int(ev["kv"]["prev"])
    if new_owner == 0 or new_owner == copy_client_no:
        return None
    t_change = ev["t"]
    nxt = [e["t"] for e in copy_log.find("ownership_changed") if e["t"] > t_change + 1e-6]
    t_end = nxt[0] if nxt else float("inf")
    objs = [e for e in copy_log.find("object") if t_change <= e["t"] < t_end and int(e["kv"]["owner"]) == new_owner]
    pts = []  # (t, matched, tau, perr)
    for e in objs:
        b = best_match(e["t"], vec(e["kv"]["pos"]), 0.0, lambda tau: (object_pos(tau, new_owner), 0.0), OBJ_MATCH_LAG_S)
        if b is None:
            continue
        pts.append((e["t"], b[1] <= POS_TOL_CM, e["t"] - b[3], b[3]))
    result = {"name": copy_name, "new": new_owner, "prev": prev_owner, "n": len(pts), "converge": None, "rewind_cm": 0.0, "rewind_s": 0.0, "retreat_cm": 0.0, "lag_min": None, "lag_max": None}
    if not pts:
        return result
    # Retreat: the distance to the new owner's Y (= 100 * clientNo) must not grow again once it started to shrink.
    ydist = [abs(vec(e["kv"]["pos"])[1] - 100.0 * new_owner) for e in objs]
    run_min = float("inf")
    for d in ydist:
        run_min = min(run_min, d)
        result["retreat_cm"] = max(result["retreat_cm"], d - run_min)
    for i, (t, ok, tau, lag) in enumerate(pts):
        if not ok:
            continue
        tail = [q for q in pts[i:] if q[0] <= t + 1.0]
        if tail and all(q[1] for q in tail) and (tail[-1][0] - t >= 0.8 or pts[-1][0] - t < 0.8):
            result["converge"] = t - t_change
            break
    conv_t = None if result["converge"] is None else t_change + result["converge"]
    matched = [q for q in pts if q[1]]
    for (t0, _, tau0, _), (t1, _, tau1, _) in zip(matched, matched[1:]):
        if tau1 < tau0:
            result["rewind_s"] = max(result["rewind_s"], tau0 - tau1)
            result["rewind_cm"] = max(result["rewind_cm"], dist(object_pos(tau0, new_owner), object_pos(tau1, new_owner)))
    if conv_t is not None:
        lags = [q[3] for q in matched if q[0] >= conv_t]
        if lags:
            result["lag_min"], result["lag_max"] = min(lags), max(lags)
    return result


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--engine", default=r"C:\Program Files\Epic Games\UE_5.8")
    ap.add_argument("--out", default=None, help="output directory for logs and report (default: <project>\\Saved\\UEE2E\\<timestamp>)")
    ap.add_argument("--server-version", default="0.17.5")
    ap.add_argument("--ue-start-timeout", type=float, default=600.0, help="seconds to wait for the UE clients to become Ready")
    ap.add_argument("--duration", type=float, default=150.0, help="safety exit time of the UE clients (seconds)")
    ap.add_argument("--skip-offline", action="store_true")
    args = ap.parse_args()

    out = args.out or os.path.join(ROOT, "Saved", "UEE2E", datetime.now().strftime("%Y%m%d-%H%M%S"))
    os.makedirs(out, exist_ok=True)
    editor = os.path.join(args.engine, "Engine", "Binaries", "Win64", "UnrealEditor.exe")
    uvx = shutil.which("uvx")
    print("run id %s, room %s, output %s" % (RUN_ID, ROOM, out))
    if not os.path.exists(editor) or not uvx:
        print("UnrealEditor.exe or uvx not found")
        return 2

    # Preconditions: ports free, no stale UE editor on this project (would lock DLLs / share logs).
    busy = [p for p in (CONTROL, TRANSFORM, PUB, REST) if tcp_open(p)] + ([DISCOVERY] if udp_in_use(DISCOVERY) else [])
    if busy:
        print("ports already in use: %s" % busy)
        return 2

    py = None
    exit_codes = {}
    try:
        # ---------------- server ----------------
        group("setup")
        server_log = open(os.path.join(out, "server.log"), "wb")
        server = spawn("server", server_command(uvx, args.server_version), stdout=server_log)
        ok = wait_until(lambda: tcp_open(CONTROL), 120, 0.5)
        check(ok, "official server %s listening on control port %d" % (args.server_version, CONTROL))
        if not ok:
            return 1
        time.sleep(1.0)

        # ---------------- python client first (joins the room, sends a known pose) ----------------
        py = Py(ROOM)
        py_head = ((1.0, 1.5, 2.0), (0.0, math.sin(math.radians(15.0)), 0.0, math.cos(math.radians(15.0))))  # yaw 30 deg
        py.start(*py_head)
        pno = wait_until(lambda: py.m.is_ready and py.m.client_no, 20)
        check(bool(pno), "official Python client connected and Ready (clientNo %s)" % pno)

        # ---------------- UE clients ----------------
        logs = {n: UELog(n, os.path.join(out, "ue_%s.log" % n)) for n in ("A", "B", "OFF")}
        common = ["-NetSyncRoom=" + ROOM, "-NetSyncDiscoveryPort=%d" % DISCOVERY, "-NetSyncTestPeers=2",
                  "-NetSyncTestDuration=%g" % args.duration]
        uea = spawn("ueA", ue_args(editor, "A", logs["A"].path, common + ["-NetSyncTestY=0", "-NetSyncTestRole=A"]))
        ueb = spawn("ueB", ue_args(editor, "B", logs["B"].path, common + ["-NetSyncTestY=300", "-NetSyncTestRole=B"]))
        ueo = None
        if not args.skip_offline:
            ueo = spawn("ueOFF", ue_args(editor, "OFF", logs["OFF"].path,
                                         ["-NetSyncOffline", "-NetSyncTestRole=Offline", "-NetSyncTestDuration=25", "-NetSyncRoom=" + ROOM + "_off"]))

        group("(a) Ready / clientNo / auto discovery")
        t0 = time.time()
        rdy = {}
        for n, proc in (("A", uea), ("B", ueb)):
            rdy[n] = logs[n].wait("ready", timeout=max(1.0, args.ue_start_timeout - (time.time() - t0)), proc=proc)
        print("  (UE start to Ready took %.0f s)" % (time.time() - t0))
        if not (rdy["A"] and rdy["B"]):
            check(False, "both UE clients became Ready (A=%s B=%s)" % (bool(rdy["A"]), bool(rdy["B"])))
            for n in ("A", "B"):
                logs[n].poll()
                print("  --- tail of UE %s NSTEST/NetSync lines ---" % n)
                for l in logs[n].raw_lines("NetSync")[-15:]:
                    print("   ", l)
            return 1
        ano, bno = int(rdy["A"]["kv"]["clientNo"]), int(rdy["B"]["kv"]["clientNo"])
        adev, bdev = rdy["A"]["kv"]["device"], rdy["B"]["kv"]["device"]
        check(ano > 0 and bno > 0 and ano != bno and pno not in (ano, bno), "UE A, UE B and the Python client have distinct clientNo (A=%d B=%d py=%d)" % (ano, bno, pno))
        check(logs["A"].find("manager_spawned")[0]["kv"]["discoveryPort"] == str(DISCOVERY),
              "UE was started without ServerAddress and only the discovery port %d: connection to the server on non-default ports %d/%d/%d means auto discovery worked" % (DISCOVERY, CONTROL, TRANSFORM, PUB))
        check(py.m.get_client_no(adev) == ano and py.m.get_client_no(bdev) == bno, "Python client maps the UE device ids to the same clientNo (A=%s B=%s)" % (adev, bdev))
        py.watch_client(ano)
        py.watch_client(bno)

        # ---------------- wait for the script ----------------
        # Python RPC / variables once both UEs are Ready and the room is settled.
        time.sleep(2.0)
        py_text = "Pythonから \"こんにちは\" it's a\\b, 日本語 ok"
        py.m.rpc("py_hello", [py_text, "py"])
        py.m.set_global_variable("g_py", "値-py-\"q\"")
        py.m.set_client_variable(pno, "c_py", "クライアント-py")

        print("  waiting for the scripted scenario of UE A (about 30 s)...")
        done = logs["A"].wait("script_done", timeout=180, proc=uea)
        check(done is not None, "UE A finished its script (RPC, variables, object ownership, moving floor)")
        time.sleep(4.0)  # let the last samples arrive
        for l in logs.values():
            l.poll()

        # ---------------- (b) Python sees the UE heads ----------------
        a_self, b_self = Traj(), Traj()
        a_onfloor = []
        yaws = unwrap_yaw_series([float(e["kv"]["yaw"]) for e in logs["A"].find("self")])
        for e, yw in zip(logs["A"].find("self"), yaws):
            kv = e["kv"]
            hx, hy, hz = vec(kv["head"])
            fx, fy, fz = vec(kv["floor"]) if kv["floor"] != "-" else (0.0, 0.0, 0.0)
            a_self.add(e["t"], (hx, hy, hz, yw, fx, fy, fz, float(kv["fyaw"])))
            a_onfloor.append((e["t"], int(kv["onfloor"])))
        board_t = [e["t"] for e in logs["A"].find("floor_boarded")]
        leave_t = [e["t"] for e in logs["A"].find("floor_left")]

        def a_world(tau):
            v = a_self.at(tau)
            return None if v is None else ((v[0], v[1], v[2]), v[3])

        def a_local(tau):
            v = a_self.at(tau)
            if v is None:
                return None
            fy = math.radians(v[7])
            dx, dy, dz = v[0] - v[4], v[1] - v[5], v[2] - v[6]
            lx = dx * math.cos(fy) + dy * math.sin(fy)
            ly = -dx * math.sin(fy) + dy * math.cos(fy)
            return ((lx, ly, dz), v[3] - v[7])

        def near_transition(t, margin):
            return any(abs(t - x) < margin for x in board_t + leave_t)

        def analytic(y_offset):
            def f(tau):
                p, yaw = head_rel(tau)
                return ((p[0], p[1] + y_offset, p[2]), yaw)
            return f

        group("(b) head pose seen by the official client (Unity metres/axes) vs the known UE pattern")
        sa, sb = py.samples(ano), py.samples(bno)
        wa = [(t, unity_to_ue(p), unity_quat_yaw(q)) for t, fl, p, q in sa if not fl & FLOOR_BIT and (not board_t or t < board_t[0] - 1.0)]
        wb = [(t, unity_to_ue(p), unity_quat_yaw(q)) for t, fl, p, q in sb if not fl & FLOOR_BIT]
        r = evaluate(wa, analytic(0.0), 0.7, POS_TOL_CM)
        check(pass_rate(r, 40), "UE A head (before it boards the floor) equals the analytic pattern X=200+50sin, Y=0, Z=160, yaw=60cos: " + fmt_eval(r))
        r = evaluate(wb, analytic(300.0), 0.7, POS_TOL_CM)
        check(pass_rate(r, 40), "UE B head (Y offset 300) equals the analytic pattern over the whole run: " + fmt_eval(r))
        # raw conversion spot check: one sample, wire values and the UE values they stand for
        if wb:
            t, p, q = [(s[0], s[2], s[3]) for s in sb if not s[1] & FLOOR_BIT][len(wb) // 2]
            note("raw sample of UE B at the official client: Unity pos=(%.3f, %.3f, %.3f) m -> UE (X=%.1f, Y=%.1f, Z=%.1f) cm, yaw %.1f deg" % (
                p[0], p[1], p[2], p[2] * 100, p[0] * 100, p[1] * 100, unity_quat_yaw(q)))
        wa2 = [(t, unity_to_ue(p), unity_quat_yaw(q)) for t, fl, p, q in sa if not fl & FLOOR_BIT and leave_t and t > leave_t[-1] + 1.0]
        r = evaluate(wa2, a_world, 0.7, POS_TOL_CM)
        check(pass_rate(r, 15), "UE A head after leaving the floor equals the head world pose logged by UE A (the rig keeps the carried offset): " + fmt_eval(r))

        # ---------------- (c) RPC ----------------
        group("(c) RPC round trip (Japanese text, quotes, backslash, comma, empty argument)")
        ue_text = {n: "こんにちは \"世界\" it's a\\b, ok [%s]" % n for n in ("A", "B")}
        for src, dst, sno in (("A", "B", ano), ("B", "A", bno)):
            ev = logs[dst].find("rpc", lambda e, sno=sno: e["kv"]["fn"] == "ue_hello" and int(e["kv"]["sender"]) == sno)
            good = bool(ev) and ev[0]["kv"]["args_hex"].split(",") == [hexs(ue_text[src]), hexs(src), "-"]
            check(good, "UE %s RPC received by UE %s byte-exact (sender %d, 3 args incl. empty)" % (src, dst, sno))
            own = logs[src].find("rpc", lambda e, sno=sno: e["kv"]["fn"] == "ue_hello" and int(e["kv"]["sender"]) == sno)
            check(bool(own) and own[0]["kv"]["args_hex"].split(",")[0] == hexs(ue_text[src]), "UE %s also receives its own broadcast" % src)
        for src, sno in (("A", ano), ("B", bno)):
            got = [r_ for r_ in py.snap(py.rpcs) if r_[2] == "ue_hello" and r_[1] == sno]
            check(bool(got) and got[0][3][:2] == [ue_text[src], src], "official client received the RPC of UE %s unchanged (args=%r)" % (src, got[0][3] if got else None))
            if got and len(got[0][3]) != 3:
                note("official client delivered %d args instead of 3 (empty trailing argument %s)" % (len(got[0][3]), "dropped" if len(got[0][3]) == 2 else "?"))
        for n in ("A", "B"):
            ev = logs[n].find("rpc", lambda e: e["kv"]["fn"] == "py_hello")
            good = bool(ev) and int(ev[0]["kv"]["sender"]) == pno and ev[0]["kv"]["args_hex"].split(",") == [hexs(py_text), hexs("py")]
            check(good, "RPC of the official client received by UE %s byte-exact (sender %d)" % (n, pno))

        # ---------------- (d) variables ----------------
        group("(d) Global / Client variables")
        for n, no in (("A", ano), ("B", bno)):
            gname, cname = "g_" + n, "c_" + n
            gval, cval = "値-%s-\"q\"" % n, "クライアント-%s" % n
            check(py.m.get_global_variable(gname) == gval, "official client sees Global %s=%r" % (gname, py.m.get_global_variable(gname)))
            check(py.m.get_client_variable(no, cname) == cval, "official client sees Client variable %s of clientNo %d=%r" % (cname, no, py.m.get_client_variable(no, cname)))
            other = "B" if n == "A" else "A"
            ge = logs[other].find("gvar", lambda e, gname=gname: e["kv"]["name"] == gname)
            ce = logs[other].find("cvar", lambda e, cname=cname, no=no: e["kv"]["name"] == cname and int(e["kv"]["client"]) == no)
            check(bool(ge) and ge[-1]["kv"]["new_hex"] == hexs(gval), "UE %s received Global %s from UE %s (OnGlobalVariableChanged)" % (other, gname, n))
            check(bool(ce) and ce[-1]["kv"]["new_hex"] == hexs(cval), "UE %s received Client variable %s of client %d (OnClientVariableChanged)" % (other, cname, no))
        for n in ("A", "B"):
            ge = logs[n].find("gvar", lambda e: e["kv"]["name"] == "g_py")
            ce = logs[n].find("cvar", lambda e: e["kv"]["name"] == "c_py" and int(e["kv"]["client"]) == pno)
            check(bool(ge) and ge[-1]["kv"]["new_hex"] == hexs("値-py-\"q\""), "UE %s received Global g_py set by the official client" % n)
            check(bool(ce) and ce[-1]["kv"]["new_hex"] == hexs("クライアント-py"), "UE %s received Client variable c_py of the official client" % n)

        # ---------------- (e) remote avatar follows ----------------
        group("(e) UE B's remote avatar of UE A follows the poses UE A sends (UE world coordinates)")
        rem = [e for e in logs["B"].find("remote") if int(e["kv"]["client"]) == ano and e["kv"]["applied"] == "1"]
        rem_yaw = [float(e["kv"]["yaw"]) for e in rem]
        def off_floor_time(t):
            return not board_t or not leave_t or t < board_t[0] - 1.0 or t > leave_t[-1] + 1.0
        obs = [(e["t"], vec(e["kv"]["head"]), y) for e, y in zip(rem, rem_yaw) if off_floor_time(e["t"])]
        r = evaluate(obs, a_world, 1.5, POS_TOL_CM)
        check(pass_rate(r, 100), "UE B's remote head of A (off the floor) equals the head world pose UE A had shortly before: " + fmt_eval(r))
        pre = [(t, p, y) for t, p, y in obs if board_t and t < board_t[0] - 1.0]
        r2 = evaluate(pre, analytic(0.0), 1.5, POS_TOL_CM)
        check(pass_rate(r2, 50), "before the floor: UE B's remote head of A equals the analytic pattern (X=200+50sin, Y=0, Z=160, yaw 60cos): " + fmt_eval(r2))
        # python's pose seen by the UEs: Unity (1.0, 1.5, 2.0) m yaw 30 -> UE (200, 100, 150) cm yaw 30
        for n in ("A", "B"):
            pr = [e for e in logs[n].find("remote") if int(e["kv"]["client"]) == pno and e["kv"]["applied"] == "1"]
            good = bool(pr) and dist(vec(pr[-1]["kv"]["head"]), (200.0, 100.0, 150.0)) < 3.0 and abs(wrap180(float(pr[-1]["kv"]["yaw"]) - 30.0)) < 2.0
            check(good, "UE %s places the official client's avatar at the UE equivalent of Unity (1.0, 1.5, 2.0) m yaw 30 = (200, 100, 150) cm yaw 30: %s yaw %s" % (
                n, pr[-1]["kv"]["head"] if pr else None, pr[-1]["kv"]["yaw"] if pr else None))

        # ---------------- (f) object ownership ----------------
        group("(f) Object ownership and pose")

        SETTLE_S = CONVERGE_MAX_S  # the pattern-follow checks below start when the copy is allowed to have converged

        def report_transition(r):
            conv = "never matched" if r["converge"] is None else "%.2f s" % r["converge"]
            lag = "" if r["lag_min"] is None else ", data age %.2f..%.2f s" % (r["lag_min"], r["lag_max"])
            note("object transition seen by UE %s (owner %d -> %d): shows the new owner's pose after %s, largest backwards step %.1f cm (%.2f s), retreat from the new pose %.1f cm%s" % (
                r["name"], r["prev"], r["new"], conv, r["rewind_cm"], r["rewind_s"], r["retreat_cm"], lag))

        def follows(copy_log, owner_no, owner_name, copy_name, min_n):
            """The object copy of copy_log, while owner_no owns it, follows the owner's pattern (Y = 100 * owner clientNo)."""
            seen = copy_log.find("ownership_changed", lambda e: int(e["kv"]["new"]) == owner_no)
            if not seen:
                return check(False, "UE %s was told that UE %s owns the object" % (copy_name, owner_name))
            objs = [e for e in copy_log.find("object") if int(e["kv"]["owner"]) == owner_no and e["t"] > seen[0]["t"] + SETTLE_S]
            samples = [(e["t"], vec(e["kv"]["pos"]), 0.0) for e in objs]
            r = evaluate(samples, lambda tau: (object_pos(tau, owner_no), 0.0), 1.5, POS_TOL_CM)
            return check(pass_rate(r, min_n), "UE %s's copy of the object follows UE %s's pattern (X=300, Y=100*clientNo, Z=100+30sin): %s" % (copy_name, owner_name, fmt_eval(r)))

        own_a = logs["A"].find("ownership_changed", lambda e: int(e["kv"]["new"]) == ano and int(e["kv"]["prev"]) == 0)
        check(bool(own_a), "UE A requested the object and became its owner (OnOwnershipChanged new=%d prev=0)" % ano)
        follows(logs["B"], ano, "A", "B", 30)
        rel_b = logs["B"].find("ownership_changed", lambda e: int(e["kv"]["new"]) == 0 and int(e["kv"]["prev"]) == ano)
        check(bool(rel_b), "UE A released the object; UE B saw new owner 0")
        own_b = logs["B"].find("ownership_changed", lambda e: int(e["kv"]["new"]) == bno and int(e["kv"]["prev"]) == 0)
        check(bool(own_b), "UE B requested the free object and became its owner (OnOwnershipChanged new=%d prev=0)" % bno)
        seen_a = logs["A"].find("ownership_changed", lambda e: int(e["kv"]["new"]) == bno and int(e["kv"]["prev"]) == 0)
        check(bool(seen_a), "UE A was told that UE B owns the object")
        if seen_a:
            objs = [e for e in logs["A"].find("object") if int(e["kv"]["owner"]) == bno and seen_a[0]["t"] + SETTLE_S < e["t"] < seen_a[0]["t"] + 3.5]
            samples = [(e["t"], vec(e["kv"]["pos"]), 0.0) for e in objs]
            r = evaluate(samples, lambda tau: (object_pos(tau, bno), 0.0), 1.5, POS_TOL_CM)
            check(pass_rate(r, 15), "UE A's copy of the object follows UE B's pattern (Y=100*B): " + fmt_eval(r))
        # takeover: A requests again, B requests while A owns it
        again = logs["A"].find("object_request_again")
        rq = logs["B"].find("object_request_while_owned")
        check(bool(again) and bool(rq), "UE A requested the object again and UE B requested it while A owned it")
        take_b = logs["B"].find("ownership_changed", lambda e: int(e["kv"]["new"]) == bno and int(e["kv"]["prev"]) == ano)
        rej = logs["B"].find("ownership_rejected")
        if take_b:
            note("server semantics: a request while another client owns the object is a takeover (granted): B got OnOwnershipChanged new=%d prev=%d" % (bno, ano))
            seen_take = logs["A"].find("ownership_changed", lambda e: int(e["kv"]["new"]) == bno and int(e["kv"]["prev"]) == ano)
            check(bool(seen_take), "UE A was told about the takeover by UE B (the previous owner learns it lost the object)")
        else:
            note("UE B's request while A owned the object: %s" % ("rejected (owner=%s reason=%s)" % (rej[0]["kv"]["owner"], rej[0]["kv"]["reason"]) if rej else "no event"))

        # per transition: convergence time and backwards movement of the object copy (strict, no excluded settling time)
        trans = []
        for nm, own_no in (("A", ano), ("B", bno)):
            for ev in logs[nm].find("ownership_changed"):
                r = object_transition(logs[nm], nm, own_no, ev)
                if r is not None:
                    trans.append(r)
                    report_transition(r)
        check(len(trans) >= 3, "%d owner changes were observed by a non-owner copy (0->A seen by B, 0->B seen by A, A->B takeover seen by A)" % len(trans))
        for r in trans:
            check(r["converge"] is not None and r["converge"] <= CONVERGE_MAX_S,
                  "UE %s: the object copy shows the new owner's pose within %.1f s of OnOwnershipChanged (owner %d -> %d): %s" % (
                      r["name"], CONVERGE_MAX_S, r["prev"], r["new"], "never" if r["converge"] is None else "%.2f s" % r["converge"]))
            check(max(r["rewind_cm"], r["retreat_cm"]) <= REWIND_MAX_CM,
                  "UE %s: the object copy does not move backwards along the new owner's pattern after the change (owner %d -> %d): largest backwards step %.1f cm, retreat %.1f cm (limit %.1f)" % (
                      r["name"], r["prev"], r["new"], r["rewind_cm"], r["retreat_cm"], REWIND_MAX_CM))

        # ---------------- (g) moving floor ----------------
        group("(g) Moving floor: boarding UE A seen by UE B and the official client")
        check(bool(board_t) and bool(leave_t), "UE A boarded and left the floor (OnLocalAvatarBoarded / Left)")
        ba = logs["A"].find("floor_board")
        check(bool(ba) and ba[0]["kv"]["result"] == "1", "BoardLocalAvatar() returned true")
        if board_t and leave_t:
            # the rig really is carried: world head deviates from the analytic pattern by the floor displacement
            dev = []
            for e in logs["A"].find("self"):
                if board_t[0] + 1.0 < e["t"] < leave_t[-1]:
                    p, yaw = head_rel(e["t"])
                    dev.append(dist(vec(e["kv"]["head"]), p))
            check(bool(dev) and max(dev) - min(dev) > 20.0, "the local rig is carried by the floor: world head deviates from the free pattern by %.0f..%.0f cm" % (min(dev), max(dev)) if dev else "no samples")
            on_py = [(t, unity_to_ue(p), unity_quat_yaw(q)) for t, fl, p, q in sa if fl & FLOOR_BIT and board_t[0] + 1.0 < t < leave_t[-1] - 1.0]
            check(len(on_py) >= 30, "official client received %d poses of UE A with the MovingFloorLocal flag (64) while on the floor" % len(on_py))
            off_flag = [1 for t, fl, p, q in sa if fl & FLOOR_BIT and not (board_t[0] - 1.0 < t < leave_t[-1] + 1.0)]
            check(not off_flag, "no MovingFloorLocal flag outside the boarding period")
            r = evaluate(on_py, a_local, 0.7, FLOOR_POS_TOL_CM)
            check(pass_rate(r, 30), "floor-local head at the official client equals inverse(floor) * head of UE A (floor X=100sin, Y=600, yaw 20sin): " + fmt_eval(r))
            loc = [a_local(t) for t, _, _ in on_py]
            loc = [x for x in loc if x]
            if loc:
                spread = max(p[0][0] for p in loc) - min(p[0][0] for p in loc)
                note("floor-local head X moves by only %.0f cm (the free pattern moves 100 cm; the floor itself moves 200 cm and 40 deg)" % spread)
            vs = [c for c in py.snap(py.cvars) if c[1] == ano and c[2] == FLOOR_VAR]
            check(any(c[4] == FLOOR_ID_TEXT for c in vs), "official client sees %s == %s for UE A (values: %s)" % (FLOOR_VAR, FLOOR_ID_TEXT, [c[4] for c in vs]))
            check(bool(vs) and vs[-1][4] in (None, ""), "official client sees %s cleared after leaving" % FLOOR_VAR)
            # B shows  (B's floor pose NOW) x (A's interpolated floor-local pose of ~0.2 s ago); the floor pose is the one logged by B.
            ob = [(e["t"], vec(e["kv"]["head"]), float(e["kv"]["yaw"]), (vec(e["kv"]["floor"]), float(e["kv"]["fyaw"])))
                  for e in logs["B"].find("remote")
                  if int(e["kv"]["client"]) == ano and e["kv"]["applied"] == "1" and board_t[0] + 1.0 < e["t"] < leave_t[-1] - 1.0]

            def b_view(tau, extra):
                lp = a_local(tau)
                if lp is None:
                    return None
                (lx, ly, lz), lyaw = lp
                (fx, fy, fz), fyaw = extra
                c, s = math.cos(math.radians(fyaw)), math.sin(math.radians(fyaw))
                return ((fx + lx * c - ly * s, fy + lx * s + ly * c, fz + lz), lyaw + fyaw)
            r = evaluate(ob, b_view, 1.5, POS_TOL_CM)
            check(pass_rate(r, 50), "UE B's remote head of A on the floor = B's own current floor pose x A's floor-local pose (A's world pose follows the floor): " + fmt_eval(r))
            # and it is clearly NOT the free pattern: the world head moved with the floor
            free = [(t, p, y) for t, p, y, _ in ob]
            rf = evaluate(free, analytic(0.0), 1.5, POS_TOL_CM)
            check(rf["ok"] < 0.3 * max(1, rf["n"]), "(control) UE B's remote head of A does not equal the free pattern while A is on the floor: %d/%d match by chance" % (rf["ok"], rf["n"]))
            # evidence that B's result depends on the floor: B's floor moves 200 cm in that period
            fl_b = [vec(e["kv"]["floor"])[0] for e in logs["B"].find("remote") if int(e["kv"]["client"]) == ano and board_t[0] + 1.0 < e["t"] < leave_t[-1] - 1.0]
            if fl_b:
                note("B's floor X range during the boarding: %.0f..%.0f cm" % (min(fl_b), max(fl_b)))

        # ---------------- (h) disconnect ----------------
        group("(h) UE disconnect is noticed by the others")
        res_b = graceful_close(ueb, 40)
        print("  UE B close: %s" % res_b)
        exit_codes["B"] = ueb.returncode
        dis = logs["A"].wait("avatar_disconnected", lambda e: int(e["kv"]["clientNo"]) == bno, timeout=40)
        check(dis is not None, "UE A got OnAvatarDisconnected for UE B (clientNo %d)" % bno)
        check(wait_until(lambda: any(c[1] == bno for c in py.snap(py.disconnected)), 20) is not None, "official client got on_client_disconnected for UE B")
        conn = logs["A"].find("avatar_connected")
        check(any(int(e["kv"]["clientNo"]) == bno for e in conn) and any(int(e["kv"]["clientNo"]) == pno for e in conn),
              "UE A got OnAvatarConnected for UE B and for the official client")
        connb = logs["B"].find("avatar_connected")
        check(any(int(e["kv"]["clientNo"]) == ano for e in connb), "UE B got OnAvatarConnected for UE A")

        # ---------------- offline ----------------
        group("(offline) UE without any server")
        if ueo is None:
            note("offline case skipped")
        else:
            ex = logs["OFF"].wait("exit", timeout=120, proc=ueo)
            ueo.wait(60)
            logs["OFF"].poll()
            exit_codes["OFF"] = ueo.returncode
            rd = logs["OFF"].find("ready")
            check(bool(rd) and rd[0]["kv"]["clientNo"] == "1" and rd[0]["kv"]["offline"] == "1", "offline UE became Ready as clientNo 1 without a server: %s" % (rd[0]["line"].split("NSTEST ")[-1] if rd else None))
            o_text = "こんにちは \"世界\" it's a\\b, ok [OFF]"
            rp = logs["OFF"].find("rpc", lambda e: e["kv"]["fn"] == "ue_hello")
            check(bool(rp) and rp[0]["kv"]["sender"] == "1" and rp[0]["kv"]["args_hex"].split(",") == [hexs(o_text), hexs("OFF"), "-"], "offline RPC loops back to itself byte-exact")
            gv = logs["OFF"].find("gvar", lambda e: e["kv"]["name"] == "g_OFF")
            cv = logs["OFF"].find("cvar", lambda e: e["kv"]["name"] == "c_OFF")
            check(bool(gv) and gv[0]["kv"]["new_hex"] == hexs("値-OFF-\"q\""), "offline Global variable change event fired")
            check(bool(cv) and cv[0]["kv"]["new_hex"] == hexs("クライアント-OFF"), "offline Client variable change event fired")
            ob = logs["OFF"].find("object")
            check(bool(ob) and all(e["kv"]["owner"] == "0" for e in ob), "offline: object ownership request has no effect (owner stays 0)")
            check(ex is not None and ueo.returncode == 0, "offline UE exited by itself (exit code %s)" % ueo.returncode)

        # ---------------- shutdown of the rest ----------------
        group("shutdown")
        res_a = graceful_close(uea, 40)
        print("  UE A close: %s" % res_a)
        exit_codes["A"] = uea.returncode
        errs = []
        for n in ("A", "B", "OFF"):
            for l in logs[n].raw_lines("LogStylyNetSync"):
                if ": Error:" in l or ": Warning:" in l:
                    if "@system:movingFloor is missing" in l:
                        # expected transient: the floor-local pose (transform channel) can arrive before the @system:movingFloor
                        # client variable (control channel); the avatar holds its last pose until the id arrives.
                        note("[%s] transient: %s" % (n, l.split("LogStylyNetSync: ")[-1].strip()))
                        continue
                    errs.append("[%s] %s" % (n, l.strip()))
        check(not errs, "no Warning/Error lines of the plugin (LogStylyNetSync) in any UE log" + ("" if not errs else ": %d lines" % len(errs)))
        for l in errs[:12]:
            print("    " + l)
    except Exception:
        traceback.print_exc()
        check(False, "harness exception: %s" % sys.exc_info()[1])
    finally:
        group("cleanup")
        if py is not None:
            py.stop()
        for name, p in reversed(PROCS):
            if p.poll() is None:
                kill_tree(p.pid)
        time.sleep(1.5)
        for name, p in PROCS:
            try:
                p.wait(5)
            except Exception:
                pass
        leftovers = []
        try:
            import psutil
            for pr in psutil.process_iter(["pid", "name", "cmdline"]):
                cl = " ".join(pr.info.get("cmdline") or [])
                if pr.pid == os.getpid():
                    continue
                if (RUN_ID in cl and "UnrealEditor" in (pr.info.get("name") or "")) or "styly-netsync-server" in cl and "--control-port %d" % CONTROL in cl:
                    leftovers.append("%s(%d)" % (pr.info.get("name"), pr.pid))
        except ImportError:
            note("psutil not installed: process list check skipped")
        check(not leftovers, "no leftover server / UE processes %s" % (leftovers or ""))
        busy = [p for p in (CONTROL, TRANSFORM, PUB, REST) if tcp_open(p)] + ([DISCOVERY] if udp_in_use(DISCOVERY) else [])
        check(not busy, "no listening port left (control/transform/pub/REST/discovery) %s" % (busy or ""))
        print("  exit codes: %s" % exit_codes)

    failed = [r for r in RESULTS if not r[1]]
    print("\n==================== SUMMARY ====================")
    for g in dict.fromkeys(r[0] for r in RESULTS):
        items = [r for r in RESULTS if r[0] == g]
        print("%-70s %d/%d" % (g, sum(1 for r in items if r[1]), len(items)))
    print("TOTAL: %d passed, %d failed" % (len(RESULTS) - len(failed), len(failed)))
    with open(os.path.join(out, "report.json"), "w", encoding="utf-8") as f:
        json.dump({"run_id": RUN_ID, "results": RESULTS, "notes": NOTES, "exit_codes": exit_codes}, f, ensure_ascii=False, indent=1)
    for r in failed:
        print("FAILED [%s] %s" % (r[0], r[2]))
    return 1 if failed else 0


if __name__ == "__main__":
    try:
        code = main()
    finally:
        cleanup_all()
    sys.exit(code)



#!/usr/bin/env python3
"""E2E tests of the C++ NetSyncClientCore against the real STYLY server and the official Python client.

Usage: run_e2e.py --binary build/e2e_client [--venv ~/styly-netsync-ue-test/venv] [--only 1,2,5]

Starts the real server (styly-netsync-server, ports 28555/28557/28556), drives the C++ agent
(e2e_client, line protocol on stdin/stdout) and the official Python client (styly_netsync.client)
in the same rooms and verifies the 16 scenarios listed in SCENARIOS at the bottom of this file.
Run it with the venv's python (it imports styly_netsync and zmq).
"""
import argparse
import atexit
import shlex
import math
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import uuid

import zmq

from styly_netsync import binary_serializer as bs
from styly_netsync.client import net_sync_manager
from styly_netsync.types import client_transform_data, transform_data

CONTROL, TRANSFORM, PUB, DISCOVERY, REST = 28555, 28557, 28556, 28999, 28800
RUN_ID = uuid.uuid4().hex[:6]

# Pose flag bits (PoseFlags in the wire format).
F_PHYS, F_HEAD, F_RIGHT, F_LEFT, F_VIRT = 2, 4, 8, 16, 32
F_ALL = F_PHYS | F_HEAD | F_RIGHT | F_LEFT | F_VIRT

# --------------------------------------------------------------------------------------------
# Result bookkeeping
# --------------------------------------------------------------------------------------------
RESULTS = []  # (scenario, ok, text)
CURRENT = ["?"]
NOTES = []


def check(cond, text):
    RESULTS.append((CURRENT[0], bool(cond), text))
    print(("  PASS  " if cond else "  FAIL  ") + text, flush=True)
    return bool(cond)


def note(text):
    NOTES.append((CURRENT[0], text))
    print("  NOTE  " + text, flush=True)


class Timeout(Exception):
    pass


def wait_until(pred, timeout=10.0, interval=0.03, what="condition"):
    end = time.time() + timeout
    while time.time() < end:
        try:
            value = pred()
        except Exception:
            value = None
        if value:
            return value
        time.sleep(interval)
    raise Timeout("timeout waiting for " + what)


def try_wait(pred, timeout=10.0, what="condition"):
    try:
        return wait_until(pred, timeout, what=what)
    except Timeout:
        return None


# --------------------------------------------------------------------------------------------
# Process management
# --------------------------------------------------------------------------------------------
PROCS = []


def cleanup_all():
    for p in list(PROCS):
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except Exception:
            pass
        try:
            p.kill()
        except Exception:
            pass


atexit.register(cleanup_all)


def hx(text):
    return "-" if text == "" else text.encode("utf-8").hex()


def unhx(token):
    return "" if token == "-" else bytes.fromhex(token).decode("utf-8")


def unopt(token):
    return None if token == "~" else unhx(token)


def parse_kv(tokens):
    out = {}
    for t in tokens:
        if "=" in t:
            k, v = t.split("=", 1)
            out[k] = v
    return out


class Server:
    def __init__(self, venv, extra=None):
        self.exe = os.path.join(venv, "bin", "styly-netsync-server")
        self.extra = extra or []
        self.proc = None
        self.log_path = tempfile.NamedTemporaryFile("w", suffix=".log", delete=False).name
        self.log_files = []

    def start(self):
        log = open(self.log_path, "a")
        self.proc = subprocess.Popen(
            [self.exe, "--control-port", str(CONTROL), "--transform-port", str(TRANSFORM), "--pub-port", str(PUB),
             "--server-discovery-port", str(DISCOVERY), "--rest-api-port", str(REST)] + self.extra,
            stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        PROCS.append(self.proc)
        end = time.time() + 20
        while time.time() < end:
            try:
                socket.create_connection(("127.0.0.1", CONTROL), 0.2).close()
                time.sleep(0.4)
                return
            except OSError:
                time.sleep(0.2)
        raise RuntimeError("server did not start")

    def stop(self):
        if self.proc is None:
            return
        try:
            os.killpg(self.proc.pid, signal.SIGINT)
            self.proc.wait(10)
        except Exception:
            try:
                os.killpg(self.proc.pid, signal.SIGKILL)
            except Exception:
                pass
        if self.proc in PROCS:
            PROCS.remove(self.proc)
        self.proc = None
        time.sleep(0.3)

    def error_lines(self):
        try:
            text = open(self.log_path, errors="replace").read()
        except OSError:
            return []
        return [l for l in text.splitlines() if re.search(r"\| (ERROR|CRITICAL) |Traceback", l)]


class Cpp:
    """Wraps one e2e_client process. Every command answers with exactly one RES line."""

    def __init__(self, binary, room, device=None, stealth=False, rate=10.0, silence=30.0, extra=None):
        self.room = room
        self.device = device or "e2e-cpp-%s" % uuid.uuid4().hex[:8]
        # E2E_LAUNCHER can prefix the command (e.g. "setarch x86_64 -R" so ThreadSanitizer builds start on
        # kernels with high-entropy ASLR).
        args = shlex.split(os.environ.get("E2E_LAUNCHER", "")) + [binary, "--host", "127.0.0.1", "--control", str(CONTROL), "--transform", str(TRANSFORM), "--pub", str(PUB),
                "--room", room, "--device", self.device, "--stealth", "1" if stealth else "0", "--rate", str(rate),
                "--silence", str(silence)] + (extra or [])
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                     text=True, bufsize=1, start_new_session=True)
        PROCS.append(self.proc)
        self.cond = threading.Condition()
        self.events = []
        self.res = []
        self.err = []
        threading.Thread(target=self._read_out, daemon=True).start()
        threading.Thread(target=self._read_err, daemon=True).start()
        self.wait_event("STARTED", timeout=10)

    def _read_out(self):
        for line in self.proc.stdout:
            line = line.rstrip("\n")
            if line.startswith("EVT "):
                parts = line.split(" ")
                with self.cond:
                    self.events.append((time.time(), parts[1], parts[2:]))
                    self.cond.notify_all()
            elif line.startswith("RES "):
                with self.cond:
                    self.res.append(line.split(" ")[1:])
                    self.cond.notify_all()

    def _read_err(self):
        for line in self.proc.stderr:
            self.err.append(line.rstrip("\n"))

    def cmd(self, line, timeout=10):
        with self.cond:
            before = len(self.res)
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        end = time.time() + timeout
        with self.cond:
            while len(self.res) <= before:
                left = end - time.time()
                if left <= 0:
                    raise Timeout("no response to '%s'" % line)
                self.cond.wait(left)
            return self.res[before]

    # ---- events ----
    def mark(self):
        with self.cond:
            return len(self.events)

    def find_events(self, name, since=0, pred=None):
        with self.cond:
            return [e for e in self.events[since:] if e[1] == name and (pred is None or pred(e[2]))]

    def wait_event(self, name, since=0, pred=None, timeout=10.0):
        end = time.time() + timeout
        with self.cond:
            while True:
                for e in self.events[since:]:
                    if e[1] == name and (pred is None or pred(e[2])):
                        return e
                left = end - time.time()
                if left <= 0:
                    raise Timeout("timeout waiting for event %s" % name)
                self.cond.wait(left)

    def has_event(self, name, since=0, pred=None):
        return bool(self.find_events(name, since, pred))

    # ---- queries ----
    def state(self):
        kv = parse_kv(self.cmd("state"))
        for k in ("clientNo", "gcount", "readycount"):
            kv[k] = int(kv[k])
        for k in ("ready", "connected", "stealth", "nvsync", "halted"):
            kv[k] = kv[k] == "1"
        for k in ("alive", "aliveall"):
            kv[k] = [] if kv[k] == "-" else [int(x) for x in kv[k].split(",")]
        kv["room"] = unhx(kv["room"])
        kv["device"] = unhx(kv["device"])
        return kv

    def stats(self):
        kv = parse_kv(self.cmd("stats"))
        return {k: float(v) for k, v in kv.items()}

    def pose(self, client_no):
        r = self.cmd("getpose %d" % client_no)
        if r[2] == "none":
            return None
        kv = parse_kv(r[2:])

        def tr(s):
            v = [float(x) for x in s.split(",")]
            return v[:3], v[3:]
        return {"flags": int(kv["flags"]), "seq": int(kv["seq"]), "head": tr(kv["head"]), "right": tr(kv["right"]),
                "left": tr(kv["left"]), "phys": tr(kv["phys"]),
                "virt": [] if kv["virt"] == "-" else [tr(x) for x in kv["virt"].split(";")]}

    def setpose(self, flags, head, right, left, delta, virts):
        def t(x):
            return " ".join("%.6f" % v for v in list(x[0]) + list(x[1]))
        line = "setpose %d %s %s %s %s %d" % (flags, t(head), t(right), t(left), " ".join("%.6f" % v for v in delta), len(virts))
        for v in virts:
            line += " " + t(v)
        return self.cmd(line)

    def rpc(self, fn, args, targets=None):
        line = "rpc %s %s %d %s" % (hx(fn), ",".join(str(t) for t in targets) if targets else "-", len(args),
                                     " ".join(hx(a) for a in args))
        return self.cmd(line.rstrip())

    def setglobal(self, name, value):
        return self.cmd("setglobal %s %s" % (hx(name), hx(value)))[1] == "ok"

    def setclient(self, name, value, target=None):
        extra = "" if target is None else " %d" % target
        return self.cmd("setclient %s %s%s" % (hx(name), hx(value), extra))[1] == "ok"

    def rpc_events(self, since=0, fn=None):
        out = []
        for _, _, a in self.find_events("RPC", since):
            f = unhx(a[1])
            if fn is not None and f != fn:
                continue
            n = int(a[2])
            out.append((int(a[0]), f, [unhx(x) for x in a[3:3 + n]]))
        return out

    SANITIZER = re.compile(r"ThreadSanitizer|AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer|runtime error:")

    def quit(self):
        try:
            self.proc.stdin.write("quit\n")
            self.proc.stdin.flush()
            self.proc.wait(10)
        except Exception:
            pass
        time.sleep(0.05)
        bad = [l for l in self.err if self.SANITIZER.search(l)]
        if bad:
            check(False, "sanitizer report from the C++ client: %s" % bad[0])
        if self.proc in PROCS:
            PROCS.remove(self.proc)
        try:
            os.killpg(self.proc.pid, signal.SIGKILL)
        except Exception:
            pass

    def kill(self):
        try:
            os.killpg(self.proc.pid, signal.SIGKILL)
        except Exception:
            pass
        if self.proc in PROCS:
            PROCS.remove(self.proc)


# --------------------------------------------------------------------------------------------
# Python (official) client wrapper
# --------------------------------------------------------------------------------------------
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
        self.pose = None
        self.seq = 0
        self.running = False
        self.sender = None

    def _rec(self, lst, item):
        with self.lock:
            lst.append(item)

    def snap(self, lst):
        with self.lock:
            return list(lst)

    def start(self, with_pose=True):
        self.m.start()
        self.running = True
        if with_pose:
            self.set_pose(py_pose(self.m.device_id, (0.0, 1.5, 0.0)))
        self.sender = threading.Thread(target=self._send_loop, daemon=True)
        self.sender.start()
        return self

    def _send_loop(self):
        while self.running:
            if self.pose is not None:
                self.seq = (self.seq + 1) & 0xFFFF
                self.pose.pose_seq = self.seq
                self.m.send_transform(self.pose)
            time.sleep(0.1)

    def set_pose(self, pose):
        self.pose = pose

    def stop(self):
        self.running = False
        try:
            self.m.stop()
        except Exception:
            pass

    @property
    def device(self):
        return self.m.device_id

    @property
    def no(self):
        return self.m.client_no

    def wait_ready(self, timeout=10.0):
        wait_until(lambda: self.m.is_ready and self.m.client_no, timeout, what="python client ready")
        return self.m.client_no


def td(pos, rot=(0.0, 0.0, 0.0, 1.0)):
    return transform_data(pos_x=pos[0], pos_y=pos[1], pos_z=pos[2], rot_x=rot[0], rot_y=rot[1], rot_z=rot[2], rot_w=rot[3])


def py_pose(device, head, head_rot=(0.0, 0.0, 0.0, 1.0), right=None, left=None, virtuals=None, flags=None):
    if flags is None:
        flags = F_PHYS | F_HEAD
        if right:
            flags |= F_RIGHT
        if left:
            flags |= F_LEFT
        if virtuals:
            flags |= F_VIRT
    return client_transform_data(device_id=device, flags=flags, pose_seq=1, physical=td((0, 0, 0)), head=td(head, head_rot),
                                 right_hand=td(*right) if right else td((0, 0, 0)),
                                 left_hand=td(*left) if left else td((0, 0, 0)),
                                 virtuals=[td(*v) for v in virtuals] if virtuals else [])


# --------------------------------------------------------------------------------------------
# Math helpers (Unity convention, quaternion = x, y, z, w)
# --------------------------------------------------------------------------------------------
def qmul(a, b):
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return (aw * bx + ax * bw + ay * bz - az * by, aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw, aw * bw - ax * bx - ay * by - az * bz)


def qaxis(axis, deg):
    h = math.radians(deg) / 2.0
    s = math.sin(h)
    return (axis[0] * s, axis[1] * s, axis[2] * s, math.cos(h))


def qnorm(q):
    n = math.sqrt(sum(c * c for c in q))
    return tuple(c / n for c in q)


def qangle(a, b):
    a, b = qnorm(a), qnorm(b)
    dot = min(1.0, abs(sum(x * y for x, y in zip(a, b))))
    return math.degrees(2.0 * math.acos(dot))


def vclose(a, b, tol):
    return all(abs(x - y) <= tol for x, y in zip(a, b))


def vmax(a, b):
    return max(abs(x - y) for x, y in zip(a, b))


def yaw_of(q):
    nx, ny, nz, nw = qnorm(q)
    return math.degrees(math.atan2(2.0 * (nw * ny + nz * nx), 1.0 - 2.0 * (ny * ny + nz * nz)))


def expected_physical(head_pos, head_rot, delta_pos, delta_yaw):
    t = [head_pos[i] - delta_pos[i] for i in range(3)]
    pos = bs._rotate_yaw_vector(t[0], t[1], t[2], -delta_yaw)
    yaw = ((yaw_of(head_rot) - delta_yaw + 180.0) % 360.0) - 180.0
    return pos, (0.0, math.sin(math.radians(yaw) / 2), 0.0, math.cos(math.radians(yaw) / 2))


POS_TOL = 0.011  # int24 @ 0.01 m absolute, int16 @ 0.005 m relative (sum of both quantisations)
ROT_TOL_DEG = 1.0


# --------------------------------------------------------------------------------------------
# Raw ZMQ peer (used where the official Python client has no API: object sync)
# --------------------------------------------------------------------------------------------
class RawPeer:
    def __init__(self, room):
        self.room = room
        self.device = "e2e-raw-%s" % uuid.uuid4().hex[:8]
        self.ctx = zmq.Context()
        self.ctl = self.ctx.socket(zmq.DEALER)
        self.ctl.setsockopt(zmq.LINGER, 0)
        self.ctl.connect("tcp://127.0.0.1:%d" % CONTROL)
        self.tr = self.ctx.socket(zmq.DEALER)
        self.tr.setsockopt(zmq.LINGER, 0)
        self.tr.connect("tcp://127.0.0.1:%d" % TRANSFORM)
        self.sub = self.ctx.socket(zmq.SUB)
        self.sub.setsockopt(zmq.LINGER, 0)
        self.sub.connect("tcp://127.0.0.1:%d" % PUB)
        self.sub.setsockopt(zmq.SUBSCRIBE, room.encode())
        self.client_no = None
        self.changed = []   # (objectId, new, prev)
        self.rejected = []  # (objectId, owner, reason)
        self.objects = {}   # objectId -> dict from the latest room objects broadcast
        self.object_seqs = {}
        self.last_hello = 0.0
        self.pose_seq = 0
        self.hello()

    def hello(self):
        self.ctl.send_multipart([self.room.encode(), bs.serialize_client_hello(self.device)])
        self.last_hello = time.time()

    def pump(self, seconds=0.1):
        end = time.time() + seconds
        poller = zmq.Poller()
        poller.register(self.ctl, zmq.POLLIN)
        poller.register(self.sub, zmq.POLLIN)
        while True:
            if time.time() - self.last_hello > 1.0:
                self.hello()
            left = max(0.0, end - time.time())
            socks = dict(poller.poll(int(left * 1000) if left > 0 else 0))
            if self.ctl in socks:
                while True:
                    try:
                        parts = self.ctl.recv_multipart(flags=zmq.NOBLOCK)
                    except zmq.Again:
                        break
                    self._control(parts)
            if self.sub in socks:
                while True:
                    try:
                        parts = self.sub.recv_multipart(flags=zmq.NOBLOCK)
                    except zmq.Again:
                        break
                    if len(parts) >= 2 and parts[0] == self.room.encode() + b"\x00obj":
                        t, d, _ = bs.deserialize(parts[1])
                        if t == bs.MSG_ROOM_OBJECTS and d:
                            for o in d["objects"]:
                                self.objects[o["objectId"]] = o
                                self.object_seqs.setdefault(o["objectId"], set()).add(o["poseSeq"])
            if time.time() >= end:
                break

    def _control(self, parts):
        if len(parts) < 2:
            return
        t, d, _ = bs.deserialize(parts[1])
        if t == bs.MSG_DEVICE_ID_MAPPING and d:
            for m in d["mappings"]:
                if m["deviceId"] == self.device:
                    self.client_no = m["clientNo"]
        elif t == bs.MSG_OBJECT_OWNERSHIP_CHANGED and d:
            self.changed.append((d["objectId"], d["newOwnerClientNo"], d["previousOwnerClientNo"]))
        elif t == bs.MSG_OBJECT_OWNERSHIP_REJECTED and d:
            self.rejected.append((d["objectId"], d["currentOwnerClientNo"], d["reasonCode"]))

    def request(self, object_id, op):
        buf = bytearray([bs.MSG_OBJECT_OWNERSHIP_REQUEST, bs.PROTOCOL_VERSION])
        bs._pack_string(buf, self.device)
        buf.append(op)
        buf.extend(int(object_id).to_bytes(4, "little"))
        self.ctl.send_multipart([self.room.encode(), bytes(buf)])

    def send_object_pose(self, object_id, pos):
        self.pose_seq = (self.pose_seq + 1) & 0xFFFF
        data = {"deviceId": self.device, "objectId": object_id, "poseSeq": self.pose_seq, "posX": pos[0], "posY": pos[1],
                "posZ": pos[2], "rotX": 0.0, "rotY": 0.0, "rotZ": 0.0, "rotW": 1.0}
        self.tr.send_multipart([self.room.encode(), bs.serialize_object_pose(data)])

    def close(self):
        for s in (self.ctl, self.tr, self.sub):
            s.close(0)
        self.ctx.term()


# --------------------------------------------------------------------------------------------
# Scenarios
# --------------------------------------------------------------------------------------------
def room_name(tag):
    return "e2e_%s_%s" % (tag, RUN_ID)


def s1(ctx):
    """1. Both sides connect, learn each other's clientNo / device id and become Ready."""
    room = room_name("s1")
    cpp = Cpp(ctx.binary, room)
    py = Py(room).start()
    try:
        cpp.wait_event("READY", timeout=10)
        pno = py.wait_ready()
        st = cpp.state()
        cno = st["clientNo"]
        check(st["ready"] and st["connected"] and st["nvsync"], "C++ OnReady fired and IsReady() is true")
        check(cno > 0 and pno > 0 and cno != pno, "distinct client numbers assigned (cpp=%d py=%d)" % (cno, pno))
        check(len(cpp.find_events("READY")) == 1, "OnReady fired exactly once")
        evs = [e[1] for e in cpp.events]
        check("LOCALNO" in evs and evs.index("LOCALNO") < evs.index("READY"), "OnLocalClientNoAssigned precedes OnReady")
        # The C++ client can become Ready (its own mapping entry suffices) before the mapping broadcast that
        # includes the Python peer arrives, so poll like the Python-side lookup below instead of checking once.
        try_wait(lambda: cpp.cmd("noof %s" % hx(py.device))[1] == str(pno)
                 and unhx(cpp.cmd("devof %d" % pno)[1]) == py.device, 8, "C++ mapping update")
        check(cpp.cmd("noof %s" % hx(py.device))[1] == str(pno), "C++ GetClientNoByDeviceId(python device) == python client_no")
        check(unhx(cpp.cmd("devof %d" % pno)[1]) == py.device, "C++ GetDeviceIdByClientNo(python client_no) == python device id")
        try_wait(lambda: py.m.get_client_no(cpp.device) == cno, 8, "python mapping update")
        check(py.m.get_client_no(cpp.device) == cno, "Python get_client_no(C++ device) == C++ client number")
        check(py.m.get_device_id_from_client_no(cno) == cpp.device, "Python device id lookup of C++ client number")
        wait_until(lambda: pno in cpp.state()["alive"] and cno in cpp.state()["alive"], 8, what="alive clients")
        check(sorted(cpp.state()["alive"]) == sorted([cno, pno]), "GetAliveClients() == [cpp, python]")
        check(cpp.has_event("AVATAR+", pred=lambda a: a == [str(pno)]), "OnAvatarConnected(python) fired in C++")
        wait_until(lambda: any(c[1] == cno for c in py.snap(py.connected)), 8, what="python sees cpp avatar")
        check(True, "Python on_avatar_connected(C++ client) fired")
        check(cpp.cmd("stealthof %d" % pno)[1] == "0", "IsClientStealthMode(python) == false")
    finally:
        py.stop()
        cpp.quit()


def s2(ctx):
    """2. Pose round trip (head, hands, virtuals, physical / xrOriginDelta) in both directions."""
    room = room_name("s2")
    cpp = Cpp(ctx.binary, room)
    py = Py(room).start()
    try:
        cpp.wait_event("READY", timeout=10)
        pno = py.wait_ready()
        cno = cpp.state()["clientNo"]

        yaw_q = qmul(qaxis((0, 1, 0), 30.0), qaxis((1, 0, 0), 10.0))
        head = ((1.2537, 1.7123, -2.5049), yaw_q)
        right = ((1.5113, 1.2077, -2.2231), qmul(qaxis((0, 1, 0), 80.0), qaxis((0, 0, 1), 15.0)))
        left = ((0.9071, 1.1049, -2.0913), qaxis((1, 0, 0), -40.0))
        virts = [((2.0163, 1.0071, -3.0229), qaxis((0, 1, 0), 120.0)), ((-1.5217, 0.5133, 0.2041), qaxis((0, 0, 1), 60.0))]
        delta_pos, delta_yaw = (0.4137, 0.2531, -0.3071), 25.37
        cpp.setpose(F_ALL, head, right, left, list(delta_pos) + [delta_yaw], virts)

        def got():
            c = py.m.get_client_transform_data(cno)
            return c if c and c.head and abs(c.head.pos_x - 1.2537) < 0.05 and c.virtuals and len(c.virtuals) == 2 else None
        c = wait_until(got, 8, what="python receives cpp pose")
        hp = (c.head.pos_x, c.head.pos_y, c.head.pos_z)
        check(vclose(hp, head[0], POS_TOL), "C++ -> Python head position (err %.4f)" % vmax(hp, head[0]))
        check(qangle((c.head.rot_x, c.head.rot_y, c.head.rot_z, c.head.rot_w), head[1]) < ROT_TOL_DEG, "C++ -> Python head rotation")
        for name, got_t, want in (("right hand", c.right_hand, right), ("left hand", c.left_hand, left)):
            gp = (got_t.pos_x, got_t.pos_y, got_t.pos_z)
            check(vclose(gp, want[0], POS_TOL), "C++ -> Python %s position (err %.4f)" % (name, vmax(gp, want[0])))
            check(qangle((got_t.rot_x, got_t.rot_y, got_t.rot_z, got_t.rot_w), want[1]) < ROT_TOL_DEG, "C++ -> Python %s rotation" % name)
        for i, v in enumerate(c.virtuals):
            gp = (v.pos_x, v.pos_y, v.pos_z)
            check(vclose(gp, virts[i][0], POS_TOL), "C++ -> Python virtual[%d] position" % i)
            check(qangle((v.rot_x, v.rot_y, v.rot_z, v.rot_w), virts[i][1]) < ROT_TOL_DEG, "C++ -> Python virtual[%d] rotation" % i)
        ep, er = expected_physical(head[0], head[1], delta_pos, delta_yaw)
        pp = (c.physical.pos_x, c.physical.pos_y, c.physical.pos_z)
        check(vclose(pp, ep, 0.03), "C++ xrOriginDelta -> Python physical position (err %.4f)" % vmax(pp, ep))
        check(qangle((c.physical.rot_x, c.physical.rot_y, c.physical.rot_z, c.physical.rot_w), er) < 1.5,
              "C++ xrOriginDelta -> Python physical yaw")
        check(c.flags == F_ALL, "C++ -> Python pose flags %d" % c.flags)

        # Python -> C++
        phead = ((-3.0113, 1.5527, 4.0071), qmul(qaxis((0, 1, 0), -75.0), qaxis((1, 0, 0), 5.0)))
        pright = ((-2.6089, 1.0031, 3.7117), qaxis((0, 1, 0), 10.0))
        pleft = ((-3.4153, 1.0517, 3.8089), qaxis((0, 0, 1), -20.0))
        pvirts = [((0.5137, 2.5071, 1.0113), qaxis((1, 0, 0), 90.0))]
        py.set_pose(py_pose(py.device, phead[0], phead[1], pright, pleft, pvirts))

        def got2():
            p = cpp.pose(pno)
            return p if p and abs(p["head"][0][0] + 3.0113) < 0.05 and len(p["virt"]) == 1 else None
        p = wait_until(got2, 8, what="C++ receives python pose")
        check(vclose(p["head"][0], phead[0], POS_TOL), "Python -> C++ head position")
        check(qangle(p["head"][1], phead[1]) < ROT_TOL_DEG, "Python -> C++ head rotation")
        check(vclose(p["right"][0], pright[0], POS_TOL) and qangle(p["right"][1], pright[1]) < ROT_TOL_DEG, "Python -> C++ right hand")
        check(vclose(p["left"][0], pleft[0], POS_TOL) and qangle(p["left"][1], pleft[1]) < ROT_TOL_DEG, "Python -> C++ left hand")
        check(vclose(p["virt"][0][0], pvirts[0][0], POS_TOL) and qangle(p["virt"][0][1], pvirts[0][1]) < ROT_TOL_DEG, "Python -> C++ virtual")
        ep, er = expected_physical(phead[0], phead[1], (0, 0, 0), 0.0)
        check(vclose(p["phys"][0], ep, 0.03) and qangle(p["phys"][1], er) < 1.5, "Python -> C++ reconstructed physical pose")
        check(p["flags"] == F_ALL, "Python -> C++ pose flags %d" % p["flags"])
        dev = unhx(parse_kv(cpp.cmd("getpose %d" % pno)[2:])["device"])
        check(dev == py.device, "C++ delivers DeviceId from the mapping in the pose update")
    finally:
        py.stop()
        cpp.quit()


def s3(ctx):
    """3. Send policy: idle = ~1 Hz heartbeat, moving = at most SendRate."""
    room = room_name("s3")
    cpp = Cpp(ctx.binary, room, rate=10.0)
    py = Py(room).start()
    try:
        cpp.wait_event("READY", timeout=10)
        py.wait_ready()
        cno = cpp.state()["clientNo"]
        time.sleep(1.5)
        a = cpp.stats()["posessent"]
        time.sleep(6.0)
        b = cpp.stats()["posessent"]
        sent = b - a
        check(5 <= sent <= 7, "idle: %d poses in 6.0 s (~1 Hz heartbeat only)" % sent)

        seen = set()
        stop = threading.Event()

        def watch():
            while not stop.is_set():
                c = py.m.get_client_transform_data(cno)
                if c and c.pose_seq is not None:
                    seen.add(c.pose_seq)
                time.sleep(0.005)
        t = threading.Thread(target=watch, daemon=True)
        t.start()
        a = cpp.stats()["posessent"]
        cpp.cmd("moving 3")
        time.sleep(3.3)
        b = cpp.stats()["posessent"]
        sent = b - a
        check(24 <= sent <= 34, "moving @10 Hz: %d poses in 3 s (cap 10/s)" % sent)
        stop.set()
        t.join()
        check(len(seen) >= 12, "python observed %d distinct pose_seq values on the server broadcast" % len(seen))

        cpp.cmd("rate 30")
        time.sleep(1.2)
        a = cpp.stats()["posessent"]
        cpp.cmd("moving 3")
        time.sleep(3.2)
        b = cpp.stats()["posessent"]
        sent = b - a
        check(75 <= sent <= 96, "moving @30 Hz: %d poses in 3 s (cap 30/s)" % sent)
        cpp.cmd("rate 2")
        time.sleep(1.0)
        a = cpp.stats()["posessent"]
        cpp.cmd("moving 3")
        time.sleep(3.2)
        b = cpp.stats()["posessent"]
        check(5 <= b - a <= 8, "moving @2 Hz: %d poses in 3 s (cap 2/s)" % (b - a))
    finally:
        py.stop()
        cpp.quit()


ARGS = ["こんにちは世界", 'say "hi"', "back\\slash \\n literal", "line1\nline2\r\n", "", "tab\there",
        "\U0001F600 emoji", '{"json":[1,2]}']


def s4(ctx):
    """4. RPC: broadcast / single / multi target, both directions, awkward strings, rate limit."""
    room = room_name("s4")
    cpp = Cpp(ctx.binary, room)
    p1 = Py(room).start()
    p2 = Py(room).start()
    try:
        cpp.wait_event("READY", timeout=10)
        n1, n2 = p1.wait_ready(), p2.wait_ready()
        cno = cpp.state()["clientNo"]
        time.sleep(0.5)

        def py_got(p, fn):
            return [(s, a) for (_, s, f, a) in p.snap(p.rpcs) if f == fn]

        fn = "Broadcast_日本語"
        m = cpp.mark()
        cpp.rpc(fn, ARGS)
        wait_until(lambda: py_got(p1, fn) and py_got(p2, fn) and cpp.rpc_events(m, fn), 6, what="broadcast delivery")
        check(py_got(p1, fn)[0] == (cno, ARGS) and py_got(p2, fn)[0] == (cno, ARGS), "C++ broadcast RPC with awkward args reaches both python clients")
        check(cpp.rpc_events(m, fn)[0] == (cno, fn, ARGS), "broadcast is echoed back to the C++ sender (server semantics)")

        fn = "Single"
        m = cpp.mark()
        cpp.rpc(fn, ["a", "b"], [n1])
        wait_until(lambda: py_got(p1, fn), 6, what="single target")
        time.sleep(0.8)
        check(py_got(p1, fn) == [(cno, ["a", "b"])] and not py_got(p2, fn) and not cpp.rpc_events(m, fn), "C++ single-target RPC reaches only that client")

        fn = "Multi"
        m = cpp.mark()
        cpp.rpc(fn, ["x"], [n1, n2])
        wait_until(lambda: py_got(p1, fn) and py_got(p2, fn), 6, what="multi target")
        time.sleep(0.8)
        check(py_got(p1, fn) == [(cno, ["x"])] and py_got(p2, fn) == [(cno, ["x"])] and not cpp.rpc_events(m, fn), "C++ multi-target RPC reaches exactly the targets")

        fn = "EmptyArgs"
        cpp.rpc(fn, [])
        wait_until(lambda: py_got(p1, fn), 6, what="empty args")
        check(py_got(p1, fn)[0] == (cno, []), "empty argument array round trips")
        fn = "EmptyString"
        cpp.rpc(fn, [""])
        wait_until(lambda: py_got(p1, fn), 6, what="empty string arg")
        check(py_got(p1, fn)[0] == (cno, [""]), "single empty-string argument round trips")

        # Python -> C++
        fn = "FromPy_あ"
        m = cpp.mark()
        p1.m.rpc(fn, ARGS)
        wait_until(lambda: cpp.rpc_events(m, fn), 6, what="python broadcast")
        check(cpp.rpc_events(m, fn)[0] == (n1, fn, ARGS), "Python broadcast RPC (json.dumps, ensure_ascii) decoded by C++")
        fn = "PySingle"
        m = cpp.mark()
        p1.m.rpc(fn, ["only", "cpp"], [cno])
        wait_until(lambda: cpp.rpc_events(m, fn), 6, what="python single")
        time.sleep(0.6)
        check(cpp.rpc_events(m, fn)[0] == (n1, fn, ["only", "cpp"]) and not py_got(p2, fn), "Python single-target RPC reaches C++ only")
        fn = "PyMulti"
        m = cpp.mark()
        p2.m.rpc(fn, ["m"], [cno, n1])
        wait_until(lambda: cpp.rpc_events(m, fn) and py_got(p1, fn), 6, what="python multi")
        time.sleep(0.6)
        check(cpp.rpc_events(m, fn)[0][0] == n2 and py_got(p1, fn) and not py_got(p2, fn), "Python multi-target RPC reaches C++ and the other python client, not the sender")

        # Rate limit (client side, RPCManager semantics): 5 per 1 s window
        cpp.cmd("rpclimit 5 1.0")
        st0 = cpp.stats()
        cpp.cmd("rpcburst %s 20" % hx("rl"))
        time.sleep(1.5)
        got = len(py_got(p1, "rl"))
        st1 = cpp.stats()
        check(got == 5, "rate limit: 5 of 20 burst RPCs delivered (got %d)" % got)
        check(int(st1["rpclimited"] - st0["rpclimited"]) == 15, "rate limiter dropped 15 RPCs (stats)")
        time.sleep(1.1)
        cpp.rpc("after_window", ["ok"])
        wait_until(lambda: py_got(p1, "after_window"), 5, what="quota recovered")
        check(True, "quota recovers after the window")
        cpp.cmd("rpclimit 0 1.0")
        cpp.cmd("rpcburst %s 12" % hx("nolimit"))
        time.sleep(1.5)
        check(len(py_got(p1, "nolimit")) == 12, "rate limit disabled (<=0): all 12 delivered (got %d)" % len(py_got(p1, "nolimit")))
    finally:
        p1.stop()
        p2.stop()
        cpp.quit()


def s5(ctx):
    """5. Global / Client network variables."""
    room = room_name("s5")
    cpp = Cpp(ctx.binary, room)
    # Operations issued before the handshake must be queued and delivered later.
    check(cpp.setclient("early_c", "e1") and cpp.setglobal("early_g", "e2"), "variable set before Ready is accepted (late binding)")
    py = Py(room).start()
    cpp2 = None
    try:
        cpp.wait_event("READY", timeout=10)
        pno = py.wait_ready()
        cno = cpp.state()["clientNo"]
        wait_until(lambda: py.m.get_global_variable("early_g") == "e2" and py.m.get_client_variable(cno, "early_c") == "e1", 6, what="early variables")
        check(True, "variables set before the handshake reached the server and python")

        name = "g_名前"
        m = cpp.mark()
        check(cpp.setglobal(name, "値一"), "SetGlobalVariable accepted")
        wait_until(lambda: any(g[1] == name for g in py.snap(py.gvars)), 6, what="python global event")
        ev = [g for g in py.snap(py.gvars) if g[1] == name][0]
        check(ev[2] is None and ev[3] == "値一", "python saw global change (old=None, new=value)")
        e = cpp.wait_event("GVAR", m, lambda a: unhx(a[0]) == name, 6)
        check(unopt(e[2][1]) is None and unopt(e[2][2]) == "値一", "C++ OnGlobalVariableChanged echo (old=null, new=value)")
        time.sleep(0.35)
        m = cpp.mark()
        cpp.setglobal(name, "値二")
        e = cpp.wait_event("GVAR", m, lambda a: unhx(a[0]) == name, 6)
        check(unopt(e[2][1]) == "値一" and unopt(e[2][2]) == "値二", "C++ global change carries old and new value")
        wait_until(lambda: any(g[1] == name and g[3] == "値二" for g in py.snap(py.gvars)), 6, what="python second change")
        ev = [g for g in py.snap(py.gvars) if g[1] == name and g[3] == "値二"][0]
        check(ev[2] == "値一", "python saw old=value1 new=value2")
        r = cpp.cmd("getglobal %s" % hx(name))
        check(r[1] == "1" and unhx(r[2]) == "値二", "GetGlobalVariable returns current value")

        m = cpp.mark()
        py.m.set_global_variable("g_py", "abc")
        e = cpp.wait_event("GVAR", m, lambda a: unhx(a[0]) == "g_py", 6)
        check(unopt(e[2][1]) is None and unopt(e[2][2]) == "abc", "Python global set -> C++ change notification")

        m = cpp.mark()
        py.m.set_client_variable(pno, "c_py", "y")
        e = cpp.wait_event("CVAR", m, lambda a: a[0] == str(pno) and unhx(a[1]) == "c_py", 6)
        check(unopt(e[2][2]) is None and unopt(e[2][3]) == "y", "Python client variable -> C++ OnClientVariableChanged(clientNo, name, null, value)")
        m = cpp.mark()
        py.m.set_client_variable(cno, "c_from_py", "z")
        cpp.wait_event("CVAR", m, lambda a: a[0] == str(cno) and unhx(a[1]) == "c_from_py", 6)
        check(cpp.cmd("getclient %s %d" % (hx("c_from_py"), cno))[1:] == ["1", hx("z")], "Python wrote a variable of the C++ client; GetClientVariable sees it")

        n_py = len(py.snap(py.cvars))
        check(cpp.setclient("c_cpp", "x"), "SetClientVariable (own client) accepted")
        wait_until(lambda: any(c[1] == cno and c[2] == "c_cpp" for c in py.snap(py.cvars)), 6, what="python client var event")
        ev = [c for c in py.snap(py.cvars) if c[1] == cno and c[2] == "c_cpp"][0]
        check(ev[3] is None and ev[4] == "x", "C++ client variable -> python event (old=None,new=x)")
        check(py.m.get_client_variable(cno, "c_cpp") == "x", "python cache holds the C++ client variable")
        time.sleep(0.35)
        cpp.setclient("c_cpp", "x2")
        wait_until(lambda: any(c[2] == "c_cpp" and c[4] == "x2" for c in py.snap(py.cvars)), 6, what="python second change")
        ev = [c for c in py.snap(py.cvars) if c[2] == "c_cpp" and c[4] == "x2"][0]
        check(ev[3] == "x", "client variable change carries old value")

        # Late joiner: initial sync (no 2 s timeout wait).
        cpp2 = Cpp(ctx.binary, room)
        t_start = cpp2.events[0][0]
        e_ready = cpp2.wait_event("READY", timeout=8)
        dt = e_ready[0] - t_start
        check(dt < 1.8, "late joiner became Ready via the initial sync in %.2f s (< 2 s fallback)" % dt)
        gv = {unhx(e[2][0]): unopt(e[2][2]) for e in cpp2.find_events("GVAR")}
        check(gv.get(name) == "値二" and gv.get("g_py") == "abc" and gv.get("early_g") == "e2", "late joiner received all global variables: %s" % sorted(gv))
        def cv_now():
            return {(int(e[2][0]), unhx(e[2][1])): unopt(e[2][3]) for e in cpp2.find_events("CVAR")}
        # Ready fires on the first sync message; the client variable snapshot may land a moment later.
        try_wait(lambda: cv_now().get((cno, "c_from_py")) == "z" and cv_now().get((pno, "c_py")) == "y", 4, "client variable sync")
        cv = cv_now()
        check(cv.get((cno, "c_cpp")) == "x2" and cv.get((pno, "c_py")) == "y" and cv.get((cno, "c_from_py")) == "z",
              "late joiner received all client variables")

        # ClearMyClientVariables
        m = cpp.mark()
        m2 = cpp2.mark()
        n_before = len(py.snap(py.cvars))
        check(cpp.cmd("clearclient")[1] == "ok", "ClearMyClientVariables accepted")
        cleared = {unhx(e[2][1]) for e in cpp.find_events("CVAR", m, lambda a: a[0] == str(cno) and a[3] == "~")}
        check({"early_c", "c_cpp", "c_from_py"} <= cleared, "local clear fires removal events for every own variable: %s" % sorted(cleared))
        wait_until(lambda: not py.m.get_all_client_variables(cno), 6, what="python cache cleared")
        pcleared = {c[2] for c in py.snap(py.cvars)[n_before:] if c[1] == cno and c[4] is None}
        check({"early_c", "c_cpp", "c_from_py"} <= pcleared, "python saw the removals (new=None)")
        wait_until(lambda: {unhx(e[2][1]) for e in cpp2.find_events("CVAR", m2, lambda a: a[0] == str(cno) and a[3] == "~")} >= {"c_cpp"}, 6, what="cpp2 removal")
        check(cpp2.cmd("getclient %s %d" % (hx("c_cpp"), cno))[1] == "0", "second C++ client also dropped the cleared variables")
        check(py.m.get_client_variable(pno, "c_py") == "y", "other clients' variables survive ClearMyClientVariables")
    finally:
        py.stop()
        cpp.quit()
        if cpp2:
            cpp2.quit()

    # Limits (Unity: name <= 64, value <= 1024 UTF-16 units, 100 variables)
    room2 = room_name("s5len")
    a = Cpp(ctx.binary, room2)
    try:
        a.wait_event("READY", timeout=10)
        check(not a.setglobal("n" * 65, "v"), "name of 65 chars is rejected")
        check(not a.setglobal("", "v"), "empty name is rejected")
        check(not a.setglobal("big", "v" * 1025), "value of 1025 chars is rejected")
        check(a.setglobal("n" * 64, "v"), "name of 64 chars is accepted")
        check(a.setglobal("big", "v" * 1024), "value of 1024 chars is accepted")
        check(a.setglobal("wide", "\U0001F600" * 512), "1024 UTF-16 units (512 emoji) accepted")
        check(not a.setglobal("wide2", "\U0001F600" * 513), "1026 UTF-16 units (513 emoji) rejected")
        wait_until(lambda: a.cmd("getglobal %s" % hx("big"))[1] == "1", 5, what="big value echoed")
        check(unhx(a.cmd("getglobal %s" % hx("big"))[2]) == "v" * 1024, "1024 char value stored intact")
    finally:
        a.quit()
    room3 = room_name("s5lim")
    b = Cpp(ctx.binary, room3)
    try:
        b.wait_event("READY", timeout=10)
        r = b.cmd("bigset %s 100" % hx("lim"))
        check(r[1] == "100", "100 distinct global variables accepted")
        wait_until(lambda: b.state()["gcount"] == 100, 10, what="100 variables synced")
        check(not b.setglobal("one_too_many", "v"), "the 101st global variable is rejected (limit 100)")
        check(b.setglobal("lim_000", "changed"), "an existing variable can still be updated at the limit")
    finally:
        b.quit()


def s6(ctx):
    """6. A stealth C++ client is invisible as an avatar (server rule), but registered and alive."""
    room = room_name("s6")
    py = Py(room).start()
    cpp = Cpp(ctx.binary, room, stealth=True)
    py2 = None
    try:
        cpp.wait_event("READY", timeout=10)
        pno = py.wait_ready()
        cno = cpp.state()["clientNo"]
        check(cno > 0, "stealth client completed the handshake (clientNo %d)" % cno)
        wait_until(lambda: py.m.get_client_no(cpp.device) == cno, 6, what="python knows the stealth client")
        wait_until(lambda: py.m.is_client_stealth_mode(cno), 6, what="python sees stealth flag")
        check(True, "python: is_client_stealth_mode(cpp) == True")
        t_end = time.time() + 4.0
        seen = False
        while time.time() < t_end:
            snap = py.m.get_room_transform_data()
            if snap and cno in snap.clients:
                seen = True
            time.sleep(0.05)
        check(not seen, "stealth C++ client never appears in the python room snapshot")
        check(not any(c[1] == cno for c in py.snap(py.connected)), "python never got on_avatar_connected for the stealth client")
        check(cpp.cmd("stealthof %d" % cno)[1] == "1" and cpp.state()["stealth"], "C++ IsClientStealthMode(self) == true")
        wait_until(lambda: pno in cpp.state()["alive"], 6, what="cpp sees python")
        st = cpp.state()
        check(cno not in st["alive"] and cno in st["aliveall"], "GetAliveClients(false) excludes the stealth self, (true) includes it")
        check(cpp.stats()["posessent"] == 0, "stealth client sends no avatar poses")
        # Alive beyond the server's 5 s client timeout thanks to the 1 Hz stealth heartbeat.
        time.sleep(5.0)
        py2 = Py(room).start()
        py2.wait_ready()
        wait_until(lambda: py2.m.get_client_no(cpp.device) == cno, 6, what="late python sees the stealth client")
        check(py2.m.get_client_no(cpp.device) == cno and py2.m.is_client_stealth_mode(cno), "stealth client still registered after > 5 s (heartbeat works)")
        # RPC from a stealth client works.
        cpp.rpc("stealth_rpc", ["hi"])
        wait_until(lambda: any(f == "stealth_rpc" for (_, _, f, _) in py.snap(py.rpcs)), 5, what="stealth rpc")
        check(True, "stealth client can send RPCs")
        # Leave stealth at runtime.
        cpp.cmd("stealth 0")
        wait_until(lambda: (py.m.get_client_transform_data(cno) is not None), 8, what="avatar becomes visible")
        check(True, "after SetStealthMode(false) the avatar appears in the python snapshot")
        wait_until(lambda: not py.m.is_client_stealth_mode(cno), 6, what="stealth cleared")
        try_wait(lambda: cpp.cmd("stealthof %d" % cno)[1] == "0", 6, "C++ mapping update")
        check(cpp.cmd("stealthof %d" % cno)[1] == "0" and not cpp.state()["stealth"], "C++ reports stealth cleared")
    finally:
        py.stop()
        if py2:
            py2.stop()
        cpp.quit()


OBJ = 0x1234ABCD


def s7(ctx):
    """7. Object sync and ownership against the server (request / transfer / reject / release)."""
    room = room_name("s7")
    cpp = Cpp(ctx.binary, room)
    raw = RawPeer(room)
    try:
        cpp.cmd("objreg %d" % OBJ)
        cpp.wait_event("READY", timeout=10)
        wait_until(lambda: (raw.pump(0.1), raw.client_no)[1], 8, what="raw peer mapping")
        cno, rno = cpp.state()["clientNo"], raw.client_no
        m = cpp.mark()
        cpp.cmd("objreq %d" % OBJ)
        e = cpp.wait_event("OWNER", m, lambda a: a[0] == str(OBJ), 6)
        check(e[2] == [str(OBJ), str(cno), "0"], "C++ ownership request granted: OnOwnershipChanged(new=self, prev=0)")
        raw.pump(0.5)
        check((OBJ, cno, 0) in raw.changed, "other client was told about the new owner")
        check(cpp.cmd("getobj %d" % OBJ)[2:4] == ["owner=%d" % cno, "mine=1"], "IsObjectOwnedByMe == true")

        cpp.cmd("objhold %d on 1 1.0 2.0 3.0" % OBJ)
        raw.objects.clear()
        raw.object_seqs.clear()
        t0 = time.time()
        wait_until(lambda: (raw.pump(0.1), OBJ in raw.objects)[1], 6, what="object pose broadcast")
        raw.pump(2.0)
        o = raw.objects[OBJ]
        check(o["ownerClientNo"] == cno and abs(o["posY"] - 2.0) < 0.02 and abs(o["posZ"] - 3.0) < 0.02 and 0.65 <= o["posX"] <= 1.35,
              "owned object pose reaches other clients (pos %.2f,%.2f,%.2f)" % (o["posX"], o["posY"], o["posZ"]))
        seqs = len(raw.object_seqs.get(OBJ, ()))
        check(seqs >= 8 and seqs <= 30, "object pose rate bounded by SendRate: %d distinct seqs in %.1f s" % (seqs, time.time() - t0))

        # Transfer: the other client takes the object.
        m = cpp.mark()
        raw.request(OBJ, 2)
        e = cpp.wait_event("OWNER", m, lambda a: a[0] == str(OBJ), 6)
        check(e[2] == [str(OBJ), str(rno), str(cno)], "ownership transferred to the other client: OnOwnershipChanged(new=other, prev=self)")
        check(cpp.cmd("getobj %d" % OBJ)[3] == "mine=0", "IsObjectOwnedByMe == false after transfer")
        for _ in range(25):
            raw.send_object_pose(OBJ, (7.0, 8.0, 9.0))
            raw.pump(0.1)
        o = cpp.cmd("getobj %d" % OBJ)
        kv = parse_kv(o)
        pos = [float(x) for x in kv["pos"].split(",")] if "pos" in kv else None
        check(pos is not None and vclose(pos, (7.0, 8.0, 9.0), 0.02) and kv["owner"] == str(rno),
              "C++ receives the new owner's object pose via OnObjectStateUpdate (%s)" % (kv.get("pos")))
        raw.pump(1.0)
        o = raw.objects[OBJ]
        check(o["ownerClientNo"] == rno and abs(o["posX"] - 7.0) < 0.02, "former owner no longer overwrites the pose (still holding locally)")

        # Reject: releasing an object we do not own.
        m = cpp.mark()
        cpp.cmd("objrel %d" % OBJ)
        e = cpp.wait_event("REJECT", m, lambda a: a[0] == str(OBJ), 6)
        check(e[2] == [str(OBJ), str(rno), "1"], "release by a non-owner is rejected (owner=%d, reason=1)" % rno)

        # Release by the real owner.
        m = cpp.mark()
        raw.request(OBJ, 1)
        e = cpp.wait_event("OWNER", m, lambda a: a[0] == str(OBJ), 6)
        check(e[2] == [str(OBJ), "0", str(rno)], "owner released: OnOwnershipChanged(new=0, prev=other)")
        # Take it again, then release.
        m = cpp.mark()
        cpp.cmd("objreq %d" % OBJ)
        cpp.wait_event("OWNER", m, lambda a: a[0] == str(OBJ) and a[1] == str(cno), 6)
        m = cpp.mark()
        cpp.cmd("objrel %d" % OBJ)
        e = cpp.wait_event("OWNER", m, lambda a: a[0] == str(OBJ) and a[1] == "0", 6)
        check(e[2] == [str(OBJ), "0", str(cno)], "C++ released its own object")
        check(cpp.cmd("getobj %d" % OBJ)[2] == "owner=0", "GetObjectOwner == 0 after release")
    finally:
        raw.close()
        cpp.quit()


def s8(ctx):
    """8. Disconnect detection follows the server's client timeout."""
    room = room_name("s8")
    cpp = Cpp(ctx.binary, room)
    p1 = Py(room).start()
    try:
        cpp.wait_event("READY", timeout=10)
        n1 = p1.wait_ready()
        wait_until(lambda: n1 in cpp.state()["alive"], 6, what="python avatar visible")
        m = cpp.mark()
        t_stop = time.time()
        p1.stop()
        e = cpp.wait_event("AVATAR-", m, lambda a: a == [str(n1)], 20)
        dt = e[0] - t_stop
        note("OnAvatarDisconnected arrived %.1f s after the python client stopped (server client_timeout = 5 s)" % dt)
        check(4.0 <= dt <= 13.0, "disconnect detected %.1f s after the peer vanished (server timeout 5 s + broadcast)" % dt)
        check(n1 not in cpp.state()["alive"], "GetAliveClients no longer contains the departed client")
        check(len(cpp.find_events("AVATAR-", m)) == 1, "exactly one OnAvatarDisconnected")
    finally:
        p1.stop()
    # Symmetric direction: python sees the C++ client go away.
    cpp2 = Cpp(ctx.binary, room)
    p2 = Py(room).start()
    try:
        cpp2.wait_event("READY", timeout=10)
        p2.wait_ready()
        c2 = cpp2.state()["clientNo"]
        wait_until(lambda: any(c[1] == c2 for c in p2.snap(p2.connected)), 6, what="python sees cpp2")
        t_kill = time.time()
        cpp2.kill()
        wait_until(lambda: any(c[1] == c2 for c in p2.snap(p2.disconnected)), 20, what="python sees cpp2 leave")
        dt = [c for c in p2.snap(p2.disconnected) if c[1] == c2][0][0] - t_kill
        check(4.0 <= dt <= 13.0, "python detected the vanished C++ client after %.1f s (idle timeout proves C++ heartbeats keep it alive otherwise)" % dt)
    finally:
        p2.stop()
        cpp.quit()
        cpp2.kill()


def s9(ctx):
    """9. Server stop / restart: automatic recovery (HELLO re-sent, Ready again, poses and RPCs flow)."""
    room = room_name("s9")
    cpp = Cpp(ctx.binary, room)
    p1 = Py(room).start()
    p2 = None
    try:
        cpp.wait_event("READY", timeout=10)
        n1 = p1.wait_ready()
        wait_until(lambda: n1 in cpp.state()["alive"], 6, what="python visible")
        cpp.setglobal("persist", "1")
        m = cpp.mark()
        t_stop = time.time()
        ctx.server.stop()
        e = cpp.wait_event("CONN", m, lambda a: a == ["0"], 10)
        check(True, "OnConnectionStateChanged(false) %.1f s after the server stopped" % (e[0] - t_stop))
        e = cpp.wait_event("AVATAR-", m, lambda a: a == [str(n1)], 10)
        check(True, "remote avatars dropped on connection loss (OnAvatarDisconnected)")
        st = cpp.state()
        check(not st["ready"] and st["clientNo"] == 0, "IsReady() false and clientNo reset while the server is down")
        time.sleep(2.0)
        check(not cpp.state()["ready"], "stays not-ready while the server is down (no crash, reconnect attempts running)")
        t_start = time.time()
        ctx.server.start()
        e = cpp.wait_event("READY", m, timeout=25)
        dt = e[0] - t_start
        check(dt < 15.0, "Ready again %.1f s after the server came back" % dt)
        st = cpp.state()
        check(st["ready"] and st["clientNo"] > 0 and st["readycount"] == 2, "state after recovery: clientNo=%d readycount=%d" % (st["clientNo"], st["readycount"]))
        check(cpp.has_event("LOCALNO", m), "client number re-assigned after the re-handshake (HELLO was re-sent)")

        p1.stop()
        p2 = Py(room).start()
        n2 = p2.wait_ready()
        cno = st["clientNo"]
        wait_until(lambda: n2 in cpp.state()["alive"], 8, what="cpp sees new python after restart")
        check(True, "C++ sees a client that joined after the restart")
        wait_until(lambda: p2.m.get_client_transform_data(cno) is not None, 8, what="python sees cpp pose after restart")
        check(True, "C++ poses flow again after the restart")
        m = cpp.mark()
        cpp.rpc("after_restart", ["a"])
        wait_until(lambda: any(f == "after_restart" for (_, _, f, _) in p2.snap(p2.rpcs)), 6, what="rpc to python")
        p2.m.rpc("to_cpp_after_restart", ["b"])
        wait_until(lambda: cpp.rpc_events(m, "to_cpp_after_restart"), 6, what="rpc to cpp")
        check(True, "RPCs flow in both directions after the restart")
        cpp.setglobal("after", "2")
        wait_until(lambda: p2.m.get_global_variable("after") == "2", 6, what="global var after restart")
        check(True, "network variables flow after the restart")
    finally:
        p1.stop()
        if p2:
            p2.stop()
        cpp.quit()
        if ctx.server.proc is None:
            ctx.server.start()


def s10(ctx):
    """10. SetRoomId: old room state disappears, new room becomes Ready."""
    ra, rb = room_name("s10a"), room_name("s10b")
    cpp = Cpp(ctx.binary, ra)
    pa = Py(ra).start()
    pb = Py(rb).start()
    try:
        cpp.cmd("objreg %d" % OBJ)
        cpp.wait_event("READY", timeout=10)
        na = pa.wait_ready()
        nb = pb.wait_ready()
        cno_a = cpp.state()["clientNo"]
        wait_until(lambda: na in cpp.state()["alive"], 6, what="python A visible")
        cpp.setglobal("gA", "1")
        cpp.setclient("cA", "1")
        wait_until(lambda: cpp.cmd("getglobal %s" % hx("gA"))[1] == "1", 5, what="gA echoed")
        cpp.cmd("objreq %d" % OBJ)
        wait_until(lambda: cpp.cmd("getobj %d" % OBJ)[3] == "mine=1", 5, what="object owned")

        m = cpp.mark()
        cpp.cmd("room %s" % hx(rb))
        check(cpp.has_event("AVATAR-", m, lambda a: a == [str(na)]), "old room peers reported disconnected immediately")
        check(cpp.has_event("CONN", m, lambda a: a == ["0"]), "connection state reports the switch")
        st = cpp.state()
        check(st["clientNo"] == 0 and not st["ready"] and st["alive"] == [], "state cleared right after SetRoomId")
        check(cpp.cmd("getglobal %s" % hx("gA"))[1] == "0" and cpp.cmd("getclient %s %d" % (hx("cA"), cno_a))[1] == "0",
              "old room variables are gone")
        check(cpp.cmd("getobj %d" % OBJ)[2] == "owner=0", "object ownership reset")
        check(cpp.cmd("noof %s" % hx(pa.device))[1] == "0", "old room device mapping removed")
        check(cpp.state()["room"] == rb, "GetRoomId reports the new room")

        e = cpp.wait_event("READY", m, timeout=15)
        st = cpp.state()
        check(st["ready"] and st["clientNo"] > 0 and st["readycount"] == 2, "Ready again in the new room (clientNo=%d)" % st["clientNo"])
        wait_until(lambda: nb in cpp.state()["alive"], 8, what="python B visible")
        cno_b = st["clientNo"]
        # (client numbers are per room, so python A and python B may both be 1: compare whole lists)
        check(sorted(cpp.state()["alive"]) == sorted([nb, cno_b]), "only the new room's clients are visible: %s" % cpp.state()["alive"])
        check(cpp.cmd("noof %s" % hx(pb.device))[1] == str(nb), "new room device mapping known")
        wait_until(lambda: pb.m.get_client_transform_data(cno_b) is not None, 8, what="python B sees cpp")
        check(True, "python B sees the C++ avatar in the new room")
        mm = cpp.mark()
        pa.m.rpc("toA", ["x"])
        pb.m.rpc("toB", ["y"])
        wait_until(lambda: cpp.rpc_events(mm, "toB"), 6, what="rpc from new room")
        time.sleep(0.8)
        check(not cpp.rpc_events(mm, "toA"), "RPCs of the old room are not delivered")
        cpp.rpc("fromC", ["z"])
        wait_until(lambda: any(f == "fromC" for (_, _, f, _) in pb.snap(pb.rpcs)), 6, what="rpc to new room")
        time.sleep(0.5)
        check(not any(f == "fromC" for (_, _, f, _) in pa.snap(pa.rpcs)), "C++ RPCs go to the new room only")
        t0 = time.time()
        wait_until(lambda: any(c[1] == cno_a for c in pa.snap(pa.disconnected)), 20, what="python A sees cpp leave")
        note("python A noticed the C++ client leaving its room after %.1f s" % (time.time() - t0))
        check(True, "old room clients see the C++ client disappear")

        # And back.
        m = cpp.mark()
        cpp.cmd("room %s" % hx(ra))
        cpp.wait_event("READY", m, timeout=15)
        check(try_wait(lambda: na in cpp.state()["alive"], 8) is not None, "switching back to the first room works (python A visible again)")
        st = cpp.state()
        check(st["readycount"] == 3, "third Ready event after switching back")
    finally:
        pa.stop()
        pb.stop()
        cpp.quit()


def s11(ctx):
    """11. 50 simulated clients: the C++ client keeps receiving room poses without errors."""
    room = room_name("s11")
    venv_bin = os.path.join(ctx.venv, "bin", "styly-netsync-simulator")
    sim = subprocess.Popen([venv_bin, "--clients", "50", "--server", "127.0.0.1", "--control-port", str(CONTROL), "--transform-port",
                            str(TRANSFORM), "--sub-port", str(PUB), "--room", room, "--log-level", "WARNING"],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, start_new_session=True)
    PROCS.append(sim)
    lines = []
    threading.Thread(target=lambda: [lines.append(l) for l in sim.stdout], daemon=True).start()
    cpp = None
    try:
        time.sleep(3.0)
        cpp = Cpp(ctx.binary, room)
        cpp.wait_event("READY", timeout=15)
        ok = try_wait(lambda: len(cpp.state()["alive"]) >= 50, 30, "50 remote clients")
        st = cpp.state()
        check(ok is not None, "C++ sees the simulated clients (alive=%d incl. self)" % len(st["alive"]))
        time.sleep(1.0)
        s0, t0 = cpp.stats(), time.time()
        samples = []
        for _ in range(15):
            time.sleep(1.0)
            samples.append(cpp.stats())
        s1_, t1 = samples[-1], time.time()
        wall = t1 - t0
        rate_frames = (s1_["poseframes"] - s0["poseframes"]) / wall
        rate_deliv = (s1_["posedelivered"] - s0["posedelivered"]) / wall
        cpu = (s1_["cpu"] - s0["cpu"]) / wall
        note("load (50 clients, %.0f s): room pose frames %.1f/s, delivered to game thread %.1f/s, dropped(latest-wins) %.1f/s, "
             "C++ process CPU %.1f%% of one core, messages %.0f/s" %
             (wall, rate_frames, rate_deliv, (s1_["posedropped"] - s0["posedropped"]) / wall, cpu * 100.0,
              (s1_["msgs"] - s0["msgs"]) / wall))
        check(rate_frames >= 5.0, "receives room poses continuously (%.1f frames/s)" % rate_frames)
        check(rate_deliv >= 5.0, "game thread processes %.1f room poses/s" % rate_deliv)
        check(s1_["decodeerr"] == 0, "no decode errors (%d)" % s1_["decodeerr"])
        check(s1_["forced"] == 0 and s1_["ctrlqdrop"] == 0 and s1_["ctrlexpired"] == 0, "no forced reconnects / control drops / expiries")
        check(len(cpp.state()["alive"]) >= 50 and cpp.state()["ready"], "still Ready with %d clients alive" % len(cpp.state()["alive"]))
        errs = [l for l in cpp.err if "[core 3]" in l or "[core 2]" in l]
        check(not errs, "no warnings/errors logged by the core (%d)" % len(errs))
        # A pose sanity check of one remote.
        some = [n for n in cpp.state()["alive"] if n != st["clientNo"]][:1]
        if some:
            p = cpp.pose(some[0])
            check(p is not None and p["flags"] & F_HEAD, "remote pose data present and decoded")
    finally:
        if cpp:
            cpp.quit()
        try:
            os.killpg(sim.pid, signal.SIGINT)
            sim.wait(10)
        except Exception:
            try:
                os.killpg(sim.pid, signal.SIGKILL)
            except Exception:
                pass
        if sim in PROCS:
            PROCS.remove(sim)


def s12(ctx):
    """12 (extra). Version compatibility: mismatch notification + halt, patch difference tolerated."""
    room = room_name("s12")
    bad = Cpp(ctx.binary, room, extra=["--version", "0.16.0"])
    try:
        e = bad.wait_event("VERSION", timeout=10)
        check(e[2] == ["0.17.5", "0.16.0"], "OnVersionMismatch(server 0.17.5, client 0.16.0) fired: %s" % e[2])
        time.sleep(2.5)
        st = bad.state()
        check(st["halted"] and not st["connected"] and not st["ready"], "networking halted after the mismatch (like Unity StopNetworking)")
        check(not bad.has_event("READY"), "OnReady never fires on a mismatched client")
    finally:
        bad.quit()
    for version, label in (("0.17.0", "patch differs"), ("unknown", "unknown version")):
        ok = Cpp(ctx.binary, room, extra=["--version", version])
        try:
            ok.wait_event("READY", timeout=10)
            check(not ok.has_event("VERSION") and ok.state()["ready"], "compatible (%s): Ready, no mismatch event" % label)
        finally:
            ok.quit()


def s13(ctx):
    """13 (extra). Server silence (frozen server process) forces a socket rebuild; recovery after it resumes."""
    room = room_name("s13")
    cpp = Cpp(ctx.binary, room, silence=3.0)
    p1 = Py(room).start()
    try:
        cpp.wait_event("READY", timeout=10)
        p1.wait_ready()
        time.sleep(2.5)  # make sure messages were received so the silence timer is armed
        m = cpp.mark()
        os.killpg(ctx.server.proc.pid, signal.SIGSTOP)
        try:
            t0 = time.time()
            try_wait(lambda: cpp.stats()["forced"] >= 1, 12, "forced reconnect")
            dt = time.time() - t0
            check(cpp.stats()["forced"] >= 1, "silence detected and sockets rebuilt after %.1f s (limit 3 s)" % dt)
            check(2.5 <= dt <= 9.0, "silence timeout honoured (%.1f s)" % dt)
            check(cpp.has_event("CONN", m, lambda a: a == ["0"]), "connection loss reported")
        finally:
            os.killpg(ctx.server.proc.pid, signal.SIGCONT)
        e = cpp.wait_event("READY", m, timeout=20)
        check(True, "Ready again %.1f s after the server resumed" % (e[0] - t0 - dt))
        check(cpp.state()["readycount"] == 2, "second Ready after the rebuild")
    finally:
        p1.stop()
        cpp.quit()


# --------------------------------------------------------------------------------------------
# Phase 2: moving floors (14, 15) and offline mode (16)
# --------------------------------------------------------------------------------------------
FLOOR_BIT = 64
FLOOR_ID_A = 0x1234ABCD
FLOOR_ID_TEXT = "0x1234ABCD"


def qconj(q):
    return (-q[0], -q[1], -q[2], q[3])


def qrot(q, v):
    """Rotate vector v by unit quaternion q (Unity convention)."""
    qx, qy, qz, qw = q
    # t = 2 * cross(q.xyz, v); v' = v + w * t + cross(q.xyz, t)
    tx = 2.0 * (qy * v[2] - qz * v[1])
    ty = 2.0 * (qz * v[0] - qx * v[2])
    tz = 2.0 * (qx * v[1] - qy * v[0])
    return (v[0] + qw * tx + (qy * tz - qz * ty), v[1] + qw * ty + (qz * tx - qx * tz), v[2] + qw * tz + (qx * ty - qy * tx))


def to_floor_local(floor, world):
    """world = (pos, rot), floor = (pos, rot) -> pose in the floor's local space (Unity InverseTransformPoint, no scale)."""
    fp, fr = floor
    wp, wr = world
    d = (wp[0] - fp[0], wp[1] - fp[1], wp[2] - fp[2])
    return qrot(qconj(fr), d), qmul(qconj(fr), wr)


def to_floor_world(floor, local):
    """local = (pos, rot) in the floor's space -> world pose (TransformPoint, rotation = floor * local)."""
    fp, fr = floor
    lp, lr = local
    r = qrot(fr, lp)
    return (fp[0] + r[0], fp[1] + r[1], fp[2] + r[2]), qmul(fr, lr)


def yaw_quat(deg):
    return qaxis((0, 1, 0), deg)


def floor_cmd(cpp, name, floor_id, floor):
    pos, rot = floor
    return cpp.cmd("%s 0x%X %s" % (name, floor_id, " ".join("%.6f" % v for v in tuple(pos) + tuple(rot))))


def py_pose_of(c):
    """Pose objects of the official client -> ((pos), (rot)) tuples."""
    def t(x):
        return (x.pos_x, x.pos_y, x.pos_z), (x.rot_x, x.rot_y, x.rot_z, x.rot_w)
    return {"head": t(c.head), "right": t(c.right_hand), "left": t(c.left_hand), "phys": t(c.physical),
            "virt": [t(v) for v in (c.virtuals or [])], "flags": c.flags}


def pose_close(a, b, pos_tol=POS_TOL, rot_tol=ROT_TOL_DEG):
    return vclose(a[0], b[0], pos_tol) and qangle(a[1], b[1]) < rot_tol


def parse_smoothed(cpp, no):
    r = cpp.cmd("getsmooth %d" % no)
    if r[2] == "none":
        return None
    kv = parse_kv(r[2:])

    def tr(s):
        v = [float(x) for x in s.split(",")]
        return tuple(v[:3]), tuple(v[3:])
    return {"floorlocal": kv["floorlocal"] == "1", "applied": kv["applied"] == "1", "held": kv["held"] == "1",
            "head": tr(kv["head"]), "headlocal": tr(kv["headlocal"]), "right": tr(kv["right"]), "phys": tr(kv["phys"]),
            "presence": None if kv["presence"] == "-" else tr(kv["presence"])}


def s14(ctx):
    """14 (phase 2). C++ client boards a moving floor: the official Python client sees @system:movingFloor,
    the MovingFloorLocal flag and floor-local values (following the floor); leaving clears all of it."""
    room = room_name("s14")
    cpp = Cpp(ctx.binary, room)
    py = Py(room).start()
    try:
        cpp.wait_event("READY", timeout=10)
        pno = py.wait_ready()
        cno = cpp.state()["clientNo"]

        head_w = ((3.0, 1.7, 2.0), qmul(yaw_quat(20.0), qaxis((1, 0, 0), 8.0)))
        right_w = ((3.4, 1.2, 2.3), yaw_quat(35.0))
        left_w = ((2.6, 1.25, 2.2), yaw_quat(5.0))
        virt_w = [((5.0, 0.8, 1.0), yaw_quat(120.0)), ((-1.0, 0.4, 7.0), qaxis((0, 0, 1), 30.0))]
        delta = (0.0, 0.0, 0.0, 0.0)
        floor1 = ((10.0, 0.5, -4.0), yaw_quat(90.0))
        floor2 = ((-6.0, 1.0, 3.0), qmul(yaw_quat(-35.0), qaxis((1, 0, 0), 4.0)))
        phys_pos, phys_yaw = (0.4, 1.6, -0.2), 70.0

        check(floor_cmd(cpp, "floorreg", FLOOR_ID_A, floor1)[1] == "ok", "C++ registered the moving floor %s" % FLOOR_ID_TEXT)
        cpp.cmd("worldpose on")
        cpp.cmd("setphys %.4f %.4f %.4f %.4f" % (phys_pos + (phys_yaw,)))
        cpp.setpose(F_ALL, head_w, right_w, left_w, delta, virt_w)

        def pose_now():
            c = py.m.get_client_transform_data(cno)
            return py_pose_of(c) if c and c.head and c.virtuals and len(c.virtuals) == 2 else None

        # ---- off the floor: plain world poses, no floor flag, no variable ----
        p = wait_until(lambda: (lambda q: q if q and pose_close(q["head"], head_w) else None)(pose_now()), 8, what="world pose at python")
        check(p["flags"] == F_ALL, "off floor: pose flags %d have no MovingFloorLocal" % p["flags"])
        check(py.m.get_client_variable(cno, "@system:movingFloor") in (None, ""), "off floor: no @system:movingFloor value")
        check(cpp.cmd("floorstate")[1:3] == ["local=0", "on=0"], "off floor: IsLocalAvatarOnMovingFloor() == false")

        # ---- boarding an unregistered floor fails ----
        check(cpp.cmd("board 0x99")[1] == "fail", "boarding an unregistered floor id fails")
        check(cpp.cmd("floorstate")[2] == "on=0", "failed boarding leaves the local avatar off the floor")

        # ---- board ----
        m = cpp.mark()
        check(cpp.cmd("board 0x%X" % FLOOR_ID_A)[1] == "ok", "BoardLocalAvatarOnMovingFloor(registered) == true")
        fs = parse_kv(cpp.cmd("floorstate")[1:])
        check(fs["local"] == str(FLOOR_ID_A) and fs["on"] == "1", "LocalMovingFloorId / IsLocalAvatarOnMovingFloor reflect the boarding")
        wait_until(lambda: py.m.get_client_variable(cno, "@system:movingFloor") == FLOOR_ID_TEXT, 8, what="python sees @system:movingFloor")
        check(True, "Python sees client variable @system:movingFloor == %s" % FLOOR_ID_TEXT)
        check(any(c[1] == cno and c[2] == "@system:movingFloor" and c[4] == FLOOR_ID_TEXT for c in py.snap(py.cvars)),
              "Python on_client_variable_changed fired for @system:movingFloor")
        e = cpp.wait_event("SYSVAR", m, lambda a: unhx(a[1]) == "movingFloor", 8)
        check(e[2][0] == str(cno) and unopt(e[2][3]) == FLOOR_ID_TEXT, "C++ OnSystemClientVariableChanged(movingFloor) fired")
        names = [x[1] for x in cpp.events[m:] if x[1] in ("SYSVAR", "CVAR")]
        check(names[:2] == ["SYSVAR", "CVAR"], "system event precedes the public OnClientVariableChanged: %s" % names[:2])

        # ---- floor-local values and flag at the official client ----
        want = {"head": to_floor_local(floor1, head_w), "right": to_floor_local(floor1, right_w), "left": to_floor_local(floor1, left_w),
                "virt": [to_floor_local(floor1, v) for v in virt_w]}
        p = wait_until(lambda: (lambda q: q if q and q["flags"] & FLOOR_BIT and pose_close(q["head"], want["head"]) else None)(pose_now()), 8,
                       what="floor-local pose at python")
        check(p["flags"] == F_ALL | FLOOR_BIT, "on floor: pose flags %d carry MovingFloorLocal (64)" % p["flags"])
        check(pose_close(p["head"], want["head"]), "on floor: head is floor-local (err %.4f)" % vmax(p["head"][0], want["head"][0]))
        check(pose_close(p["right"], want["right"]), "on floor: right hand is floor-local")
        check(pose_close(p["left"], want["left"]), "on floor: left hand is floor-local")
        check(all(pose_close(p["virt"][i], want["virt"][i]) for i in range(2)), "on floor: virtuals are floor-local")
        check(not vclose(p["head"][0], head_w[0], 1.0), "the floor-local head differs from the world head (it really is localised)")
        check(vclose(p["phys"][0], phys_pos, 0.03) and qangle(p["phys"][1], yaw_quat(phys_yaw)) < 1.5,
              "on floor: the physical slot carries the real physical pose (%s yaw %.0f)" % (phys_pos, phys_yaw))

        # ---- the floor moves (resolved at use time): the same world pose gives new floor-local values ----
        floor_cmd(cpp, "floormove", FLOOR_ID_A, floor2)
        want2 = to_floor_local(floor2, head_w)
        wait_until(lambda: (lambda q: q if q and pose_close(q["head"], want2) else None)(pose_now()), 8, what="python follows the moved floor")
        check(True, "floor moved: floor-local head follows the current floor pose (err %.4f)" % vmax(pose_now()["head"][0], want2[0]))

        # ---- leave ----
        m2 = cpp.mark()
        cpp.cmd("leave")
        fs = parse_kv(cpp.cmd("floorstate")[1:])
        check(fs["on"] == "0" and fs["local"] == "0", "LeaveLocalAvatarFromMovingFloor: off the floor")
        wait_until(lambda: py.m.get_client_variable(cno, "@system:movingFloor") in (None, ""), 8, what="python sees the variable cleared")
        val = py.m.get_client_variable(cno, "@system:movingFloor")
        check(True, "leaving: the variable is %s at the official client (server keeps an empty value: %r)" % ("cleared", val))
        check(any(c[1] == cno and c[2] == "@system:movingFloor" and c[4] in (None, "") for c in py.snap(py.cvars)),
              "Python on_client_variable_changed fired for the release")
        p = wait_until(lambda: (lambda q: q if q and not q["flags"] & FLOOR_BIT and pose_close(q["head"], head_w) else None)(pose_now()), 8,
                       what="world pose again")
        check(p["flags"] == F_ALL, "after leaving: world space pose, flags %d" % p["flags"])
        # The leaving client applies its own cleared @system:movingFloor a few ticks after the official client
        # observes it, so poll instead of checking once.
        try_wait(lambda: cpp.cmd("floorof %d" % cno)[1] == "0", 8, "C++ floor id table update")
        check(cpp.cmd("floorof %d" % cno)[1] == "0", "after leaving: C++ floor id table entry removed")

        errs = [l for l in cpp.err if "[core 3]" in l or "[core 2]" in l]
        check(any("BoardLocalAvatarOnMovingFloor failed" in l for l in errs), "the failed boarding was logged as a warning")
    finally:
        py.stop()
        cpp.quit()


def s15(ctx):
    """15 (phase 2). Two C++ clients: the sender stands on a floor, the receiver resolves the same floor id to ITS floor
    pose; the smoothed head must be  receiver floor pose x floor-local pose  (floor follows, hold while unresolved)."""
    room = room_name("s15")
    snd = Cpp(ctx.binary, room, rate=20.0)
    rcv = Cpp(ctx.binary, room, rate=20.0)
    try:
        snd.wait_event("READY", timeout=10)
        rcv.wait_event("READY", timeout=10)
        sno = snd.state()["clientNo"]
        rno = rcv.state()["clientNo"]
        wait_until(lambda: sno in rcv.state()["alive"] and rno in snd.state()["alive"], 8, what="clients see each other")

        head_w = ((3.0, 1.7, 2.0), qmul(yaw_quat(20.0), qaxis((1, 0, 0), 8.0)))
        right_w = ((3.4, 1.2, 2.3), yaw_quat(35.0))
        left_w = ((2.6, 1.25, 2.2), yaw_quat(5.0))
        virt_w = [((5.0, 0.8, 1.0), yaw_quat(120.0))]
        floor_s = ((10.0, 0.5, -4.0), yaw_quat(90.0))      # the sender's copy of the floor
        floor_r = ((12.0, 0.5, 1.0), yaw_quat(150.0))      # the receiver's copy: somewhere else
        phys_pos = (0.4, 1.6, -0.2)

        rcv.cmd("smooth on")
        snd.cmd("worldpose on")
        snd.cmd("setphys %.4f %.4f %.4f %.4f" % (phys_pos + (70.0,)))
        snd.setpose(F_ALL, head_w, right_w, left_w, (0.0, 0.0, 0.0, 0.0), virt_w)
        floor_cmd(snd, "floorreg", FLOOR_ID_A, floor_s)

        def sm():
            return parse_smoothed(rcv, sno)

        # World space first (not on a floor yet): the smoothed pose is the world pose.
        s = wait_until(lambda: (lambda x: x if x and x["applied"] and pose_close(x["head"], head_w, 0.03) else None)(sm()), 12, what="world pose smoothed")
        check(not s["floorlocal"] and s["presence"] is None, "off floor: world poses are used as received, no bound presence")

        # The sender boards; the receiver does NOT know the floor yet -> hold: floor-local values must never show as world.
        snd.cmd("board 0x%X" % FLOOR_ID_A)
        wait_until(lambda: (lambda x: x and x["floorlocal"])(sm()), 8, what="receiver sees the MovingFloorLocal flag")
        wait_until(lambda: rcv.cmd("floorof %d" % sno)[1] == str(FLOOR_ID_A), 8, what="receiver learns the floor id")
        time.sleep(0.8)
        s = sm()
        local_head = to_floor_local(floor_s, head_w)
        check(s["floorlocal"] and s["held"] and not s["applied"], "floor not registered at the receiver: pose is held (applied=%s held=%s)" % (s["applied"], s["held"]))
        check(not vclose(s["head"][0], local_head[0], 1.0), "the held head is NOT the floor-local value interpreted as world")
        unreg = [l for l in rcv.err if "is not registered" in l]
        check(len(unreg) == 1, "the missing floor is warned about once (%d warnings)" % len(unreg))

        # The receiver registers its copy of the floor: head = floor_r x local(floor_s, head_w)
        check(floor_cmd(rcv, "floorreg", FLOOR_ID_A, floor_r)[1] == "ok", "receiver registered the floor")

        def expected_head(fr, fs_):
            return to_floor_world(fr, to_floor_local(fs_, head_w))

        want = expected_head(floor_r, floor_s)
        s = wait_until(lambda: (lambda x: x if x and x["applied"] and not x["held"] and pose_close(x["head"], want, 0.03) else None)(sm()), 12,
                       what="head = floor x local")
        check(True, "smoothed head world pose == receiver floor pose x floor-local pose (err %.4f, rot %.2f deg)" % (vmax(s["head"][0], want[0]), qangle(s["head"][1], want[1])))
        want_r = to_floor_world(floor_r, to_floor_local(floor_s, right_w))
        check(pose_close(s["right"], want_r, 0.04), "smoothed right hand == floor x local as well")
        check(s["presence"] is not None and vclose(s["presence"][0], phys_pos, 0.03), "bound human presence sits at the physical pose, not on the floor")
        check(s["floorlocal"] and vclose(s["headlocal"][0], local_head[0], 0.03), "floor-local value exposed (err %.4f)" % vmax(s["headlocal"][0], local_head[0]))

        # Same floor pose on both sides -> world head equals the sender's world head.
        floor_cmd(rcv, "floormove", FLOOR_ID_A, floor_s)
        s = wait_until(lambda: (lambda x: x if x and pose_close(x["head"], head_w, 0.03) else None)(sm()), 8, what="same floor pose gives the world pose")
        check(True, "receiver floor == sender floor: head equals the sender's world head")

        # The receiver's floor moves: the head follows without any new network data.
        floor_r2 = ((-3.0, 2.0, 8.0), qmul(yaw_quat(-60.0), qaxis((0, 0, 1), 6.0)))
        floor_cmd(rcv, "floormove", FLOOR_ID_A, floor_r2)
        want2 = expected_head(floor_r2, floor_s)
        wait_until(lambda: (lambda x: x and pose_close(x["head"], want2, 0.03))(sm()), 8, what="head follows the receiver floor")
        check(True, "receiver floor moved: head follows (ReapplyLatestMovingFloor path every frame)")

        # The sender's floor moves (the world pose stays): new floor-local values, same world result at a common floor.
        floor_s2 = ((9.0, 0.5, -1.0), yaw_quat(40.0))
        floor_cmd(snd, "floormove", FLOOR_ID_A, floor_s2)
        want3 = expected_head(floor_r2, floor_s2)
        wait_until(lambda: (lambda x: x and pose_close(x["head"], want3, 0.04))(sm()), 12, what="head follows the sender floor")
        check(True, "sender floor moved: receiver head == receiver floor x new floor-local pose")

        # Floor object gone at the receiver: hold; the last head stays while the sender keeps moving its floor.
        rcv.cmd("floorkill 0x%X" % FLOOR_ID_A)
        time.sleep(0.4)
        held_head = sm()["head"]
        floor_cmd(snd, "floormove", FLOOR_ID_A, floor_s)
        time.sleep(1.0)
        s = sm()
        check(s["held"] and not s["applied"], "floor object gone: pose held")
        check(vclose(s["head"][0], held_head[0], 1e-4), "held head did not move (%.5f)" % vmax(s["head"][0], held_head[0]))
        # Re-register: resolves again.
        floor_cmd(rcv, "floorreg", FLOOR_ID_A, floor_r)
        want4 = expected_head(floor_r, floor_s)
        wait_until(lambda: (lambda x: x and x["applied"] and pose_close(x["head"], want4, 0.04))(sm()), 12, what="resolved again")
        check(True, "floor registered again: head resolves to receiver floor x local pose")

        # Leaving the floor: back to world poses.
        snd.cmd("leave")
        s = wait_until(lambda: (lambda x: x if x and not x["floorlocal"] and x["applied"] and pose_close(x["head"], head_w, 0.03) else None)(sm()), 12,
                       what="world pose after leaving")
        check(s["presence"] is None, "after leaving the floor: no bound presence, world head %.4f" % vmax(s["head"][0], head_w[0]))
    finally:
        snd.quit()
        rcv.quit()


def s16(ctx):
    """16 (phase 2). Offline mode: no server contact, Ready with clientNo 1, RPC loop back, local network variables,
    inert object ownership, moving floors work locally."""
    room = room_name("s16")
    py = Py(room).start()
    cpp = None
    try:
        py.wait_ready()
        cpp = Cpp(ctx.binary, room, extra=["--offline", "1"])
        e = cpp.wait_event("READY", timeout=10)
        names = [x[1] for x in cpp.events]
        check(names[:4] == ["STARTED", "CONN", "LOCALNO", "READY"], "events: connection, client number, then OnReady (%s)" % names[:4])
        check(cpp.find_events("LOCALNO")[0][2] == ["1"], "OnLocalClientNoAssigned(1)")
        st = cpp.state()
        check(st["ready"] and st["connected"] and st["nvsync"] and st["clientNo"] == 1 and st["offline"] == "1" and st["readycount"] == 1,
              "state: ready, connected, nv synced, clientNo 1, one OnReady")
        check(st["alive"] == [1], "GetAliveClients() == [1]")
        time.sleep(1.5)
        # (the offline client calls itself client 1, which may equal the python client number: look the device id up instead)
        check(py.m.get_client_no(cpp.device) is None, "the server never saw the offline client (no device mapping for it)")
        s = cpp.stats()
        check(s["msgs"] == 0 and s["ctrlsent"] == 0, "no network traffic (received %d, control sent %d)" % (s["msgs"], s["ctrlsent"]))

        # ---- RPC: loop back to self only ----
        m = cpp.mark()
        cpp.rpc("hello", ["a", "b c", ""])
        cpp.rpc("only_me", [], targets=[1])
        cpp.rpc("only_other", [], targets=[2])
        cpp.rpc("both", ["x"], targets=[2, 1])
        cpp.rpc("@system:internal", [])
        time.sleep(0.8)
        got = cpp.rpc_events(m)
        check(got == [(1, "hello", ["a", "b c", ""]), (1, "only_me", []), (1, "both", ["x"])], "RPCs loop back to self (broadcast / target list with self); others dropped: %s" % got)
        check(not py.snap(py.rpcs), "no RPC reached the server / python client")

        # ---- network variables: local write + synchronous event, only on change ----
        m = cpp.mark()
        check(cpp.setglobal("score", "1"), "SetGlobalVariable ok")
        check(cpp.setglobal("score", "1"), "same value: ok")
        check(cpp.setglobal("score", "2"), "new value: ok")
        check(cpp.setclient("mine", "m"), "SetClientVariable(own) ok")
        check(cpp.setclient("theirs", "t", 5), "SetClientVariable(other client) ok (no server to refuse)")
        gv = [(unhx(a[0]), unopt(a[1]), unopt(a[2])) for _, _, a in cpp.find_events("GVAR", m)]
        cv = [(int(a[0]), unhx(a[1]), unopt(a[2]), unopt(a[3])) for _, _, a in cpp.find_events("CVAR", m)]
        check(gv == [("score", None, "1"), ("score", "1", "2")], "OnGlobalVariableChanged only for changes: %s" % gv)
        check(cv == [(1, "mine", None, "m"), (5, "theirs", None, "t")], "OnClientVariableChanged: %s" % cv)
        check(cpp.cmd("getglobal %s" % hx("score"))[1:] == ["1", hx("2")], "GetGlobalVariable returns the local value")
        check(cpp.cmd("getclient %s 5" % hx("theirs"))[1:] == ["1", hx("t")], "GetClientVariable(other client)")
        n = int(cpp.cmd("bigset %s 120" % hx("lim"))[1])
        check(n == 100 - 1, "global variable limit of 100 still applies (%d accepted next to 'score')" % n)
        m = cpp.mark()
        check(cpp.cmd("clearclient")[1] == "ok", "ClearMyClientVariables ok")
        gone = [(int(a[0]), unhx(a[1]), unopt(a[2]), unopt(a[3])) for _, _, a in cpp.find_events("CVAR", m)]
        check(gone == [(1, "mine", "m", None)], "clear fires removal events: %s" % gone)
        check(cpp.cmd("getclient %s 1" % hx("mine"))[1] == "0", "own variables are gone after the clear")

        # ---- moving floors work without a server ----
        floor = ((1.0, 2.0, 3.0), yaw_quat(30.0))
        check(floor_cmd(cpp, "floorreg", 0x55, floor)[1] == "ok", "register a moving floor offline")
        m = cpp.mark()
        check(cpp.cmd("board 0x55")[1] == "ok", "board offline")
        cpp.wait_event("SYSVAR", m, timeout=3)
        fs = parse_kv(cpp.cmd("floorstate")[1:])
        check(fs["on"] == "1" and unhx(fs["var"]) == "0x00000055", "@system:movingFloor is set locally (%s)" % unhx(fs["var"]))
        check(cpp.cmd("floorof 1")[1] == "85", "the local client's floor id table entry is 0x55")
        cpp.cmd("leave")
        check(cpp.cmd("floorof 1")[1] == "0", "leaving clears it")

        # ---- objects: ownership requests are inert ----
        m = cpp.mark()
        cpp.cmd("objreg 42")
        cpp.cmd("objreq 42")
        time.sleep(0.8)
        cpp.cmd("objrel 42")
        time.sleep(0.4)
        check(" owner=0 mine=0" in " ".join(cpp.cmd("getobj 42")), "object ownership stays unowned")
        check(not cpp.find_events("OWNER", m) and not cpp.find_events("REJECT", m), "no ownership events")

        # ---- poses: accepted and discarded ----
        s0 = cpp.stats()
        time.sleep(1.5)
        s1 = cpp.stats()
        check(s1["posessent"] > s0["posessent"] and s1["ctrlsent"] == 0, "local poses go through the send policy (%d -> %d) and nothing reaches the wire"
              % (s0["posessent"], s1["posessent"]))
        check(py.m.get_client_no(cpp.device) is None, "python client still does not know the offline client")

        # ---- room change reconnects locally ----
        m = cpp.mark()
        cpp.cmd("room %s" % hx(room + "_b"))
        cpp.wait_event("READY", m, timeout=5)
        ev = [x[1] for x in cpp.events[m:]]
        check(ev[:4] == ["CONN", "CONN", "LOCALNO", "READY"], "room change: disconnect, connect, clientNo, Ready again: %s" % ev[:4])
        check(cpp.state()["readycount"] == 2 and cpp.state()["clientNo"] == 1, "clientNo 1 and Ready again after SetRoomId")
        check(py.m.get_client_no(cpp.device) is None, "never visible on the server")
        errs = [l for l in cpp.err if "[core 3]" in l]
        check(not errs, "no errors logged by the core (%d)" % len(errs))
    finally:
        py.stop()
        if cpp:
            cpp.quit()


SCENARIOS = [
    (1, "connect, mapping, Ready", s1),
    (2, "pose round trip", s2),
    (3, "send policy", s3),
    (4, "RPC", s4),
    (5, "network variables", s5),
    (6, "stealth", s6),
    (7, "objects / ownership", s7),
    (8, "disconnect detection", s8),
    (9, "server restart recovery", s9),
    (10, "room change", s10),
    (11, "50 client load", s11),
    (12, "version compatibility (extra)", s12),
    (13, "server silence (extra)", s13),
    (14, "moving floor: boarding, floor-local poses, @system:movingFloor (phase 2)", s14),
    (15, "moving floor: receiver re-projection, hold, reapply (phase 2)", s15),
    (16, "offline mode (phase 2)", s16),
]


class Ctx:
    pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--venv", default=os.path.expanduser("~/styly-netsync-ue-test/venv"))
    ap.add_argument("--only", default="")
    args = ap.parse_args()
    only = {int(x) for x in args.only.split(",") if x} if args.only else None

    ctx = Ctx()
    ctx.binary = os.path.abspath(args.binary)
    ctx.venv = args.venv
    ctx.server = Server(args.venv)
    ctx.server.start()
    start = time.time()
    try:
        for number, title, fn in SCENARIOS:
            if only is not None and number not in only:
                continue
            CURRENT[0] = "S%d" % number
            print("== Scenario %d: %s" % (number, title), flush=True)
            t0 = time.time()
            try:
                fn(ctx)
            except Exception as exc:  # noqa: BLE001
                check(False, "scenario aborted: %s: %s" % (type(exc).__name__, exc))
                traceback.print_exc()
            print("   (%.1f s)" % (time.time() - t0), flush=True)
    finally:
        ctx.server.stop()
        cleanup_all()

    errors = ctx.server.error_lines()
    bad = [l for l in errors if "Traceback" in l or "CRITICAL" in l]
    print("== Server log: %d ERROR/CRITICAL/Traceback lines (%d fatal)" % (len(errors), len(bad)))
    for l in errors[:15]:
        print("   " + l)
    check_total = len(RESULTS)
    failed = [r for r in RESULTS if not r[1]]
    print("\n==== SUMMARY: %d checks, %d passed, %d failed, %.0f s ====" % (check_total, check_total - len(failed), len(failed), time.time() - start))
    for s, t in NOTES:
        print("   [%s] %s" % (s, t))
    for s, ok, t in failed:
        print("   FAIL [%s] %s" % (s, t))
    if bad:
        print("   FAIL server log contains fatal lines")
    if failed or bad:
        sys.exit(1)
    print("ALL E2E SCENARIOS PASSED")


if __name__ == "__main__":
    main()

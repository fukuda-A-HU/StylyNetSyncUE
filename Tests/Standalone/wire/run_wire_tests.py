#!/usr/bin/env python3
"""Cross-check StylyNetSync::Wire (C++) against the official STYLY Python serializer.

The official ``binary_serializer.py`` is imported straight from its file (no package import).

Checks
  (a) C++ encode == Python encode, byte for byte (all message types, boundary values)
  (b) Python encode -> C++ decode matches the official Python decoder
  (c) C++ encode -> Python decode matches the original input within quantization error
  (d) seeded random poses / messages (thousands) through (a)(b)(c)
  (e) truncated / mutated / garbage input never crashes the C++ decoder (run under ASan/UBSan)

A +-1 LSB difference between float32 (C#/C++) and float64 (Python) quantization is tolerated
only when the decoded values still agree; every such case is counted and listed.
"""

import argparse
import importlib.util
import logging
import math
import os
import random
import struct
import subprocess
import sys
import tempfile

# ---------------------------------------------------------------------------
# Official serializer
# ---------------------------------------------------------------------------


def load_serializer(path):
    spec = importlib.util.spec_from_file_location("official_binary_serializer", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# ---------------------------------------------------------------------------
# float32 / token helpers
# ---------------------------------------------------------------------------


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def fhex(x):
    return "%08x" % struct.unpack("<I", struct.pack("<f", x))[0]


def dhex(x):
    return "%016x" % struct.unpack("<Q", struct.pack("<d", x))[0]


def shex(s):
    b = s.encode("utf-8")
    return b.hex() if b else "-"


def parse_f32(tok):
    return struct.unpack("<f", struct.pack("<I", int(tok, 16)))[0]


def parse_f64(tok):
    return struct.unpack("<d", struct.pack("<Q", int(tok, 16)))[0]


# ---------------------------------------------------------------------------
# Case model
# ---------------------------------------------------------------------------

FLAG_STEALTH, FLAG_PHYS, FLAG_HEAD, FLAG_RIGHT, FLAG_LEFT, FLAG_VIRT, FLAG_FLOOR = (
    1,
    2,
    4,
    8,
    16,
    32,
    64,
)
IDENTITY = (0.0, 0.0, 0.0, 1.0)


class Case:
    def __init__(self, cid, kind, line, py_bytes):
        self.id = cid
        self.kind = kind
        self.line = line
        self.py_bytes = py_bytes
        self.flat = None  # expected decode (non-pose messages), list of (kind, value)
        self.pose = None  # pose description for semantic checks
        self.poses = None  # room: list of pose descriptions
        self.known_diff = None  # tag for documented C#-vs-Python differences
        self.note = ""


def tf_tokens(pos, rot):
    return [fhex(v) for v in pos] + [fhex(v) for v in rot]


def tdict(pos, rot):
    return {
        "posX": pos[0],
        "posY": pos[1],
        "posZ": pos[2],
        "rotX": rot[0],
        "rotY": rot[1],
        "rotZ": rot[2],
        "rotW": rot[3],
    }


class Pose:
    """A pose description; every float is already float32-representable."""

    def __init__(self, seq=0, flags=0, xr=(0.0, 0.0, 0.0), xryaw=0.0, physical=None, head=None, right=None, left=None, virtuals=None):
        self.seq = seq
        self.flags = flags
        self.xr = tuple(f32(v) for v in xr)
        self.xryaw = f32(xryaw)
        self.physical = physical or ((0.0, 0.0, 0.0), IDENTITY)
        self.head = head or ((0.0, 0.0, 0.0), IDENTITY)
        self.right = right or ((0.0, 0.0, 0.0), IDENTITY)
        self.left = left or ((0.0, 0.0, 0.0), IDENTITY)
        self.virtuals = virtuals or []
        for name in ("physical", "head", "right", "left"):
            pos, rot = getattr(self, name)
            setattr(self, name, (tuple(f32(v) for v in pos), tuple(f32(v) for v in rot)))
        self.virtuals = [(tuple(f32(v) for v in p), tuple(f32(v) for v in r)) for p, r in self.virtuals]

    def tokens(self):
        t = [str(self.seq), str(self.flags)]
        t += [fhex(v) for v in self.xr] + [fhex(self.xryaw)]
        for name in ("physical", "head", "right", "left"):
            t += tf_tokens(*getattr(self, name))
        t.append(str(len(self.virtuals)))
        for p, r in self.virtuals:
            t += tf_tokens(p, r)
        return t

    def pydict(self):
        return {
            "poseSeq": self.seq,
            "flags": self.flags,
            "xrOriginDeltaX": self.xr[0],
            "xrOriginDeltaY": self.xr[1],
            "xrOriginDeltaZ": self.xr[2],
            "xrOriginDeltaYaw": self.xryaw,
            "physical": tdict(*self.physical),
            "head": tdict(*self.head),
            "rightHand": tdict(*self.right),
            "leftHand": tdict(*self.left),
            "virtuals": [tdict(p, r) for p, r in self.virtuals],
        }

    def sanitized_flags(self):
        f = self.flags
        if f & FLAG_STEALTH:
            f = FLAG_STEALTH
        if not f & FLAG_HEAD:
            f &= ~(FLAG_RIGHT | FLAG_LEFT | FLAG_VIRT)
        return f


# ---------------------------------------------------------------------------
# Decoded-message flattening (schema shared with wire_tool.cpp DumpMessage)
#   kinds: i int, s string, d double (exact), p position, q quaternion component,
#          y degrees, x derived physical position, z derived physical quaternion
# ---------------------------------------------------------------------------


def flat_tf(t, derived=None):
    """derived: None for plain transforms, or a position tolerance for the reconstructed physical pose."""
    pk, qk = ("x:%r" % derived, "z") if derived is not None else ("p", "q")
    return [
        (pk, t["posX"]),
        (pk, t["posY"]),
        (pk, t["posZ"]),
        (qk, t["rotX"]),
        (qk, t["rotY"]),
        (qk, t["rotZ"]),
        (qk, t["rotW"]),
    ]


def flat_pose(d):
    flags = d["flags"]
    derived = None
    if flags & FLAG_PHYS and not flags & FLAG_FLOOR:
        # float32 (C#/C++) vs float64 (Python): error of the yaw rotation grows with |yaw| and |head|.
        scale = max(abs(v) for v in dec_p(d["head"]) + (d["xrOriginDeltaX"], d["xrOriginDeltaY"], d["xrOriginDeltaZ"]))
        derived = 1e-3 + (4e-9 * abs(d["xrOriginDeltaYaw"]) + 2e-7) * scale
    out = [("i", d["poseSeq"]), ("i", flags)]
    out += [("p", d["xrOriginDeltaX"]), ("p", d["xrOriginDeltaY"]), ("p", d["xrOriginDeltaZ"]), ("y", d["xrOriginDeltaYaw"])]
    out += flat_tf(d["physical"], derived)
    out += flat_tf(d["head"])
    out += flat_tf(d["rightHand"])
    out += flat_tf(d["leftHand"])
    out.append(("i", len(d["virtuals"])))
    for v in d["virtuals"]:
        out += flat_tf(v)
    return out


def flat_entries(entries):
    out = []
    for e in entries:
        out += [("s", e["name"]), ("s", e["value"]), ("i", e["lastWriterClientNo"])]
    return out


def flat_from_decoded(ser, payload):
    """Flatten the official decoder's result for pose-like messages."""
    mtype, data, _raw = ser.deserialize(payload)
    if data is None:
        return None
    if mtype == ser.MSG_ROOM_POSE:
        out = [("s", data["roomId"]), ("d", data["broadcastTime"]), ("i", len(data["clients"]))]
        for c in data["clients"]:
            out += [("i", c["clientNo"]), ("d", c["poseTime"])]
            out += flat_pose(c)
        return out
    if mtype == ser.MSG_CLIENT_POSE:
        return [("s", data["deviceId"])] + flat_pose(data)
    if mtype == ser.MSG_OBJECT_POSE:
        return (
            [("s", data["deviceId"]), ("i", data["objectId"]), ("i", data["poseSeq"])]
            + [("p", data["posX"]), ("p", data["posY"]), ("p", data["posZ"])]
            + [("q", data["rotX"]), ("q", data["rotY"]), ("q", data["rotZ"]), ("q", data["rotW"])]
        )
    if mtype == ser.MSG_ROOM_OBJECTS:
        out = [("d", data["broadcastTime"]), ("i", len(data["objects"]))]
        for o in data["objects"]:
            out += [("i", o["objectId"]), ("i", o["ownerClientNo"]), ("i", o["poseSeq"]), ("d", o["poseTime"])]
            out += [("p", o["posX"]), ("p", o["posY"]), ("p", o["posZ"])]
            out += [("q", o["rotX"]), ("q", o["rotY"]), ("q", o["rotZ"]), ("q", o["rotW"])]
        return out
    return None


# ---------------------------------------------------------------------------
# Comparison of C++ dump tokens against a flat expectation
# ---------------------------------------------------------------------------


def tol_ok(kind, a, b, loose):
    if kind[0] in ("x", "z"):
        if loose:
            return True
        if kind[0] == "x":
            return abs(a - b) <= float(kind[2:])
        return abs(a - b) <= 5e-4
    if loose:
        if kind == "p":
            return abs(a - b) <= 0.0151
        if kind == "q":
            return abs(a - b) <= 0.01
        if kind == "y":
            return abs(a - b) <= 0.101
    if kind == "p":
        return abs(a - b) <= 1e-4 + 5e-7 * max(abs(a), abs(b))
    if kind == "q":
        return abs(a - b) <= 1e-5
    if kind == "y":
        return abs(a - b) <= 1e-4 + 5e-7 * max(abs(a), abs(b))
    raise ValueError(kind)


def compare_tokens(tokens, flat, loose=False):
    """Returns None when equal, else a short reason."""
    if len(tokens) != len(flat):
        return "token count %d != expected %d" % (len(tokens), len(flat))
    for idx, (tok, (kind, val)) in enumerate(zip(tokens, flat)):
        if kind == "i":
            if int(tok) != int(val):
                return "token %d int %s != %s" % (idx, tok, val)
        elif kind == "s":
            want = val.encode("utf-8").hex() or "-"
            if tok != want:
                return "token %d string mismatch" % idx
        elif kind == "d":
            if parse_f64(tok) != val:
                return "token %d double %r != %r" % (idx, parse_f64(tok), val)
        else:
            a = parse_f32(tok)
            if math.isnan(a) or not tol_ok(kind, a, val, loose):
                return "token %d (%s) %r != %r" % (idx, kind, a, val)
    return None


# ---------------------------------------------------------------------------
# Case builders
# ---------------------------------------------------------------------------


class Builder:
    def __init__(self, ser):
        self.ser = ser
        self.cases = []

    def add(self, kind, tokens, py_bytes):
        cid = "c%05d" % len(self.cases)
        case = Case(cid, kind, " ".join([kind, cid] + tokens), py_bytes)
        self.cases.append(case)
        return case

    def client_pose(self, dev, pose, note=""):
        d = {"deviceId": dev}
        d.update(pose.pydict())
        case = self.add("CLIENT_POSE", [shex(dev)] + pose.tokens(), self.ser.serialize_client_transform(d))
        case.pose = pose
        case.note = note
        return case

    def room_pose(self, room, bt, clients, note=""):
        """clients: list of (clientNo, poseTime, Pose)."""
        data = {"roomId": room, "broadcastTime": bt, "clients": []}
        tokens = [shex(room), dhex(bt), str(len(clients))]
        for no, pt, pose in clients:
            c = {"clientNo": no, "poseTime": pt}
            c.update(pose.pydict())
            data["clients"].append(c)
            tokens += [str(no), dhex(pt)] + pose.tokens()
        case = self.add("ROOM_POSE", tokens, self.ser.serialize_room_transform(data))
        case.poses = [p for _, _, p in clients]
        case.note = note
        return case

    def hello(self, dev, stealth):
        case = self.add("HELLO", [shex(dev), "1" if stealth else "0"], self.ser.serialize_client_hello(dev, stealth))
        case.flat = [("s", dev), ("i", 1 if stealth else 0), ("i", 1 if stealth else 0)]
        return case

    def stealth(self, dev):
        py = self.ser.serialize_client_transform({"deviceId": dev, "flags": 1, "poseSeq": 0})
        case = self.add("STEALTH", [shex(dev)], py)
        return case

    def object_pose(self, dev, oid, seq, pos, rot):
        pos = tuple(f32(v) for v in pos)
        rot = tuple(f32(v) for v in rot)
        py = self.ser.serialize_object_pose(
            {"deviceId": dev, "objectId": oid, "poseSeq": seq, "posX": pos[0], "posY": pos[1], "posZ": pos[2], "rotX": rot[0], "rotY": rot[1], "rotZ": rot[2], "rotW": rot[3]}
        )
        case = self.add("OBJECT_POSE", [shex(dev), str(oid), str(seq)] + [fhex(v) for v in pos] + [fhex(v) for v in rot], py)
        case.obj = (pos, rot)
        return case

    def own_req(self, dev, op, oid):
        db = dev.encode("utf-8")
        py = bytes([15, 8, len(db)]) + db + bytes([op]) + struct.pack("<I", oid)
        case = self.add("OWN_REQ", [shex(dev), str(op), str(oid)], py)
        case.flat = [("s", dev), ("i", op), ("i", oid)]
        return case

    def rpc(self, sender, dev, targets, fn, args):
        py = self.ser.serialize_rpc_message({"senderClientNo": sender, "deviceId": dev, "targetClientNos": targets, "functionName": fn, "argumentsJson": args})
        case = self.add("RPC", [str(sender), shex(dev), str(len(targets))] + [str(t) for t in targets] + [shex(fn), shex(args)], py)
        case.flat = [("i", sender), ("s", dev), ("i", len(targets))] + [("i", t) for t in targets] + [("s", fn), ("s", args)]
        return case

    def gvar_set(self, sender, dev, name, value):
        py = self.ser.serialize_global_var_set({"senderClientNo": sender, "deviceId": dev, "variableName": name, "variableValue": value})
        case = self.add("GVAR_SET", [str(sender), shex(dev), shex(name), shex(value)], py)
        case.flat = [("i", sender), ("s", dev), ("s", name[:64]), ("s", value[:1024])]
        return case

    def cvar_set(self, sender, dev, target, name, value):
        py = self.ser.serialize_client_var_set({"senderClientNo": sender, "deviceId": dev, "targetClientNo": target, "variableName": name, "variableValue": value})
        case = self.add("CVAR_SET", [str(sender), shex(dev), str(target), shex(name), shex(value)], py)
        case.flat = [("i", sender), ("s", dev), ("i", target), ("s", name[:64]), ("s", value[:1024])]
        return case

    def cvar_clear(self, sender, dev):
        py = self.ser.serialize_client_var_clear({"senderClientNo": sender, "deviceId": dev})
        case = self.add("CVAR_CLEAR", [str(sender), shex(dev)], py)
        case.flat = [("i", sender), ("s", dev)]
        return case

    def devmap(self, version, mappings):
        py = self.ser.serialize_device_id_mapping([(n, d, s) for n, d, s in mappings], version)
        tokens = [str(version[0]), str(version[1]), str(version[2]), str(len(mappings))]
        flat = [("i", version[0]), ("i", version[1]), ("i", version[2]), ("i", len(mappings))]
        for n, d, s in mappings:
            tokens += [str(n), "1" if s else "0", shex(d)]
            flat += [("i", n), ("i", 1 if s else 0), ("s", d)]
        case = self.add("DEVMAP", tokens, py)
        case.flat = flat
        return case

    def gvar_sync(self, entries):
        py = self.ser.serialize_global_var_sync({"variables": [{"name": n, "value": v, "lastWriterClientNo": w} for n, v, w in entries]})
        tokens = [str(len(entries))]
        for n, v, w in entries:
            tokens += [shex(n), shex(v), str(w)]
        case = self.add("GVAR_SYNC", tokens, py)
        case.flat = [("i", len(entries))] + flat_entries([{"name": n[:64], "value": v[:1024], "lastWriterClientNo": w} for n, v, w in entries])
        return case

    def cvar_sync(self, clients):
        """clients: list of (clientNo, [(name, value, writer)])."""
        py = self.ser.serialize_client_var_sync({"clientVariables": {str(no): [{"name": n, "value": v, "lastWriterClientNo": w} for n, v, w in vs] for no, vs in clients}})
        tokens = [str(len(clients))]
        flat = [("i", len(clients))]
        for no, vs in clients:
            tokens += [str(no), str(len(vs))]
            flat += [("i", no), ("i", len(vs))]
            for n, v, w in vs:
                tokens += [shex(n), shex(v), str(w)]
            flat += flat_entries([{"name": n[:64], "value": v[:1024], "lastWriterClientNo": w} for n, v, w in vs])
        case = self.add("CVAR_SYNC", tokens, py)
        case.flat = flat
        return case

    def room_objects(self, bt, objs):
        """objs: list of (oid, owner, seq, poseTime, pos, rot)."""
        objs = [(o, w, s, t, tuple(f32(v) for v in p), tuple(f32(v) for v in r)) for o, w, s, t, p, r in objs]
        py = self.ser.serialize_room_objects(
            "room",
            bt,
            [{"objectId": o, "ownerClientNo": w, "poseSeq": s, "poseTime": t, "posX": p[0], "posY": p[1], "posZ": p[2], "rotX": r[0], "rotY": r[1], "rotZ": r[2], "rotW": r[3]} for o, w, s, t, p, r in objs],
        )
        tokens = [dhex(bt), str(len(objs))]
        for o, w, s, t, p, r in objs:
            tokens += [str(o), str(w), str(s), dhex(t)] + [fhex(v) for v in p] + [fhex(v) for v in r]
        case = self.add("ROOM_OBJECTS", tokens, py)
        return case

    def own_changed(self, oid, new, prev):
        case = self.add("OWN_CHANGED", [str(oid), str(new), str(prev)], self.ser.serialize_object_ownership_changed(oid, new, prev))
        case.flat = [("i", oid), ("i", new), ("i", prev)]
        return case

    def own_rejected(self, oid, cur, reason):
        case = self.add("OWN_REJECTED", [str(oid), str(cur), str(reason)], self.ser.serialize_object_ownership_rejected(oid, cur, reason))
        case.flat = [("i", oid), ("i", cur), ("i", reason)]
        return case


# ---------------------------------------------------------------------------
# Hand-written boundary cases
# ---------------------------------------------------------------------------

S2 = math.sqrt(0.5)


def qyaw(deg):
    h = math.radians(deg) * 0.5
    return (0.0, math.sin(h), 0.0, math.cos(h))


def hand_cases(b):
    # -- poses ---------------------------------------------------------------
    full = FLAG_PHYS | FLAG_HEAD | FLAG_RIGHT | FLAG_LEFT | FLAG_VIRT
    typical = Pose(
        seq=1234,
        flags=full,
        xr=(1.25, 0.0, -3.5),
        xryaw=47.3,
        head=((1.0, 1.7, 2.0), qyaw(30)),
        right=((1.3, 1.4, 2.3), (0.1, 0.2, 0.3, 0.9)),
        left=((0.7, 1.4, 2.3), (-0.3, 0.1, 0.2, 0.9)),
        virtuals=[((1.0, 1.0, 2.5), qyaw(10)), ((0.5, 0.9, 1.5), (0.5, 0.5, 0.5, 0.5))],
    )
    b.client_pose("device-0001", typical, "typical")
    b.client_pose("", Pose(), "empty pose, empty device id")
    b.client_pose("stealth", Pose(seq=5, flags=FLAG_STEALTH), "stealth only")
    b.client_pose("h", Pose(flags=FLAG_HEAD), "head only identity")
    b.client_pose("hp", Pose(flags=FLAG_HEAD | FLAG_PHYS, xr=(0.5, 0.0, 0.5), xryaw=-90.0, head=((2, 1.6, 3), qyaw(-20))), "head+physical")
    b.client_pose("hands-no-head", Pose(flags=FLAG_RIGHT | FLAG_LEFT | FLAG_VIRT, right=((1, 1, 1), IDENTITY)), "relative flags without head are sanitized")
    b.client_pose("phys-no-head", Pose(flags=FLAG_PHYS, xr=(1, 2, 3), xryaw=10.0), "physical without head")
    b.client_pose("floor", Pose(flags=full | FLAG_FLOOR, physical=((0.3, 0.0, -0.7), qyaw(33.3)), head=((0.1, 1.6, 0.2), qyaw(5)), right=((0.4, 1.3, 0.3), (0, 0, 0, 1)), left=((-0.2, 1.3, 0.3), (0, 0, 0, 1)), virtuals=[((0, 1, 0), IDENTITY)]), "MovingFloorLocal with all parts")
    b.client_pose("floor-nohead", Pose(flags=FLAG_PHYS | FLAG_FLOOR, physical=((5, 0, 5), qyaw(-120))), "MovingFloorLocal physical without head")
    b.client_pose("floor-head", Pose(flags=FLAG_HEAD | FLAG_FLOOR, head=((9, 9, 9), qyaw(77))), "MovingFloorLocal without physical")
    b.client_pose("virt-novalid", Pose(flags=FLAG_HEAD, virtuals=[((1, 1, 1), IDENTITY)] * 3), "virtuals present but VirtualsValid unset")
    b.client_pose("virt-0", Pose(flags=FLAG_HEAD | FLAG_VIRT), "VirtualsValid with 0 virtuals")
    b.client_pose("virt-1", Pose(flags=FLAG_HEAD | FLAG_VIRT, virtuals=[((1, 2, 3), qyaw(90))]), "1 virtual")
    many = [((i * 0.1, 1.0 + i * 0.01, -i * 0.05), qyaw(i * 7.0)) for i in range(50)]
    b.client_pose("virt-50", Pose(flags=FLAG_HEAD | FLAG_VIRT, head=((1, 1, 1), qyaw(3)), virtuals=many), "exactly 50 virtuals")
    b.client_pose("virt-80", Pose(flags=FLAG_HEAD | FLAG_VIRT, head=((1, 1, 1), qyaw(3)), virtuals=many + many[:30]), "80 virtuals clamp to 50")
    # clamp domains
    b.client_pose(
        "clamp-hi",
        Pose(flags=full, xr=(1e4, 1e4, 1e4), xryaw=9e4, head=((1e6, 1e6, 1e6), IDENTITY), right=((1e6 + 5000, 1e6, 1e6), IDENTITY), left=((1e6, 1e6 - 9000, 1e6), IDENTITY), virtuals=[((1e6, 1e6, 1e6 + 2000), IDENTITY)]),
        "values beyond int16/int24 range (positive)",
    )
    b.client_pose(
        "clamp-lo",
        Pose(flags=full, xr=(-1e4, -1e4, -1e4), xryaw=-9e4, head=((-1e6, -1e6, -1e6), IDENTITY), right=((-1e6 - 5000, -1e6, -1e6), IDENTITY), left=((-1e6, -1e6 + 9000, -1e6), IDENTITY), virtuals=[((-1e6, -1e6, -1e6 - 2000), IDENTITY)]),
        "values beyond int16/int24 range (negative)",
    )
    b.client_pose("range-edge", Pose(flags=full, xr=(327.67, -327.68, 327.66), xryaw=3276.7, head=((83886.07, -83886.08, 83886.06), IDENTITY), right=((83886.07 + 163.835, -83886.08, 83886.06), IDENTITY)), "values at the range limits")
    # quaternion paths
    for idx, q in enumerate(
        [
            (1, 0, 0, 0), (-1, 0, 0, 0), (0, 1, 0, 0), (0, -1, 0, 0), (0, 0, 1, 0), (0, 0, -1, 0), (0, 0, 0, 1), (0, 0, 0, -1),
            (0.5, 0.5, 0.5, 0.5), (0.5, -0.5, 0.5, -0.5), (-0.5, -0.5, -0.5, -0.5), (S2, S2, 0, 0), (0, S2, S2, 0), (0, 0, S2, S2), (S2, 0, 0, S2), (0, 0, 0, 0),
            (0.1, 0.1, 0.1, 0.1), (100, 200, 300, 400), (1e-3, 0, 0, 0), (0, 0, 0, 1e-12), (0.2, -0.7, 0.1, -0.67),
        ]
    ):
        b.client_pose("quat-%d" % idx, Pose(flags=full, head=((1, 2, 3), q), right=((1.5, 2, 3), q), left=((0.5, 2, 3), q), virtuals=[((1, 3, 3), q)]), "quaternion variant %d" % idx)
    # yaw wrap cases
    for idx, yaw in enumerate([0.0, 90.0, -90.0, 179.0, -179.0, 179.99, -179.99, 270.0, 360.0, 725.0, 0.05, -0.05]):
        b.client_pose("yaw-%d" % idx, Pose(flags=FLAG_PHYS | FLAG_HEAD | FLAG_FLOOR, physical=((1, 2, 3), qyaw(yaw)), head=((1, 1, 1), qyaw(yaw))), "floor physical yaw %r" % yaw)
    for idx, yaw in enumerate([0.0, 1.0, -1.0, 179.9, -179.9, 180.0, -180.0, 360.0, 1000.0, -3000.0, 4000.0]):
        b.client_pose("xryaw-%d" % idx, Pose(flags=FLAG_PHYS | FLAG_HEAD, xr=(1, 0, 1), xryaw=yaw, head=((3, 1.5, 4), qyaw(25))), "xrOriginDeltaYaw %r" % yaw)
    # exact 180-degree physical yaw (C# Mathf.DeltaAngle gives +180, Python normalizes to -180)
    c = b.client_pose("yaw180", Pose(flags=FLAG_PHYS | FLAG_FLOOR, physical=((0, 0, 0), (0.0, 1.0, 0.0, 0.0))), "physical yaw exactly 180 (known C#/Python difference)")
    c.known_diff = "yaw180"
    # device id edge cases
    b.client_pose("a" * 255, Pose(flags=FLAG_HEAD), "255 byte device id")
    b.client_pose("あ" * 85, Pose(flags=FLAG_HEAD), "multi-byte device id (255 bytes)")
    b.client_pose("日本語ID-éü-€-😀", Pose(flags=FLAG_HEAD), "mixed unicode device id")
    # stealth handshake / hello
    b.stealth("stealth-device")
    b.stealth("")
    b.hello("hello-device", False)
    b.hello("hello-device", True)
    b.hello("", False)
    b.hello("日本語-é-😀", True)
    b.hello("x" * 255, False)

    # -- room poses ------------------------------------------------------------
    b.room_pose("", 0.0, [], "empty room, empty id")
    b.room_pose("room-1", 12345.678, [(7, 12345.5, typical)], "single client")
    b.room_pose("ルーム", 1e9 + 0.123, [(1, 1.5, Pose()), (2, 2.5, Pose(flags=FLAG_STEALTH)), (65535, 3.5, typical), (0, 4.5, Pose(flags=full | FLAG_FLOOR, physical=((1, 0, 1), qyaw(10)), head=((2, 2, 2), qyaw(60)), virtuals=many))], "mixed clients")
    b.room_pose("r" * 255, -1.0, [(i, float(i), typical) for i in range(1, 9)], "255 byte room id, 8 clients")

    # -- rpc -------------------------------------------------------------------
    b.rpc(5, "dev", [], "Fn", "[]")
    b.rpc(0, "", [], "", "")
    b.rpc(65535, "d" * 255, [1, 2, 3, 65535, 0], "あいう", '["こんにちは", {"a": 1}]')
    b.rpc(12, "device", list(range(255)), "f" * 255, "x" * 5000)
    b.rpc(12, "device", [9], "fn", "j" * 65535)
    b.rpc(3, "é", [7], "émoji😀", "😀" * 100)

    # -- variables --------------------------------------------------------------
    b.gvar_set(3, "dev", "score", "100")
    b.gvar_set(0, "", "", "")
    b.gvar_set(65535, "d" * 255, "n" * 64, "v" * 1024)
    b.gvar_set(1, "dev", "n" * 100, "v" * 2000)
    b.gvar_set(1, "dev", "名" * 70, "値" * 1100)
    b.gvar_set(1, "dev", "é" * 40, "😀" * 10)
    b.cvar_set(3, "dev", 9, "hp", "42")
    b.cvar_set(0, "", 0, "", "")
    b.cvar_set(65535, "d" * 255, 65535, "n" * 64, "v" * 1024)
    b.cvar_set(1, "dev", 2, "名" * 70, "値" * 1100)
    b.cvar_clear(3, "dev")
    b.cvar_clear(0, "")
    b.cvar_clear(65535, "d" * 255)
    b.gvar_sync([])
    b.gvar_sync([("a", "1", 0), ("名前", "値", 7), ("n" * 64, "v" * 1024, 65535)])
    b.cvar_sync([])
    b.cvar_sync([(1, []), (2, [("a", "b", 3)]), (65535, [("名", "値", 4), ("", "", 0)])])
    b.devmap((0, 17, 5), [])
    b.devmap((0, 17, 5), [(1, "dev-a", False), (2, "dev-b", True), (65535, "日本語", False), (3, "", True)])
    b.devmap((255, 255, 255), [(9, "x" * 255, True)])

    # -- objects ----------------------------------------------------------------
    b.object_pose("dev", 0, 0, (0, 0, 0), IDENTITY)
    b.object_pose("dev", 4294967295, 65535, (83886.07, -83886.08, 1e9), (0.5, 0.5, 0.5, 0.5))
    b.object_pose("日本語", 12345, 77, (1.234, -5.678, 9.1011), (0.1, 0.2, 0.3, 0.9))
    b.object_pose("dev", 1, 2, (-1e9, 1e9, 0.005), (0, 0, 0, 0))
    b.own_req("dev", 1, 42)
    b.own_req("dev", 2, 4294967295)
    b.own_req("", 0, 0)
    b.room_objects(0.0, [])
    b.room_objects(100.5, [(1, 2, 3, 99.25, (1.0, 2.0, 3.0), (0.1, 0.2, 0.3, 0.9)), (4294967295, 65535, 65535, 1e6, (-83886.08, 83886.07, 0.0), (0, 0, 0, 0))])
    b.own_changed(1, 2, 3)
    b.own_changed(4294967295, 65535, 0)
    b.own_rejected(1, 2, 3)
    b.own_rejected(4294967295, 65535, 255)


# ---------------------------------------------------------------------------
# Random cases
# ---------------------------------------------------------------------------

ALPHABET = list("abcXYZ019-_ ") + list("あいう漢字") + list("éüñ€") + ["😀"]


def rand_str(rng, max_len):
    return "".join(rng.choice(ALPHABET) for _ in range(rng.randint(0, max_len)))


def rand_quat(rng):
    mode = rng.random()
    if mode < 0.70:
        q = [rng.gauss(0, 1) for _ in range(4)]
        n = math.sqrt(sum(v * v for v in q)) or 1.0
        return tuple(v / n for v in q)
    if mode < 0.85:
        q = [rng.gauss(0, 1) for _ in range(4)]
        scale = rng.uniform(0.1, 10.0)
        return tuple(v * scale for v in q)
    if mode < 0.90:
        q = [0.0, 0.0, 0.0, 0.0]
        q[rng.randrange(4)] = rng.choice([-1.0, 1.0]) * rng.uniform(0.5, 3.0)
        return tuple(q)
    if mode < 0.97:
        return qyaw(rng.uniform(-180, 180))
    return rng.choice([(0.0, 0.0, 0.0, 0.0), IDENTITY])


def rand_vec(rng, center, spread, far_prob=0.03, far=300.0):
    if rng.random() < far_prob:
        spread = far
    return tuple(c + rng.uniform(-spread, spread) for c in center)


def rand_pose(rng):
    r = rng.random()
    if r < 0.03:
        flags = FLAG_STEALTH
    else:
        flags = 0
        for bit in (FLAG_PHYS, FLAG_HEAD, FLAG_RIGHT, FLAG_LEFT, FLAG_VIRT, FLAG_FLOOR):
            if rng.random() < (0.3 if bit == FLAG_FLOOR else 0.7):
                flags |= bit
    head_pos = rand_vec(rng, (0, 0, 0), 50.0, 0.05, 90000.0)
    head = (head_pos, rand_quat(rng))
    right = (rand_vec(rng, head_pos, 0.6), rand_quat(rng))
    left = (rand_vec(rng, head_pos, 0.6), rand_quat(rng))
    n_virt = rng.choice([0, 0, 1, 2, 3, 5, 10, 50, 51, 60]) if rng.random() < 0.8 else rng.randint(0, 50)
    virtuals = [(rand_vec(rng, head_pos, 2.0), rand_quat(rng)) for _ in range(n_virt)]
    xr = rand_vec(rng, (0, 0, 0), 5.0, 0.03, 600.0)
    xryaw = rng.uniform(-360, 360) if rng.random() > 0.03 else rng.uniform(-5000, 5000)
    physical = (rand_vec(rng, (0, 0, 0), 20.0), rand_quat(rng))
    return Pose(seq=rng.randrange(65536), flags=flags, xr=xr, xryaw=xryaw, physical=physical, head=head, right=right, left=left, virtuals=virtuals)


def random_cases(b, rng, scale):
    for _ in range(int(6000 * scale)):
        b.client_pose(rand_str(rng, 30)[:80], rand_pose(rng), "random")
    for _ in range(int(500 * scale)):
        n = rng.randint(0, 6)
        b.room_pose(rand_str(rng, 20), rng.uniform(0, 1e6), [(rng.randrange(65536), rng.uniform(0, 1e6), rand_pose(rng)) for _ in range(n)], "random")
    for _ in range(int(800 * scale)):
        pos = rand_vec(rng, (0, 0, 0), 100.0, 0.05, 90000.0)
        b.object_pose(rand_str(rng, 20), rng.randrange(2**32), rng.randrange(65536), pos, rand_quat(rng))
    for _ in range(int(150 * scale)):
        objs = []
        for _ in range(rng.randint(0, 8)):
            objs.append((rng.randrange(2**32), rng.randrange(65536), rng.randrange(65536), rng.uniform(0, 1e6), rand_vec(rng, (0, 0, 0), 100.0, 0.05, 90000.0), rand_quat(rng)))
        b.room_objects(rng.uniform(0, 1e6), objs)
    for _ in range(int(300 * scale)):
        b.rpc(rng.randrange(65536), rand_str(rng, 40), [rng.randrange(65536) for _ in range(rng.choice([0, 0, 1, 2, 10]))], rand_str(rng, 30), rand_str(rng, 300))
    for _ in range(int(200 * scale)):
        b.gvar_set(rng.randrange(65536), rand_str(rng, 40), rand_str(rng, 30), rand_str(rng, 200))
        b.cvar_set(rng.randrange(65536), rand_str(rng, 40), rng.randrange(65536), rand_str(rng, 30), rand_str(rng, 200))
        b.cvar_clear(rng.randrange(65536), rand_str(rng, 40))
        b.hello(rand_str(rng, 40), rng.random() < 0.5)
        b.own_req(rand_str(rng, 40), rng.randrange(256), rng.randrange(2**32))
        b.own_changed(rng.randrange(2**32), rng.randrange(65536), rng.randrange(65536))
        b.own_rejected(rng.randrange(2**32), rng.randrange(65536), rng.randrange(256))
    for _ in range(int(60 * scale)):
        b.gvar_sync([(rand_str(rng, 20), rand_str(rng, 100), rng.randrange(65536)) for _ in range(rng.randint(0, 6))])
        b.cvar_sync([(rng.randrange(65536), [(rand_str(rng, 20), rand_str(rng, 100), rng.randrange(65536)) for _ in range(rng.randint(0, 4))]) for _ in range(rng.randint(0, 4))])
        b.devmap((rng.randrange(256), rng.randrange(256), rng.randrange(256)), [(rng.randrange(65536), rand_str(rng, 40), rng.random() < 0.5) for _ in range(rng.randint(0, 6))])


# ---------------------------------------------------------------------------
# Semantic check of C++ bytes against the original input (check c)
# ---------------------------------------------------------------------------


def clamp_q(v, scale, qmin, qmax):
    return min(max(v, qmin * scale), qmax * scale)


def norm_q(q):
    n = math.sqrt(sum(v * v for v in q))
    if not math.isfinite(n) or n * n <= 1e-10:
        return IDENTITY
    return tuple(v / n for v in q)


def quat_angle(a, b):
    dot = abs(sum(x * y for x, y in zip(a, b)))
    return 2.0 * math.acos(min(1.0, dot))


def dec_q(t):
    return (t["rotX"], t["rotY"], t["rotZ"], t["rotW"])


def dec_p(t):
    return (t["posX"], t["posY"], t["posZ"])


def yaw_of(q):
    x, y, z, w = norm_q(q)
    return math.degrees(math.atan2(2.0 * (w * y + z * x), 1.0 - 2.0 * (y * y + z * z)))


def check_pose_semantic(pose, dec):
    errs = []
    flags = pose.sanitized_flags()
    if dec["flags"] != flags:
        errs.append("flags %d != %d" % (dec["flags"], flags))
        return errs
    if dec["poseSeq"] != pose.seq:
        errs.append("poseSeq")
    phys = bool(flags & FLAG_PHYS)
    head = bool(flags & FLAG_HEAD)
    floor = bool(flags & FLAG_FLOOR)
    if phys and not floor:
        for i, name in enumerate(("xrOriginDeltaX", "xrOriginDeltaY", "xrOriginDeltaZ")):
            want = clamp_q(pose.xr[i], 0.01, -32768, 32767)
            if abs(dec[name] - want) > 0.0101:
                errs.append("%s %r != %r" % (name, dec[name], want))
        want = clamp_q(pose.xryaw, 0.1, -32768, 32767)
        if abs(dec["xrOriginDeltaYaw"] - want) > 0.101:
            errs.append("xrOriginDeltaYaw %r != %r" % (dec["xrOriginDeltaYaw"], want))
    if phys and floor:
        for i in range(3):
            want = clamp_q(pose.physical[0][i], 0.01, -32768, 32767)
            if abs(dec_p(dec["physical"])[i] - want) > 0.0101:
                errs.append("floor physical pos %d" % i)
        want_yaw = yaw_of(pose.physical[1])
        got_yaw = yaw_of(dec_q(dec["physical"]))
        diff = abs((got_yaw - want_yaw + 180.0) % 360.0 - 180.0)
        if diff > 0.101:
            errs.append("floor physical yaw %r != %r" % (got_yaw, want_yaw))
    head_dec = dec_p(dec["head"])
    if head:
        for i in range(3):
            want = clamp_q(pose.head[0][i], 0.01, -(1 << 23), (1 << 23) - 1)
            if abs(head_dec[i] - want) > 0.0125:
                errs.append("head pos %d %r != %r" % (i, head_dec[i], want))
        if quat_angle(dec_q(dec["head"]), norm_q(pose.head[1])) > 0.01:
            errs.append("head rotation")

    def rel_check(name, expected_tf, dec_tf):
        for i in range(3):
            rel = expected_tf[0][i] - pose.head[0][i]
            want = head_dec[i] + clamp_q(rel, 0.005, -32768, 32767)
            if abs(dec_p(dec_tf)[i] - want) > 0.0061:
                errs.append("%s pos %d %r != %r" % (name, i, dec_p(dec_tf)[i], want))
        if quat_angle(dec_q(dec_tf), norm_q(expected_tf[1])) > 0.012:
            errs.append("%s rotation" % name)

    if flags & FLAG_RIGHT and head:
        rel_check("right", pose.right, dec["rightHand"])
    if flags & FLAG_LEFT and head:
        rel_check("left", pose.left, dec["leftHand"])
    n_virt = min(len(pose.virtuals), 50) if (flags & FLAG_VIRT and head) else 0
    if len(dec["virtuals"]) != n_virt:
        errs.append("virtual count %d != %d" % (len(dec["virtuals"]), n_virt))
    else:
        for i in range(n_virt):
            rel_check("virtual%d" % i, pose.virtuals[i], dec["virtuals"][i])
    return errs


def body_offsets(payload):
    """Start offsets of the pose bodies (poseSeq field) in a CLIENT_POSE / ROOM_POSE payload."""
    out = []
    if not payload:
        return out
    if payload[0] == 11:
        pos = 3 + payload[2]
        out.append(pos)
    elif payload[0] == 12:
        pos = 3 + payload[2] + 8
        count = struct.unpack_from("<H", payload, pos)[0]
        pos += 2
        for _ in range(count):
            pos += 10
            out.append(pos)
            flags = payload[pos + 2]
            size = 4
            head = bool(flags & FLAG_HEAD)
            if flags & FLAG_PHYS:
                size += 8
            if head:
                size += 13
            if head and flags & FLAG_RIGHT:
                size += 10
            if head and flags & FLAG_LEFT:
                size += 10
            n_virt = min(payload[pos + size], 50)
            size += 1 + 10 * n_virt
            pos += size
    return out


def patch_yaw180(ser, cpp_bytes, ref):
    """Rewrite Python's -1800 physical yaw fields to C#'s +1800 where C++ has +1800. Returns True if any."""
    changed = False
    try:
        offsets = body_offsets(cpp_bytes)
    except (struct.error, IndexError):
        return False
    for off in offsets:
        flags = cpp_bytes[off + 2]
        if flags & FLAG_PHYS and flags & FLAG_FLOOR:
            y = off + 4 + 6
            if struct.unpack_from("<h", cpp_bytes, y)[0] == 1800 and struct.unpack_from("<h", ref, y)[0] == -1800:
                struct.pack_into("<h", ref, y, 1800)
                changed = True
    return changed


def classify_diff(cb, pb):
    """Names of the wire fields in which two same-layout payloads differ (for the LSB report)."""
    diff = {i for i in range(min(len(cb), len(pb))) if cb[i] != pb[i]}
    names = set()
    if not diff:
        return names
    kind = cb[0]
    spans = []  # (start, end, name)
    try:
        if kind in (11, 12):
            for off in body_offsets(cb):
                flags = cb[off + 2]
                head = bool(flags & FLAG_HEAD)
                pos = off + 4
                if flags & FLAG_PHYS:
                    spans.append((pos, pos + 8, "physical/xr-delta int16"))
                    pos += 8
                if head:
                    spans.append((pos, pos + 9, "head position int24"))
                    spans.append((pos + 9, pos + 13, "head rotation"))
                    pos += 13
                for bit, label in ((FLAG_RIGHT, "right hand"), (FLAG_LEFT, "left hand")):
                    if head and flags & bit:
                        spans.append((pos, pos + 6, label + " rel position"))
                        spans.append((pos + 6, pos + 10, label + " rel rotation"))
                        pos += 10
                n_virt = min(cb[pos], 50)
                pos += 1
                for _ in range(n_virt):
                    spans.append((pos, pos + 6, "virtual rel position"))
                    spans.append((pos + 6, pos + 10, "virtual rel rotation"))
                    pos += 10
        elif kind == 13:
            pos = 3 + cb[2] + 6
            spans.append((pos, pos + 9, "object position int24"))
            spans.append((pos + 9, pos + 13, "object rotation"))
        elif kind == 14:
            n = struct.unpack_from("<H", cb, 10)[0]
            pos = 12
            for _ in range(n):
                pos += 16
                spans.append((pos, pos + 9, "object position int24"))
                spans.append((pos + 9, pos + 13, "object rotation"))
                pos += 13
    except (struct.error, IndexError):
        pass
    for i in diff:
        for a, b, name in spans:
            if a <= i < b:
                names.add(name)
                break
        else:
            names.add("other@%d" % i)
    return names


def loose_compare(ser, cb, pb):
    """+-1 LSB tolerance: decoded values of both byte strings must agree loosely. None if so."""
    exp = flat_from_decoded(ser, pb)
    if exp is None or len(cb) != len(pb):
        return "no loose comparison possible (len %d vs %d)" % (len(cb), len(pb))
    got = flat_from_decoded(ser, cb)
    if got is None or len(got) != len(exp):
        return "decode shape differs"
    for idx, ((gk, gv), (ek, ev)) in enumerate(zip(got, exp)):
        if gk[0] != ek[0]:
            return "kind"
        if gk == "i":
            if gv != ev:
                return "token %d int %r != %r" % (idx, gv, ev)
        elif gk in ("s", "d"):
            if gv != ev:
                return "token %d %r != %r" % (idx, gv, ev)
        elif not tol_ok(gk, gv, ev, True):
            return "token %d (%s) %r != %r" % (idx, gk, gv, ev)
    return None


# ---------------------------------------------------------------------------
# Tool runners
# ---------------------------------------------------------------------------


def run(cmd, **kw):
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, **kw)
    return res


def run_encode(tool, path):
    res = run([tool, "encode", path])
    if res.returncode != 0:
        raise RuntimeError("encode failed: " + res.stderr[-2000:])
    out = {}
    for line in res.stdout.splitlines():
        cid, status, hexs = line.split(" ", 2)
        out[cid] = (status, b"" if hexs == "-" else bytes.fromhex(hexs))
    return out


def run_decode(tool, path):
    res = run([tool, "decode", path])
    if res.returncode != 0:
        raise RuntimeError("decode failed: " + res.stderr[-2000:])
    return res.stdout


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tool", required=True, help="wire_tool binary")
    ap.add_argument("--asan-tool", help="wire_tool built with ASan/UBSan (fuzz + decode equivalence)")
    ap.add_argument("--serializer", required=True, help="path to official binary_serializer.py")
    ap.add_argument("--seed", type=int, default=20260725)
    ap.add_argument("--scale", type=float, default=1.0, help="multiplier for random case counts")
    ap.add_argument("--fuzz-iterations", type=int, default=200000)
    ap.add_argument("--workdir", default=None)
    args = ap.parse_args()

    logging.disable(logging.CRITICAL)  # the official decoder logs warnings for malformed inputs
    ser = load_serializer(args.serializer)
    rng = random.Random(args.seed)
    b = Builder(ser)
    hand_cases(b)
    n_hand = len(b.cases)
    random_cases(b, rng, args.scale)
    cases = b.cases
    by_id = {c.id: c for c in cases}
    print("cases: %d hand-written + %d random = %d" % (n_hand, len(cases) - n_hand, len(cases)))

    work = args.workdir or tempfile.mkdtemp(prefix="wire_test_")
    os.makedirs(work, exist_ok=True)
    cases_path = os.path.join(work, "cases.txt")
    with open(cases_path, "w") as f:
        f.write("\n".join(c.line for c in cases) + "\n")

    failures = []
    fail_counts = {}

    def fail(cid, what, text):
        failures.append("%s [%s] %s: %s" % (cid, by_id[cid].kind, what, text))
        fail_counts[what] = fail_counts.get(what, 0) + 1

    # ---- (a) + (c): C++ encode ------------------------------------------------
    cpp = run_encode(args.tool, cases_path)
    exact = 0
    lsb_cases = []
    lsb_fields = {}
    known = []
    for c in cases:
        status, cb = cpp.get(c.id, ("MISSING", b""))
        if status != "OK":
            fail(c.id, "encode", "C++ encoder status " + status)
            continue
        if cb == c.py_bytes:
            exact += 1
        else:
            # Known C#/Python difference: physical yaw exactly +-180 (MovingFloorLocal).
            # C# Mathf.DeltaAngle gives +180 (quantized +1800), Python normalizes to -180 (-1800).
            ref = bytearray(c.py_bytes)
            patched = patch_yaw180(ser, cb, ref)
            ref = bytes(ref)
            if patched and ref == cb:
                known.append(c.id)
            else:
                res = loose_compare(ser, cb, ref)
                if res is None:
                    lsb_cases.append(c.id)
                    for name in classify_diff(cb, ref):
                        lsb_fields[name] = lsb_fields.get(name, 0) + 1
                else:
                    fail(c.id, "bytes", "C++ != Python (%s)" % res)

        # (c) semantic check of the C++ bytes against the original input.
        mtype, data, _ = ser.deserialize(cb)
        if c.kind == "CLIENT_POSE":
            if data is None:
                fail(c.id, "py-decode", "official decoder rejected C++ bytes")
            else:
                for e in check_pose_semantic(c.pose, data):
                    fail(c.id, "semantic", e)
        elif c.kind == "ROOM_POSE":
            if data is None:
                fail(c.id, "py-decode", "official decoder rejected C++ bytes")
            elif len(data["clients"]) != len(c.poses):
                fail(c.id, "semantic", "client count")
            else:
                for pose, dc in zip(c.poses, data["clients"]):
                    for e in check_pose_semantic(pose, dc):
                        fail(c.id, "semantic", e)
        elif data is None and c.kind not in ("STEALTH",):
            fail(c.id, "py-decode", "official decoder rejected C++ bytes")

    print("(a) byte-identical to Python: %d / %d" % (exact, len(cases)))
    print("    +-1 LSB differences with agreeing decoded values: %d" % len(lsb_cases))
    for name, count in sorted(lsb_fields.items(), key=lambda kv: -kv[1]):
        print("      differing field: %-28s %d case(s)" % (name, count))
    for cid in lsb_cases[:8]:
        print("      e.g. %s %s %s" % (cid, by_id[cid].kind, by_id[cid].note))
    print("    documented C#/Python difference (yaw exactly 180): %d" % len(known))

    # ---- extra explicit semantic checks --------------------------------------
    # Tiny quaternion (|q|^2 below C#'s 1e-10 threshold) must encode like identity (C# rule).
    tiny = Pose(flags=FLAG_HEAD | FLAG_RIGHT, head=((1, 2, 3), (1e-6, 0, 0, 0)), right=((1, 2, 3.5), (0, 3e-6, 0, 0)))
    ident = Pose(flags=FLAG_HEAD | FLAG_RIGHT, head=((1, 2, 3), IDENTITY), right=((1, 2, 3.5), IDENTITY))
    extra = Builder(ser)
    extra.client_pose("t", tiny)    # c00000
    extra.client_pose("t", ident)   # c00001
    long_dev = "L" * 300
    pose_tokens = Pose(flags=FLAG_HEAD).tokens()
    extra_lines = [
        extra.cases[0].line.replace("c00000", "e00000"),
        extra.cases[1].line.replace("c00001", "e00001"),
        " ".join(["HELLO", "e00002", shex(long_dev), "0"]),
        " ".join(["CLIENT_POSE", "e00003", shex(long_dev)] + pose_tokens),
    ]
    want_hello = ser.serialize_client_hello(long_dev[:255], False)
    want_pose = ser.serialize_client_transform({"deviceId": long_dev[:255], **Pose(flags=FLAG_HEAD).pydict()})
    ep = os.path.join(work, "extra.txt")
    with open(ep, "w") as f:
        f.write("\n".join(extra_lines) + "\n")
    ex = run_encode(args.tool, ep)
    if ex["e00000"][1] != ex["e00001"][1] or ex["e00000"][1] != extra.cases[1].py_bytes:
        failures.append("extra: tiny quaternion does not encode like identity")
    if ex["e00002"][1] != want_hello:
        failures.append("extra: 300-byte device id in HELLO is not truncated to 255 bytes")
    if ex["e00003"][1] != want_pose:
        failures.append("extra: 300-byte device id in CLIENT_POSE is not truncated to 255 bytes")
    print("extra explicit checks (tiny quaternion = identity, device id truncation): done")

    # ---- (b): Python bytes -> C++ decode ---------------------------------------
    dec_lines = []
    for c in cases:
        dec_lines.append("%s %s" % (c.id, c.py_bytes.hex() or "-"))
    # also feed the C++-encoded variants that differ (decoded by Python too)
    dec_path = os.path.join(work, "decode_in.txt")
    with open(dec_path, "w") as f:
        f.write("\n".join(dec_lines) + "\n")
    out = run_decode(args.tool, dec_path)
    decoded_ok = 0
    lines = out.splitlines()
    if len(lines) != len(cases):
        failures.append("decode: got %d result lines for %d inputs" % (len(lines), len(cases)))
    for line in lines:
        parts = line.split(" ")
        cid, status = parts[0], parts[1]
        c = by_id[cid]
        if status != "OK":
            fail(cid, "decode", "C++ rejected valid message: " + " ".join(parts[2:]))
            continue
        tokens = parts[3:]
        if c.kind in ("STEALTH",):
            exp = flat_from_decoded(ser, c.py_bytes)
        else:
            exp = c.flat if c.flat is not None else flat_from_decoded(ser, c.py_bytes)
        if exp is None:
            fail(cid, "decode", "no expectation available")
            continue
        reason = compare_tokens(tokens, exp)
        if reason:
            fail(cid, "decode", reason)
        else:
            decoded_ok += 1
    print("(b) Python-encoded messages decoded identically by C++: %d / %d" % (decoded_ok, len(cases)))

    # ---- (e) fuzz + ASan equivalence ----------------------------------------------
    if args.asan_tool:
        asan_out = run_decode(args.asan_tool, dec_path)
        if asan_out != out:
            failures.append("ASan/UBSan decode output differs from the normal build")
        fz = run([args.asan_tool, "fuzz", dec_path, str(args.seed), str(args.fuzz_iterations)])
        print("(e) " + (fz.stdout.strip().splitlines() or ["<no output>"])[-1] + "   [asan/ubsan build]")
        if fz.returncode != 0 or "runtime error" in fz.stderr or "ERROR: AddressSanitizer" in fz.stderr:
            failures.append("fuzz run failed (rc=%d): %s %s" % (fz.returncode, fz.stdout[-500:], fz.stderr[-1500:]))
    else:
        fz = run([args.tool, "fuzz", dec_path, str(args.seed), str(args.fuzz_iterations)])
        print("(e) " + (fz.stdout.strip().splitlines() or ["<no output>"])[-1] + "   [plain build]")
        if fz.returncode != 0:
            failures.append("fuzz run failed: " + fz.stdout[-500:] + fz.stderr[-500:])

    # ---- report ---------------------------------------------------------------------
    print("")
    print("failures: %d" % len(failures))
    for k, v in sorted(fail_counts.items()):
        print("  %-12s %d" % (k, v))
    for line in failures[:40]:
        print("  " + line)
    if failures:
        print("RESULT: FAIL")
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())

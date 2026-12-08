#!/usr/bin/env python3
"""Cross-check the C++ port against the ORIGINAL C# NetSyncSmoothing.cs.

Usage: run_crosscheck.py <smoothing_crosscheck_cpp> <csref-dir>

Generates scenarios (jittered, reordered, duplicated, dropped snapshots, sequence wrap, teleports,
quaternion sign flips, zero / non-unit quaternions), replays them through
  * the C# harness (dotnet run, unmodified NetSyncSmoothing.cs + UnityShim.cs), and
  * the C++ harness,
and compares every Tick output. Phase 2 adds avatar-mode scenarios with moving floors (the original
NetSyncTransformApplier.cs, floor projection / hold / ReapplyLatestMovingFloor) and a randomised
MovingFloorManager.cs script (id format / parse, registry, warn-once messages), see the second half.
Skips (exit 0 with a notice) when `dotnet` is unavailable.
"""
import math
import os
import random
import shutil
import subprocess
import sys

CPP, CSREF = sys.argv[1], sys.argv[2]

if shutil.which("dotnet") is None:
    print("SKIP: dotnet not available; C# cross-check not run")
    sys.exit(0)


def quat_yaw_pitch(yaw, pitch):
    cy, sy = math.cos(yaw / 2), math.sin(yaw / 2)
    cp, sp = math.cos(pitch / 2), math.sin(pitch / 2)
    # yaw about Y, pitch about X: q = qy * qx
    return (cy * sp, sy * cp, -sy * sp, cy * cp)


def scenario(seed, jitter, drop, dup, teleports, first_seq, rate):
    rng = random.Random(seed)
    interval = 1.0 / rate
    n = int(60 * rate)
    lines = ["INIT %g" % rate]
    events = []  # (local_time, order, line)
    x = y = z = 0.0
    vx, vz = 1.0, 0.0
    yaw = pitch = 0.0
    seq = first_seq
    for k in range(n):
        tp = 1.0 + k * interval
        if rng.random() < 0.05:
            vx, vz = rng.uniform(-3, 3), rng.uniform(-3, 3)
        x += vx * interval
        z += vz * interval
        y = 1.5 + 0.2 * math.sin(k * 0.1)
        if teleports and k > 0 and k % 150 == 0:
            x += rng.uniform(5, 20)
        yaw += rng.uniform(-0.3, 0.3)
        pitch = 0.3 * math.sin(k * 0.05)
        q = quat_yaw_pitch(yaw, pitch)
        r = rng.random()
        if r < 0.20:
            q = tuple(-c for c in q)
        if r > 0.99:
            q = (0.0, 0.0, 0.0, 0.0)
        elif 0.5 < r < 0.55:
            q = tuple(2 * c for c in q)
        seq_v = seq & 0xFFFF
        seq += 1
        if rng.random() < drop:
            continue
        relay = rng.uniform(0.0, 0.09)
        copies = 2 if rng.random() < dup else 1
        for c in range(copies):
            arrive = tp + relay + rng.uniform(-jitter, jitter) + c * rng.uniform(0.0, 0.2)
            bt = tp + relay + c * 0.01
            local = arrive + 100.0
            fmt = "%.17g"
            events.append((local, 0, "B " + fmt % bt + " " + fmt % local))
            events.append((local, 1, "S " + " ".join([fmt % tp, str(seq_v), "%.9g %.9g %.9g" % (x, y, z),
                                                      "%.9g %.9g %.9g %.9g" % q, fmt % bt, fmt % local])))
    t = 1.0 + 100.0
    end = 1.0 + 100.0 + n * interval
    while t < end:
        dt = rng.uniform(0.008, 0.025)
        t += dt
        events.append((t, 2, "T %.9g %.17g" % (dt, t)))
    events.sort(key=lambda e: (e[0], e[1]))
    lines += [e[2] for e in events]
    return "\n".join(lines) + "\n"


def run(cmd, data, cwd=None):
    p = subprocess.run(cmd, input=data, capture_output=True, text=True, cwd=cwd, timeout=300)
    if p.returncode != 0:
        print(p.stdout[-2000:])
        print(p.stderr[-4000:])
        raise SystemExit("command failed: %s" % " ".join(cmd))
    return p.stdout.splitlines()


# Build the C# harness once.
b = subprocess.run(["dotnet", "build", "-c", "Release", "-o", "bin", "--nologo", "-v", "q"], cwd=CSREF,
                   capture_output=True, text=True, timeout=600)
if b.returncode != 0:
    print(b.stdout[-3000:])
    print(b.stderr[-3000:])
    raise SystemExit("C# harness build failed")
dll = os.path.join(CSREF, "bin", "csref.dll")

cases = [
    ("clean 10Hz", dict(seed=1, jitter=0.0, drop=0.0, dup=0.0, teleports=False, first_seq=1, rate=10)),
    ("jitter 10Hz", dict(seed=2, jitter=0.03, drop=0.0, dup=0.0, teleports=False, first_seq=1, rate=10)),
    ("heavy jitter + drops + dups", dict(seed=3, jitter=0.12, drop=0.1, dup=0.1, teleports=False, first_seq=1, rate=10)),
    ("seq wrap + teleports", dict(seed=4, jitter=0.02, drop=0.02, dup=0.03, teleports=True, first_seq=65490, rate=10)),
    ("30Hz", dict(seed=5, jitter=0.01, drop=0.05, dup=0.02, teleports=True, first_seq=65000, rate=30)),
]

failed = False
total_ticks = 0
for name, kw in cases:
    data = scenario(**kw)
    cs = run(["dotnet", dll], data)
    cpp = run([CPP], data)
    if len(cs) != len(cpp):
        print("FAIL %s: line count C# %d vs C++ %d" % (name, len(cs), len(cpp)))
        failed = True
        continue
    worst = 0.0
    bad = None
    for i, (a, c) in enumerate(zip(cs, cpp)):
        if a == "NA" or c == "NA":
            if a != c:
                bad = (i, a, c)
                break
            continue
        va = [float(v) for v in a.split()]
        vc = [float(v) for v in c.split()]
        total_ticks += 1
        for j, (p, q) in enumerate(zip(va, vc)):
            tol = 1e-4 + 1e-5 * abs(p) if j < 7 else 1e-9
            # Quaternion sign is irrelevant (q == -q): compare up to sign below.
            if 3 <= j < 7:
                continue
            err = abs(p - q)
            worst = max(worst, err / (1.0 + abs(p)))
            if err > tol:
                bad = (i, a, c)
        qa, qc = va[3:7], vc[3:7]
        dot = abs(sum(u * v for u, v in zip(qa, qc)))
        if dot < 1.0 - 1e-6:
            bad = (i, a, c)
        if bad:
            break
    if bad:
        print("FAIL %s at tick line %d:\n  C#  %s\n  C++ %s" % (name, bad[0], bad[1], bad[2]))
        failed = True
    else:
        print("PASS %-30s %5d lines, worst relative error %.2e" % (name, len(cs), worst))

# ------------------------------------------------------------------------------------------------
# Moving floor cross-checks (phase 2): the ORIGINAL NetSyncTransformApplier (avatar mode, floor path)
# and MovingFloorManager against the C++ port. Harness commands: see csref/FloorHarness.cs.
# ------------------------------------------------------------------------------------------------
FMT = "%.9g"


def qnormalize(q):
    n = math.sqrt(sum(c * c for c in q))
    return tuple(c / n for c in q)


def rand_quat(rng):
    return qnormalize(tuple(rng.uniform(-1, 1) for _ in range(4)))


def tdstr(pos, rot):
    return " ".join(FMT % v for v in tuple(pos) + tuple(rot))


def floor_pose(rng, scaled):
    pos = tuple(rng.uniform(-20, 20) for _ in range(3))
    if rng.random() < 0.5:
        rot = rand_quat(rng)
    else:
        yaw = rng.uniform(-3, 3)
        rot = (0.0, math.sin(yaw), 0.0, math.cos(yaw))
    scale = tuple(rng.uniform(0.5, 2.0) for _ in range(3)) if scaled else (1.0, 1.0, 1.0)
    return pos, rot, scale


def floor_str(pose):
    return " ".join(FMT % v for v in tuple(pose[0]) + tuple(pose[1]) + tuple(pose[2]))


def avatar_scenario(seed, rate, nvirt, jitter, drop, scaled, absent_prob):
    rng = random.Random(seed)
    interval = 1.0 / rate
    n = int(40 * rate)
    events = []
    base = 100.0
    fmt = "%.17g"
    seq = 1
    fpose = floor_pose(rng, scaled)
    for k in range(n):
        tp = 1.0 + k * interval
        on_floor = (k // int(rate * 4)) % 3 == 1
        flags = 2 | 4 | 8 | 16 | (32 if nvirt else 0) | (64 if on_floor else 0)
        phys = tdstr((rng.uniform(-1, 1), 0.0, rng.uniform(-1, 1)), (0.0, math.sin(k * 0.1), 0.0, math.cos(k * 0.1)))
        head = tdstr((rng.uniform(-2, 2), 1.6, rng.uniform(-2, 2)), rand_quat(rng))
        right = tdstr((rng.uniform(-2, 2), 1.2, rng.uniform(-2, 2)), rand_quat(rng))
        left = tdstr((rng.uniform(-2, 2), 1.2, rng.uniform(-2, 2)), rand_quat(rng))
        virts = " ".join(tdstr((rng.uniform(-3, 3), rng.uniform(0, 2), rng.uniform(-3, 3)), rand_quat(rng)) for _ in range(nvirt))
        seq_v = seq & 0xFFFF
        seq += 1
        if rng.random() < drop:
            continue
        relay = rng.uniform(0.0, 0.05)
        arrive = tp + relay + rng.uniform(-jitter, jitter)
        local = arrive + base
        bt = tp + relay
        events.append((local, 0, "AB " + fmt % bt + " " + fmt % local))
        events.append((local, 1, "AS " + " ".join([fmt % tp, str(seq_v), str(flags), "0", fmt % local, phys, head, right, left,
                                                  str(nvirt), virts]).rstrip()))
    t = base + 1.0
    end = base + 1.0 + n * interval
    while t < end:
        dt = rng.uniform(0.008, 0.025)
        t += dt
        if rng.random() < 0.2:
            fpose = floor_pose(rng, scaled)
        present = rng.random() >= absent_prob
        events.append((t, 2, "AT %.9g %.17g %d%s" % (dt, t, 1 if present else 0, (" " + floor_str(fpose)) if present else "")))
        if present and rng.random() < 0.4:
            fpose = floor_pose(rng, scaled)
            events.append((t, 3, "AR " + floor_str(fpose)))
    events.sort(key=lambda e: (e[0], e[1]))
    return "\n".join(["AINIT %g %d" % (rate, nvirt)] + [e[2] for e in events]) + "\n"


def close_tokens(a, b, groups_from, tol=1e-4):
    """Compare two avatar output lines: leading integer tokens exact, then 7-float groups (rotation up to sign)."""
    ta, tb = a.split(), b.split()
    if len(ta) != len(tb):
        return False
    if ta[0] == "R":  # AR result line: "R 0|1"
        return ta == tb
    if ta[:groups_from] != tb[:groups_from]:
        return False
    va = [float(x) for x in ta[groups_from:]]
    vb = [float(x) for x in tb[groups_from:]]
    for g in range(0, len(va), 7):
        for j in range(3):
            if abs(va[g + j] - vb[g + j]) > tol + 1e-5 * abs(va[g + j]):
                return False
        dot = abs(sum(va[g + 3 + j] * vb[g + 3 + j] for j in range(4)))
        if dot < 1.0 - 1e-6:
            return False
    return True


def run_avatar_case(name, kw):
    data = avatar_scenario(**kw)
    cs = run(["dotnet", dll], data)
    cpp = run([CPP], data)
    if len(cs) != len(cpp):
        print("FAIL %s: line count C# %d vs C++ %d" % (name, len(cs), len(cpp)))
        return False, 0
    compared = 0
    applied = held = reapplied = 0
    for i, (a, c) in enumerate(zip(cs, cpp)):
        if a == "NA" or c == "NA":
            if a != c:
                print("FAIL %s line %d:\n  C#  %s\n  C++ %s" % (name, i, a, c))
                return False, compared
            continue
        if not close_tokens(a, c, 2):
            print("FAIL %s line %d:\n  C#  %s\n  C++ %s" % (name, i, a, c))
            return False, compared
        compared += 1
        if a.startswith("R "):
            reapplied += 1 if a == "R 1" else 0
        elif a.split()[0] == "0":
            held += 1
        else:
            applied += 1
    print("PASS %-38s %5d lines (%d applied, %d held, %d reapplied)" % (name, len(cs), applied, held, reapplied))
    return True, compared


avatar_cases = [
    ("floor avatar clean 10Hz", dict(seed=11, rate=10, nvirt=2, jitter=0.0, drop=0.0, scaled=False, absent_prob=0.0)),
    ("floor avatar jitter + drops", dict(seed=12, rate=10, nvirt=1, jitter=0.04, drop=0.1, scaled=False, absent_prob=0.0)),
    ("floor avatar unresolved floor (hold)", dict(seed=13, rate=10, nvirt=3, jitter=0.02, drop=0.02, scaled=False, absent_prob=0.5)),
    ("floor avatar scaled floors 30Hz", dict(seed=14, rate=30, nvirt=2, jitter=0.01, drop=0.03, scaled=True, absent_prob=0.15)),
    ("floor avatar no virtuals", dict(seed=15, rate=10, nvirt=0, jitter=0.03, drop=0.05, scaled=True, absent_prob=0.3)),
]
for name, kw in avatar_cases:
    ok, n_cmp = run_avatar_case(name, kw)
    total_ticks += n_cmp
    if not ok:
        failed = True


# ---- MovingFloorManager ----
def hexs(s):
    return "-" if s == "" else s.encode("utf-8").hex()


PARSE_CORPUS = [
    "0x1F", "0X1f", "0xabcdef12", "#1f", "#1F", "  0x1F  ", "0x 1F", "0x1F 0", "0x", "#", "", "   ", "\t\n", "12345", "+12", "-0", "-5",
    "4294967295", "4294967296", "99999999999999999999", "0xFFFFFFFF", "0x100000000", "0x00000000000001", "0xG", "0x-1", "0x+1", "1e3", "1_0",
    "\uff10x1", "\u00a00x1F\u00a0", "\u30000x1F\u3000", "0x\u00a01F", "\t7\n", "0", "0x0", "00", "000", "0x00000000", "#0", "#0x10",
    "0x1F\x00", " \u2028 12 \u2029 ", "\u0663", "1 2", "- 5", "+ 5", "+0x10", "0xFFFFFFFFF", "0x0000000000000000000000FF", "0xFf", "ABCD",
    "0x12\u00e9", "\u00e9", "0x ", " # 1", "#\t1", "#  ff  ", "0X", "x1", "0x0x1", "42\u200b", "\u200b42",
]


def mf_script(seed):
    rng = random.Random(seed)
    lines = ["MFRESET"]
    for s in PARSE_CORPUS:
        lines.append("MFPARSE " + hexs(s))
    for v in (0, 1, 255, 0xABCD, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF):
        lines.append("MFFMT %d" % v)
        lines.append("MFENC %d" % v)
    for q in ((0, 0, 0, 1), (0, 0.7071068, 0, 0.7071068), (0.5, 0.5, 0.5, 0.5), (0.7071068, 0, 0, 0.7071068), (0, 1, 0, 0), (1, 0, 0, 0),
              (0, -0.3826834, 0, 0.9238795), (0.1, 0.2, 0.3, 0.9), (0, 0, 0, 0)):
        lines.append("MFYAW %s" % " ".join(FMT % c for c in q))
    ids = [0, 1, 2, 3, 0xABCD]
    names = ["a", "b", "c"]
    values = ["0x1", "0x2", "0x00000003", "#abcd", "5", "zzz", "0x0", "", None, "0xABCD", "  0x2  "]
    for step in range(600):
        op = rng.choice(["REG", "REG", "UNREG", "BOARD", "LEAVE", "LOCAL", "SET", "SET", "RM", "CLR", "GET", "GET", "GET", "MOVE", "KILL"])
        if op == "REG":
            pose = floor_pose(rng, True)
            lines.append("MFREG %d %s %s" % (rng.choice(ids), rng.choice(names), floor_str(pose)))
        elif op == "UNREG":
            lines.append("MFUNREG %d" % rng.choice(ids))
        elif op == "BOARD":
            lines.append("MFBOARD %d" % rng.choice(ids))
        elif op == "LEAVE":
            lines.append("MFLEAVE")
        elif op == "LOCAL":
            lines.append("MFLOCAL")
        elif op == "SET":
            v = rng.choice(values)
            lines.append("MFSET %d %s" % (rng.choice([-1, 0, 1, 2, 3]), "~" if v is None else hexs(v)))
        elif op == "RM":
            lines.append("MFRM %d" % rng.choice([1, 2, 3]))
        elif op == "CLR":
            lines.append("MFCLR %d" % rng.choice([0, 1]))
        elif op == "GET":
            lines.append("MFGET %d %d" % (rng.choice([0, 1, 2, 3]), rng.choice([0, 1])))
        elif op == "MOVE":
            lines.append("MFMOVE %s %s" % (rng.choice(names), floor_str(floor_pose(rng, True))))
        elif op == "KILL":
            lines.append("MFKILL %s" % rng.choice(names))
        if step % 150 == 149:
            lines.append("MFRESET")
    return "\n".join(lines) + "\n"


def mf_equal(a, c):
    if a.startswith("W ") or c.startswith("W "):
        return a == c
    ta, tb = a.split(), c.split()
    if len(ta) != len(tb):
        return False
    for x, y in zip(ta, tb):
        if x == y:
            continue
        try:
            fx, fy = float(x), float(y)
        except ValueError:
            return False
        if abs(fx - fy) > 1e-4 + 1e-5 * abs(fx):
            return False
    return True


mf_total = 0
for seed in (21, 22, 23):
    data = mf_script(seed)
    cs = run(["dotnet", dll], data)
    cpp = run([CPP], data)
    bad = None
    for i, (a, c) in enumerate(zip(cs, cpp)):
        if not mf_equal(a, c):
            bad = (i, a, c)
            break
    if bad is None and len(cs) != len(cpp):
        bad = (min(len(cs), len(cpp)), "line count %d" % len(cs), "line count %d" % len(cpp))
    if bad:
        print("FAIL moving floor manager seed %d at output line %d:\n  C#  %s\n  C++ %s" % (seed, bad[0], bad[1], bad[2]))
        failed = True
    else:
        warns = sum(1 for l in cs if l.startswith("W "))
        mf_total += len(cs)
        print("PASS moving floor manager seed %d  %5d output lines (%d warnings identical)" % (seed, len(cs), warns))

if failed:
    sys.exit(1)
print("SMOOTHING CROSSCHECK PASSED (%d compared ticks, %d moving floor manager outputs)" % (total_ticks, mf_total))

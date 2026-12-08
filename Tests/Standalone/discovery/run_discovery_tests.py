#!/usr/bin/env python3
"""End-to-end discovery tests against the REAL styly-netsync-server and a fake discovery server.

Usage: run_discovery_tests.py <discovery_client> <styly-netsync-server> <fake_discovery_server.py>
"""
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import time

CLIENT, SERVER, FAKE = sys.argv[1], sys.argv[2], sys.argv[3]
DISCOVERY, CONTROL, TRANSFORM, PUB, REST = 27999, 27555, 27557, 27556, 27800
FAKE_PORT = 27998
EXPECT_PORTS = [CONTROL, TRANSFORM, PUB, REST]

failures = []


def check(cond, label):
    print(("  PASS " if cond else "  FAIL ") + label)
    if not cond:
        failures.append(label)


def nic_ip():
    """The primary LAN address (what the UDP/scan paths report) via the routing table."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))
        return s.getsockname()[0]
    finally:
        s.close()


def run_client(*args, timeout=90):
    p = subprocess.run([CLIENT, *args], capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout.splitlines(), p.stderr


def found(lines):
    for l in lines:
        if l.startswith("FOUND "):
            f = l.split()
            return {"ip": f[1], "ports": [int(x) for x in f[2:6]], "name": " ".join(f[6:])}
    return None


def has(lines, text):
    return any(text in l for l in lines)


def leak_ok(lines):
    return any(l.startswith("LEAK_CHECK ok") for l in lines)


def start_server():
    log = tempfile.NamedTemporaryFile("w+", suffix=".log", delete=False)
    p = subprocess.Popen(
        [SERVER, "--control-port", str(CONTROL), "--transform-port", str(TRANSFORM), "--pub-port", str(PUB),
         "--server-discovery-port", str(DISCOVERY), "--rest-api-port", str(REST)],
        stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    end = time.time() + 20
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", DISCOVERY), 0.2).close()
            time.sleep(0.5)
            return p, log
        except OSError:
            time.sleep(0.2)
    stop(p)
    raise SystemExit("server did not start")


def stop(p, sig=signal.SIGINT):
    try:
        os.killpg(p.pid, sig)
        p.wait(10)
    except Exception:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except Exception:
            pass


def start_fake(payload, *extra):
    p = subprocess.Popen([sys.executable, FAKE, str(FAKE_PORT), payload, *extra], stdout=subprocess.PIPE, text=True,
                         start_new_session=True)
    assert p.stdout.readline().strip() == "READY"
    return p


def main():
    me = nic_ip()
    print("local NIC address:", me)
    cache = tempfile.NamedTemporaryFile(suffix=".cache", delete=False).name
    os.unlink(cache)

    server, slog = start_server()
    try:
        print("(a) localhost TCP probe")
        rc, lines, _ = run_client("--port", str(DISCOVERY), "--cache-file", cache)
        f = found(lines)
        check(rc == 0 and f is not None, "found")
        check(f and f["ip"] == "127.0.0.1" and f["ports"] == EXPECT_PORTS,
              "ip 127.0.0.1 and ports %s: %s" % (EXPECT_PORTS, f))
        check(f and f["name"] != "" and "\n" not in f["name"] and "\r" not in f["name"],
              "server name parsed: %r" % (f and f["name"]))
        check(has(lines, "localhost via TCP"), "localhost probe was attempted")
        check(not has(lines, "Sent UDP discovery request"), "no UDP traffic needed")
        check(not has(lines, "CACHE_SAVE"), "loopback is not cached")
        check(leak_ok(lines), "no socket / fd leak")

        print("(b) localhost disabled -> UDP broadcast (own machine)")
        rc, lines, _ = run_client("--port", str(DISCOVERY), "--no-localhost", "--cache-file", cache)
        f = found(lines)
        check(rc == 0 and f is not None, "found via UDP")
        check(f and f["ip"] != "127.0.0.1" and f["ports"] == EXPECT_PORTS, "non-loopback ip and ports: %s" % f)
        check(has(lines, "Sent UDP discovery request"), "UDP requests were sent")
        check(has(lines, "CACHE_SAVE " + (f["ip"] if f else "?")), "server IP cached")
        check(os.path.exists(cache) and open(cache).read().strip() == (f["ip"] if f else "?"), "cache file written")
        check(leak_ok(lines), "no socket / fd leak")

        print("(c) cached IP path")
        rc, lines, _ = run_client("--port", str(DISCOVERY), "--no-localhost", "--cache-file", cache)
        f = found(lines)
        check(rc == 0 and f is not None and f["ip"] == me, "found at cached IP %s: %s" % (me, f))
        check(has(lines, "Trying cached server IP: " + me), "cached IP probed")
        check(not has(lines, "Sent UDP discovery request"), "UDP not needed with a valid cache")
        rc, lines, _ = run_client("--port", str(DISCOVERY), "--no-localhost", "--cached", "not-an-ip")
        f = found(lines)
        check(has(lines, "CACHE_CLEAR"), "invalid cached value cleared")
        check(rc == 0 and f is not None and has(lines, "Sent UDP discovery request"), "falls back to UDP")
        rc, lines, _ = run_client("--port", str(DISCOVERY), "--no-localhost", "--cached", "10.254.254.254")
        f = found(lines)
        check(rc == 0 and f is not None and f["ip"] != "10.254.254.254",
              "stale (unreachable) cache falls back to UDP: %s" % f)
        check(leak_ok(lines), "no socket / fd leak")

        print("(d) TCP subnet scan mode")
        rc, lines, _ = run_client("--port", str(DISCOVERY), "--mode", "scan", "--no-localhost")
        f = found(lines)
        check(rc == 0 and f is not None and f["ip"] == me and f["ports"] == EXPECT_PORTS,
              "found by scan at %s: %s" % (me, f))
        check(has(lines, "Scanning 254 IP addresses"), "scanned the /24 (254 candidates)")
        check(not has(lines, "Sent UDP discovery request"), "no UDP in scan mode")
        check(leak_ok(lines), "no socket / fd leak")
    finally:
        stop(server)
        slog.flush()
        text = open(slog.name, errors="replace").read()
        bad = [l for l in text.splitlines() if re.search(r"\| (ERROR|CRITICAL) |Traceback", l)]
        check(not bad, "server log has no errors (%d)" % len(bad))
        for l in bad[:5]:
            print("    ", l)
        os.unlink(slog.name)
        if os.path.exists(cache):
            os.unlink(cache)

    print("(e) incompatible server (STYLY-NETSYNC2) is ignored")
    fake = start_fake("STYLY-NETSYNC2|5555|5557|5556|8800|OldServer")
    try:
        rc, lines, _ = run_client("--port", str(FAKE_PORT), "--deadline", "2.5")
        check(found(lines) is None and has(lines, "STOPPED"),
              "never reports the old server; kept discovering until stopped")
        check(has(lines, "Ignoring non-matching discovery response"), "non-matching responses were seen and ignored")
        check(has(lines, "Sent UDP discovery request"), "discovery continued into UDP broadcast")
        check(leak_ok(lines), "no socket / fd leak after Stop")
        rc, lines, _ = run_client("--port", str(FAKE_PORT), "--mode", "scan", "--no-localhost", "--deadline", "60")
        check(found(lines) is None and has(lines, "FAILED"), "scan mode: old server ignored, scan completes as FAILED")
        check(leak_ok(lines), "no socket / fd leak")
    finally:
        stop(fake, signal.SIGTERM)

    print("(e2) incompatible replies first, compatible later: discovery keeps going and then succeeds")
    fake = start_fake("STYLY-NETSYNC2|1|2|3|4|Old", "6", "STYLY-NETSYNC3|7001|7002|7003|7004|Late")
    try:
        rc, lines, _ = run_client("--port", str(FAKE_PORT), "--deadline", "10")
        f = found(lines)
        check(rc == 0 and f is not None and f["ports"] == [7001, 7002, 7003, 7004] and f["name"] == "Late",
              "found the compatible reply after ignoring old ones: %s" % f)
        check(has(lines, "Ignoring non-matching discovery response"), "old replies were ignored first")
        check(leak_ok(lines), "no socket / fd leak")
    finally:
        stop(fake, signal.SIGTERM)

    print("(f) no server at all: stoppable, no leak")
    rc, lines, _ = run_client("--port", str(FAKE_PORT), "--deadline", "1.5")
    check(found(lines) is None and has(lines, "STOPPED"), "UDP: stopped after the deadline")
    check(leak_ok(lines), "UDP: no socket / fd leak")
    rc, lines, _ = run_client("--port", str(FAKE_PORT), "--mode", "scan", "--no-localhost", "--deadline", "0.5")
    check(found(lines) is None and has(lines, "STOPPED"), "scan: stopped in the middle of the scan")
    check(leak_ok(lines), "scan: no socket / fd leak (in-flight probes closed)")

    if failures:
        print("\nFAILED: %d check(s)" % len(failures))
        for l in failures:
            print(" -", l)
        sys.exit(1)
    print("\nDISCOVERY E2E PASSED")


main()

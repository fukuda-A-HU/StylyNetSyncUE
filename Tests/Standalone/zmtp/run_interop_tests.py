#!/usr/bin/env python3
"""ZMTP interoperability tests: the C++ ZmtpSocket against real libzmq (pyzmq).

Usage: run_interop_tests.py <path-to-zmtp_interop_client>
Ports 26100-26199 are used. Exit code 0 means every test passed.
"""
import subprocess
import sys
import threading
import time

import zmq

CLIENT = sys.argv[1]
failures = []


def check(cond, what):
    print(("  ok   " if cond else "  FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)


def run_client(args, timeout=90):
    p = subprocess.run([CLIENT] + [str(a) for a in args], capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


class Reader:
    """Runs the client in the background and collects its stdout lines."""

    def __init__(self, args):
        self.lines = []
        self.p = subprocess.Popen([CLIENT] + [str(a) for a in args], stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True)
        self.t = threading.Thread(target=self._pump, daemon=True)
        self.t.start()

    def _pump(self):
        for line in self.p.stdout:
            self.lines.append(line.strip())

    def wait_for(self, prefix, timeout):
        end = time.time() + timeout
        while time.time() < end:
            if any(l.startswith(prefix) for l in self.lines):
                return True
            time.sleep(0.02)
        return False

    def stop(self):
        self.p.terminate()
        try:
            self.p.wait(5)
        except subprocess.TimeoutExpired:
            self.p.kill()
        self.t.join(2)
        return self.p.stderr.read()


class EchoRouter(threading.Thread):
    def __init__(self, ctx, port):
        super().__init__(daemon=True)
        self.sock = ctx.socket(zmq.ROUTER)
        self.sock.setsockopt(zmq.LINGER, 0)
        self.sock.setsockopt(zmq.SNDHWM, 0)
        self.sock.setsockopt(zmq.RCVHWM, 0)
        self.sock.bind("tcp://127.0.0.1:%d" % port)
        self.running = True
        self.count = 0
        self.start()

    def run(self):
        poller = zmq.Poller()
        poller.register(self.sock, zmq.POLLIN)
        while self.running:
            if poller.poll(20):
                parts = self.sock.recv_multipart()
                self.count += 1
                self.sock.send_multipart(parts)
        self.sock.close(0)

    def stop(self):
        self.running = False
        self.join(5)


class Pub(threading.Thread):
    """XPUB that records subscription messages and publishes on request."""

    def __init__(self, ctx, port):
        super().__init__(daemon=True)
        self.sock = ctx.socket(zmq.XPUB)
        self.sock.setsockopt(zmq.LINGER, 0)
        self.sock.setsockopt(zmq.SNDHWM, 0)
        self.sock.setsockopt(zmq.XPUB_VERBOSE, 1)
        self.sock.bind("tcp://127.0.0.1:%d" % port)
        self.subs = []
        self.running = True
        self.lock = threading.Lock()
        self.start()

    def run(self):
        while self.running:
            if self.sock.poll(20):
                msg = self.sock.recv()
                self.subs.append(msg)

    def wait_sub(self, timeout):
        end = time.time() + timeout
        while time.time() < end:
            if self.subs:
                return True
            time.sleep(0.02)
        return False

    def publish(self, parts):
        with self.lock:
            self.sock.send_multipart(parts)

    def stop(self):
        self.running = False
        self.join(5)
        self.sock.close(0)


ctx = zmq.Context()

print("== (a)(b) DEALER <-> ROUTER echo, frame sizes 0..1MB (SHORT and LONG frames)")
r = EchoRouter(ctx, 26101)
rc, out, err = run_client(["dealer_echo", 26101])
print(out.strip().replace("\n", " | "))
check(rc == 0 and "PASS dealer_echo" in out, "all sizes echoed byte-exact through ROUTER")
r.stop()

print("== (e) send high-water mark while not connected (real client socket, no peer)")
rc, out, err = run_client(["hwm", 26199])
print(out.strip())
check(rc == 0, "SendMultipart returns false after SNDHWM messages")

print("== (c) SUB prefix subscription is filtered by the PUB side; 2-frame topics")
pub = Pub(ctx, 26102)
rd = Reader(["sub_print", 26102, "room", 4])
check(pub.wait_sub(5), "libzmq PUB received a subscription from the C++ SUB")
check(b"\x01room" in pub.subs, "subscription arrived as 0x01 + 'room' (ZMTP 3.0 style)")
time.sleep(0.2)
for i in range(30):
    pub.publish([b"room", b"p%d" % i])
    pub.publish([b"room\0obj", b"o%d" % i])
    pub.publish([b"other", b"x"])
    pub.publish([b"roo", b"x"])
    pub.publish([b"roomy", b"y"])
    pub.publish([b"", b"empty-topic"])
    time.sleep(0.01)
time.sleep(1.0)
rd.stop()
msgs = [l for l in rd.lines if l.startswith("MSG")]
topics = set(l.split("topic=")[1].split()[0] for l in msgs)
print("  topics seen:", sorted(topics))
check("726f6f6d" in topics, "topic 'room' received")
check("726f6f6d006f626a" in topics, "topic 'room\\0obj' received")
check("726f6f6d79" in topics, "topic 'roomy' (prefix match) received")
check(topics <= {"726f6f6d", "726f6f6d006f626a", "726f6f6d79"}, "non-matching topics ('other', 'roo', '') never delivered")
check(all("parts=2" in l for l in msgs), "every message has exactly 2 frames")
check(len(msgs) == 90, "no loss: 90 matching messages (got %d)" % len(msgs))
# libzmq reports the implicit unsubscribe (0x00 + prefix) when the client disconnects: only count subscribes.
check([s for s in pub.subs if s[:1] == b"\x01"] == [b"\x01room"], "exactly one subscribe message seen by PUB: %r" % pub.subs)
pub.stop()

print("== (d1) DEALER auto-reconnect after ROUTER restart")
r = EchoRouter(ctx, 26103)
rd = Reader(["dealer_loop", 26103, 12])
check(rd.wait_for("GEN 1", 5) and rd.wait_for("ECHO g1", 5), "generation 1: connected and echoing")
r.stop()
time.sleep(1.0)
r = EchoRouter(ctx, 26103)
check(rd.wait_for("GEN 2", 10) and rd.wait_for("ECHO g2", 10), "generation 2 after ROUTER restart: reconnected and echoing")
rd.stop()
r.stop()

print("== (d2) SUB auto-reconnect resubscribes after PUB restart")
pub = Pub(ctx, 26104)
rd = Reader(["sub_print", 26104, "room", 14])
check(pub.wait_sub(5), "first connection subscribed")
time.sleep(0.2)
for i in range(5):
    pub.publish([b"room", b"a"])
    time.sleep(0.02)
check(rd.wait_for("GEN 1", 3) and rd.wait_for("MSG g1", 3), "generation 1 receives messages")
pub.stop()
time.sleep(1.0)
pub = Pub(ctx, 26104)
check(pub.wait_sub(10), "new PUB instance received the re-sent subscription automatically")
time.sleep(0.2)
for i in range(5):
    pub.publish([b"room", b"b"])
    time.sleep(0.02)
check(rd.wait_for("GEN 2", 5) and rd.wait_for("MSG g2", 5), "generation 2 receives messages again")
rd.stop()
pub.stop()

print("== (f1) DEALER burst: 30000 messages in order via ROUTER echo (SNDHWM/RCVHWM backpressure)")
r = EchoRouter(ctx, 26105)
rc, out, err = run_client(["burst_dealer", 26105, 30000])
print(out.strip())
check(rc == 0 and "PASS burst_dealer" in out, "30000 messages echoed in order, none lost")
r.stop()

print("== (f2) SUB burst: 60000 messages in order from PUB (interleaved with filtered topics)")
pub = Pub(ctx, 26106)
rd = Reader(["burst_sub", 26106, 60000])
check(pub.wait_sub(5), "subscribed")
time.sleep(0.2)
for i in range(60000):
    pub.publish([b"room" if i % 7 else b"room\0obj", b"%08d" % i])
    if i % 5 == 0:
        pub.publish([b"zzz", b"filtered"])
end = time.time() + 60
while time.time() < end and rd.p.poll() is None:
    time.sleep(0.05)
rd.stop()
print("  ", rd.lines)
check(any(l.startswith("PASS burst_sub") for l in rd.lines), "60000 messages received in order, filtered topics absent")
pub.stop()

ctx.term()
print()
if failures:
    print("FAILED:", failures)
    sys.exit(1)
print("ALL INTEROP TESTS PASSED")

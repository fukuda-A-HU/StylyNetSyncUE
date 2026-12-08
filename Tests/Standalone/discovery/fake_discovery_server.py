#!/usr/bin/env python3
"""Fake discovery server (UDP + TCP) answering with a configurable payload.

Usage: fake_discovery_server.py PORT PAYLOAD [SWITCH_AFTER_REQUESTS GOOD_PAYLOAD]
After SWITCH_AFTER_REQUESTS answered requests (UDP and TCP combined) it answers GOOD_PAYLOAD.
Prints READY once both sockets are bound. Runs until killed.
"""
import socket
import sys
import threading

port = int(sys.argv[1])
payload = sys.argv[2]
switch_after = int(sys.argv[3]) if len(sys.argv) > 3 else None
good = sys.argv[4] if len(sys.argv) > 4 else None
count = 0
lock = threading.Lock()
ready = threading.Event()


def current():
    global count
    with lock:
        count += 1
        if switch_after is not None and count > switch_after:
            return good
        return payload


def udp():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("", port))
    while True:
        data, addr = s.recvfrom(1024)
        if data.decode() == "STYLY-NETSYNC-DISCOVER":
            s.sendto(current().encode(), addr)


def tcp():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("", port))
    s.listen(16)
    ready.set()
    while True:
        c, _ = s.accept()
        try:
            c.settimeout(2.0)
            if c.recv(1024).decode().strip() == "STYLY-NETSYNC-DISCOVER":
                c.sendall((current() + "\n").encode())
        except Exception:
            pass
        finally:
            c.close()


threading.Thread(target=udp, daemon=True).start()
threading.Thread(target=tcp, daemon=True).start()
ready.wait()
print("READY", flush=True)
threading.Event().wait()

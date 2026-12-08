#!/usr/bin/env python3
"""Runs the real STYLY server (styly-netsync-server) and connects the C++ ZmtpSocket to it.

Usage: run_server_probe.py <path-to-zmtp_interop_client> <path-to-styly-netsync-server-executable>
The HELLO message bytes are produced by the server package's own serializer.
"""
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import time
import uuid

CLIENT, SERVER = sys.argv[1], sys.argv[2]
CONTROL, TRANSFORM, PUB, DISCOVERY, REST = 26555, 26557, 26556, 26999, 26800
ROOM = "zmtp_probe_room"

from styly_netsync.binary_serializer import serialize_client_hello  # noqa: E402

hello_hex = serialize_client_hello(str(uuid.uuid4())).hex()
print("HELLO bytes:", hello_hex)

log = tempfile.NamedTemporaryFile("w+", suffix=".log", delete=False)
server = subprocess.Popen(
    [SERVER, "--control-port", str(CONTROL), "--transform-port", str(TRANSFORM), "--pub-port", str(PUB),
     "--server-discovery-port", str(DISCOVERY), "--rest-api-port", str(REST)],
    stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
ok = False
try:
    end = time.time() + 15
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", CONTROL), 0.2).close()
            break
        except OSError:
            time.sleep(0.2)
    else:
        raise SystemExit("server did not start")
    time.sleep(0.5)

    for label, hexarg in (("HELLO exchange", hello_hex), ("connect only", "")):
        p = subprocess.run([CLIENT, "server_probe", str(CONTROL), str(TRANSFORM), str(PUB), ROOM, hexarg],
                           capture_output=True, text=True, timeout=30)
        print("--", label)
        print(p.stdout.strip())
        print(p.stderr.strip())
        if p.returncode != 0:
            raise SystemExit("probe failed: " + label)
    ok = True
finally:
    try:
        os.killpg(server.pid, signal.SIGINT)
        server.wait(10)
    except Exception:
        os.killpg(server.pid, signal.SIGKILL)
    log.flush()
    text = open(log.name, errors="replace").read()
    print("---- server log (last 40 lines) ----")
    print("\n".join(text.splitlines()[-40:]))
    bad = [l for l in text.splitlines() if re.search(r"\| (ERROR|CRITICAL) |Traceback", l)]
    print("---- server error lines:", len(bad))
    for l in bad:
        print(l)
    os.unlink(log.name)

if not ok or bad:
    sys.exit(1)
print("SERVER PROBE PASSED")

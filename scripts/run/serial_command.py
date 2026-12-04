# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""Drive nemoOS's serial console for an unattended suite run.

Holds the connection open for the whole run: closing it after sending left
QEMU's chardev half-way through echoing the command, which looked like a boot
hang and was not one.

  serial_command.py <socket> <logfile> <command> <budget-seconds> [stop-marker]

With a stop-marker, the run also ends as soon as that string appears in the
output. The intended use is a guest-work marker rather than a clock: a full
suite run is bounded by kirk's own 3600-second timeout and takes an hour,
while "parked: ... total=1000000" arrives in about four minutes and covers
~100 tests. An hour
per data point is the wrong iteration loop for a question that a comparable
four-minute answer settles.
"""
import os
import re
import socket
import sys
import time

sock_path, log_path, cmd, budget = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])
stop_marker = sys.argv[5].encode() if len(sys.argv) > 5 and sys.argv[5] else None
for _ in range(120):
    if os.path.exists(sock_path):
        break
    time.sleep(0.5)
# QEMU creates the socket before it listens on it, so the first connect can be
# refused; try again until it is not.
for _ in range(120):
    s = socket.socket(socket.AF_UNIX)
    try:
        s.connect(sock_path)
        break
    except ConnectionRefusedError:
        s.close()
        time.sleep(0.5)
else:
    sys.exit("serial_command: %s does not accept connections" % sock_path)
s.settimeout(1.0)
log = open(log_path, "ab", buffering=0)
buf = b""


def pump():
    global buf
    try:
        while True:
            d = s.recv(65536)
            if not d:
                return False
            log.write(d)
            buf += d
    except socket.timeout:
        pass
    except Exception:
        return False
    return True


t0 = time.time()
sent = False
sent_at = 0.0
sent_len = 0
last = 0.0
while time.time() - t0 < budget:
    if not pump():
        print("SERIAL CLOSED", flush=True)
        break
    if not sent and b"nemoOS-user#" in buf:
        time.sleep(2.0)
        # One character at a time: the console echoes, and a burst write has
        # been observed to lose the tail of the line.
        for ch in cmd + "\n":
            s.sendall(ch.encode())
            time.sleep(0.01)
        sent = True
        sent_at = time.time()
        sent_len = len(buf)
        print("command sent at t=%.0fs" % (sent_at - t0), flush=True)
    # At the start of a line, and not in the command's own echo. The console
    # wraps the echoed line, and for one pattern the wrap fell immediately
    # before ZZDONE -- so the marker matched the echo and the run ended one
    # second after it started.
    if sent and time.time() - sent_at > 5.0:
        tail = buf[sent_len:]
        if b"ZZ63DONE" in tail:
            print("SUITE DONE at t=%.0fs" % (time.time() - t0), flush=True)
            break
    # A panicked guest prints nothing more: a run once waited out three hours
    # of its budget after "Kernel panic - not syncing".
    if b"---[ end Kernel panic" in buf:
        print("KERNEL PANIC at t=%.0fs" % (time.time() - t0), flush=True)
        break
    if stop_marker and stop_marker in buf:
        print("STOP MARKER %r at t=%.0fs" % (stop_marker.decode(), time.time() - t0),
              flush=True)
        break
    now = time.time()
    if now - last > 60:
        last = now
        reach = len(set(re.findall(rb"(?m)^([a-z_0-9]+):", buf)))
        print("t=%.0fs bytes=%d reach~%d restarts=%d"
              % (now - t0, len(buf), reach, buf.count(b"NEMO-RESTART")), flush=True)
print("done", flush=True)

# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""Types commands at a guest's serial console and records what comes back.

  console_script.py <logfile> <budget-seconds> <commands-file> -- <command...>

Starts the command (a QEMU, or a script that starts one) on its own process
group, waits for the prompt nemoOS's test images print, types each line of the
commands file and waits for the prompt again. A command line that begins with
poweroff or reboot is the last: the run then waits for QEMU to exit. The exit
status is 0 only if every prompt came and QEMU exited, and the whole group is
killed on the way out so that no QEMU is left behind.
"""
import os
import signal
import subprocess
import sys
import threading
import time

PROMPT = b"nemoOS-user# "
log_path, budget, commands_path = sys.argv[1], float(sys.argv[2]), sys.argv[3]
command = sys.argv[sys.argv.index("--") + 1:]
commands = [line for line in open(commands_path).read().split("\n") if line]

process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, start_new_session=True)
output = bytearray()
log = open(log_path, "wb", buffering=0)


def pump():
    while True:
        chunk = os.read(process.stdout.fileno(), 65536)
        if not chunk:
            return
        output.extend(chunk)
        log.write(chunk)


threading.Thread(target=pump, daemon=True).start()
deadline = time.time() + budget


# Seconds of silence after which an empty line asks the shell for a prompt
# again. Another core's console write (the kernel reports from any core) can
# land inside the prompt's text and leave it unrecognizable; the shell is not
# stuck, and a new prompt is all the driver is waiting for.
NUDGE = 20.0


# The prompt that follows `mark`, a position in the output: the one printed
# for the command typed since, or for an empty line sent when it was garbled.
def wait_for_prompt(mark):
    nudge_at = time.time() + NUDGE
    while time.time() < deadline and process.poll() is None:
        if PROMPT in bytes(output[mark:]):
            return True
        if time.time() >= nudge_at:
            process.stdin.write(b"\n")
            process.stdin.flush()
            nudge_at = time.time() + NUDGE
        time.sleep(0.5)
    return False


ok = wait_for_prompt(0)
print("first prompt:", ok, flush=True)
last = False
for line in commands if ok else []:
    mark = len(output)
    process.stdin.write((line + "\n").encode())
    process.stdin.flush()
    if line.startswith(("poweroff", "reboot")):
        last = True
        break
    if not wait_for_prompt(mark):
        print("no prompt after:", line, flush=True)
        ok = False
        break

while process.poll() is None and time.time() < deadline:
    time.sleep(1)
exited = process.poll() is not None
print("qemu exited:", exited, flush=True)
try:
    os.killpg(process.pid, signal.SIGKILL)
except ProcessLookupError:
    pass
sys.exit(0 if ok and exited and (last or not commands) else 1)

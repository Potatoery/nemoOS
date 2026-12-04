#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""How often a kernel leaves the HVF guest, per operation, and where.

  tools/bench/host/hvf_vm_exits.py <kernel image> <op> <n> <out.tsv>

Boots the kernel under QEMU with HVF, runs tools/bench/guest/ktrace_guest.py
<op> <n> pinned to CPU 1, and keeps QEMU's hvf_* trace events on (through
QMP) only while the operation repeats. Every traced exit of every vCPU is
counted, by the device page or system register it was for. A VM exit
costs the guest far more than the instruction that caused it, so this is
where a kernel's time goes that an instruction count does not show.
Writes "<event>\t<device page or register>\t<events per op>".

The initramfs is staged for this run alone (bench_initramfs.py).
"""
import atexit, collections, json, os, re, shutil, signal, socket, subprocess, sys, tempfile, time
import bench_initramfs

image, op, n, out = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
work = tempfile.mkdtemp(prefix="hvfexit-")
initrd = bench_initramfs.stage(root, work)
ser, qmp, log = (os.path.join(work, x) for x in ("serial.sock", "qmp.sock", "trace.log"))

qemu = subprocess.Popen([
    "qemu-system-aarch64", "-machine", "virt,accel=hvf", "-cpu", "host", "-m", "2048M", "-smp", "4",
    "-display", "none", "-monitor", "none", "-D", log,
    "-chardev", f"socket,id=ser0,path={ser},server=on,wait=off", "-serial", "chardev:ser0",
    "-qmp", f"unix:{qmp},server=on,wait=off",
    "-kernel", image, "-initrd", initrd,
    "-append", "rdinit=/init mitigations=off nokaslr"],
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

# The run's directory holds a staged initramfs, a quarter of a gigabyte: gone
# however the run ends, a kill too (tcg_instruction_trace.py does the same).
def cleanup():
    if qemu.poll() is None: qemu.kill()
    shutil.rmtree(work, ignore_errors=True)
atexit.register(cleanup)
signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))

def connect(path):
    for _ in range(100):
        try:
            s = socket.socket(socket.AF_UNIX); s.connect(path); return s
        except OSError:
            time.sleep(0.1)
    raise SystemExit(f"cannot connect {path}")

s = connect(ser); s.settimeout(1.0)
q = connect(qmp); qf = q.makefile("rw")
def qcmd(cmd, **args):
    qf.write(json.dumps({"execute": cmd, "arguments": args} if args else {"execute": cmd}) + "\n"); qf.flush()
    while True:
        r = json.loads(qf.readline())
        if "return" in r or "error" in r:
            return r
qf.readline(); qcmd("qmp_capabilities")
def hmp(line):
    return qcmd("human-monitor-command", **{"command-line": line})

buf = b""
def wait_for(token, limit):
    global buf
    end = time.time() + limit
    while time.time() < end:
        try:
            d = s.recv(65536)
            if d: buf += d
        except socket.timeout:
            pass
        if token in buf:
            buf = buf[buf.index(token) + len(token):]
            return
    raise SystemExit(f"timeout waiting for {token!r}")

wait_for(b"nemoOS-user#", 600)
time.sleep(2)
for ch in f"python3 /guest/ktrace_guest.py {op} {n}\n":
    s.sendall(ch.encode()); time.sleep(0.01)
wait_for(b"KT-GO", 600)
hmp("log trace:hvf_*")
t0 = time.time()
s.sendall(b"\n")
wait_for(b"KT-STOP", 3600)
hmp("log none")
secs = time.time() - t0
qcmd("quit"); qemu.wait()

# This QEMU traces the exits it handles itself: MMIO (hvf_data_abort, by
# device page), trapped system registers (hvf_sysreg_*, by register) and
# HVCs/SMCs (hvf_psci_call); and its kicks of a vCPU thread
# (hvf_kick_vcpu_thread), which an interrupt for a running or waiting vCPU
# takes. WFI and the virtual timer are not traced.
pat = re.compile(rb"^(hvf_\w+) (.*)$")
by = collections.Counter()
with open(log, "rb") as f:
    for line in f:
        m = pat.match(line)
        if not m: continue
        ev, rest = m.group(1).decode(), m.group(2).decode(errors="replace")
        if ev == "hvf_data_abort":
            pa = int(re.search(r"pa=0x([0-9a-f]+)", rest).group(1), 16)
            w = re.search(r"iswrite=(\d)", rest).group(1)
            key = f"pa={pa & ~0xfff:#x} {'write' if w == '1' else 'read'}"
        elif ev.startswith("hvf_sysreg"):
            key = re.search(r"\(op0=.*?op2=\d+", rest).group(0) + ")"
        elif ev == "hvf_kick_vcpu_thread":
            key = rest.split()[0]
        else:
            key = rest[:60]
        by[(ev, key)] += 1
total = sum(by.values())
with open(out, "w") as o:
    o.write(f"#total\t\t{total / n:.5f}\n#events\t\t{total}\n#seconds\t\t{secs:.3f}\n")
    for (ev, key), c in by.most_common():
        o.write(f"{ev}\t{key}\t{c / n:.5f}\n")
print(f"{op}: {total / n:.4f} traced exits per op ({total} in {secs:.2f} s) -> {out}")
os.remove(log)

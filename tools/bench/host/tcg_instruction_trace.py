#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""Where a kernel's instructions go, per operation, by function.

  tools/bench/host/tcg_instruction_trace.py <kernel image> <elf with symbols> <op> <n> <out.tsv>

Boots the kernel under QEMU TCG with -icount (exact instruction counts) and
TB chaining off, runs tools/bench/guest/ktrace_guest.py <op> <n> pinned to
CPU 1, and keeps QEMU's execution log on (through QMP) only while the
operation repeats. Each kernel translation block executed on CPU 1 is
counted with its length -- as QEMU translated it (in_asm), which also ends a
block at a system register write; from the ELF's disassembly, to the first
branch, for a block the log does not show -- and attributed to its function.
Writes "<symbol>\t<instructions per op>" for the kernel's text.

The initramfs is staged for this run alone (bench_initramfs.py). A native
kernel is booted with nokaslr, so its addresses are its vmlinux's.
KTRACE_ICOUNT=0 runs without -icount: the counts come from the execution
log either way, and timing-dependent paths (idle) then follow the host.
KTRACE_GO_LIMIT=<s> bounds the wait for the warm-up; past it, every vCPU's
registers go to <out>.stall.
"""
import atexit, bisect, collections, json, os, re, shutil, signal, socket, subprocess, sys, tempfile, time
import bench_initramfs

image, elf, op, n, out = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5]
root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
work = tempfile.mkdtemp(prefix="ktrace-")
ser, qmp, log = (os.path.join(work, x) for x in ("serial.sock", "qmp.sock", "exec.log"))
initrd = bench_initramfs.stage(root, work)

qemu = subprocess.Popen([
    "qemu-system-aarch64", "-machine", "virt", "-cpu", "cortex-a72", "-m", "2048M", "-smp", "4",
    "-display", "none", "-monitor", "none",
    *(["-icount", "shift=0"] if os.environ.get("KTRACE_ICOUNT", "1") != "0" else []),
    "-d", "nochain,in_asm", "-D", log,
    "-chardev", f"socket,id=ser0,path={ser},server=on,wait=off", "-serial", "chardev:ser0",
    "-qmp", f"unix:{qmp},server=on,wait=off",
    "-kernel", image, "-initrd", initrd,
    *(["-drive", f"file={os.environ['HVF_DRIVE']},if=virtio,format=raw"] if os.environ.get("HVF_DRIVE") else []),
    "-append", "rdinit=/init mitigations=off rodata=noalias nokaslr"],
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

# The run's directory holds a staged initramfs and the execution log, about
# a quarter of a gigabyte or far more: gone however the run ends, a kill too.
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
    with open(out + ".stall", "w") as o:
        o.write(buf[-2000:].decode(errors="replace") + "\n")
        for rep in range(3):
            o.write(f"=== {rep}\n" + hmp("info registers -a").get("return", ""))
            time.sleep(2)
    qcmd("quit")
    raise SystemExit(f"timeout waiting for {token!r}; registers in {out}.stall")

wait_for(b"nemoOS-user#", 3600)
time.sleep(2)
for ch in f"python3 /guest/ktrace_guest.py {op} {n}\n":
    s.sendall(ch.encode()); time.sleep(0.01)
wait_for(b"KT-GO", int(os.environ.get("KTRACE_GO_LIMIT", "3600")))
hmp("log nochain,in_asm,exec")
s.sendall(b"\n")
wait_for(b"KT-STOP", 36000)
hmp("log nochain,in_asm")
qcmd("quit"); qemu.wait()

# Symbols and block lengths from the ELF.
syms = []
for line in subprocess.run(["llvm-nm", "-n", "--defined-only", elf], capture_output=True,
                           text=True).stdout.splitlines():
    p = line.split()
    if len(p) >= 3 and p[1] in "tTwW":
        syms.append((int(p[0], 16), p[2]))
addrs = [a for a, _ in syms]
def sym(pc):
    i = bisect.bisect_right(addrs, pc) - 1
    return (syms[i][1], syms[i][0], syms[i + 1][0] if i + 1 < len(syms) else syms[i][0] + 4096) if i >= 0 else ("?", pc, pc + 4)
BRANCH = re.compile(r"^\s*(b|bl|br|blr|ret|retaa|retab|eret|cbz|cbnz|tbz|tbnz|svc|hvc|smc|brk|braa|brab|blraa|blrab|b\.\w+)\b")
insns = {}
def disasm(name, start, stop):
    if name in insns: return insns[name]
    d = subprocess.run(["llvm-objdump", "-d", "--no-show-raw-insn", f"--start-address={start}",
                        f"--stop-address={stop}", elf], capture_output=True, text=True).stdout
    lst = []
    for line in d.splitlines():
        m = re.match(r"^\s*([0-9a-f]+):\s+(\S.*)$", line)
        if m: lst.append((int(m.group(1), 16), m.group(2)))
    insns[name] = lst
    return lst
def tb_len(pc):
    name, start, stop = sym(pc)
    lst = disasm(name, start, stop)
    k = 0
    for a, text in lst:
        if a < pc: continue
        k += 1
        if BRANCH.match(text) or k >= 512: break
    return max(k, 1)

counts = collections.Counter()
# KTRACE_CALLERS=sym1,...: where each entry to those functions came from,
# the block executed just before it on CPU 1.
watch = set(filter(None, os.environ.get("KTRACE_CALLERS", "").split(",")))
starts = {a: name for a, name in syms if name in watch}
came = collections.defaultdict(collections.Counter)
pat = re.compile(rb"^Trace (\d+): 0x[0-9a-f]+ \[[0-9a-f]+/([0-9a-f]+)/")
insn = re.compile(rb"^0x([0-9a-f]+):")
tb_size = {}
prev = 0
tb_at, tb_n = None, 0
with open(log, "rb") as f:
    for line in f:
        if line.startswith(b"IN:"):
            tb_at, tb_n = None, 0
            continue
        mi = insn.match(line)
        if mi:
            if tb_at is None: tb_at = int(mi.group(1), 16)
            tb_n += 1
            continue
        if tb_at is not None:
            tb_size.setdefault(tb_at, tb_n)
            tb_at = None
        m = pat.match(line)
        if m and m.group(1) == b"1":
            pc = int(m.group(2), 16)
            if pc in starts and prev:
                came[starts[pc]][prev] += 1
            prev = pc
            if pc >= 0xffff000000000000:
                counts[pc] += 1
per = collections.Counter()
lens = {}
for pc, c in counts.items():
    if pc not in lens: lens[pc] = tb_size.get(pc) or tb_len(pc)
    per[sym(pc)[0]] += c * lens[pc]
total = sum(per.values())
with open(out, "w") as o:
    o.write(f"#total\t{total / n:.1f}\n")
    for name, v in per.most_common():
        o.write(f"{name}\t{v / n:.2f}\n")
# KTRACE_PCS=sym1,sym2: the blocks executed in those functions, by count.
for name in filter(None, os.environ.get("KTRACE_PCS", "").split(",")):
    with open(out + "." + name, "w") as o:
        for pc, c in sorted(counts.items()):
            if sym(pc)[0] == name:
                o.write(f"{pc:x}\t{c / n:.2f}\t{lens[pc]}\n")
# KTRACE_ALL=1: every kernel block executed on CPU 1, by count.
if os.environ.get("KTRACE_ALL"):
    with open(out + ".all", "w") as o:
        for pc, c in sorted(counts.items()):
            o.write(f"{pc:x}\t{c / n:.2f}\t{lens[pc]}\n")
for name, c in came.items():
    by = collections.Counter()
    for pc, k in c.items():
        by[f"{sym(pc)[0]}+{pc - sym(pc)[1]:#x}"] += k
    with open(out + ".callers." + name, "w") as o:
        for where, k in by.most_common():
            o.write(f"{where}\t{k / n:.2f}\n")
print(f"{op}: {total / n:.0f} kernel instructions per op on CPU 1 -> {out}")

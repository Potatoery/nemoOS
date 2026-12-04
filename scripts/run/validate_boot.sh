#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Boots build/nemoOS_qemu.bin with the Alpine initramfs under QEMU virt and
# checks that it reaches the shell prompt without a kernel failure message
# (`make validate-qemu`; NEMO_QEMU_SKIP_BUILD=1 skips the build first). With
# NEMO_QEMU_COMMAND it then types that command at the prompt and requires an
# exit status of 0 and NEMO_QEMU_EXPECT in its output. The verdict is in
# build/qemu-validation.json and the console log in build/qemu-validation.log.
#
#   NEMO_QEMU_TIMEOUT   seconds to wait for the prompt, and for the command (120)
#   NEMO_QEMU_MEMORY    guest memory (2048M)
#   NEMO_QEMU_CORES     guest cores (4)
#
#===----------------------------------------------------------------------===#
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="$ROOT_DIR/build"
LOG_FILE="${NEMO_QEMU_LOG:-$BUILD_DIR/qemu-validation.log}"
RESULT_FILE="${NEMO_QEMU_RESULT:-$BUILD_DIR/qemu-validation.json}"
SERIAL_SOCKET="$BUILD_DIR/qemu-validation.sock"
# 120 s against about 7 s to the shell prompt (3 cold boots on an M4, 2026-12-02):
# the margin is for slower hosts and CI. Earlier figures of 54 s were measured on
# an older image; a genuine failure costs this whole wait.
TIMEOUT="${NEMO_QEMU_TIMEOUT:-120}"
COMMAND="${NEMO_QEMU_COMMAND:-}"
EXPECT="${NEMO_QEMU_EXPECT:-nemoOS-user#}"
BOOT_EXPECT="${NEMO_QEMU_BOOT_EXPECT:-nemoOS-user#}"
QEMU="${QEMU:-qemu-system-aarch64}"
QEMU_PID=""

cleanup() {
    if [[ -n "$QEMU_PID" ]] && kill -0 "$QEMU_PID" 2>/dev/null; then
        kill "$QEMU_PID"
        wait "$QEMU_PID" 2>/dev/null || true
    fi
    rm -f "$SERIAL_SOCKET"
}
trap cleanup EXIT INT TERM

if [[ "${NEMO_QEMU_SKIP_BUILD:-0}" != 1 ]]; then
    make -C "$ROOT_DIR" -s build-qemu
fi

test -s "$BUILD_DIR/nemoOS_qemu.bin"
test -s "$BUILD_DIR/initramfs.cpio.gz"
mkdir -p "$BUILD_DIR"
rm -f "$LOG_FILE" "$RESULT_FILE" "$SERIAL_SOCKET"

"$QEMU" \
    -machine virt \
    -cpu cortex-a57 \
    -m "${NEMO_QEMU_MEMORY:-2048M}" \
    -smp "${NEMO_QEMU_CORES:-4}" \
    -display none \
    -monitor none \
    -chardev "socket,id=char0,path=$SERIAL_SOCKET,server=on,wait=off,logfile=$LOG_FILE" \
    -serial chardev:char0 \
    -nic user,model=virtio-net-pci \
    -kernel "$BUILD_DIR/nemoOS_qemu.bin" \
    -initrd "$BUILD_DIR/initramfs.cpio.gz" \
    -append "rdinit=/init mitigations=off rodata=noalias" &
QEMU_PID=$!

failure_pattern='NEMO-FATAL|Kernel panic|EXCEPTION-GUARD|process table exhausted|refcount_t:'
deadline=$((SECONDS + TIMEOUT))
status="timeout"
while (( SECONDS < deadline )); do
    if [[ -f "$LOG_FILE" ]] && grep -Eq "$failure_pattern" "$LOG_FILE"; then
        status="failure"
        break
    fi
    if [[ -f "$LOG_FILE" ]] && grep -Fq "$BOOT_EXPECT" "$LOG_FILE"; then
        status="passed"
        break
    fi
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
        status="qemu-exited"
        break
    fi
    sleep 1
done

if [[ "$status" == "passed" && -n "$COMMAND" ]]; then
    COMMAND_LOG_OFFSET=$(wc -c < "$LOG_FILE")
    python3 - "$SERIAL_SOCKET" "$COMMAND" <<'PY'
import socket
import sys
import time

command = sys.argv[2]
payload = (
    command
    + "; __nemo_rc=$?; "
    + "printf '\\nNEMO_COMMAND_STATUS:%d\\n' \"$__nemo_rc\"\n"
)
sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
sock.connect(sys.argv[1])
sock.sendall(payload.encode())
time.sleep(2)
sock.close()
PY
    deadline=$((SECONDS + TIMEOUT))
    status="timeout"
    while (( SECONDS < deadline )); do
        if grep -Eq "$failure_pattern" "$LOG_FILE"; then
            status="failure"
            break
        fi
        if tail -c "+$((COMMAND_LOG_OFFSET + 1))" "$LOG_FILE" |
            grep -Eq 'NEMO_COMMAND_STATUS:[1-9][0-9]*'; then
            status="command-failed"
            break
        fi
        if tail -c "+$((COMMAND_LOG_OFFSET + 1))" "$LOG_FILE" |
            grep -Fq 'NEMO_COMMAND_STATUS:0'; then
            if python3 - "$LOG_FILE" "$COMMAND_LOG_OFFSET" "$COMMAND" \
                "$EXPECT" <<'PY'
import pathlib
import sys

log = pathlib.Path(sys.argv[1]).read_bytes()[int(sys.argv[2]):]
command = sys.argv[3].encode()
expected = sys.argv[4].encode()
output = log.replace(command, b"", 1)
raise SystemExit(0 if expected in output else 1)
PY
            then
                status="passed"
            else
                status="output-missing"
            fi
            break
        fi
        sleep 1
    done
fi

python3 - "$RESULT_FILE" "$status" "$LOG_FILE" "$EXPECT" "$BOOT_EXPECT" \
    "${NEMO_QEMU_CORES:-4}" "${NEMO_QEMU_MEMORY:-2048M}" <<'PY'
import json
import pathlib
import sys

result = {
    "status": sys.argv[2],
    "log": sys.argv[3],
    "expected": sys.argv[4],
    "boot_expected": sys.argv[5],
    "cores": int(sys.argv[6]),
    "memory": sys.argv[7],
}
pathlib.Path(sys.argv[1]).write_text(json.dumps(result, indent=2) + "\n")
PY

[[ "$status" == "passed" ]]

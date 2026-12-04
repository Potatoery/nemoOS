# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""The initramfs the host-side tools boot: the rootfs with tools/bench added,
staged for one run alone (scripts/image/stage_initramfs_extras.sh, INITRAMFS_OUT).
build/initramfs.cpio.gz is restaged by every run_ltp_suite.sh, and one
running beside a tool would take the guest scripts out of it.
"""
import os, subprocess


def stage(root, work):
    initrd = os.path.join(work, "initramfs.cpio.gz")
    subprocess.run([os.path.join(root, "scripts/image/stage_initramfs_extras.sh")], check=True,
                   stdout=subprocess.DEVNULL,
                   env=dict(os.environ, INITRAMFS_EXTRA=os.path.join(root, "tools/bench"),
                            INITRAMFS_OUT=initrd))
    return initrd

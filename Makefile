#===----------------------------------------------------------------------===//
#
# This source file is part of the nemoOS open source project
#
# Copyright (c) 2026 Jeongcheol, Kim
# Licensed under the Apache License, Version 2.0
#
# See LICENSE for license information
# SPDX-License-Identifier: Apache-2.0
#
#===----------------------------------------------------------------------===//

# Swift 6.4 defaults to the swiftbuild engine, which runs compile commands from
# a different working directory than the native engine; this build is pinned to
# the native one.
SWIFT_BUILD  = swift build --build-system native
QEMU         = qemu-system-aarch64
TRIPLE       = aarch64-none-none-elf
LLVM_OBJCOPY = llvm-objcopy

# The Linux source tree nemoOS is built from; its .cps holds vmlinux.o.
NEMO_LINUX  ?= $(CURDIR)/linux
export NEMO_LINUX

# The Swift toolset: the compiler options and the link script (src/Support/linker.ld).
QEMU_TOOLSET    = swift-toolset.json

# The linker is the lld that links vmlinux.o's own build
# (scripts/kernel/build_cps_kernel.sh): vmlinux.o carries LLVM bitcode, and the
# Swift toolchain's older lld refuses a summary version it does not know.
# scripts/lib/platform.sh finds it, as the kernel scripts do.
LLD := $(shell bash -c 'source scripts/lib/platform.sh && nemo_find_lld >/dev/null 2>&1 && echo "$$LLD"')
LLD_FLAGS = $(if $(LLD),-Xswiftc -Xclang-linker -Xswiftc --ld-path=$(LLD))

QEMU_SWIFT      = BARE_METAL=1 $(SWIFT_BUILD) $(LLD_FLAGS) --triple $(TRIPLE) --toolset $(QEMU_TOOLSET) -c release
QEMU_BUILDROOT  = $(shell $(QEMU_SWIFT) --show-bin-path)

.PHONY: all build-qemu run-qemu validate-qemu clean

all: build-qemu

# 3.5. Complete Alpine userspace and LTP initramfs packaging
build/initramfs.cpio.gz: src/Support/alpine_init.c scripts/image/build_alpine_rootfs.sh
	./scripts/image/build_alpine_rootfs.sh

# 4. A board's image: $(1) its Swift build, $(2) that build's bin path,
# $(3) its kallsyms object, $(4) the flat image. kallsyms as link-vmlinux.sh
# does it: link with an empty table, then relink with the table of the last
# link until its size settles.
define nemo_image
	./scripts/kernel/gen_linux_offsets.sh
	$(LLVM_OBJCOPY) --set-section-alignment .bss=8 --set-section-alignment .init.text=8 $(NEMO_LINUX)/.cps/vmlinux.o
	mkdir -p build
	./scripts/kernel/gen_kallsyms.sh - $(3)
	rm -f "$(2)/nemoOS"
	$(1)
	for pass in 1 2 3; do \
	    prev=$$(wc -c < $(3)); \
	    ./scripts/kernel/gen_kallsyms.sh "$(2)/nemoOS" $(3) || exit 1; \
	    rm -f "$(2)/nemoOS"; \
	    $(1) || exit 1; \
	    [ "$$(wc -c < $(3))" = "$$prev" ] && break; \
	done
	$(LLVM_OBJCOPY) -O binary "$(2)/nemoOS" "$(4)"
endef

# QEMU virt.
build-qemu: build/initramfs.cpio.gz
	$(call nemo_image,$(QEMU_SWIFT),$(QEMU_BUILDROOT),build/kallsyms.o,build/nemoOS_qemu.bin)

# QEMU execution validation (mounts -smp 4 to enforce 4 concurrent virtual cores)
run-qemu: build-qemu
	    $(QEMU) -machine virt -cpu cortex-a57 -m 2048M -smp 4 -nographic -nic user,model=virtio-net-pci -kernel build/nemoOS_qemu.bin -initrd build/initramfs.cpio.gz -append "rdinit=/init mitigations=off" | tee log.log

validate-qemu: build-qemu
		NEMO_QEMU_SKIP_BUILD=1 ./scripts/run/validate_boot.sh

clean:
	@swift package clean
	rm -rf .build build

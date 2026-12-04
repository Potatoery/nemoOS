// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
#pragma once

// The one device nemoOS drives itself: its console UART. Linux finds everything
// else -- memory, the interrupt controller, the timers, how CPUs start -- in the
// device tree.
//
// The UART is reached through a high alias in TTBR1 (TTBR0 is the user's):
// one L1 slot of swapper_pg_dir (NEMO_HIGH_MMIO_L1_INDEX) maps the
// 1 GiB region holding the UART, as Device memory, at NEMO_HIGH_MMIO_BASE.
#define NEMO_MMIO_REGION_PHYS 0x00000000      // QEMU virt
#define NEMO_UART_PHYS        0x09000000      // PL011

// The slot is the linear map's last (VA_BITS 39: 256 slots from PAGE_OFFSET),
// which Linux fills with RAM only past 255 GiB. Slot 2 was the linear map of
// memstart + 2 GiB: a 3 GiB guest stopped in start_kernel.
#define NEMO_HIGH_MMIO_L1_INDEX 255
#define NEMO_HIGH_MMIO_BASE     0xFFFFFFBFC0000000  /* PAGE_OFFSET + 255 GiB */
#define NEMO_UART_BLOCK_PHYS    (NEMO_UART_PHYS & ~0x1FFFFF)
#define NEMO_UART_L2_INDEX      ((NEMO_UART_BLOCK_PHYS - NEMO_MMIO_REGION_PHYS) >> 21)
#define NEMO_HIGH_UART_ALIAS    (NEMO_HIGH_MMIO_BASE + NEMO_UART_PHYS - NEMO_MMIO_REGION_PHYS)

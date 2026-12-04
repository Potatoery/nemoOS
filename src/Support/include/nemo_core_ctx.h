// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// Layout of struct nemo_core_ctx (Support.h) and struct nemo_core
// (nemo_core.h) for the assembly that uses them (boot.S, slab_alloc_frame):
// the context is the first 128-byte line of a core's state, and its frame
// cache follows. Support.h and nemo_core.h check these against the structs.
#ifndef NEMO_CORE_CTX_H
#define NEMO_CORE_CTX_H
#define NEMO_CORE_CTX_SHIFT      7
#define NEMO_CORE_CTX_EL0_TASK   16
#define NEMO_CORE_CTX_EL0_SP     40
#define NEMO_CORE_CTX_BRIDGE_SP  48
#define NEMO_CORE_CTX_STACK_TOP  96
#define NEMO_CORE_FRAMES         128
#define NEMO_CORE_STACK_SIZE     16384
#endif

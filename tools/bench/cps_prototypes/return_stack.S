// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// return_stack: the CPS call tree of call_protocol.c by hand, with calls as `bl` and
// the parent's continuation the instruction after it, so a return can be
// predicted by the return-address stack. Frames are heap frames and the
// functions touch no stack: a frame that blocked could still be resumed by
// branching to the continuation it saved. Two variants differ only in how a
// frame returns: `ret` (predicted by the return-address stack) or `br x30`
// (an indirect branch, as a CPS return is today).
//
// Frame: +0 continuation of the caller, +8 parent, +16 depth, +24 acc,
// +32 yield_val. Frames come from a 64-entry LIFO cache (cpsras_cache).

// x3/x4/x5 scratch: count and array base.
.macro POP reg
    adrp    x3, _cpsras_count@PAGE
    ldr     w4, [x3, _cpsras_count@PAGEOFF]
    sub     w4, w4, #1
    str     w4, [x3, _cpsras_count@PAGEOFF]
    adrp    x3, _cpsras_cache@PAGE
    add     x3, x3, _cpsras_cache@PAGEOFF
    ldr     \reg, [x3, w4, uxtw #3]
.endm

.macro PUSH reg
    adrp    x3, _cpsras_count@PAGE
    ldr     w4, [x3, _cpsras_count@PAGEOFF]
    add     w5, w4, #1
    str     w5, [x3, _cpsras_count@PAGEOFF]
    adrp    x3, _cpsras_cache@PAGE
    add     x3, x3, _cpsras_cache@PAGEOFF
    str     \reg, [x3, w4, uxtw #3]
.endm

.macro CALL_CHILD name
    ldr     x1, [x0, #16]
    POP     x2
    str     x0, [x2, #8]
    sub     x1, x1, #1
    str     x1, [x2, #16]
    mov     x0, x2
    bl      \name
.endm

.macro NODE name, indirect
    .globl \name
    .p2align 4
\name:
    str     x30, [x0]
    ldr     x1, [x0, #16]
    cbz     x1, 3f
    str     xzr, [x0, #24]
    CALL_CHILD \name
    ldr     x1, [x0, #32]
    ldr     x2, [x0, #24]
    add     x2, x2, x1
    str     x2, [x0, #24]
    CALL_CHILD \name
    ldr     x1, [x0, #32]
    ldr     x2, [x0, #24]
    add     x2, x2, x1
    add     x2, x2, #1
    str     x2, [x0, #24]
    b       4f
3:  mov     x2, #1
    str     x2, [x0, #24]
4:  ldr     x1, [x0, #8]
    ldr     x2, [x0, #24]
    str     x2, [x1, #32]
    PUSH    x0
    ldr     x30, [x0]
    mov     x0, x1
.if \indirect
    br      x30
.else
    ret
.endif
.endm

    .text
    NODE _cpsras_ret, 0
    NODE _cpsras_br, 1

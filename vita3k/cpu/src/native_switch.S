// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

// Switching between Vita3K and guest code running natively (the 32-bit
// Switch build, see native_cpu.cpp). The guest's registers live in a
// NativeContext; the offsets below match native_cpu.h.
//
// native_cpu_enter(ctx) saves the host's callee-saved state, loads the guest
// state and branches to the guest pc. Guest code comes back through one of
// two entries, which save the guest state and return from native_cpu_enter:
//   native_import_entry  from an import veneer, r12 = where to resume
//   native_halt_entry    when a guest function returns to the halt address
// Both find the context through a libnx TLS slot (the host thread's TLS
// block is still in TPIDRURO; the guest's TLS pointer is in TPIDRURW).

    .syntax unified
    .arch armv8-a
    .fpu neon-fp-armv8
    .arm

    .equ CTX_R0,        0x00
    .equ CTX_R2,        0x08
    .equ CTX_SP,        0x34
    .equ CTX_LR,        0x38
    .equ CTX_PC,        0x3C
    .equ CTX_CPSR,      0x40
    .equ CTX_FPSCR,     0x44
    .equ CTX_TPIDRURW,  0x48
    .equ CTX_EXIT,      0x4C
    .equ CTX_D0,        0x50
    .equ CTX_HOST_SP,   0x150
    .equ CTX_HOST_FPSCR, 0x154
    .equ CTX_HOST_TPIDRURW, 0x158

    .equ EXIT_IMPORT,   1
    .equ EXIT_HALT,     2
    .equ EXIT_FAULT,    3

    .text

// uint32_t native_cpu_enter(NativeContext *ctx)
    .global native_cpu_enter
    .type native_cpu_enter, %function
    .balign 4
native_cpu_enter:
    push    {r4-r11, lr}
    vpush   {d8-d15}
    vmrs    r1, fpscr
    str     r1, [r0, #CTX_HOST_FPSCR]
    mrc     p15, 0, r1, c13, c0, 2
    str     r1, [r0, #CTX_HOST_TPIDRURW]
    str     sp, [r0, #CTX_HOST_SP]

    // Guest TLS pointer, FP state and registers.
    ldr     r1, [r0, #CTX_TPIDRURW]
    mcr     p15, 0, r1, c13, c0, 2
    ldr     r1, [r0, #CTX_FPSCR]
    vmsr    fpscr, r1
    add     r1, r0, #CTX_D0
    vldmia  r1!, {d0-d15}
    vldmia  r1, {d16-d31}

    // The branch target (Thumb bit from the saved T flag) goes in a scratch
    // word just below the guest stack: every register is the guest's by the
    // time of the branch.
    ldr     r1, [r0, #CTX_CPSR]
    ldr     r2, [r0, #CTX_PC]
    tst     r1, #0x20
    orrne   r2, r2, #1
    ldr     sp, [r0, #CTX_SP]
    str     r2, [sp, #-4]
    msr     APSR_nzcvqg, r1
    ldr     lr, [r0, #CTX_LR]
    ldm     r0, {r0-r12}
    ldr     pc, [sp, #-4]
    .size native_cpu_enter, . - native_cpu_enter

// From an import veneer (ARM), r12 = the address to resume at (the veneer's
// "mov pc, lr"; the import's NID is the word after it). r12 is free here: it
// is the intra-procedure-call scratch register, which every stub clobbers.
    .global native_import_entry
    .type native_import_entry, %function
    .balign 4
native_import_entry:
    push    {r0, r1}
    mrc     p15, 0, r0, c13, c0, 3
    ldr     r1, 1f
    ldr     r1, [r1]
    ldr     r0, [r0, r1]
    str     r12, [r0, #CTX_PC]
    add     r1, r0, #CTX_R2
    stmia   r1, {r2-r11}
    mov     r1, #0
    str     r1, [r0, #(CTX_R0 + 12 * 4)]
    pop     {r1, r2}
    str     r1, [r0, #CTX_R0]
    str     r2, [r0, #(CTX_R0 + 4)]
    mrs     r1, APSR
    bic     r1, r1, #0x20                // resumes in ARM state, at the veneer
    mov     r2, #EXIT_IMPORT
    b       native_save_and_exit
    .balign 4
1:  .word   native_cpu_tls_offset
    .size native_import_entry, . - native_import_entry

// From the halt address: a guest function returned to Vita3K. The pc is
// meaningless afterwards, so r12 is saved as it was.
    .global native_halt_entry
    .type native_halt_entry, %function
    .balign 4
native_halt_entry:
    push    {r0, r1}
    mrc     p15, 0, r0, c13, c0, 3
    ldr     r1, 2f
    ldr     r1, [r1]
    ldr     r0, [r0, r1]
    add     r1, r0, #CTX_R2
    stmia   r1, {r2-r12}
    pop     {r1, r2}
    str     r1, [r0, #CTX_R0]
    str     r2, [r0, #(CTX_R0 + 4)]
    mov     r1, #0
    str     r1, [r0, #CTX_PC]
    mrs     r1, APSR
    bic     r1, r1, #0x20
    mov     r2, #EXIT_HALT
    b       native_save_and_exit
    .balign 4
2:  .word   native_cpu_tls_offset
    .size native_halt_entry, . - native_halt_entry

// Where the exception handler (native_cpu.cpp) sends a guest thread that
// faulted: every register is still the guest's at the fault, except pc and
// the T flag (ARM state here). The fault itself is in the context already.
    .global native_fault_entry
    .type native_fault_entry, %function
    .balign 4
native_fault_entry:
    push    {r0, r1}
    mrc     p15, 0, r0, c13, c0, 3
    ldr     r1, 3f
    ldr     r1, [r1]
    ldr     r0, [r0, r1]
    add     r1, r0, #CTX_R2
    stmia   r1, {r2-r12}
    pop     {r1, r2}
    str     r1, [r0, #CTX_R0]
    str     r2, [r0, #(CTX_R0 + 4)]
    mrs     r1, APSR
    mov     r2, #EXIT_FAULT
    b       native_save_and_exit
    .balign 4
3:  .word   native_cpu_tls_offset
    .size native_fault_entry, . - native_fault_entry

// r0 = ctx, r1 = cpsr to record, r2 = exit reason; r0-r12 already saved.
    .type native_save_and_exit, %function
    .balign 4
native_save_and_exit:
    str     r1, [r0, #CTX_CPSR]
    str     sp, [r0, #CTX_SP]
    str     lr, [r0, #CTX_LR]
    str     r2, [r0, #CTX_EXIT]
    vmrs    r1, fpscr
    str     r1, [r0, #CTX_FPSCR]
    mrc     p15, 0, r1, c13, c0, 2
    str     r1, [r0, #CTX_TPIDRURW]
    add     r1, r0, #CTX_D0
    vstmia  r1!, {d0-d15}
    vstmia  r1, {d16-d31}

    // Back to the host.
    ldr     r1, [r0, #CTX_HOST_TPIDRURW]
    mcr     p15, 0, r1, c13, c0, 2
    ldr     r1, [r0, #CTX_HOST_FPSCR]
    vmsr    fpscr, r1
    ldr     sp, [r0, #CTX_HOST_SP]
    mov     r0, r2
    vpop    {d8-d15}
    pop     {r4-r11, pc}
    .size native_save_and_exit, . - native_save_and_exit

// Functions of SceGxm that some games call tens of thousands of times a
// frame. They are copied before the import veneer of the function
// (native_import_code); what they leave out, such as the errors, goes on into
// the veneer and Vita3K.
    .macro native_import name
    .global native_import_\name
    .balign 4
native_import_\name:
    .endm

    .macro native_import_end name
    .global native_import_\name\()_end
native_import_\name\()_end:
    .endm

    // Not for a LINEAR_STRIDED texture
    .macro check_texture slow
    cmp     r0, #0
    beq     \slow
    ldr     r3, [r0, #4]
    lsr     r3, r3, #29
    cmp     r3, #6
    beq     \slow
    .endm

    // Puts r1 into bits of the first control word
    .macro set_texture_bits first, count
    ldr     r3, [r0]
    bfi     r3, r1, #\first, #\count
    str     r3, [r0]
    mov     r0, #0
    bx      lr
    .endm

    // CLAMP goes with every type, every mode with SWIZZLED, and REPEAT with
    // all types but the cubes
    .macro set_addr_mode first
    cmp     r0, #0
    beq     2f
    cmp     r1, #2
    beq     1f
    ldr     r3, [r0, #4]
    lsrs    r3, r3, #29
    beq     1f
    cmp     r1, #0
    bne     2f
    cmp     r3, #2
    cmpne   r3, #7
    beq     2f
1:
    set_texture_bits \first, 3
2:
    .endm

    native_import sceGxmTextureGetType
    ldr     r0, [r0, #4]
    and     r0, r0, #0xE0000000
    bx      lr
    native_import_end sceGxmTextureGetType

    native_import sceGxmTextureSetMinFilter
    check_texture 1f
    set_texture_bits 10, 2
1:
    native_import_end sceGxmTextureSetMinFilter

    native_import sceGxmTextureSetMagFilter
    cmp     r0, #0
    beq     1f
    set_texture_bits 12, 2
1:
    native_import_end sceGxmTextureSetMagFilter

    native_import sceGxmTextureSetMipFilter
    check_texture 1f
    ldr     r3, [r0]
    cmp     r1, #0
    biceq   r3, r3, #0x200
    orrne   r3, r3, #0x200
    str     r3, [r0]
    mov     r0, #0
    bx      lr
1:
    native_import_end sceGxmTextureSetMipFilter

    native_import sceGxmTextureSetLodMin
    check_texture 1f
    ldr     r3, [r0, #8]
    lsr     r12, r1, #2
    bfi     r3, r12, #0, #2
    str     r3, [r0, #8]
    ldr     r3, [r0, #12]
    bfi     r3, r1, #26, #2
    str     r3, [r0, #12]
    mov     r0, #0
    bx      lr
1:
    native_import_end sceGxmTextureSetLodMin

    native_import sceGxmTextureSetLodBias
    check_texture 1f
    cmp     r1, #63
    bhi     1f
    set_texture_bits 21, 6
1:
    native_import_end sceGxmTextureSetLodBias

    native_import sceGxmTextureSetUAddrMode
    set_addr_mode 6
    native_import_end sceGxmTextureSetUAddrMode

    native_import sceGxmTextureSetVAddrMode
    set_addr_mode 3
    native_import_end sceGxmTextureSetVAddrMode

    // The fields of a SceGxmProgramParameter
    .equ PARAM_CATEGORY_TYPE, 4 // 4 bits each
    .equ PARAM_COMPONENTS, 5    // the low 4 bits
    .equ PARAM_ARRAY_SIZE, 8
    .equ PARAM_RESOURCE, 12

    native_import sceGxmProgramParameterGetArraySize
    ldr     r0, [r0, #PARAM_ARRAY_SIZE]
    bx      lr
    native_import_end sceGxmProgramParameterGetArraySize

    native_import sceGxmProgramParameterGetComponentCount
    ldrb    r0, [r0, #PARAM_COMPONENTS]
    and     r0, r0, #15
    bx      lr
    native_import_end sceGxmProgramParameterGetComponentCount

    // (buffer, parameter, first component, count, [sp] = floats)
    // Only for floats that follow each other: not for an array of float3,
    // whose elements take 16 bytes
    native_import sceGxmSetUniformDataF
    push    {r4-r7}
    ldr     r12, [sp, #16]
    cmp     r0, #0
    cmpne   r1, #0
    cmpne   r12, #0
    beq     9f
    ldrb    r4, [r1, #PARAM_CATEGORY_TYPE]
    cmp     r4, #1                       // UNIFORM, F32
    bne     9f
    ldrb    r4, [r1, #PARAM_COMPONENTS]
    and     r4, r4, #15
    sub     r6, r4, #1
    cmp     r6, #3
    bhi     9f                           // not 1 to 4
    ldr     r5, [r1, #PARAM_ARRAY_SIZE]
    cmp     r5, #1
    movls   r5, #1
    bls     1f
    cmp     r4, #3
    beq     9f
    cmp     r5, #0x10000
    bhi     9f                           // the product could be too big
1:
    mul     r6, r4, r5
    adds    r7, r2, r3
    bcs     9f
    cmp     r7, r6
    bhi     9f                           // past the end of the parameter
    ldr     r4, [r1, #PARAM_RESOURCE]
    add     r2, r2, r4
    add     r0, r0, r2, lsl #2
    pop     {r4-r7}
    subs    r3, r3, #4
    blo     3f
2:
    vld1.8  {d16-d17}, [r12]!
    subs    r3, r3, #4
    vst1.8  {d16-d17}, [r0]!
    bhs     2b
3:
    adds    r3, r3, #4
    beq     5f
4:
    ldr     r1, [r12], #4
    subs    r3, r3, #1
    str     r1, [r0], #4
    bne     4b
5:
    mov     r0, #0
    bx      lr
9:
    pop     {r4-r7}
    native_import_end sceGxmSetUniformDataF

    // Checked in SceGxm.cpp
    .equ CONTEXT_PRECOMPUTED_VERTEX_STATE, 976
    .equ CONTEXT_PRECOMPUTED_FRAGMENT_STATE, 980
    .equ PRECOMPUTED_VERTEX_STATE_UNIFORM_BUFFERS, 12

    native_import sceGxmSetPrecomputedVertexState
    str     r1, [r0, #CONTEXT_PRECOMPUTED_VERTEX_STATE]
    bx      lr
    native_import_end sceGxmSetPrecomputedVertexState

    native_import sceGxmSetPrecomputedFragmentState
    str     r1, [r0, #CONTEXT_PRECOMPUTED_FRAGMENT_STATE]
    bx      lr
    native_import_end sceGxmSetPrecomputedFragmentState

    native_import sceGxmPrecomputedVertexStateGetDefaultUniformBuffer
    ldr     r0, [r0, #PRECOMPUTED_VERTEX_STATE_UNIFORM_BUFFERS]
    ldr     r0, [r0]
    bx      lr
    native_import_end sceGxmPrecomputedVertexStateGetDefaultUniformBuffer

    // The state of a context: only a change goes on into Vita3K, which then
    // tells the renderer
    .equ CONTEXT_CULL_MODE, 120
    .equ CONTEXT_TWO_SIDED, 124
    .equ CONTEXT_STREAMS, 296
    .equ CONTEXT_FRONT_DEPTH_FUNC, 360
    .equ CONTEXT_BACK_DEPTH_FUNC, 364
    .equ CONTEXT_FRONT_DEPTH_WRITE, 368
    .equ CONTEXT_BACK_DEPTH_WRITE, 372
    .equ CONTEXT_FRONT_STENCIL, 376
    .equ CONTEXT_BACK_STENCIL, 396
    .equ CONTEXT_FRONT_POLYGON_MODE, 416
    .equ CONTEXT_BACK_POLYGON_MODE, 420
    .equ CONTEXT_FRONT_DEPTH_BIAS, 440
    .equ CONTEXT_BACK_DEPTH_BIAS, 448
    .equ CONTEXT_TEXTURES, 456
    .equ CONTEXT_VERTEX_TEXTURES_DIRTY, 1104
    .equ CONTEXT_FRAGMENT_TEXTURES_DIRTY, 1108
    .equ STENCIL_FUNC, 0
    .equ STENCIL_FAIL, 4
    .equ STENCIL_DEPTH_FAIL, 8
    .equ STENCIL_DEPTH_PASS, 12
    .equ STENCIL_COMPARE_MASK, 16
    .equ STENCIL_WRITE_MASK, 17
    .equ STENCIL_REF, 18

    .macro native_set_state name, offset
    native_import \name
    ldr     r12, [r0, #\offset]
    cmp     r12, r1
    bxeq    lr
    native_import_end \name
    .endm

    native_set_state sceGxmSetCullMode, CONTEXT_CULL_MODE
    native_set_state sceGxmSetTwoSidedEnable, CONTEXT_TWO_SIDED
    native_set_state sceGxmSetFrontDepthFunc, CONTEXT_FRONT_DEPTH_FUNC
    native_set_state sceGxmSetBackDepthFunc, CONTEXT_BACK_DEPTH_FUNC
    native_set_state sceGxmSetFrontDepthWriteEnable, CONTEXT_FRONT_DEPTH_WRITE
    native_set_state sceGxmSetBackDepthWriteEnable, CONTEXT_BACK_DEPTH_WRITE
    native_set_state sceGxmSetFrontPolygonMode, CONTEXT_FRONT_POLYGON_MODE
    native_set_state sceGxmSetBackPolygonMode, CONTEXT_BACK_POLYGON_MODE

    .macro native_set_depth_bias name, offset
    native_import \name
    ldr     r12, [r0, #\offset]
    cmp     r12, r1
    ldreq   r12, [r0, #(\offset + 4)]
    cmpeq   r12, r2
    bxeq    lr
    native_import_end \name
    .endm

    native_set_depth_bias sceGxmSetFrontDepthBias, CONTEXT_FRONT_DEPTH_BIAS
    native_set_depth_bias sceGxmSetBackDepthBias, CONTEXT_BACK_DEPTH_BIAS

    .macro native_set_stencil_ref name, offset
    native_import \name
    ldrb    r12, [r0, #(\offset + STENCIL_REF)]
    uxtb    r3, r1
    cmp     r12, r3
    bxeq    lr
    native_import_end \name
    .endm

    native_set_stencil_ref sceGxmSetFrontStencilRef, CONTEXT_FRONT_STENCIL
    native_set_stencil_ref sceGxmSetBackStencilRef, CONTEXT_BACK_STENCIL

    // (context, func, fail, depth fail, [sp] = depth pass, compare mask, write mask)
    .macro native_set_stencil_func name, offset
    native_import \name
    ldr     r12, [r0, #(\offset + STENCIL_FUNC)]
    cmp     r12, r1
    ldreq   r12, [r0, #(\offset + STENCIL_FAIL)]
    cmpeq   r12, r2
    ldreq   r12, [r0, #(\offset + STENCIL_DEPTH_FAIL)]
    cmpeq   r12, r3
    bne     1f
    // r3 is free now: it is what the context has
    ldr     r12, [r0, #(\offset + STENCIL_DEPTH_PASS)]
    ldr     r3, [sp]
    cmp     r12, r3
    ldrbeq  r12, [r0, #(\offset + STENCIL_COMPARE_MASK)]
    ldrbeq  r3, [sp, #4]
    cmpeq   r12, r3
    ldrbeq  r12, [r0, #(\offset + STENCIL_WRITE_MASK)]
    ldrbeq  r3, [sp, #8]
    cmpeq   r12, r3
    bxeq    lr
    ldr     r3, [r0, #(\offset + STENCIL_DEPTH_FAIL)]
1:
    native_import_end \name
    .endm

    native_set_stencil_func sceGxmSetFrontStencilFunc, CONTEXT_FRONT_STENCIL
    native_set_stencil_func sceGxmSetBackStencilFunc, CONTEXT_BACK_STENCIL

    native_import sceGxmSetVertexStream
    cmp     r0, #0
    cmpne   r2, #0
    beq     1f
    cmp     r1, #15
    bhi     1f
    add     r3, r0, r1, lsl #2
    str     r2, [r3, #CONTEXT_STREAMS]
    mov     r0, #0
    bx      lr
1:
    native_import_end sceGxmSetVertexStream

    .macro native_set_texture name, first, dirty
    native_import \name
    cmp     r0, #0
    cmpne   r2, #0
    beq     1f
    cmp     r1, #15
    bhi     1f
    vld1.32 {d16-d17}, [r2]
    add     r3, r0, r1, lsl #4
    add     r3, r3, #(CONTEXT_TEXTURES + \first * 16)
    vst1.32 {d16-d17}, [r3]
    mov     r12, #1
    ldr     r3, [r0, #\dirty]
    orr     r3, r3, r12, lsl r1
    str     r3, [r0, #\dirty]
    mov     r0, #0
    bx      lr
1:
    native_import_end \name
    .endm

    native_set_texture sceGxmSetFragmentTexture, 0, CONTEXT_FRAGMENT_TEXTURES_DIRTY
    native_set_texture sceGxmSetVertexTexture, 16, CONTEXT_VERTEX_TEXTURES_DIRTY

    // Thread TLS and lightweight mutexes (checked in SceLibKernel.cpp)
    .equ SCE_KERNEL_TLS_SIZE, 0x800
    .equ SCE_KERNEL_TLS_KEY_COUNT, 0x100
    .equ TLS_THREAD_ID_OFF, 4
    .equ TLS_LWMUTEX_NO_WAIT_OFF, 20
    .equ LWMUTEX_OWNER, 0
    .equ LWMUTEX_LOCK_COUNT, 8
    .equ LWMUTEX_ATTR, 12
    .equ LWMUTEX_UID, 16
    .equ LWMUTEX_SIZE, 32
    .equ LWMUTEX_ATTR_RECURSIVE, 2
    .equ GUEST_WINDOW_START, 0x80000000
    .equ GUEST_WINDOW_SIZE, 0x40000000

    native_import sceKernelGetThreadId
    mrc     p15, 0, r0, c13, c0, 2
    ldr     r0, [r0, #-(SCE_KERNEL_TLS_SIZE - TLS_THREAD_ID_OFF)]
    bx      lr
    native_import_end sceKernelGetThreadId

    native_import sceKernelGetTLSAddr
    cmp     r0, #SCE_KERNEL_TLS_KEY_COUNT
    bhs     1f
    mrc     p15, 0, r12, c13, c0, 2
    sub     r12, r12, #SCE_KERNEL_TLS_SIZE
    add     r0, r12, r0, lsl #2
    bx      lr
1:
    native_import_end sceKernelGetTLSAddr

    // Uncontended take (or recursive re-lock) of a lightweight mutex in its
    // work area; contention and errors fall through to Vita3K with r0-r2 intact.
    .macro native_lock_lw_mutex name, check_no_wait
    native_import \name
    tst     r0, #3
    bne     9f
    sub     r12, r0, #GUEST_WINDOW_START
    adds    r12, r12, #LWMUTEX_SIZE
    bcs     9f
    cmp     r12, #GUEST_WINDOW_SIZE
    bhi     9f
    mrc     p15, 0, r3, c13, c0, 2
    .if \check_no_wait
    ldr     r12, [r3, #-(SCE_KERNEL_TLS_SIZE - TLS_LWMUTEX_NO_WAIT_OFF)]
    cmp     r12, #0
    bne     9f
    .endif
    cmp     r1, #0
    ble     9f
    ldr     r12, [r0, #LWMUTEX_UID]
    cmp     r12, #0
    ble     9f
    cmp     r1, #1
    beq     0f
    ldr     r12, [r0, #LWMUTEX_ATTR]
    tst     r12, #LWMUTEX_ATTR_RECURSIVE
    beq     9f
0:
    ldr     r3, [r3, #-(SCE_KERNEL_TLS_SIZE - TLS_THREAD_ID_OFF)]
1:
    ldrex   r12, [r0]
    cmp     r12, #0
    bne     2f
    strex   r12, r3, [r0]
    cmp     r12, #0
    bne     1b
    dmb     ish
    str     r1, [r0, #LWMUTEX_LOCK_COUNT]
    dmb     ish
    mov     r0, #0
    bx      lr
2:
    clrex
    cmp     r12, r3
    bne     9f
    ldr     r12, [r0, #LWMUTEX_ATTR]
    tst     r12, #LWMUTEX_ATTR_RECURSIVE
    beq     9f
    ldr     r12, [r0, #LWMUTEX_LOCK_COUNT]
    adds    r12, r12, r1
    bvs     9f
    ble     9f
    str     r12, [r0, #LWMUTEX_LOCK_COUNT]
    mov     r0, #0
    bx      lr
9:
    native_import_end \name
    .endm

    native_lock_lw_mutex sceKernelLockLwMutex, 1
    native_lock_lw_mutex sceKernelTryLockLwMutex, 0

    // Uncontended unlock (or recursive count decrement) of a lightweight mutex;
    // waiters and errors fall through to Vita3K with r0-r1 intact.
    native_import sceKernelUnlockLwMutex
    tst     r0, #7
    bne     9f
    sub     r12, r0, #GUEST_WINDOW_START
    adds    r12, r12, #LWMUTEX_SIZE
    bcs     9f
    cmp     r12, #GUEST_WINDOW_SIZE
    bhi     9f
    cmp     r1, #0
    ble     9f
    ldr     r12, [r0, #LWMUTEX_UID]
    cmp     r12, #0
    ble     9f
    cmp     r1, #1
    beq     1f
    ldr     r12, [r0, #LWMUTEX_ATTR]
    tst     r12, #LWMUTEX_ATTR_RECURSIVE
    beq     9f
1:
    mrc     p15, 0, r3, c13, c0, 2
    ldr     r3, [r3, #-(SCE_KERNEL_TLS_SIZE - TLS_THREAD_ID_OFF)]
    ldr     r12, [r0, #LWMUTEX_OWNER]
    cmp     r12, r3
    bne     9f
    ldr     r12, [r0, #LWMUTEX_LOCK_COUNT]
    cmp     r1, r12
    bgt     9f
    subs    r2, r12, r1
    str     r2, [r0, #LWMUTEX_LOCK_COUNT]
    bne     4f
    dmb     ish
2:
    ldrexd  r2, r3, [r0]
    cmp     r3, #0
    bne     3f
    mov     r2, #0
    strexd  r12, r2, r3, [r0]
    cmp     r12, #0
    bne     2b
    dmb     ish
4:
    mov     r0, #0
    bx      lr
3:
    clrex
    str     r1, [r0, #LWMUTEX_LOCK_COUNT]
    dmb     ish
9:
    native_import_end sceKernelUnlockLwMutex

    .section .note.GNU-stack, "", %progbits

# thunk.s: first object of the window-freeze blob. fz_anchor is byte 0 of the blob (copied by the kext to caveStart).
#
# fz_apply_thunk_{r14,rbx} replace `cmpl $0x0, <recDirtyOff>(%reg)` at the apply site in ca_window_prep_ingestion_phase
# (via `jmp` + nops). Not a call boundary, so every register, the flags and the red zone of the host function are
# preserved. Right before `_fz_resume_jmp`, the kext writes the exact 8-byte replaced instruction (`cmpl $0, disp(%r14)`
# or 7-byte `cmpl $0, disp(%rbx)` + 1-byte `nop`) into `_fz_apply_orig_insn`, so zero registers are clobbered and flags
# feed the host's following `jcc` directly.

    .text
    .private_extern _fz_anchor
    .globl _fz_anchor
_fz_anchor:

    .globl _fz_apply_thunk_r14
    .p2align 4
_fz_apply_thunk_r14:
    leaq    -128(%rsp), %rsp            # skip the host red zone (does not modify flags)
    pushfq
    pushq   %rdi
    movq    %r14, %rdi                  # arg0 = backing record (%r14)
    jmp     L_fz_apply_common

    .globl _fz_apply_thunk_rbx
_fz_apply_thunk_rbx:
    leaq    -128(%rsp), %rsp            # skip the host red zone (does not modify flags)
    pushfq
    pushq   %rdi
    movq    %rbx, %rdi                  # arg0 = backing record (%rbx)

L_fz_apply_common:
    pushq   %rax
    pushq   %rcx
    pushq   %rdx
    pushq   %rsi
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    pushq   %rbx
    movq    %rsp, %rbx                  # rbx: callee-saved, keeps the pre-alignment rsp
    subq    $256, %rsp
    andq    $-16, %rsp
    movdqu  %xmm0, 0(%rsp)
    movdqu  %xmm1, 16(%rsp)
    movdqu  %xmm2, 32(%rsp)
    movdqu  %xmm3, 48(%rsp)
    movdqu  %xmm4, 64(%rsp)
    movdqu  %xmm5, 80(%rsp)
    movdqu  %xmm6, 96(%rsp)
    movdqu  %xmm7, 112(%rsp)
    movdqu  %xmm8, 128(%rsp)
    movdqu  %xmm9, 144(%rsp)
    movdqu  %xmm10, 160(%rsp)
    movdqu  %xmm11, 176(%rsp)
    movdqu  %xmm12, 192(%rsp)
    movdqu  %xmm13, 208(%rsp)
    movdqu  %xmm14, 224(%rsp)
    movdqu  %xmm15, 240(%rsp)
    callq   _fz_apply_rec               # %rdi already holds rec (%r14 or %rbx); %rsp is 16-byte aligned
    movdqu  0(%rsp), %xmm0
    movdqu  16(%rsp), %xmm1
    movdqu  32(%rsp), %xmm2
    movdqu  48(%rsp), %xmm3
    movdqu  64(%rsp), %xmm4
    movdqu  80(%rsp), %xmm5
    movdqu  96(%rsp), %xmm6
    movdqu  112(%rsp), %xmm7
    movdqu  128(%rsp), %xmm8
    movdqu  144(%rsp), %xmm9
    movdqu  160(%rsp), %xmm10
    movdqu  176(%rsp), %xmm11
    movdqu  192(%rsp), %xmm12
    movdqu  208(%rsp), %xmm13
    movdqu  224(%rsp), %xmm14
    movdqu  240(%rsp), %xmm15
    movq    %rbx, %rsp
    popq    %rbx
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rsi
    popq    %rdx
    popq    %rcx
    popq    %rax
    popq    %rdi
    popfq
    leaq    128(%rsp), %rsp             # restore %rsp (does not modify flags)
    .globl _fz_apply_orig_insn
_fz_apply_orig_insn:
    cmpl    $0x0, 0xc8(%r14)            # 8-byte placeholder rewritten by kext (cmpl $0, disp32(%r14) or disp32(%rbx)+nop)
    .globl _fz_resume_jmp
_fz_resume_jmp:
    .byte   0xE9, 0, 0, 0, 0            # jmp rel32 to applyResume, filled in by the kext

# Present-time thunks, reached by `callq` from CDDisplay::present_update (see ../ahead_patch.hpp). Both sites are
# 16-byte aligned call sites inside the host function body with no live caller-saved register, so these are plain
# SysV calls: realign by 8 for the inner call, return the present time in xmm0.

    .globl _fz_present374_thunk
_fz_present374_thunk:                   # +374: xmm0 = S
    subq    $8, %rsp
    movl    $374, %edi
    callq   _fz_present_target
    addq    $8, %rsp
    retq

    .globl _fz_present388_thunk
_fz_present388_thunk:                   # +388: r14 = CDDisplay this (callee-saved in present_update)
    subq    $8, %rsp
    movq    %r14, %rdi
    callq   _fz_present388
    addq    $8, %rsp
    retq

# fz_flat_thunk_{r14,rbx} replace `cmpq $-1, UseCAWindowLayerFlattening()::once(%rip)` (8 bytes, via `jmp` + 3 nops)
# at the flatten-decision convergence point in ca_window_prep_ingestion_phase. Some incoming paths arrive straight
# after a call in the host, so no caller-saved register is live here and a plain SysV call is safe; r14/rbx and rbp
# are callee-saved. Reads winSpillOff (FzConfig+0x18) and offFlatOnce (FzConfig+0x90) from _fz_config so one blob
# serves every macOS 26 build.

    .globl _fz_flat_thunk_r14
_fz_flat_thunk_r14:
    movq    %r14, %rdi                  # arg0 = backing record (%r14)
    jmp     L_fz_flat_common

    .globl _fz_flat_thunk_rbx
_fz_flat_thunk_rbx:
    movq    %rbx, %rdi                  # arg0 = backing record (%rbx)

L_fz_flat_common:
    movslq  _fz_config + 0x18(%rip), %rax   # winSpillOff (signed int32, e.g. -0x318 or -0x2f8)
    movq    (%rbp,%rax,1), %rsi             # arg1 = CGXWindow (spilled relative to %rbp)
    callq   _fz_force                       # %rsp is 16-byte aligned here (host function body)
    leaq    _fz_anchor(%rip), %rax          # runtime fz_anchor
    addq    _fz_config + 0x90(%rip), %rax   # + offFlatOnce -> &UseCAWindowLayerFlattening()::once
    cmpq    $-1, (%rax)                     # re-executed cmpq; its flags feed the host's jne
    .globl _fz_flat_resume_jmp
_fz_flat_resume_jmp:
    .byte   0xE9, 0, 0, 0, 0                # jmp flatResume, filled in by the kext

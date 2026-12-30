#if defined(__x86_64__)
// void pn_enter(const uint64_t regs[19]);
// Layout: 0:rax, 1:rcx, 2:rdx, 3:rbx, 4:rsp, 5:rbp, 6:rsi, 7:rdi,
//         8:r8, 9:r9, 10:r10, 11:r11(scratch), 12:r12, 13:r13, 14:r14, 15:r15,
//         16:rip, 17:selector_ptr (set to 1 = SYSCALL_DISPATCH_FILTER_BLOCK),
//         18:wow_fs_sel (if non-zero, loaded into %fs for 32-bit WOW64 TEB32)
    .text
    .global pn_enter
    .type pn_enter, %function
    .p2align 4
pn_enter:
    mov     %rdi, %r11
    mov     17*8(%r11), %rax
    test    %rax, %rax
    jz      1f
    movb    $1, (%rax)
1:
    mov     18*8(%r11), %rax
    test    %rax, %rax
    jz      2f
    mov     %ax, %fs
2:
    mov     4*8(%r11), %rsp
    mov     0*8(%r11), %rax
    mov     1*8(%r11), %rcx
    mov     2*8(%r11), %rdx
    mov     3*8(%r11), %rbx
    mov     5*8(%r11), %rbp
    mov     6*8(%r11), %rsi
    mov     7*8(%r11), %rdi
    mov     8*8(%r11), %r8
    mov     9*8(%r11), %r9
    mov     10*8(%r11), %r10
    mov     12*8(%r11), %r12
    mov     13*8(%r11), %r13
    mov     14*8(%r11), %r14
    mov     15*8(%r11), %r15
    jmp     *16*8(%r11)
    .size pn_enter, .-pn_enter

    .section .note.GNU-stack,"",@progbits
#else
// void pn_enter(const uint64_t regs[33]);  x0..x30, sp, pc
// Loads the Windows register state and jumps to it. x16 and x17 are intra-procedure
// scratch registers in the Windows ABI, so they carry no state into the new context.
    .text
    .global pn_enter
    .type pn_enter, %function
    .p2align 2
pn_enter:
    mov     x16, x0
    ldr     x17, [x16, #31*8]
    mov     sp, x17
    ldp     x0, x1, [x16, #0]
    ldp     x2, x3, [x16, #16]
    ldp     x4, x5, [x16, #32]
    ldp     x6, x7, [x16, #48]
    ldp     x8, x9, [x16, #64]
    ldp     x10, x11, [x16, #80]
    ldp     x12, x13, [x16, #96]
    ldr     x14, [x16, #112]
    ldr     x15, [x16, #120]
    ldp     x18, x19, [x16, #144]
    ldp     x20, x21, [x16, #160]
    ldp     x22, x23, [x16, #176]
    ldp     x24, x25, [x16, #192]
    ldp     x26, x27, [x16, #208]
    ldp     x28, x29, [x16, #224]
    ldr     x30, [x16, #240]
    ldr     x17, [x16, #256]
    br      x17
    .size pn_enter, .-pn_enter

    .section .note.GNU-stack,"",%progbits
#endif

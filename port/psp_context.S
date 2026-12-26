/* MIPS32 O32 cooperative thread context switch for Nitro OSThread on PSP Allegrex.
 * Fits cleanly inside DS OSContext (0x64 bytes):
 *   0x00: cpsr (PC_status)
 *   0x04: r[0] (arg0)
 *   0x08: r[1] (entry function for new thread)
 *   0x0C..0x33: s0..s7, s8(fp), gp (10 regs)
 *   0x38: sp
 *   0x3C: lr (thread exit handler)
 *   0x40: pcPlus4 (saved $ra / entry trampoline)
 *   0x48..0x5F: f20, f22, f24, f26, f28, f30 (callee-saved single-precision FPU regs)
 */
    .set noreorder
    .text

    .globl OS_SaveContext
    .type OS_SaveContext, @function
OS_SaveContext:
    la      $t0, PC_status
    lw      $t1, 0($t0)
    sw      $t1, 0x00($a0)
    sw      $s0, 0x0C($a0)
    sw      $s1, 0x10($a0)
    sw      $s2, 0x14($a0)
    sw      $s3, 0x18($a0)
    sw      $s4, 0x1C($a0)
    sw      $s5, 0x20($a0)
    sw      $s6, 0x24($a0)
    sw      $s7, 0x28($a0)
    sw      $fp, 0x2C($a0)
    sw      $gp, 0x30($a0)
    sw      $sp, 0x38($a0)
    sw      $ra, 0x40($a0)
    swc1    $f20, 0x48($a0)
    swc1    $f22, 0x4C($a0)
    swc1    $f24, 0x50($a0)
    swc1    $f26, 0x54($a0)
    swc1    $f28, 0x58($a0)
    swc1    $f30, 0x5C($a0)
    jr      $ra
    move    $v0, $zero
    .size OS_SaveContext, . - OS_SaveContext

    .globl OS_LoadContext
    .type OS_LoadContext, @function
OS_LoadContext:
    lw      $t1, 0x00($a0)
    la      $t0, PC_status
    sw      $t1, 0x00($t0)
    lw      $s0, 0x0C($a0)
    lw      $s1, 0x10($a0)
    lw      $s2, 0x14($a0)
    lw      $s3, 0x18($a0)
    lw      $s4, 0x1C($a0)
    lw      $s5, 0x20($a0)
    lw      $s6, 0x24($a0)
    lw      $s7, 0x28($a0)
    lw      $fp, 0x2C($a0)
    lw      $gp, 0x30($a0)
    lw      $sp, 0x38($a0)
    lw      $t9, 0x40($a0)
    lwc1    $f20, 0x48($a0)
    lwc1    $f22, 0x4C($a0)
    lwc1    $f24, 0x50($a0)
    lwc1    $f26, 0x54($a0)
    lwc1    $f28, 0x58($a0)
    lwc1    $f30, 0x5C($a0)
    /* Keep $a0 = context pointer (for PC_startThread), return 1 for OS_SaveContext resume */
    jr      $t9
    li      $v0, 1
    .size OS_LoadContext, . - OS_LoadContext

    /* Trampoline for newly created Nitro OSThreads:
     * OS_LoadContext jumps here with $a0 = OSContext*.
     * r[0] = arg, r[1] = entry(void*), lr = OS_ExitThread. */
    .globl PC_startThread
    .type PC_startThread, @function
PC_startThread:
    addiu   $sp, $sp, -32
    lw      $s0, 0x3C($a0)      /* exit function (OS_ExitThread) */
    lw      $t9, 0x08($a0)      /* entry function */
    lw      $a0, 0x04($a0)      /* thread arg */
    jalr    $t9
    nop
    /* Returned from thread entry: call OS_ExitThread */
    jalr    $s0
    nop
1:
    b       1b
    nop
    .size PC_startThread, . - PC_startThread

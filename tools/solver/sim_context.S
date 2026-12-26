# The game's threads, and the switch between the game and the program around it. OSContext as in port/psp_context.S, with the
# x32 registers that a function keeps at 8 to 0x37 (upstream's pc/game/Context.S).
    .text
    .globl OS_SaveContext
OS_SaveContext:
    movl PC_status(%rip), %eax
    movl %eax, (%edi)
    movq %rbx, 0x08(%edi)
    movq %rbp, 0x10(%edi)
    movq %r12, 0x18(%edi)
    movq %r13, 0x20(%edi)
    movq %r14, 0x28(%edi)
    movq %r15, 0x30(%edi)
    leaq 8(%rsp), %rax
    movl %eax, 0x38(%edi)
    movq (%rsp), %rax
    movl %eax, 0x40(%edi)
    xorl %eax, %eax
    ret

    .globl OS_LoadContext
OS_LoadContext:
    movl (%edi), %eax
    movl %eax, PC_status(%rip)
    movq 0x08(%edi), %rbx
    movq 0x10(%edi), %rbp
    movq 0x18(%edi), %r12
    movq 0x20(%edi), %r13
    movq 0x28(%edi), %r14
    movq 0x30(%edi), %r15
    movl 0x38(%edi), %eax
    movq %rax, %rsp
    movl 0x40(%edi), %ecx
    movl $1, %eax
    jmpq *%rcx

    .globl PC_startThread
PC_startThread:
    movl 0x3C(%edi), %eax
    pushq %rax
    movl 0x08(%edi), %ecx
    movl 0x04(%edi), %edi
    jmpq *%rcx

# sim_switch(u64 *keep_rsp_at, u64 rsp): both sides use this same code (solver.cpp calls it by its address).
    .globl sim_switch, sim_resume
sim_switch:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
sim_resume:                         # where a crash of the game goes on in the host
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    ret
    .section .note.GNU-stack,"",@progbits

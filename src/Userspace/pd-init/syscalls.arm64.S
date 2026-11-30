.section __TEXT,__text,regular,pure_instructions

.macro SYSCALL name, number
.globl _pd_sys_\name
_pd_sys_\name:
    mov x16, #(0x02000000 + \number)
    svc #0
    b.cs 1f
    ret
1:
    neg x0, x0
    ret
.endm

SYSCALL open,   5
SYSCALL close,  6
SYSCALL read,   3
SYSCALL write,  4
SYSCALL execve, 59
SYSCALL reboot, 55

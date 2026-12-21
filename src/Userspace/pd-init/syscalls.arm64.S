.section __TEXT,__text,regular,pure_instructions

.macro SYSCALL name, number
.globl _pd_sys_\name
_pd_sys_\name:
    movz x16, #\number
    movk x16, #0x0200, lsl #16
    svc #0x80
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

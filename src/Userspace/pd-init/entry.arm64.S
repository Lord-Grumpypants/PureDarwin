.section __TEXT,__text,regular,pure_instructions
.globl _pd_start
.extern _pd_init_main

_pd_start:
    mov x0, sp
    mov x9, sp
    and x9, x9, # -16
    mov sp, x9
    bl _pd_init_main

1:
    brk #0
    b 1b

.section __TEXT,__text,regular,pure_instructions
.globl _pd_start
.extern _pd_init_main

_pd_start:
    mov x0, sp
    and sp, sp, # -16
    bl _pd_init_main

1:
    brk #0
    b 1b

.section .text.init
.globl _start
_start:
lui sp,0x80010
call main
ebreak

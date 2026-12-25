.section .text
.globl _start

_start:
    /* Hart ID */
    li a0, 0

    /* Physical address of relocated device tree */
    li a1, 0x81200000

    /* Make sure instruction fetch sees the loaded kernel */
    fence.i

    /* Jump to NetBSD physical entry */
    li t0, 0x80200000
    jr t0

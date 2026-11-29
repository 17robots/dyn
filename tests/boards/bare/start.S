// Entry for tests/boards.py's runtime "none" image: the board's stack, then
// main. test_panic is PANIC: 1 when the test wants an index panic.
.section .text
.global _start
_start:
    la sp, __dyn_stack_top
    call main
1:  j 1b
.data
.p2align 3
.global test_panic
test_panic: .quad PANIC

// Machine timer interrupt for tests/rv32-atomic-irq.py (QEMU virt CLINT).
#define MTIME 0x0200bff8
#define MTIMECMP 0x02004000
#define INTERVAL 3
.text
.p2align 2
.global test_trap
test_trap:
    addi sp, sp, -32
    sw t0, 0(sp)
    sw t1, 4(sp)
    sw t2, 8(sp)
    sw t3, 12(sp)
    sw ra, 16(sp)
    // counter += 0x1_0000_0001, a plain read-modify-write of both words.
    la t0, test_counter
    lw t1, 0(t0)
    lw t2, 4(t0)
    addi t3, t1, 1
    sltu t1, t3, t1
    add t2, t2, t1
    addi t2, t2, 1
    sw t3, 0(t0)
    sw t2, 4(t0)
    la t0, test_ticks
    lw t1, 0(t0)
    addi t1, t1, 1
    sw t1, 0(t0)
    call rearm
    lw t0, 0(sp)
    lw t1, 4(sp)
    lw t2, 8(sp)
    lw t3, 12(sp)
    lw ra, 16(sp)
    addi sp, sp, 32
    mret

// mtimecmp = mtime + INTERVAL (uses t0-t3).
rearm:
    li t0, MTIME
    lw t1, 0(t0)
    lw t2, 4(t0)
    addi t3, t1, INTERVAL
    sltu t1, t3, t1
    add t2, t2, t1
    li t0, MTIMECMP
    li t1, -1
    sw t1, 4(t0)
    sw t3, 0(t0)
    sw t2, 4(t0)
    ret

.global test_start_timer
test_start_timer:
    addi sp, sp, -16
    sw ra, 0(sp)
    la t0, test_trap
    csrw mtvec, t0
    call rearm
    li t0, 0x80
    csrs mie, t0
    csrsi mstatus, 8
    lw ra, 0(sp)
    addi sp, sp, 16
    ret

.global test_stop_timer
test_stop_timer:
    csrci mstatus, 8
    li t0, 0x80
    csrc mie, t0
    ret

.data
.p2align 3
.global test_counter
test_counter: .zero 8
.global test_ticks
test_ticks: .zero 4
